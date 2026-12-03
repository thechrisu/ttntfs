# G31: bound the free-run scan by the zone end (round 86)

Sweep item G31, recorded in `docs/ALLOCATOR-PAGE-SKIP-DESIGN.md` §4
(round 57): "Shrink-path zone-end flaw. After all zones are searched the
MFT zone is halved and the released strip `[new_mft_end, old_mft_end)` is
re-scanned — but `max_empty_bit_range()` scans the whole buffer, which
extends past `zone_end`, so if the longest run in the buffer lies beyond
the strip the inner loop exits without testing the strip's own free runs."

## 1. What the flaw is

`ntfs_cluster_alloc()` (`core/ntfs/lcnalloc.c`) reads the `$Bitmap` a page
at a time. When it needs a fresh guess it calls `max_empty_bit_range(buf,
buf_size >> 3)`, which returns the start of the longest clear run in the
whole buffer. The buffer is a bitmap page: it starts at `bmp_pos` (the
current search position, byte-aligned down) and runs to the end of the
page, so on the last page of a zone it extends past `zone_end`. The
caller's inner loop is guarded by `lcn + bmp_pos < zone_end`, so a return
at or beyond `zone_end` exits the loop at once — and the outer loop then
advances `bmp_pos` by the whole `buf_size`, skipping the rest of the page
in this zone. The zone's own free runs in that page are never tested.

The flaw is in the scan, not in any one path: it can strike wherever a
zone's last page is scanned — the MFT-zone pass, the data2 pass, and the
shrink re-scan alike. The fix bounds the scan by the zone end, at the one
call site.

## 2. Measured: the shrink-path -ENOSPC does not reproduce

The design doc's framing suggests the shrink path could fail `-ENOSPC`
while the strip holds free clusters. It does not, on this tree — measured
with probe `~/workspace/ttntfs-work/probe_r86.c` on the 8 MB fixture
(2047 clusters, MFT zone `[0, 259)`, `$Bitmap` one page):

* Strip run `[200, 204)` + data1 run `[400, 420)`, non-contiguous request
  for 24, no hint: succeeds — `[400 len 20] [200 len 4]`. The data1 pass
  consumes the beyond-strip run first (a non-contiguous request allocates
  every free bit it passes), so by the time the shrink re-scan runs, the
  longest free run left in its buffer is the strip's own. The shrink
  re-scan then finds it.
* Sweep, same two runs, counts 4/8/24, hints -1/50/100/2046/100000,
  contiguous on/off (120 cases): no `-ENOSPC` anywhere, every
  non-contiguous request returns its full count.

So a beyond-strip run can only fool the shrink re-scan if it is still free
at shrink time, and the data1 pass consumes data1 runs before the shrink
ever runs. The shrink-path `-ENOSPC` is not reachable through this defect
on this tree; §4's wording is corrected below, not deleted.

## 3. Measured: the reachable manifestation is the zone-tail skip

The same defect is reachable in the MFT-zone pass, where the zone's own
free runs are skipped in favour of a longer run beyond the zone end —
measured with the same probe (phase 1):

* Free runs `[3, 4)` (the gap in front of `$MFT`, inside the MFT zone)
  and `[500, 520)` (data1), non-contiguous request for 1 cluster, hint 50
  (in the MFT zone, in use): the allocator returns LCN 500. The MFT-zone
  pass and its pass 2 both call `max_empty_bit_range()` on the whole
  buffer, get 500 both times, and exit without testing LCN 3.
* Control, same bitmap, no hint: returns 500 on any tree — the MFT zone
  is skipped by design when the request starts in data1, so data1 is
  searched first. The MFT-zone expectation comes from the hint, not from
  a general preference for the MFT zone.

Returning LCN 3 is the algorithm's intended behaviour: a request with a
hint in the MFT zone searches that zone first ("allocate @count clusters
preferably starting at cluster @start_lcn"), and its free clusters are
fair game there. The flaw subverts the search order — the allocator takes
data1 clusters although free clusters exist in the zone it is searching.

## 4. The fix

`max_empty_bit_range()` takes a bit count now, not a byte count, and
considers only the first that many bits:

```c
static s64 max_empty_bit_range(unsigned char *buf, int nbits)
```

The single caller passes `min(buf_size, zone_end - bmp_pos)` bits — the
buffer's own size, capped by the distance to the zone end. Full bytes are
scanned with the existing fast paths (`0` / `255`); a trailing partial
byte is scanned bit by bit, low bits only. A run that starts at or beyond
`zone_end` can no longer be returned, so the inner loop no longer exits
on the zone's last page while the zone still holds free runs.

What the fix does not change:

* The round-57 re-scan behaviour is preserved: only the top of the scan
  is bounded, so a re-scan can still return an earlier hole in the same
  buffer (the returned runlist is ordered by VCN, not by LCN).
* When `zone_end - bmp_pos >= buf_size` the limit is the buffer size —
  identical to the old call. Only the zone's last page changes.
* Termination is the same as round 57's §3 argument: each re-scan either
  allocates at least one cluster (`clusters` decreases) or returns -1
  and the loop breaks.
* No change to which clusters are recorded or how: the same bitmap bits
  are set in the page cache and written back through the same path, and
  the callers' journaling is untouched. Crash safety is as
  `ALLOCATOR-PAGE-SKIP-DESIGN.md` §5.

## 5. Tests

In `test_alloc_cases` (`core/tests/test_alloc.c`), on the same 8 MB
fixture (2047 clusters, MFT zone `[0, 259)`):

* **F — the discriminator.** Crafted `$Bitmap`: all used except `[3, 4)`
  and `[500, 520)`. Non-contiguous request for 1 cluster, hint 50.
  Pre-fix: returns `[500 len 1]`. Post-fix: returns `[3 len 1]`. The
  no-hint control on the same bitmap returns `[500 len 1]` on both trees.
* **G — the shrink path still works.** Crafted `$Bitmap`: all used except
  `[200, 204)` (first strip `[129, 259)`) and `[400, 420)` (data1).
  Non-contiguous request for 24, no hint. Returns `[400 len 20] [200 len
  4]` — the data1 pass first, the strip via the shrink re-scan. Passes
  pre- and post-fix; it guards the fix against breaking the shrink path
  (e.g. an off-by-one excluding the strip's last cluster), it does not
  discriminate.

Negative control for F: run against the pre-fix allocator and confirm it
returns LCN 500.

## 6. Follow-up

`docs/ALLOCATOR-PAGE-SKIP-DESIGN.md` §4 is updated to record this
resolution: the shrink-path `-ENOSPC` does not reproduce (§2 above), and
the reachable form of the defect — the zone-tail skip — is fixed here.
