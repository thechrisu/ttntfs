# Allocator page-skip: a non-contiguous request collects one run per bitmap page (round 57 design)

## 1. The defect

`ntfs_cluster_alloc()` (`core/ntfs/lcnalloc.c`) scans the `$Bitmap` one page
at a time. Inside a page it jumps to the longest free run
(`max_empty_bit_range()`), allocates it, and when the next cluster is in use
it clears the guess and `break`s out of the inner loop. The outer loop then
does `bmp_pos += buf_size` — it skips the rest of the page. A non-contiguous
request therefore collects at most **one run per bitmap page per zone pass**,
whatever the page still holds.

On a fragmented volume that fails allocations while clusters are free. The
round-51 fixture (32 MiB, 3000 x 8 KiB files, delete every other, grow empties
until `$ATTRIBUTE_LIST` is non-resident) has 2570 free clusters, all in
1-2-cluster holes, longest free run 2. Measured on it (probe
`tmp/r57/probe.c`, `tmp/r57/probe2.c`, both throwaway, never committed):

| request | result (pre-fix) |
|---|---|
| 64 clusters, contiguous | 1 run of 2 (correct: no 64-run exists) |
| 64 clusters, non-contiguous | `-ENOSPC` with 2570 free |
| 8 clusters, non-contiguous | `-ENOSPC` with 2554 free |
| 3 clusters, non-contiguous | 2 runs (2+1) — succeeds |
| 2 clusters, non-contiguous | 1 run of 2 — succeeds |

So the allocator collects ~2 runs per full sweep on a one-page bitmap
(pass 1: one run; pass 2: one run; the MFT-zone shrink re-scans collect
none — see §4). Any non-contiguous request larger than ~4 clusters fails.

## 2. What this is, and what it is not

* **H1 (wrong):** the allocator misses a >=64-cluster run. The `$Bitmap`
  scan proves no such run exists anywhere (longest free run 2). The
  contiguous short run is correct upstream `is_contig` semantics (U14:
  "a caller that asked for contiguous clusters uses the first run alone").
* **H2 (right):** the defect is the non-contiguous scan. It is the actual
  blocker for the repack's organic reserve trigger (round-51 follow-up (c),
  D8 in `docs/MFT-TAIL-RESERVE-DESIGN.md`): the reserve step
  (`ntfs_attrlist_update_locked`) expands the list to 256 KiB via
  `ntfs_non_resident_attr_expand`, which tries contiguous first (short run,
  discarded) and then non-contiguous — and the non-contiguous retry fails
  `-ENOSPC` on the fragmented volume, so the list stays at 4 KiB and the
  repack fallback (which needs a 64-cluster contiguous run that does not
  exist) fails too. The reserve is optional, so the failure is silent.
* **Not U13.** U13 (`18d4d2a3ce75`, backported round 36) fixed the same
  page-skip shape on the *hint* path (`if (!used_zone_pos)` restart). This
  defect is the same skip on the *no-hint* path, which U13 does not touch.
  Whether upstream mainline has since fixed the no-hint path too is
  unverified: git.kernel.org returned 403 when the round-57 agent tried to
  fetch commit `18d4d2a3ce75` (2026-12-01), and the fetch was not retried
  through another endpoint. A later round can compare upstream's current
  `fs/ntfs/lcnalloc.c` against this fix.

## 3. The fix

One line in the inner loop's guess/set-bit branch (`core/ntfs/lcnalloc.c`,
`ntfs_cluster_alloc()`):

```c
if (has_guess) {
    if (*byte & bit) {
        if (is_contig == true && prev_run_len > 0)
            goto done;
        /* A non-contiguous request (or a contiguous one with no
         * run yet) must keep scanning this bitmap page: breaking
         * out here makes the outer loop skip the rest of the
         * page, so the request collects at most one run per page
         * per zone pass and fails -ENOSPC on a fragmented volume
         * while clusters are free (round 57 probe: 64 clusters,
         * 2554 free, longest run 2). Clear the guess and look
         * for the next longest free run in the same buffer. */
        has_guess = 0;
        continue;   /* was: break; */
    }
}
```

Why this shape, and not a forward-only bounded re-scan:

* The re-scan calls `max_empty_bit_range()` on the whole buffer again, so
  the next run can start *before* the current position (an earlier hole).
  That is safe because the returned runlist is ordered by VCN, not by LCN
  — and the current code already returns non-monotonic LCNs: pass 2 appends
  runs from an earlier part of the zone after pass 1's runs (probe2's
  non-contiguous 3-cluster request returned `[2035 len 2] [2031 len 1]`).
  No caller assumes LCN monotonicity (`ntfs_attr_map_cluster` merges by
  VCN; the dealloc callers free runs in any order). A forward-only variant
  would add offset arithmetic for no correctness gain.
* The contiguous case is unchanged: a run in progress still ends at the
  first set bit (`goto done`), and the U14 non-adjacency guard still
  returns a run alone after a page/zone jump. The `continue` path for a
  contiguous request is only reached with no run yet (hint cluster in
  use), where taking the longest free run in the page is strictly better
  than skipping the page.
* Termination: each re-scan either allocates at least one cluster
  (`clusters` decreases) or `max_empty_bit_range()` returns -1 and the
  loop breaks. Re-scans per page are bounded by clusters allocated + 1.

## 4. What the fix does not cover (follow-up, not this round)

* **Record-0 mapping-pairs budget (found while testing the fix).** On
  the round-51 fixture (2-cluster holes) the reserve to 256 KiB is
  unreachable even with a perfect allocator: 32 runs need ~112 bytes of
  mapping pairs, but the pairs of `$ATTRIBUTE_LIST` must fit in the base
  MFT record (NTFS invariant; `__ntfs_attr_update_mapping_pairs`
  refuses to spill them to extension records and instead tries
  `ntfs_inode_free_space`), and record 0 holds only the list,
  `$STANDARD_INFORMATION` and `$MFT`'s `$DATA` -- none movable -- with
  80 bytes free. Measured: a single expand grows the list to 128 KiB in
  16 runs, then the 256 KiB expand fails `-ENOSPC` on pairs space
  (expand to 8 KiB works). So the organic e2e test uses 8-cluster holes
  instead (§6). Resolved in round 85 (sweep G30,
  docs/G30-RESERVE-INCREMENTAL-DESIGN.md): the reserve now retries one
  midpoint per update call, so the list ratchets 128 -> 192 -> 224 KiB
  (28 runs, the pairs ceiling on this fixture) across update calls; the
  256 KiB target itself stays unreachable, and the pairs budget is still
  not surfaced -- the reserve fails silently by design (it is optional).
* **Shrink-path zone-end flaw.** After all zones are searched the MFT zone
  is halved and the released strip `[new_mft_end, old_mft_end)` is
  re-scanned — but `max_empty_bit_range()` scans the whole buffer, which
  extends past `zone_end`, so if the longest run in the buffer lies beyond
  the strip the inner loop exits without testing the strip's own free
  runs. Narrow (only on the last-resort shrink path) and independent of
  the page-skip; record as a follow-up.
  Resolved in round 86 (sweep G31, docs/G31-ZONE-END-SCAN-DESIGN.md):
  the scan is now bounded by the zone end everywhere (`max_empty_bit_range`
  takes a bit count; the caller passes `min(buf_size, zone_end - bmp_pos)`).
  Measured first: the shrink-path `-ENOSPC` does *not* reproduce — the
  data1 pass consumes the beyond-strip run before the shrink ever runs, so
  the shrink re-scan finds the strip's own runs (probe_r86 phases 2–4:
  120 cases, no `-ENOSPC`). The reachable form of the defect is the
  zone-tail skip in the MFT-zone pass (a hint in the MFT zone skips its own
  free run at LCN 3 for a longer run in data1), proven by test case F.
* No change to the reserve/repack path itself: with the allocator fixed,
  the expand's non-contiguous retry succeeds and the reserve is
  established by expansion, so the repack stays the (unavailable, and
  correctly optional) fallback on fragmented volumes.

## 5. Crash safety

The fix changes only *which* free clusters are chosen, not how they are
recorded: the same bitmap bits are set in the page cache and written back
through the same path, and the callers' journaling is untouched. A crash
mid-allocation leaves either the old bitmap or the new bitmap, both valid;
at most clusters are leaked (allocated but unreferenced), which chkdsk
reclaims. No new persistent-state transition and no change to the
repack/expand crash windows (round 51 W1–W5).

## 6. Tests

* **Unit (`test_alloc_cases`, case E):** crafted `$Bitmap` on the 8 MB
  volume, 16 clusters free in eight 2-cluster holes spread across the
  data zone; non-contiguous request for 8 clusters, no hint. Pre-fix:
  `-ENOSPC` (one run collected). Post-fix: 8 clusters in 4 runs.
* **End-to-end (`test_attrlist_reserve_organic`):** a 32 MiB fixture
  built entirely by creating files (700 x 32 KiB, every other deleted,
  then `$MFT` grown with empties until the list is non-resident). The
  free space is 8-cluster holes with no run of 64 anywhere, so the
  reserve can only fire through the non-contiguous expand; the list
  must reach 256 KiB in more than one run. Pre-fix it stays 4 KiB
  (the reserve fails silently both ways); post-fix the expand succeeds.
  The 2-cluster-hole fixture cannot serve here, for the pairs-budget
  reason in §4. Files stay lookup-able and ntfsck is clean.
* Negative control for both: run against the pre-fix allocator and
  confirm they fail.
