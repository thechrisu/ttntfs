// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * test_sd.c - the SD -> Unix mode mapping (docs/ACL-DESIGN.md §2).
 *
 * The parser (core/ntfs/security.c) is pure, so these tests build
 * synthetic self-relative SDs in memory and check the exact mode (or
 * the exact error) for each. Positive cases fail if the parser is a
 * stub returning -EINVAL; malformed cases fail if the parser reads
 * past a boundary instead of refusing (run under ASan + UBSan via
 * pre-push stage 9 / the asan ctest stage). The rewrite tests
 * (test_rewrite_*) do the same for ntfs_sd_rewrite_dacl()
 * (docs/ACL-DESIGN.md §3.1): rewrite to a mode, re-parse, and check
 * the mode comes back exactly, including a sweep of all 512 modes
 * for files and directories.
 *
 * Well-known SIDs used below (docs/ACL-DESIGN.md §2.1):
 *   Everyone S-1-1-0, Authenticated Users S-1-5-11, Users S-1-5-32-545,
 *   Interactive S-1-5-4, SYSTEM S-1-5-18, Administrators S-1-5-32-544.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <linux/slab.h> /* kvmalloc/kvfree for the rewritten SD */

#include "layout.h"
#include "security.h"

static int failures, checks;
#define CHECK(cond) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	}								\
} while (0)

/* ---- SD builder ---------------------------------------------------------- */

struct sid_spec {
	u32 auth;
	u32 subs[4];
	int nsub;
};

static const struct sid_spec SID_EVERYONE = { 1, { 0 }, 1 };
static const struct sid_spec SID_AUTH_USERS = { 5, { 11 }, 1 };
static const struct sid_spec SID_USERS = { 5, { 32, 545 }, 2 };
static const struct sid_spec SID_INTERACTIVE = { 5, { 4 }, 1 };
static const struct sid_spec SID_SYSTEM = { 5, { 18 }, 1 };
static const struct sid_spec SID_ADMINS = { 5, { 32, 544 }, 2 };
static const struct sid_spec SID_OWNER = { 5, { 21, 100, 200, 1001 }, 4 };
static const struct sid_spec SID_GROUP = { 5, { 21, 100, 200, 513 }, 4 };
static const struct sid_spec SID_DOMAIN_UNKNOWN = { 5, { 21, 100, 200, 9999 }, 4 };
static const struct sid_spec SID_CREATOR_OWNER = { 3, { 0 }, 1 };

struct sd_builder {
	u8 buf[2048];
	size_t len;		/* bytes used */
	size_t acl_off;		/* offset of the ACL header, or 0 */
	size_t ace_count_off;	/* offset of ace_count in the ACL header */
	int ace_count;
};

static void put16(u8 *p, u16 v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
}

static void put32(u8 *p, u32 v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}

static size_t sid_len(const struct sid_spec *s)
{
	return 8 + 4 * s->nsub;
}

static size_t sid_write(u8 *buf, size_t off, const struct sid_spec *s)
{
	struct ntfs_sid *sid = (struct ntfs_sid *)(buf + off);
	int i;

	sid->revision = 1;
	sid->sub_authority_count = s->nsub;
	memset(sid->identifier_authority.value, 0, 6);
	sid->identifier_authority.value[5] = s->auth & 0xff;
	for (i = 0; i < s->nsub; i++)
		sid->sub_authority[i] = cpu_to_le32(s->subs[i]);
	return sid_len(s);
}

/* Start an SD: header with no owner/group/DACL yet. */
static void sb_init(struct sd_builder *b)
{
	memset(b, 0, sizeof(*b));
	b->len = sizeof(struct security_descriptor_relative);
	b->buf[0] = 1; /* revision */
	put16(b->buf + 2, le16_to_cpu(SE_SELF_RELATIVE | SE_DACL_PRESENT));
}

static size_t sb_add_sid(struct sd_builder *b, const struct sid_spec *s)
{
	size_t off = b->len;

	b->len += sid_write(b->buf, off, s);
	return off;
}

static void sb_set_owner(struct sd_builder *b, size_t off)
{
	put32(b->buf + 4, off); /* owner field: bytes 4-7 of the header */
}

static void sb_set_group(struct sd_builder *b, size_t off)
{
	put32(b->buf + 8, off); /* group field: bytes 8-11 of the header */
}

static void sb_begin_acl(struct sd_builder *b)
{
	b->acl_off = b->len;
	b->ace_count = 0;
	b->len += sizeof(struct ntfs_acl);
	b->buf[b->acl_off] = 2; /* ACL revision */
	b->ace_count_off = b->acl_off + 4;
}

static void sb_add_ace(struct sd_builder *b, u8 type, u8 flags, u32 mask,
		       const struct sid_spec *sid)
{
	size_t off = b->len;
	size_t size = 8 + sid_len(sid);
	struct ntfs_ace *ace = (struct ntfs_ace *)(b->buf + off);

	ace->type = type;
	ace->flags = flags;
	put16(b->buf + off + 2, size);
	put32(b->buf + off + 4, mask);
	sid_write(b->buf, off + 8, sid);
	b->len += size;
	b->ace_count++;
}

static void sb_finish(struct sd_builder *b)
{
	put32(b->buf + 16, b->acl_off); /* dacl offset */
	put16(b->buf + b->acl_off + 2, b->len - b->acl_off); /* ACL size */
	put16(b->buf + b->ace_count_off, b->ace_count);
}

/* A typical Windows file DACL: SYSTEM + Administrators full, Users read. */
static void build_typical(struct sd_builder *b, u32 users_mask)
{
	size_t owner_off, group_off;

	sb_init(b);
	owner_off = sb_add_sid(b, &SID_OWNER);
	group_off = sb_add_sid(b, &SID_GROUP);
	sb_set_owner(b, owner_off);
	sb_set_group(b, group_off);
	sb_begin_acl(b);
	sb_add_ace(b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_ALL, &SID_SYSTEM);
	sb_add_ace(b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_ALL, &SID_ADMINS);
	sb_add_ace(b, ACCESS_ALLOWED_ACE_TYPE, 0, users_mask, &SID_USERS);
	sb_finish(b);
}

static int mode_of(struct sd_builder *b, bool is_dir, unsigned int *mode)
{
	return ntfs_sd_dacl_mode(b->buf, b->len, is_dir, mode);
}

/* ---- cases ---------------------------------------------------------------- */

static void test_typical_file(void)
{
	struct sd_builder b;
	unsigned int mode;
	int err;

	/* Users read+execute: the mounting user reads and executes. */
	build_typical(&b, GENERIC_READ | GENERIC_EXECUTE);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0500);

	/* Users read+write+execute: full for the mounting user. */
	build_typical(&b, GENERIC_ALL);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0700);

	/* Users read only. */
	build_typical(&b, GENERIC_READ);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0400);
}

static void test_everyone(void)
{
	struct sd_builder b;
	unsigned int mode;
	int err;

	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_ALL, &SID_EVERYONE);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0777);

	/* Everyone read only: owner, group and other all read. */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_READ, &SID_EVERYONE);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0444);
}

static void test_null_and_empty_dacl(void)
{
	struct sd_builder b;
	unsigned int mode;
	int err;

	/* No DACL at all (SE_DACL_PRESENT clear): full access. */
	sb_init(&b);
	put16(b.buf + 2, le16_to_cpu(SE_SELF_RELATIVE));
	b.len = sizeof(struct security_descriptor_relative);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0777);

	/* SE_DACL_PRESENT set but dacl offset 0: explicitly NULL DACL. */
	sb_init(&b);
	b.len = sizeof(struct security_descriptor_relative);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0777);

	/* Present but zero ACEs: -ENODATA (caller falls back). */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == -ENODATA);
}

static void test_deny_aces(void)
{
	struct sd_builder b;
	unsigned int mode;
	int err;

	/* Everyone full, then Everyone denied write: 0555. */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_ALL, &SID_EVERYONE);
	sb_add_ace(&b, ACCESS_DENIED_ACE_TYPE, 0, FILE_WRITE_DATA, &SID_EVERYONE);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0555);

	/* Users full, then Users denied write: owner loses write only. */
	build_typical(&b, GENERIC_ALL);
	sb_add_ace(&b, ACCESS_DENIED_ACE_TYPE, 0, FILE_WRITE_DATA, &SID_USERS);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0500);

	/* Owner full, then owner denied write. */
	sb_init(&b);
	{
		size_t owner_off = sb_add_sid(&b, &SID_OWNER);
		sb_set_owner(&b, owner_off);
	}
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_ALL, &SID_OWNER);
	sb_add_ace(&b, ACCESS_DENIED_ACE_TYPE, 0, FILE_WRITE_DATA, &SID_OWNER);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0500);

	/* A deny for an unresolvable domain SID is ignored (fail-open). */
	build_typical(&b, GENERIC_READ);
	sb_add_ace(&b, ACCESS_DENIED_ACE_TYPE, 0, GENERIC_ALL, &SID_DOMAIN_UNKNOWN);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0400);
}

static void test_skipped_aces(void)
{
	struct sd_builder b;
	unsigned int mode;
	int err;

	/* Inherit-only Users full + normal Users read: only the read counts. */
	build_typical(&b, GENERIC_READ);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, INHERIT_ONLY_ACE, GENERIC_ALL,
		   &SID_USERS);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0400);

	/* Object-allow and audit ACEs are skipped. */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_OBJECT_ACE_TYPE, 0, GENERIC_ALL, &SID_USERS);
	sb_add_ace(&b, SYSTEM_AUDIT_ACE_TYPE, 0, GENERIC_ALL, &SID_USERS);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_READ, &SID_USERS);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0400);
}

static void test_generic_mapping(void)
{
	struct sd_builder b;
	unsigned int mode;
	int err;

	/* Each generic right maps to exactly its rwx bit. */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_READ, &SID_USERS);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0 && mode == 0400);

	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_WRITE, &SID_USERS);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0 && mode == 0200);

	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_EXECUTE, &SID_USERS);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0 && mode == 0100);

	/* Bare attribute / standard rights grant no data access. */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0,
		   FILE_READ_ATTRIBUTES | DELETE | WRITE_DAC, &SID_USERS);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0 && mode == 0000);

	/* Specific bits: read+write+execute. */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0,
		   FILE_READ_DATA | FILE_WRITE_DATA | FILE_EXECUTE, &SID_USERS);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0 && mode == 0700);
}

static void test_group_and_creator(void)
{
	struct sd_builder b;
	unsigned int mode;
	int err;
	size_t owner_off, group_off;

	/* Group SID read+execute, Users read: owner 4, group 5, other 0. */
	sb_init(&b);
	owner_off = sb_add_sid(&b, &SID_OWNER);
	group_off = sb_add_sid(&b, &SID_GROUP);
	sb_set_owner(&b, owner_off);
	sb_set_group(&b, group_off);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0,
		   FILE_READ_DATA | FILE_EXECUTE, &SID_GROUP);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_READ, &SID_USERS);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0450);

	/* Group full, then group denied write: group 5. */
	sb_init(&b);
	owner_off = sb_add_sid(&b, &SID_OWNER);
	group_off = sb_add_sid(&b, &SID_GROUP);
	sb_set_owner(&b, owner_off);
	sb_set_group(&b, group_off);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_ALL, &SID_GROUP);
	sb_add_ace(&b, ACCESS_DENIED_ACE_TYPE, 0, FILE_WRITE_DATA, &SID_GROUP);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_READ, &SID_USERS);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0450);

	/* Creator Owner full: the owner class gets it. */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_ALL, &SID_CREATOR_OWNER);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0700);

	/* Authenticated Users and Interactive are interactive principals:
	 * their grants land in the owner bits, not the other bits. */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_READ, &SID_AUTH_USERS);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_EXECUTE, &SID_INTERACTIVE);
	sb_finish(&b);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0);
	CHECK(mode == 0500);
}

static void test_dir_delete_child(void)
{
	struct sd_builder b;
	unsigned int mode;
	int err;

	/* FILE_DELETE_CHILD grants write on a directory, nothing on a file. */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, FILE_DELETE_CHILD, &SID_USERS);
	sb_finish(&b);
	err = mode_of(&b, true, &mode);
	CHECK(err == 0 && mode == 0200);
	err = mode_of(&b, false, &mode);
	CHECK(err == 0 && mode == 0000);
}

/* ---- DACL rewrite tests (docs/ACL-DESIGN.md §3.1) -------------------- */
/*
 * The rewrite takes an SD + a mode and returns a new SD whose DACL
 * grants that mode. Every test below rewrites, then re-parses the
 * result with the read path: a test fails if the rewrite is a stub
 * (link error), if it returns an error, or if the re-parsed mode is
 * not the requested one. The sweep at the end covers all 512 modes
 * for files and directories, which pins the deny construction (the
 * owner class is the union of the owner SID and the interactive
 * principals, so other-bits the owner lacks must be denied to the
 * owner SID; the group falls back to other when no group ACE was
 * seen, so a zero group with nonzero other needs a group DENY).
 */

static u16 get16(const u8 *p)
{
	return (u16)p[0] | ((u16)p[1] << 8);
}

static u32 get32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
		((u32)p[3] << 24);
}

/* Rewrite @b to @mode; on success return the new SD (kvfree it) and
 * check it re-parses to @mode. Returns NULL (with a CHECK fired) on
 * any failure. */
static u8 *rewrite_ok(struct sd_builder *b, bool is_dir, unsigned int mode,
		       size_t *out_len)
{
	u8 *out = NULL;
	size_t len = 0;
	unsigned int got;
	int err;

	err = ntfs_sd_rewrite_dacl(b->buf, b->len, is_dir, mode, &out, &len);
	CHECK(err == 0);
	if (err)
		return NULL;
	CHECK(out != NULL);
	CHECK(len > 0);
	err = ntfs_sd_dacl_mode(out, len, is_dir, &got);
	CHECK(err == 0);
	CHECK(got == mode);
	if (out_len)
		*out_len = len;
	return out;
}

/* Find the first ACE in @sd (length @len) with type @type whose SID
 * equals @sid; returns its offset, or 0 when absent. The SID bytes
 * are built with sid_write into a scratch buffer for comparison. */
static size_t find_ace(const u8 *sd, size_t len, const struct sid_spec *sid,
		       u8 type, size_t *ace_len_out)
{
	u8 want[80];
	size_t want_len, dacl_off, acl_size, ace_count, pos;
	u16 i;

	want_len = sid_write(want, 0, sid);
	if (len < sizeof(struct security_descriptor_relative))
		return 0;
	dacl_off = get32(sd + 16);
	if (dacl_off + 8 > len)
		return 0;
	acl_size = get16(sd + dacl_off + 2);
	ace_count = get16(sd + dacl_off + 4);
	if (dacl_off + acl_size > len)
		return 0;
	pos = dacl_off + sizeof(struct ntfs_acl);
	for (i = 0; i < ace_count; i++) {
		u16 ace_size;

		if (pos + 8 > dacl_off + acl_size)
			return 0;
		ace_size = get16(sd + pos + 2);
		if (ace_size < 8 || pos + ace_size > dacl_off + acl_size)
			return 0;
		if (sd[pos] == type && ace_size >= 8 + want_len &&
		    !memcmp(sd + pos + 8, want, want_len)) {
			if (ace_len_out)
				*ace_len_out = ace_size;
			return pos;
		}
		pos += ace_size;
	}
	return 0;
}

/* Count ACEs in @sd (length @len) with the given type; 0 on a bad SD. */
static unsigned int count_aces(const u8 *sd, size_t len, u8 type)
{
	size_t dacl_off, acl_size, ace_count, pos;
	unsigned int n = 0;
	u16 i;

	if (len < sizeof(struct security_descriptor_relative))
		return 0;
	dacl_off = get32(sd + 16);
	if (dacl_off + 8 > len)
		return 0;
	acl_size = get16(sd + dacl_off + 2);
	ace_count = get16(sd + dacl_off + 4);
	if (dacl_off + acl_size > len)
		return 0;
	pos = dacl_off + sizeof(struct ntfs_acl);
	for (i = 0; i < ace_count; i++) {
		u16 ace_size;

		if (pos + 8 > dacl_off + acl_size)
			return 0;
		ace_size = get16(sd + pos + 2);
		if (ace_size < 8 || pos + ace_size > dacl_off + acl_size)
			return 0;
		if (sd[pos] == type)
			n++;
		pos += ace_size;
	}
	return n;
}

/* Append a SACL holding one audit ACE for SYSTEM, and point the SD
 * header at it (SE_SACL_PRESENT). The SACL is written after the DACL. */
static void sb_add_sacl(struct sd_builder *b)
{
	size_t off = b->len;
	size_t size;
	u16 control;

	/* ACL header + one ACE: 8 + (8 + SID_SYSTEM length). */
	size = sizeof(struct ntfs_acl) + 8 + sid_len(&SID_SYSTEM);
	b->buf[off] = 2; /* ACL revision */
	put16(b->buf + off + 2, size);
	put16(b->buf + off + 4, 1);
	{
		struct ntfs_ace *ace =
			(struct ntfs_ace *)(b->buf + off +
					    sizeof(struct ntfs_acl));

		ace->type = SYSTEM_AUDIT_ACE_TYPE;
		ace->flags = 0;
		put16(b->buf + off + sizeof(struct ntfs_acl) + 2,
		      8 + sid_len(&SID_SYSTEM));
		put32(b->buf + off + sizeof(struct ntfs_acl) + 4,
		      GENERIC_ALL);
		sid_write(b->buf, off + sizeof(struct ntfs_acl) + 8,
			  &SID_SYSTEM);
	}
	put32(b->buf + 12, off); /* sacl offset */
	control = get16(b->buf + 2);
	put16(b->buf + 2, control | le16_to_cpu(SE_SACL_PRESENT));
	b->len += size;
}

static void test_rewrite_typical(void)
{
	struct sd_builder b;
	u8 *out;
	size_t len, ace_off, ace_len;
	u32 mask;

	/* Users read: mode 0400. Rewrite to 644. */
	build_typical(&b, GENERIC_READ);
	out = rewrite_ok(&b, false, 0644, &len);
	CHECK(out != NULL);
	if (!out)
		return;

	/* SYSTEM and Administrators ACEs survive byte-identical. */
	ace_off = find_ace(b.buf, b.len, &SID_SYSTEM,
			   ACCESS_ALLOWED_ACE_TYPE, &ace_len);
	CHECK(ace_off != 0);
	if (ace_off) {
		size_t out_off = find_ace(out, len, &SID_SYSTEM,
					  ACCESS_ALLOWED_ACE_TYPE, NULL);
		CHECK(out_off != 0);
		if (out_off)
			CHECK(!memcmp(b.buf + ace_off, out + out_off,
				      ace_len));
	}
	ace_off = find_ace(b.buf, b.len, &SID_ADMINS,
			   ACCESS_ALLOWED_ACE_TYPE, &ace_len);
	CHECK(ace_off != 0);
	if (ace_off) {
		size_t out_off = find_ace(out, len, &SID_ADMINS,
					  ACCESS_ALLOWED_ACE_TYPE, NULL);
		CHECK(out_off != 0);
		if (out_off)
			CHECK(!memcmp(b.buf + ace_off, out + out_off,
				      ace_len));
	}

	/* The new ACEs use specific rights, not GENERIC_*. */
	ace_off = find_ace(out, len, &SID_OWNER, ACCESS_ALLOWED_ACE_TYPE,
			   NULL);
	CHECK(ace_off != 0);
	if (ace_off) {
		mask = get32(out + ace_off + 4);
		CHECK(mask == (le32_to_cpu(FILE_READ_DATA) |
			       le32_to_cpu(FILE_WRITE_DATA) |
			       le32_to_cpu(FILE_APPEND_DATA)));
	}
	ace_off = find_ace(out, len, &SID_GROUP, ACCESS_ALLOWED_ACE_TYPE,
			   NULL);
	CHECK(ace_off != 0);
	if (ace_off) {
		mask = get32(out + ace_off + 4);
		CHECK(mask == le32_to_cpu(FILE_READ_DATA));
	}
	ace_off = find_ace(out, len, &SID_EVERYONE, ACCESS_ALLOWED_ACE_TYPE,
			   NULL);
	CHECK(ace_off != 0);
	if (ace_off) {
		mask = get32(out + ace_off + 4);
		CHECK(mask == le32_to_cpu(FILE_READ_DATA));
	}
	kvfree(out);
}

static void test_rewrite_deny(void)
{
	struct sd_builder b;
	u8 *out;
	size_t len, ace_off;

	/* Everyone full, then Everyone denied write: 0555. */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_ALL, &SID_EVERYONE);
	sb_add_ace(&b, ACCESS_DENIED_ACE_TYPE, 0, FILE_WRITE_DATA, &SID_EVERYONE);
	sb_finish(&b);
	out = rewrite_ok(&b, false, 0750, &len);
	CHECK(out != NULL);
	if (!out)
		return;
	/* The old deny is gone: no DENY ACE for Everyone remains. */
	ace_off = find_ace(out, len, &SID_EVERYONE,
			   ACCESS_DENIED_ACE_TYPE, NULL);
	CHECK(ace_off == 0);
	kvfree(out);
}

static void test_rewrite_null_empty(void)
{
	struct sd_builder b;
	u8 *out;

	/* NULL DACL: a fresh DACL is built from the SIDs. */
	sb_init(&b);
	{
		size_t owner_off = sb_add_sid(&b, &SID_OWNER);
		size_t group_off = sb_add_sid(&b, &SID_GROUP);
		sb_set_owner(&b, owner_off);
		sb_set_group(&b, group_off);
	}
	b.len = sizeof(struct security_descriptor_relative) +
		sid_len(&SID_OWNER) + sid_len(&SID_GROUP);
	out = rewrite_ok(&b, false, 0640, NULL);
	CHECK(out != NULL);
	if (out)
		kvfree(out);

	/* Empty DACL: same, a fresh DACL. */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_finish(&b);
	out = rewrite_ok(&b, false, 0755, NULL);
	CHECK(out != NULL);
	if (out)
		kvfree(out);
}

static void test_rewrite_mode000(void)
{
	struct sd_builder b;
	u8 *out;
	size_t len, ace_off;
	u32 mask;

	build_typical(&b, GENERIC_ALL);
	out = rewrite_ok(&b, false, 0000, &len);
	CHECK(out != NULL);
	if (!out)
		return;
	/* Exactly one DENY ACE: to Everyone. The kept SYSTEM /
	 * Administrators ALLOWs stay (they are outside the
	 * interactive set), so ALLOWs are not counted here — but no
	 * ALLOW for an interactive principal may remain. */
	CHECK(count_aces(out, len, ACCESS_DENIED_ACE_TYPE) == 1);
	CHECK(find_ace(out, len, &SID_EVERYONE, ACCESS_ALLOWED_ACE_TYPE,
		       NULL) == 0);
	CHECK(find_ace(out, len, &SID_OWNER, ACCESS_ALLOWED_ACE_TYPE,
		       NULL) == 0);
	CHECK(find_ace(out, len, &SID_GROUP, ACCESS_ALLOWED_ACE_TYPE,
		       NULL) == 0);
	ace_off = find_ace(out, len, &SID_EVERYONE,
			   ACCESS_DENIED_ACE_TYPE, NULL);
	CHECK(ace_off != 0);
	if (ace_off) {
		mask = get32(out + ace_off + 4);
		CHECK(mask == (le32_to_cpu(FILE_READ_DATA) |
			       le32_to_cpu(FILE_WRITE_DATA) |
			       le32_to_cpu(FILE_APPEND_DATA) |
			       le32_to_cpu(FILE_EXECUTE)));
	}
	kvfree(out);
}

static void test_rewrite_owner_subset(void)
{
	struct sd_builder b;
	u8 *out;

	/* Everyone full: the owner class would inherit other's bits
	 * without a deny. These modes need the owner DENY. */
	sb_init(&b);
	{
		size_t owner_off = sb_add_sid(&b, &SID_OWNER);
		size_t group_off = sb_add_sid(&b, &SID_GROUP);
		sb_set_owner(&b, owner_off);
		sb_set_group(&b, group_off);
	}
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_ALL, &SID_EVERYONE);
	sb_finish(&b);
	out = rewrite_ok(&b, false, 0407, NULL);
	CHECK(out != NULL);
	if (out)
		kvfree(out);
	out = rewrite_ok(&b, false, 0047, NULL);
	CHECK(out != NULL);
	if (out)
		kvfree(out);
	out = rewrite_ok(&b, false, 0070, NULL);
	CHECK(out != NULL);
	if (out)
		kvfree(out);
	out = rewrite_ok(&b, false, 0007, NULL);
	CHECK(out != NULL);
	if (out)
		kvfree(out);
	out = rewrite_ok(&b, false, 0755, NULL);
	CHECK(out != NULL);
	if (out)
		kvfree(out);
}

static void test_rewrite_dir(void)
{
	struct sd_builder b;
	u8 *out;
	size_t len, ace_off;
	u32 mask;

	/* Directory: the write ACEs carry FILE_DELETE_CHILD. */
	build_typical(&b, GENERIC_ALL);
	out = rewrite_ok(&b, true, 0755, &len);
	CHECK(out != NULL);
	if (!out)
		return;
	ace_off = find_ace(out, len, &SID_OWNER, ACCESS_ALLOWED_ACE_TYPE,
			   NULL);
	CHECK(ace_off != 0);
	if (ace_off) {
		mask = get32(out + ace_off + 4);
		CHECK((mask & le32_to_cpu(FILE_DELETE_CHILD)) != 0);
	}
	kvfree(out);

	/* File: same mode, no FILE_DELETE_CHILD in the write ACEs. */
	build_typical(&b, GENERIC_ALL);
	out = rewrite_ok(&b, false, 0755, &len);
	CHECK(out != NULL);
	if (!out)
		return;
	ace_off = find_ace(out, len, &SID_OWNER, ACCESS_ALLOWED_ACE_TYPE,
			   NULL);
	CHECK(ace_off != 0);
	if (ace_off) {
		mask = get32(out + ace_off + 4);
		CHECK((mask & le32_to_cpu(FILE_DELETE_CHILD)) == 0);
	}
	kvfree(out);
}

static void test_rewrite_preserved(void)
{
	struct sd_builder b;
	u8 *out;
	size_t len, ace_off, ace_len, sacl_off, sacl_len;

	/* Unknown domain SID + a SACL: both survive byte-identical. */
	build_typical(&b, GENERIC_READ);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_ALL,
		   &SID_DOMAIN_UNKNOWN);
	sb_finish(&b);
	sb_add_sacl(&b);
	out = rewrite_ok(&b, false, 0600, &len);
	CHECK(out != NULL);
	if (!out)
		return;
	ace_off = find_ace(b.buf, b.len, &SID_DOMAIN_UNKNOWN,
			   ACCESS_ALLOWED_ACE_TYPE, &ace_len);
	CHECK(ace_off != 0);
	if (ace_off) {
		size_t out_off = find_ace(out, len, &SID_DOMAIN_UNKNOWN,
					  ACCESS_ALLOWED_ACE_TYPE, NULL);
		CHECK(out_off != 0);
		if (out_off)
			CHECK(!memcmp(b.buf + ace_off, out + out_off,
				      ace_len));
	}
	sacl_off = get32(b.buf + 12);
	sacl_len = get16(b.buf + sacl_off + 2);
	{
		size_t out_sacl_off = get32(out + 12);
		size_t out_sacl_len = get16(out + out_sacl_off + 2);
		CHECK(out_sacl_len == sacl_len);
		if (out_sacl_len == sacl_len)
			CHECK(!memcmp(b.buf + sacl_off, out + out_sacl_off,
				      sacl_len));
	}
	kvfree(out);
}

static void test_rewrite_no_group_sid(void)
{
	struct sd_builder b;
	u8 *out;
	size_t len, ace_off;

	/* Owner SID only: the group ACE falls back to Creator Group. */
	sb_init(&b);
	{
		size_t owner_off = sb_add_sid(&b, &SID_OWNER);
		sb_set_owner(&b, owner_off);
	}
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_ALL, &SID_USERS);
	sb_finish(&b);
	out = rewrite_ok(&b, false, 0750, &len);
	CHECK(out != NULL);
	if (!out)
		return;
	ace_off = find_ace(out, len, &SID_CREATOR_OWNER,
			   ACCESS_ALLOWED_ACE_TYPE, NULL);
	/* No Creator Owner ACE: the owner SID exists, so it is used. */
	CHECK(ace_off == 0);
	{
		static const struct sid_spec SID_CREATOR_GROUP = { 3, { 1 }, 1 };

		ace_off = find_ace(out, len, &SID_CREATOR_GROUP,
				   ACCESS_ALLOWED_ACE_TYPE, NULL);
		CHECK(ace_off != 0);
	}
	kvfree(out);
}

static void test_rewrite_inherit_only_kept(void)
{
	struct sd_builder b;
	u8 *out;
	size_t len, ace_off, ace_len;

	/* Inherit-only Everyone full + effective Users read: the
	 * inherit-only ACE survives byte-identical (chmod is per-file). */
	sb_init(&b);
	sb_begin_acl(&b);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, INHERIT_ONLY_ACE,
		   GENERIC_ALL, &SID_EVERYONE);
	sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE, 0, GENERIC_READ, &SID_USERS);
	sb_finish(&b);
	out = rewrite_ok(&b, false, 0700, &len);
	CHECK(out != NULL);
	if (!out)
		return;
	ace_off = find_ace(b.buf, b.len, &SID_EVERYONE,
			   ACCESS_ALLOWED_ACE_TYPE, &ace_len);
	CHECK(ace_off != 0);
	if (ace_off) {
		/* find_ace does not filter on flags: locate the kept
		 * ACE by scanning the output for an inherit-only ACE
		 * for Everyone and compare bytes. */
		size_t dacl_off = get32(out + 16);
		size_t acl_size = get16(out + dacl_off + 2);
		size_t ace_count = get16(out + dacl_off + 4);
		size_t pos = dacl_off + sizeof(struct ntfs_acl);
		size_t found = 0;
		u16 i;

		for (i = 0; i < ace_count; i++) {
			u16 sz = get16(out + pos + 2);

			if (sz < 8 || pos + sz > dacl_off + acl_size)
				break;
			if (out[pos] == ACCESS_ALLOWED_ACE_TYPE &&
			    (out[pos + 1] & INHERIT_ONLY_ACE) &&
			    sz == ace_len &&
			    !memcmp(b.buf + ace_off, out + pos, ace_len))
				found = 1;
			pos += sz;
		}
		CHECK(found != 0);
	}
	kvfree(out);
}

static void test_rewrite_sweep(void)
{
	struct sd_builder b;
	unsigned int mode;
	bool is_dir;

	/* All 512 modes, files and directories: rewrite then re-parse
	 * must give back exactly the requested mode. Two input shapes:
	 * distinct owner/group SIDs, and the shared case where owner
	 * and group are the same SID (mkntfs's default SDs carry
	 * Administrators for both -- a single ALLOW to that SID grants
	 * both classes, so the rewrite must split the bits through
	 * an interactive SID instead; SD-256's exact shape, which
	 * parses to 0440). */
	for (mode = 0; mode <= 0777; mode++) {
		for (is_dir = false; ; is_dir = true) {
			u8 *out;
			bool shared;

			for (shared = false; ; shared = true) {
				sb_init(&b);
				if (!shared) {
					size_t owner_off =
						sb_add_sid(&b, &SID_OWNER);
					size_t group_off =
						sb_add_sid(&b, &SID_GROUP);
					sb_set_owner(&b, owner_off);
					sb_set_group(&b, group_off);
					sb_begin_acl(&b);
					sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE,
						   0, GENERIC_ALL,
						   &SID_EVERYONE);
				} else {
					size_t admins_off =
						sb_add_sid(&b, &SID_ADMINS);
					sb_set_owner(&b, admins_off);
					sb_set_group(&b, admins_off);
					sb_begin_acl(&b);
					sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE,
						   0, 0x00120089,
						   &SID_SYSTEM);
					sb_add_ace(&b, ACCESS_ALLOWED_ACE_TYPE,
						   0, 0x00120089,
						   &SID_ADMINS);
				}
				sb_finish(&b);
				out = rewrite_ok(&b, is_dir, mode, NULL);
				CHECK(out != NULL);
				if (out)
					kvfree(out);
				if (shared)
					break;
			}
			if (is_dir)
				break;
		}
	}
}

static void test_rewrite_malformed(void)
{
	struct sd_builder b;
	u8 *out = NULL;
	size_t len = 0;
	int err;

	/* Shorter than the SD header. */
	build_typical(&b, GENERIC_READ);
	err = ntfs_sd_rewrite_dacl(b.buf, 10, false, 0644, &out, &len);
	CHECK(err == -EINVAL);

	/* Bad revision. */
	build_typical(&b, GENERIC_READ);
	b.buf[0] = 2;
	err = ntfs_sd_rewrite_dacl(b.buf, b.len, false, 0644, &out, &len);
	CHECK(err == -EINVAL);

	/* Mode above 0777. */
	build_typical(&b, GENERIC_READ);
	err = ntfs_sd_rewrite_dacl(b.buf, b.len, false, 01000, &out, &len);
	CHECK(err == -EINVAL);

	/* NULL inputs. */
	err = ntfs_sd_rewrite_dacl(NULL, 100, false, 0644, &out, &len);
	CHECK(err == -EINVAL);
	build_typical(&b, GENERIC_READ);
	err = ntfs_sd_rewrite_dacl(b.buf, b.len, false, 0644, NULL, &len);
	CHECK(err == -EINVAL);
	err = ntfs_sd_rewrite_dacl(b.buf, b.len, false, 0644, &out, NULL);
	CHECK(err == -EINVAL);
	CHECK(out == NULL);
}

static void test_malformed(void)
{
	struct sd_builder b;
	unsigned int mode;
	int err;

	/* Shorter than the SD header. */
	build_typical(&b, GENERIC_READ);
	err = ntfs_sd_dacl_mode(b.buf, 10, false, &mode);
	CHECK(err == -EINVAL);

	/* Bad revision. */
	build_typical(&b, GENERIC_READ);
	b.buf[0] = 2;
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* Not self-relative. */
	build_typical(&b, GENERIC_READ);
	put16(b.buf + 2, le16_to_cpu(SE_DACL_PRESENT));
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* Owner offset past the end. */
	build_typical(&b, GENERIC_READ);
	put32(b.buf + 8, 0xffff);
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* Owner SID claims 4 sub-authorities but the buffer ends after 1.
	 * The owner SID starts at offset 20 (after the 20-byte header). */
	build_typical(&b, GENERIC_READ);
	b.buf[20 + 1] = 4; /* sub_authority_count in the owner SID */
	err = ntfs_sd_dacl_mode(b.buf, 20 + 12, false, &mode);
	CHECK(err == -EINVAL);

	/* Owner SID sub-authority count above the 15 maximum. */
	build_typical(&b, GENERIC_READ);
	b.buf[20 + 1] = 16;
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* DACL offset past the end. */
	build_typical(&b, GENERIC_READ);
	put32(b.buf + 16, 0xffff);
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* ACL size smaller than the header. */
	build_typical(&b, GENERIC_READ);
	put16(b.buf + b.acl_off + 2, 4);
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* ACL size runs past the SD end. */
	build_typical(&b, GENERIC_READ);
	put16(b.buf + b.acl_off + 2, 0x7fff);
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* ACL revision 1 is not accepted (2 and 4 only). */
	build_typical(&b, GENERIC_READ);
	b.buf[b.acl_off] = 1;
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* First ACE size zero: the walk cannot advance. */
	build_typical(&b, GENERIC_READ);
	put16(b.buf + b.acl_off + 8 + 2, 0);
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* First ACE size not a multiple of 4. */
	build_typical(&b, GENERIC_READ);
	put16(b.buf + b.acl_off + 8 + 2, 9);
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* First ACE size runs past the ACL end. */
	build_typical(&b, GENERIC_READ);
	put16(b.buf + b.acl_off + 8 + 2, 0x7fff);
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* ace_count claims more ACEs than fit in the ACL. */
	build_typical(&b, GENERIC_READ);
	put16(b.buf + b.ace_count_off, 40);
	err = mode_of(&b, false, &mode);
	CHECK(err == -EINVAL);

	/* NULL inputs. */
	err = ntfs_sd_dacl_mode(NULL, 100, false, &mode);
	CHECK(err == -EINVAL);
	build_typical(&b, GENERIC_READ);
	err = ntfs_sd_dacl_mode(b.buf, b.len, false, NULL);
	CHECK(err == -EINVAL);
}

int main(void)
{
	test_typical_file();
	test_everyone();
	test_null_and_empty_dacl();
	test_deny_aces();
	test_skipped_aces();
	test_generic_mapping();
	test_group_and_creator();
	test_dir_delete_child();
	test_rewrite_typical();
	test_rewrite_deny();
	test_rewrite_null_empty();
	test_rewrite_mode000();
	test_rewrite_owner_subset();
	test_rewrite_dir();
	test_rewrite_preserved();
	test_rewrite_no_group_sid();
	test_rewrite_inherit_only_kept();
	test_rewrite_sweep();
	test_rewrite_malformed();
	test_malformed();
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
