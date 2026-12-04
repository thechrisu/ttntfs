# G34 — $INDEX_ALLOCATION $FILE_NAME staging (round 98)

## The gap

`find_index_entry_by_key` (core/vfs/journal.c) searches only the parent's
`$INDEX_ROOT`. When a directory's index has spilled into `$INDEX_ALLOCATION`
blocks, a file's `$FILE_NAME` entry lives in an IA block, not the root — the
lookup returns -ENOENT and `stage_filename_dup` aborts the whole
setattr/truncate/compressed-write transaction, which then proceeds
unjournaled. The volume root is the common case: it already holds the system
files, so its `$INDEX_ROOT` is full and every new file's entry lands in an IA
block — any setattr/truncate on a root file aborts unjournaled (round 71/72
tests work around it by using a subdir).

## Measured repro (pre-fix)

Create a file in the volume root, truncate it to 64 KiB. The log walk shows
no truncate transaction at all (the stage fails before commit, so nothing is
staged), while the same truncate in a subdir stages `UpdateFileNameRoot`.
The new test `test_truncate_root_file_filename_allocation_journaled` fails
pre-fix and passes post-fix (negative control).

## The fix (3 sites)

1. **New writer** `ntfs_log_txn_update_filename_allocation`
   (core/logfile/logfile_write.c + ntfs_logfile.h), the mirror of
   `ntfs_log_txn_update_filename_root` with the op pair
   (LOP_UpdateFileNameAllocation, LOP_UpdateFileNameAllocation). The replay
   already handles this op for both redo and undo (logfile_replay.c:
   op_is_attr, the attr-op path, the `LOP_UpdateFileNameAllocation` case
   writing FN_DUP_SIZE bytes at `e + IE_KEY + FN_DUP_OFFSET`; undo is never
   skipped — `can_skip_action` is false for it and undo actions carry
   lsn 0, so the LSN skip never fires). No replay change.
2. **`stage_filename_dup` IA fallback** (core/vfs/journal.c): when the root
   lookup fails with -ENOENT, look the entry up with the index B-tree walk
   (`ntfs_index_ctx_get(index_ni, I30, 4)` + `ntfs_index_lookup(fn, fn_len,
   icx)`, the exact pattern `stage_index_entry_allocation` uses, including
   its COLLATION_FILE_NAME pre-check so an illegal name cannot remount the
   volume read-only via ntfs_error). If the entry is in an IA block
   (`!icx->is_in_root`, `icx->ib` and `icx->ia_ni` present), stage
   `UpdateFileNameAllocation` with the block's coordinates
   (`attr_coords(vol, icx->ia_ni, block_vcn * block_size, ...)`),
   entry offset `(u8 *)icx->entry - (u8 *)icx->ib`, record_off 0, after
   opening the IA attribute in the writer and setting its bytes-per-index
   (without the setter the replay reads only dlen bytes and refuses
   "cannot re-protect index block", as in the spill path). The dup
   computation (old from the entry, new from the caller's snapshots) is
   shared with the root path; only the staging record differs.
   If the lookup finds the entry in the root (`is_in_root`), return -ENOENT
   as today: that is the root-relocated-to-an-extent-record shape, which
   the Root record cannot address (it targets the base record's page) —
   G32/G47 territory, not this round.
3. **Test walker**: the `UpdateFileName` payload capture in test_journal.c
   now also handles `LOP_UpdateFileNameAllocation` (same FN_DUP_SIZE
   payloads).

## Why no IB LSN stamp

The create path stamps every IA block it touches at commit
(`record_stamp_ib` → `stamp_index_block_lsn`) because Add is
non-idempotent: a flushed block re-applied duplicates the entry. The
`UpdateFileNameAllocation` redo is a fixed-byte write at a fixed offset —
re-applying it writes the same bytes — and its undo always applies, so a
second replay is a no-op. The stamp is an optimisation for this op, not a
correctness requirement, and adding it would mean a stamp list in all
three classes that call `stage_filename_dup` (truncate, setattr,
compressed-write). Deliberately not done; if a later round wants the
redundant re-application gone, that is the change.

## Scope boundaries (not this round)

- `find_index_entry_by_key` stays root-only. The unlink call site
  (`ntfs_journal_unlink_stage_index`) and the rename add-index call site
  keep their current behaviour (abort unjournaled when the entry is in an
  IA block). Their IA gaps are separate filed items (unlink-IA gap, round
  88; rename-into-a-full-directory spill) — closing them needs a
  `ntfs_log_txn_delete_index_allocation` writer and the rename Add path
  respectively, one gap per commit.
- The root-relocated-to-an-extent-record shape (lookup finds the entry in
  the root, `find_index_entry_by_key` misses it) is G32/G47 territory.
- The `ntfs_may_write_mft_record` folio-path predicate asymmetry is
  unreconciled (rounds 91–97 note).

## Landing criterion (as landed)

- `test_setattr_in_root_journaled` (renamed from
  `test_setattr_in_root_unjournaled`): the setattr of a root file stages
  `UpdateFileNameAllocation` at [30] (attr 0x90, vcn 0; redo flags
  old|0x1, undo old; redo mtime/atime T1, undo the create's times);
  replay 1 redoes exactly 1 record (the $FILE_NAME one — the $SI/$EA
  redos skip on the commit-stamped MR_LSN); replay 2 redoes 0 (the
  first replay stamped the block's IB_LSN); the file is mode 0444 with
  mtime T1 after mount; ntfsck clean after both replays.
- `test_truncate_in_root_journaled`: a root file written to 256 KiB,
  shrunk to 64 KiB and extended back to 256 KiB stages
  `UpdateFileNameAllocation` at [32] and [34] (shrink) and [42] and
  [44] (extend, redo flags 0x200 SPARSE, undo 0x0); the walk is 49
  records; replay leaves the file at 256 KiB; ntfsck clean after both
  replays. The walker's $FILE_NAME data fields hold the last such
  record ([44]): redo 256 KiB, undo 64 KiB.
- Full suite green: test_alloc 745/0, test_journal green (9751 checks,
  0 failures — the count is above the known 9579↔9660 variation
  because the two new/rewritten tests add checks), crash suite green.

## New finding for triage: empty-resident extend stages nothing

Extending an EMPTY resident file (0 bytes → 64 KiB) stages zero journal
records — measured in this round before the truncate test was rewritten
to the non-resident shape: post-truncate walk s.n stayed 26 (the
create's records only), while the file's size read back 65536
in-memory and 65536 after remount with ntfsck clean. The size lands
via writeback on a clean unmount + sync, so this is a crash-window gap
(a crash between the resize and the writeback loses the size change
and the resident→non-resident conversion), not loss on the clean path.
The mechanism (the resident→non-resident conversion in the resize
path) is parent-independent, so it likely affects subdirectories too —
unconfirmed. It is NOT G34 (G34 is the $FILE_NAME IA lookup); it needs
its own round in the resize path.
