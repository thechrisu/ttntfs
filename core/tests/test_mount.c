// SPDX-License-Identifier: GPL-2.0
/*
 * test_mount.c - the mount-time decisions, which had no test until 2026-09-14.
 *
 * Each case here is a bug that reached a real disk:
 *
 *   journal_clean_rule   ntfs_glue_logfile_clean() required the log to be closed
 *                        AND flagged clean. logfile.h says the two are
 *                        alternatives, and XP+ leaves the log open even across a
 *                        clean dismount, so "both" held nearly every real
 *                        Windows volume read-only (fixed 6835a53).
 *   clean_rule_agrees    ...while core/logfile's ntfs_logfile_is_clean() read
 *                        the same restart area and correctly called it clean.
 *                        Two implementations of one decision must not diverge,
 *                        so this asserts they agree on every case.
 *   nonempty_journal_rw  every fixture has an EMPTY $LogFile, so
 *                        ntfs_empty_logfile() returned at its first line and its
 *                        real path had never run under any test. The first time
 *                        it did, on a real disk, it dereferenced a NULL
 *                        bd_mapping and killed the extension (fixed 6835a53).
 *   probe_light_matches  ntfs_probe_light() was checked against ntfs_probe()
 *                        once, by hand, with a throwaway program (eea4f90).
 *                        This is that comparison, kept.
 *   one_flush_per_sync   sync_blockdev() and blkdev_issue_flush() both mapped to
 *                        a device flush, so every fsync issued two and a volume
 *                        sync three (fixed a0e6310). Nothing counted them.
 *   ro_unmount_keeps_dirty  the unmount of a read-only volume cleared
 *                        VOLUME_IS_DIRTY, on a volume marked dirty
 *                        (finding 33).
 *   error_ro_unmount     after an error took the volume read-only, the unmount
 *                        wrote everything dirty in memory and cleared the flag;
 *                        now it writes the flag alone (finding 33).
 *   boot_sector_refusals crafted boot-sector geometry bytes shifted
 *                        without validation: clusters_per_mft_record -56
 *                        is 1 << 56, undefined behaviour (fuzzer finding,
 *                        GAPS.md §5.2), and sectors_per_cluster 0 wraps
 *                        ffs(0) - 1 into a huge shift. The mount must be
 *                        refused.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <inttypes.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "ntfscore.h"
#include "ntfsport/bdev.h"
#include "ntfs_image.h"
#include "ntfs_logfile.h"
#include "logfile_layout.h"
#include <linux/fs.h>
#include <linux/fs_context.h>

/* super.c (PORT: exported); the fs_context ops carry the kernel's
 * reconfigure (remount) entry point. */
extern struct file_system_type ntfs_fs_type;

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

static const char *images_dir(void)
{
	const char *d = getenv("NTFS_IMAGES");
	return d && *d ? d : "tools/images";
}

/*
 * The log, to stderr as before, with a count of the warnings that an inode
 * outlived its unmount. Every test here puts what it got, so there must be
 * none; the teardown's eviction before put_super once logged one for each
 * inode the volume still held.
 */
static int busy_inode_logs;

static void log_to_stderr(int level, const char *msg, void *ctx)
{
	static const char *const names[] = { "err", "warn", "info", "debug" };

	(void)ctx;
	if (strstr(msg, "still referenced") || strstr(msg, "busy inodes"))
		busy_inode_logs++;
	if (level >= NTFS_LOG_ERROR && level <= NTFS_LOG_INFO)
		fprintf(stderr, "ntfs[%s]: %s\n", names[level], msg);
}

/* ---- a scratch copy of a fixture ------------------------------------- */

static char scratch[1024];

static int copy_fixture(const char *name)
{
	char src[1024];
	int in, out;
	char buf[1 << 16];
	ssize_t n;

	snprintf(src, sizeof(src), "%s/%s", images_dir(), name);
	snprintf(scratch, sizeof(scratch), "%s/ttntfs-test-%d-%s", scratch_dir(), (int)getpid(), name);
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

/* ---- write a restart page pair into the scratch image's $LogFile ------ */

#define PS 4096u

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

/*
 * @closed: no client in use (Win2k-style clean dismount).
 * @flags:  RESTART_VOLUME_IS_CLEAN or 0 (XP+ sets it at dismount).
 * A log that is open with the flag clear is the only dirty combination.
 */
static int write_restart_pages(const char *img_path, bool closed, uint16_t flags)
{
	struct ntfs_image img;
	uint8_t page[PS];
	uint64_t off, log_size;
	int fd, err, i;

	err = ntfs_image_open(&img, img_path, true, 0, 0);
	if (err)
		return err;
	log_size = img.log_size ? img.log_size : (1u << 20);
	fd = open(img_path, O_WRONLY);
	if (fd < 0) { ntfs_image_close(&img); return -errno; }

	for (i = 0; i < 2; i++) {
		uint8_t *ra, *cr;

		memset(page, 0, PS);
		put32(page + RP_MAGIC, LFS_MAGIC_RSTR);
		put16(page + RP_USA_OFS, RP_HEADER_SIZE);
		put16(page + RP_USA_COUNT, PS / 512 + 1);
		put32(page + RP_SYSTEM_PAGE_SIZE, PS);
		put32(page + RP_LOG_PAGE_SIZE, PS);
		put16(page + RP_RESTART_AREA_OFFSET, 0x30);
		put16(page + RP_MINOR_VER, 1);
		put16(page + RP_MAJOR_VER, 1);		/* v1.1: XP..Win7 */
		ra = page + 0x30;
		put64(ra + RA_CURRENT_LSN, 0x40000);
		put16(ra + RA_LOG_CLIENTS, 1);
		put16(ra + RA_CLIENT_FREE_LIST, closed ? 0 : LFS_NO_CLIENT);
		put16(ra + RA_CLIENT_IN_USE_LIST, closed ? LFS_NO_CLIENT : 0);
		put16(ra + RA_FLAGS, flags);
		/* check_ra() requires exactly 67 - bit_length(file_size). */
		{
			uint64_t fs = log_size;
			uint32_t bits = 0;
			while (fs) { fs >>= 1; bits++; }
			put32(ra + RA_SEQ_NUMBER_BITS, 67 - bits);
		}
		put16(ra + RA_RESTART_AREA_LENGTH, RA_SIZE_XP + CR_SIZE);
		put16(ra + RA_CLIENT_ARRAY_OFFSET, RA_SIZE_XP);
		put64(ra + RA_FILE_SIZE, log_size);
		put32(ra + RA_LAST_LSN_DATA_LENGTH, 0);
		put16(ra + RA_LOG_RECORD_HEADER_LENGTH, LR_HEADER_SIZE);
		put16(ra + RA_LOG_PAGE_DATA_OFFSET, 0x40);
		put32(ra + RA_RESTART_LOG_OPEN_COUNT, 7);
		cr = ra + RA_SIZE_XP;
		put64(cr + CR_OLDEST_LSN, 0x40000);
		put64(cr + CR_CLIENT_RESTART_LSN, 0x40000);
		put16(cr + CR_PREV_CLIENT, LFS_NO_CLIENT);
		put16(cr + CR_NEXT_CLIENT, LFS_NO_CLIENT);
		put32(cr + CR_CLIENT_NAME_LENGTH, 8);
		put16(cr + CR_CLIENT_NAME + 0, 'N');
		put16(cr + CR_CLIENT_NAME + 2, 'T');
		put16(cr + CR_CLIENT_NAME + 4, 'F');
		put16(cr + CR_CLIENT_NAME + 6, 'S');
		put16(page + RP_HEADER_SIZE, (uint16_t)(0x100 + i));
		ntfs_log_fixup_pre_write(page, PS, 512);

		off = ntfs_image_map(img.log_runs, img.n_log_runs, img.cluster_size,
				     (uint64_t)i * PS);
		if (off == UINT64_MAX) { close(fd); ntfs_image_close(&img); return -EIO; }
		if (pwrite(fd, page, PS, (off_t)off) != (ssize_t)PS) {
			close(fd); ntfs_image_close(&img); return -EIO;
		}
	}
	close(fd);
	ntfs_image_close(&img);
	return 0;
}

/* ---- mount and report the read-only decision ------------------------- */

struct mount_outcome { int err; bool read_only; int ro_reason; bool logfile_clean; bool dirty; };

static struct mount_outcome mount_flags(const char *path, uint32_t flags)
{
	struct ntfs_mount_options o = { .flags = flags,
					.uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct mount_outcome r = { .err = 0 };
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;

	dev = ntfs_bdev_open_path(path, false);
	if (!dev) { r.err = -ENOENT; return r; }
	r.err = ntfs_mount(dev, &o, &vol);
	if (r.err) { ntfs_bdev_close(dev); return r; }
	ntfs_volume_get_info(vol, &info);
	r.read_only = info.read_only;
	r.ro_reason = info.ro_reason;
	r.logfile_clean = info.logfile_clean;
	r.dirty = info.dirty;
	ntfs_unmount(vol);
	return r;
}

static struct mount_outcome mount_it(const char *path)
{
	return mount_flags(path, NTFS_MOUNT_RDONLY_FALLBACK);
}

/* Read-only mount, no journal replay and no fallback: exercises
 * parse_ntfs_boot_sector() directly. The fuzz target always mounts
 * read-write with replay, so replay's own geometry parse runs first
 * there; this is the only test that reaches the driver's copy of the
 * boot-sector shifts (GAPS.md §5.2). Returns the mount error (0 on
 * success); unmounts on success. */
static int mount_ro(const char *path)
{
	struct ntfs_mount_options o = { .flags = NTFS_MOUNT_RDONLY,
					.uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	int err;

	dev = ntfs_bdev_open_path(path, false);
	if (!dev)
		return -ENOENT;
	err = ntfs_mount(dev, &o, &vol);
	if (err) {
		ntfs_bdev_close(dev);
		return err;
	}
	ntfs_unmount(vol);
	return 0;
}

static int patch_byte(const char *path, uint64_t off, uint8_t v)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return -errno;
	if (pwrite(fd, &v, 1, (off_t)off) != 1) {
		close(fd);
		return -EIO;
	}
	close(fd);
	return 0;
}

/*
 * Boot-sector geometry bytes are attacker-controlled, and
 * parse_ntfs_boot_sector() shifted them without validating first:
 * clusters_per_mft_record (0x40) and clusters_per_index_record (0x44)
 * are signed, so -56 became 1 << 56 -- undefined behaviour, caught by
 * the fuzzer in the logfile tool's copy of the parse (GAPS.md §5.2).
 * Sectors per cluster (0x0d) of zero made ffs(0) - 1 wrap into a huge
 * shift. The mount must be refused, not mounted with a garbage
 * geometry (on x86 the shift masks and the old code "worked", so this
 * test pins the refusal; the UB itself is caught by the fuzzer
 * regression image tools/fuzz/regression/ubsan-boot-cpr.img, run under
 * ASan+UBSan with -fno-sanitize-recover=all).
 */
static void test_boot_sector_geometry_refusals(void)
{
	static const struct {
		uint64_t off;
		uint8_t value;
		const char *what;
		bool expect_fail;
	} cases[] = {
		{ 0, 0, "unpatched control", false },
		{ 0x40, 0xC8, "clusters_per_mft_record -56", true },
		{ 0x44, 0xC8, "clusters_per_index_record -56", true },
		{ 0x0d, 0x00, "sectors_per_cluster 0", true },
		/* Upstream cc9d09fef784: the boot sector stores the MFT and
		 * MFTMirr locations as unsigned 64-bit LCNs, but the driver
		 * decoded them into a signed s64, so a high-bit LCN wrapped
		 * negative and passed the bounds check. Setting the top byte
		 * (0x37 for $MFT at 0x30, 0x3f for $MFTMirr at 0x38) keeps
		 * the real LCN in the low bytes and sets the high bit: without
		 * the fix both images still mount (the u64 shift in
		 * NTFS_CLU_TO_B wraps the high bit away and the $MFT read
		 * lands on the real location); with it, the parse refuses
		 * them. Verified with ntfscli before the test was written. */
		{ 0x37, 0x80, "mft_lcn high bit set", true },
		{ 0x3f, 0x80, "mftmirr_lcn high bit set", true },
	};

	printf("test_boot_sector_geometry_refusals\n");
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int err;

		if (copy_fixture("basic-4k.img") != 0) {
			fprintf(stderr, "SKIP test_boot_sector_geometry_refusals: no fixture\n");
			return;
		}
		if (cases[i].off && patch_byte(scratch, cases[i].off, cases[i].value) != 0) {
			fprintf(stderr, "SKIP %s: cannot patch fixture\n", cases[i].what);
			unlink(scratch);
			continue;
		}
		err = mount_ro(scratch);
		if (cases[i].expect_fail) {
			CHECK(err != 0);
			if (!err)
				fprintf(stderr, "FAIL %s: crafted boot sector mounted\n", cases[i].what);
		} else {
			CHECK(err == 0);
			if (err)
				fprintf(stderr, "FAIL %s: clean fixture refused (%d)\n", cases[i].what, err);
		}
		unlink(scratch);
	}
}

/* ---- 2. spc refusal happens in the boot-sector check, not later ------ */

/*
 * Upstream 323751a604e7: sectors_per_cluster must be a power of two (and
 * < 0xf4). The old range test let spc=3 and spc=5 through, and the parse
 * then derived a 512-byte cluster size via ffs() and read $MFT record 0
 * from byte 2048 -- a plain mount-refusal test cannot tell the fix from
 * the no-fix behaviour, because both refuse the mount (with different
 * reasons, both surfacing as -EINVAL). So count device reads: with the
 * fix the mount performs only the boot-sector pread at offset 0 before
 * failing in is_boot_sector_ntfs; without it there is a direct
 * ntfs_bdev_read of $MFT record 0 at offset 2048 (core/vfs/inode.c
 * ntfs_read_inode_mount, direct bdev read, not page cache).
 *
 * The control (unpatched fixture) proves the counter sees real reads:
 * a clean read-only mount reads $MFT and friends well past sector 0.
 * Precedent for wrapping bdev ops: test_faults.c fault_open().
 */

static const struct ntfs_bdev_ops *spc_real_ops;
static struct ntfs_bdev_ops spc_ops;
static uint64_t spc_past_sector0;
static uint64_t spc_max_offset;

static ssize_t spc_pread(struct ntfs_bdev *dev, void *buf, size_t count, u64 offset)
{
	if (offset >= 512) {
		spc_past_sector0++;
		if (offset > spc_max_offset)
			spc_max_offset = offset;
	}
	return spc_real_ops->pread(dev, buf, count, offset);
}

static ssize_t spc_pwrite(struct ntfs_bdev *dev, const void *buf, size_t count, u64 offset)
{
	return spc_real_ops->pwrite(dev, buf, count, offset);
}

static int spc_flush(struct ntfs_bdev *dev)
{
	return spc_real_ops->flush(dev);
}

static int spc_discard(struct ntfs_bdev *dev, u64 offset, u64 length)
{
	return spc_real_ops->discard(dev, offset, length);
}

static void spc_close(struct ntfs_bdev *dev)
{
	spc_real_ops->close(dev);
}

/* Mount read-only with the counting wrapper in place. Returns the mount
 * error (0 on success) and reports, via the out parameters, how many
 * preads happened past sector 0 and the highest offset read. */
static int mount_ro_counted(const char *path, uint64_t *past0, uint64_t *maxoff)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	ntfs_volume_t *vol = NULL;
	struct ntfs_mount_options opts;
	int err;

	if (!dev)
		return -ENODEV;
	spc_real_ops = dev->ops;
	spc_ops = *spc_real_ops;
	spc_ops.pread = spc_pread;
	spc_ops.pwrite = spc_pwrite;
	spc_ops.flush = spc_flush;
	spc_ops.discard = spc_real_ops->discard ? spc_discard : NULL;
	spc_ops.close = spc_close;
	dev->ops = &spc_ops;
	spc_past_sector0 = 0;
	spc_max_offset = 0;

	memset(&opts, 0, sizeof(opts));
	opts.flags = NTFS_MOUNT_RDONLY;
	err = ntfs_mount(dev, &opts, &vol);
	if (!err)
		ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	*past0 = spc_past_sector0;
	*maxoff = spc_max_offset;
	return err;
}

static void test_boot_sector_spc_refused_early(void)
{
	static const struct {
		uint8_t value;
		const char *what;
	} cases[] = {
		{ 0x03, "sectors_per_cluster 3" },
		{ 0x05, "sectors_per_cluster 5" },
	};
	uint64_t past0, maxoff;
	int err;
	size_t i;

	printf("test_boot_sector_spc_refused_early\n");
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_boot_sector_spc_refused_early: no fixture\n");
		return;
	}
	/* Control first: a clean mount must read past sector 0, or the
	 * counter proves nothing. */
	err = mount_ro_counted(scratch, &past0, &maxoff);
	CHECK(err == 0);
	CHECK(past0 > 0);
	if (err || !past0)
		fprintf(stderr, "FAIL spc control: clean mount err=%d past0=%llu\n",
			err, (unsigned long long)past0);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		if (patch_byte(scratch, 0x0d, cases[i].value) != 0) {
			fprintf(stderr, "SKIP %s: cannot patch fixture\n", cases[i].what);
			continue;
		}
		err = mount_ro_counted(scratch, &past0, &maxoff);
		CHECK(err != 0);
		CHECK(past0 == 0);
		if (!err || past0)
			fprintf(stderr, "FAIL %s: err=%d past0=%llu maxoff=%llu\n",
				cases[i].what, err, (unsigned long long)past0,
				(unsigned long long)maxoff);
	}
	unlink(scratch);
}

/*
 * Upstream c8504fc1245f: $AttrDef must hold at least one attr_def
 * entry (160 bytes). The old mount check only required the size to
 * be > 0, so a 120-byte table mounted, and creating a file then read
 * ad->type (offset 128 in the entry) past the kvzalloc'd buffer in
 * ntfs_attr_find_in_attrdef() (KASAN slab-out-of-bounds). The mount
 * must refuse such a volume. The patcher shrinks record 4's $DATA to
 * 120 bytes; the control (unpatched) mounts fine. No fsck_clean: the
 * image is deliberately corrupt.
 */
static void test_attrdef_too_small_refused(void)
{
	const char *py = getenv("NTFS_PATCH_ATTRDEF_SIZE");
	char cmd[2048];
	int err;

	printf("test_attrdef_too_small_refused\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_attrdef_too_small_refused: NTFS_PATCH_ATTRDEF_SIZE not set\n");
		return;
	}
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_attrdef_too_small_refused: no fixture\n");
		return;
	}
	/* Control: the clean fixture mounts. */
	err = mount_ro(scratch);
	CHECK(err == 0);
	if (err) {
		fprintf(stderr, "FAIL attrdef control: clean fixture refused (%d)\n", err);
		unlink(scratch);
		return;
	}
	snprintf(cmd, sizeof(cmd), "python3 %s %s 120 >/dev/null 2>&1", py, scratch);
	if (system(cmd) != 0) {
		fprintf(stderr, "SKIP test_attrdef_too_small_refused: patcher failed\n");
		unlink(scratch);
		return;
	}
	err = mount_ro(scratch);
	CHECK(err != 0);
	if (!err)
		fprintf(stderr, "FAIL attrdef 120 bytes: undersized $AttrDef mounted\n");
	unlink(scratch);
}

/*
 * Round 218: a $AttrDef too large to be a real table must be refused
 * at mount, before any allocation. The mount check used to allow up
 * to 2 GiB - 1, so a corrupt $DATA size of 1073744397 bytes kvzalloc'd
 * ~1 GiB in load_and_init_attrdef() and OOMed the fuzzer (scheduled
 * Fuzz run 49138553082, 13 Dec 2026: malloc(1073744397)). Real tables
 * are 2560 bytes (16 entries); the cap is 1 MiB. The patcher sets
 * record 4's $DATA to the exact CI value; the control (unpatched)
 * mounts fine. Before the fix the patched fixture mounts (a 1 GiB
 * attrdef of zero pages terminates the attrdef walk at the first
 * entry); after the fix it is refused. No fsck_clean: the image is
 * deliberately corrupt.
 */
static void test_attrdef_too_large_refused(void)
{
	const char *py = getenv("NTFS_PATCH_ATTRDEF_SIZE");
	char cmd[2048];
	int err;

	printf("test_attrdef_too_large_refused\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_attrdef_too_large_refused: NTFS_PATCH_ATTRDEF_SIZE not set\n");
		return;
	}
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_attrdef_too_large_refused: no fixture\n");
		return;
	}
	/* Control: the clean fixture mounts. */
	err = mount_ro(scratch);
	CHECK(err == 0);
	if (err) {
		fprintf(stderr, "FAIL attrdef control: clean fixture refused (%d)\n", err);
		unlink(scratch);
		return;
	}
	snprintf(cmd, sizeof(cmd), "python3 %s %s 1073744397 >/dev/null 2>&1", py, scratch);
	if (system(cmd) != 0) {
		fprintf(stderr, "SKIP test_attrdef_too_large_refused: patcher failed\n");
		unlink(scratch);
		return;
	}
	err = mount_ro(scratch);
	CHECK(err != 0);
	if (!err)
		fprintf(stderr, "FAIL attrdef 1073744397 bytes: oversized $AttrDef mounted\n");
	unlink(scratch);
}

/* ---- 1. the clean rule, and the two implementations agreeing ---------- */

/*
 * A journal with no usable restart page is regenerable, not dirty -- but a v2.0
 * header the vendored checker cannot read is NOT the same thing.
 *
 * Both make ntfs_check_logfile() return false, and treating them alike mounted a
 * genuinely dirty v2.0 volume read-write during development on 2026-09-15.
 * Measured on a real Windows Recovery volume: attaching it to Windows wrote two
 * fresh v1.1 restart pages and mounted it read-write, leaving all 1113 record
 * pages alone. A missing header is a two-page fix; a header that says dirty is
 * not. This pins both.
 */
/* Erase both restart pages, leaving the record pages behind: the shape a real
 * Windows Recovery volume was found in, and what our crash left on 2026-09-13. */
static int erase_restart_pages(const char *img_path)
{
	struct ntfs_image img;
	uint8_t page[PS];
	uint64_t off;
	int fd, err, i;

	err = ntfs_image_open(&img, img_path, true, 0, 0);
	if (err)
		return err;
	fd = open(img_path, O_WRONLY);
	if (fd < 0) { ntfs_image_close(&img); return -errno; }
	memset(page, 0xff, PS);
	for (i = 0; i < 2; i++) {
		off = ntfs_image_map(img.log_runs, img.n_log_runs, img.cluster_size,
				     (uint64_t)i * PS);
		if (off == UINT64_MAX) { close(fd); ntfs_image_close(&img); return -EIO; }
		if (pwrite(fd, page, PS, (off_t)off) != (ssize_t)PS) {
			close(fd); ntfs_image_close(&img); return -EIO;
		}
	}
	/*
	 * Record pages behind the erased header, or this proves nothing: an
	 * all-0xff log is EMPTY, which ntfs_glue_logfile_clean() answers at its
	 * first line without ever reaching the branch under test. The first
	 * version of this helper omitted them and the test passed with the fix
	 * reverted -- caught only because a revert that produces no failures is
	 * treated here as suspicious rather than reassuring.
	 */
	for (i = 4; i < 8; i++) {
		memset(page, 0, PS);
		put32(page + RP_MAGIC, LFS_MAGIC_RCRD);
		put16(page + RP_USA_OFS, RP_HEADER_SIZE);
		put16(page + RP_USA_COUNT, PS / 512 + 1);
		off = ntfs_image_map(img.log_runs, img.n_log_runs, img.cluster_size,
				     (uint64_t)i * PS);
		if (off == UINT64_MAX) { close(fd); ntfs_image_close(&img); return -EIO; }
		if (pwrite(fd, page, PS, (off_t)off) != (ssize_t)PS) {
			close(fd); ntfs_image_close(&img); return -EIO;
		}
	}
	close(fd);
	ntfs_image_close(&img);
	return 0;
}

static void test_headerless_is_not_dirty(void)
{
	struct mount_outcome m;

	printf("test_headerless_is_not_dirty\n");

	/* (a) header erased, records behind it: regenerable, must go read-write. */
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_headerless_is_not_dirty: no fixture\n");
		return;
	}
	if (write_restart_pages(scratch, true, RESTART_VOLUME_IS_CLEAN) == 0 &&
	    erase_restart_pages(scratch) == 0) {
		m = mount_it(scratch);
		checks++;
		if (m.err) {
			failures++;
			fprintf(stderr, "FAIL headerless: mount returned %d\n", m.err);
		} else if (m.read_only) {
			failures++;
			fprintf(stderr, "FAIL headerless: mounted READ-ONLY (reason %d); a missing "
					"restart page is regenerable, not dirty\n", m.ro_reason);
		}
	}
	unlink(scratch);

	/* (b) a header that says dirty must still be refused. */
	if (copy_fixture("basic-4k.img") != 0)
		return;
	if (write_restart_pages(scratch, false, 0) == 0) {
		m = mount_it(scratch);
		checks++;
		if (!m.err && (!m.read_only || m.ro_reason != NTFS_RO_LOGFILE)) {
			failures++;
			fprintf(stderr, "FAIL dirty: expected read-only for an unclean journal, "
					"got ro=%d reason=%d\n", (int)m.read_only, m.ro_reason);
		}
	}
	unlink(scratch);
}

static void test_journal_clean_rule(void)
{
	static const struct {
		const char *what;
		bool closed;
		uint16_t flags;
		bool expect_clean;
	} cases[] = {
		{ "closed, no flag (Win2k clean dismount)", true,  0,                       true  },
		{ "closed, flag set",                       true,  RESTART_VOLUME_IS_CLEAN, true  },
		/* The regression: XP+ leaves the log OPEN across a clean dismount and
		 * marks it with the flag. Requiring "closed AND flag" made this dirty
		 * and held nearly every real Windows volume read-only. */
		{ "open + VOLUME_IS_CLEAN (XP+ clean)",     false, RESTART_VOLUME_IS_CLEAN, true  },
		{ "open, no flag (genuinely dirty)",        false, 0,                       false },
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct ntfs_logfile_analysis an;
		struct mount_outcome m;
		struct ntfs_bdev *dev;
		int err;

		if (copy_fixture("basic-4k.img") != 0) {
			fprintf(stderr, "SKIP test_journal_clean_rule: no fixture\n");
			return;
		}
		if (write_restart_pages(scratch, cases[i].closed, cases[i].flags) != 0) {
			fprintf(stderr, "FAIL: could not write restart pages for '%s'\n", cases[i].what);
			failures++; checks++;
			unlink(scratch);
			continue;
		}

		/* (a) the mount decision */
		m = mount_it(scratch);
		checks++;
		if (m.err) {
			failures++;
			fprintf(stderr, "FAIL mount '%s': %d\n", cases[i].what, m.err);
		} else if (cases[i].expect_clean) {
			if (m.read_only) {
				failures++;
				fprintf(stderr, "FAIL '%s': mounted READ-ONLY (reason %d), expected read-write\n",
					cases[i].what, m.ro_reason);
			}
		} else {
			if (!m.read_only || m.ro_reason != NTFS_RO_LOGFILE) {
				failures++;
				fprintf(stderr, "FAIL '%s': expected read-only for an unclean journal, got ro=%d reason=%d\n",
					cases[i].what, (int)m.read_only, m.ro_reason);
			}
		}

		/* (b) core/logfile must reach the same verdict on the same bytes */
		dev = ntfs_bdev_open_path(scratch, true);
		CHECK(dev != NULL);
		if (dev) {
			err = ntfs_logfile_analyse(dev, &an);
			checks++;
			if (err) {
				failures++;
				fprintf(stderr, "FAIL analyse '%s': %d\n", cases[i].what, err);
			} else if (an.clean != cases[i].expect_clean) {
				failures++;
				fprintf(stderr, "FAIL '%s': core/logfile says clean=%d, expected %d (%s)\n",
					cases[i].what, (int)an.clean, (int)cases[i].expect_clean, an.state);
			}
			/* and it must agree with the mount path */
			checks++;
			if (!m.err && an.clean != m.logfile_clean) {
				failures++;
				fprintf(stderr, "FAIL '%s': the two implementations DISAGREE "
					"(mount says clean=%d, core/logfile says %d)\n",
					cases[i].what, (int)m.logfile_clean, (int)an.clean);
			}
			ntfs_bdev_close(dev);
		}
		unlink(scratch);
	}
	printf("test_journal_clean_rule\n");
}

/* ---- 2. a read-write mount with a non-empty journal ------------------- */

static void test_nonempty_journal_rw(void)
{
	struct mount_outcome m;

	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_nonempty_journal_rw: no fixture\n");
		return;
	}
	/* Clean, but NOT empty: this is what makes ntfs_empty_logfile() actually
	 * run when the volume is switched read-write. With an all-0xff log it
	 * returns at its first line, which is why the crash was never seen. */
	if (write_restart_pages(scratch, false, RESTART_VOLUME_IS_CLEAN) != 0) {
		fprintf(stderr, "FAIL: could not build a non-empty journal\n");
		failures++; checks++; unlink(scratch); return;
	}
	m = mount_it(scratch);
	CHECK(m.err == 0);
	CHECK(!m.read_only);		/* must reach read-write, exercising the empty path */
	unlink(scratch);
	printf("test_nonempty_journal_rw\n");
}

/* ---- 3. probe_light must match probe -------------------------------- */

static void test_probe_light_matches(void)
{
	static const char *names[] = { "basic-4k.img", "names.img", "cluster-512.img",
				       "cluster-64k.img", "attrlist.img",
				       "compressed-sparse.img", "empty.img" };
	char path[1024];
	int any = 0;

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		struct ntfs_volume_info full, light;
		struct ntfs_bdev *dev;
		int rf, rl;

		snprintf(path, sizeof(path), "%s/%s", images_dir(), names[i]);
		if (access(path, R_OK) != 0)
			continue;
		any = 1;

		dev = ntfs_bdev_open_path(path, true);
		CHECK(dev != NULL);
		if (!dev)
			continue;
		rf = ntfs_probe(dev, &full);
		rl = ntfs_probe_light(dev, &light);
		ntfs_bdev_close(dev);

		CHECK(rf == 0);
		CHECK(rl == 0);
		if (rf || rl)
			continue;
		/* Everything the light probe claims to fill must match the full one.
		 * Free space and the hibernation/journal state are deliberately not
		 * filled by the light probe and are not compared. */
		checks++;
		if (strcmp(full.label, light.label) != 0) {
			failures++;
			fprintf(stderr, "FAIL %s: label '%s' vs light '%s'\n",
				names[i], full.label, light.label);
		}
		CHECK(full.serial == light.serial);
		CHECK(full.major_ver == light.major_ver);
		CHECK(full.minor_ver == light.minor_ver);
		CHECK(full.cluster_size == light.cluster_size);
		CHECK(full.sector_size == light.sector_size);
		CHECK(full.mft_record_size == light.mft_record_size);
		CHECK(full.total_clusters == light.total_clusters);
		CHECK(full.dirty == light.dirty);
	}
	if (!any)
		fprintf(stderr, "SKIP test_probe_light_matches: no fixtures\n");
	printf("test_probe_light_matches\n");
}

/* ---- 4. exactly one device flush per sync ---------------------------- */

static int flush_count;
static unsigned long write_count;
static const struct ntfs_bdev_ops *real_ops;
static struct ntfs_bdev_ops counting_ops;

/*
 * Two more things the wrapper can do, both off unless a case sets them: keep
 * where each write landed (the first MAX_KEPT of them), and refuse the next
 * fail_times writes that touch [fail_lo, fail_hi).
 */
#define MAX_KEPT 16
static bool keep_writes;
static unsigned kept;
static uint64_t kept_off[MAX_KEPT], kept_len[MAX_KEPT];
static uint64_t fail_lo, fail_hi;
static int fail_times, failed_writes;
static unsigned long writes_after_fail;	/* writes that went through after a refused one */

static ssize_t c_pread(struct ntfs_bdev *d, void *b, size_t c, u64 o) { return real_ops->pread(d, b, c, o); }
static ssize_t c_pwrite(struct ntfs_bdev *d, const void *b, size_t c, u64 o)
{
	write_count++;
	if (fail_times && o < fail_hi && o + c > fail_lo) {
		fail_times--;
		failed_writes++;
		return -EIO;
	}
	if (failed_writes)
		writes_after_fail++;
	if (keep_writes && kept < MAX_KEPT) {
		kept_off[kept] = o;
		kept_len[kept] = c;
		kept++;
	}
	return real_ops->pwrite(d, b, c, o);
}
static int c_flush(struct ntfs_bdev *d) { flush_count++; return real_ops->flush(d); }
static void c_close(struct ntfs_bdev *d) { real_ops->close(d); }

/*
 * Retiring a clean journal must cost two pages, not the whole log.
 *
 * ntfs_empty_logfile() -- upstream's, and what ntfs-3g's "recover" does -- walks
 * every page from VCN 0 writing 0xff, and destroys the two restart pages FIRST.
 * Measured at the device on a real Windows volume, a read-write mount that
 * changed nothing else cost 1420 writes and 5.5 MiB; a 64 MiB journal makes that
 * 16384 pages. A crash inside that loop leaves a journal full of recoverable
 * work with nothing left to reach it by, which is what this driver did to a
 * user's disk on 2026-09-13.
 *
 * ntfs_logfile_mark_clean_device() writes two restart pages, last, and leaves
 * what Windows leaves on a clean dismount -- verified field by field against a
 * real Windows safe-removal (E1). This pins the cost, because a regression here
 * is silent: the volume still mounts, it just writes thousands of pages again.
 */
static void test_rw_mount_retires_the_journal_in_two_writes(void)
{
	struct ntfs_mount_options o = { .flags = 0, .uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	int err;

	printf("test_rw_mount_retires_the_journal_in_two_writes\n");

	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_rw_mount_retires_the_journal_in_two_writes: no fixture\n");
		return;
	}
	/* Clean but NOT empty: an empty journal is skipped at the first line and
	 * this would measure nothing. erase_restart_pages() writes record pages
	 * for exactly this reason, so reuse its second half by writing a valid
	 * header over the top of them. */
	if (erase_restart_pages(scratch) != 0 ||
	    write_restart_pages(scratch, true, RESTART_VOLUME_IS_CLEAN) != 0) {
		fprintf(stderr, "SKIP: could not build a non-empty clean journal\n");
		unlink(scratch);
		return;
	}

	dev = ntfs_bdev_open_path(scratch, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	real_ops = dev->ops;
	counting_ops = *real_ops;
	counting_ops.pread = c_pread; counting_ops.pwrite = c_pwrite;
	counting_ops.flush = c_flush; counting_ops.close = c_close;
	dev->ops = &counting_ops;

	write_count = 0;
	err = ntfs_mount(dev, &o, &vol);
	CHECK(err == 0);
	if (!err) {
		checks++;
		if (write_count > 8) {
			failures++;
			fprintf(stderr, "FAIL: retiring a clean journal took %lu device writes. "
					"Two restart pages is the whole job; the full erase is "
					"thousands, and destroys them first.\n", write_count);
		}
		ntfs_unmount(vol);
	}
	unlink(scratch);
}


static void test_one_flush_per_sync(void)
{
	struct ntfs_mount_options o = { .flags = 0, .uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	char buf[4096];
	int err;

	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_one_flush_per_sync: no fixture\n");
		return;
	}
	dev = ntfs_bdev_open_path(scratch, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	real_ops = dev->ops;
	counting_ops = *real_ops;
	counting_ops.pread = c_pread; counting_ops.pwrite = c_pwrite;
	counting_ops.flush = c_flush; counting_ops.close = c_close;
	dev->ops = &counting_ops;

	err = ntfs_mount(dev, &o, &vol);
	CHECK(err == 0);
	if (err) { unlink(scratch); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);

	memset(buf, 'x', sizeof(buf));
	err = ntfs_create(root, "flushtest.bin", 0100644, &f);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_write(f, buf, sizeof(buf), 0) == (ssize_t)sizeof(buf));

		/*
		 * One volume sync must cost two device flushes: the
		 * sync's own final flush, plus one retirement
		 * barrier. Round 280 paid the barrier per bitmap
		 * retirement; round 283 defers retirements to a
		 * queue flushed behind one barrier at checkpoint,
		 * at sync (reusing the sync's barrier) or when a
		 * queued cluster is notified again — this shape's
		 * writeback re-notifies a queued cluster, so the
		 * queue flushes mid-sync and pays its barrier there.
		 * (It used to cost three before the
		 * sync_blockdev()/blkdev_issue_flush() deduplication;
		 * sync_blockdev() is page-cache writeback in Linux
		 * and issues no barrier.)
		 */
		flush_count = 0;
		CHECK(ntfs_volume_sync(vol) == 0);
		checks++;
		if (flush_count != 2) {
			failures++;
			fprintf(stderr, "FAIL: ntfs_volume_sync issued %d device flushes, expected 2\n",
				flush_count);
		}

		/* And a second sync with nothing dirty still issues exactly one. */
		flush_count = 0;
		CHECK(ntfs_volume_sync(vol) == 0);
		checks++;
		if (flush_count != 1) {
			failures++;
			fprintf(stderr, "FAIL: idle ntfs_volume_sync issued %d flushes, expected 1\n",
				flush_count);
		}
		ntfs_inode_put(f);
	}
	ntfs_inode_put(root);
	ntfs_unmount(vol);
	unlink(scratch);
	printf("test_one_flush_per_sync\n");
}

/* ---- 5. unmounting a read-only volume writes nothing ------------------ */

/*
 * Finding 33 in docs/UPSTREAM-BUGS.md. ntfs_unmount() skips its sync on a
 * read-only volume, but the teardown after it ran the platform's
 * sync_filesystem(), which, unlike Linux's, does not return early for a
 * read-only super block. ntfs_sync_fs() cleared VOLUME_IS_DIRTY, and every
 * dirty inode was written.
 *
 *   ro_unmount_keeps_dirty  A volume marked dirty is mounted read-only for
 *                        that very reason ("run chkdsk in Windows"). Its
 *                        unmount wrote $Volume's record and its $MFTMirr copy
 *                        with the flag cleared, so Windows would not run
 *                        chkdsk. Measured on empty.img: 2 writes, flags 0x0001
 *                        to 0x0000. The same with a read-only mount by request,
 *                        with a read-write mount the flag refused, and with
 *                        ntfs_probe(), which the extension's check runs.
 *   error_ro_unmount     A read-write volume that an error took read-only had
 *                        every dirty inode written at unmount, whatever the
 *                        failed operation had left half done, and the flag
 *                        cleared. Now the unmount's one write is the flag, set,
 *                        in $Volume's record and its copy, so that chkdsk runs.
 *   errors_rw_unmount    U23. An error that leaves the volume writable: the MFT
 *                        allocator offers a record that $MFT's bitmap calls
 *                        free, finds it in use, warns "Unmount and run chkdsk",
 *                        sets NVolErrors() and takes another. ntfs_sync_fs()
 *                        cleared VOLUME_IS_DIRTY all the same, at every sync
 *                        and at unmount, so chkdsk was never asked for.
 *
 * error_ro_unmount also unmounts with dirty inodes that nothing holds. The
 * teardown left them to sb_free(), after put_super had freed the volume, and
 * evicting a dirty inode writes it through ni->vol. The test runs with
 * MallocScribble set (CMakeLists.txt), so that a freed volume reads as 0x55
 * bytes and a use of it crashes.
 */
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t get64(const uint8_t *p)
{
	uint64_t v = 0;

	for (int i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

/* Where $Volume's record (MFT record 3) lies on the image, in $MFT and in
 * $MFTMirr, its size, and the byte offset of the volume flags in each copy. */
struct vol_rec {
	uint64_t rec[2], flags[2];
	uint32_t size;
};

static long find_vol_flags(int fd, uint64_t rec_off, uint32_t size)
{
	uint8_t r[4096];
	uint32_t a;

	if (size > sizeof(r) || pread(fd, r, size, (off_t)rec_off) != (ssize_t)size ||
	    memcmp(r, "FILE", 4))
		return -1;
	for (a = get16(r + 0x14); a + 0x18 <= size; a += get32(r + a + 4)) {
		uint32_t type = get32(r + a);

		if (type == 0xffffffffu || get32(r + a + 4) < 0x18)
			return -1;
		if (type == 0x70)	/* $VOLUME_INFORMATION; flags at +0x0a */
			return (long)(rec_off + a + get16(r + a + 0x14) + 0x0a);
	}
	return -1;
}

static int locate_vol_rec(const char *path, struct vol_rec *v)
{
	uint8_t bs[512];
	uint64_t cs;
	int8_t c;
	int fd, i;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	if (pread(fd, bs, sizeof(bs), 0) != (ssize_t)sizeof(bs)) {
		close(fd);
		return -1;
	}
	cs = (uint64_t)get16(bs + 0x0b) * bs[0x0d];
	c = (int8_t)bs[0x40];
	v->size = c > 0 ? (uint32_t)(c * cs) : 1u << -c;
	v->rec[0] = get64(bs + 0x30) * cs + 3 * (uint64_t)v->size;
	v->rec[1] = get64(bs + 0x38) * cs + 3 * (uint64_t)v->size;
	for (i = 0; i < 2; i++) {
		long o = find_vol_flags(fd, v->rec[i], v->size);

		if (o < 0) {
			close(fd);
			return -1;
		}
		v->flags[i] = (uint64_t)o;
	}
	close(fd);
	return 0;
}

/* The volume flags as the image holds them, in $MFT's copy; -1 on error. */
static int vol_flags_on_disk(const char *path, const struct vol_rec *v, int copy)
{
	uint8_t f[2];
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = pread(fd, f, 2, (off_t)v->flags[copy]);
	close(fd);
	return n == 2 ? get16(f) : -1;
}

/* Set @bits in the volume flags of both copies of $Volume's record. */
static int set_vol_flags_on_disk(const char *path, const struct vol_rec *v, uint16_t bits)
{
	int fd = open(path, O_RDWR), i;

	if (fd < 0)
		return -1;
	for (i = 0; i < 2; i++) {
		uint8_t f[2];

		if (pread(fd, f, 2, (off_t)v->flags[i]) != 2) {
			close(fd);
			return -1;
		}
		put16(f, get16(f) | bits);
		if (pwrite(fd, f, 2, (off_t)v->flags[i]) != 2) {
			close(fd);
			return -1;
		}
	}
	close(fd);
	return 0;
}

/* Set VOLUME_IS_DIRTY in both copies, as a session that did not finish
 * leaves it, or Windows when it flags the disk for chkdsk. */
static int mark_dirty_on_disk(const char *path, const struct vol_rec *v)
{
	return set_vol_flags_on_disk(path, v, 0x0001);
}

/* ntfsck -n on @path, if $NTFSCK is usable. */
static void fsck_image(const char *path, const char *what)
{
	const char *ck = getenv("NTFSCK");
	char cmd[2048];
	int rc;

	if (!ck || !*ck || access(ck, X_OK) != 0) {
		fprintf(stderr, "SKIP ntfsck after %s: $NTFSCK not usable\n", what);
		return;
	}
	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' >/dev/null 2>&1", ck, path);
	rc = system(cmd);
	checks++;
	if (rc == -1 || !WIFEXITED(rc) || WEXITSTATUS(rc) != 0) {
		failures++;
		fprintf(stderr, "FAIL ntfsck -n after %s: exit %d\n", what,
			WIFEXITED(rc) ? WEXITSTATUS(rc) : -1);
	}
}

/* ntfsck -n on @path, expecting it to find errors (exit != 0). The
 * §1.6 oracle for the B2/B3 under-claim fixtures: ntfsck catches the
 * $Bitmap class (both fixtures exit 4, probed 15 Dec 2026).
 * Skipped, not failed, when $NTFSCK is unusable, like fsck_image. */
static void fsck_image_expects_errors(const char *path, const char *what)
{
	const char *ck = getenv("NTFSCK");
	char cmd[2048];
	int rc;

	if (!ck || !*ck || access(ck, X_OK) != 0) {
		fprintf(stderr, "SKIP ntfsck after %s: $NTFSCK not usable\n", what);
		return;
	}
	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' >/dev/null 2>&1", ck, path);
	rc = system(cmd);
	checks++;
	if (rc == -1 || !WIFEXITED(rc) || WEXITSTATUS(rc) == 0) {
		failures++;
		fprintf(stderr, "FAIL ntfsck -n after %s: expected errors, exit %d\n",
			what, WIFEXITED(rc) ? WEXITSTATUS(rc) : -1);
	}
}

static struct ntfs_bdev *open_counting_mode(const char *path, bool read_only)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, read_only);

	if (!dev)
		return NULL;
	real_ops = dev->ops;
	counting_ops = *real_ops;
	counting_ops.pread = c_pread; counting_ops.pwrite = c_pwrite;
	counting_ops.flush = c_flush; counting_ops.close = c_close;
	dev->ops = &counting_ops;
	return dev;
}

static struct ntfs_bdev *open_counting(const char *path)
{
	return open_counting_mode(path, false);
}

/*
 * One way of opening a volume marked dirty: a mount with @flags,
 * which must return @want_err and, when it mounts, be read-only for
 * @want_reason; or, with @probe, ntfs_probe(), which mounts read-only by
 * request and unmounts. None of it may write to the device.
 */
struct dirty_case {
	const char *what;
	bool probe;
	uint32_t flags;
	int want_err, want_reason;
};

static void ro_unmount_case(const struct dirty_case *c)
{
	struct ntfs_mount_options o = { .flags = c->flags, .uid = 0, .gid = 0,
					.fmask = 022, .dmask = 022 };
	const char *what = c->what;
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	struct vol_rec v;
	int err, fl;

	if (copy_fixture("empty.img") != 0) {
		fprintf(stderr, "SKIP ro_unmount_keeps_dirty: no fixture\n");
		return;
	}
	err = locate_vol_rec(scratch, &v);
	CHECK(err == 0);
	if (err || mark_dirty_on_disk(scratch, &v) != 0) {
		CHECK(!"mark the fixture dirty");
		unlink(scratch);
		return;
	}
	dev = open_counting(scratch);
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	write_count = 0;
	if (c->probe) {
		memset(&info, 0, sizeof(info));
		CHECK(ntfs_probe(dev, &info) == 0);
		CHECK(info.dirty);
	} else {
		err = ntfs_mount(dev, &o, &vol);
		CHECK(err == c->want_err);
		if (!err) {
			CHECK(ntfs_volume_get_info(vol, &info) == 0);
			CHECK(info.read_only);
			CHECK(info.ro_reason == c->want_reason);
			ntfs_unmount(vol);
		}
	}
	ntfs_bdev_close(dev);
	checks++;
	if (write_count) {
		failures++;
		fprintf(stderr, "FAIL ro_unmount_keeps_dirty (%s): a volume that was never "
			"writable got %lu device writes\n", what, write_count);
	}
	for (int i = 0; i < 2; i++) {
		fl = vol_flags_on_disk(scratch, &v, i);
		checks++;
		if (fl < 0 || !(fl & 0x0001)) {
			failures++;
			fprintf(stderr, "FAIL ro_unmount_keeps_dirty (%s): VOLUME_IS_DIRTY is "
				"gone from %s afterwards (flags %#x)\n", what,
				i ? "$MFTMirr" : "$MFT", fl);
		}
	}
	fsck_image(scratch, what);
	unlink(scratch);
}

static void test_ro_unmount_keeps_dirty(void)
{
	static const struct dirty_case cases[] = {
		{ "read-only fallback", false, NTFS_MOUNT_RDONLY_FALLBACK, 0, NTFS_RO_DIRTY },
		{ "read-only by request", false, NTFS_MOUNT_RDONLY, 0, NTFS_RO_REQUESTED },
		{ "read-write mount refused", false, 0, -EROFS, 0 },
		{ "ntfs_probe", true, 0, 0, 0 },
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
		ro_unmount_case(&cases[i]);
	printf("test_ro_unmount_keeps_dirty\n");
}

/* Does [off, off + len) lie inside one of @v's two records? */
static bool in_vol_rec(const struct vol_rec *v, uint64_t off, uint64_t len)
{
	for (int i = 0; i < 2; i++)
		if (off >= v->rec[i] && off + len <= v->rec[i] + v->size)
			return true;
	return false;
}

/* Bytes that differ between @a and @b outside @v's two records; -1 on error. */
static long long diff_outside(const char *a, const char *b, const struct vol_rec *v)
{
	static uint8_t x[1 << 16], y[1 << 16];
	long long n = 0;
	uint64_t off = 0;
	int fa = open(a, O_RDONLY), fb = open(b, O_RDONLY);
	ssize_t ra, rb;

	if (fa < 0 || fb < 0) {
		if (fa >= 0) close(fa);
		if (fb >= 0) close(fb);
		return -1;
	}
	while ((ra = read(fa, x, sizeof(x))) > 0) {
		rb = read(fb, y, (size_t)ra);
		if (rb != ra) { n = -1; break; }
		for (ssize_t i = 0; i < ra; i++)
			if (x[i] != y[i] && !in_vol_rec(v, off + (uint64_t)i, 1))
				n++;
		off += (uint64_t)ra;
	}
	close(fa);
	close(fb);
	return n;
}

static int copy_file(const char *from, const char *to)
{
	static char buf[1 << 16];
	int in = open(from, O_RDONLY), out;
	ssize_t n;

	if (in < 0)
		return -1;
	out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) { close(in); return -1; }
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, (size_t)n) != n) { n = -1; break; }
	close(in);
	close(out);
	return n < 0 ? -1 : 0;
}

static void test_error_ro_unmount(void)
{
	struct ntfs_mount_options o = { .flags = 0, .uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	static uint8_t buf[65536];
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *a = NULL, *b = NULL;
	struct vol_rec v;
	char snap[1100];
	long long diff;
	int err, fl, fs_err;
	unsigned i, in_rec = 0;

	printf("test_error_ro_unmount\n");
	if (copy_fixture("empty.img") != 0) {
		fprintf(stderr, "SKIP test_error_ro_unmount: no fixture\n");
		return;
	}
	snprintf(snap, sizeof(snap), "%s.after-error", scratch);
	err = locate_vol_rec(scratch, &v);
	CHECK(err == 0);
	dev = err ? NULL : open_counting(scratch);
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	err = ntfs_mount(dev, &o, &vol);
	CHECK(err == 0);
	if (err) { ntfs_bdev_close(dev); unlink(scratch); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);

	/* A file, synced: the volume is clean on the disk again after this. */
	memset(buf, 'a', sizeof(buf));
	CHECK(ntfs_create(root, "a.bin", 0100644, &a) == 0);
	if (!a) goto out;
	CHECK(ntfs_write(a, buf, sizeof(buf), 0) == (ssize_t)sizeof(buf));
	CHECK(ntfs_fsync(a, false) == 0);
	CHECK(ntfs_volume_sync(vol) == 0);
	fl = vol_flags_on_disk(scratch, &v, 0);
	CHECK(fl >= 0 && !(fl & 0x0001));

	/* Then changes nobody syncs: more of a.bin, and a second file that
	 * nothing will hold when the volume is unmounted. */
	memset(buf, 'b', sizeof(buf));
	CHECK(ntfs_write(a, buf, sizeof(buf), sizeof(buf)) == (ssize_t)sizeof(buf));
	CHECK(ntfs_create(root, "b.bin", 0100644, &b) == 0);
	if (b) {
		CHECK(ntfs_write(b, buf, 4096, 0) == 4096);
		ntfs_inode_put(b);
		b = NULL;
	}

	/* The error: the next write into $MFT is refused, which is a.bin's
	 * record when it is synced, and ntfs_error() takes the volume read-only. */
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	fail_lo = v.rec[0] - 3 * (uint64_t)v.size;
	fail_hi = fail_lo + info.total_mft_records * (uint64_t)v.size;
	failed_writes = 0;
	fail_times = 1;
	fs_err = ntfs_fsync(a, false);
	fail_times = 0;
	printf("  error_ro_unmount: ntfs_fsync %d, %d write(s) refused\n", fs_err, failed_writes);
	CHECK(failed_writes == 1);
	CHECK(fs_err != 0);
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	CHECK(info.read_only);
	CHECK(info.ro_reason == NTFS_RO_ERRORS);
	ntfs_inode_put(a);
	a = NULL;
	ntfs_inode_put(root);
	root = NULL;

	/* What the error left on the disk, to compare the unmount with. */
	CHECK(copy_file(scratch, snap) == 0);
	kept = 0;
	write_count = 0;
	keep_writes = true;
	ntfs_unmount(vol);
	vol = NULL;
	keep_writes = false;
	ntfs_bdev_close(dev);
	dev = NULL;

	for (i = 0; i < kept; i++)
		in_rec += in_vol_rec(&v, kept_off[i], kept_len[i]);
	printf("  error_ro_unmount: the unmount made %lu device writes, %u of them into "
	       "$Volume's record\n", write_count, in_rec);
	checks++;
	if (write_count != 2 || in_rec != 2) {
		failures++;
		fprintf(stderr, "FAIL error_ro_unmount: the unmount made %lu device writes, %u of "
			"them into $Volume's record and its copy; expected those two alone\n",
			write_count, in_rec);
	}
	diff = diff_outside(scratch, snap, &v);
	checks++;
	if (diff != 0) {
		failures++;
		fprintf(stderr, "FAIL error_ro_unmount: the unmount changed %lld bytes of the "
			"image outside $Volume's record\n", diff);
	}
	for (int c = 0; c < 2; c++) {
		fl = vol_flags_on_disk(scratch, &v, c);
		checks++;
		if (fl < 0 || !(fl & 0x0001)) {
			failures++;
			fprintf(stderr, "FAIL error_ro_unmount: VOLUME_IS_DIRTY is not set in %s "
				"after the unmount (flags %#x)\n", c ? "$MFTMirr" : "$MFT", fl);
		}
	}
	/*
	 * Not ntfsck -n here: it would judge what the fsync left, which the
	 * comparison above shows the unmount did not touch. The device refused
	 * a.bin's record, and the fsync went on after the error: 8 more writes,
	 * root's index among them. That index names b.bin, whose record was
	 * never written, and ntfsck reports the entry corrupted. The unmount used
	 * to complete that by writing everything, then marked the volume clean;
	 * now it leaves it dirty, so that chkdsk repairs it.
	 */
out:
	if (a) ntfs_inode_put(a);
	if (root) ntfs_inode_put(root);
	if (vol) ntfs_unmount(vol);
	if (dev) ntfs_bdev_close(dev);
	unlink(scratch);
	unlink(snap);
}

/*
 * Where the first run of attribute @type in MFT record @rec lies on the image:
 * its byte offset, or -1, and its length in *@bytes. The record is counted
 * from the start of $MFT, which holds for every record of these small
 * fixtures, and read with its fixups undone. The attribute must be
 * non-resident.
 */
static long long attr_first_run(const char *path, uint64_t rec, uint32_t type,
				uint64_t *bytes)
{
	uint8_t bs[512], r[4096];
	uint64_t cs, len = 0;
	uint32_t size, a;
	int64_t lcn = 0;
	long long ret = -1;
	int8_t c;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -1;
	if (pread(fd, bs, sizeof(bs), 0) != (ssize_t)sizeof(bs))
		goto out;
	cs = (uint64_t)get16(bs + 0x0b) * bs[0x0d];
	c = (int8_t)bs[0x40];
	size = c > 0 ? (uint32_t)(c * cs) : 1u << -c;
	if (size > sizeof(r) ||
	    pread(fd, r, size, (off_t)(get64(bs + 0x30) * cs + rec * size)) != (ssize_t)size ||
	    memcmp(r, "FILE", 4))
		goto out;
	/* Undo the fixups: the update sequence holds the last two bytes of
	 * every 512-byte block. */
	for (uint32_t i = 1; i < get16(r + 6) && i * 512u <= size; i++)
		memcpy(r + i * 512u - 2, r + get16(r + 4) + 2u * i, 2);
	for (a = get16(r + 0x14); a + 0x48 <= size; a += get32(r + a + 4)) {
		const uint8_t *p;
		int ls, os, i;

		if (get32(r + a) == 0xffffffffu || get32(r + a + 4) < 0x18)
			break;
		if (get32(r + a) != type)
			continue;
		if (!r[a + 8])			/* resident */
			break;
		p = r + a + get16(r + a + 0x20);	/* the first mapping pair */
		ls = p[0] & 0x0f;
		os = p[0] >> 4;
		if (p + 1 + ls + os > r + size || !ls || !os || os > 7)
			break;
		for (i = ls; i > 0; i--)
			len = len << 8 | p[i];
		for (i = ls + os; i > ls; i--)
			lcn = lcn << 8 | p[i];
		*bytes = len * cs;
		ret = (long long)((uint64_t)lcn * cs);
		break;
	}
out:
	close(fd);
	return ret;
}

/* The byte of $MFT's bitmap on the image that holds the bit of MFT record
 * @rec, or -1: record 0's $BITMAP, one run on a small volume. */
static long long mft_bitmap_byte(const char *path, uint64_t rec)
{
	uint64_t bytes = 0;
	long long at = attr_first_run(path, 0, 0xb0, &bytes);

	return at >= 0 && rec / 8 < bytes ? at + (long long)(rec / 8) : -1;
}

static void test_errors_rw_unmount(void)
{
	struct ntfs_mount_options o = { .flags = 0, .uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct vol_rec v;
	uint64_t x_no = 0, y_no = 0;
	long long at = -1;
	uint8_t byte = 0, bit;
	int err, fl, fd;

	printf("test_errors_rw_unmount\n");
	if (copy_fixture("empty.img") != 0) {
		fprintf(stderr, "SKIP test_errors_rw_unmount: no fixture\n");
		return;
	}
	err = locate_vol_rec(scratch, &v);
	CHECK(err == 0);
	if (err)
		goto out;

	/* x.bin, in the first record the MFT allocator gives out. */
	dev = ntfs_bdev_open_path(scratch, false);
	CHECK(dev != NULL);
	if (!dev)
		goto out;
	err = ntfs_mount(dev, &o, &vol);
	CHECK(err == 0);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_create(root, "x.bin", 0100644, &f) == 0);
	if (f) {
		x_no = ntfs_inode_number(f);
		ntfs_inode_put(f);
		f = NULL;
	}
	ntfs_inode_put(root);
	root = NULL;
	CHECK(ntfs_unmount(vol) == 0);
	vol = NULL;
	ntfs_bdev_close(dev);
	dev = NULL;

	/* Its bit cleared in $MFT's bitmap: free there, in use in the record. */
	if (x_no)
		at = mft_bitmap_byte(scratch, x_no);
	CHECK(at >= 0);
	if (at < 0)
		goto out;
	bit = (uint8_t)(1u << (x_no % 8));
	fd = open(scratch, O_RDWR);
	CHECK(fd >= 0);
	if (fd < 0)
		goto out;
	CHECK(pread(fd, &byte, 1, (off_t)at) == 1 && (byte & bit));
	byte &= (uint8_t)~bit;
	CHECK(pwrite(fd, &byte, 1, (off_t)at) == 1);
	close(fd);

	/*
	 * y.bin: the allocator offers x.bin's record again, finds it in use, and
	 * takes another one. That error does not call ntfs_error(), so the
	 * volume stays writable.
	 */
	dev = ntfs_bdev_open_path(scratch, false);
	CHECK(dev != NULL);
	if (!dev)
		goto out;
	err = ntfs_mount(dev, &o, &vol);
	CHECK(err == 0);
	if (err)
		goto out;
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_create(root, "y.bin", 0100644, &f) == 0);
	if (f) {
		y_no = ntfs_inode_number(f);
		ntfs_inode_put(f);
		f = NULL;
	}
	printf("  errors_rw_unmount: x.bin in record %" PRIu64 ", y.bin in record %" PRIu64 "\n",
	       x_no, y_no);
	CHECK(y_no != 0 && y_no != x_no);
	CHECK(ntfs_lookup(root, "x.bin", &f) == 0);
	if (f) {
		CHECK(ntfs_inode_number(f) == x_no);
		ntfs_inode_put(f);
		f = NULL;
	}
	ntfs_inode_put(root);
	root = NULL;
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	CHECK(!info.read_only);

	/* The volume has errors: neither a sync nor the unmount marks it clean. */
	CHECK(ntfs_volume_sync(vol) == 0);
	fl = vol_flags_on_disk(scratch, &v, 0);
	checks++;
	if (fl < 0 || !(fl & 0x0001)) {
		failures++;
		fprintf(stderr, "FAIL errors_rw_unmount: a sync after the error cleared "
			"VOLUME_IS_DIRTY (flags %#x)\n", fl);
	}
	ntfs_unmount(vol);
	vol = NULL;
	ntfs_bdev_close(dev);
	dev = NULL;
	for (int i = 0; i < 2; i++) {
		fl = vol_flags_on_disk(scratch, &v, i);
		checks++;
		if (fl < 0 || !(fl & 0x0001)) {
			failures++;
			fprintf(stderr, "FAIL errors_rw_unmount: VOLUME_IS_DIRTY is not set in %s "
				"after the unmount (flags %#x)\n", i ? "$MFTMirr" : "$MFT", fl);
		}
	}
	/* The allocator set the bit again, so the flag is all ntfsck finds. */
	fsck_image(scratch, "errors_rw_unmount");
out:
	if (root) ntfs_inode_put(root);
	if (vol) ntfs_unmount(vol);
	if (dev) ntfs_bdev_close(dev);
	unlink(scratch);
}


/* ---- 6. a failed discard of the hibernation image ----------------------- */

/*
 * Finding 34 in docs/UPSTREAM-BUGS.md. With NTFS_MOUNT_DISCARD_HIBERNATION,
 * ntfs_mount() switches a hibernated volume read-write, then zeroes the header
 * of hiberfil.sys. When the zeroing failed, the volume stayed read-write
 * though the log said "staying read-only". With the read-only fallback, the
 * mount succeeded with a volume that took writes and that
 * ntfs_volume_get_info() reported writable. Without it, the failed mount's
 * teardown synced the volume, and U23 then set VOLUME_IS_DIRTY on it.
 *
 * The volume is made here: empty.img with a hiberfil.sys whose header starts
 * "hibr". The device refuses the header's write, which the discard makes
 * straight to the disk. Its two earlier writes, the journal's restart pages,
 * are what any read-write mount writes; nothing may follow the refused one.
 */
/*
 * Windows hibernated on @path: a hiberfil.sys in the root whose header starts
 * "hibr". Returns where the header lies on the image, or -1.
 */
static long long make_hibernated(const char *path)
{
	struct ntfs_mount_options o = { .flags = 0, .uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	static uint8_t buf[8192];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	uint64_t hib_no = 0, run = 0;
	long long hib = -1;
	int err;

	dev = ntfs_bdev_open_path(path, false);
	CHECK(dev != NULL);
	if (!dev)
		return -1;
	err = ntfs_mount(dev, &o, &vol);
	CHECK(err == 0);
	if (err) {
		ntfs_bdev_close(dev);
		return -1;
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	if (root) {
		CHECK(ntfs_create(root, "hiberfil.sys", 0100644, &f) == 0);
		if (f) {
			memset(buf, 'H', sizeof(buf));
			memcpy(buf, "hibr", 4);
			CHECK(ntfs_write(f, buf, sizeof(buf), 0) == (ssize_t)sizeof(buf));
			hib_no = ntfs_inode_number(f);
			ntfs_inode_put(f);
		}
		ntfs_inode_put(root);
	}
	CHECK(ntfs_unmount(vol) == 0);
	ntfs_bdev_close(dev);
	if (hib_no)
		hib = attr_first_run(path, hib_no, 0x80, &run);
	CHECK(hib >= 0 && run >= 4096);
	return hib;
}

static void discard_case(const char *what, uint32_t flags, int want_err)
{
	struct ntfs_mount_options o = { .flags = 0, .uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct vol_rec v;
	long long hib = -1;
	uint8_t magic[4] = { 0 };
	int err, fl, fd;

	if (copy_fixture("empty.img") != 0) {
		fprintf(stderr, "SKIP failed_discard: no fixture\n");
		return;
	}
	err = locate_vol_rec(scratch, &v);
	CHECK(err == 0);
	if (err)
		goto out;

	/* Windows hibernated on it: hiberfil.sys in the root, a header to resume. */
	hib = make_hibernated(scratch);
	if (hib < 0)
		goto out;

	/* The discard switches it read-write; then the header's write is refused. */
	dev = open_counting(scratch);
	CHECK(dev != NULL);
	if (!dev)
		goto out;
	o.flags = flags;
	fail_lo = (uint64_t)hib;
	fail_hi = fail_lo + 4096;
	failed_writes = 0;
	writes_after_fail = 0;
	fail_times = 1;
	err = ntfs_mount(dev, &o, &vol);
	fail_times = 0;
	printf("  failed_discard (%s): mount %d, %d write(s) refused\n", what, err, failed_writes);
	CHECK(failed_writes == 1);
	CHECK(err == want_err);
	if (!err) {
		CHECK(ntfs_volume_get_info(vol, &info) == 0);
		CHECK(info.read_only);
		CHECK(info.ro_reason == NTFS_RO_HIBERNATED);
		CHECK(info.hibernated);
		CHECK(ntfs_volume_root(vol, &root) == 0);
		CHECK(ntfs_create(root, "after.txt", 0100644, &f) == -EROFS);
		if (f) {
			ntfs_inode_put(f);
			f = NULL;
		}
		CHECK(ntfs_lookup(root, "hiberfil.sys", &f) == 0);
		if (f) {
			CHECK(ntfs_write(f, "x", 1, 0) == -EROFS);
			ntfs_inode_put(f);
			f = NULL;
		}
		ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		vol = NULL;
	}
	ntfs_bdev_close(dev);
	dev = NULL;
	checks++;
	if (writes_after_fail) {
		failures++;
		fprintf(stderr, "FAIL failed_discard (%s): %lu device writes after the "
			"header's write was refused\n", what, writes_after_fail);
	}

	/* Still hibernated on the disk, and not marked dirty by us. */
	fd = open(scratch, O_RDONLY);
	CHECK(fd >= 0 && pread(fd, magic, 4, (off_t)hib) == 4);
	if (fd >= 0)
		close(fd);
	CHECK(memcmp(magic, "hibr", 4) == 0);
	for (int i = 0; i < 2; i++) {
		fl = vol_flags_on_disk(scratch, &v, i);
		checks++;
		if (fl < 0 || (fl & 0x0001)) {
			failures++;
			fprintf(stderr, "FAIL failed_discard (%s): VOLUME_IS_DIRTY was set on "
				"the hibernated volume, in %s (flags %#x)\n", what,
				i ? "$MFTMirr" : "$MFT", fl);
		}
	}
out:
	fail_times = 0;
	failed_writes = 0;
	if (f) ntfs_inode_put(f);
	if (root) ntfs_inode_put(root);
	if (vol) ntfs_unmount(vol);
	if (dev) ntfs_bdev_close(dev);
	unlink(scratch);
}

static void test_failed_discard_stays_read_only(void)
{
	discard_case("read-only fallback",
		     NTFS_MOUNT_DISCARD_HIBERNATION | NTFS_MOUNT_RDONLY_FALLBACK, 0);
	discard_case("no fallback", NTFS_MOUNT_DISCARD_HIBERNATION, -EROFS);
	printf("test_failed_discard_stays_read_only\n");
}


static bool have_fixture(const char *name);	/* defined below, §9 fixtures */

/*
 * test_failed_discard_leaves_journal_untouched - sweep B5, defect 1.
 *
 * The discard used to call ntfs_glue_make_rw() before zeroing
 * hiberfil.sys, so a refused zero left the journal retired (restart
 * pages rewritten, or the whole log erased) on a volume Windows would
 * resume onto. The zero now runs first, raw, while the volume is
 * still read-only: after a failed discard the $LogFile restart pages
 * must be byte-identical to before the mount, and no device write may
 * have happened at all.
 *
 * Negative control (old order restored): the restart pages differ and
 * device writes happened before the refusal.
 */
static void test_failed_discard_leaves_journal_untouched(void)
{
	struct ntfs_mount_options o = {
		.flags = NTFS_MOUNT_DISCARD_HIBERNATION | NTFS_MOUNT_RDONLY_FALLBACK,
		.uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	struct vol_rec v;
	uint64_t len = 0;
	long long log, hib;
	uint8_t before[2 * PS], after[2 * PS];
	uint8_t magic[4] = { 0 };
	int err, fd, fl;

	if (copy_fixture("empty.img") != 0 || locate_vol_rec(scratch, &v) != 0 ||
	    write_restart_pages(scratch, true, RESTART_VOLUME_IS_CLEAN) != 0) {
		if (have_fixture("empty.img"))
			CHECK(!"prepare the fixture");
		else
			fprintf(stderr, "SKIP failed_discard_journal: no fixture\n");
		unlink(scratch);
		return;
	}
	hib = make_hibernated(scratch);
	CHECK(hib >= 0);
	if (hib < 0) { unlink(scratch); return; }
	log = attr_first_run(scratch, 2, 0x80, &len);
	CHECK(log >= 0 && len >= 2 * PS);
	if (log < 0) { unlink(scratch); return; }
	fd = open(scratch, O_RDONLY);
	CHECK(fd >= 0);
	if (fd < 0) { unlink(scratch); return; }
	CHECK(pread(fd, before, sizeof before, (off_t)log) == (ssize_t)sizeof before);
	close(fd);
	dev = open_counting(scratch);
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	fail_lo = (uint64_t)hib;
	fail_hi = fail_lo + 4096;
	fail_times = 1 << 20;
	failed_writes = 0;
	writes_after_fail = 0;
	write_count = 0;
	err = ntfs_mount(dev, &o, &vol);
	fail_times = 0;
	printf("  failed_discard_journal: mount %d, %lu device writes, %d refused\n",
	       err, write_count, failed_writes);
	CHECK(failed_writes == 1);
	/* write_count counts attempts, refused ones included: every
	 * attempted write was the refused zero, none got through. */
	CHECK(write_count == failed_writes);
	CHECK(writes_after_fail == 0);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_volume_get_info(vol, &info) == 0);
		CHECK(info.read_only);
		CHECK(info.ro_reason == NTFS_RO_HIBERNATED);
		CHECK(info.hibernated);
		CHECK(ntfs_unmount(vol) == 0);
		vol = NULL;
	}
	ntfs_bdev_close(dev);
	fd = open(scratch, O_RDONLY);
	CHECK(fd >= 0);
	if (fd >= 0) {
		CHECK(pread(fd, after, sizeof after, (off_t)log) == (ssize_t)sizeof after);
		CHECK(pread(fd, magic, 4, (off_t)hib) == 4);
		close(fd);
	}
	CHECK(memcmp(before, after, sizeof before) == 0);
	CHECK(memcmp(magic, "hibr", 4) == 0);
	for (int i = 0; i < 2; i++) {
		fl = vol_flags_on_disk(scratch, &v, i);
		CHECK(fl >= 0 && !(fl & 0x0001));
	}
	fail_times = 0;
	failed_writes = 0;
	unlink(scratch);
}

/*
 * test_discard_succeeds_read_write - sweep B5, the discard's happy path.
 *
 * With the reorder, a discard that succeeds zeroes the header with the
 * raw device write and only then switches the volume read-write: the
 * mount comes up read-write, the header is zeros on the disk, and a
 * file can be created. (The old VFS zero went through the page cache
 * after make_rw; the raw write is what the new order depends on, so
 * the on-disk header check is the point of this test.)
 */
static void test_discard_succeeds_read_write(void)
{
	struct ntfs_mount_options o = {
		.flags = NTFS_MOUNT_DISCARD_HIBERNATION,
		.uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct vol_rec v;
	long long hib;
	uint8_t head[4] = { 0 };
	uint8_t zeros[4] = { 0 };
	int err, fd, fl;

	if (copy_fixture("empty.img") != 0 || locate_vol_rec(scratch, &v) != 0) {
		fprintf(stderr, "SKIP discard_succeeds: no fixture\n");
		unlink(scratch);
		return;
	}
	hib = make_hibernated(scratch);
	CHECK(hib >= 0);
	if (hib < 0) { unlink(scratch); return; }
	dev = ntfs_bdev_open_path(scratch, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	err = ntfs_mount(dev, &o, &vol);
	printf("  discard_succeeds: mount %d\n", err);
	CHECK(err == 0);
	if (err) { ntfs_bdev_close(dev); unlink(scratch); return; }
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	CHECK(!info.read_only);
	CHECK(info.ro_reason == NTFS_RO_NONE);
	CHECK(!info.hibernated);
	CHECK(ntfs_volume_root(vol, &root) == 0);
	CHECK(ntfs_create(root, "after.txt", 0100644, &f) == 0);
	if (f) { ntfs_inode_put(f); f = NULL; }
	ntfs_inode_put(root);
	root = NULL;
	CHECK(ntfs_unmount(vol) == 0);
	vol = NULL;
	ntfs_bdev_close(dev);
	fd = open(scratch, O_RDONLY);
	CHECK(fd >= 0);
	if (fd >= 0) {
		CHECK(pread(fd, head, 4, (off_t)hib) == 4);
		close(fd);
	}
	CHECK(memcmp(head, zeros, 4) == 0);
	for (int i = 0; i < 2; i++) {
		fl = vol_flags_on_disk(scratch, &v, i);
		CHECK(fl >= 0 && !(fl & 0x0001));
	}
	unlink(scratch);
}

/*
 * test_discard_with_mft_mirror_mismatch_stays_read_only - sweep B5, defect 2.
 *
 * The discard cleared the one errors bit shared by every load check, so
 * a $MFTMirr mismatch found at load was hidden and a damaged volume
 * went read-write. The discard now re-runs the mirror comparison
 * first: with one byte flipped in $MFTMirr's copy of record 3, the
 * mount stays read-only for NTFS_RO_HIBERNATED, the flipped byte and
 * the dirty flag are as found, the hibernation image is untouched, and
 * no device write happens at all.
 *
 * Negative control (old code): mounts read-write and the create
 * succeeds.
 */
static void test_discard_with_mft_mirror_mismatch_stays_read_only(void)
{
	struct ntfs_mount_options o = {
		.flags = NTFS_MOUNT_DISCARD_HIBERNATION | NTFS_MOUNT_RDONLY_FALLBACK,
		.uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct vol_rec v;
	long long hib;
	uint8_t rec[64];
	uint8_t orig = 0, back = 0, magic[4] = { 0 };
	off_t flip;
	int err, fd, fl;

	if (copy_fixture("empty.img") != 0 || locate_vol_rec(scratch, &v) != 0) {
		fprintf(stderr, "SKIP mirror_discard: no fixture\n");
		unlink(scratch);
		return;
	}
	hib = make_hibernated(scratch);
	CHECK(hib >= 0);
	if (hib < 0) { unlink(scratch); return; }
	CHECK(locate_vol_rec(scratch, &v) == 0);
	/* Record 3 in the mirror's copy, past its header and update
	 * sequence array, inside attribute value data. The mirror record
	 * is only compared, never parsed, so the byte's meaning does not
	 * matter -- but it must lie inside the compared region, so check
	 * bytes_in_use first rather than passing vacuously. */
	fd = open(scratch, O_RDONLY);
	CHECK(fd >= 0);
	if (fd < 0) { unlink(scratch); return; }
	CHECK(pread(fd, rec, sizeof rec, (off_t)v.rec[1]) == (ssize_t)sizeof rec);
	CHECK(get32(rec + 0x18) > 0x100);
	close(fd);
	flip = (off_t)v.rec[1] + 0x100;
	fd = open(scratch, O_RDWR);
	CHECK(fd >= 0);
	if (fd < 0) { unlink(scratch); return; }
	CHECK(pread(fd, &orig, 1, flip) == 1);
	{
		uint8_t flipped = (uint8_t)(orig ^ 0x01);
		CHECK(pwrite(fd, &flipped, 1, flip) == 1);
	}
	close(fd);
	dev = open_counting(scratch);
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	fail_times = 0;
	failed_writes = 0;
	writes_after_fail = 0;
	write_count = 0;
	err = ntfs_mount(dev, &o, &vol);
	printf("  mirror_discard: mount %d, %lu device writes\n", err, write_count);
	CHECK(err == 0);
	CHECK(write_count == 0);
	if (!err) {
		CHECK(ntfs_volume_get_info(vol, &info) == 0);
		CHECK(info.read_only);
		CHECK(info.ro_reason == NTFS_RO_HIBERNATED);
		CHECK(info.hibernated);
		CHECK(ntfs_volume_root(vol, &root) == 0);
		CHECK(ntfs_create(root, "after.txt", 0100644, &f) == -EROFS);
		if (f) { ntfs_inode_put(f); f = NULL; }
		ntfs_inode_put(root);
		root = NULL;
		CHECK(ntfs_unmount(vol) == 0);
		vol = NULL;
	}
	ntfs_bdev_close(dev);
	fd = open(scratch, O_RDONLY);
	CHECK(fd >= 0);
	if (fd >= 0) {
		CHECK(pread(fd, &back, 1, flip) == 1);
		CHECK(pread(fd, magic, 4, (off_t)hib) == 4);
		close(fd);
	}
	CHECK(back == (uint8_t)(orig ^ 0x01));
	CHECK(memcmp(magic, "hibr", 4) == 0);
	for (int i = 0; i < 2; i++) {
		fl = vol_flags_on_disk(scratch, &v, i);
		CHECK(fl >= 0 && !(fl & 0x0001));
	}
	unlink(scratch);
}


static void test_quota_removal_remount_rw(void);
static void test_sd_lookup(void);

/* ---- 7. clearing the dirty mark on the user's instruction ---------------- */

/*
 * NTFS_MOUNT_CLEAR_DIRTY, which the app sets behind "Mount R/W Anyway".
 * On a volume whose one reason to stay read-only is VOLUME_IS_DIRTY, the flag
 * is cleared in both copies of $Volume's record and the volume mounts
 * read-write; the next mount needs no instruction. With any other reason to
 * stay read-only the instruction is refused and nothing is written: the device
 * must see no write at all, and the flag must still be set in both copies.
 */
static bool dirty_in_both(const struct vol_rec *v)
{
	for (int i = 0; i < 2; i++) {
		int fl = vol_flags_on_disk(scratch, v, i);

		if (fl < 0 || !(fl & 0x0001))
			return false;
	}
	return true;
}

static bool clean_in_both(const struct vol_rec *v)
{
	for (int i = 0; i < 2; i++) {
		int fl = vol_flags_on_disk(scratch, v, i);

		if (fl < 0 || (fl & 0x0001))
			return false;
	}
	return true;
}

/* empty.img marked dirty, made hibernated first when @hibernated. */
static int dirty_fixture(struct vol_rec *v, bool hibernated)
{
	if (copy_fixture("empty.img") != 0 || locate_vol_rec(scratch, v) != 0)
		return -1;
	if (hibernated && make_hibernated(scratch) < 0)
		return -1;
	return mark_dirty_on_disk(scratch, v);
}

/*
 * Whether a fixture exists. CI runs ctest before it builds the fixtures, and
 * every test here skips without them; only a fixture that exists but cannot
 * be prepared is a failure.
 */
static bool have_fixture(const char *name)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s", images_dir(), name);
	return access(path, R_OK) == 0;
}

static void test_clear_dirty_mounts_read_write(void)
{
	struct ntfs_mount_options o = { .flags = 0, .uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct vol_rec v;
	int err;

	if (dirty_fixture(&v, false) != 0) {
		fprintf(stderr, "SKIP clear_dirty: no fixture\n");
		unlink(scratch);
		return;
	}

	/* Without the instruction: refused, and nothing written. */
	dev = open_counting(scratch);
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	write_count = 0;
	CHECK(ntfs_mount(dev, &o, &vol) == -EROFS);
	ntfs_bdev_close(dev);
	CHECK(write_count == 0);
	CHECK(dirty_in_both(&v));

	/* With it: the flag cleared on the disk, then a read-write mount. */
	dev = open_counting(scratch);
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	o.flags = NTFS_MOUNT_CLEAR_DIRTY | NTFS_MOUNT_RDONLY_FALLBACK;
	write_count = 0;
	err = ntfs_mount(dev, &o, &vol);
	printf("  clear_dirty: mount %d, %lu device writes\n", err, write_count);
	CHECK(err == 0);
	if (err) { ntfs_bdev_close(dev); unlink(scratch); return; }
	CHECK(ntfs_volume_get_info(vol, &info) == 0);
	CHECK(!info.read_only);
	CHECK(info.ro_reason == NTFS_RO_NONE);
	CHECK(!info.dirty);
	checks++;
	if (!clean_in_both(&v)) {
		failures++;
		fprintf(stderr, "FAIL clear_dirty: VOLUME_IS_DIRTY is still set on the disk "
			"after the mount that was told to clear it\n");
	}
	CHECK(ntfs_volume_root(vol, &root) == 0);
	if (root) {
		static const char text[] = "written after clearing the dirty mark";

		CHECK(ntfs_create(root, "after.txt", 0100644, &f) == 0);
		if (f) {
			CHECK(ntfs_write(f, text, sizeof(text), 0) == (ssize_t)sizeof(text));
			CHECK(ntfs_fsync(f, false) == 0);
			ntfs_inode_put(f);
			f = NULL;
		}
		ntfs_inode_put(root);
		root = NULL;
	}
	CHECK(ntfs_unmount(vol) == 0);
	vol = NULL;
	ntfs_bdev_close(dev);
	CHECK(clean_in_both(&v));

	/* The next mount needs no instruction. */
	dev = ntfs_bdev_open_path(scratch, false);
	CHECK(dev != NULL);
	if (dev) {
		o.flags = 0;
		err = ntfs_mount(dev, &o, &vol);
		CHECK(err == 0);
		if (!err) {
			CHECK(ntfs_volume_get_info(vol, &info) == 0 && !info.read_only);
			CHECK(ntfs_volume_root(vol, &root) == 0);
			if (root) {
				CHECK(ntfs_lookup(root, "after.txt", &f) == 0);
				if (f)
					ntfs_inode_put(f);
				ntfs_inode_put(root);
			}
			CHECK(ntfs_unmount(vol) == 0);
		}
		ntfs_bdev_close(dev);
	}
	fsck_image(scratch, "clear_dirty");
	unlink(scratch);
	printf("test_clear_dirty_mounts_read_write\n");
}

/* ---- dirty-volume proof (docs/DIRTY-VOLUME-DESIGN.md, round 53) ------ */
/*
 * Leg A reuses the committed dirty-$LogFile seed
 * (tools/fuzz/corpus/seed-dirty-log.img, built by tools/fuzz/mkdirtyseed.c:
 * 5 journaled creates in a fresh directory, synced, snapshotted while
 * still mounted). It is journal-dirty but NOT volume-dirty: the $LogFile
 * needs replay, VOLUME_IS_DIRTY is clear. Leg B adds the flag by hand
 * (mark_dirty_on_disk, both copies) to the same seed. Leg C builds its
 * own image in-test from a fresh mkntfs volume, so the redo it proves
 * is produced by the current driver, not a committed binary.
 */

/* Copy the committed seed to scratch. The seed lives beside the fixture
 * directory (tools/fuzz/corpus/), not in it. */
static int copy_seed(void)
{
	char src[1024];

	snprintf(src, sizeof(src), "%s/../fuzz/corpus/seed-dirty-log.img", images_dir());
	snprintf(scratch, sizeof(scratch), "%s/ttntfs-test-%d-seed-dirty-log.img",
		 scratch_dir(), (int)getpid());
	return copy_file(src, scratch);
}

static bool have_seed(void)
{
	char src[1024];

	snprintf(src, sizeof(src), "%s/../fuzz/corpus/seed-dirty-log.img", images_dir());
	return access(src, R_OK) == 0;
}

/* Fresh 4 MiB image, the seed-builder size, via mkntfs. */
static int make_image_4m(const char *path)
{
	const char *m = getenv("NTFS_MKNTFS");
	char cmd[2600];
	int rc;

	if (!m || !*m || access(m, X_OK) != 0)
		return -1;
	snprintf(cmd, sizeof(cmd),
		 "dd if=/dev/zero of='%s' bs=1048576 count=4 >/dev/null 2>&1 && "
		 "'%s' -Q -F -L JOURNAL '%s' >/dev/null 2>&1",
		 path, m, path);
	rc = system(cmd);
	return (rc == 0) ? 0 : -EIO;
}

/*
 * Mount @path with @flags and report, for each of @names[0..n), whether it
 * exists in the "sub" directory. Returns the mount error (0 on success);
 * on mount failure @found is untouched.
 */
static int files_in_sub(const char *path, uint32_t flags, const char *const *names,
			int n, bool *found)
{
	struct ntfs_mount_options o = { .flags = flags, .uid = 0, .gid = 0,
					.fmask = 022, .dmask = 022 };
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *sub = NULL;
	int err, i;

	for (i = 0; i < n; i++)
		found[i] = false;
	dev = ntfs_bdev_open_path(path, false);
	if (!dev)
		return -ENOENT;
	err = ntfs_mount(dev, &o, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	if (ntfs_volume_root(vol, &root) == 0 && root) {
		if (ntfs_lookup(root, "sub", &sub) == 0 && sub) {
			for (i = 0; i < n; i++) {
				ntfs_inode_t *f = NULL;

				if (ntfs_lookup(sub, names[i], &f) == 0) {
					found[i] = true;
					ntfs_inode_put(f);
				}
			}
			ntfs_inode_put(sub);
		}
		ntfs_inode_put(root);
	}
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return 0;
}

/*
 * Leg A: a journal-dirty, volume-clean volume. Without replay the mount
 * is read-only for the $LogFile; with replay it mounts read-write, the
 * log is clean, and all five creates are visible.
 */
static void test_dirty_volume_replay_proof(void)
{
	static const char *const names[] = { "j1.txt", "j2.txt", "j3.txt", "j4.txt", "j5.txt" };
	struct mount_outcome m;
	bool found[5];
	int i, nfound;

	printf("test_dirty_volume_replay_proof\n");
	if (!have_seed()) {
		fprintf(stderr, "SKIP dirty_volume_replay_proof: no seed\n");
		return;
	}
	if (copy_seed() != 0) {
		fprintf(stderr, "SKIP dirty_volume_replay_proof: cannot copy seed\n");
		return;
	}

	/* No replay: read-only for the $LogFile, log still dirty. */
	m = mount_it(scratch);
	CHECK(m.err == 0);
	CHECK(m.read_only);
	CHECK(m.ro_reason == NTFS_RO_LOGFILE);
	CHECK(!m.logfile_clean);
	CHECK(!m.dirty);

	/* Replay: read-write, log clean, all five creates visible. */
	m = mount_flags(scratch, NTFS_MOUNT_REPLAY_JOURNAL | NTFS_MOUNT_RDONLY_FALLBACK);
	CHECK(m.err == 0);
	CHECK(!m.read_only);
	CHECK(m.ro_reason == NTFS_RO_NONE);
	CHECK(m.logfile_clean);
	CHECK(!m.dirty);
	CHECK(files_in_sub(scratch, NTFS_MOUNT_REPLAY_JOURNAL | NTFS_MOUNT_RDONLY_FALLBACK,
			   names, 5, found) == 0);
	nfound = 0;
	for (i = 0; i < 5; i++)
		nfound += found[i] ? 1 : 0;
	CHECK(nfound == 5);
	if (nfound != 5)
		fprintf(stderr, "FAIL dirty_volume_replay_proof: %d/5 creates visible after replay\n",
			nfound);

	/* The replay retired the journal: a plain mount now needs no
	 * replay, and a second replay is a no-op. */
	m = mount_it(scratch);
	CHECK(m.err == 0);
	CHECK(!m.read_only);
	CHECK(m.ro_reason == NTFS_RO_NONE);
	CHECK(m.logfile_clean);
	m = mount_flags(scratch, NTFS_MOUNT_REPLAY_JOURNAL | NTFS_MOUNT_RDONLY_FALLBACK);
	CHECK(m.err == 0);
	CHECK(!m.read_only);
	CHECK(m.logfile_clean);

	fsck_image(scratch, "dirty_volume_replay_proof");
	unlink(scratch);
}

/*
 * Leg B: the same seed with VOLUME_IS_DIRTY set by hand (both copies).
 * Replay does NOT clear the flag (decision D1): after a successful
 * replay the volume stays read-only for the dirty flag, and the flag is
 * still set on disk in both copies. Only chkdsk or the explicit
 * CLEAR_DIRTY instruction (Mount R/W Anyway) clears it.
 */
static void test_dirty_volume_flag_survives_replay(void)
{
	struct mount_outcome m;
	struct vol_rec v;
	int err;

	printf("test_dirty_volume_flag_survives_replay\n");
	if (!have_seed()) {
		fprintf(stderr, "SKIP dirty_volume_flag_survives_replay: no seed\n");
		return;
	}
	if (copy_seed() != 0 || locate_vol_rec(scratch, &v) != 0) {
		fprintf(stderr, "SKIP dirty_volume_flag_survives_replay: cannot prepare seed\n");
		unlink(scratch);
		return;
	}
	if (mark_dirty_on_disk(scratch, &v) != 0) {
		fprintf(stderr, "SKIP dirty_volume_flag_survives_replay: cannot mark dirty\n");
		unlink(scratch);
		return;
	}
	CHECK(dirty_in_both(&v));

	/* No replay: read-only for the $LogFile (the log reason wins over
	 * the flag), log still dirty. */
	m = mount_it(scratch);
	CHECK(m.err == 0);
	CHECK(m.read_only);
	CHECK(m.ro_reason == NTFS_RO_LOGFILE);
	CHECK(!m.logfile_clean);
	CHECK(m.dirty);

	/* Replay: the log is clean, but the volume stays read-only for
	 * the dirty flag — and the flag is still set on disk in both
	 * copies. This pins D1. */
	m = mount_flags(scratch, NTFS_MOUNT_REPLAY_JOURNAL | NTFS_MOUNT_RDONLY_FALLBACK);
	CHECK(m.err == 0);
	CHECK(m.read_only);
	CHECK(m.ro_reason == NTFS_RO_DIRTY);
	CHECK(m.logfile_clean);
	CHECK(m.dirty);
	CHECK(dirty_in_both(&v));

	/* Replay + CLEAR_DIRTY: read-write, flag cleared on disk in both
	 * copies. */
	m = mount_flags(scratch, NTFS_MOUNT_REPLAY_JOURNAL | NTFS_MOUNT_CLEAR_DIRTY |
				 NTFS_MOUNT_RDONLY_FALLBACK);
	CHECK(m.err == 0);
	CHECK(!m.read_only);
	CHECK(m.ro_reason == NTFS_RO_NONE);
	CHECK(m.logfile_clean);
	CHECK(!m.dirty);
	CHECK(clean_in_both(&v));

	/* A plain mount now needs no instruction. */
	m = mount_flags(scratch, 0);
	CHECK(m.err == 0);
	CHECK(!m.read_only);
	CHECK(m.ro_reason == NTFS_RO_NONE);

	fsck_image(scratch, "dirty_volume_flag_survives_replay");
	unlink(scratch);
	(void)err;
}

/*
 * Leg C: redo application, with the current driver. A fresh 4 MiB image,
 * mkdir "sub", five creates (the fourth spills the $INDEX_ROOT into an
 * $INDEX_ALLOCATION block — journaled since round 63, F23 — and the
 * fifth commits against the allocation), snapshotted with NO sync and NO
 * unmount, so the creates live only in the $LogFile. The fourth and
 * fifth files are absent before replay (the snapshot is genuinely
 * unflushed) and all five are present after it. The creates also set
 * VOLUME_IS_DIRTY, and round 64 (F24) writes it eagerly, so the
 * snapshot is flag-dirty on disk: the replay mount is RO/DIRTY (D1),
 * not RW — the redo assertions below are about file visibility, which
 * a read-only mount still proves.
 */
static void test_dirty_volume_redo_applies(void)
{
	static const char *const names[] = { "j1.txt", "j2.txt", "j3.txt", "j4.txt", "j5.txt" };
	struct ntfs_mount_options o = { .flags = 0, .uid = 0, .gid = 0,
					.fmask = 022, .dmask = 022 };
	char orig[1024], snap[1100];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	struct mount_outcome m;
	bool found[5];
	int err, i, nfound;

	printf("test_dirty_volume_redo_applies\n");
	snprintf(orig, sizeof(orig), "%s/ttntfs-test-%d-redo-orig.img",
		 scratch_dir(), (int)getpid());
	snprintf(snap, sizeof(snap), "%s-redo-snap", orig);
	if (make_image_4m(orig) != 0) {
		fprintf(stderr, "SKIP dirty_volume_redo_applies: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &o, &vol);
	CHECK(err == 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "sub", 0100755, &sub);
	CHECK(err == 0);
	if (err) goto out;
	for (i = 0; i < 5; i++) {
		err = ntfs_create(sub, names[i], 0100644, &f);
		CHECK(err == 0);
		if (err) goto out;
		ntfs_inode_put(f);
		f = NULL;
	}
	/* No sync, no unmount: snapshot the on-disk bytes as a crash
	 * would leave them. The writer only flushes folios dirty for
	 * over a second, and the copy starts milliseconds after the
	 * last create, so the creates are in the log only. */
	CHECK(copy_file(orig, snap) == 0);
out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (sub) { ntfs_inode_put(sub); sub = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Before replay the fourth and fifth files are absent: the snapshot is
	 * genuinely unflushed, so the replay below is the only thing
	 * that can produce them. If the snapshot had been flushed this
	 * fails loudly instead of proving nothing. */
	CHECK(files_in_sub(snap, NTFS_MOUNT_RDONLY_FALLBACK, names, 5, found) == 0);
	CHECK(!found[3]);
	CHECK(!found[4]);
	if (found[3] || found[4])
		fprintf(stderr, "FAIL dirty_volume_redo_applies: j4.txt/j5.txt already visible "
			"before replay (snapshot flushed)\n");

	/* Replay: the log is clean and all five creates are visible, but
	 * the volume stays read-only for the dirty flag — the creates set
	 * it, and round 64 (F24) writes it eagerly, so the snapshot is
	 * flag-dirty on disk (D1: replay does not clear it). */
	m = mount_flags(snap, NTFS_MOUNT_REPLAY_JOURNAL | NTFS_MOUNT_RDONLY_FALLBACK);
	CHECK(m.err == 0);
	CHECK(m.read_only);
	CHECK(m.ro_reason == NTFS_RO_DIRTY);
	CHECK(m.logfile_clean);
	CHECK(m.dirty);
	CHECK(files_in_sub(snap, NTFS_MOUNT_REPLAY_JOURNAL | NTFS_MOUNT_RDONLY_FALLBACK,
			   names, 5, found) == 0);
	nfound = 0;
	for (i = 0; i < 5; i++)
		nfound += found[i] ? 1 : 0;
	CHECK(nfound == 5);
	if (nfound != 5)
		fprintf(stderr, "FAIL dirty_volume_redo_applies: %d/5 creates visible after replay\n",
			nfound);

	fsck_image(snap, "dirty_volume_redo_applies");
	unlink(orig);
	unlink(snap);
}

/*
 * F24: the flag is written eagerly. One create, NO sync, snapshot the
 * image immediately: the $VOLUME_INFORMATION flags must already be set
 * in both copies on disk (round 53 measured them clear after write +
 * 3 s). A replay mount of the snapshot then reports RO/DIRTY — the
 * ladder sees the eagerly-written flag (D1: replay does not clear it).
 */
static void test_dirty_flag_written_eagerly(void)
{
	struct ntfs_mount_options o = { .flags = 0, .uid = 0, .gid = 0,
			.fmask = 022, .dmask = 022 };
	char orig[1024], snap[1100];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct vol_rec v;
	struct mount_outcome m;
	int err, i;

	printf("test_dirty_flag_written_eagerly\n");
	snprintf(orig, sizeof(orig), "%s/ttntfs-test-%d-eager-orig.img",
		 scratch_dir(), (int)getpid());
	snprintf(snap, sizeof(snap), "%s-eager-snap", orig);
	if (make_image_4m(orig) != 0) {
		fprintf(stderr, "SKIP dirty_flag_written_eagerly: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &o, &vol);
	CHECK(err == 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_create(root, "eager.txt", 0100644, &f);
	CHECK(err == 0);
	if (f) { ntfs_inode_put(f); f = NULL; }
	/* No sync, no unmount: snapshot the on-disk bytes immediately.
	 * The writer only flushes folios dirty for over a second, and the
	 * copy starts milliseconds after the create, so only the eager
	 * flag write can have put the flag on disk. */
	CHECK(copy_file(orig, snap) == 0);
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The flag is set on disk in both copies already. */
	CHECK(locate_vol_rec(snap, &v) == 0);
	for (i = 0; i < 2; i++) {
		int fl = vol_flags_on_disk(snap, &v, i);

		CHECK(fl >= 0 && (fl & 0x0001));
		if (fl < 0 || !(fl & 0x0001))
			fprintf(stderr, "FAIL dirty_flag_written_eagerly: copy %d flags 0x%x\n",
				i, fl);
	}

	/* The ladder sees it: replay mounts RO/DIRTY (D1). */
	m = mount_flags(snap, NTFS_MOUNT_REPLAY_JOURNAL | NTFS_MOUNT_RDONLY_FALLBACK);
	CHECK(m.err == 0);
	CHECK(m.read_only);
	CHECK(m.ro_reason == NTFS_RO_DIRTY);
	CHECK(m.logfile_clean);
	CHECK(m.dirty);

	fsck_image(snap, "dirty_flag_written_eagerly");
	unlink(orig);
	unlink(snap);
}

/* Each of these keeps the volume read-only whatever its dirty flag says. */
struct clear_refusal {
	const char *what;
	uint32_t flags;			/* besides CLEAR_DIRTY and the fallback */
	bool hibernated, journal_open, device_ro;
	uint16_t extra_flags;		/* more volume flags than VOLUME_IS_DIRTY */
	bool mirror_mismatch;		/* an error found at load */
	int want_reason;
};

/* $MFTMirr's copy of record 3 made to differ from $MFT's in one byte of the
 * $VOLUME_INFORMATION value's reserved field, which the load reports as an
 * error and NVolErrors() records. */
static int mirror_mismatch_on_disk(const char *path, const struct vol_rec *v)
{
	uint64_t at = v->flags[1] - 0x0a;	/* the value's first, reserved, byte */
	uint8_t b;
	int fd = open(path, O_RDWR), ok;

	if (fd < 0)
		return -1;
	if ((at - v->rec[1]) % 512 >= 510)	/* never an update sequence slot */
		at += 2;
	ok = pread(fd, &b, 1, (off_t)at) == 1;
	b ^= 0x5a;
	ok = ok && pwrite(fd, &b, 1, (off_t)at) == 1;
	close(fd);
	return ok ? 0 : -1;
}

static void clear_dirty_refused(const struct clear_refusal *c)
{
	struct ntfs_mount_options o = {
		.flags = c->flags | NTFS_MOUNT_CLEAR_DIRTY | NTFS_MOUNT_RDONLY_FALLBACK,
		.uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	struct vol_rec v;
	int err;

	if (dirty_fixture(&v, c->hibernated) != 0 ||
	    (c->journal_open && write_restart_pages(scratch, false, 0) != 0) ||
	    (c->extra_flags && set_vol_flags_on_disk(scratch, &v, c->extra_flags) != 0) ||
	    (c->mirror_mismatch && mirror_mismatch_on_disk(scratch, &v) != 0)) {
		if (have_fixture("empty.img"))
			CHECK(!"prepare the fixture");
		else
			fprintf(stderr, "SKIP clear_dirty: no fixture\n");
		unlink(scratch);
		return;
	}
	dev = open_counting_mode(scratch, c->device_ro);
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	write_count = 0;
	err = ntfs_mount(dev, &o, &vol);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_volume_get_info(vol, &info) == 0);
		checks++;
		if (!info.read_only || info.ro_reason != c->want_reason) {
			failures++;
			fprintf(stderr, "FAIL clear_dirty refused (%s): read_only %d reason %d, "
				"expected read-only for reason %d\n", c->what,
				(int)info.read_only, info.ro_reason, c->want_reason);
		}
		ntfs_unmount(vol);
	}
	ntfs_bdev_close(dev);
	checks++;
	if (write_count || !dirty_in_both(&v)) {
		failures++;
		fprintf(stderr, "FAIL clear_dirty refused (%s): %lu device writes, the flag "
			"%s in both copies\n", c->what, write_count,
			dirty_in_both(&v) ? "still set" : "NOT set");
	}
	unlink(scratch);
}

static void test_clear_dirty_refused(void)
{
	/* The dirty flag is the last reason the mount checks, so each case
	 * reports its own reason, not the dirty one. */
	static const struct clear_refusal cases[] = {
		{ "journal not clean", 0, false, true, false, 0, false, NTFS_RO_LOGFILE },
		{ "hibernated", 0, true, false, false, 0, false, NTFS_RO_HIBERNATED },
		{ "modified by chkdsk", 0, false, false, false, 0x8000, false, NTFS_RO_UNSUPPORTED },
		{ "errors found at load", 0, false, false, false, 0, true, NTFS_RO_ERRORS },
		{ "device read-only", 0, false, false, true, 0, false, NTFS_RO_DEVICE },
		{ "read-only by request", NTFS_MOUNT_RDONLY, false, false, false, 0, false, NTFS_RO_REQUESTED },
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
		clear_dirty_refused(&cases[i]);
	printf("test_clear_dirty_refused\n");
}

/*
 * The flag is written only once the volume is read-write. When the switch is
 * refused, here because the device refuses every write into $LogFile, so that
 * the journal cannot be retired, nothing at all may reach the disk.
 */
static void test_clear_dirty_switch_refused(void)
{
	struct ntfs_mount_options o = {
		.flags = NTFS_MOUNT_CLEAR_DIRTY | NTFS_MOUNT_RDONLY_FALLBACK,
		.uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	struct vol_rec v;
	uint64_t len = 0;
	long long log;
	int err;

	/* A clean journal that is not empty, so that retiring it writes. */
	if (dirty_fixture(&v, false) != 0 ||
	    write_restart_pages(scratch, true, RESTART_VOLUME_IS_CLEAN) != 0) {
		if (have_fixture("empty.img"))
			CHECK(!"prepare the fixture");
		else
			fprintf(stderr, "SKIP clear_dirty: no fixture\n");
		unlink(scratch);
		return;
	}
	log = attr_first_run(scratch, 2, 0x80, &len);
	CHECK(log >= 0 && len > 0);
	dev = log >= 0 ? open_counting(scratch) : NULL;
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	fail_lo = (uint64_t)log;
	fail_hi = fail_lo + len;
	fail_times = 1 << 20;
	failed_writes = 0;
	write_count = 0;
	err = ntfs_mount(dev, &o, &vol);
	fail_times = 0;
	printf("  clear_dirty_switch_refused: mount %d, %lu device writes, %d refused\n",
	       err, write_count, failed_writes);
	CHECK(failed_writes > 0);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_volume_get_info(vol, &info) == 0);
		CHECK(info.read_only && info.dirty);
		ntfs_unmount(vol);
	}
	ntfs_bdev_close(dev);
	checks++;
	if (write_count != (unsigned long)failed_writes || !dirty_in_both(&v)) {
		failures++;
		fprintf(stderr, "FAIL clear_dirty_switch_refused: %lu writes reached the disk, "
			"the flag %s in both copies\n",
			write_count - (unsigned long)failed_writes,
			dirty_in_both(&v) ? "still set" : "NOT set");
	}
	failed_writes = 0;
	unlink(scratch);
	printf("test_clear_dirty_switch_refused\n");
}

/*
 * The cleared flag's own write fails part way: $MFT's copy is written, the
 * mirror's is refused. That error takes the volume read-only, and the unmount
 * must then leave it marked dirty in both copies, as after any error in a
 * read-write session, not with $MFT's copy saying clean.
 */
static void test_clear_dirty_write_fails(void)
{
	struct ntfs_mount_options o = {
		.flags = NTFS_MOUNT_CLEAR_DIRTY | NTFS_MOUNT_RDONLY_FALLBACK,
		.uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
	struct ntfs_volume_info info;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	struct vol_rec v;
	int err;

	if (dirty_fixture(&v, false) != 0) {
		if (have_fixture("empty.img"))
			CHECK(!"prepare the fixture");
		else
			fprintf(stderr, "SKIP clear_dirty: no fixture\n");
		unlink(scratch);
		return;
	}
	dev = open_counting(scratch);
	CHECK(dev != NULL);
	if (!dev) { unlink(scratch); return; }
	fail_lo = v.rec[1];
	fail_hi = fail_lo + v.size;
	fail_times = 1;
	failed_writes = 0;
	err = ntfs_mount(dev, &o, &vol);
	fail_times = 0;
	printf("  clear_dirty_write_fails: mount %d, %d write(s) refused\n", err, failed_writes);
	CHECK(failed_writes == 1);
	CHECK(err == 0);
	if (!err) {
		CHECK(ntfs_volume_get_info(vol, &info) == 0);
		CHECK(info.read_only);
		ntfs_unmount(vol);
	}
	ntfs_bdev_close(dev);
	checks++;
	if (!dirty_in_both(&v)) {
		failures++;
		fprintf(stderr, "FAIL clear_dirty_write_fails: after the failed write and the "
			"unmount, VOLUME_IS_DIRTY is not set in both copies ($MFT %#x, $MFTMirr %#x)\n",
			vol_flags_on_disk(scratch, &v, 0), vol_flags_on_disk(scratch, &v, 1));
	}
	failed_writes = 0;
	unlink(scratch);
	printf("test_clear_dirty_write_fails\n");
}

/* ---- check A: the $MFTMirr compare (round 214) ----------------------- */

/*
 * Round 214 implements design R213 §7 step 1: ntfs_volume_verify()
 * with only check A wired. The fixtures are single-byte flips on a
 * scratch copy of basic-4k.img (cluster 4096, record 1024, mirror 4
 * records), patched in C like the mirror-discard test above — no new
 * patch script, because each fixture is one byte and this file already
 * has the locate/flip precedent.
 *
 * Fixture map (grounded by probing the image, tmp/r214-evidence.md):
 *   clean        no patch: the mirror agrees on all 4 records.
 *   A1 clean     flip one byte in the mirror's copy of record 3 at
 *                +0x100 (inside $FILE_NAME value data, bytes_in_use
 *                472): both valid, differ, clean volume -> finding.
 *   A1 slack     flip one byte in the mirror's copy of record 3 at
 *                +488, past bytes_in_use (472) in the slack: the
 *                mount-time comparison truncates to bytes_in_use and
 *                would miss it; check A compares the full record.
 *   A1 dirty     mark VOLUME_IS_DIRTY in both copies, then flip one
 *                byte in the mirror's copy of record 2 at +0x100:
 *                stale, routine, not a finding.
 *   A2           flip the END-marker type byte of $MFT record 2 at
 *                +0x150 (len field 0, so the attribute walk fails):
 *                $MFT invalid, mirror valid. The design's text says
 *                "corrupt record 2's USA", but a torn record 2 fails
 *                ntfs_image_open_io (record 2 is read for the $LogFile
 *                run list) before check A ever runs, so the fixture
 *                corrupts the END marker instead — same taxonomy
 *                outcome, same record number.
 *   A3           the same END flip in both copies of record 2.
 *   A4           flip the first mapping-pairs byte of record 1's
 *                $DATA (0x21 -> 0x20): the mirror run list is
 *                undecodable, so the check cannot run.
 *   mirr-invalid flip the END marker in the mirror's copy of record 2
 *                only: $MFT valid, mirror corrupt. The design's
 *                taxonomy names no outcome for this case; it is a
 *                finding counted on its own.
 *
 * Every case also pins the read-only guarantee: the image is
 * byte-identical before and after the verify call.
 */

static char snap[1024];

static bool files_equal(const char *a, const char *b)
{
	int fa = open(a, O_RDONLY), fb = open(b, O_RDONLY);
	uint8_t ba[1 << 16], bb[1 << 16];
	ssize_t na, nb;
	bool eq = false;

	if (fa < 0 || fb < 0)
		goto out;
	for (;;) {
		na = read(fa, ba, sizeof(ba));
		nb = read(fb, bb, sizeof(bb));
		if (na < 0 || nb < 0 || na != nb)
			goto out;
		if (!na) { eq = true; goto out; }
		if (memcmp(ba, bb, (size_t)na))
			goto out;
	}
out:
	if (fa >= 0) close(fa);
	if (fb >= 0) close(fb);
	return eq;
}

static int flip_byte(const char *path, long long off)
{
	int fd = open(path, O_RDWR);
	uint8_t b;

	if (fd < 0)
		return -1;
	if (pread(fd, &b, 1, (off_t)off) != 1) { close(fd); return -1; }
	b ^= 0x01;
	if (pwrite(fd, &b, 1, (off_t)off) != 1) { close(fd); return -1; }
	close(fd);
	return 0;
}

/* Byte offset of $MFT record @rec in the image, or -1. */
static long long mft_rec_off(const char *path, uint64_t rec)
{
	struct ntfs_image img;
	uint64_t off = UINT64_MAX;

	if (ntfs_image_open(&img, path, false, 0, 0) != 0)
		return -1;
	off = ntfs_image_map(img.mft_runs, img.n_mft_runs, img.cluster_size,
			     rec * img.mft_record_size);
	ntfs_image_close(&img);
	return off == UINT64_MAX ? -1 : (long long)off;
}

/* Byte offset of $MFTMirr record @rec in the image, or -1. */
static long long mirr_rec_off(const char *path, uint64_t rec)
{
	struct ntfs_image img;
	uint64_t off = UINT64_MAX;

	if (ntfs_image_open(&img, path, false, 0, 0) != 0)
		return -1;
	off = ntfs_image_map(img.mirr_runs, img.n_mirr_runs, img.cluster_size,
			     rec * img.mft_record_size);
	ntfs_image_close(&img);
	return off == UINT64_MAX ? -1 : (long long)off;
}

/*
 * Byte offset of the first mapping-pairs byte of record @rec's $DATA, or
 * -1. The record is read with its fixups undone, like attr_first_run.
 */
static long long rec_data_mpo_off(const char *path, uint64_t rec)
{
	uint8_t bs[512], r[4096];
	uint64_t cs, base;
	uint32_t size, a;
	int8_t c;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -1;
	if (pread(fd, bs, sizeof(bs), 0) != (ssize_t)sizeof(bs))
		goto out;
	cs = (uint64_t)get16(bs + 0x0b) * bs[0x0d];
	c = (int8_t)bs[0x40];
	size = c > 0 ? (uint32_t)(c * cs) : 1u << -c;
	base = get64(bs + 0x30) * cs + rec * size;
	if (size > sizeof(r) ||
	    pread(fd, r, size, (off_t)base) != (ssize_t)size ||
	    memcmp(r, "FILE", 4))
		goto out;
	for (uint32_t i = 1; i < get16(r + 6) && i * 512u <= size; i++)
		memcpy(r + i * 512u - 2, r + get16(r + 4) + 2u * i, 2);
	for (a = get16(r + 0x14); a + 0x48 <= size; a += get32(r + a + 4)) {
		if (get32(r + a) == 0xffffffffu || get32(r + a + 4) < 0x18)
			break;
		if (get32(r + a) != 0x80 || r[a + 9])
			continue;
		if (!r[a + 8])		/* resident: no mapping pairs */
			break;
		close(fd);
		return (long long)base + a + get16(r + a + 0x20);
	}
out:
	close(fd);
	return -1;
}

static int run_verify(struct ntfs_volume_verify *out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(scratch, true);
	int err;

	if (!dev)
		return -ENODEV;
	err = ntfs_volume_verify(dev, out);
	ntfs_bdev_close(dev);
	return err;
}

static void test_volume_verify_mirror(void)
{
	struct ntfs_volume_verify out;
	struct vol_rec v;
	long long mft2, mft3, mirr2, mirr3, mpo;
	uint8_t hdr[4];
	int fd, err;

	printf("test_volume_verify_mirror\n");
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_volume_verify_mirror: no fixture\n");
		return;
	}
	snprintf(snap, sizeof(snap), "%s/ttntfs-test-%d-mirror-snap.img",
		 scratch_dir(), (int)getpid());

	/* (0) clean image passes, and the verify writes nothing. */
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mirror_checked);
	CHECK(out.mirror_passed);
	CHECK(out.mirror_mismatches == 0);
	CHECK(out.mirror_invalid_mft == 0);
	CHECK(out.mirror_invalid_mirror == 0);
	CHECK(out.records_checked == 4);
	CHECK(out.records_bad == 0);
	CHECK(strstr(out.message, "agrees") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (1) A1 on a clean volume: stale mirror byte, record 3. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP A1\n"); return; }
	mirr3 = mirr_rec_off(scratch, 3);
	CHECK(mirr3 >= 0);
	if (mirr3 < 0) { unlink(scratch); return; }
	CHECK(flip_byte(scratch, mirr3 + 0x100) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mirror_checked);
	CHECK(!out.mirror_passed);
	CHECK(out.mirror_mismatches == 1);
	CHECK(out.records_bad == 1);
	CHECK(strstr(out.message, "record 3") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (2) A1 past bytes_in_use: the full-record compare catches what
	 * the mount-time bytes_in_use truncation would miss. Record 3's
	 * bytes_in_use is 472 on this fixture; 488 is slack. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP A1 slack\n"); return; }
	mft3 = mft_rec_off(scratch, 3);
	mirr3 = mirr_rec_off(scratch, 3);
	CHECK(mft3 >= 0 && mirr3 >= 0);
	if (mft3 < 0 || mirr3 < 0) { unlink(scratch); return; }
	fd = open(scratch, O_RDONLY);
	CHECK(fd >= 0);
	if (fd >= 0) {
		CHECK(pread(fd, hdr, 4, (off_t)(mft3 + 0x18)) == 4);
		CHECK(get32(hdr) == 472);
		close(fd);
	}
	CHECK(flip_byte(scratch, mirr3 + 488) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mirror_checked);
	CHECK(!out.mirror_passed);
	CHECK(out.mirror_mismatches == 1);
	CHECK(out.records_bad == 1);
	CHECK(strstr(out.message, "record 3") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (3) A1 on a dirty volume: stale, routine, not a finding. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP A1 dirty\n"); return; }
	CHECK(locate_vol_rec(scratch, &v) == 0);
	CHECK(mark_dirty_on_disk(scratch, &v) == 0);
	mirr2 = mirr_rec_off(scratch, 2);
	CHECK(mirr2 >= 0);
	if (mirr2 < 0) { unlink(scratch); return; }
	CHECK(flip_byte(scratch, mirr2 + 0x100) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mirror_checked);
	CHECK(out.mirror_passed);
	CHECK(out.mirror_mismatches == 1);
	CHECK(out.records_bad == 0);
	CHECK(strstr(out.message, "record 2") != NULL);
	CHECK(strstr(out.message, "stale") != NULL);
	CHECK(strstr(out.message, "corrupt") == NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (4) A2: $MFT record 2 invalid (END marker), mirror valid. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP A2\n"); return; }
	mft2 = mft_rec_off(scratch, 2);
	CHECK(mft2 >= 0);
	if (mft2 < 0) { unlink(scratch); return; }
	CHECK(flip_byte(scratch, mft2 + 0x150) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mirror_checked);
	CHECK(!out.mirror_passed);
	CHECK(out.mirror_invalid_mft == 1);
	CHECK(out.mirror_mismatches == 0);
	CHECK(strstr(out.message, "record 2") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (5) A3: both copies of record 2 invalid. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP A3\n"); return; }
	mft2 = mft_rec_off(scratch, 2);
	mirr2 = mirr_rec_off(scratch, 2);
	CHECK(mft2 >= 0 && mirr2 >= 0);
	if (mft2 < 0 || mirr2 < 0) { unlink(scratch); return; }
	CHECK(flip_byte(scratch, mft2 + 0x150) == 0);
	CHECK(flip_byte(scratch, mirr2 + 0x150) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mirror_checked);
	CHECK(!out.mirror_passed);
	CHECK(out.mirror_invalid_mft == 1);
	CHECK(strstr(out.message, "record 2") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (6) A4: record 1's $DATA runs undecodable. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP A4\n"); return; }
	mpo = rec_data_mpo_off(scratch, 1);
	CHECK(mpo >= 0);
	if (mpo < 0) { unlink(scratch); return; }
	CHECK(flip_byte(scratch, mpo) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(!out.mirror_checked);
	CHECK(!out.mirror_passed);
	CHECK(out.mirror_reason[0] != '\0');
	CHECK(strstr(out.message, "could not run") != NULL);
	CHECK(strstr(out.message, "clean") == NULL);
	CHECK(strstr(out.message, "passed") == NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (7) Mirror invalid, $MFT valid: the mirror copy of record 2. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP mirr-invalid\n"); return; }
	mirr2 = mirr_rec_off(scratch, 2);
	CHECK(mirr2 >= 0);
	if (mirr2 < 0) { unlink(scratch); return; }
	CHECK(flip_byte(scratch, mirr2 + 0x150) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mirror_checked);
	CHECK(!out.mirror_passed);
	CHECK(out.mirror_invalid_mirror == 1);
	CHECK(out.mirror_invalid_mft == 0);
	CHECK(strstr(out.message, "record 2") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);
}

/* Fill $MFT record @rec in @path with @byte (1024 bytes at its offset). */
static int fill_record(const char *path, uint64_t rec, uint8_t byte)
{
	long long off = mft_rec_off(path, rec);
	uint8_t buf[1024];
	int fd, rc = -1;

	if (off < 0)
		return -1;
	memset(buf, byte, sizeof(buf));
	fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	if (pwrite(fd, buf, sizeof(buf), (off_t)off) == (ssize_t)sizeof(buf))
		rc = 0;
	close(fd);
	return rc;
}

/* Write a little-endian u32 at @off in @path. */
static int write_u32(const char *path, long long off, uint32_t val)
{
	uint8_t buf[4];
	int fd, rc = -1;

	buf[0] = (uint8_t)val;
	buf[1] = (uint8_t)(val >> 8);
	buf[2] = (uint8_t)(val >> 16);
	buf[3] = (uint8_t)(val >> 24);
	fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	if (pwrite(fd, buf, sizeof(buf), (off_t)off) == (ssize_t)sizeof(buf))
		rc = 0;
	close(fd);
	return rc;
}

/* Write a little-endian u64 at @off in @path. */
static int write_u64(const char *path, long long off, uint64_t val)
{
	uint8_t buf[8];
	int fd, rc = -1, i;

	for (i = 0; i < 8; i++)
		buf[i] = (uint8_t)(val >> (8 * i));
	fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	if (pwrite(fd, buf, sizeof(buf), (off_t)off) == (ssize_t)sizeof(buf))
		rc = 0;
	close(fd);
	return rc;
}

/* Set or clear bit @bit of the byte at @off in @path. */
static int patch_bit(const char *path, long long off, unsigned bit, bool set)
{
	int fd = open(path, O_RDWR);
	uint8_t b;
	int rc = -1;

	if (fd < 0 || off < 0)
		return -1;
	if (pread(fd, &b, 1, (off_t)off) != 1)
		goto out;
	b = set ? (uint8_t)(b | (1u << bit)) : (uint8_t)(b & ~(1u << bit));
	if (pwrite(fd, &b, 1, (off_t)off) != 1)
		goto out;
	rc = 0;
out:
	close(fd);
	return rc;
}

/* Write a little-endian u16 at @off in @path. */
static int write_u16(const char *path, long long off, uint16_t val)
{
	uint8_t buf[2];
	int fd, rc = -1;

	buf[0] = (uint8_t)val;
	buf[1] = (uint8_t)(val >> 8);
	fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	if (pwrite(fd, buf, sizeof(buf), (off_t)off) == (ssize_t)sizeof(buf))
		rc = 0;
	close(fd);
	return rc;
}

/* Read a little-endian u16 at @off in @path, or -1. */
static long read_u16(const char *path, long long off)
{
	uint8_t buf[2];
	int fd;
	long rc = -1;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	if (pread(fd, buf, sizeof(buf), (off_t)off) == (ssize_t)sizeof(buf))
		rc = buf[0] | (buf[1] << 8);
	close(fd);
	return rc;
}

/* The $MFT:$BITMAP bit for record @rec, or -1 if unreadable. */
static int mft_bitmap_bit(const char *path, uint64_t rec)
{
	struct ntfs_image img;
	int bit = -1;

	if (ntfs_image_open(&img, path, false, 0, 0) != 0)
		return -1;
	if (img.mft_bitmap && rec / 8 < img.mft_bitmap_size)
		bit = (img.mft_bitmap[rec / 8] >> (rec % 8)) & 1;
	ntfs_image_close(&img);
	return bit;
}

/* File offset of the first attribute of @type in $MFT record @rec, or -1.
 * Reads the record with its fixups undone, like attr_first_run. */
static long long rec_attr_off(const char *path, uint64_t rec, uint32_t type)
{
	uint8_t bs[512], r[4096];
	uint64_t cs, base;
	uint32_t size, a;
	int8_t c;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -1;
	if (pread(fd, bs, sizeof(bs), 0) != (ssize_t)sizeof(bs))
		goto out;
	cs = (uint64_t)get16(bs + 0x0b) * bs[0x0d];
	c = (int8_t)bs[0x40];
	size = c > 0 ? (uint32_t)(c * cs) : 1u << -c;
	base = get64(bs + 0x30) * cs + rec * size;
	if (size > sizeof(r) ||
	    pread(fd, r, size, (off_t)base) != (ssize_t)size ||
	    memcmp(r, "FILE", 4))
		goto out;
	for (uint32_t i = 1; i < get16(r + 6) && i * 512u <= size; i++)
		memcpy(r + i * 512u - 2, r + get16(r + 4) + 2u * i, 2);
	for (a = get16(r + 0x14); a + 0x48 <= size; a += get32(r + a + 4)) {
		if (get32(r + a) == 0xffffffffu || get32(r + a + 4) < 0x18)
			break;
		if (get32(r + a) == type) {
			close(fd);
			return (long long)base + a;
		}
	}
out:
	close(fd);
	return -1;
}

/* File offset of the $Bitmap byte holding cluster @cluster's bit, or -1. */
static long long bitmap_byte_off(const char *path, uint64_t cluster)
{
	struct ntfs_image img;
	uint64_t off = UINT64_MAX;

	if (ntfs_image_open(&img, path, false, 0, 0) != 0)
		return -1;
	off = ntfs_image_map(img.bitmap_runs, img.n_bitmap_runs, img.cluster_size,
			     cluster / 8);
	ntfs_image_close(&img);
	return off == UINT64_MAX ? -1 : (long long)off;
}

static void test_volume_verify_mft(void)
{
	struct ntfs_volume_verify out;
	long long mft100, mft0;
	int err, i;

	printf("test_volume_verify_mft\n");
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_volume_verify_mft: no fixture\n");
		return;
	}
	snprintf(snap, sizeof(snap), "%s/ttntfs-test-%d-mft-snap.img",
		 scratch_dir(), (int)getpid());

	/* (0) clean image: C checks every in-use slot, finds nothing.
	 * basic-4k.img: $MFT $DATA 302080 bytes = 295 records, 250 of
	 * them with the $MFT:$BITMAP bit set (probed 15 Dec 2026). */
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mft_checked);
	CHECK(out.mft_passed);
	CHECK(out.mft_records_checked == 250);
	CHECK(out.mft_records_bad == 0);
	CHECK(out.mirror_checked);
	CHECK(out.mirror_passed);
	CHECK(strstr(out.message, "agrees") != NULL);
	CHECK(strstr(out.message, "0 bad") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (1) zeroed IN_USE record nothing points at: the §1.6 class
	 * ntfsck misses. Record 100 is live (bitmap bit set) and
	 * outside check A's 0..3 range, so A stays clean. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP C zeroed\n"); return; }
	CHECK(mft_bitmap_bit(scratch, 100) == 1);
	CHECK(fill_record(scratch, 100, 0x00) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mft_checked);
	CHECK(!out.mft_passed);
	CHECK(out.mft_records_bad == 1);
	CHECK(out.mft_first_bad[0] == 100);
	CHECK(out.mirror_checked);
	CHECK(out.mirror_passed);
	CHECK(out.mirror_mismatches == 0);
	CHECK(strstr(out.message, "record 100") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (2) USA-corrupted record: flip one byte in sector 0's tail. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP C USA\n"); return; }
	mft100 = mft_rec_off(scratch, 100);
	CHECK(mft100 >= 0);
	if (mft100 < 0) { unlink(scratch); return; }
	CHECK(flip_byte(scratch, mft100 + 510) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mft_checked);
	CHECK(!out.mft_passed);
	CHECK(out.mft_records_bad == 1);
	CHECK(out.mft_first_bad[0] == 100);
	CHECK(strstr(out.message, "record 100") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (3) bad attribute walk: first attribute's length field is 0. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP C attr walk\n"); return; }
	mft100 = mft_rec_off(scratch, 100);
	CHECK(mft100 >= 0);
	if (mft100 < 0) { unlink(scratch); return; }
	{
		long ao = read_u16(scratch, mft100 + 0x14);
		CHECK(ao > 0);
		if (ao > 0)
			CHECK(write_u32(scratch, mft100 + ao + 4, 0) == 0);
	}
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mft_checked);
	CHECK(!out.mft_passed);
	CHECK(out.mft_records_bad == 1);
	CHECK(out.mft_first_bad[0] == 100);
	CHECK(strstr(out.message, "record 100") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (4) garbage in a free record: bit clear, skipped entirely.
	 * Record 27 is free on this fixture (bit clear, probed). */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP C free\n"); return; }
	CHECK(mft_bitmap_bit(scratch, 27) == 0);
	CHECK(fill_record(scratch, 27, 0xab) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mft_checked);
	CHECK(out.mft_passed);
	CHECK(out.mft_records_checked == 250);
	CHECK(out.mft_records_bad == 0);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (5) first 8 plus total: zero 10 live records. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP C first-8\n"); return; }
	for (i = 0; i < 10; i++)
		CHECK(fill_record(scratch, 64 + i, 0x00) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mft_checked);
	CHECK(!out.mft_passed);
	CHECK(out.mft_records_bad == 10);
	for (i = 0; i < 8; i++)
		CHECK(out.mft_first_bad[i] == (uint32_t)(64 + i));
	CHECK(strstr(out.message, "10 bad records") != NULL);
	CHECK(strstr(out.message, "record 64") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (6) freed record with a stale bitmap bit passes C: the
	 * round-192 over-claim shape. Record 100's IN_USE flag is
	 * cleared, the bit stays set, the bytes stay a valid record.
	 * C is structure-only; the bit/flag disagreement is B2's
	 * tolerated over-claim, not a C finding. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP C stale bit\n"); return; }
	mft100 = mft_rec_off(scratch, 100);
	CHECK(mft100 >= 0);
	if (mft100 < 0) { unlink(scratch); return; }
	CHECK(mft_bitmap_bit(scratch, 100) == 1);
	CHECK(write_u16(scratch, mft100 + 0x16, 0) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.mft_checked);
	CHECK(out.mft_passed);
	CHECK(out.mft_records_bad == 0);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (7) cannot-check: record 0's $BITMAP attribute type is
	 * corrupted (0xb0 -> 0xb1 at 0x148), so no $MFT:$BITMAP is
	 * found. The same flip changes record 0's bytes, so check A
	 * honestly reports an A1 mismatch on record 0 too -- this
	 * fixture cannot isolate C from A, and the test asserts both
	 * outcomes instead of pretending isolation. The C line itself
	 * says "could not run" and never says "clean" or "passed";
	 * "clean" in the combined message comes only from A's
	 * finding line ("on a clean volume"). */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP C cannot-check\n"); return; }
	mft0 = mft_rec_off(scratch, 0);
	CHECK(mft0 >= 0);
	if (mft0 < 0) { unlink(scratch); return; }
	CHECK(flip_byte(scratch, mft0 + 0x148) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(!out.mft_checked);
	CHECK(!out.mft_passed);
	CHECK(out.mft_reason[0] != '\0');
	CHECK(!out.mirror_passed);
	CHECK(out.mirror_mismatches == 1);
	CHECK(out.records_bad == 1);
	CHECK(strstr(out.message, "could not run") != NULL);
	CHECK(strstr(out.message, "record 0") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);
}

/*
 * Round 216 implements design R213 §7 step 3: ntfs_volume_verify()
 * with check B ($Bitmap consistency) wired alongside A and C.
 * Fixture map (grounded by probing basic-4k.img, tmp/r216-evidence.md):
 *   total clusters 65535 (total_sectors 524287), $Bitmap $DATA 8192
 *   bytes (exactly covers 65535 bits); $MFT 295 records, $MFT:$BITMAP
 *   40 bytes (covers 295 records); $MFT clusters 4..78, $MFTMirr
 *   cluster 32767, $LogFile clusters 32768..33094, $Bitmap clusters
 *   8199..8200 — 405 system clusters in all. B2 compares the
 *   $MFT:$BITMAP bit with the record's IN_USE flag for all 295 slots;
 *   B3 checks those 405 clusters' bits. Record 100 is live (bit set,
 *   flags 0x1); record 27 is free (bit clear).
 *
 *   clean        no patch: B passes, 295 records and 405 clusters
 *                checked, 0 under-claims, 0 over-claims.
 *   B1 bitmap    record 6's $DATA size 8192 -> 4096: covers 32768
 *                bits, the volume has 65535 clusters — finding.
 *                B3 skips the clusters past the short bitmap (the
 *                $LogFile clusters), so only 78 clusters are checked.
 *   B1 mftbitmap record 0's $BITMAP $DATA size 40 -> 8: covers 64
 *                bits, $MFT has 295 records — finding. The patch is
 *                inside record 0, so check A honestly reports an A1
 *                mismatch on record 0 too, and check C cannot-checks
 *                (bitmap shorter than the record count); the test
 *                asserts all three instead of pretending isolation.
 *   B2 under     clear record 100's $MFT:$BITMAP bit (byte 12, bit 4
 *                of the bitmap data): 1 under-claim, first_bad 100.
 *                ntfsck -n exits 4 on the same fixture (oracle).
 *   B3 under     clear cluster 4's $Bitmap bit (byte 0, bit 4 of the
 *                $Bitmap data): 1 under-claim, first_bad_cluster 4.
 *                ntfsck -n exits 4 on the same fixture (oracle).
 *   over-claim   clear record 100's IN_USE flag (round-215 case-6
 *                shape): bit set, flag clear, bytes valid — C passes
 *                and B counts 1 tolerated over-claim, not a finding.
 *   dirty B2/B3  the same under-claim fixtures on a dirty volume:
 *                counted, reported "unverified", never "corrupt".
 *   B cannot     flip the first mapping-pairs byte of record 6's
 *                $DATA: the $Bitmap run list is undecodable, so B1
 *                (bitmap half) and B3 cannot run; B1 (mft half) and
 *                B2 still run and find nothing, so the whole check
 *                cannot-checks.
 *
 * Every case also pins the read-only guarantee: the image is
 * byte-identical before and after the verify call.
 */

static void test_volume_verify_bitmap(void)
{
	struct ntfs_volume_verify out;
	struct vol_rec v;
	long long mft100, byte_off, attr_off, mpo;
	int err;

	printf("test_volume_verify_bitmap\n");
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_volume_verify_bitmap: no fixture\n");
		return;
	}
	snprintf(snap, sizeof(snap), "%s/ttntfs-test-%d-bitmap-snap.img",
		 scratch_dir(), (int)getpid());

	/* (0) clean image: B passes, and the verify writes nothing. */
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.bitmap_checked);
	CHECK(out.bitmap_passed);
	CHECK(out.bitmap_underclaims == 0);
	CHECK(out.bitmap_overclaims == 0);
	CHECK(out.bitmap_mft_checked == 295);
	CHECK(out.bitmap_clusters_checked == 405);
	CHECK(out.mft_checked);
	CHECK(out.mft_passed);
	CHECK(out.mft_records_checked == 250);
	CHECK(out.mirror_checked);
	CHECK(out.mirror_passed);
	CHECK(strstr(out.message, "consistency") != NULL);
	CHECK(strstr(out.message, "0 over-claimed") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (1) B1: $Bitmap $DATA too short for the cluster count. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP B1 bitmap\n"); return; }
	attr_off = rec_attr_off(scratch, 6, 0x80);
	CHECK(attr_off >= 0);
	if (attr_off < 0) { unlink(scratch); return; }
	CHECK(write_u64(scratch, attr_off + 0x30, 4096) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.bitmap_checked);
	CHECK(!out.bitmap_passed);
	CHECK(out.bitmap_underclaims == 0);
	CHECK(out.bitmap_mft_checked == 295);
	CHECK(out.bitmap_clusters_checked == 78);
	CHECK(out.mft_checked);
	CHECK(out.mft_passed);
	CHECK(out.mirror_checked);
	CHECK(out.mirror_passed);
	CHECK(strstr(out.message, "covers") != NULL);
	CHECK(strstr(out.message, "65535") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (2) B1: $MFT:$BITMAP $DATA too short for the record count.
	 * The patch is inside record 0, so A1 and C cannot-check ride
	 * along honestly; all three outcomes are asserted. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP B1 mftbitmap\n"); return; }
	attr_off = rec_attr_off(scratch, 0, 0xb0);
	CHECK(attr_off >= 0);
	if (attr_off < 0) { unlink(scratch); return; }
	CHECK(write_u64(scratch, attr_off + 0x30, 8) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.bitmap_checked);
	CHECK(!out.bitmap_passed);
	CHECK(out.bitmap_mft_checked == 0);
	CHECK(out.bitmap_clusters_checked == 405);
	CHECK(!out.mft_checked);
	CHECK(!out.mft_passed);
	CHECK(out.mirror_mismatches == 1);
	CHECK(out.records_bad == 1);
	CHECK(strstr(out.message, "$MFT:$BITMAP") != NULL);
	CHECK(strstr(out.message, "covers 64 bits") != NULL);
	CHECK(strstr(out.message, "records") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (3) B2 under-claim: record 100 in use, its bit cleared. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP B2 under\n"); return; }
	CHECK(mft_bitmap_bit(scratch, 100) == 1);
	byte_off = mft_bitmap_byte(scratch, 100);
	CHECK(byte_off >= 0);
	if (byte_off < 0) { unlink(scratch); return; }
	CHECK(patch_bit(scratch, byte_off, 4, false) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.bitmap_checked);
	CHECK(!out.bitmap_passed);
	CHECK(out.bitmap_underclaims == 1);
	CHECK(out.bitmap_overclaims == 0);
	CHECK(out.bitmap_first_bad_mft == 100);
	CHECK(out.bitmap_mft_checked == 295);
	CHECK(out.mft_checked);
	CHECK(out.mft_passed);
	CHECK(out.mft_records_checked == 249);
	CHECK(out.mirror_checked);
	CHECK(out.mirror_passed);
	CHECK(strstr(out.message, "Record 100") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	fsck_image_expects_errors(scratch, "B2 under-claim");
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (4) B3 under-claim: $MFT cluster 4, its bit cleared. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP B3 under\n"); return; }
	byte_off = bitmap_byte_off(scratch, 4);
	CHECK(byte_off >= 0);
	if (byte_off < 0) { unlink(scratch); return; }
	CHECK(patch_bit(scratch, byte_off, 4, false) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.bitmap_checked);
	CHECK(!out.bitmap_passed);
	CHECK(out.bitmap_underclaims == 1);
	CHECK(out.bitmap_overclaims == 0);
	CHECK(out.bitmap_first_bad_cluster == 4);
	CHECK(out.bitmap_clusters_checked == 405);
	CHECK(out.mft_checked);
	CHECK(out.mft_passed);
	CHECK(out.mft_records_checked == 250);
	CHECK(out.mirror_checked);
	CHECK(out.mirror_passed);
	CHECK(strstr(out.message, "Cluster 4") != NULL);
	CHECK(strstr(out.message, "chkdsk") != NULL);
	fsck_image_expects_errors(scratch, "B3 under-claim");
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (5) Over-claim tolerated: record 100's IN_USE flag cleared,
	 * the bit stays set, the bytes stay a valid record. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP B over-claim\n"); return; }
	mft100 = mft_rec_off(scratch, 100);
	CHECK(mft100 >= 0);
	if (mft100 < 0) { unlink(scratch); return; }
	CHECK(mft_bitmap_bit(scratch, 100) == 1);
	CHECK(write_u16(scratch, mft100 + 0x16, 0) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.bitmap_checked);
	CHECK(out.bitmap_passed);
	CHECK(out.bitmap_underclaims == 0);
	CHECK(out.bitmap_overclaims == 1);
	CHECK(out.mft_checked);
	CHECK(out.mft_passed);
	CHECK(out.mft_records_bad == 0);
	CHECK(strstr(out.message, "1 over-claimed") != NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (6) Dirty B2: the same under-claim, downgraded to unverified. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP dirty B2\n"); return; }
	CHECK(locate_vol_rec(scratch, &v) == 0);
	CHECK(mark_dirty_on_disk(scratch, &v) == 0);
	CHECK(mft_bitmap_bit(scratch, 100) == 1);
	byte_off = mft_bitmap_byte(scratch, 100);
	CHECK(byte_off >= 0);
	if (byte_off < 0) { unlink(scratch); return; }
	CHECK(patch_bit(scratch, byte_off, 4, false) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.bitmap_checked);
	CHECK(!out.bitmap_passed);
	CHECK(out.bitmap_underclaims == 1);
	CHECK(out.bitmap_first_bad_mft == 100);
	CHECK(out.mft_checked);
	CHECK(out.mft_passed);
	CHECK(out.mirror_checked);
	CHECK(out.mirror_passed);
	CHECK(strstr(out.message, "unverified") != NULL);
	CHECK(strstr(out.message, "corrupt") == NULL);
	CHECK(strstr(out.message, "run chkdsk in Windows") == NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (7) Dirty B3: the same under-claim, downgraded to unverified. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP dirty B3\n"); return; }
	CHECK(locate_vol_rec(scratch, &v) == 0);
	CHECK(mark_dirty_on_disk(scratch, &v) == 0);
	byte_off = bitmap_byte_off(scratch, 4);
	CHECK(byte_off >= 0);
	if (byte_off < 0) { unlink(scratch); return; }
	CHECK(patch_bit(scratch, byte_off, 4, false) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(out.bitmap_checked);
	CHECK(!out.bitmap_passed);
	CHECK(out.bitmap_underclaims == 1);
	CHECK(out.bitmap_first_bad_cluster == 4);
	CHECK(out.mft_checked);
	CHECK(out.mft_passed);
	CHECK(out.mirror_checked);
	CHECK(out.mirror_passed);
	CHECK(strstr(out.message, "unverified") != NULL);
	CHECK(strstr(out.message, "corrupt") == NULL);
	CHECK(strstr(out.message, "run chkdsk in Windows") == NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);

	/* (8) Cannot-check: record 6's $DATA runs undecodable, so the
	 * $Bitmap has no run list. B1 (mft half) and B2 still run and
	 * find nothing; the whole check cannot-checks. */
	if (copy_fixture("basic-4k.img") != 0) { fprintf(stderr, "SKIP B cannot-check\n"); return; }
	mpo = rec_data_mpo_off(scratch, 6);
	CHECK(mpo >= 0);
	if (mpo < 0) { unlink(scratch); return; }
	CHECK(flip_byte(scratch, mpo) == 0);
	CHECK(copy_file(scratch, snap) == 0);
	err = run_verify(&out);
	CHECK(err == 0);
	CHECK(!out.bitmap_checked);
	CHECK(!out.bitmap_passed);
	CHECK(out.bitmap_reason[0] != '\0');
	CHECK(out.bitmap_mft_checked == 295);
	CHECK(out.bitmap_underclaims == 0);
	CHECK(out.mft_checked);
	CHECK(out.mft_passed);
	CHECK(out.mirror_checked);
	CHECK(out.mirror_passed);
	CHECK(strstr(out.message, "could not run") != NULL);
	CHECK(strstr(out.message, "clean") == NULL);
	CHECK(strstr(out.message, "passed") == NULL);
	CHECK(files_equal(scratch, snap));
	unlink(scratch);
	unlink(snap);
}

int main(void)
{
	test_journal_clean_rule();
	test_headerless_is_not_dirty();
	test_rw_mount_retires_the_journal_in_two_writes();
	test_nonempty_journal_rw();
	test_probe_light_matches();
	test_one_flush_per_sync();
	ntfs_set_logger(log_to_stderr, NULL);
	test_ro_unmount_keeps_dirty();
	test_error_ro_unmount();
	test_errors_rw_unmount();
	test_failed_discard_stays_read_only();
	test_failed_discard_leaves_journal_untouched();
	test_discard_succeeds_read_write();
	test_discard_with_mft_mirror_mismatch_stays_read_only();
	test_volume_verify_mirror();
	test_volume_verify_mft();
	test_volume_verify_bitmap();
	test_clear_dirty_mounts_read_write();
	test_dirty_volume_replay_proof();
	test_dirty_volume_flag_survives_replay();
	test_dirty_volume_redo_applies();
	test_dirty_flag_written_eagerly();
	test_clear_dirty_refused();
	test_clear_dirty_switch_refused();
	test_clear_dirty_write_fails();
	CHECK(busy_inode_logs == 0);
	test_boot_sector_geometry_refusals();
	test_boot_sector_spc_refused_early();
	test_attrdef_too_small_refused();
	test_attrdef_too_large_refused();
	test_quota_removal_remount_rw();
	test_sd_lookup();
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}

/* ---- quota removal: the kernel remount path --------------------------- */

static int set_param(struct fs_context *fc, const char *key, const char *value)
{
	struct fs_parameter param = {
		.key = key,
		.type = value ? fs_value_is_string : fs_value_is_flag,
		.string = (char *)value,
		.size = value ? strlen(value) : 0,
	};

	return fc->ops->parse_param(fc, &param);
}

/*
 * Quota removal (upstream cbe287fd65f1, "ntfs: remove unsupported quota
 * handling"): the driver never maintained quota metadata, and the only
 * runtime quota path was the rw-remount marker ntfs_mark_quotas_out_of_date(),
 * which looked the $Q index up under the wrong name ("$I30") and always
 * failed -- so remounting a volume with $Quota (every mkntfs image has
 * one, MFT record 9) read-write through the kernel's reconfigure path
 * returned -EROFS and flagged volume errors. The port's own mount path
 * worked around it (ntfs_glue_make_rw skips the marker), but the kernel
 * path stayed broken. With the quota code removed, the same remount
 * succeeds. This drives the fs_context ops directly: read-only mount,
 * reconfigure to read-write, then back to read-only for a clean teardown.
 * A throwaway ntfs_mount first runs the one-time module init
 * (ntfs_glue_module_init is static to super_glue.c).
 */
static void test_quota_removal_remount_rw(void)
{
	struct fs_context fc;
	struct super_block *sb;
	struct ntfs_bdev *dev;
	struct ntfs_volume_info info;
	ntfs_volume_t *vol;
	int err;

	printf("test_quota_removal_remount_rw\n");
	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_quota_removal_remount_rw: no fixture\n");
		return;
	}
	/* One-time module init, as ntfs_mount does it. */
	{
		struct ntfs_mount_options o = { .flags = NTFS_MOUNT_RDONLY,
				.uid = 0, .gid = 0, .fmask = 022, .dmask = 022 };
		dev = ntfs_bdev_open_path(scratch, false);
		if (!dev) { unlink(scratch); return; }
		err = ntfs_mount(dev, &o, &vol);
		if (err) { ntfs_bdev_close(dev); unlink(scratch); return; }
		ntfs_volume_get_info(vol, &info);
		CHECK(info.read_only);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
	}

	memset(&fc, 0, sizeof(fc));
	dev = ntfs_bdev_open_path(scratch, false);
	if (!dev) { unlink(scratch); return; }
	fc.bdev = dev;
	fc.purpose = FS_CONTEXT_FOR_MOUNT;
	fc.sb_flags = SB_RDONLY;
	err = ntfs_fs_type.init_fs_context(&fc);
	CHECK(err == 0);
	if (err) goto out_dev;
	/* The mount options the glue applies, in miniature. */
	CHECK(set_param(&fc, "uid", "0") == 0);
	CHECK(set_param(&fc, "gid", "0") == 0);
	CHECK(set_param(&fc, "fmask", "022") == 0);
	CHECK(set_param(&fc, "dmask", "022") == 0);
	CHECK(set_param(&fc, "errors", "remount-ro") == 0);
	err = fc.ops->get_tree(&fc);
	CHECK(err == 0);
	if (err) goto out_fc;
	sb = fc.root->d_sb;
	CHECK(sb_rdonly(sb));

	/* Read-write remount: -EROFS while the quota marker is in the way.
	 * reconfigure() itself never touches sb->s_flags -- in the kernel
	 * the VFS applies fc->sb_flags to the superblock after it returns
	 * 0, so the test does that step itself, exactly as do_remount()
	 * would. The assertion that matters is the return value. */
	fc.sb_flags = 0;
	err = fc.ops->reconfigure(&fc);
	CHECK(err == 0);
	if (err)
		fprintf(stderr, "FAIL: rw remount refused (%d)\n", err);
	else
		sb->s_flags &= ~SB_RDONLY;
	CHECK(!sb_rdonly(sb));

	/* Back to read-only, so the teardown takes the clean path. */
	fc.sb_flags = SB_RDONLY;
	err = fc.ops->reconfigure(&fc);
	CHECK(err == 0);
	if (!err)
		sb->s_flags |= SB_RDONLY;
	CHECK(sb_rdonly(sb));

	/* Teardown, mirroring ntfs_glue_teardown in super_glue.c. */
	sync_filesystem(sb);
	sb->s_flags &= ~SB_ACTIVE;
	if (sb->s_root && sb->s_root->d_inode) {
		iput(sb->s_root->d_inode);
		sb->s_root->d_inode = NULL;
	}
	if (sb->s_op && sb->s_op->put_super)
		sb->s_op->put_super(sb);
	sb->s_fs_info = NULL;
	sb_free(sb);
out_fc:
	if (fc.ops && fc.ops->free)
		fc.ops->free(&fc);
out_dev:
	ntfs_bdev_close(dev);
	unlink(scratch);
}

/* ---- $SDS lookup + cache (docs/ACL-DESIGN.md §2.3) ---------------------- */

/*
 * The volume handle behind ntfscore.h's ntfs_volume_t (core/vfs/glue.h):
 * its first two fields are sb and the core struct ntfs_volume *.
 * Declared here rather than including volume.h (see test_links.c for
 * the same pattern). Only the layout of those two fields is relied on.
 */
struct ntfs_volume_handle_test {
	struct super_block *sb;
	struct ntfs_volume *vol;
};

struct ntfs_volume;
int ntfs_sd_mode(struct ntfs_volume *vol, uint32_t security_id, bool is_dir,
		 unsigned int *mode_out);
void ntfs_sd_cache_stats(struct ntfs_volume *vol, unsigned long *hits,
			 unsigned long *misses);

/*
 * $SDS lookup + per-volume cache, against a fresh mkntfs image. The
 * image's $SDS holds two entries (confirmed 2026-11-28 by parsing
 * tools/images/basic-4k.img directly): security_id 256, DACL SYSTEM +
 * Administrators allow read-only (mask 0x00120089) -> 0440; 257, the
 * same SIDs allow read+write (mask 0x0012019f) -> 0660. Owner and group
 * are both Administrators in both SDs, so owner == group == r / rw and
 * other == 0 (no Everyone ACE). The pinned modes below are those
 * hand-derived values, not the parser's own output: the parser is
 * pinned separately by test_sd's 58 checks, so this test pins the
 * wiring (lookup finds the right entry, the cache returns it again,
 * unknown ids fail).
 *
 * With the lookup stubbed to -ENODATA every ntfs_sd_mode() call here
 * fails; with the cache keyed wrong (e.g. by security_id only and the
 * is_dir bit dropped) the 257 directory call would return the file
 * entry -- here the bits coincide, so that case is pinned by the
 * stats: the second 256 lookup must be a hit, not a re-read.
 */
static void test_sd_lookup(void)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *handle;
	struct ntfs_volume *vol;
	struct ntfs_mount_options o = { .flags = NTFS_MOUNT_RDONLY,
					 .uid = 0, .gid = 0,
					 .fmask = 022, .dmask = 022 };
	unsigned int mode;
	unsigned long hits, misses, h0, m0;
	int err;

	if (copy_fixture("basic-4k.img") != 0) {
		fprintf(stderr, "SKIP test_sd_lookup: no fixture\n");
		return;
	}
	dev = ntfs_bdev_open_path(scratch, true);
	if (!dev) {
		fprintf(stderr, "SKIP test_sd_lookup: bdev open failed\n");
		goto out_unlink;
	}
	err = ntfs_mount(dev, &o, &handle);
	if (err) {
		fprintf(stderr, "SKIP test_sd_lookup: mount failed %d\n", err);
		ntfs_bdev_close(dev);
		goto out_unlink;
	}
	vol = ((struct ntfs_volume_handle_test *)handle)->vol;

	/* The mount itself warms the cache: mkntfs gives the metadata
	 * files security_ids (records 1/2/6/8/10 carry 256, 9/11 carry
	 * 257, confirmed by parsing the image directly) and the
	 * inode-load hook looks them up as they load. Pin deltas, not
	 * absolute counts. */
	ntfs_sd_cache_stats(vol, &hits, &misses);
	h0 = hits;
	m0 = misses;

	/* 256: Administrators read-only -> 0440. */
	mode = 0777;
	CHECK(ntfs_sd_mode(vol, 256, false, &mode) == 0);
	CHECK(mode == 0440);
	/* A second lookup of the same id is a cache hit, same answer. */
	mode = 0777;
	CHECK(ntfs_sd_mode(vol, 256, false, &mode) == 0);
	CHECK(mode == 0440);
	ntfs_sd_cache_stats(vol, &hits, &misses);
	/* Two lookups, one id: exactly two counter events, at least one
	 * a hit (the second lookup cannot miss -- the first one cached
	 * it), at most one a miss. */
	CHECK(hits - h0 + (misses - m0) == 2);
	CHECK(hits - h0 >= 1);
	CHECK(misses - m0 <= 1);
	/* 257: Administrators read+write -> 0660, for a file and for a
	 * directory (no FILE_DELETE_CHILD here, so the same bits). */
	mode = 0777;
	CHECK(ntfs_sd_mode(vol, 257, false, &mode) == 0);
	CHECK(mode == 0660);
	mode = 0777;
	CHECK(ntfs_sd_mode(vol, 257, true, &mode) == 0);
	CHECK(mode == 0660);
	/* Unknown id and id 0 are errors, never a mode. */
	mode = 0777;
	CHECK(ntfs_sd_mode(vol, 999999, false, &mode) != 0);
	CHECK(mode == 0777);
	CHECK(ntfs_sd_mode(vol, 0, false, &mode) != 0);

	ntfs_unmount(handle);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(scratch);
}
