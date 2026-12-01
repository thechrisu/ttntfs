// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * SD -> Unix mode mapping (docs/ACL-DESIGN.md §2) and the §2.2 write
 * path (§3.1 DACL rewrite, §3.2 $Secure allocation).
 *
 * The parser and the DACL rewrite are pure functions: no I/O, no
 * globals, so they are testable offline on synthetic SDs. Every
 * offset/length is validated against the buffer before it is
 * dereferenced; a crafted SD returns an error, never an
 * out-of-bounds read. The $SDS lookup and the $Secure allocation do
 * I/O (they run under the volume's locks; see ntfs_sd_chmod_alloc()).
 */

#include <linux/bitops.h>
#include <linux/blkdev.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "attrib.h"
#include "index.h"
#include "layout.h"
#include "mft.h"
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
	/* Shared-SID branch SIDs (declared here, not in the branch:
	 * new_aces[] keeps pointers to them past the branch's scope,
	 * and the emission loop below reads them there). */
	u8 known_auth[16], known_cgroup[16];
	size_t known_auth_len = 0, known_cgroup_len = 0;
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
	 *
	 * Shared owner/group SID: mkntfs's default SDs (and many
	 * Windows SDs) carry the same SID as owner and group
	 * (Administrators, S-1-5-32-544). Then one ALLOW to that SID
	 * grants BOTH the owner and the group class, so the two
	 * classes cannot be set independently through it: grant the
	 * group bits to the shared SID, the owner-only bits
	 * (owner & ~group) to an interactive SID (Authenticated
	 * Users, which feeds the owner class only), and deny the
	 * excess ((group | other) & ~owner) to the same interactive
	 * SID, which caps the owner without touching the group or
	 * other class. A zero group with nonzero other still needs
	 * the group marked seen, but a DENY to the shared SID would
	 * deny the owner too, so it goes to Creator Group instead
	 * (group class only). This is the exact inverse of the
	 * parser's class model.
	 */
	if (mode == 0) {
		new_aces[new_count].type = ACCESS_DENIED_ACE_TYPE;
		new_aces[new_count].sid = known_everyone;
		new_aces[new_count].sid_len = known_everyone_len;
		new_aces[new_count].mask = ntfs_rwx_to_mask(7, is_dir);
		new_count++;
	} else if (owner_sid && group_sid && owner_len == group_len &&
		   !memcmp(owner_sid, group_sid, owner_len)) {
		/* Shared owner/group SID (see the comment above). */
		unsigned int over;

		known_auth_len = ntfs_sid_known(known_auth, 5, 11, 0, 1);
		known_cgroup_len = ntfs_sid_known(known_cgroup, 3, 1, 0, 1);
		if (group_rwx == 0 && other_rwx != 0) {
			new_aces[new_count].type = ACCESS_DENIED_ACE_TYPE;
			new_aces[new_count].sid = known_cgroup;
			new_aces[new_count].sid_len = known_cgroup_len;
			new_aces[new_count].mask =
				ntfs_rwx_to_mask(7, is_dir);
			new_count++;
		}
		over = (group_rwx | other_rwx) & ~owner_rwx;
		if (over) {
			new_aces[new_count].type = ACCESS_DENIED_ACE_TYPE;
			new_aces[new_count].sid = known_auth;
			new_aces[new_count].sid_len = known_auth_len;
			new_aces[new_count].mask =
				ntfs_rwx_to_mask(over, is_dir);
			new_count++;
		}
		if (group_rwx) {
			new_aces[new_count].type = ACCESS_ALLOWED_ACE_TYPE;
			new_aces[new_count].sid = (const u8 *)owner_sid;
			new_aces[new_count].sid_len = owner_len;
			new_aces[new_count].mask =
				ntfs_rwx_to_mask(group_rwx, is_dir);
			new_count++;
		}
		if (owner_rwx & ~group_rwx) {
			new_aces[new_count].type = ACCESS_ALLOWED_ACE_TYPE;
			new_aces[new_count].sid = known_auth;
			new_aces[new_count].sid_len = known_auth_len;
			new_aces[new_count].mask =
				ntfs_rwx_to_mask(owner_rwx & ~group_rwx,
						 is_dir);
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
		/*
		 * The stored offset is the entry's offset within its
		 * copy: copy 2 is byte-identical to copy 1, so its
		 * entries carry copy-1 offsets (0, 0x80, ...), not
		 * their own stream positions. Compare against
		 * pos - base, not pos.
		 */
		if (length < sizeof(hdr) ||
		    pos + (loff_t)length > data_size ||
		    le64_to_cpu(hdr.offset) != (u64)(pos - base))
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

/* ---- $Secure allocation for chmod (docs/ACL-DESIGN.md §3.2) ---------- */
/*
 * Ported from ntfs-3g libntfs-3g/security.c (GPL, vendored at
 * tools/.local/src/ntfs-3g-2026.7.7): the $SDS hash, the append
 * layout (entries written to both copies 256 KiB apart, $SDS blocks
 * alternating copy 1 / copy 2, an entry never straddling a block
 * boundary, a fresh block stuffed with zeros so $SDS is not sparse),
 * and the $SDH/$SII index entry images. The allocation itself is
 * this port's own: the append point and the maximum id come from a
 * direct $SDS scan (not the $SII walk ntfs-3g uses), so a stale $SII
 * cannot misplace an append.
 *
 * Unjournaled (the journal hook is commit D). A crash mid-allocation
 * can leave an orphaned $SDS entry or a partial index pair; both are
 * harmless and self-healing (see ntfs_sd_chmod_alloc()).
 */

__le16 sdh_name[] = { cpu_to_le16('$'), cpu_to_le16('S'),
		      cpu_to_le16('D'), cpu_to_le16('H'), 0 };
__le16 sii_name[] = { cpu_to_le16('$'), cpu_to_le16('S'),
		      cpu_to_le16('I'), cpu_to_le16('I'), 0 };

/* $SDS blocks are 256 KiB; copy 1 lives in the even blocks, copy 2
 * in the odd blocks, each entry's second copy one block after its
 * first. The lowest security id Windows hands out. */
#define NTFS_SDS_BLOCK		0x40000
#define NTFS_FIRST_SECURITY_ID	0x100
/* $SDS stuffing: one 256 KiB block, written in 16 KiB chunks. */
#define NTFS_SDS_STUFF_CHUNK	0x4000

/*
 * ntfs_security_hash - the $SDS hash of @sd (@len bytes), ported from
 * ntfs-3g: the sum of the little-endian 32-bit words, rotating the
 * running hash left by 3 before adding each word. Trailing bytes
 * below a full word are ignored, exactly as ntfs-3g does (end =
 * pos + (len >> 2)). Verified against tools/images/basic-4k.img
 * entries 256 (0xf80312f0) and 257 (0x00b32451).
 */
static u32 ntfs_security_hash(const u8 *sd, size_t len)
{
	const __le32 *pos = (const __le32 *)sd;
	const __le32 *end = pos + (len >> 2);
	u32 hash = 0;

	while (pos < end) {
		hash = le32_to_cpu(*pos) + rol32(hash, 3);
		pos++;
	}
	return hash;
}

/*
 * Read the file's security_id from its $SI (v3 offset 52). Returns 0
 * with the id in *@id_out, or -ENODATA when the file has no $SI
 * security_id field (driver-created v1.2 $SI, 48 bytes) or the field
 * is 0, or another negative errno on lookup failure. The caller holds
 * no locks; the record is mapped here under mrec_lock.
 */
int ntfs_si_security_id(struct ntfs_inode *ni, u32 *id_out)
{
	struct mft_record *mrec;
	struct ntfs_attr_search_ctx *ctx;
	struct attr_record *a;
	struct standard_information *si;
	int err;

	mutex_lock(&ni->mrec_lock);
	mrec = map_mft_record(ni);
	if (IS_ERR(mrec)) {
		err = PTR_ERR(mrec);
		goto out_unlock;
	}
	ctx = ntfs_attr_get_search_ctx(ni, mrec);
	if (!ctx) {
		err = -ENOMEM;
		goto out_unmap;
	}
	ntfs_attr_reinit_search_ctx(ctx);
	err = ntfs_attr_lookup(AT_STANDARD_INFORMATION, NULL, 0, 0, 0,
			       NULL, 0, ctx);
	if (err)
		goto out_ctx;
	a = ctx->attr;
	if (a->non_resident ||
	    le32_to_cpu(a->data.resident.value_length) <
		    offsetof(struct standard_information, ver.v3.security_id) +
		    sizeof(__le32)) {
		err = -ENODATA;
		goto out_ctx;
	}
	si = (struct standard_information *)((u8 *)a +
		le16_to_cpu(a->data.resident.value_offset));
	*id_out = le32_to_cpu(si->ver.v3.security_id);
	err = *id_out ? 0 : -ENODATA;
out_ctx:
	ntfs_attr_put_search_ctx(ctx);
out_unmap:
	unmap_mft_record(ni);
out_unlock:
	mutex_unlock(&ni->mrec_lock);
	return err;
}

/*
 * Store @id in the file's $SI security_id field (v3 offset 52).
 * The $SI must already be v3 (72 bytes); a v1.2 $SI returns -ENODATA
 * (the caller mints nothing for such a file). Marks the record dirty
 * and the inode dirty; writeback carries it to disk.
 */
int ntfs_si_set_security_id(struct ntfs_inode *ni, u32 id)
{
	struct mft_record *mrec;
	struct ntfs_attr_search_ctx *ctx;
	struct attr_record *a;
	struct standard_information *si;
	int err;

	mutex_lock(&ni->mrec_lock);
	mrec = map_mft_record(ni);
	if (IS_ERR(mrec)) {
		err = PTR_ERR(mrec);
		goto out_unlock;
	}
	ctx = ntfs_attr_get_search_ctx(ni, mrec);
	if (!ctx) {
		err = -ENOMEM;
		goto out_unmap;
	}
	ntfs_attr_reinit_search_ctx(ctx);
	err = ntfs_attr_lookup(AT_STANDARD_INFORMATION, NULL, 0, 0, 0,
			       NULL, 0, ctx);
	if (err)
		goto out_ctx;
	a = ctx->attr;
	if (a->non_resident ||
	    le32_to_cpu(a->data.resident.value_length) <
		    offsetof(struct standard_information, ver.v3.security_id) +
		    sizeof(__le32)) {
		err = -ENODATA;
		goto out_ctx;
	}
	si = (struct standard_information *)((u8 *)a +
		le16_to_cpu(a->data.resident.value_offset));
	si->ver.v3.security_id = cpu_to_le32(id);
	mark_mft_record_dirty(ni);
	err = 0;
out_ctx:
	ntfs_attr_put_search_ctx(ctx);
out_unmap:
	unmap_mft_record(ni);
out_unlock:
	mutex_unlock(&ni->mrec_lock);
	return err;
}

/*
 * Scan $SDS for the allocation info: whether an SD equal to @sd
 * (@len bytes) already exists, the maximum security_id, and the
 * append offset (end of the last entry in copy 1, 16-aligned).
 * @avi is the open $SDS attribute inode; @data_size its size.
 *
 * Copy 1 lives in the even 256 KiB blocks; the walk skips the odd
 * blocks (copy 2's territory) — a header read there would fail the
 * offset check anyway, since copy 2's entries carry copy-1 offsets.
 *
 * Returns 0 on a clean scan. On a dedup hit *@found_id is the
 * existing id, *@found_off its stream offset, and the scan stops
 * (*@max_id / *@end_off are then unset). On a miss *@max_id is the
 * largest id seen (0 when the stream holds no entries) and *@end_off
 * the append point. -EINVAL on a corrupt entry (the caller fails
 * open rather than appending over a corrupt tail), -ENOMEM, -EIO on
 * a short pread. A zeroed entry ends the copy; a block exactly full
 * of entries ends it at the block boundary.
 */
static int ntfs_sds_scan_alloc(struct inode *avi, s64 data_size,
			       const u8 *sd, size_t len,
			       u32 *found_id, loff_t *found_off,
			       u32 *max_id, loff_t *end_off)
{
	loff_t pos = 0;
	u32 max = 0;

	*found_id = 0;
	while (pos + (loff_t)sizeof(struct sds_entry) <= data_size) {
		struct sds_entry hdr;
		u64 step;
		s64 got;
		u32 length;

		/* Odd 256 KiB block: copy 2's territory, skip it — but
		 * only when the next even block can hold an entry;
		 * otherwise this block is full and the scan ends here
		 * (the caller pushes the append to the next even
		 * block). */
		if (pos & NTFS_SDS_BLOCK) {
			if (pos + NTFS_SDS_BLOCK +
			    (loff_t)sizeof(struct sds_entry) > data_size)
				break;
			pos += NTFS_SDS_BLOCK;
			continue;
		}
		got = ntfs_inode_attr_pread(avi, pos, sizeof(hdr),
					    (u8 *)&hdr);
		if (got != (s64)sizeof(hdr))
			return got < 0 ? (int)got : -EIO;
		/* A zeroed entry is the end of the entries in this copy. */
		if (!hdr.hash && !hdr.security_id && !hdr.offset &&
		    !hdr.length)
			break;
		length = le32_to_cpu(hdr.length);
		if (length < sizeof(hdr) ||
		    pos + (loff_t)length > data_size ||
		    le64_to_cpu(hdr.offset) != (u64)pos)
			return -EINVAL;
		if (le32_to_cpu(hdr.security_id) > max)
			max = le32_to_cpu(hdr.security_id);
		if (length - sizeof(hdr) == len) {
			u8 *cand = kvmalloc(len, GFP_NOFS);

			if (!cand)
				return -ENOMEM;
			got = ntfs_inode_attr_pread(avi,
					pos + (loff_t)sizeof(hdr),
					len, cand);
			if (got != (s64)len) {
				kvfree(cand);
				return got < 0 ? (int)got : -EIO;
			}
			if (!memcmp(cand, sd, len)) {
				*found_id =
					le32_to_cpu(hdr.security_id);
				*found_off = pos;
				kvfree(cand);
				return 0;
			}
			kvfree(cand);
		}
		/* 64-bit step: a u32 (length + 15) could wrap to 0 for
		 * a crafted length and spin this loop forever. */
		step = ((u64)length + 15) & ~15ULL;
		pos += (loff_t)step;
	}
	*max_id = max;
	*end_off = pos;
	return 0;
}

/*
 * Write one $SDS entry (20-byte header + @sd) at @offs (copy 1) and
 * @offs + 256 KiB (copy 2). Returns 0, or a negative errno. A short
 * write is -EIO; pwrite extends the stream (and its data_size) as
 * needed, so no separate fallocate is required.
 */
static int ntfs_sds_write_entry(struct inode *avi, u32 hash, u32 id,
				loff_t offs, const u8 *sd, size_t len)
{
	struct sds_entry hdr;
	u8 *buf;
	s64 got;
	int err = 0;

	buf = kvmalloc(sizeof(hdr) + len, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	hdr.hash = cpu_to_le32(hash);
	hdr.security_id = cpu_to_le32(id);
	hdr.offset = cpu_to_le64((u64)offs);
	hdr.length = cpu_to_le32(sizeof(hdr) + len);
	memcpy(buf, &hdr, sizeof(hdr));
	memcpy(buf + sizeof(hdr), sd, len);
	got = ntfs_inode_attr_pwrite(avi, offs, sizeof(hdr) + len, buf,
				     false);
	if (got != (s64)(sizeof(hdr) + len)) {
		err = got < 0 ? (int)got : -EIO;
		goto out;
	}
	got = ntfs_inode_attr_pwrite(avi, offs + NTFS_SDS_BLOCK,
				     sizeof(hdr) + len, buf, false);
	if (got != (s64)(sizeof(hdr) + len))
		err = got < 0 ? (int)got : -EIO;
out:
	kvfree(buf);
	return err;
}

/*
 * Make sure copy 2 holds the entry found by a dedup hit at @offs:
 * when an earlier allocation wrote copy 1 but died before copy 2
 * (or before the indexes), the retry dedups to the same id and this
 * heals copy 2 instead of appending a duplicate. Returns 0 when
 * copy 2 already matches, or after writing it.
 */
static int ntfs_sds_ensure_copy2(struct inode *avi, u32 hash, u32 id,
				 loff_t offs, const u8 *sd, size_t len)
{
	struct sds_entry hdr;
	s64 got;
	u8 *cand;
	int err;

	got = ntfs_inode_attr_pread(avi, offs + NTFS_SDS_BLOCK,
				    sizeof(hdr), (u8 *)&hdr);
	if (got == (s64)sizeof(hdr) &&
	    hdr.hash == cpu_to_le32(hash) &&
	    hdr.security_id == cpu_to_le32(id) &&
	    hdr.offset == cpu_to_le64((u64)offs) &&
	    hdr.length == cpu_to_le32(sizeof(hdr) + len)) {
		cand = kvmalloc(len, GFP_NOFS);
		if (!cand)
			return -ENOMEM;
		got = ntfs_inode_attr_pread(avi,
				offs + NTFS_SDS_BLOCK + (loff_t)sizeof(hdr),
				len, cand);
		if (got == (s64)len && !memcmp(cand, sd, len)) {
			kvfree(cand);
			return 0;
		}
		kvfree(cand);
		if (got < 0)
			return (int)got;
		/* Short read or differing bytes: rewrite the entry. */
	}
	/* Copy 2 is missing or differs: rewrite the whole entry. */
	err = ntfs_sds_write_entry(avi, hash, id, offs, sd, len);
	/* write_entry wrote copy 1 too (identical bytes); harmless. */
	return err;
}

/*
 * Stuff a fresh 256 KiB $SDS block with zeros, so $SDS is not left
 * sparse when the second copy of the first entry in the block is
 * written 256 KiB further ahead (ntfs-3g entersecurity_stuff).
 * Returns 0, or a negative errno.
 */
static int ntfs_sds_stuff_block(struct inode *avi, loff_t offs)
{
	u8 *zero;
	loff_t pos = offs;
	int err = 0;

	zero = kvmalloc(NTFS_SDS_STUFF_CHUNK, GFP_NOFS);
	if (!zero)
		return -ENOMEM;
	memset(zero, 0, NTFS_SDS_STUFF_CHUNK);
	while (pos < offs + NTFS_SDS_BLOCK) {
		s64 got = ntfs_inode_attr_pwrite(avi, pos,
				NTFS_SDS_STUFF_CHUNK, zero, false);

		if (got != (s64)NTFS_SDS_STUFF_CHUNK) {
			err = got < 0 ? (int)got : -EIO;
			break;
		}
		pos += NTFS_SDS_STUFF_CHUNK;
	}
	kvfree(zero);
	return err;
}

/*
 * Build the $SII index entry image for (@hash, @id) at $SDS offset
 * @offs with entry length @entry_len (header + SD). 40 bytes:
 * header (data_offset 20, data_length 20), key (security_id),
 * data (hash, securid, dataoffsl, dataoffsh, datasize).
 * Layout verified against tools/images/basic-4k.img $Secure roots.
 */
static void ntfs_sd_build_sii(u8 *buf, u32 hash, u32 id, u64 offs,
			      u32 entry_len)
{
	struct index_entry *ie = (struct index_entry *)buf;
	__le32 *data;

	memset(buf, 0, 40);
	ie->data.vi.data_offset = cpu_to_le16(20);
	ie->data.vi.data_length = cpu_to_le16(20);
	ie->data.vi.reservedV = 0;
	ie->length = cpu_to_le16(40);
	ie->key_length = cpu_to_le16(4);
	ie->flags = 0;
	ie->reserved = 0;
	ie->key.sii.security_id = cpu_to_le32(id);
	data = (__le32 *)(buf + 20);
	data[0] = cpu_to_le32(hash);
	data[1] = cpu_to_le32(id);
	data[2] = cpu_to_le32((u32)(offs & 0xFFFFFFFFU));
	data[3] = cpu_to_le32((u32)(offs >> 32));
	data[4] = cpu_to_le32(entry_len);
}

/*
 * Build the $SDH index entry image for (@hash, @id) at $SDS offset
 * @offs with entry length @entry_len. 48 bytes: header (data_offset
 * 24, data_length 20), key (hash, security_id), data (hash, securid,
 * dataoffsl, dataoffsh, datasize), fill3 0x00490049 in the tail
 * padding (Windows generally fills it with that value).
 */
static void ntfs_sd_build_sdh(u8 *buf, u32 hash, u32 id, u64 offs,
			      u32 entry_len)
{
	struct index_entry *ie = (struct index_entry *)buf;
	__le32 *data;

	memset(buf, 0, 48);
	ie->data.vi.data_offset = cpu_to_le16(24);
	ie->data.vi.data_length = cpu_to_le16(20);
	ie->data.vi.reservedV = 0;
	ie->length = cpu_to_le16(48);
	ie->key_length = cpu_to_le16(8);
	ie->flags = 0;
	ie->reserved = 0;
	ie->key.sdh.hash = cpu_to_le32(hash);
	ie->key.sdh.security_id = cpu_to_le32(id);
	data = (__le32 *)(buf + 24);
	data[0] = cpu_to_le32(hash);
	data[1] = cpu_to_le32(id);
	data[2] = cpu_to_le32((u32)(offs & 0xFFFFFFFFU));
	data[3] = cpu_to_le32((u32)(offs >> 32));
	data[4] = cpu_to_le32(entry_len);
	data[5] = cpu_to_le32(0x00490049);
}

/*
 * Insert one index entry, treating -EEXIST as success: a torn
 * earlier attempt may already have written this key, and the entry
 * is for this id by construction. Returns 0, or a negative errno.
 *
 * The key is looked up first and the insert skipped when present:
 * ntfs_ie_add() reports a present key with ntfs_error(), and the
 * errors=remount-ro policy would take the volume read-only for
 * what is an expected retry, not corruption. The lookup runs under
 * the same mrec_lock as the insert (and the caller's
 * secure_alloc_lock serializes allocators), so the key cannot
 * appear between the check and the insert.
 *
 * The index context is built on the $INDEX_ROOT attribute inode, not
 * on $Secure's base inode: ntfs_ir_truncate() grows the root via
 * ntfs_attr_truncate(idx_ni), which looks the attribute up by
 * (type, name, name_len). $Secure's base inode is a file inode
 * (AT_DATA, unnamed), so a context built on it looks up the unnamed
 * $DATA -- which $Secure does not have -- and the resize fails with
 * -ENOENT the first time the root must grow (and the error path takes
 * the volume read-only). Directories work because their base inode
 * IS the index inode (type AT_INDEX_ROOT, name "$I30"). This is the
 * first code to insert into a non-directory index root; upstream
 * never did, so the latent mismatch never fired there.
 */
static int ntfs_sd_index_insert_one(struct ntfs_volume *vol,
				    __le16 *name, struct index_entry *ie,
				    bool *inserted_out)
{
	struct inode *ir_vi;
	struct ntfs_index_context *icx;
	int err;

	if (inserted_out)
		*inserted_out = false;
	ir_vi = ntfs_attr_iget(vol->secure_ino, AT_INDEX_ROOT, name, 4);
	if (IS_ERR(ir_vi))
		return PTR_ERR(ir_vi);
	icx = ntfs_index_ctx_get(NTFS_I(ir_vi), name, 4);
	if (!icx) {
		iput(ir_vi);
		return -ENOMEM;
	}
	/*
	 * Directory callers hold the parent record's mrec_lock around
	 * ntfs_ie_add (dir.c); the index code itself takes no mrec_lock.
	 * Hold $Secure's base record lock the same way while the root
	 * is looked up, resized or reparented.
	 */
	mutex_lock(&NTFS_I(vol->secure_ino)->mrec_lock);
	err = ntfs_index_lookup(&ie->key, le16_to_cpu(ie->key_length), icx);
	if (!err) {
		/* Already present: a torn earlier attempt wrote it. */
		mutex_unlock(&NTFS_I(vol->secure_ino)->mrec_lock);
		ntfs_index_ctx_put(icx);
		iput(ir_vi);
		return 0;
	}
	if (err != -ENOENT) {
		mutex_unlock(&NTFS_I(vol->secure_ino)->mrec_lock);
		ntfs_index_ctx_put(icx);
		iput(ir_vi);
		return err;
	}
	/* Not present: reinit (the lookup leaves the context
	 * positioned) and let ntfs_ie_add do its own lookup+insert. */
	ntfs_index_ctx_reinit(icx);
	err = ntfs_ie_add(icx, ie);
	mutex_unlock(&NTFS_I(vol->secure_ino)->mrec_lock);
	ntfs_index_ctx_put(icx);
	iput(ir_vi);
	if (!err && inserted_out)
		*inserted_out = true;
	return err;
}

/*
 * Allocate @sd (@len bytes) in $Secure: dedup by byte compare, else
 * append a new entry (both copies) and insert the $SII/$SDH entries.
 * The new (or deduped) id is returned in *@id_out. The caller holds
 * vol->secure_alloc_lock across the whole scan-alloc-write sequence;
 * see ntfs_sd_chmod_alloc() for why. Returns 0, or a negative errno
 * (fail-open for the caller). When @flush_data is true the written
 * $SDS ranges are flushed to the device before the index inserts
 * (the journaled path's durability point: the entry bytes must be
 * durable before the transaction commits, because no log record
 * carries non-resident data). @sii_inserted_out / @sdh_inserted_out
 * (either may be NULL) report whether each index entry was actually
 * inserted (false when it was already present).
 */
int ntfs_sd_alloc_new(struct ntfs_volume *vol, const u8 *sd,
		      size_t len, bool flush_data, u32 *id_out,
		      bool *sii_inserted_out, bool *sdh_inserted_out,
		      u32 *hash_out)
{
	struct inode *avi;
	s64 data_size;
	u32 hash, found_id, max_id, new_id;
	loff_t found_off, end_off, offs;
	u32 entry_len;
	int err;
	u8 sii[40], sdh[48];

	if (sii_inserted_out)
		*sii_inserted_out = false;
	if (sdh_inserted_out)
		*sdh_inserted_out = false;
	if (!vol->secure_ino)
		return -ENODEV;
	avi = ntfs_attr_iget(vol->secure_ino, AT_DATA, sds_name, 4);
	if (IS_ERR(avi))
		return PTR_ERR(avi);
	data_size = NTFS_I(avi)->data_size;
	err = ntfs_sds_scan_alloc(avi, data_size, sd, len, &found_id,
				  &found_off, &max_id, &end_off);
	if (err)
		goto out_iput;
	hash = ntfs_security_hash(sd, len);
	if (hash_out)
		*hash_out = hash;
	entry_len = sizeof(struct sds_entry) + len;
	if (found_id) {
		/* Dedup hit: the SD is already in $SDS. Heal copy 2
		 * when a torn earlier attempt left it missing, then
		 * re-insert the indexes (a torn attempt may have
		 * written one and not the other; -EEXIST is success). */
		err = ntfs_sds_ensure_copy2(avi, hash, found_id, found_off,
					    sd, len);
		if (err)
			goto out_iput;
		new_id = found_id;
		offs = found_off;
	} else {
		if (max_id == 0xFFFFFFFF) {
			err = -ENOSPC;
			goto out_iput;
		}
		new_id = max_id + 1;
		if (new_id < NTFS_FIRST_SECURITY_ID)
			new_id = NTFS_FIRST_SECURITY_ID;
		offs = end_off;
		/*
		 * An entry never straddles a 256 KiB block boundary:
		 * copy 1 lives in the even blocks, copy 2 in the odd
		 * ones. offs is in an even block (the scan only walks
		 * those), so the last byte crossing into the next block
		 * pushes offs to the next even block start.
		 */
		if ((offs + entry_len - 1) & NTFS_SDS_BLOCK)
			offs = ((offs + entry_len - 1) |
				(NTFS_SDS_BLOCK - 1)) + 1;
		/* Landing exactly on a block boundary: stuff the fresh
		 * block with zeros before writing into it, so $SDS is
		 * not left sparse. */
		if (!(offs & (NTFS_SDS_BLOCK - 1))) {
			err = ntfs_sds_stuff_block(avi, offs);
			if (err)
				goto out_iput;
		}
		err = ntfs_sds_write_entry(avi, hash, new_id, offs, sd, len);
		if (err)
			goto out_iput;
	}
	/*
	 * The journaled path's durability point: the entry bytes (both
	 * copies, plus any stuffed block, all inside [offs, offs +
	 * 0x40000 + entry_len)) must reach the device before the
	 * transaction commits — the log carries the $SI id and the
	 * index entries, but no record carries non-resident data.
	 * filemap_write_and_wait_range only writes dirty folios, so
	 * the 256 KiB gap between the copies costs nothing. The
	 * writeback alone is not the barrier: on a real volatile-cache
	 * disk the device may destage the commit record's sectors
	 * before these bytes, so the flush below (blkdev_issue_flush,
	 * an F_FULLFSYNC here) orders the entry bytes before the
	 * commit append (round 62, sweep B8). A flush failure fails
	 * the allocation (fail-open: the entry is orphaned and deduped
	 * on retry).
	 */
	if (flush_data) {
		err = filemap_write_and_wait_range(
			avi->i_mapping, offs,
			offs + NTFS_SDS_BLOCK + entry_len - 1);
		if (err)
			goto out_iput;
		err = blkdev_issue_flush(vol->sb->s_bdev);
		if (err)
			goto out_iput;
	}
	ntfs_sd_build_sii(sii, hash, new_id, (u64)offs, entry_len);
	err = ntfs_sd_index_insert_one(vol, sii_name,
				       (struct index_entry *)sii,
				       sii_inserted_out);
	if (err)
		goto out_iput;
	ntfs_sd_build_sdh(sdh, hash, new_id, (u64)offs, entry_len);
	err = ntfs_sd_index_insert_one(vol, sdh_name,
				       (struct index_entry *)sdh,
				       sdh_inserted_out);
	if (err)
		goto out_iput;
	*id_out = new_id;
	err = 0;
out_iput:
	iput(avi);
	return err;
}

int ntfs_sd_chmod_prepare(struct ntfs_volume *vol, struct ntfs_inode *ni,
			  unsigned int mode, bool is_dir, u32 *old_id_out,
			  u8 **new_sd_out, size_t *new_len_out)
{
	u32 old_id;
	u8 *old_sd, *new_sd;
	size_t old_len, new_len;
	int err;

	if (!vol || !ni || !old_id_out || !new_sd_out || !new_len_out)
		return -EINVAL;
	if (mode > 0777)
		return -EINVAL;
	if (!vol->secure_ino)
		return -ENODEV;
	err = ntfs_si_security_id(ni, &old_id);
	if (err)
		return err;
	err = ntfs_sds_lookup(vol, old_id, &old_sd, &old_len);
	if (err)
		return err;
	err = ntfs_sd_rewrite_dacl(old_sd, old_len, is_dir, mode,
				   &new_sd, &new_len);
	kvfree(old_sd);
	if (err)
		return err;
	*old_id_out = old_id;
	*new_sd_out = new_sd;
	*new_len_out = new_len;
	return 0;
}

int ntfs_sd_chmod_alloc(struct ntfs_volume *vol, struct ntfs_inode *ni,
			unsigned int mode, bool is_dir)
{
	u32 old_id, new_id;
	u8 *new_sd;
	size_t new_len;
	int err;

	err = ntfs_sd_chmod_prepare(vol, ni, mode, is_dir, &old_id,
				    &new_sd, &new_len);
	if (err)
		return err;
	/*
	 * Serialize the whole scan-alloc-write sequence: two concurrent
	 * chmods must not scan the same max id and append over each
	 * other. The $SI update below is per-file (and the chmod path
	 * already holds the file's inode_lock), so it stays outside
	 * this lock; only the shared $SDS/$SDH/$SII state is inside.
	 */
	mutex_lock(&vol->secure_alloc_lock);
	err = ntfs_sd_alloc_new(vol, new_sd, new_len, false, &new_id,
				NULL, NULL, NULL);
	mutex_unlock(&vol->secure_alloc_lock);
	if (err) {
		kvfree(new_sd);
		return err;
	}
	kvfree(new_sd);
	if (new_id == old_id)
		return 0;
	err = ntfs_si_set_security_id(ni, new_id);
	if (err)
		return err;
	mark_inode_dirty(VFS_I(ni));
	return 0;
}
