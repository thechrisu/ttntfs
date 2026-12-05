# G36: stage $SI times in the truncate class

Round 102 (5 Dec 2026). Sweep item G36, filed round 73 (C12 follow-up a).

## The gap (measured, probe_r102a)

The truncate class staged no `$SI` times, so its `$FILE_NAME`
record kept the parent entry's times. The entry lags behind the log:
it is only refreshed at parent writeback
(`ntfs_inode_sync_filename`, in `__ntfs_write_inode`, gated on
`NInoFileNameDirty`). Two measured failures, same T0/T1 shape
(T0 = 2020-01-02 utimens + sync, T1 = 2021-06-07 utimens, no sync,
then shrink 256 KiB -> 64 KiB):

- Joined (public `ntfs_truncate`, the outer setattr transaction):
  the truncate's `$FILE_NAME` record carried redo/undo mtime T0
  while the true pre-transaction times were T1. A loser's replay
  would undo the parent entry to T0 and clobber the committed T1.
  The outer finish's record (undo T1, redo T2) masked it on the
  redo path, so the live volume looked right and only the undo
  path was wrong.
- Standalone (`ntfs_truncate_vfs(..., st == NULL)`): the
  truncate's `$FILE_NAME` record was the ONLY times record in the
  transaction and it carried the stale T0, while `$SI` stayed T1
  unjournaled — `$SI` and the parent entry disagreed after replay,
  and the truncate's own mtime/ctime update (which ran after
  stage+commit) never reached the log at all.

`ntfsck` does not flag `$FILE_NAME`-vs-`$SI` time mismatch
(proven round 71), so the gap is pinned by raw on-disk bytes and
by the log walk, not by `ntfsck`.

## The fix

Three changes, all in the truncate class plus one move in its
sole caller:

1. `core/vfs/journal.c`, `struct ntfs_journal_truncate`: a new
   `u8 si_old[36]` field — the `$SI` snapshot (four times +
   file_attributes), built from in-memory state with `si_build`
   in `truncate_snapshot`, the same rule the setattr class's
   `si_old` and the round-71 `si_flags_old` follow. The mapped
   `$SI` bytes lag behind the log and must not source the undo.
   Both begin paths (`ntfs_journal_truncate_begin` and
   `ntfs_journal_truncate_begin_in`) go through
   `truncate_snapshot`, so the field is initialised at begin in
   both paths (kmalloc does not zero; the brief's rule).
2. `core/vfs/journal.c`, `ntfs_journal_truncate_stage`: the
   flags-only `$SI` record is replaced by a `stage_si_36` call
   (forward-declared; the helper lives in the setattr section).
   It stages the full 36 bytes whenever anything in them changed
   — a sparse flip still stages its flags change (now inside the
   36 bytes), and a plain resize now stages the times the
   truncate moved. `stage_filename_dup` is called with the
   snapshots (`t->si_old` as `times_old`, a fresh `si_build` as
   `times_new`), so the dup and the `$SI` agree after replay
   either way.
3. `core/vfs/inode.c`, `ntfs_truncate_vfs`: the mtime/ctime bump
   (`inode_set_mtime_to_ts(vi, inode_set_ctime_current(vi))`)
   moves from after stage+commit to right after the successful
   resize, before the stage. The stage journals the new times
   from in-memory state (`si_build`), so the bump must already
   have happened when it runs. The setters are plain field
   writes (no locks), so running them under `mrec_lock` is safe.
   The final state is unchanged: on a resize failure the bump
   never runs, as before; on a staging abort it already ran, as
   before; in the joined path `setattr_copy` still overwrites
   these with its own `current_time` afterwards, and the outer
   finish stages from the same live state.

## The Tb/Ts split (joined path)

The truncate's records and the outer finish's records carry
different redo times: the truncate's bump (Tb) happens in
`ntfs_truncate_vfs`, the finish's `current_time` (Ts) a few
microseconds later (9.3 us measured in the probe). Both are real
states the file held during the transaction; the redo chain ends
at Ts and every undo lands on T1, the true pre-transaction
times. The tests pin the undos exactly (T1) and the redos by
agreement (`$SI` == `$FILE_NAME` within each pair), never by
absolute value.

## Walk-shape change

A plain resize now stages one more record than before: the
truncate's `$SI` 36 bytes, between the sizes record and the
`$FILE_NAME` record. A sparse-flip resize stages the same count
(the 4-byte flags record becomes the 36-byte record). Five
existing tests re-pin their walks to the new shape:

- `test_truncate_shrink_journaled`: 54 -> 55.
- `test_truncate_extend_journaled`: 63 -> 64; the sparse-flip
  `$SI` pin moves from the 4-byte capture to the per-index
  36-byte flags capture.
- `test_truncate_sparse_flags_journaled`: 22 -> 23; replay
  redone 9 -> 10.
- `test_truncate_in_root_journaled`: 49 -> 50.
- `test_setattr_size_joins`: 55 -> 56.

The walker gains per-index `$SI` times (`si_*_mtime_idx` etc.,
mirroring the `$FILE_NAME` per-index times from round 73),
because the truncate's `$SI` record is no longer the last
36-byte record in a joined truncate — the outer finish stages
its own after it.

## Boundary (unchanged)

Round 73's distinction stands: the file's own `$FILE_NAME`
times are live-writeback-only after replay (like its sizes),
while the parent entry's times are journaled. The new test pins
that the own `$FILE_NAME` still reads T0 after replay while
`$SI` and the parent entry carry the truncate's new times.

## Test evidence

New test `test_truncate_filename_times_journaled` (round-73
style): live phase pins `$SI` == own `$FILE_NAME` == parent
entry on disk after a synced truncate (agreement, plus atime
T1 and crtime exact); journal phase pins the 64-record walk
(the truncate's `$SI` at [58] and `$FILE_NAME` at [59], undos
exactly T1, redos by agreement; the outer finish's at [60]/[61]);
replay puts the new times into `$SI` and the parent entry, the
size lands at 64 KiB, `ntfsck` clean, second replay a no-op.

Negative control: fix reverted, tests kept — the new test fails
exactly on the gap (walk 63, want 64; the truncate's `$FILE_NAME`
record carries T0/T0; no truncate `$SI` record).

## Honest limitations

- The standalone path (`st == NULL`) is exercised by the probe
  (`ntfs_truncate_vfs` called directly); no ctest test drives
  it through the public API, because the public path only
  reaches it via a non-resident `$EA`, which the public
  `ntfs_setxattr` never creates (xattrs go to ADS). The
  standalone fix is the same code path as the joined one
  (same stage, same snapshot); the probe is the evidence.
- No dedicated crash test exercises a truncate + crash with a
  loser truncate transaction (the undo path the joined gap
  corrupted). The walk pins the undo payloads; the replay pins
  the committed path.
