# Journal snapshot, extent-aware (round 55, sweep item A1)

## §1. The failure, measured

Round 51 found it while building the `$MFT`-extent fixture: once `$MFT`
grows its first extent, `$BITMAP` moves out of record 0, the journal
snapshot's `find_attr()` cannot find it, every create's
`ntfs_journal_create_begin()` fails `-ENOENT`, and the create proceeds
unjournaled. Round 51 changed the seven begin sites to `ntfs_warning()`
so the failure degrades instead of remounting the volume read-only; the
snapshot's extent-blindness itself was left as follow-up (a). This round
fixes it.

Probe (throwaway `tmp/r55/probe.c`, round-51 recipe: 16 MB image, 3000 x
8 KiB files, delete every other, grow to a non-resident `$ATTRIBUTE_LIST`,
100 more creates): every create past the extent logs `journal begin
failed (-2); creating unjournaled`. Record 0 at the end:

- `$STANDARD_INFORMATION` at 0x038 (resident)
- `$ATTRIBUTE_LIST` at 0x098, NON-RESIDENT (alloc 4096, data 160)
- `$DATA` at 0x0e0, non-resident, len 0x2c8, lowest_vcn 0, highest_vcn 806,
  alloc 3366912, data 3365888, pairs at 0x40 (648 bytes of pairs)
- `$BITMAP`: NOT in record 0

Record 0's `$ATTRIBUTE_LIST` (5 entries):

| type | lowest_vcn | mft |
| --- | --- | --- |
| `$STANDARD_INFORMATION` | 0 | 0 |
| `$FILE_NAME` | 0 | 2984 |
| `$DATA` | 0 | 0 |
| `$DATA` | 807 | 2986 |
| `$BITMAP` | 0 | 2984 |

Extent record 2984 holds `$FILE_NAME` (0x038) and `$BITMAP` (0x0a0,
non-resident, alloc 4096, data 416). Extent record 2986 holds `$DATA`
segment 1 (lowest_vcn 807, highest_vcn 821, alloc 0, data 0 — a hole
segment).

Two facts follow, and both shape the fix:

1. `$BITMAP` lives in an extent record. The snapshot must follow the
   `$ATTRIBUTE_LIST` to find it. This is the round-51 failure.
2. `$DATA` is SPLIT: segment 0 in record 0 (vcn 0..806) and segment 1 in
   record 2986 (vcn 807..821). And `ntfs_mft_data_extend_allocation_nolock`
   (`core/ntfs/mft.c`) extends the LAST segment: it looks up by the last
   VCN, rebuilds THAT segment's pairs, updates ITS `highest_vcn`, and
   only then switches to segment 0 to update `allocated_size` (the
   whole-attribute size lives in segment 0's header; segment 1's header
   sizes stay 0). So on the very next `$MFT` extension past this state,
   the pairs change lives in record 2986 while the sizes change lives in
   record 0. A fix that only finds `$BITMAP` would stage the sizes
   record without the pairs record, and the replay would apply sizes
   naming vcns the pairs do not cover — the same class as round 53's
   leg-C failure (`redo targets $MFT vcn 8 outside its run list`).
   The snapshot must therefore be per-segment for `$DATA` too, not just
   "find `$BITMAP` in its extent".

## §2. What a correct snapshot must do

For each of `$DATA` and `$BITMAP`, snapshot EVERY segment, in
`lowest_vcn` order:

- Segment identity: `(type, name, lowest_vcn)` → record number
  (`mft_no`), attribute offset within that record (`attr_off`).
- Per segment: sizes (`alloc`, `valid`, `data`, `total` — with the
  short-form rule: `total` from `compressed_size` only when
  `pairs_off >= 0x48`, else 0), `pairs_off`, `flags`, `name_off`,
  `pairs_len` and a copy of the pairs bytes.
- Staging, per segment, in `lowest_vcn` order: if the live pairs differ
  from the snapshot, stage `UpdateMappingPairs` targeting THAT segment's
  record (coordinates from `mft_coords(vol, seg->mft_no)`, `roff` =
  `seg->attr_off`); if the sizes differ AND this is the `lowest_vcn ==
  0` segment, stage `SetNewAttributeSizes` targeting the same record.
  Sizes are staged only from the first segment: the whole-attribute
  sizes live in its header, and continuation headers carry 0 (probe:
  segment 1 alloc/data 0). Pairs are staged per segment that changed.
  Within a segment the order stays pairs-then-sizes (redo order is
  extend the runs, then the sizes that name them).
- `stage_mft_extension_bitmap` (the round-53 `$Bitmap` `SetBits` for the
  clusters `$MFT:$DATA` gained) must iterate the LIVE `$DATA` segments,
  not just record 0's: the new clusters sit at vcns past the old
  cluster count, and their LCNs are in the last segment's pairs. As
  written it decompresses record 0's pairs only, whose runs end at the
  first segment's `highest_vcn` — on a split `$DATA` it stages nothing
  and leg C goes `ntfsck`-dirty again.
- A segment that cannot be resolved, is unreadable, or is corrupt aborts
  the transaction to unjournaled (the existing rule: a mutation the log
  cannot describe aborts, never fails the operation). A snapshot that
  finds MORE segments than the cap (D3) aborts the same way.

## §3. Resolving a segment's record

Mechanism: scan the `$MFT` inode's in-memory `$ATTRIBUTE_LIST`
(`NTFS_I(vol->mft_ino)->attr_list`, `attr_list_size`, valid when
`NInoAttrList` is set — the same bytes `ntfs_external_attr_find` reads).
Walk entries by `length` (8-byte aligned); match `(type, name)`; take
the entry whose `lowest_vcn` is the segment wanted (first segment:
`lowest_vcn == 0`; next: the entry with the smallest `lowest_vcn`
greater than the previous segment's `highest_vcn`). `mft_reference`
low 48 bits is the record number; the top 16 bits are the sequence
number, which must match the mapped record's sequence (else the list is
stale → abort). Validate every bound as the scan goes (entry `length`
>= 26, aligned, inside the list; name inside the entry); any
inconsistency aborts to unjournaled. No list (`NInoAttrList` false)
means record 0 only — today's behaviour, unchanged.

Why not `ntfs_attr_lookup` (which does this walk plus the mapping in
one tested function)? It calls `ntfs_error()` on a stale reference or
an unmappable extent — and `__ntfs_error()` remounts the volume
read-only under `errors=remount-ro`. At journal begin that would turn
"cannot describe this mutation, proceed unjournaled" into "the volume
just went read-only". The hand scan keeps every failure in the
abort-to-unjournaled channel. The scan duplicates ~30 lines of walk
logic; the mapping itself still uses the tested helpers
(`map_mft_record` for record 0, `map_extent_mft_record` /
`unmap_extent_mft_record` for extents).

## §4. Snapshot/staging shape (decisions)

- D1. `struct mft_attr_snapshot` gains `u64 mft_no` (record holding
  this segment) and `u64 lowest_vcn` (segment's lowest VCN; the sizes
  rule keys on it). The single-segment `snapshot_mft_attr(m, ...)`
  stays as-is — the truncate, `$SDS`, xattr and compressed-write
  classes snapshot a non-`$MFT` file's attribute from its own mapped
  base record and are untouched. Only the create path gains a
  multi-segment wrapper that resolves each segment and snapshots it.
- D2. The txn holds per-attribute segment arrays:
  `snap_data[SNAP_MAX_SEGS]` / `n_data`, `snap_bmp[SNAP_MAX_SEGS]` /
  `n_bmp`. The create staging loops over them.
- D3. Cap `SNAP_MAX_SEGS` = 8 segments per attribute. Past that the
  begin aborts to unjournaled (documented). `$MFT:$DATA` with >8
  segments is an enormously fragmented `$MFT`; the cap is a
  defence-in-depth bound, not a shape seen in practice (2 segments on
  the round-51 fixture).
- D4. The staging compare gains `mft_no`: if the attribute moved
  records between begin and staging, the compare fails and the
  transaction aborts — the same guard the `attr_off`/`pairs_off`/
  `flags`/`name_off` compare already provides for moves within a
  record.
- D5. `stage_mft_attr` becomes per-segment: it resolves the live
  segment (same `lowest_vcn`), maps its record, compares, and stages
  pairs and (first segment only) sizes against that segment's
  coordinates. `ntfs_journal_create_mft_sizes` loops `$DATA` segments,
  then `$BITMAP` segments, then the extension bitmap over the live
  `$DATA` segments.

## §5. Replay: the runs-refresh must cover extent segments (corrected)

The replay already handles extent targets for loading and applying:
`oa_load` walks record 0's attributes, then the `$ATTRIBUTE_LIST` via
`read_attr_value` (which handles a non-resident list), and
`oa_load_extent` unions every matching segment's runs into `oa->runs`
— so H1 checks the logged LCNs against the union of all segments,
and an extent record at any VCN resolves. The apply path is
record-agnostic (`mft_no = vbo / rs`, `ovl_get_mft(r, mft_no, ...)`,
`attr = rec + roff`).

But the runs-refresh (round 53) did NOT handle extent segments, and
that was a real replay bug this round exposed: `is_mft_data` keyed on
`mft_no == 0`, so a pairs record updating a `$MFT:$DATA` continuation
segment in an extent record never refreshed `oa->runs` or the image's
run list, and the write-back of a record in the extension failed
`-ENOENT` (record 3292 at `$MFT` VCN 823, unmappable — the image's
runs still ended at the old size). A `$MFT:$DATA` continuation segment
in an extent record IS `$MFT:$DATA`'s runs; only another file's `$DATA`
(e.g. record 40's, logged against the `$MFT:$DATA` handle because MFT
ops are) must not refresh them. The fix:

- `struct open_attr` gains a segment list (`seg_mft[]/seg_vcn[]`,
  cap 32), populated by `oa_load` from record 0's own matching
  attributes and from every `$ATTRIBUTE_LIST` extent entry.
- `is_mft_data` is now: the attribute is an unnamed `$DATA` AND
  `(mft_no, lowest_vcn)` is in that list. Record 0's `$DATA`
  (0, 0) still qualifies; an extent segment (29, 807) now qualifies;
  another file's `$DATA` (40, 0) does not.
- The refresh rebuilds the union instead of replacing it: the old
  code set `oa->runs = tmp.runs` (the updated segment's runs alone),
  which would drop the other segments' VCNs. `oa_rebuild_runs`
  re-decodes every segment's pairs from the overlay records and
  unions them, then `update_mft_runs` refreshes the image's run list
  with the union.

The design doc's first version said "Replay: no changes" and that
`is_mft_data` "correctly keys on `mft_no == 0`" — both wrong, corrected
by the test's replay leg (see §9). The original §5 text is superseded
by this section.

## §6. Crash safety

Unchanged in kind, wider in scope: one transaction now carries records
against two or three records (record 0, 2984, 2986) instead of one,
but the commit is still atomic — a crash lands all-old or all-new per
record, and the replay applies or undoes the whole transaction. Pairs
before sizes per segment, as today. The extent records' `MR_LSN` is
not stamped by the commit (record 0's is not either); the replay's
apply stamps each touched record's `MR_LSN` itself, so a second replay
skips them. A torn volume is detected by the existing validation
(`check_file_record`, H1), never silently papered over.

## §7. Composition with round 53

- D1 (replay does NOT clear `VOLUME_IS_DIRTY`) is untouched: this
  round adds no flag handling.
- The runs-refresh (round 53) now fires for any `$MFT:$DATA` segment,
  record 0 or an extent record (§5); a continuation pairs record
  targeting an extent record refreshes the union, while another
  file's `$DATA` correctly does not.
- The `$Bitmap` `SetBits` for the extension (§2) is the round-53 leg-C
  mechanism extended to split `$DATA`; without it the leg-C proof
  would regress on a split `$MFT`.

## §8. Locking

`map_extent_mft_record` takes `base_ni->extent_lock`. At begin it is
taken under `log_txn_lock` — the same order the existing
journaled-create path already produces (`$MFT` extension inside an
open transaction takes `extent_lock` while `log_txn_lock` is held), so
no new inversion. Map/unmap are always paired on every path, including
the abort path (a mapped extent record leaked across the abort would
pin its page). No `mrec_lock` is taken at begin or staging, as today:
the snapshot is a best-effort read and the staging compare is the
guard against a concurrent unjournaled move (the documented
microscopic window in `ntfs_journal_create_mft_sizes`).

## §9. Test plan (as run)

- `test_journal`, new `test_create_journaled_past_mft_extent`: grow
  the round-51 fixture to the first `$MFT` extent (same recipe:
  3000 x 8 KiB files, delete every other, empty creates until the
  `$ATTRIBUTE_LIST` is non-resident), then cleanly unmount and
  remount (see the remount note below), then mkdir + create — no
  sync — until a record number reaches 8 past the old `$MFT` end
  (two clusters, so new clusters are actually allocated and the
  last `$DATA` segment's pairs change; stopping at the first record
  past the end only grows the data size inside already-allocated
  clusters and stages no pairs). Assert the walk contains an
  `UpdateMappingPairs` targeting a record past record 0
  (`target_vcn != 0`): the extension staged the `$DATA` segment's
  pairs into the extent record. No `SetNewAttributeSizes` targeting
  an extent record is asserted: `$DATA`'s sizes live in record 0
  and the `$BITMAP`'s sizes do not change on a routine extension
  (the bitmap already covers 3328 records here). Then sync (flushes
  the `$MFT` pages, including the grown list), one more create in
  the extending subdirectory with no sync after it, snapshot, replay
  the snapshot copy and assert the replay redoes that create
  (`records_redone > 0`), both files are present, and `ntfsck -n`
  is clean.
  Negative controls (run, both fail as expected): (a) `journal.c`
  reverted to the pre-fix blob — every create past the extent is
  unjournaled (the `$BITMAP` snapshot fails: it lives in the extent
  record), the walk holds no `$MFT` records at all (pairs 0, sizes
  0), the replay redoes nothing and the post-sync file is missing
  (4 failures); (b) only the pairs staging reverted — the walk holds
  sizes but no pairs (pairs 0, sizes 10), the replay fails `-ENOENT`
  part-way (it cannot write records in the extension: the sizes say
  `$MFT` is bigger but the runs were never refreshed), and the
  existing `test_create_journaled` log-sequence assertions fail too
  (39 records, want 40 — the pairs record is missing).
  Remount note: the growth phase stages `$MFT` `$DATA` sizes records
  while the list is still resident (`$DATA` at 0x130); the list going
  non-resident then moves `$DATA` to 0xe0, so those pre-shift records
  carry a stale record offset and the replay refuses them
  (`SetNewAttributeSizes: inconsistent`) — record 0's `MR_LSN` is
  never stamped by the driver, so nothing tells the replay they are
  already applied. That is a separate replay gap (follow-up, §10),
  not this round's snapshot fix; the clean remount checkpoints the
  growth log away so the test's replay exercises only this fix.
  The crash-during-list-growth case — no sync between the extension
  and the crash, so the on-disk list is shorter than the log's
  record offsets — is NOT covered: it needs the list growth itself
  journaled (follow-up, §10).
- `test_crash`: one cut-point sweep for the create-past-extent
  (round-51/53 pattern) if it fits the round cheaply; the journal +
  replay evidence above is the required bar, the sweep is the
  stretch.
- Counts to state in the commit message: `test_journal`, `test_alloc`
  (round-51 extent test still green), `test_mount` leg C still green.

## §10. Out of scope / follow-ups

- A2 (mapping-pairs wide-LCN bug) and A3 (allocator 2-cluster hole)
  — separate sweep items, not this round.
- `$DATA` segments beyond the cap (D3) — abort to unjournaled, as
  today for undescribable mutations.
- A `$BITMAP` split across segments — the same per-segment machinery
  handles it (the snapshot loops segments for both attributes), but no
  fixture is built for it: `$BITMAP` is small and single-segment in
  practice.
- Stale record offsets after a record-0 layout shift (found by this
  round's test, not fixed here): the growth phase stages `$MFT` `$DATA`
  sizes records while the `$ATTRIBUTE_LIST` is resident (`$DATA` at
  0x130); the list going non-resident moves `$DATA` to 0xe0, and the
  replay refuses the pre-shift sizes records because record 0's
  `MR_LSN` is never stamped by the driver, so nothing tells the
  replay they are already applied. Fix candidates: stamp `MR_LSN` on
  flush, or re-resolve the attribute by type in the replay instead of
  trusting `roff`. Needs its own design.
- Crash during `$ATTRIBUTE_LIST` growth (found by this round's test,
  not fixed here): no sync between the extension and the crash leaves
  the on-disk list shorter than the log's record offsets, so the
  replay refuses the sizes records. Needs the list growth itself
  journaled (resident list via `UpdateResidentValue`; non-resident
  list has no log op for its data clusters — needs a design).
- A `$MFT:$DATA` segment created mid-replay is not in the segment
  list (populated at `oa_load` time), so its pairs update would not
  refresh the runs. The test extends an existing segment, so it does
  not hit this; a transaction that creates a brand-new segment
  mid-replay needs the list updated (or the segment inferred from a
  lowest_vcn that extends the union contiguously).
- The spill-create journaling gap (round 53 §9) — unrelated.
