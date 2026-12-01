# B8 — volatile-cache barrier for flush-before-commit (round 62, sweep B8)

## The caveat, restated

Two transaction classes make their data durable by flush-before-commit:
the data bytes are written outside the log, and the commit record is
appended afterwards. The crash contract is *commit ⇒ data durable*:
replay must land all-old or all-new, never a state whose metadata
points at data that never reached the disk.

The contract as built relies on **pwrite-level ordering**: the data
writeback returns, then the commit append is issued, and on the
harness's file-backed bdev issue order *is* persistence order. On a
real disk with a volatile write cache that assumption is false: the
device may destage the commit record's sectors before the data's
sectors. Power loss in that window replays a committed transaction
onto stale data — a torn state the in-order crash sweeps cannot see.

The fix the caveat itself prescribes (ACL-DESIGN.md §3.3,
JOURNAL-DESIGN.md §2.2 row 3, GAPS.md §1.2/§2.2): an
`ntfs_bdev_flush` barrier between the data writeback and the commit
append. `ntfs_bdev_flush()` is `blkdev_issue_flush()` — an
F_FULLFSYNC here, fsync on the file bdev — and it is the barrier
primitive the codebase already uses for sync/fsync/unmount
(`core/ntfs/super.c`, `core/vfs/file.c`).

## Sites

The rule for whether a transaction class needs a barrier: its commit's
replayed state depends on bytes that are (a) written outside the log
before commit and (b) NOT carried in any log record. Enumerated
against every `ntfs_log_txn_commit` caller and every
`filemap_write_and_wait_range` site:

| Site | Needs barrier | Why |
|---|---|---|
| $SDS entry bytes, setattr sd_alloc (`ntfs_sd_alloc_new`, `flush_data=true`, `core/ntfs/security.c`) | **Yes — site 1** | No log record carries non-resident data (`LOP_UpdateNonresidentValue` has no writer API). The log carries the $SI id and the $SII/$SDH entries; the entry bytes themselves are only made durable by the writeback. A reordered commit replays index entries pointing at a stale/zero $SDS entry — a wrong security descriptor applied to files. |
| Compressed $DATA clusters, cwrite (`ntfs_compress_write` in `core/vfs/api.c`, commit in `ntfs_journal_cwrite_finish`/`ntfs_journal_cwrite_commit`, `core/vfs/journal.c`) | **Yes — site 2** | Same class: the clusters are written by direct pwrite during the transaction; the commit stages only sizes / compressed_size / pairs / $FILE_NAME dups. A reordered commit replays metadata describing clusters that still hold old bytes — decompression reads stale data, or a layout the stale bytes do not match. |
| $EA class (`ntfs_journal_ea_*`) | No | The begin refuses non-resident $EA (`out_nonresident`: proceeds unjournaled by design). Journaled EA is resident only, and resident values ARE carried in the log records. |
| Ordinary (non-compressed) file data writes | No | The commit claims nothing about the data: data stays dirty in the pagecache and follows via writeback; a crash loses un-synced data under the POSIX contract. A barrier per write would also be a performance disaster for no correctness gain. |
| Create / unlink / rename / truncate / setattr / xattr metadata commits | No | Every byte the replayed state depends on is carried in the log records (resident values, mapping pairs, sizes, index entries, bitmap ranges). The post-commit metadata flush is fail-safe in the log direction: if it persists before the commit record, replay undoes to all-old. |
| Log direction (commit record durable before metadata) | No | Same fail-safe argument: a lost commit replays to all-old, never torn. |
| `ntfs_extend_initialized_size(..., bsync)` (`core/vfs/inode.c`) | No | No callers in the tree — the `bsync` path is dead. |
| `dir.c`, `logfile.c`, `file.c`, `aops.c` write-and-wait sites | No | Sync/writeback paths, not commit-ordering sites. |
| GAPS.md §1.3 "3 flush writes + barrier" | No | That barrier is the replay-atomicity test's own cut design (`test_replay_cut_points`), not a production site. |

## The fix

Two barriers, one per site, placed so the flush returns before any
record of the transaction is appended:

1. **$SDS** — inside `ntfs_sd_alloc_new`, in the existing
   `if (flush_data)` block, immediately after
   `filemap_write_and_wait_range` succeeds and before the `$SII`/`$SDH`
   index inserts: `err = blkdev_issue_flush(vol->sb->s_bdev);`. The
   block already runs only on the journaled path (`flush_data=true`
   only there; the unjournaled path passes `false`). Failure handling
   is the existing one: `goto out_iput` — the allocation fails open,
   the entry is orphaned and deduped on retry, the chmod proceeds
   unjournaled (commit-C outcome). Never a half-guaranteed commit.
2. **cwrite** — inside `ntfs_journal_cwrite_finish`, immediately
   before `return ntfs_journal_cwrite_commit(t, ni);`: flush
   `t->vol->sb->s_bdev`, and on failure `goto out_abort` (the same
   path staging failures take: `ntfs_journal_cwrite_abort(t)`,
   return 0). The write's bytes are already on the device live; the
   abort leaves the metadata unjournaled, so a crash replays to
   all-old and the new clusters are orphaned — the same outcome as a
   failed compressed write, which already aborts this way. No volume
   marking: a barrier failure must not take the volume read-only the
   way a commit failure does in `api.c`.

Cost: one synchronous device flush per journaled chmod that allocates
a new SD, and one per journaled compressed write. The $SDS path
already paid one synchronous writeback per chmod; the cwrite path
already paid synchronous direct writes. No log-format change, no new
fields, no change to the commit path itself.

Non-goals: a `LOP_UpdateNonresidentValue` writer API (explicitly out
of scope per ACL-DESIGN.md §3.3); FUA writes (the bdev layer has no
FUA primitive — the barrier is the portable one); any change to the
log writer's restart-area discipline (§3.7: updated last, after the
record pages are durable — fail-safe direction, unchanged).

## The test: a volatile-cache simulator

The in-order cut harness cannot produce the torn state: it applies
pwrites in issue order, so any cut after the commit append already
contains the data writeback. The proof needs a bdev that reorders —
a **hold wrapper** in `core/tests/test_crash.c`, next to `crash_ops`:

- `hold_pwrite`: writes overlapping the configured hold ranges are
  staged in a pending list (returned as success — the OS accepted
  them) and NOT applied; all other writes apply immediately.
- `hold_pread`: overlays pending writes onto the read buffer, so
  reads see written bytes — the faithful volatile-cache semantic
  (writes are visible to readers, just not yet persistent).
- `hold_flush`: applies all pending writes in order, then calls the
  real flush. This is the barrier's observable effect: after a flush
  returns, every write issued before it is persistent.
- `hold_close`: discards pending writes — the crash. The test closes
  the device without sync/unmount after the op, so nothing releases
  the hold except the barrier under test. Before the close the test
  cancels the volume's precalc work synchronously
  (`cancel_work_sync(&vol->precalc_work)`, exactly as
  `ntfs_put_super` does): the mount queued that work on the
  background workqueue and it reads the $Bitmap through the device,
  so closing under it would let the worker dereference the freed
  device. There is no background writeback thread in this port, so
  nothing else touches the device after the cancel; the leaked
  volume itself is inert.

Hold ranges are computed from the image with the existing geometry
helpers (`read_record` + `attr_runs` on the file's record): the $SDS
attribute's runs for the chmod test ($Secure, record 9, `AT_DATA` —
the only `$DATA` in that record). The compressed-write test cannot
use the file's pre-write `$DATA` runs: the overwrite's compressed
block lands on clusters allocated *during* the write, which no
pre-computed runlist covers — so its hold is the complement of the
`$LogFile` runs (every pre-commit device write except the commit
append itself is staged). The test asserts its own precondition before
asserting the outcome: the hold must have staged at least one write
during the run — if it staged none, the test reports a failure, never
a pass.

### Test 1 — $SDS (`test_barrier_sds_flush_before_commit`)

Setup: fresh image, `d/j.txt` created through the journaled path
(the `test_setattr_sd_alloc_journaled` shape: file with `$SI` id 256
and `$LXMOD`, so the chmod takes the journaled `$Secure` half).
Hold the $SDS ranges. Run the journaled chmod 0440 → 0600. Close
without sync (crash). Reopen plain and replay. Check the agreement
the `$SDS` crash sweep already pins (`remount_sd` +
`read_sdstate`): `$SI` id, `$SDS` entry bytes, `$SII`/`$SDH`
entries must agree, mode 0600.

- Without the barrier: the commit record is on disk, the $SDS
  entry bytes are stale (zeros at the new entry's offset) — replay
  lands index entries pointing at a wrong $SDS entry. Agreement
  fails. **This is the negative control: the test must fail on the
  unfixed tree.**
- With the barrier: the chmod's flush releases the held $SDS writes
  before the commit append is issued — replay lands all-new, mode
  0600, agreement holds.

### Test 2 — compressed write (`test_barrier_cwrite_flush_before_commit`)

Setup: fresh image, `sub/j.txt` in a compressed directory, 200 KiB
written first so the file is non-resident compressed (the
`crash_run_cwrite_journaled` shape, `CWRITE_OVERWRITE`: 64 KiB at
offset 0; the compressed block lands on a newly allocated cluster
while the old block's clusters are freed, so the written cluster is
not in any pre-computed runlist).
Hold everything except the `$LogFile` runs (see above — the
overwrite's compressed block lands on clusters allocated during the
write). Run the journaled compressed overwrite. Close without sync. Reopen plain and replay. Read the
file back: it must be exactly the new bytes (all-new) — the commit
append is never held, so all-old is not an acceptable outcome here
either.

- Without the barrier: the commit is on disk, the clusters are
  stale — replay applies the new sizes/compressed_size onto old
  bytes. Content mismatch. **Negative control.**
- With the barrier: the finish's flush releases the clusters before
  the commit — replay lands all-new.

Both tests run in `test_crash.c` so they share the image, geometry,
and aftermath helpers; both are registered in the test's `main`
alongside the existing sweeps. A unit-level ordering assertion (a
flush call sits between the last data-range write and the first
commit-append write in the trace) is NOT added as a substitute: the
crash/replay outcome is the proof, and the trace would pass for a
barrier issued in the wrong place.

## Follow-ups (not this round)

- The reorder/hold wrapper is test-only harness machinery; if a later
  round needs a second volatile-cache scenario, it should reuse it
  rather than building another.
- If a future transaction class grows a data-before-commit dependency
  (e.g. the round-53 index-allocation spill, item 23, if its
  journaling writes allocation-block bytes outside the log), it must
  get the same barrier at its commit point — the enumeration table
  above is the checklist.
