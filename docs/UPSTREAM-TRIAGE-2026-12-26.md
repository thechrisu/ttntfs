# Upstream triage: 8433a47 → 6bb4ef2 (dr-kbadawi/ttntfs, 2026-12-26)

Triage of the 29 commits upstream landed on 2026-12-26 (findings
36–65 / U25–U42, plus zh-Hans and pt-BR i18n), on top of the 0.5.0
base triaged in `docs/UPSTREAM-TRIAGE-0.5.0.md`. Round 295,
2026-12-27. The Linux pin stays at v7.3 (`docs/UPSTREAM-TRIAGE-7.3.md`);
this delta is the maintainer's own findings, not Linux drift. No
wholesale merge: the delta sits on the still-unmerged 0.5.0 base
(19 conflicted files when test-merged 2026-12-11), so items port
one by one, adapted to the fork's journal/coalescer design.

## Verdicts

- **ported (round 295)** — 3 items: `9e6dd7d` (U25), `ffdd93f`
  (finding 38/U26), `1bf936a` (finding 53/U37). The mount-blocking /
  silent-data geometry trio, with upstream's tests adapted
  (`test_stale_mirror_records`, `test_mft_ends_mid_page` in
  test_geometry; `test_first_extent_of_one_cluster`,
  `test_first_extent_alone` in test_alloc).
- **port-queued** — 20 genuine gaps, none already-covered wholesale.
  The fork's journaling work did not close these; several are
  concurrency/locking defects in code the sweep has not touched.
  Order below.
- **residual** — 1 item mostly covered by fork design with genuine
  residual gaps (`21856f2`, D15 rename lock order).
- **test-only queued** — 1 item (`a086e2a`, test_threads; port with
  the fixes it guards, esp. findings 55/56).
- **docs-only** — 2 items (`488bfc1`, `59119be`): record findings
  47–51 and 57/58/63–65, five of which (47–51) were still unfixed
  upstream at record time and some of which the fork likely shares
  (U33 reparse tag on link/rename, U31 `$ObjId`); ledger items, not
  ports. Findings 57/58/65 remain open upstream.
- **not-applicable** — 2 i18n items (`4aa6115`, `6bb4ef2`): the
  fork's `fskit/` stays byte-identical to upstream v0.4.2 by stance
  (see the 0.5.0 triage); the `logfile_analyse.c` `loc()` hunk and
  `state[64]` are dead weight without the app bundles.

## Porting order (queued, highest first)

1. **Small crash/UAF ports — done r296.** `b55150e` (f54: sync UAF, one-line
   move), `a96cc24` (f64/U42: attr-name UAF, ~15 lines),
   `aecf017` (f52: dir fsync double-lock, 4 lines), `1142084`
   (U35: extent-record thread race, 3 lines), `af70ef8` (f62/U41:
   old attr-list freed before its inode is unhashed — cross-file
   write).
2. **Durability/data — done r297.** `24d602d` (f37: `$MFTMirr`
   replay currency — pairs with U25; fork had the defect in both
   `flush_overlay` and `heal_mirror`, incl. a one-cluster buffer
   overflow at 512 B clusters; heal extended to every mirror-held
   record), `be13b7a` (f41/42: full-disk data/attribute loss),
   `b5d507f` (f59: runlist held until page on disk — cross-file
   write; fork keeps `settle_edge_pages`, harmless), `486c203`
   (f63: cached-file release at end of call; shrink on public-call
   return, no per-entry readdir shrink — the fork actor runs under
   the directory lock, finding 45), `a42bf08` (f60/U40: attr list
   written with the file on close/flush, WAL-deferral respected).
3. **Locking/concurrency (adapt, audit lock order as one stated
   order: file → parent dir → grandparent; mrec before size_lock).**
   `24ed556` (f55/56: one inode per attribute, locks initialised
   before hash insertion) + `a086e2a` test_threads, `99c405f`
   (f47: concurrent-writer ABBA hang; keep round-254 freed-extent
   allowance and round-232 re-dirty semantics), `a4144ca` (f43:
   lock file while names change), `d98bae5` (f44/U39: attribute
   under base file's lock), `36daf80` (f48: runlist lock on expand;
   shrink already covered), `7c03226` (f61: map page clusters
   before dirtying), `21856f2` residuals (deleted-target cleanup
   after unlock, `parent_ino` lock, rename-onto-parent check),
   `7b5533f` (f45: readdir batching, the large one — fold in fork
   interix typing).
4. **The rest.** `4d51981` (f50/U32: full-record grow; fork F29
   covers part, use `ntfs_attrlist_update_locked`), `a17f3d3`
   (f36: root not hidden, Swift + FileFlagsTests), `35e041b`
   (f26/39/40: full-disk rename — split it: ENOSPC-via-`ntfs_error`
   sites, `ntfs_attrlist_reserve`, `move_to` duplicate-name,
   resident-resize recursion and stored-case are S–M; rename-over
   delete-first conflicts with journal staging and needs
   re-deriving inside the transaction model, L).

## Table

| commit | subject | verdict | note |
|---|---|---|---|
| `a17f3d3` | root folder not hidden (f36) | port-queued | Fork `bsdFlags()` has no root exception (`NTFSItem.swift:72`); volume missing from Desktop; read/write-back round-trip clears Windows' bit. Mechanical Swift port + FileFlagsTests. |
| `9e6dd7d` | compare only system records in $MFTMirr (U25) | **ported r295** | `check_mft_mirror` compared every mirror record; Windows 64 KiB-cluster volumes mount RO-for-errors. Skip `i >= FILE_first_user`. Pin `test_stale_mirror_records`. |
| `24d602d` | keep $MFTMirr current in replay (f37) | **ported r297** | Fork synced records 0–3 only, one cluster each, in `flush_overlay` and `heal_mirror`; heap overflow when cluster < record. `load_mirror`/`write_mirror` shared; heal covers every mirror-held record. Pin `test_mirror_keeps_up_with_replay`. |
| `ffdd93f` | no MFT record past end of $MFT (f38/U26) | **ported r295** | Loop tested previous record's VCN; sub-page clusters → `-EIO`, volume marked errors. Bound by `min(i_size, allocated_size)`. Pin `test_mft_ends_mid_page`. |
| `35e041b` | rename on full disk fails cleanly (f26/39/40) | port-queued (split) | EA rollback + same-inode rename already covered (r224, namei.c). Live: ENOSPC→`ntfs_error` RO sites, no attrlist reserve, `move_to` NULL value, resize recursion, stored-case delete/rename. Rename-over delete-first conflicts with journal staging. |
| `a4144ca` | lock a file while its names change (f43) | port-queued | No file `i_rwsem` on link/unlink/rename; rmdir lacks `rename_mutex`; `do_write` ENOSPC rollback truncate unlocked. Needs lock-order audit vs D15. |
| `be13b7a` | lose no data/attribute on full disk (f41/42) | **ported r297** | Resident-resize eviction skips $DATA and the attribute being resized; setxattr replace writes then truncates, failed create removes the stream. Pins `test_full_volume_small_clusters`, `test_full_volume_attribute`. |
| `488bfc1` | docs: findings 47–51 (U29–U33) | docs-only | Five then-unfixed vendored bugs; fork likely shares U33/U31. Ledger, separate triage. |
| `99c405f` | concurrent writers hang (f47) | port-queued | ABBA: `ntfs_write_mft_block` folio + blocking `extent_lock` vs holders mapping records. Adapt: keep r254 allowance, don't re-dirty skipped live extents (r232), journal flush-notify must still retire. |
| `1142084` | extent records from several threads (U35) | **ported r296** | `map_extent_mft_record` reuses stale `extent_nis` after dropping lock; duplicate path maps freed inode. 3-line fix applies directly. |
| `7b5533f` | list folder without holding its record (f45) | port-queued (L) | Readdir holds dir mrec_lock, actor takes child locks + user callback under it. Upstream batching + DT_ASK; fold in fork interix typing. |
| `21856f2` | rename locks file→folder (f45/U34) | residual | D15 already files-then-folders. Residuals: deleted-target cleanup under rename locks, unlocked `parent_ino` read, rename dir onto own parent self-deadlocks. |
| `aecf017` | lock folder once to flush it (f52) | **ported r296** | `ntfs_fsync` → `ntfs_dir_fsync` double-acquires non-recursive `inode_lock`; second release steals another thread's lock. 4-line fix verbatim. |
| `d98bae5` | attribute under file's lock (f44/U39) | port-queued | Resident read/write + reparse already on base lock (G64). Still on attr inode's own lock: alloc_range, punch, do_write, setxattr truncate, compress expand/swap. Audit callers for base lock held. |
| `36daf80` | runlist lock while file grows/shrinks (f48) | port-queued | Shrink covered and ahead (fork holds write lock). Expand replaces runlist unlocked; writeback hits LCN_ENOENT → RO. Integrate `locked_ni` plumbing. |
| `1bf936a` | first extent of one cluster (f53/U37) | **ported r295** | `highest_vcn == 0` taken for single extent at three sites (attrib.c ×2, runlist.c); file reads as zeros past cluster 0. Pins `test_first_extent_of_one_cluster`, `test_first_extent_alone`. |
| `b5d507f` | runlist until page on disk (f59) | **ported r297** | `ntfs_write_folio_non_resident` holds runlist.lock read across the walk. Fork keeps `settle_edge_pages` (punch-hole). Pin `test_cut_during_a_page_write`. |
| `4d51981` | file with full record grows (f50/U32) | port-queued | Fork F29 covers non-base drop/rebuild + base free-space retry. Residual: `locked_ni == ni` returns -ENOSPC; record full of name+SI+extent still can't grow. Use locked attrlist update. |
| `24ed556` | one inode per attribute (f55/56) | port-queued | Duplicate attr inodes instead of I_NEW wait; locks/count initialised after hash insertion; attr/index iget don't unhash on error. Init must follow fork type/state setup. |
| `b55150e` | let go of file last in sync (f54) | **ported r296** | `mapping_busy_dec` before prune/drop/pos-read in `for_each_dirty_mapping`; destroy waits only for busy==0 then frees. One-line move. |
| `a42bf08` | write attribute list with file (f60/U40) | **ported r297** | `__ntfs_write_inode` writes the non-resident list after extent+base records (r186 order), skipped on WAL deferral and unmount. Pins `test_closed_file`, `test_change_during_unmount`. |
| `7c03226` | look page's clusters up before dirty (f61) | port-queued | No `ntfs_vfs_map_page`; three dirty sites, writeback then maps runlist locklessly racing record change → garbage/RO. |
| `af70ef8` | old attribute list before clusters (f62/U41) | **ported r296** | Fork frees list clusters, removes record, only then iputs list inode; no unhash/truncate. Sync-held old list → unopenable file / writes to freed clusters. |
| `a086e2a` | test_threads | test-only queued | 14 threaded cases for f44/45/47/48/52/55/56/U35. No fork target; expect failures pre-fix. Port with f55/56. |
| `59119be` | docs: findings 57/58/63–65 | docs-only | 63/64 fixed by next two commits; 57/58/65 open upstream. Fork already records shrink deadlock. |
| `486c203` | cached files released at end of call (f63) | **ported r297** | `iput` only parks; `shrink_inode_cache` at public-call return (23 api.c entries + inode_put + volume_sync), deferral semantics kept. No per-entry readdir shrink (actor under dir lock). Pins `test_lru_cap`, `test_lru_chain`. |
| `a96cc24` | free attribute name last (f64/U42) | **ported r296** | `__ntfs_clear_inode` frees `ni->name` while still hashed; hash memcmp can read it freed. Move free to `ntfs_free_big_inode`, init at alloc. Test in test_alloc + MallocScribble. |
| `4aa6115` | i18n zh-Hans (#21) | not-applicable | fskit/ stance; `loc()` hunk dead without app bundles. |
| `6bb4ef2` | i18n pt-BR (#22) | not-applicable | fskit/ stance; `state[64]` meaningless without zh-Hans commit. |

Tally over 29: 13 ported (3 round 295, 5 round 296, 5 round 297),
10 port-queued, 1 residual, 1 test-only queued, 2 docs-only,
2 not-applicable.
