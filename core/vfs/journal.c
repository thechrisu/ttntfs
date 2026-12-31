/* SPDX-License-Identifier: GPL-2.0 */
/*
 * journal.c - journal glue for file creation (docs/JOURNAL-DESIGN.md Phase 2).
 *
 * The transaction API stages records; this layer snapshots each
 * sub-mutation out of the mapped MFT records as __ntfs_create makes it.
 * Every snapshot is read from the live record at the moment the
 * sub-mutation lands, so the logged bytes are the bytes the driver
 * actually wrote — nothing is reconstructed from a parallel model.
 *
 * Two deliberate divergences from the live bytes, both documented where
 * they happen:
 *
 *   - the $FILE_NAME CreateAttribute copy carries
 *     RESIDENT_ATTR_IS_INDEXED. The live record carries it too
 *     (attrib.c sets it for every AT_FILE_NAME it adds), so the
 *     copy is identical here; the flag is set explicitly anyway
 *     because the replay's link-count bump keys on it — without
 *     it a replayed create would land with link_count 0. The
 *     unlink's DeleteAttribute relies on the same flag: the
 *     replay decrements the link count when it removes an
 *     INDEXED $FILE_NAME, so no separate record carries the
 *     count.
 *   - $EA is logged net: $EA_INFORMATION + $EA with their final values,
 *     one CreateAttribute each. The three ntfs_set_ea() calls grow the
 *     $EA value twice in memory; those intermediate grows never reach
 *     the disk (the flush happens after commit), so the redo lands the
 *     same final state with fewer records.
 *
 * The parent directory's $STANDARD_INFORMATION mtime is NOT logged:
 * __ntfs_create only marks the directory inode dirty (mark_inode_dirty)
 * and the new mtime reaches the mapped record later, in the inode
 * writeback — outside this transaction's window. That update is
 * unjournaled until the setattr class lands in Phase 3; the record
 * still flushes, with the new mtime, after the commit. It is a benign
 * divergence (mtime only), recorded in GAPS.md §1.2, not a hole: the
 * WAL gate holds the directory record until the commit is durable, so
 * the mtime can never reach the disk ahead of the index entry.
 */

#include "ntfs.h"
#include "attrib.h"
#include "dir.h"
#include "index.h"
#include "collate.h"
#include "mft.h"
#include "reparse.h"
#include "security.h"
#include "time.h"
#include "journal.h"
#include "../ntfs/runlist.h"
#include "../logfile/ntfs_logfile.h"
#include "../logfile/logfile_layout.h"

struct mft_attr_snapshot {
	u64 alloc, valid, data, total;
	u64 mft_no;		/* MFT record holding this segment */
	u64 lowest_vcn;		/* segment's lowest VCN (0 = first) */
	u16 attr_off;		/* attribute offset in its record */
	u16 pairs_off;		/* mapping-pairs offset within the attribute */
	u16 pairs_len;		/* mapping-pairs byte length */
	u16 flags;		/* attribute flags (ATTR_IS_SPARSE et al) */
	u16 name_off;		/* name offset within the attribute */
	u8 *pairs;		/* kmalloc'd copy of the pairs */
};

#define NTFS_JOURNAL_MAX_MFT_SEGS 8

/*
 * $MFT's $ATTRIBUTE_LIST as it stood at begin (round 67, F27): the
 * list growth itself must be journaled, or a crash with no sync
 * between the extension and the crash leaves the on-disk list
 * shorter than the log's record offsets and the replay refuses the
 * $MFT sizes records. Resident: the value bytes. Non-resident: the
 * data bytes (from the $MFT inode's in-memory list) plus the
 * sizes/pairs snapshots. Absent: present == false (the list is
 * created by the first $MFT extent). Allocated at begin, freed in
 * free_mft_snapshots (all paths).
 */
struct mft_list_snapshot {
	bool present;
	bool non_resident;
	u16 attr_off;	/* the list attribute's roff in record 0 */
	u16 seq;		/* record 0's sequence number at begin */
	u32 attr_len;	/* the attribute's total length at begin */
	u8 *val;		/* resident value bytes, or non-resident data bytes */
	u32 val_len;
	u8 *attr;	/* full resident attribute bytes at begin
			 * (the conversion's DeleteAttribute undo
			 * payload when no resident growth was
			 * staged in this transaction) */
	u8 *grown_attr;	/* full resident attribute bytes as of the
			 * last resident growth staged in this
			 * transaction (the conversion's
			 * DeleteAttribute undo payload then — the
			 * undo must restore the pre-conversion
			 * bytes, and an earlier growth record's
			 * undo needs the grown layout, so the
			 * snapshot bytes alone would make the
			 * sizes undo refuse; NULL when no growth
			 * was staged) */
	u32 grown_attr_len;
	struct mft_attr_snapshot segs[NTFS_JOURNAL_MAX_MFT_SEGS];
	int n_segs;
};

/* §7 (G56) test hooks: the last aborted create transaction's
 * staged $MFT-extension record count, and how many times a
 * create begin forced the $MFT layout to disk because
 * mft_ext_unjournaled was set. Test-only, no behaviour change.
 * Defined here; declared in core/vfs/vfs.h. */
unsigned long ntfs_test_s7_last_abort_nstaged = 0;
unsigned long ntfs_test_s7_begin_syncs = 0;

/* Round 195 test hook: the return value of stage_ea_mft_extension
 * for the last EA finish (0 = staged or nothing to stage, else the
 * abort -errno — -EAGAIN when the $MFT growth check fires). Set on
 * every EA finish, so a test reads its own op's outcome. Test-only,
 * no behaviour change. Defined here; declared in core/vfs/vfs.h. */
int ntfs_test_ea_mft_ext_err = 0;

/* Round 202 test hook: the return value of
 * stage_xattr_mft_extension for the last xattr finish (0 = staged
 * or nothing to stage, else the abort -errno — -EAGAIN when the
 * $MFT growth check fires). The EA hook's shape, round 195. Set
 * on every xattr finish, so a test reads its own op's outcome.
 * Test-only, no behaviour change. Defined here; declared in
 * core/vfs/vfs.h. */
int ntfs_test_xattr_mft_ext_err = 0;

/* Round 204 test hook: the return value of
 * stage_cwrite_mft_extension for the last cwrite finish (0 = staged
 * or nothing to stage, else the abort -errno — -EAGAIN when the
 * $MFT growth check fires). The EA/xattr hooks' shape, rounds
 * 195/202, recorded in stage_cwrite_spill just after the call. Set
 * on every cwrite finish that reaches the spill path, so a test
 * reads its own op's outcome. Test-only, no behaviour change.
 * Defined here; declared in core/vfs/vfs.h. */
int ntfs_test_cwrite_mft_ext_err = 0;

/* Round 205 test hook: the return value of
 * stage_truncate_mft_extension for the last truncate stage (0 =
 * staged or nothing to stage, else the abort -errno — -EAGAIN when
 * the $MFT growth check fires). The EA/xattr/cwrite hooks' shape,
 * rounds 195/202/204, recorded in stage_truncate_spill just after
 * the call. Set on every truncate stage that reaches the spill
 * path, so a test reads its own op's outcome. Test-only, no
 * behaviour change. Defined here; declared in core/vfs/vfs.h. */
int ntfs_test_truncate_mft_ext_err = 0;

/* Round 288 test hook: when set, ntfs_journal_setattr_finish fails
 * its stage step, aborting the transaction after the mutation (and
 * after any $Secure SD allocation) has already happened live — the
 * abort-after-SD-alloc shape no existing trigger reaches (a failed
 * mutation skips the SD allocation entirely). Test-only, no
 * behaviour change when unset. */
int ntfs_test_fail_setattr_stage = 0;

/* Round 145: bounds for the generalised split staging. The
 * ancestor chain a split can cascade through is bounded by the
 * lookup's own parent stack (MAX_PARENT_VCN, 32); the new blocks
 * by one per split level plus a possible evac block. A deeper
 * cascade aborts the snapshot/staging (safe, unjournaled) rather
 * than overflowing. In practice the chain is far shorter: 4 KiB
 * blocks and >=84-byte entries give branching >= 8, so depth 32
 * needs more files than any volume holds. */
#define R145_MAX_ANC 32
#define R145_MAX_NEW (R145_MAX_ANC + 2)
#define R145_MAX_LVL (R145_MAX_ANC + 1)
#define R145_MAX_STAMP 80

/* Round 265 (R261 phase 1a): the index snapshot state create's
 * snapshot-diff staging diffs against, extracted from the create
 * carrier so rename can embed the same state in the unlink carrier
 * (phase 1). Field-for-field the create carrier's former
 * snap_root, snap_spill and snap_split fields plus its IB_LSN stamp
 * list; no field added, dropped or reordered in meaning. Embedded
 * in both carriers; initialised by init_index_snap and freed by
 * free_index_snap at carrier end (kmalloc does not zero). */
struct ntfs_index_snap {
	/* Pre-spill $INDEX_ROOT $I30 value (round 63, F23): the parent's
	 * $INDEX_ROOT value bytes as they stood before the add, taken in
	 * __ntfs_create just before ntfs_index_add_filename, only when
	 * the parent has no $INDEX_ALLOCATION. The spill staging uses
	 * the old bytes for the UpdateResidentValue record of the root
	 * shrink. NULL when no snapshot was taken (parent already had
	 * an IA, or the create did not spill). */
	u8 *snap_root;
	u32 snap_root_len;
	bool snap_root_ok;
	/* The record holding the $INDEX_ROOT at snapshot time (round
	 * 138, G66 spill-path follow-up): the root may live in an
	 * extent record (D14 relocation — on foreign volumes the
	 * base record fills with security descriptors/EAs/streams
	 * and the root moves out), and the spill staging must target
	 * that record. It also pins the mid-transaction case: when
	 * the root moves during the spilling create (the D14
	 * residual, filed separately), the staged record cannot
	 * describe the move and the staging aborts. 0 when no
	 * snapshot was taken. */
	u64 snap_root_mft_no;
	/* The directory's $ATTRIBUTE_LIST value at spill-snapshot
	 * time (round 138, G66 spill-path follow-up): the spill
	 * adds the $INDEX_ALLOCATION + $BITMAP to the directory,
	 * and when the directory has a list those two entries must
	 * be journaled too — otherwise the replay restores the
	 * attributes but not the list, and the directory is corrupt
	 * (the $IA unfindable, ntfsck fails, lookup hangs). Copied
	 * from the in-memory list, with the list attribute's sizes
	 * at snapshot (the staging requires the value to still fit
	 * the snapshot's clusters — no realloc). NULL/0/false when
	 * the directory had no list. present + !nonresident means
	 * the list was resident at snapshot: the value update
	 * cannot be staged as a cluster write, so the spill
	 * aborts (follow-up). */
	u8 *snap_spill_dir_list;
	u32 snap_spill_dir_list_len;
	u64 snap_spill_list_alloc;
	u64 snap_spill_list_data;
	u64 snap_spill_list_init;
	bool snap_spill_list_present;
	bool snap_spill_list_nonresident;
	/* Pre-split $INDEX_ALLOCATION state (round 88, G33): the
	 * parent's $INDEX_ROOT value, $INDEX_ALLOCATION pairs+sizes
	 * and target leaf block bytes as they stood before the add,
	 * taken in __ntfs_create just before ntfs_index_add_filename,
	 * only when the parent HAS an $INDEX_ALLOCATION. The split
	 * staging uses them for the root-median, pairs, sizes and
	 * old-block undos. Separate from snap_root* (the spill
	 * snapshot, no-IA case only): the spill gate tests
	 * snap_root_ok, so sharing the fields would mistake a plain
	 * Add to block 0 for a first spill. NULL/0/false when no
	 * snapshot was taken (parent had no IA, or it could not be
	 * described — multi-segment IA, extent-record root/IA). */
	struct mft_attr_snapshot snap_split_ia;
	/* Pre-split $INDEX_ALLOCATION sizes from the FIRST segment
	 * (round 90, G48): the whole-attribute sizes
	 * (allocated/data/initialized) live in the first segment
	 * (lowest_vcn 0 — in the base record before D14
	 * relocation, in an extent record after it; round 147,
	 * S5a); extent segments carry 0. The split staging's
	 * sizes record must target the first segment — staging the
	 * last segment's sizes is a no-op (0 -> 0) that leaves
	 * the replayed $IA short of its pairs, which ntfsck
	 * reports as corruption (highest_vcn past data_size, tail
	 * index entries orphaned). Only alloc/valid/data/total/
	 * mft_no/attr_off are read from this snapshot; its pairs
	 * copy (first segment's, unchanged by the split) is
	 * unused. */
	struct mft_attr_snapshot snap_split_ia_first;
	/* Every $INDEX_ALLOCATION segment's pairs at snapshot
	 * time (round 147, S5b): the validator compares the
	 * whole-attribute map, so a >2-segment $IA needs every
	 * segment's pairs — first+last alone cannot describe the
	 * middle segments. Captured best-effort at step 0 (see
	 * ntfs_journal_snapshot_index_split); nsegs == 0 means
	 * not captured and the validator keeps its 2-segment cap.
	 * Each entry's mft_no/lowest_vcn identify the segment;
	 * pairs is NULL for any entry not captured. */
	struct mft_attr_snapshot snap_split_ia_segs[NTFS_JOURNAL_MAX_MFT_SEGS];
	int snap_split_ia_nsegs;
	u8 *snap_split_root;
	u32 snap_split_root_len;
	u16 snap_split_root_off;
	u64 snap_split_root_mft_no;
	/* The directory base record's full bytes at snapshot time
	 * (round 94, G40a): the Deallocate undo payload for the
	 * root-relocation replacement — restoring the record
	 * byte-identical on rollback. NULL/0 when no snapshot was
	 * taken. */
	u8 *snap_split_base_rec;
	u32 snap_split_base_rec_len;
	/* The last-segment record's full bytes at snapshot time
	 * (round 95, G40b): the Deallocate undo payload if the
	 * last segment is removed mid-transaction (a shrink) —
	 * restoring the record byte-identical on rollback.
	 * Captured only when the last segment lives in an extent
	 * record; when it lives in the base record
	 * snap_split_base_rec already covers it. NULL/0 when no
	 * snapshot was taken, the last segment is in the base
	 * record, or the capture failed (allocation failure) — a
	 * shrink then aborts at stage time. */
	u8 *snap_split_ia_seg_rec;
	u32 snap_split_ia_seg_rec_len;
	/* The directory's $ATTRIBUTE_LIST value at snapshot time
	 * (round 95, G40b): the snapshot segment list is walked
	 * from here, not from the base record — the list is
	 * non-resident once it outgrows the record, and its value
	 * bytes are not in snap_split_base_rec. Copied from the
	 * directory's in-memory list (kept in sync by the
	 * list-maintenance code), the same source the $MFT list
	 * snapshot uses. NULL/0 when the directory had no list
	 * (single segment) or the capture failed. */
	u8 *snap_split_dir_list;
	u32 snap_split_dir_list_len;
	/* The directory's $INDEX_ALLOCATION $BITMAP ($I30) value +
	 * pairs at snapshot time (round 96, G40c): the bitmap's
	 * pre-transaction bytes (the undo payload for the
	 * non-resident bytes record) and, when it is already
	 * non-resident, its mapping pairs (the validator compares
	 * the decoded runs against the live ones — a bitmap whose
	 * data moved to different clusters mid-transaction is a
	 * different shape). Copied from the record when resident,
	 * read via pread through the attribute inode when
	 * non-resident. NULL/0 when the directory had no bitmap
	 * or the capture failed — the split then aborts at stage
	 * time. */
	u8 *snap_split_bmp;
	u32 snap_split_bmp_len;
	bool snap_split_bmp_nonresident;
	u8 *snap_split_bmp_pairs;
	u16 snap_split_bmp_pairs_len;
	u64 snap_split_bmp_lowest_vcn;
	u64 snap_split_bmp_mft_no;
	u8 *snap_split_blk;
	u64 snap_split_blk_vcn;
	/* The split target's ANCESTOR blocks (round 145): the full
	 * chain from the leaf's parent upward. anc[0] is the parent
	 * (parent_vcn[pindex-1]), anc[1] the grandparent, and so on
	 * up to the root's child; anc_vcn[k] is its block vcn.
	 * Replaces the single parent/grandparent snapshots of
	 * rounds 88/92, which could only describe a two-level
	 * cascade. When the parent is the $INDEX_ROOT
	 * (snap_split_parent_is_root) there is no ancestor block
	 * and the root grows. NULL entries when the chain is
	 * shorter than the array. (Round 145 also fixes a leak
	 * the array replaces: the grandparent snapshot was never
	 * freed at txn end, nor initialised at begin.) */
	u8 *snap_split_anc[R145_MAX_ANC];
	u64 snap_split_anc_vcn[R145_MAX_ANC];
	int snap_split_nanc;
	bool snap_split_parent_is_root;
	/* The snapshot lookup's depth (round 92, G49): the leaf
	 * block's level. The parent is parent_vcn[pindex - 1] and
	 * the grandparent parent_vcn[pindex - 2]; pindex 1 means
	 * the parent is the root, pindex 2 the grandparent is. */
	int snap_split_pindex;
	bool snap_split_ok;
	/* Index blocks this transaction touched (round 88, G33 (A)):
	 * (directory mft_no, block vcn) pairs, recorded at stage time
	 * in stage_index_entry_allocation (plain Add: the entry's
	 * block; split: old + new blocks; spill: block 0). The commit
	 * stamps each block's LSN with the transaction's last_lsn, so
	 * the replay skips the Add/block-write records for a block
	 * that was already flushed with them applied. Without the
	 * stamp the live path never writes an index block's LSN (only
	 * MFT records get MR_LSN stamps), so a flushed block has LSN
	 * 0 and the replay re-applies the Add — duplicating the entry
	 * when there is room, or refusing (validation/bounds) when
	 * the block has moved on. At most 2d+2 blocks per create for
	 * a cascade with d new blocks (d old halves, d new blocks,
	 * the grown top level, a possible evac block); d is bounded
	 * by R145_MAX_NEW, so R145_MAX_STAMP leaves room, deduped. */
	struct { u64 mft_no; u64 vcn; u32 block_size; } stamp_ib[R145_MAX_STAMP];
	int n_stamp_ib;
};

/* Round 265 (R261 phase 1a): the carrier-agnostic context the
 * index snapshot/staging functions take. @snap is the embedding
 * carrier's snapshot state (its stamp list included). @snap_data /
 * @n_data are the create carrier's begin-time $MFT $DATA segment
 * snapshot, read only by the r94/r95 validators to prove a record
 * was allocated mid-transaction; a carrier without one passes
 * NULL/0 and those validators fail closed (-ENOENT), as they do
 * today when n_data == 0. @mft_ext_nstaged points at the create
 * carrier's staged-$MFT-extension record count and @restage_mft
 * re-stages $MFT after the add (r94/r95); both NULL on a carrier
 * that cannot describe $MFT growth, and the r94/r95 staging then
 * fails closed before staging anything. */
struct ntfs_index_stage_ctx {
	struct ntfs_volume *vol;
	ntfs_log_txn_t *t;
	struct ntfs_index_snap *snap;
	struct mft_attr_snapshot *snap_data;
	int n_data;
	uint32_t *mft_ext_nstaged;
	int (*restage_mft)(void *arg);
	void *restage_arg;
	/* Round 266 (R261 phase 1): rename stages only a plain
	 * $INDEX_ALLOCATION Add through this context. A spill or a
	 * split is detected from the snapshot exactly as on the
	 * create path, but fails closed (-ENOENT) instead of staging
	 * the spill/split records — phases 2/3. The root fallback
	 * below also fails closed: rename resolves the root itself
	 * (base or extent) before calling here. Round 267 (phase 2):
	 * allow_spill additionally stages the spill shape through
	 * stage_index_spill. Round 268 (phase 3): allow_split
	 * additionally stages the split/cascade/reparent shapes
	 * through stage_index_split; shapes its validators reject
	 * still fail closed. */
	bool plain_only;
	bool allow_spill;
	bool allow_split;
};

struct ntfs_journal_txn {
	struct ntfs_volume *vol;
	ntfs_log_txn_t *t;
	/* $MFT's $DATA and $BITMAP as they stood at begin, before the
	 * allocation. The staging call compares the live records
	 * against these and logs what moved. One snapshot per segment,
	 * in lowest_vcn order (round 55): past the first $MFT extent
	 * $BITMAP lives in an extent record and $DATA's pairs split
	 * across segments, so a single record-0 snapshot cannot
	 * describe them. */
	struct mft_attr_snapshot snap_data[NTFS_JOURNAL_MAX_MFT_SEGS];
	int n_data;
	struct mft_attr_snapshot snap_bmp[NTFS_JOURNAL_MAX_MFT_SEGS];
	int n_bmp;
	bool snap_ok;
	/* $MFT's $ATTRIBUTE_LIST at begin (round 67, F27), and the
	 * list attribute's length change in this transaction (live
	 * minus snapshot, 0 when no list at begin and none created,
	 * negative when the pairs shrink): stage_mft_attr_seg allows
	 * a $DATA/$BITMAP roff shift of exactly this much (D5).
	 * Set by stage_mft_attr_list; 0 until then. */
	struct mft_list_snapshot snap_list;
	int list_len_delta;
	/* $MFT $DATA's length change in record 0 in this transaction
	 * (live minus snapshot, 0 when it did not grow): $BITMAP
	 * follows $DATA, so its roff shifts by the list growth plus
	 * this. Set by stage_mft_attr_seg while staging $DATA (which
	 * runs before $BITMAP); 0 until then. Without it every
	 * extending create aborted at the $BITMAP check — the pairs
	 * growth moved $BITMAP but the check only allowed the list
	 * delta — so extending creates were silently unjournaled
	 * (round 55's test never caught it: its sizes assertion is
	 * satisfied by non-extending creates). */
	int data_len_delta;
	/* $MFT record 0's $FILE_NAME and $BITMAP attribute bytes at
	 * begin (round 189, phase 2): the repack eviction moves them
	 * to an extent record, reassigning their instance numbers in
	 * the target record, so the live bytes cannot serve as a
	 * DeleteAttribute undo payload — the undo must restore the
	 * pre-move bytes, instance included (only the instance
	 * differs: move_to copies the attribute verbatim, then
	 * rewrites instance/next_attr_instance). NULL/0 when the
	 * attribute was not in record 0 at begin (already in an
	 * extent, or absent) — the eviction staging then cannot fire
	 * for it and aborts instead. Allocated at begin, freed in
	 * free_mft_snapshots. */
	u8 *snap_fn_attr;
	u32 snap_fn_attr_len;
	u8 *snap_bmp_attr;
	u32 snap_bmp_attr_len;
	/* The repack extent record (round 189, phase 2): the record
	 * the eviction moved $FILE_NAME/$BITMAP to, when
	 * stage_mft_repack_eviction staged the move. 0 when no
	 * eviction was staged. stage_mft_attr_seg recognises a
	 * segment that moved there (its pairs/sizes are unchanged —
	 * only the location moved, carried by the list Create and
	 * the extent Initialize) and stages nothing for it. */
	u64 mft_repack_extent;
	/* Evicted attributes (round 189, phase 2): snapshot offset
	 * and length of each attribute the repack moved out of
	 * record 0, in snapshot-offset order. stage_mft_attr_seg
	 * subtracts the evicted length before an attribute from the
	 * D5 allowance: $DATA's shift is the list growth minus the
	 * evicted length before it, not the list growth. At most
	 * two entries ($FILE_NAME, $BITMAP — the only attributes a
	 * record-0 repack moves). */
	struct {
		u16 snap_off;
		u16 len;
	} mft_evict[2];
	int n_mft_evict;
	/* $Reparse's MFT record number, when the create staged a $R
	 * index entry there (a symlink): the commit stamps its MR_LSN
	 * too, so the replay skips the $R entry record. 0 when no $R
	 * entry was staged. */
	u64 reparse_mft_no;
	/* Index snapshot state + IB_LSN stamp list (round 265,
	 * R261 phase 1a): see struct ntfs_index_snap. */
	struct ntfs_index_snap idx;
	/* Records staged by ntfs_journal_create_mft_sizes for the
	 * $MFT extension this create performed (round 76): the $MFT
	 * extension records are staged first, so they are the prefix
	 * of the transaction's staged records. 0 when the extension
	 * staging failed or staged nothing. Set only on the success
	 * path of create_mft_sizes; a create that aborts afterwards
	 * commits this prefix (ntfs_log_txn_commit_prefix) instead of
	 * discarding it, so the extension stays described in the log.
	 * Initialized at begin: kmalloc does not zero (round 25). */
	uint32_t mft_ext_nstaged;
	/* The new $MFT $DATA segment's whole-record Initialize has
	 * been staged in this transaction (round 188, phase 1):
	 * create_mft_sizes stages it once, before the list
	 * conversion, and re-stage calls must not stage it again.
	 * Initialized at begin. */
	bool mft_new_seg_staged;
};

/* ---- coordinates ------------------------------------------------------- */

/*
 * Byte offset @byte_off in @attr_ni's runs -> (target_vcn, cluster_off,
 * page_lcn) for a log record. cluster_off is in 512-byte units, always:
 * the log's sector size is 512 whatever the volume's is. The page LCN
 * is the run list's answer for that vcn — the same value the replay's
 * H1 check compares against $MFT's own run list, so a record built
 * from these coordinates passes H1 exactly when the run list agrees
 * with the disk, which is the definition of the record being where
 * the log says it is.
 */
static int attr_coords(struct ntfs_volume *vol, struct ntfs_inode *attr_ni,
		       u64 byte_off, u64 *vcn_out, u16 *cluster_off_out,
		       u64 *page_lcn_out)
{
	u64 vcn = byte_off >> vol->cluster_size_bits;
	u16 cluster_off = (u16)((byte_off & vol->cluster_size_mask) >> 9);
	s64 lcn;

	down_read(&attr_ni->runlist.lock);
	lcn = ntfs_attr_vcn_to_lcn_nolock(attr_ni, (s64)vcn, false);
	up_read(&attr_ni->runlist.lock);
	if (lcn <= LCN_HOLE)
		return -EIO;
	*vcn_out = vcn;
	*cluster_off_out = cluster_off;
	*page_lcn_out = (u64)lcn;
	return 0;
}

static int mft_coords(struct ntfs_volume *vol, u64 mft_no,
		      u64 *vcn_out, u16 *cluster_off_out, u64 *page_lcn_out)
{
	return attr_coords(vol, NTFS_I(vol->mft_ino),
			   mft_no * vol->mft_record_size,
			   vcn_out, cluster_off_out, page_lcn_out);
}

static int bitmap_coords(struct ntfs_volume *vol, u64 bit,
			 u64 *vcn_out, u16 *cluster_off_out, u64 *page_lcn_out)
{
	return attr_coords(vol, NTFS_I(vol->mftbmp_ino), bit >> 3,
			   vcn_out, cluster_off_out, page_lcn_out);
}

/*
 * Coordinates of a CLUSTER bit in the volume $Bitmap ($Bitmap:$DATA,
 * record 6) — not bitmap_coords(), which maps an MFT-RECORD bit in
 * $MFT:$BITMAP (record 0, type 0xB0). The two bitmaps live in different
 * attributes with different run lists: a cluster range staged against
 * $MFT:$BITMAP lands on the $MFT:$BITMAP's own cluster on replay and
 * leaves the freed clusters marked allocated in the real $Bitmap — a
 * leak ntfsck flags after a crash. Only the truncate class stages
 * cluster bits; create/unlink stage MFT-record bits via bitmap_coords().
 */
static int cluster_bitmap_coords(struct ntfs_volume *vol, u64 bit,
				 u64 *vcn_out, u16 *cluster_off_out,
				 u64 *page_lcn_out)
{
	return attr_coords(vol, NTFS_I(vol->lcnbmp_ino), bit >> 3,
			   vcn_out, cluster_off_out, page_lcn_out);
}

/*
 * ntfs_journal_notify_flushed - retire dirty pages whose clusters
 * reached the volume (docs/JOURNAL-DESIGN.md §4.3 step 2).
 *
 * Walks the byte range [@byte_off, @byte_off + @len) in @attr_ni's
 * runs, builds the (lcn, len) ranges and queues them with the
 * writer's deferred retirement (round 283): the
 * DeleteDirtyClusters record, the one device barrier before it
 * and the slot zeroing happen when the queue flushes at the next
 * checkpoint. The caller has just written those bytes
 * synchronously and still holds the folio lock, so the notify
 * can only ever retire changes already on the volume; any later
 * mutation must take the folio lock first and its staging
 * cancels the queued clusters.
 *
 * A vcn with no LCN (a hole — the range runs past the attribute's
 * allocation, e.g. a folio tail beyond initialized_size) is skipped:
 * it was never written, so there is nothing to retire for it. A
 * notification for ranges matching no entry queues nothing, so a
 * stale or duplicate notify is harmless. Retirement itself is
 * best-effort -- an unretired entry only costs log space -- but a
 * FAILED retirement append is not: the append writes a log record,
 * so its failure means a torn log page and a failed writer
 * (lw_append sets w->failed), after which the journal can no longer
 * close cleanly. F25: a failed append is recorded into sb->s_wb_err
 * and NVolErrors (below), so the sync reports it and the volume is
 * left dirty, instead of the sync returning 0 on a volume whose log
 * just tore (round 65 probe: a torn DeleteDirtyClusters page at
 * vbo 20480 during sync left the volume clean).
 *
 * PORT (finding 33): nothing is retired once the volume is read-only
 * or shut down. Retiring eventually appends a DeleteDirtyClusters
 * record to the log, and the unmount of a volume an error took
 * read-only must write
 * nothing but $Volume's record: the record write itself (in
 * ntfs_glue_stop_writes(), before shutdown is set) fires this through
 * ntfs_write_mft_block(), and the append is what the unmount would
 * otherwise add. After the error the log is abandoned, not closed, so
 * the entries stay for the next mount's replay, which handles them.
 */
void ntfs_journal_notify_flushed(struct ntfs_volume *vol,
				 struct ntfs_inode *attr_ni,
				 u64 byte_off, u64 len)
{
	struct ntfs_log_range ranges[8];
	uint32_t nranges = 0;
	u64 vcn, end_vcn;
	/* Round 299: index blocks and attribute lists redo
	 * idempotently onto their newest durable bytes, and one
	 * sync notifies an index block twice (folio writeback,
	 * then the filename sync's synchronous write) — dedupe
	 * the queued retirement instead of flushing the queue
	 * behind a barrier between them. Bitmaps keep the flush
	 * (the SetBits resurrection shape). */
	bool dedupe = attr_ni &&
		(attr_ni->type == AT_INDEX_ALLOCATION ||
		 attr_ni->type == AT_ATTRIBUTE_LIST);

	if (!vol || NVolShutdown(vol) || (vol->sb && sb_rdonly(vol->sb)))
		return;
	if (!vol->log_writer || !attr_ni || !len)
		return;
	if (byte_off + len < byte_off)
		return;
	vcn = byte_off >> vol->cluster_size_bits;
	end_vcn = (byte_off + len + vol->cluster_size - 1) >>
		vol->cluster_size_bits;
	for (; vcn < end_vcn; vcn++) {
		u64 lcn;
		u16 cluster_off;
		u64 v;

		if (attr_coords(vol, attr_ni, vcn << vol->cluster_size_bits,
				&v, &cluster_off, &lcn) != 0)
			continue;
		if (nranges > 0 &&
		    lcn == ranges[nranges - 1].lcn + ranges[nranges - 1].len) {
			ranges[nranges - 1].len++;
			continue;
		}
		if (nranges >= ARRAY_SIZE(ranges)) {
			/* F25: record a failed retirement append (see below). */
			if (ntfs_log_writer_delete_dirty_clusters(
					vol->log_writer, ranges,
					nranges, dedupe) != 0) {
				errseq_set(&vol->sb->s_wb_err, -EIO);
				NVolSetErrors(vol);
			}
			nranges = 0;
		}
		ranges[nranges].lcn = lcn;
		ranges[nranges].len = 1;
		nranges++;
	}
	if (nranges) {
		/* F25: record a failed retirement append (see below). */
		if (ntfs_log_writer_delete_dirty_clusters(vol->log_writer,
						      ranges,
					      nranges, dedupe) != 0) {
			errseq_set(&vol->sb->s_wb_err, -EIO);
			NVolSetErrors(vol);
		}
	}
}

/*
 * ntfs_journal_flush_retirements - flush queued DeleteDirtyClusters
 * retirements (round 283). The sync path calls this after its own
 * writeback and device flush: the barrier is already paid, and a
 * sync must remain a retirement point — after it, replay must not
 * redo records whose pages the sync made durable, or a later
 * unjournaled mutation is torn by their resurrection (the r255b
 * SetBits-after-unjournaled-clear shape). Nothing is retired once
 * read-only or shut down (finding 33, as the notify).
 */
int ntfs_journal_flush_retirements(struct ntfs_volume *vol)
{
	if (!vol || NVolShutdown(vol) || (vol->sb && sb_rdonly(vol->sb)))
		return 0;
	if (!vol->log_writer)
		return 0;
	return ntfs_log_writer_flush_retirements(vol->log_writer, true);
}

/*
 * ntfs_journal_set_checkpoint_every - set the checkpoint policy for
 * this mount's writer (docs/JOURNAL-DESIGN.md §4.3): how many commits
 * run between checkpoints. 0 clamps to 1 (every commit, the Phase 2
 * behaviour). The driver default is NTFS_LOG_CHECKPOINT_EVERY_DEFAULT;
 * the tests that pin per-commit checkpoint behaviour set it to 1
 * explicitly, so they keep observing a checkpoint after each commit
 * whatever the default is. Returns -ENODEV when journaling is
 * inactive on this mount.
 */
int ntfs_journal_set_checkpoint_every(struct ntfs_volume *vol, uint32_t n)
{
	if (!vol || !vol->log_writer)
		return -ENODEV;
	return ntfs_log_writer_set_checkpoint_every(vol->log_writer, n);
}

/*
 * Flush dirty pages when the log is nearly full, so the next
 * checkpoint can advance first_lsn past them and free log space
 * (round 53). A burst of journaled creates fills the log: each
 * transaction logs ~20 records, and the dirty pages they touch
 * ($MFT, $INDEX_ALLOCATION, $Bitmap) pin the oldest live LSN
 * until the background writer flushes them (folios dirty >1000
 * ms) — in a 300 ms burst nothing flushes, the log fills, and
 * creates fail -ENOSPC with clusters still free (test_names_wall:
 * 99 names, 301 clusters free; the timing probe: 953 files on a
 * 2 MiB log, ~99% of the log live).
 *
 * Called at transaction begin, holding log_txn_lock and before the
 * operation dirties anything: every dirty page belongs to a
 * previous committed transaction whose log records are already
 * durable, so flushing them preserves WAL ordering. The checkpoint
 * after the flush recomputes first_lsn; without it the retired
 * entries would not move the log's oldest live page. Best-effort:
 * if the flush or the checkpoint fails, the commit may still fail
 * with -ENOSPC (the pre-existing behaviour). The threshold leaves
 * room for the checkpoint itself and a few transactions; the flush
 * only runs when the log is nearly full, so it costs nothing on
 * ordinary operations.
 *
 * Round 144: the fixed 32-page threshold does NOT leave room for
 * the flush itself once the dirty-page table grows. The sync's
 * flush notifications retire the flushed dirty pages (queued
 * since round 283, appended as DeleteDirtyClusters records by
 * the checkpoint below), and the checkpoint dumps a table whose
 * size
 * grows with that table — on a 1024 MB image the table reached
 * ~800 entries, the retirement burst plus the dump needed ~33
 * pages against 31 free, the retirements of the oldest entries
 * were refused (and each refusal recorded -EIO into s_wb_err
 * under F25, so the sync reported -EIO with no disk error), the
 * checkpoint freed nothing, and every later create failed -ENOSPC
 * with 96% of clusters free. The threshold is therefore the larger
 * of the fixed floor and the writer's flush headroom (checkpoint
 * reserve + retirement records for every live dirty-page entry +
 * margin), so a flush always has room to complete and the log
 * recovers instead of deadlocking.
 */
#define NTFS_LOG_FLUSH_THRESHOLD_PAGES 32

static void ntfs_journal_maybe_flush_log(struct ntfs_volume *vol)
{
	uint32_t free_pages, threshold;

	if (!vol || !vol->log_writer)
		return;
	free_pages = ntfs_log_writer_free_pages(vol->log_writer);
	threshold = ntfs_log_writer_flush_headroom_pages(vol->log_writer);
	if (threshold < NTFS_LOG_FLUSH_THRESHOLD_PAGES)
		threshold = NTFS_LOG_FLUSH_THRESHOLD_PAGES;
	if (free_pages >= threshold)
		return;
	/* sync_filesystem (not ntfs_volume_sync, which takes the
	 * public ntfs_volume_t handle): the internal volume's sb
	 * is the same superblock. Skip on a read-only mount, where
	 * nothing is dirty. */
	if (!sb_rdonly(vol->sb))
		(void)sync_filesystem(vol->sb);
	/*
	 * F25: the checkpoint error used to be discarded here, so a torn
	 * $LogFile page written during a sync-time flush left the volume
	 * clean and the sync returning 0. Record it: the error reaches
	 * sb->s_wb_err, NVolErrors marks the volume, and the outer sync's
	 * check-and-advance reports it (and persists the dirty flag in
	 * the same sync). The checkpoint stays best-effort for the
	 * transaction -- recording does not change control flow: the
	 * commit may still fail -ENOSPC as before. The inner
	 * sync_filesystem above stays discarded for the same reason:
	 * its errors already land in s_wb_err via mapping_set_error,
	 * and the outer sync reports them.
	 */
	{
		int ckpt_err = ntfs_log_writer_checkpoint(vol->log_writer, NULL);

		if (ckpt_err) {
			errseq_set(&vol->sb->s_wb_err, ckpt_err);
			NVolSetErrors(vol);
		}
	}
}

/* ---- record scanning ---------------------------------------------------- */

/*
 * Find (type, name, name_len) in the base record @m. Attributes are
 * inserted in type order, so the caller must scan after the add, not
 * assume an offset. Returns NULL when the attribute is not in the base
 * record (it went to an extent) or the record is corrupt — the caller
 * then aborts the transaction and proceeds unjournaled, never guessing.
 */
static const struct attr_record *find_attr(const struct mft_record *m,
					   __le32 type, const __le16 *name,
					   u8 name_len, u16 *off_out)
{
	u16 off = le16_to_cpu(m->attrs_offset);
	u32 used = le32_to_cpu(m->bytes_in_use);

	while (off + 8 <= used) {
		const struct attr_record *a =
			(const struct attr_record *)((const u8 *)m + off);
		u32 len;

		if (a->type == AT_END)
			break;
		len = le32_to_cpu(a->length);
		if (len < 8 || off + len > used)
			return NULL;
		if (a->type == type && a->name_length == name_len) {
			const __le16 *an = (const __le16 *)((const u8 *)a +
				le16_to_cpu(a->name_offset));

			if (!name_len ||
			    !memcmp(an, name, name_len * sizeof(__le16))) {
				if (off_out)
					*off_out = off;
				return a;
			}
		}
		off += (u16)len;
	}
	return NULL;
}

/* ---- transaction lifetime ---------------------------------------------- */

/*
 * Snapshot one non-resident attribute of the record @m0 (its sizes
 * and its mapping pairs) into @snap. The caller maps the record;
 * this only reads it. The compressed size lives at offset 0x40 and
 * is present only when the attribute is at least 0x48 long
 * (AT_NONRESIDENT_EX_SIZE); shorter attributes carry 0 there.
 * @name/@name_len select a named attribute (the xattr class's ADS);
 * NULL/0 selects the unnamed one (the truncate class's $DATA).
 * @lowest_vcn selects one segment of a multi-segment attribute
 * (the create path's $MFT $DATA/$BITMAP, round 55); (u64)-1 takes
 * the first match, as the single-segment callers need.
 */
static int snapshot_mft_attr(const struct mft_record *m0, __le32 type,
			     const __le16 *name, u8 name_len, u64 lowest_vcn,
			     struct mft_attr_snapshot *snap)
{
	const struct attr_record *a;
	u16 off = 0;
	u32 len;
	u16 pairs_off;

	a = find_attr(m0, type, name, name_len, &off);
	if (!a || !a->non_resident)
		return -ENOENT;
	if (lowest_vcn != (u64)-1 &&
	    le64_to_cpu(a->data.non_resident.lowest_vcn) != lowest_vcn)
		return -ENOENT;
	len = le32_to_cpu(a->length);
	pairs_off = le16_to_cpu(a->data.non_resident.mapping_pairs_offset);
	if (pairs_off >= len)
		return -EIO;
	snap->alloc = le64_to_cpu(a->data.non_resident.allocated_size);
	snap->valid = le64_to_cpu(a->data.non_resident.initialized_size);
	snap->data = le64_to_cpu(a->data.non_resident.data_size);
	/* compressed_size exists only when the mapping pairs start
	 * after it (pairs_off >= 0x48). A short-form attribute — the
	 * $MFT $DATA is one, pairs at 0x40, length exactly 0x48 — has
	 * no such field: offset 0x40 IS the pairs. Reading it as a
	 * size would log the pairs bytes as the total, and the replay
	 * would write them back over the pairs if they changed. */
	snap->total = pairs_off >= 0x48 ?
		le64_to_cpu(a->data.non_resident.compressed_size) : 0;
	snap->attr_off = off;
	snap->pairs_off = pairs_off;
	snap->flags = le16_to_cpu(a->flags);
	snap->name_off = le16_to_cpu(a->name_offset);
	snap->pairs_len = (u16)(len - pairs_off);
	snap->pairs = kmalloc(snap->pairs_len, GFP_NOFS);
	if (!snap->pairs)
		return -ENOMEM;
	memcpy(snap->pairs, (const u8 *)a + pairs_off, snap->pairs_len);
	return 0;
}

static void free_snapshot(struct mft_attr_snapshot *snap)
{
	kfree(snap->pairs);
	snap->pairs = NULL;
}

/* Round 265 (R261 phase 1a): initialise/free the embedded index
 * snapshot state. The field lists are the create carrier's former
 * begin/free lists verbatim, plus snap_split_pindex and the stamp
 * count reset on free (the create begin never initialised pindex
 * and its free never reset either count; both are now
 * deterministic for the unlink carrier, whose snapshot is unused
 * until phase 1 — no staged record changes). */
static void init_index_snap(struct ntfs_index_snap *s)
{
	s->snap_root = NULL;
	s->snap_root_len = 0;
	s->snap_root_ok = false;
	s->snap_root_mft_no = 0;
	s->snap_spill_dir_list = NULL;
	s->snap_spill_dir_list_len = 0;
	s->snap_spill_list_alloc = 0;
	s->snap_spill_list_data = 0;
	s->snap_spill_list_init = 0;
	s->snap_spill_list_present = false;
	s->snap_spill_list_nonresident = false;
	s->snap_split_ia.pairs = NULL;
	s->snap_split_ia_first.pairs = NULL;
	{
		int i;

		for (i = 0; i < NTFS_JOURNAL_MAX_MFT_SEGS; i++)
			s->snap_split_ia_segs[i].pairs = NULL;
	}
	s->snap_split_ia_nsegs = 0;
	s->snap_split_root = NULL;
	s->snap_split_root_len = 0;
	s->snap_split_root_off = 0;
	s->snap_split_root_mft_no = 0;
	s->snap_split_base_rec = NULL;
	s->snap_split_base_rec_len = 0;
	s->snap_split_ia_seg_rec = NULL;
	s->snap_split_ia_seg_rec_len = 0;
	s->snap_split_dir_list = NULL;
	s->snap_split_dir_list_len = 0;
	s->snap_split_bmp = NULL;
	s->snap_split_bmp_len = 0;
	s->snap_split_bmp_nonresident = false;
	s->snap_split_bmp_pairs = NULL;
	s->snap_split_bmp_pairs_len = 0;
	s->snap_split_bmp_lowest_vcn = 0;
	s->snap_split_bmp_mft_no = 0;
	s->snap_split_blk = NULL;
	s->snap_split_blk_vcn = 0;
	{
		int i;

		for (i = 0; i < R145_MAX_ANC; i++) {
			s->snap_split_anc[i] = NULL;
			s->snap_split_anc_vcn[i] = 0;
		}
	}
	s->snap_split_nanc = 0;
	s->snap_split_parent_is_root = false;
	s->snap_split_pindex = 0;
	s->snap_split_ok = false;
	s->n_stamp_ib = 0;
}

static void free_index_snap(struct ntfs_index_snap *s)
{
	int i;

	kfree(s->snap_root);
	s->snap_root = NULL;
	s->snap_root_len = 0;
	s->snap_root_ok = false;
	s->snap_root_mft_no = 0;
	kfree(s->snap_spill_dir_list);
	s->snap_spill_dir_list = NULL;
	s->snap_spill_dir_list_len = 0;
	s->snap_spill_list_alloc = 0;
	s->snap_spill_list_data = 0;
	s->snap_spill_list_init = 0;
	s->snap_spill_list_present = false;
	s->snap_spill_list_nonresident = false;
	free_snapshot(&s->snap_split_ia);
	free_snapshot(&s->snap_split_ia_first);
	for (i = 0; i < NTFS_JOURNAL_MAX_MFT_SEGS; i++)
		free_snapshot(&s->snap_split_ia_segs[i]);
	s->snap_split_ia_nsegs = 0;
	kfree(s->snap_split_root);
	s->snap_split_root = NULL;
	s->snap_split_root_len = 0;
	s->snap_split_root_off = 0;
	s->snap_split_root_mft_no = 0;
	kfree(s->snap_split_base_rec);
	s->snap_split_base_rec = NULL;
	s->snap_split_base_rec_len = 0;
	kfree(s->snap_split_ia_seg_rec);
	s->snap_split_ia_seg_rec = NULL;
	s->snap_split_ia_seg_rec_len = 0;
	kfree(s->snap_split_dir_list);
	s->snap_split_dir_list = NULL;
	s->snap_split_dir_list_len = 0;
	kfree(s->snap_split_bmp);
	s->snap_split_bmp = NULL;
	s->snap_split_bmp_len = 0;
	s->snap_split_bmp_nonresident = false;
	kfree(s->snap_split_bmp_pairs);
	s->snap_split_bmp_pairs = NULL;
	s->snap_split_bmp_pairs_len = 0;
	s->snap_split_bmp_lowest_vcn = 0;
	s->snap_split_bmp_mft_no = 0;
	kfree(s->snap_split_blk);
	s->snap_split_blk = NULL;
	s->snap_split_blk_vcn = 0;
	for (i = 0; i < R145_MAX_ANC; i++) {
		kfree(s->snap_split_anc[i]);
		s->snap_split_anc[i] = NULL;
		s->snap_split_anc_vcn[i] = 0;
	}
	s->snap_split_nanc = 0;
	s->snap_split_parent_is_root = false;
	s->snap_split_ok = false;
	s->snap_split_pindex = 0;
	s->n_stamp_ib = 0;
}

/* Round 265 (R261 phase 1a): build the staging context for the
 * create carrier — the thin wrapper the design calls for. The
 * rename carrier builds its own in phase 1 (snap_data NULL/0,
 * no restage callback: the r94/r95 shapes fail closed there). */
static int create_restage_mft(void *arg)
{
	return ntfs_journal_create_mft_sizes(arg);
}

static void create_index_ctx(struct ntfs_journal_txn *t,
			     struct ntfs_index_stage_ctx *ctx)
{
	ctx->vol = t->vol;
	ctx->t = t->t;
	ctx->snap = &t->idx;
	ctx->snap_data = t->snap_data;
	ctx->n_data = t->n_data;
	ctx->mft_ext_nstaged = &t->mft_ext_nstaged;
	ctx->restage_mft = create_restage_mft;
	ctx->restage_arg = t;
	ctx->plain_only = false;
	ctx->allow_spill = false;
	ctx->allow_split = false;
}

/* Free every per-segment snapshot a create transaction holds. */
static void free_mft_snapshots(struct ntfs_journal_txn *t)
{
	int i;

	for (i = 0; i < t->n_data; i++)
		free_snapshot(&t->snap_data[i]);
	for (i = 0; i < t->n_bmp; i++)
		free_snapshot(&t->snap_bmp[i]);
	t->n_data = t->n_bmp = 0;
	for (i = 0; i < t->snap_list.n_segs; i++)
		free_snapshot(&t->snap_list.segs[i]);
	t->snap_list.n_segs = 0;
	kfree(t->snap_list.val);
	t->snap_list.val = NULL;
	t->snap_list.val_len = 0;
	kfree(t->snap_list.attr);
	t->snap_list.attr = NULL;
	kfree(t->snap_list.grown_attr);
	t->snap_list.grown_attr = NULL;
	t->snap_list.grown_attr_len = 0;
	t->snap_list.present = false;
	kfree(t->snap_fn_attr);
	t->snap_fn_attr = NULL;
	t->snap_fn_attr_len = 0;
	kfree(t->snap_bmp_attr);
	t->snap_bmp_attr = NULL;
	t->snap_bmp_attr_len = 0;
	t->mft_repack_extent = 0;
	t->n_mft_evict = 0;
	free_index_snap(&t->idx);
}

/*
 * Resolve the segments of $MFT's attribute (@type, @name/@name_len):
 * the full MFT reference and lowest VCN of each segment, in
 * lowest_vcn order (the list is sorted by type, name, lowest_vcn).
 * With no $ATTRIBUTE_LIST there is one segment in record 0. With a
 * list, the segments come from the $MFT inode's in-memory copy of it
 * (NInoAttrList), which the list-maintenance code keeps in sync with
 * the on-disk list. Every bound is validated: a corrupt list aborts
 * the transaction to unjournaled rather than staging from a wrong
 * record. Returns the segment count, or a negative errno (-ENOENT
 * when the attribute is not listed at all, -ENOSPC when it has more
 * segments than @max, -EIO on a malformed list).
 */
static int resolve_mft_attr_segs(struct ntfs_volume *vol, __le32 type,
				 const __le16 *name, u8 name_len,
				 u64 *mrefs, u64 *lowest_vcns, int max)
{
	struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
	int n = 0;

	if (!NInoAttrList(mft_ni)) {
		if (max < 1)
			return -ENOSPC;
		mrefs[0] = 0;
		lowest_vcns[0] = 0;
		return 1;
	}
	{
		u8 *al = mft_ni->attr_list;
		u32 size = mft_ni->attr_list_size, p = 0;

		if (!al || size < 26)
			return -EIO;
		while (p + 26 <= size) {
			const struct attr_list_entry *e =
				(const struct attr_list_entry *)(al + p);
			u16 elen = le16_to_cpu(e->length);

			if (elen < 26 || (elen & 7) || p + elen > size)
				return -EIO;
			if (le32_to_cpu(e->type) == le32_to_cpu(type) &&
			    e->name_length == name_len &&
			    (name_len == 0 ||
			     (e->name_offset >= 26 &&
			      e->name_offset + name_len * 2 <= elen &&
			      !memcmp(al + p + e->name_offset, name,
				      name_len * 2)))) {
				if (n >= max)
					return -ENOSPC;
				mrefs[n] = le64_to_cpu(e->mft_reference);
				lowest_vcns[n] = le64_to_cpu(e->lowest_vcn);
				n++;
			}
			p += elen;
		}
	}
	return n ? n : -ENOENT;
}

/*
 * Map the MFT record holding one $MFT-attribute segment: record 0
 * through the $MFT inode, an extent record through
 * map_extent_mft_record. @ni_out receives the inode whose record is
 * mapped (the $MFT inode itself for record 0, the extent inode
 * otherwise). Unmap with unmap_mft_seg_record().
 */
static struct mft_record *map_mft_seg_record(struct ntfs_volume *vol,
					     u64 mref, struct ntfs_inode **ni_out)
{
	if (MREF(mref) == 0) {
		*ni_out = NTFS_I(vol->mft_ino);
		return map_mft_record(*ni_out);
	}
	return map_extent_mft_record(NTFS_I(vol->mft_ino), mref, ni_out);
}

static void unmap_mft_seg_record(struct ntfs_volume *vol, u64 mref,
				 struct ntfs_inode *ni)
{
	if (MREF(mref) == 0)
		unmap_mft_record(NTFS_I(vol->mft_ino));
	else
		unmap_extent_mft_record(ni);
}

/*
 * Snapshot every segment of $MFT's attribute (@type, @name/@name_len)
 * into @snaps (at most @max, in lowest_vcn order). Returns the segment
 * count or a negative errno. Each segment lives in its own record (as
 * the $ATTRIBUTE_LIST assigns it), so snapshot_mft_attr's first-match
 * scan finds the right attribute in that record. A segment that
 * cannot be resolved, mapped or snapshotted fails the whole
 * snapshot: the transaction aborts to unjournaled, as for any
 * undescribable mutation.
 */
static int snapshot_mft_attr_segs(struct ntfs_volume *vol, __le32 type,
				  const __le16 *name, u8 name_len,
				  struct mft_attr_snapshot *snaps, int max)
{
	u64 mrefs[NTFS_JOURNAL_MAX_MFT_SEGS];
	u64 lowest_vcns[NTFS_JOURNAL_MAX_MFT_SEGS];
	int n, i, err = 0;

	n = resolve_mft_attr_segs(vol, type, name, name_len, mrefs,
				  lowest_vcns, max);
	if (n <= 0)
		return n ? n : -ENOENT;
	for (i = 0; i < n; i++) {
		struct ntfs_inode *ni = NULL;
		struct mft_record *m = map_mft_seg_record(vol, mrefs[i], &ni);

		if (IS_ERR(m)) {
			err = PTR_ERR(m);
			break;
		}
		if (MREF(mrefs[i]) != 0 &&
		    le16_to_cpu(m->sequence_number) != MSEQNO(mrefs[i])) {
			unmap_mft_seg_record(vol, mrefs[i], ni);
			err = -EIO;
			break;
		}
		snaps[i].pairs = NULL;
		err = snapshot_mft_attr(m, type, name, name_len,
					lowest_vcns[i], &snaps[i]);
		unmap_mft_seg_record(vol, mrefs[i], ni);
		if (err)
			break;
		snaps[i].mft_no = MREF(mrefs[i]);
		snaps[i].lowest_vcn = lowest_vcns[i];
	}
	if (err) {
		while (i-- > 0)
			free_snapshot(&snaps[i]);
		return err;
	}
	return n;
}


/*
 * Snapshot $MFT's $ATTRIBUTE_LIST at begin (round 67, F27). Returns
 * 0 with @snap filled (present == false when no list exists yet),
 * or a negative errno: the create proceeds unjournaled rather than
 * half-journaled. The resident value is copied from mapped record
 * 0; the non-resident data from the $MFT inode's in-memory list
 * (kept in sync with the record by ntfs_attrlist_update), with the
 * sizes/pairs snapshots via snapshot_mft_attr_segs. Record 0 is
 * mapped only for the value copy and unmapped before the segs
 * snapshot (which maps it again) — the two maps are sequential,
 * never nested. On error the snapshot is left clean (val NULL,
 * n_segs 0, present false) so free_mft_snapshots is a no-op.
 */
/*
 * Snapshot one record-0 attribute's full bytes at begin (round 189,
 * phase 2): the repack eviction moves $FILE_NAME/$BITMAP to an extent
 * record, reassigning their instance numbers, so the live bytes cannot
 * serve as the DeleteAttribute undo payload — the undo must restore
 * the pre-move bytes, instance included. Returns 0 with *buf_out NULL
 * when the attribute is absent from record 0 (not an error: the
 * attribute was already in an extent at begin, or does not exist —
 * the eviction staging then cannot fire for it), or -ENOMEM.
 */
static int snapshot_mft_rec0_attr(struct ntfs_volume *vol, __le32 type,
				  u8 **buf_out, u32 *len_out)
{
	struct ntfs_inode *ni = NULL;
	struct mft_record *m;
	const struct attr_record *a;
	u16 off = 0;
	u32 len;
	u8 *buf;

	*buf_out = NULL;
	*len_out = 0;
	m = map_mft_seg_record(vol, 0, &ni);
	if (IS_ERR(m))
		return PTR_ERR(m);
	a = find_attr(m, type, NULL, 0, &off);
	if (!a) {
		unmap_mft_seg_record(vol, 0, ni);
		return 0;
	}
	len = le32_to_cpu(a->length);
	buf = kmalloc(len, GFP_NOFS);
	if (!buf) {
		unmap_mft_seg_record(vol, 0, ni);
		return -ENOMEM;
	}
	memcpy(buf, a, len);
	*buf_out = buf;
	*len_out = len;
	unmap_mft_seg_record(vol, 0, ni);
	return 0;
}

static int snapshot_mft_list(struct ntfs_volume *vol,
			     struct mft_list_snapshot *snap)
{
	struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
	struct mft_record *m = NULL;
	struct ntfs_inode *ni = NULL;
	const struct attr_record *a;
	u16 off = 0;
	int err = 0;

	memset(snap, 0, sizeof(*snap));
	if (!NInoAttrList(mft_ni))
		return 0;
	m = map_mft_seg_record(vol, 0, &ni);
	if (IS_ERR(m))
		return PTR_ERR(m);
	snap->seq = le16_to_cpu(m->sequence_number);
	a = find_attr(m, AT_ATTRIBUTE_LIST, NULL, 0, &off);
	if (!a) {
		err = -EIO;
		goto out;
	}
	snap->present = true;
	snap->attr_off = off;
	snap->attr_len = le32_to_cpu(a->length);
	if (!a->non_resident) {
		u16 voff = le16_to_cpu(a->data.resident.value_offset);
		u32 vlen = le32_to_cpu(a->data.resident.value_length);

		snap->non_resident = false;
		if (!vlen || voff + vlen > snap->attr_len) {
			err = -EIO;
			goto out;
		}
		snap->val = kmalloc(vlen, GFP_NOFS);
		if (!snap->val) {
			err = -ENOMEM;
			goto out;
		}
		memcpy(snap->val, (const u8 *)a + voff, vlen);
		snap->val_len = vlen;
		/* Round 184: the full resident attribute bytes, for
		 * the conversion's DeleteAttribute undo payload
		 * (the value bytes alone cannot rebuild the
		 * attribute). */
		snap->attr = kmalloc(snap->attr_len, GFP_NOFS);
		if (!snap->attr) {
			err = -ENOMEM;
			goto out;
		}
		memcpy(snap->attr, a, snap->attr_len);
	} else {
		snap->non_resident = true;
		if (!mft_ni->attr_list || mft_ni->attr_list_size < 26) {
			err = -EIO;
			goto out;
		}
		snap->val = kmalloc(mft_ni->attr_list_size, GFP_NOFS);
		if (!snap->val) {
			err = -ENOMEM;
			goto out;
		}
		memcpy(snap->val, mft_ni->attr_list,
		       mft_ni->attr_list_size);
		snap->val_len = mft_ni->attr_list_size;
		/* The list does not list itself (NTFS: the
		 * $ATTRIBUTE_LIST has no entry of its own — its header
		 * always lives in the base record), so the segment
		 * resolver finds no segment for it. Snapshot its
		 * sizes/pairs directly from mapped record 0. */
		snap->segs[0].pairs = NULL;
		err = snapshot_mft_attr(m, AT_ATTRIBUTE_LIST, NULL, 0, 0,
					&snap->segs[0]);
		if (err)
			goto out;
		snap->segs[0].mft_no = 0;
		snap->segs[0].lowest_vcn = 0;
		snap->n_segs = 1;
	}
out:
	unmap_mft_seg_record(vol, 0, ni);
	if (err) {
		kfree(snap->val);
		snap->val = NULL;
		snap->val_len = 0;
		kfree(snap->attr);
		snap->attr = NULL;
		snap->present = false;
		return err;
	}
	return 0;
}


int ntfs_journal_create_begin(struct ntfs_volume *vol, mode_t mode,
			      struct ntfs_journal_txn **out)
{
	struct ntfs_journal_txn *jt;
	int err;

	*out = NULL;
	/* Phase 3 mkdir: directories begin too (their $INDEX_ROOT is
	 * staged in __ntfs_create, next to the $DATA staging for files).
	 * Phase 3 symlink: symlinks begin too (their $REPARSE_POINT,
	 * $R index entry and $SI flags are staged in __ntfs_create,
	 * next to the $DATA/$INDEX_ROOT staging). Phase 3 reparse,
	 * mknod half: device nodes begin too — their $REPARSE_POINT,
	 * $R index entry and $SI flags are staged the same way, in
	 * the device branch of __ntfs_create. Anything else never
	 * begins: a transaction that cannot describe it would abort
	 * anyway. */
	if (!vol->log_writer || (!S_ISREG(mode) && !S_ISDIR(mode) &&
				 !S_ISLNK(mode) && !S_ISBLK(mode) &&
				 !S_ISCHR(mode) && !S_ISSOCK(mode) &&
				 !S_ISFIFO(mode)))
		return 0;
	jt = kmalloc(sizeof(*jt), GFP_NOFS);
	if (!jt)
		return -ENOMEM;
	jt->vol = vol;
	jt->t = NULL;
	jt->n_data = 0;
	jt->n_bmp = 0;
	{
		int i;

		for (i = 0; i < NTFS_JOURNAL_MAX_MFT_SEGS; i++) {
			jt->snap_data[i].pairs = NULL;
			jt->snap_bmp[i].pairs = NULL;
			jt->snap_list.segs[i].pairs = NULL;
		}
	}
	jt->snap_ok = false;
	jt->snap_list.val = NULL;
	jt->snap_list.val_len = 0;
	jt->snap_list.attr = NULL;
	jt->snap_list.grown_attr = NULL;
	jt->snap_list.grown_attr_len = 0;
	jt->snap_list.n_segs = 0;
	jt->snap_list.present = false;
	jt->list_len_delta = 0;
	jt->data_len_delta = 0;
	jt->snap_fn_attr = NULL;
	jt->snap_fn_attr_len = 0;
	jt->snap_bmp_attr = NULL;
	jt->snap_bmp_attr_len = 0;
	jt->mft_repack_extent = 0;
	jt->n_mft_evict = 0;
	jt->reparse_mft_no = 0;
	init_index_snap(&jt->idx);
	jt->mft_ext_nstaged = 0;
	jt->mft_new_seg_staged = false;
	mutex_lock(&vol->log_txn_lock);
	/* Round 76: a previous create aborted after staging an $MFT
	 * extension, so the extension is in memory only — neither
	 * journaled nor on disk. Force the $MFT layout to disk now,
	 * before this transaction snapshots or allocates: without it
	 * this transaction could allocate a record inside undescribed
	 * $MFT space and journal an Initialize the replay cannot
	 * apply. Runs under log_txn_lock (no other journaled create
	 * can use the space first) with no mrec_lock held and no
	 * transaction open (the WAL gate is down), the same placement
	 * as the D7 force-write. Best-effort, as D7 is: a failure
	 * leaves the flag set for the next begin to retry. */
	if (vol->mft_ext_unjournaled) {
		ntfs_test_s7_begin_syncs++;
		ntfs_journal_sync_mft_list_layout(vol);
		vol->mft_ext_unjournaled = false;
	}
	err = ntfs_log_txn_begin(vol->log_writer, &jt->t);
	if (err) {
		mutex_unlock(&vol->log_txn_lock);
		kfree(jt);
		return err;
	}
	/* Flush-on-pressure (round 53): if the log is nearly full,
	 * flush the dirty pages of previous committed transactions
	 * and checkpoint, so this transaction has room to append.
	 * No pages of this transaction exist yet and no mrec_lock
	 * is held, so the flush is WAL-safe. */
	ntfs_journal_maybe_flush_log(vol);
	/*
	 * Snapshot $MFT's $DATA and $BITMAP before the allocation:
	 * ntfs_mft_record_alloc extends $MFT (sizes, and the runs when
	 * the allocation itself grows) and the $MFT bitmap (its sizes
	 * every 8 records), and the log must describe the change from
	 * these values to the post-alloc ones. A snapshot failure is a
	 * begin failure: the create proceeds unjournaled rather than
	 * half-journaled. One snapshot per segment, in lowest_vcn
	 * order (round 55): past the first $MFT extent $BITMAP lives
	 * in an extent record and $DATA's pairs split across segments,
	 * so a record-0-only snapshot cannot describe them. Each
	 * segment's record is mapped only for the copy.
	 */
	{
		int nd = snapshot_mft_attr_segs(vol, AT_DATA, NULL, 0,
						jt->snap_data,
						NTFS_JOURNAL_MAX_MFT_SEGS);

		if (nd < 0)
			err = nd;
		else {
			int nb;

			jt->n_data = nd;
			nb = snapshot_mft_attr_segs(vol, AT_BITMAP, NULL, 0,
						    jt->snap_bmp,
						    NTFS_JOURNAL_MAX_MFT_SEGS);
			if (nb < 0)
				err = nb;
			else
				jt->n_bmp = nb;
		}
	}
	/* Snapshot $MFT's $ATTRIBUTE_LIST too (round 67, F27): the
	 * list growth itself must be journaled, and the snapshot is
	 * what the staging compares against. A snapshot failure is
	 * a begin failure, as for $DATA/$BITMAP. */
	if (!err)
		err = snapshot_mft_list(vol, &jt->snap_list);
	/* Snapshot record 0's $FILE_NAME and $BITMAP bytes too
	 * (round 189, phase 2): the repack eviction's Delete undo
	 * payloads. Absence is fine (the attribute was not in
	 * record 0 at begin); ENOMEM is a begin failure, as for
	 * the other snapshots. */
	if (!err)
		err = snapshot_mft_rec0_attr(vol, AT_FILE_NAME,
					     &jt->snap_fn_attr,
					     &jt->snap_fn_attr_len);
	if (!err)
		err = snapshot_mft_rec0_attr(vol, AT_BITMAP,
					     &jt->snap_bmp_attr,
					     &jt->snap_bmp_attr_len);
	if (err) {
		free_mft_snapshots(jt);
		(void)ntfs_log_txn_abort(jt->t);
		mutex_unlock(&vol->log_txn_lock);
		kfree(jt);
		return err;
	}
	jt->snap_ok = true;
	atomic_inc(&vol->log_txn_open);
	/* Round 199: install the abort-undo ledger for this transaction.
	 * The allocators record into it from here until commit/abort. */
	ntfs_alloc_ledger_begin(vol);
	*out = jt;
	return 0;
}

/* Round 206, abort-undo step 5 (create non-D7 carrier): forward
 * declaration — ntfs_journal_abort_append_comp is defined in the
 * step-3 section below, after this function. */
static bool ntfs_journal_abort_append_comp(struct ntfs_volume *vol,
					   ntfs_log_txn_t *t);

void ntfs_journal_create_abort(struct ntfs_journal_txn *t, bool append_undo)
{
	if (!t)
		return;
	/* §7 (G56) test hook: remember the aborted transaction's
	 * staged $MFT-extension record count. */
	ntfs_test_s7_last_abort_nstaged = t->mft_ext_nstaged;
	/* Round 76: when the create staged an $MFT extension and then
	 * aborted (a later stage site returned -ENOENT, e.g. the index
	 * entry went to an $INDEX_ALLOCATION block), the extension is
	 * in memory only — neither journaled nor on disk. Mark it so
	 * the next journaled create's begin forces the $MFT layout to
	 * disk before snapshotting; without that, a later journaled
	 * create allocating a record inside the extension would
	 * journal an Initialize the replay cannot apply (its $MFT vcn
	 * described nowhere). The flag is set here under log_txn_lock
	 * and cleared in the begin under the same lock. Committing the
	 * extension records instead (a prefix commit) was tried and
	 * abandoned: it fills the log (the F28 fixture ran out of log
	 * space) and its records broke the F27 replay; the force-write
	 * costs no log space and follows the D7 precedent. */
	if (t->mft_ext_nstaged)
		t->vol->mft_ext_unjournaled = true;
	/* Round 206, abort-undo step 5 (create non-D7 carrier):
	 * append the ledger's compensating undo as an ACTIVE
	 * transaction, so the next replay clears the bits this aborted
	 * op set (design §3.1; the EA abort's shape, round 200) — but
	 * only when the op proceeds unjournaled (append_undo). The
	 * ledger is read before it is snapshotted and cleared by
	 * ntfs_alloc_ledger_end below. When the append is skipped (no
	 * ledger, an incomplete or empty ledger, a staging failure, or
	 * a full compensating-tid list) fall back to a plain abort —
	 * today's leak, not a corruption. The compensating transaction
	 * is forgotten by the create op-end force-write
	 * (ntfs_create_force_write) once the layout is durable — the
	 * D7 path's existing layout sync forgets it too (round 201);
	 * until then it stays ACTIVE by design, and replaying it
	 * undoes exactly the bits the aborted op set.
	 *
	 * Round 206, err_out correction: a FAILED create must NOT
	 * append (append_undo == false). The op frees its record
	 * live; appending and forgetting would make replay redo the
	 * staged Initialize/CreateAttribute records and resurrect the
	 * record as an orphan — the directory entry never existed —
	 * and leaving the transaction ACTIVE would let its undo clear
	 * the bit of a record reallocated after the failure, or of
	 * live $MFT growth clusters. The plain abort discards the
	 * staged prefix; the err_out force-write flushes the freed
	 * bit clear and the $MFT layout instead, so the log holds
	 * nothing for the op and replay is a no-op. */
	if (!append_undo || !ntfs_journal_abort_append_comp(t->vol, t->t))
		(void)ntfs_log_txn_abort(t->t);
	/* Round 199: snapshot the ledger to the test hook and clear it. */
	ntfs_alloc_ledger_end(t->vol);
	free_mft_snapshots(t);
	atomic_dec(&t->vol->log_txn_open);
	mutex_unlock(&t->vol->log_txn_lock);
	kfree(t);
}

/* G77 (round 137) test hook: hold / release the WAL gate without
 * opening a log transaction. See vfs.h. */
void ntfs_test_hold_wal_gate(struct ntfs_volume *vol)
{
	atomic_inc(&vol->log_txn_open);
}

void ntfs_test_release_wal_gate(struct ntfs_volume *vol)
{
	atomic_dec(&vol->log_txn_open);
}

/* ---- Abort-undo ledger (round 199, step 1) --------------------------- */

/*
 * The per-transaction allocation ledger: one entry per allocation the
 * currently open journaled transaction made. Installed on the volume
 * by a carrier's begin (after log_txn_begin succeeds), cleared by its
 * commit/abort while still holding log_txn_lock. The allocator hooks
 * (ntfs_mft_record_alloc, ntfs_cluster_alloc) append through the
 * vol-scoped pointer; round 200 builds the compensating undo from
 * the ledger at abort time (ntfs_journal_abort_append_comp).
 *
 * A record is skipped when log_txn_lock is not held: the pointer
 * would be stale (a missed clear) or the allocation ran outside any
 * journaled transaction, and attributing it to a transaction that did
 * not make it would be a wrong undo. Round 200 adds the
 * thread-identity guard (alloc_ledger_owner, recorded at begin):
 * a concurrent unjournaled allocator running while the
 * transaction's owner holds log_txn_lock is a different thread,
 * so its append is ignored. The owner is recorded with
 * pthread_self(), the mrec_lock_owner precedent in
 * core/vfs/inode.c. The test suite is single-threaded, so the
 * ledger is exact there; the guard is the multi-threaded net.
 *
 * Identical (kind, id, len) entries are deduplicated on append: an
 * allocation the allocator reports twice is one allocation.
 */
#define NTFS_ALLOC_LEDGER_INITIAL_CAP	16
#define NTFS_TEST_ALLOC_LEDGER_MAX	64

/* Test snapshot: the ledger of the last transaction ended, copied at
 * end time. Reset by the test before each op; the accessors below are
 * the test's only view (core/ntfs is not on the test's include path,
 * so the entry type stays here). */
static struct ntfs_alloc_entry ntfs_test_alloc_ledger_entries[NTFS_TEST_ALLOC_LEDGER_MAX];
static u32 ntfs_test_alloc_ledger_count;
static bool ntfs_test_alloc_ledger_overflow;
static bool ntfs_test_alloc_ledger_failed;
static bool ntfs_test_alloc_ledger_present;

static void ntfs_alloc_ledger_append(struct ntfs_volume *vol, u8 kind,
				     u64 id, u64 len)
{
	struct ntfs_alloc_ledger *led;
	u32 i;

	if (!vol)
		return;
	if (!mutex_is_locked(&vol->log_txn_lock))
		return;
	/* Round 200: only the ledger owner's thread records. A
	 * concurrent unjournaled allocator holds no journaled
	 * transaction, so its allocations must not land in this
	 * transaction's undo. */
	if (!pthread_equal(vol->alloc_ledger_owner, pthread_self()))
		return;
	led = vol->alloc_ledger;
	if (!led)
		return;
	if (led->failed)
		return;
	for (i = 0; i < led->count; i++) {
		if (led->entries[i].kind == kind &&
		    led->entries[i].id == id &&
		    led->entries[i].len == len)
			return;
	}
	if (led->count == led->cap) {
		struct ntfs_alloc_entry *n;
		u32 ncap = led->cap ? led->cap * 2 :
				NTFS_ALLOC_LEDGER_INITIAL_CAP;

		n = krealloc(led->entries, ncap * sizeof(*n), GFP_NOFS);
		if (!n) {
			led->failed = true;
			return;
		}
		led->entries = n;
		led->cap = ncap;
	}
	led->entries[led->count].kind = kind;
	led->entries[led->count].id = id;
	led->entries[led->count].len = len;
	led->count++;
}

void ntfs_alloc_ledger_record_mft(struct ntfs_volume *vol, u64 mft_no)
{
	ntfs_alloc_ledger_append(vol, NTFS_ALLOC_MFT_RECORD, mft_no, 1);
}

void ntfs_alloc_ledger_record_clusters(struct ntfs_volume *vol, s64 start_lcn,
				       s64 len)
{
	if (start_lcn < 0 || len <= 0)
		return;
	ntfs_alloc_ledger_append(vol, NTFS_ALLOC_CLUSTER_RUN,
				(u64)start_lcn, (u64)len);
}

void ntfs_alloc_ledger_begin(struct ntfs_volume *vol)
{
	struct ntfs_alloc_ledger *led;

	kfree(vol->alloc_ledger);
	vol->alloc_ledger = NULL;
	vol->alloc_ledger_failed = false;
	/* Round 200: this thread owns the ledger until end. */
	vol->alloc_ledger_owner = pthread_self();
	led = kmalloc(sizeof(*led), GFP_NOFS);
	if (!led) {
		vol->alloc_ledger_failed = true;
		return;
	}
	led->entries = NULL;
	led->count = 0;
	led->cap = 0;
	led->failed = false;
	vol->alloc_ledger = led;
}

void ntfs_alloc_ledger_end(struct ntfs_volume *vol)
{
	struct ntfs_alloc_ledger *led = vol->alloc_ledger;
	u32 i;

	ntfs_test_alloc_ledger_count = 0;
	ntfs_test_alloc_ledger_overflow = false;
	ntfs_test_alloc_ledger_failed = vol->alloc_ledger_failed;
	if (led) {
		ntfs_test_alloc_ledger_failed |= led->failed;
		for (i = 0; i < led->count; i++) {
			if (ntfs_test_alloc_ledger_count <
			    NTFS_TEST_ALLOC_LEDGER_MAX)
				ntfs_test_alloc_ledger_entries[
					ntfs_test_alloc_ledger_count++] =
						led->entries[i];
			else
				ntfs_test_alloc_ledger_overflow = true;
		}
		kfree(led->entries);
		kfree(led);
	}
	vol->alloc_ledger = NULL;
	vol->alloc_ledger_failed = false;
	/* Round 200: release the owner with the ledger, so a
	 * later append without a begin can never pass the
	 * thread-identity guard. */
	vol->alloc_ledger_owner = (pthread_t)0;
	ntfs_test_alloc_ledger_present = true;
}

/* Round 202: live entry count of the installed allocation
 * ledger, 0 when no ledger is installed (no transaction open,
 * begin failed, or the ledger was already ended). Used by the
 * op-end force-write gates (ntfs_setxattr, ntfs_ea_set) to
 * decide whether the op allocated anything: the extent-count
 * gate alone misses cluster-only allocations (an ADS/$EA
 * turning non-resident without a new extent record), which
 * still need the force-write's forget once the carrier
 * appends a compensating transaction at abort. Read while the
 * transaction is still open (before the finish), when the
 * ledger is live and owned by this thread; the finish stages
 * no allocations, so the count at that point is the count at
 * abort. A failed ledger (OOM at install, append failure)
 * reports its partial count — the abort then falls back to a
 * plain abort with no compensating transaction, and the
 * force-write firing anyway is harmless. */
u32 ntfs_alloc_ledger_count(struct ntfs_volume *vol)
{
	return vol && vol->alloc_ledger ? vol->alloc_ledger->count : 0;
}

void ntfs_test_alloc_ledger_reset(void)
{
	ntfs_test_alloc_ledger_count = 0;
	ntfs_test_alloc_ledger_overflow = false;
	ntfs_test_alloc_ledger_failed = false;
	ntfs_test_alloc_ledger_present = false;
}

int ntfs_test_alloc_ledger_state(int *count_out, int *failed_out,
				 int *overflow_out)
{
	if (count_out)
		*count_out = (int)ntfs_test_alloc_ledger_count;
	if (failed_out)
		*failed_out = ntfs_test_alloc_ledger_failed ? 1 : 0;
	if (overflow_out)
		*overflow_out = ntfs_test_alloc_ledger_overflow ? 1 : 0;
	return ntfs_test_alloc_ledger_present ? 1 : 0;
}

int ntfs_test_alloc_ledger_entry(int idx, int *kind_out, u64 *id_out,
				 u64 *len_out)
{
	if (idx < 0 || (u32)idx >= ntfs_test_alloc_ledger_count)
		return -1;
	if (kind_out)
		*kind_out = ntfs_test_alloc_ledger_entries[idx].kind;
	if (id_out)
		*id_out = ntfs_test_alloc_ledger_entries[idx].id;
	if (len_out)
		*len_out = ntfs_test_alloc_ledger_entries[idx].len;
	return 0;
}

/* ---- Abort-undo step 3 (round 200) ------------------------------------ */

/* Test hooks: the compensating transaction id appended at the last
 * abort (0 when the abort appended nothing), and the last id
 * forgotten by ntfs_journal_forget_comp_txns (0 when nothing was
 * forgotten). Reset by the test before each op; the abort hook is
 * set by ntfs_journal_abort_append_comp, the forget hook by the
 * forget helper. */
static u32 ntfs_test_abort_undo_tid_val;
static u32 ntfs_test_forget_comp_tid_val;

void ntfs_test_abort_undo_reset(void)
{
	ntfs_test_abort_undo_tid_val = 0;
	ntfs_test_forget_comp_tid_val = 0;
}

u32 ntfs_test_abort_undo_tid(void)
{
	return ntfs_test_abort_undo_tid_val;
}

u32 ntfs_test_forget_comp_tid(void)
{
	return ntfs_test_forget_comp_tid_val;
}

/*
 * Stage the ledger's compensating undo into @t, the still-open
 * transaction being aborted (design §3.1): one SetBits record per
 * ledger entry — redo SetBits (0x15), undo ClearBits (0x16) — so
 * the next replay's undo pass clears the bits the aborted op set.
 * $MFT-record entries stage a single bit through the $MFT:$BITMAP
 * attribute (the ntfs_journal_create_bitmap pattern); cluster
 * runs stage through the volume $Bitmap, chunked per page by
 * stage_bitmap_range_txn. The records are appended as one
 * transaction by ntfs_log_txn_abort_append, which leaves it
 * ACTIVE; the forget protocol (ntfs_journal_forget_comp_txns)
 * removes it once the allocations are durable. Returns 0 or a
 * negative errno; on failure the caller falls back to a plain
 * abort, which drops the stage.
 */
static int stage_bitmap_range_txn(struct ntfs_volume *vol,
				  ntfs_log_txn_t *txn,
				  u64 bit, u64 nbits, bool set);
static int stage_alloc_ledger_undo(struct ntfs_volume *vol,
				   ntfs_log_txn_t *t)
{
	struct ntfs_alloc_ledger *led = vol->alloc_ledger;
	u32 i;
	int err = 0;

	if (!led || led->failed)
		return -ENOENT;
	for (i = 0; i < led->count && !err; i++) {
		struct ntfs_alloc_entry *e = &led->entries[i];

		if (e->kind == NTFS_ALLOC_MFT_RECORD) {
			u64 vcn, page_lcn;
			u16 cluster_off;

			err = bitmap_coords(vol, e->id,
					    &vcn, &cluster_off,
					    &page_lcn);
			if (err)
				break;
			err = ntfs_log_txn_set_bitmap(
				t, vol->log_mft_bitmap_attr,
				vcn, cluster_off, page_lcn,
				(u32)e->id, 1, true);
		} else if (e->kind == NTFS_ALLOC_CLUSTER_RUN) {
			err = stage_bitmap_range_txn(vol, t, e->id,
						     e->len, true);
		}
		/* Unknown kinds are ignored: the ledger only ever
		 * records the two kinds above, and a future kind
		 * must not fail an abort it cannot undo. */
	}
	return err;
}

/*
 * Abort-time append for one carrier: stage the ledger's
 * compensating undo into @t and append the whole stage (the op's
 * own staged records first, the failed-commit order, then the
 * compensating records) as an ACTIVE compensating transaction.
 * The id is recorded on the volume for the forget protocol.
 * Returns true when the handle was consumed by
 * ntfs_log_txn_abort_append (the caller must NOT call
 * ntfs_log_txn_abort afterwards), false when nothing was
 * appended and the caller must do a plain abort instead:
 * no ledger, an incomplete ledger, an empty ledger, a staging
 * failure, or a full compensating-tid list (in which case the
 * append is skipped entirely and the op degrades to today's
 * leak rather than append an un-forgettable transaction).
 * Runs under log_txn_lock, the carrier's abort context.
 */
static bool ntfs_journal_abort_append_comp(struct ntfs_volume *vol,
					   ntfs_log_txn_t *t)
{
	struct ntfs_alloc_ledger *led = vol->alloc_ledger;
	u32 tid = 0;
	int err;

	if (!vol || !t)
		return false;
	if (!led || led->failed || !led->count)
		return false;
	mutex_lock(&vol->comp_tid_lock);
	if (vol->ncomp_tids >= NTFS_MAX_COMP_TIDS) {
		mutex_unlock(&vol->comp_tid_lock);
		return false;
	}
	mutex_unlock(&vol->comp_tid_lock);
	err = stage_alloc_ledger_undo(vol, t);
	if (err)
		return false;
	err = ntfs_log_txn_abort_append(t, &tid);
	/* A failure with nothing appended frees the entry and
	 * returns tid 0 (an abort in all but name); a failure
	 * with records appended leaves it ACTIVE with the id
	 * returned, and the undo still applies on replay. */
	ntfs_test_abort_undo_tid_val = tid;
	if (!tid)
		return true;
	mutex_lock(&vol->comp_tid_lock);
	if (vol->ncomp_tids < NTFS_MAX_COMP_TIDS)
		vol->comp_tids[vol->ncomp_tids++] = tid;
	mutex_unlock(&vol->comp_tid_lock);
	return true;
}

/* Round 204: whether any compensating transaction is recorded as
 * awaiting forget (design §4.4). The cwrite op-end gate in
 * do_write uses it to decide whether the aborted op needs its
 * post-rollback force-write: a recorded id means the abort
 * appended an undo that must be forgotten once the layout is
 * durable, and firing the force-write then is also the retry for
 * a stale id an earlier op left behind. Best-effort read under
 * comp_tid_lock; a stale id only causes a harmless extra flush. */
bool ntfs_journal_comp_txns_pending(struct ntfs_volume *vol)
{
	bool pending;

	if (!vol)
		return false;
	mutex_lock(&vol->comp_tid_lock);
	pending = vol->ncomp_tids > 0;
	mutex_unlock(&vol->comp_tid_lock);
	return pending;
}

/*
 * Forget every recorded compensating transaction (design §4.4):
 * append a ForgetTransaction record per id and free its table
 * entry, forcing a checkpoint after each forget. Callers are the
 * paths that make a compensating transaction's allocations
 * durable: the EA op-end force-write (after the layout and both
 * bitmap flushes) and ntfs_sync_fs (after its writeback). A
 * forget failure is best-effort: the id stays recorded for the
 * next forget site to retry. The list is guarded by
 * comp_tid_lock; the writer lock is recursive, so forgetting
 * while holding it (a nested sync during a begin) is safe.
 */
void ntfs_journal_forget_comp_txns(struct ntfs_volume *vol)
{
	u32 tids[NTFS_MAX_COMP_TIDS];
	u32 n = 0;
	u32 i;

	if (!vol || !vol->log_writer)
		return;
	mutex_lock(&vol->comp_tid_lock);
	n = vol->ncomp_tids;
	for (i = 0; i < n; i++)
		tids[i] = vol->comp_tids[i];
	mutex_unlock(&vol->comp_tid_lock);
	for (i = 0; i < n; i++) {
		int err = ntfs_log_txn_forget_tid(vol->log_writer,
						  tids[i]);

		if (err)
			continue;
		ntfs_test_forget_comp_tid_val = tids[i];
		mutex_lock(&vol->comp_tid_lock);
		/* Remove the forgotten id, preserving the order of
		 * the rest; a concurrent append may have added
		 * entries after the snapshot, so search by id
		 * rather than assuming the index. */
		{
			u32 j;

			for (j = 0; j < vol->ncomp_tids; j++) {
				if (vol->comp_tids[j] == tids[i]) {
					memmove(&vol->comp_tids[j],
						&vol->comp_tids[j + 1],
						(vol->ncomp_tids - j - 1) *
						sizeof(u32));
					vol->ncomp_tids--;
					break;
				}
			}
		}
		mutex_unlock(&vol->comp_tid_lock);
	}
}

/* Read the live (in-memory, possibly dirty) bitmap bytes into @out,
 * up to @len bytes or the bitmap's initialized size, whichever is
 * smaller. @which selects the bitmap: 0 = volume $Bitmap
 * (vol->lcnbmp_ino), 1 = $MFT:$BITMAP (vol->mftbmp_ino). Returns the
 * bytes copied, or -1 on error. Same folio pattern as bitmap.c: the
 * folio read_mapping_folio returns is referenced and unlocked, so it
 * is locked before mapping and unlocked + put after. Test-only. */
int ntfs_test_live_bitmap(struct ntfs_volume *vol, int which, u8 *out,
			  size_t len)
{
	struct inode *vi;
	struct ntfs_inode *ni;
	struct address_space *mapping;
	size_t copied = 0;
	pgoff_t index = 0;

	if (!vol || !out || !len)
		return -1;
	vi = (which == 1) ? vol->mftbmp_ino : vol->lcnbmp_ino;
	if (!vi || !vi->i_mapping)
		return -1;
	ni = NTFS_I(vi);
	mapping = vi->i_mapping;
	while (copied < len) {
		struct folio *folio;
		u8 *kaddr;
		size_t avail, take;

		if ((s64)copied >= ni->initialized_size)
			break;
		folio = read_mapping_folio(mapping, index, NULL);
		if (IS_ERR(folio))
			return -1;
		folio_lock(folio);
		kaddr = kmap_local_folio(folio, 0);
		avail = (size_t)min_t(s64, ni->initialized_size - (s64)copied,
				      (s64)PAGE_SIZE);
		take = min(avail, len - copied);
		memcpy(out + copied, kaddr, take);
		kunmap_local(kaddr);
		folio_unlock(folio);
		folio_put(folio);
		copied += take;
		index++;
	}
	return (int)copied;
}

/* Round 204 test-only helpers: the allocator's own view of the
 * $MFT record pool, for positioning a test fixture at the exact
 * growth boundary. ntfs_test_mft_data_alloc returns the live $MFT
 * $DATA allocated_size. ntfs_test_mft_allocatable_free returns the
 * number of $MFT records the next normal allocation can take
 * without growing $MFT: clear bits in the live $MFT:$BITMAP over
 * [FIRST_NORMAL_MFT_RECORD, pass_end) — the range
 * mft_bitmap_alloc_free_rec searches (mft.c), where pass_end is
 * min($MFT allocated records, $MFT:$BITMAP initialized bits) —
 * minus the dynamic tail reserve the allocator holds for $MFT
 * metadata. Records below 24 and inside the reserve read as free
 * but are never handed to a normal file, so counting them would
 * overshoot the boundary (probe_r204: the pool stalls at 12
 * apparent-free bits — 8 below the search floor, 4 reserved —
 * while $MFT keeps growing). Returns -1 on error. */
uint64_t ntfs_test_mft_data_alloc(struct ntfs_volume *vol)
{
	if (!vol || !vol->mft_ino)
		return (uint64_t)-1;
	return NTFS_I(vol->mft_ino)->allocated_size;
}

uint64_t ntfs_test_mft_data_size(struct ntfs_volume *vol)
{
	if (!vol || !vol->mft_ino)
		return (uint64_t)-1;
	return (uint64_t)i_size_read(vol->mft_ino);
}

int ntfs_test_mft_allocatable_free(struct ntfs_volume *vol)
{
	s64 mft_recs, bmp_bits, pass_end;
	s64 reserve = 0;
	u64 nbytes, i;
	u8 *buf;
	int err, nfree = 0;

	if (!vol || !vol->mft_ino || !vol->mftbmp_ino)
		return -1;
	mft_recs = (s64)(NTFS_I(vol->mft_ino)->allocated_size >>
			  vol->mft_record_size_bits);
	bmp_bits = (s64)NTFS_I(vol->mftbmp_ino)->initialized_size << 3;
	pass_end = mft_recs < bmp_bits ? mft_recs : bmp_bits;
	/* FIRST_NORMAL_MFT_RECORD is 24 (mft.c: the search floor for
	 * normal files); the literal is used here because the
	 * symbol is file-local to mft.c. */
	if (pass_end <= 24)
		return -1;
	nbytes = ((u64)pass_end + 7) / 8;
	buf = kmalloc(nbytes, GFP_NOFS);
	if (!buf)
		return -1;
	err = ntfs_test_live_bitmap(vol, 1, buf, nbytes);
	if (err < 0 || (u64)err < nbytes) {
		kfree(buf);
		return -1;
	}
	for (i = 24; i < (u64)pass_end; i++) {
		if (!(buf[i / 8] & (1u << (i % 8))))
			nfree++;
	}
	kfree(buf);
	if (vol->mft_record_reserve_end > vol->mft_record_reserve_pos)
		reserve = vol->mft_record_reserve_end -
			  vol->mft_record_reserve_pos;
	nfree -= (int)reserve;
	return nfree < 0 ? 0 : nfree;
}

/* Round 206 test-only helper: the volume's free-cluster count, for
 * positioning a test fixture at exactly zero free clusters. Counts
 * clear bits in the live volume $Bitmap over [0, nr_clusters),
 * mirroring ntfs_test_mft_allocatable_free. Returns -1 on error. */
int ntfs_test_volume_free_clusters(struct ntfs_volume *vol)
{
	s64 total;
	u64 nbytes, i;
	u8 *buf;
	int err, nfree = 0;

	if (!vol || !vol->lcnbmp_ino)
		return -1;
	total = vol->nr_clusters;
	if (total <= 0)
		return -1;
	nbytes = ((u64)total + 7) / 8;
	buf = kmalloc(nbytes, GFP_NOFS);
	if (!buf)
		return -1;
	err = ntfs_test_live_bitmap(vol, 0, buf, nbytes);
	if (err < 0 || (u64)err < nbytes) {
		kfree(buf);
		return -1;
	}
	for (i = 0; i < (u64)total; i++) {
		if (!(buf[i / 8] & (1u << (i % 8))))
			nfree++;
	}
	kfree(buf);
	return nfree;
}

/* Round 226 test-only helper: whether the volume has been remounted
 * read-only (ntfs_handle_error on an ntfs_error). Returns 1 when
 * read-only, 0 when still read-write, -1 on a null volume or
 * superblock. Single-threaded test reads only: the caller calls it
 * between ops, never during one. */
int ntfs_test_volume_is_readonly(struct ntfs_volume *vol)
{
	if (!vol || !vol->sb)
		return -1;
	return sb_rdonly(vol->sb) ? 1 : 0;
}

/* Round 204 test-only helpers: a file's base-record state, for the
 * cwrite test's fixture pins. ntfs_test_file_rec_free returns the
 * free bytes in the file's base $MFT record (record size minus
 * bytes_in_use), or -1 on error. ntfs_test_file_has_list returns 1
 * when the file has an $ATTRIBUTE_LIST, 0 when it does not, -1 on
 * error. Single-threaded test reads only: the caller calls them
 * between ops, never during one. */
int ntfs_test_file_rec_free(struct inode *vi)
{
	struct ntfs_inode *ni;
	struct mft_record *m;
	int free_bytes;

	if (!vi)
		return -1;
	ni = NTFS_I(vi);
	mutex_lock(&ni->mrec_lock);
	m = map_mft_record(ni);
	if (IS_ERR(m)) {
		mutex_unlock(&ni->mrec_lock);
		return -1;
	}
	free_bytes = (int)ni->vol->mft_record_size -
		     (int)le32_to_cpu(m->bytes_in_use);
	unmap_mft_record(ni);
	mutex_unlock(&ni->mrec_lock);
	return free_bytes;
}

int ntfs_test_file_has_list(struct inode *vi)
{
	if (!vi)
		return -1;
	return NTFS_I(vi)->attr_list ? 1 : 0;
}

/* Round 205 test-only helper: set or clear the volume's
 * DisableSparse flag (the "disable_sparse" mount option,
 * super.c), so a test can make a truncate-extend allocate real
 * clusters instead of holes. No behaviour change in the driver
 * itself — the flag is what the mount option sets. */
void ntfs_test_set_disable_sparse(struct ntfs_volume *vol, int on)
{
	if (!vol)
		return;
	if (on)
		NVolSetDisableSparse(vol);
	else
		NVolClearDisableSparse(vol);
}

/* Stamp MR_LSN into $Reparse's record. A transaction that added or
 * removed a $R index entry there must stamp it, or a post-commit
 * flush + crash replays the entry record onto a record that already
 * carries (or already lacks) it: AddIndexEntryRoot inserts
 * unconditionally and DeleteIndexEntryRoot is offset-based, so either
 * re-application corrupts the index. Best-effort: the commit already
 * succeeded, so a stamp failure here (an iget/map failure on a
 * record that exists — its entry was staged moments ago) cannot fail
 * the operation; it leaves the same re-application risk a failed
 * commit leaves for the other records. */
static void stamp_reparse_mft_lsn(struct ntfs_volume *vol,
				  u64 reparse_mft_no, u64 last_lsn)
{
	struct inode *rp_vi;
	struct mft_record *rp_mrec;

	if (!reparse_mft_no)
		return;
	rp_vi = ntfs_iget(vol->sb, reparse_mft_no);
	if (IS_ERR(rp_vi))
		return;
	mutex_lock_nested(&NTFS_I(rp_vi)->mrec_lock,
			  NTFS_EXTEND_MUTEX_PARENT);
	rp_mrec = map_mft_record(NTFS_I(rp_vi));
	if (rp_mrec) {
		rp_mrec->lsn = cpu_to_le64(last_lsn);
		mark_mft_record_dirty(NTFS_I(rp_vi));
		unmap_mft_record(NTFS_I(rp_vi));
	}
	mutex_unlock(&NTFS_I(rp_vi)->mrec_lock);
	iput(rp_vi);
}

/* Round 141 (Shape-B): stamp MR_LSN into the $INDEX_ROOT's extent
 * record. A transaction that staged root Delete/Add records against
 * an extent root must stamp it, or a post-commit flush + crash
 * replays the offset-based root records onto a record that already
 * carries the promotion — the delete is offset-based, so it would
 * excise whatever entry now sits at that offset. The base record's
 * stamp does not cover an extent. Maps the extent via its full mref
 * (as the attribute code does) and locks its record with the parent
 * subclass, mirroring stamp_reparse_mft_lsn. Returns 0 or the map
 * error (a volume error, reported by the caller like the base
 * stamp). */
static int stamp_root_extent_mft_lsn(struct ntfs_inode *dir_ni, u64 mref,
				     u64 last_lsn)
{
	struct ntfs_inode *ext_ni = NULL;
	struct mft_record *m;

	if (!mref)
		return 0;
	m = map_extent_mft_record(dir_ni, mref, &ext_ni);
	if (IS_ERR(m))
		return PTR_ERR(m);
	mutex_lock_nested(&ext_ni->mrec_lock, NTFS_EXTEND_MUTEX_PARENT);
	m->lsn = cpu_to_le64(last_lsn);
	mark_mft_record_dirty(ext_ni);
	mutex_unlock(&ext_ni->mrec_lock);
	unmap_extent_mft_record(ext_ni);
	return 0;
}

/* Stamp MR_LSN into record 0 ($MFT's own record). A transaction that
 * staged $MFT $DATA/$BITMAP sizes or pairs records must stamp it, or
 * a post-commit flush + crash replays the pre-shift records onto a
 * record whose layout has already shifted: the $ATTRIBUTE_LIST going
 * non-resident moves $DATA (0x130 -> 0xe0 in the round-55 fixture),
 * so the staged roff is no longer an attribute boundary and the
 * replay's check_if_attr refuses them as inconsistent — before
 * idempotence can help. Best-effort, as for $Reparse above: the
 * commit already succeeded, so a stamp failure here (a map failure
 * on a record that exists) cannot fail the operation; it leaves the
 * same pre-fix refusal risk. The stamp is unconditional: the commit
 * cannot cheaply know whether this transaction staged record-0
 * records, and the value (the transaction's own last_lsn) skips
 * exactly its own records and nothing else. */
static void stamp_mft0_mft_lsn(struct ntfs_volume *vol, u64 last_lsn)
{
	struct ntfs_inode *mft_ni;
	struct mft_record *mrec;

	if (!vol || !vol->mft_ino)
		return;
	mft_ni = NTFS_I(vol->mft_ino);
	mutex_lock_nested(&mft_ni->mrec_lock, NTFS_EXTEND_MUTEX_PARENT);
	mrec = map_mft_record(mft_ni);
	if (!IS_ERR(mrec)) {
		mrec->lsn = cpu_to_le64(last_lsn);
		mark_mft_record_dirty(mft_ni);
		unmap_mft_record(mft_ni);
	}
	mutex_unlock(&mft_ni->mrec_lock);
}

/* Record an index block this transaction touched, for the
 * commit-time LSN stamp (round 88, G33 (A)). Deduped; a create
 * touches at most 2 blocks, so the 4-slot list never overflows —
 * a full list silently drops the extra block (best-effort: it
 * keeps the pre-fix re-application risk for that block only). */
static void record_stamp_ib(struct ntfs_index_stage_ctx *ctx, u64 mft_no,
			    u64 vcn, u32 block_size)
{
	int i;

	for (i = 0; i < ctx->snap->n_stamp_ib; i++)
		if (ctx->snap->stamp_ib[i].mft_no == mft_no &&
		    ctx->snap->stamp_ib[i].vcn == vcn)
			return;
	if (ctx->snap->n_stamp_ib < R145_MAX_STAMP) {
		ctx->snap->stamp_ib[ctx->snap->n_stamp_ib].mft_no = mft_no;
		ctx->snap->stamp_ib[ctx->snap->n_stamp_ib].vcn = vcn;
		ctx->snap->stamp_ib[ctx->snap->n_stamp_ib].block_size = block_size;
		ctx->snap->n_stamp_ib++;
	}
}

/* Stamp the LSN into one $INDEX_ALLOCATION block (round 88, G33
 * (A)): write @last_lsn at the block's IB_LSN field (offset 8)
 * through the IA attribute inode. Bytes 8-15 are not USA slots, so
 * there is no fixup interaction; the pwrite dirties the page and a
 * later flush carries the stamp to disk. Best-effort, as for the
 * MFT stamps above: the commit already succeeded, so a stamp
 * failure here (an iget/ctx failure on a block that exists — its
 * entry was staged moments ago) cannot fail the operation; it
 * leaves the same re-application risk a failed commit leaves for
 * the other records. The stamp is the transaction's last LSN, so
 * it skips exactly this transaction's own records and nothing
 * else: a later Add to the same block carries a higher LSN and
 * still applies. */
static void stamp_index_block_lsn(struct ntfs_volume *vol,
				  u64 dir_mft_no, u64 block_vcn,
				  u32 block_size, u64 last_lsn)
{
	struct inode *dir_vi, *ia_vi;
	__le64 le_lsn;
	s64 nwritten;

	if (!vol || !vol->sb || !block_size)
		return;
	dir_vi = ntfs_iget(vol->sb, dir_mft_no);
	if (IS_ERR(dir_vi))
		return;
	/* The $INDEX_ALLOCATION attribute inode, directly (a fresh
	 * index context does NOT populate ia_ni/block_size — only a
	 * lookup descent does — so the context cannot supply it
	 * here). Through ntfs_index_iget, not ntfs_attr_iget: the
	 * latter WARNs on AT_INDEX_ALLOCATION by design (round 299;
	 * the WARN fired on every journaled create/unlink/rename
	 * commit that touched an index block, and the test loggers
	 * carried an exemption for it). */
	ia_vi = ntfs_index_iget(dir_vi, I30, 4);
	if (IS_ERR(ia_vi)) {
		iput(dir_vi);
		return;
	}
	le_lsn = cpu_to_le64(last_lsn);
	/* Round 110: the sync write round 109 tried here is reverted
	 * — probe_r110a measured the stamped LSN not surviving to
	 * disk (vcn 4 still 552528 at replay despite the stamp firing
	 * at 557589), so the sync buys a synchronous disk write per
	 * unlink/create commit for no measured benefit. The stamp
	 * stays best-effort, as before round 109; the round-110
	 * separator fix does not depend on it. */
	nwritten = ntfs_inode_attr_pwrite(
		ia_vi,
		(s64)block_vcn * (s64)block_size + IB_LSN,
		8, (u8 *)&le_lsn, false);
	(void)nwritten;
	iput(ia_vi);
	iput(dir_vi);
}

int ntfs_journal_create_commit(struct ntfs_journal_txn *t,
			       struct mft_record *mrec,
			       struct mft_record *parent_mrec)
{
	uint64_t last_lsn = 0;
	int err;

	if (!t)
		return -EINVAL;
	err = ntfs_log_txn_commit(t->t, NULL, &last_lsn);
	if (!err) {
		/*
		 * Stamp MR_LSN into both touched records before the
		 * metadata flush: the replay skips a record whose MR_LSN
		 * is already at or past the log record's LSN, so without
		 * the stamp it would re-apply the CreateAttribute records
		 * onto a record that already has them and duplicate the
		 * attributes. The stamp is the transaction's last LSN —
		 * the SetBits record's — which is >= every record that
		 * touched either MFT record, so it skips exactly the
		 * transaction's own records and nothing else.
		 */
		mrec->lsn = cpu_to_le64(last_lsn);
		if (parent_mrec)
			parent_mrec->lsn = cpu_to_le64(last_lsn);
		/* A symlink also touched $Reparse's record (its $R index
		 * entry): stamp it too, or a post-commit flush + crash
		 * replays the AddIndexEntryRoot onto a record that
		 * already has it and duplicates the entry — the replay's
		 * AddIndexEntryRoot inserts unconditionally, and its
		 * skip check is this record's MR_LSN. */
		stamp_reparse_mft_lsn(t->vol, t->reparse_mft_no, last_lsn);
		/* Record 0 too (round 66, F26): a post-commit flush +
		 * crash replays this transaction's $MFT sizes/pairs
		 * records, and if the $ATTRIBUTE_LIST went non-resident
		 * since they were staged, their roff is stale — the
		 * replay's skip check is this record's MR_LSN. */
		stamp_mft0_mft_lsn(t->vol, last_lsn);
		/* The index blocks this transaction touched (round 88,
		 * G33 (A)): a post-commit flush + crash replays this
		 * transaction's Add/block-write records, and if the
		 * block was already flushed with them applied, their
		 * LSN must skip them — the replay's skip check is the
		 * block's LSN, which the live path never wrote before
		 * this round. */
		{
			int i;

			for (i = 0; i < t->idx.n_stamp_ib; i++)
				stamp_index_block_lsn(t->vol,
						      t->idx.stamp_ib[i].mft_no,
						      t->idx.stamp_ib[i].vcn,
						      t->idx.stamp_ib[i].block_size,
						      last_lsn);
		}
	}
	/* Round 199: snapshot the ledger to the test hook and clear it. */
	ntfs_alloc_ledger_end(t->vol);
	free_mft_snapshots(t);
	atomic_dec(&t->vol->log_txn_open);
	mutex_unlock(&t->vol->log_txn_lock);
	kfree(t);
	return err;
}

/* ---- staging ------------------------------------------------------------ */

int ntfs_journal_create_init(struct ntfs_journal_txn *t,
			     struct ntfs_inode *ni,
			     const struct mft_record *mrec)
{
	u32 len;
	u8 *copy;
	u64 vcn, page_lcn;
	u16 cluster_off;
	const struct attr_record *first, *second;
	u16 off;
	int err;

	if (!t)
		return -EINVAL;
	/*
	 * The image is the record as it stands right after $SI was added:
	 * header + $SI + END, link 0, next attribute id 1. Refuse anything
	 * else — staging a record that already carries more attributes
	 * would make the later CreateAttribute records duplicate them on
	 * replay, and a mis-ordered call must fail loudly, not log a
	 * corrupt transaction.
	 */
	off = le16_to_cpu(mrec->attrs_offset);
	first = (const struct attr_record *)((const u8 *)mrec + off);
	if (first->type != AT_STANDARD_INFORMATION)
		return -EINVAL;
	if (le32_to_cpu(first->length) < 8 ||
	    off + le32_to_cpu(first->length) + 8 >
	    le32_to_cpu(mrec->bytes_in_use))
		return -EINVAL;
	second = (const struct attr_record *)((const u8 *)first +
		le32_to_cpu(first->length));
	if (second->type != AT_END)
		return -EINVAL;
	len = le32_to_cpu(mrec->bytes_in_use);
	if (len > t->vol->mft_record_size)
		return -EINVAL;
	copy = kmalloc(len, GFP_NOFS);
	if (!copy)
		return -ENOMEM;
	memcpy(copy, mrec, len);
	err = mft_coords(t->vol, ni->mft_no, &vcn, &cluster_off, &page_lcn);
	if (!err)
		err = ntfs_log_txn_init_record(t->t, t->vol->log_mft_data_attr,
					       vcn, cluster_off, page_lcn,
					       copy, len);
	kfree(copy);
	return err;
}

/* Stage a CreateAttribute record for the attribute just added to
 * @ni's record, into @t's log transaction. Scans @mrec for (type,
 * name, name_len) and stages it at its true offset — attributes are
 * inserted in type order, so the offset must be read after the add,
 * not assumed. When @index_flag is set and the attribute is a
 * $FILE_NAME, the staged copy carries RESIDENT_ATTR_IS_INDEXED,
 * which the live record does not: the replay's link-count bump keys
 * on it. Returns -ENOENT when the attribute is not in the base
 * record (it went to an extent). */
/* Round 111, G58: CreateAttribute against an explicit record
 * number — the attribute may live in an extent, not the base
 * record, so the coordinates come from @mft_no, not ni->mft_no.
 * stage_create_attr is a wrapper with ni->mft_no; all pre-existing
 * callers are unchanged. */
static int stage_create_attr_at(ntfs_log_txn_t *t, struct ntfs_volume *vol,
				u64 mft_no,
				const struct mft_record *mrec,
				__le32 type, const __le16 *name, u8 name_len,
				bool index_flag)
{
	const struct attr_record *a;
	u16 off = 0;
	u8 *copy;
	u32 len;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	a = find_attr(mrec, type, name, name_len, &off);
	if (!a)
		return -ENOENT;
	len = le32_to_cpu(a->length);
	copy = kmalloc(len, GFP_NOFS);
	if (!copy)
		return -ENOMEM;
	memcpy(copy, a, len);
	if (index_flag && type == AT_FILE_NAME) {
		/*
		 * The live $FILE_NAME already carries INDEXED
		 * (attrib.c sets RESIDENT_ATTR_IS_INDEXED for every
		 * AT_FILE_NAME it adds); set it on the copy anyway,
		 * because the replay's link-count bump keys on it —
		 * without it a replayed create lands with
		 * link_count 0. Only the copy is touched; the live
		 * record keeps its bytes.
		 */
		struct attr_record *c = (struct attr_record *)copy;

		if (!c->non_resident)
			c->data.resident.flags |= RESIDENT_ATTR_IS_INDEXED;
	}
	err = mft_coords(vol, mft_no, &vcn, &cluster_off, &page_lcn);
	if (!err)
		err = ntfs_log_txn_create_attr(t, vol->log_mft_data_attr,
					       vcn, cluster_off, page_lcn,
					       off, copy, len);
	kfree(copy);
	return err;
}

static int stage_create_attr(ntfs_log_txn_t *t, struct ntfs_volume *vol,
			     struct ntfs_inode *ni,
			     const struct mft_record *mrec,
			     __le32 type, const __le16 *name, u8 name_len,
			     bool index_flag)
{
	return stage_create_attr_at(t, vol, ni->mft_no, mrec,
				    type, name, name_len, index_flag);
}

int ntfs_journal_create_attr(struct ntfs_journal_txn *t,
			     struct ntfs_inode *ni,
			     const struct mft_record *mrec,
			     __le32 type, const __le16 *name, u8 name_len)
{
	if (!t)
		return -EINVAL;
	return stage_create_attr(t->t, t->vol, ni, mrec, type, name,
				 name_len, true);
}

int ntfs_journal_create_ea(struct ntfs_journal_txn *t,
			   struct ntfs_inode *ni,
			   const struct mft_record *mrec)
{
	int err;

	err = ntfs_journal_create_attr(t, ni, mrec,
				       AT_EA_INFORMATION, NULL, 0);
	if (err)
		return err;
	return ntfs_journal_create_attr(t, ni, mrec, AT_EA, NULL, 0);
}

/*
 * Stage the index entry for (fn) when the $INDEX_ROOT search by mref
 * missed it: the entry lives in an $INDEX_ALLOCATION block (round 53).
 * Looks the entry up by its $FILE_NAME key through the index context
 * (which reads the allocation blocks through the page cache, so it
 * sees the entry ntfs_index_add_filename just added), then stages an
 * AddIndexEntryAllocation record for it. Returns 0 on success,
 * -ENOENT when the entry is not found anywhere (the caller aborts
 * the transaction, as before), or another error.
 *
 * The $INDEX_ALLOCATION attribute is opened in the writer (one
 * OpenNonresidentAttribute record per transaction that touches it;
 * the writer emits it automatically from the staged record's
 * target). open_attr dedups by (type, file ref, name) — see
 * logfile_write.c — so repeated creates in the same directory share
 * one table entry instead of growing the table per create.
 *
 * When the create spilled the parent's $INDEX_ROOT into a fresh
 * $INDEX_ALLOCATION block (round 63, F23), the spill is staged
 * instead (stage_index_spill, defined below): the block record
 * subsumes the Add. When the create split an existing
 * $INDEX_ALLOCATION block (round 88, G33), the split is staged
 * instead (stage_index_split, defined below): the new-block
 * record subsumes the Add.
 */
static int stage_index_spill(struct ntfs_index_stage_ctx *ctx,
			     struct ntfs_inode *dir_ni,
			     const struct mft_record *dir_mrec,
			     struct ntfs_index_context *icx);
/*
 * parent_block_median_len - find the median a split inserted into an
 * intermediate parent index block, by diffing the live block against
 * its pre-split snapshot (round 88, G33).
 *
 * ntfs_ih_insert() inserts the median before the entry that pointed
 * at the old block, and flips that entry's sub-node vcn to the new
 * block. So the live block differs from the snapshot in exactly two
 * places: one inserted entry (the median, a keyed $FILE_NAME entry
 * whose sub-node vcn is the OLD block) and one existing entry whose
 * last 8 bytes (its sub-node vcn) changed from the old block to the
 * new block. That entry is the one after the median — a real entry,
 * or the END entry (key_length 0) when the old block was the
 * rightmost child. Returns the median's length, or -ENOENT when the
 * two blocks do not differ in exactly that shape. @live_used and
 * @snap_used are the used portions (block header + index_length).
 */
static int parent_block_median_len(const u8 *live, u32 live_used,
				   const u8 *snap, u32 snap_used,
				   u64 old_vcn, u64 new_vcn)
{
	const struct index_block *lb = (const struct index_block *)live;
	const struct index_block *sb = (const struct index_block *)snap;
	const u8 *le, *se, *lend, *send;
	u16 median_len = 0;
	bool found = false;

	le = (const u8 *)&lb->index +
		le32_to_cpu(lb->index.entries_offset);
	se = (const u8 *)&sb->index +
		le32_to_cpu(sb->index.entries_offset);
	lend = live + live_used;
	send = snap + snap_used;
	while (le + 16 <= lend && se + 16 <= send) {
		const struct index_entry *lie =
			(const struct index_entry *)le;
		const struct index_entry *sie =
			(const struct index_entry *)se;
		u16 llen = le16_to_cpu(lie->length);
		u16 slen = le16_to_cpu(sie->length);

		if (llen < 16 || le + llen > lend ||
		    slen < 16 || se + slen > send)
			return -ENOENT;
		if (llen == slen && memcmp(le, se, llen) == 0) {
			le += llen;
			se += slen;
			continue;
		}
		/* First mismatch: @le must be the inserted median and
		 * the next live entry the flipped one. */
		if (found)
			return -ENOENT;
		if (le + llen + 16 > lend)
			return -ENOENT;
		{
			const struct index_entry *nlie =
				(const struct index_entry *)(le + llen);
			u16 nllen = le16_to_cpu(nlie->length);

			if (nllen != slen)
				return -ENOENT;
			/* The flipped entry matches the snapshot
			 * entry except for its sub-node vcn. */
			if (nllen < 16 ||
			    memcmp(le + llen, se, nllen - 8) != 0)
				return -ENOENT;
			if (le64_to_cpu(*(__le64 *)(le + llen + nllen - 8)) !=
			    new_vcn)
				return -ENOENT;
			if (le64_to_cpu(*(__le64 *)(se + slen - 8)) !=
			    old_vcn)
				return -ENOENT;
		}
		/* The median: a keyed entry pointing at the old block. */
		if (!le16_to_cpu(lie->key_length) ||
		    !(lie->flags & INDEX_ENTRY_NODE) ||
		    le64_to_cpu(*(__le64 *)(le + llen - 8)) != old_vcn)
			return -ENOENT;
		median_len = llen;
		found = true;
		le += llen;
		/* Consume the flipped live entry and the snapshot one. */
		le += le16_to_cpu(
			((const struct index_entry *)le)->length);
		se += slen;
	}
	if (!found || le != lend || se != send)
		return -ENOENT;
	if (live_used - snap_used != median_len)
		return -ENOENT;
	return median_len;
}

/*
 * Resolve the directory's $INDEX_ALLOCATION $BITMAP ($I30) attribute:
 * in the base record via find_attr, else follow the $ATTRIBUTE_LIST
 * (same shape as resolve_index_allocation). The $BITMAP is resident;
 * its value tracks which IA vcns are in use. Returns 0, or -ENOENT.
 */
static int resolve_index_bitmap(struct ntfs_inode *dir_ni,
				const struct mft_record *dir_mrec,
				const struct attr_record **attr_out,
				u16 *attr_off_out, u64 *mft_no_out,
				struct ntfs_attr_search_ctx **ctx_out)
{
	u16 attr_off = 0;
	const struct attr_record *a;

	*ctx_out = NULL;
	a = find_attr(dir_mrec, AT_BITMAP, I30, 4, &attr_off);
	if (a && !a->non_resident) {
		*attr_out = a;
		*attr_off_out = attr_off;
		*mft_no_out = dir_ni->mft_no;
		return 0;
	}
	{
		struct ntfs_attr_search_ctx *ctx;
		int err;

		ctx = ntfs_attr_get_search_ctx(dir_ni,
					       (struct mft_record *)dir_mrec);
		if (!ctx)
			return -ENOMEM;
		err = ntfs_attr_lookup(AT_BITMAP, I30, 4,
				       CASE_SENSITIVE, 0, NULL, 0, ctx);
		if (err) {
			ntfs_attr_put_search_ctx(ctx);
			return -ENOENT;
		}
		a = ctx->attr;
		if (!a || a->non_resident) {
			ntfs_attr_put_search_ctx(ctx);
			return -ENOENT;
		}
		*attr_out = a;
		*attr_off_out = (u16)((const u8 *)a - (const u8 *)ctx->mrec);
		*mft_no_out = ctx->al_entry ?
			MREF_LE(ctx->al_entry->mft_reference) :
			dir_ni->mft_no;
		*ctx_out = ctx;
		return 0;
	}
}

/*
 * Resolve the directory's $INDEX_ALLOCATION $BITMAP ($I30) when it
 * is NON-resident (round 96, G40c): the mirror of
 * resolve_index_bitmap for the shape-C case, where record 5 filled
 * mid-transaction and the resident-resize path evicted the bitmap
 * to non-resident form. Returns 0 with the attribute, its offset
 * in its holding record and that record's number, or -ENOENT when
 * the bitmap is absent or resident (the resident case belongs to
 * resolve_index_bitmap). The caller owns *ctx_out (NULL when the
 * attribute is in the base record).
 */
static int resolve_index_bitmap_nonresident(
				struct ntfs_inode *dir_ni,
				const struct mft_record *dir_mrec,
				const struct attr_record **attr_out,
				u16 *attr_off_out, u64 *mft_no_out,
				struct ntfs_attr_search_ctx **ctx_out)
{
	u16 attr_off = 0;
	const struct attr_record *a;

	*ctx_out = NULL;
	a = find_attr(dir_mrec, AT_BITMAP, I30, 4, &attr_off);
	if (a && a->non_resident) {
		*attr_out = a;
		*attr_off_out = attr_off;
		*mft_no_out = dir_ni->mft_no;
		return 0;
	}
	{
		struct ntfs_attr_search_ctx *ctx;
		int err;

		ctx = ntfs_attr_get_search_ctx(dir_ni,
					       (struct mft_record *)dir_mrec);
		if (!ctx)
			return -ENOMEM;
		err = ntfs_attr_lookup(AT_BITMAP, I30, 4,
				       CASE_SENSITIVE, 0, NULL, 0, ctx);
		if (err) {
			ntfs_attr_put_search_ctx(ctx);
			return -ENOENT;
		}
		a = ctx->attr;
		if (!a || !a->non_resident) {
			ntfs_attr_put_search_ctx(ctx);
			return -ENOENT;
		}
		*attr_out = a;
		*attr_off_out = (u16)((const u8 *)a - (const u8 *)ctx->mrec);
		*mft_no_out = ctx->al_entry ?
			MREF_LE(ctx->al_entry->mft_reference) :
			dir_ni->mft_no;
		*ctx_out = ctx;
		return 0;
	}
}

static int stage_index_split(struct ntfs_index_stage_ctx *ctx,
			     struct ntfs_inode *dir_ni,
			     const struct mft_record *dir_mrec,
			     struct ntfs_index_context *icx);
static int resolve_index_allocation(struct ntfs_inode *dir_ni,
				    const struct mft_record *dir_mrec,
				    const struct attr_record **attr_out,
				    u16 *attr_off_out, u64 *mft_no_out,
				    struct ntfs_attr_search_ctx **ctx_out);
static int resolve_index_allocation_first(struct ntfs_inode *dir_ni,
					  const struct mft_record *dir_mrec,
					  const struct attr_record **attr_out,
					  u16 *attr_off_out, u64 *mft_no_out,
					  struct ntfs_attr_search_ctx **ctx_out);
static int ia_first_segment(struct ntfs_inode *dir_ni, u64 *mref_out,
			    u64 *lowest_vcn_out);
static int r95_live_ia_segs(struct ntfs_inode *dir_ni, u64 *mrefs,
			    u64 *lowest_vcns, int max);

/* Did the directory's $INDEX_ALLOCATION grow by exactly one index
 * block since the split snapshot? (round 88, G33.) A split can
 * leave the new entry in the OLD block — the tail moves out and
 * the entry sorts before the median — so the entry's block alone
 * does not detect it; the IA growth does. Returns 1 if it grew by
 * exactly one block, 0 if it did not, or a negative errno. */
static int ia_grew_by_blocks(struct ntfs_index_stage_ctx *ctx,
			     struct ntfs_inode *dir_ni,
			     const struct mft_record *dir_mrec,
			     u32 block_size)
{
	const struct attr_record *a_first;
	struct ntfs_attr_search_ctx *first_ctx = NULL;
	u16 first_off = 0;
	u64 first_mft_no = 0, alloc;
	int err;

	/* The first segment's sizes (round 90, G48): the
	 * whole-attribute sizes live in the first segment
	 * (lowest_vcn 0); the last segment carries 0, so the
	 * resolver's answer never grows and this signal never
	 * fired for a multi-segment IA. Resolve it through the
	 * $ATTRIBUTE_LIST (round 136): the first segment is not
	 * always in the base record (D14 relocation) — a
	 * base-record lookup fails -ENOENT there and the split
	 * aborts unjournaled. */
	if (!ctx->snap->snap_split_ia_first.pairs)
		return 0;
	err = resolve_index_allocation_first(dir_ni, dir_mrec, &a_first,
					     &first_off, &first_mft_no,
					     &first_ctx);
	if (err) {
		if (first_ctx)
			ntfs_attr_put_search_ctx(first_ctx);
		return -ENOENT;
	}
	alloc = le64_to_cpu(a_first->data.non_resident.allocated_size);
	if (first_ctx)
		ntfs_attr_put_search_ctx(first_ctx);
	/* Returns the number of blocks grown (round 92, G49): a
	 * cascade/reparent split grows the IA by two or three
	 * blocks, and the old one-block test missed those when the
	 * old-block shrink signal read stale bytes. 0 when the IA
	 * did not grow by a whole number of blocks. */
	if (alloc < ctx->snap->snap_split_ia_first.alloc ||
	    (alloc - ctx->snap->snap_split_ia_first.alloc) % block_size)
		return 0;
	return (int)((alloc - ctx->snap->snap_split_ia_first.alloc) /
		     block_size);
}

/* Did the snapshot's target block shrink since the snapshot?
 * (round 88, G33.) A split moves the tail out of the old block,
 * so the live block is shorter than the snapshot even after the
 * new entry lands in it. A plain Add only grows the block. The
 * live bytes come from a pread through the page cache, which the
 * live add just updated. Returns 1 if it shrank, 0 if it did not,
 * or a negative errno. */
static int old_block_shrank(struct ntfs_index_stage_ctx *ctx,
			    struct ntfs_index_context *icx)
{
	u8 *blk;
	s64 nread;
	u32 used_live, used_snap;
	int ret;

	if (!ctx->snap->snap_split_blk)
		return 0;
	blk = kmalloc(icx->block_size, GFP_NOFS);
	if (!blk)
		return -ENOMEM;
	nread = ntfs_inode_attr_pread(VFS_I(icx->ia_ni),
				      (s64)ctx->snap->snap_split_blk_vcn *
				      (s64)icx->block_size,
				      (s64)icx->block_size, blk);
	if (nread != (s64)icx->block_size) {
		kfree(blk);
		return -ENOENT;
	}
	ret = post_read_mst_fixup((struct ntfs_record *)blk,
				  icx->block_size);
	if (ret) {
		kfree(blk);
		return ret;
	}
	if (le32_to_cpu(((const struct index_block *)blk)->magic) !=
	    LFS_MAGIC_INDX) {
		kfree(blk);
		return 0;
	}
	used_live = (u32)offsetof(struct index_block, index) +
		le32_to_cpu(((const struct index_block *)blk)->index.index_length);
	used_snap = (u32)offsetof(struct index_block, index) +
		le32_to_cpu(((const struct index_block *)ctx->snap->snap_split_blk)->index.index_length);
	kfree(blk);
	return (used_live < used_snap) ? 1 : 0;
}

static int stage_index_entry_allocation(struct ntfs_index_stage_ctx *ctx,
					struct ntfs_inode *dir_ni,
					const struct mft_record *dir_mrec,
					const struct file_name_attr *fn,
					u32 fn_len)
{
	struct ntfs_index_context *icx;
	const struct attr_record *a;
	u64 block_vcn, vcn, page_lcn;
	u16 cluster_off, entry_off, attr_off = 0;
	u32 attr_id, len;
	u8 *copy;
	int err;

	icx = ntfs_index_ctx_get(dir_ni, I30, 4);
	if (!icx)
		return -ENOMEM;
	/*
	 * The entry was just added to the index (ntfs_index_add_filename
	 * runs before this staging), so the lookup compares the name
	 * against itself. A name the filename collation rejects ('"',
	 * '*', '<', '>', '?' — legal_ansi_char_array bit 8 in
	 * unistr.c) makes ntfs_collate return -EINVAL, and
	 * ntfs_index_lookup turns that into ntfs_error, which
	 * remounts the volume read-only under the default
	 * errors=remount-ro policy. Such names are only creatable
	 * with the allow-illegal mount option; skip the allocation
	 * staging for them (the create proceeds unjournaled, as
	 * before round 53) instead of taking the whole volume
	 * read-only. ntfs_collate only returns the error code and
	 * never calls ntfs_error, so this pre-check is side-effect
	 * free. Pass COLLATION_FILE_NAME directly: icx->cr is only
	 * set inside ntfs_index_lookup (from the index root's
	 * collation rule there); ctx_get leaves it 0
	 * (COLLATION_BINARY), which never rejects a name. $I30
	 * always collates file names.
	 */
	if (ntfs_collate(dir_ni->vol, COLLATION_FILE_NAME,
			 fn, fn_len, fn, fn_len) == -EINVAL) {
		ntfs_index_ctx_put(icx);
		return -ENOENT;
	}
	err = ntfs_index_lookup(fn, fn_len, icx);
	if (err) {
		ntfs_index_ctx_put(icx);
		return err;
	}
	if (icx->is_in_root) {
		if (ctx->plain_only) {
			/* Rename already searched the resolved root
			 * (base or extent) and missed; an entry the
			 * lookup now finds in the root is a shape this
			 * phase does not describe (and the fallback
			 * below is base-record-only, with no extent
			 * stamp). Fail closed. */
			ntfs_index_ctx_put(icx);
			return -ENOENT;
		}
		/* The mref search missed an entry that is in the root
		 * (the stored mref differs, e.g. a stale sequence
		 * number). Stage it through the root path, using the
		 * looked-up entry. The entry points into dir_mrec's
		 * $INDEX_ROOT, which stays mapped for the whole
		 * create, so it is valid after ctx_put. */
		a = find_attr(dir_mrec, AT_INDEX_ROOT, I30, 4, &attr_off);
		if (!a || a->non_resident) {
			ntfs_index_ctx_put(icx);
			return -ENOENT;
		}
		len = le16_to_cpu(icx->entry->length);
		copy = kmalloc(len, GFP_NOFS);
		if (!copy) {
			ntfs_index_ctx_put(icx);
			return -ENOMEM;
		}
		memcpy(copy, icx->entry, len);
		entry_off = (u16)((const u8 *)icx->entry - (const u8 *)a);
		ntfs_index_ctx_put(icx);
		err = mft_coords(ctx->vol, dir_ni->mft_no, &vcn,
				 &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_add_index_root(ctx->t,
					ctx->vol->log_mft_data_attr,
					vcn, cluster_off, page_lcn,
					attr_off, entry_off,
					copy, len);
		kfree(copy);
		return err;
	}
	/* Allocation block. */
	if (!icx->ib || !icx->ia_ni) {
		ntfs_index_ctx_put(icx);
		return -ENOENT;
	}
	block_vcn = le64_to_cpu(icx->ib->index_block_vcn);
	if (ctx->plain_only && !ctx->allow_spill &&
	    ctx->snap->snap_root_ok && block_vcn == 0) {
		/* Spill shape without allow_spill. Fail closed. */
		ntfs_index_ctx_put(icx);
		return -ENOENT;
	}
	if (ctx->snap->snap_root_ok && block_vcn == 0) {
		/* Spill (round 63, F23): the parent had no
		 * $INDEX_ALLOCATION before the add and the entry landed in
		 * the first block the spill just created. Stage the spill
		 * — the Add is subsumed — instead of the Add. A non-zero
		 * block vcn here would mean something other than a first
		 * spill; that case stays on the Add path below and the
		 * spill staging does not run. */
		err = stage_index_spill(ctx, dir_ni, dir_mrec, icx);
		if (!err)
			record_stamp_ib(ctx, dir_ni->mft_no, 0,
					icx->block_size);
		ntfs_index_ctx_put(icx);
		return err;
	}
	if (ctx->plain_only && !ctx->allow_split &&
	    ctx->snap->snap_split_ok &&
	    block_vcn != ctx->snap->snap_split_blk_vcn) {
		/* Split shape without allow_split. Fail closed. */
		ntfs_index_ctx_put(icx);
		return -ENOENT;
	}
	if (ctx->snap->snap_split_ok && block_vcn != ctx->snap->snap_split_blk_vcn) {
		/* Split (round 88, G33): the add split the snapshot's
		 * target block and the entry landed in a new block.
		 * Stage the split — the Add is subsumed — instead of
		 * the Add. snap_split_ok false means the snapshot was
		 * not taken (no IA, or it could not be described);
		 * the Add path below runs then, as before round 88. */
		err = stage_index_split(ctx, dir_ni, dir_mrec, icx);
		ntfs_index_ctx_put(icx);
		return err;
	}
	if (ctx->snap->snap_split_ok && block_vcn == ctx->snap->snap_split_blk_vcn) {
		/* Split with the entry staying in the old block
		 * (round 88, G33): the tail moved out and the entry
		 * sorts before the median, so the block alone does
		 * not show it. Two signals, either of which proves
		 * it: the IA grew by one block (a fresh vcn), or
		 * the old block shrank (the tail moved out — this
		 * also catches a split reusing a freed vcn, where
		 * the IA sizes do not grow). A plain Add here would
		 * miss the split and replay would refuse it against
		 * the nearly-full block. Stage the split instead;
		 * the Add is subsumed by the old-block write. */
		int grew = ia_grew_by_blocks(ctx, dir_ni, dir_mrec,
					       icx->block_size);
		int shrank;

		if (grew < 0) {
			ntfs_index_ctx_put(icx);
			return -ENOENT;
		}
		shrank = old_block_shrank(ctx, icx);
		if (shrank < 0) {
			ntfs_index_ctx_put(icx);
			return -ENOENT;
		}
		if (grew > 0 || shrank > 0) {
			if (ctx->plain_only && !ctx->allow_split) {
				/* Split shape without allow_split. */
				ntfs_index_ctx_put(icx);
				return -ENOENT;
			}
			err = stage_index_split(ctx, dir_ni, dir_mrec, icx);
			ntfs_index_ctx_put(icx);
			return err;
		}
	}
	len = le16_to_cpu(icx->entry->length);
	entry_off = (u16)((const u8 *)icx->entry - (const u8 *)icx->ib);
	copy = kmalloc(len, GFP_NOFS);
	if (!copy) {
		ntfs_index_ctx_put(icx);
		return -ENOMEM;
	}
	memcpy(copy, icx->entry, len);
	/* The block's disk location, via the $INDEX_ALLOCATION runs. */
	err = attr_coords(ctx->vol, icx->ia_ni,
			  block_vcn * (u64)icx->block_size,
			  &vcn, &cluster_off, &page_lcn);
	if (err) {
		ntfs_index_ctx_put(icx);
		kfree(copy);
		return err;
	}
	/* Open the directory's $INDEX_ALLOCATION in the writer, so the
	 * staged record has a target the replay can resolve. */
	err = ntfs_log_writer_open_attr(ctx->vol->log_writer,
					AT_INDEX_ALLOCATION,
					dir_ni->mft_no,
					le16_to_cpu(dir_mrec->sequence_number),
					I30, 4, &attr_id);
	/* Capture the block size before putting the context (the
	 * stamp recording below needs it). */
	{
		u32 block_size = icx->block_size;

		ntfs_index_ctx_put(icx);
		if (err) {
			kfree(copy);
			return err;
		}
		err = ntfs_log_txn_add_index_allocation(ctx->t, attr_id,
							vcn, cluster_off, page_lcn,
							0, entry_off,
							copy, len);
		kfree(copy);
		if (!err)
			record_stamp_ib(ctx, dir_ni->mft_no, block_vcn,
					block_size);
		return err;
	}
}

/*
 * resolve_index_root / resolve_index_allocation are defined below
 * (after ntfs_journal_create_index); snapshot_index_root needs the
 * root resolver too (round 138), so they are forward-declared here
 * as well as in the block below the snapshot.
 */
static int resolve_index_root(struct ntfs_inode *dir_ni,
			      const struct mft_record *dir_mrec,
			      const struct attr_record **attr_out,
			      u16 *attr_off_out, u64 *mft_no_out,
			      struct ntfs_attr_search_ctx **ctx_out);
static int resolve_index_allocation(struct ntfs_inode *dir_ni,
				    const struct mft_record *dir_mrec,
				    const struct attr_record **attr_out,
				    u16 *attr_off_out, u64 *mft_no_out,
				    struct ntfs_attr_search_ctx **ctx_out);

/*
 * Snapshot the parent directory @dir_ni's $INDEX_ROOT $I30 value
 * before the add (round 63, F23): if the add spills the root into a
 * fresh $INDEX_ALLOCATION block, the spill staging needs the pre-spill
 * root bytes for the UpdateResidentValue record of the root shrink.
 * Only taken when the parent has no $INDEX_ALLOCATION — otherwise no
 * spill can occur and nothing is snapshotted (returns 0, snap_root_ok
 * stays false). The caller holds dir_ni->mrec_lock; the record is
 * mapped only for the copy. Returns -ENOENT when the root cannot be
 * described (missing or non-resident); the caller then aborts and
 * proceeds unjournaled.
 */
static int snapshot_index_root_ctx(struct ntfs_index_stage_ctx *ctx,
				     struct ntfs_inode *dir_ni)
{
	struct mft_record *mrec;
	const struct attr_record *a;
	const u8 *value;
	u32 vlen;
	u16 off = 0;
	u8 *copy;

	if (!ctx || !ctx->snap)
		return -EINVAL;
	mrec = map_mft_record(dir_ni);
	if (IS_ERR(mrec))
		return PTR_ERR(mrec);
	/* $INDEX_ALLOCATION already present: no spill can occur.
	 * Resolve through the $ATTRIBUTE_LIST (round 136): the
	 * first segment is not always in the base record (D14
	 * relocation) — a base-record lookup misses the $IA
	 * entirely, the snapshot then looks for the $INDEX_ROOT
	 * in the base record too, fails -ENOENT, and the whole
	 * create goes unjournaled. */
	if (NInoAttrList(dir_ni)) {
		u64 first_mref, first_vcn;
		int lerr = ia_first_segment(dir_ni, &first_mref,
					    &first_vcn);

		if (!lerr)
			goto out;
		if (lerr != -ENOENT) {
			unmap_mft_record(dir_ni);
			return -ENOENT;
		}
	} else if (find_attr(mrec, AT_INDEX_ALLOCATION, I30, 4, NULL)) {
		goto out;
	}
	/* Resolve the root through the $ATTRIBUTE_LIST (round 138,
	 * G66 spill-path follow-up): the root may live in an extent
	 * record (D14 relocation — on foreign volumes the base
	 * record fills with security descriptors/EAs/streams and
	 * the root moves out). A base-only lookup fails -ENOENT
	 * here and the whole create goes unjournaled. The value
	 * bytes are copied before the search context is put (it
	 * maps the extent record). */
	{
		struct ntfs_attr_search_ctx *rctx = NULL;
		u64 root_mft_no = 0;
		int rerr;

		rerr = resolve_index_root(dir_ni, mrec, &a, &off,
					  &root_mft_no, &rctx);
		if (rerr) {
			unmap_mft_record(dir_ni);
			return -ENOENT;
		}
		if (!a || a->non_resident) {
			if (rctx)
				ntfs_attr_put_search_ctx(rctx);
			unmap_mft_record(dir_ni);
			return -ENOENT;
		}
		value = (const u8 *)a +
			le16_to_cpu(a->data.resident.value_offset);
		vlen = le32_to_cpu(a->data.resident.value_length);
		copy = kmalloc(vlen ? vlen : 1, GFP_NOFS);
		if (!copy) {
			if (rctx)
				ntfs_attr_put_search_ctx(rctx);
			unmap_mft_record(dir_ni);
			return -ENOMEM;
		}
		memcpy(copy, value, vlen);
		ctx->snap->snap_root = copy;
		ctx->snap->snap_root_len = vlen;
		ctx->snap->snap_root_mft_no = root_mft_no;
		ctx->snap->snap_root_ok = true;
		if (rctx)
			ntfs_attr_put_search_ctx(rctx);
	}
	/* The directory's $ATTRIBUTE_LIST value (round 138): the
	 * spill adds the $INDEX_ALLOCATION + $BITMAP to the
	 * directory, and when the directory has a list those two
	 * entries must be journaled too — otherwise the replay
	 * restores the attributes but not the list, and the
	 * directory is corrupt (the $IA unfindable). Copied from
	 * the in-memory list, which is complete whether the
	 * on-disk list is resident or not, with the list
	 * attribute's sizes: the staging requires the value to
	 * still fit the snapshot's clusters (no realloc). The
	 * $ATTRIBUTE_LIST attribute itself lives in the base
	 * record by definition. A missing capture (allocation
	 * failure) leaves the fields unset and the staging
	 * aborts. */
	if (NInoAttrList(dir_ni) && dir_ni->attr_list &&
	    dir_ni->attr_list_size >= 26) {
		u8 *lcopy = kmalloc(dir_ni->attr_list_size, GFP_NOFS);

		if (lcopy) {
			const struct attr_record *a_list;

			memcpy(lcopy, dir_ni->attr_list,
			       dir_ni->attr_list_size);
			ctx->snap->snap_spill_dir_list = lcopy;
			ctx->snap->snap_spill_dir_list_len =
				dir_ni->attr_list_size;
			ctx->snap->snap_spill_list_present = true;
			a_list = find_attr(mrec, AT_ATTRIBUTE_LIST,
					   NULL, 0, NULL);
			if (a_list && a_list->non_resident) {
				ctx->snap->snap_spill_list_nonresident = true;
				ctx->snap->snap_spill_list_alloc = le64_to_cpu(
					a_list->data.non_resident.allocated_size);
				ctx->snap->snap_spill_list_data = le64_to_cpu(
					a_list->data.non_resident.data_size);
				ctx->snap->snap_spill_list_init = le64_to_cpu(
					a_list->data.non_resident.initialized_size);
			}
		}
	}
out:
	unmap_mft_record(dir_ni);
	return 0;
}

/* Create-carrier wrapper (round 265, R261 phase 1a): the public
 * signature is unchanged; the snapshot itself is carrier-agnostic. */
int ntfs_journal_snapshot_index_root(struct ntfs_journal_txn *t,
				     struct ntfs_inode *dir_ni)
{
	struct ntfs_index_stage_ctx ctx;

	if (!t)
		return -EINVAL;
	create_index_ctx(t, &ctx);
	return snapshot_index_root_ctx(&ctx, dir_ni);
}


/*
 * resolve_index_root / resolve_index_allocation (defined below, after
 * ntfs_journal_create_index): find an attribute and the record
 * holding it, following the $ATTRIBUTE_LIST to an extent record when
 * the base record does not hold it.
 */
static int resolve_index_root(struct ntfs_inode *dir_ni,
			      const struct mft_record *dir_mrec,
			      const struct attr_record **attr_out,
			      u16 *attr_off_out, u64 *mft_no_out,
			      struct ntfs_attr_search_ctx **ctx_out);
static int resolve_index_allocation(struct ntfs_inode *dir_ni,
				    const struct mft_record *dir_mrec,
				    const struct attr_record **attr_out,
				    u16 *attr_off_out, u64 *mft_no_out,
				    struct ntfs_attr_search_ctx **ctx_out);

/*
 * Count the $INDEX_ALLOCATION $I30 segments in @dir_ni's
 * Find the $INDEX_ALLOCATION $I30 segment with the highest
 * lowest_vcn — the LAST segment (round 90, G48). A split grows
 * the last segment: ntfs_ibm_get_free allocates the lowest free
 * vcn, and a split's new block is appended after the last run
 * (or extends it, or fills a freed hole inside the last
 * segment's range — all shapes the pairs diff describes). The
 * single-segment path staged the FIRST segment's pairs/sizes,
 * which is the last segment only while the IA fits in one
 * record; once the IA spans segments the snapshot refused
 * outright (round 89: 905 refusals in F28 phase N, IA
 * 2-segment from ~n01135, every later mkdir unjournaled).
 * Fills *mref_out (the record holding the last segment — the
 * base record when there is no list) and *lowest_vcn_out.
 * Returns 0, -ENOENT when the IA is not listed at all, or
 * -EIO on a malformed list. The in-memory list is kept in sync
 * with the record by the list-maintenance code (as
 * resolve_mft_attr_segs relies on for $MFT). The caller holds
 * dir_ni->mrec_lock and the log_txn_lock serialises creates,
 * so the list cannot change under the walk.
 *
 * Limitation (honest): a split reusing a freed vcn in a
 * NON-last segment fills a hole in that segment's pairs, not
 * the last segment's — the staging then sees no growth in the
 * last segment and aborts to unjournaled, as before. The
 * sizes are NOT subject to this: they live in the first
 * segment and are snapshotted/staged from there (round 90,
 * G48), so only the pairs are last-segment-scoped.
 */
static int ia_last_segment(struct ntfs_inode *dir_ni, u64 *mref_out,
			   u64 *lowest_vcn_out)
{
	u8 *al;
	u32 size, p = 0;
	u64 best_mref = 0, best_vcn = 0;
	bool found = false;

	if (!NInoAttrList(dir_ni)) {
		*mref_out = dir_ni->mft_no;
		*lowest_vcn_out = 0;
		return 0;
	}
	al = dir_ni->attr_list;
	size = dir_ni->attr_list_size;
	if (!al || size < 26)
		return -EIO;
	while (p + 26 <= size) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(al + p);
		u16 elen = le16_to_cpu(e->length);

		if (elen < 26 || (elen & 7) || p + elen > size)
			return -EIO;
		if (le32_to_cpu(e->type) == le32_to_cpu(AT_INDEX_ALLOCATION) &&
		    e->name_length == 4 &&
		    e->name_offset >= 26 &&
		    e->name_offset + 4 * 2 <= elen &&
		    !memcmp(al + p + e->name_offset, I30, 4 * 2)) {
			u64 vcn = le64_to_cpu(e->lowest_vcn);

			if (!found || vcn > best_vcn) {
				best_vcn = vcn;
				best_mref = MREF_LE(e->mft_reference);
				found = true;
			}
		}
		p += elen;
	}
	if (!found)
		return -ENOENT;
	*mref_out = best_mref;
	*lowest_vcn_out = best_vcn;
	return 0;
}

/*
 * Find the $INDEX_ALLOCATION $I30 segment with the lowest
 * lowest_vcn — the FIRST segment (round 135, G66 SPLIT). The
 * whole-attribute sizes (allocated/initialized/data) live in
 * the first segment (lowest_vcn 0), but that segment is not
 * always in the base record: once the base fills, the
 * $INDEX_ALLOCATION's first segment can itself be relocated
 * to an extent record (D14), and the base then holds a later
 * segment. A base-record lookup for lowest_vcn 0 then fails
 * -ENOENT even though the segment exists. The mirror of
 * ia_last_segment, picking the minimum lowest_vcn; the caller
 * requires it to be 0. Same locking as ia_last_segment (the
 * caller holds dir_ni->mrec_lock; the in-memory list is kept
 * in sync with the record).
 */
static int ia_first_segment(struct ntfs_inode *dir_ni, u64 *mref_out,
			    u64 *lowest_vcn_out)
{
	u8 *al;
	u32 size, p = 0;
	u64 best_mref = 0, best_vcn = 0;
	bool found = false;

	if (!NInoAttrList(dir_ni)) {
		*mref_out = dir_ni->mft_no;
		*lowest_vcn_out = 0;
		return 0;
	}
	al = dir_ni->attr_list;
	size = dir_ni->attr_list_size;
	if (!al || size < 26)
		return -EIO;
	while (p + 26 <= size) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(al + p);
		u16 elen = le16_to_cpu(e->length);

		if (elen < 26 || (elen & 7) || p + elen > size)
			return -EIO;
		if (le32_to_cpu(e->type) == le32_to_cpu(AT_INDEX_ALLOCATION) &&
		    e->name_length == 4 &&
		    e->name_offset >= 26 &&
		    e->name_offset + 4 * 2 <= elen &&
		    !memcmp(al + p + e->name_offset, I30, 4 * 2)) {
			u64 vcn = le64_to_cpu(e->lowest_vcn);

			if (!found || vcn < best_vcn) {
				best_vcn = vcn;
				best_mref = MREF_LE(e->mft_reference);
				found = true;
			}
		}
		p += elen;
	}
	if (!found)
		return -ENOENT;
	*mref_out = best_mref;
	*lowest_vcn_out = best_vcn;
	return 0;
}

/*
 * snapshot_index_block - read one $INDEX_ALLOCATION block's
 * deprotected bytes for the split snapshot (round 145): the
 * ancestor-chain loop's per-block read, factored out of the
 * parent/grandparent copies it replaces. Returns 0 with
 * @copy_out holding a kmalloc'd block_size buffer, or an errno
 * (the buffer is freed internally on failure).
 */
static int snapshot_index_block(struct ntfs_index_context *icx,
				u64 vcn, u8 **copy_out)
{
	u8 *copy;
	u32 used;
	s64 nread;
	int err;

	copy = kmalloc(icx->block_size, GFP_NOFS);
	if (!copy)
		return -ENOMEM;
	nread = ntfs_inode_attr_pread(VFS_I(icx->ia_ni),
				      (s64)vcn * (s64)icx->block_size,
				      (s64)icx->block_size, copy);
	if (nread != (s64)icx->block_size) {
		kfree(copy);
		return -ENOENT;
	}
	err = post_read_mst_fixup((struct ntfs_record *)copy,
				  icx->block_size);
	if (err) {
		kfree(copy);
		return err;
	}
	used = (u32)offsetof(struct index_block, index) +
		le32_to_cpu(((const struct index_block *)copy)->index.index_length);
	if (le32_to_cpu(((const struct index_block *)copy)->magic) !=
	    LFS_MAGIC_INDX ||
	    used > (u32)icx->block_size ||
	    le32_to_cpu(((const struct index_block *)copy)->index.index_length) <
	    le32_to_cpu(((const struct index_block *)copy)->index.entries_offset)) {
		kfree(copy);
		return -ENOENT;
	}
	*copy_out = copy;
	return 0;
}

/*
 * Snapshot the parent directory @dir_ni's pre-split index state
 * before the add (round 88, G33): if the add splits an
 * $INDEX_ALLOCATION block, the split staging needs the pre-split
 * $INDEX_ROOT bytes (median record's undo), the $INDEX_ALLOCATION
 * pairs+sizes (pairs/sizes records' undos) and the target leaf
 * block's bytes (old-block record's undo). Only taken when the
 * parent HAS an $INDEX_ALLOCATION — otherwise no split can occur
 * and nothing is snapshotted (returns 0, snap_split_ok stays
 * false). The caller holds dir_ni->mrec_lock; the record is
 * mapped only for the copies, and the lookup runs before the add
 * while nothing else can move the index (the log_txn_lock
 * serialises creates). Returns -ENOENT when the state cannot be
 * described (multi-segment IA, extent-record root/IA the
 * resolvers cannot reach, lookup failure, unreadable block);
 * the caller then aborts and proceeds unjournaled. A snapshot
 * failure never stages a half-described split: snap_split_ok is
 * set only at the very end, on full success.
 */
static int snapshot_index_split_ctx(struct ntfs_index_stage_ctx *ctx,
				      struct ntfs_inode *dir_ni,
				      const struct file_name_attr *fn,
				      u32 fn_len)
{
	struct mft_record *mrec;
	const struct attr_record *a_root, *a_ia;
	const u8 *value;
	u32 vlen, used;
	u16 off = 0;
	u64 root_mft_no = 0, ia_mft_no = 0, target_vcn;
	u8 *copy;
	struct ntfs_attr_search_ctx *root_ctx = NULL, *ia_ctx = NULL;
	struct ntfs_index_context *icx = NULL;
	s64 nread;
	int err;

	if (!ctx || !ctx->snap)
		return -EINVAL;
	mrec = map_mft_record(dir_ni);
	if (IS_ERR(mrec))
		return PTR_ERR(mrec);
	/* No $INDEX_ALLOCATION: no split can occur (a first spill is
	 * the root snapshot's case). Resolve through the
	 * $ATTRIBUTE_LIST (round 136): the first segment is not
	 * always in the base record (D14 relocation) — a
	 * base-record lookup misses the $IA entirely, the
	 * snapshot is skipped, and the split goes unjournaled. */
	if (NInoAttrList(dir_ni)) {
		u64 first_mref, first_vcn;
		int lerr = ia_first_segment(dir_ni, &first_mref,
					    &first_vcn);

		if (lerr == -ENOENT) {
			unmap_mft_record(dir_ni);
			return 0;
		}
		if (lerr) {
			unmap_mft_record(dir_ni);
			return -ENOENT;
		}
	} else if (!find_attr(mrec, AT_INDEX_ALLOCATION, I30, 4, NULL)) {
		unmap_mft_record(dir_ni);
		return 0;
	}
	/* Multi-segment IA (round 90, G48): the split grows the LAST
	 * segment, and resolve_index_allocation below resolves it.
	 * The single-segment refusal this replaced lost 905 mkdirs
	 * in F28 phase N. */
	/* Collation pre-check (same as stage_index_entry_allocation):
	 * an illegal name must not reach the lookup. */
	if (ntfs_collate(dir_ni->vol, COLLATION_FILE_NAME,
			 fn, fn_len, fn, fn_len) == -EINVAL) {
		unmap_mft_record(dir_ni);
		return -ENOENT;
	}
	/* The root value (median record's undo). Resolve through the
	 * $ATTRIBUTE_LIST: the root may live in an extent record
	 * (round 87, G32). */
	err = resolve_index_root(dir_ni, mrec, &a_root, &off,
				 &root_mft_no, &root_ctx);
	if (err)
		goto out_unmap;
	value = (const u8 *)a_root +
		le16_to_cpu(a_root->data.resident.value_offset);
	vlen = le32_to_cpu(a_root->data.resident.value_length);
	if (!vlen) {
		err = -ENOENT;
		goto out_unmap;
	}
	copy = kmalloc(vlen, GFP_NOFS);
	if (!copy) {
		err = -ENOMEM;
		goto out_unmap;
	}
	memcpy(copy, value, vlen);
	ctx->snap->snap_split_root = copy;
	ctx->snap->snap_split_root_len = vlen;
	ctx->snap->snap_split_root_off = off;
	ctx->snap->snap_split_root_mft_no = root_mft_no;
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	root_ctx = NULL;
	/* The IA pairs+sizes (pairs/sizes records' undos). Resolve
	 * the same way; the pairs live in the record the resolver
	 * returns (base or extent). */
	err = resolve_index_allocation(dir_ni, mrec, &a_ia, &off,
				       &ia_mft_no, &ia_ctx);
	if (err)
		goto out_unmap;
	err = snapshot_mft_attr(ia_ctx ? ia_ctx->mrec : mrec,
				AT_INDEX_ALLOCATION, I30, 4, (u64)-1,
				&ctx->snap->snap_split_ia);
	if (!err) {
		ctx->snap->snap_split_ia.mft_no = ia_mft_no;
		ctx->snap->snap_split_ia.lowest_vcn =
			le64_to_cpu(a_ia->data.non_resident.lowest_vcn);
	}
	/* The last-segment record's full bytes (round 95, G40b):
	 * the Deallocate undo payload if the segment is removed
	 * mid-transaction. Captured here, at snapshot time, while
	 * the record still holds the segment — ia_ctx->mrec is
	 * the mapped record. Only when the last segment lives in
	 * an extent record; in the base record
	 * snap_split_base_rec already covers it. A missing
	 * capture (allocation failure) forces an abort at stage
	 * time — the replacement cannot be staged without its
	 * undo bytes. */
	if (!err && ia_mft_no != dir_ni->mft_no && ia_ctx &&
	    ia_ctx->mrec) {
		u32 seg_used = le32_to_cpu(ia_ctx->mrec->bytes_in_use);

		if (seg_used <= ctx->vol->mft_record_size) {
			u8 *scopy = kmalloc(seg_used, GFP_NOFS);

			if (scopy) {
				memcpy(scopy, ia_ctx->mrec, seg_used);
				ctx->snap->snap_split_ia_seg_rec = scopy;
				ctx->snap->snap_split_ia_seg_rec_len = seg_used;
			}
		}
	}
	if (ia_ctx)
		ntfs_attr_put_search_ctx(ia_ctx);
	ia_ctx = NULL;
	if (err)
		goto out_unmap;
	/* The IA sizes from the FIRST segment (round 90, G48): the
	 * whole-attribute sizes live there (lowest_vcn 0); the
	 * last segment carries 0. The staging's sizes record
	 * targets the first segment. Resolve it through the
	 * $ATTRIBUTE_LIST (round 136, G66 SPLIT follow-up): the
	 * first segment is not always in the base record (D14
	 * relocation) — a base-record snapshot fails -ENOENT
	 * there and the create aborts unjournaled. */
	{
		struct ntfs_attr_search_ctx *first_ctx = NULL;
		const struct attr_record *a_first = NULL;
		u16 first_off = 0;
		u64 first_mft_no = 0;

		err = resolve_index_allocation_first(dir_ni, mrec,
						     &a_first, &first_off,
						     &first_mft_no,
						     &first_ctx);
		if (!err)
			err = snapshot_mft_attr(first_ctx ?
						first_ctx->mrec : mrec,
						AT_INDEX_ALLOCATION, I30, 4,
						0,
						&ctx->snap->snap_split_ia_first);
		if (!err) {
			ctx->snap->snap_split_ia_first.mft_no = first_mft_no;
			ctx->snap->snap_split_ia_first.lowest_vcn = 0;
		}
		if (first_ctx)
			ntfs_attr_put_search_ctx(first_ctx);
	}
	if (err)
		goto out_unmap;
	/* Every $IA segment's pairs (round 147, S5b): the
	 * validator compares the whole-attribute map, so a
	 * >2-segment $IA needs every segment's pairs at snapshot
	 * time. Best-effort: on any failure the array is left
	 * empty (nsegs 0) and the validator keeps its 2-segment
	 * cap — the create then proceeds unjournaled exactly as
	 * before, never half-journaled. The base-record segment
	 * comes from the already-mapped mrec; extent segments
	 * are mapped one at a time. */
	{
		u64 seg_mrefs[NTFS_JOURNAL_MAX_MFT_SEGS];
		u64 seg_vcns[NTFS_JOURNAL_MAX_MFT_SEGS];
		int nseg, i, cerr = 0;

		nseg = r95_live_ia_segs(dir_ni, seg_mrefs, seg_vcns,
					NTFS_JOURNAL_MAX_MFT_SEGS);
		if (nseg > 0) {
			for (i = 0; i < nseg; i++) {
				struct ntfs_inode *seg_ni = NULL;
				struct mft_record *seg_m;
				bool mapped = false;

				ctx->snap->snap_split_ia_segs[i].pairs = NULL;
				if (MREF(seg_mrefs[i]) == dir_ni->mft_no) {
					seg_m = mrec;
				} else {
					/* The extent belongs to the
					 * DIRECTORY: map it with dir_ni
					 * as base (as r95_fetch_seg_pairs
					 * does). Mapping it through
					 * $MFT's map_mft_seg_record would
					 * attach the directory's extent
					 * record to $MFT's extent list
					 * and corrupt $MFT growth (later
					 * $MFT extensions fail -EEXIST,
					 * "already has attribute list"). */
					seg_m = map_extent_mft_record(dir_ni,
							seg_mrefs[i],
							&seg_ni);
					if (IS_ERR(seg_m)) {
						cerr = PTR_ERR(seg_m);
						break;
					}
					mapped = true;
				}
				cerr = snapshot_mft_attr(seg_m,
							 AT_INDEX_ALLOCATION,
							 I30, 4, seg_vcns[i],
							 &ctx->snap->snap_split_ia_segs[i]);
				if (mapped)
					unmap_extent_mft_record(seg_ni);
				if (cerr)
					break;
				ctx->snap->snap_split_ia_segs[i].mft_no =
					MREF(seg_mrefs[i]);
				ctx->snap->snap_split_ia_segs[i].lowest_vcn =
					seg_vcns[i];
			}
			if (cerr) {
				while (i-- > 0)
					free_snapshot(
						&ctx->snap->snap_split_ia_segs[i]);
				ctx->snap->snap_split_ia_nsegs = 0;
			} else {
				ctx->snap->snap_split_ia_nsegs = nseg;
			}
		}
	}
	/* The target leaf block: where the entry would go without a
	 * split. The lookup must miss (-ENOENT) and position the
	 * context at a leaf block, not the root. */
	icx = ntfs_index_ctx_get(dir_ni, I30, 4);
	if (!icx) {
		err = -ENOMEM;
		goto out_unmap;
	}
	err = ntfs_index_lookup(fn, fn_len, icx);
	if (err != -ENOENT || !icx->ib || !icx->ia_ni || icx->is_in_root) {
		err = -ENOENT;
		goto out_unmap;
	}
	target_vcn = le64_to_cpu(icx->ib->index_block_vcn);
	copy = kmalloc(icx->block_size, GFP_NOFS);
	if (!copy) {
		err = -ENOMEM;
		goto out_unmap;
	}
	/* The page cache holds the USA-protected bytes; the staged
	 * record must carry the deprotected bytes (as the spill's
	 * icx->ib copy does — the replay re-protects on write). */
	nread = ntfs_inode_attr_pread(VFS_I(icx->ia_ni),
				      (s64)target_vcn * (s64)icx->block_size,
				      (s64)icx->block_size, copy);
	if (nread != (s64)icx->block_size) {
		kfree(copy);
		err = -ENOENT;
		goto out_unmap;
	}
	err = post_read_mst_fixup((struct ntfs_record *)copy,
				  icx->block_size);
	if (err) {
		kfree(copy);
		err = -ENOENT;
		goto out_unmap;
	}
	/* The block must be a well-formed index block; a torn or
	 * foreign block is not a snapshot to stage from. */
	used = (u32)offsetof(struct index_block, index) +
		le32_to_cpu(((const struct index_block *)copy)->index.index_length);
	if (le32_to_cpu(((const struct index_block *)copy)->magic) !=
	    LFS_MAGIC_INDX ||
	    used > (u32)icx->block_size ||
	    le32_to_cpu(((const struct index_block *)copy)->index.index_length) <
	    le32_to_cpu(((const struct index_block *)copy)->index.entries_offset)) {
		kfree(copy);
		err = -ENOENT;
		goto out_unmap;
	}
	/* The ancestor blocks (round 145): the full chain from
	 * the leaf's parent upward, so a cascade of any depth can
	 * be staged. The lookup's parent stack gives each vcn:
	 * anc[k] is parent_vcn[pindex-1-k] (anc[0] the parent,
	 * anc[1] the grandparent). When the parent is the
	 * $INDEX_ROOT (pindex 1) there is no ancestor block and
	 * the root value snapshot above covers it. Each block is
	 * read like the target leaf (pread + MST fixup +
	 * well-formed check); a failure aborts the snapshot and
	 * the split goes unjournaled, as before. */
	{
		s64 pvcn = icx->parent_vcn[icx->pindex - 1];
		int k;

		ctx->snap->snap_split_nanc = 0;
		if (pvcn == VCN_INDEX_ROOT_PARENT) {
			ctx->snap->snap_split_parent_is_root = true;
		} else {
			ctx->snap->snap_split_parent_is_root = false;
			if (icx->pindex - 1 > R145_MAX_ANC) {
				kfree(copy);
				err = -ENOENT;
				goto out_unmap;
			}
			for (k = 0; k < icx->pindex - 1; k++) {
				s64 vcn =
					icx->parent_vcn[icx->pindex - 1 - k];
				u8 *acopy;

				if (vcn == VCN_INDEX_ROOT_PARENT ||
				    vcn < 0) {
					kfree(copy);
					err = -ENOENT;
					goto out_unmap;
				}
				err = snapshot_index_block(
					icx, (u64)vcn, &acopy);
				if (err) {
					kfree(copy);
					goto out_unmap;
				}
				ctx->snap->snap_split_anc[k] = acopy;
				ctx->snap->snap_split_anc_vcn[k] = (u64)vcn;
				ctx->snap->snap_split_nanc = k + 1;
			}
		}
	}
	ctx->snap->snap_split_blk = copy;
	ctx->snap->snap_split_blk_vcn = target_vcn;
	ctx->snap->snap_split_pindex = icx->pindex;
	/* The base record's full bytes (round 94, G40a): the
	 * Deallocate undo payload if the root relocates
	 * mid-transaction. Captured here, at snapshot time, while
	 * the record is still in its pre-transaction layout. A
	 * missing capture (allocation failure) forces an abort at
	 * stage time — the replacement cannot be staged without
	 * its undo bytes. */
	{
		u32 rec_used = le32_to_cpu(mrec->bytes_in_use);

		if (rec_used <= ctx->vol->mft_record_size) {
			u8 *rcopy = kmalloc(rec_used, GFP_NOFS);

			if (rcopy) {
				memcpy(rcopy, mrec, rec_used);
				ctx->snap->snap_split_base_rec = rcopy;
				ctx->snap->snap_split_base_rec_len = rec_used;
			}
		}
	}
	/* The directory's $ATTRIBUTE_LIST value (round 95, G40b):
	 * the snapshot segment list is walked from here. Copied
	 * from the in-memory list, which is complete whether the
	 * on-disk list is resident or not. A missing capture
	 * (allocation failure) forces the validator to treat the
	 * directory as single-segment and abort any segment move. */
	if (NInoAttrList(dir_ni) && dir_ni->attr_list &&
	    dir_ni->attr_list_size >= 26) {
		u8 *lcopy = kmalloc(dir_ni->attr_list_size, GFP_NOFS);

		if (lcopy) {
			memcpy(lcopy, dir_ni->attr_list,
			       dir_ni->attr_list_size);
			ctx->snap->snap_split_dir_list = lcopy;
			ctx->snap->snap_split_dir_list_len =
				dir_ni->attr_list_size;
		}
	}
	/* The directory's $INDEX_ALLOCATION $BITMAP value + pairs
	 * (round 96, G40c): the pre-transaction bitmap bytes (the
	 * undo payload for the non-resident bytes record) and, when
	 * already non-resident, its mapping pairs (the validator
	 * compares the decoded runs against the live ones). Resident:
	 * copy the value from the record. Non-resident: copy the
	 * pairs from the record and read the value via pread through
	 * the attribute inode. A missing capture (no bitmap,
	 * allocation failure, or unreadable value) leaves
	 * snap_split_bmp NULL and the split aborts at stage time. */
	{
		const struct attr_record *a_bmp = NULL;
		u16 bmp_off = 0;
		u64 bmp_mft_no = 0;
		struct ntfs_attr_search_ctx *bmp_ctx = NULL;

		if (!resolve_index_bitmap(dir_ni, mrec, &a_bmp,
					  &bmp_off, &bmp_mft_no,
					  &bmp_ctx)) {
			u16 bmp_voff =
				le16_to_cpu(a_bmp->data.resident.value_offset);
			u32 bmp_vlen =
				le32_to_cpu(a_bmp->data.resident.value_length);

			if (bmp_vlen > 0 && bmp_vlen <= 65536 &&
			    bmp_voff + bmp_vlen <=
			    le32_to_cpu(a_bmp->length)) {
				u8 *bcopy = kmalloc(bmp_vlen, GFP_NOFS);

				if (bcopy) {
					memcpy(bcopy,
					       (const u8 *)a_bmp + bmp_voff,
					       bmp_vlen);
					ctx->snap->snap_split_bmp = bcopy;
					ctx->snap->snap_split_bmp_len = bmp_vlen;
					ctx->snap->snap_split_bmp_nonresident = false;
					ctx->snap->snap_split_bmp_mft_no = bmp_mft_no;
				}
			}
		} else if (!resolve_index_bitmap_nonresident(
					dir_ni, mrec, &a_bmp, &bmp_off,
					&bmp_mft_no, &bmp_ctx)) {
			u64 bmp_dsz =
				le64_to_cpu(a_bmp->data.non_resident.data_size);
			u16 bmp_poff =
				le16_to_cpu(a_bmp->data.non_resident.mapping_pairs_offset);
			u32 bmp_alen = le32_to_cpu(a_bmp->length);

			if (bmp_dsz > 0 && bmp_dsz <= 65536 &&
			    bmp_poff < bmp_alen) {
				u8 *bcopy = kmalloc(bmp_dsz, GFP_NOFS);
				u8 *pcopy =
					kmalloc(bmp_alen - bmp_poff, GFP_NOFS);

				if (bcopy && pcopy) {
					struct inode *bmp_vi;
					s64 bmp_nread = -1;

					memcpy(pcopy,
					       (const u8 *)a_bmp + bmp_poff,
					       bmp_alen - bmp_poff);
					bmp_vi = ntfs_attr_iget(
						VFS_I(dir_ni),
						AT_BITMAP, I30, 4);
					if (!IS_ERR(bmp_vi)) {
						/* G64 (round 123): the
						 * create-staging caller
						 * holds the directory's
						 * base lock, so the
						 * bitmap pread takes no
						 * lock (plain pread would
						 * deadlock on the
						 * self-hold after the
						 * G64 retarget). */
						bmp_nread =
							ntfs_inode_attr_pread_locked(
								bmp_vi, 0,
								(s64)bmp_dsz,
								bcopy);
						iput(bmp_vi);
					}
					if (bmp_nread == (s64)bmp_dsz) {
						ctx->snap->snap_split_bmp = bcopy;
						ctx->snap->snap_split_bmp_len =
							(u32)bmp_dsz;
						ctx->snap->snap_split_bmp_nonresident =
							true;
						ctx->snap->snap_split_bmp_pairs =
							pcopy;
						ctx->snap->snap_split_bmp_pairs_len =
							(u16)(bmp_alen - bmp_poff);
						ctx->snap->snap_split_bmp_lowest_vcn =
							le64_to_cpu(a_bmp->data.non_resident.lowest_vcn);
						ctx->snap->snap_split_bmp_mft_no =
							bmp_mft_no;
						bcopy = NULL;
						pcopy = NULL;
					}
				}
				kfree(bcopy);
				kfree(pcopy);
			}
		}
		if (bmp_ctx)
			ntfs_attr_put_search_ctx(bmp_ctx);
	}
	ctx->snap->snap_split_ok = true;
	err = 0;
out_unmap:
	if (icx)
		ntfs_index_ctx_put(icx);
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	if (ia_ctx)
		ntfs_attr_put_search_ctx(ia_ctx);
	unmap_mft_record(dir_ni);
	return err;
}

/* Create-carrier wrapper (round 265, R261 phase 1a). */
int ntfs_journal_snapshot_index_split(struct ntfs_journal_txn *t,
				      struct ntfs_inode *dir_ni,
				      const struct file_name_attr *fn,
				      u32 fn_len)
{
	struct ntfs_index_stage_ctx ctx;

	if (!t)
		return -EINVAL;
	create_index_ctx(t, &ctx);
	return snapshot_index_split_ctx(&ctx, dir_ni, fn, fn_len);
}


/*
 * resolve_index_root - find the parent's $INDEX_ROOT $I30 and the
 * record holding it (round 87, G32).
 *
 * The $INDEX_ROOT usually lives in the parent's base record, but
 * when that record is full it is relocated to an extent record
 * (D14 relocation). find_attr() scans one record only, so a create
 * into such a directory returned -ENOENT here and the transaction
 * aborted — the create proceeded unjournaled, and a crash left the
 * index entry (and the $Bitmap bits) in dirty memory with no log
 * record to restore them. In the F28 fixture the root's
 * $INDEX_ROOT is in record 4944, and 1998/2000 phase-N mkdirs
 * aborted on exactly this.
 *
 * On success fills *attr_out (the $INDEX_ROOT attr record),
 * *attr_off_out (its offset in its holding record) and
 * *mft_no_out (that record's number), and *ctx_out (the search
 * context holding the extent record mapped, to release with
 * ntfs_attr_put_search_ctx once the entry copy and the
 * coordinates are taken; NULL when the attribute is in the base
 * record and no context was allocated). Returns 0, -ENOENT when
 * the attribute cannot be described, or -ENOMEM.
 */
static int resolve_index_root(struct ntfs_inode *dir_ni,
			      const struct mft_record *dir_mrec,
			      const struct attr_record **attr_out,
			      u16 *attr_off_out, u64 *mft_no_out,
			      struct ntfs_attr_search_ctx **ctx_out)
{
	u16 attr_off = 0;
	const struct attr_record *a;

	*ctx_out = NULL;
	a = find_attr(dir_mrec, AT_INDEX_ROOT, I30, 4, &attr_off);
	if (a && !a->non_resident) {
		*attr_out = a;
		*attr_off_out = attr_off;
		*mft_no_out = dir_ni->mft_no;
		return 0;
	}
	/* Not in the base record: follow the $ATTRIBUTE_LIST to the
	 * extent record holding it. The search context is created
	 * over the caller's already-mapped base record, so putting
	 * it does not unmap dir_mrec (mapped_mrec is false for a
	 * passed-in record); only the extent record it maps is
	 * released on put. */
	{
		struct ntfs_attr_search_ctx *ctx;
		int err;

		ctx = ntfs_attr_get_search_ctx(dir_ni,
					       (struct mft_record *)dir_mrec);
		if (!ctx)
			return -ENOMEM;
		err = ntfs_attr_lookup(AT_INDEX_ROOT, I30, 4,
				       CASE_SENSITIVE, 0, NULL, 0, ctx);
		if (err) {
			ntfs_attr_put_search_ctx(ctx);
			return -ENOENT;
		}
		a = ctx->attr;
		if (!a || a->non_resident) {
			ntfs_attr_put_search_ctx(ctx);
			return -ENOENT;
		}
		*attr_out = a;
		*attr_off_out = (u16)((const u8 *)a - (const u8 *)ctx->mrec);
		*mft_no_out = ctx->al_entry ?
			MREF_LE(ctx->al_entry->mft_reference) :
			dir_ni->mft_no;
		*ctx_out = ctx;
		return 0;
	}
}

/*
 * resolve_index_allocation - find the parent's $INDEX_ALLOCATION $I30
 * LAST segment and the record holding it (round 88, G33; last-segment
 * resolution round 90, G48), mirroring resolve_index_root (round 87,
 * G32).
 *
 * The $INDEX_ALLOCATION usually lives in the parent's base record,
 * but when that record is full it is relocated to an extent record
 * (D14 relocation), and when the attribute itself outgrows one
 * record it spans several segments. find_attr() scans one record
 * only, so a single-record lookup would miss it. This resolves the
 * segment with the highest lowest_vcn — the LAST segment — because
 * a split grows the last segment (its new block is appended after
 * the last run, extends it, or fills a freed hole inside its
 * range). Resolving the first segment (the round-88 behaviour,
 * lowest_vcn=0 lookup) staged the wrong segment's pairs/sizes
 * once the IA spanned records, and the snapshot refused
 * multi-segment IAs outright (round 89: 905 refusals in F28
 * phase N). On success fills *attr_out (the $INDEX_ALLOCATION
 * attr record), *attr_off_out (its offset in its holding record)
 * and *mft_no_out (that record's number), and *ctx_out (the
 * search context holding the extent record mapped, to release
 * with ntfs_attr_put_search_ctx once the values are taken; NULL
 * when the attribute is in the base record). Returns 0, -ENOENT
 * when the attribute cannot be described, or -ENOMEM.
 */
static int resolve_index_allocation(struct ntfs_inode *dir_ni,
				    const struct mft_record *dir_mrec,
				    const struct attr_record **attr_out,
				    u16 *attr_off_out, u64 *mft_no_out,
				    struct ntfs_attr_search_ctx **ctx_out)
{
	u16 attr_off = 0;
	const struct attr_record *a;
	u64 last_mref, last_vcn;
	int lerr;

	*ctx_out = NULL;
	/* The last segment, from the $ATTRIBUTE_LIST. A single
	 * segment (no list) is the base record's. */
	lerr = ia_last_segment(dir_ni, &last_mref, &last_vcn);
	if (lerr)
		return lerr;
	if (last_mref == dir_ni->mft_no) {
		a = find_attr(dir_mrec, AT_INDEX_ALLOCATION, I30, 4,
			      &attr_off);
		if (!a || !a->non_resident ||
		    le64_to_cpu(a->data.non_resident.lowest_vcn) !=
		    last_vcn)
			return -ENOENT;
		*attr_out = a;
		*attr_off_out = attr_off;
		*mft_no_out = dir_ni->mft_no;
		return 0;
	}
	/* In an extent record: follow the $ATTRIBUTE_LIST to the
	 * segment holding the last vcn (same shape as
	 * resolve_index_root). */
	{
		struct ntfs_attr_search_ctx *ctx;
		int err;

		ctx = ntfs_attr_get_search_ctx(dir_ni,
					       (struct mft_record *)dir_mrec);
		if (!ctx)
			return -ENOMEM;
		err = ntfs_attr_lookup(AT_INDEX_ALLOCATION, I30, 4,
				       CASE_SENSITIVE, (s64)last_vcn,
				       NULL, 0, ctx);
		if (err) {
			ntfs_attr_put_search_ctx(ctx);
			return -ENOENT;
		}
		a = ctx->attr;
		if (!a || !a->non_resident ||
		    le64_to_cpu(a->data.non_resident.lowest_vcn) !=
		    last_vcn) {
			ntfs_attr_put_search_ctx(ctx);
			return -ENOENT;
		}
		*attr_out = a;
		*attr_off_out = (u16)((const u8 *)a - (const u8 *)ctx->mrec);
		*mft_no_out = ctx->al_entry ?
			MREF_LE(ctx->al_entry->mft_reference) :
			dir_ni->mft_no;
		*ctx_out = ctx;
		return 0;
	}
}

/*
 * resolve_index_allocation_first - find the parent's
 * $INDEX_ALLOCATION $I30 FIRST segment and the record holding
 * it (round 135, G66 SPLIT), the mirror of
 * resolve_index_allocation for the lowest lowest_vcn. The
 * whole-attribute sizes live in the first segment, but that
 * segment is not always in the base record (D14 relocation);
 * a base-record lookup for lowest_vcn 0 fails -ENOENT there.
 * On success fills *attr_out, *attr_off_out and *mft_no_out
 * (that record's number), and *ctx_out (the search context
 * holding the extent record mapped, to release with
 * ntfs_attr_put_search_ctx once the values are taken; NULL
 * when the attribute is in the base record). Returns 0,
 * -ENOENT when the attribute cannot be described, or -ENOMEM.
 */
static int resolve_index_allocation_first(struct ntfs_inode *dir_ni,
					  const struct mft_record *dir_mrec,
					  const struct attr_record **attr_out,
					  u16 *attr_off_out, u64 *mft_no_out,
					  struct ntfs_attr_search_ctx **ctx_out)
{
	u16 attr_off = 0;
	const struct attr_record *a;
	u64 first_mref, first_vcn;
	int lerr;

	*ctx_out = NULL;
	lerr = ia_first_segment(dir_ni, &first_mref, &first_vcn);
	if (lerr)
		return lerr;
	if (first_vcn != 0)
		return -ENOENT;
	if (first_mref == dir_ni->mft_no) {
		a = find_attr(dir_mrec, AT_INDEX_ALLOCATION, I30, 4,
			      &attr_off);
		if (!a || !a->non_resident ||
		    le64_to_cpu(a->data.non_resident.lowest_vcn) != 0)
			return -ENOENT;
		*attr_out = a;
		*attr_off_out = attr_off;
		*mft_no_out = dir_ni->mft_no;
		return 0;
	}
	{
		struct ntfs_attr_search_ctx *ctx;
		int err;

		ctx = ntfs_attr_get_search_ctx(dir_ni,
					       (struct mft_record *)dir_mrec);
		if (!ctx)
			return -ENOMEM;
		err = ntfs_attr_lookup(AT_INDEX_ALLOCATION, I30, 4,
				       CASE_SENSITIVE, (s64)0,
				       NULL, 0, ctx);
		if (err) {
			ntfs_attr_put_search_ctx(ctx);
			return -ENOENT;
		}
		a = ctx->attr;
		if (!a || !a->non_resident ||
		    le64_to_cpu(a->data.non_resident.lowest_vcn) != 0) {
			ntfs_attr_put_search_ctx(ctx);
			return -ENOENT;
		}
		*attr_out = a;
		*attr_off_out = (u16)((const u8 *)a - (const u8 *)ctx->mrec);
		*mft_no_out = ctx->al_entry ?
			MREF_LE(ctx->al_entry->mft_reference) :
			dir_ni->mft_no;
		*ctx_out = ctx;
		return 0;
	}
}

int ntfs_journal_create_index(struct ntfs_journal_txn *t,
			      struct ntfs_inode *dir_ni,
			      const struct mft_record *dir_mrec,
			      u64 child_mref,
			      const struct file_name_attr *fn,
			      u32 fn_len)
{
	const struct attr_record *a;
	const struct index_root *ir;
	const struct index_header *ih;
	const u8 *value, *entries, *end;
	const struct index_entry *e;
	u16 attr_off = 0;
	u8 *copy;
	u32 len;
	u64 vcn, page_lcn, root_mft_no;
	u16 cluster_off, entry_off;
	struct ntfs_attr_search_ctx *ctx = NULL;
	int err;

	if (!t)
		return -EINVAL;
	/* Round 87 (G32): the $INDEX_ROOT may live in an extent
	 * record, not the base record; resolve it through the
	 * $ATTRIBUTE_LIST instead of failing -ENOENT here. */
	err = resolve_index_root(dir_ni, dir_mrec, &a, &attr_off,
				 &root_mft_no, &ctx);
	if (err)
		return err;
	value = (const u8 *)a +
		le16_to_cpu(a->data.resident.value_offset);
	ir = (const struct index_root *)value;
	ih = &ir->index;
	/* entries_offset is relative to the index header, not the value.
	 * index_length is likewise measured from the index header start
	 * (dir.c: index_end = &ir->index + index_length), not from
	 * entries_offset: end is ih + index_length, and entries + the
	 * used entries fit inside it. */
	entries = (const u8 *)ih + le32_to_cpu(ih->entries_offset);
	end = (const u8 *)ih + le32_to_cpu(ih->index_length);
	if (entries < value ||
	    end > value + le32_to_cpu(a->data.resident.value_length)) {
		if (ctx)
			ntfs_attr_put_search_ctx(ctx);
		return -EINVAL;
	}
	for (e = (const struct index_entry *)entries;
	     (const u8 *)e + 16 <= end;) {
		u16 elen = le16_to_cpu(e->length);

		if (elen < 16 || (const u8 *)e + elen > end) {
			if (ctx)
				ntfs_attr_put_search_ctx(ctx);
			return -EINVAL;
		}
		if (e->flags & INDEX_ENTRY_END)
			break;
		if (le64_to_cpu(e->data.dir.indexed_file) == child_mref) {
			len = elen;
			goto found;
		}
		e = (const struct index_entry *)((const u8 *)e + elen);
	}
	/* Not in the root: the entry went to an $INDEX_ALLOCATION block.
	 * Look it up there by its $FILE_NAME key and stage the
	 * allocation record (round 53). If the lookup cannot find it,
	 * the transaction aborts as before. */
	if (ctx)
		ntfs_attr_put_search_ctx(ctx);
	{
		struct ntfs_index_stage_ctx ictx;

		create_index_ctx(t, &ictx);
		return stage_index_entry_allocation(&ictx, dir_ni,
						    dir_mrec, fn, fn_len);
	}

found:
	copy = kmalloc(len, GFP_NOFS);
	if (!copy) {
		if (ctx)
			ntfs_attr_put_search_ctx(ctx);
		return -ENOMEM;
	}
	memcpy(copy, e, len);
	/* aoff is the entry's offset from the attribute record's start. */
	entry_off = (u16)((const u8 *)e - (const u8 *)a);
	/* The holding record's $MFT page (the base record's when the
	 * root is there, the extent record's otherwise). */
	err = mft_coords(t->vol, root_mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (ctx)
		ntfs_attr_put_search_ctx(ctx);
	if (!err)
		err = ntfs_log_txn_add_index_root(t->t,
						  t->vol->log_mft_data_attr,
						  vcn, cluster_off, page_lcn,
						  attr_off, entry_off,
						  copy, len);
	kfree(copy);
	return err;
}

/*
 * Find the $R index entry for (tag, file_id) in @rp_mrec's $INDEX_ROOT
 * named "$R". The entry is a struct reparse_index: a 16-byte header,
 * the 12-byte key, a 4-byte filling. On success fills @attr_off_out
 * (the $INDEX_ROOT's offset in the record), @entry_off_out (the
 * entry's offset from the attribute record's start — the aoff the log
 * records carry), @len_out and @entry_out (the entry itself, valid
 * while @rp_mrec stays mapped). Returns -ENOENT when the entry is not
 * in the root (it lives in an $INDEX_ALLOCATION block, which this
 * phase cannot describe) and -EINVAL on a corrupt index. Shared by
 * the create staging (which adds the entry) and the unlink staging
 * (which removes it).
 */
static int find_reparse_index_entry(const struct mft_record *rp_mrec,
				    __le32 tag, u64 file_id,
				    u16 *attr_off_out, u16 *entry_off_out,
				    u32 *len_out,
				    const struct index_entry **entry_out)
{
	const struct attr_record *a;
	const struct index_root *ir;
	const struct index_header *ih;
	const u8 *value, *entries, *end;
	const struct index_entry *e;
	u16 attr_off = 0;

	a = find_attr(rp_mrec, AT_INDEX_ROOT, reparse_index_name, 2,
		      &attr_off);
	if (!a || a->non_resident)
		return -ENOENT;
	value = (const u8 *)a +
		le16_to_cpu(a->data.resident.value_offset);
	ir = (const struct index_root *)value;
	ih = &ir->index;
	entries = (const u8 *)ih + le32_to_cpu(ih->entries_offset);
	end = (const u8 *)ih + le32_to_cpu(ih->index_length);
	if (entries < value ||
	    end > value + le32_to_cpu(a->data.resident.value_length))
		return -EINVAL;
	for (e = (const struct index_entry *)entries;
	     (const u8 *)e + 16 <= end;) {
		u16 elen = le16_to_cpu(e->length);

		if (elen < 16 || (const u8 *)e + elen > end)
			return -EINVAL;
		if (e->flags & INDEX_ENTRY_END)
			break;
		if (elen < sizeof(struct reparse_index))
			return -EINVAL;
		{
			const struct reparse_index *ri =
				(const struct reparse_index *)e;

			if (ri->key.reparse_tag == tag &&
			    le64_to_cpu(ri->key.file_id) == file_id) {
				if (attr_off_out)
					*attr_off_out = attr_off;
				if (entry_off_out)
					*entry_off_out = (u16)((const u8 *)e -
							(const u8 *)a);
				if (len_out)
					*len_out = elen;
				if (entry_out)
					*entry_out = e;
				return 0;
			}
		}
		e = (const struct index_entry *)((const u8 *)e + elen);
	}
	/* Not in the root: the entry went to an $INDEX_ALLOCATION block,
	 * which Phase 2 cannot describe. */
	return -ENOENT;
}

/* Stage the two records a reparse create adds on top of a plain
 * create, in live order: the $REPARSE_POINT attribute (its value was
 * just written into the mapped record) and the $R index entry in
 * $Reparse. The $SI flags are staged separately, by
 * ntfs_journal_create_si_flags, after the $FILE_NAME is built —
 * ni->flags is only final then (devices gain FILE_ATTR_SYSTEM and
 * dir-links gain FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT when
 * __ntfs_create folds fn->file_attributes back into it).
 *
 * Returns -ENOENT when either cannot be described (the attribute
 * went to an extent, the $R entry went to an $INDEX_ALLOCATION
 * block, $Reparse cannot be found) — the caller then aborts and
 * proceeds unjournaled. */
int ntfs_journal_create_reparse(struct ntfs_journal_txn *t,
				struct ntfs_volume *vol,
				struct ntfs_inode *ni,
				const struct mft_record *mrec)
{
	const struct index_entry *e;
	struct inode *rp_vi;
	struct ntfs_inode *rp_ni;
	struct mft_record *rp_mrec;
	u64 reparse_mft_no, vcn, page_lcn;
	u16 cluster_off, attr_off = 0, entry_off;
	u8 *copy;
	u32 len;
	int err;

	if (!t)
		return -EINVAL;
	/* (1) The $REPARSE_POINT attribute, at its true offset, with
	 * the value as it stands after the reparse set. */
	err = ntfs_journal_create_attr(t, ni, mrec, AT_REPARSE_POINT,
				       AT_UNNAMED, 0);
	if (err)
		return err;

	/* (2) The $R index entry in $Reparse: find it by (tag, file_id)
	 * in the $R root, the create_index pattern with a different
	 * key. The entry is a struct reparse_index: a 16-byte header,
	 * the 12-byte key, a 4-byte filling. */
	err = ntfs_reparse_mft_no(vol, &reparse_mft_no);
	if (err)
		return -ENOENT;
	rp_vi = ntfs_iget(vol->sb, reparse_mft_no);
	if (IS_ERR(rp_vi))
		return -ENOENT;
	rp_ni = NTFS_I(rp_vi);
	mutex_lock_nested(&rp_ni->mrec_lock, NTFS_EXTEND_MUTEX_PARENT);
	rp_mrec = map_mft_record(rp_ni);
	if (!rp_mrec) {
		err = -ENOENT;
		goto out_unlock;
	}
	err = find_reparse_index_entry(rp_mrec, ni->reparse_tag,
				       MK_MREF(ni->mft_no, ni->seq_no),
				       &attr_off, &entry_off, &len, &e);
	if (err)
		goto out_unmap;
	copy = kmalloc(len, GFP_NOFS);
	if (!copy) {
		err = -ENOMEM;
		goto out_unmap;
	}
	memcpy(copy, e, len);
	err = mft_coords(vol, reparse_mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (!err)
		err = ntfs_log_txn_add_index_root(t->t,
						  vol->log_mft_data_attr,
						  vcn, cluster_off, page_lcn,
						  attr_off, entry_off,
						  copy, len);
	kfree(copy);
	if (err)
		goto out_unmap;
	/* The commit stamps this record's MR_LSN, so the replay skips
	 * the $R entry record. */
	t->reparse_mft_no = reparse_mft_no;
	unmap_mft_record(rp_ni);
	mutex_unlock(&rp_ni->mrec_lock);
	iput(rp_vi);
	return 0;

out_unmap:
	unmap_mft_record(rp_ni);
out_unlock:
	mutex_unlock(&rp_ni->mrec_lock);
	iput(rp_vi);
	return err;
}

/* Stage the $SI flags update for a reparse create, as a 4-byte
 * UpdateResidentValue on the new file's record. Old is read from
 * the mapped $SI, which still holds the as-added flags — the sync
 * that writes ni->flags into it is deferred by the WAL gate — and
 * new is passed in, because ni->flags is only final once the
 * $FILE_NAME is built: __ntfs_create folds fn->file_attributes
 * back into ni->flags at the end of the create (devices gain
 * FILE_ATTR_SYSTEM there, dir-links gain
 * FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT), so a caller that staged
 * this from ni->flags at the reparse set would replay $SI flags
 * without those bits. The caller passes
 * fn->file_attributes | (ni->flags & FILE_ATTRIBUTE_RECALL_ON_OPEN)
 * — the same formula __ntfs_create applies — after the $FILE_NAME
 * is staged. Stage only on change: the truncate $SI pattern.
 * Returns -ENOENT when the $SI cannot be described. */
int ntfs_journal_create_si_flags(struct ntfs_journal_txn *t,
				 struct ntfs_volume *vol,
				 struct ntfs_inode *ni,
				 const struct mft_record *mrec,
				 __le32 new_flags)
{
	const struct attr_record *si_attr;
	const struct standard_information *si_val;
	u64 vcn, page_lcn;
	u16 cluster_off, si_off = 0;
	__le32 old_flags;
	int err;

	if (!t)
		return -EINVAL;
	si_attr = find_attr(mrec, AT_STANDARD_INFORMATION, NULL, 0,
			    &si_off);
	if (!si_attr || si_attr->non_resident)
		return -ENOENT;
	si_val = (const struct standard_information *)
		 ((const u8 *)si_attr +
		  le16_to_cpu(si_attr->data.resident.value_offset));
	old_flags = si_val->file_attributes;
	if (old_flags != new_flags) {
		err = mft_coords(vol, ni->mft_no, &vcn,
				 &cluster_off, &page_lcn);
		if (err)
			return err;
		err = ntfs_log_txn_update_resident(
			t->t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			si_off,
			le16_to_cpu(
				si_attr->data.resident.value_offset) +
				offsetof(struct standard_information,
					 file_attributes),
			&new_flags, sizeof(new_flags),
			&old_flags, sizeof(old_flags));
		if (err)
			return err;
	}
	return 0;
}

int ntfs_journal_create_bitmap(struct ntfs_journal_txn *t,
			       struct ntfs_volume *vol, u64 mft_no)
{
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (!t)
		return -EINVAL;
	err = bitmap_coords(vol, mft_no, &vcn, &cluster_off, &page_lcn);
	if (err)
		return err;
	return ntfs_log_txn_set_bitmap(t->t, vol->log_mft_bitmap_attr,
				       vcn, cluster_off, page_lcn,
				       (u32)mft_no, 1, true);
}

/* Length evicted out of record 0 before @off (round 189, phase 2):
 * the repack moved attributes out of record 0, so an attribute after
 * them shifts by the list growth minus the evicted length, not the
 * list growth. Sums the staged eviction table (snapshot offsets). */
static int mft_evict_len_before(struct ntfs_journal_txn *t, u16 off)
{
	int i, n = 0;

	for (i = 0; i < t->n_mft_evict; i++)
		if (t->mft_evict[i].snap_off < off)
			n += t->mft_evict[i].len;
	return n;
}

/*
 * Stage one $MFT-attribute segment's extension: the mapping pairs
 * first (redo order is extend the runs, then the sizes that name
 * them), then the sizes — but the sizes only for the first segment
 * (lowest_vcn 0): the whole-attribute sizes live in the first
 * segment's header, and continuation headers carry 0. The records
 * target the $MFT:$DATA open attribute — the record is addressed
 * through $MFT:$DATA's runs — and select the attribute inside its
 * own record by its offset (roff): that is how a
 * SetNewAttributeSizes for $MFT:$BITMAP is expressed, since the
 * replay's H1 check requires the target to be $MFT:$DATA. The
 * pairs/sizes the log carries are the live bytes read from the
 * segment's record, never reconstructed. The segment must still be
 * where the snapshot found it (same record, same lowest VCN), or
 * the transaction aborts to unjournaled.
 */
static int stage_mft_attr_seg(struct ntfs_journal_txn *t, __le32 type,
			      const struct mft_attr_snapshot *snap, u64 mref,
			      int list_len_delta)
{
	struct ntfs_inode *ni = NULL;
	struct mft_record *m;
	const struct attr_record *a;
	u64 vcn, page_lcn;
	u16 cluster_off, off = 0, pairs_off;
	u32 len;
	u64 alloc, valid, data, total;
	int err;

	/* A segment that moved records since begin is not an
	 * immediate abort: stage_mft_repack_eviction may have moved
	 * it to the eviction extent (round 189, phase 2 — handled
	 * below, once the attribute is found). Any other move
	 * aborts there. */
	m = map_mft_seg_record(t->vol, mref, &ni);
	if (IS_ERR(m))
		return PTR_ERR(m);
	err = -EIO;
	if (MREF(mref) != 0 &&
	    le16_to_cpu(m->sequence_number) != MSEQNO(mref))
		goto out;
	a = find_attr(m, type, NULL, 0, &off);
	if (!a || !a->non_resident) {
		err = -ENOENT;
		goto out;
	}
	if (le64_to_cpu(a->data.non_resident.lowest_vcn) != snap->lowest_vcn) {
		err = -ENOENT;
		goto out;
	}
	len = le32_to_cpu(a->length);
	pairs_off = le16_to_cpu(a->data.non_resident.mapping_pairs_offset);
	/* Record $DATA's length growth in record 0 (round 67, F27):
	 * $BITMAP follows $DATA, so its roff shifts by the list
	 * growth plus this. $DATA is staged before $BITMAP, so this
	 * is set by the time $BITMAP is checked. Only the record-0
	 * first segment matters: later segments live in extent
	 * records and do not move $BITMAP. The snapshot length is
	 * pairs_off + pairs_len (snapshot_mft_attr sets pairs_len
	 * to len - pairs_off, so the sum is the begin length). */
	if (type == AT_DATA && snap->mft_no == 0 && snap->lowest_vcn == 0)
		t->data_len_delta = (int)len -
			(int)(snap->pairs_off + snap->pairs_len);
	/* A segment the repack moved to the eviction extent (round
	 * 189, phase 2): there is nothing to stage here — the move
	 * is carried by the list Create and the extent Initialize
	 * staged before it, and the Initialize carries the extent
	 * record's live bytes, so a content change in the moved
	 * segment (round 292: $MFT:$BITMAP grew in the same
	 * operation that evicted it — sizes, or pairs when its
	 * allocation grew) is already described exactly. The undo
	 * composes in reverse: the list Delete, then the Delete's
	 * undo Create restores the snapshot attribute in record 0,
	 * then the Initialize's Deallocate drops the extent. The
	 * volume-$Bitmap bits for any new bitmap clusters are
	 * staged by stage_mft_extension_bitmap_for below, which
	 * accepts the repack extent for this segment. A flags or
	 * name change is still undescribable: abort. */
	if (MREF(mref) != snap->mft_no) {
		if (MREF(mref) != t->mft_repack_extent ||
		    !t->mft_repack_extent || pairs_off >= len ||
		    le16_to_cpu(a->flags) != snap->flags ||
		    le16_to_cpu(a->name_offset) != snap->name_off) {
			err = -ENOENT;
			goto out;
		}
		err = 0;
		goto out;
	}
	/* The create path extends $MFT $DATA/$BITMAP by allocation, never
	 * by a hole, so the header never flips here: the old and new
	 * flags, name_off and pairs_off are the same. If they ever
	 * differ, abort to unjournaled rather than log a half-described
	 * attribute. The record offset may move, but only by an
	 * explained amount: $DATA by the $ATTRIBUTE_LIST growth
	 * staged in this same transaction (round 67, F27, D5), and
	 * $BITMAP by that plus $DATA's own length growth (this
	 * round's data_len_delta) — minus the length the repack
	 * evicted before the attribute (round 189, phase 2: the
	 * list is created exactly when record 0 is full, so the
	 * repack moves $FILE_NAME/$BITMAP to an extent record and
	 * the net shift is the list length minus the evicted
	 * length, not the list length). A shift no staged growth
	 * or eviction can explain is undescribable: return
	 * -EAGAIN for it (the list changed in this transaction) so
	 * the caller aborts and force-writes the new layout to disk
	 * (D7) instead of logging a record the replay cannot apply.
	 * Any other shift is undescribable and aborts to unjournaled
	 * as before (-ENOENT). */
	{
		int allowed = list_len_delta -
			mft_evict_len_before(t, snap->attr_off);

		if (type == AT_BITMAP)
			allowed += t->data_len_delta;
		if ((off != snap->attr_off &&
		     (int)off - (int)snap->attr_off != allowed) ||
		    pairs_off != snap->pairs_off ||
		    le16_to_cpu(a->flags) != snap->flags ||
		    le16_to_cpu(a->name_offset) != snap->name_off) {
			err = ((type == AT_DATA || type == AT_BITMAP) &&
			       t->list_len_delta) ? -EAGAIN : -ENOENT;
			goto out;
		}
	}
	if (pairs_off >= len) {
		err = -EIO;
		goto out;
	}
	/* The segment's own record coordinates: the log record is
	 * addressed through $MFT:$DATA's runs, and the roff selects
	 * the attribute inside this record. */
	err = mft_coords(t->vol, snap->mft_no, &vcn, &cluster_off, &page_lcn);
	if (err)
		goto out;
	if (len - pairs_off != snap->pairs_len ||
	    memcmp((const u8 *)a + pairs_off, snap->pairs,
		   snap->pairs_len) != 0) {
		err = ntfs_log_txn_update_mapping_pairs(
			t->t, t->vol->log_mft_data_attr, vcn, cluster_off,
			page_lcn, off, pairs_off,
			le16_to_cpu(a->flags), le16_to_cpu(a->name_offset),
			(const u8 *)a + pairs_off, (u16)(len - pairs_off),
			snap->flags, snap->name_off, snap->pairs_off,
			snap->pairs, snap->pairs_len);
		if (err)
			goto out;
	}
	/* Sizes live in the first segment's header only (round 55):
	 * continuation headers carry 0, so a sizes record for one
	 * would log 0s and the replay would zero $MFT's sizes. */
	if (snap->lowest_vcn == 0) {
		alloc = le64_to_cpu(a->data.non_resident.allocated_size);
		valid = le64_to_cpu(a->data.non_resident.initialized_size);
		data = le64_to_cpu(a->data.non_resident.data_size);
		/* Same rule as the snapshot: compressed_size exists only
		 * when the pairs start after it (pairs_off >= 0x48). A
		 * short-form attribute's offset 0x40 is the pairs, and
		 * reading it as a size would stage a spurious sizes record
		 * on every create (the snapshot reads 0, this reads the
		 * pairs bytes). */
		total = pairs_off >= 0x48 ?
			le64_to_cpu(a->data.non_resident.compressed_size) : 0;
		if (alloc != snap->alloc || valid != snap->valid ||
		    data != snap->data || total != snap->total) {
			err = ntfs_log_txn_set_attr_sizes(
				t->t, t->vol->log_mft_data_attr, vcn, cluster_off,
				page_lcn, off, alloc, valid, data, total,
				snap->alloc, snap->valid, snap->data, snap->total);
			if (err)
				goto out;
		}
	}
	err = 0;
out:
	unmap_mft_seg_record(t->vol, mref, ni);
	return err;
}

/*
 * Stage a record-0 repack eviction (round 189, phase 2): creating the
 * $ATTRIBUTE_LIST in a full record 0 repacks $FILE_NAME/$BITMAP out
 * to an extent record, and the $DATA/$BITMAP staging below cannot
 * describe the move (the D5 comment: the shift is the list length
 * minus the evicted length). Stage the move here, before the list
 * creation, so the replay applies it in an order that composes both
 * ways:
 *   redo: Initialize(extent, live bytes) -> Delete($FILE_NAME) ->
 *         Delete($BITMAP) -> Create($ATTRIBUTE_LIST) -> $DATA ...
 *   undo (reverse): ... -> Delete($ATTRIBUTE_LIST) ->
 *         Create($BITMAP) -> Create($FILE_NAME) -> Deallocate(extent)
 * The deletes use the roff each attribute occupies when the delete
 * applies — the $BITMAP's is its post-$FILE_NAME-delete offset, not
 * its snapshot offset — so the undo Creates land at the same offsets
 * (the list is already gone by then, the record back to its snapshot
 * shape). The $FILE_NAME delete is the keep-link variant (round 94):
 * a plain Delete would drop record 0's link count to 0 (measured:
 * ntfsck then reports one orphan error on the replayed volume).
 * The $BITMAP delete is plain (non-resident: no link effect). The
 * extent's $MFT:$BITMAP bit is staged with its Initialize, as in
 * phase 1. The extent itself is staged as a whole-record Initialize
 * (phase 1's lesson): a CreateAttribute cannot apply into the stale
 * record, and the Initialize carries the live bytes exactly
 * (link count, instances). No-op when nothing was evicted. Returns
 * 0 or -ENOENT (caller aborts to unjournaled); the snapshot
 * consistency checks prove the evicted attributes were in record 0
 * at begin — any shape they cannot prove aborts instead of staging
 * from a guessed layout.
 */
static int stage_mft_repack_eviction(struct ntfs_journal_txn *t)
{
	struct ntfs_volume *vol = t->vol;
	u64 fn_mrefs[1], fn_vcns[1], bmp_mrefs[1], bmp_vcns[1];
	u64 ext = 0;
	bool fn_evicted = false, bmp_evicted = false;
	struct ntfs_inode *ni = NULL;
	struct mft_record *m;
	const struct attr_record *a;
	u64 vcn, page_lcn;
	u16 cluster_off;
	u8 *copy = NULL;
	u32 copy_len;
	int n_fn, n_bmp, err = 0, i;
	/* Evicted attributes in snapshot-offset order. */
	struct {
		__le32 type;
		u16 snap_off;
		u16 len;
		u16 del_off;
		const u8 *undo_attr;
		u32 undo_attr_len;
		bool keep_link;
	} ev[2];
	int n_ev = 0;
	u16 si_end = 0, fn_snap_off = 0;
	u32 fn_len = 0;

	if (t->n_data < 1 || t->n_bmp < 1)
		return -ENOENT;
	n_fn = resolve_mft_attr_segs(vol, AT_FILE_NAME, NULL, 0,
				     fn_mrefs, fn_vcns, 1);
	n_bmp = resolve_mft_attr_segs(vol, AT_BITMAP, NULL, 0,
				      bmp_mrefs, bmp_vcns, 1);
	if (n_fn < 0 || n_bmp < 0)
		return -ENOENT;
	fn_evicted = MREF(fn_mrefs[0]) != 0;
	bmp_evicted = MREF(bmp_mrefs[0]) != 0;
	/* A repack eviction is genuine only if the attribute was in
	 * record 0 at begin. If it was already in the extent at begin
	 * (an earlier transaction evicted it — the conversion base
	 * already has $FILE_NAME/$BITMAP in extent 6132), the live
	 * and snapshot states agree and there is nothing to stage
	 * for it in this transaction; staging an eviction for it
	 * would abort on the fresh-extent check. $FILE_NAME's begin
	 * location is the begin snapshot: snap_fn_attr is NULL iff
	 * it was not in record 0 (snapshot_mft_rec0_attr returns an
	 * empty buffer then). $BITMAP's is snap_bmp[0].mft_no; a
	 * non-zero begin record other than the live extent is an
	 * extent-to-extent move, which this staging does not cover.
	 * The repack only moves attributes out of record 0, so a
	 * $FILE_NAME already in an extent at begin was already in
	 * the live one. */
	if (fn_evicted && !t->snap_fn_attr)
		fn_evicted = false;
	if (bmp_evicted) {
		if (t->n_bmp == 1 &&
		    t->snap_bmp[0].mft_no == MREF(bmp_mrefs[0]))
			bmp_evicted = false;
		else if (t->n_bmp != 1 || t->snap_bmp[0].mft_no != 0)
			return -ENOENT;
	}
	if (!fn_evicted && !bmp_evicted)
		return 0;
	if (fn_evicted && bmp_evicted &&
	    MREF(fn_mrefs[0]) != MREF(bmp_mrefs[0]))
		return -ENOENT;
	ext = fn_evicted ? MREF(fn_mrefs[0]) : MREF(bmp_mrefs[0]);
	/* A fresh extent: no snapshot segment uses this record. */
	for (i = 0; i < t->n_data; i++)
		if (t->snap_data[i].mft_no == ext)
			return -ENOENT;
	for (i = 0; i < t->n_bmp; i++)
		if (t->snap_bmp[i].mft_no == ext)
			return -ENOENT;
	for (i = 0; i < t->snap_list.n_segs; i++)
		if (t->snap_list.segs[i].mft_no == ext)
			return -ENOENT;
	/* The extent record must be a usable base-0 extent holding
	 * exactly the evicted attributes. */
	m = map_mft_seg_record(vol,
			       fn_evicted ? fn_mrefs[0] : bmp_mrefs[0], &ni);
	if (IS_ERR(m))
		return PTR_ERR(m);
	err = -ENOENT;
	if (!ntfs_is_mft_record(m->magic))
		goto out;
	if (MREF_LE(m->base_mft_record) != 0)
		goto out;
	if (!(m->flags & MFT_RECORD_IN_USE))
		goto out;
	if (le16_to_cpu(m->sequence_number) !=
	    MSEQNO(fn_evicted ? fn_mrefs[0] : bmp_mrefs[0]))
		goto out;
	{
		u16 off = le16_to_cpu(m->attrs_offset);
		u32 used = le32_to_cpu(m->bytes_in_use);
		bool saw_fn = false, saw_bmp = false;

		while (off + 0x18 <= used) {
			u32 atype, alen;

			a = (const struct attr_record *)((const u8 *)m + off);
			atype = le32_to_cpu(a->type);
			alen = le32_to_cpu(a->length);
			if (atype == 0xffffffff || alen < 0x18 ||
			    off + alen > used)
				break;
			if (atype == le32_to_cpu(AT_FILE_NAME)) {
				if (saw_fn)
					goto out;
				saw_fn = true;
				fn_len = alen;
			} else if (atype == le32_to_cpu(AT_BITMAP)) {
				if (saw_bmp)
					goto out;
				saw_bmp = true;
			} else {
				goto out;
			}
			off += alen;
		}
		if (saw_fn != fn_evicted || saw_bmp != bmp_evicted)
			goto out;
	}
	/* Snapshot consistency: $BITMAP sat right after $DATA in
	 * record 0 at begin, and $FILE_NAME right before $DATA
	 * (after $SI, or after the list when one existed). These
	 * equalities prove both attributes were in record 0 at
	 * begin — without them the eviction is a guess. */
	if (t->snap_data[0].mft_no != 0 || t->snap_bmp[0].mft_no != 0)
		goto out;
	if (t->snap_bmp[0].attr_off !=
	    (u16)(t->snap_data[0].attr_off +
		  t->snap_data[0].pairs_off + t->snap_data[0].pairs_len))
		goto out;
	{
		u16 off = 0;

		unmap_mft_seg_record(vol,
				     fn_evicted ? fn_mrefs[0] : bmp_mrefs[0],
				     ni);
		ni = NULL;
		m = map_mft_seg_record(vol, 0, &ni);
		if (IS_ERR(m))
			return PTR_ERR(m);
		a = find_attr(m, AT_STANDARD_INFORMATION, NULL, 0, &off);
		if (!a) {
			unmap_mft_seg_record(vol, 0, ni);
			return -ENOENT;
		}
		si_end = (u16)(off + le32_to_cpu(a->length));
		unmap_mft_seg_record(vol, 0, ni);
		m = NULL;
	}
	if (fn_evicted) {
		fn_snap_off = (u16)(t->snap_data[0].attr_off - fn_len);
		if (fn_snap_off !=
		    (t->snap_list.present ?
		     (u16)(t->snap_list.attr_off + t->snap_list.attr_len) :
		     si_end))
			return -ENOENT;
		if (!t->snap_fn_attr ||
		    t->snap_fn_attr_len != fn_len ||
		    ((const struct attr_record *)t->snap_fn_attr)->type !=
			    AT_FILE_NAME)
			return -ENOENT;
	}
	if (bmp_evicted) {
		/* Round 292: the live extent length may differ from
		 * the snapshot length when $MFT:$BITMAP grew in this
		 * operation (its pairs lengthened); the extent
		 * Initialize carries the live bytes and the Delete
		 * undo payload is the snapshot bytes, so only the
		 * snapshot's identity is checked here. */
		if (!t->snap_bmp_attr ||
		    ((const struct attr_record *)t->snap_bmp_attr)->type !=
			    AT_BITMAP)
			return -ENOENT;
	}
	/* Delete roffs in snapshot-offset order: each attribute is
	 * deleted at the offset it occupies once the earlier deletes
	 * have applied. $FILE_NAME precedes $BITMAP in the snapshot
	 * record, so it deletes first at its snapshot offset and the
	 * $BITMAP deletes at its snapshot offset minus the
	 * $FILE_NAME's length. */
	if (fn_evicted) {
		ev[n_ev].type = AT_FILE_NAME;
		ev[n_ev].snap_off = fn_snap_off;
		ev[n_ev].len = (u16)fn_len;
		ev[n_ev].del_off = fn_snap_off;
		ev[n_ev].undo_attr = t->snap_fn_attr;
		ev[n_ev].undo_attr_len = t->snap_fn_attr_len;
		ev[n_ev].keep_link = true;
		n_ev++;
	}
	if (bmp_evicted) {
		ev[n_ev].type = AT_BITMAP;
		ev[n_ev].snap_off = t->snap_bmp[0].attr_off;
		/* The D5 allowance measures record 0's shift, so the
		 * evicted length is the snapshot length, not the
		 * live extent length (round 292: they differ when
		 * the bitmap grew in this operation). */
		ev[n_ev].len = (u16)t->snap_bmp_attr_len;
		ev[n_ev].del_off = (u16)(t->snap_bmp[0].attr_off -
					 (fn_evicted ? fn_len : 0));
		ev[n_ev].undo_attr = t->snap_bmp_attr;
		ev[n_ev].undo_attr_len = t->snap_bmp_attr_len;
		ev[n_ev].keep_link = false;
		n_ev++;
	}
	/* Record the eviction for the $DATA/$BITMAP staging below:
	 * their D5 allowance is the list growth minus the evicted
	 * length before them, and a segment that moved to this
	 * extent stages nothing. */
	t->mft_repack_extent = ext;
	for (i = 0; i < n_ev; i++) {
		t->mft_evict[i].snap_off = ev[i].snap_off;
		t->mft_evict[i].len = ev[i].len;
	}
	t->n_mft_evict = n_ev;
	/* The extent Initialize first, with its $MFT:$BITMAP bit
	 * (phase 1's shape): the deletes and the list Create below
	 * need the extent usable at replay. */
	m = map_mft_seg_record(vol,
			       fn_evicted ? fn_mrefs[0] : bmp_mrefs[0], &ni);
	if (IS_ERR(m))
		return PTR_ERR(m);
	err = -ENOENT;
	copy_len = le32_to_cpu(m->bytes_in_use);
	if (!copy_len || copy_len > vol->mft_record_size)
		goto out;
	copy = kmalloc(copy_len, GFP_NOFS);
	if (!copy) {
		err = -ENOMEM;
		goto out;
	}
	memcpy(copy, m, copy_len);
	err = mft_coords(vol, ext, &vcn, &cluster_off, &page_lcn);
	if (!err)
		err = ntfs_log_txn_init_record(t->t,
					       vol->log_mft_data_attr,
					       vcn, cluster_off, page_lcn,
					       copy, copy_len);
	kfree(copy);
	copy = NULL;
	unmap_mft_seg_record(vol,
			     fn_evicted ? fn_mrefs[0] : bmp_mrefs[0], ni);
	m = NULL;
	if (err)
		return -ENOENT;
	err = ntfs_journal_create_bitmap(t, vol, ext);
	if (err)
		return -ENOENT;
	/* The deletes, in snapshot-offset order, against record 0. */
	err = mft_coords(vol, 0, &vcn, &cluster_off, &page_lcn);
	if (err)
		return -ENOENT;
	for (i = 0; i < n_ev && !err; i++) {
		if (ev[i].keep_link)
			err = ntfs_log_txn_delete_attr_keep_link(
				t->t, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				ev[i].del_off,
				ev[i].undo_attr, ev[i].undo_attr_len);
		else
			err = ntfs_log_txn_delete_attr(
				t->t, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				ev[i].del_off,
				ev[i].undo_attr, ev[i].undo_attr_len);
	}
	if (err)
		return -ENOENT;
	return 0;
out:
	if (m)
		unmap_mft_seg_record(vol,
				     fn_evicted ? fn_mrefs[0] : bmp_mrefs[0],
				     ni);
	kfree(copy);
	return err;
}

/*
 * Stage a new trailing $MFT-attribute segment (round 188, phase 1):
 * the attribute gained exactly one segment since begin — an append
 * whose lowest VCN is at or past the old end VCN and whose record
 * is a fresh extent of record 0. Round 235: the lowest VCN can be
 * past the old end, not just at it — when the last snapshot
 * segment's runlist still has room for some of the growth runs,
 * those append there first and the new segment starts at the first
 * run that did not fit (measured on a fragmented volume: old end
 * VCN 3326, new segment lowest VCN 3328, the intervening runs
 * staged as the last snapshot segment's pairs update). A lowest
 * VCN below the old end would mean existing runs moved into the
 * new segment (a rebalance); that shape is unmeasured and still
 * fails closed. The segment's record is initialised
 * wholesale with its live bytes (InitializeFileRecordSegment): a
 * CreateAttribute cannot apply here, because the replay's
 * CreateAttribute needs an attribute boundary at the target offset
 * and the extent record is still zeros (or stale) on disk at every
 * pre-write cut — and would duplicate the attribute at cuts where
 * it already landed. Whole-record replacement is the round-94
 * lesson, and the split path already initialises fresh extent
 * records this way (r94_stage_root_relocation). The sizes update
 * on segment 0 is staged separately by stage_mft_attr_seg (which
 * already keys sizes to lowest_vcn == 0). Returns 0 or -ENOENT
 * (caller aborts to unjournaled).
 */
static int stage_mft_new_segment(struct ntfs_journal_txn *t, __le32 type,
				 u64 mref, u64 lowest_vcn,
				 const struct mft_attr_snapshot *snaps,
				 int n_snaps)
{
	struct ntfs_volume *vol = t->vol;
	struct ntfs_inode *ni = NULL;
	struct mft_record *m;
	const struct attr_record *a;
	u16 off = 0;
	u64 vcn, page_lcn;
	u16 cluster_off;
	u8 *copy;
	u32 len;
	int err, i;

	if (n_snaps < 1 || MREF(mref) == 0)
		return -ENOENT;
	/* Round 260: the new segment may start before the old end
	 * VCN. When the last snapshot segment's mapping pairs exactly
	 * fill its record and adjacent growth merges into the tail
	 * run across a length-encoding boundary (127 -> 128
	 * clusters), the pairs rewrite stops before the tail run and
	 * moves it into the new segment: lowest_vcn is the tail
	 * run's VCN, below the old end (measured: lowest 6375, old
	 * end 6499). The snapshot segments keep their starts, so the
	 * existing staging describes the shape: Initialize first,
	 * then the list update, then the snapshot segments' pairs
	 * (the last one's truncated; replay recomputes highest_vcn
	 * from the pairs) and sizes. What must still fail closed is
	 * a new segment at or before the last snapshot segment's
	 * start — that is an earlier segment moving, which the
	 * snapshot staging cannot describe. */
	if (lowest_vcn <= snaps[n_snaps - 1].lowest_vcn)
		return -ENOENT;
	/* The new segment must live in a record no snapshot segment
	 * uses: a segment appearing in an already-referenced record
	 * is a move, not a fresh extent. */
	for (i = 0; i < n_snaps; i++)
		if (MREF(mref) == snaps[i].mft_no)
			return -ENOENT;
	m = map_mft_seg_record(vol, mref, &ni);
	if (IS_ERR(m))
		return PTR_ERR(m);
	err = -ENOENT;
	if (le16_to_cpu(m->sequence_number) != MSEQNO(mref))
		goto out;
	if (MREF_LE(m->base_mft_record) != 0)
		goto out;
	if (!(m->flags & MFT_RECORD_IN_USE))
		goto out;
	if (!ntfs_is_mft_record(m->magic))
		goto out;
	a = find_attr(m, type, NULL, 0, &off);
	if (!a || !a->non_resident)
		goto out;
	if (le64_to_cpu(a->data.non_resident.lowest_vcn) != lowest_vcn)
		goto out;
	len = le32_to_cpu(m->bytes_in_use);
	if (!len || len > vol->mft_record_size)
		goto out;
	copy = kmalloc(len, GFP_NOFS);
	if (!copy) {
		err = -ENOMEM;
		goto out;
	}
	memcpy(copy, m, len);
	err = mft_coords(vol, MREF(mref), &vcn, &cluster_off, &page_lcn);
	if (!err)
		err = ntfs_log_txn_init_record(t->t,
					       vol->log_mft_data_attr,
					       vcn, cluster_off, page_lcn,
					       copy, len);
	kfree(copy);
	if (err)
		goto out;
	/* Round 188: the new extent record's $MFT:$BITMAP bit. The
	 * create path stages the bit only for the file's own record
	 * (namei.c); the extent record is allocated by the $MFT
	 * growth inside this transaction, and nothing journals its
	 * bit — after a crash and replay the record is in use but
	 * its bit stays clear and ntfsck reports Inode(0:b0)
	 * (measured on the conversion sweep's cut 50). Stage it
	 * here, with the Initialize it belongs to. */
	err = ntfs_journal_create_bitmap(t, vol, MREF(mref));
out:
	unmap_mft_seg_record(vol, mref, ni);
	return err;
}

/*
 * Stage one $MFT attribute's extension, all segments: re-resolve
 * the live segments and stage each against its snapshot. The
 * segment set must be unchanged since begin (same count, same
 * record and lowest VCN per segment) — a segment appearing,
 * vanishing or moving mid-transaction aborts to unjournaled
 * rather than staging from a stale snapshot. The one exception
 * (round 188, phase 1) is a single trailing segment appended
 * since begin: it is tolerated here (the snapshot segments are
 * staged as before) but NOT staged by this function — the
 * caller stages it first (stage_mft_new_data_segment, before
 * the list conversion), because replay's redo loads the
 * attribute through its $ATTRIBUTE_LIST and the list conversion
 * is what first names the new segment in the fresh extent
 * record: any MFT op staged after that conversion needs the
 * extent usable, and its Initialize is what makes it usable.
 * The pairs/sizes records staged here carry the live
 * (post-conversion) record offsets, so they must stay after
 * the list conversion — only the Initialize moves before it.
 */
static int stage_mft_attr(struct ntfs_journal_txn *t, __le32 type,
			  const struct mft_attr_snapshot *snaps, int n_snaps,
			  int list_len_delta)
{
	u64 mrefs[NTFS_JOURNAL_MAX_MFT_SEGS];
	u64 lowest_vcns[NTFS_JOURNAL_MAX_MFT_SEGS];
	int n_live, i, err = 0;

	n_live = resolve_mft_attr_segs(t->vol, type, NULL, 0, mrefs,
				       lowest_vcns, NTFS_JOURNAL_MAX_MFT_SEGS);
	if (n_live <= 0)
		return n_live ? n_live : -ENOENT;
	if (n_live != n_snaps && n_live != n_snaps + 1) {
		return -ENOENT;
	}
	/* A trailing segment appended since begin is tolerated but
	 * not staged here: the caller stages its Initialize before
	 * the list conversion (see the header comment). */
	for (i = 0; i < n_snaps; i++) {
		if (lowest_vcns[i] != snaps[i].lowest_vcn)
			return -ENOENT;
		err = stage_mft_attr_seg(t, type, &snaps[i], mrefs[i],
					 list_len_delta);
		if (err)
			return err;
	}
	return 0;
}

/*
 * Stage one $Bitmap range as SetBits (set = true) or ClearBits
 * (set = false) records, split at bitmap-page boundaries (defined
 * below, used by the truncate class and by the $MFT-extension
 * bitmap staging in ntfs_journal_create_mft_sizes).
 */
static int stage_bitmap_range_txn(struct ntfs_volume *vol,
				  ntfs_log_txn_t *txn,
				  u64 bit, u64 nbits, bool set);

/*
 * Walk a mapping-pairs array to its terminator, returning the
 * cluster VCN one past the last run and that run's LCN. The pairs
 * are the snapshot's (pre-split) bytes; the walk validates them
 * (bounded, non-zero run lengths, terminator present) rather than
 * trusting a corrupt snapshot. Returns 0, or -ENOENT.
 */
/*
 * A decoded mapping-pairs run: [vcn, vcn+len) at [lcn, lcn+len).
 */
struct pairs_run {
	u64 vcn, len, lcn;
};

/*
 * Decode a mapping-pairs array into runs. Returns the run count, or
 * a negative errno. The offset delta is sign-extended from its most
 * significant byte (the last offset byte, not the last length byte).
 * @hole, when non-NULL, is filled per run: 1 when the run is a hole
 * (no offset bytes — its lcn is the previous run's lcn, not its
 * own, so the map builder must leave those clusters unmapped
 * instead of filling them with the stale lcn). Callers that do not
 * need hole information pass NULL.
 */
static int pairs_decode_runs(const u8 *pairs, u16 len, u64 lowest_vcn,
			     struct pairs_run *runs, int max_runs,
			     u8 *hole)
{
	u64 vcn = lowest_vcn, lcn = 0;
	const u8 *q = pairs, *qend = pairs + len;
	int n = 0, i;

	while (q < qend && *q) {
		u8 h = *q++;
		u8 lb = h & 0xf, ob = h >> 4;
		u64 rlen = 0;
		s64 off = 0;

		if (!lb || lb > 8 || ob > 8 || q + lb + ob > qend)
			return -ENOENT;
		for (i = 0; i < lb; i++)
			rlen |= (u64)q[i] << (8 * i);
		q += lb;
		for (i = 0; i < ob; i++)
			off |= (s64)q[i] << (8 * i);
		if (ob < 8 && ob > 0 && (q[ob - 1] & 0x80))
			off |= -(1LL << (ob * 8));
		q += ob;
		if (!rlen || n >= max_runs)
			return -ENOENT;
		lcn += (u64)off;
		runs[n].vcn = vcn;
		runs[n].len = rlen;
		runs[n].lcn = lcn;
		if (hole)
			hole[n] = (ob == 0);
		n++;
		vcn += rlen;
	}
	if (q >= qend || *q != 0x00)
		return -ENOENT;
	return n;
}

#define PAIRS_MAX_RUNS 512

/* Forward declaration (round 95, G40b): the map comparison lives
 * below pairs_grew_by_runs, which calls it. */
static int pairs_maps_grew_by_runs(const u64 *s_map, u64 s_total,
				   const u64 *l_map, u64 l_total,
				   u64 lowest_vcn, u16 ncl,
				   u64 *new_vcns, u64 *new_lcns,
				   bool *new_extends, int *n_new_out);

/*
 * Split-staging guard-abort counter (round 92, G49). Test-only:
 * incremented whenever stage_index_split refuses to describe a
 * split (-ENOENT); the G32 and F28 tests bracket it and assert no
 * guard aborted during their creates. Zero behaviour change when
 * unread. Defined here; declared in core/vfs/vfs.h with the other
 * test hooks.
 */
unsigned long ntfs_test_split_aborts = 0;

/* Root-moved split-abort counter (round 94, G40a): how many
 * staged split attempts aborted because the $INDEX_ROOT moved
 * mid-transaction and the relocation could not be staged. */
unsigned long ntfs_test_split_aborts_root_moved = 0;

/* IA-segment-moved split-abort counter (round 95, G40b): how many
 * staged split attempts aborted because the $INDEX_ALLOCATION's
 * last segment moved mid-transaction (appended to a fresh record
 * or removed, the pairs re-packed) and the segment change could
 * not be staged. */
unsigned long ntfs_test_split_aborts_ia_segment = 0;

/* IA-bitmap-nonresident split-abort counter (round 96, G40c): how
 * many staged split attempts aborted because the directory's
 * $INDEX_ALLOCATION $BITMAP ($I30) went non-resident
 * mid-transaction (record 5 filled and the resident-resize path
 * evicted it) and the bitmap bits could not be staged. */
unsigned long ntfs_test_split_aborts_ia_bitmap = 0;

/* $MFT-list-form-change split-abort counter (round 184, F27):
 * how many $MFT $ATTRIBUTE_LIST stagings aborted because the
 * list went resident -> non-resident mid-transaction (the add
 * pushing $MFT past an extent boundary) and the form change
 * could not be described. Incremented in stage_mft_attr_list's
 * form-change branch; the reserve/repack tests bracket it and
 * assert the delta is 0 (the conversion stages, not aborts). */
unsigned long ntfs_test_split_aborts_list_form = 0;

/* Round 177, G48: count of pure re-pack splits journaled via
 * r177_repack_new_blocks (test hook — the suite's re-pack test
 * pins the trigger create by it). */
unsigned long ntfs_test_split_repack_journaled = 0;

/*
 * pairs_grew_by_runs - verify the live mapping pairs are the snapshot
 * pairs plus new blocks (round 92, G49; cap raised to R145_MAX_NEW
 * by round 145 for multi-level cascades).
 *
 * Both sides are decoded (not compared byte-wise) because the pairs
 * can be re-encoded (a run's length/offset field widening shifts the
 * bytes) without changing the logical runs. The live mapping must
 * contain the snapshot mapping unchanged (the same LCN for every
 * cluster the snapshot maps), and the live-only clusters must form
 * 1..3 new blocks: each exactly @ncl consecutive clusters at
 * consecutive LCNs, block-aligned. A block extends the allocation
 * when its first cluster VCN is at or past the snapshot's end VCN
 * (an append, or an extension of the last run); a block inside the
 * snapshot's range reuses a freed vcn (a hole-fill — the IA sizes
 * then do not grow for it). On success returns 0 and fills
 * @new_vcns/@new_lcns/@new_extends (block VCN, first cluster LCN,
 * extends) for @n_new_out blocks.
 */
#define PAIRS_MAP_MAX_CLUSTERS 16384
static int pairs_grew_by_runs(const u8 *snap_pairs, u16 snap_len,
			      const u8 *live_pairs, u16 live_len,
			      u64 lowest_vcn, u16 ncl,
			      u64 *new_vcns, u64 *new_lcns,
			      bool *new_extends, int *n_new_out)
{
	struct pairs_run *s_runs, *l_runs;
	u64 *s_map = NULL, *l_map = NULL;
	u64 s_total = 0, l_total = 0;
	u64 v;
	int ns, nl, i, n_new = 0;
	int err = -ENOENT;

	s_runs = kmalloc_array(PAIRS_MAX_RUNS, sizeof(*s_runs), GFP_NOFS);
	l_runs = kmalloc_array(PAIRS_MAX_RUNS, sizeof(*l_runs), GFP_NOFS);
	if (!s_runs || !l_runs) {
		err = -ENOMEM;
		goto out;
	}
	ns = pairs_decode_runs(snap_pairs, snap_len, lowest_vcn,
			       s_runs, PAIRS_MAX_RUNS, NULL);
	if (ns < 0) {
		err = ns;
		goto out;
	}
	nl = pairs_decode_runs(live_pairs, live_len, lowest_vcn,
			       l_runs, PAIRS_MAX_RUNS, NULL);
	if (nl < 0) {
		err = nl;
		goto out;
	}
	for (i = 0; i < ns; i++)
		s_total += s_runs[i].len;
	for (i = 0; i < nl; i++)
		l_total += l_runs[i].len;
	if (!s_total || !l_total ||
	    s_total > PAIRS_MAP_MAX_CLUSTERS ||
	    l_total > PAIRS_MAP_MAX_CLUSTERS)
		goto out;
	/* Per-cluster LCN maps, (u64)-1 for unmapped (a hole). */
	s_map = kmalloc_array(s_total, sizeof(*s_map), GFP_NOFS);
	l_map = kmalloc_array(l_total, sizeof(*l_map), GFP_NOFS);
	if (!s_map || !l_map) {
		err = -ENOMEM;
		goto out;
	}
	for (v = 0; v < s_total; v++)
		s_map[v] = (u64)-1;
	for (v = 0; v < l_total; v++)
		l_map[v] = (u64)-1;
	for (i = 0; i < ns; i++) {
		u64 j;

		for (j = 0; j < s_runs[i].len; j++) {
			u64 idx = s_runs[i].vcn - lowest_vcn + j;

			if (idx >= s_total || s_map[idx] != (u64)-1)
				goto out;
			s_map[idx] = s_runs[i].lcn + j;
		}
	}
	for (i = 0; i < nl; i++) {
		u64 j;

		for (j = 0; j < l_runs[i].len; j++) {
			u64 idx = l_runs[i].vcn - lowest_vcn + j;

			if (idx >= l_total || l_map[idx] != (u64)-1)
				goto out;
			l_map[idx] = l_runs[i].lcn + j;
		}
	}
	err = pairs_maps_grew_by_runs(s_map, s_total, l_map, l_total,
				      lowest_vcn, ncl, new_vcns,
				      new_lcns, new_extends, &n_new);
	if (err)
		goto out;
	if (!n_new)
		goto out;
	err = 0;
	*n_new_out = n_new;
out:
	kfree(s_runs);
	kfree(l_runs);
	kfree(s_map);
	kfree(l_map);
	return err;
}

/*
 * Compare two per-cluster LCN maps (round 95, G40b): the live map
 * must contain the snapshot map unchanged, and the live-only
 * clusters must group into one to three whole index blocks.
 * @s_total/@l_total are the maps' spans in clusters from
 * @lowest_vcn (so a hole inside the range occupies map slots
 * holding (u64)-1, as the multi-segment builder leaves them).
 * new_extends[i] is true when the block starts at or past the
 * snapshot's end (lowest_vcn + s_total). Unlike
 * pairs_grew_by_runs, a zero new-block count is NOT an error
 * here — the caller decides whether a pure re-pack (no new
 * clusters) is stageable. Returns 0 or -ENOENT.
 */
static int pairs_maps_grew_by_runs(const u64 *s_map, u64 s_total,
				   const u64 *l_map, u64 l_total,
				   u64 lowest_vcn, u16 ncl,
				   u64 *new_vcns, u64 *new_lcns,
				   bool *new_extends, int *n_new_out)
{
	u64 s_end = lowest_vcn + s_total;
	u64 v;
	int n_new = 0;

	/* The live mapping must contain the snapshot mapping
	 * unchanged. */
	for (v = 0; v < s_total; v++) {
		if (s_map[v] != (u64)-1 &&
		    (v >= l_total || l_map[v] != s_map[v]))
			return -ENOENT;
	}
	/* The live-only clusters, grouped into maximal consecutive
	 * runs; each group is one or more new blocks. */
	v = 0;
	while (v < l_total) {
		u64 a, b;
		int k, nb;

		if (l_map[v] != (u64)-1 &&
		    (v >= s_total || s_map[v] == (u64)-1)) {
			a = v;
			while (v < l_total && l_map[v] != (u64)-1 &&
			       (v >= s_total || s_map[v] == (u64)-1))
				v++;
			b = v;
			if ((b - a) % ncl)
				return -ENOENT;
			nb = (int)((b - a) / ncl);
			if (n_new + nb > R145_MAX_NEW)
				return -ENOENT;
			for (k = 0; k < nb; k++) {
				u64 fvcn = lowest_vcn + a + (u64)k * ncl;
				u64 flcn = l_map[a + (u64)k * ncl];
				u64 j;

				if (fvcn % ncl)
					return -ENOENT;
				/* Each block's clusters must be
				 * LCN-consecutive (one run per
				 * block, as the allocator produces). */
				for (j = 0; j < ncl; j++) {
					if (l_map[a + (u64)k * ncl + j] !=
					    flcn + j)
						return -ENOENT;
				}
				new_vcns[n_new] = fvcn / ncl;
				new_lcns[n_new] = flcn;
				new_extends[n_new] = (fvcn >= s_end);
				n_new++;
			}
		} else {
			v++;
		}
	}
	*n_new_out = n_new;
	return 0;
}

/* One $INDEX_ALLOCATION segment's mapping pairs (round 95, G40b):
 * the pairs bytes and the segment's lowest VCN. Each segment's
 * pairs are self-contained — ntfs_mapping_pairs_build restarts
 * its LCN delta from 0 for every segment — so each segment
 * decodes standalone to absolute LCNs and the segments merge
 * into one map indexed by absolute VCN. */
struct pairs_seg {
	const u8 *pairs;
	u16 len;
	u64 lowest_vcn;
};

/*
 * Compare the $INDEX_ALLOCATION mapping across a segment move
 * (round 95, G40b): the snapshot segments against the live
 * segments, decoded per segment (each from its own lowest_vcn,
 * LCN deltas from 0) and merged into one per-cluster map each,
 * indexed by absolute VCN from 0. Hole runs leave their clusters
 * unmapped (-1) in the map, so a split that fills a freed hole
 * reads as a new block and a split that reuses an already-mapped
 * block reads as no new block — both decided by the maps, not
 * by byte lengths. The maps' spans are the highest end VCN on
 * each side. Returns 0 or -ENOENT (via pairs_maps_grew_by_runs),
 * or -ENOMEM.
 */
static int pairs_segments_grew_by_runs(const struct pairs_seg *snap_segs,
				       int n_snap,
				       const struct pairs_seg *live_segs,
				       int n_live, u16 ncl,
				       u64 *new_vcns, u64 *new_lcns,
				       bool *new_extends, int *n_new_out)
{
	struct pairs_run *runs = NULL;
	u8 *hole = NULL;
	u64 *s_map = NULL, *l_map = NULL;
	u64 s_span = 0, l_span = 0;
	int i, err = -ENOENT;

	runs = kmalloc_array(PAIRS_MAX_RUNS, sizeof(*runs), GFP_NOFS);
	hole = kmalloc_array(PAIRS_MAX_RUNS, sizeof(*hole), GFP_NOFS);
	if (!runs || !hole) {
		err = -ENOMEM;
		goto out;
	}
	/* First pass: decode every segment to find the spans. */
	for (i = 0; i < n_snap; i++) {
		int n = pairs_decode_runs(snap_segs[i].pairs,
					  snap_segs[i].len,
					  snap_segs[i].lowest_vcn,
					  runs, PAIRS_MAX_RUNS, hole);

		if (n < 0) {
			err = n;
			goto out;
		}
		if (n > 0) {
			u64 end = runs[n - 1].vcn + runs[n - 1].len;

			if (end > s_span)
				s_span = end;
		}
	}
	for (i = 0; i < n_live; i++) {
		int n = pairs_decode_runs(live_segs[i].pairs,
					  live_segs[i].len,
					  live_segs[i].lowest_vcn,
					  runs, PAIRS_MAX_RUNS, hole);

		if (n < 0) {
			err = n;
			goto out;
		}
		if (n > 0) {
			u64 end = runs[n - 1].vcn + runs[n - 1].len;

			if (end > l_span)
				l_span = end;
		}
	}
	if (!s_span || !l_span || s_span > PAIRS_MAP_MAX_CLUSTERS ||
	    l_span > PAIRS_MAP_MAX_CLUSTERS)
		goto out;
	s_map = kmalloc_array(s_span, sizeof(*s_map), GFP_NOFS);
	l_map = kmalloc_array(l_span, sizeof(*l_map), GFP_NOFS);
	if (!s_map || !l_map) {
		err = -ENOMEM;
		goto out;
	}
	for (i = 0; (u64)i < s_span; i++)
		s_map[i] = (u64)-1;
	for (i = 0; (u64)i < l_span; i++)
		l_map[i] = (u64)-1;
	/* Second pass: fill the maps, skipping hole runs. */
	for (i = 0; i < n_snap; i++) {
		int n = pairs_decode_runs(snap_segs[i].pairs,
					  snap_segs[i].len,
					  snap_segs[i].lowest_vcn,
					  runs, PAIRS_MAX_RUNS, hole);
		int r;

		if (n < 0) {
			err = n;
			goto out;
		}
		for (r = 0; r < n; r++) {
			u64 j;

			if (hole[r])
				continue;
			for (j = 0; j < runs[r].len; j++) {
				u64 idx = runs[r].vcn + j;

				if (idx >= s_span || s_map[idx] != (u64)-1)
					goto out;
				s_map[idx] = runs[r].lcn + j;
			}
		}
	}
	for (i = 0; i < n_live; i++) {
		int n = pairs_decode_runs(live_segs[i].pairs,
					  live_segs[i].len,
					  live_segs[i].lowest_vcn,
					  runs, PAIRS_MAX_RUNS, hole);
		int r;

		if (n < 0) {
			err = n;
			goto out;
		}
		for (r = 0; r < n; r++) {
			u64 j;

			if (hole[r])
				continue;
			for (j = 0; j < runs[r].len; j++) {
				u64 idx = runs[r].vcn + j;

				if (idx >= l_span || l_map[idx] != (u64)-1)
					goto out;
				l_map[idx] = runs[r].lcn + j;
			}
		}
	}
	err = pairs_maps_grew_by_runs(s_map, s_span, l_map, l_span, 0,
				      ncl, new_vcns, new_lcns,
				      new_extends, n_new_out);
out:
	kfree(runs);
	kfree(hole);
	kfree(s_map);
	kfree(l_map);
	return err;
}

/*
 * index_block_median_entry - the median entry of an index block
 * buffer (round 92, G49). Replicates ntfs_ie_get_median
 * (core/ntfs/index.c): count the entries, then advance i/2 times
 * from the first (the loop there runs i <= median, i.e. median+1
 * = i/2 advances). @blk is the deprotected block bytes, @used its
 * used length (offsetof(index_block, index) + index_length).
 * Returns the entry, or NULL when the block is malformed or has
 * fewer than two entries (no median to take).
 */
static const struct index_entry *index_block_median_entry(const u8 *blk,
							  u32 used,
							  u16 *len_out)
{
	const struct index_block *ib = (const struct index_block *)blk;
	const u8 *e, *end;
	u32 entries_off;
	int i = 0, k;

	if (le32_to_cpu(ib->magic) != LFS_MAGIC_INDX)
		return NULL;
	entries_off = le32_to_cpu(ib->index.entries_offset);
	if (entries_off < sizeof(struct index_header) ||
	    (u32)offsetof(struct index_block, index) + entries_off + 16 >
	    used)
		return NULL;
	e = blk + offsetof(struct index_block, index) + entries_off;
	end = blk + used;
	while (e + 16 <= end) {
		const struct index_entry *ie =
			(const struct index_entry *)e;
		u16 len = le16_to_cpu(ie->length);

		if (len < 16 || e + len > end)
			return NULL;
		if (ie->flags & INDEX_ENTRY_END)
			break;
		i++;
		e += len;
	}
	if (i < 2)
		return NULL;
	e = blk + offsetof(struct index_block, index) + entries_off;
	for (k = 0; k < i / 2; k++)
		e += le16_to_cpu(((const struct index_entry *)e)->length);
	*len_out = le16_to_cpu(((const struct index_entry *)e)->length);
	return (const struct index_entry *)e;
}

/*
 * index_entry_key_equal - do two index entries carry the same key
 * (round 92, G49)? Compares key_length and the key bytes (at
 * offsetof(index_entry, key)); the entries' lengths and flags may
 * differ (a median gains the NODE flag and an 8-byte sub-node vcn
 * when it moves up a level).
 */
static bool index_entry_key_equal(const struct index_entry *a,
				  const struct index_entry *b)
{
	u16 alen = le16_to_cpu(a->key_length);
	u16 blen = le16_to_cpu(b->key_length);

	return alen > 0 && alen == blen &&
		memcmp((const u8 *)a + offsetof(struct index_entry, key),
		       (const u8 *)b + offsetof(struct index_entry, key),
		       alen) == 0;
}

/*
 * index_entries_diff - diff two index-entry sequences (round 92,
 * G49). Walks @live and @snap in lockstep; they must match except
 * for at most one inserted entry (a keyed NODE entry pointing at
 * @old_vcn) and at most one flipped entry (matching the snapshot
 * entry except for its trailing sub-node vcn, @old_vcn live
 * @new_vcn). The insert, when present, must be immediately followed
 * by the flipped entry — unless it is the last entry of the live
 * sequence (the flip then lives in the other half of a split
 * parent, whose first entry it is). On success returns 0 and fills
 * @inserted_len_out (0 when no insert), @inserted_off_out (the
 * inserted entry's byte offset in the live sequence, -1 when no
 * insert) and @flipped_out. Both sequences must be fully consumed:
 * callers pass the exact slices (a split parent's prefix/suffix),
 * so a truncated tail is the caller's slice, not this helper's.
 */
static int index_entries_diff(const u8 *le, const u8 *lend,
			      const u8 *se, const u8 *send,
			      u64 old_vcn, u64 new_vcn,
			      u16 *inserted_len_out, long *inserted_off_out,
			      bool *flipped_out)
{
	const u8 *l = le, *s = se;
	bool inserted = false, flipped = false;
	u16 inserted_len = 0;
	long inserted_off = -1;

	/* Strip a trailing END entry from either slice, by
	 * walking to it (not by assuming 16 bytes at the end —
	 * the END entry's position is found by walking, since
	 * the slices' used lengths do not reliably end on it).
	 * A slice with no END entry before its end is left
	 * alone (e.g. the old-half snapshot slice, which ends
	 * at the median). */
	{
		const u8 *p = le;

		while (p + 16 <= lend) {
			const struct index_entry *e =
				(const struct index_entry *)p;
			u16 elen = le16_to_cpu(e->length);

			if (elen < 16 || p + elen > lend)
				break;
			if (e->flags & INDEX_ENTRY_END) {
				lend = p;
				break;
			}
			p += elen;
		}
	}
	{
		const u8 *p = se;

		while (p + 16 <= send) {
			const struct index_entry *e =
				(const struct index_entry *)p;
			u16 elen = le16_to_cpu(e->length);

			if (elen < 16 || p + elen > send)
				break;
			if (e->flags & INDEX_ENTRY_END) {
				send = p;
				break;
			}
			p += elen;
		}
	}

	while (l + 16 <= lend && s + 16 <= send) {
		const struct index_entry *lie =
			(const struct index_entry *)l;
		const struct index_entry *sie =
			(const struct index_entry *)s;
		u16 llen = le16_to_cpu(lie->length);
		u16 slen = le16_to_cpu(sie->length);

		if (llen < 16 || l + llen > lend ||
		    slen < 16 || s + slen > send)
			return -ENOENT;
		if (llen == slen && memcmp(l, s, llen) == 0) {
			l += llen;
			s += slen;
			continue;
		}
		/* First mismatch: an inserted median, or a flipped
		 * entry. */
		if (!inserted && lie->key_length &&
		    (lie->flags & INDEX_ENTRY_NODE) &&
		    le64_to_cpu(*(__le64 *)(l + llen - 8)) == old_vcn) {
			inserted = true;
			inserted_len = llen;
			inserted_off = (long)(l - le);
			l += llen;
			/* The next live entry, if any, must be the
			 * flipped one. */
			if (l + 16 <= lend) {
				const struct index_entry *nlie =
					(const struct index_entry *)l;
				u16 nllen = le16_to_cpu(nlie->length);

				if (nllen != slen || nllen < 16 ||
				    l + nllen > lend ||
				    memcmp(l, s, nllen - 8) != 0 ||
				    le64_to_cpu(*(__le64 *)(l + nllen - 8)) !=
				    new_vcn ||
				    le64_to_cpu(*(__le64 *)(s + slen - 8)) !=
				    old_vcn ||
				    !(nlie->flags & INDEX_ENTRY_NODE) ||
				    !(sie->flags & INDEX_ENTRY_NODE))
					return -ENOENT;
				flipped = true;
				l += nllen;
				s += slen;
			}
			continue;
		}
		if (!flipped && llen == slen &&
		    memcmp(l, s, llen - 8) == 0 &&
		    le64_to_cpu(*(__le64 *)(l + llen - 8)) == new_vcn &&
		    le64_to_cpu(*(__le64 *)(s + slen - 8)) == old_vcn &&
		    (lie->flags & INDEX_ENTRY_NODE) &&
		    (sie->flags & INDEX_ENTRY_NODE)) {
			flipped = true;
			l += llen;
			s += slen;
			continue;
		}
		return -ENOENT;
	}
	/* A trailing insert: exactly one entry left, a keyed NODE
	 * entry pointing at the old block (the flip lives in the
	 * other half of the split parent). */
	if (l < lend) {
		const struct index_entry *lie =
			(const struct index_entry *)l;
		u16 llen = le16_to_cpu(lie->length);

		if (inserted || llen < 16 || l + llen != lend ||
		    !lie->key_length ||
		    !(lie->flags & INDEX_ENTRY_NODE) ||
		    le64_to_cpu(*(__le64 *)(l + llen - 8)) != old_vcn)
			return -ENOENT;
		inserted = true;
		inserted_len = llen;
		inserted_off = (long)(l - le);
		l += llen;
	}
	if (l != lend || s != send)
		return -ENOENT;
	*inserted_len_out = inserted_len;
	*inserted_off_out = inserted_off;
	*flipped_out = flipped;
	return 0;
}

/*
 * root_is_reparent_stub - is the live $INDEX_ROOT value a reparent
 * stub (round 92, G49)? ntfs_ir_reparent evacuates the root into a
 * new $INDEX_ALLOCATION block and leaves a stub value: a single
 * NODE entry (key length 0, length 24) whose sub-node vcn is the
 * evac block. Returns 0 with the evac block's vcn, or -ENOENT.
 */
static int root_is_reparent_stub(const u8 *root_val, u32 root_vlen,
				 u64 *evac_vcn_out)
{
	const struct index_root *ir = (const struct index_root *)root_val;
	u32 index_length, entries_off;
	const struct index_entry *e;
	u16 elen;

	if (root_vlen < (u32)offsetof(struct index_root, index) +
	    sizeof(struct index_header))
		return -ENOENT;
	index_length = le32_to_cpu(ir->index.index_length);
	entries_off = le32_to_cpu(ir->index.entries_offset);
	if (root_vlen != (u32)offsetof(struct index_root, index) +
	    index_length ||
	    index_length != entries_off + 24 ||
	    entries_off < sizeof(struct index_header))
		return -ENOENT;
	e = (const struct index_entry *)(root_val +
		offsetof(struct index_root, index) + entries_off);
	elen = le16_to_cpu(e->length);
	/* The stub entry is the old END entry with NODE OR'd in
	 * (ntfs_ir_nill moves the END entry first, then the
	 * reparent sets NODE and length 24), so it carries BOTH
	 * NODE and END — it is the sub-node pointer and the
	 * terminator. Rejecting END here rejected every real
	 * stub (flags 0x03, measured round 92). */
	if (elen != 24 || le16_to_cpu(e->key_length) != 0 ||
	    !(e->flags & INDEX_ENTRY_NODE))
		return -ENOENT;
	*evac_vcn_out = le64_to_cpu(
		*(__le64 *)(root_val +
			    offsetof(struct index_root, index) +
			    entries_off + 16));
	return 0;
}

/*
 * stage_index_block_bytes - stage one index block's used portion
 * (round 92, G49). @bytes/@used are the live (post-split) bytes;
 * when @undo_bytes is non-NULL the record carries a real undo (the
 * block persists, so a rollback must restore it); otherwise the
 * undo is a Noop (the block is newly allocated — the paired SetBits
 * undo frees its cluster on rollback, as in the spill). The block
 * is addressed through the $INDEX_ALLOCATION runs via attr_coords;
 * its per-cluster LCNs come back in @lcns_out (ncl entries) for the
 * caller's SetBits. Returns 0, or a negative errno.
 */
static int stage_index_block_bytes(struct ntfs_index_stage_ctx *ctx,
				   u32 attr_id,
				   struct ntfs_index_context *icx, u16 ncl,
				   u64 block_vcn,
				   const u8 *bytes, u16 used,
				   const u8 *undo_bytes, u16 undo_used,
				   u64 *lcns_out)
{
	u64 blk_vcn, page_lcn;
	u16 cluster_off, i;
	int err;

	for (i = 0; i < ncl; i++) {
		err = attr_coords(ctx->vol, icx->ia_ni,
				  block_vcn * (u64)icx->block_size +
				  (u64)i * ctx->vol->cluster_size,
				  &blk_vcn, &cluster_off, &lcns_out[i]);
		if (err)
			return err;
	}
	err = attr_coords(ctx->vol, icx->ia_ni,
			  block_vcn * (u64)icx->block_size,
			  &blk_vcn, &cluster_off, &page_lcn);
	if (err)
		return err;
	if (undo_bytes)
		err = ntfs_log_txn_update_nonresident_undo(
			ctx->t, attr_id, blk_vcn, cluster_off,
			lcns_out, ncl,
			0, 0, bytes, used, undo_bytes, undo_used);
	else
		err = ntfs_log_txn_update_nonresident(
			ctx->t, attr_id, blk_vcn, cluster_off,
			lcns_out, ncl,
			0, 0, bytes, used);
	return err;
}

/*
 * stage_ia_bitmap_bits - stage the $IA $BITMAP bits for the new
 * blocks (round 92, G49; the step-8 logic of round 88, factored
 * out and generalised). The live split sets the bits with raw
 * pwrites (ntfs_ibm_set), which are not journaled, so the
 * replayed $BITMAP would still mark the new blocks free and ntfsck
 * flags the index bitmap. A SINGLE UpdateResidentValue record
 * carries all the new blocks' bits: new = live bytes, old = live
 * bytes with every new block's bit cleared. One record, not one
 * per block — whole-value undos overwrite each other on rollback,
 * so per-block records would leave all but the first block's bit
 * set. G65 (round 124): when the bitmap grew during the add (a new
 * block past the last byte needs a longer value, 24 -> 32), the
 * redo is the live value and the undo is the begin (snapshot)
 * value, with differing lengths, so the replay takes the grow
 * path and extends the on-disk attribute first — the same shape
 * the $ATTRIBUTE_LIST growth staging uses, and the non-resident
 * $IA $BITMAP staging (round 96, G40c) already uses. A same-length
 * update of the grown value overflows the shorter on-disk
 * attribute (0x20+32 > 56, INCOHERENT, volume needs chkdsk), and
 * aborting the growth transaction does not help: the next
 * transaction snapshots the grown value and stages the same
 * too-long update against the still-short on-disk bitmap. Aborts
 * to unjournaled if a bit is not set live (the live path did not
 * set it — an inconsistent state, do not describe it), the begin
 * snapshot is missing/unusable, or the value shrank.
 */
static int stage_ia_bitmap_bits(struct ntfs_index_stage_ctx *ctx,
				struct ntfs_inode *dir_ni,
				const struct mft_record *dir_mrec,
				const u64 *new_vcns, int n_new)
{
	const struct attr_record *a_bmp;
	u16 bmp_off = 0;
	u64 bmp_mft_no = 0;
	struct ntfs_attr_search_ctx *bmp_ctx = NULL;
	const u8 *bmp_val;
	u32 bmp_len;
	u32 old_len;
	u16 bmp_voff;
	u64 vcn, page_lcn;
	u16 cluster_off;
	u8 *new_bmp = NULL, *old_bmp = NULL;
	int err, i;

	err = resolve_index_bitmap(dir_ni, dir_mrec, &a_bmp,
				   &bmp_off, &bmp_mft_no, &bmp_ctx);
	if (err) {
		/* Round 96, G40c: the bitmap went non-resident
		 * mid-transaction (record 5 filled, the
		 * resident-resize path evicted it) — count it as a
		 * shape-C abort, not a generic guard abort. The
		 * resolver above only accepts a resident bitmap, so
		 * a non-resident one lands here. */
		const struct attr_record *a_nr = NULL;
		u16 nr_off = 0;
		u64 nr_mft_no = 0;
		struct ntfs_attr_search_ctx *nr_ctx = NULL;

		if (!resolve_index_bitmap_nonresident(
				dir_ni, dir_mrec, &a_nr, &nr_off,
				&nr_mft_no, &nr_ctx))
			ntfs_test_split_aborts_ia_bitmap++;
		if (nr_ctx)
			ntfs_attr_put_search_ctx(nr_ctx);
		goto out_bmp;
	}
	bmp_voff = le16_to_cpu(a_bmp->data.resident.value_offset);
	bmp_len = le32_to_cpu(a_bmp->data.resident.value_length);
	bmp_val = (const u8 *)a_bmp + bmp_voff;
	if (bmp_len > 0xffff) {
		err = -ENOENT;
		goto out_bmp;
	}
	/* G65 (round 124): the growth guard must not compare the live
	 * length against itself — the live path grows the bitmap when
	 * it sets a bit past the end, so such a check can never fire,
	 * and the staged same-length update then overflows the
	 * shorter on-disk attribute at replay. Stage the growth
	 * with differing lengths instead (below): redo = live value,
	 * undo = begin (snapshot) value. A missing/unusable snapshot
	 * or a shrunk value still aborts. */
	if (!ctx->snap->snap_split_bmp || !ctx->snap->snap_split_bmp_len ||
	    ctx->snap->snap_split_bmp_nonresident ||
	    bmp_len < ctx->snap->snap_split_bmp_len) {
		err = -ENOENT;
		goto out_bmp;
	}
	for (i = 0; i < n_new; i++) {
		u64 bpos = new_vcns[i] / 8;
		u8 bit = (u8)(1 << (new_vcns[i] % 8));

		if (bpos >= bmp_len || !(bmp_val[bpos] & bit)) {
			err = -ENOENT;
			goto out_bmp;
		}
	}
	new_bmp = kmalloc(bmp_len, GFP_NOFS);
	old_bmp = kmalloc(bmp_len, GFP_NOFS);
	if (!new_bmp || !old_bmp) {
		err = -ENOMEM;
		goto out_bmp;
	}
	memcpy(new_bmp, bmp_val, bmp_len);
	if (bmp_len > ctx->snap->snap_split_bmp_len) {
		/* G65: the value grew during the add. The undo is the
		 * begin value (snapshot bytes); the replay's
		 * grow/shrink path extends the on-disk attribute on
		 * redo and shrinks it back on undo. */
		memcpy(old_bmp, ctx->snap->snap_split_bmp, ctx->snap->snap_split_bmp_len);
		old_len = ctx->snap->snap_split_bmp_len;
	} else {
		memcpy(old_bmp, bmp_val, bmp_len);
		for (i = 0; i < n_new; i++)
			old_bmp[new_vcns[i] / 8] &= (u8)~(1 << (new_vcns[i] % 8));
		old_len = bmp_len;
	}
	err = mft_coords(ctx->vol, bmp_mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (!err)
		err = ntfs_log_txn_update_resident(
			ctx->t, ctx->vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			bmp_off, bmp_voff,
			new_bmp, (u16)bmp_len,
			old_bmp, (u16)old_len);
	/* Round 153: no `if (err)` before the label — a bare if makes
	 * only the labelled statement conditional, so on the success
	 * path new_bmp was never freed (one leak per staged split,
	 * 1607 objects in journal part 1 alone under Linux ASan).
	 * Both buffers are NULL-or-valid on every path here. */
out_bmp:
	kfree(new_bmp);
	kfree(old_bmp);
	if (bmp_ctx)
		ntfs_attr_put_search_ctx(bmp_ctx);
	return err;
}

/*
 * Root-relocation validation + staging (round 94, G40a). When the
 * $INDEX_ROOT moves mid-transaction (the $ATTRIBUTE_LIST is created
 * and $FILE_NAME + $SECURITY_DESCRIPTOR + $INDEX_ROOT move together
 * from the base record to a fresh extent), the staged split records
 * are keyed to a base record that no longer holds the root. The
 * split is staged instead of aborted by replacing the two records
 * wholesale in the log:
 *
 *   $MFT re-staging (ntfs_journal_create_mft_sizes again, so the
 *     $MFT:$DATA growth and $MFT:$BITMAP bits cover the new extent
 *     record — the pre-add call only covered the new file's record)
 *   Deallocate(base, undo=snapshot bytes) + Initialize(base, live
 *     bytes) — the whole-record replacement; the Deallocate's undo
 *     restores the snapshot record byte-identical, and the live
 *     bytes carry the correct link_count (a Delete+Create of the
 *     $FILE_NAME would shift it: base 1 -> 0, extent 0 -> 1 — and
 *     link_count < 1 makes the inode fail to load after a
 *     crash+replay)
 *   Initialize(dest, live bytes) — the extent was free at snapshot
 *     time, so Initialize-redo / Deallocate-undo is correct.
 *
 * Order matters: Deallocate first, Initialize second (Initialize's
 * LSN is later so it always applies after Deallocate on re-replay;
 * the undo pass runs in reverse, restoring the snapshot bytes).
 * The existing pairs/sizes records then apply at the LIVE offsets
 * (the Initialize has already established the live layout, so they
 * are idempotent re-applications of values already set).
 *
 * The validation below pins the relocation to exactly the measured
 * shape A: the root value unchanged (the split did not touch it),
 * the dest a fresh extent of the base beyond the snapshot $MFT,
 * the moved attributes exactly the set that left the base record
 * (bytes identical except the reassigned instance), the $IA and
 * $BITMAP still in the base, and the $ATTRIBUTE_LIST consistent
 * with the move. Anything else aborts (-ENOENT), the safe fallback.
 */

struct r94_rec_attr {
	u32 type;
	u32 off;
	u32 len;
	u16 inst;
	u64 lowest_vcn;
};

/* Walk a record's attributes into @out (at most @max). @rec_len is
 * the record's bytes_in_use. Returns 0 or -EIO on a malformed
 * record. */
static int r94_walk_rec(const struct mft_record *rec, u32 rec_len,
			struct r94_rec_attr *out, int max, int *n_out)
{
	u32 off = le16_to_cpu(rec->attrs_offset);
	int n = 0;

	while (off + 8 <= rec_len) {
		const struct attr_record *a = (const struct attr_record *)
			((const u8 *)rec + off);
		u32 type = le32_to_cpu(a->type);
		u32 len;

		if (type == AT_END)
			break;
		if (type == 0)
			return -EIO;
		len = le32_to_cpu(a->length);
		if (len < 8 || off + len > rec_len)
			return -EIO;
		if (n >= max)
			return -EIO;
		out[n].type = type;
		out[n].off = off;
		out[n].len = len;
		out[n].inst = le16_to_cpu(a->instance);
		if (a->non_resident)
			out[n].lowest_vcn =
				le64_to_cpu(a->data.non_resident.lowest_vcn);
		else
			out[n].lowest_vcn = 0;
		n++;
		off += len;
	}
	*n_out = n;
	return 0;
}

/* Compare two attribute records' bytes, ignoring the 2-byte
 * instance field at offset 14 (the move reassigns instances
 * 0/1/2; everything else is copied verbatim). */
static bool r94_attr_bytes_equal(const struct attr_record *a, const struct attr_record *b,
				 u32 len)
{
	if (len < 16)
		return false;
	if (memcmp(a, b, 14))
		return false;
	return !memcmp((const u8 *)a + 16, (const u8 *)b + 16, len - 16);
}

/* Find an attribute by (type, lowest_vcn) in a walked list. */
static int r94_find_attr(const struct r94_rec_attr *list, int n,
			 u32 type, u64 lowest_vcn)
{
	int i;

	for (i = 0; i < n; i++)
		if (list[i].type == type && list[i].lowest_vcn == lowest_vcn)
			return i;
	return -1;
}

/* r146_ia_pairs_grew - round 146, S4: verify a moved $INDEX_ALLOCATION
 * segment's pairs grew by exactly the split's new blocks.
 *
 * The r94 shape-A validator pins moved attributes byte-identical
 * (except instance), but a deep-cascade create can relocate the
 * $INDEX_ROOT together with the $INDEX_ALLOCATION's last segment:
 * the base record runs out of room while the split is growing the
 * segment's mapping pairs, so the segment moves to the fresh extent
 * and its pairs grow there by the new blocks the split allocates.
 * The pairs growth is the split's own change, not a different
 * relocation shape: it is validated here, decoded by runs
 * (pairs_grew_by_runs — the same ground truth the split staging
 * applies to the same pair lists immediately after this validator),
 * and the whole-record replacement carries the grown pairs in the
 * dest record's live bytes. The header fields that move with the
 * growth (length, highest_vcn, sizes) are re-validated by the
 * staging's pairs/sizes guards, and the pairs record applies
 * against the live layout step 0 establishes. Returns 0 when the
 * dest pairs are the snapshot pairs plus new blocks, -ENOENT
 * otherwise. */
static int r146_ia_pairs_grew(struct ntfs_index_stage_ctx *ctx,
			      const struct attr_record *sa,
			      const struct attr_record *da,
			      u32 root_block_size)
{
	u16 s_off, d_off;
	u32 s_len, d_len;
	u16 ncl;
	u64 new_vcns[R145_MAX_NEW], new_lcns[R145_MAX_NEW];
	bool new_extends[R145_MAX_NEW];
	int n_new = 0;

	if (!sa->non_resident || !da->non_resident)
		return -ENOENT;
	s_off = le16_to_cpu(sa->data.non_resident.mapping_pairs_offset);
	d_off = le16_to_cpu(da->data.non_resident.mapping_pairs_offset);
	s_len = le32_to_cpu(sa->length);
	d_len = le32_to_cpu(da->length);
	if (s_off != d_off || s_off < 0x40 || s_off >= s_len ||
	    d_off >= d_len || s_len - s_off > 0xffff ||
	    d_len - d_off > 0xffff)
		return -ENOENT;
	if (!root_block_size || root_block_size & (root_block_size - 1) ||
	    root_block_size < ctx->vol->cluster_size ||
	    root_block_size % ctx->vol->cluster_size)
		return -ENOENT;
	ncl = (u16)(root_block_size >> ctx->vol->cluster_size_bits);
	if (!ncl)
		return -ENOENT;
	return pairs_grew_by_runs((const u8 *)sa + s_off,
				  (u16)(s_len - s_off),
				  (const u8 *)da + d_off,
				  (u16)(d_len - d_off),
				  le64_to_cpu(sa->data.non_resident.lowest_vcn),
				  ncl, new_vcns, new_lcns, new_extends,
				  &n_new);
}

/* Validate the root relocation is exactly shape A. On success
 * returns 0 and stores the dest record's full mref (with sequence)
 * in @dest_mref_out; on any mismatch returns -ENOENT and the caller
 * aborts the split. @root_ctx is the resolved root's search context
 * (its list entry carries the dest mref); @a_root is the live root
 * attribute record, @root_vlen its live value length. */
static int r94_validate_root_relocation(struct ntfs_index_stage_ctx *ctx,
			struct ntfs_inode *dir_ni,
			const struct mft_record *dir_mrec,
			u64 root_mft_no,
			const struct ntfs_attr_search_ctx *root_ctx,
			const struct attr_record *a_root, u32 root_vlen,
			u64 *dest_mref_out)
{
	const struct mft_record *snap_rec;
	struct mft_record *dest_rec;
	struct ntfs_inode *dest_ni = NULL;
	struct r94_rec_attr snap_attrs[16], live_attrs[16], dest_attrs[16];
	int n_snap, n_live, n_dest, i, j;
	u64 dest_mref;
	u32 rec_size;
	u32 root_block_size = 0;
	int err;

	/* The index block size, for the $IA pairs-growth check
	 * below (round 146, S4): bytes_per_index_block in the
	 * $INDEX_ROOT value header. Zero when unreadable — the
	 * pairs-growth proof then fails closed. */
	{
		u16 voff = le16_to_cpu(a_root->data.resident.value_offset);

		if (root_vlen >= 12 &&
		    (u32)voff + 12 <= le32_to_cpu(a_root->length))
			root_block_size =
				le32_to_cpu(*(const u32 *)((const u8 *)a_root +
							   voff + 8));
	}

	/* (1) A move happened, and the snapshot bytes exist. */
	if (root_mft_no == ctx->snap->snap_split_root_mft_no)
		return -ENOENT;
	if (!ctx->snap->snap_split_base_rec || !ctx->snap->snap_split_base_rec_len)
		return -ENOENT;
	/* (2) The root value is unchanged — the split did not touch
	 * it, so no root record needs staging. Round 151: it may
	 * also have GROWN by the split's median while it relocated
	 * (k=779: 264 -> 368, exactly leaf_median_len + 8) — the
	 * split's cascade reached the root after the D14 move. The
	 * growth is pinned precisely downstream (root_delta ==
	 * the median length, in stage_index_split) and staged
	 * whole-value by step 1, so this check only pins that
	 * the root did not shrink (a shrink is the reparent-stub
	 * shape, not A) and that the equal case is still
	 * byte-identical. */
	if (root_vlen < ctx->snap->snap_split_root_len)
		return -ENOENT;
	if (root_vlen > le32_to_cpu(a_root->length) -
			le16_to_cpu(a_root->data.resident.value_offset))
		return -ENOENT;
	if (root_vlen == ctx->snap->snap_split_root_len &&
	    memcmp((const u8 *)a_root +
			le16_to_cpu(a_root->data.resident.value_offset),
		   ctx->snap->snap_split_root, root_vlen))
		return -ENOENT;
	/* (3) The dest record is beyond the snapshot $MFT:$DATA — it
	 * was allocated mid-transaction. */
	if (ctx->n_data == 0)
		return -ENOENT;
	rec_size = ctx->vol->mft_record_size;
	if (root_mft_no * (u64)rec_size < ctx->snap_data[0].data)
		return -ENOENT;
	/* (4) The dest mref comes from the root's list entry. */
	if (!root_ctx || !root_ctx->al_entry)
		return -ENOENT;
	dest_mref = le64_to_cpu(root_ctx->al_entry->mft_reference);
	if ((dest_mref & 0x0000ffffffffffffULL) != root_mft_no)
		return -ENOENT;
	/* (5) Map the dest record through the directory's extent
	 * list and walk all three layouts. */
	dest_rec = map_extent_mft_record(dir_ni, dest_mref, &dest_ni);
	if (IS_ERR(dest_rec))
		return -ENOENT;
	if ((le64_to_cpu(dest_rec->base_mft_record) & 0x0000ffffffffffffULL) != dir_ni->mft_no) {
		unmap_extent_mft_record(dest_ni);
		return -ENOENT;
	}
	snap_rec = (const struct mft_record *)ctx->snap->snap_split_base_rec;
	err = r94_walk_rec(snap_rec, ctx->snap->snap_split_base_rec_len,
			   snap_attrs, 16, &n_snap);
	if (!err)
		err = r94_walk_rec(dir_mrec, le32_to_cpu(dir_mrec->bytes_in_use),
				   live_attrs, 16, &n_live);
	if (!err)
		err = r94_walk_rec(dest_rec,
				   le32_to_cpu(dest_rec->bytes_in_use),
				   dest_attrs, 16, &n_dest);
	if (err) {
		unmap_extent_mft_record(dest_ni);
		return -ENOENT;
	}
	/* (6) The dest holds exactly the attributes that left the
	 * base record (snapshot minus live, by type+lowest_vcn), and
	 * their bytes match the snapshot's except the instance. */
	{
		struct r94_rec_attr moved[16];
		int n_moved = 0;

		for (i = 0; i < n_snap; i++) {
			if (r94_find_attr(live_attrs, n_live,
					  snap_attrs[i].type,
					  snap_attrs[i].lowest_vcn) >= 0)
				continue;
			if (n_moved >= 16) {
				unmap_extent_mft_record(dest_ni);
				return -ENOENT;
			}
			moved[n_moved++] = snap_attrs[i];
		}
		if (n_moved != n_dest) {
			unmap_extent_mft_record(dest_ni);
			return -ENOENT;
		}
		for (i = 0; i < n_moved; i++) {
			const struct attr_record *sa, *da;

			j = r94_find_attr(dest_attrs, n_dest, moved[i].type,
					  moved[i].lowest_vcn);
			if (j < 0) {
				unmap_extent_mft_record(dest_ni);
				return -ENOENT;
			}
			sa = (const struct attr_record *)((const u8 *)snap_rec +
						   moved[i].off);
			da = (const struct attr_record *)((const u8 *)dest_rec +
						   dest_attrs[j].off);
			if (moved[i].len != dest_attrs[j].len ||
			    !r94_attr_bytes_equal(sa, da, moved[i].len)) {
				/* Round 151: the moved $INDEX_ROOT may
				 * have grown by the split's median (see
				 * check (2)) — the dest attribute is
				 * longer, and the median insertion shifts
				 * the value bytes, so neither the length
				 * nor the byte comparison can hold. The
				 * growth is pinned precisely downstream
				 * (root_delta == the median length) and
				 * carried whole-value by step 1. A shrunk
				 * root is still not shape A. */
				if (moved[i].type == AT_INDEX_ROOT &&
				    dest_attrs[j].len > moved[i].len)
					continue;
				/* Round 146, S4: the $INDEX_ALLOCATION's
				 * last segment may have grown its mapping
				 * pairs mid-transaction (see
				 * r146_ia_pairs_grew). Any other moved
				 * attribute, or any other difference in
				 * this one, is still not shape A. */
				if (moved[i].type != AT_INDEX_ALLOCATION ||
				    moved[i].lowest_vcn !=
				    ctx->snap->snap_split_ia.lowest_vcn ||
				    r146_ia_pairs_grew(ctx, sa, da,
						       root_block_size)) {
					unmap_extent_mft_record(dest_ni);
					return -ENOENT;
				}
			}
		}
	}
	/* (7) The $BITMAP stayed in the base record, and the base
	 * gained an $ATTRIBUTE_LIST. The $INDEX_ALLOCATION's first
	 * segment stayed in the base in shape A, but in the S4
	 * shape (round 146) it moved to the dest record with the
	 * root — the pairs growth that forced the move is pinned
	 * by check (6), and the split staging resolves both
	 * segments through the $ATTRIBUTE_LIST. */
	if ((r94_find_attr(live_attrs, n_live, AT_INDEX_ALLOCATION, 0) < 0 &&
	     r94_find_attr(dest_attrs, n_dest, AT_INDEX_ALLOCATION, 0) < 0) ||
	    r94_find_attr(live_attrs, n_live, AT_BITMAP, 0) < 0 ||
	    r94_find_attr(live_attrs, n_live, AT_ATTRIBUTE_LIST, 0) < 0) {
		unmap_extent_mft_record(dest_ni);
		return -ENOENT;
	}
	/* (8) The $ATTRIBUTE_LIST is consistent with the move: its
	 * entries (type, mft, instance) are exactly the attributes
	 * in the live base plus the dest, minus the list itself. */
	{
		const struct attr_record *list_a;
		const u8 *lv;
		u32 lvlen, off;
		int n_list = 0;

		i = r94_find_attr(live_attrs, n_live, AT_ATTRIBUTE_LIST, 0);
		list_a = (const struct attr_record *)((const u8 *)dir_mrec +
					       live_attrs[i].off);
		if (list_a->non_resident) {
			unmap_extent_mft_record(dest_ni);
			return -ENOENT;
		}
		lv = (const u8 *)list_a +
			le16_to_cpu(list_a->data.resident.value_offset);
		lvlen = le32_to_cpu(list_a->data.resident.value_length);
		if (lvlen > le32_to_cpu(list_a->length) -
				le16_to_cpu(list_a->data.resident.value_offset)) {
			unmap_extent_mft_record(dest_ni);
			return -ENOENT;
		}
		off = 0;
		while (off + 26 <= lvlen) {
			const struct attr_list_entry *e =
				(const struct attr_list_entry *)(lv + off);
			u16 elen = le16_to_cpu(e->length);
			u64 emft;
			u16 einst;
			u32 etype;
			bool found = false;

			if (elen < 26 || off + elen > lvlen) {
				unmap_extent_mft_record(dest_ni);
				return -ENOENT;
			}
			etype = le32_to_cpu(e->type);
			emft = le64_to_cpu(e->mft_reference) &
				0x0000ffffffffffffULL;
			einst = le16_to_cpu(e->instance);
			/* Match by (type, mft, instance) in live base
			 * or dest. */
			for (j = 0; j < n_live && !found; j++) {
				if (live_attrs[j].type == etype &&
				    live_attrs[j].inst == einst &&
				    emft == dir_ni->mft_no)
					found = true;
			}
			for (j = 0; j < n_dest && !found; j++) {
				if (dest_attrs[j].type == etype &&
				    dest_attrs[j].inst == einst &&
				    emft == root_mft_no)
					found = true;
			}
			if (!found) {
				unmap_extent_mft_record(dest_ni);
				return -ENOENT;
			}
			n_list++;
			off += (elen + 7) & ~7U;
		}
		if (n_list != n_live + n_dest - 1) {
			unmap_extent_mft_record(dest_ni);
			return -ENOENT;
		}
	}
	unmap_extent_mft_record(dest_ni);
	*dest_mref_out = dest_mref;
	return 0;
}

/* Stage the validated root relocation (round 94, G40a): $MFT
 * re-staging, then Deallocate(base, undo=snapshot) +
 * Initialize(base, live), then Initialize(dest, live). Called from
 * stage_index_split's emission section, before the existing split
 * records. Returns 0 or -ENOENT (caller aborts the split). */
static int r94_stage_root_relocation(struct ntfs_index_stage_ctx *ctx,
				     struct ntfs_inode *dir_ni,
				     const struct mft_record *dir_mrec,
				     u64 dest_mref)
{
	struct mft_record *dest_rec;
	struct ntfs_inode *dest_ni = NULL;
	u32 saved_nstaged;
	int err;
	u64 vcn, page_lcn;
	u16 cluster_off;

	/* Round 265: a carrier that cannot re-stage $MFT (rename,
	 * phase 1) fails closed before staging anything. */
	if (!ctx->mft_ext_nstaged || !ctx->restage_mft)
		return -ENOENT;
	/* (iv) Re-stage $MFT after the add: the pre-add call only
	 * covered the new file's record; the extent record needs
	 * $MFT:$DATA growth and $MFT:$BITMAP bits staged before any
	 * record targeting it can apply. Preserve the pre-add staged
	 * count (the abort path tests it for nonzero). */
	saved_nstaged = (*ctx->mft_ext_nstaged);
	err = ctx->restage_mft(ctx->restage_arg);
	if (err) {
		/* Round 188: keep the larger count — the failed
		 * re-call may itself have staged extension records
		 * before failing (create_mft_sizes records them
		 * on non-EAGAIN errors), and overwriting with the
		 * saved count would lose them. */
		if ((*ctx->mft_ext_nstaged) < saved_nstaged)
			(*ctx->mft_ext_nstaged) = saved_nstaged;
		return -ENOENT;
	}
	if ((*ctx->mft_ext_nstaged) < saved_nstaged)
		(*ctx->mft_ext_nstaged) = saved_nstaged;
	/* Replace the base record wholesale: Deallocate (undo =
	 * snapshot bytes) then Initialize (live bytes). */
	err = mft_coords(ctx->vol, dir_ni->mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (!err)
		err = ntfs_log_txn_deallocate_record(
			ctx->t, ctx->vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			(const u8 *)ctx->snap->snap_split_base_rec,
			ctx->snap->snap_split_base_rec_len);
	if (!err)
		err = ntfs_log_txn_init_record(
			ctx->t, ctx->vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			(const u8 *)dir_mrec,
			le32_to_cpu(dir_mrec->bytes_in_use));
	if (err)
		return -ENOENT;
	/* Initialise the fresh extent record with its live bytes. */
	dest_rec = map_extent_mft_record(dir_ni, dest_mref, &dest_ni);
	if (IS_ERR(dest_rec))
		return -ENOENT;
	err = mft_coords(ctx->vol, dest_mref & 0x0000ffffffffffffULL,
			 &vcn, &cluster_off, &page_lcn);
	if (!err)
		err = ntfs_log_txn_init_record(
			ctx->t, ctx->vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			(const u8 *)dest_rec,
			le32_to_cpu(dest_rec->bytes_in_use));
	unmap_extent_mft_record(dest_ni);
	return err ? -ENOENT : 0;
}

/*
 * IA last-segment append/shrink validation + staging (round 95,
 * G40b). When the $INDEX_ALLOCATION's last segment moves
 * mid-transaction — a new last segment in a fresh record
 * (append) or the last segment removed and its runs re-packed
 * into the first segment (shrink) — the snapshot and stage
 * resolve different last segments via ia_last_segment, so the
 * mft_no guard refuses the split. The split is staged instead
 * of aborted by validating the change is exactly an append or
 * a shrink and replacing the affected records wholesale in
 * the log, following the G40a whole-record-replacement pattern:
 *
 *   $MFT re-staging (ntfs_journal_create_mft_sizes again, so
 *     records allocated during the add are covered — the
 *     pre-add call does not see them)
 *   Deallocate(record 5, undo = snapshot bytes) +
 *     Initialize(record 5, live bytes) — covers the first
 *     segment's pairs change, the $ATTRIBUTE_LIST update and
 *     the bitmap move in one exact operation (a Delete+Create
 *     of the $FILE_NAME would shift link_count and is unsafe
 *     — round 94)
 *   Append: Initialize(new segment record, live bytes) +
 *     SetBitmap for its $MFT:$BITMAP bit
 *   Shrink: Deallocate(old segment record, undo = snapshot
 *     bytes) + ClearBits for its $MFT:$BITMAP bit
 *
 * The step-2 pairs record is skipped in shape B: its content
 * is carried by the Initializes, and staging it would target
 * the wrong record with a bogus undo. The step-3 sizes record
 * (first segment) and steps 4-9 (blocks, bitmap bits) are
 * unchanged. A pure re-pack with no new clusters (the split
 * reuses an already-mapped block — ntfs_index_rm_leaf clears
 * only the $IA $BITMAP bit, the clusters stay mapped) is NOT
 * stageable here: the reused block's content has no snapshot
 * undo, so it aborts to unjournaled as before. Any failure
 * aborts (-ENOENT), the safe fallback.
 *
 * Order matters, as in G40a: the $MFT re-stage and the record
 * replacements come FIRST (step 0b, after step 0), so the
 * pairs/sizes records below apply against the live layout.
 */

#define R95_IA_SEG_APPEND 1
#define R95_IA_SEG_SHRINK 2
#define R95_IA_SEG_LAST_SPLIT 3

struct r95_ia_seg_change {
	int shape;		/* APPEND, SHRINK or LAST_SPLIT */
	u64 seg_mref;		/* full mref of the new (append), removed
				 * (shrink) or split (last-split) segment
				 * record */
	u64 seg_mft_no;		/* its record number */
};

/* The live $INDEX_ALLOCATION $I30 segments, from the directory's
 * in-memory $ATTRIBUTE_LIST (same walk as ia_last_segment, all
 * segments instead of the last). With no list there is one
 * segment in the base record. Returns the count, or a negative
 * errno. */
static int r95_live_ia_segs(struct ntfs_inode *dir_ni, u64 *mrefs,
			    u64 *lowest_vcns, int max)
{
	u8 *al;
	u32 size, p = 0;
	int n = 0;

	if (!NInoAttrList(dir_ni)) {
		if (max < 1)
			return -ENOSPC;
		mrefs[0] = dir_ni->mft_no;
		lowest_vcns[0] = 0;
		return 1;
	}
	al = dir_ni->attr_list;
	size = dir_ni->attr_list_size;
	if (!al || size < 26)
		return -EIO;
	while (p + 26 <= size) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(al + p);
		u16 elen = le16_to_cpu(e->length);

		if (elen < 26 || (elen & 7) || p + elen > size)
			return -EIO;
		if (le32_to_cpu(e->type) == le32_to_cpu(AT_INDEX_ALLOCATION) &&
		    e->name_length == 4 &&
		    e->name_offset >= 26 &&
		    e->name_offset + 4 * 2 <= elen &&
		    !memcmp(al + p + e->name_offset, I30, 4 * 2)) {
			if (n >= max)
				return -ENOSPC;
			if (n > 0 && le64_to_cpu(e->lowest_vcn) <=
			    lowest_vcns[n - 1])
				return -EIO;
			mrefs[n] = le64_to_cpu(e->mft_reference);
			lowest_vcns[n] = le64_to_cpu(e->lowest_vcn);
			n++;
		}
		p += elen;
	}
	return n ? n : -ENOENT;
}

/* The snapshot $INDEX_ALLOCATION $I30 segments, from the
 * $ATTRIBUTE_LIST value captured at snapshot time
 * (snap_split_dir_list). With no list captured there is one
 * segment in the base record. A capture failure (allocation)
 * also reads as a single segment — the validator then aborts
 * any move, since the snapshot's last segment will not match
 * the single-segment claim. Returns the count, or a negative
 * errno. */
static int r95_snap_ia_segs(struct ntfs_index_stage_ctx *ctx, u64 dir_mft_no,
			    u64 *mrefs, u64 *lowest_vcns, int max)
{
	const u8 *lv;
	u32 lvlen, off = 0;
	int n = 0;

	if (!ctx->snap->snap_split_dir_list || !ctx->snap->snap_split_dir_list_len) {
		if (max < 1)
			return -ENOSPC;
		mrefs[0] = dir_mft_no;
		lowest_vcns[0] = 0;
		return 1;
	}
	lv = ctx->snap->snap_split_dir_list;
	lvlen = ctx->snap->snap_split_dir_list_len;
	if (lvlen < 26)
		return -EIO;
	while (off + 26 <= lvlen) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(lv + off);
		u16 elen = le16_to_cpu(e->length);

		if (elen < 26 || (elen & 7) || off + elen > lvlen)
			return -EIO;
		if (le32_to_cpu(e->type) == le32_to_cpu(AT_INDEX_ALLOCATION) &&
		    e->name_length == 4 &&
		    e->name_offset >= 26 &&
		    e->name_offset + 4 * 2 <= elen &&
		    !memcmp(lv + off + e->name_offset, I30, 4 * 2)) {
			if (n >= max)
				return -ENOSPC;
			if (n > 0 && le64_to_cpu(e->lowest_vcn) <=
			    lowest_vcns[n - 1])
				return -EIO;
			mrefs[n] = le64_to_cpu(e->mft_reference);
			lowest_vcns[n] = le64_to_cpu(e->lowest_vcn);
			n++;
		}
		off += elen;
	}
	return n ? n : -ENOENT;
}

/* Fetch one live $INDEX_ALLOCATION segment's mapping pairs: map
 * its record (base or extent), verify the attribute's lowest_vcn,
 * copy the pairs. The caller kfrees *pairs_out. Returns 0 or a
 * negative errno. */
static int r95_fetch_seg_pairs(struct ntfs_inode *dir_ni, u64 mref,
			       u64 lowest_vcn, u8 **pairs_out,
			       u16 *len_out)
{
	struct mft_record *m = NULL;
	struct ntfs_inode *ni = NULL;
	const struct attr_record *a;
	u16 off = 0, pairs_off;
	u32 len;
	u8 *copy;
	int err = -ENOENT;

	if (MREF(mref) == dir_ni->mft_no) {
		m = map_mft_record(dir_ni);
		if (IS_ERR(m))
			return PTR_ERR(m);
	} else {
		m = map_extent_mft_record(dir_ni, mref, &ni);
		if (IS_ERR(m))
			return PTR_ERR(m);
	}
	a = find_attr(m, AT_INDEX_ALLOCATION, I30, 4, &off);
	if (!a || !a->non_resident ||
	    le64_to_cpu(a->data.non_resident.lowest_vcn) != lowest_vcn)
		goto out;
	len = le32_to_cpu(a->length);
	pairs_off = le16_to_cpu(a->data.non_resident.mapping_pairs_offset);
	if (pairs_off >= len)
		goto out;
	copy = kmalloc(len - pairs_off, GFP_NOFS);
	if (!copy) {
		err = -ENOMEM;
		goto out;
	}
	memcpy(copy, (const u8 *)a + pairs_off, len - pairs_off);
	*pairs_out = copy;
	*len_out = (u16)(len - pairs_off);
	err = 0;
out:
	if (ni)
		unmap_extent_mft_record(ni);
	else
		unmap_mft_record(dir_ni);
	return err;
}

/* Validate the IA segment change is exactly an append, a
 * shrink, or a same-record last-segment split. On success
 * returns 0, fills @chg and the new-block arrays (from the
 * multi-segment map comparison — n_new may be 0 only for a
 * pure re-pack, which is NOT stageable and returns -ENOENT);
 * on any mismatch returns -ENOENT and the caller aborts the
 * split (counting it in ntfs_test_split_aborts_ia_segment). */
static int r95_validate_ia_segment_change(struct ntfs_index_stage_ctx *ctx,
			struct ntfs_inode *dir_ni, u16 ncl,
			u64 *new_vcns, u64 *new_lcns,
			bool *new_extends, int *n_new_out,
			struct r95_ia_seg_change *chg)
{
	u64 snap_mrefs[NTFS_JOURNAL_MAX_MFT_SEGS],
	    snap_vcns[NTFS_JOURNAL_MAX_MFT_SEGS],
	    live_mrefs[NTFS_JOURNAL_MAX_MFT_SEGS],
	    live_vcns[NTFS_JOURNAL_MAX_MFT_SEGS];
	struct pairs_seg snap_segs[NTFS_JOURNAL_MAX_MFT_SEGS],
		live_segs[NTFS_JOURNAL_MAX_MFT_SEGS];
	u8 *live_pairs[NTFS_JOURNAL_MAX_MFT_SEGS] = { NULL };
	u16 live_lens[NTFS_JOURNAL_MAX_MFT_SEGS];
	int n_snap, n_live, n_new = 0, i;
	int err = -ENOENT;

	n_snap = r95_snap_ia_segs(ctx, dir_ni->mft_no, snap_mrefs,
				  snap_vcns, NTFS_JOURNAL_MAX_MFT_SEGS);
	n_live = r95_live_ia_segs(dir_ni, live_mrefs, live_vcns,
				  NTFS_JOURNAL_MAX_MFT_SEGS);
	if (n_snap < 0 || n_live < 0)
		return -ENOENT;
	/* The first segment is the lowest-vcn one (0) in both the
	 * snapshot and the live list — it is not always in the
	 * base record (round 147, S5a: D14 relocation moves the
	 * whole $IA out of the base). Its identity is pinned by
	 * the append/shrink loops below, which require every
	 * pre-existing live segment to match the snapshot's by
	 * record and lowest_vcn. The snapshot's last segment is
	 * the one the snapshot captured. A >2-segment $IA needs
	 * the all-segments snapshot (round 147, S5b) — without
	 * it the middle segments' pairs cannot be described. */
	if (snap_vcns[0] != 0 ||
	    live_vcns[0] != 0 ||
	    MREF(snap_mrefs[n_snap - 1]) != ctx->snap->snap_split_ia.mft_no ||
	    snap_vcns[n_snap - 1] != ctx->snap->snap_split_ia.lowest_vcn ||
	    (n_snap > 2 && ctx->snap->snap_split_ia_nsegs != n_snap))
		return -ENOENT;
	if (n_live == n_snap + 1) {
		/* Append: the first n_snap live segments are the
		 * snapshot's, unchanged; the new last segment has a
		 * higher lowest_vcn. */
		for (i = 0; i < n_snap; i++) {
			if (MREF(live_mrefs[i]) != MREF(snap_mrefs[i]) ||
			    live_vcns[i] != snap_vcns[i])
				return -ENOENT;
		}
		if (live_vcns[n_live - 1] <= snap_vcns[n_snap - 1])
			return -ENOENT;
		chg->shape = R95_IA_SEG_APPEND;
		chg->seg_mref = live_mrefs[n_live - 1];
		chg->seg_mft_no = MREF(live_mrefs[n_live - 1]);
		/* The new record must be beyond the snapshot
		 * $MFT:$DATA — allocated mid-transaction. A reused
		 * freed record cannot be verified free at snapshot
		 * time, so it aborts. */
		if (ctx->n_data == 0)
			return -ENOENT;
		if (chg->seg_mft_no * (u64)ctx->vol->mft_record_size <
		    ctx->snap_data[0].data)
			return -ENOENT;
	} else if (n_live == n_snap - 1 && n_snap >= 2) {
		/* Shrink: the live segments are the snapshot's
		 * minus the last one. */
		for (i = 0; i < n_live; i++) {
			if (MREF(live_mrefs[i]) != MREF(snap_mrefs[i]) ||
			    live_vcns[i] != snap_vcns[i])
				return -ENOENT;
		}
		chg->shape = R95_IA_SEG_SHRINK;
		chg->seg_mref = snap_mrefs[n_snap - 1];
		chg->seg_mft_no = MREF(snap_mrefs[n_snap - 1]);
		/* The removed record must really be freed: its
		 * $MFT:$BITMAP bit clear (the allocator's ground
		 * truth — ntfs_mft_record_free clears it), and its
		 * snapshot bytes captured (the Deallocate undo). */
		if (!ctx->snap->snap_split_ia_seg_rec ||
		    !ctx->snap->snap_split_ia_seg_rec_len)
			return -ENOENT;
		{
			u8 byte = 0;
			s64 nread = ntfs_inode_attr_pread(
				VFS_I(NTFS_I(ctx->vol->mftbmp_ino)),
				(s64)(chg->seg_mft_no >> 3), 1, &byte);

			if (nread != 1 ||
			    (byte >> (chg->seg_mft_no & 7)) & 1)
				return -ENOENT;
		}
	} else if (n_live == n_snap) {
		/* Round 152: same-record last-segment split — the
		 * last segment's low VCNs migrated to the first
		 * segment in the same record (same segment count,
		 * same records, last segment's lowest_vcn advanced;
		 * the first segment absorbed the low VCNs). The
		 * last segment lost its first runs and gained new
		 * blocks at the end. */
		for (i = 0; i < n_snap; i++) {
			if (MREF(live_mrefs[i]) != MREF(snap_mrefs[i]))
				return -ENOENT;
			if (i < n_snap - 1 &&
			    live_vcns[i] != snap_vcns[i])
				return -ENOENT;
		}
		if (live_vcns[n_live - 1] <= snap_vcns[n_snap - 1])
			return -ENOENT;
		chg->shape = R95_IA_SEG_LAST_SPLIT;
		chg->seg_mref = live_mrefs[n_live - 1];
		chg->seg_mft_no = MREF(live_mrefs[n_live - 1]);
		/* The last segment record's snapshot bytes are the
		 * Deallocate undo for the whole-record replacement
		 * staging. They are only captured when the last
		 * segment lives in an extent record; a base-record
		 * last segment is covered by snap_split_base_rec,
		 * which this shape does not stage — abort there. */
		if (!ctx->snap->snap_split_ia_seg_rec ||
		    !ctx->snap->snap_split_ia_seg_rec_len)
			return -ENOENT;
		/* The first segment must live in the base record:
		 * the staging replaces the base record wholesale
		 * to carry its pairs growth. An extent-record
		 * first segment is not staged by this shape. */
		if (MREF(snap_mrefs[0]) != dir_ni->mft_no)
			return -ENOENT;
	} else {
		/* A pure move (same count, different record) or any
		 * other shape is not describable here. */
		return -ENOENT;
	}
	/* The mapping, compared across the segments: every
	 * snapshot segment's pairs against every live segment's
	 * pairs (a single segment is both first and last). For
	 * <= 2 segments the snapshot first + last pairs are the
	 * whole map; for > 2 the all-segments snapshot (round
	 * 147, S5b) supplies the middle segments. */
	if (ctx->snap->snap_split_ia_nsegs == n_snap) {
		for (i = 0; i < n_snap; i++) {
			if (!ctx->snap->snap_split_ia_segs[i].pairs) {
				err = -ENOENT;
				goto out;
			}
			snap_segs[i].pairs =
				ctx->snap->snap_split_ia_segs[i].pairs;
			snap_segs[i].len =
				ctx->snap->snap_split_ia_segs[i].pairs_len;
			snap_segs[i].lowest_vcn =
				ctx->snap->snap_split_ia_segs[i].lowest_vcn;
		}
	} else {
		snap_segs[0].pairs = ctx->snap->snap_split_ia_first.pairs;
		snap_segs[0].len = ctx->snap->snap_split_ia_first.pairs_len;
		snap_segs[0].lowest_vcn = 0;
		if (n_snap == 2) {
			snap_segs[1].pairs = ctx->snap->snap_split_ia.pairs;
			snap_segs[1].len = ctx->snap->snap_split_ia.pairs_len;
			snap_segs[1].lowest_vcn =
				ctx->snap->snap_split_ia.lowest_vcn;
		}
	}
	for (i = 0; i < n_live; i++) {
		live_pairs[i] = NULL;
		live_lens[i] = 0;
		err = r95_fetch_seg_pairs(dir_ni, live_mrefs[i],
					  live_vcns[i],
					  &live_pairs[i], &live_lens[i]);
		if (err) {
			goto out;
		}
		live_segs[i].pairs = live_pairs[i];
		live_segs[i].len = live_lens[i];
		live_segs[i].lowest_vcn = live_vcns[i];
	}
	err = pairs_segments_grew_by_runs(snap_segs, n_snap,
					  live_segs, n_live, ncl,
					  new_vcns, new_lcns,
					  new_extends, &n_new);
	if (err) {
		goto out;
	}
	/* Round 309: n_new == 0 here is a pure re-pack combined
	 * with the segment move — the caller merges the reused
	 * blocks from the bitmap diff (strictly, since no
	 * pairs-found block exists) and aborts if none is found.
	 * The reused block's content stages whole-value with a
	 * Noop undo, as in the round-177 pure re-pack. */
	*n_new_out = n_new;
	err = 0;
out:
	for (i = 0; i < NTFS_JOURNAL_MAX_MFT_SEGS; i++)
		kfree(live_pairs[i]);
	return err;
}

/* Stage a SetBits for one $MFT:$BITMAP bit (round 265: the
 * carrier-agnostic form of ntfs_journal_create_bitmap, which
 * stages the same record through the create carrier). */
static int stage_mft_bitmap_set(struct ntfs_index_stage_ctx *ctx,
				struct ntfs_volume *vol, u64 mft_no)
{
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	err = bitmap_coords(vol, mft_no, &vcn, &cluster_off, &page_lcn);
	if (err)
		return err;
	return ntfs_log_txn_set_bitmap(ctx->t, vol->log_mft_bitmap_attr,
				       vcn, cluster_off, page_lcn,
				       (u32)mft_no, 1, true);
}

/* Stage a ClearBits for one $MFT:$BITMAP bit (round 95, G40b):
 * the mirror of ntfs_journal_create_bitmap (set), for a record
 * freed mid-transaction. */
static int r95_stage_mft_bitmap_clear(struct ntfs_index_stage_ctx *ctx,
				      struct ntfs_volume *vol, u64 mft_no)
{
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	err = bitmap_coords(vol, mft_no, &vcn, &cluster_off, &page_lcn);
	if (err)
		return err;
	return ntfs_log_txn_set_bitmap(ctx->t, vol->log_mft_bitmap_attr,
				       vcn, cluster_off, page_lcn,
				       (u32)mft_no, 1, false);
}

/* Stage the validated IA segment change (round 95, G40b): $MFT
 * re-staging + whole-record replacement of record 5 (unless
 * @base_replaced — step 0 already did both when the root
 * relocated), then the segment record itself. For a same-record
 * last-segment split (round 152) the segment record itself is
 * replaced wholesale (Deallocate + Initialize) with no bitmap
 * change. Returns 0 or -ENOENT (caller aborts the split). */
static int r95_stage_ia_segment_change(struct ntfs_index_stage_ctx *ctx,
			struct ntfs_inode *dir_ni,
			const struct mft_record *dir_mrec,
			const struct r95_ia_seg_change *chg,
			bool base_replaced)
{
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (!base_replaced &&
	    (!ctx->mft_ext_nstaged || !ctx->restage_mft))
		return -ENOENT;
	if (!base_replaced) {
		u32 saved_nstaged = (*ctx->mft_ext_nstaged);

		/* (iv) Re-stage $MFT after the add (same as G40a):
		 * the pre-add call does not cover records allocated
		 * during the add. Preserve the pre-add staged count. */
		err = ctx->restage_mft(ctx->restage_arg);
		if (err) {
			/* Round 188: keep the larger count — the
			 * failed re-call may itself have staged
			 * extension records before failing
			 * (create_mft_sizes records them on
			 * non-EAGAIN errors), and overwriting with
			 * the saved count would lose them. */
			if ((*ctx->mft_ext_nstaged) < saved_nstaged)
				(*ctx->mft_ext_nstaged) = saved_nstaged;
			return -ENOENT;
		}
		if ((*ctx->mft_ext_nstaged) < saved_nstaged)
			(*ctx->mft_ext_nstaged) = saved_nstaged;
		/* Replace the base record wholesale: Deallocate
		 * (undo = snapshot bytes) then Initialize (live
		 * bytes). */
		err = mft_coords(ctx->vol, dir_ni->mft_no, &vcn,
				 &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_deallocate_record(
				ctx->t, ctx->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				(const u8 *)ctx->snap->snap_split_base_rec,
				ctx->snap->snap_split_base_rec_len);
		if (!err)
			err = ntfs_log_txn_init_record(
				ctx->t, ctx->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				(const u8 *)dir_mrec,
				le32_to_cpu(dir_mrec->bytes_in_use));
		if (err) {
			return -ENOENT;
		}
	}
	if (chg->shape == R95_IA_SEG_APPEND) {
		struct mft_record *seg_rec;
		struct ntfs_inode *seg_ni = NULL;

		/* Initialise the fresh segment record with its
		 * live bytes, then set its $MFT:$BITMAP bit. */
		seg_rec = map_extent_mft_record(dir_ni, chg->seg_mref,
						&seg_ni);
		if (IS_ERR(seg_rec)) {
			return -ENOENT;
		}
		err = mft_coords(ctx->vol, chg->seg_mft_no, &vcn,
				 &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_init_record(
				ctx->t, ctx->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				(const u8 *)seg_rec,
				le32_to_cpu(seg_rec->bytes_in_use));
		unmap_extent_mft_record(seg_ni);
		if (err) {
			return -ENOENT;
		}
		err = stage_mft_bitmap_set(ctx, ctx->vol,
						 chg->seg_mft_no);
		if (err) {
			return -ENOENT;
		}
	} else if (chg->shape == R95_IA_SEG_LAST_SPLIT) {
		struct mft_record *seg_rec;
		struct ntfs_inode *seg_ni = NULL;

		/* Round 152: whole-record replacement of the last
		 * segment record — Deallocate (undo = snapshot
		 * bytes) then Initialize (live bytes) — carries the
		 * lowest_vcn advance and the pairs change. The base
		 * record replacement above carries the first
		 * segment's pairs growth and the $ATTRIBUTE_LIST
		 * lowest_vcn update. The record stays allocated:
		 * no $MFT:$BITMAP change. */
		seg_rec = map_extent_mft_record(dir_ni, chg->seg_mref,
						&seg_ni);
		if (IS_ERR(seg_rec)) {
			return -ENOENT;
		}
		err = mft_coords(ctx->vol, chg->seg_mft_no, &vcn,
				 &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_deallocate_record(
				ctx->t, ctx->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				(const u8 *)ctx->snap->snap_split_ia_seg_rec,
				ctx->snap->snap_split_ia_seg_rec_len);
		if (!err)
			err = ntfs_log_txn_init_record(
				ctx->t, ctx->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				(const u8 *)seg_rec,
				le32_to_cpu(seg_rec->bytes_in_use));
		unmap_extent_mft_record(seg_ni);
		if (err) {
			return -ENOENT;
		}
	} else {
		/* Deallocate the removed segment record (undo =
		 * snapshot bytes), then clear its $MFT:$BITMAP bit. */
		err = mft_coords(ctx->vol, chg->seg_mft_no, &vcn,
				 &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_deallocate_record(
				ctx->t, ctx->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				(const u8 *)ctx->snap->snap_split_ia_seg_rec,
				ctx->snap->snap_split_ia_seg_rec_len);
		if (err) {
			return -ENOENT;
		}
		err = r95_stage_mft_bitmap_clear(ctx, ctx->vol,
						 chg->seg_mft_no);
		if (err) {
			return -ENOENT;
		}
	}
	return 0;
}

/* Diff two $ATTRIBUTE_LIST values (round 96, G40c): the live
 * list must equal the snapshot list, or differ by exactly one
 * entry (added in the live list, or removed from it). Returns 0
 * with *diff = 0 (identical), 1 (one entry added in live), or -1
 * (one entry removed from live); fills *extra_* with the
 * differing entry's type, lowest_vcn and mft_reference (full
 * mref). Returns -ENOENT on any other difference or a malformed
 * list. A same-count change (an entry modified in place, e.g. a
 * file_ref moved by a root relocation) is rejected: it is a
 * combined case for a later round, not the G40b segment move. */
static int r96_list_diff_entry(const u8 *snap, u32 snap_len,
			       const u8 *live, u32 live_len,
			       u32 *extra_type, u64 *extra_lowest_vcn,
			       u64 *extra_mref, int *diff)
{
	u32 sp = 0, lp = 0;
	int nsnap = 0, nlive = 0;
	u16 slen, llen;

	*diff = 0;
	/* Validate both lists and count their entries. */
	while (sp + 26 <= snap_len) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(snap + sp);

		slen = le16_to_cpu(e->length);
		if (slen < 26 || (slen & 7) || sp + slen > snap_len)
			return -ENOENT;
		nsnap++;
		sp += slen;
	}
	if (sp != snap_len)
		return -ENOENT;
	while (lp + 26 <= live_len) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(live + lp);

		llen = le16_to_cpu(e->length);
		if (llen < 26 || (llen & 7) || lp + llen > live_len)
			return -ENOENT;
		nlive++;
		lp += llen;
	}
	if (lp != live_len)
		return -ENOENT;
	if (nsnap == nlive) {
		if (snap_len == live_len &&
		    !memcmp(snap, live, snap_len))
			return 0;
		return -ENOENT;
	}
	if (nlive == nsnap + 1)
		*diff = 1;
	else if (nlive == nsnap - 1)
		*diff = -1;
	else
		return -ENOENT;
	/* Walk in lockstep to the differing entry. */
	sp = 0;
	lp = 0;
	for (;;) {
		const struct attr_list_entry *se, *le;

		if (sp >= snap_len) {
			/* Snapshot exhausted: the rest of live is
			 * the extra entry (exactly one). */
			if (*diff != 1 || lp + 26 > live_len)
				return -ENOENT;
			le = (const struct attr_list_entry *)(live + lp);
			llen = le16_to_cpu(le->length);
			if (lp + llen != live_len)
				return -ENOENT;
			*extra_type = le32_to_cpu(le->type);
			*extra_lowest_vcn = le64_to_cpu(le->lowest_vcn);
			*extra_mref = le64_to_cpu(le->mft_reference);
			return 0;
		}
		if (lp >= live_len) {
			/* Live exhausted: the rest of snapshot is
			 * the removed entry (exactly one). */
			if (*diff != -1 || sp + 26 > snap_len)
				return -ENOENT;
			se = (const struct attr_list_entry *)(snap + sp);
			slen = le16_to_cpu(se->length);
			if (sp + slen != snap_len)
				return -ENOENT;
			*extra_type = le32_to_cpu(se->type);
			*extra_lowest_vcn = le64_to_cpu(se->lowest_vcn);
			*extra_mref = le64_to_cpu(se->mft_reference);
			return 0;
		}
		se = (const struct attr_list_entry *)(snap + sp);
		le = (const struct attr_list_entry *)(live + lp);
		slen = le16_to_cpu(se->length);
		llen = le16_to_cpu(le->length);
		if (slen == llen && !memcmp(snap + sp, live + lp, slen)) {
			sp += slen;
			lp += llen;
			continue;
		}
		/* The differing entry is the extra one; the tails
		 * after it must match exactly. */
		if (*diff == 1) {
			*extra_type = le32_to_cpu(le->type);
			*extra_lowest_vcn = le64_to_cpu(le->lowest_vcn);
			*extra_mref = le64_to_cpu(le->mft_reference);
			if (live_len - (lp + llen) != snap_len - sp ||
			    memcmp(live + lp + llen, snap + sp,
				   snap_len - sp) != 0)
				return -ENOENT;
			return 0;
		}
		*extra_type = le32_to_cpu(se->type);
		*extra_lowest_vcn = le64_to_cpu(se->lowest_vcn);
		*extra_mref = le64_to_cpu(se->mft_reference);
		if (snap_len - (sp + slen) != live_len - lp ||
		    memcmp(snap + sp + slen, live + lp,
			   live_len - lp) != 0)
			return -ENOENT;
		return 0;
	}
}

/*
 * IA $BITMAP non-resident validation + staging (round 96, G40c).
 * When record 5 fills mid-transaction, the resident-resize path
 * (ntfs_resident_attr_expand -> ntfs_attr_make_non_resident)
 * evicts the $I30 $BITMAP (and the $ATTRIBUTE_LIST) to
 * non-resident form, and stage_ia_bitmap_bits — which requires a
 * resident bitmap — fails, so the split aborts to unjournaled.
 * Measured (test_alloc, deterministic): 39 events binary-wide,
 * all dir 5 — 10 in test_attrlist_repack, 10 in
 * test_attrlist_repack_write_fail, 19 in
 * test_attrlist_reserve_incremental, 0 in reserve-organic. In
 * every event the live bitmap is one cluster (LCN 1129, dsz 56,
 * asz 4096) and the list is already non-resident at snapshot and
 * stage time with its value unchanged. In 36 events the bitmap was
 * already non-resident at snapshot time; in 3 it converted during
 * the transaction (resident 48 bytes -> non-resident 56 bytes).
 *
 * Two shapes, staged differently:
 *   PREEXISTING (snapshot non-resident): the data cluster predates
 *     the transaction, so its $Bitmap bit is NOT staged — only its
 *     bytes, with a REAL undo (old = snapshot bytes, new = live
 *     bytes). Staging a SetBits with a clear-undo would free a
 *     cluster the transaction did not allocate.
 *   CONVERSION (snapshot resident): the data cluster was allocated
 *     during the add, so the bytes are staged with a Noop undo
 *     (mirroring the new-block pattern, step 5/7) and the
 *     cluster's $Bitmap bit is staged (redo set, undo clear).
 *     The bitmap header change in record 5 is staged by a
 *     whole-record replacement (Deallocate undo = snapshot bytes,
 *     Initialize live bytes), following G40a/G40b — unless steps
 *     0/0b already replaced record 5. No $MFT re-staging: the
 *     conversion allocates data clusters, not MFT records.
 *
 * The list needs no staging in either shape: its value is unchanged
 * between snapshot and stage (the list entries do not record
 * residency), its header is unchanged (already non-resident), and
 * its data cluster predates the transaction. The validator requires
 * the list value byte-equal to the snapshot (or the split aborts):
 * a list that changed mid-transaction (a concurrent shape A/B, or
 * a list created during the add) is a combined case for a later
 * round, not staged here.
 *
 * The validator pins the change exactly: the snapshot and live
 * bitmap values differ ONLY in the new blocks' bits (every flipped
 * bit is a new-block bit, every new-block bit is set live), the
 * runs are identical (pre-existing) or newly allocated
 * (conversion), and the bitmap lives in the base record. Any other
 * shape aborts (-ENOENT), the safe fallback — and counts the
 * shape-C hook, so the per-test deltas stay exact.
 */

#define R96_BMP_NONE 0
#define R96_BMP_PREEXISTING 1
#define R96_BMP_CONVERSION 2

struct r96_bmp_change {
	int shape;		/* NONE, PREEXISTING or CONVERSION */
	u64 dsz;		/* live bitmap value length */
	u64 snap_len;		/* snapshot bitmap value length */
	u8 *live_bytes;		/* kmalloc'd live value (owned) */
	u64 *page_lcns;		/* kmalloc'd data-cluster LCNs (owned) */
	u16 ncl;		/* data clusters */
	u64 bmp_mft_no;		/* record holding the bitmap */
	/* The list value, when it changed by exactly the G40b
	 * segment move (one $IA $I30 entry added or removed):
	 * list_changed is +1 (added) or -1 (removed), 0 when the
	 * list is unchanged. list_page_lcns are the list value's
	 * data clusters (owned), which the validator proved
	 * unchanged between snapshot and stage. */
	int list_changed;
	u64 *list_page_lcns;
	u16 list_ncl;
};

static int r96_validate_ia_bitmap(struct ntfs_index_stage_ctx *ctx,
				  struct ntfs_inode *dir_ni,
				  const struct mft_record *dir_mrec,
				  const u64 *new_vcns, int n_new,
				  bool ia_segment_moved,
				  const struct r95_ia_seg_change *seg_chg,
				  struct r96_bmp_change *chg)
{
	const struct attr_record *a_bmp = NULL;
	u16 bmp_off = 0;
	u64 bmp_mft_no = 0;
	struct ntfs_attr_search_ctx *bmp_ctx = NULL;
	struct pairs_run snap_runs[8];
	struct pairs_run live_runs[8];
	int n_snap_runs = 0, n_live_runs = 0;
	int i, j;

	chg->shape = R96_BMP_NONE;
	chg->dsz = 0;
	chg->snap_len = 0;
	chg->live_bytes = NULL;
	chg->page_lcns = NULL;
	chg->ncl = 0;
	chg->bmp_mft_no = 0;
	chg->list_changed = 0;
	chg->list_page_lcns = NULL;
	chg->list_ncl = 0;
	/* The live bitmap resident is the normal path (not shape C):
	 * step 8 stages it as before. */
	if (!resolve_index_bitmap(dir_ni, dir_mrec, &a_bmp,
				  &bmp_off, &bmp_mft_no, &bmp_ctx)) {
		if (bmp_ctx)
			ntfs_attr_put_search_ctx(bmp_ctx);
		return 0;
	}
	/* The live bitmap non-resident is shape C. From here, any
	 * validation failure is a shape-C abort: count the hook. */
	if (resolve_index_bitmap_nonresident(dir_ni, dir_mrec, &a_bmp,
					     &bmp_off, &bmp_mft_no,
					     &bmp_ctx)) {
		/* No bitmap at all: not shape C. Leave the count to
		 * the step-8 path, which fails the same way as before
		 * (the caller aborts here either way). */
		return -ENOENT;
	}
	/* (1) The snapshot captured the bitmap, in the base record,
	 * and the live bitmap is in the base record too. */
	if (!ctx->snap->snap_split_bmp || !ctx->snap->snap_split_bmp_len) {
		goto fail;
	}
	if (ctx->snap->snap_split_bmp_mft_no != dir_ni->mft_no ||
	    bmp_mft_no != dir_ni->mft_no) {
		goto fail;
	}
	/* (2) The list value: unchanged, or changed by exactly the
	 * G40b segment move (one $INDEX_ALLOCATION $I30 entry added
	 * or removed — the segment record staged by step 0b). The
	 * differing entry must be that segment (its file_ref is the
	 * segment record, its lowest_vcn that segment's), and the
	 * list's data clusters must be unchanged (the value still
	 * fits the snapshot's clusters — a list that grew a cluster
	 * is a further combined case). Any other list change aborts:
	 * a same-count change (an entry modified in place, e.g. a
	 * file_ref moved by a root relocation) and a list created
	 * mid-transaction are combined cases for a later round. The
	 * changed value is staged with a real undo at step 0c: the
	 * list predates the transaction, so its cluster is not the
	 * transaction's to free. */
	if (!ctx->snap->snap_split_dir_list || !ctx->snap->snap_split_dir_list_len ||
	    !NInoAttrList(dir_ni) || !dir_ni->attr_list ||
	    dir_ni->attr_list_size < 26 ||
	    dir_ni->attr_list_size > 0xffff ||
	    ctx->snap->snap_split_dir_list_len > 0xffff) {
		goto fail;
	}
	{
		u32 extra_type = 0;
		u64 extra_lowest_vcn = 0, extra_mref = 0;
		int ldiff = 0;

		if (r96_list_diff_entry(ctx->snap->snap_split_dir_list,
					ctx->snap->snap_split_dir_list_len,
					dir_ni->attr_list,
					dir_ni->attr_list_size,
					&extra_type, &extra_lowest_vcn,
					&extra_mref, &ldiff)) {
			goto fail;
		}
		if (ldiff != 0) {
			/* Exactly one $IA $I30 entry, and it is the
			 * segment that moved (G40b). */
			if (!ia_segment_moved || !seg_chg ||
			    extra_type !=
			    le32_to_cpu(AT_INDEX_ALLOCATION) ||
			    MREF(extra_mref) != seg_chg->seg_mft_no) {
				goto fail;
			}
			/* The entry's lowest_vcn is that segment's. */
			{
				u64 mrefs[8], vcns[8];
				int nsegs, k, found = 0;

				if (ldiff == 1)
					nsegs = r95_live_ia_segs(dir_ni,
								 mrefs, vcns, 8);
				else
					nsegs = r95_snap_ia_segs(
						ctx, dir_ni->mft_no,
						mrefs, vcns, 8);
				if (nsegs < 0) {
					goto fail;
				}
				for (k = 0; k < nsegs; k++) {
					if (MREF(mrefs[k]) ==
					    seg_chg->seg_mft_no &&
					    vcns[k] == extra_lowest_vcn) {
						found = 1;
						break;
					}
				}
				if (!found) {
					goto fail;
				}
			}
			/* The list is non-resident at both snapshot and
			 * stage, and its data clusters are unchanged. */
			{
				const struct attr_record *a_list = NULL;
				const struct attr_record *a_snap_list = NULL;
				u16 list_off = 0, snap_list_off = 0;
				struct pairs_run snap_list_runs[8];
				struct pairs_run live_list_runs[8];
				int n_snap_list_runs = 0, n_live_list_runs = 0;
				int k;

				if (!ctx->snap->snap_split_base_rec) {
					goto fail;
				}
				a_list = find_attr(dir_mrec, AT_ATTRIBUTE_LIST,
						   NULL, 0, &list_off);
				a_snap_list = find_attr(
					(const struct mft_record *)
					ctx->snap->snap_split_base_rec,
					AT_ATTRIBUTE_LIST, NULL, 0,
					&snap_list_off);
				if (!a_list || !a_snap_list ||
				    !a_list->non_resident ||
				    !a_snap_list->non_resident ||
				    le64_to_cpu(a_list->data.non_resident.lowest_vcn) != 0 ||
				    le64_to_cpu(a_snap_list->data.non_resident.lowest_vcn) != 0 ||
				    le64_to_cpu(a_list->data.non_resident.data_size) !=
				    dir_ni->attr_list_size ||
				    le64_to_cpu(a_snap_list->data.non_resident.data_size) !=
				    ctx->snap->snap_split_dir_list_len) {
					goto fail;
				}
				{
					u16 poff = le16_to_cpu(a_snap_list->data.non_resident.mapping_pairs_offset);
					u32 alen = le32_to_cpu(a_snap_list->length);

					if (poff >= alen) {
						goto fail;
					}
					n_snap_list_runs = pairs_decode_runs(
						(const u8 *)a_snap_list + poff,
						(u16)(alen - poff),
						le64_to_cpu(a_snap_list->data.non_resident.lowest_vcn),
						snap_list_runs, 8, NULL);
				}
				{
					u16 poff = le16_to_cpu(a_list->data.non_resident.mapping_pairs_offset);
					u32 alen = le32_to_cpu(a_list->length);

					if (poff >= alen) {
						goto fail;
					}
					n_live_list_runs = pairs_decode_runs(
						(const u8 *)a_list + poff,
						(u16)(alen - poff),
						le64_to_cpu(a_list->data.non_resident.lowest_vcn),
						live_list_runs, 8, NULL);
				}
				if (n_snap_list_runs < 0 || n_live_list_runs < 0 ||
				    n_snap_list_runs != n_live_list_runs) {
					goto fail;
				}
				for (k = 0; k < n_snap_list_runs; k++) {
					if (snap_list_runs[k].vcn !=
					    live_list_runs[k].vcn ||
					    snap_list_runs[k].len !=
					    live_list_runs[k].len ||
					    snap_list_runs[k].lcn !=
					    live_list_runs[k].lcn) {
						goto fail;
					}
				}
				/* The list value's clusters, from the live
				 * pairs (authoritative — the record's own
				 * bytes). */
				chg->list_ncl = (u16)((dir_ni->attr_list_size +
						       (u64)ctx->vol->cluster_size - 1) >>
					      ctx->vol->cluster_size_bits);
				if (!chg->list_ncl || chg->list_ncl > 64) {
					goto fail;
				}
				{
					struct runlist_element *rl = NULL;
					size_t count = 0;

					rl = ntfs_mapping_pairs_decompress(
						ctx->vol, a_list, NULL, &count);
					if (IS_ERR(rl)) {
						goto fail;
					}
					chg->list_page_lcns = kmalloc_array(
						chg->list_ncl,
						sizeof(*chg->list_page_lcns),
						GFP_NOFS);
					if (!chg->list_page_lcns) {
						kfree(rl);
						goto fail;
					}
					for (k = 0; k < chg->list_ncl; k++) {
						s64 lcn = ntfs_rl_vcn_to_lcn(
							rl, (s64)k);

						if (lcn < 0) {
							kfree(rl);
							goto fail;
						}
						chg->list_page_lcns[k] = (u64)lcn;
					}
					kfree(rl);
				}
			}
			chg->list_changed = ldiff;
		}
	}
	/* (3) The live bitmap's shape: one value starting at vcn 0,
	 * small enough to stage, clusters exactly covering it. */
	chg->dsz = le64_to_cpu(a_bmp->data.non_resident.data_size);
	chg->snap_len = ctx->snap->snap_split_bmp_len;
	chg->bmp_mft_no = bmp_mft_no;
	if (!chg->dsz || chg->dsz > 0xffff || chg->snap_len > 0xffff ||
	    le64_to_cpu(a_bmp->data.non_resident.lowest_vcn) != 0 ||
	    le64_to_cpu(a_bmp->data.non_resident.allocated_size) <
	    chg->dsz) {
		goto fail;
	}
	chg->ncl = (u16)((chg->dsz + (u64)ctx->vol->cluster_size - 1) >>
			 ctx->vol->cluster_size_bits);
	if (!chg->ncl || chg->ncl > 64) {
		goto fail;
	}
	/* (4) The shape: pre-existing (snapshot non-resident, same
	 * runs) or conversion (snapshot resident). A conversion
	 * needs the snapshot base record (the replacement undo)
	 * unless steps 0/0b already replaced record 5 — those
	 * required it themselves, so requiring it here is safe. */
	if (ctx->snap->snap_split_bmp_nonresident) {
		struct runlist_element *rl = NULL;
		size_t count = 0;

		chg->shape = R96_BMP_PREEXISTING;
		if (chg->dsz != chg->snap_len) {
			goto fail;
		}
		/* The runs are identical, decoded (not byte-compared:
		 * the pairs can be re-encoded). */
		n_snap_runs = pairs_decode_runs(
			ctx->snap->snap_split_bmp_pairs,
			ctx->snap->snap_split_bmp_pairs_len,
			ctx->snap->snap_split_bmp_lowest_vcn,
			snap_runs, 8, NULL);
		{
			u16 poff = le16_to_cpu(a_bmp->data.non_resident.mapping_pairs_offset);
			u32 alen = le32_to_cpu(a_bmp->length);

			if (poff >= alen) {
				goto fail;
			}
			n_live_runs = pairs_decode_runs(
				(const u8 *)a_bmp + poff,
				(u16)(alen - poff),
				le64_to_cpu(a_bmp->data.non_resident.lowest_vcn),
				live_runs, 8, NULL);
		}
		if (n_snap_runs < 0 || n_live_runs < 0 ||
		    n_snap_runs != n_live_runs) {
			goto fail;
		}
		for (i = 0; i < n_snap_runs; i++) {
			if (snap_runs[i].vcn != live_runs[i].vcn ||
			    snap_runs[i].len != live_runs[i].len ||
			    snap_runs[i].lcn != live_runs[i].lcn) {
				goto fail;
			}
		}
		/* The live clusters, from the live pairs
		 * (authoritative — the record's own bytes). */
		rl = ntfs_mapping_pairs_decompress(ctx->vol, a_bmp,
						   NULL, &count);
		if (IS_ERR(rl)) {
			goto fail;
		}
		chg->page_lcns = kmalloc_array(chg->ncl,
					       sizeof(*chg->page_lcns),
					       GFP_NOFS);
		if (!chg->page_lcns) {
			kfree(rl);
			goto fail;
		}
		for (i = 0; i < chg->ncl; i++) {
			s64 lcn = ntfs_rl_vcn_to_lcn(rl, (s64)i);

			if (lcn < 0) {
				kfree(rl);
				goto fail;
			}
			chg->page_lcns[i] = (u64)lcn;
		}
		kfree(rl);
	} else {
		chg->shape = R96_BMP_CONVERSION;
		if (chg->dsz < chg->snap_len) {
			goto fail;
		}
		if (!ctx->snap->snap_split_base_rec) {
			goto fail;
		}
		/* The new data clusters, from the live pairs. */
		{
			struct runlist_element *rl = NULL;
			size_t count = 0;

			rl = ntfs_mapping_pairs_decompress(ctx->vol, a_bmp,
							   NULL, &count);
			if (IS_ERR(rl)) {
				goto fail;
			}
			chg->page_lcns = kmalloc_array(
				chg->ncl, sizeof(*chg->page_lcns),
				GFP_NOFS);
			if (!chg->page_lcns) {
				kfree(rl);
				goto fail;
			}
			for (i = 0; i < chg->ncl; i++) {
				s64 lcn = ntfs_rl_vcn_to_lcn(rl, (s64)i);

				if (lcn < 0) {
					kfree(rl);
					goto fail;
				}
				chg->page_lcns[i] = (u64)lcn;
			}
			kfree(rl);
		}
	}
	/* (5) The live value: read it, and require it to differ from
	 * the snapshot ONLY in the new blocks' bits (every flipped
	 * bit is a new-block bit, every new-block bit is set live).
	 * The snapshot is zero-extended when the value grew (the
	 * conversion case: 48 -> 56 bytes). */
	chg->live_bytes = kmalloc(chg->dsz, GFP_NOFS);
	if (!chg->live_bytes) {
		goto fail;
	}
	{
		struct inode *bmp_vi;
		s64 bmp_nread = -1;

		bmp_vi = ntfs_attr_iget(VFS_I(dir_ni), AT_BITMAP, I30, 4);
		if (!IS_ERR(bmp_vi)) {
			/* G64 (round 123): the transaction staging
			 * caller holds the directory's base lock,
			 * so the pread takes no lock (plain pread
			 * would deadlock on the self-hold after
			 * the G64 retarget). */
			bmp_nread = ntfs_inode_attr_pread_locked(
				bmp_vi, 0, (s64)chg->dsz, chg->live_bytes);
			iput(bmp_vi);
		}
		if (bmp_nread != (s64)chg->dsz) {
			goto fail;
		}
	}
	for (i = 0; i < n_new; i++) {
		if (new_vcns[i] / 8 >= chg->dsz ||
		    !(chg->live_bytes[new_vcns[i] / 8] &
		      (u8)(1 << (new_vcns[i] % 8)))) {
			goto fail;
		}
	}
	for (i = 0; i < (int)chg->dsz; i++) {
		u8 snap_b = i < (int)chg->snap_len ?
			ctx->snap->snap_split_bmp[i] : 0;
		u8 diff = (u8)(chg->live_bytes[i] ^ snap_b);
		u8 want = 0;

		for (j = 0; j < n_new; j++) {
			if (new_vcns[j] / 8 == (u64)i)
				want |= (u8)(1 << (new_vcns[j] % 8));
		}
		if (diff != want) {
			goto fail;
		}
	}
	if (bmp_ctx)
		ntfs_attr_put_search_ctx(bmp_ctx);
	return 0;
fail:
	ntfs_test_split_aborts_ia_bitmap++;
	kfree(chg->live_bytes);
	chg->live_bytes = NULL;
	kfree(chg->page_lcns);
	chg->page_lcns = NULL;
	kfree(chg->list_page_lcns);
	chg->list_page_lcns = NULL;
	if (bmp_ctx)
		ntfs_attr_put_search_ctx(bmp_ctx);
	return -ENOENT;
}

/* Stage the validated non-resident $IA $BITMAP (round 96, G40c):
 * in the conversion case, replace record 5 wholesale first
 * (Deallocate undo = snapshot bytes, Initialize live bytes — the
 * bitmap header change; skipped when steps 0/0b already replaced
 * it), then stage the bitmap's data-cluster bytes: a real undo
 * (old = snapshot bytes) when the cluster predates the transaction,
 * a Noop undo + $Bitmap SetBits when the cluster was allocated
 * during the add. Called from stage_index_split's emission section
 * (step 0c, after step 0b), so the pairs/sizes records below apply
 * against the live layout. Step 8 is skipped when this staged the
 * bits. Returns 0 or -ENOENT (caller aborts the split). */
static int r96_stage_ia_bitmap(struct ntfs_index_stage_ctx *ctx,
			       struct ntfs_inode *dir_ni,
			       const struct mft_record *dir_mrec,
			       const struct r96_bmp_change *chg,
			       bool root_relocated, bool ia_segment_moved)
{
	u32 attr_id = 0;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (chg->shape == R96_BMP_CONVERSION &&
	    !root_relocated && !ia_segment_moved) {
		/* Replace the base record wholesale: Deallocate
		 * (undo = snapshot bytes) then Initialize (live
		 * bytes). No $MFT re-staging: the conversion
		 * allocates data clusters, not MFT records. */
		err = mft_coords(ctx->vol, dir_ni->mft_no, &vcn,
				 &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_deallocate_record(
				ctx->t, ctx->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				(const u8 *)ctx->snap->snap_split_base_rec,
				ctx->snap->snap_split_base_rec_len);
		if (!err)
			err = ntfs_log_txn_init_record(
				ctx->t, ctx->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				(const u8 *)dir_mrec,
				le32_to_cpu(dir_mrec->bytes_in_use));
		if (err)
			return -ENOENT;
	}
	/* Open the bitmap in the writer, so the staged value record
	 * has a target the replay can resolve. */
	err = ntfs_log_writer_open_attr(
		ctx->vol->log_writer, AT_BITMAP, dir_ni->mft_no,
		le16_to_cpu(dir_mrec->sequence_number),
		I30, 4, &attr_id);
	if (err)
		return -ENOENT;
	if (chg->shape == R96_BMP_PREEXISTING) {
		err = ntfs_log_txn_update_nonresident_undo(
			ctx->t, attr_id, 0, 0, chg->page_lcns, chg->ncl,
			0, 0, chg->live_bytes, (u16)chg->dsz,
			ctx->snap->snap_split_bmp, (u16)chg->snap_len);
	} else {
		err = ntfs_log_txn_update_nonresident(
			ctx->t, attr_id, 0, 0, chg->page_lcns, chg->ncl,
			0, 0, chg->live_bytes, (u16)chg->dsz);
		if (!err) {
			/* SetBits for the new cluster(s), per
			 * contiguous run (as in step 5/7). */
			u16 k = 0;

			while (k < chg->ncl && !err) {
				u16 j = k;

				while (j + 1 < chg->ncl &&
				       chg->page_lcns[j + 1] ==
				       chg->page_lcns[j] + 1)
					j++;
				err = stage_bitmap_range_txn(
					ctx->vol, ctx->t, chg->page_lcns[k],
					j - k + 1, true);
				k = j + 1;
			}
		}
	}
	if (err)
		return -ENOENT;
	/* The list value changed by exactly the G40b segment move
	 * (one $IA $I30 entry, validated above): stage it with a
	 * real undo (old = snapshot bytes, new = live bytes). The
	 * list predates the transaction, so its cluster's $Bitmap
	 * bit is NOT staged. The header (data_size) is carried by
	 * the record-5 replacement staged by step 0b, so on
	 * rollback the undo's shorter old value is bounded by
	 * the restored header. */
	if (chg->list_changed) {
		u32 list_attr_id = 0;

		err = ntfs_log_writer_open_attr(
			ctx->vol->log_writer, AT_ATTRIBUTE_LIST,
			dir_ni->mft_no,
			le16_to_cpu(dir_mrec->sequence_number),
			NULL, 0, &list_attr_id);
		if (err)
			return -ENOENT;
		err = ntfs_log_txn_update_nonresident_undo(
			ctx->t, list_attr_id, 0, 0,
			chg->list_page_lcns, chg->list_ncl,
			0, 0,
			dir_ni->attr_list,
			(u16)dir_ni->attr_list_size,
			ctx->snap->snap_split_dir_list,
			(u16)ctx->snap->snap_split_dir_list_len);
		if (err)
			return -ENOENT;
	}
	return 0;
}

/*
 * r145_find_key_subvcn - find one keyed entry's sub-node vcn in an
 * index-entry sequence (round 145): scan @entries..@end for an
 * entry whose key equals @key (index_entry_key_equal) and return
 * its trailing sub-node vcn in @vcn_out. The entry must be a NODE
 * entry (length >= 24) to carry a vcn. Used by the flip-on-median
 * check: the median that moved up a level lives in the next
 * level's block, and its sub-vcn there must point at the old half
 * of the level it left. Returns 0 or -ENOENT.
 */
static int r145_find_key_subvcn(const u8 *entries, const u8 *end,
				const struct index_entry *key,
				u64 *vcn_out)
{
	const u8 *p = entries;

	while (p + 16 <= end) {
		const struct index_entry *e =
			(const struct index_entry *)p;
		u16 elen = le16_to_cpu(e->length);

		if (elen < 16 || p + elen > end)
			return -ENOENT;
		if (index_entry_key_equal(e, key)) {
			if (!(e->flags & INDEX_ENTRY_NODE) || elen < 24)
				return -ENOENT;
			*vcn_out = le64_to_cpu(
				*(__le64 *)(p + elen - 8));
			return 0;
		}
		if (e->flags & INDEX_ENTRY_END)
			break;
		p += elen;
	}
	return -ENOENT;
}

/*
 * r145_diff_split_level - validate one split level of a cascade
 * (round 145): the live old half and new half of the level against
 * the snapshot slices around the level's median @med, with the
 * lower level's median @lower_med inserted (want_len @want_len:
 * the leaf median gains 8 bytes for its sub-node vcn when it
 * moves up; a NODE median keeps its length) and one pointer flip
 * (lower_old_vcn -> lower_new_vcn) across the two halves. This is
 * the round-92 parent-precise diff, parameterised by level: the
 * old-half slice is [entries, median), the new-half slice
 * (median, end], and the inserted entry is the lower median.
 * On success returns 0. When the insert is present but no flip
 * is found in either half and the END-entry escape does not
 * apply, the flip sits on the level's median itself (it sorts
 * immediately before the median, so the median — excluded from
 * both slices — is the entry after the insert); that is NOT an
 * error here: *flip_missing_out is set and the caller verifies
 * the median in its new home instead. Any other mismatch
 * returns -ENOENT.
 */
static int r145_diff_split_level(const u8 *live_old, u32 live_old_used,
				 const u8 *live_new, u32 live_new_used,
				 const u8 *snap, u32 snap_used,
				 const struct index_entry *med, u16 med_len,
				 const struct index_entry *lower_med,
				 u16 want_len,
				 u64 lower_old_vcn, u64 lower_new_vcn,
				 bool *flip_missing_out)
{
	const struct index_block *spb = (const struct index_block *)snap;
	const struct index_block *npb =
		(const struct index_block *)live_new;
	const u8 *snap_entries, *snap_med, *snap_end;
	const u8 *live_old_entries, *live_old_end;
	const u8 *live_new_entries, *live_new_end;
	u16 ins_old = 0, ins_new = 0;
	long ins_off_old = -1, ins_off_new = -1;
	bool flip_old = false, flip_new = false;
	int err;

	*flip_missing_out = false;
	snap_entries = (const u8 *)spb +
		offsetof(struct index_block, index) +
		le32_to_cpu(spb->index.entries_offset);
	snap_med = (const u8 *)med;
	snap_end = (const u8 *)spb + snap_used;
	live_old_entries = (const u8 *)live_old +
		offsetof(struct index_block, index) +
		le32_to_cpu(((const struct index_block *)live_old)->index.entries_offset);
	live_old_end = (const u8 *)live_old + live_old_used;
	live_new_entries = (const u8 *)npb +
		offsetof(struct index_block, index) +
		le32_to_cpu(npb->index.entries_offset);
	live_new_end = (const u8 *)live_new + live_new_used;
	/* The level split removes the median from both halves
	 * (ntfs_ib_copy_tail copies only the entries AFTER the
	 * median to the new half, and the median itself goes up
	 * to the next level), so the new-half snapshot slice
	 * starts past the median. The old-half slice ends at
	 * the median. The END entries stay in the slices — the
	 * diff tolerates a trailing END entry on either side
	 * (see index_entries_diff), since the old half's END
	 * moved to the median's place and the slices' END
	 * entries no longer line up by position. */
	err = index_entries_diff(live_old_entries, live_old_end,
				 snap_entries, snap_med,
				 lower_old_vcn, lower_new_vcn,
				 &ins_old, &ins_off_old, &flip_old);
	if (err)
		return err;
	err = index_entries_diff(live_new_entries, live_new_end,
				 snap_med + med_len,
				 snap_end,
				 lower_old_vcn, lower_new_vcn,
				 &ins_new, &ins_off_new, &flip_new);
	if (err)
		return err;
	{
		int ins_total = (ins_old ? 1 : 0) + (ins_new ? 1 : 0);
		int flip_total = (flip_old ? 1 : 0) + (flip_new ? 1 : 0);

		if (ins_total != 1)
			return -ENOENT;
		if (flip_total > 1)
			return -ENOENT;
		if (flip_total == 0) {
			/* A missing flip is valid when it sits on
			 * the new half's END entry: the old block
			 * was the level's rightmost child, so the
			 * entry that flipped is the END entry
			 * (key_length 0), which the diff strips and
			 * so never sees. The new half inherits that
			 * END entry (copied with the tail), so its
			 * vcn is the new block while the snapshot's
			 * END entry still points at the old block.
			 * That is exactly a flip. Anything else (a
			 * missing flip with the END entries not
			 * showing it) is the flip-on-median shape:
			 * the caller verifies the median in its new
			 * home. The END entry must be a NODE entry
			 * (length >= 24) to carry a vcn; a plain
			 * 16-byte END has none. */
			u64 new_end_vcn = (u64)-1, snap_end_vcn = (u64)-1;
			const u8 *q;

			for (q = live_new_entries; q + 16 <= live_new_end;) {
				const struct index_entry *e =
					(const struct index_entry *)q;
				u16 el = le16_to_cpu(e->length);

				if (el < 16 || q + el > live_new_end)
					break;
				if ((e->flags & INDEX_ENTRY_END) &&
				    (e->flags & INDEX_ENTRY_NODE) && el >= 24) {
					new_end_vcn = le64_to_cpu(
						*(__le64 *)(q + el - 8));
					break;
				}
				q += el;
			}
			for (q = snap_entries; q + 16 <= snap_end;) {
				const struct index_entry *e =
					(const struct index_entry *)q;
				u16 el = le16_to_cpu(e->length);

				if (el < 16 || q + el > snap_end)
					break;
				if ((e->flags & INDEX_ENTRY_END) &&
				    (e->flags & INDEX_ENTRY_NODE) && el >= 24) {
					snap_end_vcn = le64_to_cpu(
						*(__le64 *)(q + el - 8));
					break;
				}
				q += el;
			}
			if (new_end_vcn == lower_new_vcn &&
			    snap_end_vcn == lower_old_vcn) {
				/* The END entry flipped: pass, and fall
				 * through to the insert check below. */
			} else {
				*flip_missing_out = true;
			}
		}
	}
	/* The inserted entry is the lower median (as a NODE entry,
	 * 8 bytes longer than the leaf's data entry, same key). */
	{
		const struct index_entry *ins;

		if (ins_old) {
			if (ins_old != want_len)
				return -ENOENT;
			ins = (const struct index_entry *)
				(live_old_entries + ins_off_old);
		} else {
			if (ins_new != want_len)
				return -ENOENT;
			ins = (const struct index_entry *)
				(live_new_entries + ins_off_new);
		}
		if (!index_entry_key_equal(ins, lower_med))
			return -ENOENT;
	}
	return 0;
}

/*
 * Stage an index-block split (round 88, G33; guard redesign round
 * 92, G49; cascade generalisation round 145): the create just split
 * an $INDEX_ALLOCATION leaf block (the snapshot's target block) and
 * added the entry to the new block — or, in the cascade/reparent
 * shapes, split one or more ancestor blocks too and/or evacuated
 * the $INDEX_ROOT. The split is staged as levels: level 0 is the
 * target leaf, level k >= 1 the k-th ancestor up the snapshot
 * chain, and the cascade is the prefix of levels that split, with
 * the next level up taking the top median (or the root taking it,
 * or reparenting). Stage, in order (see
 * docs/G33-INDEX-SPLIT-DESIGN.md): UpdateResidentValue on the whole
 * $INDEX_ROOT value when it changed (old = pre-split snapshot, new
 * = current — a median the split inserted, or the reparent stub),
 * UpdateMappingPairs on the $INDEX_ALLOCATION (old = snapshot
 * pairs, new = current — one new block per split level, plus an
 * evac block when the root reparented), SetNewAttribute Sizes on
 * the $INDEX_ALLOCATION (one block larger per extending new block),
 * UpdateNonresidentValue carrying the old block's used portion
 * with a REAL undo (the snapshot block bytes — the old block
 * persists, so a rollback must restore the moved entries),
 * UpdateNonresidentValue carrying each new block's used portion
 * with a Noop undo (including the new entry, so the
 * AddIndexEntryAllocation is subsumed and NOT staged — the paired
 * SetBits undo frees the cluster on rollback, as in the spill),
 * SetBits for each new block's clusters in $Bitmap, an
 * UpdateResidentValue on the $IA $BITMAP bit for each new block,
 * and, for each split ancestor level (bottom-up), an
 * UpdateNonresidentValue for the old half with a real undo and
 * one for the new half with a Noop undo, followed by an
 * UpdateNonresidentValue with a real undo for the grown top
 * level when it is an intermediate block. @icx is the live lookup
 * context: its block is the deprotected in-memory new block, its
 * ia_ni the $INDEX_ALLOCATION inode. The IA $BITMAP SetBits for
 * the new clusters is already staged by the cluster-allocation
 * staging and is not duplicated here. Returns -ENOENT when the
 * split cannot be described; the caller then aborts and proceeds
 * unjournaled.
 * A plain Add is NOT staged as a fallback for an undescribable
 * split (round 92, G49 §9): the Add targets a block that is
 * nearly-full in the snapshot image (entry in the old block) or
 * does not exist there (entry in a new block), so the replay
 * refuses it with INCOHERENT and aborts the whole replay — strictly
 * worse than aborting the transaction, which loses the entry but
 * leaves a replayable volume.
 */

/*
 * r177_repack_new_blocks - resolve the reused blocks of a split
 * that reused freed vcns (round 177, G48, pure re-pack shape;
 * round 309, the mixed cascade and segment-move shapes).
 *
 * A freed leaf's clusters stay mapped in the $INDEX_ALLOCATION
 * pairs — ntfs_index_rm_leaf clears only the $IA $BITMAP bit — so
 * the next split reuses the freed vcn without changing the pairs
 * at all, and pairs_grew_by_runs reports no new blocks. The
 * reused blocks are exactly the $IA $BITMAP bits that flipped
 * 0 -> 1 between the snapshot and the live bitmap; the pairs are
 * verified unchanged first (decoded runs identical), so a
 * malformed-pairs failure is not mistaken for a re-pack. Each
 * reused block's first-cluster LCN comes from the live runs
 * (attr_coords), and it is marked extending=false, reused=true.
 * Round 293 (round-177 follow-ups (b)/(c)): the live bitmap is
 * read resident or non-resident (the snapshot already carries
 * its bytes either way, and step 8 / step 0c stage the bits in
 * both forms — stage_ia_bitmap_bits for resident growth, the
 * round-96 validator/stager for non-resident pre-existing and
 * conversion shapes), and a bitmap that GREW is accepted with
 * the snapshot zero-extended (a short foreign bitmap, or the
 * conversion rounding). Pre-fix both shapes aborted here; the
 * non-resident fallback then tore: the create force-write does
 * not flush the $IA $BITMAP data cluster, so a crash snapshot
 * replayed with the reused block's bit still clear on disk
 * (ntfsck exit 4, round-293 probe). A pre-existing non-resident
 * bitmap that grew still aborts (its data_size header change
 * is not staged by step 0c), as does a shrunk bitmap.
 * Round 309: @n_new_out carries the pairs-found blocks in (a
 * mixed cascade — one level reuses, another extends — or a
 * segment move whose validator compared the whole mapping, in
 * which case @check_pairs_unchanged is false); the reused
 * candidates are the flipped bits that are not pairs-found, and
 * they are appended marked reused. With pairs-found blocks the
 * merge is best-effort (an anomaly returns 0 unchanged and the
 * caller's entry/block-count checks abort as before); with none
 * it is strict. Returns 0 with @n_new_out filled, or -ENOENT
 * (abort to unjournaled, as before) when the shape is not a
 * describable re-pack:
 * no snapshot bitmap, pairs changed or undecodable, a bitmap
 * that shrank (or grew in the pre-existing non-resident form),
 * any bit flipped 1 -> 0 (a block was freed in this
 * transaction), no flipped bit at all, too many flipped bits,
 * a flipped bit equal to the old block, an unmapped flipped
 * vcn, or a flipped vcn NOT mapped in the snapshot pairs.
 * That last check is the shape-A discriminator: a hole-fill
 * (the freed leaf's clusters were deallocated, so reuse
 * re-adds a run to a non-last segment's pairs) also shows no
 * growth in the last segment's pairs and the same bitmap
 * diff — but its pairs change lives in a non-last segment,
 * which steps 2/3 do not stage, so staging it would replay
 * the bitmap bit without the pairs run and leave the volume
 * inconsistent. A hole-fill is therefore rejected here (it
 * stays unjournaled, as before) and only a block already
 * mapped at snapshot time is staged. The caller still runs
 * every downstream check (entry in a new block, LCN
 * agreement, old-block shrink, level medians, the block-count
 * match), so a misidentified block aborts there. The $Bitmap
 * SetBits for a reused block's clusters are NOT staged by the
 * caller (step 5/7): those bits are already set, and the
 * SetBits undo (ClearBits) would free pre-existing allocations
 * on rollback. Residual assumption: a split changes the $IA
 * pairs only by allocation (add/remove runs), which the $IA
 * $BITMAP tracks — a cluster remap with no bitmap change is
 * not a shape this path can produce.
 */
static int r177_repack_new_blocks(struct ntfs_index_stage_ctx *ctx,
				  struct ntfs_inode *dir_ni,
				  const struct mft_record *dir_mrec,
				  struct ntfs_index_context *icx,
				  u64 old_vcn, u16 ncl,
				  const u8 *live_pairs, u16 live_pairs_len,
				  bool check_pairs_unchanged,
				  u64 *new_vcns, u64 *new_lcns,
				  bool *new_extends, bool *new_reused,
				  int *n_new_out)
{
	struct pairs_run *s_runs, *l_runs;
	const struct attr_record *a_bmp = NULL;
	u16 bmp_off = 0;
	u64 bmp_mft_no = 0;
	struct ntfs_attr_search_ctx *bmp_ctx = NULL;
	const u8 *bmp_val;
	u8 *bmp_live = NULL;
	u32 bmp_len;
	int ns, nl, i, n_existing = *n_new_out, n_cand = 0;
	u64 cand_vcns[R145_MAX_NEW];
	int err = -ENOENT;

	/* Round 309: with pairs-found blocks already in the arrays
	 * (a mixed cascade: one level reuses a freed vcn, another
	 * extends), merging the reused blocks is best-effort — any
	 * anomaly leaves the arrays unchanged and the caller's
	 * entry/block-count checks abort exactly as before this
	 * round, so a plain split never regresses. With no
	 * pairs-found blocks (pure re-pack) the shape must prove
	 * itself strictly, as before. */
	if (!ctx->snap->snap_split_bmp || !ctx->snap->snap_split_bmp_len)
		return n_existing ? 0 : -ENOENT;
	s_runs = kmalloc_array(PAIRS_MAX_RUNS, sizeof(*s_runs), GFP_NOFS);
	l_runs = kmalloc_array(PAIRS_MAX_RUNS, sizeof(*l_runs), GFP_NOFS);
	if (!s_runs || !l_runs) {
		err = -ENOMEM;
		goto out;
	}
	if (check_pairs_unchanged) {
		ns = pairs_decode_runs(ctx->snap->snap_split_ia.pairs,
				       ctx->snap->snap_split_ia.pairs_len,
				       ctx->snap->snap_split_ia.lowest_vcn,
				       s_runs, PAIRS_MAX_RUNS, NULL);
		nl = pairs_decode_runs(live_pairs, live_pairs_len,
				       ctx->snap->snap_split_ia.lowest_vcn,
				       l_runs, PAIRS_MAX_RUNS, NULL);
		if (ns < 0 || nl < 0 || ns != nl)
			goto out;
		for (i = 0; i < ns; i++) {
			if (s_runs[i].vcn != l_runs[i].vcn ||
			    s_runs[i].len != l_runs[i].len ||
			    s_runs[i].lcn != l_runs[i].lcn)
				goto out;
		}
	}
	if (!resolve_index_bitmap(dir_ni, dir_mrec, &a_bmp, &bmp_off,
				  &bmp_mft_no, &bmp_ctx)) {
		/* Resident live bitmap. A non-resident snapshot
		 * with a resident live bitmap is not a shape the
		 * step-8 staging describes — abort. */
		if (ctx->snap->snap_split_bmp_nonresident)
			goto out;
		bmp_len = le32_to_cpu(a_bmp->data.resident.value_length);
		bmp_val = (const u8 *)a_bmp +
			  le16_to_cpu(a_bmp->data.resident.value_offset);
	} else if (!resolve_index_bitmap_nonresident(
			   dir_ni, dir_mrec, &a_bmp, &bmp_off,
			   &bmp_mft_no, &bmp_ctx)) {
		/* Non-resident live bitmap (round 293): read the
		 * live value through the attribute inode, as the
		 * round-96 validator does. The caller holds the
		 * directory's base lock, so the pread takes no
		 * lock (G64). */
		u64 dsz = le64_to_cpu(a_bmp->data.non_resident.data_size);
		struct inode *bmp_vi;
		s64 bmp_nread = -1;

		if (!dsz || dsz > 0xffff ||
		    le64_to_cpu(a_bmp->data.non_resident.lowest_vcn) != 0)
			goto out;
		/* Pre-existing non-resident growth: step 0c does
		 * not stage the data_size header change. */
		if (ctx->snap->snap_split_bmp_nonresident &&
		    dsz != ctx->snap->snap_split_bmp_len)
			goto out;
		bmp_live = kmalloc(dsz, GFP_NOFS);
		if (!bmp_live) {
			err = -ENOMEM;
			goto out;
		}
		bmp_vi = ntfs_attr_iget(VFS_I(dir_ni), AT_BITMAP,
					I30, 4);
		if (!IS_ERR(bmp_vi)) {
			bmp_nread = ntfs_inode_attr_pread_locked(
				bmp_vi, 0, (s64)dsz, bmp_live);
			iput(bmp_vi);
		}
		if (bmp_nread != (s64)dsz)
			goto out;
		bmp_len = (u32)dsz;
		bmp_val = bmp_live;
	} else {
		goto out;
	}
	if (bmp_len < ctx->snap->snap_split_bmp_len)
		goto out;
	for (i = 0; (u32)i < bmp_len; i++) {
		u8 snap_b = (u32)i < ctx->snap->snap_split_bmp_len ?
			ctx->snap->snap_split_bmp[i] : 0;
		u8 live_b = bmp_val[i];
		u8 set = (u8)(live_b & ~snap_b);
		u8 cleared = (u8)(snap_b & ~live_b);
		int b;

		if (cleared)
			goto out;
		for (b = 0; b < 8; b++) {
			u64 cand;
			int j;
			bool known = false;

			if (!(set & (1u << b)))
				continue;
			cand = (u64)i * 8 + (u64)b;
			/* Round 309: a pairs-found block's bit also
			 * flipped; it is not a reused candidate. */
			for (j = 0; j < n_existing; j++) {
				if (new_vcns[j] == cand)
					known = true;
			}
			if (known)
				continue;
			if (n_existing + n_cand >= R145_MAX_NEW)
				goto out;
			cand_vcns[n_cand++] = cand;
		}
	}
	if (!n_cand) {
		/* Plain split (pairs-found blocks only), or a pure
		 * re-pack that flipped nothing — the latter is not
		 * this shape. */
		err = n_existing ? 0 : -ENOENT;
		goto out;
	}
	/* Shape-A discriminator: every reused vcn must already
	 * be mapped in the SNAPSHOT pairs of its segment. A
	 * hole-fill re-adds a run to a non-last segment's pairs,
	 * so the flipped vcn is unmapped at snapshot time — reject
	 * it (stays unjournaled). Without a segment snapshot
	 * (nsegs 0) the shape cannot be told apart, so reject
	 * too. Reuses s_runs, decoded per segment. */
	if (ctx->snap->snap_split_ia_nsegs <= 0)
		goto out;
	for (i = 0; i < n_cand; i++) {
		u64 first_clu = cand_vcns[i] * (u64)ncl;
		u64 last_clu = first_clu + (u64)ncl;
		int seg, r, nseg_runs;
		bool covered = false;

		for (seg = 0; seg < ctx->snap->snap_split_ia_nsegs; seg++) {
			const struct mft_attr_snapshot *ss =
				&ctx->snap->snap_split_ia_segs[seg];

			if (!ss->pairs)
				goto out;
			nseg_runs = pairs_decode_runs(ss->pairs,
						       ss->pairs_len,
						       ss->lowest_vcn,
						       s_runs,
						       PAIRS_MAX_RUNS,
						       NULL);
			if (nseg_runs < 0)
				goto out;
			for (r = 0; r < nseg_runs; r++) {
				if (s_runs[r].vcn <= first_clu &&
				    s_runs[r].vcn + s_runs[r].len >=
				    last_clu) {
					covered = true;
					break;
				}
			}
			if (covered)
				break;
		}
		if (!covered)
			goto out;
	}
	for (i = 0; i < n_cand; i++) {
		u64 blk_vcn, page_lcn;
		u16 cluster_off;
		int aerr;

		if (cand_vcns[i] == old_vcn)
			goto out;
		aerr = attr_coords(ctx->vol, icx->ia_ni,
				   cand_vcns[i] * (u64)icx->block_size,
				   &blk_vcn, &cluster_off, &page_lcn);
		if (aerr || blk_vcn != cand_vcns[i] * (u64)ncl)
			goto out;
		new_vcns[n_existing + i] = cand_vcns[i];
		new_lcns[n_existing + i] = page_lcn;
		new_extends[n_existing + i] = false;
		new_reused[n_existing + i] = true;
	}
	*n_new_out = n_existing + n_cand;
	err = 0;
	ntfs_test_split_repack_journaled++;
out:
	/* Round 309 best-effort merge: an anomaly with pairs-found
	 * blocks present leaves *n_new_out unchanged; the caller's
	 * checks abort a truly mixed split exactly as before. */
	if (err == -ENOENT && n_existing)
		err = 0;
	kfree(bmp_live);
	if (bmp_ctx)
		ntfs_attr_put_search_ctx(bmp_ctx);
	kfree(s_runs);
	kfree(l_runs);
	return err;
}

static int stage_index_split(struct ntfs_index_stage_ctx *ctx,
			     struct ntfs_inode *dir_ni,
			     const struct mft_record *dir_mrec,
			     struct ntfs_index_context *icx)
{
	const struct attr_record *a_root, *a_ia, *a_first;
	const u8 *root_val, *live_pairs;
	const struct index_entry *leaf_med = NULL;
	u32 root_vlen, used_old, used_new, snap_used;
	s32 root_delta;
	u16 root_off = 0, ia_off = 0, first_ia_off = 0, ncl, i;
	u64 root_mft_no = 0, ia_mft_no = 0, first_mft_no = 0, old_vcn,
	    entry_vcn;
	u64 vcn, page_lcn, blk_lcns[16], blk_vcn;
	u16 cluster_off;
	u32 attr_id;
	u64 alloc, valid, data, total;
	u64 growth_blocks = 0;
	u16 live_pairs_off, live_pairs_len;
	u16 leaf_median_len = 0;
	struct ntfs_attr_search_ctx *root_ctx = NULL, *ia_ctx = NULL,
				      *first_ctx = NULL;
	u8 *old_blk = NULL;
	u8 *new_blks[R145_MAX_NEW] = { NULL };
	u32 new_used[R145_MAX_NEW] = { 0 };
	s64 nread;
	int err;
	/* Round 145: the cascade as levels. Level 0 is the target
	 * leaf (old_blk); level k >= 1 is the ancestor
	 * snap_split_anc[k-1] (level 1 the parent). level_blk[k]
	 * is the live block bytes, level_used[k] its used length,
	 * level_snap[k] the snapshot's, level_vcn[k] its block
	 * vcn. level_split[k] says the level split (its median
	 * went up one level); level_med[k]/level_med_len[k] is
	 * the level's snapshot median (only when it split);
	 * level_new[k] is the index into new_vcns[] of the
	 * level's new half (-1 when it did not split);
	 * level_flip_missing[k] is set by the level diff when
	 * the flip sits on the level's median (resolved after
	 * the diffs, against the median's new home). top_split
	 * is the highest split level; level top_split+1 grew
	 * (or is the root). n_levels = 1 + snap_split_nanc. */
	u8 *level_blk[R145_MAX_LVL];
	u32 level_used[R145_MAX_LVL];
	u32 level_snap[R145_MAX_LVL];
	u64 level_vcn[R145_MAX_LVL];
	bool level_split[R145_MAX_LVL];
	const struct index_entry *level_med[R145_MAX_LVL];
	u16 level_med_len[R145_MAX_LVL];
	int level_new[R145_MAX_LVL];
	bool level_flip_missing[R145_MAX_LVL];
	int top_split = -1;
	int n_levels = 0;
	bool entry_in_new;
	bool root_is_stub = false;
	bool root_reparented = false;
	/* Round 94, G40a: the $INDEX_ROOT moved mid-transaction
	 * and the relocation validated as shape A — the split is
	 * staged with a whole-record replacement instead of
	 * aborted. reloc_dest_mref is the dest record's full mref. */
	bool root_relocated = false;
	u64 reloc_dest_mref = 0;
	/* Round 95, G40b: the $INDEX_ALLOCATION's last segment
	 * moved mid-transaction (append/shrink) and the change
	 * validated as exactly that shape — the split is staged
	 * with a whole-record replacement instead of aborted. */
	bool ia_segment_moved = false;
	struct r95_ia_seg_change seg_chg;
	/* Round 96, G40c: the $INDEX_ALLOCATION $BITMAP went
	 * non-resident mid-transaction and the change validated
	 * as exactly shape C — the split is staged with the
	 * bitmap staging instead of aborted. */
	bool ia_bitmap_moved = false;
	struct r96_bmp_change bmp_chg = { 0 };
	u64 evac_vcn = 0;
	u64 new_vcns[R145_MAX_NEW], new_lcns[R145_MAX_NEW];
	bool new_extends[R145_MAX_NEW];
	/* Round 177, G48: a new block that reuses a freed vcn
	 * (pure re-pack — see r177_repack_new_blocks). Its
	 * $Bitmap bits are already set, so step 5/7 skips the
	 * SetBits for it. Zero-initialised: the normal
	 * pairs-grew path never sets it. */
	bool new_reused[R145_MAX_NEW] = { false };
	int n_new = 0, n_extending = 0;
	int new_leaf_idx = -1, evac_idx = -1;

	if (!ctx->snap->snap_split_ok || !ctx->snap->snap_split_root ||
	    !ctx->snap->snap_split_blk || !ctx->snap->snap_split_ia.pairs)
		return -ENOENT;
	if (!icx->ib || !icx->ia_ni || !icx->entry)
		return -ENOENT;
	old_vcn = ctx->snap->snap_split_blk_vcn;
	entry_vcn = le64_to_cpu(icx->ib->index_block_vcn);
	entry_in_new = (entry_vcn != old_vcn);
	/* The entry's block, used portion only (as in the spill). */
	used_new = (u32)offsetof(struct index_block, index) +
		le32_to_cpu(icx->ib->index.index_length);
	if (le32_to_cpu(icx->ib->magic) != LFS_MAGIC_INDX ||
	    used_new > (u32)icx->block_size ||
	    le32_to_cpu(icx->ib->index.index_length) <
	    le32_to_cpu(icx->ib->index.entries_offset))
		return -ENOENT;
	/* The entry must lie inside the entry block's used portion. */
	{
		u16 elen = le16_to_cpu(icx->entry->length);

		if (elen < 16 ||
		    (const u8 *)icx->entry < (const u8 *)icx->ib ||
		    (const u8 *)icx->entry + elen >
		    (const u8 *)icx->ib + used_new)
			return -ENOENT;
	}
	ncl = (u16)(icx->block_size >> ctx->vol->cluster_size_bits);
	if (!ncl || ncl > 16)
		return -ENOENT;
	snap_used = (u32)offsetof(struct index_block, index) +
		le32_to_cpu(((const struct index_block *)ctx->snap->snap_split_blk)->index.index_length);
	/* The leaf median: the first entry of the new leaf block
	 * (ntfs_ib_copy_tail), and the entry inserted into the
	 * parent — there as a NODE entry, 8 bytes longer
	 * (ntfs_ie_add_vcn). An ancestor median likewise, already a
	 * NODE entry in its block, so its length is unchanged when
	 * it moves up. A snapshot block with fewer than two entries
	 * has no median; a split only happens on a full block, so
	 * this is defensive. The leaf median is needed always (the
	 * leaf split — that is the premise); an ancestor median is
	 * computed lazily below, only for a level that split — a
	 * level with fewer than two snapshot entries cannot have
	 * split, so demanding its median up front aborted plain
	 * splits under a one-entry parent (round 145). */
	leaf_med = index_block_median_entry(ctx->snap->snap_split_blk, snap_used,
					    &leaf_median_len);
	if (!leaf_med) {
		err = -ENOENT;
		goto out;
	}
	/* The levels' snapshot geometry, from the ancestor chain:
	 * level 0 is the target leaf, level k >= 1 the ancestor
	 * anc[k-1]. The live blocks and the split/grew
	 * classification are filled in below, once the old block
	 * is read. */
	n_levels = 1 + ctx->snap->snap_split_nanc;
	level_blk[0] = NULL; /* filled by the old-block read below */
	level_used[0] = 0;
	level_snap[0] = snap_used;
	level_vcn[0] = old_vcn;
	level_split[0] = true; /* the leaf split: the premise */
	level_med[0] = leaf_med;
	level_med_len[0] = leaf_median_len;
	level_new[0] = -1;
	level_flip_missing[0] = false;
	for (i = 1; i < n_levels; i++) {
		level_blk[i] = NULL;
		level_used[i] = 0;
		level_snap[i] = (u32)offsetof(struct index_block, index) +
			le32_to_cpu(((const struct index_block *)
				     ctx->snap->snap_split_anc[i - 1])->index.index_length);
		level_vcn[i] = ctx->snap->snap_split_anc_vcn[i - 1];
		level_split[i] = false;
		level_med[i] = NULL;
		level_med_len[i] = 0;
		level_new[i] = -1;
		level_flip_missing[i] = false;
	}
	top_split = 0;
	/* The root: it grows by the median only when the parent IS
	 * the root, or when the parent split and the grandparent is
	 * the root (cascade); it shrinks to a reparent stub when
	 * the root itself could not grow (reparent, or
	 * cascade+reparent). When the parent is an intermediate
	 * block and neither split nor reparent reached the root,
	 * it is untouched. The median inserts in sorted order, so
	 * only the total growth is checked here (the precise
	 * amount, against the median lengths above, is checked
	 * once the new blocks are identified below); the redo/undo
	 * pair carries the full values either way. */
	err = resolve_index_root(dir_ni, dir_mrec, &a_root, &root_off,
				 &root_mft_no, &root_ctx);
	if (err) {
		goto out;
	}
	if (root_mft_no != ctx->snap->snap_split_root_mft_no) {
		/* Round 94, G40a: the root moved mid-transaction
		 * (the $ATTRIBUTE_LIST was created and the root moved
		 * with $FILE_NAME + $SECURITY_DESCRIPTOR to a fresh
		 * extent; round 146, S4: the $INDEX_ALLOCATION's last
		 * segment can move with it when the split grows its
		 * mapping pairs). Validate it is exactly shape A; if
		 * so, stage the relocation instead of aborting. Any
		 * other shape aborts as before. */
		root_val = (const u8 *)a_root +
			le16_to_cpu(a_root->data.resident.value_offset);
		root_vlen = le32_to_cpu(a_root->data.resident.value_length);
		if (root_vlen > 0xffff ||
		    ctx->snap->snap_split_root_len > 0xffff ||
		    r94_validate_root_relocation(ctx, dir_ni, dir_mrec,
						 root_mft_no, root_ctx,
						 a_root, root_vlen,
						 &reloc_dest_mref)) {
			ntfs_test_split_aborts_root_moved++;
			err = -ENOENT;
			goto out;
		}
		root_relocated = true;
	}
	root_val = (const u8 *)a_root +
		le16_to_cpu(a_root->data.resident.value_offset);
	root_vlen = le32_to_cpu(a_root->data.resident.value_length);
	if (root_vlen > 0xffff || ctx->snap->snap_split_root_len > 0xffff) {
		err = -ENOENT;
		goto out;
	}
	if (root_is_reparent_stub(root_val, root_vlen, &evac_vcn) == 0)
		root_is_stub = true;
	/* A stub root is not necessarily this split's doing
	 * (round 92, G49): once a directory's root has been
	 * reparented it STAYS a stub, and later plain/cascade
	 * splits under it leave it untouched — a bare stub with
	 * no new evac block. Only a root that was NOT a stub at
	 * the snapshot and IS one now was reparented by this
	 * split (a new evac block). The snapshot stub's evac vcn
	 * must also match: a different one means the root was
	 * reparented again (a new evac block). The evac
	 * identification, the block-count cross-check and the
	 * evac content check below all key on root_reparented,
	 * not on root_is_stub — keying them on the live stub
	 * alone aborted ~1000 plain/cascade splits under
	 * already-stub roots (no new evac block to find). */
	{
		u64 snap_evac_vcn = 0;
		bool snap_is_stub =
			root_is_reparent_stub(
				ctx->snap->snap_split_root,
				(u32)ctx->snap->snap_split_root_len,
				&snap_evac_vcn) == 0;

		root_reparented = root_is_stub &&
			(!snap_is_stub || snap_evac_vcn != evac_vcn);
	}
	if (ctx->snap->snap_split_parent_is_root) {
		if (!root_is_stub &&
		    root_vlen <= ctx->snap->snap_split_root_len) {
			err = -ENOENT;
			goto out;
		}
	} else {
		if (!root_is_stub &&
		    root_vlen < ctx->snap->snap_split_root_len) {
			err = -ENOENT;
			goto out;
		}
	}
	root_delta = (s32)root_vlen - (s32)ctx->snap->snap_split_root_len;
	/* The IA: same record as the snapshot, offset moved only by
	 * the root change (when the IA sits in the same record,
	 * after the root). The delta is signed now (round 92, G49):
	 * a reparent stub shrinks the root and the IA moves
	 * earlier in the record. */
	err = resolve_index_allocation(dir_ni, dir_mrec, &a_ia, &ia_off,
				       &ia_mft_no, &ia_ctx);
	if (err) {
		goto out;
	}
	if (ia_mft_no != ctx->snap->snap_split_ia.mft_no) {
		/* Round 146, S4: the last segment moved with the
		 * root relocation to the dest record — the r94
		 * validator already proved it is the snapshot's
		 * last segment and its pairs grew by runs, and the
		 * pairs comparison below re-validates the same
		 * growth against the live last segment. It is not
		 * a G40b append/shrink, so the r95 validator (which
		 * rejects a pure move) does not run, and no G40b
		 * staging is needed: step 0's whole-record
		 * replacement establishes the dest record. */
		if (root_relocated && ia_mft_no == root_mft_no) {
			/* S4: last segment moved with the root. */
		} else {
			/* Round 95, G40b: the last segment moved
			 * mid-transaction (append/shrink). Validate it is
			 * exactly that shape; if so, stage the segment
			 * change instead of aborting. Any other shape aborts
			 * as before. The validator fills the new-block
			 * arrays, so the pairs comparison below is skipped
			 * when it succeeds. */
			seg_chg.shape = 0;
			seg_chg.seg_mref = 0;
			seg_chg.seg_mft_no = 0;
			if (r95_validate_ia_segment_change(ctx, dir_ni, ncl,
							   new_vcns, new_lcns,
							   new_extends, &n_new,
							   &seg_chg)) {
				ntfs_test_split_aborts_ia_segment++;
				err = -ENOENT;
				goto out;
			}
			ia_segment_moved = true;
		}
	}
	if (!ia_segment_moved && !root_relocated &&
	    le64_to_cpu(a_ia->data.non_resident.lowest_vcn) !=
	    ctx->snap->snap_split_ia.lowest_vcn) {
		/* Round 152: shape (ii) — the last segment split
		 * in the same record: it is still in its snapshot
		 * record, but its lowest_vcn advanced (its low
		 * VCNs migrated to the first segment). The
		 * single-segment pairs check below would decode the
		 * live pairs with the snapshot's lowest_vcn and
		 * misalign, so validate the whole-attribute map
		 * instead. A lowest_vcn that went backwards is not
		 * this shape — abort. */
		if (le64_to_cpu(a_ia->data.non_resident.lowest_vcn) <
		    ctx->snap->snap_split_ia.lowest_vcn) {
			err = -ENOENT;
			goto out;
		}
		seg_chg.shape = 0;
		seg_chg.seg_mref = 0;
		seg_chg.seg_mft_no = 0;
		if (r95_validate_ia_segment_change(ctx, dir_ni, ncl,
						   new_vcns, new_lcns,
						   new_extends, &n_new,
						   &seg_chg)) {
			ntfs_test_split_aborts_ia_segment++;
			err = -ENOENT;
			goto out;
		}
		ia_segment_moved = true;
	}
	{
		u16 expect_off = ctx->snap->snap_split_ia.attr_off;

		if (ia_mft_no == root_mft_no &&
		    ctx->snap->snap_split_ia.attr_off > ctx->snap->snap_split_root_off)
			expect_off = (u16)((int)expect_off + root_delta);
		/* Round 94, G40a: when the root relocated, the
		 * whole-record replacement staged below establishes
		 * the live layout, so the live IA offset is correct
		 * by construction — the pairs/sizes content checks
		 * are the ground truth. The offset guard only applies
		 * when the record layout is unchanged. Round 95,
		 * G40b: likewise when the last segment moved — the
		 * live last segment is a different record, so its
		 * offset is that record's layout, not the snapshot's,
		 * and step 0b's whole-record replacement establishes
		 * it. The validator established the segment's identity
		 * by mref + vcn. */
		if (!root_relocated && !ia_segment_moved &&
		    ia_off != expect_off) {
			err = -ENOENT;
			goto out;
		}
	}
	/* The first segment's $INDEX_ALLOCATION (round 90, G48):
	 * the whole-attribute sizes live in the first segment
	 * (lowest_vcn 0); the last segment above carries 0. The
	 * sizes guard and the sizes record below use this
	 * segment, not the last. Resolve it through the
	 * $ATTRIBUTE_LIST (round 136): the first segment is not
	 * always in the base record (D14 relocation). Its offset
	 * moves only by the root change when it sits in the same
	 * record as the root — hence first_mft_no, not the base
	 * record number, in the guard below. A first segment
	 * that moved mid-transaction is unhandled, like the G40b
	 * last-segment move — abort — except when it moved with
	 * the root relocation to the dest record (round 146, S4):
	 * the r94 validator pinned the move, and step 0's
	 * whole-record replacement establishes the live layout,
	 * so the sizes record below (which targets first_mft_no)
	 * applies against it. */
	err = resolve_index_allocation_first(dir_ni, dir_mrec, &a_first,
					     &first_ia_off, &first_mft_no,
					     &first_ctx);
	if (err)
		goto out;
	if (first_mft_no != ctx->snap->snap_split_ia_first.mft_no &&
	    !(root_relocated && first_mft_no == root_mft_no)) {
		err = -ENOENT;
		goto out;
	}
	{
		u16 expect_off = ctx->snap->snap_split_ia_first.attr_off;

		if (first_mft_no == root_mft_no &&
		    ctx->snap->snap_split_ia_first.attr_off > ctx->snap->snap_split_root_off)
			expect_off = (u16)((int)expect_off + root_delta);
		/* Round 94, G40a: as above — the replacement
		 * establishes the live layout, so skip the offset
		 * guard when the root relocated. Round 95, G40b:
		 * likewise when the last segment moved — the
		 * $ATTRIBUTE_LIST grows (append) or shrinks (shrink)
		 * in record 5, so the first segment's live offset
		 * differs from the snapshot's, and step 0b's
		 * whole-record replacement establishes it. */
		if (!root_relocated && !ia_segment_moved &&
		    first_ia_off != expect_off) {
			err = -ENOENT;
			goto out;
		}
	}
	live_pairs_off =
		le16_to_cpu(a_ia->data.non_resident.mapping_pairs_offset);
	{
		u32 len = le32_to_cpu(a_ia->length);

		if (live_pairs_off >= len) {
			err = -EIO;
			goto out;
		}
		live_pairs_len = (u16)(len - live_pairs_off);
	}
	live_pairs = (const u8 *)a_ia + live_pairs_off;
	/* Round 95, G40b: when the last segment moved, the live
	 * last segment is a different record — its pairs offset,
	 * flags and name offset are that record's, not the
	 * snapshot's. The pairs content check is replaced by the
	 * multi-segment map comparison in the validator. */
	if (!ia_segment_moved &&
	    (live_pairs_off != ctx->snap->snap_split_ia.pairs_off ||
	     le16_to_cpu(a_ia->flags) != ctx->snap->snap_split_ia.flags ||
	     le16_to_cpu(a_ia->name_offset) != ctx->snap->snap_split_ia.name_off)) {
		err = -ENOENT;
		goto out;
	}
	/* The sizes grew by one block per extending new block, or
	 * are unchanged (the split reused freed vcns within the
	 * existing range — the pairs, checked next, are the ground
	 * truth either way). A pre-allocated IA or any other shape
	 * aborts to unjournaled. The sizes are the FIRST segment's
	 * (round 90, G48): the whole-attribute sizes live there;
	 * the last segment's are 0 and would pass every split as
	 * "unchanged". */
	alloc = le64_to_cpu(a_first->data.non_resident.allocated_size);
	valid = le64_to_cpu(a_first->data.non_resident.initialized_size);
	data = le64_to_cpu(a_first->data.non_resident.data_size);
	total = le16_to_cpu(a_first->data.non_resident.mapping_pairs_offset) >= 0x48 ?
		le64_to_cpu(a_first->data.non_resident.compressed_size) : 0;
	if (total != ctx->snap->snap_split_ia_first.total) {
		err = -ENOENT;
		goto out;
	}
	if (alloc == ctx->snap->snap_split_ia_first.alloc &&
	    valid == ctx->snap->snap_split_ia_first.valid &&
	    data == ctx->snap->snap_split_ia_first.data) {
		growth_blocks = 0;
	} else {
		u64 growth_bytes;

		if (alloc < ctx->snap->snap_split_ia_first.alloc ||
		    valid < ctx->snap->snap_split_ia_first.valid ||
		    data < ctx->snap->snap_split_ia_first.data ||
		    alloc - ctx->snap->snap_split_ia_first.alloc !=
		    valid - ctx->snap->snap_split_ia_first.valid ||
		    alloc - ctx->snap->snap_split_ia_first.alloc !=
		    data - ctx->snap->snap_split_ia_first.data) {
			err = -ENOENT;
			goto out;
		}
		growth_bytes = alloc - ctx->snap->snap_split_ia_first.alloc;
		if (!growth_bytes ||
		    growth_bytes % (u64)icx->block_size ||
		    growth_bytes / (u64)icx->block_size > R145_MAX_NEW) {
			err = -ENOENT;
			goto out;
		}
		growth_blocks = growth_bytes / (u64)icx->block_size;
	}
	/* The pairs grew by new blocks (at most R145_MAX_NEW):
	 * compared
	 * DECODED, not byte-wise — the pairs can be re-encoded (a
	 * run's length/offset field widening shifts the bytes)
	 * without changing the logical runs. Skipped when the
	 * last segment moved (round 95, G40b): the validator
	 * already compared the mappings across the segments and
	 * filled the new-block arrays. Round 177, G48: when the
	 * pairs did not grow at all, the split may have reused a
	 * freed vcn in a non-last segment (pure re-pack) — the
	 * freed leaf's clusters stay mapped, only its $IA $BITMAP
	 * bit was clear. Resolve the reused blocks from the
	 * bitmap diff instead of aborting. */
	if (!ia_segment_moved) {
		err = pairs_grew_by_runs(ctx->snap->snap_split_ia.pairs,
					 ctx->snap->snap_split_ia.pairs_len,
					 live_pairs, live_pairs_len,
					 ctx->snap->snap_split_ia.lowest_vcn,
					 ncl, new_vcns, new_lcns, new_extends,
					 &n_new);
		/* Round 177, G48: pairs_grew_by_runs returns 0
		 * with n_new == 0 when the pairs did not grow at
		 * all (its !n_new goto-out runs after err was
		 * assigned 0 by the comparator — the caller decides
		 * whether a pure re-pack is stageable, as the r95
		 * validator does for pairs_segments_grew_by_runs).
		 * A genuine pairs failure returns -ENOENT. Either
		 * way, resolve the reused blocks from the bitmap
		 * diff instead of aborting; the helper rejects any
		 * shape that is not a pure re-pack. Round 309: with
		 * pairs-found blocks present the cascade may still
	 * be mixed (one level reused a freed vcn, another
		 * extended) — merge the reused blocks too, without
		 * the pairs-unchanged check the pairs growth just
	 * disproved. */
		if (err == -ENOENT || (!err && !n_new)) {
			n_new = 0;
			err = r177_repack_new_blocks(
				ctx, dir_ni, dir_mrec, icx, old_vcn, ncl,
				live_pairs, live_pairs_len, true,
				new_vcns, new_lcns, new_extends, new_reused,
				&n_new);
		} else if (!err) {
			err = r177_repack_new_blocks(
				ctx, dir_ni, dir_mrec, icx, old_vcn, ncl,
				live_pairs, live_pairs_len, false,
				new_vcns, new_lcns, new_extends, new_reused,
				&n_new);
		}
		if (err)
			goto out;
	} else {
		/* Round 309: segment move (append/shrink/last-split)
		 * combined with a re-pack — pure (the r95 validator
		 * found no pairs-grown block) or mixed. The validator
		 * already compared the whole mapping, so no
		 * pairs-unchanged check; merge the reused blocks from
		 * the bitmap diff. No reused block and no pairs-found
		 * block is not a split this staging describes. */
		err = r177_repack_new_blocks(
			ctx, dir_ni, dir_mrec, icx, old_vcn, ncl,
			live_pairs, live_pairs_len, false,
			new_vcns, new_lcns, new_extends, new_reused,
			&n_new);
		if (err || !n_new) {
			err = -ENOENT;
			goto out;
		}
	}
	for (i = 0; i < (u16)n_new; i++) {
		if (new_vcns[i] == old_vcn) {
			err = -ENOENT;
			goto out;
		}
		if (new_extends[i])
			n_extending++;
	}
	/* The sizes growth must be exactly the extending new
	 * blocks (a hole-fill reuses a freed vcn and does not
	 * grow the sizes). */
	if (growth_blocks != (u64)n_extending) {
		err = -ENOENT;
		goto out;
	}
	/* The entry's block must be one of the new blocks (when
	 * the entry moved); every new block's first cluster LCN
	 * must agree with the IA runs. */
	if (entry_in_new) {
		bool found = false;

		for (i = 0; i < (u16)n_new; i++) {
			if (new_vcns[i] == entry_vcn)
				found = true;
		}
		if (!found) {
			err = -ENOENT;
			goto out;
		}
	}
	for (i = 0; i < (u16)n_new; i++) {
		err = attr_coords(ctx->vol, icx->ia_ni,
				  new_vcns[i] * (u64)icx->block_size,
				  &blk_vcn, &cluster_off, &page_lcn);
		if (err || blk_vcn != new_vcns[i] * ncl ||
		    page_lcn != new_lcns[i]) {
			err = -ENOENT;
			goto out;
		}
	}
	/* The old block, live (post-split) bytes via pread, deprotected.
	 * It must have shrunk: a pread that returned the pre-split
	 * bytes (stale page cache) reads the same used length as the
	 * snapshot and is rejected. */
	old_blk = kmalloc(icx->block_size, GFP_NOFS);
	if (!old_blk) {
		err = -ENOMEM;
		goto out;
	}
	nread = ntfs_inode_attr_pread(VFS_I(icx->ia_ni),
				      (s64)old_vcn * (s64)icx->block_size,
				      (s64)icx->block_size, old_blk);
	if (nread != (s64)icx->block_size) {
		err = -ENOENT;
		goto out;
	}
	err = post_read_mst_fixup((struct ntfs_record *)old_blk,
				  icx->block_size);
	if (err) {
		goto out;
	}
	used_old = (u32)offsetof(struct index_block, index) +
		le32_to_cpu(((const struct index_block *)old_blk)->index.index_length);
	if (le32_to_cpu(((const struct index_block *)old_blk)->magic) !=
	    LFS_MAGIC_INDX ||
	    used_old >= snap_used || used_old > (u32)icx->block_size ||
	    le32_to_cpu(((const struct index_block *)old_blk)->index.index_length) <
	    le32_to_cpu(((const struct index_block *)old_blk)->index.entries_offset)) {
		err = -ENOENT;
		goto out;
	}
	/* The ancestor blocks, live (post-split) bytes via pread,
	 * deprotected. Each level either split (shrunk: its median
	 * went up), grew (took the level below's median), or is
	 * unchanged. The split levels must be a prefix 0..top_split
	 * (level 0, the leaf, always split — that is the premise);
	 * the level above the top split grew, or is the root; levels
	 * above that are unchanged. Anything else (a level that
	 * neither split nor grew below the top, a split above a
	 * grown level) is not a cascade this staging describes and
	 * aborts to unjournaled. */
	level_blk[0] = old_blk;
	level_used[0] = used_old;
	for (i = 1; i < n_levels; i++) {
		const struct index_block *lb;
		u8 *blk;

		blk = kmalloc(icx->block_size, GFP_NOFS);
		if (!blk) {
			err = -ENOMEM;
			goto out;
		}
		nread = ntfs_inode_attr_pread(VFS_I(icx->ia_ni),
					      (s64)level_vcn[i] *
					      (s64)icx->block_size,
					      (s64)icx->block_size, blk);
		if (nread != (s64)icx->block_size) {
			kfree(blk);
			err = -ENOENT;
			goto out;
		}
		err = post_read_mst_fixup((struct ntfs_record *)blk,
					  icx->block_size);
		if (err) {
			kfree(blk);
			goto out;
		}
		lb = (const struct index_block *)blk;
		if (le32_to_cpu(lb->magic) != LFS_MAGIC_INDX) {
			kfree(blk);
			err = -ENOENT;
			goto out;
		}
		level_used[i] = (u32)offsetof(struct index_block, index) +
			le32_to_cpu(lb->index.index_length);
		if (level_used[i] > (u32)icx->block_size ||
		    le32_to_cpu(lb->index.index_length) <
		    le32_to_cpu(lb->index.entries_offset)) {
			kfree(blk);
			err = -ENOENT;
			goto out;
		}
		level_blk[i] = blk;
		level_split[i] = (level_used[i] < level_snap[i]);
		if (level_split[i])
			top_split = i;
	}
	/* The prefix property: every level at or below the top split
	 * split; the level above it grew (or is the root); levels
	 * above that are unchanged. */
	for (i = 1; i <= top_split; i++) {
		if (!level_split[i]) {
			err = -ENOENT;
			goto out;
		}
	}
	if (top_split + 1 < n_levels) {
		if (level_used[top_split + 1] <= level_snap[top_split + 1]) {
			err = -ENOENT;
			goto out;
		}
		for (i = top_split + 2; i < n_levels; i++) {
			if (level_used[i] != level_snap[i]) {
				err = -ENOENT;
				goto out;
			}
		}
	}
	/* Each split level's median, from its snapshot bytes — the
	 * diff slices below are cut around it. A split level with
	 * fewer than two snapshot entries has no median and cannot
	 * have split; this is defensive (a one-entry block is not
	 * full). Levels that did not split need no median. */
	for (i = 1; i <= top_split; i++) {
		level_med[i] = index_block_median_entry(
			ctx->snap->snap_split_anc[i - 1], level_snap[i],
			&level_med_len[i]);
		if (!level_med[i]) {
			err = -ENOENT;
			goto out;
		}
	}
	/* The new blocks, live bytes. The entry's block comes from
	 * the page cache (icx->ib, fresh) when the entry moved; the
	 * other new blocks are read live via pread, like the old
	 * block above. */
	for (i = 0; i < (u16)n_new; i++) {
		u8 *full;

		if (entry_in_new && new_vcns[i] == entry_vcn) {
			new_blks[i] = kmalloc(used_new, GFP_NOFS);
			if (!new_blks[i]) {
				err = -ENOMEM;
				goto out;
			}
			memcpy(new_blks[i], icx->ib, used_new);
			new_used[i] = used_new;
			new_leaf_idx = i;
			continue;
		}
		full = kmalloc(icx->block_size, GFP_NOFS);
		if (!full) {
			err = -ENOMEM;
			goto out;
		}
		nread = ntfs_inode_attr_pread(VFS_I(icx->ia_ni),
					      (s64)new_vcns[i] *
					      (s64)icx->block_size,
					      (s64)icx->block_size, full);
		if (nread != (s64)icx->block_size) {
			kfree(full);
			err = -ENOENT;
			goto out;
		}
		err = post_read_mst_fixup((struct ntfs_record *)full,
					  icx->block_size);
		if (err) {
			kfree(full);
			goto out;
		}
		if (le32_to_cpu(((const struct index_block *)full)->magic) !=
		    LFS_MAGIC_INDX) {
			kfree(full);
			err = -ENOENT;
			goto out;
		}
		new_used[i] = (u32)offsetof(struct index_block, index) +
			le32_to_cpu(((const struct index_block *)full)->index.index_length);
		if (new_used[i] > (u32)icx->block_size ||
		    le32_to_cpu(((const struct index_block *)full)->index.index_length) <
		    le32_to_cpu(((const struct index_block *)full)->index.entries_offset)) {
			kfree(full);
			err = -ENOENT;
			goto out;
		}
		new_blks[i] = full;
	}
	/* Identify the new blocks. The evac block is the stub's
	 * sub-node vcn — but only when THIS split reparented the
	 * root (root_reparented); an already-stub root has no new
	 * evac block. The new leaf block is the one whose index
	 * header is a leaf (LEAF_NODE); the other new blocks are
	 * intermediate. The entry's block is the new leaf when the
	 * entry moved. Each split ancestor level's new half is the
	 * new block whose first entry has the key of the entry
	 * after that level's median in the snapshot (ntfs_ib_copy_tail
	 * copies only the entries after the median to the new half,
	 * so the new half starts there; the key is unchanged by the
	 * flip, which only moves a sub-node vcn). Keys are unique
	 * within a level, so the match is exact. */
	if (root_reparented) {
		for (i = 0; i < (u16)n_new; i++) {
			if (new_vcns[i] == evac_vcn)
				evac_idx = i;
		}
		if (evac_idx < 0) {
			err = -ENOENT;
			goto out;
		}
	}
	if (!entry_in_new) {
		for (i = 0; i < (u16)n_new; i++) {
			const struct index_block *nb =
				(const struct index_block *)new_blks[i];

			if (i != evac_idx &&
			    (le32_to_cpu(nb->index.flags) & NODE_MASK) ==
			    LEAF_NODE) {
				if (new_leaf_idx >= 0) {
					err = -ENOENT;
					goto out;
				}
				new_leaf_idx = i;
			}
		}
		if (new_leaf_idx < 0) {
			err = -ENOENT;
			goto out;
		}
	}
	level_new[0] = new_leaf_idx;
	for (i = 1; i <= top_split; i++) {
		const u8 *snap = ctx->snap->snap_split_anc[i - 1];
		const struct index_block *sb =
			(const struct index_block *)snap;
		const u8 *e, *end;
		const struct index_entry *after_med = NULL;
		int j;

		/* The entry after this level's median in the snapshot:
		 * the new half's first entry. Walk from the first
		 * entry to the median, then one more. */
		e = snap + offsetof(struct index_block, index) +
			le32_to_cpu(sb->index.entries_offset);
		end = snap + level_snap[i];
		while (e + 16 <= end) {
			const struct index_entry *ie =
				(const struct index_entry *)e;
			u16 elen = le16_to_cpu(ie->length);

			if (elen < 16 || e + elen > end) {
				err = -ENOENT;
				goto out;
			}
			if (ie == level_med[i])
				break;
			e += elen;
		}
		if (e + 16 > end ||
		    (const struct index_entry *)e != level_med[i]) {
			err = -ENOENT;
			goto out;
		}
		e += le16_to_cpu(level_med[i]->length);
		if (e + 16 > end) {
			err = -ENOENT;
			goto out;
		}
		after_med = (const struct index_entry *)e;
		if (after_med->flags & INDEX_ENTRY_END) {
			err = -ENOENT;
			goto out;
		}
		for (j = 0; j < (u16)n_new; j++) {
			const struct index_block *nb =
				(const struct index_block *)new_blks[j];
			const u8 *fe;
			const struct index_entry *first;
			const struct index_entry *lower_med =
				i == 1 ? leaf_med : level_med[i - 1];

			if (j == evac_idx || j == new_leaf_idx)
				continue;
			if (level_new[0] >= 0 && j == level_new[0])
				continue;
			fe = (const u8 *)nb +
				offsetof(struct index_block, index) +
				le32_to_cpu(nb->index.entries_offset);
			first = (const struct index_entry *)fe;
			/* The new half starts with the entry after
			 * the level median — unless the lower median
			 * was inserted at its front (it sorts before
			 * that entry). Either key identifies it;
			 * keys are unique across the tree, so at
			 * most one new block matches. */
			if (index_entry_key_equal(first, after_med) ||
			    index_entry_key_equal(first, lower_med)) {
				if (level_new[i] >= 0) {
					err = -ENOENT;
					goto out;
				}
				level_new[i] = j;
			}
		}
		if (level_new[i] < 0) {
			err = -ENOENT;
			goto out;
		}
	}
	/* The block count must match the shapes: one new block per
	 * split level (the leaf plus one per split ancestor), plus
	 * an evac block when THIS split reparented the root. Every
	 * new block must have a role (new leaf, a split level's new
	 * half, or evac); the per-level identification above assigns
	 * each split level exactly one, so an unassigned block means
	 * the count is wrong. */
	if (n_new != (top_split + 1) + (root_reparented ? 1 : 0)) {
		err = -ENOENT;
		goto out;
	}
	for (i = 0; i < (u16)n_new; i++) {
		bool assigned = (i == new_leaf_idx) || (i == evac_idx);
		int k;

		for (k = 1; k <= top_split && !assigned; k++)
			assigned = (level_new[k] == i);
		if (!assigned) {
			err = -ENOENT;
			goto out;
		}
	}
	/* The root, precisely: how much it changed must match the
	 * median that moved into it. A leaf median gains 8 bytes
	 * (the sub-node vcn) when it moves up; an ancestor median is
	 * already a NODE entry and keeps its length. The root grows
	 * only when the top split level's parent is the root — that
	 * is, when the cascade reached the top of the snapshot
	 * chain (top_split == nanc) — or when the parent IS the
	 * root (nanc == 0). Otherwise it is untouched. */
	if (!root_is_stub) {
		if (ctx->snap->snap_split_nanc == 0) {
			if (root_delta !=
			    (s32)leaf_median_len + 8) {
				err = -ENOENT;
				goto out;
			}
		} else if (top_split == ctx->snap->snap_split_nanc) {
			if (root_delta !=
			    (s32)level_med_len[top_split]) {
				err = -ENOENT;
				goto out;
			}
		} else {
			if (root_delta != 0) {
				err = -ENOENT;
				goto out;
			}
		}
	}
	/* The evac block's content: the old root entries plus the
	 * median that moved into it — the median that was in the
	 * root when it was evacuated, which is the top split
	 * level's median (the leaf median for a plain reparent,
	 * an ancestor median for cascade+reparent) — so it
	 * travelled into the block and the live root is a bare
	 * stub. The entries_offset also changes: the root's is
	 * 16, the block's is 40 (USA), so the block's
	 * index_length is the root's minus the root offset plus
	 * the block offset, plus the median. Measured round 92:
	 * snap 352 -> evac 480 (leafmed 96), snap 248 -> evac
	 * 376 (pmed 104). */
	if (root_reparented) {
		u32 snap_root_index_len =
			le32_to_cpu(((const struct index_root *)
				     ctx->snap->snap_split_root)->index.index_length);
		u32 snap_root_entries_off =
			le32_to_cpu(((const struct index_root *)
				     ctx->snap->snap_split_root)->index.entries_offset);
		u32 evac_index_len =
			le32_to_cpu(((const struct index_block *)
				     new_blks[evac_idx])->index.index_length);
		u32 evac_entries_off =
			le32_to_cpu(((const struct index_block *)
				     new_blks[evac_idx])->index.entries_offset);
		u32 expect = snap_root_index_len - snap_root_entries_off +
			evac_entries_off +
			(top_split >= 1 ?
			 (u32)level_med_len[top_split] :
			 (u32)leaf_median_len + 8);

		if (evac_index_len != expect) {
			err = -ENOENT;
			goto out;
		}
	}
	/* Each split level, precisely. A level that split keeps
	 * the snapshot's entries up to its median in the old half
	 * and from its median on in the new half, and the level
	 * below's median (one insert) plus the old-half pointer
	 * flip (one flip) sit across the two halves — exactly
	 * one of each in total, and the inserted entry is the
	 * level below's median. For level 1 the insert is the
	 * leaf median as a NODE entry (+8); for a higher level
	 * the insert is the level below's median, already a NODE
	 * entry, unchanged in length. A level whose flip is
	 * missing is resolved just below: the flip may sit on
	 * the level's own median, which moved up with the
	 * sub-vcn of the level's old half. */
	for (i = 1; i <= top_split; i++) {
		err = r145_diff_split_level(
			level_blk[i], level_used[i],
			new_blks[level_new[i]], new_used[level_new[i]],
			ctx->snap->snap_split_anc[i - 1], level_snap[i],
			level_med[i], level_med_len[i],
			i == 1 ? leaf_med : level_med[i - 1],
			i == 1 ? leaf_median_len + 8 :
				level_med_len[i - 1],
			level_vcn[i - 1],
			new_vcns[level_new[i - 1]],
			&level_flip_missing[i]);
		if (err)
			goto out;
	}
	/* A missing flip is valid when it sits on the level's own
	 * median: the level's median moved up with the sub-vcn
	 * of the level's old half, so the flip is on the median
	 * itself in its new home — the next level up's live old
	 * half, its new half, the root value, or the evac block.
	 * Scan each home in turn; the first match decides.
	 * Anything else is undescribable. */
	for (i = 1; i <= top_split; i++) {
		u64 home_vcn = (u64)-1;
		bool found = false;

		if (!level_flip_missing[i])
			continue;
		if (i + 1 < n_levels) {
			const struct index_block *hb =
				(const struct index_block *)level_blk[i + 1];
			const u8 *entries = (const u8 *)hb +
				offsetof(struct index_block, index) +
				le32_to_cpu(hb->index.entries_offset);

			found = r145_find_key_subvcn(entries,
					level_blk[i + 1] +
					level_used[i + 1],
					level_med[i],
					&home_vcn) == 0;
		}
		if (!found && i + 1 <= top_split) {
			const struct index_block *hb =
				(const struct index_block *)
				new_blks[level_new[i + 1]];
			const u8 *entries = (const u8 *)hb +
				offsetof(struct index_block, index) +
				le32_to_cpu(hb->index.entries_offset);

			found = r145_find_key_subvcn(entries,
					new_blks[level_new[i + 1]] +
					new_used[level_new[i + 1]],
					level_med[i],
					&home_vcn) == 0;
		}
		if (!found && !root_is_stub) {
			const struct index_root *hr =
				(const struct index_root *)root_val;
			const u8 *entries = root_val +
				offsetof(struct index_root, index) +
				le32_to_cpu(hr->index.entries_offset);
			u32 rused =
				(u32)offsetof(struct index_root, index) +
				le32_to_cpu(hr->index.index_length);

			found = r145_find_key_subvcn(entries,
					root_val + rused,
					level_med[i],
					&home_vcn) == 0;
		}
		if (!found && root_reparented) {
			const struct index_block *hb =
				(const struct index_block *)
				new_blks[evac_idx];
			const u8 *entries = (const u8 *)hb +
				offsetof(struct index_block, index) +
				le32_to_cpu(hb->index.entries_offset);

			found = r145_find_key_subvcn(entries,
					new_blks[evac_idx] +
					new_used[evac_idx],
					level_med[i],
					&home_vcn) == 0;
		}
		if (!found || home_vcn != level_vcn[i]) {
			err = -ENOENT;
			goto out;
		}
	}
	/* The grown top level, precisely: the level above the top
	 * split grew by exactly the top split level's median (one
	 * inserted entry plus one sub-node vcn flip). When the top
	 * split level's parent is the root, the root checks above
	 * already pin it. The leaf median gains 8 bytes moving
	 * up; an ancestor median keeps its length. */
	if (top_split + 1 < n_levels) {
		int mlen = parent_block_median_len(
				level_blk[top_split + 1],
				level_used[top_split + 1],
				ctx->snap->snap_split_anc[top_split],
				level_snap[top_split + 1],
				level_vcn[top_split],
				new_vcns[level_new[top_split]]);
		u16 want = level_med_len[top_split] +
			(top_split == 0 ? 8 : 0);

		if (mlen != (int)want) {
			err = -ENOENT;
			goto out;
		}
	}
	/* The $IA $BITMAP went non-resident mid-transaction (round
	 * 96, G40c): validate it is exactly shape C; if so, stage
	 * it instead of aborting at step 8. A resident bitmap is
	 * the normal path (shape NONE) and step 8 runs as before.
	 * A bitmap that is missing entirely is not shape C — the
	 * validator aborts the same way step 8 would. */
	if (r96_validate_ia_bitmap(ctx, dir_ni, dir_mrec,
				    new_vcns, n_new, ia_segment_moved,
				    &seg_chg, &bmp_chg)) {
		err = -ENOENT;
		goto out;
	}
	ia_bitmap_moved = (bmp_chg.shape != R96_BMP_NONE);
	/* Open the directory's $INDEX_ALLOCATION in the writer, so the
	 * staged block records have a target the replay can resolve
	 * (as in the spill). */
	err = ntfs_log_writer_open_attr(ctx->vol->log_writer,
					AT_INDEX_ALLOCATION,
					dir_ni->mft_no,
					le16_to_cpu(dir_mrec->sequence_number),
					I30, 4, &attr_id);
	if (err) {
		goto out;
	}
	err = ntfs_log_writer_set_bytes_per_index(ctx->vol->log_writer,
						  attr_id,
						  (u32)icx->block_size);
	if (err) {
		err = -ENOENT;
		goto out;
	}
	/* 0. The root relocation (round 94, G40a): when the root
	 * moved mid-transaction, stage the whole-record replacement
	 * FIRST — the $MFT re-staging, the base record's
	 * Deallocate+Initialize, and the extent record's
	 * Initialize — so the pairs/sizes records below apply
	 * against the live layout. In shape A the root value is
	 * unchanged, so step 1 below stages nothing. */
	if (root_relocated) {
		err = r94_stage_root_relocation(ctx, dir_ni, dir_mrec,
						reloc_dest_mref);
		if (err) {
			err = -ENOENT;
			goto out;
		}
	}
	/* 0b. The IA segment change (round 95, G40b): when the
	 * last segment moved mid-transaction, stage the
	 * whole-record replacement next — the $MFT re-staging
	 * (skipped when step 0 already did it), the base record's
	 * Deallocate+Initialize (likewise), and the segment
	 * record's Initialize (append) or Deallocate (shrink)
	 * with its $MFT:$BITMAP bit — so the sizes record below
	 * applies against the live layout. */
	if (ia_segment_moved) {
		err = r95_stage_ia_segment_change(ctx, dir_ni, dir_mrec,
						  &seg_chg,
						  root_relocated);
		if (err) {
			err = -ENOENT;
			goto out;
		}
	}
	/* 0c. The $IA $BITMAP went non-resident mid-transaction
	 * (round 96, G40c): stage the bitmap (whole-record
	 * replacement in the conversion case, bytes in both
	 * shapes) now, so the pairs/sizes records below apply
	 * against the live layout. Step 8 below is skipped when
	 * this staged the bits. */
	if (ia_bitmap_moved) {
		err = r96_stage_ia_bitmap(ctx, dir_ni, dir_mrec,
					  &bmp_chg,
					  root_relocated,
					  ia_segment_moved);
		if (err) {
			err = -ENOENT;
			goto out;
		}
	}
	/* 1. The root (when it changed): whole value, old =
	 * snapshot, new = live. First, so the pairs/sizes records
	 * below (staged with the post-change IA offset) apply
	 * against the changed record. When the parent is an
	 * intermediate block and the root is unchanged, no record
	 * is staged for it. Round 160: "changed" is by BYTES, not
	 * by length — a root reparent (stub -> new stub) swaps
	 * only the evac block's sub-node vcn, so the value keeps
	 * its length while its content changes; a length-only
	 * test staged nothing and replay left the root pointing
	 * at the old evac block, orphaning the entries under the
	 * new one (g145 flip-median: 57 orphans). The same
	 * length-but-different shape also covers a flip landing
	 * on a root entry. Mirrors r135_stage_split, which
	 * already compares bytes. */
	if (root_vlen != ctx->snap->snap_split_root_len ||
	    memcmp(root_val, ctx->snap->snap_split_root, root_vlen) != 0) {
		err = mft_coords(ctx->vol, root_mft_no, &vcn, &cluster_off,
				 &page_lcn);
		if (!err)
			err = ntfs_log_txn_update_resident(
				ctx->t, ctx->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				root_off,
				le16_to_cpu(a_root->data.resident.value_offset),
				root_val, (u16)root_vlen,
				ctx->snap->snap_split_root,
				(u16)ctx->snap->snap_split_root_len);
		if (err) {
			goto out;
		}
	}
	/* 2. The IA pairs: old = snapshot, new = live. Skipped
	 * when the last segment moved (round 95, G40b): the pairs
	 * content is carried by the Initializes in step 0b, and
	 * staging it here would target the wrong record with a
	 * bogus undo. */
	if (!ia_segment_moved) {
		err = mft_coords(ctx->vol, ia_mft_no, &vcn, &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_update_mapping_pairs(
				ctx->t, ctx->vol->log_mft_data_attr, vcn, cluster_off,
				page_lcn, ia_off, live_pairs_off,
				le16_to_cpu(a_ia->flags),
				le16_to_cpu(a_ia->name_offset),
				live_pairs, live_pairs_len,
				ctx->snap->snap_split_ia.flags, ctx->snap->snap_split_ia.name_off,
				ctx->snap->snap_split_ia.pairs_off,
				ctx->snap->snap_split_ia.pairs, ctx->snap->snap_split_ia.pairs_len);
		if (err) {
			goto out;
		}
	}
	/* 3. The IA sizes: one block larger per extending new block,
	 * staged against the FIRST segment (round 90, G48) — the
	 * whole-attribute sizes live there; the last segment's are
	 * 0, and staging them left the replayed $IA short of its
	 * pairs. The coords target the first segment's record
	 * (round 136): it is not always the base record. */
	err = mft_coords(ctx->vol, first_mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (!err)
		err = ntfs_log_txn_set_attr_sizes(
			ctx->t, ctx->vol->log_mft_data_attr, vcn, cluster_off,
			page_lcn, first_ia_off, alloc, valid, data, total,
			ctx->snap->snap_split_ia_first.alloc,
			ctx->snap->snap_split_ia_first.valid,
			ctx->snap->snap_split_ia_first.data,
			ctx->snap->snap_split_ia_first.total);
	if (err) {
		goto out;
	}
	/* 4. The old block, with a real undo (the snapshot bytes). */
	err = stage_index_block_bytes(ctx, attr_id, icx, ncl, old_vcn,
				      old_blk, (u16)used_old,
				      ctx->snap->snap_split_blk, (u16)snap_used,
				      blk_lcns);
	if (err) {
		goto out;
	}
	/* 5/7. Each new block: its used portion with a Noop undo
	 * (its cluster is freed by the paired SetBits undo on
	 * rollback, as in the spill) and the $Bitmap SetBits for
	 * its clusters. Round 177, G48: a REUSED block (pure
	 * re-pack) has no SetBits — its clusters were never freed,
	 * so their $Bitmap bits are already set, and the SetBits
	 * undo (ClearBits) would free pre-existing allocations on
	 * rollback. Its content (Noop undo) and its $IA $BITMAP
	 * bit (step 8, whole-value undo) are still staged. */
	for (i = 0; i < (u16)n_new; i++) {
		u16 k = 0;

		err = stage_index_block_bytes(ctx, attr_id, icx, ncl,
					      new_vcns[i],
					      new_blks[i], (u16)new_used[i],
					      NULL, 0, blk_lcns);
		if (err) {
			goto out;
		}
		if (new_reused[i])
			continue;
		while (k < ncl && !err) {
			u16 j = k;

			while (j + 1 < ncl &&
			       blk_lcns[j + 1] == blk_lcns[j] + 1)
				j++;
			err = stage_bitmap_range_txn(ctx->vol, ctx->t,
						     blk_lcns[k],
						     j - k + 1, true);
			k = j + 1;
		}
		if (err) {
			goto out;
		}
	}
	/* 8. The $IA $BITMAP bits for the new blocks: one record
	 * for all of them (a per-block record would leave all but
	 * one bit set on rollback — whole-value undos overwrite
	 * each other). Skipped when the bitmap went non-resident
	 * mid-transaction (round 96, G40c): step 0c staged its
	 * bytes (and its $Bitmap bit, in the conversion case). */
	if (!ia_bitmap_moved) {
		err = stage_ia_bitmap_bits(ctx, dir_ni, dir_mrec, new_vcns, n_new);
		if (err) {
			goto out;
		}
	}
	/* 6/9. The ancestor levels, bottom-up. Each split level
	 * stages its old half with a real undo (the snapshot
	 * bytes) and its new half with a Noop undo; then the grown
	 * top level, when it is an intermediate block, stages
	 * with a real undo. Last for each level, so the new block
	 * it points at already exists on replay. When the top
	 * split level's parent is the root there is no
	 * intermediate level to stage — the root staging (step 0)
	 * already covers it. */
	for (i = 1; i <= top_split; i++) {
		err = stage_index_block_bytes(ctx, attr_id, icx, ncl,
					      level_vcn[i],
					      level_blk[i],
					      (u16)level_used[i],
					      ctx->snap->snap_split_anc[i - 1],
					      (u16)level_snap[i],
					      blk_lcns);
		if (err) {
			goto out;
		}
		err = stage_index_block_bytes(
			ctx, attr_id, icx, ncl,
			new_vcns[level_new[i]],
			new_blks[level_new[i]],
			(u16)new_used[level_new[i]],
			NULL, 0, blk_lcns);
		if (err) {
			goto out;
		}
	}
	if (top_split + 1 < n_levels) {
		err = stage_index_block_bytes(ctx, attr_id, icx, ncl,
					      level_vcn[top_split + 1],
					      level_blk[top_split + 1],
					      (u16)level_used[top_split + 1],
					      ctx->snap->snap_split_anc[top_split],
					      (u16)level_snap[top_split + 1],
					      blk_lcns);
		if (err) {
			goto out;
		}
	}
	/* The LSN stamps (round 88, G33 (A)): every block this
	 * split touched, so the replay skips the records for a
	 * block that was already flushed with them applied. */
	record_stamp_ib(ctx, dir_ni->mft_no, old_vcn, icx->block_size);
	for (i = 0; i < (u16)n_new; i++)
		record_stamp_ib(ctx, dir_ni->mft_no, new_vcns[i],
				icx->block_size);
	for (i = 1; i <= top_split; i++)
		record_stamp_ib(ctx, dir_ni->mft_no, level_vcn[i],
				icx->block_size);
	if (top_split + 1 < n_levels)
		record_stamp_ib(ctx, dir_ni->mft_no,
				level_vcn[top_split + 1],
				icx->block_size);
	err = 0;
out:
	if (err == -ENOENT)
		ntfs_test_split_aborts++;
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	if (ia_ctx)
		ntfs_attr_put_search_ctx(ia_ctx);
	if (first_ctx)
		ntfs_attr_put_search_ctx(first_ctx);
	kfree(old_blk);
	for (i = 0; i < R145_MAX_NEW; i++)
		kfree(new_blks[i]);
	/* level_blk[0] is old_blk (freed above); free the live
	 * ancestor blocks 1..n_levels-1. Levels never read stay
	 * NULL. */
	for (i = 1; i < n_levels; i++)
		kfree(level_blk[i]);
	kfree(bmp_chg.live_bytes);
	kfree(bmp_chg.page_lcns);
	kfree(bmp_chg.list_page_lcns);
	return err;
}

/*
 * spill_list_diff_ia_bmp - validate the directory's $ATTRIBUTE_LIST
 * grew by exactly the spill's two entries (round 138).
 *
 * The spill adds $INDEX_ALLOCATION $I30 and $BITMAP $I30 to the
 * directory, both in the base record; the list is sorted by type,
 * so the two new entries sit together (in that order) and every
 * other entry is byte-identical. Any other change — an entry
 * modified in place (a mid-transaction relocation), an entry
 * removed, or a different pair added — aborts the staging.
 * Returns 0, or -ENOENT.
 */
static int spill_list_diff_ia_bmp(const u8 *snap, u32 snap_len,
				  const u8 *live, u32 live_len,
				  u64 dir_mft_no)
{
	u32 sp = 0, lp = 0;
	int nsnap = 0, nlive = 0, extra = 0;
	u16 slen, llen;
	static const u8 i30_name[8] = { 0x24, 0x00, 0x49, 0x00,
					0x33, 0x00, 0x30, 0x00 };

	/* Validate both lists and count their entries. */
	while (sp + 26 <= snap_len) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(snap + sp);

		slen = le16_to_cpu(e->length);
		if (slen < 26 || (slen & 7) || sp + slen > snap_len)
			return -ENOENT;
		nsnap++;
		sp += slen;
	}
	if (sp != snap_len)
		return -ENOENT;
	while (lp + 26 <= live_len) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(live + lp);

		llen = le16_to_cpu(e->length);
		if (llen < 26 || (llen & 7) || lp + llen > live_len)
			return -ENOENT;
		nlive++;
		lp += llen;
	}
	if (lp != live_len)
		return -ENOENT;
	if (nlive != nsnap + 2)
		return -ENOENT;
	/* Walk in lockstep; the two extra live entries must be the
	 * $IA then the $BITMAP, both $I30 in the base record. */
	sp = 0;
	lp = 0;
	while (sp < snap_len || lp < live_len) {
		const struct attr_list_entry *se = NULL, *le = NULL;

		if (sp < snap_len)
			se = (const struct attr_list_entry *)(snap + sp);
		if (lp < live_len)
			le = (const struct attr_list_entry *)(live + lp);
		if (se && le) {
			slen = le16_to_cpu(se->length);
			llen = le16_to_cpu(le->length);
			if (slen == llen &&
			    !memcmp(snap + sp, live + lp, slen)) {
				sp += slen;
				lp += llen;
				continue;
			}
		}
		/* Mismatch: the next live entries must be the two
		 * new ones, in type order, and then the lists must
		 * rejoin exactly. */
		if (extra != 0 || !le)
			return -ENOENT;
		llen = le16_to_cpu(le->length);
		if (le32_to_cpu(le->type) !=
			    le32_to_cpu(AT_INDEX_ALLOCATION) ||
		    le->name_length != 4 ||
		    (u32)le->name_offset + 8 > llen ||
		    memcmp(live + lp + le->name_offset, i30_name, 8) != 0 ||
		    le64_to_cpu(le->lowest_vcn) != 0 ||
		    MREF_LE(le->mft_reference) != dir_mft_no)
			return -ENOENT;
		lp += llen;
		if (lp + 26 > live_len)
			return -ENOENT;
		le = (const struct attr_list_entry *)(live + lp);
		llen = le16_to_cpu(le->length);
		if (le32_to_cpu(le->type) != le32_to_cpu(AT_BITMAP) ||
		    le->name_length != 4 ||
		    (u32)le->name_offset + 8 > llen ||
		    memcmp(live + lp + le->name_offset, i30_name, 8) != 0 ||
		    le64_to_cpu(le->lowest_vcn) != 0 ||
		    MREF_LE(le->mft_reference) != dir_mft_no)
			return -ENOENT;
		lp += llen;
		extra = 2;
	}
	if (extra != 2)
		return -ENOENT;
	return 0;
}

/*
 * Stage an index-allocation spill (round 63, F23): the create just
 * moved the parent's $INDEX_ROOT entries into a fresh
 * $INDEX_ALLOCATION block (block vcn 0). Stage, in order (see
 * docs/F23-SPILL-DESIGN.md): UpdateResidentValue on the whole
 * $INDEX_ROOT value (old = pre-spill snapshot, new = current),
 * CreateAttribute($INDEX_ALLOCATION), CreateAttribute($BITMAP $I30),
 * SetNewAttributeSizes + UpdateNonresidentValue on the directory's
 * $ATTRIBUTE_LIST value when it had one (round 138: the spill adds
 * the $IA + $BITMAP entries to the list, and without them the replay
 * restores the attributes but not the list), SetBits ($MFT:$BITMAP
 * for the IA $DATA's clusters), UpdateNonresidentValue carrying the
 * block's used portion (IB_INDEX_HEADER + index_length — including
 * the new entry, so the AddIndexEntryAllocation is subsumed and NOT
 * staged). @icx is the live lookup context: its block is the
 * deprotected in-memory block, its ia_ni the $INDEX_ALLOCATION
 * inode. The block's clusters are collected from the IA runs one
 * cluster at a time and SetBits per contiguous run. Returns -ENOENT
 * when the spill cannot be described; the caller then aborts and
 * proceeds unjournaled.
 */
static int stage_index_spill(struct ntfs_index_stage_ctx *ctx,
			     struct ntfs_inode *dir_ni,
			     const struct mft_record *dir_mrec,
			     struct ntfs_index_context *icx)
{
	const struct attr_record *a, *ia;
	const struct mft_record *ia_mrec = NULL, *bmp_mrec = NULL;
	struct ntfs_attr_search_ctx *ia_ctx = NULL, *root_ctx = NULL,
				      *bmp_ctx = NULL;
	u64 ia_mft_no = 0, root_mft_no = 0, bmp_mft_no = 0;
	u16 ia_off = 0;
	const u8 *value;
	u32 vlen, used;
	u64 vcn, page_lcn, blk_lcns[16];
	u16 cluster_off, attr_off = 0, ncl, i;
	u32 attr_id;
	u8 *blk;
	int err;

	if (!ctx->snap->snap_root_ok || !ctx->snap->snap_root || !ctx->snap->snap_root_len)
		return -ENOENT;
	/* The block, used portion only: the index header starts at
	 * offsetof(struct index_block, index) and index_length is
	 * measured from there. The tail past the used portion is zeros
	 * in the live block (kvzalloc) and stays zeros on replay. */
	used = (u32)offsetof(struct index_block, index) +
		le32_to_cpu(icx->ib->index.index_length);
	if (le32_to_cpu(icx->ib->magic) != LFS_MAGIC_INDX ||
	    used > (u32)icx->block_size ||
	    le32_to_cpu(icx->ib->index.index_length) <
	    le32_to_cpu(icx->ib->index.entries_offset))
		return -ENOENT;
	ncl = (u16)(icx->block_size >> ctx->vol->cluster_size_bits);
	if (!ncl || ncl > 16)
		return -ENOENT;
	blk = kmalloc(used, GFP_NOFS);
	if (!blk)
		return -ENOMEM;
	memcpy(blk, icx->ib, used);
	/* One LCN per cluster of the block, via the IA runs. */
	for (i = 0; i < ncl; i++) {
		err = attr_coords(ctx->vol, icx->ia_ni,
				  (u64)i * ctx->vol->cluster_size,
				  &vcn, &cluster_off, &blk_lcns[i]);
		if (err) {
			kfree(blk);
			return err;
		}
	}
	/* The IA $DATA must be exactly this block: it was created empty
	 * and grew by the spill write alone. Anything else means the
	 * bitmap range below would under-describe the allocation.
	 * Resolve the IA through the $ATTRIBUTE_LIST (round 138):
	 * a fresh spill's single segment is usually in the base
	 * record, but the $IA may live in an extent record — and
	 * the CreateAttribute staging below must target that
	 * record, so the context is kept until then. */
	{
		int ierr = resolve_index_allocation(dir_ni, dir_mrec, &ia,
						    &ia_off, &ia_mft_no,
						    &ia_ctx);

		if (ierr) {
			kfree(blk);
			return -ENOENT;
		}
	}
	if (!ia || !ia->non_resident ||
	    le64_to_cpu(ia->data.non_resident.allocated_size) !=
	    (u64)ncl * ctx->vol->cluster_size) {
		if (ia_ctx)
			ntfs_attr_put_search_ctx(ia_ctx);
		kfree(blk);
		return -ENOENT;
	}
	ia_mrec = ia_ctx ? ia_ctx->mrec : dir_mrec;
	/* Open the directory's $INDEX_ALLOCATION in the writer, so the
	 * staged block record has a target the replay can resolve. */
	err = ntfs_log_writer_open_attr(ctx->vol->log_writer,
					AT_INDEX_ALLOCATION,
					dir_ni->mft_no,
					le16_to_cpu(dir_mrec->sequence_number),
					I30, 4, &attr_id);
	if (err) {
		if (ia_ctx)
			ntfs_attr_put_search_ctx(ia_ctx);
		kfree(blk);
		return err;
	}
	/* The replay's attr handler reads max(dlen, bytes_per_index)
	 * and re-protects that many bytes with the update sequence
	 * array; the USA spans the whole block, so without this the
	 * block record replays with only dlen bytes and the replay
	 * refuses ("cannot re-protect index block"). The field is a
	 * property of the attribute, so it stays set on the shared
	 * oatbl entry for later Adds. A setter failure means the
	 * spill cannot be described correctly: -ENOENT, so the
	 * caller aborts to unjournaled rather than staging a record
	 * replay would refuse. */
	err = ntfs_log_writer_set_bytes_per_index(ctx->vol->log_writer,
						  attr_id,
						  (u32)icx->block_size);
	if (err) {
		if (ia_ctx)
			ntfs_attr_put_search_ctx(ia_ctx);
		kfree(blk);
		return -ENOENT;
	}
	/* The whole $INDEX_ROOT value: old from the pre-spill snapshot,
	 * new from the live record. The root shrank, so the replay's
	 * resize path handles it — and this record must come first: the
	 * IA attr's roff in the post-spill record lies inside the old
	 * larger root. */
	/* Resolve the root through the $ATTRIBUTE_LIST (round 138):
	 * it may live in an extent record, in which case the
	 * UpdateResidentValue below must target that record. If
	 * the root moved to a different record mid-transaction
	 * (the D14 residual — the snapshot saw it in the base and
	 * the spill moved it out), the staged record cannot
	 * describe the move: abort, and the create proceeds
	 * unjournaled, as the split path does when its first
	 * segment moves. */
	{
		int rerr = resolve_index_root(dir_ni, dir_mrec, &a,
					      &attr_off, &root_mft_no,
					      &root_ctx);

		if (rerr) {
			if (ia_ctx)
				ntfs_attr_put_search_ctx(ia_ctx);
			kfree(blk);
			return -ENOENT;
		}
	}
	if (!a || a->non_resident) {
		if (root_ctx)
			ntfs_attr_put_search_ctx(root_ctx);
		if (ia_ctx)
			ntfs_attr_put_search_ctx(ia_ctx);
		kfree(blk);
		return -ENOENT;
	}
	if (root_mft_no != ctx->snap->snap_root_mft_no) {
		if (root_ctx)
			ntfs_attr_put_search_ctx(root_ctx);
		if (ia_ctx)
			ntfs_attr_put_search_ctx(ia_ctx);
		kfree(blk);
		return -ENOENT;
	}
	value = (const u8 *)a +
		le16_to_cpu(a->data.resident.value_offset);
	vlen = le32_to_cpu(a->data.resident.value_length);
	if (!vlen) {
		if (root_ctx)
			ntfs_attr_put_search_ctx(root_ctx);
		if (ia_ctx)
			ntfs_attr_put_search_ctx(ia_ctx);
		kfree(blk);
		return -ENOENT;
	}
	err = mft_coords(ctx->vol, root_mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (!err)
		err = ntfs_log_txn_update_resident(
			ctx->t, ctx->vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			attr_off,
			le16_to_cpu(a->data.resident.value_offset),
			value, (u16)vlen,
			ctx->snap->snap_root, (u16)ctx->snap->snap_root_len);
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	if (err) {
		if (ia_ctx)
			ntfs_attr_put_search_ctx(ia_ctx);
		kfree(blk);
		return err;
	}
	/* The two new attributes, final bytes — each staged against
	 * the record holding it (round 138): the $IA and its $BITMAP
	 * may live in different records (the $BITMAP is resolved
	 * separately; it may sit in a record of its own). */
	err = stage_create_attr_at(ctx->t, ctx->vol, ia_mft_no, ia_mrec,
				   AT_INDEX_ALLOCATION, I30, 4, false);
	if (ia_ctx)
		ntfs_attr_put_search_ctx(ia_ctx);
	if (err) {
		kfree(blk);
		return err;
	}
	{
		const struct attr_record *bmp = NULL;
		u16 bmp_off = 0;
		int berr = resolve_index_bitmap(dir_ni, dir_mrec, &bmp,
						&bmp_off, &bmp_mft_no,
						&bmp_ctx);

		if (berr) {
			kfree(blk);
			return -ENOENT;
		}
		bmp_mrec = bmp_ctx ? bmp_ctx->mrec : dir_mrec;
		err = stage_create_attr_at(ctx->t, ctx->vol, bmp_mft_no,
					   bmp_mrec, AT_BITMAP, I30, 4,
					   false);
		if (bmp_ctx)
			ntfs_attr_put_search_ctx(bmp_ctx);
	}
	if (err) {
		kfree(blk);
		return err;
	}
	/* The directory's $ATTRIBUTE_LIST gained the $IA + $BITMAP
	 * entries (round 138): stage the value change with a real
	 * undo (old = snapshot bytes, new = live bytes), plus the
	 * list attribute's sizes — the CreateAttributes above do
	 * not touch them, and without the sizes the replayed list
	 * attr still says the old data_size, truncating the two
	 * new entries. No list at snapshot: nothing to do (the
	 * attributes are found by scanning the base record). A
	 * resident list at snapshot: abort — the value update
	 * cannot be staged as a cluster write (follow-up). The
	 * list predates the transaction, so its cluster's $Bitmap
	 * bit is NOT staged. */
	if (ctx->snap->snap_spill_list_present) {
		const struct attr_record *a_list = NULL;
		u16 list_off = 0;
		u16 list_ncl = 0;
		u64 *list_page_lcns = NULL;
		u32 list_attr_id = 0;
		u64 live_alloc, live_data, live_init;

		if (!ctx->snap->snap_spill_list_nonresident ||
		    !ctx->snap->snap_spill_dir_list ||
		    !ctx->snap->snap_spill_dir_list_len ||
		    !NInoAttrList(dir_ni) || !dir_ni->attr_list ||
		    dir_ni->attr_list_size < 26 ||
		    dir_ni->attr_list_size > 0xffff ||
		    ctx->snap->snap_spill_dir_list_len > 0xffff) {
			kfree(blk);
			return -ENOENT;
		}
		if (spill_list_diff_ia_bmp(ctx->snap->snap_spill_dir_list,
					   ctx->snap->snap_spill_dir_list_len,
					   dir_ni->attr_list,
					   dir_ni->attr_list_size,
					   dir_ni->mft_no)) {
			kfree(blk);
			return -ENOENT;
		}
		a_list = find_attr(dir_mrec, AT_ATTRIBUTE_LIST, NULL, 0,
				   &list_off);
		if (!a_list || !a_list->non_resident ||
		    le64_to_cpu(a_list->data.non_resident.data_size) !=
		    dir_ni->attr_list_size) {
			kfree(blk);
			return -ENOENT;
		}
		live_alloc = le64_to_cpu(
			a_list->data.non_resident.allocated_size);
		live_data = le64_to_cpu(
			a_list->data.non_resident.data_size);
		live_init = le64_to_cpu(
			a_list->data.non_resident.initialized_size);
		/* The value must still fit the snapshot's clusters
		 * (no realloc): the live size fits the snapshot
		 * allocation, and the allocation did not change. */
		if (live_data > ctx->snap->snap_spill_list_alloc ||
		    live_alloc != ctx->snap->snap_spill_list_alloc) {
			kfree(blk);
			return -ENOENT;
		}
		list_ncl = (u16)((live_data +
				  (u64)ctx->vol->cluster_size - 1) >>
				 ctx->vol->cluster_size_bits);
		if (!list_ncl || list_ncl > 64) {
			kfree(blk);
			return -ENOENT;
		}
		{
			struct runlist_element *rl = NULL;
			size_t count = 0;
			u16 k;

			rl = ntfs_mapping_pairs_decompress(
				ctx->vol, a_list, NULL, &count);
			if (IS_ERR(rl)) {
				kfree(blk);
				return -ENOENT;
			}
			list_page_lcns = kmalloc_array(
				list_ncl, sizeof(*list_page_lcns),
				GFP_NOFS);
			if (!list_page_lcns) {
				kfree(rl);
				kfree(blk);
				return -ENOENT;
			}
			for (k = 0; k < list_ncl; k++) {
				s64 lcn = ntfs_rl_vcn_to_lcn(rl, (s64)k);

				if (lcn < 0) {
					kfree(rl);
					kfree(list_page_lcns);
					kfree(blk);
					return -ENOENT;
				}
				list_page_lcns[k] = (u64)lcn;
			}
			kfree(rl);
		}
		/* The sizes first, so the value record below lands
		 * under the new data_size on replay; the undo's
		 * shorter old value is bounded by the restored
		 * header on rollback. */
		err = mft_coords(ctx->vol, dir_ni->mft_no, &vcn,
				 &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_set_attr_sizes(
				ctx->t, ctx->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn, list_off,
				live_alloc, live_init, live_data, 0,
				ctx->snap->snap_spill_list_alloc,
				ctx->snap->snap_spill_list_init,
				ctx->snap->snap_spill_list_data, 0);
		if (err) {
			kfree(list_page_lcns);
			kfree(blk);
			return -ENOENT;
		}
		err = ntfs_log_writer_open_attr(
			ctx->vol->log_writer, AT_ATTRIBUTE_LIST,
			dir_ni->mft_no,
			le16_to_cpu(dir_mrec->sequence_number),
			NULL, 0, &list_attr_id);
		if (err) {
			kfree(list_page_lcns);
			kfree(blk);
			return -ENOENT;
		}
		err = ntfs_log_txn_update_nonresident_undo(
			ctx->t, list_attr_id, 0, 0,
			list_page_lcns, list_ncl,
			0, 0,
			dir_ni->attr_list,
			(u16)dir_ni->attr_list_size,
			ctx->snap->snap_spill_dir_list,
			(u16)ctx->snap->snap_spill_dir_list_len);
		kfree(list_page_lcns);
		if (err) {
			kfree(blk);
			return -ENOENT;
		}
	}
	/* The IA $DATA's clusters, newly allocated: the IA attr was
	 * empty before, so all its runs are new. SetBits each
	 * contiguous run of the block's clusters. */
	for (i = 0; i < ncl && !err;) {
		u16 j = i;

		while (j + 1 < ncl && blk_lcns[j + 1] == blk_lcns[j] + 1)
			j++;
		err = stage_bitmap_range_txn(ctx->vol, ctx->t, blk_lcns[i],
					     j - i + 1, true);
		i = j + 1;
	}
	if (err) {
		kfree(blk);
		return err;
	}
	/* The block itself, at vcn 0, offset 0. Undo is Noop — the
	 * pre-image was written before staging and is unrecoverable,
	 * and irrelevant: the paired SetBits undo + CreateAttribute
	 * undos free the clusters. */
	err = ntfs_log_txn_update_nonresident(ctx->t, attr_id,
					      0, 0, blk_lcns, ncl,
					      0, 0, blk, (u16)used);
	kfree(blk);
	return err;
}


/*
 * Stage $Bitmap SetBits for the clusters one $MFT attribute
 * (@type, $DATA or $BITMAP) gained since the snapshot. The $MFT
 * extension allocates clusters — the allocator marks them in
 * $Bitmap, in the page cache — but the journal records only the
 * attribute's pairs/sizes, so a crash before $Bitmap is flushed
 * replays an extended $MFT onto a $Bitmap that still marks those
 * clusters free, and ntfsck flags the mismatch (round 53,
 * leg C). Staging the SetBits here makes the replay apply it with
 * the transaction, so $MFT and $Bitmap agree whatever instant the
 * crash hits. A no-op when the attribute did not extend (no run
 * reaches past the snapshot's cluster count). The extension is an
 * append by allocation, never a hole, so the new clusters are
 * exactly the runs at or past the snapshot's cluster count.
 * Every live segment is scanned (round 55): past the first $MFT
 * extent the new clusters may be in a later segment's pairs. The
 * run VCNs decompress to absolute values (each segment's pairs
 * start at its lowest_vcn), so the comparison against the
 * snapshot's cluster count is unchanged per segment.
 * Round 229, design §10: the $DATA form is the original (the
 * create class's call); the $BITMAP form stages the volume-
 * $Bitmap bits for $MFT:$BITMAP's own new clusters, which the
 * pairs staging alone does not cover — without it, a crash after
 * commit replays the bitmap's new pairs onto $Bitmap bits still
 * clear (the same leg-C class for the bitmap's own clusters).
 */
static int stage_mft_extension_bitmap_for(struct ntfs_journal_txn *t,
					  __le32 type,
					  const struct mft_attr_snapshot *snaps,
					  int n_snaps)
{
	u64 mrefs[NTFS_JOURNAL_MAX_MFT_SEGS];
	u64 lowest_vcns[NTFS_JOURNAL_MAX_MFT_SEGS];
	u64 old_clusters;
	int n_live, i, err = 0;

	if (n_snaps < 1)
		return -ENOENT;
	n_live = resolve_mft_attr_segs(t->vol, type, NULL, 0, mrefs,
				       lowest_vcns, NTFS_JOURNAL_MAX_MFT_SEGS);
	if (n_live <= 0)
		return n_live ? n_live : -ENOENT;
	/* One trailing segment appended since begin is allowed
	 * (round 188, phase 1): create_mft_sizes staged it as a
	 * whole-record Initialize before the list conversion
	 * (stage_mft_new_data_segment), so the shape is already
	 * pinned — the extra segment has no snapshot, and all of
	 * its runs are new (its lowest VCN is the old end VCN). */
	if (n_live != n_snaps && n_live != n_snaps + 1)
		return -ENOENT;
	old_clusters = snaps[0].alloc >> t->vol->cluster_size_bits;
	for (i = 0; i < n_live && !err; i++) {
		struct ntfs_inode *ni = NULL;
		struct mft_record *m;
		const struct attr_record *a;
		struct runlist_element *rl = NULL;
		size_t count = 0, j;
		u16 off = 0;

		/* Round 292: a segment the repack moved to the
		 * eviction extent is the same segment at a new
		 * record; its runs are still scanned for new
		 * clusters (the $BITMAP form after a double
		 * boundary). Any other move aborts. */
		if (i < n_snaps &&
		    ((MREF(mrefs[i]) != snaps[i].mft_no &&
		      MREF(mrefs[i]) != t->mft_repack_extent) ||
		     lowest_vcns[i] != snaps[i].lowest_vcn))
			return -ENOENT;
		m = map_mft_seg_record(t->vol, mrefs[i], &ni);
		if (IS_ERR(m))
			return PTR_ERR(m);
		a = find_attr(m, type, NULL, 0, &off);
		if (!a || !a->non_resident) {
			unmap_mft_seg_record(t->vol, mrefs[i], ni);
			return -ENOENT;
		}
		rl = ntfs_mapping_pairs_decompress(t->vol, a, NULL, &count);
		unmap_mft_seg_record(t->vol, mrefs[i], ni);
		if (IS_ERR(rl))
			return PTR_ERR(rl);
		for (j = 0; j < count && !err; j++) {
			s64 vcn = rl[j].vcn, lcn = rl[j].lcn, len = rl[j].length;
			s64 new_start, new_len;

			if (lcn < 0 || len <= 0)
				continue;	/* hole or terminator */
			if (vcn + len <= (s64)old_clusters)
				continue;	/* entirely pre-extension */
			new_start = vcn < (s64)old_clusters ? (s64)old_clusters : vcn;
			new_len = vcn + len - new_start;
			err = stage_bitmap_range_txn(t->vol, t->t,
						     (u64)(lcn + (new_start - vcn)),
						     (u64)new_len, true);
		}
		kfree(rl);
	}
	return err;
}

/* The $DATA form (the create class's call): the volume-$Bitmap
 * SetBits for $MFT:$DATA's new clusters, against the
 * transaction's own $DATA snapshot. */
static int stage_mft_extension_bitmap(struct ntfs_journal_txn *t)
{
	return stage_mft_extension_bitmap_for(t, AT_DATA, t->snap_data,
					      t->n_data);
}

/*
 * Stage the $MFT $ATTRIBUTE_LIST's non-resident value update
 * (design D4 tail, round 184): first-diff tail, backed off and
 * sector-aligned down, with a real undo (the old bytes from the
 * snapshot). Shared by the non-resident growth branch (D4) and
 * the resident -> non-resident conversion branch (round 184):
 * both have the live list in mft_ni->attr_list and the old bytes
 * in snap_list.val, and both need the new entry bytes written to
 * the clusters the live pairs cover. Record 0 must be unmapped
 * on entry (the helper maps it itself to read the live pairs).
 * Returns 0, or -EAGAIN when the update cannot be staged.
 */
static int stage_mft_list_value(struct ntfs_journal_txn *t)
{
	struct ntfs_volume *vol = t->vol;
	struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
	struct mft_record *m = NULL;
	struct ntfs_inode *ni = NULL;
	const struct attr_record *a;
	u16 off = 0;
	u32 live_len, snap_len, first_diff, start;
	u32 new_len, old_len;
	u64 first_vcn, last_vcn, ncl, i;
	u16 cluster_off;
	u32 attr_id;
	u64 *page_lcns = NULL;
	struct runlist_element *rl = NULL;
	size_t count = 0;
	int err;

	if (!mft_ni->attr_list || mft_ni->attr_list_size < 26 ||
	    !t->snap_list.val || !t->snap_list.val_len)
		return -EAGAIN;
	live_len = mft_ni->attr_list_size;
	snap_len = t->snap_list.val_len;
	first_diff = 0;
	while (first_diff < live_len && first_diff < snap_len &&
	       mft_ni->attr_list[first_diff] ==
		       t->snap_list.val[first_diff])
		first_diff++;
	if (first_diff == live_len && first_diff == snap_len)
		return 0;
	/* Back off, then sector-align down: the payloads
	 * include the identical prefix bytes, both stay
	 * non-empty, and the replay's read ends exactly at
	 * the new data end. */
	if (first_diff >= live_len || first_diff >= snap_len)
		first_diff--;
	start = first_diff & ~511u;
	new_len = live_len - start;
	old_len = snap_len - start;
	if (new_len > 0xffff || old_len > 0xffff)
		return -EAGAIN;
	first_vcn = start >> vol->cluster_size_bits;
	last_vcn = (live_len - 1) >> vol->cluster_size_bits;
	ncl = last_vcn - first_vcn + 1;
	if (ncl > 64)
		return -EAGAIN;
	cluster_off = (u16)((start & vol->cluster_size_mask) >> 9);
	/* The clusters covering the tail, from the live
	 * pairs (authoritative — the record's own bytes,
	 * not a possibly stale attribute-inode runlist). */
	m = map_mft_seg_record(vol, 0, &ni);
	if (IS_ERR(m))
		return -EAGAIN;
	a = find_attr(m, AT_ATTRIBUTE_LIST, NULL, 0, &off);
	if (!a || !a->non_resident) {
		unmap_mft_seg_record(vol, 0, ni);
		return -EAGAIN;
	}
	rl = ntfs_mapping_pairs_decompress(vol, a, NULL, &count);
	unmap_mft_seg_record(vol, 0, ni);
	if (IS_ERR(rl))
		return -EAGAIN;
	page_lcns = kmalloc_array(ncl, sizeof(*page_lcns),
				  GFP_NOFS);
	if (!page_lcns) {
		kfree(rl);
		return -EAGAIN;
	}
	for (i = 0; i < ncl; i++) {
		s64 lcn = ntfs_rl_vcn_to_lcn(rl,
					(s64)(first_vcn + i));

		/* Any negative lcn (hole, delalloc, not
		 * mapped) means the tail is not on disk
		 * where the pairs say it is. */
		if (lcn < 0) {
			kfree(page_lcns);
			kfree(rl);
			return -EAGAIN;
		}
		page_lcns[i] = (u64)lcn;
	}
	/* Round 188: the volume-$Bitmap bits for the list's data
	 * clusters. The list went non-resident (or grew) in this
	 * transaction, and its clusters were allocated live — but
	 * nothing journals their volume bits, so after a crash and
	 * replay ntfsck reports Inode(6:80) (measured on the
	 * conversion sweep's cuts 47-50: the list's 32 clusters at
	 * lcn 1134..1197). Stage SetBits for the clusters beyond
	 * the snapshot's end, the same VCN rule
	 * stage_mft_extension_bitmap uses for $DATA: the snapshot
	 * list was resident (old end 0) in the conversion case, so
	 * every live cluster is new; in the growth case only the
	 * appended tail is. The list only grows by appending, so
	 * the VCN rule holds; a repack would need the same
	 * exclusion the extension bitmap applies. */
	{
		u64 list_old_clusters = 0;
		size_t j;
		int berr = 0;

		if (t->snap_list.non_resident) {
			if (t->snap_list.n_segs != 1) {
				kfree(page_lcns);
				kfree(rl);
				return -EAGAIN;
			}
			list_old_clusters =
				t->snap_list.segs[0].alloc >>
				vol->cluster_size_bits;
		}
		for (j = 0; j < count && !berr; j++) {
			s64 vcn = rl[j].vcn, lcn = rl[j].lcn;
			s64 len = rl[j].length, new_start, new_len;

			if (lcn < 0 || len <= 0)
				continue;	/* hole or terminator */
			if (vcn + len <= (s64)list_old_clusters)
				continue;	/* entirely pre-growth */
			new_start = vcn < (s64)list_old_clusters ?
				(s64)list_old_clusters : vcn;
			new_len = vcn + len - new_start;
			berr = stage_bitmap_range_txn(
				vol, t->t,
				(u64)(lcn + (new_start - vcn)),
				(u64)new_len, true);
		}
		if (berr) {
			kfree(page_lcns);
			kfree(rl);
			return -EAGAIN;
		}
	}
	kfree(rl);
	/* Open the list in the writer, so the staged value
	 * record has a target the replay can resolve. */
	err = ntfs_log_writer_open_attr(vol->log_writer,
					AT_ATTRIBUTE_LIST,
					0, t->snap_list.seq,
					NULL, 0, &attr_id);
	if (!err)
		err = ntfs_log_txn_update_nonresident_undo(
			t->t, attr_id, first_vcn, cluster_off,
			page_lcns, (u16)ncl, 0, 0,
			mft_ni->attr_list + start, (u16)new_len,
			t->snap_list.val + start, (u16)old_len);
	kfree(page_lcns);
	return err ? -EAGAIN : 0;
}

/*
 * Stage $MFT's $ATTRIBUTE_LIST growth (round 67, F27): the create
 * just grew the list (a new $MFT extent), and the growth must be in
 * the log before the $DATA/$BITMAP records that depend on the new
 * layout. Returns 0 (staged, or nothing changed — list_len_delta
 * set either way) or -EAGAIN (the list changed but cannot be
 * described: an unstageable form change, inconsistent snapshot,
 * segments over the cap — the caller aborts to unjournaled AND
 * syncs the new layout to disk, D7). The three forms
 * (docs/F27-LIST-GROWTH-DESIGN.md): creation -> CreateAttribute;
 * resident growth -> UpdateResidentValue (first-diff tail);
 * non-resident growth -> pairs + sizes via stage_mft_attr, then
 * UpdateNonresidentValue with a real undo; resident ->
 * non-resident conversion (round 184) -> DeleteAttribute +
 * CreateAttribute + the value update. The value update's tail is
 * sector-aligned down, so the replay's read ends exactly at the
 * new data end and never over-reads past the allocated clusters
 * (the handler reads dlen + roff bytes from a sector-aligned vbo).
 */
static int stage_mft_attr_list(struct ntfs_journal_txn *t)
{
	struct ntfs_volume *vol = t->vol;
	struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
	struct mft_record *m = NULL;
	struct ntfs_inode *ni = NULL;
	const struct attr_record *a;
	u16 off = 0;
	int err;

	t->list_len_delta = 0;
	m = map_mft_seg_record(vol, 0, &ni);
	if (IS_ERR(m)) {
		return -EAGAIN;
	}
	a = find_attr(m, AT_ATTRIBUTE_LIST, NULL, 0, &off);
	if (!a && !t->snap_list.present) {
		/* No list before, no list now: nothing to stage. */
		unmap_mft_seg_record(vol, 0, ni);
		return 0;
	}
	if (!a || !t->snap_list.present) {
		/* Creation (no list at begin, one now) is staged as
		 * CreateAttribute; a list that vanished cannot happen
		 * (lists never shrink to nothing) and is -EAGAIN. */
		if (!a) {
			unmap_mft_seg_record(vol, 0, ni);
			return -EAGAIN;
		}
		err = stage_create_attr(t->t, vol, mft_ni, m,
					AT_ATTRIBUTE_LIST, NULL, 0, false);
		if (!err)
			t->list_len_delta = (int)le32_to_cpu(a->length);
		unmap_mft_seg_record(vol, 0, ni);
		return err ? -EAGAIN : 0;
	}
	/* A list existed at begin and one lives now. */
	if (le16_to_cpu(m->sequence_number) != t->snap_list.seq ||
	    off != t->snap_list.attr_off) {
		/* Record 0 was replaced, or the list itself moved
		 * (only $SI sits before it, and it never moves):
		 * the snapshot no longer describes this record. */
		unmap_mft_seg_record(vol, 0, ni);
		return -EAGAIN;
	}
	if (!t->snap_list.non_resident && !a->non_resident) {
		/* Resident growth: UpdateResidentValue, first-diff
		 * tail (design D2). */
		u16 voff = le16_to_cpu(a->data.resident.value_offset);
		u32 vlen = le32_to_cpu(a->data.resident.value_length);
		u32 first_diff, new_len, old_len;
		u64 vcn, page_lcn;
		u16 cluster_off;

		if (voff + vlen > le32_to_cpu(a->length) || !vlen ||
		    !t->snap_list.val_len) {
			unmap_mft_seg_record(vol, 0, ni);
			return -EAGAIN;
		}
		first_diff = 0;
		while (first_diff < vlen &&
		       first_diff < t->snap_list.val_len &&
		       ((const u8 *)a)[voff + first_diff] ==
			       t->snap_list.val[first_diff])
			first_diff++;
		if (first_diff == vlen &&
		    first_diff == t->snap_list.val_len) {
			/* Unchanged. */
			unmap_mft_seg_record(vol, 0, ni);
			return 0;
		}
		/* Back off one byte when one value is a strict prefix
		 * of the other, so both payloads are non-empty (the
		 * writer rejects a zero length) and the redo/undo
		 * lengths differ (so the replay takes the grow/shrink
		 * path, not the same-length path that refuses growth). */
		if (first_diff >= vlen || first_diff >= t->snap_list.val_len)
			first_diff--;
		new_len = vlen - first_diff;
		old_len = t->snap_list.val_len - first_diff;
		err = mft_coords(vol, 0, &vcn, &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_update_resident(
				t->t, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				off,
				voff + (u16)first_diff,
				(const u8 *)a + voff + first_diff,
				(u16)new_len,
				t->snap_list.val + first_diff,
				(u16)old_len);
		if (!err) {
			t->list_len_delta =
				(int)le32_to_cpu(a->length) -
				(int)t->snap_list.attr_len;
			/* Round 184: keep the grown resident bytes —
			 * a conversion later in this transaction needs
			 * them as its DeleteAttribute undo payload
			 * (the snapshot bytes alone would leave an
			 * earlier growth record's undo without a
			 * layout to apply to). A kmalloc failure here
			 * aborts the transaction (the staged growth
			 * is discarded with it) rather than staging
			 * a conversion against the wrong bytes. */
			kfree(t->snap_list.grown_attr);
			t->snap_list.grown_attr = NULL;
			t->snap_list.grown_attr_len = 0;
			t->snap_list.grown_attr = kmalloc(
				le32_to_cpu(a->length), GFP_NOFS);
			if (!t->snap_list.grown_attr) {
				err = -ENOMEM;
			} else {
				memcpy(t->snap_list.grown_attr, a,
				       le32_to_cpu(a->length));
				t->snap_list.grown_attr_len =
					le32_to_cpu(a->length);
			}
		}
		unmap_mft_seg_record(vol, 0, ni);
		return err ? -EAGAIN : 0;
	}
	if (t->snap_list.non_resident && a->non_resident) {
		/* Non-resident growth: pairs + sizes first, then the
		 * value update (design D4). Pairs must precede the
		 * value at replay: the new entry bytes may sit in
		 * newly allocated clusters the old runs do not cover.
		 * The list's own staging takes delta 0 (its roff does
		 * not move); the $DATA/$BITMAP staging below uses the
		 * delta computed here. Record 0 must be unmapped
		 * before the segment staging (it maps records itself),
		 * and the segment is staged directly: the list does
		 * not list itself, so stage_mft_attr (which re-resolves
		 * segments through the list) finds no segment for it. */
		u32 live_attr_len = le32_to_cpu(a->length);

		if (!mft_ni->attr_list || mft_ni->attr_list_size < 26 ||
		    !t->snap_list.val || !t->snap_list.val_len) {
			unmap_mft_seg_record(vol, 0, ni);
			return -EAGAIN;
		}
		unmap_mft_seg_record(vol, 0, ni);
		m = NULL;
		err = stage_mft_attr_seg(t, AT_ATTRIBUTE_LIST,
				       &t->snap_list.segs[0], 0, 0);
		if (err) {
			return -EAGAIN;
		}
		t->list_len_delta = (int)live_attr_len -
				    (int)t->snap_list.attr_len;
		return stage_mft_list_value(t);
	}
	if (!t->snap_list.non_resident && a->non_resident) {
		/* Resident -> non-resident conversion (round 184):
		 * DeleteAttribute of the resident list (undo = the
		 * pre-conversion resident bytes) + CreateAttribute
		 * of the live non-resident list + the value update.
		 * The Delete's undo must restore the bytes as of
		 * just before the conversion: the grown bytes when
		 * a resident growth was staged earlier in this
		 * transaction, else the snapshot bytes. A growth
		 * record's sizes undo needs the grown layout, so
		 * the snapshot bytes alone would make it refuse
		 * (the sizes handler requires the attribute at
		 * its roff). */
		const u8 *undo_attr;
		u32 undo_attr_len;
		u32 live_attr_len = le32_to_cpu(a->length);
		u64 vcn, page_lcn;
		u16 cluster_off;

		if (!mft_ni->attr_list || mft_ni->attr_list_size < 26 ||
		    !t->snap_list.val || !t->snap_list.val_len ||
		    mft_ni->attr_list_size <= t->snap_list.val_len) {
			unmap_mft_seg_record(vol, 0, ni);
			return -EAGAIN;
		}
		if (t->snap_list.grown_attr) {
			undo_attr = t->snap_list.grown_attr;
			undo_attr_len = t->snap_list.grown_attr_len;
		} else {
			undo_attr = t->snap_list.attr;
			undo_attr_len = t->snap_list.attr_len;
		}
		if (!undo_attr || !undo_attr_len ||
		    ((const struct attr_record *)undo_attr)->type !=
			    AT_ATTRIBUTE_LIST ||
		    ((const struct attr_record *)undo_attr)->non_resident ||
		    ((const struct attr_record *)undo_attr)->data.resident.flags &
			    RESIDENT_ATTR_IS_INDEXED) {
			/* No pre-conversion bytes, or the resident
			 * list is indexed (its Delete would drop the
			 * index link count): fall back to abort +
			 * sync (D7). */
			ntfs_test_split_aborts_list_form++;
			unmap_mft_seg_record(vol, 0, ni);
			return -EAGAIN;
		}
		err = mft_coords(vol, 0, &vcn, &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_delete_attr(
				t->t, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				t->snap_list.attr_off,
				undo_attr, undo_attr_len);
		if (!err)
			err = stage_create_attr_at(t->t, vol, 0, m,
						   AT_ATTRIBUTE_LIST, NULL,
						   0, false);
		if (err) {
			unmap_mft_seg_record(vol, 0, ni);
			return -EAGAIN;
		}
		t->list_len_delta = (int)live_attr_len -
				    (int)t->snap_list.attr_len;
		unmap_mft_seg_record(vol, 0, ni);
		m = NULL;
		return stage_mft_list_value(t);
	}
	/* Form change (non-resident -> resident, which never
	 * happens — lists only grow): abort + sync (D7). Round
	 * 184 counts it (test hook): the reserve/repack tests
	 * bracket the counter and assert the delta is 0 once
	 * the conversion stages. */
	ntfs_test_split_aborts_list_form++;
	unmap_mft_seg_record(vol, 0, ni);
	return -EAGAIN;
}

/* Force $MFT's new $ATTRIBUTE_LIST layout to disk (round 67, F27,
 * D7): the list data pages first, then record 0 (both copies —
 * write_mft_record_nolock syncs the mirror too), then the block
 * device. Runs AFTER the transaction is aborted (the WAL gate in
 * __ntfs_write_inode refuses writes while a transaction is open),
 * and only on the -EAGAIN path, where the list changed but could
 * not be journaled — without this, later transactions would stage
 * records against a layout that is neither on disk nor in the log.
 * Best-effort: a failure is logged by the write path and the
 * create still proceeds (the volume is dirty-flagged, so a crash
 * is detected, and the next sync retries the writeback). Data
 * first, record second: a crash after the data lands but before
 * the record leaves the old layout on disk, which is
 * self-consistent; the reverse order would leave record 0
 * pointing at stale list clusters. Follows the ntfs_vfs_fsync
 * idiom (filemap_write_and_wait on the attribute inode's mapping,
 * write_inode_now on the base inode, sync_blockdev).
 *
 * Round 197 (writer-ordering step 1): the bitmaps are flushed
 * after the layout, before the final sync_blockdev, so a crash
 * after the layout lands cannot leave referenced allocations
 * with clear bits (the round-192 mirror-image under-claim —
 * measured on the live head in step 0: the begin-sync landed a
 * layout covering record 9164 while its $MFT:$BITMAP bit was
 * still clear on disk, and ntfsck flagged the volume $Bitmap
 * afterwards). Uses the ntfs_setxattr_force_write_extent idiom
 * (write_inode_now on mftbmp, then lcnbmp under lcnbmp_lock);
 * the helper already does this after the records, so the
 * begin-syncs are the remaining gap. Best-effort like the rest
 * of the function: a failure leaves the folios dirty for later
 * writeback and the callers clear the flag unconditionally, so
 * the next begin re-runs this flush.
 *
 * Round 201 (abort-undo step 4): the compensating transactions
 * are forgotten at the end of this helper, after sync_blockdev —
 * the layout and both bitmaps are durable, which is exactly the
 * forget's precondition (the undo only touches bitmap bits).
 * This closes the failed-force-write residual at every caller:
 * a begin-path sync after a failed force-write no longer leaves
 * an ACTIVE compensating transaction pointing at a landed
 * layout. The force-write's own end-forget and the sync_fs
 * forget remain as retries. */
void ntfs_journal_sync_mft_list_layout(struct ntfs_volume *vol)
{
	struct inode *attr_vi;

	attr_vi = ntfs_attr_iget(vol->mft_ino, AT_ATTRIBUTE_LIST, NULL, 0);
	if (!IS_ERR(attr_vi)) {
		filemap_write_and_wait(attr_vi->i_mapping);
		iput(attr_vi);
	}
	write_inode_now(vol->mft_ino, 1);
	write_inode_now(vol->mftbmp_ino, 1);
	down_write(&vol->lcnbmp_lock);
	write_inode_now(vol->lcnbmp_ino, 1);
	up_write(&vol->lcnbmp_lock);
	sync_blockdev(vol->sb->s_bdev);
	/* Round 201, abort-undo step 4 (forget protocol remainder):
	 * forget the compensating transactions here, last, after the
	 * layout and both bitmaps are durable — the §3.5 order
	 * (docs/R192-ABORT-UNDO-DESIGN.md). The compensating undo
	 * only touches bitmap bits, so once the layout (record 0)
	 * and the bitmaps are on disk the undo is no longer needed:
	 * forgetting here closes the residual at every caller of
	 * this helper at once — the create/xattr/EA begin flag paths,
	 * the D7 namei path, and the op-end force-write — including
	 * the failed-force-write window, where the layout sync has
	 * already run but the record write (and the end-of-force-
	 * write forget) is skipped. The end-of-force-write forget in
	 * ntfs_setxattr_force_write_extent and the ntfs_sync_fs
	 * forget stay as retry sites (a tid recorded by a concurrent
	 * EA abort during the force-write is caught there); all three
	 * are no-ops when no tids are recorded. Best-effort like the
	 * rest of this function: the forget runs even if a writeback
	 * above failed, so the worst case is the bounded over-claim
	 * leak (bits flushed later while the layout is old), never a
	 * cross-link. */
	ntfs_journal_forget_comp_txns(vol);
}

/* Round 289 test hook: mark the $MFT:$BITMAP folio holding
 * @mft_no's bit dirty without changing its contents. The G197
 * pin crafts a lost bitmap page (bit clear in the image file,
 * set in the folio); if the background writer already flushed
 * the folio it is clean and the begin-sync's write_inode_now
 * would write nothing, so the pin re-dirties it to restore
 * the round-197 measured state (bit set in a dirty folio,
 * clear on disk) deterministically. No behaviour change when
 * not called. */
void ntfs_test_dirty_mft_bitmap_folio(struct ntfs_volume *vol, u64 mft_no)
{
	struct folio *folio;

	folio = read_mapping_folio(vol->mftbmp_ino->i_mapping,
				   (mft_no >> 3) >> PAGE_SHIFT, NULL);
	if (IS_ERR(folio))
		return;
	folio_lock(folio);
	folio_mark_dirty(folio);
	folio_unlock(folio);
	folio_put(folio);
}

/*
 * Stage a new trailing $MFT $DATA segment (round 188, phase 1):
 * $DATA gained exactly one segment since begin — an append whose
 * lowest VCN is at or past the old end VCN (round 235: growth
 * runs that still fit the last snapshot segment append there
 * first), or a tail move whose lowest VCN is the tail run's VCN
 * below the old end (round 260), and whose record is a fresh
 * extent of record 0. It is staged as a whole-record Initialize
 * of that extent record (stage_mft_new_segment).
 *
 * This runs FIRST in ntfs_journal_create_mft_sizes, before the
 * list conversion, and only once per transaction
 * (mft_new_seg_staged — re-stage calls must not duplicate it).
 * The placement is load-bearing: replay's redo loads $MFT:$DATA
 * through its $ATTRIBUTE_LIST (oa_load) before applying ANY MFT
 * op, and the list conversion is what first names the new
 * segment in the fresh extent record. An Initialize staged
 * after the conversion can never apply at a cut where the
 * extent record is still zeros/stale on disk — its own apply
 * needs the attribute loadable, which is exactly what the
 * Initialize would provide ("extent record unusable", measured
 * on cut 40 of the conversion sweep). Staged first, the overlay
 * still holds the old resident list, which names no extent, so
 * the load succeeds and the extent is usable before the
 * conversion installs it. The pairs/sizes records stay after
 * the conversion: they carry live (post-conversion) record
 * offsets. The Initialize's undo (Deallocate) runs last in the
 * reverse undo order, so the undo pass sees the extent usable
 * too. No-op when $DATA gained no segment. Returns 0 or
 * -ENOENT (caller aborts to unjournaled).
 */
static int stage_mft_new_data_segment(struct ntfs_journal_txn *t)
{
	u64 mrefs[NTFS_JOURNAL_MAX_MFT_SEGS];
	u64 lowest_vcns[NTFS_JOURNAL_MAX_MFT_SEGS];
	int n_live;

	if (t->mft_new_seg_staged)
		return 0;
	n_live = resolve_mft_attr_segs(t->vol, AT_DATA, NULL, 0, mrefs,
				       lowest_vcns, NTFS_JOURNAL_MAX_MFT_SEGS);
	if (n_live <= 0)
		return n_live ? n_live : -ENOENT;
	if (n_live == t->n_data)
		return 0;
	if (n_live != t->n_data + 1)
		return -ENOENT;
	if (stage_mft_new_segment(t, AT_DATA, mrefs[t->n_data],
				  lowest_vcns[t->n_data],
				  t->snap_data, t->n_data))
		return -ENOENT;
	t->mft_new_seg_staged = true;
	return 0;
}

int ntfs_journal_create_mft_sizes(struct ntfs_journal_txn *t)
{
	int err;
	uint32_t nstaged_before;

	if (!t || !t->snap_ok)
		return -ENOENT;
	nstaged_before = ntfs_log_txn_nstaged(t->t);
	/*
	 * Record 0's MR_LSN is stamped by the commit (round 66, F26):
	 * without it the replay refuses the pre-shift sizes/pairs
	 * records after a record-0 layout shift (the $ATTRIBUTE_LIST
	 * going non-resident moves $DATA, so the staged roff is no
	 * longer an attribute boundary and check_if_attr fails before
	 * idempotence can help). The sizes/pairs records are
	 * idempotent (absolute sizes, whole pairs), and the replay's
	 * apply stamps each touched record's MR_LSN itself, so a
	 * second replay skips them. A concurrent unjournaled operation
	 * (e.g. mkdir) extending $MFT inside the begin→staging window
	 * would be folded into these records: redo stays correct, but
	 * undo would restore the pre-mkdir sizes — it needs a
	 * simultaneous crash in a microscopic window, the same class
	 * as the documented $SI mtime gap, and the log_txn_lock
	 * serialises all journaled creates against each other. Past
	 * the first $MFT extent the transaction touches the extent
	 * records too (round 55): the replay stamps each one's MR_LSN
	 * as it applies, exactly as it stamps record 0's.
	 */
	/* The repack eviction's Initialize + Deletes go first (round
	 * 189): before the list creation, so the replay applies the
	 * deletes into the snapshot layout and the list Create into
	 * the freed record (see stage_mft_repack_eviction). */
	err = stage_mft_repack_eviction(t);
	if (err)
		goto out;
	/* The new $DATA segment's Initialize goes first (round
	 * 188): before the list conversion, so replay's attribute
	 * load still sees the old resident list (see
	 * stage_mft_new_data_segment). */
	err = stage_mft_new_data_segment(t);
	if (err)
		goto out;
	/* The $ATTRIBUTE_LIST growth goes first (round 67, F27): the
	 * $DATA/$BITMAP records below are staged against the new
	 * layout, so the list record must precede them in the log.
	 * -EAGAIN means the list changed but cannot be described:
	 * return at once (no $DATA/$BITMAP records — they would
	 * carry new-layout roffs against an old on-disk list) and
	 * let the caller abort + sync the new layout to disk (D7).
	 */
	err = stage_mft_attr_list(t);
	if (err)
		goto out;
	err = stage_mft_attr(t, AT_DATA, t->snap_data, t->n_data,
			     t->list_len_delta);
	if (!err)
		err = stage_mft_attr(t, AT_BITMAP, t->snap_bmp, t->n_bmp,
				     t->list_len_delta);
	if (!err)
		err = stage_mft_extension_bitmap(t);
	/* Round 233 (round-229 follow-up (b)): the volume-$Bitmap
	 * SetBits for $MFT:$BITMAP's own new clusters, mirroring
	 * the EA class (stage_ea_mft_growth_s2/s3). Without this, a
	 * create that grows the bitmap past its allocation commits
	 * the bitmap's new pairs/sizes with the new cluster's
	 * volume-$Bitmap bit unjournaled — a crash before writeback
	 * replays onto a clear bit (ntfsck: cluster bitmap
	 * mismatch; the cluster can be reallocated). Staged only
	 * when the bitmap's own scalars moved, as in S3: when they
	 * did not there are no new bitmap clusters to stage.
	 * Round 292: a repack-evicted $BITMAP that grew in the
	 * same operation (the round-189 limitation) now stages
	 * through here too — stage_mft_attr_seg accepts the moved
	 * segment's new content (the extent Initialize carries
	 * it) and stage_mft_extension_bitmap_for accepts the
	 * repack extent for the segment. */
	if (!err && t->n_bmp >= 1 &&
	    (NTFS_I(t->vol->mftbmp_ino)->allocated_size !=
	     (s64)t->snap_bmp[0].alloc ||
	     i_size_read(t->vol->mftbmp_ino) !=
	     (loff_t)t->snap_bmp[0].data))
		err = stage_mft_extension_bitmap_for(t, AT_BITMAP,
						     t->snap_bmp,
						     t->n_bmp);
out:
	/* Round 76: remember how many records the $MFT extension
	 * staged (the prefix of this transaction's staged
	 * records), so a later abort can commit them instead of
	 * discarding the extension with the transaction.
	 * Round 188: record the count on failure too — an abort
	 * inside this function used to leave it 0 (it was only
	 * assigned on the success path), so mft_ext_unjournaled
	 * stayed unset and the next journaled create's begin-sync
	 * never fired. The one exception is -EAGAIN: the caller
	 * force-writes the new layout to disk itself (D7), so the
	 * flag must stay clear there (a -EAGAIN abort also must
	 * not masquerade as the round-76 conjunction, whose
	 * on-disk-layout check assumes no D7 sync ran). */
	if (err != -EAGAIN)
		t->mft_ext_nstaged = ntfs_log_txn_nstaged(t->t) -
				     nstaged_before;
	return err;
}

/* ---- unlink (Phase 3) ---------------------------------------------------- */

struct ntfs_journal_unlink {
	struct ntfs_volume *vol;
	ntfs_log_txn_t *t;
	/* $Reparse's MFT record number, when the unlink staged a $R
	 * index entry removal there (a reparse point whose link count
	 * hit 0): the commit stamps its MR_LSN too, so the replay
	 * skips the $R removal record. 0 when no $R entry was staged.
	 * Initialized at begin: kmalloc does not zero (round 25). */
	u64 reparse_mft_no;
	/* Index snapshot state + IB_LSN stamp list (round 265,
	 * R261 phase 1a): see struct ntfs_index_snap. The stamp list
	 * records the $INDEX_ALLOCATION blocks the unlink staged a
	 * DeleteIndexEntryAllocation against (round 109): the commit
	 * stamps each block's IB_LSN, so a post-commit flush + crash
	 * skips the offset-based delete instead of re-applying it
	 * onto the flushed block and excising the wrong entry. The
	 * bound is unified with the create carrier's R145_MAX_STAMP
	 * (was 8, sized for delete-only shapes, round 110): a rename
	 * journaling its link add (round 266, phase 1) touches the
	 * link's blocks plus both deletes' blocks. The snapshot
	 * fields carry the rename destination's pre-link index state
	 * (ntfs_journal_rename_snapshot_link); initialised at begin,
	 * freed at carrier end regardless (kmalloc does not zero). */
	struct ntfs_index_snap idx;
	/* Round 141 (Shape-B): full mft references (number +
	 * sequence) of $INDEX_ROOT extent records, when staged
	 * root Delete/Add records targeted an extent root: the
	 * commit stamps those records' MR_LSN too, so a
	 * post-commit flush + crash skips the offset-based root
	 * records instead of re-applying them onto the
	 * already-promoted root. The owning directory is recorded
	 * with each reference: a rename can stage root records in
	 * two directories, and map_extent_mft_record must attach
	 * the extent to its real base. Four slots cover the
	 * rename's target-delete and old-name-delete halves with
	 * room to spare; a full list drops the extra stamp
	 * (best-effort, as for stamp_ib). Empty when no root
	 * records were staged against an extent (the base
	 * record's stamp covers a base root). Initialized at
	 * begin: kmalloc does not zero (round 25). */
	struct { u64 dir_mft_no; u64 mref; } root_stamp[4];
	int n_root_stamp;
	/* Round 271: the moved file's $ATTRIBUTE_LIST snapshot
	 * for a listed moved-file rename/hard link (the round-264
	 * fail-closed shape, now journaled). list_old is the list
	 * value as it stood inside __ntfs_link before the link
	 * add; list_la_old is the list attribute's header bytes
	 * then (form/pairs/allocated_size must not change across
	 * the op — a form change or pairs growth fails closed);
	 * list_mid is the list value after the link add, captured
	 * in stage_link, so the final stage can describe the
	 * old-name delete's shrink as mid -> live. list_mft_no is
	 * the moved file (0 when unlisted / no snapshot).
	 * Initialised at begin, freed at carrier end (kmalloc
	 * does not zero). */
	u8 *list_old;
	u32 list_old_len;
	u8 *list_la_old;
	u32 list_la_old_len;
	u8 *list_mid;
	u32 list_mid_len;
	u64 list_mft_no;
	/* Round 274: the delete target's $ATTRIBUTE_LIST
	 * snapshot for an unlink / rename target-delete that
	 * removes one $FILE_NAME from a listed file that
	 * survives (link count stays above 0). The live delete
	 * shrinks the list by one entry
	 * (ntfs_attrlist_entry_rm); before this round the
	 * shrink was unstaged, so a crash replay left a stale
	 * $FILE_NAME entry in the list — tolerated by ntfsck
	 * and ntfsfix, but the replayed record differed from
	 * the live one. del_list_old / del_list_la_old are
	 * the pre-delete list value and header bytes,
	 * snapshotted in stage_attr before the removal;
	 * ntfs_journal_unlink_stage_list_shrink stages the
	 * shrink after the DeleteAttribute. Separate from
	 * the moved-file snapshot above: a rename can delete
	 * a listed target and move a listed file in one
	 * transaction. The old-name delete of the moved file
	 * itself is covered by stage_list_final and takes no
	 * delete snapshot. Initialised at begin, freed at
	 * carrier end (kmalloc does not zero). */
	u8 *del_list_old;
	u32 del_list_old_len;
	u8 *del_list_la_old;
	u32 del_list_la_old_len;
	u64 del_list_mft_no;
	/* Round 305 (R302 phase 2): rename-over handover staging.
	 * handover_before is the whole $INDEX_ROOT value or the
	 * $INDEX_ALLOCATION block's used portion as it stood before
	 * the live entry replace, captured by
	 * ntfs_journal_rename_prepare_handover and consumed by
	 * ntfs_journal_rename_stage_handover after it. The location
	 * fields say where the after image lives and which stamp
	 * target to register. Initialised at begin, freed at
	 * carrier end (kmalloc does not zero). */
	u8 *handover_before;
	u32 handover_before_len;
	bool handover_in_root;
	u64 handover_dir_mft_no;
	u64 handover_root_mft_no;
	u64 handover_root_mref;
	u16 handover_root_attr_off;
	u16 handover_root_value_off;
	u64 handover_block_vcn;
	u32 handover_block_size;
};

static void free_unlink_list_snap(struct ntfs_journal_unlink *u)
{
	kfree(u->list_old);
	u->list_old = NULL;
	u->list_old_len = 0;
	kfree(u->list_la_old);
	u->list_la_old = NULL;
	u->list_la_old_len = 0;
	kfree(u->list_mid);
	u->list_mid = NULL;
	u->list_mid_len = 0;
	u->list_mft_no = 0;
	kfree(u->del_list_old);
	u->del_list_old = NULL;
	u->del_list_old_len = 0;
	kfree(u->del_list_la_old);
	u->del_list_la_old = NULL;
	u->del_list_la_old_len = 0;
	u->del_list_mft_no = 0;
	kfree(u->handover_before);
	u->handover_before = NULL;
	u->handover_before_len = 0;
	u->handover_in_root = false;
	u->handover_dir_mft_no = 0;
	u->handover_root_mft_no = 0;
	u->handover_root_mref = 0;
	u->handover_root_attr_off = 0;
	u->handover_root_value_off = 0;
	u->handover_block_vcn = 0;
	u->handover_block_size = 0;
}

/* Defined with the xattr class below (round 111, G58): stage
 * the $ATTRIBUTE_LIST value update old -> live for a file that
 * already had a list. The rename link staging (round 271)
 * reuses it for the grow (pre-link -> post-link, before the
 * $FILE_NAME CreateAttribute) and the shrink (post-link ->
 * final, after the old-name DeleteAttribute) — the ordering
 * rule its comment records. */
static int stage_xattr_list_update(struct ntfs_volume *vol,
				   ntfs_log_txn_t *t,
				   struct ntfs_inode *ni,
				   const struct mft_record *mrec,
				   u64 vcn, u16 cluster_off, u64 page_lcn,
				   const u8 *old_list, u32 old_len);

/* Record one $INDEX_ALLOCATION block for the commit-time IB_LSN
 * stamp (round 109): the unlink-carrier mirror of record_stamp_ib
 * (round 265: both write the embedded snap stamp list; the bound
 * is R145_MAX_STAMP in both carriers).
 * Deduped; a full list silently drops the extra block (best-effort,
 * as in the create carrier — it keeps the pre-fix re-application
 * risk for that block only). */
static void record_unlink_stamp_ib(struct ntfs_journal_unlink *u,
				   u64 mft_no, u64 vcn, u32 block_size)
{
	int i;

	for (i = 0; i < u->idx.n_stamp_ib; i++)
		if (u->idx.stamp_ib[i].mft_no == mft_no &&
		    u->idx.stamp_ib[i].vcn == vcn)
			return;
	if (u->idx.n_stamp_ib < R145_MAX_STAMP) {
		u->idx.stamp_ib[u->idx.n_stamp_ib].mft_no = mft_no;
		u->idx.stamp_ib[u->idx.n_stamp_ib].vcn = vcn;
		u->idx.stamp_ib[u->idx.n_stamp_ib].block_size = block_size;
		u->idx.n_stamp_ib++;
	}
}

/* Record one $INDEX_ROOT extent record for the commit-time
 * MR_LSN stamp (round 263: shared by unlink and rename; the
 * rename commit previously stamped neither these nor stamp_ib,
 * so a flushed IA block could be re-deleted at replay).
 * Deduped by extent reference. */
static void record_root_stamp(struct ntfs_journal_unlink *u,
			      u64 dir_mft_no, u64 mref)
{
	int i;

	if (!mref)
		return;
	for (i = 0; i < u->n_root_stamp; i++)
		if (u->root_stamp[i].mref == mref)
			return;
	if (u->n_root_stamp < 4) {
		u->root_stamp[u->n_root_stamp].dir_mft_no = dir_mft_no;
		u->root_stamp[u->n_root_stamp].mref = mref;
		u->n_root_stamp++;
	}
}

/* Round 266 (R261 phase 1): the rename carrier's staging context.
 * Plain-only plus, since round 267 (phase 2), the spill shape
 * and, since round 268 (phase 3), the split/cascade/reparent
 * shapes. No $MFT snapshot/restage hooks — the r94/r95 shapes
 * fail closed here. */
static void rename_index_ctx(struct ntfs_journal_unlink *u,
			     struct ntfs_index_stage_ctx *ctx)
{
	ctx->vol = u->vol;
	ctx->t = u->t;
	ctx->snap = &u->idx;
	ctx->snap_data = NULL;
	ctx->n_data = 0;
	ctx->mft_ext_nstaged = NULL;
	ctx->restage_mft = NULL;
	ctx->restage_arg = NULL;
	ctx->plain_only = true;
	ctx->allow_spill = true;
	ctx->allow_split = true;
}

/*
 * Snapshot the rename destination's index state before the link add
 * (round 266, R261 phase 1). Called from __ntfs_link after any
 * replaced target has been deleted and before
 * ntfs_index_add_filename, so the baseline is post-target-delete /
 * pre-link and the new name is absent — the split snapshot's lookup
 * expects exactly that miss. Both snapshots run; each no-ops when
 * its shape cannot occur (root snapshot only with no
 * $INDEX_ALLOCATION, split snapshot only with one). The snapshot
 * exists so stage time can tell a plain Add from a spill/split;
 * phase 1 stages only the plain Add (and a root Add, base or
 * extent), phase 2 (round 267) adds the spill, and phase 3
 * (round 268) adds the split/cascade/reparent shapes; a shape
 * the staging validators reject still fails closed at stage
 * time, so the rename proceeds unjournaled behind the
 * round-257 force-write.
 * A snapshot failure returns an error; the caller aborts the
 * transaction and proceeds unjournaled — it never fails the rename.
 */
/*
 * Snapshot a listed file's $ATTRIBUTE_LIST value and header
 * bytes from its base record @mrec (round 271 for the moved
 * file, round 274 for a delete target). The caller owns the
 * copies. A listed file whose list is not loaded, or whose
 * list attribute is not in the base record, fails -ENOENT
 * and the caller aborts to the force-write gate.
 */
static int snapshot_attr_list(struct ntfs_inode *ni,
			      const struct mft_record *mrec,
			      u8 **old_out, u32 *old_len_out,
			      u8 **la_old_out, u32 *la_old_len_out)
{
	const struct attr_record *la;
	u16 la_off = 0;
	u32 la_len;

	*old_out = NULL;
	*old_len_out = 0;
	*la_old_out = NULL;
	*la_old_len_out = 0;
	if (!ni->attr_list || !ni->attr_list_size ||
	    ni->attr_list_size > 0xffff)
		return -ENOENT;
	la = find_attr(mrec, AT_ATTRIBUTE_LIST, NULL, 0, &la_off);
	if (!la)
		return -ENOENT;
	la_len = le32_to_cpu(la->length);
	if (la_len < sizeof(*la) ||
	    (u32)la_off + la_len > le32_to_cpu(mrec->bytes_in_use))
		return -ENOENT;
	*la_old_out = kmemdup(la, la_len, GFP_NOFS);
	if (!*la_old_out)
		return -ENOMEM;
	*la_old_len_out = la_len;
	*old_out = kmemdup(ni->attr_list, ni->attr_list_size,
			   GFP_NOFS);
	if (!*old_out) {
		kfree(*la_old_out);
		*la_old_out = NULL;
		*la_old_len_out = 0;
		return -ENOMEM;
	}
	*old_len_out = ni->attr_list_size;
	return 0;
}

/* Round 305 (R302 phase 1): the moved-file $ATTRIBUTE_LIST half
 * of the link snapshot, split out so rename-over's handover order
 * can snapshot the list before its attribute add without taking a
 * destination-index snapshot (the destination entry already
 * exists and changes hands; there is no index Add to diff). The
 * composed snapshot below is unchanged for no-target rename and
 * hard link. */
int ntfs_journal_rename_snapshot_link_attr(struct ntfs_journal_unlink *u,
					   struct ntfs_inode *ni)
{
	int err;

	if (!u)
		return -EINVAL;
	/*
	 * Round 271: snapshot the moved file's $ATTRIBUTE_LIST
	 * before the link add grows it by one entry. The list
	 * value bytes and the list attribute's header bytes are
	 * the begin side of the grow staging in stage_link; a
	 * listed file whose list is not loaded, or whose list
	 * attribute is not in the base record, fails here and
	 * the caller aborts to the round-257 force-write (the
	 * round-264 behaviour). An unlisted file snapshots
	 * nothing; if the link add converts it to listed form,
	 * stage_link fails closed on the live list with no
	 * snapshot.
	 */
	if (NInoAttrList(ni) || ni->attr_list) {
		struct mft_record *mrec;

		mrec = map_mft_record(ni);
		if (IS_ERR(mrec))
			return -ENOENT;
		err = snapshot_attr_list(ni, mrec, &u->list_old,
					 &u->list_old_len,
					 &u->list_la_old,
					 &u->list_la_old_len);
		unmap_mft_record(ni);
		if (err)
			return err;
		u->list_mft_no = ni->mft_no;
	}
	return 0;
}

int ntfs_journal_rename_snapshot_link(struct ntfs_journal_unlink *u,
				      struct ntfs_inode *ni,
				      struct ntfs_inode *dir_ni,
				      const struct file_name_attr *fn,
				      u32 fn_len)
{
	struct ntfs_index_stage_ctx ctx;
	int err;

	if (!u)
		return -EINVAL;
	err = ntfs_journal_rename_snapshot_link_attr(u, ni);
	if (err)
		return err;
	rename_index_ctx(u, &ctx);
	err = snapshot_index_root_ctx(&ctx, dir_ni);
	if (err)
		return err;
	return snapshot_index_split_ctx(&ctx, dir_ni, fn, fn_len);
}

/*
 * Round 271 (round 274: delete targets too): the list
 * attribute must keep the form it had at snapshot time
 * across the op. A resident ->
 * non-resident conversion (the grown list no longer fits the
 * base record), a non-resident -> resident collapse, a
 * mapping-pairs change (new clusters, repack) or an
 * allocated_size change cannot be described by the value
 * update alone — fail closed. Resident: only the value
 * length may change. Non-resident: only data_size /
 * initialized_size may change; pairs, allocated_size, flags
 * and name_offset must match the snapshot. Returns 0 when
 * the live header @la is describable, -ENOENT otherwise.
 */
static int list_header_ok(const u8 *la_old, u32 la_old_len,
			  const struct attr_record *la)
{
	const struct attr_record *old =
		(const struct attr_record *)la_old;

	if (!old || !la || old->non_resident != la->non_resident)
		return -ENOENT;
	if (!la->non_resident) {
		if (le16_to_cpu(old->data.resident.value_offset) !=
		    le16_to_cpu(la->data.resident.value_offset))
			return -ENOENT;
		return 0;
	}
	{
		u16 poff_old = le16_to_cpu(
			old->data.non_resident.mapping_pairs_offset);
		u16 poff_live = le16_to_cpu(
			la->data.non_resident.mapping_pairs_offset);
		u32 plen_old, plen_live;

		if (poff_old > la_old_len ||
		    poff_live > le32_to_cpu(la->length))
			return -ENOENT;
		plen_old = la_old_len - poff_old;
		plen_live = le32_to_cpu(la->length) - poff_live;
		if (plen_old != plen_live ||
		    memcmp((const u8 *)old + poff_old,
			   (const u8 *)la + poff_live, plen_old) ||
		    old->data.non_resident.allocated_size !=
			    la->data.non_resident.allocated_size ||
		    old->flags != la->flags ||
		    old->name_offset != la->name_offset)
			return -ENOENT;
		return 0;
	}
}

/* Stamp every index target this carrier staged offset-based
 * records against: $INDEX_ROOT extent records (MR_LSN, round
 * 141) and $INDEX_ALLOCATION blocks (IB_LSN, round 109).
 * Shared by the unlink and rename commits (round 263: rename
 * staged the same IA/root deletes through its delete halves
 * but stamped neither, so a post-commit flush + crash could
 * re-apply a DeleteIndexEntryAllocation onto the flushed
 * block and excise the successor entry). Root stamps are
 * skipped once @err is set and report map failures through
 * it, as the unlink commit always did; IB stamps are
 * best-effort and always attempted. */
static void stamp_unlink_index_targets(struct ntfs_journal_unlink *u,
				       u64 last_lsn, int *err)
{
	int i;

	for (i = 0; i < u->n_root_stamp && !*err; i++) {
		struct inode *dir_vi = ntfs_iget(u->vol->sb,
						u->root_stamp[i].dir_mft_no);

		if (IS_ERR(dir_vi)) {
			*err = PTR_ERR(dir_vi);
			break;
		}
		*err = stamp_root_extent_mft_lsn(NTFS_I(dir_vi),
						 u->root_stamp[i].mref,
						 last_lsn);
		iput(dir_vi);
	}
	for (i = 0; i < u->idx.n_stamp_ib; i++)
		stamp_index_block_lsn(u->vol, u->idx.stamp_ib[i].mft_no,
				      u->idx.stamp_ib[i].vcn,
				      u->idx.stamp_ib[i].block_size,
				      last_lsn);
}

int ntfs_journal_unlink_begin(struct ntfs_volume *vol,
			      struct ntfs_journal_unlink **out)
{
	struct ntfs_journal_unlink *u;
	int err;

	*out = NULL;
	if (!vol->log_writer)
		return 0;
	u = kmalloc(sizeof(*u), GFP_NOFS);
	if (!u)
		return -ENOMEM;
	u->vol = vol;
	u->t = NULL;
	u->reparse_mft_no = 0;
	u->n_root_stamp = 0;
	u->list_old = NULL;
	u->list_old_len = 0;
	u->list_la_old = NULL;
	u->list_la_old_len = 0;
	u->list_mid = NULL;
	u->list_mid_len = 0;
	u->list_mft_no = 0;
	u->del_list_old = NULL;
	u->del_list_old_len = 0;
	u->del_list_la_old = NULL;
	u->del_list_la_old_len = 0;
	u->del_list_mft_no = 0;
	u->handover_before = NULL;
	u->handover_before_len = 0;
	u->handover_in_root = false;
	u->handover_dir_mft_no = 0;
	u->handover_root_mft_no = 0;
	u->handover_root_mref = 0;
	u->handover_root_attr_off = 0;
	u->handover_root_value_off = 0;
	u->handover_block_vcn = 0;
	u->handover_block_size = 0;
	init_index_snap(&u->idx);
	mutex_lock(&vol->log_txn_lock);
	err = ntfs_log_txn_begin(vol->log_writer, &u->t);
	if (err) {
		mutex_unlock(&vol->log_txn_lock);
		free_index_snap(&u->idx);
		free_unlink_list_snap(u);
	kfree(u);
		return err;
	}
	/* Flush-on-pressure (round 109, as in the create begin): an
	 * unlink whose entry lives in an $INDEX_ALLOCATION stages
	 * records now, so a burst of unlinks fills the log the same
	 * way a burst of creates did (round 53) — the dirty pages
	 * pin the oldest live LSN until they flush. Without this
	 * the log fills and the next create fails -ENOSPC. No pages
	 * of this transaction exist yet and no mrec_lock is held,
	 * so the flush is WAL-safe. */
	ntfs_journal_maybe_flush_log(vol);
	atomic_inc(&vol->log_txn_open);
	/* Round 203: install the abort-undo ledger for this transaction.
	 * The allocators record into it from here until commit/abort
	 * (the EA/xattr shape, round 199). Pure unlink allocates nothing,
	 * so its ledger stays empty and the abort-append below is a no-op;
	 * rename can allocate ($INDEX_ALLOCATION on an index split, an
	 * $MFT extent record for a new $FILE_NAME). */
	ntfs_alloc_ledger_begin(vol);
	*out = u;
	return 0;
}

void ntfs_journal_unlink_abort(struct ntfs_journal_unlink *u)
{
	struct ntfs_alloc_ledger *led;
	u32 i;
	bool alloc_mft_record = false;

	if (!u)
		return;
	/* Round 203, abort-undo step 5 (rename carrier): when the op
	 * allocated an $MFT record, its extension is in memory only —
	 * neither journaled nor on disk. The op-end force-write lands it
	 * when it runs; this flag is the net for the cases it does not
	 * cover (a force-write failure, or an abort the gate misses), so
	 * the next journaled begin forces the $MFT layout to disk before
	 * snapshotting. The EA/xattr shape (rounds 107/115), read off the
	 * ledger — rename stages no $MFT extension records itself, so
	 * there is no mft_ext_nstaged to key on. Over-setting is safe:
	 * the flag only forces a layout sync at the next begin. */
	led = u->vol->alloc_ledger;
	if (led) {
		for (i = 0; i < led->count; i++) {
			if (led->entries[i].kind == NTFS_ALLOC_MFT_RECORD) {
				alloc_mft_record = true;
				break;
			}
		}
	}
	if (alloc_mft_record)
		u->vol->mft_ext_unjournaled = true;
	/* Round 203: append the ledger's compensating undo as an ACTIVE
	 * transaction, so the next replay clears the bits this aborted op
	 * set (design §3.1; the EA abort's shape, round 200). The ledger
	 * is read before it is snapshotted and cleared by
	 * ntfs_alloc_ledger_end below. When the append is skipped (no
	 * ledger, an incomplete or empty ledger, a staging failure, or a
	 * full compensating-tid list) fall back to a plain abort — today's
	 * leak, not a corruption. The compensating transaction is
	 * forgotten by the rename op-end force-write
	 * (ntfs_rename_force_write) once the layout is durable; until
	 * then it stays ACTIVE by design, and replaying it undoes exactly
	 * the bits the aborted op set. */
	if (!ntfs_journal_abort_append_comp(u->vol, u->t))
		(void)ntfs_log_txn_abort(u->t);
	/* Round 199: snapshot the ledger to the test hook and clear it. */
	ntfs_alloc_ledger_end(u->vol);
	atomic_dec(&u->vol->log_txn_open);
	mutex_unlock(&u->vol->log_txn_lock);
	free_index_snap(&u->idx);
	free_unlink_list_snap(u);
	kfree(u);
}

int ntfs_journal_unlink_commit(struct ntfs_journal_unlink *u,
			       struct ntfs_inode *ni,
			       struct ntfs_inode *dir_ni)
{
	uint64_t last_lsn = 0;
	struct mft_record *m;
	int err;

	if (!u)
		return -EINVAL;
	err = ntfs_log_txn_commit(u->t, NULL, &last_lsn);
	if (!err) {
		/*
		 * Stamp MR_LSN into both touched records before the
		 * metadata flush, as in the create commit: without the
		 * stamp a second replay would re-apply the delete
		 * records onto records that no longer carry the
		 * attribute or the entry, and refuse the log. The
		 * records were just touched by the delete and are hot
		 * in cache; a map failure here is a volume error, not
		 * a reason to leave the stamp half done.
		 */
		m = map_mft_record(ni);
		if (IS_ERR(m))
			err = PTR_ERR(m);
		else {
			m->lsn = cpu_to_le64(last_lsn);
			mark_mft_record_dirty(ni);
			unmap_mft_record(ni);
		}
		if (!err) {
			m = map_mft_record(dir_ni);
			if (IS_ERR(m))
				err = PTR_ERR(m);
			else {
				m->lsn = cpu_to_le64(last_lsn);
				mark_mft_record_dirty(dir_ni);
				unmap_mft_record(dir_ni);
			}
		}
		/* A reparse point also touched $Reparse's record (its $R
		 * index entry was removed): stamp it too, or a
		 * post-commit flush + crash replays the
		 * DeleteIndexEntryRoot onto a record that already lacks
		 * the entry — the replay's delete is offset-based, so
		 * it would excise whatever bytes now sit at that
		 * offset. */
		stamp_reparse_mft_lsn(u->vol, u->reparse_mft_no, last_lsn);
		/* Round 263: root-extent MR_LSN and IA-block IB_LSN
		 * stamps, shared with the rename commit. */
		stamp_unlink_index_targets(u, last_lsn, &err);
	}
	/* Round 203, abort-undo step 5: snapshot the ledger to
	 * the test hook and clear it (the EA commit's shape,
	 * round 199). */
	ntfs_alloc_ledger_end(u->vol);
	atomic_dec(&u->vol->log_txn_open);
	mutex_unlock(&u->vol->log_txn_lock);
	free_index_snap(&u->idx);
	free_unlink_list_snap(u);
	kfree(u);
	return err;
}

int ntfs_journal_unlink_check(struct ntfs_journal_unlink *u,
			      struct ntfs_inode *ni)
{
	struct mft_record *m;
	int err = 0;

	if (!u)
		return -EINVAL;
	/*
	 * An object ID means ntfs_delete also removes an $Extend
	 * index entry, which this class cannot describe — the unlink
	 * must proceed unjournaled. A reparse point is journaled
	 * since the reparse class: its $R entry removal is staged
	 * by ntfs_journal_unlink_stage_reparse in the link-count-0
	 * branch. The record scan covers object IDs, which have no
	 * flag to key on. An unreadable record is the same answer: a
	 * record that cannot be read cannot be journaled.
	 */
	m = map_mft_record(ni);
	if (IS_ERR(m))
		return -ENOENT;
	if (find_attr(m, AT_OBJECT_ID, NULL, 0, NULL))
		err = -ENOENT;
	unmap_mft_record(ni);
	return err;
}

/*
 * Find the index entry whose key is the $FILE_NAME value @fn (@fn_len
 * bytes) in @dir_mrec's $INDEX_ROOT. Match by the NAME (bytes and
 * type), not by the whole $FILE_NAME value and not by mref: a hard
 * link in the same directory has the same parent and the same target
 * record, but a different name, and the name is what the $I30 index
 * is ordered by. The rest of the $FILE_NAME is payload, and the two
 * copies of it legitimately disagree: the file's record carries the
 * packed EA size in the union field at offset 60 (0x2d, the packed
 * size of $LXUID/$LXGID/$LXMOD), while the index copy carries the
 * reparse tag there (0x00 for an ordinary file) — see the PORT note
 * in ntfs_create(). A whole-value match therefore misses the entry
 * for every file with EAs, which is every file this driver creates.
 * On success fills @attr_off_out (the $INDEX_ROOT's offset in the
 * record), @entry_off_out (the entry's offset from the attribute
 * record's start — the aoff the log records carry), @len_out and
 * @entry_out (the entry itself, valid while @dir_mrec stays mapped).
 * Returns -ENOENT when the entry is not in the root (it lives in an
 * $INDEX_ALLOCATION block, which this phase cannot describe) and
 * -EINVAL on a corrupt index.
 */
static int find_index_entry_by_key(const struct mft_record *dir_mrec,
				   const struct file_name_attr *fn, u32 fn_len,
				   u16 *attr_off_out, u16 *entry_off_out,
				   u32 *len_out,
				   const struct index_entry **entry_out)
{
	const struct attr_record *a;
	const struct index_root *ir;
	const struct index_header *ih;
	const u8 *value, *entries, *end;
	const struct index_entry *e;
	u16 attr_off = 0;

	a = find_attr(dir_mrec, AT_INDEX_ROOT, I30, 4, &attr_off);
	if (!a || a->non_resident)
		return -ENOENT;
	value = (const u8 *)a +
		le16_to_cpu(a->data.resident.value_offset);
	ir = (const struct index_root *)value;
	ih = &ir->index;
	/* Same bounds as the create index scan: entries_offset and
	 * index_length are measured from the index header start. */
	entries = (const u8 *)ih + le32_to_cpu(ih->entries_offset);
	end = (const u8 *)ih + le32_to_cpu(ih->index_length);
	if (entries < value ||
	    end > value + le32_to_cpu(a->data.resident.value_length))
		return -EINVAL;
	for (e = (const struct index_entry *)entries;
	     (const u8 *)e + 16 <= end;) {
		u16 elen = le16_to_cpu(e->length);

		if (elen < 16 || (const u8 *)e + elen > end)
			return -EINVAL;
		if (e->flags & INDEX_ENTRY_END)
			break;
		/* The name is the key: same length, same type, same
		 * bytes. The name length bounds the memcmp — the value
		 * length is 66 + 2 * name_length, so key_length == fn_len
		 * plus a matching length already bounds both sides. */
		if (le16_to_cpu(e->key_length) == fn_len &&
		    fn_len >= offsetof(struct file_name_attr, file_name) +
				fn->file_name_length * sizeof(__le16) &&
		    ((const struct file_name_attr *)((const u8 *)e + 16))
			    ->file_name_length == fn->file_name_length &&
		    ((const struct file_name_attr *)((const u8 *)e + 16))
			    ->file_name_type == fn->file_name_type &&
		    !memcmp(((const struct file_name_attr *)
			     ((const u8 *)e + 16))->file_name,
			    fn->file_name,
			    fn->file_name_length * sizeof(__le16))) {
			if (attr_off_out)
				*attr_off_out = attr_off;
			if (entry_off_out)
				*entry_off_out = (u16)((const u8 *)e -
						       (const u8 *)a);
			if (len_out)
				*len_out = elen;
			if (entry_out)
				*entry_out = e;
			return 0;
		}
		e = (const struct index_entry *)((const u8 *)e + elen);
	}
	/* Not in the root: the entry lives in an $INDEX_ALLOCATION
	 * block, which this class cannot describe. */
	return -ENOENT;
}

/*
 * stage_ia_bitmap_clear_leaf - stage freeing one $INDEX_ALLOCATION
 * leaf (round 125, G66 leaf-only shape). When a separator unlink
 * promotes the successor that is its leaf's only entry, the live
 * removal frees the leaf (ntfs_index_rm_leaf) and clears its bit in
 * the directory's $IA $BITMAP. Stage that clear as a whole-value
 * UpdateResidentValue on the bitmap (resident case, the common one):
 * redo = live bitmap with the leaf's bit cleared, undo = live
 * bitmap as it stands (bit still set). The live value is the
 * cumulative state (it carries every prior committed bit), so the
 * full-value replace is safe. A non-resident bitmap, an out-of-range
 * bit, or an already-clear bit aborts the staging (-ENOSPC/-ENOENT)
 * and the unlink proceeds unjournaled, as before — the bitmap is
 * left untouched then, not half-staged.
 */
static int stage_ia_bitmap_clear_leaf(struct ntfs_journal_unlink *u,
				      struct ntfs_inode *dir_ni,
				      const struct mft_record *dir_mrec,
				      u64 leaf_vcn)
{
	const struct attr_record *a_bmp;
	u16 bmp_off = 0;
	u64 bmp_mft_no = 0;
	struct ntfs_attr_search_ctx *bmp_ctx = NULL;
	const u8 *bmp_val;
	u32 bmp_len;
	u16 bmp_voff;
	u64 vcn, page_lcn;
	u16 cluster_off;
	u8 *new_bmp = NULL, *old_bmp = NULL;
	int err;

	err = resolve_index_bitmap(dir_ni, dir_mrec, &a_bmp,
				   &bmp_off, &bmp_mft_no, &bmp_ctx);
	if (err) {
		/* Non-resident bitmap (very large directory): not
		 * stageable in this round. */
		if (bmp_ctx)
			ntfs_attr_put_search_ctx(bmp_ctx);
		return -ENOSPC;
	}
	bmp_voff = le16_to_cpu(a_bmp->data.resident.value_offset);
	bmp_len = le32_to_cpu(a_bmp->data.resident.value_length);
	bmp_val = (const u8 *)a_bmp + bmp_voff;
	if (bmp_len > 0xffff || leaf_vcn / 8 >= bmp_len ||
	    !(bmp_val[leaf_vcn / 8] & (u8)(1 << (leaf_vcn % 8)))) {
		err = -ENOENT;
		goto out;
	}
	new_bmp = kmalloc(bmp_len, GFP_NOFS);
	old_bmp = kmalloc(bmp_len, GFP_NOFS);
	if (!new_bmp || !old_bmp) {
		err = -ENOMEM;
		goto out;
	}
	/* Redo: live bitmap with this leaf's bit cleared.
	 * Undo: live bitmap as it stands (bit still set). */
	memcpy(new_bmp, bmp_val, bmp_len);
	new_bmp[leaf_vcn / 8] &= (u8)~(1 << (leaf_vcn % 8));
	memcpy(old_bmp, bmp_val, bmp_len);
	err = mft_coords(u->vol, bmp_mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (!err)
		err = ntfs_log_txn_update_resident(
			u->t, u->vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			bmp_off, bmp_voff,
			new_bmp, (u16)bmp_len,
			old_bmp, (u16)bmp_len);
out:
	kfree(new_bmp);
	kfree(old_bmp);
	if (bmp_ctx)
		ntfs_attr_put_search_ctx(bmp_ctx);
	return err;
}

/*
 * Stage the delete of an index entry that lives in an $INDEX_ALLOCATION
 * block (round 109, the unlink-IA gap): the mirror of
 * stage_index_entry_allocation's allocation path, for deletes. The
 * root lookup missed it; the B-tree walk finds the block and the
 * entry's offset in it. The entry bytes are the undo payload (the
 * redo is offset-based and carries no payload). The IA attribute is
 * opened in the writer and its bytes-per-index set, as for the Add
 * path — without the setter the replay reads only dlen bytes and
 * refuses ("cannot re-protect index block"), as in the spill path.
 * The block is recorded for the commit-time IB_LSN stamp: without it
 * a post-commit flush + crash re-applies the offset-based delete onto
 * the flushed block and excises whatever entry now sits at that
 * offset. dir_mrec stays mapped by the caller for the whole call.
 */
/*
 * Round 135 (G66 SPLIT): stage a separator promotion that splits its
 * parent block.
 *
 * The leaf-only shape (round 125) staged the promotion as offset
 * records against the pre-removal layout. That fails here: the
 * promoted entry is longer than the separator and the parent is too
 * full, so the live removal splits the parent first (ntfs_ib_split,
 * via ntfs_index_rm_node's -EAGAIN retry) and every staged offset
 * goes stale. The replay's Add handler then refuses the full parent
 * (used + esize > total -> INCOHERENT), so round 125 aborted the
 * whole unlink to unjournaled on this shape (39 of 719 separators in
 * the 12,000-file fixture).
 *
 * This round stages the split itself, as whole-block records, by
 * performing the live split inside the staging (before the live
 * removal runs) and recording its result:
 *
 *   1. Snapshot the pre-split state: P's block, every ancestor block
 *      up the lookup path, the $INDEX_ROOT value, the $IA $BITMAP
 *      value, and the $INDEX_ALLOCATION pairs+sizes (last segment
 *      and first segment). The snapshot and the stage are adjacent
 *      — only the split runs between them, under the directory
 *      lock — so no G40a/b/c mid-transaction shape can intervene
 *      (the root cannot relocate, the last segment cannot move,
 *      the bitmap cannot go non-resident here).
 *   2. Run the live split (ntfs_index_split_block) on the staging
 *      context: the real split code, so cascades and root reparents
 *      are handled exactly as the live removal would handle them.
 *      The transaction is open, so the block writes stay behind
 *      the WAL gate until commit.
 *   3. Diff the live state against the snapshot and stage the
 *      difference in the create split's order (root, pairs, sizes,
 *      old block, new blocks + $Bitmap SetBits, $IA $BITMAP bits,
 *      changed ancestors bottom-up): whole-block
 *      UpdateNonresidentValue records (real undo for pre-existing
 *      blocks, Noop undo for new ones), the root as a whole-value
 *      UpdateResidentValue, the pairs/sizes records, and the
 *      bitmap bits via stage_ia_bitmap_bits. New blocks are found
 *      by the bitmap diff (bits set live but clear at snapshot),
 *      so a cascade or a reparent needs no special casing.
 *   4. The caller then re-looks up the separator (now in P' or N)
 *      and stages the promotion as the usual offset Delete/Add
 *      records against the post-split layout.
 *
 * Any failure aborts the transaction and the unlink proceeds
 * unjournaled, as before — the live split already in the tree is a
 * valid (if unneeded) transformation, and the live removal then
 * completes on the split tree.
 *
 * Round 139 (G66 BOTH): the BOTH shape (split + leaf freed) is
 * staged here too. The first separator_successor call reports
 * -ENOSPC with leaf_freed set, but no leaf location — that is
 * fine, because the leaf is a descendant of the split parent and
 * the split does not touch it: after the split the promotion is
 * re-derived against the post-split layout, which reports the
 * leaf (location included) again, and the existing leaf-free
 * staging below applies unchanged. */
#define R135_MAX_ANC 8
#define R135_MAX_NEW 8

struct r135_split_snap {
	u64 blk_vcn;
	u8 *blk;
	u32 blk_used;
	int n_anc;
	u64 anc_vcn[R135_MAX_ANC];
	u8 *anc_blk[R135_MAX_ANC];
	u32 anc_used[R135_MAX_ANC];
	u8 *root_val;
	u32 root_len;
	u16 root_off;
	u64 root_mft_no;
	u8 *bmp;
	u32 bmp_len;
	struct mft_attr_snapshot ia;
	struct mft_attr_snapshot ia_first;
	bool ia_ok;
};

static void r135_free_snap(struct r135_split_snap *s)
{
	int i;

	kfree(s->blk);
	for (i = 0; i < s->n_anc; i++)
		kfree(s->anc_blk[i]);
	kfree(s->root_val);
	kfree(s->bmp);
	free_snapshot(&s->ia);
	free_snapshot(&s->ia_first);
	memset(s, 0, sizeof(*s));
}

/* Read one $INDEX_ALLOCATION block live by VCN, deprotected, and
 * return its used length in *used_out. The page cache holds the
 * just-split bytes (the split wrote them through the same mapping),
 * so this sees the post-split state when called after the split and
 * the pre-split state when called before it. */
static int r135_read_live_block(struct ntfs_index_context *icx, u64 vcn,
				u8 *buf, u32 *used_out)
{
	const struct index_block *ib;
	u32 used;
	s64 nread;
	int err;

	nread = ntfs_inode_attr_pread(VFS_I(icx->ia_ni),
				      (s64)vcn * (s64)icx->block_size,
				      (s64)icx->block_size, buf);
	if (nread != (s64)icx->block_size)
		return -ENOENT;
	err = post_read_mst_fixup((struct ntfs_record *)buf,
				  icx->block_size);
	if (err)
		return err;
	ib = (const struct index_block *)buf;
	if (le32_to_cpu(ib->magic) != LFS_MAGIC_INDX)
		return -ENOENT;
	used = (u32)offsetof(struct index_block, index) +
	       le32_to_cpu(ib->index.index_length);
	if (used > (u32)icx->block_size ||
	    le32_to_cpu(ib->index.index_length) <
	    le32_to_cpu(ib->index.entries_offset))
		return -ENOENT;
	*used_out = used;
	return 0;
}

static int r135_snapshot_split(struct ntfs_inode *dir_ni,
			       const struct mft_record *dir_mrec,
			       struct ntfs_index_context *icx,
			       struct r135_split_snap *s)
{
	const struct attr_record *a_root, *a_ia, *a_bmp;
	const u8 *value;
	u32 vlen, used;
	u16 off = 0;
	u64 root_mft_no = 0, ia_mft_no = 0, bmp_mft_no = 0;
	struct ntfs_attr_search_ctx *root_ctx = NULL, *ia_ctx = NULL,
				     *bmp_ctx = NULL;
	u8 *copy;
	int err, k;

	memset(s, 0, sizeof(*s));
	/* P: the separator's block, from the lookup context (in-memory,
	 * unprotected). */
	s->blk_vcn = le64_to_cpu(icx->ib->index_block_vcn);
	used = (u32)offsetof(struct index_block, index) +
	       le32_to_cpu(icx->ib->index.index_length);
	if (used > (u32)icx->block_size ||
	    le32_to_cpu(icx->ib->index.index_length) <
	    le32_to_cpu(icx->ib->index.entries_offset)) {
		return -ENOENT;
	}
	copy = kmalloc(used, GFP_NOFS);
	if (!copy)
		return -ENOMEM;
	memcpy(copy, icx->ib, used);
	s->blk = copy;
	s->blk_used = used;
	/* Ancestors, bottom-up, from the lookup path: parent_vcn[pindex-1]
	 * is P's parent, parent_vcn[pindex-2] its grandparent, down to
	 * parent_vcn[1]; parent_vcn[0] == VCN_INDEX_ROOT_PARENT means
	 * the root sits above parent_vcn[1]. A pindex of 1 means P's
	 * parent is the root itself (no IA ancestors). */
	for (k = icx->pindex - 1; k >= 1; k--) {
		u64 vcn = icx->parent_vcn[k];
		u8 *abuf;
		u32 aused;

		if (s->n_anc >= R135_MAX_ANC)
			return -ENOENT;
		abuf = kmalloc(icx->block_size, GFP_NOFS);
		if (!abuf)
			return -ENOMEM;
		err = r135_read_live_block(icx, vcn, abuf, &aused);
		if (err) {
			kfree(abuf);
			return err;
		}
		copy = kmalloc(aused, GFP_NOFS);
		if (!copy) {
			kfree(abuf);
			return -ENOMEM;
		}
		memcpy(copy, abuf, aused);
		kfree(abuf);
		s->anc_vcn[s->n_anc] = vcn;
		s->anc_blk[s->n_anc] = copy;
		s->anc_used[s->n_anc] = aused;
		s->n_anc++;
	}
	/* The root value (the median record's undo, and the reparent
	 * stub's redo). */
	err = resolve_index_root(dir_ni, dir_mrec, &a_root, &off,
				 &root_mft_no, &root_ctx);
	if (err) {
		return err;
	}
	value = (const u8 *)a_root +
		le16_to_cpu(a_root->data.resident.value_offset);
	vlen = le32_to_cpu(a_root->data.resident.value_length);
	if (!vlen || vlen > 0xffff) {
		err = -ENOENT;
		goto out;
	}
	copy = kmalloc(vlen, GFP_NOFS);
	if (!copy) {
		err = -ENOMEM;
		goto out;
	}
	memcpy(copy, value, vlen);
	s->root_val = copy;
	s->root_len = vlen;
	s->root_off = off;
	s->root_mft_no = root_mft_no;
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	root_ctx = NULL;
	/* The $IA $BITMAP value (resident only; a non-resident bitmap
	 * is the G40c shape, which the unlink split does not stage). */
	err = resolve_index_bitmap(dir_ni, dir_mrec, &a_bmp, &off,
				   &bmp_mft_no, &bmp_ctx);
	if (err) {
		goto out;
	}
	value = (const u8 *)a_bmp +
		le16_to_cpu(a_bmp->data.resident.value_offset);
	vlen = le32_to_cpu(a_bmp->data.resident.value_length);
	if (!vlen || vlen > 0xffff) {
		err = -ENOENT;
		goto out;
	}
	copy = kmalloc(vlen, GFP_NOFS);
	if (!copy) {
		err = -ENOMEM;
		goto out;
	}
	memcpy(copy, value, vlen);
	s->bmp = copy;
	s->bmp_len = vlen;
	if (bmp_ctx)
		ntfs_attr_put_search_ctx(bmp_ctx);
	bmp_ctx = NULL;
	/* The IA pairs+sizes (last segment + first segment), as the
	 * create snapshot does. */
	err = resolve_index_allocation(dir_ni, dir_mrec, &a_ia, &off,
				       &ia_mft_no, &ia_ctx);
	if (err) {
		goto out;
	}
	err = snapshot_mft_attr(ia_ctx ? ia_ctx->mrec :
				 (struct mft_record *)dir_mrec,
				AT_INDEX_ALLOCATION, I30, 4, (u64)-1,
				&s->ia);
	if (!err) {
		s->ia.mft_no = ia_mft_no;
		s->ia.lowest_vcn =
			le64_to_cpu(a_ia->data.non_resident.lowest_vcn);
	}
	if (ia_ctx)
		ntfs_attr_put_search_ctx(ia_ctx);
	ia_ctx = NULL;
	if (err)
		goto out;
	/* The IA sizes from the FIRST segment (round 135, G66
	 * SPLIT): the whole-attribute sizes live there
	 * (lowest_vcn 0), but that segment is not always in the
	 * base record — resolve it through the $ATTRIBUTE_LIST
	 * instead of assuming the base holds it. */
	{
		struct ntfs_attr_search_ctx *first_ctx = NULL;
		const struct attr_record *a_first = NULL;
		u16 first_off = 0;
		u64 first_mft_no = 0;

		err = resolve_index_allocation_first(dir_ni, dir_mrec,
						     &a_first, &first_off,
						     &first_mft_no,
						     &first_ctx);
		if (!err)
			err = snapshot_mft_attr(first_ctx ?
						first_ctx->mrec :
						(struct mft_record *)dir_mrec,
					AT_INDEX_ALLOCATION, I30, 4, 0,
					&s->ia_first);
		if (!err) {
			s->ia_first.mft_no = first_mft_no;
			s->ia_first.lowest_vcn = 0;
		}
		if (first_ctx)
			ntfs_attr_put_search_ctx(first_ctx);
	}
	if (err)
		goto out;
	s->ia_ok = true;
out:
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	if (ia_ctx)
		ntfs_attr_put_search_ctx(ia_ctx);
	if (bmp_ctx)
		ntfs_attr_put_search_ctx(bmp_ctx);
	return err;
}

static int r135_stage_split(struct ntfs_journal_unlink *u,
			    struct ntfs_inode *dir_ni,
			    const struct mft_record *dir_mrec,
			    struct ntfs_index_context *icx,
			    u32 attr_id,
			    struct r135_split_snap *s)
{
	struct ntfs_index_snap jsnap;
	struct ntfs_index_stage_ctx jt;
	const struct attr_record *a_root, *a_ia, *a_bmp, *a_first;
	const u8 *root_val, *live_pairs;
	u32 root_vlen, bmp_len;
	u16 root_off = 0, ia_off = 0, first_ia_off = 0, bmp_off = 0;
	u64 root_mft_no = 0, ia_mft_no = 0, bmp_mft_no = 0;
	u64 vcn, page_lcn, blk_lcns[16];
	u16 cluster_off, ncl;
	u64 alloc, valid, data, total;
	u16 live_pairs_off, live_pairs_len;
	struct ntfs_attr_search_ctx *root_ctx = NULL, *ia_ctx = NULL,
				     *bmp_ctx = NULL;
	u8 *live_bmp = NULL;
	u64 new_vcns[R135_MAX_NEW];
	int n_new = 0, n_extending = 0;
	u64 old_nblocks, bit;
	bool root_changed = false;
	int err, i;

	if (!s->ia_ok)
		return -ENOENT;
	/* The split itself runs in the caller (r135_stage_split only
	 * diffs + stages): ntfs_ib_split returns -EAGAIN after a
	 * cascade level or a root reparent — the parent was split (or
	 * the root reparented) but P was not, so the caller re-looks
	 * up and retries until the split returns 0. */
	ncl = (u16)(icx->block_size >> u->vol->cluster_size_bits);
	if (!ncl || ncl > 16)
		return -ENOENT;
	old_nblocks = s->ia_first.data / icx->block_size;
	/* A staging context for the two shared helpers
	 * (stage_index_block_bytes, stage_ia_bitmap_bits): they read
	 * only vol/t and the snap_split_bmp* fields (round 265: this
	 * was a synthetic create-style txn before the extraction). */
	memset(&jsnap, 0, sizeof(jsnap));
	jsnap.snap_split_bmp = s->bmp;
	jsnap.snap_split_bmp_len = s->bmp_len;
	jsnap.snap_split_bmp_nonresident = false;
	memset(&jt, 0, sizeof(jt));
	jt.vol = u->vol;
	jt.t = u->t;
	jt.snap = &jsnap;
	/* 1. The new VCNs: bits set live but clear at snapshot. The
	 * split only sets bits, so a cleared bit (or a shrunk bitmap)
	 * means the bitmap moved under us. */
	err = resolve_index_bitmap(dir_ni, dir_mrec, &a_bmp, &bmp_off,
				   &bmp_mft_no, &bmp_ctx);
	if (err) {
		goto out;
	}
	{
		const u8 *bmp_val = (const u8 *)a_bmp +
			le16_to_cpu(a_bmp->data.resident.value_offset);

		bmp_len = le32_to_cpu(a_bmp->data.resident.value_length);
		if (!bmp_len || bmp_len > 0xffff ||
		    bmp_len < s->bmp_len) {
			err = -ENOENT;
			goto out;
		}
		live_bmp = kmalloc(bmp_len, GFP_NOFS);
		if (!live_bmp) {
			err = -ENOMEM;
			goto out;
		}
		memcpy(live_bmp, bmp_val, bmp_len);
	}
	if (bmp_ctx)
		ntfs_attr_put_search_ctx(bmp_ctx);
	bmp_ctx = NULL;
	for (bit = 0; bit < (u64)bmp_len * 8; bit++) {
		bool live_set = live_bmp[bit / 8] & (u8)(1 << (bit % 8));
		bool snap_set = (bit / 8 < s->bmp_len) &&
				(s->bmp[bit / 8] & (u8)(1 << (bit % 8)));

		if (live_set && !snap_set) {
			if (n_new >= R135_MAX_NEW) {
				err = -ENOENT;
				goto out;
			}
			new_vcns[n_new++] = bit;
		} else if (!live_set && snap_set) {
			err = -ENOENT;
			goto out;
		}
	}
	if (n_new == 0) {
		err = -ENOENT;
		goto out;
	}
	for (i = 0; i < n_new; i++)
		if (new_vcns[i] >= old_nblocks)
			n_extending++;
	/* 2. The root (when it changed): whole value, old = snapshot,
	 * new = live. First, so the pairs/sizes records below (staged
	 * with the post-change IA offset) apply against the changed
	 * record — as in the create split. */
	err = resolve_index_root(dir_ni, dir_mrec, &a_root, &root_off,
				 &root_mft_no, &root_ctx);
	if (err) {
		goto out;
	}
	root_val = (const u8 *)a_root +
		   le16_to_cpu(a_root->data.resident.value_offset);
	root_vlen = le32_to_cpu(a_root->data.resident.value_length);
	if (!root_vlen || root_vlen > 0xffff ||
	    root_mft_no != s->root_mft_no) {
		err = -ENOENT;
		goto out;
	}
	if (root_vlen != s->root_len ||
	    memcmp(root_val, s->root_val, root_vlen) != 0) {
		root_changed = true;
		err = mft_coords(u->vol, root_mft_no, &vcn, &cluster_off,
				 &page_lcn);
		if (!err)
			err = ntfs_log_txn_update_resident(
				u->t, u->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				root_off,
				le16_to_cpu(a_root->data.resident.value_offset),
				root_val, (u16)root_vlen,
				s->root_val, (u16)s->root_len);
		if (err)
			goto out;
	}
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	root_ctx = NULL;
	/* 3. The IA pairs + sizes (live values, snapshot undos). The
	 * last segment cannot have moved — only the split ran between
	 * the snapshot and here — so a moved segment aborts. */
	err = resolve_index_allocation(dir_ni, dir_mrec, &a_ia, &ia_off,
				       &ia_mft_no, &ia_ctx);
	if (err) {
		goto out;
	}
	if (ia_mft_no != s->ia.mft_no) {
		err = -ENOENT;
		goto out;
	}
	live_pairs_off =
		le16_to_cpu(a_ia->data.non_resident.mapping_pairs_offset);
	{
		u32 len = le32_to_cpu(a_ia->length);

		if (live_pairs_off >= len) {
			err = -EIO;
			goto out;
		}
		live_pairs_len = (u16)(len - live_pairs_off);
	}
	live_pairs = (const u8 *)a_ia + live_pairs_off;
	if (live_pairs_off != s->ia.pairs_off ||
	    le16_to_cpu(a_ia->flags) != s->ia.flags ||
	    le16_to_cpu(a_ia->name_offset) != s->ia.name_off) {
		err = -ENOENT;
		goto out;
	}
	{
		struct ntfs_attr_search_ctx *first_ctx = NULL;
		u64 first_mft_no = 0;

		err = resolve_index_allocation_first(dir_ni, dir_mrec,
						     &a_first, &first_ia_off,
						     &first_mft_no,
						     &first_ctx);
		if (!err && first_mft_no != s->ia_first.mft_no) {
			err = -ENOENT;
		}
		if (!err && (!a_first || !a_first->non_resident ||
		    le64_to_cpu(a_first->data.non_resident.lowest_vcn) != 0))
			err = -ENOENT;
		if (!err) {
			alloc = le64_to_cpu(a_first->data.non_resident.allocated_size);
			valid = le64_to_cpu(a_first->data.non_resident.initialized_size);
			data = le64_to_cpu(a_first->data.non_resident.data_size);
			total = le16_to_cpu(a_first->data.non_resident.mapping_pairs_offset) >= 0x48 ?
				le64_to_cpu(a_first->data.non_resident.compressed_size) : 0;
		}
		if (first_ctx)
			ntfs_attr_put_search_ctx(first_ctx);
		if (err)
			goto out;
	}
	/* The sizes growth must be exactly the extending new blocks,
	 * and alloc/valid/data must grow together. */
	if (alloc < s->ia_first.alloc || valid < s->ia_first.valid ||
	    data < s->ia_first.data || total != s->ia_first.total ||
	    alloc - s->ia_first.alloc != valid - s->ia_first.valid ||
	    alloc - s->ia_first.alloc != data - s->ia_first.data ||
	    (alloc - s->ia_first.alloc) % icx->block_size != 0 ||
	    (alloc - s->ia_first.alloc) / icx->block_size !=
	    (u64)n_extending) {
		err = -ENOENT;
		goto out;
	}
	err = mft_coords(u->vol, ia_mft_no, &vcn, &cluster_off, &page_lcn);
	if (!err)
		err = ntfs_log_txn_update_mapping_pairs(
			u->t, u->vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			ia_off, live_pairs_off,
			le16_to_cpu(a_ia->flags),
			le16_to_cpu(a_ia->name_offset),
			live_pairs, live_pairs_len,
			s->ia.flags, s->ia.name_off,
			s->ia.attr_off,
			s->ia.pairs, s->ia.pairs_len);
	if (err)
		goto out;
	if (ia_ctx)
		ntfs_attr_put_search_ctx(ia_ctx);
	ia_ctx = NULL;
	err = mft_coords(u->vol, s->ia_first.mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (!err)
		err = ntfs_log_txn_set_attr_sizes(
			u->t, u->vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			first_ia_off,
			alloc, valid, data, total,
			s->ia_first.alloc, s->ia_first.valid,
			s->ia_first.data, s->ia_first.total);
	if (err)
		goto out;
	/* 4. The old block P, with a real undo (the snapshot bytes).
	 * It must have shrunk: a pread that returned the pre-split
	 * bytes (stale page cache) reads the same used length as the
	 * snapshot and is rejected. */
	{
		u8 *live_blk = kmalloc(icx->block_size, GFP_NOFS);
		u32 live_used;

		if (!live_blk) {
			err = -ENOMEM;
			goto out;
		}
		err = r135_read_live_block(icx, s->blk_vcn, live_blk,
					   &live_used);
		if (!err && live_used >= s->blk_used) {
			err = -ENOENT;
		}
		if (!err)
			err = stage_index_block_bytes(&jt, attr_id, icx, ncl,
						      s->blk_vcn,
						      live_blk, (u16)live_used,
						      s->blk, (u16)s->blk_used,
						      blk_lcns);
		kfree(live_blk);
		if (err)
			goto out;
	}
	record_unlink_stamp_ib(u, dir_ni->mft_no, s->blk_vcn,
			       icx->block_size);
	/* 5/7. Each new block: its used portion with a Noop undo and
	 * the $Bitmap SetBits for its clusters. */
	for (i = 0; i < n_new; i++) {
		u8 *live_blk = kmalloc(icx->block_size, GFP_NOFS);
		u32 live_used;
		u16 k = 0;

		if (!live_blk) {
			err = -ENOMEM;
			goto out;
		}
		err = r135_read_live_block(icx, new_vcns[i], live_blk,
					   &live_used);
		if (!err)
			err = stage_index_block_bytes(&jt, attr_id, icx, ncl,
						      new_vcns[i],
						      live_blk, (u16)live_used,
						      NULL, 0, blk_lcns);
		kfree(live_blk);
		if (err)
			goto out;
		while (k < ncl && !err) {
			u16 j = k;

			while (j + 1 < ncl &&
			       blk_lcns[j + 1] == blk_lcns[j] + 1)
				j++;
			err = stage_bitmap_range_txn(u->vol, u->t,
						     blk_lcns[k],
						     j - k + 1, true);
			k = j + 1;
		}
		if (err)
			goto out;
		record_unlink_stamp_ib(u, dir_ni->mft_no, new_vcns[i],
				       icx->block_size);
	}
	/* 8. The $IA $BITMAP bits for the new blocks. */
	err = stage_ia_bitmap_bits(&jt, dir_ni, dir_mrec, new_vcns, n_new);
	if (err)
		goto out;
	/* 6/9. The changed ancestor blocks, bottom-up, each with a real
	 * undo. The immediate parent must have changed (it took the
	 * median); deeper ones only when the split cascaded to them. */
	for (i = 0; i < s->n_anc; i++) {
		u8 *live_blk = kmalloc(icx->block_size, GFP_NOFS);
		u32 live_used, common;
		bool changed;

		if (!live_blk) {
			err = -ENOMEM;
			goto out;
		}
		err = r135_read_live_block(icx, s->anc_vcn[i], live_blk,
					   &live_used);
		if (err) {
			kfree(live_blk);
			goto out;
		}
		common = live_used < s->anc_used[i] ? live_used :
						       s->anc_used[i];
		changed = (live_used != s->anc_used[i]) ||
			  (memcmp(live_blk, s->anc_blk[i], common) != 0);
		if (!changed) {
			kfree(live_blk);
			if (i == 0) {
				err = -ENOENT;
				goto out;
			}
			continue;
		}
		err = stage_index_block_bytes(&jt, attr_id, icx, ncl,
					      s->anc_vcn[i],
					      live_blk, (u16)live_used,
					      s->anc_blk[i],
					      (u16)s->anc_used[i], blk_lcns);
		kfree(live_blk);
		if (err)
			goto out;
		record_unlink_stamp_ib(u, dir_ni->mft_no, s->anc_vcn[i],
				       icx->block_size);
	}
	/* The median went to the immediate parent: an IA ancestor (its
	 * change is checked above) or the root (its change is staged
	 * in step 2). Neither changing means the split did not take. */
	if (s->n_anc == 0 && !root_changed) {
		err = -ENOENT;
		goto out;
	}
out:
	kfree(live_bmp);
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	if (ia_ctx)
		ntfs_attr_put_search_ctx(ia_ctx);
	if (bmp_ctx)
		ntfs_attr_put_search_ctx(bmp_ctx);
	return err;
}

/* Round 141 (Shape-B): the promoted entry replaces the separator in
 * the root value, so the record holding the root must have room for
 * the growth (promoted length minus separator length) after the
 * split. Resolve the root — it may live in an extent record — and
 * compare against that record's free space. Returns 0 when it fits
 * (or the promoted entry is no longer than the separator),
 * -ENOENT when it does not fit or the root cannot be resolved. A
 * no-fit aborts the staging (unjournaled): the live removal
 * reparents the root instead, which this staging cannot describe. */
static int r141_check_root_room(struct ntfs_inode *dir_ni,
				const struct mft_record *dir_mrec,
				const struct index_entry *promoted,
				const struct index_entry *sep)
{
	const struct attr_record *a_root;
	struct ntfs_attr_search_ctx *root_ctx = NULL;
	const struct mft_record *root_mrec;
	u16 root_off = 0;
	u64 root_mft_no = 0;
	u32 delta, free;
	int err;

	if (le16_to_cpu(promoted->length) <= le16_to_cpu(sep->length))
		return 0;
	delta = le16_to_cpu(promoted->length) -
		le16_to_cpu(sep->length);
	err = resolve_index_root(dir_ni, dir_mrec, &a_root, &root_off,
				 &root_mft_no, &root_ctx);
	if (err)
		return err;
	root_mrec = root_ctx ? root_ctx->mrec : dir_mrec;
	free = le32_to_cpu(root_mrec->bytes_allocated) -
	       le32_to_cpu(root_mrec->bytes_in_use);
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	return delta <= free ? 0 : -ENOENT;
}

/*
 * Round 161 (G66 leaf-only follow-up): stage the demotion of the
 * next entry when a separator unlink frees its successor's leaf.
 *
 * Live, freeing the leaf is not just a delete of the parent entry
 * that pointed at it: ntfs_index_rm_leaf takes that entry out of
 * the parent (ntfs_ih_takeout), strips its NODE flag + VCN slot,
 * and re-adds it as a plain entry in key order — it lands at the
 * head of the next leaf, the child of the entry after it in the
 * parent (or of the END entry). The round-125 staging deleted the
 * entry from the parent and cleared the leaf's $IA $BITMAP bit but
 * never staged the re-add, so after replay the file had no index
 * entry at all: orphaned (inode 73 / f00041 in the leaf-only test;
 * the live tree moves it to the next leaf's head instead).
 *
 * @target_vcn is that next leaf's $INDEX_ALLOCATION VCN (the child
 * of the entry after the next entry, or of the END entry — the
 * caller derives it from the parent). The demoted entry is the
 * next entry without its VCN slot (as ntfs_ie_dup_novcn builds
 * it), added at the target leaf's first-entry offset: every key
 * in the target leaf sorts after it, so it always lands at the
 * head. Returns 0 or the staging error; -ENOSPC when the target
 * leaf has no room for the demoted entry (the live add would
 * split it — unstageable here, so the unlink aborts unjournaled
 * as before) or the target is the freed leaf itself.
 */
static int stage_leaf_free_demotion(struct ntfs_journal_unlink *u,
				    struct ntfs_inode *dir_ni,
				    struct ntfs_index_context *icx,
				    u32 attr_id, u64 target_vcn,
				    u64 freed_vcn,
				    const struct index_entry *next_entry,
				    u16 next_entry_len, u32 block_size)
{
	u8 *demoted = NULL, *tgt = NULL;
	u16 demoted_len, first_off;
	u64 tgt_vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (!next_entry || next_entry_len <= sizeof(u64) + 16 ||
	    !(next_entry->flags & INDEX_ENTRY_NODE) ||
	    target_vcn == freed_vcn)
		return -ENOENT;
	/* The demoted entry: the next entry without its VCN slot
	 * (ntfs_ie_dup_novcn). */
	demoted_len = next_entry_len - sizeof(u64);
	demoted = kmalloc(demoted_len, GFP_NOFS);
	if (!demoted)
		return -ENOMEM;
	memcpy(demoted, next_entry, demoted_len);
	((struct index_entry *)demoted)->flags &= ~INDEX_ENTRY_NODE;
	((struct index_entry *)demoted)->length =
		cpu_to_le16(demoted_len);
	err = snapshot_index_block(icx, target_vcn, &tgt);
	if (err)
		goto out;
	{
		const struct index_block *blk =
			(const struct index_block *)tgt;
		u32 used = le32_to_cpu(blk->index.index_length);
		u32 total = le32_to_cpu(blk->index.allocated_size);

		/* The live add splits a full target leaf — the
		 * split is not stageable here, so abort
		 * unjournaled instead of staging an add the
		 * replay would refuse. */
		if (used > total || (u32)demoted_len > total - used) {
			err = -ENOSPC;
			goto out;
		}
		first_off = (u16)(offsetof(struct index_block, index) +
			le32_to_cpu(blk->index.entries_offset));
	}
	err = attr_coords(u->vol, icx->ia_ni,
			  target_vcn * (u64)block_size,
			  &tgt_vcn, &cluster_off, &page_lcn);
	if (err)
		goto out;
	err = ntfs_log_txn_add_index_allocation(u->t, attr_id,
						tgt_vcn, cluster_off,
						page_lcn, 0, first_off,
						demoted, demoted_len);
	if (err)
		goto out;
	record_unlink_stamp_ib(u, dir_ni->mft_no, target_vcn, block_size);
out:
	kfree(demoted);
	kfree(tgt);
	return err;
}

/* Round 165 (follow-up (d)): stage the demotion half of the
 * reparent_end shape — the live removal of a separator that is its
 * parent's last entry repoints the parent's END entry at the
 * separator's child (staged separately, as a SetVcn record) and
 * demotes the promoted successor into that child's tail
 * (ntfs_ih_reparent_end + ntfs_ih_takeout). @child_vcn is the
 * separator's subvcn (C); @succ is the successor entry as it sits
 * in the freed leaf (plain, no VCN slot — the takeout re-adds it
 * verbatim). The demoted entry lands at the tail of C, right before
 * its 16-byte END marker (offsetof(index_block, index) +
 * index_length - 16: index_length counts from the index header),
 * since its key exceeds every key in C. C must be a leaf with room,
 * or the unlink aborts unjournaled. Returns 0 or the staging
 * error. */
static int stage_reparent_end_demotion(struct ntfs_journal_unlink *u,
				       struct ntfs_inode *dir_ni,
				       struct ntfs_index_context *icx,
				       u32 attr_id, u64 child_vcn,
				       const struct index_entry *succ,
				       u16 succ_len, u32 block_size)
{
	u8 *tgt = NULL;
	u16 tail_off;
	u64 tgt_vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (!succ || succ_len < 16 ||
	    (succ->flags & INDEX_ENTRY_NODE))
		return -ENOENT;
	/* The successor is a plain leaf entry: the demoted re-add is
	 * its bytes verbatim (no VCN slot to strip). */
	err = snapshot_index_block(icx, child_vcn, &tgt);
	if (err)
		return err;
	{
		const struct index_block *blk =
			(const struct index_block *)tgt;
		u32 used = le32_to_cpu(blk->index.index_length);
		u32 total = le32_to_cpu(blk->index.allocated_size);

		/* C must be a leaf: in a deeper tree the takeout
		 * descends into C's own child, a shape this staging
		 * cannot describe — abort unjournaled instead. */
		if ((blk->index.flags & NODE_MASK) != LEAF_NODE) {
			err = -EOPNOTSUPP;
			goto out;
		}
		/* The live add splits a full target leaf — the split
		 * is not stageable here, so abort unjournaled instead
		 * of staging an add the replay would refuse. */
		if (used > total || (u32)succ_len > total - used) {
			err = -ENOSPC;
			goto out;
		}
		/* Tail of C: right before its 16-byte END marker. */
		tail_off = (u16)(offsetof(struct index_block, index) +
			used - 16);
	}
	err = attr_coords(u->vol, icx->ia_ni,
			  child_vcn * (u64)block_size,
			  &tgt_vcn, &cluster_off, &page_lcn);
	if (err)
		goto out;
	err = ntfs_log_txn_add_index_allocation(u->t, attr_id,
						tgt_vcn, cluster_off,
						page_lcn, 0, tail_off,
						succ, succ_len);
	if (err)
		goto out;
	record_unlink_stamp_ib(u, dir_ni->mft_no, child_vcn, block_size);
out:
	kfree(tgt);
	return err;
}

/* Round 141 (Shape-B): stage the promotion of a separator that the
 * split moved into the $INDEX_ROOT. The split's records (staged by
 * r135_stage_split just before this runs) already carry the root
 * whole-value update with the median; these records apply against
 * that post-split root: delete the separator from the root, delete
 * the successor from its leaf, add the promoted entry at the
 * separator's offset. When the successor was its leaf's only entry
 * (@leaf_freed), also delete the next entry from the root (it
 * pointed at the freed leaf) and clear the leaf's $IA $BITMAP bit.
 * Round 161: the live removal also demotes that entry into the
 * next leaf (ntfs_ih_takeout) — the re-add is staged alongside
 * the delete by stage_leaf_free_demotion, or the file is
 * orphaned on replay.
 * The root may live in an extent record: resolve it (not the
 * base-only find) and record its full mref for the commit-time LSN
 * stamp, so a post-commit flush + crash does not replay the
 * offset-based root records onto the already-promoted root. The
 * leaf delete uses the $INDEX_ALLOCATION writer attr @attr_id (the
 * split path opened it). Returns 0 or the staging error (abort
 * unjournaled). */
static int r141_stage_root_promotion(struct ntfs_journal_unlink *u,
				     struct ntfs_inode *dir_ni,
				     const struct mft_record *dir_mrec,
				     struct ntfs_index_context *icx,
				     const struct file_name_attr *fn,
				     u32 fn_len, u32 attr_id,
				     s64 leaf_vcn, u16 leaf_off,
				     struct index_entry *leaf_entry,
				     struct index_entry *promoted,
				     bool leaf_freed, u32 block_size)
{
	const struct attr_record *a_root;
	struct ntfs_attr_search_ctx *root_ctx = NULL;
	const struct mft_record *root_mrec;
	const struct index_entry *e = NULL;
	u16 attr_off = 0, entry_off = 0;
	u32 len = 0;
	u64 root_mft_no = 0, root_vcn = 0, root_page_lcn = 0;
	u64 leaf_target_vcn = 0, leaf_page_lcn = 0;
	u16 root_cluster_off = 0, leaf_cluster_off = 0;
	u8 *copy = NULL, *next_copy = NULL;
	u32 next_len = 0;
	u16 next_off = 0;
	u64 reparent_child_vcn = 0;
	u32 end_off_in_val = 0;
	u16 end_len = 0;
	bool reparent_end_root = false;
	int err;

	/* The root (extent-aware) and the separator's coords in it. */
	err = resolve_index_root(dir_ni, dir_mrec, &a_root, &attr_off,
				 &root_mft_no, &root_ctx);
	if (err)
		return err;
	root_mrec = root_ctx ? root_ctx->mrec : dir_mrec;
	err = find_index_entry_by_key(root_mrec, fn, fn_len, &attr_off,
				      &entry_off, &len, &e);
	if (err)
		goto out_ctx;
	copy = kmalloc(len, GFP_NOFS);
	if (!copy) {
		err = -ENOMEM;
		goto out_ctx;
	}
	memcpy(copy, e, len);
	/* The next entry (leaf_freed only): it follows the separator
	 * in the root value, so its offset within the attribute is
	 * entry_off + the separator's length. Bounds-checked against
	 * the value; a missing or END next entry means the separator
	 * was the root's last entry (no next entry to remove). */
	if (leaf_freed) {
		const u8 *val = (const u8 *)a_root +
			le16_to_cpu(a_root->data.resident.value_offset);
		u32 vlen = le32_to_cpu(a_root->data.resident.value_length);
		u32 val_off = le16_to_cpu(a_root->data.resident.value_offset);
		u32 e_off_in_val = (u32)entry_off - val_off;
		u32 nx_off_in_val = e_off_in_val + len;
		const struct index_entry *nx;
		u16 nx_len;

		if (nx_off_in_val + 16 <= vlen) {
			nx = (const struct index_entry *)(val + nx_off_in_val);
			nx_len = le16_to_cpu(nx->length);
			if (nx_len >= 16 &&
			    nx_off_in_val + nx_len <= vlen &&
			    !(nx->flags & INDEX_ENTRY_END)) {
				next_off = (u16)(entry_off + len);
				next_len = nx_len;
				next_copy = kmalloc(next_len, GFP_NOFS);
				if (!next_copy) {
					err = -ENOMEM;
					goto out_ctx;
				}
				memcpy(next_copy, nx, next_len);
			}
		}
	}
	/* Round 166 (follow-up (a)): when the separator is the
	 * root's last entry (no next entry) and the successor's leaf
	 * was freed, the live removal takes the reparent_end path
	 * (ntfs_ih_reparent_end + ntfs_ih_takeout): the entry after
	 * the separator is the root's END entry, and it points at
	 * the freed leaf. Verify that shape from the root value
	 * before staging anything: the END entry must sit right
	 * after the separator, carry INDEX_ENTRY_END, and hold the
	 * freed leaf's VCN; the separator's own VCN slot is the
	 * child C the END entry is repointed at. Anything else is
	 * not the reparent_end shape — abort unjournaled rather
	 * than stage a wrong repoint. */
	if (leaf_freed && !next_copy) {
		const u8 *val = (const u8 *)a_root +
			le16_to_cpu(a_root->data.resident.value_offset);
		u32 vlen = le32_to_cpu(a_root->data.resident.value_length);
		u32 val_off = le16_to_cpu(a_root->data.resident.value_offset);
		u32 e_off_in_val = (u32)entry_off - val_off;
		const struct index_entry *end;
		u64 end_vcn;

		end_off_in_val = e_off_in_val + len;
		if (end_off_in_val + 16 > vlen) {
			err = -ENOENT;
			goto out_ctx;
		}
		end = (const struct index_entry *)(val + end_off_in_val);
		end_len = le16_to_cpu(end->length);
		if (!(end->flags & INDEX_ENTRY_END) || end_len < 16 + 8 ||
		    end_off_in_val + end_len > vlen) {
			err = -ENOENT;
			goto out_ctx;
		}
		end_vcn = le64_to_cpu(
			*(const __le64 *)((const u8 *)end + end_len - 8));
		if (end_vcn != (u64)leaf_vcn) {
			err = -ENOENT;
			goto out_ctx;
		}
		if (len < 16 + 8 ||
		    !(((const struct index_entry *)copy)->flags &
		      INDEX_ENTRY_NODE)) {
			err = -ENOENT;
			goto out_ctx;
		}
		reparent_child_vcn = le64_to_cpu(
			*(const __le64 *)(copy + len - 8));
		if (reparent_child_vcn == (u64)leaf_vcn) {
			err = -ENOENT;
			goto out_ctx;
		}
		reparent_end_root = true;
	}
	/* The leaf block's disk location (same runs as the IA path). */
	err = attr_coords(u->vol, icx->ia_ni,
			  (u64)leaf_vcn * (u64)block_size,
			  &leaf_target_vcn, &leaf_cluster_off,
			  &leaf_page_lcn);
	if (err)
		goto out_ctx;
	/* The root record's disk location. */
	err = mft_coords(u->vol, root_mft_no, &root_vcn, &root_cluster_off,
			 &root_page_lcn);
	if (err)
		goto out_ctx;
	/* The root lives in an extent record: stamp its LSN at commit
	 * (the base record's stamp does not cover it). */
	if (root_ctx && root_ctx->al_entry)
		record_root_stamp(u, dir_ni->mft_no,
			  le64_to_cpu(root_ctx->al_entry->mft_reference));
	/* Round 166 (follow-up (a)): reparent_end on the root —
	 * stage the demotion Add into C, the END repoint (an
	 * UpdateResidentValue on the root's $INDEX_ROOT value) and
	 * the $IA $BITMAP clear BEFORE deleting the separator.
	 * The demotion and the repoint must precede the delete
	 * because the END entry sits right after the separator and
	 * its VCN slot's offset shifts once the delete applies;
	 * the bitmap clear must precede it too, for the same
	 * reason in the other direction: the $BITMAP attribute
	 * sits after the $INDEX_ROOT in the same record, so the
	 * delete (which shrinks the root value by the separator's
	 * length, with no promotion Add to restore it) moves the
	 * bitmap down — a bitmap record staged after the delete
	 * with the pre-delete offset is refused by the replay
	 * ("UpdateResidentValue: bad offset"). Staged first, the
	 * bitmap update applies while the layout is still the
	 * pre-delete one, and the delete then relocates the
	 * updated bytes with the rest of the record. The
	 * promotion Add is skipped below: live takes the promoted
	 * entry back out of the root. */
	if (reparent_end_root) {
		err = stage_ia_bitmap_clear_leaf(u, dir_ni, dir_mrec,
						 (u64)leaf_vcn);
		if (err)
			goto out_ctx;
		err = stage_reparent_end_demotion(u, dir_ni, icx, attr_id,
						  reparent_child_vcn,
						  leaf_entry,
						  le16_to_cpu(leaf_entry->length),
						  block_size);
		if (err)
			goto out_ctx;
		{
			u8 newb[8], oldb[8];
			__le64 new_le = cpu_to_le64(reparent_child_vcn);
			__le64 old_le = cpu_to_le64((u64)leaf_vcn);
			u16 vcn_val_off = (u16)(le16_to_cpu(a_root->data.resident.value_offset) +
						end_off_in_val + (end_len - 8));

			memcpy(newb, &new_le, 8);
			memcpy(oldb, &old_le, 8);
			err = ntfs_log_txn_update_resident(
				u->t, u->vol->log_mft_data_attr,
				root_vcn, root_cluster_off, root_page_lcn,
				attr_off, vcn_val_off,
				newb, 8, oldb, 8);
			if (err)
				goto out_ctx;
		}
	}
	/* Round 169 (general root-promotion bitmap staleness): the
	 * $IA $BITMAP sits after the $INDEX_ROOT in the same record,
	 * so a root delete that changes the root value's length
	 * (net delta != 0) moves the bitmap — a bitmap record staged
	 * after the delete with the pre-delete offset is refused by
	 * the replay ("UpdateResidentValue: bad offset") and the
	 * whole journal is rejected. Stage the clear BEFORE the
	 * deletes, while the layout is still the pre-delete one;
	 * the deletes then relocate the updated bytes with the
	 * rest of the record. (Round 166 did this only for the
	 * reparent_end shape, staged in its block above; this
	 * covers the general shape — separator with a real next
	 * entry — which staged the clear after the deletes and
	 * had its journal refused.) The reparent_end shape
	 * already staged its clear above, so this is skipped
	 * for it. */
	if (leaf_freed && !reparent_end_root) {
		err = stage_ia_bitmap_clear_leaf(u, dir_ni, dir_mrec,
						 (u64)leaf_vcn);
		if (err)
			goto out_ctx;
	}
	/* Delete the next entry first (higher offset), then the
	 * separator — the offsets below stay valid. */
	if (leaf_freed && next_copy) {
		err = ntfs_log_txn_delete_index_root(
			u->t, u->vol->log_mft_data_attr,
			root_vcn, root_cluster_off, root_page_lcn,
			attr_off, next_off, next_copy, next_len);
		if (err)
			goto out_ctx;
	}
	err = ntfs_log_txn_delete_index_root(
		u->t, u->vol->log_mft_data_attr,
		root_vcn, root_cluster_off, root_page_lcn,
		attr_off, entry_off, copy, len);
	if (err)
		goto out_ctx;
	err = ntfs_log_txn_delete_index_allocation(
		u->t, attr_id, leaf_target_vcn, leaf_cluster_off,
		leaf_page_lcn, 0, leaf_off, leaf_entry,
		le16_to_cpu(leaf_entry->length));
	if (err)
		goto out_ctx;
	/* No promotion Add for the reparent_end shape: live takes
	 * the promoted entry back out of the root (round 166). */
	if (!reparent_end_root) {
		err = ntfs_log_txn_add_index_root(
			u->t, u->vol->log_mft_data_attr,
			root_vcn, root_cluster_off, root_page_lcn,
			attr_off, entry_off, promoted,
			le16_to_cpu(promoted->length));
		if (err)
			goto out_ctx;
	}
	/* The leaf's IB stamp (same as the IA path); the root is in
	 * the dir's record (base) or its extent (stamped at commit
	 * via root_stamp[]), so no parent-block stamp is needed
	 * here. The bitmap clear is staged BEFORE the root deletes
	 * (round 169, above; round 166 for the reparent_end shape):
	 * staging it after the deletes carried a stale offset and
	 * the replay refused the whole journal. */
	record_unlink_stamp_ib(u, dir_ni->mft_no, (u64)leaf_vcn, block_size);
	if (leaf_freed && next_copy) {
		/* Round 161: the live removal demotes the next
		 * entry into the next leaf (see
		 * stage_leaf_free_demotion) — stage that re-add
		 * too, or the file is orphaned on replay. The
		 * target leaf is the child of the entry after the
		 * next entry in the root, or of the END entry. */
		const u8 *val = (const u8 *)a_root +
			le16_to_cpu(a_root->data.resident.value_offset);
		u32 vlen = le32_to_cpu(
			a_root->data.resident.value_length);
		u32 val_off = le16_to_cpu(
			a_root->data.resident.value_offset);
		u32 m_off_in_val = (u32)next_off - val_off + next_len;
		const struct index_entry *m;
		u16 m_len;
		u64 target_vcn;

		if (m_off_in_val + 16 > vlen) {
			err = -ENOENT;
			goto out_ctx;
		}
		m = (const struct index_entry *)(val + m_off_in_val);
		if (!(m->flags & INDEX_ENTRY_NODE)) {
			err = -ENOENT;
			goto out_ctx;
		}
		m_len = le16_to_cpu(m->length);
		if (m_len < 16 + 8 ||
		    m_off_in_val + m_len > vlen) {
			err = -ENOENT;
			goto out_ctx;
		}
		target_vcn = le64_to_cpu(
			*(const __le64 *)((const u8 *)m + m_len - 8));
		err = stage_leaf_free_demotion(u, dir_ni, icx, attr_id,
					       target_vcn, (u64)leaf_vcn,
					       (const struct index_entry *)next_copy,
					       (u16)next_len, block_size);
		if (err)
			goto out_ctx;
	}
	err = 0;
out_ctx:
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	kfree(copy);
	kfree(next_copy);
	return err;
}

/* Round 142: stage the promotion of a separator that already sits in
 * the $INDEX_ROOT at the initial lookup (no split involved) — the
 * no-split variant of round 141's Shape-B. @icx is positioned at the
 * root separator (is_in_root). Derives the successor (which
 * ntfs_index_separator_successor accepts for root entries since
 * round 141), gates on the root record's free space, opens the $IA
 * writer attr the leaf delete needs, and stages the root promotion
 * via r141_stage_root_promotion (DeleteIndexEntryRoot for the
 * separator, DeleteIndexEntryAllocation for the leaf successor,
 * AddIndexEntryRoot for the promoted entry at the separator's
 * offset; leaf_freed handled inside). When the promotion cannot be
 * staged (successor derivation fails, or the root record has no
 * room) returns the error and the unlink proceeds unjournaled, as
 * before — the live removal reparents the root then, which this
 * staging cannot describe. */
static int r142_stage_root_sep(struct ntfs_journal_unlink *u,
			       struct ntfs_inode *dir_ni,
			       const struct mft_record *dir_mrec,
			       struct ntfs_index_context *icx,
			       const struct file_name_attr *fn,
			       u32 fn_len, u32 block_size)
{
	s64 leaf_vcn = 0;
	u16 leaf_off = 0;
	struct index_entry *leaf_entry = NULL, *promoted = NULL;
	bool leaf_freed = false;
	u32 attr_id;
	int err;

	err = ntfs_index_separator_successor(icx, &leaf_vcn, &leaf_off,
					     &leaf_entry, &promoted,
					     &leaf_freed);
	if (err)
		return err;
	err = r141_check_root_room(dir_ni, dir_mrec, promoted, icx->entry);
	if (err) {
		kfree(leaf_entry);
		kfree(promoted);
		return err;
	}
	err = ntfs_log_writer_open_attr(u->vol->log_writer,
					AT_INDEX_ALLOCATION,
					dir_ni->mft_no,
					le16_to_cpu(dir_mrec->sequence_number),
					I30, 4, &attr_id);
	if (err) {
		kfree(leaf_entry);
		kfree(promoted);
		return err;
	}
	err = ntfs_log_writer_set_bytes_per_index(u->vol->log_writer,
						  attr_id, block_size);
	if (err) {
		kfree(leaf_entry);
		kfree(promoted);
		return err;
	}
	err = r141_stage_root_promotion(u, dir_ni, dir_mrec, icx,
					fn, fn_len, attr_id,
					leaf_vcn, leaf_off, leaf_entry,
					promoted, leaf_freed, block_size);
	kfree(leaf_entry);
	kfree(promoted);
	return err;
}

/*
 * stage_plain_root_parent - stage the plain-entry leaf-free demotion when
 * the parent entry lives in the $INDEX_ROOT (round 167).
 *
 * The round-164 plain-leaf-free case aborted staging when the parent was
 * the root ("the root-parent case needs the root writer path"); the
 * round-166 separator root-parent case staged its demotion against the
 * root. This is the plain-entry analogue:
 *
 *   1. resolve the root (extent-aware) and locate the parent entry P in
 *      the root value; verify it is the entry the caller resolved (same
 *      bytes, NODE flag, sub-VCN == the freed leaf),
 *   2. stage the $IA $BITMAP clear for the freed leaf FIRST — the
 *      $IA $BITMAP attribute sits after the $INDEX_ROOT in the same
 *      record, so the root delete's shrink would make a later bitmap
 *      record's offset stale (round 166's second defect),
 *   3. stage the demotion Add of P into the target leaf's head,
 *   4. stage the DeleteIndexEntryRoot of P.
 *
 * On any mismatch or error the caller aborts staging and the unlink
 * proceeds unjournaled (the pre-round-167 behaviour) — never stage a
 * wrong delete. The caller must skip its own parent-entry IA delete and
 * its own bitmap clear when this succeeds.
 */
static int stage_plain_root_parent(struct ntfs_journal_unlink *u,
				   struct ntfs_inode *dir_ni,
				   const struct mft_record *dir_mrec,
				   struct ntfs_index_context *icx,
				   u32 attr_id,
				   const struct file_name_attr *pf_fn,
				   u32 pf_fn_len,
				   const struct index_entry *pf_entry,
				   u16 pf_len, u64 freed_vcn,
				   u64 pf_target_vcn, u32 block_size)
{
	const struct attr_record *a_root = NULL;
	struct ntfs_attr_search_ctx *root_ctx = NULL;
	const struct mft_record *root_mrec;
	const struct index_entry *e = NULL;
	u16 attr_off = 0, entry_off = 0;
	u32 len = 0;
	u64 root_mft_no = 0, root_vcn = 0, root_page_lcn = 0;
	u16 root_cluster_off = 0;
	int err;

	err = resolve_index_root(dir_ni, dir_mrec, &a_root, &attr_off,
				 &root_mft_no, &root_ctx);
	if (err)
		return err;
	root_mrec = root_ctx ? root_ctx->mrec : dir_mrec;
	err = find_index_entry_by_key(root_mrec, pf_fn, pf_fn_len,
				      &attr_off, &entry_off, &len, &e);
	if (err)
		goto out_ctx;
	if (len != pf_len || !(e->flags & INDEX_ENTRY_NODE) ||
	    le64_to_cpu(*(const __le64 *)((const u8 *)e + len - 8)) !=
		    freed_vcn ||
	    memcmp(e, pf_entry, pf_len) != 0) {
		err = -ENOENT;
		goto out_ctx;
	}
	err = mft_coords(u->vol, root_mft_no, &root_vcn, &root_cluster_off,
			 &root_page_lcn);
	if (err)
		goto out_ctx;
	if (root_ctx && root_ctx->al_entry)
		record_root_stamp(u, dir_ni->mft_no,
			  le64_to_cpu(root_ctx->al_entry->mft_reference));
	/* Round 166 lesson: stage the bitmap clear FIRST, while the
	 * record layout is still pre-delete. */
	err = stage_ia_bitmap_clear_leaf(u, dir_ni, dir_mrec, freed_vcn);
	if (err)
		goto out_ctx;
	err = stage_leaf_free_demotion(u, dir_ni, icx, attr_id,
				       pf_target_vcn, freed_vcn,
				       pf_entry, pf_len, block_size);
	if (err)
		goto out_ctx;
	err = ntfs_log_txn_delete_index_root(
		u->t, u->vol->log_mft_data_attr,
		root_vcn, root_cluster_off, root_page_lcn,
		attr_off, entry_off, pf_entry, pf_len);
out_ctx:
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	return err;
}

static int stage_unlink_index_allocation(struct ntfs_journal_unlink *u,
					 struct ntfs_inode *dir_ni,
					 const struct mft_record *dir_mrec,
					 const struct file_name_attr *fn,
					 u32 fn_len)
{
	struct ntfs_index_context *icx;
	u64 block_vcn, vcn, page_lcn;
	u16 cluster_off, entry_off;
	u32 attr_id, len, block_size;
	u8 *copy;
	s64 leaf_vcn = 0;
	u64 leaf_target_vcn = 0, leaf_page_lcn = 0;
	u16 leaf_cluster_off = 0, leaf_off = 0;
	struct index_entry *leaf_entry = NULL, *promoted = NULL;
	/* Round 125 (G66): the leaf-free shape. When the successor is
	 * its leaf's only entry, the live removal frees the leaf — the
	 * next entry in the parent pointed at it, so staging also
	 * deletes that entry (a copy, for the delete's undo payload)
	 * and clears the leaf's $IA $BITMAP bit. Round 161: the live
	 * removal also demotes that entry into the next leaf
	 * (ntfs_ih_takeout) — the re-add is staged alongside the
	 * delete by stage_leaf_free_demotion, or the file is
	 * orphaned on replay. */
	bool leaf_freed = false;
	struct index_entry *next_entry_copy = NULL;
	u16 next_entry_off = 0, next_entry_len = 0;
	/* Round 165 (follow-up (d)): the reparent_end shape — the
	 * separator is its parent's last entry, so the parent entry
	 * pointing at the freed leaf is END itself. The live removal
	 * repoints END at the separator's child (@reparent_child_vcn)
	 * and demotes the promoted successor into that child's tail,
	 * instead of promoting it into the separator's slot. */
	bool reparent_end = false;
	u64 reparent_child_vcn = 0;
	/* Round 164 (follow-up (c)): the plain-entry leaf-free
	 * shape — the entry being unlinked is its leaf's only entry,
	 * so the live removal frees the leaf, demotes the parent
	 * entry pointing at it into the next leaf, and clears the
	 * leaf's $IA $BITMAP bit. Without staging that, replay
	 * leaves a stale empty leaf allocated and ntfsck reports
	 * an index-bitmap mismatch. */
	bool plain_leaf_freed = false;
	bool pf_root_done = false;
	struct index_entry *pf_entry = NULL;
	u16 pf_off = 0, pf_len = 0;
	s64 pf_parent_vcn = 0;
	u64 pf_target_vcn = 0, pf_vcn = 0, pf_page_lcn = 0;
	u16 pf_cluster_off = 0;
	bool pf_parent_is_root = false;
	/* Round 135 (G66 SPLIT): the split branch opens the writer
	 * attr early (the split staging needs its id); the open below
	 * is then skipped. */
	bool split_opened_attr = false;
	/* Round 141 (Shape-B): the split moved the separator up into
	 * the $INDEX_ROOT — the re-lookup lands there, and the
	 * promotion is staged against the root instead of an
	 * $INDEX_ALLOCATION block. */
	bool in_root = false;
	int err;

	/* Collation pre-check (same as stage_index_entry_allocation):
	 * a name the filename collation rejects makes
	 * ntfs_index_lookup call ntfs_error, which remounts the volume
	 * read-only — skip the allocation staging for it (the unlink
	 * proceeds unjournaled, as before) instead of taking the
	 * whole volume read-only. */
	if (ntfs_collate(dir_ni->vol, COLLATION_FILE_NAME,
			 fn, fn_len, fn, fn_len) == -EINVAL)
		return -ENOENT;
	icx = ntfs_index_ctx_get(dir_ni, I30, 4);
	if (!icx)
		return -ENOMEM;
	err = ntfs_index_lookup(fn, fn_len, icx);
	if (err) {
		ntfs_index_ctx_put(icx);
		return err;
	}
	if (icx->is_in_root) {
		/* Round 142: the walk found the entry in the root after
		 * all — the $INDEX_ROOT lives in an extent record
		 * (find_index_entry_by_key is base-only), and the
		 * entry is a separator there. Stage its promotion
		 * against the root, as the root path does. A plain
		 * entry in an extent root still aborts (G32/G47
		 * territory, not this round). */
		if (!(icx->entry->flags & INDEX_ENTRY_NODE)) {
			ntfs_index_ctx_put(icx);
			return -ENOENT;
		}
		err = r142_stage_root_sep(u, dir_ni, dir_mrec, icx,
					  fn, fn_len, icx->block_size);
		ntfs_index_ctx_put(icx);
		return err;
	}
	if (!icx->ib || !icx->ia_ni) {
		ntfs_index_ctx_put(icx);
		return -ENOENT;
	}
	block_vcn = le64_to_cpu(icx->ib->index_block_vcn);
	len = le16_to_cpu(icx->entry->length);
	entry_off = (u16)((const u8 *)icx->entry - (const u8 *)icx->ib);
	copy = kmalloc(len, GFP_NOFS);
	if (!copy) {
		ntfs_index_ctx_put(icx);
		return -ENOMEM;
	}
	memcpy(copy, icx->entry, len);
	block_size = icx->block_size;
	/* Round 110: a separator's live removal promotes its successor
	 * into the slot (ntfs_index_rm_node), but no log record staged
	 * that promotion — the replay rebuilt the parent block from
	 * stale records that still carry the deleted separator, and
	 * the flush overwrote the promoted one. Stage the promotion
	 * as records, from the live bytes before the removal: delete
	 * the successor from its leaf block, then add it as a
	 * separator at the deleted entry's offset. The replay applies
	 * them in LSN order onto whatever the disk holds, and each
	 * record's own undo restores it, so a loser transaction
	 * un-promotes exactly. When the promotion is unstageable (it
	 * would split the parent even after the round-135
	 * in-staging split, or the successor lookup itself fails)
	 * this fails here, before any record is staged, and the
	 * unlink proceeds unjournaled. */
	if (icx->entry->flags & INDEX_ENTRY_NODE) {
		err = ntfs_index_separator_successor(icx, &leaf_vcn, &leaf_off,
						     &leaf_entry, &promoted,
						     &leaf_freed);
		if (err == -ENOSPC) {
			/* Round 135 (G66 SPLIT): the promotion would
			 * split the parent. Split it live, in staging,
			 * and stage the split (whole-block records) —
			 * then re-derive the promotion against the
			 * post-split layout below. Round 139 (G66
			 * BOTH): this covers the leaf_freed case too —
			 * the leaf is a descendant of the split
			 * parent, untouched by the split, so the
			 * re-derived call reports it (and its location)
			 * again and the leaf-free staging below
			 * applies. Round 140: the re-derived successor
			 * can still report -ENOSPC after one split —
			 * the successor is longer than the separator
			 * and the parent is still too full, or the
			 * split was lopsided and the separator landed
			 * in a still-nearly-full half — so loop split
			 * + re-lookup + re-derive until the promotion
			 * derives cleanly, staging once at the end
			 * from the pre-split snapshot (the diff
			 * machinery is generic over begin->live
			 * state). Bounded by R135_MAX_ANC; each
			 * iteration splits the block now holding the
			 * separator. */
			struct r135_split_snap snap;
			int outer;

			/* The writer attr first: the split staging
			 * needs its id for the block records. */
			err = ntfs_log_writer_open_attr(
				u->vol->log_writer,
				AT_INDEX_ALLOCATION,
				dir_ni->mft_no,
				le16_to_cpu(dir_mrec->sequence_number),
				I30, 4, &attr_id);
			if (err) {
				ntfs_index_ctx_put(icx);
				kfree(copy);
				return err;
			}
			err = ntfs_log_writer_set_bytes_per_index(
				u->vol->log_writer, attr_id, block_size);
			if (err) {
				ntfs_index_ctx_put(icx);
				kfree(copy);
				return err;
			}
			split_opened_attr = true;
			err = r135_snapshot_split(dir_ni, dir_mrec, icx,
						  &snap);
			if (err) {
				ntfs_index_ctx_put(icx);
				kfree(copy);
				return err;
			}
			/* The live split, retried on -EAGAIN: that
			 * return means a cascade level was split (or
			 * the root was reparented) but P itself was
			 * not — the new block it allocated was freed
			 * again, so the next attempt reuses its VCN.
			 * The live removal retries the same way (via
			 * ntfs_index_remove). Bounded by the tree
			 * height; the snapshot above still describes
			 * the begin state, and the diff below captures
			 * every level the retries split — and every
			 * outer-loop split, since staging runs once
			 * at the end. */
			for (outer = 0; outer < R135_MAX_ANC; outer++) {
				{
					int tries;

					for (tries = 0; ; tries++) {
						err = ntfs_index_split_block(icx);
						if (err != -EAGAIN)
							break;
						if (tries >= R135_MAX_ANC) {
							err = -EAGAIN;
							break;
						}
						ntfs_index_ctx_put(icx);
						icx = ntfs_index_ctx_get(dir_ni,
									 I30, 4);
						if (!icx) {
							r135_free_snap(&snap);
							kfree(copy);
							return -ENOMEM;
						}
						err = ntfs_index_lookup(fn, fn_len,
									icx);
						if (err || icx->is_in_root ||
						    !icx->ib || !icx->ia_ni) {
							r135_free_snap(&snap);
							ntfs_index_ctx_put(icx);
							kfree(copy);
							return err ? err : -ENOENT;
						}
					}
				}
				if (err) {
					r135_free_snap(&snap);
					ntfs_index_ctx_put(icx);
					kfree(copy);
					return err;
				}
				/* The separator moved (P' or the new
				 * block): re-look it up and re-derive
				 * the promotion against the post-split
				 * layout. A -ENOSPC here loops: the next
				 * iteration splits the block now holding
				 * the separator. */
				ntfs_index_ctx_put(icx);
				kfree(copy);
				copy = NULL;
				icx = ntfs_index_ctx_get(dir_ni, I30, 4);
				if (!icx) {
					r135_free_snap(&snap);
					return -ENOMEM;
				}
				err = ntfs_index_lookup(fn, fn_len, icx);
				if (err || !icx->entry) {
					r135_free_snap(&snap);
					ntfs_index_ctx_put(icx);
					return err ? err : -ENOENT;
				}
				if (icx->is_in_root) {
					/* Round 141 (Shape-B): the split
					 * moved the separator up into the
					 * $INDEX_ROOT. Derive the promotion
					 * for the root entry
					 * (separator_successor accepts root
					 * entries since this round) and gate
					 * on the root record's free space —
					 * the promoted entry must fit there,
					 * since the live removal grows the
					 * root value in its record rather
					 * than splitting it. Without room the
					 * live removal reparents the root
					 * instead, which this staging cannot
					 * describe: abort unjournaled, as
					 * before. */
					err = ntfs_index_separator_successor(
						icx, &leaf_vcn, &leaf_off,
						&leaf_entry, &promoted,
						&leaf_freed);
					if (err) {
						r135_free_snap(&snap);
						ntfs_index_ctx_put(icx);
						kfree(copy);
						return err;
					}
					err = r141_check_root_room(
						dir_ni, dir_mrec, promoted,
						icx->entry);
					if (err) {
						r135_free_snap(&snap);
						ntfs_index_ctx_put(icx);
						kfree(copy);
						kfree(leaf_entry);
						kfree(promoted);
						return err;
					}
					in_root = true;
					break;
				}
				if (!icx->ib || !icx->ia_ni) {
					r135_free_snap(&snap);
					ntfs_index_ctx_put(icx);
					return -ENOENT;
				}
				block_vcn = le64_to_cpu(icx->ib->index_block_vcn);
				len = le16_to_cpu(icx->entry->length);
				entry_off = (u16)((const u8 *)icx->entry -
						  (const u8 *)icx->ib);
				copy = kmalloc(len, GFP_NOFS);
				if (!copy) {
					r135_free_snap(&snap);
					ntfs_index_ctx_put(icx);
					return -ENOMEM;
				}
				memcpy(copy, icx->entry, len);
				err = ntfs_index_separator_successor(icx, &leaf_vcn,
								     &leaf_off,
								     &leaf_entry,
								     &promoted,
								     &leaf_freed);
				if (err != -ENOSPC)
					break;
			}
			if (err) {
				r135_free_snap(&snap);
				ntfs_index_ctx_put(icx);
				kfree(copy);
				return err;
			}
			err = r135_stage_split(u, dir_ni, dir_mrec, icx,
					       attr_id, &snap);
			r135_free_snap(&snap);
			if (err) {
				ntfs_index_ctx_put(icx);
				kfree(copy);
				return err;
			}
			if (in_root) {
				/* Round 141 (Shape-B): the separator now
				 * sits in the root — stage its promotion
				 * against the root instead of the
				 * $INDEX_ALLOCATION block the code below
				 * addresses. */
				err = r141_stage_root_promotion(
					u, dir_ni, dir_mrec, icx,
					fn, fn_len, attr_id,
					leaf_vcn, leaf_off, leaf_entry,
					promoted, leaf_freed, block_size);
				ntfs_index_ctx_put(icx);
				kfree(copy);
				kfree(next_entry_copy);
				kfree(leaf_entry);
				kfree(promoted);
				return err;
			}
		}
		if (err) {
			ntfs_index_ctx_put(icx);
			kfree(copy);
			return err;
		}
		if (leaf_freed) {
			/* The entry after the separator in the parent
			 * pointed at the leaf being freed; delete it
			 * (at the higher offset) first, so the separator
			 * and promoted offsets below stay valid. Copy
			 * it now — the context (and its block buffer)
			 * is released below, before staging. The next
			 * entry is the separator plus its length
			 * (ntfs_ie_get_next is static to index.c). */
			struct index_entry *next;
			u32 next_off32;
			next = (struct index_entry *)((const u8 *)icx->entry + len);
			next_off32 = (u32)((const u8 *)next -
					(const u8 *)icx->ib);
			if (next_off32 >= le32_to_cpu(icx->ib->index.index_length) ||
			    (next->flags & INDEX_ENTRY_END)) {
				/* The separator was the parent's last
				 * entry: no next entry to remove (the
				 * parent's END marker replaces it on the
				 * live side). */
				next_entry_len = 0;
			} else {
				next_entry_len =
					le16_to_cpu(next->length);
				next_entry_off = (u16)((const u8 *)next -
						(const u8 *)icx->ib);
				next_entry_copy = kmalloc(next_entry_len,
							  GFP_NOFS);
				if (!next_entry_copy) {
					ntfs_index_ctx_put(icx);
					kfree(copy);
					kfree(leaf_entry);
					kfree(promoted);
					return -ENOMEM;
				}
				memcpy(next_entry_copy, next,
				       next_entry_len);
			}
			if (next_entry_len == 0) {
				/* Round 165: the separator was the
				 * parent's last entry — the entry after
				 * it is END, so the parent entry pointing
				 * at the freed leaf is END itself (the
				 * reparent_end shape). The child the
				 * demoted successor lands in is the
				 * separator's own subvcn. */
				reparent_end = true;
				reparent_child_vcn = le64_to_cpu(
					*(const __le64 *)
					((const u8 *)copy + len - 8));
			}
		}
		/* The leaf block's disk location, via the same runs. */
		err = attr_coords(u->vol, icx->ia_ni,
				  (u64)leaf_vcn * (u64)block_size,
				  &leaf_target_vcn, &leaf_cluster_off,
				  &leaf_page_lcn);
		if (err) {
			ntfs_index_ctx_put(icx);
			kfree(copy);
			kfree(leaf_entry);
			kfree(promoted);
			return err;
		}
	} else {
		/* Round 164: the entry is a plain entry in an
		 * $INDEX_ALLOCATION block. If it is its leaf's only
		 * entry, the live removal frees the leaf and demotes
		 * the parent entry pointing at it into the next leaf
		 * — stage that transformation too (see
		 * ntfs_index_leaf_parent_entry), or the replayed
		 * image keeps a stale empty leaf allocated. */
		err = ntfs_index_leaf_parent_entry(icx, &pf_parent_vcn,
						   &pf_off, &pf_entry,
						   &pf_target_vcn,
						   &pf_parent_is_root);
		if (err == -ENOENT) {
			/* Not a leaf-free case: stage the plain
			 * delete only, as before. */
			err = 0;
		} else if (err) {
			/* Leaf-free but unstageable (the parent entry
			 * is END — the reparent_end shape): abort the
			 * transaction and let the unlink proceed
			 * unjournaled, as before. */
			ntfs_index_ctx_put(icx);
			kfree(copy);
			return err;
		} else {
			/* Round 167: the parent is the $INDEX_ROOT —
			 * stage the demotion against the root
			 * (stage_plain_root_parent, below) instead of
			 * aborting. */
			plain_leaf_freed = true;
			pf_len = le16_to_cpu(pf_entry->length);
		}
	}
	/* The block's disk location, via the $INDEX_ALLOCATION runs. */
	err = attr_coords(u->vol, icx->ia_ni,
			  block_vcn * (u64)block_size,
			  &vcn, &cluster_off, &page_lcn);
	if (err) {
		ntfs_index_ctx_put(icx);
		kfree(copy);
		kfree(pf_entry);
		kfree(next_entry_copy);
		kfree(leaf_entry);
		kfree(promoted);
		return err;
	}
	/* Open the directory's $INDEX_ALLOCATION in the writer, so the
	 * staged record has a target the replay can resolve. Skipped
	 * on the round-135 split path: the split staging already
	 * opened it (and set the bytes-per-index) above. */
	if (!split_opened_attr) {
		err = ntfs_log_writer_open_attr(u->vol->log_writer,
						AT_INDEX_ALLOCATION,
						dir_ni->mft_no,
						le16_to_cpu(dir_mrec->sequence_number),
						I30, 4, &attr_id);
		if (err) {
			ntfs_index_ctx_put(icx);
			kfree(copy);
			kfree(pf_entry);
			kfree(next_entry_copy);
			kfree(leaf_entry);
			kfree(promoted);
			return err;
		}
		err = ntfs_log_writer_set_bytes_per_index(u->vol->log_writer,
							  attr_id, block_size);
		if (err) {
			ntfs_index_ctx_put(icx);
			kfree(copy);
			kfree(pf_entry);
			kfree(next_entry_copy);
			kfree(leaf_entry);
			kfree(promoted);
			return err;
		}
	}
	if (leaf_freed && next_entry_copy) {
		/* Round 161: the live removal demotes the next entry
		 * into the next leaf (see stage_leaf_free_demotion)
		 * — stage that re-add too, or the file is orphaned
		 * on replay. The target leaf is the child of the
		 * entry after the next entry in the parent, or of
		 * the END entry. This runs before the context is
		 * released: the helper reads the target leaf and
		 * resolves its disk location through it. */
		u32 m_off = (u32)next_entry_off + next_entry_len;
		const struct index_entry *m;
		u16 m_len;
		u64 target_vcn;

		err = 0;
		if (m_off + 16 >
		    le32_to_cpu(icx->ib->index.index_length))
			err = -ENOENT;
		else {
			m = (const struct index_entry *)
				((const u8 *)icx->ib + m_off);
			if (!(m->flags & INDEX_ENTRY_NODE))
				err = -ENOENT;
			else {
				m_len = le16_to_cpu(m->length);
				if (m_len < 16 + 8 ||
				    m_off + m_len >
				    le32_to_cpu(icx->ib->index.index_length))
					err = -ENOENT;
				else {
					target_vcn = le64_to_cpu(
						*(const __le64 *)((const u8 *)m +
								  m_len - 8));
					err = stage_leaf_free_demotion(
						u, dir_ni, icx, attr_id,
						target_vcn, (u64)leaf_vcn,
						next_entry_copy, next_entry_len,
						block_size);
				}
			}
		}
		if (err) {
			ntfs_index_ctx_put(icx);
			kfree(copy);
			kfree(next_entry_copy);
			kfree(leaf_entry);
			kfree(promoted);
			return err;
		}
	}
	if (reparent_end) {
		/* Round 165: the live removal demotes the promoted
		 * successor into the separator's child tail (see
		 * stage_reparent_end_demotion) — stage that re-add
		 * too, or a later create into the child fails
		 * validation on replay and refuses the whole journal.
		 * This runs before the context is released: the
		 * helper reads the child block and resolves its disk
		 * location through it. */
		err = stage_reparent_end_demotion(u, dir_ni, icx, attr_id,
						  reparent_child_vcn,
						  leaf_entry,
						  le16_to_cpu(leaf_entry->length),
						  block_size);
		if (err) {
			ntfs_index_ctx_put(icx);
			kfree(copy);
			kfree(next_entry_copy);
			kfree(leaf_entry);
			kfree(promoted);
			return err;
		}
	}
	if (plain_leaf_freed && pf_entry) {
		/* Round 164: the live removal demotes the parent
		 * entry (pf_entry) into the next leaf — stage that
		 * re-add too, or the replayed image keeps a stale
		 * empty leaf allocated. The target leaf is the child
		 * of the entry after the parent entry in the parent,
		 * or of the END entry. The parent block's disk
		 * location is resolved here, before the context is
		 * released. The demotion Add goes on the log BEFORE
		 * the delete of the parent entry below; the replay
		 * order (Add first, then Delete) is safe because
		 * the demotion Add is idempotent (see
		 * stage_leaf_free_demotion). */
		if (pf_parent_is_root) {
			/* Round 167: the parent entry lives in the
			 * $INDEX_ROOT — the demotion Add, the bitmap
			 * clear and the root delete are all staged
			 * against the root by stage_plain_root_parent;
			 * the tail's IA delete and bitmap clear are
			 * skipped below (pf_root_done). */
			err = stage_plain_root_parent(
				u, dir_ni, dir_mrec, icx, attr_id,
				(const struct file_name_attr *)
					((const u8 *)pf_entry + 16),
				le16_to_cpu(pf_entry->key_length),
				pf_entry, pf_len, (u64)block_vcn,
				pf_target_vcn, block_size);
			if (err) {
				ntfs_index_ctx_put(icx);
				kfree(copy);
				kfree(pf_entry);
				return err;
			}
			pf_root_done = true;
		} else {
			err = attr_coords(u->vol, icx->ia_ni,
					  (u64)pf_parent_vcn * (u64)block_size,
					  &pf_vcn, &pf_cluster_off, &pf_page_lcn);
			if (err) {
				ntfs_index_ctx_put(icx);
				kfree(copy);
				kfree(pf_entry);
				return err;
			}
			err = stage_leaf_free_demotion(u, dir_ni, icx, attr_id,
						       pf_target_vcn,
						       (u64)block_vcn,
						       pf_entry, pf_len, block_size);
			if (err) {
				ntfs_index_ctx_put(icx);
				kfree(copy);
				kfree(pf_entry);
				return err;
			}
		}
	}
	ntfs_index_ctx_put(icx);
	if (leaf_freed && next_entry_copy) {
		/* Delete the next entry (the one that pointed at the
		 * freed leaf) first — it sits at a higher offset than
		 * the separator, so this does not shift any staged
		 * offset below. */
		err = ntfs_log_txn_delete_index_allocation(u->t, attr_id,
							   vcn, cluster_off,
							   page_lcn,
							   0, next_entry_off,
							   next_entry_copy,
							   next_entry_len);
		kfree(next_entry_copy);
		next_entry_copy = NULL;
		if (err)
			goto out_promotion;
	}
	if (plain_leaf_freed && pf_entry && !pf_root_done) {
		/* Round 164: delete the parent entry (it pointed at
		 * the freed leaf) from its $IA block — the demotion
		 * Add above already staged the re-add. (Round 167:
		 * the root-parent delete was already staged by
		 * stage_plain_root_parent.) */
		err = ntfs_log_txn_delete_index_allocation(u->t, attr_id,
							   pf_vcn,
							   pf_cluster_off,
							   pf_page_lcn,
							   0, pf_off,
							   pf_entry, pf_len);
		kfree(pf_entry);
		pf_entry = NULL;
		if (err)
			goto out_promotion;
	}
	if (reparent_end) {
		/* Round 165: repoint the parent's END entry at the
		 * separator's child (its VCN was the freed leaf).
		 * Staged BEFORE the separator delete below: END
		 * sits at entry_off + len while the separator is
		 * still present, and the delete shifts it down —
		 * staging the repoint after the delete would aim at
		 * the wrong offset. */
		err = ntfs_log_txn_set_index_entry_vcn_allocation(
			u->t, attr_id, vcn, cluster_off, page_lcn, 0,
			(u16)(entry_off + len),
			reparent_child_vcn, (u64)leaf_vcn);
		if (err) {
			kfree(copy);
			copy = NULL;
			goto out_promotion;
		}
	}
	err = ntfs_log_txn_delete_index_allocation(u->t, attr_id,
						   vcn, cluster_off, page_lcn,
						   0, entry_off,
						   copy, len);
	kfree(copy);
	copy = NULL;
	if (err)
		goto out_promotion;
	if (promoted) {
		/* Round 110: the staged promotion (see above) — the
		 * successor leaves its leaf, then re-appears as the
		 * separator at the deleted entry's offset. */
		err = ntfs_log_txn_delete_index_allocation(u->t, attr_id,
							   leaf_target_vcn,
							   leaf_cluster_off,
							   leaf_page_lcn,
							   0, leaf_off,
							   leaf_entry,
							   le16_to_cpu(leaf_entry->length));
		if (err)
			goto out_promotion;
		if (!reparent_end) {
			err = ntfs_log_txn_add_index_allocation(u->t, attr_id,
								vcn, cluster_off, page_lcn,
								0, entry_off,
								promoted,
								le16_to_cpu(promoted->length));
			if (err)
				goto out_promotion;
		}
		/* Round 165: in the reparent_end shape the live
		 * removal takes the promoted successor back out of
		 * the parent (ntfs_ih_reparent_end + takeout) and
		 * demotes it into the child's tail — the demotion
		 * Add above already staged that re-add, so the
		 * promotion Add is skipped here: staging it would
		 * leave the successor duplicated (a separator in
		 * the parent and a plain entry in the child). */
		record_unlink_stamp_ib(u, dir_ni->mft_no, (u64)leaf_vcn,
				       block_size);
	}
	if ((leaf_freed || plain_leaf_freed) && !pf_root_done) {
		/* The leaf is now empty in the replayed state — free
		 * it, matching the live removal, by clearing its bit
		 * in the directory's $IA $BITMAP. The separator case
		 * frees the successor's leaf; the plain case (round
		 * 164) frees the entry's own leaf. (Round 167: the
		 * root-parent bitmap clear was already staged first
		 * by stage_plain_root_parent.) */
		err = stage_ia_bitmap_clear_leaf(u, dir_ni, dir_mrec,
						 leaf_freed ? (u64)leaf_vcn :
						 (u64)block_vcn);
		if (err)
			goto out_promotion;
	}
	if (!err) {
		record_unlink_stamp_ib(u, dir_ni->mft_no, block_vcn,
				       block_size);
		if (plain_leaf_freed && !pf_parent_is_root)
			record_unlink_stamp_ib(u, dir_ni->mft_no,
					       (u64)pf_parent_vcn, block_size);
	}
out_promotion:
	kfree(pf_entry);
	kfree(next_entry_copy);
	kfree(leaf_entry);
	kfree(promoted);
	return err;
}

int ntfs_journal_unlink_stage_index(struct ntfs_journal_unlink *u,
				    struct ntfs_inode *dir_ni,
				    const struct file_name_attr *fn,
				    u32 fn_len)
{
	struct mft_record *dir_mrec;
	const struct mft_record *root_mrec;
	const struct attr_record *a_root = NULL;
	struct ntfs_attr_search_ctx *root_ctx = NULL;
	const struct index_entry *e = NULL;
	u16 attr_off = 0;
	u8 *copy;
	u32 len = 0;
	u64 vcn, page_lcn, root_mft_no = 0;
	u16 cluster_off, entry_off = 0;
	int err;

	if (!u)
		return -EINVAL;
	dir_mrec = map_mft_record(dir_ni);
	if (IS_ERR(dir_mrec))
		return -ENOENT;
	/* Round 266 (R261 phase 1): resolve the $INDEX_ROOT through
	 * the $ATTRIBUTE_LIST — it may live in an extent record, and
	 * the plain-entry delete below must address that record (and
	 * stamp it at commit), not the directory's base record. The
	 * separator path (r142_stage_root_sep) resolves the root
	 * itself; this resolution only decides which shape the
	 * entry is. */
	err = resolve_index_root(dir_ni, dir_mrec, &a_root, &attr_off,
				 &root_mft_no, &root_ctx);
	if (err)
		goto out;
	root_mrec = root_ctx ? root_ctx->mrec : dir_mrec;
	err = find_index_entry_by_key(root_mrec, fn, fn_len, &attr_off,
				      &entry_off, &len, &e);
	if (err == -ENOENT) {
		if (root_ctx) {
			ntfs_attr_put_search_ctx(root_ctx);
			root_ctx = NULL;
		}
		/* Round 109: the entry is not in the root — it lives
		 * in an $INDEX_ALLOCATION block. Stage the delete
		 * against that block. Any failure here aborts the
		 * transaction and the unlink proceeds unjournaled,
		 * as before. */
		err = stage_unlink_index_allocation(u, dir_ni, dir_mrec,
						    fn, fn_len);
		goto out;
	}
	if (err)
		goto out;
	if (e->flags & INDEX_ENTRY_NODE) {
		/* Round 142: the entry in the root is a separator — the
		 * live removal promotes its successor into the slot
		 * (ntfs_index_rm_node), but the plain delete below
		 * stages no promotion, so after replay the separator
		 * is gone, its child is orphaned, and every file in
		 * that child's key range is unreachable by name
		 * (ntfsck reports them orphaned). Stage the promotion
		 * against the root instead, or abort unjournaled if it
		 * cannot be staged. The collation pre-check mirrors
		 * stage_unlink_index_allocation: a name the filename
		 * collation rejects makes ntfs_index_lookup call
		 * ntfs_error, which remounts the volume read-only. */
		struct ntfs_index_context *icx;

		if (root_ctx) {
			ntfs_attr_put_search_ctx(root_ctx);
			root_ctx = NULL;
		}
		if (ntfs_collate(dir_ni->vol, COLLATION_FILE_NAME,
				 fn, fn_len, fn, fn_len) == -EINVAL) {
			err = -ENOENT;
			goto out;
		}
		icx = ntfs_index_ctx_get(dir_ni, I30, 4);
		if (!icx) {
			err = -ENOMEM;
			goto out;
		}
		err = ntfs_index_lookup(fn, fn_len, icx);
		if (err || !icx->is_in_root || !icx->entry ||
		    !(icx->entry->flags & INDEX_ENTRY_NODE)) {
			ntfs_index_ctx_put(icx);
			if (!err)
				err = -ENOENT;
			goto out;
		}
		err = r142_stage_root_sep(u, dir_ni, dir_mrec, icx,
					  fn, fn_len, icx->block_size);
		ntfs_index_ctx_put(icx);
		goto out;
	}
	copy = kmalloc(len, GFP_NOFS);
	if (!copy) {
		err = -ENOMEM;
		goto out;
	}
	memcpy(copy, e, len);
	err = mft_coords(u->vol, root_mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (!err && root_ctx) {
		/* Extent root: stamp its MR_LSN at commit (round
		 * 263 slots); without a full mref the delete would
		 * be unstamped, so fail closed instead. */
		if (!root_ctx->al_entry)
			err = -ENOENT;
		else
			record_root_stamp(u, dir_ni->mft_no,
				le64_to_cpu(root_ctx->al_entry->mft_reference));
	}
	if (!err)
		err = ntfs_log_txn_delete_index_root(u->t,
						     u->vol->log_mft_data_attr,
						     vcn, cluster_off, page_lcn,
						     attr_off, entry_off,
						     copy, len);
	kfree(copy);
out:
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	unmap_mft_record(dir_ni);
	return err;
}

int ntfs_journal_unlink_stage_attr(struct ntfs_journal_unlink *u,
				   struct ntfs_inode *ni,
				   struct ntfs_attr_search_ctx *actx)
{
	const struct attr_record *a;
	u8 *copy;
	u32 len;
	u64 vcn, page_lcn;
	u16 cluster_off, off;
	int err;

	if (!u)
		return -EINVAL;
	/*
	 * The attribute must live in the base record of the inode
	 * being deleted: the delete records address it by its offset
	 * in that record, and an extent record would need the
	 * extent's own coordinates. $FILE_NAME attributes live in
	 * the base record in practice; anything else proceeds
	 * unjournaled.
	 *
	 * The test is actx->ntfs_ino, not actx->base_mrec: the
	 * search context only fills base_ntfs_ino/base_mrec on the
	 * external (attribute-list) path, so for a plain file
	 * without an $ATTRIBUTE_LIST base_mrec stays NULL and a
	 * base_mrec comparison rejects every attribute. The
	 * context's ntfs_ino is the base inode while the search
	 * stays in the base record and switches to the extent inode
	 * when it walks into one, so ntfs_ino == ni is exactly
	 * "found in the base record".
	 */
	if (actx->ntfs_ino != ni)
		return -ENOENT;
	/*
	 * Round 274: snapshot a listed delete target's
	 * $ATTRIBUTE_LIST before the removal shrinks it, so
	 * ntfs_journal_unlink_stage_list_shrink can stage the
	 * shrink after this DeleteAttribute. Skipped when the
	 * carrier already holds the moved-file snapshot for
	 * this inode (the rename old-name delete: stage_link /
	 * stage_list_final describe that list). A snapshot
	 * failure fails closed here, before anything is
	 * staged for this attribute: the caller aborts and
	 * the force-write gate lands the delete.
	 */
	if ((NInoAttrList(ni) || ni->attr_list) &&
	    u->list_mft_no != ni->mft_no) {
		int serr;

		kfree(u->del_list_old);
		u->del_list_old = NULL;
		u->del_list_old_len = 0;
		kfree(u->del_list_la_old);
		u->del_list_la_old = NULL;
		u->del_list_la_old_len = 0;
		u->del_list_mft_no = 0;
		serr = snapshot_attr_list(ni, actx->mrec,
					  &u->del_list_old,
					  &u->del_list_old_len,
					  &u->del_list_la_old,
					  &u->del_list_la_old_len);
		if (serr)
			return serr;
		u->del_list_mft_no = ni->mft_no;
	}
	a = actx->attr;
	off = (u16)((const u8 *)a - (const u8 *)actx->mrec);
	len = le32_to_cpu(a->length);
	if (len < 8 || off + len > le32_to_cpu(actx->mrec->bytes_in_use))
		return -EINVAL;
	copy = kmalloc(len, GFP_NOFS);
	if (!copy)
		return -ENOMEM;
	memcpy(copy, a, len);
	err = mft_coords(u->vol, ni->mft_no,
			 &vcn, &cluster_off, &page_lcn);
	if (!err)
		err = ntfs_log_txn_delete_attr(u->t,
					       u->vol->log_mft_data_attr,
					       vcn, cluster_off, page_lcn,
					       off, copy, len);
	kfree(copy);
	return err;
}

/*
 * Round 274: stage the delete target's $ATTRIBUTE_LIST
 * shrink (pre-delete snapshot from stage_attr -> live list)
 * after the $FILE_NAME DeleteAttribute, whose offset is
 * valid only against the pre-shrink layout
 * (stage_xattr_list_update's ordering rule, as in
 * stage_list_final). Call from ntfs_delete after the
 * removal, only when the link count stays above 0: at 0
 * the record free is staged instead and the list dies
 * with the record. No snapshot (unlisted target, or the
 * moved file's old-name delete) no-ops. A collapsed list
 * (the removal dropped the list attribute entirely), a
 * form/pairs change, or a different inode fails closed:
 * the caller aborts the transaction and the force-write
 * gate lands the delete.
 */
int ntfs_journal_unlink_stage_list_shrink(struct ntfs_journal_unlink *u,
					  struct ntfs_inode *ni)
{
	struct mft_record *mrec;
	const struct attr_record *la;
	u16 la_off = 0;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (!u)
		return -EINVAL;
	if (!u->del_list_old)
		return 0;
	if (u->del_list_mft_no != ni->mft_no || !ni->attr_list)
		return -ENOENT;
	mrec = map_mft_record(ni);
	if (IS_ERR(mrec))
		return -ENOENT;
	la = find_attr(mrec, AT_ATTRIBUTE_LIST, NULL, 0, &la_off);
	if (list_header_ok(u->del_list_la_old,
			   u->del_list_la_old_len, la)) {
		unmap_mft_record(ni);
		return -ENOENT;
	}
	err = mft_coords(u->vol, ni->mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (!err)
		err = stage_xattr_list_update(u->vol, u->t, ni, mrec,
					      vcn, cluster_off,
					      page_lcn, u->del_list_old,
					      u->del_list_old_len);
	unmap_mft_record(ni);
	if (!err) {
		/* Consumed: a DOS+WIN32 pair re-snapshots in
		 * stage_attr for the second removal. */
		kfree(u->del_list_old);
		u->del_list_old = NULL;
		u->del_list_old_len = 0;
		kfree(u->del_list_la_old);
		u->del_list_la_old = NULL;
		u->del_list_la_old_len = 0;
		u->del_list_mft_no = 0;
	}
	return err;
}

/*
 * Stage one record's free: a Deallocate record (redo clears IN_USE
 * and bumps the sequence number, undo restores the record bytes)
 * and a ClearBits record for its $MFT bitmap bit (redo clears, undo
 * sets). @rec is the record bytes as they stand now; @rec_len is
 * their used length.
 */
static int stage_one_free_txn(ntfs_log_txn_t *t,
			      struct ntfs_volume *vol, u64 mft_no,
			      const void *rec, u32 rec_len)
{
	u64 vcn, page_lcn, bvcn, bpage_lcn;
	u16 cluster_off, bcluster_off;
	int err;

	err = mft_coords(vol, mft_no, &vcn, &cluster_off, &page_lcn);
	if (err)
		return err;
	err = ntfs_log_txn_deallocate_record(t, vol->log_mft_data_attr,
					     vcn, cluster_off, page_lcn,
					     rec, rec_len);
	if (err)
		return err;
	err = bitmap_coords(vol, mft_no, &bvcn, &bcluster_off, &bpage_lcn);
	if (err)
		return err;
	return ntfs_log_txn_set_bitmap(t, vol->log_mft_bitmap_attr,
				       bvcn, bcluster_off, bpage_lcn,
				       (u32)mft_no, 1, false);
}

static int stage_one_free(struct ntfs_journal_unlink *u,
			  struct ntfs_volume *vol, u64 mft_no,
			  const void *rec, u32 rec_len)
{
	return stage_one_free_txn(u->t, vol, mft_no, rec, rec_len);
}

/*
 * Round 258: stage volume-$Bitmap ClearBits for every cluster a
 * record's non-resident attributes own. The unlink transaction
 * staged the index delete, the $FILE_NAME delete and the record
 * Deallocates, but the clusters themselves are freed at evict,
 * outside the transaction — a crash after the commit and before
 * the bitmap page flushed replayed to a volume whose $Bitmap
 * still marked the dead file's clusters used (ntfsck cluster
 * bitmap mismatch; the clusters leak). Staging the clears here,
 * from the live mapping pairs, makes the transaction describe
 * the whole removal; the undo SetBits restore them for a loser.
 * Holes (sparse/compressed, lcn < 0) own no clusters. The run
 * budget bounds the transaction size: a file fragmented past it
 * fails staging, the unlink proceeds unjournaled, and the
 * op-end force-write lands the clears instead.
 */
#define R258_MAX_CLEAR_RUNS 512
static int stage_record_cluster_clears(struct ntfs_journal_unlink *u,
				       const struct mft_record *m,
				       int *budget)
{
	u16 off = le16_to_cpu(m->attrs_offset);
	u32 used = le32_to_cpu(m->bytes_in_use);

	while ((u32)off + 8 <= used) {
		const struct attr_record *a =
			(const struct attr_record *)((const u8 *)m + off);
		u32 len;
		struct runlist_element *rl;
		size_t count = 0, i;
		int err = 0;

		if (a->type == AT_END)
			break;
		len = le32_to_cpu(a->length);
		if (len < 8 || off + len > used)
			return -ENOENT;
		if (!a->non_resident) {
			off += (u16)len;
			continue;
		}
		rl = ntfs_mapping_pairs_decompress(u->vol, a, NULL,
						   &count);
		if (IS_ERR(rl))
			return -ENOENT;
		for (i = 0; rl[i].length; i++) {
			if (rl[i].lcn < 0)
				continue;
			if (--*budget < 0) {
				err = -ENOENT;
				break;
			}
			err = stage_bitmap_range_txn(u->vol, u->t,
						     (u64)rl[i].lcn,
						     (u64)rl[i].length,
						     false);
			if (err)
				break;
		}
		kvfree(rl);
		if (err)
			return err;
		off += (u16)len;
	}
	return 0;
}

int ntfs_journal_unlink_stage_free(struct ntfs_journal_unlink *u,
				   struct ntfs_inode *ni,
				   const struct mft_record *mrec)
{
	int err, i, n;
	u32 len;
	int budget = R258_MAX_CLEAR_RUNS;

	if (!u || !mrec)
		return -EINVAL;
	/*
	 * The base record first, in its post-delete state: the
	 * $FILE_NAME is already gone and the link count is 0, so the
	 * Deallocate undo (Initialize with these bytes) restores
	 * exactly this state and the DeleteAttribute undo then
	 * re-adds the $FILE_NAME once — the two undos compose
	 * instead of duplicating it. Then the extent records, whose
	 * bytes are final already (the unlink touches only the base
	 * record and the parent's index).
	 */
	len = le32_to_cpu(mrec->bytes_in_use);
	if (len < (u32)sizeof(struct mft_record) ||
	    len > ni->vol->mft_record_size)
		return -EINVAL;
	/* Round 258: the clusters first (see
	 * stage_record_cluster_clears), then the Deallocate. */
	err = stage_record_cluster_clears(u, mrec, &budget);
	if (err)
		return err;
	err = stage_one_free(u, ni->vol, ni->mft_no, mrec, len);
	if (err)
		return err;
	n = ni->nr_extents;
	if (n < 0)
		n = 0;
	for (i = 0; i < n && !err; i++) {
		struct ntfs_inode *ext = ni->ext.extent_ntfs_inos[i];
		struct mft_record *em;
		u32 elen;

		if (!ext)
			continue;
		em = map_mft_record(ext);
		if (IS_ERR(em)) {
			err = PTR_ERR(em);
			break;
		}
		elen = le32_to_cpu(em->bytes_in_use);
		if (elen < (u32)sizeof(struct mft_record) ||
		    elen > ni->vol->mft_record_size)
			err = -EINVAL;
		else {
			err = stage_record_cluster_clears(u, em,
							  &budget);
			if (!err)
				err = stage_one_free(u, ni->vol,
						     ext->mft_no, em,
						     elen);
		}
		unmap_mft_record(ext);
	}
	return err;
}

/*
 * Stage the $R index entry removal for a reparse point whose link
 * count just hit 0: a DeleteIndexEntryRoot record for the entry in
 * $Reparse's $INDEX_ROOT, found by (tag, file_id). Call from
 * ntfs_delete in the link-count-0 branch, before
 * ntfs_delete_reparse_index removes the entry — the staging reads
 * the live bytes, and the entry is gone afterwards. The tag comes
 * from the file's own record (its $REPARSE_POINT value): ni->flags
 * is the authority for whether the file IS a reparse point, but
 * ni->reparse_tag is only populated by the readlink path, so it
 * cannot be trusted here. The $REPARSE_POINT attribute itself needs
 * no record: the record free staged after this (stage_free) carries
 * the whole post-delete record, and the attribute dies with the
 * record. The commit stamps MR_LSN into $Reparse's record too
 * (u->reparse_mft_no), so the replay skips this record — its delete
 * is offset-based and would otherwise excise whatever bytes sit at
 * that offset after a re-application. Returns -ENOENT when the entry
 * is not in the root (it lives in an $INDEX_ALLOCATION block) or the
 * file carries no $REPARSE_POINT attribute; the caller then aborts
 * and proceeds unjournaled. A file that is not a reparse point
 * stages nothing and returns 0.
 */
int ntfs_journal_unlink_stage_reparse(struct ntfs_journal_unlink *u,
				      struct ntfs_inode *ni)
{
	struct inode *rp_vi;
	struct ntfs_inode *rp_ni;
	struct mft_record *mrec, *rp_mrec;
	const struct attr_record *a;
	const struct index_entry *e = NULL;
	u64 reparse_mft_no, vcn, page_lcn, file_id;
	u16 cluster_off, attr_off = 0, entry_off = 0;
	u16 rp_off = 0;
	__le32 tag;
	u8 *copy;
	u32 len = 0;
	int err;

	if (!u)
		return -EINVAL;
	/* Not a reparse point: ntfs_delete removes no $R entry. */
	if (!(ni->flags & FILE_ATTR_REPARSE_POINT))
		return 0;
	mrec = map_mft_record(ni);
	if (IS_ERR(mrec))
		return -ENOENT;
	a = find_attr(mrec, AT_REPARSE_POINT, NULL, 0, &rp_off);
	if (!a || a->non_resident) {
		err = -ENOENT;
		goto out_unmap;
	}
	/* The tag is the first 4 bytes of the reparse value. */
	if (le16_to_cpu(a->data.resident.value_offset) + sizeof(tag) >
	    le32_to_cpu(a->data.resident.value_length)) {
		err = -ENOENT;
		goto out_unmap;
	}
	tag = *(const __le32 *)((const u8 *)a +
		le16_to_cpu(a->data.resident.value_offset));
	file_id = MK_MREF(ni->mft_no, ni->seq_no);

	err = ntfs_reparse_mft_no(ni->vol, &reparse_mft_no);
	if (err) {
		err = -ENOENT;
		goto out_unmap;
	}
	rp_vi = ntfs_iget(ni->vol->sb, reparse_mft_no);
	if (IS_ERR(rp_vi)) {
		err = -ENOENT;
		goto out_unmap;
	}
	rp_ni = NTFS_I(rp_vi);
	mutex_lock_nested(&rp_ni->mrec_lock, NTFS_EXTEND_MUTEX_PARENT);
	rp_mrec = map_mft_record(rp_ni);
	if (!rp_mrec) {
		err = -ENOENT;
		goto out_unlock;
	}
	err = find_reparse_index_entry(rp_mrec, tag, file_id,
				       &attr_off, &entry_off, &len, &e);
	if (err)
		goto out_rp_unmap;
	copy = kmalloc(len, GFP_NOFS);
	if (!copy) {
		err = -ENOMEM;
		goto out_rp_unmap;
	}
	memcpy(copy, e, len);
	err = mft_coords(ni->vol, reparse_mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (!err)
		err = ntfs_log_txn_delete_index_root(u->t,
						     ni->vol->log_mft_data_attr,
						     vcn, cluster_off, page_lcn,
						     attr_off, entry_off,
						     copy, len);
	kfree(copy);
	if (err)
		goto out_rp_unmap;
	/* The commit stamps this record's MR_LSN, so the replay skips
	 * the $R removal record. */
	u->reparse_mft_no = reparse_mft_no;
out_rp_unmap:
	unmap_mft_record(rp_ni);
out_unlock:
	mutex_unlock(&rp_ni->mrec_lock);
	iput(rp_vi);
out_unmap:
	unmap_mft_record(ni);
	return err;
}

/* ---- rename (Phase 3) ---------------------------------------------------- */

/*
 * Find the $FILE_NAME attribute in the base record @m whose value's
 * file_name matches (@name, @name_len) and whose parent is
 * @parent_mref. find_attr returns the first $FILE_NAME, but a
 * hard-linked inode carries several, and a cross-directory rename
 * to the same name briefly carries two $FILE_NAMEs with the same
 * name and different parents — the new link is the one with this
 * name AND this parent. Returns NULL when no such attribute is in
 * the base record (it went to an extent) or the record is corrupt.
 */
static const struct attr_record *find_file_name_attr(const struct mft_record *m,
						     const __le16 *name, u8 name_len,
						     u64 parent_mref,
						     u16 *off_out)
{
	u16 off = le16_to_cpu(m->attrs_offset);
	u32 used = le32_to_cpu(m->bytes_in_use);

	while (off + 8 <= used) {
		const struct attr_record *a =
			(const struct attr_record *)((const u8 *)m + off);
		u32 len;

		if (a->type == AT_END)
			break;
		len = le32_to_cpu(a->length);
		if (len < 8 || off + len > used)
			return NULL;
		if (a->type == AT_FILE_NAME && !a->non_resident) {
			u16 voff = le16_to_cpu(a->data.resident.value_offset);
			u32 vlen = le32_to_cpu(a->data.resident.value_length);
			const struct file_name_attr *fn;

			if (voff + sizeof(*fn) <= len && vlen >= sizeof(*fn)) {
				fn = (const struct file_name_attr *)
					((const u8 *)a + voff);
				if (MREF_LE(fn->parent_directory) == parent_mref &&
				    fn->file_name_length == name_len &&
				    sizeof(*fn) + name_len * sizeof(__le16) <= vlen &&
				    !memcmp(fn->file_name, name,
					    name_len * sizeof(__le16))) {
					if (off_out)
						*off_out = off;
					return a;
				}
			}
		}
		off += (u16)len;
	}
	return NULL;
}

/* Round 305 (R302 phase 1): the $FILE_NAME half of stage_link,
 * split out so rename-over's handover order can stage the new
 * attribute without staging a destination index Add (there is
 * none — the target entry changes hands). On success @fn_out is a
 * kmalloc'd copy of the staged $FILE_NAME value for the index
 * half; the composed helper below is unchanged for no-target
 * rename and hard link. */
static int stage_link_attr(struct ntfs_journal_unlink *u,
			   struct ntfs_inode *ni,
			   struct ntfs_inode *dir_ni,
			   const __le16 *name, u8 name_len,
			   struct file_name_attr **fn_out, u32 *fn_len_out)
{
	struct mft_record *ni_mrec;
	const struct attr_record *a;
	const struct file_name_attr *fn;
	u32 fn_len;
	u16 off = 0;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	*fn_out = NULL;
	*fn_len_out = 0;
	if (!u)
		return -EINVAL;
	/*
	 * Round 271 (the round-264 S7 shape, now journaled): a
	 * listed moved file's $ATTRIBUTE_LIST grew by one entry
	 * when the link added its $FILE_NAME. The snapshot taken
	 * inside __ntfs_link (pre-link list bytes + header) is
	 * the begin side; the grow is staged below, before the
	 * $FILE_NAME CreateAttribute, whose live offset is valid
	 * only against the post-growth layout (the ordering rule
	 * stage_xattr_list_update records). The old-name delete's
	 * shrink is staged after its DeleteAttribute by
	 * ntfs_journal_rename_stage_list_final. Without a
	 * snapshot — the file was unlisted at snapshot time and
	 * the link add converted it, or the snapshot was never
	 * taken — the shape is undescribable: fail closed, the
	 * caller aborts and the round-257 gate force-writes.
	 */
	if ((NInoAttrList(ni) || ni->attr_list) &&
	    (!u->list_old || u->list_mft_no != ni->mft_no))
		return -ENOENT;
	/*
	 * The $FILE_NAME half: find the new name's attribute in the
	 * moved record (by value, not first match) and stage a
	 * CreateAttribute carrying its bytes. The INDEXED flag on the
	 * copy is what keys the replay's link-count bump, as in the
	 * create path.
	 */
	ni_mrec = map_mft_record(ni);
	if (IS_ERR(ni_mrec))
		return -ENOENT;
	if (u->list_old) {
		const struct attr_record *la;
		u16 la_off = 0;

		la = find_attr(ni_mrec, AT_ATTRIBUTE_LIST, NULL, 0,
			       &la_off);
		if (list_header_ok(u->list_la_old, u->list_la_old_len, la)) {
			err = -ENOENT;
			goto out_ni;
		}
		err = mft_coords(u->vol, ni->mft_no, &vcn,
				 &cluster_off, &page_lcn);
		if (!err)
			err = stage_xattr_list_update(
				u->vol, u->t, ni, ni_mrec, vcn,
				cluster_off, page_lcn, u->list_old,
				u->list_old_len);
		if (err)
			goto out_ni;
		/* Capture the post-link list for the final
		 * stage's shrink diff. */
		if (!ni->attr_list || !ni->attr_list_size) {
			err = -ENOENT;
			goto out_ni;
		}
		u->list_mid = kmemdup(ni->attr_list,
				      ni->attr_list_size, GFP_NOFS);
		if (!u->list_mid) {
			err = -ENOMEM;
			goto out_ni;
		}
		u->list_mid_len = ni->attr_list_size;
	}
	a = find_file_name_attr(ni_mrec, name, name_len, dir_ni->mft_no,
				&off);
	if (!a) {
		err = -ENOENT;
		goto out_ni;
	}
	fn_len = le32_to_cpu(a->data.resident.value_length);
	fn = (const struct file_name_attr *)((const u8 *)a +
		le16_to_cpu(a->data.resident.value_offset));
	{
		u32 alen = le32_to_cpu(a->length);
		u8 *acopy = kmalloc(alen, GFP_NOFS);

		if (!acopy) {
			err = -ENOMEM;
			goto out_ni;
		}
		memcpy(acopy, a, alen);
		if (!((struct attr_record *)acopy)->non_resident)
			((struct attr_record *)acopy)->data.resident.flags |=
				RESIDENT_ATTR_IS_INDEXED;
		err = mft_coords(u->vol, ni->mft_no, &vcn, &cluster_off,
				 &page_lcn);
		if (!err)
			err = ntfs_log_txn_create_attr(u->t,
						       u->vol->log_mft_data_attr,
						       vcn, cluster_off, page_lcn,
						       off, acopy, alen);
		kfree(acopy);
		if (err)
			goto out_ni;
	}
	*fn_out = kmemdup(fn, fn_len, GFP_NOFS);
	if (!*fn_out) {
		err = -ENOMEM;
		goto out_ni;
	}
	*fn_len_out = fn_len;
	err = 0;
out_ni:
	unmap_mft_record(ni);
	return err;
}

int ntfs_journal_rename_stage_link_attr(struct ntfs_journal_unlink *u,
					struct ntfs_inode *ni,
					struct ntfs_inode *dir_ni,
					const __le16 *name, u8 name_len)
{
	struct file_name_attr *fn = NULL;
	u32 fn_len = 0;
	int err = stage_link_attr(u, ni, dir_ni, name, name_len,
				  &fn, &fn_len);

	kfree(fn);
	return err;
}

/* Round 305 (R302 phase 1): the destination-index half of
 * stage_link, split out unchanged. @fn is the new $FILE_NAME
 * value staged by stage_link_attr. */
static int stage_link_index(struct ntfs_journal_unlink *u,
			    struct ntfs_inode *dir_ni,
			    const struct file_name_attr *fn, u32 fn_len)
{
	struct mft_record *dir_mrec;
	const struct attr_record *a_root = NULL;
	const struct mft_record *root_mrec;
	struct ntfs_attr_search_ctx *root_ctx = NULL;
	const struct index_entry *e = NULL;
	u16 attr_off = 0, entry_off = 0;
	u32 len = 0;
	u8 *copy = NULL;
	u64 vcn, page_lcn, root_mft_no = 0, root_mref = 0;
	u16 cluster_off;
	int err;

	if (!u)
		return -EINVAL;
	/*
	 * The index half (round 266, R261 phase 1): the entry whose
	 * key is that $FILE_NAME value, in the new parent's index.
	 * Resolve the $INDEX_ROOT through the
	 * $ATTRIBUTE_LIST first — it may live in an extent record —
	 * and search the holding record. A root hit stages
	 * AddIndexEntryRoot against that record (recording the
	 * extent stamp when it is not the base); a miss stages a
	 * plain AddIndexEntryAllocation — or, when the snapshot
	 * says the destination had no $INDEX_ALLOCATION and the
	 * entry landed in the fresh block 0, the spill records
	 * (round 267, phase 2), or the split/cascade/reparent
	 * records (round 268, phase 3) — through the create path's
	 * snapshot-diff staging in plain-only-plus-spill-plus-split
	 * mode, so a shape its validators reject still fails
	 * closed here and the caller aborts to the round-257
	 * force-write.
	 */
	dir_mrec = map_mft_record(dir_ni);
	if (IS_ERR(dir_mrec))
		return -ENOENT;
	err = resolve_index_root(dir_ni, dir_mrec, &a_root, &attr_off,
				 &root_mft_no, &root_ctx);
	if (err)
		goto out_dir;
	root_mrec = root_ctx ? root_ctx->mrec : dir_mrec;
	if (root_ctx && root_ctx->al_entry)
		root_mref = le64_to_cpu(root_ctx->al_entry->mft_reference);
	err = find_index_entry_by_key(root_mrec, fn, fn_len, &attr_off,
				      &entry_off, &len, &e);
	if (!err && u->idx.snap_split_ok) {
		/* The destination had an $INDEX_ALLOCATION at snapshot
		 * time, so its root holds separators, not leaf
		 * entries: a root hit for the new name is the split
		 * median/separator the add just promoted (round 268,
		 * phase 3). Staging a plain root Add would miss the
		 * split; fall through to the allocation staging,
		 * which diffs against the split snapshot and stages
		 * the split records (or fails closed when the entry
		 * itself is the median and the lookup stops in the
		 * root — that shape has no leaf entry to diff). */
		err = -ENOENT;
	}
	if (!err && (e->flags & INDEX_ENTRY_NODE)) {
		/* A separator hit in the root: the add spilled (or
		 * split) and the root entry is not the leaf entry.
		 * With the root snapshot this is the spill shape —
		 * fall through to the allocation staging, which
		 * stages the spill records. Without it there is no
		 * baseline to describe the transformation. */
		if (!u->idx.snap_root_ok) {
			err = -ENOENT;
			goto out_dir;
		}
		err = -ENOENT;
	}
	if (!err) {
		if (root_mft_no != dir_ni->mft_no && !root_mref) {
			/* Extent root with no full reference to stamp:
			 * staging unstamped would let replay re-apply
			 * the Add onto the flushed extent. Fail closed. */
			err = -ENOENT;
			goto out_dir;
		}
		copy = kmalloc(len, GFP_NOFS);
		if (!copy) {
			err = -ENOMEM;
			goto out_dir;
		}
		memcpy(copy, e, len);
		if (root_ctx) {
			ntfs_attr_put_search_ctx(root_ctx);
			root_ctx = NULL;
		}
		err = mft_coords(u->vol, root_mft_no, &vcn, &cluster_off,
				 &page_lcn);
		if (!err)
			err = ntfs_log_txn_add_index_root(u->t,
							  u->vol->log_mft_data_attr,
							  vcn, cluster_off,
							  page_lcn,
							  attr_off, entry_off,
							  copy, len);
		if (!err && root_mref)
			record_root_stamp(u, dir_ni->mft_no, root_mref);
		kfree(copy);
		goto out_dir;
	}
	if (err != -ENOENT)
		goto out_dir;
	/* Not in the root: a plain $INDEX_ALLOCATION Add, a spill
	 * (root snapshot, entry in the fresh block 0), or a split.
	 * With neither snapshot there is no way to tell the shapes
	 * apart, so fail closed. */
	if (!u->idx.snap_split_ok && !u->idx.snap_root_ok) {
		err = -ENOENT;
		goto out_dir;
	}
	if (root_ctx) {
		ntfs_attr_put_search_ctx(root_ctx);
		root_ctx = NULL;
	}
	{
		struct ntfs_index_stage_ctx ictx;

		rename_index_ctx(u, &ictx);
		err = stage_index_entry_allocation(&ictx, dir_ni, dir_mrec,
						   fn, fn_len);
	}
out_dir:
	if (root_ctx)
		ntfs_attr_put_search_ctx(root_ctx);
	unmap_mft_record(dir_ni);
	return err;
}

int ntfs_journal_rename_stage_link(struct ntfs_journal_unlink *u,
				   struct ntfs_inode *ni,
				   struct ntfs_inode *dir_ni,
				   const __le16 *name, u8 name_len)
{
	struct file_name_attr *fn = NULL;
	u32 fn_len = 0;
	int err;

	err = stage_link_attr(u, ni, dir_ni, name, name_len,
			      &fn, &fn_len);
	if (!err)
		err = stage_link_index(u, dir_ni, fn, fn_len);
	kfree(fn);
	return err;
}

/*
 * Round 305 (R302 phase 2): rename-over handover staging.
 *
 * The target entry changes hands in place (ntfs_index_replace_filename),
 * so there is no index Add/Delete pair to stage. The whole holding
 * value is staged instead: UpdateResidentValue over the whole
 * $INDEX_ROOT value, or UpdateNonresidentValue with a real undo over
 * the $INDEX_ALLOCATION block's used portion — the split staging's
 * whole-block convention, no new replay opcodes. Prepare captures
 * the before image and validates the entry (key length, indexed
 * file) immediately before the live replace; stage re-locates the
 * same root/block after it, validates it is the same location, and
 * stages before -> after, registering the IB_LSN / root-extent
 * MR_LSN stamp target the rename commit already stamps. A separator
 * entry is covered as-is: its subnode pointer is inside both images
 * and unchanged by the replace.
 *
 * Any failure here is a staging failure only: the caller aborts the
 * transaction and the live handover proceeds unjournaled behind the
 * round-257 force-write. It never falls back to the legacy
 * delete-first order — preflight already chose handover, and the
 * target is still intact at prepare time.
 */
int ntfs_journal_rename_prepare_handover(struct ntfs_journal_unlink *u,
					 struct ntfs_inode *dir_ni,
					 const struct file_name_attr *fn,
					 u32 fn_len, u64 target_mft_no)
{
	struct ntfs_index_context *icx;
	int err;

	if (!u || !fn)
		return -EINVAL;
	kfree(u->handover_before);
	u->handover_before = NULL;
	u->handover_before_len = 0;
	u->handover_in_root = false;
	u->handover_dir_mft_no = dir_ni->mft_no;
	u->handover_root_mft_no = 0;
	u->handover_root_mref = 0;
	u->handover_root_attr_off = 0;
	u->handover_root_value_off = 0;
	u->handover_block_vcn = 0;
	u->handover_block_size = 0;
	/* Collation pre-check, as in the IA unlink staging: a name
	 * the filename collation rejects makes ntfs_index_lookup
	 * call ntfs_error and remount the volume read-only. */
	if (ntfs_collate(dir_ni->vol, COLLATION_FILE_NAME,
			 fn, fn_len, fn, fn_len) == -EINVAL)
		return -ENOENT;
	icx = ntfs_index_ctx_get(dir_ni, I30, 4);
	if (!icx)
		return -ENOMEM;
	err = ntfs_index_lookup(fn, fn_len, icx);
	if (err)
		goto out;
	if (!icx->entry ||
	    le16_to_cpu(icx->entry->key_length) != fn_len ||
	    MREF_LE(icx->entry->data.dir.indexed_file) != target_mft_no) {
		err = -ENOENT;
		goto out;
	}
	if (icx->is_in_root) {
		struct mft_record *dir_mrec;
		const struct attr_record *a_root = NULL;
		struct ntfs_attr_search_ctx *root_ctx = NULL;
		u16 attr_off = 0;
		u64 root_mft_no = 0;
		u32 vlen;

		dir_mrec = map_mft_record(dir_ni);
		if (IS_ERR(dir_mrec)) {
			err = -ENOENT;
			goto out;
		}
		err = resolve_index_root(dir_ni, dir_mrec, &a_root,
					 &attr_off, &root_mft_no,
					 &root_ctx);
		if (!err && (!a_root || a_root->non_resident))
			err = -ENOENT;
		if (!err) {
			vlen = le32_to_cpu(
				a_root->data.resident.value_length);
			if (!vlen || vlen > 0xffff)
				err = -ENOENT;
			else if (root_mft_no != dir_ni->mft_no &&
				 !(root_ctx && root_ctx->al_entry))
				/* Extent root with no full reference
				 * to stamp: staging unstamped would
				 * let replay re-apply the update
				 * onto the flushed extent. */
				err = -ENOENT;
			else {
				u->handover_before = kmemdup(
					(const u8 *)a_root +
					le16_to_cpu(a_root->data.resident.value_offset),
					vlen, GFP_NOFS);
				if (!u->handover_before)
					err = -ENOMEM;
				else {
					u->handover_before_len = vlen;
					u->handover_in_root = true;
					u->handover_root_mft_no = root_mft_no;
					u->handover_root_attr_off = attr_off;
					u->handover_root_value_off =
						le16_to_cpu(a_root->data.resident.value_offset);
					if (root_ctx && root_ctx->al_entry)
						u->handover_root_mref =
							le64_to_cpu(root_ctx->al_entry->mft_reference);
				}
			}
		}
		if (root_ctx)
			ntfs_attr_put_search_ctx(root_ctx);
		unmap_mft_record(dir_ni);
	} else {
		u32 used;

		if (!icx->ib || !icx->ia_ni || !icx->block_size) {
			err = -ENOENT;
			goto out;
		}
		used = (u32)offsetof(struct index_block, index) +
			le32_to_cpu(icx->ib->index.index_length);
		if (le32_to_cpu(icx->ib->magic) != LFS_MAGIC_INDX ||
		    used > icx->block_size ||
		    le32_to_cpu(icx->ib->index.index_length) <
		    le32_to_cpu(icx->ib->index.entries_offset)) {
			err = -ENOENT;
			goto out;
		}
		u->handover_before = kmemdup(icx->ib, used, GFP_NOFS);
		if (!u->handover_before) {
			err = -ENOMEM;
			goto out;
		}
		u->handover_before_len = used;
		u->handover_block_vcn =
			le64_to_cpu(icx->ib->index_block_vcn);
		u->handover_block_size = icx->block_size;
	}
out:
	ntfs_index_ctx_put(icx);
	if (err) {
		kfree(u->handover_before);
		u->handover_before = NULL;
		u->handover_before_len = 0;
	}
	return err;
}

int ntfs_journal_rename_stage_handover(struct ntfs_journal_unlink *u,
				       struct ntfs_inode *dir_ni,
				       const struct file_name_attr *fn,
				       u32 fn_len)
{
	int err;

	if (!u || !fn || !u->handover_before ||
	    u->handover_dir_mft_no != dir_ni->mft_no)
		return -EINVAL;
	if (u->handover_in_root) {
		struct mft_record *dir_mrec;
		const struct attr_record *a_root = NULL;
		struct ntfs_attr_search_ctx *root_ctx = NULL;
		u16 attr_off = 0;
		u64 root_mft_no = 0, vcn, page_lcn;
		u16 cluster_off;
		u32 vlen;

		dir_mrec = map_mft_record(dir_ni);
		if (IS_ERR(dir_mrec))
			return -ENOENT;
		err = resolve_index_root(dir_ni, dir_mrec, &a_root,
					 &attr_off, &root_mft_no,
					 &root_ctx);
		if (!err && (!a_root || a_root->non_resident))
			err = -ENOENT;
		if (!err) {
			vlen = le32_to_cpu(
				a_root->data.resident.value_length);
			if (root_mft_no != u->handover_root_mft_no ||
			    attr_off != u->handover_root_attr_off ||
			    le16_to_cpu(a_root->data.resident.value_offset) !=
			    u->handover_root_value_off ||
			    vlen != u->handover_before_len)
				err = -ENOENT;
		}
		if (!err) {
			err = mft_coords(u->vol, root_mft_no, &vcn,
					 &cluster_off, &page_lcn);
			if (!err)
				err = ntfs_log_txn_update_resident(
					u->t, u->vol->log_mft_data_attr,
					vcn, cluster_off, page_lcn,
					attr_off,
					u->handover_root_value_off,
					(const u8 *)a_root +
					u->handover_root_value_off,
					(u16)vlen,
					u->handover_before,
					(u16)u->handover_before_len);
		}
		if (!err && u->handover_root_mref)
			record_root_stamp(u, dir_ni->mft_no,
					  u->handover_root_mref);
		if (root_ctx)
			ntfs_attr_put_search_ctx(root_ctx);
		unmap_mft_record(dir_ni);
		return err;
	}
	{
		struct ntfs_index_context *icx;
		struct ntfs_index_stage_ctx ctx;
		struct mft_record *dir_mrec;
		u64 blk_lcns[16];
		u16 ncl;
		u32 attr_id, used;

		if (ntfs_collate(dir_ni->vol, COLLATION_FILE_NAME,
				 fn, fn_len, fn, fn_len) == -EINVAL)
			return -ENOENT;
		icx = ntfs_index_ctx_get(dir_ni, I30, 4);
		if (!icx)
			return -ENOMEM;
		err = ntfs_index_lookup(fn, fn_len, icx);
		if (err)
			goto out_icx;
		if (icx->is_in_root || !icx->ib || !icx->ia_ni ||
		    le64_to_cpu(icx->ib->index_block_vcn) !=
		    u->handover_block_vcn ||
		    icx->block_size != u->handover_block_size) {
			err = -ENOENT;
			goto out_icx;
		}
		used = (u32)offsetof(struct index_block, index) +
			le32_to_cpu(icx->ib->index.index_length);
		if (used != u->handover_before_len) {
			err = -ENOENT;
			goto out_icx;
		}
		ncl = (u16)(icx->block_size >>
			    u->vol->cluster_size_bits);
		if (!ncl || ncl > 16) {
			err = -ENOENT;
			goto out_icx;
		}
		dir_mrec = map_mft_record(dir_ni);
		if (IS_ERR(dir_mrec)) {
			err = -ENOENT;
			goto out_icx;
		}
		err = ntfs_log_writer_open_attr(u->vol->log_writer,
						AT_INDEX_ALLOCATION,
						dir_ni->mft_no,
						le16_to_cpu(dir_mrec->sequence_number),
						I30, 4, &attr_id);
		unmap_mft_record(dir_ni);
		if (err)
			goto out_icx;
		err = ntfs_log_writer_set_bytes_per_index(
			u->vol->log_writer, attr_id, icx->block_size);
		if (err)
			goto out_icx;
		rename_index_ctx(u, &ctx);
		err = stage_index_block_bytes(&ctx, attr_id, icx, ncl,
					      u->handover_block_vcn,
					      (const u8 *)icx->ib,
					      (u16)used,
					      u->handover_before,
					      (u16)u->handover_before_len,
					      blk_lcns);
		if (!err)
			record_unlink_stamp_ib(u, dir_ni->mft_no,
					       u->handover_block_vcn,
					       icx->block_size);
out_icx:
		ntfs_index_ctx_put(icx);
		return err;
	}
}

/*
 * Round 306 (R302 phase 3): stage the DOS/WIN32 survivor type
 * flip, design §3.5 option (b). The flip is staged explicitly —
 * whole-value update of the survivor entry's root/block plus a
 * one-byte UpdateResidentValue on the target record's
 * $FILE_NAME type — and ordered before the partner-delete
 * staging, so replay undo re-adds the partner first and unflips
 * last, never leaving a POSIX survivor beside a re-added DOS
 * partner as the final state. The after-images are synthesized
 * (type byte flipped in a copy): live, the partner removal runs
 * first (the only space-needing step) and the flip after it, so
 * no live state ever holds the staged after-image when the
 * partner shares the survivor's block. Composition: redo applies
 * the flip image (partner still present, its entry bytes and
 * offset unchanged by the one-byte flip), then the partner
 * DeleteIndexEntry at its captured offset; undo re-adds the
 * partner (entry bytes, not whole value, so the flipped survivor
 * byte is untouched), then the flip before-image restores the
 * WIN32/DOS survivor beside its partner. The attribute flip
 * addresses the survivor $FILE_NAME at its pre-partner-removal
 * offset, valid at its position in both directions for the same
 * reason. A survivor $FILE_NAME in an extent record fails
 * closed, as stage_attr does.
 *
 * Any failure here is a staging failure only: the caller aborts
 * the transaction and the unpair proceeds unjournaled behind
 * the round-257 force-write.
 */
int ntfs_journal_rename_stage_name_flip(struct ntfs_journal_unlink *u,
					struct ntfs_inode *ni,
					struct ntfs_inode *dir_ni,
					const struct file_name_attr *fn,
					u32 fn_len)
{
	struct ntfs_index_context *icx;
	u8 *before = NULL, *after = NULL;
	int err;

	if (!u || !fn ||
	    (fn->file_name_type != FILE_NAME_WIN32 &&
	     fn->file_name_type != FILE_NAME_DOS))
		return -EINVAL;
	/* Collation pre-check, as in the handover prepare. */
	if (ntfs_collate(dir_ni->vol, COLLATION_FILE_NAME,
			 fn, fn_len, fn, fn_len) == -EINVAL)
		return -ENOENT;
	icx = ntfs_index_ctx_get(dir_ni, I30, 4);
	if (!icx)
		return -ENOMEM;
	err = ntfs_index_lookup(fn, fn_len, icx);
	if (err)
		goto out_icx;
	if (!icx->entry ||
	    le16_to_cpu(icx->entry->key_length) != fn_len ||
	    MREF_LE(icx->entry->data.dir.indexed_file) != ni->mft_no ||
	    ((const struct file_name_attr *)((const u8 *)icx->entry + 16))
		    ->file_name_type != fn->file_name_type) {
		err = -ENOENT;
		goto out_icx;
	}
	if (icx->is_in_root) {
		struct mft_record *dir_mrec;
		const struct attr_record *a_root = NULL;
		struct ntfs_attr_search_ctx *root_ctx = NULL;
		const struct index_entry *e = NULL;
		u16 attr_off = 0, entry_off = 0;
		u64 root_mft_no = 0, vcn, page_lcn;
		u16 cluster_off;
		u32 vlen, type_off;

		dir_mrec = map_mft_record(dir_ni);
		if (IS_ERR(dir_mrec)) {
			err = -ENOENT;
			goto out_icx;
		}
		err = resolve_index_root(dir_ni, dir_mrec, &a_root,
					 &attr_off, &root_mft_no,
					 &root_ctx);
		if (!err && (!a_root || a_root->non_resident))
			err = -ENOENT;
		if (!err &&
		    find_index_entry_by_key(
			    root_ctx ? root_ctx->mrec : dir_mrec,
			    fn, fn_len, &attr_off, &entry_off,
			    NULL, &e))
			err = -ENOENT;
		if (!err) {
			vlen = le32_to_cpu(
				a_root->data.resident.value_length);
			type_off = entry_off -
				le16_to_cpu(a_root->data.resident.value_offset) +
				16 + offsetof(struct file_name_attr,
					      file_name_type);
			if (!vlen || vlen > 0xffff || type_off >= vlen ||
			    (root_mft_no != dir_ni->mft_no &&
			     !(root_ctx && root_ctx->al_entry)))
				err = -ENOENT;
			else {
				before = kmemdup(
					(const u8 *)a_root +
					le16_to_cpu(a_root->data.resident.value_offset),
					vlen, GFP_NOFS);
				after = before ? kmemdup(before, vlen,
							 GFP_NOFS) : NULL;
				if (!before || !after ||
				    before[type_off] != fn->file_name_type)
					err = before && after ?
						-ENOENT : -ENOMEM;
				else {
					after[type_off] = FILE_NAME_POSIX;
					err = mft_coords(u->vol,
							 root_mft_no,
							 &vcn, &cluster_off,
							 &page_lcn);
					if (!err)
						err = ntfs_log_txn_update_resident(
							u->t,
							u->vol->log_mft_data_attr,
							vcn, cluster_off,
							page_lcn, attr_off,
							le16_to_cpu(a_root->data.resident.value_offset),
							after, (u16)vlen,
							before, (u16)vlen);
					if (!err && root_ctx &&
					    root_ctx->al_entry)
						record_root_stamp(u,
							dir_ni->mft_no,
							le64_to_cpu(root_ctx->al_entry->mft_reference));
				}
			}
		}
		if (root_ctx)
			ntfs_attr_put_search_ctx(root_ctx);
		unmap_mft_record(dir_ni);
	} else {
		struct ntfs_index_stage_ctx ctx;
		struct mft_record *dir_mrec;
		u64 blk_lcns[16];
		u16 ncl;
		u32 attr_id, used, type_off;

		if (!icx->ib || !icx->ia_ni || !icx->block_size) {
			err = -ENOENT;
			goto out_icx;
		}
		used = (u32)offsetof(struct index_block, index) +
			le32_to_cpu(icx->ib->index.index_length);
		type_off = (u32)((const u8 *)icx->entry -
				 (const u8 *)icx->ib) + 16 +
			offsetof(struct file_name_attr, file_name_type);
		ncl = (u16)(icx->block_size >>
			    u->vol->cluster_size_bits);
		if (le32_to_cpu(icx->ib->magic) != LFS_MAGIC_INDX ||
		    used > icx->block_size || type_off >= used ||
		    !ncl || ncl > 16) {
			err = -ENOENT;
			goto out_icx;
		}
		before = kmemdup(icx->ib, used, GFP_NOFS);
		after = before ? kmemdup(before, used, GFP_NOFS) : NULL;
		if (!before || !after ||
		    before[type_off] != fn->file_name_type) {
			err = before && after ? -ENOENT : -ENOMEM;
			goto out_icx;
		}
		after[type_off] = FILE_NAME_POSIX;
		dir_mrec = map_mft_record(dir_ni);
		if (IS_ERR(dir_mrec)) {
			err = -ENOENT;
			goto out_icx;
		}
		err = ntfs_log_writer_open_attr(u->vol->log_writer,
						AT_INDEX_ALLOCATION,
						dir_ni->mft_no,
						le16_to_cpu(dir_mrec->sequence_number),
						I30, 4, &attr_id);
		unmap_mft_record(dir_ni);
		if (err)
			goto out_icx;
		err = ntfs_log_writer_set_bytes_per_index(
			u->vol->log_writer, attr_id, icx->block_size);
		if (err)
			goto out_icx;
		rename_index_ctx(u, &ctx);
		err = stage_index_block_bytes(&ctx, attr_id, icx, ncl,
					      le64_to_cpu(icx->ib->index_block_vcn),
					      after, (u16)used,
					      before, (u16)used,
					      blk_lcns);
		if (!err)
			record_unlink_stamp_ib(u, dir_ni->mft_no,
					       le64_to_cpu(icx->ib->index_block_vcn),
					       icx->block_size);
	}
out_icx:
	ntfs_index_ctx_put(icx);
	kfree(before);
	kfree(after);
	if (err)
		return err;
	/* The attribute half: one byte in the target record. */
	{
		struct ntfs_attr_search_ctx *actx;
		u8 posix = FILE_NAME_POSIX, old_type = fn->file_name_type;
		u64 vcn, page_lcn;
		u16 cluster_off;

		actx = ntfs_attr_get_search_ctx(ni, NULL);
		if (!actx)
			return -ENOMEM;
		err = -ENOENT;
		while (!ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0,
					 CASE_SENSITIVE, 0, NULL, 0,
					 actx)) {
			const struct file_name_attr *afn =
				(const struct file_name_attr *)
				((const u8 *)actx->attr +
				 le16_to_cpu(actx->attr->data.resident.value_offset));

			if (MREF_LE(afn->parent_directory) !=
				    dir_ni->mft_no ||
			    afn->file_name_type != fn->file_name_type ||
			    afn->file_name_length != fn->file_name_length ||
			    memcmp(afn->file_name, fn->file_name,
				   fn->file_name_length *
					   sizeof(__le16)))
				continue;
			if (actx->ntfs_ino != ni)
				break;
			err = mft_coords(u->vol, ni->mft_no, &vcn,
					 &cluster_off, &page_lcn);
			if (!err)
				err = ntfs_log_txn_update_resident(
					u->t, u->vol->log_mft_data_attr,
					vcn, cluster_off, page_lcn,
					(u16)((const u8 *)actx->attr -
					      (const u8 *)actx->mrec),
					le16_to_cpu(actx->attr->data.resident.value_offset) +
						offsetof(struct file_name_attr,
							 file_name_type),
					&posix, 1, &old_type, 1);
			break;
		}
		ntfs_attr_put_search_ctx(actx);
		return err;
	}
}

/*
 * Round 271: stage the moved file's final $ATTRIBUTE_LIST
 * state after the old-name delete shrank it (post-link list
 * captured in stage_link -> live list). Call after
 * ntfs_delete(old name) succeeds and before the rename
 * commit; for a hard link there is no delete and the live
 * list still equals the post-link capture, so this no-ops.
 * The shrink stages after the old $FILE_NAME's
 * DeleteAttribute, whose offset is valid only against the
 * pre-shrink layout (stage_xattr_list_update's ordering
 * rule). A collapsed list, a form/pairs change, or a
 * different inode fails closed: the caller aborts the
 * transaction and the round-257 gate force-writes.
 */
int ntfs_journal_rename_stage_list_final(struct ntfs_journal_unlink *u,
					 struct ntfs_inode *ni)
{
	struct mft_record *mrec;
	const struct attr_record *la;
	u16 la_off = 0;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (!u)
		return -EINVAL;
	if (!u->list_mid)
		return 0;
	if (u->list_mft_no != ni->mft_no || !ni->attr_list)
		return -ENOENT;
	mrec = map_mft_record(ni);
	if (IS_ERR(mrec))
		return -ENOENT;
	la = find_attr(mrec, AT_ATTRIBUTE_LIST, NULL, 0, &la_off);
	if (list_header_ok(u->list_la_old, u->list_la_old_len, la)) {
		unmap_mft_record(ni);
		return -ENOENT;
	}
	err = mft_coords(u->vol, ni->mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (!err)
		err = stage_xattr_list_update(u->vol, u->t, ni, mrec,
					      vcn, cluster_off,
					      page_lcn, u->list_mid,
					      u->list_mid_len);
	unmap_mft_record(ni);
	return err;
}

int ntfs_journal_rename_commit(struct ntfs_journal_unlink *u,
			       struct ntfs_inode *old_ni,
			       struct ntfs_inode *old_dir_ni,
			       struct ntfs_inode *new_dir_ni,
			       struct ntfs_inode *new_ni)
{
	uint64_t last_lsn = 0;
	struct ntfs_inode *targets[4];
	int i, err;

	if (!u)
		return -EINVAL;
	err = ntfs_log_txn_commit(u->t, NULL, &last_lsn);
	if (!err) {
		/*
		 * Stamp MR_LSN into every record the rename touched
		 * before the metadata flush, as in the unlink commit:
		 * without the stamp a second replay would re-apply
		 * the records onto records that already carry their
		 * effects. The stamp is the transaction's last LSN,
		 * >= every record that touched any of them. A record
		 * touched twice (old and new parent are the same
		 * directory) is stamped once.
		 */
		targets[0] = old_ni;
		targets[1] = old_dir_ni;
		targets[2] = new_dir_ni;
		targets[3] = new_ni;
		for (i = 0; i < 4 && !err; i++) {
			struct ntfs_inode *ni = targets[i];
			struct mft_record *m;
			int j;

			if (!ni)
				continue;
			for (j = 0; j < i; j++) {
				if (targets[j] == ni)
					break;
			}
			if (j < i)
				continue;
			m = map_mft_record(ni);
			if (IS_ERR(m)) {
				err = PTR_ERR(m);
				break;
			}
			m->lsn = cpu_to_le64(last_lsn);
			mark_mft_record_dirty(ni);
			unmap_mft_record(ni);
		}
		/* As in the unlink commit: a reparse point deleted by
		 * this rename (renaming over an existing link, or the
		 * old name's last link) also touched $Reparse's
		 * record. */
		stamp_reparse_mft_lsn(u->vol, u->reparse_mft_no, last_lsn);
		/* Round 263/266: the delete halves and (phase 1) the
		 * link half staged IA offset records and possibly
		 * extent-root records through this carrier; stamp
		 * those targets too, as the unlink commit does, or a
		 * flushed block/root is re-applied at replay. */
		stamp_unlink_index_targets(u, last_lsn, &err);
	}
	/* Round 203, abort-undo step 5: snapshot the ledger to
	 * the test hook and clear it (the EA commit's shape,
	 * round 199). */
	ntfs_alloc_ledger_end(u->vol);
	atomic_dec(&u->vol->log_txn_open);
	mutex_unlock(&u->vol->log_txn_lock);
	free_index_snap(&u->idx);
	free_unlink_list_snap(u);
	kfree(u);
	return err;
}

/* ---- truncate/extend (Phase 3) ------------------------------------------ */

/* Forward declarations (round 102, G36): si_build and stage_si_36
 * live in the setattr section below, but the truncate class
 * snapshots and stages its $SI times with them. */
static void si_build(struct inode *vi, struct ntfs_inode *ni, u8 out[36]);
static int stage_si_36(struct ntfs_volume *vol, ntfs_log_txn_t *t,
		       const u8 si_old[36], u16 si_attr_off,
		       u16 si_value_off, struct ntfs_inode *ni,
		       const struct mft_record *mrec,
		       u64 vcn, u16 cluster_off, u64 page_lcn);

struct ntfs_journal_truncate {
	struct ntfs_volume *vol;
	ntfs_log_txn_t *t;
	/* The $DATA sizes + mapping pairs as they stood at begin, before
	 * the resize. */
	struct mft_attr_snapshot snap;
	bool snap_ok;
	/* The $STANDARD_INFORMATION flags as they stood at begin, and
	 * where they live in the record. A resize that flips the file
	 * sparse (or back) changes them (FILE_ATTR_SPARSE_FILE) in
	 * step with the $DATA flag; the stage journals the change so
	 * the replay keeps the two in agreement. The old value comes
	 * from in-memory ni->flags — NOT from the mapped $SI record
	 * bytes (round 71, sweep C10): the flags handler
	 * (ntfs_new_attr_flags) updates ni->flags but never the $SI
	 * record bytes, so a handler-flagged sparse file carries
	 * 0x200 in ni->flags and 0x0 in its mapped $SI, and the
	 * parent's entry is refreshed from ni->flags. The mapped
	 * value is the pre-previous state: staging it as the undo
	 * would clear SPARSE from the $SI and from the parent's
	 * entry on replay of an uncommitted truncate, after the
	 * handler's committed transaction had already applied it.
	 * The setattr carrier and the compressed-write class source
	 * their flags the same way. Only the offsets come from the
	 * mapped record. */
	u32 si_flags_old;
	u16 si_attr_off;
	u16 si_value_off;
	/* The $STANDARD_INFORMATION's first 36 bytes (four times +
	 * file_attributes) as they stood at begin, built from
	 * in-memory state (round 102, sweep G36) — the same rule
	 * the setattr class's si_old follows. The mapped $SI
	 * record's bytes lag behind the log (they are only
	 * refreshed at inode writeback), so a mapped snapshot's
	 * undo would restore the pre-previous times. The stage
	 * journals the times from here, and the $FILE_NAME dup
	 * takes its times from here too (times_old) instead of
	 * the entry's. */
	u8 si_old[36];
	/* The parent $FILE_NAME's allocated size as it stood at begin.
	 * It is NOT snap.alloc: for a sparse/compressed file the
	 * parent carries ni->itype.compressed.size (the real clusters),
	 * not the $DATA's allocated_size (which counts the hole) —
	 * the same rule ntfs_inode_sync_filename applies. The
	 * parent's record in memory lags behind the log (it is only
	 * refreshed at parent writeback), so the stage cannot read
	 * the old value from the entry; it takes it from here. */
	u64 fn_alloc_old;
	/* The run list as it stood at begin: a copy of ni->runlist.rl
	 * up to and including its length-0 terminator. The bitmap delta
	 * is the set difference between this and the live run list. */
	struct runlist_element *old_rl;
	size_t old_count;
	/* Round 114, G60: copy of the base record's used bytes at
	 * begin, and $MFT's sizes + list length — the spill-staging
	 * side. The record copy lets the stage find which attributes
	 * moved to a new extent record (DeleteAttr at begin-time
	 * offsets); the $MFT scalars are the growth check's begin
	 * side (a grown $MFT aborts D7 — the same rule the xattr
	 * class uses). */
	u8 *rec_old;
	u32 rec_old_len;
	s64 mft_data_alloc, mft_data_size;
	s64 mft_bmp_alloc, mft_bmp_size;
	u32 mft_list_len;
	/* Round 114, G60: the stage spilled $DATA to a new extent
	 * record (first extension) and staged the extension. The
	 * commit stamps MR_LSN into the extent records too. */
	bool ext_staged;
	/* Joined into an ambient setattr transaction (begin_in): the
	 * log transaction, the gate and the lock belong to the outer
	 * transaction, so abort/free must not touch them. */
	bool joined;
};

static void free_truncate_snapshot(struct ntfs_journal_truncate *t)
{
	if (!t)
		return;
	free_snapshot(&t->snap);
	kfree(t->rec_old);
	t->rec_old = NULL;
	t->rec_old_len = 0;
	kfree(t->old_rl);
	t->old_rl = NULL;
	t->old_count = 0;
}

/*
 * Snapshot the $DATA sizes + pairs, the $SI flags and the run list
 * before a resize mutates them. The run list must be whole: a
 * partially mapped list would miss the tail runs the shrink frees.
 * The snapshot is taken before log_txn_lock — the same window the
 * create begin has for record 0, and the stage re-verifies the
 * attribute offset before staging anything. (For a joined truncate
 * the outer transaction already holds the lock; the snapshot is
 * then taken under it, which is only safer.) On success the
 * carrier's snap_ok is set and its snapshots are owned by it.
 */
static int truncate_snapshot(struct ntfs_volume *vol,
			     struct ntfs_inode *ni,
			     struct ntfs_journal_truncate *t)
{
	struct mft_record *m;
	int err;

	err = ntfs_attr_map_whole_runlist(ni);
	if (err)
		return err;
	m = map_mft_record(ni);
	if (IS_ERR(m))
		return PTR_ERR(m);
	err = snapshot_mft_attr(m, AT_DATA, NULL, 0, (u64)-1, &t->snap);
	if (!err) {
		/* Snapshot the $STANDARD_INFORMATION flags too: a
		 * resize that flips the file sparse changes them, and
		 * the stage needs the old value for the undo payload.
		 * The flags live at file_attributes in the $SI value;
		 * the attribute is always resident and always present
		 * on a base record — anything else aborts the
		 * transaction (the resize then proceeds unjournaled).
		 * The old VALUE comes from in-memory ni->flags, not
		 * from the mapped bytes (see the field comment): the
		 * mapped record lags behind the log, and a mapped
		 * snapshot's undo would restore the pre-previous
		 * state. Only the offsets are read from the mapped
		 * record. */
		const struct attr_record *si;
		u16 si_off = 0;

		si = find_attr(m, AT_STANDARD_INFORMATION, NULL, 0, &si_off);
		if (!si || si->non_resident ||
		    le16_to_cpu(si->data.resident.value_offset) +
			    offsetof(struct standard_information,
				     file_attributes) + sizeof(__le32) >
			    le32_to_cpu(si->length))
			err = -ENOENT;
		else {
			t->si_attr_off = si_off;
			t->si_value_off =
				le16_to_cpu(si->data.resident.value_offset);
			t->si_flags_old = le32_to_cpu(ni->flags);
			/* Round 102 (G36): the full 36-byte $SI
			 * snapshot, from in-memory state — the same
			 * rule as the flags above and as the setattr
			 * class. The mapped bytes lag behind the log,
			 * so they must not source the undo. */
			si_build(VFS_I(ni), ni, t->si_old);
		}
	}
	/* The parent's allocated size as it stands: the compressed
	 * size for a sparse/compressed file, the $DATA's allocated
	 * size otherwise — the rule ntfs_inode_sync_filename
	 * applies when it refreshes the parent's $FILE_NAME. */
	if (!err) {
		if (NInoSparse(ni) || NInoCompressed(ni))
			t->fn_alloc_old = ni->itype.compressed.size;
		else
			t->fn_alloc_old = t->snap.alloc;
	}
	/* Round 114, G60: copy the base record's used bytes, before
	 * the mutation. The record is already mapped for the $DATA /
	 * $SI snapshots above; the stage diffs this copy against the
	 * live $ATTRIBUTE_LIST to find the attributes the resize
	 * moved to a new extent record. A copy failure is a begin
	 * failure (the op proceeds unjournaled, as for any snapshot
	 * failure). */
	if (!err) {
		u32 used = le32_to_cpu(m->bytes_in_use);

		if (used < (u32)le16_to_cpu(m->attrs_offset) + 8 ||
		    used > vol->mft_record_size) {
			err = -EIO;
		} else {
			t->rec_old = kmemdup(m, used, GFP_KERNEL);
			if (!t->rec_old)
				err = -ENOMEM;
			else
				t->rec_old_len = used;
		}
	}
	/* Round 114, G60: snapshot $MFT's sizes and list length,
	 * the growth check's begin side. Read without the $MFT
	 * lock: the values only change on $MFT growth, and any
	 * imprecision fails closed (a spurious abort). */
	if (!err) {
		struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
		struct ntfs_inode *bmp_ni = NTFS_I(vol->mftbmp_ino);

		t->mft_data_alloc = mft_ni->allocated_size;
		t->mft_data_size = mft_ni->data_size;
		t->mft_bmp_alloc = bmp_ni->allocated_size;
		t->mft_bmp_size = bmp_ni->data_size;
		t->mft_list_len = mft_ni->attr_list_size;
	}
	unmap_mft_record(ni);
	if (err)
		return err;
	t->snap_ok = true;
	{
		struct runlist_element *rl;
		size_t n = 0;

		down_read(&ni->runlist.lock);
		rl = ni->runlist.rl;
		if (rl) {
			while (rl[n].length)
				n++;
			n++; /* the length-0 terminator */
			t->old_rl = kmalloc_array(n,
						  sizeof(*t->old_rl),
						  GFP_NOFS);
			if (t->old_rl) {
				memcpy(t->old_rl, rl,
				       n * sizeof(*t->old_rl));
				t->old_count = n;
			}
		}
		up_read(&ni->runlist.lock);
		if (!t->old_rl)
			return -ENOMEM;
	}
	return 0;
}

int ntfs_journal_truncate_begin(struct ntfs_volume *vol,
				struct ntfs_inode *ni,
				struct ntfs_journal_truncate **out)
{
	struct ntfs_journal_truncate *t;
	int err;

	*out = NULL;
	if (!vol->log_writer)
		return 0;
	/* Regular files only, non-resident $DATA only. A resident
	 * $DATA, an attribute list (the $DATA may span extent
	 * records), a compressed or encrypted file: unjournaled. */
	if (!S_ISREG(VFS_I(ni)->i_mode) || !NInoNonResident(ni) ||
	    ni->attr_list || NInoCompressed(ni) || NInoEncrypted(ni))
		return 0;
	t = kmalloc(sizeof(*t), GFP_NOFS);
	if (!t)
		return -ENOMEM;
	t->vol = vol;
	t->t = NULL;
	t->snap.pairs = NULL;
	t->snap_ok = false;
	t->old_rl = NULL;
	t->old_count = 0;
	t->rec_old = NULL;
	t->rec_old_len = 0;
	t->mft_data_alloc = 0;
	t->mft_data_size = 0;
	t->mft_bmp_alloc = 0;
	t->mft_bmp_size = 0;
	t->mft_list_len = 0;
	t->ext_staged = false;
	t->joined = false;
	err = truncate_snapshot(vol, ni, t);
	if (err)
		goto out_free;
	mutex_lock(&vol->log_txn_lock);
	err = ntfs_log_txn_begin(vol->log_writer, &t->t);
	if (err) {
		mutex_unlock(&vol->log_txn_lock);
		goto out_free;
	}
	/* Flush-on-pressure (round 299, as in the create begin): a
	 * burst of journaled truncates fills the log the same way a
	 * burst of creates did (round 53) -- the dirty pages pin the
	 * oldest live LSN until they flush. Without this the log
	 * fills, the commit fails -ENOSPC, the volume is marked with
	 * errors, and the unmount abandons the log instead of
	 * closing it, so the next mount refuses read-write. No
	 * pages of this transaction exist yet and no mrec_lock is
	 * held, so the flush is WAL-safe. */
	ntfs_journal_maybe_flush_log(vol);
	atomic_inc(&vol->log_txn_open);
	/* Round 199: install the abort-undo ledger for this transaction. */
	ntfs_alloc_ledger_begin(vol);
	*out = t;
	return 0;

out_free:
	free_truncate_snapshot(t);
	kfree(t);
	return err;
}

/* The setattr carrier. Defined here, ahead of
 * ntfs_journal_truncate_begin_in, which dereferences it; the rest of
 * the setattr class lives at the end of the file. */
struct ntfs_journal_setattr {
	struct ntfs_volume *vol;
	ntfs_log_txn_t *t;
	/* The $STANDARD_INFORMATION's first 36 bytes (four times +
	 * file_attributes) as they stood at begin, built from in-memory
	 * vi/ni state — never from the mapped record, which lags behind
	 * the log. */
	u8 si_old[36];
	u16 si_attr_off;
	u16 si_value_off;
	u32 si_flags_old;	/* CPU order, from si_old's flags */
	/* The $DATA sizes as they stood at begin, for the $FILE_NAME
	 * old dup — the same rule ntfs_inode_sync_filename applies
	 * (0 for a directory, compressed.size for sparse/compressed,
	 * allocated_size otherwise). */
	u64 fn_alloc_old;
	u64 fn_data_old;
	/* The $EA_INFORMATION as it stood at begin: its 8-byte value.
	 * Always resident (8 bytes); anything else is a begin failure. */
	bool ea_info_present;
	u8 ea_info_old[8];
	/* The $EA as it stood at begin: a copy of its value. A
	 * non-resident $EA means the file never begins (this class
	 * cannot describe it); a length change at stage aborts. */
	bool ea_present;
	u16 ea_value_len;
	u8 *ea_old;
	/* The unnamed $DATA attribute as it stood at begin: a copy
	 * of its whole attribute record bytes, and its offset in
	 * the base record. Taken only by the EA handler's flags
	 * path (round 60, sweep B6), via
	 * ntfs_journal_setattr_snapshot_data, so the finish can
	 * stage the sparse/compressed conversion's header change
	 * as DeleteAttribute + CreateAttribute. data_present is
	 * false when no snapshot was taken (directories, or the
	 * plain setattr path) and the $DATA stage step is then a
	 * no-op. */
	bool data_present;
	u16 data_attr_off;
	u32 data_old_len;
	u8 *data_old;
	/* The joined truncate carrier, or NULL when there was no size
	 * change or the resize is unjournaled. */
	struct ntfs_journal_truncate *jt;
	/* The joined truncate's begin or stage failed: the resize is
	 * unjournaled, so this transaction must not commit either. */
	bool truncate_failed;
	/* Round 205: the joined truncate staged an $MFT extension and
	 * then its stage failed — the extension is in memory only.
	 * Set by ntfs_truncate_vfs before it drops the carrier at
	 * join_free, so the abort can mark it unjournaled: the
	 * carrier itself is freed there, and its ext_staged flag
	 * dies with it. */
	bool truncate_ext_staged;
	/* The $Secure half (commit D, §2.2 ACL write path): set by
	 * ntfs_journal_setattr_sd_alloc when the chmod allocated a new
	 * SD in $Secure, staged by the finish. The snapshot and the old
	 * runlist describe $SDS as it stood before the allocation's
	 * live writes; the finish compares them against the live
	 * record and logs the net effect. */
	bool sd_alloc_done;
	u32 sd_old_id, sd_new_id, sd_hash;
	bool sd_sii_inserted, sd_sdh_inserted;
	struct mft_attr_snapshot sd_sds_snap;
	struct runlist_element *sd_sds_old_rl;
	size_t sd_sds_old_count;
	/* $Secure's MFT record number, when the $Secure half staged
	 * anything into it ($SDS sizes/pairs or an $SDH/$SII index
	 * entry): the commit stamps its MR_LSN too, so the replay
	 * skips the $Secure records — AddIndexEntryRoot is not
	 * idempotent, the create class's reparse_mft_no pattern. 0
	 * when the $Secure half staged nothing. */
	u64 secure_mft_no;
};

int ntfs_journal_truncate_begin_in(struct ntfs_journal_setattr *st,
				   struct ntfs_inode *ni,
				   struct ntfs_journal_truncate **out)
{
	struct ntfs_journal_truncate *t;
	int err;

	*out = NULL;
	if (!st)
		return -EINVAL;
	/* The same journalability gate as the standalone begin: the
	 * setattr transaction is already open, so an unjournalable
	 * resize just means the truncate half is unlogged — the
	 * caller marks the outer transaction unjournaled too. */
	if (!S_ISREG(VFS_I(ni)->i_mode) || !NInoNonResident(ni) ||
	    ni->attr_list || NInoCompressed(ni) || NInoEncrypted(ni))
		return 0;
	t = kmalloc(sizeof(*t), GFP_NOFS);
	if (!t)
		return -ENOMEM;
	t->vol = st->vol;
	t->t = st->t;
	t->snap.pairs = NULL;
	t->snap_ok = false;
	t->old_rl = NULL;
	t->old_count = 0;
	t->rec_old = NULL;
	t->rec_old_len = 0;
	t->mft_data_alloc = 0;
	t->mft_data_size = 0;
	t->mft_bmp_alloc = 0;
	t->mft_bmp_size = 0;
	t->mft_list_len = 0;
	t->ext_staged = false;
	t->joined = true;
	err = truncate_snapshot(st->vol, ni, t);
	if (err) {
		free_truncate_snapshot(t);
		kfree(t);
		return err;
	}
	*out = t;
	return 0;
}

void ntfs_journal_truncate_join_free(struct ntfs_journal_truncate *t)
{
	if (!t)
		return;
	/* The staged records stay in the outer transaction; only the
	 * snapshots are spent. Never touch the log transaction, the
	 * gate or the lock here — they belong to the outer
	 * transaction. */
	free_truncate_snapshot(t);
	kfree(t);
}

void ntfs_journal_truncate_abort(struct ntfs_journal_truncate *t)
{
	if (!t)
		return;
	if (!t->joined) {
		/* Round 205, abort-undo step 5: when the stage
		 * staged an $MFT extension and then aborted (a later
		 * stage site failed), the extension is in memory
		 * only — neither journaled nor on disk. Mark it so
		 * the next journaled begin forces the $MFT layout
		 * to disk before snapshotting. The EA abort's shape
		 * (round 115); the growth-check abort itself already
		 * sets the flag inside stage_truncate_mft_extension,
		 * so this is the net for the staged-then-failed
		 * case. */
		if (t->ext_staged)
			t->vol->mft_ext_unjournaled = true;
		/* Round 205, abort-undo step 5: append the ledger's
		 * compensating undo as an ACTIVE transaction, so the
		 * next replay clears the bits this aborted op set
		 * (design §3.1). The ledger is read before it is
		 * snapshotted and cleared by ntfs_alloc_ledger_end
		 * below. When the append is skipped (no ledger, an
		 * incomplete or empty ledger, a staging failure, or
		 * a full compensating-tid list) fall back to a plain
		 * abort — today's leak, not a corruption. The
		 * compensating transaction is forgotten by the
		 * setattr op-end force-write
		 * (ntfs_setattr_force_write) once the layout is
		 * durable; until then it stays ACTIVE by design, and
		 * replaying it undoes exactly the bits the aborted
		 * op set. */
		if (!ntfs_journal_abort_append_comp(t->vol, t->t))
			(void)ntfs_log_txn_abort(t->t);
		/* Round 199: snapshot the ledger to the test hook and
		 * clear it. A joined carrier owns no ledger: the outer
		 * setattr transaction ends it. */
		ntfs_alloc_ledger_end(t->vol);
		atomic_dec(&t->vol->log_txn_open);
		mutex_unlock(&t->vol->log_txn_lock);
	}
	/* A joined carrier's log transaction belongs to the outer
	 * setattr transaction, which aborts it; this only frees the
	 * snapshots. The join path uses join_free for the same
	 * reason; abort is joined-aware so a stray call cannot
	 * discard the outer transaction's records. */
	free_truncate_snapshot(t);
	kfree(t);
}

/*
 * Interval set difference: the LCN ranges in @a that are not covered
 * by any range in @b. Both lists are arrays of runlist_elements
 * terminated by length 0; only lcn >= 0 elements count (holes are
 * not clusters). The result is written into @out (at most @out_max
 * entries, each {vcn = start LCN, length = run length}); adjacent
 * results are merged. Returns the number of result entries, or
 * -ENOSPC when @out is too small.
 */
struct lcn_range {
	u64 lcn;
	u64 len;
};

static int lcn_ranges_sub(const struct runlist_element *a,
			  const struct runlist_element *b,
			  struct lcn_range *out, size_t out_max)
{
	size_t n = 0, i, j;

	for (i = 0; a[i].length; i++) {
		u64 start, end;
		size_t k;

		if (a[i].lcn < 0)
			continue;
		start = (u64)a[i].lcn;
		end = start + (u64)a[i].length;
		/* Subtract every b interval from [start, end). */
		for (j = 0; b[j].length; j++) {
			u64 bs, be;

			if (b[j].lcn < 0)
				continue;
			bs = (u64)b[j].lcn;
			be = bs + (u64)b[j].length;
			if (be <= start || bs >= end)
				continue;
			/* [start, end) minus [bs, be): the left part
			 * survives, the right part is re-examined
			 * against the remaining b intervals. */
			if (bs > start) {
				if (n >= out_max)
					return -ENOSPC;
				out[n].lcn = start;
				out[n].len = bs - start;
				n++;
			}
			if (be >= end) {
				start = end;
				break;
			}
			start = be;
		}
		if (start < end) {
			if (n >= out_max)
				return -ENOSPC;
			out[n].lcn = start;
			out[n].len = end - start;
			n++;
		}
		/* Merge with the previous result when adjacent. */
		for (k = 1; k < n; k++) {
			if (out[k - 1].lcn + out[k - 1].len == out[k].lcn) {
				out[k - 1].len += out[k].len;
				memmove(&out[k], &out[k + 1],
					(n - k - 1) * sizeof(*out));
				n--;
				k--;
			}
		}
	}
	return (int)n;
}

/*
 * Stage one $Bitmap range as SetBits (set = true) or ClearBits
 * (set = false) records, split at bitmap-page boundaries: one
 * record addresses one page, and a range crossing into the next
 * page would stage bits the replay applies to the wrong page.
 * A bitmap page holds cluster_size * 8 bits. The txn-taking form
 * is shared by the truncate class, the xattr class (which stages
 * the clusters a named $DATA stream allocates or frees), and the
 * $MFT-extension bitmap staging in ntfs_journal_create_mft_sizes.
 */
static int stage_bitmap_range_txn(struct ntfs_volume *vol,
				  ntfs_log_txn_t *txn,
				  u64 bit, u64 nbits, bool set)
{
	u64 page_bits = (u64)vol->cluster_size * 8;
	int err = 0;

	while (nbits && !err) {
		u64 page_end = (bit / page_bits + 1) * page_bits;
		u64 chunk = page_end - bit;
		u64 vcn, page_lcn;
		u16 cluster_off;

		if (chunk > nbits)
			chunk = nbits;
		err = cluster_bitmap_coords(vol, bit,
					    &vcn, &cluster_off, &page_lcn);
		if (err)
			break;
		err = ntfs_log_txn_set_bitmap(txn,
					      vol->log_lcn_bitmap_attr,
					      vcn, cluster_off, page_lcn,
					      (u32)bit, (u32)chunk, set);
		bit += chunk;
		nbits -= chunk;
	}
	return err;
}

static int stage_bitmap_range(struct ntfs_journal_truncate *t,
			      u64 bit, u64 nbits, bool set)
{
	return stage_bitmap_range_txn(t->vol, t->t, bit, nbits, set);
}

/*
 * Stage one parent's $FILE_NAME dup update. The parent's index entry
 * duplicates the file's allocated/data sizes and flags, and the live
 * driver refreshes them at parent writeback
 * (ntfs_inode_sync_filename) — after the commit, so a crash between
 * the commit and the parent's writeback leaves the entry stale and
 * ntfsck flags the file ("Allocated size is different with
 * IDX/$FN(...), MFT/$DATA(...)"). Staging the update here makes the
 * replay apply it with the transaction (redo) or restore it (undo),
 * so the two agree whatever instant the crash hits.
 *
 * The entry is found by key (the whole $FILE_NAME value) in the
 * parent's $INDEX_ROOT, via ntfs_iget — the same route
 * ntfs_inode_sync_filename takes, and the same lock order (the
 * file's mrec_lock is held by the caller; the parent's is taken
 * nested, NTFS_INODE_MUTEX_PARENT). When the entry lives in an
 * $INDEX_ALLOCATION block, round 98 (G34) finds it with the index
 * B-tree walk instead and stages UpdateFileNameAllocation against
 * the block; when the parent cannot be reached, this returns
 * -ENOENT and the whole transaction aborts to unjournaled.
 * The record is staged only when the duplicated bytes actually
 * change. Sets *staged_out when a record is staged.
 *
 * The old dup takes its times (and the ea/reparse byte) from the
 * entry — but NOT its old sizes/flags: the parent's record in memory
 * lags behind the log, because it is only refreshed at parent
 * writeback, so the entry still holds the values from before the
 * previous transaction. The old payload therefore takes its
 * sizes/flags from the caller-supplied begin snapshot, and the new
 * payload from the caller-supplied current state — the same rule
 * ntfs_inode_sync_filename applies. Getting the old value from the
 * entry would make an undo restore the pre-previous state: a
 * committed shrink followed by a loser's extend would leave the
 * entry at the pre-shrink size. @flags_old/@flags_new are CPU-order
 * (le32_to_cpu(ni->flags)); only the FILE_ATTR_VALID_FLAGS bits are
 * taken from them, the rest of the entry's flags are preserved.
 *
 * Round 73 (sweep C12): the times follow the same rule, when the
 * caller supplies them. The entry's times lag behind the log
 * exactly like its sizes/flags — a committed utimens followed by
 * a loser's would undo to the pre-previous times — so a caller
 * that stages $SI times passes @times_old (the begin snapshot's
 * first 32 bytes) and @times_new (the current state's), and the
 * staged dup carries them instead of the entry's. A caller that
 * stages no $SI times passes NULL for both and keeps the entry's
 * times. Since round 102 (G36) every caller stages its $SI times
 * — the truncate class included — so NULL/NULL is currently
 * unexercised; it stays as the documented fallback for a future
 * class that stages no $SI times.
 * Either way the ea/reparse byte still comes from the entry.
 */
static int stage_filename_dup(struct ntfs_volume *vol, ntfs_log_txn_t *t,
			      struct ntfs_inode *ni,
			      const struct attr_record *fn_attr,
			      u64 fn_alloc_old, u64 fn_data_old,
			      u32 flags_old,
			      u64 fn_alloc_new, u64 fn_data_new,
			      u32 flags_new,
			      const u8 *times_old, const u8 *times_new,
			      bool *staged_out)
{
	const struct file_name_attr *fn;
	u32 fn_len, vlen;
	u64 parent;
	struct inode *index_vi;
	struct ntfs_inode *index_ni;
	struct mft_record *dir_mrec;
	const struct index_entry *e = NULL;
	u16 attr_off = 0, entry_off = 0;
	u32 len = 0;
	u64 vcn, page_lcn;
	u16 cluster_off;
	u8 old_dup[FN_DUP_SIZE], new_dup[FN_DUP_SIZE];
	u32 old_flags, new_flags;
	__le64 v64;
	__le32 v32;
	/* $INDEX_ALLOCATION fallback (round 98, G34): the B-tree
	 * context, the entry's block vcn and the writer's attribute
	 * id, when the entry lives in an IA block, not the root. */
	struct ntfs_index_context *icx = NULL;
	u64 block_vcn = 0;
	u32 attr_id = 0;
	bool in_alloc = false;
	int err;

	/* The duplicated fields live at FN_DUP_OFFSET in the $FILE_NAME
	 * value: times, then allocated_size, data_size, flags. The
	 * offsets below are relative to the dup payload start. */
	const u16 dup_alloc = offsetof(struct file_name_attr,
				       allocated_size) - FN_DUP_OFFSET;
	const u16 dup_data = offsetof(struct file_name_attr,
				      data_size) - FN_DUP_OFFSET;
	const u16 dup_flags = offsetof(struct file_name_attr,
				       file_attributes) - FN_DUP_OFFSET;

	fn_len = le32_to_cpu(fn_attr->data.resident.value_length);
	vlen = le16_to_cpu(fn_attr->data.resident.value_offset) + fn_len;
	if (fn_attr->non_resident || fn_len < FN_DUP_OFFSET + FN_DUP_SIZE ||
	    vlen > le32_to_cpu(fn_attr->length))
		return -ENOENT;
	fn = (const struct file_name_attr *)((const u8 *)fn_attr +
		le16_to_cpu(fn_attr->data.resident.value_offset));
	parent = MREF_LE(fn->parent_directory);
	if (parent == ni->mft_no)
		return 0;	/* self-parented ("."), no index entry */
	if (!vol->sb)
		return -ENOENT;
	index_vi = ntfs_iget(vol->sb, parent);
	if (IS_ERR(index_vi))
		return -ENOENT;
	index_ni = NTFS_I(index_vi);
	ntfs_parent_mrec_lock(index_ni, NTFS_INODE_MUTEX_PARENT);
	dir_mrec = map_mft_record(index_ni);
	if (IS_ERR(dir_mrec)) {
		err = -ENOENT;
		goto out_unlock;
	}
	err = find_index_entry_by_key(dir_mrec, fn, fn_len, &attr_off,
				       &entry_off, &len, &e);
	if (err == -ENOENT) {
		/* Round 98 (G34): the entry is not in the root — it
		 * lives in an $INDEX_ALLOCATION block. Find it with the
		 * index B-tree walk, the exact pattern
		 * stage_index_entry_allocation uses, including its
		 * collation pre-check: a name the filename collation
		 * rejects would make ntfs_index_lookup call ntfs_error,
		 * which remounts the volume read-only — skip the
		 * staging for it (the transaction aborts unjournaled,
		 * as before) instead of taking the whole volume
		 * read-only. The walk reads IA blocks through the page
		 * cache with the parent's mrec_lock held, as the create
		 * path and dir.c lookups already do. If the walk finds
		 * the entry in the root after all, that is the
		 * root-relocated-to-an-extent-record shape: the Root
		 * record addresses the base record's page, so it cannot
		 * describe an entry in an extent record — abort, as
		 * today (G32/G47 territory, not this round). */
		if (ntfs_collate(vol, COLLATION_FILE_NAME,
				  fn, fn_len, fn, fn_len) == -EINVAL) {
			err = -ENOENT;
			goto out_unmap;
		}
		icx = ntfs_index_ctx_get(index_ni, I30, 4);
		if (!icx) {
			err = -ENOMEM;
			goto out_unmap;
		}
		err = ntfs_index_lookup(fn, fn_len, icx);
		if (err) {
			ntfs_index_ctx_put(icx);
			icx = NULL;
			goto out_unmap;
		}
		if (icx->is_in_root || !icx->ib || !icx->ia_ni) {
			ntfs_index_ctx_put(icx);
			icx = NULL;
			err = -ENOENT;
			goto out_unmap;
		}
		e = icx->entry;
		entry_off = (u16)((const u8 *)icx->entry -
				  (const u8 *)icx->ib);
		block_vcn = le64_to_cpu(icx->ib->index_block_vcn);
		in_alloc = true;
		err = 0;
	} else if (err) {
		goto out_unmap;
	}
	/* The entry's dup bytes carry the ea/reparse byte; the
	 * sizes/flags come from the caller, and the times come
	 * from the caller's snapshots when it supplies them (round
	 * 73, sweep C12 — the entry's times lag behind the log, so
	 * a caller that stages $SI times must not take them from
	 * the entry), or from the entry when it supplies none (the
	 * truncate class, which stages no $SI times). */
	memcpy(old_dup, (const u8 *)e + IE_KEY + FN_DUP_OFFSET,
	       FN_DUP_SIZE);
	memcpy(new_dup, old_dup, FN_DUP_SIZE);
	if (times_old)
		memcpy(old_dup, times_old, 32);
	if (times_new)
		memcpy(new_dup, times_new, 32);
	/* Old: the snapshot's sizes and flags. */
	v64 = cpu_to_le64(fn_alloc_old);
	memcpy(old_dup + dup_alloc, &v64, sizeof(v64));
	v64 = cpu_to_le64(fn_data_old);
	memcpy(old_dup + dup_data, &v64, sizeof(v64));
	memcpy(&v32, old_dup + dup_flags, sizeof(v32));
	old_flags = le32_to_cpu(v32);
	new_flags = (old_flags & ~le32_to_cpu(FILE_ATTR_VALID_FLAGS)) |
		    (flags_old & le32_to_cpu(FILE_ATTR_VALID_FLAGS));
	v32 = cpu_to_le32(new_flags);
	memcpy(old_dup + dup_flags, &v32, sizeof(v32));
	/* New: the caller's current sizes and flags. */
	v64 = cpu_to_le64(fn_alloc_new);
	memcpy(new_dup + dup_alloc, &v64, sizeof(v64));
	v64 = cpu_to_le64(fn_data_new);
	memcpy(new_dup + dup_data, &v64, sizeof(v64));
	memcpy(&v32, new_dup + dup_flags, sizeof(v32));
	old_flags = le32_to_cpu(v32);
	new_flags = (old_flags & ~le32_to_cpu(FILE_ATTR_VALID_FLAGS)) |
		    (flags_new & le32_to_cpu(FILE_ATTR_VALID_FLAGS));
	v32 = cpu_to_le32(new_flags);
	memcpy(new_dup + dup_flags, &v32, sizeof(v32));
	if (!memcmp(new_dup, old_dup, FN_DUP_SIZE)) {
		err = 0;
		goto out_unmap;	/* nothing changed, no record needed */
	}
	if (in_alloc) {
		/* The entry lives in an IA block: stage
		 * UpdateFileNameAllocation against the block, opening
		 * the directory's $INDEX_ALLOCATION in the writer and
		 * setting its bytes-per-index first — without the
		 * setter the replay reads only dlen bytes and refuses
		 * ("cannot re-protect index block"), as in the spill
		 * path. No IB LSN stamp: the redo is a fixed-byte write
		 * at a fixed offset, so re-applying it is a no-op, and
		 * the undo always applies — unlike Add, which
		 * duplicates the entry on re-application. */
		err = attr_coords(vol, icx->ia_ni,
				  block_vcn * (u64)icx->block_size,
				  &vcn, &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_writer_open_attr(vol->log_writer,
							AT_INDEX_ALLOCATION,
							parent,
							le16_to_cpu(dir_mrec->sequence_number),
							I30, 4, &attr_id);
		if (!err)
			err = ntfs_log_writer_set_bytes_per_index(
				vol->log_writer, attr_id,
				(u32)icx->block_size);
		if (!err)
			err = ntfs_log_txn_update_filename_allocation(
				t, attr_id,
				vcn, cluster_off, page_lcn,
				0, entry_off, new_dup, old_dup);
	} else {
		err = mft_coords(vol, parent, &vcn, &cluster_off,
				 &page_lcn);
		if (!err)
			err = ntfs_log_txn_update_filename_root(
				t, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				attr_off, entry_off, new_dup, old_dup);
	}
	if (!err && staged_out)
		*staged_out = true;
out_unmap:
	if (icx) {
		ntfs_index_ctx_put(icx);
		icx = NULL;
	}
	unmap_mft_record(index_ni);
out_unlock:
	ntfs_parent_mrec_unlock(index_ni);
	iput(index_vi);
	return err;
}

/*
 * Stage the $FILE_NAME updates for $FILE_NAME attributes that live in
 * extent records (round 113, G59): the five filename staging
 * functions scan only the base record, so a $FILE_NAME that moved
 * to an extent — the base crowded, e.g. after enough ADS (round
 * 107: the $FILE_NAME moves to extent 33 at the 9th ADS) — was
 * never staged, and the parent entry's ctime lagged one op behind
 * $SI after crash+replay (probe_r113a: SI ctime advanced 962,844
 * ticks, parent entry stayed; ntfsck-clean). Walk the live
 * $ATTRIBUTE_LIST for AT_FILE_NAME entries whose record is not the
 * base, map each extent record (map_extent_mft_record, the
 * round-107/111 pattern — mrec_lock -> extent_lock, the order the
 * xattr/EA finishes already use) and stage every $FILE_NAME it
 * holds, mirroring the base scan. The staged record is identical
 * regardless of which record holds the $FILE_NAME:
 * stage_filename_dup reads only the parent reference from the
 * attribute and builds the dup from the parent entry plus the
 * caller's snapshots. A $FILE_NAME is always resident (layout.h),
 * so one list entry per $FILE_NAME; the base scan and this scan
 * cannot double-stage the same attribute, and a repeat staging
 * of one (two list entries, one extent record) is a no-op via
 * stage_filename_dup's self-gate (identical dups compare equal).
 * Locking: every caller runs under the file's mrec_lock; no path
 * takes mrec_lock while holding extent_lock (mft_block_mark
 * releases mrec_lock first; ntfs_attr_record_move_to takes none),
 * so this order cannot ABBA. Returns 0 or -errno (abort).
 */
static int stage_filename_dup_extents(struct ntfs_volume *vol,
				      ntfs_log_txn_t *t,
				      struct ntfs_inode *ni,
				      u64 fn_alloc_old, u64 fn_data_old,
				      u32 flags_old,
				      u64 fn_alloc_new, u64 fn_data_new,
				      u32 flags_new,
				      const u8 *times_old,
				      const u8 *times_new)
{
	size_t off = 0;
	int err = 0;

	if (!ni->attr_list)
		return 0;
	while (off + 26 <= ni->attr_list_size) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(ni->attr_list + off);
		u16 elen = le16_to_cpu(e->length);
		u64 mref;

		if (elen < 26)
			break;
		if (e->type == AT_FILE_NAME) {
			mref = le64_to_cpu(e->mft_reference);
			if (MREF(mref) != ni->mft_no) {
				struct ntfs_inode *ext_ni = NULL;
				struct mft_record *em;
				u16 eoff;
				u32 eused;

				em = map_extent_mft_record(ni, mref, &ext_ni);
				if (IS_ERR(em))
					return PTR_ERR(em);
				eoff = le16_to_cpu(em->attrs_offset);
				eused = le32_to_cpu(em->bytes_in_use);
				while (eoff + 8 <= eused) {
					const struct attr_record *at =
						(const struct attr_record *)
						((const u8 *)em + eoff);
					u32 alen;

					if (at->type == AT_END)
						break;
					alen = le32_to_cpu(at->length);
					if (alen < 8 || eoff + alen > eused) {
						unmap_extent_mft_record(ext_ni);
						return -EINVAL;
					}
					if (at->type == AT_FILE_NAME) {
						err = stage_filename_dup(
							vol, t, ni, at,
							fn_alloc_old,
							fn_data_old,
							flags_old,
							fn_alloc_new,
							fn_data_new,
							flags_new,
							times_old, times_new,
							NULL);
						if (err) {
							unmap_extent_mft_record(
								ext_ni);
							return err;
						}
					}
					eoff += (u16)alen;
				}
				unmap_extent_mft_record(ext_ni);
			}
		}
		off += elen;
	}
	return err;
}

/*
 * Stage the $FILE_NAME updates for a truncate: one UpdateFileNameRoot
 * per $FILE_NAME in the file's record (hard links update every
 * parent), plus every $FILE_NAME in an extent record (round 113,
 * G59 — stage_filename_dup_extents below). The scan mirrors
 * find_attr's bounds — attributes are contiguous from
 * attrs_offset to bytes_in_use, ending at AT_END. The new allocated
 * size is the compressed size for a sparse/compressed file — the
 * $DATA's allocated_size counts the hole — and the new data size
 * comes from the mapped $DATA attribute, as before.
 */
/*
 * Stage the parent's $FILE_NAME dup for a truncate, with the new
 * sizes given explicitly. The wrapper below computes them from the
 * live non-resident $DATA; the conversion-back stage (round 134,
 * G76) passes the resident $DATA's sizes directly (allocated 0, data
 * = the resident value length).
 */
static int stage_truncate_filename_sizes(struct ntfs_journal_truncate *t,
					 struct ntfs_inode *ni,
					 const struct mft_record *mrec,
					 u64 fn_alloc_new, u64 fn_data_new)
{
	u32 flags_new;
	u8 si_new[36];
	u16 off = le16_to_cpu(mrec->attrs_offset);
	u32 used = le32_to_cpu(mrec->bytes_in_use);
	int err = 0;

	flags_new = le32_to_cpu(ni->flags);
	/* Round 102 (G36): the truncate class now stages its $SI
	 * times, so the dup takes them from the snapshots — the
	 * begin snapshot's first 32 bytes as the old times, the
	 * current state's as the new — instead of the entry's,
	 * which lags behind the log (round 73, sweep C12). The
	 * new times are the same si_build the $SI stage just
	 * staged, so the dup and the $SI agree after replay either
	 * way; a loser's undo lands on the true pre-transaction
	 * times, not the pre-previous ones the entry holds. */
	si_build(VFS_I(ni), ni, si_new);
	while (off + 8 <= used) {
		const struct attr_record *at =
			(const struct attr_record *)((const u8 *)mrec + off);
		u32 len;

		if (at->type == AT_END)
			break;
		len = le32_to_cpu(at->length);
		if (len < 8 || off + len > used)
			return -EINVAL;
		if (at->type == AT_FILE_NAME) {
			err = stage_filename_dup(t->vol, t->t, ni, at,
						 t->fn_alloc_old, t->snap.data,
						 t->si_flags_old,
						 fn_alloc_new, fn_data_new,
						 flags_new, t->si_old, si_new,
						 NULL);
			if (err)
				return err;
		}
		off += len;
	}
	return stage_filename_dup_extents(t->vol, t->t, ni,
					  t->fn_alloc_old, t->snap.data,
					  t->si_flags_old,
					  fn_alloc_new, fn_data_new,
					  flags_new, t->si_old, si_new);
}

static int stage_truncate_filename(struct ntfs_journal_truncate *t,
				   struct ntfs_inode *ni,
				   const struct mft_record *mrec,
				   const struct attr_record *data_attr)
{
	u64 fn_alloc_new, fn_data_new;

	if (NInoSparse(ni) || NInoCompressed(ni))
		fn_alloc_new = ni->itype.compressed.size;
	else
		fn_alloc_new = le64_to_cpu(
			data_attr->data.non_resident.allocated_size);
	fn_data_new = le64_to_cpu(data_attr->data.non_resident.data_size);
	return stage_truncate_filename_sizes(t, ni, mrec,
					     fn_alloc_new, fn_data_new);
}

/* find_list_mft is defined later in the file (round 107, G42);
 * the forward declaration keeps the spill staging compiling. */
static int find_list_mft(struct ntfs_inode *ni, __le32 type,
			 const __le16 *name, u8 name_len, u64 lowest_vcn,
			 u64 *mref_out);

/* stage_list_value is defined later in the file (round 107, G42);
 * the forward declaration keeps the spill staging compiling. */
static int stage_list_value(struct ntfs_volume *vol, ntfs_log_txn_t *t,
			    struct ntfs_inode *ni,
			    const struct mft_record *mrec,
			    const struct attr_record *la);

/*
 * Stage the $Bitmap delta for a resize: the clusters the resize
 * freed or allocated, from the set difference of the begin-time
 * and live run lists. Shared by the normal stage and the spill
 * stage (round 114, G60) — both stage the delta first, before
 * the pairs / extension records. Returns 0 or -errno.
 */
static int stage_truncate_bitmap_delta(struct ntfs_journal_truncate *t,
				       struct ntfs_inode *ni)
{
	struct runlist_element *new_rl = NULL;
	size_t new_count = 0, i;
	struct lcn_range *freed = NULL, *allocd = NULL;
	int n_freed, n_allocd;
	int err = 0;

	down_read(&ni->runlist.lock);
	if (ni->runlist.rl) {
		size_t n = 0;

		while (ni->runlist.rl[n].length)
			n++;
		n++;
		new_rl = kmalloc_array(n, sizeof(*new_rl), GFP_NOFS);
		if (new_rl) {
			memcpy(new_rl, ni->runlist.rl,
			       n * sizeof(*new_rl));
			new_count = n;
		}
	}
	up_read(&ni->runlist.lock);
	if (!new_rl) {
		/* Round 134, G76: a conversion-back (shrink to zero
		 * made $DATA resident) leaves no run list at all —
		 * an empty run list, not an error. The freed set is
		 * every begin-time run. */
		new_rl = kmalloc_array(1, sizeof(*new_rl), GFP_NOFS);
		if (!new_rl)
			return -ENOMEM;
		memset(new_rl, 0, sizeof(*new_rl));
		new_count = 1;
	}
	/* Upper bound: one result range per input run. */
	freed = kmalloc_array(t->old_count + new_count,
			      sizeof(*freed), GFP_NOFS);
	allocd = kmalloc_array(t->old_count + new_count,
			       sizeof(*allocd), GFP_NOFS);
	if (!freed || !allocd) {
		err = -ENOMEM;
		goto out;
	}
	n_freed = lcn_ranges_sub(t->old_rl, new_rl,
				 freed, t->old_count + new_count);
	n_allocd = lcn_ranges_sub(new_rl, t->old_rl,
				  allocd, t->old_count + new_count);
	if (n_freed < 0 || n_allocd < 0) {
		err = -ENOSPC;
		goto out;
	}
	for (i = 0; i < (size_t)n_freed && !err; i++)
		err = stage_bitmap_range(t, freed[i].lcn,
					 freed[i].len, false);
	for (i = 0; i < (size_t)n_allocd && !err; i++)
		err = stage_bitmap_range(t, allocd[i].lcn,
					 allocd[i].len, true);
out:
	kfree(freed);
	kfree(allocd);
	kfree(new_rl);
	return err;
}

/*
 * Stage a first $MFT extension in the truncate class (round 114,
 * G60): the resize spilled attributes out of the base record into
 * a new extent record, and the stage must journal the spill
 * instead of aborting — otherwise the extend proceeds unjournaled
 * and a crash+replay loses it (probe_r114c: UpdMapPairs=0,
 * SetSizes=0, replay redone=0, the file reverts to its pre-extend
 * size). Two shapes, one staging: (a) $DATA itself left the base
 * (find_attr NULL) — the extent's Initialize carries its new
 * pairs and sizes; (b) $DATA stayed in the base but shifted
 * ($FILE_NAME / $SD moved out, the list was inserted) — the
 * stage's offset check would abort, and the pairs/sizes records
 * cannot describe a moved attribute (their offset is only valid
 * against one layout, and the undo would land at the wrong offset
 * after the layout shifts back). Both stage as a whole-record
 * replacement of the base (G40a: Deallocate with the begin-time
 * bytes as undo, then Initialize with the live bytes as redo —
 * which carries the new $DATA pairs/sizes, the list and the $SI)
 * plus Initialize for each new extent record, mirroring
 * stage_xattr_mft_extension (round 107) for the extent half. The
 * $Bitmap delta for the resize's clusters is staged by the
 * caller, first. A non-resident $ATTRIBUTE_LIST aborts D7
 * (-EAGAIN) — this class stages no list-value record (the xattr
 * class's stage_xattr_list_value is the shape for it, if a spill
 * ever grows a non-resident list). A grown $MFT aborts D7 too.
 * On any failure the caller aborts the transaction and the resize
 * proceeds unjournaled; the mft_ext_unjournaled flag is set so
 * the next create/xattr begin forces the $MFT layout to disk.
 * Returns 0 or -errno.
 */
static int stage_truncate_mft_extension(struct ntfs_journal_truncate *t,
					struct ntfs_inode *ni,
					const struct mft_record *mrec)
{
	struct ntfs_volume *vol = t->vol;
	ntfs_log_txn_t *txn = t->t;
	u64 base_mft = ni->mft_no;
	u64 ext_mrefs[8];
	int n_ext = 0, i;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err = 0;
	bool list_nonres = false;
	const struct attr_record *list_attr = NULL;

	if (!ni->attr_list || !t->rec_old)
		return -ENOENT;
	/* $MFT growth check (the xattr class's rule). */
	{
		struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
		struct ntfs_inode *bmp_ni = NTFS_I(vol->mftbmp_ino);

		if (mft_ni->allocated_size != t->mft_data_alloc ||
		    mft_ni->data_size != t->mft_data_size ||
		    bmp_ni->allocated_size != t->mft_bmp_alloc ||
		    bmp_ni->data_size != t->mft_bmp_size ||
		    mft_ni->attr_list_size != t->mft_list_len) {
			vol->mft_ext_unjournaled = true;
			return -EAGAIN;
		}
	}
	/* Collect the new extent records: distinct non-base
	 * mft_reference values in the live list. The begin had no
	 * list (begin returns NULL when one exists), so every
	 * non-base entry is new in this transaction. Cap 8: one op
	 * allocates at most a handful; more aborts (D7). */
	{
		size_t off = 0;

		while (off + 26 <= ni->attr_list_size) {
			const struct attr_list_entry *e =
				(const struct attr_list_entry *)
				(ni->attr_list + off);
			u16 elen = le16_to_cpu(e->length);
			u64 mref;
			int j;

			if (elen < 26) {
				vol->mft_ext_unjournaled = true;
				return -EAGAIN;
			}
			mref = le64_to_cpu(e->mft_reference);
			if (MREF(mref) != base_mft) {
				for (j = 0; j < n_ext; j++)
					if (ext_mrefs[j] == mref)
						break;
				if (j == n_ext) {
					if (n_ext >= 8) {
						vol->mft_ext_unjournaled = true;
						return -EAGAIN;
					}
					ext_mrefs[n_ext++] = mref;
				}
			}
			off += elen;
		}
	}
	if (n_ext == 0) {
		/* A list exists but names no extent: nothing moved
		 * out — a real inconsistency, not a spill. */
		return -ENOENT;
	}
	/* The list itself: a non-resident list's value lives in
	 * clusters the base record does not carry, so its value is
	 * staged after the base Initialize (step 6 below), mirroring
	 * the xattr class. Only a missing list aborts here. */
	{
		const struct attr_record *la;
		u16 la_off = 0;

		la = find_attr(mrec, AT_ATTRIBUTE_LIST, NULL, 0, &la_off);
		if (!la) {
			vol->mft_ext_unjournaled = true;
			return -EAGAIN;
		}
		list_nonres = la->non_resident;
		list_attr = la;
	}
	/* Initialize each new extent record with its bytes as they
	 * stand now (moved attributes + the new $DATA pairs/sizes
	 * when $DATA moved). Mapped live through the FILE's base
	 * inode (round 94). */
	for (i = 0; i < n_ext && !err; i++) {
		struct ntfs_inode *ext_ni = NULL;
		struct mft_record *em;
		u8 *copy;
		u32 len;

		err = 0;
		em = map_extent_mft_record(ni, ext_mrefs[i], &ext_ni);
		if (IS_ERR(em)) {
			err = PTR_ERR(em);
			break;
		}
		len = le32_to_cpu(em->bytes_in_use);
		if (len < (u32)le16_to_cpu(em->attrs_offset) + 8 ||
		    len > vol->mft_record_size) {
			unmap_extent_mft_record(ext_ni);
			err = -EIO;
			break;
		}
		copy = kmalloc(len, GFP_NOFS);
		if (!copy) {
			unmap_extent_mft_record(ext_ni);
			err = -ENOMEM;
			break;
		}
		memcpy(copy, em, len);
		unmap_extent_mft_record(ext_ni);
		err = mft_coords(vol, MREF(ext_mrefs[i]), &vcn,
				 &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_init_record(
				txn, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn, copy, len);
		kfree(copy);
	}
	if (err) {
		vol->mft_ext_unjournaled = true;
		return err;
	}
	/* Whole-record replacement of the base (G40a): Deallocate
	 * with the begin-time bytes as undo, then Initialize with
	 * the live bytes as redo. The live bytes carry the new
	 * $DATA pairs/sizes (when $DATA stayed), the list, and the
	 * $SI — no DeleteAttr / CreateAttr / pairs / sizes records
	 * are staged for the base, so no record depends on an
	 * offset the spill moved. */
	err = mft_coords(vol, base_mft, &vcn, &cluster_off, &page_lcn);
	if (!err)
		err = ntfs_log_txn_deallocate_record(
			txn, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			(const u8 *)t->rec_old, t->rec_old_len);
	if (!err)
		err = ntfs_log_txn_init_record(
			txn, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			(const u8 *)mrec, le32_to_cpu(mrec->bytes_in_use));
	if (err) {
		vol->mft_ext_unjournaled = true;
		return err;
	}
	/* A non-resident list's value, after the base Initialize
	 * (the pairs must precede the value at replay, D4) — the
	 * xattr class's shape, via the shared stage_list_value. */
	if (list_nonres) {
		err = stage_list_value(vol, txn, ni, mrec, list_attr);
		if (err) {
			vol->mft_ext_unjournaled = true;
			return err;
		}
	}
	/* The $MFT:$BITMAP bit for each new record, last (the
	 * create class's order). */
	for (i = 0; i < n_ext && !err; i++) {
		err = bitmap_coords(vol, MREF(ext_mrefs[i]), &vcn,
				    &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_set_bitmap(
				txn, vol->log_mft_bitmap_attr,
				vcn, cluster_off, page_lcn,
				(u32)MREF(ext_mrefs[i]), 1, true);
	}
	if (err) {
		vol->mft_ext_unjournaled = true;
		return err;
	}
	t->ext_staged = true;
	return 0;
}

/*
 * Stage a truncate whose $DATA spilled out of the base record
 * (round 114, G60) — either shape (a) $DATA left the base or (b)
 * $DATA stayed but shifted. The $Bitmap delta first, then the
 * extension (stage_truncate_mft_extension: extent Initialize +
 * whole-record replacement of the base), then the parent's
 * $FILE_NAME. The $FILE_NAME dup takes the $DATA sizes from
 * wherever $DATA lives now (base record for shape (b), extent
 * record for shape (a)). No separate $SI record: the $SI rides
 * the base replacement. Returns 0 or -errno (the caller aborts
 * and the resize proceeds unjournaled).
 */
static int stage_truncate_spill(struct ntfs_journal_truncate *t,
				struct ntfs_inode *ni,
				const struct mft_record *mrec)
{
	const struct attr_record *da;
	u16 da_off = 0;
	int err;

	err = stage_truncate_bitmap_delta(t, ni);
	if (err)
		return err;
	err = stage_truncate_mft_extension(t, ni, mrec);
	/* Round 205 test hook: the growth check's verdict for the
	 * last truncate stage (the EA/xattr/cwrite hooks' shape).
	 * -EAGAIN here is the test's trigger pin. */
	ntfs_test_truncate_mft_ext_err = err;
	if (err)
		return err;
	/* The $FILE_NAME dup: $DATA sizes from wherever $DATA lives
	 * now. The base record holds no $FILE_NAME any more (it
	 * moved to the extent); stage_truncate_filename's base walk
	 * finds nothing and stage_filename_dup_extents stages the
	 * extent's entry. */
	da = find_attr(mrec, AT_DATA, NULL, 0, &da_off);
	if (da && da->non_resident)
		return stage_truncate_filename(t, ni, mrec, da);
	{
		u64 data_mref = 0;
		struct ntfs_inode *ext_ni = NULL;
		struct mft_record *em;

		err = find_list_mft(ni, AT_DATA, NULL, 0, 0, &data_mref);
		if (err)
			return err;
		if (MREF(data_mref) == ni->mft_no)
			return -ENOENT;
		em = map_extent_mft_record(ni, data_mref, &ext_ni);
		if (IS_ERR(em))
			return PTR_ERR(em);
		da = find_attr(em, AT_DATA, NULL, 0, &da_off);
		if (!da || !da->non_resident) {
			unmap_extent_mft_record(ext_ni);
			return -ENOENT;
		}
		err = stage_truncate_filename(t, ni, mrec, da);
		unmap_extent_mft_record(ext_ni);
	}
	return err;
}

/*
 * Round 134, G76: stage a truncate that converted $DATA back to
 * resident (shrink to zero calls ntfs_attr_make_resident). The
 * begin snapshot holds the non-resident $DATA (a begin with a
 * resident $DATA never opens a transaction, so a live resident
 * $DATA here is a conversion, not a steady state); the live record
 * holds the resident form. Stage it as Delete+Create (the G52/G75
 * shape): the $Bitmap delta first (the freed clusters — the live
 * run list is empty, so the delta is every begin-time run), then
 * DeleteAttribute with the begin-time non-resident bytes from the
 * whole-record snapshot as undo, CreateAttribute with the live
 * resident header, then the $SI and $FILE_NAME tail (the $FILE_NAME
 * dup takes allocated 0 and the resident value length — the
 * resident form occupies no clusters). No value flush: the resident
 * value rides the CreateAttribute itself. The $DATA must still sit
 * where begin found it; a move is the spill shape. Returns 0 or
 * -errno (the caller aborts and the resize proceeds unjournaled).
 */
static int stage_truncate_conversion_back(struct ntfs_journal_truncate *t,
					  struct ntfs_inode *ni,
					  const struct mft_record *mrec,
					  const struct attr_record *a,
					  u16 off)
{
	u64 vcn, page_lcn;
	u16 cluster_off;
	u32 begin_len;
	int err;

	if (off != t->snap.attr_off)
		return -ENOENT;
	if (!t->rec_old || t->snap.attr_off + 8 > t->rec_old_len)
		return -EIO;
	begin_len = le32_to_cpu(
		*(const __le32 *)(t->rec_old + t->snap.attr_off + 4));
	if (begin_len < 8 ||
	    t->snap.attr_off + begin_len > t->rec_old_len)
		return -EIO;
	err = mft_coords(t->vol, ni->mft_no,
			 &vcn, &cluster_off, &page_lcn);
	if (err)
		return err;
	err = stage_truncate_bitmap_delta(t, ni);
	if (err)
		return err;
	err = ntfs_log_txn_delete_attr(t->t, t->vol->log_mft_data_attr,
				       vcn, cluster_off, page_lcn,
				       t->snap.attr_off,
				       t->rec_old + t->snap.attr_off,
				       begin_len);
	if (err)
		return err;
	err = stage_create_attr_at(t->t, t->vol, ni->mft_no, mrec,
				   AT_DATA, NULL, 0, false);
	if (err)
		return err;
	err = stage_si_36(t->vol, t->t, t->si_old, t->si_attr_off,
			  t->si_value_off, ni, mrec,
			  vcn, cluster_off, page_lcn);
	if (err)
		return err;
	return stage_truncate_filename_sizes(
		t, ni, mrec, 0,
		le32_to_cpu(a->data.resident.value_length));
}

int ntfs_journal_truncate_stage(struct ntfs_journal_truncate *t,
				struct ntfs_inode *ni,
				const struct mft_record *mrec)
{
	const struct attr_record *a;
	u16 off = 0, pairs_off;
	u32 len;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (!t || !t->snap_ok)
		return -ENOENT;
	a = find_attr(mrec, AT_DATA, NULL, 0, &off);
	if (!a || !a->non_resident) {
		/* Round 114, G60: $DATA left the base record — the
		 * resize spilled it (with $FILE_NAME / $SD) to a new
		 * extent record. Stage the spill instead of aborting;
		 * without it the extend proceeds unjournaled and a
		 * crash+replay loses it. A file with no list at all
		 * here is a conversion, not a spill — still -ENOENT,
		 * unless the live $DATA is resident: that is the
		 * conversion-back (shrink to zero), staged by
		 * stage_truncate_conversion_back (round 134, G76). */
		if (ni->attr_list)
			return stage_truncate_spill(t, ni, mrec);
		if (a)
			return stage_truncate_conversion_back(t, ni, mrec,
							      a, off);
		return -ENOENT;
	}
	len = le32_to_cpu(a->length);
	pairs_off = le16_to_cpu(a->data.non_resident.mapping_pairs_offset);
	/* The attribute itself must not have moved; the header fields
	 * may legitimately flip. An extend by a hole flips the file
	 * sparse, which inserts the 8-byte compressed_size field and
	 * moves name_offset and mapping_pairs_offset by 8 (and sets
	 * ATTR_IS_SPARSE) — the pairs record carries the old and new
	 * header, so that flip is journaled, not a reason to abort.
	 * But a move of the attribute itself (off != snap.attr_off)
	 * is the spill shape (b): attributes moved out to a new
	 * extent and the list was inserted, shifting $DATA within
	 * the base. The pairs/sizes records cannot describe a moved
	 * attribute, so stage the spill (whole-record replacement)
	 * instead of aborting. A file with no list at all here is a
	 * conversion, not a spill — still -ENOENT. */
	if (off != t->snap.attr_off) {
		if (ni->attr_list)
			return stage_truncate_spill(t, ni, mrec);
		return -ENOENT;
	}
	if (pairs_off >= len)
		return -EIO;
	err = mft_coords(t->vol, ni->mft_no,
			 &vcn, &cluster_off, &page_lcn);
	if (err)
		return err;

	/* The $Bitmap delta first: the clusters the resize freed or
	 * allocated, from the set difference of the run lists. */
	err = stage_truncate_bitmap_delta(t, ni);
	if (err)
		goto out;

	/* The mapping pairs next, when they changed. */
	if (len - pairs_off != t->snap.pairs_len ||
	    memcmp((const u8 *)a + pairs_off, t->snap.pairs,
		   t->snap.pairs_len) != 0) {
		err = ntfs_log_txn_update_mapping_pairs(
			t->t, t->vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			off, pairs_off,
			le16_to_cpu(a->flags), le16_to_cpu(a->name_offset),
			(const u8 *)a + pairs_off, (u16)(len - pairs_off),
			t->snap.flags, t->snap.name_off, t->snap.pairs_off,
			t->snap.pairs, t->snap.pairs_len);
		if (err)
			goto out;
	}

	/* The sizes last, when they changed. */
	{
		u64 alloc = le64_to_cpu(a->data.non_resident.allocated_size);
		u64 valid = le64_to_cpu(a->data.non_resident.initialized_size);
		u64 data = le64_to_cpu(a->data.non_resident.data_size);
		u64 total = pairs_off >= 0x48 ?
			le64_to_cpu(a->data.non_resident.compressed_size) : 0;

		if (alloc != t->snap.alloc || valid != t->snap.valid ||
		    data != t->snap.data || total != t->snap.total) {
			err = ntfs_log_txn_set_attr_sizes(
				t->t, t->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				off, alloc, valid, data, total,
				t->snap.alloc, t->snap.valid,
				t->snap.data, t->snap.total);
			if (err)
				goto out;
		}
	}

	/* The $STANDARD_INFORMATION times + flags, when anything in
	 * the 36 bytes changed (round 102, sweep G36). This replaces
	 * the flags-only record the stage used to write: a resize
	 * that flips the file sparse still stages the flags change
	 * (now inside the 36 bytes, so the replay keeps the $DATA
	 * and the $SI in agreement — without a record the replay
	 * leaves the $DATA sparse and the $SI not, and libntfs-3g
	 * refuses the attribute ("corrupt attribute flags (0x8000
	 * <> 0x0)")), and a plain resize now stages the times the
	 * truncate moved (mtime/ctime), which the flags-only record
	 * never carried. The new times are already in memory: the
	 * truncate bumps them before the stage (ntfs_truncate_vfs),
	 * so si_build reads the post-resize state. Stage only on
	 * change, and only while the $SI still sits where begin
	 * found it — anything else aborts. */
	err = stage_si_36(t->vol, t->t, t->si_old, t->si_attr_off,
			  t->si_value_off, ni, mrec,
			  vcn, cluster_off, page_lcn);
	if (err)
		goto out;

	/* The parent's $FILE_NAME, last: its duplicated sizes and flags
	 * must agree with the resized $DATA after the replay, whatever
	 * instant the crash hits. A failure here aborts the whole
	 * transaction (the resize then proceeds unjournaled). */
	err = stage_truncate_filename(t, ni, mrec, a);
	if (err)
		goto out;

out:
	return err;
}

/* stamp_mr_lsn_extents is defined later in the file (round 107,
 * G42); the forward declaration keeps the truncate and setattr
 * commits compiling (round 114, G60). */
static void stamp_mr_lsn_extents(struct ntfs_inode *ni, u64 last_lsn);

int ntfs_journal_truncate_commit(struct ntfs_journal_truncate *t,
				 struct ntfs_inode *ni)
{
	uint64_t last_lsn = 0;
	struct mft_record *m;
	int err;

	if (!t)
		return -EINVAL;
	err = ntfs_log_txn_commit(t->t, NULL, &last_lsn);
	if (!err) {
		/* Stamp MR_LSN into the file's record before the
		 * metadata flush, as in the other commits: without
		 * the stamp a second replay would re-apply the
		 * sizes/pairs records onto a record that already
		 * carries their effects. */
		m = map_mft_record(ni);
		if (IS_ERR(m))
			err = PTR_ERR(m);
		else {
			m->lsn = cpu_to_le64(last_lsn);
			mark_mft_record_dirty(ni);
			unmap_mft_record(ni);
		}
		/* Round 114, G60: stamp the extent records too — a
		 * spilled $DATA's Initialize must not be re-applied by
		 * a second replay. No-op when there is no list. */
		if (!err)
			stamp_mr_lsn_extents(ni, last_lsn);
	}
	/* Round 199: snapshot the ledger to the test hook and clear it. */
	ntfs_alloc_ledger_end(t->vol);
	atomic_dec(&t->vol->log_txn_open);
	mutex_unlock(&t->vol->log_txn_lock);
	free_truncate_snapshot(t);
	kfree(t);
	return err;
}

/* ---- setattr (Phase 3) -------------------------------------------------- */

static void free_setattr_snapshot(struct ntfs_journal_setattr *st)
{
	if (!st)
		return;
	kfree(st->ea_old);
	st->ea_old = NULL;
	kfree(st->data_old);
	st->data_old = NULL;
	st->data_present = false;
	free_snapshot(&st->sd_sds_snap);
	kfree(st->sd_sds_old_rl);
	st->sd_sds_old_rl = NULL;
	st->sd_sds_old_count = 0;
}

/*
 * Build the $STANDARD_INFORMATION's first 36 bytes (four times +
 * file_attributes) from in-memory state, exactly as
 * ntfs_inode_sync_standard_information writes them at inode sync:
 * creation_time from ni->i_crtime, mtime/ctime/atime from the
 * inode, flags from ni->flags. All little-endian, as stored.
 */
static void si_build(struct inode *vi, struct ntfs_inode *ni, u8 out[36])
{
	__le64 v64;
	__le32 v32;

	v64 = utc2ntfs(ni->i_crtime);
	memcpy(out + 0, &v64, sizeof(v64));
	v64 = utc2ntfs(inode_get_mtime(vi));
	memcpy(out + 8, &v64, sizeof(v64));
	v64 = utc2ntfs(inode_get_ctime(vi));
	memcpy(out + 16, &v64, sizeof(v64));
	v64 = utc2ntfs(inode_get_atime(vi));
	memcpy(out + 24, &v64, sizeof(v64));
	v32 = ni->flags;
	memcpy(out + 32, &v32, sizeof(v32));
}

int ntfs_journal_setattr_begin(struct ntfs_volume *vol,
			       struct ntfs_inode *ni,
			       struct ntfs_journal_setattr **out)
{
	struct ntfs_journal_setattr *st;
	struct mft_record *m;
	struct inode *vi = VFS_I(ni);
	int err;

	*out = NULL;
	if (!vol->log_writer)
		return 0;
	/* Regular files and directories only, the create class's
	 * scope. Symlinks and special files proceed unjournaled —
	 * their reparse staging belongs to their own classes. */
	if (!S_ISREG(vi->i_mode) && !S_ISDIR(vi->i_mode))
		return 0;
	st = kmalloc(sizeof(*st), GFP_NOFS);
	if (!st)
		return -ENOMEM;
	st->vol = vol;
	st->t = NULL;
	st->si_attr_off = 0;
	st->si_value_off = 0;
	st->si_flags_old = 0;
	st->fn_alloc_old = 0;
	st->fn_data_old = 0;
	st->ea_info_present = false;
	st->ea_present = false;
	st->ea_value_len = 0;
	st->ea_old = NULL;
	st->data_present = false;
	st->data_attr_off = 0;
	st->data_old_len = 0;
	st->data_old = NULL;
	st->jt = NULL;
	st->truncate_failed = false;
	st->truncate_ext_staged = false;
	st->sd_alloc_done = false;
	st->sd_old_id = 0;
	st->sd_new_id = 0;
	st->sd_hash = 0;
	st->sd_sii_inserted = false;
	st->sd_sdh_inserted = false;
	st->sd_sds_snap.pairs = NULL;
	st->sd_sds_old_rl = NULL;
	st->sd_sds_old_count = 0;
	st->secure_mft_no = 0;
	/* The $SI snapshot is in-memory state: the mapped record
	 * lags behind the log, and a mapped snapshot's undo would
	 * restore the pre-previous state. */
	si_build(vi, ni, st->si_old);
	st->si_flags_old = le32_to_cpu(ni->flags);
	/* The $FILE_NAME old sizes, the sync_filename rule. */
	if (S_ISDIR(vi->i_mode)) {
		st->fn_alloc_old = 0;
		st->fn_data_old = 0;
	} else {
		unsigned long flags;

		read_lock_irqsave(&ni->size_lock, flags);
		if (NInoSparse(ni) || NInoCompressed(ni))
			st->fn_alloc_old = ni->itype.compressed.size;
		else
			st->fn_alloc_old = ni->allocated_size;
		st->fn_data_old = ni->data_size;
		read_unlock_irqrestore(&ni->size_lock, flags);
	}
	/* The $SI offsets and the $EA pair, from the mapped record.
	 * A missing or too-short $SI is a begin failure (the resize
	 * then proceeds unjournaled); a non-resident $EA means the
	 * file never begins (this class cannot describe it). */
	m = map_mft_record(ni);
	if (IS_ERR(m)) {
		err = PTR_ERR(m);
		goto out_free;
	}
	{
		const struct attr_record *si;
		u16 si_off = 0;

		si = find_attr(m, AT_STANDARD_INFORMATION, NULL, 0, &si_off);
		if (!si || si->non_resident ||
		    le16_to_cpu(si->data.resident.value_offset) + 36 >
			    le32_to_cpu(si->length)) {
			err = -ENOENT;
			goto out_unmap;
		}
		st->si_attr_off = si_off;
		st->si_value_off =
			le16_to_cpu(si->data.resident.value_offset);
	}
	{
		const struct attr_record *ei, *ea;
		u16 ei_off = 0, ea_off = 0;

		ei = find_attr(m, AT_EA_INFORMATION, NULL, 0, &ei_off);
		if (ei) {
			u16 vlen;

			if (ei->non_resident ||
			    le16_to_cpu(ei->data.resident.value_length) !=
				    sizeof(struct ea_information)) {
				err = -ENOENT;
				goto out_unmap;
			}
			vlen = le16_to_cpu(ei->data.resident.value_offset);
			memcpy(st->ea_info_old,
			       (const u8 *)ei + vlen, sizeof(st->ea_info_old));
			st->ea_info_present = true;
		}
		ea = find_attr(m, AT_EA, NULL, 0, &ea_off);
		if (ea) {
			u16 vlen;

			if (ea->non_resident) {
				err = 0;
				goto out_nonresident;
			}
			vlen = le16_to_cpu(ea->data.resident.value_length);
			st->ea_old = kmalloc(vlen, GFP_NOFS);
			if (!st->ea_old) {
				err = -ENOMEM;
				goto out_unmap;
			}
			memcpy(st->ea_old,
			       (const u8 *)ea +
				       le16_to_cpu(ea->data.resident.value_offset),
			       vlen);
			st->ea_value_len = vlen;
			st->ea_present = true;
		}
	}
	unmap_mft_record(ni);
	mutex_lock(&vol->log_txn_lock);
	err = ntfs_log_txn_begin(vol->log_writer, &st->t);
	if (err) {
		mutex_unlock(&vol->log_txn_lock);
		goto out_free;
	}
	/* Flush-on-pressure (round 299, as in the create begin): a
	 * burst of journaled setattrs fills the log the same way a
	 * burst of creates did (round 53). See the truncate begin. */
	ntfs_journal_maybe_flush_log(vol);
	atomic_inc(&vol->log_txn_open);
	/* Round 199: install the abort-undo ledger for this transaction.
	 * A joined truncate carrier records into it through the outer
	 * transaction's ledger; it never installs or ends its own. */
	ntfs_alloc_ledger_begin(vol);
	*out = st;
	return 0;

out_nonresident:
	/* A non-resident $EA: this class cannot describe the file.
	 * Return 0 with *out NULL — proceed unjournaled, by design,
	 * not a failure. */
	unmap_mft_record(ni);
	free_setattr_snapshot(st);
	kfree(st);
	*out = NULL;
	return 0;
out_unmap:
	unmap_mft_record(ni);
out_free:
	free_setattr_snapshot(st);
	kfree(st);
	return err;
}

void ntfs_journal_setattr_abort(struct ntfs_journal_setattr *st)
{
	if (!st)
		return;
	/* Round 205, abort-undo step 5: when the joined truncate
	 * staged an $MFT extension and then its stage failed, the
	 * extension is in memory only — neither journaled nor on
	 * disk. Mark it so the next journaled begin forces the $MFT
	 * layout to disk before snapshotting. The EA abort's shape
	 * (round 115); the growth-check abort itself already sets
	 * the flag inside stage_truncate_mft_extension, so this is
	 * the net for the staged-then-later-stage-failed case, via
	 * truncate_ext_staged (set by ntfs_truncate_vfs before it
	 * drops the carrier). */
	if (st->truncate_ext_staged)
		st->vol->mft_ext_unjournaled = true;
	/* Round 205, abort-undo step 5: append the ledger's
	 * compensating undo as an ACTIVE transaction, so the next
	 * replay clears the bits this aborted op set (design §3.1).
	 * The ledger is read before it is snapshotted and cleared
	 * by ntfs_alloc_ledger_end below. When the append is skipped
	 * (no ledger, an incomplete or empty ledger, a staging
	 * failure, or a full compensating-tid list) fall back to a
	 * plain abort — today's leak, not a corruption. The
	 * compensating transaction is forgotten by the setattr
	 * op-end force-write (ntfs_setattr_force_write) once the
	 * layout is durable; until then it stays ACTIVE by design,
	 * and replaying it undoes exactly the bits the aborted op
	 * set. */
	if (!ntfs_journal_abort_append_comp(st->vol, st->t))
		(void)ntfs_log_txn_abort(st->t);
	/* Round 199: snapshot the ledger to the test hook and clear it. */
	ntfs_alloc_ledger_end(st->vol);
	atomic_dec(&st->vol->log_txn_open);
	mutex_unlock(&st->vol->log_txn_lock);
	free_setattr_snapshot(st);
	kfree(st);
}

void ntfs_journal_setattr_mark_truncate_unjournaled(
	struct ntfs_journal_setattr *st)
{
	if (st)
		st->truncate_failed = true;
}

/* Round 205: record on the outer transaction that the joined
 * truncate staged an $MFT extension before its stage failed.
 * Called by ntfs_truncate_vfs from out_abort, before it drops the
 * carrier at join_free — the carrier's own ext_staged flag dies
 * with it, and the outer abort is the only place left that can
 * mark the extension unjournaled. The growth-check abort already
 * sets the flag inside stage_truncate_mft_extension, so this is
 * the net for the staged-then-later-stage-failed case. */
void ntfs_journal_setattr_note_truncate_ext_staged(
	struct ntfs_journal_setattr *st,
	struct ntfs_journal_truncate *t)
{
	if (st && t && t->ext_staged)
		st->truncate_ext_staged = true;
}

int ntfs_journal_setattr_snapshot_data(struct ntfs_journal_setattr *st,
				       struct ntfs_inode *ni)
{
	struct mft_record *m;
	const struct attr_record *a;
	u16 off = 0;
	u32 len;
	int err = 0;

	if (!st)
		return -EINVAL;
	/* Directories have no $DATA: nothing to snapshot, and the
	 * $DATA stage step stays a no-op. */
	if (!S_ISREG(VFS_I(ni)->i_mode))
		return 0;
	m = map_mft_record(ni);
	if (IS_ERR(m))
		return PTR_ERR(m);
	a = find_attr(m, AT_DATA, NULL, 0, &off);
	if (!a) {
		/* No $DATA in the base record: attribute list, $DATA
		 * in an extent. The stage could not describe the
		 * change, so fail and let the caller abort the
		 * transaction rather than commit a $SI without its
		 * $DATA. */
		err = -ENOENT;
		goto out_unmap;
	}
	len = le32_to_cpu(a->length);
	st->data_old = kmalloc(len, GFP_NOFS);
	if (!st->data_old) {
		err = -ENOMEM;
		goto out_unmap;
	}
	memcpy(st->data_old, a, len);
	st->data_old_len = len;
	st->data_attr_off = off;
	st->data_present = true;
out_unmap:
	unmap_mft_record(ni);
	return err;
}

/*
 * Stage one $STANDARD_INFORMATION record: the 36 bytes built from
 * current in-memory state against a begin snapshot. The $SI must
 * still sit where begin found it; anything else aborts. Stages
 * only on change. Shared by the setattr class (which stages its
 * own snapshot) and the xattr class.
 */
static int stage_si_36(struct ntfs_volume *vol, ntfs_log_txn_t *t,
		       const u8 si_old[36], u16 si_attr_off,
		       u16 si_value_off, struct ntfs_inode *ni,
		       const struct mft_record *mrec,
		       u64 vcn, u16 cluster_off, u64 page_lcn)
{
	u8 si_new[36];
	const struct attr_record *si;
	u16 si_off = 0;

	si_build(VFS_I(ni), ni, si_new);
	if (!memcmp(si_new, si_old, sizeof(si_new)))
		return 0;
	si = find_attr(mrec, AT_STANDARD_INFORMATION, NULL, 0, &si_off);
	if (!si || si->non_resident || si_off != si_attr_off ||
	    le16_to_cpu(si->data.resident.value_offset) !=
		    si_value_off)
		return -ENOENT;
	return ntfs_log_txn_update_resident(
		t, vol->log_mft_data_attr,
		vcn, cluster_off, page_lcn,
		si_off, si_value_off,
		si_new, sizeof(si_new), si_old, 36);
}

static int stage_setattr_si(struct ntfs_journal_setattr *st,
			    struct ntfs_inode *ni,
			    const struct mft_record *mrec,
			    u64 vcn, u16 cluster_off, u64 page_lcn)
{
	return stage_si_36(st->vol, st->t, st->si_old, st->si_attr_off,
			   st->si_value_off, ni, mrec,
			   vcn, cluster_off, page_lcn);
}

/*
 * Stage the $EA_INFORMATION and $EA records, net effect. The values
 * are re-read from the mapped record at stage time — resident $EA
 * writes land straight in the mapped record, so the stage sees the
 * final bytes. Cases:
 *
 *   - absent at begin, present at stage: CreateAttribute for the
 *     pair (the create_ea pattern), $EA_INFORMATION first;
 *   - present at begin, absent at stage: -ENOENT (nothing in a
 *     setattr removes the pair; refusing to guess);
 *   - present both times: UpdateResidentValue for each value that
 *     changed, whole value. A length change aborts (-ENOENT): the
 *     UpdateResidentValue resize path is unproven here, and adding
 *     a $LX* entry to a file that already has other EAs grows the
 *     $EA value. A non-resident $EA at stage aborts the same way.
 *     An attribute that moved is fine — the current offset is
 *     staged, and the replay applies the transaction's records in
 *     order (the $DATA resize records come first and move it to
 *     exactly that offset).
 */
static int stage_setattr_ea(struct ntfs_journal_setattr *st,
			    struct ntfs_inode *ni,
			    const struct mft_record *mrec,
			    u64 vcn, u16 cluster_off, u64 page_lcn)
{
	const struct attr_record *ei, *ea;
	u16 ei_off = 0, ea_off = 0;
	int err;

	ei = find_attr(mrec, AT_EA_INFORMATION, NULL, 0, &ei_off);
	ea = find_attr(mrec, AT_EA, NULL, 0, &ea_off);
	if (!st->ea_info_present && !st->ea_present) {
		if (!ei && !ea)
			return 0;
		if (!ei || !ea)
			return -ENOENT;
		/* The pair was created by this setattr: stage both
		 * as CreateAttributes, $EA_INFORMATION first. */
		err = stage_create_attr(st->t, st->vol, ni, mrec,
					AT_EA_INFORMATION, NULL, 0, false);
		if (err)
			return err;
		return stage_create_attr(st->t, st->vol, ni, mrec,
					 AT_EA, NULL, 0, false);
	}
	if (!ei || !ea)
		return -ENOENT;
	if (ei->non_resident || ea->non_resident)
		return -ENOENT;
	if (le16_to_cpu(ea->data.resident.value_length) !=
	    st->ea_value_len)
		return -ENOENT;
	/* $EA_INFORMATION first, then $EA — the create order. Its
	 * value is always 8 bytes; anything else is a record this
	 * class cannot describe. */
	if (le16_to_cpu(ei->data.resident.value_length) !=
	    sizeof(struct ea_information))
		return -ENOENT;
	{
		const u8 *new_info = (const u8 *)ei +
			le16_to_cpu(ei->data.resident.value_offset);

		if (memcmp(new_info, st->ea_info_old,
			   sizeof(st->ea_info_old)) != 0) {
			err = ntfs_log_txn_update_resident(
				st->t, st->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				ei_off,
				le16_to_cpu(ei->data.resident.value_offset),
				new_info, sizeof(struct ea_information),
				st->ea_info_old,
				sizeof(struct ea_information));
			if (err)
				return err;
		}
	}
	{
		const u8 *new_ea = (const u8 *)ea +
			le16_to_cpu(ea->data.resident.value_offset);

		if (memcmp(new_ea, st->ea_old, st->ea_value_len) != 0) {
			err = ntfs_log_txn_update_resident(
				st->t, st->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				ea_off,
				le16_to_cpu(ea->data.resident.value_offset),
				new_ea, st->ea_value_len,
				st->ea_old, st->ea_value_len);
			if (err)
				return err;
		}
	}
	return 0;
}

/*
 * Stage the parent's $FILE_NAME updates for a setattr: one
 * UpdateFileNameRoot per $FILE_NAME in the file's record (hard links
 * update every parent), via the shared helper. The new sizes follow
 * the sync_filename rule (0 for a directory, compressed.size for
 * sparse/compressed, allocated_size otherwise); the new flags are
 * the file's current flags.
 */
static int stage_setattr_filename(struct ntfs_journal_setattr *st,
				  struct ntfs_inode *ni,
				  const struct mft_record *mrec)
{
	u64 fn_alloc_new, fn_data_new;
	u32 flags_new;
	u8 si_new[36];
	u16 off = le16_to_cpu(mrec->attrs_offset);
	u32 used = le32_to_cpu(mrec->bytes_in_use);
	int err = 0;

	if (S_ISDIR(VFS_I(ni)->i_mode)) {
		fn_alloc_new = 0;
		fn_data_new = 0;
	} else {
		unsigned long flags;

		read_lock_irqsave(&ni->size_lock, flags);
		if (NInoSparse(ni) || NInoCompressed(ni))
			fn_alloc_new = ni->itype.compressed.size;
		else
			fn_alloc_new = ni->allocated_size;
		fn_data_new = ni->data_size;
		read_unlock_irqrestore(&ni->size_lock, flags);
	}
	flags_new = le32_to_cpu(ni->flags);
	/* Round 73 (sweep C12): the dup's times come from the $SI
	 * snapshots — old at begin, new now — the same in-memory
	 * rule as the $SI record itself, never from the entry. */
	si_build(VFS_I(ni), ni, si_new);
	while (off + 8 <= used) {
		const struct attr_record *at =
			(const struct attr_record *)((const u8 *)mrec + off);
		u32 len;

		if (at->type == AT_END)
			break;
		len = le32_to_cpu(at->length);
		if (len < 8 || off + len > used)
			return -EINVAL;
		if (at->type == AT_FILE_NAME) {
			err = stage_filename_dup(st->vol, st->t, ni, at,
						 st->fn_alloc_old,
						 st->fn_data_old,
						 st->si_flags_old,
						 fn_alloc_new, fn_data_new,
						 flags_new, st->si_old, si_new,
						 NULL);
			if (err)
				return err;
		}
		off += len;
	}
	/* Round 113 (G59): $FILE_NAME attributes in extent records. */
	return stage_filename_dup_extents(st->vol, st->t, ni,
					  st->fn_alloc_old, st->fn_data_old,
					  st->si_flags_old,
					  fn_alloc_new, fn_data_new,
					  flags_new, st->si_old, si_new);
}

/*
 * Find a $Secure index entry by key in @mrec's $INDEX_ROOT named @name:
 * the key follows the 16-byte entry header. On success fills
 * @attr_off_out (the $INDEX_ROOT's offset in the record), @entry_off_out
 * (the entry's offset from the attribute record's start — the aoff the
 * log records carry), @len_out and @entry_out (the entry itself, valid
 * while @mrec stays mapped). Returns -ENOENT when the entry is not in
 * the root (it lives in an $INDEX_ALLOCATION block, which this phase
 * cannot describe) and -EINVAL on a corrupt index. The create_index
 * pattern, with a key match instead of a file reference.
 */
static int find_secure_index_entry(const struct mft_record *mrec,
				   const __le16 *name, u8 name_len,
				   const void *key, u16 key_len,
				   u16 *attr_off_out, u16 *entry_off_out,
				   u32 *len_out,
				   const struct index_entry **entry_out)
{
	const struct attr_record *a;
	const struct index_root *ir;
	const struct index_header *ih;
	const u8 *value, *entries, *end;
	const struct index_entry *e;
	u16 attr_off = 0;

	a = find_attr(mrec, AT_INDEX_ROOT, name, name_len, &attr_off);
	if (!a || a->non_resident)
		return -ENOENT;
	value = (const u8 *)a +
		le16_to_cpu(a->data.resident.value_offset);
	ir = (const struct index_root *)value;
	ih = &ir->index;
	entries = (const u8 *)ih + le32_to_cpu(ih->entries_offset);
	end = (const u8 *)ih + le32_to_cpu(ih->index_length);
	if (entries < value ||
	    end > value + le32_to_cpu(a->data.resident.value_length))
		return -EINVAL;
	for (e = (const struct index_entry *)entries;
	     (const u8 *)e + 16 <= end;) {
		u16 elen = le16_to_cpu(e->length);

		if (elen < 16 || (const u8 *)e + elen > end)
			return -EINVAL;
		if (e->flags & INDEX_ENTRY_END)
			break;
		if (le16_to_cpu(e->key_length) == key_len &&
		    elen >= 16 + key_len &&
		    !memcmp((const u8 *)e + 16, key, key_len)) {
			*attr_off_out = attr_off;
			*entry_off_out = (u16)((const u8 *)e - (const u8 *)a);
			*len_out = elen;
			*entry_out = e;
			return 0;
		}
		e = (const struct index_entry *)((const u8 *)e + elen);
	}
	/* Not in the root: the entry went to an $INDEX_ALLOCATION block,
	 * which this phase cannot describe. */
	return -ENOENT;
}

/*
 * Stage one $Secure index entry's AddIndexEntryRoot record: find the
 * entry by key in $Secure's $INDEX_ROOT (it was just inserted by the
 * allocation's live writes) and log it. The entry bytes are copied
 * out of the mapped record; the log carries them as the redo payload
 * (the undo is a DeleteIndexEntryRoot of the same entry).
 */
static int stage_secure_index(struct ntfs_journal_setattr *st,
			      const struct mft_record *sec_mrec,
			      const __le16 *name,
			      const void *key, u16 key_len,
			      u64 vcn, u16 cluster_off, u64 page_lcn)
{
	u16 attr_off = 0, entry_off = 0;
	u32 len = 0;
	const struct index_entry *e = NULL;
	u8 *copy;
	int err;

	err = find_secure_index_entry(sec_mrec, name, 4, key, key_len,
				      &attr_off, &entry_off, &len, &e);
	if (err)
		return err;
	copy = kmalloc(len, GFP_NOFS);
	if (!copy)
		return -ENOMEM;
	memcpy(copy, e, len);
	err = ntfs_log_txn_add_index_root(st->t,
					  st->vol->log_mft_data_attr,
					  vcn, cluster_off, page_lcn,
					  attr_off, entry_off,
					  copy, len);
	kfree(copy);
	return err;
}

/*
 * Stage the $SDS net effect: the mapping pairs, the sizes and the
 * $Bitmap delta between the snapshot (taken before the allocation's
 * live writes) and the live $Secure record now. The xattr ADS
 * pattern for a named non-resident $DATA, without its $FILE_NAME
 * part ($Secure's dup sizes do not change — $SDS is not $Secure's
 * unnamed $DATA). In the common case the append fits inside the
 * existing data_size and nothing stages.
 */
static int stage_secure_sds(struct ntfs_journal_setattr *st,
			    const struct mft_record *sec_mrec,
			    u64 vcn, u16 cluster_off, u64 page_lcn,
			    bool *staged_out)
{
	struct ntfs_volume *vol = st->vol;
	struct mft_attr_snapshot new_snap;
	const struct attr_record *a;
	u16 off = 0;
	int err = 0;

	*staged_out = false;
	a = find_attr(sec_mrec, AT_DATA, sds_name, 4, &off);
	if (!a || !a->non_resident)
		return -ENOENT;
	if (off != st->sd_sds_snap.attr_off)
		return -ENOENT;
	err = snapshot_mft_attr(sec_mrec, AT_DATA, sds_name, 4, (u64)-1, &new_snap);
	if (err)
		return err;
	/* A header change (flags, name or pairs offset moved) is not
	 * describable here; abort to unjournaled rather than log a
	 * half-described attribute — the xattr rule. */
	if (new_snap.flags != st->sd_sds_snap.flags ||
	    new_snap.name_off != st->sd_sds_snap.name_off ||
	    new_snap.pairs_off != st->sd_sds_snap.pairs_off) {
		err = -ENOENT;
		goto out_free;
	}
	/* The mapping pairs first (redo order is extend the runs, then
	 * the sizes that name them), then the sizes — the xattr order,
	 * through the dedicated mapping-pairs op, not a raw
	 * UpdateResidentValue on the pairs bytes. */
	if (new_snap.pairs_len != st->sd_sds_snap.pairs_len ||
	    memcmp(new_snap.pairs, st->sd_sds_snap.pairs,
		   new_snap.pairs_len)) {
		err = ntfs_log_txn_update_mapping_pairs(
			st->t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			off, new_snap.pairs_off,
			new_snap.flags, new_snap.name_off,
			new_snap.pairs, new_snap.pairs_len,
			st->sd_sds_snap.flags,
			st->sd_sds_snap.name_off,
			st->sd_sds_snap.pairs_off,
			st->sd_sds_snap.pairs,
			st->sd_sds_snap.pairs_len);
		if (err)
			goto out_free;
		*staged_out = true;
	}
	if (new_snap.alloc != st->sd_sds_snap.alloc ||
	    new_snap.valid != st->sd_sds_snap.valid ||
	    new_snap.data != st->sd_sds_snap.data ||
	    new_snap.total != st->sd_sds_snap.total) {
		err = ntfs_log_txn_set_attr_sizes(
			st->t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			off, new_snap.alloc, new_snap.valid,
			new_snap.data, new_snap.total,
			st->sd_sds_snap.alloc, st->sd_sds_snap.valid,
			st->sd_sds_snap.data, st->sd_sds_snap.total);
		if (err)
			goto out_free;
		*staged_out = true;
	}
	/* The $Bitmap delta last: the clusters the $SDS growth
	 * allocated or freed, from the set difference of the run
	 * lists (the truncate/xattr rule: lcn_ranges_sub returns
	 * the range COUNT, never an error for a positive count). */
	{
		struct runlist_element *new_rl = NULL;
		size_t new_count = 0, i;
		struct lcn_range *freed = NULL, *allocd = NULL;

		new_rl = ntfs_mapping_pairs_decompress(vol, a, NULL,
						       &new_count);
		if (IS_ERR(new_rl)) {
			err = PTR_ERR(new_rl);
			new_rl = NULL;
			goto out_free;
		}
		freed = kmalloc_array(st->sd_sds_old_count + new_count,
				      sizeof(*freed), GFP_NOFS);
		allocd = kmalloc_array(st->sd_sds_old_count + new_count,
				       sizeof(*allocd), GFP_NOFS);
		if (!freed || !allocd) {
			err = -ENOMEM;
			goto out_rl;
		}
		{
			int n_freed, n_allocd;

			n_freed = lcn_ranges_sub(st->sd_sds_old_rl, new_rl,
						 freed,
						 st->sd_sds_old_count +
							new_count);
			n_allocd = lcn_ranges_sub(new_rl, st->sd_sds_old_rl,
						  allocd,
						  st->sd_sds_old_count +
							new_count);
			if (n_freed < 0 || n_allocd < 0) {
				err = -ENOSPC;
				goto out_rl;
			}
			for (i = 0; i < (size_t)n_freed && !err; i++)
				err = stage_bitmap_range_txn(
					vol, st->t, freed[i].lcn,
					freed[i].len, false);
			for (i = 0; i < (size_t)n_allocd && !err; i++)
				err = stage_bitmap_range_txn(
					vol, st->t, allocd[i].lcn,
					allocd[i].len, true);
			if (!err && (n_freed > 0 || n_allocd > 0))
				*staged_out = true;
		}
out_rl:
		kfree(freed);
		kfree(allocd);
		kvfree(new_rl);
		if (err)
			goto out_free;
	}
out_free:
	free_snapshot(&new_snap);
	return err;
}

/*
 * Stage the $Secure half of a journaled chmod: the file's $SI
 * security_id (a 4-byte UpdateResidentValue at value offset + 52,
 * the create_si_flags pattern), the $SDS net effect, and one
 * AddIndexEntryRoot per index entry the allocation actually
 * inserted. Sets st->secure_mft_no when anything $Secure-side
 * staged, so the commit stamps $Secure's record too. Returns
 * -ENOENT when the $Secure half cannot be described (the $SI moved,
 * the $SDS header moved, an entry went to an $INDEX_ALLOCATION
 * block) — the caller then aborts the whole transaction and the
 * chmod proceeds unjournaled, its live writes standing.
 */
static int stage_setattr_secure(struct ntfs_journal_setattr *st,
				struct ntfs_inode *ni,
				const struct mft_record *mrec,
				u64 vcn, u16 cluster_off, u64 page_lcn)
{
	struct ntfs_volume *vol = st->vol;
	struct ntfs_inode *sec_ni;
	struct mft_record *sec_mrec;
	const struct attr_record *si;
	__le32 old_id, new_id;
	u16 si_off = 0;
	u64 sec_vcn, sec_page_lcn;
	u16 sec_cluster_off;
	bool staged_secure = false;
	int err;

	if (!st->sd_alloc_done)
		return 0;
	/* (1) The $SI security_id. The $SI must still sit where begin
	 * found it and still be v3; anything else aborts. Stage only
	 * on change — the caller only records a completed allocation,
	 * and new != old there by construction, but check anyway. */
	si = find_attr(mrec, AT_STANDARD_INFORMATION, NULL, 0, &si_off);
	if (!si || si->non_resident || si_off != st->si_attr_off ||
	    le16_to_cpu(si->data.resident.value_offset) !=
		    st->si_value_off ||
	    le32_to_cpu(si->data.resident.value_length) <
		    offsetof(struct standard_information,
			     ver.v3.security_id) + sizeof(__le32))
		return -ENOENT;
	if (st->sd_new_id == st->sd_old_id)
		return 0;
	old_id = cpu_to_le32(st->sd_old_id);
	new_id = cpu_to_le32(st->sd_new_id);
	err = ntfs_log_txn_update_resident(
		st->t, vol->log_mft_data_attr,
		vcn, cluster_off, page_lcn,
		si_off,
		le16_to_cpu(si->data.resident.value_offset) +
			offsetof(struct standard_information,
				 ver.v3.security_id),
		&new_id, sizeof(new_id),
		&old_id, sizeof(old_id));
	if (err)
		return err;
	/* (2) + (3) live in $Secure's record: map it under its
	 * mrec_lock, the create_reparse pattern (nested: the finish
	 * holds the file's mrec_lock while this takes $Secure's). */
	if (!vol->secure_ino)
		return -ENOENT;
	sec_ni = NTFS_I(vol->secure_ino);
	mutex_lock_nested(&sec_ni->mrec_lock, NTFS_EXTEND_MUTEX_PARENT);
	sec_mrec = map_mft_record(sec_ni);
	if (IS_ERR(sec_mrec)) {
		err = PTR_ERR(sec_mrec);
		goto out_unlock;
	}
	err = mft_coords(vol, FILE_Secure, &sec_vcn, &sec_cluster_off,
			 &sec_page_lcn);
	if (err)
		goto out_unmap;
	err = stage_secure_sds(st, sec_mrec, sec_vcn, sec_cluster_off,
			       sec_page_lcn, &staged_secure);
	if (err)
		goto out_unmap;
	/* The two index inserts, $SDH FIRST: inserting into $SDH grows
	 * its $INDEX_ROOT, which shifts the $SII attribute later in
	 * $Secure's record ($SII moves 512 -> 560 on a fresh image).
	 * The staged offsets are computed on the live record (after
	 * both inserts), and the replay applies the records in log
	 * order to the disk record — so the $SDH record must be applied
	 * first, bringing the layout to the live state, before the
	 * $SII record (whose record_off is the shifted 560) is
	 * applied. Staged the other way round, the $SII record's
	 * check_if_index_root reads entry bytes as an attribute header
	 * and the analysis refuses the volume (-EINVAL, "AddIndexEntryRoot:
	 * inconsistent") — found by the crash sweep, cuts 9-16. The
	 * entry offsets WITHIN each attribute need no such care: an
	 * insertion point is always an entry boundary in the disk
	 * root, so check_if_root_index lands on it either way. */
	if (st->sd_sdh_inserted) {
		__le32 key[2];

		key[0] = cpu_to_le32(st->sd_hash);
		key[1] = cpu_to_le32(st->sd_new_id);
		err = stage_secure_index(st, sec_mrec, sdh_name,
					 key, sizeof(key),
					 sec_vcn, sec_cluster_off,
					 sec_page_lcn);
		if (err)
			goto out_unmap;
		staged_secure = true;
	}
	if (st->sd_sii_inserted) {
		__le32 key = cpu_to_le32(st->sd_new_id);

		err = stage_secure_index(st, sec_mrec, sii_name,
					 &key, sizeof(key),
					 sec_vcn, sec_cluster_off,
					 sec_page_lcn);
		if (err)
			goto out_unmap;
		staged_secure = true;
	}
	if (staged_secure)
		st->secure_mft_no = FILE_Secure;
out_unmap:
	unmap_mft_record(sec_ni);
out_unlock:
	mutex_unlock(&sec_ni->mrec_lock);
	return err;
}

/*
 * Stage the $DATA attribute's header change, if the begin-time
 * snapshot exists (the EA handler's flags path, round 60, sweep
 * B6) and the attribute changed: DeleteAttribute of the begin-time
 * bytes at the begin-time offset, then CreateAttribute of the new
 * bytes at their current offset — the xattr class's resident-flip
 * pattern. The sparse/compressed conversion rewrites the header
 * (flags bits, compressed_size field, record layout) on an empty
 * file, so the attribute's length can change by 8 bytes and the
 * attributes after it shift; Delete+Create is the only record pair
 * that describes a layout change. No $Bitmap delta: the file is
 * empty, the conversion allocates nothing. An attribute that moved
 * for another reason aborts — the stage refuses to guess.
 */
static int stage_setattr_data(struct ntfs_journal_setattr *st,
			      struct ntfs_inode *ni,
			      const struct mft_record *mrec,
			      u64 vcn, u16 cluster_off, u64 page_lcn)
{
	const struct attr_record *a;
	u16 off = 0;
	int err;

	if (!st->data_present)
		return 0;
	a = find_attr(mrec, AT_DATA, NULL, 0, &off);
	if (!a)
		return -ENOENT;
	if (off != st->data_attr_off)
		return -ENOENT;
	if (le32_to_cpu(a->length) == st->data_old_len &&
	    !memcmp(a, st->data_old, st->data_old_len))
		return 0;
	err = ntfs_log_txn_delete_attr(st->t, st->vol->log_mft_data_attr,
				       vcn, cluster_off, page_lcn,
				       st->data_attr_off,
				       st->data_old, st->data_old_len);
	if (err)
		return err;
	return stage_create_attr(st->t, st->vol, ni, mrec,
				 AT_DATA, NULL, 0, false);
}

static int ntfs_journal_setattr_stage(struct ntfs_journal_setattr *st,
				      struct ntfs_inode *ni,
				      const struct mft_record *mrec)
{
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	err = mft_coords(st->vol, ni->mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (err)
		return err;
	/* The $Secure half first (the $SI security_id, the $SDS net
	 * effect, the $SDH/$SII index entries), then $SI (times +
	 * flags), then the $DATA header when snapshotted, then the
	 * $EA pair, then the parent's $FILE_NAME — the $Secure
	 * records are independent of the file's own records
	 * (different byte ranges, different MFT records), so their
	 * order against them does not matter; first keeps the log
	 * in the order the live writes happened. */
	err = stage_setattr_secure(st, ni, mrec, vcn, cluster_off,
				   page_lcn);
	if (err)
		return err;
	/* $SI first (times + flags), then the $DATA header, then
	 * the $EA pair, then the parent's $FILE_NAME — the order
	 * the driver makes the sub-mutations in (the EA and
	 * $FILE_NAME bytes land in the mapped record during
	 * ntfs_vfs_setattr; the $SI bytes are built from in-memory
	 * state, which is final by now). The $DATA step sits
	 * between $SI and $EA for the offset argument in
	 * docs/B6-EA-FLAGS-DESIGN.md §3.2: $SI is before $DATA, so
	 * its begin offsets stay valid, and $EA is staged from
	 * post-conversion offsets, valid once the record is in its
	 * new layout. */
	err = stage_setattr_si(st, ni, mrec, vcn, cluster_off, page_lcn);
	if (err)
		return err;
	err = stage_setattr_data(st, ni, mrec, vcn, cluster_off, page_lcn);
	if (err)
		return err;
	err = stage_setattr_ea(st, ni, mrec, vcn, cluster_off, page_lcn);
	if (err)
		return err;
	return stage_setattr_filename(st, ni, mrec);
}

static int ntfs_journal_setattr_commit(struct ntfs_journal_setattr *st,
				       struct ntfs_inode *ni)
{
	uint64_t last_lsn = 0;
	struct mft_record *m;
	int err;

	if (!st)
		return -EINVAL;
	err = ntfs_log_txn_commit(st->t, NULL, &last_lsn);
	if (!err) {
		/* Stamp MR_LSN into the file's record before the
		 * metadata flush, as in the other commits. The
		 * parent is not stamped — the $FILE_NAME redo is
		 * idempotent, as in truncate. The finish never
		 * commits an empty transaction, so last_lsn is a
		 * real LSN here, never 0. */
		m = map_mft_record(ni);
		if (IS_ERR(m))
			err = PTR_ERR(m);
		else {
			m->lsn = cpu_to_le64(last_lsn);
			mark_mft_record_dirty(ni);
			unmap_mft_record(ni);
		}
		/* Round 114, G60: stamp the extent records too — a
		 * joined truncate's spill stages an Initialize into a
		 * new extent record, which must not be re-applied by a
		 * second replay. No-op when there is no list. */
		if (!err)
			stamp_mr_lsn_extents(ni, last_lsn);
		/* The $Secure half staged records into $Secure's
		 * record: stamp it too, or a post-commit flush +
		 * crash would replay the AddIndexEntryRoot records
		 * onto a record that already has them (they are not
		 * idempotent) and duplicate the $SDH/$SII entries.
		 * The $SDS pairs/sizes are absolute values and would
		 * re-apply harmlessly, but the stamp covers them all.
		 * A stamp failure marks the volume, as the file's
		 * stamp failure does: the log is committed, but the
		 * replay must not re-apply. */
		if (!err && st->secure_mft_no) {
			struct ntfs_inode *sec_ni =
				NTFS_I(st->vol->secure_ino);

			m = map_mft_record(sec_ni);
			if (IS_ERR(m))
				err = PTR_ERR(m);
			else {
				m->lsn = cpu_to_le64(last_lsn);
				mark_mft_record_dirty(sec_ni);
				unmap_mft_record(sec_ni);
			}
		}
	}
	/* Round 199: snapshot the ledger to the test hook and clear it. */
	ntfs_alloc_ledger_end(st->vol);
	atomic_dec(&st->vol->log_txn_open);
	mutex_unlock(&st->vol->log_txn_lock);
	free_setattr_snapshot(st);
	kfree(st);
	return err;
}

int ntfs_journal_setattr_finish(struct ntfs_journal_setattr *st,
				struct ntfs_inode *ni,
				const struct mft_record *mrec,
				bool *aborted_out)
{
	int err;

	if (aborted_out)
		*aborted_out = false;
	if (!st)
		return -EINVAL;
	/* The resize is unjournaled: the $DATA part cannot be
	 * described, so the $SI/$EA/$FILE_NAME records must not
	 * commit either — the $FILE_NAME new dup would carry the
	 * new sizes against an old $DATA, the exact mismatch the
	 * truncate class's $FILE_NAME fix closed. */
	if (st->truncate_failed)
		goto out_abort;
	if (ntfs_test_fail_setattr_stage)
		err = -EIO;
	else
		err = ntfs_journal_setattr_stage(st, ni, mrec);
	if (err)
		goto out_abort;
	/* Nothing staged — a no-op setattr, or a resize that moved
	 * nothing and no mode/times change: abort, no log churn.
	 * (Committing an empty transaction writes nothing, but it
	 * would return last_lsn 0, and stamping that would clear
	 * the record's MR_LSN.) */
	if (ntfs_log_txn_is_empty(st->t))
		goto out_abort;
	return ntfs_journal_setattr_commit(st, ni);

out_abort:
	if (aborted_out)
		*aborted_out = true;
	ntfs_journal_setattr_abort(st);
	return 0;
}

/* Snapshot $SDS as it stands before the allocation's live writes:
 * the $SDS attribute (sizes + pairs) from $Secure's mapped record,
 * and the $SDS runlist from its attribute inode (the truncate
 * snapshot's pattern — the runlist copy is what the $Bitmap delta
 * at stage is computed against). The caller holds
 * vol->secure_alloc_lock, so no other allocator can move $SDS under
 * the snapshot. On failure the carrier holds nothing (the snapshot
 * is freed) and the caller fails open. */
static int sd_snapshot(struct ntfs_volume *vol,
		       struct ntfs_journal_setattr *st)
{
	struct ntfs_inode *sec_ni;
	struct mft_record *m;
	struct inode *avi;
	int err;

	if (!vol->secure_ino)
		return -ENODEV;
	sec_ni = NTFS_I(vol->secure_ino);
	m = map_mft_record(sec_ni);
	if (IS_ERR(m))
		return PTR_ERR(m);
	err = snapshot_mft_attr(m, AT_DATA, sds_name, 4, (u64)-1, &st->sd_sds_snap);
	unmap_mft_record(sec_ni);
	if (err)
		return err;
	avi = ntfs_attr_iget(vol->secure_ino, AT_DATA, sds_name, 4);
	if (IS_ERR(avi)) {
		err = PTR_ERR(avi);
		goto out_free_snap;
	}
	err = ntfs_attr_map_whole_runlist(NTFS_I(avi));
	if (err)
		goto out_iput;
	{
		struct runlist_element *rl;
		size_t n = 0;

		down_read(&NTFS_I(avi)->runlist.lock);
		rl = NTFS_I(avi)->runlist.rl;
		if (rl) {
			while (rl[n].length)
				n++;
			n++; /* the length-0 terminator */
			st->sd_sds_old_rl = kmalloc_array(n, sizeof(*rl),
							  GFP_NOFS);
			if (st->sd_sds_old_rl) {
				memcpy(st->sd_sds_old_rl, rl,
				       n * sizeof(*rl));
				st->sd_sds_old_count = n;
			}
		}
		up_read(&NTFS_I(avi)->runlist.lock);
		if (!st->sd_sds_old_rl)
			err = -ENOMEM;
	}
out_iput:
	iput(avi);
out_free_snap:
	if (err)
		free_snapshot(&st->sd_sds_snap);
	return err;
}

/*
 * ntfs_journal_setattr_sd_alloc - the $Secure half of a journaled
 * chmod (docs/ACL-DESIGN.md §3.3): allocate the rewritten SD in
 * $Secure and point the file's $SI at it, recording everything the
 * finish needs to stage into the setattr transaction.
 *
 * Called from ntfs_setattr after ntfs_vfs_setattr returns and before
 * the finish block takes the file's mrec_lock. The live writes are
 * the same as the unjournaled ntfs_sd_chmod_alloc, plus the $SDS
 * snapshot (before them) and the $SDS data flush (inside the
 * allocation, before the index inserts): the entry bytes must be
 * durable before the transaction commits, because no log record
 * carries non-resident data.
 *
 * Every failure fails open and returns 0 with nothing recorded, so
 * the finish stages no $Secure records and the chmod's SD is left
 * stale — commit C's outcome. (A staging failure inside the finish
 * aborts the whole transaction instead; this function never fails
 * the setattr.) The live writes of a half-finished allocation stand
 * (an orphaned $SDS entry, deduped on retry), never a half-staged
 * transaction.
 */
int ntfs_journal_setattr_sd_alloc(struct ntfs_journal_setattr *st,
				  struct ntfs_inode *ni,
				  unsigned int mode, bool is_dir)
{
	struct ntfs_volume *vol = st->vol;
	u32 old_id, new_id, hash;
	bool sii_ins, sdh_ins;
	u8 *new_sd = NULL;
	size_t new_len = 0;
	int err;

	if (!st || !ni)
		return -EINVAL;
	err = ntfs_sd_chmod_prepare(vol, ni, mode, is_dir, &old_id,
				    &new_sd, &new_len);
	if (err)
		return 0;
	/* Serialize the whole snapshot-alloc-write sequence: two
	 * concurrent chmods must not scan the same max id, and the
	 * $SDS snapshot must not move between the snapshot and the
	 * stage (the stage runs later, in the finish, but the live
	 * writes are all inside this lock, so the snapshot still
	 * describes them). The $SI update is per-file (the chmod path
	 * already holds the file's inode_lock) and runs inside this
	 * lock here — unlike commit C, where it ran after. Lock order:
	 * secure_alloc_lock -> mrec_lock; nothing takes them in the
	 * reverse order (the unjournaled path takes them
	 * sequentially, never nested). */
	mutex_lock(&vol->secure_alloc_lock);
	err = sd_snapshot(vol, st);
	if (err)
		goto out_unlock;
	err = ntfs_sd_alloc_new(vol, new_sd, new_len, true, &new_id,
				&sii_ins, &sdh_ins, &hash);
	if (err)
		goto out_free_snap;
	kvfree(new_sd);
	new_sd = NULL;
	if (new_id == old_id)
		goto out_free_snap;
	err = ntfs_si_set_security_id(ni, new_id);
	if (err)
		goto out_free_snap;
	mark_inode_dirty(VFS_I(ni));
	st->sd_old_id = old_id;
	st->sd_new_id = new_id;
	st->sd_hash = hash;
	st->sd_sii_inserted = sii_ins;
	st->sd_sdh_inserted = sdh_ins;
	st->sd_alloc_done = true;
	mutex_unlock(&vol->secure_alloc_lock);
	return 0;

out_free_snap:
	free_snapshot(&st->sd_sds_snap);
	kfree(st->sd_sds_old_rl);
	st->sd_sds_old_rl = NULL;
	st->sd_sds_old_count = 0;
out_unlock:
	mutex_unlock(&vol->secure_alloc_lock);
	kvfree(new_sd);
	return 0;
}

/* ---- $ATTRIBUTE_LIST collapse (round 245, split-pair removal
 * phase 2; design docs/R240-SPLIT-PAIR-REMOVAL-DESIGN.md §4.2) ----
 *
 * When a removal leaves every remaining attribute in the base
 * record, the live path deletes the $ATTRIBUTE_LIST attribute
 * itself (ntfs_attr_record_rm: !ntfs_attrlist_need -> recursive
 * remove, attr_list = NULL; attr_list_size keeps the stale shrunk
 * value, so collapse is detected as had_list && !ni->attr_list,
 * never from sizes). Before this round the finishes routed that
 * shape into stage_xattr_list_update, which aborts on the NULL
 * list: the whole transaction aborted and durability rested on
 * the op-end force-write, so a crash in the pre-force-write
 * window tore (round-243 fixture A: hook copy redone 0, ntfsck
 * exit 4, ea_get -5, the freed extent's $MFT:$BITMAP bit leaked).
 * The collapse staging below is shared by the EA and xattr
 * carriers: the same abort hit single-record EA and ADS removals
 * on foreign volumes that present the shape, even though phase 0
 * could not position those fixtures locally.
 *
 * Begin side: snapshot the list attribute's header bytes and
 * offset in the base record, plus its decompressed runlist when
 * non-resident. A snapshot failure (list header not in the base
 * record, allocation failure, undecodable pairs) leaves the
 * snapshot absent rather than failing the begin: only a collapse
 * needs it, and stage_list_collapse then aborts exactly as
 * before — every other op on the file keeps journaling.
 *
 * Stage side, after the pair/ADS Deletes and any extent
 * Deallocates (design §10 Q3, pinned): DeleteAttribute for the
 * list at its begin offset — type 0x20 precedes the pair/ADS
 * types (0xd0/0xe0/0x80), so the earlier Deletes do not shift it,
 * and the $FILE_NAME stage after it reads live (post-collapse)
 * offsets. A resident list needs nothing more: its value rides
 * the Delete's undo payload. A non-resident list also stages the
 * volume-$Bitmap ClearBits over the begin runlist (the live path
 * freed those clusters) and an old->old UpdateNonresidentValue
 * over the list value clusters, so an undo after the clusters
 * were reused restores the list bytes instead of resurrecting a
 * header over foreign data. Undo composes in reverse: value
 * bytes, SetBits, CreateAttribute(list), then the Deallocate
 * undos and pair/ADS Creates — the final layout is the begin
 * layout. No force-write gate is retired (design §6) and
 * abort-undo is unchanged: staged Deletes discard on abort and
 * the force-write lands the removal. */

struct ntfs_journal_list_snap {
	u8 *attr;		/* kmalloc'd copy of the list attribute */
	u32 attr_len;
	u16 attr_off;		/* its offset in the base record */
	struct runlist_element *rl;	/* non-resident only */
	size_t rl_count;
};

static void free_list_snap(struct ntfs_journal_list_snap *snap)
{
	kfree(snap->attr);
	snap->attr = NULL;
	snap->attr_len = 0;
	snap->attr_off = 0;
	kvfree(snap->rl);
	snap->rl = NULL;
	snap->rl_count = 0;
}

/*
 * Snapshot the $ATTRIBUTE_LIST attribute from the mapped base
 * record @mrec at begin. Best-effort by design (see the section
 * comment): any failure leaves @snap absent (attr NULL) and the
 * collapse staging aborts if the op collapses the list.
 */
static void snapshot_list_attr(struct ntfs_volume *vol,
			       const struct mft_record *mrec,
			       struct ntfs_journal_list_snap *snap)
{
	const struct attr_record *la;
	u16 la_off = 0;
	u32 alen;

	memset(snap, 0, sizeof(*snap));
	la = find_attr(mrec, AT_ATTRIBUTE_LIST, NULL, 0, &la_off);
	if (!la)
		return;
	alen = le32_to_cpu(la->length);
	if (alen < sizeof(*la) ||
	    (u32)la_off + alen > le32_to_cpu(mrec->bytes_in_use))
		return;
	snap->attr = kmemdup(la, alen, GFP_KERNEL);
	if (!snap->attr)
		return;
	snap->attr_len = alen;
	snap->attr_off = la_off;
	if (la->non_resident) {
		snap->rl = ntfs_mapping_pairs_decompress(
			vol, (const struct attr_record *)snap->attr,
			NULL, &snap->rl_count);
		if (IS_ERR(snap->rl)) {
			snap->rl = NULL;
			free_list_snap(snap);
		}
	}
}

/*
 * Stage a list collapse: DeleteAttribute($ATTRIBUTE_LIST) from
 * the begin snapshot, plus (non-resident list) the volume-$Bitmap
 * ClearBits over the begin runlist and the old->old value update.
 * @old_list/@old_len are the carrier's begin list bytes; the
 * snapshot header must agree with them (resident value bytes /
 * non-resident data_size), else the snapshot is stale or the
 * header moved and the shape is undescribable — abort before
 * staging anything. Returns 0 or -errno (abort).
 */
static int stage_list_collapse(struct ntfs_volume *vol,
			       ntfs_log_txn_t *t,
			       struct ntfs_inode *ni,
			       const struct mft_record *mrec,
			       u64 vcn, u16 cluster_off, u64 page_lcn,
			       const struct ntfs_journal_list_snap *snap,
			       const u8 *old_list, u32 old_len)
{
	const struct attr_record *la;
	int err;

	if (!snap->attr || !old_list || old_len > 0xffff)
		return -ENOENT;
	la = (const struct attr_record *)snap->attr;
	if (!la->non_resident) {
		u16 voff = le16_to_cpu(la->data.resident.value_offset);

		if (le32_to_cpu(la->data.resident.value_length) !=
		    old_len ||
		    (u32)voff + old_len > snap->attr_len ||
		    memcmp(snap->attr + voff, old_list, old_len))
			return -ENOENT;
		return ntfs_log_txn_delete_attr(
			t, vol->log_mft_data_attr, vcn, cluster_off,
			page_lcn, snap->attr_off, snap->attr,
			snap->attr_len);
	}
	{
		u32 cs = vol->cluster_size;
		u64 alloc = le64_to_cpu(
			la->data.non_resident.allocated_size);
		u32 alloc_ncl = (u32)((alloc + cs - 1) / cs);
		u32 ncl = (old_len + cs - 1) / cs;
		u32 attr_id = 0;
		u64 *page_lcns;
		size_t i;
		u32 n;

		if (!snap->rl ||
		    le64_to_cpu(la->data.non_resident.data_size) !=
		    old_len ||
		    !ncl || ncl > 64 || ncl > alloc_ncl)
			return -ENOENT;
		page_lcns = kmalloc_array(ncl, sizeof(u64),
					  GFP_KERNEL);
		if (!page_lcns)
			return -ENOMEM;
		n = 0;
		for (i = 0; snap->rl[i].length && n < ncl; i++) {
			u32 j;

			if (snap->rl[i].lcn < 0)
				continue;
			for (j = 0; j < snap->rl[i].length && n < ncl;
			     j++)
				page_lcns[n++] =
					(u64)snap->rl[i].lcn + j;
		}
		if (n < ncl) {
			kfree(page_lcns);
			return -ENOENT;
		}
		err = ntfs_log_writer_open_attr(
			vol->log_writer, AT_ATTRIBUTE_LIST, ni->mft_no,
			le16_to_cpu(mrec->sequence_number), NULL, 0,
			&attr_id);
		if (err) {
			kfree(page_lcns);
			return -ENOENT;
		}
		err = ntfs_log_txn_delete_attr(
			t, vol->log_mft_data_attr, vcn, cluster_off,
			page_lcn, snap->attr_off, snap->attr,
			snap->attr_len);
		if (!err) {
			for (i = 0; snap->rl[i].length; i++) {
				if (snap->rl[i].lcn < 0)
					continue;
				err = stage_bitmap_range_txn(
					vol, t, (u64)snap->rl[i].lcn,
					snap->rl[i].length, false);
				if (err)
					break;
			}
		}
		if (!err)
			err = ntfs_log_txn_update_nonresident_undo(
				t, attr_id, 0, 0, page_lcns, (u16)ncl,
				0, 0, old_list, (u16)old_len,
				old_list, (u16)old_len);
		kfree(page_lcns);
		return err;
	}
}

/* ---- Xattr (Phase 3, sixth class) --------------------------------------
 *
 * One transaction per ntfs_setxattr / ntfs_removexattr call. The
 * carrier snapshots, at begin, the $SI 36 bytes and the ADS: a copy
 * of the whole attribute record plus its decoded runlist when
 * non-resident. At stage it compares the live record against that
 * snapshot and logs the net effect. The resident value is staged
 * whole, any length — this is the class that proves the replay's
 * UpdateResidentValue length-change path (the setattr class
 * refused length changes on $EA for exactly this reason).
 *
 * The stage runs under the file's mrec_lock (api.c holds it around
 * the finish call), so the record cannot move under it. The commit
 * stamps MR_LSN into the file's record only.
 */

/* Round 246, split-pair removal phase 3: one segment of a
 * multi-segment ADS at begin (design §4.3). The begin snapshot
 * previously described only the first segment (lowest_vcn 0):
 * a removal staged that segment's Delete and the ClearBits for
 * its clusters only, committed, and so never force-wrote — the
 * continuation segment's header, its clusters and its emptied
 * extent record leaked in both bitmaps even after iput
 * (round-243 fixture G: ntfsck exit 4 before and after iput).
 * Each segment now snapshots its header bytes, offset, record
 * and decompressed runlist; a non-base segment record also
 * snapshots its whole used bytes, the Deallocate undo when the
 * removal empties it. Cap 8 segments (design §10 Q4); beyond
 * that, or on any snapshot failure, the removal/update aborts
 * staging and the op-end force-write is the net. */
#define NTFS_JOURNAL_ADS_MAX_SEGS 8
struct ntfs_journal_ads_seg {
	u64 mref;		/* record holding the segment */
	u64 lowest_vcn;
	u16 attr_off;
	u8 *attr;		/* kmalloc'd segment header bytes */
	u32 attr_len;
	struct runlist_element *rl;
	size_t rl_count;
	u8 *rec;		/* whole record bytes, non-base only */
	u32 rec_len;
};

struct ntfs_journal_xattr {
	struct ntfs_volume *vol;
	ntfs_log_txn_t *t;
	u8 si_old[36];
	u16 si_attr_off;
	u16 si_value_off;
	__le16 *uname;		/* kmalloc'd copy of the ADS name */
	u8 ulen;
	bool ads_present;
	u16 ads_attr_off;
	u8 *ads_old;		/* kmalloc'd copy of the attribute record */
	u32 ads_old_len;
	struct mft_attr_snapshot ads_snap;
	struct runlist_element *old_rl;
	size_t old_count;
	/* $MFT begin state (round 107, G42): the $MFT $DATA/$BITMAP
	 * sizes and $MFT's $ATTRIBUTE_LIST length as they stood at
	 * begin. The finish compares them against the live values:
	 * any growth means the op extended $MFT itself, whose
	 * sizes/pairs the xattr class does not stage — the
	 * transaction aborts (D7) and the op-end force-write makes
	 * the extension durable instead. */
	s64 mft_data_alloc, mft_data_size;
	s64 mft_bmp_alloc, mft_bmp_size;
	u32 mft_list_len;
	/* The file's base record bytes as they stood at begin (a
	 * copy of the used bytes): the finish diffs them against
	 * the live $ATTRIBUTE_LIST to find the attributes the op
	 * moved to a new extent record, and stages their
	 * DeleteAttribute records with the begin-time offset and
	 * bytes. The $SI bytes in the copy lag (round 72, C11) but
	 * $SI never moves, so it is never in the moved set. */
	u8 *rec_old;
	u32 rec_old_len;
	/* Extension records staged by this transaction (round 76
	 * shape): when the finish aborts after staging any, the
	 * abort marks vol->mft_ext_unjournaled so the next
	 * journaled begin forces the $MFT layout to disk first.
	 * Zeroed by kzalloc at begin. */
	u32 mft_ext_nstaged;
	/* The extension staging ran (the file gained a list and
	 * the staging described it): the ADS stage skips an ADS
	 * that lives in an extent instead of aborting on it.
	 * False at begin (kzalloc). */
	bool ext_staged;
	/* The extent records this transaction Initialized (round
	 * 126, G67): the ADS stage skips a CreateAttribute for an
	 * ADS that lives in one of them — its bytes ride the
	 * Initialize, and a CreateAttribute would insert a
	 * duplicate (the replay applies it: the record's LSN is
	 * the Initialize's, earlier than the Create's). Set by
	 * stage_xattr_mft_extension; zeroed by kzalloc at begin. */
	u64 ext_mrefs[8];
	int ext_n;
	/* Round 133, G75: a Delete+Create pair was staged for a
	 * resident->non-resident attribute conversion in this op
	 * (stage_xattr_converted_attr_records): the ADS stage's
	 * offsets are live (post-conversion) ones — the
	 * resident->resident and non-resident->non-resident
	 * offset checks are gated on it, and the flipped
	 * replace's Delete uses the live offset. A removal
	 * aborts on it (removals never crowd the record, so a
	 * conversion in a remove op is not a live shape — fail
	 * closed). Set by stage_xattr_converted_attr_records;
	 * zeroed by kzalloc at begin. */
	bool conv_staged;
	/* Round 111, G58: the file already had a list at begin.
	 * had_list: ni->attr_list was non-NULL at begin.
	 * list_old/list_old_len: a copy of the begin-time list
	 * bytes (the second-extension detector and the list-value
	 * update's old image). ads_mft: the record holding the
	 * ADS at begin (base record or an extent, full mref), or
	 * 0 when the ADS was absent. All zeroed by kzalloc. */
	bool had_list;
	u8 *list_old;
	u32 list_old_len;
	u64 ads_mft;
	/* Round 248: whole used bytes of the extent record
	 * holding the ADS at begin (NULL when it sits in the
	 * base record) — the Deallocate undo payload when a
	 * removal empties that extent. Best-effort like the
	 * list snapshot: an absent snapshot aborts only an
	 * extent-emptying removal, every other op keeps
	 * journaling. Zeroed by kzalloc. */
	u8 *ads_rec_old;
	u32 ads_rec_old_len;
	/* Round 245, split-pair removal phase 2: the begin
	 * snapshot of the $ATTRIBUTE_LIST attribute itself
	 * (header bytes, offset, runlist when non-resident),
	 * the collapse staging's begin side. Absent (attr
	 * NULL) when the snapshot could not be taken — a
	 * collapse then aborts as before. Zeroed by kzalloc. */
	struct ntfs_journal_list_snap list_snap;
	/* Round 246, phase 3: the ADS's segments at begin.
	 * ads_seg_count: segments the begin list named (0 when
	 * absent or unlisted). ads_segs/ads_n_segs: the
	 * snapshots taken. ads_segs_failed: count over cap or a
	 * snapshot failed — a multi-segment removal/update then
	 * aborts staging (fail closed). Zeroed by kzalloc. */
	struct ntfs_journal_ads_seg *ads_segs;
	int ads_n_segs;
	int ads_seg_count;
	bool ads_segs_failed;
};

static void xattr_free_snapshot(struct ntfs_journal_xattr *xt)
{
	kfree(xt->ads_snap.pairs);
	xt->ads_snap.pairs = NULL;
	kvfree(xt->old_rl);
	xt->old_rl = NULL;
	kfree(xt->ads_old);
	xt->ads_old = NULL;
	kfree(xt->uname);
	xt->uname = NULL;
	kfree(xt->rec_old);
	xt->rec_old = NULL;
	xt->rec_old_len = 0;
	kfree(xt->list_old);
	xt->list_old = NULL;
	xt->list_old_len = 0;
	kfree(xt->ads_rec_old);
	xt->ads_rec_old = NULL;
	xt->ads_rec_old_len = 0;
	free_list_snap(&xt->list_snap);
	if (xt->ads_segs) {
		int i;

		for (i = 0; i < xt->ads_n_segs; i++) {
			kfree(xt->ads_segs[i].attr);
			kvfree(xt->ads_segs[i].rl);
			kfree(xt->ads_segs[i].rec);
		}
		kfree(xt->ads_segs);
		xt->ads_segs = NULL;
		xt->ads_n_segs = 0;
	}
}

/* find_list_mft is defined later in the file (round 107, G42);
 * the forward declaration keeps xattr_snapshot_ads compiling. */
static int find_list_mft(struct ntfs_inode *ni, __le32 type,
			 const __le16 *name, u8 name_len, u64 lowest_vcn,
			 u64 *mref_out);

/* Find one segment (type, name, lowest_vcn) in record @m. */
static const struct attr_record *
find_attr_vcn(const struct mft_record *m, __le32 type,
	      const __le16 *name, u8 name_len, u64 lowest_vcn,
	      u16 *off_out)
{
	u16 off = le16_to_cpu(m->attrs_offset);
	u32 used = le32_to_cpu(m->bytes_in_use);

	while (off + 8 <= used) {
		const struct attr_record *a =
			(const struct attr_record *)((const u8 *)m + off);
		u32 len;

		if (a->type == AT_END)
			break;
		len = le32_to_cpu(a->length);
		if (len < 8 || off + len > used)
			return NULL;
		if (a->type == type && a->name_length == name_len &&
		    a->non_resident &&
		    le64_to_cpu(a->data.non_resident.lowest_vcn) ==
			    lowest_vcn) {
			const __le16 *an =
				(const __le16 *)((const u8 *)a +
					le16_to_cpu(a->name_offset));

			if (!name_len ||
			    !memcmp(an, name,
				    name_len * sizeof(__le16))) {
				if (off_out)
					*off_out = off;
				return a;
			}
		}
		off += (u16)len;
	}
	return NULL;
}

/*
 * Round 246, phase 3: snapshot every segment of a multi-segment
 * ADS at begin, enumerated from the begin $ATTRIBUTE_LIST
 * (design §4.3). Best-effort like the list snapshot: a failure
 * (over the 8-segment cap, a segment not in its named record,
 * undecodable pairs, allocation failure) sets ads_segs_failed
 * and the finish aborts a multi-segment removal/update rather
 * than staging a partial description — the op-end force-write
 * then lands it. A single-segment ADS needs nothing here; the
 * existing snapshot describes it whole. @mrec is the mapped
 * base record.
 */
static void snapshot_ads_segments(struct ntfs_journal_xattr *xt,
				  struct ntfs_inode *ni,
				  const struct mft_record *mrec)
{
	size_t off;
	int count = 0, idx = 0;

	if (!xt->had_list || !xt->ads_present || !ni->attr_list ||
	    !((const struct attr_record *)xt->ads_old)->non_resident)
		return;
	/* Count the segments the begin list names. */
	for (off = 0; off + 26 <= ni->attr_list_size; ) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)
				(ni->attr_list + off);
		u16 elen = le16_to_cpu(e->length);

		if (elen < 26)
			break;
		if (e->type == AT_DATA &&
		    e->name_length == xt->ulen &&
		    (!xt->ulen ||
		     !memcmp(ni->attr_list + off + e->name_offset,
			     xt->uname,
			     xt->ulen * sizeof(__le16))))
			count++;
		off += elen;
	}
	xt->ads_seg_count = count;
	if (count <= 1)
		return;
	if (count > NTFS_JOURNAL_ADS_MAX_SEGS) {
		xt->ads_segs_failed = true;
		return;
	}
	xt->ads_segs = kcalloc(count, sizeof(*xt->ads_segs),
			       GFP_KERNEL);
	if (!xt->ads_segs) {
		xt->ads_segs_failed = true;
		return;
	}
	for (off = 0; off + 26 <= ni->attr_list_size; ) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)
				(ni->attr_list + off);
		u16 elen = le16_to_cpu(e->length);
		struct ntfs_journal_ads_seg *seg;
		struct ntfs_inode *ext_ni = NULL;
		const struct mft_record *rm;
		const struct attr_record *a;
		u16 aoff = 0;
		u32 alen, used;

		if (elen < 26)
			break;
		off += elen;
		if (e->type != AT_DATA ||
		    e->name_length != xt->ulen ||
		    (xt->ulen &&
		     memcmp((const u8 *)e + e->name_offset, xt->uname,
			    xt->ulen * sizeof(__le16))))
			continue;
		seg = &xt->ads_segs[idx];
		xt->ads_n_segs = idx + 1;
		seg->mref = le64_to_cpu(e->mft_reference);
		seg->lowest_vcn = le64_to_cpu(e->lowest_vcn);
		/* Segments must arrive vcn-ascending with the
		 * first at 0, or the description is not trusted. */
		if ((idx == 0 && seg->lowest_vcn != 0) ||
		    (idx > 0 && seg->lowest_vcn <=
			    xt->ads_segs[idx - 1].lowest_vcn)) {
			xt->ads_segs_failed = true;
			return;
		}
		if (MREF(seg->mref) == ni->mft_no) {
			rm = mrec;
		} else {
			struct mft_record *em;

			em = map_extent_mft_record(ni, seg->mref,
						   &ext_ni);
			if (IS_ERR(em)) {
				xt->ads_segs_failed = true;
				return;
			}
			rm = em;
		}
		a = find_attr_vcn(rm, AT_DATA, xt->uname, xt->ulen,
				  seg->lowest_vcn, &aoff);
		alen = a ? le32_to_cpu(a->length) : 0;
		used = le32_to_cpu(rm->bytes_in_use);
		if (!a || alen < sizeof(*a) ||
		    (u32)aoff + alen > used ||
		    used > xt->vol->mft_record_size) {
			if (ext_ni)
				unmap_extent_mft_record(ext_ni);
			xt->ads_segs_failed = true;
			return;
		}
		seg->attr_off = aoff;
		seg->attr = kmemdup(a, alen, GFP_KERNEL);
		if (seg->attr) {
			seg->attr_len = alen;
			seg->rl = ntfs_mapping_pairs_decompress(
				xt->vol, a, NULL, &seg->rl_count);
			if (IS_ERR(seg->rl))
				seg->rl = NULL;
		}
		if (MREF(seg->mref) != ni->mft_no)
			seg->rec = kmemdup(rm, used, GFP_KERNEL);
		if (ext_ni)
			unmap_extent_mft_record(ext_ni);
		if (!seg->attr || !seg->rl ||
		    (MREF(seg->mref) != ni->mft_no && !seg->rec)) {
			xt->ads_segs_failed = true;
			return;
		}
		seg->rec_len = seg->rec ? used : 0;
		idx++;
	}
	if (idx != count)
		xt->ads_segs_failed = true;
}

/*
 * Round 111, G58: snapshot the ADS at begin, wherever it lives.
 * Resolves the ADS through the live $ATTRIBUTE_LIST when the file
 * has one (base record or an extent mapped with
 * map_extent_mft_record), else from the base record. Fills
 * xt->ads_present / ads_attr_off / ads_old / ads_old_len /
 * ads_snap / old_rl / old_count and xt->ads_mft (the record
 * holding it, full mref, or 0 when absent). Absent is not an
 * error (a create). Returns 0 or -errno (a begin failure — the
 * op then proceeds unjournaled).
 */
static int xattr_snapshot_ads(struct ntfs_journal_xattr *xt,
			      struct ntfs_inode *ni,
			      const struct mft_record *mrec)
{
	struct ntfs_volume *vol = xt->vol;
	const struct attr_record *a;
	u16 ads_off = 0;
	u64 mref;
	int err = 0;

	if (ni->attr_list) {
		err = find_list_mft(ni, AT_DATA, xt->uname, xt->ulen,
				    0, &mref);
		if (err)
			return 0;	/* absent: a create */
		if (MREF(mref) != ni->mft_no) {
			struct ntfs_inode *ext_ni = NULL;
			struct mft_record *em;

			em = map_extent_mft_record(ni, mref, &ext_ni);
			if (IS_ERR(em))
				return PTR_ERR(em);
			a = find_attr(em, AT_DATA, xt->uname, xt->ulen,
				      &ads_off);
			if (a) {
				u32 alen = le32_to_cpu(a->length);
				u32 used = le32_to_cpu(em->bytes_in_use);

				xt->ads_present = true;
				xt->ads_attr_off = ads_off;
				xt->ads_mft = mref;
				/* Round 248: whole-record snapshot
				 * for the Deallocate undo if a
				 * removal empties this extent.
				 * Best-effort (see the field). */
				if (used <= vol->mft_record_size) {
					xt->ads_rec_old = kmemdup(em,
						used, GFP_KERNEL);
					if (xt->ads_rec_old)
						xt->ads_rec_old_len =
							used;
				}
				xt->ads_old = kmemdup(a, alen, GFP_KERNEL);
				if (!xt->ads_old) {
					unmap_extent_mft_record(ext_ni);
					return -ENOMEM;
				}
				xt->ads_old_len = alen;
				if (a->non_resident) {
					err = snapshot_mft_attr(
						em, AT_DATA, xt->uname,
						xt->ulen, (u64)-1,
						&xt->ads_snap);
					if (err) {
						unmap_extent_mft_record(
							ext_ni);
						return err;
					}
					xt->old_rl =
						ntfs_mapping_pairs_decompress(
							vol, a, NULL,
							&xt->old_count);
					if (IS_ERR(xt->old_rl)) {
						err = PTR_ERR(xt->old_rl);
						xt->old_rl = NULL;
						unmap_extent_mft_record(
							ext_ni);
						return err;
					}
				}
			}
			unmap_extent_mft_record(ext_ni);
			return 0;
		}
	}
	a = find_attr(mrec, AT_DATA, xt->uname, xt->ulen, &ads_off);
	if (!a)
		return 0;	/* absent: a create */
	{
		u32 alen = le32_to_cpu(a->length);

		xt->ads_present = true;
		xt->ads_attr_off = ads_off;
		xt->ads_mft = (u64)ni->mft_no;
		xt->ads_old = kmemdup(a, alen, GFP_KERNEL);
		if (!xt->ads_old)
			return -ENOMEM;
		xt->ads_old_len = alen;
		if (a->non_resident) {
			err = snapshot_mft_attr(mrec, AT_DATA, xt->uname,
						xt->ulen, (u64)-1,
						&xt->ads_snap);
			if (err)
				return err;
			xt->old_rl = ntfs_mapping_pairs_decompress(
				vol, a, NULL, &xt->old_count);
			if (IS_ERR(xt->old_rl)) {
				err = PTR_ERR(xt->old_rl);
				xt->old_rl = NULL;
				return err;
			}
		}
	}
	return 0;
}

int ntfs_journal_xattr_begin(struct ntfs_volume *vol,
			     struct ntfs_inode *ni,
			     const __le16 *uname, u8 ulen,
			     struct ntfs_journal_xattr **out)
{
	struct ntfs_journal_xattr *xt;
	const struct mft_record *m;
	const struct attr_record *si, *a;
	u16 si_off = 0, ads_off = 0;
	int err;

	*out = NULL;
	if (!vol->log_writer || !(S_ISREG(VFS_I(ni)->i_mode) ||
				  S_ISDIR(VFS_I(ni)->i_mode)))
		return 0;
	/* Round 111, G58: a list no longer begins NULL. The ADS
	 * may live in an extent, not in the base record — the
	 * snapshot helper resolves it through the list, and the
	 * finish stages against whichever record holds it. Only a
	 * second extension in the op aborts (see
	 * stage_xattr_mft_extension). */
	xt = kzalloc(sizeof(*xt), GFP_KERNEL);
	if (!xt)
		return -ENOMEM;
	xt->vol = vol;
	xt->ulen = ulen;
	xt->uname = kmemdup(uname, sizeof(__le16) * ulen, GFP_KERNEL);
	if (!xt->uname) {
		err = -ENOMEM;
		goto out_free;
	}
	if (ni->attr_list) {
		xt->had_list = true;
		xt->list_old = kmemdup(ni->attr_list,
				       ni->attr_list_size, GFP_KERNEL);
		if (!xt->list_old) {
			err = -ENOMEM;
			goto out_free;
		}
		xt->list_old_len = ni->attr_list_size;
	}
	/* The $SI snapshot is in-memory state, the setattr form:
	 * the mapped record's $SI bytes lag behind the log — the
	 * handler's flags path updates ni->flags but never the
	 * record bytes, and ctime bumps live in the inode until
	 * writeback — so a mapped snapshot's undo would restore
	 * the pre-previous state when two xattr transactions run
	 * without a sync between them (round 72, sweep C11).
	 * Only the $SI offsets and the ADS come from the mapped
	 * record: the ADS bytes live in the record, so they are
	 * current there. Snapshot before raising the WAL gate —
	 * the setattr class's order. */
	si_build(VFS_I(ni), ni, xt->si_old);
	m = map_mft_record(ni);
	if (IS_ERR(m)) {
		err = PTR_ERR(m);
		goto out_free;
	}
	si = find_attr(m, AT_STANDARD_INFORMATION, NULL, 0, &si_off);
	if (!si || si->non_resident ||
	    le16_to_cpu(si->data.resident.value_offset) + 36 >
		    le32_to_cpu(si->length)) {
		err = -ENOENT;
		goto out_unmap;
	}
	xt->si_attr_off = si_off;
	xt->si_value_off =
		le16_to_cpu(si->data.resident.value_offset);
	/* Round 111, G58: snapshot the ADS wherever it lives
	 * (base record or an extent, resolved through the list).
	 * Absent is a create, not an error. */
	err = xattr_snapshot_ads(xt, ni, m);
	if (err)
		goto out_unmap;
	/* Round 246, phase 3: snapshot every segment of a
	 * multi-segment ADS while the base record is mapped.
	 * Best-effort: a failure aborts only a multi-segment
	 * removal/update at staging. */
	snapshot_ads_segments(xt, ni, m);
	(void)ads_off;
	(void)a;
	/* Round 107, G42: copy the base record's used bytes, before
	 * the mutation. The record is already mapped for the $SI/ADS
	 * snapshots above; the finish diffs this copy against the
	 * live $ATTRIBUTE_LIST to find the attributes the op moved
	 * to a new extent record. A copy failure is a begin failure
	 * (the op proceeds unjournaled, as for any snapshot
	 * failure). */
	{
		u32 used = le32_to_cpu(m->bytes_in_use);

		if (used < (u32)le16_to_cpu(m->attrs_offset) + 8 ||
		    used > vol->mft_record_size) {
			err = -EIO;
			goto out_unmap;
		}
		xt->rec_old = kmemdup(m, used, GFP_KERNEL);
		if (!xt->rec_old) {
			err = -ENOMEM;
			goto out_unmap;
		}
		xt->rec_old_len = used;
	}
	/* Round 245, split-pair removal phase 2: snapshot the
	 * $ATTRIBUTE_LIST attribute itself while the base record
	 * is mapped, for the collapse staging. Best-effort: an
	 * absent snapshot aborts only a collapse. */
	if (xt->had_list)
		snapshot_list_attr(vol, m, &xt->list_snap);
	/* Round 107, G42: snapshot $MFT's sizes and list length,
	 * the growth check's begin side. Read without the $MFT
	 * lock: the values only change on $MFT growth, and any
	 * imprecision fails closed (a spurious abort). The
	 * data_size is the VFS i_size, NOT ni->data_size (round
	 * 130, G72): ntfs_mft_record_alloc() extends the
	 * $MFT/$BITMAP data size via i_size_write() and the
	 * attribute record, and never touches ni->data_size — so
	 * ni->data_size is stale after any $MFT growth (measured:
	 * the round-107 fixture's extension op grew $MFT
	 * data_size 33792 -> 34816 for record 33 while
	 * ni->data_size stayed at 27648, and the transaction
	 * committed with the growth unstaged). i_size_read() is
	 * the value map_mft_record_folio() enforces. The EA
	 * class's shape (round 115, G61). */
	{
		struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
		struct ntfs_inode *bmp_ni = NTFS_I(vol->mftbmp_ino);

		xt->mft_data_alloc = mft_ni->allocated_size;
		xt->mft_data_size = i_size_read(vol->mft_ino);
		xt->mft_bmp_alloc = bmp_ni->allocated_size;
		xt->mft_bmp_size = i_size_read(vol->mftbmp_ino);
		xt->mft_list_len = mft_ni->attr_list_size;
	}
	unmap_mft_record(ni);
	/* Raise the WAL gate and start the transaction. The lock
	 * serializes whole transactions; the gate holds the file's
	 * record (and $Bitmap) off the disk until the commit. */
	mutex_lock(&vol->log_txn_lock);
	/* Round 107, G42: a previous op aborted after staging an
	 * $MFT extension (or its force-write failed), so the
	 * extension is in memory only — neither journaled nor on
	 * disk. Force the $MFT layout to disk now, before this
	 * transaction snapshots or allocates: the round-76
	 * begin-sync, mirrored from ntfs_journal_create_begin.
	 * Runs under log_txn_lock with no mrec_lock held and no
	 * transaction open (the WAL gate is down). Best-effort: a
	 * failure leaves the flag set for the next begin to
	 * retry. */
	if (vol->mft_ext_unjournaled) {
		ntfs_journal_sync_mft_list_layout(vol);
		vol->mft_ext_unjournaled = false;
	}
	err = ntfs_log_txn_begin(vol->log_writer, &xt->t);
	if (err) {
		ntfs_error(vol->sb,
			   "journal: xattr transaction begin failed: %d",
			   err);
		mutex_unlock(&vol->log_txn_lock);
		goto out_free;
	}
	/* Flush-on-pressure (round 299, as in the create begin): a
	 * burst of journaled xattr sets fills the log the same way a
	 * burst of creates did (round 53). See the truncate begin. */
	ntfs_journal_maybe_flush_log(vol);
	atomic_inc(&vol->log_txn_open);
	/* Round 202, abort-undo step 5: install the abort-undo
	 * ledger for this transaction (the EA class's shape,
	 * round 199). */
	ntfs_alloc_ledger_begin(vol);
	*out = xt;
	return 0;

out_unmap:
	unmap_mft_record(ni);
out_free:
	xattr_free_snapshot(xt);
	kfree(xt);
	return err;
}

void ntfs_journal_xattr_abort(struct ntfs_journal_xattr *xt)
{
	if (!xt)
		return;
	/* Round 107, G42: when the finish staged an $MFT extension
	 * and then aborted (a later stage site failed), the
	 * extension is in memory only — neither journaled nor on
	 * disk. Mark it so the next journaled begin forces the
	 * $MFT layout to disk before snapshotting; the op-end
	 * force-write in ntfs_setxattr covers the file's records.
	 * The round-76 create_abort shape. */
	if (xt->mft_ext_nstaged)
		xt->vol->mft_ext_unjournaled = true;
	/* Round 202, abort-undo step 5: append the ledger's
	 * compensating undo as an ACTIVE transaction, so the next
	 * replay clears the bits this aborted op set (design
	 * §3.1; the EA abort's shape, round 200). The ledger is
	 * read before it is snapshotted and cleared by
	 * ntfs_alloc_ledger_end below. When the append is skipped
	 * (no ledger, an incomplete or empty ledger, a staging
	 * failure, or a full compensating-tid list) fall back to
	 * a plain abort — today's leak, not a corruption. The
	 * compensating transaction is forgotten by the xattr
	 * op-end force-write (ntfs_setxattr_force_write_extent)
	 * once the layout is durable; until then it stays ACTIVE
	 * by design, and replaying it undoes exactly the bits
	 * the aborted op set. */
	if (!ntfs_journal_abort_append_comp(xt->vol, xt->t))
		(void)ntfs_log_txn_abort(xt->t);
	/* Round 199: snapshot the ledger to the test hook and clear it. */
	ntfs_alloc_ledger_end(xt->vol);
	atomic_dec(&xt->vol->log_txn_open);
	mutex_unlock(&xt->vol->log_txn_lock);
	xattr_free_snapshot(xt);
	kfree(xt);
}

/*
 * Round 111, G58: stamp MR_LSN into the file's extent records
 * (the commit's last LSN, as for the base record), so a
 * post-commit flush + crash skips the staged records instead of
 * re-applying them. Factored from the xattr commit's inline loop
 * (round 107, G42); the EA commit previously stamped only the
 * base record. Best-effort: a missed stamp is harmless (the redos
 * are unconditional overwrites of the same bytes), and a map
 * failure on a record that exists cannot fail the commit.
 */
static void stamp_mr_lsn_extents(struct ntfs_inode *ni, u64 last_lsn)
{
	size_t off = 0;

	if (!ni->attr_list)
		return;
	while (off + 26 <= ni->attr_list_size) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(ni->attr_list + off);
		u16 elen = le16_to_cpu(e->length);
		u64 mref;
		struct ntfs_inode *ext_ni = NULL;
		struct mft_record *em;

		if (elen < 26)
			break;
		mref = le64_to_cpu(e->mft_reference);
		if (MREF(mref) == ni->mft_no) {
			off += elen;
			continue;
		}
		em = map_extent_mft_record(ni, mref, &ext_ni);
		if (!IS_ERR(em)) {
			em->lsn = cpu_to_le64(last_lsn);
			mark_mft_record_dirty(ext_ni);
			unmap_extent_mft_record(ext_ni);
		}
		off += elen;
	}
}

static int ntfs_journal_xattr_commit(struct ntfs_journal_xattr *xt,
				     struct ntfs_inode *ni)
{
	uint64_t last_lsn = 0;
	struct mft_record *m;
	int err;

	if (!xt)
		return -EINVAL;
	err = ntfs_log_txn_commit(xt->t, NULL, &last_lsn);
	if (!err) {
		/* Stamp MR_LSN into the file's record before the
		 * metadata flush, as in the other commits. The
		 * finish never commits an empty transaction, so
		 * last_lsn is a real LSN here, never 0. */
		m = map_mft_record(ni);
		if (IS_ERR(m))
			err = PTR_ERR(m);
		else {
			m->lsn = cpu_to_le64(last_lsn);
			mark_mft_record_dirty(ni);
			unmap_mft_record(ni);
		}
		/* Round 111, G58: stamp the extent records too
		 * (factored helper, also used by the EA commit). */
		if (!err)
			stamp_mr_lsn_extents(ni, last_lsn);
	}
	/* Round 202, abort-undo step 5: snapshot the ledger to
	 * the test hook and clear it (the EA commit's shape,
	 * round 199). */
	ntfs_alloc_ledger_end(xt->vol);
	atomic_dec(&xt->vol->log_txn_open);
	mutex_unlock(&xt->vol->log_txn_lock);
	xattr_free_snapshot(xt);
	kfree(xt);
	return err;
}

/*
 * Stage a non-resident $ATTRIBUTE_LIST's value bytes (round 107,
 * G42; shared by the truncate class's spill staging, round 114
 * G60): the list's clusters from the live pairs, the whole live
 * list value (ni->attr_list) as a non-resident value update, and
 * the $Bitmap SetBits for the list's clusters. The creation form
 * (no list at begin): the Noop undo is correct because the list
 * CreateAttr's own undo deletes the attribute after it, and the
 * SetBits undo frees the clusters — the stale bytes are left
 * unreferenced. The caller stages the list's CreateAttr first:
 * the pairs must precede the value at replay (D4). Returns 0 or
 * -errno (abort). Caps: the value fits one update (u16) and at
 * most 64 clusters — a single op's list is a few hundred bytes;
 * more aborts (D7).
 */
static int stage_list_value(struct ntfs_volume *vol, ntfs_log_txn_t *t,
			      struct ntfs_inode *ni,
			      const struct mft_record *mrec,
			      const struct attr_record *la)
{
	struct runlist_element *rl = NULL;
	size_t count = 0, i;
	u64 *page_lcns = NULL;
	u64 ncl;
	u32 attr_id = 0;
	int err;

	if (!ni->attr_list || !ni->attr_list_size ||
	    ni->attr_list_size > 0xffff) {
				return -EAGAIN;
	}
	ncl = (ni->attr_list_size + (u32)vol->cluster_size - 1) >>
		vol->cluster_size_bits;
	if (ncl == 0 || ncl > 64) {
				return -EAGAIN;
	}
	rl = ntfs_mapping_pairs_decompress(vol, la, NULL, &count);
	if (IS_ERR(rl)) {
				return -EAGAIN;
	}
	page_lcns = kmalloc_array(ncl, sizeof(*page_lcns), GFP_NOFS);
	if (!page_lcns) {
		kvfree(rl);
		return -ENOMEM;
	}
	for (i = 0; i < ncl; i++) {
		s64 lcn = ntfs_rl_vcn_to_lcn(rl, (s64)i);

		if (lcn < 0) {
						kfree(page_lcns);
			kvfree(rl);
			return -EAGAIN;
		}
		page_lcns[i] = (u64)lcn;
	}
	kvfree(rl);
	err = ntfs_log_writer_open_attr(vol->log_writer,
					AT_ATTRIBUTE_LIST, ni->mft_no,
					le16_to_cpu(mrec->sequence_number),
					NULL, 0, &attr_id);
	if (!err)
		err = ntfs_log_txn_update_nonresident(
			t, attr_id, 0, 0, page_lcns, (u16)ncl, 0, 0,
			ni->attr_list, (u16)ni->attr_list_size);
	kfree(page_lcns);
	if (err) {
				return err;
	}
	/* The $Bitmap bits for the list's clusters. */
	rl = ntfs_mapping_pairs_decompress(vol, la, NULL, &count);
	if (IS_ERR(rl)) {
				return -EAGAIN;
	}
	for (i = 0; rl[i].length; i++) {
		if (rl[i].lcn < 0)
			continue;
		err = stage_bitmap_range_txn(vol, t, (u64)rl[i].lcn,
					     rl[i].length, true);
		if (err)
			break;
	}
	kvfree(rl);
	return err;
}

/*
 * Find the record holding one attribute of @ni: scan the live
 * $ATTRIBUTE_LIST for the (type, name, lowest_vcn) entry and return
 * its mft_reference (full mref, sequence included) in @mref_out.
 * Returns 0 or -ENOENT (no list, or no entry for it). The name is
 * UTF-16LE, @name_len in UTF-16 units; a resident attribute's
 * lowest_vcn is 0, a non-resident first segment's is its lowest
 * vcn. Round 107, G42.
 */
static int find_list_mft(struct ntfs_inode *ni, __le32 type,
			 const __le16 *name, u8 name_len, u64 lowest_vcn,
			 u64 *mref_out)
{
	size_t off = 0;

	if (!ni->attr_list)
		return -ENOENT;
	while (off + 26 <= ni->attr_list_size) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(ni->attr_list + off);
		u16 elen = le16_to_cpu(e->length);

		if (elen < 26)
			break;
		if (e->type == type && e->name_length == name_len &&
		    le64_to_cpu(e->lowest_vcn) == lowest_vcn &&
		    (name_len == 0 ||
		     !memcmp((const u8 *)name, (const u8 *)e->name,
			     (size_t)name_len * 2))) {
			*mref_out = le64_to_cpu(e->mft_reference);
			return 0;
		}
		off += elen;
	}
	return -ENOENT;
}

/*
 * Stage the volume-$Bitmap SetBits for clusters an attribute gained
 * by becoming non-resident during this xattr op (round 107, G42):
 * the record bytes carry the new runs, but not the $Bitmap bits
 * for the clusters they name. Measured: the $SECURITY_DESCRIPTOR
 * was resident at begin and non-resident at finish (one cluster),
 * and its bit never reached disk — the record referenced the
 * cluster while the volume $Bitmap said it was free, and ntfsck
 * failed the replayed image ("Cluster bitmap of fsck and disk are
 * different"). The conversion happens when the record crowds
 * (here at the 9th ADS, one op BEFORE the extension), so this
 * runs for every xattr transaction, not just the extension one.
 * The rule is begin-resident + live-non-resident: every cluster
 * in the live runs is new in this transaction (a resident
 * attribute holds none). An attribute already non-resident at
 * begin holds pre-existing clusters — its bits were staged by
 * the transaction that allocated them, so it is skipped here;
 * a non-resident attribute that ALSO grew in this op is the
 * setattr/truncate mapping-pairs half of G42 (filed follow-up),
 * not the xattr class. The live attribute is found in the base
 * record when there is no list, else through the live list
 * (base or extent). Returns 0 or -errno (abort).
 */
/*
 * Round 111, G58: is @a the op's own ADS? Identified by type
 * AT_DATA and the begin-time name (xt->uname / xt->ulen); ulen > 0
 * so the unnamed $DATA never matches.
 */
static bool xattr_is_op_ads(struct ntfs_journal_xattr *xt,
			    const struct attr_record *a)
{
	if (!xt->ulen || a->type != AT_DATA)
		return false;
	if (a->name_length != xt->ulen)
		return false;
	return !memcmp((const u8 *)a + le16_to_cpu(a->name_offset),
		       xt->uname, (size_t)xt->ulen * 2);
}

static int stage_xattr_converted_attr_clusters(struct ntfs_journal_xattr *xt,
					       struct ntfs_inode *ni,
					       const struct mft_record *mrec)
{
	struct ntfs_volume *vol = xt->vol;
	ntfs_log_txn_t *t = xt->t;
	u64 base_mft = ni->mft_no;
	u16 off;
	u32 used;
	int err = 0;

	if (!xt->rec_old)
		return 0;
	off = le16_to_cpu(
		((const struct mft_record *)xt->rec_old)->attrs_offset);
	used = xt->rec_old_len;
	while (!err && (u32)off + 8 <= used) {
		const struct attr_record *a =
			(const struct attr_record *)(xt->rec_old + off);
		u32 alen = le32_to_cpu(a->length);
		const struct attr_record *la = NULL;
		struct ntfs_inode *ext_ni = NULL;
		u16 la_off = 0;

		if (a->type == AT_END)
			break;
		if (alen < 8 || off + alen > used)
			return -EIO;
		/* Only a resident-at-begin attribute can have gained
		 * clusters in this op. */
		if (!a->non_resident) {
			if (ni->attr_list) {
				u64 mref;

				err = find_list_mft(ni, a->type,
						    (const __le16 *)
							((const u8 *)a +
							 le16_to_cpu(
							 a->name_offset)),
						    a->name_length, 0,
						    &mref);
				if (err) {
					/* Round 111, G58: a removal.
					 * The op's own ADS is gone from
					 * the live list by design — that
					 * is what a removal looks like,
					 * not an inconsistency. Skip it;
					 * any other missing attribute
					 * still aborts. */
					if (xattr_is_op_ads(xt, a)) {
						err = 0;
						off += (u16)alen;
						continue;
					}
					break;
				}
				if (MREF(mref) == base_mft) {
					la = find_attr(mrec, a->type,
						       (const __le16 *)
							((const u8 *)a +
							 le16_to_cpu(
							 a->name_offset)),
						       a->name_length,
						       &la_off);
				} else {
					struct mft_record *em;

					em = map_extent_mft_record(ni, mref,
								   &ext_ni);
					if (IS_ERR(em)) {
						err = PTR_ERR(em);
						break;
					}
					la = find_attr(em, a->type,
						       (const __le16 *)
							((const u8 *)a +
							 le16_to_cpu(
							 a->name_offset)),
						       a->name_length,
						       &la_off);
					if (!la) {
						unmap_extent_mft_record(
							ext_ni);
						err = -ENOENT;
						break;
					}
				}
			} else {
				la = find_attr(mrec, a->type,
					       (const __le16 *)((const u8 *)a +
							le16_to_cpu(
							a->name_offset)),
					       a->name_length, &la_off);
			}
			if (!la) {
				/* Round 111, G58: a removal. The op's
				 * own ADS is gone from the live record
				 * by design — skip it. (The list
				 * branch's extent case aborts inside
				 * its own branch: there the list entry
				 * exists, so a missing attribute is a
				 * real inconsistency, never a
				 * removal.) */
				if (xattr_is_op_ads(xt, a)) {
					off += (u16)alen;
					continue;
				}
				err = -ENOENT;
				break;
			}
			if (la->non_resident) {
				struct runlist_element *rl;
				size_t count = 0, i;

				rl = ntfs_mapping_pairs_decompress(vol, la,
								   NULL,
								   &count);
				if (ext_ni)
					unmap_extent_mft_record(ext_ni);
				if (IS_ERR(rl)) {
					err = PTR_ERR(rl);
					break;
				}
				for (i = 0; rl[i].length; i++) {
					if (rl[i].lcn < 0)
						continue;
					err = stage_bitmap_range_txn(
						vol, t, (u64)rl[i].lcn,
						rl[i].length, true);
					if (err)
						break;
				}
				kvfree(rl);
			} else if (ext_ni) {
				unmap_extent_mft_record(ext_ni);
			}
		}
		off += (u16)alen;
	}
	return err;
}

/*
 * Round 133, G75: stage a resident->non-resident attribute conversion
 * in this xattr op as a record transformation.
 * stage_xattr_converted_attr_clusters stages only the $Bitmap SetBits
 * for the clusters the converted attribute gained, so on a
 * stale-record replay (crash between commit and the op-end
 * force-write) the op's later CreateAttribute lands at a
 * post-conversion offset against a pre-conversion record: measured
 * on the round-107 fixture, the $SD converts at a8 (104 -> 72
 * bytes, the record shrinks 32) and the a8 CreateAttr at roff 824
 * lands inside a7, dry replay -22 "CreateAttribute: inconsistent
 * sizes", volume NEEDS CHKDSK.
 *
 * The fix stages each converted attribute as a Delete+Create pair
 * at its begin-time offset (the filed shape): DeleteAttribute with
 * the begin-time bytes as undo, CreateAttribute with the live bytes
 * at the live offset. The Delete+Create shape — not whole-record
 * replacement — is load-bearing: DeleteAttribute and
 * CreateAttribute are LSN-skipped when the on-disk record is newer
 * (later ops force-wrote it), while Deallocate clears IN_USE
 * regardless of LSN and its Initialize then applies past the skip
 * (the round-126 carve-out) — regressing the record to this op's
 * layout and failing every later CreateAttribute against it
 * (measured: the listed-file tests' replay -22 on the first
 * replacement shape). The ADS stage runs after the conversion
 * staging, so its live offsets are valid against the
 * post-conversion record; the Delete's undo composes with the
 * conversion undos (the pair is offset-preserving in the net).
 * Several conversions in one op are collected and staged as all
 * Deletes in descending begin-offset order, then all Creates in
 * ascending live-offset order (deleting a higher-offset attribute
 * does not move the lower ones).
 *
 * A conversion in the same op as an $MFT extension (the G67
 * second-extension op converts $EA while extending): the extension
 * staging already Initialized the extent record holding the
 * converted attribute and replaced the base, so the record
 * transformation is covered and no Delete+Create is staged here.
 * A conversion in an extent record this transaction did NOT
 * Initialize still aborts (D7): there is no begin-time copy to
 * replace from.
 *
 * The converted value's bytes: the conversion copies the resident
 * value into a dirty folio (writeback), so at commit time the new
 * clusters read zeros on disk (measured: $SD cluster 2624 all zeros
 * in the case-2 snapshot, the live value present only after sync).
 * For $SECURITY_DESCRIPTOR — metadata, not user data — the value
 * bytes are staged in the log as an UpdateNonresidentValue with a
 * Noop undo (the G40c shape), so replay writes them to the new
 * clusters and the ACL survives the crash. The bytes come from the
 * begin-time resident value in rec_old: the op never targets $SD
 * (the xattr class only creates/updates a named $DATA ADS; ACL sets
 * go through the EA class), so the value is unchanged by the op
 * except for its storage form — a live data_size that differs from
 * the begin value_length aborts (D7) instead of staging stale
 * bytes. The $SD may live in the base record or in a covered
 * extent record; the value is staged against whichever record
 * holds it, keyed by its sequence. $DATA/$EA values are user data
 * and are NOT staged (the NTFS data-staleness semantic: the
 * metadata is exact, the data may be stale, as for any data write).
 * Returns 0 or -errno (abort).
 */
static bool xattr_ads_in_new_extent(struct ntfs_journal_xattr *xt,
				    u64 mref);
static int stage_xattr_converted_attr_records(struct ntfs_journal_xattr *xt,
					      struct ntfs_inode *ni,
					      const struct mft_record *mrec)
{
	struct ntfs_volume *vol = xt->vol;
	ntfs_log_txn_t *t = xt->t;
	u64 base_mft = ni->mft_no;
	u16 off;
	u32 used;
	int err = 0;
	/* Converted attributes collected by the walk (begin-time
	 * offset/length/type/name + the live holding record). At
	 * most a handful convert in one op (the resize path stops
	 * as soon as the resize fits); more than 16 aborts. */
	struct {
		u16 begin_off;
		u32 begin_len;
		__le32 type;
		u16 name_off;
		u8 name_len;
		u64 live_mref;
		bool in_extent;
	} convs[16];
	int nconv = 0;
	bool sd_converted = false;
	u32 sd_begin_len = 0;

	if (!xt->rec_old)
		return 0;
	off = le16_to_cpu(
		((const struct mft_record *)xt->rec_old)->attrs_offset);
	used = xt->rec_old_len;
	while (!err && (u32)off + 8 <= used) {
		const struct attr_record *a =
			(const struct attr_record *)(xt->rec_old + off);
		u32 alen = le32_to_cpu(a->length);
		const struct attr_record *la = NULL;
		struct ntfs_inode *ext_ni = NULL;
		u16 la_off = 0;
		bool in_extent = false;
		/* The record holding the live counterpart (base
		 * record number, or the list mref for an extent),
		 * for the conversion coverage check. */
		u64 live_mref = 0;

		if (a->type == AT_END)
			break;
		if (alen < 8 || off + alen > used)
			return -EIO;
		/* Only a resident-at-begin attribute can have converted
		 * in this op. The live counterpart is resolved the same
		 * way stage_xattr_converted_attr_clusters resolves it. */
		if (!a->non_resident) {
			if (ni->attr_list) {
				u64 mref;

				err = find_list_mft(ni, a->type,
						    (const __le16 *)
							((const u8 *)a +
							 le16_to_cpu(
							 a->name_offset)),
						    a->name_length, 0,
						    &mref);
				if (err) {
					/* Round 111, G58: a removal.
					 * The op's own ADS is gone from
					 * the live list by design — skip
					 * it; any other missing attribute
					 * still aborts. */
					if (xattr_is_op_ads(xt, a)) {
						err = 0;
						off += (u16)alen;
						continue;
					}
					break;
				}
				if (MREF(mref) == base_mft) {
					la = find_attr(mrec, a->type,
						       (const __le16 *)
							((const u8 *)a +
							 le16_to_cpu(
							 a->name_offset)),
						       a->name_length,
						       &la_off);
					live_mref = base_mft;
				} else {
					struct mft_record *em;

					em = map_extent_mft_record(ni, mref,
								   &ext_ni);
					if (IS_ERR(em)) {
						err = PTR_ERR(em);
						break;
					}
					la = find_attr(em, a->type,
						       (const __le16 *)
							((const u8 *)a +
							 le16_to_cpu(
							 a->name_offset)),
						       a->name_length,
						       &la_off);
					if (!la) {
						unmap_extent_mft_record(
							ext_ni);
						err = -ENOENT;
						break;
					}
					live_mref = mref;
					in_extent = true;
				}
			} else {
				la = find_attr(mrec, a->type,
					       (const __le16 *)((const u8 *)a +
							le16_to_cpu(
							a->name_offset)),
					       a->name_length, &la_off);
				live_mref = base_mft;
			}
			if (!la) {
				/* Round 111, G58: a removal. The op's
				 * own ADS is gone from the live record
				 * by design — skip it. */
				if (xattr_is_op_ads(xt, a)) {
					off += (u16)alen;
					continue;
				}
				err = -ENOENT;
				break;
			}
			if (la->non_resident) {
				if (in_extent) {
					/* The conversion's record
					 * transformation is already in
					 * the log only if the extension
					 * staging Initialized this
					 * extent record (the G67
					 * second-extension op converts
					 * $EA in the same op as the
					 * extension). A conversion in
					 * any other extent record has
					 * no begin-time copy to replace
					 * from: fail closed. */
					if (!xt->ext_staged ||
					    !xattr_ads_in_new_extent(
							xt, live_mref)) {
						if (ext_ni)
							unmap_extent_mft_record(
								ext_ni);
						return -EAGAIN;
					}
					/* Covered: no Delete+Create is
					 * staged for it here. */
				} else if (nconv >= 16) {
					if (ext_ni)
						unmap_extent_mft_record(
							ext_ni);
					return -EAGAIN;
				} else {
					convs[nconv].begin_off = off;
					convs[nconv].begin_len = alen;
					convs[nconv].type = a->type;
					convs[nconv].name_off =
						le16_to_cpu(a->name_offset);
					convs[nconv].name_len = a->name_length;
					convs[nconv].live_mref = live_mref;
					convs[nconv].in_extent = false;
					nconv++;
				}
				if (a->type == AT_SECURITY_DESCRIPTOR) {
					u64 live_size =
						le64_to_cpu(la->data.non_resident.data_size);

					sd_begin_len = le32_to_cpu(
						a->data.resident.value_length);
					if (live_size != sd_begin_len) {
						if (ext_ni)
							unmap_extent_mft_record(
								ext_ni);
						return -EAGAIN;
					}
					sd_converted = true;
				}
			}
			if (ext_ni)
				unmap_extent_mft_record(ext_ni);
		}
		off += (u16)alen;
	}
	if (err)
		return err;
	/* Stage the transformation — but only when the extension
	 * staging did not already describe it: its base Initialize
	 * carries the live base record (conversions included) and
	 * its extent Initializes carry the converted attributes
	 * that moved. */
	if (!xt->ext_staged && nconv > 0) {
		u64 vcn, page_lcn;
		u16 cluster_off;
		int i;

		err = mft_coords(vol, base_mft, &vcn, &cluster_off,
				 &page_lcn);
		if (err)
			return err;
		/* Deletes in descending begin-offset order:
		 * deleting a higher-offset attribute does not move
		 * the lower ones, so every begin offset stays
		 * valid. The Delete's undo payload is the
		 * begin-time attribute bytes (txn_add copies them). */
		for (i = nconv - 1; i >= 0; i--) {
			err = ntfs_log_txn_delete_attr(
				t, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				convs[i].begin_off,
				(const u8 *)xt->rec_old + convs[i].begin_off,
				convs[i].begin_len);
			if (err)
				return err;
		}
		/* Creates in ascending live-offset order (the finder
		 * reads the live record): each insert lands at the
		 * attribute's live offset, and the lower ones are
		 * already in place. */
		for (i = 0; i < nconv; i++) {
			err = stage_create_attr_at(
				t, vol, base_mft, mrec, convs[i].type,
				(const __le16 *)(xt->rec_old +
						 convs[i].name_off),
				convs[i].name_len, false);
			if (err)
				return err;
		}
		xt->conv_staged = true;
	}
	if (!sd_converted)
		return 0;
	/* Flush the converted $SD's value clusters to disk before
	 * the commit (round 133, G75): the value is data, not
	 * metadata, so it is not logged — but a log record for it
	 * cannot replay. The UpdNonresVal form failed
	 * test_ea_mft_second_extension_journaled: oa_load follows
	 * the overlay's $ATTRIBUTE_LIST to an extent record a
	 * Deallocate transiently cleared, and check_file_record
	 * refuses the cleared IN_USE flag; the Deallocate's
	 * effect-based skip is load-bearing (a stale flush can
	 * stamp a newer MR_LSN while IN_USE is still set), so the
	 * record form itself is unfixable here. The flush makes
	 * the value durable at commit time instead: the txn's
	 * Delete+Create + SetBits describe the record
	 * transformation, and the clusters already hold the value.
	 * On abort the SetBits undo frees the clusters and the
	 * flushed bytes are harmless. The $SD inode is necessarily
	 * cached — the conversion in this op just dirtied its
	 * folio, and a dirty inode cannot be evicted — so iget
	 * takes the cached path; the fresh path only maps the base
	 * record (the caller holds mrec_lock). The folio is
	 * non-resident data, so its writeback is the iomap path
	 * and takes no mrec_lock, and the round-100 WAL gate
	 * covers only $Bitmap/$IA folios. A flush failure aborts
	 * the txn. */
	{
		struct inode *sd_vi;

		sd_vi = ntfs_attr_iget(VFS_I(ni), AT_SECURITY_DESCRIPTOR,
				       NULL, 0);
		if (IS_ERR(sd_vi))
			return -EAGAIN;
		err = filemap_write_and_wait(sd_vi->i_mapping);
		iput(sd_vi);
		if (err)
			return err;
	}
	return 0;
}

/*
 * Stage the $MFT extension this xattr op allocated (round 107,
 * G42): the new extent record's Initialize (its bytes as they
 * stand at stage, moved attributes and new ADS included), the
 * $MFT:$BITMAP SetBits for its record number, the base record's
 * whole-record replacement (Deallocate with the begin-time
 * bytes as undo, Initialize with the live bytes as redo — the
 * EA class's G40a pattern, round 115; round 131, G73: the
 * Deletes shape it replaces could not stage a $FILE_NAME move,
 * replay's DeleteAttribute handler drops link_count 1 -> 0),
 * and the $ATTRIBUTE_LIST's value when it went non-resident.
 * (The volume-$Bitmap SetBits for clusters a moved attribute
 * gained by becoming non-resident live in
 * stage_xattr_converted_attr_clusters, called from the finish
 * for every xattr transaction — the conversion happens when the
 * record crowds, one op before the extension, not in it — and
 * the record transformation for a conversion in this op lives in
 * stage_xattr_converted_attr_records, round 133, G75.)
 * The create class's staging (pairs + sizes + bitmap + Initialize),
 * adapted: this class stages no $MFT sizes/pairs (it snapshots no
 * $MFT segments), so a grown $MFT aborts the transaction (D7) and
 * the op-end force-write makes the extension durable instead.
 *
 * Order inside the staging is load-bearing. The base
 * Initialize establishes the with-list record, so it precedes
 * the $SI/ADS/$FILE_NAME stages the finish runs next, whose
 * offsets were computed against the with-list record. The
 * extent Initialize comes first (the record must exist before
 * anything references it) and the SetBits last, the create
 * class's order. Returns 0 (staged, or no list created) or
 * -errno (abort the transaction).
 */
/*
 * Round 126, G67: collect the new extent records this op
 * allocated, as distinct non-base mft_references in the live
 * list that the begin-time list did not name (a NULL @list_old
 * means no list at begin — every non-base entry is then new,
 * the first-extension case). The full mref (sequence included)
 * is the identity: a reallocated record is a new record. Cap 8:
 * one op allocates at most a handful; more aborts (D7).
 * Returns the count, or -EAGAIN on a malformed entry / cap.
 */
static int list_collect_new_extents(struct ntfs_inode *ni,
				    const u8 *list_old, u32 list_old_len,
				    u64 *ext_mrefs, int cap)
{
	size_t off = 0;
	int n_ext = 0;

	if (!ni->attr_list)
		return 0;
	while (off + 26 <= ni->attr_list_size) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(ni->attr_list + off);
		u16 elen = le16_to_cpu(e->length);
		u64 mref;
		size_t ooff = 0;
		bool found = false;
		int j;

		if (elen < 26)
			return -EAGAIN;
		mref = le64_to_cpu(e->mft_reference);
		if (MREF(mref) == ni->mft_no) {
			off += elen;
			continue;
		}
		while (list_old && ooff + 26 <= list_old_len) {
			const struct attr_list_entry *oe =
				(const struct attr_list_entry *)
				(list_old + ooff);
			u16 oelen = le16_to_cpu(oe->length);

			if (oelen < 26)
				return -EAGAIN;
			if (le64_to_cpu(oe->mft_reference) == mref) {
				found = true;
				break;
			}
			ooff += oelen;
		}
		if (!found) {
			for (j = 0; j < n_ext; j++)
				if (ext_mrefs[j] == mref)
					break;
			if (j == n_ext) {
				if (n_ext >= cap)
					return -EAGAIN;
				ext_mrefs[n_ext++] = mref;
			}
		}
		off += elen;
	}
	return n_ext;
}

/*
 * Round 126, G67: did an attribute move from one extent record
 * to another in this op? The extension staging's whole-record
 * replacement covers only the base record (it diffs the
 * begin-time base copy); a move between two extent
 * records has no begin-time copy to replace from, so staging it
 * would leave a stale duplicate in the source extent. The
 * measured second-extension shape moves nothing out of any
 * existing record (only the new attribute lands in the fresh
 * extent), so an extent-to-extent move aborts (D7) — fail closed
 * on the unmeasured shape. Matches a live entry to its begin
 * entry by (type, name, lowest_vcn); a live entry with no begin
 * match is new, not a move. Returns true on a move (or a
 * malformed list, fail closed).
 */
static bool list_has_extent_move(struct ntfs_inode *ni,
				 const u8 *list_old, u32 list_old_len,
				 u64 base_mft)
{
	size_t off = 0;

	if (!ni->attr_list || !list_old)
		return false;
	while (off + 26 <= ni->attr_list_size) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(ni->attr_list + off);
		u16 elen = le16_to_cpu(e->length);
		u64 mref;
		size_t ooff = 0;

		if (elen < 26)
			return true;
		mref = le64_to_cpu(e->mft_reference);
		while (ooff + 26 <= list_old_len) {
			const struct attr_list_entry *oe =
				(const struct attr_list_entry *)
				(list_old + ooff);
			u16 oelen = le16_to_cpu(oe->length);
			u64 omref;

			if (oelen < 26)
				return true;
			omref = le64_to_cpu(oe->mft_reference);
			if (oe->type == e->type &&
			    oe->name_length == e->name_length &&
			    le64_to_cpu(oe->lowest_vcn) ==
				    le64_to_cpu(e->lowest_vcn) &&
			    (e->name_length == 0 ||
			     !memcmp((const u8 *)oe + oe->name_offset,
				     (const u8 *)e + e->name_offset,
				     (size_t)e->name_length * 2))) {
				if (omref != mref &&
				    MREF(omref) != base_mft)
					return true;
				break;
			}
			ooff += oelen;
		}
		off += elen;
	}
	return false;
}

/*
 * Round 126, G67: stage the non-resident $ATTRIBUTE_LIST's
 * mapping-pairs growth for a second extension. The list's value
 * update itself is staged later by the finish
 * (stage_xattr_list_update, grow-before), but that update writes
 * the new value bytes to the LIVE pairs' clusters — if the pairs
 * grew in this op (the list crossed a cluster boundary), the
 * on-disk attribute still carries the old pairs and the replay
 * refuses the value update with overflow. So the pairs update
 * (old pairs from the begin-time base copy, new pairs from the
 * live record) plus the allocated_size growth and the $Bitmap
 * SetBits for the list's clusters go here, before the value
 * update. A resident list has no pairs (nothing to do — its
 * value rides the record); a form change (resident at one end,
 * non-resident at the other) aborts — the value update cannot
 * express it either. A shrink aborts too (a list only grows in
 * an extension op). Returns 0 or -errno (abort).
 */
static int stage_list_pairs_growth(struct ntfs_volume *vol,
				   ntfs_log_txn_t *t,
				   struct ntfs_inode *ni,
				   const struct mft_record *mrec,
				   const u8 *rec_old)
{
	const struct attr_record *la_old, *la_live;
	u16 la_old_off = 0, la_live_off = 0;
	u16 poff_old, poff_live;
	u32 plen_old, plen_live;
	u64 alloc_old, alloc_live;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (!rec_old)
		return -EAGAIN;
	la_old = find_attr((const struct mft_record *)rec_old,
			   AT_ATTRIBUTE_LIST, NULL, 0, &la_old_off);
	la_live = find_attr(mrec, AT_ATTRIBUTE_LIST, NULL, 0,
			    &la_live_off);
	if (!la_old || !la_live)
		return -EAGAIN;
	if (!la_old->non_resident || !la_live->non_resident) {
		/* Resident at either end: no pairs to grow. A form
		 * change between the ends cannot be staged here —
		 * abort rather than stage a value update the replay
		 * cannot apply. */
		if (la_old->non_resident != la_live->non_resident)
			return -EAGAIN;
		return 0;
	}
	poff_old = le16_to_cpu(
		la_old->data.non_resident.mapping_pairs_offset);
	poff_live = le16_to_cpu(
		la_live->data.non_resident.mapping_pairs_offset);
	plen_old = le32_to_cpu(la_old->length) - poff_old;
	plen_live = le32_to_cpu(la_live->length) - poff_live;
	if (plen_live == plen_old &&
	    !memcmp((const u8 *)la_old + poff_old,
		    (const u8 *)la_live + poff_live, plen_live))
		return 0;
	if (plen_live < plen_old)
		return -EAGAIN;
	alloc_old = le64_to_cpu(
		la_old->data.non_resident.allocated_size);
	alloc_live = le64_to_cpu(
		la_live->data.non_resident.allocated_size);
	err = mft_coords(vol, ni->mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (err)
		return err;
	err = ntfs_log_txn_update_mapping_pairs(
		t, vol->log_mft_data_attr,
		vcn, cluster_off, page_lcn,
		la_live_off, poff_live,
		le16_to_cpu(la_live->flags),
		le16_to_cpu(la_live->name_offset),
		(const u8 *)la_live + poff_live, (u16)plen_live,
		le16_to_cpu(la_old->flags),
		le16_to_cpu(la_old->name_offset), poff_old,
		(const u8 *)la_old + poff_old, (u16)plen_old);
	if (err)
		return err;
	/* The allocated_size growth: the finish's list-value
	 * header update covers data_size/initialized_size only. */
	if (alloc_live != alloc_old) {
		__le64 new_alloc = cpu_to_le64(alloc_live);
		__le64 old_alloc = cpu_to_le64(alloc_old);

		err = ntfs_log_txn_update_resident(
			t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			la_live_off,
			offsetof(struct attr_record,
				 data.non_resident.allocated_size),
			&new_alloc, sizeof(new_alloc),
			&old_alloc, sizeof(old_alloc));
		if (err)
			return err;
	}
	/* The $Bitmap SetBits for the list's clusters (all of
	 * them — SetBits is idempotent, the stage_list_value
	 * shape). The pairs update above must precede the value
	 * update; the bits are order-free. */
	{
		struct runlist_element *rl;
		size_t count = 0, i;

		rl = ntfs_mapping_pairs_decompress(vol, la_live, NULL,
						   &count);
		if (IS_ERR(rl))
			return PTR_ERR(rl);
		for (i = 0; rl[i].length; i++) {
			if (rl[i].lcn < 0)
				continue;
			err = stage_bitmap_range_txn(vol, t,
						     (u64)rl[i].lcn,
						     rl[i].length, true);
			if (err)
				break;
		}
		kvfree(rl);
	}
	return err;
}

static int stage_xattr_mft_extension(struct ntfs_journal_xattr *xt,
				     struct ntfs_inode *ni,
				     const struct mft_record *mrec)
{
	struct ntfs_volume *vol = xt->vol;
	ntfs_log_txn_t *t = xt->t;
	u64 base_mft = ni->mft_no;
	u32 nstaged_before;
	u64 ext_mrefs[8];
	int n_ext = 0, i;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err = 0;

	if (!ni->attr_list)
		return 0;
	/* $MFT growth check: the class stages no $MFT sizes/pairs,
	 * so a grown $MFT aborts (D7) instead of staging an
	 * Initialize the replay cannot apply (its $MFT vcn is
	 * described nowhere). The $MFT scalars are the begin
	 * snapshot; any difference is a growth (a concurrent
	 * unjournaled growth fails closed the same way). The
	 * data_size is i_size_read(), not ni->data_size (see the
	 * begin snapshot: the allocator never updates
	 * ni->data_size). */
	{
		struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
		struct ntfs_inode *bmp_ni = NTFS_I(vol->mftbmp_ino);

		if (mft_ni->allocated_size != xt->mft_data_alloc ||
		    i_size_read(vol->mft_ino) != xt->mft_data_size ||
		    bmp_ni->allocated_size != xt->mft_bmp_alloc ||
		    i_size_read(vol->mftbmp_ino) != xt->mft_bmp_size ||
		    mft_ni->attr_list_size != xt->mft_list_len) {
						return -EAGAIN;
		}
	}
	/* Round 126, G67: the file already had a list at begin.
	 * A new extent in this op is a SECOND extension — staged
	 * here, like the first: the new extent's Initialize, the
	 * base record's whole-record replacement (Deallocate +
	 * Initialize), the list's pairs growth (when its clusters
	 * grew), and the $MFT:$BITMAP SetBits. The list VALUE
	 * update itself is staged by the finish (grow-before).
	 * An extent-to-extent move aborts (D7) — the replacement
	 * covers only base-record moves. No new extent means the
	 * list grew no record: nothing to stage here. */
	nstaged_before = ntfs_log_txn_nstaged(t);
	if (xt->had_list) {
		if (list_has_extent_move(ni, xt->list_old,
					 xt->list_old_len, base_mft)) {
			vol->mft_ext_unjournaled = true;
			return -EAGAIN;
		}
		n_ext = list_collect_new_extents(ni, xt->list_old,
						 xt->list_old_len,
						 ext_mrefs, 8);
		if (n_ext < 0) {
			vol->mft_ext_unjournaled = true;
			return -EAGAIN;
		}
		if (n_ext == 0)
			return 0;
	} else {
		/* Collect the new extent records: distinct non-base
		 * mft_reference values in the live list. The begin
		 * had no list, so every non-base entry is new in this
		 * transaction. Cap 8: one op allocates at most a
		 * handful; more aborts (D7). */
		n_ext = list_collect_new_extents(ni, NULL, 0,
						 ext_mrefs, 8);
		if (n_ext < 0)
			return -EAGAIN;
	}
	/* Initialize each new extent record with its bytes as they
	 * stand now (moved attributes + the new ADS). The record is
	 * mapped live through the FILE's base inode (round 94:
	 * map_extent_mft_record(ni, mref) finds the extent inode
	 * the move code attached to the base, with its live cached
	 * copy — map_mft_seg_record instead maps through the $MFT
	 * inode, misses the file's extent list and returns a fresh
	 * copy of the just-formatted record, used=64) and unmapped
	 * before staging. */
	for (i = 0; i < n_ext && !err; i++) {
		struct ntfs_inode *ext_ni = NULL;
		struct mft_record *em;
		u8 *copy;
		u32 len;

		err = 0;
		em = map_extent_mft_record(ni, ext_mrefs[i], &ext_ni);
		if (IS_ERR(em)) {
			err = PTR_ERR(em);
			break;
		}
		len = le32_to_cpu(em->bytes_in_use);
		if (len < (u32)le16_to_cpu(em->attrs_offset) + 8 ||
		    len > vol->mft_record_size) {
			unmap_extent_mft_record(ext_ni);
			err = -EIO;
			break;
		}
		copy = kmalloc(len, GFP_NOFS);
		if (!copy) {
			unmap_extent_mft_record(ext_ni);
			err = -ENOMEM;
			break;
		}
		memcpy(copy, em, len);
		unmap_extent_mft_record(ext_ni);
		err = mft_coords(vol, MREF(ext_mrefs[i]), &vcn,
				 &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_init_record(
				t, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn, copy, len);
		kfree(copy);
	}
	if (err) {
				return err;
	}
	/* Whole-record replacement of the base (the EA class's
	 * G40a pattern, round 115): Deallocate with the
	 * begin-time bytes as undo, then Initialize with the live
	 * bytes as redo. The live bytes carry the moved
	 * attributes' absence, the list, and the $SI - no
	 * DeleteAttr / CreateAttr records are staged for the
	 * base, so no record depends on an offset the move
	 * shifted. The Deletes shape cannot stage a $FILE_NAME
	 * move at all: replay's DeleteAttribute handler
	 * decrements MR_LINK_COUNT for every resident INDEXED
	 * delete, so deleting the $FILE_NAME out of the base
	 * drops link_count 1 -> 0 and ntfsck fails (exit 4),
	 * even though the name only moved to the extent -
	 * measured in this round: reverse-order Deletes fix the
	 * replay shift failure (replay err 0, redone 48) but
	 * leave link_count 0. The Initialize's LSN is later so
	 * it always applies after the Deallocate on re-replay;
	 * the undo pass runs in reverse, restoring the snapshot
	 * bytes. */
	{
		u32 live_len;

		if (!xt->rec_old)
			return -EAGAIN;
		err = mft_coords(vol, base_mft, &vcn, &cluster_off,
				 &page_lcn);
		if (err)
			return err;
		err = ntfs_log_txn_deallocate_record(
			t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			(const u8 *)xt->rec_old, xt->rec_old_len);
		if (err)
			return err;
		live_len = le32_to_cpu(mrec->bytes_in_use);
		if (live_len < (u32)le16_to_cpu(mrec->attrs_offset) + 8 ||
		    live_len > vol->mft_record_size)
			return -EIO;
		err = ntfs_log_txn_init_record(
			t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			(const u8 *)mrec, live_len);
		if (err)
			return err;
	}
	/* The list itself. The list's header rides the base
	 * Initialize above - no CreateAttribute is staged for a
	 * first extension, and no DeleteAttribute for the list on
	 * a second one. A resident list's value rides the record
	 * too. A non-resident list's value lives in clusters the
	 * record does not carry, so its bytes are staged as a
	 * non-resident value update (the D4 shape, creation form:
	 * the Noop undo is correct because the base Initialize's
	 * own undo restores the record after it) plus the $Bitmap
	 * SetBits for the list's clusters - the pairs must precede
	 * the value at replay, so the Initialize comes first. A
	 * freshly created list goes non-resident when it does not
	 * fit the base record (measured round 107: 592 bytes).
	 * Second extension (round 126, G67): the list already
	 * exists, so only the pairs growth (when the list's
	 * clusters grew) is staged here - it is idempotent
	 * against the Initialized record, and the G67 tests pin
	 * it - so it precedes the finish's list-value update.
	 * The value update itself is staged by the finish
	 * (grow-before). */
	if (xt->had_list) {
		err = stage_list_pairs_growth(vol, t, ni, mrec,
					      xt->rec_old);
		if (err)
			return err;
	} else {
		const struct attr_record *la;
		u16 la_off = 0;

		la = find_attr(mrec, AT_ATTRIBUTE_LIST, NULL, 0, &la_off);
		if (!la)
			return -EAGAIN;
		if (la->non_resident) {
			err = stage_list_value(vol, t, ni, mrec, la);
			if (err)
				return err;
		}
	}
	/* The $MFT:$BITMAP bit for each new record, last (the
	 * create class's order): bitmap_coords maps an MFT-record
	 * bit in $MFT:$BITMAP. */
	for (i = 0; i < n_ext && !err; i++) {
		err = bitmap_coords(vol, MREF(ext_mrefs[i]), &vcn,
				    &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_set_bitmap(
				t, vol->log_mft_bitmap_attr,
				vcn, cluster_off, page_lcn,
				(u32)MREF(ext_mrefs[i]), 1, true);
	}
	if (err) {
				return err;
	}
	xt->mft_ext_nstaged = ntfs_log_txn_nstaged(t) - nstaged_before;
	xt->ext_staged = true;
	/* Round 126, G67: remember which extents this transaction
	 * Initialized, so the ADS stage can tell a CreateAttribute
	 * that would duplicate one (its bytes ride the Initialize)
	 * from a create into an existing record. */
	for (i = 0; i < n_ext; i++)
		xt->ext_mrefs[i] = ext_mrefs[i];
	xt->ext_n = n_ext;
	return 0;
}

/*
 * Stage the volume-$Bitmap SetBits for an ADS that lives in an
 * extent record (round 107, G42): the extension staging's
 * Initialize carries the ADS's record bytes, but not the $Bitmap
 * bits for the clusters a non-resident ADS holds — those are
 * staged here, mirroring the create branch's non-resident
 * handling. A resident ADS holds no clusters: nothing to stage.
 * Returns 0 or -errno. The extent record is mapped live and
 * unmapped before staging.
 */
static int stage_xattr_ads_extent_bitmap(struct ntfs_journal_xattr *xt,
					 struct ntfs_inode *ni,
					 u64 ext_mref)
{
	struct ntfs_volume *vol = xt->vol;
	ntfs_log_txn_t *t = xt->t;
	struct ntfs_inode *ext_ni = NULL;
	struct mft_record *em;
	const struct attr_record *a;
	u16 off = 0;
	struct runlist_element *rl;
	size_t count = 0, i;
	int err = 0;

	/* Map through the FILE's base inode (round 94): the
	 * extent inode the move code attached to it carries the
	 * live record; map_mft_seg_record maps through $MFT and
	 * returns a fresh copy of the just-formatted record. */
	em = map_extent_mft_record(ni, ext_mref, &ext_ni);
	if (IS_ERR(em)) {
				return PTR_ERR(em);
	}
	a = find_attr(em, AT_DATA, xt->uname, xt->ulen, &off);
	if (!a || !a->non_resident) {
		if (!a)
					unmap_extent_mft_record(ext_ni);
		return a ? 0 : -ENOENT;
	}
	rl = ntfs_mapping_pairs_decompress(vol, a, NULL, &count);
	unmap_extent_mft_record(ext_ni);
	if (IS_ERR(rl))
		return PTR_ERR(rl);
	for (i = 0; rl[i].length; i++) {
		if (rl[i].lcn < 0)
			continue;
		err = stage_bitmap_range_txn(vol, t, (u64)rl[i].lcn,
					     rl[i].length, true);
		if (err)
			break;
	}
	kvfree(rl);
	return err;
}

/*
 * Stage the ADS net effect. @a is the live ADS at stage (NULL when
 * absent), @ads_off its offset. The old state comes from the begin
 * snapshot. Returns 0 or -ENOENT (stage refuses to guess) / -EIO.
 * A compressed or encrypted ADS at either end aborts: the $EA
 * class owns those, and a compressed ADS's value bytes are not
 * what the record shows.
 */
/* @ads_mft is the record holding the ADS at stage (base record
 * or an extent, full mref): the CreateAttribute stages use it for
 * their coordinates (round 111, G58 — the ADS may live in an
 * extent). @mrec is that record's bytes; @vcn/@cluster_off/
 * @page_lcn are its coordinates. */
/*
 * Round 126, G67: is @mref one of the extent records this
 * transaction Initialized? Its bytes ride the Initialize, so a
 * CreateAttribute for an attribute in it would duplicate.
 */
static bool xattr_ads_in_new_extent(struct ntfs_journal_xattr *xt,
				    u64 mref)
{
	int i;

	for (i = 0; i < xt->ext_n; i++)
		if (xt->ext_mrefs[i] == mref)
			return true;
	return false;
}

/* Defined with the EA split-removal staging (round 244). */
static bool ea_list_names_record(struct ntfs_inode *ni, u64 mft_no);

/*
 * Round 246, split-pair removal phase 3 (design §4.3): stage a
 * multi-segment ADS removal from the begin segment snapshots.
 * One DeleteAttribute per segment against its begin record,
 * highest lowest_vcn first (offset-safe if two segments share
 * a record), each followed by the volume-$Bitmap ClearBits for
 * that segment's clusters — together the whole runlist, where
 * the old staging cleared only the first segment's. Then
 * Deallocate + $MFT:$BITMAP ClearBits for each non-base
 * segment record the live list no longer names (emptied by the
 * removal; undo is the begin whole-record snapshot). Deletes
 * before Deallocate is load-bearing (round 244): replay skips
 * a Delete targeting the already-free record, and undo runs
 * the Deallocate's Initialize first. The list shrink/collapse
 * stages after this in the finish. Nothing here maps a segment
 * record — the live extent may already be freed. Returns 0 or
 * -errno (abort; the force-write is the net).
 */
static int stage_xattr_ads_remove_segs(struct ntfs_journal_xattr *xt,
				       struct ntfs_inode *ni)
{
	struct ntfs_volume *vol = xt->vol;
	int i, j, err;

	if (xt->ads_segs_failed ||
	    xt->ads_n_segs != xt->ads_seg_count)
		return -ENOENT;
	for (i = xt->ads_n_segs - 1; i >= 0; i--) {
		struct ntfs_journal_ads_seg *seg = &xt->ads_segs[i];
		u64 vcn, page_lcn;
		u16 cluster_off;
		size_t k;

		err = mft_coords(vol, MREF(seg->mref), &vcn,
				 &cluster_off, &page_lcn);
		if (err)
			return err;
		err = ntfs_log_txn_delete_attr(
			xt->t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			seg->attr_off, seg->attr, seg->attr_len);
		if (err)
			return err;
		for (k = 0; seg->rl[k].length; k++) {
			if (seg->rl[k].lcn < 0)
				continue;
			err = stage_bitmap_range_txn(
				vol, xt->t, (u64)seg->rl[k].lcn,
				seg->rl[k].length, false);
			if (err)
				return err;
		}
	}
	for (i = 0; i < xt->ads_n_segs; i++) {
		struct ntfs_journal_ads_seg *seg = &xt->ads_segs[i];
		bool dup = false;

		if (MREF(seg->mref) == ni->mft_no ||
		    ea_list_names_record(ni, MREF(seg->mref)))
			continue;
		for (j = 0; j < i; j++)
			if (MREF(xt->ads_segs[j].mref) ==
			    MREF(seg->mref))
				dup = true;
		if (dup)
			continue;
		if (!seg->rec)
			return -ENOENT;
		err = stage_one_free_txn(xt->t, vol, MREF(seg->mref),
					 seg->rec, seg->rec_len);
		if (err)
			return err;
	}
	return 0;
}
static int stage_xattr_ads(struct ntfs_journal_xattr *xt,
			   struct ntfs_inode *ni,
			   const struct mft_record *mrec,
			   const struct attr_record *a, u16 ads_off,
			   u64 ads_mft,
			   u64 vcn, u16 cluster_off, u64 page_lcn)
{
	struct ntfs_volume *vol = xt->vol;
	ntfs_log_txn_t *t = xt->t;
	int err;

	if (!xt->ads_present && !a && !xt->ext_staged)
		return -ENOENT;
	if (a && (a->flags & (ATTR_IS_COMPRESSED | ATTR_IS_ENCRYPTED)))
		return -ENOENT;
	if (xt->ads_present) {
		const struct attr_record *old =
			(const struct attr_record *)xt->ads_old;

		if (old->flags & (ATTR_IS_COMPRESSED | ATTR_IS_ENCRYPTED))
			return -ENOENT;
	}
	if (!xt->ads_present) {
		/* Create: stage the final attribute bytes, plus the
		 * clusters a non-resident create allocated. */
		if (!a) {
			/* Not in the base record: it lives in an
			 * extent the extension staging just described
			 * (its bytes ride the Initialize), so there is
			 * nothing more to stage for the record itself —
			 * only the clusters a non-resident ADS holds.
			 * Without the extension staging this is a real
			 * -ENOENT (the ADS is nowhere). */
			u64 mref;

			if (!xt->ext_staged) {
								return -ENOENT;
			}
			if (find_list_mft(ni, AT_DATA, xt->uname,
					  xt->ulen, 0, &mref)) {
								return -ENOENT;
			}
			if (MREF(mref) == ni->mft_no) {
								return -ENOENT;
			}
			return stage_xattr_ads_extent_bitmap(xt, ni, mref);
		}
		/* Round 126, G67: the ADS lives in a record this
		 * transaction just Initialized (a second extension):
		 * its bytes ride the Initialize, and a CreateAttribute
		 * here would insert a duplicate — the replay applies
		 * it, since the record's LSN is the Initialize's,
		 * earlier than this record's. Stage only the $Bitmap
		 * for a non-resident ADS. (Round 133, G75: a
		 * conversion stages Delete+Create for the converted
		 * attribute, not a record replacement, so a created
		 * ADS still needs its CreateAttribute here — it
		 * applies after the conversion pair, against the
		 * post-conversion record.) */
		if (!(xt->ext_staged &&
		      xattr_ads_in_new_extent(xt, ads_mft))) {
			err = stage_create_attr_at(t, vol, MREF(ads_mft), mrec,
						   AT_DATA, xt->uname, xt->ulen,
						   false);
			if (err)
				return err;
		}
		if (a->non_resident) {
			struct runlist_element *new_rl;
			size_t new_count = 0, i;

			new_rl = ntfs_mapping_pairs_decompress(
				vol, a, NULL, &new_count);
			if (IS_ERR(new_rl))
				return PTR_ERR(new_rl);
			for (i = 0; new_rl[i].length; i++) {
				if (new_rl[i].lcn < 0)
					continue;
				err = stage_bitmap_range_txn(
					vol, t, (u64)new_rl[i].lcn,
					new_rl[i].length, true);
				if (err)
					break;
			}
			kvfree(new_rl);
			if (err)
				return err;
		}
		return 0;
	}
	if (!a) {
		/* Remove: delete the begin-time attribute bytes, plus
		 * the clusters it held. */
		size_t i;

		if (xt->ext_staged) {
			/* The ADS moved to an extent (a replace whose
			 * resize moved it): the extension staging
			 * already staged its Delete from the begin-time
			 * record, and the Initialize carries its new
			 * bytes. Only the $Bitmap delta remains: free
			 * the old clusters, set the new ones. A true
			 * removal has no list entry, so it falls
			 * through to the Delete staging below. */
			u64 mref;

			if (!find_list_mft(ni, AT_DATA, xt->uname,
					   xt->ulen, 0, &mref) &&
			    MREF(mref) != ni->mft_no) {
				if (xt->old_rl) {
					for (i = 0; xt->old_rl[i].length;
					     i++) {
						if (xt->old_rl[i].lcn < 0)
							continue;
						err = stage_bitmap_range_txn(
							vol, t,
							(u64)xt->old_rl[i].lcn,
							xt->old_rl[i].length,
							false);
						if (err)
							return err;
					}
				}
				return stage_xattr_ads_extent_bitmap(xt, ni,
								     mref);
			}
		}
		/* Round 133, G75: a removal never crowds the record,
		 * so a conversion in a remove op is not a live shape
		 * — fail closed rather than stage a Delete at a
		 * begin-time offset the conversion shifted. */
		if (xt->conv_staged)
			return -ENOENT;
		/* Round 246, phase 3: a multi-segment ADS stages
		 * every segment's Delete + ClearBits and the
		 * emptied records' Deallocate, from the begin
		 * segment snapshots. */
		if (xt->ads_seg_count > 1)
			return stage_xattr_ads_remove_segs(xt, ni);
		err = ntfs_log_txn_delete_attr(
			t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			xt->ads_attr_off, xt->ads_old,
			xt->ads_old_len);
		if (err)
			return err;
		if (xt->old_rl) {
			for (i = 0; xt->old_rl[i].length; i++) {
				if (xt->old_rl[i].lcn < 0)
					continue;
				err = stage_bitmap_range_txn(
					vol, t, (u64)xt->old_rl[i].lcn,
					xt->old_rl[i].length, false);
				if (err)
					return err;
			}
		}
		/* Round 248: the removal emptied the extent record
		 * that held the ADS (the live list no longer names
		 * it; under a collapse there is no list) and the
		 * live path freed it — stage the Deallocate +
		 * $MFT:$BITMAP ClearBits from the begin whole-record
		 * snapshot, Deletes before Deallocate as in the
		 * multi-segment staging above. Without the snapshot
		 * abort rather than commit a partial description;
		 * the force-write is the net. */
		if (MREF(xt->ads_mft) != ni->mft_no &&
		    !ea_list_names_record(ni, MREF(xt->ads_mft))) {
			if (!xt->ads_rec_old)
				return -ENOENT;
			err = stage_one_free_txn(t, vol,
				MREF(xt->ads_mft), xt->ads_rec_old,
				xt->ads_rec_old_len);
			if (err)
				return err;
		}
		return 0;
	}
	/* Present both times. Round 126, G67: a move between
	 * records aborts — the offset check below is not enough
	 * on its own (an extent move can land at the same offset
	 * by coincidence), and the extension staging already
	 * staged the Delete from the begin-time record. The
	 * create case above stages nothing for a moved ADS; a
	 * replace that moved one aborts here, fail closed. */
	if (MREF(ads_mft) != MREF(xt->ads_mft))
		return -ENOENT;
	/* Round 246, phase 3: a multi-segment ADS update is not
	 * describable from the first segment's snapshot (a resize
	 * can rewrite continuation segments and the list) — fail
	 * closed to the op-end force-write rather than commit a
	 * partial description, the removal leak's sibling. */
	if (xt->ads_seg_count > 1)
		return -ENOENT;
	if (!((const struct attr_record *)xt->ads_old)->non_resident &&
	    !a->non_resident) {
		/* Resident -> resident: one UpdateResidentValue for
		 * the whole value, any length. The attribute must
		 * still sit where begin found it; a move aborts.
		 * Round 133, G75: the conversion's Delete+Create
		 * shifted the ADS (its live offset differs from its
		 * begin offset), so the offset check is gated on no
		 * conversion having been staged — the value update
		 * itself uses the live offset, which is correct for
		 * both redo and undo (the ADS stage's undo runs
		 * before the conversion undos, while the record is
		 * still post-conversion). */
		const struct attr_record *old =
			(const struct attr_record *)xt->ads_old;
		u16 old_voff =
			le16_to_cpu(old->data.resident.value_offset);
		u16 new_voff =
			le16_to_cpu(a->data.resident.value_offset);
		u16 old_vlen =
			le16_to_cpu(old->data.resident.value_length);
		u16 new_vlen =
			le16_to_cpu(a->data.resident.value_length);

		if ((!xt->conv_staged && ads_off != xt->ads_attr_off) ||
		    new_voff != old_voff)
			return -ENOENT;
		return ntfs_log_txn_update_resident(
			t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			ads_off, new_voff,
			(const u8 *)a + new_voff, new_vlen,
			(const u8 *)old + old_voff, old_vlen);
	}
	if (!((const struct attr_record *)xt->ads_old)->non_resident ||
	    !a->non_resident) {
		/* Flipped resident/non-resident either way: delete
		 * the old attribute and create the new one, plus the
		 * bitmap delta (set for a new non-resident, clear
		 * for a freed one). Round 133, G75: the conversion's
		 * Delete+Create shifted the ADS, so the Delete uses
		 * the live offset when a conversion was staged (the
		 * redo runs against the post-conversion record, and
		 * the undo composes through the conversion undos —
		 * the pair is offset-preserving in the net); the
		 * Create already uses the live offset. */
		const struct attr_record *old =
			(const struct attr_record *)xt->ads_old;
		size_t i;

		err = ntfs_log_txn_delete_attr(
			t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			xt->conv_staged ? ads_off : xt->ads_attr_off,
			xt->ads_old, xt->ads_old_len);
		if (err)
			return err;
		err = stage_create_attr_at(t, vol, MREF(ads_mft), mrec,
					 AT_DATA, xt->uname, xt->ulen,
					 false);
		if (err)
			return err;
		if (old->non_resident) {
			for (i = 0; xt->old_rl[i].length; i++) {
				if (xt->old_rl[i].lcn < 0)
					continue;
				err = stage_bitmap_range_txn(
					vol, t, (u64)xt->old_rl[i].lcn,
					xt->old_rl[i].length, false);
				if (err)
					return err;
			}
		} else {
			struct runlist_element *new_rl;
			size_t new_count = 0;

			new_rl = ntfs_mapping_pairs_decompress(
				vol, a, NULL, &new_count);
			if (IS_ERR(new_rl))
				return PTR_ERR(new_rl);
			for (i = 0; new_rl[i].length; i++) {
				if (new_rl[i].lcn < 0)
					continue;
				err = stage_bitmap_range_txn(
					vol, t, (u64)new_rl[i].lcn,
					new_rl[i].length, true);
				if (err)
					break;
			}
			kvfree(new_rl);
			if (err)
				return err;
		}
		return 0;
	}
	/* Non-resident -> non-resident: sizes + mapping pairs +
	 * bitmap delta, the truncate machinery, named. */
	{
		struct mft_attr_snapshot new_snap;
		struct runlist_element *new_rl = NULL;
		struct lcn_range *freed = NULL, *allocd = NULL;
		size_t new_count = 0, i;

		/* Round 133, G75: the conversion's Delete+Create
		 * shifted the ADS, so the offset check is gated on
		 * no conversion having been staged — the pairs/sizes
		 * updates use the live offset, which is correct for
		 * both redo and undo (the ADS stage's undo runs
		 * before the conversion undos, while the record is
		 * still post-conversion). */
		if (!xt->conv_staged && ads_off != xt->ads_attr_off)
			return -ENOENT;
		err = snapshot_mft_attr(mrec, AT_DATA, xt->uname,
					xt->ulen, (u64)-1, &new_snap);
		if (err) {
			return err;
		}
		new_rl = ntfs_mapping_pairs_decompress(vol, a, NULL,
						       &new_count);
		if (IS_ERR(new_rl)) {
			err = PTR_ERR(new_rl);
			new_rl = NULL;
			goto out_free;
		}
		/* The mapping pairs first (redo order is extend the runs,
		 * then the sizes that name them), then the sizes — the
		 * truncate class stages the same way, through the dedicated
		 * mapping-pairs op, not a raw UpdateResidentValue on the
		 * pairs bytes: the replay validates the pairs against the
		 * sizes, and a raw value update leaves them disagreeing.
		 * A header change (flags, name or pairs offset moved) is
		 * not describable here; abort to unjournaled rather than
		 * log a half-described attribute. */
		if (new_snap.flags != xt->ads_snap.flags ||
		    new_snap.name_off != xt->ads_snap.name_off ||
		    new_snap.pairs_off != xt->ads_snap.pairs_off) {
			err = -ENOENT;
			goto out_free;
		}
		if (new_snap.pairs_len != xt->ads_snap.pairs_len ||
		    memcmp(new_snap.pairs, xt->ads_snap.pairs,
			   new_snap.pairs_len)) {
			err = ntfs_log_txn_update_mapping_pairs(
				t, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				ads_off, new_snap.pairs_off,
				new_snap.flags, new_snap.name_off,
				new_snap.pairs, new_snap.pairs_len,
				xt->ads_snap.flags,
				xt->ads_snap.name_off,
				xt->ads_snap.pairs_off,
				xt->ads_snap.pairs,
				xt->ads_snap.pairs_len);
			if (err)
				goto out_free;
		}
		if (new_snap.alloc != xt->ads_snap.alloc ||
		    new_snap.valid != xt->ads_snap.valid ||
		    new_snap.data != xt->ads_snap.data ||
		    new_snap.total != xt->ads_snap.total) {
			err = ntfs_log_txn_set_attr_sizes(
				t, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				ads_off, new_snap.alloc, new_snap.valid,
				new_snap.data, new_snap.total,
				xt->ads_snap.alloc, xt->ads_snap.valid,
				xt->ads_snap.data, xt->ads_snap.total);
			if (err)
				goto out_free;
		}
		/* Round 153: the first decompress above (same call, same
		 * attribute) is only a validity probe — its runlist is
		 * never used — so free it before re-decompressing, or
		 * the first 4 KiB runlist leaks on every call. */
		kvfree(new_rl);
		new_rl = ntfs_mapping_pairs_decompress(vol, a, NULL,
						       &new_count);
		if (IS_ERR(new_rl)) {
			err = PTR_ERR(new_rl);
			new_rl = NULL;
			goto out_free;
		}
		freed = kmalloc_array(xt->old_count + new_count,
				      sizeof(*freed), GFP_KERNEL);
		allocd = kmalloc_array(xt->old_count + new_count,
				       sizeof(*allocd), GFP_KERNEL);
		if (!freed || !allocd) {
			err = -ENOMEM;
			goto out_free;
		}
		/* lcn_ranges_sub returns the range COUNT (>= 0) or
		 * -ENOSPC: a positive count is success, not an error
		 * (the truncate class stages the same way). */
		{
			int n_freed, n_allocd;

			n_freed = lcn_ranges_sub(xt->old_rl, new_rl, freed,
						 xt->old_count + new_count);
			n_allocd = lcn_ranges_sub(new_rl, xt->old_rl, allocd,
						  xt->old_count + new_count);
			if (n_freed < 0 || n_allocd < 0) {
				err = -ENOSPC;
				goto out_free;
			}
			for (i = 0; i < (size_t)n_freed && !err; i++)
				err = stage_bitmap_range_txn(vol, t,
							       freed[i].lcn,
							       freed[i].len,
						       false);
			for (i = 0; i < (size_t)n_allocd && !err; i++)
				err = stage_bitmap_range_txn(vol, t,
							       allocd[i].lcn,
							       allocd[i].len,
						       true);
			if (err)
				goto out_free;
		}
	out_free:
		kfree(new_snap.pairs);
		kvfree(new_rl);
		kfree(freed);
		kfree(allocd);
		return err;
	}
}

/*
 * Stage the $ATTRIBUTE_LIST value update for a file that already had
 * a list at begin (round 111, G58): the op added or removed one
 * attribute, so the list value changed by one entry. Without this
 * record the replayed attributes are unreachable — the CreateAttr
 * redos apply, but the list still lacks the new entry and lookup
 * through the list misses them (probe_r111a: a10/a11 survive as
 * record bytes but getxattr returns -ENOATTR after replay).
 *
 * Resident list: one UpdateResidentValue (old = begin-time list,
 * new = live list) at the list attribute's offset in the base
 * record. Non-resident list: one UpdateNonresidentValue with a
 * real undo, over the clusters the value spans (the G40b pattern:
 * open the attribute in the writer, new = live bytes, old =
 * begin-time bytes). Aborts (D7, -ENOENT) if either length exceeds
 * 0xffff or the non-resident value grew into clusters the attribute
 * does not already have allocated — new clusters would need SetBits
 * plus mapping-pairs staging this class does not do (pairs unchanged
 * is the allocated-size check: runs only grow by appending, so a
 * value that fits the existing allocation needs no new clusters).
 * The update covers max(old, new) clusters so the undo's old bytes
 * are fully within the staged range on a shrink.
 *
 * The non-resident branch also stages the list attribute header's
 * data_size / initialized_size (one same-length 16-byte
 * UpdateResidentValue at data.non_resident.data_size, 0x30, in the
 * base record): the value update does not touch the header, so
 * without it the replayed list's header stays short, the loader
 * reads a truncated, shifted value, and load_attribute_list()
 * rejects it as corrupt (probe measured ntfsck exit 4, "Corrupt
 * attribute list, mft = 32"; G40b carries the header in its
 * whole-record replacement instead — this class stages no record
 * replacement, so the header goes here). Same-length, so it shifts
 * nothing and is order-free against the ADS stage.
 *
 * Ordering (load-bearing, measured from the replay's offset trust):
 * the list sits before the ADS in the record (type 0x20 < 0x80), so
 * a GROWN list must be staged BEFORE the ADS CreateAttr (the
 * Create's live offset is valid only against the post-update
 * layout), and a SHRUNK list must be staged AFTER the ADS
 * DeleteAttr (the Delete's begin-time offset is valid only against
 * the pre-update layout). The caller selects by staging this
 * before or after the attribute stage. The $SI stage is order-free
 * (same-length, and $SI precedes the list). Returns 0 (staged, or
 * no change) or -errno (abort the transaction).
 */
static int stage_xattr_list_update(struct ntfs_volume *vol,
				   ntfs_log_txn_t *t,
				   struct ntfs_inode *ni,
				   const struct mft_record *mrec,
				   u64 vcn, u16 cluster_off, u64 page_lcn,
				   const u8 *old_list, u32 old_len)
{
	const u8 *new_list = ni->attr_list;
	u32 new_len = ni->attr_list_size;
	const struct attr_record *la;
	u16 la_off = 0;
	int err;

	if (!new_list || !old_list)
		return -ENOENT;
	if (new_len == old_len &&
	    !memcmp(new_list, old_list, new_len))
		return 0;
	if (new_len > 0xffff || old_len > 0xffff)
		return -ENOENT;
	/* The $ATTRIBUTE_LIST attribute itself always lives in the
	 * base record. */
	la = find_attr(mrec, AT_ATTRIBUTE_LIST, NULL, 0, &la_off);
	if (!la)
		return -ENOENT;
	if (!la->non_resident) {
		u16 voff =
			le16_to_cpu(la->data.resident.value_offset);

		return ntfs_log_txn_update_resident(
			t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			la_off, voff,
			new_list, (u16)new_len,
			old_list, (u16)old_len);
	}
	{
		u32 cs = vol->cluster_size;
		u64 alloc = le64_to_cpu(
			la->data.non_resident.allocated_size);
		u32 alloc_ncl = (u32)((alloc + cs - 1) / cs);
		u32 old_ncl = (old_len + cs - 1) / cs;
		u32 new_ncl = (new_len + cs - 1) / cs;
		u32 ncl = old_ncl > new_ncl ? old_ncl : new_ncl;
		u32 attr_id = 0;
		struct runlist_element *rl;
		size_t count = 0;
		u64 *page_lcns;
		u32 i, n;

		if (!alloc_ncl || new_ncl > alloc_ncl)
			return -ENOENT;
		err = ntfs_log_writer_open_attr(
			vol->log_writer, AT_ATTRIBUTE_LIST,
			ni->mft_no,
			le16_to_cpu(mrec->sequence_number),
			NULL, 0, &attr_id);
		if (err)
			return -ENOENT;
		rl = ntfs_mapping_pairs_decompress(vol, la, NULL,
						   &count);
		if (IS_ERR(rl))
			return PTR_ERR(rl);
		page_lcns = kmalloc_array(ncl, sizeof(u64),
					  GFP_KERNEL);
		if (!page_lcns) {
			kvfree(rl);
			return -ENOMEM;
		}
		n = 0;
		for (i = 0; rl[i].length && n < ncl; i++) {
			u32 j;

			if (rl[i].lcn < 0)
				continue;
			for (j = 0; j < rl[i].length && n < ncl; j++)
				page_lcns[n++] = (u64)rl[i].lcn + j;
		}
		kvfree(rl);
		if (n < ncl) {
			kfree(page_lcns);
			return -ENOENT;
		}
		err = ntfs_log_txn_update_nonresident_undo(
			t, attr_id, 0, 0, page_lcns, (u16)ncl, 0, 0,
			new_list, (u16)new_len,
			old_list, (u16)old_len);
		kfree(page_lcns);
		if (err)
			return err;
		/* The header's data_size / initialized_size: the
		 * value update leaves them short. Same-length
		 * 16-byte UpdateResidentValue, order-free. */
		{
			__le64 new_hdr[2], old_hdr[2];

			new_hdr[0] = cpu_to_le64(new_len);
			new_hdr[1] = cpu_to_le64(new_len);
			old_hdr[0] = cpu_to_le64(old_len);
			old_hdr[1] = cpu_to_le64(old_len);
			return ntfs_log_txn_update_resident(
				t, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				la_off,
				offsetof(struct attr_record,
					 data.non_resident.data_size),
				new_hdr, sizeof(new_hdr),
				old_hdr, sizeof(old_hdr));
		}
	}
}

/*
 * Stage the parent's $FILE_NAME update for an xattr op: one
 * UpdateFileNameRoot per $FILE_NAME in the file's record (hard links
 * update every parent), mirroring stage_setattr_filename. The xattr
 * op changes no sizes, so the old sizes are the current ones; the
 * times come from the $SI snapshots — old at begin, new now — the
 * same in-memory rule as the $SI record itself, never from the
 * entry, which lags behind the log (round 73, sweep C12); the old
 * flags come from the begin snapshot's last four bytes. Round 103
 * (G37): without this the xattr transaction stages its $SI ctime
 * bump with no $FILE_NAME record, so after replay the $SI times
 * and the parent entry disagree and a loser-undo has no
 * $FILE_NAME payload at all.
 */
static int stage_xattr_filename(struct ntfs_journal_xattr *xt,
				struct ntfs_inode *ni,
				const struct mft_record *mrec)
{
	u64 fn_alloc, fn_data;
	u32 flags_old, flags_new;
	u8 si_new[36];
	u16 off = le16_to_cpu(mrec->attrs_offset);
	u32 used = le32_to_cpu(mrec->bytes_in_use);
	int err = 0;

	if (S_ISDIR(VFS_I(ni)->i_mode)) {
		fn_alloc = 0;
		fn_data = 0;
	} else {
		unsigned long flags;

		read_lock_irqsave(&ni->size_lock, flags);
		if (NInoSparse(ni) || NInoCompressed(ni))
			fn_alloc = ni->itype.compressed.size;
		else
			fn_alloc = ni->allocated_size;
		fn_data = ni->data_size;
		read_unlock_irqrestore(&ni->size_lock, flags);
	}
	memcpy(&flags_old, xt->si_old + 32, sizeof(flags_old));
	flags_old = le32_to_cpu(flags_old);
	flags_new = le32_to_cpu(ni->flags);
	/* Round 73 (sweep C12): the dup's times come from the $SI
	 * snapshots — old at begin, new now — the same in-memory
	 * rule as the $SI record itself, never from the entry. */
	si_build(VFS_I(ni), ni, si_new);
	while (off + 8 <= used) {
		const struct attr_record *at =
			(const struct attr_record *)((const u8 *)mrec + off);
		u32 len;

		if (at->type == AT_END)
			break;
		len = le32_to_cpu(at->length);
		if (len < 8 || off + len > used)
			return -EINVAL;
		if (at->type == AT_FILE_NAME) {
			err = stage_filename_dup(xt->vol, xt->t, ni, at,
						 fn_alloc, fn_data,
						 flags_old,
						 fn_alloc, fn_data,
						 flags_new, xt->si_old, si_new,
						 NULL);
			if (err)
				return err;
		}
		off += len;
	}
	/* Round 113 (G59): $FILE_NAME attributes in extent records. */
	return stage_filename_dup_extents(xt->vol, xt->t, ni,
					  fn_alloc, fn_data, flags_old,
					  fn_alloc, fn_data, flags_new,
					  xt->si_old, si_new);
}

/*
 * Round 111, G58: stage the ADS for a file that already had a list
 * at begin. Resolves the ADS's record through the live list (base
 * or an extent) for a create/update, or against the begin-time
 * record for a removal. A list entry that exists but whose
 * attribute is not in the record is a real inconsistency, never a
 * removal. Returns 0 or -errno (abort).
 */
static int stage_xattr_ads_listed(struct ntfs_journal_xattr *xt,
				  struct ntfs_inode *ni,
				  const struct mft_record *mrec,
				  u64 vcn, u16 cluster_off, u64 page_lcn)
{
	struct ntfs_volume *vol = xt->vol;
	u64 mref;
	int err;

	if (!find_list_mft(ni, AT_DATA, xt->uname, xt->ulen, 0, &mref)) {
		/* ADS present in the live list. */
		if (MREF(mref) == ni->mft_no) {
			const struct attr_record *a;
			u16 ads_off = 0;

			a = find_attr(mrec, AT_DATA, xt->uname, xt->ulen,
				      &ads_off);
			if (!a)
				return -ENOENT;
			return stage_xattr_ads(xt, ni, mrec, a, ads_off,
					       mref, vcn, cluster_off,
					       page_lcn);
		} else {
			struct ntfs_inode *ext_ni = NULL;
			struct mft_record *em;
			const struct attr_record *a;
			u16 ads_off = 0;
			u64 evcn, epage_lcn;
			u16 ecluster_off;

			em = map_extent_mft_record(ni, mref, &ext_ni);
			if (IS_ERR(em))
				return PTR_ERR(em);
			err = mft_coords(vol, MREF(mref), &evcn,
					 &ecluster_off, &epage_lcn);
			if (err) {
				unmap_extent_mft_record(ext_ni);
				return err;
			}
			a = find_attr(em, AT_DATA, xt->uname, xt->ulen,
				      &ads_off);
			if (!a) {
				unmap_extent_mft_record(ext_ni);
				return -ENOENT;
			}
			err = stage_xattr_ads(xt, ni, em, a, ads_off,
					      mref, evcn, ecluster_off,
					      epage_lcn);
			unmap_extent_mft_record(ext_ni);
			return err;
		}
	}
	/* ADS absent from the live list. */
	if (!xt->ads_present)
		return -ENOENT;
	/* A removal: stage against the begin-time record from
	 * the begin snapshots, mapping nothing. Round 246,
	 * phase 3 did this for a multi-segment removal; round
	 * 248 extends it to a single-segment ADS in an extent:
	 * when the ADS was the extent's sole attribute the
	 * live path has already freed the record and bumped
	 * its sequence number, so mapping it here hit the
	 * stale-extent ntfs_error, set the filesystem
	 * read-only, and aborted staging — every later op
	 * then failed -EROFS. The remove staging reads only
	 * the snapshots and the record coordinates. */
	if (xt->ads_seg_count > 1 ||
	    MREF(xt->ads_mft) == ni->mft_no) {
		return stage_xattr_ads(xt, ni, mrec, NULL, 0,
				       xt->ads_mft, vcn, cluster_off,
				       page_lcn);
	} else {
		u64 evcn, epage_lcn;
		u16 ecluster_off;

		err = mft_coords(vol, MREF(xt->ads_mft), &evcn,
				 &ecluster_off, &epage_lcn);
		if (err)
			return err;
		return stage_xattr_ads(xt, ni, mrec, NULL, 0,
				       xt->ads_mft, evcn, ecluster_off,
				       epage_lcn);
	}
}

int ntfs_journal_xattr_finish(struct ntfs_journal_xattr *xt,
			      struct ntfs_inode *ni,
			      const struct mft_record *mrec,
			      bool *aborted_out)
{
	struct ntfs_volume *vol = xt->vol;
	ntfs_log_txn_t *t = xt->t;
	u64 vcn, page_lcn;
	u16 cluster_off;
	const struct attr_record *a;
	u16 ads_off = 0;
	int err;

	if (aborted_out)
		*aborted_out = false;

	err = mft_coords(vol, ni->mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (err)
		goto out_abort;

	/* Round 107, G42: the $MFT extension first — the extent
	 * Initialize and the base record's whole-record replacement
	 * (Deallocate + Initialize, round 131, G73) — before the
	 * $SI/ADS/$FILE_NAME stages, whose offsets were computed
	 * against the with-list record. The base Initialize
	 * establishes that record, so the later stages' live
	 * offsets are valid against it. The extension staging is
	 * a no-op when the op created no list. */
	err = stage_xattr_mft_extension(xt, ni, mrec);
	ntfs_test_xattr_mft_ext_err = err;
	if (err)
		goto out_abort;

	/* Round 133, G75: the record transformation for a
	 * resident->non-resident attribute conversion in this op
	 * (Delete+Create for the converted attribute, plus a
	 * pre-commit flush of the converted $SD's value clusters)
	 * — before the $SI/ADS/$FILE_NAME stages, whose offsets
	 * were computed against the post-conversion layout. The
	 * $Bitmap SetBits for the new clusters follow
	 * (stage_xattr_converted_attr_clusters, below). */
	err = stage_xattr_converted_attr_records(xt, ni, mrec);
	if (err)
		goto out_abort;

	/* Round 107, G42: the volume-$Bitmap SetBits for clusters
	 * an attribute gained by becoming non-resident in this op
	 * (the $SD's cluster — the conversion happens when the
	 * record crowds, one op before the extension, so it runs
	 * for every xattr transaction, not just the extension
	 * one). Bitmap-only staging: order against the record
	 * stages does not matter. */
	err = stage_xattr_converted_attr_clusters(xt, ni, mrec);
	if (err)
		goto out_abort;

	/* $SI first: the setxattr success path only bumps ctime. */
	err = stage_si_36(vol, t, xt->si_old, xt->si_attr_off,
			  xt->si_value_off, ni, mrec,
			  vcn, cluster_off, page_lcn);
	if (err)
		goto out_abort;
	/* Round 111, G58: when the file already had a list at
	 * begin and the list GREW (a create), the list-value update
	 * goes BEFORE the ADS CreateAttr — the Create's live offset
	 * is valid only against the post-update layout (the list
	 * sits before the ADS, type 0x20 < 0x80). A shrunk list
	 * goes AFTER the ADS DeleteAttr (below). */
	if (xt->had_list && ni->attr_list &&
	    ni->attr_list_size > xt->list_old_len) {
		err = stage_xattr_list_update(vol, t, ni, mrec,
					      vcn, cluster_off, page_lcn,
					      xt->list_old,
					      xt->list_old_len);
		if (err)
			goto out_abort;
	}
	if (xt->had_list) {
		err = stage_xattr_ads_listed(xt, ni, mrec,
					     vcn, cluster_off, page_lcn);
	} else {
		a = find_attr(mrec, AT_DATA, xt->uname, xt->ulen,
			      &ads_off);
		err = stage_xattr_ads(xt, ni, mrec, a, ads_off,
				      (u64)ni->mft_no,
				      vcn, cluster_off, page_lcn);
	}
	if (err)
		goto out_abort;
	/* Round 245, split-pair removal phase 2: the removal
	 * collapsed the list (had one at begin, none now — the
	 * live path deleted the $ATTRIBUTE_LIST itself). Stage
	 * its Delete after the ADS Delete, from the begin
	 * snapshot; attr_list_size is stale after a collapse, so
	 * this is checked before the shrink branch and never
	 * inferred from sizes. */
	if (xt->had_list && !ni->attr_list) {
		err = stage_list_collapse(vol, t, ni, mrec,
					  vcn, cluster_off, page_lcn,
					  &xt->list_snap,
					  xt->list_old,
					  xt->list_old_len);
		if (err)
			goto out_abort;
	/* Round 111, G58: a SHRUNK list (a removal) goes AFTER the
	 * ADS DeleteAttr — the Delete's begin-time offset is valid
	 * only against the pre-update layout. A same-size change
	 * goes after too. */
	} else if (xt->had_list &&
	    (ni->attr_list_size < xt->list_old_len ||
	     (ni->attr_list_size == xt->list_old_len &&
	      memcmp(ni->attr_list, xt->list_old,
		     ni->attr_list_size) != 0))) {
		err = stage_xattr_list_update(vol, t, ni, mrec,
					      vcn, cluster_off, page_lcn,
					      xt->list_old,
					      xt->list_old_len);
		if (err)
			goto out_abort;
	}
	/* The parent's $FILE_NAME last, the setattr class's order:
	 * the ctime bump moves $SI times, so the entry's times move
	 * with them (round 103, G37). */
	err = stage_xattr_filename(xt, ni, mrec);
	if (err)
		goto out_abort;
	if (ntfs_log_txn_is_empty(t))
		goto out_abort;
	return ntfs_journal_xattr_commit(xt, ni);

out_abort:
	if (aborted_out)
		*aborted_out = true;
	ntfs_journal_xattr_abort(xt);
	return 0;
}

/* ---- EA (Phase 3, eighth class) -----------------------------------------
 *
 * One transaction per VFS xattr-handler set on the $EA path. The
 * carrier snapshots, at begin, the $SI 36 bytes (from in-memory
 * state, the setattr form) and whole-record copies of
 * $EA_INFORMATION and $EA plus their offsets and presence. At
 * stage it compares the live record against that snapshot and
 * logs the pair's net effect. The resident values are staged
 * whole, any length — the replay's length-change path, proven by
 * the xattr class.
 *
 * The stage runs under the file's mrec_lock (ea.c holds it around
 * the finish call), so the record cannot move under it. The commit
 * stamps MR_LSN into the file's record only.
 */

struct ntfs_journal_ea {
	struct ntfs_volume *vol;
	ntfs_log_txn_t *t;
	u8 si_old[36];
	u16 si_attr_off;
	u16 si_value_off;
	bool ea_info_present;
	u16 ea_info_attr_off;
	u8 *ea_info_old;	/* kmalloc'd copy of the attribute record */
	u32 ea_info_old_len;
	bool ea_present;
	u16 ea_attr_off;
	u8 *ea_old;		/* kmalloc'd copy of the attribute record */
	u32 ea_old_len;
	/* Round 220, 134(c): the begin-time snapshot of an
	 * already-non-resident $EA. ea_snap: its sizes and mapping
	 * pairs (snapshot_mft_attr). ea_old_rl/ea_old_count: its
	 * decompressed begin-time runlist (ntfs_mapping_pairs_
	 * decompress, kvfree'd — the xattr class's shape).
	 * ea_info_mft: the record holding $EA_INFORMATION at begin
	 * (full mref), or 0 when the pair was absent — the pair
	 * may be split, so ea_mft alone no longer names both
	 * halves. All zeroed by the begin's explicit init. */
	struct mft_attr_snapshot ea_snap;
	struct runlist_element *ea_old_rl;
	size_t ea_old_count;
	u64 ea_info_mft;
	/* Round 111, G58: the file already had a list at begin.
	 * had_list: ni->attr_list was non-NULL at begin.
	 * list_old/list_old_len: a copy of the begin-time list
	 * bytes. ea_mft: the record holding the $EA at begin (base
	 * or an extent, full mref), or 0 when the pair was absent
	 * — a half-pair at begin means no transaction; a split
	 * pair is now describable (round 220), with the other
	 * half in ea_info_mft. All zeroed by the begin's explicit
	 * init. */
	bool had_list;
	u8 *list_old;
	u32 list_old_len;
	u64 ea_mft;
	/* Round 115, G61: the $MFT-extension staging state, the
	 * xattr class's shapes (round 107, G42). rec_old/
	 * rec_old_len: a copy of the base record's used bytes at
	 * begin, the Deallocate undo's payload. mft_data_alloc/
	 * mft_data_size/mft_bmp_alloc/mft_bmp_size/mft_list_len:
	 * $MFT's begin scalars, the growth check's begin side —
	 * the data_size fields hold the VFS i_size (see the begin
	 * snapshot), not ni->data_size. mft_ext_nstaged: the count
	 * of extension records this transaction staged, the
	 * abort's flag net. ext_staged: the extension staging ran
	 * — the pair stage then skips both halves (they ride the
	 * Initializes). All zeroed by the begin's explicit init. */
	u8 *rec_old;
	u32 rec_old_len;
	s64 mft_data_alloc, mft_data_size;
	s64 mft_bmp_alloc, mft_bmp_size;
	u32 mft_list_len;
	u32 mft_ext_nstaged;
	bool ext_staged;
	/* Round 229, 134(a) phase 2 (S2): the begin-time snapshots of
	 * all $MFT $DATA and $BITMAP segments
	 * (snapshot_mft_attr_segs), the pairs staging's begin side —
	 * phase 1's segment-0 snapshot generalized to every
	 * segment. mft_sizes_staged as before (the commit stamps
	 * record 0's MR_LSN when the $DATA sizes record was staged,
	 * which S2 also does). All zeroed by the begin's explicit
	 * init. */
	struct mft_attr_snapshot mft_snap_data[NTFS_JOURNAL_MAX_MFT_SEGS];
	int mft_n_data;
	struct mft_attr_snapshot mft_snap_bmp[NTFS_JOURNAL_MAX_MFT_SEGS];
	int mft_n_bmp;
	bool mft_sizes_staged;
	/* Round 230, 134(a) phase 3 (S3): the begin-time snapshot of
	 * $MFT's $ATTRIBUTE_LIST (snapshot_mft_list) plus record 0's
	 * $FILE_NAME/$BITMAP bytes (snapshot_mft_rec0_attr) — the
	 * list conversion/growth and repack eviction staging's begin
	 * side, mirroring the create class's begin (which snapshots
	 * the same three). The repack eviction's Delete undo payloads
	 * need the pre-move bytes (instance included); the list
	 * staging needs the begin list bytes, sizes/pairs and
	 * conversion undo. All zeroed by the begin's explicit init;
	 * freed in ea_free_snapshot. */
	struct mft_list_snapshot mft_snap_list;
	u8 *mft_snap_fn_attr;
	u32 mft_snap_fn_attr_len;
	u8 *mft_snap_bmp_attr;
	u32 mft_snap_bmp_attr_len;
	/* Round 244, split-pair removal phase 1 (design
	 * docs/R240-SPLIT-PAIR-REMOVAL-DESIGN.md §4.1): whole
	 * used bytes of each record holding a pair half at
	 * begin, when the pair is split — the Deallocate undo
	 * payload for a pair record the removal empties. NULL
	 * when that half sits in the base record (rec_old
	 * covers it; the base is never deallocated here) or
	 * the pair is not split. All zeroed by the begin's
	 * explicit init; freed in ea_free_snapshot. */
	u8 *ea_info_rec_old;
	u32 ea_info_rec_old_len;
	u8 *ea_rec_old;
	u32 ea_rec_old_len;
	/* Round 245, split-pair removal phase 2: the begin
	 * snapshot of the $ATTRIBUTE_LIST attribute itself
	 * (header bytes, offset, runlist when non-resident),
	 * the collapse staging's begin side — the xattr
	 * carrier's shape. Absent (attr NULL) when the
	 * snapshot could not be taken; a collapse then
	 * aborts as before. Zeroed by the begin's explicit
	 * init; freed in ea_free_snapshot. */
	struct ntfs_journal_list_snap list_snap;
};

static void ea_free_snapshot(struct ntfs_journal_ea *et)
{
	kfree(et->ea_info_old);
	et->ea_info_old = NULL;
	kfree(et->ea_old);
	et->ea_old = NULL;
	/* Round 220, 134(c): the non-resident $EA begin snapshot. */
	kfree(et->ea_snap.pairs);
	et->ea_snap.pairs = NULL;
	kvfree(et->ea_old_rl);
	et->ea_old_rl = NULL;
	et->ea_old_count = 0;
	kfree(et->list_old);
	et->list_old = NULL;
	et->list_old_len = 0;
	kfree(et->rec_old);
	et->rec_old = NULL;
	et->rec_old_len = 0;
	/* Round 229, 134(a) phase 2 (S2): the $MFT $DATA/$BITMAP
	 * segment begin snapshots. */
	{
		int i;

		for (i = 0; i < NTFS_JOURNAL_MAX_MFT_SEGS; i++) {
			free_snapshot(&et->mft_snap_data[i]);
			free_snapshot(&et->mft_snap_bmp[i]);
		}
	}
	/* Round 230, 134(a) phase 3 (S3): the $MFT $ATTRIBUTE_LIST
	 * begin snapshot (mirror free_mft_snapshots for the list
	 * parts) plus record 0's $FILE_NAME/$BITMAP bytes. Safe on
	 * a zeroed/partial snapshot: snapshot_mft_list memsets the
	 * struct itself and frees val/attr on its own error paths,
	 * and snapshot_mft_rec0_attr leaves the pointer NULL when
	 * the attribute is absent. */
	{
		int i;

		for (i = 0; i < et->mft_snap_list.n_segs; i++)
			free_snapshot(&et->mft_snap_list.segs[i]);
		et->mft_snap_list.n_segs = 0;
		kfree(et->mft_snap_list.val);
		et->mft_snap_list.val = NULL;
		et->mft_snap_list.val_len = 0;
		kfree(et->mft_snap_list.attr);
		et->mft_snap_list.attr = NULL;
		kfree(et->mft_snap_list.grown_attr);
		et->mft_snap_list.grown_attr = NULL;
		et->mft_snap_list.grown_attr_len = 0;
		et->mft_snap_list.present = false;
	}
	kfree(et->mft_snap_fn_attr);
	et->mft_snap_fn_attr = NULL;
	et->mft_snap_fn_attr_len = 0;
	kfree(et->mft_snap_bmp_attr);
	et->mft_snap_bmp_attr = NULL;
	et->mft_snap_bmp_attr_len = 0;
	/* Round 244, split-pair removal phase 1: the pair
	 * records' whole-byte begin snapshots. */
	kfree(et->ea_info_rec_old);
	et->ea_info_rec_old = NULL;
	et->ea_info_rec_old_len = 0;
	kfree(et->ea_rec_old);
	et->ea_rec_old = NULL;
	et->ea_rec_old_len = 0;
	free_list_snap(&et->list_snap);
}

/*
 * Round 220, 134(c): snapshot an already-non-resident $EA at begin —
 * its sizes and mapping pairs (snapshot_mft_attr) plus its
 * decompressed begin-time runlist. @rec is the record holding the
 * $EA, mapped by the caller; this only reads it. The runlist is the
 * bitmap-delta / removal-ClearBits undo side; the xattr class's
 * shape (xattr_snapshot_ads). Returns 0 or -errno (a begin
 * failure — the op then proceeds unjournaled).
 */
static int snapshot_nonres_ea(struct ntfs_journal_ea *et,
			      const struct mft_record *rec,
			      const struct attr_record *a)
{
	struct runlist_element *rl;
	size_t count;
	int err;

	err = snapshot_mft_attr(rec, AT_EA, NULL, 0, (u64)-1,
				&et->ea_snap);
	if (err)
		return err;
	rl = ntfs_mapping_pairs_decompress(et->vol, a, NULL, &count);
	if (IS_ERR(rl)) {
		kfree(et->ea_snap.pairs);
		et->ea_snap.pairs = NULL;
		return PTR_ERR(rl);
	}
	et->ea_old_rl = rl;
	et->ea_old_count = count;
	return 0;
}

/*
 * Round 111, G58: snapshot one $EA-pair attribute at begin,
 * wherever it lives. Resolves it through the live $ATTRIBUTE_LIST
 * when the file has one (base record or an extent mapped with
 * map_extent_mft_record), else from the base record. Fills
 * *present_out / *attr_off_out / *old_out / *old_len_out and
 * *mref_out (the record holding it, full mref, or 0 when absent).
 * Round 220, 134(c): an already-non-resident $EA is snapshotted
 * (header bytes plus sizes/pairs/runlist in et) instead of
 * returning 1 — the update is journalable. A non-resident
 * $EA_INFORMATION still returns 1: it is always an 8-byte resident
 * value in valid shapes. Absent is not an error. Returns 0 (ok),
 * 1 (cannot describe — a non-resident $EA_INFORMATION or a
 * wrong-length one; the caller proceeds unjournaled), or -errno
 * (a real begin failure).
 */
static int ea_snapshot_attr(struct ntfs_journal_ea *et,
			    struct ntfs_inode *ni,
			    const struct mft_record *mrec,
			    __le32 type,
			    bool *present_out, u16 *attr_off_out,
			    u8 **old_out, u32 *old_len_out,
			    u64 *mref_out)
{
	const struct attr_record *a;
	u16 off = 0;

	*present_out = false;
	*attr_off_out = 0;
	*old_out = NULL;
	*old_len_out = 0;
	*mref_out = 0;
	if (ni->attr_list) {
		u64 mref;

		if (find_list_mft(ni, type, NULL, 0, 0, &mref))
			return 0;	/* absent */
		if (MREF(mref) != ni->mft_no) {
			struct ntfs_inode *ext_ni = NULL;
			struct mft_record *em;

			em = map_extent_mft_record(ni, mref, &ext_ni);
			if (IS_ERR(em))
				return PTR_ERR(em);
			a = find_attr(em, type, NULL, 0, &off);
			if (a) {
				u32 alen = le32_to_cpu(a->length);
				int r;

				if (a->non_resident &&
				    type != AT_EA) {
					unmap_extent_mft_record(ext_ni);
					return 1;
				}
				if (type == AT_EA_INFORMATION &&
				    le16_to_cpu(
					a->data.resident.value_length) !=
					    sizeof(struct ea_information)) {
					unmap_extent_mft_record(ext_ni);
					return 1;
				}
				*old_out = kmemdup(a, alen, GFP_NOFS);
				if (!*old_out) {
					unmap_extent_mft_record(ext_ni);
					return -ENOMEM;
				}
				/* Round 220, 134(c): snapshot the
				 * already-non-resident $EA's sizes,
				 * pairs and runlist while the record
				 * is still mapped. */
				if (type == AT_EA && a->non_resident) {
					r = snapshot_nonres_ea(et, em, a);
					if (r) {
						kfree(*old_out);
						*old_out = NULL;
						unmap_extent_mft_record(
							ext_ni);
						return r;
					}
				}
				*present_out = true;
				*attr_off_out = off;
				*old_len_out = alen;
				*mref_out = mref;
			}
			unmap_extent_mft_record(ext_ni);
			return 0;
		}
	}
	a = find_attr(mrec, type, NULL, 0, &off);
	if (!a)
		return 0;	/* absent */
	{
		u32 alen = le32_to_cpu(a->length);
		int r;

		if (a->non_resident && type != AT_EA)
			return 1;
		if (type == AT_EA_INFORMATION &&
		    le16_to_cpu(a->data.resident.value_length) !=
			    sizeof(struct ea_information))
			return 1;
		*old_out = kmemdup(a, alen, GFP_NOFS);
		if (!*old_out)
			return -ENOMEM;
		/* Round 220, 134(c): snapshot the already-non-resident
		 * $EA's sizes, pairs and runlist. */
		if (type == AT_EA && a->non_resident) {
			r = snapshot_nonres_ea(et, mrec, a);
			if (r) {
				kfree(*old_out);
				*old_out = NULL;
				return r;
			}
		}
		*present_out = true;
		*attr_off_out = off;
		*old_len_out = alen;
		*mref_out = (u64)ni->mft_no;
	}
	return 0;
}

/*
 * Round 244, split-pair removal phase 1 (design §4.1): snapshot
 * the whole used bytes of the extent record @mref holding one
 * pair half at begin — the Deallocate undo payload if the
 * removal empties that record (the unlink carrier's
 * stage_one_free shape). The record may be freed and unmapped
 * by stage time, so the bytes must be taken now. A snapshot
 * failure is a begin failure (the op proceeds unjournaled, as
 * for any snapshot failure).
 */
static int ea_snapshot_pair_record(struct ntfs_journal_ea *et,
				   struct ntfs_inode *ni, u64 mref,
				   u8 **out, u32 *out_len)
{
	struct ntfs_inode *ext_ni = NULL;
	struct mft_record *em;
	u32 used;

	*out = NULL;
	*out_len = 0;
	em = map_extent_mft_record(ni, mref, &ext_ni);
	if (IS_ERR(em))
		return PTR_ERR(em);
	used = le32_to_cpu(em->bytes_in_use);
	if (used < (u32)le16_to_cpu(em->attrs_offset) + 8 ||
	    used > et->vol->mft_record_size) {
		unmap_extent_mft_record(ext_ni);
		return -EIO;
	}
	*out = kmemdup(em, used, GFP_NOFS);
	unmap_extent_mft_record(ext_ni);
	if (!*out)
		return -ENOMEM;
	*out_len = used;
	return 0;
}

int ntfs_journal_ea_begin(struct ntfs_volume *vol,
			  struct ntfs_inode *ni,
			  struct ntfs_journal_ea **out)
{
	struct ntfs_journal_ea *et;
	struct mft_record *m;
	struct inode *vi = VFS_I(ni);
	int err;

	*out = NULL;
	if (!vol->log_writer)
		return 0;
	/* Regular files and directories only, the create class's
	 * scope. Symlinks and special files proceed unjournaled —
	 * their $EA, if any, is a foreign-volume artifact. */
	if (!S_ISREG(vi->i_mode) && !S_ISDIR(vi->i_mode))
		return 0;
	/* Round 111, G58: a list no longer begins NULL. The $EA
	 * pair may live in an extent — the snapshot helper resolves
	 * it through the list. Only a second extension in the op
	 * aborts (see ntfs_journal_ea_finish). */
	et = kmalloc(sizeof(*et), GFP_NOFS);
	if (!et)
		return -ENOMEM;
	/* Initialize every field at begin: kmalloc does not zero
	 * (round 25: an uninitialized txn field corrupted the
	 * volume). */
	et->vol = vol;
	et->t = NULL;
	et->si_attr_off = 0;
	et->si_value_off = 0;
	et->ea_info_present = false;
	et->ea_info_attr_off = 0;
	et->ea_info_old = NULL;
	et->ea_info_old_len = 0;
	et->ea_present = false;
	et->ea_attr_off = 0;
	et->ea_old = NULL;
	et->ea_old_len = 0;
	/* Round 220, 134(c): the non-resident $EA begin snapshot. */
	memset(&et->ea_snap, 0, sizeof(et->ea_snap));
	et->ea_old_rl = NULL;
	et->ea_old_count = 0;
	et->ea_info_mft = 0;
	et->had_list = false;
	et->list_old = NULL;
	et->list_old_len = 0;
	et->ea_mft = 0;
	et->rec_old = NULL;
	et->rec_old_len = 0;
	et->mft_data_alloc = 0;
	et->mft_data_size = 0;
	et->mft_bmp_alloc = 0;
	et->mft_bmp_size = 0;
	et->mft_list_len = 0;
	et->mft_ext_nstaged = 0;
	et->ext_staged = false;
	/* Round 229, 134(a) phase 2 (S2): the $MFT $DATA/$BITMAP
	 * segment begin snapshots. */
	memset(&et->mft_snap_data, 0, sizeof(et->mft_snap_data));
	et->mft_n_data = 0;
	memset(&et->mft_snap_bmp, 0, sizeof(et->mft_snap_bmp));
	et->mft_n_bmp = 0;
	et->mft_sizes_staged = false;
	/* Round 230, 134(a) phase 3 (S3): the $MFT $ATTRIBUTE_LIST
	 * begin snapshot plus record 0's $FILE_NAME/$BITMAP bytes.
	 * snapshot_mft_list memsets the struct itself. */
	memset(&et->mft_snap_list, 0, sizeof(et->mft_snap_list));
	et->mft_snap_fn_attr = NULL;
	et->mft_snap_fn_attr_len = 0;
	et->mft_snap_bmp_attr = NULL;
	et->mft_snap_bmp_attr_len = 0;
	/* Round 244, split-pair removal phase 1: the pair
	 * records' whole-byte begin snapshots. */
	et->ea_info_rec_old = NULL;
	et->ea_info_rec_old_len = 0;
	et->ea_rec_old = NULL;
	et->ea_rec_old_len = 0;
	/* Round 245, split-pair removal phase 2: the list
	 * attribute's begin snapshot. */
	memset(&et->list_snap, 0, sizeof(et->list_snap));
	if (ni->attr_list) {
		et->had_list = true;
		et->list_old = kmemdup(ni->attr_list,
				       ni->attr_list_size, GFP_NOFS);
		if (!et->list_old) {
			err = -ENOMEM;
			goto out_free;
		}
		et->list_old_len = ni->attr_list_size;
	}
	/* The $SI snapshot is in-memory state: the mapped record
	 * lags behind the log, and a mapped snapshot's undo would
	 * restore the pre-previous state. */
	si_build(vi, ni, et->si_old);
	/* The $SI offsets and the $EA pair, from the mapped record.
	 * A missing or too-short $SI is a begin failure (the op
	 * then proceeds unjournaled); a non-resident
	 * $EA_INFORMATION, a wrong-length one, or a half-pair
	 * means the file never begins — this class cannot describe
	 * it. An already-non-resident $EA now begins (round 220,
	 * 134(c)): the snapshot helper describes it. */
	m = map_mft_record(ni);
	if (IS_ERR(m)) {
		err = PTR_ERR(m);
		goto out_free;
	}
	{
		const struct attr_record *si;
		u16 si_off = 0;

		si = find_attr(m, AT_STANDARD_INFORMATION, NULL, 0, &si_off);
		if (!si || si->non_resident ||
		    le16_to_cpu(si->data.resident.value_offset) + 36 >
			    le32_to_cpu(si->length)) {
			err = -ENOENT;
			goto out_unmap;
		}
		et->si_attr_off = si_off;
		et->si_value_off =
			le16_to_cpu(si->data.resident.value_offset);
	}
	/* Round 111, G58: snapshot the pair wherever it lives
	 * (base record or an extent, resolved through the list).
	 * A half-pair at begin means no transaction. Round 220,
	 * 134(c): a split pair may begin — both halves are
	 * describable (a resident $EA_INFORMATION and a resident
	 * or snapshotted non-resident $EA), and the stage splits
	 * them across their records. */
	{
		u64 ei_mref = 0, ea_mref = 0;
		int r;

		r = ea_snapshot_attr(et, ni, m, AT_EA_INFORMATION,
				     &et->ea_info_present,
				     &et->ea_info_attr_off,
				     &et->ea_info_old,
				     &et->ea_info_old_len, &ei_mref);
		if (r == 1)
			goto out_nonresident;
		if (r) {
			err = r;
			goto out_unmap;
		}
		r = ea_snapshot_attr(et, ni, m, AT_EA,
				     &et->ea_present, &et->ea_attr_off,
				     &et->ea_old, &et->ea_old_len,
				     &ea_mref);
		if (r == 1)
			goto out_nonresident;
		if (r) {
			err = r;
			goto out_unmap;
		}
		if (!!et->ea_info_present != !!et->ea_present)
			goto out_nonresident;
		et->ea_info_mft = et->ea_info_present ? ei_mref : 0;
		et->ea_mft = et->ea_present ? ea_mref : 0;
		/* Round 244, split-pair removal phase 1 (design
		 * §4.1): a split pair's removal can empty a
		 * pair-holding extent record, which the live
		 * path then frees synchronously; staging that
		 * free needs the record's begin bytes (the
		 * Deallocate undo). Snapshot each non-base pair
		 * record whole, now, while it is still mapped
		 * and in use. A half in the base needs none —
		 * rec_old covers the base, and the base is
		 * never deallocated by a removal. Round 249:
		 * the same holds for a single-record pair in an
		 * extent (both halves in one non-base record,
		 * sole there on a foreign volume) — its removal
		 * empties and frees that record too, so snapshot
		 * it as well; the info half needs its own
		 * snapshot only when it sits in a different
		 * record from the $EA half. */
		if (et->ea_present) {
			if (MREF(et->ea_info_mft) != ni->mft_no &&
			    MREF(et->ea_info_mft) != MREF(et->ea_mft)) {
				err = ea_snapshot_pair_record(
					et, ni, et->ea_info_mft,
					&et->ea_info_rec_old,
					&et->ea_info_rec_old_len);
				if (err)
					goto out_unmap;
			}
			if (MREF(et->ea_mft) != ni->mft_no) {
				err = ea_snapshot_pair_record(
					et, ni, et->ea_mft,
					&et->ea_rec_old,
					&et->ea_rec_old_len);
				if (err)
					goto out_unmap;
			}
		}
	}
	/* Round 115, G61: copy the base record's used bytes, before
	 * the mutation. The record is already mapped for the $SI/pair
	 * snapshots above; the finish diffs this copy against the
	 * live $ATTRIBUTE_LIST to find the attributes the op moved
	 * to a new extent record. A copy failure is a begin failure
	 * (the op proceeds unjournaled, as for any snapshot
	 * failure). The xattr class's shape (round 107, G42). */
	{
		u32 used = le32_to_cpu(m->bytes_in_use);

		if (used < (u32)le16_to_cpu(m->attrs_offset) + 8 ||
		    used > vol->mft_record_size) {
			err = -EIO;
			goto out_unmap;
		}
		et->rec_old = kmemdup(m, used, GFP_NOFS);
		if (!et->rec_old) {
			err = -ENOMEM;
			goto out_unmap;
		}
		et->rec_old_len = used;
	}
	/* Round 245, split-pair removal phase 2: snapshot the
	 * $ATTRIBUTE_LIST attribute itself while the base record
	 * is mapped, for the collapse staging. Best-effort: an
	 * absent snapshot aborts only a collapse. */
	if (et->had_list)
		snapshot_list_attr(vol, m, &et->list_snap);
	/* Round 115, G61: snapshot $MFT's sizes and list length,
	 * the growth check's begin side. Read without the $MFT
	 * lock: the values only change on $MFT growth, and any
	 * imprecision fails closed (a spurious abort). The
	 * data_size is the VFS i_size, NOT ni->data_size:
	 * ntfs_mft_record_alloc() extends the $MFT/$BITMAP data
	 * size via i_size_write() and the attribute record, and
	 * never touches ni->data_size — so ni->data_size is stale
	 * after any $MFT growth and a check against it is blind
	 * to it (measured: the EA op grew $MFT data_size 33792 ->
	 * 34816 for record 33 while ni->data_size stayed put, and
	 * the transaction committed with the growth unstaged).
	 * i_size_read() is the value map_mft_record_folio()
	 * enforces. The xattr class's shape (round 107, G42),
	 * with the data_size source corrected. */
	{
		struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
		struct ntfs_inode *bmp_ni = NTFS_I(vol->mftbmp_ino);

		et->mft_data_alloc = mft_ni->allocated_size;
		et->mft_data_size = i_size_read(vol->mft_ino);
		et->mft_bmp_alloc = bmp_ni->allocated_size;
		et->mft_bmp_size = i_size_read(vol->mftbmp_ino);
		et->mft_list_len = mft_ni->attr_list_size;
	}
	unmap_mft_record(ni);
	/* Round 229, 134(a) phase 2 (S2): snapshot every $MFT $DATA
	 * and $BITMAP segment, the pairs staging's begin side (the
	 * design's phase-2 snapshot — phase 1's segment-0 snapshot
	 * generalized, reusing snapshot_mft_attr_segs as the create
	 * class's begin does). No file record is mapped here (the
	 * file's record was unmapped above) and no transaction is
	 * open yet (the mutex below is not held). A snapshot
	 * failure is a begin failure — the op then proceeds
	 * unjournaled, as for any snapshot failure. */
	{
		int nd = snapshot_mft_attr_segs(vol, AT_DATA, NULL, 0,
						et->mft_snap_data,
						NTFS_JOURNAL_MAX_MFT_SEGS);

		if (nd < 0) {
			err = nd;
			goto out_free;
		}
		et->mft_n_data = nd;
		{
			int nb = snapshot_mft_attr_segs(vol, AT_BITMAP,
							NULL, 0,
							et->mft_snap_bmp,
							NTFS_JOURNAL_MAX_MFT_SEGS);

			if (nb < 0) {
				err = nb;
				goto out_free;
			}
			et->mft_n_bmp = nb;
		}
	}
	/* Round 230, 134(a) phase 3 (S3): snapshot $MFT's
	 * $ATTRIBUTE_LIST and record 0's $FILE_NAME/$BITMAP bytes,
	 * the list conversion/growth and repack eviction staging's
	 * begin side — the create class's begin snapshots the same
	 * three (snapshot_mft_list, snapshot_mft_rec0_attr x2).
	 * Same position as the segment snapshots: no file record
	 * mapped, no transaction open, before mutex_lock. A
	 * snapshot failure is a begin failure — the op then
	 * proceeds unjournaled, as for any snapshot failure. */
	err = snapshot_mft_list(vol, &et->mft_snap_list);
	if (err)
		goto out_free;
	err = snapshot_mft_rec0_attr(vol, AT_FILE_NAME,
				     &et->mft_snap_fn_attr,
				     &et->mft_snap_fn_attr_len);
	if (err)
		goto out_free;
	err = snapshot_mft_rec0_attr(vol, AT_BITMAP,
				     &et->mft_snap_bmp_attr,
				     &et->mft_snap_bmp_attr_len);
	if (err)
		goto out_free;
	mutex_lock(&vol->log_txn_lock);
	/* Round 115, G61: a previous op aborted after staging an
	 * $MFT extension (or its force-write failed), so the
	 * extension is in memory only — neither journaled nor on
	 * disk. Force the $MFT layout to disk now, before this
	 * transaction snapshots or allocates: the round-76
	 * begin-sync, mirrored from ntfs_journal_create_begin.
	 * Runs under log_txn_lock with no mrec_lock held and no
	 * transaction open (the WAL gate is down). Best-effort: a
	 * failure leaves the flag set for the next begin to
	 * retry. The xattr class's shape (round 107, G42). */
	if (vol->mft_ext_unjournaled) {
		ntfs_journal_sync_mft_list_layout(vol);
		vol->mft_ext_unjournaled = false;
	}
	err = ntfs_log_txn_begin(vol->log_writer, &et->t);
	if (err) {
		ntfs_error(vol->sb,
			   "journal: EA transaction begin failed: %d",
			   err);
		mutex_unlock(&vol->log_txn_lock);
		goto out_free;
	}
	/* Flush-on-pressure (round 299, as in the create begin): a
	 * burst of journaled EA sets fills the log the same way a
	 * burst of creates did (round 53). See the truncate begin. */
	ntfs_journal_maybe_flush_log(vol);
	atomic_inc(&vol->log_txn_open);
	/* Round 199: install the abort-undo ledger for this transaction. */
	ntfs_alloc_ledger_begin(vol);
	*out = et;
	return 0;

out_nonresident:
	/* A $EA pair this class cannot describe: proceed
	 * unjournaled, by design, not a failure. */
	unmap_mft_record(ni);
	ea_free_snapshot(et);
	kfree(et);
	*out = NULL;
	return 0;
out_unmap:
	unmap_mft_record(ni);
out_free:
	ea_free_snapshot(et);
	kfree(et);
	return err;
}

void ntfs_journal_ea_abort(struct ntfs_journal_ea *et)
{
	if (!et)
		return;
	/* Round 115, G61: when the finish staged an $MFT extension
	 * and then aborted (a later stage site failed), the
	 * extension is in memory only — neither journaled nor on
	 * disk. Mark it so the next journaled begin forces the
	 * $MFT layout to disk before snapshotting. Round 194 added
	 * an EA op-end force-write (ea.c) that lands the extension
	 * when the op grew extents, so the flag is now the net for
	 * the cases the force-write does not cover (a force-write
	 * failure, or an abort with no extent growth). The xattr
	 * class's shape (round 107, G42). */
	if (et->mft_ext_nstaged)
		et->vol->mft_ext_unjournaled = true;
	/* Round 200, abort-undo step 3: append the ledger's
	 * compensating undo as an ACTIVE transaction, so the next
	 * replay clears the bits this aborted op set (design
	 * §3.1). The ledger is read before it is snapshotted and
	 * cleared by ntfs_alloc_ledger_end below. When the append
	 * is skipped (no ledger, an incomplete or empty ledger, a
	 * staging failure, or a full compensating-tid list) fall
	 * back to a plain abort — today's leak, not a corruption.
	 * The compensating transaction is forgotten by the EA
	 * op-end force-write (ntfs_setxattr_force_write_extent)
	 * once the layout is durable; until then it stays ACTIVE
	 * by design, and replaying it undoes exactly the bits
	 * the aborted op set. */
	if (!ntfs_journal_abort_append_comp(et->vol, et->t))
		(void)ntfs_log_txn_abort(et->t);
	/* Round 199: snapshot the ledger to the test hook and clear it. */
	ntfs_alloc_ledger_end(et->vol);
	atomic_dec(&et->vol->log_txn_open);
	mutex_unlock(&et->vol->log_txn_lock);
	ea_free_snapshot(et);
	kfree(et);
}

static int ntfs_journal_ea_commit(struct ntfs_journal_ea *et,
				  struct ntfs_inode *ni)
{
	uint64_t last_lsn = 0;
	struct mft_record *m;
	int err;

	if (!et)
		return -EINVAL;
	err = ntfs_log_txn_commit(et->t, NULL, &last_lsn);
	if (!err) {
		/* Stamp MR_LSN into the file's record before the
		 * metadata flush, as in the other commits. The
		 * finish never commits an empty transaction, so
		 * last_lsn is a real LSN here, never 0. */
		m = map_mft_record(ni);
		if (IS_ERR(m))
			err = PTR_ERR(m);
		else {
			m->lsn = cpu_to_le64(last_lsn);
			mark_mft_record_dirty(ni);
			unmap_mft_record(ni);
		}
		/* Round 111, G58: stamp the extent records too
		 * (the pair may live in one). */
		if (!err)
			stamp_mr_lsn_extents(ni, last_lsn);
		/* Round 228, 134(a) phase 1 (S1): the sizes record
		 * touches record 0, so stamp its MR_LSN too — only
		 * when the sizes record was staged (the design's
		 * refinement (c); the create class's shape, which
		 * stamps record 0 unconditionally). Lock order
		 * log_txn_lock -> mrec_lock matches the create
		 * commit. */
		if (!err && et->mft_sizes_staged)
			stamp_mft0_mft_lsn(et->vol, last_lsn);
	}
	/* Round 199: snapshot the ledger to the test hook and clear it. */
	ntfs_alloc_ledger_end(et->vol);
	atomic_dec(&et->vol->log_txn_open);
	mutex_unlock(&et->vol->log_txn_lock);
	ea_free_snapshot(et);
	kfree(et);
	return err;
}

/*
 * Round 228, 134(a) phase 1 (S1): stage just the $MFT $DATA
 * SetNewAttributeSizes for a data_size-only $MFT growth during an
 * EA op — only mft_data_size grew; alloc, both $MFT:$BITMAP
 * scalars and the list are unchanged (the caller classifies).
 * Reuses stage_mft_attr with the begin snapshot of $MFT $DATA
 * segment 0 (et->mft_snap_data[0]), so no staging logic is
 * duplicated. stage_mft_attr_seg reads only vol, t,
 * list_len_delta (0 here), data_len_delta (0 here — the attribute
 * record's length did not change, only its sizes) and the
 * repack/evict fields (all zero here) of its transaction argument,
 * so a zeroed transaction carrying just vol and this
 * transaction's log txn is exactly the S1 values. Any shape the
 * snapshot cannot describe fails closed (-ENOENT/-EAGAIN), and
 * the caller aborts to unjournaled. Returns 0 or -errno.
 */
static int stage_ea_mft_data_sizes(struct ntfs_journal_ea *et)
{
	struct ntfs_journal_txn *jt;
	int err;

	jt = kmalloc(sizeof(*jt), GFP_NOFS);
	if (!jt)
		return -ENOMEM;
	memset(jt, 0, sizeof(*jt));
	jt->vol = et->vol;
	jt->t = et->t;
	err = stage_mft_attr(jt, AT_DATA, &et->mft_snap_data[0], 1, 0);
	kfree(jt);
	return err;
}

/*
 * Round 229, 134(a) phase 2 (S2): stage an allocation growth of
 * $MFT during an EA op — $MFT $DATA alloc grew, the
 * $ATTRIBUTE_LIST is unchanged (the caller classifies). Reuses
 * the create class's helpers on a zeroed transaction carrying
 * just vol and this transaction's log txn, as the S1 helper
 * does; the shared jt matters: stage_mft_attr_seg sets
 * data_len_delta while staging $DATA, and the $BITMAP staging
 * reads it for its roff allowance — exactly the create class's
 * flow. Order (design §8 phase 2, the create class's order
 * minus the repack/list steps, which cannot fire when the list
 * is unchanged): a trailing new $DATA segment's Initialize
 * first (defensive — a new segment implies a list entry, so in
 * S2 the count is unchanged; any other mismatch fails closed),
 * then $DATA pairs/sizes, then $BITMAP pairs/sizes, then the
 * volume-$Bitmap SetBits for $DATA's new clusters, then the
 * volume-$Bitmap SetBits for $BITMAP's own new clusters
 * (design §10 — stage_mft_extension_bitmap covers $DATA only).
 * A $BITMAP segment-count change fails closed: a new bitmap
 * segment is undescribable here (its Initialize is never
 * staged by this helper). list_len_delta is 0 throughout — the
 * list did not change. Any shape the snapshots cannot describe
 * fails closed (-ENOENT/-EAGAIN), and the caller aborts to
 * unjournaled. Returns 0 or -errno.
 */
static int stage_ea_mft_growth_s2(struct ntfs_journal_ea *et)
{
	struct ntfs_journal_txn *jt;
	u64 mrefs[NTFS_JOURNAL_MAX_MFT_SEGS];
	u64 lowest_vcns[NTFS_JOURNAL_MAX_MFT_SEGS];
	int n_live, err = 0;

	jt = kmalloc(sizeof(*jt), GFP_NOFS);
	if (!jt)
		return -ENOMEM;
	memset(jt, 0, sizeof(*jt));
	jt->vol = et->vol;
	jt->t = et->t;
	/* A trailing $DATA segment appended since begin stages its
	 * Initialize before the pairs staging (round 188). */
	n_live = resolve_mft_attr_segs(et->vol, AT_DATA, NULL, 0, mrefs,
				       lowest_vcns,
				       NTFS_JOURNAL_MAX_MFT_SEGS);
	if (n_live <= 0) {
		err = n_live ? n_live : -ENOENT;
		goto out;
	}
	if (n_live == et->mft_n_data + 1) {
		err = stage_mft_new_segment(jt, AT_DATA,
					    mrefs[et->mft_n_data],
					    lowest_vcns[et->mft_n_data],
					    et->mft_snap_data,
					    et->mft_n_data);
		if (err)
			goto out;
	} else if (n_live != et->mft_n_data) {
		err = -ENOENT;
		goto out;
	}
	/* A $BITMAP segment-count change is undescribable here. */
	n_live = resolve_mft_attr_segs(et->vol, AT_BITMAP, NULL, 0, mrefs,
				       lowest_vcns,
				       NTFS_JOURNAL_MAX_MFT_SEGS);
	if (n_live <= 0) {
		err = n_live ? n_live : -ENOENT;
		goto out;
	}
	if (n_live != et->mft_n_bmp) {
		err = -ENOENT;
		goto out;
	}
	err = stage_mft_attr(jt, AT_DATA, et->mft_snap_data,
			     et->mft_n_data, 0);
	if (err)
		goto out;
	err = stage_mft_attr(jt, AT_BITMAP, et->mft_snap_bmp,
			     et->mft_n_bmp, 0);
	if (err)
		goto out;
	err = stage_mft_extension_bitmap_for(jt, AT_DATA,
					     et->mft_snap_data,
					     et->mft_n_data);
	if (err)
		goto out;
	err = stage_mft_extension_bitmap_for(jt, AT_BITMAP,
					     et->mft_snap_bmp,
					     et->mft_n_bmp);
out:
	kfree(jt);
	return err;
}

/*
 * Round 230, 134(a) phase 3 (S3): stage a list conversion/growth
 * of $MFT during an EA op — $MFT's $ATTRIBUTE_LIST changed (the
 * caller classifies). Reuses the create class's helpers on a zeroed
 * transaction populated from this carrier's begin snapshots, as the
 * S1/S2 helpers do — in the create class's order
 * (ntfs_journal_create_mft_sizes): repack eviction -> new $DATA
 * segment -> list -> $DATA pairs/sizes -> $BITMAP pairs/sizes ->
 * volume-$Bitmap SetBits for $DATA's new clusters, plus the
 * volume-$Bitmap SetBits for $BITMAP's own new clusters (design
 * §10, round 229; the create class gained the same call in
 * round 233).
 *
 * The shared jt matters: stage_mft_attr_list sets list_len_delta
 * (which stage_mft_attr_seg reads for its D5 roff allowance),
 * stage_mft_attr_seg sets data_len_delta while staging $DATA
 * (which the $BITMAP staging reads), and stage_mft_repack_eviction
 * sets mft_repack_extent/n_mft_evict (which stage_mft_attr_seg
 * reads for a moved segment) — exactly the create class's flow.
 * jt->snap_list is a struct copy of the EA carrier's snapshot:
 * stage_mft_attr_list may kfree+realloc its grown_attr on the
 * copy, so the copy's grown_attr is freed here before jt is
 * freed (the carrier's own grown_attr stays NULL and is freed
 * separately in ea_free_snapshot — no double free).
 *
 * The $BITMAP extension bitmap is staged only when the bitmap's
 * own scalars moved: when they did not, there are no new bitmap
 * clusters to stage (the create class guards its $BITMAP-form
 * call the same way since round 233). Round 292: a
 * repack-evicted $BITMAP that grew in the same operation (the
 * round-189 limitation) stages through here too. Any shape the
 * snapshots cannot describe fails closed
 * (-ENOENT/-EAGAIN), and the caller aborts to unjournaled.
 * Returns 0 or -errno.
 */
static int stage_ea_mft_growth_s3(struct ntfs_journal_ea *et)
{
	struct ntfs_journal_txn *jt;
	struct ntfs_volume *vol = et->vol;
	struct ntfs_inode *bmp_ni = NTFS_I(vol->mftbmp_ino);
	bool bmp_grew = bmp_ni->allocated_size != et->mft_bmp_alloc ||
		i_size_read(vol->mftbmp_ino) != et->mft_bmp_size;
	int err = 0;

	jt = kmalloc(sizeof(*jt), GFP_NOFS);
	if (!jt)
		return -ENOMEM;
	memset(jt, 0, sizeof(*jt));
	jt->vol = et->vol;
	jt->t = et->t;
	memcpy(jt->snap_data, et->mft_snap_data,
	       sizeof(jt->snap_data));
	jt->n_data = et->mft_n_data;
	memcpy(jt->snap_bmp, et->mft_snap_bmp, sizeof(jt->snap_bmp));
	jt->n_bmp = et->mft_n_bmp;
	jt->snap_list = et->mft_snap_list;
	jt->snap_fn_attr = et->mft_snap_fn_attr;
	jt->snap_fn_attr_len = et->mft_snap_fn_attr_len;
	jt->snap_bmp_attr = et->mft_snap_bmp_attr;
	jt->snap_bmp_attr_len = et->mft_snap_bmp_attr_len;
	err = stage_mft_repack_eviction(jt);
	if (!err)
		err = stage_mft_new_data_segment(jt);
	if (!err)
		err = stage_mft_attr_list(jt);
	if (!err)
		err = stage_mft_attr(jt, AT_DATA, jt->snap_data,
				     jt->n_data, jt->list_len_delta);
	if (!err)
		err = stage_mft_attr(jt, AT_BITMAP, jt->snap_bmp,
				     jt->n_bmp, jt->list_len_delta);
	if (!err)
		err = stage_mft_extension_bitmap_for(jt, AT_DATA,
						     jt->snap_data,
						     jt->n_data);
	if (!err && bmp_grew)
		err = stage_mft_extension_bitmap_for(jt, AT_BITMAP,
						     jt->snap_bmp,
						     jt->n_bmp);
	/* The list staging may have allocated a grown_attr on the
	 * jt copy (see above): free the copy's, not the carrier's. */
	kfree(jt->snap_list.grown_attr);
	jt->snap_list.grown_attr = NULL;
	kfree(jt);
	return err;
}

/*
 * Round 115, G61: stage the $MFT extension for an EA-handler op,
 * mirroring stage_xattr_mft_extension (round 107, G42) except for
 * the base record, which is replaced wholesale (the G40a pattern,
 * round 94) instead of Delete+CreateAttribute: a $FILE_NAME
 * Delete would shift the base link_count 1 -> 0 and the inode
 * would fail to load after a crash+replay. A first extension (no
 * list at begin, one at stage) stages: Initialize per new extent
 * record, Deallocate+Initialize for the base record (live bytes
 * carry the correct link_count, the $ATTRIBUTE_LIST header, the
 * remaining ADSs and the $EA_INFORMATION), the non-resident
 * list's value, and the $MFT:$BITMAP SetBits per new record. A
 * second extension (a list at begin plus a new extent) aborts D7
 * with the flag set (G67, not staged here). No extension stages
 * nothing. Returns 0 or -errno.
 *
 * Round 229: forward declaration — this function stages a created
 * $EA's value-cluster bits through stage_ea_converted_bitmap
 * (defined below, with stage_ea_value). */
static int stage_ea_converted_bitmap(struct ntfs_journal_ea *et,
				     const struct attr_record *ea);
static int stage_ea_mft_extension(struct ntfs_journal_ea *et,
				  struct ntfs_inode *ni,
				  const struct mft_record *mrec)
{
	struct ntfs_volume *vol = et->vol;
	ntfs_log_txn_t *t = et->t;
	u64 base_mft = ni->mft_no;
	u32 nstaged_before;
	u64 ext_mrefs[8];
	int n_ext = 0, i;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err = 0;

	if (!ni->attr_list)
		return 0;
	/* $MFT growth check, round 230, 134(a) phase 3 (S3): the
	 * check is now a classifier over the five begin scalars.
	 * No growth: continue. S1 (round 228: only mft_data_size
	 * grew) stages just the $MFT $DATA SetNewAttributeSizes.
	 * S2 (round 229: the list is unchanged and $MFT grew past
	 * data_size-only — $DATA alloc grew, or the $BITMAP scalars
	 * moved) stages the $MFT pairs/sizes plus the volume-$Bitmap
	 * SetBits for $DATA's and $BITMAP's new clusters. S3 (this
	 * round: the $ATTRIBUTE_LIST changed — created, converted
	 * resident -> non-resident, or grown) stages the repack
	 * eviction, a new $DATA segment, the list, the $DATA/$BITMAP
	 * pairs/sizes and the volume-$Bitmap SetBits, in the create
	 * class's order. A pure $BITMAP-only growth (no $DATA change
	 * at all) is phase 4's S5 shape and still aborts: in the EA
	 * class the bitmap only grows when a record is allocated,
	 * which always grows $DATA data_size, so S5 cannot occur
	 * here — but the classifier does not assume that, it fails
	 * it closed. Anything else (an undescribable shape) returns
	 * -EAGAIN as today. The $MFT scalars are the begin snapshot;
	 * any other difference is a growth the class cannot describe
	 * (a concurrent unjournaled growth fails closed the same
	 * way). The data_size is i_size_read(), not ni->data_size
	 * (see the begin snapshot: the allocator never updates
	 * ni->data_size). */
	nstaged_before = ntfs_log_txn_nstaged(t);
	{
		struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
		struct ntfs_inode *bmp_ni = NTFS_I(vol->mftbmp_ino);
		s64 data_size_now = i_size_read(vol->mft_ino);
		bool unchanged = data_size_now == et->mft_data_size &&
			mft_ni->allocated_size == et->mft_data_alloc &&
			bmp_ni->allocated_size == et->mft_bmp_alloc &&
			i_size_read(vol->mftbmp_ino) == et->mft_bmp_size &&
			mft_ni->attr_list_size == et->mft_list_len;
		bool s1 = data_size_now > et->mft_data_size &&
			mft_ni->allocated_size == et->mft_data_alloc &&
			bmp_ni->allocated_size == et->mft_bmp_alloc &&
			i_size_read(vol->mftbmp_ino) == et->mft_bmp_size &&
			mft_ni->attr_list_size == et->mft_list_len;
		bool s2 = mft_ni->attr_list_size == et->mft_list_len &&
			(data_size_now > et->mft_data_size ||
			 mft_ni->allocated_size > et->mft_data_alloc) &&
			(mft_ni->allocated_size > et->mft_data_alloc ||
			 bmp_ni->allocated_size != et->mft_bmp_alloc ||
			 i_size_read(vol->mftbmp_ino) != et->mft_bmp_size);
		bool s3 = mft_ni->attr_list_size != et->mft_list_len;

		if (unchanged) {
			/* No growth at all: continue as today. */
		} else if (s1) {
			err = stage_ea_mft_data_sizes(et);
			if (err) {
				/* The sizes record could not be
				 * staged: fail closed as today. */
				vol->mft_ext_unjournaled = true;
				return -EAGAIN;
			}
			et->mft_sizes_staged = true;
			/* Count the sizes record toward
			 * mft_ext_nstaged now, so a later stage
			 * failure still sets the flag via the abort
			 * (the final assignment below recomputes it
			 * including the extension records). */
			et->mft_ext_nstaged =
				ntfs_log_txn_nstaged(t) - nstaged_before;
		} else if (s2) {
			err = stage_ea_mft_growth_s2(et);
			if (err) {
				/* The growth records could not be
				 * staged: fail closed as today. */
				vol->mft_ext_unjournaled = true;
				return -EAGAIN;
			}
			/* The $DATA sizes record is among the staged
			 * records (data_size grew), so record 0 is
			 * touched and the commit stamps its MR_LSN.
			 * Count toward mft_ext_nstaged now, as for
			 * S1. */
			et->mft_sizes_staged = true;
			et->mft_ext_nstaged =
				ntfs_log_txn_nstaged(t) - nstaged_before;
		} else if (s3) {
			err = stage_ea_mft_growth_s3(et);
			if (err) {
				/* The growth records could not be
				 * staged: fail closed as today. */
				vol->mft_ext_unjournaled = true;
				return -EAGAIN;
			}
			/* The list conversion/growth records touch
			 * record 0 (and the $DATA sizes record is
			 * among the staged records whenever data_size
			 * grew), so the commit stamps its MR_LSN.
			 * Count toward mft_ext_nstaged now, as for
			 * S1/S2. */
			et->mft_sizes_staged = true;
			et->mft_ext_nstaged =
				ntfs_log_txn_nstaged(t) - nstaged_before;
		} else {
			/* Round 191, sub-case (B): the op grew $MFT in
			 * a shape no landed phase stages (a list change
			 * stage_ea_mft_growth_s3 could not describe, a
			 * pure $BITMAP-only growth, or any other
			 * undescribable shape), so the transaction
			 * aborts unjournaled — but the new layout is in
			 * memory only, and the abort below marks it only
			 * when something was staged (mft_ext_nstaged is
			 * 0 here). Without this flag the next journaled
			 * begin snapshots the new layout without
			 * force-writing it, and a later $MFT-growing
			 * create stages sizes against a layout that is
			 * still old on disk — replay then refuses the
			 * whole log (-22, F27 §1). Set the flag here, as
			 * the truncate and cwrite classes already do on
			 * their growth-check failures: the next begin
			 * force-writes the layout first. The EA itself
			 * stays lost on crash, by design (round 134 (a));
			 * only the poisoning is fixed. */
			vol->mft_ext_unjournaled = true;
			return -EAGAIN;
		}
	}
	/* Round 126, G67: the file already had a list at begin.
	 * A new extent in this op is a SECOND extension — staged
	 * here, like the first: the new extent's Initialize, the
	 * base record's whole-record replacement (Deallocate +
	 * Initialize, which carries the grown list header — its
	 * pairs and sizes ride the live base bytes), the list's
	 * non-resident value update, and the $MFT:$BITMAP SetBits.
	 * An extent-to-extent move aborts (D7) — the base
	 * replacement covers only the base record. No new extent
	 * means the list grew no record: nothing to stage here. */
	if (et->had_list) {
		if (list_has_extent_move(ni, et->list_old,
					 et->list_old_len, base_mft)) {
			vol->mft_ext_unjournaled = true;
			return -EAGAIN;
		}
		n_ext = list_collect_new_extents(ni, et->list_old,
						 et->list_old_len,
						 ext_mrefs, 8);
		if (n_ext < 0) {
			vol->mft_ext_unjournaled = true;
			return -EAGAIN;
		}
		if (n_ext == 0)
			return 0;
	} else {
		/* Collect the new extent records: distinct non-base
		 * mft_reference values in the live list. The begin
		 * had no list, so every non-base entry is new in this
		 * transaction. Cap 8: one op allocates at most a
		 * handful; more aborts (D7). */
		n_ext = list_collect_new_extents(ni, NULL, 0,
						 ext_mrefs, 8);
		if (n_ext < 0)
			return -EAGAIN;
	}
	/* Initialize each new extent record with its bytes as they
	 * stand now (moved attributes + the pair half that landed
	 * there). The record is mapped live through the FILE's base
	 * inode (round 94: map_extent_mft_record(ni, mref) finds
	 * the extent inode the move code attached to the base, with
	 * its live cached copy — map_mft_seg_record instead maps
	 * through the $MFT inode, misses the file's extent list and
	 * returns a fresh copy of the just-formatted record,
	 * used=64) and unmapped before staging. */
	for (i = 0; i < n_ext && !err; i++) {
		struct ntfs_inode *ext_ni = NULL;
		struct mft_record *em;
		u8 *copy;
		u32 len;

		err = 0;
		em = map_extent_mft_record(ni, ext_mrefs[i], &ext_ni);
		if (IS_ERR(em)) {
			err = PTR_ERR(em);
			break;
		}
		len = le32_to_cpu(em->bytes_in_use);
		if (len < (u32)le16_to_cpu(em->attrs_offset) + 8 ||
		    len > vol->mft_record_size) {
			unmap_extent_mft_record(ext_ni);
			err = -EIO;
			break;
		}
		copy = kmalloc(len, GFP_NOFS);
		if (!copy) {
			unmap_extent_mft_record(ext_ni);
			err = -ENOMEM;
			break;
		}
		memcpy(copy, em, len);
		unmap_extent_mft_record(ext_ni);
		err = mft_coords(vol, MREF(ext_mrefs[i]), &vcn,
				 &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_init_record(
				t, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn, copy, len);
		/* Round 229: a $EA created by this op and landed in
		 * this extent (the pair was absent at begin, so
		 * every run is new) needs its value clusters'
		 * $Bitmap SetBits staged with the Initialize —
		 * stage_ea is skipped for a created pair when an
		 * extension staged, so the create branch's call
		 * never runs for this shape. Without the bits a
		 * crash between the commit and the op-end
		 * force-write replays the $EA reference onto a
		 * $Bitmap bit still clear. A $EA that existed at
		 * begin and merely moved here keeps its old runs,
		 * so no bits are staged for it (staging SetBits
		 * for pre-existing clusters would free them on
		 * undo). */
		if (!err && !et->ea_present) {
			const struct attr_record *ea;
			u16 ea_off = 0;

			ea = find_attr((const struct mft_record *)copy,
				       AT_EA, NULL, 0, &ea_off);
			if (ea && ea->non_resident)
				err = stage_ea_converted_bitmap(et, ea);
		}
		kfree(copy);
	}
	if (err) {
		return err;
	}
	/* Replace the base record wholesale (the G40a pattern,
	 * round 94): Deallocate (undo = the begin-time snapshot
	 * bytes) then Initialize (the live bytes). A Delete+Create
	 * of the moved set cannot express this move: the
	 * $FILE_NAME Delete would shift the base link_count 1 ->
	 * 0, and inode.c refuses to load an inode with link_count
	 * < 1 (measured: the replayed record loaded byte-correct
	 * but the lookup failed "Inode link count is 0", ntfsck
	 * exit 4). The live bytes carry the correct link_count,
	 * the $ATTRIBUTE_LIST header, the remaining ADSs and the
	 * $EA_INFORMATION — so the Deletes and the list
	 * CreateAttribute are gone entirely. Order: Deallocate
	 * first, Initialize second (Initialize's LSN is later so
	 * it always applies after Deallocate on re-replay; the
	 * undo pass runs in reverse, restoring the snapshot
	 * bytes). The $SI bytes in the live record may lag (round
	 * 72, C11) — the finish's $SI stage corrects them after
	 * this, at the live offsets the Initialize established. */
	{
		u32 live_len;

		if (!et->rec_old)
			return -EAGAIN;
		err = mft_coords(vol, base_mft, &vcn, &cluster_off,
				 &page_lcn);
		if (err)
			return err;
		err = ntfs_log_txn_deallocate_record(
			t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			(const u8 *)et->rec_old, et->rec_old_len);
		if (err)
			return err;
		live_len = le32_to_cpu(mrec->bytes_in_use);
		if (live_len < (u32)le16_to_cpu(mrec->attrs_offset) + 8 ||
		    live_len > vol->mft_record_size)
			return -EIO;
		err = ntfs_log_txn_init_record(
			t, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			(const u8 *)mrec, live_len);
		if (err)
			return err;
		/* Round 229: as for the extent loop above, a $EA
		 * created by this op that landed in the BASE record
		 * (rather than an extent) needs its value clusters'
		 * $Bitmap SetBits staged with the Initialize — the
		 * same skip of stage_ea applies. Guarded to n_ext >
		 * 0: with no new extent the finish calls stage_ea
		 * and the create branch stages these bits instead,
		 * so staging them here too would duplicate the
		 * record. */
		if (n_ext > 0 && !et->ea_present) {
			const struct attr_record *ea;
			u16 ea_off = 0;

			ea = find_attr(mrec, AT_EA, NULL, 0, &ea_off);
			if (ea && ea->non_resident)
				err = stage_ea_converted_bitmap(et, ea);
		}
		if (err)
			return err;
	}
	/* The list's value: a resident list's value rides the
	 * base Initialize above. A non-resident list's value
	 * lives in clusters the record does not carry, so its
	 * bytes are staged as a non-resident value update (the D4
	 * shape, creation form: the Noop undo is correct because
	 * the base Initialize's own undo restores the record
	 * after it) plus the $Bitmap SetBits for the list's
	 * clusters — the pairs must precede the value at replay,
	 * so the header (in the Initialize) comes first. A
	 * freshly created list goes non-resident when it does not
	 * fit the base record (measured round 107: 592 bytes). */
	{
		const struct attr_record *la;
		u16 la_off = 0;

		la = find_attr(mrec, AT_ATTRIBUTE_LIST, NULL, 0, &la_off);
		if (!la) {
			return -EAGAIN;
		}
		if (la->non_resident) {
			err = stage_list_value(vol, t, ni, mrec, la);
			if (err) {
				return err;
			}
		}
	}
	/* The $MFT:$BITMAP bit for each new record, last (the
	 * create class's order): bitmap_coords maps an MFT-record
	 * bit in $MFT:$BITMAP. */
	for (i = 0; i < n_ext && !err; i++) {
		err = bitmap_coords(vol, MREF(ext_mrefs[i]), &vcn,
				    &cluster_off, &page_lcn);
		if (!err)
			err = ntfs_log_txn_set_bitmap(
				t, vol->log_mft_bitmap_attr,
				vcn, cluster_off, page_lcn,
				(u32)MREF(ext_mrefs[i]), 1, true);
	}
	if (err) {
		return err;
	}
	et->mft_ext_nstaged = ntfs_log_txn_nstaged(t) - nstaged_before;
	et->ext_staged = true;
	return 0;
}

/*
 * Round 134, G76: stage the $Bitmap SetBits for the clusters a
 * converted $EA gained — the G75 shape (stage_xattr_converted_attr_clusters)
 * for a single live attribute. The $EA's mapping pairs are
 * decompressed and every real run is staged set; holes are skipped.
 * Returns 0 or -errno (abort).
 */
static int stage_ea_converted_bitmap(struct ntfs_journal_ea *et,
				     const struct attr_record *ea)
{
	struct ntfs_volume *vol = et->vol;
	struct runlist_element *rl;
	size_t count = 0, i;
	int err = 0;

	rl = ntfs_mapping_pairs_decompress(vol, ea, NULL, &count);
	if (IS_ERR(rl))
		return PTR_ERR(rl);
	for (i = 0; rl[i].length; i++) {
		if (rl[i].lcn < 0)
			continue;
		err = stage_bitmap_range_txn(vol, et->t, (u64)rl[i].lcn,
					     rl[i].length, true);
		if (err)
			break;
	}
	kvfree(rl);
	return err;
}

/*
 * Round 134, G76: flush a converted $EA's value clusters to disk
 * before the commit — the G75 shape (stage_xattr_converted_attr_records).
 * The $EA value is metadata, not user data, so it cannot be left to
 * writeback: the staged CreateAttribute carries only the header, and
 * its mapping pairs would point at unwritten clusters. A log record
 * for the value cannot replay either (round 133: the Deallocate
 * transient window). The flush makes the value durable at commit
 * time instead. The $EA inode is necessarily cached — the conversion
 * in this op just dirtied its folio — so iget takes the cached path.
 * A flush failure aborts the transaction. Returns 0 or -errno.
 */
static int flush_ea_value(struct ntfs_journal_ea *et,
			  struct ntfs_inode *ni)
{
	struct inode *ea_vi;
	int err;

	ea_vi = ntfs_attr_iget(VFS_I(ni), AT_EA, NULL, 0);
	if (IS_ERR(ea_vi))
		return -EAGAIN;
	err = filemap_write_and_wait(ea_vi->i_mapping);
	iput(ea_vi);
	return err;
}

/*
 * Round 220, 134(c): stage only the $EA_INFORMATION half of the
 * pair, against the record supplied. The orchestrators (stage_ea
 * for one record, stage_ea_split for a split pair) validate the
 * cross-half shape first; this helper only ever sees its own
 * half's cases:
 *
 *   - absent at begin, absent at stage: nothing;
 *   - absent at begin, present at stage: CreateAttribute;
 *   - present at begin, absent at stage: DeleteAttribute from
 *     the begin-time bytes;
 *   - present both times: UpdateResidentValue when the 8-byte
 *     value changed. A non-resident $EA_INFORMATION, a wrong
 *     length, a moved offset or a moved record aborts — this
 *     class cannot describe it.
 */
/* @info_mft is the record holding $EA_INFORMATION at stage (base
 * record or an extent, full mref): the CreateAttribute stage uses
 * it for its coordinates (round 111, G58). @mrec is that record's
 * bytes; @vcn/@cluster_off/@page_lcn are its coordinates. */
static int stage_ea_info(struct ntfs_journal_ea *et,
			 const struct mft_record *mrec,
			 u64 info_mft,
			 u64 vcn, u16 cluster_off, u64 page_lcn)
{
	const struct attr_record *ei;
	u16 ei_off = 0;
	int err;

	ei = find_attr(mrec, AT_EA_INFORMATION, NULL, 0, &ei_off);
	if (!et->ea_info_present) {
		if (!ei)
			return 0;
		return stage_create_attr_at(et->t, et->vol,
					    MREF(info_mft), mrec,
					    AT_EA_INFORMATION, NULL, 0,
					    false);
	}
	if (!ei)
		return ntfs_log_txn_delete_attr(
			et->t, et->vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			et->ea_info_attr_off, et->ea_info_old,
			et->ea_info_old_len);
	if (ei->non_resident)
		return -ENOENT;
	/* $EA_INFORMATION's value is always 8 bytes; anything else
	 * is a record this class cannot describe. */
	if (le16_to_cpu(ei->data.resident.value_length) !=
	    sizeof(struct ea_information))
		return -ENOENT;
	if (ei_off != et->ea_info_attr_off)
		return -ENOENT;
	/* Round 126, G67: the half must still sit in the record
	 * begin found it in — the offset check above is not enough
	 * on its own (an extent move can land at the same offset
	 * by coincidence). A move aborts, the xattr class's rule. */
	if (MREF(info_mft) != MREF(et->ea_info_mft))
		return -ENOENT;
	{
		const struct attr_record *old_ei =
			(const struct attr_record *)et->ea_info_old;
		u16 old_voff =
			le16_to_cpu(old_ei->data.resident.value_offset);
		u16 new_voff =
			le16_to_cpu(ei->data.resident.value_offset);
		const u8 *new_info = (const u8 *)ei + new_voff;
		const u8 *old_info = (const u8 *)old_ei + old_voff;

		if (new_voff != old_voff)
			return -ENOENT;
		if (memcmp(new_info, old_info,
			   sizeof(struct ea_information)) != 0) {
			err = ntfs_log_txn_update_resident(
				et->t, et->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				ei_off, new_voff,
				new_info, sizeof(struct ea_information),
				old_info, sizeof(struct ea_information));
			if (err)
				return err;
		}
	}
	return 0;
}

/*
 * Round 220, 134(c): stage only the $EA half of the pair, against
 * the record supplied. Same case split as stage_ea_info, plus the
 * non-resident shapes:
 *
 *   - present at begin, absent at stage: DeleteAttribute from the
 *     begin-time bytes, plus the $Bitmap ClearBits for every real
 *     old run when begin was non-resident (the xattr removal
 *     branch's shape) — without them replay would leave the freed
 *     $EA clusters marked allocated;
 *   - present both times, live non-resident, begin resident: the
 *     conversion, Delete+Create plus the $Bitmap SetBits for its
 *     clusters and a value flush (round 134, G76);
 *   - present both times, live non-resident, begin non-resident:
 *     the already-non-resident update — mapping-pairs and size
 *     updates plus the bitmap delta and a value flush, the
 *     truncate/xattr machinery, named (stage_xattr_ads);
 *   - present both times, live resident, begin non-resident: a
 *     flip back, which ntfs_write_ea never produces (it only
 *     converts resident -> non-resident, no make-resident call
 *     in ea.c) — abort, fail closed.
 */
static int stage_ea_value(struct ntfs_journal_ea *et,
			  struct ntfs_inode *ni,
			  const struct mft_record *mrec,
			  u64 ea_mft,
			  u64 vcn, u16 cluster_off, u64 page_lcn)
{
	const struct attr_record *ea;
	u16 ea_off = 0;
	size_t i;
	int err;

	ea = find_attr(mrec, AT_EA, NULL, 0, &ea_off);
	if (!et->ea_present) {
		if (!ea)
			return 0;
		/* The pair was created by this op: stage it as a
		 * CreateAttribute. Round 229: when the created $EA
		 * is non-resident, stage the $Bitmap SetBits for
		 * its value clusters too (stage_ea_converted_bitmap,
		 * the conversion path's call) — without them a
		 * crash between the commit and the op-end
		 * force-write replays the $EA reference onto a
		 * $Bitmap bit still clear (ntfsck flags the
		 * mismatch, and the cluster could double-allocate).
		 * The value BYTES are data, never journaled: such
		 * a crash still loses the value itself, only the
		 * volume stays consistent. A resident created $EA
		 * has no clusters, so nothing to stage. */
		err = stage_create_attr_at(et->t, et->vol, MREF(ea_mft),
					   mrec, AT_EA, NULL, 0, false);
		if (err)
			return err;
		if (ea->non_resident)
			return stage_ea_converted_bitmap(et, ea);
		return 0;
	}
	if (!ea) {
		/* The $EA was removed by this op: DeleteAttribute
		 * from the begin-time bytes, then the $Bitmap
		 * ClearBits for its clusters when begin was
		 * non-resident (round 220). */
		err = ntfs_log_txn_delete_attr(
			et->t, et->vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			et->ea_attr_off, et->ea_old, et->ea_old_len);
		if (err)
			return err;
		if (!((const struct attr_record *)et->ea_old)->non_resident)
			return 0;
		for (i = 0; et->ea_old_rl[i].length; i++) {
			if (et->ea_old_rl[i].lcn < 0)
				continue;
			err = stage_bitmap_range_txn(
				et->vol, et->t, (u64)et->ea_old_rl[i].lcn,
				et->ea_old_rl[i].length, false);
			if (err)
				return err;
		}
		return 0;
	}
	if (ea_off != et->ea_attr_off)
		return -ENOENT;
	/* Round 126, G67: the half must still sit in the record
	 * begin found it in (see stage_ea_info). */
	if (MREF(ea_mft) != MREF(et->ea_mft))
		return -ENOENT;
	if (ea->non_resident) {
		if (!((const struct attr_record *)et->ea_old)->non_resident) {
			/* Round 134, G76: the $EA converted resident
			 * -> non-resident in this op (the begin
			 * snapshot holds it resident). Stage it as
			 * Delete+Create (the G75 shape):
			 * DeleteAttribute with the begin-time bytes as
			 * undo, CreateAttribute with the live header.
			 * The $EA_INFORMATION record above is
			 * unaffected — it sits before the $EA, and the
			 * conversion does not move it. Then the $Bitmap
			 * SetBits for the clusters the converted $EA
			 * gained, and the value flush (flush_ea_value)
			 * before the commit. A resident $EA value
			 * update keeps the old path below. */
			err = ntfs_log_txn_delete_attr(
				et->t, et->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				et->ea_attr_off, et->ea_old, et->ea_old_len);
			if (err)
				return err;
			err = stage_create_attr_at(et->t, et->vol,
						   MREF(ea_mft), mrec, AT_EA,
						   NULL, 0, false);
			if (err)
				return err;
			err = stage_ea_converted_bitmap(et, ea);
			if (err)
				return err;
			err = flush_ea_value(et, ni);
			if (err)
				return err;
			return 0;
		}
		/* Round 220, 134(c): the $EA was already
		 * non-resident at begin and still is — an update,
		 * not a conversion. Sizes + mapping pairs + bitmap
		 * delta, the truncate machinery, named
		 * (stage_xattr_ads). */
		{
			struct ntfs_volume *vol = et->vol;
			struct mft_attr_snapshot new_snap;
			struct runlist_element *new_rl = NULL;
			struct lcn_range *freed = NULL, *allocd = NULL;
			size_t new_count = 0;
			int err2;

			err2 = snapshot_mft_attr(mrec, AT_EA, NULL, 0,
						 (u64)-1, &new_snap);
			if (err2)
				return err2;
			new_rl = ntfs_mapping_pairs_decompress(vol, ea,
							       NULL,
							       &new_count);
			if (IS_ERR(new_rl)) {
				err2 = PTR_ERR(new_rl);
				new_rl = NULL;
				goto out_free;
			}
			/* The mapping pairs first (redo order is
			 * extend the runs, then the sizes that name
			 * them), then the sizes — the truncate class
			 * stages the same way, through the dedicated
			 * mapping-pairs op, not a raw
			 * UpdateResidentValue on the pairs bytes: the
			 * replay validates the pairs against the sizes,
			 * and a raw value update leaves them
			 * disagreeing. A header change (flags, name or
			 * pairs offset moved) is not describable here;
			 * abort to unjournaled rather than log a
			 * half-described attribute. */
			if (new_snap.flags != et->ea_snap.flags ||
			    new_snap.name_off != et->ea_snap.name_off ||
			    new_snap.pairs_off != et->ea_snap.pairs_off) {
				err2 = -ENOENT;
				goto out_free;
			}
			if (new_snap.pairs_len != et->ea_snap.pairs_len ||
			    memcmp(new_snap.pairs, et->ea_snap.pairs,
				   new_snap.pairs_len)) {
				err2 = ntfs_log_txn_update_mapping_pairs(
					et->t, vol->log_mft_data_attr,
					vcn, cluster_off, page_lcn,
					ea_off, new_snap.pairs_off,
					new_snap.flags, new_snap.name_off,
					new_snap.pairs, new_snap.pairs_len,
					et->ea_snap.flags,
					et->ea_snap.name_off,
					et->ea_snap.pairs_off,
					et->ea_snap.pairs,
					et->ea_snap.pairs_len);
				if (err2)
					goto out_free;
			}
			if (new_snap.alloc != et->ea_snap.alloc ||
			    new_snap.valid != et->ea_snap.valid ||
			    new_snap.data != et->ea_snap.data ||
			    new_snap.total != et->ea_snap.total) {
				err2 = ntfs_log_txn_set_attr_sizes(
					et->t, vol->log_mft_data_attr,
					vcn, cluster_off, page_lcn,
					ea_off, new_snap.alloc,
					new_snap.valid, new_snap.data,
					new_snap.total,
					et->ea_snap.alloc,
					et->ea_snap.valid,
					et->ea_snap.data,
					et->ea_snap.total);
				if (err2)
					goto out_free;
			}
			/* Round 153: the first decompress above (same
			 * call, same attribute) is only a validity
			 * probe — its runlist is never used — so free
			 * it before re-decompressing, or the first 4
			 * KiB runlist leaks on every call. */
			kvfree(new_rl);
			new_rl = ntfs_mapping_pairs_decompress(vol, ea,
							       NULL,
							       &new_count);
			if (IS_ERR(new_rl)) {
				err2 = PTR_ERR(new_rl);
				new_rl = NULL;
				goto out_free;
			}
			freed = kmalloc_array(et->ea_old_count + new_count,
					      sizeof(*freed), GFP_KERNEL);
			allocd = kmalloc_array(et->ea_old_count + new_count,
					       sizeof(*allocd), GFP_KERNEL);
			if (!freed || !allocd) {
				err2 = -ENOMEM;
				goto out_free;
			}
			/* lcn_ranges_sub returns the range COUNT
			 * (>= 0) or -ENOSPC: a positive count is
			 * success, not an error (the truncate class
			 * stages the same way). */
			{
				int n_freed, n_allocd;

				n_freed = lcn_ranges_sub(et->ea_old_rl,
							 new_rl, freed,
							 et->ea_old_count +
							 new_count);
				n_allocd = lcn_ranges_sub(new_rl,
							  et->ea_old_rl,
							  allocd,
							  et->ea_old_count +
							  new_count);
				if (n_freed < 0 || n_allocd < 0) {
					err2 = -ENOSPC;
					goto out_free;
				}
				for (i = 0; i < (size_t)n_freed && !err2; i++)
					err2 = stage_bitmap_range_txn(
						vol, et->t, freed[i].lcn,
						freed[i].len, false);
				for (i = 0; i < (size_t)n_allocd && !err2; i++)
					err2 = stage_bitmap_range_txn(
						vol, et->t, allocd[i].lcn,
						allocd[i].len, true);
				if (err2)
					goto out_free;
			}
			/* The value bytes land before the commit
			 * append (flush_ea_value), the conversion
			 * branch's rule. */
			err2 = flush_ea_value(et, ni);
		out_free:
			kfree(new_snap.pairs);
			kvfree(new_rl);
			kfree(freed);
			kfree(allocd);
			return err2;
		}
	}
	/* Live resident: a non-resident -> resident flip is not a
	 * live shape (ntfs_write_ea only converts resident ->
	 * non-resident) — abort, fail closed. */
	if (((const struct attr_record *)et->ea_old)->non_resident)
		return -ENOENT;
	{
		const struct attr_record *old_ea =
			(const struct attr_record *)et->ea_old;
		u16 old_voff =
			le16_to_cpu(old_ea->data.resident.value_offset);
		u16 new_voff =
			le16_to_cpu(ea->data.resident.value_offset);
		u16 old_vlen =
			le16_to_cpu(old_ea->data.resident.value_length);
		u16 new_vlen =
			le16_to_cpu(ea->data.resident.value_length);
		const u8 *new_ea = (const u8 *)ea + new_voff;
		const u8 *old_ea_val = (const u8 *)old_ea + old_voff;

		if (new_voff != old_voff)
			return -ENOENT;
		if (new_vlen != old_vlen ||
		    memcmp(new_ea, old_ea_val, old_vlen) != 0) {
			err = ntfs_log_txn_update_resident(
				et->t, et->vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				ea_off, new_voff,
				new_ea, new_vlen,
				old_ea_val, old_vlen);
			if (err)
				return err;
		}
	}
	return 0;
}

/*
 * Stage the $EA_INFORMATION + $EA pair, net effect. The values are
 * re-read from the mapped record at stage time — resident $EA
 * writes land straight in the mapped record, so the stage sees the
 * final bytes. Cases:
 *
 *   - absent at begin, present at stage: CreateAttribute for the
 *     pair (the create_ea pattern), $EA_INFORMATION first;
 *   - present at begin, absent at stage: DeleteAttribute for the
 *     pair, $EA first (the live removal order), from the
 *     begin-time bytes;
 *   - present both times: UpdateResidentValue for each value that
 *     changed, whole value, any length (the xattr-proven
 *     length-change path). The attributes must still sit where
 *     begin found them and keep their value offsets; a move
 *     aborts.
 *   - a half-pair at either end: -ENOENT (refusing to guess).
 *   - a non-resident $EA at stage that was resident at begin: the
 *     conversion is staged as Delete+Create plus the $Bitmap
 *     SetBits for its clusters and a value flush (round 134, G76).
 *   - a non-resident $EA at stage that was already non-resident
 *     at begin: the update is staged as mapping-pairs / size
 *     updates plus the bitmap delta and a value flush (round 220,
 *     134(c)).
 * The per-half staging lives in stage_ea_info / stage_ea_value;
 * this orchestrator keeps the cross-half decision tree and the
 * record order. A split pair stages through stage_ea_split.
 */
/* @ea_mft is the record holding the pair at stage (base record
 * or an extent, full mref): the CreateAttribute stages use it for
 * their coordinates (round 111, G58). @mrec is that record's
 * bytes; @vcn/@cluster_off/@page_lcn are its coordinates. */
static int stage_ea(struct ntfs_journal_ea *et,
		    struct ntfs_inode *ni,
		    const struct mft_record *mrec,
		    u64 ea_mft,
		    u64 vcn, u16 cluster_off, u64 page_lcn)
{
	const struct attr_record *ei, *ea;
	u16 ei_off = 0, ea_off = 0;
	int err;

	ei = find_attr(mrec, AT_EA_INFORMATION, NULL, 0, &ei_off);
	ea = find_attr(mrec, AT_EA, NULL, 0, &ea_off);
	if (!et->ea_info_present && !et->ea_present) {
		if (!ei && !ea)
			return 0;
		if (!ei || !ea)
			return -ENOENT;
		/* The pair was created by this op: stage both as
		 * CreateAttributes, $EA_INFORMATION first. */
		err = stage_ea_info(et, mrec, ea_mft,
				    vcn, cluster_off, page_lcn);
		if (err)
			return err;
		return stage_ea_value(et, ni, mrec, ea_mft,
				      vcn, cluster_off, page_lcn);
	}
	if (!ei && !ea) {
		/* The pair was removed by this op: stage both as
		 * DeleteAttributes, $EA first (the live removal
		 * order), from the begin-time bytes. */
		err = stage_ea_value(et, ni, mrec, ea_mft,
				     vcn, cluster_off, page_lcn);
		if (err)
			return err;
		return stage_ea_info(et, mrec, ea_mft,
				     vcn, cluster_off, page_lcn);
	}
	if (!ei || !ea)
		return -ENOENT;
	/* Present both times: $EA_INFORMATION first, then $EA. */
	err = stage_ea_info(et, mrec, ea_mft,
			    vcn, cluster_off, page_lcn);
	if (err)
		return err;
	return stage_ea_value(et, ni, mrec, ea_mft,
			      vcn, cluster_off, page_lcn);
}

/*
 * Round 220, 134(c): stage a split pair's update, each half
 * against its own record. Only the update case reaches here: both
 * halves present at begin and present now (checked by
 * stage_ea_listed). Record order matches the single-record
 * update: $EA_INFORMATION first, then $EA.
 */
static int stage_ea_split(struct ntfs_journal_ea *et,
			  struct ntfs_inode *ni,
			  const struct mft_record *mrec_info,
			  u64 info_mft,
			  u64 info_vcn, u16 info_cluster_off,
			  u64 info_page_lcn,
			  const struct mft_record *mrec_ea,
			  u64 ea_mft,
			  u64 ea_vcn, u16 ea_cluster_off,
			  u64 ea_page_lcn)
{
	int err;

	err = stage_ea_info(et, mrec_info, info_mft,
			    info_vcn, info_cluster_off, info_page_lcn);
	if (err)
		return err;
	return stage_ea_value(et, ni, mrec_ea, ea_mft,
			      ea_vcn, ea_cluster_off, ea_page_lcn);
}

/*
 * Stage the parent's $FILE_NAME update for an EA op: one
 * UpdateFileNameRoot per $FILE_NAME in the file's record (hard links
 * update every parent), mirroring stage_xattr_filename. The EA op
 * changes no sizes, so the old sizes are the current ones; the
 * times come from the $SI snapshots — old at begin, new now — the
 * same in-memory rule as the $SI record itself, never from the
 * entry, which lags behind the log (round 73, sweep C12); the old
 * flags come from the begin snapshot's last four bytes. Round 104
 * (G38, EA half): without this the EA transaction stages its $SI
 * ctime bump with no $FILE_NAME record, so after replay the $SI
 * times and the parent entry disagree and a loser-undo has no
 * $FILE_NAME payload at all (probe_r104b: EA txn [55..60], SI36
 * [56] with the new ctime, $EA pair [57][58], no FN record; live
 * $SI ahead of the own $FILE_NAME after a synced op, T1 synced).
 */
static int stage_ea_filename(struct ntfs_journal_ea *et,
			     struct ntfs_inode *ni,
			     const struct mft_record *mrec)
{
	u64 fn_alloc, fn_data;
	u32 flags_old, flags_new;
	u8 si_new[36];
	u16 off = le16_to_cpu(mrec->attrs_offset);
	u32 used = le32_to_cpu(mrec->bytes_in_use);
	int err = 0;

	if (S_ISDIR(VFS_I(ni)->i_mode)) {
		fn_alloc = 0;
		fn_data = 0;
	} else {
		unsigned long flags;

		read_lock_irqsave(&ni->size_lock, flags);
		if (NInoSparse(ni) || NInoCompressed(ni))
			fn_alloc = ni->itype.compressed.size;
		else
			fn_alloc = ni->allocated_size;
		fn_data = ni->data_size;
		read_unlock_irqrestore(&ni->size_lock, flags);
	}
	memcpy(&flags_old, et->si_old + 32, sizeof(flags_old));
	flags_old = le32_to_cpu(flags_old);
	flags_new = le32_to_cpu(ni->flags);
	/* Round 73 (sweep C12): the dup's times come from the $SI
	 * snapshots — old at begin, new now — the same in-memory
	 * rule as the $SI record itself, never from the entry. */
	si_build(VFS_I(ni), ni, si_new);
	while (off + 8 <= used) {
		const struct attr_record *at =
			(const struct attr_record *)((const u8 *)mrec + off);
		u32 len;

		if (at->type == AT_END)
			break;
		len = le32_to_cpu(at->length);
		if (len < 8 || off + len > used)
			return -EINVAL;
		if (at->type == AT_FILE_NAME) {
			err = stage_filename_dup(et->vol, et->t, ni, at,
						 fn_alloc, fn_data,
						 flags_old,
						 fn_alloc, fn_data,
						 flags_new, et->si_old, si_new,
						 NULL);
			if (err)
				return err;
		}
		off += len;
	}
	/* Round 113 (G59): $FILE_NAME attributes in extent records. */
	return stage_filename_dup_extents(et->vol, et->t, ni,
					  fn_alloc, fn_data, flags_old,
					  fn_alloc, fn_data, flags_new,
					  et->si_old, si_new);
}

/*
 * Round 244, split-pair removal phase 1: does the live
 * $ATTRIBUTE_LIST still name record @mft_no? A pair record it no
 * longer names was emptied by the removal and freed live.
 */
static bool ea_list_names_record(struct ntfs_inode *ni, u64 mft_no)
{
	size_t off = 0;

	if (!ni->attr_list)
		return false;
	while (off + 26 <= ni->attr_list_size) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(ni->attr_list + off);
		u16 elen = le16_to_cpu(e->length);

		if (elen < 26)
			break;
		if (MREF(le64_to_cpu(e->mft_reference)) == mft_no)
			return true;
		off += elen;
	}
	return false;
}

/*
 * Round 244, split-pair removal phase 1 (design
 * docs/R240-SPLIT-PAIR-REMOVAL-DESIGN.md §4.1): stage a split
 * pair's removal, list surviving or collapsing (round
 * 245, phase 2); round 249: a single-record pair in an
 * extent stages the same way (both Deletes against the one
 * begin record, one Deallocate when it empties — the second
 * Deallocate below is guarded on distinct records). Both
 * halves are absent
 * live; each Delete stages from the begin bytes against its
 * begin record's coordinates — the live extent may already be
 * freed and unmapped (ntfs_mft_record_free writes it
 * synchronously inside ntfs_set_ea), so nothing here maps a
 * pair record. Order: Delete $EA + volume-$Bitmap ClearBits,
 * Delete $EA_INFORMATION, then Deallocate + $MFT:$BITMAP
 * ClearBits for each pair record the live list no longer names
 * (emptied by the removal; undo is the begin whole-record
 * snapshot). Deletes before Deallocate is load-bearing: replay
 * skips a Delete targeting the already-free record (G45), and
 * undo runs the Deallocate's Initialize first, restoring the
 * record before the Delete undos re-create the halves. The
 * list shrink stages after this in the finish, against the
 * pre-shrink layout the Deletes' offsets assume. Round 245,
 * phase 2: list collapse (no live list) stages here too —
 * ea_list_names_record is false for every non-base pair
 * record under a collapse, so each emptied pair extent gets
 * its Deallocate, and the finish stages the list's own
 * Delete after this (stage_list_collapse).
 */
static int stage_ea_split_remove(struct ntfs_journal_ea *et,
				 struct ntfs_inode *ni)
{
	struct ntfs_volume *vol = et->vol;
	u64 vcn, page_lcn;
	u16 cluster_off;
	size_t i;
	int err;

	/* Delete $EA against its begin record, then the
	 * volume-$Bitmap ClearBits for its clusters when begin
	 * was non-resident (stage_ea_value's removal branch,
	 * from begin bytes only). */
	err = mft_coords(vol, MREF(et->ea_mft), &vcn, &cluster_off,
			 &page_lcn);
	if (err)
		return err;
	err = ntfs_log_txn_delete_attr(et->t, vol->log_mft_data_attr,
				       vcn, cluster_off, page_lcn,
				       et->ea_attr_off, et->ea_old,
				       et->ea_old_len);
	if (err)
		return err;
	if (((const struct attr_record *)et->ea_old)->non_resident) {
		for (i = 0; et->ea_old_rl[i].length; i++) {
			if (et->ea_old_rl[i].lcn < 0)
				continue;
			err = stage_bitmap_range_txn(
				vol, et->t, (u64)et->ea_old_rl[i].lcn,
				et->ea_old_rl[i].length, false);
			if (err)
				return err;
		}
	}
	/* Delete $EA_INFORMATION against its begin record. */
	err = mft_coords(vol, MREF(et->ea_info_mft), &vcn,
			 &cluster_off, &page_lcn);
	if (err)
		return err;
	err = ntfs_log_txn_delete_attr(et->t, vol->log_mft_data_attr,
				       vcn, cluster_off, page_lcn,
				       et->ea_info_attr_off,
				       et->ea_info_old,
				       et->ea_info_old_len);
	if (err)
		return err;
	/* Deallocate + $MFT:$BITMAP ClearBits for each pair
	 * record the removal emptied: a non-base pair record the
	 * live list no longer names. A pair record still named
	 * (other attributes remain — R1) stages nothing. The
	 * begin snapshot is the undo; its absence is
	 * undescribable, so abort. */
	if (MREF(et->ea_mft) != ni->mft_no &&
	    !ea_list_names_record(ni, MREF(et->ea_mft))) {
		if (!et->ea_rec_old)
			return -ENOENT;
		err = stage_one_free_txn(et->t, vol, MREF(et->ea_mft),
					 et->ea_rec_old,
					 et->ea_rec_old_len);
		if (err)
			return err;
	}
	if (MREF(et->ea_info_mft) != ni->mft_no &&
	    MREF(et->ea_info_mft) != MREF(et->ea_mft) &&
	    !ea_list_names_record(ni, MREF(et->ea_info_mft))) {
		if (!et->ea_info_rec_old)
			return -ENOENT;
		err = stage_one_free_txn(et->t, vol,
					 MREF(et->ea_info_mft),
					 et->ea_info_rec_old,
					 et->ea_info_rec_old_len);
		if (err)
			return err;
	}
	return 0;
}

/*
 * Round 111, G58: stage the $EA pair for a file that already had a
 * list at begin. Resolves the pair's live record through the list:
 * both halves in one record (base or an extent) stage against it;
 * a split pair's update stages each half against its own record
 * (round 220, 134(c)), and so does a split pair's create
 * (round 222, 126(c)); a mixed begin state aborts; a removal
 * stages against the begin-time record, and a split pair's
 * removal stages from the begin snapshots (round 244, phase 1;
 * round 245, phase 2, collapse included); a half-pair stages
 * against the present half's record so stage_ea sees it and
 * aborts. Returns 0 or -errno (abort).
 */
static int stage_ea_listed(struct ntfs_journal_ea *et,
			   struct ntfs_inode *ni,
			   const struct mft_record *mrec,
			   u64 vcn, u16 cluster_off, u64 page_lcn)
{
	struct ntfs_volume *vol = et->vol;
	u64 ei_mref = 0, ea_mref = 0;
	int err;

	if (find_list_mft(ni, AT_EA_INFORMATION, NULL, 0, 0, &ei_mref))
		ei_mref = 0;
	if (find_list_mft(ni, AT_EA, NULL, 0, 0, &ea_mref))
		ea_mref = 0;
	if (ei_mref && ea_mref && ei_mref != ea_mref) {
		/* Round 220, 134(c): a split pair. The update case
		 * stages (both halves present at begin and now, each
		 * against its own record); round 222, 126(c): the
		 * create case stages too (both halves absent at
		 * begin, both present now — the branch condition
		 * guarantees the stage side — each half's
		 * CreateAttribute against its own record, via the
		 * same per-half helpers as the single-record
		 * create). A mixed begin state (one half present
		 * at begin, the other created by this op) fails
		 * closed below, but is unreachable: begin rejects
		 * a half-pair outright (round 111), so a live
		 * carrier's present flags are always equal. The
		 * mixed op itself runs unjournaled — the handler
		 * tears the stale half down and recreates the
		 * pair (rounds 224/225) and the round-239 op-end
		 * force-write lands it; round 291 measured both
		 * half-pair shapes on this listed-split fixture
		 * (crash after the op and the pre-force-write
		 * snapshot both converge old-or-new whole).
		 * A split removal never reaches here — both
		 * halves are absent live, so it stages in the
		 * both-absent branch below (round 244). */
		struct ntfs_inode *info_ni = NULL, *ea_ni = NULL;
		const struct mft_record *info_m, *ea_m;
		u64 info_vcn, info_page_lcn, ea_vcn, ea_page_lcn;
		u16 info_cluster_off, ea_cluster_off;

		if (et->ea_info_present && et->ea_present) {
			/* Update case: both halves present at begin
			 * and now. Fall through to stage_ea_split. */
		} else if (!et->ea_info_present && !et->ea_present) {
			/* Create case: both halves absent at begin,
			 * both present now. Fall through to
			 * stage_ea_split, whose per-half helpers
			 * stage each CreateAttribute. */
		} else {
			return -ENOENT;
		}
		if (MREF(ei_mref) == ni->mft_no) {
			info_m = mrec;
			info_vcn = vcn;
			info_cluster_off = cluster_off;
			info_page_lcn = page_lcn;
		} else {
			info_m = map_extent_mft_record(ni, ei_mref,
						       &info_ni);
			if (IS_ERR(info_m))
				return PTR_ERR(info_m);
			err = mft_coords(vol, MREF(ei_mref), &info_vcn,
					 &info_cluster_off, &info_page_lcn);
			if (err) {
				unmap_extent_mft_record(info_ni);
				return err;
			}
		}
		if (MREF(ea_mref) == ni->mft_no) {
			ea_m = mrec;
			ea_vcn = vcn;
			ea_cluster_off = cluster_off;
			ea_page_lcn = page_lcn;
		} else {
			ea_m = map_extent_mft_record(ni, ea_mref, &ea_ni);
			if (IS_ERR(ea_m)) {
				err = PTR_ERR(ea_m);
				goto out_unmap_info;
			}
			err = mft_coords(vol, MREF(ea_mref), &ea_vcn,
					 &ea_cluster_off, &ea_page_lcn);
			if (err)
				goto out_unmap_both;
		}
		err = stage_ea_split(et, ni, info_m, ei_mref,
				     info_vcn, info_cluster_off,
				     info_page_lcn, ea_m, ea_mref,
				     ea_vcn, ea_cluster_off, ea_page_lcn);
	out_unmap_both:
		if (ea_ni)
			unmap_extent_mft_record(ea_ni);
	out_unmap_info:
		if (info_ni)
			unmap_extent_mft_record(info_ni);
		return err;
	}
	if (ei_mref || ea_mref) {
		u64 mref = ei_mref ? ei_mref : ea_mref;

		if (MREF(mref) == ni->mft_no) {
			return stage_ea(et, ni, mrec, mref,
					vcn, cluster_off, page_lcn);
		} else {
			struct ntfs_inode *ext_ni = NULL;
			struct mft_record *em;
			u64 evcn, epage_lcn;
			u16 ecluster_off;

			em = map_extent_mft_record(ni, mref, &ext_ni);
			if (IS_ERR(em))
				return PTR_ERR(em);
			err = mft_coords(vol, MREF(mref), &evcn,
					 &ecluster_off, &epage_lcn);
			if (err) {
				unmap_extent_mft_record(ext_ni);
				return err;
			}
			err = stage_ea(et, ni, em, mref,
				       evcn, ecluster_off, epage_lcn);
			unmap_extent_mft_record(ext_ni);
			return err;
		}
	}
	/* Both absent: a removal. Stage against the begin-time
	 * record (et->ea_mft), or the base record when the pair was
	 * absent at begin too (stage_ea then returns 0 — the pair
	 * was never there). Round 244, phase 1: a pair split at
	 * begin stages its removal from the begin snapshots
	 * (stage_ea_split_remove); a list collapse stages its
	 * own Delete in the finish (round 245, phase 2).
	 * Round 249: a single-record pair in an extent does the
	 * same — mapping the begin extent here was the
	 * dead-extent shape round 248 fixed on the ADS side:
	 * when the pair was sole in the extent, the live path
	 * had already emptied and freed it (sequence bumped),
	 * so the map hit the stale-extent ntfs_error, set the
	 * filesystem read-only and aborted staging, leaving
	 * the removal to the force-write net. Removal staging
	 * maps nothing. */
	if (!et->ea_mft)
		return stage_ea(et, ni, mrec, (u64)ni->mft_no,
				vcn, cluster_off, page_lcn);
	if (MREF(et->ea_mft) == ni->mft_no)
		return stage_ea(et, ni, mrec, et->ea_mft,
				vcn, cluster_off, page_lcn);
	return stage_ea_split_remove(et, ni);
}

int ntfs_journal_ea_finish(struct ntfs_journal_ea *et,
			   struct ntfs_inode *ni,
			   const struct mft_record *mrec,
			   bool *aborted_out)
{
	struct ntfs_volume *vol = et->vol;
	ntfs_log_txn_t *t = et->t;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (aborted_out)
		*aborted_out = false;

	/* Round 115, G61: the $MFT-extension staging first (the
	 * xattr class's order, round 107, G42). A first extension
	 * stages (Initialize per new extent, Deallocate+Initialize
	 * for the base — the G40a whole-record replacement, no
	 * Deletes and no list CreateAttribute — the non-resident
	 * list's value, $MFT:$BITMAP SetBits); a second extension
	 * aborts D7 with the flag set (G67); no extension stages
	 * nothing. The later stages then read their offsets
	 * against the post-extension layout. Round 194 added an EA
	 * op-end force-write (ea.c) that lands the extension at
	 * op-end when the op grew extents; the flag remains the
	 * durability net when staging aborts and the force-write does
	 * not cover it — it forces the $MFT layout to disk at the
	 * next begin. */
	err = stage_ea_mft_extension(et, ni, mrec);
	ntfs_test_ea_mft_ext_err = err;
	if (err)
		goto out_abort;

	err = mft_coords(vol, ni->mft_no, &vcn, &cluster_off,
			 &page_lcn);
	if (err)
		goto out_abort;

	/* $SI first: the handler's success path only bumps ctime,
	 * and ntfs_set_ea sets/clears the HasEA flag in ni->flags. */
	err = stage_si_36(vol, t, et->si_old, et->si_attr_off,
			  et->si_value_off, ni, mrec,
			  vcn, cluster_off, page_lcn);
	if (err)
		goto out_abort;
	/* Round 111, G58: a pair CREATE grows the list by two
	 * entries — the list-value update goes BEFORE stage_ea
	 * (the Creates' live offsets are valid only against the
	 * post-update layout). A pair REMOVE shrinks it — after
	 * stage_ea (below). An update leaves the list unchanged. */
	if (et->had_list && ni->attr_list &&
	    ni->attr_list_size > et->list_old_len) {
		err = stage_xattr_list_update(vol, t, ni, mrec,
					      vcn, cluster_off, page_lcn,
					      et->list_old,
					      et->list_old_len);
		if (err)
			goto out_abort;
	}
	/* Round 115, G61: when the extension staging ran for a pair
	 * CREATE, both halves ride the Initializes — the base half
	 * in the base record's live bytes, the extent half in its
	 * extent's Initialize — so the pair stage stages nothing
	 * (a CreateAttribute here would duplicate the base half).
	 * An update that also extended is unreachable ($EA growth
	 * converts to non-resident first), but if it ever happened
	 * the normal pair stage runs: it now stages an
	 * already-non-resident $EA (round 220, 134(c)) and aborts
	 * only on a moved pair, the safe fallback. */
	if (et->ext_staged && !et->ea_info_present && !et->ea_present) {
		err = 0;
	} else if (et->had_list) {
		err = stage_ea_listed(et, ni, mrec,
				      vcn, cluster_off, page_lcn);
	} else {
		err = stage_ea(et, ni, mrec, (u64)ni->mft_no,
			       vcn, cluster_off, page_lcn);
	}
	if (err)
		goto out_abort;
	/* Round 245, split-pair removal phase 2: the removal
	 * collapsed the list (had one at begin, none now — the
	 * live path deleted the $ATTRIBUTE_LIST itself). Stage
	 * its Delete after the pair Deletes and any Deallocate,
	 * from the begin snapshot; attr_list_size is stale
	 * after a collapse, so this is checked before the
	 * shrink branch and never inferred from sizes. */
	if (et->had_list && !ni->attr_list) {
		err = stage_list_collapse(vol, t, ni, mrec,
					  vcn, cluster_off, page_lcn,
					  &et->list_snap,
					  et->list_old,
					  et->list_old_len);
		if (err)
			goto out_abort;
	/* Round 111, G58: a SHRUNK list (a pair removal) goes
	 * AFTER stage_ea — the Deletes' begin-time offsets are
	 * valid only against the pre-update layout. A same-size
	 * change goes after too. */
	} else if (et->had_list &&
	    (ni->attr_list_size < et->list_old_len ||
	     (ni->attr_list_size == et->list_old_len &&
	      memcmp(ni->attr_list, et->list_old,
		     ni->attr_list_size) != 0))) {
		err = stage_xattr_list_update(vol, t, ni, mrec,
					      vcn, cluster_off, page_lcn,
					      et->list_old,
					      et->list_old_len);
		if (err)
			goto out_abort;
	}
	/* The parent's $FILE_NAME last, the setattr class's order:
	 * the ctime bump moves $SI times, so the entry's times move
	 * with them (round 104, G38). */
	err = stage_ea_filename(et, ni, mrec);
	if (err)
		goto out_abort;
	if (ntfs_log_txn_is_empty(t))
		goto out_abort;
	return ntfs_journal_ea_commit(et, ni);

out_abort:
	if (aborted_out)
		*aborted_out = true;
	ntfs_journal_ea_abort(et);
	return 0;
}

/* ---- compressed-write (Phase 3) -------------------------------------- */

struct ntfs_journal_cwrite {
	struct ntfs_volume *vol;
	ntfs_log_txn_t *t;
	/* The $DATA sizes + mapping pairs as they stood at begin,
	 * before the write. */
	struct mft_attr_snapshot snap;
	bool snap_ok;
	/* The $STANDARD_INFORMATION's first 36 bytes (four times +
	 * file_attributes) as they stood at begin, built from
	 * in-memory vi/ni state — never from the mapped record,
	 * which lags behind the log. */
	u8 si_old[36];
	u16 si_attr_off;
	u16 si_value_off;
	/* The $STANDARD_INFORMATION flags as they stood at begin,
	 * from in-memory ni->flags — the parent $FILE_NAME old dup
	 * takes its flags from here. NOT from the mapped record:
	 * the flags handler updates ni->flags but never the $SI
	 * record bytes, so the mapped value lags and stages a
	 * wrong undo for handler-flagged files. The truncate
	 * class sourced its flags from the mapped record until
	 * round 71 (sweep C10) aligned it; see
	 * cwrite_snapshot. */
	u32 si_flags_old;
	/* The parent $FILE_NAME's allocated size as it stood at
	 * begin: ni->itype.compressed.size for a compressed file,
	 * the same rule ntfs_inode_sync_filename applies. */
	u64 fn_alloc_old;
	/* The run list as it stood at begin: a copy of
	 * ni->runlist.rl up to and including its length-0
	 * terminator. The bitmap delta is the set difference
	 * between this and the live run list. */
	struct runlist_element *old_rl;
	size_t old_count;
	/* Round 116, G62: copy of the base record's used bytes at
	 * begin, and $MFT's sizes + list length — the spill-staging
	 * side, mirroring the truncate class (round 114, G60). The
	 * record copy is the Deallocate undo for the whole-record
	 * replacement; the $MFT scalars are the growth check's
	 * begin side (a grown $MFT aborts D7 — the same rule the
	 * xattr/EA classes use). data_size is i_size_read(), not
	 * ni->data_size (round 115: the allocator never updates
	 * ni->data_size). */
	u8 *rec_old;
	u32 rec_old_len;
	s64 mft_data_alloc, mft_data_size;
	s64 mft_bmp_alloc, mft_bmp_size;
	u32 mft_list_len;
	/* Round 116, G62: the stage spilled $DATA to a new extent
	 * record (first extension) and staged the extension. The
	 * commit stamps MR_LSN into the extent records too. */
	bool ext_staged;
	/* Round 134, G76: the $DATA was resident at begin and
	 * converted to non-resident inside the write. The begin
	 * snapshot records its begin offset/length (data_begin_off /
	 * data_begin_len) and its value length in snap.data; the
	 * finish stages the conversion as Delete+Create instead of
	 * the pairs/sizes records. A resident $DATA at begin has no
	 * pairs, so snap.pairs stays NULL and snap.attr_off is the
	 * begin offset (the finish's offset check reads it). */
	bool data_was_resident;
	u16 data_begin_off;
	u32 data_begin_len;
};

static void free_cwrite_snapshot(struct ntfs_journal_cwrite *t)
{
	if (!t)
		return;
	free_snapshot(&t->snap);
	kfree(t->rec_old);
	t->rec_old = NULL;
	t->rec_old_len = 0;
	kfree(t->old_rl);
	t->old_rl = NULL;
	t->old_count = 0;
}

/*
 * Snapshot the $DATA sizes + pairs, the $SI flags and 36 bytes, and
 * the run list before a compressed write mutates them. Mirrors
 * truncate_snapshot (same fields, same order, same window: the
 * snapshot is taken before log_txn_lock, and the stage re-verifies
 * the attribute offset before staging anything), plus the $SI 36
 * bytes the write's mtime bump moves. A non-resident $DATA takes
 * snapshot_mft_attr as before; a resident one (round 134, G76)
 * takes the resident branch below — it converts inside the write,
 * and the finish stages the conversion as Delete+Create.
 */
static int cwrite_snapshot(struct ntfs_volume *vol,
			   struct ntfs_inode *ni,
			   struct ntfs_journal_cwrite *t)
{
	struct mft_record *m;
	struct inode *vi = VFS_I(ni);
	int err;

	err = ntfs_attr_map_whole_runlist(ni);
	if (err)
		return err;
	m = map_mft_record(ni);
	if (IS_ERR(m))
		return PTR_ERR(m);
	/* Round 134, G76: a resident $DATA converts inside the
	 * write. snapshot_mft_attr requires non-resident, so
	 * snapshot the resident form directly: its begin
	 * offset/length (the Delete's undo comes from rec_old at
	 * that offset) and its value length in snap.data (the
	 * $FILE_NAME dup's old size). snap.attr_off is the begin
	 * offset, so the finish's offset check reads it; the
	 * pairs/sizes fields stay zero — the finish stages
	 * Delete+Create instead of pairs/sizes for a conversion. */
	{
		const struct attr_record *da;
		u16 da_off = 0;

		da = find_attr(m, AT_DATA, NULL, 0, &da_off);
		if (!da) {
			err = -ENOENT;
		} else if (!da->non_resident) {
			t->data_was_resident = true;
			t->data_begin_off = da_off;
			t->data_begin_len = le32_to_cpu(da->length);
			t->snap.attr_off = da_off;
			t->snap.data = le32_to_cpu(
				da->data.resident.value_length);
		} else {
			err = snapshot_mft_attr(m, AT_DATA, NULL, 0,
						(u64)-1, &t->snap);
		}
	}
	if (!err) {
		const struct attr_record *si;
		u16 si_off = 0;

		si = find_attr(m, AT_STANDARD_INFORMATION, NULL, 0, &si_off);
		if (!si || si->non_resident ||
		    le16_to_cpu(si->data.resident.value_offset) + 36 >
			    le32_to_cpu(si->length))
			err = -ENOENT;
		else {
			t->si_attr_off = si_off;
			t->si_value_off =
				le16_to_cpu(si->data.resident.value_offset);
		}
	}
	if (!err) {
		/* The parent's allocated size as it stands: the
		 * compressed size for a compressed file, the
		 * $DATA's allocated size otherwise — the rule
		 * ntfs_inode_sync_filename applies when it
		 * refreshes the parent's $FILE_NAME. */
		if (NInoSparse(ni) || NInoCompressed(ni))
			t->fn_alloc_old = ni->itype.compressed.size;
		else
			t->fn_alloc_old = t->snap.alloc;
		/* The $STANDARD_INFORMATION flags from in-memory
		 * ni->flags — NOT from the mapped record, where
		 * the truncate class reads them. The flags
		 * handler (ntfs_new_attr_flags) updates ni->flags
		 * but never the $SI record bytes, so a file
		 * flagged compressed through it carries 0x800 in
		 * ni->flags and 0x0 in its mapped $SI; the
		 * parent's entry is refreshed from ni->flags, so
		 * the in-memory value is the entry's logical old
		 * value and the mapped one stages a wrong undo
		 * (it would clear COMPRESSED from the entry on
		 * replay — the first version of this class did
		 * exactly that, and the overwrite test caught it:
		 * its $FILE_NAME undo carried flags 0x0 against a
		 * live entry of 0x800). The setattr carrier
		 * sources its flags the same way. A compressed
		 * write never changes the flags, so the old and
		 * new values agree; the $SI 36-byte record
		 * carries them either way. */
		t->si_flags_old = le32_to_cpu(ni->flags);
		/* The $SI 36 bytes from in-memory state, the
		 * setattr form: the mapped record lags behind the
		 * log, so a mapped snapshot's undo would restore
		 * the pre-previous state. */
		si_build(vi, ni, t->si_old);
	}
	/* Round 116, G62: copy the base record's used bytes, before
	 * the mutation. The record is already mapped for the $DATA /
	 * $SI snapshots above; the stage diffs this copy against the
	 * live $ATTRIBUTE_LIST to find the attributes the write
	 * moved to a new extent record. A copy failure is a begin
	 * failure (the op proceeds unjournaled, as for any snapshot
	 * failure). */
	if (!err) {
		u32 used = le32_to_cpu(m->bytes_in_use);

		if (used < (u32)le16_to_cpu(m->attrs_offset) + 8 ||
		    used > vol->mft_record_size) {
			err = -EIO;
		} else {
			t->rec_old = kmemdup(m, used, GFP_KERNEL);
			if (!t->rec_old)
				err = -ENOMEM;
			else
				t->rec_old_len = used;
		}
	}
	/* Round 116, G62: snapshot $MFT's sizes and list length,
	 * the growth check's begin side. Read without the $MFT
	 * lock: the values only change on $MFT growth, and any
	 * imprecision fails closed (a spurious abort). data_size
	 * is i_size_read(), not ni->data_size (round 115: the
	 * allocator never updates ni->data_size). */
	if (!err) {
		struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
		struct ntfs_inode *bmp_ni = NTFS_I(vol->mftbmp_ino);

		t->mft_data_alloc = mft_ni->allocated_size;
		t->mft_data_size = i_size_read(vol->mft_ino);
		t->mft_bmp_alloc = bmp_ni->allocated_size;
		t->mft_bmp_size = i_size_read(vol->mftbmp_ino);
		t->mft_list_len = mft_ni->attr_list_size;
	}
	unmap_mft_record(ni);
	if (err)
		return err;
	t->snap_ok = true;
	{
		struct runlist_element *rl;
		size_t n = 0;

		down_read(&ni->runlist.lock);
		rl = ni->runlist.rl;
		if (rl) {
			while (rl[n].length)
				n++;
			n++; /* the length-0 terminator */
			t->old_rl = kmalloc_array(n,
						  sizeof(*t->old_rl),
						  GFP_NOFS);
			if (t->old_rl) {
				memcpy(t->old_rl, rl,
				       n * sizeof(*t->old_rl));
				t->old_count = n;
			}
		}
		up_read(&ni->runlist.lock);
		if (!t->old_rl) {
			/* Round 134, G76: a resident $DATA has no run
			 * list at all — an empty run list, not an
			 * error. The bitmap delta is then every live
			 * run, all allocated by this write. */
			t->old_rl = kmalloc_array(1, sizeof(*t->old_rl),
						  GFP_NOFS);
			if (!t->old_rl)
				return -ENOMEM;
			memset(t->old_rl, 0, sizeof(*t->old_rl));
			t->old_count = 1;
		}
	}
	return 0;
}

int ntfs_journal_cwrite_begin(struct ntfs_volume *vol,
			      struct ntfs_inode *ni,
			      struct ntfs_journal_cwrite **out)
{
	struct ntfs_journal_cwrite *t;
	int err;

	*out = NULL;
	if (!vol->log_writer)
		return 0;
	/* Regular files only, compressed only. A resident $DATA is
	 * journaled too since round 134 (G76): it converts inside
	 * the write, and the begin snapshots it so the finish can
	 * stage the conversion as Delete+Create. An attribute list
	 * (the $DATA may span extent records), an attribute inode
	 * (ADS writes are the xattr class's domain), or an
	 * encrypted file: unjournaled. */
	if (!S_ISREG(VFS_I(ni)->i_mode) ||
	    ni->attr_list || NInoAttr(ni) || NInoEncrypted(ni) ||
	    !NInoCompressed(ni))
		return 0;
	t = kmalloc(sizeof(*t), GFP_NOFS);
	if (!t)
		return -ENOMEM;
	/* Initialize every field at begin: kmalloc does not zero
	 * (round 25: an uninitialized txn field corrupted the
	 * volume). */
	t->vol = vol;
	t->t = NULL;
	t->snap.pairs = NULL;
	t->snap_ok = false;
	t->si_attr_off = 0;
	t->si_value_off = 0;
	t->si_flags_old = 0;
	t->fn_alloc_old = 0;
	t->old_rl = NULL;
	t->old_count = 0;
	t->rec_old = NULL;
	t->rec_old_len = 0;
	t->mft_data_alloc = 0;
	t->mft_data_size = 0;
	t->mft_bmp_alloc = 0;
	t->mft_bmp_size = 0;
	t->mft_list_len = 0;
	t->ext_staged = false;
	t->data_was_resident = false;
	t->data_begin_off = 0;
	t->data_begin_len = 0;
	err = cwrite_snapshot(vol, ni, t);
	if (err)
		goto out_free;
	mutex_lock(&vol->log_txn_lock);
	err = ntfs_log_txn_begin(vol->log_writer, &t->t);
	if (err) {
		mutex_unlock(&vol->log_txn_lock);
		goto out_free;
	}
	/* Flush-on-pressure (round 299, as in the create begin): a
	 * burst of journaled writes fills the log the same way a
	 * burst of creates did (round 53). See the truncate begin. */
	ntfs_journal_maybe_flush_log(vol);
	atomic_inc(&vol->log_txn_open);
	/* Round 204, abort-undo step 5 (cwrite carrier): install the
	 * allocation ledger, the EA/xattr/rename shape (rounds
	 * 199/200/202/203). Every cluster run and $MFT record this
	 * write allocates is recorded until commit or abort, so the
	 * abort can append a compensating undo for them. */
	ntfs_alloc_ledger_begin(vol);
	*out = t;
	return 0;

out_free:
	free_cwrite_snapshot(t);
	kfree(t);
	return err;
}

void ntfs_journal_cwrite_abort(struct ntfs_journal_cwrite *t)
{
	if (!t)
		return;
	/* Round 204, abort-undo step 5 (cwrite carrier): when the
	 * finish staged an $MFT extension and then aborted (a later
	 * stage site failed), the extension is in memory only —
	 * neither journaled nor on disk. Mark it so the next
	 * journaled begin forces the $MFT layout to disk before
	 * snapshotting. The EA shape (round 115), keyed on this
	 * carrier's ext_staged flag; the growth-check abort itself
	 * already sets the flag inside stage_cwrite_mft_extension.
	 * The op-end force-write (ntfs_cwrite_force_write) lands
	 * the extension when it runs, so the flag is now the net
	 * for the cases the force-write does not cover. */
	if (t->ext_staged)
		t->vol->mft_ext_unjournaled = true;
	/* Round 204: append the ledger's compensating undo as an
	 * ACTIVE transaction, so the next replay clears the bits
	 * this aborted op set (design §3.1; the EA abort's shape,
	 * round 200). The ledger is read before it is snapshotted
	 * and cleared by ntfs_alloc_ledger_end below. When the
	 * append is skipped (no ledger, an incomplete or empty
	 * ledger, a staging failure, or a full compensating-tid
	 * list) fall back to a plain abort — today's leak, not a
	 * corruption. The compensating transaction is forgotten by
	 * the cwrite op-end force-write (ntfs_cwrite_force_write)
	 * once the layout is durable; until then it stays ACTIVE
	 * by design, and replaying it undoes exactly the bits the
	 * aborted op set. */
	if (!ntfs_journal_abort_append_comp(t->vol, t->t))
		(void)ntfs_log_txn_abort(t->t);
	/* Round 199: snapshot the ledger to the test hook and clear it. */
	ntfs_alloc_ledger_end(t->vol);
	atomic_dec(&t->vol->log_txn_open);
	mutex_unlock(&t->vol->log_txn_lock);
	free_cwrite_snapshot(t);
	kfree(t);
}

static int ntfs_journal_cwrite_commit(struct ntfs_journal_cwrite *t,
				      struct ntfs_inode *ni)
{
	uint64_t last_lsn = 0;
	struct mft_record *m;
	int err;

	if (!t)
		return -EINVAL;
	err = ntfs_log_txn_commit(t->t, NULL, &last_lsn);
	if (!err) {
		/* Stamp MR_LSN into the file's record before the
		 * metadata flush, as in the other commits. The
		 * finish never commits an empty transaction, so
		 * last_lsn is a real LSN here, never 0. */
		m = map_mft_record(ni);
		if (IS_ERR(m))
			err = PTR_ERR(m);
		else {
			m->lsn = cpu_to_le64(last_lsn);
			mark_mft_record_dirty(ni);
			unmap_mft_record(ni);
		}
		/* Round 116, G62: stamp the extent records too — a
		 * spilled $DATA's Initialize must not be re-applied by
		 * a second replay. No-op when there is no list. */
		if (!err)
			stamp_mr_lsn_extents(ni, last_lsn);
	}
	/* Round 199: snapshot the ledger to the test hook and clear it. */
	ntfs_alloc_ledger_end(t->vol);
	atomic_dec(&t->vol->log_txn_open);
	mutex_unlock(&t->vol->log_txn_lock);
	free_cwrite_snapshot(t);
	kfree(t);
	return err;
}

/*
 * Stage the $FILE_NAME updates for a compressed write: one
 * UpdateFileNameRoot per $FILE_NAME in the file's record, plus
 * every $FILE_NAME in an extent record (round 113, G59 —
 * stage_filename_dup_extents below). The new dup takes its sizes
 * from the live $DATA (compressed.size for the alloc, the same rule
 * ntfs_inode_sync_filename applies) and its flags from ni->flags;
 * the old dup takes its sizes/flags from the begin snapshot, never
 * from the entry (the parent's record in memory lags behind the
 * log). The times come from the $SI snapshots, old at begin and new
 * now (round 73, sweep C12 — this class stages $SI times, so its
 * $FILE_NAME must carry them too).
 */
static int stage_cwrite_filename(struct ntfs_journal_cwrite *t,
				 struct ntfs_inode *ni,
				 const struct mft_record *mrec,
				 const struct attr_record *data_attr)
{
	u64 fn_alloc_new, fn_data_new;
	u32 flags_new;
	u8 si_new[36];
	u16 off = le16_to_cpu(mrec->attrs_offset);
	u32 used = le32_to_cpu(mrec->bytes_in_use);
	int err = 0;

	if (NInoSparse(ni) || NInoCompressed(ni))
		fn_alloc_new = ni->itype.compressed.size;
	else
		fn_alloc_new = le64_to_cpu(
			data_attr->data.non_resident.allocated_size);
	fn_data_new = le64_to_cpu(data_attr->data.non_resident.data_size);
	flags_new = le32_to_cpu(ni->flags);
	si_build(VFS_I(ni), ni, si_new);
	while (off + 8 <= used) {
		const struct attr_record *at =
			(const struct attr_record *)((const u8 *)mrec + off);
		u32 len;

		if (at->type == AT_END)
			break;
		len = le32_to_cpu(at->length);
		if (len < 8 || off + len > used)
			return -EINVAL;
		if (at->type == AT_FILE_NAME) {
			err = stage_filename_dup(t->vol, t->t, ni, at,
						 t->fn_alloc_old, t->snap.data,
						 t->si_flags_old,
						 fn_alloc_new, fn_data_new,
						 flags_new, t->si_old, si_new,
						 NULL);
			if (err)
				return err;
		}
		off += len;
	}
	/* Round 113 (G59): $FILE_NAME attributes in extent records. */
	return stage_filename_dup_extents(t->vol, t->t, ni,
					  t->fn_alloc_old, t->snap.data,
					  t->si_flags_old,
					  fn_alloc_new, fn_data_new,
					  flags_new, t->si_old, si_new);
}

/*
 * Stage the $Bitmap delta for a compressed write: the clusters the
 * write freed or allocated, from the set difference of the
 * begin-time and live run lists. Factored out of the finish (round
 * 116, G62) so the spill stage stages the delta first, before the
 * extension records — the same order the truncate class uses.
 * Returns 0 or -errno.
 */
static int stage_cwrite_bitmap_delta(struct ntfs_journal_cwrite *t,
				     struct ntfs_inode *ni)
{
	struct ntfs_volume *vol = t->vol;
	ntfs_log_txn_t *txn = t->t;
	struct runlist_element *new_rl = NULL;
	size_t new_count = 0, i;
	struct lcn_range *freed = NULL, *allocd = NULL;
	int n_freed, n_allocd, err = 0;

	down_read(&ni->runlist.lock);
	if (ni->runlist.rl) {
		size_t n = 0;

		while (ni->runlist.rl[n].length)
			n++;
		n++;
		new_rl = kmalloc_array(n, sizeof(*new_rl), GFP_NOFS);
		if (new_rl) {
			memcpy(new_rl, ni->runlist.rl,
			       n * sizeof(*new_rl));
			new_count = n;
		}
	}
	up_read(&ni->runlist.lock);
	if (!new_rl)
		return -ENOMEM;
	/* Upper bound: one result range per input run. */
	freed = kmalloc_array(t->old_count + new_count,
			      sizeof(*freed), GFP_NOFS);
	allocd = kmalloc_array(t->old_count + new_count,
			       sizeof(*allocd), GFP_NOFS);
	if (!freed || !allocd) {
		err = -ENOMEM;
		goto out;
	}
	n_freed = lcn_ranges_sub(t->old_rl, new_rl,
				 freed, t->old_count + new_count);
	n_allocd = lcn_ranges_sub(new_rl, t->old_rl,
				  allocd, t->old_count + new_count);
	if (n_freed < 0 || n_allocd < 0) {
		err = -ENOSPC;
		goto out;
	}
	for (i = 0; i < (size_t)n_freed && !err; i++)
		err = stage_bitmap_range_txn(vol, txn,
					     freed[i].lcn,
					     freed[i].len, false);
	for (i = 0; i < (size_t)n_allocd && !err; i++)
		err = stage_bitmap_range_txn(vol, txn,
					     allocd[i].lcn,
					     allocd[i].len, true);
out:
	kfree(freed);
	kfree(allocd);
	kfree(new_rl);
	return err;
}

/*
 * Stage a compressed write's $MFT extension: the whole $DATA moved
 * (or shifted) out of the base record to a new extent record (round
 * 116, G62). Mirrors stage_truncate_mft_extension (round 114, G60)
 * — the same whole-record-replacement shape: Deallocate the base
 * record with the begin-time bytes as the undo, Initialize the
 * base with the live bytes as the redo, Initialize each new extent
 * record with its live bytes, the non-resident $ATTRIBUTE_LIST
 * value via the shared stage_list_value, and $MFT:$BITMAP SetBits
 * for the new records. The $SI rides the base replacement (no
 * separate $SI record), and $FILE_NAME is staged by the spill
 * caller, after the extension, with $DATA's sizes from wherever
 * $DATA lives now. A grown $MFT aborts (D7): the class stages no
 * $MFT sizes/pairs, so a grown $MFT would make the replayed
 * $MFT not cover the new record. The begin had no list (the gate
 * refuses one), so every non-base list entry is new in this
 * transaction — a second extension cannot occur here. Returns 0
 * or -errno; -ENOENT when there is nothing to stage (no list or
 * no begin-time record copy).
 */
static int stage_cwrite_mft_extension(struct ntfs_journal_cwrite *t,
				      struct ntfs_inode *ni,
				      const struct mft_record *mrec)
{
	struct ntfs_volume *vol = t->vol;
	ntfs_log_txn_t *txn = t->t;
	u64 base_mft = ni->mft_no;
	u64 ext_mrefs[8];
	int n_ext = 0, i;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err = 0;

	if (!ni->attr_list || !t->rec_old)
		return -ENOENT;
	/* $MFT growth check: the $MFT scalars are the begin
	 * snapshot; any difference is a growth (a concurrent
	 * unjournaled growth fails closed the same way). The
	 * data_size is i_size_read(), not ni->data_size (round
	 * 115: the allocator never updates ni->data_size). */
	{
		struct ntfs_inode *mft_ni = NTFS_I(vol->mft_ino);
		struct ntfs_inode *bmp_ni = NTFS_I(vol->mftbmp_ino);

		if (mft_ni->allocated_size != t->mft_data_alloc ||
		    i_size_read(vol->mft_ino) != t->mft_data_size ||
		    bmp_ni->allocated_size != t->mft_bmp_alloc ||
		    i_size_read(vol->mftbmp_ino) != t->mft_bmp_size ||
		    mft_ni->attr_list_size != t->mft_list_len) {
			vol->mft_ext_unjournaled = true;
			return -EAGAIN;
		}
	}
	/* Collect the new extent records: distinct non-base
	 * mft_reference values in the live list. The begin had no
	 * list, so every non-base entry is new in this transaction.
	 * Cap 8: one op allocates at most a handful; more aborts
	 * (D7). */
	{
		size_t off = 0;

		while (off + 26 <= ni->attr_list_size) {
			const struct attr_list_entry *e =
				(const struct attr_list_entry *)
				(ni->attr_list + off);
			u16 elen = le16_to_cpu(e->length);
			u64 mref;
			int j;

			if (elen < 26) {
				err = -EINVAL;
				goto out_abort;
			}
			mref = le64_to_cpu(e->mft_reference);
			if (MREF(mref) != base_mft) {
				for (j = 0; j < n_ext; j++)
					if (ext_mrefs[j] == mref)
						break;
				if (j == n_ext) {
					if (n_ext >= 8) {
						err = -EAGAIN;
						goto out_abort;
					}
					ext_mrefs[n_ext++] = mref;
				}
			}
			off += elen;
		}
	}
	if (n_ext == 0)
		return -ENOENT;
	/* Find the $ATTRIBUTE_LIST in the base record; record
	 * whether it is non-resident — stage_list_value needs it. */
	{
		const struct attr_record *la;
		u16 la_off = 0;
		bool list_nonres;

		la = find_attr(mrec, AT_ATTRIBUTE_LIST, NULL, 0,
			       &la_off);
		if (!la) {
			err = -ENOENT;
			goto out_abort;
		}
		list_nonres = la->non_resident;
		/* Initialize each new extent record with its live
		 * bytes. The redo is the whole record; the undo is
		 * the begin-time free state (the record was free at
		 * begin — the begin had no list, so no extent
		 * existed). */
		for (i = 0; i < n_ext; i++) {
			struct ntfs_inode *ext_ni = NULL;
			struct mft_record *em;
			u32 eused;

			em = map_extent_mft_record(ni, ext_mrefs[i],
						   &ext_ni);
			if (IS_ERR(em)) {
				err = PTR_ERR(em);
				goto out_abort;
			}
			eused = le32_to_cpu(em->bytes_in_use);
			if (eused < (u32)le16_to_cpu(em->attrs_offset) + 8 ||
			    eused > vol->mft_record_size) {
				unmap_extent_mft_record(ext_ni);
				err = -EIO;
				goto out_abort;
			}
			err = mft_coords(vol, MREF(ext_mrefs[i]),
					 &vcn, &cluster_off, &page_lcn);
			if (err) {
				unmap_extent_mft_record(ext_ni);
				goto out_abort;
			}
			err = ntfs_log_txn_init_record(
				txn, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				(u8 *)em, eused);
			unmap_extent_mft_record(ext_ni);
			if (err)
				goto out_abort;
		}
		/* Whole-record replacement of the base: Deallocate
		 * with the begin-time bytes as the undo (the record
		 * was in use then, so the undo restores it, not a
		 * free record), Initialize with the live bytes as
		 * the redo. The $SI and the $ATTRIBUTE_LIST header
		 * ride this replacement — no separate $SI record
		 * and no Delete records (round 94: a $FILE_NAME
		 * Delete would shift the base link_count 1->0). */
		err = mft_coords(vol, base_mft,
				 &vcn, &cluster_off, &page_lcn);
		if (err)
			goto out_abort;
		err = ntfs_log_txn_deallocate_record(
			txn, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			(t->rec_old), t->rec_old_len);
		if (err)
			goto out_abort;
		err = ntfs_log_txn_init_record(
			txn, vol->log_mft_data_attr,
			vcn, cluster_off, page_lcn,
			(u8 *)mrec, le32_to_cpu(mrec->bytes_in_use));
		if (err)
			goto out_abort;
		/* The list's value, non-resident only (the pairs must
		 * precede the value at replay, D4) — the xattr
		 * class's shape, via the shared stage_list_value. */
		if (list_nonres) {
			err = stage_list_value(vol, txn, ni, mrec, la);
			if (err)
				goto out_abort;
		}
	}
	/* $MFT:$BITMAP SetBits for the new records: the replayed
	 * $MFT must cover them, and the bitmap delta staged above
	 * (from the file's run list) does not touch $MFT's bits. */
	for (i = 0; i < n_ext; i++) {
		err = bitmap_coords(vol, MREF(ext_mrefs[i]),
				    &vcn, &cluster_off, &page_lcn);
		if (err)
			goto out_abort;
		err = ntfs_log_txn_set_bitmap(txn,
					      vol->log_mft_bitmap_attr,
					      vcn, cluster_off, page_lcn,
					      (u32)MREF(ext_mrefs[i]),
					      1, true);
		if (err)
			goto out_abort;
	}
	t->ext_staged = true;
	return 0;

out_abort:
	vol->mft_ext_unjournaled = true;
	/* No rollback of already-staged records: the caller aborts
	 * the whole transaction, discarding them with it. */
	return err;
}

/*
 * Stage a compressed write that spilled $DATA (with $FILE_NAME /
 * $SD) to a new extent record (round 116, G62). Mirrors
 * stage_truncate_spill (round 114, G60): the $Bitmap delta first,
 * then the extension, then the parent's $FILE_NAME with $DATA's
 * sizes from wherever $DATA lives now. The $SI rides the base
 * replacement. Returns 0 or -errno.
 */
static int stage_cwrite_spill(struct ntfs_journal_cwrite *t,
			      struct ntfs_inode *ni,
			      const struct mft_record *mrec)
{
	const struct attr_record *da;
	u16 da_off = 0;
	int err;

	err = stage_cwrite_bitmap_delta(t, ni);
	if (err)
		return err;
	err = stage_cwrite_mft_extension(t, ni, mrec);
	ntfs_test_cwrite_mft_ext_err = err;
	if (err)
		return err;
	/* The $FILE_NAME dup: $DATA's sizes from wherever $DATA
	 * lives now. In the base, read it directly; in an extent,
	 * map the extent and read it there. stage_cwrite_filename
	 * walks the BASE record for $FILE_NAME entries and stages
	 * extent $FILE_NAMEs via stage_filename_dup_extents, so it
	 * takes the base record either way. */
	da = find_attr(mrec, AT_DATA, NULL, 0, &da_off);
	if (da && da->non_resident)
		return stage_cwrite_filename(t, ni, mrec, da);
	{
		u64 data_mref = 0;
		struct ntfs_inode *ext_ni = NULL;
		struct mft_record *em;

		err = find_list_mft(ni, AT_DATA, NULL, 0, 0, &data_mref);
		if (err)
			return err;
		if (MREF(data_mref) == ni->mft_no)
			return -ENOENT;
		em = map_extent_mft_record(ni, data_mref, &ext_ni);
		if (IS_ERR(em))
			return PTR_ERR(em);
		da = find_attr(em, AT_DATA, NULL, 0, &da_off);
		if (!da || !da->non_resident) {
			unmap_extent_mft_record(ext_ni);
			return -ENOENT;
		}
		err = stage_cwrite_filename(t, ni, mrec, da);
		unmap_extent_mft_record(ext_ni);
	}
	return err;
}

/*
 * Round 134, G76: stage a compressed write that converted $DATA
 * from resident to non-resident, as Delete+Create (the G52/G75
 * shape). The begin snapshot holds the resident $DATA (a begin with
 * a non-resident $DATA takes the normal path; a resident $DATA that
 * stayed resident never reaches the finish — the write path aborts
 * the transaction). DeleteAttribute carries the begin-time resident
 * bytes from the whole-record snapshot as undo; CreateAttribute
 * carries the live non-resident header (its pairs and sizes ride
 * the Create, so the pairs/sizes records are skipped for a
 * conversion). The $Bitmap delta is staged by the caller first, and
 * the $SI/$FILE_NAME tail by the caller after. No value flush: the
 * compressed clusters were written by direct pwrite during the
 * write, and the finish's commit-tail barrier flush orders them
 * before the commit append. The $DATA must still sit where begin
 * found it; a move is the spill shape. Returns 0 or -errno.
 */
static int stage_cwrite_conversion(struct ntfs_journal_cwrite *t,
				   struct ntfs_inode *ni,
				   const struct mft_record *mrec,
				   u16 off)
{
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (off != t->data_begin_off)
		return -ENOENT;
	if (!t->rec_old ||
	    t->data_begin_off + 8 > t->rec_old_len)
		return -EIO;
	if (t->data_begin_len < 8 ||
	    t->data_begin_off + t->data_begin_len > t->rec_old_len)
		return -EIO;
	err = mft_coords(t->vol, ni->mft_no,
			 &vcn, &cluster_off, &page_lcn);
	if (err)
		return err;
	err = ntfs_log_txn_delete_attr(t->t, t->vol->log_mft_data_attr,
				       vcn, cluster_off, page_lcn,
				       t->data_begin_off,
				       t->rec_old + t->data_begin_off,
				       t->data_begin_len);
	if (err)
		return err;
	return stage_create_attr_at(t->t, t->vol, ni->mft_no, mrec,
				    AT_DATA, NULL, 0, false);
}

int ntfs_journal_cwrite_finish(struct ntfs_journal_cwrite *t,
			       struct ntfs_inode *ni,
			       const struct mft_record *mrec)
{
	struct ntfs_volume *vol = t->vol;
	ntfs_log_txn_t *txn = t->t;
	const struct attr_record *a;
	u16 off = 0, pairs_off;
	u32 len;
	u64 vcn, page_lcn;
	u16 cluster_off;
	int err;

	if (!t || !t->snap_ok)
		goto out_abort;
	a = find_attr(mrec, AT_DATA, NULL, 0, &off);
	if (!a || !a->non_resident) {
		/* Round 116, G62: $DATA left the base record — the
		 * write spilled it (with $FILE_NAME / $SD) to a new
		 * extent record. Stage the spill instead of aborting;
		 * without it the write proceeds unjournaled and a
		 * crash+replay loses it (probe_r116a shape F: the
		 * burst staged no UpdMapPairs / SetSizes, the replay
		 * redid 0 records, and the file reverted to its
		 * pre-write size). A file with no list at all here is
		 * a conversion, not a spill — still abort. */
		if (ni->attr_list) {
			err = stage_cwrite_spill(t, ni, mrec);
			if (err)
				goto out_abort;
			goto commit_tail;
		}
		goto out_abort;
	}
	len = le32_to_cpu(a->length);
	pairs_off = le16_to_cpu(a->data.non_resident.mapping_pairs_offset);
	/* The attribute itself must not have moved; the header
	 * fields may legitimately change (a write that flips the
	 * file sparse inserts the 8-byte compressed_size field and
	 * moves name_offset and mapping_pairs_offset — the pairs
	 * record carries the old and new header, so that flip is
	 * journaled, not a reason to abort). */
	if (off != t->snap.attr_off) {
		/* Round 116, G62: $DATA stayed in the base but
		 * shifted (the spill moved other attributes out, or
		 * $DATA's offset changed) — the pairs/sizes ops
		 * below address it by its begin-time offset, so
		 * staging them would corrupt the wrong bytes. Stage
		 * the spill instead. */
		if (ni->attr_list) {
			err = stage_cwrite_spill(t, ni, mrec);
			if (err)
				goto out_abort;
			goto commit_tail;
		}
		goto out_abort;
	}
	if (pairs_off >= len)
		goto out_abort;
	err = mft_coords(vol, ni->mft_no,
			 &vcn, &cluster_off, &page_lcn);
	if (err)
		goto out_abort;

	/* The $Bitmap delta first: the clusters the write freed or
	 * allocated, from the set difference of the run lists.
	 * Every rewritten block allocates fresh clusters and
	 * punches the old ones, so a rewrite that changes nothing
	 * in the sizes still moves bitmap bits. */
	err = stage_cwrite_bitmap_delta(t, ni);
	if (err)
		goto out_abort;

	if (t->data_was_resident) {
		/* Round 134, G76: the write converted $DATA from
		 * resident to non-resident. Stage the conversion as
		 * Delete+Create instead of the pairs/sizes records
		 * below — the Create carries the live pairs and
		 * sizes, and a pairs update against a resident
		 * begin state would be inconsistent on replay. */
		err = stage_cwrite_conversion(t, ni, mrec, off);
		if (err)
			goto out_abort;
	} else {
		/* The mapping pairs next, when they changed — through the
		 * dedicated op, before the sizes (redo order: extend the
		 * runs, then the sizes that name them). A raw value update
		 * on the pairs bytes leaves them disagreeing with the
		 * sizes and the replay corrupts the attribute (the xattr
		 * crash sweep caught it: "Corrupt mapping pairs array"). */
		if (len - pairs_off != t->snap.pairs_len ||
		    memcmp((const u8 *)a + pairs_off, t->snap.pairs,
			   t->snap.pairs_len) != 0) {
			err = ntfs_log_txn_update_mapping_pairs(
				txn, vol->log_mft_data_attr,
				vcn, cluster_off, page_lcn,
				off, pairs_off,
				le16_to_cpu(a->flags),
				le16_to_cpu(a->name_offset),
				(const u8 *)a + pairs_off,
				(u16)(len - pairs_off),
				t->snap.flags, t->snap.name_off,
				t->snap.pairs_off,
				t->snap.pairs, t->snap.pairs_len);
			if (err)
				goto out_abort;
		}

		/* The sizes last, when they changed. */
		{
			u64 alloc = le64_to_cpu(
				a->data.non_resident.allocated_size);
			u64 valid = le64_to_cpu(
				a->data.non_resident.initialized_size);
			u64 data = le64_to_cpu(
				a->data.non_resident.data_size);
			u64 total = pairs_off >= 0x48 ?
				le64_to_cpu(a->data.non_resident.compressed_size) : 0;

			if (alloc != t->snap.alloc || valid != t->snap.valid ||
			    data != t->snap.data || total != t->snap.total) {
				err = ntfs_log_txn_set_attr_sizes(
					txn, vol->log_mft_data_attr,
					vcn, cluster_off, page_lcn,
					off, alloc, valid, data, total,
					t->snap.alloc, t->snap.valid,
					t->snap.data, t->snap.total);
				if (err)
					goto out_abort;
			}
		}
	}

	/* The $STANDARD_INFORMATION times, which the write's mtime
	 * bump moved. The flags cannot change on this path (the
	 * file was already compressed), but the 36-byte record
	 * covers them either way; stage_si_36 stages only on
	 * change. The $SI attribute must still sit where begin
	 * found it; anything else aborts. */
	err = stage_si_36(vol, txn, t->si_old, t->si_attr_off,
			  t->si_value_off, ni, mrec,
			  vcn, cluster_off, page_lcn);
	if (err)
		goto out_abort;

	/* The parent's $FILE_NAME, last: its duplicated sizes and
	 * flags must agree with the written $DATA after the replay,
	 * whatever instant the crash hits. A failure here aborts
	 * the whole transaction (the write then proceeds
	 * unjournaled). */
	err = stage_cwrite_filename(t, ni, mrec, a);
	if (err)
		goto out_abort;

commit_tail:
	if (ntfs_log_txn_is_empty(txn))
		goto out_abort;

	/*
	 * Barrier before the commit (round 62, sweep B8): the
	 * compressed clusters were written by direct pwrite during
	 * this transaction, and no log record carries them — only the
	 * sizes / compressed_size / pairs / $FILE_NAME dups are
	 * staged. Without a flush here, a volatile-cache disk may
	 * destage the commit record's sectors before the clusters,
	 * and a crash then replays metadata describing stale bytes.
	 * The flush orders the clusters before the commit append, so
	 * the replayed state is all-old or all-new. A flush failure
	 * aborts the transaction (the write's bytes stand live, the
	 * metadata stays unjournaled), never a half-guaranteed
	 * commit.
	 */
	err = blkdev_issue_flush(vol->sb->s_bdev);
	if (err)
		goto out_abort;
	return ntfs_journal_cwrite_commit(t, ni);

out_abort:
	ntfs_journal_cwrite_abort(t);
	return 0;
}
