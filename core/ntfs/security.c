// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * SD -> Unix mode mapping (docs/ACL-DESIGN.md §2).
 *
 * Pure functions: no I/O, no globals, so the parser is testable offline
 * on synthetic SDs. Every offset/length is validated against the buffer
 * before it is dereferenced; a crafted SD returns an error, never an
 * out-of-bounds read.
 */

#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "layout.h"
#include "security.h"
#include "volume.h"
#include "inode.h"

/* ---- SIDs --------------------------------------------------------------- */

/* A SID is 8 bytes + 4 per sub-authority. Windows caps the count at 15. */
#define NTFS_SID_MAX_SUB_AUTHORITIES 15

static size_t ntfs_sid_len(const struct ntfs_sid *sid)
{
	return 8 + 4 * sid->sub_authority_count;
}

/*
 * Validate the SID at @off (@len bytes remain in the buffer) and return
 * its length, or 0 when it is malformed. The SID header itself must fit
 * before sub_authority_count is read.
 */
static size_t ntfs_sid_valid(const u8 *buf, size_t off, size_t len)
{
	const struct ntfs_sid *sid;
	size_t need;

	if (off + 8 > len)
		return 0;
	sid = (const struct ntfs_sid *)(buf + off);
	if (sid->revision != 1)
		return 0;
	if (sid->sub_authority_count > NTFS_SID_MAX_SUB_AUTHORITIES)
		return 0;
	need = ntfs_sid_len(sid);
	if (off + need > len)
		return 0;
	return need;
}

static bool ntfs_sid_equal(const u8 *buf, size_t off, size_t len,
			   const struct ntfs_sid *want, size_t want_len)
{
	size_t have_len;

	if (!want)
		return false;
	have_len = ntfs_sid_valid(buf, off, len);
	if (!have_len || have_len != want_len)
		return false;
	return !memcmp(buf + off, want, want_len);
}

/*
 * Build a well-known SID into @out (a 16-byte scratch: revision +
 * authority + up to 2 sub-authorities covers every SID used here) and
 * return its length. Authority is the 48-bit big-endian value in the
 * last bytes of identifier_authority.value[].
 */
static size_t ntfs_sid_known(u8 *out, u32 authority, u32 sub0, u32 sub1,
			     int nsub)
{
	struct ntfs_sid *sid = (struct ntfs_sid *)out;

	sid->revision = 1;
	sid->sub_authority_count = nsub;
	memset(sid->identifier_authority.value, 0, 6);
	sid->identifier_authority.value[5] = authority & 0xff;
	if (nsub > 0)
		sid->sub_authority[0] = cpu_to_le32(sub0);
	if (nsub > 1)
		sid->sub_authority[1] = cpu_to_le32(sub1);
	return 8 + 4 * nsub;
}

/* Classes an ACE's SID can belong to. One ACE can match several: an
 * Everyone ACE grants the mounting user (owner class) and everyone
 * else (other class) at once. */
#define SD_CLS_OWNER		0x01	/* the SD's owner SID / Creator Owner */
#define SD_CLS_GROUP		0x02	/* the SD's group SID / Creator Group */
#define SD_CLS_EVERYONE	0x04	/* S-1-1-0 */
#define SD_CLS_INTERACTIVE	0x08	/* Authenticated Users / Users / Interactive */

static unsigned int ntfs_sid_classify(const u8 *buf, size_t off, size_t len,
				      const struct ntfs_sid *owner,
				      size_t owner_len,
				      const struct ntfs_sid *group,
				      size_t group_len)
{
	unsigned int cls = 0;
	u8 known[16];
	size_t known_len;

	if (ntfs_sid_equal(buf, off, len, owner, owner_len))
		cls |= SD_CLS_OWNER;
	if (ntfs_sid_equal(buf, off, len, group, group_len))
		cls |= SD_CLS_GROUP;

	/* Creator Owner (S-1-3-0) applies to the creator: the owner. */
	known_len = ntfs_sid_known(known, 3, 0, 0, 1);
	if (ntfs_sid_equal(buf, off, len, (struct ntfs_sid *)known, known_len))
		cls |= SD_CLS_OWNER;
	/* Creator Group (S-1-3-1) applies to the creator's group. */
	known_len = ntfs_sid_known(known, 3, 1, 0, 1);
	if (ntfs_sid_equal(buf, off, len, (struct ntfs_sid *)known, known_len))
		cls |= SD_CLS_GROUP;

	/* Everyone (S-1-1-0) is also an interactive principal. */
	known_len = ntfs_sid_known(known, 1, 0, 0, 1);
	if (ntfs_sid_equal(buf, off, len, (struct ntfs_sid *)known, known_len))
		cls |= SD_CLS_EVERYONE | SD_CLS_INTERACTIVE;
	/* Authenticated Users (S-1-5-11). */
	known_len = ntfs_sid_known(known, 5, 11, 0, 1);
	if (ntfs_sid_equal(buf, off, len, (struct ntfs_sid *)known, known_len))
		cls |= SD_CLS_INTERACTIVE;
	/* Users (S-1-5-32-545). */
	known_len = ntfs_sid_known(known, 5, 32, 545, 2);
	if (ntfs_sid_equal(buf, off, len, (struct ntfs_sid *)known, known_len))
		cls |= SD_CLS_INTERACTIVE;
	/* Interactive (S-1-5-4). */
	known_len = ntfs_sid_known(known, 5, 4, 0, 1);
	if (ntfs_sid_equal(buf, off, len, (struct ntfs_sid *)known, known_len))
		cls |= SD_CLS_INTERACTIVE;
	return cls;
}

/* ---- access masks -------------------------------------------------------- */

/*
 * Map a Windows access mask to rwx bits (0-7). Only data-access rights
 * map: READ_CONTROL / WRITE_DAC / WRITE_OWNER / DELETE / SYNCHRONIZE
 * and bare attribute rights do not grant data access, so they map to
 * nothing. FILE_DELETE_CHILD grants write on directories (delete a
 * child) and nothing on files, where it is meaningless.
 */
static unsigned int ntfs_mask_to_rwx(u32 mask, bool is_dir)
{
	unsigned int rwx = 0;

	if (mask & le32_to_cpu(GENERIC_ALL))
		return 7;
	if (mask & (le32_to_cpu(GENERIC_READ) |
		    le32_to_cpu(FILE_READ_DATA)))
		rwx |= 4;
	if (mask & (le32_to_cpu(GENERIC_WRITE) |
		    le32_to_cpu(FILE_WRITE_DATA) |
		    le32_to_cpu(FILE_APPEND_DATA) |
		    le32_to_cpu(FILE_WRITE_EA) |
		    le32_to_cpu(FILE_WRITE_ATTRIBUTES) |
		    (is_dir ? le32_to_cpu(FILE_DELETE_CHILD) : 0)))
		rwx |= 2;
	if (mask & (le32_to_cpu(GENERIC_EXECUTE) |
		    le32_to_cpu(FILE_EXECUTE)))
		rwx |= 1;
	return rwx;
}

/* ---- the DACL walk -------------------------------------------------------- */

int ntfs_sd_dacl_mode(const void *sd, size_t len, bool is_dir,
		      unsigned int *mode_out)
{
	const struct security_descriptor_relative *hdr;
	const struct ntfs_sid *owner_sid = NULL, *group_sid = NULL;
	size_t owner_len = 0, group_len = 0;
	u16 control;
	u32 dacl_off;
	const struct ntfs_acl *dacl;
	u16 acl_size, ace_count;
	size_t pos, acl_end;
	unsigned int owner_allow = 0, owner_deny = 0;
	unsigned int group_allow = 0, group_deny = 0;
	unsigned int other_allow = 0, other_deny = 0;
	bool group_seen = false;
	unsigned int owner, group, other;
	u16 i;

	if (!sd || !mode_out)
		return -EINVAL;
	if (len < sizeof(*hdr))
		return -EINVAL;

	hdr = (const struct security_descriptor_relative *)sd;
	if (hdr->revision != 1)
		return -EINVAL;
	control = le16_to_cpu(hdr->control);
	if (!(control & le16_to_cpu(SE_SELF_RELATIVE)))
		return -EINVAL;

	/* Owner / group SIDs: offset 0 means absent. */
	if (hdr->owner) {
		u32 off = le32_to_cpu(hdr->owner);

		owner_len = ntfs_sid_valid((const u8 *)sd, off, len);
		if (!owner_len)
			return -EINVAL;
		owner_sid = (const struct ntfs_sid *)((const u8 *)sd + off);
	}
	if (hdr->group) {
		u32 off = le32_to_cpu(hdr->group);

		group_len = ntfs_sid_valid((const u8 *)sd, off, len);
		if (!group_len)
			return -EINVAL;
		group_sid = (const struct ntfs_sid *)((const u8 *)sd + off);
	}

	/* No DACL at all, or an explicitly NULL DACL: full access. */
	if (!(control & le16_to_cpu(SE_DACL_PRESENT)) || !hdr->dacl) {
		*mode_out = 0777;
		return 0;
	}
	dacl_off = le32_to_cpu(hdr->dacl);
	if (dacl_off + sizeof(*dacl) > len)
		return -EINVAL;
	dacl = (const struct ntfs_acl *)((const u8 *)sd + dacl_off);
	if (dacl->revision != 2 && dacl->revision != 4)
		return -EINVAL;
	acl_size = le16_to_cpu(dacl->size);
	if (acl_size < sizeof(*dacl) || dacl_off + acl_size > len)
		return -EINVAL;
	ace_count = le16_to_cpu(dacl->ace_count);
	acl_end = dacl_off + acl_size;

	/* An explicitly empty DACL denies everybody. v1 does not report
	 * 0000 for it (docs/ACL-DESIGN.md §2.1): -ENODATA tells the caller
	 * to fall back to today's behaviour instead. */
	if (ace_count == 0)
		return -ENODATA;

	pos = dacl_off + sizeof(*dacl);
	for (i = 0; i < ace_count; i++) {
		const struct ntfs_ace *ace;
		u16 ace_size;
		u32 mask;
		unsigned int cls, rwx;
		size_t sid_off, sid_len;

		if (pos + 4 > acl_end)
			return -EINVAL;
		ace = (const struct ntfs_ace *)((const u8 *)sd + pos);
		ace_size = le16_to_cpu(ace->size);
		/* Header (4) + mask (4) + at least an empty SID. */
		if (ace_size < 8 || pos + ace_size > acl_end)
			return -EINVAL;
		/* ACEs are 4-byte aligned; a size that is not a multiple
		 * of 4 cannot be a well-formed ACE stream. */
		if (ace_size & 3)
			return -EINVAL;

		if (ace->flags & INHERIT_ONLY_ACE)
			goto next;
		if (ace->type != ACCESS_ALLOWED_ACE_TYPE &&
		    ace->type != ACCESS_DENIED_ACE_TYPE)
			goto next; /* audit/alarm/object ACEs: not modelled */

		sid_off = pos + 8;
		sid_len = ntfs_sid_valid((const u8 *)sd, sid_off,
					 pos + ace_size);
		if (!sid_len)
			return -EINVAL;

		mask = le32_to_cpu(ace->mask);
		rwx = ntfs_mask_to_rwx(mask, is_dir);
		if (!rwx)
			goto next;
		cls = ntfs_sid_classify((const u8 *)sd, sid_off,
					pos + ace_size, owner_sid, owner_len,
					group_sid, group_len);
		if (ace->type == ACCESS_ALLOWED_ACE_TYPE) {
			if (cls & (SD_CLS_OWNER | SD_CLS_INTERACTIVE))
				owner_allow |= rwx;
			if (cls & SD_CLS_GROUP) {
				group_allow |= rwx;
				group_seen = true;
			}
			if (cls & SD_CLS_EVERYONE)
				other_allow |= rwx;
		} else {
			if (cls & (SD_CLS_OWNER | SD_CLS_INTERACTIVE))
				owner_deny |= rwx;
			if (cls & SD_CLS_GROUP) {
				group_deny |= rwx;
				group_seen = true;
			}
			if (cls & SD_CLS_EVERYONE)
				other_deny |= rwx;
		}
next:
		pos += ace_size;
	}

	/* Windows evaluates denies against allows regardless of order:
	 * allowed minus denied, per class. */
	owner = owner_allow & ~owner_deny;
	other = other_allow & ~other_deny;
	if (group_seen)
		group = group_allow & ~group_deny;
	else
		group = other; /* nothing said about the group: as other */

	*mode_out = (owner << 6) | (group << 3) | other;
	return 0;
}

/* ---- DACL rewrite (docs/ACL-DESIGN.md §3.1) --------------------------- */

/*
 * Map rwx bits to a Windows access mask of specific rights only (no
 * GENERIC_*), so the result round-trips exactly through
 * ntfs_mask_to_rwx(). FILE_DELETE_CHILD grants write on directories
 * (delete a child) and is meaningless on files.
 */
static u32 ntfs_rwx_to_mask(unsigned int rwx, bool is_dir)
{
	u32 mask = 0;

	if (rwx & 4)
		mask |= le32_to_cpu(FILE_READ_DATA);
	if (rwx & 2) {
		mask |= le32_to_cpu(FILE_WRITE_DATA) |
			le32_to_cpu(FILE_APPEND_DATA);
		if (is_dir)
			mask |= le32_to_cpu(FILE_DELETE_CHILD);
	}
	if (rwx & 1)
		mask |= le32_to_cpu(FILE_EXECUTE);
	return cpu_to_le32(mask);
}

/*
 * Walk the DACL at @dacl_off (which ends at @acl_end) and, for each ACE,
 * decide keep or drop. A kept ACE is one whose SID is outside the
 * interactive set, or an audit/alarm/object ACE, or an inherit-only ACE
 * (it does not affect this file, only children, so a chmod must not
 * remove it); a dropped ACE is an ALLOW/DENY, non-inherit-only ACE for
 * an interactive principal. When @dst is NULL the kept ACEs are only
 * measured (*@kept_len grows, *@kept_count counts); otherwise each kept
 * ACE is copied to *@dst and *@dst advances past it.
 *
 * The validation mirrors ntfs_sd_dacl_mode's loop in the same order:
 * bounds, size, alignment, inherit-only skip, type skip, SID
 * validation, classification. A kept ACE's SID is never validated (it
 * is copied verbatim, bounded by the validated ace_size, exactly as
 * the parser tolerates skipped ACEs); a dropped ACE's SID must be
 * valid, or the SD is malformed and the whole rewrite fails.
 */
static int sd_rewrite_walk_dacl(const u8 *buf, size_t dacl_off,
				size_t acl_end,
				const struct ntfs_sid *owner_sid,
				size_t owner_len,
				const struct ntfs_sid *group_sid,
				size_t group_len,
				u8 **dst, size_t *kept_len,
				unsigned int *kept_count)
{
	const struct ntfs_acl *dacl;
	u16 ace_count, i;
	size_t pos;

	dacl = (const struct ntfs_acl *)(buf + dacl_off);
	ace_count = le16_to_cpu(dacl->ace_count);
	pos = dacl_off + sizeof(*dacl);
	for (i = 0; i < ace_count; i++) {
		const struct ntfs_ace *ace;
		u16 ace_size;
		size_t sid_off;
		unsigned int cls;

		if (pos + 4 > acl_end)
			return -EINVAL;
		ace = (const struct ntfs_ace *)(buf + pos);
		ace_size = le16_to_cpu(ace->size);
		if (ace_size < 8 || pos + ace_size > acl_end)
			return -EINVAL;
		if (ace_size & 3)
			return -EINVAL;

		/* Kept without SID validation: inherit-only ACEs and
		 * audit/alarm/object ACEs (see the header comment). */
		if ((ace->flags & INHERIT_ONLY_ACE) ||
		    (ace->type != ACCESS_ALLOWED_ACE_TYPE &&
		     ace->type != ACCESS_DENIED_ACE_TYPE))
			goto keep;
		sid_off = pos + 8;
		if (!ntfs_sid_valid(buf, sid_off, pos + ace_size))
			return -EINVAL;
		cls = ntfs_sid_classify(buf, sid_off, pos + ace_size,
					owner_sid, owner_len,
					group_sid, group_len);
		if (cls & (SD_CLS_OWNER | SD_CLS_GROUP |
			   SD_CLS_EVERYONE | SD_CLS_INTERACTIVE))
			goto next; /* dropped: rewritten below */
keep:
		if (dst) {
			memcpy(*dst, buf + pos, ace_size);
			*dst += ace_size;
		}
		if (kept_len)
			*kept_len += ace_size;
		if (kept_count)
			(*kept_count)++;
next:
		pos += ace_size;
	}
	return 0;
}

/* One new ACE to append: its type, SID bytes and mask. */
struct sd_new_ace {
	u8 type;
	const u8 *sid;
	size_t sid_len;
	u32 mask; /* CPU order; stored little-endian on write */
};

int ntfs_sd_rewrite_dacl(const void *sd, size_t len, bool is_dir,
			 unsigned int mode, u8 **out, size_t *out_len)
{
	const struct security_descriptor_relative *hdr;
	const struct ntfs_sid *owner_sid = NULL, *group_sid = NULL;
	size_t owner_len = 0, group_len = 0;
	const u8 *sacl = NULL;
	size_t sacl_len = 0;
	u16 control, dacl_revision = 2;
	u32 dacl_off;
	size_t kept_len = 0, new_len = 0, total_len;
	unsigned int kept_count = 0;
	struct sd_new_ace new_aces[5];
	unsigned int new_count = 0;
	unsigned int owner_rwx, group_rwx, other_rwx;
	u8 known_owner[16], known_group[16], known_everyone[16];
	size_t known_owner_len = 0, known_group_len = 0, known_everyone_len;
	u8 *res;
	size_t pos;
	unsigned int i;
	int err;

	if (!sd || !out || !out_len)
		return -EINVAL;
	if (mode > 0777)
		return -EINVAL;
	if (len < sizeof(*hdr))
		return -EINVAL;

	hdr = (const struct security_descriptor_relative *)sd;
	if (hdr->revision != 1)
		return -EINVAL;
	control = le16_to_cpu(hdr->control);
	if (!(control & le16_to_cpu(SE_SELF_RELATIVE)))
		return -EINVAL;

	/* Owner / group SIDs: offset 0 means absent (same as the parser). */
	if (hdr->owner) {
		u32 off = le32_to_cpu(hdr->owner);

		owner_len = ntfs_sid_valid((const u8 *)sd, off, len);
		if (!owner_len)
			return -EINVAL;
		owner_sid = (const struct ntfs_sid *)((const u8 *)sd + off);
	}
	if (hdr->group) {
		u32 off = le32_to_cpu(hdr->group);

		group_len = ntfs_sid_valid((const u8 *)sd, off, len);
		if (!group_len)
			return -EINVAL;
		group_sid = (const struct ntfs_sid *)((const u8 *)sd + off);
	}

	/* SACL: present only when the bit is set and the offset is
	 * nonzero; copied verbatim, bounded by its declared size. A
	 * present-but-truncated SACL is corrupt: fail, do not emit a
	 * half SACL. */
	if ((control & le16_to_cpu(SE_SACL_PRESENT)) && hdr->sacl) {
		const struct ntfs_acl *sacl_acl;
		u32 off = le32_to_cpu(hdr->sacl);
		u16 sacl_size;

		if (off + sizeof(*sacl_acl) > len)
			return -EINVAL;
		sacl_acl = (const struct ntfs_acl *)((const u8 *)sd + off);
		if (sacl_acl->revision != 2 && sacl_acl->revision != 4)
			return -EINVAL;
		sacl_size = le16_to_cpu(sacl_acl->size);
		if (sacl_size < sizeof(*sacl_acl) || off + sacl_size > len)
			return -EINVAL;
		sacl = (const u8 *)sd + off;
		sacl_len = sacl_size;
	}

	/* DACL: NULL (bit clear, or offset 0) means "build fresh", the
	 * same as the parser's 0777 case; otherwise validate it like
	 * the parser and measure the kept ACEs. */
	if ((control & le16_to_cpu(SE_DACL_PRESENT)) && hdr->dacl) {
		const struct ntfs_acl *dacl;
		u16 acl_size;

		dacl_off = le32_to_cpu(hdr->dacl);
		if (dacl_off + sizeof(*dacl) > len)
			return -EINVAL;
		dacl = (const struct ntfs_acl *)((const u8 *)sd + dacl_off);
		if (dacl->revision != 2 && dacl->revision != 4)
			return -EINVAL;
		acl_size = le16_to_cpu(dacl->size);
		if (acl_size < sizeof(*dacl) || dacl_off + acl_size > len)
			return -EINVAL;
		dacl_revision = dacl->revision;
		err = sd_rewrite_walk_dacl((const u8 *)sd, dacl_off,
					   dacl_off + acl_size,
					   owner_sid, owner_len,
					   group_sid, group_len,
					   NULL, &kept_len, &kept_count);
		if (err)
			return err;
	} else {
		dacl_off = 0;
	}

	/* SIDs for the new ACEs: the file's own owner/group SIDs, or
	 * Creator Owner / Creator Group when the SD has none. Everyone
	 * is always S-1-1-0. */
	if (owner_sid) {
		known_owner_len = 0; /* unused: owner_sid points at the input */
	} else {
		known_owner_len = ntfs_sid_known(known_owner, 3, 0, 0, 1);
	}
	if (group_sid) {
		known_group_len = 0;
	} else {
		known_group_len = ntfs_sid_known(known_group, 3, 1, 0, 1);
	}
	known_everyone_len = ntfs_sid_known(known_everyone, 1, 0, 0, 1);

	owner_rwx = (mode >> 6) & 7;
	group_rwx = (mode >> 3) & 7;
	other_rwx = mode & 7;

	/*
	 * The new ACEs. The owner class is the union of the owner SID
	 * and the interactive principals, so an Everyone ALLOW also
	 * grants the owner: when other has bits the owner lacks, deny
	 * exactly those bits to the owner SID. The group class has no
	 * such union, but it falls back to other when no group ACE was
	 * seen, so a zero group with nonzero other needs a DENY to the
	 * group SID (full mask, which also marks the group seen).
	 * Mode 000 is one DENY to Everyone: it zeroes owner and other
	 * through the deny, and the group through the other fallback.
	 * Denies first (canonical order), then allows.
	 */
	if (mode == 0) {
		new_aces[new_count].type = ACCESS_DENIED_ACE_TYPE;
		new_aces[new_count].sid = known_everyone;
		new_aces[new_count].sid_len = known_everyone_len;
		new_aces[new_count].mask = ntfs_rwx_to_mask(7, is_dir);
		new_count++;
	} else {
		if (other_rwx & ~owner_rwx) {
			new_aces[new_count].type = ACCESS_DENIED_ACE_TYPE;
			new_aces[new_count].sid = owner_sid ?
				(const u8 *)owner_sid : known_owner;
			new_aces[new_count].sid_len = owner_sid ?
				owner_len : known_owner_len;
			new_aces[new_count].mask =
				ntfs_rwx_to_mask(other_rwx & ~owner_rwx,
						 is_dir);
			new_count++;
		}
		if (group_rwx == 0 && other_rwx != 0) {
			new_aces[new_count].type = ACCESS_DENIED_ACE_TYPE;
			new_aces[new_count].sid = group_sid ?
				(const u8 *)group_sid : known_group;
			new_aces[new_count].sid_len = group_sid ?
				group_len : known_group_len;
			new_aces[new_count].mask =
				ntfs_rwx_to_mask(7, is_dir);
			new_count++;
		}
		if (owner_rwx) {
			new_aces[new_count].type = ACCESS_ALLOWED_ACE_TYPE;
			new_aces[new_count].sid = owner_sid ?
				(const u8 *)owner_sid : known_owner;
			new_aces[new_count].sid_len = owner_sid ?
				owner_len : known_owner_len;
			new_aces[new_count].mask =
				ntfs_rwx_to_mask(owner_rwx, is_dir);
			new_count++;
		}
		if (group_rwx) {
			new_aces[new_count].type = ACCESS_ALLOWED_ACE_TYPE;
			new_aces[new_count].sid = group_sid ?
				(const u8 *)group_sid : known_group;
			new_aces[new_count].sid_len = group_sid ?
				group_len : known_group_len;
			new_aces[new_count].mask =
				ntfs_rwx_to_mask(group_rwx, is_dir);
			new_count++;
		}
		if (other_rwx) {
			new_aces[new_count].type = ACCESS_ALLOWED_ACE_TYPE;
			new_aces[new_count].sid = known_everyone;
			new_aces[new_count].sid_len = known_everyone_len;
			new_aces[new_count].mask =
				ntfs_rwx_to_mask(other_rwx, is_dir);
			new_count++;
		}
	}
	for (i = 0; i < new_count; i++)
		new_len += 8 + new_aces[i].sid_len;

	/* The DACL header fields are u16: a pathological input DACL
	 * near 64 KiB plus the new ACEs could overflow them. Fail
	 * instead of emitting a truncated size or count. */
	if (sizeof(struct ntfs_acl) + kept_len + new_len > 0xffff ||
	    kept_count + new_count > 0xffff)
		return -EINVAL;

	/* Layout: header, owner SID, group SID, SACL, DACL. Offsets
	 * are recomputed; absent components get offset 0. */
	total_len = sizeof(*hdr) + owner_len + group_len + sacl_len +
		sizeof(struct ntfs_acl) + kept_len + new_len;
	res = kvmalloc(total_len, GFP_NOFS);
	if (!res)
		return -ENOMEM;

	{
		struct security_descriptor_relative *oh =
			(struct security_descriptor_relative *)res;
		u16 ncontrol;

		oh->revision = 1;
		oh->alignment = 0;
		ncontrol = control | le16_to_cpu(SE_DACL_PRESENT);
		ncontrol &= ~le16_to_cpu(SE_DACL_DEFAULTED);
		if (!sacl)
			ncontrol &= ~le16_to_cpu(SE_SACL_PRESENT);
		oh->control = cpu_to_le16(ncontrol);
		pos = sizeof(*hdr);
		if (owner_sid) {
			memcpy(res + pos, owner_sid, owner_len);
			oh->owner = cpu_to_le32(pos);
			pos += owner_len;
		} else {
			oh->owner = 0;
		}
		if (group_sid) {
			memcpy(res + pos, group_sid, group_len);
			oh->group = cpu_to_le32(pos);
			pos += group_len;
		} else {
			oh->group = 0;
		}
		if (sacl) {
			memcpy(res + pos, sacl, sacl_len);
			oh->sacl = cpu_to_le32(pos);
			pos += sacl_len;
		} else {
			oh->sacl = 0;
		}
		oh->dacl = cpu_to_le32(pos);
	}

	/* DACL header + kept ACEs (second walk, same decision) + new ACEs. */
	{
		struct ntfs_acl *odacl = (struct ntfs_acl *)(res + pos);
		u8 *dst = res + pos + sizeof(*odacl);

		odacl->revision = dacl_revision;
		odacl->alignment1 = 0;
		odacl->size = cpu_to_le16(sizeof(*odacl) + kept_len +
					  new_len);
		odacl->ace_count = cpu_to_le16(kept_count + new_count);
		odacl->alignment2 = 0;
		if (dacl_off) {
			const struct ntfs_acl *dacl =
				(const struct ntfs_acl *)((const u8 *)sd +
							 dacl_off);
			u16 acl_size = le16_to_cpu(dacl->size);

			err = sd_rewrite_walk_dacl((const u8 *)sd, dacl_off,
						   dacl_off + acl_size,
						   owner_sid, owner_len,
						   group_sid, group_len,
						   &dst, NULL, NULL);
			if (err) {
				kvfree(res);
				return err;
			}
		}
		for (i = 0; i < new_count; i++) {
			struct ntfs_ace *ace = (struct ntfs_ace *)dst;
			size_t ace_len = 8 + new_aces[i].sid_len;

			ace->type = new_aces[i].type;
			ace->flags = 0;
			ace->size = cpu_to_le16(ace_len);
			ace->mask = new_aces[i].mask;
			memcpy(dst + 8, new_aces[i].sid,
			       new_aces[i].sid_len);
			dst += ace_len;
		}
	}

	*out = res;
	*out_len = total_len;
	return 0;
}

/* ---- $SDS lookup + per-volume cache (docs/ACL-DESIGN.md §2.3) ---------- */

/*
 * $SDS is the named $DATA stream of $Secure. Its name in the same idiom
 * as I30 in dir.c. Note ntfs_attr_readall() cannot read it: its 64 KiB
 * cap is below a real $SDS (262 KiB on a fresh mkntfs image, two copies
 * of a handful of entries), so the lookup reads entry by entry with
 * ntfs_inode_attr_pread() instead.
 */
__le16 sds_name[] = { cpu_to_le16('$'), cpu_to_le16('S'),
		      cpu_to_le16('D'), cpu_to_le16('S'), 0 };

/* The second copy of every SD lives 256 KiB into $SDS (docs/ACL-DESIGN.md
 * §1, confirmed against an mkntfs image 2026-11-28: the first two
 * entries reappear byte-identical at +0x40000). */
#define NTFS_SDS_SECOND_COPY	0x40000

/*
 * Scan one copy of $SDS (at stream offset @base) for @security_id.
 * @avi is the open $SDS attribute inode; @data_size its size.
 *
 * Returns 0 with a kvmalloc'd copy of the SD in *@sd_out (length
 * *@sd_len_out), -ENODATA when the copy ends cleanly without the id
 * (zeroed entry, or the stream ends), or -EINVAL when an entry fails
 * validation (the caller then tries the other copy). A short pread is
 * -EIO. The caller frees *@sd_out with kvfree().
 *
 * Entries are 16-byte aligned and sorted by security_id; the scan is
 * linear (v1: typical volumes hold a handful of distinct SDs, and the
 * result is cached per volume -- see ntfs_sd_mode()).
 */
static int ntfs_sds_scan_copy(struct inode *avi, s64 data_size, loff_t base,
			      u32 security_id, u8 **sd_out, size_t *sd_len_out)
{
	loff_t pos = base;

	while (pos + (loff_t)sizeof(struct sds_entry) <= data_size) {
		struct sds_entry hdr;
		u64 step;
		u8 *sd;
		s64 got;
		u32 length;

		got = ntfs_inode_attr_pread(avi, pos, sizeof(hdr), (u8 *)&hdr);
		if (got != (s64)sizeof(hdr))
			return got < 0 ? (int)got : -EIO;
		/* A zeroed entry is the end of the entries in this copy. */
		if (!hdr.hash && !hdr.security_id && !hdr.offset && !hdr.length)
			return -ENODATA;
		length = le32_to_cpu(hdr.length);
		if (length < sizeof(hdr) ||
		    pos + (loff_t)length > data_size ||
		    le64_to_cpu(hdr.offset) != (u64)pos)
			return -EINVAL;
		if (le32_to_cpu(hdr.security_id) != security_id) {
			/* 64-bit step: a u32 (length + 15) could wrap to 0
			 * for a crafted length and spin this loop forever. */
			step = ((u64)length + 15) & ~15ULL;
			pos += (loff_t)step;
			continue;
		}
		sd = kvmalloc(length - sizeof(hdr), GFP_NOFS);
		if (!sd)
			return -ENOMEM;
		got = ntfs_inode_attr_pread(avi, pos + (loff_t)sizeof(hdr),
					    length - sizeof(hdr), sd);
		if (got != (s64)(length - sizeof(hdr))) {
			kvfree(sd);
			return got < 0 ? (int)got : -EIO;
		}
		*sd_out = sd;
		*sd_len_out = length - sizeof(hdr);
		return 0;
	}
	return -ENODATA;
}

/*
 * Find the SD for @security_id in $Secure:$SDS. Tries the first copy,
 * then the second copy at +256 KiB when the first is corrupt or does
 * not hold the id (a torn first copy can zero the entry). Returns 0
 * with a kvmalloc'd SD in *@sd_out, or a negative errno; the caller
 * frees *@sd_out with kvfree().
 */
static int ntfs_sds_lookup(struct ntfs_volume *vol, u32 security_id,
			   u8 **sd_out, size_t *sd_len_out)
{
	struct inode *avi;
	s64 data_size;
	int err;

	if (!vol->secure_ino)
		return -ENODEV;
	avi = ntfs_attr_iget(vol->secure_ino, AT_DATA, sds_name, 4);
	if (IS_ERR(avi))
		return PTR_ERR(avi);
	data_size = NTFS_I(avi)->data_size;
	err = ntfs_sds_scan_copy(avi, data_size, 0, security_id,
				 sd_out, sd_len_out);
	if (err == -EINVAL || err == -ENODATA) {
		if (data_size > NTFS_SDS_SECOND_COPY +
		    (s64)sizeof(struct sds_entry)) {
			int err2 = ntfs_sds_scan_copy(avi, data_size,
						      NTFS_SDS_SECOND_COPY,
						      security_id,
						      sd_out, sd_len_out);
			if (!err2)
				err = 0;
			else if (err == -ENODATA && err2 == -EINVAL)
				err = err2;
		}
	}
	iput(avi);
	return err;
}

int ntfs_sd_mode(struct ntfs_volume *vol, u32 security_id, bool is_dir,
		 unsigned int *mode_out)
{
	unsigned int mode;
	u8 *sd;
	size_t sd_len;
	int err, i;

	if (!vol || !mode_out)
		return -EINVAL;
	if (!security_id)
		return -ENODATA;

	mutex_lock(&vol->sd_cache_lock);
	for (i = 0; i < NTFS_SD_CACHE_SIZE; i++) {
		if (vol->sd_cache[i].security_id == security_id &&
		    vol->sd_cache[i].is_dir == is_dir) {
			*mode_out = vol->sd_cache[i].perm;
			vol->sd_cache_hits++;
			mutex_unlock(&vol->sd_cache_lock);
			return 0;
		}
	}
	vol->sd_cache_misses++;
	mutex_unlock(&vol->sd_cache_lock);

	err = ntfs_sds_lookup(vol, security_id, &sd, &sd_len);
	if (err)
		return err;
	err = ntfs_sd_dacl_mode(sd, sd_len, is_dir, &mode);
	kvfree(sd);
	if (err)
		return err;

	mutex_lock(&vol->sd_cache_lock);
	/* Another load may have inserted this id while the $SDS read was
	 * in flight; re-check under the lock instead of duplicating it. */
	for (i = 0; i < NTFS_SD_CACHE_SIZE; i++) {
		if (vol->sd_cache[i].security_id == security_id &&
		    vol->sd_cache[i].is_dir == is_dir) {
			*mode_out = vol->sd_cache[i].perm;
			mutex_unlock(&vol->sd_cache_lock);
			return 0;
		}
	}
	i = vol->sd_cache_next;
	vol->sd_cache[i].security_id = security_id;
	vol->sd_cache[i].is_dir = is_dir;
	vol->sd_cache[i].perm = mode;
	vol->sd_cache_next = (i + 1) % NTFS_SD_CACHE_SIZE;
	mutex_unlock(&vol->sd_cache_lock);
	*mode_out = mode;
	return 0;
}

void ntfs_sd_cache_stats(struct ntfs_volume *vol, unsigned long *hits,
			 unsigned long *misses)
{
	if (!vol)
		return;
	mutex_lock(&vol->sd_cache_lock);
	if (hits)
		*hits = vol->sd_cache_hits;
	if (misses)
		*misses = vol->sd_cache_misses;
	mutex_unlock(&vol->sd_cache_lock);
}
