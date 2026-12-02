# F25: transient-error errseq gap — a recovered torn write leaves the volume clean (round 65)

**Scope:** bug-sweep item F25 (round 53 follow-up, `docs/DIRTY-VOLUME-DESIGN.md`
§9 "Transient write errors lost if recovered (errseq no-op)"). One coherent
change: implement the kernel errseq in this port end to end — record every
writeback/log error into `sb->s_wb_err`, and report it at sync.

## 1. The gap, measured

Round 53's probe (`test_write_fail_midtransfer`, `core/tests/test_faults.c`)
writes 256 KiB, then faults a 4 KiB write mid-sync. The probe run for this
round pins the torn write down exactly (logs in
`~/workspace/ttntfs-work/tmp/faults-probe*.log`, probes since reverted):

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

The chain: during the sync, a transaction begins
(`core/vfs/journal.c:612`) and the log is nearly full, so
`ntfs_journal_maybe_flush_log()` (`journal.c:281`) runs the inner
`sync_filesystem()` (`:295`, return discarded) and then the checkpoint
(`:296`):

```c
(void)ntfs_log_writer_checkpoint(vol->log_writer, NULL);
```

The checkpoint (`lw_checkpoint_inner`, `core/logfile/logfile_write.c:1091`)
appends table dumps + a `CLIENT_RESTART` record via `lw_append` →
`lw_write_page` (`logfile_write.c:198`) → `log->io.write` →
`ntfs_image_log_io` (vbo → device offset through the `$LogFile` runlist) →
`bdev_pwrite` (`core/logfile/logfile_repair.c:52`) → pwrite. The error
returns up that whole chain to the `(void)` cast at `journal.c:296` and
vanishes. The outer sync never sees it.

What "recovered" means here: the torn page is a checkpoint data page. The
**old restart area still governs** — the checkpoint's records are lost, not
the log's integrity — and on the next mount replay's B7 torn-page truncation
(round 61) drops the torn page and the mount succeeds. The volume is
consistent. But the failure leaves **no trace**: sync returned 0, no error
recorded, no dirty flag, so the next mount is RW as if nothing happened.
Round 53's invariant — *sync's return matches on-disk state; an outstanding
error must still report sync < 0 and leave the volume dirty* — is violated.

## 2. The family (one mechanism, six sites)

The checkpoint discard is the proven swallow. The rest of the family is why
the error could never have been reported even if it had not been discarded:

1. **`ntfs_journal_maybe_flush_log` discards the checkpoint error**
   (`journal.c:296`, proven above).
2. **`ntfs_bio_end_io` drops the bio status** (`core/ntfs/mft.c:444-449`):
   it never reads `bio->bi_status`. `ntfs_write_mft_block()`
   (`mft.c:3178`) submits `$MFT` bios async (`submit_bio`, `mft.c:691-693`)
   and its `err` covers only mirror-sync + setup errors — never the main
   bio's status. A failed `$MFT` bio never reaches `writeback_one`'s error
   path. (Not the probe's torn write, but the same defect at a second site.)
3. **`errseq_check` is a no-op** (`platform/include/linux/fs.h:276-278`):
   it returns 0 unconditionally. Its only caller,
   `ntfs_handle_error`'s `ON_ERRORS_CONTINUE` branch
   (`core/ntfs/super.c:359`, the default `on_errors`), can never fire its
   `-ENODEV` shutdown.
4. **Nothing records into `sb->s_wb_err`**: zero callers of `errseq_set` in
   `core/` or `platform/`. Even a correct check could never fire.
5. **`errseq_set` is sticky-first and wrongly encoded** (`fs.h:278`):
   `if (err && !*eseq) *eseq = (errseq_t)-err` — it stores `-err` as the
   whole u32 (low 12 bits `0xFFB` for `-EIO`, not 5) and never overwrites,
   so a later `-ENODEV` after an earlier `-EIO` would be lost. The kernel
   (`lib/errseq.c`, verified) stores the error in the low bits, clears
   `SEEN`, and bumps the counter iff the last value was sampled.
   `errseq_sample` in the port also fails to set `SEEN` (the kernel does).
6. **Sync never consults `sb->s_wb_err`**: neither `ntfs_sync_fs`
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
(a) `mapping_set_error` (`platform/include/linux/pagemap.h:122`) also
records into `sb->s_wb_err` when the mapping has a host inode
(`m->host->i_sb`), as the kernel's 2020 commit "vfs: track per-sb writeback
errors and report them to syncfs" does. The bdev mapping has `host == NULL`
(`platform/src/bdev_mapping.c`: "The mapping has no host inode"), so it
records only into `m->wb_err` — the NULL check is load-bearing.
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
(d) `ntfs_journal_maybe_flush_log` records a checkpoint failure:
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
(the volume is `calloc`'d; verify at implementation). No change to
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
  during the sync-time checkpoint — the same fault setup as
  `test_write_fail_midtransfer` (arm skip=3 on the log range during sync)
  → assert `ntfs_volume_sync` returns `< 0`, `NVolErrors` set,
  `VOLUME_IS_DIRTY` set in **both** on-disk copies (record 3 + mirror),
  then remount: replay succeeds (torn page truncated per B7), volume stays
  RO/DIRTY per D1, `ntfsck` clean. **Negative control:** revert the fix →
  sync returns 0, flag clear (the probed behaviour).
- **T2 ($MFT bio, `test_faults.c`):** fault an `$MFT` bio write during sync
  (arm on the `$MFT` range) → assert sync returns `< 0` and the volume is
  dirty. **Negative control:** revert the `bio_end_io` recording → sync 0.
- **T3 (unit, errseq primitives):** `errseq_set` overwrite (a second error
  replaces the first), counter bump iff sampled (`SEEN`), `errseq_check`
  returns `-errno` after a set and 0 when unchanged,
  `errseq_check_and_advance` advances. Home: the faults suite (the helpers
  are static inlines in `platform/include/linux/fs.h`). **Negative
  control:** the old sticky-first set fails the overwrite check.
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
