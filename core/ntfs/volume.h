/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Defines for volume structures in NTFS Linux kernel driver.
 *
 * Copyright (c) 2001-2006 Anton Altaparmakov
 * Copyright (c) 2002 Richard Russon
 * Copyright (c) 2025 LG Electronics Co., Ltd.
 */

#ifndef _LINUX_NTFS_VOLUME_H
#define _LINUX_NTFS_VOLUME_H

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/uidgid.h>
#include <linux/workqueue.h>
#include <linux/errseq.h>

#include "layout.h"

/* $LogFile writer state (docs/JOURNAL-DESIGN.md Phase 2). The handle
 * (image + opened log + writer) is owned by the volume for the whole
 * read-write mount: the log io reads/writes through the image (io->ctx),
 * so the image must outlive every append. NULL while the journal is
 * inactive (read-only mount, or a log the writer refused — v2.0, v1.0
 * or unparseable — where make_rw fell back to retiring it). */
struct ntfs_log_handle;
struct ntfs_log_writer;

#define NTFS_VOL_UID	BIT(1)
#define NTFS_VOL_GID	BIT(2)

/*
 * The NTFS in memory super block structure.
 *
 * @sb: Pointer back to the super_block.
 * @nr_blocks: Number of sb->s_blocksize bytes sized blocks on the device.
 * @flags: Miscellaneous flags, see below.
 * @uid: uid that files will be mounted as.
 * @gid: gid that files will be mounted as.
 * @fmask: The mask for file permissions.
 * @dmask: The mask for directory permissions.
 * @mft_zone_multiplier: Initial mft zone multiplier.
 * @on_errors: What to do on filesystem errors.
 * @wb_err: Writeback error tracking.
 * @sector_size: in bytes
 * @sector_size_bits: log2(sector_size)
 * @cluster_size: in bytes
 * @cluster_size_mask: cluster_size - 1
 * @cluster_size_bits: log2(cluster_size)
 * @mft_record_size: in bytes
 * @mft_record_size_mask: mft_record_size - 1
 * @mft_record_size_bits: log2(mft_record_size)
 * @index_record_size: in bytes
 * @index_record_size_mask: index_record_size - 1
 * @index_record_size_bits: log2(index_record_size)
 * @nr_clusters: Volume size in clusters == number of bits in lcn bitmap.
 * @mft_lcn: Cluster location of mft data.
 * @mftmirr_lcn: Cluster location of copy of mft.
 * @serial_no: The volume serial number.
 * @upcase_len: Number of entries in upcase[].
 * @upcase: The upcase table.
 * @attrdef_size: Size of the attribute definition table in bytes.
 * @attrdef: Table of attribute definitions. Obtained from FILE_AttrDef.
 * @mft_data_pos: Mft record number at which to allocate the next mft record.
 * @mft_record_reserve_pos: First record in the in-memory MFT metadata reserve
 *                         (protected by mftbmp_lock).
 * @mft_record_reserve_end: First record beyond the MFT metadata reserve
 *                         (protected by mftbmp_lock).
 * @mft_zone_start: First cluster of the mft zone.
 * @mft_zone_end: First cluster beyond the mft zone.
 * @mft_zone_pos: Current position in the mft zone.
 * @data1_zone_pos: Current position in the first data zone.
 * @data2_zone_pos: Current position in the second data zone.
 * @mft_ino: The VFS inode of $MFT.
 * @mftbmp_ino: Attribute inode for $MFT/$BITMAP.
 * @mftbmp_lock: Lock for serializing accesses to the mft record bitmap.
 * @mftmirr_ino: The VFS inode of $MFTMirr.
 * @mftmirr_size: Size of mft mirror in mft records.
 * @logfile_ino: The VFS inode of LogFile.
 * @lcnbmp_ino: The VFS inode of $Bitmap.
 * @lcnbmp_lock: Lock for serializing accesses to the cluster bitmap
 * @vol_ino: The VFS inode of $Volume.
 * @vol_flags: Volume flags.
 * @major_ver: Ntfs major version of volume.
 * @minor_ver: Ntfs minor version of volume.
 * @volume_label: volume label.
 * @root_ino: The VFS inode of the root directory.
 * @secure_ino: The VFS inode of $Secure (NTFS3.0+ only, otherwise NULL).
 * @extend_ino: The VFS inode of $Extend (NTFS3.0+ only, otherwise NULL).
 * @nls_map: NLS (National Language Support) table.
 * @nls_utf8: NLS table for UTF-8.
 * @free_waitq: Wait queue for threads waiting for free clusters or MFT records.
 * @free_clusters: Track the number of free clusters.
 * @free_mft_records: Track the free mft records.
 * @dirty_clusters: Number of clusters that are dirty.
 * @sparse_compression_unit: Size of compression/sparse unit in clusters.
 * @lcn_empty_bits_per_page: Number of empty bits per page in the LCN bitmap.
 * @precalc_work: Work structure for background pre-calculation tasks.
 * @preallocated_size: reallocation size (in bytes).
 * @log_handle: $LogFile writer handle (image + opened log + writer),
 *   or NULL while the journal is inactive.
 * @log_writer: $LogFile writer (borrowed from @log_handle), or NULL while
 *   the journal is inactive.
 * @log_mft_data_attr: Open-attribute id of $MFT:$DATA in the writer.
 * @log_mft_bitmap_attr: Open-attribute id of $MFT:$BITMAP in the writer.
 * @log_lcn_bitmap_attr: Open-attribute id of $Bitmap:$DATA (the volume
 *   cluster bitmap, record 6) in the writer. Distinct from
 *   @log_mft_bitmap_attr ($MFT:$BITMAP, MFT-record bits): records that
 *   set or clear CLUSTER bits target this one; records that set or clear
 *   MFT-record bits target @log_mft_bitmap_attr.
 * @log_txn_open: Number of journal transactions currently open on this
 *   volume. While > 0 the WAL gate holds $MFT and $MFT:$BITMAP folios
 *   (and dirty MFT records) off the device: no metadata a transaction
 *   describes may reach the disk before the log record describing it is
 *   durable. Set/cleared by the journal glue around begin/commit/abort.
 * @log_txn_lock: Serializes whole transactions (begin to commit/abort).
 *   The writer's append path and tables are shared state with no
 *   internal lock; two concurrent commits would interleave appends.
 * @mft_ext_unjournaled: A create transaction staged an $MFT extension
 *   (sizes/pairs/list records) and then aborted (round 76), so the
 *   extension is in memory only — neither journaled nor on disk. The
 *   next journaled create's begin forces the $MFT layout to disk
 *   (ntfs_journal_sync_mft_list_layout) and clears this before
 *   snapshotting, so no journaled transaction can allocate a record
 *   inside undescribed $MFT space. Set only under log_txn_lock (in
 *   the abort) and cleared only under log_txn_lock (in the begin),
 *   so no separate lock is needed. Zero-initialised by the compound
 *   literal at mount.
 * @sd_cache: $SDS lookup cache (docs/ACL-DESIGN.md §2.3): the computed
 *   perm bits per (security_id, is_dir), 64 entries FIFO, guarded by
 *   @sd_cache_lock. Only successful parses are cached; security_id 0
 *   marks an empty slot (0 is never looked up). SDs are immutable and
 *   a chmod mints a new SD with a new id, so no invalidation is needed
 *   (the §3 write path never mutates an existing SD). @sd_cache_next
 *   is the next slot to overwrite; @sd_cache_hits/@sd_cache_misses
 *   are lifetime counters, for tests.
 * @secure_alloc_lock: Serializes $Secure allocation (docs/ACL-DESIGN.md
 *   §3.2): the scan-alloc-write sequence in ntfs_sd_chmod_alloc()
 *   must not interleave between two concurrent chmods, or both would
 *   scan the same max id and append over each other.
 */
#define NTFS_SD_CACHE_SIZE	64

struct ntfs_sd_cache_entry {
	u32 security_id;
	bool is_dir;
	unsigned int perm;
};

/*
 * Round 199, abort-undo ledger (step 1 of docs/R192-ABORT-UNDO-DESIGN.md):
 * the per-transaction allocation ledger. Each entry records one
 * allocation a journaled transaction made — an $MFT record or a
 * cluster run — so a later step can append the compensating undo
 * (ClearBits) when the transaction aborts. The ledger is installed on
 * the volume by a carrier's begin and cleared by its commit/abort; at
 * most one journaled transaction is open per volume (log_txn_lock
 * serializes begins), so one vol-scoped pointer suffices. The ledger
 * records allocations only, never frees, and is a test-visible record
 * only in this round: it changes no on-disk behaviour.
 */
enum ntfs_alloc_kind {
	NTFS_ALLOC_MFT_RECORD = 1,	/* an $MFT record: id is the record
					 * number, len is 1; owns a bit in
					 * $MFT:$BITMAP */
	NTFS_ALLOC_CLUSTER_RUN = 2,	/* a cluster run: id is the start
					 * LCN, len the run length; owns bits
					 * in the volume $Bitmap */
};

struct ntfs_alloc_entry {
	u8 kind;
	u64 id;
	u64 len;
};

struct ntfs_alloc_ledger {
	struct ntfs_alloc_entry *entries;
	u32 count;
	u32 cap;
	bool failed;	/* an append failed (OOM): the ledger is incomplete
			 * and the abort path must skip the undo */
};

/* Round 200: maximum compensating transaction ids recorded on a
 * volume (abort-undo design §3.4). When the list is full the abort
 * path skips the append entirely and degrades to today's leak
 * rather than append an un-forgettable transaction. */
#define NTFS_MAX_COMP_TIDS 16

struct ntfs_volume {
	struct super_block *sb;
	s64 nr_blocks;
	unsigned long flags;
	kuid_t uid;
	kgid_t gid;
	umode_t fmask;
	umode_t dmask;
	u8 mft_zone_multiplier;
	u8 on_errors;
	errseq_t wb_err;
	/* F25: the sync cursor for sb->s_wb_err (ntfs_sync_fs reports
	 * through this; vol->wb_err above is ntfs_handle_error's cursor,
	 * advanced only on -ENODEV shutdown -- sharing it would blind
	 * handle_error), and the nesting depth of ntfs_sync_fs (the
	 * check-and-advance runs only in the outermost sync, so an
	 * error recorded during a nested sync is reported by the outer
	 * one). Both start at 0 via the compound-literal init in
	 * ntfs_init_fs_context(). */
	errseq_t sync_wb_err;
	int sync_depth;
	u16 sector_size;
	u8 sector_size_bits;
	u32 cluster_size;
	u32 cluster_size_mask;
	u8 cluster_size_bits;
	u32 mft_record_size;
	u32 mft_record_size_mask;
	u8 mft_record_size_bits;
	u32 index_record_size;
	u32 index_record_size_mask;
	u8 index_record_size_bits;
	s64 nr_clusters;
	s64 mft_lcn;
	s64 mftmirr_lcn;
	u64 serial_no;
	u32 upcase_len;
	__le16 *upcase;
	s32 attrdef_size;
	struct attr_def *attrdef;
	s64 mft_data_pos;
	s64 mft_record_reserve_pos;
	s64 mft_record_reserve_end;
	s64 mft_zone_start;
	s64 mft_zone_end;
	s64 mft_zone_pos;
	s64 data1_zone_pos;
	s64 data2_zone_pos;
	struct inode *mft_ino;
	struct inode *mftbmp_ino;
	struct rw_semaphore mftbmp_lock;
	struct inode *mftmirr_ino;
	int mftmirr_size;
	struct inode *logfile_ino;
	struct inode *lcnbmp_ino;
	struct rw_semaphore lcnbmp_lock;
	struct inode *vol_ino;
	__le16 vol_flags;
	u8 major_ver;
	u8 minor_ver;
	unsigned char *volume_label;
	struct inode *root_ino;
	struct inode *secure_ino;
	struct inode *extend_ino;
	struct nls_table *nls_map;
	bool nls_utf8;
	wait_queue_head_t free_waitq;
	atomic64_t free_clusters;
	atomic64_t free_mft_records;
	atomic64_t dirty_clusters;
	u8 sparse_compression_unit;
	unsigned int *lcn_empty_bits_per_page;
	struct work_struct precalc_work;
	loff_t preallocated_size;
	struct ntfs_log_handle *log_handle;
	struct ntfs_log_writer *log_writer;
	uint32_t log_mft_data_attr;
	uint32_t log_mft_bitmap_attr;
	uint32_t log_lcn_bitmap_attr;
	atomic_t log_txn_open;
	struct mutex log_txn_lock;
	bool mft_ext_unjournaled;
	/* Round 199: the abort-undo ledger for the currently open
	 * journaled transaction, or NULL when none is open. Installed
	 * by the carrier's begin, cleared by its commit/abort, both
	 * under log_txn_lock. alloc_ledger_failed is set when the
	 * ledger could not be installed or an append failed; the abort
	 * path must then skip the undo. */
	struct ntfs_alloc_ledger *alloc_ledger;
	bool alloc_ledger_failed;
	/* Round 200: compensating transaction ids (abort-undo design
	 * §3.4). A compensating transaction appended at abort is
	 * recorded here until a path that makes its allocations
	 * durable forgets it (the EA op-end force-write,
	 * ntfs_sync_fs). Guarded by comp_tid_lock, not
	 * log_txn_lock: the forget sites run outside any
	 * transaction, and a nested sync during a begin already
	 * holds log_txn_lock, so taking it in the forget helper
	 * would deadlock. */
	u32 comp_tids[NTFS_MAX_COMP_TIDS];
	u32 ncomp_tids;
	struct mutex comp_tid_lock;
	/* Round 200: thread that owns the open allocation ledger
	 * (the concurrent-unjournaled-allocator hazard, round-199
	 * follow-up (b)). Recorded at ledger begin; appends from
	 * any other thread are ignored. (pthread_t)0 when no
	 * ledger is open. Precedent: mrec_lock_owner in
	 * core/vfs/inode.c. */
	pthread_t alloc_ledger_owner;
	struct ntfs_sd_cache_entry sd_cache[NTFS_SD_CACHE_SIZE];
	unsigned int sd_cache_next;
	struct mutex sd_cache_lock;
	struct mutex secure_alloc_lock;
	unsigned long sd_cache_hits;
	unsigned long sd_cache_misses;
};

/*
 * Defined bits for the flags field in the ntfs_volume structure.
 *
 * NV_Errors			Volume has errors, prevent remount rw.
 * NV_ShowSystemFiles		Return system files in ntfs_readdir().
 * NV_CaseSensitive		Treat file names as case sensitive and
 *				create filenames in the POSIX namespace.
 *				Otherwise be case insensitive but still
 *				create file names in POSIX namespace.
 * NV_LogFileEmpty		LogFile journal is empty.
 * NV_UsnJrnlStamped		UsnJrnl has been stamped.
 * NV_ReadOnly			Volume is mounted read-only.
 * NV_Compression		Volume supports compression.
 * NV_FreeClusterKnown		Free cluster count is known and up-to-date.
 * NV_Shutdown			Volume is in shutdown state
 * NV_SysImmutable		Protect system files from deletion.
 * NV_ShowHiddenFiles		Return hidden files in ntfs_readdir().
 * NV_HideDotFiles		Hide names beginning with a dot (".").
 * NV_CheckWindowsNames		Refuse creation/rename of files with
 *				Windows-reserved names (CON, AUX, NUL, COM1,
 *				LPT1, etc.) or invalid characters.
 *
 * NV_Discard			Issue discard/TRIM commands for freed clusters.
 * NV_DisableSparse		Disable creation of sparse regions.
 * NV_NativeSymlinkRel		Translate absolute Windows reparse targets (native_symlink=rel).
 */
enum {
	NV_Errors,
	NV_ShowSystemFiles,
	NV_CaseSensitive,
	NV_LogFileEmpty,
	NV_UsnJrnlStamped,
	NV_ReadOnly,
	NV_Compression,
	NV_FreeClusterKnown,
	NV_Shutdown,
	NV_SysImmutable,
	NV_ShowHiddenFiles,
	NV_HideDotFiles,
	NV_WslSymlinks,		/* write WSL-tagged symlinks unconditionally */
	NV_CheckWindowsNames,
	NV_Discard,
	NV_DisableSparse,
	NV_NativeSymlinkRel,
};

/*
 * Macro tricks to expand the NVolFoo(), NVolSetFoo(), and NVolClearFoo()
 * functions.
 */
#define DEFINE_NVOL_BIT_OPS(flag)					\
static inline int NVol##flag(struct ntfs_volume *vol)		\
{								\
	return test_bit(NV_##flag, &(vol)->flags);		\
}								\
static inline void NVolSet##flag(struct ntfs_volume *vol)	\
{								\
	set_bit(NV_##flag, &(vol)->flags);			\
}								\
static inline void NVolClear##flag(struct ntfs_volume *vol)	\
{								\
	clear_bit(NV_##flag, &(vol)->flags);			\
}

/* Emit the ntfs volume bitops functions. */
DEFINE_NVOL_BIT_OPS(Errors)
DEFINE_NVOL_BIT_OPS(ShowSystemFiles)
DEFINE_NVOL_BIT_OPS(CaseSensitive)
DEFINE_NVOL_BIT_OPS(LogFileEmpty)
DEFINE_NVOL_BIT_OPS(UsnJrnlStamped)
DEFINE_NVOL_BIT_OPS(ReadOnly)
DEFINE_NVOL_BIT_OPS(Compression)
DEFINE_NVOL_BIT_OPS(FreeClusterKnown)
DEFINE_NVOL_BIT_OPS(Shutdown)
DEFINE_NVOL_BIT_OPS(SysImmutable)
DEFINE_NVOL_BIT_OPS(ShowHiddenFiles)
DEFINE_NVOL_BIT_OPS(HideDotFiles)
DEFINE_NVOL_BIT_OPS(WslSymlinks)
DEFINE_NVOL_BIT_OPS(CheckWindowsNames)
DEFINE_NVOL_BIT_OPS(Discard)
DEFINE_NVOL_BIT_OPS(DisableSparse)
DEFINE_NVOL_BIT_OPS(NativeSymlinkRel)

static inline void ntfs_inc_free_clusters(struct ntfs_volume *vol, s64 nr)
{
	if (!NVolFreeClusterKnown(vol))
		wait_event(vol->free_waitq, NVolFreeClusterKnown(vol));
	atomic64_add(nr, &vol->free_clusters);
}

static inline void ntfs_dec_free_clusters(struct ntfs_volume *vol, s64 nr)
{
	if (!NVolFreeClusterKnown(vol))
		wait_event(vol->free_waitq, NVolFreeClusterKnown(vol));
	atomic64_sub(nr, &vol->free_clusters);
}

static inline void ntfs_inc_free_mft_records(struct ntfs_volume *vol, s64 nr)
{
	/*
	 * Upstream 631946431ddc: MFT counter updates are independent
	 * of the asynchronous free-cluster scan -- the old
	 * NVolFreeClusterKnown gate dropped allocations made before
	 * the scan completed.
	 */
	atomic64_add(nr, &vol->free_mft_records);
}

static inline void ntfs_dec_free_mft_records(struct ntfs_volume *vol, s64 nr)
{
	atomic64_sub(nr, &vol->free_mft_records);
}

static inline void ntfs_set_lcn_empty_bits(struct ntfs_volume *vol, unsigned long index,
		u8 val, unsigned int count)
{
	if (!NVolFreeClusterKnown(vol))
		wait_event(vol->free_waitq, NVolFreeClusterKnown(vol));

	if (val)
		vol->lcn_empty_bits_per_page[index] -= count;
	else
		vol->lcn_empty_bits_per_page[index] += count;
}

static __always_inline void ntfs_hold_dirty_clusters(struct ntfs_volume *vol, s64 nr_clusters)
{
	atomic64_add(nr_clusters, &vol->dirty_clusters);
}

static __always_inline void ntfs_release_dirty_clusters(struct ntfs_volume *vol, s64 nr_clusters)
{
	if (atomic64_read(&vol->dirty_clusters) < nr_clusters)
		atomic64_set(&vol->dirty_clusters, 0);
	else
		atomic64_sub(nr_clusters, &vol->dirty_clusters);
}

s64 ntfs_available_clusters_count(struct ntfs_volume *vol, s64 nr_clusters);
s64 get_nr_free_clusters(struct ntfs_volume *vol);
#endif /* _LINUX_NTFS_VOLUME_H */
