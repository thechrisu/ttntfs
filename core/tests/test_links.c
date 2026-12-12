// SPDX-License-Identifier: GPL-2.0
/*
 * test_links.c - hard links, symlinks, timestamps and permissions.
 *
 * All four were implemented and none was exercised by anything. What each
 * group is here to catch:
 *
 *   hard links   A link count that is one too high leaves the MFT record and
 *                its clusters allocated after the last name is gone: a silent
 *                leak. One too low frees a record another name still points
 *                at: silent data loss, and the loss surfaces later, on a
 *                different file, when the record is reused. Neither shows up
 *                in a read-back of the file just touched, so every mutating
 *                case here ends in ntfsck.
 *   symlinks     Written as WSL reparse points (IO_REPARSE_TAG_LX_SYMLINK).
 *                The target is the only copy of the information; if readlink
 *                loses or truncates it the link is unrecoverable, and nothing
 *                else on the volume looks wrong.
 *   timestamps   NTFS counts 100 ns ticks from 1601 and Unix counts seconds
 *                from 1970. A conversion that is off by the epoch constant
 *                puts every file 369 years away, and a conversion that is off
 *                by a factor of ten is not obviously wrong on a screen.
 *   permissions  noowners: the mode the caller sees comes from the mount
 *                options, not from the volume. If fmask/dmask stop being
 *                applied, files quietly become world-writable.
 *
 * Verified against the implementation before being asserted: core/vfs/namei.c
 * (__ntfs_link, ntfs_delete, __ntfs_create), core/vfs/api.c (mode_of,
 * fill_attr, ntfs_setattr, ntfs_symlink, ntfs_readlink), core/vfs/file.c
 * (ntfs_vfs_setattr), core/ntfs/reparse.c and core/ntfs/time.h. Where the port
 * refuses something, or does something surprising, the comment says so.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>

#include "ntfscore.h"
#include "ntfsport/bdev.h"
#include "ntfs_image.h"
/*
 * The conversion itself, so the known values below are checked directly and
 * not only through a mount. Included by relative path on purpose: core/ntfs is
 * NOT on this target's include path, because a time.h there would shadow the
 * system <time.h> that linux/time64.h needs.
 */
#include <linux/types.h>
#include <linux/xattr.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <asm/byteorder.h>
#include <linux/math64.h>
#include "../ntfs/time.h"
/* ntfs_reparse_tag_dt_types() for the DT_UNKNOWN test (§18): reparse.h
 * declares only core functions, no conflicting definitions. The two
 * forward declarations silence "declared inside parameter list"
 * warnings: the test never dereferences either struct. */
struct ntfs_inode;
struct ntfs_volume;
#include "../ntfs/reparse.h"
/* C13 ($Quota $O SID collation): the index-layer internals the test
 * drives directly. layout.h first: FILE_Extend, AT_INDEX_ROOT,
 * struct index_entry / struct ntfs_sid, MREF/IS_ERR_MREF. The
 * rename dance is the one api.c/super_glue.c use: core/ntfs/inode.h
 * declares an internal struct ntfs_attr and kernel-signature
 * ntfs_getattr()/ntfs_setattr(), which collide with the public ABI
 * in ntfscore.h; rename the internal ones for these includes only. */
#define ntfs_attr ntfs_attr_internal
#define ntfs_getattr ntfs_getattr_internal
#define ntfs_setattr ntfs_setattr_internal
#include "../ntfs/layout.h"
#include "../ntfs/inode.h"
#include "../ntfs/index.h"
#include "../ntfs/collate.h"
#include "../ntfs/dir.h"
#undef ntfs_attr
#undef ntfs_getattr
#undef ntfs_setattr

/* $EA test hook: the VFS xattr handler table is exported from ea.c
 * (see ea.h); the test drives handlers[0]->set/get directly because
 * the public ntfs_setxattr() stores xattrs as ADS and never reaches
 * ntfs_set_ea(). Declared here rather than including ea.h, whose
 * internal headers collide with ntfscore.h. */
extern const struct xattr_handler *const ntfs_xattr_handlers[];

/* G64 (round 123): the metadata-race test reads the $EA stream
 * directly. Declared here rather than including attrib.h, whose
 * internal headers collide with ntfscore.h (same reason as above). */
extern void *ntfs_attr_readall(struct ntfs_inode *ni, const __le32 type,
		__le16 *name, u32 name_len, s64 *data_size);

/* The volume handle behind ntfscore.h's ntfs_volume_t (core/vfs/glue.h):
 * its first two fields are sb and the core struct ntfs_volume *. Declared
 * here rather than including glue.h, whose identifiers collide with
 * ntfscore.h (see the top of core/vfs/api.c). Only the layout of those
 * two fields is relied on. */
struct ntfs_volume_handle_test {
	struct super_block *sb;
	struct ntfs_volume *vol;
};

/* Scratch images go under $TMPDIR when set: /tmp is a 512 MiB tmpfs on
 * some machines and the 16 TiB geometry image needs ~600 MiB while
 * mkntfs materialises $Bitmap. */
static const char *scratch_dir(void)
{
	const char *t = getenv("TMPDIR");
	return t && *t ? t : "/tmp";
}


static int failures, checks;
#define CHECK(cond) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	}								\
} while (0)

#define CHECK_MSG(cond, ...) do {					\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);	\
		fprintf(stderr, __VA_ARGS__);				\
		fprintf(stderr, "\n");					\
	}								\
} while (0)

static const char *images_dir(void)
{
	const char *d = getenv("NTFS_IMAGES");
	return d && *d ? d : "tools/images";
}

/* ---- a scratch copy of a fixture ------------------------------------- */

/*
 * Each test gets its own copy under its own name: the fixtures are shared with
 * every other test and a repair run, or a half-written image, would be a
 * measurement of the repair rather than of the driver.
 */
static char scratch[1024];

static int copy_fixture(const char *tag)
{
	char src[1024];
	int in, out;
	char buf[1 << 16];
	ssize_t n;

	snprintf(src, sizeof(src), "%s/basic-4k.img", images_dir());
	snprintf(scratch, sizeof(scratch), "%s/ttntfs-links-%d-%s.img", scratch_dir(),
		 (int)getpid(), tag);
	in = open(src, O_RDONLY);
	if (in < 0)
		return -1;
	out = open(scratch, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) { close(in); return -1; }
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, (size_t)n) != n) { close(in); close(out); return -1; }
	close(in);
	close(out);
	return 0;
}

/*
 * ntfsck catches what a read-back cannot: a link count that disagrees with the
 * number of FILE_NAME attributes, an index entry with no attribute behind it,
 * an MFT record still marked in use with nothing referencing it. Always -n:
 * repairing the image under test would measure the repair.
 */
static void fsck_clean(const char *what)
{
	const char *ck = getenv("NTFS_NTFSCK");
	char cmd[2048];
	int rc;

	if (!ck || !*ck || access(ck, X_OK) != 0) {
		fprintf(stderr, "SKIP fsck(%s): NTFS_NTFSCK not usable\n", what);
		return;
	}
	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' >/dev/null 2>&1", ck, scratch);
	rc = system(cmd);
	checks++;
	if (rc != 0) {
		failures++;
		fprintf(stderr, "FAIL ntfsck -n after %s: exit %d (image left at %s)\n",
			what, rc, scratch);
		/* Show what it found; the image is about to be unlinked. */
		snprintf(cmd, sizeof(cmd), "'%s' -n '%s' 2>&1 | tail -20 1>&2", ck, scratch);
		rc = system(cmd);
		(void)rc;
	}
}

/* ---- mount / unmount ------------------------------------------------- */

struct vol {
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root;
};

static int vol_up_flags(struct vol *v, uint32_t flags, uint16_t fmask, uint16_t dmask,
			uid_t uid, gid_t gid);

static int vol_up(struct vol *v, uint16_t fmask, uint16_t dmask,
		  uid_t uid, gid_t gid)
{
	return vol_up_flags(v, 0, fmask, dmask, uid, gid);
}

static int vol_up_flags(struct vol *v, uint32_t flags, uint16_t fmask, uint16_t dmask,
			uid_t uid, gid_t gid)
{
	struct ntfs_mount_options o = { .flags = flags, .uid = uid, .gid = gid,
					.fmask = fmask, .dmask = dmask };
	int err;

	memset(v, 0, sizeof(*v));
	v->dev = ntfs_bdev_open_path(scratch, false);
	if (!v->dev)
		return -ENOENT;
	err = ntfs_mount(v->dev, &o, &v->vol);
	if (err) {
		ntfs_bdev_close(v->dev);
		v->dev = NULL;
		return err;
	}
	err = ntfs_volume_root(v->vol, &v->root);
	if (err) {
		ntfs_unmount(v->vol);
		ntfs_bdev_close(v->dev);
		v->dev = NULL;
		return err;
	}
	return 0;
}

static void vol_down(struct vol *v)
{
	if (!v->dev)
		return;
	ntfs_inode_put(v->root);
	ntfs_unmount(v->vol);
	ntfs_bdev_close(v->dev);
	v->dev = NULL;
}

/* ---- 1. hard links: the count, the shared inode, the shared data ----- */

/*
 * The whole point of a hard link is that the two names are one file. If they
 * ever stop sharing an inode number the caller's inode cache splits in two and
 * a write through one name is invisible through the other.
 */
static void test_hard_links(void)
{
	struct vol v;
	ntfs_inode_t *a = NULL, *b = NULL;
	struct ntfs_attr aa, ab;
	char buf[32];
	uint64_t ino;

	if (copy_fixture("hardlinks") != 0) {
		fprintf(stderr, "SKIP test_hard_links: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_hard_links: mount failed\n");
		unlink(scratch);
		return;
	}

	CHECK(ntfs_create(v.root, "one.txt", 0100644, &a) == 0);
	if (!a) goto out;
	CHECK(ntfs_write(a, "hello", 5, 0) == 5);
	CHECK(ntfs_getattr(a, &aa) == 0);
	CHECK(aa.nlink == 1);
	ino = aa.inode_no;

	/* Second name. */
	CHECK(ntfs_link(a, v.root, "two.txt") == 0);
	CHECK(ntfs_getattr(a, &aa) == 0);
	CHECK_MSG(aa.nlink == 2, "nlink after link is %u, expected 2", aa.nlink);

	CHECK(ntfs_lookup(v.root, "two.txt", &b) == 0);
	if (b) {
		CHECK(ntfs_getattr(b, &ab) == 0);
		CHECK_MSG(ab.inode_no == ino,
			  "the two names are different inodes: %llu vs %llu",
			  (unsigned long long)ab.inode_no, (unsigned long long)ino);
		CHECK(ab.nlink == 2);
		CHECK(ab.size == 5);
		memset(buf, 0, sizeof(buf));
		CHECK(ntfs_read(b, buf, 5, 0) == 5);
		CHECK(memcmp(buf, "hello", 5) == 0);

		/* A write through the new name must be visible through the old. */
		CHECK(ntfs_write(b, "HELLO", 5, 0) == 5);
		memset(buf, 0, sizeof(buf));
		CHECK(ntfs_read(a, buf, 5, 0) == 5);
		CHECK_MSG(memcmp(buf, "HELLO", 5) == 0,
			  "the two names do not share data: read '%.5s'", buf);
		ntfs_inode_put(b);
		b = NULL;
	}

	/* Drop the first name. The file must still be there under the second. */
	CHECK(ntfs_unlink(v.root, "one.txt") == 0);
	CHECK(ntfs_getattr(a, &aa) == 0);
	CHECK_MSG(aa.nlink == 1, "nlink after unlinking one of two names is %u, expected 1",
		  aa.nlink);
	CHECK(ntfs_lookup(v.root, "one.txt", &b) == -ENOENT);
	CHECK(ntfs_lookup(v.root, "two.txt", &b) == 0);
	if (b) {
		memset(buf, 0, sizeof(buf));
		CHECK_MSG(ntfs_read(b, buf, 5, 0) == 5,
			  "the surviving name is unreadable after the other was removed");
		CHECK(memcmp(buf, "HELLO", 5) == 0);
		ntfs_inode_put(b);
		b = NULL;
	}
	ntfs_inode_put(a);
	a = NULL;
	vol_down(&v);
	fsck_clean("hard link create + one unlink");

	/* The count and the data must come back off disk, not out of the cache. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_hard_links: remount failed\n");
		failures++; checks++;
		unlink(scratch);
		return;
	}
	CHECK(ntfs_lookup(v.root, "two.txt", &b) == 0);
	if (b) {
		CHECK(ntfs_getattr(b, &ab) == 0);
		CHECK_MSG(ab.nlink == 1, "nlink off disk is %u, expected 1", ab.nlink);
		CHECK_MSG(ab.inode_no == ino, "inode number changed across a remount");
		memset(buf, 0, sizeof(buf));
		CHECK(ntfs_read(b, buf, 5, 0) == 5);
		CHECK(memcmp(buf, "HELLO", 5) == 0);
		ntfs_inode_put(b);
		b = NULL;
	}
	/* Last name: now the file really goes. */
	CHECK(ntfs_unlink(v.root, "two.txt") == 0);
	CHECK(ntfs_lookup(v.root, "two.txt", &b) == -ENOENT);
out:
	if (a) ntfs_inode_put(a);
	vol_down(&v);
	/* The MFT record must be free and nothing must still point at it. */
	fsck_clean("hard link last unlink");
	unlink(scratch);
	printf("test_hard_links\n");
}

/* ---- 2. what ntfs_link refuses -------------------------------------- */

/*
 * A hard link to a directory makes the index a cycle: no fsck can untangle it
 * afterwards, so the refusal is the safety property, not an inconvenience.
 */
static void test_hard_link_refusals(void)
{
	struct vol v;
	ntfs_inode_t *d = NULL, *f = NULL, *l = NULL;
	char buf[16];
	size_t n;

	if (copy_fixture("linkrefuse") != 0) {
		fprintf(stderr, "SKIP test_hard_link_refusals: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_hard_link_refusals: mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_mkdir(v.root, "dir1", 0755, &d) == 0);
	CHECK(ntfs_create(v.root, "file1", 0100644, &f) == 0);
	if (!d || !f) goto out;

	CHECK_MSG(ntfs_link(d, v.root, "dir2") == -EPERM,
		  "a hard link to a directory was not refused");
	CHECK(ntfs_lookup(v.root, "dir2", &l) == -ENOENT);

	CHECK_MSG(ntfs_link(f, v.root, "file1") == -EEXIST,
		  "linking over an existing name was not refused");
	/* The target of the link must be a directory. */
	CHECK(ntfs_link(f, f, "x") == -ENOTDIR);
	/* Empty and path-shaped names are not single components. */
	CHECK(ntfs_link(f, v.root, "") == -EINVAL);
	CHECK(ntfs_link(f, v.root, "a/b") == -EINVAL);
	CHECK(ntfs_link(f, v.root, ".") == -EINVAL);

	/* And the two remove calls do not substitute for each other. */
	CHECK(ntfs_rmdir(v.root, "file1") == -ENOTDIR);
	CHECK(ntfs_unlink(v.root, "dir1") == -EISDIR);

	/* readlink only answers for symlinks. */
	n = 0;
	CHECK(ntfs_readlink(f, buf, sizeof(buf), &n) == -EINVAL);

	/* Nothing above may have changed the link count. */
	{
		struct ntfs_attr at;
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG(at.nlink == 1, "a refused link still bumped nlink to %u", at.nlink);
	}
out:
	if (d) ntfs_inode_put(d);
	if (f) ntfs_inode_put(f);
	vol_down(&v);
	fsck_clean("refused links");
	unlink(scratch);
	printf("test_hard_link_refusals\n");
}

/* ---- 3. many links, up to the cap ----------------------------------- */

/* Extra names the cap allows on top of the one the file was created with. */
#define MANY_LINKS (NTFS_LINK_MAX - 1)

/*
 * NTFS_LINK_MAX is Windows' limit, not an on-disk one: link_count is a __le16
 * and the FILE_NAME attributes spill into extents, so the structure holds
 * 65535, and upstream Linux fs/ntfs enforces nothing at all. Microsoft
 * documents 1023 links creatable with CreateHardLink on top of the name the
 * file was created with, so 1024 names in total, and Windows fails past it. A
 * volume this driver writes has to stay usable on Windows, so the port
 * enforces the same number and returns -EMLINK.
 *
 * (The project previously carried a bare "1023" in the FSKit pathconf block
 * and nothing enforced it anywhere. 1023 is what Microsoft says can be
 * *added*; the count a file carries, and what pathconf reports, is 1024.)
 *
 * This is also the only case that forces the FILE_NAME attributes out of the
 * base MFT record and into extents via $ATTRIBUTE_LIST, which is exactly where
 * a link count and the real number of names drift apart. Hence the fsck.
 */
static void test_many_links(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL, *l = NULL;
	struct ntfs_attr at;
	char nm[32];
	uint64_t ino = 0;
	int i, made = 0, err;

	if (copy_fixture("manylinks") != 0) {
		fprintf(stderr, "SKIP test_many_links: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_many_links: mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_create(v.root, "many.bin", 0100644, &f) == 0);
	if (!f) goto out;
	CHECK(ntfs_write(f, "payload", 7, 0) == 7);
	ino = ntfs_inode_number(f);

	for (i = 0; i < MANY_LINKS; i++) {
		snprintf(nm, sizeof(nm), "ln%04d", i);
		err = ntfs_link(f, v.root, nm);
		if (err) {
			fprintf(stderr, "  link #%d (%s) failed: %d\n", i + 2, nm, err);
			break;
		}
		made++;
	}
	CHECK_MSG(made == MANY_LINKS,
		  "only %d of %d extra links were created; the cap bites early",
		  made, MANY_LINKS);
	CHECK(ntfs_getattr(f, &at) == 0);
	CHECK_MSG(at.nlink == (uint32_t)made + 1,
		  "nlink is %u after %d extra links, expected %d",
		  at.nlink, made, made + 1);
	CHECK_MSG(at.nlink == NTFS_LINK_MAX,
		  "the file should now be sitting exactly on the cap: nlink %u, cap %d",
		  at.nlink, NTFS_LINK_MAX);

	/*
	 * The name after the cap is refused, and refused without a trace: the
	 * count must not move and the name must not appear in the directory.
	 * A half-done link here is the leak this whole group exists to catch.
	 */
	CHECK_MSG(ntfs_link(f, v.root, "one-too-many") == -EMLINK,
		  "the %dth name was not refused with -EMLINK", NTFS_LINK_MAX + 1);
	CHECK(ntfs_getattr(f, &at) == 0);
	CHECK_MSG(at.nlink == NTFS_LINK_MAX,
		  "the refused link still moved nlink to %u", at.nlink);
	CHECK(ntfs_lookup(v.root, "one-too-many", &l) == -ENOENT);

	/*
	 * A file sitting on the cap must still be renameable. rename() adds the
	 * new name before dropping the old one, so a cap checked inside
	 * __ntfs_link() would refuse this even though the number of names does
	 * not change. Rename one of the links and put it back.
	 */
	CHECK_MSG(ntfs_rename(v.root, "ln0000", v.root, "renamed") == 0,
		  "renaming a name of a file at the cap was refused");
	CHECK(ntfs_getattr(f, &at) == 0);
	CHECK_MSG(at.nlink == NTFS_LINK_MAX,
		  "rename at the cap changed nlink to %u", at.nlink);
	CHECK(ntfs_rename(v.root, "renamed", v.root, "ln0000") == 0);

	ntfs_inode_put(f);
	f = NULL;
	vol_down(&v);
	fsck_clean("hard links up to the cap");

	/* The count must be right off disk too. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_many_links: remount failed\n");
		failures++; checks++;
		unlink(scratch);
		return;
	}
	CHECK(ntfs_lookup(v.root, "ln0000", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG(at.nlink == (uint32_t)made + 1,
			  "nlink off disk is %u, expected %d", at.nlink, made + 1);
		CHECK(at.inode_no == ino);
		ntfs_inode_put(l);
		l = NULL;
	}

	/* Take them all off again. The count must come back down to 1, not to
	 * some remainder: a residue here is a record that will never be freed. */
	for (i = 0; i < made; i++) {
		snprintf(nm, sizeof(nm), "ln%04d", i);
		if (ntfs_unlink(v.root, nm) != 0) {
			CHECK_MSG(0, "unlink of %s failed", nm);
			break;
		}
	}
	CHECK(ntfs_lookup(v.root, "many.bin", &f) == 0);
	if (f) {
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG(at.nlink == 1, "nlink after removing every extra name is %u, expected 1",
			  at.nlink);
	}
out:
	if (f) ntfs_inode_put(f);
	vol_down(&v);
	fsck_clean("every extra link removed again");
	unlink(scratch);
	printf("test_many_links (%d extra links, cap %d)\n", made, NTFS_LINK_MAX);
}

/* ---- 4. symlinks ---------------------------------------------------- */

static void check_target(ntfs_inode_t *l, const char *want, const char *what)
{
	char buf[2048];
	size_t n = 0;
	int err;

	err = ntfs_readlink(l, buf, sizeof(buf), &n);
	checks++;
	if (err) {
		failures++;
		fprintf(stderr, "FAIL readlink(%s): %d\n", what, err);
		return;
	}
	checks++;
	if (n != strlen(want) || memcmp(buf, want, n) != 0) {
		failures++;
		fprintf(stderr, "FAIL readlink(%s): got '%.*s' (%zu bytes), expected '%s'\n",
			what, (int)n, buf, n, want);
	}
}

/*
 * Symlinks are written as WSL reparse points (IO_REPARSE_TAG_LX_SYMLINK,
 * core/ntfs/reparse.c). The target string in the reparse attribute is the only
 * record of where the link points, and nothing else on the volume can be used
 * to reconstruct it, so a readlink that truncates or mangles it destroys the
 * link with no other symptom.
 */

/* The reparse tag actually on disk for @name in the root, or 0. Read from the
 * image, not through the driver, so it tests what was written rather than what
 * the driver believes it wrote. */
static uint32_t disk_reparse_tag(const char *name)
{
	const char *info = getenv("NTFS_NTFSINFO");
	char cmd[PATH_MAX + 300], line[256];
	uint32_t tag = 0;
	FILE *p;

	if (!info || !*info || access(info, X_OK) != 0)
		return 0;
	snprintf(cmd, sizeof(cmd),
		 "%s -F /%s -v %s 2>/dev/null | grep -A40 'REPARSE_POINT (0xc0)' | "
		 "grep -m1 'Reparse tag:' | grep -oE '0x[0-9a-fA-F]+'",
		 info, name, scratch);
	p = popen(cmd, "r");
	if (!p)
		return 0;
	if (fgets(line, sizeof(line), p))
		tag = (uint32_t)strtoul(line, NULL, 16);
	pclose(p);
	return tag;
}

/*
 * Which reparse tag a symlink gets, and that it survives a remount either way.
 *
 * Finding 20. Upstream writes only IO_REPARSE_TAG_LX_SYMLINK, which Windows
 * refuses to follow and Linux ntfs3 cannot read. IO_REPARSE_TAG_SYMLINK is
 * followed by every reader there is, so it is the default whenever the target
 * can be expressed in it. Targets Windows cannot name -- : * ? " < > | -- and a
 * literal backslash, which the native form cannot tell from a separator, keep
 * the WSL tag. That is the per-link rule Microsoft's own DrvFs applies. The
 * wsl_symlinks mount flag forces the old behaviour for every link.
 *
 * Two things this pins that the first version of the writer got wrong or
 * nearly wrong: a literal backslash must NOT go native (it came back as '/'),
 * and getattr must report the target length after a remount for BOTH tags,
 * because ni->target used to be filled only for the WSL tag and native links
 * stat()ed at 0 bytes.
 */
/*
 * Windows directory symlinks and junctions must read as links, resolve to the
 * right place, and delete without touching their target.
 *
 * Inherited defect: upstream decided the inode type by MFT_RECORD_IS_DIRECTORY
 * before looking at the reparse point, so a mklink /D or mklink /J -- a
 * directory record WITH a reparse point -- loaded as an empty folder. That is
 * every junction on a Windows system disk. ntfs3, ntfs-3g and WSL present them
 * as symlinks; ntfsplus fixed the same bug in June 2026.
 *
 * Nothing on macOS can create one, so the fixture is built here: directories
 * made through our own driver, then tools/mkfixtures/patch_reparse.py rewrites
 * each record into the exact bytes Windows leaves. The cases cover both tags,
 * a relative and an absolute target, a mount-volume GUID, a junction one level
 * deep (the "../" prefix must count depth), and a cross-volume one.
 *
 * Two things this pins that the first version got wrong: the WSL $LXMOD EA
 * had already put S_IFDIR in i_mode, and OR-ing S_IFLNK on top produced a type
 * that was neither; and readlink must report the length on -ERANGE.
 */
/*
 * A symlink to an existing directory is written as a directory record --
 * Windows' <SYMLINKD> -- and everything else as a file record.
 *
 * Windows has two kinds of symlink and demands the choice at creation; POSIX
 * has one. A file-type link to a directory is followed on Windows but lists as
 * <SYMLINK> and cannot be `cd`ed through. So, as WSL's DrvFs does, the target
 * is resolved at symlink(2) time and a directory record is written when it is
 * an existing directory here, reached by a relative path that crosses no other
 * link. The read side must present that record as a link, and deleting it must
 * remove the link and nothing else.
 *
 * The record type is read from the image, not through the driver, because the
 * driver presents both kinds identically and could hide a wrong choice.
 */
static void test_symlink_to_directory_is_a_directory_record(void)
{
	static const struct { const char *dir, *name, *target; bool want_dir; } cases[] = {
		{ NULL,  "to-dir",     "realdir",    true  },	/* existing dir */
		{ "sub", "to-dir-up",  "../realdir", true  },	/* via .. */
		{ NULL,  "to-file",    "afile.txt",  false },	/* a file */
		{ NULL,  "to-missing", "nothere",    false },	/* dangling */
		{ NULL,  "to-dir-abs", "/realdir",   false },	/* absolute: refused */
		{ NULL,  "via-link",   "to-dir/",    false },	/* crosses a link */
	};
	const size_t N = sizeof(cases) / sizeof(cases[0]);
	const char *info = getenv("NTFS_NTFSINFO");
	struct vol v;
	ntfs_inode_t *x = NULL, *sub = NULL, *l = NULL;
	size_t i;

	printf("test_symlink_to_directory_is_a_directory_record\n");
	if (copy_fixture("dirlink") != 0) { fprintf(stderr, "SKIP: no fixture\n"); return; }
	if (vol_up(&v, 022, 022, 501, 20)) { unlink(scratch); return; }

	CHECK(ntfs_mkdir(v.root, "realdir", 0755, &x) == 0);
	if (x) { ntfs_inode_t *f; if (ntfs_create(x, "inside.txt", 0100644, &f) == 0) ntfs_inode_put(f); ntfs_inode_put(x); x = NULL; }
	CHECK(ntfs_mkdir(v.root, "sub", 0755, &sub) == 0);
	CHECK(ntfs_create(v.root, "afile.txt", 0100644, &x) == 0);
	if (x) { ntfs_inode_put(x); x = NULL; }
	for (i = 0; i < N; i++) {
		ntfs_inode_t *d = cases[i].dir ? sub : v.root;

		CHECK_MSG(ntfs_symlink(d, cases[i].name, cases[i].target, &l) == 0, "symlink(%s)", cases[i].name);
		if (l) { ntfs_inode_put(l); l = NULL; }
	}
	if (sub) { ntfs_inode_put(sub); sub = NULL; }
	vol_down(&v);

	/* The record type, from the image. */
	if (info && *info && access(info, X_OK) == 0) {
		for (i = 0; i < N; i++) {
			char cmd[PATH_MAX + 300], line[256];
			FILE *p;
			bool is_dir = false, seen = false;

			snprintf(cmd, sizeof(cmd), "%s -F /%s%s%s %s 2>/dev/null | grep -m1 'Flags:'",
				 info, cases[i].dir ? cases[i].dir : "", cases[i].dir ? "/" : "",
				 cases[i].name, scratch);
			p = popen(cmd, "r");
			if (p && fgets(line, sizeof(line), p)) { seen = true; is_dir = strstr(line, "DIRECTORY") != NULL; }
			if (p) pclose(p);
			if (!seen) { fprintf(stderr, "SKIP record type(%s): ntfsinfo gave nothing\n", cases[i].name); continue; }
			CHECK_MSG(is_dir == cases[i].want_dir,
				  "%s -> '%s': written as a %s record, expected %s",
				  cases[i].name, cases[i].target, is_dir ? "DIRECTORY" : "FILE",
				  cases[i].want_dir ? "DIRECTORY" : "FILE");
		}
	}

	/* Read back after remount: all links, right targets, right sizes. */
	if (vol_up(&v, 022, 022, 501, 20)) { failures++; checks++; unlink(scratch); return; }
	for (i = 0; i < N; i++) {
		struct ntfs_attr at;
		char buf[128];
		size_t n = 0;
		ntfs_inode_t *d = v.root;

		if (cases[i].dir) { CHECK(ntfs_lookup(v.root, cases[i].dir, &sub) == 0); d = sub; }
		CHECK_MSG(ntfs_lookup(d, cases[i].name, &l) == 0, "lookup(%s)", cases[i].name);
		if (l) {
			CHECK(ntfs_getattr(l, &at) == 0);
			CHECK_MSG((at.mode & S_IFMT) == S_IFLNK, "%s: not a link after remount (mode %o)", cases[i].name, at.mode);
			CHECK(ntfs_readlink(l, buf, sizeof(buf), &n) == 0);
			CHECK_MSG(n == strlen(cases[i].target) && !memcmp(buf, cases[i].target, n),
				  "%s: readlink '%.*s', expected '%s'", cases[i].name, (int)n, buf, cases[i].target);
			CHECK(at.size == (int64_t)n);
			ntfs_inode_put(l); l = NULL;
		}
		if (sub) { ntfs_inode_put(sub); sub = NULL; }
	}
	/* Deleting the directory-record link removes the link, never the target. */
	CHECK(ntfs_rmdir(v.root, "to-dir") == -ENOTDIR);
	CHECK(ntfs_unlink(v.root, "to-dir") == 0);
	CHECK_MSG(ntfs_lookup(v.root, "realdir", &x) == 0, "the target must survive");
	if (x) { ntfs_inode_t *f; CHECK_MSG(ntfs_lookup(x, "inside.txt", &f) == 0, "the target's contents must survive"); if (f) ntfs_inode_put(f); ntfs_inode_put(x); x = NULL; }
	vol_down(&v);
	fsck_clean("symlink to directory");
	unlink(scratch);
}

static void test_windows_dir_links(void)
{
	static const struct {
		const char *path, *kind, *target, *print, *expect;
		int depth;			/* directories between link and root */
	} cases[] = {
		{ "jdir",      "junction",    "\\??\\C:\\target", "C:\\target", "target",  0 },
		{ "sdir",      "symlink-abs", "\\??\\C:\\target", "C:\\target", "target",  0 },
		{ "rdir",      "symlink-rel", "target",           "target",     "target",  0 },
		{ "vdir",      "volume",      "\\??\\Volume{3f0a1c2e-5b6d-4e7f-8a9b-0c1d2e3f4a5b}\\", "",
		  "/??/Volume{3f0a1c2e-5b6d-4e7f-8a9b-0c1d2e3f4a5b}/", 0 },
		{ "sub/updir", "junction",    "\\??\\C:\\sub",    "C:\\sub",    "../sub",  1 },
		{ "fdir",      "junction",    "\\??\\D:\\other",  "D:\\other",  "other",   0 },
	};
	const size_t N = sizeof(cases) / sizeof(cases[0]);
	const char *py = getenv("NTFS_PATCH_REPARSE");
	struct vol v;
	ntfs_inode_t *d = NULL, *sub = NULL, *t = NULL, *f = NULL, *l = NULL;
	char cmd[PATH_MAX * 2 + 256];
	size_t i;
	int rc;

	printf("test_windows_dir_links\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_windows_dir_links: NTFS_PATCH_REPARSE not set\n");
		return;
	}
	if (copy_fixture("winlinks") != 0) {
		fprintf(stderr, "SKIP test_windows_dir_links: no fixture\n");
		return;
	}

	/* Phase 1: plain directories, plus a real target with a file in it. */
	if (vol_up(&v, 022, 022, 501, 20)) { unlink(scratch); return; }
	CHECK(ntfs_mkdir(v.root, "target", 0755, &t) == 0);
	if (t) {
		CHECK(ntfs_create(t, "hello.txt", 0100644, &f) == 0);
		if (f) { CHECK(ntfs_write(f, "hi\n", 3, 0) == 3); ntfs_inode_put(f); f = NULL; }
		ntfs_inode_put(t); t = NULL;
	}
	CHECK(ntfs_mkdir(v.root, "sub", 0755, &sub) == 0);
	for (i = 0; i < N; i++) {
		const char *slash = strchr(cases[i].path, '/');

		if (slash) {
			CHECK(ntfs_mkdir(sub, slash + 1, 0755, &d) == 0);
		} else {
			CHECK(ntfs_mkdir(v.root, cases[i].path, 0755, &d) == 0);
		}
		if (d) { ntfs_inode_put(d); d = NULL; }
	}
	if (sub) { ntfs_inode_put(sub); sub = NULL; }
	vol_down(&v);

	/* Phase 2: turn each directory into what Windows would have left. The
	 * MFT number comes from ntfsinfo so the test does not depend on
	 * allocation order. */
	for (i = 0; i < N; i++) {
		const char *info = getenv("NTFS_NTFSINFO");
		char line[64];
		FILE *p;
		long mftno = -1;

		if (!info) break;
		snprintf(cmd, sizeof(cmd),
			 "%s -F /%s %s 2>/dev/null | grep -m1 'Dumping Inode' | grep -oE '[0-9]+' | head -1",
			 info, cases[i].path, scratch);
		p = popen(cmd, "r");
		if (p && fgets(line, sizeof(line), p)) mftno = strtol(line, NULL, 10);
		if (p) pclose(p);
		CHECK_MSG(mftno > 0, "could not find the MFT number of %s", cases[i].path);
		if (mftno <= 0) continue;
		snprintf(cmd, sizeof(cmd), "python3 %s %s %ld %s '%s' '%s' >/dev/null 2>&1",
			 py, scratch, mftno, cases[i].kind, cases[i].target, cases[i].print);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_reparse.py failed for %s (rc %d)", cases[i].path, rc);
	}

	/* Phase 3: read them back. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_windows_dir_links: remount failed\n");
		failures++; checks++; unlink(scratch); return;
	}
	for (i = 0; i < N; i++) {
		struct ntfs_attr at;
		char buf[256];
		size_t n = 0;
		ntfs_inode_t *dir = v.root;
		const char *name = cases[i].path, *slash = strchr(name, '/');

		if (slash) { CHECK(ntfs_lookup(v.root, "sub", &sub) == 0); dir = sub; name = slash + 1; }
		CHECK_MSG(ntfs_lookup(dir, name, &l) == 0, "lookup(%s)", cases[i].path);
		if (l) {
			CHECK(ntfs_getattr(l, &at) == 0);
			CHECK_MSG((at.mode & S_IFMT) == S_IFLNK,
				  "%s (%s): mode %o is not S_IFLNK -- a Windows directory link "
				  "read as something else", cases[i].path, cases[i].kind, at.mode);
			CHECK_MSG(ntfs_readlink(l, buf, sizeof(buf), &n) == 0, "readlink(%s)", cases[i].path);
			CHECK_MSG(n == strlen(cases[i].expect) && !memcmp(buf, cases[i].expect, n),
				  "%s: readlink '%.*s', expected '%s'", cases[i].path, (int)n, buf, cases[i].expect);
			CHECK_MSG(at.size == (int64_t)n, "%s: size %lld != readlink length %zu",
				  cases[i].path, (long long)at.size, n);
			ntfs_inode_put(l); l = NULL;
		}
		if (sub) { ntfs_inode_put(sub); sub = NULL; }
	}

	/* Phase 4: the sharp edge. Removing a junction removes the junction. */
	CHECK_MSG(ntfs_rmdir(v.root, "jdir") == -ENOTDIR, "rmdir on a junction must be ENOTDIR");
	CHECK_MSG(ntfs_unlink(v.root, "jdir") == 0, "unlink on a junction must remove it");
	CHECK(ntfs_lookup(v.root, "jdir", &l) == -ENOENT);
	CHECK_MSG(ntfs_lookup(v.root, "target", &t) == 0, "the junction's TARGET must survive");
	if (t) {
		CHECK_MSG(ntfs_lookup(t, "hello.txt", &f) == 0, "the target's contents must survive");
		if (f) { ntfs_inode_put(f); f = NULL; }
		ntfs_inode_put(t); t = NULL;
	}
	/* and a directory record must not be hard-linkable, however it presents */
	if (ntfs_lookup(v.root, "sdir", &l) == 0 && l) {
		CHECK_MSG(ntfs_link(l, v.root, "sdir-hl") == -EPERM,
			  "hard-linking a directory-record symlink must be refused");
		ntfs_inode_put(l); l = NULL;
	}
	vol_down(&v);
	fsck_clean("windows directory links");
	unlink(scratch);
}

/*
 * Round 168: the -EPERM check for hard-linking a directory record must
 * hold in the session that created the link, not only after a remount.
 * NInoDirRecord was set only on the inode-read path, so a directory
 * symlink made in this session presented as S_IFLNK with the flag clear
 * and ntfs_vfs_link() let the link through (probe_r168: link returned 0,
 * the second name resolved, nlink 2). After a remount the read path set
 * the flag and the same link was refused — the two paths disagreed.
 * Both entry points are pinned: the inode ntfs_symlink() returns, and a
 * fresh in-session lookup (same cached inode). A file-record symlink must
 * still link: the refusal keys on the record, not on being a link.
 */
static void test_hard_link_dir_symlink_in_session(void)
{
	struct vol v;
	ntfs_inode_t *d = NULL, *f = NULL, *l = NULL, *hl = NULL;
	struct ntfs_attr at;

	printf("test_hard_link_dir_symlink_in_session\n");
	if (copy_fixture("dirlink-in-session") != 0) {
		fprintf(stderr, "SKIP test_hard_link_dir_symlink_in_session: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_hard_link_dir_symlink_in_session: mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_mkdir(v.root, "realdir", 0755, &d) == 0);
	if (d) { ntfs_inode_put(d); d = NULL; }
	CHECK(ntfs_create(v.root, "afile.txt", 0100644, &f) == 0);
	if (f) { ntfs_inode_put(f); f = NULL; }

	/* Directory-record symlink, via the inode symlink() returns. */
	CHECK(ntfs_symlink(v.root, "to-dir", "realdir", &l) == 0);
	if (l) {
		CHECK_MSG(ntfs_link(l, v.root, "to-dir-hl") == -EPERM,
			  "in-session hard link to a directory-record symlink was not refused");
		CHECK(ntfs_lookup(v.root, "to-dir-hl", &hl) == -ENOENT);
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG(at.nlink == 1, "a refused link still bumped nlink to %u", at.nlink);
		ntfs_inode_put(l);
		l = NULL;
	}
	/* Same, via a fresh in-session lookup (the cached inode). */
	CHECK(ntfs_lookup(v.root, "to-dir", &l) == 0);
	if (l) {
		CHECK_MSG(ntfs_link(l, v.root, "to-dir-hl2") == -EPERM,
			  "in-session hard link via lookup to a directory-record symlink was not refused");
		CHECK(ntfs_lookup(v.root, "to-dir-hl2", &hl) == -ENOENT);
		ntfs_inode_put(l);
		l = NULL;
	}
	/* File-record symlink: still linkable, or the fix over-refuses. */
	CHECK(ntfs_symlink(v.root, "to-file", "afile.txt", &l) == 0);
	if (l) {
		CHECK_MSG(ntfs_link(l, v.root, "to-file-hl") == 0,
			  "hard link to a file-record symlink was refused");
		CHECK(ntfs_lookup(v.root, "to-file-hl", &hl) == 0);
		if (hl) {
			CHECK(ntfs_getattr(hl, &at) == 0);
			CHECK_MSG(at.nlink == 2, "file-record link nlink %u, want 2", at.nlink);
			ntfs_inode_put(hl);
			hl = NULL;
		}
		CHECK(ntfs_unlink(v.root, "to-file-hl") == 0);
		ntfs_inode_put(l);
		l = NULL;
	}
	vol_down(&v);
	fsck_clean("in-session directory-symlink link refusal");
	unlink(scratch);
}

/*
 * Upstream 115446b06fb7: native_symlink mount option (raw|rel).
 *
 * The port always translated absolute Windows targets volume-relative
 * (the "../" prefix in link_target), with no raw mode. Under
 * native_symlink=raw the decoded target is returned verbatim; under rel
 * (the default) it is translated as before. The discriminating case is
 * a junction one level deep: rel reads "../sub", raw reads "sub". A
 * relative symlink is unaffected in both modes.
 *
 * PORT: the default is rel, not upstream's raw (see
 * NTFS_MOUNT_NATIVE_SYMLINK_RAW in core/include/ntfscore.h) — the
 * bind-mount rationale for raw does not apply to the FSKit
 * whole-volume mount model, and raw-by-default would silently change
 * every absolute link's readlink result on volumes already mounted.
 * The fixture is the winlinks one, patched the same way as
 * test_windows_dir_links, but only the one junction is needed here.
 */
static void test_native_symlink_option(void)
{
	static const struct { const char *path, *rel, *raw; } cases[] = {
		{ "sub/updir", "../sub", "sub" },	/* absolute junction, depth 1 */
		{ "rdir",      "target", "target" },	/* relative symlink: unchanged */
	};
	const size_t N = sizeof(cases) / sizeof(cases[0]);
	const char *py = getenv("NTFS_PATCH_REPARSE");
	const char *info = getenv("NTFS_NTFSINFO");
	struct vol v;
	ntfs_inode_t *sub = NULL, *d = NULL, *t = NULL, *l = NULL;
	char cmd[PATH_MAX * 2 + 256];
	int pass;
	long mftno = -1;
	FILE *p;
	int rc;

	printf("test_native_symlink_option\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_native_symlink_option: NTFS_PATCH_REPARSE not set\n");
		return;
	}
	if (!info || !*info || access(info, X_OK) != 0) {
		fprintf(stderr, "SKIP test_native_symlink_option: NTFS_NTFSINFO not set\n");
		return;
	}
	if (copy_fixture("winlinks") != 0) {
		fprintf(stderr, "SKIP test_native_symlink_option: no fixture\n");
		return;
	}

	/* Phase 1: the directories, plus a relative link through the driver. */
	if (vol_up(&v, 022, 022, 501, 20)) { unlink(scratch); return; }
	CHECK(ntfs_mkdir(v.root, "target", 0755, &t) == 0);
	if (t) { ntfs_inode_put(t); t = NULL; }
	CHECK(ntfs_mkdir(v.root, "sub", 0755, &sub) == 0);
	CHECK(ntfs_mkdir(sub, "updir", 0755, &d) == 0);
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (sub) { ntfs_inode_put(sub); sub = NULL; }
	CHECK(ntfs_symlink(v.root, "rdir", "target", &l) == 0);
	if (l) { ntfs_inode_put(l); l = NULL; }
	vol_down(&v);

	/* Phase 2: turn sub/updir into what Windows would have left. */
	snprintf(cmd, sizeof(cmd),
		 "%s -F /sub/updir %s 2>/dev/null | grep -m1 'Dumping Inode' | grep -oE '[0-9]+' | head -1",
		 info, scratch);
	p = popen(cmd, "r");
	if (p && fgets(cmd, sizeof(cmd), p)) mftno = strtol(cmd, NULL, 10);
	if (p) pclose(p);
	if (mftno <= 0) {
		fprintf(stderr, "SKIP test_native_symlink_option: no MFT number for sub/updir\n");
		unlink(scratch);
		return;
	}
	snprintf(cmd, sizeof(cmd), "python3 %s %s %ld junction '\\??\\C:\\sub' 'C:\\sub' >/dev/null 2>&1",
		 py, scratch, mftno);
	rc = system(cmd);
	CHECK_MSG(rc == 0, "patch_reparse.py failed for sub/updir (rc %d)", rc);
	if (rc != 0) { unlink(scratch); return; }

	/* Phase 3: same image, two mounts — default (rel), then raw. */
	for (pass = 0; pass < 2; pass++) {
		uint32_t flags = pass ? NTFS_MOUNT_NATIVE_SYMLINK_RAW : 0;
		size_t i;

		if (vol_up_flags(&v, flags, 022, 022, 501, 20)) {
			fprintf(stderr, "FAIL test_native_symlink_option: mount failed (pass %d)\n", pass);
			failures++; checks++; unlink(scratch); return;
		}
		for (i = 0; i < N; i++) {
			struct ntfs_attr at;
			char buf[256];
			size_t n = 0;
			const char *want = pass ? cases[i].raw : cases[i].rel;
			ntfs_inode_t *dir = v.root;
			const char *name = cases[i].path, *slash = strchr(name, '/');

			if (slash) { CHECK(ntfs_lookup(v.root, "sub", &sub) == 0); dir = sub; name = slash + 1; }
			CHECK_MSG(ntfs_lookup(dir, name, &l) == 0, "lookup(%s) pass %d", cases[i].path, pass);
			if (l) {
				CHECK(ntfs_getattr(l, &at) == 0);
				CHECK_MSG((at.mode & S_IFMT) == S_IFLNK,
					  "%s pass %d: mode %o is not S_IFLNK", cases[i].path, pass, at.mode);
				CHECK_MSG(ntfs_readlink(l, buf, sizeof(buf), &n) == 0, "readlink(%s) pass %d", cases[i].path, pass);
				CHECK_MSG(n == strlen(want) && !memcmp(buf, want, n),
					  "%s pass %d (%s): readlink '%.*s', expected '%s'",
					  cases[i].path, pass, pass ? "raw" : "rel", (int)n, buf, want);
				CHECK_MSG(at.size == (int64_t)n, "%s pass %d: size %lld != readlink length %zu",
					  cases[i].path, pass, (long long)at.size, n);
				ntfs_inode_put(l); l = NULL;
			}
			if (sub) { ntfs_inode_put(sub); sub = NULL; }
		}
		vol_down(&v);
	}
	fsck_clean("native symlink option");
	unlink(scratch);
}

/*
 * ntfs-3g Interix symlinks (docs/GAPS.md §2.1).
 *
 * Stock ntfs-3g -- the most deployed third-party NTFS driver -- writes its
 * symlinks as plain files with FILE_ATTR_SYSTEM whose $DATA is the 8-byte
 * magic "IntxLNK\1" followed by the target in UTF-16LE, no NUL terminator.
 * Until this fix they read here as regular files with binary contents. The
 * format was verified against ntfs-3g 2026.7.7 source (libntfs/dir.c
 * ntfs_create_symlink, src/ntfs-3g.c ntfs_fuse_readlink) and against a link
 * created by libntfs-3g itself (tools/mkfixtures/mkintx.c): SI/FN
 * attributes SYSTEM ARCHIVE (0x24), $DATA "IntxLNK\1" + UTF-16LE target.
 *
 * No FUSE exists on this VM, so the fixture is built the way the Windows
 * directory links are: files are created through our own driver with the
 * right $DATA bytes, then tools/mkfixtures/patch_interix.py flips the
 * SYSTEM bit in $STANDARD_INFORMATION, $FILE_NAME and the parent's index
 * entry -- the three places ntfs-3g sets it.
 *
 * Cases: relative and absolute targets, a non-ASCII target (UTF-16
 * conversion), a 3000-character target (forces $DATA non-resident, so the
 * bounded read is exercised past the resident case), and three negative
 * controls -- SYSTEM without the magic, magic without SYSTEM, and the
 * magic alone (an empty target is not a link: ntfs-3g's readlink rejects
 * it with -EINVAL). A link is also unlinked to show only the link goes.
 */
static size_t intx_ascii(const char *target, uint8_t *buf, size_t cap)
{
	static const uint8_t magic[8] = { 'I', 'n', 't', 'x', 'L', 'N', 'K', 1 };
	size_t n = strlen(target), i;

	if (8 + 2 * n > cap)
		return 0;
	memcpy(buf, magic, 8);
	for (i = 0; i < n; i++) {
		buf[8 + 2 * i] = (uint8_t)target[i];
		buf[8 + 2 * i + 1] = 0;
	}
	return 8 + 2 * n;
}

static size_t intx_units(const uint16_t *units, size_t nunits,
			 uint8_t *buf, size_t cap)
{
	static const uint8_t magic[8] = { 'I', 'n', 't', 'x', 'L', 'N', 'K', 1 };
	size_t i;

	if (8 + 2 * nunits > cap)
		return 0;
	memcpy(buf, magic, 8);
	for (i = 0; i < nunits; i++) {
		buf[8 + 2 * i] = (uint8_t)(units[i] & 0xff);
		buf[8 + 2 * i + 1] = (uint8_t)(units[i] >> 8);
	}
	return 8 + 2 * nunits;
}

static int write_plain(ntfs_inode_t *dir, const char *name,
		       const void *data, size_t len)
{
	ntfs_inode_t *f = NULL;
	int rc = ntfs_create(dir, name, 0100644, &f);

	if (rc)
		return rc;
	if (len) {
		ssize_t w = ntfs_write(f, data, len, 0);

		if (w != (ssize_t)len)
			rc = -EIO;
	}
	ntfs_inode_put(f);
	return rc;
}

struct dt_entry {
	char name[64];
	int type;
};
static struct dt_entry dt_list[32];
static int dt_n;

static int collect_type_cb(const struct ntfs_dirent *e, void *ctx)
{
	(void)ctx;
	if (dt_n < 32 && e->name_len < sizeof(dt_list[0].name)) {
		memcpy(dt_list[dt_n].name, e->name, e->name_len);
		dt_list[dt_n].name[e->name_len] = 0;
		dt_list[dt_n].type = e->type;
		dt_n++;
	}
	return 0;
}

static int dt_type_of(const char *name)
{
	int i;

	for (i = 0; i < dt_n; i++)
		if (!strcmp(dt_list[i].name, name))
			return dt_list[i].type;
	return -1;
}

/* ---- $SD security descriptor -> Unix mode (§2.2 ACL wiring) ---------- */

/* §2.2 ACL test hook (ea.c): remove $LXMOD from a file. Declared here
 * rather than including ea.h, whose internal headers collide with
 * ntfscore.h (same reason as ntfs_xattr_handlers above). */
int ntfs_ea_remove_lxmod_vfs(struct inode *vi);

/* MFT number of a path, via ntfsinfo (same idiom as
 * test_windows_dir_links). */
static long sdmode_mftno(const char *path)
{
	const char *info = getenv("NTFS_NTFSINFO");
	char cmd[PATH_MAX * 2 + 256];
	char line[64];
	FILE *p;
	long mftno = -1;

	if (!info)
		return -1;
	snprintf(cmd, sizeof(cmd),
		 "%s -F /%s %s 2>/dev/null | grep -m1 'Dumping Inode' | grep -oE '[0-9]+' | head -1",
		 info, path, scratch);
	p = popen(cmd, "r");
	if (p && fgets(line, sizeof(line), p)) mftno = strtol(line, NULL, 10);
	if (p) pclose(p);
	return mftno;
}

/*
 * The driver creates $SI as version 1.2 (48 bytes), which has no
 * security_id slot, and writes $LXMOD on every create -- so a
 * driver-created file can never carry an SD, and even a patched one
 * would still read back its $LXMOD mode. tools/mkfixtures/
 * patch_sdmode.py grows $SI to version 3 (72 bytes) and sets the id,
 * the way Windows would on first touch; the hook above strips $LXMOD
 * first, leaving the state Windows leaves: an SD and no $LXMOD. The
 * image's $SDS holds ids 256 (Administrators read-only) and 257
 * (Administrators read+write) -- see test_sd_lookup in test_mount.c
 * for the hand-derived expectations. A file patched to 256 must read
 * back as 0440, a directory patched to 257 as 0660, and an unpatched
 * control file must stay on the mount masks (0755 with fmask 022).
 * With the inode-load hook removed, the patched entries read back
 * as 0755; with mode_of() still on masks, same.
 */
static void test_sdmode_wiring(void)
{
	const char *py = getenv("NTFS_PATCH_SDMODE");
	struct vol v;
	ntfs_inode_t *d = NULL, *f = NULL, *c = NULL, *l = NULL;
	struct ntfs_attr at;
	char cmd[PATH_MAX * 2 + 256];
	long mftno;
	int rc;

	printf("test_sdmode_wiring\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_sdmode_wiring: NTFS_PATCH_SDMODE not set\n");
		return;
	}
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_sdmode_wiring: no fixture\n");
		return;
	}

	/* Phase 1: create a file and a directory with the driver. Create
	 * stores $LXMOD (0644 here), so strip it: without the strip the
	 * $LXMOD mode would mask the SD entirely. */
	if (vol_up(&v, 022, 022, 501, 20)) { unlink(scratch); return; }
	CHECK(ntfs_mkdir(v.root, "sdir", 0755, &d) == 0);
	CHECK(ntfs_create(v.root, "sfile.txt", 0100644, &f) == 0);
	CHECK(ntfs_create(v.root, "cfile.txt", 0100644, &c) == 0);
	if (f) {
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0644,
			  "sfile pre-strip mode %o, expected 0644 ($LXMOD)",
			  at.mode & 07777);
		CHECK(ntfs_ea_remove_lxmod_vfs((struct inode *)f) == 0);
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0755,
			  "sfile post-strip mode %o, expected 0755 (masks)",
			  at.mode & 07777);
		ntfs_inode_put(f); f = NULL;
	}
	if (d) {
		CHECK(ntfs_ea_remove_lxmod_vfs((struct inode *)d) == 0);
		CHECK(ntfs_getattr(d, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0755,
			  "sdir post-strip mode %o, expected 0755 (masks)",
			  at.mode & 07777);
		ntfs_inode_put(d); d = NULL;
	}
	if (c) {
		CHECK(ntfs_ea_remove_lxmod_vfs((struct inode *)c) == 0);
		ntfs_inode_put(c); c = NULL;
	}
	vol_down(&v);

	/* Phase 2: give the file security_id 256 and the directory 257,
	 * the way Windows would on first touch. */
	mftno = sdmode_mftno("sfile.txt");
	CHECK_MSG(mftno > 0, "could not find the MFT number of sfile.txt");
	if (mftno > 0) {
		snprintf(cmd, sizeof(cmd), "python3 %s %s %ld 256 >/dev/null 2>&1",
			 py, scratch, mftno);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_sdmode.py failed for sfile.txt (rc %d)", rc);
	}
	mftno = sdmode_mftno("sdir");
	CHECK_MSG(mftno > 0, "could not find the MFT number of sdir");
	if (mftno > 0) {
		snprintf(cmd, sizeof(cmd), "python3 %s %s %ld 257 >/dev/null 2>&1",
			 py, scratch, mftno);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_sdmode.py failed for sdir (rc %d)", rc);
	}

	/* Phase 3: remount and read the modes back. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_sdmode_wiring: remount failed\n");
		failures++; checks++; unlink(scratch); return;
	}
	CHECK(ntfs_lookup(v.root, "sfile.txt", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & S_IFMT) == S_IFREG,
			  "sfile type %o is not S_IFREG", at.mode & S_IFMT);
		CHECK_MSG((at.mode & 07777) == 0440,
			  "sfile mode %o, expected 0440", at.mode & 07777);
		ntfs_inode_put(l); l = NULL;
	}
	CHECK(ntfs_lookup(v.root, "sdir", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & S_IFMT) == S_IFDIR,
			  "sdir type %o is not S_IFDIR", at.mode & S_IFMT);
		CHECK_MSG((at.mode & 07777) == 0660,
			  "sdir mode %o, expected 0660", at.mode & 07777);
		ntfs_inode_put(l); l = NULL;
	}
	CHECK(ntfs_lookup(v.root, "cfile.txt", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0755,
			  "cfile mode %o, expected 0755 (unpatched control)",
			  at.mode & 07777);
		ntfs_inode_put(l); l = NULL;
	}
	vol_down(&v);
	/* The patched $SI (v3, 72 bytes) is standard Windows layout; the
	 * volume must still be clean for ntfsck. */
	fsck_clean("sdmode wiring");
	unlink(scratch);
}

/* §2.2 ACL test hook (security.c): the SD for a security_id, mapped
 * to Unix mode bits. Declared here rather than including security.h:
 * core/ntfs is NOT on this target's include path (see the time.h
 * note above). Used to pin the id the allocation minted. NOTE: this
 * takes the core struct ntfs_volume *, NOT the ntfs_volume_t handle
 * ntfs_mount() returns -- callers must unwrap the handle first
 * (((struct ntfs_volume_handle_test *)v.vol)->vol); passing the
 * handle reads garbage (a dangling-looking vol pointer, -ENODEV or
 * a segfault in ntfs_sd_mode). */
int ntfs_sd_mode(struct ntfs_volume *vol, u32 security_id, bool is_dir,
		 unsigned int *mode_out);

/*
 * The §2.2 write path's $Secure allocation (docs/ACL-DESIGN.md
 * §3.2). A file patched to security_id 256 (SD mode 0440) is
 * chmodded to 0600: the driver must rewrite the SD, allocate it in
 * $SDS as a new id (max 257 + 1 = 258), update $SDH/$SII, and point
 * the file's $SI at the new id. Stripping $LXMOD and remounting
 * forces mode_of() to read the new SD: the mode must come back 0600
 * — with the $LXMOD strip, a missing allocation reads back 0440
 * (the old SD), and a clobbered security_id reads back 0755 (the
 * masks). A second file sharing the original SD chmodded to the
 * same mode must dedup to the same new id (no id 259). A
 * driver-created file with no security_id chmods $LXMOD-only and
 * must mint nothing (no id 259 either). The $SDH/$SII entry images
 * the driver built are validated by ntfsck (fsck_clean below), which
 * checks $Secure index consistency; the $SDS entry itself is pinned
 * by the ntfs_sd_mode(258) checks.
 */
static void test_sd_alloc(void)
{
	const char *py = getenv("NTFS_PATCH_SDMODE");
	struct vol v;
	ntfs_inode_t *f = NULL, *f2 = NULL, *c = NULL, *l = NULL;
	struct ntfs_attr at, set;
	char cmd[PATH_MAX * 2 + 256];
	long mftno;
	unsigned int mode;
	int rc, err;

	printf("test_sd_alloc\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_sd_alloc: NTFS_PATCH_SDMODE not set\n");
		return;
	}
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_sd_alloc: no fixture\n");
		return;
	}

	/* Phase 1: create three files with the driver, strip $LXMOD. */
	if (vol_up(&v, 022, 022, 501, 20)) { unlink(scratch); return; }
	CHECK(ntfs_create(v.root, "sfile.txt", 0100644, &f) == 0);
	CHECK(ntfs_create(v.root, "sfile2.txt", 0100644, &f2) == 0);
	CHECK(ntfs_create(v.root, "cfile.txt", 0100644, &c) == 0);
	if (f) {
		CHECK(ntfs_ea_remove_lxmod_vfs((struct inode *)f) == 0);
		ntfs_inode_put(f); f = NULL;
	}
	if (f2) {
		CHECK(ntfs_ea_remove_lxmod_vfs((struct inode *)f2) == 0);
		ntfs_inode_put(f2); f2 = NULL;
	}
	if (c) {
		CHECK(ntfs_ea_remove_lxmod_vfs((struct inode *)c) == 0);
		ntfs_inode_put(c); c = NULL;
	}
	vol_down(&v);

	/* Phase 2: give sfile and sfile2 security_id 256 (the same SD,
	 * the way Windows shares one SD between files). cfile stays
	 * unpatched: no SD, the fail-open case. */
	mftno = sdmode_mftno("sfile.txt");
	CHECK_MSG(mftno > 0, "could not find the MFT number of sfile.txt");
	if (mftno > 0) {
		snprintf(cmd, sizeof(cmd), "python3 %s %s %ld 256 >/dev/null 2>&1",
			 py, scratch, mftno);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_sdmode.py failed for sfile.txt (rc %d)", rc);
	}
	mftno = sdmode_mftno("sfile2.txt");
	CHECK_MSG(mftno > 0, "could not find the MFT number of sfile2.txt");
	if (mftno > 0) {
		snprintf(cmd, sizeof(cmd), "python3 %s %s %ld 256 >/dev/null 2>&1",
			 py, scratch, mftno);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_sdmode.py failed for sfile2.txt (rc %d)", rc);
	}

	/* Phase 3: remount; both read 0440 from the SD. Chmod sfile
	 * to 0600 (reads 0600 via $LXMOD), strip $LXMOD, unmount. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_sd_alloc: remount failed\n");
		failures++; checks++; unlink(scratch); return;
	}
	CHECK(ntfs_lookup(v.root, "sfile.txt", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0440,
			  "sfile mode %o, expected 0440 (SD 256)", at.mode & 07777);
		memset(&set, 0, sizeof(set));
		set.mode = 0100600;
		CHECK(ntfs_setattr(l, &set, NTFS_SETATTR_MODE) == 0);
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0600,
			  "sfile after chmod mode %o, expected 0600 ($LXMOD)",
			  at.mode & 07777);
		CHECK(ntfs_ea_remove_lxmod_vfs((struct inode *)l) == 0);
		ntfs_inode_put(l); l = NULL;
	}
	vol_down(&v);

	/* Phase 4: remount; sfile must read 0600 from its new SD. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_sd_alloc: remount failed\n");
		failures++; checks++; unlink(scratch); return;
	}
	CHECK(ntfs_lookup(v.root, "sfile.txt", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0600,
			  "sfile mode %o, expected 0600 (new SD)", at.mode & 07777);
		ntfs_inode_put(l); l = NULL;
	}
	/* The new SD is id 258 (max 257 + 1) and parses to 0600. */
	err = ntfs_sd_mode(((struct ntfs_volume_handle_test *)v.vol)->vol,
			   258, false, &mode);
	CHECK_MSG(err == 0 && mode == 0600,
		  "id 258: err %d mode %o, expected 0600", err, mode);
	err = ntfs_sd_mode(((struct ntfs_volume_handle_test *)v.vol)->vol,
			   259, false, &mode);
	CHECK_MSG(err == -ENODATA,
		  "id 259: err %d, expected -ENODATA (no entry yet)", err);
	/* Dedup: chmod sfile2 (same original SD) to 0600 too. */
	CHECK(ntfs_lookup(v.root, "sfile2.txt", &l) == 0);
	if (l) {
		memset(&set, 0, sizeof(set));
		set.mode = 0100600;
		CHECK(ntfs_setattr(l, &set, NTFS_SETATTR_MODE) == 0);
		CHECK(ntfs_ea_remove_lxmod_vfs((struct inode *)l) == 0);
		ntfs_inode_put(l); l = NULL;
	}
	/* Fail-open control: chmod cfile (no SD); must succeed
	 * $LXMOD-only and mint nothing. */
	CHECK(ntfs_lookup(v.root, "cfile.txt", &l) == 0);
	if (l) {
		memset(&set, 0, sizeof(set));
		set.mode = 0100600;
		CHECK(ntfs_setattr(l, &set, NTFS_SETATTR_MODE) == 0);
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0600,
			  "cfile mode %o, expected 0600 ($LXMOD)", at.mode & 07777);
		ntfs_inode_put(l); l = NULL;
	}
	vol_down(&v);

	/* Phase 5: remount; sfile2 must read 0600 from the SAME new SD
	 * (dedup: still no id 259), cfile still reads 0600 via $LXMOD. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_sd_alloc: remount failed\n");
		failures++; checks++; unlink(scratch); return;
	}
	CHECK(ntfs_lookup(v.root, "sfile2.txt", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0600,
			  "sfile2 mode %o, expected 0600 (deduped SD)", at.mode & 07777);
		ntfs_inode_put(l); l = NULL;
	}
	err = ntfs_sd_mode(((struct ntfs_volume_handle_test *)v.vol)->vol,
			   259, false, &mode);
	CHECK_MSG(err == -ENODATA,
		  "id 259 after dedup: err %d, expected -ENODATA", err);
	CHECK(ntfs_lookup(v.root, "cfile.txt", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0600,
			  "cfile mode %o, expected 0600 ($LXMOD)", at.mode & 07777);
		ntfs_inode_put(l); l = NULL;
	}
	vol_down(&v);
	/* The $SDS/$SDH/$SII bytes the driver wrote must be ntfsck-clean. */
	fsck_clean("sd alloc");
	unlink(scratch);
}

/* Raw $Secure state off the unmounted image (tools/mkfixtures/
 * read_sdstate.py), same shape as test_crash.c's helper: the $SDS
 * entry and $SII/$SDH entry data offsets for id 258, -1 where absent. */
struct sd_raw_258 {
	long si_id;
	long sds_258_off, sii_258_off, sdh_258_off;
};

static int read_sdstate_258(const char *image, long mftno,
			    struct sd_raw_258 *out)
{
	const char *script = getenv("NTFS_READ_SDSTATE");
	char cmd[PATH_MAX * 2 + 256];
	char line[128];
	FILE *p;

	memset(out, 0, sizeof(*out));
	out->si_id = -1;
	out->sds_258_off = out->sii_258_off = out->sdh_258_off = -1;
	if (!script || !*script)
		return -1;
	snprintf(cmd, sizeof(cmd), "python3 %s %s %ld 2>/dev/null",
		 script, image, mftno);
	p = popen(cmd, "r");
	if (!p)
		return -1;
	while (fgets(line, sizeof(line), p)) {
		char key[64];
		long v;

		if (sscanf(line, "%63[^=]=%ld", key, &v) != 2)
			continue;
		if (!strcmp(key, "si_id")) out->si_id = v;
		else if (!strcmp(key, "sds_258_off")) out->sds_258_off = v;
		else if (!strcmp(key, "sii_258_off")) out->sii_258_off = v;
		else if (!strcmp(key, "sdh_258_off")) out->sdh_258_off = v;
	}
	return pclose(p) == 0 ? 0 : -1;
}

/*
 * Upstream 5b76487f94da (fs/ntfs3): ntfs_insert_security() walks the
 * $Secure::$SDH index and reads e->sec_hdr.size for every entry, but
 * indx_find() only guarantees the NTFS_DE envelope -- a crafted $SDH
 * entry shorter than a full entry at the tail of an index buffer
 * makes the read run past the allocation (KASAN slab-out-of-bounds,
 * triggerable by unprivileged setxattr on a crafted image). The fork
 * has no ntfs_insert_security: its $SDH insert walks the index with
 * ntfs_ie_lookup(), which hands each entry's key to ntfs_collate()
 * -- 8 bytes for $SDH -- without checking the key fits inside the
 * entry. A crafted entry with length 16 and key_length 8 makes that
 * read run past the entry (and, at the tail of a full index block,
 * past the block). The fix validates the key fits in the entry
 * before collating, the same check ntfs_index_entry_inconsistent()
 * already applies to the key, enforced on the walk itself.
 *
 * Fixture patcher tools/mkfixtures/patch_short_sdh.py rewrites the
 * $SDH root to [short entry (length 16, key_length 8)][entry whose
 * data union is all 0xFF][END]: without the fix the lookup collates
 * the search key against 0xFFFFFFFF... and returns -ENOENT, so the
 * chmod succeeds, mints id 258 and lands its $SDH entry; with the
 * fix the lookup refuses the short entry with -ERANGE and the
 * allocation fails open -- the $SDS/$SII entries for 258 are written
 * (proving the alloc ran) but no $SDH entry, and the file keeps its
 * old SD, so after stripping $LXMOD it still reads 0440. The chmod
 * itself returns 0 either way (fail-open: the $LXMOD write above
 * already records the mode), so the assertions are the remounted
 * mode and the raw $SDH state, not the return value. No fsck_clean:
 * the image is deliberately corrupt. No forked child: the no-fix
 * behaviour is a clean wrong result, not a crash.
 */
static void test_sdh_short_entry(void)
{
	const char *py = getenv("NTFS_PATCH_SHORT_SDH");
	const char *pysd = getenv("NTFS_PATCH_SDMODE");
	struct vol v;
	ntfs_inode_t *f = NULL, *l = NULL;
	struct ntfs_attr at, set;
	struct sd_raw_258 raw;
	char cmd[PATH_MAX * 2 + 256];
	long mftno;
	int rc;

	printf("test_sdh_short_entry\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_sdh_short_entry: NTFS_PATCH_SHORT_SDH not set\n");
		return;
	}
	if (!pysd || !*pysd || access(pysd, R_OK) != 0) {
		fprintf(stderr, "SKIP test_sdh_short_entry: NTFS_PATCH_SDMODE not set\n");
		return;
	}
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_sdh_short_entry: no fixture\n");
		return;
	}

	/* Phase 1: create a file with the driver, strip $LXMOD. */
	if (vol_up(&v, 022, 022, 501, 20)) { unlink(scratch); return; }
	CHECK(ntfs_create(v.root, "sfile.txt", 0100644, &f) == 0);
	if (f) {
		CHECK(ntfs_ea_remove_lxmod_vfs((struct inode *)f) == 0);
		ntfs_inode_put(f); f = NULL;
	}
	vol_down(&v);

	/* Phase 2: give sfile security_id 256, then shorten the $SDH root. */
	mftno = sdmode_mftno("sfile.txt");
	CHECK_MSG(mftno > 0, "could not find the MFT number of sfile.txt");
	if (mftno > 0) {
		snprintf(cmd, sizeof(cmd), "python3 %s %s %ld 256 >/dev/null 2>&1",
			 pysd, scratch, mftno);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_sdmode.py failed for sfile.txt (rc %d)", rc);
	}
	snprintf(cmd, sizeof(cmd), "python3 %s %s >/dev/null 2>&1", py, scratch);
	rc = system(cmd);
	CHECK_MSG(rc == 0, "patch_short_sdh.py failed (rc %d)", rc);

	/* Phase 3: remount; sfile reads 0440 from SD 256. Chmod to 0600:
	 * returns 0 either way (fail-open), and the $LXMOD write lands
	 * 0600 live -- but the refused $SDH insert is a corrupt-index
	 * error (ntfs_error, same as the adjacent out-of-bounds check),
	 * so the volume remounts read-only (errors=remount-ro) and
	 * mode_of() strips the write bits from the read-back: 0400,
	 * not 0600. The on-disk $LXMOD is 0600; the 0400 is the
	 * read-only-mount view of it. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_sdh_short_entry: remount failed\n");
		failures++; checks++; unlink(scratch); return;
	}
	CHECK(ntfs_lookup(v.root, "sfile.txt", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0440,
			  "sfile mode %o, expected 0440 (SD 256)", at.mode & 07777);
		memset(&set, 0, sizeof(set));
		set.mode = 0100600;
		rc = ntfs_setattr(l, &set, NTFS_SETATTR_MODE);
		CHECK_MSG(rc == 0,
			  "chmod on short $SDH entry: rc %d, expected 0 (fail-open)", rc);
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0400,
			  "sfile after chmod mode %o, expected 0400 ($LXMOD 0600 with write bits stripped on the read-only volume)",
			  at.mode & 07777);
		ntfs_inode_put(l); l = NULL;
	}
	vol_down(&v);

	/* Phase 4: the volume was remounted read-only on the corrupt
	 * $SDH entry and left dirty, so a read-write remount is refused
	 * with -EROFS (needs chkdsk) -- the volume is protected, not
	 * silently usable. That is the expected outcome with the fix;
	 * without it the remount succeeds and the file reads 0600. */
	rc = vol_up(&v, 022, 022, 501, 20);
	CHECK_MSG(rc == -EROFS,
		  "remount rc %d, expected -EROFS (volume dirty after remount-ro)",
		  rc);

	/* Phase 5: raw bytes. The alloc ran and minted id 258 ($SDS and
	 * $SII entries exist either way); the $SDH entry for 258 must be
	 * absent -- the insert was refused. Without the fix it is present.
	 * Reuse the MFT number from Phase 2: the volume is dirty now,
	 * so ntfsinfo will not open it to look the number up again. */
	CHECK_MSG(mftno > 0, "could not find the MFT number of sfile.txt");
	if (mftno > 0) {
		rc = read_sdstate_258(scratch, mftno, &raw);
		CHECK_MSG(rc == 0, "read_sdstate.py failed (rc %d)", rc);
		if (rc == 0) {
			CHECK_MSG(raw.si_id == 256,
				  "si_id %ld, expected 256 (old SD kept)", raw.si_id);
			CHECK_MSG(raw.sds_258_off != -1,
				  "sds_258_off -1: the alloc never minted 258");
			/* $SII is deliberately NOT asserted: the insert ran
			 * in memory, but the corrupt-$SDH error remounted
			 * the volume read-only before the $Secure record
			 * flushed, so the $SII entry is lost on disk and
			 * the $SDS entry is orphaned -- a torn attempt,
			 * which dedup heals on retry (re-inserts the
			 * indexes). Only $SDH's absence is the fix's
			 * guarantee. */
			CHECK_MSG(raw.sdh_258_off == -1,
				  "sdh_258_off %ld: $SDH entry landed for 258",
				  raw.sdh_258_off);
		}
	}
	unlink(scratch);
}

static void test_interix_symlinks(void)
{
	static const uint16_t uni_units[] =
		{ 0x74, 0xe4, 0x72, 0x67, 0x65, 0x74, 0x2f, 0xfc }; /* tärget/ü */
	static const char *patch[] =
		{ "ilink", "ilink-abs", "ilink-uni", "ilink-long",
		  "plain-sys", "magic-only" };
	static struct {
		const char *name, *expect;
		int is_link;
	} cases[] = {
		{ "ilink",      "target",               1 },
		{ "ilink-abs",  "/target",              1 },
		{ "ilink-uni",  "t\xc3\xa4rget/\xc3\xbc", 1 },
		{ "ilink-long", NULL,                   1 },
		{ "plain-sys",  NULL,                   0 },
		{ "magic-nosys", NULL,                  0 },
		{ "magic-only", NULL,                   0 },
	};
	const char *py = getenv("NTFS_PATCH_INTERIX");
	struct vol v;
	uint8_t buf[8192];
	char long_target[3001];
	char cmd[PATH_MAX * 2 + 256];
	size_t i, n;
	int rc;

	printf("test_interix_symlinks\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_interix_symlinks: NTFS_PATCH_INTERIX not set\n");
		return;
	}
	if (copy_fixture("interix") != 0) {
		fprintf(stderr, "SKIP test_interix_symlinks: no fixture\n");
		return;
	}

	/* The long target: 2993 a's + "/target" = 3000 chars, so $DATA is
	 * 6008 bytes and cannot stay resident in a 1024-byte record. */
	memset(long_target, 'a', 2993);
	memcpy(long_target + 2993, "/target", 7);
	long_target[3000] = 0;
	cases[3].expect = long_target;

	/* Phase 1: a real target file, the links with IntxLNK $DATA, and
	 * the three negative controls. */
	if (vol_up(&v, 022, 022, 501, 20)) { unlink(scratch); return; }
	CHECK(write_plain(v.root, "target", "hello\n", 6) == 0);
	n = intx_ascii("target", buf, sizeof(buf));
	CHECK(n > 0 && write_plain(v.root, "ilink", buf, n) == 0);
	n = intx_ascii("/target", buf, sizeof(buf));
	CHECK(n > 0 && write_plain(v.root, "ilink-abs", buf, n) == 0);
	n = intx_units(uni_units, sizeof(uni_units) / sizeof(uni_units[0]),
		       buf, sizeof(buf));
	CHECK(n > 0 && write_plain(v.root, "ilink-uni", buf, n) == 0);
	n = intx_ascii(long_target, buf, sizeof(buf));
	CHECK(n > 0 && write_plain(v.root, "ilink-long", buf, n) == 0);
	CHECK(write_plain(v.root, "plain-sys", "hello\n", 6) == 0);
	n = intx_ascii("target", buf, sizeof(buf));
	CHECK(n > 0 && write_plain(v.root, "magic-nosys", buf, n) == 0);
	CHECK(write_plain(v.root, "magic-only",
			  (const uint8_t[]){ 'I','n','t','x','L','N','K', 1 }, 8) == 0);
	vol_down(&v);

	/* Phase 2: flip SYSTEM on every case except magic-nosys. The MFT
	 * number comes from ntfsinfo so the test does not depend on
	 * allocation order. */
	for (i = 0; i < sizeof(patch) / sizeof(patch[0]); i++) {
		const char *info = getenv("NTFS_NTFSINFO");
		char line[64];
		FILE *p;
		long mftno = -1;

		if (!info) break;
		snprintf(cmd, sizeof(cmd),
			 "%s -F /%s %s 2>/dev/null | grep -m1 'Dumping Inode' | grep -oE '[0-9]+' | head -1",
			 info, patch[i], scratch);
		p = popen(cmd, "r");
		if (p && fgets(line, sizeof(line), p)) mftno = strtol(line, NULL, 10);
		if (p) pclose(p);
		CHECK_MSG(mftno > 0, "could not find the MFT number of %s", patch[i]);
		if (mftno <= 0) continue;
		snprintf(cmd, sizeof(cmd), "python3 %s %s %ld >/dev/null 2>&1",
			 py, scratch, mftno);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_interix.py failed for %s (rc %d)", patch[i], rc);
	}

	/* Phase 3: read them back. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_interix_symlinks: remount failed\n");
		failures++; checks++; unlink(scratch); return;
	}
	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct ntfs_attr at;
		char rbuf[4096];
		ntfs_inode_t *l = NULL;
		size_t rn = 0;

		CHECK_MSG(ntfs_lookup(v.root, cases[i].name, &l) == 0,
			  "lookup(%s)", cases[i].name);
		if (!l) continue;
		CHECK(ntfs_getattr(l, &at) == 0);
		if (cases[i].is_link) {
			CHECK_MSG((at.mode & S_IFMT) == S_IFLNK,
				  "%s: mode %o is not S_IFLNK -- an ntfs-3g Interix "
				  "link read as something else", cases[i].name, at.mode);
			CHECK_MSG(ntfs_readlink(l, rbuf, sizeof(rbuf), &rn) == 0,
				  "readlink(%s)", cases[i].name);
			CHECK_MSG(rn == strlen(cases[i].expect) &&
				  !memcmp(rbuf, cases[i].expect, rn),
				  "%s: readlink '%.*s', expected '%s'", cases[i].name,
				  (int)rn, rbuf, cases[i].expect);
			CHECK_MSG(at.size == (int64_t)rn,
				  "%s: size %lld != readlink length %zu",
				  cases[i].name, (long long)at.size, rn);
		} else {
			CHECK_MSG((at.mode & S_IFMT) == S_IFREG,
				  "%s: mode %o is not S_IFREG -- a negative control "
				  "read as a link", cases[i].name, at.mode);
		}
		ntfs_inode_put(l); l = NULL;
	}

	/* The negative controls must still be readable as the plain files
	 * they are: SYSTEM without the magic keeps its bytes, and the magic
	 * without SYSTEM is inert data. */
	{
		ntfs_inode_t *f = NULL;
		char rbuf[64];
		ssize_t r;

		CHECK(ntfs_lookup(v.root, "plain-sys", &f) == 0);
		if (f) {
			r = ntfs_read(f, rbuf, 6, 0);
			CHECK_MSG(r == 6 && !memcmp(rbuf, "hello\n", 6),
				  "plain-sys content changed: %zd bytes", r);
			ntfs_inode_put(f); f = NULL;
		}
		CHECK(ntfs_lookup(v.root, "magic-nosys", &f) == 0);
		if (f) {
			r = ntfs_read(f, rbuf, 20, 0);
			CHECK_MSG(r == 20 && !memcmp(rbuf, "IntxLNK\1", 8),
				  "magic-nosys content changed: %zd bytes", r);
			ntfs_inode_put(f); f = NULL;
		}
	}

	/* readdir must agree with stat: links list as symlinks, the SYSTEM
	 * file without the magic as a file. */
	{
		uint64_t cookie = 0;
		bool eof = false;

		dt_n = 0;
		while (!eof && ntfs_readdir(v.root, &cookie, false,
					    collect_type_cb, NULL, &eof) == 0)
			;
		CHECK_MSG(dt_type_of("ilink") == NTFS_ITEM_SYMLINK,
			  "readdir: ilink type %d, not SYMLINK", dt_type_of("ilink"));
		CHECK_MSG(dt_type_of("ilink-long") == NTFS_ITEM_SYMLINK,
			  "readdir: ilink-long type %d, not SYMLINK", dt_type_of("ilink-long"));
		CHECK_MSG(dt_type_of("plain-sys") == NTFS_ITEM_FILE,
			  "readdir: plain-sys type %d, not FILE", dt_type_of("plain-sys"));
		CHECK_MSG(dt_type_of("magic-nosys") == NTFS_ITEM_FILE,
			  "readdir: magic-nosys type %d, not FILE", dt_type_of("magic-nosys"));
	}

	/* Phase 4: removing a link removes the link. */
	CHECK_MSG(ntfs_unlink(v.root, "ilink") == 0, "unlink on an Interix link must remove it");
	{
		ntfs_inode_t *gone = NULL;

		CHECK(ntfs_lookup(v.root, "ilink", &gone) == -ENOENT);
		if (gone) ntfs_inode_put(gone);
	}
	{
		ntfs_inode_t *t = NULL;

		CHECK_MSG(ntfs_lookup(v.root, "target", &t) == 0,
			  "the Interix link's TARGET must survive");
		if (t) ntfs_inode_put(t);
	}
	vol_down(&v);
	fsck_clean("ntfs-3g Interix symlinks");
	unlink(scratch);
}

/*
 * The two on-disk copies of a symlink's $FILE_NAME must agree on the reparse
 * tag.
 *
 * $FILE_NAME carries a four-byte union: packed EA size for an ordinary file,
 * the reparse tag for a reparse point. Upstream wrote the EA size into it
 * unconditionally, so the MFT-resident copy of every symlink claimed a tag of
 * 0x2d while the index copy, corrected later by the inode sync, held the real
 * one. chkdsk never complained, but after a Windows round trip on 2026-09-17
 * the symlinks on a test stick came back listing as zero-byte plain files: the
 * disagreement had been resolved in favour of the wrong copy. Windows reads the
 * tag from the directory index; anything that reconciles the two copies from
 * the MFT side destroys it.
 *
 * The MFT copy is read with ntfsinfo -- which prints exactly that field -- so
 * this checks the bytes, not the driver's opinion of them.
 */
static void test_symlink_filename_union_is_the_tag(void)
{
	const char *info = getenv("NTFS_NTFSINFO");
	struct vol v;
	ntfs_inode_t *l = NULL;
	char cmd[PATH_MAX + 200], line[256];
	FILE *p;
	unsigned long got = 0;

	printf("test_symlink_filename_union_is_the_tag\n");
	if (!info || !*info || access(info, X_OK) != 0) {
		fprintf(stderr, "SKIP test_symlink_filename_union_is_the_tag: NTFS_NTFSINFO not set\n");
		return;
	}
	if (copy_fixture("fnunion") != 0) { fprintf(stderr, "SKIP: no fixture\n"); return; }
	if (vol_up(&v, 022, 022, 501, 20)) { unlink(scratch); return; }
	CHECK(ntfs_symlink(v.root, "lnk", "t.txt", &l) == 0);
	if (l) { ntfs_inode_put(l); l = NULL; }
	vol_down(&v);

	snprintf(cmd, sizeof(cmd), "%s -F /lnk %s 2>/dev/null | grep -m1 'Reparse point tag' | grep -oE '0x[0-9a-fA-F]+'",
		 info, scratch);
	p = popen(cmd, "r");
	if (p && fgets(line, sizeof(line), p))
		got = strtoul(line, NULL, 16);
	if (p) pclose(p);
	CHECK_MSG(got == 0xA000000Cul,
		  "MFT-resident $FILE_NAME union reads 0x%08lx; must be the reparse tag 0xa000000c, "
		  "not the packed EA size (0x2d). The index copy is right; this one gets it "
		  "clobbered on a Windows round trip.", got);

	/*
	 * And no $EA on the link at all. [MS-FSA]: reparse points and extended
	 * attributes are mutually exclusive. chkdsk enforces that by rewriting
	 * the index entry's union to the EA form whenever $EA_INFORMATION is
	 * present, which turned every symlink on a test stick into a zero-byte
	 * file after a round trip (2026-09-18). ntfs3 skips EAs on symlinks for
	 * the same reason.
	 */
	snprintf(cmd, sizeof(cmd), "%s -F /lnk %s 2>/dev/null | grep -c 'EA_INFORMATION'", info, scratch);
	p = popen(cmd, "r");
	got = 99;
	if (p && fgets(line, sizeof(line), p))
		got = strtoul(line, NULL, 10);
	if (p) pclose(p);
	CHECK_MSG(got == 0,
		  "a symlink carries $EA_INFORMATION; chkdsk will rewrite its index entry as "
		  "an EA file and Windows will stop listing it as a link");
	unlink(scratch);
}

static void test_symlink_tag_choice(void)
{
	static const struct {
		const char *name, *target;
		uint32_t want_tag;		/* with default flags */
	} cases[] = {
		{ "n-rel",     "target.txt",       0xA000000Cu },	/* native */
		{ "n-deep",    "dir/sub/f.txt",    0xA000000Cu },
		{ "n-up",      "../sib/y.txt",     0xA000000Cu },
		{ "n-unixabs", "/usr/bin/foo",     0xA000000Cu },	/* ntfs3 convention */
		{ "n-utf8",    "caf\xc3\xa9/\xe6\x97\xa5.txt", 0xA000000Cu },
		{ "w-colon",   "a:b",              0xA000001Du },	/* WSL fallback */
		{ "w-star",    "x*y",              0xA000001Du },
		{ "w-quote",   "say\"hi\"",        0xA000001Du },
		{ "w-bslash",  "a\\b",             0xA000001Du },	/* the near miss */
	};
	const size_t N = sizeof(cases) / sizeof(cases[0]);
	int pass;

	printf("test_symlink_tag_choice\n");

	/* pass 0: default flags, per-link choice. pass 1: wsl_symlinks forced. */
	for (pass = 0; pass < 2; pass++) {
		uint32_t flags = pass ? NTFS_MOUNT_WSL_SYMLINKS : 0;
		struct vol v;
		ntfs_inode_t *l = NULL;
		size_t i;

		if (copy_fixture(pass ? "tagchoice-wsl" : "tagchoice") != 0) {
			fprintf(stderr, "SKIP test_symlink_tag_choice: no fixture\n");
			return;
		}
		if (vol_up_flags(&v, flags, 022, 022, 501, 20)) {
			fprintf(stderr, "SKIP test_symlink_tag_choice: mount failed\n");
			unlink(scratch);
			return;
		}
		for (i = 0; i < N; i++) {
			CHECK_MSG(ntfs_symlink(v.root, cases[i].name, cases[i].target, &l) == 0,
				  "symlink(%s) failed", cases[i].name);
			if (l) { ntfs_inode_put(l); l = NULL; }
		}
		vol_down(&v);

		/* What is on disk, read independently of the driver. */
		for (i = 0; i < N; i++) {
			uint32_t want = pass ? 0xA000001Du : cases[i].want_tag;
			uint32_t got = disk_reparse_tag(cases[i].name);

			if (!got) {
				fprintf(stderr, "SKIP tag(%s): ntfsinfo unavailable\n", cases[i].name);
				continue;
			}
			CHECK_MSG(got == want, "%s%s: on-disk tag 0x%08x, expected 0x%08x",
				  cases[i].name, pass ? " (wsl_symlinks)" : "", got, want);
		}

		/* Remount: a cached read proves nothing. Target and size must both
		 * survive, for both tags. */
		if (vol_up_flags(&v, flags, 022, 022, 501, 20)) {
			fprintf(stderr, "FAIL test_symlink_tag_choice: remount failed\n");
			failures++; checks++;
			unlink(scratch);
			return;
		}
		for (i = 0; i < N; i++) {
			struct ntfs_attr at;
			char buf[256];
			size_t n = 0;

			CHECK_MSG(ntfs_lookup(v.root, cases[i].name, &l) == 0,
				  "lookup(%s) after remount", cases[i].name);
			if (!l)
				continue;
			CHECK(ntfs_getattr(l, &at) == 0);
			CHECK_MSG((at.mode & S_IFMT) == S_IFLNK, "%s is not a symlink after remount",
				  cases[i].name);
			CHECK_MSG(ntfs_readlink(l, buf, sizeof(buf), &n) == 0, "readlink(%s)", cases[i].name);
			CHECK_MSG(n == strlen(cases[i].target) && !memcmp(buf, cases[i].target, n),
				  "readlink(%s): got '%.*s', expected '%s'", cases[i].name, (int)n, buf,
				  cases[i].target);
			CHECK_MSG(at.size == (int64_t)strlen(cases[i].target),
				  "%s: size %lld after remount, expected %zu (finding 20: native links "
				  "used to stat at 0)", cases[i].name, (long long)at.size,
				  strlen(cases[i].target));
			ntfs_inode_put(l); l = NULL;
		}
		vol_down(&v);
		fsck_clean("symlink tag choice");
		unlink(scratch);
	}
}

/*
 * Upstream 9692b1b4fc00: update_reparse_data() ignored set_reparse_index()'s
 * return value, so a symlink whose $R index insert failed -- here, because
 * the index already holds an entry for the file's (tag, file_id) key, which
 * ntfs_ie_add() refuses with -EEXIST -- still reported success, while no
 * reparse data existed on disk. Without the fix ntfs_symlink() returns 0
 * and the link exists with reparse data but no index entry; with it the
 * create fails with -EEXIST and __ntfs_create's err_out frees the MFT
 * record, so no half-created file is left behind.
 *
 * The stale entry cannot arise from the driver: the $R entry is removed
 * when the file goes away. tools/mkfixtures/patch_stale_reparse.py plants
 * it by hand for the record the symlink will take. Which record that is
 * is learned at runtime: the first file created on a fresh basic-4k.img
 * copy takes the record after the fixture's highest (294), and allocation
 * is strictly sequential, so a sacrificial file first, read back through
 * ntfs_inode_number(), tells the patcher the next record. The entry is
 * planted for the native tag: the target "target.txt" is windows-safe, so
 * the driver takes the native tag, not the WSL fallback.
 */
static void test_reparse_index_failure_propagates(void)
{
	const char *py = getenv("NTFS_PATCH_STALE_REPARSE");
	struct vol v;
	ntfs_inode_t *sac = NULL, *l = NULL, *f = NULL;
	char cmd[2048];
	uint64_t sac_no;
	int err, rc;

	printf("test_reparse_index_failure_propagates\n");

	if (copy_fixture("stale-reparse") != 0) {
		fprintf(stderr, "SKIP test_reparse_index_failure_propagates: no fixture\n");
		return;
	}
	if (!py || !*py) {
		fprintf(stderr, "SKIP test_reparse_index_failure_propagates: NTFS_PATCH_STALE_REPARSE not set\n");
		unlink(scratch);
		return;
	}

	/* Phase 1: learn the next record number from a sacrificial file. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_reparse_index_failure_propagates: mount failed\n");
		unlink(scratch);
		return;
	}
	err = ntfs_create(v.root, "sacrifice.txt", 0100644, &sac);
	CHECK_MSG(err == 0, "sacrificial create failed: %d", err);
	if (err) {
		vol_down(&v);
		unlink(scratch);
		return;
	}
	sac_no = ntfs_inode_number(sac);
	ntfs_inode_put(sac);
	sac = NULL;
	CHECK(ntfs_volume_sync(v.vol) == 0);
	vol_down(&v);

	/* Phase 2: plant the stale $R entry for the next record, then the
	 * symlink that would take it. */
	snprintf(cmd, sizeof(cmd), "python3 %s %s %llu 1 >/dev/null 2>&1",
		 py, scratch, (unsigned long long)(sac_no + 1));
	rc = system(cmd);
	CHECK_MSG(rc == 0, "patch_stale_reparse.py failed (rc %d)", rc);
	if (rc != 0) {
		unlink(scratch);
		return;
	}

	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_reparse_index_failure_propagates: remount failed\n");
		failures++;
		checks++;
		unlink(scratch);
		return;
	}
	err = ntfs_symlink(v.root, "dup.lnk", "target.txt", &l);
	CHECK_MSG(err == -EEXIST,
		  "symlink with a stale $R entry returned %d, expected -EEXIST (-17); "
		  "without upstream 9692b1b4fc00 the failure is swallowed and the create "
		  "reports success", err);
	if (l) {
		ntfs_inode_put(l);
		l = NULL;
	}

	/* No half-created file: the failed create frees its MFT record. */
	CHECK_MSG(ntfs_lookup(v.root, "dup.lnk", &f) != 0,
		  "the failed symlink create left a file behind");
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}

	vol_down(&v);
	fsck_clean("stale reparse index");
	unlink(scratch);
}

static void test_symlinks(void)
{
	struct vol v;
	ntfs_inode_t *l = NULL, *f = NULL;
	struct ntfs_attr at;
	char big[PATH_MAX + 8], buf[8];
	size_t n;

	if (copy_fixture("symlinks") != 0) {
		fprintf(stderr, "SKIP test_symlinks: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_symlinks: mount failed\n");
		unlink(scratch);
		return;
	}

	/* Absolute target. */
	CHECK(ntfs_symlink(v.root, "abs.lnk", "/etc/hosts", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK(at.type == NTFS_ITEM_SYMLINK);
		CHECK_MSG((at.mode & S_IFMT) == S_IFLNK, "mode %o is not S_IFLNK", at.mode);
		/* The reported size is the target length, which is what a
		 * caller sizing a readlink buffer relies on. */
		CHECK_MSG(at.size == strlen("/etc/hosts"),
			  "symlink size is %llu, expected the target length %zu",
			  (unsigned long long)at.size, strlen("/etc/hosts"));
		CHECK(at.nlink == 1);
		check_target(l, "/etc/hosts", "abs.lnk");
		ntfs_inode_put(l);
		l = NULL;
	}

	/* Relative target: must be stored verbatim, not resolved or rebased. */
	CHECK(ntfs_symlink(v.root, "rel.lnk", "../sib/y.txt", &l) == 0);
	if (l) { check_target(l, "../sib/y.txt", "rel.lnk"); ntfs_inode_put(l); l = NULL; }

	/* Dangling: nothing resolves the target at create time, and nothing
	 * should. A link to a name that does not exist yet is legal. */
	CHECK(ntfs_symlink(v.root, "dangle.lnk", "no/such/file", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK(at.type == NTFS_ITEM_SYMLINK);
		check_target(l, "no/such/file", "dangle.lnk");
		ntfs_inode_put(l);
		l = NULL;
	}

	/* Non-ASCII survives the UTF-8 -> UTF-16 -> UTF-8 round trip through
	 * the reparse attribute. */
	CHECK(ntfs_symlink(v.root, "utf8.lnk", "caf\xc3\xa9/\xe2\x98\x83.txt", &l) == 0);
	if (l) { check_target(l, "caf\xc3\xa9/\xe2\x98\x83.txt", "utf8.lnk"); ntfs_inode_put(l); l = NULL; }

	/*
	 * A backslash in a WSL target stays a backslash. ntfs_readlink only
	 * rewrites "\" to "/" (and strips "\??\" and a drive letter) on the
	 * OTHER path, for a Windows IO_REPARSE_TAG_SYMLINK written by Windows.
	 * Applying that rewrite here would corrupt a legitimate POSIX name.
	 */
	CHECK(ntfs_symlink(v.root, "bs.lnk", "a\\b", &l) == 0);
	if (l) { check_target(l, "a\\b", "bs.lnk"); ntfs_inode_put(l); l = NULL; }

	/* A symlink pointing at a real file is still a symlink: it is not
	 * followed, and its size is the target's length, not the file's. */
	CHECK(ntfs_create(v.root, "real.txt", 0100644, &f) == 0);
	if (f) { CHECK(ntfs_write(f, "DATA", 4, 0) == 4); ntfs_inode_put(f); f = NULL; }
	CHECK(ntfs_symlink(v.root, "to-real.lnk", "real.txt", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK(at.type == NTFS_ITEM_SYMLINK);
		CHECK_MSG(at.size == strlen("real.txt"),
			  "symlink to an existing file reports size %llu, "
			  "so it was followed", (unsigned long long)at.size);
		ntfs_inode_put(l);
		l = NULL;
	}

	/* Buffer handling. A short buffer must fail without writing a partial
	 * target, and must still report the length the caller needs. */
	CHECK(ntfs_lookup(v.root, "abs.lnk", &l) == 0);
	if (l) {
		n = 0;
		CHECK(ntfs_readlink(l, buf, sizeof(buf), &n) == -ERANGE);
		CHECK_MSG(n == strlen("/etc/hosts"),
			  "-ERANGE reported len_out %zu, so the caller cannot size a retry", n);
		/* buf == NULL is a size query. */
		n = 0;
		CHECK(ntfs_readlink(l, NULL, 0, &n) == 0);
		CHECK(n == strlen("/etc/hosts"));
		ntfs_inode_put(l);
		l = NULL;
	}

	/* Refusals. An empty target has nowhere to point; the length limit is
	 * PATH_MAX, checked in ntfs_symlink() before anything is written. */
	CHECK(ntfs_symlink(v.root, "empty.lnk", "", &l) == -EINVAL);
	memset(big, 'a', PATH_MAX - 1);
	big[PATH_MAX - 1] = 0;			/* PATH_MAX-1 bytes: the longest accepted */
	CHECK(ntfs_symlink(v.root, "max.lnk", big, &l) == 0);
	if (l) { CHECK(ntfs_getattr(l, &at) == 0);
		 CHECK(at.size == PATH_MAX - 1); ntfs_inode_put(l); l = NULL; }
	big[PATH_MAX - 1] = 'a';
	big[PATH_MAX] = 0;			/* one over */
	CHECK(ntfs_symlink(v.root, "toolong.lnk", big, &l) == -ENAMETOOLONG);
	CHECK(ntfs_lookup(v.root, "toolong.lnk", &l) == -ENOENT);
	CHECK(ntfs_symlink(v.root, "abs.lnk", "/x", &l) == -EEXIST);

	/*
	 * A symlink has no addressable data stream. The target lives in the
	 * reparse point and getattr reports the target length as the size, so a
	 * write to $DATA used to succeed and leave the two disagreeing: 14 bytes
	 * in the stream, size still 10, and the bytes survived a remount and
	 * ntfsck without anything ever reading them again. POSIX has no
	 * write-to-a-symlink operation -- the layer above resolves the link and
	 * writes the target -- so every door to that stream is refused here.
	 * Not EISDIR and not EPERM: EINVAL, which is what Linux gives for an
	 * operation the file type does not have.
	 */
	CHECK(ntfs_lookup(v.root, "abs.lnk", &l) == 0);
	if (l) {
		uint64_t was;

		CHECK(ntfs_getattr(l, &at) == 0);
		was = at.size;
		CHECK_MSG(ntfs_write(l, "CLOBBER", 7, 0) == -EINVAL,
			  "writing a symlink's $DATA was not refused");
		CHECK_MSG(ntfs_read(l, buf, sizeof(buf), 0) == -EINVAL,
			  "reading a symlink's $DATA was not refused");
		CHECK_MSG(ntfs_truncate(l, 3) == -EINVAL,
			  "truncating a symlink was not refused");
		CHECK_MSG(ntfs_fallocate(l, 0, 4096, false) == -EINVAL,
			  "fallocate on a symlink was not refused");
		/* Refused means nothing moved: the size the caller sees and the
		 * target itself are both still what they were. */
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG(at.size == was, "a refused write still changed size to %llu",
			  (unsigned long long)at.size);
		check_target(l, "/etc/hosts", "abs.lnk after refused writes");
		/* Mode and times stay settable: only the size is refused. */
		at.mode = 0100600;
		CHECK_MSG(ntfs_setattr(l, &at, NTFS_SETATTR_MODE) == 0,
			  "setting the mode of a symlink was refused too");
		CHECK_MSG(ntfs_setattr(l, &at, NTFS_SETATTR_SIZE) == -EINVAL,
			  "NTFS_SETATTR_SIZE on a symlink was not refused");
		ntfs_inode_put(l);
		l = NULL;
	}

	vol_down(&v);
	fsck_clean("symlink creation");

	/*
	 * Remount. On the way in the target comes from ntfs_make_symlink()
	 * decoding the reparse attribute, a completely different path from the
	 * in-memory ni->target used above, so this is the one that proves the
	 * link is on the disk rather than in the cache.
	 */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_symlinks: remount failed\n");
		failures++; checks++;
		unlink(scratch);
		return;
	}
	{
		static const struct { const char *name, *target; } want[] = {
			{ "abs.lnk",     "/etc/hosts" },
			{ "rel.lnk",     "../sib/y.txt" },
			{ "dangle.lnk",  "no/such/file" },
			{ "utf8.lnk",    "caf\xc3\xa9/\xe2\x98\x83.txt" },
			{ "bs.lnk",      "a\\b" },
			{ "to-real.lnk", "real.txt" },
		};
		for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
			if (ntfs_lookup(v.root, want[i].name, &l) != 0) {
				CHECK_MSG(0, "%s is gone after a remount", want[i].name);
				continue;
			}
			CHECK(ntfs_getattr(l, &at) == 0);
			CHECK_MSG(at.type == NTFS_ITEM_SYMLINK,
				  "%s came back as item type %d, not a symlink",
				  want[i].name, at.type);
			CHECK_MSG(at.reparse_tag != 0, "%s has no reparse tag", want[i].name);
			check_target(l, want[i].target, want[i].name);
			ntfs_inode_put(l);
			l = NULL;
		}
		/* The long one too: its target does not fit the base MFT record
		 * comfortably, which is where a truncation would show. */
		if (ntfs_lookup(v.root, "max.lnk", &l) == 0) {
			n = 0;
			CHECK(ntfs_readlink(l, NULL, 0, &n) == 0);
			CHECK_MSG(n == PATH_MAX - 1,
				  "the %d-byte target came back as %zu bytes", PATH_MAX - 1, n);
			ntfs_inode_put(l);
			l = NULL;
		} else {
			CHECK_MSG(0, "max.lnk is gone after a remount");
		}
	}

	/* Deletion: a symlink goes away with ntfs_unlink, and taking it away
	 * must not take its target with it. */
	CHECK(ntfs_unlink(v.root, "to-real.lnk") == 0);
	CHECK(ntfs_lookup(v.root, "to-real.lnk", &l) == -ENOENT);
	CHECK_MSG(ntfs_lookup(v.root, "real.txt", &f) == 0,
		  "deleting a symlink deleted what it pointed at");
	if (f) { ntfs_inode_put(f); f = NULL; }
	CHECK(ntfs_unlink(v.root, "dangle.lnk") == 0);
	CHECK(ntfs_lookup(v.root, "dangle.lnk", &l) == -ENOENT);
	/* rmdir must not accept one. */
	CHECK(ntfs_rmdir(v.root, "abs.lnk") == -ENOTDIR);

	vol_down(&v);
	/* A reparse point has an entry in $Extend/$Reparse as well as its
	 * attribute; ntfs_delete removes it, and ntfsck is what notices if it
	 * did not. */
	fsck_clean("symlink deletion");
	unlink(scratch);
	printf("test_symlinks\n");
}

/* ---- 4b. WSL special files ------------------------------------------ */

/*
 * Upstream 523307b8516f: a WSL special file (fifo, socket, device)
 * is a reparse point whose $STANDARD_INFORMATION must carry
 * FILE_ATTRIBUTE_RECALL_ON_OPEN (0x00040000, core/ntfs/layout.h:913)
 * — valid_reparse_data() requires it for these tags
 * (core/ntfs/reparse.c:127). __ntfs_create() set it on ni->flags,
 * but the reload `ni->flags = fn->file_attributes` dropped it: the
 * $FILE_NAME copy had been overwritten with FILE_ATTR_SYSTEM, so the
 * on-disk file_attributes came out 0x00000404 instead of
 * 0x00040404, and after a remount the reparse point was rejected —
 * the fifo came back as a regular file — while fsck reported
 * "$REPARSE_POINT data is corrupted".
 *
 * The discriminating check is the remount: the mode must still be
 * S_IFIFO / S_IFSOCK with the RECALL_ON_OPEN bit on disk, not
 * S_IFREG. Note the socket's mode check alone cannot discriminate:
 * S_IFSOCK (0140000) already contains the S_IFREG bit (0100000),
 * so the load path's `vi->i_mode |= S_IFREG` fallback leaves it
 * looking like a socket even when the reparse validation failed —
 * the socket is discriminated by its file_attributes check instead
 * (0x4 without the fix, 0x40004 with it). The fifo's mode check
 * does discriminate: S_IFIFO | S_IFREG is the invalid 0110644,
 * which is what the negative control produced. That OR-instead-of-
 * assign fallback is a pre-existing load-path quirk (a genuinely
 * corrupt reparse point loads with two type bits set); out of scope
 * for this port, noted here so it is not re-discovered.
 */
static void test_wsl_special_file_survives_remount(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL;
	struct ntfs_attr at;

	if (copy_fixture("symlinks") != 0) {
		fprintf(stderr, "SKIP test_wsl_special_file_survives_remount: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_wsl_special_file_survives_remount: mount failed\n");
		unlink(scratch);
		return;
	}

	CHECK(ntfs_mknod(v.root, "pipe", 0010644, &f) == 0);
	if (f) {
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG((at.mode & S_IFMT) == S_IFIFO,
			  "fifo mode %o is not S_IFIFO", at.mode);
		CHECK_MSG(at.file_attributes & 0x00040000,
			  "fifo file_attributes %#x lack RECALL_ON_OPEN",
			  at.file_attributes);
		CHECK_MSG(at.reparse_tag != 0, "fifo has no reparse tag");
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_mknod(v.root, "sock", 0140644, &f) == 0);
	if (f) {
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG((at.mode & S_IFMT) == S_IFSOCK,
			  "socket mode %o is not S_IFSOCK", at.mode);
		CHECK_MSG(at.file_attributes & 0x00040000,
			  "socket file_attributes %#x lack RECALL_ON_OPEN",
			  at.file_attributes);
		CHECK_MSG(at.reparse_tag != 0, "socket has no reparse tag");
		ntfs_inode_put(f);
		f = NULL;
	}

	vol_down(&v);
	fsck_clean("WSL special files");

	/* Remount: the mode comes from ntfs_make_symlink() decoding the
	 * reparse attribute, so this proves the flag is on the disk
	 * rather than in the cache. Without the fix the flag is gone,
	 * valid_reparse_data() rejects the point, and both files come
	 * back S_IFREG. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_wsl_special_file_survives_remount: remount failed\n");
		failures++; checks++;
		unlink(scratch);
		return;
	}
	CHECK(ntfs_lookup(v.root, "pipe", &f) == 0);
	if (f) {
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG((at.mode & S_IFMT) == S_IFIFO,
			  "fifo came back as mode %o after a remount, not S_IFIFO",
			  at.mode);
		CHECK_MSG(at.file_attributes & 0x00040000,
			  "fifo file_attributes %#x lack RECALL_ON_OPEN after a remount",
			  at.file_attributes);
		CHECK_MSG(at.reparse_tag != 0, "fifo has no reparse tag after a remount");
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_lookup(v.root, "sock", &f) == 0);
	if (f) {
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG((at.mode & S_IFMT) == S_IFSOCK,
			  "socket came back as mode %o after a remount, not S_IFSOCK",
			  at.mode);
		CHECK_MSG(at.file_attributes & 0x00040000,
			  "socket file_attributes %#x lack RECALL_ON_OPEN after a remount",
			  at.file_attributes);
		CHECK_MSG(at.reparse_tag != 0, "socket has no reparse tag after a remount");
		ntfs_inode_put(f);
		f = NULL;
	}

	vol_down(&v);
	fsck_clean("WSL special files after remount");
	unlink(scratch);
	printf("test_wsl_special_file_survives_remount\n");
}

/* ---- 5. timestamps -------------------------------------------------- */

/*
 * The conversion on its own, at values that can be checked by hand. An error
 * in the epoch constant or the 100 ns scale moves every file on the volume,
 * and both mistakes produce dates that still look like dates.
 */
static void test_time_conversion(void)
{
	static const struct {
		const char *what;
		int64_t sec;
		int32_t nsec;
		uint64_t ntfs;		/* 100 ns ticks since 1601-01-01 */
	} known[] = {
		/* The NTFS epoch itself. */
		{ "1601-01-01T00:00:00Z", -11644473600LL, 0, 0ULL },
		/* One tick. This is the resolution: 100 ns. */
		{ "1601-01-01T00:00:00.0000001Z", -11644473600LL, 100, 1ULL },
		/* The Unix epoch, i.e. the offset constant itself:
		 * 134774 days * 86400 s * 10^7 ticks. */
		{ "1970-01-01T00:00:00Z", 0, 0, 116444736000000000ULL },
		{ "2001-01-01T00:00:00Z", 978307200LL, 0, 126227808000000000ULL },
		/* Past the signed 32-bit second, where a 32-bit time_t wraps. */
		{ "2038-01-19T03:14:08Z", 2147483648LL, 0, 137919572480000000ULL },
		/* A sub-second value that is an exact number of ticks. */
		/* (1234567890 + 11644473600) * 10^7 + 1234567 */
		{ "2009-02-13T23:31:30.1234567Z", 1234567890LL, 123456700, 128790414901234567ULL },
	};
	size_t i;

	CHECK_MSG(NTFS_TIME_OFFSET == 11644473600LL,
		  "the 1601->1970 offset is %lld s, expected 11644473600",
		  (long long)NTFS_TIME_OFFSET);

	for (i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
		struct timespec64 ts = { .tv_sec = known[i].sec, .tv_nsec = known[i].nsec };
		u64 got = le64_to_cpu(utc2ntfs(ts));
		struct timespec64 back = ntfs2utc(cpu_to_le64(known[i].ntfs));

		CHECK_MSG(got == known[i].ntfs,
			  "utc2ntfs(%s) = %llu, expected %llu", known[i].what,
			  (unsigned long long)got, (unsigned long long)known[i].ntfs);
		/*
		 * ntfs2utc() must return a NORMALISED timespec at every value,
		 * including before 1970. div_s64_rem() truncates toward zero, so
		 * unfixed it hands back a negative tv_nsec for any pre-1970
		 * instant off a whole second (tick 1 gave tv_sec = -11644473599,
		 * tv_nsec = -999999900). The instant was arithmetically right
		 * either way, which is why nothing on disk was ever damaged, but
		 * these fields are copied into struct ntfs_timespec and handed
		 * over the public ABI, and POSIX requires 0 <= nsec < 10^9.
		 * core/ntfs/time.h borrows a second; see the PORT: comment there.
		 */
		CHECK_MSG(back.tv_nsec >= 0 && back.tv_nsec < 1000000000L,
			  "ntfs2utc(%s) is denormalised: tv_nsec = %ld, must be in [0, 10^9)",
			  known[i].what, (long)back.tv_nsec);
		CHECK_MSG(back.tv_sec == known[i].sec && back.tv_nsec == known[i].nsec,
			  "ntfs2utc(%s) = %lld.%09ld, expected %lld.%09d",
			  known[i].what, (long long)back.tv_sec, (long)back.tv_nsec,
			  (long long)known[i].sec, known[i].nsec);
	}

	/*
	 * Normalising must not cost the round trip: borrowing a second moves a
	 * whole second from tv_sec into tv_nsec, so utc2ntfs() has to give the
	 * original tick count back. Walk the ticks either side of both epochs,
	 * which is where the sign of the remainder changes.
	 */
	{
		static const uint64_t edges[] = {
			0, 1, 2, 9999999, 10000000, 10000001, 12345,
			116444735999999999ULL, 116444736000000000ULL,
			116444736000000001ULL,
		};
		size_t j;

		for (j = 0; j < sizeof(edges) / sizeof(edges[0]); j++) {
			struct timespec64 ts = ntfs2utc(cpu_to_le64(edges[j]));
			u64 back = le64_to_cpu(utc2ntfs(ts));

			CHECK_MSG(ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000L,
				  "ntfs2utc(tick %llu) denormalised: %lld.%09ld",
				  (unsigned long long)edges[j],
				  (long long)ts.tv_sec, (long)ts.tv_nsec);
			CHECK_MSG(back == edges[j],
				  "tick %llu round-tripped to %llu",
				  (unsigned long long)edges[j],
				  (unsigned long long)back);
		}
	}

	/* Sub-tick precision is lost, and must be lost downwards: rounding up
	 * would make an mtime move forward every time the inode is written. */
	{
		struct timespec64 ts = { .tv_sec = 1000000000LL, .tv_nsec = 99 };
		struct timespec64 back = ntfs2utc(utc2ntfs(ts));

		CHECK_MSG(back.tv_sec == 1000000000LL && back.tv_nsec == 0,
			  "99 ns truncated to %lld.%09ld, expected .000000000",
			  (long long)back.tv_sec, (long)back.tv_nsec);
	}
	printf("test_time_conversion\n");
}

/*
 * And the same values through a real mount: set, unmount, mount again, read
 * back. This is what catches a timestamp that is written to
 * $STANDARD_INFORMATION but never to the FILE_NAME copies, or the reverse.
 */
static void test_timestamps(void)
{
	static const struct { const char *name; int64_t sec; int32_t nsec; } cases[] = {
		{ "epoch1601", -11644473600LL, 0 },
		{ "unixzero",  0, 0 },
		{ "y2009",     1234567890LL, 123456700 },
		{ "y2038",     2147483648LL, 0 },
		{ "y2500",     16725225600LL, 0 },
		/* Not a whole tick: must come back truncated, not rounded. */
		{ "subtick",   1000000000LL, 999999999 },
	};
	struct vol v;
	ntfs_inode_t *f = NULL;
	struct ntfs_attr at;
	size_t i;
	int64_t before_m;

	if (copy_fixture("timestamps") != 0) {
		fprintf(stderr, "SKIP test_timestamps: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_timestamps: mount failed\n");
		unlink(scratch);
		return;
	}

	/* A fresh file gets a creation time, and it is not zero: a crtime of
	 * 1601 is what a missing conversion looks like. */
	CHECK(ntfs_create(v.root, "fresh.txt", 0100644, &f) == 0);
	if (f) {
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG(at.crtime.sec > 1600000000LL,
			  "a new file's crtime is %lld, which is not a plausible now",
			  (long long)at.crtime.sec);
		CHECK(at.mtime.sec > 1600000000LL);

		/* A write must move mtime forward. An mtime that does not move
		 * makes every backup and sync tool skip the changed file. */
		{
			struct ntfs_attr set;
			memset(&set, 0, sizeof(set));
			set.mtime.sec = 1000; set.mtime.nsec = 0;
			CHECK(ntfs_setattr(f, &set, NTFS_SETATTR_MTIME) == 0);
			CHECK(ntfs_getattr(f, &at) == 0);
			before_m = at.mtime.sec;
			CHECK(before_m == 1000);
			CHECK(ntfs_write(f, "x", 1, 0) == 1);
			CHECK(ntfs_getattr(f, &at) == 0);
			CHECK_MSG(at.mtime.sec > before_m,
				  "mtime did not move on write (still %lld)",
				  (long long)at.mtime.sec);
		}
		ntfs_inode_put(f);
		f = NULL;
	}

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct ntfs_attr set;

		if (ntfs_create(v.root, cases[i].name, 0100644, &f) != 0) {
			CHECK_MSG(0, "create %s failed", cases[i].name);
			continue;
		}
		memset(&set, 0, sizeof(set));
		set.atime.sec = set.mtime.sec = set.crtime.sec = cases[i].sec;
		set.atime.nsec = set.mtime.nsec = set.crtime.nsec = cases[i].nsec;
		CHECK(ntfs_setattr(f, &set, NTFS_SETATTR_ATIME | NTFS_SETATTR_MTIME |
					    NTFS_SETATTR_CRTIME) == 0);
		/* Before any write-back: setattr must be visible immediately. */
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG(at.mtime.sec == cases[i].sec && at.mtime.nsec == cases[i].nsec,
			  "%s: setattr mtime read back as %lld.%09d in memory",
			  cases[i].name, (long long)at.mtime.sec, at.mtime.nsec);
		ntfs_inode_put(f);
		f = NULL;
	}
	vol_down(&v);
	fsck_clean("timestamp writes");

	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_timestamps: remount failed\n");
		failures++; checks++;
		unlink(scratch);
		return;
	}
	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		/* What the disk can hold: whole 100 ns ticks. */
		int64_t want_sec = cases[i].sec;
		int32_t want_nsec = cases[i].nsec / 100 * 100;

		if (ntfs_lookup(v.root, cases[i].name, &f) != 0) {
			CHECK_MSG(0, "%s is gone after a remount", cases[i].name);
			continue;
		}
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG(at.mtime.sec == want_sec && at.mtime.nsec == want_nsec,
			  "%s: mtime off disk is %lld.%09d, expected %lld.%09d",
			  cases[i].name, (long long)at.mtime.sec, at.mtime.nsec,
			  (long long)want_sec, want_nsec);
		CHECK_MSG(at.atime.sec == want_sec && at.atime.nsec == want_nsec,
			  "%s: atime off disk is %lld.%09d, expected %lld.%09d",
			  cases[i].name, (long long)at.atime.sec, at.atime.nsec,
			  (long long)want_sec, want_nsec);
		CHECK_MSG(at.crtime.sec == want_sec && at.crtime.nsec == want_nsec,
			  "%s: crtime off disk is %lld.%09d, expected %lld.%09d",
			  cases[i].name, (long long)at.crtime.sec, at.crtime.nsec,
			  (long long)want_sec, want_nsec);
		ntfs_inode_put(f);
		f = NULL;
	}
	vol_down(&v);
	unlink(scratch);
	printf("test_timestamps\n");
}

/* ---- 6. permissions ------------------------------------------------- */

/*
 * noowners. NTFS has no POSIX mode, so core/vfs/api.c mode_of() synthesises
 * one from the mount's fmask/dmask every time, and fill_attr() reports the
 * mount's uid/gid. Nothing stored on the volume feeds into it. If the masks
 * ever stop being applied every file on a USB stick becomes world-writable
 * with no visible change anywhere else.
 */
static void test_permissions(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL, *d = NULL, *l = NULL;
	struct ntfs_attr at, set;

	if (copy_fixture("perms") != 0) {
		fprintf(stderr, "SKIP test_permissions: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_permissions: mount failed\n");
		unlink(scratch);
		return;
	}

	/* Upstream 4d730a4dd78c: the mode passed to ntfs_create IS what
	 * comes back now -- it is stored in $LXMOD at create time and
	 * takes precedence over the mount masks on load. Asking for
	 * 0600 and being given 0600 is the contract. */
	CHECK(ntfs_create(v.root, "f.bin", 0100600, &f) == 0);
	if (f) {
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0600,
			  "file mode is %o, expected 0600 (stored $LXMOD)",
			  at.mode & 07777);
		CHECK((at.mode & S_IFMT) == S_IFREG);
		CHECK_MSG(at.uid == 501 && at.gid == 20,
			  "uid/gid are %u/%u, expected the mount's 501/20", at.uid, at.gid);
	}
	CHECK(ntfs_mkdir(v.root, "d", 0700, &d) == 0);
	if (d) {
		CHECK(ntfs_getattr(d, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0700,
			  "dir mode is %o, expected 0700 (stored $LXMOD)",
			  at.mode & 07777);
		CHECK((at.mode & S_IFMT) == S_IFDIR);
	}
	/* A symlink is always 0777: neither mask applies, because the mode of a
	 * symlink is never consulted for access on any POSIX system. */
	CHECK(ntfs_symlink(v.root, "s.lnk", "target", &l) == 0);
	if (l) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0777,
			  "symlink mode is %o, expected 0777", at.mode & 07777);
	}

	/*
	 * Upstream 4d730a4dd78c: setattr(MODE) stores the mode in
	 * $LXMOD, so chmod 0400 gives 0400 (not 0555) and chmod 0644
	 * gives 0644 (not 0755). The READONLY file attribute still
	 * follows the write bits.
	 */
	if (f) {
		memset(&set, 0, sizeof(set));
		set.mode = 0100400;
		CHECK(ntfs_setattr(f, &set, NTFS_SETATTR_MODE) == 0);
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0400,
			  "after chmod 0400 the mode is %o, expected 0400", at.mode & 07777);
		CHECK_MSG(at.file_attributes & 0x1,
			  "chmod 0400 did not set the NTFS READONLY attribute (attrs %08x)",
			  at.file_attributes);

		memset(&set, 0, sizeof(set));
		set.mode = 0100644;
		CHECK(ntfs_setattr(f, &set, NTFS_SETATTR_MODE) == 0);
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0644,
			  "after chmod 0644 the mode is %o, expected 0644", at.mode & 07777);
		CHECK_MSG(!(at.file_attributes & 0x1),
			  "chmod 0644 did not clear READONLY (attrs %08x)", at.file_attributes);

		/* NTFS_SETATTR_UID/GID is accepted and ignored: noowners means
		 * there is nowhere to put it, and failing would break chown
		 * calls that macOS makes on its own. */
		memset(&set, 0, sizeof(set));
		set.uid = 4242; set.gid = 4242;
		CHECK(ntfs_setattr(f, &set, NTFS_SETATTR_UID | NTFS_SETATTR_GID) == 0);
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG(at.uid == 501 && at.gid == 20,
			  "a chown was honoured: uid/gid are now %u/%u", at.uid, at.gid);
	}
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (l) { ntfs_inode_put(l); l = NULL; }
	vol_down(&v);

	/*
	 * Remount with different masks. The stored $LXMOD modes must
	 * NOT change: this is what proves the mode comes from the
	 * per-file $LXMOD and not from the mount options. The root
	 * directory carries no $LXMOD (mkntfs made it), so it is the
	 * control: it still follows the mask.
	 */
	if (vol_up(&v, 077, 027, 0, 0)) {
		fprintf(stderr, "FAIL test_permissions: remount failed\n");
		failures++; checks++;
		unlink(scratch);
		return;
	}
	CHECK(ntfs_getattr(v.root, &at) == 0);
	CHECK_MSG((at.mode & 07777) == (0777 & ~027),
		  "root without $LXMOD is %o under dmask 027, expected %o",
		  at.mode & 07777, 0777 & ~027);
	if (ntfs_lookup(v.root, "f.bin", &f) == 0) {
		CHECK(ntfs_getattr(f, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0644,
			  "under fmask 077 the file mode is %o, expected 0644 (stored $LXMOD)",
			  at.mode & 07777);
		CHECK_MSG(at.uid == 0 && at.gid == 0,
			  "under uid=0,gid=0 the file reports %u/%u", at.uid, at.gid);
		ntfs_inode_put(f);
		f = NULL;
	} else {
		CHECK_MSG(0, "f.bin is gone after a remount");
	}
	if (ntfs_lookup(v.root, "d", &d) == 0) {
		CHECK(ntfs_getattr(d, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0700,
			  "under dmask 027 the dir mode is %o, expected 0700 (stored $LXMOD)",
			  at.mode & 07777);
		ntfs_inode_put(d);
		d = NULL;
	} else {
		CHECK_MSG(0, "d is gone after a remount");
	}
	if (ntfs_lookup(v.root, "s.lnk", &l) == 0) {
		CHECK(ntfs_getattr(l, &at) == 0);
		CHECK_MSG((at.mode & 07777) == 0777,
			  "a symlink picked up fmask: mode is %o", at.mode & 07777);
		ntfs_inode_put(l);
		l = NULL;
	}
	vol_down(&v);
	unlink(scratch);
	printf("test_permissions\n");
}

/*
 * $EA migration for pre-e6b3418 symlinks (docs/GAPS.md §2.5).
 *
 * Before e6b3418 every link this driver created carried $LXUID/$LXGID/$LXMOD,
 * and chkdsk enforces [MS-FSA]'s rule that reparse points and extended
 * attributes are mutually exclusive by recomputing each directory index
 * entry's duplicated $FILE_NAME from the MFT record and writing the EA form
 * of the union (packed size 0x2d, reserved 0x0f) over the reparse tag.
 * Windows then lists the link as a zero-byte file. New links carry no $EA;
 * the migration strips it from an old link the first time it is loaded on a
 * read-write mount, and re-syncs the index entry to the real tag, so the
 * link reads as a link again without waiting for the next chkdsk.
 *
 * Nothing on this VM can create an old-style link -- the driver stopped
 * writing $EA on symlinks -- so the fixture is built the way the Interix
 * one is: a link is created through the driver, then
 * tools/mkfixtures/patch_ea.py inserts $EA_INFORMATION + $EA with exactly
 * the bytes ntfs_set_ea writes (verified against a regular file), and
 * tools/mkfixtures/index_union.py --set-ea-form writes the chkdsk damage
 * into the index entry. ntfsinfo reads the MFT copy, index_union.py reads
 * the index copy: the two copies are checked separately because they are
 * what chkdsk reconciles.
 *
 * Cases: the MFT strip ($EA_INFORMATION gone after one RW load), the index
 * repair (union back to the tag after the same load), the link still
 * resolving, a second link proving a read-only mount does not migrate, and
 * ntfsck clean throughout.
 */
static int index_union_of(const char *tool, const char *name, unsigned long *out)
{
	char cmd[PATH_MAX * 2 + 256];
	char line[256];
	FILE *p;

	snprintf(cmd, sizeof(cmd), "python3 %s %s %s 2>/dev/null",
		 tool, scratch, name);
	p = popen(cmd, "r");
	if (!p || !fgets(line, sizeof(line), p)) {
		if (p) pclose(p);
		return -1;
	}
	if (p) pclose(p);
	return sscanf(line, "union=0x%lx", out) == 1 ? 0 : -1;
}

static int ea_info_count(const char *info, const char *name)
{
	char cmd[PATH_MAX * 2 + 256];
	char line[64];
	FILE *p;
	int got = -1;

	snprintf(cmd, sizeof(cmd), "%s -F /%s %s 2>/dev/null | grep -c 'EA_INFORMATION'",
		 info, name, scratch);
	p = popen(cmd, "r");
	if (p && fgets(line, sizeof(line), p))
		got = (int)strtol(line, NULL, 10);
	if (p) pclose(p);
	return got;
}

static long mft_number_of(const char *info, const char *name)
{
	char cmd[PATH_MAX * 2 + 256];
	char line[64];
	FILE *p;
	long mftno = -1;

	snprintf(cmd, sizeof(cmd),
		 "%s -F /%s %s 2>/dev/null | grep -m1 'Dumping Inode' | grep -oE '[0-9]+' | head -1",
		 info, name, scratch);
	p = popen(cmd, "r");
	if (p && fgets(line, sizeof(line), p))
		mftno = strtol(line, NULL, 10);
	if (p) pclose(p);
	return mftno;
}

static void test_symlink_ea_migration(void)
{
	const char *info = getenv("NTFS_NTFSINFO");
	const char *patch_ea = getenv("NTFS_PATCH_EA");
	const char *index_union = getenv("NTFS_INDEX_UNION");
	struct vol v;
	ntfs_inode_t *l = NULL;
	char cmd[PATH_MAX * 2 + 256];
	unsigned long u = 0;
	int rc;

	printf("test_symlink_ea_migration\n");
	if (!info || !*info || access(info, X_OK) != 0 ||
	    !patch_ea || !*patch_ea || access(patch_ea, R_OK) != 0 ||
	    !index_union || !*index_union || access(index_union, R_OK) != 0) {
		fprintf(stderr, "SKIP test_symlink_ea_migration: NTFS_NTFSINFO/NTFS_PATCH_EA/NTFS_INDEX_UNION not set\n");
		return;
	}
	if (copy_fixture("eamig") != 0) {
		fprintf(stderr, "SKIP test_symlink_ea_migration: no fixture\n");
		return;
	}

	/* Phase 1: two links, then $EA inserted into both by hand. */
	if (vol_up(&v, 022, 022, 501, 20)) { unlink(scratch); return; }
	CHECK(write_plain(v.root, "target.txt", "hello\n", 6) == 0);
	CHECK(ntfs_symlink(v.root, "old.lnk", "target.txt", &l) == 0);
	if (l) { ntfs_inode_put(l); l = NULL; }
	CHECK(ntfs_symlink(v.root, "old2.lnk", "target.txt", &l) == 0);
	if (l) { ntfs_inode_put(l); l = NULL; }
	vol_down(&v);
	for (int i = 0; i < 2; i++) {
		const char *name = i ? "old2.lnk" : "old.lnk";
		long mftno = mft_number_of(info, name);
		int ea_count;

		CHECK_MSG(mftno > 0, "could not find the MFT number of %s", name);
		if (mftno <= 0) continue;
		snprintf(cmd, sizeof(cmd), "python3 %s %s %ld >/dev/null 2>&1",
			 patch_ea, scratch, mftno);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_ea.py failed for %s (rc %d)", name, rc);
		ea_count = ea_info_count(info, name);
		CHECK_MSG(ea_count == 1,
			  "%s: $EA_INFORMATION count %d, expected 1 before migration",
			  name, ea_count);
		CHECK_MSG(index_union_of(index_union, name, &u) == 0 && u == 0xA000000Cu,
			  "%s: index union 0x%08lx before damage, expected the tag",
			  name, u);
	}
	/* chkdsk damage on the first link only: the EA form of the union. */
	snprintf(cmd, sizeof(cmd), "python3 %s %s old.lnk --set-ea-form >/dev/null 2>&1",
		 index_union, scratch);
	rc = system(cmd);
	CHECK_MSG(rc == 0, "index_union.py --set-ea-form failed (rc %d)", rc);
	CHECK_MSG(index_union_of(index_union, "old.lnk", &u) == 0 && u == 0x000F002Du,
		  "old.lnk: index union 0x%08lx after damage, expected the EA form",
		  u);

	/* Phase 2: one RW load migrates the first link, MFT and index. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_symlink_ea_migration: remount failed\n");
		failures++; checks++; unlink(scratch); return;
	}
	{
		struct ntfs_attr at;
		char rbuf[64];
		size_t rn = 0;

		CHECK_MSG(ntfs_lookup(v.root, "old.lnk", &l) == 0, "lookup(old.lnk)");
		if (l) {
			CHECK(ntfs_getattr(l, &at) == 0);
			CHECK_MSG((at.mode & S_IFMT) == S_IFLNK,
				  "old.lnk: mode %o is not S_IFLNK after migration",
				  at.mode);
			CHECK_MSG(ntfs_readlink(l, rbuf, sizeof(rbuf), &rn) == 0,
				  "readlink(old.lnk)");
			CHECK_MSG(rn == strlen("target.txt") &&
				  !memcmp(rbuf, "target.txt", rn),
				  "old.lnk: readlink '%.*s', expected 'target.txt'",
				  (int)rn, rbuf);
			ntfs_inode_put(l); l = NULL;
		}
	}
	vol_down(&v);
	CHECK_MSG(ea_info_count(info, "old.lnk") == 0,
		  "old.lnk: $EA_INFORMATION still present after migration");
	CHECK_MSG(index_union_of(index_union, "old.lnk", &u) == 0 && u == 0xA000000Cu,
		  "old.lnk: index union 0x%08lx after migration, expected the tag",
		  u);
	fsck_clean("symlink $EA migration");

	/* Phase 3: the migrated link still resolves on a fresh mount. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_symlink_ea_migration: remount failed\n");
		failures++; checks++; unlink(scratch); return;
	}
	{
		char rbuf[64];
		size_t rn = 0;

		CHECK_MSG(ntfs_lookup(v.root, "old.lnk", &l) == 0, "lookup(old.lnk)");
		if (l) {
			CHECK_MSG(ntfs_readlink(l, rbuf, sizeof(rbuf), &rn) == 0,
				  "readlink(old.lnk) after migration");
			CHECK_MSG(rn == strlen("target.txt") &&
				  !memcmp(rbuf, "target.txt", rn),
				  "old.lnk: readlink '%.*s' after migration",
				  (int)rn, rbuf);
			ntfs_inode_put(l); l = NULL;
		}
	}
	vol_down(&v);

	/* Phase 4: a read-only mount must not migrate the second link. */
	if (vol_up_flags(&v, NTFS_MOUNT_RDONLY, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_symlink_ea_migration: read-only remount failed\n");
		failures++; checks++; unlink(scratch); return;
	}
	CHECK_MSG(ntfs_lookup(v.root, "old2.lnk", &l) == 0, "lookup(old2.lnk)");
	if (l) { ntfs_inode_put(l); l = NULL; }
	vol_down(&v);
	{
		int ea_count = ea_info_count(info, "old2.lnk");

		CHECK_MSG(ea_count == 1,
			  "old2.lnk: $EA_INFORMATION count %d after a read-only mount, expected 1 (unmigrated)",
			  ea_count);
	}
	fsck_clean("read-only mount leaves $EA alone");
	unlink(scratch);
}

/* ---- 15. MFT record reuse validates usa_ofs (upstream 81684340963d) --- */

/*
 * When ntfs_mft_record_alloc() reuses a free MFT record it reads the old
 * update sequence number straight from the on-disk record:
 * usn = *(__le16 *)((u8 *)m + le16_to_cpu(m->usa_ofs)). The folio still
 * holds unvalidated, MST-protected bytes there, so a corrupted usa_ofs
 * reads outside the record (KASAN use-after-free on a real volume).
 *
 * Deterministic trigger: mount sets vol->mft_data_pos = 24, so after a
 * remount the allocator reuses the lowest free record >= 24. Create a run
 * of files and take the first three consecutive records R, R+1, R+2 whose
 * middle record starts a 4 KiB page (R+1 a multiple of 4); on basic-4k.img,
 * whose $MFT bitmap already has records 24..294 in use, that is
 * (299, 300, 301) — the first create takes 295 and seeds the dynamic tail
 * reserve over 296..298, so the run starts at 299 and is consecutive from
 * there (the reserve only seeds while it is empty, so later creates do not
 * re-seed it). Delete the middle file, unmount, patch its usa_ofs to
 * mft_record_size (1024). R+1 is a multiple of 4, so its record starts a
 * 4 KiB page and the unguarded read at m+1024 lands on the first two
 * bytes of record R+2 -- "FI" = 0x4946 -- deterministically (a
 * non-page-aligned target would read past the mapped folio instead,
 * which is the same bug but with a heap-garbage value). Remount, create
 * B: it reuses record R+1. Without the fix the preserved usn 0x4946 is
 * restored into B's record (and then incremented by each
 * pre_write_mst_fixup, so it reads back as 0x4948); with the fix usn is
 * left 0 and the record keeps a fresh small USN (layout sets 1, each
 * fixup increments it: 3 in this flow). The remount between patch and
 * create matters: the allocator reads through the page cache, so
 * patching while mounted would be invisible.
 *
 * The reuse is not one create: the tail reserve is in-memory only, so
 * after the remount the records it skipped (296..298 here) are free
 * again and the first create takes the lowest of those, re-seeding the
 * reserve over the rest. The remount half therefore creates files until
 * one of them lands on the target — the filler takes the skipped
 * records, the next create takes the target, the lowest free record
 * outside the re-seeded reserve — and that file is B.
 */
static uint16_t le16_at(const uint8_t *p)
{
	uint16_t v;

	memcpy(&v, p, sizeof(v));
	return le16_to_cpu(v);
}

static void test_mft_alloc_usa_ofs_validated(void)
{
	struct vol v;
	ntfs_inode_t *b = NULL, *f = NULL;
	struct ntfs_attr attr;
	struct ntfs_image img;
	uint64_t rec_no = 0, target = 0, rec_off;
	uint64_t nums[32];
	int nnums = 0, i, found = 0;
	char name[32], target_name[32];
	uint8_t rec[512];
	uint16_t usa_ofs, usn, patch;
	int fd;

	printf("test_mft_alloc_usa_ofs_validated\n");
	if (copy_fixture("usaofs") != 0) {
		fprintf(stderr, "SKIP test_mft_alloc_usa_ofs_validated: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_mft_alloc_usa_ofs_validated: mount failed\n");
		unlink(scratch);
		return;
	}
	/* Find three consecutive records R, R+1, R+2 with the middle one
	 * page-aligned: the first create seeds the tail reserve, so the
	 * run is not consecutive from the start. */
	for (i = 0; i < 32 && !found; i++) {
		snprintf(name, sizeof(name), "t%02d.txt", i);
		CHECK(ntfs_create(v.root, name, 0100644, &f) == 0);
		if (!f)
			break;
		CHECK(ntfs_getattr(f, &attr) == 0);
		nums[nnums++] = attr.inode_no;
		ntfs_inode_put(f);
		f = NULL;
		if (nnums >= 3 &&
		    nums[nnums - 3] + 1 == nums[nnums - 2] &&
		    nums[nnums - 2] + 1 == nums[nnums - 1] &&
		    nums[nnums - 2] % 4 == 0)
			found = 1;
	}
	CHECK(found);
	if (!found) {
		vol_down(&v);
		unlink(scratch);
		return;
	}
	rec_no = nums[nnums - 3];
	target = nums[nnums - 2];
	/* The target must start a page, or the unguarded read lands
	 * past the mapped folio instead of on the next record; the
	 * third record must be the very next one, since its first two
	 * bytes ("FI") are what the unguarded read lands on. */
	CHECK(target % 4 == 0);
	CHECK(nums[nnums - 1] == rec_no + 2);
	snprintf(target_name, sizeof(target_name), "t%02d.txt", nnums - 2);
	CHECK(ntfs_unlink(v.root, target_name) == 0);
	vol_down(&v);

	/* Patch the target record's usa_ofs (u16 at record offset 4). */
	if (ntfs_image_open(&img, scratch, true, 0, 0) != 0) {
		fprintf(stderr, "SKIP test_mft_alloc_usa_ofs_validated: cannot open image\n");
		unlink(scratch);
		return;
	}
	rec_off = ntfs_image_map(img.mft_runs, img.n_mft_runs, img.cluster_size,
				 target * img.mft_record_size);
	if (rec_off == UINT64_MAX) {
		fprintf(stderr, "SKIP test_mft_alloc_usa_ofs_validated: cannot map record %llu\n",
			(unsigned long long)target);
		ntfs_image_close(&img);
		unlink(scratch);
		return;
	}
	patch = cpu_to_le16((uint16_t)img.mft_record_size);
	fd = open(scratch, O_RDWR);
	if (fd < 0 || pwrite(fd, &patch, sizeof(patch), (off_t)(rec_off + 4)) != (ssize_t)sizeof(patch)) {
		fprintf(stderr, "SKIP test_mft_alloc_usa_ofs_validated: cannot patch image\n");
		if (fd >= 0)
			close(fd);
		ntfs_image_close(&img);
		unlink(scratch);
		return;
	}
	close(fd);
	ntfs_image_close(&img);

	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_mft_alloc_usa_ofs_validated: remount failed\n");
		unlink(scratch);
		return;
	}
	/* Reuse the target: the reserve is in-memory only, so the first
	 * creates here take the records it skipped in the first mount
	 * (and re-seed it over the rest); the next create then takes the
	 * target, the lowest free record outside the reserve. */
	for (i = 0; i < 16 && !b; i++) {
		snprintf(name, sizeof(name), "fill%02d.txt", i);
		CHECK(ntfs_create(v.root, name, 0100644, &f) == 0);
		if (!f)
			break;
		CHECK(ntfs_getattr(f, &attr) == 0);
		if (attr.inode_no == target) {
			b = f;
			f = NULL;
		} else {
			ntfs_inode_put(f);
			f = NULL;
		}
	}
	CHECK(b != NULL);
	if (b) {
		CHECK(ntfs_getattr(b, &attr) == 0);
		CHECK(attr.inode_no == target);
		ntfs_inode_put(b);
		b = NULL;
	}
	vol_down(&v);

	/* Read the target record back from the image. */
	if (ntfs_image_open(&img, scratch, false, 0, 0) != 0) {
		fprintf(stderr, "SKIP test_mft_alloc_usa_ofs_validated: cannot reopen image\n");
		unlink(scratch);
		return;
	}
	rec_off = ntfs_image_map(img.mft_runs, img.n_mft_runs, img.cluster_size,
				 target * img.mft_record_size);
	fd = open(scratch, O_RDONLY);
	if (fd < 0 || pread(fd, rec, sizeof(rec), (off_t)rec_off) != (ssize_t)sizeof(rec)) {
		fprintf(stderr, "SKIP test_mft_alloc_usa_ofs_validated: cannot read record %llu\n",
			(unsigned long long)target);
		if (fd >= 0)
			close(fd);
		ntfs_image_close(&img);
		unlink(scratch);
		return;
	}
	close(fd);
	ntfs_image_close(&img);
	usa_ofs = le16_at(rec + 4);
	CHECK(usa_ofs != 0);
	CHECK(usa_ofs < sizeof(rec));
	if (usa_ofs >= sizeof(rec)) {
		unlink(scratch);
		return;
	}
	usn = le16_at(rec + usa_ofs);
	/* Fresh sequence number, not the neighbour's bytes: layout sets 1
	 * and each pre_write_mst_fixup() cyclically increments it (3 in
	 * this flow: layout, the alloc write, one more flush). The
	 * unguarded read would have restored 0x4946 ("FI") and the same
	 * increments would leave 0x4948 -- far above any genuine count
	 * for a record written a handful of times. */
	CHECK(usn >= 1 && usn < 0x100);
	if (!(usn >= 1 && usn < 0x100))
		fprintf(stderr, "FAIL usa_ofs test: reused record USN 0x%04x, expected a fresh small value\n", usn);
	fsck_clean("usaofs");
	unlink(scratch);
}

/* ---- 16. Error-marked MFT references are normalized (upstream d97a36bae86a) --- */

/*
 * ntfs_lookup_inode_by_name() returns MFT references read from directory
 * index entries on disk. A crafted image can set the MREF error bit while
 * leaving the low bits arbitrary; callers decode lookup failures with
 * MREF_ERR() and would consume a bogus pseudo-errno. The fix normalizes
 * every error-marked reference to ERR_MREF(-EIO) at the source, in all
 * four lookup return paths.
 *
 * The patcher sets the $I30 entry for victim.txt to error-bit | 0x42.
 * With the fix ntfs_lookup() returns -EIO; without it MREF_ERR() is 66,
 * a positive "error" IS_ERR() does not recognise, so ntfs_lookup reports
 * success (err 0) with a garbage inode pointer. The test checks err and
 * that no handle came back, and never touches the handle: on the no-fix
 * path it is bogus. No fsck_clean here -- the image is deliberately
 * corrupt, and ntfsck would flag the index entry disagreeing with the
 * file's own $FILE_NAME.
 */
static void test_lookup_err_mref_normalized(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL;
	const char *py = getenv("NTFS_PATCH_ERR_MREF");
	char cmd[PATH_MAX * 2 + 256];
	int rc, err;

	printf("test_lookup_err_mref_normalized\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_lookup_err_mref_normalized: NTFS_PATCH_ERR_MREF not set\n");
		return;
	}
	if (copy_fixture("errmref") != 0) {
		fprintf(stderr, "SKIP test_lookup_err_mref_normalized: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_lookup_err_mref_normalized: mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_create(v.root, "victim.txt", 0100644, &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
	vol_down(&v);

	snprintf(cmd, sizeof(cmd), "python3 %s %s victim.txt 0x42 >/dev/null 2>&1",
		 py, scratch);
	rc = system(cmd);
	CHECK_MSG(rc == 0, "patch_err_mref.py failed (rc %d)", rc);
	if (rc != 0) {
		unlink(scratch);
		return;
	}

	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_lookup_err_mref_normalized: remount failed\n");
		unlink(scratch);
		return;
	}
	err = ntfs_lookup(v.root, "victim.txt", &f);
	CHECK(err == -EIO);
	CHECK(f == NULL);
	if (err != -EIO)
		fprintf(stderr, "FAIL err-mref lookup: ntfs_lookup returned %d, expected -EIO (-5)\n", err);
	/* Never ntfs_inode_put(f): on the no-fix path it is a bogus handle. */
	vol_down(&v);
	unlink(scratch);
}

/* ---- 17. Non-resident attribute validation (upstream a83e82b0ec3a + ffc755828de1) --- */

/*
 * The port's inline validator in ntfs_attr_find() checked only
 * mapping_pairs_offset bounds, with min_len 64 for every non-resident
 * attribute. Upstream ffc755828de1 raises min_len to 72 for
 * sparse/compressed attributes (the compressed_size field), and upstream
 * a83e82b0ec3a requires the name to lie within the attribute without
 * overlapping the mapping pairs, plus 8 bytes of room after
 * mapping_pairs_offset for the compressed_size field a conversion to
 * sparse would add. A failed validation makes ntfs_attr_find() return
 * -EIO ("is corrupt. Run chkdsk.").
 *
 * Three cases, each on its own fixture copy (a validation failure sets
 * the volume error flag, so cases must not share a mount):
 *   room64:    unnamed $DATA length := 64, mp_offset stays 64, so room
 *              after it is 0 < 8 -- the new room check rejects it.
 *   sparse64:  same, plus ATTR_IS_SPARSE set -- the room check is
 *              skipped for sparse attributes, so only the new min_len-72
 *              check rejects it; this isolates ffc755828de1.
 *   mpinside:  a large xattr's named $DATA (ADS) has its
 *              mapping_pairs_offset := name_offset + name_length,
 *              strictly inside the name, so name_end > mp_offset --
 *              the new name check rejects it. The name itself is
 *              untouched, so the name comparison still matches and the
 *              validator is reached; mp_offset stays > name_offset,
 *              so ntfs_attr_iget's own check passes and the old code's
 *              size query succeeds. (mp_offset := 64 would also trip
 *              the new check, but ntfs_attr_iget already refuses
 *              name_offset >= mp_offset, so it fails in both builds.)
 * Without the fix all three operations succeed; with it they fail with
 * -EIO. The trigger must stop at the attribute find: ntfs_lookup() for
 * the unnamed $DATA (iget looks it up via ntfs_attr_lookup) and a
 * getxattr SIZE query (buf NULL) for the ADS. A read must NOT be the
 * trigger: the mapping-pairs decompressor bounds the pairs by the
 * attribute length, so a length-64 $DATA fails there in BOTH builds,
 * and a garbage runlist from the name bytes fails the ADS read in
 * both builds. No fsck_clean: the images are deliberately corrupt.
 */
static int nonres_case_setup(struct vol *v, const char *tag, bool with_xattr,
			     uint64_t *rec_no_out)
{
	ntfs_inode_t *f = NULL;
	struct ntfs_attr attr;
	static char big[8192];
	int err = 0;

	memset(big, 'A', sizeof(big));
	if (copy_fixture(tag) != 0)
		return -1;
	if (vol_up(v, 022, 022, 501, 20))
		return -1;
	if (ntfs_create(v->root, "f.bin", 0100644, &f) != 0)
		err = -1;
	if (!err && ntfs_write(f, big, sizeof(big), 0) != (ssize_t)sizeof(big))
		err = -1;
	if (!err && ntfs_getattr(f, &attr) == 0)
		*rec_no_out = attr.inode_no;
	else if (!err)
		err = -1;
	if (!err && with_xattr &&
	    ntfs_setxattr(f, "user.big", big, sizeof(big), 0) != 0)
		err = -1;
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
	vol_down(v);
	return err;
}

static int nonres_case_patch(const char *mode, uint64_t rec_no, const char *name)
{
	const char *py = getenv("NTFS_PATCH_NONRES_ATTR");
	char cmd[PATH_MAX * 2 + 256];
	int rc;

	if (!py || !*py || access(py, R_OK) != 0)
		return -2;
	snprintf(cmd, sizeof(cmd), "python3 %s %s %llu %s %s >/dev/null 2>&1",
		 py, scratch, (unsigned long long)rec_no, mode, name);
	rc = system(cmd);
	return rc == 0 ? 0 : -1;
}

static void test_nonres_attr_validation(void)
{
	static const struct {
		const char *tag, *mode, *what;
		bool with_xattr;
	} cases[] = {
		{ "nonres-room", "room64", "room after mapping pairs", false },
		{ "nonres-sparse", "sparse64", "sparse min_len 72", false },
		{ "nonres-mp", "mpinside", "name overlaps mapping pairs", true },
	};
	struct vol v;
	size_t i, n = sizeof(cases) / sizeof(cases[0]);

	printf("test_nonres_attr_validation\n");
	for (i = 0; i < n; i++) {
		ntfs_inode_t *f = NULL;
		uint64_t rec_no = 0;
		size_t len = 0;
		int err, prc;

		if (nonres_case_setup(&v, cases[i].tag, cases[i].with_xattr, &rec_no) != 0) {
			fprintf(stderr, "SKIP nonres %s: setup failed\n", cases[i].what);
			unlink(scratch);
			continue;
		}
		prc = nonres_case_patch(cases[i].mode, rec_no, "user.big");
		if (prc == -2) {
			fprintf(stderr, "SKIP test_nonres_attr_validation: NTFS_PATCH_NONRES_ATTR not set\n");
			unlink(scratch);
			return;
		}
		CHECK_MSG(prc == 0, "patch_nonres_attr.py %s failed", cases[i].mode);
		if (prc != 0) {
			unlink(scratch);
			continue;
		}
		if (vol_up(&v, 022, 022, 501, 20)) {
			fprintf(stderr, "SKIP nonres %s: remount failed\n", cases[i].what);
			unlink(scratch);
			continue;
		}
		err = ntfs_lookup(v.root, "f.bin", &f);
		if (cases[i].with_xattr) {
			/* The file lookup itself must succeed (its unnamed
			 * $DATA is intact); the ADS size query is the
			 * trigger -- it stops at the attribute find and
			 * never reads the (garbage) runlist. */
			CHECK(err == 0);
			if (err == 0 && f) {
				err = ntfs_getxattr(f, "user.big", NULL, 0, &len);
				ntfs_inode_put(f);
				f = NULL;
			}
		} else if (err == 0 && f) {
			ntfs_inode_put(f);
			f = NULL;
		}
		CHECK(err == -EIO);
		if (err != -EIO)
			fprintf(stderr, "FAIL nonres %s: lookup/read returned %d, expected -EIO (-5)\n",
				cases[i].what, err);
		vol_down(&v);
		unlink(scratch);
	}
}

/*
 * Upstream 650a2751c9ae: ntfs_set_ea() used to check only the NEW
 * entry's size against the $AttrDef $EA limit (64 KiB), and only at
 * the end -- after a replacement had already removed the old entry
 * and committed the shortened $EA stream and $EA_INFORMATION. A
 * replacement whose FINAL stream exceeds the limit therefore
 * destroyed the old value instead of failing cleanly, and an add
 * whose final stream exceeds the limit was only caught at the
 * $EA resize in the write path, failing with -EIO and setting the
 * volume error flag instead of a clean -EFBIG. The fix checks the
 * FINAL size before mutating: ea_info_qsize - ea_size +
 * new_ea_size on replace, ea_info_qsize + new_ea_size on add, and the
 * trailing check keeps only the ea_packed > 0xffff test.
 *
 * Entry point: the public ntfs_setxattr() stores xattrs as ADS
 * (named $DATA), so it never reaches ntfs_set_ea(). $EA is reached
 * through the VFS xattr handler (ntfs_xattr_handlers[0]), which is
 * the upstream-representative path (upstream's setxattr handler is
 * exactly this function) and is also what WSL-inode creation and
 * ACL sets use internally. The test drives handlers[0]->set/get
 * directly; the ntfs_inode_t handle IS the struct inode (see VI()
 * in core/vfs/api.c), so the cast is the glue's own identity.
 *
 * The $EA max is 65536 (verified from the fixture's $AttrDef with
 * ntfscat). ea_packed (5 + name + value per entry) and the stream
 * size (ALIGN(9 + name + value, 4) per entry) differ by ~4 bytes per
 * entry, so the totals are chosen so the stream crosses 65536 while
 * the packed total stays <= 65535 -- otherwise the trailing packed
 * check fires in BOTH builds and the test is vacuous. Note
 * ntfs_create() also writes three hidden WSL EAs ($LXUID/$LXGID/
 * $LXMOD, 6-char name + 4-byte value each: 15 packed / 20 stream),
 * a fixed +45 packed / +60 stream on top of the test's own EAs:
 *   add:     7 x 8192-value EAs (stream 8208, packed 8204 each;
 *            stream 57516, packed 57473 with the $LX* EAs), then
 *            add an 8040-value EA (stream 8056, packed 8052):
 *            final stream 65572 > 65536, final packed 65525
 *            <= 65535. New: -EFBIG before writing. Old: -EIO from
 *            the $EA resize, plus the volume error flag; the 8th
 *            EA is absent in both, so the return code
 *            discriminates.
 *   replace: 15 x 4096-value EAs (stream 4116, packed 4109 each;
 *            stream 61800, packed 61680 with the $LX* EAs), then
 *            replace one with an 8192-value EA (stream 8212,
 *            packed 8205): final stream 65896 > 65536, final
 *            packed 65776 > 65535. Both builds return -EFBIG, but
 *            the new build returns it BEFORE mutating (old value
 *            intact) while the old build commits the shortened
 *            stream first (old value gone).
 * No fixture patcher needed.
 */
static int ea_set(ntfs_inode_t *f, const char *name, const void *val,
		  size_t size)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];

	return h->set(h, NULL, NULL, (struct inode *)f, name, val, size, 0);
}

/* Same as ea_set but with the flags word passed through, so a
 * test can force XATTR_CREATE / XATTR_REPLACE. */
static int ea_set_flags(ntfs_inode_t *f, const char *name, const void *val,
			size_t size, int flags)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];

	return h->set(h, NULL, NULL, (struct inode *)f, name, val, size, flags);
}

static int ea_remove(ntfs_inode_t *f, const char *name)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];

	return h->set(h, NULL, NULL, (struct inode *)f, name, NULL, 0,
		      XATTR_REPLACE);
}

static int ea_get(ntfs_inode_t *f, const char *name, void *buf, size_t size)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];

	return h->get(h, NULL, (struct inode *)f, name, buf, size);
}

static void test_ea_final_size_validated(void)
{
	static char val4k[4096], val8k[8192], val8040[8040];
	struct vol v;
	ntfs_inode_t *f = NULL;
	char name[16], buf[8192];
	int err, i;

	printf("test_ea_final_size_validated\n");
	memset(val4k, 'A', sizeof(val4k));
	memset(val8k, 'A', sizeof(val8k));
	memset(val8040, 'A', sizeof(val8040));

	/* Each case runs on its own fixture copy: in the old build the
	 * add case sets the volume error flag (see below), which would
	 * poison the replace case on a shared mount. */

	/* Add case: 7 x 8192, then an 8040 that would push the stream
	 * past 64 KiB. */
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_ea_final_size_validated: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_ea_final_size_validated: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_create(v.root, "ea.bin", 0100644, &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_ea_final_size_validated: create failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	for (i = 0; i < 7; i++) {
		snprintf(name, sizeof(name), "user.b%d", i);
		if (ea_set(f, name, val8k, sizeof(val8k)) != 0) {
			fprintf(stderr, "SKIP test_ea_final_size_validated: setup add %d failed\n", i);
			ntfs_inode_put(f);
			vol_down(&v);
			unlink(scratch);
			return;
		}
	}
	/* New: hunk 2 rejects the add with -EFBIG before writing.
	 * Old: the add proceeds, the $EA resize to 65572 trips the
	 * $AttrDef bounds check in the write path and fails with -EIO
	 * (and sets the volume error flag). Either way the 8th EA is
	 * absent; the return code is the discriminator. */
	err = ea_set(f, "user.b7", val8040, sizeof(val8040));
	CHECK(err == -EFBIG);
	if (err != -EFBIG)
		fprintf(stderr, "FAIL ea add: set returned %d, expected -EFBIG (-27)\n", err);
	err = ea_get(f, "user.b7", buf, sizeof(buf));
	CHECK(err < 0);
	if (err >= 0)
		fprintf(stderr, "FAIL ea add: over-limit EA present (%d bytes)\n", err);
	ntfs_inode_put(f);
	f = NULL;
	vol_down(&v);
	unlink(scratch);

	/* Replace case: 15 x 4096, then replace one with 8192. The new
	 * value differs from the old one, so the identical-value early
	 * return cannot mask the check. */
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_ea_final_size_validated: no fixture (replace)\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_ea_final_size_validated: mount failed (replace)\n");
		unlink(scratch);
		return;
	}
	if (ntfs_create(v.root, "ea2.bin", 0100644, &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_ea_final_size_validated: create2 failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	for (i = 0; i < 15; i++) {
		snprintf(name, sizeof(name), "user.a%02d", i);
		if (ea_set(f, name, val4k, sizeof(val4k)) != 0) {
			fprintf(stderr, "SKIP test_ea_final_size_validated: setup replace %d failed\n", i);
			ntfs_inode_put(f);
			vol_down(&v);
			unlink(scratch);
			return;
		}
	}
	memset(val8k, 'B', sizeof(val8k));
	err = ea_set(f, "user.a00", val8k, sizeof(val8k));
	CHECK(err == -EFBIG);
	if (err != -EFBIG)
		fprintf(stderr, "FAIL ea replace: set returned %d, expected -EFBIG (-27)\n", err);
	/* The old value must still be there, intact. */
	err = ea_get(f, "user.a00", buf, sizeof(buf));
	CHECK(err == (int)sizeof(val4k));
	if (err != (int)sizeof(val4k))
		fprintf(stderr, "FAIL ea replace: old value %s (get=%d, expected 4096)\n",
			err < 0 ? "gone" : "shortened", err);
	ntfs_inode_put(f);
	vol_down(&v);
	unlink(scratch);
}

/*
 * Upstream 60038154b40e: ntfs_setxattr() updated ctime and marked
 * the inode dirty even when the operation failed. A failed
 * setxattr(2) must not change file metadata; ctime is only
 * updated on success.
 *
 * The failing set is XATTR_CREATE on an existing name (-EEXIST),
 * which needs no crafted fixture. The ctime is read straight
 * off the in-memory VFS inode. A 2s sleep between the successful
 * set and the failing one makes the discriminator robust: the
 * port's current_time() is wall-clock (ktime_get_coarse_real_ts64,
 * truncated to s_time_gran), so without the fix the failed set
 * bumps ctime to ~now, and with it ctime is untouched.
 */
static void test_ctime_untouched_on_setxattr_failure(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL;
	struct timespec64 before, after;
	int err;

	printf("test_ctime_untouched_on_setxattr_failure\n");
	if (copy_fixture("earewrite") != 0) {
		fprintf(stderr, "SKIP test_ctime_untouched_on_setxattr_failure: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_ctime_untouched_on_setxattr_failure: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_create(v.root, "ctime.bin", 0100644, &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_ctime_untouched_on_setxattr_failure: create failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	if (ea_set(f, "user.a", "A", 1) != 0) {
		fprintf(stderr, "SKIP test_ctime_untouched_on_setxattr_failure: setup set failed\n");
		ntfs_inode_put(f);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	before = ((struct inode *)f)->i_ctime;
	/* Cross a time boundary so a ctime bump is observable. */
	sleep(2);
	/* XATTR_CREATE on an existing name fails with -EEXIST. */
	err = ea_set_flags(f, "user.a", "A", 1, XATTR_CREATE);
	CHECK(err == -EEXIST);
	if (err != -EEXIST)
		fprintf(stderr, "FAIL ctime set with XATTR_CREATE: returned %d, expected -EEXIST (-17)\n", err);
	after = ((struct inode *)f)->i_ctime;
	CHECK(before.tv_sec == after.tv_sec && before.tv_nsec == after.tv_nsec);
	if (before.tv_sec != after.tv_sec || before.tv_nsec != after.tv_nsec)
		fprintf(stderr, "FAIL ctime moved on failed setxattr: %lld.%09ld -> %lld.%09ld\n",
			(long long)before.tv_sec, before.tv_nsec,
			(long long)after.tv_sec, after.tv_nsec);
	ntfs_inode_put(f);
	vol_down(&v);
	unlink(scratch);
}

/*
 * Fork-found bug (no upstream fix in the v7.1 -> v7.3 drift):
 * ntfs_set_ea() clears the HasEA flag when creating the first $EA
 * on a file that has none. The local ea_info_qsize is never updated
 * on the create path (only p_ea_info->ea_query_length is), so the
 * out: label sees 0 and calls NInoClearHasEA even though the $EA
 * was just created; ntfs_get_ea() then returns -ENODATA on the same
 * mount until remount (the inode reload sets HasEA from the on-disk
 * $EA). The fix is one line in core/ntfs/ea.c: keep the local
 * ea_info_qsize in sync with the $EA_INFORMATION just written.
 *
 * The file must come from the fixture, not ntfs_create():
 * driver-created files already carry the three hidden WSL EAs, so
 * their $EA exists and the set goes through ntfs_write_ea()
 * instead of the create path. /files/sz/0 in basic-4k.img was
 * created by mkfixtures/libntfs-3g and has no $EA (the pre-set get
 * returns -ENODATA).
 *
 * Placement matters, and this test guards it: the increment must
 * sit AFTER the $EA write, because the append branch writes the
 * new entry at offset ea_info_qsize. Incrementing earlier lands
 * the entry one entry too far and leaves a gap the lookup never
 * crosses -- the second (add-path) get below fails -ENODATA with
 * the stream one entry longer than $EA_INFORMATION claims.
 *
 * Note: on a set that fails after the query_length update the flag
 * can now be set while the stream was not written; that is the
 * failure-path hole upstream ac727d86fb84 closes (leave HasEA
 * untouched on setxattr failure), still in the port queue.
 */
static void test_ea_first_set_same_mount_get(void)
{
	static char val[64];
	struct vol v;
	ntfs_inode_t *files = NULL, *sz = NULL, *f = NULL;
	char buf[64];
	int err;

	printf("test_ea_first_set_same_mount_get\n");
	memset(val, 'C', sizeof(val));
	if (copy_fixture("hasea") != 0) {
		fprintf(stderr, "SKIP test_ea_first_set_same_mount_get: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_ea_first_set_same_mount_get: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(v.root, "files", &files) != 0 || !files ||
	    ntfs_lookup(files, "sz", &sz) != 0 || !sz ||
	    ntfs_lookup(sz, "0", &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_ea_first_set_same_mount_get: lookup failed\n");
		if (f) ntfs_inode_put(f);
		if (sz) ntfs_inode_put(sz);
		if (files) ntfs_inode_put(files);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/* Sanity: the fixture file has no $EA yet. */
	err = ea_get(f, "user.first", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	if (err != -ENODATA) {
		fprintf(stderr, "SKIP test_ea_first_set_same_mount_get: fixture file already has an EA (get=%d)\n", err);
		ntfs_inode_put(f);
		ntfs_inode_put(sz);
		ntfs_inode_put(files);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/* First $EA on a file with none: takes the create_ea_info path. */
	err = ea_set(f, "user.first", val, sizeof(val));
	CHECK(err == 0);
	if (err != 0)
		fprintf(stderr, "FAIL hasea: set returned %d, expected 0\n", err);
	/* Same mount, no remount: the discriminator. Without the fix
	 * this returns -ENODATA (-61) because HasEA was cleared. */
	err = ea_get(f, "user.first", buf, sizeof(buf));
	CHECK(err == (int)sizeof(val));
	if (err != (int)sizeof(val))
		fprintf(stderr, "FAIL hasea: same-mount get returned %d, expected %d\n",
			err, (int)sizeof(val));
	if (err == (int)sizeof(val)) {
		CHECK(memcmp(buf, val, sizeof(val)) == 0);
		if (memcmp(buf, val, sizeof(val)) != 0)
			fprintf(stderr, "FAIL hasea: same-mount get value mismatch\n");
	}
	/* A second EA on the same file takes the add path; the write
	 * offset there is ea_info_qsize, so this also guards the fix
	 * placement (see the comment above). */
	err = ea_set(f, "user.second", val, sizeof(val));
	CHECK(err == 0);
	if (err != 0)
		fprintf(stderr, "FAIL hasea: second set returned %d, expected 0\n", err);
	err = ea_get(f, "user.second", buf, sizeof(buf));
	CHECK(err == (int)sizeof(val));
	if (err != (int)sizeof(val))
		fprintf(stderr, "FAIL hasea: second get returned %d, expected %d\n",
			err, (int)sizeof(val));
	ntfs_inode_put(f);
	ntfs_inode_put(sz);
	ntfs_inode_put(files);
	f = sz = files = NULL;
	vol_down(&v);

	/* Remount: both EAs have to parse back from disk. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_ea_first_set_same_mount_get: remount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(v.root, "files", &files) != 0 || !files ||
	    ntfs_lookup(files, "sz", &sz) != 0 || !sz ||
	    ntfs_lookup(sz, "0", &f) != 0 || !f) {
		fprintf(stderr, "FAIL test_ea_first_set_same_mount_get: lookup after remount failed\n");
		failures++; checks++;
		if (f) ntfs_inode_put(f);
		if (sz) ntfs_inode_put(sz);
		if (files) ntfs_inode_put(files);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	err = ea_get(f, "user.first", buf, sizeof(buf));
	CHECK(err == (int)sizeof(val));
	if (err != (int)sizeof(val))
		fprintf(stderr, "FAIL hasea: remount get (first) returned %d, expected %d\n",
			err, (int)sizeof(val));
	err = ea_get(f, "user.second", buf, sizeof(buf));
	CHECK(err == (int)sizeof(val));
	if (err != (int)sizeof(val))
		fprintf(stderr, "FAIL hasea: remount get (second) returned %d, expected %d\n",
			err, (int)sizeof(val));
	ntfs_inode_put(f);
	ntfs_inode_put(sz);
	ntfs_inode_put(files);
	vol_down(&v);
	unlink(scratch);
}

/*
 * Upstream ada728801999 ("ntfs: return -ERANGE for undersized xattr
 * buffer"): when the value buffer passed to getxattr(2) for
 * system.dos_attrib, system.ntfs_attrib or system.ntfs_attrib_be is
 * smaller than the attribute value, ntfs_getxattr() returned
 * -ENODATA, which tells userspace the attribute does not exist. The
 * xattr API expects -ERANGE in this case, and ntfs_get_ea() in the
 * same file already returns -ERANGE for regular EAs. Two-line fix
 * in ntfs_getxattr(), ported verbatim. Driven through the VFS xattr
 * handler (ea_get); the size query (NULL buffer) still returns the
 * value size, and a sufficient buffer still returns the value.
 */
static void test_getxattr_erange(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL;
	char buf[4];
	int err;

	printf("test_getxattr_erange\n");
	if (copy_fixture("erange") != 0) {
		fprintf(stderr, "SKIP test_getxattr_erange: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_getxattr_erange: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_create(v.root, "erange.bin", 0100644, &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_getxattr_erange: create failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/* system.dos_attrib is 1 byte: a 0-byte buffer is too small. */
	err = ea_get(f, "system.dos_attrib", buf, 0);
	CHECK(err == -ERANGE);
	if (err != -ERANGE)
		fprintf(stderr, "FAIL erange: dos_attrib 0-byte get returned %d, expected -ERANGE (-34)\n", err);
	/* Size query still works, and a 1-byte buffer returns the value. */
	err = ea_get(f, "system.dos_attrib", NULL, 0);
	CHECK(err == 1);
	if (err != 1)
		fprintf(stderr, "FAIL erange: dos_attrib size query returned %d, expected 1\n", err);
	err = ea_get(f, "system.dos_attrib", buf, sizeof(buf));
	CHECK(err == 1);
	if (err != 1)
		fprintf(stderr, "FAIL erange: dos_attrib full get returned %d, expected 1\n", err);
	/* system.ntfs_attrib[_be] are 4 bytes: a 2-byte buffer is too small. */
	err = ea_get(f, "system.ntfs_attrib", buf, 2);
	CHECK(err == -ERANGE);
	if (err != -ERANGE)
		fprintf(stderr, "FAIL erange: ntfs_attrib 2-byte get returned %d, expected -ERANGE (-34)\n", err);
	err = ea_get(f, "system.ntfs_attrib_be", buf, 2);
	CHECK(err == -ERANGE);
	if (err != -ERANGE)
		fprintf(stderr, "FAIL erange: ntfs_attrib_be 2-byte get returned %d, expected -ERANGE (-34)\n", err);
	err = ea_get(f, "system.ntfs_attrib", NULL, 0);
	CHECK(err == 4);
	if (err != 4)
		fprintf(stderr, "FAIL erange: ntfs_attrib size query returned %d, expected 4\n", err);
	err = ea_get(f, "system.ntfs_attrib", buf, sizeof(buf));
	CHECK(err == 4);
	if (err != 4)
		fprintf(stderr, "FAIL erange: ntfs_attrib full get returned %d, expected 4\n", err);
	ntfs_inode_put(f);
	vol_down(&v);
	unlink(scratch);
}

/*
 * Upstream 1923eeffa63e ("ntfs: propagate folio errors"):
 * __ntfs_inode_non_resident_attr_pwrite() replaced an
 * __filemap_get_folio() failure with -ENOMEM instead of returning
 * the folio's own error (the adjacent partial-page branch already
 * propagates PTR_ERR correctly). One line, ported verbatim.
 *
 * The failure itself is not reproducible through the public API:
 * the folio allocator has no fault-injection hook, and the only
 * discriminating error is -EINVAL from a destroyed mapping, which
 * is unreachable for a live attribute inode (attribute inodes are
 * internal -- ntfs_attr_iget and ntfs_inode_attr_pwrite live in
 * core/ntfs/inode.h, which tests cannot include). Per the round-8
 * precedent, the propagation is therefore proven by the verbatim
 * one-line diff. What this test does prove is the branch the fix
 * sits in: a full-page (count == PAGE_SIZE) write to a non-resident
 * attribute takes the FGP_CREAT branch. It drives that branch
 * through the EA append path -- a first EA with an 8192-byte
 * value makes the $EA non-resident (see
 * test_attr_add_enospc_fallback), and the second
 * EA is sized so its record is exactly one page
 * (new_ea_size = ALIGN(9 + name_len + val_size, 4) = PAGE_SIZE
 * for name "user.pg" and val_size PAGE_SIZE - 16) -- and asserts
 * the data lands byte-for-byte, same-mount and after remount.
 *
 * FORK-FOUND (fixed in this commit, no upstream fix in the
 * v7.1->v7.3 drift): the first EA's record is 8212 bytes, so the
 * append lands at pos 8212, unaligned. The pwrite used to assume
 * count == PAGE_SIZE implies a page-aligned pos and wrote at
 * folio offset 0 unconditionally, so the data landed 20 bytes
 * early and the entry tail was never written -- the same-mount
 * get returned -ENODATA and the stream was corrupt. The fix only
 * takes the FGP_CREAT full-page path when the write covers a
 * whole folio (count == PAGE_SIZE and pos page-aligned).
 */
static void test_folio_fullpage_write(void)
{
	static char val8k[8192];
	static char valpg[4096];
	struct vol v;
	ntfs_inode_t *files = NULL, *sz = NULL, *f = NULL;
	char buf[8192];
	int err;

	printf("test_folio_fullpage_write\n");
	memset(val8k, 'B', sizeof(val8k));
	memset(valpg, 'P', sizeof(valpg));
	if (copy_fixture("folio") != 0) {
		fprintf(stderr, "SKIP test_folio_fullpage_write: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_folio_fullpage_write: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(v.root, "files", &files) != 0 || !files ||
	    ntfs_lookup(files, "sz", &sz) != 0 || !sz ||
	    ntfs_lookup(sz, "0", &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_folio_fullpage_write: lookup failed\n");
		if (f) ntfs_inode_put(f);
		if (sz) ntfs_inode_put(sz);
		if (files) ntfs_inode_put(files);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/* First EA (8 KiB) makes the $EA non-resident. Its record is
	 * 8212 bytes, so the second EA's append lands at pos 8212 --
	 * deliberately NOT page-aligned: see the FORK-FOUND note in
	 * the test header. */
	err = ea_set(f, "user.big", val8k, sizeof(val8k));
	CHECK(err == 0);
	if (err != 0) {
		fprintf(stderr, "SKIP test_folio_fullpage_write: setup set failed (%d)\n", err);
		ntfs_inode_put(f);
		ntfs_inode_put(sz);
		ntfs_inode_put(files);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/* Second EA: record is exactly one page, so the append write
	 * takes the FGP_CREAT branch in
	 * __ntfs_inode_non_resident_attr_pwrite(). */
	err = ea_set(f, "user.pg", valpg, PAGE_SIZE - 16);
	CHECK(err == 0);
	if (err != 0)
		fprintf(stderr, "FAIL folio: page-sized set returned %d, expected 0\n", err);
	err = ea_get(f, "user.pg", buf, sizeof(buf));
	CHECK(err == (int)(PAGE_SIZE - 16));
	if (err != (int)(PAGE_SIZE - 16))
		fprintf(stderr, "FAIL folio: same-mount get returned %d, expected %d\n",
			err, (int)(PAGE_SIZE - 16));
	if (err == (int)(PAGE_SIZE - 16)) {
		CHECK(memcmp(buf, valpg, PAGE_SIZE - 16) == 0);
		if (memcmp(buf, valpg, PAGE_SIZE - 16) != 0)
			fprintf(stderr, "FAIL folio: same-mount get value mismatch\n");
	}
	ntfs_inode_put(f);
	ntfs_inode_put(sz);
	ntfs_inode_put(files);
	f = sz = files = NULL;
	vol_down(&v);

	/* Remount: the page must have reached the disk. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_folio_fullpage_write: remount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(v.root, "files", &files) != 0 || !files ||
	    ntfs_lookup(files, "sz", &sz) != 0 || !sz ||
	    ntfs_lookup(sz, "0", &f) != 0 || !f) {
		fprintf(stderr, "FAIL test_folio_fullpage_write: lookup after remount failed\n");
		failures++; checks++;
		if (f) ntfs_inode_put(f);
		if (sz) ntfs_inode_put(sz);
		if (files) ntfs_inode_put(files);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	err = ea_get(f, "user.pg", buf, sizeof(buf));
	CHECK(err == (int)(PAGE_SIZE - 16));
	if (err != (int)(PAGE_SIZE - 16))
		fprintf(stderr, "FAIL folio: remount get returned %d, expected %d\n",
			err, (int)(PAGE_SIZE - 16));
	if (err == (int)(PAGE_SIZE - 16)) {
		CHECK(memcmp(buf, valpg, PAGE_SIZE - 16) == 0);
		if (memcmp(buf, valpg, PAGE_SIZE - 16) != 0)
			fprintf(stderr, "FAIL folio: remount get value mismatch\n");
	}
	ntfs_inode_put(f);
	ntfs_inode_put(sz);
	ntfs_inode_put(files);
	vol_down(&v);
	unlink(scratch);
}

/*
 * Upstream 9cc5761b8f28 + 67aded1da114 + 5c32f0b8d791 (invalidate_lock /
 * size extension): extending a file must expose zeroes in the region
 * past the old EOF, in memory and after a remount, and fallocate()
 * past the old EOF must do the same for the gap. The stale bytes are
 * planted the honest way: a full page of 0xAB is written and synced,
 * so the on-disk cluster holds 0xAB past offset 100, and the file is
 * then shrunk to 100 (which clamps initialized_size to 100).
 *
 * Honest note on what this test can and cannot prove in this port:
 * the old code passed it too -- it zeroed the straddle through
 * ntfs_vfs_zero_range(), which marks the folio dirty. What changed
 * is the mechanism: truncate_pagecache() + pagecache_isize_extended()
 * (zero + dirty in the cache, no device round trip) instead of the
 * zero_range epilogue, plus invalidate_lock around both resizes.
 * The invalidate_lock half has no discriminating test here: the port
 * has no mmap fault path and no shared taker of invalidate_lock, so
 * the lock is unobservable (same situation as the 4dc8f4ee2d46 /
 * 8c5dc7587fdd ports). The zeroing half is pinned where it can be
 * told apart -- the pagecache unit test test_isize_extended() fails
 * if the zero or the dirty mark is dropped -- and this test pins the
 * end-to-end behaviour of the new path, in memory and after a
 * remount. No fsck_clean on the fallocate file: it is only read back.
 */
static void test_size_extension_zeroes(void)
{
	static unsigned char page[4096];
	static unsigned char back[13096];
	struct vol v;
	ntfs_inode_t *f = NULL, *g = NULL;
	size_t i;
	int bad;

	printf("test_size_extension_zeroes\n");
	memset(page, 0xAB, sizeof(page));
	if (copy_fixture("size-extend") != 0) {
		fprintf(stderr, "SKIP test_size_extension_zeroes: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_size_extension_zeroes: mount failed\n");
		unlink(scratch);
		return;
	}

	/* --- setattr extension -------------------------------------- */
	CHECK(ntfs_create(v.root, "ext.bin", 0100644, &f) == 0);
	if (!f) goto out;
	CHECK(ntfs_write(f, page, sizeof(page), 0) == (ssize_t)sizeof(page));
	CHECK(ntfs_fsync(f, false) == 0);
	CHECK(ntfs_truncate(f, 100) == 0);
	CHECK(ntfs_truncate(f, 5000) == 0);
	CHECK(ntfs_read(f, back, 5000, 0) == 5000);
	bad = 0;
	for (i = 0; i < 100; i++)
		if (back[i] != 0xAB) bad++;
	for (i = 100; i < 5000; i++)
		if (back[i] != 0) bad++;
	CHECK_MSG(!bad, "setattr extension: %d bytes wrong in [0,5000)", bad);
	CHECK(ntfs_fsync(f, false) == 0);
	ntfs_inode_put(f);
	f = NULL;
	vol_down(&v);
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "FAIL test_size_extension_zeroes: remount failed\n");
		failures++;
		unlink(scratch);
		return;
	}
	CHECK(ntfs_lookup(v.root, "ext.bin", &f) == 0);
	if (!f) goto out;
	CHECK(ntfs_read(f, back, 5000, 0) == 5000);
	bad = 0;
	for (i = 0; i < 100; i++)
		if (back[i] != 0xAB) bad++;
	for (i = 100; i < 5000; i++)
		if (back[i] != 0) bad++;
	CHECK_MSG(!bad, "setattr extension after remount: %d bytes wrong in [0,5000)", bad);

	/* --- fallocate gap ------------------------------------------ */
	CHECK(ntfs_create(v.root, "fal.bin", 0100644, &g) == 0);
	if (!g) goto out;
	CHECK(ntfs_write(g, page, sizeof(page), 0) == (ssize_t)sizeof(page));
	CHECK(ntfs_fsync(g, false) == 0);
	CHECK(ntfs_truncate(g, 100) == 0);
	CHECK(ntfs_fallocate(g, 9000, 4096, false) == 0);
	CHECK(ntfs_read(g, back, 13096, 0) == 13096);
	bad = 0;
	for (i = 0; i < 100; i++)
		if (back[i] != 0xAB) bad++;
	for (i = 100; i < 13096; i++)
		if (back[i] != 0) bad++;
	CHECK_MSG(!bad, "fallocate gap: %d bytes wrong in [0,13096)", bad);

out:
	if (g) ntfs_inode_put(g);
	if (f) ntfs_inode_put(f);
	vol_down(&v);
	unlink(scratch);
}

/*
 * Upstream 56cc42a7b387 ("ntfs: return errors from ntfs_attr_readall"):
 * ntfs_attr_readall() returned NULL on every failure -- attribute
 * lookup, allocation and read -- so every caller lost the errno and
 * substituted its own: ntfs_get_ea() reported -ENODATA for a failed
 * $EA read, ntfs_listxattr() reported an empty list, and the reparse
 * parser treated an allocation/I/O error as "no reparse data". The
 * fix returns ERR_PTR() with the original error, and every caller
 * propagates it (ntfs_get_ea / ntfs_set_ea / ntfs_listxattr in ea.c,
 * ntfs_ibm_get_free in index.c, the two reparse.c sites; the
 * port-only readlink fallback in core/vfs/api.c normalises the
 * ERR_PTR to NULL because its out: path kvfrees the pointer).
 *
 * The failure is produced by hand, the way a crafted image would:
 * a file with one 8 KiB EA has a non-resident $EA stream (an 8.2 KiB
 * stream cannot fit in the MFT record), and
 * tools/mkfixtures/patch_oob_ea.py rewrites its first run to start
 * past the end of the volume, so the pread inside readall fails
 * with -EIO (the runlist decoder refuses the out-of-volume LCN).
 * Without the fix the get returns -ENODATA; with it, -EIO. The set
 * path propagates too: replacing the EA must fail with the read
 * error instead of silently dropping the stream. No fsck_clean:
 * the image is deliberately corrupt by design.
 */
static void test_readall_error_propagates(void)
{
	static char val8k[8192];
	struct vol v;
	ntfs_inode_t *f = NULL;
	uint64_t mft_no;
	char cmd[2048], out[256];
	const char *py = getenv("NTFS_PATCH_OOB_EA");
	char buf[8192];
	int err;
	FILE *p;
	int rc;

	printf("test_readall_error_propagates\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_readall_error_propagates: NTFS_PATCH_OOB_EA not set\n");
		return;
	}
	memset(val8k, 'A', sizeof(val8k));
	if (copy_fixture("readall-ea") != 0) {
		fprintf(stderr, "SKIP test_readall_error_propagates: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_readall_error_propagates: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_create(v.root, "ea3.bin", 0100644, &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_readall_error_propagates: create failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	mft_no = ntfs_inode_number(f);
	if (ea_set(f, "user.big", val8k, sizeof(val8k)) != 0) {
		fprintf(stderr, "SKIP test_readall_error_propagates: setup set failed\n");
		ntfs_inode_put(f);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/* The EA reads back before patching, so a failure after the
	 * patch is the patch's doing, not the setup's. */
	err = ea_get(f, "user.big", buf, sizeof(buf));
	if (err != 8192) {
		fprintf(stderr, "SKIP test_readall_error_propagates: setup get returned %d\n", err);
		ntfs_inode_put(f);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	CHECK(ntfs_volume_sync(v.vol) == 0);
	ntfs_inode_put(f);
	f = NULL;
	vol_down(&v);

	/* Rewrite the $EA run out of the volume, on disk. */
	snprintf(cmd, sizeof(cmd), "python3 %s %s %llu",
		 py, scratch, (unsigned long long)mft_no);
	p = popen(cmd, "r");
	if (!p || !fgets(out, sizeof(out), p)) {
		fprintf(stderr, "FAIL patch_oob_ea.py produced no output\n");
		failures++; checks++;
		if (p) pclose(p);
		unlink(scratch);
		return;
	}
	rc = pclose(p);
	CHECK(rc == 0);
	{
		long nr_clusters, cs, old_lcn, old_len, new_lcn, new_len;
		CHECK(sscanf(out, "%ld %ld %ld %ld %ld %ld", &nr_clusters, &cs,
			     &old_lcn, &old_len, &new_lcn, &new_len) == 6);
		CHECK(new_lcn >= nr_clusters);
		CHECK(new_len == old_len);
	}

	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_readall_error_propagates: remount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(v.root, "ea3.bin", &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_readall_error_propagates: lookup failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/* New: the $EA read fails with -EIO and the real error reaches
	 * the caller. Old: readall returned NULL and the get reported
	 * -ENODATA, as if the EA did not exist -- the get is the
	 * discriminator. The set assertion guards the new behaviour
	 * (it returns -EIO in the old build too, via the create path
	 * failing, so it does not discriminate on its own). */
	err = ea_get(f, "user.big", buf, sizeof(buf));
	CHECK(err == -EIO);
	if (err != -EIO)
		fprintf(stderr, "FAIL ea get on corrupt $EA: returned %d, expected -EIO (-5)\n", err);
	/* The set path propagates too: replacing the EA must fail with
	 * the read error instead of silently dropping the stream. */
	err = ea_set(f, "user.big", val8k, sizeof(val8k));
	CHECK(err == -EIO);
	if (err != -EIO)
		fprintf(stderr, "FAIL ea set on corrupt $EA: returned %d, expected -EIO (-5)\n", err);
	ntfs_inode_put(f);
	vol_down(&v);
	unlink(scratch);
}

/*
 * Upstream ac727d86fb84: the ntfs_set_ea() exit path updated the
 * HasEA flag unconditionally, so an error before ea_info_qsize
 * was set cleared the flag and hid existing on-disk EAs until
 * the inode was evicted. The flag must only be updated on
 * success.
 *
 * Same OOB-$EA fixture as test_readall_error_propagates: after
 * the patch, a set fails on the $EA read with -EIO while
 * ea_info_qsize is still 0. The discriminator is the get that
 * follows it: with the old code the failed set cleared HasEA,
 * so the get reports -ENODATA (as if no EA existed); with the
 * fix the flag is untouched and the get reaches the $EA read
 * and reports -EIO.
 */
static void test_hasea_untouched_on_set_failure(void)
{
	static char val8k[8192];
	struct vol v;
	ntfs_inode_t *f = NULL;
	uint64_t mft_no;
	char cmd[2048], out[256];
	const char *py = getenv("NTFS_PATCH_OOB_EA");
	char buf[8192];
	int err;
	FILE *p;
	int rc;

	printf("test_hasea_untouched_on_set_failure\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_hasea_untouched_on_set_failure: NTFS_PATCH_OOB_EA not set\n");
		return;
	}
	memset(val8k, 'A', sizeof(val8k));
	if (copy_fixture("readall-ea") != 0) {
		fprintf(stderr, "SKIP test_hasea_untouched_on_set_failure: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_hasea_untouched_on_set_failure: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_create(v.root, "ea3.bin", 0100644, &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_hasea_untouched_on_set_failure: create failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	mft_no = ntfs_inode_number(f);
	if (ea_set(f, "user.big", val8k, sizeof(val8k)) != 0) {
		fprintf(stderr, "SKIP test_hasea_untouched_on_set_failure: setup set failed\n");
		ntfs_inode_put(f);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	err = ea_get(f, "user.big", buf, sizeof(buf));
	if (err != 8192) {
		fprintf(stderr, "SKIP test_hasea_untouched_on_set_failure: setup get returned %d\n", err);
		ntfs_inode_put(f);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	CHECK(ntfs_volume_sync(v.vol) == 0);
	ntfs_inode_put(f);
	f = NULL;
	vol_down(&v);

	/* Rewrite the $EA run out of the volume, on disk. */
	snprintf(cmd, sizeof(cmd), "python3 %s %s %llu",
		 py, scratch, (unsigned long long)mft_no);
	p = popen(cmd, "r");
	if (!p || !fgets(out, sizeof(out), p)) {
		fprintf(stderr, "FAIL patch_oob_ea.py produced no output\n");
		failures++; checks++;
		if (p) pclose(p);
		unlink(scratch);
		return;
	}
	rc = pclose(p);
	CHECK(rc == 0);

	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_hasea_untouched_on_set_failure: remount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(v.root, "ea3.bin", &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_hasea_untouched_on_set_failure: lookup failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/* The set fails on the $EA read (-EIO) with ea_info_qsize
	 * still 0. Old: the exit path clears HasEA. New: the flag
	 * is left alone. */
	err = ea_set(f, "user.other", "x", 1);
	CHECK(err == -EIO);
	if (err != -EIO)
		fprintf(stderr, "FAIL ea set on corrupt $EA: returned %d, expected -EIO (-5)\n", err);
	/* The get is the discriminator. Old: -ENODATA (HasEA was
	 * cleared, so the get bails before touching the disk). New:
	 * -EIO (HasEA is intact, so the get reaches the $EA read
	 * and reports the real error). */
	err = ea_get(f, "user.big", buf, sizeof(buf));
	CHECK(err == -EIO);
	if (err != -EIO)
		fprintf(stderr, "FAIL ea get after failed set: returned %d, expected -EIO (-5)\n", err);
	ntfs_inode_put(f);
	vol_down(&v);
	unlink(scratch);
}

/*
 * Upstream 8efe00b098b5 + ba1b61ddaa76: ntfs_resident_attr_record_add()
 * collapsed every failure to -EIO at its put_err_out label, and
 * ntfs_non_resident_attr_record_add() returned the literal -1
 * (propagated as -EPERM to userspace). Both now return err.
 *
 * The resident collapse defeated the resident-to-non-resident
 * fallback in ntfs_attr_add(), which relies on seeing -ENOSPC to
 * convert the attribute when the MFT record has no room. The
 * trigger is a first EA on a file with no $EA at all: ntfs_set_ea()
 * calls ntfs_attr_add(AT_EA, ..., new_ea_size) with the value, and
 * for an 8 KiB value the resident record (~8.2 KiB) fits in no
 * record -- not even a fresh extent -- so the resident add fails
 * -ENOSPC and the fallback must convert it to non-resident.
 * Without the fix the set fails with -EIO; with it, it succeeds
 * and the EA reads back byte-for-byte after a remount (same-mount
 * read-back is broken by a separate HasEA bug, see below).
 *
 * The file must come from the fixture, not ntfs_create(): driver-
 * created files already carry the three hidden WSL EAs, so their
 * $EA exists and the set goes through ntfs_write_ea() instead.
 * /files/sz/0 in basic-4k.img was created by mkfixtures/libntfs-3g
 * and has no $EA (the get returns -ENODATA before the set).
 * No fsck_clean: the image is driver-modified scratch, and the
 * remount read-back is the assertion that matters.
 *
 * The non-resident hunk (ba1b61ddaa76) has no behavioural test:
 * the non-resident record is ~80 bytes and ntfs_attr_add only
 * calls it on a record it already checked has room, so its
 * put_err_out is unreachable through the public API; it is proven
 * by the verbatim one-line diff, per the round-8 precedent.
 */
static void test_attr_add_enospc_fallback(void)
{
	static char val8k[8192];
	struct vol v;
	ntfs_inode_t *files = NULL, *sz = NULL, *f = NULL;
	char buf[8192];
	int err;

	printf("test_attr_add_enospc_fallback\n");
	memset(val8k, 'B', sizeof(val8k));
	if (copy_fixture("attr-add-fallback") != 0) {
		fprintf(stderr, "SKIP test_attr_add_enospc_fallback: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_attr_add_enospc_fallback: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(v.root, "files", &files) != 0 || !files ||
	    ntfs_lookup(files, "sz", &sz) != 0 || !sz ||
	    ntfs_lookup(sz, "0", &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_attr_add_enospc_fallback: lookup failed\n");
		if (f) ntfs_inode_put(f);
		if (sz) ntfs_inode_put(sz);
		if (files) ntfs_inode_put(files);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/* Sanity: the fixture file has no $EA yet. */
	err = ea_get(f, "user.big", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	if (err != -ENODATA) {
		fprintf(stderr, "SKIP test_attr_add_enospc_fallback: fixture file already has an EA (get=%d)\n", err);
		ntfs_inode_put(f);
		ntfs_inode_put(sz);
		ntfs_inode_put(files);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/* New: the resident add fails -ENOSPC and the fallback converts
	 * the $EA to non-resident. Old: the collapse turns it into -EIO
	 * and the set fails. */
	err = ea_set(f, "user.big", val8k, sizeof(val8k));
	CHECK(err == 0);
	if (err != 0)
		fprintf(stderr, "FAIL ea set with 8 KiB value: returned %d, expected 0\n", err);
	/* Same-mount get: this was broken by the HasEA bug (see
	 * test_ea_first_set_same_mount_get) and is fixed with it --
	 * the 8 KiB $EA is non-resident, so this also covers the
	 * non-resident same-mount path. */
	err = ea_get(f, "user.big", buf, sizeof(buf));
	CHECK(err == (int)sizeof(val8k));
	if (err != (int)sizeof(val8k))
		fprintf(stderr, "FAIL ea same-mount get with 8 KiB value: returned %d, expected %d\n",
			err, (int)sizeof(val8k));
	ntfs_inode_put(f);
	ntfs_inode_put(sz);
	ntfs_inode_put(files);
	f = sz = files = NULL;
	vol_down(&v);

	/* Remount: the non-resident $EA has to parse back. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_attr_add_enospc_fallback: remount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(v.root, "files", &files) != 0 || !files ||
	    ntfs_lookup(files, "sz", &sz) != 0 || !sz ||
	    ntfs_lookup(sz, "0", &f) != 0 || !f) {
		fprintf(stderr, "FAIL test_attr_add_enospc_fallback: lookup after remount failed\n");
		failures++; checks++;
		if (f) ntfs_inode_put(f);
		if (sz) ntfs_inode_put(sz);
		if (files) ntfs_inode_put(files);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	err = ea_get(f, "user.big", buf, sizeof(buf));
	CHECK(err == 8192);
	if (err == 8192)
		CHECK(memcmp(buf, val8k, sizeof(val8k)) == 0);
	if (err != 8192)
		fprintf(stderr, "FAIL ea get after remount: returned %d, expected 8192\n", err);
	ntfs_inode_put(f);
	ntfs_inode_put(sz);
	ntfs_inode_put(files);
	vol_down(&v);
	unlink(scratch);
}

/*
 * Upstream 5b6eedd7cc29: ntfs_icx_ib_sync_write() called
 * post_write_mst_fixup() when ntfs_ib_write() returned an error,
 * intending to restore the buffer after a failed write. But
 * ntfs_ib_write() also returns an error when pre_write_mst_fixup()
 * validation fails on an invalid index_block, and post_write assumes
 * the block is valid and does no boundary checks. With usa_count = 0
 * the count underflows to 0xffff and post_write walks ~33 MB past the
 * 4 KiB buffer (KASAN slab-out-of-bounds in the upstream report). The
 * fix moves the post_write call into ntfs_ib_write(), after the
 * pwrite, so it only runs when pre_write succeeded.
 *
 * The crafted block still reads fine: post_read_mst_fixup() treats an
 * invalid USA as "not protected" and returns 0, so the directory loads
 * and a setattr + fsync on an existing root directory reaches the sync
 * write (fsync -> __ntfs_write_inode -> ntfs_inode_sync_filename ->
 * ntfs_icx_ib_sync_write). The trigger must use an EXISTING entry:
 * creating a file first does not work -- the create's own index write
 * fails at pre_write and is swallowed, so the entry never lands on
 * disk and the fsync-time index lookup returns -ENOENT before any
 * sync write. Setting the directory's crtime (to its current value)
 * sets FileNameDirty, which is what makes __ntfs_write_inode call
 * sync_filename at all; the entry is on disk, so the lookup finds it
 * and the sync write runs on the crafted block. The trigger runs in a
 * forked child: without the fix the child dies with SIGSEGV in
 * post_write; with the fix it exits cleanly. __ntfs_write_inode()
 * ignores sync_filename's return, so fsync reports 0 either way --
 * survival, not the return value, is the assertion. The parent CHECKs
 * the wait status, so the suite survives the negative control.
 * Fixture patcher tools/mkfixtures/patch_ib_usa.py sets usa_count = 0
 * on the root's single INDX block. No fsck_clean: the image is
 * deliberately corrupt.
 */
static void test_ib_sync_write_no_post_fixup(void)
{
	const char *py = getenv("NTFS_PATCH_IB_USA");
	char cmd[PATH_MAX * 2 + 256];
	pid_t pid;
	int rc, st;

	printf("test_ib_sync_write_no_post_fixup\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_ib_sync_write_no_post_fixup: NTFS_PATCH_IB_USA not set\n");
		return;
	}
	if (copy_fixture("ibus") != 0) {
		fprintf(stderr, "SKIP test_ib_sync_write_no_post_fixup: no fixture\n");
		return;
	}
	snprintf(cmd, sizeof(cmd), "python3 %s %s >/dev/null 2>&1", py, scratch);
	rc = system(cmd);
	if (rc != 0) {
		fprintf(stderr, "SKIP test_ib_sync_write_no_post_fixup: patcher failed (rc %d)\n", rc);
		unlink(scratch);
		return;
	}
	pid = fork();
	if (pid < 0) {
		fprintf(stderr, "SKIP test_ib_sync_write_no_post_fixup: fork failed\n");
		unlink(scratch);
		return;
	}
	if (pid == 0) {
		/* Child: mount, look up the existing "ads" directory, set
		 * its crtime to its current value (sets FileNameDirty with
		 * no on-disk change), fsync it. With the fix the sync write
		 * fails cleanly with -EIO inside and the child exits;
		 * without it post_write_mst_fixup() runs on the invalid
		 * block and the child segfaults. "ads" is used (not
		 * "links"): the crafted block's sector ends are never
		 * restored on read, so an entry whose mref spans a sector
		 * end ("links" at 1528, sequence bytes at 1534-1535) reads
		 * back the USN 0xa instead of its true sequence 1 and the
		 * lookup fails with stale-reference -EIO; "ads" (entry at
		 * 1240) does not span one. */
		struct vol v;
		ntfs_inode_t *d = NULL;
		struct ntfs_attr at;

		if (vol_up(&v, 022, 022, 501, 20))
			_exit(2);
		if (ntfs_lookup(v.root, "ads", &d) != 0 || !d)
			_exit(3);
		if (ntfs_getattr(d, &at) != 0)
			_exit(4);
		if (ntfs_setattr(d, &at, NTFS_SETATTR_CRTIME) != 0)
			_exit(5);
		/* __ntfs_write_inode() calls ntfs_inode_sync_filename()
		 * but ignores its return, so fsync reports 0 even when
		 * the index sync write fails: survival is the assertion
		 * here, not the return value. */
		(void)ntfs_fsync(d, false);
		ntfs_inode_put(d);
		vol_down(&v);
		_exit(0);
	}
	if (waitpid(pid, &st, 0) < 0) {
		fprintf(stderr, "FAIL ib sync write: waitpid failed\n");
		CHECK(0);
		unlink(scratch);
		return;
	}
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
	if (WIFSIGNALED(st))
		fprintf(stderr, "FAIL ib sync write: child killed by signal %d (expected clean exit)\n", WTERMSIG(st));
	else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
		fprintf(stderr, "FAIL ib sync write: child exit status %d (expected 0)\n", WEXITSTATUS(st));
	unlink(scratch);
}

/* ---- 18. DT_UNKNOWN on readdir lookup failure (upstream 3d3de2aee17d) --- */

/*
 * Upstream 3d3de2aee17d: ntfs_reparse_tag_dt_types() returned PTR_ERR(vi)
 * when ntfs_iget() failed, but its return type is unsigned int and the
 * caller in dir.c passes the value straight to dir_emit() as d_type, so
 * a stale or corrupt MFT reference in a directory index made readdir
 * report a garbage d_type to userspace. The fix returns DT_UNKNOWN.
 *
 * The readdir callback in this harness maps every unknown type to
 * NTFS_ITEM_OTHER, so the garbage is not observable through
 * ntfs_readdir() -- the function itself is the boundary under test.
 * Two cases: a record number far past the fixture's $MFT (ntfs_iget
 * fails) must return DT_UNKNOWN; a real symlink's record must still
 * return DT_LNK, so the test is not vacuous.
 */
static void test_reparse_dt_unknown_on_lookup_failure(void)
{
	struct vol v;
	ntfs_inode_t *l = NULL;
	unsigned int dt;
	uint64_t ino;

	printf("test_reparse_dt_unknown_on_lookup_failure\n");
	if (copy_fixture("dtunknown") != 0) {
		fprintf(stderr, "SKIP test_reparse_dt_unknown_on_lookup_failure: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_reparse_dt_unknown_on_lookup_failure: mount failed\n");
		unlink(scratch);
		return;
	}
	/* Positive control first: a real symlink still types as DT_LNK.
	 * (It must come before the bogus-mref call below: a failed
	 * ntfs_iget leaves the volume error flag set, and later creates
	 * on the same mount fail.) */
	CHECK(ntfs_symlink(v.root, "lnk", "t.txt", &l) == 0);
	if (l) {
		ino = ntfs_inode_number(l);
		ntfs_inode_put(l);
		l = NULL;
		dt = ntfs_reparse_tag_dt_types(((struct ntfs_volume_handle_test *)v.vol)->vol, ino);
		CHECK(dt == DT_LNK);
		if (dt != DT_LNK)
			fprintf(stderr, "FAIL dt-unknown: real symlink returned %u, expected DT_LNK (%d)\n", dt, DT_LNK);
	}
	/* A record number far past the fixture's $MFT: ntfs_iget fails. */
	dt = ntfs_reparse_tag_dt_types(((struct ntfs_volume_handle_test *)v.vol)->vol, 1000000);
	CHECK(dt == DT_UNKNOWN);
	if (dt != DT_UNKNOWN)
		fprintf(stderr, "FAIL dt-unknown: lookup failure returned %u, expected DT_UNKNOWN (0)\n", dt);
	vol_down(&v);
	unlink(scratch);
}

/* ---- 19. Reserved $LX* xattrs rejected (upstream ea6a67ef6445) --- */

/*
 * Upstream ea6a67ef6445: setxattr of the reserved $LXUID, $LXGID,
 * $LXMOD and $LXDEV names is rejected from userspace unless the
 * caller has CAP_SYS_ADMIN -- otherwise anyone could forge the WSL
 * uid/gid/mode/device metadata the driver trusts on read. The port
 * has no credential plumbing (see ntfs_caller_is_privileged() in
 * core/ntfs/ea.c), so every handler caller is unprivileged and all
 * four names are rejected with -EPERM. Internal WSL creation
 * bypasses the handler (ntfs_ea_set_wsl_inode() calls ntfs_set_ea()
 * directly), so it is unaffected.
 */
static void test_reserved_lxattr_rejected(void)
{
	static const char *reserved[] = { "$LXUID", "$LXGID", "$LXMOD", "$LXDEV" };
	static char val[4] = { 1, 0, 0, 0 };
	struct vol v;
	ntfs_inode_t *f = NULL;
	char buf[16], orig[4][4];
	int err, i;

	printf("test_reserved_lxattr_rejected\n");
	if (copy_fixture("lxreject") != 0) {
		fprintf(stderr, "SKIP test_reserved_lxattr_rejected: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_reserved_lxattr_rejected: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_create(v.root, "lx.bin", 0100644, &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_reserved_lxattr_rejected: create failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	for (i = 0; i < 4; i++) {
		/*
		 * Creation already wrote $LXUID/$LXGID/$LXMOD (the
		 * driver persists uid/gid/mode in them via
		 * ntfs_ea_set_wsl_inode(); $LXDEV only exists on
		 * device files). A rejected set must leave the stored
		 * value untouched, so record it first and compare
		 * after.
		 */
		err = ea_get(f, reserved[i], buf, sizeof(buf));
		if (!strcmp(reserved[i], "$LXDEV")) {
			CHECK(err == -ENODATA);
			if (err != -ENODATA)
				fprintf(stderr, "FAIL lx-reject: pre-set get %s returned %d, expected -ENODATA (-61)\n",
					reserved[i], err);
		} else {
			CHECK(err == 4);
			if (err != 4) {
				fprintf(stderr, "FAIL lx-reject: pre-set get %s returned %d, expected 4\n",
					reserved[i], err);
				continue;
			}
			memcpy(orig[i], buf, sizeof(orig[i]));
		}
		err = ea_set(f, reserved[i], val, sizeof(val));
		CHECK(err == -EPERM);
		if (err != -EPERM)
			fprintf(stderr, "FAIL lx-reject: set %s returned %d, expected -EPERM (-1)\n",
				reserved[i], err);
		err = ea_get(f, reserved[i], buf, sizeof(buf));
		if (!strcmp(reserved[i], "$LXDEV")) {
			CHECK(err == -ENODATA);
			if (err != -ENODATA)
				fprintf(stderr, "FAIL lx-reject: post-set get %s returned %d, expected -ENODATA (-61)\n",
					reserved[i], err);
		} else {
			CHECK(err == 4);
			if (err == 4)
				CHECK(memcmp(buf, orig[i], sizeof(orig[i])) == 0);
			if (err != 4 || memcmp(buf, orig[i], sizeof(orig[i])) != 0)
				fprintf(stderr, "FAIL lx-reject: %s changed after rejected set\n",
					reserved[i]);
		}
	}
	/* A non-reserved name still goes through. */
	err = ea_set(f, "user.test", val, sizeof(val));
	CHECK(err == 0);
	if (err != 0)
		fprintf(stderr, "FAIL lx-reject: set user.test returned %d, expected 0\n", err);
	err = ea_get(f, "user.test", buf, sizeof(buf));
	CHECK(err == (int)sizeof(val));
	if (err == (int)sizeof(val))
		CHECK(memcmp(buf, val, sizeof(val)) == 0);
	ntfs_inode_put(f);
	vol_down(&v);
	unlink(scratch);
}

/* ---- 20. Attrlist updates fail when the superblock is inactive
 * (upstream 0ebe8f625ab0) --- */

/*
 * Upstream 0ebe8f625ab0: generic_shutdown_super() clears SB_ACTIVE
 * before evicting cached inodes. An attrlist update during teardown
 * would iget the $ATTRIBUTE_LIST fake inode while it is I_FREEING
 * and self-deadlock in find_inode(). The guard returns -EIO once
 * SB_ACTIVE is clear, so teardown aborts the update instead of
 * waiting on the inode it is evicting.
 *
 * The test drives ntfs_attrlist_update() directly on a file with
 * an attribute list (grown by hard-linking until the 1024-byte
 * base MFT record overflows into an extension record): with
 * SB_ACTIVE set the update rewrites the list and returns 0; with
 * SB_ACTIVE cleared it must return -EIO without touching the
 * inode table. The volume's super_block is reached through the
 * same handle mirror as the DT_UNKNOWN test (§18): the handle's
 * first field is struct ntfs_volume *, whose first field is sb.
 *
 * The _vfs wrappers take the public handle (a struct inode *);
 * the test TU cannot convert it to struct ntfs_inode * itself
 * (inode.h is not includable -- struct ntfs_attr collides with
 * ntfscore.h), so the conversion lives in core/ntfs/attrlist.c.
 */
int ntfs_attrlist_update_vfs(struct inode *vi);
int ntfs_attrlist_need_vfs(struct inode *vi);

struct ntfs_volume_sb_test {
	struct super_block *sb;
};

static void test_attrlist_update_inactive_sb(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL;
	struct super_block *sb;
	int err_active, err_inactive, err_restored;

	printf("test_attrlist_update_inactive_sb\n");
	if (copy_fixture("alupd") != 0) {
		fprintf(stderr, "SKIP test_attrlist_update_inactive_sb: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_attrlist_update_inactive_sb: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_create(v.root, "al.bin", 0100644, &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_attrlist_update_inactive_sb: create failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/*
	 * ntfs_attrlist_update() requires the file to HAVE an
	 * attribute list (its production callers only call it after
	 * an attribute moved to an extension record). A plain file
	 * has none, and calling the update on it segfaults -- so
	 * grow one first: each hard link adds a $FILE_NAME to the
	 * 1024-byte base MFT record until it overflows into an
	 * extension record with an $ATTRIBUTE_LIST.
	 * ntfs_attrlist_need() is the safe probe: -EINVAL while
	 * there is no list, >= 0 once there is one.
	 *
	 * The in-memory inode from ntfs_create() does not pick up
	 * the list the link path grew, and the inode table hands
	 * the same cached struct back on lookup -- so unmount and
	 * remount: the fresh lookup then loads $ATTRIBUTE_LIST
	 * from disk (ntfs_read_locked_inode).
	 */
	{
		char name[16];
		int i, need = -EINVAL, lerr = 0;
		for (i = 0; i < 20; i++) {
			snprintf(name, sizeof(name), "al%02d", i);
			lerr = ntfs_link(f, v.root, name);
			if (lerr != 0)
				break;
		}
		ntfs_inode_put(f);
		f = NULL;
		vol_down(&v);
		if (vol_up(&v, 022, 022, 501, 20)) {
			fprintf(stderr, "SKIP test_attrlist_update_inactive_sb: remount failed\n");
			unlink(scratch);
			return;
		}
		if (ntfs_lookup(v.root, "al.bin", &f) != 0 || !f) {
			fprintf(stderr, "SKIP test_attrlist_update_inactive_sb: re-lookup failed\n");
			vol_down(&v);
			unlink(scratch);
			return;
		}
		need = ntfs_attrlist_need_vfs((struct inode *)f);
		if (need < 0) {
			fprintf(stderr, "SKIP test_attrlist_update_inactive_sb: no attribute list after %d links (link err %d, need %d)\n",
				i, lerr, need);
			ntfs_inode_put(f);
			vol_down(&v);
			unlink(scratch);
			return;
		}
	}
	/* The super_block belongs to this mount; capture it after
	 * the remount, not before. */
	sb = ((struct ntfs_volume_sb_test *)
	      ((struct ntfs_volume_handle_test *)v.vol)->vol)->sb;
	/* Active: the guard does not trip; the update rewrites the
	 * attribute list and returns 0. */
	err_active = ntfs_attrlist_update_vfs((struct inode *)f);
	CHECK(err_active == 0);
	if (err_active != 0)
		fprintf(stderr, "FAIL al-update: active update returned %d, expected 0\n",
			err_active);
	/* Inactive: the guard trips, -EIO, no iget. */
	sb->s_flags &= ~SB_ACTIVE;
	err_inactive = ntfs_attrlist_update_vfs((struct inode *)f);
	CHECK(err_inactive == -EIO);
	if (err_inactive != -EIO)
		fprintf(stderr, "FAIL al-update: inactive update returned %d, expected -EIO (-5)\n",
			err_inactive);
	/* Restoring the flag restores the update. */
	sb->s_flags |= SB_ACTIVE;
	err_restored = ntfs_attrlist_update_vfs((struct inode *)f);
	CHECK(err_restored == 0);
	if (err_restored != 0)
		fprintf(stderr, "FAIL al-update: restored update returned %d, expected 0\n",
			err_restored);
	ntfs_inode_put(f);
	vol_down(&v);
	unlink(scratch);
}

/* ---- 21. EA stream rewrite (upstream 41e1cf4ec10d) --- */

/*
 * Upstream 41e1cf4ec10d: updating an EA removed the old record and
 * appended its replacement -- the compacted stream was committed
 * first, then the new entry appended at ea_info_qsize.
 * generic/642 (fsstress xattr churn, including large values)
 * showed the append path can leave an invalid record layout on
 * disk. The fix builds the complete $EA stream in memory and
 * rewrites it from offset zero, and writes the compacted stream
 * before $EA_INFORMATION on removal (restoring the original pair
 * if the metadata update fails).
 *
 * The test churns a file's EAs through the VFS handler --
 * set/replace-with-large-value/remove/add -- and checks after
 * every step that every surviving entry reads back with the
 * right value and removed entries are -ENODATA, then remounts
 * and checks again (the on-disk layout must be valid). The
 * teardown half (last entry removed) is covered by
 * test_ea_pair_teardown below, on a fixture file with no $LX*
 * entries: driver-created files always keep $LXUID/$LXGID/$LXMOD,
 * so their stream is never empty.
 */
int ntfs_ea_pair_exists_vfs(struct inode *vi);

static void test_ea_stream_rewrite(void)
{
	static char val8k[8192], val8k2[8192];
	static char small_a[4] = { 'A', 'A', 'A', 'A' };
	static char small_b[4] = { 'B', 'B', 'B', 'B' };
	static char small_c[4] = { 'C', 'C', 'C', 'C' };
	struct vol v;
	ntfs_inode_t *f = NULL;
	char buf[8192];
	int err;

	printf("test_ea_stream_rewrite\n");
	memset(val8k, 'A', sizeof(val8k));
	memset(val8k2, 'D', sizeof(val8k2));
	if (copy_fixture("earewrite") != 0) {
		fprintf(stderr, "SKIP test_ea_stream_rewrite: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_ea_stream_rewrite: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_create(v.root, "rw.bin", 0100644, &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_ea_stream_rewrite: create failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	/* Three small entries. */
	err = ea_set(f, "user.a", small_a, sizeof(small_a));
	CHECK(err == 0);
	err = ea_set(f, "user.b", small_b, sizeof(small_b));
	CHECK(err == 0);
	err = ea_set(f, "user.c", small_c, sizeof(small_c));
	CHECK(err == 0);
	err = ea_get(f, "user.a", buf, sizeof(buf));
	CHECK(err == (int)sizeof(small_a));
	err = ea_get(f, "user.b", buf, sizeof(buf));
	CHECK(err == (int)sizeof(small_b));
	err = ea_get(f, "user.c", buf, sizeof(buf));
	CHECK(err == (int)sizeof(small_c));
	/* Replace the first entry with a large value: the old code
	 * compacted the stream and appended the new entry; the new
	 * code rewrites the whole stream. Every entry must stay
	 * reachable. */
	err = ea_set(f, "user.a", val8k, sizeof(val8k));
	CHECK(err == 0);
	if (err != 0)
		fprintf(stderr, "FAIL ea-rewrite: replace user.a returned %d\n", err);
	err = ea_get(f, "user.a", buf, sizeof(buf));
	CHECK(err == (int)sizeof(val8k));
	if (err == (int)sizeof(val8k))
		CHECK(memcmp(buf, val8k, sizeof(val8k)) == 0);
	err = ea_get(f, "user.b", buf, sizeof(buf));
	CHECK(err == (int)sizeof(small_b));
	if (err == (int)sizeof(small_b))
		CHECK(memcmp(buf, small_b, sizeof(small_b)) == 0);
	err = ea_get(f, "user.c", buf, sizeof(buf));
	CHECK(err == (int)sizeof(small_c));
	if (err == (int)sizeof(small_c))
		CHECK(memcmp(buf, small_c, sizeof(small_c)) == 0);
	/* Remove the middle entry, then add a large one. */
	err = ea_remove(f, "user.b");
	CHECK(err == 0);
	if (err != 0)
		fprintf(stderr, "FAIL ea-rewrite: remove user.b returned %d\n", err);
	err = ea_get(f, "user.b", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	err = ea_get(f, "user.a", buf, sizeof(buf));
	CHECK(err == (int)sizeof(val8k));
	err = ea_get(f, "user.c", buf, sizeof(buf));
	CHECK(err == (int)sizeof(small_c));
	err = ea_set(f, "user.d", val8k2, sizeof(val8k2));
	CHECK(err == 0);
	if (err != 0)
		fprintf(stderr, "FAIL ea-rewrite: set user.d returned %d\n", err);
	err = ea_get(f, "user.d", buf, sizeof(buf));
	CHECK(err == (int)sizeof(val8k2));
	if (err == (int)sizeof(val8k2))
		CHECK(memcmp(buf, val8k2, sizeof(val8k2)) == 0);
	err = ea_get(f, "user.a", buf, sizeof(buf));
	CHECK(err == (int)sizeof(val8k));
	err = ea_get(f, "user.c", buf, sizeof(buf));
	CHECK(err == (int)sizeof(small_c));
	/* Remove the remaining user entries ($LX* stay). */
	err = ea_remove(f, "user.a");
	CHECK(err == 0);
	err = ea_remove(f, "user.c");
	CHECK(err == 0);
	err = ea_remove(f, "user.d");
	CHECK(err == 0);
	err = ea_get(f, "user.a", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	err = ea_get(f, "user.c", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	err = ea_get(f, "user.d", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	err = ea_get(f, "$LXUID", buf, sizeof(buf));
	CHECK(err == 4);
	ntfs_inode_put(f);
	f = NULL;
	vol_down(&v);
	/* Remount: the churned stream must parse back from disk. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_ea_stream_rewrite: remount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(v.root, "rw.bin", &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_ea_stream_rewrite: re-lookup failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	err = ea_get(f, "user.a", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	err = ea_get(f, "user.b", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	err = ea_get(f, "user.c", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	err = ea_get(f, "user.d", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	err = ea_get(f, "$LXUID", buf, sizeof(buf));
	CHECK(err == 4);
	ntfs_inode_put(f);
	vol_down(&v);
	unlink(scratch);
}

/* ---- 22. EA pair teardown on last removal (upstream 41e1cf4ec10d) --- */

/*
 * Same upstream commit, second half: when the final EA entry is
 * removed the $EA / $EA_INFORMATION pair is torn down, and if
 * removing $EA_INFORMATION fails after $EA is already gone the
 * original $EA is restored. The port did not have the teardown
 * block at all (the pair was left behind empty); it is restored
 * here with the fix's restore logic.
 *
 * /nested/top.bin is a fixture file with no $LX* entries, so
 * removing its only user EA empties the stream and must tear
 * the pair down. The pair's presence is checked with the
 * ntfs_ea_pair_exists_vfs() hook (bit 1 = $EA, bit 2 =
 * $EA_INFORMATION): without the fix the pair is left behind
 * (3) after the removal.
 */
static void test_ea_pair_teardown(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL, *nested = NULL;
	char buf[16];
	int err, pair;

	printf("test_ea_pair_teardown\n");
	if (copy_fixture("eateardown") != 0) {
		fprintf(stderr, "SKIP test_ea_pair_teardown: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_ea_pair_teardown: mount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(v.root, "nested", &nested) != 0 || !nested) {
		fprintf(stderr, "SKIP test_ea_pair_teardown: nested lookup failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(nested, "top.bin", &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_ea_pair_teardown: top.bin lookup failed\n");
		ntfs_inode_put(nested);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	CHECK(pair == 0);
	if (pair != 0)
		fprintf(stderr, "FAIL ea-teardown: fixture file already has EA pair (%d)\n", pair);
	err = ea_set(f, "user.a", "AAAA", 4);
	CHECK(err == 0);
	if (err != 0)
		fprintf(stderr, "FAIL ea-teardown: set user.a returned %d\n", err);
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	CHECK(pair == 3);
	if (pair != 3)
		fprintf(stderr, "FAIL ea-teardown: pair after set is %d, expected 3\n", pair);
	err = ea_remove(f, "user.a");
	CHECK(err == 0);
	if (err != 0)
		fprintf(stderr, "FAIL ea-teardown: remove user.a returned %d\n", err);
	err = ea_get(f, "user.a", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	CHECK(pair == 0);
	if (pair != 0)
		fprintf(stderr, "FAIL ea-teardown: pair after last removal is %d, expected 0 (torn down)\n", pair);
	/* The create path works again after the teardown. */
	err = ea_set(f, "user.b", "BBBB", 4);
	CHECK(err == 0);
	if (err != 0)
		fprintf(stderr, "FAIL ea-teardown: set user.b after teardown returned %d\n", err);
	err = ea_get(f, "user.b", buf, sizeof(buf));
	CHECK(err == 4);
	if (err == 4)
		CHECK(memcmp(buf, "BBBB", 4) == 0);
	ntfs_inode_put(f);
	ntfs_inode_put(nested);
	f = nested = NULL;
	vol_down(&v);
	/* Remount: the re-added entry must parse back from disk. */
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_ea_pair_teardown: remount failed\n");
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(v.root, "nested", &nested) != 0 || !nested) {
		fprintf(stderr, "SKIP test_ea_pair_teardown: nested re-lookup failed\n");
		vol_down(&v);
		unlink(scratch);
		return;
	}
	if (ntfs_lookup(nested, "top.bin", &f) != 0 || !f) {
		fprintf(stderr, "SKIP test_ea_pair_teardown: top.bin re-lookup failed\n");
		ntfs_inode_put(nested);
		vol_down(&v);
		unlink(scratch);
		return;
	}
	err = ea_get(f, "user.b", buf, sizeof(buf));
	CHECK(err == 4);
	if (err == 4)
		CHECK(memcmp(buf, "BBBB", 4) == 0);
	err = ea_get(f, "user.a", buf, sizeof(buf));
	CHECK(err == -ENODATA);
	ntfs_inode_put(f);
	ntfs_inode_put(nested);
	vol_down(&v);
	unlink(scratch);
}

/* ---- MFT free-record counter tracks $MFT extension ------------------- */

/*
 * Upstream 631946431ddc: when $MFT grows, the free-record counter must
 * be credited with the records actually added, not a fixed 64 per
 * bitmap extend. On this fixture the $MFT data grows one record per
 * file once the initial free pool runs out, while the bitmap was
 * already initialized past the new end -- so the old code credited
 * nothing for the growth and the live counter drifted below the $MFT
 * bitmap truth by one per file (free 29 vs the true 45 after 16
 * files). Only a remount (which rescans the bitmap) showed the real
 * count. The statfs clamp in the same commit hides the drift at the
 * get_info level, so the discriminating check is the remount
 * comparison: the counter before the remount must equal the rescanned
 * counter after it. The check runs every 16 creates: checking only
 * every 64 would miss the drift, because 64 creates happen to grow
 * the $MFT by exactly one 64-record bitmap chunk.
 */
static void test_mft_free_records_track_extension(void)
{
	struct vol v;
	struct ntfs_volume_info info;
	ntfs_inode_t *f = NULL;
	uint64_t total0, total1, free1, free2;
	char name[32];
	int created = 0, i, rc;

	printf("test_mft_free_records_track_extension\n");
	if (copy_fixture("mftfree") != 0) {
		fprintf(stderr, "SKIP test_mft_free_records_track_extension: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_mft_free_records_track_extension: mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_volume_get_info(v.vol, &info) == 0);
	total0 = info.total_mft_records;
	/* Create files until $MFT grows (or give up). */
	for (i = 0; i < 4000 && info.total_mft_records == total0; i++) {
		snprintf(name, sizeof(name), "f%04d", i);
		rc = ntfs_create(v.root, name, 0100644, &f);
		if (rc) {
			fprintf(stderr, "SKIP test_mft_free_records_track_extension: create failed at %d (rc %d)\n", i, rc);
			goto out;
		}
		ntfs_inode_put(f);
		f = NULL;
		created++;
		if ((created & 15) == 0) {
			CHECK(ntfs_volume_get_info(v.vol, &info) == 0);
			if (info.total_mft_records != total0)
				break;
		}
	}
	CHECK(ntfs_volume_get_info(v.vol, &info) == 0);
	total1 = info.total_mft_records;
	free1 = info.free_mft_records;
	CHECK_MSG(total1 > total0, "$MFT never extended after %d files (total %llu)",
		  created, (unsigned long long)total1);
	if (total1 <= total0)
		goto out;
	/* The counter must stay within the volume. */
	CHECK_MSG(free1 <= total1, "free MFT records %llu exceed total %llu after extension",
		  (unsigned long long)free1, (unsigned long long)total1);
	/* And it must agree with the bitmap truth a remount rescans. */
	vol_down(&v);
	if (vol_up(&v, 022, 022, 501, 20)) {
		CHECK_MSG(0, "remount failed");
		goto out;
	}
	CHECK(ntfs_volume_get_info(v.vol, &info) == 0);
	free2 = info.free_mft_records;
	CHECK_MSG(free1 == free2, "free MFT records %llu before remount, %llu after (bitmap rescan)",
		  (unsigned long long)free1, (unsigned long long)free2);
out:
	vol_down(&v);
	fsck_clean("mft free records");
	unlink(scratch);
}

/* ---- C13: $Quota $O index (0x11) SID collation ----------------------- */

/*
 * The $Quota $O index (FILE_Extend/$Quota, MFT 24 on the fixture) keys
 * entries by SID under collation rule 0x11, but ntfs_collate() had no
 * SID comparator and ntfs_is_collation_rule_supported() refused 0x11,
 * so every $O lookup failed with -EOPNOTSUPP before it ever walked
 * the index: a Windows-written quota entry was unfindable, and a
 * journal replay touching a $O entry died the same way. No upstream
 * implementation exists to port (fs/ntfs, ntfs-3g/libntfs and ntfs3
 * all leave the SID slot NULL), so the comparator is defined here
 * from the SID structure and the NTOFS family, and pinned by this
 * test:
 *
 *   - fields in on-disk order: revision, sub-authority count,
 *     identifier authority (6 bytes big-endian, so memcmp is numeric),
 *     sub-authorities element-wise as le32 numerics;
 *   - a SID that is a prefix of another sorts first (a consequence
 *     of the count comparison);
 *   - sub-authorities MUST compare numerically, not as raw bytes:
 *     RID 500 (f4 01 00 00) sorts before RID 1000 (e8 03 00 00),
 *     and RID 1 before RID 256 -- raw memcmp inverts both;
 *   - the count is more significant than the sub-authorities:
 *     S-1-5-32-544 (count 2) sorts before S-1-5-21-...-500
 *     (count 4) even though 32 > 21. Count-vs-authority precedence
 *     is unobservable on real SIDs (every non-5 authority has count
 *     1; every count > 1 SID has authority 5), so either precedence
 *     orders real keys the same there; the count-vs-subs precedence
 *     above is the observable one and is pinned by the test.
 *
 * Phase A pins the comparator directly. Phase B proves the index
 * layer end to end: insert SID entries into the live $O root in
 * scrambled order, look each up (and a missing one), remount and
 * look them up again.
 *
 * The order is the field order, first byte most significant -- the
 * rule every NTFS collation follows (COLLATION_BINARY: "the first
 * byte is most significant"), with the NTOFS family's le32-numeric
 * rule for the sub-authorities: revision, sub-authority count,
 * identifier authority (6 bytes big-endian, so memcmp is numeric),
 * then the sub-authorities element-wise as le32 values. That is a
 * raw memcmp except that the sub-authorities compare numerically,
 * which is the one place memcmp is wrong (RID 500 sorts before RID
 * 1000; memcmp inverts it). A SID that is a prefix of another sorts
 * first, as a consequence of the count comparison. The count is more
 * significant than the sub-authorities: S-1-5-32-544 (count 2) sorts
 * before S-1-5-21-...-500 (count 4) even though 32 > 21 -- pinned
 * by the discriminator check below, since the element-wise order
 * would put them the other way round.
 */
static __le16 c13_quota_o_name[] = { cpu_to_le16('$'), cpu_to_le16('O'), 0 };
static __le16 c13_quota_name[] = { cpu_to_le16('$'), cpu_to_le16('Q'),
	cpu_to_le16('u'), cpu_to_le16('o'), cpu_to_le16('t'),
	cpu_to_le16('a') };

static int c13_sid_build(u8 *buf, u8 rev, const u8 auth[6],
			 const u32 *subs, u8 count)
{
	int i;

	buf[0] = rev;
	buf[1] = count;
	memcpy(buf + 2, auth, 6);
	for (i = 0; i < count; i++) {
		__le32 v = cpu_to_le32(subs[i]);
		memcpy(buf + 8 + 4 * i, &v, 4);
	}
	return 8 + 4 * count;
}

struct c13_sid_key {
	u8 bytes[72];
	u32 len;
	u32 uid;
};

static struct ntfs_volume *c13_vol;

static int c13_sid_qsort_cmp(const void *a, const void *b)
{
	const struct c13_sid_key *ka = a, *kb = b;

	return ntfs_collate(c13_vol, COLLATION_NTOFS_SID,
			    ka->bytes, ka->len, kb->bytes, kb->len);
}

/* Build one $O index entry: 16-byte header, SID key, le32 user_id data. */
static int c13_quota_o_build(u8 *buf, const u8 *sid, u32 sid_len, u32 user_id)
{
	struct index_entry *ie = (struct index_entry *)buf;
	u32 total = (16 + sid_len + 4 + 7) & ~7;
	__le32 uid = cpu_to_le32(user_id);

	memset(buf, 0, total);
	ie->data.vi.data_offset = cpu_to_le16(16 + sid_len);
	ie->data.vi.data_length = cpu_to_le16(4);
	ie->length = cpu_to_le16(total);
	ie->key_length = cpu_to_le16(sid_len);
	memcpy(&ie->key, sid, sid_len);
	memcpy(buf + 16 + sid_len, &uid, 4);
	return total;
}

static void test_quota_o_sid_collation(void)
{
	static const u8 auth_nt[6] = { 0, 0, 0, 0, 0, 5 };
	static const u8 auth_world[6] = { 0, 0, 0, 0, 0, 1 };
	static const u8 auth_creator[6] = { 0, 0, 0, 0, 0, 3 };
	struct vol v;
	struct ntfs_volume *nvol;
	struct inode *dir_vi, *quota_vi, *ir_vi;
	struct ntfs_index_context *icx;
	struct ntfs_name *name = NULL;
	u64 mref;
	u8 s_18[12], s_19[12], s_32_544[16], s_32_545[16];
	u8 s_1_0[12], s_3_0[12], s_5_21[12], s_d1[24], s_d256[24];
	u8 s_d500[24], s_d1000[24], s_r2[12], s_short[4], s_badlen[10];
	/* s_count2_len12 holds a count-2 SID (16 bytes) but only 12 are
	 * passed to the collator, so it sees a truncated key and must
	 * refuse with -EINVAL. The buffer must be 16 bytes: building a
	 * count-2 SID into a 12-byte buffer overflowed the stack
	 * (round 153: Linux ASan abort at the c13_sid_build call). */
	u8 s_count2_len12[16], s_count16[72];
	struct c13_sid_key keys[10];
	struct c13_sid_key sorted[10];
	int order[10] = { 7, 2, 9, 4, 0, 8, 6, 3, 5, 1 };
	/* Phase B inserts seven of the ten keys: the authority order,
	 * the prefix, and both memcmp discriminators (1/256, 500/1000).
	 * The seven total 288 bytes; the seventh key (uid 208,
	 * RID 1000) spills the root to $INDEX_ALLOCATION, exercising
	 * the reparent fix in the follow-up commit. */
	int ins[7] = { 0, 2, 3, 4, 5, 6, 7 };
	u32 d1[4] = { 21, 111, 222, 1 };
	u32 d256[4] = { 21, 111, 222, 256 };
	u32 d500[4] = { 21, 111, 222, 500 };
	u32 d1000[4] = { 21, 111, 222, 1000 };
	int i, rc, len;

	printf("test_quota_o_sid_collation\n");
	if (copy_fixture("quota-o") != 0) {
		fprintf(stderr, "SKIP test_quota_o_sid_collation: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) { unlink(scratch); return; }
	nvol = ((struct ntfs_volume_handle_test *)v.vol)->vol;
	c13_vol = nvol;

	/* Phase A: the comparator itself. */
	len = c13_sid_build(s_18, 1, auth_nt, (u32[]){ 18 }, 1);
	CHECK_MSG(len == 12, "S-1-5-18 builds to %d bytes, want 12", len);
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_18, 12, s_18, 12) == 0,
		  "identical SIDs do not collate equal");
	c13_sid_build(s_19, 1, auth_nt, (u32[]){ 19 }, 1);
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_18, 12, s_19, 12) == -1,
		  "S-1-5-18 does not sort before S-1-5-19");
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_19, 12, s_18, 12) == 1,
		  "S-1-5-19 does not sort after S-1-5-18");
	c13_sid_build(s_32_544, 1, auth_nt, (u32[]){ 32, 544 }, 2);
	c13_sid_build(s_32_545, 1, auth_nt, (u32[]){ 32, 545 }, 2);
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_32_544, 16, s_32_545, 16) == -1,
		  "S-1-5-32-544 does not sort before S-1-5-32-545");
	/* The memcmp discriminators: raw bytes invert both pairs. */
	c13_sid_build(s_d500, 1, auth_nt, d500, 4);
	c13_sid_build(s_d1000, 1, auth_nt, d1000, 4);
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_d500, 24, s_d1000, 24) == -1,
		  "RID 500 does not sort before RID 1000 (raw memcmp inverts this)");
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_d1000, 24, s_d500, 24) == 1,
		  "RID 1000 does not sort after RID 500");
	c13_sid_build(s_d1, 1, auth_nt, d1, 4);
	c13_sid_build(s_d256, 1, auth_nt, d256, 4);
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_d1, 24, s_d256, 24) == -1,
		  "RID 1 does not sort before RID 256 (raw memcmp inverts this)");
	/* Prefix, authority, revision, count. */
	c13_sid_build(s_5_21, 1, auth_nt, (u32[]){ 21 }, 1);
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_5_21, 12, s_d500, 24) == -1,
		  "S-1-5-21 does not sort before its S-1-5-21-... extension");
	c13_sid_build(s_1_0, 1, auth_world, (u32[]){ 0 }, 1);
	c13_sid_build(s_3_0, 1, auth_creator, (u32[]){ 0 }, 1);
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_3_0, 12, s_18, 12) == -1,
		  "S-1-3-0 does not sort before S-1-5-18");
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_1_0, 12, s_3_0, 12) == -1,
		  "S-1-1-0 does not sort before S-1-3-0");
	c13_sid_build(s_r2, 2, auth_nt, (u32[]){ 18 }, 1);
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_18, 12, s_r2, 12) == -1,
		  "revision 1 does not sort before revision 2");
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_18, 12, s_32_544, 16) == -1,
		  "count 1 does not sort before count 2 at equal authority");
	/* The count-first discriminator: S-1-5-32-544 (count 2) sorts
	 * before S-1-5-21-111-222-333-500 (count 4) even though its
	 * first sub-authority (32) is greater than 21. An element-wise
	 * order would put them the other way round. */
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_32_544, 16, s_d500, 24) == -1,
		  "S-1-5-32-544 does not sort before S-1-5-21-...-500");
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_d500, 24, s_32_544, 16) == 1,
		  "S-1-5-21-...-500 does not sort after S-1-5-32-544");
	/* Malformed keys refuse with -EINVAL, never a wild read. */
	memset(s_short, 0, sizeof(s_short));
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_short, 4, s_18, 12) == -EINVAL,
		  "4-byte key does not refuse with -EINVAL");
	memset(s_badlen, 0, sizeof(s_badlen));
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_badlen, 10, s_18, 12) == -EINVAL,
		  "10-byte key (not 8+4n) does not refuse with -EINVAL");
	c13_sid_build(s_count2_len12, 1, auth_nt, (u32[]){ 32, 544 }, 2);
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_count2_len12, 12, s_18, 12) == -EINVAL,
		  "count 2 in a 12-byte key does not refuse with -EINVAL");
	s_count16[0] = 1;
	s_count16[1] = 16;
	memset(s_count16 + 2, 0, 70);
	CHECK_MSG(ntfs_collate(nvol, COLLATION_NTOFS_SID,
				s_count16, 72, s_18, 12) == -EINVAL,
		  "count 16 (over the 15 maximum) does not refuse with -EINVAL");
	CHECK_MSG(ntfs_is_collation_rule_supported(COLLATION_NTOFS_SID),
		  "0x11 still not listed as a supported collation rule");
	CHECK_MSG(!ntfs_is_collation_rule_supported(cpu_to_le32(0x14)),
		  "0x14 wrongly listed as a supported collation rule");
	/* Total order: sort ten scrambled SIDs, expect the known order.
	 * Field order, count first: the count-1 SIDs (201-204), then
	 * the count-2 SIDs (209-210), then the count-4 SIDs (205-208,
	 * sub-authorities numeric). */
	static const u32 want_uid[10] = { 201, 202, 203, 204, 209, 210,
					   205, 206, 207, 208 };
	memset(keys, 0, sizeof(keys));
	len = c13_sid_build(keys[0].bytes, 1, auth_world, (u32[]){ 0 }, 1);
	keys[0].len = len; keys[0].uid = 201;
	len = c13_sid_build(keys[1].bytes, 1, auth_creator, (u32[]){ 0 }, 1);
	keys[1].len = len; keys[1].uid = 202;
	len = c13_sid_build(keys[2].bytes, 1, auth_nt, (u32[]){ 18 }, 1);
	keys[2].len = len; keys[2].uid = 203;
	len = c13_sid_build(keys[3].bytes, 1, auth_nt, (u32[]){ 21 }, 1);
	keys[3].len = len; keys[3].uid = 204;
	len = c13_sid_build(keys[4].bytes, 1, auth_nt, d1, 4);
	keys[4].len = len; keys[4].uid = 205;
	len = c13_sid_build(keys[5].bytes, 1, auth_nt, d256, 4);
	keys[5].len = len; keys[5].uid = 206;
	len = c13_sid_build(keys[6].bytes, 1, auth_nt, d500, 4);
	keys[6].len = len; keys[6].uid = 207;
	len = c13_sid_build(keys[7].bytes, 1, auth_nt, d1000, 4);
	keys[7].len = len; keys[7].uid = 208;
	len = c13_sid_build(keys[8].bytes, 1, auth_nt, (u32[]){ 32, 544 }, 2);
	keys[8].len = len; keys[8].uid = 209;
	len = c13_sid_build(keys[9].bytes, 1, auth_nt, (u32[]){ 32, 545 }, 2);
	keys[9].len = len; keys[9].uid = 210;
	for (i = 0; i < 10; i++)
		sorted[i] = keys[order[i]];
	qsort(sorted, 10, sizeof(struct c13_sid_key), c13_sid_qsort_cmp);
	for (i = 0; i < 10; i++)
		CHECK_MSG(sorted[i].uid == want_uid[i],
			  "sorted position %d holds uid %u, want %u",
			  i, sorted[i].uid, want_uid[i]);

	/* Phase B: the live $O index. Open $Extend/$Quota. */
	dir_vi = ((struct ntfs_volume_handle_test *)v.vol)->vol->extend_ino;
	CHECK_MSG(dir_vi != NULL, "$Extend inode is NULL on the fixture");
	if (!dir_vi)
		goto out;
	mutex_lock_nested(&NTFS_I(dir_vi)->mrec_lock, NTFS_EXTEND_MUTEX_PARENT);
	mref = ntfs_lookup_inode_by_name(NTFS_I(dir_vi), c13_quota_name, 6, &name);
	mutex_unlock(&NTFS_I(dir_vi)->mrec_lock);
	kfree(name);
	CHECK_MSG(!IS_ERR_MREF(mref), "$Quota not found in $Extend (mref 0x%llx)",
		  (unsigned long long)mref);
	if (IS_ERR_MREF(mref))
		goto out;
	quota_vi = ntfs_iget(((struct ntfs_volume_handle_test *)v.vol)->sb,
			     MREF(mref));
	CHECK_MSG(!IS_ERR(quota_vi), "ntfs_iget($Quota) failed");
	if (IS_ERR(quota_vi))
		goto out;
	ir_vi = ntfs_attr_iget(quota_vi, AT_INDEX_ROOT, c13_quota_o_name, 2);
	CHECK_MSG(!IS_ERR(ir_vi), "ntfs_attr_iget($Quota $INDEX_ROOT $O) failed");
	if (IS_ERR(ir_vi)) {
		iput(quota_vi);
		goto out;
	}
	icx = ntfs_index_ctx_get(NTFS_I(ir_vi), c13_quota_o_name, 2);
	CHECK_MSG(icx != NULL, "ntfs_index_ctx_get($O) returned NULL");
	if (!icx) {
		iput(ir_vi);
		iput(quota_vi);
		goto out;
	}
	/* Empty index: a missing SID is -ENOENT, not -EOPNOTSUPP. */
	rc = ntfs_index_lookup(s_d500, 24, icx);
	CHECK_MSG(rc == -ENOENT,
		  "lookup in empty $O returned %d, want -ENOENT", rc);
	ntfs_index_ctx_reinit(icx);
	/* Insert seven entries in scrambled order, under the base
	 * record lock the way the $Secure insert path does. The seven
	 * total 288 bytes: the seventh entry (uid 208, RID 1000)
	 * spills the root to $INDEX_ALLOCATION, exercising the
	 * reparent fix. */
	mutex_lock(&NTFS_I(quota_vi)->mrec_lock);
	for (i = 0; i < 7; i++) {
		u8 buf[64];
		c13_quota_o_build(buf, keys[ins[i]].bytes,
				  keys[ins[i]].len, keys[ins[i]].uid);
		ntfs_index_ctx_reinit(icx);
		rc = ntfs_ie_add(icx, (struct index_entry *)buf);
		CHECK_MSG(rc == 0, "insert uid %u into $O returned %d",
			  keys[ins[i]].uid, rc);
		if (rc)
			break;
	}
	if (rc == 0) {
		/* Every inserted SID is found with its user_id; a
		 * missing SID is -ENOENT; a duplicate insert is -EEXIST. */
		for (i = 0; i < 7; i++) {
			struct index_entry *ie;
			__le32 uid;
			ntfs_index_ctx_reinit(icx);
			rc = ntfs_index_lookup(keys[ins[i]].bytes, keys[ins[i]].len, icx);
			CHECK_MSG(rc == 0, "lookup uid %u in $O returned %d",
				  keys[ins[i]].uid, rc);
			if (rc)
				continue;
			ie = icx->entry;
			memcpy(&uid, (u8 *)ie + le16_to_cpu(ie->data.vi.data_offset), 4);
			CHECK_MSG(le32_to_cpu(uid) == keys[ins[i]].uid,
				  "$O entry for uid %u reads back %u",
				  keys[ins[i]].uid, le32_to_cpu(uid));
		}
		/* A duplicate insert is -EEXIST, but it is not probed
		 * here: ntfs_ie_add() reports it via ntfs_error(),
		 * which takes the volume read-only under
		 * errors=remount-ro and would break the remount below. */
		ntfs_index_ctx_reinit(icx);
		rc = ntfs_index_lookup(s_19, 12, icx);
		CHECK_MSG(rc == -ENOENT,
			  "lookup of absent S-1-5-19 in $O returned %d, want -ENOENT", rc);
	}
	mutex_unlock(&NTFS_I(quota_vi)->mrec_lock);
	ntfs_index_ctx_put(icx);
	iput(ir_vi);
	iput(quota_vi);
	/* Remount: the entries persist and still order. */
	vol_down(&v);
	if (vol_up(&v, 022, 022, 501, 20)) {
		CHECK_MSG(0, "remount after $O inserts failed");
		goto out_nofsck;
	}
	dir_vi = ((struct ntfs_volume_handle_test *)v.vol)->vol->extend_ino;
	CHECK_MSG(dir_vi != NULL, "$Extend inode is NULL after remount");
	if (!dir_vi)
		goto out;
	mutex_lock_nested(&NTFS_I(dir_vi)->mrec_lock, NTFS_EXTEND_MUTEX_PARENT);
	mref = ntfs_lookup_inode_by_name(NTFS_I(dir_vi), c13_quota_name, 6, &name);
	mutex_unlock(&NTFS_I(dir_vi)->mrec_lock);
	kfree(name);
	if (IS_ERR_MREF(mref)) {
		CHECK_MSG(0, "$Quota not found in $Extend after remount");
		goto out;
	}
	quota_vi = ntfs_iget(((struct ntfs_volume_handle_test *)v.vol)->sb,
			     MREF(mref));
	if (IS_ERR(quota_vi)) {
		CHECK_MSG(0, "ntfs_iget($Quota) failed after remount");
		goto out;
	}
	ir_vi = ntfs_attr_iget(quota_vi, AT_INDEX_ROOT, c13_quota_o_name, 2);
	if (IS_ERR(ir_vi)) {
		CHECK_MSG(0, "ntfs_attr_iget($O) failed after remount");
		iput(quota_vi);
		goto out;
	}
	icx = ntfs_index_ctx_get(NTFS_I(ir_vi), c13_quota_o_name, 2);
	if (!icx) {
		CHECK_MSG(0, "ntfs_index_ctx_get($O) failed after remount");
		iput(ir_vi);
		iput(quota_vi);
		goto out;
	}
	for (i = 0; i < 7; i++) {
		struct index_entry *ie;
		__le32 uid;
		ntfs_index_ctx_reinit(icx);
		rc = ntfs_index_lookup(keys[ins[i]].bytes, keys[ins[i]].len, icx);
		CHECK_MSG(rc == 0, "lookup uid %u in $O after remount returned %d",
			  keys[ins[i]].uid, rc);
		if (rc)
			continue;
		ie = icx->entry;
		memcpy(&uid, (u8 *)ie + le16_to_cpu(ie->data.vi.data_offset), 4);
		CHECK_MSG(le32_to_cpu(uid) == keys[ins[i]].uid,
			  "$O entry for uid %u reads back %u after remount",
			  keys[ins[i]].uid, le32_to_cpu(uid));
	}
	ntfs_index_ctx_put(icx);
	iput(ir_vi);
	iput(quota_vi);
out:
	vol_down(&v);
	fsck_clean("quota-o-sid");
	unlink(scratch);
	return;
out_nofsck:
	vol_down(&v);
	unlink(scratch);
}

/* ---- G39: stale-copy ia_open at ntfs_index_rm_node / ntfs_index_next - */
/* Walk icx->ir (valid after a successful lookup) and copy the first two
 * real NODE separators' keys (NODE without END; the reparent stub is
 * NODE|END with no key). Returns the number of real separators. */
static int c13_root_medians(struct ntfs_index_context *icx, u8 *med1,
			    u32 *med1_len, u8 *med2, u32 *med2_len)
{
	struct index_root *ir = icx->ir;
	struct index_header *ih;
	u8 *p, *end;
	int nodes = 0;

	if (!ir)
		return -1;
	ih = &ir->index;
	p = (u8 *)ih + le32_to_cpu(ih->entries_offset);
	end = (u8 *)ih + le32_to_cpu(ih->index_length);
	while (p < end) {
		struct index_entry *ie = (struct index_entry *)p;
		u16 len = le16_to_cpu(ie->length);
		u16 klen = le16_to_cpu(ie->key_length);
		u16 fl = le16_to_cpu(ie->flags);

		if (len < 16 || p + len > end)
			break;
		if ((fl & le16_to_cpu(INDEX_ENTRY_NODE)) &&
		    !(fl & le16_to_cpu(INDEX_ENTRY_END))) {
			nodes++;
			if (nodes == 1 && klen <= 72) {
				memcpy(med1, &ie->key, klen);
				*med1_len = klen;
			}
			if (nodes == 2 && klen <= 72) {
				memcpy(med2, &ie->key, klen);
				*med2_len = klen;
			}
		}
		if (fl & le16_to_cpu(INDEX_ENTRY_END))
			break;
		p += len;
	}
	return nodes;
}

/*
 * test_quota_o_g39_stale_ia_open: round 105 (G39). Round 74 proved the
 * attribute inode's copy of $Quota's record lacks AT_INDEX_ALLOCATION
 * after ntfs_ia_add (the base copy has it, the attr copy does not) and
 * fixed the five reparent/bitmap sites with ntfs_icx_base_ni(); the
 * two ntfs_ia_open(icx, icx->idx_ni) sites were deliberately left
 * unchanged. This test proves they bite.
 *
 * Shape (measured by probe_r105a on the same image and insert
 * sequence): 125 SIDs S-1-5-21-111-222-N spill $O to a 3-level tree,
 * the root holding two real NODE separators (medians) plus the
 * END|NODE stub. ntfs_ia_add opens the IA inode right after the
 * spill, so it sits in the inode cache and later ia_open calls hit
 * the cache and never consult the stale copy ("safe by luck"). The
 * defect needs the IA inode evicted from the LRU (cap 4096) and a
 * fresh rm/next with ia_ni == NULL: ia_open then reads the stale attr
 * copy, finds no AT_INDEX_ALLOCATION, and returns a non-NULL
 * zero-size IA inode, so ntfs_ib_read fails (rm -> -1, next ->
 * ERR_PTR(-EIO)).
 *
 * Phase A: spill to two medians; pin the discriminator (base copy has
 * AT_INDEX_ALLOCATION, attr copy does not) and save both median keys.
 * Phase B (cached): next from median1 walks into median2's child; rm
 * of median2 succeeds. Both pass on the unfixed tree too.
 * Phase C (evicted): fresh ctx (ia_ni NULL); confirm the IA inode is
 * cached, create 5000 files in the root (the LRU caps at 4096 and the
 * IA inode entered it first, so it is evicted), assert ilookup5_nowait
 * finds no IA inode, then next from median1 and rm of median1. On the
 * unfixed tree next returns ERR_PTR(-EIO) and rm returns -1.
 * Phase D: remount; both removed medians are gone entirely
 * (rm_node replaces the separator with its successor and deletes the
 * successor from the leaf), the successors are the new root
 * separators, and the last inserted SID is still found; ntfsck clean.
 */
static void test_quota_o_g39_stale_ia_open(void)
{
	static const u8 auth_nt[6] = { 0, 0, 0, 0, 0, 5 };
	struct vol v;
	struct inode *dir_vi, *quota_vi, *ir_vi;
	struct ntfs_index_context *icx;
	struct ntfs_name *name = NULL;
	u64 mref;
	u8 sid[24], ie_buf[256];
	u8 med1[72], med2[72], last_sid[24];
	u32 med1_len = 0, med2_len = 0, last_len;
	u32 subs[4] = { 21, 111, 222, 0 };
	int i, n, nodes = 0, rc;

	printf("test_quota_o_g39_stale_ia_open\n");
	if (copy_fixture("quota-o-g39") != 0) {
		fprintf(stderr, "SKIP test_quota_o_g39_stale_ia_open: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) { unlink(scratch); return; }

	/* Open $Extend/$Quota, as in test_quota_o_sid_collation. */
	dir_vi = ((struct ntfs_volume_handle_test *)v.vol)->vol->extend_ino;
	CHECK_MSG(dir_vi != NULL, "$Extend inode is NULL on the fixture");
	if (!dir_vi)
		goto out;
	mutex_lock_nested(&NTFS_I(dir_vi)->mrec_lock, NTFS_EXTEND_MUTEX_PARENT);
	mref = ntfs_lookup_inode_by_name(NTFS_I(dir_vi), c13_quota_name, 6, &name);
	mutex_unlock(&NTFS_I(dir_vi)->mrec_lock);
	kfree(name);
	if (IS_ERR_MREF(mref)) {
		CHECK_MSG(0, "$Quota not found in $Extend");
		goto out;
	}
	quota_vi = ntfs_iget(((struct ntfs_volume_handle_test *)v.vol)->sb,
			     MREF(mref));
	if (IS_ERR(quota_vi)) {
		CHECK_MSG(0, "ntfs_iget($Quota) failed");
		goto out;
	}
	ir_vi = ntfs_attr_iget(quota_vi, AT_INDEX_ROOT, c13_quota_o_name, 2);
	if (IS_ERR(ir_vi)) {
		CHECK_MSG(0, "ntfs_attr_iget($O) failed");
		iput(quota_vi);
		goto out;
	}
	icx = ntfs_index_ctx_get(NTFS_I(ir_vi), c13_quota_o_name, 2);
	if (!icx) {
		CHECK_MSG(0, "ntfs_index_ctx_get($O) failed");
		iput(ir_vi);
		iput(quota_vi);
		goto out;
	}

	/* Phase A: spill $O to two real medians in the root. */
	mutex_lock(&NTFS_I(quota_vi)->mrec_lock);
	for (n = 1; n <= 400 && nodes < 2; n++) {
		int len;

		subs[3] = n;
		len = c13_sid_build(sid, 1, auth_nt, subs, 4);
		c13_quota_o_build(ie_buf, sid, len, 1000 + n);
		ntfs_index_ctx_reinit(icx);
		rc = ntfs_ie_add(icx, (struct index_entry *)ie_buf);
		CHECK_MSG(rc == 0, "insert SID %d into $O returned %d", n, rc);
		if (rc)
			break;
		if (n % 25 == 0) {
			len = c13_sid_build(sid, 1, auth_nt,
					    (u32[]){ 21, 111, 222, 1 }, 4);
			ntfs_index_ctx_reinit(icx);
			rc = ntfs_index_lookup(sid, len, icx);
			if (rc == 0)
				nodes = c13_root_medians(icx, med1, &med1_len,
							 med2, &med2_len);
		}
	}
	mutex_unlock(&NTFS_I(quota_vi)->mrec_lock);
	CHECK_MSG(nodes == 2,
		  "$O root holds %d real medians after %d inserts, want 2",
		  nodes, n - 1);
	if (nodes != 2)
		goto out_ctx;
	/* The last inserted SID must survive the whole test. */
	last_len = c13_sid_build(last_sid, 1, auth_nt,
				 (u32[]){ 21, 111, 222, (u32)(n - 1) }, 4);
	/* Discriminator (round 74): the base copy has
	 * AT_INDEX_ALLOCATION, the attribute inode's copy does not. */
	CHECK_MSG(ntfs_attr_exist(NTFS_I(ir_vi)->ext.base_ntfs_ino,
				  AT_INDEX_ALLOCATION, c13_quota_o_name, 2) == 1,
		  "base copy lacks AT_INDEX_ALLOCATION after the spill");
	CHECK_MSG(ntfs_attr_exist(NTFS_I(ir_vi),
				  AT_INDEX_ALLOCATION, c13_quota_o_name, 2) == 0,
		  "attr copy has AT_INDEX_ALLOCATION after the spill (not stale)");

	/* Phase B (cached): next from median1, rm of median2. */
	mutex_lock(&NTFS_I(quota_vi)->mrec_lock);
	ntfs_index_ctx_reinit(icx);
	rc = ntfs_index_lookup(med1, med1_len, icx);
	CHECK_MSG(rc == 0, "lookup median1 (cached) returned %d", rc);
	if (rc == 0) {
		struct index_entry *next = ntfs_index_next(icx->entry, icx);

		CHECK_MSG(!IS_ERR(next),
			  "ntfs_index_next (cached) returned ERR_PTR(%ld)",
			  (long)(IS_ERR(next) ? PTR_ERR(next) : 0));
		CHECK_MSG(next != NULL, "ntfs_index_next (cached) returned NULL");
	}
	ntfs_index_ctx_reinit(icx);
	rc = ntfs_index_lookup(med2, med2_len, icx);
	CHECK_MSG(rc == 0, "lookup median2 (cached) returned %d", rc);
	if (rc == 0) {
		rc = ntfs_index_rm(icx);
		CHECK_MSG(rc == 0,
			  "ntfs_index_rm median2 (cached) returned %d", rc);
	}
	mutex_unlock(&NTFS_I(quota_vi)->mrec_lock);

	/* Phase C (evicted): fresh ctx, IA inode evicted from the LRU. */
	ntfs_index_ctx_put(icx);
	icx = NULL;
	{
		struct ntfs_attr_internal na;
		struct inode *ia_vi;

		na.mft_no = NTFS_I(quota_vi)->mft_no;
		na.type = AT_INDEX_ALLOCATION;
		na.name = c13_quota_o_name;
		na.name_len = 2;
		ia_vi = ilookup5_nowait(((struct ntfs_volume_handle_test *)v.vol)->sb,
					na.mft_no, ntfs_test_inode, &na);
		CHECK_MSG(ia_vi != NULL, "IA inode not cached after the spill");
		if (ia_vi)
			iput(ia_vi);
	}
	/* Create files in the root: the LRU caps at 4096 and the IA inode
	 * entered it before all of them, so it is evicted. No IA-inode
	 * touch in this loop. */
	for (i = 0; i < 5000; i++) {
		char fname[16];
		ntfs_inode_t *fi;
		int err;

		snprintf(fname, sizeof(fname), "g39f%05d", i);
		err = ntfs_create(v.root, fname, 0100644, &fi);
		if (err) {
			CHECK_MSG(0, "create %s returned %d", fname, err);
			break;
		}
		ntfs_inode_put(fi);
	}
	{
		struct ntfs_attr_internal na;
		struct inode *ia_vi;

		na.mft_no = NTFS_I(quota_vi)->mft_no;
		na.type = AT_INDEX_ALLOCATION;
		na.name = c13_quota_o_name;
		na.name_len = 2;
		ia_vi = ilookup5_nowait(((struct ntfs_volume_handle_test *)v.vol)->sb,
					na.mft_no, ntfs_test_inode, &na);
		CHECK_MSG(ia_vi == NULL,
			  "IA inode still cached after 5000 creates (not evicted)");
		if (ia_vi)
			iput(ia_vi);
	}
	icx = ntfs_index_ctx_get(NTFS_I(ir_vi), c13_quota_o_name, 2);
	if (!icx) {
		CHECK_MSG(0, "ntfs_index_ctx_get($O) failed in phase C");
		goto out_ir;
	}
	mutex_lock(&NTFS_I(quota_vi)->mrec_lock);
	ntfs_index_ctx_reinit(icx);
	rc = ntfs_index_lookup(med1, med1_len, icx);
	CHECK_MSG(rc == 0, "lookup median1 (evicted) returned %d", rc);
	if (rc == 0) {
		struct index_entry *next = ntfs_index_next(icx->entry, icx);

		CHECK_MSG(!IS_ERR(next),
			  "ntfs_index_next (evicted) returned ERR_PTR(%ld)",
			  (long)(IS_ERR(next) ? PTR_ERR(next) : 0));
		CHECK_MSG(next != NULL, "ntfs_index_next (evicted) returned NULL");
	}
	ntfs_index_ctx_reinit(icx);
	rc = ntfs_index_lookup(med1, med1_len, icx);
	CHECK_MSG(rc == 0, "lookup median1 for rm (evicted) returned %d", rc);
	if (rc == 0) {
		rc = ntfs_index_rm(icx);
		CHECK_MSG(rc == 0,
			  "ntfs_index_rm median1 (evicted) returned %d", rc);
	}
	mutex_unlock(&NTFS_I(quota_vi)->mrec_lock);
	ntfs_index_ctx_put(icx);
	icx = NULL;

	/* Phase D: remount; both removed medians are gone entirely
	 * (rm_node replaces the separator with its successor and deletes
	 * the successor from the leaf), the successors are the new root
	 * separators, and the last inserted SID is still found. */
	/* Release the first mount's $Quota inodes before the unmount:
	 * vol_down() unmounts, and any inode the test still holds a
	 * reference to is never evicted, so its folios/inode data leak
	 * at exit (round 155 follow-up (a): 8462 bytes in 7 allocations).
	 * The sibling test_quota_o_sid_collation already iputs here. */
	iput(ir_vi);
	iput(quota_vi);
	vol_down(&v);
	if (vol_up(&v, 022, 022, 501, 20)) {
		CHECK_MSG(0, "remount after G39 rm failed");
		goto out_nofsck;
	}
	dir_vi = ((struct ntfs_volume_handle_test *)v.vol)->vol->extend_ino;
	CHECK_MSG(dir_vi != NULL, "$Extend inode is NULL after remount");
	if (!dir_vi)
		goto out;
	mutex_lock_nested(&NTFS_I(dir_vi)->mrec_lock, NTFS_EXTEND_MUTEX_PARENT);
	mref = ntfs_lookup_inode_by_name(NTFS_I(dir_vi), c13_quota_name, 6, &name);
	mutex_unlock(&NTFS_I(dir_vi)->mrec_lock);
	kfree(name);
	if (IS_ERR_MREF(mref)) {
		CHECK_MSG(0, "$Quota not found in $Extend after remount");
		goto out;
	}
	quota_vi = ntfs_iget(((struct ntfs_volume_handle_test *)v.vol)->sb,
			     MREF(mref));
	if (IS_ERR(quota_vi)) {
		CHECK_MSG(0, "ntfs_iget($Quota) failed after remount");
		goto out;
	}
	ir_vi = ntfs_attr_iget(quota_vi, AT_INDEX_ROOT, c13_quota_o_name, 2);
	if (IS_ERR(ir_vi)) {
		CHECK_MSG(0, "ntfs_attr_iget($O) failed after remount");
		iput(quota_vi);
		goto out;
	}
	icx = ntfs_index_ctx_get(NTFS_I(ir_vi), c13_quota_o_name, 2);
	if (!icx) {
		CHECK_MSG(0, "ntfs_index_ctx_get($O) failed after remount");
		iput(ir_vi);
		iput(quota_vi);
		goto out;
	}
	ntfs_index_ctx_reinit(icx);
	rc = ntfs_index_lookup(med1, med1_len, icx);
	CHECK_MSG(rc == -ENOENT,
		  "lookup median1 after remount returned %d, want -ENOENT", rc);
	ntfs_index_ctx_reinit(icx);
	rc = ntfs_index_lookup(med2, med2_len, icx);
	CHECK_MSG(rc == -ENOENT,
		  "lookup median2 after remount returned %d, want -ENOENT", rc);
	/* The successors were promoted to root separators by the rms. */
	{
		u8 s42[24], s84[24];
		u32 l42, l84;

		l42 = c13_sid_build(s42, 1, auth_nt,
				    (u32[]){ 21, 111, 222, 42 }, 4);
		l84 = c13_sid_build(s84, 1, auth_nt,
				    (u32[]){ 21, 111, 222, 84 }, 4);
		ntfs_index_ctx_reinit(icx);
		rc = ntfs_index_lookup(s42, l42, icx);
		CHECK_MSG(rc == 0, "lookup successor 42 after remount returned %d", rc);
		if (rc == 0) {
			CHECK_MSG(icx->is_in_root,
				  "successor 42 not in the root after remount");
			CHECK_MSG(icx->entry->flags & INDEX_ENTRY_NODE,
				  "successor 42 not a NODE entry after remount");
		}
		ntfs_index_ctx_reinit(icx);
		rc = ntfs_index_lookup(s84, l84, icx);
		CHECK_MSG(rc == 0, "lookup successor 84 after remount returned %d", rc);
		if (rc == 0) {
			CHECK_MSG(icx->is_in_root,
				  "successor 84 not in the root after remount");
			CHECK_MSG(icx->entry->flags & INDEX_ENTRY_NODE,
				  "successor 84 not a NODE entry after remount");
		}
	}
	ntfs_index_ctx_reinit(icx);
	rc = ntfs_index_lookup(last_sid, last_len, icx);
	CHECK_MSG(rc == 0, "lookup last SID after remount returned %d", rc);
	ntfs_index_ctx_put(icx);
	iput(ir_vi);
	iput(quota_vi);
out:
	vol_down(&v);
	fsck_clean("quota-o-g39");
	unlink(scratch);
	return;
out_nofsck:
	vol_down(&v);
	unlink(scratch);
	return;
out_ir:
	iput(ir_vi);
	iput(quota_vi);
	goto out;
out_ctx:
	ntfs_index_ctx_put(icx);
	iput(ir_vi);
	iput(quota_vi);
	goto out;
}

/* ---- D15: mrec_lock ABBA in rename ----------------------------------- */
/*
 * test_rename_abba: upstream eb94f5a41a19, "ntfs: fix mrec_lock ABBA
 * deadlock in rename" (docs/D15-MREC-LOCK-ABBA-DESIGN.md §7). The
 * old rename took old_dir before the target inode / target dir,
 * while fsync takes child before parent; racing the two deadlocks.
 * The test forces the interleaving with the ntfs_test_lock_hook
 * rendezvous (declared in core/vfs/vfs.h, defined in namei.c):
 * the rename side waits at "rename:old_dir" for the fsync side
 * to have taken its child lock, and the fsync side waits at
 * "fsync" for the rename side to have reached its hook, both
 * bounded at 3 s. On the old tree both sides then block on each
 * other's lock and the 15 s watchdog fails the test; on the fixed
 * tree rename holds the child lock before old_dir, so fsync
 * blocks before its hook, the rename hook times out, and both
 * threads complete.
 *
 * Cases A/B discriminate the fix; C/D are controls that complete
 * on both trees. Case B/C drive ntfs_vfs_fsync() directly on the
 * directory (bypassing the public API's inode_lock): the public
 * API serializes dir-fsync against rename via i_rwsem
 * (lock_two_dirs), so the mrec-level order is only reachable
 * that way. The fixture is quiescent apart from the two racing
 * threads, and the rename holds both directories' i_rwsem, so
 * the directory's parentage cannot change under the walk.
 */
extern void (*ntfs_test_lock_hook)(const char *site);
extern int ntfs_vfs_fsync(struct inode *vi, bool datasync);

#define ABBA_HOOK_WAIT_S 3
#define ABBA_JOIN_WAIT_S 15

static pthread_mutex_t abba_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t abba_cv = PTHREAD_COND_INITIALIZER;
static int abba_fsync_child;	/* fsync side holds its child lock */
static int abba_rename_in;	/* rename side reached its hook */
static int abba_rename_done, abba_fsync_done;
static int abba_rename_rc, abba_fsync_rc;
static struct timespec abba_t0;	/* case start, for hook timing */

static void abba_wait_for(int *flag)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += ABBA_HOOK_WAIT_S;
	while (!*flag) {
		if (pthread_cond_timedwait(&abba_cv, &abba_mu, &ts) ==
		    ETIMEDOUT)
			break;
	}
}

static void abba_hook(const char *site)
{
	int met = 0, waited = 0;
	struct timespec now;
	long ms;

	pthread_mutex_lock(&abba_mu);
	if (strcmp(site, "fsync") == 0) {
		abba_fsync_child = 1;
		pthread_cond_broadcast(&abba_cv);
		abba_wait_for(&abba_rename_in);
		met = abba_rename_in;
		waited = 1;
	} else if (strcmp(site, "rename:old_dir") == 0) {
		abba_rename_in = 1;
		pthread_cond_broadcast(&abba_cv);
		abba_wait_for(&abba_fsync_child);
		met = abba_fsync_child;
		waited = 1;
	}
	pthread_mutex_unlock(&abba_mu);
	if (waited) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		ms = (now.tv_sec - abba_t0.tv_sec) * 1000 +
		     (now.tv_nsec - abba_t0.tv_nsec) / 1000000;
		fprintf(stderr, "abba hook %s: rendezvous %s at +%ld ms\n",
			site, met ? "met" : "timed out", ms);
	}
}

struct abba_rename_arg {
	ntfs_inode_t *old_dir;
	const char *old_name;
	ntfs_inode_t *new_dir;
	const char *new_name;
};

struct abba_fsync_arg {
	ntfs_inode_t *target;	/* handle; the struct inode is the handle */
	bool direct;		/* call ntfs_vfs_fsync, skipping inode_lock */
};

static void *abba_rename_thread(void *arg)
{
	struct abba_rename_arg *a = arg;
	int rc = ntfs_rename(a->old_dir, a->old_name, a->new_dir, a->new_name);

	pthread_mutex_lock(&abba_mu);
	abba_rename_done = 1;
	abba_rename_rc = rc;
	pthread_cond_broadcast(&abba_cv);
	pthread_mutex_unlock(&abba_mu);
	return NULL;
}

static void *abba_fsync_thread(void *arg)
{
	struct abba_fsync_arg *a = arg;
	int rc;

	if (a->direct)
		rc = ntfs_vfs_fsync((struct inode *)a->target, false);
	else
		rc = ntfs_fsync(a->target, false);
	pthread_mutex_lock(&abba_mu);
	abba_fsync_done = 1;
	abba_fsync_rc = rc;
	pthread_cond_broadcast(&abba_cv);
	pthread_mutex_unlock(&abba_mu);
	return NULL;
}

/*
 * Run one rename-vs-fsync race. Returns false (after CHECK-failing)
 * if the threads did not both finish inside the watchdog — i.e. a
 * deadlock. On a watchdog failure the binary _exits: the stuck
 * threads hold volume locks and no later test could run.
 */
static bool abba_run(struct abba_rename_arg *ra, struct abba_fsync_arg *fa,
		     const char *what)
{
	pthread_t th_r = 0, th_f = 0;
	struct timespec ts;
	bool done = false;
	int rc;

	pthread_mutex_lock(&abba_mu);
	abba_fsync_child = abba_rename_in = 0;
	abba_rename_done = abba_fsync_done = 0;
	abba_rename_rc = abba_fsync_rc = 0;
	pthread_mutex_unlock(&abba_mu);
	clock_gettime(CLOCK_MONOTONIC, &abba_t0);
	ntfs_test_lock_hook = abba_hook;

	rc = pthread_create(&th_r, NULL, abba_rename_thread, ra);
	CHECK_MSG(rc == 0, "abba(%s): pthread_create rename: %d", what, rc);
	rc = pthread_create(&th_f, NULL, abba_fsync_thread, fa);
	CHECK_MSG(rc == 0, "abba(%s): pthread_create fsync: %d", what, rc);
	if (!th_r || !th_f) {
		ntfs_test_lock_hook = NULL;
		return false;
	}

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += ABBA_JOIN_WAIT_S;
	pthread_mutex_lock(&abba_mu);
	while (!(abba_rename_done && abba_fsync_done)) {
		if (pthread_cond_timedwait(&abba_cv, &abba_mu, &ts) ==
		    ETIMEDOUT)
			break;
	}
	done = abba_rename_done && abba_fsync_done;
	pthread_mutex_unlock(&abba_mu);
	ntfs_test_lock_hook = NULL;
	if (!done) {
		fprintf(stderr,
			"FAIL test_rename_abba(%s): deadlock — rename done=%d fsync done=%d\n",
			what, abba_rename_done, abba_fsync_done);
		checks++;
		failures++;
		fprintf(stderr, "%d checks, %d failures\n", checks, failures);
		fflush(stderr);
		_exit(1);
	}
	pthread_join(th_r, NULL);
	pthread_join(th_f, NULL);
	CHECK_MSG(abba_rename_rc == 0, "abba(%s): rename returned %d",
		  what, abba_rename_rc);
	CHECK_MSG(abba_fsync_rc == 0, "abba(%s): fsync returned %d",
		  what, abba_fsync_rc);
	return abba_rename_rc == 0 && abba_fsync_rc == 0;
}

static void test_rename_abba(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL, *target = NULL, *p = NULL, *q = NULL,
		     *s = NULL;
	struct abba_rename_arg ra;
	struct abba_fsync_arg fa;

	printf("test_rename_abba\n");

	/* Case A: same directory, existing target — rename root/f to
	 * root/target racing fsync(target) through the public API. */
	if (copy_fixture("abbaA") != 0) {
		fprintf(stderr, "SKIP test_rename_abba: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_rename_abba(A): mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_create(v.root, "f", 0100644, &f) == 0);
	CHECK(ntfs_create(v.root, "target", 0100644, &target) == 0);
	if (f && target) {
		ra = (struct abba_rename_arg){ v.root, "f", v.root, "target" };
		fa = (struct abba_fsync_arg){ target, false };
		if (abba_run(&ra, &fa, "A same-dir target")) {
			ntfs_inode_t *l = NULL;

			CHECK(ntfs_lookup(v.root, "target", &l) == 0);
			if (l)
				ntfs_inode_put(l);
			CHECK(ntfs_lookup(v.root, "f", &l) == -ENOENT);
			if (l)
				ntfs_inode_put(l);
		}
	}
	if (f)
		ntfs_inode_put(f);
	if (target)
		ntfs_inode_put(target);
	vol_down(&v);
	fsck_clean("abba-A");
	unlink(scratch);

	/* Case B: cross-directory, target parent descends from the
	 * source parent — rename P/f to P/Q/target racing dir-fsync(Q)
	 * driven directly (see the header comment). */
	f = target = NULL;
	if (copy_fixture("abbaB") != 0) {
		fprintf(stderr, "SKIP test_rename_abba(B): no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_rename_abba(B): mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_mkdir(v.root, "P", 0755, &p) == 0);
	if (p) {
		CHECK(ntfs_mkdir(p, "Q", 0755, &q) == 0);
		CHECK(ntfs_create(p, "f", 0100644, &f) == 0);
		if (q)
			CHECK(ntfs_create(q, "target", 0100644, &target) == 0);
	}
	if (p && q && f && target) {
		ra = (struct abba_rename_arg){ p, "f", q, "target" };
		fa = (struct abba_fsync_arg){ q, true };
		if (abba_run(&ra, &fa, "B descendant target dir")) {
			ntfs_inode_t *l = NULL;

			CHECK(ntfs_lookup(q, "target", &l) == 0);
			if (l)
				ntfs_inode_put(l);
			CHECK(ntfs_lookup(p, "f", &l) == -ENOENT);
			if (l)
				ntfs_inode_put(l);
		}
	}
	if (f)
		ntfs_inode_put(f);
	if (target)
		ntfs_inode_put(target);
	if (q)
		ntfs_inode_put(q);
	if (p)
		ntfs_inode_put(p);
	vol_down(&v);
	fsck_clean("abba-B");
	unlink(scratch);

	/* Case C (control): sibling directories — rename P/f to
	 * S/target racing dir-fsync(S). Completes on both trees. */
	f = target = p = q = s = NULL;
	if (copy_fixture("abbaC") != 0) {
		fprintf(stderr, "SKIP test_rename_abba(C): no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_rename_abba(C): mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_mkdir(v.root, "P", 0755, &p) == 0);
	CHECK(ntfs_mkdir(v.root, "S", 0755, &s) == 0);
	if (p)
		CHECK(ntfs_create(p, "f", 0100644, &f) == 0);
	if (s)
		CHECK(ntfs_create(s, "target", 0100644, &target) == 0);
	if (p && s && f && target) {
		ra = (struct abba_rename_arg){ p, "f", s, "target" };
		fa = (struct abba_fsync_arg){ s, true };
		if (abba_run(&ra, &fa, "C sibling target dir")) {
			ntfs_inode_t *l = NULL;

			CHECK(ntfs_lookup(s, "target", &l) == 0);
			if (l)
				ntfs_inode_put(l);
			CHECK(ntfs_lookup(p, "f", &l) == -ENOENT);
			if (l)
				ntfs_inode_put(l);
		}
	}
	if (f)
		ntfs_inode_put(f);
	if (target)
		ntfs_inode_put(target);
	if (s)
		ntfs_inode_put(s);
	if (p)
		ntfs_inode_put(p);
	vol_down(&v);
	fsck_clean("abba-C");
	unlink(scratch);

	/* Case D (control): no existing target — rename root/f to
	 * root/g racing fsync(f) through the public API. */
	f = NULL;
	if (copy_fixture("abbaD") != 0) {
		fprintf(stderr, "SKIP test_rename_abba(D): no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_rename_abba(D): mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_create(v.root, "f", 0100644, &f) == 0);
	if (f) {
		ra = (struct abba_rename_arg){ v.root, "f", v.root, "g" };
		fa = (struct abba_fsync_arg){ f, false };
		if (abba_run(&ra, &fa, "D no target")) {
			ntfs_inode_t *l = NULL;

			CHECK(ntfs_lookup(v.root, "g", &l) == 0);
			if (l)
				ntfs_inode_put(l);
			CHECK(ntfs_lookup(v.root, "f", &l) == -ENOENT);
			if (l)
				ntfs_inode_put(l);
		}
		ntfs_inode_put(f);
	}
	vol_down(&v);
	fsck_clean("abba-D");
	unlink(scratch);
}

/* ---- D16: resident iomap reads under mrec_lock ------------------------ */
/*
 * test_resident_iomap_race: upstream d9e00c457d4a, "ntfs: serialize resident
 * iomap reads with mrec_lock" (docs/D16-RESIDENT-IOMAP-READS-DESIGN.md §4).
 * ntfs_read_folio_resident() walked the MFT record with no lock while
 * link()/unlink() memmove the same record under base_ni->mrec_lock, so a
 * folio fill could copy torn length/offset fields and bytes. The test
 * forces the interleaving with the ntfs_test_lock_hook rendezvous (same
 * machinery as round 77's test_rename_abba): the reader thread fills
 * folio 0 of a 384-byte resident file through read_mapping_folio() and
 * pauses at the "resident_read" hook — after the lookup, with attr_len
 * and kattr computed, immediately before the memcpy — while the writer
 * thread unlinks the file's second name, which removes one $FILE_NAME
 * attribute and memmoves the $DATA value down by that record. Without
 * the fix the memcpy reads shifted bytes (first byte 96, want 0); with
 * the fix the unlink blocks on mrec_lock until the copy finishes, so
 * the bytes are exact and the writer is provably still blocked when the
 * reader proceeds. The file is 384 bytes, not 512, on purpose: after
 * the write the base record is 864/1024 bytes, leaving 160 free for
 * the second $FILE_NAME (96 bytes), so the link keeps both names in
 * the base record before $DATA. At 512 bytes the record is 992/1024
 * after the write and the link evacuates $FILE_NAME and
 * $SECURITY_DESCRIPTOR to an extent record behind a non-resident
 * $ATTRIBUTE_LIST, so the unlink never touches the base record and
 * the torn-bytes check cannot fire (probed 3 Dec: the 512-byte control
 * failed only the blocked-writer assertion). The hook-fired assertion guards against a vacuous
 * pass (an already-uptodate folio returns without calling read_folio),
 * and the no-writer assertion guards against one where the writer
 * thread never started in time. A 15 s join watchdog _exits(1) on a
 * deadlock, as in round 77.
 */
#define RESID_HOOK_WAIT_S 3
#define RESID_JOIN_WAIT_S 15
#define RESID_LEN 384

static pthread_mutex_t resid_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t resid_cv = PTHREAD_COND_INITIALIZER;
static int resid_reader_in;	/* reader reached the hook */
static int resid_reader_done;	/* reader thread finished */
static int resid_writer_started;	/* writer thread entered */
static int resid_writer_done;	/* writer finished the unlink */
static int resid_writer_rc;
static int resid_reader_blocked_writer;	/* writer still blocked at proceed */
static int resid_hook_no_writer;	/* writer never started in time */

static void resid_wait_for(int *flag)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += RESID_HOOK_WAIT_S;
	while (!*flag) {
		if (pthread_cond_timedwait(&resid_cv, &resid_mu, &ts) ==
		    ETIMEDOUT)
			break;
	}
}

static void resid_hook(const char *site)
{
	if (strcmp(site, "resident_read") != 0)
		return;
	pthread_mutex_lock(&resid_mu);
	resid_reader_in = 1;
	pthread_cond_broadcast(&resid_cv);
	resid_wait_for(&resid_writer_started);
	if (!resid_writer_started) {
		resid_hook_no_writer = 1;
		pthread_mutex_unlock(&resid_mu);
		return;
	}
	resid_wait_for(&resid_writer_done);
	resid_reader_blocked_writer = !resid_writer_done;
	pthread_mutex_unlock(&resid_mu);
}

struct resid_arg {
	ntfs_inode_t *root;
	struct inode *vi;
	u8 *out;
	int rc;
};

static void *resid_reader_thread(void *arg)
{
	struct resid_arg *a = arg;
	struct folio *folio;

	folio = read_mapping_folio(a->vi->i_mapping, 0, NULL);
	if (IS_ERR(folio)) {
		a->rc = (int)PTR_ERR(folio);
	} else {
		memcpy_from_folio((char *)a->out, folio, 0, RESID_LEN);
		folio_put(folio);
		a->rc = 0;
	}
	pthread_mutex_lock(&resid_mu);
	resid_reader_done = 1;
	pthread_cond_broadcast(&resid_cv);
	pthread_mutex_unlock(&resid_mu);
	return NULL;
}

static void *resid_writer_thread(void *arg)
{
	struct resid_arg *a = arg;
	int rc;

	pthread_mutex_lock(&resid_mu);
	resid_writer_started = 1;
	pthread_cond_broadcast(&resid_cv);
	resid_wait_for(&resid_reader_in);
	pthread_mutex_unlock(&resid_mu);
	rc = ntfs_unlink(a->root, "v2");
	pthread_mutex_lock(&resid_mu);
	resid_writer_done = 1;
	resid_writer_rc = rc;
	pthread_cond_broadcast(&resid_cv);
	pthread_mutex_unlock(&resid_mu);
	return NULL;
}

static void test_resident_iomap_race(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL;
	static u8 pattern[RESID_LEN];
	u8 out[RESID_LEN];
	struct resid_arg a;
	pthread_t th_r = 0, th_w = 0;
	struct timespec ts;
	bool done = false;
	int rc, i, first_diff = -1;

	printf("test_resident_iomap_race\n");
	for (i = 0; i < RESID_LEN; i++)
		pattern[i] = (u8)i;
	if (copy_fixture("resid") != 0) {
		fprintf(stderr, "SKIP test_resident_iomap_race: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_resident_iomap_race: mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_create(v.root, "v", 0100644, &f) == 0);
	if (!f)
		goto out;
	CHECK(ntfs_write(f, pattern, RESID_LEN, 0) == (ssize_t)RESID_LEN);
	CHECK_MSG(!NInoNonResident(NTFS_I((struct inode *)f)),
		  "resid: file went non-resident after a 384-byte write");
	CHECK(ntfs_link(f, v.root, "v2") == 0);
	/* Drop folio 0 so the reader's fill really runs through
	 * ntfs_read_folio_resident(). */
	invalidate_inode_pages2_range(((struct inode *)f)->i_mapping, 0, 0);

	pthread_mutex_lock(&resid_mu);
	resid_reader_in = resid_reader_done = 0;
	resid_writer_started = resid_writer_done = 0;
	resid_writer_rc = 0;
	resid_reader_blocked_writer = 0;
	resid_hook_no_writer = 0;
	pthread_mutex_unlock(&resid_mu);
	memset(out, 0, sizeof(out));
	a = (struct resid_arg){ v.root, (struct inode *)f, out, -1 };
	ntfs_test_lock_hook = resid_hook;
	rc = pthread_create(&th_r, NULL, resid_reader_thread, &a);
	CHECK_MSG(rc == 0, "resid: pthread_create reader: %d", rc);
	rc = pthread_create(&th_w, NULL, resid_writer_thread, &a);
	CHECK_MSG(rc == 0, "resid: pthread_create writer: %d", rc);
	if (!th_r || !th_w) {
		ntfs_test_lock_hook = NULL;
		goto out_put;
	}
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += RESID_JOIN_WAIT_S;
	pthread_mutex_lock(&resid_mu);
	while (!(resid_reader_done && resid_writer_done)) {
		if (pthread_cond_timedwait(&resid_cv, &resid_mu, &ts) ==
		    ETIMEDOUT)
			break;
	}
	done = resid_reader_done && resid_writer_done;
	pthread_mutex_unlock(&resid_mu);
	ntfs_test_lock_hook = NULL;
	if (!done) {
		fprintf(stderr,
			"FAIL test_resident_iomap_race: deadlock — reader done=%d writer done=%d\n",
			resid_reader_done, resid_writer_done);
		checks++;
		failures++;
		fprintf(stderr, "%d checks, %d failures\n", checks, failures);
		fflush(stderr);
		_exit(1);
	}
	pthread_join(th_r, NULL);
	pthread_join(th_w, NULL);
	CHECK_MSG(resid_reader_in,
		  "resid: hook never fired — folio was already uptodate");
	CHECK_MSG(!resid_hook_no_writer,
		  "resid: writer never started — race not exercised");
	CHECK_MSG(a.rc == 0, "resid: reader returned %d", a.rc);
	CHECK_MSG(resid_writer_rc == 0, "resid: unlink returned %d",
		  resid_writer_rc);
	CHECK_MSG(resid_reader_blocked_writer,
		  "resid: unlink completed before the copy — reader not serialized");
	for (i = 0; i < RESID_LEN; i++) {
		if (out[i] != pattern[i]) {
			first_diff = i;
			break;
		}
	}
	CHECK_MSG(first_diff < 0,
		  "resid: torn read — out[%d] = %u, want %u",
		  first_diff, out[first_diff], pattern[first_diff]);
out_put:
	if (f)
		ntfs_inode_put(f);
out:
	vol_down(&v);
	fsck_clean("resid");
	unlink(scratch);
}

/* ---- G44: direct ADS read/write under the base record lock ----------- */
/*
 * test_direct_ads_race: G44 (round 108, docs/G44-DIRECT-ADS-LOCK-DESIGN.md).
 * resident_read()/resident_write() took the attribute inode's own
 * mrec_lock for a named $DATA stream, a distinct mutex the link/unlink
 * writers never take — so a direct ADS read/write raced the same
 * record memmove the D16 folio fix closes. The test forces the
 * interleaving with the ntfs_test_lock_hook rendezvous (same machinery
 * as test_resident_iomap_race): the reader thread reads a 384-byte
 * resident named stream ("user.stream", created by the public
 * ntfs_setxattr, which stores xattrs as named $DATA) through
 * ntfs_getxattr and pauses at the
 * "resident_read_direct" hook — after the lookup, immediately before
 * the memcpy — while the unlink thread unlinks the file's second name,
 * which removes one $FILE_NAME attribute and memmoves the $DATA value
 * down by that record. Without the fix the memcpy reads shifted bytes
 * (first byte 96, want 0); with the fix the unlink blocks on the base
 * record's lock until the copy finishes, so the bytes are exact and
 * the unlinker is provably still blocked when the reader proceeds.
 * The write phase mirrors it: the writer thread replaces the stream
 * with a distinct pattern through ntfs_setxattr and pauses at the
 * "resident_write_direct" hook, while a second unlink runs; without
 * the fix the write lands at the pre-move offset and the read-back is
 * a mix of the old and new patterns. The stream is 384 bytes on
 * purpose (same record-size reasoning as test_resident_iomap_race:
 * the base record stays under 1024 bytes with both $FILE_NAMEs in
 * it). A 15 s join watchdog _exits(1) on a deadlock, as in round 77.
 */
#define ADS_HOOK_WAIT_S 3
#define ADS_JOIN_WAIT_S 60
#define ADS_LEN 384
#define ADS_NAME "user.stream"

static pthread_mutex_t ads_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ads_cv = PTHREAD_COND_INITIALIZER;
static int ads_hook_in;		/* hook-pauser reached the hook */
static int ads_hook_done;		/* hook-pauser thread finished */
static int ads_unlink_started;		/* unlink thread entered */
static int ads_unlink_done;		/* unlink thread finished */
static int ads_unlink_rc;
static int ads_unlink_blocked;		/* unlinker still blocked at proceed */
static int ads_hook_no_unlink;		/* unlinker never started in time */
/* G64 (round 123): thread-local, set by the metadata-race mutator
 * so its own preads skip the rendezvous (see ads_hook). */
static __thread int meta_in_mutator;

static void ads_wait_for_s(int *flag, int secs)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += secs;
	while (!*flag) {
		if (pthread_cond_timedwait(&ads_cv, &ads_mu, &ts) ==
		    ETIMEDOUT)
			break;
	}
}

static void ads_wait_for(int *flag)
{
	ads_wait_for_s(flag, ADS_HOOK_WAIT_S);
}

static void ads_hook(const char *site)
{
	if (strcmp(site, "resident_read_direct") != 0 &&
	    strcmp(site, "resident_write_direct") != 0 &&
	    strcmp(site, "attr_pwrite_resident") != 0 &&
	    strcmp(site, "attr_pread_resident") != 0)
		return;
	/*
	 * G64 (round 123): the metadata-race mutator (grow thread)
	 * itself preads $DATA during the resident -> non-resident
	 * conversion, which would re-enter this hook and wait for
	 * its own completion. The mutator sets the thread-local
	 * flag so its own preads pass straight through; only the
	 * reader thread rendezvous here.
	 */
	if (strcmp(site, "attr_pread_resident") == 0 && meta_in_mutator)
		return;
	pthread_mutex_lock(&ads_mu);
	ads_hook_in = 1;
	pthread_cond_broadcast(&ads_cv);
	ads_wait_for(&ads_unlink_started);
	if (!ads_unlink_started) {
		ads_hook_no_unlink = 1;
		pthread_mutex_unlock(&ads_mu);
		return;
	}
	/*
	 * G64 (round 123): the grow mutator does a journal
	 * transaction + cluster allocation, which is slow on
	 * this VM — give it 20 s to finish its memmove before
	 * declaring the reader serialized. The ADS sites keep
	 * the 3 s wait (their mutator is a bare unlink).
	 */
	if (strcmp(site, "attr_pread_resident") == 0)
		ads_wait_for_s(&ads_unlink_done, 20);
	else
		ads_wait_for(&ads_unlink_done);
	ads_unlink_blocked = !ads_unlink_done;
	pthread_mutex_unlock(&ads_mu);
}

struct ads_arg {
	ntfs_inode_t *root;
	ntfs_inode_t *f;
	u8 *out;
	const u8 *wpat;
	int rc;
	const char *unlink_name;
};

static void *ads_read_thread(void *arg)
{
	struct ads_arg *a = arg;
	size_t len = 0;
	int n;

	n = ntfs_getxattr(a->f, ADS_NAME, a->out, ADS_LEN, &len);
	a->rc = (n == 0 && len == ADS_LEN) ? 0 : (n ? n : -EIO);
	pthread_mutex_lock(&ads_mu);
	ads_hook_done = 1;
	pthread_cond_broadcast(&ads_cv);
	pthread_mutex_unlock(&ads_mu);
	return NULL;
}

/* The ADS name as UTF-16, built the way c13_quota_o_name is. */
static __le16 ads_uname[] = {
	cpu_to_le16('u'), cpu_to_le16('s'), cpu_to_le16('e'),
	cpu_to_le16('r'), cpu_to_le16('.'), cpu_to_le16('s'),
	cpu_to_le16('t'), cpu_to_le16('r'), cpu_to_le16('e'),
	cpu_to_le16('a'), cpu_to_le16('m'), 0
};

static void *ads_write_thread(void *arg)
{
	struct ads_arg *a = arg;
	struct inode *ads_vi;
	ssize_t n;

	/* Direct ntfs_write on the ADS inode (opened via ntfs_attr_iget,
	 * which layout.h/inode.h already declare for this file).
	 * Unlike ntfs_setxattr it begins no journal transaction (the
	 * cwrite begin in do_write is compressed-only), so the unlinker
	 * is not serialized behind the writer's transaction and the race
	 * is exposed: on the unfixed tree resident_write takes the ADS's
	 * own mrec_lock, which the unlinker never takes, so the unlink
	 * completes mid-write and the memcpy lands at the stale offset. */
	ads_vi = ntfs_attr_iget((struct inode *)a->f, AT_DATA, ads_uname,
				(u32)(sizeof(ads_uname) /
				      sizeof(ads_uname[0]) - 1));
	if (IS_ERR(ads_vi)) {
		a->rc = -ENOENT;
		goto done;
	}
	n = ntfs_write((ntfs_inode_t *)ads_vi, a->wpat, ADS_LEN, 0);
	a->rc = (n == (ssize_t)ADS_LEN) ? 0 : (int)n;
	iput(ads_vi);
done:
	pthread_mutex_lock(&ads_mu);
	ads_hook_done = 1;
	pthread_cond_broadcast(&ads_cv);
	pthread_mutex_unlock(&ads_mu);
	return NULL;
}

static void *ads_pwrite_thread(void *arg)
{
	struct ads_arg *a = arg;
	struct inode *ads_vi;
	s64 n;

	/* Direct ntfs_inode_attr_pwrite on the ADS inode (opened via
	 * ntfs_attr_iget, which inode.h already declares for this file).
	 * Unlike ntfs_write it goes through the pwrite path (not
	 * resident_write, fixed in G44), and unlike ntfs_setxattr it
	 * begins no journal transaction, so the unlinker is not
	 * serialized behind the writer and the race is exposed: on the
	 * unfixed tree pwrite takes no lock across the resident memcpy,
	 * so the unlink completes mid-write and the copy lands at the
	 * stale offset. */
	ads_vi = ntfs_attr_iget((struct inode *)a->f, AT_DATA, ads_uname,
				(u32)(sizeof(ads_uname) /
				      sizeof(ads_uname[0]) - 1));
	if (IS_ERR(ads_vi)) {
		a->rc = -ENOENT;
		goto done;
	}
	n = ntfs_inode_attr_pwrite(ads_vi, 0, ADS_LEN, (u8 *)a->wpat, false);
	a->rc = (n == (s64)ADS_LEN) ? 0 : (int)n;
	iput(ads_vi);
done:
	pthread_mutex_lock(&ads_mu);
	ads_hook_done = 1;
	pthread_cond_broadcast(&ads_cv);
	pthread_mutex_unlock(&ads_mu);
	return NULL;
}

static void *ads_unlink_thread(void *arg)
{
	struct ads_arg *a = arg;
	int rc;

	pthread_mutex_lock(&ads_mu);
	ads_unlink_started = 1;
	pthread_cond_broadcast(&ads_cv);
	ads_wait_for(&ads_hook_in);
	pthread_mutex_unlock(&ads_mu);
	rc = ntfs_unlink(a->root, a->unlink_name);
	pthread_mutex_lock(&ads_mu);
	ads_unlink_done = 1;
	ads_unlink_rc = rc;
	pthread_cond_broadcast(&ads_cv);
	pthread_mutex_unlock(&ads_mu);
	return NULL;
}

static void ads_join_both(pthread_t th_h, pthread_t th_u, const char *phase)
{
	struct timespec ts;
	bool done = false;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += ADS_JOIN_WAIT_S;
	pthread_mutex_lock(&ads_mu);
	while (!(ads_hook_done && ads_unlink_done)) {
		if (pthread_cond_timedwait(&ads_cv, &ads_mu, &ts) ==
		    ETIMEDOUT)
			break;
	}
	done = ads_hook_done && ads_unlink_done;
	pthread_mutex_unlock(&ads_mu);
	ntfs_test_lock_hook = NULL;
	if (!done) {
		fprintf(stderr,
			"FAIL test_direct_ads_race (%s): deadlock — hook done=%d unlink done=%d\n",
			phase, ads_hook_done, ads_unlink_done);
		checks++;
		failures++;
		fprintf(stderr, "%d checks, %d failures\n", checks, failures);
		fflush(stderr);
		_exit(1);
	}
	pthread_join(th_h, NULL);
	pthread_join(th_u, NULL);
}

static void ads_reset(void)
{
	pthread_mutex_lock(&ads_mu);
	ads_hook_in = ads_hook_done = 0;
	ads_unlink_started = ads_unlink_done = 0;
	ads_unlink_rc = 0;
	ads_unlink_blocked = 0;
	ads_hook_no_unlink = 0;
	pthread_mutex_unlock(&ads_mu);
}

static void test_direct_ads_race(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL;
	static u8 pattern_a[ADS_LEN];
	static u8 pattern_b[ADS_LEN];
	u8 out[ADS_LEN];
	struct ads_arg a;
	pthread_t th_h = 0, th_u = 0;
	int rc, i, first_diff = -1;

	printf("test_direct_ads_race\n");
	for (i = 0; i < ADS_LEN; i++) {
		pattern_a[i] = (u8)i;
		pattern_b[i] = (u8)(255 - i);
	}
	if (copy_fixture("ads-race") != 0) {
		fprintf(stderr, "SKIP test_direct_ads_race: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_direct_ads_race: mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_create(v.root, "v", 0100644, &f) == 0);
	if (!f)
		goto out;
	CHECK(ntfs_setxattr(f, ADS_NAME, pattern_a, ADS_LEN, 0) == 0);
	/* Sanity: the stream reads back exact before the race. */
	memset(out, 0, sizeof(out));
	{
		size_t len = 0;

		CHECK(ntfs_getxattr(f, ADS_NAME, out, ADS_LEN, &len) == 0);
		CHECK(len == ADS_LEN);
	}
	CHECK_MSG(memcmp(out, pattern_a, ADS_LEN) == 0,
		  "ads: setup read-back is not the written pattern");
	CHECK(ntfs_link(f, v.root, "v2") == 0);

	/* ---- read phase: ntfs_getxattr vs unlink("v2") ---- */
	ads_reset();
	memset(out, 0, sizeof(out));
	a = (struct ads_arg){ v.root, f, out, NULL, -1, "v2" };
	ntfs_test_lock_hook = ads_hook;
	rc = pthread_create(&th_h, NULL, ads_read_thread, &a);
	CHECK_MSG(rc == 0, "ads: pthread_create reader: %d", rc);
	rc = pthread_create(&th_u, NULL, ads_unlink_thread, &a);
	CHECK_MSG(rc == 0, "ads: pthread_create unlinker: %d", rc);
	if (!th_h || !th_u) {
		ntfs_test_lock_hook = NULL;
		goto out_put;
	}
	ads_join_both(th_h, th_u, "read");
	CHECK_MSG(ads_hook_in,
		  "ads: hook never fired — read did not reach resident_read");
	CHECK_MSG(!ads_hook_no_unlink,
		  "ads: unlinker never started — race not exercised");
	CHECK_MSG(a.rc == 0, "ads: reader returned %d", a.rc);
	CHECK_MSG(ads_unlink_rc == 0, "ads: unlink returned %d",
		  ads_unlink_rc);
	CHECK_MSG(ads_unlink_blocked,
		  "ads: unlink completed before the copy — reader not serialized");
	for (i = 0; i < ADS_LEN; i++) {
		if (out[i] != pattern_a[i]) {
			first_diff = i;
			break;
		}
	}
	CHECK_MSG(first_diff < 0,
		  "ads: torn read — out[%d] = %u, want %u",
		  first_diff, out[first_diff], pattern_a[first_diff]);

	/* ---- write phase: ntfs_setxattr vs unlink("v3") ---- */
	CHECK(ntfs_link(f, v.root, "v3") == 0);
	ads_reset();
	th_h = th_u = 0;
	a = (struct ads_arg){ v.root, f, out, pattern_b, -1, "v3" };
	ntfs_test_lock_hook = ads_hook;
	rc = pthread_create(&th_h, NULL, ads_write_thread, &a);
	CHECK_MSG(rc == 0, "ads: pthread_create writer: %d", rc);
	rc = pthread_create(&th_u, NULL, ads_unlink_thread, &a);
	CHECK_MSG(rc == 0, "ads: pthread_create unlinker: %d", rc);
	if (!th_h || !th_u) {
		ntfs_test_lock_hook = NULL;
		goto out_put;
	}
	ads_join_both(th_h, th_u, "write");
	CHECK_MSG(ads_hook_in,
		  "ads: hook never fired — write did not reach resident_write");
	CHECK_MSG(!ads_hook_no_unlink,
		  "ads: unlinker never started — race not exercised");
	CHECK_MSG(a.rc == 0, "ads: writer returned %d", a.rc);
	CHECK_MSG(ads_unlink_rc == 0, "ads: unlink returned %d",
		  ads_unlink_rc);
	CHECK_MSG(ads_unlink_blocked,
		  "ads: unlink completed before the copy — writer not serialized");
	/* Read the stream back: it must be exactly pattern B. */
	memset(out, 0, sizeof(out));
	{
		size_t len = 0;

		CHECK(ntfs_getxattr(f, ADS_NAME, out, ADS_LEN, &len) == 0);
		CHECK(len == ADS_LEN);
	}
	first_diff = -1;
	for (i = 0; i < ADS_LEN; i++) {
		if (out[i] != pattern_b[i]) {
			first_diff = i;
			break;
		}
	}
	CHECK_MSG(first_diff < 0,
		  "ads: torn write — out[%d] = %u, want %u",
		  first_diff, out[first_diff], pattern_b[first_diff]);
out_put:
	if (f)
		ntfs_inode_put(f);
out:
	vol_down(&v);
	fsck_clean("ads-race");
	unlink(scratch);
}

/*
 * test_direct_ads_pwrite_race: G63 (round 122, docs/G63-ATTR-PWRITE-LOCK-DESIGN.md).
 * ntfs_inode_attr_pwrite() took NO lock across the resident memcpy —
 * it took the attribute inode's own mrec_lock only around
 * ntfs_enlarge_attribute, then wrote unlocked — so a direct pwrite of
 * a resident named $DATA stream raced the same record memmove the G44
 * fix closes for pread/resident_read/resident_write. The test forces
 * the interleaving with the ntfs_test_lock_hook rendezvous (same
 * machinery as test_direct_ads_race): the writer thread replaces the
 * 384-byte resident stream through ntfs_inode_attr_pwrite() directly
 * on the ADS inode (neither ntfs_write, which is fixed, nor
 * ntfs_setxattr, which begins a journal transaction that serializes
 * the unlinker, can drive this race) and pauses at the
 * "attr_pwrite_resident" hook — after lookup + enlarge, before the
 * memcpy — while the unlink thread unlinks the file's second name,
 * which removes one $FILE_NAME attribute and memmoves the $DATA value
 * down by that record. Without the fix the memcpy lands at the stale
 * offset (read-back is a mix of the old and new patterns); with the
 * fix the unlink blocks on the base record's lock until the copy
 * finishes, so the bytes are exact and the unlinker is provably still
 * blocked when the writer proceeds. A 15 s join watchdog _exits(1) on
 * a deadlock, as in round 77.
 */
static void test_direct_ads_pwrite_race(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL;
	static u8 pattern_a[ADS_LEN];
	static u8 pattern_b[ADS_LEN];
	u8 out[ADS_LEN];
	struct ads_arg a;
	pthread_t th_h = 0, th_u = 0;
	int rc, i, first_diff = -1;

	printf("test_direct_ads_pwrite_race\n");
	for (i = 0; i < ADS_LEN; i++) {
		pattern_a[i] = (u8)i;
		pattern_b[i] = (u8)(255 - i);
	}
	if (copy_fixture("ads-pwrite-race") != 0) {
		fprintf(stderr, "SKIP test_direct_ads_pwrite_race: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_direct_ads_pwrite_race: mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_create(v.root, "v", 0100644, &f) == 0);
	if (!f)
		goto out;
	CHECK(ntfs_setxattr(f, ADS_NAME, pattern_a, ADS_LEN, 0) == 0);
	/* Sanity: the stream reads back exact before the race. */
	memset(out, 0, sizeof(out));
	{
		size_t len = 0;

		CHECK(ntfs_getxattr(f, ADS_NAME, out, ADS_LEN, &len) == 0);
		CHECK(len == ADS_LEN);
	}
	CHECK_MSG(memcmp(out, pattern_a, ADS_LEN) == 0,
		  "ads-pwrite: setup read-back is not the written pattern");
	CHECK(ntfs_link(f, v.root, "v2") == 0);

	/* ---- write phase: ntfs_inode_attr_pwrite vs unlink("v2") ---- */
	ads_reset();
	th_h = th_u = 0;
	a = (struct ads_arg){ v.root, f, out, pattern_b, -1, "v2" };
	ntfs_test_lock_hook = ads_hook;
	rc = pthread_create(&th_h, NULL, ads_pwrite_thread, &a);
	CHECK_MSG(rc == 0, "ads-pwrite: pthread_create writer: %d", rc);
	rc = pthread_create(&th_u, NULL, ads_unlink_thread, &a);
	CHECK_MSG(rc == 0, "ads-pwrite: pthread_create unlinker: %d", rc);
	if (!th_h || !th_u) {
		ntfs_test_lock_hook = NULL;
		goto out_put;
	}
	ads_join_both(th_h, th_u, "pwrite");
	CHECK_MSG(ads_hook_in,
		  "ads-pwrite: hook never fired — write did not reach attr_pwrite_resident");
	CHECK_MSG(!ads_hook_no_unlink,
		  "ads-pwrite: unlinker never started — race not exercised");
	CHECK_MSG(a.rc == 0, "ads-pwrite: writer returned %d", a.rc);
	CHECK_MSG(ads_unlink_rc == 0, "ads-pwrite: unlink returned %d",
		  ads_unlink_rc);
	CHECK_MSG(ads_unlink_blocked,
		  "ads-pwrite: unlink completed before the copy — writer not serialized");
	/* Read the stream back: it must be exactly pattern B. */
	memset(out, 0, sizeof(out));
	{
		size_t len = 0;

		CHECK(ntfs_getxattr(f, ADS_NAME, out, ADS_LEN, &len) == 0);
		CHECK(len == ADS_LEN);
	}
	first_diff = -1;
	for (i = 0; i < ADS_LEN; i++) {
		if (out[i] != pattern_b[i]) {
			first_diff = i;
			break;
		}
	}
	CHECK_MSG(first_diff < 0,
		  "ads-pwrite: torn write — out[%d] = %u, want %u",
		  first_diff, out[first_diff], pattern_b[first_diff]);
out_put:
	if (f)
		ntfs_inode_put(f);
out:
	vol_down(&v);
	fsck_clean("ads-pwrite-race");
	unlink(scratch);
}

/*
 * G64 (round 123): a metadata read must not race a record mutation.
 *
 * The defect: ntfs_inode_attr_pread() took the ATTRIBUTE inode's
 * own mrec_lock for a resident metadata stream ($EA here), but the
 * record mutators take the BASE record's lock. A concurrent
 * mutation that moves attributes inside the base record can
 * therefore run while a pread is copying the $EA bytes out of it,
 * tearing the read.
 *
 * Why the mutator is a $DATA grow, not an unlink: the unlink path
 * takes the $EA attribute inode's lock while staging (so it is
 * already serialized behind the pread's attr lock and the race
 * never opens through it — verified: the unlink variant of this
 * test passed on the unfixed tree). Growing $DATA from resident
 * to non-resident rewrites the $DATA record and its mapping pairs
 * under the base lock only, never touching the $EA lock — the
 * exact shape the G64 retarget closes.
 *
 * The test forces the interleaving with the ntfs_test_lock_hook
 * rendezvous (same machinery as the G44/G63 direct-ADS races):
 * the reader pauses at "attr_pread_resident", the grow thread
 * starts growing $DATA, and both proceed. With the fix the reader
 * holds the base record's lock across the copy, so the grow blocks
 * until the copy is done and the stream reads back exact.
 * Without the fix the grow's memmove runs mid-copy and the bytes
 * come back shifted/torn.
 *
 * Sizing (same reasoning as the G44 test): the record is ~560
 * bytes after create (the driver also stores the three hidden
 * WSL EAs in $EA); $EA_INFORMATION + the $EA stream with the
 * 128-byte user.big entry is ~200 bytes, so the record is ~760
 * bytes — well inside one 1024-byte record, no $ATTRIBUTE_LIST,
 * $EA stays resident. Growing $DATA to 64 KiB + 4 KiB converts it
 * resident -> non-resident and shifts $EA by the mapping-pairs
 * delta, the exact torn-read the hook exposes.
 */
#define META_OUT_MAX 512
#define META_GROW_OFF 65536
#define META_GROW_LEN 4096
static s64 meta_read_len = -1;

static void *meta_read_thread(void *arg)
{
	struct ads_arg *a = arg;
	void *data;
	s64 len = 0;

	data = ntfs_attr_readall(NTFS_I(a->f), AT_EA, NULL, 0, &len);
	if (IS_ERR(data)) {
		a->rc = PTR_ERR(data);
		goto done;
	}
	if (!data) {
		a->rc = -ENODATA;
		goto done;
	}
	meta_read_len = len;
	if (len > 0 && len <= META_OUT_MAX)
		memcpy(a->out, data, len);
	a->rc = 0;
	kvfree(data);
done:
	pthread_mutex_lock(&ads_mu);
	ads_hook_done = 1;
	pthread_cond_broadcast(&ads_cv);
	pthread_mutex_unlock(&ads_mu);
	return NULL;
}

static void *meta_grow_thread(void *arg)
{
	struct ads_arg *a = arg;
	static u8 growbuf[META_GROW_LEN];
	ssize_t n;
	int i;

	for (i = 0; i < META_GROW_LEN; i++)
		growbuf[i] = (u8)(i * 3 + 1);
	pthread_mutex_lock(&ads_mu);
	ads_unlink_started = 1;
	pthread_cond_broadcast(&ads_cv);
	ads_wait_for(&ads_hook_in);
	pthread_mutex_unlock(&ads_mu);
	meta_in_mutator = 1;
	n = ntfs_write(a->f, growbuf, META_GROW_LEN, META_GROW_OFF);
	meta_in_mutator = 0;
	pthread_mutex_lock(&ads_mu);
	ads_unlink_done = 1;
	ads_unlink_rc = (n == (ssize_t)META_GROW_LEN) ? 0 : (int)n;
	pthread_cond_broadcast(&ads_cv);
	pthread_mutex_unlock(&ads_mu);
	return NULL;
}

static void test_direct_metadata_pread_race(void)
{
	struct vol v;
	ntfs_inode_t *f = NULL;
	static u8 pattern[ADS_LEN];
	static u8 expected[META_OUT_MAX];
	static u8 out[META_OUT_MAX];
	struct ads_arg a;
	pthread_t th_h = 0, th_u = 0;
	int rc, i, first_diff = -1;
	s64 expected_len = -1;

	printf("test_direct_metadata_pread_race\n");
	for (i = 0; i < ADS_LEN; i++)
		pattern[i] = (u8)(i * 7 + 3);
	if (copy_fixture("meta-pread-race") != 0) {
		fprintf(stderr, "SKIP test_direct_metadata_pread_race: no fixture\n");
		return;
	}
	if (vol_up(&v, 022, 022, 501, 20)) {
		fprintf(stderr, "SKIP test_direct_metadata_pread_race: mount failed\n");
		unlink(scratch);
		return;
	}
	CHECK(ntfs_create(v.root, "v", 0100644, &f) == 0);
	if (!f)
		goto out;
	CHECK(ntfs_setxattr(f, ADS_NAME, pattern, ADS_LEN, 0) == 0);
	/* $DATA exists and is resident (7 bytes); the grow thread
	 * converts it non-resident, which rewrites the record. */
	CHECK(ntfs_write(f, "payload", 7, 0) == 7);
	/* Sanity: the stream reads back exact before the race, and
	 * the saved bytes are the expected result for the race phase. */
	{
		void *data = ntfs_attr_readall(NTFS_I(f), AT_EA, NULL, 0,
					       &expected_len);

		CHECK_MSG(!IS_ERR(data),
			  "meta-pread: setup readall returned ERR_PTR(%ld)",
			  (long)(IS_ERR(data) ? PTR_ERR(data) : 0));
		CHECK_MSG(data != NULL, "meta-pread: setup readall is NULL");
		if (data && !IS_ERR(data)) {
			CHECK_MSG(expected_len > 0 && expected_len <= META_OUT_MAX,
				  "meta-pread: setup readall len %lld",
				  (long long)expected_len);
			if (expected_len > 0 && expected_len <= META_OUT_MAX)
				memcpy(expected, data, expected_len);
			kvfree(data);
		}
	}

	/* ---- read phase: ntfs_attr_readall($EA) vs $DATA grow ---- */
	ads_reset();
	meta_read_len = -1;
	th_h = th_u = 0;
	a = (struct ads_arg){ v.root, f, out, NULL, -1, "grow" };
	ntfs_test_lock_hook = ads_hook;
	rc = pthread_create(&th_h, NULL, meta_read_thread, &a);
	CHECK_MSG(rc == 0, "meta-pread: pthread_create reader: %d", rc);
	rc = pthread_create(&th_u, NULL, meta_grow_thread, &a);
	CHECK_MSG(rc == 0, "meta-pread: pthread_create grower: %d", rc);
	if (!th_h || !th_u) {
		ntfs_test_lock_hook = NULL;
		goto out_put;
	}
	ads_join_both(th_h, th_u, "meta-pread");
	CHECK_MSG(ads_hook_in,
		  "meta-pread: hook never fired — read did not reach attr_pread_resident");
	CHECK_MSG(!ads_hook_no_unlink,
		  "meta-pread: grower never started — race not exercised");
	CHECK_MSG(a.rc == 0, "meta-pread: reader returned %d", a.rc);
	CHECK_MSG(ads_unlink_rc == 0, "meta-pread: grow returned %d",
		  ads_unlink_rc);
	CHECK_MSG(ads_unlink_blocked,
		  "meta-pread: grow completed before the copy — reader not serialized");
	CHECK_MSG(meta_read_len == expected_len,
		  "meta-pread: read len %lld, want %lld",
		  (long long)meta_read_len, (long long)expected_len);
	first_diff = -1;
	for (i = 0; i < expected_len && i < META_OUT_MAX; i++) {
		if (out[i] != expected[i]) {
			first_diff = i;
			break;
		}
	}
	CHECK_MSG(first_diff < 0,
		  "meta-pread: torn read — out[%d] = %u, want %u",
		  first_diff, out[first_diff], expected[first_diff]);
out_put:
	if (f)
		ntfs_inode_put(f);
out:
	vol_down(&v);
	fsck_clean("meta-pread-race");
	unlink(scratch);
}

int main(void)
{
	test_hard_links();
	test_hard_link_refusals();
	test_many_links();
	test_symlinks();
	test_wsl_special_file_survives_remount();
	test_symlink_filename_union_is_the_tag();
	test_symlink_tag_choice();
	test_reparse_index_failure_propagates();
	test_windows_dir_links();
	test_hard_link_dir_symlink_in_session();
	test_native_symlink_option();
	test_sdmode_wiring();
	test_sd_alloc();
	test_sdh_short_entry();
	test_interix_symlinks();
	test_symlink_ea_migration();
	test_symlink_to_directory_is_a_directory_record();
	test_time_conversion();
	test_timestamps();
	test_permissions();
	test_mft_alloc_usa_ofs_validated();
	test_lookup_err_mref_normalized();
	test_nonres_attr_validation();
	test_ea_final_size_validated();
	test_ea_first_set_same_mount_get();
	test_getxattr_erange();
	test_folio_fullpage_write();
	test_size_extension_zeroes();
	test_readall_error_propagates();
	test_hasea_untouched_on_set_failure();
	test_ctime_untouched_on_setxattr_failure();
	test_attr_add_enospc_fallback();
	test_ib_sync_write_no_post_fixup();
	test_reparse_dt_unknown_on_lookup_failure();
	test_reserved_lxattr_rejected();
	test_attrlist_update_inactive_sb();
	test_ea_stream_rewrite();
	test_ea_pair_teardown();
	test_mft_free_records_track_extension();
	test_quota_o_sid_collation();
	test_quota_o_g39_stale_ia_open();
	test_rename_abba();
	test_resident_iomap_race();
	test_direct_ads_race();
	test_direct_ads_pwrite_race();
	test_direct_metadata_pread_race();
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
