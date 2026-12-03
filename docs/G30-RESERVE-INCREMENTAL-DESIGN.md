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
forever, although a smaller preallocation fits. This round adds one
midpoint retry per reserve call: on `-ENOSPC`, try
`allocated + (256 KiB - allocated) / 2`, cluster-aligned down. The reserve
then ratchets up across the update calls that already happen on every
`$MFT` list change, and stops at the pairs ceiling. No new state, no
change to the repack step, the truncate, or the 256 KiB cap.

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

## 2. Design

In the reserve step of `ntfs_attrlist_update_locked()`
(`core/ntfs/attrlist.c`), between the full-target expand and the repack
retry:

```c
retry_err = ntfs_attr_expand(attr_ni, base_ni->attr_list_size,
			     NTFS_MAX_ATTR_LIST_SIZE);
if (retry_err == -ENOSPC) {
	/* G30: one midpoint retry per call; the reserve ratchets up
	 * across updates (see the design doc). */
	mid_alloc = attr_ni->allocated_size +
		(NTFS_MAX_ATTR_LIST_SIZE - attr_ni->allocated_size) / 2;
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

- One midpoint retry per reserve call, not a binary search to the
  ceiling in one call. A search would re-run ~6 failing allocation
  attempts on EVERY `$MFT` list update forever once the list sits at
  its ceiling (each attempt is a full cluster-allocator scan plus a
  pairs build and rollback). One retry costs at most one extra attempt
  per call over today, and the ratchet converges in ~3 calls because
  the reserve step already runs on every `$MFT` list change.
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

New `test_attrlist_reserve_incremental()` in `core/tests/test_alloc.c`,
next to `test_attrlist_reserve_organic()`:

- Build the 2-cluster fixture (`build_fragmented_fixture_params`
  with 3000 x 8 KiB — the same builder the repack test uses).
- Mount RW, get `$MFT`, call `ntfs_attrlist_update_vfs()` up to 6
  times (the hook already exists; the live create path calls the same
  function). The build itself may already have ratcheted partway — how
  far depends on where in the final batch the list went non-resident —
  so the test does not assert intermediate steps, only the outcome.
- Unmount and assert the on-disk list allocation is one of the three
  reachable midpoint steps — 128 KiB, 192 KiB or 224 KiB — i.e. the
  fallback fired (not 4 KiB) and the ceiling binds (not 256 KiB). The
  allocation can only take the values 4 KiB, 128/192/224 KiB or 256 KiB
  on this fixture, because each reserve call either succeeds at a
  midpoint or fails; the set assertion is the pin. (The probe's
  post-build ratchet lands exactly on 224 KiB; the set covers the
  build-time interleaving, where `$MFT/$DATA` pairs growth consumes
  record-0 space concurrently with the ratchet.)
- Assert runs > 1 (non-contiguous reserve), files lookup-able, then a
  200-file create batch, then `ntfsck` clean (`check_image`).
- Negative control: fix reverted, tests kept — the fixture stays at
  4 KiB, the update calls change nothing, the set assertion fails.

## 5. Honest limitations

- The ceiling still binds below 256 KiB on this fixture (224 KiB):
  the fallback recovers what the pairs budget allows, it does not
  remove the budget. A volume whose record 0 is fuller could cap lower
  still; the reserve then stops at whatever midpoint fits.
- The per-call step values are trajectory-dependent (see §4): the test
  pins the reachable set, not the exact step sequence.
- The steady-state cost on a capped volume is one extra failed expand
  per `$MFT` list update over today (full target + midpoint + repack,
  all `-ENOSPC`, all silent). `$MFT` list updates are rare relative to
  creates, and each attempt is the same order as the file allocation
  the triggering create already does.
- This does not address the sibling item G31 (the shrink-path zone-end
  flaw), which is the same design doc's §4 second half and stays open.
