/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 TechTag GmbH */
/*
 * vfs.h - private glue shared by the Tier 2 replacement in core/vfs/.
 *
 * PORT: everything here stands in for Linux VFS helpers the upstream
 * inode.c/namei.c/file.c used and that the compat layer does not provide,
 * plus the entry points api.c calls instead of inode_operations tables.
 */
#ifndef NTFS_VFS_H
#define NTFS_VFS_H

#include <linux/fs.h>
#include <linux/writeback.h>
#include <linux/falloc.h>
#include <linux/stat.h>
#include <linux/blkdev.h>
#include <linux/bio.h>
#include <linux/fs_context.h>
#include "ntfs.h"

/* ---- small compat helpers ------------------------------------------- */

#define alloc_inode_sb(sb, cache, gfp) kmem_cache_alloc((cache), (gfp))
#define kvrealloc(p, size, gfp) krealloc((p), (size), (gfp))
#ifndef FGP_WRITEBEGIN
#define FGP_WRITEBEGIN (FGP_LOCK | FGP_CREAT | FGP_STABLE)
#endif
#ifndef FALLOC_FL_ALLOCATE_RANGE
#define FALLOC_FL_ALLOCATE_RANGE 0
#endif
#ifndef LLONG_MAX
#define LLONG_MAX ((long long)(~0ULL >> 1))
#endif

static inline void init_special_inode(struct inode *inode, umode_t mode, dev_t rdev)
{
	inode->i_mode = mode;
	inode->i_rdev = rdev;
}

/* Kernel's simple_inode_init_ts(): stamp all three times with "now". */
static inline struct timespec64 simple_inode_init_ts(struct inode *inode)
{
	struct timespec64 ts = inode_set_ctime_current(inode);

	inode_set_atime_to_ts(inode, ts);
	inode_set_mtime_to_ts(inode, ts);
	return ts;
}

static inline int inode_newsize_ok(const struct inode *inode, loff_t newsize)
{
	if (newsize < 0)
		return -EINVAL;
	if (newsize > inode->i_sb->s_maxbytes)
		return -EFBIG;
	return 0;
}

/*
 * Mark a freshly allocated inode I_NEW so that concurrent iget()s block on
 * it until unlock_new_inode(). The platform inode table blocks waiters on
 * i_new_lock, so take it here; unlock_new_inode() releases it.
 */
static inline void ntfs_vfs_mark_new(struct inode *vi)
{
	mutex_lock(&vi->i_new_lock);
	spin_lock(&vi->i_lock);
	vi->i_state |= I_NEW | I_CREATING;
	spin_unlock(&vi->i_lock);
}

/* ---- aops.c ----------------------------------------------------------- */

/*
 * Map @vcn to an lcn (or LCN_HOLE/LCN_DELALLOC for unallocated space,
 * LCN_ENOENT past the attribute, a negative LCN_E* on error), and set *@count
 * to the clusters from @vcn to the end of its run, at most @max. Maps the run
 * list on demand; takes the run list lock itself.
 */
s64 ntfs_vfs_map_vcn(struct ntfs_inode *ni, s64 vcn, s64 max, s64 *count);

/* Have the run list under the page at @pos in memory, before it gets dirty. */
int ntfs_vfs_map_page(struct ntfs_inode *ni, loff_t pos);

/*
 * Zero [start, start + len) of a non-resident attribute on the device:
 * allocated clusters are zeroed (through the page cache for partial pages,
 * directly for whole pages), holes are skipped. Replaces iomap_zero_range().
 */
int ntfs_vfs_zero_range(struct inode *vi, loff_t start, loff_t len);
/* Zero a byte range of the device directly (cluster/sector aligned). */
int ntfs_dio_zero_range(struct inode *vi, loff_t offset, loff_t length);
/* Read/write [pos, pos+len) of a non-resident attribute straight from the
 * run list to the device. pos/len are sector aligned. Holes read as zero;
 * a hole under a write is an error. */
int ntfs_vfs_direct_read(struct inode *vi, void *buf, loff_t pos, size_t len);
int ntfs_vfs_direct_write(struct inode *vi, const void *buf, loff_t pos, size_t len);

/* ---- namei.c ---------------------------------------------------------- */

int ntfs_check_bad_windows_name(struct ntfs_volume *vol, const __le16 *wc,
				unsigned int wc_len);
/* Name policy for the mount (docs/PORTING.md §6). */
int ntfs_vfs_validate_uname(struct ntfs_volume *vol, const __le16 *uname, int len);
struct inode *ntfs_vfs_lookup(struct inode *dir, const char *name, int len);
struct inode *ntfs_vfs_create(struct inode *dir, const char *name, int len,
			      umode_t mode, const char *target);
int ntfs_vfs_unlink(struct inode *dir, const char *name, int len, bool rmdir);
int ntfs_vfs_link(struct inode *vi, struct inode *dir, const char *name, int len);
int ntfs_vfs_rename(struct inode *old_dir, const char *old_name, int old_len,
		    struct inode *new_dir, const char *new_name, int new_len);
/* Parent directory of @vi from its first $FILE_NAME (for ".."). */
u64 ntfs_vfs_parent_ino(struct inode *vi);
/* 1 if @dir is @ancestor_ino itself or descends from it, 0 if not,
 * negative on error (D15 rename lock ordering). */
int ntfs_vfs_is_subdir(struct inode *dir, u64 ancestor_ino);

/*
 * Lock-order test hook (round 77, D15). When set, called after
 * each mrec_lock take in __ntfs_vfs_rename() with a site tag
 * ("rename:old_ni", "rename:new_ni", "rename:old_dir",
 * "rename:new_dir") and in ntfs_vfs_fsync() / ntfs_dir_fsync()
 * after the child lock is taken ("fsync"). NULL by default: no
 * behaviour change when unset. Defined in namei.c; the test
 * installs a rendezvous callback (see docs/D15-... §7).
 */
extern void (*ntfs_test_lock_hook)(const char *site);

/*
 * Reparent-resize test hook (round 79, E17). When set, called in
 * ntfs_ir_reparent() when the resident-value resize fails, with
 * the $INDEX_ROOT header as it stands at that moment
 * (index_length, allocated_size, value_length). The E17 test
 * records it: the fixed code publishes nothing before a failing
 * grow, so the header is still the old valid root (32, 32, 48);
 * the old code published the larger stub first (40, 40, 48).
 * NULL by default: no behaviour change when unset. Defined in
 * namei.c; the test only records (see docs/E17-... §6).
 */
extern void (*ntfs_test_reparent_resize_hook)(unsigned int index_length,
		unsigned int allocated_size, unsigned int value_length);

/*
 * Pre-force-write test hook (round 131, G73). When set, called in
 * ntfs_setxattr() after the commit and before the op-end
 * force-write, exactly when the op grew the extent count — i.e.
 * at the $MFT-extension op. The G73 test installs a callback
 * that snapshots the image file, capturing the crash window
 * (log committed, base record unflushed) so the stale-record
 * replay can be verified. NULL by default: no behaviour change
 * when unset. Defined in api.c.
 */
extern void (*ntfs_test_pre_force_write_hook)(void);

/*
 * Create force-write layout-failure test hook (round 289). When
 * set, ntfs_create_force_write fails closed after the file
 * record and the parent's $INDEX_ALLOCATION pages are durable
 * but before the $MFT layout sync, leaving mft_ext_unjournaled
 * set for the next begin-sync. 0 by default: no behaviour
 * change when unset. Defined in api.c.
 */
extern int ntfs_test_fail_create_force_write_layout;

/*
 * DOS/WIN32 pair test hooks (round 306, R302 phase 3). The
 * driver only ever creates POSIX names, so a paired target —
 * the shape Windows volumes carry — cannot be positioned
 * through the public surface. ntfs_test_set_name_type flips
 * one existing name's $FILE_NAME type (index entry key and
 * attribute) in place, letting a test build a WIN32+DOS pair
 * from two hard links. The fail counters simulate the two
 * -ENOSPC points phase 0 could not position on a full volume
 * (partner index remove in unpair; WIN32 index remove after
 * the DOS half went in ntfs_delete): when set, the next such
 * remove returns -ENOSPC without mutating, and the counter
 * clears. 0 by default: no behaviour change when unset.
 * Defined in namei.c.
 */
int ntfs_test_set_name_type(struct inode *dir, const char *name,
			    int len, int type);
extern int ntfs_test_fail_unpair_partner_remove;
extern int ntfs_test_fail_delete_win32_remove;

/*
 * Dirty-bitmap-folio test hook (round 289): marks the
 * $MFT:$BITMAP folio holding the record's bit dirty without
 * changing its contents. Defined in journal.c.
 */
void ntfs_test_dirty_mft_bitmap_folio(struct ntfs_volume *vol,
				      unsigned long long mft_no);

/*
 * WAL-gate hold (round 137, G77). Test-only: raises / lowers
 * vol->log_txn_open directly, holding the WAL gate up without
 * opening a log transaction — so no log records are appended, no
 * checkpoint is pinned, and the log cannot fill while the gate
 * is held. The G77 test holds it across an LRU fill so the
 * victim's eviction lands with the gate up, deterministically.
 * Holding a bare log transaction instead would pin the checkpoint
 * and fill the 1.28 MB log after ~800 creates (each commit's
 * retry then pays a flush + checkpoint that frees nothing).
 * Defined in journal.c. Callers must release exactly once.
 */
void ntfs_test_hold_wal_gate(struct ntfs_volume *vol);
void ntfs_test_release_wal_gate(struct ntfs_volume *vol);

/*
 * Split-staging guard-abort counter (round 92, G49). Incremented
 * whenever stage_index_split refuses to describe a split
 * (-ENOENT); the G32 and F28 tests bracket it and assert no guard
 * aborted during their creates. Test-only, no behaviour change.
 * Defined in journal.c.
 */
extern unsigned long ntfs_test_split_aborts;

/*
 * Root-moved split-abort counter (round 94, G40a): incremented
 * when stage_index_split refuses a split because the $INDEX_ROOT
 * moved mid-transaction and the relocation could not be staged.
 * The reserve-organic test brackets it and asserts the delta is
 * 0 (shape A stages, not aborts). Test-only, no behaviour change.
 * Defined in journal.c.
 */
extern unsigned long ntfs_test_split_aborts_root_moved;

/*
 * IA-segment-moved split-abort counter (round 95, G40b):
 * incremented when stage_index_split refuses a split because the
 * $INDEX_ALLOCATION's last segment moved mid-transaction (append
 * or shrink) and the segment change could not be staged. The
 * reserve-organic test brackets it and asserts the delta is 0
 * (shape B stages, not aborts). Test-only, no behaviour change.
 * Defined in journal.c.
 */
extern unsigned long ntfs_test_split_aborts_ia_segment;

/*
 * IA-bitmap-nonresident split-abort counter (round 96, G40c):
 * incremented when stage_index_split refuses a split because the
 * directory's $INDEX_ALLOCATION $BITMAP ($I30) went non-resident
 * mid-transaction (record 5 filled and the resident-resize path
 * evicted it) and the bitmap bits could not be staged. The
 * reserve-organic test brackets it and asserts the delta is 0
 * (shape C stages, not aborts). Test-only, no behaviour change.
 * Defined in journal.c.
 */
extern unsigned long ntfs_test_split_aborts_ia_bitmap;

/* $MFT-list-form-change split-abort counter (round 184, F27):
 * incremented in stage_mft_attr_list when $MFT's $ATTRIBUTE_LIST
 * went resident -> non-resident mid-transaction and the form
 * change could not be staged. The reserve/repack tests bracket
 * it and assert the delta is 0 (the conversion stages, not
 * aborts). Test-only, no behaviour change. Defined in
 * journal.c. */
extern unsigned long ntfs_test_split_aborts_list_form;

/* Round 177, G48 test hook: incremented when a pure re-pack
 * split is journaled via r177_repack_new_blocks (the suite's
 * re-pack test pins the trigger create by it). Defined in
 * journal.c. */
extern unsigned long ntfs_test_split_repack_journaled;

/*
 * §7 (G56) test hooks (round 119). The F28 §7 fix has two halves:
 * a record force-write at the end of an unjournaled create
 * (namei.c) and a layout force-write at the next journaled
 * create's begin (journal.c, when mft_ext_unjournaled is set).
 * ntfs_test_s7_aborted_creates counts creates that returned
 * unjournaled after an aborted transaction (incremented at the
 * force-write site); ntfs_test_s7_last_abort_nstaged is the last
 * aborted transaction's staged $MFT-extension record count (set
 * in ntfs_journal_create_abort); ntfs_test_s7_begin_syncs counts
 * begin-sync layout force-writes. The G56 test brackets them to
 * find an abort that staged an $MFT extension and to verify the
 * flag was consumed by the next create. Test-only, no behaviour
 * change. Defined in namei.c / journal.c.
 */
extern unsigned long ntfs_test_s7_aborted_creates;
extern unsigned long ntfs_test_s7_last_abort_nstaged;
extern unsigned long ntfs_test_s7_begin_syncs;

/* Round 195 test hook: stage_ea_mft_extension's return value for
 * the last EA finish (0 = staged or nothing to stage, else the
 * abort -errno). The EA-growth test pins -EAGAIN from the $MFT
 * growth check. Defined in journal.c. */
extern int ntfs_test_ea_mft_ext_err;

/* Round 202 test hook: stage_xattr_mft_extension's return value
 * for the last xattr finish (0 = staged or nothing to stage, else
 * the abort -errno). The xattr-growth test pins -EAGAIN from the
 * $MFT growth check. Defined in journal.c. */
extern int ntfs_test_xattr_mft_ext_err;

/* Round 204 test hook: stage_cwrite_mft_extension's return value
 * for the last cwrite finish (0 = staged or nothing to stage, else
 * the abort -errno). The cwrite-growth test pins -EAGAIN from the
 * $MFT growth check. Defined in journal.c. */
extern int ntfs_test_cwrite_mft_ext_err;

/* Round 205 test hook: stage_truncate_mft_extension's return value
 * for the last truncate stage (0 = staged or nothing to stage, else
 * the abort -errno). The truncate-growth test pins -EAGAIN from the
 * $MFT growth check. Defined in journal.c. */
extern int ntfs_test_truncate_mft_ext_err;

/* Round 199 test hooks: the abort-undo ledger snapshot. Reset the
 * snapshot before an op; after the op's transaction ends (commit or
 * abort), state() reports whether a snapshot is present and how many
 * entries it holds (plus whether the ledger failed or overflowed the
 * 64-entry snapshot), and entry() reads one entry (kind: 1 = $MFT
 * record, id = record number, len = 1; 2 = cluster run, id = start
 * LCN, len = run length). live_bitmap() reads the live (in-memory,
 * possibly dirty) bitmap bytes: which 0 = volume $Bitmap, 1 =
 * $MFT:$BITMAP; returns the bytes copied, or -1 on error.
 * mft_data_alloc() returns the live $MFT $DATA allocated_size;
 * mft_allocatable_free() returns the $MFT records the next normal
 * allocation can take without growing $MFT (round 204: the growth
 * boundary for the cwrite test). Defined in journal.c. */
void ntfs_test_alloc_ledger_reset(void);
int ntfs_test_alloc_ledger_state(int *count_out, int *failed_out,
				 int *overflow_out);
int ntfs_test_alloc_ledger_entry(int idx, int *kind_out, u64 *id_out,
				 u64 *len_out);
int ntfs_test_live_bitmap(struct ntfs_volume *vol, int which, u8 *out,
			  size_t len);
uint64_t ntfs_test_mft_data_alloc(struct ntfs_volume *vol);
/* Round 228 test-only helper: $MFT $DATA's data_size (the VFS
 * i_size), for positioning a test fixture at the 8-record bitmap
 * boundary and pinning the S1 data_size growth. Defined in
 * journal.c. */
uint64_t ntfs_test_mft_data_size(struct ntfs_volume *vol);
int ntfs_test_mft_allocatable_free(struct ntfs_volume *vol);
/* Round 206 test-only helper: the volume's free-cluster count, for
 * positioning a test fixture at exactly zero free clusters. Defined
 * in journal.c. */
int ntfs_test_volume_free_clusters(struct ntfs_volume *vol);
/* Round 226 test-only helper: 1 when the volume's superblock is
 * flagged read-only (ntfs_handle_error remounted it), 0 when still
 * read-write, -1 on a null volume/superblock. Defined in journal.c. */
int ntfs_test_volume_is_readonly(struct ntfs_volume *vol);
int ntfs_test_file_rec_free(struct inode *vi);
int ntfs_test_file_has_list(struct inode *vi);
/* Round 205 test-only helper: set/clear the volume's DisableSparse
 * flag (the "disable_sparse" mount option), so a truncate-extend
 * allocates real clusters instead of holes. Defined in journal.c. */
void ntfs_test_set_disable_sparse(struct ntfs_volume *vol, int on);

/* Round 200, abort-undo step 3: reset the abort/forget hook ids
 * before an op; abort_undo_tid() is the compensating transaction
 * id appended at the last abort (0 when nothing was appended),
 * forget_comp_tid() the last id forgotten (0 when nothing was
 * forgotten). Defined in journal.c. */
void ntfs_test_abort_undo_reset(void);
u32 ntfs_test_abort_undo_tid(void);
u32 ntfs_test_forget_comp_tid(void);

/* ---- file.c ----------------------------------------------------------- */

int ntfs_vfs_fsync(struct inode *vi, bool datasync);
struct ntfs_journal_setattr;
int ntfs_vfs_setattr(struct inode *vi, struct iattr *attr,
		     struct ntfs_journal_setattr *st);
int ntfs_vfs_fallocate(struct inode *vi, int mode, loff_t offset, loff_t len);
int ntfs_vfs_trim_prealloc(struct inode *vi);

#endif /* NTFS_VFS_H */
