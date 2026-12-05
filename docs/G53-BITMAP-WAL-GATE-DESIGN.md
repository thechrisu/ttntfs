# G53 — volume $Bitmap folio WAL gate (round 100)

## The gap

`ntfs_write_folio` (core/vfs/aops.c) WAL-gates only the `$MFT:$BITMAP`
folio while a journal transaction is open. MFT-record folios are gated in
`ntfs_write_mft_block` (core/ntfs/mft.c) and inode writeback is gated in
`ntfs_write_inode` (core/vfs/inode.c). The volume `$Bitmap` folio
(record 6, `$DATA`) has NO gate: the background writer thread
(`platform/pagecache/pagecache.c`, 200 ms tick, flushes folios dirty for
longer than `NTFS_WRITEBACK_INTERVAL_MS` = 1000 ms) can flush it
mid-transaction, putting a mid-transaction bitmap on disk ahead of the log.

The cwrite transaction stages its `$Bitmap` delta (SetBits for allocated,
ClearBits for freed, from the run-list set difference) only at finish,
after the compressed write has allocated new clusters, written the new
data, and punched the old blocks. Between the first punch and the finish,
the in-memory bitmap is in a state no log record describes: bits for
freed clusters are clear, bits for not-yet-allocated clusters are clear,
and — for clusters that survive in both the old and the new run list
(e.g. an untouched compression block) — bits the staged delta never
mentions at all. A background flush in that window writes that
mid-transaction page to disk. A crash cut after the flush but before the
commit's log appends then leaves the old mapping pairs on disk over a
bitmap the log cannot repair, and replay — correctly, given the log —
leaves the volume in the unrecoverable shape: "inode 32 references
cluster N, which $Bitmap marks free, after replay". ntfsck agrees
post-replay ("Inode(6:80): Cluster bitmap of fsck and disk are
different").

## Measured repro (pre-fix)

Base image: `sub/j.txt`, compressed, 200 KiB of incompressible bytes.
Its `$DATA` run list is a single run, LCN 2560–2610 (51 clusters).
After the two-block compressed write (64 KiB of 'D' at offset 32 KiB),
the run list is 2611–2619 (block 0, new), 2620–2628 (block 1, new) and
2592–2610 (block 2, untouched, surviving in both lists). The staged
bitmap delta is ClearBits 2560–2591 and SetBits 2611–2619 + 2620–2628;
clusters 2592–2610 appear in NO log record, and 2560 is the first freed
cluster — so both observed failing clusters (2560, 2608) are exactly the
clusters a mid-transaction bitmap flush can strand.

Loaded ctest -j2, unfixed tree: run 2 (UBSan) failed with 5 cwrite FAIL
lines — `cwrite-overwrite` cut 5 / cluster 2560, `cwrite-append` cut 7 /
cluster 2608, `cwrite-two-block` cut 13 — each also failing ntfsck
post-replay. Runs 1 and 3 (plain) passed: the failure needs the
background flush to land in the 1–3-write window between the flush and
the commit, so it is intermittent per run but deterministic in
mechanism.

A temporary instrumented build (R100PROBE markers, scratch clone only)
fired `bitmap-folio-flush-during-txn folio=0` TWICE in one loaded
`test_crash` run: the volume `$Bitmap` folio is flushed while a
transaction is open, in the live test. The `$MFT:$BITMAP` and MFT-folio
deferral markers fired zero times in the same run — those gates hold;
only the volume `$Bitmap` was ungated.

## The fix (2 sites, one file)

`ntfs_write_folio` (core/vfs/aops.c) — both gates are the same
one-line pattern (re-dirty the folio and return 0 while a transaction
is open), alongside the existing `$MFT:$BITMAP` gate:

1. Volume `$Bitmap` folio (`ni->mft_no == FILE_Bitmap && ni->type ==
   AT_DATA`): see "The gap" above. The next writeback, after the
   commit, picks it up. The only cost of a deferred retirement is log
   space (an unretired DPT entry), as the existing gate's comment
   already notes. All `$Bitmap` folio flushes — background writer,
   sync writeback, fsync writeback — go through `ntfs_write_folio`,
   so the one gate covers them all; the allocator itself only sets
   `need_writeback` (it never writes the page synchronously).
2. `$INDEX_ALLOCATION` folio (`ni->type == AT_INDEX_ALLOCATION`):
   added after the landing loop's run 6 exposed a second failure of
   the same class (see "Land 6" below). A temporary notification
   marker measured the root's `$INDEX_ALLOCATION` folios flushed
   mid-transaction eight times in one loaded `test_journal` run
   (record 5, type 0xa0, 4096-byte folios) — the same WAL hole class
   as the `$Bitmap` folio, and the most likely source of the two
   DeleteDirtyClusters that landed ahead of the append's opens in
   land 6. Same deferral, same cost.

No replay change: the log already carries the correct delta; the defect
was the disk getting ahead of it, not the log. No new test: the existing
cwrite cut-point sweeps are the regression test for the `$Bitmap` gate,
and the existing `test_journal` exact-walk pins are the regression test
for the IA gate — they failed intermittently pre-fix and must pass
repeatedly post-fix (landing criterion below). The run-99
`test_cwrite_overwrite_journaled` flush-split failure (an intermediate
flush notification splitting the sync's DeleteDirtyClusters) is the
same root cause — a mid-transaction flush firing its notification —
and is covered by the same gates; the landing runs watch for it in
`test_journal`.

## Land 6 — the second failure (journal exact-walk, same class)

Landing run 6 (UBSan, 5 Dec 10:02:46) failed with 0 cwrite FAIL
lines but `test_journal` failing in `test_cwrite_append_journaled`:
the walk had 67 records but two DeleteDirtyClusters landed at
[51]/[52] ahead of the append's opens, shifting its 10 records to
[53..62] (the 6 DeleteDirtyClusters split 2 early + 4 late, total
still 67), all the LSN pins shifted by the same 2-record offset, and
the second replay redid 4 records and wrote 1 cluster (want 0/0) —
the file's MR_LSN predating the append's commit, so replay redoes
the append's records. This is the round-99
`test_cwrite_overwrite_journaled` flush-split shape, in the append
test, on the `$Bitmap`-gated tree — so the `$Bitmap` gate did NOT
prevent it.

Measurements that followed (temporary R100PROBE markers, scratch
clone only, all removed before landing):

- A 2-second sleep inserted between the setup write and the append
  deterministically reproduced a walk shift (`s.n == 68, want 67`)
  — proving the exact-walk pins are sensitive to background flush
  timing in that window. It did NOT reproduce the replay-redo-4
  (replay stayed 0), so the sleep's flush and land 6's flush are
  not the same flush.
- A notification marker firing on every flush notification showed
  mid-transaction flushes from two ungated paths: the root's
  `$INDEX_ALLOCATION` folios (8 hits in one partial loaded run) and
  a direct single-record write of MFT record 5155 via
  `write_mft_record_nolock` (2 hits; `ntfs_mft_record_free` /
  alloc-rollback path, NOT gated — left alone, see below).
- Six further loaded `test_journal` runs with the all-notifications
  marker: 9706 checks, 0 failures each — the journal failure rate
  is ~1 in 8 runs, so it did not re-fire under the marker.

The IA gate (fix site 2 above) is the measured response to the
first of those two paths. The replay-redo-4 half of land 6 was NOT
reproduced in isolation and its exact flush is unpinned; if it
recurs on the final (two-gate) tree, it gets its own round.

## Scope boundaries (not this round)

- The direct single-record write path (`write_mft_record_nolock`,
  used by `ntfs_mft_record_free` and the alloc-rollback paths, which
  the inode.c comment says "must complete") is NOT gated. A
  mid-transaction direct write of MFT record 5155 was measured (2
  hits in one loaded run), but its caller and its role in land 6
  were not pinned, and gating a must-complete path is a design
  decision for its own round, not a one-line gate.
- The `ntfs_may_write_mft_record` folio-path predicate still uses
  `I_DIRTY_DATASYNC` (noted since rounds 91–99); untouched here.
- The `DBG ow` diagnostic guard (`test_truncate_shrink_journaled`,
  `test_unlink_reparse_journaled`) still fires on the passing case;
  harmless stderr noise, separate cleanup.

## Landing criterion (as landed)

Met in full, 5 Dec 2026. Final tree: volume `$Bitmap` + `$INDEX_ALLOCATION`
WAL gates, `core/vfs/aops.c` +39 lines only, plus this design doc (new).
All probe markers removed (0 `R100PROBE` strings in any landing binary).

- Final landing loop (10 consecutive loaded ctest -j2 runs, alternating
  plain/UBSan, 5 Dec 11:13–12:44 GMT): 10/10 green, 0 cwrite FAIL lines,
  0 test_journal FAIL lines, 100% tests passed (22/22) every run.
  Run 9's first attempt was killed mid-run by a VM restart (no result,
  infrastructure); it was re-run on the same tree and binaries and
  passed, so the chain is 10 green runs with one restart-interrupted
  attempt, recorded honestly here.
- Pre-push 8/8 PASS on the final tree, 1150 s (5 Dec 13:03 GMT;
  ci.sh --quick 1141 s). The only FAIL lines in the log are the known
  Linux non-failures (Swift unit tests, app build) and the expected
  fuzz "MOUNT FAILED" lines. Swift stages are left to macOS CI, as
  usual.
- Standalone counts, ctest env, final tree, both builds:
  test_alloc 745/0, test_journal 9706/0, test_crash 10216/0 (plain and
  UBSan identical). test_journal 9706 is within the known 9579↔9936
  run-to-run variation; the count is not a pass criterion.
- Negative control: the unfixed tree failed 1 of 3 loaded runs
  (5 cwrite FAIL lines, each also failing ntfsck post-replay). The
  `$Bitmap`-only tree passed 8 of 9 first-loop runs (land 6 failed on
  the journal exact-walk; land 9 killed by a VM restart) plus 2
  instrumented fixed runs at 10489/0 and 7 loaded test_journal runs
  at 9706/0. The two-gate tree passed 10/10.

Honest limitations: the replay-redo-4 half of land 6 was never
reproduced in isolation and its exact flush is unpinned — if it
recurs on this tree it gets its own round. The direct
single-record-write path (`write_mft_record_nolock`) is ungated by
design (see "Scope boundaries"); a mid-transaction write of MFT
record 5155 was measured twice in one loaded run. No dedicated
crash test exercises a `$Bitmap`-gated or IA-gated split + crash
beyond the existing cut-point sweeps.

## New finding for triage: direct MFT record writes ungated

See "Land 6" and "Scope boundaries" above. `write_mft_record_nolock`
writes a single MFT record directly, bypassing the
`ntfs_write_mft_block` gate, and its flush notification fires
mid-transaction (record 5155 measured twice in one loaded
`test_journal` run). A probe round should pin which caller writes
mid-transaction (`ntfs_mft_record_free` vs an alloc-rollback path)
and whether gating it — or gating only its notification — is safe.
