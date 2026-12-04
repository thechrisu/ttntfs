# G32 — stage the index entry when the parent's $INDEX_ROOT lives in an extent record

Sweep item G32 (round 68 follow-up). Writer-side WAL/log-flush ordering
gap: the last ~194 tail pairs' log records never reached the snapshot
file while their $MFT records were flushed by writeback, leaving
orphan records + a $Bitmap mismatch (2 errors) after replay, which
blocks asserting ntfsck-clean in the F28 test.

## 1. Measured root cause (round 87 probe)

The gap is not a flush-ordering race. It is a staging gap: the
mkdirs were never journaled at all.

Probe (probe_r87.c, phases 0–7; fixture = the F28 test's: 32 MiB,
3000×8 KiB files, delete every other, grow r/q batches until the
$ATTRIBUTE_LIST is non-resident, sync, remount, 2000 mkdir+create
pairs with syncs every 100 up to pair 1000, then a 1000-pair
unsynced tail, snapshot with no sync):

* The snapshot's log walk (from oldest_lsn) contains 2148 records =
  165 file-create transactions only: 165 InitFileRec (records
  10456..10784), 825 CreateAttribute (5/txn), 165 AddIndexEntryRoot,
  165 SetNewAttrSizes, 165 SetBits, 165 Commit, 165 Forget.
  Zero mkdirs, zero AddIndexEntryAllocation (0x0e).
* A raw UTF-16LE scan of the whole 2 MiB $LogFile area finds ZERO
  dir names (n00000, n00500, n01000, n01500, n01750, n01806, n01900,
  n01999, q00000, r00000, d00000) — the mkdir records were never
  written to the log, not merely overwritten by the wrap (the
  adjacent file creates survived).
* The dry-run replay plan (1485 entries) writes only $MFT records
  0..10785 (1156) and the $MFT:$BITMAP cluster at LCN 2 (165
  SetBits). It writes nothing to the root's $INDEX_ALLOCATION
  (ta 0x90). The 990 odd-mft_no writes in 10455..10785 are the
  file creates' AddIndexEntryRoot/$SI updates to the parent dirs'
  own records — not the dirs' creation, and not the root index.
* On-disk pre-replay (full index, both $INDEX_ALLOCATION segments):
  all 2000 n-dirs in $MFT, orphans n01835..n01999 (165, contiguous).
  The root's $INDEX_ALLOCATION has two segments (list: vcn 0 in
  record 5, vcn 336+ in extent record 9050); reading only record
  5's segment undercounts the index (the earlier 881-orphan count
  was that artifact).
* Post-replay lookups (pre-fix): n01806 found, n01850/n01900/n01999 not
  found. Replay restores ~none of the on-disk orphans.

Post-fix (probe, both fixes): the snapshot's log walk holds
6445 records / 449 commits (224 AddIndexEntryAllocation,
ta 0x90 — the mkdirs are journaled), orphans on the snapshot
are 0, and the raw snapshot is ntfsck-clean when ntfsck
replays it itself. The driver's replay still leaves the
replayed image failing ntfsck (430 orphans + a $MFT:$BITMAP
mismatch) — a separate replay-side defect (§7), not the
writer gap. The $MFT grows correctly on replay and the
SetBits land in the right bytes; the tail-lookup defect (§7)
remains: driver lookups for n01800+ still fail after replay,
although the on-disk structures are valid.
* Small-scale control (200 pairs, no log wrap): the walk contains
  50 mkdirs + 50 file creates (50 AddIndexEntryRoot + 50
  AddIndexEntryAllocation, ta 0x90) — mkdirs ARE journaled when
  the root is small.

Instrumented counts (temporary probe globals in namei.c/journal.c,
removed before landing): phase N (2000 pairs) aborts 1998
create transactions at the `ntfs_journal_create_index` staging
site (namei.c journal_stage) and 2 at `ntfs_journal_create_mft_sizes`.
The last create_index outcome is site 1, err -ENOENT: "no
$INDEX_ROOT in the base record".

Cause: `ntfs_journal_create_index` (core/vfs/journal.c) finds the
parent's $INDEX_ROOT with `find_attr(dir_mrec, AT_INDEX_ROOT, I30,
4, ...)` — a scan of the single passed record, the base record.
When the parent's record is full the $INDEX_ROOT is relocated to
an extent record (D14 relocation; in the F28 fixture the root's
$INDEX_ROOT is in record 4944, per its $ATTRIBUTE_LIST). find_attr
returns NULL, the function returns -ENOENT, journal_stage aborts
the transaction, and the create proceeds unjournaled (the
documented -ENOENT fallback). The $MFT record is force-written to
disk (round-76 §7), but the parent index entry and the $Bitmap
bits stay in dirty memory; at snapshot the last ~165 pairs'
entries are lost, and there is no log record to restore them.
The file creates stay journaled (their parent subdirs'
$INDEX_ROOTs are in their base records), which is why the redo
window holds only file creates.

## 2. Fix

Writer-side only, in `ntfs_journal_create_index`. When find_attr
on the base record fails to find the $INDEX_ROOT, resolve it via
the $ATTRIBUTE_LIST with `ntfs_attr_lookup` on a search context
over dir_ni (which follows the list to the extent record), and
use the holding record (ctx->mrec / ctx->attr) and its record
number (ctx->al_entry->mft_reference, or dir_ni->mft_no when the
attribute is in the base record) for the search and the staging:

* Found in the (possibly extent) $INDEX_ROOT: stage
  AddIndexEntryRoot with the holding record's coordinates
  (mft_coords on the holding record's mft_no, attr_off within
  that record). The copy is heap-allocated before the search
  context is released, so the staged bytes do not dangle.
* Not in the root: fall through to stage_index_entry_allocation
  unchanged (it uses the real index lookup, which already
  handles extent segments, and the writer's open-attr table
  resolves runs at replay from the on-disk record).

No replay change: the AddIndexEntryRoot handler applies the entry
to whatever $MFT record the target coordinates resolve to; it is
record-agnostic, and the F28 extent-segment refresh (round 68)
already covers the target page. No log-format change. The DPT
entry is created for the holding record's $MFT page by the
existing txn_add path.

The fast path is unchanged: find_attr on the base record still
runs first, so directories whose $INDEX_ROOT is in the base
record take exactly the old path.

## 3. Scope and non-goals

* This closes the mkdir-journaling gap for any directory whose
  $INDEX_ROOT lives in an extent record (the root is the common
  case; any full directory can relocate).
* `ntfs_journal_snapshot_index_root` has the same single-record
  find_attr shape, but it returns 0 (no snapshot) whenever the
  parent already has an $INDEX_ALLOCATION, which covers the
  relocated-root case; a directory with an extent $INDEX_ROOT
  and no $INDEX_ALLOCATION is not known to occur. Left as is;
  filed as a follow-up (G47) if a construction is found.
* The unjournaled-create fallback itself (journal_stage -ENOENT
  → proceed unjournaled) is unchanged; this fix removes the
  largest remaining trigger for it on the create path.
* The 2 mft_sizes aborts in the probe are the round-76 abort
  hole (an $MFT extension staged then aborted); that path is
  already handled by the begin-sync + record force-write and is
  not this item.

## 4. Test

New test in core/tests/test_journal.c
(`test_g32_index_root_extent_journaled`): build the F28 fixture
shape, verify the root's $INDEX_ROOT is in an extent record
(precondition; SKIP the test if it is not), do N mkdir+create
pairs in the root with no sync, snapshot, then:

* walk the snapshot log and count AddIndexEntryAllocation
  (ta 0x90) records — the mkdirs' index entries. Without the
  fix: 0. With the fix: N (the probe measured 224 in the redo
  window of the full F28 fixture).
* replay a copy and assert it succeeds with records redone.
  ntfsck-clean is NOT asserted: the replayed image still
  fails ntfsck (430 orphans + a $MFT:$BITMAP mismatch) because
  the replay does not restore the tail $INDEX_ALLOCATION
  entries even though the log carries them — a separate
  replay-side defect (§7). The G32 test proves the writer
  gap is closed (the records are in the log); the replay
  defect is a new item.

The test does NOT assert driver lookups for the tail
directories either: after replay the driver fails to look up
entries living in the $INDEX_ALLOCATION extent segment
(vcn >= 336), although the on-disk structures are valid — a
separate mount-time index-lookup defect (§7), not G32.
Presence after replay is covered by the F28 test's existing
n01750 lookup (a base-segment entry, which the driver finds).
The F28 test does NOT gain an ntfsck-clean assertion in this
round: it would fail for the replay defect (§7), not for F28,
and asserting it would conflate the two items.

## 5. Settled decisions

D1, the F24 eager-set/lazy-clear split, errseq, the record-0
MR_LSN stamp, list-growth journaling, the F28 refresh + §7 fix,
the F29 contract, C9–C13, D14 relocation, D15/D16, E17, G30/G31
are unchanged. fskit/ is untouched.

## 6. Companion fix: SetBits logged an absolute bit (round 87)

Found while verifying the replay: the raw snapshot was
ntfsck-clean after the resolve_index_root fix, but the
REPLAYED copy reported 2 bitmap errors (Inode 6:80 volume
$Bitmap, Inode 0:b0 $MFT:$BITMAP) — the $MFT:$BITMAP still
marked only 10325 records while record 0 claimed 10786,
and the volume $Bitmap missed the $MFT-growth clusters —
although the log carried the SetBits records for them and
the plan applied them.

Root cause, writer-side in `ntfs_log_txn_set_bitmap`
(core/logfile/logfile_write.c): it stored the ABSOLUTE bit
number in the redo payload (BR_BITMAP_OFF). The replay
(core/logfile/logfile_replay.c) reads the cluster range
starting at vbo = target_vcn * cluster_size + cluster_off *
512 into its buffer and applies the bit at that
buffer-relative offset (its bounds check adds cbo to boff/8,
and bitmap_op indexes the buffer from roff). So a bit whose
byte sits past the first sector of its cluster (cluster_off
!= 0) landed cluster_off * 512 bytes too far into the
attribute — into the slack past the bitmap data. Measured:
bit 7510 (volume $Bitmap, cluster_off 1) landed at attribute
byte 1450 instead of 938; bit 10337 ($MFT:$BITMAP,
cluster_off 2) at byte 2316 instead of 1292. The replayed
$MFT:$DATA then claimed 111 clusters the $Bitmap said were
free, and the $MFT:$BITMAP still marked only 10325 records
while record 0 claimed 10786 — the 2 ntfsck errors. The
existing logfile tests call ntfs_log_txn_set_bitmap with
cluster_off 0 and small bits, so the bug never manifested
there.

Fix: the writer stores the buffer-relative bit, rel_bit =
bit - vbo * 8, where vbo = target_vcn * cs + cluster_off *
512 (cs from the writer's log geometry). Guards: -EINVAL if
the txn/writer/log is missing, cs is 0, vbo * 8 > bit, or
rel_bit > UINT32_MAX. Both redo and undo payloads use the
same `br`, so the fix covers undo too. Callers unchanged
(they still pass absolute bits); the header doc in
core/logfile/ntfs_logfile.h now states the convention. The
replay needs no change — its buffer-relative convention is
the format, per its bounds check. A focused logfile test
(`test_setbits_cluster_off` in core/logfile/tests/
test_logfile.c) stages a SetBits with cluster_off 2 and
asserts the correct byte is set and the buggy location is
not. Verified in the probe: after the fix the replayed
$MFT:$BITMAP marks 10774 records (highest 10785) instead of
10325, and the $MFT:$DATA grows correctly. The replayed
image still fails ntfsck, but for the separate §7a replay
defect (430 orphans + a residual bitmap mismatch), not for
misplaced SetBits. Open question, not addressed here: whether
Windows-written logs store SetBits bits absolute or
buffer-relative — the driver's own logs are now
self-consistent; Windows-log SetBits with cluster_off >= 1
remains unverified.

## 7. New findings: replay leaves orphans; tail lookups fail (separate defects)

### 7a. Replay does not restore the tail $INDEX_ALLOCATION entries

After both fixes the driver's replay still leaves the
replayed image failing ntfsck: 431 errors = 430 orphaned
files + Inode(0:b0) $MFT:$BITMAP mismatch (measured on rd1,
a replay_device-only replay with no mounts after, via
ntfsck -n with the real exit code — note the probe's
`r87_ntfsck_show` piped through `head`, which hid ntfsck's
exit code, and phase 2's path argument is ignored, so
earlier "replayed image is clean" claims were reading the
raw snapshot, which ntfsck replays itself and reports clean).
The log carries the tail AddIdxAlloc records (224 in the
redo window) and the dry-run plan applies 9 ta=0x90 cluster
writes while skipping 215 as "index block already at or
past lsn", yet the tail entries are not in the index after
replay and the $MFT grew (record 0 $DATA 10585088 →
11044864) without their entries. The $MFT:$BITMAP is nearly
correct after the SetBits fix (10774 bits set, highest
10785, vs 10325 before), but ntfsck still reports the
(0:b0) mismatch — a small residual discrepancy. The likely
site is the replay's AddIdxAlloc application / idempotence:
the "already at or past lsn" skip may be wrong for blocks
flushed without the entry, or the cluster writes land on
the wrong blocks. NOT fixed in round 87: it is a
replay-side defect, not the writer gap G32 names. Filed for
triage as a new sweep item (parent owns the item lists); it
is the remaining blocker on asserting ntfsck-clean in the
F28 test.

### 7b. Tail lookups fail after replay (mount-time index defect)

After both fixes the $MFT grows correctly on replay
(record 0 $DATA 10585088 → 11044864, record 31 highest
2586 → 2698), and the $INDEX_ALLOCATION keeps both segments
(record 5 vcn 0..335, record 9050 vcn 336..371) — but the
driver's B-tree lookup still fails for n01800, n01806,
n01850, n01900, n01950, n01990, n01999 (err -2) on the
replayed image, while n01750 and everything below it
succeed, and live lookups before the snapshot all succeed. It reproduces identically on a fresh mount of the
raw (dirty) snapshot, so it is NOT replay-specific: it is a
mount-time index-lookup defect for entries living in the
$INDEX_ALLOCATION extent segment (vcn >= 336). The
$INDEX_ROOT lookup itself uses the correct search-context
path (ntfs_ir_lookup), and ntfs_attr_map_whole_runlist is
designed to map extents, so the failure is downstream of
those — the exact site is not yet pinned. Filed for triage
as a new sweep item (parent owns the item lists); it blocks
only the tail-lookup assertion in the G32 test, not the
G32 fix itself. The mount-corruption observation from the
same session (431 ntfsck errors on snap1 after 16 read-write
mounts) was NOT reproduced cleanly — a controlled
mount-count test is needed before treating it as real; the
clean1 image (replay + immediate ntfsck, no mounts) was
Clean, and mounts on the correctly-replayed seq1/rd1 images
did not revert the $MFT growth.
