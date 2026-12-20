# Journaling split-pair removal — design

Round-221 follow-up (a), carried through rounds 222–239. Round 240.

## 0. Summary

Removing the last EA name on a file whose `$EA_INFORMATION`/`$EA`
pair is split across two MFT records (via `$ATTRIBUTE_LIST`) is
the one EA mutation the journal still refuses: `stage_ea_listed`
fails closed with `-ENOENT` for a pair split at begin, the whole
transaction aborts, and durability rests on the op-end force-write
(rounds 194/221, gate widened round 239). Crash after the op is
consistent; crash *during* the op, after the live path has
synchronously written the freed extent record but before the
force-write lands the base record, replays to a torn volume
(round 221 layer 2; round 234 S3/S8: `records_redone=0`, ntfsck
exit 4, `ea_get` −5).

**Verdict: journal it, in phases, reusing existing record types
only.** The per-half staging helpers already stage each half's
`DeleteAttribute` against its own record (rounds 220/222 proved
the split create and split update); the removal case is refused
only by the both-absent branch's split check. What is genuinely
missing is (i) begin snapshots of the pair-holding records' whole
bytes, so an emptied extent record's free can be staged as
`Deallocate` + `$MFT:$BITMAP` ClearBits (the unlink carrier's
`stage_one_free` shape), and (ii) staging for `$ATTRIBUTE_LIST`
collapse — when the removal leaves every remaining attribute in
the base record, the live path deletes the list attribute itself,
and `stage_xattr_list_update` cannot describe that today
(`new_list == NULL` → `-ENOENT`). List collapse is not an EA-only
shape: a single-record listed EA removal and an ADS removal can
collapse the list too, and both abort to unjournaled today for
the same reason. The phases therefore are:

1. **Phase 1 — split EA removal, list survives.** Two Deletes
   against their begin records, volume-`$Bitmap` ClearBits for
   the `$EA` clusters, `Deallocate` + `$MFT:$BITMAP` ClearBits
   for any pair-holding extent record the removal emptied, list
   shrink via the existing list-value update.
2. **Phase 2 — list collapse, shared EA/xattr.** Stage the
   `DeleteAttribute` of `$ATTRIBUTE_LIST` itself (plus ClearBits
   for its clusters when non-resident) in both carriers. This
   closes the round-221 fixture shape, where the list collapses.
3. **Phase 3 — multi-segment attributes.** An `$EA` or ADS whose
   header is split into segments across records
   (`lowest_vcn > 0` continuation segments) currently stages
   only the first segment's Delete; stage every segment's.
4. **Phase 4 — evaluate, do not assume:** deferring the live
   `ntfs_mft_record_free` synchronous write while a transaction
   is open, and narrowing the round-239 force-write gate. Both
   are measured decisions after phases 1–3, not part of them.

No force-write gate from rounds 236–239 is retired by any phase
(§6). Nothing here changes abort-undo (rounds 199–206): the
ledger tracks allocations, a removal allocates (almost) nothing,
and on abort the staged Deletes are discarded with the staged
buffer while the force-write lands the live removal (§5).

This is a docs-only design round. No driver code changes in this
round; the phases in §8 are for the parent to schedule, one
defect per commit.

**Clone-base note.** This design was written in the design clone
at round 225 (`03eebdf6dfe2`); line numbers below are that tree
unless stated. Rounds 226–239 landed in the main clone meanwhile
(D7 phases 228–230, force-write gates 236–239); their behaviour
is taken from REPORT.md, and every line number must be re-verified
against live head `7f267cee84cd` (round 239) at merge and again
at each implementation phase. The staging code this design
touches (`stage_ea_listed`, `stage_ea_info`, `stage_ea_value`,
`stage_xattr_list_update`, `stage_one_free`) is not reported
changed by rounds 226–239 except `ntfs_journal_ea_finish` gaining
`aborted_out` (round 239) and the EA begin gaining `$MFT` segment
snapshots (rounds 228–230) — both noted where they interact.

## 1. The gap, measured

The fixture is round 221's fixture F: freed-pool base, `user.big`
1536 bytes, pair split (`$EA_INFORMATION` in base record 28,
`$EA` in extent record 32), create committed, sync, remove the
last name, crash copy with no further sync. Pre-fix measurement
(round 221, log `tmp/r221-probe-f.log`): live remove `err=0`,
pair 0, but the log walk of the crash copy holds no remove
transaction; on disk the base record still lists the
`$ATTRIBUTE_LIST` (len 216) and `$EA_INFORMATION` while extent
record 32 is already empty; replay `err=0`, `redone=1` (only the
create's `$MFT:$BITMAP` SetBits), ntfsck exit 4, post-replay
`ea_get user.big` −5, `ntfs_external_attr_find(): Failed to map
extent mft record 0x20 of base inode 0x1c`.

Round 221 fixed the live half (the `ntfs_attr_rm` positive-count
confusion) and widened the EA op-end force-write gate to
extent-count `!=`, so crash *after* the op is consistent
(`test_journaled_ea_split_pair_remove_commits` pins it). The
residual is the in-syscall window: `ntfs_mft_record_free`
synchronously writes the freed extent record inside
`ntfs_set_ea`, while the base record's list/info removals are
dirty in memory only until the force-write. Round 234 sharpened
the evidence with the pre-force-write hook snapshot (S3/S8):
crash at that point redoes 0, ntfsck exit 4, `ea_get` −5. There
is no transaction to replay, so replay cannot heal the tear.

The same tear shape exists wherever a removal (a) empties an
extent record, which the live path frees synchronously, and
(b) is not journaled. §3 enumerates every removal path and
classifies which are journaled today, which abort, and why.

## 2. The current code

All line numbers `core/vfs/journal.c` at round 225 unless stated.

### 2.1 EA staging: the refusal is one branch

`ntfs_journal_ea_begin` (line 19562) snapshots, per half, the
attribute bytes, offset, and holding record (`ea_info_old` /
`ea_info_mft`, `ea_old` / `ea_mft`), the non-resident `$EA`
runlist (`ea_old_rl`, round 220), the file's list bytes
(`list_old`), and the base record's used bytes (`rec_old`). A
half-pair at begin, a non-resident `$EA_INFORMATION`, a symlink
or special file: no transaction, proceed unjournaled by design.

`stage_ea_info` / `stage_ea_value` (lines ~20187/~20285) stage
one half against a supplied record: create → `CreateAttribute`,
remove → `DeleteAttribute` from begin bytes (plus volume-`$Bitmap`
ClearBits over `ea_old_rl` when begin was non-resident, round
220), update → resident-value / sizes / pairs / bitmap-delta.
`stage_ea` (line 20569) orchestrates both halves in one record
(remove order: `$EA` first, then info — the live order, and the
offset-safe order, since 0xe0 sits after 0xd0). `stage_ea_split`
(line 20624) stages each half against its own record; rounds 220
(update) and 222 (create) route through it.

`stage_ea_listed` (line 20734) is where removal dies. If both
halves are still listed and split, update and create fall
through to `stage_ea_split`; a mixed begin state returns
`-ENOENT`. If both halves are absent at stage — a removal — it
stages against the begin record **only when the pair was in one
record at begin**; `et->ea_info_mft != et->ea_mft` returns
`-ENOENT` (line ~20855). That check is the whole refusal. The
per-half helpers need no change to stage the two Deletes; what
they cannot stage is everything else the live removal did (§2.3).

`ntfs_journal_ea_finish` (line 20887) order: `$MFT`-extension
staging, `$SI`, list-grow update (before the pair stage),
pair stage, list-shrink/same-size update (after the pair stage —
the Deletes' begin offsets are valid only against the pre-shrink
base layout, because a resident list sits before the pair halves
in type order and shrinking it shifts them), `$FILE_NAME`, commit
(empty transaction aborts instead). Any stage error aborts the
transaction and returns 0: the op proceeds unjournaled and the
force-write is the net. Round 239 added `aborted_out` so the
handler knows the finish aborted.

### 2.2 The live removal path

`ntfs_set_ea` (`core/ntfs/ea.c:222`): last-entry removal
(`XATTR_REPLACE`, no value, query length reaches 0) calls
`ntfs_attr_remove(AT_EA)` then `ntfs_attr_remove(AT_EA_INFORMATION)`,
restoring the original `$EA` if the info removal fails. Each
`ntfs_attr_remove` (`core/ntfs/attrib.c:5573`) opens the
attribute inode and calls `ntfs_attr_rm` (line 5466): free the
clusters first (`ntfs_cluster_free`, bitmap bits dirty-only),
then remove every segment via `ntfs_attr_record_rm` (line 2568).

`ntfs_attr_record_rm` does three things beyond removing the
attribute bytes, and each is a staging obligation:

1. **List entry removal** — `ntfs_attrlist_entry_rm` shrinks the
   in-memory list. Staged today as the list-value update (§2.1),
   when the list survives.
2. **Extent record free** — if the record is now empty
   (`bytes_in_use - attrs_offset == 8`), `ntfs_mft_record_free`
   (`core/ntfs/mft.c:3345`) clears `MFT_RECORD_IN_USE`, bumps the
   sequence number, **synchronously writes the record**
   (`write_mft_record`, bypassing the WAL gate, which only
   governs the inode writeback path), then clears the
   `$MFT:$BITMAP` bit (dirty-only) and credits the free count.
   The synchronous write is the tear's leading edge (§1).
3. **List collapse** — if `ntfs_attrlist_need` now returns 0
   (every remaining list entry names the base record), the
   `$ATTRIBUTE_LIST` attribute itself is removed recursively:
   its clusters freed first if non-resident
   (`ntfs_cluster_free_from_rl`, dirty bits), then
   `ntfs_attr_record_rm` on the list attribute. In-memory
   `ni->attr_list` becomes NULL. `stage_xattr_list_update`
   (line 18915) returns `-ENOENT` on `!new_list`, so **any**
   removal that collapses the list aborts its transaction today
   — split EA, single-record listed EA, and ADS alike. (Round
   237's "listed-collapse" ADS shape committed; that was an
   extent emptying while other attributes kept the list alive,
   not list collapse. Phase 0 re-measures the distinction.)

### 2.3 What begin does not snapshot

The Deletes and cluster ClearBits are describable from today's
begin snapshot. These are not:

- **Extent record whole bytes.** Staging an emptied extent's
  free needs a `Deallocate` whose undo is `Initialize` with the
  record's begin bytes (the unlink shape, `stage_one_free` line
  13467). Begin snapshots only the base record (`rec_old`) and
  the pair attribute bytes. The extent record may hold other
  attributes at begin; its whole used bytes are the undo.
- **The list attribute header.** Staging list collapse needs a
  `DeleteAttribute` for `$ATTRIBUTE_LIST` from its begin bytes
  (resident: header + value, the value being `list_old`;
  non-resident: header, plus its runlist for cluster ClearBits).
  Begin snapshots the list *value* only, not the header, its
  offset, or its runlist.
- **Continuation segments.** Begin snapshots the first segment
  of `$EA`/ADS (lowest_vcn 0). A multi-segment attribute's later
  segments — their records, offsets, header bytes — are not
  described. `ntfs_attr_rm` removes them all live.

### 2.4 Replay semantics already available

No new opcodes are needed; every record below exists and is
proven by another carrier:

- `DeleteAttribute` / undo `CreateAttribute`
  (`core/logfile/logfile_write.c:1935`, replay
  `logfile_replay.c:1607`): memmove-delete at a begin offset;
  undo re-inserts the begin bytes. **G45 skip**
  (`logfile_replay.c:~1463`): an attribute op targeting a record
  already free on disk is skipped — exactly the split-removal
  crash shape, where the live free already landed. The skip is
  symmetric for undo (the `Deallocate`'s `Initialize` undo
  restores the record before any attribute undo reaches it),
  which holds only if `Deallocate` is staged **after** the
  Deletes, so undo runs it first. The unlink carrier's order.
- `DeallocateFileRecordSegment` / undo `Initialize`
  (`logfile_write.c:1867`, replay `logfile_replay.c:1484`):
  redo clears IN_USE and bumps sequence; already-free records
  skip (no double sequence bump when the live free landed);
  redo is deferred to the commit record (round 150) so a
  re-allocated record is not freed by a stale transaction.
- `$MFT:$BITMAP` ClearBits / undo SetBits via `bitmap_coords` +
  `ntfs_log_txn_set_bitmap(vol->log_mft_bitmap_attr, …)` —
  `stage_one_free`'s second half. Volume-`$Bitmap` ClearBits via
  `stage_bitmap_range_txn`, already staged for `$EA`/ADS
  clusters.
- List-value update (resident `UpdateResidentValue` /
  non-resident `UpdateNonresidentValue` + header sizes), staged
  today for shrink.

One inherited limitation, stated plainly: undo restores
attribute *headers*, not freed cluster *contents*. An uncommitted
appended removal transaction undone after its freed clusters were
reused resurrects headers pointing at another file's bytes. This
is already true of every journaled removal today (single-record
EA, ADS); this design neither worsens nor fixes it. The list
collapse case is sharper — undo re-creates a non-resident list
header whose value clusters may hold foreign bytes, i.e. a
corrupt list, not just a stale value — and §4.2 stages against
it explicitly.

## 3. Removal paths and shapes

| path | entry | journaled today? | tear |
|---|---|---|---|
| EA last-entry teardown, pair in one record, list survives or no list | removexattr `user.*` → EA handler → `ntfs_set_ea` | yes (Deletes + ClearBits + list shrink) | none measured |
| EA teardown, pair split at begin | same | **no** — `stage_ea_listed` `-ENOENT` | §1: freed extent sync-written, base stale; ntfsck 4 |
| EA teardown / ADS removal collapsing the list | same / removexattr ADS | **no** — list update `-ENOENT` on NULL list | same shape if an extent also emptied; otherwise lost-but-consistent or stale-list, phase 0 measures |
| ADS removal, ADS in extent (sole attribute) | removexattr → xattr carrier | yes for Delete + cluster ClearBits + list shrink (round 237); **no** `Deallocate`/`$MFT:$BITMAP` ClearBits staged | extent free relies on live sync write; bitmap bit clear is dirty-only — post-replay bit state unmeasured, phase 0 |
| ADS removal, multi-segment ADS | removexattr | partial — first segment Delete only | continuation segment records emptied/freed live, unstaged |
| EA teardown, multi-segment `$EA` | EA handler | no if split; partial if first segment shares info's record | as ADS |
| setxattr ADS shrink-to-0 / shrink-replace | setxattr → xattr carrier | yes — truncate, attribute remains; sizes/pairs + ClearBits (round 238 gate covers unjournaled) | none; not a removal |
| setxattr replace flipping resident↔non-resident | setxattr | yes — Delete+Create + bitmap delta | none measured |
| EA shrink-replace, not last entry | EA handler | yes — update staging (round 220); round 239 gate covers unjournaled | none |
| Symlink/special EA or ADS removal | EA handler / removexattr | no — begin NULL by scope | rounds 237–239 force-write gates are the net; stays unjournaled (§7) |
| WSL strip, symlink EA migration | `ntfs_set_ea` direct / `ntfs_migrate_symlink_ea` (`ea.c:832`) | no carrier | best-effort maintenance paths; out of scope (§7), recorded |
| Failed teardown (info removal fails, `$EA` restored live) | EA handler | handler aborts txn | restore may allocate; ledger/comp-txn + force-write (§5) |

Shapes within the split-EA removal, classified by what else the
live path did — the classifier the finish must apply, most
general present wins (the D7 rule):

| shape | list after | extent(s) emptied | stageable |
|---|---|---|---|
| **R1** split removal, list survives, no record emptied (other attrs remain in both records) | shrunk | none | phase 1 |
| **R2** split removal, list survives, one/both pair records emptied | shrunk | 1–2 | phase 1 (needs record snapshots) |
| **R3** removal collapses list (split or single-record, EA or ADS) | gone | 0–2 | phase 2 |
| **R4** multi-segment `$EA`/ADS removal | shrunk or gone | any | phase 3 (on top of R1–R3) |

## 4. The design

### 4.1 Phase 1 — split EA removal

**Begin** (`ntfs_journal_ea_begin`): when the pair is present,
also snapshot the whole used bytes of each record holding a half
(`info_rec_old`/`ea_rec_old` + lengths; one copy when both
halves share a record — reuse `rec_old` when that record is the
base). Cap: exactly the pair records, at most 2; a snapshot
failure is a begin failure (op proceeds unjournaled, as today).
Initialise and free alongside existing snapshots on every path.
Rounds 228–230 already added `$MFT` segment snapshots to this
begin; the pair-record snapshots are the same pattern, file-side.

**Finish** (`stage_ea_listed`, both-absent branch): drop the
split refusal. Stage, in order:

1. `$SI` (existing, first).
2. `DeleteAttribute($EA)` against `ea_mft` begin coordinates +
   volume-`$Bitmap` ClearBits over `ea_old_rl` —
   `stage_ea_value` unchanged, supplied a begin-coordinates
   record image instead of a live mapping (the record may be
   freed and unmapped live; staging reads only begin bytes and
   coordinates, so pass the snapshot, not `map_extent_mft_record`
   on a dead extent — mapping it is the round-221 `-5` shape).
3. `DeleteAttribute($EA_INFORMATION)` against `ea_info_mft` —
   `stage_ea_info` unchanged, same snapshot supply.
4. For each pair record that the live list no longer names and
   that is not the base record: `Deallocate` (undo = begin
   record bytes) + `$MFT:$BITMAP` ClearBits — generalise
   `stage_one_free` to take the transaction, not the unlink
   struct. A pair record still listed (other attributes remain)
   stages nothing here. A freed record that held neither half
   is undescribable → abort (§7); the live path cannot produce
   one in this op, so its presence means the snapshot is stale.
5. List shrink via existing `stage_xattr_list_update` (after
   the Deletes, existing finish order). List collapse
   (`ni->attr_list == NULL`) still aborts in phase 1 — phase 2.
6. `$FILE_NAME` (existing, last), commit.

**Commit stamping:** base record stamped as today;
`stamp_mr_lsn_extents` stamps live extents only. The freed
extent is deliberately not stamped — replay's round-150
Deallocate deferral and already-free skip are the mechanism, and
stamping a freed record would defeat the already-free detection.

**Xattr mirror (same phase or its own commit — parent decides,
one defect per commit argues separate):** ADS removal emptying
its extent stages the same `Deallocate` + ClearBits, from a new
begin snapshot of the ADS-holding record. Phase 0 first measures
whether the `$MFT:$BITMAP` bit actually leaks post-replay today;
if the live dirty bit reliably lands via writeback before any
crash copy that matters, this is belt-and-braces and may be
dropped with the measurement recorded.

### 4.2 Phase 2 — list collapse

**Begin** (both carriers, when `had_list`): snapshot the
`$ATTRIBUTE_LIST` attribute header bytes + offset from the base
record, and its runlist when non-resident. The value is already
snapshotted (`list_old`).

**Finish:** when `had_list && !ni->attr_list` (collapse), stage
after the pair/ADS Deletes and any extent `Deallocate`s:

1. `DeleteAttribute($ATTRIBUTE_LIST)` from begin header bytes at
   the begin offset. Offset validity: the list sits before the
   pair/ADS attributes in type order (0x20 < 0xd0/0xe0/0x80), so
   the earlier Deletes do not shift it; the `$SI` update is
   same-length. Undo `CreateAttribute` re-inserts header (+
   resident value) at the same offset.
2. Non-resident list: volume-`$Bitmap` ClearBits over the begin
   runlist, **and** an `UpdateNonresidentValue` old→old over the
   list value clusters, so the undo payload carries the list
   bytes themselves (§2.4: without it, undo after cluster reuse
   resurrects a header over foreign bytes). Redo writes the same
   bytes — harmless; undo restores them. Resident list needs
   neither (value rides the Delete undo).
3. No list-value update (there is no list); the finish's
   shrink branch must recognise collapse and route here instead
   of `stage_xattr_list_update`.

Ordering against extent `Deallocate`: list Delete after
Deallocate, so undo runs list-Create first, then extent
Initialize, then pair Creates — wait, undo is reverse staged
order: staged Deletes(pair) → Deallocate → Delete(list) gives
undo Create(list) → Initialize(extent) → Create(info) →
Create($EA). The list is back before the extent it names is
restored; intermediate undo states are not observed (replay
applies the whole undo), so this is safe. The alternative order
(list before Deallocate) is equally safe; pick one, pin it in
the log-walk assertion, do not churn it later.

### 4.3 Phase 3 — multi-segment attributes

**Begin:** enumerate every segment of the target attribute from
the begin list (type + name + lowest_vcn → record, offset,
header bytes), cap at a stated bound (e.g. 8, the extension
staging cap; beyond → begin proceeds unjournaled, fail closed).
Snapshot each segment record's whole bytes if it could empty
(same obligation as §4.1; dedupe records).

**Finish:** one `DeleteAttribute` per segment against its begin
record/offset, highest `lowest_vcn` first within a record
(offset-safe if two segments share a record — they should not,
but the order costs nothing), cluster ClearBits over the whole
begin runlist (already staged), `Deallocate` + ClearBits for
emptied records, then list shrink/collapse as phases 1–2.
Applies to `$EA` (EA carrier) and ADS (xattr carrier); the
segment enumeration helper is shared.

### 4.4 What is not redesigned

The live path is untouched in phases 1–3: `ntfs_attr_rm`,
`ntfs_attr_record_rm`, `ntfs_mft_record_free` keep their order
and synchronous write. Journaling describes the net effect at
finish, as every carrier does. Deferring the record-free write
(phase 4 evaluation) is the only change that would close the
pre-commit window (§5.1), and it touches allocator reuse,
rollback paths in `ntfs_mft_record_free`, and the unlink
carrier's evict-time free — a separate design if phase 0/1
evidence says the remaining window matters beyond the §3.6
class already accepted.

## 5. Crash / replay consequences

### 5.1 Windows, honestly

- **Crash during live mutation, before finish/commit:** torn
  exactly as today if an extent was freed sync-written and the
  base is stale. Journaling cannot help; no transaction exists
  yet. This window shrinks from [record-free … force-write] to
  [record-free … commit append] — the commit immediately follows
  the mutation in the same syscall, the force-write after it —
  but it does not vanish. Same class as the §3.6 microsecond
  forget gap, accepted there; phase 4 is the only closer.
- **Crash after commit, before force-write** (the round-234
  hook snapshot): replay redoes Deletes (skipping any targeting
  the already-free extent, G45), ClearBits, Deallocate (skipped
  if already free, else applied at commit LSN, round 150), list
  shrink/collapse, `$SI`/`$FILE_NAME`. Post-replay: pair gone,
  `ea_get` −61, ntfsck clean. **This is the window phases 1–2
  close**, and the hook snapshot is the discriminating test.
- **Crash after force-write:** replay skips via MR_LSN stamps
  (base) and already-free/already-applied effects (extent,
  bitmaps are idempotent bit ops).
- **Append-before-commit-mark:** replay undoes in reverse:
  list restored (phase 2, value bytes from the old→old update),
  extent Initialized from begin bytes, info and `$EA` headers
  re-created, bits re-set. Cluster contents are not restored
  (§2.4, pre-existing).
- **Second replay:** no-op — Deletes target a free/absent
  attribute in a record at/past LSN or already free; bit ops
  idempotent; Deallocate already-free skip.

### 5.2 Abort and abort-undo (rounds 199–206)

- Stage failure after some Deletes staged: staged buffer
  discarded, nothing appended; abort-append comp transaction
  clears exactly the ledger's allocated bits (a pure removal
  allocates none, so typically plain abort); force-write lands
  the live removal and forgets any comp transaction. Unchanged.
- `mft_ext_nstaged` accounting: removal staging is not `$MFT`
  extension staging; do not set it. If a removal also grew
  `$MFT` (it cannot — removal frees records; D7 growth staging
  from rounds 228–230 is orthogonal and its classifier runs
  first in finish, unchanged).
- Failed live teardown (`$EA` restored after info-removal
  failure): handler aborts before finish staging; the restore's
  allocations are ledgered and comp-cleared on replay, as today.
- Commit: ledger ends, no comp transaction; freed bits are
  owned by the committed ClearBits records. The live allocator
  may reuse freed clusters/records in later ops; replay order
  (log order) keeps the ClearBits before any later SetBits for
  the same bits, and round-150 deferral guards record reuse.

## 6. Interaction with the round-236–239 force-write gates

**No gate is retired.** Per carrier:

- **EA handler (239):** gate fires on extent-count change,
  ledger allocation, or unjournaled mutation. A journaled split
  teardown still shrinks the extent count, so the force-write
  still runs after commit — landing layout, forgetting any comp
  transaction, flushing bitmaps. It becomes belt-and-braces for
  this shape, exactly as the D7 design kept the EA force-write
  after growth journaling. Narrowing the gate to
  unjournaled-only is a phase-4 measured decision (it must not
  break comp-txn forget or the value-cluster durability the log
  does not provide); do not fold it into phases 1–3.
- **Removexattr (237) / setxattr (238):** gates fire on
  unjournaled mutation; journaled ADS removal already does not
  fire them. Phase 2/3 widen what journals; gate logic
  unchanged. Begin-NULL shapes (symlink/special) remain
  unjournaled and gate-covered.
- **Setattr (236):** untouched; no removal path routes there.

The pre-force-write hook snapshot remains the test discriminator
precisely because the gate still fires: hook copy = post-commit,
pre-force-write.

## 7. What stays fail-closed to unjournaled, and why

1. **Half-pair or mixed begin state** (one half present): begin
   cannot describe it; rounds 224/225 tolerate it live, the
   journal refuses. Unchanged.
2. **Symlink / special file / no writer:** begin NULL by carrier
   scope. Force-write gates (237–239) are the net. Widening
   carrier scope is a separate decision.
3. **Compressed/encrypted ADS removal:** `stage_xattr_ads`
   refuses; cluster accounting differs. Unchanged.
4. **Conversion staged in a remove op:** refused today
   (`conv_staged`), not a live shape. Unchanged.
5. **List collapse until phase 2; multi-segment until phase 3:**
   abort `-ENOENT` as today, force-write net. Staging a
   narrower shape than the live op performed would log a layout
   the volume no longer has.
6. **Freed record holding neither half / segment count over
   cap / snapshot failure / moved list header:** undescribable
   from the begin snapshot → abort. Imprecision fails closed.
7. **Maintenance paths** (WSL strip, symlink migration, orphan
   cleanup): no carrier; best-effort, idempotent on next mount.
   Recorded, not fixed here.
8. **Pre-commit crash window** (§5.1): not fail-closed, just
   unclosable by staging; phase 4 evaluates the live-path
   change that could close it.

## 8. Phased implementation plan

One defect per commit. Each phase: full pre-push gate 8/8 (read
the summary line; state run number honestly), crash suite,
negative control reverting only the phase's staging, pins =
hook value + log-walk record set + `records_redone` + second
replay 0 + post-replay read-back + STRICT ntfsck (bitmap-lag
allowance only where the test comment proves lag, per round
225's lesson).

### Phase 0 — Probe / re-measurement (no driver change)

- Re-run round-221 fixture F and round-234 S3/S8 at live head;
  confirm hook snapshot still tears (redone 0, ntfsck 4,
  `ea_get` −5) and record the exact log-walk.
- Measure list collapse in isolation: single-record listed EA
  removal and ADS removal that collapse the list — does the
  transaction abort (`-ENOENT` list update), what does the hook
  snapshot replay to? Confirm or correct §2.2(3).
- Measure ADS extent-sole removal post-replay `$MFT:$BITMAP`
  bit state (leak or landed?) to size the §4.1 xattr mirror.
- Confirm a list-survives split fixture is constructible
  (dummy ADS in the extent record, or second extent attribute)
  for phase 1's test, and a multi-segment `$EA`/ADS fixture
  (fragmented runlist forcing a continuation segment) for
  phase 3. If multi-segment cannot be positioned, phase 3
  closes fixture-infeasible with evidence, fail-closed stands.

### Phase 0 results (round 243, live head cd96d53b2bbd)

Probe-only, no driver change. Evidence: REPORT.md round 243.

- Tear confirmed exactly as §1: split+collapse fixture (info base
  27, $EA extent 32 sole, list 192) hook copy replays redone 0,
  ntfsck 4, ea_get -5; after-op/iput copies consistent (force-write).
  Freed record's $MFT:$BITMAP bit is still 1 post-replay on the hook
  copy, 0 after the op.
- Phase-1 fixture is constructible and is R2, not R1: 20-dummy
  pregrow + 25 resident ADS + EA 1536 puts $EA sole in extent 33
  with the list surviving via extent 32 (1312 -> 1248); hook copy
  tears the same way (redone 26 setup txns, ntfsck 4, ea_get -5),
  bit 33 leaked on the hook copy only.
- List collapse in isolation: only the split shape (above) was
  positioned. Single-record listed EA collapse and ADS-only
  collapse were not positioned despite placement sweeps (ADS-count,
  resident-$DATA size, small-EA-first): extension evacuates
  $FN/$SD/$DATA to the extent and the new attribute header stays or
  lands in the base, so removal never leaves all remaining
  attributes in the base. The round-237 "listed-collapse" shape is
  explained: big ADS header in base, $FN etc. in extent, list
  survives (176 -> 128), no extent freed, journaled removal sound.
  The NULL-list abort in stage_xattr_list_update still stands in
  code and foreign volumes may present the shape; phase 2's fixture
  is the split+collapse shape, shared staging covers the rest.
- ADS extent-sole bit leak: no leak measured on journaled ADS
  removals that free no extent (none positioned freeing one except
  multi-segment, below). The xattr extent-free mirror stays
  unproven either way; phase 1 decides with its R2 staging in hand.
- Multi-segment: ADS fixture feasible (fragmented 64 MiB, ADS
  2 MiB, continuation segment vcn 236 in its own record); its
  removal leaks both bitmaps (ntfsck 4 before-iput and after-iput,
  $Bitmap and $MFT:$BITMAP both differ). $EA multi-segment is
  fixture-infeasible by size cap: EA grow to 65536 fails -EFBIG,
  so $EA holds at most 16 clusters and its runlist cannot overflow
  its record; phase 3 is ADS-only unless a foreign volume proves
  otherwise.
- New symptom for follow-up, not this design: sequential
  extent-sole ADS removals (each filler sole in its own extent)
  succeed once, then fail -EROFS on a stale extent reference and
  set the filesystem read-only.
- Citation drift from the round-225 tree is line numbers only:
  stage_one_free journal.c:13544, stage_xattr_list_update 18997,
  ntfs_journal_ea_begin 19717, stage_ea_info 20765,
  stage_ea_value 20853, stage_ea_split 21218, stage_ea_listed
  21328 (split-removal -ENOENT ~21466), ntfs_journal_ea_finish
  21481. Branch shapes and finish order unchanged.

### Phase 1 — Split EA removal, list survives (R1+R2)

- Begin record snapshots (§4.1); both-absent split branch
  stages Deletes + Deallocate/ClearBits; list collapse still
  aborts. Generalise `stage_one_free` to take the transaction.
- Test `test_journaled_ea_split_pair_remove_journaled`
  (distinct from round-221's after-op test): list-survives
  fixture, pre-force-write hook crash copy; pins hook fires
  (extent shrink), replay redone ≥ 1 with log walk containing
  Delete×2 + ClearBits + Deallocate + list update, second
  replay 0, post-replay `ea_get` −61, pair 0, STRICT ntfsck.
  Negative control: restore the split `-ENOENT` → redone 0,
  ntfsck 4, `ea_get` −5 on the hook copy; after-op copy still
  consistent (force-write), proving the pin discriminates the
  in-syscall window specifically.
- Plus an R1 pin (no record emptied: no Deallocate in walk) and
  an extent-sole ADS pin if the xattr mirror lands here.

### Phase 2 — List collapse (R3, EA + xattr)

- Begin list-header snapshot both carriers; collapse staging
  (§4.2) incl. non-resident old→old value update.
- Tests: round-221 fixture F shape (split + collapse) and ADS
  collapse, hook-copy pins as phase 1; log walk contains
  Delete(list) (+ ClearBits + value update when non-resident —
  separate fixture if positionable, else probe-only with the
  reason recorded). Negative control: collapse staging
  reverted → abort, hook copy tears as phase 0 measured.
- Round-221's existing test keeps passing unchanged (after-op
  consistency); update its comment to name the journaled path.

### Phase 3 — Multi-segment removal (R4)

- Segment enumeration + per-segment Deletes (§4.3), EA and ADS.
- Tests per phase-0 fixture feasibility; pins include segment
  Delete count in walk and emptied continuation-record
  Deallocate. Negative control: first-segment-only staging →
  post-replay list/record inconsistency or ntfsck failure,
  exactly as phase 0 measured.

### Phase 4 — Evaluate only

- Defer `ntfs_mft_record_free` sync write under an open
  transaction: design note with allocator-reuse and rollback
  analysis before any code; or close as accepted §3.6-class
  window with the phase-1–3 window measurements.
- Narrow EA force-write gate to unjournaled-only: only with
  comp-txn-forget and value-durability evidence; default keep.

## 9. GAPS.md

No change proposed here. The split-removal residual is recorded
in REPORT.md (rounds 221/234) and the sweep doc, not as a
`docs/GAPS.md` statement this design can verify from the design
clone; the parent updates the sweep doc on merge/landing. If
`GAPS.md` at live head does carry a split-removal line, phase 1
updates it in the same commit — check at implementation, do not
assert here.

## 10. Open questions, with recommendations

1. **Xattr extent-free mirror in phase 1 or separate?**
   Recommend separate commit after phase 0's bit-leak
   measurement; if no leak, record and drop.
2. **Deallocate undo bytes: begin record vs post-Delete
   record?** Recommend begin bytes (unlink precedent; undo
   composes Delete-undo Creates on top). Post-Delete bytes
   would need finish-time capture of a freed record — racy and
   unnecessary.
3. **List-collapse order vs Deallocate (§4.2)?** Recommend
   Deletes → Deallocate → Delete(list); pin in walk assertion.
4. **Segment cap (phase 3)?** Recommend 8, matching extension
   staging; beyond fails closed to force-write.
5. **Retire any force-write?** Recommend no (§6); phase 4
   evaluates with evidence.
6. **Pre-commit window (§5.1)?** Recommend accept through
   phases 1–3 (same class as §3.6), phase 4 design note decides
   whether deferring the record-free write is worth its
   allocator/rollback risk.

### Phase 4 results (round 247, live head b899322ee395)

Evaluate-only; no driver change landed. Probe `tmp/probe_r247.c`
(shapes A/B/D/E + timing, evidence REPORT.md round 247) plus a
local naive-deferral experiment, reverted byte-identical
(SHA-256 verified).

**Window characterisation.** Split-collapse removal (fixture A):
total op 0.40–0.50 ms, pre-force-write-hook segment (mutation +
staging + commit append/sync) 0.31–0.36 ms, force-write segment
0.05–0.14 ms (5 runs, VM image; one 3.5 ms pre-hook outlier).
The [record-free … commit append] tear window is a subset of the
pre-hook segment. Hook copies (post-commit, pre-force-write) for
split-survives (B) and split-collapse (A) replay clean
(redone 97/11, ntfsck 0, `ea_get` −61): phases 1–2 close the
post-commit window as designed. The pre-commit window remains
exactly as §5.1 states.

**(1) Defer `ntfs_mft_record_free`'s write under an open
transaction — DEFER to its own design round; do not fold in,
do not close as accepted.** The naive form (skip
`write_mft_record` when `log_txn_open > 0`) was measured: hook
and after-op copies still replay clean (redone 13/10 vs 11/2 —
replay's Deallocate does the work), but the freed record's bytes
never land: after op + iput + unmount, record 32 is still
in-use on disk (flags 1, sequence 1, used 136) with its
`$MFT:$BITMAP` bit clear. ntfsck tolerates the orphan, but the
sequence bump is lost, so allocator reuse of the record can
preserve sequence 1 and alias a stale mft reference — a new
hazard traded for the tear. The mrec is a private buffer, not
the folio slot, so skipping the write orphans the freed bytes
with no owner to flush them. A correct deferral must instead
copy the freed bytes into the $MFT folio slot and mark the
folio dirty (the $MFT writeback path already defers while a
transaction is open, and the coalescer is skipped then), so the
bytes land after commit/abort and survive clean unmount. That
design must audit, per caller class: extent free in
`ntfs_attr_record_rm` (EA/ADS/list collapse), alloc-rollback
frees in `ntfs_attr_add`/`ntfs_attr_extend`/record-move (record
allocated in the same op, compensating-transaction interplay),
base-record free at evict/create-rollback (usually no open
transaction; BeingDeleted writeback blocking), the
keep-reserved $MFT records 12–15, bitmap-clear rollback inside
`ntfs_mft_record_free` (folio slot must be restored too),
sibling direct writes whose bio chunk spans the freed slot, and
allocator reuse before the folio flushes (single folio, latest
bytes win — to be pinned). Blast radius is every carrier that
frees a record under an open transaction, not just EA removal.
That is a design + implementation round of its own; the window
it closes is real (torn list, ntfsck 4, `ea_get` −5 on a crash
inside ~0.3 ms of one syscall), so it stays open as a follow-up
rather than closing as §3.6-accepted.

**(2) Narrow the EA force-write gate to unjournaled-only —
KEEP the gate; close as not-needed.** What narrowing would
save is measured above: ~0.05–0.14 ms of a ~0.4 ms op on this
VM. What it would cost, measured: a created non-resident $EA
(8192 bytes, and the split 1536 shape) at the hook snapshot —
the exact crash state under a narrowed gate — replays
consistent (ntfsck 0) but the acknowledged value is gone
(`ea_get` −61, pair present): the created branch stages
SetBits but never flushes value bytes (conversion/update
branches flush before commit; resident values ride the log).
Narrowing also defers compensating-transaction forget from
every allocated EA op to sync/next force-write, re-opening the
round-192 forget ordering the gate exists to close, and stops
landing the $MFT layout/bitmaps the D7 and abort-undo designs
rely on the force-write for. A removal-only narrowing
(journaled shrink, no allocation, no unforgotten compensating
transaction) is the only shape the hook evidence supports, and
its benefit does not justify the extra gate state. Default
keep (§6/§10 Q5) stands, now with measurements.
