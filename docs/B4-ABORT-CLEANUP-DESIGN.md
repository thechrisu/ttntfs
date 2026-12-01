# B4: aborted transactions leak dirty-page entries — design

Round 58, sweep item B4. This doc records the measurements that decide
the fix, the fix itself, and what is deliberately NOT built.

## 0. Summary

Three probes were written first and run against unfixed code
(head `f484f959`, round 57):

| # | probe | result on unfixed code |
|---|-------|------------------------|
| 1 | writer: begin → `stage_create` → abort → checkpoint → inspect dump + replay (`test_writer_abort_drops_dirty_pages`) | **FAILS — leak confirmed**: dump holds 3 entries, all `oldest_lsn == 0`; replay `dirty_pages == 3` |
| 2 | driver: big dir ($INDEX_ALLOCATION) → delete all → rmdir, no sync in between → two trailing creates + syncs → walk must hold no `DeleteIndexEntryAllocation` (`test_reaper_drops_dead_index_allocation`) | **passes** — no dead entry lingers; the ordinary flush path retires it |
| 3 | driver: compressed overwrite → sync → two trailing creates + syncs → `oldest_lsn` must advance past the overwrite era (`test_compressed_write_retires_dirty_pages`) | **passes** — the $MFT/$Bitmap flush notifies retire the cwrite entries |

Decision: fix the abort leak at abort time, with per-transaction
staged-key tracking in the writer. Do NOT build the checkpoint-time
reaper, the compressed-data flush hook, or a dead-attribute driver
notification — all three are unneeded on the measured evidence (§5).

## 1. The leak (measured)

`ntfs_log_txn_abort` (`core/logfile/logfile_write.c`) frees only the
transaction-table entry. A create that stages then aborts leaves three
dirty-page entries in the writer's table — the new record's `$MFT:$DATA`
page, the parent's, the `$Bitmap` page — all with `oldest_lsn == 0`
(nothing was ever appended for them). They are dumped at every
checkpoint until a flush notifies them away, which nothing ever does
for an aborted transaction. Probe 1 prints:

```
abort dump: 3 entries, 3 unstamped
FAIL ... stale == 0u (0x3 != 0x0)
FAIL ... total == 0u (0x3 != 0x0)
FAIL ... res.dirty_pages == 0 (0x3 != 0x0)
```

The replay half passes with and without the fix (0 redone, 0 active —
the aborted transaction appended no records), so the dump inspection
is the discriminating half; the replay half is the guard that the fix
leaves no phantom transaction behind. Test counts: the writer suite
goes from 13576/0 to 13592 checks with 3 failures on unfixed code.

## 2. Why the entries are safe to remove at abort

Records are staged in memory (`t->stage`) and appended ONLY at commit
(`ntfs_log_txn_commit` walks `t->stage` and calls `txn_append_one`
per record). The comment on `ntfs_log_txn_abort` is therefore true:
"Nothing was ever appended: staging was in memory only." An aborted
transaction's staged entries have `oldest_lsn == 0` and cover no
record — removing one loses no redo and no undo. All eight driver
abort sites (`core/vfs/journal.c`: create 646, unlink 1618, truncate
2597, setattr 3347, xattr 4339, EA 4874, cwrite 5282, plus the begin
path 631) call `ntfs_log_txn_abort`, so a writer-level fix covers
every driver abort path.

## 3. The shared-key hazard (the one thing that can go wrong)

Two transactions can stage the same `(target_attr, vcn)` key while
both are live. The record-append path (`txn_append_one`) stamps the
matching entry's `oldest_lsn` only if the entry exists — it does NOT
create the entry when missing. So removing an entry a live transaction
staged, which that transaction later appends a record for, loses a
committed redo: the record lands with no dirty-page entry, and
replay's redo gating skips it.

Two consequences:

* Removal at abort must drop an entry only if its `oldest_lsn == 0`
  AND no other live transaction staged the same key. The
  `oldest_lsn == 0` half protects keys another transaction already
  appended for; the live-claim half protects keys another live
  transaction has staged but not yet appended for.
* The append path must NOT be "fixed" to create the entry when
  missing: it does not know the page LCNs (those are supplied at
  stage time, in `txn_dirty_page`'s `page_lcns` argument), and an
  entry with zero LCNs would misdirect replay rather than merely
  omitting the record. The entry is created at stage time or not at
  all.

## 4. The fix

A writer-side staged-keys side table, memory-only, never dumped to
the log:

* `ntfs_log_writer_t` gains a small dynamic array of
  `{tid, target_attr, vcn}` — one entry per distinct key a live
  transaction staged. `txn_dirty_page` records the key (page-aligned
  `vcn`, the dirty-page table's key — not the raw `target_vcn`) when
  it creates or finds the entry, deduped per `(tid, attr, vcn)`.
  The writer lock is recursive, so the table is updated under
  `w->lock` wherever the lock is held, and staging relies on the
  caller's serialisation (`log_txn_lock`) exactly as the dirty-page
  table itself does.
* Helper `txn_drop_unclaimed_staged(w, tid)`: for each key in `tid`'s
  staged list, if the dirty-page entry exists AND `oldest_lsn == 0`
  AND no other live `tid`'s staged list contains the key, free the
  slot with `lfs_table_free_idx` (the same call the flush
  notification uses after zeroing LCNs). Then drop `tid`'s staged
  keys, so the table is also the live-claims registry: a `tid` is in
  it if and only if it has staged keys and has not ended.
* Call sites: `ntfs_log_txn_abort` (the leak — primary), and the
  commit failure paths (`ntfs_log_txn_commit` returning `err`: both
  the 0-appended case, where the transaction-table entry is freed,
  and the partial-append case, where the transaction stays ACTIVE
  for replay rollback but its handle is freed so it will never
  append again — same leak class, same helper). Commit success only
  drops the `tid`'s staged keys; the dirty-page entries stay —
  they are stamped and live, retired later by flush notification.

No log record is emitted for the removal: it is memory-only, like
the staging itself. A crash before the abort leaves the staged
entries in the old checkpoint's dump, where they are harmless
(`oldest_lsn == 0` entries do not pin `first_lsn` — the checkpoint
skips them); a crash after the abort leaves no trace of the aborted
transaction at all. Either way the volume is in a good state, and
replay sees 0 active / 0 redone (probe 1's replay half).

Composition: the fix touches only the logfile writer. It does not
change any checkpoint, replay, or on-disk invariant, so it composes
with round 53's D1 (replay does NOT clear `VOLUME_IS_DIRTY`), round
53's replay runs-refresh, round 55's segment-list refresh, and round
56's resident-map fix — none of those paths is touched.

## 5. What is NOT built, and why

* **Checkpoint-time reaper — rejected.** The design doc
  (`docs/JOURNAL-DESIGN.md` §4.3) names a checkpoint-time reaper as
  the follow-up, but abort-time cleanup is complete for every
  interleaving: a key is dropped exactly when the last live
  transaction that staged it ends without appending, and the
  shared-key guard (§3) keeps live transactions' future appends
  covered. The reaper would need the same side table plus a new
  checkpoint invariant (checkpoints drop unstamped entries
  unclaimed by live transactions) for no additional proven
  coverage. It stays available as defence-in-depth if an
  unstamped-entry source outside abort/commit-failure is ever
  found.
* **Compressed-data flush hook — not needed.** Probe 3 passes on
  unfixed code: the compressed write's dirty-page entries target
  `$MFT:$DATA` / `$Bitmap:$DATA` (see `ntfs_journal_cwrite_finish`,
  which stages against the `$MFT:$DATA` open-attribute id), and the
  existing `$MFT` / `$Bitmap` flush notifies retire them. The four
  entries the first probe run printed (`attr 0x18 vcn 0`, `0x90
  vcn 0`, `0x18 vcn 8`, `0x40 vcn 0`) were the trailing create's
  own entries, seen through checkpoint lag — the dump is from the
  trailing create's commit checkpoint, which predates the sync that
  retired them — not the overwrite's. No hook is built; probe 3
  stays as the regression guard.
* **Dead-attribute driver notification — not built, unproven.**
  Probe 2 was designed to strand an `$INDEX_ALLOCATION` entry by
  deleting a big directory with no sync between the deletes and the
  `rmdir`, so the allocation blocks are freed while their folios
  are still dirty. It passes on unfixed code: no
  `DeleteIndexEntryAllocation` record survives in the walk, and the
  dump after the delete holds only the trailing creates' entries.
  The ordinary flush path retires the entries — the directory inode
  stays cached and the later sync writes its dirty allocation
  blocks back. The leak as described in §4.3 needs the inode
  evicted dirty before any sync, for which there is no
  deterministic reproducer in the harness (it would need cache
  pressure between `rmdir` and `sync`). If a reproducer appears,
  the fix is a driver notification (`ntfs_log_writer_drop_dirty_*`
  by full `FILE_REF`, called after the unlink/rmdir transaction
  commits and before the record can be reused) — not built now.

## 6. Tests

* `test_writer_abort_drops_dirty_pages`
  (`core/logfile/tests/test_logfile.c`): begin → `stage_create` →
  abort → checkpoint → the checkpoint's dirty-page dump must hold
  no entry at all from the aborted transaction (0 total, 0
  unstamped), and a replay from it must see 0 redone, 0 active,
  0 dirty pages. Fails 3 checks on unfixed code, passes with the
  fix. The negative control is the commit message's evidence.
* `test_reaper_drops_dead_index_allocation`
  (`core/tests/test_journal.c`): passes on unfixed code; kept as
  the regression guard that a deleted directory's
  `$INDEX_ALLOCATION` entries do not pin the log, with a
  non-vacuity guard (the walk must contain an
  `AddIndexEntryAllocation` record, proving the directory really
  grew one).
* `test_compressed_write_retires_dirty_pages`
  (`core/tests/test_journal.c`): passes on unfixed code; kept as
  the regression guard that a compressed write's entries retire via
  the existing notifies, in the flush test's exact shape
  (overwrite-era first record, then two trailing creates + syncs,
  `oldest_lsn` must advance past it).

## 7. Follow-ups

* If an unstamped-entry source outside abort/commit-failure is
  ever observed, add the checkpoint-time reaper on top of the same
  side table (§5) — it is a small addition once the table exists.
* A deterministic dead-attribute reproducer (inode evicted dirty
  before any sync) would reopen the driver notification in §5;
  until one exists, the entry's only cost is a dump slot.
* The `first_lsn` floor is the checkpoint's first dump record, not
  the minimum `oldest_lsn` (`lw_checkpoint_inner` sets
  `w->first_lsn = first_dump` first, then lowers it) — a dump whose
  entries all have later `oldest_lsn` values still pins `oldest`
  at the first dump's LSN. Not a bug; recorded here because it
  surprises dump readers (probe 3's `oldest_after` 529364 vs the
  dumped entries' 529421+).
