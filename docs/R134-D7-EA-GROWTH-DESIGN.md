# Staging `$MFT` growth inside the EA class — design

Round-134 follow-up (a) (D7). Round 134(a).

## 0. Summary

Round 134 filed this follow-up on 8 Dec 2026: a direct non-resident
pair CREATE allocates an `$MFT` record mid-op, the EA class stages no
`$MFT` sizes or pairs, so the growth check aborts the whole EA
transaction to unjournaled (D7) and the EA is lost on a crash during
the op. Round 194 judged a full port of the create class's growth
staging "not safely doable in one round". Round 219 identified the
narrower opening: when the growth is **data_size-only** — allocated
size, `$MFT:$BITMAP`, and `$ATTRIBUTE_LIST` all unchanged — stage just
the `$MFT` `$DATA` SetNewAttributeSizes and continue.

**Verdict: accept the round-219 proposal, with three refinements
(§4).** The data_size-only shape is stageable with one log record,
reusing the create class's existing sizes-staging helper, and it is
the common case (11 of 16 allocations on round 219's measurement).
The remaining shapes are stageable too, in order of increasing
snapshot need — allocation growth (§6, phase 2), list
conversion/growth with repack eviction (§6, phase 3) — and the design
phases them so each commit adds exactly the snapshot its staging
needs. What stays fail-closed is everything the begin snapshot cannot
describe (§7): segment moves, segment-count changes beyond +1, and
any shape past the landed phases.

Nothing here changes the abort-undo carrier work (rounds 199–206):
on commit the ledger ends and the record's bit is owned; on abort
after growth staging, the abort-append clears exactly the aborted
op's bits and `mft_ext_unjournaled` is set so the next begin
force-writes the layout (§5).

This is a docs-only design round. No driver code changes in this
round; the implementation phases in §6 are for the parent to
schedule, one defect per commit.

## 1. The gap, measured

The fixture is round 219's fixture A: fresh 16 MiB image,
`user.big` 1536 bytes on a fresh pair-less file. `$MFT` scalars
before the op: `alloc=45056 size=33792 bmp_alloc=4096 bmp_size=8
list_len=0`; after: `alloc=45056` **size=34816** (others unchanged).
One record grew the `$MFT` data_size by 1024 bytes (record 33,
landing just past the data_size high-water) while allocated_size
did not move — the data_size-only shape, defined exactly by the
five-scalar comparison in §2.

What happens today, measured across rounds 191/194/195/219:

- The growth check fires (`stage_ea_mft_extension` returns
  `-EAGAIN`, test hook `ntfs_test_ea_mft_ext_err == -EAGAIN`);
  `vol->mft_ext_unjournaled` is set (round 191) and the whole EA
  transaction aborts. Nothing is staged (`nstaged=0`).
- Crash **during** the op: the EA is lost (`ea_get` −61 ENODATA);
  replay redoes 0 (the aborted transaction is forgotten).
- Crash **after** the op: the EA survives via the round-194 op-end
  force-write. The force-write lands the layout; the one record it
  never flushes is the `$MFT:$BITMAP` SetBits for the new record
  (round 219 fixture B2: a committed transaction redoes exactly 1
  record on replay — that SetBits).
- The aborted op leaks bitmap bits (1 `$MFT` record + 1 value
  cluster per op, round 192), but the round-200 abort-append
  compensating transaction clears them on replay. The leak is
  bounded and non-destructive; it is not the gap this design
  closes.

The create class does not have this gap: rounds 187–189 staged
`$MFT` growth in the create's transaction (conversion, repack
eviction, growth), and a growing create now commits. The EA class
is the remaining carrier. Round 194's force-write is a durability
net for the completed op, not a substitute for journaling: it does
not protect the EA against a crash *during* the op, and it is the
reason the EA is "lost on crash by design" today.

## 2. The current code

All line numbers are `core/vfs/journal.c` at head `03eebdf6dfe2`
(round 225), unless stated.

### 2.1 The D7 check

`stage_ea_mft_extension` (line 19882) opens with the growth check.
Before any extension staging, it compares five live `$MFT` scalars
against the EA begin snapshot:

| live value | begin snapshot (`struct ntfs_journal_ea`) |
|---|---|
| `mft_ni->allocated_size` | `et->mft_data_alloc` |
| `i_size_read(vol->mft_ino)` | `et->mft_data_size` |
| `bmp_ni->allocated_size` | `et->mft_bmp_alloc` |
| `i_size_read(vol->mftbmp_ino)` | `et->mft_bmp_size` |
| `mft_ni->attr_list_size` | `et->mft_list_len` |

Any difference sets `vol->mft_ext_unjournaled = true` (round 191)
and returns `-EAGAIN`; the whole EA transaction aborts to
unjournaled. The check runs only `if (ni->attr_list)` — no list, no
check, return 0. The scalars are read without the `$MFT` lock;
imprecision fails closed (a spurious abort). `data_size` is
`i_size_read()`, not `ni->data_size` — the allocator never updates
`ni->data_size` (measured round 115: growth 33792→34816 is invisible
to `ni->data_size`).

`ntfs_journal_ea_begin` (line 19562) snapshots those five scalars,
plus `list_old` (the file's `$ATTRIBUTE_LIST` value), `rec_old`
(base record used bytes), pair snapshots, and `had_list`. Every
field is initialised at begin (`kmalloc` does not zero).

**The structural gap: the EA begin does NOT snapshot `$MFT`'s own
`$DATA`/`$BITMAP` segments** — unlike the create class, which
carries `t->snap_data`, `t->snap_bmp`, `t->snap_list`, and
`t->list_len_delta` (`struct ntfs_journal_txn`). The five scalars
can *detect* growth; they cannot *describe* it. Every phase in §6
adds exactly the segment snapshot its staging needs, and no more.

### 2.2 Finish order

`ntfs_journal_ea_finish` (line 20887): `stage_ea_mft_extension`
first (sets test hook `ntfs_test_ea_mft_ext_err` to its return),
then `$SI` (`stage_si_36`), then the file's list-value update if
the file's list grew, then the pair stage — **skipped when
`et->ext_staged` and the pair was created by this op** (both halves
ride the Initializes, round 115 G61); else `stage_ea_listed`
(`had_list`) or `stage_ea`. Then the list-value update if the list
shrank/changed, then the parent `$FILE_NAME`, then commit (an empty
transaction aborts instead). Any stage error goes to
`ntfs_journal_ea_abort` and returns 0 — the op proceeds
unjournaled.

After the growth check, `stage_ea_mft_extension` collects new
extents via `list_collect_new_extents` (cap 8); no new extent →
return 0. Then: whole-record **Initialize** per new extent (mapped
via `map_extent_mft_record(ni, mref)` — round 94, never
`map_mft_seg_record` for file extents); **base record wholesale
replace** (Deallocate with `rec_old` undo + Initialize with live
bytes, the G40a pattern — Delete+Create of moved attributes would
shift base `link_count` 1→0); non-resident list value via
`stage_list_value` (a resident list rides the base Initialize);
**`$MFT:$BITMAP` SetBits per new record last** (the create class's
order). It sets `et->mft_ext_nstaged` (records staged) and
`et->ext_staged = true`.

### 2.3 Abort and commit

`ntfs_journal_ea_abort` (line 19790): if `et->mft_ext_nstaged`,
set `mft_ext_unjournaled`. Then abort-append the allocation
ledger's compensating undo as an ACTIVE transaction
(`ntfs_journal_abort_append_comp`, round 200); if that is skipped
(no/empty/incomplete ledger, staging failure, full comp-tid list),
plain `ntfs_log_txn_abort`. Ledger end, `log_txn_open` decrement,
unlock.

`ntfs_journal_ea_commit` (~line 19828): `ntfs_log_txn_commit`,
stamps MR_LSN into the file's base record and extents
(`stamp_mr_lsn_extents`), ledger end. **It does not stamp record
0.** That matters as soon as a staged record touches record 0
(§4, refinement (c)); the create class's commit stamps record 0
via `stamp_mft0_mft_lsn` (line 2119, called at line 2262).

### 2.4 Create-class helpers available for reuse

The create class already stages every record shape the EA class
needs. The EA phases reuse them, they do not re-implement them:

- `stage_mft_attr_seg` (line 4439): stages one `$MFT` attribute
  segment against its snapshot. It stages UpdateMappingPairs
  **only when the pairs bytes differ**, and SetNewAttributeSizes
  (via `ntfs_log_txn_set_attr_sizes`,
  `core/logfile/logfile_write.c:2230`) **only when the sizes
  differ** — and only for the first segment (`lowest_vcn == 0`,
  since sizes live in the first segment's header only, round 55).
  This is the exact record phase 1 needs: for a data_size-only
  growth, pairs are unchanged, so exactly one SetNewAttributeSizes
  is staged, with the begin sizes as its undo payload.
- `stage_mft_attr` (line 5030): re-resolves the live segments and
  stages each against its snapshot. Tolerates `n_live == n_snaps`
  or `n_snaps + 1` (a trailing appended segment is tolerated but
  **not** staged here — the caller stages its Initialize first,
  because replay's redo loads the attribute through its
  `$ATTRIBUTE_LIST` and the list conversion is what first names
  the new segment). Any other segment-count mismatch → `-ENOENT`.
  The D5 roff allowance (`list_len_delta` minus the evicted
  length) and the repack-moved-segment tolerance live here and in
  `stage_mft_attr_seg`.
- `stage_mft_new_segment` (line 4929): stages a fresh `$MFT`
  `$DATA`/`$BITMAP` segment as a whole-record Initialize, plus
  the new extent record's `$MFT:$BITMAP` bit (round 188 — the
  create path stages the bit only for the file's own record; the
  `$MFT` extent record's bit would otherwise stay clear and
  ntfsck reports `Inode(0:b0)`, measured on the conversion
  sweep's cut 50). `stage_mft_new_data_segment` (line 10665)
  calls it once per transaction for exactly +1 segment, else
  `-ENOENT`.
- `stage_mft_extension_bitmap` (line 10085): volume-`$Bitmap`
  SetBits for `$MFT` `$DATA` clusters beyond `old_clusters =
  snap_data[0].alloc >> cluster_size_bits`; tolerates the +1
  segment shape (round 188).
- `stage_mft_list_value` (~line 10157): stages the `$MFT` list's
  non-resident value update as a first-diff tail (backed off,
  sector-aligned down) with real undo from `snap_list.val`;
  needs record 0 unmapped on entry (maps it itself). Returns
  `-EAGAIN` when it cannot describe the update.
- `stage_mft_repack_eviction` (round 189, phase 2): stages the
  record-0 repack — Initialize(extent) → Delete-keep-link
  (`$FILE_NAME`, opcode `0x26`) → Delete (`$BITMAP`) →
  Create (`$ATTRIBUTE_LIST`) — with new opcodes
  `LOP_DeleteAttributeKeepLink 0x26` /
  `LOP_CreateAttributeKeepLink 0x27` (a plain Delete of
  `$FILE_NAME` would shift base link_count 1→0, ntfsck orphan
  error — measured). Already-evicted-at-begin attributes stage
  nothing. Known limitation, inherited by any EA phase that
  reuses it: a moved `$BITMAP` segment whose pairs/sizes differ
  from snapshot aborts `-ENOENT`.
- `snapshot_mft_attr` (line 745) and `struct mft_attr_snapshot`
  (line 55: `alloc, valid, data, total`, `mft_no`, `lowest_vcn`,
  `attr_off`, `pairs_off`, `pairs_len`, `flags`, `name_off`,
  `pairs`): the begin snapshot type the EA carrier needs to
  adopt. `struct mft_list_snapshot` (line 69) is the list
  snapshot type phase 3 needs.
- `ntfs_journal_create_mft_sizes` (~line 10690) is the create
  class's staging order, and the EA phases follow it:
  repack eviction → new data segment → list →
  `stage_mft_attr(AT_DATA)` → `stage_mft_attr(AT_BITMAP)` →
  extension bitmap. `mft_ext_nstaged` is assigned on all outcomes
  **except** `-EAGAIN` (the caller does the D7 sync there; the
  flag must stay clear).

## 3. Growth shapes the EA class can hit

Classified by the five begin scalars (§2.1) plus the live segment
structure. The file's own new extent record and `$MFT`'s own new
segment extent are different records; the EA extension staging
already stages the file's extents — the shapes below are about
`$MFT` itself.

| shape | scalars changed | what changed on disk | stageable? |
|---|---|---|---|
| **S0** no growth | none | nothing | n/a — current behaviour |
| **S1** data_size-only | `mft_data_size` only | `$MFT` `$DATA` data_size grew by one record; no new clusters, pairs unchanged, `$MFT:$BITMAP` and list unchanged | **yes — phase 1** |
| **S2** allocation growth, list unchanged | `mft_data_alloc` (+ `mft_data_size`); `mft_bmp_*` maybe | `$MFT` `$DATA` runs gained clusters; pairs changed | **yes — phase 2** |
| **S2b** allocation growth + `$MFT:$BITMAP` growth | S2 + `mft_bmp_alloc`/`mft_bmp_size` | as S2, plus the `$BITMAP` attribute's pairs/sizes changed | **yes — phase 2**, folded in |
| **S3** list change | `mft_list_len` (+ any of the above) | `$ATTRIBUTE_LIST` converted resident→non-resident, or grew; `$DATA`/`$BITMAP` roffs shifted (D5); possibly repack eviction of `$FILE_NAME`/`$BITMAP` out of record 0 | **yes — phase 3**, hardest |
| **S4** new `$MFT` `$DATA` segment | segment count +1 (accompanies S2/S3) | the runlist no longer fits record 0; a new segment lives in a fresh `$MFT` extent record | **yes — with phase 2/3**, via `stage_mft_new_data_segment`, staged **before** any list conversion (round-188 ordering) |
| **S5** `$MFT:$BITMAP` growth alone | `mft_bmp_alloc`/`mft_bmp_size` only | the bitmap attribute grew (record count crossed a byte boundary with no `$DATA` alloc change) | **closed — phase 4, round 231: NOT NEEDED** (0/1912 EA ops measured; bitmap growth always accompanies `$DATA` growth, §8 phase 4) |

Boundary cases that are **not** S1, by construction of the
classifier:

- **The 8-record bitmap boundary.** `$MFT:$BITMAP` data_size is
  `ceil(record_count / 8)` bytes, but the bitmap grows in 8-byte
  steps (`ntfs_mft_bitmap_extend_initialized_nolock` adds 8, so
  64→65 records moves bmp_size 8→16, not 8→9 as first written
  here — corrected round 231). When data_size growth crosses a
  multiple of 8 records, `mft_bmp_size` changes too. The phase-1
  classifier requires bmp scalars unchanged, so this shape fails
  phase 1 and aborts `-EAGAIN` exactly as today. It is an S5
  shape, not a missed S1. (After phase 2 landed it commits as
  S2 instead — measured round 231: every bmp-moved op was S2,
  hook 0.)
- **Combinations.** S2+S3 is the round-187 conversion case
  (alloc + list + segment, all in one op); it is phase 3, not
  phase 1 or 2. The classifier must test the shapes in order
  (S1 first, then S2, then S3) and take the *most general* shape
  present — never stage a narrower shape when a wider one is
  also present, or the staged records would describe a layout
  the live volume no longer has.

## 4. The round-219 proposal: accepted, with three refinements

Round 219's proposal: when the growth is data_size-only
(allocated_size, `$MFT:$BITMAP`, list all unchanged — "the common
case, 11 of 16 allocations"), stage just the `$MFT` `$DATA`
SetNewAttributeSizes and continue instead of aborting.

**Accepted.** The evidence in the code:

1. `stage_mft_attr_seg` (§2.4) already stages exactly this
   record, and only this record, when pairs are unchanged and
   only sizes differ — the sizes-only path is not a new writer,
   it is the create class's existing decision tree reached with
   a one-segment snapshot.
2. The undo payload exists: the begin sizes, which the EA
   carrier must newly snapshot (§4, refinement (b)). The redo
   is absolute sizes, so it is idempotent across replays.
3. The record is staged before the extension staging that
   follows it, matching the create class's principle that
   layout records precede the records staged against the new
   layout.
4. The frequency claim (11/16) is round 219's measurement on its
   fixtures; phase 0 re-measures it on the live head before
   implementation (§6.1). Even if the true frequency is lower,
   S1 is the only shape stageable without a segment snapshot
   beyond segment 0, so it is the right first phase either way.

**Refinement (a) — the classifier is the five-scalar comparison,
not a name.** "Data_size-only" must mean: `mft_data_size` grew
and `mft_data_alloc`, `mft_bmp_alloc`, `mft_bmp_size`, and
`mft_list_len` are all unchanged. The 8-record bitmap boundary
(§3) is excluded by that comparison, not by a separate check.
Anything else → `-EAGAIN` as today, flag set, no staging.

**Refinement (b) — the EA begin must snapshot `$MFT` `$DATA`
segment 0.** The five scalars cannot supply the sizes record's
undo payload. Add one `struct mft_attr_snapshot` for `$DATA`
segment 0 at EA begin (reuse `snapshot_mft_attr` on record 0),
freed on all begin/abort/commit paths alongside the existing
snapshots. This is also the seed of phase 2: the same snapshot
type, extended to all segments, is what pairs staging needs —
so phase 1's begin change is not throwaway work.

**Refinement (c) — the EA commit must stamp record 0's MR_LSN.**
The sizes record touches record 0, and the EA commit currently
stamps only the file's base record and extents
(`stamp_mr_lsn_extents`). Reuse `stamp_mft0_mft_lsn` (line 2119)
at the EA commit, mirroring the create commit (line 2262).
Strictly, replay's apply stamps each touched record's MR_LSN
itself (round 187 §5), so a second replay would skip the sizes
record even without the commit stamp, and the record is
idempotent (absolute sizes) if re-applied. The stamp is still
specified: it is cheap, unconditional, and it is what keeps the
create class's post-commit flush + crash case from re-applying
pre-shift records onto a shifted record — the same hazard
exists here in the S3 case, where the list conversion moves
`$DATA` (0x130 → 0xe0 in the round-55 fixture) and a stale roff
is no longer an attribute boundary.

Two further specifications for the implementation round:

- **Ordering:** the sizes record is staged inside
  `stage_ea_mft_extension`, before the extension staging (the
  layout record precedes the records staged against the new
  layout). The growth check becomes a classifier: S1 → stage
  sizes and continue; anything else → `-EAGAIN` as today.
- **`nstaged` accounting:** the sizes record must contribute to
  `et->mft_ext_nstaged`, so that if a *later* stage site fails
  after growth staging, `ntfs_journal_ea_abort` sets
  `mft_ext_unjournaled` (the create class's rule: `mft_ext_nstaged`
  is assigned on all outcomes except `-EAGAIN`, where the caller
  does the D7 sync and the flag must stay clear).

**The concurrent-growth window** is the same accepted window as
round 187 §5 for the create class: `log_txn_lock` serialises
journaled operations against each other, so a concurrent
*journaled* growth cannot interleave inside the begin→staging
window. A concurrent *unjournaled* growth folded into the
absolute sizes records stays redo-correct; its undo would restore
the pre-growth sizes only under a simultaneous crash in a
microscopic window. Accepted, same as the create class — not a
reason to fail phase 1 closed.

## 5. Crash / replay consequences, per choice

### 5.1 Today (all shapes) — the baseline

- Crash during the op, before the op-end force-write: EA lost
  (−61), replay redoes 0, the aborted transaction is forgotten.
  The round-200 abort-append comp transaction clears the leaked
  bits on replay.
- Crash after the op: EA survives via the round-194 force-write.
- Crash between the layout flush and the bitmap flush (the §3.6
  microsecond forget gap, round 221 residual): the layout is on
  disk, the new record's `$MFT:$BITMAP` bit may not be — the
  round-219 fixture B2 shape (replay redoes 1 record, the
  SetBits). ntfsck reports the lag; it is a pre-existing,
  transient under-claim, not introduced by this design.

### 5.2 Phase 1 (S1) — what changes

- Crash during the op, before commit: unchanged from today —
  the staged sizes record is discarded with the staged buffer
  (`ntfs_log_txn_abort` frees it; nothing was ever appended),
  the EA is lost, the abort-append clears the bits. The sizes
  record's undo payload is never exercised on this path.
- Crash after commit, before the force-write: replay redoes the
  sizes record + the extension Initializes + the pair + the
  `$MFT:$BITMAP` SetBits. **The EA survives.** This is the whole
  point of phase 1: the crash window that loses the EA today
  shrinks to the pre-commit window only.
- Crash after the force-write: same, with replay skipping via
  the MR_LSN stamps (§4, refinement (c)).
- The undo payload (begin sizes) is exercised only in the
  standard append-before-commit-mark window: a crash after the
  log records are appended but before the commit mark leaves
  records in the log for an uncommitted transaction, and replay
  undoes them — restoring the begin sizes and, via the extension
  records' undo, deallocating the record. The sizes undo and the
  extension undo compose because both describe the same begin
  state.
- The sizes record is absolute, so a second replay re-applying
  it is harmless even if the MR_LSN stamp is missed.

### 5.3 Phases 2–3 — what changes

Same pattern as §5.2, with more records in the transaction:
pairs records (UpdateMappingPairs, undo = begin pairs),
volume-`$Bitmap` SetBits (undo = ClearBits, handled by the log
writer), list-value records (undo = begin list bytes), repack
records (undo = the reverse move, round 189's ordering). The
create class already proves each of these records replays and
undoes correctly; the EA phases do not invent new record types,
they route the EA carrier through the same helpers. The
ordering constraint from round 188 carries over unchanged: a
new-segment Initialize is staged **before** any list conversion
(replay's redo loads the attribute through its `$ATTRIBUTE_LIST`,
and the list conversion is what first names the new segment),
and pairs/sizes records are staged **after** the list conversion
(they carry live roffs).

### 5.4 Fail-closed shapes — what does not change

Any shape the classifier rejects (§7) behaves exactly as today:
`-EAGAIN`, flag set, abort, op-end force-write, EA lost only on
a crash during the op, bits cleared by the abort-append. No new
crash window is introduced by *not* staging a shape.

## 6. Interaction with the abort-undo carrier work (rounds 199–206)

The ledger, abort-append, force-write, and forget are unchanged
by this design. The interactions, per path:

- **Commit path.** The ledger (round 199) records the
  `$MFT` record allocation at `ntfs_mft_record_alloc`, as it does
  today. When the EA transaction commits (phases 1–3), the ledger
  ends at commit and no comp transaction is appended — the
  record's bit is correctly owned, because the committed
  transaction's `$MFT:$BITMAP` SetBits is in the log and the
  replay sets it. This is the same ownership the create class
  already has.
- **Abort-after-staging path.** If a later stage site fails after
  the growth records are staged, `ntfs_journal_ea_abort` runs
  the round-200 abort-append, clearing exactly the aborted op's
  bits. The staged growth records are discarded with the staged
  buffer, so the on-disk `$MFT` sizes stay old — which matches
  the cleared bits. The layout exists in memory only, and
  `mft_ext_unjournaled` is set (§4, `nstaged` accounting), so
  the next begin force-writes it. No new bit state is created.
- **Forget protocol.** Unchanged. The op-end force-write still
  lands the layout, and the comp-txn forget ordering (after the
  layout flush *and* after the bitmap flush) is unaffected,
  because the phases do not change which bits the ledger tracks.
  The force-write gate (round 194/202, fires on extent-count
  change) stays as-is: with the growth journaled, the force-write
  is belt-and-braces for the layout and still the durability net
  for the `$EA` value clusters themselves, which the log does not
  flush. Do not remove it in any phase.
- **What the phases must not do.** No phase may stage a bit
  the ledger also tracks in a way that double-counts it, and no
  phase may clear a bit on the live path (round 192's rejection:
  the op succeeded live, unjournaled — clearing would let the
  allocator reuse live-referenced bits). The new-segment
  Initialize's `$MFT:$BITMAP` bit (`stage_mft_new_segment`)
  is staged, not set live; the live bit is set by the allocator
  as today.

## 7. What stays fail-closed to unjournaled, and why

The classifier rejects — `-EAGAIN`, flag set, abort, force-write
— every shape it cannot describe from the begin snapshot. The
list, with the reason each is undescribable rather than merely
unimplemented:

1. **Any shape beyond the landed phases.** Phase 1 accepts S1
   only; S2/S3/S5 abort until their phase lands. This is
   deliberate: staging a narrower shape when a wider one is
   present would log records describing a layout the live volume
   no longer has.
2. **Segment-count change greater than +1.** `stage_mft_attr`
   tolerates exactly one trailing appended segment; +2 or more
   means the allocator grew `$MFT` twice inside the window, and
   the snapshot cannot name the intermediate state.
3. **A segment that moved or vanished mid-op.**
   `stage_mft_attr_seg` returns `-ENOENT` when the live segment
   is not where the snapshot says it is (other than the
   repack-tolerated move, below). A moved segment's content
   cannot be staged from a stale snapshot.
4. **A repack-moved segment whose pairs or sizes differ from
   snapshot.** The round-189 tolerance covers a moved segment
   whose content is unchanged (the move itself is carried by the
   list Create and the extent Initialize). A content change in a
   moved segment is undescribable here — `-ENOENT`.
5. **A D5-unexplainable roff shift.** `stage_mft_attr_seg`
   allows the roff to move only by the staged list growth minus
   the evicted length. Any other shift returns `-EAGAIN` (when
   the list changed in this transaction) or `-ENOENT` — the
   replay cannot apply a record whose roff is not an attribute
   boundary.
6. **A moved `$BITMAP` segment whose pairs/sizes differ.**
   The round-189 known limitation, inherited by any EA phase
   that reuses `stage_mft_repack_eviction`. The `$BITMAP`
   attribute lives in record 0 in the common case; the moved
   case is rare, and failing it closed is safe.
7. **The xattr class.** Out of scope: the xattr carrier
   (`stage_xattr_mft_extension`) is a separate carrier with its
   own growth check (round 191: it also returns `-EAGAIN`, and
   its op-end force-write covers it). The helpers built here are
   shared, so a later round may port the same classifier to
   xattr, but this design does not stage xattr growth and no
   phase here touches xattr code.
8. **The split-pair EA removal** (round-221 follow-up (a)) is a
   separate design round. It is a different gap (journaling a
   removal, not growth staging) and is not folded into any
   phase here.

## 8. Phased implementation plan

One defect per commit, in this order. Each phase lands only on
its own test pins plus a negative control that fails without the
fix and passes with it (the round-134/188/189 pattern). Each
phase re-runs the full pre-push gate (8/8) and the crash suite.

### Phase 0 — Probe / re-measurement (no driver change, or a probe only)

- Re-measure shape frequencies on the live head: run the
  round-219 fixtures (fixture A data_size-only; fixture B2
  freed-pool commit) plus a longer allocation sequence (create
  ~100 files, `ea_set user.big` 1536 on each) and count, per
  op, which of the five scalars changed. Confirm or correct
  round 219's 11/16 figure and record the S2/S3/S5 rates — the
  phase-2/3 priority depends on them.
- Probe: verify `stage_mft_attr_seg`'s sizes-only path stages
  exactly one SetNewAttributeSizes for the S1 fixture (a probe
  that calls the helper against a one-segment snapshot, or a
  diagnostic build that logs the staged record count). If the
  helper stages anything else for the S1 shape, phase 1's
  premise is wrong and the design must be revised before any
  driver change.

### Phase 1 — S1 data_size-only (the round-219 proposal, §4)

- **Begin:** snapshot `$MFT` `$DATA` segment 0 into a new
  `struct mft_attr_snapshot` field on `struct ntfs_journal_ea`
  (reuse `snapshot_mft_attr` on record 0); free it on all
  begin/abort/commit paths.
- **Finish:** in `stage_ea_mft_extension`, turn the growth check
  into a classifier — S1 (only `mft_data_size` changed) stages
  the sizes record (reuse `stage_mft_attr` with the one-segment
  snapshot, or `stage_mft_attr_seg` directly; the implementation
  round decides which call shape is cleaner) and continues into
  the existing extension staging; anything else returns
  `-EAGAIN` as today. The sizes record contributes to
  `et->mft_ext_nstaged`.
- **Commit:** stamp record 0's MR_LSN via `stamp_mft0_mft_lsn`.
- **Tests (new, `core/tests/test_crash.c`):**
  `test_journaled_ea_mft_growth_sizes_journaled` on the
  round-219 fixture A shape — pins: hook `== 0` (not `-EAGAIN`),
  live `ea_get` 1536, crash+replay err 0, `records_redone >= 1`,
  second replay redoes 0, post-replay `ea_get` 1536 all 'B',
  ntfsck clean. Negative control: sizes staging reverted → hook
  `-EAGAIN`, EA lost on crash (`ea_get` −61), replay redone 0.
  Plus a bmp-boundary pin: data_size 64→65 records (bmp_size
  8→16, not 8→9 — the bitmap grows in 8-byte steps, corrected
  round 231) still aborts `-EAGAIN` under the phase-1
  classifier — the classifier excludes it. (After phase 2 it
  commits as S2; round 231 measured every bmp-moved op as S2,
  hook 0.)
- **Expected outcome:** the common case commits; the EA survives
  a crash during the op for the first time.

### Phase 2 — S2 allocation growth, list unchanged (+ S2b)

- **Begin:** extend the EA snapshot to the full
  `snap_data`/`snap_bmp` arrays (mirror the `struct
  ntfs_journal_txn` fields on `struct ntfs_journal_ea`, or
  generalise the create helpers to take the snapshot arrays as
  parameters — the implementation round decides; do not
  duplicate the staging logic).
- **Finish:** after the S1 classifier step, S2 stages
  `stage_mft_attr(AT_DATA)` (pairs) + `stage_mft_attr(AT_BITMAP)`
  when the bitmap grew + `stage_mft_extension_bitmap` (volume
  `$Bitmap` bits for the new `$DATA` clusters). Segment-count +1
  → `stage_mft_new_data_segment` first (before the pairs
  staging; there is no list conversion in S2, so the
  before-list-conversion ordering is vacuous here, but the
  Initialize-before-pairs order still holds).
- **Tests:** a fixture that grows `$MFT` past its allocation
  (the round-195 fixture shape: alloc 45056→61440, size
  45056→50176) — pins: hook `== 0`, txn commits, replay redoes
  the pairs + bits records, EA survives, ntfsck clean; negative
  control (pairs staging reverted → `-EAGAIN`, EA lost).
  Plus an S2b pin (bitmap grew with the allocation) and a
  segment-+1 pin.
- **Open question for this phase:** does
  `stage_mft_extension_bitmap` cover the volume-`$Bitmap` bits
  for the `$MFT:$BITMAP` attribute's own new clusters, or only
  for `$DATA`'s? It resolves `AT_DATA` segments. If the
  bitmap's own clusters are uncovered, this phase must stage
  them too (or prove they are covered by the `$BITMAP` pairs
  staging's own bitmap records) — verify by probe before
  landing, do not assert.

### Phase 3 — S3 list conversion/growth + repack eviction

- **Begin:** add the `snap_list` snapshot (`struct
  mft_list_snapshot`) to the EA carrier, mirroring the create
  class's begin.
- **Finish:** reuse `stage_mft_repack_eviction` +
  `stage_mft_list_value` + the D5 allowance, in the create
  class's order (repack → new segment → list → `$DATA` →
  `$BITMAP` → extension bitmap). The `$MFT` list-value record
  and the file's own list-value record are separate records on
  different records (record 0 vs the file's base record); the
  only interaction is ordering — the `$MFT` list conversion is
  staged before the `$MFT` `$DATA`/`$BITMAP` pairs staging.
  The round-189 moved-`$BITMAP` limitation (§7.6) is inherited,
  not fixed here.
- **Tests:** the round-191 conversion fixture (resident list
  128 → non-resident 160, `$MFT` alloc +4 clusters) — pins:
  commit, replay, EA survives, ntfsck clean; negative control.
  Plus a repack fixture (record 0 full — reuse the round-189
  growth fixture shape) and a list-growth (non-resident →
  longer) pin.
- **Expected outcome:** the conversion case that round 191
  measured as the D7 abort now commits. This closes the last
  shape the create class already handles.

### Phase 4 — S5 `$MFT:$BITMAP` growth alone (only if measured)

- If phase 0's measurement shows S5 occurs in the EA class
  (bitmap growth without `$DATA` alloc growth), stage it via
  `stage_mft_attr(AT_BITMAP)` + the volume-bits answer from
  phase 2's open question. If it never occurs — bitmap growth
  always accompanies alloc growth and is covered by phase 2 —
  close as no-defect with the measurement, no code.
- Do not start phase 4 before phases 1–3 land; it is the rarest
  shape and the least valuable.

**Closed — round 231: NOT NEEDED, no code, no test pin.**
Code reading + probe on the live head (`27dde7b7`, round-230
tree): the bitmap has exactly two growth mechanisms, both
inside `ntfs_mft_record_alloc` (`core/ntfs/mft.c:2712`) —
bitmap extension (path #3, +8 bytes `initialized_size`) and
bit-set writes past the current data_size — and both imply
`$MFT` `data_size` growth in the same op, because the coverage
≥ initialized-records invariant holds (path #3 extends the
bitmap before taking the record; a bit-set past data_size is
at/past the high-water). The phase-2 classifier already fails
a pure-S5 snapshot closed (`-EAGAIN`, `mft_ext_unjournaled`),
so a hypothetical S5 shape is safe behaviour, not a defect.
Probe (`tmp/probe_r231a.c`, logs `tmp/r231-probe-a4.log`):
1912 EA ops across 55 bitmap moves — phase A 1200 ops
(S1 1012, S2 188), phase B 700 freed-slot ops (none 200,
S1 422, S2 78), phase C 12 ops across the 32768-record
boundary (bmp_alloc 4096→8192, bmp_size 4096→4104, S2) —
**0 S5, 0 MIXED, 0 hook errors**. The S5-predicate (bmp
changed with data_size, data_alloc and list all unchanged)
hit 0 times. No fixture can pin a shape that cannot occur;
a suite test at 32k records would also be too slow (~80 s
of creates). Residual, theoretical only: a torn/crashed
volume could present bitmap coverage < `$MFT` initialized
records, in which case a later allocation extending the
bitmap without data_size growth is failed closed by the
classifier — safe, not a defect, and not a live-healthy-volume
EA-op shape. Phase 4 is closed; the D7 design is complete
(phases 1–3 landed rounds 228–230, phase 4 measured shut).

### Cross-cutting notes

- **Order rationale:** each phase adds exactly the snapshot its
  staging needs (segment 0 → all segments → list), each is
  independently testable, and phase 1 closes the common case
  with the smallest risk. Do not reorder: phase 3 without phase
  2's segment snapshots cannot stage pairs, and phase 2 without
  phase 1's classifier cannot distinguish S1 from S2.
- **xattr reuse** is a follow-up, not a phase: after the EA
  phases land, a later round may port the same classifier to
  `stage_xattr_mft_extension`. It is not in this plan because
  the xattr class already has its op-end force-write and the
  risk/benefit is different.
- **Test discipline, all phases:** pins are hook value +
  commit/replay counts + post-replay read-back + ntfsck, as in
  rounds 188/189/219. Negative controls revert the phase's
  staging only (a single-site control patch), and must fail in
  exactly the new test's pins. Counts vary run to run by cut
  enumeration (±36 journal); count variation alone is not a pass
  criterion — the pins are.

## 9. GAPS.md

No change. Verified by grep: `docs/GAPS.md` carries no round-134(a)
or D7 statement (the only "134" hits are unrelated — `134 KiB`,
`13460 checks`, exit 134). The recorded statement lives in
REPORT.md round 191 follow-up (b) ("full `$MFT`-growth staging
inside the EA class (or EA op-end force-write) — the round-134 (a)
design decision, EA still lost on crash by design") and in the
bug-sweep doc; the parent updates those on landing. This design
does not change a recorded `GAPS.md` statement, so no edit is
made here — a minimal, honest non-change, per the brief.

## 10. Open questions for the implementation rounds

1. **Volume-`$Bitmap` bits for `$MFT:$BITMAP`'s own new
   clusters** (§8, phase 2): verify `stage_mft_extension_bitmap`'s
   coverage by probe before landing phase 2.
2. **Call shape for phase 1:** `stage_mft_attr` with a
   one-segment snapshot vs `stage_mft_attr_seg` directly — the
   implementation round picks the cleaner one; either reuses the
   existing decision tree.
3. **Snapshot parameterisation for phase 2:** mirror the
   `struct ntfs_journal_txn` snapshot fields onto `struct
   ntfs_journal_ea`, or generalise the helpers to take snapshot
   arrays — the implementation round decides; no logic
   duplication either way.
4. **Shape frequencies on the live head** (§8, phase 0): confirm
   or correct round 219's 11/16 before phase 1 lands; the S2/S3
   rates set the phase-2/3 priority.
5. **The EA op-end force-write after journaling:** kept in all
   phases (§6) as the durability net for the `$EA` value clusters.
   If a later round shows it is redundant for fully-journaled
   ops, removing it is a separate decision, not part of any
   phase here.
   **Value-cluster bits audit — closed round 234, no defect.**
   Round 229 fixed the create paths (direct non-resident create
   left the value clusters' volume-`$Bitmap` bits unstaged) and
   left follow-up (d): audit the other EA paths that allocate
   value clusters. Round 234 probed each path at the
   pre-force-write crash point (log walk of the committing
   transaction, replay, strict ntfsck, read-back): update-grow
   and split-pair grow stage SetBits for the allocated ranges,
   update-shrink and single-record removal stage ClearBits for
   the freed ranges, conversion and split-pair create stage
   SetBits, shrink-to-resident-size stays non-resident with the
   allocation retained (no lag), resident removal has no
   clusters, and a failed op aborts without committing. Every
   path stages its bits; no code change. The one unjournaled
   shape remains split-pair removal (fail-closed by design,
   round 221): a crash during that op, before the op-end
   force-write, leaves the volume inconsistent (ntfsck error,
   nothing to redo) — journaling it properly is the separate
   round-221 follow-up (a) design round, not a bits-staging
   hole.
