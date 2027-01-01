// SPDX-License-Identifier: GPL-2.0
/*
 * test_bigdir.c - the directory index B-tree, once a directory is big enough
 * to have one.
 *
 * Until this file, nothing exercised a directory past a handful of entries, so
 * the whole of the B-tree machinery in core/ntfs/index.c -- ntfs_ib_split(),
 * ntfs_ir_reparent(), ntfs_index_rm_node(), ntfs_index_rm_leaf() and
 * ntfs_ih_takeout() -- ran only on real disks and only in the field. That code
 * is worth testing because of how it fails: a mis-split index does not lose the
 * file, it loses the *name*. The MFT record, its data and its clusters are all
 * still there, and nothing above the B-tree can tell. lookup() returns -ENOENT,
 * readdir() skips it, and the volume still looks structurally sane to anything
 * that is not a B-tree checker. That is why every phase here ends in
 * `ntfsck -n`: a read-back comparison would agree with the driver's own broken
 * tree, and a structural checker will not.
 *
 * What each test covers:
 *
 *   index_root_boundary   the move out of the resident $INDEX_ROOT into an
 *                         $INDEX_ALLOCATION (ntfs_ir_reparent), found by
 *                         watching the on-disk MFT record rather than assumed.
 *   index_root_oversized_reparent
 *                         upstream dc09bf79b76f: the reparent that would
 *                         overflow a 512-byte index block -- the root
 *                         holds 536 entry bytes against a 488-byte
 *                         capacity, so the create must fail with -EIO.
 *   index_root_relocation_retry
 *                         upstream 9badcfb91bc3 (D14): the reparent
 *                         whose stub resize fails with -ENOSPC must
 *                         create the $ATTRIBUTE_LIST and retry in
 *                         place, not relocate the $INDEX_ROOT to an
 *                         extent record -- the root stays in the base
 *                         record.
 *   index_root_grow_before_reparent
 *                         upstream 0bb508fb3b97 (E17, CVE-2026-72211):
 *                         on a full disk the reparent's stub resize
 *                         fails -ENOSPC; the resident value must be
 *                         grown before the larger stub header is
 *                         published, so the root is still the old
 *                         valid one when the resize fails. A test
 *                         hook records the header at the failure.
 *   multilevel_growth     a few thousand entries: many ntfs_ib_split() calls,
 *                         a root that itself has to be reparented, and the
 *                         resulting tree read back after a remount.
 *   delete_orders         deleting back to empty in creation, reverse and
 *                         shuffled order -- what drives ntfs_index_rm_leaf()
 *                         and the collapse back into the index root.
 *   delete_middle         deleting a contiguous run out of the middle, so a
 *                         node empties while both its neighbours stay, which
 *                         is the path that makes a parent give up an entry
 *                         (ntfs_ih_takeout / ntfs_ih_reparent_end).
 *   collation_shapes      keys that collate adjacently (one long shared
 *                         prefix) and keys spread across the collation order,
 *                         inserted ascending, descending and shuffled. The
 *                         split point is chosen by key order, so the shape of
 *                         the key space decides which code path runs.
 *
 * Set NTFS_BIGDIR_HEAVY=1 for a slower run (see HEAVY_ENTRIES below). It is off
 * by default because this suite runs on every push.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "ntfscore.h"
#include "ntfsport/bdev.h"
#include "ntfs_image.h"
#include "ntfs_logfile.h"

/* Scratch images go under $TMPDIR when set: /tmp is a 512 MiB tmpfs on
 * some machines and the 16 TiB geometry image needs ~600 MiB while
 * mkntfs materialises $Bitmap. */
static const char *scratch_dir(void)
{
	const char *t = getenv("TMPDIR");
	return t && *t ? t : "/tmp";
}


static int failures, checks;

/*
 * Round 312: the extent-inode refcount pin. An extent inode's count
 * starts at 1 (the base inode's extent array owns it); every
 * map_mft_record() adds one and every unmap drops one, so eviction
 * must destroy it at exactly 1 -- ntfs_destroy_extent_inode() WARNs
 * otherwise, and frees the inode under whoever still holds the extra
 * reference. That WARN fired in this suite in Dec 2026 (the E17 and
 * G45 full-volume shapes, round-171 follow-up (b), later lists
 * mislabelled it round 154), with "inode 5 still referenced" /
 * "sb_free: busy inodes remain" beside it in the discard shape. It
 * no longer fires on any shape here, including the original probe
 * replayed with forced LRU eviction and with the volume forced
 * read-only. Count all three messages for the whole run and assert
 * none: a count leak anywhere in these shapes fails the suite
 * instead of scrolling past in the log.
 */
static int extent_count_warns, busy_inode_warns;

static void log_counting_warns(int level, const char *msg, void *ctx)
{
	static const char *const names[] = { "err", "warn", "info", "debug" };

	(void)ctx;
	if (strstr(msg, "ntfs_destroy_extent_inode"))
		extent_count_warns++;
	if (strstr(msg, "still referenced") || strstr(msg, "busy inodes"))
		busy_inode_warns++;
	if (level >= NTFS_LOG_ERROR && level <= NTFS_LOG_INFO)
		fprintf(stderr, "ntfs[%s]: %s\n", names[level], msg);
}

#define CHECK(cond) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	}								\
} while (0)

#define CHECKF(cond, ...) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);	\
		fprintf(stderr, __VA_ARGS__);				\
		fprintf(stderr, "\n");					\
	}								\
} while (0)

/* Entries for the growth test. 3000 is enough to force three levels of index
 * blocks below the root (measured: see the header comment of
 * test_multilevel_growth); tens of thousands buys nothing but CI minutes. */
#define GROW_ENTRIES	3000
#define HEAVY_ENTRIES	20000
#define DELETE_ENTRIES	800
#define MIDDLE_ENTRIES	1200
#define COLLATE_ENTRIES	600

#define NAME_MAX_LEN	48

static int grow_entries(void)
{
	const char *h = getenv("NTFS_BIGDIR_HEAVY");
	return (h && *h && strcmp(h, "0")) ? HEAVY_ENTRIES : GROW_ENTRIES;
}

/* ---- the two external tools ------------------------------------------ */

static const char *tool_path(const char *env, const char *fallback)
{
	const char *p = getenv(env);
	return (p && *p) ? p : fallback;
}

static bool have_tool(const char *path)
{
	return access(path, X_OK) == 0;
}

static int run_quiet(const char *cmd)
{
	char buf[2048];
	int rc;

	snprintf(buf, sizeof(buf), "%s >/dev/null 2>&1", cmd);
	rc = system(buf);
	if (rc < 0 || !WIFEXITED(rc))
		return -1;
	return WEXITSTATUS(rc);
}

/*
 * ntfsck from ntfsprogs-plus is the only structural checker available here, and
 * it is the assertion that makes this file worth having. ALWAYS -n: without it
 * ntfsck repairs the image, and a test that repairs what it is measuring
 * measures the repair.
 */
static bool fsck_ok(const char *img, const char *what)
{
	static const char *ck;
	char cmd[2048];
	int rc;

	if (!ck)
		ck = tool_path("NTFS_NTFSCK", "tools/.local-plus/sbin/ntfsck");
	if (!have_tool(ck))
		return true;		/* reported once by fsck_available() */

	snprintf(cmd, sizeof(cmd), "'%s' -n '%s'", ck, img);
	rc = run_quiet(cmd);
	checks++;
	if (rc != 0) {
		failures++;
		fprintf(stderr, "FAIL ntfsck -n reported %d after %s (%s)\n",
			rc, what, img);
		return false;
	}
	return true;
}

/* A failing run leaves its images behind: a B-tree bug is much easier to read
 * off the image than to reproduce. A passing run leaves nothing. */
static void cleanup_image(const char *path)
{
	if (failures)
		fprintf(stderr, "  keeping %s for inspection\\n", path);
	else
		unlink(path);
}

/*
 * Count how many "is corrupted" reports ntfsck -n makes on the image.
 * The oversized-root fixture is, by construction, exactly one such
 * report: a root whose index_length exceeds its 512-byte block size is
 * the only state that can trigger the upstream check, and ntfsck's $IR
 * check flags exactly that. A failed create must not add a second one.
 * Returns -1 when ntfsck is unavailable (then the caller skips).
 */
static int fsck_corrupted_count(const char *img)
{
	static const char *ck;
	char cmd[2048];
	char line[64];
	FILE *p;
	int n = -1;

	if (!ck)
		ck = tool_path("NTFS_NTFSCK", "tools/.local-plus/sbin/ntfsck");
	if (!have_tool(ck))
		return -1;
	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' 2>&1 | grep -c 'is corrupted'",
		 ck, img);
	p = popen(cmd, "r");
	if (!p)
		return -1;
	if (fgets(line, sizeof(line), p))
		n = atoi(line);
	pclose(p);
	return n;
}

static bool fsck_available(void)
{
	return have_tool(tool_path("NTFS_NTFSCK", "tools/.local-plus/sbin/ntfsck"));
}

/* A zero-filled file, then mkntfs over it. mkntfs needs -F because the target
 * is a plain file rather than a block device. */
static int make_image(const char *path, unsigned mb)
{
	const char *mk = tool_path("NTFS_MKNTFS", "tools/.local/sbin/mkntfs");
	char cmd[2048];
	int fd;

	if (!have_tool(mk))
		return -ENOENT;
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -errno;
	if (ftruncate(fd, (off_t)mb << 20) != 0) {
		close(fd);
		return -errno;
	}
	close(fd);
	snprintf(cmd, sizeof(cmd), "'%s' -Q -F -L BIGDIR '%s'", mk, path);
	return run_quiet(cmd) == 0 ? 0 : -EIO;
}

/* One mkntfs run for the whole suite; every test starts from a copy of it, so
 * no test can see another's leftovers. */
static char base_img[512];

static int copy_base(const char *dst)
{
	char buf[1 << 16];
	ssize_t n;
	int in, out;

	in = open(base_img, O_RDONLY);
	if (in < 0)
		return -errno;
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) { close(in); return -errno; }
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, (size_t)n) != n) {
			close(in); close(out); return -EIO;
		}
	close(in);
	close(out);
	return 0;
}

/* ---- reading the index's real shape off the image --------------------- */
/*
 * The public ABI cannot say whether a directory's index is still resident, how
 * many index blocks it has, or how deep it is -- and those are exactly the
 * facts under test. So read the directory's MFT record straight out of the
 * image file. ntfs_image (core/logfile) already locates $MFT; the rest is
 * attribute and run-list decoding, which is about sixty lines.
 */

static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t g32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t g64(const uint8_t *p)
{
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--)
		v = (v << 8) | p[i];
	return v;
}

/* Undo the multi-sector fixup: put the saved tail words back. */
static int unfixup(uint8_t *rec, uint32_t size, uint32_t sector)
{
	uint16_t uofs = g16(rec + 4), ucnt = g16(rec + 6);

	if (!ucnt || (uint32_t)uofs + ucnt * 2u > size)
		return -1;
	if ((ucnt - 1u) * sector != size)
		return -1;
	for (uint16_t i = 1; i < ucnt; i++) {
		uint8_t *tail = rec + i * sector - 2;

		if (g16(tail) != g16(rec + uofs))
			return -1;	/* torn write */
		tail[0] = rec[uofs + i * 2];
		tail[1] = rec[uofs + i * 2 + 1];
	}
	return 0;
}

struct run { uint64_t vcn, lcn, len; };

static int decode_runs(const uint8_t *p, const uint8_t *end, struct run *out, int max)
{
	uint64_t vcn = 0;
	int64_t lcn = 0;
	int n = 0;

	while (p < end && *p) {
		int lb = *p & 0xf, ob = (*p >> 4) & 0xf;
		uint64_t len = 0;
		int64_t delta = 0;

		p++;
		if (!lb || p + lb + ob > end)
			return -1;
		for (int i = lb - 1; i >= 0; i--)
			len = (len << 8) | p[i];
		p += lb;
		if (ob) {
			delta = (int8_t)p[ob - 1];
			for (int i = ob - 2; i >= 0; i--)
				delta = (delta << 8) | p[i];
			p += ob;
		}
		lcn += delta;
		if (n >= max)
			return -1;
		out[n].vcn = vcn;
		out[n].lcn = ob ? (uint64_t)lcn : UINT64_MAX;	/* no offset: sparse */
		out[n].len = len;
		n++;
		vcn += len;
	}
	return n;
}

struct idx_shape {
	bool large_index;	/* $INDEX_ROOT flagged LARGE_INDEX */
	bool has_alloc;		/* an $INDEX_ALLOCATION attribute exists */
	int height;		/* 1 = index root only; +1 per index-block level
				 * on the leftmost root-to-leaf path */
	int nblocks;		/* $INDEX_ALLOCATION size / index block size */
	uint32_t ib_size;
};

/* Layout constants used below, from core/ntfs/layout.h: attribute types
 * $INDEX_ROOT 0x90 and $INDEX_ALLOCATION 0xa0; index_header.flags bit 0 is
 * LARGE_INDEX in the root and INDEX_NODE in a block; index_entry.flags bit 0
 * is INDEX_ENTRY_NODE, and a node entry's child VCN is its last 8 bytes. */
static int read_shape(const char *path, uint64_t mft_no, struct idx_shape *out)
{
	struct ntfs_image img;
	uint8_t *rec = NULL, *blk = NULL;
	struct run runs[64];
	int nruns = 0;
	int err;

	memset(out, 0, sizeof(*out));
	err = ntfs_image_open(&img, path, false, 0, 0);
	if (err)
		return err;

	rec = malloc(img.mft_record_size);
	if (!rec) { err = -ENOMEM; goto out; }
	{
		uint64_t off = ntfs_image_map(img.mft_runs, img.n_mft_runs,
					      img.cluster_size,
					      mft_no * img.mft_record_size);
		if (off == UINT64_MAX) { err = -EIO; goto out; }
		if (pread(img.fd, rec, img.mft_record_size, (off_t)off) !=
		    (ssize_t)img.mft_record_size) { err = -EIO; goto out; }
	}
	if (memcmp(rec, "FILE", 4)) { err = -EIO; goto out; }
	if (unfixup(rec, img.mft_record_size, img.sector_size)) { err = -EIO; goto out; }

	{
	uint32_t used = g32(rec + 0x18);
	uint8_t *a = rec + g16(rec + 0x14);
	uint8_t *root = NULL, *ia = NULL;

	while ((uint32_t)(a - rec) + 8 <= used) {
		uint32_t type = g32(a), len = g32(a + 4);

		if (type == 0xffffffffu || !len)
			break;
		if (type == 0x90)
			root = a + g16(a + 0x14);	/* resident value */
		else if (type == 0xa0)
			ia = a;
		a += len;
	}
	if (!root) { err = -ENOENT; goto out; }

	/* index_root: type, collation, index_block_size, clusters_per_block +
	 * 3 reserved = 16 bytes, then the index_header. */
	out->ib_size = g32(root + 8);
	out->large_index = (root + 16)[12] & 1;
	out->has_alloc = ia != NULL;
	out->height = 1;
	if (!ia)
		goto out;

	nruns = decode_runs(ia + g16(ia + 0x20), rec + img.mft_record_size, runs, 64);
	if (nruns < 0) { err = -EIO; goto out; }
	out->nblocks = (int)(g64(ia + 0x30) / out->ib_size);

	{
	/* VCNs in an index are counted in clusters, unless a cluster is bigger
	 * than an index block, in which case they are counted in sectors. */
	uint32_t vcn_size = (img.cluster_size <= out->ib_size) ?
			     img.cluster_size : img.sector_size;
	uint8_t *ih = root + 16;
	uint8_t *ie = ih + g32(ih);

	blk = malloc(out->ib_size);
	if (!blk) { err = -ENOMEM; goto out; }
	while (g16(ie + 12) & 1) {		/* INDEX_ENTRY_NODE */
		uint64_t vcn = g64(ie + g16(ie + 8) - 8);
		uint64_t vbo = vcn * vcn_size, bo = UINT64_MAX;

		for (int i = 0; i < nruns; i++) {
			uint64_t start = runs[i].vcn * img.cluster_size;
			uint64_t end = start + runs[i].len * img.cluster_size;

			if (vbo >= start && vbo < end && runs[i].lcn != UINT64_MAX) {
				bo = runs[i].lcn * img.cluster_size + (vbo - start);
				break;
			}
		}
		if (bo == UINT64_MAX) { err = -EIO; goto out; }
		if (pread(img.fd, blk, out->ib_size, (off_t)bo) !=
		    (ssize_t)out->ib_size) { err = -EIO; goto out; }
		if (memcmp(blk, "INDX", 4)) { err = -EIO; goto out; }
		if (unfixup(blk, out->ib_size, img.sector_size)) { err = -EIO; goto out; }
		out->height++;
		ih = blk + 24;		/* index_block header is 24 bytes */
		ie = ih + g32(ih);
		if (out->height > 16) { err = -ELOOP; goto out; }
	}
	}
	}
out:
	free(rec);
	free(blk);
	ntfs_image_close(&img);
	return err;
}

/* ---- mount / unmount -------------------------------------------------- */

struct session {
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root;
};

static int session_open(struct session *s, const char *path)
{
	struct ntfs_mount_options o = { .flags = 0, .uid = 0, .gid = 0,
					.fmask = 022, .dmask = 022 };
	int err;

	memset(s, 0, sizeof(*s));
	s->dev = ntfs_bdev_open_path(path, false);
	if (!s->dev)
		return -ENOENT;
	err = ntfs_mount(s->dev, &o, &s->vol);
	if (err) {
		ntfs_bdev_close(s->dev);
		s->dev = NULL;
		return err;
	}
	err = ntfs_volume_root(s->vol, &s->root);
	if (err) {
		ntfs_unmount(s->vol);
		ntfs_bdev_close(s->dev);
		memset(s, 0, sizeof(*s));
	}
	return err;
}

static void session_close(struct session *s)
{
	if (s->root)
		ntfs_inode_put(s->root);
	if (s->vol)
		ntfs_unmount(s->vol);
	if (s->dev)
		ntfs_bdev_close(s->dev);
	memset(s, 0, sizeof(*s));
}

/* Read-only mount: a volume left dirty by an error (F24
 * eager set) refuses a RW remount (D1), but mounts read-only and
 * lookups work -- the G45 test remounts this way after the
 * forced error and replay. */
static int session_open_ro(struct session *s, const char *path)
{
	struct ntfs_mount_options o = { .flags = NTFS_MOUNT_RDONLY, .uid = 0, .gid = 0,
					.fmask = 022, .dmask = 022 };
	int err;

	memset(s, 0, sizeof(*s));
	s->dev = ntfs_bdev_open_path(path, false);
	if (!s->dev)
		return -ENOENT;
	err = ntfs_mount(s->dev, &o, &s->vol);
	if (err) {
		ntfs_bdev_close(s->dev);
		s->dev = NULL;
		return err;
	}
	err = ntfs_volume_root(s->vol, &s->root);
	if (err) {
		ntfs_unmount(s->vol);
		ntfs_bdev_close(s->dev);
		memset(s, 0, sizeof(*s));
	}
	return err;
}

/* ---- the expected set of names ---------------------------------------- */
/*
 * Every phase asks the same two questions: is every live name findable, and
 * does readdir return exactly the live names -- nothing missing, nothing twice.
 * A mis-split index shows up as one or the other.
 */

struct nameset {
	char (*names)[NAME_MAX_LEN];
	bool *live;
	int *sorted;			/* indices, ordered by strcmp(name) */
	unsigned char *seen;
	int n, nlive;
};

static struct nameset *g_sort_set;	/* qsort/bsearch comparator context */

static int cmp_idx(const void *a, const void *b)
{
	const struct nameset *s = g_sort_set;

	return strcmp(s->names[*(const int *)a], s->names[*(const int *)b]);
}

static int cmp_key(const void *key, const void *elem)
{
	const struct nameset *s = g_sort_set;

	return strcmp((const char *)key, s->names[*(const int *)elem]);
}

static struct nameset *nameset_new(int n)
{
	struct nameset *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->names = calloc((size_t)n, NAME_MAX_LEN);
	s->live = calloc((size_t)n, sizeof(bool));
	s->sorted = calloc((size_t)n, sizeof(int));
	s->seen = calloc((size_t)n, 1);
	s->n = n;
	if (!s->names || !s->live || !s->sorted || !s->seen) {
		free(s->names); free(s->live); free(s->sorted); free(s->seen);
		free(s);
		return NULL;
	}
	return s;
}

static void nameset_free(struct nameset *s)
{
	if (!s)
		return;
	free(s->names); free(s->live); free(s->sorted); free(s->seen);
	free(s);
}

static void nameset_seal(struct nameset *s)
{
	for (int i = 0; i < s->n; i++)
		s->sorted[i] = i;
	g_sort_set = s;
	qsort(s->sorted, (size_t)s->n, sizeof(int), cmp_idx);
}

static int nameset_find(struct nameset *s, const char *name)
{
	int *hit;

	g_sort_set = s;
	hit = bsearch(name, s->sorted, (size_t)s->n, sizeof(int), cmp_key);
	return hit ? *hit : -1;
}

struct rd_ctx {
	struct nameset *set;
	int extra;		/* names readdir returned that we never created */
	int dupes;
	int dots;
};

static int rd_cb(const struct ntfs_dirent *ent, void *vctx)
{
	struct rd_ctx *c = vctx;
	char name[NAME_MAX_LEN];
	int idx;

	if (ent->name_len >= sizeof(name)) {
		c->extra++;
		return 0;
	}
	memcpy(name, ent->name, ent->name_len);
	name[ent->name_len] = '\0';
	if (!strcmp(name, ".") || !strcmp(name, "..")) {
		c->dots++;
		return 0;
	}
	idx = nameset_find(c->set, name);
	if (idx < 0 || !c->set->live[idx]) {
		c->extra++;
		fprintf(stderr, "  readdir returned unexpected name '%s'\n", name);
		return 0;
	}
	if (c->set->seen[idx]) {
		c->dupes++;
		fprintf(stderr, "  readdir returned '%s' twice\n", name);
		return 0;
	}
	c->set->seen[idx] = 1;
	return 0;
}

/*
 * readdir must return the live set exactly: no duplicates, nothing missing,
 * nothing invented. This is the assertion a lost index entry fails.
 *
 * Exact equality is only fair because of two things ntfs_filldir() does, both
 * of which these tests stay clear of rather than assert: it drops entries in
 * the DOS name space, and it drops anything below FILE_first_user unless the
 * volume was mounted with show_sys_files. Every name here is created through
 * ntfs_create(), which writes a single FILE_NAME_POSIX name (core/vfs/namei.c),
 * so there are no 8.3 companions to be filtered; and every test works in a
 * subdirectory, which holds no system files. In the root directory the counts
 * would not match, and that would be the mount option talking, not the B-tree.
 */
static void verify_readdir(ntfs_inode_t *dir, struct nameset *s, const char *where)
{
	struct rd_ctx c = { .set = s };
	uint64_t cookie = 0;
	bool eof = false;
	int seen = 0, err;

	memset(s->seen, 0, (size_t)s->n);
	while (!eof) {
		err = ntfs_readdir(dir, &cookie, false, rd_cb, &c, &eof);
		CHECKF(err == 0, "%s: readdir returned %d", where, err);
		if (err)
			return;
	}
	for (int i = 0; i < s->n; i++)
		if (s->seen[i])
			seen++;
	CHECKF(seen == s->nlive, "%s: readdir saw %d of %d live names (%d missing)",
	       where, seen, s->nlive, s->nlive - seen);
	CHECKF(c.extra == 0, "%s: readdir returned %d unexpected names", where, c.extra);
	CHECKF(c.dupes == 0, "%s: readdir returned %d duplicate names", where, c.dupes);
	CHECKF(c.dots == 2, "%s: readdir emitted %d dot entries, expected . and ..",
	       where, c.dots);
	if (seen != s->nlive) {
		int shown = 0;

		for (int i = 0; i < s->n && shown < 5; i++)
			if (s->live[i] && !s->seen[i]) {
				fprintf(stderr, "  missing from readdir: '%s'\n", s->names[i]);
				shown++;
			}
	}
}

/* Every live name must be findable, and no dead name may be. One CHECK for the
 * whole sweep: n separate ones would bury the output. */
static void verify_lookup(ntfs_inode_t *dir, struct nameset *s, const char *where)
{
	int missing = 0, resurrected = 0, shown = 0;

	for (int i = 0; i < s->n; i++) {
		ntfs_inode_t *ni = NULL;
		int err = ntfs_lookup(dir, s->names[i], &ni);

		if (!err)
			ntfs_inode_put(ni);
		if (s->live[i] && err) {
			missing++;
			if (shown++ < 5)
				fprintf(stderr, "  lookup('%s') returned %d, expected success\n",
					s->names[i], err);
		} else if (!s->live[i] && !err) {
			resurrected++;
			if (shown++ < 5)
				fprintf(stderr, "  lookup('%s') succeeded for a deleted name\n",
					s->names[i]);
		}
	}
	CHECKF(missing == 0, "%s: %d of %d live names could not be looked up",
	       where, missing, s->nlive);
	CHECKF(resurrected == 0, "%s: %d deleted names still look up", where, resurrected);
}

/* ---- scratch paths ---------------------------------------------------- */

static char scratch[512];

static void scratch_path(const char *tag)
{
	snprintf(scratch, sizeof(scratch), "%s/ttntfs-bigdir-%d-%s.img", scratch_dir(), (int)getpid(), tag);
}

/* A deterministic shuffle: the same permutation on every run and every host, so
 * a failure here is reproducible. */
static void shuffle(int *v, int n, unsigned seed)
{
	unsigned s = seed;

	for (int i = n - 1; i > 0; i--) {
		int j;

		s = s * 1103515245u + 12345u;
		j = (int)((s >> 16) % (unsigned)(i + 1));
		int t = v[i]; v[i] = v[j]; v[j] = t;
	}
}

/* ---- 1. where the index leaves the resident index root ---------------- */

/*
 * The transition is not a fixed entry count: it happens when $INDEX_ROOT can no
 * longer grow inside the MFT record, so it depends on what else that record
 * holds. Measured here on 2026-09-14 with a 1024-byte MFT record, the
 * eleven-character names below, and a directory created by this driver: the
 * FOURTH entry moves the index out. Name length barely matters -- 4-character
 * names also give 4, and 40-character names give 3. That is far earlier than
 * the "few tens of entries" a directory
 * made by Windows manages, and the reason is visible in the record: alongside
 * $STANDARD_INFORMATION, $FILE_NAME and a resident $SECURITY_DESCRIPTOR, every
 * inode this port creates also carries the WSL $EA / $EA_INFORMATION pair
 * written by ntfs_ea_set_wsl_inode() (core/vfs/namei.c), which costs another
 * 120 bytes. Nothing here says that is wrong -- it is just what the port does,
 * and the point of this test is that the reparent runs early and correctly, not
 * that it runs at any particular count. So the assertion is a range, and the
 * measured value is printed.
 */
static void test_index_root_boundary(void)
{
	struct session s;
	ntfs_inode_t *dir = NULL, *f = NULL;
	struct nameset *set;
	uint64_t dir_no;
	int moved_at = 0, err;
	const int n = 40;

	scratch_path("boundary");
	if (copy_base(scratch) != 0) {
		fprintf(stderr, "SKIP test_index_root_boundary: no base image\n");
		return;
	}
	set = nameset_new(n);
	if (!set) { unlink(scratch); return; }
	for (int i = 0; i < n; i++)
		snprintf(set->names[i], NAME_MAX_LEN, "entry-%05d", i);
	nameset_seal(set);

	err = session_open(&s, scratch);
	CHECKF(err == 0, "mount failed: %d", err);
	if (err) goto out;
	err = ntfs_mkdir(s.root, "grow", 0040755, &dir);
	CHECKF(err == 0, "mkdir failed: %d", err);
	if (err) goto close;
	dir_no = ntfs_inode_number(dir);

	{
		struct idx_shape sh;

		CHECK(ntfs_volume_sync(s.vol) == 0);
		err = read_shape(scratch, dir_no, &sh);
		CHECKF(err == 0, "read_shape on the empty directory failed: %d", err);
		CHECK(!sh.has_alloc);		/* an empty directory is resident */
		CHECK(!sh.large_index);
		CHECK(sh.height == 1);
	}

	for (int i = 0; i < n; i++) {
		struct idx_shape sh;

		err = ntfs_create(dir, set->names[i], 0100644, &f);
		CHECKF(err == 0, "create('%s') failed: %d", set->names[i], err);
		if (err) goto close;
		ntfs_inode_put(f);
		set->live[i] = true;
		set->nlive++;

		CHECK(ntfs_volume_sync(s.vol) == 0);
		if (read_shape(scratch, dir_no, &sh) == 0) {
			if (!moved_at && sh.has_alloc) {
				moved_at = i + 1;
				CHECK(sh.large_index);
				CHECK(sh.height == 2);
				CHECK(sh.nblocks >= 1);
			}
		}
	}

	CHECKF(moved_at > 1 && moved_at <= n,
	       "the index never left $INDEX_ROOT in %d entries", n);
	printf("  index left $INDEX_ROOT at entry %d\n", moved_at);

	/* Everything created before and after the move must still be there. */
	verify_lookup(dir, set, "boundary/mounted");
	verify_readdir(dir, set, "boundary/mounted");

	ntfs_inode_put(dir);
	dir = NULL;
close:
	if (dir)
		ntfs_inode_put(dir);
	session_close(&s);
	fsck_ok(scratch, "growing past the index root");

	/* And after a remount, from disk rather than from cache. */
	if (session_open(&s, scratch) == 0) {
		if (ntfs_lookup(s.root, "grow", &dir) == 0) {
			verify_lookup(dir, set, "boundary/remounted");
			verify_readdir(dir, set, "boundary/remounted");
			ntfs_inode_put(dir);
		} else {
			CHECKF(false, "the directory itself vanished across a remount");
		}
		session_close(&s);
	}
out:
	nameset_free(set);
	cleanup_image(scratch);
	printf("test_index_root_boundary\n");
}

/* ---- 1b. the reparent that would overflow a small index block -------- */

/*
 * Upstream dc09bf79b76f: ntfs_ir_to_ib() copied every entry of the
 * resident $INDEX_ROOT into a freshly allocated index block with no
 * capacity check -- a heap buffer overflow when the root held more
 * entry bytes than the block. The check it adds is in ntfs_ir_to_ib():
 * the root's entry bytes must fit in allocated_size - entries_offset
 * of the new block, else NULL and the create fails with -EIO.
 *
 * A driver-created directory can never reach that state on its own, so
 * the test builds it by hand, in two steps:
 *
 *   1. The port refuses to grow $INDEX_ROOT once the MFT record is
 *      within 120 bytes of full (ntfs_attr_record_resize), and the
 *      smallest index block the loader accepts is 512 bytes, whose
 *      capacity is 488 bytes -- while a record that still carries
 *      $EA/$EA_INFORMATION/$SECURITY_DESCRIPTOR reparents with only
 *      328 entry bytes in the root. So the record is first emptied of
 *      those three attributes (224 bytes) and the block size cut to
 *      512, by tools/mkfixtures/patch_ib_size.py: the root can then
 *      grow to 536 entry bytes (five 11-character entries) before the
 *      120-byte headroom rule forces a reparent on the sixth.
 *   2. The sixth create then reparents with 536 > 488 bytes in the
 *      root. With the fix it fails with -EIO, the error the upstream
 *      commit returns, before anything is written, and the five
 *      entries already there are still lookable-up by name. Without
 *      the fix the create fails with -EIO too -- but only after the
 *      overflow: ntfs_ir_to_ib() memcpys 536 bytes into the 512-byte
 *      block, the corrupt block (index_length 552) is written out and
 *      the root nill'd, and the next index operation trips the
 *      validator. The directory is left unreadable: every lookup
 *      fails with -EIO, in-session and after a remount. That is what
 *      the lookup checks below catch -- the -EIO check alone cannot
 *      tell the two apart, the lookups can. The failed create adds no
 *      further damage: ntfsck reports the same single known $IR flag
 *      before and after it (see below).
 *
 * NOTE: readdir() on the directory after the failed create trips a
 * separate, pre-existing validator overreach (ntfs_index_entry_
 * inconsistent() rejects a root whose index_length exceeds
 * block_size -- a state only this failed reparent can produce), so
 * the test verifies by lookup, not by readdir. That is out of scope
 * for this port; the entries themselves are intact.
 *
 * NOTE: the image is not ntfsck-clean, and cannot be: any root that
 * can trigger the upstream check has, by construction, an
 * index_length above its block size, which ntfsck's $IR check flags
 * ("$IR index block size is corrupted"). That flag is present as
 * soon as the fifth entry lands, before any failed create, and the
 * test asserts it stays at exactly one report across the failure
 * rather than asserting a clean fsck.
 */
static void test_index_root_oversized_reparent(void)
{
	struct session s;
	ntfs_inode_t *dir = NULL, *f = NULL;
	const char *py = getenv("NTFS_PATCH_IB_SIZE");
	char cmd[2048];
	char name[NAME_MAX_LEN];
	uint64_t dir_no;
	int err, rc, i;

	scratch_path("ibsize");
	if (copy_base(scratch) != 0) {
		fprintf(stderr, "SKIP test_index_root_oversized_reparent: no base image\n");
		return;
	}
	if (!py || !*py) {
		fprintf(stderr, "SKIP test_index_root_oversized_reparent: NTFS_PATCH_IB_SIZE not set\n");
		unlink(scratch);
		return;
	}

	/* Phase 1: a driver-created directory with three entries. */
	err = session_open(&s, scratch);
	CHECKF(err == 0, "mount failed: %d", err);
	if (err) goto out;
	err = ntfs_mkdir(s.root, "grow", 0040755, &dir);
	CHECKF(err == 0, "mkdir failed: %d", err);
	if (err) goto close1;
	dir_no = ntfs_inode_number(dir);

	for (i = 0; i < 3; i++) {
		snprintf(name, sizeof(name), "entry-%05d", i);
		err = ntfs_create(dir, name, 0100644, &f);
		CHECKF(err == 0, "create('%s') failed: %d", name, err);
		if (err) goto close1;
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_volume_sync(s.vol) == 0);
close1:
	if (dir)
		ntfs_inode_put(dir);
	dir = NULL;
	session_close(&s);
	if (err) goto out;

	/* Phase 2: shrink the block, free the record, on the bare image. */
	snprintf(cmd, sizeof(cmd), "python3 %s %s %llu >/dev/null 2>&1",
		 py, scratch, (unsigned long long)dir_no);
	rc = system(cmd);
	CHECKF(rc == 0, "patch_ib_size.py failed (rc %d)", rc);
	if (rc != 0) goto out;

	/* Phase 3: grow the root to 536 entry bytes. */
	err = session_open(&s, scratch);
	CHECKF(err == 0, "remount failed: %d", err);
	if (err) goto out;
	err = ntfs_lookup(s.root, "grow", &dir);
	CHECKF(err == 0, "lookup('grow') failed after patch: %d", err);
	if (err) goto close2;

	for (i = 3; i < 5; i++) {
		snprintf(name, sizeof(name), "entry-%05d", i);
		err = ntfs_create(dir, name, 0100644, &f);
		CHECKF(err == 0, "create('%s') failed: %d", name, err);
		if (err) goto close2;
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_volume_sync(s.vol) == 0);
close2:
	if (dir)
		ntfs_inode_put(dir);
	dir = NULL;
	session_close(&s);
	if (err) goto out;

	/* Baseline: the fixture's one known ntfsck flag, present before
	 * any failed create (a root above its block size). */
	if (fsck_available()) {
		rc = fsck_corrupted_count(scratch);
		CHECKF(rc == 1, "ntfsck reported %d corrupted items before the "
		       "failed create, want 1", rc);
		if (rc != 1) goto out;
	}

	/* Phase 4: the sixth create reparents -- and must fail with -EIO. */
	err = session_open(&s, scratch);
	CHECKF(err == 0, "remount failed: %d", err);
	if (err) goto out;
	err = ntfs_lookup(s.root, "grow", &dir);
	CHECKF(err == 0, "lookup('grow') failed before the reparent: %d", err);
	if (err) goto close3;

	err = ntfs_create(dir, "entry-00005", 0100644, &f);
	CHECKF(err == -EIO,
	       "oversized reparent: create returned %d, want -EIO", err);
	if (err == 0) {
		/* The create succeeded outright: the overflow went through
		 * and the reparent completed with a corrupt block. */
		ntfs_inode_put(f);
		f = NULL;
	}

	/* The five entries already there must still be lookable-up. */
	for (i = 0; i < 5; i++) {
		snprintf(name, sizeof(name), "entry-%05d", i);
		err = ntfs_lookup(dir, name, &f);
		CHECKF(err == 0, "lookup('%s') failed after the failed reparent: %d",
		       name, err);
		if (err == 0) {
			ntfs_inode_put(f);
			f = NULL;
		}
	}
close3:
	if (dir)
		ntfs_inode_put(dir);
	session_close(&s);

	/* No new damage: still exactly the one known ntfsck flag. */
	if (fsck_available()) {
		rc = fsck_corrupted_count(scratch);
		CHECKF(rc == 1, "ntfsck reported %d corrupted items after the "
		       "failed create, want 1", rc);
	}

	/* And after a remount, from disk rather than from cache. */
	if (session_open(&s, scratch) == 0) {
		if (ntfs_lookup(s.root, "grow", &dir) == 0) {
			for (i = 0; i < 5; i++) {
				snprintf(name, sizeof(name), "entry-%05d", i);
				err = ntfs_lookup(dir, name, &f);
				CHECKF(err == 0, "lookup('%s') failed after remount: %d",
				       name, err);
				if (err == 0) {
					ntfs_inode_put(f);
					f = NULL;
				}
			}
			ntfs_inode_put(dir);
		} else {
			CHECKF(false, "the directory itself vanished across a remount");
		}
		session_close(&s);
	}
out:
	cleanup_image(scratch);
	printf("test_index_root_oversized_reparent\n");
}

/* ---- 1c. the reparent that must NOT relocate the root ---------------- */

/*
 * Upstream 9badcfb91bc3 (D14): when shrinking the resident $INDEX_ROOT
 * to its LARGE_INDEX stub fails with -ENOSPC, the old code created the
 * $ATTRIBUTE_LIST if missing and moved the root to an extent MFT record
 * at once. The new code creates the list and retries the resize first:
 * creating the list runs ntfs_inode_free_space(), which moves other
 * attributes out of the base record, so the retry often succeeds in
 * place and the root never leaves the base record.
 *
 * The resize only fails when the root holds zero entries and the
 * record is within 120 bytes of full: ntfs_attr_record_resize()
 * refuses an $INDEX_ROOT growth when new_muse + 120 > alloc_size
 * while old_size + 120 <= alloc_size. The stub is 56 bytes of value
 * against a 48-byte empty root, so the resize grows by 8 bytes and
 * fails exactly when the record holds 897..904 bytes at resize time.
 * The $BITMAP (40 bytes) and $INDEX_ALLOCATION (80 bytes) adds run
 * before the resize, so the record must hold 776..784 bytes before
 * the reparent. Construction, on the 64 MB mkntfs image (1024-byte
 * records):
 *
 *   - mkdir a short-named directory: 544 bytes used, root empty,
 *     no $ATTRIBUTE_LIST.
 *   - one resident named $DATA ("fill", value_off 32 + value) sized
 *     so the record holds 776..784 bytes: filler = (784 - used - 32)
 *     & ~7 (the ADS record is 8-aligned).
 *   - create a 255-character file inside: the 592-byte index entry
 *     cannot fit, the reparent runs, the resize fails.
 *
 * Old code: the root is relocated to an extent record (record 33 in
 * the probe run; $FILE_NAME/$SECURITY_DESCRIPTOR/$DATA moved there
 * by add_attrlist's free_space first). The directory stays readable
 * and ntfsck stays clean -- the defect is a silent layout regression,
 * not corruption. New code: the list creation frees 448 bytes, the
 * retry resize succeeds in place, and the root stays in the base
 * record. That is what the test asserts: root_mft_no() == dir_no.
 *
 * The filler size is computed from the measured record use, not
 * hard-coded, so the test survives layout drift -- but the test
 * CHECKs the resulting 780 bytes, so if the layout ever drifts past
 * the window it fails loudly instead of silently testing the wrong
 * thing. A second probe (filler 424, record 1000 used) showed the
 * error-preservation hunks of the same commit are not organically
 * observable: ntfs_attr_add() self-heals by creating the list and
 * moving attributes out, so ntfs_ibm_add() never sees the failure
 * the -EINVAL mask used to hide. Those hunks, the rollback helper
 * ntfs_ir_move_to_base(), and ntfs_inode_free_empty_extents() are
 * ported verbatim from upstream and covered by the suite as
 * regression only; see docs/D14-INDEX-ROOT-RELOCATION-DESIGN.md §7.
 */

/* Read one record's bytes_in_use straight off the image. */
static int read_record_bytes_used(const char *path, uint64_t mft_no, uint32_t *used_out)
{
	struct ntfs_image img;
	uint8_t *rec = NULL;
	int err;

	err = ntfs_image_open(&img, path, false, 0, 0);
	if (err)
		return err;
	rec = malloc(img.mft_record_size);
	if (!rec) { err = -ENOMEM; goto out; }
	{
		uint64_t off = ntfs_image_map(img.mft_runs, img.n_mft_runs,
					      img.cluster_size,
					      mft_no * img.mft_record_size);
		if (off == UINT64_MAX) { err = -EIO; goto out; }
		if (pread(img.fd, rec, img.mft_record_size, (off_t)off) !=
		    (ssize_t)img.mft_record_size) { err = -EIO; goto out; }
	}
	if (memcmp(rec, "FILE", 4)) { err = -EIO; goto out; }
	if (unfixup(rec, img.mft_record_size, img.sector_size)) { err = -EIO; goto out; }
	*used_out = g32(rec + 0x18);
out:
	free(rec);
	ntfs_image_close(&img);
	return err;
}

/* The $INDEX_ROOT fields of the record for mft_no, read off the
 * image: resident value_length, index_length, allocated_size.
 * -ENOENT if the record holds no $INDEX_ROOT. The E17 test reads
 * the shape off disk after the failed reparent: a valid old root
 * is (48, 32, 32); the upstream transient state would be
 * (48, 40, 40). */
static int read_index_root_shape(const char *path, uint64_t mft_no,
		uint32_t *vlen_out, uint32_t *ilen_out, uint32_t *alloc_out)
{
	struct ntfs_image img;
	uint8_t *rec = NULL;
	int err;

	err = ntfs_image_open(&img, path, false, 0, 0);
	if (err)
		return err;
	rec = malloc(img.mft_record_size);
	if (!rec) { err = -ENOMEM; goto out; }
	{
		uint64_t off = ntfs_image_map(img.mft_runs, img.n_mft_runs,
					      img.cluster_size,
					      mft_no * img.mft_record_size);
		if (off == UINT64_MAX) { err = -EIO; goto out; }
		if (pread(img.fd, rec, img.mft_record_size, (off_t)off) !=
		    (ssize_t)img.mft_record_size) { err = -EIO; goto out; }
	}
	if (memcmp(rec, "FILE", 4)) { err = -EIO; goto out; }
	if (unfixup(rec, img.mft_record_size, img.sector_size)) { err = -EIO; goto out; }
	{
		uint32_t used = g32(rec + 0x18);
		uint8_t *a = rec + g16(rec + 0x14);

		err = -ENOENT;
		while ((uint32_t)(a - rec) + 8 <= used) {
			uint32_t type = g32(a), len = g32(a + 4);

			if (type == 0xffffffffu || !len)
				break;
			if (type == 0x90) {
				uint8_t *v = a + g16(a + 0x14);

				*vlen_out = g32(a + 0x10);
				*ilen_out = g32(v + 20);
				*alloc_out = g32(v + 24);
				err = 0;
				goto out;
			}
			a += len;
		}
	}
out:
	free(rec);
	ntfs_image_close(&img);
	return err;
}

/* Which MFT record holds $INDEX_ROOT for mft_no: the base record, or
 * one of the records its $ATTRIBUTE_LIST names. -ENOENT if none. */
static int find_root_record(const char *path, uint64_t mft_no, uint64_t *out)
{
	struct ntfs_image img;
	uint8_t *rec = NULL;
	uint64_t refs[64];
	int nrefs = 0, err;

	err = ntfs_image_open(&img, path, false, 0, 0);
	if (err)
		return err;
	rec = malloc(img.mft_record_size);
	if (!rec) { err = -ENOMEM; goto out; }
	{
		uint64_t off = ntfs_image_map(img.mft_runs, img.n_mft_runs,
					      img.cluster_size,
					      mft_no * img.mft_record_size);
		if (off == UINT64_MAX) { err = -EIO; goto out; }
		if (pread(img.fd, rec, img.mft_record_size, (off_t)off) !=
		    (ssize_t)img.mft_record_size) { err = -EIO; goto out; }
	}
	if (memcmp(rec, "FILE", 4)) { err = -EIO; goto out; }
	if (unfixup(rec, img.mft_record_size, img.sector_size)) { err = -EIO; goto out; }
	{
		uint32_t used = g32(rec + 0x18);
		uint8_t *a = rec + g16(rec + 0x14);

		while ((uint32_t)(a - rec) + 8 <= used) {
			uint32_t type = g32(a), len = g32(a + 4);

			if (type == 0xffffffffu || !len)
				break;
			if (type == 0x90) { *out = mft_no; err = 0; goto out; }
			if (type == 0x20 && !a[8]) {
				uint8_t *v = a + g16(a + 0x14);
				uint32_t vlen = g32(a + 0x10);
				uint8_t *e = v, *end = v + vlen;

				while (e + 26 <= end && nrefs < 64) {
					uint16_t elen = g16(e + 4);
					uint64_t mref;

					if (!elen)
						break;
					mref = g64(e + 16) & 0xffffffffffffULL;
					{
						bool seen = false;

						for (int i = 0; i < nrefs; i++)
							if (refs[i] == mref) seen = true;
						if (!seen)
							refs[nrefs++] = mref;
					}
					e += elen;
				}
			}
			a += len;
		}
	}
	for (int i = 0; i < nrefs; i++) {
		uint64_t off;

		if (refs[i] == mft_no)
			continue;
		off = ntfs_image_map(img.mft_runs, img.n_mft_runs,
				     img.cluster_size,
				     refs[i] * img.mft_record_size);
		if (off == UINT64_MAX)
			continue;
		if (pread(img.fd, rec, img.mft_record_size, (off_t)off) !=
		    (ssize_t)img.mft_record_size)
			continue;
		if (memcmp(rec, "FILE", 4))
			continue;
		if (unfixup(rec, img.mft_record_size, img.sector_size))
			continue;
		{
			uint32_t used = g32(rec + 0x18);
			uint8_t *a = rec + g16(rec + 0x14);

			while ((uint32_t)(a - rec) + 8 <= used) {
				uint32_t type = g32(a), len = g32(a + 4);

				if (type == 0xffffffffu || !len)
					break;
				if (type == 0x90) { *out = refs[i]; err = 0; goto out; }
				a += len;
			}
		}
	}
	err = -ENOENT;
out:
	free(rec);
	ntfs_image_close(&img);
	return err;
}

static void test_index_root_relocation_retry(void)
{
	struct session s;
	ntfs_inode_t *dir = NULL, *f = NULL;
	char longname[256];
	uint64_t dir_no, root_rec = 0;
	uint32_t used = 0;
	int filler, err;

	memset(longname, 'f', 255);
	longname[255] = 0;

	scratch_path("reloc");
	if (copy_base(scratch) != 0) {
		fprintf(stderr, "SKIP test_index_root_relocation_retry: no base image\n");
		return;
	}

	err = session_open(&s, scratch);
	CHECKF(err == 0, "mount failed: %d", err);
	if (err) goto out;
	err = ntfs_mkdir(s.root, "grow", 0040755, &dir);
	CHECKF(err == 0, "mkdir failed: %d", err);
	if (err) goto close;
	dir_no = ntfs_inode_number(dir);

	CHECK(ntfs_volume_sync(s.vol) == 0);
	err = read_record_bytes_used(scratch, dir_no, &used);
	CHECKF(err == 0, "read_record_bytes_used failed: %d", err);
	if (err) goto close;
	/* Aim for 776..784 bytes used: the window in which the reparent's
	 * stub resize fails (see the header comment). The filler ADS
	 * record is value_off 32 + value, 8-aligned, so round the value
	 * down to a multiple of 8. */
	filler = (784 - (int)used - 32) & ~7;
	CHECKF(filler > 0, "no room for the filler: record holds %u bytes", used);
	if (filler <= 0) goto close;
	{
		char *fill = malloc((size_t)filler);

		if (!fill) goto close;
		memset(fill, 'x', (size_t)filler);
		err = ntfs_setxattr(dir, "fill", fill, (size_t)filler, 0);
		free(fill);
		CHECKF(err == 0, "setxattr('fill', %d) failed: %d", filler, err);
		if (err) goto close;
	}
	CHECK(ntfs_volume_sync(s.vol) == 0);
	err = read_record_bytes_used(scratch, dir_no, &used);
	CHECKF(err == 0, "read_record_bytes_used failed: %d", err);
	if (err) goto close;
	CHECKF(used > 776 && used <= 784,
	       "record holds %u bytes after the filler, want 777..784", used);
	if (used <= 776 || used > 784) goto close;

	err = ntfs_create(dir, longname, 0100644, &f);
	CHECKF(err == 0, "create(255-char) failed: %d", err);
	if (err) goto close;
	ntfs_inode_put(f);
	f = NULL;
	CHECK(ntfs_volume_sync(s.vol) == 0);

	/* The root must still live in the base record: the old code
	 * relocated it to an extent record here. */
	err = find_root_record(scratch, dir_no, &root_rec);
	CHECKF(err == 0, "find_root_record failed: %d", err);
	if (err == 0)
		CHECKF(root_rec == dir_no,
		       "$INDEX_ROOT lives in record %llu, want base record %llu",
		       (unsigned long long)root_rec, (unsigned long long)dir_no);

	/* The file itself must still be lookable-up, in-session. */
	err = ntfs_lookup(dir, longname, &f);
	CHECKF(err == 0, "lookup(255-char) failed after the reparent: %d", err);
	if (err == 0) {
		ntfs_inode_put(f);
		f = NULL;
	}
close:
	if (dir)
		ntfs_inode_put(dir);
	dir = NULL;
	session_close(&s);
	if (err) goto out;
	fsck_ok(scratch, "reparent that must not relocate the root");

	/* And after a remount, from disk rather than from cache. */
	if (session_open(&s, scratch) == 0) {
		if (ntfs_lookup(s.root, "grow", &dir) == 0) {
			err = ntfs_lookup(dir, longname, &f);
			CHECKF(err == 0, "lookup(255-char) failed after remount: %d", err);
			if (err == 0) {
				ntfs_inode_put(f);
				f = NULL;
			}
			err = find_root_record(scratch, dir_no, &root_rec);
			CHECKF(err == 0, "find_root_record failed after remount: %d", err);
			if (err == 0)
				CHECKF(root_rec == dir_no,
				       "$INDEX_ROOT lives in record %llu after remount, want base %llu",
				       (unsigned long long)root_rec,
				       (unsigned long long)dir_no);
			ntfs_inode_put(dir);
		} else {
			CHECKF(false, "the directory itself vanished across a remount");
		}
		session_close(&s);
	}
out:
	cleanup_image(scratch);
	printf("test_index_root_relocation_retry\n");
}

/* ---- E17: grow the index root value before the reparent header ---- */

/*
 * Upstream 0bb508fb3b97 (CVE-2026-72211): ntfs_ir_reparent() must
 * grow the resident $INDEX_ROOT value BEFORE publishing the larger
 * stub header (index_length/allocated_size 40 over a 32-byte index
 * area for an empty root). The old code published first and
 * resized after; when the resize failed -ENOSPC the recovery ran
 * with a transiently corrupt root in the record.
 *
 * The construction is the D14 construction plus a disk-full
 * budget, on a 2 MB image (see docs/E17-... §5 for the measured
 * probe numbers): "grow" to the D14 window, a 1-cluster "pad"
 * file and an empty "burn" file in the root, fill the root with
 * 8-char names to -ENOSPC, burn exactly one MFT slot with ADS
 * extents on "burn" (stop at the first free_mft decrease -- the
 * remaining free bits are the $MFT tail reserve, and a further
 * extent allocation fails and takes the volume read-only),
 * delete "pad" for exactly 1 usable slot + 1 cluster, then
 * create a 255-char file in "grow". The file's record takes the
 * last usable slot, the reparent's index block takes the last
 * cluster, the stub resize fails -ENOSPC, and the recovery finds
 * no slot and no cluster.
 *
 * The DISCRIMINATING assertion is the in-memory header at the
 * resize failure, recorded by the hook below: fixed code leaves
 * the old valid root (32, 32, 48); old code published the stub
 * first (40, 40, 48). The on-disk assertions are regression pins
 * only -- the probe proves the upstream on-disk corruption does
 * NOT reproduce in this port (the journal + inode-private mrec
 * copies confine the transient header to the aborted
 * transaction), so they pass on both trees.
 */
extern void (*ntfs_test_reparent_resize_hook)(unsigned int index_length,
		unsigned int allocated_size, unsigned int value_length);

/* Round 307: force the genuine error path (ntfs_handle_error)
 * so the G45 pin keeps its read-only-with-unflushed-delete
 * state now that the reparent -ENOSPC itself is clean. */
extern void ntfs_test_force_handle_error(ntfs_volume_t *handle);

static unsigned int e17_hook_fired;
static unsigned int e17_hook_ilen, e17_hook_alloc, e17_hook_vlen;

static void e17_resize_hook(unsigned int ilen, unsigned int alloc, unsigned int vlen)
{
	e17_hook_fired++;
	e17_hook_ilen = ilen;
	e17_hook_alloc = alloc;
	e17_hook_vlen = vlen;
}

static void test_index_root_grow_before_reparent(void)
{
	struct session s;
	struct ntfs_volume_info info;
	ntfs_inode_t *dir = NULL, *f = NULL, *burn = NULL;
	char longname[256];
	uint64_t dir_no = 0;
	uint64_t fill_free_mft = 0;
	uint32_t used = 0, vlen = 0, ilen = 0, alloc = 0;
	int filler, err;
	int created = 0;

	memset(longname, 'f', 255);
	longname[255] = 0;

	/* A 2 MB image: the construction needs the DISK full, not
	 * just the record. make_image, not copy_base (64 MB). */
	scratch_path("growfull");
	if (make_image(scratch, 2) != 0) {
		fprintf(stderr, "SKIP test_index_root_grow_before_reparent: no 2 MB image\n");
		return;
	}

	/* ---- Session 1: setup + fill (the probe's phases 0-2). ---- */
	err = session_open(&s, scratch);
	CHECKF(err == 0, "mount failed: %d", err);
	if (err) goto out;
	err = ntfs_mkdir(s.root, "grow", 0040755, &dir);
	CHECKF(err == 0, "mkdir failed: %d", err);
	if (err) goto close1;
	dir_no = ntfs_inode_number(dir);

	/* "grow" to the D14 window, exactly as the D14 test does. */
	CHECK(ntfs_volume_sync(s.vol) == 0);
	err = read_record_bytes_used(scratch, dir_no, &used);
	CHECKF(err == 0, "read_record_bytes_used failed: %d", err);
	if (err) goto close1;
	filler = (784 - (int)used - 32) & ~7;
	CHECKF(filler > 0, "no room for the filler: record holds %u bytes", used);
	if (filler <= 0) goto close1;
	{
		char *fill = malloc((size_t)filler);

		if (!fill) goto close1;
		memset(fill, 'x', (size_t)filler);
		err = ntfs_setxattr(dir, "fill", fill, (size_t)filler, 0);
		free(fill);
		CHECKF(err == 0, "setxattr('fill', %d) failed: %d", filler, err);
		if (err) goto close1;
	}
	CHECK(ntfs_volume_sync(s.vol) == 0);
	err = read_record_bytes_used(scratch, dir_no, &used);
	CHECKF(err == 0, "read_record_bytes_used failed: %d", err);
	if (err) goto close1;
	CHECKF(used > 776 && used <= 784,
	       "record holds %u bytes after the filler, want 777..784", used);
	if (used <= 776 || used > 784) goto close1;

	/* "pad": one cluster, in the root. "burn": an empty file in
	 * the root whose ADS extents will burn MFT slots later. */
	err = ntfs_create(s.root, "pad", 0100644, &f);
	CHECKF(err == 0, "create(pad) failed: %d", err);
	if (err) goto close1;
	{
		char data[4096];

		memset(data, 'p', sizeof(data));
		CHECKF(ntfs_write(f, data, sizeof(data), 0) == (ssize_t)sizeof(data),
		       "pad write failed");
	}
	ntfs_inode_put(f);
	f = NULL;
	err = ntfs_create(s.root, "burn", 0100644, &burn);
	CHECKF(err == 0, "create(burn) failed: %d", err);
	if (err) goto close1;

	err = ntfs_volume_get_info(s.vol, &info);
	CHECKF(err == 0, "get_info failed: %d", err);
	if (err) goto close1;
	CHECKF(info.free_clusters == 329,
	       "after pad+burn free_clusters=%llu, want 329",
	       (unsigned long long)info.free_clusters);
	CHECKF(info.free_mft_records == 12,
	       "after pad+burn free_mft=%llu, want 12",
	       (unsigned long long)info.free_mft_records);
	if (info.free_clusters != 329 || info.free_mft_records != 12) goto close1;

	/* Fill the root with empty 8-char names until the disk is
	 * full. The probe measures 1099 creates, then -ENOSPC, with
	 * free_clusters 0 and free_mft 11 (the 11 are mostly inside
	 * the dynamic tail reserve for $MFT metadata -- see the
	 * design doc). The name format is the probe's ("e%05dxx"). */
	for (int i = 0; ; i++) {
		char name[16];

		if (i > 5000) { err = -EIO; break; }
		snprintf(name, sizeof(name), "e%05dxx", i);
		err = ntfs_create(s.root, name, 0100644, &f);
		if (err)
			break;
		ntfs_inode_put(f);
		f = NULL;
		created++;
	}
	CHECKF(err == -ENOSPC, "fill stopped with %d, want -ENOSPC", err);
	CHECKF(created >= 1000 && created <= 1200,
	       "fill created %d names, want 1000..1200", created);
	if (err != -ENOSPC) goto close1;
	err = ntfs_volume_get_info(s.vol, &info);
	CHECKF(err == 0, "get_info failed: %d", err);
	if (err) goto close1;
	CHECKF(info.free_clusters == 0,
	       "at fill failure free_clusters=%llu, want 0",
	       (unsigned long long)info.free_clusters);
	fill_free_mft = info.free_mft_records;
	CHECKF(fill_free_mft >= 1 && fill_free_mft <= 16,
	       "at fill failure free_mft=%llu, want 1..16",
	       (unsigned long long)fill_free_mft);
	if (info.free_clusters != 0 || fill_free_mft < 1 || fill_free_mft > 16) goto close1;
	err = 0;	/* the fill's -ENOSPC is the expected stop */
close1:
	if (burn)
		ntfs_inode_put(burn);
	burn = NULL;
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	if (dir)
		ntfs_inode_put(dir);
	dir = NULL;
	session_close(&s);
	if (err) goto out;

	/* ---- Session 2: burn + pad-delete (probe phase 4).
	 * A fresh mount, as in the probe: the burn's first setxattr
	 * fails -ENOSPC in the continuing session (its attr_add
	 * takes the $ATTRIBUTE_LIST path and the extent allocation
	 * finds no usable slot), while in a fresh mount it works
	 * -- the dynamic tail reserve and the $MFT runlist state
	 * are rebuilt at mount. The reason the continuing session
	 * differs is not fully pinned down; the test mirrors the
	 * probe's mount boundaries rather than depending on it.
	 * Session 2 ends here (close): the pad delete must be
	 * flushed to disk before the trigger's abort in session 3
	 * -- in one continuing session the abort leaves the
	 * delete's not-yet-flushed index/$Bitmap changes behind
	 * on disk (ntfsck: stale "pad" entry in the root,
	 * $Bitmap mismatch), filed as sweep item G45. */
	err = session_open(&s, scratch);
	CHECKF(err == 0, "remount failed: %d", err);
	if (err) goto out;
	err = ntfs_lookup(s.root, "burn", &burn);
	CHECKF(err == 0, "lookup(burn) failed: %d", err);
	if (err) goto close2;
	err = ntfs_lookup(s.root, "grow", &dir);
	CHECKF(err == 0, "lookup(grow) failed: %d", err);
	if (err) goto close2;

	/* Burn exactly one MFT slot: add ADS streams to "burn"
	 * until free_mft first decreases, then stop. A further
	 * extent allocation fails -ENOSPC (the rest of the free
	 * bits are the tail reserve) and takes the volume
	 * read-only, so the loop must not run past the first
	 * decrease. */
	{
		uint64_t start_free;

		err = ntfs_volume_get_info(s.vol, &info);
		CHECKF(err == 0, "get_info failed: %d", err);
		if (err) goto close2;
		start_free = info.free_mft_records;
		for (int nads = 0; nads < 2000; nads++) {
			char aname[32], aval[8];

			snprintf(aname, sizeof(aname), "b%d", nads);
			memset(aval, 'b', sizeof(aval));
			err = ntfs_setxattr(burn, aname, aval, sizeof(aval), 0);
			if (err)
				break;
			err = ntfs_volume_get_info(s.vol, &info);
			if (err)
				break;
			if (info.free_mft_records < start_free)
				break;
		}
		CHECKF(err == 0, "burn failed: %d", err);
		CHECKF(info.free_mft_records == start_free - 1,
		       "burn moved free_mft %llu -> %llu, want exactly one slot",
		       (unsigned long long)start_free,
		       (unsigned long long)info.free_mft_records);
		if (err || info.free_mft_records != start_free - 1) goto close2;
	}
	ntfs_inode_put(burn);
	burn = NULL;

	/* Delete "pad": exactly 1 usable slot + 1 cluster. The
	 * free_mft check is relative to the fill value: the burn
	 * took one slot and deleting pad frees one. */
	err = ntfs_unlink(s.root, "pad");
	CHECKF(err == 0, "unlink(pad) failed: %d", err);
	if (err) goto close2;
	err = ntfs_volume_get_info(s.vol, &info);
	CHECKF(err == 0, "get_info failed: %d", err);
	if (err) goto close2;
	CHECKF(info.free_clusters == 1,
	       "after deleting pad free_clusters=%llu, want 1",
	       (unsigned long long)info.free_clusters);
	CHECKF(info.free_mft_records == fill_free_mft,
	       "after deleting pad free_mft=%llu, want %llu (fill value)",
	       (unsigned long long)info.free_mft_records,
	       (unsigned long long)fill_free_mft);
	if (info.free_clusters != 1 || info.free_mft_records != fill_free_mft) goto close2;
	err = 0;
close2:
	if (burn)
		ntfs_inode_put(burn);
	burn = NULL;
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	if (dir)
		ntfs_inode_put(dir);
	dir = NULL;
	session_close(&s);
	if (err) goto out;

	/* ---- Session 3: trigger (probe phase 3). Fresh mount:
	 * the pad delete is flushed to disk by session 2's close,
	 * so the trigger's abort cannot take its index/$Bitmap
	 * changes with it (see the session-2 note above). */
	err = session_open(&s, scratch);
	CHECKF(err == 0, "remount failed: %d", err);
	if (err) goto out;
	err = ntfs_lookup(s.root, "grow", &dir);
	CHECKF(err == 0, "lookup(grow) failed: %d", err);
	if (err) goto close3;

	/* The trigger: a 255-char create in "grow". The file's
	 * record takes the last usable slot, the reparent's index
	 * block takes the last cluster, the stub resize fails
	 * -ENOSPC, and the recovery finds no slot and no cluster.
	 * The hook records the $INDEX_ROOT header at the resize
	 * failure: fixed code leaves the old valid root
	 * (32, 32, 48); old code published the stub first
	 * (40, 40, 48). */
	e17_hook_fired = 0;
	e17_hook_ilen = e17_hook_alloc = e17_hook_vlen = 0;
	ntfs_test_reparent_resize_hook = e17_resize_hook;
	err = ntfs_create(dir, longname, 0100644, &f);
	ntfs_test_reparent_resize_hook = NULL;
	CHECKF(err == -ENOSPC, "create(255-char) returned %d, want -ENOSPC", err);
	if (!err) {
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECKF(e17_hook_fired == 1, "resize hook fired %u times, want 1", e17_hook_fired);
	CHECKF(e17_hook_ilen == 32, "hook index_length=%u, want 32 (old root)", e17_hook_ilen);
	CHECKF(e17_hook_alloc == 32, "hook allocated_size=%u, want 32 (old root)", e17_hook_alloc);
	CHECKF(e17_hook_vlen == 48, "hook value_length=%u, want 48", e17_hook_vlen);
	if (err != -ENOSPC) goto close3;
	err = 0;	/* the -ENOSPC above is the expected outcome */

	/* Round 307: the failed reparent is a full disk, not
	 * corruption -- the volume must still be read-write.
	 * Before the fix ntfs_ir_make_space() called
	 * ntfs_error() on the reparent -ENOSPC, remounting the
	 * volume read-only and leaving it dirty so a RW
	 * remount was refused. */
	err = ntfs_volume_get_info(s.vol, &info);
	CHECKF(err == 0, "get_info after trigger failed: %d", err);
	if (err) goto close3;
	CHECKF(!info.read_only,
	       "volume went read-only after the failed reparent (ro_reason=%d)",
	       (int)info.ro_reason);
	if (info.read_only) { err = -EROFS; goto close3; }

	/* Regression pins (pass on both trees -- the probe proves
	 * the on-disk corruption does not reproduce in this port):
	 * the on-disk root is the old valid one and ntfsck is
	 * clean. */
	ntfs_volume_sync(s.vol);
	err = read_index_root_shape(scratch, dir_no, &vlen, &ilen, &alloc);
	CHECKF(err == 0, "read_index_root_shape failed: %d", err);
	if (err == 0) {
		CHECKF(vlen == 48 && ilen == 32 && alloc == 32,
		       "on-disk root is (%u, %u, %u), want (48, 32, 32)",
		       vlen, ilen, alloc);
	}

	/* Retry after freeing space: deleting two filler files
	 * frees the two $MFT slots the retry needs (the new
	 * file's record and "grow"'s $ATTRIBUTE_LIST extent;
	 * the index block reuses the cluster the failed
	 * reparent already allocated to the $INDEX_ALLOCATION).
	 * The same create must now succeed through the same
	 * reparent. */
	err = ntfs_unlink(s.root, "e00000xx");
	CHECKF(err == 0, "unlink(e00000xx) failed: %d", err);
	if (err) goto close3;
	err = ntfs_unlink(s.root, "e00001xx");
	CHECKF(err == 0, "unlink(e00001xx) failed: %d", err);
	if (err) goto close3;
	err = ntfs_create(dir, longname, 0100644, &f);
	CHECKF(err == 0, "retry create(255-char) after freeing space failed: %d", err);
	if (err) goto close3;
	ntfs_inode_put(f);
	f = NULL;
	err = ntfs_lookup(dir, longname, &f);
	CHECKF(err == 0, "lookup(255-char) after retry failed: %d", err);
	if (err == 0) {
		ntfs_inode_put(f);
		f = NULL;
	}
	err = 0;
close3:
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	if (dir)
		ntfs_inode_put(dir);
	dir = NULL;
	session_close(&s);
	if (err) goto out;
	fsck_ok(scratch, "failed reparent that must leave a valid root");

	/* After a RW remount (the clean unmount cleared the
	 * dirty flag): "grow" and the retried 255-char name
	 * must both be lookable up. */
	if (session_open(&s, scratch) == 0) {
		if (ntfs_lookup(s.root, "grow", &dir) == 0) {
			err = ntfs_lookup(dir, longname, &f);
			CHECKF(err == 0, "lookup(255-char) after remount returned %d, want 0", err);
			if (err == 0) {
				ntfs_inode_put(f);
				f = NULL;
			}
			ntfs_inode_put(dir);
			dir = NULL;
		} else {
			CHECKF(false, "the directory itself vanished across a remount");
		}
		session_close(&s);
	} else {
		CHECKF(false, "RW remount failed after the failed create");
	}
out:
	cleanup_image(scratch);
	printf("test_index_root_grow_before_reparent\n");
}

/* ---- G45: same-mount delete + failed-create abort (round 171) ---- */

/*
 * G45 (round 171): the E17 construction, but the pad delete and the
 * trigger run in ONE mount instead of two sessions. An error
 * takes the volume read-only (the trigger's -ENOSPC abort did
 * until round 307 made it clean; the test now forces the error
 * path directly), the unmount sync is
 * skipped, and the teardown drops the delete's not-yet-flushed
 * index/$Bitmap changes -- the delete's committed state is left
 * behind on disk. Two defects, both fixed here:
 *
 * (1) ntfs_put_super retired the log (clean close) even though an
 * error had taken the volume read-only: ntfs_handle_error() set
 * SB_RDONLY but never NVolErrors, so the close gate's !NVolErrors
 * held and the log was marked clean over unflushed data. The next
 * mount found a clean log, nothing to replay, and ntfsck reported
 * the stale "pad" entry, the record-32 $MFT:$BITMAP mismatch and
 * the cluster-bitmap difference. ntfs_handle_error() now sets
 * NVolErrors on the remount-ro / shutdown paths, so put_super
 * abandons the writer and the log stays dirty for replay.
 *
 * (2) With the log left dirty, replay refused the whole journal
 * (-22): the delete's flag-clear had reached the disk at evict
 * (record 32 free, MR_LSN 0, attributes still present) while its
 * $FILE_NAME removal and $MFT:$BITMAP clear had not, and the
 * redo's DeleteAttribute for the $FILE_NAME hit a record that
 * check_file_record refuses because it is not in use. The redo
 * now skips an attribute op targeting an already-free record
 * (the record is gone, so the attribute is gone with it), which
 * lets it reach the Deallocate ("already free") and the
 * ClearBits. See the comment at that skip in logfile_replay.c.
 *
 * The discriminating assertions: the log is DIRTY after the
 * unmount (without fix 1 it is clean), the replay SUCCEEDS with
 * redone > 0 and undone == 0 (without fix 2 it refuses -22), and
 * ntfsck is clean apart from the known $Bitmap lag. "pad" must
 * be gone after the replay (the delete's committed state
 * recovered) and the 255-char name must be absent (the aborted
 * create left nothing).
 */

/* Analyse the journal of the image at @path without writing. */
static int g45_analyse_path(const char *path, struct ntfs_logfile_analysis *out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_logfile_analyse(dev, out);
	ntfs_bdev_close(dev);
	return err;
}

/* Replay the journal of the image at @path. Fills @out. */
static int g45_replay_path(const char *path, struct ntfs_logfile_analysis *out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_logfile_replay_device(dev, out);
	ntfs_bdev_close(dev);
	return err;
}

/*
 * ntfsck -n, excusing only the known $Bitmap lag (the same rule as
 * test_journal.c run_ntfsck_allow_bitmap_lag; round 280: leaked-bit
 * direction only; the clear-but-owned hazard is fixed by the
 * device flush barrier before a DeleteDirtyClusters retirement):
 * a "Fix it?" line is a
 * real error unless it names the cluster bitmap, and any other
 * diagnostic line is a real error. Returns 0 when clean-or-lag-only.
 */
static int g45_ntfsck_allow_bitmap_lag(const char *path)
{
	static const char *ck;
	char cmd[2600], out[1024];
	FILE *p;
	int rc, saw_other = 0;

	if (!ck)
		ck = tool_path("NTFS_NTFSCK", "tools/.local-plus/sbin/ntfsck");
	if (!have_tool(ck))
		return 0;
	snprintf(out, sizeof(out), "%s/ttntfs-bigdir-%d-ntfsck.txt",
		 scratch_dir(), (int)getpid());
	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' >'%s' 2>&1",
		 ck, path, out);
	rc = system(cmd);
	if (rc == -1)
		return -1;
	if (WIFEXITED(rc) && WEXITSTATUS(rc) == 0) {
		unlink(out);
		return 0;
	}
	p = fopen(out, "r");
	if (!p)
		return -1;
	{
		char line[512];

		while (fgets(line, sizeof(line), p)) {
			if (strstr(line, "Errors remains:") ||
			    strstr(line, "errors left"))
				continue;
			if (strstr(line, "Parse #") ||
			    strstr(line, "percent completed") ||
			    strstr(line, "100.00"))
				continue;
			if (strstr(line, "Fix it?")) {
				if (!strstr(line, "Cluster bitmap"))
					saw_other = 1;
				continue;
			}
			if (strstr(line, "Cluster bitmap"))
				continue;
			if (strstr(line, "Inode") || strstr(line, "orphan") ||
			    strstr(line, "Found") || strstr(line, "error") ||
			    strstr(line, "Error") || strstr(line, "INDX") ||
			    strstr(line, "index"))
				saw_other = 1;
		}
	}
	fclose(p);
	unlink(out);
	return saw_other ? (WIFEXITED(rc) ? WEXITSTATUS(rc) : -1) : 0;
}

/*
 * Session 1 of the E17 construction: a 2 MB image with "grow" at the
 * D14 window, a 1-cluster "pad" and an empty "burn" in the root, and
 * the root filled with 8-char names to -ENOSPC. Returns 0 with
 * @fill_free_mft set to the free-MFT count at the fill failure.
 * The session is closed on return.
 */
static int g45_setup_full(uint64_t *fill_free_mft_out)
{
	struct session s;
	struct ntfs_volume_info info;
	ntfs_inode_t *dir = NULL, *f = NULL, *burn = NULL;
	uint64_t dir_no = 0;
	uint32_t used = 0;
	int filler, err;
	int created = 0;

	err = session_open(&s, scratch);
	if (err)
		return err;
	err = ntfs_mkdir(s.root, "grow", 0040755, &dir);
	if (err)
		goto close1;
	dir_no = ntfs_inode_number(dir);

	CHECK(ntfs_volume_sync(s.vol) == 0);
	err = read_record_bytes_used(scratch, dir_no, &used);
	if (err)
		goto close1;
	filler = (784 - (int)used - 32) & ~7;
	if (filler <= 0) {
		err = -EIO;
		goto close1;
	}
	{
		char *fill = malloc((size_t)filler);

		if (!fill) {
			err = -ENOMEM;
			goto close1;
		}
		memset(fill, 'x', (size_t)filler);
		err = ntfs_setxattr(dir, "fill", fill, (size_t)filler, 0);
		free(fill);
		if (err)
			goto close1;
	}
	CHECK(ntfs_volume_sync(s.vol) == 0);
	err = read_record_bytes_used(scratch, dir_no, &used);
	if (err)
		goto close1;
	if (used <= 776 || used > 784) {
		err = -EIO;
		goto close1;
	}

	err = ntfs_create(s.root, "pad", 0100644, &f);
	if (err)
		goto close1;
	{
		char data[4096];

		memset(data, 'p', sizeof(data));
		if (ntfs_write(f, data, sizeof(data), 0) != (ssize_t)sizeof(data)) {
			err = -EIO;
			goto close1;
		}
	}
	ntfs_inode_put(f);
	f = NULL;
	err = ntfs_create(s.root, "burn", 0100644, &burn);
	if (err)
		goto close1;

	err = ntfs_volume_get_info(s.vol, &info);
	if (err)
		goto close1;
	if (info.free_clusters != 329 || info.free_mft_records != 12) {
		err = -EIO;
		goto close1;
	}

	for (int i = 0; ; i++) {
		char name[16];

		if (i > 5000) { err = -EIO; break; }
		snprintf(name, sizeof(name), "e%05dxx", i);
		err = ntfs_create(s.root, name, 0100644, &f);
		if (err)
			break;
		ntfs_inode_put(f);
		f = NULL;
		created++;
	}
	if (err != -ENOSPC)
		goto close1;
	if (created < 1000 || created > 1200) {
		err = -EIO;
		goto close1;
	}
	err = ntfs_volume_get_info(s.vol, &info);
	if (err)
		goto close1;
	if (info.free_clusters != 0 || info.free_mft_records < 1 ||
	    info.free_mft_records > 16) {
		err = -EIO;
		goto close1;
	}
	*fill_free_mft_out = info.free_mft_records;
	err = 0;
close1:
	if (burn)
		ntfs_inode_put(burn);
	if (f)
		ntfs_inode_put(f);
	if (dir)
		ntfs_inode_put(dir);
	session_close(&s);
	return err;
}

static void test_g45_delete_abort_replay(void)
{
	struct session s;
	struct ntfs_volume_info info;
	ntfs_inode_t *dir = NULL, *f = NULL, *burn = NULL;
	struct ntfs_logfile_analysis an;
	char longname[256];
	uint64_t fill_free_mft = 0;
	int err;

	memset(longname, 'f', 255);
	longname[255] = 0;

	scratch_path("g45full");
	if (make_image(scratch, 2) != 0) {
		fprintf(stderr, "SKIP test_g45_delete_abort_replay: no 2 MB image\n");
		return;
	}
	err = g45_setup_full(&fill_free_mft);
	CHECKF(err == 0, "G45 setup failed: %d", err);
	if (err)
		goto out;

	/* ---- Session 2: burn + delete + trigger in ONE mount. ---- */
	err = session_open(&s, scratch);
	CHECKF(err == 0, "remount failed: %d", err);
	if (err)
		goto out;
	err = ntfs_lookup(s.root, "burn", &burn);
	CHECKF(err == 0, "lookup(burn) failed: %d", err);
	if (err)
		goto close2;
	err = ntfs_lookup(s.root, "grow", &dir);
	CHECKF(err == 0, "lookup(grow) failed: %d", err);
	if (err)
		goto close2;

	/* Burn exactly one MFT slot, as in the E17 test. */
	{
		uint64_t start_free;

		err = ntfs_volume_get_info(s.vol, &info);
		if (err)
			goto close2;
		start_free = info.free_mft_records;
		for (int nads = 0; nads < 2000; nads++) {
			char aname[32], aval[8];

			snprintf(aname, sizeof(aname), "b%d", nads);
			memset(aval, 'b', sizeof(aval));
			err = ntfs_setxattr(burn, aname, aval, sizeof(aval), 0);
			if (err)
				break;
			err = ntfs_volume_get_info(s.vol, &info);
			if (err)
				break;
			if (info.free_mft_records < start_free)
				break;
		}
		CHECKF(err == 0, "burn failed: %d", err);
		CHECKF(info.free_mft_records == start_free - 1,
		       "burn moved free_mft %llu -> %llu, want exactly one slot",
		       (unsigned long long)start_free,
		       (unsigned long long)info.free_mft_records);
		if (err || info.free_mft_records != start_free - 1)
			goto close2;
	}
	ntfs_inode_put(burn);
	burn = NULL;

	/* Delete "pad": exactly 1 usable slot + 1 cluster. */
	err = ntfs_unlink(s.root, "pad");
	CHECKF(err == 0, "unlink(pad) failed: %d", err);
	if (err)
		goto close2;
	err = ntfs_volume_get_info(s.vol, &info);
	if (err)
		goto close2;
	CHECKF(info.free_clusters == 1,
	       "after deleting pad free_clusters=%llu, want 1",
	       (unsigned long long)info.free_clusters);
	CHECKF(info.free_mft_records == fill_free_mft,
	       "after deleting pad free_mft=%llu, want %llu (fill value)",
	       (unsigned long long)info.free_mft_records,
	       (unsigned long long)fill_free_mft);
	if (info.free_clusters != 1 || info.free_mft_records != fill_free_mft)
		goto close2;

	/* The trigger: a 255-char create in "grow". It fails
	 * -ENOSPC. Round 307: that failure is clean now -- the
	 * volume stays read-write (the reparent -ENOSPC no
	 * longer trips ntfs_error). The G45 state (error took
	 * the volume read-only with the delete unflushed) is
	 * then forced through the genuine error path, so the
	 * dirty-log / replay assertions below keep pinning
	 * the G45 fixes. No sync: the unmount must not flush
	 * the delete. */
	err = ntfs_create(dir, longname, 0100644, &f);
	CHECKF(err == -ENOSPC, "create(255-char) returned %d, want -ENOSPC", err);
	if (!err) {
		ntfs_inode_put(f);
		f = NULL;
	}
	if (err != -ENOSPC)
		goto close2;
	err = ntfs_volume_get_info(s.vol, &info);
	if (err)
		goto close2;
	CHECKF(!info.read_only,
	       "volume went read-only after the failed reparent (ro_reason=%d)",
	       (int)info.ro_reason);
	ntfs_test_force_handle_error(s.vol);
	err = ntfs_volume_get_info(s.vol, &info);
	if (err)
		goto close2;
	CHECKF(info.read_only, "volume is not read-only after the forced error");
	CHECKF(info.ro_reason == NTFS_RO_ERRORS,
	       "ro_reason=%d, want NTFS_RO_ERRORS (%d)",
	       (int)info.ro_reason, (int)NTFS_RO_ERRORS);
	err = 0;
close2:
	if (burn)
		ntfs_inode_put(burn);
	burn = NULL;
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	if (dir)
		ntfs_inode_put(dir);
	dir = NULL;
	session_close(&s);
	if (err)
		goto out;

	/* The log must be DIRTY after the unmount: without fix 1
	 * put_super retired it and the delete is lost with nothing
	 * to replay. */
	memset(&an, 0, sizeof(an));
	err = g45_analyse_path(scratch, &an);
	CHECKF(err == 0, "log analyse failed: %d", err);
	if (err)
		goto out;
	CHECKF(an.clean == 0, "log is clean after the unmount; the delete has nothing to replay");
	if (an.clean)
		goto out;

	/* Replay must succeed: without fix 2 it refuses -22 on the
	 * DeleteAttribute for the already-freed record 32. The
	 * delete is committed and the create aborted, so nothing
	 * is undone. */
	memset(&an, 0, sizeof(an));
	err = g45_replay_path(scratch, &an);
	CHECKF(err == 0, "replay failed: %d (%s)", err, an.message);
	if (err)
		goto out;
	CHECKF(an.clean != 0, "log is not clean after replay");
	CHECKF(an.records_redone > 0, "replay redone %u records, want > 0",
	       an.records_redone);
	CHECKF(an.records_undone == 0, "replay undone %u records, want 0",
	       an.records_undone);
	CHECKF(g45_ntfsck_allow_bitmap_lag(scratch) == 0,
	       "ntfsck reports more than the excused $Bitmap lag after replay");

	/* After an RO remount: "pad" is gone (the delete's committed
	 * state recovered by the replay) and the 255-char name was
	 * never created. */
	if (session_open_ro(&s, scratch) == 0) {
		err = ntfs_lookup(s.root, "pad", &f);
		CHECKF(err == -ENOENT, "lookup(pad) after replay returned %d, want -ENOENT", err);
		if (err == 0) {
			ntfs_inode_put(f);
			f = NULL;
		}
		if (ntfs_lookup(s.root, "grow", &dir) == 0) {
			err = ntfs_lookup(dir, longname, &f);
			CHECKF(err == -ENOENT, "lookup(255-char) after replay returned %d, want -ENOENT", err);
			if (err == 0) {
				ntfs_inode_put(f);
				f = NULL;
			}
			ntfs_inode_put(dir);
			dir = NULL;
		} else {
			CHECKF(false, "the directory itself vanished across the replay");
		}
		session_close(&s);
	} else {
		CHECKF(false, "RO remount failed after the replay");
	}
out:
	cleanup_image(scratch);
	printf("test_g45_delete_abort_replay\n");
}


/* ---- 2. several thousand entries: splits, and a root that reparents --- */

/*
 * Measured on 2026-09-14 with these names (eleven characters), 4 KiB index
 * blocks and 1 KiB MFT records: the index leaves $INDEX_ROOT at entry 4, gains
 * a second level of index blocks (root -> node -> leaf) at entry 79, and a
 * third at entry 1459; 3000 entries end up four levels deep across 159 blocks.
 * So 3000 entries is comfortably past the point where a split has to promote a
 * median into an internal node rather than into the index root -- which is the
 * part of ntfs_ib_split() that a handful of entries never reaches. The
 * assertions below are ranges around those numbers, not the numbers: the exact
 * counts move with name length and index block size, the shape does not.
 */
static void test_multilevel_growth(void)
{
	struct session s;
	ntfs_inode_t *dir = NULL, *f = NULL;
	struct nameset *set;
	uint64_t dir_no = 0;
	const int n = grow_entries();
	int checkpoints[4], ncp = 0;
	int err;

	scratch_path("multilevel");
	/* 64 MiB holds ~3000 files comfortably; the heavy run needs more MFT. */
	if (n > GROW_ENTRIES) {
		if (make_image(scratch, 512) != 0) {
			fprintf(stderr, "SKIP test_multilevel_growth: mkntfs failed\n");
			return;
		}
	} else if (copy_base(scratch) != 0) {
		fprintf(stderr, "SKIP test_multilevel_growth: no base image\n");
		return;
	}

	set = nameset_new(n);
	if (!set) { unlink(scratch); return; }
	for (int i = 0; i < n; i++)
		snprintf(set->names[i], NAME_MAX_LEN, "file-%06d", i);
	nameset_seal(set);

	checkpoints[ncp++] = n / 20;
	checkpoints[ncp++] = n / 4;
	checkpoints[ncp++] = n / 2;
	checkpoints[ncp++] = n;

	err = session_open(&s, scratch);
	CHECKF(err == 0, "mount failed: %d", err);
	if (err) goto out;
	err = ntfs_mkdir(s.root, "big", 0040755, &dir);
	CHECKF(err == 0, "mkdir failed: %d", err);
	if (err) { session_close(&s); goto out; }
	dir_no = ntfs_inode_number(dir);

	for (int cp = 0; cp < ncp; cp++) {
		struct idx_shape sh;

		for (int i = set->nlive; i < checkpoints[cp]; i++) {
			err = ntfs_create(dir, set->names[i], 0100644, &f);
			if (err) {
				CHECKF(false, "create('%s') failed at entry %d: %d",
				       set->names[i], i, err);
				goto close;
			}
			ntfs_inode_put(f);
			set->live[i] = true;
			set->nlive++;
		}

		/* In cache first... */
		verify_lookup(dir, set, "growth/mounted");
		verify_readdir(dir, set, "growth/mounted");

		/* ...then on disk, which is the only view ntfsck and the next
		 * mount will ever see. */
		ntfs_inode_put(dir);
		dir = NULL;
		session_close(&s);
		fsck_ok(scratch, "growing a directory");

		err = read_shape(scratch, dir_no, &sh);
		CHECKF(err == 0, "read_shape at %d entries failed: %d", set->nlive, err);
		if (!err) {
			CHECK(sh.has_alloc);
			CHECK(sh.large_index);
			CHECKF(sh.height >= 2, "at %d entries the tree is still flat", set->nlive);
			if (cp == ncp - 1) {
				/* The whole point of the test: more than one
				 * level of index blocks below the root, so a
				 * split has to promote its median into an
				 * internal node, not into $INDEX_ROOT. */
				CHECKF(sh.height >= 3,
				       "%d entries produced a tree only %d level(s) deep; "
				       "ntfs_ib_split never promoted into an internal node",
				       set->nlive, sh.height);
				printf("  %d entries: %d levels, %d index blocks\n",
				       set->nlive, sh.height, sh.nblocks);
			}
		}

		err = session_open(&s, scratch);
		CHECKF(err == 0, "remount at %d entries failed: %d", set->nlive, err);
		if (err) goto out;
		err = ntfs_lookup(s.root, "big", &dir);
		CHECKF(err == 0, "the directory vanished across a remount: %d", err);
		if (err) { session_close(&s); goto out; }
		verify_lookup(dir, set, "growth/remounted");
		verify_readdir(dir, set, "growth/remounted");
	}

close:
	if (dir)
		ntfs_inode_put(dir);
	session_close(&s);
	fsck_ok(scratch, "a fully grown directory");
out:
	nameset_free(set);
	cleanup_image(scratch);
	printf("test_multilevel_growth\n");
}

/* ---- 3. deleting back to empty, in three orders ----------------------- */

/*
 * Deleting is where ntfs_index_rm_leaf(), ntfs_ih_takeout() and
 * ntfs_ir_leafify() run. The order matters: creation order always empties the
 * leftmost leaf, reverse order always the rightmost, and a shuffle empties them
 * from the middle outwards. Each drives a different branch of rm_leaf.
 */
static void delete_run(const char *tag, int order)
{
	struct session s;
	ntfs_inode_t *dir = NULL, *f = NULL;
	struct nameset *set;
	uint64_t dir_no = 0;
	const int n = DELETE_ENTRIES;
	int *del;
	int err;

	scratch_path(tag);
	if (copy_base(scratch) != 0) {
		fprintf(stderr, "SKIP delete_run(%s): no base image\n", tag);
		return;
	}
	set = nameset_new(n);
	del = calloc((size_t)n, sizeof(int));
	if (!set || !del) { nameset_free(set); free(del); unlink(scratch); return; }
	for (int i = 0; i < n; i++) {
		snprintf(set->names[i], NAME_MAX_LEN, "victim-%06d", i);
		del[i] = i;
	}
	nameset_seal(set);
	if (order == 1)
		for (int i = 0; i < n / 2; i++) {
			int t = del[i]; del[i] = del[n - 1 - i]; del[n - 1 - i] = t;
		}
	else if (order == 2)
		shuffle(del, n, 0x5eed1234u);

	err = session_open(&s, scratch);
	CHECKF(err == 0, "%s: mount failed: %d", tag, err);
	if (err) goto out;
	err = ntfs_mkdir(s.root, "doomed", 0040755, &dir);
	CHECKF(err == 0, "%s: mkdir failed: %d", tag, err);
	if (err) { session_close(&s); goto out; }
	dir_no = ntfs_inode_number(dir);

	for (int i = 0; i < n; i++) {
		err = ntfs_create(dir, set->names[i], 0100644, &f);
		if (err) {
			CHECKF(false, "%s: create('%s') failed: %d", tag, set->names[i], err);
			goto close;
		}
		ntfs_inode_put(f);
		set->live[i] = true;
		set->nlive++;
	}
	verify_readdir(dir, set, tag);

	for (int k = 0; k < n; k++) {
		int i = del[k];

		err = ntfs_unlink(dir, set->names[i]);
		if (err) {
			CHECKF(false, "%s: unlink('%s') failed after %d removals: %d",
			       tag, set->names[i], k, err);
			goto close;
		}
		set->live[i] = false;
		set->nlive--;

		/* Four sweeps across the run, not one per removal: the sweep is
		 * O(n log n) and the point is to catch the tree going wrong
		 * somewhere in the middle, not to bisect it. */
		if (((k + 1) % (n / 4)) == 0 && k + 1 < n) {
			verify_lookup(dir, set, tag);
			verify_readdir(dir, set, tag);
		}
	}

	CHECKF(set->nlive == 0, "%s: bookkeeping error", tag);
	verify_readdir(dir, set, tag);		/* must now be just . and .. */
	verify_lookup(dir, set, tag);		/* and nothing may still look up */

	ntfs_inode_put(dir);
	dir = NULL;
close:
	if (dir)
		ntfs_inode_put(dir);
	session_close(&s);
	fsck_ok(scratch, tag);

	{
		struct idx_shape sh;

		if (read_shape(scratch, dir_no, &sh) == 0) {
			/* Emptying the directory collapses the tree back into
			 * the resident index root (ntfs_ir_leafify clears
			 * LARGE_INDEX). The $INDEX_ALLOCATION attribute itself
			 * stays behind, empty: that is current behaviour, not
			 * an assertion that it is the only correct one. */
			CHECKF(!sh.large_index,
			       "%s: the index did not collapse back into $INDEX_ROOT", tag);
			CHECKF(sh.height == 1, "%s: an emptied directory is still %d deep",
			       tag, sh.height);
		}
	}

	/* The directory must still be usable afterwards, not just empty. */
	if (session_open(&s, scratch) == 0) {
		if (ntfs_lookup(s.root, "doomed", &dir) == 0) {
			ntfs_inode_t *again = NULL;

			verify_readdir(dir, set, tag);
			err = ntfs_create(dir, "after-the-purge", 0100644, &again);
			CHECKF(err == 0, "%s: could not create in the emptied directory: %d",
			       tag, err);
			if (!err)
				ntfs_inode_put(again);
			ntfs_inode_put(dir);
		} else {
			CHECKF(false, "%s: the emptied directory vanished", tag);
		}
		session_close(&s);
		fsck_ok(scratch, "reusing an emptied directory");
	}
out:
	nameset_free(set);
	free(del);
	cleanup_image(scratch);
}

static void test_delete_orders(void)
{
	delete_run("delete-creation-order", 0);
	delete_run("delete-reverse-order", 1);
	delete_run("delete-shuffled", 2);
	printf("test_delete_orders\n");
}

/* ---- 4. deleting out of the middle ------------------------------------ */

/*
 * Emptying a leaf that has live neighbours on both sides is the case that makes
 * a parent hand an entry down: ntfs_index_rm_leaf() finds a non-END entry in
 * the parent and calls ntfs_ih_takeout(), which deletes it there and re-adds it
 * lower down. Deleting from either end never reaches that branch, which is why
 * it gets its own test.
 */
static void test_delete_middle(void)
{
	struct session s;
	ntfs_inode_t *dir = NULL, *f = NULL;
	struct nameset *set;
	const int n = MIDDLE_ENTRIES;
	const int lo = n / 3, hi = (2 * n) / 3;
	int err;

	scratch_path("middle");
	if (copy_base(scratch) != 0) {
		fprintf(stderr, "SKIP test_delete_middle: no base image\n");
		return;
	}
	set = nameset_new(n);
	if (!set) { unlink(scratch); return; }
	for (int i = 0; i < n; i++)
		snprintf(set->names[i], NAME_MAX_LEN, "mid-%06d", i);
	nameset_seal(set);

	err = session_open(&s, scratch);
	CHECKF(err == 0, "mount failed: %d", err);
	if (err) goto out;
	err = ntfs_mkdir(s.root, "middle", 0040755, &dir);
	CHECKF(err == 0, "mkdir failed: %d", err);
	if (err) { session_close(&s); goto out; }

	for (int i = 0; i < n; i++) {
		err = ntfs_create(dir, set->names[i], 0100644, &f);
		if (err) {
			CHECKF(false, "create('%s') failed: %d", set->names[i], err);
			goto close;
		}
		ntfs_inode_put(f);
		set->live[i] = true;
		set->nlive++;
	}

	/* The names sort in the same order as their numbers, so [lo, hi) is a
	 * contiguous stretch of the key space: whole leaves empty while their
	 * neighbours stay populated. */
	for (int i = lo; i < hi; i++) {
		err = ntfs_unlink(dir, set->names[i]);
		if (err) {
			CHECKF(false, "unlink('%s') failed: %d", set->names[i], err);
			goto close;
		}
		set->live[i] = false;
		set->nlive--;
	}
	verify_lookup(dir, set, "middle/mounted");
	verify_readdir(dir, set, "middle/mounted");

	ntfs_inode_put(dir);
	dir = NULL;
	session_close(&s);
	fsck_ok(scratch, "deleting the middle third");

	/* Put the middle back. Re-inserting into the gap the removals left is
	 * how an index that "worked" but left a stale key in a parent gives
	 * itself away. */
	err = session_open(&s, scratch);
	CHECKF(err == 0, "remount failed: %d", err);
	if (err) goto out;
	err = ntfs_lookup(s.root, "middle", &dir);
	CHECKF(err == 0, "the directory vanished: %d", err);
	if (err) { session_close(&s); goto out; }
	verify_lookup(dir, set, "middle/remounted");
	verify_readdir(dir, set, "middle/remounted");

	for (int i = lo; i < hi; i++) {
		err = ntfs_create(dir, set->names[i], 0100644, &f);
		if (err) {
			CHECKF(false, "re-create('%s') failed: %d", set->names[i], err);
			goto close;
		}
		ntfs_inode_put(f);
		set->live[i] = true;
		set->nlive++;
	}
	verify_lookup(dir, set, "middle/refilled");
	verify_readdir(dir, set, "middle/refilled");

	ntfs_inode_put(dir);
	dir = NULL;
close:
	if (dir)
		ntfs_inode_put(dir);
	session_close(&s);
	fsck_ok(scratch, "refilling the middle third");
out:
	nameset_free(set);
	cleanup_image(scratch);
	printf("test_delete_middle\n");
}

/* ---- 5. key shapes: adjacent and far apart ---------------------------- */

/*
 * ntfs_ie_get_median() picks the split point by position, but which keys end up
 * on each side, and how long the promoted key is, is decided by collation. Two
 * shapes are worth separating:
 *
 *   adjacent  one long shared prefix, so every key is close to every other and
 *             the promoted median is a long key -- the expensive case for
 *             ntfs_ir_insert_median(), which has to fit it into the index root.
 *   spread    keys scattered across the collation order, so inserts land in
 *             every leaf rather than marching rightwards.
 *
 * Crossed with three insertion orders, because ascending insertion only ever
 * splits the rightmost node while a shuffle splits everywhere.
 */
static void collate_run(const char *tag, bool adjacent, int order)
{
	static const char alphabet[] = "0123456789abcdefghijklmnopqrstuvwxyz";
	struct session s;
	ntfs_inode_t *dir = NULL, *f = NULL;
	struct nameset *set;
	const int n = COLLATE_ENTRIES;
	int *ins;
	int err;

	scratch_path(tag);
	if (copy_base(scratch) != 0) {
		fprintf(stderr, "SKIP collate_run(%s): no base image\n", tag);
		return;
	}
	set = nameset_new(n);
	ins = calloc((size_t)n, sizeof(int));
	if (!set || !ins) { nameset_free(set); free(ins); unlink(scratch); return; }

	for (int i = 0; i < n; i++) {
		if (adjacent)
			/* 26 shared characters, then four that differ. NTFS
			 * collates on the upcased UTF-16 name, so keep the
			 * whole family one case: two names that differ only in
			 * case would collide, not sort. */
			snprintf(set->names[i], NAME_MAX_LEN,
				 "aaaaaaaaaaaaaaaaaaaaaaaaaa%04d", i);
		else
			/* First character sweeps the whole alphabet, so
			 * consecutive inserts land in different leaves. */
			snprintf(set->names[i], NAME_MAX_LEN, "%c%c-%04d",
				 alphabet[i % 36], alphabet[(i / 36) % 36], i);
		ins[i] = i;
	}
	nameset_seal(set);
	if (order == 1)
		for (int i = 0; i < n / 2; i++) {
			int t = ins[i]; ins[i] = ins[n - 1 - i]; ins[n - 1 - i] = t;
		}
	else if (order == 2)
		shuffle(ins, n, 0xc0ffee01u);

	err = session_open(&s, scratch);
	CHECKF(err == 0, "%s: mount failed: %d", tag, err);
	if (err) goto out;
	err = ntfs_mkdir(s.root, "keys", 0040755, &dir);
	CHECKF(err == 0, "%s: mkdir failed: %d", tag, err);
	if (err) { session_close(&s); goto out; }

	for (int k = 0; k < n; k++) {
		int i = ins[k];

		err = ntfs_create(dir, set->names[i], 0100644, &f);
		if (err) {
			CHECKF(false, "%s: create('%s') failed: %d", tag, set->names[i], err);
			goto close;
		}
		ntfs_inode_put(f);
		set->live[i] = true;
		set->nlive++;
	}
	verify_lookup(dir, set, tag);
	verify_readdir(dir, set, tag);

	/* Take half of them out again, in the same order they went in, so the
	 * removals are as scattered (or as clustered) as the inserts were. */
	for (int k = 0; k < n; k += 2) {
		int i = ins[k];

		err = ntfs_unlink(dir, set->names[i]);
		if (err) {
			CHECKF(false, "%s: unlink('%s') failed: %d", tag, set->names[i], err);
			goto close;
		}
		set->live[i] = false;
		set->nlive--;
	}
	verify_lookup(dir, set, tag);
	verify_readdir(dir, set, tag);

	ntfs_inode_put(dir);
	dir = NULL;
	session_close(&s);
	fsck_ok(scratch, tag);

	if (session_open(&s, scratch) == 0) {
		if (ntfs_lookup(s.root, "keys", &dir) == 0) {
			verify_lookup(dir, set, tag);
			verify_readdir(dir, set, tag);
			ntfs_inode_put(dir);
			dir = NULL;
		} else {
			CHECKF(false, "%s: the directory vanished", tag);
		}
	}
close:
	if (dir)
		ntfs_inode_put(dir);
	session_close(&s);
out:
	nameset_free(set);
	free(ins);
	cleanup_image(scratch);
}

static void test_collation_shapes(void)
{
	collate_run("adjacent-ascending", true, 0);
	collate_run("adjacent-descending", true, 1);
	collate_run("adjacent-shuffled", true, 2);
	collate_run("spread-ascending", false, 0);
	collate_run("spread-shuffled", false, 2);
	printf("test_collation_shapes\n");
}

/* ---------------------------------------------------------------------- */

/* ---- 6. a listing of a directory that is out of order ----------------- */

#define ORDER_ENTRIES	1500
#define ORDER_PART	130	/* entries that the caller takes at a time */

/*
 * Turn round the entries of every leaf that has our names in it. They are all
 * of the same length, so each keeps its place in the block.
 */
static int turn_leaves_round(const char *path)
{
	uint8_t blk[4096], entry[256];
	int fd = open(path, O_RDWR), turned = 0;
	off_t at = 0;

	if (fd < 0)
		return -1;
	for (; pread(fd, blk, sizeof(blk), at) == (ssize_t)sizeof(blk); at += sizeof(blk)) {
		uint8_t *ih = blk + 24, *first = ih + g32(ih);
		uint16_t uofs, len;
		int n = 0;

		if (memcmp(blk, "INDX", 4) || (ih[12] & 1) || unfixup(blk, sizeof(blk), 512))
			continue;
		len = g16(first + 8);
		while (len && len <= sizeof(entry) && !(g16(first + n * len + 12) & 2) &&
		       g16(first + n * len + 8) == len)
			n++;
		/* An 'o' where the name is: 16 bytes of entry, 66 of $FILE_NAME. */
		if (n < 2 || first[16 + 66] != 'o' || !(g16(first + n * len + 12) & 2))
			continue;
		for (int i = 0; i < n / 2; i++) {
			memcpy(entry, first + i * len, len);
			memcpy(first + i * len, first + (n - 1 - i) * len, len);
			memcpy(first + (n - 1 - i) * len, entry, len);
		}
		uofs = g16(blk + 4);
		for (int i = 1; i <= 8; i++) {
			memcpy(blk + uofs + i * 2, blk + i * 512 - 2, 2);
			memcpy(blk + i * 512 - 2, blk + uofs, 2);
		}
		if (pwrite(fd, blk, sizeof(blk), at) != (ssize_t)sizeof(blk))
			break;
		turned++;
	}
	close(fd);
	return turned;
}

struct rd_part {
	struct rd_ctx c;	/* must be first */
	int left;		/* that this call still takes */
};

static int rd_part_cb(const struct ntfs_dirent *ent, void *vctx)
{
	struct rd_part *p = vctx;

	return p->left-- > 0 ? rd_cb(ent, &p->c) : 1;
}

/*
 * ntfs_readdir() has the driver collect a batch of names, and then go on from
 * the first one that found no room. The driver looks that name up to get back to
 * its place, and here it is not where the lookup expects it. Without the way
 * round this, a listing ended after the first batch: 1,209 of 1,500 names were
 * missing.
 */
static void test_names_out_of_order(void)
{
	struct session s;
	ntfs_inode_t *dir = NULL;
	struct nameset *set = nameset_new(ORDER_ENTRIES);
	struct rd_part p = { .c.set = set };
	uint64_t cookie = 0;
	bool eof = false;
	int err, turned = 0, seen = 0;

	scratch_path("order");
	if (!set || copy_base(scratch) != 0) {
		fprintf(stderr, "SKIP test_names_out_of_order: no base image\n");
		nameset_free(set);
		return;
	}
	for (int i = 0; i < set->n; i++)
		snprintf(set->names[i], NAME_MAX_LEN, "one of many names %04d", i);
	nameset_seal(set);

	err = session_open(&s, scratch);
	CHECKF(err == 0, "order: mount failed: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_mkdir(s.root, "names", 0040755, &dir) == 0);
	for (int i = 0; dir && i < set->n; i++) {
		set->live[i] = ntfs_create(dir, set->names[i], 0100644, NULL) == 0;
		set->nlive += set->live[i];
	}
	CHECK(set->nlive == set->n);
	if (dir)
		ntfs_inode_put(dir);
	session_close(&s);

	turned = turn_leaves_round(scratch);
	CHECKF(turned > 10, "order: only %d blocks turned round", turned);
	dir = NULL;
	err = session_open(&s, scratch);
	CHECKF(err == 0, "order: second mount failed: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_lookup(s.root, "names", &dir) == 0);
	if (dir) {
		verify_readdir(dir, set, "order");

		/* The same in parts, as the extension asks for them. */
		memset(set->seen, 0, (size_t)set->n);
		while (!eof) {
			p.left = ORDER_PART;
			err = ntfs_readdir(dir, &cookie, false, rd_part_cb, &p, &eof);
			CHECKF(err == 0, "order: readdir returned %d", err);
			if (err || (!eof && p.left >= 0))
				break;
		}
		for (int i = 0; i < set->n; i++)
			seen += set->seen[i];
		CHECKF(eof && seen == set->nlive && !p.c.extra && !p.c.dupes,
		       "order: in parts, readdir saw %d of %d names, %d twice",
		       seen, set->nlive, p.c.dupes);
		ntfs_inode_put(dir);
	}
	session_close(&s);
out:
	nameset_free(set);
	cleanup_image(scratch);
	printf("test_names_out_of_order (%d blocks turned round)\n", turned);
}

/* ---- 7. a listing of a directory that has names twice ----------------- */

/*
 * Give the names of the second half the numbers of the first half, wherever an
 * index block has them. They are all of the same length.
 */
static int double_names(const char *path)
{
	uint8_t blk[4096];
	int fd = open(path, O_RDWR), doubled = 0;
	off_t at = 0;

	if (fd < 0)
		return -1;
	for (; pread(fd, blk, sizeof(blk), at) == (ssize_t)sizeof(blk); at += sizeof(blk)) {
		uint8_t *ie = blk + 24 + g32(blk + 24), *end = blk + 24 + g32(blk + 28);
		uint16_t uofs;
		int here = 0;

		if (memcmp(blk, "INDX", 4) || unfixup(blk, sizeof(blk), 512))
			continue;
		for (; ie + 16 < end && !(g16(ie + 12) & 2) && g16(ie + 8); ie += g16(ie + 8)) {
			/* 16 bytes of entry, 66 of $FILE_NAME, then the name. */
			uint8_t *digits = ie + 16 + 66 + 2 * strlen("one of many names ");
			int nr = 0;

			if (ie[16 + 66] != 'o' || ie[16 + 64] != strlen("one of many names 0000"))
				continue;
			for (int i = 0; i < 4; i++)
				nr = nr * 10 + digits[2 * i] - '0';
			if (nr < ORDER_ENTRIES / 2)
				continue;
			nr -= ORDER_ENTRIES / 2;
			for (int i = 3; i >= 0; i--, nr /= 10)
				digits[2 * i] = '0' + nr % 10;
			here++;
		}
		if (!here)
			continue;
		uofs = g16(blk + 4);
		for (int i = 1; i <= 8; i++) {
			memcpy(blk + uofs + i * 2, blk + i * 512 - 2, 2);
			memcpy(blk + i * 512 - 2, blk + uofs, 2);
		}
		if (pwrite(fd, blk, sizeof(blk), at) != (ssize_t)sizeof(blk))
			break;
		doubled += here;
	}
	close(fd);
	return doubled;
}

struct rd_count {
	struct nameset *set;
	int left;		/* that this call still takes */
	int total;
	int times[ORDER_ENTRIES / 2];	/* a name of either half */
};

static int rd_count_cb(const struct ntfs_dirent *ent, void *vctx)
{
	struct rd_count *c = vctx;
	char name[NAME_MAX_LEN];
	int idx;

	if (c->left-- <= 0 || c->total > 4 * ORDER_ENTRIES)
		return 1;
	c->total++;
	snprintf(name, sizeof(name), "%.*s", (int)ent->name_len, ent->name);
	idx = nameset_find(c->set, name);
	if (idx >= 0)
		c->times[idx % (ORDER_ENTRIES / 2)]++;
	return 0;
}

/*
 * The other way the lookup can go wrong: the name is there, but a second time in
 * another place. A listing that went on from there showed the names in between
 * again and again, for as long as the caller took them.
 */
static void test_names_twice(void)
{
	struct session s;
	ntfs_inode_t *dir = NULL;
	struct nameset *set = nameset_new(ORDER_ENTRIES);
	int err, doubled = 0;

	scratch_path("twice");
	if (!set || copy_base(scratch) != 0) {
		fprintf(stderr, "SKIP test_names_twice: no base image\n");
		nameset_free(set);
		return;
	}
	for (int i = 0; i < set->n; i++)
		snprintf(set->names[i], NAME_MAX_LEN, "one of many names %04d", i);
	nameset_seal(set);

	err = session_open(&s, scratch);
	CHECKF(err == 0, "twice: mount failed: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_mkdir(s.root, "names", 0040755, &dir) == 0);
	for (int i = 0; dir && i < set->n; i++)
		set->nlive += ntfs_create(dir, set->names[i], 0100644, NULL) == 0;
	CHECK(set->nlive == set->n);
	if (dir)
		ntfs_inode_put(dir);
	session_close(&s);

	doubled = double_names(scratch);
	CHECKF(doubled > ORDER_ENTRIES / 3, "twice: only %d names changed", doubled);
	dir = NULL;
	err = session_open(&s, scratch);
	CHECKF(err == 0, "twice: second mount failed: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_lookup(s.root, "names", &dir) == 0);
	/* All of them at once, and in parts, as the extension asks for them. */
	for (int part = 0; dir && part < 2; part++) {
		struct rd_count c = { .set = set };
		uint64_t cookie = 0;
		bool eof = false;
		int wrong = 0;

		while (!eof) {
			c.left = part ? 3 * ORDER_PART : INT_MAX;
			err = ntfs_readdir(dir, &cookie, false, rd_count_cb, &c, &eof);
			CHECKF(err == 0, "twice: readdir returned %d", err);
			if (err || c.total > 4 * ORDER_ENTRIES)
				break;
		}
		for (int i = 0; i < ORDER_ENTRIES / 2; i++)
			wrong += c.times[i] != 2;
		CHECKF(eof && c.total == 2 + ORDER_ENTRIES && !wrong,
		       "twice%s: readdir returned %d entries of %d%s, %d names not two times",
		       part ? ", in parts" : "", c.total, 2 + ORDER_ENTRIES,
		       eof ? "" : " and did not end", wrong);
	}
	if (dir)
		ntfs_inode_put(dir);
	session_close(&s);
out:
	nameset_free(set);
	cleanup_image(scratch);
	printf("test_names_twice (%d names changed)\n", doubled);
}


int main(void)
{
	const char *mk = tool_path("NTFS_MKNTFS", "tools/.local/sbin/mkntfs");

	if (!have_tool(mk)) {
		fprintf(stderr, "SKIP test_bigdir: no mkntfs at %s "
			"(build it with tools/build-ntfsprogs.sh)\n", mk);
		return 0;
	}
	if (!fsck_available())
		fprintf(stderr, "WARNING test_bigdir: no ntfsck at %s -- the "
			"structural checks, which are the valuable half of this "
			"file, will not run (tools/build-ntfsprogs-plus.sh)\n",
			tool_path("NTFS_NTFSCK", "tools/.local-plus/sbin/ntfsck"));

	ntfs_set_logger(log_counting_warns, NULL);

	snprintf(base_img, sizeof(base_img), "%s/ttntfs-bigdir-%d-base.img", scratch_dir(), (int)getpid());
	if (make_image(base_img, 64) != 0) {
		fprintf(stderr, "SKIP test_bigdir: mkntfs failed on %s\n", base_img);
		return 0;
	}
	if (!fsck_ok(base_img, "mkntfs")) {
		unlink(base_img);
		return 1;		/* nothing below means anything */
	}

	test_index_root_boundary();
	test_index_root_oversized_reparent();
	test_index_root_relocation_retry();
	test_index_root_grow_before_reparent();
	test_g45_delete_abort_replay();
	test_multilevel_growth();
	test_delete_orders();
	test_delete_middle();
	test_collation_shapes();
	test_names_out_of_order();
	test_names_twice();

	/* Round 312 pin (see log_counting_warns): no extent inode was
	 * destroyed with a leaked map reference, and no inode outlived
	 * its unmount, anywhere above. */
	CHECKF(extent_count_warns == 0,
	       "%d ntfs_destroy_extent_inode count WARN(s) in this run",
	       extent_count_warns);
	CHECKF(busy_inode_warns == 0,
	       "%d busy/still-referenced inode WARN(s) in this run",
	       busy_inode_warns);

	cleanup_image(base_img);
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
