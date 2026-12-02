# F25: transient-error errseq gap — a recovered torn write leaves the volume clean (round 65)

**Scope:** bug-sweep item F25 (round 53 follow-up, `docs/DIRTY-VOLUME-DESIGN.md`
§9 "Transient write errors lost if recovered (errseq no-op)"). One coherent
change: implement the kernel errseq in this port end to end — record every
writeback/log error into `sb->s_wb_err`, and report it at sync.

## 1. The gap, measured

Round 53's probe (`test_write_fail_midtransfer`, `core/tests/test_faults.c`)
writes 256 KiB, then faults a 4 KiB write mid-sync. The probe run for this
round pins the torn write down exactly (logs in
`~/workspace/ttntfs-work/tmp/faults-probe*.log` and `faults-fix*.log`,
probes since reverted):

- The torn transfer is a **4 KiB write at device offset 4214784, count 4096,
  err = -EIO, partial = 1** (first 2 KiB lands). It happens **during
  `ntfs_volume_sync`** — between the MARK after `ntfs_write` and the MARK
  after sync — not during the write. The 256 KiB data direct write (pwrite
  #53, off 1478656, count 262144) lands intact before it.
- It is a **$LogFile page write**, proven by elimination plus a direct hit:
  `PROBE log_bdev_pwrite err=-5 off=4214784 len=4096`
  (`faults-probe5.log:5102`), and **no** error from `ntfs_vfs_dev_write`
  (the data path), **no** non-zero `bio_end_io` status (the $MFT bio path),
  **no** `bdev_write_folio` error (the bdev-mapping path).
- The sync still returns 0. `NVolErrors` is never set, `VOLUME_IS_DIRTY` is
  never set, the volume is "clean" despite a failed log write.

The chain, corrected by a second probe round (the first version of this
doc blamed the checkpoint — that was wrong): during the sync, dirty pages
are flushed, and each flushed page's clusters are retired through
`ntfs_journal_notify_flushed()` (`core/vfs/journal.c:199`), which appends
a `DeleteDirtyClusters` record for them. That append is the torn write:
`PROBE lw_append FAIL type=1 tid=24 err=-5` (`faults-fix6.log:199`) —
type CLIENT, tid `0x18`, the bookkeeping tid the table dumps and the
delete-dirty-clusters record use — and `PROBE lw_write_page vbo=20480
err=-5` (`faults-fix6.log:198`), the record page at device offset
4214784. The checkpoint is innocent: 144 checkpoint enter/exit pairs in
the same run all return `err=0`, and the failing append is neither a
commit record (`txn_append_retry` silent) nor a table dump
(`lw_dump_table` silent) nor the public append (silent). The return is
dropped in the notify itself (`journal.c:226` and `:235`, bare calls),
whose comment says "The emitter's errors are dropped: retirement is
best-effort, correctness never depends on it (an unretired entry only
costs log space)." That is true of *retirement* and false of the *write*:
the append's failure sets `w->failed` in the writer (`lw_append`,
`core/logfile/logfile_write.c`), so the journal can no longer close
cleanly — `put_super` reports "Failed to close the journal cleanly.
Leaving volume marked dirty." and "Volume has errors." — yet the sync
already returned 0 and the on-disk flag is clear.

What "recovered" means here: the torn page is a log data page carrying a
bookkeeping record. The **old restart area still governs** — the record
is lost, not the log's integrity — and on the next mount replay's B7
torn-page truncation (round 61) drops the torn page and the mount
succeeds. The volume is consistent. But the failure leaves **no trace**:
sync returned 0, no error recorded, no dirty flag, so the next mount is
RW as if nothing happened. Round 53's invariant — *sync's return matches
on-disk state; an outstanding error must still report sync < 0 and leave
the volume dirty* — is violated.

## 2. The family (one mechanism, seven sites)

The notify discard is the proven swallow. The rest of the family is why
the error could never have been reported even if it had not been discarded:

1. **`ntfs_journal_notify_flushed` drops the retirement-append error**
   (`journal.c:226` and `:235`, proven above):
   `ntfs_log_writer_delete_dirty_clusters` returns the `lw_append`
   error and both call sites ignore it (bare calls). The comment claims
   retirement is best-effort; true of retirement, false of the write —
   the append's failure tears a log page and sets `w->failed`, after
   which the journal cannot close cleanly.
2. **`ntfs_journal_maybe_flush_log` discards the checkpoint error**
   (`journal.c:296`, code-evident, not the probe's torn write — the
   checkpoint succeeds in the probe run): `(void)
   ntfs_log_writer_checkpoint(...)`. A torn page during a checkpoint
   would vanish the same way, so it is fixed in the same change.
3. **`ntfs_bio_end_io` drops the bio status** (`core/ntfs/mft.c:444-449`):
   it never reads `bio->bi_status`. `ntfs_write_mft_block()`
   (`mft.c:3178`) submits `$MFT` bios async (`submit_bio`, `mft.c:691-693`)
   and its `err` covers only mirror-sync + setup errors — never the main
   bio's status. A failed `$MFT` bio never reaches `writeback_one`'s error
   path through the completion callback. (Not the probe's torn write, but
   the same defect at a second site.) Note: at sync time the same error
   also reaches the sync through the writeback return
   (`ntfs_write_mft_block` waits, `write_inode_now` passes sync=1), so
   the bio_end_io recording is defence-in-depth for the async
   record-write path (sync=0, `mft.c:3057/3108`), where the bio error is
   otherwise invisible — see T2.
4. **`errseq_check` is a no-op** (`platform/include/linux/fs.h:276-278`):
   it returns 0 unconditionally. Its only caller,
   `ntfs_handle_error`'s `ON_ERRORS_CONTINUE` branch
   (`core/ntfs/super.c:359`, the default `on_errors`), can never fire its
   `-ENODEV` shutdown.
5. **Nothing records into `sb->s_wb_err`**: zero callers of `errseq_set` in
   `core/` or `platform/`. Even a correct check could never fire.
6. **`errseq_set` is sticky-first and wrongly encoded** (`fs.h:278`):
   `if (err && !*eseq) *eseq = (errseq_t)-err` — it stores `-err` as the
   whole u32 (low 12 bits `0xFFB` for `-EIO`, not 5) and never overwrites,
   so a later `-ENODEV` after an earlier `-EIO` would be lost. The kernel
   (`lib/errseq.c`, verified) stores the error in the low bits, clears
   `SEEN`, and bumps the counter iff the last value was sampled.
   `errseq_sample` in the port also fails to set `SEEN` (the kernel does).
7. **Sync never consults `sb->s_wb_err`**: neither `ntfs_sync_fs`
   (`core/ntfs/super.c:2052`) nor `ntfs_volume_sync`
   (`core/vfs/super_glue.c:938`) checks it. And the `NVolErrors` →
   set-dirty block in `ntfs_sync_fs` runs **before** the writeback, so an
   error recorded *during* this sync's writeback is not persisted until
   the *next* sync.

## 3. Fix shape

**D1 — Implement the kernel errseq in the port** (`platform/include/linux/fs.h`,
per `lib/errseq.c`, verified against the kernel source). `MAX_ERRNO` is
already 4095 (`platform/include/linux/err.h:9`), so `ERRSEQ_SHIFT =
ilog2(MAX_ERRNO + 1) = 12`, `SEEN` is bit 12, the counter is bits 13..31:
`errseq_set` overwrites the error bits, clears `SEEN`, and adds
`ERRSEQ_CTR_INC` iff the old value had `SEEN`; `errseq_sample` returns the
value and sets `SEEN` on a non-zero value; `errseq_check` returns
`-(cur & MAX_ERRNO)` iff `cur != since`, else 0; add
`errseq_check_and_advance`. The kernel uses atomics; the port uses plain
loads/stores — the port's errseq users are all under the same locks /
single-threaded paths, and the divergence is noted here. If the driver ever
goes multithreaded, revisit.

**D2 — Record at every swallow point (no control-flow change anywhere).**
(a) `mapping_set_error` also records into `sb->s_wb_err` when the
mapping has a host inode (`m->host->i_sb`), as the kernel's 2020 commit
"vfs: track per-sb writeback errors and report them to syncfs" does.
The bdev mapping has `host == NULL`
(`platform/src/bdev_mapping.c`: "The mapping has no host inode"), so it
records only into `m->wb_err` — the NULL check is load-bearing.
PORT shape note: in the kernel this lives in `<linux/pagemap.h>`; here
it moves to `<linux/fs.h>` (after `struct super_block`) because
pagemap.h is included by fs.h before `struct inode` is complete, so
`m->host->i_sb` is an incomplete-type access there. The errseq helpers
themselves move from fs.h's inline stubs into a real
`<linux/errseq.h>` (the old file was a shim including fs.h), which both
fs.h and volume.h include.
(b) `writeback_one` (`platform/pagecache/pagecache.c:629-630`) funnels
through `mapping_set_error` instead of setting `m->wb_err` directly, so
every synchronous writeback failure records into the sb.
(c) `ntfs_bio_end_io` records a failed bio:
`mapping_set_error(folio->mapping, blk_status_to_errno(bio->bi_status))`
— the folio is `bi_private` (`mft.c:691`), guard `mapping != NULL`. The
port collapses all bio errors to `-EIO` (`errno_to_blk_status`,
`platform/include/linux/bio.h:56-57`; `BLK_STS_IOERR` is 10), so the
recorded error is `-EIO` regardless of the underlying errno — accepted and
documented, not fixed here.
(d) `ntfs_journal_notify_flushed` records a failed retirement append
(both call sites, `journal.c:226` and `:235`):
`errseq_set(&vol->sb->s_wb_err, -EIO); NVolSetErrors(vol);`. The
recorded error is `-EIO`: the delete call returns the append's error
unchanged, and the log-write failure behind it is `-EIO` (the torn
page). Retirement stays best-effort — the entries stay unretired,
which only costs log space — but the *write* error is now a volume
error: it reaches `sb->s_wb_err`, the sync reports it, and the volume
is left dirty. Recording here is lock-free (a plain store + a bit
set), so it is safe under the folio lock the notify runs under; the
flag persist happens later, in the sync (D5), not here.
(e) `ntfs_journal_maybe_flush_log` records a checkpoint failure:
`errseq_set(&vol->sb->s_wb_err, err); NVolSetErrors(vol);`. The checkpoint
stays best-effort for the transaction: a failed checkpoint still lets the
commit proceed / fail `-ENOSPC` as before (the pre-existing behaviour in
the `maybe_flush_log` comment). The inner `(void)sync_filesystem` at
`journal.c:295` stays discarded — its errors now land in `s_wb_err` via
(D2a/b) and are reported by the outer sync's check (D3). The
`(void)ntfs_log_txn_abort` discards elsewhere in `journal.c` are abort
paths where the error is already handled; untouched.

**D3 — Report at sync, on a new cursor.** `ntfs_sync_fs` does
`errseq_check_and_advance(&sb->s_wb_err, &vol->sync_wb_err)` **after**
`sync_inodes_sb` + `sync_blockdev` + `blkdev_issue_flush`, folds a reported
error into `err` (first-error-wins) and sets `NVolErrors`. The cursor is a
**new** `vol->sync_wb_err` field — **not** `vol->wb_err` (`volume.h:154`),
which is `ntfs_handle_error`'s cursor, advanced only on `-ENODEV`
shutdown; reusing it would blind `handle_error`. Both cursors start at 0
(the volume is initialised by a compound literal in
`ntfs_init_fs_context()`, so unlisted fields are zero). No change to
`ntfs_handle_error` itself — with a real `errseq_check` it now works as
upstream intended (shutdown on `-ENODEV`); that is upstream behaviour,
not a new decision.

**D4 — Nested-sync guard.** New `vol->sync_depth` (int, init 0):
`ntfs_sync_fs` increments on entry (after the `NVolShutdown` / `!wait`
early returns) and decrements before the final return. The
check-and-advance runs only when the depth was 0 on entry (outermost
sync). Nested invocations — `maybe_flush_log`'s inner `sync_filesystem`
during a transaction begin inside the outer sync — skip the advance, so an
error recorded during the inner sync is not consumed by the inner sync
while the outer sync's return is the one the caller sees. Nested syncs
still run the flag block (D5).

**D5 — Move the flag block after the writeback.** The `NVolErrors` →
`ntfs_set_volume_flags(VOLUME_IS_DIRTY)` / else-clear block in
`ntfs_sync_fs` moves to **after** the writeback + check-and-advance, so an
error recorded during this sync is persisted (round 64's eager synchronous
write, both copies) in the same sync. The else-clear stays after writeback
too; its semantics are unchanged (clear only when no errors recorded).
**D1 (replay does not clear `VOLUME_IS_DIRTY`) and the eager-set /
lazy-clear split from round 64 are unchanged** — this only moves *when* in
the sync the decision is taken. `ntfs_set_volume_flags` early-returns when
the flag is already set, so the moved block is idempotent and cheap on a
clean volume.

**D5a — Force the clear to disk on the outermost sync.** Moving the block
after the writeback broke the clear half of the sync contract, found by
the pre-push gate (test_journal `test_mkdir_journaled` /
`test_setattr_sd_alloc_journaled` / `test_mknod_journaled` and
test_mount `test_error_ro_unmount`, all failing with the volume
read-only or the flag still set on disk after a sync that returned 0).
Before the move the clear was queued in memory and the writeback that
followed flushed the $Volume record before the sync returned; after the
move the clear is queued after the flush and sits in memory when the
sync returns, so snapshots and images taken after a sync still carry
the dirty flag and the next mount comes up read-only. So when the
outermost sync clears a flag that was set, record 3 is forced to disk
synchronously (`__ntfs_write_inode(vol->vol_ino, 1)`, the mechanism
round 64 uses for the eager set). Only the outermost sync (a nested
sync's return is discarded by the outer one, which re-runs this block),
only on a read-write volume with a $Volume inode, like the set path.
A failed force leaves the flag set on disk (the clear never landed),
which is the correct state for a sync that reports an error, so the
failure sets `NVolErrors` and folds into `err`. The mount-path lazy
clear from round 64 is untouched — this force applies only to the sync
path, restoring the pre-F25 observable that a successful sync leaves
the volume clean on disk.

**D6 — What the fix does not change.** No log-format change; no new
on-disk state. The torn page itself is still handled by replay's B7
truncation — the fix is about reporting/recording, not about making the
torn page land. The checkpoint's best-effort nature (D2d) is preserved.
The crash-before-sync window is round 64's settled trade-off, unchanged:
recording is memory-only until the sync persists the flag; a crash after
the sync leaves the flag set (good state: chkdsk runs).

**D7 — The sync return contract (round 53's invariant, restated).** After
this fix, `ntfs_volume_sync` returns `< 0` iff a writeback/log error was
recorded since the last sync report, **and** the volume is left dirty
(`NVolErrors` + `VOLUME_IS_DIRTY` persisted) whenever it reports `< 0`.
The existing `test_write_fail_midtransfer` keeps its accept-either-timing
branch untouched — the new tests below are separate and assert the error
*is* reported.

## 4. Test

- **T1 (primary, crash/replay, `test_faults.c`):** torn `$LogFile` page
  during the sync-time flush notification (a `DeleteDirtyClusters`
  append retiring flushed clusters) — the same fault setup as
  `test_write_fail_midtransfer` (arm skip=3 on the log range during sync)
  → assert `ntfs_volume_sync` returns `< 0`, `NVolErrors` set,
  `VOLUME_IS_DIRTY` set in **both** on-disk copies (record 3 + mirror),
  then remount: replay succeeds (torn page truncated per B7), volume stays
  RO/DIRTY per D1, `ntfsck` clean. **Negative control:** revert the fix →
  sync returns 0, flag clear (the probed behaviour).
- **T2 ($MFT writeback, `test_faults.c`):** fault an `$MFT` write during
  sync (arm on the `$MFT` range, first 64 KiB from `read_geom`) →
  assert sync returns `< 0` and the volume is dirty. This is a
  REGRESSION GUARD for the F25 sync restructure, not a test of the
  fix: the $MFT folio-writeback error already reaches the sync through
  the pre-existing mapping path (`write_inode_now` → `sync_inodes_sb`
  → `sync_filesystem`, returning the writeback error via
  `report_wb_err`), so it passes with the fix reverted too
  (whole-fix negative control: sync `-5` either way). The
  `bio_end_io` recording (D2c) is defence-in-depth for the async
  record-write path (sync=0, e.g. `mft.c:3057/3108`), where the bio
  error is otherwise invisible; it cannot be isolated by a sync-level
  test, because sync-time $MFT writes all wait (`write_inode_now`
  passes sync=1, `ntfs_write_mft_block` waits) and their errors reach
  the sync through the writeback return as well. The design's first
  version claimed the negative control was "revert bio_end_io →
  sync 0"; the control runs proved that wrong (reverting bio_end_io
  alone, and bio_end_io + the writeback_one funnel together, both
  still report sync `-5`), and the claim is corrected here.
- **T3 (unit, errseq primitives):** `errseq_set` overwrite (a second error
  replaces the first), counter bump iff sampled (`SEEN`), `errseq_check`
  returns `-errno` after a set and 0 when unchanged. Uses only
  `errseq_set` / `errseq_check` / `errseq_sample` so the test also
  builds against the old stubs for the negative control;
  `errseq_check_and_advance` (a thin composition of the three) is
  exercised by the sync path in T1. Home: the faults suite (the helpers
  are static inlines in `platform/include/linux/errseq.h`). **Negative
  control:** revert the helpers to the old stubs → the five
  assertions expecting `-EIO` / `-ENODEV` fail (`errseq_check`
  returns 0).
- **T4 (regression):** full pre-push 8/8; `test_journal` / `test_crash` /
  `test_logfile` counts recorded in the commit message.

## 5. Not in scope

- F26 (stale record-offset replay gap), F27 (crash during `$ATTRIBUTE_LIST`
  growth), F28 (`$MFT:$DATA` segment created mid-replay), F29
  (mapping-pairs empty-chunk), any C/D/E/G item.
- The cwrite-sweep load intermittency (rounds 63/64 follow-up).
- Warnings cleanup (user declined 30 Nov).
- Making the bio layer preserve the original errno (the `-EIO` collapse
  in `errno_to_blk_status` is pre-existing; D2c documents it).
- The `(void)ntfs_log_txn_abort` discards (abort paths).

## 6. Follow-ups

- An error recorded by background writeback with no sync for a long time
  leaves the volume clean until the next sync — the flag persist is
  sync-driven (round 64's settled window, unchanged).
- If a future path records errors outside a sync and needs them reported
  sooner, that is a new item, not this one.
