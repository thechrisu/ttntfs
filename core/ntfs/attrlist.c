// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Attribute list attribute handling code.
 * Part of this file is based on code from the NTFS-3G.
 *
 * Copyright (c) 2004-2005 Anton Altaparmakov
 * Copyright (c) 2004-2005 Yura Pakhuchiy
 * Copyright (c)      2006 Szabolcs Szakacsits
 * Copyright (c) 2025 LG Electronics Co., Ltd.
 */

#include "mft.h"
#include "attrib.h"
#include "attrlist.h"
#include "lcnalloc.h"

#define NTFS_MAX_ATTR_LIST_SIZE	(256 * 1024)

/*
 * ntfs_attrlist_need - check whether inode need attribute list
 * @ni:	opened ntfs inode for which perform check
 *
 * Check whether all are attributes belong to one MFT record, in that case
 * attribute list is not needed.
 *
 * Return 1 if inode need attribute list, 0 if not, or -errno on error.
 */
int ntfs_attrlist_need(struct ntfs_inode *ni)
{
	struct attr_list_entry *ale;

	if (!ni) {
		ntfs_debug("Invalid arguments.\n");
		return -EINVAL;
	}
	ntfs_debug("Entering for inode 0x%llx.\n", (long long) ni->mft_no);

	if (!NInoAttrList(ni)) {
		ntfs_debug("Inode haven't got attribute list.\n");
		return -EINVAL;
	}

	if (!ni->attr_list) {
		ntfs_debug("Corrupt in-memory struct.\n");
		return -EINVAL;
	}

	ale = (struct attr_list_entry *)ni->attr_list;
	while ((u8 *)ale < ni->attr_list + ni->attr_list_size) {
		if (MREF_LE(ale->mft_reference) != ni->mft_no)
			return 1;
		ale = (struct attr_list_entry *)((u8 *)ale + le16_to_cpu(ale->length));
	}
	return 0;
}

/*
 * ntfs_attrlist_reserve - make room in the list for one more entry
 * @ni:		base inode with an attribute list
 * @type:	type of the attribute about to be added
 * @name_len:	length of its name in characters
 *
 * PORT (round 300, upstream 35e041b): grow the list by one entry
 * before the attribute is added. The entry is written into the
 * room this makes, and ntfs_attrlist_update() cuts the list back
 * to size. Without it, on a full volume, the attribute could be
 * added and then not be listable, and taking it out again used a
 * position in the record from before the list was resized.
 */
int ntfs_attrlist_reserve(struct ntfs_inode *ni, __le32 type, u8 name_len)
{
	struct inode *attr_vi;
	struct ntfs_inode *attr_ni;
	s64 size = ni->attr_list_size + offsetof(struct attr_list_entry, name) +
		name_len * sizeof(__le16);
	int err;

	attr_vi = ntfs_attr_iget(VFS_I(ni), AT_ATTRIBUTE_LIST, AT_UNNAMED, 0);
	if (IS_ERR(attr_vi))
		return PTR_ERR(attr_vi);
	attr_ni = NTFS_I(attr_vi);
	if (attr_ni->data_size >= size) {
		iput(attr_vi);
		return 0;
	}
	err = ntfs_attr_truncate_i(attr_ni, size, HOLES_NO);
	if (!err)
		i_size_write(attr_vi, size);
	iput(attr_vi);
	return err;
}

/*
 * Test hooks: the test TU cannot include inode.h (its struct
 * ntfs_attr collides with ntfscore.h), so it cannot convert the
 * public handle (a struct inode *) to struct ntfs_inode * with
 * NTFS_I(). These wrappers do the conversion here.
 */
int ntfs_attrlist_update_vfs(struct inode *vi)
{
	return ntfs_attrlist_update(NTFS_I(vi));
}

int ntfs_attrlist_need_vfs(struct inode *vi)
{
	return ntfs_attrlist_need(NTFS_I(vi));
}

/*
 * Test hook for the runlist-locking guard: call
 * ntfs_attrlist_update_locked() with the attribute-list inode itself
 * as locked_ni, i.e. asserting its runlist write lock is held (and
 * holding it for real). The guard must return -ENOSPC without
 * touching the attribute list.
 */
int ntfs_attrlist_update_locked_self_vfs(struct inode *vi)
{
	struct ntfs_inode *base_ni = NTFS_I(vi);
	struct inode *attr_vi;
	struct ntfs_inode *attr_ni;
	int err;

	attr_vi = ntfs_attr_iget(vi, AT_ATTRIBUTE_LIST, AT_UNNAMED, 0);
	if (IS_ERR(attr_vi))
		return PTR_ERR(attr_vi);
	attr_ni = NTFS_I(attr_vi);
	down_write(&attr_ni->runlist.lock);
	err = ntfs_attrlist_update_locked(base_ni, attr_ni);
	up_write(&attr_ni->runlist.lock);
	iput(attr_vi);
	return err;
}

/*
 * Test hook for the repack test: return the number of runs in the
 * attribute-list inode's runlist for @vi, or -errno on error. The
 * test TU cannot include inode.h, so the conversion happens here
 * (cf. ntfs_attrlist_update_vfs above). The count is taken under
 * the runlist read lock (R1: a VCN->LCN walk runs under the read
 * lock); the caller is single-threaded at that point, but the lock
 * also serializes against a concurrent mapping-pairs update.
 */
int ntfs_attrlist_run_count_vfs(struct inode *vi)
{
	struct inode *attr_vi;
	struct ntfs_inode *attr_ni;
	struct runlist_element *rl;
	int runs = 0;
	int err;

	attr_vi = ntfs_attr_iget(vi, AT_ATTRIBUTE_LIST, AT_UNNAMED, 0);
	if (IS_ERR(attr_vi))
		return PTR_ERR(attr_vi);
	attr_ni = NTFS_I(attr_vi);
	err = ntfs_attr_map_whole_runlist(attr_ni);
	if (err) {
		iput(attr_vi);
		return err;
	}
	down_read(&attr_ni->runlist.lock);
	for (rl = attr_ni->runlist.rl; rl && rl->length; rl++)
		runs++;
	up_read(&attr_ni->runlist.lock);
	iput(attr_vi);
	return runs;
}

/*
 * Test hook for the reserve test: return the attribute-list inode's
 * allocated size for @vi, or -errno on error. The allocation never
 * exceeds NTFS_MAX_ATTR_LIST_SIZE (256 KiB), so int is wide enough.
 * Read directly, as the reserve step does; the caller is
 * single-threaded at that point.
 */
int ntfs_attrlist_alloc_size_vfs(struct inode *vi)
{
	struct inode *attr_vi;
	struct ntfs_inode *attr_ni;
	s64 alloc;

	attr_vi = ntfs_attr_iget(vi, AT_ATTRIBUTE_LIST, AT_UNNAMED, 0);
	if (IS_ERR(attr_vi))
		return PTR_ERR(attr_vi);
	attr_ni = NTFS_I(attr_vi);
	alloc = attr_ni->allocated_size;
	iput(attr_vi);
	return (int)alloc;
}

/*
 * Test hook for the repack test: call ntfs_attrlist_repack() on the
 * attribute-list inode of @vi with the given minimum allocation
 * size, and return its result. The test drives the repack directly
 * (rather than through the reserve path) because the reserve's
 * 64-cluster contiguous request can never be satisfied on a
 * fragmented volume: the allocator returns the first free run,
 * which is a 2-cluster hole, so the repack fails -ENOSPC and the
 * reserve treats it as optional (see the design doc). With
 * min_alloc_size equal to the list's data size, the repack needs
 * only max(old_alloc, data_size) clusters -- satisfied by that
 * same 2-cluster hole -- so the test discriminates: it fails
 * without the repack (the hook does not exist) and passes with it.
 */
static int ntfs_attrlist_repack(struct inode *attr_vi,
				struct ntfs_inode *attr_ni, s64 min_alloc_size);

int ntfs_attrlist_repack_vfs(struct inode *vi, s64 min_alloc_size)
{
	struct inode *attr_vi;
	struct ntfs_inode *attr_ni;
	int err;

	attr_vi = ntfs_attr_iget(vi, AT_ATTRIBUTE_LIST, AT_UNNAMED, 0);
	if (IS_ERR(attr_vi))
		return PTR_ERR(attr_vi);
	attr_ni = NTFS_I(attr_vi);
	err = ntfs_attrlist_repack(attr_vi, attr_ni, min_alloc_size);
	iput(attr_vi);
	return err;
}

/*
 * Repack the $MFT/$ATTRIBUTE_LIST data into one run.
 *
 * The mapping pairs for an $ATTRIBUTE_LIST must remain in the base MFT
 * record. Once that record has no room left, extending a fragmented list
 * can require one more mapping-pairs byte than the record can hold. There
 * is no attribute that can legally be moved out in that state: $STANDARD_
 * INFORMATION, $ATTRIBUTE_LIST, and the first $MFT/$DATA extent all have to
 * stay in the base record.  Move the list data to one contiguous run. The
 * caller supplies the minimum allocation size so a recovery can use the
 * smallest useful run while normal updates can still request the maximum
 * legal list size as a reserve.
 *
 * PORT (upstream b1d732e62a5b): verbatim apart from the mapping-pairs
 * call, which is the port's plain ntfs_attr_update_mapping_pairs()
 * (locked_ni == NULL). That is correct here: the repack runs only
 * after the attr_ni == locked_ni guard in ntfs_attrlist_update_locked()
 * has passed (see there), so this thread holds no lock on attr_ni's
 * runlist lock when the repack takes it for the swap — and the lock
 * is released again before the pairs update. The buffered pread runs
 * before the swap and the pwrite after it, both outside the lock.
 */
static int ntfs_attrlist_repack(struct inode *attr_vi,
		struct ntfs_inode *attr_ni, s64 min_alloc_size)
{
	struct ntfs_volume *vol = attr_ni->vol;
	struct runlist_element *old_rl, *new_rl;
	u8 *data = NULL;
	s64 data_size, alloc_size, nr_clusters, written;
	s64 old_alloc_size;
	size_t old_rl_count, new_rl_count;
	unsigned long flags;
	int err, restore_err;

	if (attr_ni->mft_no != FILE_MFT || !NInoNonResident(attr_ni) ||
		min_alloc_size < 0)
		return -EINVAL;

	err = ntfs_attr_map_whole_runlist(attr_ni);
	if (err) {
		return err;
	}

	data_size = attr_ni->data_size;
	if (data_size < 0) {
		return -EIO;
	}

	if (data_size) {
		data = kvmalloc(data_size, GFP_NOFS);
		if (!data)
			return -ENOMEM;

		written = ntfs_inode_attr_pread(attr_vi, 0, data_size, data);
		if (written != data_size) {
			err = written < 0 ? (int)written : -EIO;
			goto out_free_data;
		}
	}

	old_alloc_size = attr_ni->allocated_size;
	alloc_size = max_t(s64, old_alloc_size, min_alloc_size);
	nr_clusters = ntfs_bytes_to_cluster(vol,
			alloc_size + vol->cluster_size - 1);
	if (nr_clusters <= 0) {
		err = -EFBIG;
		goto out_free_data;
	}

	/* A single run keeps the mapping pairs at the minimum size. */
	new_rl = ntfs_cluster_alloc(vol, 0, nr_clusters, -1, DATA_ZONE,
			true, true, false);
	if (IS_ERR(new_rl)) {
		err = PTR_ERR(new_rl);
		goto out_free_data;
	}

	new_rl_count = 0;
	if (new_rl->vcn == 0 && new_rl->length == nr_clusters &&
		!new_rl[1].length)
		new_rl_count = 2;

	if (new_rl_count != 2) {
		ntfs_cluster_free_from_rl(vol, new_rl);
		kvfree(new_rl);
		err = -ENOSPC;
		goto out_free_data;
	}

	old_rl = attr_ni->runlist.rl;
	old_rl_count = attr_ni->runlist.count;
	down_write(&attr_ni->runlist.lock);
	attr_ni->runlist.rl = new_rl;
	attr_ni->runlist.count = new_rl_count;
	up_write(&attr_ni->runlist.lock);

	write_lock_irqsave(&attr_ni->size_lock, flags);
	attr_ni->allocated_size = ntfs_cluster_to_bytes(vol, nr_clusters);
	write_unlock_irqrestore(&attr_ni->size_lock, flags);

	/* Populate the replacement extent before publishing its mapping pairs. */
	if (data_size) {
		written = ntfs_inode_attr_pwrite(attr_vi, 0, data_size, data, true);
		if (written != data_size) {
			err = written < 0 ? (int)written : -EIO;
			goto restore_old_runlist;
		}
	}

	err = ntfs_attr_update_mapping_pairs(attr_ni, 0);
	if (err) {
		goto restore_old_runlist;
	}

	/* The new mapping is now authoritative; release the old data runs. */
	if (ntfs_cluster_free_from_rl(vol, old_rl)) {
		ntfs_error(vol->sb,
			   "Failed to free old ATTRIBUTE_LIST extent: inode %#llx",
			   (long long)attr_ni->mft_no);
		NVolSetErrors(vol);
	}
	kvfree(old_rl);
	kvfree(data);
	return 0;

restore_old_runlist:
	down_write(&attr_ni->runlist.lock);
	attr_ni->runlist.rl = old_rl;
	attr_ni->runlist.count = old_rl_count;
	up_write(&attr_ni->runlist.lock);

	write_lock_irqsave(&attr_ni->size_lock, flags);
	attr_ni->allocated_size = old_alloc_size;
	write_unlock_irqrestore(&attr_ni->size_lock, flags);

	restore_err = ntfs_attr_update_mapping_pairs(attr_ni, 0);
	if (restore_err) {
		ntfs_error(vol->sb, "Failed to restore ATTRIBUTE_LIST mapping pairs (%d)",
			   restore_err);
		NVolSetErrors(vol);
	}

	ntfs_cluster_free_from_rl(vol, new_rl);
	kvfree(new_rl);
	err = err ? err : restore_err;

out_free_data:
	kvfree(data);
	return err;
}

int ntfs_attrlist_update_locked(struct ntfs_inode *base_ni,
		struct ntfs_inode *locked_ni)
{
	struct inode *attr_vi;
	struct ntfs_inode *attr_ni;
	s64 written, mid_alloc, target_alloc;
	int err, retry_err;

	/*
	 * generic_shutdown_super() clears SB_ACTIVE before evicting cached
	 * inodes. Do not look up the attribute-list inode after SB_ACTIVE has
	 * been cleared; it may already be I_FREEING, and waiting on it can
	 * self-deadlock.
	 */
	if (!(VFS_I(base_ni)->i_sb->s_flags & SB_ACTIVE))
		return -EIO;

	attr_vi = ntfs_attr_iget(VFS_I(base_ni), AT_ATTRIBUTE_LIST, AT_UNNAMED, 0);
	if (IS_ERR(attr_vi)) {
		err = PTR_ERR(attr_vi);
		return err;
	}
	attr_ni = NTFS_I(attr_vi);
	/* Truncation and page-cache writes can reacquire this runlist lock. */
	if (attr_ni == locked_ni) {
		iput(attr_vi);
		return -ENOSPC;
	}

	err = ntfs_attr_truncate_i_locked(attr_ni, base_ni->attr_list_size,
			HOLES_NO, locked_ni);
	if (err == -ENOSPC && attr_ni->mft_no == FILE_MFT &&
			NInoNonResident(attr_ni)) {
		/*
		 * PORT (upstream b1d732e62a5b): repack the fragmented list
		 * into one contiguous run instead of the old truncate-to-0
		 * fallback, which persisted an empty list and then failed
		 * the retry, leaving $MFT's extent records unreferenced.
		 * This runs after the attr_ni == locked_ni guard above,
		 * so no lock on attr_ni is held when the repack takes the
		 * runlist write lock for the swap.
		 */
		retry_err = ntfs_attrlist_repack(attr_vi, attr_ni,
				base_ni->attr_list_size);
		if (retry_err) {
			ntfs_error(base_ni->vol->sb, "Failed to repack attribute list");
			iput(attr_vi);
			return retry_err;
		}

		retry_err = ntfs_attr_truncate_i_locked(attr_ni, base_ni->attr_list_size,
				HOLES_NO, locked_ni);
		if (retry_err) {
			ntfs_error(base_ni->vol->sb,
				   "Failed to resize attribute list after repack");
			iput(attr_vi);
			return retry_err;
		}
	} else if (err) {
		iput(attr_vi);
		ntfs_error(base_ni->vol->sb,
			   "Failed to truncate attribute list of inode %#llx",
			   (long long)base_ni->mft_no);
		return err;
	}

	/*
	 * The truncate above grew (or shrank) the list data, but it does
	 * not update the attribute inode's i_size; the explicit write
	 * below does. It must run before the reserve step: the repack's
	 * pread clamps to i_size, so a stale i_size short-reads the list
	 * (the list had grown past the size the inode was opened with)
	 * and the repack fails -EIO.
	 */
	i_size_write(attr_vi, base_ni->attr_list_size);

	/*
	 * Reserve list space while the MFT metadata area is still easy to
	 * allocate contiguously. This prevents a later list entry from
	 * needing another mapping-pairs byte in the full base MFT record.
	 * The reserve grows geometrically (round 193): each update doubles
	 * the current allocation, capped at the maximum legal list size,
	 * instead of jumping straight to the maximum. A 160-byte list got
	 * 32 clusters from a single midpoint jump under the old sizing
	 * (round 192); doubling bounds the transient overallocation to 2x
	 * the current allocation while still converging to the same
	 * ceiling over the update calls that already happen on every $MFT
	 * list change. Failure to obtain the optional reserve must not
	 * reject the current metadata update; the repack retry below
	 * remains available if needed.
	 */
	if (base_ni->mft_no == FILE_MFT && NInoNonResident(attr_ni) &&
			attr_ni->allocated_size < NTFS_MAX_ATTR_LIST_SIZE) {
		/*
		 * G30 (round 85, round 193): geometric reserve target.
		 * Double the current allocation, capped at the maximum
		 * legal list size. The full reserve can fail on
		 * mapping-pairs space even when a smaller preallocation
		 * fits (on the 2-cluster-hole fixture 32 runs need
		 * ~112 bytes of pairs, record 0 has 80 free), so on
		 * -ENOSPC try one midpoint per call, against the
		 * doubling target rather than the maximum: the reserve
		 * ratchets up across the update calls that already
		 * happen on every $MFT list change, and stops at the
		 * pairs ceiling. One retry bounds the per-call cost
		 * (a binary search would re-run ~6 failing attempts
		 * on every update forever once at the ceiling). Skip
		 * a zero-progress midpoint (gap under two clusters).
		 * On a midpoint -ENOSPC, fall through to the repack
		 * retry below.
		 * See docs/G30-RESERVE-INCREMENTAL-DESIGN.md.
		 */
		target_alloc = attr_ni->allocated_size * 2;
		if (target_alloc < (s64)attr_ni->vol->cluster_size)
			target_alloc = attr_ni->vol->cluster_size;
		if (target_alloc > NTFS_MAX_ATTR_LIST_SIZE)
			target_alloc = NTFS_MAX_ATTR_LIST_SIZE;
		retry_err = ntfs_attr_expand(attr_ni, base_ni->attr_list_size,
				target_alloc);
		if (retry_err == -ENOSPC) {
			mid_alloc = attr_ni->allocated_size +
				(target_alloc - attr_ni->allocated_size) / 2;
			mid_alloc &= ~(s64)(attr_ni->vol->cluster_size - 1);
			if (mid_alloc > attr_ni->allocated_size)
				retry_err = ntfs_attr_expand(attr_ni,
						base_ni->attr_list_size,
						mid_alloc);
		}
		if (retry_err == -ENOSPC) {
			retry_err = ntfs_attrlist_repack(attr_vi, attr_ni,
					NTFS_MAX_ATTR_LIST_SIZE);
			if (retry_err == -ENOSPC)
				retry_err = 0;
		}
		if (retry_err) {
			ntfs_error(base_ni->vol->sb,
				   "Failed to reserve attribute list space (%d)",
				   retry_err);
			iput(attr_vi);
			return retry_err;
		}
	}

	if (NInoNonResident(attr_ni) && !NInoAttrListNonResident(base_ni))
		NInoSetAttrListNonResident(base_ni);

	/*
	 * G64 (round 123): every production caller holds
	 * base_ni->mrec_lock (VFS file/dir ops take it before
	 * attr_add/attr_rm/resize/reparent; $MFT extension runs
	 * under $MFT's lock), so the list write takes no lock.
	 * With the plain pwrite the G64 retarget to the base
	 * lock deadlocked here on the self-hold — hit when a
	 * link overflowed the base record and $ATTRIBUTE_LIST
	 * was created (test_many_links hung after 6 links).
	 * The only unlocked caller is a single-threaded test
	 * hook (test_alloc.c/test_links.c), where skipping the
	 * lock is harmless.
	 */
	written = ntfs_inode_attr_pwrite_locked(attr_vi, 0, base_ni->attr_list_size,
			base_ni->attr_list, false);
	if (written != base_ni->attr_list_size) {
		err = written < 0 ? (int)written : -EIO;
		iput(attr_vi);
		ntfs_error(base_ni->vol->sb,
			   "Failed to write attribute list of inode %#llx",
			   (long long)base_ni->mft_no);
		return err;
	}

	NInoSetAttrListDirty(base_ni);
	iput(attr_vi);
	return 0;
}

int ntfs_attrlist_update(struct ntfs_inode *base_ni)
{
	return ntfs_attrlist_update_locked(base_ni, NULL);
}

/*
 * ntfs_attrlist_entry_add - add an attribute list attribute entry
 * @ni:	opened ntfs inode, which contains that attribute
 * @attr: attribute record to add to attribute list
 *
 * Return 0 on success and -errno on error.
 */
int ntfs_attrlist_entry_add(struct ntfs_inode *ni, struct attr_record *attr)
{
	struct attr_list_entry *ale;
	__le64 mref;
	struct ntfs_attr_search_ctx *ctx;
	u8 *new_al;
	int entry_len, entry_offset, err;
	struct mft_record *ni_mrec;
	u8 *old_al;

	if (!ni || !attr) {
		ntfs_debug("Invalid arguments.\n");
		return -EINVAL;
	}

	ntfs_debug("Entering for inode 0x%llx, attr 0x%x.\n",
			ni->mft_no, (unsigned int) le32_to_cpu(attr->type));

	ni_mrec = map_mft_record(ni);
	if (IS_ERR(ni_mrec)) {
		ntfs_debug("Invalid arguments.\n");
		return -EIO;
	}

	mref = MK_LE_MREF(ni->mft_no, le16_to_cpu(ni_mrec->sequence_number));
	unmap_mft_record(ni);

	if (ni->nr_extents == -1)
		ni = ni->ext.base_ntfs_ino;

	if (!NInoAttrList(ni)) {
		ntfs_debug("Attribute list isn't present.\n");
		return -ENOENT;
	}

	/* Determine size and allocate memory for new attribute list. */
	entry_len = (sizeof(struct attr_list_entry) + sizeof(__le16) *
			attr->name_length + 7) & ~7;
	new_al = kvzalloc(ni->attr_list_size + entry_len, GFP_NOFS);
	if (!new_al)
		return -ENOMEM;

	/* Find place for the new entry. */
	ctx = ntfs_attr_get_search_ctx(ni, NULL);
	if (!ctx) {
		err = -ENOMEM;
		ntfs_error(ni->vol->sb, "Failed to get search context");
		goto err_out;
	}

	err = ntfs_attr_lookup(attr->type, (attr->name_length) ? (__le16 *)
			((u8 *)attr + le16_to_cpu(attr->name_offset)) :
			AT_UNNAMED, attr->name_length, CASE_SENSITIVE,
			(attr->non_resident) ? le64_to_cpu(attr->data.non_resident.lowest_vcn) :
			0, (attr->non_resident) ? NULL : ((u8 *)attr +
			le16_to_cpu(attr->data.resident.value_offset)), (attr->non_resident) ?
			0 : le32_to_cpu(attr->data.resident.value_length), ctx);
	if (!err) {
		/* Found some extent, check it to be before new extent. */
		if (ctx->al_entry->lowest_vcn == attr->data.non_resident.lowest_vcn) {
			err = -EEXIST;
			ntfs_debug("Such attribute already present in the attribute list.\n");
			ntfs_attr_put_search_ctx(ctx);
			goto err_out;
		}
		/* Add new entry after this extent. */
		ale = (struct attr_list_entry *)((u8 *)ctx->al_entry +
				le16_to_cpu(ctx->al_entry->length));
	} else {
		/* Check for real errors. */
		if (err != -ENOENT) {
			ntfs_debug("Attribute lookup failed.\n");
			ntfs_attr_put_search_ctx(ctx);
			goto err_out;
		}
		/* No previous extents found. */
		ale = ctx->al_entry;
	}
	/* Don't need it anymore, @ctx->al_entry points to @ni->attr_list. */
	ntfs_attr_put_search_ctx(ctx);

	/* Determine new entry offset. */
	entry_offset = ((u8 *)ale - ni->attr_list);
	/* Set pointer to new entry. */
	ale = (struct attr_list_entry *)(new_al + entry_offset);
	memset(ale, 0, entry_len);
	/* Form new entry. */
	ale->type = attr->type;
	ale->length = cpu_to_le16(entry_len);
	ale->name_length = attr->name_length;
	ale->name_offset = offsetof(struct attr_list_entry, name);
	if (attr->non_resident)
		ale->lowest_vcn = attr->data.non_resident.lowest_vcn;
	else
		ale->lowest_vcn = 0;
	ale->mft_reference = mref;
	ale->instance = attr->instance;
	memcpy(ale->name, (u8 *)attr + le16_to_cpu(attr->name_offset),
			attr->name_length * sizeof(__le16));

	/* Copy entries from old attribute list to new. */
	memcpy(new_al, ni->attr_list, entry_offset);
	memcpy(new_al + entry_offset + entry_len, ni->attr_list +
			entry_offset, ni->attr_list_size - entry_offset);

	/* Set new runlist. */
	old_al = ni->attr_list;
	ni->attr_list = new_al;
	ni->attr_list_size = ni->attr_list_size + entry_len;

	err = ntfs_attrlist_update(ni);
	if (err) {
		ni->attr_list = old_al;
		ni->attr_list_size -= entry_len;
		goto err_out;
	}
	kvfree(old_al);
	return 0;
err_out:
	kvfree(new_al);
	return err;
}

/*
 * ntfs_attrlist_entry_rm - remove an attribute list attribute entry
 * @ctx:	attribute search context describing the attribute list entry
 *
 * Remove the attribute list entry @ctx->al_entry from the attribute list.
 *
 * Return 0 on success and -errno on error.
 */
int ntfs_attrlist_entry_rm(struct ntfs_attr_search_ctx *ctx)
{
	u8 *new_al;
	int new_al_len;
	struct ntfs_inode *base_ni;
	struct attr_list_entry *ale;

	if (!ctx || !ctx->ntfs_ino || !ctx->al_entry) {
		ntfs_debug("Invalid arguments.\n");
		return -EINVAL;
	}

	if (ctx->base_ntfs_ino)
		base_ni = ctx->base_ntfs_ino;
	else
		base_ni = ctx->ntfs_ino;
	ale = ctx->al_entry;

	ntfs_debug("Entering for inode 0x%llx, attr 0x%x, lowest_vcn %lld.\n",
			(long long)ctx->ntfs_ino->mft_no,
			(unsigned int)le32_to_cpu(ctx->al_entry->type),
			(long long)le64_to_cpu(ctx->al_entry->lowest_vcn));

	if (!NInoAttrList(base_ni)) {
		ntfs_debug("Attribute list isn't present.\n");
		return -ENOENT;
	}

	/* Allocate memory for new attribute list. */
	new_al_len = base_ni->attr_list_size - le16_to_cpu(ale->length);
	new_al = kvzalloc(new_al_len, GFP_NOFS);
	if (!new_al)
		return -ENOMEM;

	/* Copy entries from old attribute list to new. */
	memcpy(new_al, base_ni->attr_list, (u8 *)ale - base_ni->attr_list);
	memcpy(new_al + ((u8 *)ale - base_ni->attr_list), (u8 *)ale + le16_to_cpu(
				ale->length), new_al_len - ((u8 *)ale - base_ni->attr_list));

	/* Set new runlist. */
	kvfree(base_ni->attr_list);
	base_ni->attr_list = new_al;
	base_ni->attr_list_size = new_al_len;

	return ntfs_attrlist_update(base_ni);
}
