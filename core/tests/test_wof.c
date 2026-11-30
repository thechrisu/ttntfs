/*
 * test_wof.c - WOF (Windows Overlay Filter) detection.
 *
 * Round 42, docs/WOF-DESIGN.md §4 step 5: a WOF-compressed file is
 * detected at inode load (NInoWofCompressed, set from the REPARSE_TAG_WOF
 * payload) and every path that would read or mutate it refuses with
 * -EOPNOTSUPP, because the unnamed $DATA is a sparse stream holding no
 * data: reading it through the ordinary path would return silent zeros.
 *
 * The fixture is a driver-made sparse file that tools/mkfixtures/
 * patch_wof.py turns into what Windows leaves after `compact /c
 * /exe:XPRESS4K` (and, for the two lenient-parse cases, a WIM-provider
 * payload and an unknown format). No Windows round trip, no checked-in
 * image: the image is built with mkntfs, the file is made through the
 * driver, the patcher rewrites the record, and the test remounts.
 *
 * Discriminating: without the detection commit, ntfs_read on the patched
 * file returns the 8 KiB of zeros the all-hole sparse $DATA holds, and a
 * caller would take those zeros for the file's content. With it, the
 * read refuses -EOPNOTSUPP before any folio is touched.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "ntfscore.h"
#include "ntfsport/bdev.h"
#include "ntfs_image.h"
#include "../ntfs/ea.h"
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/xattr.h>

/* FILE_ATTR_* bits for ntfs_new_attr_flags() (core/ntfs/layout.h). */
#define FATTR_SPARSE		0x00000200u
#define FATTR_REPARSE_POINT	0x00000400u
#define FATTR_COMPRESSED	0x00000800u
#define FATTR_ARCHIVE		0x00000020u
#define FATTR_READONLY		0x00000001u

#define IO_REPARSE_TAG_WOF	0x80000017u

static int failures, checks;

#define CHECK(cond) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	}								\
} while (0)

#define CHECK_MSG(cond, fmt, ...) do {					\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: " fmt "\n",			\
			__FILE__, __LINE__, ##__VA_ARGS__);		\
	}								\
} while (0)

#define CHECK_EQ(got, want, what) do {					\
	long long _g = (long long)(got), _w = (long long)(want);	\
	checks++;							\
	if (_g != _w) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s = %lld, expected %lld\n",	\
			__FILE__, __LINE__, (what), _g, _w);		\
	}								\
} while (0)

static const char *scratch_dir(void)
{
	const char *t = getenv("TMPDIR");
	return t && *t ? t : "/tmp";
}

static const char *tool(const char *env, const char *def)
{
	const char *t = getenv(env);
	return t && *t ? t : def;
}

/* ---- scratch image --------------------------------------------------- */

static char scratch[1024];

static struct ntfs_bdev *g_dev;
static ntfs_volume_t *g_vol;

/* A fresh mkntfs volume of @mb megabytes with 4 KiB clusters, so a
 * sparse $DATA behaves the way it does on a real Windows volume. */
static int make_image(const char *tag, unsigned mb)
{
	char cmd[2048];

	snprintf(scratch, sizeof(scratch), "%s/ttntfs-wof-%d-%s.img",
		 scratch_dir(), (int)getpid(), tag);
	snprintf(cmd, sizeof(cmd),
		 "dd if=/dev/zero of='%s' bs=1M count=%u >/dev/null 2>&1 && "
		 "'%s' -Q -F -c 4096 -L WOF '%s' >/dev/null 2>&1",
		 scratch, mb, tool("NTFS_MKNTFS", "tools/.local/sbin/mkntfs"), scratch);
	if (system(cmd) != 0) {
		fprintf(stderr, "SKIP %s: could not build an image (mkntfs missing?)\n", tag);
		scratch[0] = 0;
		return -1;
	}
	return 0;
}

static int mount_scratch(void)
{
	struct ntfs_mount_options o = { .flags = 0, .uid = 0, .gid = 0,
					 .fmask = 022, .dmask = 022 };
	struct ntfs_volume_info info;
	int err;

	g_dev = ntfs_bdev_open_path(scratch, false);
	if (!g_dev)
		return -ENOENT;
	err = ntfs_mount(g_dev, &o, &g_vol);
	if (err) {
		ntfs_bdev_close(g_dev);
		g_dev = NULL;
		return err;
	}
	ntfs_volume_get_info(g_vol, &info);
	if (info.read_only) {
		fprintf(stderr, "FAIL: fixture mounted read-only (reason %d); "
			"nothing below would have been exercised\n", info.ro_reason);
		failures++; checks++;
	}
	return 0;
}

static void umount_scratch(void)
{
	if (g_vol)
		ntfs_unmount(g_vol);
	if (g_dev)
		ntfs_bdev_close(g_dev);
	g_vol = NULL;
	g_dev = NULL;
}

/*
 * ntfsck -n on the scratch image. Never without -n: repairing the image
 * under test would measure the repair.
 */
static void fsck(const char *stage)
{
	const char *ck = getenv("NTFSCK");
	char cmd[2048];
	int rc;

	if (!ck || !*ck || access(ck, X_OK) != 0) {
		fprintf(stderr, "SKIP ntfsck: $NTFSCK not usable\n");
		return;
	}
	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' >/dev/null 2>&1", ck, scratch);
	rc = system(cmd);
	checks++;
	if (rc == -1 || !WIFEXITED(rc) || WEXITSTATUS(rc) != 0) {
		failures++;
		fprintf(stderr, "FAIL ntfsck after %s: rc=%d (exit %d)\n",
			stage, rc, WIFEXITED(rc) ? WEXITSTATUS(rc) : -1);
	}
}

static ntfs_inode_t *open_root_file(const char *name)
{
	ntfs_inode_t *root, *f = NULL;

	if (ntfs_volume_root(g_vol, &root))
		return NULL;
	if (ntfs_lookup(root, name, &f))
		f = NULL;
	ntfs_inode_put(root);
	return f;
}

extern const struct xattr_handler *const ntfs_xattr_handlers[];

/*
 * Set $DATA flags through the VFS setxattr handler
 * (ntfs_xattr_handlers[0]->set, "system.ntfs_attrib"), the production
 * entry point for ntfs_new_attr_flags(). The handle IS the VFS struct
 * inode * (api.c: VI(h)), so the cast is the same conversion the API
 * layer uses.
 */
static int set_data_flags(ntfs_inode_t *h, uint32_t fattr)
{
	uint32_t v = fattr; /* host-endian: the handler cpu_to_le32()s it */

	return ntfs_xattr_handlers[0]->set(ntfs_xattr_handlers[0], NULL, NULL,
					    (struct inode *)h,
					    "system.ntfs_attrib",
					    &v, sizeof(v), 0);
}

static int set_dos_attrib(ntfs_inode_t *h, uint8_t v)
{
	return ntfs_xattr_handlers[0]->set(ntfs_xattr_handlers[0], NULL, NULL,
					    (struct inode *)h,
					    "system.dos_attrib",
					    &v, sizeof(v), 0);
}

static int get_ntfs_attrib(ntfs_inode_t *h, uint32_t *out)
{
	const struct xattr_handler *handler = ntfs_xattr_handlers[0];
	uint32_t v;
	int rc;

	rc = handler->get(handler, NULL, (struct inode *)h,
			  "system.ntfs_attrib", &v, sizeof(v));
	if (rc == sizeof(v)) {
		*out = v; /* host-endian on this platform */
		return 0;
	}
	return rc < 0 ? rc : -EIO;
}

static uint64_t data_size(ntfs_inode_t *ni)
{
	struct ntfs_attr a;

	if (ntfs_getattr(ni, &a))
		return UINT64_MAX;
	return a.size;
}

/* ---- the detection test ---------------------------------------------- */

#define WOF_SIZE 8192

static void test_wof_detection(void)
{
	static const struct {
		const char *name, *fmt, *provider;
	} cases[] = {
		{ "wof4k.bin",  "xpress4k", "file" }, /* the ordinary case */
		{ "wofwim.bin", "xpress4k", "wim" },  /* WIM provider: no FILE
						       * decompressor, must
						       * still refuse, not
						       * misread */
		{ "wofunk.bin", "unknown",  "file" }, /* unknown format: the
						       * lenient parse leaves
						       * block_size_bits 0 */
	};
	const size_t N = sizeof(cases) / sizeof(cases[0]);
	const char *py = getenv("NTFS_PATCH_WOF");
	ntfs_inode_t *root, *f = NULL;
	unsigned char *buf;
	uint64_t mftno[3] = { 0, 0, 0 };
	char cmd[PATH_MAX * 2 + 256];
	size_t i;
	int rc;

	printf("test_wof_detection\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_wof_detection: NTFS_PATCH_WOF not set\n");
		return;
	}
	if (make_image("wof", 16) != 0)
		return;
	buf = malloc(WOF_SIZE);
	CHECK(buf != NULL);
	if (!buf) { unlink(scratch); return; }
	memset(buf, 'W', WOF_SIZE);
	/* A pattern in the tail, so a read that returns anything at all
	 * is distinguishable from a read of the sparse stream's zeros. */
	memcpy(buf + WOF_SIZE - 16, "WOF-CONTENT-TAIL", 16);

	/* Phase 1: the WOF candidates, made through the driver. Each is
	 * made sparse while still empty -- ntfs_new_attr_flags refuses
	 * the sparse/compressed change on a non-empty file -- and then
	 * extended to WOF_SIZE with a hole, not a write: a real WOF
	 * file's unnamed $DATA holds NO data at all (data_size is the
	 * logical size, allocated_size is 0, the runlist is all holes;
	 * the content lives only in the WofCompressedData stream). A
	 * fully-written sparse file would not stay sparse here: the
	 * expand path clears ATTR_IS_SPARSE once the runlist has no
	 * holes left (attrib.c), so seeding content through a write
	 * would un-sparse the fixture. The plain control file IS
	 * written normally, so it reads back its content. */
	if (mount_scratch()) { failures++; checks++; free(buf); unlink(scratch); return; }
	CHECK_EQ(ntfs_volume_root(g_vol, &root), 0, "root");
	if (!root) { umount_scratch(); free(buf); unlink(scratch); return; }
	for (i = 0; i < N; i++) {
		CHECK_EQ(ntfs_create(root, cases[i].name, 0100644, &f), 0, "create");
		if (!f)
			continue;
		CHECK_EQ(set_data_flags(f, FATTR_SPARSE), 0, "make sparse");
		CHECK_EQ(ntfs_truncate(f, WOF_SIZE), 0, "extend with a hole");
		mftno[i] = ntfs_inode_number(f);
		ntfs_inode_put(f); f = NULL;
	}
	CHECK_EQ(ntfs_create(root, "plain.bin", 0100644, &f), 0, "create plain");
	if (f) {
		CHECK_EQ(ntfs_write(f, buf, WOF_SIZE, 0), WOF_SIZE, "seed plain");
		ntfs_inode_put(f); f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(g_vol), 0, "volume sync");
	ntfs_inode_put(root);
	umount_scratch();

	/* Phase 2: turn each candidate into what Windows would have left. */
	for (i = 0; i < N; i++) {
		if (!mftno[i]) {
			CHECK_MSG(0, "no MFT number for %s (create failed?)",
				  cases[i].name);
			continue;
		}
		snprintf(cmd, sizeof(cmd), "python3 %s %s %llu %s %s >/dev/null 2>&1",
			 py, scratch, (unsigned long long)mftno[i],
			 cases[i].fmt, cases[i].provider);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_wof.py failed for %s (rc %d)", cases[i].name, rc);
	}
	fsck("wof patch");

	/* Phase 3: read them back. The metadata is still readable; the
	 * content is not -- every path that would touch it refuses. */
	if (mount_scratch()) {
		fprintf(stderr, "FAIL test_wof_detection: remount failed\n");
		failures++; checks++; free(buf); unlink(scratch); return;
	}
	for (i = 0; i < N; i++) {
		struct ntfs_attr a;
		uint32_t fattr = 0;

		f = open_root_file(cases[i].name);
		CHECK_MSG(f != NULL, "lookup(%s)", cases[i].name);
		if (!f)
			continue;
		CHECK(ntfs_getattr(f, &a) == 0);
		CHECK_MSG(a.reparse_tag == IO_REPARSE_TAG_WOF,
			  "%s: reparse_tag 0x%08X, expected WOF 0x80000017",
			  cases[i].name, a.reparse_tag);
		CHECK_MSG(a.sparse, "%s: not sparse -- the patch did not take",
			  cases[i].name);
		CHECK_MSG((a.file_attributes &
			   (FATTR_SPARSE | FATTR_REPARSE_POINT)) ==
			  (FATTR_SPARSE | FATTR_REPARSE_POINT),
			  "%s: $SI flags 0x%08X lack SPARSE|REPARSE",
			  cases[i].name, a.file_attributes);
		CHECK_EQ(a.size, WOF_SIZE, "size still readable from the metadata");

		/* The discriminating assertion: without detection this
		 * returns WOF_SIZE of zeros -- the sparse $DATA is all
		 * hole, and a caller would take those zeros for the
		 * file's content. That silent wrong data is exactly
		 * what the detection exists to prevent. With detection
		 * it refuses before any folio is touched. */
		CHECK_EQ(ntfs_read(f, buf, WOF_SIZE, 0), -EOPNOTSUPP,
			 "read refused");
		CHECK_EQ(ntfs_write(f, buf, WOF_SIZE, 0), -EOPNOTSUPP,
			 "write refused");
		CHECK_EQ(ntfs_truncate(f, 0), -EOPNOTSUPP, "truncate refused");
		CHECK_EQ(ntfs_truncate(f, WOF_SIZE * 2), -EOPNOTSUPP,
			 "extend refused");
		CHECK_EQ(ntfs_fallocate(f, 0, 4096, true), -EOPNOTSUPP,
			 "fallocate keep_size refused");
		CHECK_EQ(ntfs_fallocate(f, 0, 4096, false), -EOPNOTSUPP,
			 "fallocate refused");

		/* The $DATA flags are defined by the reparse payload, not
		 * by userspace. Setting native compression is refused by
		 * ntfs_new_attr_flags(); dropping SPARSE|REPARSE is
		 * refused by ntfs_validate_fattr(). */
		CHECK_EQ(set_data_flags(f, FATTR_SPARSE | FATTR_REPARSE_POINT |
					   FATTR_COMPRESSED), -EOPNOTSUPP,
			 "native compression refused on a WOF file");
		CHECK_EQ(set_data_flags(f, FATTR_ARCHIVE), -EPERM,
			 "dropping SPARSE|REPARSE refused on a WOF file");

		/* An ordinary DOS-attribute set still works, and the
		 * upper $SI bits survive it (the dos_attrib path preserves
		 * them instead of zeroing them). */
		CHECK_EQ(set_dos_attrib(f, FATTR_READONLY), 0,
			 "dos_attrib set on a WOF file");
		CHECK_EQ(get_ntfs_attrib(f, &fattr), 0, "ntfs_attrib get");
		CHECK_MSG((fattr & (FATTR_SPARSE | FATTR_REPARSE_POINT)) ==
			  (FATTR_SPARSE | FATTR_REPARSE_POINT),
			  "%s: dos_attrib set stripped SPARSE|REPARSE (0x%08X)",
			  cases[i].name, fattr);

		CHECK_EQ(data_size(f), WOF_SIZE, "size survived the refusals");
		ntfs_inode_put(f); f = NULL;
	}

	/* The control: a plain file on the same image is untouched by
	 * the detection -- it reads and writes exactly as before.
	 * Re-fill buf first: the WOF reads above write into it, and on
	 * an unpatched tree they succeed (zeros), which would corrupt
	 * the expected pattern the control is compared against. */
	memset(buf, 'W', WOF_SIZE);
	memcpy(buf + WOF_SIZE - 16, "WOF-CONTENT-TAIL", 16);
	f = open_root_file("plain.bin");
	CHECK_MSG(f != NULL, "lookup(plain.bin)");
	if (f) {
		unsigned char *back = malloc(WOF_SIZE);

		CHECK(back != NULL);
		if (back) {
			CHECK_EQ(ntfs_read(f, back, WOF_SIZE, 0), WOF_SIZE,
				 "plain file reads");
			CHECK_MSG(!memcmp(back, buf, WOF_SIZE),
				  "plain file content changed");
			free(back);
		}
		CHECK_EQ(ntfs_write(f, buf, 16, 0), 16, "plain file writes");
		ntfs_inode_put(f); f = NULL;
	}
	umount_scratch();
	fsck("wof detection");
	free(buf);
	unlink(scratch);
}

int main(void)
{
	static const struct { void (*fn)(void); const char *name; } groups[] = {
		{ test_wof_detection, "wof_detection" },
	};

	/* Per-group counts, so a group that silently stopped checking anything
	 * (a missing patcher, an early return) is visible in the log instead of
	 * hiding behind a passing total. */
	for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
		int before = checks, failed = failures;

		groups[i].fn();
		printf("%-26s %3d checks%s\n", groups[i].name, checks - before,
		       failures > failed ? " (FAILED)" : "");
	}
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
