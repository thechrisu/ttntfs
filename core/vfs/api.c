// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 TechTag GmbH
/*
 * api.c - the public C ABI (core/include/ntfscore.h) of the port.
 *
 * PORT: this is the replacement for the kernel VFS's syscall layer. Handles
 * are the port's struct inode; references map to ihold()/iput(). Names come
 * in as UTF-8 and go through unistr.c's converters. Locking follows the
 * kernel: i_rwsem of a directory exclusive for namespace changes and shared
 * for lookups/readdir; i_rwsem of a file exclusive for writes/truncates and
 * shared for reads; a per-volume mutex serializes renames. A change of
 * names also takes the i_rwsem of the file, after those of the
 * directories: the names are in the file's own MFT record, and a write
 * or a new extended attribute that moves things about in that record at
 * the same time damages it (finding 43).
 *
 * Below the i_rwsem comes the mrec_lock, which protects the MFT record.
 * More than one of them is taken from the inside out: the file, the
 * directory it is in, the directory that one is in. That is how the
 * driver writes a file back (__ntfs_write_inode() updates the entry in
 * the directory), so nothing here may look at a file while it has the
 * mrec_lock of a directory (finding 45).
 *
 * Data path (docs/PORTING.md §3, rule 3): a non-resident, non-compressed,
 * non-encrypted stream is read and written straight from the run list to
 * the device for whole PAGE_SIZE pages; only the unaligned edges, resident
 * data and compressed streams touch the metadata page cache, which is kept
 * coherent with the direct I/O by flushing/invalidating the affected pages.
 */

#include <string.h>
#include <errno.h>
#include <ctype.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/uio.h>
#include <linux/blkdev.h>
#include <linux/bio.h>
#include <linux/xattr.h>

/*
 * PORT: core/ntfs/inode.h declares an internal struct ntfs_attr and the
 * kernel-signature ntfs_getattr()/ntfs_setattr(); the public ABI in
 * ntfscore.h uses the same names. Rename the internal ones for this file.
 */
#define ntfs_attr ntfs_attr_internal
#define ntfs_getattr ntfs_getattr_internal
#define ntfs_setattr ntfs_setattr_internal
#include "ntfs.h"
#include "attrib.h"
#include "lcnalloc.h"
#include "mft.h"
#include "dir.h"
#include "reparse.h"
#include "security.h"	/* PORT: §2.2 ACL wiring (NInoHasSDMode) */
#include "vfs.h"
#include "journal.h"	/* PORT: Phase 3 setattr journaling */
#undef ntfs_attr
#undef ntfs_getattr
#undef ntfs_setattr
#include "glue.h"

/*
 * This is the one translation unit that sees both spellings: the public
 * NTFS_XATTR_* (through glue.h -> ntfscore.h) that callers pass to
 * ntfs_setxattr() below, and the Linux XATTR_* (through <linux/xattr.h>) that
 * the ported code tests them with. They are one definition today -- linux/
 * xattr.h derives from ntfs_xattr_flags.h -- and these assertions exist to fail
 * the build the moment someone writes a literal back into either side. A
 * disagreement here is silent at runtime: the wrong bit means the caller's
 * CREATE is read as REPLACE and vice versa.
 */
_Static_assert(XATTR_CREATE == NTFS_XATTR_CREATE,
	       "linux/xattr.h XATTR_CREATE drifted from ntfs_xattr_flags.h");
_Static_assert(XATTR_REPLACE == NTFS_XATTR_REPLACE,
	       "linux/xattr.h XATTR_REPLACE drifted from ntfs_xattr_flags.h");

/* Kept in step with super_glue.c's copy: the resumable-image header. */
#define NTFS_HIBERFIL_HEADER_SIZE 4096

#ifndef ENOATTR
#define ENOATTR ENODATA
#endif

#define VI(h) ((struct inode *)(h))
#define HANDLE(vi) ((ntfs_inode_t *)(vi))

/*
 * Each public call that takes a handle starts with this. When it
 * returns, and holds no lock any more, the inode cache is cut back
 * to its size (round 297, finding 63). iput() only parks inodes on
 * the LRU now; evicting inline ran writeback on the caller's stack
 * under the caller's locks — attribute inodes chain into their base
 * inodes one stack level per file, and writeback takes the parent
 * directory's record lock. Until the call returns, only what has
 * been deleted is evicted. Internal helpers (the journal force-write
 * family, do_create/do_unlink) must NOT use this: they run under
 * locks mid-operation. A huge want_attr readdir parks one inode per
 * entry and shrinks only on return; per-entry shrink stays unsafe
 * even with the batched actor (finding 45, round 298), because
 * delivery still runs under the directory's shared i_rwsem.
 */
#define SHRINK_CACHE_ON_RETURN(h)					\
	struct super_block *cache_of __attribute__((cleanup(shrink_cache_of))) = \
		(h) ? VI(h)->i_sb : NULL

static inline void shrink_cache_of(struct super_block **sb)
{
	if (*sb)
		shrink_inode_cache(*sb);
}

/* Serializes renames, like the kernel's per-sb s_vfs_rename_mutex. */
static ssize_t link_target(struct inode *vi, char *buf, size_t bufsize);

static DEFINE_MUTEX(rename_mutex);

static inline struct ntfs_timespec ts_out(struct timespec64 t)
{
	return (struct ntfs_timespec){ .sec = t.tv_sec, .nsec = (int32_t)t.tv_nsec };
}

static inline struct timespec64 ts_in(struct ntfs_timespec t)
{
	return (struct timespec64){ .tv_sec = t.sec, .tv_nsec = t.nsec };
}

static inline void lock_two_dirs(struct inode *a, struct inode *b)
{
	if (a == b) {
		inode_lock(a);
	} else if (a->i_ino < b->i_ino) {
		inode_lock(a);
		inode_lock(b);
	} else {
		inode_lock(b);
		inode_lock(a);
	}
}

static inline void unlock_two_dirs(struct inode *a, struct inode *b)
{
	inode_unlock(a);
	if (a != b)
		inode_unlock(b);
}

/* ---- inode handles ---------------------------------------------------- */

int ntfs_inode_get(ntfs_volume_t *h, uint64_t inode_no, ntfs_inode_t **out)
{
	struct inode *vi;

	*out = NULL;
	if (!h)
		return -EINVAL;
	vi = ntfs_iget(h->sb, inode_no);
	if (IS_ERR(vi))
		return PTR_ERR(vi);
	/* Only file/directory inodes are handles; attribute inodes are
	 * internal, and a record that is not in use has no name. */
	if (NInoAttr(NTFS_I(vi)) || !vi->i_nlink) {
		iput(vi);
		return -ENOENT;
	}
	*out = HANDLE(vi);
	return 0;
}

void ntfs_inode_ref(ntfs_inode_t *ni)
{
	if (ni)
		ihold(VI(ni));
}

void ntfs_inode_put(ntfs_inode_t *ni)
{
	if (!ni)
		return;
	/* Before and not after, when nothing may keep the volume mounted. */
	shrink_inode_cache(VI(ni)->i_sb);
	iput(VI(ni));
}

uint64_t ntfs_inode_number(ntfs_inode_t *ni)
{
	return ni ? VI(ni)->i_ino : 0;
}

/* ---- attributes ------------------------------------------------------- */

static int item_type_of(struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);

	if (S_ISDIR(vi->i_mode))
		return NTFS_ITEM_DIR;
	if (S_ISLNK(vi->i_mode))
		return NTFS_ITEM_SYMLINK;
	if (S_ISREG(vi->i_mode) && !(ni->flags & FILE_ATTR_REPARSE_POINT))
		return NTFS_ITEM_FILE;
	return NTFS_ITEM_OTHER;
}

/*
 * noowners semantics (docs/PORTING.md §6): uid/gid are the mount's, the
 * permission bits come from the masks and the READONLY attribute -- unless
 * the file carries a per-file $LXMOD mode (upstream 4d730a4dd78c), which
 * takes precedence over the mount masks, or a mode from its $SD security
 * descriptor (§2.2 ACL wiring, docs/ACL-DESIGN.md §2.3), which takes
 * precedence over the masks but not over $LXMOD. A symlink is always 0777.
 */
static uint32_t mode_of(struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_volume *vol = ni->vol;
	umode_t type = vi->i_mode & S_IFMT;
	unsigned int perm;

	if (S_ISLNK(vi->i_mode))
		perm = 0777;
	else if (NInoHasLXMOD(ni))
		perm = vi->i_mode & 07777;
	else if (NInoHasSDMode(ni))
		perm = ni->sd_perm;
	else if (S_ISDIR(vi->i_mode))
		perm = 0777 & ~vol->dmask;
	else
		perm = 0777 & ~vol->fmask;
	/* Windows ignores READONLY on directories. */
	if ((ni->flags & FILE_ATTR_READONLY) && !S_ISDIR(vi->i_mode))
		perm &= ~0222;
	if (sb_rdonly(vi->i_sb))
		perm &= ~0222;
	return type | perm;
}

/* Walk the attributes once: named $DATA streams and the reparse tag. */
static void scan_attrs(struct inode *vi, bool *has_ads, uint32_t *reparse_tag)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_attr_search_ctx *ctx;

	*has_ads = false;
	*reparse_tag = 0;
	mutex_lock(&ni->mrec_lock);
	ctx = ntfs_attr_get_search_ctx(ni, NULL);
	if (ctx) {
		while (!ntfs_attrs_walk(ctx)) {
			struct attr_record *a = ctx->attr;

			if (a->type == AT_DATA && a->name_length)
				*has_ads = true;
			else if (a->type == AT_REPARSE_POINT && !a->non_resident &&
				 le32_to_cpu(a->data.resident.value_length) >= 4)
				*reparse_tag = le32_to_cpu(*(__le32 *)((u8 *)a +
					le16_to_cpu(a->data.resident.value_offset)));
		}
		ntfs_attr_put_search_ctx(ctx);
	}
	mutex_unlock(&ni->mrec_lock);
}

static void fill_attr(struct inode *vi, struct ntfs_attr *a)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_volume *vol = ni->vol;
	unsigned long flags;

	memset(a, 0, sizeof(*a));
	a->inode_no = vi->i_ino;
	a->generation = vi->i_generation;
	a->type = item_type_of(vi);
	a->mode = mode_of(vi);
	a->nlink = vi->i_nlink;
	a->uid = uid_valid(vol->uid) ? vol->uid.val : vi->i_uid.val;
	a->gid = gid_valid(vol->gid) ? vol->gid.val : vi->i_gid.val;
	/*
	 * PORT (upstream 7b5533f, finding 45): link_target() takes
	 * mrec_locks (ntfs_vfs_parent_ino()), and the mrec_lock
	 * comes before the size_lock everywhere else, so work the
	 * length out first.
	 */
	if (S_ISLNK(vi->i_mode) && ni->target) {
		ssize_t n = link_target(vi, NULL, 0);

		a->size = n > 0 ? n : 0;
	} else
		a->size = i_size_read(vi);
	read_lock_irqsave(&ni->size_lock, flags);
	if (S_ISREG(vi->i_mode) && (NInoCompressed(ni) || NInoSparse(ni)))
		a->alloc_size = ni->itype.compressed.size;
	else
		a->alloc_size = ni->allocated_size;
	read_unlock_irqrestore(&ni->size_lock, flags);
	a->atime = ts_out(inode_get_atime(vi));
	a->mtime = ts_out(inode_get_mtime(vi));
	a->ctime = ts_out(inode_get_ctime(vi));
	a->crtime = ts_out(ni->i_crtime);
	a->file_attributes = le32_to_cpu(ni->flags);
	a->compressed = NInoCompressed(ni) && S_ISREG(vi->i_mode);
	a->sparse = NInoSparse(ni) && S_ISREG(vi->i_mode);
	a->encrypted = NInoEncrypted(ni) && S_ISREG(vi->i_mode);
	if (S_ISDIR(vi->i_mode)) {
		/* For a directory the flags mean "create children like this". */
		a->compressed = !!(ni->flags & FILE_ATTR_COMPRESSED);
		a->sparse = !!(ni->flags & FILE_ATTR_SPARSE_FILE);
		a->encrypted = !!(ni->flags & FILE_ATTR_ENCRYPTED);
	}
	scan_attrs(vi, &a->has_ads, &a->reparse_tag);
}

int ntfs_getattr(ntfs_inode_t *h, struct ntfs_attr *attr)
{
	SHRINK_CACHE_ON_RETURN(h);
	if (!h || !attr)
		return -EINVAL;
	fill_attr(VI(h), attr);
	return 0;
}

int ntfs_setattr(ntfs_inode_t *h, const struct ntfs_attr *attr, uint32_t valid)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h);
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_journal_setattr *st = NULL;
	struct iattr ia = { 0 };
	int err = 0;
	int extents_before = 0;
	/* Round 236: i_size before the mutation, the force-write
	 * trigger's size side (below). */
	loff_t size_before = 0;
	/* Round 236: the setattr transaction aborted (or never
	 * began), so a size change stands unjournaled. */
	bool resize_unjournaled = false;
	/* Round 205: whether this op allocated anything ($MFT
	 * records or clusters), read off the live ledger just
	 * before the finish ends it (below). */
	bool op_allocated = false;

	if (!h || !attr)
		return -EINVAL;
	if (IS_RDONLY(vi))
		return -EROFS;
	/*
	 * PORT-EXTRA: the upstream VFS refuses every mutation of an
	 * immutable inode (inode_change_ok) and this port has no such
	 * VFS, so the public entry points enforce S_IMMUTABLE
	 * themselves. Without this the flag upstream f72df3a4c33b sets
	 * on system files would be unobservable — and the existing
	 * delete gate was option-gated on sys_immutable, which nothing
	 * in the port ever passes. Internal maintenance never uses
	 * these entry points (it writes through ntfs_attr_write and
	 * the mft code directly), so nothing legitimate is blocked.
	 */
	if (IS_IMMUTABLE(vi))
		return -EPERM;
	if ((valid & NTFS_SETATTR_SIZE) && S_ISDIR(vi->i_mode))
		return -EISDIR;
	/* A symlink has no addressable data stream; see ntfs_write(). Only the
	 * size is refused -- mode and the timestamps are set on symlinks. */
	if ((valid & NTFS_SETATTR_SIZE) && S_ISLNK(vi->i_mode))
		return -EINVAL;

	inode_lock(vi);
	/*
	 * PORT: journal the setattr (docs/JOURNAL-DESIGN.md Phase 3).
	 * Begin before the FLAGS/CRTIME mutations below: the begin
	 * snapshots the $SI 36 bytes, the $EA pair and the $DATA sizes
	 * as they stand before this call. A begin failure is not a
	 * setattr failure — the driver set attributes unjournaled for
	 * years — so warn and proceed unjournaled with st NULL. A
	 * symlink, a special file, a non-resident $EA or no writer
	 * also begins NULL and proceeds unjournaled.
	 */
	err = ntfs_journal_setattr_begin(ni->vol, ni, &st);
	if (err) {
		ntfs_warning(ni->vol->sb,
			   "journal begin failed (%d); setting attributes unjournaled.\n",
			   err);
		err = 0;
	}
	/* Round 205: the extent count before the mutation, the
	 * force-write trigger's begin side (the xattr class's shape,
	 * round 107). Read under the inode lock with the record
	 * stable; a nonzero delta at finish means this op allocated
	 * an extent. */
	extents_before = ntfs_count_extents(ni);
	size_before = i_size_read(vi);
	if (valid & NTFS_SETATTR_SIZE) {
		ia.ia_valid |= ATTR_SIZE;
		ia.ia_size = attr->size;
	}
	if (valid & NTFS_SETATTR_MODE) {
		ia.ia_valid |= ATTR_MODE;
		ia.ia_mode = attr->mode & ~S_IFMT;
	}
	/* NTFS_SETATTR_UID/GID: noowners, accepted and ignored. */
	if (valid & NTFS_SETATTR_ATIME) {
		ia.ia_valid |= ATTR_ATIME;
		ia.ia_atime = ts_in(attr->atime);
	}
	if (valid & NTFS_SETATTR_MTIME) {
		ia.ia_valid |= ATTR_MTIME;
		ia.ia_mtime = ts_in(attr->mtime);
	}
	if (valid & NTFS_SETATTR_CTIME) {
		ia.ia_valid |= ATTR_CTIME;
		ia.ia_ctime = ts_in(attr->ctime);
	}
	if (valid & NTFS_SETATTR_FLAGS) {
		__le32 settable = FILE_ATTR_VALID_SET_FLAGS;
		__le32 nflags = (ni->flags & ~settable) |
				(cpu_to_le32(attr->file_attributes) & settable);

		if (nflags != ni->flags) {
			ni->flags = nflags;
			NInoSetFileNameDirty(ni);
			if (!(ia.ia_valid & ATTR_CTIME)) {
				ia.ia_valid |= ATTR_CTIME;
				ia.ia_ctime = current_time(vi);
			}
		}
	}
	/* Round 104 (sweep G38, ACL half): a mode change bumps
	 * ctime, the upstream VFS setattr_copy rule and the
	 * FLAGS branch's pattern above. Without it a mode-only
	 * chmod left $SI ctime at create time (probe_r104b) and
	 * the setattr class staged no $SI/$FILE_NAME times at
	 * all — the chmod transaction carried only the $LXMOD
	 * $EA update. ntfs_vfs_setattr already sets FileNameDirty
	 * when ATTR_CTIME is in ia_valid, and the setattr class
	 * already stages the times, so the bump is the whole fix
	 * for this path. A chmod to the same mode bumps nothing.
	 * UID/GID stay no-ops under noowners (accepted and
	 * ignored above), so they bump nothing either. */
	if ((valid & NTFS_SETATTR_MODE) &&
	    ((attr->mode & ~S_IFMT) != (vi->i_mode & ~S_IFMT))) {
		if (!(ia.ia_valid & ATTR_CTIME)) {
			ia.ia_valid |= ATTR_CTIME;
			ia.ia_ctime = current_time(vi);
		}
	}
	if (valid & NTFS_SETATTR_CRTIME) {
		ni->i_crtime = ts_in(attr->crtime);
		NInoSetFileNameDirty(ni);
		mark_inode_dirty(vi);
	}
	if (ia.ia_valid)
		err = ntfs_vfs_setattr(vi, &ia, st);
	/*
	 * PORT (§2.2 ACL write path, docs/ACL-DESIGN.md §3.3): when
	 * the setattr is journaled, allocate the rewritten SD inside
	 * the transaction — snapshot $SDS, live-write the entry and
	 * the indexes, flush the $SDS bytes, point the file's $SI at
	 * the new id — and record it all in the carrier for the
	 * finish to stage. Runs before the finish block takes
	 * mrec_lock (the allocation takes it itself for the $SI
	 * write). Fail-open: every allocation failure returns 0 with
	 * nothing recorded, so the finish stages no $Secure records
	 * and the SD is left stale, exactly the unjournaled outcome.
	 */
	if (st && (ia.ia_valid & ATTR_MODE) && !err)
		ntfs_journal_setattr_sd_alloc(st, ni, ia.ia_mode & 0777,
					      S_ISDIR(vi->i_mode));
	/* Round 205: read the live ledger before the finish ends it
	 * — a nonzero count means this op allocated ($MFT records or
	 * clusters), and the abort-appended compensating transaction
	 * (if the finish aborts) needs the op-end force-write's
	 * forget just as much as an extent growth does. */
	op_allocated = st && ntfs_alloc_ledger_count(ni->vol) > 0;
	if (st) {
		/*
		 * Stage the $SI/$EA/$FILE_NAME records from the live
		 * record and commit — or abort when the setattr failed,
		 * the stage failed, the resize was unjournaled, or
		 * nothing was staged. The finish maps the record, so
		 * it runs under mrec_lock, the same order the truncate
		 * commit uses. A commit failure marks the volume: the
		 * next mount's replay undoes the partial transaction
		 * and restores the old attributes.
		 */
		struct mft_record *mrec;

		mutex_lock(&ni->mrec_lock);
		if (err) {
			resize_unjournaled = true;
			ntfs_journal_setattr_abort(st);
		} else {
			mrec = map_mft_record(ni);
			if (IS_ERR(mrec)) {
				resize_unjournaled = true;
				ntfs_journal_setattr_abort(st);
			} else {
				err = ntfs_journal_setattr_finish(st, ni, mrec,
						&resize_unjournaled);
				unmap_mft_record(ni);
				if (err)
					NVolSetErrors(ni->vol);
			}
		}
		mutex_unlock(&ni->mrec_lock);
	}
	/*
	 * PORT (§2.2 ACL write path, docs/ACL-DESIGN.md §3.2): the
	 * UNJOURNALED path only — when the setattr had no transaction
	 * (st NULL), allocate the rewritten SD in $Secure after the
	 * setattr, as commit C did. When st was set, the journaled
	 * allocation above already ran (or failed open); running the
	 * unjournaled one here too would only re-dedup to the same id.
	 * Fail-open: the return is ignored — the $LXMOD write above
	 * already records the mode, so any allocation failure leaves
	 * the SD stale, never the mode wrong.
	 */
	if (!st && (ia.ia_valid & ATTR_MODE) && !err)
		ntfs_sd_chmod_alloc(ni->vol, ni, ia.ia_mode & 0777,
				    S_ISDIR(vi->i_mode));
	inode_unlock(vi);
	/* Round 205: the op allocated an extent record or clusters —
	 * force the extension to disk. The staging (when the
	 * transaction committed) is the atomic mechanism; this write
	 * is the only durability for the aborted and unjournaled
	 * cases, where the extension exists in memory only. Runs
	 * after the transaction closed and the locks are down (the
	 * WAL gate is down, __ntfs_write_inode takes mrec_lock
	 * itself), whether the op committed, aborted or ran
	 * unjournaled and regardless of err — the extension stands
	 * in memory either way. Harmless on the committed path
	 * (replay skips via MR_LSN). The xattr class's shape (round
	 * 107, widened round 202): the gate fires on extent growth
	 * OR any ledger allocation — the abort-appended compensating
	 * transaction needs this force-write's forget even when the
	 * op allocated clusters without growing extents. Round 236
	 * widened it again to any i_size change: a listed file's
	 * shrink resize is unjournaled (the truncate join refuses
	 * attribute lists, the finish aborts), allocates nothing
	 * and shrinks no extent count, so neither old condition
	 * fired — yet eviction writeback then flushed the $Bitmap
	 * cluster clears while the record's old sizes stayed on
	 * disk, tearing the volume (ntfsck bitmap diff, the freed
	 * clusters reallocatable under a live runlist). The same
	 * hole covered an unjournaled extend (non-resident $EA:
	 * st NULL, no ledger). A size change is exactly this
	 * carrier's allocation-moving shape; landing the record,
	 * parents and both bitmaps makes it durable and
	 * consistent. Only when the resize stands unjournaled
	 * (no transaction, or the finish aborted): a committed
	 * journaled resize is already atomic, and force-writing
	 * it would forget the transaction the journal tests pin
	 * and land the parent dup ahead of replay. Mode/times-
	 * only setattrs change no size and stay on the
	 * journaled/dirty-only paths, as before. */
	if (ntfs_count_extents(ni) > extents_before || op_allocated ||
	    (i_size_read(vi) != size_before &&
	     (!st || resize_unjournaled))) {
		if (ntfs_test_pre_force_write_hook)
			ntfs_test_pre_force_write_hook();
		ntfs_setattr_force_write(ni->vol, vi);
	}
	return err;
}

/* ---- namespace -------------------------------------------------------- */

/* Path components must be plain names. */
static int check_component(const char *name, size_t *len_out)
{
	size_t len;

	if (!name)
		return -EINVAL;
	len = strlen(name);
	if (!len || len > NTFS_MAX_NAME_BYTES)
		return len ? -ENAMETOOLONG : -EINVAL;
	if (memchr(name, '/', len))
		return -EINVAL;
	if (name[0] == '.' && (len == 1 || (len == 2 && name[1] == '.')))
		return -EINVAL;
	*len_out = len;
	return 0;
}

int ntfs_lookup(ntfs_inode_t *dh, const char *name, ntfs_inode_t **out)
{
	SHRINK_CACHE_ON_RETURN(dh);
	struct inode *dir = VI(dh), *vi;
	size_t len;
	int err;

	*out = NULL;
	if (!dh || !name)
		return -EINVAL;
	if (!S_ISDIR(dir->i_mode))
		return -ENOTDIR;
	len = strlen(name);
	if (!len || memchr(name, '/', len))
		return -EINVAL;
	if (name[0] == '.' && len == 1) {
		ihold(dir);
		*out = dh;
		return 0;
	}
	if (name[0] == '.' && len == 2 && name[1] == '.') {
		u64 parent = ntfs_vfs_parent_ino(dir);

		if (parent == (u64)-1)
			return -EIO;
		vi = ntfs_iget(dir->i_sb, parent);
		if (IS_ERR(vi))
			return PTR_ERR(vi);
		*out = HANDLE(vi);
		return 0;
	}
	if (len > NTFS_MAX_NAME_BYTES)
		return -ENAMETOOLONG;
	inode_lock_shared(dir);
	vi = ntfs_vfs_lookup(dir, name, (int)len);
	inode_unlock_shared(dir);
	if (IS_ERR(vi))
		return PTR_ERR(vi);
	err = 0;
	*out = HANDLE(vi);
	return err;
}

static int do_create(ntfs_inode_t *dh, const char *name, umode_t mode,
		     const char *target, ntfs_inode_t **out)
{
	struct inode *dir = VI(dh), *vi;
	size_t len;
	int err;

	if (out)
		*out = NULL;
	if (!dh)
		return -EINVAL;
	err = check_component(name, &len);
	if (err)
		return err;
	if (!S_ISDIR(dir->i_mode))
		return -ENOTDIR;
	if (IS_RDONLY(dir))
		return -EROFS;
	inode_lock(dir);
	vi = ntfs_vfs_lookup(dir, name, (int)len);
	if (!IS_ERR(vi)) {
		iput(vi);
		err = -EEXIST;
	} else if (PTR_ERR(vi) != -ENOENT) {
		err = PTR_ERR(vi);
	} else {
		vi = ntfs_vfs_create(dir, name, (int)len, mode, target);
		if (IS_ERR(vi))
			err = PTR_ERR(vi);
		else if (out)
			*out = HANDLE(vi);
		else
			iput(vi);
	}
	inode_unlock(dir);
	return err;
}

int ntfs_create(ntfs_inode_t *dir, const char *name, uint32_t mode, ntfs_inode_t **out)
{
	SHRINK_CACHE_ON_RETURN(dir);
	return do_create(dir, name, S_IFREG | (mode & 0777), NULL, out);
}

int ntfs_mknod(ntfs_inode_t *dir, const char *name, uint32_t mode, ntfs_inode_t **out)
{
	SHRINK_CACHE_ON_RETURN(dir);
	return do_create(dir, name, mode, NULL, out);
}

int ntfs_mkdir(ntfs_inode_t *dir, const char *name, uint32_t mode, ntfs_inode_t **out)
{
	SHRINK_CACHE_ON_RETURN(dir);
	return do_create(dir, name, S_IFDIR | (mode & 0777), NULL, out);
}

int ntfs_symlink(ntfs_inode_t *dir, const char *name, const char *target,
		 ntfs_inode_t **out)
{
	SHRINK_CACHE_ON_RETURN(dir);
	if (!target || !*target)
		return -EINVAL;
	if (strlen(target) >= PATH_MAX)
		return -ENAMETOOLONG;
	return do_create(dir, name, S_IFLNK | 0777, target, out);
}

int ntfs_readlink(ntfs_inode_t *h, char *buf, size_t bufsize, size_t *len_out)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h);
	struct ntfs_inode *ni = NTFS_I(vi);
	struct reparse_point *rp = NULL;
	s64 rp_size = 0;
	int err = -EINVAL;

	if (!h || !len_out)
		return -EINVAL;
	*len_out = 0;
	if (!S_ISLNK(vi->i_mode))
		return -EINVAL;

	if (ni->target) {
		/* Decoded by reparse.c at inode load: WSL, native symlink or
		 * junction. link_target() adds the "../" prefix a
		 * volume-absolute target needs. */
		ssize_t n = link_target(vi, NULL, 0);	/* length first */

		if (n < 0)
			return (int)n;
		*len_out = (size_t)n;		/* reported even on -ERANGE, so the
						 * caller can size a retry */
		if (!buf)
			return 0;
		if (bufsize < (size_t)n)
			return -ERANGE;
		n = link_target(vi, buf, bufsize);
		return n < 0 ? (int)n : 0;
	}

	mutex_lock(&ni->mrec_lock);
	/* G64 (round 123): the base lock is held here, so the
	 * readall uses the _locked variant (plain readall would
	 * deadlock on the self-hold after the G64 retarget). */
	rp = ntfs_attr_readall_locked(ni, AT_REPARSE_POINT, NULL, 0, &rp_size);
	if (IS_ERR(rp))
		rp = NULL;
	mutex_unlock(&ni->mrec_lock);
	if (rp && rp_size >= (s64)sizeof(*rp) &&
	    rp->reparse_tag == IO_REPARSE_TAG_SYMLINK) {
		struct ntfs_win_symlink *sl = (struct ntfs_win_symlink *)rp->reparse_data;
		unsigned int off = le16_to_cpu(sl->print_name_offset);
		unsigned int nlen = le16_to_cpu(sl->print_name_length);
		unsigned char *s = NULL;
		int slen;

		if (!nlen) {
			off = le16_to_cpu(sl->subst_name_offset);
			nlen = le16_to_cpu(sl->subst_name_length);
		}
		if (sizeof(*sl) + off + nlen > le16_to_cpu(rp->reparse_data_length))
			goto out;
		slen = ntfs_ucstonls(ni->vol, (const __le16 *)((u8 *)sl->path_buffer + off),
				     nlen / 2, &s, 0);
		if (slen < 0) {
			err = slen;
			goto out;
		}
		{
			char *p = (char *)s, *q = p;

			/* "\??\" and "X:" prefixes have no meaning here. */
			if (slen >= 4 && !memcmp(p, "\\??\\", 4))
				p += 4;
			if (isalpha((unsigned char)p[0]) && p[1] == ':')
				p += 2;
			for (q = p; *q; q++)
				if (*q == '\\')
					*q = '/';
			*len_out = strlen(p);
			err = 0;
			if (buf) {
				if (bufsize < *len_out)
					err = -ERANGE;
				else
					memcpy(buf, p, *len_out);
			}
		}
		kfree(s);
	}
out:
	kvfree(rp);
	return err;
}

int ntfs_link(ntfs_inode_t *h, ntfs_inode_t *dh, const char *name)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h), *dir = VI(dh), *old;
	size_t len;
	int err;

	if (!h || !dh)
		return -EINVAL;
	err = check_component(name, &len);
	if (err)
		return err;
	if (!S_ISDIR(dir->i_mode))
		return -ENOTDIR;
	if (S_ISDIR(vi->i_mode))
		return -EPERM;
	if (IS_RDONLY(dir))
		return -EROFS;
	/*
	 * Windows' cap (NTFS_LINK_MAX). Enforced here, at the one entry point
	 * that really adds a name, and not down in __ntfs_link(): rename() runs
	 * through __ntfs_link() as well, adding the new name before dropping
	 * the old one, and a file sitting at the cap must still be renameable
	 * because the net number of names does not change. i_nlink is loaded
	 * from the MFT record's link_count, so it is the count on disk.
	 */
	if (vi->i_nlink >= NTFS_LINK_MAX)
		return -EMLINK;
	inode_lock(dir);
	old = ntfs_vfs_lookup(dir, name, (int)len);
	if (!IS_ERR(old)) {
		iput(old);
		err = -EEXIST;
	} else if (PTR_ERR(old) != -ENOENT) {
		err = PTR_ERR(old);
	} else {
		err = ntfs_vfs_link(vi, dir, name, (int)len);
	}
	inode_unlock(dir);
	return err;
}

static int do_unlink(ntfs_inode_t *dh, const char *name, bool rmdir)
{
	struct inode *dir = VI(dh);
	size_t len;
	int err;

	if (!dh)
		return -EINVAL;
	err = check_component(name, &len);
	if (err)
		return err;
	if (!S_ISDIR(dir->i_mode))
		return -ENOTDIR;
	if (IS_RDONLY(dir))
		return -EROFS;
	/*
	 * PORT (upstream a4144ca, finding 43): rmdir locks a
	 * directory and then one in it. lock_two_dirs() can take
	 * the same two the other way round, so the two exclude
	 * each other.
	 */
	if (rmdir)
		mutex_lock(&rename_mutex);
	inode_lock(dir);
	err = ntfs_vfs_unlink(dir, name, (int)len, rmdir);
	inode_unlock(dir);
	if (rmdir)
		mutex_unlock(&rename_mutex);
	return err;
}

int ntfs_unlink(ntfs_inode_t *dir, const char *name)
{
	SHRINK_CACHE_ON_RETURN(dir);
	return do_unlink(dir, name, false);
}

int ntfs_rmdir(ntfs_inode_t *dir, const char *name)
{
	SHRINK_CACHE_ON_RETURN(dir);
	return do_unlink(dir, name, true);
}

/* Is @ancestor_ino an ancestor of (or equal to) directory @dir? */
/*
 * The string readlink() returns for @vi, and its length. Both fill_attr and
 * ntfs_readlink use this, so st_size always equals what readlink produces.
 *
 * A link-relative target (a WSL link, or a RELATIVE native symlink) is
 * ni->target verbatim. A volume-absolute one -- a junction, or an absolute
 * native symlink, whose drive letter reparse.c has already dropped -- is
 * ni->target with one "../" per directory between the link and the volume
 * root, so it resolves from wherever the volume is mounted without our
 * needing to know where that is. This is Linux ntfs3's convention, and
 * the port's default (native_symlink=rel). Under native_symlink=raw the
 * volume-absolute target is returned verbatim instead (upstream
 * 115446b06fb7).
 *
 * Depth is the link's PHYSICAL depth, found by walking $FILE_NAME parent
 * references, so a hard-linked or bind-mounted view cannot skew it. A
 * directory record has exactly one parent, so for junctions it is exact.
 *
 * Returns the length, or a negative errno. When @buf is NULL only the length
 * is computed. Computed on demand rather than cached so that renaming an
 * ancestor cannot leave a stale prefix behind.
 */
static ssize_t link_target(struct inode *vi, char *buf, size_t bufsize)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	size_t tlen, depth = 0, need;
	u64 cur;

	if (!ni->target)
		return -EINVAL;
	tlen = strlen(ni->target);
	/* Upstream 115446b06fb7 (native_symlink=raw|rel): only translate a
	 * volume-absolute target into a volume-relative one when the mount
	 * asked for rel. Under raw the decoded target is returned verbatim.
	 * The port's default is rel (see NTFS_MOUNT_NATIVE_SYMLINK_RAW);
	 * upstream's default is raw. */
	if (ni->target_volume_abs && NVolNativeSymlinkRel(ni->vol)) {
		int guard = 0;

		cur = vi->i_ino;
		while (cur != FILE_root && guard++ < 4096) {
			struct inode *p;
			u64 parent;

			if (cur == vi->i_ino) {
				parent = ntfs_vfs_parent_ino(vi);
			} else {
				p = ntfs_iget(vi->i_sb, cur);
				if (IS_ERR(p))
					return PTR_ERR(p);
				parent = ntfs_vfs_parent_ino(p);
				iput(p);
			}
			if (parent == (u64)-1 || parent == cur)
				break;
			/* the link itself sits in its parent; count the parent's
			 * ancestors, not the parent */
			if (cur != vi->i_ino)
				depth++;
			cur = parent;
		}
	}
	need = depth * 3 + tlen;
	if (!buf)
		return (ssize_t)need;
	if (bufsize < need)
		return -ERANGE;
	while (depth--) {
		memcpy(buf, "../", 3);
		buf += 3;
	}
	memcpy(buf, ni->target, tlen);
	return (ssize_t)need;
}

/*
 * ntfs_vfs_is_subdir - is @dir @ancestor_ino itself or below it?
 *
 * Walk the parent chain via ntfs_vfs_parent_ino(). Returns 1 if
 * @dir is @ancestor_ino or descends from it, 0 if not, negative
 * (-EIO, -ELOOP) on error. Formerly static is_subdir(); exported
 * for the rename lock ordering (round 77, D15): the caller needs
 * the same walk to decide which directory mrec_lock to take first.
 * See docs/D15-MREC-LOCK-ABBA-DESIGN.md §4a.
 */
int ntfs_vfs_is_subdir(struct inode *dir, u64 ancestor_ino)
{
	u64 cur = dir->i_ino;
	int depth = 0;

	while (depth++ < 4096) {
		struct inode *vi;
		u64 parent;

		if (cur == ancestor_ino)
			return 1;
		if (cur == FILE_root)
			return 0;
		vi = ntfs_iget(dir->i_sb, cur);
		if (IS_ERR(vi))
			return PTR_ERR(vi);
		parent = ntfs_vfs_parent_ino(vi);
		iput(vi);
		if (parent == (u64)-1)
			return -EIO;
		if (parent == cur)
			return 0;
		cur = parent;
	}
	return -ELOOP;
}

int ntfs_rename(ntfs_inode_t *odh, const char *old_name,
		ntfs_inode_t *ndh, const char *new_name)
{
	SHRINK_CACHE_ON_RETURN(odh);
	struct inode *old_dir = VI(odh), *new_dir = VI(ndh);
	size_t old_len, new_len;
	int err;

	if (!odh || !ndh)
		return -EINVAL;
	err = check_component(old_name, &old_len);
	if (err)
		return err;
	err = check_component(new_name, &new_len);
	if (err)
		return err;
	if (!S_ISDIR(old_dir->i_mode) || !S_ISDIR(new_dir->i_mode))
		return -ENOTDIR;
	if (old_dir->i_sb != new_dir->i_sb)
		return -EXDEV;
	if (IS_RDONLY(old_dir))
		return -EROFS;

	mutex_lock(&rename_mutex);
	lock_two_dirs(old_dir, new_dir);

	if (old_dir != new_dir) {
		/* A directory must not be moved into its own subtree. */
		struct inode *vi = ntfs_vfs_lookup(old_dir, old_name, (int)old_len);

		if (IS_ERR(vi)) {
			err = PTR_ERR(vi);
			goto out;
		}
		if (S_ISDIR(vi->i_mode)) {
			int r = ntfs_vfs_is_subdir(new_dir, vi->i_ino);

			if (r < 0)
				err = r;
			else if (r)
				err = -EINVAL;
		}
		iput(vi);
		if (err)
			goto out;
	}
	err = ntfs_vfs_rename(old_dir, old_name, (int)old_len,
			      new_dir, new_name, (int)new_len);
out:
	unlock_two_dirs(old_dir, new_dir);
	mutex_unlock(&rename_mutex);
	return err;
}

/* ---- readdir ---------------------------------------------------------- */

/*
 * PORT (upstream 7b5533f, finding 45): the names are collected
 * first and handed to the callback afterwards. The walk holds the
 * directory's mrec_lock, and under it nobody may open a file in the
 * directory (whoever is changing that file can be waiting for the
 * directory), ask what kind of reparse point or Interix link a name
 * is, or call back into the driver, as a callback that removes the
 * name it was given did, deadlocking on the record. The directory's
 * shared i_rwsem is held throughout, so the names cannot change
 * between the two.
 */
#define READDIR_BATCH_BYTES (16 * 1024)

struct readdir_entry {
	loff_t pos;
	u64 ino;
	unsigned type;
	int namelen;
	char name[];
};

struct readdir_ctx {
	struct dir_context ctx;		/* must be first */
	struct inode *dir;
	bool want_attr;
	ntfs_readdir_cb cb;
	void *cb_ctx;
	bool stopped;
	bool full;
	size_t used;
	u8 batch[READDIR_BATCH_BYTES];
};

static bool readdir_actor(struct dir_context *dctx, const char *name, int namelen,
			  loff_t pos, u64 ino, unsigned type)
{
	struct readdir_ctx *rc = (struct readdir_ctx *)dctx;
	struct readdir_entry *e;
	size_t size = ALIGN(sizeof(*e) + namelen, sizeof(void *));

	if (rc->used + size > sizeof(rc->batch)) {
		rc->full = true;
		return false;
	}
	e = (struct readdir_entry *)(rc->batch + rc->used);
	e->pos = pos;
	e->ino = ino;
	e->type = type;
	e->namelen = namelen;
	memcpy(e->name, name, namelen);
	rc->used += size;
	return true;
}

/* Hand the collected names to the callback. Returns the cookie. */
static loff_t readdir_deliver(struct readdir_ctx *rc)
{
	size_t off = 0;
	loff_t cookie = rc->ctx.pos;

	while (off < rc->used) {
		struct readdir_entry *e =
			(struct readdir_entry *)(rc->batch + off);
		struct ntfs_dirent ent;
		unsigned type = e->type;

		off += ALIGN(sizeof(*e) + e->namelen, sizeof(void *));
		if (type & NTFS_DT_ASK) {
			/* The entry did not say; ask the file. */
			unsigned asked = ntfs_reparse_tag_dt_types(
				NTFS_I(rc->dir)->vol, e->ino);

			if (asked == DT_UNKNOWN)
				asked = ntfs_interix_dt_types(
					NTFS_I(rc->dir)->vol, e->ino);
			type = asked != DT_UNKNOWN ? asked
						   : type & ~NTFS_DT_ASK;
		}
		memset(&ent, 0, sizeof(ent));
		ent.inode_no = e->ino;
		ent.name = e->name;
		ent.name_len = e->namelen;
		ent.cookie = e->pos;
		switch (type) {
		case DT_DIR:
			ent.type = NTFS_ITEM_DIR;
			break;
		case DT_LNK:
			ent.type = NTFS_ITEM_SYMLINK;
			break;
		case DT_REG:
			ent.type = NTFS_ITEM_FILE;
			break;
		default:
			ent.type = NTFS_ITEM_OTHER;
			break;
		}
		if (rc->want_attr) {
			struct inode *vi;

			if (e->ino == rc->dir->i_ino) {
				vi = rc->dir;
				ihold(vi);
			} else {
				vi = ntfs_iget(rc->dir->i_sb, e->ino);
			}
			if (!IS_ERR(vi)) {
				fill_attr(vi, &ent.attr);
				ent.has_attr = true;
				/* The index knows better than the mode
				 * for reparse points; keep the type
				 * readdir derived. */
				iput(vi);
			}
		}
		if (rc->cb(&ent, rc->cb_ctx)) {
			rc->stopped = true;
			return e->pos;
		}
		cookie = e->pos;
	}
	return cookie;
}

int ntfs_readdir(ntfs_inode_t *dh, uint64_t *cookie, bool want_attr,
		 ntfs_readdir_cb cb, void *ctx, bool *eof)
{
	SHRINK_CACHE_ON_RETURN(dh);
	struct inode *dir = VI(dh);
	struct readdir_ctx *rc;
	struct file file;
	loff_t pos;
	int err = 0;

	if (!dh || !cookie || !cb || !eof)
		return -EINVAL;
	*eof = false;
	if (!S_ISDIR(dir->i_mode))
		return -ENOTDIR;
	if (!dir->i_fop || !dir->i_fop->iterate_shared)
		return -EIO;

	rc = kzalloc(sizeof(*rc), GFP_KERNEL);
	if (!rc)
		return -ENOMEM;
	rc->ctx.actor = readdir_actor;
	rc->dir = dir;
	rc->want_attr = want_attr;
	rc->cb = cb;
	rc->cb_ctx = ctx;
	pos = (loff_t)*cookie;

	memset(&file, 0, sizeof(file));
	file.f_inode = dir;
	file.f_mapping = dir->i_mapping;

	inode_lock_shared(dir);
	for (;;) {
		rc->ctx.pos = pos;
		rc->used = 0;
		rc->full = false;
		file.f_pos = pos;
		err = dir->i_fop->iterate_shared(&file, &rc->ctx);
		if (err == -ENOENT && file.private_data) {
			/*
			 * PORT (finding 45): resuming by looking the
			 * name up failed, or landed elsewhere in a
			 * directory that is out of order or has a
			 * name twice. Walk it from the start; the
			 * walk skips what is before pos.
			 */
			if (dir->i_fop->release)
				dir->i_fop->release(dir, &file);
			file.private_data = NULL;
			continue;
		}
		if (err)
			break;
		pos = readdir_deliver(rc);
		if (rc->stopped) {
			*cookie = (uint64_t)pos;
			break;
		}
		if (!rc->full) {
			*cookie = (uint64_t)rc->ctx.pos;
			*eof = true;
			break;
		}
		pos = rc->ctx.pos;
	}
	if (file.private_data && dir->i_fop->release)
		dir->i_fop->release(dir, &file);
	inode_unlock_shared(dir);
	kfree(rc);
	return err;
}

/* ---- data ------------------------------------------------------------- */

/* Copy [pos, pos + len) of a stream through the page cache. */
static int cached_read(struct inode *vi, void *buf, loff_t pos, size_t len)
{
	struct address_space *mapping = vi->i_mapping;

	while (len) {
		struct folio *folio;
		size_t off = pos & ~PAGE_MASK;
		size_t n = min_t(size_t, PAGE_SIZE - off, len);

		folio = read_mapping_folio(mapping, pos >> PAGE_SHIFT, NULL);
		if (IS_ERR(folio))
			return PTR_ERR(folio);
		memcpy_from_folio(buf, folio, off, n);
		folio_put(folio);
		buf = (u8 *)buf + n;
		pos += n;
		len -= n;
	}
	return 0;
}

static int cached_write(struct inode *vi, const void *buf, loff_t pos, size_t len)
{
	struct address_space *mapping = vi->i_mapping;

	while (len) {
		struct folio *folio;
		size_t off = pos & ~PAGE_MASK;
		size_t n = min_t(size_t, PAGE_SIZE - off, len);
		int err = ntfs_vfs_map_page(NTFS_I(vi), pos);

		if (err)
			return err;
		folio = read_mapping_folio(mapping, pos >> PAGE_SHIFT, NULL);
		if (IS_ERR(folio))
			return PTR_ERR(folio);
		folio_lock(folio);
		memcpy_to_folio(folio, off, buf, n);
		folio_mark_dirty(folio);
		folio_unlock(folio);
		folio_put(folio);
		buf = (const u8 *)buf + n;
		pos += n;
		len -= n;
	}
	return 0;
}

/* Bring the device up to date with the cache for [pos, end) and drop the
 * cached copies, so a direct transfer sees and leaves the truth. */
static void cache_sync_range(struct inode *vi, loff_t pos, loff_t end)
{
	struct address_space *mapping = vi->i_mapping;

	if (!mapping->nrpages)
		return;
	filemap_write_and_wait_range(mapping, pos, end - 1);
	invalidate_inode_pages2_range(mapping, pos >> PAGE_SHIFT,
				      (end - 1) >> PAGE_SHIFT);
}

/*
 * The inode whose mrec_lock protects the attribute of @ni. For a
 * stream that is the file it belongs to: it is a part of the file's
 * MFT record, and shares it with everything that works on the file.
 * The mrec_lock of the attribute inode itself protects nothing
 * (upstream d98bae5, finding 44/U39).
 */
static inline struct ntfs_inode *base_of(struct ntfs_inode *ni)
{
	return NInoAttr(ni) ? ni->ext.base_ntfs_ino : ni;
}

static ssize_t resident_read(struct inode *vi, void *buf, size_t count, loff_t pos)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_attr_search_ctx *ctx;
	u32 attr_len;
	ssize_t ret;

	/*
	 * G44 (round 108, docs/G44-DIRECT-ADS-LOCK-DESIGN.md): the
	 * lock is the BASE record's. For a named $DATA stream ni is
	 * an attribute inode whose own mrec_lock is a distinct mutex
	 * the link/unlink writers never take, so a direct ADS read
	 * raced the same memmove the D16 folio fix closes. Blocking:
	 * the callers hold only i_rwsem (do_read/do_write), so no
	 * mrec_lock is held at the call.
	 */
	mutex_lock(&base_of(ni)->mrec_lock);
	ctx = ntfs_attr_get_search_ctx(base_of(ni), NULL);
	if (!ctx) {
		ret = -ENOMEM;
		goto out;
	}
	ret = ntfs_attr_lookup(ni->type, ni->name, ni->name_len, CASE_SENSITIVE,
			       0, NULL, 0, ctx);
	if (ret) {
		if (ret == -ENOENT)
			ret = -EIO;
		goto put;
	}
	if (ctx->attr->non_resident) {
		ret = -EAGAIN;	/* converted under us; caller retries */
		goto put;
	}
	attr_len = le32_to_cpu(ctx->attr->data.resident.value_length);
	if (pos >= attr_len) {
		ret = 0;
		goto put;
	}
	ret = min_t(size_t, count, attr_len - pos);
	/* G44 test hook (see vfs.h): the test rendezvous here,
	 * after the lookup, with attr_len computed and before the
	 * copy — a writer's unlink memmove must not interleave
	 * with the memcpy. Mirrors the D16 "resident_read" hook. */
	if (ntfs_test_lock_hook)
		ntfs_test_lock_hook("resident_read_direct");
	memcpy(buf, (u8 *)ctx->attr +
	       le16_to_cpu(ctx->attr->data.resident.value_offset) + pos, ret);
put:
	ntfs_attr_put_search_ctx(ctx);
out:
	mutex_unlock(&base_of(ni)->mrec_lock);
	return ret;
}

/*
 * do_read - read [offset, offset + count) of the stream behind @vi
 *
 * Works for file inodes and for attribute inodes (named $DATA streams).
 * Locking: caller holds vi's i_rwsem shared (or exclusive).
 */
static ssize_t do_read(struct inode *vi, void *buf, size_t count, loff_t pos)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	loff_t i_size, init_size, end, data_end;
	unsigned long flags;
	ssize_t ret;
	int err;

	i_size = i_size_read(vi);
	if (pos >= i_size) {
		ret = 0;
		goto out;
	}
	if (count > (size_t)(i_size - pos))
		count = i_size - pos;
	end = pos + count;

	if (NInoEncrypted(ni)) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	/*
	 * WOF decompression (round 47, docs/WOF-DESIGN.md §4 step 6):
	 * the round-42 refusal stood here because a WOF file read
	 * through resident_read() or the direct-read path would return
	 * the sparse stream's bytes (or zeros) as if they were the
	 * content. With wof.c landed, WOF reads go through the page
	 * cache instead -- like NInoCompressed files below -- so every
	 * folio is filled by ntfs_read_wof_compressed_block and the
	 * resident/direct paths are bypassed. The aops.c hook stays as
	 * the folio entry point (readahead and any direct folio user).
	 */
	if (NInoWofCompressed(ni)) {
		err = cached_read(vi, buf, pos, count);
		ret = err ? err : (ssize_t)count;
		goto out;
	}
	if (!NInoNonResident(ni)) {
		ret = resident_read(vi, buf, count, pos);
		if (ret != -EAGAIN)
			goto out;
	}
	if (NInoCompressed(ni)) {
		err = cached_read(vi, buf, pos, count);
		ret = err ? err : (ssize_t)count;
		goto out;
	}

	read_lock_irqsave(&ni->size_lock, flags);
	init_size = ni->initialized_size;
	read_unlock_irqrestore(&ni->size_lock, flags);
	data_end = min(end, init_size);
	if (data_end > pos) {
		loff_t head_end = min(data_end, (loff_t)round_up(pos, PAGE_SIZE));
		loff_t mid_end = max(head_end, (loff_t)round_down(data_end, PAGE_SIZE));
		u8 *p = buf;

		err = cached_read(vi, p, pos, head_end - pos);
		if (err)
			goto err;
		p += head_end - pos;
		if (mid_end > head_end) {
			cache_sync_range(vi, head_end, mid_end);
			err = ntfs_vfs_direct_read(vi, p, head_end, mid_end - head_end);
			if (err)
				goto err;
			p += mid_end - head_end;
		}
		if (data_end > mid_end) {
			err = cached_read(vi, p, mid_end, data_end - mid_end);
			if (err)
				goto err;
		}
	} else {
		data_end = pos;
	}
	if (end > data_end)
		memset((u8 *)buf + (data_end - pos), 0, end - data_end);
	ret = count;
	goto out;
err:
	ret = err;
out:
	return ret;
}

ssize_t ntfs_read(ntfs_inode_t *h, void *buf, size_t count, uint64_t offset)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h);
	ssize_t ret;

	if (!h || (!buf && count))
		return -EINVAL;
	if (S_ISDIR(vi->i_mode))
		return -EISDIR;
	if (S_ISLNK(vi->i_mode))
		return -EINVAL;
	if (NVolShutdown(NTFS_I(vi)->vol))
		return -EIO;
	if (!count)
		return 0;
	inode_lock_shared(vi);
	ret = do_read(vi, buf, count, offset);
	inode_unlock_shared(vi);
	return ret;
}

/* Zero the cluster at @vcn on the device. It must be allocated. */
static int zero_cluster(struct ntfs_inode *ni, s64 vcn)
{
	struct ntfs_volume *vol = ni->vol;
	s64 count, lcn = ntfs_vfs_map_vcn(ni, vcn, 1, &count);

	if (lcn < 0)
		return lcn == LCN_ENOMEM ? -ENOMEM : -EIO;
	return ntfs_dio_zero_range(VFS_I(ni), ntfs_cluster_to_bytes(vol, lcn),
				   vol->cluster_size);
}

/*
 * Zero the edges of [vcn, end_vcn), a hole alloc_range() has just filled with
 * new clusters, for a write of [pos, end): the first cluster when the write
 * starts inside it, the last when the write ends inside it, and either only
 * when the part the write leaves lies below @init_size.
 *
 * PORT: finding 29. A hole has nothing on the disk, so a new cluster holds
 * whatever was there before, often a deleted file's data. Upstream takes
 * buffered writes into a hole as delayed allocation
 * (ntfs_write_simple_iomap_begin_non_resident()): the mapping is IOMAP_F_NEW,
 * so iomap zeroes the folio around the write instead of reading it, and
 * ntfs_zero_range() zeroes the rest of the first and last cluster in the page
 * cache. Its direct I/O path allocates at once and zeroes those two clusters
 * on the device (ntfs_write_da_iomap_begin_non_resident()). The port allocates
 * at once for every write, and cached_write() then reads the edge pages
 * through the new mapping, so it zeroes as upstream's direct I/O does, before
 * anything can read the clusters. Bytes past @init_size read as zero and are
 * cleared by do_write()'s gap zeroing before initialized_size passes them, so
 * clusters wholly past it are left alone: an append pays nothing. A cluster
 * the write covers entirely is overwritten and needs nothing either.
 *
 * What is new is what was a hole before the allocation, not what
 * ntfs_attr_map_cluster() reports as allocated: without upstream b05a67615b98
 * (U14) a contiguous request can come back in two runs, which it merges into
 * the run list and reports as the first alone.
 */
static int zero_new_edges(struct ntfs_inode *ni, s64 vcn, s64 end_vcn,
			  loff_t pos, loff_t end, loff_t init_size)
{
	struct ntfs_volume *vol = ni->vol;
	loff_t start = ntfs_cluster_to_bytes(vol, vcn);
	loff_t stop = ntfs_cluster_to_bytes(vol, end_vcn);
	bool head = start < pos && start < init_size;
	bool tail = stop > end && end < init_size;
	int err = 0;

	if (head)
		err = zero_cluster(ni, vcn);
	if (!err && tail && !(head && end_vcn - vcn == 1))
		err = zero_cluster(ni, end_vcn - 1);
	return err;
}

/*
 * What alloc_range() has mapped into holes for one write, as vcn ranges in
 * ascending order, so that a write that fails can give it back
 * (release_holes()). After each ntfs_attr_map_cluster() call a range takes in
 * all that is mapped from its start, which includes a second run the
 * allocator can return without the call reporting it (no U14). It never takes
 * in what a call that fails may have left: the call cleans up after itself
 * (U20; if even its own free fails, it marks the volume in error), and
 * freeing it here could free clusters another file has taken since.
 */
struct vcn_range {
	s64 start, end;
};

struct filled_holes {
	struct vcn_range *r;
	unsigned int nr, max;
};

/* Open an empty range at @vcn, for a hole about to be filled. */
static int filled_holes_open(struct filled_holes *fh, s64 vcn)
{
	struct vcn_range *r;

	if (fh->nr == fh->max) {
		unsigned int max = fh->max ? 2 * fh->max : 8;

		r = krealloc(fh->r, max * sizeof(*r), GFP_NOFS);
		if (!r)
			return -ENOMEM;
		fh->r = r;
		fh->max = max;
	}
	fh->r[fh->nr].start = fh->r[fh->nr].end = vcn;
	fh->nr++;
	return 0;
}

/* The first vcn from @vcn on, below @end, that has no cluster. */
static s64 mapped_until(struct ntfs_inode *ni, s64 vcn, s64 end)
{
	s64 count;

	while (vcn < end && ntfs_vfs_map_vcn(ni, vcn, end - vcn, &count) >= 0)
		vcn += count;
	return vcn;
}

/* Allocate real clusters under [pos, pos + len) (upstream's writeback
 * allocation, done up front because the port writes to the device
 * directly), a hole at a time, zeroing what each hole's new clusters hold
 * around the write. @fh records what was mapped, for release_holes(). */
static int alloc_range(struct ntfs_inode *ni, loff_t pos, size_t len,
		       struct filled_holes *fh)
{
	struct ntfs_volume *vol = ni->vol;
	s64 vcn = ntfs_bytes_to_cluster(vol, pos);
	s64 end_vcn = ntfs_bytes_to_cluster(vol, pos + len - 1) + 1;
	unsigned long flags;
	loff_t init_size;
	int err;

	read_lock_irqsave(&ni->size_lock, flags);
	init_size = ni->initialized_size;
	read_unlock_irqrestore(&ni->size_lock, flags);

	while (vcn < end_vcn) {
		s64 lcn, count, hole_start, hole_end;

		lcn = ntfs_vfs_map_vcn(ni, vcn, end_vcn - vcn, &count);
		if (lcn >= 0) {
			vcn += count;
			continue;
		}
		if (lcn != LCN_HOLE && lcn != LCN_DELALLOC)
			return lcn == LCN_ENOMEM ? -ENOMEM :
			       lcn == LCN_ENOENT ? -ENOENT : -EIO;

		/* Fill the hole, in as many runs as the allocator returns. */
		hole_start = vcn;
		hole_end = vcn + count;
		err = filled_holes_open(fh, hole_start);
		if (err)
			return err;
		for (; vcn < hole_end; vcn = fh->r[fh->nr - 1].end) {
			bool balloc;

			mutex_lock(&base_of(ni)->mrec_lock);
			down_write(&ni->runlist.lock);
			err = ntfs_attr_map_cluster(ni, vcn, &lcn, &count,
						    hole_end - vcn, &balloc, true, false);
			up_write(&ni->runlist.lock);
			mutex_unlock(&base_of(ni)->mrec_lock);
			if (err)
				return err;
			if (count <= 0)
				return -EIO;
			fh->r[fh->nr - 1].end = mapped_until(ni, min(vcn + count, hole_end),
							     hole_end);
		}
		err = zero_new_edges(ni, hole_start, hole_end, pos, pos + len,
				     init_size);
		if (err)
			return err;
	}
	return 0;
}

/* Zero [start, end), within one page, if the page cache holds that page. */
static void zero_cached(struct address_space *mapping, loff_t start, loff_t end)
{
	struct folio *folio;

	folio = __filemap_get_folio(mapping, start >> PAGE_SHIFT, FGP_LOCK, 0);
	if (IS_ERR(folio))
		return;
	folio_zero_range(folio, start & ~PAGE_MASK, end - start);
	folio_unlock(folio);
	folio_put(folio);
}

/*
 * Take [start, end) out of the page cache, for clusters about to be given
 * back: the pages wholly inside go unwritten, and a page that also holds
 * bytes outside the range keeps them, dirty or not, with zeroes over the
 * range. Nothing is written back, so nothing of another write's goes with a
 * dropped page, and no writeback error is taken that a later fsync should
 * report. What this write left over the range goes to clusters that become a
 * hole, which write_folio skips.
 *
 * PORT: upstream's punch hole (ntfs_punch_hole(), file.c) writes back and
 * truncates the page cache from the hole to the end of the file. That needs
 * the writeback to succeed, and stops the punch when it does not; here the
 * punch is what undoes a failure, on a device that may be refusing writes.
 */
static void forget_range(struct inode *vi, loff_t start, loff_t end)
{
	struct address_space *mapping = vi->i_mapping;
	loff_t first = round_up(start, PAGE_SIZE), last = round_down(end, PAGE_SIZE);

	if (!mapping->nrpages)
		return;
	if (first > last) {
		zero_cached(mapping, start, end);	/* inside one page */
		return;
	}
	if (start < first)
		zero_cached(mapping, start, first);
	/* Page-aligned bounds only: the port's truncate_inode_pages_range()
	 * drops the whole page that holds its last byte. */
	if (first < last)
		truncate_inode_pages_range(mapping, first, last - 1);
	if (last < end)
		zero_cached(mapping, last, end);
}

/*
 * Wait out a writeback of the pages at either end of [start, end) that may
 * have mapped the range before it became a hole. forget_range() keeps those
 * pages, still dirty, and writeback holds a folio's lock from
 * ntfs_vfs_map_vcn() to the device write: once the lock has been taken here,
 * a writeback that saw the old clusters is done, and one that comes later
 * sees the hole. Without this, it could write into clusters another file has
 * taken since. The pages wholly inside are gone: truncation waited for them.
 */
static void settle_edge_pages(struct address_space *mapping, loff_t start, loff_t end)
{
	pgoff_t idx = start >> PAGE_SHIFT, last = (end - 1) >> PAGE_SHIFT;
	struct folio *folio;

	for (;;) {
		folio = __filemap_get_folio(mapping, idx, FGP_LOCK, 0);
		if (!IS_ERR(folio)) {
			folio_unlock(folio);
			folio_put(folio);
		}
		if (idx == last)
			break;
		idx = last;
	}
}

/* Zero on the device what [vcn, vcn + len) of @ni is mapped to. */
static int zero_mapped(struct ntfs_inode *ni, s64 vcn, s64 len)
{
	struct ntfs_volume *vol = ni->vol;
	s64 end = vcn + len, lcn, count;
	int err = 0;

	for (; vcn < end && !err; vcn += count) {
		lcn = ntfs_vfs_map_vcn(ni, vcn, end - vcn, &count);
		if (lcn >= 0)
			err = ntfs_dio_zero_range(VFS_I(ni),
						  ntfs_cluster_to_bytes(vol, lcn),
						  ntfs_cluster_to_bytes(vol, count));
		else if (lcn != LCN_HOLE && lcn != LCN_DELALLOC)
			err = -EIO;
	}
	return err;
}

/*
 * Make [vcn, vcn + len) of @ni a hole again and free its clusters. Where they
 * cannot be given back, they stay the file's, zeroed on the device, so that
 * nothing reads what they held.
 *
 * PORT: the steps of ntfs_non_resident_attr_punch_hole() (attrib.c, what
 * fallocate uses), which refuses an attribute inode, and whose closing
 * mark_mft_record_dirty(ni) would warn for one (__mark_mft_record_dirty()).
 * ntfs_attr_update_mapping_pairs() marks the records it rewrites itself, for
 * either kind of inode, so nothing else needs marking. Where the update
 * fails, upstream leaves the hole in the run list and the clusters allocated,
 * so the next update that succeeds leaks them; here they go back into the run
 * list.
 */
static int punch_clusters(struct ntfs_inode *ni, s64 vcn, s64 len)
{
	struct ntfs_volume *vol = ni->vol;
	struct runlist_element *rl, *punch_rl = NULL;
	size_t new_count;
	int nr, err, err2 = 0, zerr = 0;

	mutex_lock(&base_of(ni)->mrec_lock);
	down_write(&ni->runlist.lock);
	err = ntfs_attr_map_whole_runlist(ni);
	if (!err) {
		for (rl = ni->runlist.rl, nr = 0; rl && rl->length; rl++)
			nr++;
		rl = ntfs_rl_punch_hole(ni->runlist.rl, nr + 1, vcn, len,
					&punch_rl, &new_count);
		if (IS_ERR(rl)) {
			err = PTR_ERR(rl);
			punch_rl = NULL;
		} else {
			ni->runlist.rl = rl;
			ni->runlist.count = new_count;
			err = ntfs_attr_update_mapping_pairs_locked(ni, 0, ni);
		}
	}
	if (err && punch_rl) {
		/*
		 * The run list has the hole and the attribute record may have
		 * part of it: put the clusters back, and write the record
		 * again, so that it and $Bitmap agree. The punched runs end in
		 * LCN_ENOENT, which a merge takes for the end of the attribute.
		 */
		for (rl = punch_rl; rl->length; rl++)
			;
		rl->lcn = LCN_RL_NOT_MAPPED;
		rl = ntfs_runlists_merge(&ni->runlist, punch_rl, 0, &new_count);
		if (IS_ERR(rl)) {
			err2 = PTR_ERR(rl);
		} else {
			ni->runlist.rl = rl;
			ni->runlist.count = new_count;
			punch_rl = NULL;	/* the merge took it */
			err2 = ntfs_attr_update_mapping_pairs_locked(ni, 0, ni);
		}
	}
	up_write(&ni->runlist.lock);
	mutex_unlock(&base_of(ni)->mrec_lock);

	if (!err) {
		settle_edge_pages(VFS_I(ni)->i_mapping, ntfs_cluster_to_bytes(vol, vcn),
				  ntfs_cluster_to_bytes(vol, vcn + len));
		err = ntfs_cluster_free_from_rl(vol, punch_rl);
		kvfree(punch_rl);
		if (err)
			ntfs_error(vol->sb,
				   "Failed to free the clusters of a failed write to inode 0x%llx (%d).",
				   ni->mft_no, err);
		return err;
	}
	/* The page cache over the range is gone already (forget_range()). */
	if (punch_rl) {
		/* Out of the run list and still allocated: lost to the
		 * volume until chkdsk, but zeroed. */
		for (rl = punch_rl; rl->length && !zerr; rl++)
			if (rl->lcn >= 0)
				zerr = ntfs_dio_zero_range(VFS_I(ni),
						ntfs_cluster_to_bytes(vol, rl->lcn),
						ntfs_cluster_to_bytes(vol, rl->length));
		kvfree(punch_rl);
		ntfs_error(vol->sb,
			   "Failed to give back clusters 0x%llx-0x%llx of inode 0x%llx after a failed write (%d), or to keep them (%d): they are allocated to nothing%s.",
			   (unsigned long long)vcn, (unsigned long long)(vcn + len - 1),
			   ni->mft_no, err, err2, zerr ? ", and zeroing them failed" : "");
		return err;
	}
	zerr = zero_mapped(ni, vcn, len);
	if (!err2 && !zerr) {
		/* Consistent: a file with zeroes where it had a hole. */
		ntfs_warning(vol->sb,
			     "Could not give back clusters 0x%llx-0x%llx of inode 0x%llx after a failed write (%d): the file keeps them, zeroed.",
			     (unsigned long long)vcn, (unsigned long long)(vcn + len - 1),
			     ni->mft_no, err);
		return err;
	}
	ntfs_error(vol->sb,
		   "Failed to give back clusters 0x%llx-0x%llx of inode 0x%llx after a failed write (%d): the file keeps them (%d)%s.",
		   (unsigned long long)vcn, (unsigned long long)(vcn + len - 1),
		   ni->mft_no, err, err2, zerr ? ", and zeroing them failed" : ", zeroed");
	return err;
}

/*
 * release_holes - give back what alloc_range() mapped for a write that failed
 *
 * PORT: finding 29. Upstream does not map ahead of the data: its buffered
 * write allocates at writeback (delayed allocation), and its direct I/O maps
 * one extent per iomap_begin and submits that extent's data before it maps
 * the next. The port maps the whole range before it writes a byte, so a later
 * hole that cannot be filled (-ENOSPC), or a zeroing or data write that
 * fails, left the clusters already mapped in the holes holding whatever the
 * disk had there: below initialized_size, a remount read back a deleted
 * file's data where the file had holes. Upstream's write_iter undoes only the
 * sizes, as do_write() did, so its direct I/O leaves the extent in flight the
 * same way when its edge zeroing or its data fails (v7.1, from reading).
 */
static void release_holes(struct ntfs_inode *ni, const struct filled_holes *fh)
{
	struct ntfs_volume *vol = ni->vol;
	unsigned int i;

	for (i = 0; i < fh->nr; i++) {
		s64 start = fh->r[i].start, end = fh->r[i].end;

		if (end <= start)
			continue;
		forget_range(VFS_I(ni), ntfs_cluster_to_bytes(vol, start),
			     ntfs_cluster_to_bytes(vol, end));
		punch_clusters(ni, start, end - start);
	}
}

/*
 * This used to be a private copy of ntfs_attr_set_initialized_size(), because
 * the core one opened its search context on the inode it was given -- right
 * for the base inodes the kernel calls it with, a second and stale copy of the
 * base record for an attribute inode. The core function searches the base
 * record itself now (upstream finding 3), so this is just a call.
 */
static int set_initialized_size(struct ntfs_inode *ni, loff_t new_size)
{
	return ntfs_attr_set_initialized_size(ni, new_size);
}

static ssize_t resident_write(struct inode *vi, const void *buf, size_t count,
			      loff_t pos)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_attr_search_ctx *ctx;
	u32 attr_len;
	ssize_t ret;

	/* G44 (round 108): same base-record lock as resident_read. */
	mutex_lock(&base_of(ni)->mrec_lock);
	ctx = ntfs_attr_get_search_ctx(base_of(ni), NULL);
	if (!ctx) {
		ret = -ENOMEM;
		goto out;
	}
	ret = ntfs_attr_lookup(ni->type, ni->name, ni->name_len, CASE_SENSITIVE,
			       0, NULL, 0, ctx);
	if (ret) {
		if (ret == -ENOENT)
			ret = -EIO;
		goto put;
	}
	if (ctx->attr->non_resident) {
		ret = -EAGAIN;
		goto put;
	}
	attr_len = le32_to_cpu(ctx->attr->data.resident.value_length);
	if (pos + count > attr_len) {
		ret = -EIO;
		goto put;
	}
	/* G44 test hook (see vfs.h): the test rendezvous here,
	 * after the lookup and before the copy — a writer's unlink
	 * memmove must not interleave with the memcpy. */
	if (ntfs_test_lock_hook)
		ntfs_test_lock_hook("resident_write_direct");
	memcpy((u8 *)ctx->attr + le16_to_cpu(ctx->attr->data.resident.value_offset) + pos,
	       buf, count);
	mark_mft_record_dirty(ctx->ntfs_ino);
	ret = count;
put:
	ntfs_attr_put_search_ctx(ctx);
out:
	mutex_unlock(&base_of(ni)->mrec_lock);
	/* The cached view of the value (folio 0) is stale now. */
	if (ret > 0)
		invalidate_inode_pages2_range(vi->i_mapping, 0, 0);
	return ret;
}

/*
 * do_write - write [pos, pos + count) to the stream behind @vi
 *
 * Grows the attribute, allocates clusters under the range (the core's own
 * expansion leaves holes, and write_folio never allocates), zeroes the gap
 * up to the old initialized_size, writes (edges cached, whole pages direct)
 * and extends initialized_size. Works for file and attribute inodes.
 * Locking: caller holds vi's i_rwsem exclusive.
 */
static ssize_t do_write(struct inode *vi, const void *buf, size_t count, loff_t pos)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	struct filled_holes fh = { };
	struct ntfs_volume *vol = ni->vol;
	loff_t end = pos + count, old_data_size, old_init_size, init_size;
	unsigned long flags;
	ssize_t ret;
	int err;
	/* The compressed-write transaction, or NULL when this write
	 * is unjournaled (not compressed, resident at begin, no
	 * writer). Owned here from begin to the done block. */
	struct ntfs_journal_cwrite *cw = NULL;
	/* Round 204: whether this write opened a cwrite
	 * transaction. Read once after the begin: the abort and
	 * finish free the carrier, so cw itself dangles after
	 * them and must not be re-read at the done gate below. */
	bool cw_open = false;

	old_data_size = ni->data_size;
	old_init_size = ni->initialized_size;

	/*
	 * WOF detection (round 42): WOF files are read-only until the
	 * decompressor lands. A write here would corrupt the chunk
	 * table / compressed stream, so refuse it outright.
	 */
	if (NInoWofCompressed(ni))
		return -EOPNOTSUPP;

	if (NInoCompressed(ni)) {
		/*
		 * PORT: journal the compressed write (Phase 3).
		 * Begin before the expand: the expand itself grows
		 * the sizes and the run list the transaction
		 * describes, and the WAL gate must be up before it
		 * runs. A begin failure is not a write failure — the
		 * driver wrote compressed files unjournaled for
		 * years — so warn and proceed unjournaled with cw
		 * NULL, the xattr class's rule.
		 */
		err = ntfs_journal_cwrite_begin(vol, ni, &cw);
		if (err) {
			ntfs_warning(vol->sb,
				   "journal begin failed (%d); writing compressed file unjournaled.\n",
				   err);
			err = 0;
			cw = NULL;
		}
		cw_open = (cw != NULL);
		/*
		 * PORT: a fresh compressed file starts resident, and the
		 * compressed writer only runs on non-resident attributes.
		 * Growing it through the ordinary path instead wrote raw
		 * data into a compressed attribute's clusters: legal only
		 * when a whole compression block is allocated, so the last
		 * partial block came out as raw data in some clusters and
		 * holes in the rest -- a shape no reader can decode. The
		 * first read of that block failed with "Still have pages
		 * left", errors=remount-ro took the volume read-only, and
		 * after a remount the runlist did not map at all
		 * (finding 25, measured on the 200 KB write in
		 * test_create_in_compressed_directory).
		 *
		 * Grow it first: the expand converts the attribute (as
		 * compressed) when the write no longer fits resident, and
		 * is a no-op otherwise. A write that stays resident keeps
		 * the ordinary path below, which stores it raw in the MFT
		 * record -- the same as Windows does for small compressed
		 * files.
		 */
		if (end > ni->data_size) {
			mutex_lock(&base_of(ni)->mrec_lock);
			err = ntfs_attr_expand(ni, end, 0);
			mutex_unlock(&base_of(ni)->mrec_lock);
			if (err) {
				ret = err;
				goto done;
			}
		}
		if (NInoNonResident(ni)) {
			struct iov_iter from;

			iov_iter_init_src(&from, buf, count);
			ret = ntfs_compress_write(ni, pos, count, &from);
			goto done;
		}
		/* Stayed resident: no compressed write happened, so
		 * there is nothing to journal — drop the transaction
		 * (it began NULL for a resident file anyway). */
		ntfs_journal_cwrite_abort(cw);
		cw = NULL;
	}

	/* Grow the attribute (may turn a resident one non-resident). */
	if (end > ni->data_size) {
		mutex_lock(&base_of(ni)->mrec_lock);
		err = ntfs_attr_expand(ni, end, 0);
		mutex_unlock(&base_of(ni)->mrec_lock);
		if (err) {
			ret = err;
			goto done;
		}
	}

	if (!NInoNonResident(ni)) {
		ret = resident_write(vi, buf, count, pos);
		if (ret != -EAGAIN)
			goto done;
	}

	/* Non-resident: allocate, zero the gap up to pos, write, extend. */
	err = alloc_range(ni, pos, count, &fh);
	if (err) {
		ret = err;
		goto done;
	}
	read_lock_irqsave(&ni->size_lock, flags);
	init_size = ni->initialized_size;
	read_unlock_irqrestore(&ni->size_lock, flags);
	if (pos > init_size) {
		err = ntfs_vfs_zero_range(vi, init_size, pos - init_size);
		if (err) {
			ret = err;
			goto done;
		}
	}
	{
		loff_t head_end = min(end, (loff_t)round_up(pos, PAGE_SIZE));
		loff_t mid_end = max(head_end, (loff_t)round_down(end, PAGE_SIZE));
		const u8 *p = buf;

		err = cached_write(vi, p, pos, head_end - pos);
		if (err) {
			ret = err;
			goto done;
		}
		p += head_end - pos;
		if (mid_end > head_end) {
			cache_sync_range(vi, head_end, mid_end);
			err = ntfs_vfs_direct_write(vi, p, head_end, mid_end - head_end);
			if (err) {
				ret = err;
				goto done;
			}
			p += mid_end - head_end;
		}
		if (end > mid_end) {
			err = cached_write(vi, p, mid_end, end - mid_end);
			if (err) {
				ret = err;
				goto done;
			}
		}
	}
	if (end > init_size) {
		mutex_lock(&base_of(ni)->mrec_lock);
		err = set_initialized_size(ni, end);
		mutex_unlock(&base_of(ni)->mrec_lock);
		if (err) {
			ret = err;
			goto done;
		}
	}
	ret = count;
done:
	if (ret < 0) {
		/* A failed compressed write is not journaled: abort
		 * the transaction (it holds the lock and the gate)
		 * before the rollback below runs — the rollback
		 * restores the in-memory sizes the same way the
		 * driver always has, and the on-disk state after
		 * writeback is whatever it leaves, as before. Note
		 * ntfs_attr_truncate refuses compressed attributes
		 * (-EOPNOTSUPP), so a failed extending write keeps
		 * its new data_size; pre-existing, not this class. */
		if (cw)
			ntfs_journal_cwrite_abort(cw);
		/* Give back what went into holes (release_holes()), then undo
		 * a size change (upstream write_iter). */
		release_holes(ni, &fh);
		if (ni->initialized_size != old_init_size && NInoNonResident(ni)) {
			mutex_lock(&base_of(ni)->mrec_lock);
			set_initialized_size(ni, old_init_size);
			mutex_unlock(&base_of(ni)->mrec_lock);
		}
		if (ni->data_size != old_data_size) {
			/*
			 * PORT (upstream a4144ca, finding 43/26): the
			 * rollback changes the record, so it takes the
			 * record's lock; a thread asking for the file's
			 * details meanwhile saw it half changed and the
			 * volume went read-only.
			 */
			truncate_setsize(vi, old_data_size);
			mutex_lock(&base_of(ni)->mrec_lock);
			ntfs_attr_truncate(ni, old_data_size);
			mutex_unlock(&base_of(ni)->mrec_lock);
		}
	} else if (ret > 0) {
		inode_set_mtime_to_ts(vi, inode_set_ctime_current(vi));
		NInoSetFileNameDirty(ni);
		mark_inode_dirty(vi);
		if (cw) {
			/*
			 * Stage the write's net effect and commit — or
			 * abort when the stage failed or nothing was
			 * staged. The finish maps the record, so it runs
			 * under mrec_lock, the same order the xattr
			 * finish uses; it runs after the mtime bump so
			 * the $SI record carries the new times. A commit
			 * failure marks the volume and fails the call:
			 * the next mount's replay undoes the partial
			 * transaction and restores the old pairs, sizes
			 * and bitmap, so reporting the bytes written
			 * would be a lie.
			 */
			struct mft_record *mrec;

			mutex_lock(&ni->mrec_lock);
			mrec = map_mft_record(ni);
			if (IS_ERR(mrec)) {
				ntfs_journal_cwrite_abort(cw);
			} else {
				err = ntfs_journal_cwrite_finish(cw, ni, mrec);
				unmap_mft_record(ni);
				if (err) {
					NVolSetErrors(vol);
					ret = err;
				}
			}
			mutex_unlock(&ni->mrec_lock);
		}
	} else if (cw) {
		/* Nothing written: nothing to stage. */
		ntfs_journal_cwrite_abort(cw);
	}
	/* Round 204, abort-undo step 5 (cwrite carrier): one gate
	 * for all four abort sites (the failure abort + rollback
	 * above, the map-failure abort and the finish's internal
	 * abort in the success path, the nothing-written abort).
	 * The transaction is closed by now and no mrec_lock is
	 * held, so the WAL gate is down and the force-write lands.
	 * It fires only when a compensating transaction is
	 * recorded as awaiting forget — i.e. this op (or an
	 * earlier one, as a retry) aborted after allocating — and
	 * lands the rolled-back layout/records/bitmaps before the
	 * write returns, forgetting the transaction once they are
	 * durable. Best-effort and never fails the write; on a
	 * committed write with a stale id it is a harmless retry
	 * flush. The hook snapshots the crash window for the
	 * test (round 131's shape). */
	if (cw_open && ntfs_journal_comp_txns_pending(vol)) {
		if (ntfs_test_pre_force_write_hook)
			ntfs_test_pre_force_write_hook();
		ntfs_cwrite_force_write(vol, vi);
	}
	kfree(fh.r);
	return ret;
}

/*
/*
 * ntfs_glue_zero_hiberfil - discard the saved Windows hibernation image
 *
 * Windows' Fast Startup does not shut down: it saves the kernel session into
 * hiberfil.sys and resumes from it next boot, which includes its own cached
 * picture of this filesystem. Writing to the volume behind that would corrupt
 * it when Windows resumes, so a hibernated volume mounts read-only.
 *
 * Zeroing the header is exactly what Windows itself does once it has consumed
 * the image, and what super_glue.c's ntfs_glue_hibernated() looks for: the
 * saved session stops being resumable, Windows boots normally instead, and the
 * volume is safe to write. The filesystem is not touched -- only the header of
 * one file -- and unlike replaying a journal there is no inferred on-disk
 * layout involved. What it destroys is whatever the user had open in Windows.
 *
 * The header is zeroed with a raw device write, run by run through the
 * file's $DATA runs, and flushed -- while the volume is still read-only.
 * That ordering is the point: ntfs_glue_make_rw() touches the journal
 * first (the logfile writer rewrites the restart pages, or retires the
 * whole journal when it refuses a v2.0 log), so zeroing after it would
 * leave the journal retired on a volume Windows resumes onto. A raw
 * write needs no page cache and no read-write volume, and the flush
 * makes it durable before the caller clears the hibernation state: a
 * crash before the flush leaves the header intact and Windows resumes,
 * a torn 4 KiB write cannot keep both the "hibr" magic and its
 * checksum, so Windows boots instead. Design in
 * docs/DISCARD-SAFE-DESIGN.md (sweep B5).
 *
 * The file must be non-resident with every cluster of [0, 4096)
 * allocated: resident, compressed, sparse, encrypted or WOF data, a
 * hole, or a run that fails to resolve all refuse the discard (fail
 * closed, stay read-only, journal untouched). The write deliberately
 * skips the $MFT/$SI bookkeeping a VFS write would do -- the file's
 * metadata is irrelevant once its header is gone, and touching it
 * would itself be a write the discard does not need. Cached pages of
 * hiberfil.sys are invalidated after the write: the hibernation check
 * read page 0 into the cache, and a later reader must see zeros, not
 * the stale header.
 *
 * Returns 0 on success or a negative errno; on failure the caller
 * keeps the volume read-only and hibernated. A missing hiberfil.sys
 * returns 0: there is no image left to discard.
 */
int ntfs_glue_zero_hiberfil(struct ntfs_volume *vol)
{
	struct super_block *sb = vol->sb;
	struct ntfs_bdev *dev;
	struct inode *vi;
	struct ntfs_inode *ni;
	u64 size, off;
	u8 *zeros;
	int err = 0;

	if (!vol || !vol->root_ino || !sb || !sb->s_bdev)
		return -EINVAL;
	dev = sb->s_bdev;
	if (dev->read_only)
		return -EROFS;
	if (!dev->ops || !dev->ops->pwrite || !dev->ops->flush)
		return -ENODEV;
	inode_lock_shared(vol->root_ino);
	vi = ntfs_vfs_lookup(vol->root_ino, "hiberfil.sys", 12);
	inode_unlock_shared(vol->root_ino);
	if (IS_ERR(vi))
		return PTR_ERR(vi) == -ENOENT ? 0 : PTR_ERR(vi);
	ni = NTFS_I(vi);
	if (!NInoNonResident(ni) || NInoCompressed(ni) || NInoWofCompressed(ni) ||
	    NInoEncrypted(ni) || NInoSparse(ni)) {
		err = -EOPNOTSUPP;
		goto out;
	}
	if (ni->data_size <= 0) {
		err = -EIO;
		goto out;
	}
	size = (u64)ni->data_size < NTFS_HIBERFIL_HEADER_SIZE ?
		(u64)ni->data_size : NTFS_HIBERFIL_HEADER_SIZE;
	zeros = kzalloc(NTFS_HIBERFIL_HEADER_SIZE, GFP_KERNEL);
	if (!zeros) {
		err = -ENOMEM;
		goto out;
	}
	for (off = 0; off < size && !err; ) {
		s64 vcn = (s64)ntfs_bytes_to_cluster(vol, off), lcn, count = 0;
		u64 run_end, chunk;
		ssize_t n;

		lcn = ntfs_vfs_map_vcn(ni, vcn,
			(s64)((size - off + vol->cluster_size - 1) >> vol->cluster_size_bits),
			&count);
		if (lcn < 0) {
			ntfs_error(vol->sb,
				   "Failed to map vcn %lld of hiberfil.sys (lcn %lld). Run chkdsk.",
				   (long long)vcn, (long long)lcn);
			err = lcn == LCN_ENOMEM ? -ENOMEM : -EIO;
			break;
		}
		run_end = (u64)(vcn + count) << vol->cluster_size_bits;
		chunk = run_end - off;
		if (chunk > size - off)
			chunk = size - off;
		n = dev->ops->pwrite(dev, zeros, (size_t)chunk,
			(u64)lcn * vol->cluster_size + (off & (vol->cluster_size - 1)));
		if (n < 0)
			err = (int)n;
		else if ((u64)n != chunk)
			err = -EIO;
		else
			off += chunk;
	}
	kfree(zeros);
	if (!err)
		err = dev->ops->flush(dev);
	/* Drop the page the hibernation check read, so a later reader sees
	 * the zeros. The pages are clean (read-only so far); on failure the
	 * volume stays read-only and hibernated either way. */
	truncate_inode_pages(vi->i_mapping, 0);
out:
	iput(vi);
	return err;
}

ssize_t ntfs_write(ntfs_inode_t *h, const void *buf, size_t count, uint64_t offset)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h);
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_volume *vol = ni->vol;
	ssize_t ret;

	if (!h || (!buf && count))
		return -EINVAL;
	if (S_ISDIR(vi->i_mode))
		return -EISDIR;
	if (S_ISLNK(vi->i_mode))
		return -EINVAL;
	if (NVolShutdown(vol))
		return -EIO;
	if (IS_RDONLY(vi))
		return -EROFS;
	if (IS_IMMUTABLE(vi))	/* PORT-EXTRA: see ntfs_setattr() */
		return -EPERM;
	if (NInoEncrypted(ni))
		return -EOPNOTSUPP;
	if (!count)
		return 0;
	if (offset + count > (u64)vi->i_sb->s_maxbytes)
		return -EFBIG;

	inode_lock(vi);
	if (!(vol->vol_flags & VOLUME_IS_DIRTY))
		ntfs_set_volume_flags(vol, VOLUME_IS_DIRTY);
	ret = do_write(vi, buf, count, offset);
	inode_unlock(vi);
	return ret;
}

int ntfs_truncate(ntfs_inode_t *h, uint64_t size)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct ntfs_attr a = { .size = size };

	return ntfs_setattr(h, &a, NTFS_SETATTR_SIZE);
}

int ntfs_fallocate(ntfs_inode_t *h, uint64_t offset, uint64_t len, bool keep_size)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h);
	int err;

	if (!h)
		return -EINVAL;
	if (IS_IMMUTABLE(vi))	/* PORT-EXTRA: see ntfs_setattr() */
		return -EPERM;
	/* No symlink guard here: ntfs_vfs_fallocate() already refuses anything
	 * that is not S_ISREG with -EINVAL, which covers it. */
	if (!len)
		return 0;
	if (offset + len > (u64)vi->i_sb->s_maxbytes)
		return -EFBIG;
	inode_lock(vi);
	err = ntfs_vfs_fallocate(vi, keep_size ? FALLOC_FL_KEEP_SIZE : 0,
				 offset, len);
	inode_unlock(vi);
	return err;
}

int ntfs_fsync(ntfs_inode_t *h, bool datasync)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h);
	int err;

	if (!h)
		return -EINVAL;
	if (IS_RDONLY(vi))
		return 0;
	/* ntfs_dir_fsync() takes this lock itself (upstream aecf017,
	 * finding 52). Taking it twice does not hang everywhere, but
	 * the second release lets go of somebody else's. */
	if (S_ISDIR(vi->i_mode))
		return ntfs_vfs_fsync(vi, datasync);
	inode_lock(vi);
	err = ntfs_vfs_fsync(vi, datasync);
	inode_unlock(vi);
	return err;
}

int ntfs_seek_data_hole(ntfs_inode_t *h, uint64_t offset, bool want_hole,
			uint64_t *result)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h);
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_volume *vol = ni->vol;
	loff_t i_size, pos = offset;
	int err = 0;

	if (!h || !result)
		return -EINVAL;
	inode_lock_shared(vi);
	i_size = i_size_read(vi);
	if (pos >= i_size) {
		err = -ENXIO;
		goto out;
	}
	if (!NInoNonResident(ni) || NInoCompressed(ni)) {
		/* All data, then the hole at EOF. */
		*result = want_hole ? i_size : pos;
		goto out;
	}
	while (pos < i_size) {
		s64 vcn = ntfs_bytes_to_cluster(vol, pos), lcn;
		struct runlist_element *rl;
		s64 run_end;

		down_read(&ni->runlist.lock);
		lcn = ntfs_attr_vcn_to_lcn_nolock(ni, vcn, false);
		run_end = vcn + 1;
		if (lcn >= LCN_HOLE) {
			rl = __ntfs_attr_find_vcn_nolock(&ni->runlist, vcn);
			if (!IS_ERR(rl))
				run_end = rl->vcn + rl->length;
		}
		up_read(&ni->runlist.lock);
		if (lcn < LCN_HOLE && lcn != LCN_ENOENT) {
			err = -EIO;
			goto out;
		}
		if ((lcn >= 0 || lcn == LCN_DELALLOC) != want_hole) {
			*result = pos;
			goto out;
		}
		if (lcn == LCN_ENOENT)
			break;
		pos = ntfs_cluster_to_bytes(vol, run_end);
	}
	if (want_hole)
		*result = i_size;
	else
		err = -ENXIO;
out:
	inode_unlock_shared(vi);
	return err;
}

/* ---- extended attributes: alternate data streams --------------------- */

static int xattr_uname(struct ntfs_volume *vol, const char *name, __le16 **uname)
{
	size_t len;

	if (!name)
		return -EINVAL;
	len = strlen(name);
	if (!len)
		return -EINVAL;
	if (len > NTFS_MAX_NAME_BYTES)
		return -ENAMETOOLONG;
	return ntfs_nlstoucs(vol, name, (int)len, uname, NTFS_MAX_NAME_LEN);
}

/*
 * Remove the stream behind @avi. Locking: caller holds the base
 * inode's i_rwsem. Round 297 (finding 42): shared by ntfs_removexattr
 * and by ntfs_setxattr's failed-create cleanup, so a set that could
 * not write its value leaves no empty stream behind.
 */
static int remove_stream(struct ntfs_inode *ni, struct inode *avi)
{
	int err;

	truncate_inode_pages(avi->i_mapping, 0);
	mutex_lock(&ni->mrec_lock);
	err = ntfs_attr_rm(NTFS_I(avi));
	mutex_unlock(&ni->mrec_lock);
	/* The attribute inode must not be found again. */
	remove_inode_hash(avi);
	/* ntfs_attr_rm() returns ntfs_cluster_free()'s positive count for a
	 * non-resident stream; only a negative value is an error. */
	return err < 0 ? err : 0;
}

int ntfs_getxattr(ntfs_inode_t *h, const char *name, void *buf, size_t size,
		  size_t *len_out)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h), *avi;
	struct ntfs_volume *vol = NTFS_I(vi)->vol;
	__le16 *uname;
	int ulen, err = 0;
	s64 n;

	if (!h || !len_out)
		return -EINVAL;
	*len_out = 0;
	ulen = xattr_uname(vol, name, &uname);
	if (ulen < 0)
		return ulen;
	inode_lock_shared(vi);
	avi = ntfs_attr_iget(vi, AT_DATA, uname, ulen);
	if (IS_ERR(avi)) {
		err = PTR_ERR(avi) == -ENOENT ? -ENOATTR : PTR_ERR(avi);
		goto out;
	}
	*len_out = i_size_read(avi);
	if (buf) {
		if (size < *len_out) {
			err = -ERANGE;
		} else if (*len_out) {
			inode_lock_shared(avi);
			n = do_read(avi, buf, *len_out, 0);
			inode_unlock_shared(avi);
			if (n < 0)
				err = (int)n;
			else if (n != (s64)*len_out)
				err = -EIO;
		}
	}
	iput(avi);
out:
	inode_unlock_shared(vi);
	kmem_cache_free(ntfs_name_cache, uname);
	return err;
}

/*
 * Count the file's distinct extent records (round 107, G42):
 * distinct non-base mft_reference values in ni->attr_list. Read
 * under the inode lock with the record stable; a malformed list
 * stops the count where it stands (the count is only a
 * force-write trigger, so an undercount is a missed write, never
 * a wrong one — the staging, not this count, is the journaling).
 * Non-static (round 194): the EA class in core/ntfs/ea.c uses
 * the same trigger for its op-end force-write.
 */
int ntfs_count_extents(struct ntfs_inode *ni)
{
	u64 seen[8];
	int n = 0;
	size_t off = 0;

	if (!ni->attr_list)
		return 0;
	while (off + 26 <= ni->attr_list_size) {
		const struct attr_list_entry *e =
			(const struct attr_list_entry *)(ni->attr_list + off);
		u16 elen = le16_to_cpu(e->length);
		u64 mref;
		int j;

		if (elen < 26)
			break;
		mref = le64_to_cpu(e->mft_reference);
		if (MREF(mref) != ni->mft_no) {
			for (j = 0; j < n && j < 8; j++)
				if (seen[j] == mref)
					break;
			if (j == n) {
				if (n < 8)
					seen[n] = mref;
				n++;
			}
		}
		off += elen;
	}
	return n;
}

/*
 * Force an $MFT extension the op just allocated to disk (round
 * 107, G42): the round-76 §7 record force-write, for the xattr
 * class — and, since round 194, for the EA class too (the EA
 * handler in core/ntfs/ea.c calls it after its own $EA value
 * flush). Runs after the transaction closed and the locks are
 * down, so the $MFT layout and the file's records flush
 * synchronously: $MFT's $ATTRIBUTE_LIST and $DATA/$BITMAP first
 * (the new record's $MFT slot), then the file's records (base +
 * all extents, __ntfs_write_inode writes every attached record),
 * then the $MFT:$BITMAP bits, then the block device. Best-effort:
 * a failure marks vol->mft_ext_unjournaled so the next journaled
 * begin retries the $MFT sync, and the records stay dirty for
 * later writeback. Harmless on the committed path (replay skips
 * the staged records via MR_LSN); it is the only durability for
 * the aborted and unjournaled cases, where the extension exists
 * in memory only. The caller holds no lock and no transaction is
 * open (the WAL gate is down). Non-static (round 194): the EA
 * class shares this helper.
 */
/* Round 131, G73 test hook. When set, called in ntfs_setxattr
 * after the commit and before the op-end force-write, exactly
 * when the op grew the extent count — i.e. at the $MFT-extension
 * op. The G73 test installs a callback that snapshots the image
 * file, capturing the crash window (log committed, base record
 * unflushed) so the stale-record replay can be verified. NULL by
 * default: no behaviour change when unset. Defined in api.c. */
void (*ntfs_test_pre_force_write_hook)(void) = NULL;

/* Round 201 test hook: when set, ntfs_setxattr_force_write_extent
 * fails closed right after the $MFT layout sync — modelling a
 * file-record write failure (list-pages flush / __ntfs_write_inode)
 * with the layout already durable. The flag is set for the next
 * begin to retry and the forget is skipped. 0 by default: no
 * behaviour change when unset. Defined in api.c. */
int ntfs_test_fail_force_write_records = 0;

/* Round 289 test hook: when set, ntfs_create_force_write fails
 * closed after the file record and the parent's $INDEX_ALLOCATION
 * pages are durable but BEFORE the $MFT layout sync (step 3) —
 * modelling a layout-sync failure with the record already landed.
 * The flag stays set, so the next journaled create's begin-sync
 * is the only mechanism that can land the layout and both
 * bitmaps; the G197 pin uses it to isolate the begin-sync flush
 * from the op-end force-write (round-206 follow-up (b)). 0 by
 * default: no behaviour change when unset. Defined in api.c. */
int ntfs_test_fail_create_force_write_layout = 0;

/*
 * Round 307 test hook: take the volume read-only through the
 * genuine error path (ntfs_handle_error), as an ntfs_error()
 * would. The G45 pin's construction used to reach that state
 * through the reparent -ENOSPC itself; round 307 made that a
 * clean failure, so the pin now forces the error state
 * directly and keeps asserting what G45 fixed: the log stays
 * dirty across the unmount and replay recovers the delete.
 */
void ntfs_test_force_handle_error(ntfs_volume_t *handle)
{
	ntfs_handle_error(handle->sb);
}

int ntfs_setxattr_force_write_extent(struct ntfs_volume *vol,
				    struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	int err = 0;

	ntfs_journal_sync_mft_list_layout(vol);
	if (ntfs_test_fail_force_write_records) {
		vol->mft_ext_unjournaled = true;
		return -EIO;
	}
	/* Round 107, G42 (D7 order): the file's $ATTRIBUTE_LIST
	 * data pages first — a non-resident list's value lives in
	 * clusters the record does not carry, and writing the
	 * record first would leave it pointing at stale clusters
	 * (measured: load_attribute_list() corrupt, inode EIO).
	 * A resident list has no data pages (no-op). If the list
	 * exists but its inode cannot be opened or its pages
	 * cannot be flushed, fail closed: skip the record write
	 * entirely (the extension stays in memory, the
	 * pre-extension on-disk state) and let the next begin
	 * retry the sync. */
	if (ni->attr_list) {
		struct inode *attr_vi;

		attr_vi = ntfs_attr_iget(vi, AT_ATTRIBUTE_LIST, NULL, 0);
		if (IS_ERR(attr_vi)) {
			vol->mft_ext_unjournaled = true;
			return PTR_ERR(attr_vi);
		}
		err = filemap_write_and_wait(attr_vi->i_mapping);
		iput(attr_vi);
		if (err) {
			vol->mft_ext_unjournaled = true;
			return err;
		}
	}
	err = __ntfs_write_inode(vi, 1, false);
	if (!err)
		err = write_inode_now(vol->mftbmp_ino, 1);
	/* Round 107, G42: the volume $Bitmap too. A moved
	 * attribute that became non-resident in the extension
	 * (the $SD's cluster) holds a cluster whose bit the
	 * force-write must land — the record is already on disk
	 * pointing at it, and the log's SetBits only reaches it
	 * on replay. Measured: without this the pre-replay crash
	 * image failed ntfsck (cluster 2624 set in the live
	 * bitmap, clear on disk). The lcnbmp_lock is the file.c
	 * shape for flushing the volume bitmap. */
	if (!err) {
		down_write(&vol->lcnbmp_lock);
		err = write_inode_now(vol->lcnbmp_ino, 1);
		up_write(&vol->lcnbmp_lock);
	}
	if (!err)
		sync_blockdev(vol->sb->s_bdev);
	if (err)
		vol->mft_ext_unjournaled = true;
	if (!err)
		/* Round 200: the layout and both bitmap flushes are
		 * durable now (design §3.5), so forget any
		 * compensating transactions recorded at abort — the
		 * next replay must not undo allocations this write
		 * just landed. Best-effort: a forget failure leaves
		 * the id recorded for the next forget site
		 * (ntfs_sync_fs) to retry. */
		ntfs_journal_forget_comp_txns(vol);
	/* Round 282: report whether the records landed, so the EA
	 * handler's land-or-fail retry can tell. Existing callers
	 * ignore the result (best-effort, as before). */
	return err;
}

static int ntfs_rename_flush_index_alloc(struct inode *dir_vi);

/*
 * Flush one parent directory's $FILE_NAME for a cwrite force-write
 * (round 204): the fsync shape (file.c), under the file's mrec_lock
 * (the caller holds no mrec_lock at the op-end force-write site).
 * A directory with no $INDEX_ALLOCATION returns an error from
 * ntfs_index_iget and is skipped cleanly — most files live in a
 * directory whose entry sits in $INDEX_ROOT. Best-effort: a failure
 * is reported, never fatal.
 */
static int ntfs_cwrite_flush_parent(struct inode *parent_vi)
{
	int err = 0;

	err = ntfs_rename_flush_index_alloc(parent_vi);
	if (!err)
		err = write_inode_now(parent_vi, 1);
	return err;
}

/*
 * Flush every parent directory's $FILE_NAME for a cwrite
 * force-write (round 204): the fsync walk (file.c) over the file's
 * $FILE_NAME attributes, opening each parent by its mft number and
 * flushing its $INDEX_ALLOCATION pages plus its record. Returns 0
 * or the first error; a parent that cannot be opened is skipped,
 * as in fsync.
 *
 * Why this exists: __ntfs_write_inode syncs the filename in memory
 * (the parent's index entry gets the file's new sizes) and
 * sync-writes $INDEX_ALLOCATION blocks when no transaction is open
 * — but an entry in the parent's $INDEX_ROOT only marks the
 * parent's record dirty, and nothing flushes it. The force-write
 * lands the file's record with its new sizes, so the parent's dup
 * must land with it: without this, ntfsck flags the landed state
 * "Allocated size is different with IDX/$FN(524288),
 * MFT/$DATA(786432)" (measured on the round-204 fixture, where
 * f.txt is the only file in sub/ and its entry sits in sub's
 * $INDEX_ROOT). A failure is recorded by the caller but does not
 * stop the bitmap flushes and the forget: the file record is
 * already on disk by then, so failing closed would leave the
 * record pointing at bits the next replay's undo clears — two
 * inconsistencies instead of one repairable size mismatch.
 */
static int ntfs_cwrite_flush_parents(struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_attr_search_ctx *ctx;
	int err = 0, ret = 0;

	ctx = ntfs_attr_get_search_ctx(ni, NULL);
	if (!ctx)
		return -ENOMEM;
	mutex_lock_nested(&ni->mrec_lock, NTFS_INODE_MUTEX_NORMAL);
	while (!(err = ntfs_attr_lookup(AT_UNUSED, NULL, 0, 0, 0, NULL, 0,
					 ctx))) {
		if (ctx->attr->type == AT_FILE_NAME) {
			struct file_name_attr *fn =
				(struct file_name_attr *)((u8 *)ctx->attr +
				le16_to_cpu(ctx->attr->data.resident.value_offset));
			struct inode *parent_vi;

			parent_vi = ntfs_iget(vi->i_sb,
					       MREF_LE(fn->parent_directory));
			if (IS_ERR(parent_vi))
				continue;
			if (ntfs_cwrite_flush_parent(parent_vi) != 0 &&
			    ret == 0)
				ret = -EIO;
			iput(parent_vi);
		}
	}
	mutex_unlock(&ni->mrec_lock);
	ntfs_attr_put_search_ctx(ctx);
	return ret;
}

/*
 * Force a compressed write's allocations to disk (round 204,
 * abort-undo step 5): the cwrite analogue of
 * ntfs_setxattr_force_write_extent. The carrier appends a
 * compensating transaction at abort, and the allocations it covers
 * — the data clusters the write allocated and an $MFT extent
 * record for a spilled $DATA — are live-only until this write
 * lands them and forgets the transaction, before the write returns
 * and userspace can close/fsync.
 *
 * Order: $MFT's layout (which forgets the compensating transaction
 * once layout + bitmaps are durable, round 201), then the file's
 * records (a non-resident $ATTRIBUTE_LIST's data pages first, the
 * D7 order, as in ntfs_setxattr_force_write_extent), then the
 * parent directories' $FILE_NAME dups (their new sizes must land
 * with the file's record — see ntfs_cwrite_flush_parents), then
 * both bitmaps, the block device, and a retry forget. The test hook
 * models a record-write failure with the layout already durable.
 * No data-page flush: the compressed clusters were written by
 * direct pwrite during the op (ntfs_compress_write), and the
 * layout sync's sync_blockdev orders those pwrites before the
 * record lands. Best-effort throughout: a failure sets
 * mft_ext_unjournaled and never fails the write itself.
 */
void ntfs_cwrite_force_write(struct ntfs_volume *vol, struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	int err = 0;

	ntfs_journal_sync_mft_list_layout(vol);
	if (ntfs_test_fail_force_write_records) {
		vol->mft_ext_unjournaled = true;
		return;
	}
	/* Round 107, G42 (D7 order): the file's $ATTRIBUTE_LIST
	 * data pages first — a non-resident list's value lives in
	 * clusters the record does not carry, and writing the
	 * record first would leave it pointing at stale clusters.
	 * A resident list has no data pages (no-op). If the list
	 * exists but its inode cannot be opened or its pages
	 * cannot be flushed, fail closed: skip the record write
	 * entirely and let the next begin retry the sync. */
	if (ni->attr_list) {
		struct inode *attr_vi;

		attr_vi = ntfs_attr_iget(vi, AT_ATTRIBUTE_LIST, NULL, 0);
		if (IS_ERR(attr_vi)) {
			vol->mft_ext_unjournaled = true;
			return;
		}
		err = filemap_write_and_wait(attr_vi->i_mapping);
		iput(attr_vi);
		if (err) {
			vol->mft_ext_unjournaled = true;
			return;
		}
	}
	err = __ntfs_write_inode(vi, 1, false);
	/* Round 204: land the parent directories' $FILE_NAME dups with
	 * the file's new sizes (their $INDEX_ROOT entry would otherwise
	 * stay stale on disk even though the file's record landed).
	 * A failure here is recorded but does not stop the bitmap
	 * flushes and the forget — see ntfs_cwrite_flush_parents. */
	if (!err && ntfs_cwrite_flush_parents(vi) != 0)
		vol->mft_ext_unjournaled = true;
	if (!err)
		err = write_inode_now(vol->mftbmp_ino, 1);
	if (!err) {
		down_write(&vol->lcnbmp_lock);
		err = write_inode_now(vol->lcnbmp_ino, 1);
		up_write(&vol->lcnbmp_lock);
	}
	if (!err)
		sync_blockdev(vol->sb->s_bdev);
	if (err)
		vol->mft_ext_unjournaled = true;
	if (!err)
		/* Round 200: the layout and both bitmap flushes are
		 * durable now (design §3.5), so forget any
		 * compensating transactions recorded at abort — the
		 * next replay must not undo allocations this write
		 * just landed. Best-effort: a forget failure leaves
		 * the id recorded for the next forget site
		 * (ntfs_sync_fs) to retry. */
		ntfs_journal_forget_comp_txns(vol);
}

/*
 * Round 205, abort-undo step 5 (truncate+setattr carriers): the
 * setattr analogue of ntfs_cwrite_force_write. A truncate-extend
 * that spills $DATA to an extent record and then aborts at the
 * $MFT growth check leaves the extension in memory only; the
 * op-end force-write lands it — the $MFT layout first (which
 * forgets at its end, round 201), then the file's non-resident
 * $ATTRIBUTE_LIST pages (D7 order, as in
 * ntfs_setxattr_force_write_extent), then the file's record, then
 * every parent directory's $FILE_NAME duplicate (round 204: a
 * size-changing carrier must land the parent dup with the file's
 * new sizes — __ntfs_write_inode syncs the filename in memory
 * but an $INDEX_ROOT entry only marks the parent record dirty,
 * and nothing flushes it), then $MFT:$BITMAP, the volume $Bitmap
 * under lcnbmp_lock, sync_blockdev, retry forget. No data-page
 * flush: a truncate extends by holes or by allocated-but-unwritten
 * clusters (sparse disabled), and the layout sync's sync_blockdev
 * orders the extend's own writes before the record lands.
 * Best-effort, never fails the setattr. The caller holds no lock
 * and no transaction is open (the gate runs after inode_unlock).
 */
void ntfs_setattr_force_write(struct ntfs_volume *vol, struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	int err = 0;

	ntfs_journal_sync_mft_list_layout(vol);
	if (ntfs_test_fail_force_write_records) {
		vol->mft_ext_unjournaled = true;
		return;
	}
	if (ni->attr_list) {
		struct inode *attr_vi;

		attr_vi = ntfs_attr_iget(vi, AT_ATTRIBUTE_LIST, NULL, 0);
		if (IS_ERR(attr_vi)) {
			vol->mft_ext_unjournaled = true;
			return;
		}
		err = filemap_write_and_wait(attr_vi->i_mapping);
		iput(attr_vi);
		if (err) {
			vol->mft_ext_unjournaled = true;
			return;
		}
	}
	err = __ntfs_write_inode(vi, 1, false);
	/* Round 204: land the parent directories' $FILE_NAME dups with
	 * the file's new sizes (their $INDEX_ROOT entry would otherwise
	 * stay stale on disk even though the file's record landed).
	 * A failure here is recorded but does not stop the bitmap
	 * flushes and the forget — see ntfs_cwrite_flush_parents. */
	if (!err && ntfs_cwrite_flush_parents(vi) != 0)
		vol->mft_ext_unjournaled = true;
	if (!err)
		err = write_inode_now(vol->mftbmp_ino, 1);
	if (!err) {
		down_write(&vol->lcnbmp_lock);
		err = write_inode_now(vol->lcnbmp_ino, 1);
		up_write(&vol->lcnbmp_lock);
	}
	if (!err)
		sync_blockdev(vol->sb->s_bdev);
	if (err)
		vol->mft_ext_unjournaled = true;
	if (!err)
		/* Round 200: the layout and both bitmap flushes are
		 * durable now (design §3.5), so forget any
		 * compensating transactions recorded at abort — the
		 * next replay must not undo allocations this write
		 * just landed. Best-effort: a forget failure leaves
		 * the id recorded for the next forget site
		 * (ntfs_sync_fs) to retry. */
		ntfs_journal_forget_comp_txns(vol);
}

/*
 * Flush one rename participant's $I30 $INDEX_ALLOCATION pages (round
 * 203): the fsync shape (file.c), under the directory's mrec_lock
 * (the caller holds no mrec_lock at the op-end force-write site).
 * A directory with no $INDEX_ALLOCATION returns an error from
 * ntfs_index_iget and is skipped cleanly — most renames do not
 * split. Best-effort: a failure is reported, never fatal.
 */
static int ntfs_rename_flush_index_alloc(struct inode *dir_vi)
{
	struct inode *ia_vi;
	int err = 0;

	mutex_lock_nested(&NTFS_I(dir_vi)->mrec_lock,
			  NTFS_INODE_MUTEX_NORMAL);
	ia_vi = ntfs_index_iget(dir_vi, I30, 4);
	mutex_unlock(&NTFS_I(dir_vi)->mrec_lock);
	if (IS_ERR(ia_vi))
		return 0;
	err = write_inode_now(ia_vi, 1);
	iput(ia_vi);
	return err;
}

/*
 * Flush one directory's $I30 $BITMAP data pages (round 294): when
 * the bitmap is non-resident, its bits live in a data cluster that
 * neither the $INDEX_ALLOCATION flush nor the directory record
 * write lands — a split that aborted staging (e.g. the G40b
 * last-segment split with the first segment in an extent record)
 * left the new block's bit clear on disk after the force-write,
 * and a crash before the background writer's next tick replayed
 * to a directory ntfsck flags ("Subnode of inode is not set on
 * $BITMAP"). A resident bitmap rides in the directory's records
 * and needs no data flush; a directory with no $BITMAP is skipped
 * cleanly. Called after the directory record lands, so the bit
 * never reaches disk ahead of the root entry that references the
 * block. Best-effort: a failure is reported, never fatal.
 */
static int ntfs_flush_index_bitmap(struct inode *dir_vi)
{
	struct inode *bmp_vi;
	int err;

	bmp_vi = ntfs_attr_iget(dir_vi, AT_BITMAP, I30, 4);
	if (IS_ERR(bmp_vi))
		return 0;
	err = filemap_write_and_wait(bmp_vi->i_mapping);
	iput(bmp_vi);
	return err;
}

/*
 * Flush one rename participant's records (round 203): a non-resident
 * $ATTRIBUTE_LIST's data pages first (the D7 order, as in
 * ntfs_setxattr_force_write_extent), then the records themselves
 * (__ntfs_write_inode writes extents before base, round 194). The
 * caller holds no mrec_lock and no transaction is open, so the WAL
 * gate is down and the write lands. Best-effort: a failure is
 * reported, never fatal.
 */
static int ntfs_rename_write_inode(struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	int err = 0;

	if (ni->attr_list) {
		struct inode *attr_vi;

		attr_vi = ntfs_attr_iget(vi, AT_ATTRIBUTE_LIST, NULL, 0);
		if (IS_ERR(attr_vi))
			return PTR_ERR(attr_vi);
		err = filemap_write_and_wait(attr_vi->i_mapping);
		iput(attr_vi);
		if (err)
			return err;
	}
	return __ntfs_write_inode(vi, 1, false);
}

/*
 * Force a rename's allocations to disk (round 203, abort-undo step 5):
 * the rename analogue of ntfs_setxattr_force_write_extent. The
 * carrier appends a compensating transaction at abort, and the
 * allocations it covers — an $INDEX_ALLOCATION block on an index
 * split, an $MFT extent record for a new $FILE_NAME — are live-only
 * until this write lands them and forgets the transaction, before
 * the rename returns and userspace can close/fsync.
 *
 * Order: both directories' $INDEX_ALLOCATION pages first (a record
 * landing before its index-block content would leave the directory
 * pointing at a stale block; content-first leaves at worst an
 * allocated-but-unreferenced block), then $MFT's layout (which
 * forgets the compensating transaction once layout + bitmaps are
 * durable, round 201), then the participants' records, then both
 * bitmaps, the block device, and a retry forget. The test hook
 * models a record-write failure with the layout already durable.
 * Best-effort throughout: a failure sets mft_ext_unjournaled and
 * never fails the rename itself.
 */
void ntfs_rename_force_write(struct ntfs_volume *vol,
			     struct inode *moved_vi,
			     struct inode *old_dir_vi,
			     struct inode *new_dir_vi,
			     struct inode *target_vi)
{
	struct inode *targets[4];
	int i, err = 0;

	/* The $INDEX_ALLOCATION pages first (see the header). The
	 * source directory may have lost an entry or merged/freed
	 * blocks, the target directory may have split or gained one;
	 * a directory that never had $IA is skipped cleanly. */
	if (old_dir_vi)
		err = ntfs_rename_flush_index_alloc(old_dir_vi);
	if (!err && new_dir_vi && new_dir_vi != old_dir_vi)
		err = ntfs_rename_flush_index_alloc(new_dir_vi);
	if (err)
		goto fail;
	ntfs_journal_sync_mft_list_layout(vol);
	if (ntfs_test_fail_force_write_records) {
		vol->mft_ext_unjournaled = true;
		return;
	}
	/* The participants' records: moved file, both directories, and
	 * the replaced target when there is one. A directory twice (a
	 * same-directory rename) is written once. */
	targets[0] = moved_vi;
	targets[1] = old_dir_vi;
	targets[2] = new_dir_vi;
	targets[3] = target_vi;
	for (i = 0; i < 4 && !err; i++) {
		struct inode *vi = targets[i];
		int j;

		if (!vi)
			continue;
		for (j = 0; j < i; j++) {
			if (targets[j] == vi)
				break;
		}
		if (j < i)
			continue;
		err = ntfs_rename_write_inode(vi);
	}
	if (err)
		goto fail;
	/* Round 294: the directories' $I30 $BITMAP data pages,
	 * after their records land (see ntfs_flush_index_bitmap). */
	if (old_dir_vi)
		err = ntfs_flush_index_bitmap(old_dir_vi);
	if (!err && new_dir_vi && new_dir_vi != old_dir_vi)
		err = ntfs_flush_index_bitmap(new_dir_vi);
	if (err)
		goto fail;
	err = write_inode_now(vol->mftbmp_ino, 1);
	if (!err) {
		down_write(&vol->lcnbmp_lock);
		err = write_inode_now(vol->lcnbmp_ino, 1);
		up_write(&vol->lcnbmp_lock);
	}
	if (!err)
		sync_blockdev(vol->sb->s_bdev);
	if (err)
		goto fail;
	/* Round 200: the layout and both bitmap flushes are durable
	 * now (design §3.5), so forget any compensating transactions
	 * recorded at abort — the next replay must not undo allocations
	 * this write just landed. Best-effort: a forget failure leaves
	 * the id recorded for the next forget site (ntfs_sync_fs) to
	 * retry. */
	ntfs_journal_forget_comp_txns(vol);
	return;
fail:
	vol->mft_ext_unjournaled = true;
}

/*
 * Force a create's allocations to disk (round 206, abort-undo step 5):
 * the create analogue of ntfs_rename_force_write. The carrier appends
 * a compensating transaction at abort, and the allocations it covers —
 * the new $MFT record, an $INDEX_ALLOCATION block on a directory
 * spill, an $MFT extent record — are live-only until this write lands
 * them and forgets the transaction, before the create returns. @vi is
 * the new file's inode on the success path and NULL on the err_out
 * path (the record was freed there — never rewrite it); @dir_vi is
 * the parent directory's inode, always non-NULL.
 *
 * Order — deliberately NOT the rename order (IA → layout sync →
 * records). For create the record is NEW: its on-disk bytes are
 * stale/zero until written, so flushing the $MFT:$BITMAP bit SET
 * under a stale record (rename's order) would leave, on a crash in
 * the microseconds before the record write, an entry pointing at a
 * stale record. Record-first has strictly fewer bad windows:
 *  1. the file's record first (round-76 write, via
 *     ntfs_rename_write_inode) — unreferenced garbage until the dir
 *     record lands, so safe before the layout sync; this also
 *     preserves the round-76 record-first invariant. On failure set
 *     the flag and return WITHOUT the layout sync: the compensating
 *     transaction stays ACTIVE, so a crash replays the undo (a clean
 *     lost create) instead of flushing the bit SET under a stale
 *     record. (The file-record write also syncs the filename in
 *     memory, so it must precede the $IA flush below.)
 *  2. the parent's $I30 $INDEX_ALLOCATION pages — unreferenced
 *     until the dir record lands. On failure set the flag and
 *     return, same reasoning as step 1.
 *  3. $MFT's layout (which forgets the compensating transaction
 *     once layout + bitmaps are durable, round 201).
 *  4. the test hook models a record-write failure with the layout
 *     already durable (same position as the other helpers).
 *  5. the parent's record — now safe: the dir record names the $IA
 *     block, so it may only land once that block's bit is durable
 *     (rename's reasoning). On failure set the flag but continue:
 *     the layout and bitmaps are durable and the retry forget below
 *     still runs; the residual is an orphan record, contained.
 *  5b. the parent's $I30 $BITMAP data pages (round 294) — a
 *     non-resident bitmap's new-block bit lives in a data
 *     cluster no earlier step lands.
 *  6. both bitmaps, the block device, and a retry forget.
 * Best-effort throughout: a failure sets mft_ext_unjournaled and
 * never fails the create itself. The parent flush is load-bearing
 * on the success path: __ntfs_write_inode syncs the filename in
 * memory, but an $INDEX_ROOT entry only marks the parent record
 * dirty and nothing flushes it (round 204) — without steps 2 and 5
 * the new file's record could land while its directory entry never
 * reaches disk, and the file would be unreachable after the crash.
 * The caller holds the directory's i_rwsem and no mrec_lock, and no
 * transaction is open; the WAL gate is down.
 */
void ntfs_create_force_write(struct ntfs_volume *vol, struct inode *vi,
			     struct inode *dir_vi)
{
	int err = 0;

	/* Step 1: the file's record first (skipped on the err_out
	 * path, where the record was freed). */
	if (vi) {
		err = ntfs_rename_write_inode(vi);
		if (err) {
			vol->mft_ext_unjournaled = true;
			return;
		}
	}
	/* Step 2: the parent's $INDEX_ALLOCATION pages. A directory
	 * that never had $IA is skipped cleanly. */
	err = ntfs_rename_flush_index_alloc(dir_vi);
	if (err) {
		vol->mft_ext_unjournaled = true;
		return;
	}
	/* Step 3: $MFT's layout (forgets the compensating transaction
	 * at its end, round 201). The round-289 test hook fails
	 * closed here, before the sync: the record is durable, the
	 * layout and bitmaps are not, and the flag stays set for
	 * the next begin-sync to retry. */
	if (ntfs_test_fail_create_force_write_layout) {
		vol->mft_ext_unjournaled = true;
		return;
	}
	ntfs_journal_sync_mft_list_layout(vol);
	if (ntfs_test_fail_force_write_records) {
		vol->mft_ext_unjournaled = true;
		return;
	}
	/* Step 5: the parent's record. A failure is recorded but
	 * does not stop the bitmap flushes and the forget — see
	 * ntfs_cwrite_flush_parents. */
	if (ntfs_rename_write_inode(dir_vi) != 0)
		vol->mft_ext_unjournaled = true;
	/* Round 294: the parent's $I30 $BITMAP data pages, after
	 * its record lands (see ntfs_flush_index_bitmap). A
	 * failure is recorded but does not stop the bitmap
	 * flushes and the forget, as in step 5. */
	if (ntfs_flush_index_bitmap(dir_vi) != 0)
		vol->mft_ext_unjournaled = true;
	/* Step 6: both bitmaps, the block device, and a retry forget. */
	err = write_inode_now(vol->mftbmp_ino, 1);
	if (!err) {
		down_write(&vol->lcnbmp_lock);
		err = write_inode_now(vol->lcnbmp_ino, 1);
		up_write(&vol->lcnbmp_lock);
	}
	if (!err)
		sync_blockdev(vol->sb->s_bdev);
	if (err)
		vol->mft_ext_unjournaled = true;
	/* Round 200: the layout and both bitmap flushes are durable
	 * now (design §3.5), so forget any compensating transactions
	 * recorded at abort — the next replay must not undo allocations
	 * this write just landed. Best-effort: a forget failure leaves
	 * the id recorded for the next forget site (ntfs_sync_fs) to
	 * retry. */
	ntfs_journal_forget_comp_txns(vol);
}

int ntfs_setxattr(ntfs_inode_t *h, const char *name, const void *buf,
		  size_t size, int flags)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h), *avi;
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_volume *vol = ni->vol;
	__le16 *uname;
	struct ntfs_journal_xattr *xt = NULL;
	int ulen, err = 0;
	int extents_before = 0;
	/* Round 202: whether this op allocated anything ($MFT
	 * records or clusters), read off the live ledger just
	 * before the finish ends it (below). */
	bool op_allocated = false;
	/* Round 238: the op-end force-write gate's inputs —
	 * whether this op actually mutated the ADS (a replace
	 * that reached the truncate, or a create that added the
	 * stream) and whether the mutation stands unjournaled
	 * (no transaction, or the finish aborted). */
	bool ads_changed = false;
	bool set_unjournaled = true;

	if (!h || (!buf && size))
		return -EINVAL;
	if (IS_RDONLY(vi))
		return -EROFS;
	if (IS_IMMUTABLE(vi))	/* PORT-EXTRA: see ntfs_setattr() */
		return -EPERM;
	if (NVolShutdown(vol))
		return -EIO;
	ulen = xattr_uname(vol, name, &uname);
	if (ulen < 0)
		return ulen;
	err = ntfs_vfs_validate_uname(vol, uname, ulen);
	if (err)
		goto free;

	inode_lock(vi);
	if (!(vol->vol_flags & VOLUME_IS_DIRTY))
		ntfs_set_volume_flags(vol, VOLUME_IS_DIRTY);

	/*
	 * PORT: journal the xattr (docs/JOURNAL-DESIGN.md Phase 3).
	 * Begin before the mutation: the begin snapshots the $SI
	 * 36 bytes and the ADS as they stand before this call. A
	 * begin failure is not a setxattr failure — the driver set
	 * xattrs unjournaled for years — so warn and proceed
	 * unjournaled with xt NULL. A symlink, a special file or
	 * no writer begins NULL and proceeds unjournaled; a file
	 * with an $ATTRIBUTE_LIST begins normally since round 111
	 * (G58), and only a second extension in the op aborts.
	 */
	err = ntfs_journal_xattr_begin(vol, ni, uname, ulen, &xt);
	if (err) {
		ntfs_warning(vol->sb,
			   "journal begin failed (%d); setting xattr unjournaled.\n",
			   err);
		err = 0;
	}
	/* Round 107, G42: the extent count before the mutation, the
	 * force-write trigger's begin side. Read under the inode
	 * lock with the record stable; a nonzero delta at finish
	 * means this op allocated an extent (the count is a delta,
	 * so pre-existing extents do not trip it — round 111, G58
	 * journals listed files, and the begin no longer returns
	 * NULL for them). */
	extents_before = ntfs_count_extents(ni);

	avi = ntfs_attr_iget(vi, AT_DATA, uname, ulen);
	if (!IS_ERR(avi)) {
		struct ntfs_inode *ani = NTFS_I(avi);

		if (flags & XATTR_CREATE) {
			err = -EEXIST;
		} else if (ani->data_size && NInoEncrypted(ani)) {
			err = -EACCES;
		} else if (ani->data_size && NInoCompressed(ani)) {
			/* ntfs_attr_truncate() below cannot shorten one. */
			err = -EOPNOTSUPP;
		} else {
			/*
			 * Replace the value in place: write, then cut
			 * off what is left of a longer one. Only the
			 * write can run out of space, and it leaves the
			 * old value when it does. Emptying the stream
			 * first lost it on a full disk (round 297,
			 * finding 42). The journal begin snapshot holds
			 * the old ADS either way, so crash undo is
			 * unchanged; this is about the live value after
			 * a refused set.
			 */
			ads_changed = true;
			inode_lock(avi);
			if (size) {
				s64 n = do_write(avi, buf, size, 0);

				if (n < 0)
					err = (int)n;
				else if (n != (s64)size)
					err = -EIO;
			}
			if (!err && ani->data_size > (s64)size) {
				truncate_setsize(avi, size);
				mutex_lock(&ni->mrec_lock);
				err = ntfs_attr_truncate(ani, size);
				mutex_unlock(&ni->mrec_lock);
			}
			inode_unlock(avi);
		}
		iput(avi);
	} else if (PTR_ERR(avi) != -ENOENT) {
		err = PTR_ERR(avi);
	} else if (flags & XATTR_REPLACE) {
		err = -ENOATTR;
	} else {
		/*
		 * Create the stream empty (a resident record that always fits
		 * the base mft record) and fill it through the attribute inode,
		 * which turns it non-resident as needed. Passing the value to
		 * ntfs_attr_add() would size a resident record for it first
		 * and, for anything larger than the mft record, grow an
		 * attribute list and extent record for nothing.
		 */
		mutex_lock(&ni->mrec_lock);
		err = ntfs_attr_add(ni, AT_DATA, uname, ulen, NULL, 0);
		mutex_unlock(&ni->mrec_lock);
		if (!err)
			ads_changed = true;
		if (!err && size) {
			avi = ntfs_attr_iget(vi, AT_DATA, uname, ulen);
			if (IS_ERR(avi)) {
				err = PTR_ERR(avi);
			} else {
				s64 n;

				inode_lock(avi);
				n = do_write(avi, buf, size, 0);
				inode_unlock(avi);
				if (n < 0)
					err = (int)n;
				else if (n != (s64)size)
					err = -EIO;
				if (err) {
					/* No empty stream for a failed
					 * set (finding 42). The begin
					 * snapshot has no ADS, so the
					 * abort below stays consistent
					 * with the live state. */
					remove_stream(ni, avi);
				}
				iput(avi);
			}
		}
	}
	if (!err) {
		inode_set_ctime_current(vi);
		/* Round 103 (sweep G37): the ctime bump moves $SI
		 * times, so the $FILE_NAME times must follow at the
		 * next writeback — the same flag ntfs_vfs_setattr
		 * sets for SIZE|MTIME|CTIME|ATIME. Without it the
		 * live path leaves $SI ahead of the parent entry
		 * after a clean unmount, and the staged $FILE_NAME
		 * record's target page is never flushed, so replay
		 * redoes it even on a synced snapshot. This closes
		 * the EA half of G38; the ACL half stays open. */
		NInoSetFileNameDirty(ni);
		mark_inode_dirty(vi);
	}
	/* Round 202: whether this op allocated anything ($MFT
	 * records or clusters), read off the live ledger before
	 * the finish ends it — the finish stages no allocations,
	 * so this is the count at abort. The extent-count gate
	 * below misses cluster-only allocations (an ADS turning
	 * non-resident without a new extent record), which still
	 * need the force-write's forget once the carrier appends
	 * a compensating transaction at abort. */
	op_allocated = xt && ntfs_alloc_ledger_count(vol) > 0;
	if (xt) {
		/*
		 * Stage the $SI and ADS records from the live record
		 * and commit — or abort when the setxattr failed, the
		 * stage failed, or nothing was staged. The finish maps
		 * the record, so it runs under mrec_lock, the same order
		 * the setattr commit uses. A commit failure marks the
		 * volume: the next mount's replay undoes the partial
		 * transaction and restores the old value.
		 */
		struct mft_record *mrec;

		mutex_lock(&ni->mrec_lock);
		if (err) {
			ntfs_journal_xattr_abort(xt);
		} else {
			mrec = map_mft_record(ni);
			if (IS_ERR(mrec)) {
				ntfs_journal_xattr_abort(xt);
			} else {
				bool aborted = true;

				err = ntfs_journal_xattr_finish(xt, ni, mrec,
								&aborted);
				set_unjournaled = aborted;
				unmap_mft_record(ni);
				if (err)
					NVolSetErrors(ni->vol);
			}
		}
		mutex_unlock(&ni->mrec_lock);
	}
	inode_unlock(vi);
	/* Round 107, G42: the op allocated an extent record — force
	 * the extension to disk. The staging (when the transaction
	 * committed) is the atomic mechanism; this write is the only
	 * durability for the aborted and unjournaled cases, where
	 * the extension exists in memory only. Runs after the
	 * transaction closed and the locks are down (the WAL gate is
	 * down, __ntfs_write_inode takes mrec_lock itself), whether
	 * the op committed, aborted or ran unjournaled and
	 * regardless of err — the extension stands in memory either
	 * way. Harmless on the committed path (replay skips via
	 * MR_LSN). Round 202: the gate also fires when the op
	 * allocated clusters without growing extents (an ADS
	 * turning non-resident) — the abort-appended compensating
	 * transaction needs this force-write's forget just as much,
	 * and the extent count alone would miss it. Round 238
	 * (round-237 follow-up (h)): the gate also fires when the
	 * op mutated the ADS and the mutation stands unjournaled
	 * — begin NULL (symlink, special file, no writer, begin
	 * failure) or a stage abort. A shrink-replace frees
	 * clusters, allocates nothing and grows no extent, so
	 * neither old condition fired (op_allocated is xt-gated
	 * too): the freed clusters sat behind dirty $Bitmap
	 * clears and a dirty record, and once reallocated
	 * durably a crash resurrected the ADS at its old size
	 * over the new owner's data — silent cross-file
	 * exposure, ntfsck clean (probe shapes E/F/J/K:
	 * post-replay ADS len 8192 reading the reallocating
	 * file's bytes). The round-236/237 shape: land the
	 * layout, list pages, record and both bitmaps now,
	 * before the freed clusters can be reused; the ADS data
	 * pages flush first (the EA carrier's value-flush order)
	 * so a non-resident new value is durable with its
	 * record, best-effort — landing the record is what
	 * closes the exposure. A committed journaled set is not
	 * force-written by this condition: it is already atomic,
	 * and the write would forget the transaction the journal
	 * tests pin. An op that moved nothing (XATTR_CREATE on
	 * an existing ADS, XATTR_REPLACE on a missing one) does
	 * not fire. */
	if (ntfs_count_extents(ni) > extents_before || op_allocated ||
	    (ads_changed && set_unjournaled)) {
		if (ntfs_test_pre_force_write_hook)
			ntfs_test_pre_force_write_hook();
		if (ads_changed && set_unjournaled) {
			struct inode *davi;

			davi = ntfs_attr_iget(vi, AT_DATA, uname, ulen);
			if (!IS_ERR(davi)) {
				filemap_write_and_wait(davi->i_mapping);
				iput(davi);
			}
		}
		ntfs_setxattr_force_write_extent(vol, vi);
	}
free:
	kmem_cache_free(ntfs_name_cache, uname);
	return err;
}

int ntfs_removexattr(ntfs_inode_t *h, const char *name)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h), *avi;
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_volume *vol = ni->vol;
	__le16 *uname;
	struct ntfs_journal_xattr *xt = NULL;
	int ulen, err;
	/* Round 237: the op-end force-write gate's inputs — whether
	 * the ADS existed (the removal moved state) and whether it
	 * stands unjournaled (no transaction, or the finish
	 * aborted). */
	bool ads_existed = false;
	bool removal_unjournaled = true;

	if (!h)
		return -EINVAL;
	if (IS_RDONLY(vi))
		return -EROFS;
	if (IS_IMMUTABLE(vi))	/* PORT-EXTRA: see ntfs_setattr() */
		return -EPERM;
	if (NVolShutdown(vol))
		return -EIO;
	ulen = xattr_uname(vol, name, &uname);
	if (ulen < 0)
		return ulen;

	inode_lock(vi);
	if (!(vol->vol_flags & VOLUME_IS_DIRTY))
		ntfs_set_volume_flags(vol, VOLUME_IS_DIRTY);
	/*
	 * PORT: journal the xattr removal (docs/JOURNAL-DESIGN.md
	 * Phase 3) — same transaction as ntfs_setxattr, one per
	 * call. A begin failure is not a removexattr failure, so
	 * warn and proceed unjournaled with xt NULL.
	 */
	err = ntfs_journal_xattr_begin(vol, ni, uname, ulen, &xt);
	if (err) {
		ntfs_warning(vol->sb,
			   "journal begin failed (%d); removing xattr unjournaled.\n",
			   err);
		err = 0;
	}

	avi = ntfs_attr_iget(vi, AT_DATA, uname, ulen);
	if (IS_ERR(avi)) {
		err = PTR_ERR(avi) == -ENOENT ? -ENOATTR : PTR_ERR(avi);
	} else {
		ads_existed = true;
		err = remove_stream(ni, avi);
		iput(avi);
		if (!err) {
			inode_set_ctime_current(vi);
			/* Round 103 (sweep G37): see ntfs_setxattr
			 * above — the ctime bump must mark the
			 * $FILE_NAME dirty or the live path leaves
			 * $SI ahead of the parent entry. */
			NInoSetFileNameDirty(ni);
			mark_inode_dirty(vi);
		}
	}
	if (xt) {
		/* Stage the $SI and ADS records from the live record
		 * and commit — or abort when the removexattr failed,
		 * the stage failed, or nothing was staged. The finish
		 * maps the record, so it runs under mrec_lock, the same
		 * order the setattr commit uses. A commit failure marks
		 * the volume: the next mount's replay undoes the partial
		 * transaction and restores the old value. */
		struct mft_record *mrec;

		mutex_lock(&ni->mrec_lock);
		if (err) {
			ntfs_journal_xattr_abort(xt);
		} else {
			mrec = map_mft_record(ni);
			if (IS_ERR(mrec)) {
				ntfs_journal_xattr_abort(xt);
			} else {
				bool aborted = true;

				err = ntfs_journal_xattr_finish(xt, ni, mrec,
								&aborted);
				removal_unjournaled = aborted;
				unmap_mft_record(ni);
				if (err)
					NVolSetErrors(ni->vol);
			}
		}
		mutex_unlock(&ni->mrec_lock);
	}
	inode_unlock(vi);
	/* Round 237 (round-221 follow-up (c), removexattr half):
	 * this carrier had no op-end force-write gate at all —
	 * ntfs_setxattr's '>' extent-growth gate was never mirrored
	 * here. A journaled removal commits atomically (Delete +
	 * ClearBits + list update) and needs nothing. But an
	 * unjournaled removal — begin NULL (symlink, special file,
	 * no writer, begin failure) or a stage abort (compressed /
	 * encrypted ADS, conversion, list/filename stage failure)
	 * — frees clusters with only dirty $Bitmap clears and a
	 * dirty record behind it: a crash loses the removal
	 * (consistent while the clusters stay free), but once the
	 * freed clusters are reallocated and that allocation is
	 * durable, a crash resurrects the ADS over the new owner's
	 * data — silent cross-file exposure, ntfsck clean (probe
	 * shape L: post-replay ADS reads the reallocating file's
	 * bytes). The setattr carrier's round-236 shape: when the
	 * ADS existed and the removal stands unjournaled, land the
	 * layout, list pages, record and both bitmaps now, before
	 * the freed clusters can be reused. A committed journaled
	 * removal is not force-written: it is already atomic, and
	 * the write would forget the transaction the journal tests
	 * pin. Removing a nonexistent ADS moved nothing and stays
	 * on the dirty-only path. */
	if (ads_existed && removal_unjournaled) {
		if (ntfs_test_pre_force_write_hook)
			ntfs_test_pre_force_write_hook();
		ntfs_setxattr_force_write_extent(vol, vi);
	}
	kmem_cache_free(ntfs_name_cache, uname);
	return err;
}

int ntfs_listxattr(ntfs_inode_t *h, char *buf, size_t size, size_t *len_out)
{
	SHRINK_CACHE_ON_RETURN(h);
	struct inode *vi = VI(h);
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_attr_search_ctx *ctx;
	size_t total = 0;
	int err = 0;

	if (!h || !len_out)
		return -EINVAL;
	*len_out = 0;
	inode_lock_shared(vi);
	mutex_lock(&ni->mrec_lock);
	ctx = ntfs_attr_get_search_ctx(ni, NULL);
	if (!ctx) {
		err = -ENOMEM;
		goto out;
	}
	while (!(err = ntfs_attrs_walk(ctx))) {
		struct attr_record *a = ctx->attr;
		unsigned char *s = NULL;
		int slen;

		if (a->type != AT_DATA || !a->name_length)
			continue;
		slen = ntfs_ucstonls(ni->vol, (__le16 *)((u8 *)a + le16_to_cpu(a->name_offset)),
				     a->name_length, &s, 0);
		if (slen < 0) {
			err = slen;
			break;
		}
		if (buf) {
			if (total + slen + 1 > size) {
				kfree(s);
				err = -ERANGE;
				break;
			}
			memcpy(buf + total, s, slen);
			buf[total + slen] = 0;
		}
		total += slen + 1;
		kfree(s);
	}
	if (err == -ENOENT)
		err = 0;
	ntfs_attr_put_search_ctx(ctx);
out:
	mutex_unlock(&ni->mrec_lock);
	inode_unlock_shared(vi);
	if (!err)
		*len_out = total;
	return err;
}

/* ---- maintenance ------------------------------------------------------ */

int ntfs_validate_name(ntfs_volume_t *h, const char *name)
{
	__le16 *uname;
	size_t len;
	int ulen, err;

	if (!h)
		return -EINVAL;
	err = check_component(name, &len);
	if (err)
		return err;
	ulen = ntfs_nlstoucs(h->vol, name, (int)len, &uname, NTFS_MAX_NAME_LEN);
	if (ulen < 0)
		return ulen == -EILSEQ ? -EINVAL : ulen;
	err = ntfs_vfs_validate_uname(h->vol, uname, ulen);
	kmem_cache_free(ntfs_name_cache, uname);
	return err;
}
