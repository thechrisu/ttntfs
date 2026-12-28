// SPDX-License-Identifier: GPL-2.0
/*
 * test_alloc.c - the cluster allocator, ntfs_cluster_alloc() in
 * core/ntfs/lcnalloc.c.
 *
 * Linux 7.1's allocator, which this fork carries with the U15/U16/U17
 * fixes already ported (2026-11-26), has two defects that mainline
 * fixed in October 2026. Both are backported here
 * (docs/UPSTREAM-TRIAGE-0.5.0.md, U13 and U14):
 *
 *   18d4d2a3ce75, "ntfs: restart the zone search when the allocation hint
 *   fails". When the clusters at the caller's hint do not satisfy a request,
 *   the search moves to the zone position but keeps its pass, its zone end and
 *   its has_guess state. It then tries the single cluster at the zone
 *   position, skips the rest of the bitmap page when that cluster is in use,
 *   shrinks the MFT zone to nothing and fails with -ENOSPC while clusters are
 *   free. A hint at or past the end of the volume is enough to get there, and
 *   an attribute whose last run ends on the last cluster hands exactly that
 *   hint to its next extension.
 *
 *   b05a67615b98, "ntfs: do not give a contiguous cluster allocation a second
 *   run". A contiguous request whose run reaches the end of a bitmap page or
 *   of a zone carries on wherever the scan goes next (the zone position,
 *   pass 2, a shrunk MFT zone), and the first free cluster there starts a
 *   second run. A caller that asked for contiguous clusters uses the first run
 *   alone.
 *
 * The first is visible through the ABI, and test_names_wall finds it the way
 * it was found: by filling a small root folder with names. The second is not
 * visible in this port. Its contiguous callers are ntfs_attr_map_cluster(),
 * whose callers here zero or write every run it maps, and the compressed
 * writer, which a short run broke as badly as a second one until U18
 * (finding 30) made it write every run it is given. So
 * test_alloc_cases calls the allocator itself, on a $Bitmap crafted on the
 * image before the mount, with a case for each way of reaching each defect.
 * test_fallocate_hole_zeroes keeps upstream's symptom as a guard.
 *
 * A third fix, from August 2026, is backported as well (U15):
 *
 *   19cac7902a8a, "ntfs: bound the free-cluster bitmap scan to the volume".
 *   The allocator bounded its scan by $Bitmap's size rather than the volume's,
 *   and the run-list decoder accepted an LCN past the end of the volume.
 *   test_run_past_volume_end and test_bitmap_longer_than_volume reach each
 *   half of it through a crafted image.
 *
 * Two more from that month follow (U16, U17), both in error paths that free
 * clusters. be9e89ccb8e5 is reached by test_free_with_unreadable_bitmap, with
 * $Bitmap made unreadable. 5f2a22b36fe3 has no test: U17 says why its path
 * cannot be reached on demand.
 *
 * Every case ends with ntfsck -n on the image, except the crafted images of
 * section 5, which are corrupt by construction.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/mman.h>

/*
 * White-box: the allocator is called directly, so this file sees the driver's
 * own headers. core/ntfs/inode.h declares an internal struct ntfs_attr and
 * ntfs_getattr()/ntfs_setattr(), which ntfscore.h also names; rename the
 * internal ones, as core/vfs/api.c does.
 */
#define ntfs_attr ntfs_attr_internal
#define ntfs_getattr ntfs_getattr_internal
#define ntfs_setattr ntfs_setattr_internal
#include "ntfs.h"
#include "lcnalloc.h"
#undef ntfs_attr
#undef ntfs_getattr
#undef ntfs_setattr
#include "glue.h"		/* struct ntfs_volume_handle, and ntfscore.h */
#include "ntfsport/bdev.h"

/* Root-moved split-abort counter (round 94, G40a; defined in
 * journal.c, declared in vfs.h): incremented when stage_index_split
 * refuses a split because the $INDEX_ROOT moved mid-transaction and
 * the relocation could not be staged. */
extern unsigned long ntfs_test_split_aborts_root_moved;

/* IA-segment-moved split-abort counter (round 95, G40b; defined in
 * journal.c, declared in vfs.h): incremented when stage_index_split
 * refuses a split because the $INDEX_ALLOCATION's last segment
 * moved mid-transaction (append/shrink) and the segment change
 * could not be staged. */
extern unsigned long ntfs_test_split_aborts_ia_segment;

/* IA-bitmap-nonresident split-abort counter (round 96, G40c;
 * defined in journal.c, declared in vfs.h): incremented when
 * stage_index_split refuses a split because the $INDEX_ALLOCATION
 * $BITMAP ($I30) went non-resident mid-transaction and the bitmap
 * bits could not be staged. */
extern unsigned long ntfs_test_split_aborts_ia_bitmap;

/* $MFT-list-form-change split-abort counter (round 184, F27;
 * defined in journal.c, declared in vfs.h): incremented in
 * stage_mft_attr_list when $MFT's $ATTRIBUTE_LIST went resident
 * -> non-resident mid-transaction and the form change could not
 * be staged. */
extern unsigned long ntfs_test_split_aborts_list_form;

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

/* ---- images ---------------------------------------------------------- */

/* Scratch images go under $TMPDIR when set: /tmp is a 512 MiB tmpfs on
 * some machines. */
static const char *scratch_dir(void)
{
	const char *t = getenv("TMPDIR");
	return t && *t ? t : "/tmp";
}

static char img[1024];

static const char *tool(const char *envvar, const char *fallback)
{
	const char *v = getenv(envvar);
	return v && *v ? v : fallback;
}

/* A fresh mkntfs volume of @mb megabytes, made the way test_faults.c makes them. */
static int make_image(const char *tag, unsigned mb)
{
	char cmd[2048];

	snprintf(img, sizeof(img), "%s/ttntfs-alloc-%d-%s.img", scratch_dir(),
		 (int)getpid(), tag);
	snprintf(cmd, sizeof(cmd),
		 "dd if=/dev/zero of='%s' bs=1M count=%u >/dev/null 2>&1 && "
		 "'%s' -Q -F -L ALLOC '%s' >/dev/null 2>&1",
		 img, mb, tool("NTFS_MKNTFS", "tools/.local/sbin/mkntfs"), img);
	if (system(cmd) != 0) {
		fprintf(stderr, "SKIP %s: could not build an image (mkntfs missing?)\n", tag);
		img[0] = 0;
		return -1;
	}
	return 0;
}

/* ntfsck -n, exit 0 required. Never without -n: it would repair the image. */
static void check_image(const char *tag)
{
	char cmd[2048], out[1024];
	int rc;

	snprintf(out, sizeof(out), "%s/ttntfs-alloc-%d-fsck.txt", scratch_dir(),
		 (int)getpid());
	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' >'%s' 2>&1",
		 tool("NTFS_NTFSCK", "tools/.local-plus/sbin/ntfsck"), img, out);
	rc = system(cmd);
	checks++;
	if (rc != 0) {
		char line[512];
		FILE *f = fopen(out, "r");

		failures++;
		fprintf(stderr, "FAIL %s: ntfsck -n exited %d\n", tag, rc);
		if (f) {
			while (fgets(line, sizeof(line), f))
				fprintf(stderr, "    | %s", line);
			fclose(f);
		}
	}
	unlink(out);
}

static void drop_image(void)
{
	if (img[0])
		unlink(img);
	img[0] = 0;
}

static const struct ntfs_mount_options RW_OPTS = {
	.flags = 0, .uid = 0, .gid = 0, .fmask = 022, .dmask = 022
};

static int mount_rw(struct ntfs_bdev **dev, ntfs_volume_t **vol)
{
	int err;

	*dev = ntfs_bdev_open_path(img, false);
	if (!*dev)
		return -ENOENT;
	err = ntfs_mount(*dev, &RW_OPTS, vol);
	if (err)
		ntfs_bdev_close(*dev);
	return err;
}

static void umount_vol(struct ntfs_bdev *dev, ntfs_volume_t *vol)
{
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
}

/* ---- the image, read and written raw while it is unmounted ------------ */

static struct {
	uint32_t cluster_size;
	uint32_t rec_size;	/* MFT record size */
	uint64_t nr_clusters;
	uint64_t mft_lcn;
	uint64_t off;		/* byte offset of $Bitmap's data on the image */
	size_t len;		/* its data size */
} bmp;

static uint64_t le_at(const uint8_t *p, int n)
{
	uint64_t v = 0;

	while (n--)
		v = v << 8 | p[n];
	return v;
}

static void put_le(uint8_t *p, uint64_t v, int n)
{
	while (n--) {
		*p++ = (uint8_t)v;
		v >>= 8;
	}
}

static int image_io(void *buf, size_t len, uint64_t at, bool write)
{
	int fd = open(img, write ? O_RDWR : O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = write ? pwrite(fd, buf, len, (off_t)at) : pread(fd, buf, len, (off_t)at);
	close(fd);
	return n == (ssize_t)len ? 0 : -1;
}

/* Boot sector geometry. */
static int read_boot(void)
{
	uint8_t bs[512];
	int8_t cpr;

	if (image_io(bs, sizeof(bs), 0, false))
		return -1;
	bmp.cluster_size = (uint32_t)le_at(bs + 0x0b, 2) * bs[0x0d];
	bmp.nr_clusters = le_at(bs + 0x28, 8) * le_at(bs + 0x0b, 2) / bmp.cluster_size;
	bmp.mft_lcn = le_at(bs + 0x30, 8);
	cpr = (int8_t)bs[0x40];
	bmp.rec_size = cpr > 0 ? (uint32_t)cpr * bmp.cluster_size : 1u << -cpr;
	return bmp.rec_size > 4096 ? -1 : 0;
}

/* The offset of the unnamed attribute of @type in a fixed-up record, or 0. */
static uint32_t find_attr(const uint8_t *rec, uint32_t type)
{
	uint32_t off, len;

	for (off = (uint32_t)le_at(rec + 0x14, 2); off + 0x18 <= bmp.rec_size; off += len) {
		uint32_t t = (uint32_t)le_at(rec + off, 4);

		len = (uint32_t)le_at(rec + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > bmp.rec_size)
			break;
		if (t == type && !rec[off + 9])
			return off;
	}
	return 0;
}

/*
 * The LCN behind @vcn in the mapping pairs at @mp, or -1. Signed deltas, as
 * NTFS writes them; holes have no LCN bytes.
 */
static int64_t map_vcn(const uint8_t *mp, const uint8_t *end, uint64_t vcn)
{
	uint64_t at = 0;
	int64_t lcn = 0;

	while (mp < end && *mp) {
		int nl = *mp & 15, no = *mp >> 4;
		uint64_t len;

		if (!nl || nl > 8 || no > 8 || mp + 1 + nl + no > end)
			return -1;
		len = le_at(mp + 1, nl);
		if (no) {
			int64_t d = (int64_t)le_at(mp + 1 + nl, no);

			if (no < 8 && mp[nl + no] & 0x80)
				d -= (int64_t)1 << (8 * no);
			lcn += d;
		}
		if (vcn < at + len)
			return no ? lcn + (int64_t)(vcn - at) : -1;
		at += len;
		mp += 1 + nl + no;
	}
	return -1;
}

static void undo_fixups(uint8_t *rec)
{
	uint32_t usa = (uint32_t)le_at(rec + 4, 2), n = (uint32_t)le_at(rec + 6, 2);

	for (uint32_t i = 1; i < n && i * 512 <= bmp.rec_size; i++)
		memcpy(rec + i * 512 - 2, rec + usa + 2 * i, 2);
}

/*
 * MFT record @no with its update sequence fixups undone. Returns the byte
 * offset it was read from, which write_record() takes, or -1. The record is
 * found through $MFT's own run list in record 0.
 */
static int64_t read_record(uint64_t no, uint8_t *rec)
{
	uint64_t byte = no * bmp.rec_size;
	uint32_t a;
	int64_t lcn, at;

	if (image_io(rec, bmp.rec_size, bmp.mft_lcn * bmp.cluster_size, false) ||
	    memcmp(rec, "FILE", 4))
		return -1;
	undo_fixups(rec);
	a = find_attr(rec, 0x80);
	if (!a || !rec[a + 8])
		return -1;
	lcn = map_vcn(rec + a + le_at(rec + a + 0x20, 2), rec + a + le_at(rec + a + 4, 4),
		      byte / bmp.cluster_size);
	if (lcn < 0)
		return -1;
	at = lcn * (int64_t)bmp.cluster_size + (int64_t)(byte % bmp.cluster_size);
	if (image_io(rec, bmp.rec_size, (uint64_t)at, false) || memcmp(rec, "FILE", 4))
		return -1;
	undo_fixups(rec);
	return at;
}

/* Redo the fixups of a record read by read_record() and write it back. */
static int write_record(int64_t at, uint8_t *rec)
{
	uint32_t usa = (uint32_t)le_at(rec + 4, 2), n = (uint32_t)le_at(rec + 6, 2);

	for (uint32_t i = 1; i < n && i * 512 <= bmp.rec_size; i++) {
		memcpy(rec + usa + 2 * i, rec + i * 512 - 2, 2);
		memcpy(rec + i * 512 - 2, rec + usa, 2);
	}
	return image_io(rec, bmp.rec_size, (uint64_t)at, true);
}

/*
 * Find $Bitmap's data: MFT record 6, its unnamed $DATA. The volumes here are
 * small enough that it is one run; anything else is reported rather than
 * guessed at.
 */
static int locate_bitmap(void)
{
	uint8_t rec[4096];
	const uint8_t *mp;
	uint64_t len;
	uint32_t a;
	int nl, no;

	if (read_boot() || read_record(6, rec) < 0)
		return -1;
	a = find_attr(rec, 0x80);
	if (!a || !rec[a + 8])
		return -1;
	mp = rec + a + le_at(rec + a + 0x20, 2);
	nl = mp[0] & 15;
	no = mp[0] >> 4;
	len = le_at(mp + 1, nl);
	bmp.off = le_at(mp + 1 + nl, no) * bmp.cluster_size;
	bmp.len = (size_t)le_at(rec + a + 0x30, 8);
	if (mp[1 + nl + no] || len * bmp.cluster_size < bmp.len)
		return -1;
	return 0;
}

static int bitmap_io(uint8_t *buf, bool write)
{
	return image_io(buf, bmp.len, bmp.off, write);
}

static bool bit_set(const uint8_t *b, uint64_t lcn)
{
	return b[lcn >> 3] >> (lcn & 7) & 1;
}

static void mark_used(uint8_t *b, uint64_t from, uint64_t to)
{
	for (uint64_t i = from; i < to; i++)
		b[i >> 3] |= (uint8_t)(1u << (i & 7));
}

/*
 * Clear [from, to) in @b, but only where mkntfs left it free: a case must never
 * hand out a cluster that holds a system file. If the fixture's layout moves,
 * say so instead.
 */
static bool mark_free(uint8_t *b, const uint8_t *orig, uint64_t from, uint64_t to)
{
	for (uint64_t i = from; i < to; i++) {
		if (bit_set(orig, i)) {
			CHECK_MSG(false, "cluster %" PRIu64 " is in use on a fresh image: the "
				  "layout these cases assume has moved", i);
			return false;
		}
		b[i >> 3] &= (uint8_t)~(1u << (i & 7));
	}
	return true;
}

/* ====================================================================== */
/* 1. the defect as it was found: a full root folder, clusters still free */
/* ====================================================================== */

/*
 * 18d4d2a3ce75's -ENOSPC through the ABI. A 2 MB volume's root is filled with
 * empty 8-character names, which take MFT records and index blocks but no
 * data. The root's $INDEX_ALLOCATION grows a cluster at a time with the hint
 * "after my last run", and the fill comes to a point where that run ends on
 * the volume's last cluster.
 *
 * Measured on the pinned mkntfs, 511 clusters: 0.4.2 stopped after 846 names
 * with 70 clusters free, as EPERM because ntfs_enlarge_attribute() drops the
 * -ENOSPC (U10). With the fix, after 1076 names with one cluster free. The
 * errno is not this test's business; the clusters left free are.
 *
 * That one cluster is allowed, and it is always the same one: LCN 3, the gap
 * mkntfs leaves in front of $MFT, inside the MFT zone. The request that fails
 * there is $MFT's own extension (before U11, in finding 26, that failure
 * also set the volume read-only). Its hint lies past the MFT zone, so the
 * search skips that zone and never reaches LCN 3 (done_zones |= 1). That
 * happens with and without either fix.
 */
static void test_names_wall(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	struct ntfs_volume_info info;
	char name[32];
	int err = 0, i, created = 0;

	if (make_image("names", 2) != 0)
		return;
	err = mount_rw(&dev, &vol);
	CHECK(err == 0);
	if (err) {
		drop_image();
		return;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	for (i = 0; i < 20000; i++) {
		snprintf(name, sizeof(name), "e%05dxx", i);
		err = ntfs_create(root, name, 0100644, &f);
		if (err)
			break;
		ntfs_inode_put(f);
		created++;
	}
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	printf("  names: %d created, then %d (%s) with %" PRIu64 " of %" PRIu64
	       " clusters free\n", created, err, strerror(-err),
	       info.free_clusters, info.total_clusters);
	CHECK_MSG(err != 0, "20000 names fitted in a 2 MB volume");
	CHECK_MSG(info.free_clusters <= 1,
		  "the volume stopped taking names with %" PRIu64 " clusters free "
		  "(%d names, error %d): the allocator gave up on them",
		  info.free_clusters, created, err);
	ntfs_inode_put(root);
	umount_vol(dev, vol);
	check_image("names");
	drop_image();
	printf("test_names_wall\n");
}

/* ====================================================================== */
/* 2. the allocator itself, on a crafted $Bitmap                          */
/* ====================================================================== */

#define MAX_RUNS 8

struct outcome {
	int err;			/* 0, or what the request returned */
	int nruns;
	struct { s64 vcn, lcn, len; } run[MAX_RUNS];
	s64 free_seen;			/* free clusters when the request was made */
	s64 prime_lcn, prime_len;	/* where the priming allocation went */
	bool prime_held;		/* ...and it was still allocated during the request */
	bool bitmap_back;		/* $Bitmap after unmount == the crafted one */
};

/*
 * Mount with @crafted as the volume's $Bitmap. Optionally allocate @prime
 * clusters with no hint first, which moves the data zone position the way any
 * earlier write would; @prime_keep holds them until after the request. Then
 * make the request the way ntfs_attr_map_cluster() (contiguous) or
 * ntfs_non_resident_attr_expand() (not) makes it, record what came back, free
 * everything, unmount, and compare the bitmap on disk with @crafted: every
 * cluster handed out must have been given back.
 */
static void request(const uint8_t *crafted, s64 prime, bool prime_keep,
		    s64 count, s64 start_lcn, bool contig, struct outcome *o)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *h;
	struct runlist_element *rl, *pr = NULL;
	uint8_t *after = malloc(bmp.len);
	int err;

	memset(o, 0, sizeof(*o));
	o->err = -EINVAL;
	if (!after || bitmap_io((uint8_t *)crafted, true)) {
		free(after);
		return;
	}
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount over a crafted $Bitmap: %d", err);
	if (err) {
		free(after);
		return;
	}
	if (prime) {
		pr = ntfs_cluster_alloc(h->vol, 0, prime, -1, DATA_ZONE, false, false, false);
		CHECK_MSG(!IS_ERR(pr), "priming allocation of %lld: %ld", (long long)prime,
			  IS_ERR(pr) ? PTR_ERR(pr) : 0L);
		if (IS_ERR(pr)) {
			pr = NULL;
		} else {
			o->prime_lcn = pr->lcn;
			o->prime_len = pr->length;
			o->prime_held = prime_keep;
			if (!prime_keep) {
				CHECK(ntfs_cluster_free_from_rl(h->vol, pr) == 0);
				kvfree(pr);
				pr = NULL;
			}
		}
	}
	o->free_seen = atomic64_read(&h->vol->free_clusters);
	rl = ntfs_cluster_alloc(h->vol, 0, count, start_lcn, DATA_ZONE,
				false, contig, contig);
	if (IS_ERR(rl)) {
		o->err = (int)PTR_ERR(rl);
	} else {
		o->err = 0;
		for (struct runlist_element *r = rl; r->length; r++) {
			if (o->nruns < MAX_RUNS) {
				o->run[o->nruns].vcn = r->vcn;
				o->run[o->nruns].lcn = r->lcn;
				o->run[o->nruns].len = r->length;
			}
			o->nruns++;
		}
		CHECK(ntfs_cluster_free_from_rl(h->vol, rl) == 0);
		kvfree(rl);
	}
	if (pr) {
		CHECK(ntfs_cluster_free_from_rl(h->vol, pr) == 0);
		kvfree(pr);
	}
	umount_vol(dev, h);
	o->bitmap_back = bitmap_io(after, false) == 0 && !memcmp(after, crafted, bmp.len);
	free(after);
}

/*
 * What every successful request must satisfy, whatever the case: runs that
 * follow each other from VCN 0, inside the volume, on clusters that were free
 * and not held by a priming allocation; @count clusters exactly, or fewer for
 * a contiguous request, which may come back short and be asked again for the
 * rest.
 */
static void check_runs(const char *tag, const struct outcome *o, const uint8_t *crafted,
		       s64 count, bool contig)
{
	s64 vcn = 0;

	CHECK_MSG(o->nruns <= MAX_RUNS, "%s: %d runs", tag, o->nruns);
	for (int i = 0; i < o->nruns && i < MAX_RUNS; i++) {
		s64 lcn = o->run[i].lcn, len = o->run[i].len;

		printf("    %s: run %d: vcn %lld lcn %lld length %lld\n", tag, i,
		       (long long)o->run[i].vcn, (long long)lcn, (long long)len);
		CHECK_MSG(o->run[i].vcn == vcn, "%s: run %d starts at vcn %lld, not %lld",
			  tag, i, (long long)o->run[i].vcn, (long long)vcn);
		CHECK_MSG(lcn >= 0 && len > 0 && (u64)(lcn + len) <= bmp.nr_clusters,
			  "%s: run %d (lcn %lld, length %lld) is not inside the volume",
			  tag, i, (long long)lcn, (long long)len);
		for (s64 c = lcn; c >= 0 && c < lcn + len && (u64)c < bmp.nr_clusters; c++) {
			if (bit_set(crafted, (u64)c) || (o->prime_held &&
			    c >= o->prime_lcn && c < o->prime_lcn + o->prime_len)) {
				CHECK_MSG(false, "%s: cluster %lld was not free", tag, (long long)c);
				break;
			}
		}
		vcn += len;
	}
	if (contig)
		CHECK_MSG(vcn > 0 && vcn <= count, "%s: %lld of %lld clusters", tag,
			  (long long)vcn, (long long)count);
	else
		CHECK_MSG(vcn == count, "%s: %lld of %lld clusters", tag,
			  (long long)vcn, (long long)count);
	CHECK_MSG(o->bitmap_back, "%s: $Bitmap differs from the crafted one after the "
		  "request was freed and the volume unmounted", tag);
}

/*
 * Five requests, each on a fresh mount of an 8 MB volume (2047 clusters, MFT
 * zone [0, 259), data zone [259, 2047)), each over a $Bitmap that leaves free
 * only what the case needs. On the pinned mkntfs, clusters 259-360 (the root
 * folder's security descriptor, $Bitmap, $Secure, $UpCase) and 1023-1535
 * ($MFTMirr, $LogFile) are in use; 259 is also the zone position a fresh mount
 * starts from. Measured on 0.4.2's allocator, then with 18d4d2a3ce75 alone,
 * then with both:
 *
 *   A  contiguous, 20 clusters, hint 4 clusters before the end of the volume,
 *      zone position on free space: 2 runs / 1 / 1
 *   B  contiguous, 20 clusters, no hint, the data zone full but for its last
 *      4 clusters: 2 runs / 2 runs / 1
 *   C  not contiguous, 8 clusters, hint at the end of the volume, 100 clusters
 *      free in the middle: -ENOSPC / 8 / 8
 *   D  not contiguous, 8 clusters, hint far past the end of the bitmap, 50
 *      clusters free before the zone position: -ENOSPC / 8 / 8
 *   E  not contiguous, 8 clusters, no hint, 16 clusters free in eight
 *      2-cluster holes. Before the round-57 fix the request collected one
 *      run per bitmap page and failed -ENOSPC; with it, 8 clusters in
 *      4 runs.
 *   F  not contiguous, 1 cluster, hint 50 (in the MFT zone, in use), only
 *      LCN 3 (in the MFT zone) and [500, 520) (data1) free. Before the
 *      round-86 fix max_empty_bit_range() returned the longest run in the
 *      whole buffer (500), past the zone end, and the MFT zone's own free
 *      run was never tested; with it, LCN 3. The no-hint control returns
 *      500 on any tree (the MFT zone is skipped by design without a hint).
 *   G  not contiguous, 24 clusters, no hint, only [200, 204) (first
 *      released strip [129, 259)) and [400, 420) (data1) free. The data1
 *      pass takes [400, 420), the shrink re-scan takes [200, 204).
 *      Passes with and without the fix; it guards the fix against
 *      breaking the shrink path.
 *
 * A, C and D need 18d4d2a3ce75; B needs b05a67615b98; E needs the round-57
 * page-skip fix (docs/ALLOCATOR-PAGE-SKIP-DESIGN.md); F needs the round-86
 * zone-end bound (docs/G31-ZONE-END-SCAN-DESIGN.md).
 */
static void test_alloc_cases(void)
{
	const u64 NR = 2047, ZONE = 259;
	uint8_t *orig = NULL, *a = NULL;
	struct outcome o;

	if (make_image("cases", 8) != 0)
		return;
	if (locate_bitmap() != 0) {
		CHECK_MSG(false, "could not find $Bitmap on the image");
		goto out;
	}
	orig = malloc(bmp.len);
	a = malloc(bmp.len);
	if (!orig || !a || bitmap_io(orig, false) != 0) {
		CHECK_MSG(false, "could not read $Bitmap");
		goto out;
	}
	/* The MFT zone ends 1/8 of the volume past $MFT (ntfs_setup_allocators()). */
	CHECK_MSG(bmp.nr_clusters == NR && bmp.mft_lcn + (NR >> 3) == ZONE &&
		  bit_set(orig, ZONE),
		  "fixture layout moved: %" PRIu64 " clusters, $MFT at %" PRIu64
		  ", cluster %" PRIu64 " %s", bmp.nr_clusters, bmp.mft_lcn, ZONE,
		  bit_set(orig, ZONE) ? "used" : "free");
	if (bmp.nr_clusters != NR || bmp.mft_lcn + (NR >> 3) != ZONE)
		goto out;

	/*
	 * A. A contiguous request from a hint four clusters before the end of the
	 * volume: the run from the hint stops at the zone's end. 0.4.2 then went
	 * to the zone position, found it free, and started a second run there.
	 * The zone position is moved onto free space first, as any write would
	 * have moved it: a fresh mount's position, 259, is in use, and a cluster
	 * in use ends a contiguous run, so 0.4.2 stopped there correctly.
	 */
	memcpy(a, orig, bmp.len);
	mark_used(a, ZONE, NR);
	if (!mark_free(a, orig, 600, 700) || !mark_free(a, orig, NR - 4, NR))
		goto out;
	request(a, 1, false, 20, NR - 4, true, &o);
	CHECK_MSG(o.prime_lcn == 600, "A: the priming allocation went to %lld, not 600",
		  (long long)o.prime_lcn);
	CHECK_MSG(o.err == 0, "A: %d", o.err);
	if (!o.err) {
		check_runs("A", &o, a, 20, true);
		CHECK_MSG(o.nruns == 1, "A: a contiguous request came back as %d runs "
			  "(18d4d2a3ce75)", o.nruns);
	}

	/*
	 * B. The same request with no hint: its run is the longest free stretch
	 * in the data zone, the last four clusters, and stops at the zone's end.
	 * 0.4.2 then searched the other zones, shrank the MFT zone and took the
	 * first free cluster at its new end, 129, for a second run.
	 */
	memcpy(a, orig, bmp.len);
	mark_used(a, ZONE, NR);
	if (!mark_free(a, orig, NR - 4, NR))
		goto out;
	request(a, 0, false, 20, -1, true, &o);
	CHECK_MSG(o.err == 0, "B: %d", o.err);
	if (!o.err) {
		check_runs("B", &o, a, 20, true);
		CHECK_MSG(o.nruns == 1, "B: a contiguous request came back as %d runs "
			  "(b05a67615b98)", o.nruns);
	}

	/*
	 * C. The false -ENOSPC. The hint is the end of the volume, as for an
	 * attribute whose last run ends on the last cluster; 100 clusters are free
	 * in the middle and nothing else is. 0.4.2 tried the one cluster at the
	 * zone position, skipped the rest of the page because it was in use, and
	 * shrank the MFT zone to nothing looking elsewhere.
	 */
	memcpy(a, orig, bmp.len);
	mark_used(a, 0, NR);
	if (!mark_free(a, orig, 700, 800))
		goto out;
	request(a, 0, false, 8, NR, false, &o);
	CHECK_MSG(o.err == 0, "C: failed with %d while %lld clusters were free "
		  "(18d4d2a3ce75)", o.err, (long long)o.free_seen);
	if (!o.err)
		check_runs("C", &o, a, 8, false);

	/*
	 * D. A hint past the end of the bitmap, as ntfs_attr_map_cluster()
	 * extrapolates for a write far into a sparse file. The search started in
	 * pass 2, whose range ends at the hint; 0.4.2 kept that pass when it moved
	 * to the zone position and so never scanned what lies before it. The
	 * priming allocation takes [900, 1001) and moves the zone position to
	 * 1001; the 50 free clusters are at [400, 450).
	 */
	memcpy(a, orig, bmp.len);
	mark_used(a, 0, NR);
	if (!mark_free(a, orig, 400, 450) || !mark_free(a, orig, 900, 1001))
		goto out;
	request(a, 101, true, 8, 100000, false, &o);
	CHECK_MSG(o.prime_lcn == 900 && o.prime_len == 101,
		  "D: the priming allocation went to %lld+%lld, not 900+101",
		  (long long)o.prime_lcn, (long long)o.prime_len);
	CHECK_MSG(o.err == 0, "D: failed with %d while %lld clusters were free "
		  "(18d4d2a3ce75)", o.err, (long long)o.free_seen);
	if (!o.err)
		check_runs("D", &o, a, 8, false);

	/*
	 * E. The page skip on a fragmented volume. Sixteen clusters are free
	 * in eight 2-cluster holes spread across the data zone; a
	 * non-contiguous request for 8 clusters, no hint. Before the
	 * round-57 fix the request collected one run per bitmap page per
	 * zone pass -- the first hole -- and failed -ENOSPC with 16
	 * clusters free. With the fix it collects the holes in the same
	 * page and comes back with 8 clusters in 4 runs.
	 */
	memcpy(a, orig, bmp.len);
	mark_used(a, 0, NR);
	if (!mark_free(a, orig, 400, 402) || !mark_free(a, orig, 420, 422) ||
	    !mark_free(a, orig, 440, 442) || !mark_free(a, orig, 600, 602) ||
	    !mark_free(a, orig, 620, 622) || !mark_free(a, orig, 640, 642) ||
	    !mark_free(a, orig, 660, 662) || !mark_free(a, orig, 700, 702))
		goto out;
	request(a, 0, false, 8, -1, false, &o);
	CHECK_MSG(o.err == 0, "E: failed with %d while %lld clusters were free "
		  "(round 57)", o.err, (long long)o.free_seen);
	if (!o.err)
		check_runs("E", &o, a, 8, false);

	/*
	 * F. The zone-end scan (round 86, sweep G31). Only two clusters are
	 * free: LCN 3, the gap in front of $MFT inside the MFT zone, and a
	 * 20-cluster run at 500 in data1. A non-contiguous request for 1
	 * cluster, hint 50 (in the MFT zone, in use): the MFT zone is
	 * searched first, so it must come back with LCN 3. Before the fix
	 * max_empty_bit_range() returned the longest run in the whole buffer
	 * (500), which lies beyond zone_end, and the inner loop exited
	 * without testing LCN 3. The no-hint control returns 500 on any
	 * tree: with no hint the MFT zone is skipped by design.
	 */
	memcpy(a, orig, bmp.len);
	mark_used(a, 0, NR);
	if (!mark_free(a, orig, 3, 4) || !mark_free(a, orig, 500, 520))
		goto out;
	request(a, 0, false, 1, 50, false, &o);
	CHECK_MSG(o.err == 0, "F: failed with %d (round 86)", o.err);
	if (!o.err) {
		check_runs("F", &o, a, 1, false);
		CHECK_MSG(o.nruns == 1 && o.run[0].lcn == 3,
			  "F: came back with lcn %lld, not 3 (round 86)",
			  o.nruns ? (long long)o.run[0].lcn : -1LL);
	}
	request(a, 0, false, 1, -1, false, &o);
	CHECK_MSG(o.err == 0, "F control: failed with %d", o.err);
	if (!o.err) {
		check_runs("F control", &o, a, 1, false);
		CHECK_MSG(o.nruns == 1 && o.run[0].lcn == 500,
			  "F control: came back with lcn %lld, not 500",
			  o.nruns ? (long long)o.run[0].lcn : -1LL);
	}

	/*
	 * G. The shrink path still works (round 86, sweep G31). Only 24
	 * clusters are free: [200, 204) in the first released strip
	 * [129, 259) and [400, 420) in data1. A non-contiguous request for
	 * 24, no hint: the data1 pass takes [400, 420), then the shrink
	 * re-scan takes [200, 204). Passes with and without the fix; it
	 * guards the fix against breaking the shrink path.
	 */
	memcpy(a, orig, bmp.len);
	mark_used(a, 0, NR);
	if (!mark_free(a, orig, 200, 204) || !mark_free(a, orig, 400, 420))
		goto out;
	request(a, 0, false, 24, -1, false, &o);
	CHECK_MSG(o.err == 0, "G: failed with %d (round 86)", o.err);
	if (!o.err) {
		bool got200 = false, got400 = false;

		check_runs("G", &o, a, 24, false);
		for (int i = 0; i < o.nruns && i < MAX_RUNS; i++) {
			if (o.run[i].lcn == 200 && o.run[i].len == 4)
				got200 = true;
			if (o.run[i].lcn == 400 && o.run[i].len == 20)
				got400 = true;
		}
		CHECK_MSG(o.nruns == 2 && got200 && got400,
			  "G: %d runs, not [400 len 20] [200 len 4] (round 86)",
			  o.nruns);
	}

out:
	/* Put mkntfs's bitmap back: nothing else on the volume was touched. */
	if (orig && bmp.len && bitmap_io(orig, true) == 0)
		check_image("cases");
	else
		CHECK_MSG(false, "could not restore $Bitmap");
	free(orig);
	free(a);
	drop_image();
	printf("test_alloc_cases\n");
}

/* ====================================================================== */
/* 3. upstream's symptom, kept as a guard                                 */
/* ====================================================================== */

/* The LCN of the first cluster that starts with @tag, or UINT64_MAX. */
static uint64_t find_tag(uint32_t tag)
{
	uint8_t b[4];
	int fd = open(img, O_RDONLY);

	if (fd < 0)
		return UINT64_MAX;
	for (uint64_t lcn = 0; lcn < bmp.nr_clusters; lcn++) {
		if (pread(fd, b, 4, (off_t)(lcn * bmp.cluster_size)) != 4)
			break;
		if (le_at(b, 4) == tag) {
			close(fd);
			return lcn;
		}
	}
	close(fd);
	return UINT64_MAX;
}

/* Write @fill over every free cluster: what a deleted file leaves behind. */
static int stain_free_clusters(uint8_t fill)
{
	uint8_t *b = malloc(bmp.len), *c = malloc(bmp.cluster_size);
	int fd = open(img, O_RDWR), err = 0;

	if (!b || !c || fd < 0 || bitmap_io(b, false)) {
		err = -1;
		goto out;
	}
	memset(c, fill, bmp.cluster_size);
	for (uint64_t lcn = 0; lcn < bmp.nr_clusters && !err; lcn++)
		if (!bit_set(b, lcn) &&
		    pwrite(fd, c, bmp.cluster_size, (off_t)(lcn * bmp.cluster_size)) !=
		    (ssize_t)bmp.cluster_size)
			err = -1;
out:
	if (fd >= 0)
		close(fd);
	free(b);
	free(c);
	return err;
}

/*
 * The data exposure upstream reported for b05a67615b98's defect: fallocate()
 * of 20 clusters over a hole, with the hint 4 clusters before the end of the
 * volume, after which 16 of them read back a deleted file's data.
 *
 * It does not happen in this port, before or after the fixes, and this test
 * passes on 0.4.2. The second run is there: once a write has moved the zone
 * position onto free space, as nudge.bin's does below, 0.4.2's allocator
 * answers this request with 4 clusters at the end of the volume and 16 at the
 * zone position, in one call (case A above). But 7.1's ntfs_attr_fallocate()
 * zeroes every run ntfs_attr_map_cluster() maps, including the second one,
 * which it is then told was already allocated. Mainline zeroes only the runs
 * reported as new, and that is where upstream read the old data. The test is
 * here so that taking mainline's fallocate() without the allocator fixes
 * fails. Measured with mainline's form applied to 0.4.2: 16 of the 20
 * clusters read back 'D'; with 18d4d2a3ce75 as well, none.
 *
 * Every free cluster holds 'D' before the call, written to the image while it
 * is unmounted. The read-back is after a remount; a cached read proves nothing.
 */
static void test_fallocate_hole_zeroes(void)
{
	const int NCLU = 20;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	uint8_t *buf = NULL;
	uint64_t p, hole, cs;
	int err;

	if (make_image("falloc", 8) != 0)
		return;
	if (locate_bitmap() != 0) {
		CHECK_MSG(false, "could not find $Bitmap on the image");
		goto out;
	}
	cs = bmp.cluster_size;
	buf = calloc(NCLU, cs);
	if (!buf)
		goto out;

	/* One tagged cluster at VCN 0, to find where it went. */
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_create(root, "sparse.bin", 0100644, &f) == 0);
	memset(buf, 'F', cs);
	memcpy(buf, "\x7a\x11\x0c\xf1", 4);
	CHECK(ntfs_write(f, buf, cs, 0) == (ssize_t)cs);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, vol);
	p = find_tag(0xf10c117a);
	CHECK_MSG(p != UINT64_MAX && p + 4 < bmp.nr_clusters, "tagged cluster not found");
	if (p == UINT64_MAX || p + 4 >= bmp.nr_clusters)
		goto out;

	/*
	 * ntfs_attr_map_cluster() extrapolates its hint from the run before the
	 * hole: LCN p for VCN 0 gives p + vcn. Put the hole where that is four
	 * clusters before the end of the volume, and end the file with a cluster
	 * after it so that the hole lies inside initialized_size.
	 */
	hole = bmp.nr_clusters - 4 - p;
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_lookup(root, "sparse.bin", &f) == 0);
	memset(buf, 'T', cs);
	CHECK(ntfs_write(f, buf, cs, (hole + NCLU + 8) * cs) == (ssize_t)cs);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, vol);

	CHECK_MSG(stain_free_clusters('D') == 0, "could not write the free clusters");

	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	/* Any write moves the zone position past what it took, onto free space. */
	CHECK(ntfs_create(root, "nudge.bin", 0100644, &f) == 0);
	memset(buf, 'N', cs);
	CHECK(ntfs_write(f, buf, cs, 0) == (ssize_t)cs);
	ntfs_inode_put(f);
	CHECK(ntfs_lookup(root, "sparse.bin", &f) == 0);
	err = ntfs_fallocate(f, hole * cs, (uint64_t)NCLU * cs, true);
	CHECK_MSG(err == 0, "fallocate of %d clusters over the hole: %d", NCLU, err);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, vol);

	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_lookup(root, "sparse.bin", &f) == 0);
	memset(buf, 0xee, (size_t)NCLU * cs);
	CHECK(ntfs_read(f, buf, (size_t)NCLU * cs, hole * cs) == (ssize_t)(NCLU * cs));
	{
		int stale = 0, dirty = 0;

		for (int i = 0; i < NCLU; i++) {
			const uint8_t *c = buf + (size_t)i * cs;
			bool nz = false;

			for (uint64_t k = 0; k < cs && !nz; k++)
				nz = c[k] != 0;
			dirty += nz;
			stale += c[cs - 1] == 'D';
		}
		CHECK_MSG(dirty == 0, "%d of %d fallocated clusters read back non-zero after "
			  "a remount, %d of them a deleted file's bytes", dirty, NCLU, stale);
	}
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, vol);
	check_image("falloc");
out:
	free(buf);
	drop_image();
	printf("test_fallocate_hole_zeroes\n");
}

/* ====================================================================== */
/* 4. freeing clusters when $Bitmap cannot be read                        */
/* ====================================================================== */

/* A device whose reads of one byte range fail while armed. */
static const struct ntfs_bdev_ops *real_ops;
static struct ntfs_bdev_ops faulty_ops;
static struct {
	bool armed;
	uint64_t lo, hi;
	int fired;
} rfault;

static ssize_t faulty_pread(struct ntfs_bdev *d, void *b, size_t c, u64 o)
{
	if (rfault.armed && o < rfault.hi && o + c > rfault.lo) {
		rfault.fired++;
		return -EIO;
	}
	return real_ops->pread(d, b, c, o);
}

static int mount_faulty(struct ntfs_bdev **dev, ntfs_volume_t **vol)
{
	int err;

	memset(&rfault, 0, sizeof(rfault));
	*dev = ntfs_bdev_open_path(img, false);
	if (!*dev)
		return -ENOENT;
	real_ops = (*dev)->ops;
	faulty_ops = *real_ops;
	faulty_ops.pread = faulty_pread;
	(*dev)->ops = &faulty_ops;
	err = ntfs_mount(*dev, &RW_OPTS, vol);
	if (err)
		ntfs_bdev_close(*dev);
	return err;
}

/*
 * be9e89ccb8e5, "ntfs: only count successfully cleared runs when freeing
 * clusters" (U16). ntfs_cluster_free_from_rl_nolock() added a run's length to
 * the free count whenever its error bookkeeping did not record the failure,
 * and a second failure with the same errno is not recorded. Two runs of four
 * clusters are allocated over a crafted $Bitmap. The volume is synced so the
 * bitmap page is clean, and the page is dropped from the cache. With reads of
 * $Bitmap failing, freeing both runs fails twice with -EIO, and the free count
 * must not move, because no bit was cleared. 0.4.2 counted the second run.
 * Once the device reads again, the same free succeeds and the count follows
 * the bitmap.
 */
static void test_free_with_unreadable_bitmap(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *h;
	struct runlist_element *rl = NULL;
	struct address_space *bmap;
	uint8_t *orig = NULL, *a = NULL;
	s64 before, after, done;
	int err, nruns = 0;

	if (make_image("freefail", 8) != 0)
		return;
	if (locate_bitmap() != 0) {
		CHECK_MSG(false, "could not find $Bitmap on the image");
		goto out;
	}
	orig = malloc(bmp.len);
	a = malloc(bmp.len);
	if (!orig || !a || bitmap_io(orig, false) != 0) {
		CHECK_MSG(false, "could not read $Bitmap");
		goto out;
	}
	memcpy(a, orig, bmp.len);
	mark_used(a, 0, bmp.nr_clusters);
	if (!mark_free(a, orig, 600, 604) || !mark_free(a, orig, 700, 704))
		goto restore;
	CHECK(bitmap_io(a, true) == 0);

	if ((err = mount_faulty(&dev, &h)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto restore;
	}
	/* From the hint at 600, four clusters; then the zone search finds 700. */
	rl = ntfs_cluster_alloc(h->vol, 0, 8, 600, DATA_ZONE, false, false, false);
	CHECK_MSG(!IS_ERR(rl), "allocating two runs: %ld", IS_ERR(rl) ? PTR_ERR(rl) : 0L);
	if (IS_ERR(rl)) {
		rl = NULL;
		goto unmount;
	}
	for (struct runlist_element *r = rl; r->length; r++)
		nruns++;
	CHECK_MSG(nruns == 2, "the allocation came back as %d runs, not 2", nruns);

	/* Write the bitmap page out, then drop it, so the free has to read it. */
	CHECK(ntfs_volume_sync(h) == 0);
	bmap = h->vol->lcnbmp_ino->i_mapping;
	invalidate_mapping_pages(bmap, 0, ~(pgoff_t)0);
	CHECK_MSG(bmap->nrpages == 0, "$Bitmap still has %lu pages cached",
		  (unsigned long)bmap->nrpages);

	rfault.lo = bmp.off;
	rfault.hi = bmp.off + bmp.cluster_size;
	rfault.armed = true;
	before = atomic64_read(&h->vol->free_clusters);
	err = ntfs_cluster_free_from_rl(h->vol, rl);
	after = atomic64_read(&h->vol->free_clusters);
	rfault.armed = false;
	CHECK_MSG(err < 0 && rfault.fired >= 2, "freeing two runs with $Bitmap unreadable "
		  "returned %d after %d failed reads", err, rfault.fired);
	CHECK_MSG(after == before, "the free count went from %lld to %lld, though "
		  "neither run could be freed (be9e89ccb8e5)", (long long)before,
		  (long long)after);

	/* The device reads again: the same free works and the count is right. */
	CHECK(ntfs_cluster_free_from_rl(h->vol, rl) == 0);
	done = atomic64_read(&h->vol->free_clusters);
	CHECK_MSG(done == before + 8, "after the retry the free count is %lld, not %lld",
		  (long long)done, (long long)(before + 8));
unmount:
	kvfree(rl);
	umount_vol(dev, h);
restore:
	/* Put mkntfs's bitmap back: nothing else on the volume was touched. */
	if (bitmap_io(orig, true) == 0)
		check_image("freefail");
	else
		CHECK_MSG(false, "could not restore $Bitmap");
out:
	free(orig);
	free(a);
	drop_image();
	printf("test_free_with_unreadable_bitmap\n");
}

/* ====================================================================== */
/* 5. crafted images: upstream 19cac7902a8a                               */
/* ====================================================================== */

/*
 * 19cac7902a8a, "ntfs: bound the free-cluster bitmap scan to the volume"
 * (U15), its runlist.c half: ntfs_mapping_pairs_decompress() accepted an LCN
 * at or past the end of the volume. Here a file's one run is pointed at LCN
 * nr_clusters. On these images that cluster is still on the device: it is the
 * slack after the last cluster, and it holds the backup boot sector. A write
 * to the file must be refused, and those bytes must stay as they were.
 * Measured without the fix: the write returned 4096 and overwrote them.
 */
static void test_run_past_volume_end(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	uint8_t rec[4096], *buf = NULL, *before = NULL, *after = NULL;
	uint64_t ino = 0, cs, end_lcn;
	const uint8_t *mp_end;
	uint8_t *mp;
	ssize_t wn = 0;
	int64_t at;
	uint32_t a;
	int err, nl, no;

	if (make_image("pastend", 8) != 0)
		return;
	if (read_boot() != 0) {
		CHECK_MSG(false, "could not read the boot sector");
		goto out;
	}
	cs = bmp.cluster_size;
	end_lcn = bmp.nr_clusters;
	buf = malloc(cs);
	before = malloc(cs);
	after = malloc(cs);
	if (!buf || !before || !after)
		goto out;

	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_create(root, "outside.bin", 0100644, &f) == 0);
	memset(buf, 'O', cs);
	CHECK(ntfs_write(f, buf, cs, 0) == (ssize_t)cs);
	ino = ntfs_inode_number(f);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, vol);

	/* One run of one cluster, its LCN in two bytes: rewrite the LCN in place. */
	at = read_record(ino, rec);
	a = at < 0 ? 0 : find_attr(rec, 0x80);
	CHECK_MSG(a && rec[a + 8], "outside.bin: no non-resident $DATA in record %" PRIu64, ino);
	if (!a || !rec[a + 8])
		goto out;
	mp = rec + a + le_at(rec + a + 0x20, 2);
	mp_end = rec + a + le_at(rec + a + 4, 4);
	nl = mp[0] & 15;
	no = mp[0] >> 4;
	CHECK_MSG(nl && no == 2 && mp + 2 + nl + no <= mp_end && le_at(mp + 1, nl) == 1 &&
		  !mp[1 + nl + no] && end_lcn < 0x8000,
		  "outside.bin: its run list is not the one-run shape this case rewrites");
	if (!(nl && no == 2 && mp + 2 + nl + no <= mp_end && le_at(mp + 1, nl) == 1 &&
	      !mp[1 + nl + no] && end_lcn < 0x8000))
		goto out;
	put_le(mp + 1 + nl, end_lcn, 2);
	CHECK(write_record(at, rec) == 0);

	CHECK(image_io(before, cs, end_lcn * cs, false) == 0);
	CHECK_MSG(!memcmp(before + cs - 512 + 3, "NTFS    ", 8),
		  "no backup boot sector at the end of LCN %" PRIu64, end_lcn);

	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	memset(buf, 'X', cs);
	err = ntfs_lookup(root, "outside.bin", &f);
	if (!err) {
		wn = ntfs_write(f, buf, cs, 0);
		ntfs_inode_put(f);
	} else {
		wn = err;
	}
	ntfs_inode_put(root);
	umount_vol(dev, vol);
	CHECK_MSG(wn < 0, "a write through a run at LCN %" PRIu64 ", past the end of the "
		  "volume, returned %zd", end_lcn, wn);
	CHECK(image_io(after, cs, end_lcn * cs, false) == 0);
	CHECK_MSG(!memcmp(before, after, cs), "a write through a run at LCN %" PRIu64
		  ", past the end of the volume, changed the device there: the backup "
		  "boot sector", end_lcn);
	/* No ntfsck: the run list is corrupt by construction. */
out:
	free(buf);
	free(before);
	free(after);
	drop_image();
	printf("test_run_past_volume_end\n");
}

static void bigbitmap_fault(int sig)
{
	static const char msg[] =
		"FAIL test_alloc.c: test_bitmap_longer_than_volume: ntfs_cluster_alloc() "
		"read vol->lcn_empty_bits_per_page past its end, into the guard page "
		"(19cac7902a8a, U15). Ending the run here.\n";

	(void)sig;
	(void)!write(2, msg, sizeof(msg) - 1);
	_exit(1);
}

/*
 * 19cac7902a8a's lcnalloc.c half. vol->lcn_empty_bits_per_page is sized from
 * nr_clusters at mount, one entry per page of bitmap. ntfs_cluster_alloc()
 * bounded its scan by $Bitmap's size instead, and the mount refuses only a
 * $Bitmap that is too short. Here $Bitmap is moved to two clusters, which
 * cover 65536 clusters on a 2047-cluster volume, so the array has one entry
 * and the bitmap two pages. An fallocate far into a sparse file makes
 * ntfs_attr_map_cluster() extrapolate a hint in the second page, and the scan
 * reads entry 1. Upstream saw it with KASAN; ASan does not run on this
 * platform (docs/TESTING.md), so the array is copied to the end of a page with
 * an inaccessible page after it, and the read faults. The fault handler
 * reports it and ends the run, which is why this case comes last.
 */
static void test_bitmap_longer_than_volume(void)
{
	const uint64_t HINT = 32768 + 1000;	/* in the second page of the bitmap */
	struct ntfs_bdev *dev;
	ntfs_volume_t *h;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_volume_info info;
	struct sigaction sa, old_segv, old_bus;
	uint8_t rec[4096], *page1 = NULL, *page2 = NULL, *buf = NULL, *mp;
	unsigned int *orig, *arr;
	uint64_t cs, nr, old_lcn, new_lcn = 0, p, n;
	size_t ps;
	void *base;
	int64_t at;
	uint32_t a;
	int err, nl, no;

	if (make_image("bigbitmap", 8) != 0)
		return;
	if (locate_bitmap() != 0) {
		CHECK_MSG(false, "could not find $Bitmap on the image");
		goto out;
	}
	cs = bmp.cluster_size;
	nr = bmp.nr_clusters;
	old_lcn = bmp.off / cs;
	page1 = malloc(cs);
	page2 = malloc(cs);
	buf = malloc(cs);
	if (!page1 || !page2 || !buf || image_io(page1, cs, bmp.off, false))
		goto out;

	/* Two free clusters in the data zone to move $Bitmap to. */
	for (uint64_t c = 400; c + 1 < nr && !new_lcn; c++)
		if (!bit_set(page1, c) && !bit_set(page1, c + 1))
			new_lcn = c;
	CHECK_MSG(new_lcn && new_lcn < 0x8000 && 2 * cs * 8 > HINT,
		  "no room to move $Bitmap to two clusters");
	if (!new_lcn || new_lcn >= 0x8000 || 2 * cs * 8 <= HINT)
		goto out;
	page1[old_lcn >> 3] &= (uint8_t)~(1u << (old_lcn & 7));
	mark_used(page1, new_lcn, new_lcn + 2);
	memset(page2, 0xff, cs);	/* clusters past the end: in use */
	CHECK(image_io(page1, cs, new_lcn * cs, true) == 0);
	CHECK(image_io(page2, cs, (new_lcn + 1) * cs, true) == 0);

	at = read_record(6, rec);
	a = at < 0 ? 0 : find_attr(rec, 0x80);
	if (!a || !rec[a + 8]) {
		CHECK_MSG(false, "$Bitmap has no non-resident $DATA");
		goto out;
	}
	mp = rec + a + le_at(rec + a + 0x20, 2);
	nl = mp[0] & 15;
	no = mp[0] >> 4;
	CHECK_MSG(nl && no == 2 && !mp[1 + nl + no], "$Bitmap's run list has moved shape");
	if (!(nl && no == 2 && !mp[1 + nl + no]))
		goto out;
	put_le(mp + 1, 2, nl);			/* two clusters */
	put_le(mp + 1 + nl, new_lcn, 2);	/* at new_lcn */
	put_le(rec + a + 0x18, 1, 8);		/* highest VCN */
	put_le(rec + a + 0x28, 2 * cs, 8);	/* allocated size */
	put_le(rec + a + 0x30, 2 * cs, 8);	/* data size */
	put_le(rec + a + 0x38, 2 * cs, 8);	/* initialized size */
	CHECK(write_record(at, rec) == 0);

	/* A file with its first cluster at LCN p, to extrapolate the hint from. */
	if ((err = mount_rw(&dev, &h)) != 0) {
		CHECK_MSG(false, "mount with a $Bitmap longer than the volume: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(h, &root) == 0);
	CHECK(ntfs_create(root, "sparse.bin", 0100644, &f) == 0);
	memset(buf, 'F', cs);
	memcpy(buf, "\x7a\x11\x0c\xf1", 4);
	CHECK(ntfs_write(f, buf, cs, 0) == (ssize_t)cs);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, h);
	p = find_tag(0xf10c117a);
	CHECK_MSG(p < nr, "tagged cluster not found");
	if (p >= nr)
		goto out;

	if ((err = mount_rw(&dev, &h)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(h, &root) == 0);
	err = ntfs_lookup(root, "sparse.bin", &f);
	CHECK_MSG(err == 0, "sparse.bin: %d", err);
	if (err) {
		f = NULL;
		goto unmount;
	}
	CHECK(ntfs_volume_get_info(h, &info) == 0);
	CHECK(NVolFreeClusterKnown(h->vol));

	/* The array, moved against a guard page. */
	n = (((nr + 7) >> 3) + PAGE_SIZE - 1) >> PAGE_SHIFT;
	ps = (size_t)sysconf(_SC_PAGESIZE);
	base = mmap(NULL, 2 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	CHECK(base != MAP_FAILED);
	if (base == MAP_FAILED)
		goto unmount;
	CHECK(mprotect((uint8_t *)base + ps, ps, PROT_NONE) == 0);
	arr = (unsigned int *)((uint8_t *)base + ps) - n;
	orig = h->vol->lcn_empty_bits_per_page;
	memcpy(arr, orig, n * sizeof(*arr));
	h->vol->lcn_empty_bits_per_page = arr;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = bigbitmap_fault;
	sigaction(SIGSEGV, &sa, &old_segv);
	sigaction(SIGBUS, &sa, &old_bus);
	fflush(stdout);		/* the handler leaves through _exit() */
	fflush(stderr);

	err = ntfs_fallocate(f, (HINT - p) * cs, cs, true);

	sigaction(SIGSEGV, &old_segv, NULL);
	sigaction(SIGBUS, &old_bus, NULL);
	memcpy(orig, arr, n * sizeof(*arr));
	h->vol->lcn_empty_bits_per_page = orig;
	munmap(base, 2 * ps);
	CHECK_MSG(err == 0, "fallocate far into a sparse file, on a volume whose $Bitmap "
		  "is longer than the volume: %d", err);
unmount:
	if (f)
		ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, h);
	/* No ntfsck: $Bitmap is longer than the volume by construction. */
out:
	free(page1);
	free(page2);
	free(buf);
	drop_image();
	printf("test_bitmap_longer_than_volume\n");
}

/* A case that bails out early still owns an image; do not litter CI's /tmp. */
static void cleanup(void) { drop_image(); }

/* ====================================================================== */
/* 6. runlist locking (upstream 91709ba5d6d7)                            */
/* ====================================================================== */

/*
 * Attrlist hooks: the test TU cannot include inode.h (its struct
 * ntfs_attr collides with ntfscore.h), so it cannot convert the
 * public handle (a struct ntfs_inode_handle *) to struct ntfs_inode *
 * with NTFS_I(). These wrappers do the conversion in
 * core/ntfs/attrlist.c. struct inode is only ever used as a pointer
 * here, so a forward declaration suffices (cf. test_links.c, which
 * includes <linux/fs.h> for the same cast).
 */
struct inode;
int ntfs_attrlist_update_vfs(struct inode *vi);
int ntfs_attrlist_need_vfs(struct inode *vi);
int ntfs_attrlist_update_locked_self_vfs(struct inode *vi);
int ntfs_attrlist_run_count_vfs(struct inode *vi);
int ntfs_attrlist_alloc_size_vfs(struct inode *vi);
int ntfs_attrlist_repack_vfs(struct inode *vi, s64 min_alloc_size);

/*
 * Runlist-map hook: the test TU cannot convert the public handle to
 * struct ntfs_inode * with NTFS_I(), so the conversion lives in
 * core/ntfs/attrib.c (same pattern as the attrlist hooks above).
 * Maps the whole runlist of the @type attribute of @vi.
 */
int ntfs_attr_map_whole_runlist_vfs(struct inode *vi, u32 type);

/*
 * MFT tail-reserve hook: the test TU cannot convert the public
 * handle to struct ntfs_inode * with NTFS_I(), so the conversion
 * lives in core/ntfs/mft.c (same pattern as the attrlist hooks
 * above). Probes the in-memory reserve without consuming it.
 */
int ntfs_mft_reserve_vfs(struct inode *vi, s64 *pos, s64 *end);
int ntfs_mft_reserve_peek_vfs(struct inode *vi, s64 *pos, s64 *end);
int ntfs_mft_extent_alloc_vfs(struct inode *vi, s64 *rec);
int ntfs_mft_extent_free_vfs(struct inode *vi, s64 rec);

/*
 * Upstream 91709ba5d6d7: ntfs_attrlist_update_locked() returns
 * -ENOSPC when the attribute-list inode itself is the locked one,
 * instead of truncating and rewriting the list while its runlist
 * lock is held (truncation and page-cache writes can reacquire
 * that lock). The guard is a pointer-identity check (attr_ni ==
 * locked_ni), so this test is deterministic: the hook below
 * passes the list inode as locked_ni and holds its runlist write
 * lock for real, and the call must return -ENOSPC immediately.
 *
 * The test is self-validating about its setup. The plain update
 * first proves the list is stable (it rewrites the list and
 * returns 0, so the list inode's data size already equals the
 * list size). That matters for the control: without the guard,
 * the hook's inner truncate is a no-op (size already correct)
 * and the write succeeds, so the call returns 0 -- the guard is
 * the only thing that can produce -ENOSPC here.
 *
 * Negative control: with the guard removed (the attr_ni ==
 * locked_ni check deleted from ntfs_attrlist_update_locked()),
 * the hook returns 0 and the CHECK fails. No deadlock is
 * expected in the control: locked_ni is threaded through
 * ntfs_attr_truncate_i_locked() into shrink/expand, which skip
 * the lock take when locked_ni == ni, so no lock is re-taken.
 * (The deadlock the guard exists to prevent is the page-cache
 * writeback re-acquisition, and upstream the repack re-entry --
 * neither is deterministic in a test, which is why the control
 * is the return value, not a hang.)
 */
static void test_attrlist_update_locked_guard(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	int err, need, err_active, err_guard;
	char name[16];
	int i, links = 0;

	if (make_image("rlguard", 8) != 0)
		return;
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_create(root, "guard.bin", 0100644, &f) == 0);
	if (!root || !f)
		goto out_umount;
	/*
	 * Grow an $ATTRIBUTE_LIST: each hard link adds a $FILE_NAME
	 * to the 1024-byte base MFT record until it overflows into
	 * an extension record (the test_links.c §20 method).
	 */
	for (i = 0; i < 20; i++) {
		snprintf(name, sizeof(name), "gd%02d", i);
		if (ntfs_link(f, root, name) != 0)
			break;
		links++;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	umount_vol(dev, vol);

	/* A fresh lookup loads $ATTRIBUTE_LIST from disk: the
	 * in-memory inode from ntfs_create() does not pick up the
	 * list the link path grew. */
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "remount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_lookup(root, "guard.bin", &f) == 0);
	if (!root || !f)
		goto out_umount;
	need = ntfs_attrlist_need_vfs((struct inode *)f);
	CHECK_MSG(need >= 0, "no attribute list after %d links (need %d)",
		  links, need);
	if (need < 0)
		goto out_umount;
	/* The list is stable: the plain update rewrites it and returns 0. */
	err_active = ntfs_attrlist_update_vfs((struct inode *)f);
	CHECK_MSG(err_active == 0, "active update returned %d, expected 0",
		  err_active);
	/* The guard: the list inode itself is the locked one. */
	err_guard = ntfs_attrlist_update_locked_self_vfs((struct inode *)f);
	CHECK_MSG(err_guard == -ENOSPC,
		  "guarded update returned %d, expected -ENOSPC (-28)",
		  err_guard);
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	umount_vol(dev, vol);
	check_image("rlguard");
out:
	drop_image();
	printf("test_attrlist_update_locked_guard\n");
}

/*
 * Shrink under the runlist lock, against a concurrent reader.
 *
 * Upstream 91709ba5d6d7: ntfs_non_resident_attr_shrink() freed
 * clusters, truncated the runlist and rewrote the mapping pairs
 * with no lock held, while a concurrent reader could map the
 * runlist. One thread truncates a 1 MiB file down to 256 KiB and
 * back, the other reads the first 256 KiB (the part the shrink
 * never removes) and checks the bytes. Per-thread failure
 * counters, not the shared CHECK macro -- the globals are not
 * thread-safe (cf. test_wof_concurrent).
 *
 * This is a structural test, not a race reproducer: ntfs_read()
 * takes inode_lock_shared() and the size change takes
 * inode_lock(), so the two threads serialize at the VFS layer
 * and the race window is closed there; and the reader's first
 * 256 KiB stay in the page cache, so later rounds may not
 * re-map the runlist at all (the shrink itself drops the folios
 * past the new size on every round, so the shrink path still
 * runs cold). What it pins is the locking-correctness of the new
 * code: shrink takes the runlist lock on every round, no
 * deadlock, the surviving bytes are intact, and the volume is
 * clean afterwards. The deterministic proof is
 * test_attrlist_update_locked_guard above.
 */
struct shrink_arg {
	ntfs_inode_t *f;
	uint64_t size;
	uint64_t small;
	int rounds;
	int failures;
};

static void *shrink_thread(void *arg)
{
	struct shrink_arg *a = arg;
	int i;

	for (i = 0; i < a->rounds; i++) {
		if (ntfs_truncate(a->f, a->small) != 0)
			a->failures++;
		if (ntfs_truncate(a->f, a->size) != 0)
			a->failures++;
	}
	return NULL;
}

struct shrink_reader_arg {
	ntfs_inode_t *f;
	uint8_t *buf;
	const uint8_t *plain;
	uint64_t len;
	int rounds;
	int failures;
};

static void *shrink_reader_thread(void *arg)
{
	struct shrink_reader_arg *a = arg;
	int i;

	for (i = 0; i < a->rounds; i++) {
		ssize_t n = ntfs_read(a->f, a->buf, (size_t)a->len, 0);

		if (n != (ssize_t)a->len) {
			a->failures++;
			continue;
		}
		if (memcmp(a->buf, a->plain, (size_t)a->len) != 0)
			a->failures++;
	}
	return NULL;
}

static void test_shrink_expand_concurrent(void)
{
	const uint64_t size = 1024 * 1024, small = 256 * 1024;
	const int rounds = 10;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	uint8_t *plain = NULL, *rbuf = NULL;
	struct shrink_arg sa;
	struct shrink_reader_arg ra;
	pthread_t th_shrink = 0, th_read = 0;
	int err, i;
	uint64_t off;

	if (make_image("rlconc", 16) != 0)
		return;
	plain = malloc((size_t)size);
	rbuf = malloc((size_t)small);
	CHECK(plain && rbuf);
	if (!plain || !rbuf)
		goto out_free;
	for (i = 0; i < (int)size; i++)
		plain[i] = (uint8_t)(i * 7 + 3);
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out_free;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_create(root, "conc.bin", 0100644, &f) == 0);
	if (!root || !f)
		goto out_umount;
	for (off = 0; off < size; off += 65536)
		CHECK(ntfs_write(f, plain + off, 65536, off) == 65536);
	ntfs_volume_sync(vol);

	memset(&sa, 0, sizeof(sa));
	sa.f = f;
	sa.size = size;
	sa.small = small;
	sa.rounds = rounds;
	memset(&ra, 0, sizeof(ra));
	ra.f = f;
	ra.buf = rbuf;
	ra.plain = plain;
	ra.len = small;
	ra.rounds = rounds;
	if (pthread_create(&th_shrink, NULL, shrink_thread, &sa) != 0 ||
	    pthread_create(&th_read, NULL, shrink_reader_thread, &ra) != 0) {
		CHECK_MSG(false, "pthread_create failed");
		goto out_join;
	}
out_join:
	if (th_shrink)
		pthread_join(th_shrink, NULL);
	if (th_read)
		pthread_join(th_read, NULL);
	CHECK_MSG(sa.failures == 0, "shrink thread: %d truncate failures",
		  sa.failures);
	CHECK_MSG(ra.failures == 0, "reader thread: %d read failures",
		  ra.failures);
	/* Cold check after the rounds: the surviving bytes are intact. */
	if (ntfs_read(f, rbuf, (size_t)small, 0) == (ssize_t)small)
		CHECK_MSG(memcmp(rbuf, plain, (size_t)small) == 0,
			  "final read of the first 256 KiB mismatches");
	else
		CHECK_MSG(false, "final read failed");
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	umount_vol(dev, vol);
	check_image("rlconc");
out_free:
	free(plain);
	free(rbuf);
	drop_image();
	printf("test_shrink_expand_concurrent\n");
}

/*
 * Round 51 prerequisite: journal-begin failures must warn, not error.
 *
 * Once $MFT grows its first extent, $BITMAP moves out of record 0, so
 * the journal snapshot's find_attr() cannot find it there and every
 * create's ntfs_journal_create_begin() fails -ENOENT. The seven
 * journal-begin sites all say "warn and proceed unjournaled" in their
 * comments, but they logged the failure with ntfs_error(), and
 * __ntfs_error() remounts the volume read-only under the default
 * errors=remount-ro -- turning a degraded (unjournaled) create into a
 * volume-wide outage: the first create past the extent fails -EROFS
 * and every later one does too. The fix logs those sites with
 * ntfs_warning() instead, so the volume stays writable.
 *
 * This test grows $MFT past its first extent (the $ATTRIBUTE_LIST
 * going non-resident is the marker: record 0 is full, so $BITMAP
 * has left it), then creates 100 more files and requires all of
 * them to succeed. Without the fix the first of those fails -EROFS.
 */
static void test_mft_extent_stays_writable(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *mft = NULL;
	int err, need = -22;
	int i, nfiles = 0, extra = 0;
	uint8_t *wbuf;
	char name[32];

	if (make_image("mftext", 16) != 0)
		return;
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	if (!root)
		goto out_umount;
	wbuf = malloc(8192);
	CHECK(wbuf != NULL);
	if (!wbuf)
		goto out_umount;
	memset(wbuf, 0xAB, 8192);
	/* 3000 x 8 KiB data files, then delete every other one: the
	 * holes fragment $MFT $DATA once the MFT zone is exhausted. */
	for (i = 0; i < 3000; i++) {
		snprintf(name, sizeof(name), "d%05d", i);
		if (ntfs_create(root, name, 0100644, &f) != 0)
			break;
		if (ntfs_write(f, wbuf, 8192, 0) != 8192) {
			ntfs_inode_put(f);
			f = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
		nfiles++;
	}
	for (i = 0; i < 3000; i += 2) {
		snprintf(name, sizeof(name), "d%05d", i);
		ntfs_unlink(root, name);
	}
	free(wbuf);
	ntfs_inode_put(root);
	root = NULL;
	umount_vol(dev, vol);
	/* Grow $MFT with empty files until its $ATTRIBUTE_LIST is
	 * non-resident (need == 1): past the first $MFT extent. */
	while (nfiles < 8000) {
		if ((err = mount_rw(&dev, &vol)) != 0) {
			CHECK_MSG(false, "remount: %d", err);
			goto out;
		}
		CHECK(ntfs_volume_root(vol, &root) == 0);
		if (!root)
			goto out_umount;
		for (i = 0; i < 100 && nfiles < 8000; i++) {
			snprintf(name, sizeof(name), "e%05d", nfiles);
			err = ntfs_create(root, name, 0100644, &f);
			if (err != 0)
				break;
			ntfs_inode_put(f);
			f = NULL;
			nfiles++;
		}
		ntfs_inode_put(root);
		root = NULL;
		umount_vol(dev, vol);
		if ((err = mount_rw(&dev, &vol)) != 0) {
			CHECK_MSG(false, "remount: %d", err);
			goto out;
		}
		if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
			CHECK_MSG(false, "iget $MFT failed");
			goto out_umount;
		}
		need = ntfs_attrlist_need_vfs((struct inode *)mft);
		ntfs_inode_put(mft);
		mft = NULL;
		if (need == 1)
			break;
		umount_vol(dev, vol);
	}
	CHECK_MSG(need == 1, "list never became non-resident (need %d)", need);
	if (need != 1)
		goto out_umount;
	/* The volume is still mounted from the need check; re-acquire
	 * the root (it was put before that unmount). */
	CHECK(ntfs_volume_root(vol, &root) == 0);
	if (!root)
		goto out_umount;
	/* Past the extent: 100 more creates must all succeed. */
	for (i = 0; i < 100; i++) {
		snprintf(name, sizeof(name), "x%05d", i);
		err = ntfs_create(root, name, 0100644, &f);
		CHECK_MSG(err == 0, "create past first $MFT extent failed: %d", err);
		if (err != 0)
			break;
		ntfs_inode_put(f);
		f = NULL;
		extra++;
	}
	CHECK_MSG(extra == 100, "only %d/100 creates past the extent succeeded", extra);
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (mft)
		ntfs_inode_put(mft);
	umount_vol(dev, vol);
	check_image("mftext");
out:
	drop_image();
	printf("test_mft_extent_stays_writable\n");
}

/* ====================================================================== */
/* 6. $MFT/$ATTRIBUTE LIST repack (round 51, upstream b1d732e62a5b)        */
/* ====================================================================== */

/*
 * Raw-image surgery helpers, ported from the verified probe
 * (~/workspace/ttntfs-work/tmp/probe_surgery.c): split $MFT's
 * $ATTRIBUTE_LIST from one run into two, on the unmounted image.
 * The test file's own raw helpers (read_boot, read_record,
 * write_record, find_attr, image_io, le_at, put_le) do the I/O;
 * only the mapping-pairs codec is new here.
 */
struct srun {
	int64_t vcn, lcn, len;
};

/* Decode mapping pairs into runs; returns run count or -1. */
static int spairs_decode(const uint8_t *pairs, unsigned len,
			 struct srun *runs, int maxruns)
{
	unsigned off = 0;
	int64_t lcn = 0, vcn = 0;
	int n = 0;

	while (off < len) {
		uint8_t h = pairs[off];
		unsigned lb, ob, i;
		uint64_t length = 0;
		int64_t delta = 0;

		if (h == 0)
			break;
		lb = h & 0xf;
		ob = h >> 4;
		if (lb == 0 || lb > 8 || ob > 8 || off + 1 + lb + ob > len)
			return -1;
		for (i = 0; i < lb; i++)
			length |= (uint64_t)pairs[off + 1 + i] << (8 * i);
		if (ob) {
			for (i = 0; i < ob; i++)
				delta |= (int64_t)pairs[off + 1 + lb + i] << (8 * i);
			/* sign-extend */
			if (pairs[off + 1 + lb + ob - 1] & 0x80)
				delta -= (int64_t)1 << (8 * ob);
			lcn += delta;
		} else {
			lcn = -1; /* hole */
		}
		if (n >= maxruns)
			return -1;
		runs[n].vcn = vcn;
		runs[n].lcn = lcn;
		runs[n].len = (int64_t)length;
		n++;
		vcn += (int64_t)length;
		off += 1 + lb + ob;
	}
	return n;
}

/* Minimal bytes to encode unsigned v (at least 1). */
static unsigned sbytes_u(uint64_t v)
{
	unsigned n = 1;

	while (v >>= 8)
		n++;
	return n;
}

/* Minimal bytes to encode signed v (two's complement, at least 1). */
static unsigned sbytes_s(int64_t v)
{
	unsigned n = 1;

	while (1) {
		int64_t min = -((int64_t)1 << (8 * n - 1));
		int64_t max = ((int64_t)1 << (8 * n - 1)) - 1;

		if (v >= min && v <= max)
			return n;
		n++;
	}
}

/* Encode runs into pairs; returns pairs length (incl. terminator) or -1. */
static int spairs_encode(const struct srun *runs, int n, uint8_t *out,
			 unsigned outlen)
{
	unsigned off = 0;
	int64_t prev_lcn = 0;
	int i;

	for (i = 0; i < n; i++) {
		unsigned lb = sbytes_u((uint64_t)runs[i].len);
		int64_t delta = runs[i].lcn - prev_lcn;
		unsigned ob = runs[i].lcn < 0 ? 0 : sbytes_s(delta);
		unsigned j;

		if (off + 1 + lb + ob + 1 > outlen)
			return -1;
		out[off++] = (uint8_t)((ob << 4) | lb);
		for (j = 0; j < lb; j++)
			out[off++] = (uint8_t)((uint64_t)runs[i].len >> (8 * j));
		for (j = 0; j < ob; j++)
			out[off++] = (uint8_t)((uint64_t)delta >> (8 * j));
		prev_lcn = runs[i].lcn;
	}
	if (off + 1 > outlen)
		return -1;
	out[off++] = 0;
	return (int)off;
}

/*
 * G30 (round 85) fallout: the incremental reserve ratchets the
 * fixture's list to 24 runs during the build, but split_attrlist_run()
 * below needs a 1-run list. Collapse the ratcheted list back to a
 * single run of 1 cluster, on the unmounted image: keep the first
 * cluster (it holds the whole list data — fail if the data does not
 * fit in one cluster), free every other list cluster in $Bitmap,
 * rewrite the pairs, set allocated_size to 1 cluster and
 * highest_vcn to 0. No-op when the list is already 1 run of 1 cluster.
 * Returns 0 or -1. Record 0 is written back to $MFT and to its
 * $MFTMirr copy (same fixup pattern as split_attrlist_run), and the
 * freed clusters are marked free in $Bitmap. Attribute lengths and
 * bytes_in_use stay 8-byte aligned (ntfsck rejects a misaligned
 * "used size"). Raw surgery, like split_attrlist_run(); the repack
 * test + ntfsck verify the result.
 */
static int collapse_attrlist_runs(void)
{
	uint8_t bs[512];
	uint64_t mirr_lcn;
	uint8_t *rec0 = NULL, *rec6 = NULL, *bitmap = NULL;
	int64_t at0;
	uint32_t aoff, boff;
	struct srun runs[64];
	int n, i;
	uint64_t data_size, alloc_size, bitmap_size = 0;
	uint8_t newpairs[64];
	int newpairs_len, oldpairs_len;
	struct srun newruns[1];

	if (read_boot() != 0)
		return -1;
	if (image_io(bs, sizeof(bs), 0, false) != 0)
		return -1;
	mirr_lcn = le_at(bs + 0x38, 8);
	rec0 = malloc(bmp.rec_size);
	rec6 = malloc(bmp.rec_size);
	if (!rec0 || !rec6)
		goto fail;
	at0 = read_record(0, rec0);
	if (at0 < 0)
		goto fail;
	aoff = find_attr(rec0, 0x20);
	if (!aoff || !rec0[aoff + 8])
		goto fail;
	{
		uint32_t poff = (uint32_t)le_at(rec0 + aoff + 0x20, 2);
		uint32_t alen = (uint32_t)le_at(rec0 + aoff + 4, 4);

		oldpairs_len = (int)(alen - poff);
		n = spairs_decode(rec0 + aoff + poff, oldpairs_len, runs, 64);
		data_size = le_at(rec0 + aoff + 48, 8);
		alloc_size = le_at(rec0 + aoff + 40, 8);
	}
	if (n < 1 || runs[0].vcn != 0 || runs[0].len < 1)
		goto fail;
	if (data_size > bmp.cluster_size || alloc_size < data_size)
		goto fail;
	if (n == 1 && runs[0].len == 1) {
		free(rec0);
		free(rec6);
		return 0;
	}
	/* Read $Bitmap (record 6) and free every list cluster but the
	 * first: the rest of run 0 and all of runs 1..n-1. */
	if (read_record(6, rec6) < 0)
		goto fail;
	boff = find_attr(rec6, 0x80);
	if (!boff || !rec6[boff + 8])
		goto fail;
	{
		uint32_t poff = (uint32_t)le_at(rec6 + boff + 0x20, 2);
		uint32_t blen = (uint32_t)le_at(rec6 + boff + 4, 4);
		struct srun bruns[64];
		int bn = spairs_decode(rec6 + boff + poff, blen - poff,
					bruns, 64);
		uint64_t done = 0;

		bitmap_size = le_at(rec6 + boff + 48, 8);
		if (bn < 0)
			goto fail;
		bitmap = malloc(bitmap_size);
		if (!bitmap)
			goto fail;
		for (i = 0; i < bn && done < bitmap_size; i++) {
			uint64_t want = (uint64_t)bruns[i].len * bmp.cluster_size;

			if (want > bitmap_size - done)
				want = bitmap_size - done;
			if (image_io(bitmap + done, want,
				     (uint64_t)bruns[i].lcn * bmp.cluster_size,
				     false) != 0)
				goto fail;
			done += want;
		}
	}
	for (i = 0; i < n; i++) {
		uint64_t c, first = (i == 0) ? 1 : 0;

		for (c = first; c < (uint64_t)runs[i].len; c++) {
			uint64_t lcn = (uint64_t)runs[i].lcn + c;

			bitmap[lcn / 8] &= ~(1u << (lcn % 8));
		}
	}
	/* New runlist: the first cluster only. */
	newruns[0].vcn = 0; newruns[0].lcn = runs[0].lcn; newruns[0].len = 1;
	newpairs_len = spairs_encode(newruns, 1, newpairs, sizeof(newpairs));
	if (newpairs_len < 0)
		goto fail;
	{
		uint32_t alen = (uint32_t)le_at(rec0 + aoff + 4, 4);
		uint32_t poff = (uint32_t)le_at(rec0 + aoff + 0x20, 2);
		uint32_t new_alen = (uint32_t)((poff + newpairs_len + 7) & ~7u);
		uint32_t old_in_use = (uint32_t)le_at(rec0 + 24, 4);
		uint8_t *after = rec0 + aoff + alen;
		uint8_t *rec0m;
		size_t tail;
		int delta = (int)new_alen - (int)alen;

		if (delta > 0)
			goto fail;
		tail = old_in_use - (aoff + alen);
		memmove(after + delta, after, tail);
		put_le(rec0 + aoff + 4, new_alen, 4);
		memcpy(rec0 + aoff + poff, newpairs, newpairs_len);
		memset(rec0 + aoff + poff + newpairs_len, 0,
		       new_alen - (poff + newpairs_len));
		put_le(rec0 + aoff + 40, bmp.cluster_size, 8);
		put_le(rec0 + aoff + 24, 0, 8); /* highest_vcn = 0 */
		put_le(rec0 + 24, old_in_use + delta, 4);
		memset(rec0 + old_in_use + delta, 0, (size_t)-delta);
		/* Mirror copy: same bytes, fixups redone. */
		rec0m = malloc(bmp.rec_size);
		if (!rec0m)
			goto fail;
		memcpy(rec0m, rec0, bmp.rec_size);
		if (write_record(at0, rec0) != 0) {
			free(rec0m);
			goto fail;
		}
		{
			uint32_t usa = (uint32_t)le_at(rec0m + 4, 2);
			uint32_t nn = (uint32_t)le_at(rec0m + 6, 2);

			for (i = 1; (uint32_t)i < nn && i * 512 <= bmp.rec_size; i++) {
				memcpy(rec0m + usa + 2 * i, rec0m + i * 512 - 2, 2);
				memcpy(rec0m + i * 512 - 2, rec0m + usa, 2);
			}
		}
		if (image_io(rec0m, bmp.rec_size,
			     mirr_lcn * bmp.cluster_size, true) != 0) {
			free(rec0m);
			goto fail;
		}
		free(rec0m);
	}
	/* Write the bitmap back through its runlist. */
	{
		uint32_t poff = (uint32_t)le_at(rec6 + boff + 0x20, 2);
		uint32_t blen = (uint32_t)le_at(rec6 + boff + 4, 4);
		struct srun bruns[64];
		int bn = spairs_decode(rec6 + boff + poff, blen - poff,
					bruns, 64);
		uint64_t done = 0;

		for (i = 0; i < bn && done < bitmap_size; i++) {
			uint64_t want = (uint64_t)bruns[i].len * bmp.cluster_size;

			if (want > bitmap_size - done)
				want = bitmap_size - done;
			if (image_io(bitmap + done, want,
				     (uint64_t)bruns[i].lcn * bmp.cluster_size,
				     true) != 0)
				goto fail;
			done += want;
		}
	}
	free(rec0);
	free(rec6);
	free(bitmap);
	return 0;
fail:
	free(rec0);
	free(rec6);
	free(bitmap);
	return -1;
}

/*
 * Split $MFT's $ATTRIBUTE_LIST from 1 run to 2 runs, on the
 * unmounted image. The list must be non-resident with a single
 * 1-cluster run. On success, *out_lcn is the list's first-run LCN
 * and *out_size its data size. Returns 0 or -1 (CHECK_MSG'd by the
 * caller). Record 0 is written back to $MFT and to its $MFTMirr
 * copy, and the new second cluster is marked used in $Bitmap.
 * Attribute lengths and bytes_in_use stay 8-byte aligned (ntfsck
 * rejects a misaligned "used size").
 */
static int split_attrlist_run(uint64_t *out_lcn, uint64_t *out_size)
{
	uint8_t bs[512];
	uint64_t mirr_lcn;
	uint8_t *rec0 = NULL, *rec6 = NULL, *bitmap = NULL;
	int64_t at0;
	uint32_t aoff, boff;
	struct srun runs[64];
	int n;
	uint64_t data_size, alloc_size, bitmap_size = 0;
	uint64_t d_lcn = 0;
	uint8_t newpairs[64];
	int newpairs_len, oldpairs_len;
	struct srun newruns[2];

	if (read_boot() != 0)
		return -1;
	if (image_io(bs, sizeof(bs), 0, false) != 0)
		return -1;
	mirr_lcn = le_at(bs + 0x38, 8);
	rec0 = malloc(bmp.rec_size);
	rec6 = malloc(bmp.rec_size);
	if (!rec0 || !rec6)
		goto fail;
	at0 = read_record(0, rec0);
	if (at0 < 0)
		goto fail;
	aoff = find_attr(rec0, 0x20);
	if (!aoff || !rec0[aoff + 8])
		goto fail;
	{
		uint32_t poff = (uint32_t)le_at(rec0 + aoff + 0x20, 2);
		uint32_t alen = (uint32_t)le_at(rec0 + aoff + 4, 4);

		oldpairs_len = (int)(alen - poff);
		n = spairs_decode(rec0 + aoff + poff, oldpairs_len, runs, 64);
		data_size = le_at(rec0 + aoff + 48, 8);
		alloc_size = le_at(rec0 + aoff + 40, 8);
	}
	if (n != 1 || runs[0].len != 1 || runs[0].vcn != 0)
		goto fail;
	/* Read $Bitmap (record 6) and find a free cluster far from C. */
	if (read_record(6, rec6) < 0)
		goto fail;
	boff = find_attr(rec6, 0x80);
	if (!boff || !rec6[boff + 8])
		goto fail;
	{
		uint32_t poff = (uint32_t)le_at(rec6 + boff + 0x20, 2);
		uint32_t blen = (uint32_t)le_at(rec6 + boff + 4, 4);
		struct srun bruns[64];
		int bn = spairs_decode(rec6 + boff + poff, blen - poff,
				       bruns, 64);
		int i;
		uint64_t done = 0;

		bitmap_size = le_at(rec6 + boff + 48, 8);
		if (bn < 0)
			goto fail;
		bitmap = malloc(bitmap_size);
		if (!bitmap)
			goto fail;
		for (i = 0; i < bn && done < bitmap_size; i++) {
			uint64_t want = (uint64_t)bruns[i].len * bmp.cluster_size;

			if (want > bitmap_size - done)
				want = bitmap_size - done;
			if (image_io(bitmap + done, want,
				     (uint64_t)bruns[i].lcn * bmp.cluster_size,
				     false) != 0)
				goto fail;
			done += want;
		}
	}
	{
		uint64_t c;

		for (c = bmp.nr_clusters; c-- > 0;) {
			if (!(bitmap[c / 8] & (1u << (c % 8)))) {
				if ((int64_t)c - runs[0].lcn > 100 ||
				    runs[0].lcn - (int64_t)c > 100) {
					d_lcn = c;
					break;
				}
			}
		}
	}
	if (!d_lcn)
		goto fail;
	bitmap[d_lcn / 8] |= (1u << (d_lcn % 8));
	/* New runlist: (C,1) + (D,1). */
	newruns[0].vcn = 0; newruns[0].lcn = runs[0].lcn; newruns[0].len = 1;
	newruns[1].vcn = 1; newruns[1].lcn = (int64_t)d_lcn; newruns[1].len = 1;
	newpairs_len = spairs_encode(newruns, 2, newpairs, sizeof(newpairs));
	if (newpairs_len < 0)
		goto fail;
	{
		uint32_t alen = (uint32_t)le_at(rec0 + aoff + 4, 4);
		uint32_t poff = (uint32_t)le_at(rec0 + aoff + 0x20, 2);
		uint32_t new_alen = (uint32_t)((poff + newpairs_len + 7) & ~7u);
		uint8_t *after = rec0 + aoff + alen;
		uint8_t *rec0m;
		size_t tail;
		int delta = (int)new_alen - (int)alen;
		int i;

		if (delta < 0)
			goto fail;
		tail = (uint32_t)le_at(rec0 + 24, 4) - (aoff + alen);
		memmove(after + delta, after, tail);
		put_le(rec0 + aoff + 4, new_alen, 4);
		memcpy(rec0 + aoff + poff, newpairs, newpairs_len);
		memset(rec0 + aoff + poff + newpairs_len, 0,
		       new_alen - (poff + newpairs_len));
		put_le(rec0 + aoff + 40, alloc_size + bmp.cluster_size, 8);
		put_le(rec0 + aoff + 24, 1, 8); /* highest_vcn = 1 */
		put_le(rec0 + 24, le_at(rec0 + 24, 4) + delta, 4);
		/* Mirror copy: same bytes, fixups redone. */
		rec0m = malloc(bmp.rec_size);
		if (!rec0m)
			goto fail;
		memcpy(rec0m, rec0, bmp.rec_size);
		if (write_record(at0, rec0) != 0) {
			free(rec0m);
			goto fail;
		}
		{
			uint32_t usa = (uint32_t)le_at(rec0m + 4, 2);
			uint32_t nn = (uint32_t)le_at(rec0m + 6, 2);

			for (i = 1; (uint32_t)i < nn && i * 512 <= bmp.rec_size; i++) {
				memcpy(rec0m + usa + 2 * i, rec0m + i * 512 - 2, 2);
				memcpy(rec0m + i * 512 - 2, rec0m + usa, 2);
			}
		}
		if (image_io(rec0m, bmp.rec_size,
			     mirr_lcn * bmp.cluster_size, true) != 0) {
			free(rec0m);
			goto fail;
		}
		free(rec0m);
	}
	/* Write the bitmap back through its runlist. */
	{
		uint32_t poff = (uint32_t)le_at(rec6 + boff + 0x20, 2);
		uint32_t blen = (uint32_t)le_at(rec6 + boff + 4, 4);
		struct srun bruns[64];
		int bn = spairs_decode(rec6 + boff + poff, blen - poff,
				       bruns, 64);
		int i;
		uint64_t done = 0;

		for (i = 0; i < bn && done < bitmap_size; i++) {
			uint64_t want = (uint64_t)bruns[i].len * bmp.cluster_size;

			if (want > bitmap_size - done)
				want = bitmap_size - done;
			if (image_io(bitmap + done, want,
				     (uint64_t)bruns[i].lcn * bmp.cluster_size,
				     true) != 0)
				goto fail;
			done += want;
		}
	}
	*out_lcn = (uint64_t)runs[0].lcn;
	*out_size = data_size;
	free(rec0);
	free(rec6);
	free(bitmap);
	return 0;
fail:
	free(rec0);
	free(rec6);
	free(bitmap);
	return -1;
}

/*
 * Is $MFT's $ATTRIBUTE_LIST non-resident on the unmounted image?
 * Returns 1 (non-resident), 0 (resident) or -1 (cannot tell).
 * ntfs_attrlist_need() returns 1 at the first $MFT extent, but
 * the list can still be resident then -- it only goes
 * non-resident once the base record fills up.
 */
static int mft_list_is_nonresident(void)
{
	uint8_t *rec;
	int64_t at;
	uint32_t a;
	int ret = -1;

	if (read_boot() != 0)
		return -1;
	rec = malloc(bmp.rec_size);
	if (!rec)
		return -1;
	at = read_record(0, rec);
	a = at < 0 ? 0 : find_attr(rec, 0x20);
	if (a)
		ret = rec[a + 8] ? 1 : 0;
	free(rec);
	return ret;
}

/*
 * $MFT's $ATTRIBUTE_LIST allocated size on the unmounted image, or -1.
 * Reads record 0 raw: the non-resident $ATTRIBUTE_LIST record's allocated
 * size is at +40. The reserve's expand is silent (a failed reserve is
 * optional), so this is the only observable of whether the organic
 * reserve fired.
 */
static int64_t mft_list_alloc_size(void)
{
	uint8_t *rec;
	int64_t at;
	uint32_t a;
	int64_t ret = -1;

	if (read_boot() != 0)
		return -1;
	rec = malloc(bmp.rec_size);
	if (!rec)
		return -1;
	at = read_record(0, rec);
	a = at < 0 ? 0 : find_attr(rec, 0x20);
	if (a && rec[a + 8])
		ret = (int64_t)le_at(rec + a + 40, 8);
	free(rec);
	return ret;
}

/*
 * A fragmented 32 MiB fixture without the repack surgery: the volume
 * filled with @ndata files of @ksize_kb KiB, every other deleted, then
 * $MFT grown with empty files until its $ATTRIBUTE_LIST is non-resident.
 * Leaves the image built and the volume unmounted.
 *
 * Two shapes use it. The repack test's (3000 x 8 KiB) leaves 2-cluster
 * holes; the list is ratcheted there by the G30 incremental reserve
 * (round 85) to 24 runs during the build, and build_repack_fixture()
 * collapses it back to 1 run of 1 cluster (4 KiB) before the repack
 * test splits it. The organic-reserve test's (700 x 32 KiB) leaves
 * 8-cluster holes; the list's reserve can fire through the non-contiguous
 * expand there (8 runs of 8 clusters, pairs fit in record 0), which is
 * what the round-57 allocator fix unblocks. The 2-cluster shape cannot
 * serve the organic test: 32 runs of 2 clusters need ~112 bytes of
 * mapping pairs, but record 0 holds only the list, $STANDARD_INFORMATION
 * and $MFT's $DATA -- none movable -- with 80 bytes free, so the expand
 * to 256 KiB fails on pairs space even with a perfect allocator (round
 * 85 probe: the list grows to 224 KiB in 28 runs, then stops -- the
 * G30 incremental fallback recovers that much, no more).
 */
static int build_fragmented_fixture_params(const char *tag, unsigned ndata,
		unsigned ksize_kb)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *mft = NULL;
	int err, need = -22;
	int i, nfiles = 0;
	uint8_t *wbuf;
	char name[32];

	if (make_image(tag, 32) != 0)
		return -1;
	if ((err = mount_rw(&dev, &vol)) != 0)
		return -1;
	if (ntfs_volume_root(vol, &root) != 0)
		goto fail_umount;
	wbuf = malloc(ksize_kb * 1024);
	if (!wbuf)
		goto fail_umount;
	memset(wbuf, 0xAB, ksize_kb * 1024);
	for (i = 0; i < (int)ndata; i++) {
		snprintf(name, sizeof(name), "d%05d", i);
		if (ntfs_create(root, name, 0100644, &f) != 0)
			break;
		if (ntfs_write(f, wbuf, ksize_kb * 1024, 0) != (int)(ksize_kb * 1024)) {
			ntfs_inode_put(f);
			f = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
		nfiles++;
	}
	for (i = 0; i < (int)ndata; i += 2) {
		snprintf(name, sizeof(name), "d%05d", i);
		ntfs_unlink(root, name);
	}
	free(wbuf);
	ntfs_inode_put(root);
	root = NULL;
	umount_vol(dev, vol);
	while (nfiles < 20000) {
		if ((err = mount_rw(&dev, &vol)) != 0)
			return -1;
		if (ntfs_volume_root(vol, &root) != 0)
			goto fail_umount;
		for (i = 0; i < 100 && nfiles < 20000; i++) {
			snprintf(name, sizeof(name), "e%05d", nfiles);
			err = ntfs_create(root, name, 0100644, &f);
			if (err != 0)
				break;
			ntfs_inode_put(f);
			f = NULL;
			nfiles++;
		}
		ntfs_inode_put(root);
		root = NULL;
		umount_vol(dev, vol);
		if ((err = mount_rw(&dev, &vol)) != 0)
			return -1;
		if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0)
			goto fail_umount;
		need = ntfs_attrlist_need_vfs((struct inode *)mft);
		ntfs_inode_put(mft);
		mft = NULL;
		if (need == 1)
			break;
		umount_vol(dev, vol);
	}
	if (need != 1)
		goto fail_umount;
	umount_vol(dev, vol);
	/* need==1 fires at the first $MFT extent, but the list can
	 * still be resident then (it fits while the $DATA pairs are
	 * short). Keep growing until it is actually non-resident:
	 * split_attrlist_run's precondition. With the old allocator
	 * the list went non-resident in the same batch as the first
	 * extent; the tail reserve changes $MFT's growth timing, so
	 * it lags by a few batches. */
	while (nfiles < 20000) {
		int nonres = mft_list_is_nonresident();

		if (nonres == 1)
			break;
		if (nonres < 0)
			return -1;
		if ((err = mount_rw(&dev, &vol)) != 0)
			return -1;
		if (ntfs_volume_root(vol, &root) != 0)
			goto fail_umount;
		for (i = 0; i < 100 && nfiles < 20000; i++) {
			snprintf(name, sizeof(name), "e%05d", nfiles);
			err = ntfs_create(root, name, 0100644, &f);
			if (err != 0)
				break;
			ntfs_inode_put(f);
			f = NULL;
			nfiles++;
		}
		ntfs_inode_put(root);
		root = NULL;
		umount_vol(dev, vol);
	}
	if (mft_list_is_nonresident() != 1)
		return -1;
	return 0;
fail_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (mft)
		ntfs_inode_put(mft);
	umount_vol(dev, vol);
	return -1;
}

static int build_fragmented_fixture(void)
{
	return build_fragmented_fixture_params("repack", 3000, 8);
}

static int build_organic_reserve_fixture(void)
{
	return build_fragmented_fixture_params("reserve-organic", 700, 32);
}

/*
 * G30 (round 85, round 193): the 256 KiB reserve has no incremental
 * fallback.
 *
 * On the 2-cluster-hole fixture the full reserve is unreachable even
 * with a perfect allocator (32 runs need ~112 bytes of mapping pairs,
 * record 0 has 80 free), so without the fallback the list stays at
 * 4 KiB: the expand to 256 KiB fails -ENOSPC on pairs space and the
 * repack fails -ENOSPC on contiguity. With the fallback (one midpoint
 * retry per reserve call, docs/G30-RESERVE-INCREMENTAL-DESIGN.md),
 * the reserve ratchets up across update calls. Round 193 changed the
 * target from the maximum to a doubling of the current allocation
 * (midpoint against the target on -ENOSPC): the ladder is 8, 16, 32,
 * 64, 128 KiB by doubling, then 192 KiB (midpoint of 128 -> 256)
 * and 224 KiB (midpoint of 192 -> 256) — the pairs ceiling on this
 * fixture — and stops there (256 KiB still unreachable). A 160-byte
 * list no longer jumps to 128 KiB in one call (round 192); it
 * reserves 8 KiB first and converges over the update calls that
 * already happen on every $MFT list change.
 *
 * The test drives the ratchet directly through ntfs_attrlist_update_
 * vfs() (the hook the live create path calls) because the fixture
 * build itself may already have ratcheted partway: how far depends on
 * where in the final batch the list went non-resident, so
 * intermediate steps are not asserted exactly — only that each
 * allocation is a doubling-ladder step, non-decreasing, and that 6
 * calls reach the 224 KiB ceiling (28 runs). A 200-file create batch
 * after the ratchet proves the ceiling does not brick $MFT growth
 * (its $DATA pairs spill to extents once record 0 is full; list-data
 * growth inside the preallocation needs no new pairs).
 * Negative control: with the midpoint retry reverted, the fixture
 * stays at 4 KiB and the set assertion fails.
 */
static void test_attrlist_reserve_incremental(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *mft = NULL;
	int64_t alloc;
	int err, runs, prev_runs = -1, call;
	int64_t prev_alloc = -1;
	char name[32];
	/* Round 96, G40c: per-test delta of the IA-bitmap-nonresident
	 * abort counter. Shape C (the $INDEX_ALLOCATION $BITMAP
	 * going non-resident mid-transaction) must stage, not
	 * abort — the delta over this test is 0. */
	unsigned long ia_bitmap_before = ntfs_test_split_aborts_ia_bitmap;
	/* Round 184, F27: per-test delta of the $MFT-list-form-change
	 * abort counter. The list going resident -> non-resident
	 * mid-transaction must stage, not abort — delta 0. */
	unsigned long list_form_before = ntfs_test_split_aborts_list_form;

	if (build_fragmented_fixture_params("reserve-incremental", 3000, 8) != 0) {
		CHECK_MSG(false, "reserve-incremental fixture build failed");
		goto out;
	}
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
		CHECK_MSG(false, "iget $MFT failed");
		goto out_umount;
	}
	/* Drive the ratchet: 6 update calls (6 suffice from the 8 KiB
	 * the build ends at at the earliest: 16, 32, 64, 128, 192,
	 * 224 KiB). The build may already have ratcheted partway, so
	 * each observed allocation must be one of the doubling-ladder
	 * steps and non-decreasing; the run count is non-decreasing
	 * and bounded by the 28-run ceiling.
	 */
	for (call = 0; call < 6; call++) {
		err = ntfs_attrlist_update_vfs((struct inode *)mft);
		CHECK_MSG(err == 0, "update call %d: %d", call, err);
		if (err != 0)
			goto out_umount;
		alloc = ntfs_attrlist_alloc_size_vfs((struct inode *)mft);
		runs = ntfs_attrlist_run_count_vfs((struct inode *)mft);
		printf("reserve-incremental: call %d alloc=%lld runs=%d\n",
		       call, (long long)alloc, runs);
		CHECK_MSG(alloc == 8 * 1024 || alloc == 16 * 1024 ||
			  alloc == 32 * 1024 || alloc == 64 * 1024 ||
			  alloc == 128 * 1024 || alloc == 192 * 1024 ||
			  alloc == 224 * 1024,
			  "call %d alloc %lld, want doubling-ladder step",
			  call, (long long)alloc);
		CHECK_MSG(prev_alloc < 0 || alloc >= prev_alloc,
			  "call %d alloc %lld < previous %lld", call,
			  (long long)alloc, (long long)prev_alloc);
		prev_alloc = alloc;
		CHECK_MSG(runs >= 1 && runs <= 28,
			  "call %d runs %d, want 1..28", call, runs);
		CHECK_MSG(prev_runs < 0 || runs >= prev_runs,
			  "call %d runs %d < previous %d", call, runs, prev_runs);
		prev_runs = runs;
	}
	CHECK_MSG(alloc == 224 * 1024,
		  "list allocated %lld after ratchet, want 229376",
		  (long long)alloc);
	CHECK_MSG(runs == 28, "list runs %d, want 28 (pairs ceiling)",
		  runs);
	/* The list data must be intact: files stay lookup-able. */
	if (ntfs_volume_root(vol, &root) != 0) {
		CHECK_MSG(false, "root?");
		goto out_umount;
	}
	CHECK(ntfs_lookup(root, "d00001", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_lookup(root, "e03000", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
	/* Post-ratchet creates must succeed: the ceiling must not brick
	 * $MFT growth (the free-record pool is exhausted by the fixture
	 * build, so these grow $MFT past its end). */
	for (call = 0; call < 200; call++) {
		snprintf(name, sizeof(name), "g%05d", call);
		err = ntfs_create(root, name, 0100644, &f);
		CHECK_MSG(err == 0, "post-ratchet create %d: %d", call, err);
		if (err != 0)
			goto out_umount;
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_lookup(root, "g00000", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_lookup(root, "g00199", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (mft)
		ntfs_inode_put(mft);
	umount_vol(dev, vol);
	alloc = mft_list_alloc_size();
	printf("reserve-incremental: list allocated %lld\n", (long long)alloc);
	CHECK_MSG(alloc == 128 * 1024 || alloc == 192 * 1024 ||
		  alloc == 224 * 1024,
		  "list allocated %lld after incremental reserve, want 131072/196608/229376",
		  (long long)alloc);
	check_image("reserve-incremental");
out:
	/* Round 96, G40c: shape C must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_ia_bitmap == ia_bitmap_before,
		  "ia-bitmap split aborts %lu, want 0 (shape C must stage)",
		  ntfs_test_split_aborts_ia_bitmap - ia_bitmap_before);
	/* Round 184, F27: the list form change must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_list_form == list_form_before,
		  "list-form split aborts %lu, want 0 (form change must stage)",
		  ntfs_test_split_aborts_list_form - list_form_before);
	drop_image();
	printf("test_attrlist_reserve_incremental\n");
}

/*
 * Round 193: G30 reserve sizing — small lists reserve proportionally
 * less. The incremental test above starts from the build's already
 * ratcheted state, so it cannot pin the first-call jump: collapse
 * the fixture list back to 1 run (4 KiB, the 160-byte list from the
 * round-85 fixture) and drive the reserve from there. One update
 * call must allocate 2 clusters (8192), not 32 (131072, the round-192
 * figure); 7 further calls must converge to the same 224 KiB ceiling
 * (28 runs). The first-call pin is the discriminator: on the pre-fix
 * tree the call jumps straight to the 128 KiB midpoint. Growth
 * behaviour is pinned the same way as the incremental test: 200
 * post-ratchet creates must succeed and the image must be ntfsck
 * clean.
 */
static void test_attrlist_reserve_small_list(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *mft = NULL;
	int64_t alloc;
	int err, runs, prev_runs = -1, call;
	int64_t prev_alloc = -1;
	char name[32];
	/* Round 96, G40c: per-test delta of the IA-bitmap-nonresident
	 * abort counter. Shape C (the $INDEX_ALLOCATION $BITMAP
	 * going non-resident mid-transaction) must stage, not
	 * abort — the delta over this test is 0. */
	unsigned long ia_bitmap_before = ntfs_test_split_aborts_ia_bitmap;
	/* Round 184, F27: per-test delta of the $MFT-list-form-change
	 * abort counter. The list going resident -> non-resident
	 * mid-transaction must stage, not abort — delta 0. */
	unsigned long list_form_before = ntfs_test_split_aborts_list_form;

	if (build_fragmented_fixture_params("reserve-small-list", 3000, 8) != 0) {
		CHECK_MSG(false, "reserve-small-list fixture build failed");
		goto out;
	}
	if (collapse_attrlist_runs() != 0) {
		CHECK_MSG(false, "collapse_attrlist_runs failed");
		goto out;
	}
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
		CHECK_MSG(false, "iget $MFT failed");
		goto out_umount;
	}
	/* The collapsed state: 1 run, 4 KiB, 160 bytes of list data. */
	alloc = ntfs_attrlist_alloc_size_vfs((struct inode *)mft);
	runs = ntfs_attrlist_run_count_vfs((struct inode *)mft);
	CHECK_MSG(alloc == 4 * 1024, "collapsed list alloc %lld, want 4096",
		  (long long)alloc);
	CHECK_MSG(runs == 1, "collapsed list runs %d, want 1", runs);
	if (alloc != 4 * 1024 || runs != 1)
		goto out_umount;
	prev_alloc = alloc;
	prev_runs = runs;
	/* Drive the ratchet from 4 KiB: 8 calls reach the ceiling
	 * (8, 16, 32, 64, 128, 192, 224 KiB). The first call is the
	 * discriminator: doubling gives 8192, the old midpoint
	 * sizing gave 131072.
	 */
	for (call = 0; call < 8; call++) {
		err = ntfs_attrlist_update_vfs((struct inode *)mft);
		CHECK_MSG(err == 0, "update call %d: %d", call, err);
		if (err != 0)
			goto out_umount;
		alloc = ntfs_attrlist_alloc_size_vfs((struct inode *)mft);
		runs = ntfs_attrlist_run_count_vfs((struct inode *)mft);
		printf("reserve-small-list: call %d alloc=%lld runs=%d\n",
		       call, (long long)alloc, runs);
		if (call == 0)
			CHECK_MSG(alloc == 8 * 1024,
				  "first update alloc %lld, want 8192 (2 clusters, not 131072)",
				  (long long)alloc);
		CHECK_MSG(alloc == 8 * 1024 || alloc == 16 * 1024 ||
			  alloc == 32 * 1024 || alloc == 64 * 1024 ||
			  alloc == 128 * 1024 || alloc == 192 * 1024 ||
			  alloc == 224 * 1024,
			  "call %d alloc %lld, want doubling-ladder step",
			  call, (long long)alloc);
		CHECK_MSG(prev_alloc < 0 || alloc >= prev_alloc,
			  "call %d alloc %lld < previous %lld", call,
			  (long long)alloc, (long long)prev_alloc);
		prev_alloc = alloc;
		CHECK_MSG(runs >= 1 && runs <= 28,
			  "call %d runs %d, want 1..28", call, runs);
		CHECK_MSG(prev_runs < 0 || runs >= prev_runs,
			  "call %d runs %d < previous %d", call, runs, prev_runs);
		prev_runs = runs;
	}
	CHECK_MSG(alloc == 224 * 1024,
		  "list allocated %lld after ratchet, want 229376",
		  (long long)alloc);
	CHECK_MSG(runs == 28, "list runs %d, want 28 (pairs ceiling)",
		  runs);
	/* The list data must be intact: files stay lookup-able. */
	if (ntfs_volume_root(vol, &root) != 0) {
		CHECK_MSG(false, "root?");
		goto out_umount;
	}
	CHECK(ntfs_lookup(root, "d00001", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_lookup(root, "e03000", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
	/* Post-ratchet creates must succeed: the ceiling must not brick
	 * $MFT growth (the free-record pool is exhausted by the fixture
	 * build, so these grow $MFT past its end). */
	for (call = 0; call < 200; call++) {
		snprintf(name, sizeof(name), "g%05d", call);
		err = ntfs_create(root, name, 0100644, &f);
		CHECK_MSG(err == 0, "post-ratchet create %d: %d", call, err);
		if (err != 0)
			goto out_umount;
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_lookup(root, "g00000", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_lookup(root, "g00199", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (mft)
		ntfs_inode_put(mft);
	umount_vol(dev, vol);
	alloc = mft_list_alloc_size();
	printf("reserve-small-list: list allocated %lld\n", (long long)alloc);
	CHECK_MSG(alloc == 224 * 1024,
		  "list allocated %lld after small-list reserve, want 229376",
		  (long long)alloc);
	check_image("reserve-small-list");
out:
	/* Round 96, G40c: shape C must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_ia_bitmap == ia_bitmap_before,
		  "ia-bitmap split aborts %lu, want 0 (shape C must stage)",
		  ntfs_test_split_aborts_ia_bitmap - ia_bitmap_before);
	/* Round 184, F27: the list form change must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_list_form == list_form_before,
		  "list-form split aborts %lu, want 0 (form change must stage)",
		  ntfs_test_split_aborts_list_form - list_form_before);
	drop_image();
	printf("test_attrlist_reserve_small_list\n");
}

/*
 * Build the repack fixture: the fragmented fixture above, then split the
 * list into 2 runs by raw surgery. Leaves the image unmounted. Returns 0
 * on success and fills *out_lcn (the list's first-run LCN) and *out_size
 * (its data size).
 */
static int build_repack_fixture(uint64_t *out_lcn, uint64_t *out_size)
{
	if (build_fragmented_fixture() != 0)
		return -1;
	if (collapse_attrlist_runs() != 0)
		return -1;
	if (split_attrlist_run(out_lcn, out_size) != 0)
		return -1;
	return 0;
}

/*
 * Upstream b1d732e62a5b: $MFT/$ATTRIBUTE_LIST repack. The fixture's
 * list is fragmented into 2 runs by surgery; the repack must merge
 * it back into 1 run, with the list data intact and ntfsck clean.
 * build_repack_fixture() first collapses the G30-ratcheted list
 * (24 runs, round 85) back to 1 run (collapse_attrlist_runs), which
 * the surgery then splits -- the surgery's 1-run precondition.
 * The repack is driven directly through the test hook (rather than
 * through the reserve path) because the reserve's 64-cluster
 * contiguous request can never be satisfied on a fragmented volume:
 * the allocator returns the first free run, a 2-cluster hole, so
 * the repack fails -ENOSPC and the reserve treats it as optional.
 * With min_alloc_size equal to the list data size, the repack needs
 * only max(old_alloc, data_size) clusters -- satisfied by that
 * same 2-cluster hole -- so this test discriminates: without the
 * repack the hook does not exist and the test cannot pass.
 */
static void test_attrlist_repack(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *mft = NULL;
	uint64_t list_lcn = 0, list_size = 0;
	int err, runs;
	/* Round 96, G40c: per-test delta of the IA-bitmap-nonresident
	 * abort counter (shape C must stage, not abort — delta 0). */
	unsigned long ia_bitmap_before = ntfs_test_split_aborts_ia_bitmap;
	/* Round 184, F27: per-test delta of the $MFT-list-form-change
	 * abort counter. The list going resident -> non-resident
	 * mid-transaction must stage, not abort — delta 0. */
	unsigned long list_form_before = ntfs_test_split_aborts_list_form;

	if (build_repack_fixture(&list_lcn, &list_size) != 0) {
		CHECK_MSG(false, "repack fixture build failed");
		goto out;
	}
	CHECK_MSG(list_size > 0, "fixture list size 0");
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
		CHECK_MSG(false, "iget $MFT failed");
		goto out_umount;
	}
	runs = ntfs_attrlist_run_count_vfs((struct inode *)mft);
	CHECK_MSG(runs == 2, "fixture list runs %d, want 2", runs);
	if (runs != 2)
		goto out_umount;
	err = ntfs_attrlist_repack_vfs((struct inode *)mft, (s64)list_size);
	CHECK_MSG(err == 0, "repack returned %d", err);
	if (err != 0)
		goto out_umount;
	runs = ntfs_attrlist_run_count_vfs((struct inode *)mft);
	CHECK_MSG(runs == 1, "list runs after repack %d, want 1", runs);
	ntfs_inode_put(mft);
	mft = NULL;
	/* The list data must be intact: files stay lookup-able. */
	if (ntfs_volume_root(vol, &root) != 0) {
		CHECK_MSG(false, "root?");
		goto out_umount;
	}
	CHECK(ntfs_lookup(root, "d00001", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_lookup(root, "e03000", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (mft)
		ntfs_inode_put(mft);
	umount_vol(dev, vol);
	check_image("repack");
out:
	/* Round 96, G40c: shape C must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_ia_bitmap == ia_bitmap_before,
		  "ia-bitmap split aborts %lu, want 0 (shape C must stage)",
		  ntfs_test_split_aborts_ia_bitmap - ia_bitmap_before);
	/* Round 184, F27: the list form change must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_list_form == list_form_before,
		  "list-form split aborts %lu, want 0 (form change must stage)",
		  ntfs_test_split_aborts_list_form - list_form_before);
	drop_image();
	printf("test_attrlist_repack\n");
}

/*
 * Round 57 (sweep A3): the repack's organic reserve trigger. The fixture
 * is built entirely by creating files (700 x 32 KiB, every other deleted,
 * then $MFT grown with empties until the list is non-resident); every
 * list update along the way tries the reserve step
 * (ntfs_attrlist_update_locked: expand the list to 256 KiB, repack on
 * -ENOSPC). The free space is 8-cluster holes with no run of 64 anywhere,
 * so the expand's contiguous attempt returns a short run and is discarded,
 * and the reserve can only fire through the non-contiguous retry -- the
 * path the allocator page-skip broke (it collected one run per bitmap
 * page and failed -ENOSPC). The list must reach 256 KiB, in more than
 * one run (a single run would mean the contiguous path did it, which
 * cannot happen here). Before the fix it stays 4 KiB -- the reserve fails
 * silently both ways -- so the test fails. Files stay lookup-able and
 * ntfsck is clean.
 *
 * The 2-cluster-hole fixture cannot serve here: 32 runs of 2 clusters
 * need ~112 bytes of mapping pairs, but record 0 holds only the list,
 * $STANDARD_INFORMATION and $MFT's $DATA -- none movable -- with 80
 * bytes free, so the expand to 256 KiB fails on pairs space even with a
 * perfect allocator (round 85 probe: the list grows to 224 KiB in 28
 * runs, then stops -- the G30 incremental fallback recovers that much,
 * and the incremental-reserve test pins it).
 */
static void test_attrlist_reserve_organic(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *mft = NULL;
	int64_t alloc;
	int64_t prev_alloc;
	int err, runs, call;
	/* Round 94, G40a: per-test delta of the root-moved abort
	 * counter. Shape A (the $INDEX_ROOT relocating
	 * mid-transaction) must stage, not abort — the delta over
	 * this test is 0. Shapes B/C still abort and are counted by
	 * the general ntfs_test_split_aborts counter, not here. */
	unsigned long root_moved_before = ntfs_test_split_aborts_root_moved;
	/* Round 95, G40b: per-test delta of the IA-segment-moved abort
	 * counter. Shape B (the $INDEX_ALLOCATION's last segment
	 * appending to a fresh record or shrinking away
	 * mid-transaction) must stage, not abort — the delta over
	 * this test is 0. Shape C still aborts and is counted by
	 * the general ntfs_test_split_aborts counter, not here. */
	unsigned long ia_segment_before = ntfs_test_split_aborts_ia_segment;
	/* Round 96, G40c: per-test delta of the IA-bitmap-nonresident
	 * abort counter. Shape C (the $INDEX_ALLOCATION $BITMAP
	 * going non-resident mid-transaction) must stage, not
	 * abort — the delta over this test is 0. */
	unsigned long ia_bitmap_before = ntfs_test_split_aborts_ia_bitmap;
	/* Round 184, F27: per-test delta of the $MFT-list-form-change
	 * abort counter. The list going resident -> non-resident
	 * mid-transaction must stage, not abort — delta 0. */
	unsigned long list_form_before = ntfs_test_split_aborts_list_form;

	if (build_organic_reserve_fixture() != 0) {
		CHECK_MSG(false, "reserve-organic fixture build failed");
		goto out;
	}
	/* Round 193: the build makes exactly one reserve call after
	 * the list goes non-resident (the converting call), so the
	 * build ends at the first doubling step, 8 KiB — the old
	 * sizing jumped straight to the 256 KiB maximum in that one
	 * call. Drive the ratchet below to prove the organic fixture
	 * still converges to the full reserve.
	 */
	alloc = mft_list_alloc_size();
	CHECK_MSG(alloc == 8 * 1024 || alloc == 16 * 1024 ||
		  alloc == 32 * 1024 || alloc == 64 * 1024 ||
		  alloc == 128 * 1024 || alloc == 256 * 1024,
		  "list allocated %lld after organic growth, want doubling-ladder step",
		  (long long)alloc);
	if (alloc != 8 * 1024 && alloc != 16 * 1024 &&
	    alloc != 32 * 1024 && alloc != 64 * 1024 &&
	    alloc != 128 * 1024 && alloc != 256 * 1024)
		goto out;
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
		CHECK_MSG(false, "iget $MFT failed");
		goto out_umount;
	}
	/* Drive the ratchet to the full reserve: 6 calls suffice
	 * from 8 KiB (16, 32, 64, 128, 256 KiB). On this
	 * unfragmented volume the 256 KiB expand succeeds, unlike
	 * the 2-cluster-hole fixture's 224 KiB pairs ceiling. */
	for (call = 0; call < 6; call++) {
		prev_alloc = ntfs_attrlist_alloc_size_vfs((struct inode *)mft);
		err = ntfs_attrlist_update_vfs((struct inode *)mft);
		CHECK_MSG(err == 0, "update call %d: %d", call, err);
		if (err != 0)
			goto out_umount;
		alloc = ntfs_attrlist_alloc_size_vfs((struct inode *)mft);
		printf("reserve-organic: call %d alloc=%lld\n",
		       call, (long long)alloc);
		CHECK_MSG(alloc == 8 * 1024 || alloc == 16 * 1024 ||
			  alloc == 32 * 1024 || alloc == 64 * 1024 ||
			  alloc == 128 * 1024 || alloc == 256 * 1024,
			  "call %d alloc %lld, want doubling-ladder step",
			  call, (long long)alloc);
		CHECK_MSG(alloc >= prev_alloc,
			  "call %d alloc %lld < previous %lld", call,
			  (long long)alloc, (long long)prev_alloc);
	}
	CHECK_MSG(alloc == 256 * 1024,
		  "list allocated %lld after organic ratchet, want 262144",
		  (long long)alloc);
	runs = ntfs_attrlist_run_count_vfs((struct inode *)mft);
	CHECK_MSG(runs > 1, "list runs %d, want > 1 (non-contiguous reserve)",
		  runs);
	ntfs_inode_put(mft);
	mft = NULL;
	/* The list data must be intact: files stay lookup-able. */
	if (ntfs_volume_root(vol, &root) != 0) {
		CHECK_MSG(false, "root?");
		goto out_umount;
	}
	CHECK(ntfs_lookup(root, "d00001", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_lookup(root, "e03000", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (mft)
		ntfs_inode_put(mft);
	umount_vol(dev, vol);
	check_image("reserve-organic");
out:
	/* Round 94, G40a: shape A must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_root_moved == root_moved_before,
		  "root-moved split aborts %lu, want 0 (shape A must stage)",
		  ntfs_test_split_aborts_root_moved - root_moved_before);
	/* Round 95, G40b: shape B must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_ia_segment == ia_segment_before,
		  "ia-segment split aborts %lu, want 0 (shape B must stage)",
		  ntfs_test_split_aborts_ia_segment - ia_segment_before);
	/* Round 96, G40c: shape C must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_ia_bitmap == ia_bitmap_before,
		  "ia-bitmap split aborts %lu, want 0 (shape C must stage)",
		  ntfs_test_split_aborts_ia_bitmap - ia_bitmap_before);
	/* Round 184, F27: the list form change must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_list_form == list_form_before,
		  "list-form split aborts %lu, want 0 (form change must stage)",
		  ntfs_test_split_aborts_list_form - list_form_before);
	drop_image();
	printf("test_attrlist_reserve_organic\n");
}

/* A device whose writes of one exact buffer fail while armed. */
static const struct ntfs_bdev_ops *wreal_ops;
static struct ntfs_bdev_ops wfaulty_ops;
static struct {
	bool armed;
	const uint8_t *match;
	size_t match_len;
	int fired;
} wfault;

static ssize_t faulty_pwrite(struct ntfs_bdev *d, const void *b, size_t c,
			     u64 o)
{
	/* Prefix match: the repack's sync pwrite goes through a bio,
	 * which writes a whole cluster (the folio), not just the list
	 * data -- so the count is the cluster size, while the buffer
	 * starts with the list data. */
	if (wfault.armed && c >= wfault.match_len &&
	    memcmp(b, wfault.match, wfault.match_len) == 0) {
		wfault.fired++;
		return -EIO;
	}
	return wreal_ops->pwrite(d, b, c, o);
}

static int mount_faulty_pwrite(struct ntfs_bdev **dev, ntfs_volume_t **vol)
{
	int err;

	memset(&wfault, 0, sizeof(wfault));
	*dev = ntfs_bdev_open_path(img, false);
	if (!*dev)
		return -ENOENT;
	wreal_ops = (*dev)->ops;
	wfaulty_ops = *wreal_ops;
	wfaulty_ops.pwrite = faulty_pwrite;
	(*dev)->ops = &wfaulty_ops;
	err = ntfs_mount(*dev, &RW_OPTS, vol);
	if (err)
		ntfs_bdev_close(*dev);
	return err;
}

/*
 * The repack's data write must not be silently ignored (upstream
 * b1d732e62a5b, inode.c hunk: check submit_bio_wait in the sync
 * pwrite). The fixture's list data is read from the image raw, and
 * the faulty pwrite fails exactly the repack's data pwrite (content
 * match on the whole list-data buffer). The repack must return an
 * error and restore the old runlist: run count stays 2, data
 * intact, ntfsck clean. Negative control: with the inode.c bio
 * hunk reverted, the failed pwrite is ignored, the pairs are
 * published for the unpopulated run and the old runs are freed, so
 * the list reads back as zeros and ntfsck must fail.
 */
static void test_attrlist_repack_write_fail(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *mft = NULL;
	uint64_t list_lcn = 0, list_size = 0;
	uint8_t *list_data = NULL;
	int err, runs;
	/* Round 96, G40c: per-test delta of the IA-bitmap-nonresident
	 * abort counter (shape C must stage, not abort — delta 0). */
	unsigned long ia_bitmap_before = ntfs_test_split_aborts_ia_bitmap;
	/* Round 184, F27: per-test delta of the $MFT-list-form-change
	 * abort counter. The list going resident -> non-resident
	 * mid-transaction must stage, not abort — delta 0. */
	unsigned long list_form_before = ntfs_test_split_aborts_list_form;

	if (build_repack_fixture(&list_lcn, &list_size) != 0) {
		CHECK_MSG(false, "repack fixture build failed");
		goto out;
	}
	CHECK_MSG(list_size > 0, "fixture list size 0");
	/* Read the list data from the image raw (first run's LCN). */
	if (read_boot() != 0) {
		CHECK_MSG(false, "read_boot failed");
		goto out;
	}
	list_data = malloc(list_size);
	if (!list_data) {
		CHECK_MSG(false, "malloc list data");
		goto out;
	}
	if (image_io(list_data, list_size, list_lcn * bmp.cluster_size,
		     false) != 0) {
		CHECK_MSG(false, "read list data failed");
		goto out;
	}
	if ((err = mount_faulty_pwrite(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
		CHECK_MSG(false, "iget $MFT failed");
		goto out_umount;
	}
	runs = ntfs_attrlist_run_count_vfs((struct inode *)mft);
	CHECK_MSG(runs == 2, "fixture list runs %d, want 2", runs);
	if (runs != 2)
		goto out_umount;
	/* Arm the fault only around the repack call. */
	wfault.match = list_data;
	wfault.match_len = list_size;
	wfault.armed = true;
	err = ntfs_attrlist_repack_vfs((struct inode *)mft, (s64)list_size);
	wfault.armed = false;
	CHECK_MSG(err != 0, "repack with failed pwrite returned 0");
	CHECK_MSG(wfault.fired == 1, "faulty pwrite fired %d times, want 1",
		  wfault.fired);
	runs = ntfs_attrlist_run_count_vfs((struct inode *)mft);
	CHECK_MSG(runs == 2, "list runs after failed repack %d, want 2", runs);
	ntfs_inode_put(mft);
	mft = NULL;
	/* The list data must be intact: files stay lookup-able. */
	if (ntfs_volume_root(vol, &root) != 0) {
		CHECK_MSG(false, "root?");
		goto out_umount;
	}
	CHECK(ntfs_lookup(root, "d00001", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK(ntfs_lookup(root, "e03000", &f) == 0);
	if (f) {
		ntfs_inode_put(f);
		f = NULL;
	}
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (mft)
		ntfs_inode_put(mft);
	umount_vol(dev, vol);
	check_image("repack");
out:
	free(list_data);
	/* Round 96, G40c: shape C must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_ia_bitmap == ia_bitmap_before,
		  "ia-bitmap split aborts %lu, want 0 (shape C must stage)",
		  ntfs_test_split_aborts_ia_bitmap - ia_bitmap_before);
	/* Round 184, F27: the list form change must stage (delta 0). */
	CHECK_MSG(ntfs_test_split_aborts_list_form == list_form_before,
		  "list-form split aborts %lu, want 0 (form change must stage)",
		  ntfs_test_split_aborts_list_form - list_form_before);
	drop_image();
	printf("test_attrlist_repack_write_fail\n");
}

/*
 * Round 56 (sweep A2): mapping the whole runlist of a resident
 * attribute must succeed. A resident attribute has no clusters and
 * no mapping pairs; without the guard, ntfs_attr_map_whole_runlist()
 * handed the resident record to ntfs_mapping_pairs_decompress(),
 * which parsed the record header as pairs, reported "Missing length
 * entry / Invalid length in mapping pairs array" and remounted a
 * healthy volume read-only (128 MB repro: $MFT $DATA growth past
 * ~69600 files, when the $ATTRIBUTE_LIST went resident in record 0).
 * The tiny file's $DATA here is resident, so it exercises the same
 * path deterministically.
 *
 * Negative control: without the fix the map call returns -EIO and
 * the follow-up create fails -EROFS (the volume was remounted
 * read-only by the false corruption report).
 */
static void test_map_resident_attr(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *f2 = NULL;
	int err;

	if (make_image("resmap", 16) != 0)
		return;
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		CHECK_MSG(false, "root?");
		goto out_umount;
	}
	/* Tiny file: $DATA stays resident. */
	if ((err = ntfs_create(root, "tiny", 0100644, &f)) != 0) {
		CHECK_MSG(false, "create tiny: %d", err);
		goto out_umount;
	}
	if (ntfs_write(f, "resident", 8, 0) != 8) {
		CHECK_MSG(false, "write tiny failed");
		goto out_umount;
	}
	/* Mapping a resident attribute must succeed: no runlist to map. */
	err = ntfs_attr_map_whole_runlist_vfs((struct inode *)f, AT_DATA);
	CHECK_MSG(err == 0, "map resident $DATA returned %d", err);
	if (err != 0)
		goto out_umount;
	ntfs_inode_put(f);
	f = NULL;
	/* The volume must still be read-write (no spurious remount). */
	if ((err = ntfs_create(root, "tiny2", 0100644, &f2)) != 0) {
		CHECK_MSG(false, "create tiny2 after resident map: %d", err);
		goto out_umount;
	}
	ntfs_inode_put(f2);
	f2 = NULL;
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (f2)
		ntfs_inode_put(f2);
	if (root)
		ntfs_inode_put(root);
	umount_vol(dev, vol);
	check_image("resmap");
out:
	drop_image();
	printf("test_map_resident_attr\n");
}

/* ====================================================================== */
/* 7. Dynamic MFT tail reservation (round 52, upstream 6d8c197c9992)     */
/* ====================================================================== */

/*
 * Upstream 6d8c197c9992: the $MFT allocator keeps an in-memory
 * reserve of up to 4 initialized records at the $MFT tail for
 * $MFT metadata extents; normal allocation skips it.
 *
 * On a fresh 16 MB image (cluster 4096, record 1024) $MFT has
 * 28 allocated / 27 initialized records, records 0-15 and 24-26
 * in use, 16-23 and 27+ free. The first create takes record 27
 * and, the reserve being empty, initializes through 31 and
 * reserves [28, 32). The next creates skip the reserve (32, 33,
 * ...). A hook call on a fresh image instead seeds the reserve
 * from the free run at 16: [17, 20).
 *
 * Negative control: without the port, the hook does not exist
 * (link failure) and the first create takes record 64, the
 * second 65 -- the reserve never exists and nothing is skipped.
 */
static void test_mft_tail_reserve(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *mft = NULL;
	s64 pos = -1, end = -1;
	uint64_t ino;
	int err;

	/* Part 1: tail growth creates the reserve; normal creates skip it. */
	if (make_image("tailres", 16) != 0)
		return;
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	if (!root)
		goto out_umount;
	if (ntfs_create(root, "first", 0100644, &f) != 0) {
		CHECK_MSG(false, "create first failed");
		goto out_umount;
	}
	ino = ntfs_inode_number(f);
	CHECK_MSG(ino == 27, "first file got record %" PRIu64 ", want 27", ino);
	ntfs_inode_put(f);
	f = NULL;
	if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
		CHECK_MSG(false, "iget $MFT failed");
		goto out_umount;
	}
	err = ntfs_mft_reserve_vfs((struct inode *)mft, &pos, &end);
	CHECK_MSG(err == 0, "reserve hook failed: %d", err);
	CHECK_MSG(pos == 28 && end == 32,
		  "reserve after first create [%lld, %lld), want [28, 32)",
		  (long long)pos, (long long)end);
	ntfs_inode_put(mft);
	mft = NULL;
	if (ntfs_create(root, "second", 0100644, &f) != 0) {
		CHECK_MSG(false, "create second failed");
		goto out_umount;
	}
	ino = ntfs_inode_number(f);
	CHECK_MSG(ino == 32, "second file got record %" PRIu64 ", want 32 (reserve 28-31 skipped)", ino);
	ntfs_inode_put(f);
	f = NULL;
	if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
		CHECK_MSG(false, "iget $MFT failed");
		goto out_umount;
	}
	err = ntfs_mft_reserve_vfs((struct inode *)mft, &pos, &end);
	CHECK_MSG(err == 0, "reserve hook failed: %d", err);
	CHECK_MSG(pos == 28 && end == 32,
		  "reserve after second create [%lld, %lld), want [28, 32)",
		  (long long)pos, (long long)end);
	ntfs_inode_put(mft);
	mft = NULL;
	if (ntfs_create(root, "third", 0100644, &f) != 0) {
		CHECK_MSG(false, "create third failed");
		goto out_umount;
	}
	ino = ntfs_inode_number(f);
	CHECK_MSG(ino == 33, "third file got record %" PRIu64 ", want 33", ino);
	ntfs_inode_put(f);
	f = NULL;
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (mft)
		ntfs_inode_put(mft);
	umount_vol(dev, vol);
	check_image("tailres");
out:
	drop_image();

	/* Part 2: on a fresh image the hook seeds the reserve from the
	 * free run at 16, and normal allocation leaves it alone. */
	if (make_image("tailseed", 16) != 0)
		return;
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out2;
	}
	if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
		CHECK_MSG(false, "iget $MFT failed");
		goto out2_umount;
	}
	err = ntfs_mft_reserve_vfs((struct inode *)mft, &pos, &end);
	CHECK_MSG(err == 0, "reserve hook failed: %d", err);
	CHECK_MSG(pos == 17 && end == 20,
		  "reserve seeded from free run [%lld, %lld), want [17, 20)",
		  (long long)pos, (long long)end);
	ntfs_inode_put(mft);
	mft = NULL;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	if (!root)
		goto out2_umount;
	if (ntfs_create(root, "first", 0100644, &f) != 0) {
		CHECK_MSG(false, "create first failed");
		goto out2_umount;
	}
	ino = ntfs_inode_number(f);
	CHECK_MSG(ino == 27, "first file got record %" PRIu64 ", want 27", ino);
	ntfs_inode_put(f);
	f = NULL;
	if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
		CHECK_MSG(false, "iget $MFT failed");
		goto out2_umount;
	}
	err = ntfs_mft_reserve_vfs((struct inode *)mft, &pos, &end);
	CHECK_MSG(err == 0, "reserve hook failed: %d", err);
	CHECK_MSG(pos == 17 && end == 20,
		  "reserve after first create [%lld, %lld), want [17, 20)",
		  (long long)pos, (long long)end);
	ntfs_inode_put(mft);
	mft = NULL;
out2_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (mft)
		ntfs_inode_put(mft);
	umount_vol(dev, vol);
	check_image("tailseed");
out2:
	drop_image();
	printf("test_mft_tail_reserve\n");
}

/*
 * Upstream 6d8c197c9992: $MFT metadata extent allocations consume
 * the tail reserve in order, and freeing the record just before
 * the reserve rewinds it.
 *
 * On a fresh 16 MB image the reserve hook seeds [17, 20) from the
 * free run at 16. Three probe allocations (real $MFT extent
 * records, freed again afterwards) must take the reserve head in
 * order -- 17, 18, 19 -- with the hook reporting the reserve
 * advanced by one each time. Once the reserve is empty the probe
 * falls back to the bitmap scan and takes record 16. Freeing in
 * reverse order rewinds the reserve step by step (19, then 18,
 * then 17); freeing 16 (not adjacent to the reserve) does not
 * rewind it.
 *
 * Negative control: without the port there is no reserve and no
 * probe hook; the probe allocation takes the first free record
 * >= 16 (16) every time (after each free).
 */
static void test_mft_reserve_consume(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *mft = NULL;
	s64 pos = -1, end = -1, rec = -1;
	s64 held[4];
	int nheld = 0;
	int err, i;

	if (make_image("resconsume", 16) != 0)
		return;
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
		CHECK_MSG(false, "iget $MFT failed");
		goto out_umount;
	}
	/* Seed the reserve from the free run at 16. */
	err = ntfs_mft_reserve_vfs((struct inode *)mft, &pos, &end);
	CHECK_MSG(err == 0, "reserve hook failed: %d", err);
	CHECK_MSG(pos == 17 && end == 20,
		  "reserve seeded [%lld, %lld), want [17, 20)",
		  (long long)pos, (long long)end);
	/* Consume the reserve in order; the fourth probe falls back
	 * to the bitmap scan (record 16). */
	{
		static const s64 want_rec[] = { 17, 18, 19, 16 };
		static const s64 want_pos[] = { 18, 19, 20, 20 };

		for (i = 0; i < 4; i++) {
			err = ntfs_mft_extent_alloc_vfs((struct inode *)mft, &rec);
			CHECK_MSG(err == 0, "probe alloc %d failed: %d", i, err);
			if (err != 0)
				goto out_umount;
			CHECK_MSG(rec == want_rec[i],
				  "probe alloc %d took record %lld, want %lld",
				  i, (long long)rec, (long long)want_rec[i]);
			held[nheld++] = rec;
			err = ntfs_mft_reserve_peek_vfs((struct inode *)mft, &pos, &end);
			CHECK_MSG(err == 0, "reserve hook failed: %d", err);
			CHECK_MSG(pos == want_pos[i] && end == 20,
				  "reserve after probe %d is [%lld, %lld), want [%lld, 20)",
				  i, (long long)pos, (long long)end,
				  (long long)want_pos[i]);
		}
	}
	/* Free in reverse order: each free rewinds the reserve by one
	 * (16 is not adjacent, so freeing it does not rewind). */
	{
		static const s64 want_pos[] = { 20, 19, 18, 17 };

		for (i = nheld - 1; i >= 0; i--) {
			err = ntfs_mft_extent_free_vfs((struct inode *)mft, held[i]);
			CHECK_MSG(err == 0, "probe free %lld failed: %d",
				  (long long)held[i], err);
			err = ntfs_mft_reserve_peek_vfs((struct inode *)mft, &pos, &end);
			CHECK_MSG(err == 0, "reserve hook failed: %d", err);
			CHECK_MSG(pos == want_pos[nheld - 1 - i] && end == 20,
				  "reserve after freeing %lld is [%lld, %lld), want [%lld, 20)",
				  (long long)held[i], (long long)pos, (long long)end,
				  (long long)want_pos[nheld - 1 - i]);
		}
		nheld = 0;
	}
out_umount:
	/* Free anything still held (failure path) before unmounting. */
	if (mft) {
		for (i = nheld - 1; i >= 0; i--)
			ntfs_mft_extent_free_vfs((struct inode *)mft, held[i]);
		ntfs_inode_put(mft);
	}
	umount_vol(dev, vol);
	check_image("resconsume");
out:
	drop_image();
	printf("test_mft_reserve_consume\n");
}

/*
 * Upstream 6d8c197c9992: record 24 is the first normal record;
 * the old 64-record reservation is gone. On a fresh 16 MB image
 * the first created file takes record 27 (records 24-26 are in
 * use by mkntfs). Negative control: without the port the first
 * file takes record 64.
 */
static void test_mft_first_normal_record_24(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	uint64_t ino;
	int err;

	if (make_image("first24", 16) != 0)
		return;
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	if (!root)
		goto out_umount;
	if (ntfs_create(root, "first", 0100644, &f) != 0) {
		CHECK_MSG(false, "create first failed");
		goto out_umount;
	}
	ino = ntfs_inode_number(f);
	CHECK_MSG(ino == 27, "first file got record %" PRIu64 ", want 27", ino);
	ntfs_inode_put(f);
	f = NULL;
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	umount_vol(dev, vol);
	check_image("first24");
out:
	drop_image();
	printf("test_mft_first_normal_record_24\n");
}

/*
 * Upstream 6d8c197c9992: when $MFT/$DATA needs a new extent, the
 * extent record must lie below the new extent's lowest VCN, so
 * the extent is reachable without the extent itself. The
 * allocator enforces this with mft_data_vcn (max_mft_no) and
 * takes the record from the tail reserve when it can.
 *
 * Recipe (round 51's growth): 3000 x 8 KiB files, delete every
 * other, then empty creates in batches of 100 in a single mount
 * until the $ATTRIBUTE_LIST no longer fits the base record
 * (need == 1). After 100 more creates the list is read back raw
 * and every $DATA extent entry is checked: extent record <
 * lowest_vcn byte offset >> 10.
 *
 * The reserve is hooked at the start of each batch (reported in
 * the debug line), but the batch where need flips is NOT
 * necessarily the batch that allocated the first extent -- the
 * list can outgrow the base record several extents in, and the
 * first extent may predate the growth loop -- so no consumption
 * assertion is made here. Reserve consumption is tested
 * deterministically by test_mft_reserve_consume instead.
 *
 * The extent-below-VCN invariant may also hold on old code (the
 * old allocator's 16-64 reservation usually kept extent records
 * low) -- this is a characterization check, reported as such.
 *
 * 6e is not tested: reserve seeding from free runs on a
 * Windows-made volume, and concurrent reserve consume/seed.
 */
static void test_mft_extent_below_vcn(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *mft = NULL;
	int err, need = -22;
	int i, nfiles = 0, extra = 0;
	uint8_t *wbuf;
	char name[32];
	s64 pos0 = -1, end0 = -1;
	uint8_t *rec = NULL, *list = NULL;
	uint64_t list_size = 0;
	int extents = 0;

	if (make_image("mftvcn", 16) != 0)
		return;
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "mount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	if (!root)
		goto out_umount;
	wbuf = malloc(8192);
	CHECK(wbuf != NULL);
	if (!wbuf)
		goto out_umount;
	memset(wbuf, 0xAB, 8192);
	/* 3000 x 8 KiB data files, then delete every other one: the
	 * holes fragment $MFT $DATA once the MFT zone is exhausted. */
	for (i = 0; i < 3000; i++) {
		snprintf(name, sizeof(name), "d%05d", i);
		if (ntfs_create(root, name, 0100644, &f) != 0)
			break;
		if (ntfs_write(f, wbuf, 8192, 0) != 8192) {
			ntfs_inode_put(f);
			f = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
		nfiles++;
	}
	for (i = 0; i < 3000; i += 2) {
		snprintf(name, sizeof(name), "d%05d", i);
		ntfs_unlink(root, name);
	}
	free(wbuf);
	ntfs_inode_put(root);
	root = NULL;
	umount_vol(dev, vol);
	/* Grow $MFT with empty files until its $ATTRIBUTE_LIST is
	 * non-resident (need == 1): past the first $MFT extent.
	 * Single mount, so the in-memory reserve survives between
	 * batches; hook it at each batch start. */
	if ((err = mount_rw(&dev, &vol)) != 0) {
		CHECK_MSG(false, "remount: %d", err);
		goto out;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	if (!root)
		goto out_umount;
	while (nfiles < 8000) {
		if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
			CHECK_MSG(false, "iget $MFT failed");
			goto out_umount;
		}
		err = ntfs_mft_reserve_vfs((struct inode *)mft, &pos0, &end0);
		ntfs_inode_put(mft);
		mft = NULL;
		CHECK_MSG(err == 0, "reserve hook failed: %d", err);
		if (err != 0)
			goto out_umount;
		for (i = 0; i < 100 && nfiles < 8000; i++) {
			snprintf(name, sizeof(name), "e%05d", nfiles);
			err = ntfs_create(root, name, 0100644, &f);
			if (err != 0)
				break;
			ntfs_inode_put(f);
			f = NULL;
			nfiles++;
		}
		if (ntfs_inode_get(vol, FILE_MFT, &mft) != 0) {
			CHECK_MSG(false, "iget $MFT failed");
			goto out_umount;
		}
		need = ntfs_attrlist_need_vfs((struct inode *)mft);
		ntfs_inode_put(mft);
		mft = NULL;
		if (need == 1)
			break;
	}
	CHECK_MSG(need == 1, "list never became non-resident (need %d)", need);
	if (need != 1)
		goto out_umount;
	/* Past the extent: 100 more creates must all succeed. */
	for (i = 0; i < 100; i++) {
		snprintf(name, sizeof(name), "x%05d", i);
		err = ntfs_create(root, name, 0100644, &f);
		CHECK_MSG(err == 0, "create past first $MFT extent failed: %d", err);
		if (err != 0)
			break;
		ntfs_inode_put(f);
		f = NULL;
		extra++;
	}
	CHECK_MSG(extra == 100, "only %d/100 creates past the extent succeeded", extra);
	ntfs_inode_put(root);
	root = NULL;
	umount_vol(dev, vol);
	/* Read $MFT's $ATTRIBUTE_LIST back raw and check every $DATA
	 * extent entry. The reserve head at the flip batch's start
	 * (pos0) must be one of the extent records: the first extent
	 * consumed it. */
	if (read_boot() != 0) {
		CHECK_MSG(false, "read_boot failed");
		goto out;
	}
	rec = malloc(bmp.rec_size);
	if (!rec) {
		CHECK_MSG(false, "malloc record");
		goto out;
	}
	{
		int64_t at;
		uint32_t a;
		uint64_t pairs_off, pairs_len, data_off = 0;

		at = read_record(0, rec);
		a = at < 0 ? 0 : find_attr(rec, 0x20);
		CHECK_MSG(a != 0, "$MFT has no $ATTRIBUTE_LIST");
		if (!a)
			goto out;
		if (!rec[a + 8]) {
			/* Resident list: value inline. */
			data_off = a + le_at(rec + a + 0x14, 2);
			list_size = le_at(rec + a + 0x10, 4);
			list = malloc(list_size ? list_size : 1);
			if (!list) {
				CHECK_MSG(false, "malloc list");
				goto out;
			}
			memcpy(list, rec + data_off, list_size);
		} else {
			/* Non-resident: decode the runs and read the data. */
			struct srun runs[64];
			uint64_t voff = 0;
			int n, r;

			list_size = le_at(rec + a + 0x30, 8);
			pairs_off = le_at(rec + a + 0x20, 2);
			pairs_len = le_at(rec + a + 4, 4) - pairs_off;
			n = spairs_decode(rec + a + pairs_off,
					  (unsigned)pairs_len, runs, 64);
			CHECK_MSG(n > 0, "could not decode $ATTRIBUTE_LIST runs");
			if (n <= 0)
				goto out;
			list = malloc(list_size ? list_size : 1);
			if (!list) {
				CHECK_MSG(false, "malloc list");
				goto out;
			}
			for (r = 0; r < n; r++) {
				uint64_t len = (uint64_t)runs[r].len * bmp.cluster_size;

				if (runs[r].lcn < 0)
					continue;
				if (voff + len > list_size)
					len = list_size - voff;
				if (image_io(list + voff, (size_t)len,
					     (uint64_t)runs[r].lcn * bmp.cluster_size,
					     false) != 0) {
					CHECK_MSG(false, "read list run %d failed", r);
					goto out;
				}
				voff += len;
			}
		}
	}
	{
		uint64_t off = 0;

		while (off + 32 <= list_size) {
			uint64_t type = le_at(list + off, 4);
			uint64_t len, lowest_vcn, mref, ext_rec, bound;

			if (type == 0xFFFFFFFF)
				break;
			len = le_at(list + off + 4, 2);
			if (len < 32 || off + len > list_size) {
				CHECK_MSG(false, "bad list entry at offset %" PRIu64, off);
				break;
			}
			lowest_vcn = le_at(list + off + 8, 8);
			mref = le_at(list + off + 16, 8);
			if (type == 0x80 && lowest_vcn > 0) {
				ext_rec = mref & 0xFFFFFFFFFFFFULL;
				bound = (lowest_vcn * bmp.cluster_size) >> 10;
				CHECK_MSG(ext_rec < bound,
					  "$DATA extent record %" PRIu64 " not below lowest VCN %" PRIu64 " (bound %" PRIu64 ")",
					  ext_rec, lowest_vcn, bound);
				extents++;
			}
			off += len;
		}
	}
	CHECK_MSG(extents > 0, "no $DATA extent entries in list (reserve head was %lld)",
		  (long long)pos0);
	check_image("mftvcn");
	goto out;
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (mft)
		ntfs_inode_put(mft);
	umount_vol(dev, vol);
	check_image("mftvcn");
out:
	free(rec);
	free(list);
	drop_image();
	printf("test_mft_extent_below_vcn\n");
}

/* ====================================================================== */
/* 6. A first extent of one cluster (finding 53)                          */
/* ====================================================================== */

/* The record that holds the start of @h's unnamed $DATA, and how many extents
 * the attribute has; *@high is the first one's highest VCN. */
static int data_extents(ntfs_inode_t *h, struct ntfs_attr_search_ctx **ctx, s64 *high)
{
	struct ntfs_inode *ni = NTFS_I((struct inode *)h);
	struct ntfs_attr_search_ctx *c = ntfs_attr_get_search_ctx(ni, NULL);
	s64 vcn = 0;
	int n = 0;

	*high = -1;
	while (c && !ntfs_attr_lookup(AT_DATA, NULL, 0, CASE_SENSITIVE, vcn, NULL, 0, c) &&
	       c->attr->non_resident) {
		s64 last = le64_to_cpu(c->attr->data.non_resident.highest_vcn);

		if (!n++)
			*high = last;
		if (last < vcn)
			break;
		vcn = last + 1;
	}
	if (c)
		ntfs_attr_reinit_search_ctx(c);
	if (c && ntfs_attr_lookup(AT_DATA, NULL, 0, CASE_SENSITIVE, 0, NULL, 0, c)) {
		ntfs_attr_put_search_ctx(c);
		c = NULL;
	}
	*ctx = c;
	return n;
}

/* A cluster so far into the file that the run list entry for the hole before it
 * (length in three bytes) does not fit beside the one of the first cluster. */
#define FAR 40000

/* Both ends of the first @n clusters of @f: 0 holds 1s, FAR 2s, FAR + 1 3s, and
 * the rest zeros. */
static void check_sparse(ntfs_inode_t *f, uint8_t *buf, size_t cs, uint64_t n,
			 const char *when)
{
	for (uint64_t c = 0; c < n; c = c == 7 ? FAR - 8 : c + 1) {
		uint8_t want = c == 0 ? 1 : c == FAR ? 2 : c == FAR + 1 ? 3 : 0;
		ssize_t got;
		size_t i;

		memset(buf, 0xee, cs);
		got = ntfs_read(f, buf, cs, c * cs);
		for (i = 0; got == (ssize_t)cs && i < cs && buf[i] == want; i++)
			;
		CHECK_MSG(got == (ssize_t)cs && i == cs,
			  "%s: cluster %" PRIu64 " reads %zd, byte %zu is %d instead of %d",
			  when, c, got, i, i < cs ? buf[i] : -1, want);
	}
}

static void test_first_extent_of_one_cluster(void)
{
	struct ntfs_attr_search_ctx *ctx = NULL;
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *h = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	uint8_t *buf;
	size_t cs;
	__le32 room;
	s64 high;
	int err, n;

	if (make_image("oneclu", 16))
		return;
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_volume_get_info(h, &info) == 0);
	cs = info.cluster_size;
	buf = malloc(cs);
	CHECK(ntfs_volume_root(h, &root) == 0);

	/* A cluster and a hole of one cluster, in a file with an attribute list. */
	CHECK(ntfs_create(root, "sparse.bin", 0100644, &f) == 0);
	memset(buf, 1, cs);
	CHECK(ntfs_write(f, buf, cs, 0) == (ssize_t)cs);
	CHECK(ntfs_write(f, buf, cs, 2 * cs) == (ssize_t)cs);
	CHECK(ntfs_truncate(f, 2 * cs) == 0);
	for (int i = 0; i < 40 && !NInoAttrList(NTFS_I((struct inode *)f)); i++) {
		char name[32];

		snprintf(name, sizeof(name), "com.example.%d", i);
		CHECK(ntfs_setxattr(f, name, "a value of some length", 22, 0) == 0);
	}
	CHECK(NInoAttrList(NTFS_I((struct inode *)f)));

	/* No room left in the record that describes them... */
	n = data_extents(f, &ctx, &high);
	CHECK_MSG(n == 1 && high == 1, "%d extents, the first up to %lld", n, (long long)high);
	if (!ctx)
		goto unmount;
	room = ctx->mrec->bytes_allocated;
	ctx->mrec->bytes_allocated = ctx->mrec->bytes_in_use;
	/* ...so that a write further on starts a second extent. */
	memset(buf, 2, cs);
	CHECK(ntfs_write(f, buf, cs, (uint64_t)FAR * cs) == (ssize_t)cs);
	ctx->mrec->bytes_allocated = room;
	ntfs_attr_put_search_ctx(ctx);
	n = data_extents(f, &ctx, &high);
	CHECK_MSG(n == 2 && high == 0, "%d extents, the first up to %lld", n, (long long)high);
	if (ctx)
		ntfs_attr_put_search_ctx(ctx);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, h);
	check_image("a first extent of one cluster");

	/* Read back from the disk, then added to, and read back again. */
	for (int pass = 0; pass < 2; pass++) {
		h = NULL;
		err = mount_rw(&dev, &h);
		CHECK_MSG(err == 0, "mount: %d", err);
		if (err)
			goto free;
		CHECK(ntfs_volume_root(h, &root) == 0);
		f = NULL;
		CHECK(ntfs_lookup(root, "sparse.bin", &f) == 0);
		if (f && !pass) {
			check_sparse(f, buf, cs, FAR + 1, "remounted");
			memset(buf, 3, cs);
			CHECK(ntfs_write(f, buf, cs, (uint64_t)(FAR + 1) * cs) == (ssize_t)cs);
		}
		if (f)
			check_sparse(f, buf, cs, FAR + 2, pass ? "read back" : "added to");
		CHECK(ntfs_volume_get_info(h, &info) == 0);
		CHECK_MSG(!info.read_only, "the volume went read-only (reason %d)",
			  (int)info.ro_reason);
		if (f)
			ntfs_inode_put(f);
		ntfs_inode_put(root);
		umount_vol(dev, h);
		check_image(pass ? "read back" : "added to");
	}
free:
	free(buf);
	goto out;
unmount:
	free(buf);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, h);
out:
	drop_image();
	printf("test_first_extent_of_one_cluster\n");
}

/*
 * The same on a damaged disk: the first extent is there, and nothing says where
 * the rest of the file is. Its run list counted as complete all the same, and a
 * change of the file's size went on with it.
 */
static void test_first_extent_alone(void)
{
	struct ntfs_attr_search_ctx *ctx = NULL;
	struct ntfs_bdev *dev;
	ntfs_volume_t *h = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct attr_record *a, *before = NULL;
	struct ntfs_inode *ni;
	uint8_t *pairs, *buf;
	size_t cs;
	s64 high;
	int err, n;

	if (make_image("alone", 16))
		return;
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	cs = h->vol->cluster_size;
	buf = calloc(1, cs);
	CHECK(ntfs_volume_root(h, &root) == 0);
	CHECK(ntfs_create(root, "broken.bin", 0100644, &f) == 0);
	ni = NTFS_I((struct inode *)f);
	CHECK(ntfs_write(f, buf, cs, 0) == (ssize_t)cs);
	CHECK(ntfs_write(f, buf, cs, 2 * cs) == (ssize_t)cs);
	CHECK(ntfs_volume_sync(h) == 0);

	/* Only in memory: keep the first run, and forget what is known of it. */
	n = data_extents(f, &ctx, &high);
	CHECK_MSG(n == 1 && high == 2, "%d extents, the first up to %lld", n, (long long)high);
	if (!ctx)
		goto unmount;
	a = ctx->attr;
	before = malloc(le32_to_cpu(a->length));
	memcpy(before, a, le32_to_cpu(a->length));
	pairs = (uint8_t *)a + le16_to_cpu(a->data.non_resident.mapping_pairs_offset);
	CHECK(pairs[1] == 1);		/* one cluster */
	pairs[1 + (pairs[0] & 15) + (pairs[0] >> 4)] = 0;
	a->data.non_resident.highest_vcn = 0;
	down_write(&ni->runlist.lock);
	kvfree(ni->runlist.rl);
	ni->runlist.rl = NULL;
	ni->runlist.count = ni->runlist.rl_hint = 0;
	NInoClearFullyMapped(ni);
	err = ntfs_attr_map_whole_runlist(ni);
	up_write(&ni->runlist.lock);
	CHECK_MSG(err == -EIO && !NInoFullyMapped(ni),
		  "a run list without its end was loaded (%d)", err);
	memcpy(a, before, le32_to_cpu(before->length));
	free(before);
	ntfs_attr_put_search_ctx(ctx);
unmount:
	free(buf);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, h);
	/* No ntfsck: the error has left the volume marked for a check. */
out:
	drop_image();
	printf("test_first_extent_alone\n");
}

/* ====================================================================== */
/* Upstream batch 1 (round 296): f62 list during sync, f64 dying name,   */
/* f52 dir fsync double-lock. Adapted from upstream af70ef8/a96cc24.    */
/* ====================================================================== */

#define LIST_NAMES	20

static const char *list_name(int i)
{
	static char name[128];

	memset(name, 'n', 100);
	snprintf(name + 100, sizeof(name) - 100, "%03d", i);
	return name;
}

static void set_names(ntfs_inode_t *root, ntfs_inode_t *f, bool on)
{
	char last[128];
	int err;

	for (int i = 1; i < LIST_NAMES; i++) {
		err = on ? ntfs_link(f, root, list_name(i)) :
			   ntfs_unlink(root, list_name(i));
		CHECK_MSG(err == 0, "%s name %d: %d", on ? "add" : "remove", i, err);
	}
	if (!on) {
		strcpy(last, list_name(0));
		CHECK(ntfs_rename(root, last, root, "last") == 0);
		CHECK(ntfs_rename(root, "last", root, last) == 0);
	}
	CHECK(!!NInoAttrList(NTFS_I((struct inode *)f)) == on);
}

static struct inode *hold_list(ntfs_inode_t *f)
{
	struct inode *list = ntfs_attr_iget((struct inode *)f, AT_ATTRIBUTE_LIST,
					    AT_UNNAMED, 0);

	CHECK(!IS_ERR(list) && NInoNonResident(NTFS_I(list)));
	return IS_ERR(list) ? NULL : list;
}

/*
 * A file loses its attribute list while a sync holds the list inode
 * (finding 62): nothing of it may be written afterwards, and the next
 * list must not be taken for the old one.
 */
static void test_list_replaced_during_a_sync(void)
{
	static uint8_t buf[1 << 20];
	struct runlist_element *rl;
	struct ntfs_bdev *dev;
	ntfs_volume_t *h = NULL;
	ntfs_inode_t *root = NULL, *f = NULL, *other = NULL;
	struct inode *list;
	size_t len = sizeof(buf), wrong = 0;
	uint64_t size = 0;
	bool taken = false;
	ssize_t n;
	s64 lcn;
	int err;

	if (make_image("list", 16))
		return;
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(h, &root) == 0);
	CHECK(ntfs_create(root, list_name(0), 0100644, &f) == 0);
	set_names(root, f, true);
	list = hold_list(f);
	if (!list)
		goto unmount;
	lcn = NTFS_I(list)->runlist.rl->lcn;
	set_names(root, f, false);

	memset(buf, 'b', sizeof(buf));
	CHECK(ntfs_create(root, "other", 0100644, &other) == 0);
	while (len >= 4096) {
		n = ntfs_write(other, buf, len, size);
		if (n > 0)
			size += n;
		else
			len /= 2;
	}
	CHECK(ntfs_fsync(other, true) == 0);
	for (rl = NTFS_I((struct inode *)other)->runlist.rl; rl && rl->length; rl++)
		taken |= rl->lcn <= lcn && lcn < rl->lcn + rl->length;
	CHECK_MSG(taken, "cluster %lld of the list is still free", (long long)lcn);
	filemap_write_and_wait(list->i_mapping);
	iput(list);
	ntfs_inode_put(other);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, h);
	check_image("an attribute list that went during a sync");

	h = NULL;
	f = other = NULL;
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(h, &root) == 0);
	CHECK(ntfs_lookup(root, "other", &other) == 0);
	for (uint64_t off = 0; other && off < size; off += n) {
		n = ntfs_read(other, buf, sizeof(buf), off);
		if (n <= 0)
			break;
		for (ssize_t i = 0; i < n; i++)
			wrong += buf[i] != 'b';
	}
	CHECK_MSG(wrong == 0, "%zu bytes of another file were overwritten", wrong);
	if (other)
		ntfs_inode_put(other);
	CHECK(ntfs_unlink(root, "other") == 0);

	CHECK(ntfs_lookup(root, list_name(0), &f) == 0);
	if (!f)
		goto unmount;
	set_names(root, f, true);
	list = hold_list(f);
	set_names(root, f, false);
	set_names(root, f, true);
	if (list)
		iput(list);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, h);
	check_image("a new attribute list during a sync");

	h = NULL;
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(h, &root) == 0);
	for (int i = 0; i < LIST_NAMES; i++) {
		f = NULL;
		err = ntfs_lookup(root, list_name(i), &f);
		CHECK_MSG(err == 0, "name %d cannot be opened any more: %d", i, err);
		if (f)
			ntfs_inode_put(f);
	}
	f = NULL;
unmount:
	if (f)
		ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, h);
out:
	drop_image();
	printf("test_list_replaced_during_a_sync\n");
}

static int names_seen, names_gone;
static const struct super_operations *real_sops;

/* The inode has been cleared, and is still in the hash. */
static void evict_then_look(struct inode *vi)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	size_t len = NInoAttr(ni) ? ni->name_len * sizeof(__le16) : 0;
	__le16 name[NTFS_MAX_NAME_LEN];

	if (len)
		memcpy(name, ni->name, len);
	real_sops->evict_inode(vi);
	names_seen += len > 0;
	names_gone += len && memcmp(name, ni->name, len) != 0;
}

/*
 * Whoever looks for an attribute compares its name with those of all
 * inodes of the same file, also of one just let go of (finding 64).
 * Needs MallocScribble=1 (set in CMakeLists) to be seen on macOS.
 */
static void test_name_of_a_dying_attribute(void)
{
	struct super_operations sops;
	struct ntfs_bdev *dev;
	ntfs_volume_t *h = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	int err;

	if (make_image("name", 16))
		return;
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(h, &root) == 0);
	CHECK(ntfs_create(root, "file", 0100644, &f) == 0);
	CHECK(ntfs_setxattr(f, "note", "something", 9, 0) == 0);
	CHECK(ntfs_setxattr(f, "another note", "something", 9, 0) == 0);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	real_sops = h->sb->s_op;
	sops = *real_sops;
	sops.evict_inode = evict_then_look;
	h->sb->s_op = &sops;
	umount_vol(dev, h);
	CHECK_MSG(names_seen >= 2, "only %d inodes with a name", names_seen);
	CHECK_MSG(names_gone == 0, "%d of %d names freed too early", names_gone, names_seen);
	check_image("a file with two attributes");
out:
	drop_image();
	printf("test_name_of_a_dying_attribute\n");
}

/*
 * ntfs_fsync() on a directory must take inode_lock once, in
 * ntfs_dir_fsync() (finding 52): a second take/release pair steals
 * another thread's lock (and deadlocks where rwlocks refuse recursion).
 */
static void test_dir_fsync_locks_once(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *h = NULL;
	ntfs_inode_t *root = NULL, *dir = NULL;
	int err;

	if (make_image("dirfsync", 16))
		return;
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(h, &root) == 0);
	CHECK(ntfs_mkdir(root, "dir", 040755, &dir) == 0);
	CHECK(ntfs_fsync(dir, false) == 0);
	CHECK(ntfs_fsync(dir, true) == 0);
	/* The lock must be free again, exactly once released. */
	CHECK(inode_trylock((struct inode *)dir) == 1);
	inode_unlock((struct inode *)dir);
	ntfs_inode_put(dir);
	ntfs_inode_put(root);
	umount_vol(dev, h);
	check_image("dir fsync locks once");
out:
	drop_image();
	printf("test_dir_fsync_locks_once\n");
}


/* A fresh mkntfs volume with clusters of @cluster bytes (finding 59).
 * A large volume is made sparse, so it takes only the room that is used
 * (finding 50's 6 GB volume). */
static int make_image_clusters(const char *tag, unsigned mb, unsigned cluster)
{
	char cmd[2048];

	snprintf(img, sizeof(img), "%s/ttntfs-alloc-%d-%s.img", scratch_dir(),
		 (int)getpid(), tag);
	snprintf(cmd, sizeof(cmd),
		 "dd if=/dev/zero of='%s' bs=1M count=%u seek=%u >/dev/null 2>&1 && "
		 "'%s' -Q -F -L ALLOC -c %u '%s' >/dev/null 2>&1",
		 img, mb < 100 ? mb : 1, mb < 100 ? 0 : mb - 1,
		 tool("NTFS_MKNTFS", "tools/.local/sbin/mkntfs"), cluster, img);
	if (system(cmd) != 0) {
		fprintf(stderr, "SKIP %s: could not build an image (mkntfs missing?)\n", tag);
		img[0] = 0;
		return -1;
	}
	return 0;
}

/* ====================================================================== */
/* 7. Clusters taken away under a page that is being written (finding 59) */
/* ====================================================================== */

static struct {
	ssize_t (*pwrite)(struct ntfs_bdev *dev, const void *buf, size_t len, u64 at);
	struct inode *vi;		/* the attribute */
	pthread_t thread;
	atomic_bool armed, done;
	bool too_early;			/* done before the page was written */
	s64 alloc_during;		/* allocated_size while the page was written */
	int err;
} cut;

/* What ntfs_setxattr() does last with a value that is shorter than the old one. */
static void *cut_short(void *arg)
{
	struct ntfs_inode *ni = NTFS_I(cut.vi), *base_ni = ni->ext.base_ntfs_ino;

	mutex_lock(&base_ni->mrec_lock);
	cut.err = ntfs_attr_truncate(ni, 4500);
	mutex_unlock(&base_ni->mrec_lock);
	cut.done = true;
	return arg;
}

static ssize_t cut_pwrite(struct ntfs_bdev *dev, const void *buf, size_t len, u64 at)
{
	if (cut.armed && !memcmp(buf, "second page", 11)) {
		cut.armed = false;
		CHECK(pthread_create(&cut.thread, NULL, cut_short, NULL) == 0);
		for (int ms = 0; ms < 300 && !cut.done; ms++)
			usleep(1000);
		cut.too_early = cut.done;
		/*
		 * Fork adaptation: shrink frees the clusters and updates
		 * allocated_size before truncate_inode_pages() blocks on
		 * this folio's lock, so the truncate returning is not the
		 * moment the clusters change owner — allocated_size is.
		 */
		cut.alloc_during = __atomic_load_n(
			&NTFS_I(cut.vi)->allocated_size, __ATOMIC_RELAXED);
	}
	return cut.pwrite(dev, buf, len, at);
}

/*
 * With clusters smaller than a page, the page that a shorter value ends in is
 * also on clusters that the value gives up. As soon as they are free they can
 * belong to another file, and a page still on its way to them overwrites that.
 */
static void test_cut_during_a_page_write(void)
{
	static const __le16 name[] = { cpu_to_le16('v'), cpu_to_le16('a'), cpu_to_le16('l') };
	static struct ntfs_bdev_ops ops;
	static char value[8000];
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *h = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	int err;

	if (make_image_clusters("cut", 16, 512))
		return;
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	ops = *dev->ops;
	cut.pwrite = ops.pwrite;
	ops.pwrite = cut_pwrite;
	dev->ops = &ops;
	CHECK(ntfs_volume_root(h, &root) == 0);
	CHECK(ntfs_create(root, "file.txt", 0100644, &f) == 0);
	strcpy(value + 4096, "second page");
	CHECK(ntfs_setxattr(f, "val", value, sizeof(value), 0) == 0);
	cut.vi = ntfs_attr_iget((struct inode *)f, AT_DATA, (__le16 *)name, 3);
	CHECK(!IS_ERR(cut.vi));
	if (!IS_ERR(cut.vi)) {
		CHECK(NTFS_I(cut.vi)->allocated_size == 8192);
		cut.armed = true;
		CHECK(filemap_write_and_wait(cut.vi->i_mapping) == 0);
		CHECK(!cut.armed);
		if (!cut.armed)
			pthread_join(cut.thread, NULL);
		CHECK_MSG(!cut.too_early,
			  "clusters were given away while a page was being written to them");
		CHECK_MSG(cut.alloc_during == 8192,
			  "allocated_size was %lld while a page was being written to "
			  "the clusters it gave up", (long long)cut.alloc_during);
		CHECK(cut.done && cut.err == 0);
		CHECK(NTFS_I(cut.vi)->allocated_size == 4608);
		iput(cut.vi);
	}
	CHECK(ntfs_volume_get_info(h, &info) == 0 && !info.read_only);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, h);
	check_image("a cut during a page write");
out:
	drop_image();
	printf("test_cut_during_a_page_write\n");
}

/* ====================================================================== */
/* 9. A file that changes while the volume is unmounted (finding 60)      */
/* ====================================================================== */

static const struct super_operations *real_sops;
static struct inode *late;

/* The last sync of the unmount is done, and @late changes once more. */
static int sync_then_change(struct super_block *sb, int wait)
{
	int err = real_sops->sync_fs(sb, wait);

	mark_inode_dirty(late);
	return err;
}

static void unmount_stuck(int sig)
{
	static const char msg[] = "FAIL the unmount does not end\n";

	(void)sig;
	(void)!write(2, msg, sizeof(msg) - 1);
	unlink(img);
	_exit(1);
}

/*
 * A file's attribute list is written along with its records. In an unmount this
 * can come while the list itself is let go of, by the same thread, which then
 * waited for itself.
 */
static void test_change_during_unmount(void)
{
	static char data[20000];
	struct super_operations sops;
	struct ntfs_bdev *dev;
	ntfs_volume_t *h = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	char name[256], attr[32], back[8];
	int err;

	if (make_image("late", 16))
		return;
	memset(data, 'd', sizeof(data));
	snprintf(name, sizeof(name), "%0130d", 1);
	for (int round = 0; round < 3; round++) {
		err = mount_rw(&dev, &h);
		CHECK_MSG(err == 0, "mount: %d", err);
		if (err)
			break;
		CHECK(ntfs_volume_root(h, &root) == 0);
		if (round == 0) {
			CHECK(ntfs_create(root, name, 0100644, &f) == 0);
			for (int i = 0; i < 6; i++) {
				snprintf(attr, sizeof(attr), "com.example.attribute%d", i);
				CHECK(ntfs_setxattr(f, attr, data, 40, 0) == 0);
			}
			ntfs_inode_put(f);
		} else if (round == 1) {
			/* The list is the first of its attributes to be loaded, and so
			 * the last to go: with it goes the file. */
			CHECK(ntfs_lookup(root, name, &f) == 0);
			CHECK(NInoAttrListNonResident(NTFS_I((struct inode *)f)));
			CHECK(ntfs_write(f, data, sizeof(data), 0) == (ssize_t)sizeof(data));
			late = (struct inode *)f;
			real_sops = h->sb->s_op;
			sops = *real_sops;
			sops.sync_fs = sync_then_change;
			h->sb->s_op = &sops;
			ntfs_inode_put(f);
		} else {
			CHECK(ntfs_lookup(root, name, &f) == 0);
			CHECK(ntfs_read(f, back, 8, sizeof(data) - 8) == 8);
			CHECK(!memcmp(back, "dddddddd", 8));
			CHECK(ntfs_getxattr(f, "com.example.attribute5", data, sizeof(data),
					    &(size_t){0}) == 0);
			ntfs_inode_put(f);
		}
		ntfs_inode_put(root);
		signal(SIGALRM, unmount_stuck);
		alarm(30);
		umount_vol(dev, h);
		alarm(0);
		h = NULL;
	}
	check_image("a file that changed during the unmount");
	drop_image();
	printf("test_change_during_unmount\n");
}

/* ====================================================================== */
/* 10. A page written while the file's record changes (finding 61)        */
/* ====================================================================== */

static struct {
	ntfs_volume_t *h;
	atomic_bool done;
	int err;
} syncing;

static void *sync_volume(void *arg)
{
	syncing.err = ntfs_volume_sync(syncing.h);
	syncing.done = true;
	return arg;
}

/*
 * A file whose run list is in two parts, with the start of the second inside the
 * first page. A small write needs only the first part, and a sync that writes
 * the page needs both. It used to read the second one from the file's record,
 * without the lock that is held here by somebody who is changing that record.
 */
static void test_sync_while_a_record_changes(void)
{
	struct ntfs_attr_search_ctx *ctx = NULL;
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *h = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_inode *ni;
	pthread_t thread;
	uint8_t buf[512], *pairs, first;
	__le32 room;
	s64 high;
	int err, n;

	if (make_image_clusters("record", 16, sizeof(buf)))
		return;
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(h, &root) == 0);

	/* Made like the file in test_first_extent_of_one_cluster(). */
	CHECK(ntfs_create(root, "two parts.bin", 0100644, &f) == 0);
	ni = NTFS_I((struct inode *)f);
	memset(buf, 1, sizeof(buf));
	CHECK(ntfs_write(f, buf, sizeof(buf), 0) == sizeof(buf));
	CHECK(ntfs_write(f, buf, sizeof(buf), 2 * sizeof(buf)) == sizeof(buf));
	CHECK(ntfs_truncate(f, 2 * sizeof(buf)) == 0);
	for (int i = 0; i < 40 && !NInoAttrList(ni); i++) {
		char name[32];

		snprintf(name, sizeof(name), "com.example.%d", i);
		CHECK(ntfs_setxattr(f, name, "a value of some length", 22, 0) == 0);
	}
	n = data_extents(f, &ctx, &high);
	CHECK_MSG(n == 1 && high == 1, "%d extents, the first up to %lld", n, (long long)high);
	if (!ctx)
		goto unmount;
	room = ctx->mrec->bytes_allocated;
	ctx->mrec->bytes_allocated = ctx->mrec->bytes_in_use;
	CHECK(ntfs_write(f, buf, sizeof(buf), 4 * sizeof(buf)) == sizeof(buf));
	ctx->mrec->bytes_allocated = room;
	ntfs_attr_put_search_ctx(ctx);
	n = data_extents(f, &ctx, &high);
	CHECK_MSG(n == 2 && high == 3, "%d extents, the first up to %lld", n, (long long)high);
	if (ctx)
		ntfs_attr_put_search_ctx(ctx);
	/* Reading the page would load both parts. Behind this there is nothing to
	 * read. */
	mutex_lock(&ni->mrec_lock);
	CHECK(ntfs_attr_set_initialized_size(ni, sizeof(buf)) == 0);
	mutex_unlock(&ni->mrec_lock);
	ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, h);
	check_image("a run list in two parts");

	h = NULL;
	f = NULL;
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(h, &root) == 0);
	CHECK(ntfs_lookup(root, "two parts.bin", &f) == 0);
	if (!f)
		goto unmount;
	ni = NTFS_I((struct inode *)f);
	CHECK(ntfs_write(f, "x", 1, 0) == 1);

	mutex_lock(&ni->mrec_lock);
	ctx = ntfs_attr_get_search_ctx(ni, NULL);
	err = ntfs_attr_lookup(AT_DATA, NULL, 0, CASE_SENSITIVE, 4, NULL, 0, ctx);
	CHECK_MSG(err == 0, "the second part: %d", err);
	pairs = (uint8_t *)ctx->attr +
		le16_to_cpu(ctx->attr->data.non_resident.mapping_pairs_offset);
	first = *pairs;
	*pairs = 0xff;
	syncing.h = h;
	CHECK(pthread_create(&thread, NULL, sync_volume, NULL) == 0);
	for (int ms = 0; ms < 300 && !syncing.done; ms++)
		usleep(1000);
	*pairs = first;
	ntfs_attr_put_search_ctx(ctx);
	mutex_unlock(&ni->mrec_lock);
	pthread_join(thread, NULL);
	CHECK_MSG(syncing.err == 0, "sync: %d", syncing.err);
	CHECK(ntfs_volume_get_info(h, &info) == 0);
	CHECK_MSG(!info.read_only, "the sync read a record that was being changed, "
		  "and the volume went read-only (reason %d)", (int)info.ro_reason);
	CHECK(ntfs_read(f, buf, 2, 0) == 2 && buf[0] == 'x' && buf[1] == 1);
unmount:
	if (f)
		ntfs_inode_put(f);
	ntfs_inode_put(root);
	umount_vol(dev, h);
	check_image("a sync while a record changed");
out:
	drop_image();
	printf("test_sync_while_a_record_changes\n");
}

/*
 * PORT (upstream 4d51981, finding 50/U32): a record without room for the
 * next run. One file for each length of name and of an attribute, so that
 * some of the records end up full to within a few bytes, with the start of
 * the file's run list in them. Then each file grows, and its run list with
 * it: by a hole at the end, which takes room twice, for the run and for
 * the size field of a sparse file; and by making its only run longer, on
 * a volume so large that the run then takes more than the eight bytes it
 * had. With no byte left for the first run, both used to fail -- upstream
 * with -EINVAL and the volume read-only, here with -ENOSPC from the F29
 * zero-progress guard while the runlist lock is held.
 */
static void test_grow_with_a_full_record(bool large)
{
	static char data[10000];
	const uint64_t size = large ? 17 << 20 : 1 << 30;
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *h = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	char name[256], back[8];
	int err, files = 0;

	if (large ? make_image_clusters("full", 6000, 512) : make_image("full", 16))
		return;
	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(h, &root) == 0);
	if (large) {
		/* Cluster numbers that take four bytes. */
		CHECK(ntfs_create(root, "4 GB", 0100644, &f) == 0);
		CHECK(ntfs_fallocate(f, 0, 4ull << 30, true) == 0);
		ntfs_inode_put(f);
		f = NULL;
	}
	memset(data, 'd', sizeof(data));
	for (int att = 64; att < 112; att += 8) {
		for (int len = 100; len < 160; len += 4) {
			snprintf(name, sizeof(name), "%d-%0*d", att, len - (att < 100 ? 3 : 4), len);
			err = ntfs_create(root, name, 0100644, &f);
			if (!err && ntfs_write(f, data, sizeof(data), 0) != (ssize_t)sizeof(data))
				err = -EIO;
			if (!err)
				err = ntfs_setxattr(f, "com.apple.quarantine", data, att, 0);
			if (!err)
				err = ntfs_setxattr(f, "com.apple.FinderInfo", data, 32, 0);
			CHECK_MSG(err == 0, "file %d/%d: %d", att, len, err);
			err = large ? ntfs_fallocate(f, 0, size, false) : ntfs_truncate(f, size);
			CHECK(ntfs_volume_get_info(h, &info) == 0);
			CHECK_MSG(err == 0 && !info.read_only,
				  "a name of %d characters and an attribute of %d bytes: %d%s",
				  len, att, err, info.read_only ? ", read-only" : "");
			ntfs_inode_put(f);
			f = NULL;
			if (err)
				goto unmount;
			files++;
		}
	}
	ntfs_inode_put(root);
	root = NULL;
	umount_vol(dev, h);
	h = NULL;
	check_image("files that grew with a full record");

	err = mount_rw(&dev, &h);
	CHECK_MSG(err == 0, "mount: %d", err);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(h, &root) == 0);
	for (int att = 64; att < 112; att += 8) {
		for (int len = 100; len < 160; len += 4) {
			struct ntfs_attr at;

			snprintf(name, sizeof(name), "%d-%0*d", att, len - (att < 100 ? 3 : 4), len);
			err = ntfs_lookup(root, name, &f);
			CHECK_MSG(err == 0, "a name of %d characters and an attribute of %d bytes: %d after a remount",
				  len, att, err);
			if (err)
				continue;
			CHECK(ntfs_getattr(f, &at) == 0 && at.size == size);
			CHECK(ntfs_read(f, back, 8, sizeof(data) - 4) == 8);
			CHECK_MSG(!memcmp(back, "dddd\0\0\0\0", 8), "%s: other data", name);
			ntfs_inode_put(f);
			f = NULL;
			files--;
		}
	}
	CHECK(files == 0);
unmount:
	if (root)
		ntfs_inode_put(root);
	if (h)
		umount_vol(dev, h);
out:
	drop_image();
	printf("test_grow_with_a_full_record %s\n", large ? "(large)" : "(small)");
}

int main(void)
{
	atexit(cleanup);
	test_names_wall();
	test_alloc_cases();
	test_fallocate_hole_zeroes();
	test_free_with_unreadable_bitmap();
	test_run_past_volume_end();
	test_attrlist_update_locked_guard();
	test_shrink_expand_concurrent();
	test_mft_extent_stays_writable();
	test_attrlist_repack();
	test_attrlist_repack_write_fail();
	test_attrlist_reserve_organic();
	test_attrlist_reserve_incremental();
	test_attrlist_reserve_small_list();
	test_map_resident_attr();
	test_mft_tail_reserve();
	test_mft_reserve_consume();
	test_mft_first_normal_record_24();
	test_mft_extent_below_vcn();
	test_first_extent_of_one_cluster();
	test_first_extent_alone();
	test_list_replaced_during_a_sync();
	test_name_of_a_dying_attribute();
	test_dir_fsync_locks_once();
	test_cut_during_a_page_write();
	test_change_during_unmount();
	test_sync_while_a_record_changes();
	test_grow_with_a_full_record(false);
	test_grow_with_a_full_record(true);
	test_bitmap_longer_than_volume();	/* last: a fault ends the run */
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
