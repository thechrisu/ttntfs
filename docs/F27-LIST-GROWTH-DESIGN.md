# F27: Crash during $ATTRIBUTE_LIST growth — journal the list growth itself

## §0. Summary

When `$MFT` extends, its `$ATTRIBUTE_LIST` grows (a new entry for the
new extent). The growth is written to the page cache only — it is never
staged in the log. A crash with no sync between the extension and the
crash leaves the on-disk list shorter than the log's record offsets, so
the replay refuses the `$MFT` sizes records (`SetNewAttributeSizes:
inconsistent`) and the whole log is refused.

The fix journals the list growth itself, in the create transaction that
performs it, in three forms:

- **Resident list growth** — stage an `UpdateResidentValue` record for
  the grown list value, first in `ntfs_journal_create_mft_sizes`, before
  the `$DATA`/`$BITMAP` sizes records that depend on the new layout.
- **List creation** (no list → resident list, first `$MFT` extent) —
  stage a `CreateAttribute` record for the new `$ATTRIBUTE_LIST`.
- **Non-resident list growth** — stage the list's pairs + sizes (via the
  round-55 per-segment machinery, extended to `AT_ATTRIBUTE_LIST`) and
  then an `UpdateNonresidentValue` record carrying the new entry bytes,
  with a **real undo** (new writer variant — the existing one stages
  `LOP_Noop`, which is only correct when the pre-image is already on
  disk, as in the round-63 spill).

Fallback (D7): when the list change cannot be described, the transaction
aborts to unjournaled (existing discipline) AND record 0 — plus the list
data, when non-resident — is force-written to disk before the create
proceeds, so later transactions' record offsets are valid against disk.

## §1. The failure sequence (resident list)

Record 0's attribute order is `$SI`, `$ATTRIBUTE_LIST`, `$DATA`,
`$BITMAP` (then extents). The list sits before `$DATA`, so a resident
list growth shifts `$DATA`'s (and `$BITMAP`'s) record offset (`roff`)
down by the growth.

1. **Txn A (create #1):** `ntfs_journal_create_begin` snapshots
   `$MFT`'s `$DATA`/`$BITMAP` (list: N entries, `$DATA` at roff R1).
   During the create, `ntfs_mft_record_alloc` extends `$MFT`; the new
   extent's attribute is added via `ntfs_attr_add`, which calls
   `ntfs_attrlist_entry_add` → `ntfs_attrlist_update` (page-cache
   write of the new list bytes). The list grows to N+1 entries;
   `$DATA` moves to R2.
2. **Staging (txn A):** `stage_mft_attr_seg` compares the live `$DATA`
   offset against the snapshot and sees `off (R2) != snap->attr_off
   (R1)` → `-ENOENT` → the whole transaction aborts and create #1
   proceeds **unjournaled**. The list growth is in the driver page
   cache only — no log record, no sync.
3. **Txn B (create #2, later):** `begin` snapshots the NEW layout
   (list N+1, `$DATA` at R2). It allocates a record inside existing
   `$MFT` space (no extension), stages `$MFT` `$BITMAP` sizes (the
   bitmap grows every 8 records) with roff R2, and commits. The log
   now holds sizes records that assume the R2 layout.
4. **Crash before record 0's page is written back:** on disk, record 0
   still has the OLD list (N entries) and `$DATA` at R1.
5. **Replay:** `SetNewAttributeSizes` at R2 → `check_if_attr` walks
   the on-disk record, summing attribute lengths, and must land
   exactly on R2 — it does not (R2 is mid-attribute in the old
   layout) → `INCOHERENT("SetNewAttributeSizes: inconsistent")` →
   the whole log is refused. The volume stays dirty and needs
   `chkdsk`.

Two points the design turns on:

- The refusal is a **cross-transaction** hazard: txn A aborts (safe —
  it stages nothing bad), but the abort leaves the growth unjournaled
  and unsynced, and txn B then stages records against a layout that
  is neither on disk nor in the log. Fixing only txn A's staging (or
  only txn B's) is not enough; the invariant that must hold is:
  **before a transaction commits log records that assume layout L,
  either L is on disk, or the log contains the transition to L.**
  This fix establishes the second disjunct (the growth is in the
  log); the fallback (D7) establishes the first (the layout is
  synced) for the cases the log cannot describe.
- `stage_mft_attr_seg`'s `off != snap->attr_off → -ENOENT` check is
  what makes txn A abort. It is a safety invariant ("abort rather
  than log a half-described attribute"), and this fix relaxes it
  **only** for a shift exactly explained by a list change staged in
  the same transaction (D5) — never for an unexplained shift.

## §2. The three forms of list growth

### §2.1 Resident growth — the loud refusal

As §1. The list is resident in record 0; growth shifts every later
attribute in the record. Failure mode: replay refuses the sizes
records (whole log refused). This is the defect round 55 recorded.

### §2.2 List creation — the same refusal, once per volume

`$MFT` starts with no list. The first extent is created by
`ntfs_inode_add_attrlist` (via `ntfs_mft_attr_extend`, inside the
create transaction's `ntfs_mft_record_alloc`), which inserts a whole
new `$ATTRIBUTE_LIST` attribute into record 0 after `$SI`, shifting
`$DATA`/`$BITMAP` exactly as a growth does. At staging, `off !=
snap->attr_off` → abort → unjournaled → the same cross-transaction
hazard as §2.1. Fix: stage the creation as `CreateAttribute`
(`stage_create_attr` already stages a whole attribute from the mapped
record, as round 63 uses for `$INDEX_ALLOCATION`/`$BITMAP`).

### §2.3 Non-resident growth — silent orphan, not a refusal

Once the list outgrows record 0 it goes non-resident (on the round-55
fixture: 5 entries, 160 bytes — record 0 was full of `$DATA` pairs).
A non-resident list's growth does **not** shift record 0's attributes
(the list header is fixed-size; its data lives in clusters), so the
sizes records' roffs stay valid and staging does **not** abort. Txn A
commits, journaled, with sizes/pairs records — but the list data
growth is not in the log. Crash before the list pages are written
back → replay applies the `$MFT` extension, but the on-disk list
lacks the new entry → the new extent record is **orphaned**: `$MFT`'s
`$DATA` covers its clusters, but no list entry references it, so the
`$DATA` segment in the extent is invisible and `$MFT` appears
truncated. Replay succeeds; the corruption is silent (caught only by
`chkdsk`, if run — the volume is dirty-flagged by round 64's eager
write, so it mounts read-only, but the driver itself does not detect
the orphan at mount).

This is the dominant case in practice: the resident window is a
handful of extents; every later `$MFT` extension grows the
non-resident list. Fix: stage the list data update as
`UpdateNonresidentValue` with a **real undo** (D4), plus the list's
sizes and pairs (D4).

## §3. The fix

### §3.1 Snapshot the list at create begin (D6)

`ntfs_journal_create_begin` snapshots `$MFT`'s `$ATTRIBUTE_LIST`
alongside `$DATA`/`$BITMAP` (round 55). New fields on
`struct ntfs_journal_txn` (initialised at begin; `kmalloc` does not
zero — round 25):

- `snap_list_ok` — false when no list exists at begin (creation case,
  §2.2).
- Resident at begin: `snap_list_val` (kmalloc'd copy of the list value
  bytes, from the mapped record 0), `snap_list_len` (value length),
  `snap_list_off` (the list attribute's roff in record 0),
  `snap_list_attr_len` (the attribute's total length),
  `snap_list_seq` (record 0's sequence number).
- Non-resident at begin: `snap_list_data` (kmalloc'd copy of the list
  data bytes, from `base_ni->attr_list` — the in-memory list, kept in
  sync with the record by `ntfs_attrlist_update`), `snap_list_len`
  (data size), plus sizes/pairs snapshots via
  `snapshot_mft_attr_segs(AT_ATTRIBUTE_LIST)` into new
  `snap_list_segs[]/n_list` (same cap 8 as `$DATA`/`$BITMAP`).

A snapshot failure is a begin failure: the create proceeds unjournaled
rather than half-journaled (existing discipline). The snapshot is
freed in `free_mft_snapshots` (begin/abort/commit — all paths).

### §3.2 Stage the list change first in `ntfs_journal_create_mft_sizes` (D2–D4)

New helper `stage_mft_attr_list(t)`, called **first** in
`ntfs_journal_create_mft_sizes`, before `stage_mft_attr(AT_DATA)`.
Record order is apply order: the list record must land before the
`$DATA`/`$BITMAP` records that depend on the new layout. It
re-finds `AT_ATTRIBUTE_LIST` in live record 0 (`find_attr`, validate
sequence number + bounds — never `ntfs_attr_lookup`, which calls
`ntfs_error()` on a stale reference and remounts read-only, round 55)
and dispatches on the snapshot/live forms:

- **No list at begin, list live (creation, §2.2):** stage
  `CreateAttribute` for the list via `stage_create_attr`
  (whole attribute bytes from the mapped record, as round 63 does).
  The list length delta is the live attribute's total length.
- **Resident at begin, resident live, value changed (§2.1):**
  stage `UpdateResidentValue` on the list attribute:
  `record_off` = the list's live roff (== snapshot roff — the list
  itself does not move; only later attributes shift; if the live roff
  differs from the snapshot roff, abort `-ENOENT`), `attr_off` =
  `value_offset` + first differing byte offset within the value
  (the handler's `aoff` is an offset within the attribute, and
  `nsize = aoff + dlen` is the new `AT_LENGTH`), `new_val` = live
  bytes from first-diff to end of live value, `old_val` = snapshot
  bytes from first-diff to end of snapshot value. The diff must back
  off one byte when either value is a strict prefix of the other
  (`first_diff = min(first_diff, live_len - 1, snap_len - 1)`): a
  pure append leaves an empty undo tail, and the writer rejects
  `old_len == 0` (`-EINVAL`); backing off keeps both payloads
  non-empty and keeps `redo_len != undo_len`, so the handler takes
  the grow/shrink path (not the same-length path, which refuses
  growth with "overflow"). The replay handler's grow path
  (`nsize = aoff + dlen` = new `AT_LENGTH`,
  `AT_VALUE_LENGTH = aoff + dlen - data_off` = new value length)
  shifts subsequent attributes and grows `AT_LENGTH` /
  `AT_VALUE_LENGTH`; the undo (old tail) shrinks it back. Target
  attribute is `vol->log_mft_data_attr` (record 0 lives in
  `$MFT:$DATA`), coords via `mft_coords(vol, 0, …)` — the same
  pattern as `ntfs_journal_create_si_flags`.
  The list length delta is live attribute length minus snapshot
  attribute length.
- **Resident at begin, resident live, value unchanged:** no record.
- **Non-resident at begin, non-resident live, data changed (§2.3):**
  stage in this order (D4): (i) the list's pairs + sizes via
  `stage_mft_attr(AT_ATTRIBUTE_LIST, snap_list_segs, n_list)` — the
  round-55 machinery, unchanged, which stages pairs first and sizes
  (first segment only) second; (ii) the value update via the new
  writer variant (§3.3). Pairs must precede the value update at
  replay: the value write reads clusters through the runs, and the
  new entry bytes may sit in newly allocated clusters the old runs
  do not cover. (In practice the list's clusters are usually
  pre-reserved to `NTFS_MAX_ATTR_LIST_SIZE` by
  `ntfs_attrlist_update_locked`, so pairs rarely change — but the
  code must handle it when they do.)
  The list length delta is 0 (the non-resident header is fixed-size);
  no off relaxation is needed for this form.
- **Form change mid-transaction** (resident → non-resident, i.e. the
  list went non-resident during this create — the round-55/F26
  layout shift): staged since round 184 as `DeleteAttribute` of
  the resident list (undo = the pre-conversion resident bytes) +
  `CreateAttribute` of the live non-resident list + the value
  update (the D4 tail, shared). The Delete's undo must restore
  the bytes as of just before the conversion: the grown bytes
  when a resident growth was staged earlier in this transaction
  (kept in `snap_list.grown_attr` — a growth record's sizes undo
  needs the grown layout, so the snapshot bytes alone would make
  it refuse), else the snapshot bytes (the full resident
  attribute, kept in `snap_list.attr`). The `list_len_delta`
  (live minus snapshot attribute length, negative) lets the D5
  check allow the `$DATA`/`$BITMAP` roff shift. Unstageable
  residues still abort `-EAGAIN` to D7: an indexed resident list
  (its Delete would drop the index link count), missing
  pre-conversion bytes, no list growth, or the reverse form
  change (non-resident → resident, which never happens — lists
  only grow). The F26 `MR_LSN` stamp already covers the
  post-commit-flush window for this shift; the pre-flush window
  is the fallback's.

### §3.3 New writer variant: `UpdateNonresidentValue` with a real undo (D4)

The existing `ntfs_log_txn_update_nonresident` stages undo =
`LOP_Noop` (NULL, 0) — correct only when the pre-image is already on
disk, as in the round-63 spill (the block was written before
staging). The list growth's pre-image is **not** on disk (that is the
defect), so the undo must carry the old bytes. Add
`ntfs_log_txn_update_nonresident_undo` (same parameters plus
`old_val`/`old_len`), which stages undo =
`LOP_UpdateNonresidentValue` with the old tail. The undo pass
(`undo_pass` in `logfile_replay.c`) applies the undo op/payload
through the same `do_action` path as the redo, so the old bytes are
written back on abort/rollback — the handler reads the clusters via
the (pairs-restored) runs, which is why pairs are staged first (D4).
Undo records are applied in reverse staging order, so the pairs undo
(restoring the old runs) runs before the value undo — the value undo
then addresses the old clusters. The redo handler's overflow check
(`lco < cbo + roff + dlen`) uses the current runs, which after the
pairs record are the new runs — correct for the redo; for the undo,
after the pairs undo, they are the old runs — correct for the undo.

### §3.4 The off-check relaxation (D5)

`stage_mft_attr_seg` aborts when `off != snap->attr_off`. Relax it
only for a shift exactly explained by a list change staged in this
same transaction: allow `off - snap->attr_off == list_len_delta`
(list attribute length: live minus snapshot, 0 when no list at
begin… no — creation: snapshot length is 0, live length is L, delta
is L; resident growth: live minus snapshot; non-resident: 0),
**and** the corresponding list record was staged successfully by
`stage_mft_attr_list` in this call. Any other mismatch
(`pairs_off`/`flags`/`name_off` changed, shift ≠ delta, list record
not staged) still aborts `-ENOENT`. The delta is computed in
`ntfs_journal_create_mft_sizes` from the list snapshot/live lengths
and threaded to the `$DATA`/`$BITMAP` staging calls. The staged
sizes/pairs records then carry the **live** roff (as today — the
staging code already uses the live `off` from `find_attr`).

### §3.5 Fallback: sync on abort (D7)

If `stage_mft_attr_list` cannot describe the change (`-ENOENT` —
snapshot inconsistent, segments over the cap, or a form change
that cannot be staged — indexed list, missing pre-conversion
bytes, non-resident → resident), the
transaction aborts to unjournaled (existing discipline) AND, before
the create proceeds, record 0 — plus the list data clusters, when
non-resident — is force-written to disk, so later transactions'
record offsets are valid against disk. The write uses the round-64
mechanism (`__ntfs_write_inode(vol->vol_ino, 1)` for record 0; the
list data via the attribute inode's writeback). It runs in the
staging caller (`ntfs_journal_create_mft_sizes`'s error path in
`namei.c`, after the transaction is aborted and staging locks are
dropped — the fallback write must respect the staging lock order and
must not run under `mrec_lock`). It is sound because: (i) staging is
all-or-nothing and the list record is staged first, so on list-stage
failure nothing has been staged yet — no partial transaction is in
the log; (ii) the forced write flushes record 0 **with** the
round-66 `MR_LSN` stamps of earlier committed transactions, so the
replay skips those records (they are already reflected in the
flushed record) instead of applying their old roffs against the new
layout; (iii) a crash mid-writeback is a torn record, detected by
the USA fixup (never silently accepted), and the mirror heal
(round 64) repairs a stale mirror. The fallback is a rare path
(staging failure only); the common path journals the growth.

## §4. What the replay sees

Order within one create transaction's log records (apply order):

1. List record (creation `CreateAttribute`, resident growth
   `UpdateResidentValue`, or non-resident pairs + sizes +
   `UpdateNonresidentValue`).
2. `$MFT` `$DATA` pairs / sizes, `$BITMAP` pairs / sizes, extension
   bitmap (as today).
3. The new file's records (as today).

Replay applies (1) first: the on-disk record 0 takes the new layout
(list grown/created, or list data + sizes + pairs updated). Records
(2) then find their attributes at the staged roffs (`check_if_attr`
lands exactly). The round-66 commit stamp (`stamp_mft0_mft_lsn`)
covers the second replay: record 0's `MR_LSN` is at or past the
transaction's last LSN, so a re-replay skips the whole transaction —
including the list record, which is already reflected.

Undo (transaction aborted / log torn mid-commit): the list record's
undo restores the old list (resident tail, or `DeleteAttribute` for a
creation, or old non-resident bytes + old sizes + old pairs), then
the sizes/pairs undos restore the old `$MFT` layout. The volume is
as if the create never happened — which is the correct outcome for
an aborted transaction.

## §5. Composition

- **D1 (round 53):** replay does NOT clear `VOLUME_IS_DIRTY`.
  Unchanged. The list records are ordinary redo/undo records; a
  replayed volume still mounts read-only dirty.
- **F24 (round 64):** eager dirty write (0→1 forces record 3 to
  disk). Unchanged. The fallback write (D7) reuses
  `__ntfs_write_inode`; the eager flag is already set by the time a
  create stages (the volume became dirty at the first mutation).
- **F25 (round 65):** errseq reporting at sync. Unchanged. A
  fallback-write failure is a writeback error and is reported at
  sync via the errseq cursor, as any other writeback error.
- **F26 (round 66):** record-0 `MR_LSN` stamp at create commit.
  Composes: the stamp covers the list record too (it is part of the
  transaction, committed before the stamp). The F26 shift (list
  going non-resident) is the form-change case in §3.2, handled by
  the fallback — the stamp covers the post-commit-flush window, the
  fallback covers the pre-flush window.
- **F23 (round 63):** spill staging (`UpdateNonresidentValue` with
  `LOP_Noop` undo) is untouched — the new writer variant is an
  addition, not a change, and the spill's pre-image-on-disk
  reasoning still holds. The spill's `stage_create_attr` usage is
  the precedent for the list-creation record.
- **B8 (round 62):** flush-before-commit barriers. Unchanged. The
  list data write in the fallback is a plain device write (not part
  of a commit), so no barrier is owed; the committed transaction's
  flush discipline is unchanged.
- **Round 55:** snapshot extent-awareness is the base this fix
  extends (per-segment snapshots; `stage_mft_attr`'s segment-set
  discipline). The off-check relaxation (D5) is the only change to
  round-55's staging invariants, and it is gated on the staged list
  record.

## §6. Test plan

New test `test_create_journaled_list_growth` in `test_journal.c`,
modelled on round 55's `test_create_journaled_past_mft_extent`:

1. Grow the round-51 fixture until `$MFT`'s `$ATTRIBUTE_LIST` exists
   and grows — drive creates until the list gains entries (resident
   first, then non-resident as record 0 fills; assert the list's
   form at each phase so the test knows which sub-case it is
   exercising — the fixture must reach both the resident-growth and
   the non-resident-growth phases, and the creation phase is the
   fixture's own first extent).
2. **No sync** between the growth and the crash: after the growth
   phase, do a few more creates (enough to stage `$MFT` sizes
   records with the new roffs — the `$BITMAP` sizes change every 8
   records), then snapshot the image **without syncing** and replay
   the snapshot copy.
3. Assert the preconditions first (round-66 lesson — a vacuous pass
   is impossible): the snapshot's on-disk list is shorter than the
   live list (read the list length from the snapshot file), and the
   log holds `$MFT` sizes records at the new roffs. Then assert the
   replay succeeds (no `SetNewAttributeSizes: inconsistent`), the
   post-growth creates are present, the replayed list contains the
   new extent entries (read the list from the replayed image — this
   is what catches the §2.3 silent orphan), and `ntfsck -n` is clean.
4. Negative controls (each must fail as designed): (a) list staging
   reverted (snapshot taken but no list record staged) — replay
   refuses the sizes records (resident phase) / the replayed list
   is short (non-resident phase); (b) only the non-resident value
   staging reverted — the replayed list is short while the sizes
   apply (the §2.3 orphan, isolated).

Counts to state in the commit message: `test_journal` (and
`test_crash` if a cut-point sweep fits cheaply — the journal +
replay evidence above is the required bar, the sweep is the
stretch), plus the existing suites (`test_mount` leg C still green,
`test_alloc` round-51 extent test still green).

## §7. Decisions

- **D1.** Journal the list growth in the create transaction that
  performs it (primary mechanism), staged first in
  `ntfs_journal_create_mft_sizes`.
- **D2.** Resident growth → `UpdateResidentValue` (first-diff tail),
  `record_off` = live list roff, target `vol->log_mft_data_attr`.
- **D3.** List creation → `CreateAttribute` via `stage_create_attr`.
- **D4.** Non-resident growth → pairs + sizes via the round-55
  per-segment machinery for `AT_ATTRIBUTE_LIST`, then
  `UpdateNonresidentValue` with a **real undo** (new writer
  variant `ntfs_log_txn_update_nonresident_undo`); pairs precede
  the value update at replay.
- **D5 (CORRECTED during implementation).** `stage_mft_attr_seg`
  allows `off != snap->attr_off` only when the shift is explained
  by the list growth **and** the list record was staged in this
  transaction. The shift is the list length delta for `$DATA`,
  and the list length delta **plus** the `$DATA` length delta
  (`data_len_delta`, the growth of `$DATA`'s own record) for
  `$BITMAP` — `$BITMAP` follows `$DATA`, so its roff shifts by
  the list growth plus `$DATA`'s growth. The `$DATA` length delta
  is the live length minus the begin length (snapshot pairs_off +
  pairs_len). This closes a pre-existing hole: before this round,
  extending creates were silently unjournaled whenever `$DATA`'s
  pairs grew, because `$BITMAP`'s roff shifted by the pairs growth
  and the off-check allowed only the (zero) list delta.
  **The "shift equals the list length" form is wrong when a repack
  evicts attributes.** The list is created exactly when record 0
  is full, so the repack evicts attributes to make room (in the
  observed case `$FILE_NAME`, 104 bytes, and `$BITMAP` left record
  0; the list added 152 bytes and `$DATA`'s pairs grew 172 bytes,
  net `$DATA` roff shift +48, not +152). The replay's
  `CreateAttribute` inserts the list but does not reproduce the
  eviction, so a `$DATA` record staged at the live roff would not
  land on a boundary at replay. **List creation with a repack
  eviction is therefore NOT journaled; it returns `-EAGAIN` and
  falls back to D7.** The off-check returns `-EAGAIN` (not
  `-ENOENT`) when the list changed in this transaction and the
  shift is unexplained, so the caller runs D7; any other shift
  still returns `-ENOENT` (unjournaled, no sync).
- **D6.** Snapshot the list at create begin (resident value bytes +
  roff + seq + attr length; non-resident data bytes +
  sizes/pairs snapshots; absent → `snap_list_ok = false`).
  Snapshot failure is a begin failure (unjournaled).
- **D7.** When list staging fails, abort to unjournaled AND
  force-write record 0 (+ list data, when non-resident) to disk
  before proceeding, so later transactions' roffs are valid against
  disk. The write runs after the abort, outside staging locks.
  **D7 is the actual path for list creation in practice**, not
  D3: because the list is created exactly when record 0 is full,
  the repack always evicts attributes, so the creation always
  takes the `-EAGAIN` → D7 route (the design's D3 journaled
  creation is the code path for a creation without eviction,
  which does not occur on a full record 0). The test proves the
  D7 outcome (the list is on disk with no sync) rather than a
  journaled creation record.
- **D8.** Other files' lists growing in other transaction classes
  (e.g. a fragmented file's list growing inside a truncate txn) is
  out of scope: only the create txn stages record-0 roffs, so only
  `$MFT`'s list can break them. Recorded as a follow-up — each
  other class needs its own analysis of whether it stages roffs
  into a record whose list can grow mid-transaction.
- **D9.** The test asserts its preconditions (on-disk list short,
  log holds new-roff sizes) before asserting the replay outcome.

## §9. Implementation findings (round 67)

- **The `$ATTRIBUTE_LIST` does not list itself.** NTFS gives the
  list no entry of its own (its header always lives in the base
  record), so `resolve_mft_attr_segs(AT_ATTRIBUTE_LIST)` returns
  `-ENOENT`. The snapshot and staging therefore address the
  list's single segment directly from record 0 (bypassing the
  resolver). The list's own roff does not shift when `$DATA`'s
  pairs grow: attributes in record 0 are ordered by type and
  `$ATTRIBUTE_LIST` (0x20) sits before `$DATA` (0x80).
- **Index replay bug (separate follow-up, found by this round's
  test).** `AddIndexEntryAllocation` replay refuses
  (`used + esize > total`, e.g. 3992 + 96 > 4072) when adding to a
  nearly-full index block: the on-disk block already contains
  the entry (flushed) but the replay's LSN skip does not trigger,
  so it tries to re-add it and overflows. Triggered by adding
  many entries to an already-spilled directory index (the test's
  root). This is a real crash-recovery defect, but it is in the
  index replay, not the list code; it needs its own fix. It is
  why the test's phase R snapshots after a sync rather than
  taking a raw crash snapshot.
- **F28 blocks the non-resident replay proof.** The replay of a
  non-resident list growth fails with `read mft record 6907
  failed` (-EIO): the replay cannot read an MFT record in a
  newly-created `$MFT:$DATA` segment because the segment list is
  not refreshed with the new segment's pairs. Until F28 (round
  68) lands, phase N proves the growth is durable (list longer
  on disk) and the volume consistent, not that the replay redoes
  it.
- **Negative-control limitation (honest).** The test as landed
  proves the list grows durably and the volume stays consistent,
  and the round-55 test does not regress. It does **not**
  isolate the journaling: writeback and the phase syncs make the
  list durable regardless, so disabling D7 or `data_len_delta`
  does not fail the test. A test that fails without the fix
  needs a true crash snapshot (no sync), which is blocked by the
  index replay bug above, and a non-resident replay proof, which
  is blocked by F28. Those two fixes will let the test be
  strengthened to a crash-snapshot form.

## §8. Out of scope / follow-ups

- D8 (other files' lists in other txn classes).
- The round-63 crash-suite cwrite-sweep load intermittency (own
  follow-up round).
- F23 follow-ups (IA block splits, rename-into-full-directory
  spill) and the 3 drift needs-work items — unchanged.
- F28 (`$MFT:$DATA` segment created mid-replay not in the segment
  list) — next sweep item, not this round.
- The torn-record-0 observation from round 66 (a single-record
  `__ntfs_write_inode` writeback writes sizes ahead of mapping
  pairs) — follow-up, not F27; the normal sync path is consistent.
