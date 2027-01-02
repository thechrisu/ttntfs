// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Pocessing of EA's
 *
 * Part of this file is based on code from the NTFS-3G.
 *
 * Copyright (c) 2014-2021 Jean-Pierre Andre
 * Copyright (c) 2025 LG Electronics Co., Ltd.
 */

#include <linux/fs.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <linux/xattr.h>

#include "layout.h"
#include "attrib.h"
#include "index.h"
#include "dir.h"
#include "ea.h"
#include "../vfs/journal.h"	/* PORT: Phase 3 EA journaling */

/* Round 311 test hook: when > 0, the next $EA_INFORMATION write
 * through ntfs_write_ea fails -EIO and the counter decrements —
 * modelling the final info-write failure of round-224 follow-up
 * (b) (resident 8-byte write; fails in production only on OOM /
 * I/O error). One-shot by count so a restore write after the
 * failure can still land. 0 by default: no behaviour change when
 * unset. Defined in ea.c. */
int ntfs_test_fail_ea_info_write = 0;

/* Round 314 test hook: when >= 0, the next $EA stream write
 * through ntfs_write_ea lands only that many bytes (a partial
 * folio write) and then fails -EIO, one-shot (reset to -1) so a
 * restore write after the failure can still land whole. Models
 * the $EA stream write failure itself (round-311 follow-up (b)):
 * in production the pwrite fails part-way only on OOM / I/O
 * error. -1 by default: no behaviour change when unset. */
s64 ntfs_test_fail_ea_stream_write_after = -1;

/*
 * G64 (round 123): @locked is true when the caller already holds
 * the base record's mrec_lock — the pwrite then takes no lock.
 */
static int ntfs_write_ea(struct ntfs_inode *ni, __le32 type, char *value, s64 ea_off,
		s64 ea_size, bool need_truncate, bool locked)
{
	struct inode *ea_vi;
	int err = 0;
	s64 written;

	if (type == AT_EA_INFORMATION && ntfs_test_fail_ea_info_write > 0) {
		ntfs_test_fail_ea_info_write--;
		return -EIO;
	}

	ea_vi = ntfs_attr_iget(VFS_I(ni), type, AT_UNNAMED, 0);
	if (IS_ERR(ea_vi))
		return PTR_ERR(ea_vi);

	if (type == AT_EA && ntfs_test_fail_ea_stream_write_after >= 0) {
		s64 partial = ntfs_test_fail_ea_stream_write_after;

		ntfs_test_fail_ea_stream_write_after = -1;
		if (partial > ea_size)
			partial = ea_size;
		if (partial > 0) {
			if (locked)
				ntfs_inode_attr_pwrite_locked(ea_vi, ea_off,
						partial, value, false);
			else
				ntfs_inode_attr_pwrite(ea_vi, ea_off, partial,
						value, false);
		}
		iput(ea_vi);
		return -EIO;
	}

	if (locked)
		written = ntfs_inode_attr_pwrite_locked(ea_vi, ea_off, ea_size,
				value, false);
	else
		written = ntfs_inode_attr_pwrite(ea_vi, ea_off, ea_size,
				value, false);
	if (written != ea_size)
		err = -EIO;
	else {
		struct ntfs_inode *ea_ni = NTFS_I(ea_vi);

		if (need_truncate && ea_ni->data_size > ea_off + ea_size)
			ntfs_attr_truncate(ea_ni, ea_off + ea_size);
		mark_mft_record_dirty(ni);
	}

	iput(ea_vi);
	return err;
}

static int ntfs_ea_lookup(char *ea_buf, s64 ea_buf_size, const char *name,
			  int name_len, s64 *ea_offset, s64 *ea_size)
{
	const struct ea_attr *p_ea;
	size_t actual_size;
	loff_t offset, p_ea_size;
	unsigned int next;

	if (ea_buf_size < sizeof(struct ea_attr))
		goto out;

	offset = 0;
	do {
		p_ea = (const struct ea_attr *)&ea_buf[offset];
		next = le32_to_cpu(p_ea->next_entry_offset);
		p_ea_size = next ? next : (ea_buf_size - offset);

		if (p_ea_size < sizeof(struct ea_attr) ||
		    offset + p_ea_size > ea_buf_size)
			break;

		if ((s64)p_ea->ea_name_length + 1 >
		    p_ea_size - offsetof(struct ea_attr, ea_name))
			break;

		actual_size = ALIGN(struct_size(p_ea, ea_name, 1 + p_ea->ea_name_length +
					le16_to_cpu(p_ea->ea_value_length)), 4);
		if (actual_size > p_ea_size)
			break;

		if (p_ea->ea_name_length == name_len &&
		    !memcmp(p_ea->ea_name, name, name_len)) {
			*ea_offset = offset;
			*ea_size = next ? next : actual_size;

			if (ea_buf_size < *ea_offset + *ea_size)
				goto out;

			return 0;
		}
		offset += next;
	} while (next > 0 && offset < ea_buf_size);

out:
	return -ENOENT;
}

/*
 * Return the existing EA
 *
 * The EA_INFORMATION is not examined and the consistency of the
 * existing EA is not checked.
 *
 * If successful, the full attribute is returned unchanged
 * and its size is returned.
 * If the designated buffer is too small, the needed size is
 * returned, and the buffer is left unchanged.
 * If there is an error, a negative value is returned and errno
 * is set according to the error.
 */
/*
 * G64 (round 123): @locked is true when the caller already holds
 * the base record's mrec_lock — the readalls then take no lock.
 * Locked callers: listxattr, getxattr, ACL get. Unlocked: the
 * WSL load (ntfs_ea_get_wsl_inode, inode load path).
 */
static int ntfs_get_ea(struct inode *inode, const char *name, size_t name_len,
		void *buffer, size_t size, bool locked)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	const struct ea_attr *p_ea;
	char *ea_buf;
	s64 ea_off, ea_size, all_ea_size, ea_info_size;
	int err;
	u32 ea_info_qlen;
	u16 ea_value_len;
	struct ea_information *p_ea_info;

	if (!NInoHasEA(ni))
		return -ENODATA;

	if (locked)
		p_ea_info = ntfs_attr_readall_locked(ni, AT_EA_INFORMATION,
			NULL, 0, &ea_info_size);
	else
		p_ea_info = ntfs_attr_readall(ni, AT_EA_INFORMATION, NULL, 0,
			&ea_info_size);
	if (IS_ERR(p_ea_info))
		return PTR_ERR(p_ea_info);
	if (ea_info_size != sizeof(struct ea_information)) {
		kvfree(p_ea_info);
		return -EIO;
	}

	ea_info_qlen = le32_to_cpu(p_ea_info->ea_query_length);
	kvfree(p_ea_info);

	if (locked)
		ea_buf = ntfs_attr_readall_locked(ni, AT_EA, NULL, 0,
			&all_ea_size);
	else
		ea_buf = ntfs_attr_readall(ni, AT_EA, NULL, 0, &all_ea_size);
	if (IS_ERR(ea_buf))
		return PTR_ERR(ea_buf);

	if (ea_info_qlen > all_ea_size) {
		err = -EIO;
		goto free_ea_buf;
	}

	err = ntfs_ea_lookup(ea_buf, ea_info_qlen, name, name_len, &ea_off,
			&ea_size);
	if (!err) {
		p_ea = (struct ea_attr *)&ea_buf[ea_off];
		ea_value_len = le16_to_cpu(p_ea->ea_value_length);
		if (!buffer) {
			kvfree(ea_buf);
			return ea_value_len;
		}

		if (ea_value_len > size) {
			err = -ERANGE;
			goto free_ea_buf;
		}

		memcpy(buffer, &p_ea->ea_name[p_ea->ea_name_length + 1],
				ea_value_len);
		kvfree(ea_buf);
		return ea_value_len;
	}

	err = -ENODATA;
free_ea_buf:
	kvfree(ea_buf);
	return err;
}

static inline int ea_packed_size(const struct ea_attr *p_ea)
{
	/*
	 * 4 bytes for header (flags and lengths) + name length + 1 +
	 * value length.
	 */
	return 5 + p_ea->ea_name_length + le16_to_cpu(p_ea->ea_value_length);
}

/*
 * Set a new EA, and set EA_INFORMATION accordingly
 *
 * This is roughly the same as ZwSetEaFile() on Windows, however
 * the "offset to next" of the last EA should not be cleared.
 *
 * Consistency of the new EA is first checked.
 *
 * EA_INFORMATION is set first, and it is restored to its former
 * state if setting EA fails.
 */
/*
 * G64 (round 123): @locked is true when the caller already holds
 * the base record's mrec_lock. Every current caller does hold it
 * (xattr handler set, ACL set, WSL set, lxmod strip), so the
 * flag is always true today; it documents the contract for
 * future callers.
 */
static int ntfs_set_ea(struct inode *inode, const char *name, size_t name_len,
		const void *value, size_t val_size, int flags,
		__le16 *packed_ea_size, bool locked)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	struct ea_information *p_ea_info = NULL;
	int ea_packed, err = 0;
	struct ea_attr *p_ea;
	u32 ea_info_qsize = 0;
	char *ea_buf = NULL;
	char *new_ea_buf;
	char *old_ea_buf = NULL;
	struct ea_information old_ea_info;
	/* Round 224: true only when this call added $EA_INFORMATION
	 * in create_ea_info below. The out: cleanup uses it to tell
	 * a just-added info (remove it if the $EA never landed) from
	 * a pre-existing one (leave it alone). */
	bool added_ea_info = false;
	size_t new_ea_size = ALIGN(struct_size(p_ea, ea_name, 1 + name_len + val_size), 4);
	s64 ea_off, ea_info_size, all_ea_size = 0, ea_size;

	if (name_len > 255)
		return -ENAMETOOLONG;

	if (ntfs_attr_exist(ni, AT_EA_INFORMATION, AT_UNNAMED, 0)) {
		if (locked)
			p_ea_info = ntfs_attr_readall_locked(ni, AT_EA_INFORMATION,
				NULL, 0, &ea_info_size);
		else
			p_ea_info = ntfs_attr_readall(ni, AT_EA_INFORMATION, NULL,
				0, &ea_info_size);
		if (IS_ERR(p_ea_info)) {
			err = PTR_ERR(p_ea_info);
			p_ea_info = NULL;
			goto out;
		}
		if (ea_info_size != sizeof(struct ea_information)) {
			err = -EIO;
			goto out;
		}

		if (locked)
			ea_buf = ntfs_attr_readall_locked(ni, AT_EA, NULL, 0,
				&all_ea_size);
		else
			ea_buf = ntfs_attr_readall(ni, AT_EA, NULL, 0, &all_ea_size);
		if (IS_ERR(ea_buf)) {
			err = PTR_ERR(ea_buf);
			ea_buf = NULL;
			/* Round 225 (round-224 follow-up (a)): tolerate
			 * an empty half-pair left on disk by a crash
			 * between the $EA_INFORMATION add being flushed
			 * by background writeback and the round-224
			 * cleanup removing it live (info flushed, $EA
			 * never added, crash before the next flush
			 * writes the cleaned record). A missing $EA
			 * with ea_query_length 0 is "no pair": drop
			 * the stale info and create the pair fresh in
			 * create_ea_info below (which sets
			 * added_ea_info, so the round-224 cleanup
			 * still applies if this set fails). Fail
			 * closed when ea_query_length > 0 — that is
			 * genuine corruption (the info claims entries
			 * no $EA can hold), not an empty half-pair —
			 * and on any read error other than -ENOENT
			 * (attribute absent). A removal on an empty
			 * half-pair returns -ENODATA without touching
			 * the stale info, the G71 shape: the name does
			 * not exist, and a failed op must not mutate. */
			if (err == -ENOENT &&
			    le32_to_cpu(p_ea_info->ea_query_length) == 0) {
				if ((flags & XATTR_REPLACE) && !val_size) {
					err = -ENODATA;
					goto out;
				}
				err = ntfs_attr_remove(ni, AT_EA_INFORMATION,
						       AT_UNNAMED, 0);
				if (err)
					goto out;
				kvfree(p_ea_info);
				p_ea_info = NULL;
				goto create_ea_info;
			}
			goto out;
		}
		if (!ea_buf) {
			ea_info_qsize = 0;
			kvfree(p_ea_info);
			goto create_ea_info;
		}

		ea_info_qsize = le32_to_cpu(p_ea_info->ea_query_length);
	} else {
create_ea_info:
		p_ea_info = kzalloc(sizeof(struct ea_information), GFP_NOFS);
		if (!p_ea_info)
			return -ENOMEM;

		/* G71: a removal (XATTR_REPLACE, NULL value) on a file
		 * with no $EA pair cannot remove anything — fail
		 * -ENODATA instead of creating a zero-length EA entry
		 * for the name (the old code fell through to
		 * alloc_new_ea). The $EA_INFORMATION-without-$EA
		 * shape is handled at the top, in the IS_ERR(ea_buf)
		 * branch (round 225): the !ea_buf path below it never
		 * fires in this port, because readall returns an error
		 * pointer, never NULL, for the missing $EA (round
		 * 224) — the old claim that it covered the half-pair
		 * was wrong. */
		if ((flags & XATTR_REPLACE) && !val_size) {
			err = -ENODATA;
			goto out;
		}

		ea_info_qsize = 0;
		err = ntfs_attr_add(ni, AT_EA_INFORMATION, AT_UNNAMED, 0,
				(char *)p_ea_info, sizeof(struct ea_information));
		if (err)
			goto out;
		added_ea_info = true;

		if (ntfs_attr_exist(ni, AT_EA, AT_UNNAMED, 0)) {
			err = ntfs_attr_remove(ni, AT_EA, AT_UNNAMED, 0);
			if (err)
				goto out;
		}

		goto alloc_new_ea;
	}

	if (ea_info_qsize > all_ea_size) {
		err = -EIO;
		goto out;
	}

	/* Round 311 (round-224 follow-up (b)): snapshot the standing
	 * pair before any mutation, so a failure after the new $EA
	 * stream has landed — the final $EA_INFORMATION write below —
	 * can restore it instead of leaving the old info against the
	 * new stream (measured: create leaves qlen 0 against a full
	 * $EA, the entry invisible and silently overwritten by the
	 * next set; append loses the new entry the same way;
	 * replace-grow destroys the old value and hides the new
	 * one, durable across remount, ntfsck clean). The removal
	 * path below already restored from its own snapshot; this
	 * snapshot serves both. */
	old_ea_info = *p_ea_info;
	old_ea_buf = kvzalloc(all_ea_size ? all_ea_size : 1, GFP_NOFS);
	if (!old_ea_buf) {
		err = -ENOMEM;
		goto out;
	}
	memcpy(old_ea_buf, ea_buf, all_ea_size);

	err = ntfs_ea_lookup(ea_buf, ea_info_qsize, name, name_len, &ea_off,
			&ea_size);
	if (ea_info_qsize && !err) {
		if (flags & XATTR_CREATE) {
			err = -EEXIST;
			goto out;
		}

		/* PORT: upstream 41e1cf4ec10d: the stream snapshot
		 * taken above (round 311 hoisted it out of this
		 * removal-only branch) lets a failed metadata update
		 * below restore the standing pair. */

		/* PORT: upstream 650a2751c9ae: check the final $EA size
		 * before removing the old entry. The old code only checked
		 * the new entry's size at the end, after the shortened
		 * stream and $EA_INFORMATION were already committed, so a
		 * replacement that exceeds the $AttrDef limit destroyed the
		 * old value instead of failing cleanly. */
		if (val_size &&
		    ntfs_attr_size_bounds_check(ni->vol, AT_EA,
						ea_info_qsize - ea_size + new_ea_size)) {
			err = -EFBIG;
			goto out;
		}

		p_ea = (struct ea_attr *)(ea_buf + ea_off);

		if (val_size &&
		    le16_to_cpu(p_ea->ea_value_length) == val_size &&
		    !memcmp(p_ea->ea_name + p_ea->ea_name_length + 1, value,
			    val_size))
			goto out;

		le16_add_cpu(&p_ea_info->ea_length, 0 - ea_packed_size(p_ea));

		if (p_ea->flags & NEED_EA)
			le16_add_cpu(&p_ea_info->need_ea_count, -1);

		memmove((char *)p_ea, (char *)p_ea + ea_size, ea_info_qsize - (ea_off + ea_size));
		ea_info_qsize -= ea_size;
		p_ea_info->ea_query_length = cpu_to_le32(ea_info_qsize);

		/* PORT: upstream 41e1cf4ec10d: tear the $EA /
		 * $EA_INFORMATION pair down when the last entry is
		 * removed. This block did not exist in the port (the
		 * pair was left behind empty); it is restored here
		 * with the fix's restore-on-failure: if removing
		 * $EA_INFORMATION fails after $EA is gone, the
		 * original $EA is put back so the two stay consistent. */
		if ((flags & XATTR_REPLACE) && !val_size && !ea_info_qsize) {
			err = ntfs_attr_remove(ni, AT_EA, AT_UNNAMED, 0);
			if (err)
				goto out;

			err = ntfs_attr_remove(ni, AT_EA_INFORMATION, AT_UNNAMED, 0);
			if (err) {
				/* Restore the original $EA if $EA_INFORMATION removal failed. */
				ntfs_attr_add(ni, AT_EA, AT_UNNAMED, 0, old_ea_buf,
					      all_ea_size);
				ea_info_qsize = le32_to_cpu(old_ea_info.ea_query_length);
			}
			goto out;
		}

		/* PORT: upstream 41e1cf4ec10d: on removal, write the
		 * compacted $EA stream first and $EA_INFORMATION
		 * after it, restoring the original pair if either
		 * write fails. The old order (info first, then $EA)
		 * is gone: a replacement with a new value no longer
		 * commits the compacted stream here at all -- it
		 * falls through to alloc_new_ea, which rewrites the
		 * whole stream from offset zero. */
		if ((flags & XATTR_REPLACE) && !val_size) {
			err = ntfs_write_ea(ni, AT_EA, ea_buf, 0, ea_info_qsize, true, locked);
			if (err) {
				ntfs_write_ea(ni, AT_EA, old_ea_buf, 0,
					      all_ea_size, false, locked);
				goto out;
			}

			err = ntfs_write_ea(ni, AT_EA_INFORMATION, (char *)p_ea_info,
					    0, sizeof(struct ea_information), false, locked);
			if (err) {
				ntfs_write_ea(ni, AT_EA, old_ea_buf, 0,
					      all_ea_size, false, locked);
				ntfs_write_ea(ni, AT_EA_INFORMATION,
					      (char *)&old_ea_info, 0,
					      sizeof(old_ea_info), false, locked);
			}
			goto out;
		}
	} else {
		if (flags & XATTR_REPLACE) {
			err = -ENODATA;
			goto out;
		}

		/* PORT: upstream 650a2751c9ae: check the final $EA size
		 * before adding the new entry (same reason as above). */
		if (ntfs_attr_size_bounds_check(ni->vol, AT_EA,
						ea_info_qsize + new_ea_size)) {
			err = -EFBIG;
			goto out;
		}
	}
alloc_new_ea:
	/* PORT: upstream 41e1cf4ec10d: build the complete $EA
	 * stream in memory -- the surviving compacted entries
	 * followed by the new one -- and rewrite it from offset
	 * zero below, instead of appending the new entry at
	 * ea_info_qsize after a separately committed compacted
	 * stream. */
	new_ea_buf = kvzalloc(ea_info_qsize + new_ea_size, GFP_NOFS);
	if (!new_ea_buf) {
		err = -ENOMEM;
		goto out;
	}
	if (ea_info_qsize)
		memcpy(new_ea_buf, ea_buf, ea_info_qsize);
	kvfree(ea_buf);
	ea_buf = new_ea_buf;
	p_ea = (struct ea_attr *)(ea_buf + ea_info_qsize);

	/*
	 * EA and REPARSE_POINT compatibility not checked any more,
	 * required by Windows 10, but having both may lead to
	 * problems with earlier versions.
	 */
	memcpy(p_ea->ea_name, name, name_len);
	p_ea->ea_name_length = name_len;
	p_ea->ea_name[name_len] = 0;
	/* Round 314: value may be NULL for a zero-length set;
	 * memcpy with a NULL source is UB even at size 0 (UBSan). */
	if (val_size)
		memcpy(p_ea->ea_name + name_len + 1, value, val_size);
	p_ea->ea_value_length = cpu_to_le16(val_size);
	p_ea->next_entry_offset = cpu_to_le32(new_ea_size);

	ea_packed = le16_to_cpu(p_ea_info->ea_length) + ea_packed_size(p_ea);
	p_ea_info->ea_length = cpu_to_le16(ea_packed);
	p_ea_info->ea_query_length = cpu_to_le32(ea_info_qsize + new_ea_size);

	/* PORT: upstream 650a2751c9ae: the $EA size check moved earlier
	 * (see above); only the packed-size test remains here. */
	if (ea_packed > 0xffff) {
		err = -EFBIG;
		goto out;
	}

	/*
	 * no EA or EA_INFORMATION : add them
	 */
	/* PORT: upstream 41e1cf4ec10d: the whole stream (surviving
	 * entries + new entry) is written from offset zero, not
	 * appended at ea_info_qsize. */
	if (!ntfs_attr_exist(ni, AT_EA, AT_UNNAMED, 0)) {
		err = ntfs_attr_add(ni, AT_EA, AT_UNNAMED, 0, ea_buf,
				    ea_info_qsize + new_ea_size);
		if (err)
			goto out;
	} else {
		err = ntfs_write_ea(ni, AT_EA, ea_buf, 0,
				    ea_info_qsize + new_ea_size, true, locked);
		if (err)
			/* Round 314 (round-311 follow-up (b)): a
			 * partial stream write has already landed
			 * part of the new stream over the standing
			 * one — restore the snapshot pair exactly
			 * as on the info-write failure below
			 * (measured pre-fix: replace-grow destroys
			 * the old value and the next successful set
			 * silently loses its own entry against the
			 * torn stream; non-resident replace leaves
			 * a mixed old/new value, durable across
			 * remount). */
			goto restore_pair;
	}

	/* Keep the local size in sync with the $EA_INFORMATION just
	 * written: on the create path ea_info_qsize is 0 (there was no
	 * $EA), so without this the out: label below sees 0 and clears
	 * the HasEA flag even though the $EA was just created, and a
	 * same-mount getxattr returns -ENODATA until remount. Fork-found
	 * bug, no upstream fix in the v7.1 -> v7.3 drift. (Upstream
	 * ac727d86fb84, ported below, closes the failure hole this
	 * used to leave open: the flag is now only updated on
	 * success, so a set that fails after this point leaves the
	 * flag untouched instead of setting it.) */
	ea_info_qsize += new_ea_size;

	err = ntfs_write_ea(ni, AT_EA_INFORMATION, (char *)p_ea_info, 0,
			sizeof(struct ea_information), false, locked);
	if (err) {
	restore_pair:
		/* Round 311 (round-224 follow-up (b)): the $EA stream
		 * landed but its info did not — the pair is torn
		 * (old/zero info against the new stream; see the
		 * snapshot above for the measured shapes). Restore
		 * the standing pair, mirroring the removal path:
		 * on the create path there was no pair, so tear the
		 * just-created one down whole (the round-224 out:
		 * cleanup alone would keep the $EA, since it fires
		 * only when the $EA is absent); otherwise write the
		 * old stream back first — the info still holds the
		 * old values, so the pair is consistent again even
		 * if the info restore write also fails — then the
		 * old info. Best effort, as on the removal path: a
		 * restore failure leaves the tear, no worse than
		 * before. The handler's abort/force-write handling
		 * is untouched: allocations the teardown/restore
		 * frees are covered by the abort-append undo's
		 * conditional ownership (round 286), and the
		 * force-write gate lands the restored state. */
		if (added_ea_info) {
			ntfs_attr_remove(ni, AT_EA, AT_UNNAMED, 0);
			ntfs_attr_remove(ni, AT_EA_INFORMATION, AT_UNNAMED, 0);
			added_ea_info = false;
		} else if (old_ea_buf) {
			ntfs_write_ea(ni, AT_EA, old_ea_buf, 0,
				      all_ea_size, true, locked);
			ntfs_write_ea(ni, AT_EA_INFORMATION,
				      (char *)&old_ea_info, 0,
				      sizeof(old_ea_info), false, locked);
		}
		goto out;
	}

	if (packed_ea_size)
		*packed_ea_size = p_ea_info->ea_length;
	mark_mft_record_dirty(ni);
out:
	/* Round 224 (round-223 follow-up (a)): a failed create must
	 * not leave a half-created pair behind. create_ea_info adds
	 * $EA_INFORMATION before alloc_new_ea adds $EA; when the $EA
	 * never lands (truncate -ENOSPC on a full volume, -EFBIG from
	 * the packed-size check, -ENOMEM building the new stream) the
	 * info stays and the next set fails -ENOENT — the $EA read at
	 * the top returns ERR_PTR(-ENOENT) for the missing $EA, and
	 * the !ea_buf branch below it never fires because readall
	 * returns an error pointer, never NULL. Remove the info this
	 * call added, but only when the $EA is really absent: if the
	 * $EA survived (its own cleanup failed) the pair is whole
	 * and must stay that way, and after the $EA landed (the final
	 * info-write failure) removing the info would leave the $EA
	 * without it. Never fires on the update/remove paths, where
	 * the info pre-existed, or on success. */
	if (err && added_ea_info &&
	    !ntfs_attr_exist(ni, AT_EA, AT_UNNAMED, 0))
		ntfs_attr_remove(ni, AT_EA_INFORMATION, AT_UNNAMED, 0);
	/* PORT: upstream ac727d86fb84: only update the HasEA flag
	 * on success. The exit path used to update it
	 * unconditionally, so an error before ea_info_qsize was
	 * set (e.g. a failed $EA read) cleared the flag and hid
	 * existing on-disk EAs until the inode was evicted. */
	if (!err) {
		if (ea_info_qsize > 0)
			NInoSetHasEA(ni);
		else
			NInoClearHasEA(ni);
		/*
		 * PORT (upstream 4d730a4dd78c): a removed $LXMOD means
		 * the per-file mode no longer exists, so mode_of()
		 * must fall back to the mount masks.
		 */
		if ((flags & XATTR_REPLACE) && !val_size &&
		    name_len == sizeof("$LXMOD") - 1 &&
		    !memcmp(name, "$LXMOD", sizeof("$LXMOD") - 1))
			NInoClearHasLXMOD(ni);
	}

	kvfree(ea_buf);
	kvfree(old_ea_buf);
	kvfree(p_ea_info);

	return err;
}

/*
 * Test hook: whether the $EA / $EA_INFORMATION pair exists on the
 * file (bit 1 = $EA, bit 2 = $EA_INFORMATION). The test TU cannot
 * call ntfs_attr_exist() itself (attrib.h is not includable --
 * struct ntfs_attr collides with ntfscore.h), so the check lives
 * here. Used by the 41e1cf4ec10d test to assert the pair is torn
 * down when the last EA entry is removed.
 */
int ntfs_ea_pair_exists_vfs(struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	int r = 0;

	if (ntfs_attr_exist(ni, AT_EA, AT_UNNAMED, 0))
		r |= 1;
	if (ntfs_attr_exist(ni, AT_EA_INFORMATION, AT_UNNAMED, 0))
		r |= 2;
	return r;
}

/*
 * Test hook: remove the $LXMOD EA from a file. The VFS handler gates
 * $LX* names for every caller through it (ntfs_is_reserved_lxattr),
 * so the test cannot strip the per-file mode the driver writes on
 * every create -- and without stripping it, mode_of() returns the
 * $LXMOD mode and the $SD mode is never observed. The §2.2 ACL test
 * needs a file with a security descriptor and no $LXMOD, the state
 * Windows leaves. This calls the same ntfs_set_ea() removal the
 * handler uses, under the same mrec_lock; it deliberately bypasses
 * the handler's reserved-name gate and its journal transaction (the
 * test unmounts cleanly afterwards, which flushes the dirty record).
 * Returns 0 or a negative errno.
 */
int ntfs_ea_remove_lxmod_vfs(struct inode *vi)
{
	int err;

	mutex_lock(&NTFS_I(vi)->mrec_lock);
	err = ntfs_set_ea(vi, "$LXMOD", sizeof("$LXMOD") - 1, NULL, 0,
			  XATTR_REPLACE, NULL, true);
	mutex_unlock(&NTFS_I(vi)->mrec_lock);
	return err;
}

/*
 * Test hook: strip all the WSL $LX* EAs from a file, tearing the
 * $EA / $EA_INFORMATION pair down entirely when the last entry
 * goes (upstream 41e1cf4ec10d). The VFS handler gates $LX* names
 * for every caller through it (ntfs_is_reserved_lxattr), so the
 * tests cannot remove them through it; this calls the same
 * ntfs_set_ea() removal the handler uses, under the same
 * mrec_lock, and deliberately bypasses the handler's reserved-name
 * gate and its journal transaction (the test unmounts cleanly
 * afterwards, which flushes the dirty record). A file with no pair
 * is the state Windows leaves for files without EAs, and it is
 * what the G61 first-extension test needs: an EA set on it
 * CREATES the pair via ntfs_attr_add. Returns 0 or the first
 * non-ENODATA errno (-ENODATA per entry is ignored: an entry may
 * not exist).
 */
int ntfs_ea_strip_wsl_vfs(struct inode *vi)
{
	static const char *const names[] = {
		"$LXUID", "$LXGID", "$LXMOD", "$LXDEV",
	};
	size_t i;
	int err = 0;

	mutex_lock(&NTFS_I(vi)->mrec_lock);
	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		int r;

		/* G71 fixed ntfs_set_ea to fail -ENODATA on a removal
		 * on a pair-less file (it used to fall into
		 * create_ea_info -> alloc_new_ea and add a zero-length
		 * entry for the name); the early-out below stays as a
		 * cheap guard so the loop never makes the call. */
		if (!ntfs_ea_pair_exists_vfs(vi))
			break;
		r = ntfs_set_ea(vi, names[i], strlen(names[i]), NULL, 0,
				XATTR_REPLACE, NULL, true);
		if (r && r != -ENODATA && !err)
			err = r;
	}
	mutex_unlock(&NTFS_I(vi)->mrec_lock);
	return err;
}

/*
 * Check for the presence of an EA "$LXDEV" (used by WSL)
 * and return its value as a device address
 */
int ntfs_ea_get_wsl_inode(struct inode *inode, dev_t *rdevp, unsigned int flags,
			  bool *has_lxmod)
{
	int err;
	__le32 v;

	/* Upstream 4d730a4dd78c: record whether $LXMOD was found. */
	*has_lxmod = false;

	if (!(flags & NTFS_VOL_UID)) {
		/* Load uid to lxuid EA */
		err = ntfs_get_ea(inode, "$LXUID", sizeof("$LXUID") - 1, &v,
				sizeof(v), false);
		/*
		 * Upstream 4d730a4dd78c: continue loading even when an
		 * optional $LXUID is missing -- chmod may create only
		 * $LXMOD. The old code returned the error (or -EIO on a
		 * short read) and never reached $LXMOD.
		 */
		if (err == sizeof(v))
			i_uid_write(inode, le32_to_cpu(v));
	}

	if (!(flags & NTFS_VOL_GID)) {
		/* Load gid to lxgid EA */
		err = ntfs_get_ea(inode, "$LXGID", sizeof("$LXGID") - 1, &v,
				sizeof(v), false);
		if (err == sizeof(v))
			i_gid_write(inode, le32_to_cpu(v));
	}

	/* Load mode to lxmod EA */
	err = ntfs_get_ea(inode, "$LXMOD", sizeof("$LXMOD") - 1, &v, sizeof(v), false);
	if (err == sizeof(v)) {
		inode->i_mode = le32_to_cpu(v);
		*has_lxmod = true;
	} else {
		/* Everyone gets all permissions. */
		inode->i_mode |= 0777;
	}

	/* Load mode to lxdev EA */
	err = ntfs_get_ea(inode, "$LXDEV", sizeof("$LXDEV") - 1, &v, sizeof(v), false);
	if (err == sizeof(v))
		*rdevp = le32_to_cpu(v);
	err = 0;

	return err;
}

int ntfs_ea_set_wsl_inode(struct inode *inode, dev_t rdev, __le16 *ea_size,
		unsigned int flags)
{
	__le32 v;
	int err = 0;

	if (ea_size)
		*ea_size = 0;

	if (flags & NTFS_EA_UID) {
		/* Store uid to lxuid EA */
		v = cpu_to_le32(i_uid_read(inode));
		err = ntfs_set_ea(inode, "$LXUID", sizeof("$LXUID") - 1, &v,
				sizeof(v), 0, ea_size, true);
		if (err)
			return err;
	}

	if (flags & NTFS_EA_GID) {
		/* Store gid to lxgid EA */
		v = cpu_to_le32(i_gid_read(inode));
		err = ntfs_set_ea(inode, "$LXGID", sizeof("$LXGID") - 1, &v,
				sizeof(v), 0, ea_size, true);
		if (err)
			return err;
	}

	if (flags & NTFS_EA_MODE) {
		/* Store mode to lxmod EA */
		v = cpu_to_le32(inode->i_mode);
		err = ntfs_set_ea(inode, "$LXMOD", sizeof("$LXMOD") - 1, &v,
				sizeof(v), 0, ea_size, true);
		if (err)
			return err;
		/*
		 * PORT (upstream 4d730a4dd78c): the per-file mode now
		 * exists on disk, so mode_of() must report it instead
		 * of the mount masks. Set here rather than at each
		 * caller: create, setattr and the WSL xattr set path
		 * all store $LXMOD through this function.
		 */
		NInoSetHasLXMOD(NTFS_I(inode));
	}

	if (rdev) {
		v = cpu_to_le32(rdev);
		err = ntfs_set_ea(inode, "$LXDEV", sizeof("$LXDEV") - 1, &v, sizeof(v),
				0, ea_size, true);
	}

	return err;
}

/*
 * ntfs_migrate_symlink_ea - strip $EA from a pre-e6b3418 symlink
 * @vi:		VFS inode of a symlink, just loaded
 *
 * [MS-FSA] states that reparse points and extended attributes are mutually
 * exclusive. Builds before e6b3418 wrote $LXUID/$LXGID/$LXMOD on every
 * inode, symlinks included, so every link they made carries $EA and
 * $EA_INFORMATION. chkdsk enforces the rule by recomputing each directory
 * index entry's duplicated $FILE_NAME from the MFT record and writing the
 * EA form of the union -- packed size 0x2d, reserved 0x0f -- over the
 * reparse tag; Windows then lists the link as a zero-byte file, or as a
 * plain directory for a directory-record link (docs/UPSTREAM-BUGS.md
 * finding 23).
 *
 * New links carry no $EA. This migrates an old one the first time it is
 * loaded on a read-write mount: remove $EA and $EA_INFORMATION, clear the
 * HasEA flag, and rewrite the parent index entry's union to the real
 * reparse tag with ntfs_inode_sync_filename(), so Windows lists it as a
 * link again without waiting for the next chkdsk. Nothing is lost: a
 * symlink's mode is 0777 by definition and uid/gid are mount-wide under
 * noowners.
 *
 * Best-effort: on any failure the link is left as it was -- still usable
 * on the Mac, and the next chkdsk would still rewrite its index entry.
 * Read-only mounts never migrate: a dirty volume mounts read-only, and
 * migration is a write.
 */
void ntfs_migrate_symlink_ea(struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	int err;

	if (IS_RDONLY(vi))
		return;
	if (!NInoHasEA(ni) && !ntfs_attr_exist(ni, AT_EA, AT_UNNAMED, 0))
		return;

	/* $EA first: $EA_INFORMATION describes it. */
	if (ntfs_attr_exist(ni, AT_EA, AT_UNNAMED, 0)) {
		err = ntfs_attr_remove(ni, AT_EA, AT_UNNAMED, 0);
		if (err) {
			ntfs_error(vi->i_sb,
				   "Failed to strip $EA from symlink 0x%llx (%d); leaving it.\n",
				   (unsigned long long)ni->mft_no, err);
			return;
		}
	}
	if (ntfs_attr_exist(ni, AT_EA_INFORMATION, AT_UNNAMED, 0)) {
		err = ntfs_attr_remove(ni, AT_EA_INFORMATION, AT_UNNAMED, 0);
		if (err) {
			ntfs_error(vi->i_sb,
				   "Failed to strip $EA_INFORMATION from symlink 0x%llx (%d); leaving it.\n",
				   (unsigned long long)ni->mft_no, err);
			return;
		}
	}
	NInoClearHasEA(ni);
	/* PORT (upstream 4d730a4dd78c): $EA is gone entirely, so $LXMOD
	 * is gone with it; mode_of() must fall back to the masks. */
	NInoClearHasLXMOD(ni);
	/* A later writeback re-syncs the index too if the direct sync below
	 * fails partway (e.g. the parent is gone). */
	NInoSetFileNameDirty(ni);
	err = ntfs_inode_sync_filename(ni, false);
	if (err)
		ntfs_debug("Symlink 0x%llx migrated off $EA; index sync deferred (%d).\n",
			   (unsigned long long)ni->mft_no, err);
}

ssize_t ntfs_listxattr(struct dentry *dentry, char *buffer, size_t size)
{
	struct inode *inode = d_inode(dentry);
	struct ntfs_inode *ni = NTFS_I(inode);
	const struct ea_attr *p_ea;
	s64 offset, ea_buf_size, ea_info_size;
	s64 ea_size;
	u32 next;
	int err = 0;
	u32 ea_info_qsize;
	char *ea_buf = NULL;
	ssize_t ret = 0;
	struct ea_information *ea_info;

	if (!NInoHasEA(ni))
		return 0;

	mutex_lock(&NTFS_I(inode)->mrec_lock);
	ea_info = ntfs_attr_readall_locked(ni, AT_EA_INFORMATION, NULL, 0,
			&ea_info_size);
	if (IS_ERR(ea_info)) {
		err = PTR_ERR(ea_info);
		ea_info = NULL;
		goto out;
	}
	if (ea_info_size != sizeof(struct ea_information)) {
		err = -EIO;
		goto out;
	}

	ea_info_qsize = le32_to_cpu(ea_info->ea_query_length);

	ea_buf = ntfs_attr_readall_locked(ni, AT_EA, NULL, 0, &ea_buf_size);
	if (IS_ERR(ea_buf)) {
		err = PTR_ERR(ea_buf);
		ea_buf = NULL;
		goto out;
	}

	if (ea_info_qsize > ea_buf_size || ea_info_qsize == 0)
		goto out;

	if (ea_info_qsize < sizeof(struct ea_attr)) {
		err = -EIO;
		goto out;
	}

	offset = 0;
	do {
		p_ea = (const struct ea_attr *)&ea_buf[offset];
		next = le32_to_cpu(p_ea->next_entry_offset);
		ea_size = next ? next : (ea_info_qsize - offset);

		if (ea_size < sizeof(struct ea_attr) ||
		    offset + ea_size > ea_info_qsize) {
			err = -EIO;
			goto out;
		}

		if ((int)p_ea->ea_name_length + 1 >
			ea_size - offsetof(struct ea_attr, ea_name)) {
			err = -EIO;
			goto out;
		}

		if (buffer) {
			if (ret + p_ea->ea_name_length + 1 > size) {
				err = -ERANGE;
				goto out;
			}

			memcpy(buffer + ret, p_ea->ea_name, p_ea->ea_name_length);
			buffer[ret + p_ea->ea_name_length] = 0;
		}

		ret += p_ea->ea_name_length + 1;
		offset += ea_size;
	} while (next > 0 && offset < ea_info_qsize);

out:
	mutex_unlock(&NTFS_I(inode)->mrec_lock);
	kvfree(ea_info);
	kvfree(ea_buf);

	return err ? err : ret;
}

// clang-format off
#define SYSTEM_DOS_ATTRIB     "system.dos_attrib"
#define SYSTEM_NTFS_ATTRIB    "system.ntfs_attrib"
#define SYSTEM_NTFS_ATTRIB_BE "system.ntfs_attrib_be"
// clang-format on

static int ntfs_getxattr(const struct xattr_handler *handler,
		struct dentry *unused, struct inode *inode, const char *name,
		void *buffer, size_t size)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	int err;

	if (NVolShutdown(ni->vol))
		return -EIO;

	if (!strcmp(name, SYSTEM_DOS_ATTRIB)) {
		if (!buffer) {
			err = sizeof(u8);
		} else if (size < sizeof(u8)) {
			/* PORT: upstream ada728801999: an undersized
			 * buffer is -ERANGE, not -ENODATA (which would
			 * tell userspace the attribute does not exist). */
			err = -ERANGE;
		} else {
			err = sizeof(u8);
			*(u8 *)buffer = (u8)(le32_to_cpu(ni->flags) & 0x3F);
		}
		goto out;
	}

	if (!strcmp(name, SYSTEM_NTFS_ATTRIB) ||
	    !strcmp(name, SYSTEM_NTFS_ATTRIB_BE)) {
		if (!buffer) {
			err = sizeof(u32);
		} else if (size < sizeof(u32)) {
			/* PORT: upstream ada728801999, same as above. */
			err = -ERANGE;
		} else {
			err = sizeof(u32);
			*(u32 *)buffer = le32_to_cpu(ni->flags);
			if (!strcmp(name, SYSTEM_NTFS_ATTRIB_BE))
				*(__be32 *)buffer = cpu_to_be32(*(u32 *)buffer);
		}
		goto out;
	}

	mutex_lock(&ni->mrec_lock);
	err = ntfs_get_ea(inode, name, strlen(name), buffer, size, true);
	mutex_unlock(&ni->mrec_lock);

out:
	return err;
}

/*
 * Validate a userspace-supplied file-attributes value before it is
 * applied. Upstream 2bef615ebf28, ported verbatim: on a WOF file the
 * SPARSE and REPARSE_POINT bits are structural -- the file IS a
 * sparse reparse point -- so any setxattr that would change them is
 * refused with -EPERM. The DOS_ATTRIB path preserves those bits
 * from ni->flags (see below), so an ordinary DOS-attribute set on a
 * WOF file passes this check; only a NTFS_ATTRIB set that drops or
 * adds them fails.
 */
static int ntfs_validate_fattr(struct ntfs_inode *ni, __le32 fattr)
{
	const __le32 wof_flags = FILE_ATTR_SPARSE_FILE |
				 FILE_ATTR_REPARSE_POINT;

	if (NInoWofCompressed(ni) && ((ni->flags ^ fattr) & wof_flags))
		return -EPERM;

	return 0;
}

/* See ea.h: non-static so tests can drive it directly. */
static int ntfs_new_attr_flags(struct ntfs_inode *ni, __le32 fattr)
{
	struct ntfs_attr_search_ctx *ctx;
	struct mft_record *m;
	struct attr_record *a;
	__le16 new_aflags;
	u16 old_name_ofs, old_mp_ofs;
	int mp_size, mp_ofs, name_ofs, old_arec_size, arec_size, err;

	m = map_mft_record(ni);
	if (IS_ERR(m))
		return PTR_ERR(m);

	ctx = ntfs_attr_get_search_ctx(ni, m);
	if (!ctx) {
		err = -ENOMEM;
		goto err_out;
	}

	err = ntfs_attr_lookup(ni->type, ni->name, ni->name_len,
			CASE_SENSITIVE, 0, NULL, 0, ctx);
	if (err) {
		err = -EINVAL;
		goto err_out;
	}

	a = ctx->attr;
	new_aflags = ctx->attr->flags;

	if (fattr & FILE_ATTR_SPARSE_FILE)
		new_aflags |= ATTR_IS_SPARSE;
	else
		new_aflags &= ~ATTR_IS_SPARSE;

	if (fattr & FILE_ATTR_COMPRESSED)
		new_aflags |= ATTR_IS_COMPRESSED;
	else
		new_aflags &= ~ATTR_IS_COMPRESSED;

	if (new_aflags == a->flags) {
		err = 0;
		goto err_out;
	}

	/*
	 * WOF detection (round 42): a WOF file's $DATA flags are
	 * defined by its reparse payload (sparse, never natively
	 * compressed). Setting native compression here would corrupt
	 * the WOF structure and make the file unopenable on remount
	 * (the inode load refuses native compression on a WOF
	 * file). Refuse any real flag change; a no-op set (same
	 * flags) is allowed through. The SPARSE/REPARSE bits are
	 * already guarded by ntfs_validate_fattr() at the setxattr
	 * entry points, which runs before this function.
	 */
	if (NInoWofCompressed(ni)) {
		err = -EOPNOTSUPP;
		goto err_out;
	}

	if ((new_aflags & (ATTR_IS_SPARSE | ATTR_IS_COMPRESSED)) ==
			  (ATTR_IS_SPARSE | ATTR_IS_COMPRESSED)) {
		pr_err("file can't be sparsed and compressed\n");
		err = -EOPNOTSUPP;
		goto err_out;
	}

	if (!a->non_resident) {
		if (!(new_aflags & (ATTR_IS_SPARSE | ATTR_IS_COMPRESSED))) {
			err = 0;
			goto err_out;
		}

		if (le32_to_cpu(a->data.resident.value_length)) {
			pr_err("Can't change sparse/compressed for non-empty file");
			err = -EOPNOTSUPP;
			goto err_out;
		}

		err = ntfs_attr_make_non_resident(ni, 0);
		if (err)
			goto err_out;

		ntfs_attr_reinit_search_ctx(ctx);
		err = ntfs_attr_lookup(ni->type, ni->name,
				ni->name_len, CASE_SENSITIVE,
				0, NULL, 0, ctx);
		if (err) {
			err = -EINVAL;
			goto err_out;
		}
		a = ctx->attr;
	} else {
		if (a->data.non_resident.data_size) {
			pr_err("Can't change sparsed/compressed for non-empty file");
			err = -EOPNOTSUPP;
			goto err_out;
		}
	}

	old_name_ofs = le16_to_cpu(a->name_offset);
	old_mp_ofs = le16_to_cpu(a->data.non_resident.mapping_pairs_offset);

	if (new_aflags & (ATTR_IS_SPARSE | ATTR_IS_COMPRESSED))
		name_ofs = (offsetof(struct attr_record,
				     data.non_resident.compressed_size) +
					sizeof(a->data.non_resident.compressed_size) + 7) & ~7;
	else
		name_ofs = (offsetof(struct attr_record,
				     data.non_resident.compressed_size) + 7) & ~7;

	mp_size = ntfs_get_size_for_mapping_pairs(ni->vol, ni->runlist.rl, 0, -1, -1);
	if (unlikely(mp_size < 0)) {
		err = mp_size;
		ntfs_debug("Failed to get size for mapping pairs array, error code %i.\n", err);
		goto err_out;
	}

	mp_ofs = (name_ofs + a->name_length * sizeof(__le16) + 7) & ~7;
	arec_size = (mp_ofs + mp_size + 7) & ~7;
	old_arec_size = le32_to_cpu(a->length);

	/*
	 * Move payloads before shrinking the record. Otherwise resizing moves
	 * the following attribute over the old payload before it can be copied.
	 *
	 * When offsets increase, move mapping_pairs first to avoid name
	 * overwriting the start of mapping_pairs.
	 */
	if (arec_size < old_arec_size) {
		if (name_ofs > old_name_ofs) {
			/* Payload offsets increased: move mapping pairs first. */
			if (mp_ofs != old_mp_ofs)
				memmove((u8 *)a + mp_ofs,
						(u8 *)a + old_mp_ofs,
						mp_size);
			if (a->name_length && name_ofs != old_name_ofs)
				memmove((u8 *)a + name_ofs,
						(u8 *)a + old_name_ofs,
						a->name_length *
							sizeof(__le16));
		} else {
			/* Payload offsets decreased or unchanged: move name first. */
			if (a->name_length && name_ofs != old_name_ofs)
				memmove((u8 *)a + name_ofs,
						(u8 *)a + old_name_ofs,
						a->name_length *
							sizeof(__le16));
			if (mp_ofs != old_mp_ofs)
				memmove((u8 *)a + mp_ofs,
						(u8 *)a + old_mp_ofs,
						mp_size);
		}
	}

	err = ntfs_attr_record_resize(ctx->mrec, a, arec_size);
	if (unlikely(err))
		goto err_out;

	/*
	 * When compressed/sparse state changes, the non-resident header grows or
	 * shrinks by the compressed_size field. Update the in-record payload layout
	 * to match the new offsets before exposing the new mapping_pairs_offset.
	 */
	if (arec_size > old_arec_size) {
		if (mp_ofs != old_mp_ofs)
			memmove((u8 *)a + mp_ofs, (u8 *)a + old_mp_ofs, mp_size);
		if (a->name_length)
			memmove((u8 *)a + name_ofs, (u8 *)a + old_name_ofs,
				a->name_length * sizeof(__le16));
	}

	if (new_aflags & (ATTR_IS_SPARSE | ATTR_IS_COMPRESSED)) {
		a->data.non_resident.compression_unit = 0;
		if (new_aflags & ATTR_IS_COMPRESSED || ni->vol->major_ver < 3)
			a->data.non_resident.compression_unit = 4;
		a->data.non_resident.compressed_size = 0;
		ni->itype.compressed.size = 0;
		if (a->data.non_resident.compression_unit) {
			ni->itype.compressed.block_size = 1U <<
				(a->data.non_resident.compression_unit +
				 ni->vol->cluster_size_bits);
			ni->itype.compressed.block_size_bits =
					ffs(ni->itype.compressed.block_size) -
					1;
			ni->itype.compressed.block_clusters = 1U <<
					a->data.non_resident.compression_unit;
		} else {
			ni->itype.compressed.block_size = 0;
			ni->itype.compressed.block_size_bits = 0;
			ni->itype.compressed.block_clusters = 0;
		}
	} else {
		a->data.non_resident.compression_unit = 0;
	}

	a->name_offset = cpu_to_le16(name_ofs);
	a->data.non_resident.mapping_pairs_offset = cpu_to_le16(mp_ofs);

	a->flags = new_aflags;

	if (new_aflags & ATTR_IS_SPARSE) {
		NInoSetSparse(ni);
		ni->flags |= FILE_ATTR_SPARSE_FILE;
	} else {
		NInoClearSparse(ni);
		ni->flags &= ~FILE_ATTR_SPARSE_FILE;
	}

	if (new_aflags & ATTR_IS_COMPRESSED) {
		NInoSetCompressed(ni);
		ni->flags |= FILE_ATTR_COMPRESSED;
	} else {
		NInoClearCompressed(ni);
		ni->flags &= ~FILE_ATTR_COMPRESSED;
	}

	/* The SPARSE/COMPRESSED bits above are $SI flags, so the
	 * parent's $FILE_NAME dup must be re-synced at writeback.
	 * ntfs_new_attr_flags sets ni->flags itself, so the
	 * handler's set_fattr guard (ni->flags != fattr) is already
	 * false when the conversion runs and never marks the name
	 * dirty — the parent's dup went stale on disk until a
	 * replay re-applied it. Mark it here, where the bits
	 * change (a no-change set returns early above). */
	NInoSetFileNameDirty(ni);

	mark_mft_record_dirty(ctx->ntfs_ino);
err_out:
	if (ctx)
		ntfs_attr_put_search_ctx(ctx);
	unmap_mft_record(ni);
	return err;
}

static bool ntfs_is_reserved_lxattr(const char *name)
{
	return !strcmp(name, "$LXUID") || !strcmp(name, "$LXGID") ||
	       !strcmp(name, "$LXMOD") || !strcmp(name, "$LXDEV");
}

/*
 * PORT: upstream ea6a67ef6445 gates reserved $LX* writes on
 * capable(CAP_SYS_ADMIN). The port has no credential plumbing in
 * the VFS layer -- the FSKit extension runs as the mounting user
 * and operations carry no capability -- so every caller through
 * this handler is unprivileged. Internal WSL creation bypasses
 * this handler (ntfs_ea_set_wsl_inode() calls ntfs_set_ea()
 * directly), so rejecting here breaks nothing the driver does
 * itself.
 */
static bool ntfs_caller_is_privileged(void)
{
	return false;
}

/* Pre-force-write test hook (round 131, G73). Declared in
 * core/vfs/vfs.h; core/ntfs does not include vfs.h. Called in
 * ntfs_setxattr() below after the transaction closes and before
 * the op-end force-write, exactly when the op grew the extent
 * count. NULL by default: no behaviour change when unset. */
extern void (*ntfs_test_pre_force_write_hook)(void);

/*
 * Flush the $EA value clusters to disk (round 194): the $EA value
 * is written through the page cache (ntfs_write_ea's pwrite,
 * sync=false), so after the op it lives in dirty folios only —
 * measured on the round-185 base, the value cluster is still
 * 0xab fill on disk after the op. The op-end force-write writes
 * records, not values, so without this flush a crash leaves the
 * extent record pointing at a stale value cluster. The value
 * must land BEFORE the records that reference it (the extent
 * record's $EA runs), so the caller runs this before
 * ntfs_setxattr_force_write_extent. A resident $EA has no pages
 * (no-op); no $EA at all fails closed here, and the caller
 * skips the flush in that case (round 221 teardown, round 239
 * single-record removal) so the removal still lands.
 */
/* Round 201 test hook: when set, ntfs_ea_flush_value fails closed,
 * modelling a value-flush failure — the op-end force-write is
 * skipped entirely and the flag is set for the next begin to retry.
 * 0 by default: no behaviour change when unset. Defined in ea.c. */
int ntfs_test_fail_ea_value_flush = 0;

static int ntfs_ea_flush_value(struct inode *inode)
{
	struct inode *ea_vi;
	int err;

	if (ntfs_test_fail_ea_value_flush)
		return -EIO;
	ea_vi = ntfs_attr_iget(inode, AT_EA, NULL, 0);
	if (IS_ERR(ea_vi))
		return PTR_ERR(ea_vi);
	err = filemap_write_and_wait(ea_vi->i_mapping);
	iput(ea_vi);
	return err;
}

/* Round 225 test hook: add a bare $EA_INFORMATION with the given
 * ea_query_length and no $EA — the on-disk half-pair shape (round
 * 224 follow-up (a)). The test builds the fixture with it, then
 * remounts so the record on disk is the half-pair. Test-only; no
 * production caller. */
int ntfs_test_add_ea_info_only(struct inode *vi, u32 qlen)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	/* struct ea_information, 8 bytes: ea_length, need_ea_count,
	 * ea_query_length (LE32 at offset 4). */
	u8 val[8] = { 0, 0, 0, 0,
		(u8)(qlen & 0xff), (u8)((qlen >> 8) & 0xff),
		(u8)((qlen >> 16) & 0xff), (u8)((qlen >> 24) & 0xff) };

	return ntfs_attr_add(ni, AT_EA_INFORMATION, AT_UNNAMED, 0, val, 8);
}

/* Round 291 test hook: add a bare $EA holding one packed entry
 * (user.old = 16 'O' bytes) and no $EA_INFORMATION — the other
 * on-disk half-pair shape, a stale/foreign volume artifact. The
 * test builds the fixture with it, then remounts so the record
 * on disk is the half-pair. Test-only; no production caller. */
int ntfs_test_add_ea_only(struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	/* struct ea_attr: next_entry_offset, flags, name_length,
	 * value_length, name + NUL, value; 4-byte aligned. */
	u8 val[40] = { 0 };
	u32 size = ALIGN(8 + 8 + 1 + 16, 4);

	*(__le32 *)val = cpu_to_le32(size);
	val[5] = 8;			/* ea_name_length */
	*(__le16 *)(val + 6) = cpu_to_le16(16);
	memcpy(val + 8, "user.old", 9);
	memset(val + 8 + 9, 'O', 16);
	return ntfs_attr_add(ni, AT_EA, AT_UNNAMED, 0, val, size);
}

static int ntfs_setxattr(const struct xattr_handler *handler,
		struct mnt_idmap *idmap, struct dentry *unused,
		struct inode *inode, const char *name, const void *value,
		size_t size, int flags)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	struct ntfs_journal_ea *et = NULL;
	struct ntfs_journal_setattr *st = NULL;
	int extents_before = 0;
	/* Round 202: whether this op allocated anything ($MFT
	 * records or clusters), read off the live ledger just
	 * before the finish ends it (below). */
	bool op_allocated = false;
	/* Round 239: the op-end force-write gate's inputs —
	 * whether this op successfully mutated the $EA pair on
	 * the $EA path (the flags path never sets it) and
	 * whether the mutation stands unjournaled (no
	 * transaction, an err-path/map abort, or the finish
	 * aborted). */
	bool ea_changed = false;
	bool ea_unjournaled = true;
	int err;
	__le32 fattr;

	if (NVolShutdown(ni->vol))
		return -EIO;

	/* Round 282: a previous EA op on this inode failed its
	 * value flush, so its extent record was never force-written
	 * (NI_EaExtentUnwritten). This op's finish would stage
	 * records referencing that extent; a crash then replays
	 * -22 (the extent is neither on disk nor in the log) and
	 * loses every later committed transaction. Land the record
	 * now — value flush first, as at op end — or fail closed
	 * before any mutation. The compensating transaction from
	 * the failed op is still ACTIVE until the force-write's
	 * layout sync forgets it, so failing here leaves the
	 * crash state exactly the clean undo. Runs before
	 * inode_lock, like the op-end force-write. */
	if (NInoEaExtentUnwritten(ni)) {
		if (ntfs_attr_exist(ni, AT_EA, AT_UNNAMED, 0) &&
		    ntfs_ea_flush_value(inode) != 0)
			return -EIO;
		if (ntfs_setxattr_force_write_extent(ni->vol, inode) != 0)
			return -EIO;
		NInoClearEaExtentUnwritten(ni);
	}


	/* PORT: Phase 3 EA journaling — the whole handler runs under
	 * inode_lock (the api.c ntfs_setxattr convention; no caller
	 * holds it when entering the handler, which only the tests
	 * drive). The $EA path below begins an EA transaction; the
	 * flags path (system.ntfs_attrib / system.ntfs_dos_attrib)
	 * changes $SI flags only and begins a setattr transaction
	 * instead (round 60, sweep B6). */
	inode_lock(inode);

	/* Round 194: the op-end force-write trigger (the xattr
	 * class's shape, round 107, G42) — the extent count before
	 * any mutation, read under the inode lock with the record
	 * stable. */
	extents_before = ntfs_count_extents(ni);

	if (ntfs_is_reserved_lxattr(name) && !ntfs_caller_is_privileged()) {
		err = -EPERM;
		goto out;
	}

	/* PORT: Round 60 (sweep B6) — journal the flags path. The
	 * $EA path below begins its own transaction; the flags path
	 * reuses the setattr transaction
	 * (docs/B6-EA-FLAGS-DESIGN.md): begin before any mutation,
	 * snapshot the $DATA attribute for a regular file, finish
	 * in out:. A begin failure is not a setxattr failure —
	 * proceed unjournaled with st NULL, the api.c pattern. A
	 * snapshot failure aborts the transaction (a $SI committed
	 * without its $DATA would replay into a mix) and the op
	 * proceeds unjournaled. */
	if (!strcmp(name, SYSTEM_DOS_ATTRIB) ||
	    !strcmp(name, SYSTEM_NTFS_ATTRIB) ||
	    !strcmp(name, SYSTEM_NTFS_ATTRIB_BE)) {
		err = ntfs_journal_setattr_begin(ni->vol, ni, &st);
		if (err) {
			ntfs_warning(ni->vol->sb,
				     "journal begin failed (%d); setting attributes unjournaled.\n",
				     err);
			err = 0;
			st = NULL;
		}
		if (st) {
			err = ntfs_journal_setattr_snapshot_data(st, ni);
			if (err) {
				ntfs_journal_setattr_abort(st);
				st = NULL;
				err = 0;
			}
		}
	}

	if (!strcmp(name, SYSTEM_DOS_ATTRIB)) {
		if (sizeof(u8) != size) {
			err = -EINVAL;
			goto out;
		}
		/*
		 * WOF detection (round 42, upstream 2bef615ebf28):
		 * system.dos_attrib is one byte, but ni->flags holds
		 * the full 32-bit $SI flags. Preserve the upper bytes
		 * (SPARSE, COMPRESSED, REPARSE_POINT, ...) instead of
		 * zeroing them, or setting a DOS attribute would strip
		 * a WOF file's reparse/sparse bits.
		 */
		fattr = cpu_to_le32((le32_to_cpu(ni->flags) & ~0xffU) |
				    *(u8 *)value);
		goto set_fattr;
	}

	if (!strcmp(name, SYSTEM_NTFS_ATTRIB) ||
	    !strcmp(name, SYSTEM_NTFS_ATTRIB_BE)) {
		if (size != sizeof(u32)) {
			err = -EINVAL;
			goto out;
		}
		if (!strcmp(name, SYSTEM_NTFS_ATTRIB_BE))
			fattr = cpu_to_le32(be32_to_cpu(*(__be32 *)value));
		else
			fattr = cpu_to_le32(*(u32 *)value);

		err = ntfs_validate_fattr(ni, fattr);
		if (err)
			goto out;

		if (S_ISREG(inode->i_mode)) {
			mutex_lock(&ni->mrec_lock);
			err = ntfs_new_attr_flags(ni, fattr);
			mutex_unlock(&ni->mrec_lock);
			if (err)
				goto out;
		}

set_fattr:
		if (S_ISDIR(inode->i_mode))
			fattr |= FILE_ATTR_DIRECTORY;
		else
			fattr &= ~FILE_ATTR_DIRECTORY;

		err = ntfs_validate_fattr(ni, fattr);
		if (err)
			goto out;

		if (ni->flags != fattr) {
			ni->flags = fattr;
			if (fattr & FILE_ATTR_READONLY)
				inode->i_mode &= ~0222;
			else
				inode->i_mode |= 0222;
			NInoSetFileNameDirty(ni);
			mark_inode_dirty(inode);
		}
		err = 0;
		goto out;
	}

	/* The $EA path. One transaction per set: the hook is here,
	 * not inside ntfs_set_ea — ntfs_set_ea is also called from
	 * inside the ambient create/setattr transactions, which
	 * stage $LX* through their own carriers, and a begin inside
	 * it would nest the WAL gate and the log_txn_lock. Lock
	 * order: inode_lock -> log_txn_lock -> mrec_lock, the xattr
	 * class's order. */
	if (!(ni->vol->vol_flags & VOLUME_IS_DIRTY))
		ntfs_set_volume_flags(ni->vol, VOLUME_IS_DIRTY);
	err = ntfs_journal_ea_begin(ni->vol, ni, &et);
	if (err) {
		ntfs_error(ni->vol->sb,
			   "journal: EA transaction begin failed: %d", err);
		err = 0;
		et = NULL;
	}
	mutex_lock(&ni->mrec_lock);
	err = ntfs_set_ea(inode, name, strlen(name), value, size, flags, NULL, true);
	mutex_unlock(&ni->mrec_lock);
	/* Round 239: a successful $EA-path set mutated the pair
	 * (a same-value set may have moved nothing — landing it
	 * anyway is harmless). A failed set does not count: its
	 * partial state, if any, is better reverted by a crash
	 * than landed. No-op errors (XATTR_CREATE on an existing
	 * name, removing a missing one) do not fire the gate. */
	if (!err)
		ea_changed = true;

out:
	/* PORT: upstream 60038154b40e: only update ctime on
	 * success. A failed setxattr(2) must not change file
	 * metadata. */
	if (!err) {
		inode_set_ctime_current(inode);
		/* Round 104 (sweep G38, EA half): the ctime bump
		 * moves $SI times, so the $FILE_NAME times move
		 * with them — without this the live path leaves
		 * $SI ahead of the parent entry after a clean
		 * unmount (probe_r104b, T1 synced), and the staged
		 * $FILE_NAME record's target page is never flushed
		 * so replay redoes it even on a synced snapshot
		 * (the round-103 EA-half symptoms, same shape).
		 * The flags path above already sets the flag when
		 * the flags change; this covers the $EA path. */
		NInoSetFileNameDirty(ni);
		mark_inode_dirty(inode);
	}
	/* Round 202: whether this op allocated anything ($MFT
	 * records or clusters), read off the live ledger before
	 * the finish ends it — the finish stages no allocations,
	 * so this is the count at abort. The extent-count gate
	 * below misses cluster-only allocations (a $EA turning
	 * non-resident without a new extent record), which still
	 * need the force-write's forget once the carrier appends
	 * a compensating transaction at abort. Only the $EA path
	 * carries a ledger here: on the flags path et is NULL
	 * and the setattr transaction owns the ledger. */
	op_allocated = et && ntfs_alloc_ledger_count(ni->vol) > 0;
	if (et) {
		/* Stage the $SI and $EA pair records from the live
		 * record and commit — or abort when the setxattr
		 * failed, the stage failed, or nothing was staged.
		 * The finish maps the record, so it runs under
		 * mrec_lock, the same order the xattr commit uses.
		 * A commit failure marks the volume: the next
		 * mount's replay undoes the partial transaction and
		 * restores the old pair. */
		struct mft_record *mrec;

		mutex_lock(&ni->mrec_lock);
		if (err) {
			ntfs_journal_ea_abort(et);
		} else {
			mrec = map_mft_record(ni);
			if (IS_ERR(mrec)) {
				ntfs_journal_ea_abort(et);
			} else {
				bool aborted = true;

				err = ntfs_journal_ea_finish(et, ni, mrec,
							     &aborted);
				ea_unjournaled = aborted;
				unmap_mft_record(ni);
				if (err)
					NVolSetErrors(ni->vol);
			}
		}
		mutex_unlock(&ni->mrec_lock);
	}
	if (st) {
		/* The flags path's setattr transaction: stage the
		 * $SI, $DATA, $EA and $FILE_NAME records from the
		 * live record and commit — or abort when the setxattr
		 * failed, the stage failed, or nothing was staged.
		 * The finish maps the record, so it runs under
		 * mrec_lock, the same order the $EA commit uses. A
		 * commit failure marks the volume: the next mount's
		 * replay undoes the partial transaction and restores
		 * the old flags. */
		struct mft_record *mrec;

		mutex_lock(&ni->mrec_lock);
		if (err) {
			ntfs_journal_setattr_abort(st);
		} else {
			mrec = map_mft_record(ni);
			if (IS_ERR(mrec)) {
				ntfs_journal_setattr_abort(st);
			} else {
				err = ntfs_journal_setattr_finish(st, ni, mrec, NULL);
				unmap_mft_record(ni);
				if (err)
					NVolSetErrors(ni->vol);
			}
		}
		mutex_unlock(&ni->mrec_lock);
	}
	inode_unlock(inode);
	/* Round 194: the op allocated an extent record — force the
	 * extension to disk. The staging (when the transaction
	 * committed) is the atomic mechanism; this write is the only
	 * durability for the aborted and unjournaled cases, where
	 * the extension exists in memory only — the EA class's
	 * $MFT-growth abort (round 134 (a)) leaves the whole EA
	 * lost on crash without it. Runs after the transaction
	 * closed and the locks are down (the WAL gate is down),
	 * whether the op committed, aborted or ran unjournaled and
	 * regardless of err — the extension stands in memory either
	 * way. Harmless on the committed path (replay skips via
	 * MR_LSN). Order: the $EA value clusters first (they live
	 * in dirty folios only — the pwrite is sync=false — and the
	 * extent record's $EA runs point at them), then the shared
	 * force-write helper ($MFT layout, file records, bitmaps).
	 * The helper's record writes are safe in the $MFT-growth
	 * case only because __ntfs_write_inode writes extent
	 * records before the base record (round 186's reorder,
	 * landed in this round): record 0 must not reach the disk
	 * before the $DATA-segment extent it references. A value
	 * flush failure fails closed: set mft_ext_unjournaled and
	 * skip the record write, leaving the old state on disk. Round
	 * 202: the gate also fires when the op allocated clusters
	 * without growing extents (a $EA turning non-resident) —
	 * the abort-appended compensating transaction needs this
	 * force-write's forget just as much, and the extent count
	 * alone would miss it. Round 221: the gate also fires when
	 * the op SHRANK the extent count — a teardown that freed
	 * an extent record. Round 244 (split-pair removal
	 * phase 1) journals the split removal when the list
	 * survives, so a crash after the commit replays the
	 * Deletes, the Deallocate and the bitmap clears; the
	 * force-write still runs (design §6: no gate retired),
	 * lands the base record and both bitmaps, and remains
	 * the only durability for the shapes that still abort
	 * to unjournaled (round 245, phase 2, journals the list
	 * collapse too) — without it
	 * those removals live in dirty memory only, except
	 * ntfs_mft_record_free, which writes the freed record
	 * synchronously: a crash then leaves the stale base
	 * list pointing at a freed record (ntfsck errors,
	 * extent unmappable). There is no $EA value left to
	 * flush after a teardown, so the value flush is
	 * skipped when $EA is absent (it would fail -ENOENT
	 * and skip the record write). Residual window: a crash
	 * between the record-free write and the commit append
	 * is still torn — microseconds inside one setxattr
	 * call, the same class as the §3.6 forget gap (phase 4
	 * evaluates closing it). Round 239 (round-238
	 * follow-up (h)): the gate also fires when the op
	 * successfully mutated the $EA pair and the mutation
	 * stands unjournaled — begin NULL (symlink, special
	 * file, no writer, begin failure, a pair begin cannot
	 * describe) or a stage abort. A shrink-replace frees
	 * clusters, allocates nothing and changes no extent
	 * count, so neither old condition fired (op_allocated
	 * is et-gated too): the freed clusters sat behind dirty
	 * $Bitmap clears and a dirty record, and once a
	 * reallocating file's fsync landed part of the state a
	 * crash left the pair torn — post-replay ea_get -EIO,
	 * ntfsck clean (probe shapes E/F/J/K). The
	 * round-236/237/238 shape: land the layout, list pages,
	 * record and both bitmaps now, before the freed
	 * clusters can be reused; the $EA value flush above
	 * runs first so a non-resident new value is durable
	 * with its record. A committed journaled set is not
	 * force-written by this condition: it is already
	 * atomic, and the write would forget the transaction
	 * the journal tests pin. The value flush is skipped
	 * whenever $EA no longer exists, not only on an extent
	 * shrink: a single-record resident pair removed
	 * unjournaled (probe shape T) changes no extent count,
	 * and the flush's -ENOENT would skip landing the
	 * removal entirely. */
	if (ntfs_count_extents(ni) != extents_before || op_allocated ||
	    (ea_changed && ea_unjournaled)) {
		if (ntfs_test_pre_force_write_hook)
			ntfs_test_pre_force_write_hook();
		if (!ntfs_attr_exist(ni, AT_EA, AT_UNNAMED, 0))
			ntfs_setxattr_force_write_extent(ni->vol, inode);
		else if (ntfs_ea_flush_value(inode) != 0) {
			ni->vol->mft_ext_unjournaled = true;
			/* Round 282: the extent record stands in
			 * memory only, referenced by no commit yet.
			 * Mark the inode so the next EA op on it
			 * lands the record before staging — a commit
			 * staging against the unwritten extent
			 * replays -22 and loses later work. */
			NInoSetEaExtentUnwritten(ni);
		}
		else
			ntfs_setxattr_force_write_extent(ni->vol, inode);
	}
	return err;
}

static bool ntfs_xattr_user_list(struct dentry *dentry)
{
	return true;
}

// clang-format off
static const struct xattr_handler ntfs_other_xattr_handler = {
	.prefix	= "",
	.get	= ntfs_getxattr,
	.set	= ntfs_setxattr,
	.list	= ntfs_xattr_user_list,
};

const struct xattr_handler * const ntfs_xattr_handlers[] = {
	&ntfs_other_xattr_handler,
	NULL,
};
// clang-format on

#ifdef CONFIG_NTFS_FS_POSIX_ACL
struct posix_acl *ntfs_get_acl(struct mnt_idmap *idmap, struct dentry *dentry,
			       int type)
{
	struct inode *inode = d_inode(dentry);
	struct ntfs_inode *ni = NTFS_I(inode);
	const char *name;
	size_t name_len;
	struct posix_acl *acl;
	int err;
	void *buf;

	buf = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);

	/* Possible values of 'type' was already checked above. */
	if (type == ACL_TYPE_ACCESS) {
		name = XATTR_NAME_POSIX_ACL_ACCESS;
		name_len = sizeof(XATTR_NAME_POSIX_ACL_ACCESS) - 1;
	} else {
		name = XATTR_NAME_POSIX_ACL_DEFAULT;
		name_len = sizeof(XATTR_NAME_POSIX_ACL_DEFAULT) - 1;
	}

	mutex_lock(&ni->mrec_lock);
	err = ntfs_get_ea(inode, name, name_len, buf, PATH_MAX, true);
	mutex_unlock(&ni->mrec_lock);

	/* Translate extended attribute to acl. */
	if (err >= 0)
		acl = posix_acl_from_xattr(&init_user_ns, buf, err);
	else if (err == -ENODATA)
		acl = NULL;
	else
		acl = ERR_PTR(err);

	if (!IS_ERR(acl))
		set_cached_acl(inode, type, acl);

	kfree(buf);

	return acl;
}

static noinline int ntfs_set_acl_ex(struct mnt_idmap *idmap,
				    struct inode *inode, struct posix_acl *acl,
				    int type, bool init_acl)
{
	const char *name;
	size_t size, name_len;
	void *value;
	int err;
	int flags;
	umode_t mode;

	if (S_ISLNK(inode->i_mode))
		return -EOPNOTSUPP;

	mode = inode->i_mode;
	switch (type) {
	case ACL_TYPE_ACCESS:
		/* Do not change i_mode if we are in init_acl */
		if (acl && !init_acl) {
			err = posix_acl_update_mode(idmap, inode, &mode, &acl);
			if (err)
				return err;
		}
		name = XATTR_NAME_POSIX_ACL_ACCESS;
		name_len = sizeof(XATTR_NAME_POSIX_ACL_ACCESS) - 1;
		break;

	case ACL_TYPE_DEFAULT:
		if (!S_ISDIR(inode->i_mode))
			return acl ? -EACCES : 0;
		name = XATTR_NAME_POSIX_ACL_DEFAULT;
		name_len = sizeof(XATTR_NAME_POSIX_ACL_DEFAULT) - 1;
		break;

	default:
		return -EINVAL;
	}

	if (!acl) {
		/* Remove xattr if it can be presented via mode. */
		size = 0;
		value = NULL;
		flags = XATTR_REPLACE;
	} else {
		value = posix_acl_to_xattr(&init_user_ns, acl, &size, GFP_NOFS);
		if (!value)
			return -ENOMEM;
		flags = 0;
	}

	mutex_lock(&NTFS_I(inode)->mrec_lock);
	err = ntfs_set_ea(inode, name, name_len, value, size, flags, NULL, true);
	mutex_unlock(&NTFS_I(inode)->mrec_lock);
	if (err == -ENODATA && !size)
		err = 0; /* Removing non existed xattr. */
	if (!err) {
		__le16 ea_size = 0;
		umode_t old_mode = inode->i_mode;

		inode->i_mode = mode;
		mutex_lock(&NTFS_I(inode)->mrec_lock);
		err = ntfs_ea_set_wsl_inode(inode, 0, &ea_size, NTFS_EA_MODE);
		if (err) {
			ntfs_set_ea(inode, name, name_len, NULL, 0,
				    XATTR_REPLACE, NULL, true);
			mutex_unlock(&NTFS_I(inode)->mrec_lock);
			inode->i_mode = old_mode;
			goto out;
		}
		mutex_unlock(&NTFS_I(inode)->mrec_lock);

		set_cached_acl(inode, type, acl);
		inode_set_ctime_current(inode);
		mark_inode_dirty(inode);
	}

out:
	kfree(value);

	return err;
}

int ntfs_set_acl(struct mnt_idmap *idmap, struct dentry *dentry,
		 struct posix_acl *acl, int type)
{
	return ntfs_set_acl_ex(idmap, d_inode(dentry), acl, type, false);
}

int ntfs_init_acl(struct mnt_idmap *idmap, struct inode *inode,
		  struct inode *dir)
{
	struct posix_acl *default_acl, *acl;
	int err;

	err = posix_acl_create(dir, &inode->i_mode, &default_acl, &acl);
	if (err)
		return err;

	if (default_acl) {
		err = ntfs_set_acl_ex(idmap, inode, default_acl,
				      ACL_TYPE_DEFAULT, true);
		posix_acl_release(default_acl);
	} else {
		inode->i_default_acl = NULL;
	}

	if (acl) {
		if (!err)
			err = ntfs_set_acl_ex(idmap, inode, acl,
					      ACL_TYPE_ACCESS, true);
		posix_acl_release(acl);
	} else {
		inode->i_acl = NULL;
	}

	return err;
}
#endif
