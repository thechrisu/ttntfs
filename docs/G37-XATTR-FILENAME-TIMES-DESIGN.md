# G37: stage $FILE_NAME times in the xattr class

Round 103, 5 Dec 2026. Status: landed (commit TBD).

## The gap

The xattr class (`ntfs_journal_xattr_begin` /
`ntfs_journal_xattr_finish`, `core/vfs/journal.c`) stages its $SI
ctime bump (`stage_si_36`) and its ADS net effect
(`stage_xattr_ads`) but no $FILE_NAME record. After a crash and
replay the $SI times and the parent index entry's $FILE_NAME times
disagree, and a loser-undo of the xattr transaction has no
$FILE_NAME payload at all.

Measured by probe `tmp/probe_r103a.c` on the unfixed tree (live
head 7ddccbaf6b2e). Setup: sub/s.txt, T0 utimens 2020-01-02
03:04:05 UTC + sync, T1 utimens 2021-06-07 08:09:10 UTC with NO
sync, then `ntfs_setxattr(f, "user.b", "xyz", 3, 0)` (bumps ctime
to wall-clock now). The walk (60 records):

- T0 setattr [41..47]: $SI [42] redo mtime=T0, $FILE_NAME [43]
  redo mtime=T0.
- T1 setattr [48..52]: $SI [49] redo mtime=T1 undo=T0,
  $FILE_NAME [50] redo mtime=T1 undo=T0.
- xattr transaction [53..59]: Open [53], $SI36 [54] redo
  mtime=T1 undo=T1 redo_ctime=now undo_ctime=T1-time, ADS
  CreateAttribute [55], Commit [56], Forget [57], then the
  probe's sync DDCs [58..59]. **No $FILE_NAME record.**

The only $FILE_NAME records in the whole walk are the two
setattr transactions'. The xattr's ctime bump is journaled in
$SI only.

## The fix

`core/vfs/journal.c`, one new static helper + one call:

- `stage_xattr_filename(xt, ni, mrec)`, mirroring
  `stage_setattr_filename`: one UpdateFileNameRoot per $FILE_NAME
  in the file's record (hard links update every parent). The
  xattr op changes no sizes, so the old sizes are the current
  ones (0/0 for a directory, compressed.size for sparse/
  compressed, allocated_size/data_size otherwise, under
  `size_lock`); the old flags come from the begin snapshot's
  last four bytes; the times come from the $SI snapshots — old
  at begin (`xt->si_old`), new now (`si_build`) — the same
  in-memory rule as the $SI record itself, never from the
  entry, which lags behind the log (round 73, sweep C12).
- `ntfs_journal_xattr_finish` calls it after `stage_xattr_ads`,
  before the empty-transaction check — the parent's $FILE_NAME
  last, the setattr class's order.

`stage_filename_dup` self-gates: when old and new dups agree
(no times moved — the clock did not tick) it stages nothing, so
an xattr op whose ctime did not change adds no record. The
$FILE_NAME record inherits the G34 $INDEX_ALLOCATION fallback
inside `stage_filename_dup`, so entries in IA blocks are staged
too; an entry the helper cannot describe aborts the transaction
unjournaled, as in the other classes.

No change to the $SI snapshot itself (round 72, C11: in-memory
via `si_build`), to the ADS staging, or to the setattr/truncate
classes. `fskit/` untouched.

## Shape after the fix

Probe re-run on the fixed tree. The xattr transaction is now
[53..60]: Open [53], $SI36 [54], ADS Create [55],
**$FILE_NAME [56] redo_mtime=T1 undo_mtime=T1
redo_ctime=now undo_ctime=T1-time**, Commit [57], Forget [58],
then the probe's sync DDCs [59..60]. Total 61 records (was 60).
The $FILE_NAME record's redo/undo times agree exactly with its
$SI record on both sides.

## Test

New `test_xattr_filename_times_journaled`
(`core/tests/test_journal.c`, round-73/102 style):

- Live phase pins $SI == own $FILE_NAME == parent entry on disk
  after a synced setxattr (agreement, ctime moved off the
  create-time ctime, mtime/atime T1, crtime untouched), user.b
  reads back, size 256 KiB, ntfsck clean.
- Journal phase pins the 59-record walk (setup 41 + baseline 5
  + baseline-sync 2 + T1 setattr 5 + xattr 6): the xattr's $SI
  [54] (redo ctime now, undo T1-time ctime, mtime/atime T1)
  and $FILE_NAME [56] (same times as its $SI), the ADS Create
  [55] carrying "user.b", Commit [57], Forget [58].
  Without the fix the walk holds 58 records and there is no
  [56] $FILE_NAME record.
- Replay pins $SI and the parent entry carrying the xattr's
  new ctime in agreement, the file's own $FILE_NAME still
  reading the baseline's T0 (round-73 boundary), user.b reads
  back, ntfsck clean, second replay a no-op.

## Honest limitations

- No dedicated crash test exercises an xattr + crash with a
  loser xattr transaction (the undo path the gap left
  undescribed). The walk pins the undo payloads; the replay
  pins the committed path.
- The removexattr path uses the same finish, so it gains the
  $FILE_NAME staging too; no separate removexattr test pins
  its walk shape.
