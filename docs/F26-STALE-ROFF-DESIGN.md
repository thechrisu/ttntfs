# F26: stale record-offset replay gap after a record-0 layout shift (round 66, sweep item F26)

## §1. The failure, measured

A record-0 layout shift is what round 55's probe measured: once `$MFT`
grows its first extent, `$ATTRIBUTE_LIST` goes non-resident, and the
long resident list (entries inline) is replaced by a short
non-resident header, so the attributes after it shift earlier in
record 0. In the round-55 fixture `$DATA` moved from 0x130 to 0xe0 and
`$BITMAP` moved out of record 0 entirely (into extent record 2984).
Only record 0's layout shifts: the `$ATTRIBUTE_LIST` lives only there,
and the `$DATA`/`$BITMAP` segments hosted by extent records are
created at fixed offsets that never move (new segments append).

The stale records are the `$MFT` `$DATA`/`$BITMAP` sizes and pairs
records a create transaction stages *before* the shift. The create
txn stages them via `ntfs_journal_create_mft_sizes()`
(`core/vfs/namei.c:416`, in `__ntfs_create`) → `stage_mft_attr()` per
segment, each carrying the record offset (`roff`) the attribute sat at
when staged. A transaction that runs before the shift therefore logs
sizes/pairs records with `roff` 0x130; a transaction after it logs
0xe0. Both are in the log at once (the growth phase writes thousands
of transactions; the last batch before the shift straddles it).

Why the replay refuses them: in `do_action()`
(`core/logfile/logfile_replay.c`) the redo path checks
`lsn_already_applied(rec, a->lsn)` first (`:1142`, `:1171`) — the
MR_LSN skip — and only then the `roff`-based checks (`check_if_attr()`,
`:1189` onwards). Record 0's MR_LSN is never stamped by the driver,
so the skip cannot fire for the pre-shift records; `check_if_attr()`
then walks record 0 from `MR_ATTRS_OFFSET` and requires `roff` to be
exactly an attribute boundary, and 0x130 is no longer one (post-shift
`$DATA` is at 0xe0). The replay refuses with `INCOHERENT` —
`SetNewAttributeSizes: inconsistent` (`:1349`) or
`UpdateMappingPairs: inconsistent` (`:1276`), whichever stale record
comes first in log order (per segment, pairs are staged before sizes).
The refusal is correct per the replay's invariant — the record *is*
stale — but it leaves the volume unrecoverable-by-replay even though
the applied state is already on disk.

Why record 0's MR_LSN is never stamped: the commit
(`ntfs_journal_create_commit()`, `core/vfs/journal.c:741`) stamps the
new record and the parent (and `$Reparse` via
`stamp_reparse_mft_lsn()`) before the metadata flush, and the comment
at `journal.c:1851` (`ntfs_journal_create_mft_sizes()`) says record 0's
MR_LSN is not stamped because the sizes/pairs records are idempotent
(absolute sizes, whole pairs) and the replay's apply stamps each
touched record's MR_LSN itself, so a second replay skips them. That
reasoning is sound for a *second* replay and for re-application, but
it misses the *first* replay after a layout shift: the `roff` check
fires before idempotence can help, because the check needs the current
layout while the record carries the old one. The apply-side stamp only
happens for records the replay successfully applies — a refused record
is never applied, so its staleness is never healed.

Reproduction — corrected 2 Dec 2026 (the doc as first written was
wrong here; see §6). The round-55 growth with per-batch syncs does
NOT reproduce the refusal, even though the log still holds the
pre-shift sizes records (the walk sees them: 101 sizes records in the
retained log, first `roff` 0x130). A full sync retires every DPT
entry — the flush notification appends `DeleteDirtyClusters` records,
and the analysis walk applies them — so the rebuilt DPT+TRT are
empty and `ntfs_logfile_replay` early-outs with nothing to redo
(`analyzed 1163, redone 0` on the first negative control, which
passed vacuously). The redo only visits records whose
`(target attribute, vcn)` has a DPT entry with `oldest_lsn` at or
below the record's LSN, and the redo starts at
`rlsn = min(DPT oldest_lsn, TRT first_lsn)`; with an empty DPT it
never starts. So the stale records are in the log but unreachable by
the replay on a post-sync snapshot — the refusal is only reachable
from a crash state where record 0 is flushed post-shift while other
pages are still dirty from pre-shift (so their DPT entries survive
and the redo's start LSN is pre-shift). That state cannot be built
faithfully with a record-0-only writeback either (see §6): the
single-record write bypasses the pairs refresh the folio writeback
performs, and writes a torn record 0 whose sizes advance past its
mapping pairs. The round-55 test's own comment records the sibling
case: a crash *before* that flush leaves the replay unable to apply
the extension records because the log's offsets are computed against
the grown list while the on-disk record 0 still has the shorter
one — that is F27, not F26.

## §2. The fix: stamp record 0's MR_LSN at commit time (chosen)

New best-effort helper `stamp_mft0_mft_lsn(vol, last_lsn)` mirroring
`stamp_reparse_mft_lsn()` (`journal.c:718`): lock record 0's
`mrec_lock` with `NTFS_EXTEND_MUTEX_PARENT` — the same subclass
`stamp_reparse_mft_lsn()` uses, and legal at the commit site because
the caller holds only the new record's (`NTFS_INODE_MUTEX_NORMAL`)
and the parent's (`NTFS_INODE_MUTEX_PARENT`) `mrec_lock`s, never
record 0's — `map_mft_record(vol->mft_ino)` directly (`vol->mft_ino`
is the pinned mount-time `$MFT` inode, so no `iget`/`iput` round trip;
the map returns the live cached copy per the map contract, so the
stamp lands in the same copy the staging path wrote), set `lsn`,
`mark_mft_record_dirty(vol->mft_ino)`, unmap, unlock. Call it in
`ntfs_journal_create_commit()` alongside the other stamps, before the
`atomic_dec(&t->vol->log_txn_open)` that lowers the WAL gate.

Unconditional, not gated on whether this transaction staged record-0
records or whether the list is non-resident: the commit cannot cheaply
know, and stamping unconditionally is harmless — the stamp value is
the transaction's own `last_lsn`, so it skips exactly that
transaction's records and nothing else (the same argument the existing
comment at `journal.c:753-759` makes for the new-record/parent
stamps). The value is safe because LSNs are assigned in commit order
(`log_txn_lock` serialises commits) and the WAL gate
(`log_txn_open > 0` defers `$MFT` folio, inode-record and `$MFT:$BITMAP`
folio writeback) guarantees any flush of record 0 happens after every
in-flight transaction has committed or aborted, so at flush time
record 0's MR_LSN is the latest committed transaction's `last_lsn`:
records with LSN at or below it are skipped (their effects are on
disk), records from a transaction that committed after the flush have
a larger LSN and are replayed.

Best-effort, like `stamp_reparse_mft_lsn()`: the commit already
succeeded, so a stamp failure (a map failure on a record that exists)
cannot fail the operation; it leaves the same re-application risk a
failed commit leaves for the other records, and the refused-record
case degrades to the pre-fix behaviour, never to corruption. The
comment at `journal.c:1851` is corrected in the same commit — it
currently states record 0's MR_LSN is not stamped.

Scope is the create commit only. `ntfs_journal_create_mft_sizes()` is
called only from `__ntfs_create()` (`namei.c:416`), and
`ntfs_journal_create_begin()` only from `namei.c:387`, so every
journaled create — regular file, mkdir, symlink, device node —
funnels through the one commit site. No other transaction type stages
record-0 `$DATA`/`$BITMAP` sizes records (unlink, rename, setattr,
xattr and compressed-write allocate no `$MFT` records, so they cannot
cause a record-0 layout shift), so no other commit site needs the
stamp.

## §3. Why the alternatives are wrong

*Re-resolve by type in the replay (item F26's second candidate).*
Rejected. It weakens the replay's validation anchor — `roff` is the
check that a record targets the attribute it claims — covers only
sizes/pairs, papers over F27's refusal (crash during list growth, no
sync: on-disk layout is pre-shift, post-shift records still refused;
F27 still needs the list growth itself journaled), and leaves the
MR_LSN hole for other `roff`-trusting ops such as
CreateAttribute/DeleteAttribute insertion points.

*Stamp at flush time, in the writeback path.* Correct but more
invasive: a writeback hook carrying a coarser global `last_lsn`,
where the commit-time stamp reuses the existing per-transaction stamp
pattern in ~10 lines. No benefit for the extra surface.

## §4. Boundaries

F27 is untouched by this fix: a crash during list growth with no sync
leaves the on-disk layout pre-shift, so the post-shift records are
still refused — F27 still needs the list growth itself journaled.
There is no extent-record analogue to file as a follow-up: extent
`$DATA` segments are created at fixed offsets and never move; only
record 0's layout shifts. Undo-pass note: uncommitted transactions
leave no records in the log (abort discards staged records), so the
undo pass cannot see pre-shift `roff`s except via the microscopic
concurrent-unjournaled window, already accepted risk per the
create-commit comment.

## §5. Interaction with settled decisions

D1 unchanged: replay still does not clear `VOLUME_IS_DIRTY`. F24's
eager-set / lazy-clear split unchanged: the stamp marks record 0 dirty
via `mark_mft_record_dirty()`; it does not touch record 3 or the dirty
flag. F25's errseq reporting unchanged: the stamp is a memory write
plus a dirty mark, and a writeback failure surfaces through the
existing errseq path. No other round's mechanism is touched: round 53
replay runs-refresh, round 55 segment list, round 56 resident-map fix,
round 58 abort cleanup, round 59 discard reorder, round 60 EA flags,
round 61 (B7) first-torn-page truncation, round 62 (B8)
flush-before-commit barriers, round 63 (F23) spill journaling
(including the `BYTES_PER_INDEX` writer fix), round 64 (F24) mirror
heal — the stamp touches only record 0's `MR_LSN` field at commit
time.

Crash constraint: the stamp is written to the in-memory cached copy
and marked dirty; it reaches disk only via normal writeback, deferred
while `log_txn_open > 0` by the WAL gate. A crash before the flush
leaves the old MR_LSN on disk, and the replay sees the pre-shift
records with LSN above MR_LSN and applies them — the `roff` check
passes because the on-disk layout is still pre-shift (the shift has
not flushed either). A crash after the flush sees the stamped MR_LSN
and skips them. No torn state: the stamp is a single 8-byte field in a
record that is already being written, and a torn write of record 0 is
detected by the existing fixup/USA check.

## §6. Tests

New test in `core/tests/test_journal.c`, after
`test_create_journaled_past_mft_extent`:
`test_create_journaled_stale_roff_after_shift`. It proves the stamp,
not the refusal — a replay-refusal test is not deterministically
constructible, for the two reasons measured in §1 and below.

*Why no refusal test.* Two routes were tried and both fail to
reproduce the refusal. (1) Post-sync snapshot (the round-55 growth
with per-batch syncs): the walk sees the pre-shift sizes records
(101 sizes records, first `roff` 0x130), but the sync retired every
DPT entry, so the replay early-outs (`analyzed 1163, redone 0`) and
the first negative control passed vacuously. (2) Record-0-only flush
(per-batch `__ntfs_write_inode(vol->mft_ino, 1)` via a test hook in
`super.c`, no sync): the log stays dirty and the replay runs, but it
refuses an unrelated record — `replay refused: redo: lsn 0x285d7c
targets $MFT vcn 805 outside its run list` — because the
single-record writeback bypasses the pairs refresh the folio
writeback performs: the flushed record 0's `$DATA` sizes advance
(data 3363840) past its mapping pairs (which cover only to vcn 804),
so the overlay's runs are short and the dependent `$MFT` vcn 805
create cannot be applied. The pairs records that would extend the
runs were skipped by the DPT filter (their DPT entry was retired by
the selective flush's `DeleteDirtyClusters`). The vcn 805 refusal is
a test artifact of the torn record 0, not the F26 refusal — the
selective flush is not a faithful crash state, so the hook was
removed and the route abandoned. The torn-record-0 observation is a
follow-up, not part of F26: the normal sync path is consistent
(`ntfsck` clean); only the synthetic single-record writeback exposes
the sizes/pairs ordering.

*What the test asserts instead.* Replicate the round-55 growth
(round-51 fixture + growth loop with syncs), assert the list is
non-resident on disk and `$DATA` is at its post-shift offset,
snapshot immediately (no remount, no further creates), walk the log
and assert a pre-shift record-0 sizes record is present — the walk
harness gains the first record-0 `SetNewAttributeSizes` `roff`, and
the test asserts it differs from the current on-disk `$DATA` offset,
so the test is self-proving and cannot go vacuous — then read record
0's on-disk MR_LSN and assert it covers every staged record-0
sizes/pairs record (`MR_LSN >= max staged sizes LSN`, likewise for
pairs when any are retained). That is the exact precondition the
replay's skip depends on: `lsn_already_applied` is checked before
`check_if_attr`, so a stamped MR_LSN covering the staged records
means the replay skips them instead of refusing them. The replay
(must succeed), the growth file present, and `ntfsck` clean are
sanity checks at the end — the replay early-outs on the clean log,
so they are not the proof; the stamp assertion is. Negative control:
the stamp call commented out with the test kept — the test fails
with exactly the two stamp assertions (`record 0 MR_LSN 0x0 does
not cover the latest staged sizes record 0x288077`, `... pairs
record 0x2820a5`), 5215 checks, 2 failures; pre-fix record 0's
MR_LSN is 0, as the design claimed. With the fix: test_journal
5215 checks, 0 failures.
