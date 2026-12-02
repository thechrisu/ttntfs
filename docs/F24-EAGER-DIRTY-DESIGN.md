# F24: write VOLUME_IS_DIRTY eagerly on the clean → dirty transition (round 64)

**Scope:** bug-sweep item F24 (round 53 follow-up, `docs/DIRTY-VOLUME-DESIGN.md`
§9 "Flag persistence"). One defect: the driver sets the flag in memory only.

## 1. The gap, measured (round 53 §2.1)

`ntfs_set_volume_flags()` → `ntfs_write_volume_flags()` sets the
`$VOLUME_INFORMATION` flags in the mapped record 3 and calls
`mark_mft_record_dirty()`. `__mark_mft_record_dirty()` only marks the VFS
inode dirty (`I_DIRTY_DATASYNC`); it does not dirty the page holding the
record, so the background writer never flushes it. The record reaches disk
only via inode writeback (sync, unmount, eviction) — and sync clears the
flag first when there are no errors (`ntfs_sync_fs()`). Round 53's probe:
write via `ntfs_write`, sleep 3 s for writeback, snapshot without
sync/unmount — flags `0x0000` on disk, verified twice (mount `info.dirty`
and a direct record-3 byte parse).

Consequence: a crash/yank after writes leaves the flag clear on disk while
the `$LogFile` is unclean. The next mount still replays (the log's own
state triggers it), so the blast radius is limited — but the volume then
presents as clean, mounts RW after replay, and Windows never runs chkdsk
on a volume that crashed mid-write. Windows sets the flag eagerly at
mount/first-write, which is why a real Windows crash leaves it set.

## 2. Fix shape

**D1 — Choke point is `ntfs_set_volume_flags()` itself.** On a 0→1
transition of `VOLUME_IS_DIRTY`, after `ntfs_write_volume_flags()` succeeds,
force record 3 to disk synchronously with `__ntfs_write_inode(vol->vol_ino, 1)`
— the exact call `ntfs_glue_write_cleared_dirty()` and
`ntfs_glue_stop_writes()` already use to write the `$Volume` record (both
copies, `$MFT`'s and `$MFTMirr`'s; `write_mft_record(sync=1)` also syncs the
mirror for record 3). All ten set sites are covered at once, with no
per-site change. Cost: one synchronous record write per clean→dirty
transition — once per RW session's first write, since the flag stays set
until sync/unmount clears it.

**D2 — Gate on read-write.** Eager write only when `!sb_rdonly(vol->sb)`.
The `CLEAR_DIRTY` put-back (`super_glue.c:862`) re-sets the flag in memory
on a volume that stayed read-only after all — writing the record there
would write to a read-only mount. Same for `ntfs_sync_fs()` on a RO volume.

**D3 — No eager write on clear.** The clear path (sync, unmount,
`CLEAR_DIRTY`) stays writeback-driven, deliberately:
`DIRTY-VOLUME-DESIGN.md` §6.3 — a crash between the `CLEAR_DIRTY` mount
and the writeback must still leave the flag set on disk (the volume is
dirty again, correctly). An eager clear would break that. Sync/unmount
already write the clear through `sync_inodes_sb` / `put_super` commits.

**D4 — The WAL gate is clear at every set site.** `__ntfs_write_inode()`
returns without writing while a create transaction is open
(`log_txn_open > 0`). Every VFS set site runs before any transaction
begins, verified per site: `ntfs_write` sets before `do_write`;
`ntfs_setxattr`/`ntfs_removexattr` and the EA handler set before the EA
begin; `ntfs_vfs_set_dirty` (create/unlink/link/rename) runs before the
create/unlink/rename transaction begins; `ntfs_vfs_fsync` /
`ntfs_vfs_fallocate` set before their work. So the gate cannot silently
swallow the eager write on any current path. If a future caller sets the
flag inside a transaction, the write degrades to the old lazy behaviour
(record stays dirty, later writeback retries it) — the eager guarantee
holds only outside transactions, and that limitation is recorded here.

**D5 — Eager-write failure does not fail the operation.** If the
synchronous write fails, log `ntfs_warning` (same message shape as
`ntfs_sync_fs()`: "Failed to set dirty bit in volume information flags.
Run chkdsk.") and return 0 — the set itself succeeded, the marker's
durability degrades to the old lazy path, and the record stays dirty for
writeback to retry. The write path already logs the I/O error and sets
`NVolErrors` (`write_mft_record_nolock` err path), so the failure is not
silent. Failing the user's operation for a marker write would be wrong:
the operation's own data is unaffected.

**D6 — D1 (round 53) is unchanged.** Replay still does NOT clear the flag.
This round writes the flag eagerly when the volume *becomes* dirty; it
does not touch what replay does with it afterwards.

**D7 — Mount-RW does not set the flag.** No change to the mount ladder.
Mounting RW writes only the log (restart pages / retire), whose own state
triggers replay after a crash; a write-free mount leaves a clean volume,
so no flag is needed. The first write is the first moment there is state
a crash would lose, and that is when the flag is set — eagerly.

**D8 — Teardown is unchanged.** `ntfs_glue_stop_writes()` keeps its own
explicit write (belt-and-braces: the flag may already have been set in
memory and the record's write may have failed part-way, leaving it torn).
With eager set, that write is usually a no-op (record already clean).

## 3. Test

New `test_dirty_flag_written_eagerly` in `core/tests/test_mount.c`
(leg-C idiom): fresh image, mount RW, one create, NO sync, snapshot the
image file immediately (copy starts milliseconds after the create, so the
1000 ms writeback floor cannot have flushed anything). Assert
`vol_flags_on_disk()` has `VOLUME_IS_DIRTY` set in **both** copies
(`$MFT` and `$MFTMirr`), then mount the snapshot with replay and assert
RO / `NTFS_RO_DIRTY` — the ladder sees the eagerly-written flag. The
negative control is the pre-fix tree: same test, flag clear on disk
(round 53's probe shape), mount comes up RW/NONE.

Leg C (`test_dirty_volume_redo_applies`) must be updated to the new
correct stream: its 5-create snapshot is now flag-dirty on disk, so its
replay mount is RO/`NTFS_RO_DIRTY` with `dirty=1`, not RW/NONE. The redo
assertions (5/5 visible after replay) are unchanged — a read-only mount
still lists them.

## 4. Not in scope

- The transient-error errseq gap (F25) — a separate item.
- Stale record-offset replay (F26), `$ATTRIBUTE_LIST` growth crash (F27),
  mid-replay `$MFT:$DATA` segment (F28), mapping-pairs empty chunk (F29).
- Any change to when the flag is *set* (only when it is *written*), to
  `ntfs_clear_volume_flags`, or to the mount ladder's RO decision.

## 5. Crash-suite finding — the eager write splits the mirror pair (round 64, found in the gate)

The design above says the eager write is "the same synchronous record
write ... (both copies)". That is true but not atomic:
`__ntfs_write_inode(vol->vol_ino, 1)` writes the `$MFT` copy and then
the `$MFTMirr` copy as **two separate bios**
(`write_mft_record_nolock` + `ntfs_sync_mft_mirror`). The crash suite
proved it: with the eager write in place, every journaled cut-point
test fails at **cut 1 only** with `ntfsck after replay is errors:
$MFT/$MFTMirr records do not match` — 48 failures in `test_crash`
(9418 checks), one bad cut per test, all of them the first write of
the operation, which is now the eager `$MFT` record-3 write with the
mirror bio not yet issued. The pre-fix tree passes the suite, and the
negative control (fix reverted, tests kept) fails exactly the new
test's assertions plus leg C's — so the tests are sensitive and the
regression is the eager write, not load (the failures are
deterministic: same cut in every test, not the round-63 load
intermittent's varying cuts).

Why replay does not heal it: at cut 1 the log is still clean — the
eager write runs before the operation's transaction commits anything
— so `ntfs_logfile_replay_device` takes the "already clean" early
return and the engine returns before `flush_overlay`. The mirror heal
that already lives in `flush_overlay` ("Heal $MFTMirr for records
0-3", written for exactly this torn state — it names the unmount's
flag-clear as the routine case) never runs, because it is only
reachable on a dirty log with dirty pages. The unmount case has the
same shape: the flag-clear write lands after the log was retired,
so its torn mirror also never reaches the heal.

**Fix (same round, same commit): make the heal run on every
successful real replay, including a clean log.** The heal block moves
out of `flush_overlay` into `heal_mirror()` and runs at the end of
`ntfs_logfile_replay()` — after the flush, so it reads the final
on-disk records — on every successful non-dry run, including the
CLEAN/EMPTY and no-dirty-pages early-outs. On a consistent volume
the comparison finds nothing to do and nothing is written, so a
clean-log replay stays a no-op in effect. A mirror write failure is
still counted, not returned. The heal's own rules are unchanged: a
record that fails validation is left alone (the mirror stays the
better copy, chkdsk owns it), and it never runs on a dry run (it
writes) or after a failed replay.

Note the ordering choice: heal-last (after the cluster flush) is
strictly safer than the old in-flush position — it reads the final
`$MFT` bytes, so a cluster redo can no longer desync a mirror the
heal just fixed.

D1 is unchanged: the heal copies `$MFT` → mirror, it never clears
the flag, and the replay mount of a flag-dirty volume is still
RO/`NTFS_RO_DIRTY`.
