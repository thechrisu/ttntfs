// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * NTFS kernel directory inode operations.
 *
 * Copyright (c) 2001-2006 Anton Altaparmakov
 * Copyright (c) 2025 LG Electronics Co., Ltd.
 */

#include <linux/iversion.h>
#include <linux/bio.h>	/* PORT: before ntfs.h */

#include "ntfs.h"
#include "vfs.h"	/* PORT */
#include "time.h"
#include "index.h"
#include "collate.h"
#include "reparse.h"
#include "object_id.h"
#include "ea.h"
#include "journal.h"	/* PORT: Phase 2 create journaling */

static const __le16 aux_name_le[3] = {
	cpu_to_le16('A'), cpu_to_le16('U'), cpu_to_le16('X')
};

static const __le16 con_name_le[3] = {
	cpu_to_le16('C'), cpu_to_le16('O'), cpu_to_le16('N')
};

static const __le16 com_name_le[3] = {
	cpu_to_le16('C'), cpu_to_le16('O'), cpu_to_le16('M')
};

static const __le16 lpt_name_le[3] = {
	cpu_to_le16('L'), cpu_to_le16('P'), cpu_to_le16('T')
};

static const __le16 nul_name_le[3] = {
	cpu_to_le16('N'), cpu_to_le16('U'), cpu_to_le16('L')
};

static const __le16 prn_name_le[3] = {
	cpu_to_le16('P'), cpu_to_le16('R'), cpu_to_le16('N')
};

static inline int ntfs_check_bad_char(const __le16 *wc, unsigned int wc_len)
{
	int i;

	for (i = 0; i < wc_len; i++) {
		u16 c = le16_to_cpu(wc[i]);

		if (c < 0x0020 ||
		    c == 0x0022 || c == 0x002A || c == 0x002F ||
		    c == 0x003A || c == 0x003C || c == 0x003E ||
		    c == 0x003F || c == 0x005C || c == 0x007C)
			return -EINVAL;
	}

	return 0;
}

int ntfs_check_bad_windows_name(struct ntfs_volume *vol,
				const __le16 *wc,
				unsigned int wc_len)
{
	if (!NVolCheckWindowsNames(vol))
		return 0;

	if (ntfs_check_bad_char(wc, wc_len))
		return -EINVAL;

	/* Check for trailing space or dot. */
	if (wc_len > 0 &&
	    (wc[wc_len - 1] == cpu_to_le16(' ') ||
	    wc[wc_len - 1] == cpu_to_le16('.')))
		return -EINVAL;

	if (wc_len == 3 || (wc_len > 3 && wc[3] == cpu_to_le16('.'))) {
		__le16 *upcase = vol->upcase;
		u32 size = vol->upcase_len;

		if (ntfs_are_names_equal(wc, 3, aux_name_le, 3, IGNORE_CASE, upcase, size) ||
		    ntfs_are_names_equal(wc, 3, con_name_le, 3, IGNORE_CASE, upcase, size) ||
		    ntfs_are_names_equal(wc, 3, nul_name_le, 3, IGNORE_CASE, upcase, size) ||
		    ntfs_are_names_equal(wc, 3, prn_name_le, 3, IGNORE_CASE, upcase, size))
			return -EINVAL;
	}

	if (wc_len == 4 || (wc_len > 4 && wc[4] == cpu_to_le16('.'))) {
		__le16 *upcase = vol->upcase;
		u32 size = vol->upcase_len, port;

		if (ntfs_are_names_equal(wc, 3, com_name_le, 3, IGNORE_CASE, upcase, size) ||
		    ntfs_are_names_equal(wc, 3, lpt_name_le, 3, IGNORE_CASE, upcase, size)) {
			port = le16_to_cpu(wc[3]);
			if (port >= '1' && port <= '9')
				return -EINVAL;
		}
	}
	return 0;
}

/*
 * ntfs_find_file_name - find a FILE_NAME attribute of a file
 * @ctx:	search context of the file, new or reinitialized
 * @dir_ni:	ntfs inode of the directory the name has to be in
 * @name:	the name exactly as stored, or NULL for any name of type @type
 * @name_len:	length of @name in Unicode characters
 * @type:	type of the name, if @name is NULL
 *
 * PORT (upstream 35e041b, finding 40).
 *
 * Return the value of the attribute, with @ctx positioned on it, or an
 * ERR_PTR(), -ENOENT if there is no such name.
 */
static struct file_name_attr *ntfs_find_file_name(struct ntfs_attr_search_ctx *ctx,
		struct ntfs_inode *dir_ni, const __le16 *name, u8 name_len, u8 type)
{
	struct file_name_attr *fn;
	int err;

	while (!(err = ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0, CASE_SENSITIVE,
				0, NULL, 0, ctx))) {
		fn = (struct file_name_attr *)((u8 *)ctx->attr +
				le16_to_cpu(ctx->attr->data.resident.value_offset));
		if (MREF_LE(fn->parent_directory) != dir_ni->mft_no)
			continue;
		if (name ? (fn->file_name_length == name_len &&
			    !memcmp(fn->file_name, name, name_len * sizeof(__le16))) :
			   fn->file_name_type == type)
			return fn;
	}
	return ERR_PTR(err);
}

/*
 * ntfs_lookup_uname - find the inode of a name in a directory inode
 * @dir_ino:	directory inode in which to look for the inode
 * @uname:	Unicode name to look for, replaced by the name as it is stored
 * @uname_len:	length of @uname in Unicode characters
 *
 * PORT: the dentry based ntfs_lookup() and its dcache aliasing logic (cases
 * 2 and 3 in the kernel) are gone; there is no dcache. The directory index is
 * searched (case sensitivity per the volume flags) and the matching inode is
 * loaded with ntfs_iget().
 *
 * What the dentry also did was to carry the stored spelling of the name into
 * ntfs_unlink() and ntfs_rename(). The search ignores case, but the FILE_NAME
 * attribute then has to be found exactly: ntfs_delete() ignores the case only
 * of names that Windows made. So @uname carries it here (upstream 35e041b,
 * finding 40). The journal staging in ntfs_delete() and
 * __ntfs_vfs_rename() likewise needs the stored bytes: they are what the
 * index entry holds.
 *
 * Return the referenced inode, ERR_PTR(-ENOENT) if the name does not exist,
 * or another ERR_PTR() on error.
 */
static struct inode *ntfs_lookup_uname(struct inode *dir_ino, __le16 *uname,
		int uname_len)
{
	struct ntfs_volume *vol = NTFS_SB(dir_ino->i_sb);
	struct inode *dent_inode;
	struct ntfs_name *nm = NULL;
	u64 mref;
	unsigned long dent_ino;
	bool dos_name = false;

	mutex_lock(&NTFS_I(dir_ino)->mrec_lock);
	mref = ntfs_lookup_inode_by_name(NTFS_I(dir_ino), uname, uname_len,
			&nm);
	mutex_unlock(&NTFS_I(dir_ino)->mrec_lock);
	if (IS_ERR_MREF(mref)) {
		kfree(nm);
		if (MREF_ERR(mref) == -ENOENT) {
			ntfs_debug("Entry was not found.");
			return ERR_PTR(-ENOENT);
		}
		ntfs_error(vol->sb, "ntfs_lookup_ino_by_name() failed with error code %i.",
				-MREF_ERR(mref));
		return ERR_PTR(MREF_ERR(mref));
	}
	if (nm) {
		/* The spelling of a short name is not in there. */
		dos_name = nm->type == FILE_NAME_DOS;
		if (!dos_name)
			memcpy(uname, nm->name, uname_len * sizeof(__le16));
		kfree(nm);
	}
	dent_ino = MREF(mref);
	ntfs_debug("Found inode 0x%lx. Calling ntfs_iget.", dent_ino);
	dent_inode = ntfs_iget(vol->sb, dent_ino);
	if (IS_ERR(dent_inode)) {
		ntfs_error(vol->sb, "ntfs_iget(0x%lx) failed with error code %li.",
				dent_ino, PTR_ERR(dent_inode));
		return dent_inode;
	}
	/* Consistency check. */
	if (MSEQNO(mref) != NTFS_I(dent_inode)->seq_no && dent_ino != FILE_MFT) {
		ntfs_error(vol->sb,
			"Found stale reference to inode 0x%lx (reference sequence number = 0x%x, inode sequence number = 0x%x), returning -EIO. Run chkdsk.",
			dent_ino, MSEQNO(mref),
			NTFS_I(dent_inode)->seq_no);
		iput(dent_inode);
		return ERR_PTR(-EIO);
	}
	if (dos_name) {
		struct ntfs_inode *ni = NTFS_I(dent_inode);
		struct ntfs_attr_search_ctx *ctx;
		struct file_name_attr *fn;

		mutex_lock(&ni->mrec_lock);
		ctx = ntfs_attr_get_search_ctx(ni, NULL);
		if (ctx) {
			fn = ntfs_find_file_name(ctx, NTFS_I(dir_ino), NULL, 0,
					FILE_NAME_DOS);
			if (!IS_ERR(fn) && fn->file_name_length == uname_len)
				memcpy(uname, fn->file_name,
						uname_len * sizeof(__le16));
			ntfs_attr_put_search_ctx(ctx);
		}
		mutex_unlock(&ni->mrec_lock);
	}
	ntfs_debug("Done.");
	return dent_inode;
}

/*
 * ntfs_vfs_lookup - find the inode of a name in a directory inode
 * @dir_ino:	directory inode in which to look for the inode
 * @name:	name (UTF-8, not NUL-terminated) to look for
 * @len:	length of @name in bytes
 *
 * Return the referenced inode, ERR_PTR(-ENOENT) if the name does not exist,
 * or another ERR_PTR() on error.
 */
struct inode *ntfs_vfs_lookup(struct inode *dir_ino, const char *name, int len)
{
	struct ntfs_volume *vol = NTFS_SB(dir_ino->i_sb);
	struct inode *dent_inode;
	__le16 *uname;
	int uname_len;

	ntfs_debug("Looking up %.*s in directory inode 0x%llx.", len, name,
			NTFS_I(dir_ino)->mft_no);
	/* Convert the name to Unicode. */
	uname_len = ntfs_nlstoucs(vol, name, len, &uname, NTFS_MAX_NAME_LEN);
	if (uname_len < 0) {
		if (uname_len != -ENAMETOOLONG)
			ntfs_debug("Failed to convert name to Unicode.");
		return ERR_PTR(uname_len);
	}
	dent_inode = ntfs_lookup_uname(dir_ino, uname, uname_len);
	kmem_cache_free(ntfs_name_cache, uname);
	return dent_inode;
}

static int ntfs_sd_add_everyone(struct ntfs_inode *ni)
{
	struct security_descriptor_relative *sd;
	struct ntfs_acl *acl;
	struct ntfs_ace *ace;
	struct ntfs_sid *sid;
	int ret, sd_len;

	/* Create SECURITY_DESCRIPTOR attribute (everyone has full access). */
	/*
	 * Calculate security descriptor length. We have 2 sub-authorities in
	 * owner and group SIDs, So add 8 bytes to every SID.
	 */
	sd_len = sizeof(struct security_descriptor_relative) + 2 *
		(sizeof(struct ntfs_sid) + 8) + sizeof(struct ntfs_acl) +
		sizeof(struct ntfs_ace) + 4;
	sd = kzalloc(sd_len, GFP_NOFS);
	if (!sd)
		return -ENOMEM;

	sd->revision = 1;
	sd->control = SE_DACL_PRESENT | SE_SELF_RELATIVE;

	sid = (struct ntfs_sid *)((u8 *)sd + sizeof(struct security_descriptor_relative));
	sid->revision = 1;
	sid->sub_authority_count = 2;
	sid->sub_authority[0] = cpu_to_le32(SECURITY_BUILTIN_DOMAIN_RID);
	sid->sub_authority[1] = cpu_to_le32(DOMAIN_ALIAS_RID_ADMINS);
	sid->identifier_authority.value[5] = 5;
	sd->owner = cpu_to_le32((u8 *)sid - (u8 *)sd);

	sid = (struct ntfs_sid *)((u8 *)sid + sizeof(struct ntfs_sid) + 8);
	sid->revision = 1;
	sid->sub_authority_count = 2;
	sid->sub_authority[0] = cpu_to_le32(SECURITY_BUILTIN_DOMAIN_RID);
	sid->sub_authority[1] = cpu_to_le32(DOMAIN_ALIAS_RID_ADMINS);
	sid->identifier_authority.value[5] = 5;
	sd->group = cpu_to_le32((u8 *)sid - (u8 *)sd);

	acl = (struct ntfs_acl *)((u8 *)sid + sizeof(struct ntfs_sid) + 8);
	acl->revision = 2;
	acl->size = cpu_to_le16(sizeof(struct ntfs_acl) + sizeof(struct ntfs_ace) + 4);
	acl->ace_count = cpu_to_le16(1);
	sd->dacl = cpu_to_le32((u8 *)acl - (u8 *)sd);

	ace = (struct ntfs_ace *)((u8 *)acl + sizeof(struct ntfs_acl));
	ace->type = ACCESS_ALLOWED_ACE_TYPE;
	ace->flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
	ace->size = cpu_to_le16(sizeof(struct ntfs_ace) + 4);
	ace->mask = cpu_to_le32(0x1f01ff);
	ace->sid.revision = 1;
	ace->sid.sub_authority_count = 1;
	ace->sid.sub_authority[0] = 0;
	ace->sid.identifier_authority.value[5] = 1;

	ret = ntfs_attr_add(ni, AT_SECURITY_DESCRIPTOR, AT_UNNAMED, 0, (u8 *)sd,
			sd_len);
	if (ret)
		ntfs_error(ni->vol->sb, "Failed to add SECURITY_DESCRIPTOR\n");

	kfree(sd);
	return ret;
}

/* §7 (G56) test hook: count of creates that returned unjournaled
 * after an aborted transaction. Incremented at the round-76
 * record force-write, i.e. exactly when a create's transaction
 * was begun but never committed. Test-only, no behaviour change.
 * Defined here; declared in core/vfs/vfs.h. */
unsigned long ntfs_test_s7_aborted_creates = 0;

/*
 * journal_stage - fold one journal staging result into the create.
 *
 * A staging call returns 0 (staged), -ENOENT (this sub-mutation cannot
 * be described in the log — the attribute went to an extent, the index
 * entry went to an $INDEX_ALLOCATION block), or another error (I/O,
 * no memory, an inconsistent record). -ENOENT is not a create failure:
 * abort the transaction — it staged nothing durable — and carry on
 * unjournaled, exactly as the driver did before Phase 2. A directory
 * whose root END entry already points at an $INDEX_ALLOCATION block
 * (the mkntfs/Windows root does) takes this path on every create; the
 * file is still created, only unjournaled. Any other error fails the
 * create, as before.
 *
 * Returns 0 to continue the create, or the error to fail it. On the
 * -ENOENT path *jtp is set NULL: the transaction is gone, and later
 * stage sites (guarded by jt) are skipped.
 */
static int journal_stage(int err, struct ntfs_journal_txn **jtp)
{
	if (!err)
		return 0;
	if (err == -ENOENT && *jtp) {
		/* Round 206: the create proceeds unjournaled, so the
		 * aborted op's allocations live on — append the
		 * compensating undo (append_undo == true). */
		ntfs_journal_create_abort(*jtp, true);
		*jtp = NULL;
		return 0;
	}
	return err;
}

static int ntfs_test_inode_attr(struct inode *vi, void *data);	/* PORT */

static struct ntfs_inode *__ntfs_create(struct mnt_idmap *idmap, struct inode *dir,
		__le16 *name, u8 name_len, mode_t mode, dev_t dev,
		__le16 *target, int target_len,
		bool dir_link)
{
	bool inherit_compressed = false;
	struct ntfs_inode *dir_ni = NTFS_I(dir);
	struct ntfs_volume *vol = dir_ni->vol;
	struct ntfs_inode *ni;
	struct ntfs_journal_txn *jt = NULL;
	/* Round 76: whether the create's journal transaction was begun
	 * and whether it committed. A begun-but-uncommitted transaction
	 * (aborted on -ENOENT/-EAGAIN, or a begin failure after the
	 * record was allocated) leaves the new record unjournaled: its
	 * Initialize was discarded with the transaction, yet the record
	 * exists in memory and later journaled transactions reference
	 * it. The record must be forced to disk before the create
	 * returns, or a crash leaves a journaled update pointing at a
	 * record that was never written (round 76: record 10458, all
	 * zeros on disk, replay -22). */
	bool txn_begun = false, txn_committed = false;
	bool rollback_data = false, rollback_sd = false, rollback_reparse = false;
	/* Round 90, G50: whether the live index add below succeeded.
	 * A create that fails afterwards (staging/commit -ENOSPC)
	 * must remove the live-added entry in err_out, or it dangles
	 * pointing at the freed record. */
	bool index_added = false;
	/* G77 (round 137): true once dir_ni's parent lock is
	 * held — err_out is reachable before the take (the
	 * journal_stage failure above), so the unlock there
	 * must be conditional, or the owner depth underflows. */
	bool dir_locked = false;
	struct file_name_attr *fn = NULL;
	struct standard_information *si = NULL;
	int err = 0, fn_len, si_len;
	struct inode *vi;
	struct mft_record *ni_mrec, *dni_mrec;
	struct super_block *sb = dir_ni->vol->sb;
	__le64 parent_mft_ref;
	u64 child_mft_ref;
	__le16 ea_size;

	vi = new_inode(vol->sb);
	if (!vi)
		return ERR_PTR(-ENOMEM);

	ntfs_init_big_inode(vi);
	ni = NTFS_I(vi);
	ni->vol = dir_ni->vol;
	ni->name_len = 0;
	ni->name = NULL;

	/*
	 * Set the appropriate mode, attribute type, and name.  For
	 * directories, also setup the index values to the defaults.
	 */
	/*
	 * PORT: @dir_link asks for a DIRECTORY record carrying a symlink -- what
	 * Windows makes with mklink /D. The record is shaped as a directory
	 * everywhere below (MFT flag, $INDEX_ROOT, no $DATA, the index-present
	 * bit in every $FILE_NAME) while @mode stays S_IFLNK for the VFS inode
	 * and the $LXMOD EA. The read side (core/vfs/inode.c) already presents
	 * such a record as S_IFLNK, so what we write here we can read back.
	 */
	if (S_ISDIR(mode) || dir_link) {
		/*
		 * Upstream 4d730a4dd78c: do not mask the mode at
		 * create -- it is stored in $LXMOD below and takes
		 * precedence over the mount masks on load.
		 */
		/*
		 * Round 168: mirror the record flag in memory. The
		 * read path (core/vfs/inode.c) sets NInoDirRecord
		 * whenever the record carries MFT_RECORD_IS_DIRECTORY,
		 * but nothing on the create path did — so a directory
		 * symlink made in this session presented as S_IFLNK
		 * with the flag clear, and ntfs_vfs_link()'s -EPERM
		 * check (S_ISDIR || NInoDirRecord) let a hard link
		 * to a directory record through. The flag is the
		 * in-memory mirror of the record flag, so it is set
		 * wherever the record is shaped as a directory.
		 */
		NInoSetDirRecord(ni);
		NInoSetMstProtected(ni);
		ni->itype.index.block_size = 4096;
		ni->itype.index.block_size_bits = ntfs_ffs(4096) - 1;
		ni->itype.index.collation_rule = COLLATION_FILE_NAME;
		if (vol->cluster_size <= ni->itype.index.block_size) {
			ni->itype.index.vcn_size = vol->cluster_size;
			ni->itype.index.vcn_size_bits =
				vol->cluster_size_bits;
		} else {
			ni->itype.index.vcn_size = vol->sector_size;
			ni->itype.index.vcn_size_bits =
				vol->sector_size_bits;
		}
	}
	/* Upstream 4d730a4dd78c: no fmask here either (see above). */

	if (IS_RDONLY(vi))
		mode &= ~0222;

	inode_init_owner(idmap, vi, dir, mode);

	mode = vi->i_mode;

	/* PORT: no POSIX ACLs, no S_NOSEC. */

	if (uid_valid(vol->uid))
		vi->i_uid = vol->uid;

	if (gid_valid(vol->gid))
		vi->i_gid = vol->gid;

	/*
	 * Set the file size to 0, the ntfs inode sizes are set to 0 by
	 * the call to ntfs_init_big_inode() below.
	 */
	vi->i_size = 0;
	vi->i_blocks = 0;

	inode_inc_iversion(vi);

	simple_inode_init_ts(vi);
	ni->i_crtime = inode_get_ctime(vi);

	/*
	 * PORT: journal the create (docs/JOURNAL-DESIGN.md Phase 2).
	 * Begin before anything mutates: the WAL gate must be up before
	 * the record is allocated (the bare-record window between alloc
	 * and insert_inode_hash) and before the directory is marked
	 * dirty. A begin failure is not a create failure — the driver
	 * created unjournaled for years — so warn and proceed
	 * unjournaled. Regular files, directories, symlinks and device
	 * nodes begin (Phase 3 mkdir, symlink, reparse); anything else
	 * never begins (jt stays NULL).
	 *
	 * PORT (round 51): this MUST stay ntfs_warning, not ntfs_error.
	 * __ntfs_error() calls ntfs_handle_error(), which remounts the
	 * volume read-only under the default errors=remount-ro — so
	 * logging a begin failure as an error would turn a degraded
	 * (unjournaled) create into a volume-wide outage. That is what
	 * happened when $MFT grew its first extent: the journal
	 * snapshot cannot find an attribute that moved out of record 0
	 * (find_attr, journal.c), so every later create's begin fails
	 * -ENOENT, and the first such failure remounted the volume.
	 * Fixed in round 55: the snapshot now follows the
	 * $ATTRIBUTE_LIST and stages each segment in its own record.
	 * The same warning-not-error rule applies to the other six
	 * journal-begin sites (unlink, rename, setattr, compressed
	 * write, set/remove xattr).
	 */
	err = ntfs_journal_create_begin(vol, mode, &jt);
	if (err)
		ntfs_warning(sb,
			   "journal begin failed (%d); creating unjournaled.\n",
			   err);
	txn_begun = (jt != NULL);

	inode_set_mtime_to_ts(dir, ni->i_crtime);
	inode_set_ctime_to_ts(dir, ni->i_crtime);
	mark_inode_dirty(dir);

	err = ntfs_mft_record_alloc(dir_ni->vol, dir_link ? (mode & ~S_IFMT) | S_IFDIR : mode, &ni, NULL,
				    &ni_mrec, -1);
	if (err) {
		if (jt)
			/* Round 206: the op fails and no record was
			 * allocated — plain-abort, appending nothing. */
			ntfs_journal_create_abort(jt, false);
		iput(vi);
		return ERR_PTR(err);
	}

	/*
	 * PORT: journal the $MFT extension the allocation just
	 * performed, if any (docs/JOURNAL-DESIGN.md Phase 2 step 3):
	 * record 0's $DATA sizes (and its runs, when the allocation
	 * itself grew) and $BITMAP's sizes. Staged before the
	 * Initialize record, so the redo order is: extend $MFT, then
	 * initialise the new record. A -ENOENT here aborts the
	 * transaction and the create proceeds unjournaled, exactly as
	 * for an undescribable sub-mutation.
	 *
	 * PORT (round 67, F27): -EAGAIN means the $ATTRIBUTE_LIST
	 * changed but could not be journaled (form change, or an
	 * inconsistent snapshot). Abort, then force the new layout
	 * to disk — list data pages, then record 0 — before the
	 * create proceeds unjournaled, so later transactions'
	 * record offsets are valid against disk (D7). The sync
	 * runs after the abort: the WAL gate refuses writes while
	 * a transaction is open. No mrec_lock is held here (the
	 * ni/dir_ni locks are taken below), so the sync's own
	 * locking is safe.
	 */
	err = jt ? ntfs_journal_create_mft_sizes(jt) : 0;
	if (err == -EAGAIN) {
		/* Round 206: the create proceeds unjournaled, so the
		 * aborted op's allocations live on — append the
		 * compensating undo (append_undo == true). */
		ntfs_journal_create_abort(jt, true);
		jt = NULL;
		ntfs_journal_sync_mft_list_layout(vol);
		err = 0;
	}
	err = journal_stage(err, &jt);
	if (err)
		goto err_out;

	/*
	 * Prevent iget and writeback from finding this inode.
	 * Caller must call d_instantiate_new instead of d_instantiate.
	 */
	ntfs_vfs_mark_new(vi);	/* PORT */

	/* Add the inode to the inode hash for the superblock. */
	vi->i_ino = (unsigned long)ni->mft_no;
	inode_set_iversion(vi, 1);
	insert_inode_hash(vi);

	mutex_lock_nested(&ni->mrec_lock, NTFS_INODE_MUTEX_NORMAL);
	ntfs_parent_mrec_lock(dir_ni, NTFS_INODE_MUTEX_PARENT);
	dir_locked = true;
	if (NInoBeingDeleted(dir_ni)) {
		err = -ENOENT;
		goto err_out;
	}

	dni_mrec = map_mft_record(dir_ni);
	if (IS_ERR(dni_mrec)) {
		ntfs_error(dir_ni->vol->sb, "failed to map mft record for file 0x%llx.\n",
			   dir_ni->mft_no);
		err = -EIO;
		goto err_out;
	}
	parent_mft_ref = MK_LE_MREF(dir_ni->mft_no,
				    le16_to_cpu(dni_mrec->sequence_number));
	unmap_mft_record(dir_ni);

	/*
	 * Create STANDARD_INFORMATION attribute. Write STANDARD_INFORMATION
	 * version 1.2, windows will upgrade it to version 3 if needed.
	 */
	si_len = offsetof(struct standard_information, file_attributes) +
		sizeof(__le32) + 12;
	si = kzalloc(si_len, GFP_NOFS);
	if (!si) {
		err = -ENOMEM;
		goto err_out;
	}

	si->creation_time = si->last_data_change_time = utc2ntfs(ni->i_crtime);
	si->last_mft_change_time = si->last_access_time = si->creation_time;

	/*
	 * PORT: upstream marks every non-regular, non-directory inode as a system
	 * file. We exclude symlinks.
	 *
	 * FILE_ATTR_SYSTEM hides a file from `dir` and from Explorer unless the
	 * user has turned on "show protected operating system files". That is
	 * defensible for a device node or a FIFO, which Windows can do nothing
	 * with. A symlink is not in that category: Windows has its own symlinks,
	 * lists them in `dir` as <SYMLINK>, and a user who copied a tree
	 * containing one expects to see it.
	 *
	 * Measured on Windows 10, 2026-09-17 (finding 20): a directory holding two
	 * of our symlinks showed 4 entries under `dir` and 6 under `dir /a`. The
	 * links were simply invisible.
	 *
	 * This does not make them followable -- they carry the WSL reparse tag,
	 * which native Windows declines to follow. That is a separate decision
	 * recorded in the same finding. This change only stops us hiding them.
	 */
	if (!S_ISREG(mode) && !S_ISDIR(mode) && !S_ISLNK(mode))
		si->file_attributes = FILE_ATTR_SYSTEM;
	/*
	 * PORT: upstream applied hide_dot_files only to the $FILE_NAME copy
	 * (below), leaving $STANDARD_INFORMATION without the bit. Windows reads
	 * the $FILE_NAME copy for Explorer, so the option appeared to work, but
	 * the two copies of the same attribute disagreed on disk -- the shape
	 * that let chkdsk rewrite our symlinks' index entries (finding 23).
	 * Both copies get it.
	 */
	if (NVolHideDotFiles(vol) && name_len > 0 && name[0] == cpu_to_le16('.'))
		si->file_attributes |= FILE_ATTR_HIDDEN;

	/*
	 * PORT: inherit compression from a compressed folder, as Windows and
	 * ntfs3 do. NInoCompressed on @dir_ni is upstream's own marker for
	 * exactly this -- "newly created files in that directory should be
	 * created compressed" -- and nothing acted on it. A regular file gets
	 * FILE_ATTR_COMPRESSED and a $DATA flagged ATTR_IS_COMPRESSED (set
	 * below, once the attribute exists); a subdirectory gets the flag on
	 * its $INDEX_ROOT so the inheritance carries on down. Symlinks and
	 * special files are left alone: Windows does not compress them either.
	 * Measured 2026-09-18: `compact` on a folder Windows had compressed
	 * listed twelve of our files as "not compressed". Finding 25.
	 */
	/*
	 * Only subdirectories inherited, until the fresh-file compressed
	 * writer was fixed (finding 25, fork). For a regular file, marking
	 * the inode compressed used to send its first write through the
	 * resident-to-non-resident conversion of a compressed attribute,
	 * which produced a corrupt file (see NV_Compression in
	 * core/ntfs/super.c). With the writer fixed, regular files inherit
	 * too: the file is created compressed and its first write goes
	 * through the compressed path.
	 */
	inherit_compressed = NInoCompressed(dir_ni) &&
			(S_ISDIR(mode) || S_ISREG(mode));
	if (inherit_compressed) {
		si->file_attributes |= FILE_ATTR_COMPRESSED;
		ni->flags |= FILE_ATTR_COMPRESSED;
		NInoSetCompressed(ni);
	}

	/* Add STANDARD_INFORMATION to inode. */
	err = ntfs_attr_add(ni, AT_STANDARD_INFORMATION, AT_UNNAMED, 0, (u8 *)si,
			si_len);
	if (err) {
		ntfs_error(sb, "Failed to add STANDARD_INFORMATION attribute.\n");
		goto err_out;
	}
	err = journal_stage(jt ? ntfs_journal_create_init(jt, ni, ni_mrec) : 0,
			    &jt);
	if (err)
		goto err_out;

	err = ntfs_sd_add_everyone(ni);
	if (err)
		goto err_out;
	rollback_sd = true;
	err = journal_stage(jt ? ntfs_journal_create_attr(jt, ni, ni_mrec,
							   AT_SECURITY_DESCRIPTOR,
							   AT_UNNAMED, 0) : 0,
			    &jt);
	if (err)
		goto err_out;

	if (S_ISDIR(mode) || dir_link) {
		struct index_root *ir = NULL;
		struct index_entry *ie;
		int ir_len, index_len;

		/* Create struct index_root attribute. */
		index_len = sizeof(struct index_header) + sizeof(struct index_entry_header);
		ir_len = offsetof(struct index_root, index) + index_len;
		ir = kzalloc(ir_len, GFP_NOFS);
		if (!ir) {
			err = -ENOMEM;
			goto err_out;
		}
		ir->type = AT_FILE_NAME;
		ir->collation_rule = COLLATION_FILE_NAME;
		ir->index_block_size = cpu_to_le32(ni->vol->index_record_size);
		if (ni->vol->cluster_size <= ni->vol->index_record_size)
			ir->clusters_per_index_block =
				NTFS_B_TO_CLU(vol, ni->vol->index_record_size);
		else
			ir->clusters_per_index_block =
				ni->vol->index_record_size >> ni->vol->sector_size_bits;
		ir->index.entries_offset = cpu_to_le32(sizeof(struct index_header));
		ir->index.index_length = cpu_to_le32(index_len);
		ir->index.allocated_size = cpu_to_le32(index_len);
		ie = (struct index_entry *)((u8 *)ir + sizeof(struct index_root));
		ie->length = cpu_to_le16(sizeof(struct index_entry_header));
		ie->key_length = 0;
		ie->flags = INDEX_ENTRY_END;

		/* Add struct index_root attribute to inode. */
		err = ntfs_attr_add(ni, AT_INDEX_ROOT, I30, 4, (u8 *)ir, ir_len);
		if (err) {
			kfree(ir);
			ntfs_error(vi->i_sb, "Failed to add struct index_root attribute.\n");
			goto err_out;
		}
		kfree(ir);
		err = ntfs_attr_open(ni, AT_INDEX_ROOT, I30, 4);
		if (err)
			goto err_out;

		if (inherit_compressed && S_ISDIR(mode)) {
			err = ntfs_attr_set_compression_flag(ni, AT_INDEX_ROOT, I30, 4);
			if (err)
				goto err_out;
		}

		/*
		 * PORT: journal the $INDEX_ROOT (docs/JOURNAL-DESIGN.md
		 * Phase 3 mkdir). Staged after the compression-flag set,
		 * so the logged bytes are the final ones — staging before
		 * it would replay an $INDEX_ROOT without the COMPRESSED
		 * flag the live record carries. The $DATA branch below is
		 * the file equivalent; directories carry no $DATA.
		 */
		err = journal_stage(jt ? ntfs_journal_create_attr(jt, ni, ni_mrec,
								  AT_INDEX_ROOT,
								  I30, 4) : 0,
				    &jt);
		if (err)
			goto err_out;

		if (dir_link) {
			/* Native tag only: the resolver already required a target
			 * Windows can express, and a WSL-tagged directory record is
			 * a shape nothing else writes. */
			err = ntfs_reparse_set_win_symlink(ni, target, target_len);
			if (err)
				goto err_out;
			rollback_reparse = true;
			err = journal_stage(jt ? ntfs_journal_create_reparse(jt, vol, ni, ni_mrec) : 0,
					    &jt);
			if (err)
				goto err_out;
		}
	} else {
		/* Add DATA attribute to inode. */
		err = ntfs_attr_add(ni, AT_DATA, AT_UNNAMED, 0, NULL, 0);
		if (err) {
			ntfs_error(dir_ni->vol->sb, "Failed to add DATA attribute.\n");
			goto err_out;
		}
		rollback_data = true;
		err = journal_stage(jt ? ntfs_journal_create_attr(jt, ni, ni_mrec,
								  AT_DATA,
								  AT_UNNAMED, 0) : 0,
				    &jt);
		if (err)
			goto err_out;

		err = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
		if (err)
			goto err_out;

		if (S_ISLNK(mode)) {
			/*
			 * PORT: upstream always writes the WSL tag. Windows refuses
			 * to follow it and Linux ntfs3 cannot read it (finding 20).
			 * The native tag is followed by every reader there is, so it
			 * is the default whenever the target can be expressed in it;
			 * a target Windows could not name anyway keeps the WSL tag,
			 * which is the per-link rule Microsoft's DrvFs applies. The
			 * wsl_symlinks mount option forces the old behaviour.
			 */
			if (!NVolWslSymlinks(vol) &&
			    ntfs_symlink_target_is_windows_safe(target, target_len) &&
			    ntfs_win_symlink_fits(target_len))
				err = ntfs_reparse_set_win_symlink(ni, target, target_len);
			else
				err = ntfs_reparse_set_wsl_symlink(ni, target, target_len);
			if (!err)
				rollback_reparse = true;
			if (!err) {
				err = journal_stage(jt ? ntfs_journal_create_reparse(jt, vol, ni, ni_mrec) : 0,
						    &jt);
			}
		} else if (S_ISBLK(mode) || S_ISCHR(mode) || S_ISSOCK(mode) ||
			   S_ISFIFO(mode)) {
			si->file_attributes = FILE_ATTRIBUTE_RECALL_ON_OPEN;
			ni->flags = FILE_ATTRIBUTE_RECALL_ON_OPEN;
			err = ntfs_reparse_set_wsl_not_symlink(ni, mode);
			if (!err)
				rollback_reparse = true;
			/*
			 * PORT: journal the device reparse
			 * (docs/JOURNAL-DESIGN.md Phase 3 reparse, mknod
			 * half): the $REPARSE_POINT, its $R index entry
			 * and the $SI flags, staged the same way as the
			 * symlink branch above — create_reparse reads the
			 * tag from ni->reparse_tag, which the reparse set
			 * just populated, and the $SI flags from ni->flags.
			 */
			if (!err) {
				err = journal_stage(jt ? ntfs_journal_create_reparse(jt, vol, ni, ni_mrec) : 0,
						    &jt);
			}
		}
		if (err)
			goto err_out;
	}

	/*
	 * PORT: no $EA on a symlink. Upstream writes $LXUID/$LXGID/$LXMOD on
	 * every inode; Linux ntfs3 skips them for S_ISLNK, and now so do we.
	 *
	 * [MS-FSA] states that reparse points and extended attributes are
	 * mutually exclusive, and chkdsk enforces it in a way nothing else
	 * catches: it recomputes each directory index entry's duplicated
	 * $FILE_NAME from the MFT record, sees $EA_INFORMATION, and writes
	 * the EA form of the union -- packed size 0x2d, reserved 0x0f, read
	 * from a stick on 2026-09-18 -- over the reparse tag. It reports no
	 * problems, because by its rules the file cannot be a reparse point.
	 * Windows then lists every one of our symlinks as a zero-byte file.
	 * The MFT copies were untouched; only the index copy Windows reads
	 * for dir was rewritten. Three round trips to isolate.
	 *
	 * Nothing is lost by omitting them: a symlink's mode is 0777 by
	 * definition, and uid/gid are mount-wide under noowners.
	 */
	if (!S_ISLNK(mode)) {
		err = ntfs_ea_set_wsl_inode(vi, dev, &ea_size,
				NTFS_EA_UID | NTFS_EA_GID | NTFS_EA_MODE);
		if (err)
			goto err_out;
		err = journal_stage(jt ? ntfs_journal_create_ea(jt, ni, ni_mrec) : 0,
				    &jt);
		if (err)
			goto err_out;
	}

	/* Create FILE_NAME attribute. */
	fn_len = sizeof(struct file_name_attr) + name_len * sizeof(__le16);
	fn = kzalloc(fn_len, GFP_NOFS);
	if (!fn) {
		err = -ENOMEM;
		goto err_out;
	}

	fn->file_attributes |= ni->flags;
	fn->parent_directory = parent_mft_ref;
	fn->file_name_length = name_len;
	fn->file_name_type = FILE_NAME_POSIX;
	/*
	 * PORT: this four-byte slot is a union -- packed EA size for an
	 * ordinary file, the reparse tag for a reparse point ([MS-FSCC]
	 * 2.4.44 / layout.h). Upstream wrote the EA size unconditionally, so
	 * every symlink's MFT-resident $FILE_NAME claimed a "reparse tag" of
	 * 0x2d (45, the packed size of $LXUID/$LXGID/$LXMOD). The index copy
	 * was corrected later by ntfs_inode_sync_filename(), which reads the
	 * real tag from the attribute, so the two copies of the same name
	 * disagreed on disk. chkdsk did not complain, but a volume that went
	 * through a Windows round trip came back with its symlinks listing as
	 * plain zero-byte files (2026-09-17): the disagreement had been
	 * resolved in favour of the wrong copy. Write the tag here so the two
	 * copies agree from the start.
	 */
	if (rollback_reparse)
		fn->type.rp.reparse_point_tag = NTFS_I(vi)->reparse_tag;
	else
		fn->type.ea.packed_ea_size = ea_size;
	if (S_ISDIR(mode) || dir_link) {
		fn->file_attributes = FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT;
		/* an inherited compression marker must survive: ni->flags is
		 * rebuilt from this field below */
		if (inherit_compressed)
			fn->file_attributes |= FILE_ATTR_COMPRESSED;
		fn->allocated_size = fn->data_size = 0;
	} else {
		fn->data_size = cpu_to_le64(ni->data_size);
		fn->allocated_size = cpu_to_le64(ni->allocated_size);
	}
	/* PORT: same exclusion as the $STANDARD_INFORMATION copy above, and this
	 * is the one that matters -- `dir` reads the index entry's cached
	 * attributes, not the MFT record's. A symlink still gets
	 * FILE_ATTR_REPARSE_POINT, which is what makes Windows show it as a link;
	 * it just no longer gets FILE_ATTR_SYSTEM, which was hiding it. */
	if (!S_ISREG(mode) && !S_ISDIR(mode)) {
		if (!S_ISLNK(mode))
			fn->file_attributes = FILE_ATTR_SYSTEM;
		if (rollback_reparse)
			fn->file_attributes |= FILE_ATTR_REPARSE_POINT;
	}
	if (NVolHideDotFiles(vol) && name_len > 0 && name[0] == cpu_to_le16('.'))
		fn->file_attributes |= FILE_ATTR_HIDDEN;
	fn->creation_time = fn->last_data_change_time = utc2ntfs(ni->i_crtime);
	fn->last_mft_change_time = fn->last_access_time = fn->creation_time;
	memcpy(fn->file_name, name, name_len * sizeof(__le16));

	/* Add FILE_NAME attribute to inode. */
	err = ntfs_attr_add(ni, AT_FILE_NAME, AT_UNNAMED, 0, (u8 *)fn, fn_len);
	if (err) {
		ntfs_error(sb, "Failed to add FILE_NAME attribute.\n");
		goto err_out;
	}
	err = journal_stage(jt ? ntfs_journal_create_attr(jt, ni, ni_mrec,
							   AT_FILE_NAME,
							   AT_UNNAMED, 0) : 0,
			    &jt);
	if (err)
		goto err_out;

	/*
	 * PORT: journal the $SI flags for a reparse create — and for a
	 * plain mkdir (round 70, sweep C9; docs/JOURNAL-DESIGN.md
	 * Phase 3 reparse/compressed-write follow-ups).
	 * Staged here, not in ntfs_journal_create_reparse: ni->flags
	 * is only final once the $FILE_NAME is built — __ntfs_create
	 * folds fn->file_attributes back into it below, and devices
	 * gain FILE_ATTR_SYSTEM and dir-links gain
	 * FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT there — so the new
	 * value is fn->file_attributes | (ni->flags &
	 * FILE_ATTRIBUTE_RECALL_ON_OPEN), the same formula as the
	 * fold. Staging from ni->flags at the reparse set replayed a
	 * device's $SI without SYSTEM (0x40400, live 0x40404) and a
	 * dir-link's without DUP (0x400, live 0x10000400): the $SI and
	 * $FILE_NAME copies disagreed after replay, depending on
	 * whether the record had been flushed.
	 *
	 * The mkdir class is the same shape without a reparse point:
	 * the $FILE_NAME build overwrites fn->file_attributes with
	 * FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT for a directory, and
	 * the fold below carries it into ni->flags — but the $SI was
	 * staged in the Initialize record with the as-added flags
	 * (no DUP), and nothing staged the update. A crash after the
	 * commit but before the record page flushed replayed a
	 * directory whose $SI lacked DUP while its $FILE_NAME (both
	 * copies) carried it. Regular files need no record: the fold
	 * is a no-op for their flags (fn->file_attributes is
	 * ni->flags, HIDDEN included), so the Initialize $SI already
	 * agrees — ntfs_journal_create_si_flags stages only on
	 * change, and the gate keeps the walk minimal.
	 */
	if (rollback_reparse || S_ISDIR(mode)) {
		err = journal_stage(jt ? ntfs_journal_create_si_flags(jt, vol, ni, ni_mrec,
								      fn->file_attributes |
								      (ni->flags & FILE_ATTRIBUTE_RECALL_ON_OPEN)) : 0,
				    &jt);
		if (err)
			goto err_out;
	}

	child_mft_ref = MK_MREF(ni->mft_no,
				le16_to_cpu(ni_mrec->sequence_number));
	/* Set hard links count and directory flag. */
	ni_mrec->link_count = cpu_to_le16(1);
	mark_mft_record_dirty(ni);

	/* PORT: snapshot the parent's $INDEX_ROOT value before the add
	 * (round 63, F23): if the add spills the root into a fresh
	 * $INDEX_ALLOCATION block, the spill staging needs the pre-spill
	 * root bytes for the UpdateResidentValue record. Only taken when
	 * the parent has no IA — the snapshot function returns 0 without
	 * snapshotting when one is present. A snapshot failure aborts to
	 * unjournaled via journal_stage, as for the other staging sites.
	 */
	if (jt) {
		err = journal_stage(ntfs_journal_snapshot_index_root(jt, dir_ni),
				    &jt);
		if (err)
			goto err_out;
	}

	/* PORT: snapshot the parent's pre-split index state before the
	 * add (round 88, G33): if the add splits an $INDEX_ALLOCATION
	 * block, the split staging needs the pre-split root bytes,
	 * IA pairs+sizes and target block bytes. Only taken when the
	 * parent has an IA — the snapshot function returns 0 without
	 * snapshotting when none is present. A snapshot failure aborts
	 * to unjournaled via journal_stage, as for the other staging
	 * sites.
	 */
	if (jt) {
		err = journal_stage(ntfs_journal_snapshot_index_split(jt, dir_ni,
								      fn, fn_len),
				    &jt);
		if (err)
			goto err_out;
	}

	/* Add FILE_NAME attribute to index. */
	err = ntfs_index_add_filename(dir_ni, fn, child_mft_ref);
	if (err) {
		ntfs_debug("Failed to add entry to the index");
		goto err_out;
	}
	index_added = true;

	if (jt) {
		/*
		 * The parent record was unmapped after the parent
		 * reference was taken; re-map it for the index stage and
		 * the commit stamp, holding the directory mrec lock the
		 * whole time, and unmap it once the commit is done.
		 */
		dni_mrec = map_mft_record(dir_ni);
		if (IS_ERR(dni_mrec)) {
			err = -EIO;
			goto err_out;
		}
		err = journal_stage(ntfs_journal_create_index(jt, dir_ni,
							       dni_mrec,
							       child_mft_ref,
						       fn, fn_len),
				    &jt);
		if (!err && jt)
			err = journal_stage(ntfs_journal_create_bitmap(jt, vol,
								       ni->mft_no),
					    &jt);
		if (!err && jt) {
			err = ntfs_journal_create_commit(jt, ni_mrec, dni_mrec);
			/* Commit consumed the transaction either way. */
			txn_committed = true;
			jt = NULL;
		}
		unmap_mft_record(dir_ni);
		if (err)
			goto err_out;
	}

	unmap_mft_record(ni);
	ntfs_parent_mrec_unlock(dir_ni);
	mutex_unlock(&ni->mrec_lock);

	ni->flags = fn->file_attributes |
		    (ni->flags & FILE_ATTRIBUTE_RECALL_ON_OPEN);
	/* Set the sequence number. */
	vi->i_generation = ni->seq_no;
	set_nlink(vi, 1);
	ntfs_set_vfs_operations(vi, mode, dev);

	/*
	 * Round 76: a create whose journal transaction was begun but
	 * never committed (aborted on -ENOENT/-EAGAIN) leaves the new
	 * record unjournaled — its Initialize was discarded with the
	 * transaction — yet the record exists and later journaled
	 * transactions reference it. Force the complete record to
	 * disk now, before the create returns, so no later journaled
	 * transaction can point at a record that was never written.
	 * The $MFT extension the record may sit in is forced by the
	 * next journaled create's begin-sync (round 76, journal.c);
	 * together the record bytes and the run list are durable.
	 * The WAL gate is down (the transaction was aborted), no
	 * mrec_lock is held, and the write is best-effort: a failure
	 * leaves the record dirty for a later writeback. One
	 * synchronous write per unjournaled create.
	 *
	 * Round 206, abort-undo step 5: the aborted transaction's
	 * compensating undo was appended at abort (create_abort),
	 * so the record, its parent entry and the layout must all
	 * land and the transaction must be forgotten before the
	 * create returns — otherwise the next replay would undo
	 * allocations this create now owns. ntfs_create_force_write
	 * does that (record first, then the parent's $IA pages and
	 * record, the $MFT layout, both bitmaps, and a retry forget),
	 * including the parent-duplicate flush the round-204/205
	 * lesson requires.
	 */
	if (txn_begun && !txn_committed) {
		ntfs_test_s7_aborted_creates++;
		if (ntfs_test_pre_force_write_hook)
			ntfs_test_pre_force_write_hook();
		ntfs_create_force_write(vol, vi, dir);
	}

	/* Done! */
	kfree(fn);
	kfree(si);
	ntfs_debug("Done.\n");
	return ni;

err_out:
	/*
	 * PORT: abort any open journal transaction first: the WAL gate
	 * must be down before the rollback writes below, or they would
	 * be deferred forever. jt is NULL when the create was
	 * unjournaled, and after a commit (which consumed it).
	 *
	 * Round 206: the op FAILED, so plain-abort (append_undo ==
	 * false), appending nothing. The rollback below frees the
	 * record live; a compensating transaction would make replay
	 * redo the staged Initialize/CreateAttribute records and
	 * resurrect the record as an orphan, and an ACTIVE one would
	 * let its undo clear a reallocated record's bit. The err_out
	 * force-write flushes the freed bit clear and the $MFT layout
	 * instead, so the log holds nothing for this op. */
	if (jt)
		ntfs_journal_create_abort(jt, false);

	/* Round 90, G50: remove the live-added index entry (reverse
	 * order — the add was the last live mutation). Without this
	 * a create failing after the add (log-space -ENOSPC at
	 * commit) leaves a dangling entry pointing at the record
	 * freed below; ntfsck reports it as a corrupt index entry.
	 * Same pattern as ntfs_link's rollback. A removal failure
	 * is reported but does not mask the original error. */
	if (index_added && ntfs_index_remove(dir_ni, fn, fn_len))
		ntfs_error(sb,
			"Rollback failed. Leaving inconsistent metadata.\n");

	if (rollback_sd)
		ntfs_attr_remove(ni, AT_SECURITY_DESCRIPTOR, AT_UNNAMED, 0);

	if (rollback_data)
		ntfs_attr_remove(ni, AT_DATA, AT_UNNAMED, 0);

	if (rollback_reparse)
		ntfs_delete_reparse_index(ni);
	/*
	 * PORT: evict the attribute inodes this create opened -- $EA and
	 * $EA_INFORMATION in ntfs_write_ea(), $SECURITY_DESCRIPTOR and $DATA in
	 * the ntfs_attr_remove() calls above -- as ntfs_delete() does when a
	 * file's last name goes, and while the record is still ours. Each holds
	 * a reference on @vi. Left cached, they kept @vi alive past the iput()
	 * below, and the next sync wrote its freed copy of the record over
	 * whichever file had been given the record since. They also stayed
	 * hashed under the record number, so that file's own EA writes found
	 * them and went into @ni. Finding 27 (U12).
	 */
	{
		struct inode *attr_vi;

		while ((attr_vi = ilookup5(sb, ni->mft_no, ntfs_test_inode_attr,
					   (void *)(uintptr_t)ni->mft_no)) != NULL) {
			clear_nlink(attr_vi);
			iput(attr_vi);
		}
	}
	/*
	 * Free extent MFT records (should not exist any with current
	 * ntfs_create implementation, but for any case if something will be
	 * changed in the future).
	 */
	while (ni->nr_extents != 0) {
		int err2;

		err2 = ntfs_mft_record_free(ni->vol, *(ni->ext.extent_ntfs_inos));
		if (err2)
			ntfs_error(sb,
				"Failed to free extent MFT record. Leaving inconsistent metadata.\n");
		ntfs_inode_close(*(ni->ext.extent_ntfs_inos));
	}
	if (ntfs_mft_record_free(ni->vol, ni))
		ntfs_error(sb,
			"Failed to free MFT record. Leaving inconsistent metadata. Run chkdsk.\n");
	unmap_mft_record(ni);
	kfree(fn);
	kfree(si);

	if (dir_locked)
		ntfs_parent_mrec_unlock(dir_ni);
	mutex_unlock(&ni->mrec_lock);

	/* Round 206, abort-undo step 5: the aborted transaction was
	 * plain-aborted at the top of err_out (append_undo == false),
	 * so the log holds nothing for this op — but the rollback
	 * above freed the record live, and its bit is only clear in
	 * memory until the bitmaps reach disk. Force the rollback to
	 * disk (parent entry removal, layout and bitmaps with the
	 * freed bit clear) before returning, so a crash leaves the
	 * freed bit clear on disk and replay — a no-op for this op —
	 * cannot resurrect the record. The file's record is passed
	 * as NULL: it was freed, never rewrite it. No force-write
	 * runs when the create was unjournaled from the start
	 * (txn_begun false) or when commit consumed the transaction
	 * (txn_committed true — create_abort never ran). The WAL gate
	 * is down and no mrec_lock is held. */
	if (txn_begun && !txn_committed) {
		if (ntfs_test_pre_force_write_hook)
			ntfs_test_pre_force_write_hook();
		ntfs_create_force_write(vol, NULL, dir);
	}

	/* PORT: discard_new_inode(): unhash, wake waiters, drop. i_nlink is
	 * still 1 so eviction does not touch the (already freed) record. */
	remove_inode_hash(vi);
	unlock_new_inode(vi);
	iput(vi);
	return ERR_PTR(err);
}

static int ntfs_check_unlinkable_dir(struct ntfs_attr_search_ctx *ctx, struct file_name_attr *fn)
{
	int link_count;
	int ret;
	struct ntfs_inode *ni = ctx->base_ntfs_ino ? ctx->base_ntfs_ino : ctx->ntfs_ino;
	struct mft_record *ni_mrec = ctx->base_mrec ? ctx->base_mrec : ctx->mrec;

	ret = ntfs_check_empty_dir(ni, ni_mrec);
	if (!ret || ret != -ENOTEMPTY)
		return ret;

	link_count = le16_to_cpu(ni_mrec->link_count);
	/*
	 * Directory is non-empty, so we can unlink only if there is more than
	 * one "real" hard link, i.e. links aren't different DOS and WIN32 names
	 */
	if ((link_count == 1) ||
	    (link_count == 2 && fn->file_name_type == FILE_NAME_DOS)) {
		ret = -ENOTEMPTY;
		ntfs_debug("Non-empty directory without hard links\n");
		goto no_hardlink;
	}

	ret = 0;
no_hardlink:
	return ret;
}

static int ntfs_test_inode_attr(struct inode *vi, void *data)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	u64 mft_no = (u64)(uintptr_t)data;

	if (ni->mft_no != mft_no)
		return 0;
	if (NInoAttr(ni) || ni->nr_extents == -1)
		return 1;
	else
		return 0;
}

/*
 * ntfs_cleanup_deleted_inode - let go of the attribute inodes of a
 * deleted inode
 * @ni:	base ntfs inode
 *
 * PORT (upstream 21856f2, finding 45/U34): this runs once the
 * mrec_locks are released, not under them. A sync of the volume has
 * a reference to everything it is going to write, and can wait for
 * one of these locks in the meantime; waiting here for the last
 * reference to an attribute inode to go, with the locks held, is
 * the other half of that deadlock. Nor does this wait: the inodes
 * leave the hash, and each goes with its last reference. It has one
 * to the base inode, so the clusters are not freed before.
 *
 * A caller that holds the mrec_locks itself (ntfs_delete() with
 * need_lock false) calls this when it has released them.
 */
static void ntfs_cleanup_deleted_inode(struct ntfs_inode *ni)
{
	struct super_block *sb = VFS_I(ni)->i_sb;
	struct inode *attr_vi;

	if (!NInoBeingDeleted(ni))
		return;

	while ((attr_vi = ilookup5(sb, ni->mft_no, ntfs_test_inode_attr,
				   (void *)(uintptr_t)ni->mft_no)) != NULL) {
		remove_inode_hash(attr_vi);
		clear_nlink(attr_vi);
		iput(attr_vi);
	}
}

/*
 * ntfs_new_file_name - form the FILE_NAME attribute for a new name of an inode
 * @ni:		ntfs inode to be named
 * @ni_mrec:	mapped mft record of @ni
 * @dir_ni:	ntfs inode of the directory in which the name should be placed
 * @name:	unicode name
 * @name_len:	length of the name in unicode characters
 * @fn_len:	on return, size of the attribute value in bytes
 *
 * PORT (round 305, R302 phase 1; upstream 35e041b): split off from
 * __ntfs_link(), byte for byte, so rename-over's handover order can
 * build the new $FILE_NAME before any mutation and add it to the
 * moved file before the target entry changes hands. The same value
 * is used for the attribute copy and the index key copy, as
 * __ntfs_link has always done.
 *
 * Return the attribute value, to be freed with kfree(), or an ERR_PTR().
 */
static struct file_name_attr *ntfs_new_file_name(struct ntfs_inode *ni,
		const struct mft_record *ni_mrec, struct ntfs_inode *dir_ni,
		const __le16 *name, u8 name_len, int *fn_len)
{
	struct inode *vi = VFS_I(ni);
	struct file_name_attr *fn;
	struct mft_record *dir_mrec;

	*fn_len = sizeof(struct file_name_attr) + name_len * sizeof(__le16);

	fn = kzalloc(*fn_len, GFP_NOFS);
	if (!fn)
		return ERR_PTR(-ENOMEM);

	dir_mrec = map_mft_record(dir_ni);
	if (IS_ERR(dir_mrec)) {
		kfree(fn);
		return ERR_PTR(-EIO);
	}

	fn->parent_directory = MK_LE_MREF(dir_ni->mft_no,
			le16_to_cpu(dir_mrec->sequence_number));
	unmap_mft_record(dir_ni);
	fn->file_name_length = name_len;
	fn->file_name_type = FILE_NAME_POSIX;
	fn->file_attributes = ni->flags;
	if (ni_mrec->flags & MFT_RECORD_IS_DIRECTORY) {
		fn->file_attributes |= FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT;
		fn->allocated_size = fn->data_size = 0;
	} else {
		if (NInoSparse(ni) || NInoCompressed(ni))
			fn->allocated_size =
				cpu_to_le64(ni->itype.compressed.size);
		else
			fn->allocated_size = cpu_to_le64(ni->allocated_size);
		fn->data_size = cpu_to_le64(ni->data_size);
	}
	if (NVolHideDotFiles(dir_ni->vol) && name_len > 0 && name[0] == cpu_to_le16('.'))
		fn->file_attributes |= FILE_ATTR_HIDDEN;

	fn->creation_time = utc2ntfs(ni->i_crtime);
	fn->last_data_change_time = utc2ntfs(inode_get_mtime(vi));
	fn->last_mft_change_time = utc2ntfs(inode_get_ctime(vi));
	fn->last_access_time = utc2ntfs(inode_get_atime(vi));
	memcpy(fn->file_name, name, name_len * sizeof(__le16));
	return fn;
}

/* Round 306 (R302 phase 3): defined with the rename-over
 * helpers below; __ntfs_delete's pair error path uses it. */
static int ntfs_name_stands_alone(struct ntfs_inode *ni,
				  struct ntfs_inode *dir_ni,
				  const struct file_name_attr *fn,
				  u32 fn_len);

/*
 * ntfs_delete - delete file or directory from ntfs volume
 * @ni:         ntfs inode for object to delte
 * @dir_ni:     ntfs inode for directory in which delete object
 * @name:       unicode name of the object to delete
 * @name_len:   length of the name in unicode characters
 * @need_lock:  whether mrec lock is needed or not
 *
 * Delete the specified name from the directory index @dir_ni and decrement
 * the link count of the target inode @ni.
 *
 * Return 0 on success and -errno on error.
 *
 * PORT (round 305, R302 phases 1-2): @new_fn/@new_mref select the
 * handover mode for rename-over. When @new_fn is non-NULL the
 * directory entry is not removed: it changes hands in place to
 * @new_mref with @new_fn as its key (ntfs_index_replace_filename),
 * staged as a whole-value update, and the rest of the delete tail
 * ($FILE_NAME removal, link count, $R/object-ID cleanup, record
 * free staging) is identical. The DOS/WIN32 pair walk must not run
 * in this mode — unpair (round 306, phase 3) has already reduced
 * a paired target to one POSIX name — so a paired name here is
 * -EINVAL, detected before the replace. @replaced_out, when
 * non-NULL, is set
 * once the entry has changed hands, so the caller can tell a
 * pre-replace failure (restore the old name) from a tail failure
 * after the point of no return (volume error).
 */
static int __ntfs_delete(struct ntfs_inode *ni, struct ntfs_inode *dir_ni,
		__le16 *name, u8 name_len, bool need_lock,
		struct ntfs_journal_unlink **jtp,
		struct file_name_attr *new_fn, u64 new_mref,
		bool *replaced_out)
{
	struct ntfs_attr_search_ctx *actx = NULL;
	struct file_name_attr *fn = NULL;
	bool looking_for_dos_name = false, looking_for_win32_name = false;
	bool case_sensitive_match = true;
	int err = 0;
	struct mft_record *ni_mrec;
	struct super_block *sb;
	bool link_count_zero = false;
	/* The journal transaction, when the caller opened one: staging
	 * failures abort it (and the delete proceeds unjournaled, as
	 * before Phase 2) instead of failing the delete. */
	struct ntfs_journal_unlink *jt = jtp ? *jtp : NULL;

	ntfs_debug("Entering.\n");

	if (need_lock == true) {
		mutex_lock_nested(&ni->mrec_lock, NTFS_INODE_MUTEX_NORMAL);
		ntfs_parent_mrec_lock(dir_ni, NTFS_INODE_MUTEX_PARENT);
	}

	sb = dir_ni->vol->sb;

	if (ni->nr_extents == -1)
		ni = ni->ext.base_ntfs_ino;
	if (dir_ni->nr_extents == -1)
		dir_ni = dir_ni->ext.base_ntfs_ino;
	/*
	 * PORT: journal gate (docs/JOURNAL-DESIGN.md Phase 3). A target
	 * carrying a reparse point or an object ID also loses an $Extend
	 * index entry below, which the unlink transaction cannot
	 * describe yet — abort the transaction now, before anything
	 * mutates, and delete unjournaled.
	 */
	if (jt) {
		err = ntfs_journal_unlink_check(jt, ni);
		if (err) {
			ntfs_journal_unlink_abort(jt);
			jt = NULL;
			if (jtp)
				*jtp = NULL;
			err = 0;
		}
	}
	/*
	 * Search for FILE_NAME attribute with such name. If it's in POSIX or
	 * WIN32_AND_DOS namespace, then simply remove it from index and inode.
	 * If filename in DOS or in WIN32 namespace, then remove DOS name first,
	 * only then remove WIN32 name.
	 */
	actx = ntfs_attr_get_search_ctx(ni, NULL);
	if (!actx) {
		ntfs_error(sb, "%s, Failed to get search context", __func__);
		if (need_lock) {
			ntfs_parent_mrec_unlock(dir_ni);
			mutex_unlock(&ni->mrec_lock);
		}
		return -ENOMEM;
	}
search:
	while ((err = ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0, CASE_SENSITIVE,
				0, NULL, 0, actx)) == 0) {
#ifdef DEBUG
		unsigned char *s;
#endif
		bool case_sensitive = IGNORE_CASE;

		fn = (struct file_name_attr *)((u8 *)actx->attr +
				le16_to_cpu(actx->attr->data.resident.value_offset));
#ifdef DEBUG
		s = ntfs_attr_name_get(ni->vol, fn->file_name, fn->file_name_length);
		ntfs_debug("name: '%s'  type: %d  dos: %d  win32: %d case: %d\n",
				s, fn->file_name_type,
				looking_for_dos_name, looking_for_win32_name,
				case_sensitive_match);
		ntfs_attr_name_free(&s);
#endif
		if (looking_for_dos_name) {
			if (fn->file_name_type == FILE_NAME_DOS)
				break;
			continue;
		}
		if (looking_for_win32_name) {
			if  (fn->file_name_type == FILE_NAME_WIN32)
				break;
			continue;
		}

		/* Ignore hard links from other directories */
		if (dir_ni->mft_no != MREF_LE(fn->parent_directory)) {
			ntfs_debug("MFT record numbers don't match (%llu != %lu)\n",
					dir_ni->mft_no,
					MREF_LE(fn->parent_directory));
			continue;
		}

		if (fn->file_name_type == FILE_NAME_POSIX || case_sensitive_match)
			case_sensitive = CASE_SENSITIVE;

		if (ntfs_names_are_equal(fn->file_name, fn->file_name_length,
					name, name_len, case_sensitive,
					ni->vol->upcase, ni->vol->upcase_len)) {
			if (new_fn &&
			    (fn->file_name_type == FILE_NAME_WIN32 ||
			     fn->file_name_type == FILE_NAME_DOS)) {
				err = -EINVAL;
				goto err_out;
			}
			if (fn->file_name_type == FILE_NAME_WIN32) {
				looking_for_dos_name = true;
				ntfs_attr_reinit_search_ctx(actx);
				continue;
			}
			if (fn->file_name_type == FILE_NAME_DOS)
				looking_for_dos_name = true;
			break;
		}
	}
	if (err) {
		/*
		 * If case sensitive search failed, then try once again
		 * ignoring case.
		 */
		if (err == -ENOENT && case_sensitive_match) {
			case_sensitive_match = false;
			ntfs_attr_reinit_search_ctx(actx);
			goto search;
		}
		goto err_out;
	}

	err = ntfs_check_unlinkable_dir(actx, fn);
	if (err)
		goto err_out;

	if (new_fn) {
		/*
		 * PORT (round 305, R302 phase 2): handover. Capture
		 * the before image, replace the entry in place, then
		 * stage the whole-value update. A staging failure
		 * aborts the transaction and the handover proceeds
		 * unjournaled behind the caller's force-write gate;
		 * it never falls back to removing the entry.
		 */
		u32 new_fn_len = sizeof(struct file_name_attr) +
			new_fn->file_name_length * sizeof(__le16);

		if (jt) {
			err = ntfs_journal_rename_prepare_handover(
				jt, dir_ni, new_fn, new_fn_len,
				ni->mft_no);
			if (err) {
				ntfs_journal_unlink_abort(jt);
				jt = NULL;
				if (jtp)
					*jtp = NULL;
				err = 0;
			}
		}
		err = ntfs_index_replace_filename(dir_ni, new_fn,
						  new_mref);
		if (err)
			goto err_out;
		if (replaced_out)
			*replaced_out = true;
		if (jt) {
			err = ntfs_journal_rename_stage_handover(
				jt, dir_ni, new_fn, new_fn_len);
			if (err) {
				ntfs_journal_unlink_abort(jt);
				jt = NULL;
				if (jtp)
					*jtp = NULL;
				err = 0;
			}
		}
	} else {
		/*
		 * PORT: journal the index removal (docs/JOURNAL-DESIGN.md
		 * Phase 3). Stage before the removal, from the live bytes:
		 * the entry is gone afterwards. Any staging failure aborts
		 * the transaction and the delete proceeds unjournaled.
		 */
		if (jt) {
			err = ntfs_journal_unlink_stage_index(jt, dir_ni, fn,
					le32_to_cpu(actx->attr->data.resident.value_length));
			if (err) {
				ntfs_journal_unlink_abort(jt);
				jt = NULL;
				if (jtp)
					*jtp = NULL;
				err = 0;
			}
		}

		if (looking_for_win32_name &&
		    ntfs_test_fail_delete_win32_remove) {
			ntfs_test_fail_delete_win32_remove = 0;
			err = -ENOSPC;
		} else {
			err = ntfs_index_remove(dir_ni, fn, le32_to_cpu(actx->attr->data.resident.value_length));
		}
		if (err) {
			/*
			 * Round 306 (R302 phase 3): the DOS half is
			 * already gone and the WIN32 index remove
			 * failed (separator promotion needing a
			 * cluster on a full volume is the shape).
			 * A lone WIN32 name is undeletable through
			 * the pair walk above, so flip the survivor
			 * to POSIX before reporting the failure
			 * (upstream 35e041b's delete error path).
			 * Live only: the caller aborts the
			 * transaction and force-writes the landed
			 * state. A crash in between replays the
			 * DOS delete's undo beside the POSIX
			 * survivor — a consistent extra name, not
			 * corruption.
			 */
			if (looking_for_win32_name &&
			    ntfs_name_stands_alone(ni, dir_ni, fn,
					le32_to_cpu(actx->attr->data.resident.value_length)))
				ntfs_error(sb,
					   "Failed to make ntfs inode(%llu) name stand alone. Leaving inconsistent metadata. Run chkdsk.\n",
					   ni->mft_no);
			goto err_out;
		}
	}

	/*
	 * PORT: journal the $FILE_NAME removal, same rule: stage
	 * before the removal, from the live attribute. The replay's
	 * DeleteAttribute decrements the link count, so the count
	 * update below needs no record of its own.
	 */
	if (jt) {
		err = ntfs_journal_unlink_stage_attr(jt, ni, actx);
		if (err) {
			ntfs_journal_unlink_abort(jt);
			jt = NULL;
			if (jtp)
				*jtp = NULL;
			err = 0;
		}
	}

	err = ntfs_attr_record_rm(actx);
	if (err)
		goto err_out;

	ni_mrec = actx->base_mrec ? actx->base_mrec : actx->mrec;
	ni_mrec->link_count = cpu_to_le16(le16_to_cpu(ni_mrec->link_count) - 1);
	if (!S_ISDIR(VFS_I(ni)->i_mode))
		drop_nlink(VFS_I(ni));

	mark_mft_record_dirty(ni);
	/*
	 * PORT: journal the $ATTRIBUTE_LIST shrink (round 274).
	 * The removal above shrank a listed target's list by
	 * one entry; stage that shrink after the
	 * DeleteAttribute, while the file survives. At link
	 * count 0 the record free below describes the end
	 * state and the list dies with the record. A staging
	 * failure aborts the transaction and the delete
	 * proceeds unjournaled behind the force-write gate.
	 */
	if (jt && ni_mrec->link_count) {
		err = ntfs_journal_unlink_stage_list_shrink(jt, ni);
		if (err) {
			ntfs_journal_unlink_abort(jt);
			jt = NULL;
			if (jtp)
				*jtp = NULL;
			err = 0;
		}
	}
	if (looking_for_dos_name) {
		looking_for_dos_name = false;
		looking_for_win32_name = true;
		ntfs_attr_reinit_search_ctx(actx);
		goto search;
	}

	/*
	 * For directories, Drop VFS nlink only when mft record link count
	 * becomes zero. Because we fixes VFS nlink to 1 for directories.
	 */
	if (S_ISDIR(VFS_I(ni)->i_mode) && !le16_to_cpu(ni_mrec->link_count))
		drop_nlink(VFS_I(ni));

	/*
	 * If hard link count is not equal to zero then we are done. In other
	 * case there are no reference to this inode left, so we should free all
	 * non-resident attributes and mark all MFT record as not in use.
	 */
	if (ni_mrec->link_count == 0) {
		NInoSetBeingDeleted(ni);
		/*
		 * PORT: journal the $R entry removal
		 * (docs/JOURNAL-DESIGN.md Phase 3, reparse class).
		 * Stage before the removal, from the live entry: the
		 * entry is gone afterwards. Any staging failure aborts
		 * the transaction and the delete proceeds unjournaled.
		 */
		if (jt) {
			err = ntfs_journal_unlink_stage_reparse(jt, ni);
			if (err) {
				ntfs_journal_unlink_abort(jt);
				jt = NULL;
				if (jtp)
					*jtp = NULL;
				err = 0;
			}
		}
		ntfs_delete_reparse_index(ni);
		ntfs_delete_object_id_index(ni);
		link_count_zero = true;
		/*
		 * PORT: journal the record free
		 * (docs/JOURNAL-DESIGN.md Phase 3). The link count
		 * hit 0, so the record will be freed at evict; stage
		 * the Deallocate + ClearBits records now, from the
		 * record as it stands after the last $FILE_NAME
		 * removal, so the transaction describes the whole
		 * removal including the free. The physical free still
		 * runs at evict — the log describes the intended end
		 * state, applied by the replay only after a crash,
		 * when the file is no longer open anywhere. Without
		 * these records a crash after the commit but before
		 * evict leaves a link-count-0 record still in use
		 * with no $FILE_NAME, which ntfsck fails. Any staging
		 * failure aborts the transaction and the delete
		 * proceeds unjournaled.
		 */
		if (jt) {
			err = ntfs_journal_unlink_stage_free(jt, ni, ni_mrec);
			if (err) {
				ntfs_journal_unlink_abort(jt);
				jt = NULL;
				if (jtp)
					*jtp = NULL;
				err = 0;
			}
		}
	}

	ntfs_attr_put_search_ctx(actx);
	if (need_lock == true) {
		ntfs_parent_mrec_unlock(dir_ni);
		mutex_unlock(&ni->mrec_lock);
		/*
		 * The attribute inodes of a file whose last name went
		 * are let go of now, with no mrec_lock held (upstream
		 * 21856f2). With need_lock false the caller does it
		 * after its own unlocks.
		 */
		if (link_count_zero)
			ntfs_cleanup_deleted_inode(ni);
	}
	ntfs_debug("Done.\n");
	return 0;
err_out:
	ntfs_attr_put_search_ctx(actx);
	if (need_lock) {
		ntfs_parent_mrec_unlock(dir_ni);
		mutex_unlock(&ni->mrec_lock);
	}
	return err;
}

/* The ordinary delete-entry mode, unchanged for every existing
 * caller (unlink, old-name delete, rollback deletes, legacy
 * rename-over). */
static int ntfs_delete(struct ntfs_inode *ni, struct ntfs_inode *dir_ni,
		__le16 *name, u8 name_len, bool need_lock,
		struct ntfs_journal_unlink **jtp)
{
	return __ntfs_delete(ni, dir_ni, name, name_len, need_lock, jtp,
			     NULL, 0, NULL);
}

/*
 * __ntfs_link - create hard link for file or directory
 * @ni:		ntfs inode for object to create hard link
 * @dir_ni:	ntfs inode for directory in which new link should be placed
 * @name:	unicode name of the new link
 * @name_len:	length of the name in unicode characters
 *
 * Create a new hard link. This involves adding an entry to the directory
 * index and adding a new FILE_NAME attribute to the target inode.
 *
 * PORT (round 266, R261 phase 1): @jtp is the rename transaction
 * when called from __ntfs_vfs_rename, and since round 270 the
 * hard-link transaction when called from ntfs_vfs_link. With a
 * transaction open,
 * the destination index is snapshotted after the $FILE_NAME value
 * is built and before the index add — the baseline is
 * post-target-delete / pre-link, so stage time can tell a plain
 * $INDEX_ALLOCATION Add from a spill/split. A snapshot failure
 * aborts the transaction (*jtp = NULL) and the link proceeds
 * unjournaled; it never fails the rename. Round 271: a listed
 * moved file's $ATTRIBUTE_LIST is snapshotted here too, so
 * stage_link can stage its growth.
 *
 * Return 0 on success and -errno on error.
 */
static int __ntfs_link(struct ntfs_inode *ni, struct ntfs_inode *dir_ni,
		__le16 *name, u8 name_len,
		struct ntfs_journal_unlink **jtp)
{
	struct super_block *sb;
	struct inode *vi = VFS_I(ni);
	struct file_name_attr *fn = NULL;
	int fn_len, err = 0;
	struct mft_record *ni_mrec = NULL;

	ntfs_debug("Entering.\n");

	sb = dir_ni->vol->sb;
	if (NInoBeingDeleted(dir_ni) || NInoBeingDeleted(ni))
		return -ENOENT;

	ni_mrec = map_mft_record(ni);
	if (IS_ERR(ni_mrec)) {
		err = -EIO;
		goto err_out;
	}

	if (le16_to_cpu(ni_mrec->link_count) == 0) {
		err = -ENOENT;
		goto err_out;
	}

	/* Create FILE_NAME attribute. */
	fn = ntfs_new_file_name(ni, ni_mrec, dir_ni, name, name_len,
				&fn_len);
	if (IS_ERR(fn)) {
		err = PTR_ERR(fn);
		fn = NULL;
		goto err_out;
	}

	/* PORT (round 266): snapshot the destination index for the
	 * rename transaction (see the function comment). Round 271:
	 * a listed moved file snapshots too — its $ATTRIBUTE_LIST
	 * is captured for the grow/shrink staging. */
	if (jtp && *jtp &&
	    ntfs_journal_rename_snapshot_link(*jtp, ni, dir_ni, fn,
					      fn_len)) {
		ntfs_journal_unlink_abort(*jtp);
		*jtp = NULL;
	}

	/* Add FILE_NAME attribute to index. */
	err = ntfs_index_add_filename(dir_ni, fn, MK_MREF(ni->mft_no,
					le16_to_cpu(ni_mrec->sequence_number)));
	if (err) {
		/*
		 * PORT (round 300, upstream 35e041b): a full volume is
		 * not a filesystem error, and ntfs_error() would set
		 * it read-only. Nothing has been changed yet.
		 */
		if (err == -ENOSPC)
			ntfs_debug("No space for the name in the index.");
		else
			ntfs_error(sb, "Failed to add filename to the index");
		goto err_out;
	}
	/* Add FILE_NAME attribute to inode. */
	err = ntfs_attr_add(ni, AT_FILE_NAME, AT_UNNAMED, 0, (u8 *)fn, fn_len);
	if (err) {
		if (err == -ENOSPC)
			ntfs_debug("No space for the FILE_NAME attribute.");
		else
			ntfs_error(sb, "Failed to add FILE_NAME attribute.\n");
		/* Try to remove just added attribute from index. */
		if (ntfs_index_remove(dir_ni, fn, fn_len))
			goto rollback_failed;
		goto err_out;
	}
	/* Increment hard links count. */
	ni_mrec->link_count = cpu_to_le16(le16_to_cpu(ni_mrec->link_count) + 1);
	if (!S_ISDIR(vi->i_mode))
		inc_nlink(VFS_I(ni));

	/* Done! */
	mark_mft_record_dirty(ni);
	kfree(fn);
	unmap_mft_record(ni);

	ntfs_debug("Done.\n");

	return 0;
rollback_failed:
	ntfs_error(sb, "Rollback failed. Leaving inconsistent metadata.\n");
err_out:
	kfree(fn);
	if (!IS_ERR_OR_NULL(ni_mrec))
		unmap_mft_record(ni);
	return err;
}

/*
 * Round 305 (R302 phase 2): rename-over handover helpers.
 *
 * Preflight eligibility is decided after the rename locks, before
 * any mutation; ineligible shapes keep the legacy delete-first
 * order. Eligible: the moved file's link count is non-zero, the
 * target is not the moved file itself, the target carries exactly
 * the named name in the destination directory plus at most its
 * DOS/WIN32 pair partner there (round 306, phase 3: unpair
 * reduces a paired target to one POSIX name before the
 * handover; any other name in the directory keeps the legacy
 * order, whose delete leaves the other names standing), and the
 * target entry is locatable in the destination index — root
 * (including an extent-record root), IA leaf or separator — with
 * key length equal to the new $FILE_NAME length and the indexed
 * file pointing at the target. The journal being open, an object
 * ID or reparse point on the target, an IA destination, and
 * listed moved/target files are explicitly not eligibility
 * conditions (docs/R302-RENAME-OVER-DESIGN.md §3.2).
 */
static bool rename_over_entry_ok(struct ntfs_inode *dir_ni,
				 const struct file_name_attr *fn,
				 u32 fn_len, u64 target_mft_no)
{
	struct ntfs_index_context *icx;
	bool ok = false;

	if (ntfs_collate(dir_ni->vol, COLLATION_FILE_NAME,
			 fn, fn_len, fn, fn_len) == -EINVAL)
		return false;
	icx = ntfs_index_ctx_get(dir_ni, I30, 4);
	if (!icx)
		return false;
	if (!ntfs_index_lookup(fn, fn_len, icx) && icx->entry &&
	    le16_to_cpu(icx->entry->key_length) == fn_len &&
	    MREF_LE(icx->entry->data.dir.indexed_file) == target_mft_no)
		ok = true;
	ntfs_index_ctx_put(icx);
	return ok;
}

/* Build the new $FILE_NAME and decide handover eligibility.
 * Returns 1 eligible, 0 legacy order, or -errno when the value
 * could not be built (nothing has mutated yet, so the caller
 * fails the rename cleanly instead of deleting the target first).
 * @fn_out/@fn_len_out/@old_mref_out are set whenever the value was
 * built, eligible or not. */
static int rename_over_prepare(struct ntfs_inode *old_ni,
			       struct ntfs_inode *new_ni,
			       struct ntfs_inode *new_dir_ni,
			       __le16 *uname_new, u8 new_name_len,
			       struct file_name_attr **fn_out,
			       int *fn_len_out, u64 *old_mref_out)
{
	struct mft_record *old_mrec;
	struct ntfs_attr_search_ctx *ctx;
	bool named = false;
	int err;

	*fn_out = NULL;
	*fn_len_out = 0;
	*old_mref_out = 0;
	old_mrec = map_mft_record(old_ni);
	if (IS_ERR(old_mrec))
		return -EIO;
	*old_mref_out = MK_MREF(old_ni->mft_no,
				le16_to_cpu(old_mrec->sequence_number));
	*fn_out = ntfs_new_file_name(old_ni, old_mrec, new_dir_ni,
				     uname_new, new_name_len, fn_len_out);
	if (IS_ERR(*fn_out)) {
		err = PTR_ERR(*fn_out);
		*fn_out = NULL;
		unmap_mft_record(old_ni);
		return err;
	}
	if (new_ni == old_ni ||
	    le16_to_cpu(old_mrec->link_count) == 0) {
		unmap_mft_record(old_ni);
		return 0;
	}
	unmap_mft_record(old_ni);

	/* The target must carry exactly this name in this directory,
	 * plus at most its DOS/WIN32 pair partner there. */
	ctx = ntfs_attr_get_search_ctx(new_ni, NULL);
	if (!ctx)
		return 0;
	{
		int named_type = -1, partner_type = -1, names = 0;

		while (!(err = ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED,
						0, CASE_SENSITIVE, 0, NULL,
						0, ctx))) {
			struct file_name_attr *fn =
				(struct file_name_attr *)((u8 *)ctx->attr +
				le16_to_cpu(ctx->attr->data.resident.value_offset));

			if (MREF_LE(fn->parent_directory) !=
			    new_dir_ni->mft_no)
				continue;
			names++;
			if (fn->file_name_length == new_name_len &&
			    !memcmp(fn->file_name, uname_new,
				    new_name_len * sizeof(__le16))) {
				named = true;
				named_type = fn->file_name_type;
			} else {
				partner_type = fn->file_name_type;
			}
		}
		ntfs_attr_put_search_ctx(ctx);
		if (!named)
			return 0;
		if (names == 2 &&
		    !((named_type == FILE_NAME_WIN32 &&
		       partner_type == FILE_NAME_DOS) ||
		      (named_type == FILE_NAME_DOS &&
		       partner_type == FILE_NAME_WIN32)))
			return 0;
		if (names > 2)
			return 0;
	}
	return rename_over_entry_ok(new_dir_ni, *fn_out,
				    (u32)*fn_len_out,
				    new_ni->mft_no) ? 1 : 0;
}

/* Undo the handover order's attribute add: remove the new
 * $FILE_NAME from the moved file and drop the link count back.
 * The destination index entry was never touched, so nothing else
 * needs undoing. */
static int rename_over_rollback_attr(struct ntfs_inode *old_ni,
				     struct ntfs_inode *new_dir_ni,
				     __le16 *uname_new, u8 new_name_len)
{
	struct ntfs_attr_search_ctx *ctx;
	struct file_name_attr *fn;
	struct mft_record *mrec;
	int err;

	ctx = ntfs_attr_get_search_ctx(old_ni, NULL);
	if (!ctx)
		return -ENOMEM;
	fn = ntfs_find_file_name(ctx, new_dir_ni, uname_new,
				 new_name_len, 0);
	if (IS_ERR(fn)) {
		err = PTR_ERR(fn);
		goto out;
	}
	if (fn->file_name_type != FILE_NAME_POSIX) {
		err = -EINVAL;
		goto out;
	}
	err = ntfs_attr_record_rm(ctx);
	if (err)
		goto out;
	mrec = ctx->base_mrec ? ctx->base_mrec : ctx->mrec;
	mrec->link_count = cpu_to_le16(le16_to_cpu(mrec->link_count) - 1);
	if (!S_ISDIR(VFS_I(old_ni)->i_mode))
		drop_nlink(VFS_I(old_ni));
	mark_mft_record_dirty(old_ni);
out:
	ntfs_attr_put_search_ctx(ctx);
	return err;
}

/* Restore attempt after the old name was deleted but the handover
 * could not land (design §3.6, stronger than upstream): re-link
 * the old name unjournaled — the caller has already aborted the
 * transaction — then roll back the new attribute. */
static int rename_over_restore(struct ntfs_inode *old_ni,
			       struct ntfs_inode *old_dir_ni,
			       __le16 *uname_old, u8 old_name_len,
			       struct ntfs_inode *new_dir_ni,
			       __le16 *uname_new, u8 new_name_len)
{
	int err = __ntfs_link(old_ni, old_dir_ni, uname_old,
			      old_name_len, NULL);

	if (err)
		return err;
	return rename_over_rollback_attr(old_ni, new_dir_ni,
					 uname_new, new_name_len);
}

/*
 * Round 306 (R302 phase 3): paired DOS/WIN32 targets.
 *
 * ntfs_name_stands_alone flips one WIN32/DOS name to POSIX in
 * both the index entry key and the $FILE_NAME attribute (live
 * only; journal staging of the flip is
 * ntfs_journal_rename_stage_name_flip, called by unpair before
 * anything mutates). A lone WIN32 name is undeletable through
 * ntfs_delete's pair walk — it searches for the DOS partner
 * first and fails -ENOENT — so every path that removes one half
 * of a pair and then fails must leave the survivor POSIX:
 * unpair on success and on partner-attr failure, and
 * __ntfs_delete when the WIN32 index remove fails after the DOS
 * half went. Takes no space: the entry replace is in place
 * (collation ignores the type byte, so the lookup finds the
 * WIN32/DOS entry by name). Locks: caller holds ni and dir_ni
 * mrec_locks. @fn is the survivor's $FILE_NAME value.
 */
static int ntfs_set_name_type(struct ntfs_inode *ni,
			      struct ntfs_inode *dir_ni,
			      const struct file_name_attr *fn,
			      u32 fn_len, u8 type)
{
	struct ntfs_attr_search_ctx *ctx;
	struct file_name_attr *copy;
	struct mft_record *mrec;
	int err;

	copy = kmemdup(fn, fn_len, GFP_NOFS);
	if (!copy)
		return -ENOMEM;
	copy->file_name_type = type;
	mrec = map_mft_record(ni);
	if (IS_ERR(mrec)) {
		kfree(copy);
		return -EIO;
	}
	err = ntfs_index_replace_filename(dir_ni, copy,
			MK_MREF(ni->mft_no,
				le16_to_cpu(mrec->sequence_number)));
	unmap_mft_record(ni);
	kfree(copy);
	if (err)
		return err;
	ctx = ntfs_attr_get_search_ctx(ni, NULL);
	if (!ctx)
		return -ENOMEM;
	err = -ENOENT;
	while (!ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0,
				 CASE_SENSITIVE, 0, NULL, 0, ctx)) {
		struct file_name_attr *afn =
			(struct file_name_attr *)((u8 *)ctx->attr +
			le16_to_cpu(ctx->attr->data.resident.value_offset));

		if (MREF_LE(afn->parent_directory) != dir_ni->mft_no ||
		    afn->file_name_type != fn->file_name_type ||
		    afn->file_name_length != fn->file_name_length ||
		    memcmp(afn->file_name, fn->file_name,
			   fn->file_name_length * sizeof(__le16)))
			continue;
		afn->file_name_type = type;
		mark_mft_record_dirty(ni);
		err = 0;
		break;
	}
	ntfs_attr_put_search_ctx(ctx);
	return err;
}

static int ntfs_name_stands_alone(struct ntfs_inode *ni,
				  struct ntfs_inode *dir_ni,
				  const struct file_name_attr *fn,
				  u32 fn_len)
{
	if (fn->file_name_type != FILE_NAME_WIN32 &&
	    fn->file_name_type != FILE_NAME_DOS)
		return 0;
	return ntfs_set_name_type(ni, dir_ni, fn, fn_len,
				  FILE_NAME_POSIX);
}

/* Round 306 test hooks (see vfs.h). */
int ntfs_test_fail_unpair_partner_remove = 0;
int ntfs_test_fail_delete_win32_remove = 0;

/*
 * ntfs_unpair_name - reduce a paired rename-over target to one
 * POSIX name (upstream 35e041b, journal-aware).
 *
 * If the named $FILE_NAME is WIN32 or DOS, stage the survivor
 * type flip first (design §3.5 option (b): explicit staging,
 * ordered before the partner-delete staging so undo runs
 * flip-last), then remove the partner's index entry and
 * $FILE_NAME (the only space-needing step, staged with the
 * existing unlink helpers), drop the link count, and flip the
 * survivor to POSIX live. Returns 0 also when the named name
 * is already POSIX/WIN32_AND_DOS. Preflight has already
 * established the target carries exactly the named name plus
 * at most its partner in this directory.
 *
 * Failure: partner index remove -ENOSPC leaves the pair intact
 * (the flip is staged but not live; the caller aborts the
 * transaction and rolls back the moved file's attribute add).
 * Partner attribute remove failure after its entry went flips
 * the survivor first, so the target keeps one POSIX name —
 * deletable, rename failed, moved file untouched. Staging
 * failures abort the transaction and the unpair proceeds
 * unjournaled behind the caller's force-write gate.
 *
 * Locks: caller holds ni and dir_ni mrec_locks (rename's D15
 * set). The empty-directory check already ran in the rename,
 * so no ntfs_check_unlinkable_dir here.
 */
static int ntfs_unpair_name(struct ntfs_inode *ni,
			    struct ntfs_inode *dir_ni,
			    __le16 *name, u8 name_len,
			    struct ntfs_journal_unlink **jtp)
{
	struct ntfs_attr_search_ctx *ctx;
	struct file_name_attr *named = NULL, *partner = NULL;
	u32 named_len = 0, partner_len = 0;
	struct ntfs_journal_unlink *jt = jtp ? *jtp : NULL;
	int err = 0;

	ctx = ntfs_attr_get_search_ctx(ni, NULL);
	if (!ctx)
		return -ENOMEM;
	while (!ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0,
				 CASE_SENSITIVE, 0, NULL, 0, ctx)) {
		struct file_name_attr *fn =
			(struct file_name_attr *)((u8 *)ctx->attr +
			le16_to_cpu(ctx->attr->data.resident.value_offset));
		u32 fn_len = le32_to_cpu(ctx->attr->data.resident.value_length);

		if (MREF_LE(fn->parent_directory) != dir_ni->mft_no)
			continue;
		if (fn->file_name_length == name_len &&
		    !memcmp(fn->file_name, name,
			    name_len * sizeof(__le16))) {
			named = kmemdup(fn, fn_len, GFP_NOFS);
			named_len = fn_len;
			if (!named)
				err = -ENOMEM;
		} else {
			partner = kmemdup(fn, fn_len, GFP_NOFS);
			partner_len = fn_len;
			if (!partner)
				err = -ENOMEM;
		}
	}
	ntfs_attr_put_search_ctx(ctx);
	if (!named) {
		kfree(partner);
		return err ? err : -ENOENT;
	}
	if (named->file_name_type != FILE_NAME_WIN32 &&
	    named->file_name_type != FILE_NAME_DOS) {
		kfree(named);
		kfree(partner);
		return 0;
	}
	if (partner &&
	    ((named->file_name_type == FILE_NAME_WIN32 &&
	      partner->file_name_type != FILE_NAME_DOS) ||
	     (named->file_name_type == FILE_NAME_DOS &&
	      partner->file_name_type != FILE_NAME_WIN32))) {
		/* Preflight rejects this; corruption if reached. */
		kfree(named);
		kfree(partner);
		return -EINVAL;
	}

	/* Stage the flip before the partner-delete staging
	 * (option (b)); a staging failure aborts and the unpair
	 * proceeds unjournaled. */
	if (jt) {
		err = ntfs_journal_rename_stage_name_flip(jt, ni, dir_ni,
							  named,
							  named_len);
		if (err) {
			ntfs_journal_unlink_abort(jt);
			jt = NULL;
			if (jtp)
				*jtp = NULL;
			err = 0;
		}
	}

	if (partner) {
		struct mft_record *ni_mrec = NULL;

		if (jt) {
			err = ntfs_journal_unlink_stage_index(jt, dir_ni,
							      partner,
							      partner_len);
			if (err) {
				ntfs_journal_unlink_abort(jt);
				jt = NULL;
				if (jtp)
					*jtp = NULL;
				err = 0;
			}
		}
		if (ntfs_test_fail_unpair_partner_remove) {
			ntfs_test_fail_unpair_partner_remove = 0;
			err = -ENOSPC;
		} else {
			err = ntfs_index_remove(dir_ni, partner,
						partner_len);
		}
		if (err)
			goto out;
		/* Partner entry gone: remove its $FILE_NAME. */
		ctx = ntfs_attr_get_search_ctx(ni, NULL);
		if (!ctx) {
			err = -ENOMEM;
			goto flip_out;
		}
		err = -ENOENT;
		while (!ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0,
					 CASE_SENSITIVE, 0, NULL, 0,
					 ctx)) {
			struct file_name_attr *fn =
				(struct file_name_attr *)((u8 *)ctx->attr +
				le16_to_cpu(ctx->attr->data.resident.value_offset));

			if (MREF_LE(fn->parent_directory) !=
				    dir_ni->mft_no ||
			    fn->file_name_type != partner->file_name_type ||
			    fn->file_name_length !=
				    partner->file_name_length ||
			    memcmp(fn->file_name, partner->file_name,
				   partner->file_name_length *
					   sizeof(__le16)))
				continue;
			if (jt) {
				int serr = ntfs_journal_unlink_stage_attr(
						jt, ni, ctx);

				if (serr) {
					ntfs_journal_unlink_abort(jt);
					jt = NULL;
					if (jtp)
						*jtp = NULL;
				}
			}
			err = ntfs_attr_record_rm(ctx);
			if (!err) {
				ni_mrec = ctx->base_mrec ?
					ctx->base_mrec : ctx->mrec;
				ni_mrec->link_count = cpu_to_le16(
					le16_to_cpu(ni_mrec->link_count) - 1);
				if (!S_ISDIR(VFS_I(ni)->i_mode))
					drop_nlink(VFS_I(ni));
				mark_mft_record_dirty(ni);
			}
			break;
		}
		ntfs_attr_put_search_ctx(ctx);
		if (err)
			goto flip_out;
		if (jt && ni_mrec->link_count) {
			err = ntfs_journal_unlink_stage_list_shrink(jt,
								    ni);
			if (err) {
				ntfs_journal_unlink_abort(jt);
				jt = NULL;
				if (jtp)
					*jtp = NULL;
				err = 0;
			}
		}
	}
	err = ntfs_name_stands_alone(ni, dir_ni, named, named_len);
	goto out;
flip_out:
	/* Partner entry gone but its attribute stands: flip the
	 * survivor so the target keeps one POSIX name, then
	 * report the failure. */
	if (ntfs_name_stands_alone(ni, dir_ni, named, named_len))
		ntfs_error(dir_ni->vol->sb,
			   "Failed to make ntfs inode(%llu) name stand alone. Leaving inconsistent metadata. Run chkdsk.\n",
			   ni->mft_no);
out:
	kfree(named);
	kfree(partner);
	return err;
}

/* PORT: super.c installs this; the port exports nothing over NFS. */
const struct export_operations ntfs_export_ops = { 0 };

/*
 * PORT: the kernel's dentry based inode_operations (ntfs_create, ntfs_unlink,
 * ntfs_mkdir, ntfs_rmdir, ntfs_rename, ntfs_symlink, ntfs_mknod, ntfs_link)
 * and the NFS export operations are replaced by the name based entry points
 * below. They keep the kernel's locking and on-disk logic (__ntfs_create,
 * ntfs_delete, __ntfs_link) unchanged.
 */

/*
 * ntfs_vfs_validate_uname - apply the mount's name policy
 *
 * Unless the volume was mounted with NTFS_MOUNT_ALLOW_WINDOWS_ILLEGAL (which
 * clears NVolCheckWindowsNames), reject characters and reserved names that
 * Windows refuses (docs/PORTING.md §6).
 */
int ntfs_vfs_validate_uname(struct ntfs_volume *vol, const __le16 *uname, int len)
{
	if (len <= 0 || len > NTFS_MAX_NAME_LEN)
		return len <= 0 ? -EINVAL : -ENAMETOOLONG;
	if (!NVolCheckWindowsNames(vol))
		return 0;
	return ntfs_check_bad_windows_name(vol, uname, len);
}

/* Convert @name to Unicode (ntfs_name_cache allocation), optionally
 * validating it. Returns the length in Unicode characters or -errno. */
static int ntfs_vfs_uname(struct ntfs_volume *vol, const char *name, int len,
		__le16 **uname, bool check)
{
	int uname_len, err;

	uname_len = ntfs_nlstoucs(vol, name, len, uname, NTFS_MAX_NAME_LEN);
	if (uname_len < 0) {
		/* PORT (upstream 35e041b): the caller's mistake, so
		 * nothing for ntfs_error(). */
		if (uname_len != -ENAMETOOLONG)
			ntfs_debug("Failed to convert name to Unicode.");
		return uname_len;
	}
	if (check) {
		err = ntfs_vfs_validate_uname(vol, *uname, uname_len);
		if (err) {
			kmem_cache_free(ntfs_name_cache, *uname);
			*uname = NULL;
			return err;
		}
	}
	return uname_len;
}

/*
 * Round 306 test hook (see vfs.h): flip one existing name's
 * $FILE_NAME type in place so a test can build a WIN32+DOS
 * pair from two hard links. Unjournaled; the test syncs after.
 */
int ntfs_test_set_name_type(struct inode *dir, const char *name,
			    int len, int type)
{
	struct ntfs_volume *vol = NTFS_SB(dir->i_sb);
	struct inode *vi;
	struct ntfs_attr_search_ctx *ctx;
	__le16 *uname;
	int uname_len, err;

	uname_len = ntfs_vfs_uname(vol, name, len, &uname, false);
	if (uname_len < 0)
		return uname_len;
	vi = ntfs_lookup_uname(dir, uname, uname_len);
	if (IS_ERR(vi)) {
		kmem_cache_free(ntfs_name_cache, uname);
		return PTR_ERR(vi);
	}
	mutex_lock_nested(&NTFS_I(vi)->mrec_lock,
			  NTFS_INODE_MUTEX_NORMAL);
	ntfs_parent_mrec_lock(NTFS_I(dir), NTFS_INODE_MUTEX_PARENT);
	ctx = ntfs_attr_get_search_ctx(NTFS_I(vi), NULL);
	err = -ENOENT;
	if (ctx) {
		while (!ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0,
					 CASE_SENSITIVE, 0, NULL, 0,
					 ctx)) {
			struct file_name_attr *fn =
				(struct file_name_attr *)((u8 *)ctx->attr +
				le16_to_cpu(ctx->attr->data.resident.value_offset));

			if (MREF_LE(fn->parent_directory) !=
				    NTFS_I(dir)->mft_no ||
			    fn->file_name_length != uname_len ||
			    memcmp(fn->file_name, uname,
				   uname_len * sizeof(__le16)))
				continue;
			err = ntfs_set_name_type(NTFS_I(vi), NTFS_I(dir),
					fn,
					le32_to_cpu(ctx->attr->data.resident.value_length),
					(u8)type);
			break;
		}
		ntfs_attr_put_search_ctx(ctx);
	} else {
		err = -ENOMEM;
	}
	ntfs_parent_mrec_unlock(NTFS_I(dir));
	mutex_unlock(&NTFS_I(vi)->mrec_lock);
	iput(vi);
	kmem_cache_free(ntfs_name_cache, uname);
	return err;
}

static void ntfs_vfs_set_dirty(struct ntfs_volume *vol)
{
	if (!(vol->vol_flags & VOLUME_IS_DIRTY))
		ntfs_set_volume_flags(vol, VOLUME_IS_DIRTY);
}

/*
 * Does @target, resolved from @dir the way a POSIX caller means it, name an
 * existing directory on this volume?
 *
 * PORT: decides whether a symlink is written as a DIRECTORY record. Windows has
 * two kinds of symlink and demands the choice at creation (mklink vs mklink
 * /D); POSIX has one and the target's type is incidental. A file-type link
 * whose target is a directory works on Windows -- it is followed -- but lists
 * as <SYMLINK> rather than <SYMLINKD>, and `cd` through it from cmd fails. So,
 * as WSL's DrvFs does (release notes, build 17046: "the link target must be
 * relative, must not cross any mount points or symlinks, and must exist"),
 * resolve the target now and, if it is a directory here, write the record
 * Windows would have written.
 *
 * Deliberately conservative: relative targets only, no component may itself
 * be a link, and anything unresolvable means "file-type", which is what every
 * open implementation writes today. A link created before its target (tar,
 * git checkout, cp -R ordering) will therefore be file-type, and a later
 * rename of the target is not tracked -- Windows does not track it either.
 */
static bool symlink_target_is_dir_here(struct inode *dir, const char *target)
{
	struct inode *cur, *next;
	const char *p = target, *e;
	bool result;
	int hops = 0;

	if (!target || !*target || *target == '/')
		return false;
	cur = igrab(dir);
	if (!cur)
		return false;
	while (*p && hops++ < 256) {
		int clen;

		while (*p == '/')
			p++;
		if (!*p)
			break;
		e = strchr(p, '/');
		clen = e ? (int)(e - p) : (int)strlen(p);
		if (clen == 1 && p[0] == '.') {
			p += clen;
			continue;
		}
		if (clen == 2 && p[0] == '.' && p[1] == '.') {
			u64 pino = ntfs_vfs_parent_ino(cur);

			next = NULL;
			if (pino != (u64)-1 && pino != cur->i_ino) {
				next = ntfs_iget(cur->i_sb, pino);
				if (IS_ERR(next))
					next = NULL;
			}
		} else {
			next = ntfs_vfs_lookup(cur, p, clen);
			if (IS_ERR(next))
				next = NULL;
		}
		iput(cur);
		if (!next)
			return false;
		/* a link along the way: WSL's "must not cross any symlinks" */
		if (S_ISLNK(next->i_mode)) {
			iput(next);
			return false;
		}
		cur = next;
		p += clen;
	}
	result = S_ISDIR(cur->i_mode);
	iput(cur);
	return result;
}

/*
 * ntfs_vfs_create - create a file, directory or symlink
 * @dir:	parent directory inode
 * @name/@len:	name (UTF-8)
 * @mode:	S_IFREG | S_IFDIR | S_IFLNK plus permission bits
 * @target:	symlink target (NUL-terminated) for S_IFLNK, else NULL
 *
 * Return the new, referenced inode or an ERR_PTR().
 */
struct inode *ntfs_vfs_create(struct inode *dir, const char *name, int len,
		umode_t mode, const char *target)
{
	bool dir_link = false;
	struct ntfs_volume *vol = NTFS_SB(dir->i_sb);
	struct ntfs_inode *ni;
	struct inode *vi;
	__le16 *uname, *utarget = NULL;
	int uname_len, utarget_len = 0;

	if (NVolShutdown(vol))
		return ERR_PTR(-EIO);

	uname_len = ntfs_vfs_uname(vol, name, len, &uname, true);
	if (uname_len < 0)
		return ERR_PTR(uname_len);

	if (S_ISLNK(mode)) {
		utarget_len = ntfs_nlstoucs(vol, target, strlen(target),
					    &utarget, PATH_MAX);
		if (utarget_len < 0) {
			if (utarget_len != -ENAMETOOLONG)
				ntfs_error(vol->sb, "Failed to convert target name to Unicode.");
			kmem_cache_free(ntfs_name_cache, uname);
			return ERR_PTR(utarget_len);
		}
	}

	ntfs_vfs_set_dirty(vol);

	/*
	 * A symlink whose target is an existing directory on this volume, and
	 * which will get the native tag anyway, is written as a directory
	 * record -- Windows' <SYMLINKD>. See symlink_target_is_dir_here().
	 */
	dir_link = S_ISLNK(mode) && !NVolWslSymlinks(vol) &&
		   ntfs_symlink_target_is_windows_safe(utarget, utarget_len) &&
		   ntfs_win_symlink_fits(utarget_len) &&
		   symlink_target_is_dir_here(dir, target);

	ni = __ntfs_create(NULL, dir, uname, uname_len, mode, 0, utarget,
			   utarget_len, dir_link);
	kmem_cache_free(ntfs_name_cache, uname);
	kvfree(utarget);
	if (IS_ERR(ni))
		return ERR_CAST(ni);

	vi = VFS_I(ni);
	if (S_ISLNK(mode))
		vi->i_size = strlen(target);
	/* d_instantiate_new() in the kernel: publish the inode. */
	unlock_new_inode(vi);
	return vi;
}

/*
 * ntfs_vfs_unlink - remove a name (unlink or rmdir)
 *
 * Locking: caller holds the directory's i_rwsem.
 */
int ntfs_vfs_unlink(struct inode *dir, const char *name, int len, bool rmdir)
{
	struct ntfs_volume *vol = NTFS_SB(dir->i_sb);
	struct inode *vi;
	struct ntfs_journal_unlink *ut = NULL;
	__le16 *uname;
	int uname_len, err;
	/* Round 258: the delete mutated but no journal transaction
	 * committed (begin failed, or a staging failure aborted it
	 * inside ntfs_delete — e.g. a $FILE_NAME in an extent
	 * record). The op-end force-write below lands it, the
	 * rename gate's shape (round 257); without it a crash
	 * after the unlink returned replayed to ntfsck 4. */
	bool unjournaled = false;
	/* Round 306: ntfs_delete failed after possibly mutating
	 * (the DOS half of a pair gone, the WIN32 survivor flipped
	 * to POSIX by stands-alone) with the transaction aborted —
	 * force-write lands the live state, the rename gate's
	 * mutated-and-unjournaled shape. */
	bool delete_failed = false;
	bool file_locked = false;

	if (NVolShutdown(vol))
		return -EIO;

	/* No name policy check: names made elsewhere must be removable.
	 * The lookup replaces @uname with the stored spelling, which is
	 * what ntfs_delete() and its journal staging have to work with
	 * (upstream 35e041b, finding 40). */
	uname_len = ntfs_vfs_uname(vol, name, len, &uname, false);
	if (uname_len < 0)
		return uname_len;

	vi = ntfs_lookup_uname(dir, uname, uname_len);
	if (IS_ERR(vi)) {
		kmem_cache_free(ntfs_name_cache, uname);
		return PTR_ERR(vi);
	}
	if (rmdir && !S_ISDIR(vi->i_mode)) {
		err = -ENOTDIR;
		goto out;
	}
	if (!rmdir && S_ISDIR(vi->i_mode)) {
		err = -EISDIR;
		goto out;
	}
	/*
	 * PORT-EXTRA: the upstream VFS refuses to unlink an immutable
	 * inode unconditionally; this port has no such VFS, so the flag
	 * itself is the gate. The old NVolSysImmutable() condition is
	 * dropped: nothing in the port ever passes the sys_immutable
	 * option, so the gate made this check (and the flag-setting in
	 * ntfs_read_locked_inode) dead code, and system files stayed
	 * deletable by default.
	 */
	if (vi->i_flags & S_IMMUTABLE) {
		err = -EPERM;
		goto out;
	}

	ntfs_vfs_set_dirty(vol);

	/*
	 * PORT (upstream a4144ca, finding 43): the names are in the
	 * file's own MFT record, next to its data and attributes, so
	 * a change of names takes the file's i_rwsem as well, after
	 * the directory's. Without it a rename/unlink could move
	 * things about in the record while a write or a setxattr did
	 * the same, and the record came out damaged.
	 */
	inode_lock(vi);
	file_locked = true;

	/*
	 * PORT: journal the unlink (docs/JOURNAL-DESIGN.md Phase 3).
	 * Begin before the mrec locks: the lock order is log_txn_lock
	 * then mrec_lock, as in __ntfs_create. A begin failure is not
	 * an unlink failure — the driver unlinked unjournaled for
	 * years — so warn and proceed unjournaled. The locks are taken
	 * here, not inside ntfs_delete, so they stay held across the
	 * commit: a concurrent unjournaled mutation of the directory
	 * between the delete and the commit could shift the staged
	 * index entry's offset. Rename's ntfs_delete calls pass NULL
	 * and are unaffected.
	 */
	err = ntfs_journal_unlink_begin(vol, &ut);
	if (err)
		ntfs_warning(vol->sb,
			   "journal begin failed (%d); unlinking unjournaled.\n",
			   err);

	mutex_lock_nested(&NTFS_I(vi)->mrec_lock, NTFS_INODE_MUTEX_NORMAL);
	ntfs_parent_mrec_lock(NTFS_I(dir), NTFS_INODE_MUTEX_PARENT);
	err = ntfs_delete(NTFS_I(vi), NTFS_I(dir), uname, uname_len, false,
			  &ut);
	if (err) {
		delete_failed = true;
		if (ut)
			ntfs_journal_unlink_abort(ut);
		goto out_unlock;
	}
	if (!ut)
		unjournaled = true;
	if (ut) {
		err = ntfs_journal_unlink_commit(ut, NTFS_I(vi),
						 NTFS_I(dir));
		/* Commit consumed the transaction either way. */
		ut = NULL;
		if (err) {
			/*
			 * The log could not take the transaction: the
			 * in-memory unlink stands, but the volume is
			 * suspect — mark it, as every other metadata
			 * I/O failure does. The next mount replays the
			 * partial transaction's undo and restores the
			 * file, which is the correct outcome for a
			 * failed unlink.
			 */
			NVolSetErrors(vol);
			goto out_unlock;
		}
	}

	inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
	mark_inode_dirty(dir);
	inode_set_ctime_to_ts(vi, inode_get_ctime(dir));
	if (vi->i_nlink)
		mark_inode_dirty(vi);
out_unlock:
	ntfs_parent_mrec_unlock(NTFS_I(dir));
	mutex_unlock(&NTFS_I(vi)->mrec_lock);
	/* Attribute inodes go after the mrec_locks (upstream 21856f2). */
	ntfs_cleanup_deleted_inode(NTFS_I(vi));
	if ((!err && unjournaled) || delete_failed) {
		if (ntfs_test_pre_force_write_hook)
			ntfs_test_pre_force_write_hook();
		ntfs_rename_force_write(vol, vi, dir, NULL, NULL);
	}
out:
	kmem_cache_free(ntfs_name_cache, uname);
	if (file_locked)
		inode_unlock(vi);
	iput(vi);
	/* The evict at iput frees the record and clusters, dirtying
	 * the bitmap clears; flush them again (round 257's shape).
	 * A target still open elsewhere evicts later, outside this
	 * flush — a leak-only window, as in rename. */
	if ((!err && unjournaled) || delete_failed)
		ntfs_rename_force_write(vol, NULL, NULL, NULL, NULL);
	return err;
}

/*
 * ntfs_vfs_link - create a hard link @name in @dir to inode @vi
 *
 * Locking: caller holds @dir's i_rwsem.
 *
 * PORT (round 270, R261 phase 4): journal the link through the
 * rename machinery — the unlink carrier, the destination-index
 * snapshot inside __ntfs_link, stage_link, and the rename commit
 * with the directory as both parents and no replaced target.
 * Before this the link was wholly unjournaled with no force-write:
 * a spill/split link whose directory side reached disk ahead of
 * the file record (an fsync of the directory, writeback order)
 * replayed to ntfsck errors with the new name -EIO. Shapes the
 * staging cannot describe (listed file, validator-rejected split,
 * resident-list spill) abort and proceed unjournaled behind the
 * round-257/203 force-write gate shape, exactly as rename.
 */
int ntfs_vfs_link(struct inode *vi, struct inode *dir, const char *name, int len)
{
	struct ntfs_volume *vol = NTFS_SB(vi->i_sb);
	struct ntfs_inode *ni = NTFS_I(vi), *dir_ni = NTFS_I(dir);
	struct ntfs_journal_unlink *ut = NULL;
	__le16 *uname;
	int uname_len, err;
	int extents_before = 0, extents_dir_before = 0;
	bool op_allocated = false;
	bool mutated = false;
	bool journaled_commit = false;

	if (NVolShutdown(vol))
		return -EIO;
	/* PORT: a junction or directory symlink presents as S_IFLNK but is a
	 * directory RECORD, and NTFS forbids hard-linking one of those. Check
	 * the record, not the presented mode. */
	if (S_ISDIR(vi->i_mode) || NInoDirRecord(NTFS_I(vi)))
		return -EPERM;
	if (vi->i_sb != dir->i_sb)
		return -EXDEV;

	uname_len = ntfs_vfs_uname(vol, name, len, &uname, true);
	if (uname_len < 0)
		return uname_len;

	ntfs_vfs_set_dirty(vol);

	/* The file's i_rwsem, after the directory's (finding 43). */
	inode_lock(vi);

	/* Begin before the mrec locks: log_txn_lock then mrec_lock,
	 * as in rename. A begin failure is not a link failure. */
	err = ntfs_journal_unlink_begin(vol, &ut);
	if (err)
		ntfs_warning(vol->sb,
			   "journal begin failed (%d); linking unjournaled.\n",
			   err);
	extents_before = ntfs_count_extents(ni);
	extents_dir_before = ntfs_count_extents(dir_ni);

	mutex_lock_nested(&ni->mrec_lock, NTFS_INODE_MUTEX_NORMAL);
	ntfs_parent_mrec_lock(dir_ni, NTFS_INODE_MUTEX_PARENT);
	err = __ntfs_link(ni, dir_ni, uname, uname_len, &ut);
	if (!err)
		mutated = true;
	/* Capture the ledger while it is still live: the snapshot
	 * abort inside __ntfs_link ends it early, and that shape is
	 * covered by the mutated-and-unjournaled gate below. */
	if (ut)
		op_allocated = ntfs_alloc_ledger_count(vol) > 0;
	if (!err && ut) {
		err = ntfs_journal_rename_stage_link(ut, ni, dir_ni,
						     uname, uname_len);
		if (err) {
			ntfs_journal_unlink_abort(ut);
			ut = NULL;
			err = 0;
		}
	}
	/* Round 271: no old-name delete follows a hard link, so
	 * the final list stage no-ops; call it anyway so the
	 * carrier's list state is always closed out the same
	 * way. */
	if (!err && ut) {
		err = ntfs_journal_rename_stage_list_final(ut, ni);
		if (err) {
			ntfs_journal_unlink_abort(ut);
			ut = NULL;
			err = 0;
		}
	}
	if (ut)
		op_allocated = op_allocated ||
			ntfs_alloc_ledger_count(vol) > 0;
	if (ut) {
		if (err) {
			ntfs_journal_unlink_abort(ut);
		} else {
			err = ntfs_journal_rename_commit(ut, ni, dir_ni,
							 dir_ni, NULL);
			if (err)
				NVolSetErrors(vol);
			else
				journaled_commit = true;
		}
		/* Commit consumed the transaction either way. */
		ut = NULL;
	}
	if (err) {
		ntfs_parent_mrec_unlock(dir_ni);
		mutex_unlock(&ni->mrec_lock);
		pr_err("failed to create link, err = %d\n", err);
		goto out_fw;
	}

	inode_inc_iversion(dir);
	simple_inode_init_ts(dir);
	mark_inode_dirty(dir);

	inode_inc_iversion(vi);
	inode_set_ctime_current(vi);
	mark_inode_dirty(vi);

	ntfs_parent_mrec_unlock(dir_ni);
	mutex_unlock(&ni->mrec_lock);
out_fw:
	/* Round-257/203 gate shape (see __ntfs_vfs_rename): an
	 * unjournaled mutated link, or one that allocated, lands
	 * before the link returns and forgets any compensating
	 * transaction the abort appended. A journaled plain link
	 * does not fire it. */
	if (ntfs_count_extents(ni) > extents_before ||
	    ntfs_count_extents(dir_ni) > extents_dir_before ||
	    op_allocated ||
	    (mutated && !journaled_commit)) {
		if (ntfs_test_pre_force_write_hook)
			ntfs_test_pre_force_write_hook();
		ntfs_rename_force_write(vol, vi, dir, NULL, NULL);
	}
	inode_unlock(vi);
	kmem_cache_free(ntfs_name_cache, uname);
	return err;
}

/*
 * Lock-order test hook (round 77, D15). See core/vfs/vfs.h:
 * called after each mrec_lock take in __ntfs_vfs_rename() and
 * after the child lock in both fsyncs, with a site tag. NULL
 * unless a test installs a rendezvous callback.
 */
void (*ntfs_test_lock_hook)(const char *site) = NULL;

/*
 * Reparent-resize test hook (round 79, E17). See core/vfs/vfs.h:
 * called in ntfs_ir_reparent() when the resident-value resize
 * fails, with the $INDEX_ROOT header as it stands at that moment.
 * NULL unless a test installs a recording callback.
 */
void (*ntfs_test_reparent_resize_hook)(unsigned int index_length,
		unsigned int allocated_size, unsigned int value_length) = NULL;

/*
 * __ntfs_vfs_rename - the kernel's ntfs_rename() without dentries
 * @new_inode:	inode currently at the target name, or NULL
 */
static int __ntfs_vfs_rename(struct inode *old_dir, struct inode *old_inode,
		__le16 *uname_old, int old_name_len,
		struct inode *new_dir, struct inode *new_inode,
		__le16 *uname_new, int new_name_len,
		bool *unjournaled_out)
{
	int err = 0;
	int is_dir;
	bool new_dir_first = false;
	struct super_block *sb = old_dir->i_sb;
	struct ntfs_volume *vol = NTFS_SB(old_dir->i_sb);
	struct ntfs_inode *old_ni, *new_ni = NULL;
	struct ntfs_inode *old_dir_ni = NTFS_I(old_dir), *new_dir_ni = NTFS_I(new_dir);
	/* The journal transaction, when one is open: the target's
	 * removal, the link and the old name's removal stage into it
	 * through ntfs_delete and ntfs_journal_rename_stage_link.
	 * Staging failures abort it (and the rename proceeds
	 * unjournaled, as before Phase 2) instead of failing the
	 * rename. One transaction per __ntfs_vfs_rename call: a
	 * case-only rename goes through a temporary name in two
	 * calls, so it writes two transactions. */
	struct ntfs_journal_unlink *ut = NULL;
	/* Round 203: the extent counts before the mutation, the
	 * force-write trigger's begin side (the xattr shape, round 107,
	 * G42 — ntfs_count_extents needs a non-NULL ntfs_inode, so the
	 * target count is 0 when there is no target); and whether this
	 * op allocated anything ($MFT records or clusters), read off the
	 * live ledger just before the transaction closes (below). */
	int extents_old_before = 0, extents_old_dir_before = 0;
	int extents_new_dir_before = 0;
	bool op_allocated = false;
	/* Round 257: whether the rename mutated anything (target
	 * deleted or link added) and whether it stands journaled
	 * (transaction committed). A mutated rename that stands
	 * unjournaled — begin failed, a snapshot/staging failure
	 * aborted the transaction (a split of the destination
	 * index, a listed moved file, a resident-list spill —
	 * round 266 journals the plain $INDEX_ALLOCATION Add and
	 * the extent-root destination, round 267 the spill), or
	 * the commit failed —
	 * force-writes at op end below, the
	 * round-236-239 gate shape. Without it the dirty index
	 * block, records and bitmaps flush in writeback order,
	 * and the replaced target's evict free (synchronous)
	 * lands first: a crash then leaves the index pointing
	 * at the freed record (ntfsck 4, lookup -ENOENT). */
	bool mutated = false;
	bool journaled_commit = false;
	/* Round 305 (R302 phase 2): rename-over handover state. */
	struct file_name_attr *new_fn = NULL;
	int new_fn_len = 0;
	u64 old_mref = 0;
	bool handover = false;
	bool replaced = false;

	old_ni = NTFS_I(old_inode);

	/*
	 * D15 (upstream eb94f5a41a19, "ntfs: fix mrec_lock ABBA deadlock
	 * in rename"): resolve the existing target inode and the
	 * directory order before taking any lock. The old order took
	 * old_dir before the target inode / target dir, while fsync
	 * takes child before parent — a deadlock when rename holds
	 * the old directory and fsync holds the target. The target
	 * inode is therefore locked before any directory lock, and
	 * for a cross-directory rename the target parent is locked
	 * before the source parent exactly when it descends from it
	 * (so the directory order follows the fsync child -> parent
	 * direction); otherwise the source parent stays first.
	 * The walk is valid because renames are serialized by the
	 * caller (api.c: rename_mutex + both directories' i_rwsem),
	 * so the parent chain cannot change under us. A walk error
	 * falls back to the old directory order: the result is an
	 * ordering hint, not a correctness gate, and failing a
	 * rename that would have succeeded is worse than keeping
	 * the old order for a volume that is already unreadable.
	 */
	if (new_inode)
		new_ni = NTFS_I(new_inode);
	if (old_dir != new_dir) {
		int r = ntfs_vfs_is_subdir(new_dir, old_dir_ni->mft_no);

		if (r > 0)
			new_dir_first = true;
	}

	/*
	 * PORT-EXTRA: same reasoning as ntfs_vfs_unlink() above — the
	 * upstream VFS refuses to rename an immutable inode (or rename
	 * over one) and this port has no such VFS. Checked before any
	 * lock is taken, so a plain return is safe here.
	 */
	if (IS_IMMUTABLE(old_inode) ||
	    (new_inode && IS_IMMUTABLE(new_inode)))
		return -EPERM;

	/*
	 * PORT: journal the rename (docs/JOURNAL-DESIGN.md Phase 3).
	 * Begin before the mrec locks: the lock order is log_txn_lock
	 * then mrec_lock, as in __ntfs_create and ntfs_vfs_unlink. A
	 * begin failure is not a rename failure — the driver renamed
	 * unjournaled for years — so warn and proceed unjournaled.
	 * The commit runs at err_out, before the unlocks, so the
	 * locks stay held across it: a concurrent unjournaled
	 * mutation of either directory between the last staged
	 * sub-mutation and the commit could shift a staged index
	 * entry's offset.
	 */
	err = ntfs_journal_unlink_begin(vol, &ut);
	if (err)
		ntfs_warning(vol->sb,
			   "journal begin failed (%d); renaming unjournaled.\n",
			   err);
	/* Round 203: the extent counts before the mutation (see the
	 * declaration above). Read after the begin, before any lock is
	 * taken or anything mutates; the begin itself mutates no inode.
	 * The target is not compared after the op — it is being removed,
	 * so its count can only shrink — but its record still lands in
	 * the force-write below. */
	extents_old_before = ntfs_count_extents(old_ni);
	extents_old_dir_before = ntfs_count_extents(old_dir_ni);
	extents_new_dir_before = ntfs_count_extents(new_dir_ni);

	/* Round 271: renaming over another link of the same
	 * listed file deletes a $FILE_NAME from the moved record
	 * before the link snapshot, shrinking its
	 * $ATTRIBUTE_LIST unstaged; the snapshot would then
	 * describe a list state the on-disk record never held,
	 * and the staged grow would replay against the wrong
	 * layout. Fail closed to the round-257 force-write, as
	 * every listed moved file did before this round. */
	if (ut && new_ni == old_ni &&
	    (NInoAttrList(old_ni) || old_ni->attr_list)) {
		ntfs_journal_unlink_abort(ut);
		ut = NULL;
	}

	/*
	 * D15 lock order (upstream eb94f5a41a19): old inode, then the
	 * existing target inode, then the directories — target parent
	 * first when it descends from the source parent, else source
	 * parent first. This is the fsync child -> parent direction
	 * on every pair, so rename cannot deadlock against fsync.
	 * See docs/D15-MREC-LOCK-ABBA-DESIGN.md §5/§6.
	 */
	mutex_lock_nested(&old_ni->mrec_lock, NTFS_INODE_MUTEX_NORMAL);
	if (ntfs_test_lock_hook)
		ntfs_test_lock_hook("rename:old_ni");
	if (new_ni) {
		mutex_lock_nested(&new_ni->mrec_lock, NTFS_INODE_MUTEX_NORMAL_2);
		if (ntfs_test_lock_hook)
			ntfs_test_lock_hook("rename:new_ni");
	}

	if (old_dir == new_dir) {
		ntfs_parent_mrec_lock(old_dir_ni, NTFS_INODE_MUTEX_PARENT);
	} else if (new_dir_first) {
		ntfs_parent_mrec_lock(new_dir_ni, NTFS_INODE_MUTEX_PARENT);
		ntfs_parent_mrec_lock(old_dir_ni, NTFS_INODE_MUTEX_PARENT_2);
	} else {
		ntfs_parent_mrec_lock(old_dir_ni, NTFS_INODE_MUTEX_PARENT);
		ntfs_parent_mrec_lock(new_dir_ni, NTFS_INODE_MUTEX_PARENT_2);
	}
	if (ntfs_test_lock_hook)
		ntfs_test_lock_hook("rename:old_dir");
	if (old_dir != new_dir && ntfs_test_lock_hook)
		ntfs_test_lock_hook("rename:new_dir");

	if (NInoBeingDeleted(old_ni) || NInoBeingDeleted(old_dir_ni) ||
	    (new_ni && NInoBeingDeleted(new_ni)) ||
	    (old_dir != new_dir && NInoBeingDeleted(new_dir_ni))) {
		err = -ENOENT;
		goto err_out;
	}

	is_dir = S_ISDIR(old_inode->i_mode);

	if (new_inode && is_dir) {
		struct mft_record *ni_mrec;

		ni_mrec = map_mft_record(NTFS_I(new_inode));
		if (IS_ERR(ni_mrec)) {
			err = -EIO;
			goto err_out;
		}
		err = ntfs_check_empty_dir(NTFS_I(new_inode), ni_mrec);
		unmap_mft_record(NTFS_I(new_inode));
		if (err)
			goto err_out;
	}

	if (new_inode) {
		/*
		 * PORT (round 305, R302 phase 2; paired targets
		 * round 306, phase 3): preflight decides the
		 * rename-over order before any mutation. An
		 * eligible target takes the handover order below —
		 * every space-needing step first, the target entry
		 * changes hands last — so a full-volume failure
		 * leaves the target intact. Ineligible shapes (same
		 * inode, zero link count, unlocatable entry, other
		 * names in the directory) keep the legacy
		 * delete-first order.
		 */
		err = rename_over_prepare(old_ni, new_ni, new_dir_ni,
					  uname_new, new_name_len,
					  &new_fn, &new_fn_len,
					  &old_mref);
		if (err < 0)
			goto err_out;
		handover = err == 1;
		err = 0;
	}

	if (handover) {
		struct mft_record *old_mrec;

		/* Snapshot the moved file's $ATTRIBUTE_LIST before
		 * the attribute add grows it (round 271); no
		 * destination-index snapshot — there is no index
		 * Add to diff. */
		if (ut && ntfs_journal_rename_snapshot_link_attr(ut,
								old_ni)) {
			ntfs_journal_unlink_abort(ut);
			ut = NULL;
		}
		mutated = true;
		err = ntfs_attr_add(old_ni, AT_FILE_NAME, AT_UNNAMED, 0,
				    (u8 *)new_fn, new_fn_len);
		if (err) {
			/* Nothing else has mutated: the target is
			 * intact and the source stands under its
			 * old name. A full volume is not a
			 * filesystem error (round 300). */
			if (err != -ENOSPC)
				ntfs_error(sb, "Failed to add FILE_NAME attribute.\n");
			goto err_out;
		}
		old_mrec = map_mft_record(old_ni);
		if (IS_ERR(old_mrec)) {
			err = -EIO;
			if (rename_over_rollback_attr(old_ni, new_dir_ni,
						      uname_new,
						      new_name_len))
				ntfs_error(sb, "Rollback failed. Leaving inconsistent metadata.\n");
			goto err_out;
		}
		old_mrec->link_count =
			cpu_to_le16(le16_to_cpu(old_mrec->link_count) + 1);
		if (!S_ISDIR(old_inode->i_mode))
			inc_nlink(old_inode);
		mark_mft_record_dirty(old_ni);
		unmap_mft_record(old_ni);

		if (ut) {
			err = ntfs_journal_rename_stage_link_attr(
				ut, old_ni, new_dir_ni, uname_new,
				new_name_len);
			if (err) {
				ntfs_journal_unlink_abort(ut);
				ut = NULL;
				err = 0;
			}
		}

		/* Round 306 (R302 phase 3): reduce a paired target
		 * to one POSIX name — partner removal is the last
		 * space-needing step, and it runs while the target
		 * entry still stands. A failure here rolls back
		 * the attribute add; partner loss on a later
		 * failure is accepted upstream semantics, the
		 * survivor standing POSIX and deletable. */
		err = ntfs_unpair_name(new_ni, new_dir_ni, uname_new,
				       new_name_len, &ut);
		if (err) {
			if (err != -ENOSPC)
				ntfs_error(sb, "Failed to unpair replaced ntfs inode(%llu), err : %d\n",
						new_ni->mft_no, err);
			if (rename_over_rollback_attr(old_ni, new_dir_ni,
						      uname_new,
						      new_name_len))
				ntfs_error(sb, "Rollback failed. Leaving inconsistent metadata.\n");
			goto err_out;
		}

		err = ntfs_delete(old_ni, old_dir_ni, uname_old,
				  old_name_len, false, &ut);
		if (err) {
			int err2;

			if (err != -ENOSPC)
				ntfs_error(sb, "Failed to delete old ntfs inode(%llu) in old dir, err : %d\n",
						old_ni->mft_no, err);
			err2 = rename_over_rollback_attr(old_ni,
							 new_dir_ni,
							 uname_new,
							 new_name_len);
			if (err2)
				ntfs_error(sb, "Rollback failed. Leaving inconsistent metadata.\n");
			goto err_out;
		}
	} else {
		if (new_inode) {
			mutated = true;
			err = ntfs_delete(new_ni, new_dir_ni, uname_new,
					  new_name_len, false, &ut);
			if (err)
				goto err_out;
		}

		err = __ntfs_link(old_ni, new_dir_ni, uname_new,
				  new_name_len, &ut);
		if (err)
			goto err_out;
		mutated = true;
		/* Round 203: capture the ledger while it is still live. The
		 * allocations are complete here — stage_link stages only, and
		 * the old-name delete below is removal-only (round 202) — so
		 * this is the count at abort. It must be captured here, not only
		 * at err_out: the stage_link abort path ends the ledger before
		 * err_out runs. (The round-266 snapshot abort inside
		 * __ntfs_link ends it earlier still; the mutated-and-
		 * unjournaled gate below covers that shape.) */
		if (ut)
			op_allocated = ntfs_alloc_ledger_count(vol) > 0;

		/*
		 * PORT: journal the link half (docs/JOURNAL-DESIGN.md Phase 3).
		 * Stage after the link, from the live bytes: the new $FILE_NAME
		 * and the new index entry exist only now. A staging failure
		 * aborts the transaction and the rename proceeds unjournaled —
		 * the link already happened, so the old-name delete below runs
		 * unjournaled too.
		 */
		if (ut) {
			err = ntfs_journal_rename_stage_link(ut, old_ni,
							     new_dir_ni,
							     uname_new,
							     new_name_len);
			if (err) {
				ntfs_journal_unlink_abort(ut);
				ut = NULL;
				err = 0;
			}
		}

		err = ntfs_delete(old_ni, old_dir_ni, uname_old,
				  old_name_len, false, &ut);
		if (err) {
			int err2;

			/* PORT (round 300, upstream 35e041b): -ENOSPC here
			 * leaves both names in place, which the caller can
			 * undo by deleting one; it is not a filesystem
			 * error. */
			if (err != -ENOSPC)
				ntfs_error(sb, "Failed to delete old ntfs inode(%llu) in old dir, err : %d\n",
						old_ni->mft_no, err);
			err2 = ntfs_delete(old_ni, new_dir_ni, uname_new,
					   new_name_len, false, &ut);
			if (err2 && err2 != -ENOSPC)
				ntfs_error(sb, "Failed to delete old ntfs inode in new dir, err : %d\n",
						err2);
			goto err_out;
		}
	}

	/* Round 271: stage the moved file's final
	 * $ATTRIBUTE_LIST state — the old-name delete shrank it
	 * after stage_link staged the growth. A staging failure
	 * aborts and the rename proceeds unjournaled behind the
	 * round-257 force-write. */
	if (ut) {
		err = ntfs_journal_rename_stage_list_final(ut, old_ni);
		if (err) {
			ntfs_journal_unlink_abort(ut);
			ut = NULL;
			err = 0;
		}
	}

	if (handover) {
		/* Allocations are complete (attr add, old delete);
		 * capture the ledger before the handover, whose
		 * staging abort would end it (round 203 shape). */
		if (ut)
			op_allocated = ntfs_alloc_ledger_count(vol) > 0;
		/*
		 * Handover preflight, again after the old-name
		 * delete (a same-directory delete can move the
		 * target entry): the entry must still be locatable
		 * with the right key length and indexed file. A
		 * failure here is corruption class — locks are held
		 * and renames serialised — so restore the old name
		 * unjournaled and roll back the new attribute
		 * (design §3.6).
		 */
		if (!rename_over_entry_ok(new_dir_ni, new_fn,
					  (u32)new_fn_len,
					  new_ni->mft_no)) {
			int err2;

			err = -EIO;
			if (ut) {
				ntfs_journal_unlink_abort(ut);
				ut = NULL;
			}
			err2 = rename_over_restore(old_ni, old_dir_ni,
						   uname_old,
						   old_name_len,
						   new_dir_ni,
						   uname_new,
						   new_name_len);
			if (err2)
				ntfs_error(sb, "Failed to restore old name after rename-over preflight failure. Leaving inconsistent metadata. Run chkdsk.\n");
			goto err_out;
		}
		err = __ntfs_delete(new_ni, new_dir_ni, uname_new,
				    new_name_len, false, &ut,
				    new_fn, old_mref, &replaced);
		if (err) {
			if (!replaced) {
				int err2;

				if (ut) {
					ntfs_journal_unlink_abort(ut);
					ut = NULL;
				}
				err2 = rename_over_restore(old_ni,
							   old_dir_ni,
							   uname_old,
							   old_name_len,
							   new_dir_ni,
							   uname_new,
							   new_name_len);
				if (err2)
					ntfs_error(sb, "Failed to restore old name after rename-over handover failure. Leaving inconsistent metadata. Run chkdsk.\n");
			} else {
				/* The entry changed hands and a tail
				 * step failed live: the rename has
				 * effectively happened, so this is a
				 * volume error, not a clean -errno
				 * (design §3.6). Staging failures
				 * never reach here — they abort
				 * inside __ntfs_delete and the tail
				 * succeeds unjournaled. */
				ntfs_error(sb, "Failed to delete replaced ntfs inode(%llu) after handover, err : %d\n",
						new_ni->mft_no, err);
			}
			goto err_out;
		}
	}

	/* simple_rename_timestamp() */
	{
		struct timespec64 now = inode_set_ctime_current(old_dir);

		inode_set_mtime_to_ts(old_dir, now);
		if (new_dir != old_dir) {
			inode_set_mtime_to_ts(new_dir, now);
			inode_set_ctime_to_ts(new_dir, now);
		}
		inode_set_ctime_to_ts(old_inode, now);
		if (new_inode)
			inode_set_ctime_to_ts(new_inode, now);
	}
	mark_inode_dirty(old_inode);
	mark_inode_dirty(old_dir);
	if (old_dir != new_dir)
		mark_inode_dirty(new_dir);
	if (new_inode)
		mark_inode_dirty(new_inode);

	inode_inc_iversion(new_dir);

err_out:
	kfree(new_fn);
	/* Round 203: the ledger is still live here when ut is non-NULL
	 * (only the stage_link abort path ends it early, and that path's
	 * allocations were captured above), so this covers the
	 * link-failure and target-delete-failure paths too. */
	if (ut)
		op_allocated = op_allocated ||
			ntfs_alloc_ledger_count(vol) > 0;
	/*
	 * PORT: commit the rename transaction (docs/JOURNAL-DESIGN.md
	 * Phase 3), before the unlocks — the locks stay held across
	 * the commit (see the begin comment). On a commit failure the
	 * in-memory rename stands, but the volume is suspect — mark
	 * it, as every other metadata I/O failure does. The next
	 * mount replays the partial transaction's undo and restores
	 * the file under its old name, which is the correct outcome
	 * for a failed rename.
	 */
	if (ut) {
		if (err) {
			ntfs_journal_unlink_abort(ut);
		} else {
			err = ntfs_journal_rename_commit(ut, old_ni,
							 old_dir_ni, new_dir_ni,
							 new_ni);
			if (err)
				NVolSetErrors(vol);
			else
				journaled_commit = true;
		}
		/* Commit consumed the transaction either way. */
		ut = NULL;
	}
	/* D15 unlock order (upstream eb94f5a41a19): directories in
	 * reverse take order, then the target inode, then the old
	 * inode. */
	if (old_dir == new_dir) {
		ntfs_parent_mrec_unlock(old_dir_ni);
	} else if (new_dir_first) {
		ntfs_parent_mrec_unlock(old_dir_ni);
		ntfs_parent_mrec_unlock(new_dir_ni);
	} else {
		ntfs_parent_mrec_unlock(new_dir_ni);
		ntfs_parent_mrec_unlock(old_dir_ni);
	}
	if (new_ni)
		mutex_unlock(&new_ni->mrec_lock);
	mutex_unlock(&old_ni->mrec_lock);

	/*
	 * The replaced target's attribute inodes go now, with no
	 * mrec_lock held (upstream 21856f2, finding 45/U34): a sync
	 * holding a reference to one of them can be waiting for a
	 * lock this rename just released.
	 */
	if (new_ni)
		ntfs_cleanup_deleted_inode(new_ni);
	if (old_ni != new_ni)
		ntfs_cleanup_deleted_inode(old_ni);

	/* Round 203, abort-undo step 5: the op allocated something —
	 * force it to disk with a synchronous forget before the rename
	 * returns. The transaction is closed (the WAL gate is down) and
	 * the mrec locks are down (__ntfs_write_inode takes mrec_lock
	 * itself), while both directories' i_rwsem and rename_mutex are
	 * still held and ntfs_vfs_rename has not yet iput the inodes —
	 * so no record can land before the forget. Runs whether the op
	 * committed, aborted or ran unjournaled and regardless of err —
	 * the extension stands in memory either way — and the gate also
	 * fires when the op allocated clusters without growing extents
	 * (an $INDEX_ALLOCATION split), which the extent count alone
	 * would miss (round 202). Round 257: the gate also fires
	 * whenever the rename mutated anything and stands
	 * unjournaled (see mutated/journaled_commit above) — the
	 * whole rename is then live-only until this write lands
	 * it, exactly as the round-236-239 carriers' unjournaled
	 * shapes. The in-mutation crash window remains, as there;
	 * the post-return tear closes. */
	if (unjournaled_out && mutated && !journaled_commit)
		*unjournaled_out = true;
	if (ntfs_count_extents(old_ni) > extents_old_before ||
	    ntfs_count_extents(old_dir_ni) > extents_old_dir_before ||
	    ntfs_count_extents(new_dir_ni) > extents_new_dir_before ||
	    op_allocated ||
	    (mutated && !journaled_commit)) {
		if (ntfs_test_pre_force_write_hook)
			ntfs_test_pre_force_write_hook();
		ntfs_rename_force_write(vol, old_inode, old_dir, new_dir,
					new_inode);
	}

	return err;
}

/*
 * ntfs_vfs_rename - POSIX rename
 *
 * Replaces an existing target when the types are compatible (a directory
 * only by an empty directory). The target keeps the spelling it has, if
 * @new_name differs from it in the case of letters. A rename that only
 * changes the case of a name on a case-insensitive volume goes through a
 * temporary name because $I30 collates the two names equal.
 *
 * Renaming a file to another name of its own does nothing, as POSIX asks
 * for. If that is the same name in another case, the case is changed.
 * (Upstream 35e041b, finding 40; the temporary-name dance is kept here
 * because the journal staging was built and verified around it.)
 *
 * Locking: caller holds both directories' i_rwsem (and serializes renames).
 */
int ntfs_vfs_rename(struct inode *old_dir, const char *old_name, int old_len,
		struct inode *new_dir, const char *new_name, int new_len)
{
	struct ntfs_volume *vol = NTFS_SB(old_dir->i_sb);
	struct inode *old_inode, *new_inode = NULL;
	/* The new name as asked for, and as stored if it exists. */
	__le16 *uname_old, *uname_new = NULL, *uname_found = NULL, *uname;
	int old_name_len, new_name_len, err;
	bool files_locked = false;
	/* Round 257: an unjournaled mutated rename force-wrote
	 * inside __ntfs_vfs_rename, before the iputs below; the
	 * replaced target's evict free at iput then dirties the
	 * bitmap clears, so flush them again after the iputs. */
	bool unjournaled = false;

	if (NVolShutdown(vol))
		return -EIO;
	if (old_dir->i_sb != new_dir->i_sb)
		return -EXDEV;

	/* A missing old name is reported before a bad new one. The
	 * lookup replaces @uname_old with the stored spelling, which
	 * is what ntfs_delete() and the journal staging work with. */
	old_name_len = ntfs_vfs_uname(vol, old_name, old_len, &uname_old, false);
	if (old_name_len < 0)
		return old_name_len;
	old_inode = ntfs_lookup_uname(old_dir, uname_old, old_name_len);
	if (IS_ERR(old_inode)) {
		kmem_cache_free(ntfs_name_cache, uname_old);
		return PTR_ERR(old_inode);
	}

	new_name_len = ntfs_vfs_uname(vol, new_name, new_len, &uname_new, true);
	if (new_name_len < 0) {
		uname_new = NULL;
		err = new_name_len;
		goto out;
	}
	uname = uname_new;

	uname_found = kmem_cache_alloc(ntfs_name_cache, GFP_NOFS);
	if (!uname_found) {
		err = -ENOMEM;
		goto out;
	}
	memcpy(uname_found, uname_new, new_name_len * sizeof(__le16));
	new_inode = ntfs_lookup_uname(new_dir, uname_found, new_name_len);
	if (IS_ERR(new_inode)) {
		err = PTR_ERR(new_inode);
		new_inode = NULL;
		if (err != -ENOENT)
			goto out;
	}

	/*
	 * PORT (upstream 21856f2 + a4144ca): a target that is a
	 * directory the old name is in, at any depth, is not empty,
	 * and the nearest of those is old_dir itself, whose i_rwsem
	 * the caller already holds. Refuse before the file locks
	 * below, or locking it again hangs. The VFS refuses this
	 * before the filesystem hears of it; here it must not get
	 * as far as the mrec_locks either, where the target is
	 * also a parent directory and its lock would be taken
	 * twice.
	 */
	if (new_inode == old_dir) {
		err = S_ISDIR(old_inode->i_mode) ? -ENOTEMPTY : -EISDIR;
		goto out;
	}
	if (new_inode && S_ISDIR(new_inode->i_mode) &&
	    S_ISDIR(old_inode->i_mode)) {
		err = ntfs_vfs_is_subdir(old_dir, new_inode->i_ino);
		if (err > 0)
			err = -ENOTEMPTY;
		if (err)
			goto out;
	}

	/*
	 * PORT (upstream a4144ca, finding 43): both files' i_rwsem,
	 * after the directories'. The names are in the files' own
	 * MFT records; a write or setxattr on either meanwhile
	 * damages the record. A target that is the moved file
	 * itself (another of its names) is locked once.
	 */
	inode_lock(old_inode);
	if (new_inode && new_inode != old_inode)
		inode_lock(new_inode);
	files_locked = true;

	if (new_inode == old_inode) {
		/* Same inode: another of its names, in another folder or
		 * the very name asked for, is a no-op, as POSIX asks.
		 * Only the same stored name asked for in another case
		 * changes the case. */
		if (old_dir != new_dir ||
		    ntfs_are_names_equal(uname_found, new_name_len, uname_new,
					 new_name_len, CASE_SENSITIVE,
					 vol->upcase, vol->upcase_len) ||
		    !ntfs_are_names_equal(uname_found, new_name_len, uname_old,
					  old_name_len, CASE_SENSITIVE,
					  vol->upcase, vol->upcase_len)) {
			err = 0;
			goto out;
		}
		iput(new_inode);
		new_inode = NULL;
		if (!NVolCaseSensitive(vol)) {
			static const __le16 tmp_suffix[] = {
				cpu_to_le16('.'), cpu_to_le16('n'),
				cpu_to_le16('t'), cpu_to_le16('f'),
				cpu_to_le16('s'), cpu_to_le16('t'),
				cpu_to_le16('m'), cpu_to_le16('p') };
			__le16 *utmp;
			int tmp_len = old_name_len + ARRAY_SIZE(tmp_suffix);

			if (tmp_len > NTFS_MAX_NAME_LEN)
				tmp_len = NTFS_MAX_NAME_LEN;
			utmp = kmem_cache_alloc(ntfs_name_cache, GFP_NOFS);
			if (!utmp) {
				err = -ENOMEM;
				goto out;
			}
			memcpy(utmp, uname_old, (tmp_len - ARRAY_SIZE(tmp_suffix)) *
					sizeof(__le16));
			memcpy(utmp + tmp_len - ARRAY_SIZE(tmp_suffix), tmp_suffix,
					sizeof(tmp_suffix));
			utmp[tmp_len] = 0;
			ntfs_vfs_set_dirty(vol);
			err = __ntfs_vfs_rename(old_dir, old_inode, uname_old,
					old_name_len, old_dir, NULL, utmp, tmp_len,
					&unjournaled);
			if (!err)
				err = __ntfs_vfs_rename(old_dir, old_inode, utmp,
						tmp_len, old_dir, NULL, uname_new,
						new_name_len, &unjournaled);
			kmem_cache_free(ntfs_name_cache, utmp);
			goto out;
		}
	}

	if (new_inode) {
		if (S_ISDIR(old_inode->i_mode) && !S_ISDIR(new_inode->i_mode)) {
			err = -ENOTDIR;
			goto out;
		}
		if (!S_ISDIR(old_inode->i_mode) && S_ISDIR(new_inode->i_mode)) {
			err = -EISDIR;
			goto out;
		}
		/* The name that is there keeps its spelling, as on APFS. */
		uname = uname_found;
	}

	ntfs_vfs_set_dirty(vol);
	err = __ntfs_vfs_rename(old_dir, old_inode, uname_old, old_name_len,
				new_dir, new_inode, uname, new_name_len,
				&unjournaled);
out:
	if (files_locked) {
		if (new_inode && new_inode != old_inode)
			inode_unlock(new_inode);
		inode_unlock(old_inode);
	}
	if (uname_found)
		kmem_cache_free(ntfs_name_cache, uname_found);
	if (uname_new)
		kmem_cache_free(ntfs_name_cache, uname_new);
	kmem_cache_free(ntfs_name_cache, uname_old);
	iput(new_inode);
	iput(old_inode);
	/* Round 257: land the evict free's bitmap clears (see
	 * unjournaled above). The participants' records and index
	 * blocks already landed in __ntfs_vfs_rename's force-write;
	 * this second call flushes the $MFT layout and both
	 * bitmaps and syncs the device. A target still open
	 * elsewhere evicts later, outside this flush — its bitmap
	 * clears then ride writeback, a leak-only window (the
	 * index already points at the moved file). */
	if (unjournaled)
		ntfs_rename_force_write(vol, NULL, NULL, NULL, NULL);
	return err;
}

/*
 * ntfs_vfs_parent_ino - inode number of the parent directory of @vi
 *
 * Taken from the kernel's ntfs_get_parent() (NFS export). Uses the first
 * $FILE_NAME attribute; returns (u64)-1 on error.
 *
 * Locking: takes @vi's mrec_lock (upstream 21856f2: the record can be
 * changing under a rename), so the caller must not hold it.
 */
u64 ntfs_vfs_parent_ino(struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	struct mft_record *mrec;
	struct ntfs_attr_search_ctx *ctx;
	struct attr_record *attr;
	struct file_name_attr *fn;
	u64 parent_ino = (u64)-1;
	int err;

	mutex_lock(&ni->mrec_lock);
	mrec = map_mft_record(ni);
	if (IS_ERR(mrec))
		goto unlock;
	ctx = ntfs_attr_get_search_ctx(ni, mrec);
	if (unlikely(!ctx)) {
		unmap_mft_record(ni);
		goto unlock;
	}
try_next:
	err = ntfs_attr_lookup(AT_FILE_NAME, NULL, 0, CASE_SENSITIVE, 0, NULL,
			0, ctx);
	if (unlikely(err))
		goto out;
	attr = ctx->attr;
	if (unlikely(attr->non_resident))
		goto try_next;
	fn = (struct file_name_attr *)((u8 *)attr +
			le16_to_cpu(attr->data.resident.value_offset));
	if (unlikely((u8 *)fn + le32_to_cpu(attr->data.resident.value_length) >
	    (u8 *)attr + le32_to_cpu(attr->length)))
		goto try_next;
	parent_ino = MREF_LE(fn->parent_directory);
out:
	ntfs_attr_put_search_ctx(ctx);
	unmap_mft_record(ni);
unlock:
	mutex_unlock(&ni->mrec_lock);
	return parent_ino;
}
