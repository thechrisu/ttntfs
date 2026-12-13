# Incremental $ATTRIBUTE_LIST reserve fallback — design

Sweep item G30 (follow-up from round 57, recorded in
`docs/ALLOCATOR-PAGE-SKIP-DESIGN.md` §4). Round 85.

## 0. Summary

The reserve step in `ntfs_attrlist_update_locked()` tries to preallocate
the `$MFT/$ATTRIBUTE_LIST` to the maximum legal size (256 KiB) or nothing:
one `ntfs_attr_expand()` to 256 KiB, then the repack retry on `-ENOSPC`.
On a volume whose free space is only 2-cluster holes, the 256 KiB expand
fails on mapping-pairs space even with a perfect allocator — 32 runs need
~112 bytes of pairs, record 0 has 80 free — so the list stays at 4 KiB
forever, although a smaller preallocation fits. Round 85 added one
midpoint retry per reserve call: on `-ENOSPC`, try
`allocated + (256 KiB - allocated) / 2`, cluster-aligned down. The reserve
then ratchets up across the update calls that already happen on every
`$MFT` list change, and stops at the pairs ceiling. No new state, no
change to the repack step, the truncate, or the 256 KiB cap.

Round 193 tightened the sizing: the midpoint jump gave a 160-byte list
32 clusters in a single update call (round 192). The reserve target is
now geometric — double the current allocation, capped at 256 KiB — with
the midpoint computed against the target, not the maximum. The ladder
from 4 KiB is 8, 16, 32, 64, 128 KiB by doubling, then 192 KiB
(midpoint of 128 → 256) and 224 KiB (midpoint of 192 → 256), the same
pairs ceiling, reached in ~7 calls instead of 3. The transient
overallocation is bounded at 2x the current allocation instead of up
to 32x, and the round-85 value (growth into the preallocation needs
no new runs or pairs) is preserved once at the ceiling.

## 1. The gap, measured (probe `~/workspace/ttntfs-work/probe_r85.c`)

Fixture: the round-51 builder, 3000 x 8 KiB files, every other deleted,
`$MFT` grown until the list is non-resident (32 MiB image, 4 KiB
clusters). Probe phases 0–4, all on fresh copies of the pristine fixture:

- Stuck state (phase 1): list data 160 bytes, allocated 4096 (1 run),
  computed pairs 5 bytes. Record 0: `bytes_in_use` 944 of 1024, 80 free.
  The `$MFT/$DATA` pairs alone take 648 bytes of record 0; the list,
  `$STANDARD_INFORMATION` and `$MFT/$DATA` are all immovable there.
- Expand ladder from the stuck state (phase 2): 256 KiB fails `-ENOSPC`;
  224 KiB succeeds (28 runs, pairs 86 — the attribute grows by exactly
  the 80 free bytes, record 0 ends exactly full); 192/176/160/144/136/
  132 KiB all succeed. So the pairs ceiling on this fixture is 224 KiB,
  not 256 KiB.
- Halving prototype (phase 3): from the stuck state, 256 KiB fails, the
  first midpoint (128 KiB, cluster-aligned down from 130 KiB) succeeds
  at once — 16 runs of 2 clusters, pairs 50.
- Ratchet across successive one-step calls (phase 4, revised): call 1:
  256 KiB fails, midpoint 128 KiB succeeds (16 runs); call 2: 256 KiB
  fails, midpoint 192 KiB succeeds (24 runs); call 3: 256 KiB fails,
  midpoint 224 KiB succeeds (28 runs); calls 4–5: 256 KiB fails, midpoint
  240 KiB fails, allocated stays 224 KiB. Three calls reach the ceiling.
- Value (phase 4, revised): after the ratchet, three 4 KiB list-data
  extends (data 160 → 4256 → 8352 → 12448) consume preallocated clusters
  with no new runs and no new pairs — the reserve does real work. The
  original phase-4 shape (200 creates, runs unchanged) was vacuous: the
  creates reused freed `$MFT` records, so the list data never grew; it
  was replaced by the direct data-extend check above.

Round 193 re-measurement (probe `~/workspace/ttntfs-work/probe_r193.c`,
same fixture, live head `0e0493cd1c8e`):

- Stuck state: list data 160 bytes, allocated 131072 (32 clusters),
  16 runs, pairs 50. Record 0: `bytes_in_use` 992 of 1024, 32 free.
  The build itself already ratchets the list to 128 KiB — the round-85
  "stuck at 4 KiB" state no longer occurs on the live head, because
  the reserve fires during the build. (The fixture build makes exactly
  one reserve call after the list goes non-resident: the converting
  call.)
- Ratchet from the as-built state (real reserve step, 7 calls):
  128 → 192 KiB (24 runs) → 224 KiB (28 runs), then no change.
- Value check, re-run: three 4 KiB extends at the ceiling, data
  4256 → 8352 → 12448, alloc stays 229376, runs stay 28.
- First-call jump, measured through the test (collapsed 4 KiB list,
  `test_attrlist_reserve_small_list`): pre-fix one update call gives
  131072 (the round-192 figure, re-confirmed on this fixture);
  post-fix it gives 8192 (2 clusters).

## 2. Design

In the reserve step of `ntfs_attrlist_update_locked()`
(`core/ntfs/attrlist.c`), between the truncate and the repack retry
(round 193: geometric target, midpoint against the target):

```c
target_alloc = attr_ni->allocated_size * 2;
if (target_alloc < (s64)attr_ni->vol->cluster_size)
	target_alloc = attr_ni->vol->cluster_size;
if (target_alloc > NTFS_MAX_ATTR_LIST_SIZE)
	target_alloc = NTFS_MAX_ATTR_LIST_SIZE;
retry_err = ntfs_attr_expand(attr_ni, base_ni->attr_list_size,
			     target_alloc);
if (retry_err == -ENOSPC) {
	/* G30: one midpoint retry per call, against the doubling
	 * target; the reserve ratchets up across updates (see the
	 * design doc). */
	mid_alloc = attr_ni->allocated_size +
		(target_alloc - attr_ni->allocated_size) / 2;
	mid_alloc &= ~(s64)(attr_ni->vol->cluster_size - 1);
	if (mid_alloc > attr_ni->allocated_size)
		retry_err = ntfs_attr_expand(attr_ni,
				base_ni->attr_list_size, mid_alloc);
}
if (retry_err == -ENOSPC) {
	retry_err = ntfs_attrlist_repack(attr_vi, attr_ni,
			NTFS_MAX_ATTR_LIST_SIZE);
	if (retry_err == -ENOSPC)
		retry_err = 0;
}
```

Rules:

- Geometric target: double the current allocation, capped at the
  maximum legal list size. A small list reserves proportionally
  little (2x, not up to 32x in one call); a list near the ceiling
  still steps up by the same midpoints as before. The ladder from
  4 KiB is 8, 16, 32, 64, 128 KiB by doubling, then 192 and 224 KiB
  by midpoint — the ceiling is unchanged.
- One midpoint retry per reserve call, not a binary search to the
  ceiling in one call. A search would re-run ~6 failing allocation
  attempts on EVERY `$MFT` list update forever once the list sits at
  its ceiling (each attempt is a full cluster-allocator scan plus a
  pairs build and rollback). One retry costs at most one extra attempt
  per call over today, and the ratchet converges in ~7 calls from
  4 KiB because the reserve step already runs on every `$MFT` list
  change.
- Gated on `-ENOSPC` only: that is what the pairs-space failure and
  the no-clusters failure both surface as (the ladder measured `-28`
  for the pairs case). Any other error keeps the old behaviour — the
  repack is not attempted, the error is reported.
- The midpoint is rounded DOWN to a cluster multiple, and the retry is
  skipped when it does not exceed the current allocation (gap < 2
  clusters): a zero-progress expand would be a wasted attempt.
- A midpoint success ends the step (allocated = midpoint); the next
  update steps again. A midpoint `-ENOSPC` falls through to the
  existing repack retry, unchanged, and a repack `-ENOSPC` is still
  treated as optional (`retry_err = 0`). The reserve stays optional:
  a failure never rejects the metadata update in progress.
- No new in-memory state. The achieved allocation is the only memory
  of the ceiling, and it is re-derived from the pairs budget on every
  call — so if record 0 ever gains free space (an attribute moves out),
  the next updates step the reserve up again.

## 3. Why reaching the ceiling cannot brick `$MFT` growth

At the ceiling record 0 is exactly full (0 free bytes), which looks
dangerous: the next `$MFT` growth needs more `$MFT/$DATA` pairs. It is
safe, by the pairs-update code (`__ntfs_attr_update_mapping_pairs()` in
`core/ntfs/attrib.c`):

- For a non-list attribute such as `$MFT/$DATA`, pairs that do not fit
  in the current record are written to another MFT record
  (`mp_size = exp_max_mp_size`, remainder in the next record) — the
  `$MFT/$DATA` pairs spill to extents; only the `$ATTRIBUTE_LIST`'s own
  pairs are confined to record 0.
- List-data growth inside the preallocation needs no new pairs at all
  (measured in §1: three 4 KiB extends, runs unchanged). New list pairs
  are needed only once the data outgrows the preallocation — 224 KiB
  of headroom away, ~8800 further `$MFT` extents on this fixture.
- The test pins this end to end: a 200-file create batch after the
  ratchet succeeds (it grows `$MFT` past its free-record pool), files
  stay lookup-able, and `ntfsck` is clean.

## 4. Test plan

`test_attrlist_reserve_incremental()` and
`test_attrlist_reserve_small_list()` in `core/tests/test_alloc.c`,
next to `test_attrlist_reserve_organic()`:

- Build the 2-cluster fixture (`build_fragmented_fixture_params`
  with 3000 x 8 KiB — the same builder the repack test uses).
- Mount RW, get `$MFT`, call `ntfs_attrlist_update_vfs()` (the hook
  already exists; the live create path calls the same function). The
  build itself may already have ratcheted partway — how far depends on
  where in the final batch the list went non-resident — so the test
  does not assert intermediate steps exactly, only that each
  allocation is a doubling-ladder step (8, 16, 32, 64, 128, 192 or
  224 KiB), non-decreasing, and that 6 calls reach the 224 KiB ceiling
  (28 runs). The build ends at 8 KiB at the earliest (exactly one
  reserve call after conversion), so 6 calls always suffice.
- `test_attrlist_reserve_small_list()` pins the first-call jump:
  collapse the ratcheted list back to 1 run (4 KiB,
  `collapse_attrlist_runs()`), then one update call must give 8192
  (2 clusters), not 131072; 7 further calls must converge to the same
  224 KiB ceiling. The first-call pin is the discriminator: with the
  old midpoint sizing the call gives 131072 (negative control: 1034
  checks, exactly 1 failure, the first-call pin).
- `test_attrlist_reserve_organic()` pins convergence on an
  unfragmented volume: the build ends at the first doubling step,
  then 6 driven update calls must reach the full 256 KiB.
- Assert files lookup-able, then a 200-file create batch after the
  ratchet, then `ntfsck` clean (`check_image`).
- Negative control (round 193): driver reverted, tests kept — the
  small-list first call gives 131072 and the first-call pin fails;
  the incremental and organic tests pass on the reverted driver (they
  do not discriminate), so the small-list test carries the fix.

## 5. Honest limitations

- The ceiling still binds below 256 KiB on this fixture (224 KiB):
  the fallback recovers what the pairs budget allows, it does not
  remove the budget. A volume whose record 0 is fuller could cap lower
  still; the reserve then stops at whatever midpoint fits.
- The per-call step values are trajectory-dependent (see §4): the test
  pins the reachable set, not the exact step sequence.
- The steady-state cost on a capped volume is one extra failed expand
  per `$MFT` list update over today (doubling target + midpoint +
  repack, all `-ENOSPC`, all silent). `$MFT` list updates are rare
  relative to creates, and each attempt is the same order as the file
  allocation the triggering create already does.
- This does not address the sibling item G31 (the shrink-path zone-end
  flaw), which is the same design doc's §4 second half and stays open.
