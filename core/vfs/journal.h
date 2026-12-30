/* SPDX-License-Identifier: GPL-2.0 */
/*
 * journal.h - journal glue for one user-visible operation.
 *
 * docs/JOURNAL-DESIGN.md Phase 2: the transaction API in core/logfile
 * stages records, but it knows nothing about the driver's in-memory
 * mutations. This layer bridges the two for file creation: it snapshots
 * each sub-mutation out of the mapped MFT records as __ntfs_create makes
 * it, stages the matching log record, and commits — which stamps MR_LSN
 * and opens the WAL gate — or aborts, which writes nothing.
 *
 * Lifetime: begin before the first mutation, stage as each sub-mutation
 * lands, commit after the last one, or abort on any error. Begin takes
 * vol->log_txn_lock and raises the WAL gate (vol->log_txn_open);
 * commit/abort lower the gate and release the lock. The lock serializes
 * whole transactions: the writer's append path and tables are shared
 * state with no internal lock, and two concurrent commits would
 * interleave appends.
 *
 * Only regular-file, directory and symlink creates are journaled
 * (Phase 2 + Phase 3 mkdir/symlink). Anything else — journal
 * inactive, device/special — returns 0 with *out NULL and proceeds
 * unjournaled, exactly as before.
 */
#ifndef NTFS_JOURNAL_H
#define NTFS_JOURNAL_H

#include <linux/stat.h>

struct file_name_attr;
struct mft_record;
struct ntfs_attr_search_ctx;
struct ntfs_inode;
struct ntfs_volume;

struct ntfs_journal_txn;
struct ntfs_journal_unlink;

/* Begin a create transaction, or NULL (0) when there is nothing to
 * journal. On error the gate was never raised and the lock was never
 * taken; the caller proceeds unjournaled (or fails the create, its
 * choice — begin is called before any mutation, so either is safe). */
int ntfs_journal_create_begin(struct ntfs_volume *vol, mode_t mode,
			      struct ntfs_journal_txn **out);

/* Stage the Initialize record: the new record's bytes as they stand
 * after $STANDARD_INFORMATION was added (header + $SI, link 0). */
int ntfs_journal_create_init(struct ntfs_journal_txn *t,
			     struct ntfs_inode *ni,
			     const struct mft_record *mrec);

/* Stage a CreateAttribute record for the attribute just added to @ni's
 * record. Scans @mrec for (type, name, name_len) and stages it at its
 * true offset — attributes are inserted in type order, so the offset
 * must be read after the add, not assumed. For $FILE_NAME the staged
 * copy carries RESIDENT_ATTR_IS_INDEXED, which the live record does
 * not: the replay's link-count bump keys on it. Returns -ENOENT when
 * the attribute is not in the base record (it went to an extent);
 * the caller then aborts and proceeds unjournaled. */
int ntfs_journal_create_attr(struct ntfs_journal_txn *t,
			     struct ntfs_inode *ni,
			     const struct mft_record *mrec,
			     __le32 type, const __le16 *name, u8 name_len);

/* Stage CreateAttribute records for $EA_INFORMATION and $EA, net of
 * the three ntfs_set_ea() calls that built them: only the final values
 * are logged (the intermediate grows never reached the disk — the
 * flush happens after commit — so the redo lands the same final
 * state). Returns -ENOENT when either is missing; the caller then
 * aborts and proceeds unjournaled. */
int ntfs_journal_create_ea(struct ntfs_journal_txn *t,
			   struct ntfs_inode *ni,
			   const struct mft_record *mrec);

/* Stage the AddIndexEntryRoot record for the entry just inserted into
 * the parent directory @dir_ni's $INDEX_ROOT: scans the root for the
 * entry whose indexed_file is @child_mref and stages it. When the
 * entry did not land in the root (directory root full — the entry
 * went to an $INDEX_ALLOCATION block), it is looked up by its
 * $FILE_NAME key @fn/@fn_len and staged as an
 * AddIndexEntryAllocation record (round 53). Returns -ENOENT when
 * the entry is found nowhere; the caller then aborts and proceeds
 * unjournaled. */
int ntfs_journal_create_index(struct ntfs_journal_txn *t,
			      struct ntfs_inode *dir_ni,
			      const struct mft_record *dir_mrec,
			      u64 child_mref,
			      const struct file_name_attr *fn,
			      u32 fn_len);

/* Snapshot the parent directory @dir_ni's $INDEX_ROOT $I30 value
 * before the add (round 63, F23): if the add spills the root into a
 * fresh $INDEX_ALLOCATION block, the spill staging needs the pre-spill
 * root bytes for the UpdateResidentValue record of the root shrink.
 * Only taken when the parent has no $INDEX_ALLOCATION — otherwise no
 * spill can occur and nothing is snapshotted (returns 0,
 * snap_root_ok stays false). The caller holds dir_ni->mrec_lock.
 * Returns -ENOENT when the root cannot be described; the caller then
 * aborts and proceeds unjournaled. */
int ntfs_journal_snapshot_index_root(struct ntfs_journal_txn *t,
				     struct ntfs_inode *dir_ni);

/* Snapshot the parent directory @dir_ni's pre-split index state
 * before the add (round 88, G33): if the add splits an
 * $INDEX_ALLOCATION block, the split staging needs the pre-split
 * $INDEX_ROOT bytes, $INDEX_ALLOCATION pairs+sizes and target
 * leaf block bytes. Only taken when the parent has an
 * $INDEX_ALLOCATION — otherwise no split can occur and nothing is
 * snapshotted (returns 0, snap_split_ok stays false). The caller
 * holds dir_ni->mrec_lock. Returns -ENOENT when the state cannot
 * be described; the caller then aborts and proceeds unjournaled. */
int ntfs_journal_snapshot_index_split(struct ntfs_journal_txn *t,
				      struct ntfs_inode *dir_ni,
				      const struct file_name_attr *fn,
				      u32 fn_len);

/* Stage the two records a reparse create adds on top of a plain
 * create, in live order: a CreateAttribute for the $REPARSE_POINT
 * attribute and an AddIndexEntryRoot for the $R index entry in
 * $Reparse (found by (tag, file_id)). The $SI flags are staged
 * separately, by ntfs_journal_create_si_flags, after the $FILE_NAME
 * is built — ni->flags is only final then. Returns -ENOENT when
 * either cannot be described; the caller then aborts and proceeds
 * unjournaled. The commit stamps MR_LSN into $Reparse's record too,
 * so the replay skips the $R entry record. */
int ntfs_journal_create_reparse(struct ntfs_journal_txn *t,
				struct ntfs_volume *vol,
				struct ntfs_inode *ni,
				const struct mft_record *mrec);

/* Stage the $SI flags update for a reparse create — and for a plain
 * mkdir (round 70, sweep C9): a 4-byte UpdateResidentValue on the new
 * file's record, old from the mapped $SI, new as passed (the caller
 * passes fn->file_attributes | (ni->flags &
 * FILE_ATTRIBUTE_RECALL_ON_OPEN) — the same formula __ntfs_create
 * applies when it finalises ni->flags — after the $FILE_NAME is
 * staged). For a mkdir the update carries
 * FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT, which the $FILE_NAME build
 * folds into ni->flags after the $SI was staged in the Initialize
 * record with the as-added flags. Stage only on change (the
 * truncate $SI pattern), so a regular-file create — whose fold is a
 * no-op for flags — stages nothing. Returns -ENOENT when the $SI
 * cannot be described. */
int ntfs_journal_create_si_flags(struct ntfs_journal_txn *t,
				 struct ntfs_volume *vol,
				 struct ntfs_inode *ni,
				 const struct mft_record *mrec,
				 __le32 new_flags);

/* Stage the SetBits record for the allocated MFT record number. */
int ntfs_journal_create_bitmap(struct ntfs_journal_txn *t,
			       struct ntfs_volume *vol, u64 mft_no);

/* Stage the $MFT extension the record allocation just performed, if
 * any: first the $ATTRIBUTE_LIST growth itself (round 67, F27 — a
 * CreateAttribute, an UpdateResidentValue, or pairs + sizes +
 * UpdateNonresidentValue, so the log carries the layout the records
 * below assume), then a SetNewAttributeSizes record for record 0's
 * $DATA (and, when the allocation itself grew, an UpdateMappingPairs
 * record before it), plus a SetNewAttributeSizes record for record
 * 0's $BITMAP when its sizes grew. Called right after
 * ntfs_mft_record_alloc, before any other staging, so the redo order
 * is: extend $MFT, then initialise the new record. Returns 0 when
 * nothing extended. Returns -ENOENT when record 0 or either
 * attribute cannot be read (the caller then aborts and proceeds
 * unjournaled — a create the log cannot describe must never be
 * half-journaled). Returns -EAGAIN when the list changed but could
 * not be described (the caller aborts, syncs the new layout with
 * ntfs_journal_sync_mft_list_layout, and proceeds unjournaled). */
int ntfs_journal_create_mft_sizes(struct ntfs_journal_txn *t);

/* Force $MFT's new $ATTRIBUTE_LIST layout to disk (round 67, F27,
 * D7): the list data pages, then record 0 (both copies), then the
 * block device. Called by the create path when
 * ntfs_journal_create_mft_sizes returns -EAGAIN (the list changed
 * but could not be journaled), AFTER the transaction is aborted —
 * the WAL gate refuses writes while a transaction is open. */
void ntfs_journal_sync_mft_list_layout(struct ntfs_volume *vol);

/*
 * Round 200, abort-undo step 3 (design §4.4): forget every
 * compensating transaction recorded on @vol — append a
 * ForgetTransaction record per id and free its table entry,
 * forcing a checkpoint after each forget. Called by the paths
 * that make a compensating transaction's allocations durable:
 * ntfs_setxattr_force_write_extent (after the layout and both
 * bitmap flushes) and ntfs_sync_fs (after its writeback).
 * Best-effort: a forget failure leaves the id recorded for the
 * next forget site to retry. Defined in journal.c.
 */
void ntfs_journal_forget_comp_txns(struct ntfs_volume *vol);

/* Round 204: whether any compensating transaction is recorded as
 * awaiting forget. The cwrite op-end gate in do_write fires its
 * force-write on a pending id. Defined in journal.c. */
bool ntfs_journal_comp_txns_pending(struct ntfs_volume *vol);

/* Op-end $MFT-extension force-write (round 107, G42; defined in
 * api.c): flush an extension the op just allocated to disk —
 * $MFT's layout first, then the file's records (base + all
 * extents), then the $MFT:$BITMAP bits, then the block device.
 * The xattr class calls it from ntfs_setxattr; since round 194
 * the EA class calls it too, after flushing the $EA value (the
 * helper does not flush attribute values). The caller holds no
 * lock and no transaction is open. */
int ntfs_setxattr_force_write_extent(struct ntfs_volume *vol,
				     struct inode *vi);

/* Op-end rename force-write (round 203; defined in api.c): flush a
 * rename's allocations to disk — both directories' $I30
 * $INDEX_ALLOCATION pages first, then $MFT's layout, then the moved
 * file's, both directories' and the replaced target's records (base +
 * all extents), then the $MFT:$BITMAP bits, then the block device —
 * and forget any compensating transaction the aborted rename appended.
 * The caller holds both directories' i_rwsem and rename_mutex and no
 * mrec_lock, and no transaction is open; the inodes are the VFS
 * inodes from the rename (target may be NULL, and either directory
 * may equal the other). Best-effort like the xattr helper: a failure
 * sets mft_ext_unjournaled and never fails the rename itself. */
void ntfs_rename_force_write(struct ntfs_volume *vol,
			     struct inode *moved_vi,
			     struct inode *old_dir_vi,
			     struct inode *new_dir_vi,
			     struct inode *target_vi);

/* Round 204, abort-undo step 5 (cwrite carrier): the cwrite analogue
 * of ntfs_setxattr_force_write_extent — force a compressed write's
 * allocations to disk (the $MFT layout first, then the file's
 * records, then both bitmaps, then the block device) and forget any
 * compensating transaction the aborted write appended. Defined in
 * api.c. Best-effort: a failure sets mft_ext_unjournaled and never
 * fails the write itself. */
void ntfs_cwrite_force_write(struct ntfs_volume *vol, struct inode *vi);

/* Round 205, abort-undo step 5 (truncate+setattr carriers): the
 * setattr analogue of ntfs_cwrite_force_write — force a setattr's
 * allocations to disk (the $MFT layout first, then the file's
 * records and its parents' $FILE_NAME duplicates, then both
 * bitmaps, then the block device) and forget any compensating
 * transaction the aborted op appended. Defined in api.c.
 * Best-effort: a failure sets mft_ext_unjournaled and never fails
 * the setattr itself. */
void ntfs_setattr_force_write(struct ntfs_volume *vol, struct inode *vi);

/* Round 206, abort-undo step 5 (create non-D7 carrier): the create
 * analogue of ntfs_rename_force_write — force a create's allocations
 * to disk (the file's record first, then the parent's $I30
 * $INDEX_ALLOCATION pages, then the $MFT layout, then the parent's
 * record, then both bitmaps, then the block device) and forget any
 * compensating transaction the aborted create appended. Defined in
 * api.c. @vi is the new file's inode on the success path and NULL on
 * the err_out path (the record was freed there); @dir_vi is the
 * parent directory's inode. Best-effort: a failure sets
 * mft_ext_unjournaled and never fails the create itself. */
void ntfs_create_force_write(struct ntfs_volume *vol, struct inode *vi,
			     struct inode *dir_vi);

/* Count the file's distinct extent records (round 107, G42;
 * defined in api.c): distinct non-base mft_reference values in
 * ni->attr_list. The force-write trigger — the xattr and EA
 * classes compare it before and after the op. */
int ntfs_count_extents(struct ntfs_inode *ni);

/* Commit: append the staged records, the Commit record, a checkpoint
 * and the Forget record; stamp MR_LSN = the last LSN into the new
 * record and the parent record; lower the WAL gate; release the lock.
 * The stamp uses the transaction's last LSN for both records: it is >=
 * every record that touched either one, which is all the replay's
 * skip check (MR_LSN >= record LSN) needs, and it is the value the
 * next transaction's records will be skipped against.
 *
 * On a log-write failure the transaction stays ACTIVE in the log (its
 * records are on the log and the next replay will undo them — the
 * redo-then-undo sandwich: the redo pass applies the prefix first, so
 * an undo always sees the post-redo state, never the rolled-back disk
 * state) and the caller must roll the in-memory mutations back and
 * return the error. The gate is lowered and the lock released in all
 * cases, so the rollback writes can reach the disk. */
int ntfs_journal_create_commit(struct ntfs_journal_txn *t,
			       struct mft_record *mrec,
			       struct mft_record *parent_mrec);

/* Abort: write nothing, lower the WAL gate, release the lock. The
 * caller rolls the in-memory mutations back as before.
 *
 * Round 206: append_undo selects the abort shape. True (the op
 * proceeds unjournaled — the D7 and -ENOENT paths): append the
 * ledger's compensating undo as an ACTIVE transaction, forgotten by
 * the op-end force-write once the layout is durable. False (the op
 * fails — record-alloc failure, err_out): plain-abort, appending
 * nothing. A failed create frees its record live, so a forgotten
 * compensating transaction would make replay redo the staged
 * Initialize/CreateAttribute records and resurrect the record as an
 * orphan (no directory entry ever existed); and leaving it ACTIVE
 * would let the undo clear a reallocated record's bit, or live $MFT
 * growth clusters' bits. The err_out force-write flushes the freed
 * bit clear and the layout instead, and the log stays empty for the
 * op. */
void ntfs_journal_create_abort(struct ntfs_journal_txn *t, bool append_undo);

/* ---- Unlink (Phase 3, first class) --------------------------------------
 *
 * An unlink is one transaction with two records per name removed, in
 * the order the driver makes the sub-mutations: DeleteIndexEntryRoot
 * for the entry in the parent's $INDEX_ROOT, then DeleteAttribute for
 * the $FILE_NAME in the target's record. The replay's DeleteAttribute
 * decrements the link count itself (it keys on the attribute's INDEXED
 * flag), so no separate record carries the count; its undo
 * (CreateAttribute) restores the attribute and the count, and the
 * index entry's undo (AddIndexEntryRoot) re-inserts it at the same
 * offset. A file with a DOS + WIN32 name pair stages two such pairs,
 * DOS first, exactly as ntfs_delete removes them.
 *
 * Lifetime mirrors the create transaction: begin before the first
 * mutation (it takes vol->log_txn_lock and raises the WAL gate),
 * stage at each sub-mutation inside ntfs_delete, commit after the
 * delete returns, or abort on any error. The staging helpers are
 * called from inside ntfs_delete, at the exact points where the
 * sub-mutation lands, so they see the same $FILE_NAME and search
 * context the delete itself uses — including its DOS/WIN32 pairing
 * and case handling — instead of a second search that could disagree
 * with it.
 *
 * Not journaled, by design: a target carrying an object ID
 * (ntfs_journal_unlink_check, -ENOENT) — ntfs_delete also removes
 * its $Extend index entry, which this class cannot describe yet;
 * the parent's $SI mtime update after the delete (same known gap
 * as the create path, the setattr class's work — the WAL gate holds
 * the directory record until the commit, so the mtime can never
 * reach the disk ahead of the index removal); an index entry in an
 * $INDEX_ALLOCATION block or a $FILE_NAME outside the base record
 * (-ENOENT from the staging helpers). A reparse point IS journaled
 * since the reparse class: its $R entry removal is staged by
 * ntfs_journal_unlink_stage_reparse in the link-count-0 branch,
 * and the commit stamps MR_LSN into $Reparse's record too. In every
 * case the caller aborts and proceeds unjournaled, exactly as the
 * driver did before Phase 2.
 *
 * The record free IS part of this transaction: when the link count
 * hits 0, ntfs_delete stages a Deallocate record (redo clears
 * IN_USE and bumps the sequence number, undo restores the record
 * bytes) and a ClearBits record for the $MFT bitmap bit, for the
 * base record and each extent record, before the commit. The
 * physical free still runs at evict (iput, after the unlink
 * returns) — the log describes the intended end state, which the
 * replay applies only after a crash, when the file is no longer
 * open anywhere, so staging it at unlink time is safe for
 * unlink-while-open. Without it, a crash after the unlink commits
 * but before evict leaves a link-count-0 record still in use, and
 * the replay's DeleteAttribute leaves it with no $FILE_NAME —
 * ntfsck fails it ("Failed to find filename", 7 of 20 cut points
 * in test_journaled_unlink_cut_points even after the bitmap half
 * was journaled on its own). The data-cluster freeing stays
 * unjournaled (it belongs to the truncate/extend class).
 */
struct file_name_attr;

/* Begin an unlink transaction, or NULL (0) when there is nothing to
 * journal (no writer). On error the gate was never raised and the
 * lock was never taken; the caller proceeds unjournaled. */
int ntfs_journal_unlink_begin(struct ntfs_volume *vol,
			      struct ntfs_journal_unlink **out);

/* Abort: write nothing, lower the WAL gate, release the lock. */
void ntfs_journal_unlink_abort(struct ntfs_journal_unlink *u);

/* Gate check, called from inside ntfs_delete under the mrec locks
 * before anything mutates: 0 when the unlink can be journaled,
 * -ENOENT when the target carries an object ID (its $Extend index
 * removal is undescribable here) — the caller aborts and proceeds
 * unjournaled. A reparse point is journaled since the reparse class
 * (its $R entry removal is staged in the link-count-0 branch). Any
 * other error is also -ENOENT to the caller: a record that cannot be
 * read cannot be journaled. */
int ntfs_journal_unlink_check(struct ntfs_journal_unlink *u,
			      struct ntfs_inode *ni);

/* Stage the DeleteIndexEntryRoot record for the index entry whose key
 * is the $FILE_NAME value @fn (@fn_len bytes) in @dir_ni's
 * $INDEX_ROOT. Returns -ENOENT when the entry is not in the root. */
int ntfs_journal_unlink_stage_index(struct ntfs_journal_unlink *u,
				    struct ntfs_inode *dir_ni,
				    const struct file_name_attr *fn,
				    u32 fn_len);

/* Stage the DeleteAttribute record for the attribute @actx points at
 * in @ni's record. Returns -ENOENT when it is not in the base record.
 * Round 274: also snapshots a listed target's $ATTRIBUTE_LIST
 * before the removal (unless the carrier holds the moved-file
 * snapshot for @ni), for the shrink stage below. */
int ntfs_journal_unlink_stage_attr(struct ntfs_journal_unlink *u,
				   struct ntfs_inode *ni,
				   struct ntfs_attr_search_ctx *actx);

/* Round 274: stage the delete target's $ATTRIBUTE_LIST shrink
 * after the $FILE_NAME removal, when the link count stays
 * above 0. No-ops without a delete snapshot. Returns -ENOENT
 * when the shrink cannot be described (collapsed list, form
 * or pairs change); the caller then aborts and proceeds
 * unjournaled behind the force-write gate. */
int ntfs_journal_unlink_stage_list_shrink(struct ntfs_journal_unlink *u,
					  struct ntfs_inode *ni);

/* Commit: append the staged records, the Commit record, a checkpoint
 * and the Forget record; stamp MR_LSN = the last LSN into the target
 * record and the parent record; lower the WAL gate; release the lock.
 * The stamp is the transaction's last LSN for both records, as in
 * the create commit.
 *
 * On a log-write failure the transaction stays ACTIVE in the log and
 * the caller must set the volume error flag (NVolSetErrors — the
 * established "metadata is suspect" signal) and return the error:
 * the in-memory unlink stands, but the next mount's replay undoes
 * the partial transaction and restores the file, which is the
 * correct outcome for a failed unlink. The gate is lowered and the
 * lock released in all cases. */
int ntfs_journal_unlink_commit(struct ntfs_journal_unlink *u,
			       struct ntfs_inode *ni,
			       struct ntfs_inode *dir_ni);

/* Stage the record free for the link-count-0 case: a Deallocate
 * record plus a ClearBits record for the $MFT bitmap bit, for the
 * base record (@mrec, in its post-delete state) and each extent
 * record. Call once, after the last $FILE_NAME removal, when the
 * link count has hit 0. Returns -ENOENT when a record cannot be
 * staged; the caller then aborts and proceeds unjournaled. */
int ntfs_journal_unlink_stage_free(struct ntfs_journal_unlink *u,
				   struct ntfs_inode *ni,
				   const struct mft_record *mrec);

/* Stage the $R index entry removal for a reparse point whose link
 * count just hit 0: a DeleteIndexEntryRoot record for the entry in
 * $Reparse's $INDEX_ROOT, found by (tag, file_id). Call from
 * ntfs_delete in the link-count-0 branch, before
 * ntfs_delete_reparse_index removes the entry. Returns 0 when the
 * target is not a reparse point (nothing staged) and -ENOENT when
 * the entry cannot be described; the caller then aborts and
 * proceeds unjournaled. */
int ntfs_journal_unlink_stage_reparse(struct ntfs_journal_unlink *u,
				      struct ntfs_inode *ni);

/* ---- Rename (Phase 3, second class) -------------------------------------
 *
 * A rename is one transaction per __ntfs_vfs_rename call, in the order
 * the driver makes the sub-mutations: the target's removal (when
 * renaming over an existing file — the unlink records, including the
 * record free when its link count hits 0, staged by ntfs_delete
 * itself), then the link (a CreateAttribute for the new $FILE_NAME
 * plus an AddIndexEntryRoot/AddIndexEntryAllocation for the new
 * entry in the new parent's index — round 266, R261 phase 1: a
 * plain $INDEX_ALLOCATION Add and an extent-root destination
 * journal; round 267 phase 2 adds the spill, round 268 phase 3
 * the split/cascade/reparent shapes), then the old
 * name's removal (the unlink records
 * again). The replay's CreateAttribute bumps the link count on the
 * $FILE_NAME's INDEXED flag and its DeleteAttribute decrements it,
 * so the count goes 1 -> 2 -> 1 across the transaction and no
 * separate record carries it.
 *
 * The transaction reuses the unlink carrier (ntfs_journal_unlink
 * begin/abort) — it is just a log transaction with a WAL gate, and
 * the rename's delete steps ARE unlink steps, staged by ntfs_delete
 * through the same jtp. Only the link snapshot/staging and the
 * commit are rename-specific: the commit stamps MR_LSN into every
 * record the rename touched (moved inode, old parent, new parent,
 * replaced target when there is one) plus the index targets the
 * carrier recorded (extent roots, $INDEX_ALLOCATION blocks).
 *
 * The link staging matches by name and parent, not by first match:
 * a hard-linked inode carries several $FILE_NAME attributes, and a
 * cross-directory rename to the same name briefly holds two
 * $FILE_NAMEs with the same name and different parents — the new
 * one is the one with this name AND this parent. The $FILE_NAME is
 * found by its value's file_name and parent, and the index entry
 * by its key (the whole $FILE_NAME value), the same match the
 * unlink stage_index uses. The destination index is snapshotted
 * inside __ntfs_link, after the target delete and before the add
 * (ntfs_journal_rename_snapshot_link), so stage time can tell a
 * plain Add from a spill/split. Staging order is live order: the
 * link is staged after __ntfs_link, so its offsets are post-add
 * offsets, and the old-name delete is staged after that, so its
 * offsets are post-add too. The replay applies the records in log
 * order (add, then delete) and its Add/DeleteIndexEntry* apply
 * at the staged offset, so a same-directory rename replays to the
 * exact live layout — verified by the crash test, which sweeps the
 * same-directory case in both same-block offset orders.
 *
 * Not journaled, by design: any step whose staging fails (-ENOENT
 * from a lookup miss — a destination-index shape the split
 * staging validators reject (plain/spill/split journal since
 * rounds 266-268, R261 phases 1-3; a listed moved file journals
 * since round 271),
 * a $FILE_NAME outside the base record, an
 * object ID on either deleted name, via ntfs_delete's check, or a
 * $R entry that cannot be staged) aborts the transaction and the
 * rename proceeds
 * unjournaled, exactly as the driver did before Phase 2. A rename
 * of a reparse point is journaled since the reparse class: the $R
 * entry's key is (tag, file_id), which a rename does not change. The $SI mtime/ctime updates the
 * rename makes (simple_rename_timestamp) are not journaled either
 * — the same known gap as the create path's parent $SI mtime, the
 * setattr class's work; the staged $FILE_NAME carries the
 * pre-rename timestamps, matching the live $FILE_NAME bytes, so
 * replay reproduces them exactly.
 *
 * One transaction per __ntfs_vfs_rename call: a case-only rename
 * goes through a temporary name in two calls, so it writes two
 * transactions. A crash between them leaves the file under the
 * temporary name — consistent and ntfsck-clean, and the same
 * outcome the unjournaled driver has always had there. Each step
 * is atomic; the two-step case is not yet one atomic rename.
 */

/* Snapshot the rename destination @dir_ni's index state before the
 * link add (round 266, R261 phase 1): call from __ntfs_link with
 * the new $FILE_NAME value @fn/@fn_len fully built, after any
 * replaced target was deleted and before ntfs_index_add_filename.
 * Round 271: also snapshot the moved file @ni's $ATTRIBUTE_LIST
 * (value + header bytes) when it is listed, so stage_link can
 * stage the list growth the link add causes. On error the caller
 * aborts the transaction and proceeds unjournaled; the snapshot
 * never fails the rename. */
/* Round 305 (R302 phase 1): the moved-file $ATTRIBUTE_LIST half of
 * the snapshot above, for rename-over's handover order, which takes
 * no destination-index snapshot. */
int ntfs_journal_rename_snapshot_link_attr(struct ntfs_journal_unlink *u,
					   struct ntfs_inode *ni);

int ntfs_journal_rename_snapshot_link(struct ntfs_journal_unlink *u,
				      struct ntfs_inode *ni,
				      struct ntfs_inode *dir_ni,
				      const struct file_name_attr *fn,
				      u32 fn_len);

/* Stage the link half of a rename: a CreateAttribute for the new
 * $FILE_NAME (found by name in @ni's record) and an
 * AddIndexEntryRoot (base or extent root), a plain
 * AddIndexEntryAllocation, the spill records (round 267), or
 * the split/cascade/reparent records (round 268) for
 * the new entry in @dir_ni's index. Call after __ntfs_link
 * succeeds. A listed moved file (round 271) also stages its
 * $ATTRIBUTE_LIST growth from the snapshot, before the
 * $FILE_NAME CreateAttribute. Returns -ENOENT when either half
 * cannot be described (validator-rejected split shape,
 * resident-list spill, list form/pairs change). */
/* Round 305 (R302 phase 1): the $FILE_NAME half of the stage below,
 * for rename-over's handover order (no destination index Add). */
int ntfs_journal_rename_stage_link_attr(struct ntfs_journal_unlink *u,
					struct ntfs_inode *ni,
					struct ntfs_inode *dir_ni,
					const __le16 *name, u8 name_len);

int ntfs_journal_rename_stage_link(struct ntfs_journal_unlink *u,
				   struct ntfs_inode *ni,
				   struct ntfs_inode *dir_ni,
				   const __le16 *name, u8 name_len);

/* Round 305 (R302 phase 2): rename-over handover staging. Prepare
 * captures the whole $INDEX_ROOT value / $INDEX_ALLOCATION block
 * used portion before the live entry replace and validates the
 * entry (key length, indexed file @target_mft_no); stage, called
 * after the replace, stages the whole-value update (real undo, no
 * new opcodes) and registers the stamp target. Any failure is
 * staging-only: the caller aborts and the live handover proceeds
 * unjournaled behind the round-257 force-write. */
int ntfs_journal_rename_prepare_handover(struct ntfs_journal_unlink *u,
					 struct ntfs_inode *dir_ni,
					 const struct file_name_attr *fn,
					 u32 fn_len, u64 target_mft_no);
int ntfs_journal_rename_stage_handover(struct ntfs_journal_unlink *u,
				       struct ntfs_inode *dir_ni,
				       const struct file_name_attr *fn,
				       u32 fn_len);

/* Round 306 (R302 phase 3): stage the DOS/WIN32 survivor type
 * flip of a paired rename-over target (design §3.5 option (b),
 * explicit staging, ordered before the partner-delete staging
 * so undo runs flip-last). @fn is the surviving name's
 * $FILE_NAME value (WIN32 or DOS type); the entry whole-value
 * update (root UpdateResidentValue / IA block
 * UpdateNonresidentValue, synthesized after-image with the type
 * byte flipped to POSIX) and the attribute type byte
 * (UpdateResidentValue on the target record) are staged before
 * either mutates live. Any failure is staging-only: the caller
 * aborts and the unpair proceeds unjournaled behind the
 * round-257 force-write. */
int ntfs_journal_rename_stage_name_flip(struct ntfs_journal_unlink *u,
					struct ntfs_inode *ni,
					struct ntfs_inode *dir_ni,
					const struct file_name_attr *fn,
					u32 fn_len);

/* Stage the moved file's final $ATTRIBUTE_LIST state (round
 * 271): the old-name delete's list shrink, post-link capture ->
 * live. Call after the old-name delete succeeds, before the
 * rename commit; no-ops for an unlisted moved file and for a
 * hard link (no delete). Returns -ENOENT when the final list
 * cannot be described — the caller aborts and proceeds
 * unjournaled behind the round-257 force-write. */
int ntfs_journal_rename_stage_list_final(struct ntfs_journal_unlink *u,
					 struct ntfs_inode *ni);

/* Commit: append the staged records, the Commit record, a checkpoint
 * and the Forget record; stamp MR_LSN = the last LSN into the moved
 * record, the old parent, the new parent and the replaced target
 * (@new_ni, NULL when there is none); lower the WAL gate; release
 * the lock. The stamp is the transaction's last LSN for every
 * record, as in the unlink commit.
 *
 * On a log-write failure the transaction stays ACTIVE in the log and
 * the caller must set the volume error flag (NVolSetErrors) and
 * return the error: the in-memory rename stands, but the next
 * mount's replay undoes the partial transaction and restores the
 * file under its old name, which is the correct outcome for a
 * failed rename. The gate is lowered and the lock released in all
 * cases. */
int ntfs_journal_rename_commit(struct ntfs_journal_unlink *u,
			       struct ntfs_inode *old_ni,
			       struct ntfs_inode *old_dir_ni,
			       struct ntfs_inode *new_dir_ni,
			       struct ntfs_inode *new_ni);

/* ---- Truncate/extend (Phase 3, fourth class) ----------------------------
 *
 * An explicit size change (truncate via setattr, one transaction per
 * ntfs_truncate_vfs call) is staged as the three things the design
 * doc names for an extend — mapping pairs plus sizes plus bitmap —
 * in redo order: the $Bitmap bit records first (the clusters the
 * resize freed or allocated), then the UpdateMappingPairs record
 * for the $DATA attribute's run list, then the SetNewAttributeSizes
 * record for its sizes. The undo side carries the old pairs, the
 * old sizes and the opposite bitmap bits, so a crash before the
 * commit restores the old size with the old clusters, and a crash
 * after it redoes the new size with the new clusters. File data is
 * never journaled, only metadata.
 *
 * Lifetime: begin before the resize (it takes vol->log_txn_lock and
 * raises the WAL gate, and snapshots the $DATA sizes, mapping pairs
 * and run list as they stand before the resize), stage once after
 * __ntfs_attr_truncate_vfs succeeds, commit, or abort on any error.
 * The snapshot is read from the live record at begin; the staging
 * reads the live record again after the resize and logs what moved
 * — nothing is reconstructed from a parallel model.
 *
 * Scope, step 1: non-resident $DATA of a regular file only.
 * Compressed and encrypted files are rejected before
 * ntfs_truncate_vfs is reached (ntfs_setattr_size), and a resident
 * $DATA, a $DATA in an extent record (attribute list), or a resize
 * that converts the attribute resident (shrink to zero calls
 * ntfs_attr_make_resident) aborts the transaction and proceeds
 * unjournaled — the resident path needs its own verification (the
 * replay's UpdateResidentValue handles length changes, but the
 * header fields it must also move have not been proven). The
 * parent index entry's duplicated $FILE_NAME IS staged (an
 * UpdateFileNameRoot per $FILE_NAME, sizes/flags from the begin
 * snapshot and current state, times from the entry — the crash
 * tests proved the unjournaled refresh leaves ntfsck failures
 * behind). Extending writes during writeback are also not
 * journaled: they allocate clusters without a user-visible
 * transaction boundary, and journaling them is a separate design
 * problem (see GAPS.md §1.2).
 */

struct ntfs_journal_truncate;
struct ntfs_journal_setattr;
struct ntfs_journal_xattr;
struct ntfs_journal_ea;

/* Begin a truncate transaction, or NULL (0) when there is nothing to
 * journal: no writer, not a regular file, $DATA resident, in an
 * extent, compressed or encrypted. On error the gate was never raised
 * and the lock was never taken; the caller proceeds unjournaled. */
int ntfs_journal_truncate_begin(struct ntfs_volume *vol,
				struct ntfs_inode *ni,
				struct ntfs_journal_truncate **out);

/* Abort: write nothing, lower the WAL gate, release the lock. */
void ntfs_journal_truncate_abort(struct ntfs_journal_truncate *t);

/* Stage the resize's records after __ntfs_attr_truncate_vfs succeeds:
 * Set/ClearBits for the $Bitmap delta (old vs new run list, split at
 * bitmap-page boundaries), UpdateMappingPairs when the pairs changed,
 * SetNewAttributeSizes when the sizes changed, an UpdateResidentValue
 * for the $SI flags when the resize flipped them, and an
 * UpdateFileNameRoot per $FILE_NAME for the parent's duplicated
 * sizes/flags. When the resize spilled $DATA out of the base record
 * (first $MFT extension, round 114 G60) the spill is staged instead:
 * Initialize for each new extent record, DeleteAttribute for the
 * moved attributes, CreateAttribute for the $ATTRIBUTE_LIST, and
 * SetBits for each new record's $MFT:$BITMAP bit. Returns -ENOENT
 * when the $DATA cannot be staged (the resize converted it resident,
 * or it left the base record with no list to explain it); the caller
 * then aborts and proceeds unjournaled — the resize stands, it is
 * just not logged. */
int ntfs_journal_truncate_stage(struct ntfs_journal_truncate *t,
				struct ntfs_inode *ni,
				const struct mft_record *mrec);

/* Commit: append the staged records, the Commit record, a checkpoint
 * and the Forget record; stamp MR_LSN = the last LSN into the file's
 * record; lower the WAL gate; release the lock. The stamp is the
 * transaction's last LSN, as in the other commits.
 *
 * On a log-write failure the transaction stays ACTIVE in the log and
 * the caller must set the volume error flag (NVolSetErrors) and
 * return the error: the in-memory resize stands, but the next
 * mount's replay undoes the partial transaction and restores the old
 * size with the old clusters, which is the correct outcome for a
 * failed truncate. The gate is lowered and the lock released in all
 * cases. */
int ntfs_journal_truncate_commit(struct ntfs_journal_truncate *t,
				 struct ntfs_inode *ni);

/* Join a truncate into an ambient setattr transaction (Phase 3,
 * setattr class): the same snapshot as
 * ntfs_journal_truncate_begin, but the records are staged into the
 * setattr transaction's log transaction (@st), with no lock, no
 * gate, no commit and no stamp of its own — the outer setattr
 * commit owns all of those. The caller drops the carrier with
 * ntfs_journal_truncate_join_free() after a successful stage, or
 * aborts the outer transaction when the stage fails (a resize the
 * log cannot describe must not leave the outer transaction holding
 * the parent's $FILE_NAME with the new sizes — the replay would
 * apply them against the old $DATA and ntfsck would flag the
 * mismatch). */
int ntfs_journal_truncate_begin_in(struct ntfs_journal_setattr *st,
				   struct ntfs_inode *ni,
				   struct ntfs_journal_truncate **out);

/* Drop a joined truncate carrier after its stage (success or
 * failure): frees the snapshots only. The staged records stay in
 * the outer transaction; the log, the gate and the lock are the
 * outer transaction's. */
void ntfs_journal_truncate_join_free(struct ntfs_journal_truncate *t);

/* ---- Setattr (Phase 3, fifth class) -------------------------------------
 *
 * One transaction per ntfs_setattr call, begun in the public
 * ntfs_setattr (core/vfs/api.c) before the FLAGS/CRTIME mutations,
 * threaded explicitly through ntfs_vfs_setattr -> ntfs_setattr_size
 * -> ntfs_truncate_vfs (which joins the truncate transaction into
 * it, above). It stages, in order:
 *
 *   - the truncate's records first, when the size changed (bitmap,
 *     pairs, sizes, $SI flags, parent $FILE_NAME — the truncate
 *     class's own staging, into this transaction);
 *   - an UpdateResidentValue for the $STANDARD_INFORMATION's first
 *     36 bytes (four times + file_attributes), built from in-memory
 *     vi/ni state — old at begin, new at stage — never from the
 *     mapped record, which lags behind the log: a previous committed
 *     transaction's $SI may not have been flushed yet, so a mapped
 *     snapshot's undo would restore the pre-previous state;
 *   - UpdateResidentValue records for $EA_INFORMATION and $EA (whole
 *     values, net effect — the three ntfs_set_ea() calls' intermediate
 *     grows never reach the disk), when both old and new are resident
 *     with unchanged length (a pure $LXMOD replace — the case for all
 *     driver-created files); CreateAttribute records for the pair
 *     when it was absent at begin and present at stage;
 *   - an UpdateFileNameRoot for the parent's $FILE_NAME (times from
 *     the $SI snapshots, old at begin and new at stage — the same
 *     in-memory rule as the $SI record, never from the entry, which
 *     lags behind the log; sizes/flags from the begin snapshot and
 *     current state, the truncate's rule), staged only on change.
 *
 * Round 73 (sweep C12): the live driver used to update $SI on
 * setattr but never the file's own $FILE_NAME times nor the parent
 * index entry times (probed 2026-11-27: a utimens left record 65's
 * $FILE_NAME mtime and the parent's entry at the create time while
 * $SI carried the new one). ntfs_inode_sync_filename now refreshes
 * the file's own $FILE_NAME times from live state at writeback and
 * copies them into the parent entry, and this class stages the
 * parent's dup with the $SI snapshots' times — so a pure-times
 * setattr now stages a $FILE_NAME record (redo new times, undo
 * old), where before it staged none. The file's own $FILE_NAME
 * times are live-writeback-only, like its sizes: a crash between
 * the commit and the record's writeback leaves them stale on disk
 * after replay, while the $SI and the parent entry are replayed
 * correct (pinned by test_setattr_filename_times_journaled).
 * The truncate class keeps the entry's times: it stages no $SI
 * times, so staging new $FILE_NAME times there would disagree
 * with the unjournaled $SI — a follow-up, not this class.
 *
 * Lifetime: begin before the FLAGS/CRTIME mutations (it takes
 * vol->log_txn_lock and raises the WAL gate, and snapshots the $SI
 * bytes, the $DATA sizes and the $EA pair as they stand), stage +
 * commit-or-abort after ntfs_vfs_setattr returns
 * (ntfs_journal_setattr_finish), or abort on any error. Only
 * regular files and directories begin (the create class's scope);
 * symlinks and special files proceed unjournaled. A staging failure
 * (-ENOENT: entry in an $INDEX_ALLOCATION block, $FILE_NAME outside
 * the base record, non-resident $EA, or an $EA value whose length
 * grew — the UpdateResidentValue resize path is unproven here)
 * aborts the transaction and the setattr proceeds unjournaled. A
 * resize the truncate staging could not describe (its begin or
 * stage failed) marks the transaction unjournaled for the same
 * reason: the outer transaction must never commit the parent's
 * $FILE_NAME with the new sizes while the $DATA resize itself is
 * unlogged. A no-op setattr (nothing staged) aborts instead of
 * committing — no log churn.
 *
 * The commit stamps MR_LSN = the last LSN into the file's record
 * only, as in truncate: the parent's $FILE_NAME redo is idempotent
 * and replays, which the truncate tests pin.
 *
 * The EA handler's flags path (round 60, sweep B6) reuses this
 * carrier: `ntfs_setxattr` on system.ntfs_attrib /
 * system.ntfs_dos_attrib begins one here, snapshots the $DATA
 * attribute with ntfs_journal_setattr_snapshot_data, and finishes
 * it after the flags mutation. The $DATA step exists because the
 * sparse/compressed conversion rewrites the $DATA attribute header
 * (flags bits, compressed_size field, record layout) — see
 * docs/B6-EA-FLAGS-DESIGN.md. The plain setattr path never takes
 * the snapshot, so its stage is unchanged.
 */

/* Begin a setattr transaction, or NULL (0) when there is nothing to
 * journal: no writer, not a regular file or directory. On error the
 * gate was never raised and the lock was never taken; the caller
 * proceeds unjournaled. */
int ntfs_journal_setattr_begin(struct ntfs_volume *vol,
			       struct ntfs_inode *ni,
			       struct ntfs_journal_setattr **out);

/* Abort: write nothing, lower the WAL gate, release the lock. */
void ntfs_journal_setattr_abort(struct ntfs_journal_setattr *st);

/* Snapshot the unnamed $DATA attribute's bytes and record offset as
 * they stand at begin, for the EA handler's flags path (round 60,
 * sweep B6): the sparse/compressed conversion rewrites the $DATA
 * header, and the finish stages the change as DeleteAttribute +
 * CreateAttribute when the bytes differ. Directories have no $DATA:
 * returns 0 with nothing snapshotted. A regular file with no $DATA
 * in its base record (attribute list, $DATA in an extent) returns
 * -ENOENT: the caller must abort the transaction, not commit a
 * $SI without its $DATA. Call after begin, before the mutation. */
int ntfs_journal_setattr_snapshot_data(struct ntfs_journal_setattr *st,
				       struct ntfs_inode *ni);

/* Mark the transaction unjournaled because the joined truncate's
 * begin or stage failed: the resize stands, unlogged, so the outer
 * transaction must not commit either (see above). The finish
 * aborts on this flag. */
void ntfs_journal_setattr_mark_truncate_unjournaled(
	struct ntfs_journal_setattr *st);

/* Round 205: record on the outer transaction that the joined
 * truncate staged an $MFT extension before its stage failed, so
 * the outer abort can mark the extension unjournaled. Called by
 * ntfs_truncate_vfs from out_abort, before it drops the carrier. */
void ntfs_journal_setattr_note_truncate_ext_staged(
	struct ntfs_journal_setattr *st,
	struct ntfs_journal_truncate *t);

/* Stage the $SI, $EA and $FILE_NAME records after ntfs_vfs_setattr
 * returned, then commit — or abort when the stage fails, when the
 * truncate was marked unjournaled, or when nothing was staged.
 * @mrec is the file's mapped record. Returns the commit error (the
 * caller must set the volume error flag), or 0 when the transaction
 * was committed or aborted unjournaled. When @aborted_out is
 * non-NULL it is set true iff the transaction aborted (round
 * 236: the setattr op-end force-write gate needs to know the
 * resize stands unjournaled). */
int ntfs_journal_setattr_finish(struct ntfs_journal_setattr *st,
				struct ntfs_inode *ni,
				const struct mft_record *mrec,
				bool *aborted_out);

/* The $Secure half of a journaled chmod (Phase 3, §2.2 commit D):
 * allocate the rewritten SD in $Secure and point the file's $SI at
 * it, recording everything the finish needs to stage (old/new id
 * and hash, which index entries were inserted, the $SDS snapshot
 * and old runlist). Called from ntfs_setattr after ntfs_vfs_setattr
 * returns and before the finish block takes the file's mrec_lock.
 * Every failure fails open and returns 0 with nothing recorded, so
 * the finish stages no $Secure records; a staging failure inside
 * the finish aborts the whole transaction instead. Never fails the
 * setattr. */
int ntfs_journal_setattr_sd_alloc(struct ntfs_journal_setattr *st,
				  struct ntfs_inode *ni,
				  unsigned int mode, bool is_dir);

/* ---- Xattr (Phase 3, sixth class) ---------------------------------------
 *
 * One transaction per ntfs_setxattr / ntfs_removexattr call (the ADS
 * named-$DATA path in core/vfs/api.c — the path FSKit calls; the $EA
 * path in core/ntfs/ea.c is the separate EA class). Begun in api.c
 * after inode_lock(vi) and before the mutation, staged + committed
 * after the op returns (ntfs_journal_xattr_finish), or aborted on
 * any error. It stages, in order:
 *
 *   - an UpdateResidentValue for the $STANDARD_INFORMATION's first
 *     36 bytes (four times + file_attributes), built from in-memory
 *     vi/ni state — the setxattr success path only bumps ctime;
 *   - the ADS itself, net effect: CreateAttribute when it was
 *     absent at begin and present at stage (plus SetBits for the
 *     clusters a non-resident create allocated); DeleteAttribute
 *     when it was present at begin and absent at stage (plus
 *     ClearBits for the freed clusters); one UpdateResidentValue,
 *     whole value, when it stayed resident (any length — the
 *     replay's length-change path, left unproven by the setattr
 *     class, is what this proves); DeleteAttribute + CreateAttribute
 *     plus the bitmap delta when it flipped resident/non-resident
 *     either way; sizes + mapping pairs + bitmap delta when it
 *     stayed non-resident (the truncate machinery, named).
 *
 * The value bytes of a non-resident ADS live in clusters — data,
 * never journaled; only the sizes, pairs and bitmap are. A crash
 * after the commit but before the pagecache flush leaves the ADS
 * with new sizes and stale value bytes: the same as a regular file
 * write crash, metadata consistent and ntfsck clean. A resident
 * value IS the record bytes, so it is journaled whole and comes
 * back all-old or all-new.
 *
 * Lifetime: begin snapshots the $SI bytes and the ADS (a copy of the
 * whole attribute record plus its decoded runlist when non-resident)
 * as they stand. Only regular files and directories begin; an
 * attribute list, a compressed/encrypted ADS, a moved ADS, or
 * undecodable pairs aborts the transaction and the op proceeds
 * unjournaled. A no-op (nothing staged) aborts instead of
 * committing — no log churn. The commit stamps MR_LSN into the
 * file's record only. No $FILE_NAME record is staged: ADS sizes are
 * not in the parent's dup, and the live driver never updates
 * $FILE_NAME times on setattr/xattr.
 */

/* Begin an xattr transaction, or NULL (0) when there is nothing to
 * journal: no writer, not a regular file or directory, attribute
 * list. @uname/@ulen name the ADS (UTF-16, as xattr_uname builds
 * it). On error the gate was never raised and the lock was never
 * taken; the caller proceeds unjournaled. */
int ntfs_journal_xattr_begin(struct ntfs_volume *vol,
			     struct ntfs_inode *ni,
			     const __le16 *uname, u8 ulen,
			     struct ntfs_journal_xattr **out);

/* Abort: write nothing, lower the WAL gate, release the lock. */
void ntfs_journal_xattr_abort(struct ntfs_journal_xattr *xt);

/* Stage the $SI and ADS records after the setxattr/removexattr
 * returned, then commit — or abort when the stage fails or when
 * nothing was staged. @mrec is the file's mapped record. Returns
 * the commit error (the caller must set the volume error flag), or
 * 0 when the transaction was committed or aborted unjournaled.
 * When @aborted_out is non-NULL it reports whether the finish
 * aborted (the op stands unjournaled), the setattr class's shape
 * (round 236); the removexattr (round 237) and setxattr
 * (round 238) carriers' op-end force-write gates read it. */
int ntfs_journal_xattr_finish(struct ntfs_journal_xattr *xt,
			      struct ntfs_inode *ni,
			      const struct mft_record *mrec,
			      bool *aborted_out);

/* ---- EA (Phase 3, eighth class) -----------------------------------------
 *
 * One transaction per VFS xattr-handler set on the $EA path
 * (ntfs_setxattr in core/ntfs/ea.c — the handler the tests drive
 * and the path a VFS setxattr takes; the public ntfs_setxattr in
 * api.c stores xattrs as ADS and is the xattr class). The hook is
 * in the handler, NOT inside ntfs_set_ea itself: ntfs_set_ea is
 * also called from inside ambient transactions — the create
 * transaction stages $LXUID/$LXGID/$LXMOD via
 * ntfs_journal_create_ea, the setattr transaction via
 * stage_setattr_ea — and a begin inside it would nest the WAL gate
 * and the log_txn_lock. The handler's flags path
 * (system.ntfs_attrib / system.ntfs_dos_attrib, via
 * ntfs_new_attr_flags) is NOT journaled here: it changes $SI flags
 * only, no $EA, and belongs to the setattr class's domain.
 *
 * ACL: CONFIG_NTFS_FS_POSIX_ACL is not defined in this port — no
 * ntfs_set_acl / ntfs_init_acl symbols in the archive — so
 * ntfs_set_acl_ex (which also writes $EA, via ntfs_set_ea) is
 * compiled out and there is no ACL hook. When §2.2 enables ACLs,
 * its sets will need the same treatment (they call ntfs_set_ea
 * directly, not the handler).
 *
 * It stages, in order:
 *
 *   - an UpdateResidentValue for the $STANDARD_INFORMATION's first
 *     36 bytes (four times + file_attributes), built from in-memory
 *     vi/ni state — the handler's success path only bumps ctime,
 *     and ntfs_set_ea sets/clears the HasEA flag in ni->flags.
 *     The $SI snapshot is built from in-memory state at begin
 *     (the setattr form): the mapped record lags behind the log,
 *     so a mapped-record snapshot would restore the pre-previous
 *     state on undo. The xattr class snapshots $SI from the mapped
 *     record instead — a latent one-step-too-far undo on $SI
 *     ctime/flags when two xattr transactions run without a sync
 *     between them; a follow-up, not this class.
 *   - the $EA_INFORMATION + $EA pair, net effect: CreateAttribute
 *     ×2 ($EA_INFORMATION first) when absent at begin and present
 *     at stage; DeleteAttribute ×2 ($EA first, the live removal
 *     order) when present at begin and absent at stage — the last
 *     entry's removal tears the pair down; one
 *     UpdateResidentValue, whole value, for each that stayed
 *     present and changed, any length (the replay's length-change
 *     path, proven by the xattr class). A half-pair at either end,
 *     a non-resident $EA or $EA_INFORMATION at either end, or an
 *     attribute that moved (offset or value offset changed)
 *     aborts the transaction and the op proceeds unjournaled.
 *
 * Lifetime: begin snapshots the $SI bytes (in-memory state) and
 * whole-record copies of $EA_INFORMATION and $EA plus their
 * offsets and presence, from the mapped base record, before
 * raising the WAL gate. Only regular files and directories begin;
 * an attribute list aborts to unjournaled (begin cannot tell
 * "absent" from "in an extent"). A file in the volume root is
 * journalable (only its own record is touched), and so is the root
 * directory itself — it is the only inode a driver-made volume
 * guarantees has no $EA pair (ntfs_create writes the three $LX*
 * entries into every file it makes), so the root is where the
 * create/teardown cases are tested. A no-op (nothing staged)
 * aborts instead of committing — no log churn. The commit stamps
 * MR_LSN into the file's record only. No $FILE_NAME record is
 * staged: EA sizes are not in the parent's dup, and the live
 * driver's $FILE_NAME times refresh (round 73, sweep C12) reaches
 * the parent entry only at writeback — the crash window for an
 * xattr-driven ctime change is still unjournaled here, a
 * follow-up, not this class.
 *
 * Crash contract: before commit → undo (old EA pair, old $SI);
 * after commit → redo (new pair, new $SI); second replay no-op.
 * The $EA value is resident, so it redoes whole — all-old or
 * all-new, never a half-written stream.
 */

/* Begin an EA transaction, or NULL (0) when there is nothing to
 * journal: no writer, not a regular file or directory, attribute
 * list. On error the gate was never raised and the lock was never
 * taken; the caller proceeds unjournaled. */
int ntfs_journal_ea_begin(struct ntfs_volume *vol,
			  struct ntfs_inode *ni,
			  struct ntfs_journal_ea **out);

/* Abort: write nothing, lower the WAL gate, release the lock. */
void ntfs_journal_ea_abort(struct ntfs_journal_ea *et);

/* Stage the $SI and $EA pair records after ntfs_set_ea returned,
 * then commit — or abort when the stage fails or when nothing was
 * staged. @mrec is the file's mapped record. Returns the commit
 * error (the caller must set the volume error flag), or 0 when the
 * transaction was committed or aborted unjournaled. When
 * @aborted_out is non-NULL it reports whether the finish aborted
 * (round 239: the EA handler's op-end force-write gate needs to
 * know whether a successful set stands unjournaled). */
int ntfs_journal_ea_finish(struct ntfs_journal_ea *et,
			   struct ntfs_inode *ni,
			   const struct mft_record *mrec,
			   bool *aborted_out);

/* ---- compressed-write (Phase 3) -------------------------------------- */
/*
 * One transaction per do_write() call on a compressed file's $DATA.
 * The write itself is not journaled — file data never is — but the
 * metadata it moves is: every compression block the write rewrites
 * allocates fresh clusters, writes the new compressed bytes there,
 * and only then punches the old clusters (the upstream eb67671cd814
 * order, ported in round 8), so one write changes the $Bitmap, the
 * mapping pairs, the sizes (allocated, data, initialized, compressed
 * total), the $SI times and the parent's $FILE_NAME dup, all at once.
 * The transaction stages that net effect: $Bitmap delta first (set
 * difference of the old and new run lists), then UpdateMappingPairs,
 * then SetNewAttributeSizes, then the $SI 36 bytes, then the parent's
 * $FILE_NAME — the truncate class's order, for the same reason: the
 * pairs must name the runs before the sizes that count them, and the
 * bitmap must agree with both.
 *
 * The hook is in do_write(), at the top of the compressed branch:
 * begin before the expand (the expand itself grows the sizes and
 * the run list, and the WAL gate must be up before it runs), stage
 * + commit in the done block after the mtime bump (the $SI record
 * carries the new times). A stage failure aborts and the write
 * stands unjournaled; a commit failure marks the volume and the
 * next mount's replay undoes the partial transaction.
 *
 * Scope, by design: the file must already be non-resident when the
 * write begins. A file that starts resident converts inside the
 * write (ntfs_attr_expand -> ntfs_attr_make_non_resident): the
 * attribute changes shape — resident value bytes become a
 * non-resident header plus runs, and every following attribute
 * shifts — which the log's ops cannot describe without new
 * machinery, so the conversion write proceeds unjournaled, exactly
 * as a resident truncate does in the truncate class. A resident
 * write that stays resident never begins either: plain data writes
 * are no class's business. Attribute inodes (NInoAttr) never begin:
 * ADS writes are the xattr class's domain.
 *
 * Crash contract: before commit → undo restores the old pairs,
 * sizes, bitmap and $SI, and the old clusters still hold the old
 * block bytes (the punch frees bitmap bits, it does not erase), so
 * the file reads back all-old; after commit → redo applies the new
 * pairs, sizes and bitmap, and the new clusters already hold the
 * new bytes (written before the punch, before the commit), so the
 * file reads back all-new; a second replay is a no-op. A crash
 * between the commit and the parent's $FILE_NAME writeback still
 * replays the dup record, so the parent agrees either way.
 */
struct ntfs_journal_cwrite;

/* Begin a compressed-write transaction, or NULL (0) when there is
 * nothing to journal: no writer, not a regular file, resident $DATA,
 * attribute list, attribute inode, encrypted, or not compressed. On
 * error the gate was never raised and the lock was never taken; the
 * caller proceeds unjournaled. */
int ntfs_journal_cwrite_begin(struct ntfs_volume *vol,
			      struct ntfs_inode *ni,
			      struct ntfs_journal_cwrite **out);

/* Abort: write nothing, lower the WAL gate, release the lock. */
void ntfs_journal_cwrite_abort(struct ntfs_journal_cwrite *t);

/* Stage the write's net effect after ntfs_compress_write returned
 * and the mtime bump ran, then commit — or abort when the stage
 * fails or when nothing was staged. @mrec is the file's mapped
 * record. Returns the commit error (the caller must set the volume
 * error flag), or 0 when the transaction was committed or aborted
 * unjournaled. */
int ntfs_journal_cwrite_finish(struct ntfs_journal_cwrite *t,
			       struct ntfs_inode *ni,
			       const struct mft_record *mrec);

/* ---- Flush notification (Phase 4 step 2) ------------------------------ */

/* Retire the dirty pages whose clusters in [@byte_off, @byte_off + @len)
 * in @attr_ni just reached the volume: queues those clusters for
 * deferred retirement (round 283) — the DeleteDirtyClusters record,
 * one device barrier before it and the slot zeroing happen at the
 * next checkpoint. The caller has just written those bytes
 * synchronously and still holds the folio lock. Best-effort and
 * silent: nothing when journaling is inactive, when a cluster has no
 * LCN (a hole past the attribute's allocation), or when a queue-full
 * flush is refused; a notification for ranges matching no entry
 * queues nothing. Takes only the writer lock, never log_txn_lock.
 * Callers: ntfs_write_mft_block (per written MFT record, only when
 * no record overlapping its clusters is still dirty),
 * write_mft_record_nolock (the inode path, at done:), ntfs_write_folio
 * (non-resident AT_BITMAP / AT_INDEX_ALLOCATION folios, and
 * $Bitmap:$DATA). File data folios never notify. */
/* Flush queued retirements (round 283): the sync path calls this
 * after its own device flush, so a sync remains a retirement
 * point without a second barrier. Returns 0 when journaling is
 * inactive, read-only or shut down. Defined in journal.c. */
int ntfs_journal_flush_retirements(struct ntfs_volume *vol);
void ntfs_journal_notify_flushed(struct ntfs_volume *vol,
				 struct ntfs_inode *attr_ni,
				 u64 byte_off, u64 len);

/* Set the checkpoint policy for this mount's writer: how many commits
 * run between checkpoints (docs/JOURNAL-DESIGN.md §4.3). 0 clamps to
 * 1. The driver default is NTFS_LOG_CHECKPOINT_EVERY_DEFAULT; the
 * tests that pin per-commit checkpoint behaviour set it to 1
 * explicitly. Returns -ENODEV when journaling is inactive. */
int ntfs_journal_set_checkpoint_every(struct ntfs_volume *vol, uint32_t n);

/* ---- Abort-undo ledger (round 199, step 1) --------------------------- */

/* Record one allocation the currently open journaled transaction made:
 * an $MFT record (a bit in $MFT:$BITMAP) or a cluster run (bits in the
 * volume $Bitmap). No-ops when no ledger is installed (no journaled
 * transaction open, or the ledger failed to install) or when
 * log_txn_lock is not held (the pointer would be stale). Called from
 * the allocators: ntfs_mft_record_alloc on its success return,
 * ntfs_cluster_alloc on its success path for each run with lcn >= 0.
 * The record functions take no lock of their own: the caller holds
 * the bitmap lock and log_txn_lock (when journaled). */
void ntfs_alloc_ledger_record_mft(struct ntfs_volume *vol, u64 mft_no);
void ntfs_alloc_ledger_record_clusters(struct ntfs_volume *vol, s64 start_lcn,
				       s64 len);

/* Install a fresh ledger for the transaction that just began (called
 * at the end of a carrier's begin, after log_txn_begin succeeded),
 * and end it at the carrier's commit/abort (called while still
 * holding log_txn_lock, before the unlock): end snapshots the ledger
 * to the test hook, frees it and clears the pointer. A ledger that
 * could not be installed (OOM) sets vol->alloc_ledger_failed instead.
 * The joined truncate carrier must NOT call either: the outer setattr
 * transaction owns the ledger. */
void ntfs_alloc_ledger_begin(struct ntfs_volume *vol);
void ntfs_alloc_ledger_end(struct ntfs_volume *vol);

/* Round 202: live entry count of the installed allocation ledger,
 * 0 when no ledger is installed. Declared here; defined in
 * journal.c. */
u32 ntfs_alloc_ledger_count(struct ntfs_volume *vol);

#endif /* NTFS_JOURNAL_H */
