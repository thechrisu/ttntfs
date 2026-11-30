# Dynamic MFT tail reservation — port design

Upstream `6d8c197c9992` ("ntfs: use dynamic MFT tail reservation",
`torvalds/linux`, Fixes `115380f9a2f9`). Round 52. The repack's closest
cousin: round 51 ported the `$MFT`/`$ATTRIBUTE_LIST` repack
(`b1d732e62a5b`) deliberately WITHOUT this commit
(`docs/MFT-REPACK-DESIGN.md` D2); this round lands it.

## 0. Summary

Upstream replaces two hard-coded limits in the `$MFT` record allocator
with a dynamic, in-memory tail reserve:

- the first-normal-record floor drops from 64 to 24
  (`RESERVED_MFT_RECORDS` → `FIRST_NORMAL_MFT_RECORD`), and
- the record-400 give-up for `$MFT` extent records is replaced by a
  per-allocation ceiling (`mft_data_vcn`): an extent record for a new
  `$MFT/$DATA` extent must sit at a byte offset below that extent's
  lowest VCN, so the extent stays reachable without itself.

A reserve of up to 4 initialized records at the `$MFT` tail is kept in
memory (`vol->mft_record_reserve_pos/end`). Normal allocation skips it;
`$MFT` metadata extent allocation consumes it. When a new tail is
initialized, at least two records are allocated and the following
records are reserved, breaking the recursion between extending `$MFT`
and allocating a record for a new `$MFT` attribute extent. Existing
free runs can seed the reserve on volumes mounted without one. If no
safe record is available, reserved records 15, 12, 13, 14 — in that
order — are validated and used as bootstrap candidates while keeping
their `$MFT/$BITMAP` entries in use.

## 1. What upstream changed

### 1a. `mft.c` — the bitmap scan (`+334/-86` overall)

- `ntfs_mft_bitmap_find_and_alloc_free_rec_nolock()` becomes
  `mft_bitmap_alloc_free_rec(vol, base_ni, max_mft_no,
  new_reserve_end)`:
  - `pass_end` is clamped to `max_mft_no` when non-negative.
  - `$MFT` extent allocation scans from `FILE_first_user` (16);
    normal allocation floors at 24; the pass-2 restart goes to 24.
  - the `bit > 400` give-up is gone.
  - the single-`ffz` bit pick becomes a per-bit loop, so a record
    inside the tail reserve can be skipped and scanning continued.
  - on success with `new_reserve_end` set, the free run starting
    after the allocated record is measured by `mft_reserve_end()`
    (up to 4 records, capped by the initialized record count and
    the scanned buffer end).
- New `mft_reserved_is_free()` validates a bootstrap candidate
  record 12–15 on disk: not currently an attached extent, a `FILE`
  record, in use, base record 0, no links, attributes well-formed,
  no `$FILE_NAME`, and either a `$STANDARD_INFORMATION` attribute or
  an empty record (also accepts a record emptied by an earlier
  bootstrap).
- `ntfs_mft_data_extend_allocation_nolock()`: the minimum extension
  goes from one record to two records worth of clusters
  (`DIV_ROUND_UP(record_size * 2, cluster_size)`), so extending
  `$MFT` leaves room for the allocating record and at least one
  reserve record.

### 1b. `mft.c` — `ntfs_mft_record_alloc()` (new `mft_data_vcn` parameter)

- `-EINVAL` unless `mft_data_vcn` is `-1` or the allocation is a
  `$MFT` extent; `max_mft_no` is the new extent's lowest-VCN byte
  offset shifted to a record number, with an overflow check.
- Reserve consume: if `base_ni` is `$MFT` and the reserve is
  non-empty (and its first record is below `max_mft_no`), the
  record comes from the reserve — bitmap bit set, `reserve_pos`
  advanced.
- Reserve seed: when the reserve is empty, the bitmap scan's
  `new_reserve_end` output seeds `[bit + 1, candidate_end)`.
- Bootstrap: if the scan finds nothing for a `$MFT` extent,
  records 15, 12, 13, 14 are tried via `mft_reserved_is_free()`
  (skipping any at or above `max_mft_no`); the first available one
  is used with `forced_reserved_record = true`.
- Tail init: when a normal allocation lands at or past the old
  initialized tail and the reserve is empty, the initialization
  target grows by two records (`ll = (bit + 2) << bits`) and the
  following records become the reserve, published after the
  `$DATA` attribute record is updated.
- Forced-record handling: no free-record counter decrement, no
  bitmap-bit clear on undo, the "marked free but in use"
  sanity check is skipped, and a `map_extent_mft_record()`
  failure restores the unnamed in-use form (`base_mft_record =
  0`, `IN_USE`) instead of clearing `IN_USE`. Undo rewinds the
  reserve (`reserve_pos = bit`) when the failed allocation had
  consumed or created it.

### 1c. `mft.c` — `ntfs_mft_record_free()`

- Records 12–15 freed as `$MFT` extents are kept reserved: the
  record is restored to the special unnamed in-use form and the
  function returns without clearing the bitmap bit or crediting
  the free counter. The sequence number still advances and the
  rollback path restores `base_mft_record`.
- Freeing the record immediately before the reserve rewinds
  `reserve_pos` to it, so a just-freed tail record rejoins the
  reserve instead of being handed to normal allocation.

### 1d. `attrib.c` / `namei.c` / `volume.h` / `mft.h`

- All `ntfs_mft_record_alloc()` callers gain the new parameter:
  `-1` everywhere except `__ntfs_attr_update_mapping_pairs()`,
  which passes `stop_vcn` when the base is `$MFT` and the attribute
  is unnamed `$DATA`, else `-1`.
- `struct ntfs_volume` gains `mft_record_reserve_pos` and
  `mft_record_reserve_end` (protected by `mftbmp_lock`, per the
  field comment).

## 2. Current state in the port — the audit

- `core/ntfs/mft.c:1037` still defines `RESERVED_MFT_RECORDS 64`;
  the bitmap scan floors `data_pos` at 64, restarts pass 2 at 64,
  and gives up for `$MFT` extents at `bit > 400` (`mft.c:1090`,
  `:1093`, `:1204`, `:1137`).
- The scan already bounds the found bit (`ll >= mft_end`, with a
  PORT comment citing Finding 28/U19 and noting mainline bounds
  it the same way in `6d8c197c9992`). The new code subsumes that
  bound: `pass_end` is clamped by `max_mft_no` and the loop breaks
  at `ll >= pass_end`. The fork's `mft_end` variable and its PORT
  comment go away with the rename (D3).
- The scan uses a single `ffz` per byte. The reserve skip needs
  the per-bit loop (a byte can be partly reserved); the loop is
  upstream's verbatim shape over the fork's existing
  folio/buffer handling.
- `ntfs_mft_data_extend_allocation_nolock()` (`mft.c:1712`) still
  takes a one-record minimum (`NTFS_B_TO_CLU(record_size)`, min 1).
- `ntfs_mft_record_alloc()` (`mft.c:2253`) has no `mft_data_vcn`
  parameter and no reserve logic. It DOES have two fork additions
  that are kept: the `631946431ddc` accounting
  (`nr_new_mft_records`, credited from actual size growth before
  the lock is dropped) and the PORT `-ENOSPC` handling in the
  `$MFT` data-extend path (debug, not `ntfs_error()`, U11). The
  tail copy uses `kmalloc` + `memcpy`, not `kmemdup` — kept.
- `ntfs_mft_record_free()` (`mft.c:2767`) has no keep-reserved
  path; it does have the `631946431ddc` credit-only-on-successful-
  clear rule — kept.
- `631946431ddc` (MFT accounting) is already ported — the triage
  note on this row said to land it before or with this commit, and
  it landed 2026-11-26. Nothing else is a prerequisite.
- `mft_reserved_is_free()` ports near-verbatim: `read_mapping_folio`,
  `kmap_local_folio`, `post_read_mst_fixup`,
  `NTFS_MFT_NR_TO_PIDX` / `NTFS_MFT_NR_TO_POFS` all exist in the
  fork's `mft.c` (used at `:124`–`:155`, `:482`). `ntfs_bitmap_set_bit`
  exists (`:2397`). `FILE_first_user` is 16 and
  `FILE_reserved12`–`FILE_reserved15` exist in `core/ntfs/layout.h`.
- Callers of `ntfs_mft_record_alloc()`: `core/ntfs/attrib.c`
  `:2835`, `:3468`, `:3922`, `:4874` and `core/vfs/namei.c:395`.
  `stop_vcn` is in scope at `:3922` (declared at `:3638` in
  `__ntfs_attr_update_mapping_pairs()`), with `ni->type` and
  `ni->name` available for the upstream condition.
- `struct ntfs_volume` is allocated with `kmalloc` but initialized
  by a compound literal in `ntfs_init_fs_context()`
  (`core/ntfs/super.c:2785`–`:2801`), so unlisted fields are zero:
  the new reserve fields start at 0/0, i.e. an empty reserve
  (`pos >= end`). No explicit mount init is needed (D7).
- `vol->mft_data_pos` is already 24 (`core/ntfs/super.c:952`),
  so the first-normal-record change is confined to the bitmap
  scan and the `#2`/`#3` paths in `ntfs_mft_record_alloc()`.

## 3. The locking model

- The reserve fields are read and written under `mftbmp_lock`
  (write) on every path except the `$MFT`-extent path, exactly as
  upstream: that path takes neither `mftbmp_lock` nor
  `mft_ni->mrec_lock` in `ntfs_mft_record_alloc()`, relying on the
  caller's serialization — the `__ntfs_attr_update_mapping_pairs()`
  `_locked` contract, which round 50 established (the caller holds
  the `$MFT` record lock while updating its mapping pairs). The
  reserve-skip check in the bitmap scan is only evaluated for
  non-`$MFT` callers, who hold `mftbmp_lock`; the `$MFT` path
  skips the check by construction.
- No new lock ordering: the reserve consume/seed writes happen
  while the existing locks are already held (bitmap lock for
  normal allocation; the caller's `$MFT` record lock for metadata
  allocation). `mft_reserved_is_free()` reads through the page
  cache (`read_mapping_folio` on `vol->mft_ino->i_mapping`) and
  takes no `ntfs` lock; it runs while `mftbmp_lock` is NOT held
  for `$MFT` extents (same as the rest of that path) and after
  the bitmap scan has already returned `-ENOSPC`.
- `mft_reserve_end()` is pure arithmetic over the already-mapped
  bitmap buffer.

## 4. Port sequence

1. `core/ntfs/volume.h` — the two reserve fields + doc comment.
2. `core/ntfs/mft.h` — the `mft_data_vcn` parameter.
3. `core/ntfs/mft.c` —
   a. `FIRST_NORMAL_MFT_RECORD` / `MFT_RECORD_RESERVE` defines,
      `mft_reserved_is_free()`, `mft_reserve_end()`;
   b. `ntfs_mft_bitmap_find_and_alloc_free_rec_nolock()` →
      `mft_bitmap_alloc_free_rec()` with `max_mft_no` /
      `new_reserve_end`, per-bit loop, reserve skip, `$MFT`
      scan from `FILE_first_user`, pass-2 restart at 24;
   c. `ntfs_mft_data_extend_allocation_nolock()` two-record
      minimum;
   d. `ntfs_mft_record_alloc()` reserve consume/seed, bootstrap
      fallback, tail-init reserve, forced-record handling, undo
      rewind;
   e. `ntfs_mft_record_free()` keep-reserved + reserve rewind.
4. `core/ntfs/attrib.c` — the four call sites (one `stop_vcn`
   conditional).
5. `core/vfs/namei.c` — the one call site (`-1`).
6. `core/tests/test_alloc.c` — the tests (§6) + one VFS hook
   in `mft.c` exposing the reserve (`ntfs_mft_reserve_vfs()`),
   mirroring the `ntfs_attrlist_*_vfs()` hooks in `attrlist.c`.
7. Docs: this file, `docs/GAPS.md`, triage row `6d8c197c9992`
   → ported.

What does not port: nothing in the upstream diff is skipped.
The `volume.h` doc comment and the `mft.h` signature are the only
non-`mft.c` changes; there is no Kconfig or user-visible option.

## 5. Crash-safety

- The reserve is in-memory only. Nothing new is written to disk
  for it: a crash loses the reserve, and the next mount rebuilds
  it from free runs (bitmap-scan seeding) or from tail growth.
  A crash can neither corrupt the volume through the reserve nor
  lose a record to it — reserve records keep their bitmap bits
  clear (free) until consumed.
- Tail-init formats the reserve records on disk as empty `FILE`
  records with their bitmap bits clear. A crash there leaves free
  empty records: harmless, reallocated later.
- Bootstrap records: the bitmap bit stays set and the record
  stays `IN_USE` for the record's whole life as an `$MFT` extent,
  including across the `map_extent_mft_record()` failure path and
  the keep-reserved free path. No window clears the bit while the
  record is in use, and no window marks it free while it still
  holds extent data — the `mft_reserved_is_free()` validator
  refuses a record that still holds a `$DATA` attribute (no
  `$STANDARD_INFORMATION`, first attribute not `AT_END`), so a
  freed extent record is never re-bootstrapped while it still
  carries data.
- The free counter: forced records never decrement it on alloc
  and never increment it on free (their bits never clear), so the
  `631946431ddc` accounting stays exact. The reserve rewind on
  free (`reserve_pos = mft_no` when freeing the record just
  before the reserve) only moves the in-memory window over a
  record whose bit was just cleared — no double-count.
- The `max_mft_no` ceiling preserves bootstrap reachability
  without the old record-400 cap: every `$MFT/$DATA` extent
  record sits below the extent it describes, so the extent is
  readable without the extent itself. The failure mode the old
  cap guarded against (an extent record unreachable after
  unmount) is closed by construction, not by a magic number.

## 6. Test plan

All in `core/tests/test_alloc.c` (the `test_alloc` suite), on the
16 MB `make_image` fixture unless noted, with `check_image`
(`ntfsck -n` clean) at the end of each test.

### 6a. `test_mft_tail_reserve` — reserve created, skipped, seeded

As built (the design's first draft of this section was wrong
about the first create — corrected here): on a fresh 16 MB
image `$MFT` has 28 allocated / 27 initialized records, so
the first create takes record 27 and tail growth extends the
allocation by 16 records, initializes through 31, and
reserves `[28, 32)` — the reserve IS created on the first
create, not the second. The next creates skip the reserve
(32, 33, ...), asserted by exact record number via
`ntfs_inode_number()`, with the hook reporting `[28, 32)`
before and after. A second fresh image checks seeding: the
hook on a fresh image seeds the reserve from the free run at
16 (`[17, 20)`), and a normal create leaves it alone
(first file still 27).

The reserve hook (`ntfs_mft_reserve_vfs()`) mirrors the
allocation path: it runs one `$MFT`-extent bitmap scan and,
when the reserve is empty, applies the scan's candidate end
to the volume fields — the scan alone only reports the
candidate. A second hook, `ntfs_mft_reserve_peek_vfs()`,
reads the fields without scanning, for use where seeding
would hide the state being observed (see 6a-bis).

Negative control: without the port, the hook does not exist
(link failure) and the first create takes record 64, the
second 65 — the reserve never exists and nothing is skipped.

### 6a-bis. `test_mft_reserve_consume` — reserve consumed in order, freed in reverse

Deterministic consumption, no growth recipe: on a fresh
image the reserve hook seeds `[17, 20)`, then
`ntfs_mft_extent_alloc_vfs()` (one real `$MFT` extent record
allocation through `ntfs_mft_record_alloc()`, left attached)
must take the reserve head in order — 17, 18, 19 — with the
peek hook reporting the reserve advanced by one each time.
Once the reserve is empty the probe falls back to the bitmap
scan and takes record 16. Freeing in reverse order
(`ntfs_mft_extent_free_vfs()`) rewinds the reserve step by
step (19, then 18, then 17); freeing 16 (not adjacent to
the reserve) does not rewind it. The probe record is never
linked into the `$ATTRIBUTE_LIST`, so freeing restores the
pre-call state and `ntfsck -n` stays clean.

(The first version of this test observed the reserve with
the seeding hook and failed: calling it on an empty reserve
seeds `[21, 24)` from the free run at 20, hiding the empty
state and breaking the rewind chain. The peek hook exists
because of that failure.)

### 6b. `test_mft_first_normal_record_24` — the floor moves to 24

- On a fresh fixture, create one file and assert its record
  number is 27 (records 24-26 are in use by `mkntfs`, so no
  surgery is needed — the probe confirmed the first free
  record >= 24 is 27). With the old floor of 64 the create
  lands at 64 — the negative control.

### 6c. `test_mft_extent_below_vcn` — the `max_mft_no` ceiling

- Reuse the round-51 growth recipe (3000 × 8 KiB files, delete
  every other one, grow until the `$ATTRIBUTE_LIST` is
  non-resident) so `$MFT/$DATA` gains an extent record through
  the real `__ntfs_attr_update_mapping_pairs()` caller. The
  growth runs in a single mount (round 51 remounted between
  batches; here the in-memory reserve must survive, so the
  reserve is hooked at the start of each 100-create batch and
  `need` is checked in the same mount).
- On the unmounted image, parse record 0's `$ATTRIBUTE_LIST`
  entries (resident or non-resident; data_size is at offset
  0x30, mft_reference at entry offset 16, and the list has no
  terminator — its end is the value size); for each
  unnamed-`$DATA` entry living in an extent record, assert the
  extent record number is below that entry's `lowest_vcn` in
  record units (`mft_no < (lowest_vcn * cluster_size) >>
  record_size_bits`).
- The batch where `need` flips to 1 is NOT necessarily the
  batch that allocated the first extent — the list can outgrow
  the base record several extents in, and the first extent may
  predate the growth loop — so no consumption assertion is
  made here (an earlier draft made one; it failed because the
  extent record was 18 while the reserve head at the flip
  batch was 17, the hook having re-seeded it). Reserve
  consumption is tested deterministically by 6a-bis instead.
- The extent-below-VCN invariant may also hold on old code
  (the old allocator's 16-64 reservation usually kept extent
  records low) — that part is a characterization check. The
  reserve-consumption check is the discriminating one: old
  code has no reserve at all.

### 6d. Bootstrap fallback (attempt; record honestly if unreachable)

- A deterministic bootstrap test needs a volume with no free
  record below `max_mft_no`, an empty reserve, and a record
  12–15 in the available state — reachable only by surgery
  (fill `$MFT` to the point of needing a new extent, exhaust the
  reserve, shape records 12–15). Attempt it with the round-51
  surgery helpers; if the fixture cannot be made deterministic,
  record it as untested-with-reason in the commit message (the
  `5f2a22b36fe3` precedent), not as a passing test.

### 6e. What is not tested

- The reserve seeding from existing free runs on a
  Windows-made volume (needs a real Windows volume; the
  in-test seeding is covered by 6a through tail growth).
- Concurrent reserve consume/seed: the fork has no concurrent
  `$MFT` extension path in the test harness; serialization is
  by the §3 locking argument, not a test.

### 6f. Round-51 repack fixture adaptation (port side effect)

`build_repack_fixture()` in the same file broke under the
port: `ntfs_attrlist_need()` returns 1 at the first `$MFT`
extent, but the list can still be resident then — it only
goes non-resident once the base record fills up — and with
the tail reserve changing `$MFT`'s growth timing the list
lags non-resident by a few batches (under the old allocator
it converted in the same batch as the first extent). The
fixture now keeps growing after `need == 1` until a raw
read (`mft_list_is_nonresident()`) confirms the list is
actually non-resident, which is `split_attrlist_run()`'s
precondition. No driver behavior changed here — only the
fixture's termination condition.

## 7. Decisions

- D1: Design-first, following the round-50/51 precedent for a
  port of this size (334 upstream lines, ~400 fork lines).
- D2: Port upstream verbatim except the fork adaptations in §2
  (kept: `631946431ddc` accounting, PORT `-ENOSPC`/U11 handling,
  `kmalloc` + `memcpy`; dropped: `mft_end`/Finding-28 comment,
  `ffz` bit pick, record-400 give-up, 64 floor).
- D3: Rename the bitmap function to upstream's
  `mft_bitmap_alloc_free_rec()`; the old name disappears. The
  fork's `mft_end` bound is subsumed by upstream's `pass_end`
  clamp (the fork's own PORT comment already says mainline
  bounds it the same way), so no Finding-28 regression is
  possible: the loop still breaks at `ll >= pass_end`.
- D4: The `$MFT`-extent scan starts at `FILE_first_user` (16),
  not 0 — records 16–23 become usable for `$MFT` metadata
  only; normal files still start at 24.
- D5: Bootstrap order is upstream's 15, 12, 13, 14 (not numeric
  order) — 15 first because it is the least likely to be claimed
  by anything else; keep it verbatim.
- D6: One VFS test hook only (`ntfs_mft_reserve_vfs()`); the
  extent-record assertions in 6a/6c go through the existing raw
  image helpers, not new C hooks.
- D7: No explicit mount init for the reserve fields — they are
  zero by the compound-literal init in `ntfs_init_fs_context()`.
  If that init ever changes to field-by-field assignment, the
  reserve must be initialized there; note it here, not in code.
- D8: Round-51 follow-up (c) — the cluster allocator returning
  the first 2-cluster hole for a 64-cluster contiguous request
  — is NOT fixed by this round. The record-level reserve is
  independent of the cluster-level contiguity request; the
  repack's organic reserve trigger stays blocked on the cluster
  allocator. Note whether the new tests touch that path: they
  do not (6a–6c allocate records, not contiguous clusters).

## 8. Non-goals and open items

- Index root relocation (`9badcfb91bc3`), `mrec_lock` ABBA in
  rename (`eb94f5a41a19`), resident iomap reads under `mrec_lock`
  (`d9e00c457d4a`) — the other three remaining needs-work rows;
  separate rounds.
- Round-51 follow-ups (a) journal snapshot not extent-aware for
  record 0 attributes and (b) suspected mapping-pairs bug with
  wide LCN deltas — untouched by this round.
- No change to `ntfs_mft_record_alloc()` callers outside the
  five listed; no change to the `$MFT` zone or the cluster
  allocator.
