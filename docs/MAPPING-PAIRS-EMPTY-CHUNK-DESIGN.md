# Mapping-pairs empty-chunk design (round 56, sweep A2)

## Status

Design only. The resident-map fix (the cause of round 51's (b) errors)
is a separate commit. This doc records a second, latent defect found by
direct encode/decode probing during the same investigation, with the fix
options and the evidence. No code change lands with this doc.

## 1. The defect (proven by direct test)

`ntfs_mapping_pairs_build()` can emit a mapping-pairs chunk that encodes
ZERO runs for a non-empty VCN range, and `__ntfs_attr_update_mapping_pairs()`
commits it. The on-disk record then holds an empty pairs array with a
non-empty VCN range and non-zero sizes, which
`ntfs_mapping_pairs_decompress()` rejects ("Invalid empty mapping pairs
array", -EIO) -- a remount-RO under errors=remount-ro.

Reproduction (direct round-trip probe, `probe_pairs`, 305 checks, 1 failure
on current code, rebuilt against the fresh merged lib):

- Runlist: [hole len 4, data @900000 len 8, data @900000+0x8000 len 8],
  split with cap 3 bytes.
- The second chunk's first run (data @900000) needs 5 bytes
  (1 header + 1 length + 3 LCN-delta); the cap is 3.
- `ntfs_mapping_pairs_build()` writes the length byte, fails on the LCN
  bytes, then writes the terminator at the run's start position,
  producing chunk bytes `00 08 a0` -- an empty pairs array for VCNs 4..11.
- The decoder rejects it. The caller does not check for zero progress
  (`stop_vcn` unchanged) and commits the empty chunk.

Trigger shape: a chunk whose FIRST run's encoding exceeds the chunk's
buffer. The first run's size grows with the LCN-offset field width
(wide deltas: 3-byte LCN on large volumes / high LCNs) and with the run
length; the chunk's buffer shrinks when the record is crowded
(`exp_max_mp_size` = free space + current pairs size, in
`__ntfs_attr_update_mapping_pairs`). The realistic case is a crowded
base record (record 0) meeting a first run with a wide LCN delta.

This defect is NOT the cause of round 51's (b) errors: those were the
resident-map bug (a resident $ATTRIBUTE_LIST handed to the decoder),
fixed separately. No organic VFS-level reproduction of the empty chunk
has been observed (the 128 MB frag probe's errors were the resident-map
bug; organic $MFT fragmentation alone does not produce it at 32/64/128 MB
with the recipes tried). It is a latent encoder-contract defect, proven
at the encode/decode boundary, not yet shown reachable through the driver.

## 2. Why the build produces it

In `ntfs_mapping_pairs_build()` (`core/ntfs/runlist.c`):

- `dst_max = dst + dst_len - 1` reserves the last byte for the terminator.
- Each run is written (length bytes, then LCN bytes) and committed only
  if `dst_next <= dst_max`; otherwise `goto size_err`.
- `size_err:` sets `*stop_vcn = rl->vcn` (the run that did not fit) and
  unconditionally writes the terminator `*dst = 0` at the current
  position, returning -ENOSPC.
- When ZERO runs were encoded, `dst` is still the chunk start, so the
  terminator lands at offset 0: an empty chunk. The caller treats
  -ENOSPC as "chunk full, move to the next chunk" and commits it
  (sets `highest_vcn`, marks the record dirty) without checking that
  `stop_vcn` advanced past the chunk start.

Note the build DOES always terminate the chunk (the terminator is
written at `size_err` too), so a partial chunk with >= 1 run is
well-formed and decodable. Only the zero-run case is invalid.

## 3. Fix options

### Option A: build pre-checks the first run's fit (preferred)

In `ntfs_mapping_pairs_build()`, before writing anything, compute the
first run's encoded size (header + length bytes + LCN bytes, mirroring
the partial/full-run accounting, including the hole case) and, if it
exceeds `dst_len - 1` (one byte reserved for the terminator), return
-ENOSPC immediately with `*stop_vcn = first_vcn` and `dst` untouched.

- Contract: on -ENOSPC with `stop_vcn == first_vcn`, the destination
  is untouched. The caller can then safely retry or fail without the
  record holding partial bytes.
- The caller (`__ntfs_attr_update_mapping_pairs`) must still check for
  zero progress (`stop_vcn == chunk start`) and NEVER commit a
  zero-run chunk: for the base record, free space in the record
  (`ntfs_inode_free_space` + attrlist update, as the existing
  $ATTRIBUTE_LIST branch does) and retry; for an extent record, the
  record cannot hold even one run, so allocate a fresh extent record
  for the remainder and drop the too-small extent (the existing
  finished-build deallocation pass only runs when the build completes,
  so the drop path needs care).
- Cost: the pre-check duplicates the first-run size accounting (risk of
  divergence from the write path; must be kept in sync and covered by
  the split-sweep test below).
- Crash-safety: the record is untouched on the failure path, so a crash
  at any instant leaves the volume as it was; the operation either
  completes with valid pairs or fails cleanly with -ENOSPC.

### Option B: caller checks zero progress, build unchanged

In `__ntfs_attr_update_mapping_pairs()`, after each build, check
`stop_vcn == chunk start`. On zero progress, do not commit; free space
and retry (base record) or fresh extent (extent record), as in A.

- Problem: the build has ALREADY written partial bytes (length/LCN
  bytes of the failed first run) into the record at `dst+1..` before
  failing. If the caller retries, the retry rebuilds the chunk from
  `dst` and overwrites the partial bytes -- safe. But if the caller
  cannot free space and returns -ENOSPC, the in-memory record keeps
  the partial bytes (the page cache holds them even though the record
  is not marked dirty), and a later decode of that in-memory record
  would see garbage. The caller would have to restore the old pairs
  bytes or force a re-read from disk on the failure path -- extra
  surgery, easy to get wrong.
- So B alone is NOT sufficient; it needs the restore/re-read step,
  which makes it larger than A.

### Option C: relax the decoder (REJECTED)

Allow an empty pairs array for a non-empty VCN range in
`ntfs_mapping_pairs_decompress()` (treat it as "no runs mapped").

- Rejected: an empty pairs array for a non-empty attribute is corrupt
  by the on-disk format (upstream rejects it; the check was ported from
  upstream 766062a82e1c). Silently accepting it would mask real
  corruption and let a torn/partial write pass as valid. A torn volume
  must be detected, never papered over (hard crash/disconnect
  constraint).

## 4. Decision

Option A (build pre-check + caller zero-progress guard). The decoder
stays strict (option C rejected). The build's contract becomes
explicit: a chunk always encodes >= 1 run, or the build fails with the
destination untouched.

## 5. Test plan (for the code commit)

- Direct round-trip test (the `probe_pairs` cases, in `test_alloc.c` or
  a new `test_runlist.c`): single-run lengths and two-run LCN deltas at
  the signed boundaries; 60-run fragmented runlist with a split sweep
  over every cap; holes interspersed with wide deltas plus split sweep;
  huge runs plus split sweep; hole-first with high absolute LCN plus
  split sweep. The discriminating case is hole-first-split cap 3
  (chunk `00 08 a0`, decoder rejects on current code). Negative
  control: the test fails without the fix (1 failure) and passes with it.
- VFS-level test if a deterministic construction is found (crowded base
  record + wide first-run LCN through the driver, asserting no
  remount-RO and ntfsck clean). No organic construction is known yet;
  do not block the fix on one -- the round-trip test is the evidence.
- Composition: the fix must compose with round 53's replay runs-refresh
  and round 55's segment-list refresh (a chunk that previously would
  have been empty now never reaches the disk, so replay never sees it).
  Run the full pre-push gate (test_journal, test_crash) before pushing.

## 6. Open questions

- Is the empty chunk reachable through the driver at all (organic
  crowded-record + wide first run), or only through the direct
  encode/decode boundary? If it is unreachable in practice, the fix is
  still worth landing (it hardens an encoder contract the update path
  relies on), but the VFS-level test may stay open.
- Does the caller zero-progress handling need the fresh-extent path
  (extent record too small for one run), or is the base-record
  free-space retry sufficient in practice? Extent records are ~900
  bytes of pairs space and never crowded in practice, but the code
  must handle it without corrupting the volume (fail cleanly with
  -ENOSPC rather than commit an empty chunk).

## 7. Implementation notes (round 69, F29)

Option A landed as decided, with two implementation choices worth
recording (neither changes the decision):

- The build pre-check does NOT hand-duplicate the first-run size
  accounting. It calls `ntfs_get_size_for_mapping_pairs()` over the
  first run only (`last_vcn` = the first run's last VCN), so the
  accounting cannot diverge from the write path -- the §3 cost
  ("must be kept in sync") is discharged by construction. The check
  is `first_size > dst_len` (the size includes the terminator byte).
  A `first_size <= 0` (runlist error) falls through to the normal
  path, which reports the same error. The build's doc comment now
  states the contract explicitly: on -ENOSPC with
  `*stop_vcn == first_vcn`, the destination is untouched.
- The caller guard in `__ntfs_attr_update_mapping_pairs()` is
  zero-progress (`stop_vcn` unchanged from the chunk start, i.e. the
  record's `lowest_vcn`):
  - Base record: free space and retry, mirroring the existing
    `$ATTRIBUTE_LIST` branch (`ntfs_inode_free_space(base_ni, need)`
    where `need` is the first run's size shortfall, then
    `ntfs_attrlist_update_locked`, then `goto retry`), with the same
    guards (`locked_ni == ni` or `defer_attrlist` returns -ENOSPC
    instead). The first extent must stay in the base record.
  - Extent record: mark it for deletion
    (`highest_vcn = NTFS_VCN_DELETE_MARK`) and continue; the next
    record takes the chunk's `lowest_vcn`. The build pre-check left
    its old pairs untouched, so nothing stale is committed.
  - The finished-build deallocation pass used to run before the
    fresh-record loop, so a dropped extent whose remainder only
    completes in a fresh record would have leaked. It now runs once,
    after both loops, on a fresh search context; the bottom loop
    sets `finished_build` when a dropped extent is waiting for it.
    `dropped_extent` is reset on `retry` with `finished_build`: a
    retry rebuilds every record from the runlist, which overwrites
    any mark.
  - The fresh-record loop gets a pre-add fit check (same first-run
    computation as the build pre-check): if the first run does not
    fit in the fresh record, it fails with -ENOSPC before the
    extent is added, so no record or attrlist entry is left behind
    and the loop cannot allocate records forever. A fresh record
    always has room for one run (at most 17 bytes), so this is
    defence-in-depth.
  - The other `ntfs_mapping_pairs_build()` callers (mft.c
    $MFT/$MFTMirr extension and restore paths, attrib.c
    resident-to-non-resident conversion) treat any build error as
    fatal and undo; they need no guard -- the pre-check's
    "destination untouched" contract is what protects their
    restore paths from partial bytes.

- Honest limitation on the mark-then-deallocate window: marking a
  too-small extent for deletion and removing it in the
  finished-build pass is the existing mechanism (the main loop
  already marks later extents that way); this round extends its
  window across the fresh-record loop. A failure between marking
  and removal (e.g. an allocation failure) would leave a
  `DELETE_MARK` record dirty in memory. The trigger requires an
  extent record with under 18 bytes of pairs space, which has never
  been observed and cannot occur for a fresh record; the guard is
  defence-in-depth for a case the format makes practically
  unreachable.

- Test: the round-trip test is the evidence (new `test_runlist.c`,
  direct build/decode boundary, fake in-memory volume). It proves
  the build contract (a chunk always encodes >= 1 run or fails with
  the destination untouched) and that the decoder stays strict on
  the exact empty-chunk bytes from §1. It does NOT prove the caller
  guard end-to-end (no organic crowded-record + wide first run
  construction is known); the VFS-level test stays open per §5.
