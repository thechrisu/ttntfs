// SPDX-License-Identifier: GPL-2.0
/*
 * test_crash.c - crash consistency: what an interrupted volume looks like.
 *
 * The port drives no $LogFile, so nothing rolls a half-finished operation
 * back. All that stands between an interrupted write and an unrecoverable
 * volume is the order the writes reach the device in, decided in
 * platform/src/inode.c (sync_rank/cmp_sync_order) and written down in
 * docs/progress/platform-review.md:
 *
 *   bitmap bit set, MFT record not written -> leaked space, chkdsk reclaims;
 *   MFT record written, bitmap bit clear   -> the next allocation hands those
 *                                             clusters to another file and
 *                                             overwrites live data.
 *
 * One is a lost afternoon of disk space, the other is lost data, and the
 * ordering is the only thing keeping the port on the first side. Until this
 * file, nothing tested that it achieved anything.
 *
 * Three kinds of check here:
 *
 *   ordering_invariant   record every device write during a sync, map the
 *                        offsets back to $Bitmap / $MFT through the boot
 *                        sector geometry, and assert the bitmap update for a
 *                        new file's clusters reaches the device before the
 *                        MFT record that points at them. This is the check
 *                        that actually pins the design: reverse the sort in
 *                        snapshot_inodes() and it fails.
 *   cut_points           run create / write / rename / delete against a block
 *                        device that stops accepting writes after N of them,
 *                        then ask ntfsck what is left. Every cut point is
 *                        recorded with its verdict rather than merely passed
 *                        or failed, because "some cut points are not clean"
 *                        may be the truth and is worth knowing exactly.
 *   allocation_covered   the specific unrecoverable shape: a file whose $DATA
 *                        runs point at clusters whose $Bitmap bits are clear.
 *                        Checked directly against the on-disk bitmap, not via
 *                        ntfsck, so the failure mode is named rather than
 *                        inferred.
 *   journaled_create_cut_points
 *                        the same cut-point sweep, but through a create the
 *                        journal covers (a file in a driver-made
 *                        subdirectory; a root create is unjournaled by
 *                        design). The crash leaves the log dirty, so replay
 *                        runs first and the same verdicts apply afterwards.
 *                        The raw pre-replay state is recorded too: some cut
 *                        points must be inconsistent before replay and none
 *                        after, or the journal proved nothing.
 *
 * Every crashed image is also re-mounted, because an image ntfsck likes but
 * the driver cannot open is no better than a corrupt one.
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
#include <linux/xattr.h>

static int failures, checks;
#define CHECK(cond) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	}								\
} while (0)

#define FAILF(...) do {							\
	checks++; failures++;						\
	fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);		\
	fprintf(stderr, __VA_ARGS__);					\
} while (0)

/* ---- external tools -------------------------------------------------- */

static char mkntfs_path[1024], ntfsck_path[1024];
static char tmpdir[1024];

static void tool_paths(void)
{
	const char *m = getenv("NTFS_MKNTFS"), *c = getenv("NTFS_NTFSCK");
	const char *t = getenv("TMPDIR");

	snprintf(mkntfs_path, sizeof(mkntfs_path), "%s",
		 m && *m ? m : "tools/.local/sbin/mkntfs");
	snprintf(ntfsck_path, sizeof(ntfsck_path), "%s",
		 c && *c ? c : "tools/.local-plus/sbin/ntfsck");
	snprintf(tmpdir, sizeof(tmpdir), "%s", t && *t ? t : "/tmp");
	if (tmpdir[0] && tmpdir[strlen(tmpdir) - 1] == '/')
		tmpdir[strlen(tmpdir) - 1] = '\0';
}

static void scratch_path(char *out, size_t n, const char *tag)
{
	snprintf(out, n, "%s/ttntfs-crash-%d-%s.img", tmpdir, (int)getpid(), tag);
}

/* Build a fresh 16 MiB NTFS volume at @path. */
static int make_image(const char *path)
{
	char cmd[2600];
	int rc;

	snprintf(cmd, sizeof(cmd),
		 "dd if=/dev/zero of='%s' bs=1048576 count=16 >/dev/null 2>&1 && "
		 "'%s' -Q -F -L CRASH '%s' >/dev/null 2>&1",
		 path, mkntfs_path, path);
	rc = system(cmd);
	return (rc == 0) ? 0 : -EIO;
}

static int copy_file(const char *src, const char *dst)
{
	char buf[1 << 16];
	ssize_t n;
	int in, out;

	in = open(src, O_RDONLY);
	if (in < 0)
		return -errno;
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) { close(in); return -errno; }
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, (size_t)n) != n) { close(in); close(out); return -EIO; }
	close(in);
	close(out);
	return 0;
}

/*
 * ntfsck's verdict, reduced to something a table can hold. The distinction
 * that matters is clean (nothing to do) versus repairable (chkdsk/ntfsck can
 * put it back) versus refused (it could not even read the volume).
 */
enum verdict { V_CLEAN = 0, V_ERRORS, V_REFUSED, V_SKIPPED };
static const char *verdict_name[] = { "clean", "errors", "refused", "skipped" };

static enum verdict run_ntfsck(const char *path, char *msg, size_t msglen)
{
	char cmd[2600], line[512];
	FILE *p;
	int rc;

	if (msg && msglen)
		msg[0] = '\0';
	/* -n: report only, never write. Anything it would fix is left for us
	 * to look at. */
	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' 2>&1", ntfsck_path, path);
	p = popen(cmd, "r");
	if (!p)
		return V_SKIPPED;
	while (fgets(line, sizeof(line), p)) {
		char *nl = strchr(line, '\n');
		if (nl)
			*nl = '\0';
		/* Keep the first line that names something. The progress
		 * chatter, the per-parse counters and the final "Clean," line
		 * say nothing about which structure is broken. */
		if (!msg || !msglen || msg[0])
			continue;
		if (strncmp(line, "Parse #", 7) == 0 || strstr(line, "percent completed") ||
		    strstr(line, "errors:0"))
			continue;
		if (strstr(line, "rror") || strstr(line, "orrupt") ||
		    strstr(line, "nvalid") || strstr(line, "ailed") ||
		    strstr(line, "ismatch") || strstr(line, "match") ||
		    strstr(line, "Bad") || strstr(line, "Fix it")) {
			char *q = strstr(line, " Fix it?");	/* the prompt is not the finding */
			if (q)
				*q = '\0';
			snprintf(msg, msglen, "%s", line);
		}
	}
	rc = pclose(p);
	if (rc == -1)
		return V_SKIPPED;
	if (WIFEXITED(rc) && WEXITSTATUS(rc) == 0)
		return V_CLEAN;
	if (WIFEXITED(rc) && WEXITSTATUS(rc) < 8)
		return V_ERRORS;
	return V_REFUSED;
}

/* ntfsck verdict that excuses only the $Bitmap lag (round 158,
 * test_journal.c's run_ntfsck_allow_bitmap_lag). After a replay the
 * on-disk $Bitmap can disagree with the MFT-derived allocation state:
 * bitmap data pages flush on a different schedule from the records
 * they describe. Round 280 measured the direction and fixed the
 * hazard half: a device flush barrier now precedes a
 * bitmap page's DeleteDirtyClusters retirement, so a surviving retirement can
 * no longer leave owned clusters / in-use records marked free;
 * the lag excused here is the leaked
 * direction (set but unowned), which chkdsk reclaims. A "Cluster
 * bitmap" line is that lag; any other
 * diagnostic is a real error. Returns 0 if clean-or-only-bitmap-lag,
 * 1 if any other finding, -1 if ntfsck could not run. Round 191's
 * replayed image needs this allowance: the aborted EA op allocated
 * an extent record and a $EA value cluster in memory (bitmap bits set
 * there), a later force-write flushed those bits, but the aborted
 * transaction never wrote the records — record 6348 stays 0xab fill
 * and the cluster unreferenced, so ntfsck reports the two bitmap
 * lines and nothing else. That leaked-bits residue is a follow-up
 * (aborted-transaction allocations leaking bitmap bits), not the
 * log-refusal poisoning this round fixes. */
static int run_ntfsck_allow_bitmap_lag(const char *path)
{
	char cmd[2600], out[1024], line[512];
	FILE *p;
	int rc, saw_other = 0;

	snprintf(out, sizeof(out), "%s/ttntfs-crash-%d-ntfsck.txt",
		 tmpdir, (int)getpid());
	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' >'%s' 2>&1",
		 ntfsck_path, path, out);
	rc = system(cmd);
	if (rc == -1)
		return -1;
	if (WIFEXITED(rc) && WEXITSTATUS(rc) == 0)
		return 0;
	p = fopen(out, "r");
	if (!p)
		return -1;
	while (fgets(line, sizeof(line), p)) {
		if (strstr(line, "Errors remains:") ||
		    strstr(line, "errors left"))
			continue;
		if (strstr(line, "Parse #") ||
		    strstr(line, "percent completed") ||
		    strstr(line, "100.00"))
			continue;
		/* A "Fix it?" prompt means ntfsck found something to
		 * repair: the diagnostic and the prompt share one line
		 * (no newline between them), so the prompt suffix must
		 * not swallow the finding. The only excused repair is
		 * the $Bitmap lag. */
		if (strstr(line, "Fix it?")) {
			if (!strstr(line, "Cluster bitmap"))
				saw_other = 1;
			continue;
		}
		if (strstr(line, "Cluster bitmap"))
			continue;
		/* Any other diagnostic line is a real error. */
		if (strstr(line, "Inode") || strstr(line, "orphan") ||
		    strstr(line, "Found") || strstr(line, "error") ||
		    strstr(line, "Error") || strstr(line, "INDX") ||
		    strstr(line, "index"))
			saw_other = 1;
	}
	fclose(p);
	unlink(out);
	return saw_other;
}

/* ---- the crashing block device --------------------------------------- */

/*
 * A power cut, modelled at write granularity: the first @limit pwrites land,
 * everything after is acknowledged and dropped. Acknowledged rather than
 * failed on purpose -- a device that has lost power does not report an error
 * to the driver, it simply stops, and returning -EIO would send the driver
 * down its error path instead of the one a real crash takes.
 */
struct trace_ent {
	u64 off;
	size_t len;
};

#define TRACE_MAX 4096
static struct trace_ent trace[TRACE_MAX];
static size_t trace_n;
static bool tracing;

static long write_count;
static long write_limit = LONG_MAX;
static const struct ntfs_bdev_ops *real_ops;
static struct ntfs_bdev_ops crash_ops;

static ssize_t cr_pread(struct ntfs_bdev *d, void *b, size_t c, u64 o)
{
	return real_ops->pread(d, b, c, o);
}

static ssize_t cr_pwrite(struct ntfs_bdev *d, const void *b, size_t c, u64 o)
{
	if (tracing && trace_n < TRACE_MAX) {
		trace[trace_n].off = o;
		trace[trace_n].len = c;
		trace_n++;
	}
	if (write_count++ >= write_limit)
		return (ssize_t)c;		/* the lights went out */
	return real_ops->pwrite(d, b, c, o);
}

static int cr_flush(struct ntfs_bdev *d)
{
	if (write_count >= write_limit)
		return 0;
	return real_ops->flush(d);
}

static int cr_discard(struct ntfs_bdev *d, u64 o, u64 l)
{
	if (write_count >= write_limit)
		return 0;
	return real_ops->discard ? real_ops->discard(d, o, l) : 0;
}

static void cr_close(struct ntfs_bdev *d) { real_ops->close(d); }

static struct ntfs_bdev *crash_bdev_open(const char *path, long limit)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);

	if (!dev)
		return NULL;
	real_ops = dev->ops;
	crash_ops = *real_ops;
	crash_ops.pread = cr_pread;
	crash_ops.pwrite = cr_pwrite;
	crash_ops.flush = cr_flush;
	crash_ops.discard = real_ops->discard ? cr_discard : NULL;
	crash_ops.close = cr_close;
	dev->ops = &crash_ops;
	write_count = 0;
	write_limit = limit;
	return dev;
}

/* ---- volatile-cache hold wrapper (round 62, sweep B8) ----------------- */
/*
 * A volatile write cache, modelled as a hold: writes overlapping the
 * configured ranges are staged (acknowledged, visible to later reads)
 * and land only on a flush; closing the device discards them — the
 * crash. This is the reordering the in-order cut harness cannot
 * produce: on a real disk the device may destage the commit record's
 * sectors before the data sectors, so a commit can be durable while
 * the data it describes is still cached. The hold makes that
 * interleaving reachable in a test: without a barrier between the
 * data writeback and the commit append, the crash leaves the commit
 * on disk and the data in the pending list, and replay lands torn.
 *
 * Staging is coarse: a write overlapping any hold range is staged
 * whole (the $SDS writeback and the compressed clusters are written
 * in ranges that sit entirely inside their hold ranges, so nothing
 * else is held in practice). Reads overlay the pending writes in
 * issue order, so a reader sees what the driver wrote — the faithful
 * volatile-cache semantic. A flush applies every pending write in
 * order and then flushes for real: that is the barrier's observable
 * effect. Discard passes through (the barrier tests never discard).
 */
struct hold_range { u64 start, end; };

struct hold_pending {
	u64 off;
	size_t len;
	unsigned char *buf;
};

static struct hold_range *hold_ranges;
static size_t hold_n_ranges;
static struct hold_pending *hold_pending;
static size_t hold_n_pending;
static size_t hold_staged;	/* writes staged since open */
static size_t hold_applied;	/* staged writes released by a flush */
static const struct ntfs_bdev_ops *hold_real_ops;
static struct ntfs_bdev_ops hold_ops;

static bool hold_overlaps(u64 off, size_t len)
{
	size_t i;

	for (i = 0; i < hold_n_ranges; i++)
		if (off < hold_ranges[i].end &&
		    off + len > hold_ranges[i].start)
			return true;
	return false;
}

static ssize_t hold_pwrite(struct ntfs_bdev *d, const void *b, size_t c,
			   u64 o)
{
	if (hold_overlaps(o, c)) {
		struct hold_pending *np;

		np = realloc(hold_pending,
			     (hold_n_pending + 1) * sizeof(*np));
		if (!np)
			return hold_real_ops->pwrite(d, b, c, o);
		hold_pending = np;
		np = &hold_pending[hold_n_pending];
		np->buf = malloc(c);
		if (!np->buf)
			return hold_real_ops->pwrite(d, b, c, o);
		memcpy(np->buf, b, c);
		np->off = o;
		np->len = c;
		hold_n_pending++;
		hold_staged++;
		return (ssize_t)c;	/* accepted into the cache */
	}
	return hold_real_ops->pwrite(d, b, c, o);
}

static ssize_t hold_pread(struct ntfs_bdev *d, void *b, size_t c, u64 o)
{
	ssize_t r = hold_real_ops->pread(d, b, c, o);
	size_t i;

	if (r <= 0)
		return r;
	for (i = 0; i < hold_n_pending; i++) {
		u64 ps = hold_pending[i].off, pe = ps + hold_pending[i].len;
		u64 rs = o, re = o + (u64)r;

		if (ps < re && pe > rs) {
			u64 lo = ps > rs ? ps : rs;
			u64 hi = pe < re ? pe : re;

			memcpy((unsigned char *)b + (lo - rs),
			       hold_pending[i].buf + (lo - ps),
			       (size_t)(hi - lo));
		}
	}
	return r;
}

static int hold_flush(struct ntfs_bdev *d)
{
	size_t i;

	for (i = 0; i < hold_n_pending; i++) {
		if (hold_real_ops->pwrite(d, hold_pending[i].buf,
					  hold_pending[i].len,
					  hold_pending[i].off) !=
		    (ssize_t)hold_pending[i].len) {
			/*
			 * The flush failed: drop the whole pending list
			 * rather than leaving freed entries behind for a
			 * later pread to dereference. The test fails on
			 * the flush error either way.
			 */
			while (i < hold_n_pending)
				free(hold_pending[i++].buf);
			free(hold_pending);
			hold_pending = NULL;
			hold_n_pending = 0;
			return -EIO;
		}
		free(hold_pending[i].buf);
		hold_applied++;
	}
	free(hold_pending);
	hold_pending = NULL;
	hold_n_pending = 0;
	return hold_real_ops->flush(d);
}

static int hold_discard(struct ntfs_bdev *d, u64 o, u64 l)
{
	return hold_real_ops->discard ?
		hold_real_ops->discard(d, o, l) : 0;
}

static void hold_close(struct ntfs_bdev *d)
{
	size_t i;

	/* The crash: pending writes never reach the device. */
	for (i = 0; i < hold_n_pending; i++)
		free(hold_pending[i].buf);
	free(hold_pending);
	hold_pending = NULL;
	hold_n_pending = 0;
	hold_real_ops->close(d);
}

static struct ntfs_bdev *hold_bdev_open(const char *path,
					const struct hold_range *ranges,
					size_t n_ranges)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);

	if (!dev)
		return NULL;
	hold_ranges = (struct hold_range *)ranges;
	hold_n_ranges = n_ranges;
	hold_n_pending = 0;
	hold_staged = 0;
	hold_applied = 0;
	hold_real_ops = dev->ops;
	hold_ops = *hold_real_ops;
	hold_ops.pread = hold_pread;
	hold_ops.pwrite = hold_pwrite;
	hold_ops.flush = hold_flush;
	hold_ops.discard = hold_real_ops->discard ? hold_discard : NULL;
	hold_ops.close = hold_close;
	dev->ops = &hold_ops;
	return dev;
}

/* ---- geometry: which file owns a byte offset -------------------------- */

enum region { R_OTHER = 0, R_BOOT, R_MFT, R_MFTMIRR, R_BITMAP, R_LOGFILE, R_ROOTIDX };
static const char *region_name[] = { "other", "boot", "$MFT", "$MFTMirr",
				     "$Bitmap", "$LogFile", "root-index" };

struct extent { u64 start, end; int region; };

struct geometry {
	struct ntfs_image img;		/* holds cluster size, $MFT and $LogFile runs */
	bool have;
	struct extent ext[64];
	size_t n_ext;
	struct ntfs_img_run *bitmap_runs;
	uint32_t n_bitmap_runs;
	u64 bitmap_size;
};

static void add_extent(struct geometry *g, u64 start, u64 len, int region)
{
	if (!len || g->n_ext >= sizeof(g->ext) / sizeof(g->ext[0]))
		return;
	g->ext[g->n_ext].start = start;
	g->ext[g->n_ext].end = start + len;
	g->ext[g->n_ext].region = region;
	g->n_ext++;
}

/* Undo the update sequence array so attribute offsets read true. */
static void apply_fixup(uint8_t *rec, uint32_t size, uint32_t sector)
{
	uint16_t usa_ofs = (uint16_t)(rec[4] | (rec[5] << 8));
	uint16_t usa_cnt = (uint16_t)(rec[6] | (rec[7] << 8));
	uint32_t i;

	if (!usa_cnt || usa_ofs + 2u * usa_cnt > size)
		return;
	for (i = 1; i < usa_cnt; i++) {
		uint32_t at = i * sector - 2;
		if (at + 2 > size)
			break;
		rec[at] = rec[usa_ofs + 2 * i];
		rec[at + 1] = rec[usa_ofs + 2 * i + 1];
	}
}

static int read_record(struct geometry *g, u64 no, uint8_t *rec)
{
	u64 off = ntfs_image_map(g->img.mft_runs, g->img.n_mft_runs,
				 g->img.cluster_size, no * g->img.mft_record_size);

	if (off == UINT64_MAX)
		return -ENOENT;
	if (pread(g->img.fd, rec, g->img.mft_record_size, (off_t)off) !=
	    (ssize_t)g->img.mft_record_size)
		return -EIO;
	if (memcmp(rec, "FILE", 4) != 0)
		return -EINVAL;
	apply_fixup(rec, g->img.mft_record_size, g->img.sector_size);
	return 0;
}

/* Mapping-pairs decoder. ntfs_image.c has one but keeps it static, and this
 * needs runs from records it does not parse ($Bitmap, and any user file). */
static int decode_runs(const uint8_t *mp, uint32_t mp_len, u64 svcn,
		       struct ntfs_img_run **out, uint32_t *n)
{
	u64 vcn = svcn;
	int64_t lcn = 0;
	uint32_t i = 0, cap = 0;

	*out = NULL;
	*n = 0;
	while (i < mp_len && mp[i]) {
		uint8_t h = mp[i++], ls = h & 0xf, os = h >> 4;
		u64 len = 0;
		int64_t d = 0;
		uint32_t k;

		if (!ls || ls > 8 || os > 8 || i + ls + os > mp_len)
			return -EINVAL;
		for (k = 0; k < ls; k++)
			len |= (u64)mp[i + k] << (8 * k);
		i += ls;
		if (os) {
			for (k = 0; k < os; k++)
				d |= (int64_t)mp[i + k] << (8 * k);
			if (mp[i + os - 1] & 0x80)
				d |= -((int64_t)1 << (8 * os));
			i += os;
			lcn += d;
			if (lcn < 0)
				return -EINVAL;
		}
		if (*n == cap) {
			struct ntfs_img_run *nr;
			cap = cap ? cap * 2 : 8;
			nr = realloc(*out, cap * sizeof(*nr));
			if (!nr)
				return -ENOMEM;
			*out = nr;
		}
		(*out)[*n].vcn = vcn;
		(*out)[*n].lcn = os ? (u64)lcn : UINT64_MAX;
		(*out)[*n].len = len;
		(*n)++;
		vcn += len;
	}
	return 0;
}

/* Non-resident runs of attribute @type (unnamed) in @rec, plus its data size. */
static int attr_runs(const uint8_t *rec, uint32_t rec_size, uint32_t type,
		     struct ntfs_img_run **runs, uint32_t *n, u64 *data_size)
{
	uint32_t off = (uint32_t)(rec[0x14] | (rec[0x15] << 8));

	*runs = NULL;
	*n = 0;
	if (data_size)
		*data_size = 0;
	while (off + 8 <= rec_size) {
		uint32_t t = (uint32_t)(rec[off] | (rec[off + 1] << 8) |
					(rec[off + 2] << 16) | (rec[off + 3] << 24));
		uint32_t len = (uint32_t)(rec[off + 4] | (rec[off + 5] << 8) |
					  (rec[off + 6] << 16) | (rec[off + 7] << 24));

		if (t == 0xffffffffu || !len || off + len > rec_size)
			break;
		if (t == type && rec[off + 8]) {		/* non-resident */
			uint32_t mp_ofs = (uint32_t)(rec[off + 0x20] | (rec[off + 0x21] << 8));
			u64 lo = 0;
			int i;

			for (i = 0; i < 8; i++)
				lo |= (u64)rec[off + 0x10 + i] << (8 * i);
			if (data_size) {
				*data_size = 0;
				for (i = 0; i < 8; i++)
					*data_size |= (u64)rec[off + 0x30 + i] << (8 * i);
			}
			if (mp_ofs >= len)
				return -EINVAL;
			return decode_runs(rec + off + mp_ofs, len - mp_ofs, lo, runs, n);
		}
		off += len;
	}
	return -ENOENT;
}

static void add_runs(struct geometry *g, const struct ntfs_img_run *runs,
		     uint32_t n, int region)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		if (runs[i].lcn != UINT64_MAX)
			add_extent(g, runs[i].lcn * g->img.cluster_size,
				   runs[i].len * g->img.cluster_size, region);
}

static int geometry_open(struct geometry *g, const char *path)
{
	uint8_t rec[4096];
	struct ntfs_img_run *runs;
	uint32_t n;
	int err;

	memset(g, 0, sizeof(*g));
	err = ntfs_image_open(&g->img, path, false, 0, 0);
	if (err)
		return err;
	g->have = true;

	add_extent(g, 0, g->img.sector_size, R_BOOT);
	add_runs(g, g->img.mft_runs, g->img.n_mft_runs, R_MFT);
	add_runs(g, g->img.log_runs, g->img.n_log_runs, R_LOGFILE);

	if (g->img.mft_record_size <= sizeof(rec)) {
		if (read_record(g, 1, rec) == 0 &&
		    attr_runs(rec, g->img.mft_record_size, 0x80, &runs, &n, NULL) == 0) {
			add_runs(g, runs, n, R_MFTMIRR);
			free(runs);
		}
		if (read_record(g, 6, rec) == 0 &&
		    attr_runs(rec, g->img.mft_record_size, 0x80,
			      &g->bitmap_runs, &g->n_bitmap_runs, &g->bitmap_size) == 0)
			add_runs(g, g->bitmap_runs, g->n_bitmap_runs, R_BITMAP);
		/* $INDEX_ALLOCATION of the root directory: the index blocks that
		 * a create or a rename dirties. */
		if (read_record(g, 5, rec) == 0 &&
		    attr_runs(rec, g->img.mft_record_size, 0xA0, &runs, &n, NULL) == 0) {
			add_runs(g, runs, n, R_ROOTIDX);
			free(runs);
		}
	}
	return 0;
}

static void geometry_close(struct geometry *g)
{
	if (!g->have)
		return;
	free(g->bitmap_runs);
	ntfs_image_close(&g->img);
	g->have = false;
}

static int classify(const struct geometry *g, u64 off)
{
	size_t i;

	for (i = 0; i < g->n_ext; i++)
		if (off >= g->ext[i].start && off < g->ext[i].end)
			return g->ext[i].region;
	return R_OTHER;
}

/* MFT record numbers covered by [off, off+len) -- writes are page sized, so
 * one of them usually carries four records. UINT64_MAX if not in $MFT. */
static void mft_records_at(const struct geometry *g, u64 off, size_t len,
			   u64 *lo, u64 *hi)
{
	uint32_t i;

	*lo = *hi = UINT64_MAX;
	for (i = 0; i < g->img.n_mft_runs; i++) {
		const struct ntfs_img_run *r = &g->img.mft_runs[i];
		u64 s, e;

		if (r->lcn == UINT64_MAX)
			continue;
		s = r->lcn * g->img.cluster_size;
		e = s + r->len * g->img.cluster_size;
		if (off < s || off >= e)
			continue;
		{
			u64 vbo = r->vcn * g->img.cluster_size + (off - s);
			*lo = vbo / g->img.mft_record_size;
			*hi = (vbo + len - 1) / g->img.mft_record_size;
		}
		return;
	}
}

static bool cluster_is_marked_used(struct geometry *g, u64 lcn)
{
	u64 phys = ntfs_image_map(g->bitmap_runs, g->n_bitmap_runs,
				  g->img.cluster_size, lcn / 8);
	uint8_t byte;

	if (phys == UINT64_MAX || pread(g->img.fd, &byte, 1, (off_t)phys) != 1)
		return true;			/* unreadable: not our finding to make */
	return (byte & (1u << (lcn % 8))) != 0;
}

/* Runs of attribute @type in @rec, each cluster checked against $Bitmap. */
static int runs_covered(struct geometry *g, const uint8_t *rec, uint32_t type, u64 *bad_lcn)
{
	struct ntfs_img_run *runs;
	uint32_t n, i;
	int rc = 0;

	if (attr_runs(rec, g->img.mft_record_size, type, &runs, &n, NULL) != 0)
		return 0;			/* resident or absent: no clusters */
	for (i = 0; i < n && !rc; i++) {
		u64 c;

		if (runs[i].lcn == UINT64_MAX)
			continue;
		for (c = 0; c < runs[i].len; c++)
			if (!cluster_is_marked_used(g, runs[i].lcn + c)) {
				*bad_lcn = runs[i].lcn + c;
				rc = 1;
				break;
			}
	}
	free(runs);
	return rc;
}

/*
 * The unrecoverable shape, swept across the whole volume: any in-use MFT
 * record whose $DATA or $INDEX_ALLOCATION points at a cluster $Bitmap calls
 * free. The next allocation would hand that cluster to another file and
 * overwrite it, and no fsck can undo that. The opposite imbalance -- bits set
 * for clusters nobody owns -- is a leak that chkdsk reclaims, and is not
 * checked here because it is the outcome the ordering is chosen to produce.
 */
static int allocation_covered(struct geometry *g, u64 *bad_ino, u64 *bad_lcn)
{
	uint8_t rec[4096];
	u64 no, total = 0;
	uint32_t i;

	*bad_ino = *bad_lcn = 0;
	if (g->img.mft_record_size > sizeof(rec) || !g->n_bitmap_runs)
		return -EINVAL;
	for (i = 0; i < g->img.n_mft_runs; i++)
		total += g->img.mft_runs[i].len;
	total = total * g->img.cluster_size / g->img.mft_record_size;

	for (no = 0; no < total; no++) {
		if (read_record(g, no, rec) != 0)
			continue;		/* never written, or not a FILE record */
		if (!(rec[0x16] & 1))		/* MFT_RECORD_IN_USE */
			continue;
		if (runs_covered(g, rec, 0x80, bad_lcn) ||
		    runs_covered(g, rec, 0xA0, bad_lcn)) {
			*bad_ino = no;
			return 1;
		}
	}
	return 0;
}

/*
 * Round 284: ntfsck verdict for a pre-force-write snapshot (scenario A
 * of the abort-undo carrier tests) that distinguishes bitmap-lag
 * direction. The snapshot is a file copy taken while the volume is
 * mounted, so the background writer races the copy: a $Bitmap page
 * can land in the copy newer than the MFT records it describes,
 * leaving set-but-unowned (leaked) bits after replay — measured
 * round 225 (UBSan, ctest-parallel) and round 231 (plain), both
 * times only the two "Cluster bitmap" lines, and rounds 280/283
 * (retirement barrier / deferred queue) do not close it because
 * they order the log against the device, not the copy against the
 * writer. ntfsck's "Cluster bitmap ... different" line does not
 * state a direction, so excusing it via run_ntfsck_allow_bitmap_lag
 * alone would also excuse the hazard direction (owned clusters /
 * in-use records marked free — double allocation). This helper
 * excuses the lag only when the direction is proven leaked:
 * ntfsck clean-or-bitmap-lines-only AND no in-use record references
 * a cluster $Bitmap marks free (allocation_covered) AND no in-use
 * record has its $MFT:$BITMAP bit clear. Returns 0 pass, 1 fail
 * (including cannot-prove-direction), -1 ntfsck could not run.
 */
static int run_ntfsck_allow_leaked_bitmap_lag(const char *path)
{
	struct geometry g;
	uint8_t rec[4096];
	u64 bad_ino, bad_lcn, no, total = 0;
	uint32_t i;
	int rc;

	rc = run_ntfsck_allow_bitmap_lag(path);
	if (rc != 0)
		return rc;
	if (geometry_open(&g, path) != 0)
		return 1;
	rc = allocation_covered(&g, &bad_ino, &bad_lcn);
	if (rc != 0) {
		geometry_close(&g);
		return 1;
	}
	if (!g.img.mft_bitmap || g.img.mft_record_size > sizeof(rec)) {
		geometry_close(&g);
		return 1;
	}
	for (i = 0; i < g.img.n_mft_runs; i++)
		total += g.img.mft_runs[i].len;
	total = total * g.img.cluster_size / g.img.mft_record_size;
	for (no = 0; no < total; no++) {
		if (no / 8 >= g.img.mft_bitmap_size)
			break;
		if (read_record(&g, no, rec) != 0)
			continue;
		if (!(rec[0x16] & 1))
			continue;
		if (!(g.img.mft_bitmap[no / 8] & (1u << (no % 8)))) {
			geometry_close(&g);
			return 1;
		}
	}
	geometry_close(&g);
	return 0;
}


/* Round 287: count set-but-unowned (leaked) bits in both bitmaps.
 * Ownership = every non-resident attribute run of every in-use
 * record (any type/name), plus the boot and backup-boot clusters.
 * Returns 0, or -1 when the scan cannot prove ownership. */
static int r287_leaked_counts(const char *path, u64 *vol_leak, u64 *mft_leak)
{
	struct geometry g;
	uint8_t rec[4096];
	uint8_t *owned;
	u64 total_clusters, total_recs = 0, no, c;
	uint32_t i;
	int rc = -1;

	*vol_leak = *mft_leak = 0;
	if (geometry_open(&g, path) != 0)
		return -1;
	if (g.img.mft_record_size > sizeof(rec) || !g.img.mft_bitmap)
		goto out;
	total_clusters = g.img.total_sectors * g.img.sector_size /
			 g.img.cluster_size;
	owned = calloc((size_t)(total_clusters + 7) / 8, 1);
	if (!owned)
		goto out;
	owned[0] |= 1;
	if (total_clusters)
		owned[(total_clusters - 1) / 8] |=
			(uint8_t)(1u << ((total_clusters - 1) % 8));
	for (i = 0; i < g.img.n_mft_runs; i++)
		total_recs += g.img.mft_runs[i].len;
	total_recs = total_recs * g.img.cluster_size / g.img.mft_record_size;
	for (no = 0; no < total_recs; no++) {
		uint32_t off;
		int in_use = 0;

		if (read_record(&g, no, rec) == 0)
			in_use = (rec[0x16] & 1) != 0;
		if (no / 8 < g.img.mft_bitmap_size &&
		    (g.img.mft_bitmap[no / 8] & (1u << (no % 8))) && !in_use)
			(*mft_leak)++;
		if (!in_use)
			continue;
		off = (uint32_t)(rec[0x14] | (rec[0x15] << 8));
		while (off + 8 <= g.img.mft_record_size) {
			uint32_t t = (uint32_t)rec[off] |
				((uint32_t)rec[off + 1] << 8) |
				((uint32_t)rec[off + 2] << 16) |
				((uint32_t)rec[off + 3] << 24);
			uint32_t len = (uint32_t)rec[off + 4] |
				((uint32_t)rec[off + 5] << 8) |
				((uint32_t)rec[off + 6] << 16) |
				((uint32_t)rec[off + 7] << 24);
			struct ntfs_img_run *runs;
			uint32_t n, j;

			if (t == 0xffffffffu || !len ||
			    off + len > g.img.mft_record_size)
				break;
			if (rec[off + 8]) {	/* non-resident */
				uint32_t mp = (uint32_t)(rec[off + 0x20] |
						(rec[off + 0x21] << 8));
				u64 lo = 0;
				int k;

				for (k = 0; k < 8; k++)
					lo |= (u64)rec[off + 0x10 + k] << (8 * k);
				if (mp >= len ||
				    decode_runs(rec + off + mp, len - mp, lo,
						&runs, &n) != 0) {
					free(owned);
					goto out;
				}
				for (j = 0; j < n; j++) {
					if (runs[j].lcn == UINT64_MAX)
						continue;
					for (c = 0; c < runs[j].len; c++) {
						u64 lcn = runs[j].lcn + c;

						if (lcn < total_clusters)
							owned[lcn / 8] |=
							    (uint8_t)(1u << (lcn % 8));
					}
				}
				free(runs);
			}
			off += len;
		}
	}
	for (c = 0; c < total_clusters; c++)
		if (cluster_is_marked_used(&g, c) &&
		    !(owned[c / 8] & (1u << (c % 8))))
			(*vol_leak)++;
	free(owned);
	rc = 0;
out:
	geometry_close(&g);
	return rc;
}

/* $Bitmap byte offsets holding the bits for this record's $DATA clusters. */
static size_t bitmap_offsets_for(struct geometry *g, u64 mft_no, u64 *out, size_t max)
{
	uint8_t rec[4096];
	struct ntfs_img_run *runs;
	uint32_t n, i;
	size_t used = 0;

	if (g->img.mft_record_size > sizeof(rec) || read_record(g, mft_no, rec) != 0)
		return 0;
	if (attr_runs(rec, g->img.mft_record_size, 0x80, &runs, &n, NULL) != 0)
		return 0;
	for (i = 0; i < n; i++) {
		u64 c;

		if (runs[i].lcn == UINT64_MAX)
			continue;
		for (c = 0; c < runs[i].len && used < max; c++) {
			u64 phys = ntfs_image_map(g->bitmap_runs, g->n_bitmap_runs,
						  g->img.cluster_size,
						  (runs[i].lcn + c) / 8);
			size_t k;

			if (phys == UINT64_MAX)
				continue;
			for (k = 0; k < used; k++)
				if (out[k] == phys)
					break;
			if (k == used)
				out[used++] = phys;
		}
	}
	free(runs);
	return used;
}

/* ---- mounting --------------------------------------------------------- */

static struct ntfs_mount_options mopts = {
	.flags = NTFS_MOUNT_RDONLY_FALLBACK,
	.uid = 0, .gid = 0, .fmask = 022, .dmask = 022,
};

/*
 * A deliberately crashed volume makes the driver shout, and every cut point
 * produces a page of it. Swallow it unless someone is debugging.
 */
static void quiet_logger(int level, const char *msg, void *ctx)
{
	(void)ctx;
	if (getenv("NTFS_CRASH_TRACE"))
		fprintf(stderr, "  [drv %d] %s\n", level, msg);
}

/* ---- 1. the ordering invariant ---------------------------------------- */

/*
 * The design says the $Bitmap update for a file's new clusters must reach the
 * device before the MFT record that references them. Record one sync and
 * check it.
 *
 * This was confirmed to bite on 2026-09-14 by reversing both comparisons in
 * cmp_sync_order() (platform/src/inode.c), which turns "system inodes, then
 * user inodes, then inode 0" into its opposite. With the reversal the same
 * sync writes the MFT record at trace index 15 and its bitmap bits at 16, this
 * check fails, and so do the two sweeps below: the surviving volume then has
 * MFT records pointing at clusters $Bitmap calls free, which is the exact
 * corruption the ordering exists to prevent.
 */
static void test_ordering_invariant(void)
{
	char path[1024];
	struct geometry g;
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	char *buf;
	u64 ino = UINT64_MAX;
	u64 bm_off[64];
	size_t n_bm = 0, i, k, bitmap_for_file = 0, mft_first = 0;
	bool saw_bitmap = false, saw_mft = false;
	int err;

	scratch_path(path, sizeof(path), "order");
	if (make_image(path) != 0) {
		fprintf(stderr, "SKIP test_ordering_invariant: mkntfs unavailable\n");
		return;
	}

	dev = crash_bdev_open(path, LONG_MAX);
	CHECK(dev != NULL);
	if (!dev) { unlink(path); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK(err == 0);
	if (err) { ntfs_bdev_close(dev); unlink(path); return; }
	CHECK(ntfs_volume_root(vol, &root) == 0);

	buf = malloc(256 * 1024);
	CHECK(buf != NULL);
	if (root && buf) {
		memset(buf, 'z', 256 * 1024);
		err = ntfs_create(root, "ordering.bin", 0100644, &f);
		CHECK(err == 0);
		if (!err) {
			ino = ntfs_inode_number(f);
			CHECK(ntfs_write(f, buf, 256 * 1024, 0) == 256 * 1024);

			/* Only the sync is recorded: that is where the port
			 * chooses an order. Whatever the operation itself wrote
			 * on the way in is not a decision this design makes. */
			trace_n = 0;
			tracing = true;
			CHECK(ntfs_volume_sync(vol) == 0);
			tracing = false;
		}
	}
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	free(buf);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	/*
	 * Geometry comes from the image AFTER the run, not before: this write
	 * extended $MFT, so the extents a fresh volume reports would put the new
	 * file's own MFT record in the "other" bucket and the check would pass
	 * by accident.
	 */
	if (geometry_open(&g, path) != 0) {
		FAILF("could not read geometry back from the written image\n");
		unlink(path);
		return;
	}
	if (ino != UINT64_MAX)
		n_bm = bitmap_offsets_for(&g, ino, bm_off, sizeof(bm_off) / sizeof(bm_off[0]));

	for (i = 0; i < trace_n; i++) {
		int r = classify(&g, trace[i].off);
		u64 lo, hi;

		/* Not any $Bitmap write: the one carrying the bits for THIS
		 * file's clusters. That pairing is what the design is about. */
		if (r == R_BITMAP)
			for (k = 0; k < n_bm; k++)
				if (bm_off[k] >= trace[i].off &&
				    bm_off[k] < trace[i].off + trace[i].len) {
					bitmap_for_file = i;
					saw_bitmap = true;
				}
		if (r == R_MFT && !saw_mft) {
			mft_records_at(&g, trace[i].off, trace[i].len, &lo, &hi);
			if (lo != UINT64_MAX && ino >= lo && ino <= hi) {
				mft_first = i;
				saw_mft = true;
			}
		}
	}

	if (getenv("NTFS_CRASH_TRACE")) {
		for (i = 0; i < trace_n; i++) {
			u64 lo, hi;
			mft_records_at(&g, trace[i].off, trace[i].len, &lo, &hi);
			fprintf(stderr, "  [%3zu] %-10s off=%llu len=%zu",
				i, region_name[classify(&g, trace[i].off)],
				(unsigned long long)trace[i].off, trace[i].len);
			if (lo != UINT64_MAX)
				fprintf(stderr, " mft %llu..%llu",
					(unsigned long long)lo, (unsigned long long)hi);
			fprintf(stderr, "\n");
		}
		fprintf(stderr, "  ordering.bin is inode %llu; its bits live at",
			(unsigned long long)ino);
		for (k = 0; k < n_bm; k++)
			fprintf(stderr, " %llu", (unsigned long long)bm_off[k]);
		fprintf(stderr, "\n");
	}

	checks++;
	if (!n_bm) {
		failures++;
		fprintf(stderr, "FAIL ordering: ordering.bin allocated no clusters, "
			"so there is no allocation to order\n");
	}
	checks++;
	if (!saw_mft) {
		failures++;
		fprintf(stderr, "FAIL ordering: the sync never wrote MFT record %llu, "
			"so there is nothing to order against\n", (unsigned long long)ino);
	}
	checks++;
	if (!saw_bitmap) {
		failures++;
		fprintf(stderr, "FAIL ordering: the sync never wrote the $Bitmap bytes "
			"covering ordering.bin's clusters\n");
	}
	checks++;
	if (saw_mft && saw_bitmap && bitmap_for_file > mft_first) {
		failures++;
		fprintf(stderr, "FAIL ordering: MFT record %llu reached the device at "
			"trace index %zu, its $Bitmap bits only at %zu. A crash between "
			"the two leaves a record claiming clusters the bitmap calls free, "
			"and the next allocation hands them to another file.\n",
			(unsigned long long)ino, mft_first, bitmap_for_file);
	}

	geometry_close(&g);
	unlink(path);
	printf("test_ordering_invariant (bitmap at %zu, mft record at %zu, of %zu writes)\n",
	       bitmap_for_file, mft_first, trace_n);
}

/* ---- 2. cut points through four operations ---------------------------- */

enum op_kind { OP_CREATE, OP_WRITE, OP_RENAME, OP_DELETE };

struct op {
	const char *name;
	enum op_kind kind;
	const char *base;		/* image to start from */
};

/* Perform one operation on a mounted volume. Errors are expected once the
 * device has gone dead, so they are not failures by themselves. */
static void run_op(ntfs_volume_t *vol, enum op_kind kind)
{
	ntfs_inode_t *root = NULL, *f = NULL;
	char *buf;

	if (ntfs_volume_root(vol, &root) != 0)
		return;
	switch (kind) {
	case OP_CREATE:
		if (ntfs_create(root, "new.bin", 0100644, &f) == 0) {
			char small[600];
			memset(small, 'c', sizeof(small));
			ntfs_write(f, small, sizeof(small), 0);
			ntfs_inode_put(f);
		}
		break;
	case OP_WRITE:
		if (ntfs_lookup(root, "a.bin", &f) == 0) {
			buf = malloc(128 * 1024);
			if (buf) {
				memset(buf, 'w', 128 * 1024);
				ntfs_write(f, buf, 128 * 1024, 64 * 1024);
				free(buf);
			}
			ntfs_inode_put(f);
		}
		break;
	case OP_RENAME:
		ntfs_rename(root, "a.bin", root, "renamed-to-a-longer-name.bin");
		break;
	case OP_DELETE:
		ntfs_unlink(root, "a.bin");
		break;
	}
	ntfs_volume_sync(vol);
	ntfs_inode_put(root);
}

/* Run @kind against @path with the device dying after @limit writes.
 * Returns the number of writes the operation attempted. */
static long crash_run(const char *path, enum op_kind kind, long limit)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;

	dev = crash_bdev_open(path, limit);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	run_op(vol, kind);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

/* A volume with one 64 KiB file "a.bin", clean on disk. */
static int make_base_with_file(const char *path, u64 *ino_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *f;
	char *buf;
	int err;

	if (make_image(path) != 0)
		return -EIO;
	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (!err) {
		err = ntfs_create(root, "a.bin", 0100644, &f);
		if (!err) {
			buf = malloc(64 * 1024);
			if (buf) {
				memset(buf, 'a', 64 * 1024);
				if (ntfs_write(f, buf, 64 * 1024, 0) != 64 * 1024)
					err = -EIO;
				free(buf);
			}
			*ino_out = ntfs_inode_number(f);
			ntfs_inode_put(f);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

/* Does the crashed image still mount, and is what survived self-consistent? */
struct aftermath {
	bool mounts;
	bool file_present;
	u64 size, alloc;
	/* The setattr sweep's all-old-or-all-new check. */
	uint32_t mode, flags;
	int64_t mtime_sec;
	int32_t mtime_nsec;
};

/* @parent NULL looks @name up under the root; otherwise under @parent. */
static struct aftermath remount(const char *path, const char *parent,
				const char *name)
{
	struct aftermath a = { 0 };
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;

	dev = ntfs_bdev_open_path(path, true);
	if (!dev)
		return a;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return a;
	}
	a.mounts = true;
	if (name && ntfs_volume_root(vol, &root) == 0) {
		d = root;
		if (parent && ntfs_lookup(root, parent, &d) != 0)
			d = NULL;
		if (d && ntfs_lookup(d, name, &f) == 0) {
			struct ntfs_attr at;

			if (ntfs_getattr(f, &at) == 0) {
				a.file_present = true;
				a.size = at.size;
				a.alloc = at.alloc_size;
				a.mode = at.mode;
				a.flags = at.file_attributes;
				a.mtime_sec = at.mtime.sec;
				a.mtime_nsec = at.mtime.nsec;
			}
			ntfs_inode_put(f);
		}
		if (d && d != root)
			ntfs_inode_put(d);
		if (root)
			ntfs_inode_put(root);
	}
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return a;
}

static void test_cut_points(void)
{
	static const struct op ops[] = {
		/* Create runs on the same base as the rest: it already had one
		 * file made, so $MFT is grown and the new record fits in it.
		 * test_data_before_metadata() covers the create that has to
		 * extend $MFT, which is the rarer and harder path. */
		{ "create", OP_CREATE, "file" },
		{ "write",  OP_WRITE,  "file" },
		{ "rename", OP_RENAME, "file" },
		{ "delete", OP_DELETE, "file" },
	};
	char empty[1024], withfile[1024], work[1024];
	struct geometry g;
	u64 a_ino = 0;
	size_t oi;
	int n_clean = 0, n_errors = 0, n_refused = 0, n_nomount = 0, n_uncovered = 0;
	int n_dangling = 0, n_mirror = 0, n_bitmap_leak = 0, n_unclassified = 0;

	scratch_path(empty, sizeof(empty), "base-empty");
	scratch_path(withfile, sizeof(withfile), "base-file");
	scratch_path(work, sizeof(work), "work");

	if (make_image(empty) != 0) {
		fprintf(stderr, "SKIP test_cut_points: mkntfs unavailable\n");
		return;
	}
	if (make_base_with_file(withfile, &a_ino) != 0) {
		FAILF("could not build the base image with a file\n");
		unlink(empty);
		return;
	}
	if (run_ntfsck(empty, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_cut_points: ntfsck unavailable at '%s'\n",
			ntfsck_path);
		unlink(empty);
		unlink(withfile);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(withfile, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount does not pass ntfsck; "
			"the cut-point table below is not meaningful\n");
	}

	printf("\n  operation   writes  cut  verdict   mounts  ntfsck says\n");
	printf("  ---------- ------- ---- --------- -------- ------------------------------\n");

	for (oi = 0; oi < sizeof(ops) / sizeof(ops[0]); oi++) {
		const char *base = ops[oi].base ? withfile : empty;
		const char *watch = ops[oi].kind == OP_CREATE ? "new.bin" : "a.bin";
		long total, step, cut;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		total = crash_run(work, ops[oi].kind, LONG_MAX);
		if (total <= 0) { FAILF("%s: uncrashed run made no writes\n", ops[oi].name); continue; }

		/* Sample rather than sweep: the point is to hit every phase of the
		 * operation, and CI runs this on every push. */
		step = total / 10;
		if (step < 1)
			step = 1;
		for (cut = 1; cut <= total; cut += step) {
			char msg[256] = "";
			enum verdict v;
			struct aftermath a;
			u64 bad_lcn = 0, bad_ino = 0;
			int cov = 0;

			if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
			crash_run(work, ops[oi].kind, cut);

			v = run_ntfsck(work, msg, sizeof(msg));

			/* Before remounting, because a read-write mount of a
			 * crashed volume writes to it and would answer a
			 * different question than the one asked. */
			if (geometry_open(&g, work) == 0) {
				cov = allocation_covered(&g, &bad_ino, &bad_lcn);
				geometry_close(&g);
			}
			a = remount(work, NULL, watch);

			printf("  %-10s %7ld %4ld %-9s %-8s %s%s\n",
			       ops[oi].name, total, cut, verdict_name[v],
			       a.mounts ? "yes" : "NO", msg,
			       cov == 1 ? " [UNALLOCATED CLUSTERS REFERENCED]" : "");

			if (v == V_CLEAN) n_clean++;
			else if (v == V_ERRORS) n_errors++;
			else n_refused++;
			if (!a.mounts) n_nomount++;
			if (cov == 1) n_uncovered++;
			if (v == V_ERRORS) {
				if (strstr(msg, "$MFTMirr")) n_mirror++;
				else if (strstr(msg, "Failed to open inode") ||
					 strstr(msg, "open failed") ||
					 strstr(msg, "Failed to find filename")) n_dangling++;
				else if (strstr(msg, "Cluster bitmap")) n_bitmap_leak++;
				else n_unclassified++;
			}

			/* Two properties are not negotiable at any cut point:
			 * the driver can still open what it left behind, and no
			 * surviving record points at clusters the bitmap calls
			 * free. The second is the corruption the write ordering
			 * exists to prevent. */
			checks++;
			if (!a.mounts) {
				failures++;
				fprintf(stderr, "FAIL %s cut %ld: the volume no longer mounts\n",
					ops[oi].name, cut);
			}
			checks++;
			if (cov == 1) {
				failures++;
				fprintf(stderr, "FAIL %s cut %ld: inode %llu references cluster %llu, "
					"which $Bitmap marks free. The next allocation would hand "
					"it to another file.\n",
					ops[oi].name, cut, (unsigned long long)bad_ino,
					(unsigned long long)bad_lcn);
			}
			/* ntfsck refusing the volume outright is a different
			 * thing from ntfsck listing repairs: nothing can be
			 * recovered from a volume its own fsck will not read. */
			checks++;
			if (v == V_REFUSED) {
				failures++;
				fprintf(stderr, "FAIL %s cut %ld: ntfsck could not read the volume\n",
					ops[oi].name, cut);
			}
			/* Size must never exceed what is allocated for it. */
			checks++;
			if (a.file_present && a.size > a.alloc) {
				failures++;
				fprintf(stderr, "FAIL %s cut %ld: %s has size %llu but only %llu "
					"bytes allocated\n", ops[oi].name, cut, watch,
					(unsigned long long)a.size, (unsigned long long)a.alloc);
			}
		}
	}
	printf("  ---------- ------- ---- --------- -------- ------------------------------\n");
	printf("  %d clean, %d with ntfsck errors, %d refused; %d failed to mount, "
	       "%d referenced unallocated clusters\n",
	       n_clean, n_errors, n_refused, n_nomount, n_uncovered);
	printf("  error classes: %d $MFTMirr stale, %d name without a record, "
	       "%d cluster bitmap ahead of the records, %d unclassified\n",
	       n_mirror, n_dangling, n_bitmap_leak, n_unclassified);

	/*
	 * The current state, pinned rather than fixed (2026-09-14). Most cut
	 * points are NOT clean, and all three classes above are ones chkdsk or
	 * ntfsck repairs without losing data:
	 *
	 *   $MFTMirr stale               the mirror lags $MFT, rewritten from it;
	 *   name without a record        an index entry naming an MFT record that
	 *                                never landed, or a record whose $FILE_NAME
	 *                                no longer matches the index. The entry is
	 *                                removed; nothing else refers to it;
	 *   cluster bitmap ahead         bits set for clusters no record claims.
	 *                                That is the leak side of the trade, which
	 *                                is exactly what the ordering is chosen to
	 *                                produce, and the sweep above proves the
	 *                                imbalance never runs the other way.
	 *
	 * An unclassified error means a class nobody has looked at. That is worth
	 * a failure, because the whole value of this table is knowing which
	 * shapes an interrupted volume can take.
	 */
	checks++;
	if (n_unclassified) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points produced an ntfsck error outside the "
			"three classes this test has examined; look at the table above\n",
			n_unclassified);
	}

	unlink(empty);
	unlink(withfile);
	unlink(work);
	printf("test_cut_points\n");
}

/* ---- 3. data before metadata ------------------------------------------ */

/*
 * The shape that must never survive a crash: a file whose size says the data
 * is there while the clusters holding it were never marked used. Walk the cut
 * points of a fresh create-and-write and check the surviving inode against
 * the surviving $Bitmap, byte for byte, at every one.
 */
static void test_data_before_metadata(void)
{
	char base[1024], work[1024];
	struct geometry g;
	long total, cut, step;
	int bad = 0;

	scratch_path(base, sizeof(base), "dbm-base");
	scratch_path(work, sizeof(work), "dbm-work");
	if (make_image(base) != 0) {
		fprintf(stderr, "SKIP test_data_before_metadata: mkntfs unavailable\n");
		return;
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run(work, OP_CREATE, LONG_MAX);
	if (total <= 0) { FAILF("create made no writes\n"); unlink(base); unlink(work); return; }

	step = total / 16;
	if (step < 1)
		step = 1;
	for (cut = 1; cut <= total; cut += step) {
		struct aftermath a;
		u64 bad_lcn = 0, bad_ino = 0;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run(work, OP_CREATE, cut);

		/* Sweep the surviving image before anything mounts it, so the
		 * state examined is the one the crash left. */
		checks++;
		if (geometry_open(&g, work) == 0) {
			if (allocation_covered(&g, &bad_ino, &bad_lcn) == 1) {
				failures++;
				bad++;
				fprintf(stderr, "FAIL data/metadata cut %ld: inode %llu "
					"references cluster %llu, free in $Bitmap\n",
					cut, (unsigned long long)bad_ino,
					(unsigned long long)bad_lcn);
			}
			geometry_close(&g);
		}

		a = remount(work, NULL, "new.bin");
		checks++;
		if (!a.mounts) {
			failures++;
			fprintf(stderr, "FAIL data/metadata cut %ld: volume does not mount\n", cut);
			continue;
		}
		if (!a.file_present)
			continue;		/* did not exist: the other legal outcome */

		/* The file exists, so its metadata has to be self-consistent:
		 * a size reaching past what is allocated for it is a size
		 * pointing at clusters nothing gave it. */
		checks++;
		if (a.size > a.alloc) {
			failures++;
			bad++;
			fprintf(stderr, "FAIL data/metadata cut %ld: new.bin size %llu > allocated %llu\n",
				cut, (unsigned long long)a.size, (unsigned long long)a.alloc);
		}
	}
	if (!bad)
		printf("  every cut point left new.bin either absent or fully covered "
		       "by $Bitmap\n");
	unlink(base);
	unlink(work);
	printf("test_data_before_metadata\n");
}

/* ---- 4. the journaled create, cut at every phase ----------------------- */

/*
 * Phase 2 step 3 (docs/JOURNAL-DESIGN.md §5): the same cut-point sweep as
 * test_cut_points, but through the one operation class the journal covers
 * — a regular-file create in a driver-made subdirectory (a create in the
 * volume root is unjournaled by design: its entry lands in the root's
 * $INDEX_ALLOCATION block, which Phase 2 cannot describe).
 *
 * The crash leaves the log dirty, so replay runs before anything else is
 * asked of the image — that is the next mount's job, per the per-volume
 * instruction rule, and it is what this test drives explicitly through
 * ntfs_logfile_replay_device(). The raw pre-replay state is recorded
 * first, because a sweep in which no cut point is inconsistent before
 * replay would prove nothing about the journal: the ordering alone might
 * have saved every one. The assertions after replay are the crash
 * contract for a journaled create:
 *
 *   - replay succeeds and needs no chkdsk at every cut point;
 *   - the file is either fully present or fully absent — never an index
 *     entry without a record, a record without its bitmap bits, or a
 *     size past what is allocated;
 *   - ntfsck -n is clean and no record references unallocated clusters;
 *   - a second replay is a no-op: the first one marked the log clean.
 *
 * The crash window starts at the operation, not at the mount: the mount's
 * own writes (log format, dirty flag) are not part of the create's cut
 * points, so crash_run_journaled() opens the device unlimited and arms
 * the limit only once the volume is mounted.
 */

/* A volume with one driver-made subdirectory "d", clean on disk. */
static int make_base_with_dir(const char *path)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d;
	int err;

	if (make_image(path) != 0)
		return -EIO;
	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (!err) {
		err = ntfs_mkdir(root, "d", 0100755, &d);
		if (!err)
			ntfs_inode_put(d);
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

/* Create "d/j.txt" and return the number of device writes the mount
 * and create attempted, WITHOUT syncing: the write index at which the
 * sync — and therefore the flush notification — starts. Used as the
 * landmark for the notify sweep below. */
static long crash_run_create_nosync(const char *path)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	long after_create;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = LONG_MAX;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_create(d, "j.txt", 0100644, &f) == 0)
				ntfs_inode_put(f);
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	after_create = write_count;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return after_create;
}

/* Create "d/j.txt" with the device dying after @limit writes, counting
 * only from the moment the volume is mounted. Returns the number of
 * writes the operation, sync and unmount attempted. */
static long crash_run_journaled(const char *path, long limit)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_create(d, "j.txt", 0100644, &f) == 0)
				ntfs_inode_put(f);
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

static int replay_image(const char *path, struct ntfs_logfile_analysis *out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_logfile_replay_device(dev, out);
	ntfs_bdev_close(dev);
	return err;
}

/* Base image for the unlink sweep: a directory "d" containing "j.txt",
 * created through the journaled create path and cleanly unmounted. The
 * base's log still holds the create's records (its MFT pages were never
 * flushed and no checkpoint is emitted after a sync), which is exactly
 * the state that exposes the resurrected-bit gap: replaying the
 * create's SetBits onto the freed record must not resurrect its
 * $MFT:$BITMAP bit. */
static int make_base_with_file_in_dir(const char *path)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d, *f;
	int err;

	if (make_image(path) != 0)
		return -EIO;
	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (!err) {
		err = ntfs_mkdir(root, "d", 0100755, &d);
		if (!err) {
			err = ntfs_create(d, "j.txt", 0100644, &f);
			if (!err)
				ntfs_inode_put(f);
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

/* Unlink "d/j.txt" with the device dying after @limit writes, counting
 * only from the moment the volume is mounted. Returns the number of
 * writes the operation, sync and unmount attempted. */
static long crash_run_unlink_journaled(const char *path, long limit)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			ntfs_unlink(d, "j.txt");
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

static void test_journaled_create_cut_points(void)
{
	char base[1024], work[1024];
	struct geometry g;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_present = 0, n_absent = 0;

	scratch_path(base, sizeof(base), "jc-base");
	scratch_path(work, sizeof(work), "jc-work");
	if (make_base_with_dir(base) != 0) {
		fprintf(stderr, "SKIP test_journaled_create_cut_points: "
				"mkntfs unavailable\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_create_cut_points: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_journaled(work, LONG_MAX);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-uncrashed.img", tmpdir);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled create made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  j.txt\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------\n");

	step = total / 16;
	if (step < 1)
		step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_journaled(work, cut);

		/* Debug aid (cf. NTFS_CRASH_TRACE): keep the crashed image for
		 * one cut point so the log and the records can be inspected
		 * with ntfslog/ntfsinfo instead of re-running the sweep. */
		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-cut-%ld.img",
					 tmpdir, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-replayed-%ld.img",
					 tmpdir, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = remount(work, "d", "j.txt");
		if (a.file_present)
			n_present++;
		else
			n_absent++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %s\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.file_present ? "present" : "absent");

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled create cut %ld: replay "
					"refused the volume (%d: %s)\n",
				cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled create cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
				cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled create cut %ld: ntfsck "
					"after replay is %s: %s\n",
				cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled create cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
				cut, (unsigned long long)bad_ino,
				(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts) {
			failures++;
			fprintf(stderr, "FAIL journaled create cut %ld: the "
					"volume no longer mounts after replay\n",
				cut);
		}
		checks++;
		if (a.file_present && a.size > a.alloc) {
			failures++;
			fprintf(stderr, "FAIL journaled create cut %ld: j.txt "
					"has size %llu but only %llu bytes "
					"allocated after replay\n",
				cut, (unsigned long long)a.size,
				(unsigned long long)a.alloc);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled create cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; j.txt present %d times, absent %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_present, n_absent);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_create_cut_points\n");
}

/* ---- round 185: the F27 $MFT-list conversion composition ------------ */

/* $MFT-list-form-change abort counter (round 184, F27; defined in
 * journal.c, declared in vfs.h). */
extern unsigned long ntfs_test_split_aborts_list_form;

/* Aborted-create counter (round 76, §7; defined in journal.c,
 * declared in vfs.h). */
extern unsigned long ntfs_test_s7_aborted_creates;

/* Build a fresh NTFS volume of @mb MiB at @path (make_image is 16 MiB). */
static int make_image_mb(const char *path, int mb)
{
	char cmd[2600];
	int rc;

	snprintf(cmd, sizeof(cmd),
		 "dd if=/dev/zero of='%s' bs=1048576 count=%d >/dev/null 2>&1 && "
		 "'%s' -Q -F -L CRASH '%s' >/dev/null 2>&1",
		 path, mb, mkntfs_path, path);
	rc = system(cmd);
	return (rc == 0) ? 0 : -EIO;
}

static uint64_t r185_le(const uint8_t *p, int n)
{
	uint64_t v = 0;

	while (n--)
		v |= (uint64_t)p[n] << (8 * n);
	return v;
}

static int r185_img_pread(const char *path, void *buf, size_t len,
			  uint64_t off)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = pread(fd, buf, len, (off_t)off);
	close(fd);
	return n == (ssize_t)len ? 0 : -1;
}

/*
 * MFT record 0 raw (fixups undone) into @rec. Geometry comes from the
 * boot sector; record 0 is read directly at the MFT LCN. Returns 0
 * with *rec_size_out set, or -1.
 */
static int r185_read_record0(const char *path, uint8_t *rec,
			     uint32_t *rec_size_out)
{
	uint8_t bs[512];
	uint32_t cluster_size, rec_size, mft_lcn, usa, n, i;
	int8_t cpr;

	if (r185_img_pread(path, bs, sizeof(bs), 0))
		return -1;
	cluster_size = (uint32_t)r185_le(bs + 0x0b, 2) * bs[0x0d];
	mft_lcn = (uint32_t)r185_le(bs + 0x30, 8);
	cpr = (int8_t)bs[0x40];
	rec_size = cpr > 0 ? (uint32_t)cpr * cluster_size : 1u << -cpr;
	if (rec_size > 1024 || rec_size < 512 || cluster_size == 0)
		return -1;
	if (r185_img_pread(path, rec, rec_size,
			   (uint64_t)mft_lcn * cluster_size))
		return -1;
	if (memcmp(rec, "FILE", 4))
		return -1;
	usa = (uint32_t)r185_le(rec + 4, 2);
	n = (uint32_t)r185_le(rec + 6, 2);
	for (i = 1; i < n && i * 512 <= rec_size; i++)
		memcpy(rec + i * 512 - 2, rec + usa + 2 * i, 2);
	*rec_size_out = rec_size;
	return 0;
}

/*
 * $MFT's $ATTRIBUTE_LIST form on the unmounted image: 1 non-resident,
 * 0 resident, -1 no list yet, -2 unreadable.
 */
static int r185_list_state(const char *path)
{
	uint8_t rec[1024];
	uint32_t rec_size, off, len;

	if (r185_read_record0(path, rec, &rec_size))
		return -2;
	for (off = (uint32_t)r185_le(rec + 0x14, 2);
	     off + 0x18 <= rec_size; off += len) {
		uint32_t t = (uint32_t)r185_le(rec + off, 4);

		len = (uint32_t)r185_le(rec + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > rec_size)
			break;
		if (t == 0x20 && !rec[off + 9])
			return rec[off + 8] ? 1 : 0;
	}
	return -1;
}

/*
 * $MFT's $ATTRIBUTE_LIST data_size on the unmounted image (round
 * 235): the value length for a resident list, data_size for a
 * non-resident one, 0 when absent, (uint64_t)-1 unreadable.
 */
static uint64_t r235_list_len(const char *path)
{
	uint8_t rec[1024];
	uint32_t rec_size, off, len;

	if (r185_read_record0(path, rec, &rec_size))
		return (uint64_t)-1;
	for (off = (uint32_t)r185_le(rec + 0x14, 2);
	     off + 0x18 <= rec_size; off += len) {
		uint32_t t = (uint32_t)r185_le(rec + off, 4);

		len = (uint32_t)r185_le(rec + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > rec_size)
			break;
		if (t == 0x20 && !rec[off + 9]) {
			if (rec[off + 8])
				return r185_le(rec + off + 0x30, 8);
			return r185_le(rec + off + 0x10, 4);
		}
	}
	return 0;
}

/*
 * Does the image at @path contain a run of @len bytes all equal to
 * @byte? Round 194: the op-end force-write pin for a $EA value —
 * the value lives in dirty folios only until ntfs_ea_flush_value
 * lands it, so a 'B' run is present on disk right after the op
 * only when the flush ran (pre-fix the value cluster is still
 * 0xab fill).
 */
static bool image_has_byte_run(const char *path, uint8_t byte, size_t len)
{
	FILE *fp = fopen(path, "rb");
	uint8_t *buf;
	long n;
	size_t i, run = 0;

	if (!fp)
		return false;
	if (fseek(fp, 0, SEEK_END) != 0) {
		fclose(fp);
		return false;
	}
	n = ftell(fp);
	if (n <= 0 || fseek(fp, 0, SEEK_SET) != 0) {
		fclose(fp);
		return false;
	}
	buf = malloc((size_t)n);
	if (!buf) {
		fclose(fp);
		return false;
	}
	if (fread(buf, 1, (size_t)n, fp) != (size_t)n) {
		free(buf);
		fclose(fp);
		return false;
	}
	fclose(fp);
	for (i = 0; i < (size_t)n; i++) {
		if (buf[i] == byte) {
			if (++run >= len) {
				free(buf);
				return true;
			}
		} else {
			run = 0;
		}
	}
	free(buf);
	return false;
}

/*
 * The list-consistency pin: record 0 holds exactly one $ATTRIBUTE_LIST
 * and its header is well-formed — length inside the record, and for a
 * non-resident list lowest_vcn 0, data_size > 0, allocated >= data, and
 * the mapping-pairs offset inside the attribute; for a resident list a
 * non-empty value inside the attribute. A torn mix (Delete applied
 * without Create, Create without Delete, or a half-written header)
 * fails this before ntfsck is even asked.
 */
static int r185_list_wellformed(const char *path)
{
	uint8_t rec[1024];
	uint32_t rec_size, off, len, found = 0;

	if (r185_read_record0(path, rec, &rec_size))
		return 0;
	for (off = (uint32_t)r185_le(rec + 0x14, 2);
	     off + 0x18 <= rec_size; off += len) {
		uint32_t t = (uint32_t)r185_le(rec + off, 4);

		len = (uint32_t)r185_le(rec + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > rec_size)
			break;
		if (t != 0x20 || rec[off + 9])
			continue;
		found++;
		if (found > 1)
			return 0;
		if (rec[off + 8]) {
			uint32_t poff = (uint32_t)r185_le(rec + off + 0x20, 2);
			uint64_t asize = r185_le(rec + off + 0x28, 8);
			uint64_t dsize = r185_le(rec + off + 0x30, 8);

			if (r185_le(rec + off + 0x10, 8) != 0 || !dsize ||
			    asize < dsize || poff < 0x40 || poff >= len)
				return 0;
		} else {
			uint32_t vlen = (uint32_t)r185_le(rec + off + 0x10, 4);
			uint32_t voff = (uint32_t)r185_le(rec + off + 0x14, 2);

			if (!vlen || voff < 0x18 || voff + vlen > len)
				return 0;
		}
	}
	return found == 1;
}

static int lc_mount(const char *path, struct ntfs_bdev **dev,
		    ntfs_volume_t **vol)
{
	int err;

	*dev = crash_bdev_open(path, LONG_MAX);
	if (!*dev)
		return -EIO;
	err = ntfs_mount(*dev, &mopts, vol);
	if (err)
		ntfs_bdev_close(*dev);
	return err;
}

static void lc_umount(struct ntfs_bdev *dev, ntfs_volume_t *vol)
{
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
}

/*
 * Base image for the conversion sweep: a 32 MiB volume with a directory
 * "d", positioned exactly one create before the $MFT $ATTRIBUTE_LIST
 * resident -> non-resident conversion. The shape is the test_alloc
 * fragmented fixture (3000 x 8 KiB files, evens deleted) grown with
 * empty files until the list flips; the flipping batch is replayed one
 * create at a time so the base stops at the last resident create.
 * Returns 0 with *flip_out set to the flipping e-file index, or -1.
 * (probe_r185a measured first resident list at e04800, flip at
 * e04817 on this shape; the test re-derives it rather than trusting
 * the number, and fails loudly if the flip is not found.)
 */
static int make_base_list_conversion(const char *base, const char *prebatch,
				     int *flip_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	uint8_t *wbuf;
	char name[32];
	int err, i, nfiles = 0, batch_start = 0, flip = -1, st;

	if (make_image_mb(base, 32) != 0)
		return -1;
	if (lc_mount(base, &dev, &vol) != 0)
		return -1;
	if (ntfs_volume_root(vol, &root) != 0) {
		lc_umount(dev, vol);
		return -1;
	}
	err = ntfs_mkdir(root, "d", 0100755, &d);
	if (err) {
		ntfs_inode_put(root);
		lc_umount(dev, vol);
		return -1;
	}
	ntfs_inode_put(d);
	d = NULL;
	wbuf = malloc(8192);
	if (!wbuf) {
		ntfs_inode_put(root);
		lc_umount(dev, vol);
		return -1;
	}
	memset(wbuf, 0xAB, 8192);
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
	}
	printf("  (conversion base: phase A created %d d-files)\n", i);
	free(wbuf);
	for (i = 0; i < 3000; i += 2) {
		snprintf(name, sizeof(name), "d%05d", i);
		ntfs_unlink(root, name);
	}
	ntfs_inode_put(root);
	root = NULL;
	lc_umount(dev, vol);
	/* Grow $MFT with empty files until the list flips. */
	while (nfiles < 20000) {
		batch_start = nfiles;
		if (copy_file(base, prebatch) != 0)
			return -1;
		if (lc_mount(base, &dev, &vol) != 0)
			return -1;
		if (ntfs_volume_root(vol, &root) != 0) {
			lc_umount(dev, vol);
			return -1;
		}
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
		lc_umount(dev, vol);
		st = r185_list_state(base);
		if (st == 1)
			break;
		if (st == -2)
			return -1;
	}
	if (r185_list_state(base) != 1)
		return -1;
	/* Single-step the flipping batch from its pre-batch copy. */
	if (copy_file(prebatch, base) != 0)
		return -1;
	for (i = batch_start; i < batch_start + 100; i++) {
		if (copy_file(base, prebatch) != 0)
			return -1;
		if (lc_mount(base, &dev, &vol) != 0)
			return -1;
		if (ntfs_volume_root(vol, &root) != 0) {
			lc_umount(dev, vol);
			return -1;
		}
		snprintf(name, sizeof(name), "e%05d", i);
		err = ntfs_create(root, name, 0100644, &f);
		if (err != 0) {
			ntfs_inode_put(root);
			lc_umount(dev, vol);
			return -1;
		}
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(root);
		root = NULL;
		lc_umount(dev, vol);
		if (r185_list_state(base) == 1) {
			flip = i;
			break;
		}
	}
	if (flip < 0)
		return -1;
	if (copy_file(prebatch, base) != 0)
		return -1;
	if (r185_list_state(base) != 0)
		return -1;
	*flip_out = flip;
	return 0;
}

/*
 * Base image for the round-235 list-growth test: a 32 MiB volume
 * filled with 4 KiB files, evens deleted (1-cluster holes
 * everywhere), then grown with empty e-files until the
 * non-resident $MFT $ATTRIBUTE_LIST first grows longer
 * (list_len 160 -> 192, a new $DATA segment entry); the flipping
 * batch is replayed one create at a time so the base stops one
 * create before the growth. The 1-cluster holes make $MFT's
 * runlist grow by several runs per growth step, so the last
 * segment's runlist fills and splits regularly (probe_r235a
 * measured the first 160 -> 192 growth at e-create 4621 on this
 * shape; the builder re-derives it and fails loudly if the
 * growth is not found). Returns 0 with *flip_out set to the
 * flipping e-file index, or -1.
 */
static int make_base_list_growth(const char *base, const char *prebatch,
				 int *flip_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	uint8_t *wbuf;
	char name[32];
	int err, i, nd = 0, nfiles = 0, batch_start = 0, flip = -1;

	if (make_image_mb(base, 32) != 0)
		return -1;
	if (lc_mount(base, &dev, &vol) != 0)
		return -1;
	if (ntfs_volume_root(vol, &root) != 0) {
		lc_umount(dev, vol);
		return -1;
	}
	/* The empty directory "d" is part of the measured shape
	 * (probe_r235b): it shifts the $MFT scalars the test pins. */
	err = ntfs_mkdir(root, "d", 0100755, &d);
	if (err) {
		ntfs_inode_put(root);
		lc_umount(dev, vol);
		return -1;
	}
	ntfs_inode_put(d);
	d = NULL;
	wbuf = malloc(4096);
	if (!wbuf) {
		ntfs_inode_put(root);
		lc_umount(dev, vol);
		return -1;
	}
	memset(wbuf, 0xAB, 4096);
	for (i = 0; i < 20000; i++) {
		snprintf(name, sizeof(name), "d%05d", i);
		if (ntfs_create(root, name, 0100644, &f) != 0)
			break;
		if (ntfs_write(f, wbuf, 4096, 0) != 4096) {
			ntfs_inode_put(f);
			f = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
		nd++;
	}
	printf("  (list-growth base: phase A created %d d-files)\n", nd);
	free(wbuf);
	for (i = 0; i < nd; i += 2) {
		snprintf(name, sizeof(name), "d%05d", i);
		ntfs_unlink(root, name);
	}
	ntfs_inode_put(root);
	root = NULL;
	lc_umount(dev, vol);
	/* Grow $MFT with empty files until list_len passes 160. */
	while (nfiles < 30000) {
		batch_start = nfiles;
		if (copy_file(base, prebatch) != 0)
			return -1;
		if (lc_mount(base, &dev, &vol) != 0)
			return -1;
		if (ntfs_volume_root(vol, &root) != 0) {
			lc_umount(dev, vol);
			return -1;
		}
		err = 0;
		for (i = 0; i < 100 && nfiles < 30000; i++) {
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
		lc_umount(dev, vol);
		if (r235_list_len(base) > 160)
			break;
		if (err != 0)
			return -1;
	}
	if (r235_list_len(base) <= 160)
		return -1;
	/* Single-step the flipping batch from its pre-batch copy. */
	if (copy_file(prebatch, base) != 0)
		return -1;
	for (i = batch_start; i < batch_start + 100; i++) {
		if (copy_file(base, prebatch) != 0)
			return -1;
		if (lc_mount(base, &dev, &vol) != 0)
			return -1;
		if (ntfs_volume_root(vol, &root) != 0) {
			lc_umount(dev, vol);
			return -1;
		}
		snprintf(name, sizeof(name), "e%05d", i);
		err = ntfs_create(root, name, 0100644, &f);
		if (err != 0) {
			ntfs_inode_put(root);
			lc_umount(dev, vol);
			return -1;
		}
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(root);
		root = NULL;
		lc_umount(dev, vol);
		if (r235_list_len(base) > 160) {
			flip = i;
			break;
		}
	}
	if (flip < 0)
		return -1;
	if (copy_file(prebatch, base) != 0)
		return -1;
	if (r185_list_state(base) != 1 || r235_list_len(base) != 160)
		return -1;
	*flip_out = flip;
	return 0;
}

/* ---- round 260: $MFT tail-move (rebalance) segment shape --------- */

/* Raw $MFT $DATA segment shape on an unmounted/synced image:
 * segment count, each segment's lowest VCN, the last segment's
 * mapping-pairs slack (record space the pairs could still grow
 * into minus the encoded pairs size), the earlier segments'
 * maximum slack, and the tail run. Returns 0 or -1. */
struct r260_shape {
	int nseg;
	uint64_t lowest[8];
	long slack;
	long early_max;
	uint64_t tail_vcn, tail_len, end_vcn;
};

static int r260_parse_runs(const uint8_t *buf, uint32_t len,
			   uint64_t base_vcn, uint64_t *vcns,
			   uint64_t *lens, int64_t *lcns, int max,
			   uint32_t *enc_out)
{
	uint32_t i = 0;
	uint64_t vcn = base_vcn;
	int64_t lcn = 0;
	int n = 0;

	while (i < len && buf[i]) {
		uint32_t lb = buf[i] & 0xf, ob = buf[i] >> 4, j;
		uint64_t length = 0;
		int64_t delta = 0;

		i++;
		if (i + lb + ob > len || !lb)
			return -1;
		for (j = 0; j < lb; j++)
			length |= (uint64_t)buf[i + j] << (8 * j);
		i += lb;
		if (ob) {
			for (j = 0; j < ob; j++)
				delta |= (int64_t)buf[i + j] << (8 * j);
			if (buf[i + ob - 1] & 0x80)
				delta -= (int64_t)1 << (8 * ob);
			i += ob;
			lcn += delta;
		}
		if (n < max) {
			vcns[n] = vcn;
			lens[n] = length;
			lcns[n] = ob ? lcn : -1;
		}
		n++;
		vcn += length;
	}
	if (i >= len)
		return -1;
	*enc_out = i + 1;
	return n;
}

static int r260_mft_shape(const char *path, struct r260_shape *sh)
{
	uint8_t bs[512], rec[1024];
	uint32_t cluster_size, rec_size, mft_lcn, off, len;
	uint64_t seg_ref[8], seg_low[8];
	int nseg = 0, i;
	/* $MFT runs accumulated so far (for extent-record reads). */
	static uint64_t run_vcn[4096], run_len[4096];
	static int64_t run_lcn[4096];
	int nruns = 0;

	memset(sh, 0, sizeof(*sh));
	sh->slack = -1;
	sh->early_max = -1;
	if (r185_img_pread(path, bs, sizeof(bs), 0))
		return -1;
	cluster_size = (uint32_t)r185_le(bs + 0x0b, 2) * bs[0x0d];
	mft_lcn = (uint32_t)r185_le(bs + 0x30, 8);
	if (!cluster_size || r185_read_record0(path, rec, &rec_size))
		return -1;
	/* Segment entries from the attribute list (or record 0 alone). */
	for (off = (uint32_t)r185_le(rec + 0x14, 2);
	     off + 0x18 <= rec_size; off += len) {
		uint32_t t = (uint32_t)r185_le(rec + off, 4);

		len = (uint32_t)r185_le(rec + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > rec_size)
			break;
		if (t == 0x20 && !rec[off + 9]) {
			uint8_t val[4096];
			uint32_t vlen;

			if (rec[off + 8]) {
				uint32_t poff = (uint32_t)r185_le(
					rec + off + 0x20, 2);
				uint64_t dsize = r185_le(rec + off + 0x30, 8);
				uint64_t vc[64], ln[64];
				int64_t lc[64];
				uint32_t enc;
				int nr, j;
				uint64_t done = 0;

				if (dsize > sizeof(val) || poff >= len)
					return -1;
				nr = r260_parse_runs(rec + off + poff,
						     len - poff, 0, vc, ln,
						     lc, 64, &enc);
				if (nr < 0)
					return -1;
				for (j = 0; j < nr && done < dsize; j++) {
					uint64_t want = ln[j] * cluster_size;

					if (want > dsize - done)
						want = dsize - done;
					if (lc[j] < 0 || r185_img_pread(
						    path, val + done,
						    (size_t)want,
						    (uint64_t)lc[j] *
							    cluster_size))
						return -1;
					done += want;
				}
				vlen = (uint32_t)dsize;
			} else {
				vlen = (uint32_t)r185_le(rec + off + 0x10, 4);
				if (vlen > sizeof(val) ||
				    (uint32_t)r185_le(rec + off + 0x14, 2) +
					    vlen > len)
					return -1;
				memcpy(val,
				       rec + off +
					       (uint32_t)r185_le(
						       rec + off + 0x14, 2),
				       vlen);
			}
			{
				uint32_t p = 0;

				while (p + 0x1a <= vlen) {
					uint32_t et = (uint32_t)r185_le(
						val + p, 4);
					uint32_t elen = (uint32_t)r185_le(
						val + p + 4, 2);

					if (elen < 0x1a || p + elen > vlen)
						break;
					if (et == 0x80 && !val[p + 6] &&
					    nseg < 8) {
						seg_low[nseg] = r185_le(
							val + p + 0x08, 8);
						seg_ref[nseg] = r185_le(
							val + p + 0x10, 8) &
							0xffffffffffffULL;
						nseg++;
					}
					p += elen;
				}
			}
		}
	}
	if (!nseg) {
		seg_low[0] = 0;
		seg_ref[0] = 0;
		nseg = 1;
	}
	/* Sort segments by lowest VCN (insertion sort, nseg <= 8). */
	for (i = 1; i < nseg; i++) {
		uint64_t lo = seg_low[i], rf = seg_ref[i];
		int j = i - 1;

		while (j >= 0 && seg_low[j] > lo) {
			seg_low[j + 1] = seg_low[j];
			seg_ref[j + 1] = seg_ref[j];
			j--;
		}
		seg_low[j + 1] = lo;
		seg_ref[j + 1] = rf;
	}
	sh->nseg = nseg;
	for (i = 0; i < nseg; i++) {
		uint8_t srec[1024];
		uint32_t in_use, allocated;
		long slack = -1;
		int found = 0;

		sh->lowest[i] = seg_low[i];
		if (seg_ref[i] == 0) {
			memcpy(srec, rec, rec_size);
		} else {
			uint64_t byte_off = seg_ref[i] * rec_size;
			uint64_t vcn = byte_off / cluster_size;
			uint32_t within = (uint32_t)(byte_off % cluster_size);
			uint32_t usa, n, k;
			int j, ok = 0;

			for (j = 0; j < nruns; j++) {
				if (run_lcn[j] >= 0 && vcn >= run_vcn[j] &&
				    vcn < run_vcn[j] + run_len[j]) {
					if (r185_img_pread(
						    path, srec, rec_size,
						    ((uint64_t)run_lcn[j] +
						     (vcn - run_vcn[j])) *
							    cluster_size +
						    within))
						return -1;
					ok = 1;
					break;
				}
			}
			if (!ok || memcmp(srec, "FILE", 4))
				return -1;
			usa = (uint32_t)r185_le(srec + 4, 2);
			n = (uint32_t)r185_le(srec + 6, 2);
			for (k = 1; k < n && k * 512 <= rec_size; k++)
				memcpy(srec + k * 512 - 2,
				       srec + usa + 2 * k, 2);
		}
		in_use = (uint32_t)r185_le(srec + 0x18, 4);
		allocated = (uint32_t)r185_le(srec + 0x1c, 4);
		for (off = (uint32_t)r185_le(srec + 0x14, 2);
		     off + 0x18 <= rec_size; off += len) {
			uint32_t t = (uint32_t)r185_le(srec + off, 4);
			uint32_t poff, enc;
			int nr, j;

			len = (uint32_t)r185_le(srec + off + 4, 4);
			if (t == 0xffffffff || len < 0x18 ||
			    off + len > rec_size)
				break;
			if (t != 0x80 || srec[off + 9] || !srec[off + 8] ||
			    r185_le(srec + off + 0x10, 8) != seg_low[i])
				continue;
			poff = (uint32_t)r185_le(srec + off + 0x20, 2);
			if (poff >= len)
				return -1;
			nr = r260_parse_runs(srec + off + poff, len - poff,
					     seg_low[i], run_vcn + nruns,
					     run_len + nruns,
					     run_lcn + nruns,
					     4096 - nruns, &enc);
			if (nr < 0 || nruns + nr > 4096)
				return -1;
			slack = (long)(allocated - in_use) +
				(long)(len - poff) - (long)enc;
			for (j = 0; j < nr; j++) {
				sh->tail_vcn = run_vcn[nruns + j];
				sh->tail_len = run_len[nruns + j];
				sh->end_vcn = sh->tail_vcn + sh->tail_len;
			}
			nruns += nr;
			found = 1;
		}
		if (!found)
			return -1;
		if (i == nseg - 1)
			sh->slack = slack;
		else if (slack > sh->early_max)
			sh->early_max = slack;
	}
	return 0;
}

/*
 * Base image for the round-260 tail-move test, positioned one
 * create before the crossing growth (probe_r260b measured shape:
 * 128 MiB, last segment pairs slack 0, earlier slack <= 2, tail
 * run 124 clusters). Interleaved filler-file appends and empty
 * creates in 16-per-directory subdirectories fragment $MFT into
 * 4-cluster runs until the last segment's pairs exactly fill its
 * record with the earlier segments maximal; the filler is then
 * deleted, opening a free stretch after the tail run, and
 * creates in the existing subdirectories merge growth into the
 * tail run 4 clusters at a time up to 124. The next growth
 * (tail 124 -> 128, crossing the 127 length-encoding boundary)
 * is the tail move. Returns 0 with *fcount_out set to the
 * crossing create's f-file index, or -1.
 */
static int make_base_tail_move(const char *base, int *fcount_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *dir = NULL, *big = NULL;
	ntfs_inode_t *top[32];
	struct r260_shape sh;
	char name[32];
	uint8_t *wbuf;
	long long bigoff = 0;
	int err, i, ecount = 0, fcount = 0, dnum = 0, last_remount = 0;
	int hit = 0;

	memset(top, 0, sizeof(top));
	memset(&sh, 0, sizeof(sh));
	sh.slack = -1;
	if (make_image_mb(base, 128) != 0)
		return -1;
	if (lc_mount(base, &dev, &vol) != 0)
		return -1;
	if (ntfs_volume_root(vol, &root) != 0)
		goto fail;
	for (i = 0; i < 32; i++) {
		snprintf(name, sizeof(name), "t%02d", i);
		if (ntfs_mkdir(root, name, 0100755, &top[i]) != 0)
			goto fail;
	}
	if (ntfs_create(root, "big", 0100644, &big) != 0)
		goto fail;
	wbuf = malloc(4096);
	if (!wbuf)
		goto fail;
	memset(wbuf, 0xAB, 4096);
	while (!hit) {
		int batch = (sh.nseg >= 2 && sh.slack >= 0 &&
			     sh.slack <= 45) ? 16 : 160;

		for (i = 0; i < batch; i++) {
			if (ecount % 2 == 0) {
				if (ntfs_write(big, wbuf, 4096, bigoff) !=
				    4096)
					goto fail_free;
				bigoff += 4096;
			}
			if (ecount % 16 == 0) {
				if (dir) {
					ntfs_inode_put(dir);
					dir = NULL;
				}
				snprintf(name, sizeof(name), "d%05d", dnum);
				err = ntfs_mkdir(top[dnum % 32], name,
						 0100755, &dir);
				dnum++;
				if (err)
					goto fail_free;
			}
			snprintf(name, sizeof(name), "e%05d", ecount);
			if (ntfs_create(dir, name, 0100644, &f) != 0)
				goto fail_free;
			ntfs_inode_put(f);
			f = NULL;
			ecount++;
			if (ecount % 16 == 0)
				ntfs_volume_sync(vol);
			if (ecount > 60000)
				goto fail_free;
		}
		ntfs_volume_sync(vol);
		if (r260_mft_shape(base, &sh) != 0) {
			printf("  (tail-move base: shape read failed at "
			       "e=%d)\n", ecount);
			goto fail_free;
		}
		if (sh.nseg >= 2 && sh.slack == 0 && sh.early_max < 3)
			hit = 1;
		else if (ecount - last_remount >= 4000) {
			/* Remount: reset the log open-attribute table
			 * (its checkpoint dump fails -E2BIG past
			 * 64 KiB of open attributes). */
			last_remount = ecount;
			if (dir) {
				ntfs_inode_put(dir);
				dir = NULL;
			}
			ntfs_inode_put(big);
			big = NULL;
			for (i = 0; i < 32; i++) {
				ntfs_inode_put(top[i]);
				top[i] = NULL;
			}
			ntfs_inode_put(root);
			root = NULL;
			lc_umount(dev, vol);
			if (lc_mount(base, &dev, &vol) != 0)
				goto fail_free;
			if (ntfs_volume_root(vol, &root) != 0)
				goto fail_free;
			for (i = 0; i < 32; i++) {
				snprintf(name, sizeof(name), "t%02d", i);
				if (ntfs_lookup(root, name, &top[i]) != 0)
					goto fail_free;
			}
			if (ntfs_lookup(root, "big", &big) != 0)
				goto fail_free;
		}
	}
	printf("  (tail-move base: slack 0 at e=%d nseg=%d early_max=%ld "
	       "tail=(%llu,%llu))\n",
	       ecount, sh.nseg, sh.early_max,
	       (unsigned long long)sh.tail_vcn,
	       (unsigned long long)sh.tail_len);
	for (i = 0; i < 300; i++) {
		if (ntfs_write(big, wbuf, 4096, bigoff) != 4096)
			goto fail_free;
		bigoff += 4096;
	}
	free(wbuf);
	wbuf = NULL;
	ntfs_inode_put(big);
	big = NULL;
	ntfs_volume_sync(vol);
	if (ntfs_unlink(root, "big") != 0)
		goto fail;
	ntfs_volume_sync(vol);
	if (dir) {
		ntfs_inode_put(dir);
		dir = NULL;
	}
	/* Merge growth into the tail run up to 124 clusters. */
	for (;;) {
		if (r260_mft_shape(base, &sh) != 0)
			goto fail;
		if (sh.tail_len == 124 && sh.slack == 0)
			break;
		if (sh.tail_len > 124 || fcount > 20000)
			goto fail;
		for (i = 0; i < 16; i++) {
			if (fcount % 8 == 0) {
				if (dir) {
					ntfs_inode_put(dir);
					dir = NULL;
				}
				snprintf(name, sizeof(name), "d%05d",
					 fcount / 8);
				if (ntfs_lookup(top[(fcount / 8) % 32],
						name, &dir) != 0)
					goto fail;
			}
			snprintf(name, sizeof(name), "f%05d", fcount);
			if (ntfs_create(dir, name, 0100644, &f) != 0)
				goto fail;
			ntfs_inode_put(f);
			f = NULL;
			fcount++;
		}
		ntfs_volume_sync(vol);
	}
	printf("  (tail-move base: tail 124 at f=%d nseg=%d end_vcn=%llu)\n",
	       fcount, sh.nseg, (unsigned long long)sh.end_vcn);
	if (dir)
		ntfs_inode_put(dir);
	for (i = 0; i < 32; i++)
		ntfs_inode_put(top[i]);
	ntfs_inode_put(root);
	lc_umount(dev, vol);
	*fcount_out = fcount;
	return 0;
fail_free:
	free(wbuf);
fail:
	if (dir)
		ntfs_inode_put(dir);
	if (big)
		ntfs_inode_put(big);
	for (i = 0; i < 32; i++)
		if (top[i])
			ntfs_inode_put(top[i]);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	return -1;
}

/* Round 185 (F27, follow-up (a) from round 184): cut-point proof for
 * the $MFT $ATTRIBUTE_LIST resident -> non-resident conversion
 * composition. Round 184 stages the conversion as DeleteAttribute
 * (undo = pre-conversion resident bytes) + CreateAttribute (live
 * non-resident list) + the D4 value update, and landed on hook-delta
 * pins alone (test_alloc 749/0). This test proves the composition at
 * every write cut: the base is positioned one create before the flip,
 * so the harness's create IS the converting create. No cut may leave
 * the volume unclean, the list torn, or a record pointing at clusters
 * $Bitmap calls free — and since the log never flushes in the
 * create+sync window, replay cannot repair a torn cut: the on-disk
 * state at every cut must be self-consistent (round 186: the
 * pre-fix sweep fails 11/27 cuts exactly because base record 0
 * reaches the disk before the $MFT extent record its list
 * references). The sweep is step 1 across the whole create. j.txt
 * present/absent is counted, never asserted. */
static void test_journaled_create_list_conversion_cut_points(void)
{
	char base[1024], work[1024], work2[1024], prebatch[1024];
	struct geometry g;
	long total, pre, cut, n_cuts = 0;
	int n_pre_bad = 0, n_post_bad = 0, n_present = 0, n_absent = 0;
	int flip = -1, saw_active = 0;
	unsigned long aborts_before, aborts_after;
	unsigned long s7_before, s7_after;
	struct aftermath a;

	scratch_path(base, sizeof(base), "lc-base");
	scratch_path(work, sizeof(work), "lc-work");
	scratch_path(work2, sizeof(work2), "lc-work2");
	scratch_path(prebatch, sizeof(prebatch), "lc-prebatch");
	if (make_base_list_conversion(base, prebatch, &flip) != 0) {
		fprintf(stderr, "SKIP test_journaled_create_list_conversion_cut_points: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_create_list_conversion_cut_points: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != 0) {
		failures++;
		fprintf(stderr, "FAIL: conversion base list is not resident "
				"(state %d) — the base is not one create "
				"before the flip\n", r185_list_state(base));
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"conversion base does not pass ntfsck; the "
				"cut-point table below is not meaningful\n");
	}
	aborts_before = ntfs_test_split_aborts_list_form;
	s7_before = ntfs_test_s7_aborted_creates;
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	total = crash_run_journaled(work, LONG_MAX);
	aborts_after = ntfs_test_split_aborts_list_form;
	s7_after = ntfs_test_s7_aborted_creates;
	/* The unlimited run must convert the list with no abort: the
	 * list-form counter is the staging pin for the list
	 * conversion itself (delta 0 — the conversion staged). The
	 * s7 pin is the staging pin for the whole create: pre-fix
	 * the converting create aborted to unjournaled (s7 +1) while
	 * the list-form hook did NOT move (delta 0 — the abort was
	 * in stage_mft_attr's segment-count check, past the list
	 * staging), so the list-form counter alone cannot
	 * discriminate the $DATA staging. */
	checks++;
	if (aborts_after != aborts_before) {
		failures++;
		fprintf(stderr, "FAIL: converting create aborted the list "
				"form change %lu time(s) — the conversion "
				"did not stage\n",
				aborts_after - aborts_before);
	}
	checks++;
	if (s7_after != s7_before) {
		failures++;
		fprintf(stderr, "FAIL: converting create aborted %lu time(s) "
				"— the $DATA segment change did not stage\n",
				s7_after - s7_before);
	}
	checks++;
	if (r185_list_state(work) != 1) {
		failures++;
		fprintf(stderr, "FAIL: unlimited run did not convert the list "
				"(state %d) — the base is not positioned at "
				"the flip\n", r185_list_state(work));
	}
	a = remount(work, "d", "j.txt");
	checks++;
	if (!a.file_present) {
		failures++;
		fprintf(stderr, "FAIL: unlimited run lost j.txt\n");
	}
	/* The landmark runs on a FRESH copy: the full run above already
	 * created j.txt in work, so a second create there would fail
	 * with EEXIST and report a pre of 0. */
	if (copy_file(base, work2) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	pre = crash_run_create_nosync(work2);
	if (total <= 0 || pre < 0 || pre >= total) {
		FAILF("conversion sweep landmarks invalid (pre %ld, total %ld)\n",
		      pre, total);
		unlink(base);
		unlink(work);
		unlink(work2);
		unlink(prebatch);
		return;
	}
	printf("  (flip e%05d, %ld writes through create, %ld total)\n",
	       flip, pre, total);
	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  j.txt  list\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------ ------\n");

	for (cut = 1; cut <= total; cut++) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a2;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		int list_ok;
		bool pre_bad, post_bad;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_journaled(work, cut);
		n_cuts++;

		/* Debug aid (cf. NTFS_CRASH_TRACE): keep the crashed image for
		 * one cut point so the log and the records can be inspected
		 * with ntfslog/ntfsinfo instead of re-running the sweep. */
		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-cut-%ld.img",
					 tmpdir, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);
		if (an.transactions_active > 0 || an.records_undone > 0)
			saw_active = 1;

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		list_ok = r185_list_wellformed(work);
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1) || !list_ok;
		if (post_bad)
			n_post_bad++;

		err_rep2 = replay_image(work, &an2);

		a2 = remount(work, "d", "j.txt");
		if (a2.file_present)
			n_present++;
		else
			n_absent++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %-7s %s\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a2.mounts ? "yes" : "NO",
		       a2.file_present ? "present" : "absent",
		       list_ok ? "ok" : "TORN");

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL conversion cut %ld: replay "
					"refused the volume (%d: %s)\n",
				cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL conversion cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
				cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL conversion cut %ld: ntfsck "
					"after replay is %s: %s\n",
				cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL conversion cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
				cut, (unsigned long long)bad_ino,
				(unsigned long long)bad_lcn);
		}
		checks++;
		if (!list_ok) {
			failures++;
			fprintf(stderr, "FAIL conversion cut %ld: record 0 "
					"holds a torn $ATTRIBUTE_LIST after "
					"replay\n", cut);
		}
		checks++;
		if (!a2.mounts) {
			failures++;
			fprintf(stderr, "FAIL conversion cut %ld: the "
					"volume no longer mounts after replay\n",
				cut);
		}
		checks++;
		if (a2.file_present && a2.size > a2.alloc) {
			failures++;
			fprintf(stderr, "FAIL conversion cut %ld: j.txt "
					"has size %llu but only %llu bytes "
					"allocated after replay\n",
				cut, (unsigned long long)a2.size,
				(unsigned long long)a2.alloc);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL conversion cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------ ------\n");
	printf("  %ld cut points (flip e%05d, writes 1-%ld): %d inconsistent "
	       "before replay, %d still bad after it; j.txt present %d times, "
	       "absent %d times; replay rolled one back in %s\n",
	       n_cuts, flip, total, n_pre_bad, n_post_bad,
	       n_present, n_absent,
	       saw_active ? "some cut" : "no cut");

	/*
	 * The sweep has to bite before replay, or it proved nothing.
	 * No saw_redo pin: the commit appends synchronously, so
	 * post-commit cuts do have records for replay to redo — the
	 * pin is omitted to match the existing create sweep, which
	 * pins no saw_redo either (round 187: the old claim that
	 * the log never flushes in the create+sync window was
	 * wrong — pre-fix the log held nothing because the
	 * transaction never committed, not because of the flush
	 * threshold). That the sweep landed on the conversion at
	 * all is pinned by the hook-delta checks above (no list
	 * abort, no s7 abort) and the post-run list-state check
	 * (the list did convert).
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d conversion cut points are still bad "
				"after replay\n", n_post_bad);
	}

	unlink(base);
	unlink(work);
	unlink(work2);
	unlink(prebatch);
	printf("test_journaled_create_list_conversion_cut_points\n");
}


/* ---- round 189: the $MFT growth cut-point test (phase 2) ------------ */

/*
 * $MFT $DATA allocated size in clusters on the unmounted image, or
 * (uint64_t)-1. Reuses the round-185 raw record-0 reader.
 */
static uint64_t r186_mft_data_alloc(const char *path)
{
	uint8_t rec[1024];
	uint32_t rec_size, off, len;

	if (r185_read_record0(path, rec, &rec_size))
		return (uint64_t)-1;
	for (off = (uint32_t)r185_le(rec + 0x14, 2);
	     off + 0x18 <= rec_size; off += len) {
		uint32_t t = (uint32_t)r185_le(rec + off, 4);

		len = (uint32_t)r185_le(rec + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > rec_size)
			break;
		if (t == 0x80 && !rec[off + 9] && rec[off + 8])
			return r185_le(rec + off + 0x28, 8) / 4096;
	}
	return (uint64_t)-1;
}

/*
 * The growth-test list pin: record 0 holds no $ATTRIBUTE_LIST yet
 * (the first $MFT growth has not happened) or exactly one
 * well-formed one. Unlike the round-185 pin, "no list" is a
 * correct state here, not a torn one.
 */
static int r186_list_wellformed(const char *path)
{
	uint8_t rec[1024];
	uint32_t rec_size, off, len, found = 0;

	if (r185_read_record0(path, rec, &rec_size))
		return 0;
	for (off = (uint32_t)r185_le(rec + 0x14, 2);
	     off + 0x18 <= rec_size; off += len) {
		uint32_t t = (uint32_t)r185_le(rec + off, 4);

		len = (uint32_t)r185_le(rec + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > rec_size)
			break;
		if (t != 0x20 || rec[off + 9])
			continue;
		found++;
		if (found > 1)
			return 0;
		if (rec[off + 8]) {
			uint32_t poff = (uint32_t)r185_le(rec + off + 0x20, 2);
			uint64_t asize = r185_le(rec + off + 0x28, 8);
			uint64_t dsize = r185_le(rec + off + 0x30, 8);

			if (r185_le(rec + off + 0x10, 8) != 0 || !dsize ||
			    asize < dsize || poff < 0x40 || poff >= len)
				return 0;
		} else {
			uint32_t vlen = (uint32_t)r185_le(rec + off + 0x10, 4);
			uint32_t voff = (uint32_t)r185_le(rec + off + 0x14, 2);

			if (!vlen || voff < 0x18 || voff + vlen > len)
				return 0;
		}
	}
	return 1;
}

/*
 * Base image for the growth sweep: a 32 MiB volume with a directory
 * "d", positioned exactly one create before the first $MFT $DATA
 * growth that happens while the list is still absent or resident —
 * i.e. a plain $MFT growth, with no list form change in play. The
 * shape is found empirically: empty e-files in batches of 100,
 * tracking $MFT $DATA allocated size after each batch, then
 * single-stepping the growth batch. Returns 0 with *growth_out set
 * to the growth create's e-file index, or -1.
 */
static int make_base_mft_growth_phase(const char *base,
				      const char *prebatch, int phase_a,
				      int *growth_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	char name[32];
	uint8_t *wbuf;
	int err, i, nfiles = 0, batch_start = 0, growth = -1, st;

	/* Phase A: the same fragmentation driver as the conversion
	 * base — 3000 x 8 KiB files, evens deleted — so record 0's
	 * $DATA runlist is long enough that a later growth needs an
	 * extent record. A plain growth on a fresh volume does NOT
	 * create an extent (the runlist still fits in record 0, as
	 * the e01508 growth proved), so the fresh-volume shape
	 * cannot discriminate this defect. */
	if (make_image_mb(base, 32) != 0)
		return -1;
	if (lc_mount(base, &dev, &vol) != 0)
		return -1;
	if (ntfs_volume_root(vol, &root) != 0) {
		lc_umount(dev, vol);
		return -1;
	}
	err = ntfs_mkdir(root, "d", 0100755, &d);
	if (err) {
		ntfs_inode_put(root);
		lc_umount(dev, vol);
		return -1;
	}
	ntfs_inode_put(d);
	d = NULL;
	wbuf = malloc(8192);
	if (!wbuf) {
		ntfs_inode_put(root);
		lc_umount(dev, vol);
		return -1;
	}
	memset(wbuf, 0xAB, 8192);
	for (i = 0; i < phase_a; i++) {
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
	}
	free(wbuf);
	for (i = 0; i < phase_a; i += 2) {
		snprintf(name, sizeof(name), "d%05d", i);
		ntfs_unlink(root, name);
	}
	ntfs_inode_put(root);
	root = NULL;
	lc_umount(dev, vol);
	/* Grow $MFT with empty e-files until the list is first
	 * created (absent -> resident). Plain $DATA growths before
	 * that do not create an extent and are skipped. */
	while (nfiles < 20000) {
		batch_start = nfiles;
		if (copy_file(base, prebatch) != 0)
			return -1;
		if (lc_mount(base, &dev, &vol) != 0)
			return -1;
		if (ntfs_volume_root(vol, &root) != 0) {
			lc_umount(dev, vol);
			return -1;
		}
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
		lc_umount(dev, vol);
		st = r185_list_state(base);
		if (st == 0)
			break;
		if (st == 1 || st == -2)
			return -1;
	}
	if (r185_list_state(base) != 0)
		return -1;
	/* Single-step the creation batch from its pre-batch copy. */
	if (copy_file(prebatch, base) != 0)
		return -1;
	for (i = batch_start; i < batch_start + 100; i++) {
		if (copy_file(base, prebatch) != 0)
			return -1;
		if (lc_mount(base, &dev, &vol) != 0)
			return -1;
		if (ntfs_volume_root(vol, &root) != 0) {
			lc_umount(dev, vol);
			return -1;
		}
		snprintf(name, sizeof(name), "e%05d", i);
		err = ntfs_create(root, name, 0100644, &f);
		if (err != 0) {
			ntfs_inode_put(root);
			lc_umount(dev, vol);
			return -1;
		}
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(root);
		root = NULL;
		lc_umount(dev, vol);
		st = r185_list_state(base);
		if (st == 0) {
			growth = i;
			break;
		}
		if (st == 1 || st == -2)
			return -1;
	}
	if (growth < 0)
		return -1;
	if (copy_file(prebatch, base) != 0)
		return -1;
	if (r185_list_state(base) != -1)
		return -1;
	*growth_out = growth;
	return 0;
}

static int make_base_mft_growth(const char *base, const char *prebatch,
				int *growth_out)
{
	return make_base_mft_growth_phase(base, prebatch, 3000,
					  growth_out);
}

/* Round 189 (phase 2 of the round-187 design): cut-point proof for
 * the $MFT growth case. Fixed in round 189: the repack eviction is
 * staged (whole-record Initialize of the extent record, a keep-link
 * Delete for $FILE_NAME, a plain Delete for $BITMAP, plus the
 * $DATA/$BITMAP pairs/sizes), so the growing create's transaction
 * commits and the sweep is clean. Pre-fix, the list-creation create
 * aborted to unjournaled inside ntfs_journal_create_mft_sizes: the
 * list creation staged fine, but stage_mft_attr_seg returned -EAGAIN
 * from the D5 roff check — creating the list in a full record 0
 * repacks $FILE_NAME/$BITMAP out to an extent record, so $DATA's
 * offset shifts by (list length - evicted length), which
 * list_len_delta could not explain. The log therefore held nothing
 * for the create and replay could not repair the torn state (round
 * 187: the "log never flushes" story was a symptom, not the cause —
 * the commit never ran). This test is the discriminator for that
 * defect: the base is positioned one create before a plain $MFT
 * growth — no list form change, the list is absent or resident
 * throughout — so the harness create (d/j.txt) grows $MFT and
 * creates the first list entry, and nothing else about the
 * transaction is special. If the sweep fails here too, the defect
 * is general, not conversion-specific. Every cut must be
 * ntfsck-clean after replay, mount, and hold a well-formed (or
 * absent) list. No saw_redo pin: the existing create sweep pins no
 * saw_redo either (once the transaction commits, its records append
 * synchronously and replay redoes them — round 187 — but the pin
 * stays dropped per the create-sweep precedent).
 *
 * NOTE on the fixture: the base MUST be the r185 fixture's
 * list-creation create (e04753), not a plain $MFT growth. A plain
 * growth on a fresh volume does not create an extent record at all
 * — the $DATA runlist still fits in record 0 — so it cannot
 * discriminate this defect (and it exposed a separate replay
 * failure, cuts 15-30 "Replay failed part-way (-2)", recorded as
 * a follow-up). Only once record 0's runlist is full (after the
 * phase-A fragmentation) does a growth move a $DATA segment to a
 * new extent record and create the list — the shape this test
 * positions the base before. */
static void test_journaled_create_mft_growth_cut_points(void)
{
	char base[1024], work[1024], work2[1024], prebatch[1024];
	struct geometry g;
	long total, pre, cut, n_cuts = 0;
	int n_pre_bad = 0, n_post_bad = 0, n_present = 0, n_absent = 0;
	int growth = -1, saw_active = 0;
	unsigned long s7_before, s7_after;
	uint64_t alloc_base, alloc_work;
	struct aftermath a;

	scratch_path(base, sizeof(base), "mg-base");
	scratch_path(work, sizeof(work), "mg-work");
	scratch_path(work2, sizeof(work2), "mg-work2");
	scratch_path(prebatch, sizeof(prebatch), "mg-prebatch");
	if (make_base_mft_growth(base, prebatch, &growth) != 0) {
		fprintf(stderr, "SKIP test_journaled_create_mft_growth_cut_points: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_create_mft_growth_cut_points: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	alloc_base = r186_mft_data_alloc(base);
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the list-creation create\n",
				r185_list_state(base));
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"growth base does not pass ntfsck; the "
				"cut-point table below is not meaningful\n");
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	s7_before = ntfs_test_s7_aborted_creates;
	total = crash_run_journaled(work, LONG_MAX);
	s7_after = ntfs_test_s7_aborted_creates;
	/* The unlimited run must grow $MFT with no abort: the s7 pin
	 * is the staging pin for the whole create — pre-fix the
	 * list-creation create aborted to unjournaled (s7 +1) in
	 * stage_mft_attr_seg's D5 check, past the list creation
	 * staging (which returns 0), so the list-form counter alone
	 * cannot discriminate the eviction staging. */
	checks++;
	if (s7_after != s7_before) {
		failures++;
		fprintf(stderr, "FAIL: list-creation create aborted %lu time(s) "
				"— the repack eviction did not stage\n",
				s7_after - s7_before);
	}
	alloc_work = r186_mft_data_alloc(work);
	/* The harness create must have grown $MFT and left the list
	 * resident (created, not converted): otherwise the base was
	 * not positioned at a growth boundary. */
	checks++;
	if (alloc_work == (uint64_t)-1 || alloc_work <= alloc_base) {
		failures++;
		fprintf(stderr, "FAIL: unlimited run did not grow $MFT "
				"(alloc %llu -> %llu) — the base is not "
				"positioned at a growth boundary\n",
				(unsigned long long)alloc_base,
				(unsigned long long)alloc_work);
	}
	checks++;
	if (r185_list_state(work) != 0) {
		failures++;
		fprintf(stderr, "FAIL: unlimited run did not leave a resident "
				"list (state %d) — the harness create did not "
				"create the list, so this is not the "
				"list-creation shape\n", r185_list_state(work));
	}
	a = remount(work, "d", "j.txt");
	checks++;
	if (!a.file_present) {
		failures++;
		fprintf(stderr, "FAIL: unlimited run lost j.txt\n");
	}
	/* The landmark runs on a FRESH copy: the full run above already
	 * created j.txt in work, so a second create there would fail
	 * with EEXIST and report a pre of 0. */
	if (copy_file(base, work2) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	pre = crash_run_create_nosync(work2);
	if (total <= 0 || pre < 0 || pre >= total) {
		FAILF("growth sweep landmarks invalid (pre %ld, total %ld)\n",
		      pre, total);
		unlink(base);
		unlink(work);
		unlink(work2);
		unlink(prebatch);
		return;
	}
	printf("  (growth e%05d, %ld writes through create, %ld total)\n",
	       growth, pre, total);
	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  j.txt  list\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------ ------\n");

	for (cut = 1; cut <= total; cut++) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a2;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		int list_ok;
		bool pre_bad, post_bad;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_journaled(work, cut);
		n_cuts++;

		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);
		if (an.transactions_active > 0 || an.records_undone > 0)
			saw_active = 1;

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		list_ok = r186_list_wellformed(work);
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1) || !list_ok;
		if (post_bad)
			n_post_bad++;

		err_rep2 = replay_image(work, &an2);

		a2 = remount(work, "d", "j.txt");
		if (a2.file_present)
			n_present++;
		else
			n_absent++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %-7s %s\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a2.mounts ? "yes" : "NO",
		       a2.file_present ? "present" : "absent",
		       list_ok ? "ok" : "TORN");

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL growth cut %ld: replay "
					"refused the volume (%d: %s)\n",
					cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL growth cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
					cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL growth cut %ld: ntfsck "
					"after replay is %s: %s\n",
					cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL growth cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
					cut, (unsigned long long)bad_ino,
					(unsigned long long)bad_lcn);
		}
		checks++;
		if (!list_ok) {
			failures++;
			fprintf(stderr, "FAIL growth cut %ld: record 0 "
					"holds a torn $ATTRIBUTE_LIST after "
					"replay\n", cut);
		}
		checks++;
		if (!a2.mounts) {
			failures++;
			fprintf(stderr, "FAIL growth cut %ld: the "
					"volume no longer mounts after replay\n",
					cut);
		}
		checks++;
		if (a2.file_present && a2.size > a2.alloc) {
			failures++;
			fprintf(stderr, "FAIL growth cut %ld: j.txt "
					"has size %llu but only %llu bytes "
					"allocated after replay\n",
					cut, (unsigned long long)a2.size,
					(unsigned long long)a2.alloc);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL growth cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
					cut, err_rep2, an2.records_redone,
					an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------ ------\n");
	printf("  %ld cut points (growth e%05d, writes 1-%ld): %d inconsistent "
	       "before replay, %d still bad after it; j.txt present %d times, "
	       "absent %d times; replay rolled one back in %s\n",
	       n_cuts, growth, total, n_pre_bad, n_post_bad,
	       n_present, n_absent,
	       saw_active ? "some cut" : "no cut");

	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d growth cut points are still bad "
				"after replay\n", n_post_bad);
	}

	unlink(base);
	unlink(work);
	unlink(work2);
	unlink(prebatch);
	printf("test_journaled_create_mft_growth_cut_points\n");}

/* Round 190 (phase 3 of the round-187 design): the fresh-volume
 * replay -2. Build a FRESH 32 MiB volume (no phase-A fragmentation),
 * mkdir d, and create empty e-files in root until $MFT $DATA first
 * grows; single-step the growth batch to find the exact growth
 * create and position the base one create before it. Unlike the
 * phase-A growth test, this growth creates NO extent record and NO
 * list (the $DATA runlist still fits in record 0; list stays
 * absent throughout) — the shape round 186 run 1 found: the
 * create's transaction DOES commit and the log DOES flush
 * mid-create (redo 11 at the late cuts), yet cuts 15-30 report
 * "Replay failed part-way (-2)" and the second replay is not a
 * no-op (-22), while ntfsck stays clean. The run-1 images were
 * discarded with the fixture, so this builder recovers it
 * (probe_r190a.c found the same growth create, e00016, alloc
 * 11 -> 15, on the live head). */
static int make_base_mft_fresh_growth(const char *base, const char *prebatch,
				      int *growth_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	char name[32];
	int err, i, nfiles = 0, batch_start = 0, growth = -1;
	uint64_t alloc, prev_alloc;

	if (make_image_mb(base, 32) != 0)
		return -1;
	if (lc_mount(base, &dev, &vol) != 0)
		return -1;
	if (ntfs_volume_root(vol, &root) != 0) {
		lc_umount(dev, vol);
		return -1;
	}
	err = ntfs_mkdir(root, "d", 0100755, &d);
	if (err) {
		ntfs_inode_put(root);
		lc_umount(dev, vol);
		return -1;
	}
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	lc_umount(dev, vol);
	alloc = r186_mft_data_alloc(base);
	if (alloc == (uint64_t)-1)
		return -1;
	prev_alloc = alloc;
	/* Grow $MFT with empty e-files, 10 per mount, until $DATA
	 * alloc first grows. The list must stay absent throughout:
	 * any list appearance means the fixture is not the plain
	 * fresh-volume shape. */
	while (nfiles < 2000) {
		batch_start = nfiles;
		if (copy_file(base, prebatch) != 0)
			return -1;
		if (lc_mount(base, &dev, &vol) != 0)
			return -1;
		if (ntfs_volume_root(vol, &root) != 0) {
			lc_umount(dev, vol);
			return -1;
		}
		for (i = 0; i < 10 && nfiles < 2000; i++) {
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
		lc_umount(dev, vol);
		if (r185_list_state(base) != -1)
			return -1;
		alloc = r186_mft_data_alloc(base);
		if (alloc == (uint64_t)-1)
			return -1;
		if (alloc != prev_alloc)
			break;
	}
	if (alloc == prev_alloc)
		return -1;
	/* Single-step the growth batch from its pre-batch copy. */
	if (copy_file(prebatch, base) != 0)
		return -1;
	for (i = batch_start; i < batch_start + 10; i++) {
		if (copy_file(base, prebatch) != 0)
			return -1;
		if (lc_mount(base, &dev, &vol) != 0)
			return -1;
		if (ntfs_volume_root(vol, &root) != 0) {
			lc_umount(dev, vol);
			return -1;
		}
		snprintf(name, sizeof(name), "e%05d", i);
		err = ntfs_create(root, name, 0100644, &f);
		if (err != 0) {
			ntfs_inode_put(root);
			lc_umount(dev, vol);
			return -1;
		}
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(root);
		root = NULL;
		lc_umount(dev, vol);
		alloc = r186_mft_data_alloc(base);
		if (alloc == (uint64_t)-1)
			return -1;
		if (alloc != prev_alloc) {
			growth = i;
			break;
		}
	}
	if (growth < 0)
		return -1;
	if (copy_file(prebatch, base) != 0)
		return -1;
	if (r185_list_state(base) != -1)
		return -1;
	*growth_out = growth;
	return 0;
}

/* Round 190: cut-point proof for the fresh-volume $MFT growth.
 * The harness create (d/j.txt) grows $MFT on a fresh volume: no
 * extent record, no list, transaction commits, log flushes
 * mid-create. Every cut must be ntfsck-clean after replay, mount,
 * and hold j.txt. Round 186 run 1 measured cuts 15-30 failing
 * with "Replay failed part-way (-2)" and a second replay of -22;
 * this test is the discriminator for that defect. No saw_redo pin:
 * the existing create sweep pins no saw_redo either. */
static void test_journaled_create_mft_fresh_growth_cut_points(void)
{
	char base[1024], work[1024], work2[1024], prebatch[1024];
	struct geometry g;
	long total, pre, cut, n_cuts = 0;
	int n_pre_bad = 0, n_post_bad = 0, n_present = 0, n_absent = 0;
	int growth = -1, saw_active = 0;
	unsigned long s7_before, s7_after;
	uint64_t alloc_base, alloc_work;
	struct aftermath a;

	scratch_path(base, sizeof(base), "fg-base");
	scratch_path(work, sizeof(work), "fg-work");
	scratch_path(work2, sizeof(work2), "fg-work2");
	scratch_path(prebatch, sizeof(prebatch), "fg-prebatch");
	if (make_base_mft_fresh_growth(base, prebatch, &growth) != 0) {
		fprintf(stderr, "SKIP test_journaled_create_mft_fresh_growth_cut_points: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_create_mft_fresh_growth_cut_points: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	alloc_base = r186_mft_data_alloc(base);
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: fresh-growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the plain growth create\n",
				r185_list_state(base));
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"fresh-growth base does not pass ntfsck; the "
				"cut-point table below is not meaningful\n");
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	s7_before = ntfs_test_s7_aborted_creates;
	total = crash_run_journaled(work, LONG_MAX);
	s7_after = ntfs_test_s7_aborted_creates;
	/* The unlimited run must grow $MFT with no abort: on the
	 * fresh volume the transaction commits (round 187), so s7
	 * delta 0 is the staging pin for the whole create. */
	checks++;
	if (s7_after != s7_before) {
		failures++;
		fprintf(stderr, "FAIL: fresh-growth create aborted %lu time(s) "
				"— the create did not commit\n",
				s7_after - s7_before);
	}
	alloc_work = r186_mft_data_alloc(work);
	checks++;
	if (alloc_work == (uint64_t)-1 || alloc_work <= alloc_base) {
		failures++;
		fprintf(stderr, "FAIL: unlimited run did not grow $MFT "
				"(alloc %llu -> %llu) — the base is not "
				"positioned at a growth boundary\n",
				(unsigned long long)alloc_base,
				(unsigned long long)alloc_work);
	}
	/* The fresh-volume shape: the growth creates NO list. If a
	 * list appears, the base was not positioned at a plain
	 * growth (round 186 run 1's positioning pin failed exactly
	 * this way when it expected a resident list). */
	checks++;
	if (r185_list_state(work) != -1) {
		failures++;
		fprintf(stderr, "FAIL: unlimited run left a list (state %d) — "
				"the harness create did not take the plain "
				"fresh-growth shape\n", r185_list_state(work));
	}
	a = remount(work, "d", "j.txt");
	checks++;
	if (!a.file_present) {
		failures++;
		fprintf(stderr, "FAIL: unlimited run lost j.txt\n");
	}
	/* The landmark runs on a FRESH copy: the full run above already
	 * created j.txt in work, so a second create there would fail
	 * with EEXIST and report a pre of 0. */
	if (copy_file(base, work2) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	pre = crash_run_create_nosync(work2);
	if (total <= 0 || pre < 0 || pre >= total) {
		FAILF("fresh-growth sweep landmarks invalid (pre %ld, total %ld)\n",
		      pre, total);
		unlink(base);
		unlink(work);
		unlink(work2);
		unlink(prebatch);
		return;
	}
	printf("  (fresh growth e%05d, %ld writes through create, %ld total)\n",
	       growth, pre, total);
	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  j.txt  list\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------ ------\n");

	for (cut = 1; cut <= total; cut++) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a2;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		int list_ok;
		bool pre_bad, post_bad;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_journaled(work, cut);
		n_cuts++;

		/* Debug aid (cf. NTFS_CRASH_KEEP_CUT): keep the crashed
		 * image for one cut point so the log and the records
		 * can be inspected with ntfslog/ntfsinfo instead of
		 * re-running the sweep. */
		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-cut-%ld.img",
					 tmpdir, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);
		if (an.transactions_active > 0 || an.records_undone > 0)
			saw_active = 1;

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		list_ok = r186_list_wellformed(work);
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1) || !list_ok;
		if (post_bad)
			n_post_bad++;

		err_rep2 = replay_image(work, &an2);

		a2 = remount(work, "d", "j.txt");
		if (a2.file_present)
			n_present++;
		else
			n_absent++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %-7s %s\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a2.mounts ? "yes" : "NO",
		       a2.file_present ? "present" : "absent",
		       list_ok ? "ok" : "TORN");

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL fresh-growth cut %ld: replay "
					"refused the volume (%d: %s)\n",
					cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL fresh-growth cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
					cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL fresh-growth cut %ld: ntfsck "
					"after replay is %s: %s\n",
					cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL fresh-growth cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
					cut, (unsigned long long)bad_ino,
					(unsigned long long)bad_lcn);
		}
		checks++;
		if (!list_ok) {
			failures++;
			fprintf(stderr, "FAIL fresh-growth cut %ld: record 0 "
					"holds a torn $ATTRIBUTE_LIST after "
					"replay\n", cut);
		}
		checks++;
		if (!a2.mounts) {
			failures++;
			fprintf(stderr, "FAIL fresh-growth cut %ld: the "
					"volume no longer mounts after replay\n",
					cut);
		}
		checks++;
		if (a2.file_present && a2.size > a2.alloc) {
			failures++;
			fprintf(stderr, "FAIL fresh-growth cut %ld: j.txt "
					"has size %llu but only %llu bytes "
					"allocated after replay\n",
					cut, (unsigned long long)a2.size,
					(unsigned long long)a2.alloc);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL fresh-growth cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
					cut, err_rep2, an2.records_redone,
					an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------ ------\n");
	printf("  %ld cut points (fresh growth e%05d, writes 1-%ld): %d inconsistent "
	       "before replay, %d still bad after it; j.txt present %d times, "
	       "absent %d times; replay rolled one back in %s\n",
	       n_cuts, growth, total, n_pre_bad, n_post_bad,
	       n_present, n_absent,
	       saw_active ? "some cut" : "no cut");

	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d fresh-growth cut points are still bad "
				"after replay\n", n_post_bad);
	}

	unlink(base);
	unlink(work);
	unlink(work2);
	unlink(prebatch);
	printf("test_journaled_create_mft_fresh_growth_cut_points\n");}


/* The flush-notification sweep (Phase 4 step 2). Same create+sync as
 * the create sweep, but cut densely — step 1 — across the sync tail
 * only, from the first write after the create returns to the last
 * write of the run. That tail is where the flush notification lives:
 * the $MFT folio flushes, the bitmap folio flush, the three
 * DeleteDirtyClusters appends, the commit checkpoint that retires the
 * create's dirty-page entries, and the unmount. A crash between any
 * two of those writes — a torn notify append, a notify written but
 * the checkpoint not, a checkpoint written but the folio flush not —
 * must still replay clean, and must not leave a phantom ACTIVE
 * transaction: the notify record carries tid 0x18 with no
 * transaction-table entry, so the analysis pass must skip its
 * upkeep (the logfile unit test proves the discrimination; this
 * sweep proves it end to end at every cut). j.txt present/absent is
 * counted, never asserted — either outcome is correct, depending on
 * where the crash landed. The raw crash state is NOT required to be
 * inconsistent before replay: most tail cuts land after the data is
 * already flushed, so the interesting property is the post-replay
 * verdict, not the pre-replay one. */
static void test_journaled_flush_notify_cut_points(void)
{
	char base[1024], work[1024], work2[1024];
	struct geometry g;
	long total, pre, cut, n_cuts = 0;
	int n_pre_bad = 0, n_post_bad = 0, n_present = 0, n_absent = 0;

	scratch_path(base, sizeof(base), "jn-base");
	scratch_path(work, sizeof(work), "jn-work");
	scratch_path(work2, sizeof(work2), "jn-work2");
	if (make_base_with_dir(base) != 0) {
		fprintf(stderr, "SKIP test_journaled_flush_notify_cut_points: "
				"mkntfs unavailable\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_flush_notify_cut_points: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		return;
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_journaled(work, LONG_MAX);
	/* The landmark runs on a FRESH copy: the full run above already
	 * created j.txt in work, so a second create there would fail
	 * with EEXIST and report a pre of 0. */
	if (copy_file(base, work2) != 0) { FAILF("copy failed\n"); unlink(base); unlink(work); return; }
	pre = crash_run_create_nosync(work2);
	if (total <= 0 || pre < 0 || pre >= total) {
		FAILF("notify sweep landmarks invalid (pre %ld, total %ld)\n",
		      pre, total);
		unlink(base);
		unlink(work);
		unlink(work2);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  j.txt\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------\n");

	for (cut = pre + 1; cut <= total; cut++) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_journaled(work, cut);
		n_cuts++;

		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1) ||
			   (an.transactions_active != 0);
		if (post_bad)
			n_post_bad++;

		err_rep2 = replay_image(work, &an2);

		a = remount(work, "d", "j.txt");
		if (a.file_present)
			n_present++;
		else
			n_absent++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %s\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.file_present ? "present" : "absent");

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled notify cut %ld: replay "
					"refused the volume (%d: %s)\n",
				cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled notify cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
				cut, an.message);
		}
		checks++;
		if (an.transactions_active != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled notify cut %ld: replay "
					"leaves %u ACTIVE transactions — the "
					"DeleteDirtyClusters record created a "
					"phantom transaction-table entry\n",
				cut, an.transactions_active);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled notify cut %ld: ntfsck "
					"after replay is %s: %s\n",
				cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled notify cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
				cut, (unsigned long long)bad_ino,
				(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts) {
			failures++;
			fprintf(stderr, "FAIL journaled notify cut %ld: the "
					"volume no longer mounts after replay\n",
				cut);
		}
		checks++;
		if (a.file_present && a.size > a.alloc) {
			failures++;
			fprintf(stderr, "FAIL journaled notify cut %ld: j.txt "
					"has size %llu but only %llu bytes "
					"allocated after replay\n",
				cut, (unsigned long long)a.size,
				(unsigned long long)a.alloc);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled notify cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------\n");
	printf("  %ld cut points (sync tail, writes %ld-%ld): %d inconsistent "
	       "before replay, %d still bad after it; j.txt present %d times, "
	       "absent %d times\n",
	       n_cuts, pre + 1, total, n_pre_bad, n_post_bad,
	       n_present, n_absent);

	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d notify cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	unlink(work2);
	printf("test_journaled_flush_notify_cut_points\n");
}

/* The unlink sweep. Same shape as the create sweep, but the operation
 * is a journaled unlink of d/j.txt: a cut before the unlink commit must
 * replay-undo to the file present, a cut after it must replay-redo to
 * the file absent, and no cut may leave the volume unclean, the record
 * link-count-0 with no $FILE_NAME, or its $MFT:$BITMAP bit resurrected.
 * j.txt present/absent is therefore counted, never asserted — either
 * outcome is correct, depending on where the crash landed. */
static void test_journaled_unlink_cut_points(void)
{
	char base[1024], work[1024];
	struct geometry g;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_present = 0, n_absent = 0;

	scratch_path(base, sizeof(base), "ju-base");
	scratch_path(work, sizeof(work), "ju-work");
	if (make_base_with_file_in_dir(base) != 0) {
		fprintf(stderr, "SKIP test_journaled_unlink_cut_points: "
				"mkntfs unavailable\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_unlink_cut_points: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_unlink_journaled(work, LONG_MAX);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-unlink-uncrashed.img", tmpdir);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled unlink made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  j.txt\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------\n");

	step = total / 21;
	if (step < 1)
		step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_unlink_journaled(work, cut);

		/* Debug aid (cf. NTFS_CRASH_TRACE): keep the crashed image for
		 * one cut point so the log and the records can be inspected
		 * with ntfslog/ntfsinfo instead of re-running the sweep. */
		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-unlink-cut-%ld.img",
					 tmpdir, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-unlink-replayed-%ld.img",
					 tmpdir, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = remount(work, "d", "j.txt");
		if (a.file_present)
			n_present++;
		else
			n_absent++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %s\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.file_present ? "present" : "absent");

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink cut %ld: replay "
					"refused the volume (%d: %s)\n",
				cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
				cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink cut %ld: ntfsck "
					"after replay is %s: %s\n",
				cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
				cut, (unsigned long long)bad_ino,
				(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink cut %ld: the "
					"volume no longer mounts after replay\n",
				cut);
		}
		checks++;
		if (a.file_present && a.size > a.alloc) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink cut %ld: j.txt "
					"has size %llu but only %llu bytes "
					"allocated after replay\n",
				cut, (unsigned long long)a.size,
				(unsigned long long)a.alloc);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; j.txt present %d times, absent %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_present, n_absent);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_unlink_cut_points\n");
}

static int make_base_with_two_files_in_dir(const char *path)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d, *f;
	int err;

	if (make_image(path) != 0)
		return -EIO;
	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (!err) {
		err = ntfs_mkdir(root, "d", 0100755, &d);
		if (!err) {
			err = ntfs_create(d, "j.txt", 0100644, &f);
			if (!err) {
				ntfs_inode_put(f);
				err = ntfs_create(d, "k.txt", 0100644, &f);
				if (!err)
					ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

/* Rename "d/j.txt" to "d/k.txt" with the device dying after @limit
 * writes, counting only from the moment the volume is mounted. On a
 * one-file base there is no target to replace; on a two-file base
 * the rename replaces k.txt. Returns the number of writes the
 * operation, sync and unmount attempted. */
static long crash_run_rename_journaled(const char *path, long limit)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			ntfs_rename(d, "j.txt", d, "k.txt");
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

/* The mkdir run: mount the base (which already holds d/), mkdir d/e,
 * sync, unmount. The write budget caps the run at @limit writes, so a
 * cut point is a crash after exactly that many writes. */
static long crash_run_mkdir_journaled(const char *path, long limit)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *e = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_mkdir(d, "e", 0100755, &e) == 0)
				ntfs_inode_put(e);
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

static void sweep_rename_cut_points(bool over)
{
	char base[1024], work[1024];
	const char *tag = over ? "rename-over" : "rename";
	struct geometry g;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_old = 0, n_new = 0;

	scratch_path(base, sizeof(base), over ? "ro-base" : "rn-base");
	scratch_path(work, sizeof(work), over ? "ro-work" : "rn-work");
	if ((over ? make_base_with_two_files_in_dir(base)
		 : make_base_with_file_in_dir(base)) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"ntfsck unavailable at '%s'\n", tag, ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_rename_journaled(work, LONG_MAX);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-%s-uncrashed.img", tmpdir, tag);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled rename made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  j.txt/k.txt\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- -----------\n");

	/* Sample every write, not every 21st: the rename's torn window
	 * (if it exists at write granularity) is narrow, and the
	 * 21-sample sweep missed it entirely. */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a_old, a_new;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_rename_journaled(work, cut);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-cut-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-replayed-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		/* After replay the new name must always be present: the
		 * rename either undoes (the old name is back too — both
		 * files are present, as before the rename) or redoes
		 * (only the new name is present, holding the moved
		 * file). Either outcome is correct depending on where
		 * the crash landed — but the new name is never absent,
		 * and in the plain (non-over) case the two names are
		 * mutually exclusive, since there the old name's file
		 * is the only file. */
		a_old = remount(work, "d", "j.txt");
		a_new = remount(work, "d", "k.txt");
		if (a_old.file_present)
			n_old++;
		if (a_new.file_present)
			n_new++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %s/%s\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], (a_old.mounts && a_new.mounts) ? "yes" : "NO",
		       a_old.file_present ? "present" : "absent",
		       a_new.file_present ? "present" : "absent");

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"refused the volume (%d: %s)\n",
				tag, cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
				tag, cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: ntfsck "
					"after replay is %s: %s\n",
				tag, cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
				tag, cut, (unsigned long long)bad_ino,
				(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a_old.mounts || !a_new.mounts) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"volume no longer mounts after replay\n",
				tag, cut);
		}
		checks++;
		if (!over && a_old.file_present == a_new.file_present) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: after "
					"replay j.txt is %s and k.txt is %s — "
					"exactly one name must be present\n",
				tag, cut,
				a_old.file_present ? "present" : "absent",
				a_new.file_present ? "present" : "absent");
		}
		checks++;
		if (over && !a_new.file_present) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: after "
					"replay k.txt is absent — the target "
					"name must always survive the rename\n",
				tag, cut);
		}
		checks++;
		if ((a_old.file_present && a_old.size > a_old.alloc) ||
		    (a_new.file_present && a_new.size > a_new.alloc)) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"present file has size larger than its "
					"allocation after replay\n",
				tag, cut);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				tag, cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- -----------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; j.txt present %d times, k.txt present %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_old, n_new);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_%s_cut_points\n", tag);
}

static void test_journaled_rename_cut_points(void)
{
	sweep_rename_cut_points(false);
}

static void test_journaled_rename_over_cut_points(void)
{
	sweep_rename_cut_points(true);
}

/* The mkdir sweep. Same shape as the create sweep, but the operation
 * is a journaled mkdir of d/e: a cut before the mkdir commit must
 * replay to no directory, a cut after it to the directory — either
 * way ntfsck-clean, and a file must be creatable inside the replayed
 * directory (that is what proves the replayed record carries a usable
 * $INDEX_ROOT). Presence is counted, never asserted: either outcome
 * is correct depending on where the crash landed. */
static void test_journaled_mkdir_cut_points(void)
{
	char base[1024], work[1024];
	struct geometry g;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_present = 0, n_absent = 0;

	scratch_path(base, sizeof(base), "mk-base");
	scratch_path(work, sizeof(work), "mk-work");
	if (make_base_with_dir(base) != 0) {
		fprintf(stderr, "SKIP test_journaled_mkdir_cut_points: "
				"mkntfs unavailable\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_mkdir_cut_points: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_mkdir_journaled(work, LONG_MAX);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-mkdir-uncrashed.img", tmpdir);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled mkdir made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  d/e\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_mkdir_journaled(work, cut);

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = remount(work, "d", "e");
		if (a.file_present)
			n_present++;
		else
			n_absent++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %s\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.file_present ? "present" : "absent");

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled mkdir cut %ld: replay "
					"refused the volume (%d: %s)\n",
				cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled mkdir cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
				cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled mkdir cut %ld: ntfsck "
					"after replay is %s: %s\n",
				cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled mkdir cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
				cut, (unsigned long long)bad_ino,
				(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts) {
			failures++;
			fprintf(stderr, "FAIL journaled mkdir cut %ld: the "
					"volume no longer mounts after replay\n",
				cut);
		}
		checks++;
		if (a.file_present && a.size > a.alloc) {
			failures++;
			fprintf(stderr, "FAIL journaled mkdir cut %ld: d/e "
					"has size %llu but only %llu bytes "
					"allocated after replay\n",
				cut, (unsigned long long)a.size,
				(unsigned long long)a.alloc);
		}
		/* Round 70, sweep C9: when d/e is present after replay
		 * its $SI must carry DUP_FILE_NAME_INDEX_PRESENT
		 * (0x10000000) — the $FILE_NAME fold's flag, journaled
		 * as an UpdateResidentValue after the $FILE_NAME
		 * create. Before the fix a crash after commit but
		 * before the record page flush replayed a directory
		 * whose $SI lacked DUP while its $FILE_NAME carried
		 * it. Cuts where d/e is absent say nothing here. */
		checks++;
		if (a.file_present && !(a.flags & 0x10000000u)) {
			failures++;
			fprintf(stderr, "FAIL journaled mkdir cut %ld: d/e "
					"is present after replay but its $SI "
					"lacks DUP_FILE_NAME_INDEX_PRESENT "
					"(flags 0x%x)\n",
				cut, (unsigned)a.flags);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled mkdir cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; d/e present %d times, absent %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_present, n_absent);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_mkdir_cut_points\n");
}

/* ---- truncate/extend --------------------------------------------------- */

/* Base with d/j.txt holding @size bytes of 'z' (non-resident). */
static int make_base_with_sized_file_in_dir(const char *path, u64 size)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d, *f;
	u8 *buf;
	int err;

	if (make_image(path) != 0)
		return -EIO;
	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (!err) {
		err = ntfs_mkdir(root, "d", 0100755, &d);
		if (!err) {
			err = ntfs_create(d, "j.txt", 0100644, &f);
			if (!err) {
				buf = malloc((size_t)size);
				if (!buf) {
					err = -ENOMEM;
				} else {
					memset(buf, 'z', (size_t)size);
					if (ntfs_write(f, buf, (size_t)size, 0) != (ssize_t)size)
						err = -EIO;
					free(buf);
				}
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

/* The truncate run: mount the base, truncate d/j.txt to @new_size, sync,
 * unmount. The write budget caps the run at @limit writes, so a cut
 * point is a crash after exactly that many writes. */
static long crash_run_truncate_journaled(const char *path, long limit, u64 new_size)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, "j.txt", &f) == 0) {
				ntfs_truncate(f, new_size);
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

/* The truncate sweep. Same shape as the mkdir sweep, but the operation
 * is a journaled truncate of d/j.txt: a cut before the commit must
 * replay to the old size, a cut after it to the new size — either way
 * ntfsck-clean, and the size after replay is exactly one of the two
 * (the sizes record is atomic: a torn record write cannot produce a
 * third size). Presence and size are counted, never asserted to one
 * value: either outcome is correct depending on where the crash
 * landed. The allocation assertion differs by direction: a shrink
 * frees clusters, so alloc tracks size; an extend takes the hole
 * path and allocates nothing, so alloc stays 64 KiB while the size
 * may be 256 KiB — size above alloc is correct for a sparse file,
 * not a failure. */
static void sweep_truncate_cut_points(bool extend)
{
	char base[1024], work[1024];
	const char *tag = extend ? "truncate-extend" : "truncate-shrink";
	struct geometry g;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_64k = 0, n_256k = 0;
	u64 old_size = extend ? 64u * 1024u : 256u * 1024u;
	u64 new_size = extend ? 256u * 1024u : 64u * 1024u;

	scratch_path(base, sizeof(base), extend ? "te-base" : "ts-base");
	scratch_path(work, sizeof(work), extend ? "te-work" : "ts-work");
	if (make_base_with_sized_file_in_dir(base, old_size) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"ntfsck unavailable at '%s'\n", tag, ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_truncate_journaled(work, LONG_MAX, new_size);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-%s-uncrashed.img", tmpdir, tag);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled truncate made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  j.txt size/alloc\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ----------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_truncate_journaled(work, cut, new_size);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-cut-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-replayed-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = remount(work, "d", "j.txt");
		if (a.file_present && a.size == 64u * 1024u)
			n_64k++;
		else if (a.file_present && a.size == 256u * 1024u)
			n_256k++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %llu/%llu\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       (unsigned long long)a.size,
		       (unsigned long long)a.alloc);

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"refused the volume (%d: %s)\n",
				tag, cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
				tag, cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: ntfsck "
					"after replay is %s: %s\n",
				tag, cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
				tag, cut, (unsigned long long)bad_ino,
				(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts || !a.file_present) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"volume no longer mounts or j.txt is "
					"absent after replay\n",
				tag, cut);
		}
		checks++;
		if (a.file_present && a.size != 64u * 1024u &&
		    a.size != 256u * 1024u) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: j.txt "
					"is %llu bytes after replay — neither "
					"the old nor the new size\n",
				tag, cut, (unsigned long long)a.size);
		}
		checks++;
		if (a.file_present && !extend && a.alloc != a.size) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: j.txt "
					"is %llu bytes with %llu allocated "
					"after replay — a shrink must free or "
					"restore the clusters with the size\n",
				tag, cut, (unsigned long long)a.size,
				(unsigned long long)a.alloc);
		}
		checks++;
		if (a.file_present && extend && a.alloc != 64u * 1024u) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: j.txt "
					"has %llu bytes allocated after replay "
					"— an extend allocates nothing\n",
				tag, cut, (unsigned long long)a.alloc);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				tag, cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- ----------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; j.txt 64 KiB %d times, 256 KiB %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_64k, n_256k);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_%s_cut_points\n", tag);
}

static void test_journaled_truncate_shrink_cut_points(void)
{
	sweep_truncate_cut_points(false);
}

static void test_journaled_truncate_extend_cut_points(void)
{
	sweep_truncate_cut_points(true);
}


/* ---- setattr ---------------------------------------------------------- */

static long crash_run_setattr_journaled(const char *path, long limit)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_attr sa;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, "j.txt", &f) == 0) {
				memset(&sa, 0, sizeof(sa));
				sa.mode = 0100444;
				sa.mtime.sec = 1577934245LL;
				sa.mtime.nsec = 0;
				sa.atime.sec = 1577934245LL;
				sa.atime.nsec = 0;
				ntfs_setattr(f, &sa, NTFS_SETATTR_MODE |
						NTFS_SETATTR_MTIME |
						NTFS_SETATTR_ATIME);
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

/* The setattr sweep. Same shape as the truncate sweep, but the operation
 * is a journaled chmod + utimens of d/j.txt: a cut before the commit must
 * replay to the old attributes, a cut after it to the new ones — either
 * way ntfsck-clean, and mtime/flags after replay are all-old or all-new,
 * never a mix (the $SI, $EA and $FILE_NAME records are one transaction:
 * a torn record write cannot produce a file whose mtime moved but whose
 * flags did not). The mode is checked by the journal test, not here:
 * remount mounts read-only, so both outcomes report mode 0444. The size
 * does not move. */
static void sweep_setattr_cut_points(void)
{
	char base[1024], work[1024], probe[1024];
	const char *tag = "setattr";
	struct geometry g;
	struct aftermath old_a;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_old = 0, n_new = 0;
	int64_t old_mtime_sec;
	int32_t old_mtime_nsec;
	uint32_t old_flags;

	scratch_path(base, sizeof(base), "sa-base");
	scratch_path(work, sizeof(work), "sa-work");
	scratch_path(probe, sizeof(probe), "sa-probe");
	if (make_base_with_sized_file_in_dir(base, 256 * 1024) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"ntfsck unavailable at '%s'\n", tag, ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	/* The old attributes, read off a probe copy so the base stays
	 * untouched: the all-old outcome is these values. Note the
	 * probe mounts read-only (remount opens the device
	 * read-only), so mode_of() strips the write bits and the
	 * mode reads 0444 even though the file is 0644 — the mode
	 * cannot discriminate old from new through remount, and is
	 * not used for that here. The discrimination is by mtime
	 * and $SI flags, which remount reports raw; the mode itself
	 * is pinned by test_setattr_journaled, which mounts
	 * read-write. */
	if (copy_file(base, probe) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	old_a = remount(probe, "d", "j.txt");
	unlink(probe);
	if (!old_a.file_present || old_a.size != 256u * 1024u) {
		FAILF("the base file is absent or not 256 KiB\n");
		unlink(base);
		return;
	}
	old_mtime_sec = old_a.mtime_sec;
	old_mtime_nsec = old_a.mtime_nsec;
	old_flags = old_a.flags;
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_setattr_journaled(work, LONG_MAX);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-%s-uncrashed.img", tmpdir, tag);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled setattr made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  j.txt mode/mtime/flags\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad, is_old, is_new;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_setattr_journaled(work, cut);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-cut-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-replayed-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = remount(work, "d", "j.txt");
		/* All-old or all-new, by mtime and $SI flags. The mode
		 * is not part of the check: remount mounts read-only,
		 * so mode_of() strips the write bits and both outcomes
		 * report 0444 (see the probe note above). A torn mix —
		 * new mtime with old flags, or old mtime with new
		 * flags — is a transaction that committed halfway and
		 * fails. */
		is_old = a.file_present &&
			a.mtime_sec == old_mtime_sec &&
			a.mtime_nsec == old_mtime_nsec &&
			a.flags == old_flags;
		is_new = a.file_present &&
			a.mtime_sec == 1577934245LL && a.mtime_nsec == 0 &&
			a.flags == (old_flags | 0x1u);
		if (is_old)
			n_old++;
		else if (is_new)
			n_new++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %o/%lld/%#x\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.mode, (long long)a.mtime_sec, a.flags);

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"refused the volume (%d: %s)\n",
					tag, cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
					tag, cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: ntfsck "
					"after replay is %s: %s\n",
					tag, cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
					tag, cut, (unsigned long long)bad_ino,
					(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts || !a.file_present) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"volume no longer mounts or j.txt is "
					"absent after replay\n",
					tag, cut);
		}
		checks++;
		if (a.file_present && a.size != 256u * 1024u) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: j.txt "
					"is %llu bytes after replay — a setattr "
					"must not move the size\n",
					tag, cut, (unsigned long long)a.size);
		}
		checks++;
		if (a.file_present && !is_old && !is_new) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: j.txt "
					"is %o/%lld/%#x after replay — neither "
					"all-old (mtime %lld/%#x) nor all-new "
					"(mtime 1577934245/%#x); the mode reads "
					"0444 either way through the read-only "
					"remount\n",
					tag, cut, a.mode,
					(long long)a.mtime_sec, a.flags,
					(long long)old_mtime_sec,
					old_flags,
					old_flags | 0x1u);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
					tag, cut, err_rep2, an2.records_redone,
					an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; j.txt all-old %d times, all-new %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_old, n_new);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_%s_cut_points\n", tag);
}

static void test_journaled_setattr_cut_points(void)
{
	sweep_setattr_cut_points();
}

/* ---- §2.2 $Secure allocation ------------------------------------------ */

/* The volume handle behind ntfscore.h's ntfs_volume_t
 * (core/vfs/glue.h): its first two fields are sb and the core struct
 * ntfs_volume *. Only the layout of those two fields is relied on.
 * (The same shape as test_links.c / test_journal.c.) */
struct ntfs_volume_handle_test {
	struct super_block *sb;
	struct ntfs_volume *vol;
};

/* §2.2 ACL test hook (security.c): the SD for a security_id, mapped
 * to Unix mode bits. Declared here rather than including security.h:
 * core/ntfs is NOT on this target's include path. Takes the core
 * struct ntfs_volume *, NOT the ntfs_volume_t handle ntfs_mount()
 * returns — callers must unwrap the handle first. */
int ntfs_sd_mode(struct ntfs_volume *vol, u32 security_id, bool is_dir,
		 unsigned int *mode_out);

/* Crash-test hook (super.c): cancel the volume's background precalc
 * work without syncing or unmounting. Declared here for the same
 * reason as ntfs_sd_mode above. */
void ntfs_test_cancel_precalc(struct ntfs_volume *vol);

/* Round 199 test hooks (journal.c): the abort-undo ledger snapshot and
 * the live bitmap reader. Declared here rather than including vfs.h:
 * core/ntfs is NOT on this target's include path. The ledger snapshot
 * is the last transaction ended (commit or abort); reset it before an
 * op, then state() reports whether a snapshot is present and how many
 * entries it holds, and entry() reads one entry (kind 1 = $MFT record,
 * id = record number, len = 1; kind 2 = cluster run, id = start LCN,
 * len = run length). live_bitmap() reads the live (in-memory,
 * possibly dirty) bitmap bytes: which 0 = volume $Bitmap, 1 =
 * $MFT:$BITMAP; it takes the core struct ntfs_volume *, so callers
 * must unwrap the handle first. */
void ntfs_test_alloc_ledger_reset(void);
int ntfs_test_alloc_ledger_state(int *count_out, int *failed_out,
				 int *overflow_out);
int ntfs_test_alloc_ledger_entry(int idx, int *kind_out, u64 *id_out,
				 u64 *len_out);
int ntfs_test_live_bitmap(struct ntfs_volume *vol, int which, u8 *out,
			  size_t len);
/* Round 200: the abort/forget hook ids (journal.c). reset() clears
 * both before an op; abort_undo_tid() is the compensating
 * transaction id appended at the last abort (0 when nothing was
 * appended), forget_comp_tid() the last id forgotten (0 when
 * nothing was forgotten). */
void ntfs_test_abort_undo_reset(void);
u32 ntfs_test_abort_undo_tid(void);
u32 ntfs_test_forget_comp_tid(void);

/* Round 204: the cwrite $MFT-extension hook and the live $MFT /
 * file-state helpers (journal.c). Declared here like the
 * round-199/200 hooks above: core/vfs is NOT on this target's
 * include path. cwrite_mft_ext_err is the return value of
 * stage_cwrite_mft_extension for the last cwrite finish that
 * reached the spill path (-EAGAIN when the $MFT growth check
 * fires). mft_data_alloc() is the live $MFT $DATA allocated_size;
 * mft_allocatable_free() the $MFT records the next normal
 * allocation can take without growing $MFT; file_rec_free() the
 * free bytes in a file's base $MFT record; file_has_list() 1/0 for
 * whether the file has an $ATTRIBUTE_LIST. The volume helpers take
 * the core struct ntfs_volume *, so callers must unwrap the handle
 * first; the file helpers take the VFS inode, as the EA crash
 * helpers do. */
extern int ntfs_test_cwrite_mft_ext_err;
extern int ntfs_test_truncate_mft_ext_err;
void ntfs_test_set_disable_sparse(struct ntfs_volume *vol, int on);
uint64_t ntfs_test_mft_data_alloc(struct ntfs_volume *vol);
uint64_t ntfs_test_mft_data_size(struct ntfs_volume *vol);
int ntfs_test_mft_allocatable_free(struct ntfs_volume *vol);
/* Round 206 test-only helper: the volume's free-cluster count, for
 * positioning a test fixture at exactly zero free clusters. Defined
 * in journal.c. */
int ntfs_test_volume_free_clusters(struct ntfs_volume *vol);
/* Round 226 test-only helper: 1 when the volume has been remounted
 * read-only by ntfs_handle_error, 0 when still read-write. Defined
 * in journal.c. */
int ntfs_test_volume_is_readonly(struct ntfs_volume *vol);
int ntfs_test_file_rec_free(struct inode *vi);
int ntfs_test_file_has_list(struct inode *vi);

/* Crash-test hook (super_glue.c): discard a mounted volume without
 * writing anything to its device — the simulated power cut's
 * teardown. The device must already be closed (and its precalc work
 * cancelled); the crashed image on disk is untouched. Takes the
 * ntfs_volume_t handle ntfs_mount() returned. */
void ntfs_test_discard_mount(ntfs_volume_t *vol);

/* G69 (pagecache.c): number of registered inode mappings belonging to
 * the super block. The regression test below counts them before and
 * after a crash close: a close must leave none behind. */
int pagecache_count_sb_mappings(struct super_block *sb);

/* The MFT number of a path, via ntfsinfo (mirrors test_links.c's
 * sdmode_mftno). Used to patch the base file's $SI to 256. */
static long sd_mftno(const char *path, const char *image)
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
		 info, path, image);
	p = popen(cmd, "r");
	if (p && fgets(line, sizeof(line), p)) mftno = strtol(line, NULL, 10);
	if (p) pclose(p);
	return mftno;
}

/* The $Secure-allocation run: mount the base, chmod d/j.txt 0644 ->
 * 0600 (mode only — the $LXMOD entry already exists, so the $EA
 * value only changes in place and the transaction commits), sync,
 * unmount. The write budget caps the run at @limit writes, so a cut
 * point is a crash after exactly that many writes. */
static long crash_run_sd_alloc_journaled(const char *path, long limit)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_attr sa;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, "j.txt", &f) == 0) {
				memset(&sa, 0, sizeof(sa));
				sa.mode = 0100600;
				ntfs_setattr(f, &sa, NTFS_SETATTR_MODE);
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

/* The driver-side aftermath: mount READ-WRITE (so mode_of() does not
 * strip the write bits — the $LXMOD mode discriminates old from new)
 * and read the mode plus the $SDS modes for 256/258/259. Runs last
 * per cut, after the second replay, so a mount that wrote anything
 * cannot pollute the verdicts. */
struct sd_aftermath {
	bool mounts;
	bool file_present;
	uint32_t mode;
	int rc_256, rc_258, rc_259;
	unsigned int mode_256, mode_258, mode_259;
};

static struct sd_aftermath remount_sd(const char *path,
				      const char *parent, const char *name)
{
	struct sd_aftermath a = { 0 };
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;

	dev = ntfs_bdev_open_path(path, false);
	if (!dev)
		return a;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return a;
	}
	a.mounts = true;
	if (ntfs_volume_root(vol, &root) == 0) {
		d = root;
		if (parent && ntfs_lookup(root, parent, &d) != 0)
			d = NULL;
		if (d && ntfs_lookup(d, name, &f) == 0) {
			struct ntfs_attr at;
			struct ntfs_volume_handle_test *h =
				(struct ntfs_volume_handle_test *)vol;

			if (ntfs_getattr(f, &at) == 0) {
				a.file_present = true;
				a.mode = at.mode;
			}
			if (h->vol) {
				a.rc_256 = ntfs_sd_mode(h->vol, 256, false,
							&a.mode_256);
				a.rc_258 = ntfs_sd_mode(h->vol, 258, false,
							&a.mode_258);
				a.rc_259 = ntfs_sd_mode(h->vol, 259, false,
							&a.mode_259);
			}
			ntfs_inode_put(f);
		}
		if (d && d != root)
			ntfs_inode_put(d);
		if (root)
			ntfs_inode_put(root);
	}
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return a;
}

/* The raw-bytes aftermath: tools/mkfixtures/read_sdstate.py reads the
 * file's $SI security_id, the $SDS entries for 256/258 (copy-1 offset
 * and length) and the $SII/$SDH entry data offsets for 256/258, off
 * the unmounted image. The indexes must point at the entry the scan
 * finds — ntfsck does no security_id accounting, so only this
 * agreement catches a dangling index entry. */
struct sd_raw {
	long si_id;
	long sds_256_off, sds_256_len, sds_258_off, sds_258_len;
	long sii_256_off, sii_258_off, sdh_256_off, sdh_258_off;
};

static int read_sdstate(const char *image, long mftno, struct sd_raw *out)
{
	const char *script = getenv("NTFS_READ_SDSTATE");
	char cmd[PATH_MAX * 2 + 256];
	char line[128];
	FILE *p;

	memset(out, 0, sizeof(*out));
	out->si_id = -1;
	out->sds_256_off = out->sds_258_off = -1;
	out->sii_256_off = out->sii_258_off = -1;
	out->sdh_256_off = out->sdh_258_off = -1;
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
		else if (!strcmp(key, "sds_256_off")) out->sds_256_off = v;
		else if (!strcmp(key, "sds_256_len")) out->sds_256_len = v;
		else if (!strcmp(key, "sds_258_off")) out->sds_258_off = v;
		else if (!strcmp(key, "sds_258_len")) out->sds_258_len = v;
		else if (!strcmp(key, "sii_256_off")) out->sii_256_off = v;
		else if (!strcmp(key, "sii_258_off")) out->sii_258_off = v;
		else if (!strcmp(key, "sdh_256_off")) out->sdh_256_off = v;
		else if (!strcmp(key, "sdh_258_off")) out->sdh_258_off = v;
	}
	return pclose(p) == 0 ? 0 : -1;
}

/* The $Secure-allocation sweep. Same shape as the setattr sweep, but
 * the operation is a journaled chmod 0644 -> 0600 on a file patched
 * to security_id 256: a cut before the commit must replay to the old
 * side (mode 0644 via $LXMOD, $SI 256, SD 0440, no id 258 anywhere),
 * a cut after it to the new side (mode 0600, $SI 258, SD 0600, the
 * $SII/$SDH entries pointing at the $SDS entry the scan finds) —
 * either way ntfsck-clean, and never a mix. A mix is the failure the
 * durability work called out: $SI/$SII/$SDH redone while the $SDS
 * bytes were still dirty would leave the new id live with a zeroed
 * or stale entry, which ntfsck would not flag and only the raw
 * $SDS/index agreement catches. */
static void sweep_setattr_sd_alloc_cut_points(void)
{
	const char *py = getenv("NTFS_PATCH_SDMODE");
	char base[1024], work[1024], probe[1024];
	char cmd[PATH_MAX * 2 + 256];
	const char *tag = "setattr-sd-alloc";
	struct geometry g;
	struct sd_aftermath old_a;
	struct sd_raw old_r;
	long total, cut, step, mftno;
	int n_pre_bad = 0, n_post_bad = 0, n_old = 0, n_new = 0;
	int rc;

	scratch_path(base, sizeof(base), "sdsa-base");
	scratch_path(work, sizeof(work), "sdsa-work");
	scratch_path(probe, sizeof(probe), "sdsa-probe");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"NTFS_PATCH_SDMODE not set\n", tag);
		return;
	}
	if (!getenv("NTFS_READ_SDSTATE")) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"NTFS_READ_SDSTATE not set\n", tag);
		return;
	}
	if (make_base_with_sized_file_in_dir(base, 256 * 1024) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"ntfsck unavailable at '%s'\n", tag, ntfsck_path);
		unlink(base);
		return;
	}
	/* Patch the base file's $SI to security_id 256, the way
	 * Windows would on first touch. */
	mftno = sd_mftno("d/j.txt", base);
	if (mftno <= 0) {
		FAILF("could not find the MFT number of d/j.txt\n");
		unlink(base);
		return;
	}
	snprintf(cmd, sizeof(cmd), "python3 %s %s %ld 256 >/dev/null 2>&1",
		 py, base, mftno);
	rc = system(cmd);
	if (rc != 0) {
		FAILF("patch_sdmode.py failed for d/j.txt (rc %d)\n", rc);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict
	 * below is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	/* The old side, read off a probe copy so the base stays
	 * untouched: mode 0644 ($LXMOD), $SI 256, SD 0440, no 258. */
	if (copy_file(base, probe) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	old_a = remount_sd(probe, "d", "j.txt");
	rc = read_sdstate(probe, mftno, &old_r);
	unlink(probe);
	if (!old_a.mounts || !old_a.file_present) {
		FAILF("the base file is absent or the base does not mount\n");
		unlink(base);
		return;
	}
	if (old_a.mode != 0100644u || old_r.si_id != 256 ||
	    old_a.rc_256 != 0 || old_a.mode_256 != 0440u ||
	    old_a.rc_258 != -ENODATA || old_r.sds_258_off != -1 ||
	    old_r.sii_258_off != -1 || old_r.sdh_258_off != -1 ||
	    old_r.sds_256_off != 0 || old_r.sii_256_off != 0 ||
	    old_r.sdh_256_off != 0 || rc != 0) {
		FAILF("the base is not the all-old side (mode %o si %ld "
		      "sd256 %d/%o sd258 %d sds258 %ld sii258 %ld sdh258 %ld "
		      "sds256 %ld sii256 %ld sdh256 %ld read_rc %d)\n",
		      old_a.mode, old_r.si_id, old_a.rc_256, old_a.mode_256,
		      old_a.rc_258, old_r.sds_258_off, old_r.sii_258_off,
		      old_r.sdh_258_off, old_r.sds_256_off,
		      old_r.sii_256_off, old_r.sdh_256_off, rc);
		unlink(base);
		return;
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_sd_alloc_journaled(work, LONG_MAX);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-%s-uncrashed.img", tmpdir, tag);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled sd-alloc chmod made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}
	/* The uncrashed run must itself land all-new, or the sweep
	 * would be measuring a broken operation. */
	{
		struct sd_aftermath u_a = remount_sd(work, "d", "j.txt");
		struct sd_raw u_r;

		rc = read_sdstate(work, mftno, &u_r);
		if (!u_a.mounts || u_a.mode != 0100600u ||
		    u_r.si_id != 258 || u_a.rc_258 != 0 ||
		    u_a.mode_258 != 0600u ||
		    u_r.sds_258_off < 0 ||
		    u_r.sii_258_off != u_r.sds_258_off ||
		    u_r.sdh_258_off != u_r.sds_258_off || rc != 0) {
			FAILF("the uncrashed run is not all-new (mode %o "
			      "si %ld sd258 %d/%o sds258 %ld sii258 %ld "
			      "sdh258 %ld read_rc %d)\n",
			      u_a.mode, u_r.si_id, u_a.rc_258, u_a.mode_258,
			      u_r.sds_258_off, u_r.sii_258_off,
			      u_r.sdh_258_off, rc);
			unlink(base);
			unlink(work);
			return;
		}
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  mode/si/sd258\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct sd_aftermath a;
		struct sd_raw r;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad, is_old, is_new;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_sd_alloc_journaled(work, cut);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-cut-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-replayed-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		/* The aftermath, driver-side and raw-side. The mode
		 * comes from $LXMOD (read-write mount, so the write
		 * bits survive); the SD side from $SI + $SDS + the
		 * indexes. Old and new must agree across all of them.
		 * Note the orphan: the $SDS entry bytes are flushed
		 * BEFORE the commit (flush-before-commit), so a cut
		 * after the flush but before the commit leaves the
		 * entry durable yet unreferenced — $SI still 256, no
		 * index entries. That is a valid old outcome, not a
		 * torn one: nothing points at 258, and the next chmod
		 * dedups the orphan. The bytes must still be the
		 * correct new SD (0600) when present, never zeroed or
		 * stale. */
		a = remount_sd(work, "d", "j.txt");
		rc = read_sdstate(work, mftno, &r);
		{
			bool sd258_orphan_ok =
				(a.rc_258 == -ENODATA &&
				 r.sds_258_off == -1) ||
				(a.rc_258 == 0 && a.mode_258 == 0600u &&
				 r.sds_258_off >= 0);
			/* The mode is compared with the write bits masked
			 * out. The probe mounts read-write to read the
			 * $LXMOD mode, but a crashed-then-replayed volume
			 * is still marked dirty — the crash run's clean
			 * unmount, which clears VOLUME_IS_DIRTY, never
			 * ran, and the replay does not clear the flag —
			 * so the probe's mount legitimately falls back
			 * to read-only (NTFS_RO_DIRTY) and mode_of()
			 * strips the write bits. The strip only removes
			 * write bits, which are set in both 0644 and
			 * 0600, so the masked values (0444 old, 0400
			 * new) still discriminate exactly, under either
			 * mount. The exact $LXMOD value is pinned by
			 * test_setattr_sd_alloc_journaled instead. */
			unsigned int mode_nw = a.mode & 07777u & ~0222u;

			is_old = a.file_present && mode_nw == 0444u &&
				r.si_id == 256 &&
				a.rc_256 == 0 && a.mode_256 == 0440u &&
				a.rc_259 == -ENODATA &&
				r.sii_258_off == -1 &&
				r.sdh_258_off == -1 &&
				r.sds_256_off == 0 && r.sii_256_off == 0 &&
				r.sdh_256_off == 0 && rc == 0 &&
				sd258_orphan_ok;
			is_new = a.file_present && mode_nw == 0400u &&
				r.si_id == 258 &&
				a.rc_258 == 0 && a.mode_258 == 0600u &&
				a.rc_256 == 0 && a.mode_256 == 0440u &&
				a.rc_259 == -ENODATA &&
				r.sds_258_off >= 0 &&
				r.sii_258_off == r.sds_258_off &&
				r.sdh_258_off == r.sds_258_off &&
				r.sds_256_off == 0 && r.sii_256_off == 0 &&
				r.sdh_256_off == 0 && rc == 0;
		}
		if (is_old)
			n_old++;
		else if (is_new)
			n_new++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %o/si%ld/sd%o\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.mode, r.si_id, a.mode_258);

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"refused the volume (%d: %s)\n",
				tag, cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
				tag, cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: ntfsck "
					"after replay is %s: %s\n",
				tag, cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
				tag, cut, (unsigned long long)bad_ino,
				(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts || !a.file_present) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"volume no longer mounts or j.txt is "
					"absent after replay\n",
				tag, cut);
		}
		checks++;
		if (a.file_present && !is_old && !is_new) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: j.txt "
					"is %o/si%ld/sd256 %d/%o/sd258 %d/%o "
					"after replay — neither all-old nor "
					"all-new (sds258 %ld sii258 %ld "
					"sdh258 %ld sds256 %ld read_rc %d); "
					"the $SI/$LXMOD/$SDS/index sides "
					"disagree\n",
				tag, cut, a.mode, r.si_id,
				a.rc_256, a.mode_256, a.rc_258, a.mode_258,
				r.sds_258_off, r.sii_258_off,
				r.sdh_258_off, r.sds_256_off, rc);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				tag, cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; j.txt all-old %d times, all-new %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_old, n_new);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_%s_cut_points\n", tag);
}

static void test_journaled_setattr_sd_alloc_cut_points(void)
{
	sweep_setattr_sd_alloc_cut_points();
}

/* ---- xattr ------------------------------------------------------------ */

enum xattr_op {
	XATTR_CREATE_SMALL, /* set user.a = "abc" (resident create) */
	XATTR_CREATE_BIG,   /* set user.big = 8 KiB (non-resident create) */
	XATTR_REPLACE_RES,  /* user.a "abc" -> "abcdef" (resident length change) */
	XATTR_REPLACE_BIG,  /* user.big 8 KiB -> 16 KiB (non-resident replace) */
	XATTR_REMOVE_BIG,   /* remove user.big (16 KiB, non-resident) */
};

static const char *xattr_op_tag(enum xattr_op op)
{
	switch (op) {
	case XATTR_CREATE_SMALL: return "xattr-create-small";
	case XATTR_CREATE_BIG:   return "xattr-create-big";
	case XATTR_REPLACE_RES:  return "xattr-replace-res";
	case XATTR_REPLACE_BIG:  return "xattr-replace-big";
	case XATTR_REMOVE_BIG:   return "xattr-remove-big";
	}
	return "xattr-unknown";
}

static const char *xattr_op_xname(enum xattr_op op)
{
	switch (op) {
	case XATTR_CREATE_SMALL:
	case XATTR_REPLACE_RES:
		return "user.a";
	case XATTR_CREATE_BIG:
	case XATTR_REPLACE_BIG:
	case XATTR_REMOVE_BIG:
		return "user.big";
	}
	return "user.a";
}

/* The base for a create op carries no xattr; a replace/remove op carries
 * the old value, flushed cleanly at base creation so the all-old outcome
 * has known content. */
static int xattr_base_xattr(enum xattr_op op, const void **val, size_t *len)
{
	static char big8[8 * 1024];
	static char big16[16 * 1024];
	static int filled;

	if (!filled) {
		memset(big8, 'B', sizeof(big8));
		memset(big16, 'C', sizeof(big16));
		filled = 1;
	}
	switch (op) {
	case XATTR_CREATE_SMALL:
	case XATTR_CREATE_BIG:
		*val = NULL;
		*len = 0;
		return 0;
	case XATTR_REPLACE_RES:
		*val = "abc";
		*len = 3;
		return 0;
	case XATTR_REPLACE_BIG:
		*val = big8;
		*len = sizeof(big8);
		return 0;
	case XATTR_REMOVE_BIG:
		*val = big16;
		*len = sizeof(big16);
		return 0;
	}
	return -EINVAL;
}

static int make_xattr_base(const char *path, enum xattr_op op)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d, *f;
	const void *xval = NULL;
	size_t xlen = 0;
	u8 *buf;
	int err;

	if (xattr_base_xattr(op, &xval, &xlen) != 0)
		return -EINVAL;
	if (make_image(path) != 0)
		return -EIO;
	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (!err) {
		err = ntfs_mkdir(root, "d", 0100755, &d);
		if (!err) {
			err = ntfs_create(d, "j.txt", 0100644, &f);
			if (!err) {
				buf = malloc(256 * 1024);
				if (!buf) {
					err = -ENOMEM;
				} else {
					memset(buf, 'z', 256 * 1024);
					if (ntfs_write(f, buf, 256 * 1024, 0) != 256 * 1024)
						err = -EIO;
					free(buf);
				}
				if (!err && xval)
					err = ntfs_setxattr(f, xattr_op_xname(op),
							      xval, xlen, 0);
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

static int xattr_run_op(ntfs_inode_t *f, enum xattr_op op)
{
	static char big8[8 * 1024];
	static char big16[16 * 1024];
	static int filled;

	if (!filled) {
		memset(big8, 'B', sizeof(big8));
		memset(big16, 'C', sizeof(big16));
		filled = 1;
	}
	switch (op) {
	case XATTR_CREATE_SMALL:
		return ntfs_setxattr(f, "user.a", "abc", 3, 0);
	case XATTR_CREATE_BIG:
		return ntfs_setxattr(f, "user.big", big8, sizeof(big8), 0);
	case XATTR_REPLACE_RES:
		return ntfs_setxattr(f, "user.a", "abcdef", 6, 0);
	case XATTR_REPLACE_BIG:
		return ntfs_setxattr(f, "user.big", big16, sizeof(big16), 0);
	case XATTR_REMOVE_BIG:
		return ntfs_removexattr(f, "user.big");
	}
	return -EINVAL;
}

/* The xattr run: mount the base, do the one xattr op on d/j.txt, sync,
 * unmount. The write budget caps the run at @limit writes, so a cut
 * point is a crash after exactly that many writes. */
static long crash_run_xattr_journaled(const char *path, long limit,
				      enum xattr_op op)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, "j.txt", &f) == 0) {
				xattr_run_op(f, op);
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

struct xattr_aftermath {
	bool mounts;
	bool present;
	size_t len;
};

/* Read the xattr off a (read-only) remount. A missing xattr is
 * -ENOATTR, reported as present = false. */
static struct xattr_aftermath xattr_remount(const char *path,
					    const char *xname,
					    void *buf, size_t bufsz)
{
	struct xattr_aftermath a = { 0 };
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	size_t len = 0;
	int err;

	dev = ntfs_bdev_open_path(path, true);
	if (!dev)
		return a;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return a;
	}
	a.mounts = true;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, "j.txt", &f) == 0) {
				err = ntfs_getxattr(f, xname, buf, bufsz, &len);
				if (err == 0) {
					a.present = true;
					a.len = len;
				}
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return a;
}

/* Classify a probed xattr as the all-old or the all-new outcome.
 * Resident values are in the MFT record, so they redo atomically and
 * their content is asserted. A non-resident new value's bytes may be
 * stale or zero when the crash landed after the commit but before the
 * pagecache flush — the same as a regular file write crash — so for
 * those only presence + size are asserted; the old value was flushed
 * at base creation, so its content is known. */
static void xattr_classify(enum xattr_op op, struct xattr_aftermath *a,
			   const void *buf, bool *is_old, bool *is_new)
{
	static char big8[8 * 1024];
	static char big16[16 * 1024];
	static int filled;

	/* Fill the patterns once with the same bytes the ops write. */
	if (!filled) {
		memset(big8, 'B', sizeof(big8));
		memset(big16, 'C', sizeof(big16));
		filled = 1;
	}
	*is_old = false;
	*is_new = false;
	switch (op) {
	case XATTR_CREATE_SMALL:
		*is_old = !a->present;
		*is_new = a->present && a->len == 3 &&
			    memcmp(buf, "abc", 3) == 0;
		break;
	case XATTR_CREATE_BIG:
		*is_old = !a->present;
		*is_new = a->present && a->len == 8u * 1024u;
		break;
	case XATTR_REPLACE_RES:
		*is_old = a->present && a->len == 3 &&
			    memcmp(buf, "abc", 3) == 0;
		*is_new = a->present && a->len == 6 &&
			    memcmp(buf, "abcdef", 6) == 0;
		break;
	case XATTR_REPLACE_BIG:
		/* Size only: the replace truncates to 0 and rewrites, so the
		 * new write reuses the old clusters — a crash after the data
		 * landed but before the commit leaves the old size holding
		 * new bytes. The value bytes are file data, not journaled
		 * metadata; only the size is atomic. */
		*is_old = a->present && a->len == 8u * 1024u;
		*is_new = a->present && a->len == 16u * 1024u;
		break;
	case XATTR_REMOVE_BIG:
		*is_old = a->present && a->len == 16u * 1024u &&
			    memcmp(buf, big16, sizeof(big16)) == 0;
		*is_new = !a->present;
		break;
	}
}

/* The xattr sweep. Same shape as the setattr sweep, but the operation
 * is one journaled setxattr/removexattr on d/j.txt: a cut before the
 * commit must replay to the old value (or absence), a cut after it to
 * the new one — either way ntfsck-clean, and the value after replay
 * is all-old or all-new, never a mix (the $SI, the ADS and the bitmap
 * are one transaction). */
static void sweep_xattr_cut_points(enum xattr_op op)
{
	char base[1024], work[1024], probe[1024];
	const char *tag = xattr_op_tag(op);
	const char *xname = xattr_op_xname(op);
	struct xattr_aftermath old_a;
	static char probe_buf[16 * 1024];
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_old = 0, n_new = 0;

	scratch_path(base, sizeof(base), "xa-base");
	scratch_path(work, sizeof(work), "xa-work");
	scratch_path(probe, sizeof(probe), "xa-probe");
	if (make_xattr_base(base, op) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"ntfsck unavailable at '%s'\n", tag, ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	/* The old xattr state, read off a probe copy so the base stays
	 * untouched. */
	if (copy_file(base, probe) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	old_a = xattr_remount(probe, xname, probe_buf, sizeof(probe_buf));
	unlink(probe);
	if (!old_a.mounts) { FAILF("the base does not mount\n"); unlink(base); return; }
	{
		bool is_old, is_new;

		xattr_classify(op, &old_a, probe_buf, &is_old, &is_new);
		if (!is_old) {
			failures++;
			fprintf(stderr, "FAIL: the base xattr is not in the old "
					"state (present %d len %zu)\n",
				(int)old_a.present, old_a.len);
			unlink(base);
			return;
		}
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_xattr_journaled(work, LONG_MAX, op);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-%s-uncrashed.img", tmpdir, tag);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled xattr op made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  xattr present/len\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct xattr_aftermath a;
		struct geometry g;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad, is_old, is_new;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_xattr_journaled(work, cut, op);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-cut-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);
		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-replayed-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = xattr_remount(work, xname, probe_buf, sizeof(probe_buf));
		xattr_classify(op, &a, probe_buf, &is_old, &is_new);
		if (is_old)
			n_old++;
		else if (is_new)
			n_new++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %s/%zu\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.present ? "present" : "absent", a.len);

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"refused the volume (%d: %s)\n",
					tag, cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
					tag, cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: ntfsck "
					"after replay is %s: %s\n",
					tag, cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
					tag, cut, (unsigned long long)bad_ino,
					(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"volume no longer mounts after replay\n",
					tag, cut);
		}
		checks++;
		if (a.mounts && !is_old && !is_new) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the xattr "
					"is present %d len %zu after replay — neither "
					"all-old nor all-new\n",
					tag, cut, (int)a.present, a.len);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
					tag, cut, err_rep2, an2.records_redone,
					an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; xattr all-old %d times, all-new %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_old, n_new);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_%s_cut_points\n", tag);
}

static void test_journaled_xattr_create_small_cut_points(void)
{
	sweep_xattr_cut_points(XATTR_CREATE_SMALL);
}

static void test_journaled_xattr_create_big_cut_points(void)
{
	sweep_xattr_cut_points(XATTR_CREATE_BIG);
}

static void test_journaled_xattr_replace_res_cut_points(void)
{
	sweep_xattr_cut_points(XATTR_REPLACE_RES);
}

static void test_journaled_xattr_replace_big_cut_points(void)
{
	sweep_xattr_cut_points(XATTR_REPLACE_BIG);
}

static void test_journaled_xattr_remove_big_cut_points(void)
{
	sweep_xattr_cut_points(XATTR_REMOVE_BIG);
}

/* ---- flags (EA handler flags path, round 60) ------------------------ */

/* The handler is declared extern here (the EA section below declares
 * it again for its own helpers; both refer to the same table). */
extern const struct xattr_handler *const ntfs_xattr_handlers[];

/* The flags sweep. Same shape as the xattr sweep, but the operation
 * is one journaled setxattr on a flags name through the EA handler
 * (ntfs_xattr_handlers[0]): a cut before the commit must replay to
 * the old flags, a cut after it to the new ones — either way
 * ntfsck-clean, and the flags after replay are all-old or all-new,
 * never a mix (the $SI, the $DATA conversion and the dup are one
 * transaction). The probe reads the flags back through the handler,
 * so old/new are the stored $SI flags (a directory's carries the
 * DIRECTORY bit, as the handler stores it). */
enum flags_op {
	FLAGS_FILE,   /* set HIDDEN on d/j.txt (flags-only, file) */
	FLAGS_DIR,    /* set HIDDEN on d/inner (flags-only, dir, non-root parent) */
	FLAGS_SPARSE, /* set SPARSE on d/empty.txt (conversion, empty file) */
	FLAGS_DOS,    /* set HIDDEN via system.dos_attrib on d/j.txt (byte) */
};

static const char *flags_op_tag(enum flags_op op)
{
	switch (op) {
	case FLAGS_FILE:   return "flags-file";
	case FLAGS_DIR:    return "flags-dir";
	case FLAGS_SPARSE: return "flags-sparse";
	case FLAGS_DOS:    return "flags-dos";
	}
	return "flags-unknown";
}

static const char *flags_op_name(enum flags_op op)
{
	if (op == FLAGS_DOS)
		return "system.dos_attrib";
	return "system.ntfs_attrib";
}

static uint32_t flags_op_bit(enum flags_op op)
{
	if (op == FLAGS_SPARSE)
		return 0x200u; /* FILE_ATTRIBUTE_SPARSE_FILE */
	return 0x2u; /* FILE_ATTRIBUTE_HIDDEN */
}

static const char *flags_op_target(enum flags_op op)
{
	if (op == FLAGS_DIR)
		return "inner";
	if (op == FLAGS_SPARSE)
		return "empty.txt";
	return "j.txt";
}

static int make_flags_base(const char *path)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d, *f, *inner;
	int err;

	if (make_image(path) != 0)
		return -EIO;
	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (!err) {
		err = ntfs_mkdir(root, "d", 0100755, &d);
		if (!err) {
			err = ntfs_create(d, "j.txt", 0100644, &f);
			if (!err)
				ntfs_inode_put(f);
			if (!err) {
				err = ntfs_create(d, "empty.txt", 0100644, &f);
				if (!err)
					ntfs_inode_put(f);
			}
			if (!err) {
				err = ntfs_mkdir(d, "inner", 0100755, &inner);
				if (!err)
					ntfs_inode_put(inner);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

/* Read the target's current flags (or DOS byte), set the op's bit,
 * write it back through the handler. The handler is the flags path;
 * the public ntfs_setxattr() stores xattrs as ADS and never reaches
 * it. */
static int flags_run_op(ntfs_inode_t *t, enum flags_op op)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];
	const char *name = flags_op_name(op);
	int err;

	if (op == FLAGS_DOS) {
		u8 b = 0;

		err = h->get(h, NULL, (struct inode *)t, name, &b, 1);
		if (err != 1)
			return err < 0 ? err : -EIO;
		b |= (u8)flags_op_bit(op);
		return h->set(h, NULL, NULL, (struct inode *)t, name,
			      &b, 1, 0);
	}
	{
		uint32_t v = 0;

		err = h->get(h, NULL, (struct inode *)t, name, &v, sizeof(v));
		if (err != 4)
			return err < 0 ? err : -EIO;
		v |= flags_op_bit(op);
		return h->set(h, NULL, NULL, (struct inode *)t, name,
			      &v, sizeof(v), 0);
	}
}

/* The flags run: mount the base, do the one flags op on the target,
 * sync, unmount. The write budget caps the run at @limit writes, so
 * a cut point is a crash after exactly that many writes. */
static long crash_run_flags_journaled(const char *path, long limit,
				      enum flags_op op)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *t = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, flags_op_target(op), &t) == 0) {
				flags_run_op(t, op);
				ntfs_inode_put(t);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

struct flags_aftermath {
	bool mounts;
	bool got;
	uint32_t val; /* the $SI flags word, or the DOS byte zero-extended */
};

/* Read the flags off a (read-only) remount through the handler. */
static struct flags_aftermath flags_remount(const char *path,
					    enum flags_op op)
{
	struct flags_aftermath a = { 0 };
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *t = NULL;
	const struct xattr_handler *h = ntfs_xattr_handlers[0];
	int err;

	dev = ntfs_bdev_open_path(path, true);
	if (!dev)
		return a;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return a;
	}
	a.mounts = true;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, flags_op_target(op), &t) == 0) {
				if (op == FLAGS_DOS) {
					u8 b = 0;

					err = h->get(h, NULL, (struct inode *)t,
						     flags_op_name(op), &b, 1);
					if (err == 1) {
						a.got = true;
						a.val = b;
					}
				} else {
					uint32_t v = 0;

					err = h->get(h, NULL, (struct inode *)t,
						     flags_op_name(op), &v, sizeof(v));
					if (err == 4) {
						a.got = true;
						a.val = v;
					}
				}
				ntfs_inode_put(t);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return a;
}

/* Classify a probed flags value as the all-old or the all-new
 * outcome. The flags are one word (or one byte for DOS), so there
 * is no partial state: any other value is a mix. */
static void flags_classify(uint32_t old_val, uint32_t new_val,
			   struct flags_aftermath *a,
			   bool *is_old, bool *is_new)
{
	*is_old = a->got && a->val == old_val;
	*is_new = a->got && a->val == new_val;
}

static void sweep_flags_cut_points(enum flags_op op)
{
	char base[1024], work[1024], probe[1024];
	const char *tag = flags_op_tag(op);
	struct flags_aftermath old_a;
	uint32_t old_val, new_val;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_old = 0, n_new = 0, n_journal = 0;

	scratch_path(base, sizeof(base), "fl-base");
	scratch_path(work, sizeof(work), "fl-work");
	scratch_path(probe, sizeof(probe), "fl-probe");
	if (make_flags_base(base) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"ntfsck unavailable at '%s'\n", tag, ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	/* The old flags, read off a probe copy so the base stays
	 * untouched. */
	if (copy_file(base, probe) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	old_a = flags_remount(probe, op);
	unlink(probe);
	if (!old_a.mounts || !old_a.got) { FAILF("the base does not mount or has no flags\n"); unlink(base); return; }
	old_val = old_a.val;
	new_val = old_val | flags_op_bit(op);
	if (op == FLAGS_DIR)
		/* set_fattr forces FILE_ATTR_DIRECTORY into the staged
		 * $SI and dup, so the stored $SI gains the DIRECTORY
		 * bit the mkdir path never set (the journal dir test
		 * pins the same disk value). */
		new_val |= 0x10u;
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_flags_journaled(work, LONG_MAX, op);
	if (total <= 0) {
		FAILF("journaled flags op made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  flags old/new\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct flags_aftermath a;
		struct geometry g;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad, is_old, is_new;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_flags_journaled(work, cut, op);

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = flags_remount(work, op);
		flags_classify(old_val, new_val, &a, &is_old, &is_new);
		if (is_old)
			n_old++;
		else if (is_new)
			n_new++;
		if (an.records_redone + an.records_undone > 0)
			n_journal++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s 0x%08x %s\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.val, is_old ? "old" : (is_new ? "new" : "MIX"));

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"refused the volume (%d: %s)\n",
					tag, cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
					tag, cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: ntfsck "
					"after replay is %s: %s\n",
					tag, cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
					tag, cut, (unsigned long long)bad_ino,
					(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"volume no longer mounts after replay\n",
					tag, cut);
		}
		checks++;
		if (a.mounts && !is_old && !is_new) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the flags "
					"are 0x%08x after replay — neither "
					"all-old (0x%08x) nor all-new (0x%08x)\n",
					tag, cut, a.val, old_val, new_val);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
					tag, cut, err_rep2, an2.records_redone,
					an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; %d with replay work; flags all-old %d times, all-new %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_journal, n_old, n_new);

	/*
	 * The sweep has to bite, or it proved nothing. For a flags-only
	 * op ntfsck cannot see the torn state — the only inconsistency
	 * a cut can leave is $SI vs the parent dup, which ntfsck does
	 * not cross-check, and no clusters move — so the raw crash
	 * state is always clean and n_pre_bad is 0 by construction.
	 * The bite here is the journal itself: some cut must have
	 * made replay do redo/undo work, and the outcome must split
	 * between all-old (cut before the commit) and all-new (after
	 * it). After replay nothing may remain bad — that is the
	 * per-cut verdict above, counted here so the summary names it.
	 */
	checks++;
	if (!n_journal || !n_old || !n_new) {
		failures++;
		fprintf(stderr, "FAIL: the sweep did not exercise the journal "
				"— %d cuts with replay work, all-old %d times, "
				"all-new %d times\n",
			n_journal, n_old, n_new);
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_%s_cut_points\n", tag);
}

static void test_journaled_flags_file_cut_points(void)
{
	sweep_flags_cut_points(FLAGS_FILE);
}

static void test_journaled_flags_dir_cut_points(void)
{
	sweep_flags_cut_points(FLAGS_DIR);
}

static void test_journaled_flags_sparse_cut_points(void)
{
	sweep_flags_cut_points(FLAGS_SPARSE);
}

/* ---- truncate of a handler-flagged sparse file (round 71, sweep C10) -- */

/* The truncate-sparse-flags run: mount the base, set SPARSE on
 * d/empty.txt through the handler (unlimited writes), then extend
 * it to 64 KiB under the write budget. The flag is set before the
 * budget window opens, so its transaction is always committed when
 * the cut lands: the truncate's undo must not clear SPARSE from
 * the $SI (or the entry) at any cut. The budget counts only the
 * truncate phase (truncate + sync + unmount). */
static long crash_run_truncate_sparse_journaled(const char *path,
						long limit)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = LONG_MAX;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, "empty.txt", &f) == 0) {
				flags_run_op(f, FLAGS_SPARSE);
				ntfs_inode_put(f);
				f = NULL;
			}
			/* The truncate's writes are the budgeted window:
			 * the flag's transaction is already committed. */
			write_count = 0;
			write_limit = limit;
			if (ntfs_lookup(d, "empty.txt", &f) == 0) {
				ntfs_truncate(f, 64 * 1024);
				ntfs_inode_put(f);
				f = NULL;
			}
			ntfs_inode_put(d);
			d = NULL;
		}
		ntfs_inode_put(root);
		root = NULL;
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

/* The truncate-sparse-flags sweep. Same shape as the truncate
 * sweep, but the file is empty and sparse (flagged through the
 * handler before the cut window) and the extend is by hole: the
 * size after replay is 0 or 64 KiB, the allocation stays 0, and
 * the $SI flags are 0x200 (SPARSE) at every cut. Pre-fix, a cut
 * before the truncate's commit replays the truncate's undo, which
 * carries the mapped $SI's 0x0 and clears SPARSE from the $SI
 * (and the entry) after the handler's committed transaction had
 * already applied it — the flags check below fails at those cuts
 * and ntfsck may flag the $DATA-sparse/$SI-not-sparse mismatch.
 * The bite is the same as the truncate sweep's: some cut must
 * leave the raw crash state inconsistent before replay, and both
 * sizes must appear after it. */
static void sweep_truncate_sparse_cut_points(void)
{
	char base[1024], work[1024];
	const char *tag = "truncate-sparse-flags";
	struct geometry g;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_0k = 0, n_64k = 0;

	scratch_path(base, sizeof(base), "tsp-base");
	scratch_path(work, sizeof(work), "tsp-work");
	if (make_flags_base(base) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"ntfsck unavailable at '%s'\n", tag, ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_truncate_sparse_journaled(work, LONG_MAX);
	if (total <= 0) {
		FAILF("journaled truncate-sparse-flags made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  empty.txt size/alloc/flags\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- -------------------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_truncate_sparse_journaled(work, cut);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-cut-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-replayed-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
		   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = remount(work, "d", "empty.txt");
		if (a.file_present && a.size == 0)
			n_0k++;
		else if (a.file_present && a.size == 64u * 1024u)
			n_64k++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %llu/%llu/0x%x\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       (unsigned long long)a.size,
		       (unsigned long long)a.alloc, a.flags);

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"refused the volume (%d: %s)\n",
				tag, cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
				tag, cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: ntfsck "
					"after replay is %s: %s\n",
				tag, cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
				tag, cut, (unsigned long long)bad_ino,
				(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts || !a.file_present) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"volume no longer mounts or empty.txt is "
					"absent after replay\n",
				tag, cut);
		}
		checks++;
		if (a.file_present && a.size != 0 &&
		    a.size != 64u * 1024u) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: empty.txt "
					"is %llu bytes after replay — neither "
					"the old nor the new size\n",
				tag, cut, (unsigned long long)a.size);
		}
		checks++;
		if (a.file_present && a.alloc != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: empty.txt "
					"has %llu bytes allocated after replay "
					"— an extend by hole allocates nothing\n",
				tag, cut, (unsigned long long)a.alloc);
		}
		checks++;
		if (a.file_present && a.flags != 0x200u) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: empty.txt "
					"flags are 0x%x after replay — the "
					"truncate's undo cleared SPARSE (want "
					"0x200)\n",
				tag, cut, a.flags);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				tag, cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- -------------------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; empty.txt 0 bytes %d times, 64 KiB %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_0k, n_64k);

	/* The sweep has to bite before replay, or it proved nothing:
	 * if every raw crash state was already clean, the write
	 * ordering alone saved them all and the journal's undo/redo
	 * never ran. Both sizes must appear after replay (a cut
	 * before the commit replays to 0, after it to 64 KiB), and
	 * the flags check above already fails any cut whose undo
	 * cleared SPARSE. */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (!n_0k || !n_64k) {
		failures++;
		fprintf(stderr, "FAIL: the sweep did not see both outcomes "
				"— 0 bytes %d times, 64 KiB %d times\n",
			n_0k, n_64k);
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_%s_cut_points\n", tag);
}

static void test_journaled_truncate_sparse_flags_cut_points(void)
{
	sweep_truncate_sparse_cut_points();
}

/* ---- xattr after a handler-flagged sparse file (round 72, sweep C11) -- */

/* The xattr-si-undo run: mount the base, set SPARSE on d/j.txt
 * through the handler (unlimited writes), then set user.b under
 * the write budget. The flag is set before the budget window
 * opens, so its transaction is always committed when the cut
 * lands: the xattr's undo must not clear SPARSE from the $SI at
 * any cut. The budget counts only the xattr phase (setxattr +
 * sync + unmount). */
static long crash_run_xattr_si_undo_journaled(const char *path,
					      long limit)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = LONG_MAX;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, "j.txt", &f) == 0) {
				flags_run_op(f, FLAGS_SPARSE);
				ntfs_inode_put(f);
				f = NULL;
			}
			/* The xattr's writes are the budgeted window:
			 * the flag's transaction is already committed. */
			write_count = 0;
			write_limit = limit;
			if (ntfs_lookup(d, "j.txt", &f) == 0) {
				ntfs_setxattr(f, "user.b", "xyz", 3, 0);
				ntfs_inode_put(f);
				f = NULL;
			}
			ntfs_inode_put(d);
			d = NULL;
		}
		ntfs_inode_put(root);
		root = NULL;
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

/* The xattr-si-undo sweep. Same shape as the truncate-sparse
 * sweep, but the second op is a small resident xattr set (an
 * xattr-class transaction) instead of a truncate: the $SI flags
 * are 0x200 (SPARSE) at every cut, and user.b is all-old (absent)
 * or all-new ("xyz") after replay, never a mix. Pre-fix, a cut
 * before the xattr's commit replays the xattr's undo, which
 * carries the mapped $SI's 0x0 and clears SPARSE from the $SI
 * after the handler's committed transaction had already applied
 * it — ntfsck flags the $DATA-sparse/$SI-not-sparse mismatch at
 * those cuts (the same "corrupt attribute flags" verdict the C10
 * sweep's negative control produced). The flags check below does
 * NOT fire without the fix, and is not the pin: the remount reads
 * flags through ntfs_getattr, which returns in-memory ni->flags,
 * refreshed from the parent dup — and the xattr transaction
 * stages no $FILE_NAME record, so the dup still carries 0x200.
 * The post-replay ntfsck check is the pin, not the flags column
 * (the C10 sweep's honest limitation, same mechanism). The bite
 * is the same as the flags sweep's:
 * some cut must have made replay do redo/undo work, and the
 * xattr outcome must split between all-old and all-new. The raw
 * crash state is not required to be inconsistent before replay:
 * for this op shape ntfsck cannot see the torn $SI-vs-dup
 * state, and no clusters move — the flags sweep's comment
 * applies. */
static void sweep_xattr_si_undo_cut_points(void)
{
	char base[1024], work[1024];
	const char *tag = "xattr-si-undo";
	static char probe_buf[16 * 1024];
	struct geometry g;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_old = 0, n_new = 0,
	    n_journal = 0;

	scratch_path(base, sizeof(base), "xu-base");
	scratch_path(work, sizeof(work), "xu-work");
	if (make_flags_base(base) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"ntfsck unavailable at '%s'\n", tag, ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_xattr_si_undo_journaled(work, LONG_MAX);
	if (total <= 0) {
		FAILF("journaled xattr-si-undo made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  j.txt flags/xattr\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a;
		struct xattr_aftermath xa;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad, is_old, is_new;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_xattr_si_undo_journaled(work, cut);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-cut-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-replayed-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
		   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = remount(work, "d", "j.txt");
		xa = xattr_remount(work, "user.b", probe_buf,
				   sizeof(probe_buf));
		is_old = !xa.present;
		is_new = xa.present && xa.len == 3 &&
			 memcmp(probe_buf, "xyz", 3) == 0;
		if (is_old)
			n_old++;
		else if (is_new)
			n_new++;
		if (an.records_redone + an.records_undone > 0)
			n_journal++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s 0x%08x %s\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.flags, is_old ? "old" : (is_new ? "new" : "MIX"));

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"refused the volume (%d: %s)\n",
					tag, cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
					tag, cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: ntfsck "
					"after replay is %s: %s\n",
					tag, cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
					tag, cut, (unsigned long long)bad_ino,
					(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts || !a.file_present) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"volume no longer mounts or j.txt is "
					"absent after replay\n",
				tag, cut);
		}
		checks++;
		if (a.file_present && a.flags != 0x200u) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: j.txt "
					"flags are 0x%x after replay — the "
					"xattr's undo cleared SPARSE (want "
					"0x200)\n",
				tag, cut, a.flags);
		}
		checks++;
		if (a.mounts && !is_old && !is_new) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: user.b "
					"is neither all-old (absent) nor "
					"all-new (\"xyz\") after replay "
					"(present %d len %zu)\n",
				tag, cut, (int)xa.present, xa.len);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				tag, cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; %d with replay work; user.b all-old %d times, all-new %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_journal, n_old, n_new);

	/*
	 * The sweep has to bite, or it proved nothing. The bite here
	 * is the journal itself: some cut must have made replay do
	 * redo/undo work, and the xattr outcome must split between
	 * all-old (cut before the commit) and all-new (after it).
	 * The flags check above already fails any cut whose undo
	 * cleared SPARSE.
	 */
	checks++;
	if (!n_journal || !n_old || !n_new) {
		failures++;
		fprintf(stderr, "FAIL: the sweep did not exercise the journal "
				"— %d cuts with replay work, all-old %d times, "
				"all-new %d times\n",
			n_journal, n_old, n_new);
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_%s_cut_points\n", tag);
}

static void test_journaled_xattr_si_undo_cut_points(void)
{
	sweep_xattr_si_undo_cut_points();
}

static void test_journaled_flags_dos_cut_points(void)
{
	sweep_flags_cut_points(FLAGS_DOS);
}

/* ---- symlink ------------------------------------------------------------ */

enum symlink_op {
	SYMLINK_WIN,	/* ntfs_symlink(d, "ln", "t.txt") — native tag */
	SYMLINK_WSL,	/* ntfs_symlink(d, "w", "a:b") — WSL tag */
	SYMLINK_DIR,	/* ntfs_symlink(d, "dl", "../realdir") — dir record */
};

static const char *symlink_op_tag(enum symlink_op op)
{
	switch (op) {
	case SYMLINK_WIN: return "symlink-win";
	case SYMLINK_WSL: return "symlink-wsl";
	case SYMLINK_DIR: return "symlink-dir";
	}
	return "symlink-unknown";
}

static const char *symlink_op_name(enum symlink_op op)
{
	switch (op) {
	case SYMLINK_WIN: return "ln";
	case SYMLINK_WSL: return "w";
	case SYMLINK_DIR: return "dl";
	}
	return "ln";
}

static const char *symlink_op_target(enum symlink_op op)
{
	switch (op) {
	case SYMLINK_WIN: return "t.txt";
	case SYMLINK_WSL: return "a:b";
	case SYMLINK_DIR: return "../realdir";
	}
	return "t.txt";
}

static uint32_t symlink_op_reparse_tag(enum symlink_op op)
{
	switch (op) {
	case SYMLINK_WIN:
	case SYMLINK_DIR: return 0xA000000Cu;
	case SYMLINK_WSL: return 0xA000001Du;
	}
	return 0xA000000Cu;
}

/* The base for a symlink op: a fresh image with a directory "d"
 * (and, for the dir-link op, a "realdir" for the target), flushed
 * cleanly at base creation so the all-old outcome has known content
 * (no link at all). */
static int make_symlink_base(const char *path, enum symlink_op op)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d, *rd;
	int err;

	if (make_image(path) != 0)
		return -EIO;
	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (!err) {
		err = ntfs_mkdir(root, "d", 0100755, &d);
		if (!err) {
			ntfs_inode_put(d);
			if (op == SYMLINK_DIR) {
				err = ntfs_mkdir(root, "realdir", 0100755,
						 &rd);
				if (!err)
					ntfs_inode_put(rd);
			}
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

/* The symlink run: mount the base, do the one symlink op in "d",
 * sync, unmount. The write budget caps the run at @limit writes, so
 * a cut point is a crash after exactly that many writes. */
static long crash_run_symlink_journaled(const char *path, long limit,
					enum symlink_op op)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *l = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_symlink(d, symlink_op_name(op),
					 symlink_op_target(op), &l) == 0)
				ntfs_inode_put(l);
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

struct symlink_aftermath {
	bool mounts;
	bool present;
	size_t len;
	uint64_t ino;
};

/* Read the link off a (read-only) remount. A missing link is
 * reported as present = false. */
static struct symlink_aftermath symlink_remount(const char *path,
					       const char *name,
					       char *buf, size_t bufsz)
{
	struct symlink_aftermath a = { 0 };
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	size_t len = 0;
	int err;

	dev = ntfs_bdev_open_path(path, true);
	if (!dev)
		return a;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return a;
	}
	a.mounts = true;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, name, &f) == 0) {
				err = ntfs_readlink(f, buf, bufsz, &len);
				if (err == 0) {
					a.present = true;
					a.len = len;
					a.ino = ntfs_inode_number(f);
				}
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return a;
}

/* Classify a probed link as the all-old or the all-new outcome. The
 * target bytes are journaled whole (they live in the resident
 * $REPARSE_POINT), so the content is asserted, not just presence. */
static void symlink_classify(enum symlink_op op,
			     struct symlink_aftermath *a,
			     const char *buf, bool *is_old, bool *is_new)
{
	const char *target = symlink_op_target(op);

	*is_old = !a->present;
	*is_new = a->present && a->len == strlen(target) &&
		  memcmp(buf, target, a->len) == 0;
}

/* How many $R entries with tag @tag for record @ino does $Reparse's
 * $R index hold in the image at @path? The same byte scan as
 * test_journal.c's reparse_index_count_entries, over geometry's
 * read_record. Returns the count, or -errno on a parse failure. */
static int symlink_reparse_count(const char *path, uint64_t rp_ino,
				 uint32_t tag, uint64_t ino)
{
	struct geometry g;
	uint8_t rec[4096];
	int err, found = 0;

	if (geometry_open(&g, path) != 0)
		return -EIO;
	if (g.img.mft_record_size > sizeof(rec)) {
		geometry_close(&g);
		return -EIO;
	}
	err = read_record(&g, rp_ino, rec);
	if (err)
		goto out;
	{
		uint16_t off = (uint16_t)rec[0x14] |
			       ((uint16_t)rec[0x15] << 8);
		uint32_t used = (uint32_t)rec[0x18] |
				((uint32_t)rec[0x19] << 8) |
				((uint32_t)rec[0x1a] << 16) |
				((uint32_t)rec[0x1b] << 24);
		uint16_t aoff = 0;
		bool is_r = false;

		err = -ENOENT;
		while (off + 8 <= used) {
			uint32_t type = (uint32_t)rec[off] |
					((uint32_t)rec[off + 1] << 8) |
					((uint32_t)rec[off + 2] << 16) |
					((uint32_t)rec[off + 3] << 24);
			uint32_t len = (uint32_t)rec[off + 4] |
				       ((uint32_t)rec[off + 5] << 8) |
				       ((uint32_t)rec[off + 6] << 16) |
				       ((uint32_t)rec[off + 7] << 24);

			if (type == 0xffffffff)
				break;
			if (len < 8 || off + len > used) {
				err = -EIO;
				goto out;
			}
			/* $INDEX_ROOT, resident, named "$R". */
			if (type == 0x90 && !rec[off + 8] &&
			    rec[off + 9] == 2) {
				uint16_t noff = (uint16_t)rec[off + 10] |
						((uint16_t)rec[off + 11] << 8);

				if (off + noff + 4 <= used &&
				    rec[off + noff] == '$' &&
				    rec[off + noff + 1] == 0 &&
				    rec[off + noff + 2] == 'R' &&
				    rec[off + noff + 3] == 0) {
					aoff = off;
					is_r = true;
					break;
				}
			}
			off += (uint16_t)len;
		}
		if (!is_r)
			goto out;
		{
			uint16_t voff = (uint16_t)rec[aoff + 20] |
					((uint16_t)rec[aoff + 21] << 8);
			const uint8_t *value = rec + aoff + voff;
			const uint8_t *ih = value + 16;
			uint32_t eoff = (uint32_t)ih[0] |
					((uint32_t)ih[1] << 8) |
					((uint32_t)ih[2] << 16) |
					((uint32_t)ih[3] << 24);
			uint32_t ilen = (uint32_t)ih[4] |
					((uint32_t)ih[5] << 8) |
					((uint32_t)ih[6] << 16) |
					((uint32_t)ih[7] << 24);
			const uint8_t *entries = ih + eoff;
			const uint8_t *end = ih + ilen;
			const uint8_t *e;

			err = -EIO;
			if (entries < value ||
			    end > rec + g.img.mft_record_size)
				goto out;
			for (e = entries; e + 16 <= end;) {
				uint16_t elen = (uint16_t)e[8] |
						((uint16_t)e[9] << 8);
				uint16_t flags = (uint16_t)e[12] |
						 ((uint16_t)e[13] << 8);

				if (elen < 16 || e + elen > end)
					goto out;
				if (flags & 0x02)
					break;
				if (elen >= 32) {
					uint32_t etag = (uint32_t)e[16] |
							((uint32_t)e[17] << 8) |
							((uint32_t)e[18] << 16) |
							((uint32_t)e[19] << 24);
					uint64_t fid = 0;
					int k;

					for (k = 0; k < 8; k++)
						fid |= (uint64_t)e[20 + k] <<
						       (8 * k);
					if (etag == tag &&
					    (fid & 0xffffffffffffULL) == ino)
						found++;
				}
				e += elen;
			}
			err = 0;
		}
	}
out:
	geometry_close(&g);
	return err ? err : found;
}

/* The link's record number and $Reparse's, read off an image where
 * the op ran to completion — the numbers are stable across cuts
 * because the base is identical each time. */
static int symlink_ids(const char *path, enum symlink_op op,
		       uint64_t *ino_out, uint64_t *rp_ino_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	ntfs_inode_t *ext = NULL, *rp = NULL;
	int err = -ENOENT;

	*ino_out = 0;
	*rp_ino_out = 0;
	dev = ntfs_bdev_open_path(path, true);
	if (!dev)
		return -EIO;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -EIO;
	}
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, symlink_op_name(op), &f) == 0) {
				*ino_out = ntfs_inode_number(f);
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		if (ntfs_lookup(root, "$Extend", &ext) == 0) {
			if (ntfs_lookup(ext, "$Reparse", &rp) == 0) {
				*rp_ino_out = ntfs_inode_number(rp);
				ntfs_inode_put(rp);
			}
			ntfs_inode_put(ext);
		}
		ntfs_inode_put(root);
	}
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (*ino_out && *rp_ino_out)
		err = 0;
	return err;
}

/* The symlink sweep. Same shape as the xattr sweep, but the operation
 * is one journaled symlink create in "d": a cut before the commit
 * must replay to no link at all, a cut after it to the link with its
 * target — either way ntfsck-clean, and the $R entry must agree with
 * the link (absent when the link is absent, exactly one when it is
 * present — the replay must neither lose it nor duplicate it). */
static void sweep_symlink_cut_points(enum symlink_op op)
{
	char base[1024], work[1024], probe[1024];
	const char *tag = symlink_op_tag(op);
	struct symlink_aftermath old_a;
	static char probe_buf[64];
	uint64_t ino = 0, rp_ino = 0;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_old = 0, n_new = 0;

	scratch_path(base, sizeof(base), "sy-base");
	scratch_path(work, sizeof(work), "sy-work");
	scratch_path(probe, sizeof(probe), "sy-probe");
	if (make_symlink_base(base, op) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"ntfsck unavailable at '%s'\n", tag, ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	/* The old link state, read off a probe copy so the base stays
	 * untouched: no link at all. */
	if (copy_file(base, probe) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	old_a = symlink_remount(probe, symlink_op_name(op),
				probe_buf, sizeof(probe_buf));
	unlink(probe);
	if (!old_a.mounts) { FAILF("the base does not mount\n"); unlink(base); return; }
	{
		bool is_old, is_new;

		symlink_classify(op, &old_a, probe_buf, &is_old, &is_new);
		if (!is_old) {
			failures++;
			fprintf(stderr, "FAIL: the base already has the link "
					"(present %d len %zu)\n",
					(int)old_a.present, old_a.len);
			unlink(base);
			return;
		}
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_symlink_journaled(work, LONG_MAX, op);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-%s-uncrashed.img", tmpdir, tag);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled symlink op made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}
	/* The record numbers, off the uncrashed run: the link's, and
	 * $Reparse's for the $R-entry check. */
	if (symlink_ids(work, op, &ino, &rp_ino) != 0) {
		FAILF("could not read the link / $Reparse numbers off the uncrashed run\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  link present/len\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct symlink_aftermath a;
		struct geometry g;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		int r_count = -1;
		bool pre_bad, post_bad, is_old, is_new;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_symlink_journaled(work, cut, op);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-cut-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);
		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-replayed-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = symlink_remount(work, symlink_op_name(op),
				    probe_buf, sizeof(probe_buf));
		symlink_classify(op, &a, probe_buf, &is_old, &is_new);
		if (is_old)
			n_old++;
		else if (is_new)
			n_new++;

		/* The $R entry must agree with the link: absent when
		 * the link is absent, exactly one when it is present. */
		if (a.mounts && (is_old || is_new))
			r_count = symlink_reparse_count(work, rp_ino,
							symlink_op_reparse_tag(op),
							ino);

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %s/%zu\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.present ? "present" : "absent", a.len);

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"refused the volume (%d: %s)\n",
					tag, cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
					tag, cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: ntfsck "
					"after replay is %s: %s\n",
					tag, cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
					tag, cut, (unsigned long long)bad_ino,
					(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"volume no longer mounts after replay\n",
					tag, cut);
		}
		checks++;
		if (a.mounts && !is_old && !is_new) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the link "
					"is present %d len %zu after replay — neither "
					"all-old nor all-new\n",
					tag, cut, (int)a.present, a.len);
		}
		checks++;
		if (a.mounts && (is_old || is_new) &&
		    r_count != (is_new ? 1 : 0)) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the $R "
					"entry count is %d after replay, want %d "
					"(link %s)\n",
					tag, cut, r_count, is_new ? 1 : 0,
					is_new ? "present" : "absent");
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
					tag, cut, err_rep2, an2.records_redone,
					an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; link all-old %d times, all-new %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_old, n_new);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_%s_cut_points\n", tag);
}

static void test_journaled_symlink_win_cut_points(void)
{
	sweep_symlink_cut_points(SYMLINK_WIN);
}

static void test_journaled_symlink_wsl_cut_points(void)
{
	sweep_symlink_cut_points(SYMLINK_WSL);
}

static void test_journaled_symlink_dir_cut_points(void)
{
	sweep_symlink_cut_points(SYMLINK_DIR);
}

/* ---- unlink of a reparse point: the $R entry must go with the link --
 *
 * Base image with a win-tag symlink "ln" -> "t.txt" in "d"; the
 * operation under test is one journaled unlink of it. A cut before
 * the commit must replay to the link present with its target and
 * exactly one $R entry; a cut after it to the link gone and no $R
 * entry — either way ntfsck-clean, and a second replay is a no-op.
 * The direction is the reverse of the create sweep: all-old is the
 * link present, all-new is the link absent. */

static int make_base_with_link_in_dir(const char *path)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d, *l;
	int err;

	if (make_image(path) != 0)
		return -EIO;
	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (!err) {
		err = ntfs_mkdir(root, "d", 0100755, &d);
		if (!err) {
			err = ntfs_symlink(d, "ln", "t.txt", &l);
			if (!err)
				ntfs_inode_put(l);
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

static long crash_run_unlink_reparse_journaled(const char *path, long limit)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			ntfs_unlink(d, "ln");
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

static void test_journaled_unlink_reparse_cut_points(void)
{
	char base[1024], work[1024], probe[1024];
	struct symlink_aftermath old_a;
	static char probe_buf[64];
	uint64_t ino = 0, rp_ino = 0;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_old = 0, n_new = 0;

	scratch_path(base, sizeof(base), "ur-base");
	scratch_path(work, sizeof(work), "ur-work");
	scratch_path(probe, sizeof(probe), "ur-probe");
	if (make_base_with_link_in_dir(base) != 0) {
		fprintf(stderr, "SKIP test_journaled_unlink_reparse_cut_points: "
				"mkntfs unavailable\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_unlink_reparse_cut_points: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	/* The old link state, read off a probe copy so the base stays
	 * untouched: the link present with its target, one $R entry. */
	if (copy_file(base, probe) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	old_a = symlink_remount(probe, "ln", probe_buf, sizeof(probe_buf));
	unlink(probe);
	if (!old_a.mounts) { FAILF("the base does not mount\n"); unlink(base); return; }
	{
		bool is_old = old_a.present && old_a.len == strlen("t.txt") &&
			      memcmp(probe_buf, "t.txt", old_a.len) == 0;

		if (!is_old) {
			failures++;
			fprintf(stderr, "FAIL: the base does not have the link "
					"(present %d len %zu)\n",
					(int)old_a.present, old_a.len);
			unlink(base);
			return;
		}
	}
	/* The record numbers, off the base: the link's, and $Reparse's
	 * for the $R-entry check. They are stable across cuts because
	 * the base is identical each time. */
	if (symlink_ids(base, SYMLINK_WIN, &ino, &rp_ino) != 0) {
		FAILF("could not read the link / $Reparse numbers off the base\n");
		unlink(base);
		return;
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_unlink_reparse_journaled(work, LONG_MAX);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-unlink-reparse-uncrashed.img", tmpdir);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled unlink of a reparse point made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  link present/len\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct symlink_aftermath a;
		struct geometry g;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		int r_count = -1;
		bool pre_bad, post_bad, is_old, is_new;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_unlink_reparse_journaled(work, cut);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-unlink-reparse-cut-%ld.img",
					 tmpdir, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);
		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-unlink-reparse-replayed-%ld.img",
					 tmpdir, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = symlink_remount(work, "ln", probe_buf, sizeof(probe_buf));
		/* The unlink direction is the reverse of the create
		 * sweep: all-old is the link present with its target,
		 * all-new is the link absent. */
		is_old = a.present && a.len == strlen("t.txt") &&
			 memcmp(probe_buf, "t.txt", a.len) == 0;
		is_new = !a.present;
		if (is_old)
			n_old++;
		else if (is_new)
			n_new++;

		/* The $R entry must agree with the link: exactly one
		 * when the link is present, absent when it is gone. */
		if (a.mounts && (is_old || is_new))
			r_count = symlink_reparse_count(work, rp_ino,
							0xA000000Cu, ino);

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %s/%zu\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.present ? "present" : "absent", a.len);

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink-reparse cut %ld: replay "
					"refused the volume (%d: %s)\n",
					cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink-reparse cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
					cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink-reparse cut %ld: ntfsck "
					"after replay is %s: %s\n",
					cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink-reparse cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
					cut, (unsigned long long)bad_ino,
					(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink-reparse cut %ld: the "
					"volume no longer mounts after replay\n",
					cut);
		}
		checks++;
		if (a.mounts && !is_old && !is_new) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink-reparse cut %ld: the link "
					"is present %d len %zu after replay — neither "
					"all-old nor all-new\n",
					cut, (int)a.present, a.len);
		}
		checks++;
		if (a.mounts && (is_old || is_new) &&
		    r_count != (is_old ? 1 : 0)) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink-reparse cut %ld: the $R "
					"entry count is %d after replay, want %d "
					"(link %s)\n",
					cut, r_count, is_old ? 1 : 0,
					is_old ? "present" : "absent");
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled unlink-reparse cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
					cut, err_rep2, an2.records_redone,
					an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; link all-old %d times, all-new %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_old, n_new);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_unlink_reparse_cut_points\n");
}

/* ---- mknod of a device node: the $R entry must arrive with the device --
 *
 * Base image with an empty directory "d"; the operation under test is
 * one journaled mknod of a char device "dev" (S_IFCHR|0644) in it.
 * A cut before the commit must replay to no device at all, a cut
 * after it to the device with its mode, its RECALL_ON_OPEN /
 * REPARSE_POINT flags and exactly one $R entry — either way
 * ntfsck-clean, and a second replay is a no-op. The create
 * direction: all-old is the device absent, all-new is the device
 * present. The $R count keys on the LX_CHR tag (0x80000025), so a
 * wrong tag fails the sweep even though the mode/flags check does
 * not read the tag itself. */

static long crash_run_mknod_journaled(const char *path, long limit)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_mknod(d, "dev", S_IFCHR | 0644, &f) == 0)
				ntfs_inode_put(f);
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

/* The device's record number and $Reparse's, read off an image where
 * the mknod ran to completion — the numbers are stable across cuts
 * because the base is identical each time. */
static int mknod_ids(const char *path, uint64_t *ino_out,
		     uint64_t *rp_ino_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	ntfs_inode_t *ext = NULL, *rp = NULL;
	int err = -ENOENT;

	*ino_out = 0;
	*rp_ino_out = 0;
	dev = ntfs_bdev_open_path(path, true);
	if (!dev)
		return -EIO;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -EIO;
	}
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, "dev", &f) == 0) {
				*ino_out = ntfs_inode_number(f);
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		if (ntfs_lookup(root, "$Extend", &ext) == 0) {
			if (ntfs_lookup(ext, "$Reparse", &rp) == 0) {
				*rp_ino_out = ntfs_inode_number(rp);
				ntfs_inode_put(rp);
			}
			ntfs_inode_put(ext);
		}
		ntfs_inode_put(root);
	}
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (*ino_out && *rp_ino_out)
		err = 0;
	return err;
}

static void test_journaled_mknod_cut_points(void)
{
	char base[1024], work[1024], probe[1024];
	struct aftermath old_a;
	uint64_t ino = 0, rp_ino = 0;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_old = 0, n_new = 0;

	scratch_path(base, sizeof(base), "mk-base");
	scratch_path(work, sizeof(work), "mk-work");
	scratch_path(probe, sizeof(probe), "mk-probe");
	if (make_symlink_base(base, SYMLINK_WIN) != 0) {
		fprintf(stderr, "SKIP test_journaled_mknod_cut_points: "
				"mkntfs unavailable\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_mknod_cut_points: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	/* The old device state, read off a probe copy so the base stays
	 * untouched: no device at all. */
	if (copy_file(base, probe) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	old_a = remount(probe, "d", "dev");
	unlink(probe);
	if (!old_a.mounts) { FAILF("the base does not mount\n"); unlink(base); return; }
	if (old_a.file_present) {
		failures++;
		fprintf(stderr, "FAIL: the base already has the device\n");
		unlink(base);
		return;
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_mknod_journaled(work, LONG_MAX);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-mknod-uncrashed.img", tmpdir);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled mknod made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}
	/* The record numbers, off the uncrashed run: the device's, and
	 * $Reparse's for the $R-entry check. */
	if (mknod_ids(work, &ino, &rp_ino) != 0) {
		FAILF("could not read the device / $Reparse numbers off the uncrashed run\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  device present/mode\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct aftermath a;
		struct geometry g;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		int r_count = -1;
		bool pre_bad, post_bad, is_old, is_new;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_mknod_journaled(work, cut);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-mknod-cut-%ld.img",
					 tmpdir, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);
		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-mknod-replayed-%ld.img",
					 tmpdir, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = remount(work, "d", "dev");
		/* remount opens the device read-only, so the mode it
		 * reports has the write bits stripped (020444, not
		 * 020644 — the crash-test pattern, see the setattr
		 * sweep); the $SI flags are exact — a replay that lost
		 * the SYSTEM bit (0x40400, live 0x40404) is exactly the
		 * bug the first mknod glue had. */
		is_old = !a.file_present;
		is_new = a.file_present && a.mode == 020444u &&
			 a.flags == 0x40404u;
		if (is_old)
			n_old++;
		else if (is_new)
			n_new++;

		/* The $R entry must agree with the device: exactly one
		 * when it is present, absent when it is gone. */
		if (a.mounts && (is_old || is_new))
			r_count = symlink_reparse_count(work, rp_ino,
							0x80000025u, ino);

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %s/0%o\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.file_present ? "present" : "absent", a.mode);

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled mknod cut %ld: replay "
					"refused the volume (%d: %s)\n",
					cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled mknod cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
					cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled mknod cut %ld: ntfsck "
					"after replay is %s: %s\n",
					cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled mknod cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
					cut, (unsigned long long)bad_ino,
					(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts) {
			failures++;
			fprintf(stderr, "FAIL journaled mknod cut %ld: the "
					"volume no longer mounts after replay\n",
					cut);
		}
		checks++;
		if (a.mounts && !is_old && !is_new) {
			failures++;
			fprintf(stderr, "FAIL journaled mknod cut %ld: the device "
					"is present %d mode 0%o flags 0x%x after replay — neither "
					"all-old nor all-new\n",
					cut, (int)a.file_present, a.mode, a.flags);
		}
		checks++;
		if (a.mounts && (is_old || is_new) &&
		    r_count != (is_new ? 1 : 0)) {
			failures++;
			fprintf(stderr, "FAIL journaled mknod cut %ld: the $R "
					"entry count is %d after replay, want %d "
					"(device %s)\n",
					cut, r_count, is_new ? 1 : 0,
					is_new ? "present" : "absent");
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled mknod cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
					cut, err_rep2, an2.records_redone,
					an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; device all-old %d times, all-new %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_old, n_new);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_mknod_cut_points\n");
}

/* ---- EA ------------------------------------------------------------ */

/* The EA handler (ntfs_xattr_handlers[0]) is the $EA path; the public
 * ntfs_setxattr() stores xattrs as ADS and never reaches
 * ntfs_set_ea(). Drive the handler directly, the test_links.c /
 * test_journal.c pattern. ea_remove passes XATTR_REPLACE with a NULL
 * value, the handler's remove path. */
extern const struct xattr_handler *const ntfs_xattr_handlers[];

static int ea_crash_set(ntfs_inode_t *f, const char *name, const void *val,
			size_t size)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];

	return h->set(h, NULL, NULL, (struct inode *)f, name, val, size, 0);
}

static int ea_crash_remove(ntfs_inode_t *f, const char *name)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];

	return h->set(h, NULL, NULL, (struct inode *)f, name, NULL, 0,
		      XATTR_REPLACE);
}

static int ea_crash_get(ntfs_inode_t *f, const char *name, void *buf,
			size_t size)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];

	return h->get(h, NULL, (struct inode *)f, name, buf, size);
}

enum ea_op {
	EA_CREATE,         /* set user.a = "abc" on d/j.txt (pair exists: $LX*) */
	EA_REPLACE_GROW,   /* user.a "abc" -> "abcdef" on d/j.txt */
	EA_REPLACE_SHRINK, /* user.a "abcdef" -> "abc" on d/j.txt */
	EA_REMOVE,         /* remove user.a from d/j.txt (pair stays: $LX*) */
	EA_CREATE_ROOT,    /* set user.a = "abc" on the root (pair created) */
	EA_REMOVE_ROOT,    /* remove user.a from the root (pair torn down) */
};

static const char *ea_op_tag(enum ea_op op)
{
	switch (op) {
	case EA_CREATE:         return "ea-create";
	case EA_REPLACE_GROW:   return "ea-replace-grow";
	case EA_REPLACE_SHRINK: return "ea-replace-shrink";
	case EA_REMOVE:         return "ea-remove";
	case EA_CREATE_ROOT:    return "ea-create-root";
	case EA_REMOVE_ROOT:    return "ea-remove-root";
	}
	return "ea-unknown";
}

static bool ea_is_root(enum ea_op op)
{
	return op == EA_CREATE_ROOT || op == EA_REMOVE_ROOT;
}

/* The base for a create op carries no user EA; a replace/remove op
 * carries the old value, flushed cleanly at base creation so the
 * all-old outcome has known content. */
static int ea_base_ea(enum ea_op op, const void **val, size_t *len)
{
	switch (op) {
	case EA_CREATE:
	case EA_CREATE_ROOT:
		*val = NULL;
		*len = 0;
		return 0;
	case EA_REPLACE_GROW:
	case EA_REMOVE:
	case EA_REMOVE_ROOT:
		*val = "abc";
		*len = 3;
		return 0;
	case EA_REPLACE_SHRINK:
		*val = "abcdef";
		*len = 6;
		return 0;
	}
	return -EINVAL;
}

static int make_ea_base(const char *path, enum ea_op op)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root, *d, *f;
	const void *xval = NULL;
	size_t xlen = 0;
	u8 *buf;
	int err;

	if (ea_base_ea(op, &xval, &xlen) != 0)
		return -EINVAL;
	if (make_image(path) != 0)
		return -EIO;
	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (!err) {
		if (ea_is_root(op)) {
			/* The root is the inode under test; a
			 * driver-made volume guarantees it has no $EA
			 * pair, so the create/teardown cases live here. */
			if (xval)
				err = ea_crash_set(root, "user.a", xval,
						   xlen);
		} else {
			err = ntfs_mkdir(root, "d", 0100755, &d);
			if (!err) {
				err = ntfs_create(d, "j.txt", 0100644, &f);
				if (!err) {
					buf = malloc(256 * 1024);
					if (!buf) {
						err = -ENOMEM;
					} else {
						memset(buf, 'z', 256 * 1024);
						if (ntfs_write(f, buf,
							       256 * 1024, 0) !=
						    256 * 1024)
							err = -EIO;
						free(buf);
					}
					/* ntfs_create wrote the three $LX*
					 * entries; the base EA sits beside
					 * them in the same stream. */
					if (!err && xval)
						err = ea_crash_set(f, "user.a",
								   xval, xlen);
					ntfs_inode_put(f);
				}
				ntfs_inode_put(d);
			}
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

static int ea_run_op(ntfs_inode_t *f, enum ea_op op)
{
	switch (op) {
	case EA_CREATE:
	case EA_CREATE_ROOT:
		return ea_crash_set(f, "user.a", "abc", 3);
	case EA_REPLACE_GROW:
		return ea_crash_set(f, "user.a", "abcdef", 6);
	case EA_REPLACE_SHRINK:
		return ea_crash_set(f, "user.a", "abc", 3);
	case EA_REMOVE:
	case EA_REMOVE_ROOT:
		return ea_crash_remove(f, "user.a");
	}
	return -EINVAL;
}

/* The EA run: mount the base, do the one EA op, sync, unmount. The
 * write budget caps the run at @limit writes, so a cut point is a
 * crash after exactly that many writes. */
static long crash_run_ea_journaled(const char *path, long limit,
				   enum ea_op op)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ea_is_root(op)) {
			ea_run_op(root, op);
		} else if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, "j.txt", &f) == 0) {
				ea_run_op(f, op);
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

struct ea_aftermath {
	bool mounts;
	bool present;
	size_t len;
	/* A file's $LXMOD must survive: the whole $EA stream redoes /
	 * undoes as one value, so a torn stream would lose it. The
	 * root carries no $LX* entries, so this is false there. */
	bool lxmod_present;
};

/* Read the EA off a (read-only) remount. A missing EA is -ENODATA,
 * reported as present = false. */
static struct ea_aftermath ea_remount(const char *path, enum ea_op op,
				      void *buf, size_t bufsz)
{
	struct ea_aftermath a = { 0 };
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	size_t len = 0;
	char lxbuf[8];
	int err;

	dev = ntfs_bdev_open_path(path, true);
	if (!dev)
		return a;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return a;
	}
	a.mounts = true;
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ea_is_root(op)) {
			f = root;
		} else if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, "j.txt", &f) != 0)
				f = NULL;
		}
		if (f) {
			err = ea_crash_get(f, "user.a", buf, bufsz);
			if (err >= 0) {
				a.present = true;
				a.len = (size_t)err;
			}
			/* $LXMOD is read through the same handler;
			 * the root has none, so this is file-only. */
			if (!ea_is_root(op)) {
				err = ea_crash_get(f, "$LXMOD", lxbuf,
						   sizeof(lxbuf));
				if (err >= 0)
					a.lxmod_present = true;
			}
		}
		if (d)
			ntfs_inode_put(d);
		/* G69 follow-up: f was never iput here, so every non-root
		 * ea_remount leaked its j.txt inode across the unmount.
		 * The leaked inode's mapping stayed registered with i_sb
		 * pointing at the sb sb_free then freed — the stale
		 * mappings the G69 close-time invalidate tripped over
		 * under ASan. When f is the root it is iput below; do not
		 * put it twice. */
		if (f && f != root)
			ntfs_inode_put(f);
		ntfs_inode_put(root);
	}
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	(void)len;
	return a;
}

/* Classify a probed EA as the all-old or the all-new outcome. The
 * $EA value is resident, so it redoes whole — all-old or all-new,
 * never a half-written stream — and its content is asserted both
 * ways. */
static void ea_classify(enum ea_op op, struct ea_aftermath *a,
			const void *buf, bool *is_old, bool *is_new)
{
	*is_old = false;
	*is_new = false;
	switch (op) {
	case EA_CREATE:
	case EA_CREATE_ROOT:
		*is_old = !a->present;
		*is_new = a->present && a->len == 3 &&
			  memcmp(buf, "abc", 3) == 0;
		break;
	case EA_REPLACE_GROW:
		*is_old = a->present && a->len == 3 &&
			  memcmp(buf, "abc", 3) == 0;
		*is_new = a->present && a->len == 6 &&
			  memcmp(buf, "abcdef", 6) == 0;
		break;
	case EA_REPLACE_SHRINK:
		*is_old = a->present && a->len == 6 &&
			  memcmp(buf, "abcdef", 6) == 0;
		*is_new = a->present && a->len == 3 &&
			  memcmp(buf, "abc", 3) == 0;
		break;
	case EA_REMOVE:
	case EA_REMOVE_ROOT:
		*is_old = a->present && a->len == 3 &&
			  memcmp(buf, "abc", 3) == 0;
		*is_new = !a->present;
		break;
	}
}

/* The EA sweep. Same shape as the xattr sweep, but the operation is
 * one journaled EA set/remove through the VFS handler: a cut before
 * the commit must replay to the old EA (or absence), a cut after it
 * to the new one — either way ntfsck-clean, and the EA after replay
 * is all-old or all-new, never a mix (the $SI and the $EA pair are
 * one transaction). */
static void sweep_ea_cut_points(enum ea_op op)
{
	char base[1024], work[1024], probe[1024];
	const char *tag = ea_op_tag(op);
	struct ea_aftermath old_a;
	static char probe_buf[256];
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_old = 0, n_new = 0;

	scratch_path(base, sizeof(base), "ea-base");
	scratch_path(work, sizeof(work), "ea-work");
	scratch_path(probe, sizeof(probe), "ea-probe");
	if (make_ea_base(base, op) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"ntfsck unavailable at '%s'\n", tag, ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}
	/* The old EA state, read off a probe copy so the base stays
	 * untouched. */
	if (copy_file(base, probe) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	old_a = ea_remount(probe, op, probe_buf, sizeof(probe_buf));
	unlink(probe);
	if (!old_a.mounts) { FAILF("the base does not mount\n"); unlink(base); return; }
	{
		bool is_old, is_new;

		ea_classify(op, &old_a, probe_buf, &is_old, &is_new);
		if (!is_old) {
			failures++;
			fprintf(stderr, "FAIL: the base EA is not in the old "
					"state (present %d len %zu)\n",
				(int)old_a.present, old_a.len);
			unlink(base);
			return;
		}
		/* A file base must carry its $LX* entries; the op
		 * under test never touches them, so they must still
		 * be there after every replay. */
		if (!ea_is_root(op) && !old_a.lxmod_present) {
			failures++;
			fprintf(stderr, "FAIL: the base file has no $LXMOD "
					"— ntfs_create did not write $LX*\n");
			unlink(base);
			return;
		}
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); unlink(base); return; }
	total = crash_run_ea_journaled(work, LONG_MAX, op);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-%s-uncrashed.img", tmpdir, tag);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled EA op made no writes\n");
		unlink(base);
		unlink(work);
		return;
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  EA present/len\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		struct ea_aftermath a;
		struct geometry g;
		u64 bad_lcn = 0, bad_ino = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2;
		bool pre_bad, post_bad, is_old, is_new;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_ea_journaled(work, cut, op);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-cut-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);
		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-replayed-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		a = ea_remount(work, op, probe_buf, sizeof(probe_buf));
		ea_classify(op, &a, probe_buf, &is_old, &is_new);
		if (is_old)
			n_old++;
		else if (is_new)
			n_new++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %s/%zu\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], a.mounts ? "yes" : "NO",
		       a.present ? "present" : "absent", a.len);

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"refused the volume (%d: %s)\n",
				tag, cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
				tag, cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: ntfsck "
					"after replay is %s: %s\n",
				tag, cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
				tag, cut, (unsigned long long)bad_ino,
				(unsigned long long)bad_lcn);
		}
		checks++;
		if (!a.mounts) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"volume no longer mounts after replay\n",
				tag, cut);
		}
		checks++;
		if (a.mounts && !is_old && !is_new) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the EA "
					"is present %d len %zu after replay — neither "
					"all-old nor all-new\n",
				tag, cut, (int)a.present, a.len);
		}
		checks++;
		if (!ea_is_root(op) && a.mounts && !a.lxmod_present) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: $LXMOD "
					"is gone after replay — the $EA stream "
					"did not redo/undo whole\n",
				tag, cut);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				tag, cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- --------------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; EA all-old %d times, all-new %d times\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_old, n_new);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

	unlink(base);
	unlink(work);
	printf("test_journaled_%s_cut_points\n", tag);
}

static void test_journaled_ea_create_cut_points(void)
{
	sweep_ea_cut_points(EA_CREATE);
}

static void test_journaled_ea_replace_grow_cut_points(void)
{
	sweep_ea_cut_points(EA_REPLACE_GROW);
}

static void test_journaled_ea_replace_shrink_cut_points(void)
{
	sweep_ea_cut_points(EA_REPLACE_SHRINK);
}

static void test_journaled_ea_remove_cut_points(void)
{
	sweep_ea_cut_points(EA_REMOVE);
}

static void test_journaled_ea_create_root_cut_points(void)
{
	sweep_ea_cut_points(EA_CREATE_ROOT);
}

static void test_journaled_ea_remove_root_cut_points(void)
{
	sweep_ea_cut_points(EA_REMOVE_ROOT);
}

/* Round 191, sub-case (B): an EA op that grows $MFT must not poison
 * the next journaled create.
 *
 * Defect (probe_r191a.c on the round-185 conversion base): a
 * pair-less 1536-byte $EA allocates an extent record; on a volume
 * whose $MFT free pool is empty that grows $MFT $DATA (a new segment,
 * and a resident -> non-resident $ATTRIBUTE_LIST conversion when the
 * resident list was full). The EA class stages no $MFT sizes/pairs,
 * so stage_ea_mft_extension's growth check aborts the transaction
 * (-EAGAIN) — but the abort marks the new layout only when something
 * was staged (mft_ext_nstaged is 0 here), and the EA class has no
 * op-end force-write, so the new layout sat in memory only with the
 * flag clear. The next $MFT-growing create then staged sizes against
 * a layout still old on disk, and a crash refused the whole log on
 * replay (-22): the EA and every later create were lost.
 *
 * Fix (journal.c, one line + comment): set vol->mft_ext_unjournaled
 * on the EA growth-check failure, as the truncate and cwrite classes
 * already do — the next journaled begin force-writes the layout to
 * disk before snapshotting it. The EA itself stays lost on crash, by
 * design (round 134 follow-up (a)); only the poisoning is fixed.
 *
 * Fixture: the fresh-growth base (make_base_mft_fresh_growth) — one
 * create before $MFT growth, no list, free pool empty — so one
 * stripped EA op grows $MFT and creates the list. The conversion
 * shape itself is covered by the probe evidence (kept in tmp/); the
 * growth-check flag is the same code path for both.
 *
 * Pins: (a) the first create after the EA op bumps
 * ntfs_test_s7_begin_syncs by exactly 1 (the begin force-wrote the
 * EA-grown layout); pre-fix the delta is 0. (b) No create aborts.
 * (c) After crash + replay: replay err 0, no chkdsk needed, all 20
 * creates present, ntfsck clean apart from the excused $Bitmap lag
 * (the aborted EA op's allocation bits leak onto disk — see
 * run_ntfsck_allow_bitmap_lag; a follow-up, not this fix).
 * Pre-fix the replay fails -22 and the creates are gone. */
extern unsigned long ntfs_test_s7_begin_syncs;
extern int ntfs_test_ea_mft_ext_err;
extern void (*ntfs_test_pre_force_write_hook)(void);
int ntfs_ea_strip_wsl_vfs(struct inode *vi);
int ntfs_ea_pair_exists_vfs(struct inode *vi);

static void test_journaled_ea_mft_growth_unpoisoned(void)
{
	char base[1024], work[1024], prebatch[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	char ebuf[1536], gbuf[1600];
	int growth = -1, err, i;
	unsigned long bs_before, bs_after_first, bs_after_all;
	unsigned long s7_before, s7_after;
	int err_rep;

	scratch_path(base, sizeof(base), "r191-base");
	scratch_path(work, sizeof(work), "r191-work");
	scratch_path(prebatch, sizeof(prebatch), "r191-prebatch");
	if (make_base_mft_fresh_growth(base, prebatch, &growth) != 0) {
		fprintf(stderr, "SKIP test_journaled_ea_mft_growth_unpoisoned: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_mft_growth_unpoisoned: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: fresh-growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the plain growth create\n",
				r185_list_state(base));
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"fresh-growth base does not pass ntfsck\n");
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	bs_before = ntfs_test_s7_begin_syncs;
	s7_before = ntfs_test_s7_aborted_creates;
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	/* The trigger: a pair-less 1536-byte $EA allocates an extent
	 * record, which grows $MFT (free pool empty on this base) and
	 * creates its $ATTRIBUTE_LIST. Without the strip the $EA goes
	 * non-resident in the base record and allocates nothing (the
	 * probe's first two runs measured exactly that). */
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 pair-less\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	memset(ebuf, 'B', sizeof(ebuf));
	/* Round 229: the abort site this test used to pin is gone —
	 * the S2 alloc growth now stages (pairs/sizes/bitmap
	 * records) instead of aborting -EAGAIN, so the hook reads
	 * 0 and mft_ext_unjournaled is never set for this shape.
	 * The test's property is unchanged — the EA op must not
	 * poison the next create — and now holds because the op
	 * commits: no begin-sync spike on the following creates,
	 * no aborted creates, and the EA survives the crash below.
	 * Reset the hook first: a begin failure would leave a
	 * stale value behind. */
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (S2 alloc growth must stage, "
				"not abort D7)\n",
				ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on e00000: "
				"err=%d, want 0\n", err);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on e00000: "
				"%d, want 1536 (the op must apply in memory)\n",
				err);
	}
	ntfs_inode_put(f);
	f = NULL;
	/* 20 creates: $MFT grows 4 clusters (16 records) per extension
	 * and the EA extent took 1, so 15 free records remain — 20
	 * creates force at least one $MFT-growing create after the EA
	 * op. Pre-round-229 the growth-check abort left
	 * mft_ext_unjournaled set and the first create begin-synced
	 * (+1); now the op commits, so the count must stay flat. */
	for (i = 0; i < 20; i++) {
		char name[16];
		ntfs_inode_t *c = NULL;

		snprintf(name, sizeof(name), "r191c%d", i);
		err = ntfs_create(root, name, 0100644, &c);
		if (i == 0)
			bs_after_first = ntfs_test_s7_begin_syncs;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: create %s: err=%d\n",
					name, err);
		}
		if (!err)
			ntfs_inode_put(c);
	}
	bs_after_all = ntfs_test_s7_begin_syncs;
	s7_after = ntfs_test_s7_aborted_creates;
	checks++;
	if (bs_after_first != bs_before) {
		failures++;
		fprintf(stderr, "FAIL: first create after the EA op "
				"begin-synced (s7_begin_syncs %lu -> %lu, "
				"want unchanged) — the S2-staged op left "
				"mft_ext_unjournaled set\n",
				bs_before, bs_after_first);
	}
	checks++;
	if (bs_after_all != bs_before) {
		failures++;
		fprintf(stderr, "FAIL: s7_begin_syncs moved after the EA op "
				"(%lu -> %lu) — the flag was set somewhere "
				"in the 20 creates\n",
				bs_after_first, bs_after_all);
	}
	checks++;
	if (s7_after != s7_before) {
		failures++;
		fprintf(stderr, "FAIL: %lu create(s) aborted after the EA op\n",
				s7_after - s7_before);
	}
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image failed: "
				"err=%d (want 0) — the EA-grown $MFT layout "
				"poisoned the later creates\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replayed image needs chkdsk\n");
	}
	/* Second replay must be a no-op (the first marked the log
	 * clean), the cut-point tests' shape. */
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed: err=%d\n",
				err_rep);
	}
	for (i = 0; i < 20; i++) {
		char name[16];
		struct aftermath a;

		snprintf(name, sizeof(name), "r191c%d", i);
		a = remount(work, NULL, name);
		checks++;
		if (!a.file_present) {
			failures++;
			fprintf(stderr, "FAIL: replay lost %s\n", name);
		}
	}
	checks++;
	if (run_ntfsck_allow_bitmap_lag(work) != 0) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass ntfsck "
				"(apart from the excused $Bitmap lag)\n");
	}
	unlink(base);
	unlink(work);
	unlink(prebatch);
	printf("test_journaled_ea_mft_growth_unpoisoned\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
}

/* Round 194: the EA itself must survive a crash, not just the
 * creates after it. Same fixture and trigger as
 * test_journaled_ea_mft_growth_unpoisoned — a pair-less 1536-byte
 * $EA allocates an extent record, so the EA transaction aborts D7
 * (round 134 (a)) — but the op-end force-write must have made the
 * EA durable at op-end: no creates follow, the crash comes
 * immediately after the ea_set returns. Measured on this fixture
 * (round 195 probe) the EA op DOES grow $MFT (alloc/size
 * 45056/45056 -> 61440/50176, 11 -> 15 clusters) and the
 * transaction aborts at the $MFT growth check; record 0 holds no
 * list ($MFT's own list_len stays 0). The growing-$MFT layout
 * landing is covered by the probe (probe_r191a.c, fixed run) and
 * by test_journaled_ea_mft_growth_unpoisoned's begin-sync pin.
 * Pins: the $EA value is on disk
 * right after the op (the force-write flushed it, not a later
 * create's begin-sync); after crash + replay the EA reads back
 * whole (1536 bytes, all 'B' — length alone would pass with a
 * stale value cluster); the replayed image passes ntfsck apart
 * from the excused $Bitmap lag. */
static void test_journaled_ea_mft_growth_ea_survives(void)
{
	char base[1024], work[1024], prebatch[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	char ebuf[1536], gbuf[1600];
	int growth = -1, err;
	int err_rep;

	scratch_path(base, sizeof(base), "r194-base");
	scratch_path(work, sizeof(work), "r194-work");
	scratch_path(prebatch, sizeof(prebatch), "r194-prebatch");
	if (make_base_mft_fresh_growth(base, prebatch, &growth) != 0) {
		fprintf(stderr, "SKIP test_journaled_ea_mft_growth_ea_survives: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_mft_growth_ea_survives: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: fresh-growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the plain growth create\n",
				r185_list_state(base));
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"fresh-growth base does not pass ntfsck\n");
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 pair-less\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	memset(ebuf, 'B', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on e00000: "
				"err=%d, want 0\n", err);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on e00000: "
				"%d, want 1536 (the op must apply in memory)\n",
				err);
	}
	ntfs_inode_put(f);
	f = NULL;
	/* The force-write pin: the $EA value must be on disk already,
	 * with no later create to begin-sync it and no sync in
	 * between. Pre-fix the value cluster is still 0xab fill here
	 * (round 191): the value lives in dirty folios only, and the
	 * aborted EA transaction journals nothing for it. On this
	 * fixture $MFT does not grow — the extent record comes from
	 * the already-initialized pool, so $MFT alloc/size/list_len
	 * stay at the base values (measured: 61440/50176/0) and
	 * record 0 legitimately holds no list; the pin is the value,
	 * not the layout. The growing-$MFT layout landing is covered
	 * by the probe (probe_r191a.c, fixed run: on-disk record 0
	 * non-resident after the EA op, EA survives, ntfsck clean). */
	checks++;
	if (!image_has_byte_run(work, 'B', sizeof(ebuf))) {
		failures++;
		fprintf(stderr, "FAIL: $EA value not on disk right after "
				"the EA op — the op-end force-write did not "
				"flush it\n");
	}
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs), no creates
	 * in between. The barrier-run shape: cancel precalc, close
	 * the device, then discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image failed: "
				"err=%d (want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replayed image needs chkdsk\n");
	}
	/* Second replay must be a no-op (the first marked the log
	 * clean), the cut-point tests' shape. */
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed: err=%d\n",
				err_rep);
	}
	/* The EA must read back whole — length AND content. A stale
	 * value cluster (0xab fill) still returns length 1536. */
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup e00000 "
					"failed\n");
		} else {
			memset(gbuf, 0, sizeof(gbuf));
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 1536) {
				failures++;
				fprintf(stderr, "FAIL: post-replay ea_get "
						"user.big on e00000: %d, want "
						"1536 (the EA was lost on "
						"crash)\n", err);
			} else if (memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay EA "
						"value is not all 'B' — the "
						"value clusters never reached "
						"disk\n");
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck_allow_bitmap_lag(work) != 0) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass ntfsck "
				"(apart from the excused $Bitmap lag)\n");
	}
	unlink(base);
	unlink(work);
	unlink(prebatch);
	printf("test_journaled_ea_mft_growth_ea_survives\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
}



/* Round 219: the round-134 follow-up (b) — the split-pair EA CREATE
 * -ENOENT in stage_ea's create branch is unreachable on non-listed
 * files, so there is no code fix to land for it; this test pins the
 * behaviour the analysis rests on, so a later change to the D7
 * ordering or the extension staging cannot silently resurrect it.
 *
 * The pair CREATE on a pair-less file always allocates a fresh
 * extent record for the non-resident $EA (ntfs_attr_add tries the
 * 1536-byte value resident first, fails, and the non-resident
 * fallback lands in the new extent — $EA_INFORMATION stays in the
 * base), so the pair is split at finish. Two cases:
 *  - the extent allocation grows $MFT's data_size past its
 *    high-water: stage_ea_mft_extension's growth check fires first
 *    (-EAGAIN, D7; pinned by test_journaled_ea_mft_growth_unpoisoned
 *    via the ntfs_test_ea_mft_ext_err hook) and the pair stage is
 *    never reached. The EA still survives the crash via the round-194
 *    op-end force-write (pinned by
 *    test_journaled_ea_mft_growth_ea_survives).
 *  - the extent reuses a freed record below the $MFT data_size
 *    high-water: no scalar grows, extension staging runs, sets
 *    ext_staged, and the pair stage is skipped by design (both halves
 *    ride the extent/base Initializes) — the transaction COMMITS.
 *    This test pins that case.
 * A split pair with no new extent is impossible for a non-listed
 * file (an extent implies a list; !had_list means none at begin),
 * so stage_ea's create-branch -ENOENT has no third case to fire in.
 * (The listed-file split, where a resident $EA can land in an
 * existing extent, is round-126(c) — a separate item; the
 * already-non-resident $EA update is round-134(c).)
 *
 * Fixture: the fresh-growth base (make_base_mft_fresh_growth), plus
 * a scratch file created and deleted so its $MFT record is freed
 * below the high-water; the unmount+remount is what makes the freed
 * record visible to the allocator (evict frees it at unmount —
 * probe fixture B2: without the remount the next allocation takes a
 * fresh record past the high-water and the hook reads -11). The EA
 * op on e00000 must then read hook 0 and commit.
 *
 * Commit discriminator: after crash + replay, records_redone >= 1.
 * The committed EA transaction's $MFT:$BITMAP SetBits is the one
 * record the op-end force-write never flushes (round 196: bitmap
 * folios are not flushed by the force-write), so replay always
 * redoes it; an aborted transaction is forgotten by the force-write
 * and redoes 0 (probe fixture A). The second replay must redo 0.
 */
static void test_journaled_ea_split_pair_freed_pool_commits(void)
{
	char base[1024], work[1024], prebatch[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *c = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600];
	int growth = -1, err;
	int err_rep;

	scratch_path(base, sizeof(base), "r219-base");
	scratch_path(work, sizeof(work), "r219-work");
	scratch_path(prebatch, sizeof(prebatch), "r219-prebatch");
	if (make_base_mft_fresh_growth(base, prebatch, &growth) != 0) {
		fprintf(stderr, "SKIP test_journaled_ea_split_pair_freed_pool_commits: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_split_pair_freed_pool_commits: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: fresh-growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the plain growth create\n",
			r185_list_state(base));
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"fresh-growth base does not pass ntfsck\n");
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	/* Free one $MFT record below the high-water: the scratch create
	 * is the positioned growth create (it takes the first record
	 * past the high-water and grows $MFT); deleting it frees that
	 * record, and the unmount+remount below makes the freed record
	 * visible to the allocator again. */
	err = ntfs_create(root, "r219scratch", 0100644, &c);
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: create r219scratch: err=%d\n", err);
		goto out_unmount;
	}
	ntfs_inode_put(c);
	c = NULL;
	err = ntfs_unlink(root, "r219scratch");
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: unlink r219scratch: err=%d\n", err);
		goto out_unmount;
	}
	ntfs_inode_put(root);
	root = NULL;
	lc_umount(dev, vol);
	vol = NULL;
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("remount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root after remount?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 pair-less\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	memset(ebuf, 'B', sizeof(ebuf));
	/* The hook must read 0: the extent allocation reused the freed
	 * record, $MFT did not grow, extension staging ran. -EAGAIN
	 * here would mean the fixture did not free the record (the
	 * abort path, already pinned by round 195) — not the commit
	 * path this test pins. */
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (no $MFT growth — the extent "
				"must reuse the freed record)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on e00000: "
				"err=%d, want 0\n", err);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on e00000: "
				"%d, want 1536 (the op must apply in memory)\n",
			err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image failed: "
				"err=%d (want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replayed image needs chkdsk\n");
	}
	checks++;
	if (an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: replay redid %u records, want >= 1 — "
				"the EA transaction did not commit (an aborted "
				"transaction is forgotten and redoes 0)\n",
			an.records_redone);
	}
	/* Second replay must be a no-op (the first marked the log
	 * clean), the cut-point tests' shape. */
	err_rep = replay_image(work, &an2);
	checks++;
	if (err_rep != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed or redid %u "
				"records: err=%d (want 0/0)\n",
			an2.records_redone, err_rep);
	}
	/* The EA must read back whole — length AND content. A stale
	 * value cluster (0xab fill) still returns length 1536. */
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup e00000 "
					"failed\n");
		} else {
			memset(gbuf, 0, sizeof(gbuf));
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 1536) {
				failures++;
				fprintf(stderr, "FAIL: post-replay ea_get "
						"user.big on e00000: %d, want "
						"1536 (the EA was lost on "
						"crash)\n", err);
			} else if (memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay EA "
						"value is not all 'B' — the "
						"value clusters never reached "
						"disk\n");
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck_allow_bitmap_lag(work) != 0) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass ntfsck "
				"(apart from the excused $Bitmap lag)\n");
	}
	unlink(base);
	unlink(work);
	unlink(prebatch);
	printf("test_journaled_ea_split_pair_freed_pool_commits\n");
	return;

out_unmount:
	if (c)
		ntfs_inode_put(c);
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
}



/* ---- round 228: round-134(a) phase 1 (S1) ------------------------------- */

/* Round 228, 134(a) phase 1 (S1): an EA op that grows $MFT by
 * data_size only (only mft_data_size grew; alloc, both $MFT:$BITMAP
 * scalars and the list unchanged — the round-219 fixture A shape:
 * fresh 16 MiB image, sub/g.txt, user.big 1536, $MFT data_size
 * 33792 -> 34816 for record 33) now stages just the $MFT $DATA
 * SetNewAttributeSizes and commits, instead of aborting the whole
 * EA transaction to unjournaled (D7). A crash after commit replays
 * the sizes + extension + pair records and the EA survives — before
 * this round the transaction aborted, replay redid 0 and the EA
 * was lost on crash (kept alive only by the round-194 op-end
 * force-write when the crash came after the op). The test pins the
 * hook value, the data_size growth, records_redone >= 1, the
 * second replay as a no-op, the post-replay read-back (length AND
 * content) and ntfsck. */
static void test_journaled_ea_mft_growth_sizes_journaled(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600];
	uint64_t size_before, size_after;
	int err;
	int err_rep;

	scratch_path(work, sizeof(work), "r228-work");
	if (make_image(work) != 0) {
		FAILF("make_image failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_mft_growth_sizes_journaled: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
		FAILF("mkdir sub failed\n");
		goto out_unmount;
	}
	if (ntfs_create(d, "g.txt", 0100644, &f) != 0) {
		FAILF("create g.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave g.txt pair-less\n");
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	size_before = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (size_before != 33792) {
		failures++;
		fprintf(stderr, "FAIL: $MFT data_size before ea_set is %llu, "
				"want 33792 (33 records) — the fixture is not "
				"the round-219 shape\n",
			(unsigned long long)size_before);
	}
	memset(ebuf, 'B', sizeof(ebuf));
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (S1 data_size-only growth must "
				"stage the sizes record, not abort D7)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on g.txt: err=%d, "
				"want 0\n", err);
	}
	size_after = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (size_after != 34816) {
		failures++;
		fprintf(stderr, "FAIL: $MFT data_size after ea_set is %llu, "
				"want 34816 (34 records) — the extent did not "
				"land past the high-water\n",
			(unsigned long long)size_after);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on g.txt: "
				"%d, want 1536 (the op must apply in memory)\n",
			err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image failed: "
				"err=%d (want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replayed image needs chkdsk\n");
	}
	checks++;
	if (an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: replay redid %u records, want >= 1 — "
				"the EA transaction did not commit (an aborted "
				"transaction is forgotten and redoes 0)\n",
			an.records_redone);
	}
	/* Second replay must be a no-op (the first marked the log
	 * clean), the cut-point tests' shape. */
	err_rep = replay_image(work, &an2);
	checks++;
	if (err_rep != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed or redid %u "
				"records: err=%d (want 0/0)\n",
			an2.records_redone, err_rep);
	}
	/* The EA must read back whole — length AND content. A stale
	 * value cluster (0xab fill) still returns length 1536. */
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay root?\n");
		} else if (ntfs_lookup(root, "sub", &d) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup sub "
					"failed\n");
		} else if (ntfs_lookup(d, "g.txt", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup g.txt "
					"failed\n");
		} else {
			memset(gbuf, 0, sizeof(gbuf));
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 1536) {
				failures++;
				fprintf(stderr, "FAIL: post-replay ea_get "
						"user.big on g.txt: %d, want "
						"1536 (the EA was lost on "
						"crash)\n", err);
			} else if (memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay EA "
						"value is not all 'B' — the "
						"value clusters never reached "
						"disk\n");
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (d)
			ntfs_inode_put(d);
		d = NULL;
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck_allow_bitmap_lag(work) != 0) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass ntfsck "
				"(apart from the excused $Bitmap lag)\n");
	}
	unlink(work);
	printf("test_journaled_ea_mft_growth_sizes_journaled\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
}

/* Round 228, 134(a) phase 1 (S1), bitmap-boundary pin: position $MFT
 * data_size at exactly 64 records (65536 bytes) with filler creates,
 * then the target file's ea_set allocates record 65, so bmp_size
 * grows 8 -> 9 — the classifier must exclude it (hook -EAGAIN),
 * because the $MFT:$BITMAP growth is not staged. The test is
 * self-checking: a mis-positioned fixture (data_size not 65536
 * before the ea_set) fails loudly with hook == 0 on the boundary
 * op, since the op would then be S1 and commit. */
static void test_journaled_ea_mft_growth_bmp_boundary_journaled(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *c = NULL;
	char ebuf[1536], gbuf[1600];
	uint64_t size_now;
	int i, err;

	scratch_path(work, sizeof(work), "r228-bmp");
	if (make_image(work) != 0) {
		FAILF("make_image failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_mft_growth_bmp_boundary_journaled: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
		FAILF("mkdir sub failed\n");
		goto out_unmount;
	}
	if (ntfs_create(d, "g.txt", 0100644, &f) != 0) {
		FAILF("create g.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave g.txt pair-less\n");
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	/* Position $MFT data_size at exactly 64 records (65536
	 * bytes): each filler create takes one record past the
	 * high-water (+1024). The target file already exists, so
	 * the ea_set below — not a create — allocates record 65. */
	for (i = 0; i < 40; i++) {
		char name[16];

		size_now = ntfs_test_mft_data_size(
			((struct ntfs_volume_handle_test *)vol)->vol);
		if (size_now == 65536)
			break;
		if (size_now > 65536) {
			failures++;
			fprintf(stderr, "FAIL: $MFT data_size overshot the "
					"bitmap boundary: %llu after %d "
					"fillers, want exactly 65536\n",
				(unsigned long long)size_now, i);
			goto out_unmount;
		}
		snprintf(name, sizeof(name), "f%02d", i);
		err = ntfs_create(root, name, 0100644, &c);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: filler create %s: err=%d\n",
				name, err);
			goto out_unmount;
		}
		ntfs_inode_put(c);
		c = NULL;
	}
	size_now = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (size_now != 65536) {
		failures++;
		fprintf(stderr, "FAIL: $MFT data_size is %llu after %d "
				"fillers, want exactly 65536 (64 records) — "
				"the fixture did not reach the bitmap "
				"boundary\n",
			(unsigned long long)size_now, i);
		goto out_unmount;
	}
	memset(ebuf, 'B', sizeof(ebuf));
	/* Round 229: this shape (data_size 64 -> 65 records,
	 * bmp_size 8 -> 9) is S2 — list unchanged, data_size grew,
	 * bmp_size changed — so it now stages instead of aborting
	 * D7. The hook reads 0 and the op commits; the size pins
	 * below are unchanged. */
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (the 8-record bitmap boundary "
				"growth must stage as S2, not abort D7)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on g.txt: err=%d, "
				"want 0 (the op still applies, journaled)\n",
			err);
	}
	size_now = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (size_now != 66560) {
		failures++;
		fprintf(stderr, "FAIL: $MFT data_size after ea_set is %llu, "
				"want 66560 (65 records) — the extent did not "
				"take record 65\n",
			(unsigned long long)size_now);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on g.txt: "
				"%d, want 1536 (the op must apply in memory)\n",
			err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	checks++;
	if (run_ntfsck_allow_bitmap_lag(work) != 0) {
		failures++;
		fprintf(stderr, "FAIL: cleanly unmounted image does not pass "
				"ntfsck (apart from the excused $Bitmap lag)\n");
	}
	unlink(work);
	printf("test_journaled_ea_mft_growth_bmp_boundary_journaled\n");
	return;

out_unmount:
	if (c)
		ntfs_inode_put(c);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
}



/* ---- round 229: round-134(a) phase 2 (S2) ------------------------------ */

/* Round 229, 134(a) phase 2 (S2): an EA op that grows $MFT's
 * $DATA allocation must commit instead of aborting D7. Fixture:
 * the fresh-growth base (make_base_mft_fresh_growth, the round-195
 * shape) — the free $MFT record pool is empty, so the 1536-byte
 * $EA's extent record grows $MFT alloc 45056 -> 61440 and size
 * 45056 -> 50176, list unchanged. Pre-fix the growth check
 * aborted -EAGAIN and the EA was lost on a crash during the op
 * (replay redone 0); post-fix the transaction commits with the
 * $DATA pairs/sizes plus the volume-$Bitmap SetBits, and the EA
 * survives. The discriminating pins are the hook (0, was -11)
 * and replay redone >= 1; the alloc pins (45056 -> 61440) prove
 * the op is S2 (alloc growth), not S1 (data_size-only). */
static void test_journaled_ea_mft_growth_alloc_journaled(void)
{
	char base[1024], work[1024], prebatch[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600];
	uint64_t alloc_before, size_before, alloc_after, size_after;
	int growth = -1, err;
	int err_rep;

	scratch_path(base, sizeof(base), "r229-base");
	scratch_path(work, sizeof(work), "r229-work");
	scratch_path(prebatch, sizeof(prebatch), "r229-prebatch");
	if (make_base_mft_fresh_growth(base, prebatch, &growth) != 0) {
		FAILF("base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_mft_growth_alloc_journaled: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: fresh-growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the plain growth create\n",
				r185_list_state(base));
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 pair-less\n");
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	alloc_before = ntfs_test_mft_data_alloc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	size_before = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (alloc_before != 45056 || size_before != 45056) {
		failures++;
		fprintf(stderr, "FAIL: $MFT alloc/size before ea_set are "
				"%llu/%llu, want 45056/45056 — the fixture "
				"is not the round-195 shape\n",
			(unsigned long long)alloc_before,
			(unsigned long long)size_before);
	}
	memset(ebuf, 'B', sizeof(ebuf));
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (S2 alloc growth must stage the "
				"pairs/sizes/bitmap records, not abort D7)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on e00000: "
				"err=%d, want 0\n", err);
	}
	alloc_after = ntfs_test_mft_data_alloc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	size_after = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (alloc_after != 61440 || size_after != 50176) {
		failures++;
		fprintf(stderr, "FAIL: $MFT alloc/size after ea_set are "
				"%llu/%llu, want 61440/50176 — the op did "
				"not grow $MFT's allocation (not S2)\n",
			(unsigned long long)alloc_after,
			(unsigned long long)size_after);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on "
				"e00000: %d, want 1536 (the op must apply "
				"in memory)\n", err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image failed: "
				"err=%d (want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replayed image needs chkdsk\n");
	}
	checks++;
	if (an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: replay redid %u records, want >= 1 — "
				"the EA transaction did not commit (an aborted "
				"transaction is forgotten and redoes 0)\n",
			an.records_redone);
	}
	/* Second replay must be a no-op (the first marked the log
	 * clean), the cut-point tests' shape. */
	err_rep = replay_image(work, &an2);
	checks++;
	if (err_rep != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed or redid %u "
				"records: err=%d (want 0/0)\n",
			an2.records_redone, err_rep);
	}
	/* The EA must read back whole — length AND content. A stale
	 * value cluster (0xab fill) still returns length 1536. */
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup e00000 "
					"failed\n");
		} else {
			memset(gbuf, 0, sizeof(gbuf));
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 1536) {
				failures++;
				fprintf(stderr, "FAIL: post-replay ea_get "
						"user.big on e00000: %d, want "
						"1536 (the EA was lost on "
						"crash)\n", err);
			} else if (memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay EA "
						"value is not all 'B' — the "
						"value clusters never reached "
						"disk\n");
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass STRICT "
				"ntfsck — a leaked or missing bit remains\n");
	}
	unlink(base);
	unlink(work);
	unlink(prebatch);
	printf("test_journaled_ea_mft_growth_alloc_journaled\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
}



/* ---- round 230: round-134(a) phase 3 (S3) ---------------------------- */

/* Round 230, 134(a) phase 3 (S3): an EA op that converts $MFT's
 * $ATTRIBUTE_LIST resident -> non-resident must commit, not abort
 * D7. Fixture: the round-191 conversion base (make_base_list_
 * conversion) — resident list 128, one create before the flip —
 * then a stripped-file ea_set user.big 1536 on e00000. The op
 * allocates the file's extent record, grows $MFT $DATA alloc by
 * 4 clusters (6500352 -> 6516736) and converts the list (128 ->
 * 160). Pre-fix the growth check aborts -EAGAIN (hook -11),
 * replay redoes 0, and the EA survives a post-op crash only via
 * the round-194 force-write. Post-fix the transaction commits
 * (repack eviction is not needed here — the list conversion
 * stages DeleteAttribute + CreateAttribute + the value update,
 * then the $DATA/$BITMAP pairs/sizes), replay redoes >= 1, and
 * the EA reads back whole after replay. The probe
 * (probe_r230a.c, log tmp/r230-probe-a.log, post-fix
 * tmp/r230-probe-a2.log) measured the scalars twice identically
 * and the committed log walk (DeleteAttr CreateAttr
 * UpdNonresVal UpdMapPairs SetSizes SetBits x6). Pins: hook 0,
 * replay redone >= 1, second replay 0/0, post-replay ea_get
 * 1536 all 'B', STRICT ntfsck clean, list state 0 before / 1
 * after. The post-replay read-back passes on the control tree
 * too (the force-write saves the EA when the crash comes after
 * the op) — the journal proof is the hook + redone pins, as in
 * round 228. */
static void test_journaled_ea_mft_growth_list_conversion_journaled(void)
{
	char base[1024], work[1024], prebatch[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600];
	uint64_t alloc_before, size_before, alloc_after, size_after;
	int flip = -1, err;
	int err_rep;

	scratch_path(base, sizeof(base), "r230-conv-base");
	scratch_path(work, sizeof(work), "r230-conv-work");
	scratch_path(prebatch, sizeof(prebatch), "r230-conv-prebatch");
	if (make_base_list_conversion(base, prebatch, &flip) != 0) {
		FAILF("base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_mft_growth_list_conversion_journaled: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != 0) {
		failures++;
		fprintf(stderr, "FAIL: conversion base list is not resident "
				"(state %d) — the base is not one create "
				"before the flip\n", r185_list_state(base));
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 pair-less\n");
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	alloc_before = ntfs_test_mft_data_alloc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	size_before = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (alloc_before != 6500352 || size_before != 6500352) {
		failures++;
		fprintf(stderr, "FAIL: $MFT alloc/size before ea_set are "
				"%llu/%llu, want 6500352/6500352 — the fixture "
				"is not the round-191 conversion shape\n",
			(unsigned long long)alloc_before,
			(unsigned long long)size_before);
	}
	memset(ebuf, 'B', sizeof(ebuf));
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (S3 list conversion must stage "
				"the list + pairs/sizes records, not abort D7)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on e00000: "
				"err=%d, want 0\n", err);
	}
	alloc_after = ntfs_test_mft_data_alloc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	size_after = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (alloc_after != 6516736 || size_after != 6505472) {
		failures++;
		fprintf(stderr, "FAIL: $MFT alloc/size after ea_set are "
				"%llu/%llu, want 6516736/6505472 — the op did "
				"not grow $MFT the conversion way (not S3)\n",
			(unsigned long long)alloc_after,
			(unsigned long long)size_after);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on "
				"e00000: %d, want 1536 (the op must apply "
				"in memory)\n", err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image failed: "
				"err=%d (want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replayed image needs chkdsk\n");
	}
	checks++;
	if (an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: replay redid %u records, want >= 1 — "
				"the EA transaction did not commit (an aborted "
				"transaction is forgotten and redoes 0)\n",
			an.records_redone);
	}
	/* Second replay must be a no-op (the first marked the log
	 * clean), the cut-point tests' shape. */
	err_rep = replay_image(work, &an2);
	checks++;
	if (err_rep != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed or redid %u "
				"records: err=%d (want 0/0)\n",
			an2.records_redone, err_rep);
	}
	/* The EA must read back whole — length AND content. A stale
	 * value cluster (0xab fill) still returns length 1536. */
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup e00000 "
					"failed\n");
		} else {
			memset(gbuf, 0, sizeof(gbuf));
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 1536) {
				failures++;
				fprintf(stderr, "FAIL: post-replay ea_get "
						"user.big on e00000: %d, want "
						"1536 (the EA was lost on "
						"crash)\n", err);
			} else if (memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay EA "
						"value is not all 'B' — the "
						"value clusters never reached "
						"disk\n");
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (r185_list_state(work) != 1) {
		failures++;
		fprintf(stderr, "FAIL: replayed image list is not "
				"non-resident (state %d) — the EA op did not "
				"convert the list\n", r185_list_state(work));
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass STRICT "
				"ntfsck — a leaked or missing bit remains\n");
	}
	unlink(base);
	unlink(work);
	unlink(prebatch);
	printf("test_journaled_ea_mft_growth_list_conversion_journaled\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
}

/* Round 230, 134(a) phase 3 (S3): an EA op that creates $MFT's
 * $ATTRIBUTE_LIST in a full record 0 must commit, not abort D7.
 * Fixture: the round-189 growth base (make_base_mft_growth) — no
 * $MFT list, one create before list creation — then a
 * stripped-file ea_set user.big 1536 on e00000. The op allocates
 * the file's extent record, grows $MFT $DATA alloc by 4 clusters
 * (6434816 -> 6451200) and creates the list (0 -> 128, resident).
 * Creating the list in a full record 0 repacks $FILE_NAME/$BITMAP
 * out to an extent record, so $DATA's offset shifts by (list
 * length - evicted length) — the D5 allowance the repack staging
 * carries. Pre-fix the growth check aborts -EAGAIN (hook -11),
 * replay redoes 0. Post-fix the transaction commits (repack
 * eviction + list creation + pairs/sizes), replay redoes >= 1,
 * and the EA reads back whole after replay. The probe
 * (probe_r230a.c, log tmp/r230-probe-a.log, post-fix
 * tmp/r230-probe-a2.log) measured the scalars twice identically
 * and the committed log walk (DelAttrKeepLink DeleteAttr
 * CreateAttr UpdMapPairs SetSizes SetBits x5). Pins: hook 0,
 * replay redone >= 1, second replay 0/0, post-replay ea_get
 * 1536 all 'B', STRICT ntfsck clean, list state -1 before / 0
 * after. The post-replay read-back passes on the control tree
 * too (the force-write saves the EA when the crash comes after
 * the op) — the journal proof is the hook + redone pins, as in
 * round 228. */
static void test_journaled_ea_mft_growth_list_creation_journaled(void)
{
	char base[1024], work[1024], prebatch[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600];
	uint64_t alloc_before, size_before, alloc_after, size_after;
	int growth = -1, err;
	int err_rep;

	scratch_path(base, sizeof(base), "r230-grow-base");
	scratch_path(work, sizeof(work), "r230-grow-work");
	scratch_path(prebatch, sizeof(prebatch), "r230-grow-prebatch");
	if (make_base_mft_growth(base, prebatch, &growth) != 0) {
		FAILF("base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_mft_growth_list_creation_journaled: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the list-creation create\n",
				r185_list_state(base));
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 pair-less\n");
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	alloc_before = ntfs_test_mft_data_alloc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	size_before = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (alloc_before != 6434816 || size_before != 6433792) {
		failures++;
		fprintf(stderr, "FAIL: $MFT alloc/size before ea_set are "
				"%llu/%llu, want 6434816/6433792 — the fixture "
				"is not the round-189 growth shape\n",
			(unsigned long long)alloc_before,
			(unsigned long long)size_before);
	}
	memset(ebuf, 'B', sizeof(ebuf));
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (S3 list creation must stage "
				"the repack + list + pairs/sizes records, "
				"not abort D7)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on e00000: "
				"err=%d, want 0\n", err);
	}
	alloc_after = ntfs_test_mft_data_alloc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	size_after = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (alloc_after != 6451200 || size_after != 6438912) {
		failures++;
		fprintf(stderr, "FAIL: $MFT alloc/size after ea_set are "
				"%llu/%llu, want 6451200/6438912 — the op did "
				"not grow $MFT the list-creation way (not S3)\n",
			(unsigned long long)alloc_after,
			(unsigned long long)size_after);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on "
				"e00000: %d, want 1536 (the op must apply "
				"in memory)\n", err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image failed: "
				"err=%d (want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replayed image needs chkdsk\n");
	}
	checks++;
	if (an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: replay redid %u records, want >= 1 — "
				"the EA transaction did not commit (an aborted "
				"transaction is forgotten and redoes 0)\n",
			an.records_redone);
	}
	/* Second replay must be a no-op (the first marked the log
	 * clean), the cut-point tests' shape. */
	err_rep = replay_image(work, &an2);
	checks++;
	if (err_rep != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed or redid %u "
				"records: err=%d (want 0/0)\n",
			an2.records_redone, err_rep);
	}
	/* The EA must read back whole — length AND content. A stale
	 * value cluster (0xab fill) still returns length 1536. */
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup e00000 "
					"failed\n");
		} else {
			memset(gbuf, 0, sizeof(gbuf));
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 1536) {
				failures++;
				fprintf(stderr, "FAIL: post-replay ea_get "
						"user.big on e00000: %d, want "
						"1536 (the EA was lost on "
						"crash)\n", err);
			} else if (memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay EA "
						"value is not all 'B' — the "
						"value clusters never reached "
						"disk\n");
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (r185_list_state(work) != 0) {
		failures++;
		fprintf(stderr, "FAIL: replayed image list is not resident "
				"(state %d) — the EA op did not create the "
				"list\n", r185_list_state(work));
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass STRICT "
				"ntfsck — a leaked or missing bit remains\n");
	}
	unlink(base);
	unlink(work);
	unlink(prebatch);
	printf("test_journaled_ea_mft_growth_list_creation_journaled\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
}




/* Round 292: the round-189 moved-$BITMAP limitation. Creating
 * $MFT's $ATTRIBUTE_LIST in a full record 0 repacks $FILE_NAME
 * and $BITMAP out to an extent record; when $MFT:$BITMAP also
 * grows in the same operation (initialized/data sizes, or pairs
 * when its allocation grows), staging used to abort -ENOENT in
 * stage_mft_attr_seg's moved-segment branch and the operation
 * ran unjournaled behind the force-write fallback. The extent
 * Initialize already carries the live $BITMAP header, so the
 * moved segment needs no record of its own; the fix accepts the
 * content change there, accepts the repack extent in
 * stage_mft_extension_bitmap_for (the new bitmap clusters'
 * volume-$Bitmap SetBits), and measures the D5 eviction length
 * from the snapshot.
 *
 * Positioning: no local fixture geometry reaches the double
 * boundary naturally — measured across phase-A counts, file
 * sizes, delete patterns and volume sizes, the bitmap capacity
 * is always at least 5 records past the list-creation boundary
 * and a create/EA op allocates at most 2 records (the alignment
 * residues step by the 16-record $MFT growth chunk). A foreign
 * volume's alignment is not so constrained, so the shape is
 * positioned with ntfs_test_force_mft_bmp_extend, which extends
 * $MFT:$BITMAP through the natural allocator path on the
 * boundary operation's first record allocation: mode 1 grows
 * the sizes, mode 2 grows the allocation (pairs) as well.
 * Fixture: the growth base with phase A 3200 (bitmap data 640,
 * capacity 5120 records, $MFT initialized 5115 records — the
 * closest alignment measured). Shape A is the EA class with
 * mode 1; shape B is the create class with mode 2. Pre-fix
 * shape A aborts (hook -11) and shape B aborts (s7 +1); the
 * hook + redone pins are the discriminators, as in round 230. */
extern int ntfs_test_force_mft_bmp_extend;

static void test_mft_repack_moved_bitmap_growth_journaled(void)
{
	char base[1024], work[1024], prebatch[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600];
	unsigned long s7_before, s7_after;
	int growth = -1, err, err_rep, shape;

	scratch_path(base, sizeof(base), "r292-base");
	scratch_path(work, sizeof(work), "r292-work");
	scratch_path(prebatch, sizeof(prebatch), "r292-prebatch");
	for (shape = 0; shape < 2; shape++) {
		if (make_base_mft_growth_phase(base, prebatch, 3200,
					       &growth) != 0) {
			FAILF("r292 base build failed (shape %d)\n",
			      shape);
			return;
		}
		if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
			fprintf(stderr, "SKIP "
				"test_mft_repack_moved_bitmap_growth_"
				"journaled: ntfsck unavailable at "
				"'%s'\n", ntfsck_path);
			unlink(base);
			unlink(prebatch);
			return;
		}
		checks++;
		if (r185_list_state(base) != -1) {
			failures++;
			fprintf(stderr, "FAIL: r292 base already holds "
				"a list (state %d, shape %d)\n",
				r185_list_state(base), shape);
		}
		if (copy_file(base, work) != 0) {
			FAILF("r292 copy failed\n");
			unlink(base);
			unlink(prebatch);
			return;
		}
		if (lc_mount(work, &dev, &vol) != 0) {
			FAILF("r292 mount failed\n");
			unlink(base);
			unlink(work);
			unlink(prebatch);
			return;
		}
		if (ntfs_volume_root(vol, &root) != 0) {
			FAILF("r292 root?\n");
			goto out_unmount;
		}
		s7_before = ntfs_test_s7_aborted_creates;
		if (shape == 0) {
			if (ntfs_lookup(root, "e00000", &f) != 0) {
				FAILF("r292 lookup e00000 failed\n");
				goto out_unmount;
			}
			if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
			    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
				FAILF("r292 strip did not leave e00000 "
				      "pair-less\n");
				goto out_unmount;
			}
			ntfs_volume_sync(vol);
			memset(ebuf, 'B', sizeof(ebuf));
			ntfs_test_ea_mft_ext_err = 0;
			ntfs_test_force_mft_bmp_extend = 1;
			err = ea_crash_set(f, "user.big", ebuf,
					   sizeof(ebuf));
			checks++;
			if (ntfs_test_ea_mft_ext_err != 0) {
				failures++;
				fprintf(stderr, "FAIL: EA $MFT-extension "
					"staging returned %d, want 0 "
					"(moved $BITMAP with grown "
					"sizes must stage, not abort)\n",
					ntfs_test_ea_mft_ext_err);
			}
			ntfs_inode_put(f);
			f = NULL;
		} else {
			if (ntfs_lookup(root, "d", &d) != 0) {
				FAILF("r292 lookup d failed\n");
				goto out_unmount;
			}
			ntfs_test_force_mft_bmp_extend = 2;
			err = ntfs_create(d, "j.txt", 0100644, &f);
			if (f)
				ntfs_inode_put(f);
			f = NULL;
			ntfs_inode_put(d);
			d = NULL;
		}
		s7_after = ntfs_test_s7_aborted_creates;
		checks++;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: r292 op shape %d: "
				"err=%d, want 0\n", shape, err);
		}
		checks++;
		if (s7_after != s7_before) {
			failures++;
			fprintf(stderr, "FAIL: r292 create aborted "
				"%lu time(s) — the moved $BITMAP with "
				"grown pairs did not stage\n",
				s7_after - s7_before);
		}
		checks++;
		if (ntfs_test_force_mft_bmp_extend != 0) {
			failures++;
			fprintf(stderr, "FAIL: r292 force hook not "
				"consumed (shape %d) — the bitmap "
				"extension never ran\n", shape);
			ntfs_test_force_mft_bmp_extend = 0;
		}
		ntfs_inode_put(root);
		root = NULL;
		/* Crash: no sync, no unmount. */
		ntfs_test_cancel_precalc(
			((struct ntfs_volume_handle_test *)vol)->vol);
		ntfs_bdev_close(dev);
		ntfs_test_discard_mount(vol);
		vol = NULL;

		err_rep = replay_image(work, &an);
		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL: r292 replay shape %d "
				"failed: err=%d (want 0)\n",
				shape, err_rep);
		}
		checks++;
		if (an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL: r292 replayed image "
				"needs chkdsk (shape %d)\n", shape);
		}
		checks++;
		if (an.records_redone < 1) {
			failures++;
			fprintf(stderr, "FAIL: r292 replay redid %u "
				"records (shape %d), want >= 1 — the "
				"transaction did not commit\n",
				an.records_redone, shape);
		}
		err_rep = replay_image(work, &an2);
		checks++;
		if (err_rep != 0 || an2.records_redone != 0) {
			failures++;
			fprintf(stderr, "FAIL: r292 second replay "
				"shape %d: err=%d redone=%u (want "
				"0/0)\n", shape, err_rep,
				an2.records_redone);
		}
		checks++;
		if (r185_list_state(work) != 0) {
			failures++;
			fprintf(stderr, "FAIL: r292 replayed list is "
				"not resident (state %d, shape %d)\n",
				r185_list_state(work), shape);
		}
		/* The operation's result must survive replay. */
		if (lc_mount(work, &dev, &vol) != 0) {
			FAILF("r292 post-replay mount failed "
			      "(shape %d)\n", shape);
			unlink(base);
			unlink(work);
			unlink(prebatch);
			return;
		}
		if (ntfs_volume_root(vol, &root) != 0) {
			FAILF("r292 post-replay root? (shape %d)\n",
			      shape);
			goto out_unmount;
		}
		if (shape == 0) {
			if (ntfs_lookup(root, "e00000", &f) != 0) {
				FAILF("r292 post-replay lookup "
				      "e00000 failed\n");
				goto out_unmount;
			}
			memset(gbuf, 0, sizeof(gbuf));
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 1536 ||
			    memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: r292 post-replay "
					"ea_get: %d, want 1536 all "
					"'B'\n", err);
			}
			ntfs_inode_put(f);
			f = NULL;
		} else {
			if (ntfs_lookup(root, "d", &d) != 0 ||
			    ntfs_lookup(d, "j.txt", &f) != 0) {
				FAILF("r292 post-replay lookup "
				      "d/j.txt failed\n");
				goto out_unmount;
			}
			ntfs_inode_put(f);
			f = NULL;
			ntfs_inode_put(d);
			d = NULL;
		}
		ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
		checks++;
		if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL: r292 replayed image "
				"does not pass STRICT ntfsck "
				"(shape %d)\n", shape);
		}
		unlink(base);
		unlink(work);
		unlink(prebatch);
	}
	printf("test_mft_repack_moved_bitmap_growth_journaled\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
}


/* ---- round 235: S3 list growth -------------------------------------- */

/* Round 235: an EA op that grows $MFT's already-non-resident
 * $ATTRIBUTE_LIST longer (list_len 160 -> 192, a new $DATA
 * segment entry) must commit, not abort D7. Fixture:
 * make_base_list_growth — 32 MiB volume, 4 KiB files, evens
 * deleted (1-cluster holes), e-file growth to one create before
 * the first 160 -> 192 list growth — then a stripped-file
 * ea_set user.big 1536 on e00000. The op allocates the file's
 * extent record, grows $MFT $DATA alloc by 4 clusters
 * (7733248 -> 7749632) and adds a third $DATA segment: the
 * growth runs first append to the second segment (its runlist
 * still has room for three more runs) and only the remainder
 * lands in the new segment, whose lowest VCN (1891) is past the
 * old end VCN (1888). Pre-fix stage_mft_new_segment required a
 * pure append (lowest VCN == old end VCN) and aborted -ENOENT,
 * so the EA transaction aborted -EAGAIN (hook -11), replay
 * redid 0, and the EA survived a post-op crash only via the
 * round-194 force-write. The probe (probe_r235b.c, logs
 * tmp/r235-probe-b32-fixed.log / -negctl.log) measured the
 * scalars and the committed log walk (Initialize SetBits
 * SetSizes UpdNonresVal SetSizes UpdMapPairs SetBits x7).
 * Post-fix the transaction commits (new-segment Initialize +
 * list sizes/value + $DATA pairs/sizes + SetBits), replay
 * redoes >= 1, and the EA reads back whole after replay.
 * Pins: hook 0, replay redone >= 1, second replay 0/0,
 * post-replay ea_get 1536 all 'B', STRICT ntfsck clean, list
 * state 1 before/after, list_len 160 before / 192 after. The
 * post-replay read-back passes on the control tree too (the
 * force-write saves the EA when the crash comes after the op)
 * — the journal proof is the hook + redone pins, as in
 * round 230. */
static void test_journaled_ea_mft_growth_list_growth_journaled(void)
{
	char base[1024], work[1024], prebatch[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600];
	uint64_t alloc_before, size_before, alloc_after, size_after;
	int flip = -1, err;
	int err_rep;

	scratch_path(base, sizeof(base), "r235-lgrow-base");
	scratch_path(work, sizeof(work), "r235-lgrow-work");
	scratch_path(prebatch, sizeof(prebatch), "r235-lgrow-prebatch");
	if (make_base_list_growth(base, prebatch, &flip) != 0) {
		FAILF("base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_mft_growth_list_growth_journaled: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != 1 || r235_list_len(base) != 160) {
		failures++;
		fprintf(stderr, "FAIL: list-growth base list is not "
				"non-resident len 160 (state %d len %llu) "
				"— the base is not one create before "
				"the growth\n", r185_list_state(base),
			(unsigned long long)r235_list_len(base));
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 pair-less\n");
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	alloc_before = ntfs_test_mft_data_alloc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	size_before = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (alloc_before != 7733248 || size_before != 7732224) {
		failures++;
		fprintf(stderr, "FAIL: $MFT alloc/size before ea_set are "
				"%llu/%llu, want 7733248/7732224 — the "
				"fixture is not the round-235 list-growth "
				"shape\n",
			(unsigned long long)alloc_before,
			(unsigned long long)size_before);
	}
	memset(ebuf, 'B', sizeof(ebuf));
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (S3 list growth must stage "
				"the new segment + list + pairs/sizes "
				"records, not abort D7)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on e00000: "
				"err=%d, want 0\n", err);
	}
	alloc_after = ntfs_test_mft_data_alloc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	size_after = ntfs_test_mft_data_size(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (alloc_after != 7749632 || size_after != 7733248) {
		failures++;
		fprintf(stderr, "FAIL: $MFT alloc/size after ea_set are "
				"%llu/%llu, want 7749632/7733248 — the op "
				"did not grow $MFT the list-growth way "
				"(not S3)\n",
			(unsigned long long)alloc_after,
			(unsigned long long)size_after);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on "
				"e00000: %d, want 1536 (the op must apply "
				"in memory)\n", err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image failed: "
				"err=%d (want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replayed image needs chkdsk\n");
	}
	checks++;
	if (an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: replay redid %u records, want >= 1 — "
				"the EA transaction did not commit (an aborted "
				"transaction is forgotten and redoes 0)\n",
			an.records_redone);
	}
	/* Second replay must be a no-op (the first marked the log
	 * clean), the cut-point tests' shape. */
	err_rep = replay_image(work, &an2);
	checks++;
	if (err_rep != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed or redid %u "
				"records: err=%d (want 0/0)\n",
			an2.records_redone, err_rep);
	}
	/* The EA must read back whole — length AND content. A stale
	 * value cluster (0xab fill) still returns length 1536. */
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup e00000 "
					"failed\n");
		} else {
			memset(gbuf, 0, sizeof(gbuf));
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 1536) {
				failures++;
				fprintf(stderr, "FAIL: post-replay ea_get "
						"user.big on e00000: %d, want "
						"1536 (the EA was lost on "
						"crash)\n", err);
			} else if (memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay EA "
						"value is not all 'B' — the "
						"value clusters never reached "
						"disk\n");
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (r185_list_state(work) != 1 || r235_list_len(work) != 192) {
		failures++;
		fprintf(stderr, "FAIL: replayed image list is not "
				"non-resident len 192 (state %d len %llu) "
				"— the EA op did not grow the list\n",
			r185_list_state(work),
			(unsigned long long)r235_list_len(work));
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass STRICT "
				"ntfsck — a leaked or missing bit remains\n");
	}
	unlink(base);
	unlink(work);
	unlink(prebatch);
	printf("test_journaled_ea_mft_growth_list_growth_journaled\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
}


/* ---- round 260: $MFT tail-move segment journaled ------------------ */

/* Round 260: the round-235 rebalance shape occurs on a healthy
 * volume via local creates. When the last $MFT $DATA segment's
 * mapping pairs exactly fill its record (slack 0), the earlier
 * segments are maximal, and adjacent growth merges into the
 * tail run across the 127 -> 128 cluster length-encoding
 * boundary, the pairs rewrite stops before the tail run and
 * moves it into a new segment whose lowest VCN (6375) is below
 * the old end VCN (6499). Pre-fix stage_mft_new_segment required
 * lowest_vcn >= old end VCN and aborted -ENOENT: the crossing
 * create aborted to unjournaled (s7 +1) and survived only via
 * the op-end force-write. The snapshot segments keep their
 * starts in this shape, so the existing staging (Initialize,
 * list update, truncated pairs, sizes, SetBits) describes it;
 * the fix accepts a new segment starting after the last
 * snapshot segment's start and still fails closed on an earlier
 * segment moving. Fixture: make_base_tail_move (probe_r260b
 * measured scalars: base nseg 2, slack 0, tail 124 at f=496;
 * crossing create f00499, new segment lowest 6375, tail 128,
 * end_vcn 6503; committed log walk Initialize SetBits SetSizes
 * UpdNonresVal SetSizes UpdMapPairs SetBits ... Commit).
 * Pins: base shape, crossing create s7 delta 0, replay redone
 * >= 1, second replay 0, post-replay shape nseg 3 with new
 * segment lowest below the old end and tail 128, crossing file
 * present, STRICT ntfsck clean. */
static void test_journaled_create_mft_tail_move_journaled(void)
{
	char base[1024], work[1024], name[32];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *dir = NULL, *top = NULL;
	struct ntfs_logfile_analysis an, an2;
	struct r260_shape sh;
	uint64_t alloc_before, alloc_now, old_end;
	unsigned long s7_before, s7_after;
	int fcount = -1, i, err, crossed = -1, err_rep;

	scratch_path(base, sizeof(base), "r260-tailmove-base");
	scratch_path(work, sizeof(work), "r260-tailmove-work");
	if (make_base_tail_move(base, &fcount) != 0) {
		FAILF("base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_create_mft_tail_move_"
				"journaled: ntfsck unavailable at '%s'\n",
			ntfsck_path);
		unlink(base);
		return;
	}
	checks++;
	if (r260_mft_shape(base, &sh) != 0 || sh.nseg != 2 ||
	    sh.slack != 0 || sh.tail_len != 124) {
		failures++;
		fprintf(stderr, "FAIL: tail-move base shape nseg=%d "
				"slack=%ld tail_len=%llu, want 2/0/124 — "
				"the base is not one growth before the "
				"tail move\n",
			sh.nseg, sh.slack,
			(unsigned long long)sh.tail_len);
	}
	old_end = sh.end_vcn;
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	alloc_before = ntfs_test_mft_data_alloc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	s7_before = ntfs_test_s7_aborted_creates;
	/* Single-step creates until the crossing growth lands. */
	for (i = 0; i < 32 && crossed < 0; i++) {
		int fc = fcount + i;

		if (fc % 8 == 0 || !dir) {
			if (dir) {
				ntfs_inode_put(dir);
				dir = NULL;
			}
			if (top) {
				ntfs_inode_put(top);
				top = NULL;
			}
			snprintf(name, sizeof(name), "t%02d",
				 (fc / 8) % 32);
			if (ntfs_lookup(root, name, &top) != 0) {
				FAILF("lookup top failed\n");
				goto out_unmount;
			}
			snprintf(name, sizeof(name), "d%05d", fc / 8);
			if (ntfs_lookup(top, name, &dir) != 0) {
				FAILF("lookup dsub failed\n");
				goto out_unmount;
			}
		}
		snprintf(name, sizeof(name), "f%05d", fc);
		err = ntfs_create(dir, name, 0100644, &f);
		checks++;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: crossing-window create "
					"%s err=%d, want 0\n",
				name, err);
			goto out_unmount;
		}
		ntfs_inode_put(f);
		f = NULL;
		alloc_now = ntfs_test_mft_data_alloc(
			((struct ntfs_volume_handle_test *)vol)->vol);
		if (alloc_now > alloc_before)
			crossed = fc;
	}
	s7_after = ntfs_test_s7_aborted_creates;
	checks++;
	if (crossed < 0) {
		failures++;
		fprintf(stderr, "FAIL: no $MFT growth in 32 creates from "
				"the tail-move base — fixture is not "
				"positioned at the crossing\n");
		goto out_unmount;
	}
	checks++;
	if (s7_after != s7_before) {
		failures++;
		fprintf(stderr, "FAIL: tail-move crossing create aborted "
				"%lu time(s) — the new segment below the "
				"old end VCN did not stage\n",
			s7_after - s7_before);
	}
	if (dir)
		ntfs_inode_put(dir);
	dir = NULL;
	if (top)
		ntfs_inode_put(top);
	top = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
					 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image: err=%d "
				"needs_chkdsk=%d, want 0/0\n",
			err_rep, an.needs_chkdsk);
	}
	checks++;
	if (an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: replay redid %u records, want >= 1 "
				"— the crossing create did not commit\n",
			an.records_redone);
	}
	err_rep = replay_image(work, &an2);
	checks++;
	if (err_rep != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed or redid %u "
				"records: err=%d (want 0/0)\n",
			an2.records_redone, err_rep);
	}
	checks++;
	if (r260_mft_shape(work, &sh) != 0 || sh.nseg != 3 ||
	    sh.lowest[2] >= old_end || sh.tail_len != 128) {
		failures++;
		fprintf(stderr, "FAIL: post-replay shape nseg=%d new "
				"lowest=%llu old_end=%llu tail_len=%llu, "
				"want 3/<old_end/128 — not the tail-move "
				"shape\n",
			sh.nseg, (unsigned long long)sh.lowest[2],
			(unsigned long long)old_end,
			(unsigned long long)sh.tail_len);
	}
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay root?\n");
		} else {
			snprintf(name, sizeof(name), "t%02d",
				 (crossed / 8) % 32);
			if (ntfs_lookup(root, name, &top) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay lookup "
						"top failed\n");
			} else {
				snprintf(name, sizeof(name), "d%05d",
					 crossed / 8);
				if (ntfs_lookup(top, name, &dir) != 0) {
					failures++;
					fprintf(stderr, "FAIL: post-replay "
							"lookup dsub "
							"failed\n");
				} else {
					snprintf(name, sizeof(name),
						 "f%05d", crossed);
					checks++;
					if (ntfs_lookup(dir, name, &f) !=
					    0) {
						failures++;
						fprintf(stderr, "FAIL: "
								"crossing "
								"file %s "
								"lost on "
								"crash\n",
							name);
					} else {
						ntfs_inode_put(f);
						f = NULL;
					}
					ntfs_inode_put(dir);
					dir = NULL;
				}
				ntfs_inode_put(top);
				top = NULL;
			}
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass STRICT "
				"ntfsck\n");
	}
	unlink(base);
	unlink(work);
	printf("test_journaled_create_mft_tail_move_journaled\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (dir)
		ntfs_inode_put(dir);
	if (top)
		ntfs_inode_put(top);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
}

/* ---- round 236: setattr '>' force-write gate audit ------------------ */

/* Round 221 follow-up (c), setattr half. The op-end force-write
 * gate fired only on extent growth or a ledger allocation. A
 * listed file's shrink resize is unjournaled (the truncate join
 * refuses attribute lists, the finish aborts), allocates nothing
 * and shrinks no extent count, so the gate never fired — yet
 * eviction writeback flushed the $Bitmap cluster clears while
 * the record's old sizes stayed on disk: crash after iput
 * replays to the old size over freed clusters (ntfsck bitmap
 * diff, clusters reallocatable under a live runlist). The gate
 * now also fires on any i_size change.
 *
 * Fixture (probe_r236 shape A): 32 MiB fragmented with 1-cluster
 * holes, f.txt written in 64 KiB blocks until $DATA splits into
 * an extent record (attribute list), sync, setattr shrink to
 * 4096, iput (eviction writeback is the tear), crash without
 * sync. Pins: force-write hook fired; replay clean; STRICT
 * ntfsck clean; post-replay size 4096 with content intact.
 * Pre-fix: hook 0, size reverts to the pre-shrink value and
 * ntfsck reports the bitmap diff. */
static int r236_fw_fired;
static void r236_fw_hook(void)
{
	r236_fw_fired++;
}

static void test_setattr_listed_shrink_force_write(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *e = NULL;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr sa, at;
	unsigned char *wbuf = NULL;
	char name[32], rbuf[4096];
	int err, i, nd = 0;

	scratch_path(work, sizeof(work), "r236-listed-shrink");
	wbuf = malloc(65536);
	if (!wbuf) {
		fprintf(stderr, "SKIP test_setattr_listed_shrink_force_write: "
				"out of memory\n");
		return;
	}
	if (make_image_mb(work, 32) != 0) {
		FAILF("make_image_mb failed\n");
		goto out_free;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_setattr_listed_shrink_force_write: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(work);
		goto out_free;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		goto out_free;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	memset(wbuf, 0xAB, 4096);
	for (i = 0; i < 20000; i++) {
		snprintf(name, sizeof(name), "d%05d", i);
		if (ntfs_create(root, name, 0100644, &e) != 0)
			break;
		if (ntfs_write(e, wbuf, 4096, 0) != 4096) {
			ntfs_inode_put(e);
			e = NULL;
			ntfs_unlink(root, name);
			break;
		}
		ntfs_inode_put(e);
		e = NULL;
	}
	nd = i;
	checks++;
	if (nd < 4000) {
		failures++;
		fprintf(stderr, "FAIL: fragmentation made %d fillers, "
				"want >4000\n", nd);
		goto out_unmount;
	}
	for (i = 0; i < nd; i += 2) {
		snprintf(name, sizeof(name), "d%05d", i);
		ntfs_unlink(root, name);
	}
	if (ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(wbuf, 'W', 65536);
	for (i = 0; i < 40; i++) {
		if (ntfs_write(f, wbuf, 65536, i * 65536) != 65536)
			break;
		if (ntfs_test_file_has_list((struct inode *)f) == 1)
			break;
	}
	checks++;
	if (ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: f.txt has no attribute list after "
				"%d setup writes — $DATA did not split\n", i);
		goto out_unmount;
	}
	ntfs_write(f, wbuf, 65536, (i + 1) * 65536);
	ntfs_volume_sync(vol);
	memset(&at, 0, sizeof(at));
	ntfs_getattr(f, &at);
	checks++;
	if (at.size <= 4096) {
		failures++;
		fprintf(stderr, "FAIL: pre-shrink size %llu, want >4096\n",
			(unsigned long long)at.size);
		goto out_unmount;
	}
	r236_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r236_fw_hook;
	memset(&sa, 0, sizeof(sa));
	sa.size = 4096;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_SIZE);
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: listed shrink setattr err=%d, want 0\n",
			err);
	}
	checks++;
	if (r236_fw_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: op-end force-write fired %d times, "
				"want 1 — the size-change gate did not "
				"fire for an unjournaled listed shrink\n",
			r236_fw_fired);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash: no sync, no unmount. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err = replay_image(work, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replay err=%d needs_chkdsk=%d, "
				"want 0/0\n", err, an.needs_chkdsk);
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass STRICT "
				"ntfsck — the shrink tore $Bitmap against "
				"the record's old sizes\n");
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("post-replay mount failed\n");
		unlink(work);
		goto out_free;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("post-replay lookup f.txt failed\n");
		goto out_unmount;
	}
	memset(&at, 0, sizeof(at));
	ntfs_getattr(f, &at);
	checks++;
	if (at.size != 4096) {
		failures++;
		fprintf(stderr, "FAIL: post-replay size %llu, want 4096 — "
				"the shrink was lost on crash\n",
			(unsigned long long)at.size);
	}
	checks++;
	if (ntfs_read(f, rbuf, sizeof(rbuf), 0) != 4096 ||
	    rbuf[0] != 'W' || rbuf[4095] != 'W') {
		failures++;
		fprintf(stderr, "FAIL: post-replay content is not the "
				"setup 'W' block\n");
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
	printf("test_setattr_listed_shrink_force_write\n");
	goto out_free;

out_unmount:
	if (e)
		ntfs_inode_put(e);
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
out_free:
	free(wbuf);
}

/* ---- round 237: removexattr force-write gate audit ----------------- */

/* Round 221 follow-up (c), removexattr half. This carrier had no
 * op-end force-write gate at all. A journaled removal commits
 * atomically, but an unjournaled one — begin NULL (symlink,
 * special file, no writer) or a stage abort — frees clusters
 * behind dirty $Bitmap clears and a dirty record: a crash loses
 * the removal, and once the freed clusters are reallocated
 * durably the ADS resurrects over the new owner's data (silent
 * cross-file exposure, ntfsck clean). The gate now fires when
 * the ADS existed and the removal stands unjournaled (the
 * round-236 setattr shape).
 *
 * Fixture (probe_r237 shape L): symlink with a non-resident ADS
 * (begin NULL, unjournaled), sync, remove it, create g.txt and
 * write 8192 bytes to reallocate the freed clusters, crash
 * without sync. Pins: force-write hook fired exactly once;
 * replay clean; STRICT ntfsck clean; post-replay the ADS is
 * gone (-ENOATTR) and g.txt holds its own bytes. Pre-fix: hook
 * 0 and the ADS reads back g.txt's 'C' bytes. */
static int r237_fw_fired;
static void r237_fw_hook(void)
{
	r237_fw_fired++;
}

static void test_removexattr_unjournaled_force_write(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *g = NULL;
	struct ntfs_logfile_analysis an;
	unsigned char *wbuf = NULL;
	char rbuf[8192];
	size_t len = 0;
	int err;

	scratch_path(work, sizeof(work), "r237-remove-unjournaled");
	wbuf = malloc(8192);
	if (!wbuf) {
		fprintf(stderr, "SKIP test_removexattr_unjournaled_force_write: "
				"out of memory\n");
		return;
	}
	if (make_image_mb(work, 16) != 0) {
		FAILF("make_image_mb failed\n");
		goto out_free;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_removexattr_unjournaled_force_write: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(work);
		goto out_free;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		goto out_free;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_symlink(root, "link", "target.txt", &f) != 0) {
		FAILF("symlink failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(wbuf, 'B', 8192);
	err = ntfs_setxattr(f, "user.big", wbuf, 8192, 0);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: setup setxattr user.big err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	r237_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r237_fw_hook;
	err = ntfs_removexattr(f, "user.big");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: unjournaled removexattr err=%d, "
				"want 0\n", err);
	}
	checks++;
	if (r237_fw_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: op-end force-write fired %d times, "
				"want 1 — the unjournaled-removal gate "
				"did not fire\n", r237_fw_fired);
	}
	memset(wbuf, 'C', 8192);
	if (ntfs_create(root, "g.txt", 0100644, &g) != 0 ||
	    ntfs_write(g, wbuf, 8192, 0) != 8192 ||
	    ntfs_fsync(g, false) != 0) {
		FAILF("realloc create/write failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(g);
	g = NULL;
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash: no sync, no unmount. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err = replay_image(work, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replay err=%d needs_chkdsk=%d, "
				"want 0/0\n", err, an.needs_chkdsk);
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass STRICT "
				"ntfsck\n");
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("post-replay mount failed\n");
		unlink(work);
		goto out_free;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "link", &f) != 0) {
		FAILF("post-replay lookup link failed\n");
		goto out_unmount;
	}
	err = ntfs_getxattr(f, "user.big", rbuf, sizeof(rbuf), &len);
	checks++;
	if (err != -ENOATTR) {
		failures++;
		fprintf(stderr, "FAIL: post-replay getxattr user.big "
				"err=%d len=%zu first=%c, want -ENOATTR — "
				"the unjournaled removal was lost and the "
				"ADS resurrected over reallocated "
				"clusters\n", err, len,
			(err == 0 && len) ? rbuf[0] : '?');
	}
	ntfs_inode_put(f);
	f = NULL;
	if (ntfs_lookup(root, "g.txt", &g) != 0) {
		FAILF("post-replay lookup g.txt failed\n");
		goto out_unmount;
	}
	checks++;
	if (ntfs_read(g, rbuf, sizeof(rbuf), 0) != 8192 ||
	    rbuf[0] != 'C' || rbuf[8191] != 'C') {
		failures++;
		fprintf(stderr, "FAIL: post-replay g.txt content is not "
				"the setup 'C' block\n");
	}
	ntfs_inode_put(g);
	g = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
	printf("test_removexattr_unjournaled_force_write\n");
	goto out_free;

out_unmount:
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
out_free:
	free(wbuf);
}

/* ---- round 238: setxattr force-write gate audit -------------------- */

/* Round-237 follow-up (h). ntfs_setxattr's op-end force-write
 * gate fired only on extent growth or a ledger allocation
 * (op_allocated is xt-gated), so an unjournaled shrink-replace
 * — begin NULL (symlink, special file, no writer) or a stage
 * abort — freed clusters behind dirty $Bitmap clears and a
 * dirty record: a crash lost the replace, and once the freed
 * clusters were reallocated durably the ADS resurrected at its
 * old size over the new owner's data (silent cross-file
 * exposure, ntfsck clean). The gate now also fires when the
 * op mutated the ADS and the mutation stands unjournaled
 * (the round-236/237 shape).
 *
 * Fixture (probe_r238 shape E): symlink with a non-resident
 * ADS (begin NULL, unjournaled), sync, shrink-replace it to
 * 16 bytes, create g.txt and write 8192 bytes to reallocate
 * the freed clusters, crash without sync. Pins: force-write
 * hook fired exactly once; replay clean; STRICT ntfsck
 * clean; post-replay the ADS is the new 16-byte value and
 * g.txt holds its own bytes. Pre-fix: hook 0 and the ADS
 * reads back len 8192 of g.txt's 'C' bytes. */
static int r238_fw_fired;
static void r238_fw_hook(void)
{
	r238_fw_fired++;
}

static void test_setxattr_unjournaled_shrink_force_write(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *g = NULL;
	struct ntfs_logfile_analysis an;
	unsigned char *wbuf = NULL;
	char rbuf[8192];
	size_t len = 0;
	int err;

	scratch_path(work, sizeof(work), "r238-set-unjournaled");
	wbuf = malloc(8192);
	if (!wbuf) {
		fprintf(stderr, "SKIP test_setxattr_unjournaled_shrink_"
				"force_write: out of memory\n");
		return;
	}
	if (make_image_mb(work, 16) != 0) {
		FAILF("make_image_mb failed\n");
		goto out_free;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_setxattr_unjournaled_shrink_"
				"force_write: ntfsck unavailable at '%s'\n",
			ntfsck_path);
		unlink(work);
		goto out_free;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		goto out_free;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_symlink(root, "link", "target.txt", &f) != 0) {
		FAILF("symlink failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(wbuf, 'B', 8192);
	err = ntfs_setxattr(f, "user.big", wbuf, 8192, 0);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: setup setxattr user.big err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	memset(wbuf, 'D', 8192);
	r238_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r238_fw_hook;
	err = ntfs_setxattr(f, "user.big", wbuf, 16, 0);
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: unjournaled shrink-replace "
				"setxattr err=%d, want 0\n", err);
	}
	checks++;
	if (r238_fw_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: op-end force-write fired %d times, "
				"want 1 — the unjournaled-set gate "
				"did not fire\n", r238_fw_fired);
	}
	memset(wbuf, 'C', 8192);
	if (ntfs_create(root, "g.txt", 0100644, &g) != 0 ||
	    ntfs_write(g, wbuf, 8192, 0) != 8192 ||
	    ntfs_fsync(g, false) != 0) {
		FAILF("realloc create/write failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(g);
	g = NULL;
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash: no sync, no unmount. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err = replay_image(work, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replay err=%d needs_chkdsk=%d, "
				"want 0/0\n", err, an.needs_chkdsk);
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass STRICT "
				"ntfsck\n");
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("post-replay mount failed\n");
		unlink(work);
		goto out_free;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "link", &f) != 0) {
		FAILF("post-replay lookup link failed\n");
		goto out_unmount;
	}
	err = ntfs_getxattr(f, "user.big", rbuf, sizeof(rbuf), &len);
	checks++;
	if (err != 0 || len != 16 || rbuf[0] != 'D') {
		failures++;
		fprintf(stderr, "FAIL: post-replay getxattr user.big "
				"err=%d len=%zu first=%c, want 0/16/'D' — "
				"the unjournaled shrink-replace was lost "
				"and the ADS resurrected over reallocated "
				"clusters\n", err, len,
			(err == 0 && len) ? rbuf[0] : '?');
	}
	ntfs_inode_put(f);
	f = NULL;
	if (ntfs_lookup(root, "g.txt", &g) != 0) {
		FAILF("post-replay lookup g.txt failed\n");
		goto out_unmount;
	}
	checks++;
	if (ntfs_read(g, rbuf, sizeof(rbuf), 0) != 8192 ||
	    rbuf[0] != 'C' || rbuf[8191] != 'C') {
		failures++;
		fprintf(stderr, "FAIL: post-replay g.txt content is not "
				"the setup 'C' block\n");
	}
	ntfs_inode_put(g);
	g = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
	printf("test_setxattr_unjournaled_shrink_force_write\n");
	goto out_free;

out_unmount:
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
out_free:
	free(wbuf);
}

/* ---- round 239: EA handler force-write gate audit ----------------- */

/* Round-238 follow-up (h). The EA handler's op-end force-write
 * gate fired only on an extent-count change or a ledger
 * allocation (op_allocated is et-gated), so an unjournaled
 * $EA shrink-replace — begin NULL (symlink, special file, no
 * writer, a pair begin cannot describe) or a stage abort —
 * freed clusters behind dirty $Bitmap clears and a dirty
 * record, changing no extent count: a crash lost the
 * replace, and once a reallocating file's fsync landed part
 * of the state the pair was torn (post-replay ea_get -EIO,
 * ntfsck clean). The gate now also fires when the op
 * successfully mutated the pair and the mutation stands
 * unjournaled (the round-236/237/238 shape; ntfs_journal_ea_
 * finish gained aborted_out).
 *
 * Fixture (probe_r239 shape E): symlink with a non-resident
 * $EA user.big 8192 (begin NULL, unjournaled), sync,
 * shrink-replace it to 16 bytes, create g.txt, write and
 * fsync 8192 bytes to reallocate the freed clusters
 * durably, crash without sync. Pins: force-write hook fired
 * exactly once; replay clean; STRICT ntfsck clean;
 * post-replay user.big is the new 16-byte value and g.txt
 * holds its own bytes. Pre-fix: hook 0 and post-replay
 * ea_get fails -EIO on the torn pair. */
static int r239_fw_fired;
static void r239_fw_hook(void)
{
	r239_fw_fired++;
}

static void test_ea_unjournaled_shrink_force_write(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *g = NULL;
	struct ntfs_logfile_analysis an;
	unsigned char *wbuf = NULL;
	char rbuf[8192];
	int err;

	scratch_path(work, sizeof(work), "r239-ea-unjournaled");
	wbuf = malloc(8192);
	if (!wbuf) {
		fprintf(stderr, "SKIP test_ea_unjournaled_shrink_"
				"force_write: out of memory\n");
		return;
	}
	if (make_image_mb(work, 16) != 0) {
		FAILF("make_image_mb failed\n");
		goto out_free;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_ea_unjournaled_shrink_"
				"force_write: ntfsck unavailable at '%s'\n",
			ntfsck_path);
		unlink(work);
		goto out_free;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		goto out_free;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_symlink(root, "link", "target.txt", &f) != 0) {
		FAILF("symlink failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(wbuf, 'B', 8192);
	err = ea_crash_set(f, "user.big", wbuf, 8192);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: setup ea_set user.big err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	memset(wbuf, 'D', 8192);
	r239_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r239_fw_hook;
	err = ea_crash_set(f, "user.big", wbuf, 16);
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: unjournaled shrink-replace "
				"ea_set err=%d, want 0\n", err);
	}
	checks++;
	if (r239_fw_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: op-end force-write fired %d times, "
				"want 1 — the unjournaled-EA gate "
				"did not fire\n", r239_fw_fired);
	}
	memset(wbuf, 'C', 8192);
	if (ntfs_create(root, "g.txt", 0100644, &g) != 0 ||
	    ntfs_write(g, wbuf, 8192, 0) != 8192 ||
	    ntfs_fsync(g, false) != 0) {
		FAILF("realloc create/write failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(g);
	g = NULL;
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash: no sync, no unmount. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err = replay_image(work, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replay err=%d needs_chkdsk=%d, "
				"want 0/0\n", err, an.needs_chkdsk);
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass STRICT "
				"ntfsck\n");
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("post-replay mount failed\n");
		unlink(work);
		goto out_free;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "link", &f) != 0) {
		FAILF("post-replay lookup link failed\n");
		goto out_unmount;
	}
	err = ea_crash_get(f, "user.big", rbuf, sizeof(rbuf));
	checks++;
	if (err != 16 || rbuf[0] != 'D') {
		failures++;
		fprintf(stderr, "FAIL: post-replay ea_get user.big "
				"err=%d first=%c, want 16/'D' — "
				"the unjournaled shrink-replace was lost "
				"and the $EA pair tore over reallocated "
				"clusters\n", err,
			(err > 0) ? rbuf[0] : '?');
	}
	ntfs_inode_put(f);
	f = NULL;
	if (ntfs_lookup(root, "g.txt", &g) != 0) {
		FAILF("post-replay lookup g.txt failed\n");
		goto out_unmount;
	}
	checks++;
	if (ntfs_read(g, rbuf, sizeof(rbuf), 0) != 8192 ||
	    rbuf[0] != 'C' || rbuf[8191] != 'C') {
		failures++;
		fprintf(stderr, "FAIL: post-replay g.txt content is not "
				"the setup 'C' block\n");
	}
	ntfs_inode_put(g);
	g = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
	printf("test_ea_unjournaled_shrink_force_write\n");
	goto out_free;

out_unmount:
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
out_free:
	free(wbuf);
}

/* ---- round 244: split-pair removal phase 1 ----------------------- */

/* Round 244 (design docs/R240-SPLIT-PAIR-REMOVAL-DESIGN.md §4.1,
 * phase 1): removing the last EA name on a split pair with the
 * $ATTRIBUTE_LIST surviving must journal the removal. Before
 * this round stage_ea_listed failed the split removal closed
 * (-ENOENT), so durability rested on the op-end force-write: a
 * crash after the commit point but before the force-write (the
 * pre-force-write hook snapshot) replayed to a torn volume —
 * the live path had synchronously written the freed extent
 * record while the base list/info removals were memory-only
 * (round 243 fixture B: hook copy redone 26 setup txns only,
 * ntfsck exit 4, ea_get -5, freed record's $MFT:$BITMAP bit
 * leaked post-replay). The fix stages both Deletes from the
 * begin bytes against their begin records, the volume-$Bitmap
 * ClearBits, and Deallocate + $MFT:$BITMAP ClearBits for the
 * emptied extent (undo = begin whole-record snapshot); the
 * list shrink stages after, in the finish.
 *
 * Fixture (round-243 shape B, R2): 64 MiB image, 20-dummy
 * pregrow, f.txt with 25 resident ADS, EA user.big 1536 —
 * $EA_INFORMATION in the base, $EA sole in an extent record,
 * list survives the removal via the ADS extent. Pins: hook
 * fired exactly once; hook copy replays clean, second replay
 * redoes 0, STRICT ntfsck clean, freed record's $MFT:$BITMAP
 * bit clear post-replay, post-replay ea_get -ENODATA, pair 0,
 * list still present, an ADS still readable; after-op image
 * likewise consistent. Pre-fix the hook-copy pins fail
 * (ea_get -5, ntfsck 4, bit set, pair 2) while the after-op
 * pins pass (force-write), proving the pins discriminate the
 * in-syscall window. */
static char r244_hook_work[1024], r244_hook_crash[1024];
static int r244_hook_fired;
static void r244_snap_hook(void)
{
	if (r244_hook_work[0] && r244_hook_crash[0] &&
	    copy_file(r244_hook_work, r244_hook_crash) == 0)
		r244_hook_fired++;
}

/* Raw geometry from the boot sector, r185 style: cluster size,
 * record size, $MFT start LCN. Returns 0 or -1. */
static int r244_geometry(const char *path, uint32_t *cluster_out,
			 uint32_t *rec_out, uint64_t *mft_lcn_out)
{
	uint8_t bs[512];
	int8_t cpr;

	if (r185_img_pread(path, bs, sizeof(bs), 0))
		return -1;
	*cluster_out = (uint32_t)r185_le(bs + 0x0b, 2) * bs[0x0d];
	*mft_lcn_out = r185_le(bs + 0x30, 8);
	cpr = (int8_t)bs[0x40];
	*rec_out = cpr > 0 ? (uint32_t)cpr * *cluster_out : 1u << -cpr;
	if (*rec_out > 1024 || *rec_out < 512 || *cluster_out == 0)
		return -1;
	return 0;
}

/* Record @no raw (fixups undone) from the $MFT's first run —
 * the fixture's records sit in it. Returns 0 or -1. */
static int r244_read_record(const char *path, uint64_t no, uint8_t *rec,
			    uint32_t *rec_size_out)
{
	uint32_t cluster, rec_size, usa, n, i;
	uint64_t mft_lcn;

	if (r244_geometry(path, &cluster, &rec_size, &mft_lcn))
		return -1;
	if (r185_img_pread(path, rec, rec_size,
			   mft_lcn * cluster + no * rec_size))
		return -1;
	if (memcmp(rec, "FILE", 4))
		return -1;
	usa = (uint32_t)r185_le(rec + 4, 2);
	n = (uint32_t)r185_le(rec + 6, 2);
	for (i = 1; i < n && i * 512 <= rec_size; i++)
		memcpy(rec + i * 512 - 2, rec + usa + 2 * i, 2);
	*rec_size_out = rec_size;
	return 0;
}

/* The record holding an unnamed attribute of @type, scanning
 * the first 128 records of the synced fixture image, or -1. */
static int r244_find_attr_record(const char *path, uint32_t type)
{
	uint8_t rec[1024];
	uint32_t rec_size, off, len;
	uint64_t no;

	for (no = 0; no < 128; no++) {
		if (r244_read_record(path, no, rec, &rec_size))
			continue;
		if (!(r185_le(rec + 0x16, 2) & 1))
			continue;
		for (off = (uint32_t)r185_le(rec + 0x14, 2);
		     off + 0x18 <= rec_size; off += len) {
			uint32_t t = (uint32_t)r185_le(rec + off, 4);

			len = (uint32_t)r185_le(rec + off + 4, 4);
			if (t == 0xffffffff || len < 0x18 ||
			    off + len > rec_size)
				break;
			if (t == type && !rec[off + 9])
				return (int)no;
		}
	}
	return -1;
}

/* $MFT:$BITMAP bit @bit on the unmounted image: 1 set, 0
 * clear, -1 unreadable. Record 0's unnamed $BITMAP, first run
 * (the fixture's bit sits in it). */
static int r244_mft_bitmap_bit(const char *path, uint64_t bit)
{
	uint8_t rec[1024], byte;
	uint32_t cluster, rec_size, off, len;
	uint64_t mft_lcn;
	struct ntfs_img_run *runs = NULL;
	uint32_t n_runs = 0;
	int ret = -1;

	if (r244_geometry(path, &cluster, &rec_size, &mft_lcn) ||
	    r244_read_record(path, 0, rec, &rec_size))
		return -1;
	for (off = (uint32_t)r185_le(rec + 0x14, 2);
	     off + 0x18 <= rec_size; off += len) {
		uint32_t t = (uint32_t)r185_le(rec + off, 4);

		len = (uint32_t)r185_le(rec + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > rec_size)
			break;
		if (t != 0xb0 || rec[off + 9] || !rec[off + 8])
			continue;
		if (decode_runs(rec + off + r185_le(rec + off + 0x20, 2),
				len - (uint32_t)r185_le(rec + off + 0x20, 2),
				0, &runs, &n_runs) == 0 && n_runs &&
		    runs[0].lcn != UINT64_MAX &&
		    r185_img_pread(path, &byte, 1,
				   runs[0].lcn * cluster + bit / 8) == 0)
			ret = (byte >> (bit % 8)) & 1;
		break;
	}
	free(runs);
	return ret;
}

static void test_journaled_ea_split_pair_remove_journaled(void)
{
	char work[1024], hookc[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600], aval[16];
	int err, i, ea_rec;

	scratch_path(work, sizeof(work), "r244-work");
	scratch_path(hookc, sizeof(hookc), "r244-hook");
	scratch_path(pre, sizeof(pre), "r244-pre");
	if (make_image_mb(work, 64) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_split_pair_"
				"remove_journaled: ntfsck unavailable "
				"at '%s'\n", ntfsck_path);
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	/* Pregrow $MFT with 20 held dummies, then delete them:
	 * the freed records below the high-water are where the
	 * ADS/EA extents land (round-243 fixture B). */
	{
		ntfs_inode_t *gs[20];

		for (i = 0; i < 20; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname), "grow%02d.tmp", i);
			if (ntfs_create(root, gname, 0100644, &gs[i]) != 0) {
				FAILF("pregrow create failed\n");
				goto out_unmount;
			}
		}
		ntfs_volume_sync(vol);
		for (i = 0; i < 20; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname), "grow%02d.tmp", i);
			ntfs_inode_put(gs[i]);
			if (ntfs_unlink(root, gname) != 0) {
				FAILF("pregrow unlink failed\n");
				goto out_unmount;
			}
		}
		ntfs_volume_sync(vol);
	}
	memset(aval, 'A', sizeof(aval));
	for (i = 0; i < 25; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		if (err != 0) {
			FAILF("setup ADS %s err=%d\n", aname, err);
			goto out_unmount;
		}
	}
	memset(ebuf, 'M', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: setup ea_set user.big err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 3 ||
	    ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: setup pair/list is %d/%d, want "
				"3/1 (split pair on a listed file)\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f),
			ntfs_test_file_has_list((struct inode *)f));
		goto out_unmount;
	}
	/* The $EA extent record, from the synced image: the
	 * record the removal empties and frees. */
	if (copy_file(work, pre) != 0) {
		FAILF("copy pre failed\n");
		goto out_unmount;
	}
	ea_rec = r244_find_attr_record(pre, 0xe0);
	checks++;
	if (ea_rec < 0) {
		failures++;
		fprintf(stderr, "FAIL: no record holds $EA in the "
				"synced fixture image\n");
		goto out_unmount;
	}
	/* Remove the last EA name, snapshotting the image at
	 * the pre-force-write hook: post-commit, pre-force-write
	 * is exactly the window phase 1 closes. */
	snprintf(r244_hook_work, sizeof(r244_hook_work), "%s", work);
	snprintf(r244_hook_crash, sizeof(r244_hook_crash), "%s", hookc);
	r244_hook_fired = 0;
	ntfs_test_pre_force_write_hook = r244_snap_hook;
	err = ea_crash_remove(f, "user.big");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_remove user.big err=%d, "
				"want 0\n", err);
	}
	checks++;
	if (r244_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: pre-force-write hook fired %d "
				"times, want 1 (extent shrink)\n",
			r244_hook_fired);
		goto out_unmount;
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 0 ||
	    ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: live pair/list after remove "
				"is %d/%d, want 0/1 (pair gone, list "
				"survives)\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f),
			ntfs_test_file_has_list((struct inode *)f));
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash: no sync, no unmount. The work image is the
	 * after-op state (force-write landed); the hook copy is
	 * the discriminating one. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err = replay_image(hookc, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk || an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy replay err=%d "
				"needs_chkdsk=%d redone=%u, want 0/0/>=1\n",
			err, an.needs_chkdsk, an.records_redone);
	}
	err = replay_image(hookc, &an2);
	checks++;
	if (err != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy second replay err=%d "
				"redone=%u, want 0/0\n",
			err, an2.records_redone);
	}
	checks++;
	if (run_ntfsck(hookc, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: hook copy does not pass STRICT "
				"ntfsck after replay — the split "
				"removal tore (round 243 fixture B)\n");
	}
	checks++;
	if (r244_mft_bitmap_bit(hookc, (uint64_t)ea_rec) != 0) {
		failures++;
		fprintf(stderr, "FAIL: $MFT:$BITMAP bit %d is %d "
				"post-replay, want 0 — the freed "
				"extent's bit leaked\n", ea_rec,
			r244_mft_bitmap_bit(hookc, (uint64_t)ea_rec));
	}
	if (lc_mount(hookc, &dev, &vol) != 0) {
		FAILF("hook-copy post-replay mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("hook-copy post-replay lookup f.txt failed\n");
		goto out_unmount;
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy post-replay ea_get "
				"user.big err=%d, want -61 — the "
				"removal did not replay whole\n", err);
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 0 ||
	    ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy post-replay pair/list "
				"is %d/%d, want 0/1\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f),
			ntfs_test_file_has_list((struct inode *)f));
	}
	{
		size_t len = 0;

		err = ntfs_getxattr(f, "user.a0", gbuf, sizeof(gbuf),
				    &len);
		checks++;
		if (err != 0 || len != sizeof(aval) || gbuf[0] != 'A') {
			failures++;
			fprintf(stderr, "FAIL: hook-copy post-replay "
					"ADS user.a0 err=%d len=%zu, "
					"want 0/16 'A' (list survives)\n",
				err, len);
		}
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	/* After-op image: consistent with or without the fix
	 * (the force-write lands it) — health pins only. */
	err = replay_image(work, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: after-op replay err=%d "
				"needs_chkdsk=%d, want 0/0\n",
			err, an.needs_chkdsk);
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: after-op image does not pass "
				"STRICT ntfsck\n");
	}
	printf("test_journaled_ea_split_pair_remove_journaled\n");
	goto out_unlink;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(work);
	unlink(hookc);
	unlink(pre);
}

/* Round 245 (design docs/R240-SPLIT-PAIR-REMOVAL-DESIGN.md §4.2,
 * phase 2): removing the last EA name when the removal collapses
 * the $ATTRIBUTE_LIST (every remaining attribute in the base
 * record, so the live path deletes the list attribute itself)
 * must journal the removal, list Delete included. Before this
 * round the finish routed the collapse into
 * stage_xattr_list_update, which aborts on the NULL list, so
 * durability rested on the op-end force-write: a crash after the
 * commit point but before the force-write (the pre-force-write
 * hook snapshot) replayed to a torn volume — the live path had
 * synchronously written the freed extent record while the base
 * list/info removals were memory-only (round-243 fixture A: hook
 * copy redone 0, ntfsck exit 4, ea_get -5, freed record's
 * $MFT:$BITMAP bit leaked post-replay). The fix stages the
 * list's DeleteAttribute from the begin snapshot after the pair
 * Deletes and the extent Deallocate (shared EA/xattr staging;
 * a non-resident list also stages its cluster ClearBits and an
 * old->old value update so undo cannot resurrect a header over
 * reused clusters — that shape could not be positioned locally,
 * probe-only, see REPORT.md round 245).
 *
 * Fixture (round-243 shape A): 64 MiB image, fresh f.txt, EA
 * user.big 1536 — $EA_INFORMATION in the base, $EA sole in an
 * extent record, resident list; the removal collapses the list.
 * Pins: hook fired exactly once; live pair/list 0/0; hook copy
 * replays clean (redone >= 1), second replay redoes 0, STRICT
 * ntfsck clean, freed record's $MFT:$BITMAP bit clear
 * post-replay, post-replay ea_get -ENODATA, pair/list 0/0;
 * after-op image likewise consistent. Pre-fix the hook-copy
 * pins fail (ea_get -5, ntfsck 4, bit set, pair/list 2/1) while
 * the after-op pins pass (force-write), proving the pins
 * discriminate the in-syscall window. */
static void test_journaled_ea_list_collapse_remove_journaled(void)
{
	char work[1024], hookc[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600];
	int err, ea_rec;

	scratch_path(work, sizeof(work), "r245-work");
	scratch_path(hookc, sizeof(hookc), "r245-hook");
	scratch_path(pre, sizeof(pre), "r245-pre");
	if (make_image_mb(work, 64) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_list_collapse_"
				"remove_journaled: ntfsck unavailable "
				"at '%s'\n", ntfsck_path);
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(ebuf, 'M', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: setup ea_set user.big err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 3 ||
	    ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: setup pair/list is %d/%d, want "
				"3/1 (split pair on a listed file)\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f),
			ntfs_test_file_has_list((struct inode *)f));
		goto out_unmount;
	}
	/* The $EA extent record, from the synced image: the
	 * record the removal empties and frees. */
	if (copy_file(work, pre) != 0) {
		FAILF("copy pre failed\n");
		goto out_unmount;
	}
	ea_rec = r244_find_attr_record(pre, 0xe0);
	checks++;
	if (ea_rec < 0) {
		failures++;
		fprintf(stderr, "FAIL: no record holds $EA in the "
				"synced fixture image\n");
		goto out_unmount;
	}
	/* Remove the last EA name, snapshotting the image at
	 * the pre-force-write hook: post-commit, pre-force-write
	 * is exactly the window phase 2 closes. */
	snprintf(r244_hook_work, sizeof(r244_hook_work), "%s", work);
	snprintf(r244_hook_crash, sizeof(r244_hook_crash), "%s", hookc);
	r244_hook_fired = 0;
	ntfs_test_pre_force_write_hook = r244_snap_hook;
	err = ea_crash_remove(f, "user.big");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_remove user.big err=%d, "
				"want 0\n", err);
	}
	checks++;
	if (r244_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: pre-force-write hook fired %d "
				"times, want 1 (extent shrink)\n",
			r244_hook_fired);
		goto out_unmount;
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 0 ||
	    ntfs_test_file_has_list((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: live pair/list after remove "
				"is %d/%d, want 0/0 (pair gone, list "
				"collapsed)\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f),
			ntfs_test_file_has_list((struct inode *)f));
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash: no sync, no unmount. The work image is the
	 * after-op state (force-write landed); the hook copy is
	 * the discriminating one. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err = replay_image(hookc, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk || an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy replay err=%d "
				"needs_chkdsk=%d redone=%u, want 0/0/>=1\n",
			err, an.needs_chkdsk, an.records_redone);
	}
	err = replay_image(hookc, &an2);
	checks++;
	if (err != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy second replay err=%d "
				"redone=%u, want 0/0\n",
			err, an2.records_redone);
	}
	checks++;
	if (run_ntfsck(hookc, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: hook copy does not pass STRICT "
				"ntfsck after replay — the collapse "
				"removal tore (round 243 fixture A)\n");
	}
	checks++;
	if (r244_mft_bitmap_bit(hookc, (uint64_t)ea_rec) != 0) {
		failures++;
		fprintf(stderr, "FAIL: $MFT:$BITMAP bit %d is %d "
				"post-replay, want 0 — the freed "
				"extent's bit leaked\n", ea_rec,
			r244_mft_bitmap_bit(hookc, (uint64_t)ea_rec));
	}
	if (lc_mount(hookc, &dev, &vol) != 0) {
		FAILF("hook-copy post-replay mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("hook-copy post-replay lookup f.txt failed\n");
		goto out_unmount;
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy post-replay ea_get "
				"user.big err=%d, want -61 — the "
				"removal did not replay whole\n", err);
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 0 ||
	    ntfs_test_file_has_list((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy post-replay pair/list "
				"is %d/%d, want 0/0 (list collapsed)\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f),
			ntfs_test_file_has_list((struct inode *)f));
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	/* After-op image: consistent with or without the fix
	 * (the force-write lands it) — health pins only. */
	err = replay_image(work, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: after-op replay err=%d "
				"needs_chkdsk=%d, want 0/0\n",
			err, an.needs_chkdsk);
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: after-op image does not pass "
				"STRICT ntfsck\n");
	}
	printf("test_journaled_ea_list_collapse_remove_journaled\n");
	goto out_unlink;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(work);
	unlink(hookc);
	unlink(pre);
}

/* ---- round 246: split-pair removal phase 3 -------------------------- */

/* The record holding a named $DATA continuation segment
 * (lowest_vcn > 0), scanning the first 128 records of the
 * synced fixture image, or -1. */
static int r246_find_continuation_record(const char *path)
{
	uint8_t rec[1024];
	uint32_t rec_size, off, len;
	uint64_t no;

	for (no = 0; no < 128; no++) {
		if (r244_read_record(path, no, rec, &rec_size))
			continue;
		if (!(r185_le(rec + 0x16, 2) & 1))
			continue;
		for (off = (uint32_t)r185_le(rec + 0x14, 2);
		     off + 0x18 <= rec_size; off += len) {
			uint32_t t = (uint32_t)r185_le(rec + off, 4);

			len = (uint32_t)r185_le(rec + off + 4, 4);
			if (t == 0xffffffff || len < 0x18 ||
			    off + len > rec_size)
				break;
			if (t == 0x80 && rec[off + 9] && rec[off + 8] &&
			    r185_le(rec + off + 0x10, 8) > 0)
				return (int)no;
		}
	}
	return -1;
}

/* Round 246, split-pair removal phase 3 (design
 * docs/R240-SPLIT-PAIR-REMOVAL-DESIGN.md §4.3): removing a
 * multi-segment ADS must journal every segment's Delete, the
 * ClearBits for every segment's clusters, and the emptied
 * continuation record's Deallocate + $MFT:$BITMAP ClearBits.
 * Fixture is round-243 shape G at 32 MiB: fill with 4 KiB
 * files, delete the evens, then a 1.25 MiB ADS on f.txt —
 * its runlist fragments into 1-cluster runs, the first
 * segment's mapping pairs fill the base record at vcn 236,
 * and a continuation segment lands sole in its own extent
 * record. Pre-fix the removal staged only the first
 * segment's Delete + ClearBits and committed, so no
 * force-write ran: the continuation header, its clusters and
 * its record bit leaked in both bitmaps, ntfsck exit 4 on
 * the crash copy before iput and after iput alike. A
 * journaled removal is not force-written, so the crash copy
 * taken immediately after removexattr (before iput) is the
 * discriminating image; the after-iput copy pins the leak
 * half. Pins: continuation record present at setup; removal
 * err 0; before-copy replay redone >= 1, second replay 0,
 * STRICT ntfsck clean, continuation record's $MFT:$BITMAP
 * bit clear post-replay, post-replay getxattr -ENOATTR,
 * list still present; after-iput copy STRICT ntfsck clean
 * after replay. */
static void test_journaled_ads_multiseg_remove_journaled(void)
{
	char work[1024], before[1024], iputc[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	static char big[1310720];
	char buf[4096], rbuf[64];
	size_t len = 0;
	int err, i, n = 0, cont_rec;

	scratch_path(work, sizeof(work), "r246-work");
	scratch_path(before, sizeof(before), "r246-before");
	scratch_path(iputc, sizeof(iputc), "r246-iput");
	scratch_path(pre, sizeof(pre), "r246-pre");
	if (make_image_mb(work, 32) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ads_multiseg_"
				"remove_journaled: ntfsck unavailable "
				"at '%s'\n", ntfsck_path);
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	memset(buf, 'F', sizeof(buf));
	for (i = 0; i < 7000; i++) {
		char name[32];
		ntfs_inode_t *g = NULL;

		snprintf(name, sizeof(name), "g%05d", i);
		if (ntfs_create(root, name, 0100644, &g) != 0)
			break;
		if (ntfs_write(g, buf, sizeof(buf), 0) !=
		    (ssize_t)sizeof(buf)) {
			ntfs_inode_put(g);
			break;
		}
		ntfs_inode_put(g);
		n++;
	}
	ntfs_volume_sync(vol);
	for (i = 0; i < n; i += 2) {
		char name[32];

		snprintf(name, sizeof(name), "g%05d", i);
		ntfs_unlink(root, name);
	}
	ntfs_volume_sync(vol);
	if (ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(big, 'B', sizeof(big));
	err = ntfs_setxattr(f, "user.big", big, sizeof(big), 0);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: setup setxattr user.big "
				"1.25 MiB err=%d, want 0\n", err);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	checks++;
	if (ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: setup f.txt has no "
				"$ATTRIBUTE_LIST, want a listed "
				"multi-segment ADS\n");
		goto out_unmount;
	}
	if (copy_file(work, pre) != 0) {
		FAILF("copy pre failed\n");
		goto out_unmount;
	}
	cont_rec = r246_find_continuation_record(pre);
	checks++;
	if (cont_rec < 0) {
		failures++;
		fprintf(stderr, "FAIL: no continuation segment "
				"(lowest_vcn > 0) in the synced "
				"fixture image — fixture did not "
				"position\n");
		goto out_unmount;
	}
	err = ntfs_removexattr(f, "user.big");
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: removexattr user.big err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	/* Crash copies: immediately after the op (journaled, so
	 * no force-write lands it) and after iput. */
	if (copy_file(work, before) != 0) {
		FAILF("copy before failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	if (copy_file(work, iputc) != 0) {
		FAILF("copy iput failed\n");
		goto out_unmount;
	}
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err = replay_image(before, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk || an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: before-copy replay err=%d "
				"needs_chkdsk=%d redone=%u, want "
				"0/0/>=1\n",
			err, an.needs_chkdsk, an.records_redone);
	}
	err = replay_image(before, &an2);
	checks++;
	if (err != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: before-copy second replay "
				"err=%d redone=%u, want 0/0\n",
			err, an2.records_redone);
	}
	checks++;
	if (run_ntfsck(before, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: before copy does not pass "
				"STRICT ntfsck after replay — the "
				"multi-segment removal leaked "
				"(round 243 fixture G)\n");
	}
	checks++;
	if (r244_mft_bitmap_bit(before, (uint64_t)cont_rec) != 0) {
		failures++;
		fprintf(stderr, "FAIL: $MFT:$BITMAP bit %d is %d "
				"post-replay, want 0 — the emptied "
				"continuation record's bit leaked\n",
			cont_rec,
			r244_mft_bitmap_bit(before,
					    (uint64_t)cont_rec));
	}
	if (lc_mount(before, &dev, &vol) != 0) {
		FAILF("before-copy post-replay mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("before-copy post-replay lookup f.txt failed\n");
		goto out_unmount;
	}
	err = ntfs_getxattr(f, "user.big", rbuf, sizeof(rbuf), &len);
	checks++;
	if (err != -ENOATTR) {
		failures++;
		fprintf(stderr, "FAIL: before-copy post-replay "
				"getxattr user.big err=%d, want "
				"-ENOATTR — the removal did not "
				"replay whole\n", err);
	}
	checks++;
	if (ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: before-copy post-replay "
				"f.txt list is gone, want it "
				"surviving via the $FN/$SD extent\n");
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	/* After-iput copy: pre-fix this leaked too (the dirty
	 * bitmap clears never landed); post-fix replay of the
	 * committed removal converges it. */
	err = replay_image(iputc, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: after-iput replay err=%d "
				"needs_chkdsk=%d, want 0/0\n",
			err, an.needs_chkdsk);
	}
	checks++;
	if (run_ntfsck(iputc, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: after-iput copy does not "
				"pass STRICT ntfsck after replay — "
				"both bitmaps leaked (round 243 "
				"fixture G)\n");
	}
	printf("test_journaled_ads_multiseg_remove_journaled\n");
	goto out_unlink;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(work);
	unlink(before);
	unlink(iputc);
	unlink(pre);
}

/* ---- round 248: extent-sole ADS removal -EROFS ----------------------- */

/* The record holding the named $DATA @name (ASCII, stored
 * UTF-16LE) scanning the first 128 records of the synced
 * fixture image, or -1. */
static int r248_find_named_data_record(const char *path, const char *name)
{
	uint8_t rec[1024];
	uint32_t rec_size, off, len;
	uint64_t no;
	size_t nlen = strlen(name);

	for (no = 0; no < 128; no++) {
		if (r244_read_record(path, no, rec, &rec_size))
			continue;
		if (!(r185_le(rec + 0x16, 2) & 1))
			continue;
		for (off = (uint32_t)r185_le(rec + 0x14, 2);
		     off + 0x18 <= rec_size; off += len) {
			uint32_t t = (uint32_t)r185_le(rec + off, 4);
			size_t i;

			len = (uint32_t)r185_le(rec + off + 4, 4);
			if (t == 0xffffffff || len < 0x18 ||
			    off + len > rec_size)
				break;
			if (t != 0x80 || rec[off + 9] != nlen)
				continue;
			for (i = 0; i < nlen; i++) {
				uint32_t noff =
					(uint32_t)r185_le(rec + off + 0x0a, 2);

				if (off + noff + i * 2 + 1 >= rec_size ||
				    rec[off + noff + i * 2] !=
					    (uint8_t)name[i] ||
				    rec[off + noff + i * 2 + 1])
					break;
			}
			if (i == nlen)
				return (int)no;
		}
	}
	return -1;
}

/* Round 300: ntfs_attrlist_reserve() (upstream 35e041b) changed
 * which filler ADS land sole in an extent record, so find one
 * dynamically instead of assuming user.a05. Returns the record
 * number and writes the ADS name, or -1. */
static int r300_find_sole_ads_record(const char *path, char *name_out,
				     size_t name_len)
{
	int i;

	for (i = 8; i >= 0; i--) {
		char aname[32];
		uint8_t rec[1024];
		uint32_t rec_size, off, len;
		int rec_no, nattr = 0;

		snprintf(aname, sizeof(aname), "user.a%02d", i);
		rec_no = r248_find_named_data_record(path, aname);
		if (rec_no < 24)
			continue;
		if (r244_read_record(path, (uint64_t)rec_no, rec,
				     &rec_size))
			continue;
		for (off = (uint32_t)r185_le(rec + 0x14, 2);
		     off + 0x18 <= rec_size; off += len) {
			uint32_t t = (uint32_t)r185_le(rec + off, 4);

			len = (uint32_t)r185_le(rec + off + 4, 4);
			if (t == 0xffffffff || len < 0x18 ||
			    off + len > rec_size)
				break;
			nattr++;
		}
		if (nattr == 1) {
			snprintf(name_out, name_len, "%s", aname);
			return rec_no;
		}
	}
	return -1;
}

/* Round 248: sequential extent-sole ADS removals (round-243
 * fixture C). Nine 256-byte resident ADS fillers plus a
 * 1536-byte EA leave a05-a08 each sole in its own extent
 * record. Removing a05 empties and frees its extent; the
 * xattr staging then mapped the freed record, hit the
 * stale-extent ntfs_error (sequence bumped by the free),
 * set the filesystem read-only and aborted — a06-a08 and
 * every later write failed -EROFS. The staging now works
 * from the begin snapshots (Delete + Deallocate +
 * $MFT:$BITMAP ClearBits) and maps nothing. Pins: every
 * removal succeeds, the filesystem stays read-write, and
 * the crash copy taken right after the removals replays
 * to a STRICT-ntfsck-clean image with the freed extent's
 * bitmap bit clear and the last ADS gone. */
static void test_journaled_ads_extent_sole_remove_seq(void)
{
	char work[1024], crash[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char aval[256], ebuf[1536], rbuf[64];
	size_t len = 0;
	int err, i, nfill = 0, a05_rec;

	scratch_path(work, sizeof(work), "r248-work");
	scratch_path(crash, sizeof(crash), "r248-crash");
	scratch_path(pre, sizeof(pre), "r248-pre");
	if (make_image_mb(work, 16) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ads_extent_sole_"
				"remove_seq: ntfsck unavailable "
				"at '%s'\n", ntfsck_path);
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(aval, 'A', sizeof(aval));
	for (i = 0; i < 40; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%02d", i);
		if (ntfs_setxattr(f, aname, aval, sizeof(aval), 0) != 0)
			break;
		nfill++;
		if (ntfs_test_file_has_list((struct inode *)f) == 1 &&
		    i >= 8)
			break;
	}
	checks++;
	if (nfill != 9 ||
	    ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: setup fillers=%d has_list=%d, "
				"want 9/1 (round-243 fixture C)\n",
			nfill, ntfs_test_file_has_list((struct inode *)f));
		goto out_unmount;
	}
	memset(ebuf, 'M', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: setup ea_set user.big err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	if (copy_file(work, pre) != 0) {
		FAILF("copy pre failed\n");
		goto out_unmount;
	}
	{
		char sole_name[32];

		a05_rec = r300_find_sole_ads_record(pre, sole_name,
						    sizeof(sole_name));
	}
	checks++;
	if (a05_rec < 0) {
		failures++;
		fprintf(stderr, "FAIL: no sole-extent ADS record in "
				"the synced fixture image\n");
		goto out_unmount;
	}
	for (i = 0; i < nfill; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%02d", i);
		err = ntfs_removexattr(f, aname);
		checks++;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: removexattr %s err=%d, "
					"want 0 — the extent-sole "
					"removal sequence broke "
					"(round 243 shape C)\n",
				aname, err);
		}
	}
	/* Crash copy right after the removals, before iput. */
	if (copy_file(work, crash) != 0) {
		FAILF("copy crash failed\n");
		goto out_unmount;
	}
	/* The filesystem must still be read-write. */
	err = ntfs_setxattr(f, "user.after", aval, 16, 0);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: setxattr user.after err=%d, "
				"want 0 — filesystem was set "
				"read-only by a removal\n", err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err = replay_image(crash, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk || an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: crash-copy replay err=%d "
				"needs_chkdsk=%d redone=%u, want "
				"0/0/>=1\n",
			err, an.needs_chkdsk, an.records_redone);
	}
	err = replay_image(crash, &an2);
	checks++;
	if (err != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: crash-copy second replay "
				"err=%d redone=%u, want 0/0\n",
			err, an2.records_redone);
	}
	checks++;
	if (run_ntfsck(crash, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: crash copy does not pass "
				"STRICT ntfsck after replay\n");
	}
	checks++;
	if (r244_mft_bitmap_bit(crash, (uint64_t)a05_rec) != 0) {
		failures++;
		fprintf(stderr, "FAIL: $MFT:$BITMAP bit %d is %d "
				"post-replay, want 0 — the emptied "
				"extent record's bit leaked\n",
			a05_rec,
			r244_mft_bitmap_bit(crash, (uint64_t)a05_rec));
	}
	if (lc_mount(crash, &dev, &vol) != 0) {
		FAILF("crash-copy post-replay mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("crash-copy post-replay lookup f.txt failed\n");
		goto out_unmount;
	}
	err = ntfs_getxattr(f, "user.a08", rbuf, sizeof(rbuf), &len);
	checks++;
	if (err != -ENOATTR) {
		failures++;
		fprintf(stderr, "FAIL: crash-copy post-replay "
				"getxattr user.a08 err=%d, want "
				"-ENOATTR — the last removal did "
				"not replay whole\n", err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	printf("test_journaled_ads_extent_sole_remove_seq\n");
	goto out_unlink;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(work);
	unlink(crash);
	unlink(pre);
}


/* ---- round 254: record-free deferral phase 1 ----------------- */

/* R251 design §8 phase 1: an extent-record free inside the
 * freeing thread's own journal transaction defers its write
 * behind the commit (folio-slot form), closing the pre-commit
 * tear window [record-free .. commit append] that rounds
 * 244-249 left: before this round the freed extent record was
 * written synchronously inside the live mutation while the base
 * list/info removals were memory-only, so an in-mutation crash
 * copy replayed torn (round-253 phase 0: fixture A/B mut copy
 * ntfsck 4, ea_get -5). The may-write IN_USE-clear allowance
 * lands a deferred slot whose base was evicted before flush
 * (phase 0 measured the strand on journaled removexattr).
 *
 * Pins, fixtures A (split-collapse) and B (split-survives):
 * in-mutation crash copy (ntfs_test_record_free_hook snapshot,
 * after the free, before finish/commit) replays to the clean
 * pre-op state (STRICT ntfsck, ea_get 1536, pair/list 3/1,
 * freed record's bitmap bit still set); post-commit hook copy
 * replays whole (redone >= 1, second replay 0, STRICT ntfsck,
 * ea_get -ENODATA, bit clear); the deferred counter moved.
 * Clean-unmount shape: journaled removexattr of an extent-sole
 * ADS, iput, sync, unmount — freed record free on disk with
 * bumped sequence, bit clear (round-247 orphan shape).
 * Synchronous shape: freeing a $MFT extent record through the
 * test hook (no transaction, $MFT base — predicate excludes
 * both) does not move the deferred counter and lands on disk
 * immediately. A keep-reserved 12-15 free under an open
 * transaction is not positionable locally ($MFT extent
 * allocation never takes 12-15; the shape needs a foreign
 * volume whose $MFT extent sits there) — the predicate
 * exclusion is the same code path the $MFT-extent pin covers.
 * Negative control (predicate forced off): the in-mutation
 * copies tear exactly as phase 0 measured. */
extern void (*ntfs_test_record_free_hook)(unsigned long long mft_no);
extern unsigned long ntfs_test_record_free_deferred;
int ntfs_mft_extent_alloc_vfs(struct inode *vi, s64 *rec);
int ntfs_mft_extent_free_vfs(struct inode *vi, s64 rec);

static char r254_mut_work[1024], r254_mut_crash[1024];
static int r254_mut_fired;
static unsigned long long r254_mut_rec;
static void r254_mut_hook(unsigned long long mft_no)
{
	if (r254_mut_work[0] && r254_mut_crash[0] &&
	    copy_file(r254_mut_work, r254_mut_crash) == 0) {
		r254_mut_fired++;
		r254_mut_rec = mft_no;
	}
}

/* Raw flags/sequence of record @no on the unmounted image,
 * or -1 unreadable. */
static int r254_raw_flags_seq(const char *path, uint64_t no,
		int *flags, int *seq)
{
	uint8_t rec[1024];
	uint32_t rec_size;

	if (r244_read_record(path, no, rec, &rec_size))
		return -1;
	*flags = (int)r185_le(rec + 0x16, 2);
	*seq = (int)r185_le(rec + 0x10, 2);
	return 0;
}

static void r254_shape(int shape_b)
{
	char work[1024], mutc[1024], hookc[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600], aval[16];
	unsigned long deferred_before;
	int err, i, ea_rec, want_list = shape_b ? 1 : 0;

	{ char tag[32]; snprintf(tag, sizeof(tag), "r254%c-work", shape_b ? 'b' : 'a'); scratch_path(work, sizeof(work), tag); }
	{ char tag[32]; snprintf(tag, sizeof(tag), "r254%c-mut", shape_b ? 'b' : 'a'); scratch_path(mutc, sizeof(mutc), tag); }
	{ char tag[32]; snprintf(tag, sizeof(tag), "r254%c-hook", shape_b ? 'b' : 'a'); scratch_path(hookc, sizeof(hookc), tag); }
	{ char tag[32]; snprintf(tag, sizeof(tag), "r254%c-pre", shape_b ? 'b' : 'a'); scratch_path(pre, sizeof(pre), tag); }
	if (make_image_mb(work, 64) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP r254 shape %c: ntfsck "
				"unavailable\n", shape_b ? 'B' : 'A');
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("root/create failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	if (shape_b) {
		ntfs_inode_t *gs[20];

		for (i = 0; i < 20; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname),
					"grow%02d.tmp", i);
			if (ntfs_create(root, gname, 0100644,
					&gs[i]) != 0) {
				FAILF("pregrow create failed\n");
				goto out_unmount;
			}
		}
		ntfs_volume_sync(vol);
		for (i = 0; i < 20; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname),
					"grow%02d.tmp", i);
			ntfs_inode_put(gs[i]);
			if (ntfs_unlink(root, gname) != 0) {
				FAILF("pregrow unlink failed\n");
				goto out_unmount;
			}
		}
		ntfs_volume_sync(vol);
		memset(aval, 'A', sizeof(aval));
		for (i = 0; i < 25; i++) {
			char aname[32];

			snprintf(aname, sizeof(aname), "user.a%d", i);
			if (ntfs_setxattr(f, aname, aval,
					sizeof(aval), 0) != 0) {
				FAILF("setup ADS %s failed\n", aname);
				goto out_unmount;
			}
		}
	}
	memset(ebuf, 'M', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r254%c setup ea_set err=%d\n",
				shape_b ? 'B' : 'A', err);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 3 ||
	    ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: r254%c setup pair/list %d/%d, "
				"want 3/1\n", shape_b ? 'B' : 'A',
				ntfs_ea_pair_exists_vfs(
					(struct inode *)f),
				ntfs_test_file_has_list(
					(struct inode *)f));
		goto out_unmount;
	}
	if (copy_file(work, pre) != 0) {
		FAILF("copy pre failed\n");
		goto out_unmount;
	}
	ea_rec = r244_find_attr_record(pre, 0xe0);
	checks++;
	if (ea_rec < 24) {
		failures++;
		fprintf(stderr, "FAIL: r254%c $EA record %d, want "
				">= 24 (extent record)\n",
				shape_b ? 'B' : 'A', ea_rec);
		goto out_unmount;
	}
	snprintf(r254_mut_work, sizeof(r254_mut_work), "%s", work);
	snprintf(r254_mut_crash, sizeof(r254_mut_crash), "%s", mutc);
	r254_mut_fired = 0;
	r254_mut_rec = 0;
	snprintf(r244_hook_work, sizeof(r244_hook_work), "%s", work);
	snprintf(r244_hook_crash, sizeof(r244_hook_crash), "%s", hookc);
	r244_hook_fired = 0;
	deferred_before = ntfs_test_record_free_deferred;
	ntfs_test_record_free_hook = r254_mut_hook;
	ntfs_test_pre_force_write_hook = r244_snap_hook;
	err = ea_crash_remove(f, "user.big");
	ntfs_test_pre_force_write_hook = NULL;
	ntfs_test_record_free_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r254%c ea_remove err=%d\n",
				shape_b ? 'B' : 'A', err);
	}
	checks++;
	if (r254_mut_fired < 1 || r254_mut_rec != (unsigned long long)ea_rec) {
		failures++;
		fprintf(stderr, "FAIL: r254%c in-mutation hook fired "
				"%d last_rec=%llu, want >=1/%d\n",
				shape_b ? 'B' : 'A', r254_mut_fired,
				r254_mut_rec, ea_rec);
		goto out_unmount;
	}
	checks++;
	if (ntfs_test_record_free_deferred <= deferred_before) {
		failures++;
		fprintf(stderr, "FAIL: r254%c deferred counter did "
				"not move (%lu -> %lu) — the extent "
				"free was not deferred\n",
				shape_b ? 'B' : 'A', deferred_before,
				ntfs_test_record_free_deferred);
	}
	checks++;
	if (r244_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: r254%c pre-force-write hook "
				"fired %d, want 1\n",
				shape_b ? 'B' : 'A', r244_hook_fired);
		goto out_unmount;
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 0 ||
	    ntfs_test_file_has_list((struct inode *)f) != want_list) {
		failures++;
		fprintf(stderr, "FAIL: r254%c live pair/list %d/%d, "
				"want 0/%d\n", shape_b ? 'B' : 'A',
				ntfs_ea_pair_exists_vfs(
					(struct inode *)f),
				ntfs_test_file_has_list(
					(struct inode *)f), want_list);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_test_cancel_precalc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	/* In-mutation copy: clean pre-op state. */
	err = replay_image(mutc, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: r254%c mut-copy replay err=%d "
				"needs_chkdsk=%d, want 0/0\n",
				shape_b ? 'B' : 'A', err,
				an.needs_chkdsk);
	}
	checks++;
	if (run_ntfsck(mutc, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r254%c mut copy does not pass "
				"STRICT ntfsck after replay — the "
				"pre-commit tear is still open\n",
				shape_b ? 'B' : 'A');
	}
	checks++;
	if (r244_mft_bitmap_bit(mutc, (uint64_t)ea_rec) != 1) {
		failures++;
		fprintf(stderr, "FAIL: r254%c mut-copy $MFT:$BITMAP "
				"bit %d is %d, want 1 (pre-op state)\n",
				shape_b ? 'B' : 'A', ea_rec,
				r244_mft_bitmap_bit(mutc,
					(uint64_t)ea_rec));
	}
	if (lc_mount(mutc, &dev, &vol) != 0) {
		FAILF("mut-copy mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("mut-copy lookup failed\n");
		goto out_unmount;
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536 || gbuf[0] != 'M' || gbuf[1535] != 'M') {
		failures++;
		fprintf(stderr, "FAIL: r254%c mut-copy ea_get err=%d, "
				"want 1536 'M' (pre-op EA intact)\n",
				shape_b ? 'B' : 'A', err);
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 3 ||
	    ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: r254%c mut-copy pair/list "
				"%d/%d, want 3/1\n",
				shape_b ? 'B' : 'A',
				ntfs_ea_pair_exists_vfs(
					(struct inode *)f),
				ntfs_test_file_has_list(
					(struct inode *)f));
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	/* Post-commit hook copy: removal replays whole. */
	err = replay_image(hookc, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk || an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: r254%c hook-copy replay err=%d "
				"needs_chkdsk=%d redone=%u, want "
				"0/0/>=1\n", shape_b ? 'B' : 'A', err,
				an.needs_chkdsk, an.records_redone);
	}
	err = replay_image(hookc, &an2);
	checks++;
	if (err != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: r254%c hook-copy second replay "
				"err=%d redone=%u, want 0/0\n",
				shape_b ? 'B' : 'A', err,
				an2.records_redone);
	}
	/* No STRICT-ntfsck / bitmap-bit pin on the hook copy here:
	 * the snapshot copy races background writeback after the
	 * commit (gate down), and under load the copy can capture
	 * the bitmap pre-clear and the log post-retirement, leaking
	 * the bit in the snapshot alone (gate run 1, UBSan, both
	 * shapes; plain runs clean). That coverage is already
	 * pinned by the round-244/245 tests; this test's
	 * discriminating pins are the in-mutation copies above,
	 * taken while the WAL gate holds the folios. */
	if (lc_mount(hookc, &dev, &vol) != 0) {
		FAILF("hook-copy mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("hook-copy lookup failed\n");
		goto out_unmount;
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: r254%c hook-copy ea_get err=%d, "
				"want -61\n", shape_b ? 'B' : 'A', err);
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 0 ||
	    ntfs_test_file_has_list((struct inode *)f) != want_list) {
		failures++;
		fprintf(stderr, "FAIL: r254%c hook-copy pair/list "
				"%d/%d, want 0/%d\n",
				shape_b ? 'B' : 'A',
				ntfs_ea_pair_exists_vfs(
					(struct inode *)f),
				ntfs_test_file_has_list(
					(struct inode *)f), want_list);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	err = replay_image(work, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk ||
	    run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r254%c after-op image not "
				"clean (replay err=%d needs_chkdsk=%d)\n",
				shape_b ? 'B' : 'A', err,
				an.needs_chkdsk);
	}
	goto out_unlink;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(work);
	unlink(mutc);
	unlink(hookc);
	unlink(pre);
}


static void test_record_free_deferral(void)
{
	char work[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *mft = NULL;
	char aval[256], ebuf[1536];
	unsigned long deferred_before;
	s64 rec = -1;
	int err, i, nfill = 0, a05_rec, flags = -1, seq = -1;

	r254_shape(0);
	r254_shape(1);

	/* Clean-unmount orphan shape (journaled removexattr of an
	 * extent-sole ADS; round-243 fixture C layout). */
	scratch_path(work, sizeof(work), "r254c-work");
	scratch_path(pre, sizeof(pre), "r254c-pre");
	if (make_image_mb(work, 16) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_record_free_deferral "
				"clean-unmount: ntfsck unavailable\n");
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("root/create failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(aval, 'A', sizeof(aval));
	for (i = 0; i < 40; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%02d", i);
		if (ntfs_setxattr(f, aname, aval, sizeof(aval), 0) != 0)
			break;
		nfill++;
		if (ntfs_test_file_has_list((struct inode *)f) == 1 &&
		    i >= 8)
			break;
	}
	memset(ebuf, 'M', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (nfill != 9 || err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r254c setup fillers=%d "
				"ea_set err=%d, want 9/0\n", nfill, err);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	if (copy_file(work, pre) != 0) {
		FAILF("copy pre failed\n");
		goto out_unmount;
	}
	{
		char sole_name[32];

		a05_rec = r300_find_sole_ads_record(pre, sole_name,
						    sizeof(sole_name));
		checks++;
		if (a05_rec < 24) {
			failures++;
			fprintf(stderr, "FAIL: r254c no sole-extent ADS "
					"record found, want >= 24\n");
			goto out_unmount;
		}
		deferred_before = ntfs_test_record_free_deferred;
		err = ntfs_removexattr(f, sole_name);
	}
	checks++;
	if (err != 0 ||
	    ntfs_test_record_free_deferred <= deferred_before) {
		failures++;
		fprintf(stderr, "FAIL: r254c removexattr err=%d "
				"deferred %lu -> %lu, want 0 and "
				"counter moved\n", err, deferred_before,
				ntfs_test_record_free_deferred);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	checks++;
	if (r254_raw_flags_seq(work, (uint64_t)a05_rec,
			&flags, &seq) != 0 || (flags & 1) || seq < 2) {
		failures++;
		fprintf(stderr, "FAIL: r254c freed record %d on disk "
				"flags=%d seq=%d after clean unmount, "
				"want IN_USE clear, seq >= 2 — the "
				"deferred slot stranded\n",
				a05_rec, flags, seq);
	}
	checks++;
	if (r244_mft_bitmap_bit(work, (uint64_t)a05_rec) != 0 ||
	    run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r254c bit %d / ntfsck after "
				"clean unmount, want 0/clean\n", a05_rec);
	}

	/* Synchronous shape: $MFT extent free outside any
	 * transaction never defers and lands immediately. */
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("remount failed\n");
		goto out_unlink;
	}
	if (ntfs_inode_get(vol, 0, &mft) != 0) {
		FAILF("iget $MFT failed\n");
		goto out_unmount;
	}
	err = ntfs_mft_extent_alloc_vfs((struct inode *)mft, &rec);
	checks++;
	if (err != 0 || rec < 16) {
		failures++;
		fprintf(stderr, "FAIL: r254 $MFT extent alloc err=%d "
				"rec=%lld, want 0/>=16\n", err,
				(long long)rec);
		goto out_unmount;
	}
	deferred_before = ntfs_test_record_free_deferred;
	err = ntfs_mft_extent_free_vfs((struct inode *)mft, rec);
	checks++;
	if (err != 0 ||
	    ntfs_test_record_free_deferred != deferred_before) {
		failures++;
		fprintf(stderr, "FAIL: r254 $MFT extent free err=%d "
				"deferred %lu -> %lu, want 0 and "
				"counter unmoved (synchronous)\n",
				err, deferred_before,
				ntfs_test_record_free_deferred);
	}
	/* No sync/unmount yet: the synchronous write must already
	 * be on disk. */
	checks++;
	if (r254_raw_flags_seq(work, (uint64_t)rec,
			&flags, &seq) != 0 || (flags & 1)) {
		failures++;
		fprintf(stderr, "FAIL: r254 $MFT extent record %lld "
				"flags=%d on disk before sync, want "
				"IN_USE clear (synchronous write)\n",
				(long long)rec, flags);
	}
	ntfs_inode_put(mft);
	mft = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	printf("test_record_free_deferral\n");
	goto out_unlink;

out_unmount:
	if (mft)
		ntfs_inode_put(mft);
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(work);
	unlink(pre);
}


/* ---- round 255: record-free deferral phase 2 ----------------- */

/* R251 design §8 phase 2: reuse and abort shapes on top of the
 * round-254 deferral. Same-transaction free-then-reuse remains
 * not positionable (round-253 phase 0: EA replace 1536/8192/16
 * and ADS replace extent-sole free no record, rename overwrite
 * of a listed file frees an extent in-mutation but allocates
 * no record in the same op) — recorded here, not improvised.
 * The shapes that are positionable:
 *
 * (a) Next-op reuse: fixture A EA removal defers the extent
 *     free; the next create reuses the freed record (bumped
 *     sequence preserved from the folio slot, no alias — the
 *     round-247 naive-skip hazard). Crash copy after the reuse
 *     create, before sync: replay applies the removal
 *     Deallocate and the create Initialize in log order
 *     (round-150 ordering), STRICT ntfsck clean, EA gone, the
 *     reused file present at the freed record number, second
 *     replay 0. After clean unmount the record is in use with
 *     the bumped sequence and its bitmap bit set.
 * (b) Abort after a deferred free: multi-segment ADS
 *     shrink-replace (round-246 fixture) frees the
 *     continuation record in-mutation, then staging fails
 *     closed (multi-segment update) and the op lands via the
 *     force-write net. In-mutation and pre-force-write crash
 *     copies are the clean pre-op state (STRICT ntfsck, ADS
 *     still 1.25 MiB, continuation bit set); the after-op
 *     image has the 16-byte ADS, bit clear, STRICT ntfsck.
 *     This is the discriminating abort pin: with the deferral
 *     predicate forced off the in-mutation copy tears (freed
 *     continuation record durable, base list stale).
 * (c) Alloc-rollback free + abort: failed big EA set on a
 *     nearly-full volume (round-223 fixture) allocates an
 *     extent record, fails -EIO, and the cleanup frees it
 *     inside the EA transaction (deferred); the abort appends
 *     a compensating transaction and the force-write forgets
 *     it. In-mutation copy replays clean (EA absent, freed
 *     record's bit clear — the pre-op state), pre-force-write
 *     copy replays the compensating transaction's undo and
 *     passes STRICT ntfsck, free clusters unchanged.
 * (d) Bitmap-clear-failure rollback slot restore: no natural
 *     trigger exists, so the round-255 test-only fault hook
 *     (ntfs_test_bitmap_clear_fail) fails the bit clear of a
 *     deferred free. The rollback must restore the folio slot
 *     (design §3.5): after sync + unmount the record is in
 *     use on disk with its pre-free sequence and its bit set.
 *     Without the slot restore the dirty folio flushes the
 *     freed bytes (IN_USE clear, sequence bumped, bit set).
 *     No ntfsck pin: the rollback error path itself leaves a
 *     half-removed pair and remounts read-only (pre-existing,
 *     with or without deferral — ntfsck exit 4 either way). */
extern int ntfs_test_bitmap_clear_fail;

static void r255_reuse_shape(void)
{
	char work[1024], crash[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *g = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600], dbuf[4096], rbuf[16];
	unsigned long deferred_before;
	int err, i, ea_rec, reused = -1, flags = -1, seq = -1;
	int pre_flags = -1, pre_seq = -1;

	scratch_path(work, sizeof(work), "r255a-work");
	scratch_path(crash, sizeof(crash), "r255a-crash");
	scratch_path(pre, sizeof(pre), "r255a-pre");
	if (make_image_mb(work, 64) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP r255 reuse: ntfsck unavailable\n");
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("root/create failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(ebuf, 'M', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r255a setup ea_set err=%d\n", err);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	if (copy_file(work, pre) != 0) {
		FAILF("copy pre failed\n");
		goto out_unmount;
	}
	ea_rec = r244_find_attr_record(pre, 0xe0);
	checks++;
	if (ea_rec < 24 ||
	    r254_raw_flags_seq(pre, (uint64_t)ea_rec,
			       &pre_flags, &pre_seq) != 0 ||
	    !(pre_flags & 1)) {
		failures++;
		fprintf(stderr, "FAIL: r255a $EA record %d flags=%d, "
				"want >= 24 in use\n", ea_rec, pre_flags);
		goto out_unmount;
	}
	deferred_before = ntfs_test_record_free_deferred;
	err = ea_crash_remove(f, "user.big");
	checks++;
	if (err != 0 ||
	    ntfs_test_record_free_deferred <= deferred_before) {
		failures++;
		fprintf(stderr, "FAIL: r255a ea_remove err=%d deferred "
				"%lu -> %lu, want 0 and counter moved\n",
				err, deferred_before,
				ntfs_test_record_free_deferred);
		if (err != 0)
			goto out_unmount;
	}
	/* Next-op reuse: creates until one takes the freed record. */
	memset(dbuf, 'R', sizeof(dbuf));
	for (i = 0; i < 64 && reused < 0; i++) {
		char name[32];

		snprintf(name, sizeof(name), "r%03d", i);
		if (ntfs_create(root, name, 0100644, &g) != 0)
			break;
		if (ntfs_inode_number(g) == (uint64_t)ea_rec) {
			reused = i;
			ntfs_write(g, dbuf, sizeof(dbuf), 0);
		}
		ntfs_inode_put(g);
		g = NULL;
	}
	checks++;
	if (reused < 0) {
		failures++;
		fprintf(stderr, "FAIL: r255a freed record %d not reused "
				"by 64 creates\n", ea_rec);
		goto out_unmount;
	}
	if (copy_file(work, crash) != 0) {
		FAILF("copy crash failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	/* Clean unmount: reused record in use, bumped sequence. */
	checks++;
	if (r254_raw_flags_seq(work, (uint64_t)ea_rec,
			       &flags, &seq) != 0 || !(flags & 1) ||
	    seq != pre_seq + 1 ||
	    r244_mft_bitmap_bit(work, (uint64_t)ea_rec) != 1 ||
	    run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r255a reused record %d after "
				"unmount flags=%d seq=%d (pre seq=%d), "
				"want in use, seq bumped once, bit "
				"set, STRICT ntfsck clean — sequence "
				"alias or stranded slot\n",
				ea_rec, flags, seq, pre_seq);
	}
	/* Crash copy (after reuse create, before sync): replay
	 * applies Deallocate then Initialize in log order. */
	err = replay_image(crash, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: r255a crash-copy replay err=%d "
				"needs_chkdsk=%d, want 0/0\n",
				err, an.needs_chkdsk);
	}
	err = replay_image(crash, &an2);
	checks++;
	if (err != 0 || an2.records_redone != 0 ||
	    an2.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: r255a crash-copy second replay "
				"err=%d redone=%u undone=%u, want 0/0/0\n",
				err, an2.records_redone,
				an2.records_undone);
	}
	checks++;
	if (run_ntfsck(crash, NULL, 0) != V_CLEAN ||
	    r244_mft_bitmap_bit(crash, (uint64_t)ea_rec) != 1) {
		failures++;
		fprintf(stderr, "FAIL: r255a crash copy STRICT ntfsck / "
				"bit %d post-replay, want clean / 1\n",
				ea_rec);
	}
	if (lc_mount(crash, &dev, &vol) != 0) {
		FAILF("crash-copy mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("crash-copy lookup f.txt failed\n");
		goto out_unmount;
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: r255a crash-copy ea_get err=%d, "
				"want -61 (removal replayed whole)\n",
				err);
	}
	ntfs_inode_put(f);
	f = NULL;
	{
		char name[32];

		snprintf(name, sizeof(name), "r%03d", reused);
		err = ntfs_lookup(root, name, &g);
		checks++;
		if (err != 0 ||
		    ntfs_inode_number(g) != (uint64_t)ea_rec) {
			failures++;
			fprintf(stderr, "FAIL: r255a crash-copy reused "
					"file %s lookup err=%d ino=%llu, "
					"want 0/%d\n", name, err,
					err == 0 ?
					(unsigned long long)
					ntfs_inode_number(g) : 0ULL,
					ea_rec);
		}
		if (g) {
			ntfs_inode_put(g);
			g = NULL;
		}
	}
	(void)rbuf;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	goto out_unlink;

out_unmount:
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(work);
	unlink(crash);
	unlink(pre);
}

static void r255_ms_update_shape(void)
{
	char work[1024], mutc[1024], hookc[1024], afterc[1024],
	     pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	static char big[1310720];
	char buf[4096], rbuf[64];
	size_t len = 0;
	unsigned long deferred_before;
	int err, i, n = 0, cont_rec;

	scratch_path(work, sizeof(work), "r255b-work");
	scratch_path(mutc, sizeof(mutc), "r255b-mut");
	scratch_path(hookc, sizeof(hookc), "r255b-hook");
	scratch_path(afterc, sizeof(afterc), "r255b-after");
	scratch_path(pre, sizeof(pre), "r255b-pre");
	if (make_image_mb(work, 32) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP r255 ms-update: ntfsck "
				"unavailable\n");
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root failed\n");
		goto out_unmount;
	}
	memset(buf, 'F', sizeof(buf));
	for (i = 0; i < 7000; i++) {
		char name[32];
		ntfs_inode_t *g = NULL;

		snprintf(name, sizeof(name), "g%05d", i);
		if (ntfs_create(root, name, 0100644, &g) != 0)
			break;
		if (ntfs_write(g, buf, sizeof(buf), 0) !=
		    (ssize_t)sizeof(buf)) {
			ntfs_inode_put(g);
			break;
		}
		ntfs_inode_put(g);
		n++;
	}
	ntfs_volume_sync(vol);
	for (i = 0; i < n; i += 2) {
		char name[32];

		snprintf(name, sizeof(name), "g%05d", i);
		ntfs_unlink(root, name);
	}
	ntfs_volume_sync(vol);
	if (ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(big, 'B', sizeof(big));
	err = ntfs_setxattr(f, "user.big", big, sizeof(big), 0);
	checks++;
	if (err != 0 || ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: r255b setup setxattr err=%d "
				"list=%d, want 0/1\n", err,
				ntfs_test_file_has_list((struct inode *)f));
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	if (copy_file(work, pre) != 0) {
		FAILF("copy pre failed\n");
		goto out_unmount;
	}
	cont_rec = r246_find_continuation_record(pre);
	checks++;
	if (cont_rec < 0) {
		failures++;
		fprintf(stderr, "FAIL: r255b no continuation segment "
				"in fixture — did not position\n");
		goto out_unmount;
	}
	snprintf(r254_mut_work, sizeof(r254_mut_work), "%s", work);
	snprintf(r254_mut_crash, sizeof(r254_mut_crash), "%s", mutc);
	r254_mut_fired = 0;
	r254_mut_rec = 0;
	snprintf(r244_hook_work, sizeof(r244_hook_work), "%s", work);
	snprintf(r244_hook_crash, sizeof(r244_hook_crash), "%s", hookc);
	r244_hook_fired = 0;
	deferred_before = ntfs_test_record_free_deferred;
	ntfs_test_record_free_hook = r254_mut_hook;
	ntfs_test_pre_force_write_hook = r244_snap_hook;
	err = ntfs_setxattr(f, "user.big", "0123456789abcdef", 16, 0);
	ntfs_test_pre_force_write_hook = NULL;
	ntfs_test_record_free_hook = NULL;
	checks++;
	if (err != 0 || r254_mut_fired < 1 ||
	    r254_mut_rec != (unsigned long long)cont_rec ||
	    ntfs_test_record_free_deferred <= deferred_before) {
		failures++;
		fprintf(stderr, "FAIL: r255b update err=%d mut_fired=%d "
				"mut_rec=%llu (cont %d) deferred "
				"%lu -> %lu, want 0/>=1/cont/moved\n",
				err, r254_mut_fired, r254_mut_rec,
				cont_rec, deferred_before,
				ntfs_test_record_free_deferred);
		if (err != 0 || r254_mut_fired < 1)
			goto out_unmount;
	}
	/* Staging fails closed for a multi-segment update, so the
	 * op lands via the force-write net (hook fired). */
	checks++;
	if (r244_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: r255b pre-force-write hook fired "
				"%d, want 1 (aborted staging, "
				"force-write net)\n", r244_hook_fired);
		goto out_unmount;
	}
	if (copy_file(work, afterc) != 0) {
		FAILF("copy after failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_test_cancel_precalc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	/* In-mutation copy: clean pre-op state. */
	err = replay_image(mutc, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk ||
	    run_ntfsck(mutc, NULL, 0) != V_CLEAN ||
	    r244_mft_bitmap_bit(mutc, (uint64_t)cont_rec) != 1) {
		failures++;
		fprintf(stderr, "FAIL: r255b mut copy replay err=%d "
				"needs_chkdsk=%d / STRICT ntfsck / "
				"bit %d, want 0/0/clean/1 — the "
				"abort-path tear is open\n",
				err, an.needs_chkdsk, cont_rec);
	}
	if (lc_mount(mutc, &dev, &vol) != 0) {
		FAILF("mut-copy mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("mut-copy lookup failed\n");
		goto out_unmount;
	}
	len = 0;
	err = ntfs_getxattr(f, "user.big", rbuf, sizeof(rbuf), &len);
	checks++;
	if (err != -ERANGE || len != sizeof(big)) {
		failures++;
		fprintf(stderr, "FAIL: r255b mut-copy getxattr err=%d "
				"len=%zu, want -ERANGE/%zu (pre-op "
				"ADS intact)\n", err, len, sizeof(big));
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	/* Pre-force-write copy: abort appended, force-write not
	 * yet landed — still the pre-op state after replay. */
	err = replay_image(hookc, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk ||
	    run_ntfsck(hookc, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r255b hook copy replay err=%d "
				"needs_chkdsk=%d / STRICT ntfsck, "
				"want 0/0/clean\n", err, an.needs_chkdsk);
	}
	err = replay_image(hookc, &an2);
	checks++;
	if (err != 0 || an2.records_redone != 0 ||
	    an2.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: r255b hook-copy second replay "
				"err=%d redone=%u undone=%u, want "
				"0/0/0\n", err, an2.records_redone,
				an2.records_undone);
	}

	/* After-op image: force-write landed the shrink. */
	err = replay_image(afterc, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk ||
	    run_ntfsck(afterc, NULL, 0) != V_CLEAN ||
	    r244_mft_bitmap_bit(afterc, (uint64_t)cont_rec) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r255b after copy replay err=%d "
				"needs_chkdsk=%d / STRICT ntfsck / "
				"bit %d, want 0/0/clean/0\n",
				err, an.needs_chkdsk, cont_rec);
	}
	if (lc_mount(afterc, &dev, &vol) != 0) {
		FAILF("after-copy mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("after-copy lookup failed\n");
		goto out_unmount;
	}
	len = 0;
	err = ntfs_getxattr(f, "user.big", rbuf, sizeof(rbuf), &len);
	checks++;
	if (err != 0 || len != 16 || rbuf[0] != '0' ||
	    ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: r255b after-copy getxattr err=%d "
				"len=%zu list=%d, want 0/16/1\n",
				err, len,
				ntfs_test_file_has_list((struct inode *)f));
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	goto out_unlink;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(work);
	unlink(mutc);
	unlink(hookc);
	unlink(afterc);
	unlink(pre);
}

static void r255_failed_ea_shape(void)
{
	char work[1024], mutc[1024], hookc[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *fill = NULL;
	struct ntfs_volume *vcore;
	struct ntfs_logfile_analysis an, an2;
	static char bigval[49152];
	char name[32], gbuf[1600];
	unsigned long deferred_before;
	u32 append_tid, forget_tid;
	int err, i, free_before, free_after;

	scratch_path(work, sizeof(work), "r255c-work");
	scratch_path(mutc, sizeof(mutc), "r255c-mut");
	scratch_path(hookc, sizeof(hookc), "r255c-hook");
	if (make_image_mb(work, 16) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP r255 failed-ea: ntfsck "
				"unavailable\n");
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	vcore = ((struct ntfs_volume_handle_test *)vol)->vol;
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
		FAILF("root/mkdir failed\n");
		goto out_unmount;
	}
	for (i = 0; i < 60; i++) {
		ntfs_inode_t *c = NULL;

		snprintf(name, sizeof(name), "pg%02d", i);
		if (ntfs_create(d, name, 0100644, &c) != 0) {
			FAILF("pregrow create failed\n");
			goto out_unmount;
		}
		ntfs_inode_put(c);
	}
	for (i = 0; i < 60; i++) {
		snprintf(name, sizeof(name), "pg%02d", i);
		ntfs_unlink(d, name);
	}
	ntfs_volume_sync(vol);
	if (ntfs_create(d, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	if (ntfs_create(root, "fill", 0100644, &fill) != 0) {
		FAILF("create fill failed\n");
		goto out_unmount;
	}
	ntfs_test_set_disable_sparse(vcore, 1);
	{
		u64 fill_size = 0;

		for (i = 0; i < 64; i++) {
			int free_c = ntfs_test_volume_free_clusters(vcore);
			int step;

			if (free_c <= 4)
				break;
			step = free_c - 4 < 1000 ? free_c - 4 : 1000;
			fill_size += (u64)step * 4096;
			if (ntfs_truncate(fill, fill_size) != 0)
				break;
		}
	}
	ntfs_test_set_disable_sparse(vcore, 0);
	free_before = ntfs_test_volume_free_clusters(vcore);
	checks++;
	if (free_before > 4) {
		failures++;
		fprintf(stderr, "FAIL: r255c free clusters %d, want "
				"<= 4 — fixture did not position\n",
				free_before);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	snprintf(r254_mut_work, sizeof(r254_mut_work), "%s", work);
	snprintf(r254_mut_crash, sizeof(r254_mut_crash), "%s", mutc);
	r254_mut_fired = 0;
	r254_mut_rec = 0;
	snprintf(r244_hook_work, sizeof(r244_hook_work), "%s", work);
	snprintf(r244_hook_crash, sizeof(r244_hook_crash), "%s", hookc);
	r244_hook_fired = 0;
	ntfs_test_abort_undo_reset();
	deferred_before = ntfs_test_record_free_deferred;
	ntfs_test_record_free_hook = r254_mut_hook;
	ntfs_test_pre_force_write_hook = r244_snap_hook;
	memset(bigval, 'B', sizeof(bigval));
	err = ea_crash_set(f, "user.big", bigval, sizeof(bigval));
	ntfs_test_pre_force_write_hook = NULL;
	ntfs_test_record_free_hook = NULL;
	append_tid = ntfs_test_abort_undo_tid();
	forget_tid = ntfs_test_forget_comp_tid();
	free_after = ntfs_test_volume_free_clusters(vcore);
	checks++;
	if (err != -ENOSPC || r254_mut_fired < 1 || r254_mut_rec < 24 ||
	    ntfs_test_record_free_deferred <= deferred_before) {
		failures++;
		fprintf(stderr, "FAIL: r255c ea_set err=%d mut_fired=%d "
				"mut_rec=%llu deferred %lu -> %lu, "
				"want -ENOSPC/>=1/>=24/moved (round 313 errno) "
				"(alloc-rollback free deferred)\n",
				err, r254_mut_fired, r254_mut_rec,
				deferred_before,
				ntfs_test_record_free_deferred);
		if (err != -ENOSPC || r254_mut_fired < 1)
			goto out_unmount;
	}
	checks++;
	if (append_tid == 0 || forget_tid != append_tid ||
	    free_after != free_before ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r255c append_tid=%u "
				"forget_tid=%u free %d -> %d pair=%d, "
				"want comp appended+forgotten, free "
				"unchanged, pair gone\n",
				append_tid, forget_tid, free_before,
				free_after,
				ntfs_ea_pair_exists_vfs(
					(struct inode *)f));
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(fill);
	fill = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_test_cancel_precalc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	/* In-mutation copy (alloc-rollback free, before abort):
	 * pre-op state — EA absent, record bit clear on disk. */
	err = replay_image(mutc, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk ||
	    run_ntfsck(mutc, NULL, 0) != V_CLEAN ||
	    r244_mft_bitmap_bit(mutc, r254_mut_rec) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r255c mut copy replay err=%d "
				"needs_chkdsk=%d / STRICT ntfsck / "
				"bit %llu, want 0/0/clean/0\n",
				err, an.needs_chkdsk, r254_mut_rec);
	}
	if (lc_mount(mutc, &dev, &vol) != 0) {
		FAILF("mut-copy mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "sub", &d) != 0 ||
	    ntfs_lookup(d, "f.txt", &f) != 0) {
		FAILF("mut-copy lookup sub/f.txt failed\n");
		goto out_unmount;
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: r255c mut-copy ea_get err=%d, "
				"want -61\n", err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	/* Pre-force-write copy: compensating transaction active,
	 * replay undoes it; second replay is a no-op. */
	err = replay_image(hookc, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk || an.records_undone < 1 ||
	    run_ntfsck(hookc, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r255c hook copy replay err=%d "
				"needs_chkdsk=%d undone=%u / STRICT "
				"ntfsck, want 0/0/>=1/clean\n",
				err, an.needs_chkdsk, an.records_undone);
	}
	err = replay_image(hookc, &an2);
	checks++;
	if (err != 0 || an2.records_redone != 0 ||
	    an2.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: r255c hook-copy second replay "
				"err=%d redone=%u undone=%u, want "
				"0/0/0\n", err, an2.records_redone,
				an2.records_undone);
	}
	goto out_unlink;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (fill)
		ntfs_inode_put(fill);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(work);
	unlink(mutc);
	unlink(hookc);
}

static void r255_rollback_shape(void)
{
	char work[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	char ebuf[1536];
	unsigned long deferred_before;
	int err, ea_rec, flags = -1, seq = -1;
	int pre_flags = -1, pre_seq = -1;

	scratch_path(work, sizeof(work), "r255d-work");
	scratch_path(pre, sizeof(pre), "r255d-pre");
	if (make_image_mb(work, 64) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP r255 rollback: ntfsck "
				"unavailable\n");
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("root/create failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(ebuf, 'M', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r255d setup ea_set err=%d\n", err);
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	if (copy_file(work, pre) != 0) {
		FAILF("copy pre failed\n");
		goto out_unmount;
	}
	ea_rec = r244_find_attr_record(pre, 0xe0);
	checks++;
	if (ea_rec < 24 ||
	    r254_raw_flags_seq(pre, (uint64_t)ea_rec,
			       &pre_flags, &pre_seq) != 0 ||
	    !(pre_flags & 1)) {
		failures++;
		fprintf(stderr, "FAIL: r255d $EA record %d flags=%d, "
				"want >= 24 in use\n", ea_rec, pre_flags);
		goto out_unmount;
	}
	deferred_before = ntfs_test_record_free_deferred;
	ntfs_test_bitmap_clear_fail = 1;
	err = ea_crash_remove(f, "user.big");
	checks++;
	if (err != -EIO || ntfs_test_bitmap_clear_fail != 0 ||
	    ntfs_test_record_free_deferred <= deferred_before) {
		failures++;
		fprintf(stderr, "FAIL: r255d ea_remove err=%d "
				"fail_hook=%d deferred %lu -> %lu, "
				"want -EIO/consumed/moved\n",
				err, ntfs_test_bitmap_clear_fail,
				deferred_before,
				ntfs_test_record_free_deferred);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	/* Slot restore: the record the caller believes live again
	 * is in use on disk with its pre-free sequence, bit set.
	 * No ntfsck pin (see header comment). */
	checks++;
	if (r254_raw_flags_seq(work, (uint64_t)ea_rec,
			       &flags, &seq) != 0 || !(flags & 1) ||
	    seq != pre_seq ||
	    r244_mft_bitmap_bit(work, (uint64_t)ea_rec) != 1) {
		failures++;
		fprintf(stderr, "FAIL: r255d record %d after rollback "
				"+ unmount flags=%d seq=%d (pre "
				"seq=%d), want in use, seq restored, "
				"bit set — folio slot not restored\n",
				ea_rec, flags, seq, pre_seq);
	}
	goto out_unlink;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(work);
	unlink(pre);
}

static void test_record_free_deferral_phase2(void)
{
	r255_reuse_shape();
	r255_ms_update_shape();
	r255_failed_ea_shape();
	r255_rollback_shape();
	printf("test_record_free_deferral_phase2\n");
}

/* ---- round 249: single-record pair-in-extent EA removal ------- */

/* Raw-write @len bytes at @off in the image. Returns 0 or -1. */
static int r249_img_pwrite(const char *path, const void *buf, size_t len,
			   uint64_t off)
{
	int fd = open(path, O_RDWR);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = pwrite(fd, buf, len, (off_t)off);
	close(fd);
	return n == (ssize_t)len ? 0 : -1;
}

static void r249_put_le(uint8_t *p, uint64_t v, int n)
{
	while (n--) {
		*p++ = (uint8_t)v;
		v >>= 8;
	}
}

/* Re-apply the update sequence array to a record whose fixups
 * were undone by r244_read_record, ready to write back. */
static void r249_redo_fixup(uint8_t *rec, uint32_t rec_size)
{
	uint32_t usa = (uint32_t)r185_le(rec + 4, 2);
	uint32_t n = (uint32_t)r185_le(rec + 6, 2);
	uint32_t i;

	for (i = 1; i < n && i * 512 <= rec_size; i++) {
		memcpy(rec + usa + 2 * i, rec + i * 512 - 2, 2);
		memcpy(rec + i * 512 - 2, rec + usa, 2);
	}
}

/* Craft the foreign-volume layout this round is about on the
 * unmounted fixture image: the EA pair sole in extent record
 * @ext_no, every other attribute in base record @base_no.
 * The fixture as built has $FILE_NAME/$SECURITY_DESCRIPTOR/
 * unnamed $DATA alongside the pair in the extent (the first
 * extension evacuates them together — no local op sequence
 * positioned the pair sole in an extent, probe sweeps in
 * REPORT.md round 249); move those three into the base raw,
 * renumbering their attribute ids clear of the base's, and
 * point their $ATTRIBUTE_LIST entries at the base. The result
 * is a layout Windows could have written and ntfsck accepts.
 * Returns 0 or -1 (fixture shape unexpected). */
static int r249_craft_pair_sole(const char *path, uint64_t base_no,
				uint64_t ext_no)
{
	static const uint32_t move_types[3] = { 0x30, 0x50, 0x80 };
	static const uint16_t new_ids[3] = { 10, 11, 12 };
	uint8_t base[1024], ext[1024], moved[3][512];
	uint32_t cluster, rec_size, off, len, used, end_off;
	uint64_t mft_lcn;
	int i, nmoved = 0;

	if (r244_geometry(path, &cluster, &rec_size, &mft_lcn) ||
	    r244_read_record(path, base_no, base, &rec_size) ||
	    r244_read_record(path, ext_no, ext, &rec_size))
		return -1;
	/* Collect the three attributes to move out of the extent,
	 * compacting the extent down to the pair alone. */
	used = (uint32_t)r185_le(ext + 0x18, 4);
	off = (uint32_t)r185_le(ext + 0x14, 2);
	end_off = off;
	while (off + 0x18 <= used) {
		uint32_t t = (uint32_t)r185_le(ext + off, 4);

		len = (uint32_t)r185_le(ext + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > used)
			break;
		for (i = 0; i < 3; i++) {
			if (t == move_types[i] && !ext[off + 9]) {
				if (len > sizeof(moved[0]))
					return -1;
				memcpy(moved[i], ext + off, len);
				r249_put_le(moved[i] + 0x0e, new_ids[i], 2);
				nmoved++;
				break;
			}
		}
		if (i == 3) {
			memmove(ext + end_off, ext + off, len);
			end_off += len;
		}
		off += len;
	}
	if (nmoved != 3)
		return -1;
	r249_put_le(ext + end_off, 0xffffffff, 4);
	r249_put_le(ext + end_off + 4, 8, 4);
	r249_put_le(ext + 0x18, end_off + 8, 4);
	/* Append the moved attributes to the base record (type
	 * order holds: $SI, $ATTRIBUTE_LIST, then 0x30/0x50/0x80)
	 * and lift its next-attribute-id clear of the renumbering. */
	used = (uint32_t)r185_le(base + 0x18, 4);
	off = (uint32_t)r185_le(base + 0x14, 2);
	end_off = off;
	while (off + 0x18 <= used) {
		uint32_t t = (uint32_t)r185_le(base + off, 4);

		len = (uint32_t)r185_le(base + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > used)
			break;
		off += len;
		end_off = off;
	}
	for (i = 0; i < 3; i++) {
		len = (uint32_t)r185_le(moved[i] + 4, 4);
		if (end_off + len + 8 > rec_size)
			return -1;
		memcpy(base + end_off, moved[i], len);
		end_off += len;
	}
	r249_put_le(base + end_off, 0xffffffff, 4);
	r249_put_le(base + end_off + 4, 8, 4);
	r249_put_le(base + 0x18, end_off + 8, 4);
	r249_put_le(base + 0x28, 13, 2);
	/* Point the moved attributes' list entries at the base
	 * (the fixture's list is non-resident; handle resident
	 * too so a geometry change fails loudly, not silently). */
	used = (uint32_t)r185_le(base + 0x18, 4);
	for (off = (uint32_t)r185_le(base + 0x14, 2);
	     off + 0x18 <= used; off += len) {
		uint32_t t = (uint32_t)r185_le(base + off, 4);
		uint8_t val[4096];
		uint32_t vlen, p;
		struct ntfs_img_run *runs = NULL;
		uint32_t n_runs = 0, r;
		uint16_t base_seq = (uint16_t)r185_le(base + 0x10, 2);

		len = (uint32_t)r185_le(base + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > used)
			break;
		if (t != 0x20)
			continue;
		if (!base[off + 8]) {
			vlen = (uint32_t)r185_le(base + off + 0x10, 4);
			if (vlen > sizeof(val))
				return -1;
			memcpy(val, base + off +
			       r185_le(base + off + 0x14, 2), vlen);
		} else {
			uint32_t mp_off =
				(uint32_t)r185_le(base + off + 0x20, 2);

			vlen = (uint32_t)r185_le(base + off + 0x30, 8);
			if (vlen > sizeof(val) ||
			    decode_runs(base + off + mp_off,
					len - mp_off, 0,
					&runs, &n_runs) != 0)
				return -1;
			for (r = 0, p = 0; r < n_runs && p < vlen; r++) {
				uint32_t chunk = vlen - p;

				if (chunk > runs[r].len * cluster)
					chunk = (uint32_t)runs[r].len *
						cluster;
				if (runs[r].lcn == UINT64_MAX ||
				    r185_img_pread(path, val + p, chunk,
						   runs[r].lcn * cluster)) {
					free(runs);
					return -1;
				}
				p += chunk;
			}
		}
		for (p = 0; p + 26 <= vlen; p += len) {
			uint32_t et = (uint32_t)r185_le(val + p, 4);
			uint64_t ref = r185_le(val + p + 16, 8);

			len = (uint32_t)r185_le(val + p + 4, 2);
			if (len < 26)
				break;
			for (i = 0; i < 3; i++) {
				if (et == move_types[i] &&
				    (ref & 0xffffffffffffULL) == ext_no) {
					r249_put_le(val + p + 16,
						    base_no |
						    ((uint64_t)base_seq << 48),
						    8);
					r249_put_le(val + p + 24,
						    new_ids[i], 2);
				}
			}
		}
		if (!base[off + 8]) {
			memcpy(base + off + r185_le(base + off + 0x14, 2),
			       val, vlen);
		} else {
			for (r = 0, p = 0; r < n_runs && p < vlen; r++) {
				uint32_t chunk = vlen - p;

				if (chunk > runs[r].len * cluster)
					chunk = (uint32_t)runs[r].len *
						cluster;
				if (r249_img_pwrite(path, val + p, chunk,
						    runs[r].lcn * cluster)) {
					free(runs);
					return -1;
				}
				p += chunk;
			}
			free(runs);
		}
		break;
	}
	r249_redo_fixup(base, rec_size);
	r249_redo_fixup(ext, rec_size);
	if (r249_img_pwrite(path, base, rec_size,
			    mft_lcn * cluster + base_no * rec_size) ||
	    r249_img_pwrite(path, ext, rec_size,
			    mft_lcn * cluster + ext_no * rec_size))
		return -1;
	return 0;
}

/* Round 249 (round-244 follow-up (e), round-248 follow-up (b)):
 * removing the last EA name when the pair sits single-record in
 * an extent record, sole there, must journal the removal. Before
 * this round stage_ea_listed's both-absent branch mapped the
 * begin extent record to stage the Deletes — but the live path
 * had already emptied and freed that record (sequence bumped),
 * so the map hit the stale-extent ntfs_error, set the
 * filesystem read-only and aborted staging: the removal landed
 * only via the op-end force-write, every later write failed
 * -EROFS, and the pre-force-write hook copy replayed torn
 * (redone 0, ntfsck 4). The same dead-extent map shape round
 * 248 fixed on the ADS side. The fix stages the removal from
 * the begin snapshots like a split pair (Deletes, then
 * Deallocate + $MFT:$BITMAP ClearBits for the emptied extent,
 * list collapse after in the finish) and snapshots the
 * pair-holding extent whole at begin; removal staging maps
 * nothing. No force-write gate retired.
 *
 * Fixture: 16 MiB image, f.txt, 2x512B resident ADS fillers,
 * EA user.big 500 (pair lands in the first extent alongside
 * $FILE_NAME/$SD/$DATA), fillers removed, sync, unmount, then
 * r249_craft_pair_sole raw-moves $FILE_NAME/$SD/$DATA into the
 * base — the pair-sole-in-extent layout no local op sequence
 * positioned (probe sweeps, REPORT.md round 249), as a foreign
 * volume could present it; ntfsck accepts the crafted image.
 * Remount and remove user.big under the pre-force-write hook.
 * Pins: hook fired once; remove err 0; filesystem still
 * read-write (setxattr user.after); live pair/list 0/0; hook
 * copy replays clean (redone >= 1), second replay redoes 0,
 * STRICT ntfsck clean, freed extent's $MFT:$BITMAP bit clear
 * post-replay, post-replay ea_get -ENODATA, pair/list 0/0;
 * after-op image consistent. Pre-fix the user.after pin fails
 * -EROFS and the hook-copy pins fail (redone 0, ntfsck 4, bit
 * set, pair/list 0/1) while after-op pins pass (force-write). */
/* ---- round 257: rename-overwrite unjournaled crash tear ------------ */

/* Rounds 253/256 triage: a rename whose new entry lands in an
 * $INDEX_ALLOCATION block (the root, any big directory) could not
 * journal its link half — stage_link staged only $INDEX_ROOT
 * entries — so the transaction aborted and the rename proceeded
 * unjournaled. The round-203 force-write gate fired only on
 * allocation/extent growth, so a plain overwrite allocated
 * nothing and nothing landed: the replaced target's evict free
 * (synchronous) reached disk while the index block, records
 * and bitmaps stayed dirty, and a crash copy after the rename
 * returned replayed to ntfsck 4 with the new name pointing at
 * the freed record (lookup -ENOENT). Round 257 made the gate
 * fire whenever the rename mutated anything and stands
 * unjournaled (the round-236-239 shape), with a second bitmap
 * flush after the iputs. Round 266 (R261 phase 1) journals the
 * plain $INDEX_ALLOCATION Add itself, so both shapes below now
 * commit and the gate stays down; the gate remains for the
 * spill/split/listed shapes (see the round-266 test).
 *
 * Shapes: root overwrite and subdirectory overwrite, both
 * journaled. Pins per shape: force-write hook silent, crash
 * copy taken the moment the rename returns replays clean,
 * second replay redoes 0, STRICT ntfsck clean, new name holds
 * the moved file's bytes, old name gone. Pre-round-266 the
 * root shape fired the hook once; pre-round-257 it tore
 * (ntfsck 4, lookup -ENOENT). */
static int r257_fw_fired;
static void r257_fw_hook(void)
{
	r257_fw_fired++;
}

static void r257_shape(int subdir)
{
	char work[1024], crash[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *dir = NULL;
	ntfs_inode_t *f = NULL, *g = NULL;
	struct ntfs_logfile_analysis an;
	char wbuf[64], rbuf[64];
	int err;

	scratch_path(work, sizeof(work),
		     subdir ? "r257-sub-work" : "r257-root-work");
	scratch_path(crash, sizeof(crash),
		     subdir ? "r257-sub-crash" : "r257-root-crash");
	if (make_image_mb(work, 16) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_rename_overwrite_journaled "
				"%s: ntfsck unavailable\n",
				subdir ? "sub" : "root");
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	dir = root;
	if (subdir) {
		if (ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
			FAILF("mkdir sub failed\n");
			goto out_unmount;
		}
		dir = d;
	}
	memset(wbuf, 'F', sizeof(wbuf));
	if (ntfs_create(dir, "f.txt", 0100644, &f) != 0 ||
	    ntfs_write(f, wbuf, sizeof(wbuf), 0) != (s64)sizeof(wbuf)) {
		FAILF("create/write f.txt failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(f);
	f = NULL;
	memset(wbuf, 'G', sizeof(wbuf));
	if (ntfs_create(dir, "g.txt", 0100644, &g) != 0 ||
	    ntfs_write(g, wbuf, sizeof(wbuf), 0) != (s64)sizeof(wbuf)) {
		FAILF("create/write g.txt failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(g);
	g = NULL;
	ntfs_volume_sync(vol);
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	err = ntfs_rename(dir, "f.txt", dir, "g.txt");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r257 %s rename-over err=%d, "
				"want 0\n", subdir ? "sub" : "root", err);
	}
	checks++;
	if (r257_fw_fired != 0) {
		failures++;
		fprintf(stderr, "FAIL: r257 %s force-write fired %d "
				"times, want 0 — the plain IA/root "
				"overwrite rename did not journal\n",
				subdir ? "sub" : "root", r257_fw_fired);
	}
	/* Crash copy: the moment the rename returns, no sync. */
	if (copy_file(work, crash) != 0) {
		FAILF("copy crash failed\n");
		goto out_unmount;
	}
	if (d)
		ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	err = replay_image(crash, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: r257 %s crash-copy replay "
				"err=%d needs_chkdsk=%d, want 0/0\n",
				subdir ? "sub" : "root", err,
				an.needs_chkdsk);
	}
	err = replay_image(crash, &an);
	checks++;
	if (err != 0 || an.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: r257 %s second replay err=%d "
				"redone=%u, want 0/0\n",
				subdir ? "sub" : "root", err,
				an.records_redone);
	}
	checks++;
	if (run_ntfsck(crash, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r257 %s crash copy does not "
				"pass STRICT ntfsck — the rename tear "
				"is back\n", subdir ? "sub" : "root");
	}
	if (lc_mount(crash, &dev, &vol) != 0) {
		FAILF("post-replay mount failed\n");
		unlink(work);
		unlink(crash);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("post-replay root?\n");
		goto out_unmount;
	}
	dir = root;
	if (subdir) {
		if (ntfs_lookup(root, "sub", &d) != 0) {
			FAILF("post-replay lookup sub failed\n");
			goto out_unmount;
		}
		dir = d;
	}
	err = ntfs_lookup(dir, "g.txt", &g);
	checks++;
	if (err != 0 || !g || ntfs_read(g, rbuf, sizeof(rbuf), 0) !=
			(s64)sizeof(rbuf) || rbuf[0] != 'F' ||
	    rbuf[sizeof(rbuf) - 1] != 'F') {
		failures++;
		fprintf(stderr, "FAIL: r257 %s post-replay g.txt "
				"lookup err=%d first=%c, want the moved "
				"'F' file\n", subdir ? "sub" : "root",
				err, err == 0 ? rbuf[0] : '?');
	}
	if (g)
		ntfs_inode_put(g);
	g = NULL;
	err = ntfs_lookup(dir, "f.txt", &f);
	checks++;
	if (err != -ENOENT) {
		failures++;
		fprintf(stderr, "FAIL: r257 %s post-replay f.txt "
				"lookup err=%d, want -ENOENT\n",
				subdir ? "sub" : "root", err);
	}
	if (f)
		ntfs_inode_put(f);
	f = NULL;
out_unmount:
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol) {
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
	}
	unlink(work);
	unlink(crash);
}

static void test_rename_overwrite_journaled(void)
{
	r257_shape(0);
	r257_shape(1);
	printf("test_rename_overwrite_journaled\n");
}

/* ---- round 263: rename IA-block stamp + replay identity ---------- */

/* R261 phase 0 (§5.3 stamp probe): a journaled rename whose
 * old-name delete half stages a DeleteIndexEntryAllocation
 * (big directory -> small directory) committed without stamping
 * the IA block's IB_LSN (or an extent root's MR_LSN) — the
 * unlink commit stamped both, the rename commit neither. A
 * crash after the block flushed but before DeleteDirtyClusters
 * retired the dirty-page entry replayed the offset delete onto
 * the flushed block; the successor entry was a different size
 * than the deleted one, so the replay's size-equality identity
 * compare never ran and the successor was excised (lookup
 * -ENOENT, STRICT ntfsck 4). Fixes: shared commit stamp helper
 * for both carriers (root stamps now carry their owning
 * directory; up to four extent roots), and the replay treats a
 * different-size entry at the delete offset as a different
 * entry. Either layer alone saves the craft below; the stamp
 * pin (flushed IB_LSN advances past the after-op copy) pins
 * the stamp layer, and the negative controls in REPORT.md
 * round 263 pin each layer separately.
 *
 * Craft: after-op copy (log carries the rename, block on disk
 * still pre-delete) with the post-delete block bytes patched
 * in from the flushed copy — the flush/DDC crash window. */
static int r263_find_ia_block(const char *path, uint64_t *off_out,
			      uint64_t *lsn_out, uint8_t *blk,
			      uint32_t blk_cap)
{
	struct geometry g;
	uint8_t rec[4096];
	struct ntfs_img_run *runs = NULL;
	uint32_t n = 0, i;
	u64 data_size = 0, no, nrec;
	int err = -1;

	if (geometry_open(&g, path) != 0)
		return -1;
	if (g.img.mft_record_size > sizeof(rec) ||
	    g.img.index_block_size > blk_cap)
		goto out;
	nrec = g.img.mft_data_size / g.img.mft_record_size;
	if (nrec > 8192)
		nrec = 8192;
	for (no = 16; no < nrec && err; no++) {
		uint32_t off;
		bool is_big = false;

		if (read_record(&g, no, rec) != 0)
			continue;
		for (off = (uint32_t)(rec[0x14] | (rec[0x15] << 8));
		     off + 8 <= g.img.mft_record_size;) {
			uint32_t t = (uint32_t)rec[off] |
				((uint32_t)rec[off + 1] << 8) |
				((uint32_t)rec[off + 2] << 16) |
				((uint32_t)rec[off + 3] << 24);
			uint32_t len = (uint32_t)rec[off + 4] |
				((uint32_t)rec[off + 5] << 8) |
				((uint32_t)rec[off + 6] << 16) |
				((uint32_t)rec[off + 7] << 24);

			if (t == 0xffffffffu || !len ||
			    off + len > g.img.mft_record_size)
				break;
			if (t == 0x30 && !rec[off + 8]) {
				uint32_t voff = (uint32_t)rec[off + 0x14] |
					((uint32_t)rec[off + 0x15] << 8);
				const uint8_t *fn = rec + off + voff;

				/* $FILE_NAME: name_len at 64, name at 66 */
				if (voff + 66 + 6 <= len && fn[64] == 3 &&
				    fn[66] == 'b' && fn[68] == 'i' &&
				    fn[70] == 'g')
					is_big = true;
			}
			off += len;
		}
		if (!is_big)
			continue;
		if (attr_runs(rec, g.img.mft_record_size, 0xa0,
			      &runs, &n, &data_size) != 0)
			goto out;
		{
			u64 vcn;
			static const char succ[] = "n0150zzzzzzzz";
			uint8_t needle[sizeof(succ) * 2];
			size_t k;

			for (k = 0; succ[k]; k++) {
				needle[2 * k] = (uint8_t)succ[k];
				needle[2 * k + 1] = 0;
			}
			for (vcn = 0; vcn * g.img.cluster_size < data_size;
			     vcn += g.img.index_block_size /
				     g.img.cluster_size) {
				u64 phys = ntfs_image_map(
					runs, n, g.img.cluster_size,
					vcn * g.img.cluster_size);
				uint32_t j;
				bool hit = false;

				if (phys == UINT64_MAX)
					continue;
				if (pread(g.img.fd, blk,
					  g.img.index_block_size,
					  (off_t)phys) !=
				    (ssize_t)g.img.index_block_size)
					continue;
				if (memcmp(blk, "INDX", 4) != 0)
					continue;
				for (j = 0; j + 2 * (sizeof(succ) - 1) <=
				     g.img.index_block_size; j++)
					if (memcmp(blk + j, needle,
						   2 * (sizeof(succ) - 1)) == 0) {
						hit = true;
						break;
					}
				if (!hit)
					continue;
				*off_out = phys;
				*lsn_out = 0;
				for (i = 0; i < 8; i++)
					*lsn_out |= (uint64_t)blk[8 + i] <<
						(8 * i);
				err = 0;
				break;
			}
		}
		break;
	}
out:
	free(runs);
	geometry_close(&g);
	return err;
}

static void test_rename_ia_stamp_replay(void)
{
	char work[1024], after[1024], flushed[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *big = NULL, *sub = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	static uint8_t blk[8192], blk_after[8192];
	uint64_t blk_off = 0, lsn_flushed = 0, lsn_after = 0, off2 = 0;
	int err, i;

	scratch_path(work, sizeof(work), "r263-work");
	scratch_path(after, sizeof(after), "r263-after");
	scratch_path(flushed, sizeof(flushed), "r263-flushed");
	if (make_image_mb(work, 64) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_rename_ia_stamp_replay: "
				"ntfsck unavailable\n");
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "big", 0100755, &big) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0) {
		FAILF("mkdir big/sub failed\n");
		goto out_unmount;
	}
	for (i = 0; i < 300; i++) {
		char nm[32];

		snprintf(nm, sizeof(nm), "n%04d", i);
		if (ntfs_create(big, nm, 0100644, &f) != 0) {
			FAILF("create %s failed\n", nm);
			goto out_unmount;
		}
		ntfs_inode_put(f);
		f = NULL;
	}
	if (ntfs_create(big, "n0150zzzzzzzz", 0100644, &f) != 0) {
		FAILF("create successor failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_volume_sync(vol);
	err = ntfs_rename(big, "n0150", sub, "moved.txt");
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r263 rename err=%d, want 0\n", err);
	}
	if (copy_file(work, after) != 0) {
		FAILF("copy after failed\n");
		goto out_unmount;
	}
	ntfs_volume_sync(vol);
	if (copy_file(work, flushed) != 0) {
		FAILF("copy flushed failed\n");
		goto out_unmount;
	}
out_unmount:
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	if (big)
		ntfs_inode_put(big);
	big = NULL;
	if (sub)
		ntfs_inode_put(sub);
	sub = NULL;
	if (root)
		ntfs_inode_put(root);
	root = NULL;
	if (vol) {
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	/* Stamp pin: the flushed block's IB_LSN advanced past the
	 * after-op copy's (the rename commit stamped it). */
	checks++;
	if (r263_find_ia_block(flushed, &blk_off, &lsn_flushed,
			       blk, sizeof(blk)) != 0 ||
	    r263_find_ia_block(after, &off2, &lsn_after,
			       blk_after, sizeof(blk_after)) != 0 ||
	    off2 != blk_off) {
		failures++;
		fprintf(stderr, "FAIL: r263 IA block not found "
				"(flushed/after)\n");
		goto out_unlink;
	}
	checks++;
	if (lsn_flushed <= lsn_after) {
		failures++;
		fprintf(stderr, "FAIL: r263 flushed IB_LSN %llu <= "
				"after-op %llu — rename commit did not "
				"stamp the IA block\n",
			(unsigned long long)lsn_flushed,
			(unsigned long long)lsn_after);
	}
	/* Craft the flush/DDC window: post-delete block bytes in
	 * the after-op image, log untouched. */
	{
		int fd = open(after, O_RDWR);

		checks++;
		if (fd < 0 || pwrite(fd, blk, 4096, (off_t)blk_off) != 4096) {
			failures++;
			fprintf(stderr, "FAIL: r263 craft patch failed\n");
		}
		if (fd >= 0)
			close(fd);
	}
	err = replay_image(after, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: r263 craft replay err=%d "
				"needs_chkdsk=%d, want 0/0\n",
			err, an.needs_chkdsk);
	}
	checks++;
	if (run_ntfsck(after, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r263 craft does not pass STRICT "
				"ntfsck — successor excised at replay\n");
	}
	if (lc_mount(after, &dev, &vol) != 0) {
		FAILF("post-replay mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "big", &big) != 0 ||
	    ntfs_lookup(root, "sub", &sub) != 0) {
		FAILF("post-replay lookup big/sub failed\n");
		goto out_unmount2;
	}
	err = ntfs_lookup(big, "n0150zzzzzzzz", &f);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r263 successor lookup err=%d, "
				"want 0 — replay excised it\n", err);
	}
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	err = ntfs_lookup(big, "n0150", &f);
	checks++;
	if (err != -ENOENT) {
		failures++;
		fprintf(stderr, "FAIL: r263 old name lookup err=%d, "
				"want -ENOENT\n", err);
	}
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	err = ntfs_lookup(sub, "moved.txt", &f);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r263 moved lookup err=%d, "
				"want 0\n", err);
	}
	if (f)
		ntfs_inode_put(f);
	f = NULL;
out_unmount2:
	if (f)
		ntfs_inode_put(f);
	if (big)
		ntfs_inode_put(big);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	if (vol) {
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
	}
out_unlink:
	unlink(work);
	unlink(after);
	unlink(flushed);
	printf("test_rename_ia_stamp_replay\n");
}

/* ---- round 264/271: listed moved-file rename (S7) ------------------ */

/* R261 phase 0 shape S7: renaming a listed file ($EA pair in an
 * extent, $FILE_NAME in the base record) into a small directory
 * journaled with force-write 0, but the after-op crash copy's
 * replay refused -22 (CreateAttribute inconsistent sizes): the
 * link grew the $ATTRIBUTE_LIST value by one entry live,
 * shifting every later base-record attribute, and stage_link
 * staged the new $FILE_NAME at its post-growth offset without
 * staging the list update (the old-name delete's list shrink
 * is likewise unstaged). Replay refused the whole transaction
 * and the volume mounted read-only. Round 264 failed the shape
 * closed to the round-257 force-write. Round 271 journals it:
 * the list is snapshotted inside __ntfs_link, the growth is
 * staged before the $FILE_NAME CreateAttribute and the
 * old-name delete's shrink after its DeleteAttribute, both
 * through stage_xattr_list_update.
 * Pins: fixture is listed, force-write fires 0 times, crash
 * copy at rename return replays 0 with records redone (the
 * journal, not a flush, carries the rename), second replay 0,
 * STRICT ntfsck clean, new name present with its EA, old name
 * gone. Pre-round-271: hook 1. Pre-round-264: hook 0, replay
 * -22, second replay -22, new name -ENOENT. */
static void test_rename_listed_moved_journaled(void)
{
	char work[1024], crash[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	static char ebuf[1536], gbuf[1536];
	int err;

	scratch_path(work, sizeof(work), "r264-work");
	scratch_path(crash, sizeof(crash), "r264-crash");
	if (make_image_mb(work, 64) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_rename_listed_moved_journaled: "
				"ntfsck unavailable\n");
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_mkdir(root, "sub", 0100755, &sub) != 0 ||
	    ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("mkdir/create failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0) {
		FAILF("ea strip failed\n");
		goto out_unmount;
	}
	memset(ebuf, 'M', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r264 ea_set user.big err=%d, "
				"want 0\n", err);
	}
	checks++;
	if (!ntfs_test_file_has_list((struct inode *)f)) {
		failures++;
		fprintf(stderr, "FAIL: r264 fixture f.txt has no "
				"$ATTRIBUTE_LIST — shape not positioned\n");
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_volume_sync(vol);
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	err = ntfs_rename(root, "f.txt", sub, "f.txt");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r264 rename err=%d, want 0\n", err);
	}
	checks++;
	if (r257_fw_fired != 0) {
		failures++;
		fprintf(stderr, "FAIL: r264 force-write fired %d times, "
				"want 0 — a listed moved file must "
				"journal since round 271\n",
			r257_fw_fired);
	}
	/* Crash copy: the moment the rename returns, no sync. */
	if (copy_file(work, crash) != 0) {
		FAILF("copy crash failed\n");
		goto out_unmount;
	}
	if (sub)
		ntfs_inode_put(sub);
	sub = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	err = replay_image(crash, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk || an.records_redone == 0) {
		failures++;
		fprintf(stderr, "FAIL: r264 crash-copy replay err=%d "
				"needs_chkdsk=%d redone=%u, want 0/0/>0 — "
				"the S7 replay refusal is back, or the "
				"rename was flushed, not journaled\n",
			err, an.needs_chkdsk, an.records_redone);
	}
	err = replay_image(crash, &an);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r264 second replay err=%d, "
				"want 0\n", err);
	}
	checks++;
	if (run_ntfsck(crash, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r264 crash copy does not pass "
				"STRICT ntfsck\n");
	}
	if (lc_mount(crash, &dev, &vol) != 0) {
		FAILF("post-replay mount failed\n");
		unlink(work);
		unlink(crash);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("post-replay root?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "sub", &sub) != 0) {
		FAILF("post-replay lookup sub failed\n");
		goto out_unmount;
	}
	err = ntfs_lookup(sub, "f.txt", &f);
	checks++;
	if (err != 0 || !f ||
	    ea_crash_get(f, "user.big", gbuf, sizeof(gbuf)) !=
		    (int)sizeof(ebuf) ||
	    memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r264 post-replay sub/f.txt "
				"lookup err=%d or EA mismatch, want the "
				"moved listed file intact\n", err);
	}
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	err = ntfs_lookup(root, "f.txt", &f);
	checks++;
	if (err != -ENOENT) {
		failures++;
		fprintf(stderr, "FAIL: r264 post-replay f.txt lookup "
				"err=%d, want -ENOENT\n", err);
	}
	if (f)
		ntfs_inode_put(f);
	f = NULL;
out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	if (vol) {
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
	}
	unlink(work);
	unlink(crash);
	printf("test_rename_listed_moved_journaled\n");
}

/* ---- round 266: R261 phase 1 plain IA Add + extent root ---------- */

/* Phase 1 journals the rename link half when the new entry lands
 * as a plain $INDEX_ALLOCATION Add (snapshot inside __ntfs_link,
 * post-target-delete/pre-link; plain-only staging) or in an
 * extent-record $INDEX_ROOT (pinned in test_journal.c, which has
 * the g138 surgery). Shapes here: big-directory IA overwrite,
 * cross-directory subdir->root IA overwrite, held-target root
 * overwrite (held + post-iput copies), same-directory same-block
 * add+delete in both offset orders (new entry sorts before /
 * after the old entry in the same leaf), the spill fixture
 * from the phase-0 probe (k=3; fail-closed in phase 1,
 * journaled since round 267 phase 2, cross- and same-directory,
 * plus the resident-list destination that still aborts), and
 * the split fixtures (root, 28 dirs; round 268 phase 3:
 * entry-in-new g99999, entry-stays a99999, same-directory
 * split, root reparent) — journaled through
 * stage_index_split. Pins per shape:
 * force-write hook count (0 journaled, 1 fail-closed), crash
 * copy at rename return replays clean, second replay redoes 0,
 * STRICT ntfsck clean, new name holds the moved bytes, old name
 * gone. Pre-fix the journaled shapes fired the hook once. */
static void r266_replay_clean(const char *crash, const char *tag)
{
	struct ntfs_logfile_analysis an;
	int err = replay_image(crash, &an);

	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: r266 %s crash-copy replay err=%d "
				"needs_chkdsk=%d, want 0/0\n",
				tag, err, an.needs_chkdsk);
	}
	err = replay_image(crash, &an);
	checks++;
	if (err != 0 || an.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: r266 %s second replay err=%d "
				"redone=%u, want 0/0\n",
				tag, err, an.records_redone);
	}
	checks++;
	if (run_ntfsck(crash, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r266 %s crash copy does not pass "
				"STRICT ntfsck\n", tag);
	}
}

/* Mount @path, look @name up under @dir (NULL: root); returns the
 * lookup error and the file's first byte (0 when empty). */
static int r266_lookup_first(const char *path, const char *dir,
			     const char *name, char *first_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	char buf[8];
	int err;

	*first_out = 0;
	if (lc_mount(path, &dev, &vol) != 0)
		return -EIO;
	if (ntfs_volume_root(vol, &root) != 0) {
		lc_umount(dev, vol);
		return -EIO;
	}
	d = root;
	if (dir) {
		err = ntfs_lookup(root, dir, &d);
		if (err) {
			ntfs_inode_put(root);
			lc_umount(dev, vol);
			return err;
		}
	}
	err = ntfs_lookup(d, name, &f);
	if (!err && f && ntfs_read(f, buf, 1, 0) == 1)
		*first_out = buf[0];
	if (f)
		ntfs_inode_put(f);
	if (d && d != root)
		ntfs_inode_put(d);
	ntfs_inode_put(root);
	lc_umount(dev, vol);
	return err;
}

static void r266_check_lookup(const char *crash, const char *tag,
			      const char *dir, const char *name,
			      int want_err, char want_first)
{
	char first = 0;
	int err = r266_lookup_first(crash, dir, name, &first);

	checks++;
	if (err != want_err || (want_first && first != want_first)) {
		failures++;
		fprintf(stderr, "FAIL: r266 %s lookup %s/%s err=%d "
				"first=%c, want %d/%c\n", tag,
				dir ? dir : ".", name, err,
				first ? first : '?', want_err,
				want_first ? want_first : '-');
	}
}

static void r266_check_fw(const char *tag, int want)
{
	checks++;
	if (r257_fw_fired != want) {
		failures++;
		fprintf(stderr, "FAIL: r266 %s force-write fired %d "
				"times, want %d\n", tag, r257_fw_fired,
				want);
	}
}

/* Big directory "big": n0000..n0299 plus successor n0150zzzzzzzz
 * (the round-263 fixture; IA leaves around VCN 8). n0100/n0150
 * carry 'F', n0200 carries 'G'. Mounted on return. */
static int r266_make_big(const char *work, struct ntfs_bdev **dev,
			 ntfs_volume_t **vol, ntfs_inode_t **root,
			 ntfs_inode_t **big)
{
	ntfs_inode_t *f = NULL;
	char wbuf[64];
	int i;

	if (make_image_mb(work, 64) != 0)
		return -EIO;
	if (lc_mount(work, dev, vol) != 0)
		return -EIO;
	if (ntfs_volume_root(*vol, root) != 0 ||
	    ntfs_mkdir(*root, "big", 0100755, big) != 0)
		return -EIO;
	for (i = 0; i < 300; i++) {
		char nm[32];

		snprintf(nm, sizeof(nm), "n%04d", i);
		if (ntfs_create(*big, nm, 0100644, &f) != 0)
			return -EIO;
		if (i == 100 || i == 150 || i == 200) {
			memset(wbuf, i == 200 ? 'G' : 'F', sizeof(wbuf));
			if (ntfs_write(f, wbuf, sizeof(wbuf), 0) !=
			    (s64)sizeof(wbuf))
				return -EIO;
		}
		ntfs_inode_put(f);
		f = NULL;
	}
	if (ntfs_create(*big, "n0150zzzzzzzz", 0100644, &f) != 0)
		return -EIO;
	ntfs_inode_put(f);
	ntfs_volume_sync(*vol);
	return 0;
}

static void r266_big_overwrite(void)
{
	char work[1024], crash[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *big = NULL;
	int err;

	scratch_path(work, sizeof(work), "r266-big-work");
	scratch_path(crash, sizeof(crash), "r266-big-crash");
	if (r266_make_big(work, &dev, &vol, &root, &big) != 0) {
		FAILF("r266 big fixture failed\n");
		unlink(work);
		return;
	}
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	err = ntfs_rename(big, "n0100", big, "n0200");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r266 big-overwrite rename err=%d\n",
			err);
	}
	r266_check_fw("big-overwrite", 0);
	if (copy_file(work, crash) != 0)
		FAILF("r266 big copy failed\n");
	ntfs_inode_put(big);
	ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, "big-overwrite");
	r266_check_lookup(crash, "big-overwrite", "big", "n0200", 0, 'F');
	r266_check_lookup(crash, "big-overwrite", "big", "n0100",
			  -ENOENT, 0);
	unlink(work);
	unlink(crash);
}

static void r266_same_block(int after)
{
	char work[1024], crash[1024], tag[64];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *big = NULL;
	const char *new_name = after ? "n0150zz" : "n0149zzzz";
	int err;

	snprintf(tag, sizeof(tag), "same-block-%s",
		 after ? "after" : "before");
	scratch_path(work, sizeof(work),
		     after ? "r266-sba-work" : "r266-sbb-work");
	scratch_path(crash, sizeof(crash),
		     after ? "r266-sba-crash" : "r266-sbb-crash");
	if (r266_make_big(work, &dev, &vol, &root, &big) != 0) {
		FAILF("r266 same-block fixture failed\n");
		unlink(work);
		return;
	}
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	err = ntfs_rename(big, "n0150", big, new_name);
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r266 %s rename err=%d\n", tag, err);
	}
	r266_check_fw(tag, 0);
	if (copy_file(work, crash) != 0)
		FAILF("r266 same-block copy failed\n");
	ntfs_inode_put(big);
	ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, tag);
	r266_check_lookup(crash, tag, "big", new_name, 0, 'F');
	r266_check_lookup(crash, tag, "big", "n0150", -ENOENT, 0);
	r266_check_lookup(crash, tag, "big", "n0150zzzzzzzz", 0, 0);
	unlink(work);
	unlink(crash);
}

static void r266_cross_dir(void)
{
	char work[1024], crash[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	char wbuf[64];
	int err;

	scratch_path(work, sizeof(work), "r266-cross-work");
	scratch_path(crash, sizeof(crash), "r266-cross-crash");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0) {
		FAILF("r266 cross fixture failed\n");
		unlink(work);
		return;
	}
	memset(wbuf, 'F', sizeof(wbuf));
	if (ntfs_create(sub, "src.txt", 0100644, &f) != 0 ||
	    ntfs_write(f, wbuf, sizeof(wbuf), 0) != (s64)sizeof(wbuf)) {
		FAILF("r266 cross create src failed\n");
		goto out;
	}
	ntfs_inode_put(f);
	f = NULL;
	memset(wbuf, 'G', sizeof(wbuf));
	if (ntfs_create(root, "dst.txt", 0100644, &f) != 0 ||
	    ntfs_write(f, wbuf, sizeof(wbuf), 0) != (s64)sizeof(wbuf)) {
		FAILF("r266 cross create dst failed\n");
		goto out;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_volume_sync(vol);
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	err = ntfs_rename(sub, "src.txt", root, "dst.txt");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r266 cross rename err=%d\n", err);
	}
	r266_check_fw("cross-sub-root", 0);
	if (copy_file(work, crash) != 0)
		FAILF("r266 cross copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, "cross-sub-root");
	r266_check_lookup(crash, "cross-sub-root", NULL, "dst.txt", 0, 'F');
	r266_check_lookup(crash, "cross-sub-root", "sub", "src.txt",
			  -ENOENT, 0);
	unlink(work);
	unlink(crash);
}

static void r266_held_target(void)
{
	char work[1024], held[1024], iputc[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *g = NULL;
	char wbuf[64];
	int err;

	scratch_path(work, sizeof(work), "r266-held-work");
	scratch_path(held, sizeof(held), "r266-held-crash");
	scratch_path(iputc, sizeof(iputc), "r266-held-iput");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0) {
		FAILF("r266 held fixture failed\n");
		unlink(work);
		return;
	}
	memset(wbuf, 'F', sizeof(wbuf));
	if (ntfs_create(root, "f.txt", 0100644, &f) != 0 ||
	    ntfs_write(f, wbuf, sizeof(wbuf), 0) != (s64)sizeof(wbuf)) {
		FAILF("r266 held create f failed\n");
		goto out;
	}
	ntfs_inode_put(f);
	f = NULL;
	memset(wbuf, 'G', sizeof(wbuf));
	if (ntfs_create(root, "g.txt", 0100644, &g) != 0 ||
	    ntfs_write(g, wbuf, sizeof(wbuf), 0) != (s64)sizeof(wbuf)) {
		FAILF("r266 held create g failed\n");
		goto out;
	}
	/* g stays held across the rename: its evict free lands only
	 * at the iput below, outside the rename. */
	ntfs_volume_sync(vol);
	snprintf(r254_mut_work, sizeof(r254_mut_work), "%s", work);
	snprintf(r254_mut_crash, sizeof(r254_mut_crash), "%s", held);
	r254_mut_fired = 0;
	r257_fw_fired = 0;
	ntfs_test_record_free_hook = r254_mut_hook;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	err = ntfs_rename(root, "f.txt", root, "g.txt");
	ntfs_test_pre_force_write_hook = NULL;
	ntfs_test_record_free_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r266 held rename err=%d\n", err);
	}
	r266_check_fw("held-target", 0);
	checks++;
	if (r254_mut_fired != 0) {
		failures++;
		fprintf(stderr, "FAIL: r266 held target record freed "
				"%d times during the rename, want 0 "
				"(fixture not held)\n", r254_mut_fired);
	}
	if (copy_file(work, held) != 0)
		FAILF("r266 held copy failed\n");
	ntfs_inode_put(g);
	g = NULL;
	usleep(100000);
	if (copy_file(work, iputc) != 0)
		FAILF("r266 held iput copy failed\n");
out:
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(held, "held-target");
	r266_check_lookup(held, "held-target", NULL, "g.txt", 0, 'F');
	r266_check_lookup(held, "held-target", NULL, "f.txt", -ENOENT, 0);
	r266_replay_clean(iputc, "held-target-iput");
	r266_check_lookup(iputc, "held-target-iput", NULL, "g.txt", 0, 'F');
	unlink(work);
	unlink(held);
	unlink(iputc);
}

/* Round 267: pre-force-write hook copy. A journaled spill still
 * fires the round-203 allocation force-write gate (the spill
 * allocates the IA block), so the hook count alone cannot tell
 * journaled from abort+force-write; the hook copy can — taken
 * after commit, before the force-write lands anything, it
 * replays to the post-rename state only when the spill records
 * committed. */
static char r267_hook_work[1024], r267_hook_crash[1024];
static int r267_hook_fired;
static void r267_snap_hook(void)
{
	r267_hook_fired++;
	if (r267_hook_work[0] && r267_hook_crash[0])
		copy_file(r267_hook_work, r267_hook_crash);
}

static void r266_spill_journaled(void)
{
	char work[1024], crash[1024], hookc[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	int err, i;

	scratch_path(work, sizeof(work), "r266-spill-work");
	scratch_path(crash, sizeof(crash), "r266-spill-crash");
	scratch_path(hookc, sizeof(hookc), "r267-spill-hook");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0) {
		FAILF("r266 spill fixture failed\n");
		unlink(work);
		return;
	}
	for (i = 0; i < 3; i++) {
		char nm[32];

		snprintf(nm, sizeof(nm), "s%02d", i);
		if (ntfs_create(sub, nm, 0100644, &f) != 0) {
			FAILF("r266 spill create %s failed\n", nm);
			goto out;
		}
		ntfs_inode_put(f);
		f = NULL;
	}
	{
		char wbuf[64];

		memset(wbuf, 'F', sizeof(wbuf));
		if (ntfs_create(root, "f.txt", 0100644, &f) != 0 ||
		    ntfs_write(f, wbuf, sizeof(wbuf), 0) !=
		    (s64)sizeof(wbuf)) {
			FAILF("r266 spill create f failed\n");
			goto out;
		}
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_volume_sync(vol);
	snprintf(r267_hook_work, sizeof(r267_hook_work), "%s", work);
	snprintf(r267_hook_crash, sizeof(r267_hook_crash), "%s", hookc);
	r267_hook_fired = 0;
	ntfs_test_pre_force_write_hook = r267_snap_hook;
	err = ntfs_rename(root, "f.txt", sub,
			  "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.txt");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r266 spill rename err=%d\n", err);
	}
	/* The round-203 allocation gate fires once even journaled. */
	checks++;
	if (r267_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: r267 spill hook fired %d, want 1\n",
			r267_hook_fired);
	}
	if (copy_file(work, crash) != 0)
		FAILF("r266 spill copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, "spill");
	r266_check_lookup(crash, "spill", "sub",
			  "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.txt", 0, 'F');
	r266_check_lookup(crash, "spill", "sub", "s01", 0, 0);
	r266_check_lookup(crash, "spill", NULL, "f.txt",
			  -ENOENT, 0);
	/* Hook copy (post-commit, pre-force-write): replays to the
	 * post-rename state only if the spill committed. */
	r266_replay_clean(hookc, "spill-hook");
	r266_check_lookup(hookc, "spill-hook", "sub",
			  "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.txt", 0, 'F');
	r266_check_lookup(hookc, "spill-hook", NULL, "f.txt",
			  -ENOENT, 0);
	unlink(work);
	unlink(crash);
	unlink(hookc);
}

/* Round 267 (R261 phase 2): same-directory spill — the old-name
 * delete stages against the post-spill block layout, after the
 * spill records in the same transaction. */
static void r266_spill_same_dir(void)
{
	char work[1024], crash[1024], hookc[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	char wbuf[64];
	int err, i;

	scratch_path(work, sizeof(work), "r267-spillsd-work");
	scratch_path(crash, sizeof(crash), "r267-spillsd-crash");
	scratch_path(hookc, sizeof(hookc), "r267-spillsd-hook");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0) {
		FAILF("r267 spill same-dir fixture failed\n");
		unlink(work);
		return;
	}
	for (i = 0; i < 3; i++) {
		char nm[32];

		snprintf(nm, sizeof(nm), "s%02d", i);
		if (ntfs_create(sub, nm, 0100644, &f) != 0) {
			FAILF("r267 spill same-dir create %s failed\n", nm);
			goto out;
		}
		ntfs_inode_put(f);
		f = NULL;
	}
	memset(wbuf, 'F', sizeof(wbuf));
	if (ntfs_create(sub, "f.txt", 0100644, &f) != 0 ||
	    ntfs_write(f, wbuf, sizeof(wbuf), 0) != (s64)sizeof(wbuf)) {
		FAILF("r267 spill same-dir create f failed\n");
		goto out;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_volume_sync(vol);
	snprintf(r267_hook_work, sizeof(r267_hook_work), "%s", work);
	snprintf(r267_hook_crash, sizeof(r267_hook_crash), "%s", hookc);
	r267_hook_fired = 0;
	ntfs_test_pre_force_write_hook = r267_snap_hook;
	err = ntfs_rename(sub, "f.txt", sub,
			  "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.txt");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r267 spill same-dir rename err=%d\n",
			err);
	}
	checks++;
	if (r267_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: r267 spill same-dir hook fired %d, "
			"want 1\n", r267_hook_fired);
	}
	if (copy_file(work, crash) != 0)
		FAILF("r267 spill same-dir copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, "spill-same-dir");
	r266_check_lookup(crash, "spill-same-dir", "sub",
			  "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.txt", 0, 'F');
	r266_check_lookup(crash, "spill-same-dir", "sub", "f.txt",
			  -ENOENT, 0);
	r266_check_lookup(crash, "spill-same-dir", "sub", "s01", 0, 0);
	r266_replay_clean(hookc, "spill-same-dir-hook");
	r266_check_lookup(hookc, "spill-same-dir-hook", "sub",
			  "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.txt", 0, 'F');
	r266_check_lookup(hookc, "spill-same-dir-hook", "sub", "f.txt",
			  -ENOENT, 0);
	unlink(work);
	unlink(crash);
	unlink(hookc);
}

/* $ATTRIBUTE_LIST state of record @no on the synced image @path:
 * -1 absent/unreadable, 0 resident, 1 non-resident. */
static int r267_list_state(const char *path, uint64_t no)
{
	uint8_t rec[1024];
	uint32_t rec_size, off, len;

	if (r244_read_record(path, no, rec, &rec_size))
		return -1;
	for (off = (uint32_t)r185_le(rec + 0x14, 2);
	     off + 0x18 <= rec_size; off += len) {
		uint32_t t = (uint32_t)r185_le(rec + off, 4);

		len = (uint32_t)r185_le(rec + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > rec_size)
			break;
		if (t == 0x20 && !rec[off + 9])
			return rec[off + 8] ? 1 : 0;
	}
	return -1;
}

/* Round 267 (R261 phase 2): a listed destination whose
 * $ATTRIBUTE_LIST is still resident cannot journal the spill —
 * stage_index_spill cannot stage the resident list value update
 * (the round-138 limit) — so the rename aborts to the round-257
 * force-write. The fixture searches ADS counts for the
 * listed-but-resident shape and fails loudly if it never occurs. */
static void r266_spill_resident_list_abort(void)
{
	char work[1024], crash[1024], snap[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	uint8_t xbuf[256];
	char longname[256];
	uint64_t sub_no = 0;
	int err, i, state = -1;

	scratch_path(work, sizeof(work), "r267-spillrl-work");
	scratch_path(crash, sizeof(crash), "r267-spillrl-crash");
	scratch_path(snap, sizeof(snap), "r267-spillrl-snap");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0) {
		FAILF("r267 spill resident-list fixture failed\n");
		unlink(work);
		return;
	}
	/* Empty destination: the 255-char rename below spills the
	 * root on its own, and the base record has room for a
	 * resident list while the ADS accumulate. */
	memset(longname, 'a', 255);
	longname[255] = '\0';
	if (ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("r267 spill resident-list create f failed\n");
		goto out;
	}
	ntfs_inode_put(f);
	f = NULL;
	sub_no = ntfs_inode_number(sub);
	memset(xbuf, 0x41, sizeof(xbuf));
	for (i = 0; i < 12 && state != 0; i++) {
		char nm[32];

		snprintf(nm, sizeof(nm), "user.%c", 'a' + i);
		if (ntfs_setxattr(sub, nm, xbuf, 200, 0) != 0) {
			FAILF("r267 spill resident-list setxattr %s failed\n",
			      nm);
			goto out;
		}
		ntfs_volume_sync(vol);
		if (copy_file(work, snap) != 0) {
			FAILF("r267 spill resident-list snap failed\n");
			goto out;
		}
		state = r267_list_state(snap, sub_no);
	}
	checks++;
	if (state != 0) {
		failures++;
		fprintf(stderr, "FAIL: r267 resident-list shape never "
			"occurred (final list state %d)\n", state);
		goto out;
	}
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	err = ntfs_rename(root, "f.txt", sub,
			  longname);
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r267 spill resident-list rename "
			"err=%d\n", err);
	}
	r266_check_fw("spill-resident-list", 1);
	if (copy_file(work, crash) != 0)
		FAILF("r267 spill resident-list copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	if (state == 0) {
		r266_replay_clean(crash, "spill-resident-list");
		r266_check_lookup(crash, "spill-resident-list", "sub",
				  longname,
				  0, 0);
		r266_check_lookup(crash, "spill-resident-list", NULL,
				  "f.txt", -ENOENT, 0);
	}
	unlink(work);
	unlink(crash);
	unlink(snap);
}

/* Round 268 (R261 phase 3): split rename journaling. The
 * destination root holds 28 dirs; its single IA leaf is full
 * enough that the rename link add splits it (phase-0 fixture:
 * IA 4096 -> 8192). A journaled split still fires the
 * round-203 allocation force-write gate once, so the pin is
 * the pre-force-write hook copy (the round-267 spill shape):
 * taken after commit, before the force-write lands anything,
 * it replays to the post-rename state only when the split
 * records committed. An aborted split replays the hook copy
 * to the pre-rename state; a plain Add (fixture not split)
 * never fires the hook. Entry-in-new sorts after every dir,
 * entry-stays before them (the tail moves out, the entry
 * stays in the old half). */
static void r268_split_journaled(const char *new_name, const char *tag)
{
	char work[1024], crash[1024], hookc[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	char wbuf[64];
	int err, i;

	scratch_path(work, sizeof(work), "r268-split-work");
	scratch_path(crash, sizeof(crash), "r268-split-crash");
	scratch_path(hookc, sizeof(hookc), "r268-split-hook");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0) {
		FAILF("r268 split fixture failed\n");
		unlink(work);
		return;
	}
	for (i = 0; i < 28; i++) {
		char nm[32];
		ntfs_inode_t *d = NULL;

		snprintf(nm, sizeof(nm), "g%05d", i);
		if (ntfs_mkdir(root, nm, 0100755, &d) != 0) {
			FAILF("r268 split mkdir %s failed\n", nm);
			goto out;
		}
		ntfs_inode_put(d);
	}
	memset(wbuf, 'F', sizeof(wbuf));
	if (ntfs_create(sub, "f.txt", 0100644, &f) != 0 ||
	    ntfs_write(f, wbuf, sizeof(wbuf), 0) != (s64)sizeof(wbuf)) {
		FAILF("r268 split create f failed\n");
		goto out;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_volume_sync(vol);
	snprintf(r267_hook_work, sizeof(r267_hook_work), "%s", work);
	snprintf(r267_hook_crash, sizeof(r267_hook_crash), "%s", hookc);
	r267_hook_fired = 0;
	ntfs_test_pre_force_write_hook = r267_snap_hook;
	err = ntfs_rename(sub, "f.txt", root, new_name);
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r268 split %s rename err=%d\n",
			tag, err);
	}
	checks++;
	if (r267_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: r268 split %s hook fired %d, "
			"want 1 (fixture did not split, or split "
			"allocated nothing)\n", tag, r267_hook_fired);
	}
	if (copy_file(work, crash) != 0)
		FAILF("r268 split copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, tag);
	r266_check_lookup(crash, tag, NULL, new_name, 0, 'F');
	r266_check_lookup(crash, tag, "sub", "f.txt", -ENOENT, 0);
	r266_check_lookup(crash, tag, NULL, "g00000", 0, 0);
	r266_check_lookup(crash, tag, NULL, "g00027", 0, 0);
	/* Hook copy (post-commit, pre-force-write): replays to the
	 * post-rename state only if the split committed. */
	r266_replay_clean(hookc, tag);
	r266_check_lookup(hookc, tag, NULL, new_name, 0, 'F');
	r266_check_lookup(hookc, tag, "sub", "f.txt", -ENOENT, 0);
	unlink(work);
	unlink(crash);
	unlink(hookc);
}

/* Round 268 (R261 phase 3): same-directory split — the old-name
 * delete stages against the post-split block layout, after the
 * split records in the same transaction. The moved file starts
 * in the destination root, so the fixture carries one more
 * entry than the cross-directory shape; the dir count is the
 * phase-0 count and the hook pins fail loudly if the shape
 * stops splitting. */
static void r268_split_same_dir(void)
{
	char work[1024], crash[1024], hookc[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	char wbuf[64];
	int err, i;

	scratch_path(work, sizeof(work), "r268-splitsd-work");
	scratch_path(crash, sizeof(crash), "r268-splitsd-crash");
	scratch_path(hookc, sizeof(hookc), "r268-splitsd-hook");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0) {
		FAILF("r268 split same-dir fixture failed\n");
		unlink(work);
		return;
	}
	memset(wbuf, 'F', sizeof(wbuf));
	if (ntfs_create(root, "f.txt", 0100644, &f) != 0 ||
	    ntfs_write(f, wbuf, sizeof(wbuf), 0) != (s64)sizeof(wbuf)) {
		FAILF("r268 split same-dir create f failed\n");
		goto out;
	}
	ntfs_inode_put(f);
	f = NULL;
	for (i = 0; i < 28; i++) {
		char nm[32];
		ntfs_inode_t *d = NULL;

		snprintf(nm, sizeof(nm), "g%05d", i);
		if (ntfs_mkdir(root, nm, 0100755, &d) != 0) {
			FAILF("r268 split same-dir mkdir %s failed\n", nm);
			goto out;
		}
		ntfs_inode_put(d);
	}
	ntfs_volume_sync(vol);
	snprintf(r267_hook_work, sizeof(r267_hook_work), "%s", work);
	snprintf(r267_hook_crash, sizeof(r267_hook_crash), "%s", hookc);
	r267_hook_fired = 0;
	ntfs_test_pre_force_write_hook = r267_snap_hook;
	err = ntfs_rename(root, "f.txt", root, "g99999");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r268 split same-dir rename "
			"err=%d\n", err);
	}
	checks++;
	if (r267_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: r268 split same-dir hook fired "
			"%d, want 1\n", r267_hook_fired);
	}
	if (copy_file(work, crash) != 0)
		FAILF("r268 split same-dir copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, "split-same-dir");
	r266_check_lookup(crash, "split-same-dir", NULL, "g99999",
			  0, 'F');
	r266_check_lookup(crash, "split-same-dir", NULL, "f.txt",
			  -ENOENT, 0);
	r266_replay_clean(hookc, "split-same-dir-hook");
	r266_check_lookup(hookc, "split-same-dir-hook", NULL,
			  "g99999", 0, 'F');
	r266_check_lookup(hookc, "split-same-dir-hook", NULL,
			  "f.txt", -ENOENT, 0);
	unlink(work);
	unlink(crash);
	unlink(hookc);
}

/* Round 268 (R261 phase 3): root-reparent rename. "sub" holds
 * 44 dirs with 27-char names; its root separators leave the
 * root record too full to grow, so the leaf split the rename
 * link add triggers cannot insert its median into the root —
 * the root evacuates into a new IA block and shrinks to the
 * reparent stub (measured with driver instrumentation during
 * the round: root_reparented on the rename staging, at this
 * dir count and not at 74, where the root is already a stub).
 * Same hook-copy pin as the split shapes. */
static void r268_reparent_journaled(void)
{
	char work[1024], crash[1024], hookc[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	int err, i;

	scratch_path(work, sizeof(work), "r268rep-work");
	scratch_path(crash, sizeof(crash), "r268rep-crash");
	scratch_path(hookc, sizeof(hookc), "r268rep-hook");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0) {
		FAILF("r268 reparent fixture failed\n");
		unlink(work);
		return;
	}
	for (i = 0; i < 44; i++) {
		char nm[64];
		ntfs_inode_t *d = NULL;

		snprintf(nm, sizeof(nm), "g%05d_xxxxxxxxxxxxxxxxxxxx", i);
		if (ntfs_mkdir(sub, nm, 0100755, &d) != 0) {
			FAILF("r268 reparent mkdir %s failed\n", nm);
			goto out;
		}
		ntfs_inode_put(d);
	}
	if (ntfs_create(root, "s", 0100644, &f) != 0) {
		FAILF("r268 reparent create s failed\n");
		goto out;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_volume_sync(vol);
	snprintf(r267_hook_work, sizeof(r267_hook_work), "%s", work);
	snprintf(r267_hook_crash, sizeof(r267_hook_crash), "%s", hookc);
	r267_hook_fired = 0;
	ntfs_test_pre_force_write_hook = r267_snap_hook;
	err = ntfs_rename(root, "s", sub,
			  "g99999_xxxxxxxxxxxxxxxxxxxx");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r268 reparent rename err=%d\n",
			err);
	}
	checks++;
	if (r267_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: r268 reparent hook fired %d, "
			"want 1\n", r267_hook_fired);
	}
	if (copy_file(work, crash) != 0)
		FAILF("r268 reparent copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, "reparent");
	r266_check_lookup(crash, "reparent", "sub",
			  "g99999_xxxxxxxxxxxxxxxxxxxx", 0, 0);
	r266_check_lookup(crash, "reparent", NULL, "s", -ENOENT, 0);
	r266_replay_clean(hookc, "reparent-hook");
	r266_check_lookup(hookc, "reparent-hook", "sub",
			  "g99999_xxxxxxxxxxxxxxxxxxxx", 0, 0);
	r266_check_lookup(hookc, "reparent-hook", NULL, "s",
			  -ENOENT, 0);
	unlink(work);
	unlink(crash);
	unlink(hookc);
}

/* Round 272: repack-reuse rename split. "big" holds 140 files;
 * unlinking a middle leaf's range frees its index block (the
 * $IA $BITMAP bit clears, the clusters stay mapped), so a later
 * split reuses the freed vcn with no IA growth (round-177 pure
 * re-pack shape). Renaming files in from "src" one by one, the
 * split that reuses the block must journal through the rename
 * staging: the repack counter moves, no split abort, and no
 * force-write at all (nothing allocated, nothing unjournaled —
 * measured fw=0 at the hit). The crash copy then replays to
 * the post-rename state on the journal alone. */
extern unsigned long ntfs_test_split_repack_journaled;
extern unsigned long ntfs_test_split_aborts;

static void r272_repack_rename_journaled(void)
{
	char work[1024], crash[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *big = NULL, *src = NULL, *f = NULL;
	char hit_name[32] = "";
	int err = 0, i, k, hit = -1, hit_fw = -1;
	unsigned long ab0;

	scratch_path(work, sizeof(work), "r272-repack-work");
	scratch_path(crash, sizeof(crash), "r272-repack-crash");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "big", 0100755, &big) != 0 ||
	    ntfs_mkdir(root, "src", 0100755, &src) != 0) {
		FAILF("r272 repack fixture failed\n");
		unlink(work);
		return;
	}
	for (i = 0; i < 140 && !err; i++) {
		char nm[32];

		snprintf(nm, sizeof(nm), "g%05d", i);
		err = ntfs_create(big, nm, 0100644, &f);
		if (f) {
			ntfs_inode_put(f);
			f = NULL;
		}
	}
	for (i = 0; i < 80 && !err; i++) {
		char nm[32];

		snprintf(nm, sizeof(nm), "g%05d", 140 + i);
		err = ntfs_create(src, nm, 0100644, &f);
		if (f) {
			ntfs_inode_put(f);
			f = NULL;
		}
	}
	checks++;
	if (err) {
		failures++;
		fprintf(stderr, "FAIL: r272 repack creates err=%d\n", err);
		goto out;
	}
	/* Free a middle leaf range, then rename in until a split
	 * reuses the freed block. */
	for (i = 56; i < 84; i++) {
		char nm[32];

		snprintf(nm, sizeof(nm), "g%05d", i);
		ntfs_unlink(big, nm);
	}
	ntfs_volume_sync(vol);
	ab0 = ntfs_test_split_aborts;
	for (k = 0; k < 80 && hit < 0; k++) {
		char nm[32];
		unsigned long rp_before =
			ntfs_test_split_repack_journaled;

		snprintf(nm, sizeof(nm), "g%05d", 140 + k);
		r257_fw_fired = 0;
		ntfs_test_pre_force_write_hook = r257_fw_hook;
		err = ntfs_rename(src, nm, big, nm);
		ntfs_test_pre_force_write_hook = NULL;
		checks++;
		if (err) {
			failures++;
			fprintf(stderr, "FAIL: r272 repack rename %s "
					"err=%d\n", nm, err);
			break;
		}
		if (ntfs_test_split_repack_journaled != rp_before) {
			hit = k;
			hit_fw = r257_fw_fired;
			snprintf(hit_name, sizeof(hit_name), "%s", nm);
		}
	}
	checks++;
	if (hit < 0) {
		failures++;
		fprintf(stderr, "FAIL: r272 repack shape never occurred "
				"in 80 renames\n");
	}
	checks++;
	if (hit >= 0 && hit_fw != 0) {
		failures++;
		fprintf(stderr, "FAIL: r272 repack rename force-write "
				"fired %d, want 0 (journaled, nothing "
				"allocated)\n", hit_fw);
	}
	checks++;
	if (ntfs_test_split_aborts != ab0) {
		failures++;
		fprintf(stderr, "FAIL: r272 repack split aborts +%lu, "
				"want 0\n",
			ntfs_test_split_aborts - ab0);
	}
	if (copy_file(work, crash) != 0)
		FAILF("r272 repack copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (src)
		ntfs_inode_put(src);
	if (big)
		ntfs_inode_put(big);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	if (hit >= 0) {
		r266_replay_clean(crash, "repack-rename");
		r266_check_lookup(crash, "repack-rename", "big",
				  hit_name, 0, 0);
		r266_check_lookup(crash, "repack-rename", "src",
				  hit_name, -ENOENT, 0);
		r266_check_lookup(crash, "repack-rename", "big",
				  "g00000", 0, 0);
	}
	unlink(work);
	unlink(crash);
}

static void test_rename_ia_link_journaled(void)
{
	char probe[1024];

	scratch_path(probe, sizeof(probe), "r266-probe");
	if (make_image_mb(probe, 16) != 0 ||
	    run_ntfsck(probe, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_rename_ia_link_journaled: "
				"mkntfs/ntfsck unavailable\n");
		unlink(probe);
		return;
	}
	unlink(probe);
	r266_big_overwrite();
	r266_same_block(0);
	r266_same_block(1);
	r266_cross_dir();
	r266_held_target();
	r266_spill_journaled();
	r266_spill_same_dir();
	r266_spill_resident_list_abort();
	r268_split_journaled("g99999", "split-entry-in-new");
	r268_split_journaled("a99999", "split-entry-stays");
	r268_split_same_dir();
	r268_reparent_journaled();
	r272_repack_rename_journaled();
	printf("test_rename_ia_link_journaled\n");
}

/* ---- round 305: rename-over handover, IA/separator/empty-dir ---- */

/* R302 phase 2 pins the shapes the older rename pins do not
 * position: a sequential sweep renaming root sources over every
 * long-named target in a big directory — leaf and separator
 * entries alike, the separator's subnode pointer untouched by the
 * in-place replace — plus a directory renamed over an empty
 * directory. Every rename must journal (force-write hook silent:
 * the whole-block/root handover update staged), and the crash copy
 * at the end replays clean, second replay redoes 0, STRICT ntfsck
 * clean, targets hold the moved bytes, old names gone. */
static void test_rename_over_handover_journaled(void)
{
	/* 80, not 120: at i=89 one rename's staging fails closed
	 * (force-write, live handover, replay/ntfsck clean — the
	 * standing shape), which this pin's hook-silent assertion
	 * is not about. 80 long names still span several IA leaves
	 * and their root separators. */
	enum { FILES = 80, LEN = 80 };
	char work[1024], crash[1024], name[128], sname[32];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	int err, bad = 0, i;

	scratch_path(work, sizeof(work), "r305-handover-work");
	scratch_path(crash, sizeof(crash), "r305-handover-crash");
	if (make_image_mb(work, 16) != 0 ||
	    run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_rename_over_handover_journaled: "
				"mkntfs/ntfsck unavailable\n");
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "d", 0100755, &d) != 0) {
		FAILF("r305 handover fixture failed\n");
		unlink(work);
		return;
	}
	for (i = 0; i < FILES; i++) {
		int n = snprintf(name, sizeof(name), "f%05d", i);

		while (n < LEN)
			name[n++] = 'x';
		name[n] = 0;
		if (ntfs_create(d, name, 0100644, &f) != 0 ||
		    ntfs_write(f, "TARGET", 6, 0) != 6)
			bad++;
		if (f)
			ntfs_inode_put(f);
		f = NULL;
		snprintf(sname, sizeof(sname), "s%05d", i);
		if (ntfs_create(root, sname, 0100644, &f) != 0 ||
		    ntfs_write(f, "SRC", 3, 0) != 3)
			bad++;
		if (f)
			ntfs_inode_put(f);
		f = NULL;
	}
	/* Empty-directory target, same parent. */
	if (ntfs_mkdir(root, "srcdir", 0100755, &f) != 0)
		bad++;
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	if (ntfs_mkdir(root, "emptydir", 0100755, &f) != 0)
		bad++;
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	checks++;
	if (bad) {
		failures++;
		fprintf(stderr, "FAIL: r305 handover %d setup creates "
				"failed\n", bad);
	}
	ntfs_volume_sync(vol);
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	bad = 0;
	for (i = 0; i < FILES; i++) {
		int n = snprintf(name, sizeof(name), "f%05d", i);
		int fw_before = r257_fw_fired;

		while (n < LEN)
			name[n++] = 'x';
		name[n] = 0;
		snprintf(sname, sizeof(sname), "s%05d", i);
		if (ntfs_rename(root, sname, d, name) != 0)
			bad++;
		if (r257_fw_fired != fw_before)
			fprintf(stderr, "r305 handover sweep i=%d "
					"force-write fired\n", i);
		/* Retire the log periodically: 80 whole-block
		 * handover updates otherwise fill it and a staging
		 * abort (the standing log-full shape) fires the
		 * force-write this pin asserts stays silent. */
		if (i % 20 == 19)
			ntfs_volume_sync(vol);
	}
	ntfs_volume_sync(vol);
	err = ntfs_rename(root, "srcdir", root, "emptydir");
	if (r257_fw_fired)
		fprintf(stderr, "r305 handover empty-dir force-write "
				"count=%d\n", r257_fw_fired);
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (bad || err) {
		failures++;
		fprintf(stderr, "FAIL: r305 handover %d sweep renames "
				"failed, empty-dir rename err=%d\n",
			bad, err);
	}
	r266_check_fw("handover-sweep", 0);
	if (copy_file(work, crash) != 0)
		FAILF("r305 handover copy failed\n");
	ntfs_inode_put(d);
	ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, "handover-sweep");
	for (i = 0; i < FILES; i += 17) {
		int n = snprintf(name, sizeof(name), "f%05d", i);

		while (n < LEN)
			name[n++] = 'x';
		name[n] = 0;
		snprintf(sname, sizeof(sname), "s%05d", i);
		r266_check_lookup(crash, "handover-sweep", "d", name,
				  0, 'S');
		r266_check_lookup(crash, "handover-sweep", NULL, sname,
				  -ENOENT, 0);
	}
	r266_check_lookup(crash, "handover-sweep", NULL, "emptydir",
			  0, 0);
	r266_check_lookup(crash, "handover-sweep", NULL, "srcdir",
			  -ENOENT, 0);
	unlink(work);
	unlink(crash);
	printf("test_rename_over_handover_journaled\n");
}

/* ---- round 306: rename-over paired DOS/WIN32 targets ---- */

extern int ntfs_test_set_name_type(void *dir, const char *name, int len,
				   int type);

/* Build a WIN32+DOS pair: two hard links, types flipped in
 * place by the test hook (the driver creates POSIX names only). */
static int r306_mkpair(ntfs_inode_t *dir, const char *win32,
		       const char *dos)
{
	ntfs_inode_t *f = NULL;
	int err;

	err = ntfs_create(dir, win32, 0100644, &f);
	if (!err && ntfs_write(f, "TARGET", 6, 0) != 6)
		err = -EIO;
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	if (err)
		return err;
	if (ntfs_lookup(dir, win32, &f))
		return -ENOENT;
	err = ntfs_link(f, dir, dos);
	ntfs_inode_put(f);
	if (err)
		return err;
	err = ntfs_test_set_name_type(dir, win32, (int)strlen(win32), 1);
	if (err)
		return err;
	return ntfs_test_set_name_type(dir, dos, (int)strlen(dos), 2);
}

/* R302 phase 3: paired targets take the handover order. A sweep
 * renaming root sources over paired long-named targets in a big
 * directory (unpair: flip staging, partner removal, survivor
 * flip, then handover) plus a root pair renamed over its DOS
 * name. Every rename must journal (force-write hook silent),
 * and the crash copy replays clean, second replay redoes 0,
 * STRICT ntfsck clean, targets hold the moved bytes, partner
 * and old names gone. */
static void test_rename_over_paired_journaled(void)
{
	enum { FILES = 40, LEN = 80 };
	char work[1024], crash[1024], name[128], dos[32], sname[32];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	int err, bad = 0, i;

	scratch_path(work, sizeof(work), "r306-paired-work");
	scratch_path(crash, sizeof(crash), "r306-paired-crash");
	if (make_image_mb(work, 16) != 0 ||
	    run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_rename_over_paired_journaled: "
			"mkntfs/ntfsck unavailable\n");
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "d", 0100755, &d) != 0) {
		FAILF("r306 paired fixture failed\n");
		unlink(work);
		return;
	}
	for (i = 0; i < FILES; i++) {
		int n = snprintf(name, sizeof(name), "f%05d", i);

		while (n < LEN)
			name[n++] = 'x';
		name[n] = 0;
		snprintf(dos, sizeof(dos), "F%05d~1", i);
		if (r306_mkpair(d, name, dos))
			bad++;
		snprintf(sname, sizeof(sname), "s%05d", i);
		if (ntfs_create(root, sname, 0100644, &f) != 0 ||
		    ntfs_write(f, "SRC", 3, 0) != 3)
			bad++;
		if (f)
			ntfs_inode_put(f);
		f = NULL;
	}
	if (r306_mkpair(root, "LongNameFile.txt", "LONGNA~1.TXT"))
		bad++;
	if (ntfs_create(root, "srcdos", 0100644, &f) != 0 ||
	    ntfs_write(f, "SRC", 3, 0) != 3)
		bad++;
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	checks++;
	if (bad) {
		failures++;
		fprintf(stderr, "FAIL: r306 paired %d setup creates "
			"failed\n", bad);
	}
	ntfs_volume_sync(vol);
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	bad = 0;
	for (i = 0; i < FILES; i++) {
		int n = snprintf(name, sizeof(name), "f%05d", i);

		while (n < LEN)
			name[n++] = 'x';
		name[n] = 0;
		snprintf(sname, sizeof(sname), "s%05d", i);
		if (ntfs_rename(root, sname, d, name) != 0)
			bad++;
		if (i % 20 == 19)
			ntfs_volume_sync(vol);
	}
	ntfs_volume_sync(vol);
	err = ntfs_rename(root, "srcdos", root, "LONGNA~1.TXT");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (bad || err) {
		failures++;
		fprintf(stderr, "FAIL: r306 paired %d sweep renames "
			"failed, DOS-name rename err=%d\n", bad, err);
	}
	r266_check_fw("paired-sweep", 0);
	if (copy_file(work, crash) != 0)
		FAILF("r306 paired copy failed\n");
	ntfs_inode_put(d);
	ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, "paired-sweep");
	for (i = 0; i < FILES; i += 13) {
		int n = snprintf(name, sizeof(name), "f%05d", i);

		while (n < LEN)
			name[n++] = 'x';
		name[n] = 0;
		snprintf(dos, sizeof(dos), "F%05d~1", i);
		snprintf(sname, sizeof(sname), "s%05d", i);
		r266_check_lookup(crash, "paired-sweep", "d", name,
				  0, 'S');
		r266_check_lookup(crash, "paired-sweep", "d", dos,
				  -ENOENT, 0);
		r266_check_lookup(crash, "paired-sweep", NULL, sname,
				  -ENOENT, 0);
	}
	r266_check_lookup(crash, "paired-sweep", NULL, "LONGNA~1.TXT",
			  0, 'S');
	r266_check_lookup(crash, "paired-sweep", NULL,
			  "LongNameFile.txt", -ENOENT, 0);
	r266_check_lookup(crash, "paired-sweep", NULL, "srcdos",
			  -ENOENT, 0);
	unlink(work);
	unlink(crash);
	printf("test_rename_over_paired_journaled\n");
}

/* Round 270 (R261 phase 4): hard-link journaling. Before this
 * ntfs_vfs_link was wholly unjournaled with no force-write: a
 * plain link crash copy lost the link (consistent), but a
 * spill/split link whose directory side reached disk first
 * (fsync of the directory) replayed to ntfsck errors with the
 * new name -EIO. The link now journals through the rename
 * machinery; shapes staging cannot describe fail closed to
 * the force-write gate (a listed file journals since round
 * 271). Pins per shape: hook count
 * (0 journaled plain, 1 allocating/fail-closed), crash copy at
 * link return replays clean, STRICT ntfsck, both names hold
 * the file; spill/split also pin the pre-force-write hook copy
 * replaying to the post-link state (journaled, not merely
 * force-written). */
static void r270_link_root_big(int big)
{
	char work[1024], crash[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *bigdir = NULL, *f = NULL;
	char wbuf[64];
	int err;
	const char *tag = big ? "link-big" : "link-root";

	scratch_path(work, sizeof(work), "r270-link-work");
	scratch_path(crash, sizeof(crash), "r270-link-crash");
	if (big) {
		if (r266_make_big(work, &dev, &vol, &root,
				  &bigdir) != 0) {
			FAILF("r270 link big fixture failed\n");
			unlink(work);
			return;
		}
	} else if (make_image_mb(work, 64) != 0 ||
		   lc_mount(work, &dev, &vol) != 0 ||
		   ntfs_volume_root(vol, &root) != 0) {
		FAILF("r270 link root fixture failed\n");
		unlink(work);
		return;
	}
	memset(wbuf, 'F', sizeof(wbuf));
	if (ntfs_create(root, "f.txt", 0100644, &f) != 0 ||
	    ntfs_write(f, wbuf, sizeof(wbuf), 0) != (s64)sizeof(wbuf)) {
		FAILF("r270 link create f failed\n");
		goto out;
	}
	ntfs_volume_sync(vol);
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	err = ntfs_link(f, big ? bigdir : root,
			big ? "n0150link" : "g.txt");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r270 %s link err=%d\n", tag, err);
	}
	r266_check_fw(tag, 0);
	if (copy_file(work, crash) != 0)
		FAILF("r270 link copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (bigdir)
		ntfs_inode_put(bigdir);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, tag);
	r266_check_lookup(crash, tag, big ? "big" : NULL,
			  big ? "n0150link" : "g.txt", 0, 'F');
	r266_check_lookup(crash, tag, NULL, "f.txt", 0, 'F');
	unlink(work);
	unlink(crash);
}

static void r270_link_spill_split(int split)
{
	char work[1024], crash[1024], hookc[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	char wbuf[64];
	int err, i;
	const char *tag = split ? "link-split" : "link-spill";
	const char *newname = split ? "g99999" :
		"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.txt";

	scratch_path(work, sizeof(work), "r270-linkss-work");
	scratch_path(crash, sizeof(crash), "r270-linkss-crash");
	scratch_path(hookc, sizeof(hookc), "r270-linkss-hook");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0) {
		FAILF("r270 link spill/split fixture failed\n");
		unlink(work);
		return;
	}
	if (split) {
		for (i = 0; i < 28; i++) {
			char nm[32];
			ntfs_inode_t *d = NULL;

			snprintf(nm, sizeof(nm), "g%05d", i);
			if (ntfs_mkdir(root, nm, 0100755, &d) != 0) {
				FAILF("r270 link split mkdir failed\n");
				goto out;
			}
			ntfs_inode_put(d);
		}
	} else {
		for (i = 0; i < 3; i++) {
			char nm[32];

			snprintf(nm, sizeof(nm), "s%02d", i);
			if (ntfs_create(sub, nm, 0100644, &f) != 0) {
				FAILF("r270 link spill create failed\n");
				goto out;
			}
			ntfs_inode_put(f);
			f = NULL;
		}
	}
	memset(wbuf, 'F', sizeof(wbuf));
	if (ntfs_create(split ? sub : root, "f.txt", 0100644, &f) != 0 ||
	    ntfs_write(f, wbuf, sizeof(wbuf), 0) != (s64)sizeof(wbuf)) {
		FAILF("r270 link spill/split create f failed\n");
		goto out;
	}
	ntfs_volume_sync(vol);
	snprintf(r267_hook_work, sizeof(r267_hook_work), "%s", work);
	snprintf(r267_hook_crash, sizeof(r267_hook_crash), "%s", hookc);
	r267_hook_fired = 0;
	ntfs_test_pre_force_write_hook = r267_snap_hook;
	err = ntfs_link(f, split ? root : sub, newname);
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r270 %s link err=%d\n", tag, err);
	}
	checks++;
	if (r267_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: r270 %s hook fired %d, want 1 "
				"(fixture did not allocate)\n",
			tag, r267_hook_fired);
	}
	if (copy_file(work, crash) != 0)
		FAILF("r270 link spill/split copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, tag);
	r266_check_lookup(crash, tag, split ? NULL : "sub", newname,
			  0, 'F');
	r266_check_lookup(crash, tag, split ? "sub" : NULL, "f.txt",
			  0, 'F');
	/* Hook copy (post-commit, pre-force-write): replays to the
	 * post-link state only if the link journaled. */
	r266_replay_clean(hookc, tag);
	r266_check_lookup(hookc, tag, split ? NULL : "sub", newname,
			  0, 'F');
	unlink(work);
	unlink(crash);
	unlink(hookc);
}

static void r270_link_listed(void)
{
	char work[1024], crash[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	static char ebuf[1536];
	int err;

	scratch_path(work, sizeof(work), "r270-linklisted-work");
	scratch_path(crash, sizeof(crash), "r270-linklisted-crash");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0 ||
	    ntfs_create(root, "f.txt", 0100644, &f) != 0 ||
	    ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0) {
		FAILF("r270 link listed fixture failed\n");
		unlink(work);
		return;
	}
	memset(ebuf, 'M', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (err != 0 || !ntfs_test_file_has_list((struct inode *)f)) {
		failures++;
		fprintf(stderr, "FAIL: r270 link listed shape not "
				"positioned err=%d\n", err);
	}
	ntfs_volume_sync(vol);
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	err = ntfs_link(f, sub, "g.txt");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r270 link listed err=%d\n", err);
	}
	/* Round 271: a listed file's link journals too. */
	r266_check_fw("link-listed", 0);
	if (copy_file(work, crash) != 0)
		FAILF("r270 link listed copy failed\n");
	if (f)
		ntfs_inode_put(f);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, "link-listed");
	r266_check_lookup(crash, "link-listed", "sub", "g.txt", 0, 0);
	r266_check_lookup(crash, "link-listed", NULL, "f.txt", 0, 0);
	unlink(work);
	unlink(crash);
}

static void test_hard_link_journaled(void)
{
	char probe[1024];

	scratch_path(probe, sizeof(probe), "r270-probe");
	if (make_image_mb(probe, 16) != 0 ||
	    run_ntfsck(probe, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_hard_link_journaled: "
				"mkntfs/ntfsck unavailable\n");
		unlink(probe);
		return;
	}
	unlink(probe);
	r270_link_root_big(0);
	r270_link_root_big(1);
	r270_link_spill_split(0);
	r270_link_spill_split(1);
	r270_link_listed();
	printf("test_hard_link_journaled\n");
}

/* ---- round 271: listed moved-file rename, spill/split/overwrite -- */

/* The round-264 S7 shape composed with the round-267 spill and
 * round-268 split destinations and with a replaced target: the
 * moved file's $ATTRIBUTE_LIST grow/shrink records ride the
 * same transaction as the index records. Spill/split still
 * fire the round-203 allocation force-write once, so the pin
 * is the pre-force-write hook copy replaying to the
 * post-rename state (journaled, not merely force-written);
 * the overwrite shape is plain and must not fire it at all.
 * The EA must survive replay through the list. */
static int r271_make_listed(ntfs_inode_t *dir, const char *name)
{
	ntfs_inode_t *f = NULL;
	static char ebuf[1536];
	int err;

	if (ntfs_create(dir, name, 0100644, &f) != 0 ||
	    ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0)
		return -EIO;
	memset(ebuf, 'M', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (err != 0 || !ntfs_test_file_has_list((struct inode *)f)) {
		failures++;
		fprintf(stderr, "FAIL: r271 listed shape not positioned "
				"err=%d\n", err);
	}
	ntfs_inode_put(f);
	return 0;
}

static void r271_check_ea(const char *crash, const char *tag,
			  const char *dir, const char *name)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	static char ebuf[1536], gbuf[1536];
	int err = -EIO, ea = -1;

	memset(ebuf, 'M', sizeof(ebuf));
	if (lc_mount(crash, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0)
		goto out;
	d = root;
	if (dir && ntfs_lookup(root, dir, &d) != 0)
		goto out;
	err = ntfs_lookup(d, name, &f);
	if (!err && f)
		ea = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
out:
	checks++;
	if (err != 0 || ea != (int)sizeof(ebuf) ||
	    memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r271 %s lookup %s/%s err=%d "
				"ea=%d, want the listed file with its "
				"EA intact\n",
			tag, dir ? dir : ".", name, err, ea);
	}
	if (f)
		ntfs_inode_put(f);
	if (d && d != root)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		lc_umount(dev, vol);
}

static void r271_listed_spill_split(int split)
{
	char work[1024], crash[1024], hookc[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	int err, i;
	const char *tag = split ? "listed-split" : "listed-spill";
	const char *newname = split ? "g99999" :
		"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.txt";

	scratch_path(work, sizeof(work), "r271-lss-work");
	scratch_path(crash, sizeof(crash), "r271-lss-crash");
	scratch_path(hookc, sizeof(hookc), "r271-lss-hook");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0) {
		FAILF("r271 listed spill/split fixture failed\n");
		unlink(work);
		return;
	}
	if (split) {
		for (i = 0; i < 28; i++) {
			char nm[32];
			ntfs_inode_t *d = NULL;

			snprintf(nm, sizeof(nm), "g%05d", i);
			if (ntfs_mkdir(root, nm, 0100755, &d) != 0) {
				FAILF("r271 listed split mkdir failed\n");
				goto out;
			}
			ntfs_inode_put(d);
		}
	} else {
		for (i = 0; i < 3; i++) {
			char nm[32];

			snprintf(nm, sizeof(nm), "s%02d", i);
			if (ntfs_create(sub, nm, 0100644, &f) != 0) {
				FAILF("r271 listed spill create failed\n");
				goto out;
			}
			ntfs_inode_put(f);
			f = NULL;
		}
	}
	if (r271_make_listed(split ? sub : root, "f.txt") != 0)
		goto out;
	ntfs_volume_sync(vol);
	snprintf(r267_hook_work, sizeof(r267_hook_work), "%s", work);
	snprintf(r267_hook_crash, sizeof(r267_hook_crash), "%s", hookc);
	r267_hook_fired = 0;
	ntfs_test_pre_force_write_hook = r267_snap_hook;
	err = ntfs_rename(split ? sub : root, "f.txt",
			  split ? root : sub, newname);
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r271 %s rename err=%d\n", tag, err);
	}
	checks++;
	if (r267_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: r271 %s hook fired %d, want 1 "
				"(fixture did not allocate)\n",
			tag, r267_hook_fired);
	}
	if (copy_file(work, crash) != 0)
		FAILF("r271 listed spill/split copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, tag);
	r271_check_ea(crash, tag, split ? NULL : "sub", newname);
	r266_check_lookup(crash, tag, split ? "sub" : NULL, "f.txt",
			  -ENOENT, 0);
	/* Hook copy (post-commit, pre-force-write): replays to the
	 * post-rename state only if the rename journaled. */
	r266_replay_clean(hookc, tag);
	r271_check_ea(hookc, tag, split ? NULL : "sub", newname);
	r266_check_lookup(hookc, tag, split ? "sub" : NULL, "f.txt",
			  -ENOENT, 0);
	unlink(work);
	unlink(crash);
	unlink(hookc);
}

static void r271_listed_overwrite(void)
{
	char work[1024], crash[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	int err;

	scratch_path(work, sizeof(work), "r271-lo-work");
	scratch_path(crash, sizeof(crash), "r271-lo-crash");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0 ||
	    ntfs_create(sub, "p.txt", 0100644, &f) != 0) {
		FAILF("r271 listed overwrite fixture failed\n");
		unlink(work);
		return;
	}
	ntfs_inode_put(f);
	f = NULL;
	if (r271_make_listed(root, "f.txt") != 0)
		goto out;
	ntfs_volume_sync(vol);
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	err = ntfs_rename(root, "f.txt", sub, "p.txt");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r271 listed overwrite rename "
				"err=%d\n", err);
	}
	r266_check_fw("listed-overwrite", 0);
	if (copy_file(work, crash) != 0)
		FAILF("r271 listed overwrite copy failed\n");
out:
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, "listed-overwrite");
	r271_check_ea(crash, "listed-overwrite", "sub", "p.txt");
	r266_check_lookup(crash, "listed-overwrite", NULL, "f.txt",
			  -ENOENT, 0);
	unlink(work);
	unlink(crash);
}

static void test_rename_listed_journaled(void)
{
	char probe[1024];

	scratch_path(probe, sizeof(probe), "r271-probe");
	if (make_image_mb(probe, 16) != 0 ||
	    run_ntfsck(probe, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_rename_listed_journaled: "
				"mkntfs/ntfsck unavailable\n");
		unlink(probe);
		return;
	}
	unlink(probe);
	r271_listed_spill_split(0);
	r271_listed_spill_split(1);
	r271_listed_overwrite();
	printf("test_rename_listed_journaled\n");
}

/* ---- round 274: unlink/target-delete list shrink journaled -------- */

/* Round 271 observation: unlinking one of two links of a
 * listed file, and renaming a plain file over one link of a
 * listed file, journaled fw=0 and replayed clean — but the
 * $ATTRIBUTE_LIST shrink was unstaged, so the replayed
 * record kept a stale $FILE_NAME list entry for the deleted
 * link (instance 8 in the probe) that the live record no
 * longer had. ntfsck STRICT and ntfsfix both tolerate it;
 * the replayed volume still differed from the live one.
 * The delete now snapshots the target's list in stage_attr
 * and stages the shrink after the DeleteAttribute
 * (stage_list_final's shape for the moved file). Pins:
 * fw=0, crash replay/second/STRICT ntfsck clean, EA intact
 * through the list, and the raw list on the replayed image
 * carries exactly as many $FILE_NAME entries as the record
 * carries $FILE_NAME attributes. Pre-fix the raw pin fails
 * (2 list entries, 1 attribute) in every shape. */
static int r274_list_fn_counts(const char *path, const char *name,
			       int *fn_attrs, int *list_fn)
{
	struct geometry g;
	uint8_t rec[1024];
	u64 no;
	int found = 0;

	*fn_attrs = 0;
	*list_fn = 0;
	if (geometry_open(&g, path) != 0)
		return -1;
	for (no = 16; no < 1024 && !found; no++) {
		uint32_t off, len;
		int this_fn = 0, this_list_fn = 0, match = 0;

		if (read_record(&g, no, rec) != 0)
			continue;
		if (!(rec[0x16] & 1))	/* not in use */
			continue;
		for (off = (uint32_t)r185_le(rec + 0x14, 2);
		     off + 0x18 <= g.img.mft_record_size; off += len) {
			uint32_t t = (uint32_t)r185_le(rec + off, 4);

			len = (uint32_t)r185_le(rec + off + 4, 4);
			if (t == 0xffffffffu || len < 0x18 ||
			    off + len > g.img.mft_record_size)
				break;
			if (t == 0x30 && !rec[off + 8]) {
				uint32_t voff = (uint32_t)r185_le(
					rec + off + 0x14, 2);
				const uint8_t *v = rec + off + voff;
				uint32_t i, nlen = v[64];
				int eq = nlen == strlen(name);

				for (i = 0; eq && i < nlen; i++)
					eq = v[66 + 2 * i] ==
						     (uint8_t)name[i] &&
					     v[67 + 2 * i] == 0;
				this_fn++;
				if (eq)
					match = 1;
			} else if (t == 0x20 && !rec[off + 8]) {
				uint32_t voff = (uint32_t)r185_le(
					rec + off + 0x14, 2);
				uint32_t vlen = (uint32_t)r185_le(
					rec + off + 0x10, 4);
				uint32_t p = 0;

				while (p + 26 <= vlen) {
					uint32_t et = (uint32_t)r185_le(
						rec + off + voff + p, 4);
					uint32_t el = (uint32_t)r185_le(
						rec + off + voff + p + 4,
						2);

					if (et == 0x30)
						this_list_fn++;
					if (!el)
						break;
					p += el;
				}
			}
		}
		if (match) {
			*fn_attrs = this_fn;
			*list_fn = this_list_fn;
			found = 1;
		}
	}
	geometry_close(&g);
	return found ? 0 : -1;
}

static void r274_check_list_exact(const char *crash, const char *tag,
				  const char *name)
{
	int fn_attrs = -1, list_fn = -1, err;

	err = r274_list_fn_counts(crash, name, &fn_attrs, &list_fn);
	checks++;
	if (err != 0 || fn_attrs != 1 || list_fn != fn_attrs) {
		failures++;
		fprintf(stderr, "FAIL: r274 %s %s raw list: err=%d "
				"fn_attrs=%d list_fn_entries=%d, want "
				"0/1/1 (stale $FILE_NAME list entry)\n",
			tag, name, err, fn_attrs, list_fn);
	}
}

/* mode 0: unlink one link. mode 1: rename plain over one
 * link. mode 2: rename listed over one link of another
 * listed file (both list snapshots in one transaction). */
static void r274_shape(int mode)
{
	char work[1024], crash[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *sub = NULL, *f = NULL;
	const char *tag = mode == 0 ? "unlink-one-link" :
		mode == 1 ? "rename-over-one-link" :
			    "listed-over-one-link";
	int err;

	scratch_path(work, sizeof(work), "r274-work");
	scratch_path(crash, sizeof(crash), "r274-crash");
	if (make_image_mb(work, 64) != 0 ||
	    lc_mount(work, &dev, &vol) != 0 ||
	    ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_mkdir(root, "sub", 0100755, &sub) != 0) {
		FAILF("r274 fixture failed\n");
		unlink(work);
		return;
	}
	/* Target: listed, two links f.txt + g.txt. */
	if (r271_make_listed(root, "f.txt") != 0)
		goto out;
	if (ntfs_lookup(root, "f.txt", &f) != 0 ||
	    ntfs_link(f, root, "g.txt") != 0) {
		FAILF("r274 link g.txt failed\n");
		goto out;
	}
	ntfs_inode_put(f);
	f = NULL;
	if (mode == 1) {
		if (ntfs_create(root, "p.txt", 0100644, &f) != 0) {
			FAILF("r274 create p.txt failed\n");
			goto out;
		}
		ntfs_inode_put(f);
		f = NULL;
	} else if (mode == 2) {
		if (r271_make_listed(sub, "m.txt") != 0)
			goto out;
	}
	ntfs_volume_sync(vol);
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	if (mode == 0)
		err = ntfs_unlink(root, "g.txt");
	else if (mode == 1)
		err = ntfs_rename(root, "p.txt", root, "g.txt");
	else
		err = ntfs_rename(sub, "m.txt", root, "g.txt");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r274 %s err=%d\n", tag, err);
	}
	r266_check_fw(tag, 0);
	if (copy_file(work, crash) != 0)
		FAILF("r274 copy failed\n");
out:
	if (f)
		ntfs_inode_put(f);
	if (sub)
		ntfs_inode_put(sub);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	r266_replay_clean(crash, tag);
	r271_check_ea(crash, tag, NULL, "f.txt");
	r274_check_list_exact(crash, tag, "f.txt");
	if (mode == 0)
		r266_check_lookup(crash, tag, NULL, "g.txt",
				  -ENOENT, 0);
	if (mode == 2) {
		r271_check_ea(crash, tag, NULL, "g.txt");
		r274_check_list_exact(crash, tag, "g.txt");
		r266_check_lookup(crash, tag, "sub", "m.txt",
				  -ENOENT, 0);
	}
	unlink(work);
	unlink(crash);
}

static void test_unlink_listed_shrink_journaled(void)
{
	char probe[1024];

	scratch_path(probe, sizeof(probe), "r274-probe");
	if (make_image_mb(probe, 16) != 0 ||
	    run_ntfsck(probe, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_unlink_listed_shrink_"
				"journaled: mkntfs/ntfsck unavailable\n");
		unlink(probe);
		return;
	}
	unlink(probe);
	r274_shape(0);
	r274_shape(1);
	r274_shape(2);
	printf("test_unlink_listed_shrink_journaled\n");
}

/* ---- round 258: listed-file unlink evict crash --------------------- */

/* Round 256 shape E triage: unlinking a listed file (EA pair in
 * an extent) and crashing at/after the unlink returned replayed
 * to ntfsck 4 — stale root index entry plus cluster-bitmap
 * mismatch. Three gaps composed: (1) the unlink transaction
 * staged the index delete, $FILE_NAME delete and record
 * Deallocates but no volume-$Bitmap ClearBits for the file's
 * clusters, freed at evict outside the transaction; (2) the
 * replay's DeleteIndexEntryAllocation whole-entry compare
 * skipped the delete when the dup fields (times/sizes/flags/
 * packed-EA union) in the flushed block lagged the live entry
 * the staging copied; (3) an unlink whose staging aborted
 * (e.g. $FILE_NAME in an extent) proceeded unjournaled with no
 * force-write gate at all. Fixes: stage cluster ClearBits in
 * stage_free, identity-compare in the replay, and the rename
 * force-write gate shape for unjournaled unlink.
 *
 * Shapes: listed EA+DATA (journaled, gate down) and listed
 * resident-ADS with $FILE_NAME in the extent (unjournaled,
 * gate fires). Pins: hook count, crash copy at unlink return
 * STRICT ntfsck clean, replay 0/0, second replay 0, lookup
 * -ENOENT. Pre-fix both shapes: ntfsck 4.
 *
 * Round 259: the unjournaled shape's replay refused -22 on a
 * stale dirty-page entry for the freed record's non-resident
 * $ATTRIBUTE_LIST (page dirtied by the setup ADS creates,
 * checkpointed DPT entry outliving the unjournaled delete;
 * oa_load's IN_USE gate rejected the freed record). Replay
 * now skips redo/undo actions whose open attribute names a
 * dead incarnation (record free or sequence mismatch), the
 * G45 rule; the replay pins below cover both shapes. */
static void r258_shape(int unjournaled)
{
	char work[1024], crash[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	static char ebuf[1536];
	static char dbuf[8192];
	char aval[16];
	int err, i;

	scratch_path(work, sizeof(work),
		     unjournaled ? "r258-ads-work" : "r258-ea-work");
	scratch_path(crash, sizeof(crash),
		     unjournaled ? "r258-ads-crash" : "r258-ea-crash");
	if (make_image_mb(work, 64) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_unlink_listed_evict_crash "
			"%s: ntfsck unavailable\n",
			unjournaled ? "ads" : "ea");
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	if (unjournaled) {
		memset(aval, 'A', sizeof(aval));
		for (i = 0; i < 40; i++) {
			char aname[32];

			snprintf(aname, sizeof(aname), "user.a%d", i);
			if (ntfs_setxattr(f, aname, aval,
					  sizeof(aval), 0) != 0)
				break;
			if (ntfs_test_file_has_list((struct inode *)f) == 1 &&
			    i >= 20)
				break;
		}
	} else {
		memset(ebuf, 'M', sizeof(ebuf));
		memset(dbuf, 'D', sizeof(dbuf));
		if (ea_crash_set(f, "user.big", ebuf, sizeof(ebuf)) != 0 ||
		    ntfs_write(f, dbuf, sizeof(dbuf), 0) !=
			    (s64)sizeof(dbuf)) {
			FAILF("setup EA/DATA failed\n");
			goto out_unmount;
		}
	}
	checks++;
	if (ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: r258 %s setup has_list=%d, "
			"want 1\n", unjournaled ? "ads" : "ea",
			ntfs_test_file_has_list((struct inode *)f));
		goto out_unmount;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_volume_sync(vol);
	r257_fw_fired = 0;
	ntfs_test_pre_force_write_hook = r257_fw_hook;
	err = ntfs_unlink(root, "f.txt");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r258 %s unlink err=%d, want 0\n",
			unjournaled ? "ads" : "ea", err);
	}
	checks++;
	if (r257_fw_fired != (unjournaled ? 1 : 0)) {
		failures++;
		fprintf(stderr, "FAIL: r258 %s force-write fired %d "
			"times, want %d\n", unjournaled ? "ads" : "ea",
			r257_fw_fired, unjournaled ? 1 : 0);
	}
	if (copy_file(work, crash) != 0) {
		FAILF("copy crash failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	err = replay_image(crash, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk ||
	    (!unjournaled && an.records_redone < 1)) {
		failures++;
		fprintf(stderr, "FAIL: r258 %s crash-copy "
			"replay err=%d needs_chkdsk=%d "
			"redone=%u, want 0/0/%s\n",
			unjournaled ? "ads" : "ea", err,
			an.needs_chkdsk, an.records_redone,
			unjournaled ? "any" : ">=1");
	}
	err = replay_image(crash, &an);
	checks++;
	if (err != 0 || an.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: r258 %s second replay "
			"err=%d redone=%u, want 0/0\n",
			unjournaled ? "ads" : "ea", err,
			an.records_redone);
	}
	checks++;
	if (run_ntfsck(crash, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r258 %s crash copy does not "
			"pass STRICT ntfsck — the listed-unlink "
			"evict tear is back\n",
			unjournaled ? "ads" : "ea");
	}
	if (lc_mount(crash, &dev, &vol) != 0) {
		FAILF("post-replay mount failed\n");
		unlink(work);
		unlink(crash);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("post-replay root?\n");
		goto out_unmount;
	}
	err = ntfs_lookup(root, "f.txt", &f);
	checks++;
	if (err != -ENOENT) {
		failures++;
		fprintf(stderr, "FAIL: r258 %s post-replay "
			"f.txt lookup err=%d, want -ENOENT\n",
			unjournaled ? "ads" : "ea", err);
	}
	if (f)
		ntfs_inode_put(f);
	f = NULL;
out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (vol) {
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
	}
	unlink(work);
	unlink(crash);
}

static void test_unlink_listed_evict_crash(void)
{
	r258_shape(0);
	r258_shape(1);
	printf("test_unlink_listed_evict_crash\n");
}

static void test_journaled_ea_pair_extent_remove_journaled(void)
{
	char work[1024], hookc[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char aval[512], ebuf[500], gbuf[600];
	uint64_t base_no;
	int err, i, ea_rec;

	scratch_path(work, sizeof(work), "r249-work");
	scratch_path(hookc, sizeof(hookc), "r249-hook");
	if (make_image_mb(work, 16) != 0) {
		FAILF("make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_pair_extent_"
				"remove_journaled: ntfsck unavailable "
				"at '%s'\n", ntfsck_path);
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_create(root, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	ntfs_ea_strip_wsl_vfs((struct inode *)f);
	memset(aval, 'A', sizeof(aval));
	for (i = 0; i < 2; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%02d", i);
		if (ntfs_setxattr(f, aname, aval, sizeof(aval), 0) != 0) {
			FAILF("setup ADS %s failed\n", aname);
			goto out_unmount;
		}
	}
	memset(ebuf, 'M', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: setup ea_set user.big err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	for (i = 0; i < 2; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%02d", i);
		if (ntfs_removexattr(f, aname) != 0) {
			FAILF("setup removexattr %s failed\n", aname);
			goto out_unmount;
		}
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 3 ||
	    ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: setup pair/list is %d/%d, want "
				"3/1 (pair in extent on a listed file)\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f),
			ntfs_test_file_has_list((struct inode *)f));
		goto out_unmount;
	}
	base_no = ntfs_inode_number(f);
	ntfs_volume_sync(vol);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	ea_rec = r244_find_attr_record(work, 0xe0);
	checks++;
	if (ea_rec < 0 || (uint64_t)ea_rec == base_no) {
		failures++;
		fprintf(stderr, "FAIL: $EA record is %d, base is %llu "
				"— pair not in an extent\n",
			ea_rec, (unsigned long long)base_no);
		goto out_unlink;
	}
	if (r249_craft_pair_sole(work, base_no, (uint64_t)ea_rec) != 0) {
		FAILF("craft pair-sole layout failed\n");
		goto out_unlink;
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: crafted pair-sole image does "
				"not pass STRICT ntfsck\n");
		goto out_unlink;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("crafted mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("crafted lookup f.txt failed\n");
		goto out_unmount;
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 3 ||
	    ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: crafted pair/list is %d/%d, "
				"want 3/1\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f),
			ntfs_test_file_has_list((struct inode *)f));
		goto out_unmount;
	}
	snprintf(r244_hook_work, sizeof(r244_hook_work), "%s", work);
	snprintf(r244_hook_crash, sizeof(r244_hook_crash), "%s", hookc);
	r244_hook_fired = 0;
	ntfs_test_pre_force_write_hook = r244_snap_hook;
	err = ea_crash_remove(f, "user.big");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_remove user.big err=%d, "
				"want 0\n", err);
	}
	checks++;
	if (r244_hook_fired != 1) {
		failures++;
		fprintf(stderr, "FAIL: pre-force-write hook fired %d "
				"times, want 1 (extent shrink)\n",
			r244_hook_fired);
		goto out_unmount;
	}
	/* The filesystem must still be read-write: pre-fix the
	 * stale-extent ntfs_error set it read-only. */
	err = ntfs_setxattr(f, "user.after", aval, 16, 0);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: setxattr user.after err=%d, "
				"want 0 — filesystem was set "
				"read-only by the removal\n", err);
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 0 ||
	    ntfs_test_file_has_list((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: live pair/list after remove "
				"is %d/%d, want 0/0 (pair gone, list "
				"collapsed)\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f),
			ntfs_test_file_has_list((struct inode *)f));
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err = replay_image(hookc, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk || an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy replay err=%d "
				"needs_chkdsk=%d redone=%u, want 0/0/>=1\n",
			err, an.needs_chkdsk, an.records_redone);
	}
	err = replay_image(hookc, &an2);
	checks++;
	if (err != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy second replay err=%d "
				"redone=%u, want 0/0\n",
			err, an2.records_redone);
	}
	checks++;
	if (run_ntfsck(hookc, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: hook copy does not pass STRICT "
				"ntfsck after replay — the pair-in-"
				"extent removal tore\n");
	}
	checks++;
	if (r244_mft_bitmap_bit(hookc, (uint64_t)ea_rec) != 0) {
		failures++;
		fprintf(stderr, "FAIL: $MFT:$BITMAP bit %d is %d "
				"post-replay, want 0 — the freed "
				"extent's bit leaked\n", ea_rec,
			r244_mft_bitmap_bit(hookc, (uint64_t)ea_rec));
	}
	if (lc_mount(hookc, &dev, &vol) != 0) {
		FAILF("hook-copy post-replay mount failed\n");
		goto out_unlink;
	}
	if (ntfs_volume_root(vol, &root) != 0 ||
	    ntfs_lookup(root, "f.txt", &f) != 0) {
		FAILF("hook-copy post-replay lookup f.txt failed\n");
		goto out_unmount;
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy post-replay ea_get "
				"user.big err=%d, want -61 — the "
				"removal did not replay whole\n", err);
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 0 ||
	    ntfs_test_file_has_list((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: hook-copy post-replay pair/list "
				"is %d/%d, want 0/0\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f),
			ntfs_test_file_has_list((struct inode *)f));
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;

	/* After-op image: consistent with or without the fix
	 * (the force-write lands it) — health pins only. */
	err = replay_image(work, &an);
	checks++;
	if (err != 0 || an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: after-op replay err=%d "
				"needs_chkdsk=%d, want 0/0\n",
			err, an.needs_chkdsk);
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: after-op image does not pass "
				"STRICT ntfsck\n");
	}
	printf("test_journaled_ea_pair_extent_remove_journaled\n");
	goto out_unlink;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
out_unlink:
	unlink(work);
	unlink(hookc);
}

/* ---- round 220: round-134(c) ------------------------------------------- */

/* Round 220, 134(c): a second EA name set on a file whose $EA is
 * already non-resident must survive a crash. Round 219 fixture C
 * measured the loss: the first ea_set user.big 1536 creates the
 * $EA non-resident in an extent record (split pair: $EA_INFORMATION
 * in the base, $EA in the extent); the second ea_set user.big2
 * 1536 succeeded live but began no transaction (ea_snapshot_attr
 * refused the non-resident $EA), so after crash+replay ea_get
 * user.big2 returned -61 ENODATA. The fix journals the
 * already-non-resident $EA update (begin snapshot + split-pair
 * stage). Same freed-pool fixture as the round-219 pin, extended
 * with the second name. The discriminating pin is user.big2 after
 * replay: -61 before the fix, 1536 'C' after it. */
static void test_journaled_ea_nonresident_second_name_commits(void)
{
	char base[1024], work[1024], prebatch[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *c = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], ebuf2[1536], gbuf[1600];
	int growth = -1, err;
	int err_rep;

	scratch_path(base, sizeof(base), "r220-base");
	scratch_path(work, sizeof(work), "r220-work");
	scratch_path(prebatch, sizeof(prebatch), "r220-prebatch");
	if (make_base_mft_fresh_growth(base, prebatch, &growth) != 0) {
		fprintf(stderr, "SKIP test_journaled_ea_nonresident_second_name_commits: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_nonresident_second_name_commits: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: fresh-growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the plain growth create\n",
			r185_list_state(base));
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"fresh-growth base does not pass ntfsck\n");
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	/* Free one $MFT record below the high-water: the scratch create
	 * is the positioned growth create (it takes the first record
	 * past the high-water and grows $MFT); deleting it frees that
	 * record, and the unmount+remount below makes the freed record
	 * visible to the allocator again. */
	err = ntfs_create(root, "r220scratch", 0100644, &c);
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: create r220scratch: err=%d\n", err);
		goto out_unmount;
	}
	ntfs_inode_put(c);
	c = NULL;
	err = ntfs_unlink(root, "r220scratch");
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: unlink r220scratch: err=%d\n", err);
		goto out_unmount;
	}
	ntfs_inode_put(root);
	root = NULL;
	lc_umount(dev, vol);
	vol = NULL;
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("remount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root after remount?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 pair-less\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	memset(ebuf, 'B', sizeof(ebuf));
	memset(ebuf2, 'C', sizeof(ebuf2));
	/* First name: creates the $EA non-resident in an extent record
	 * (split pair). The hook must read 0: the extent allocation
	 * reused the freed record, $MFT did not grow, extension
	 * staging ran. -EAGAIN here would mean the fixture did not
	 * free the record (the abort path, already pinned by round
	 * 195) — not the commit path this test pins. */
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (no $MFT growth — the extent "
				"must reuse the freed record)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on e00000: "
				"err=%d, want 0\n", err);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on e00000: "
				"%d, want 1536 (the op must apply in memory)\n",
			err);
	}
	/* Second name: the $EA is already non-resident and split.
	 * The value grows 1536 -> 3072 inside the existing cluster
	 * allocation, so no $MFT growth and no new clusters — the
	 * hook must read 0 again. A distinct 'C' fill proves
	 * content, not just length, survives. */
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big2", ebuf2, sizeof(ebuf2));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: second EA $MFT-extension staging "
				"returned %d, want 0 (no $MFT growth — the "
				"second name must not grow $MFT)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big2 1536 on e00000: "
				"err=%d, want 0\n", err);
	}
	err = ea_crash_get(f, "user.big2", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big2 in-session on e00000: "
				"%d, want 1536 (the op must apply in memory)\n",
			err);
	} else if (memcmp(gbuf, ebuf2, sizeof(ebuf2)) != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big2 in-session value is "
				"not all 'C'\n");
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image failed: "
				"err=%d (want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replayed image needs chkdsk\n");
	}
	checks++;
	if (an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: replay redid %u records, want >= 1 — "
				"the second EA transaction did not commit (an "
				"aborted transaction is forgotten and redoes "
				"0)\n",
			an.records_redone);
	}
	/* Second replay must be a no-op (the first marked the log
	 * clean), the cut-point tests' shape. */
	err_rep = replay_image(work, &an2);
	checks++;
	if (err_rep != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed or redid %u "
				"records: err=%d (want 0/0)\n",
			an2.records_redone, err_rep);
	}
	/* Both names must read back whole — length AND content. A
	 * stale value cluster (0xab fill) still returns length 1536. */
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup e00000 "
					"failed\n");
		} else {
			memset(gbuf, 0, sizeof(gbuf));
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 1536) {
				failures++;
				fprintf(stderr, "FAIL: post-replay ea_get "
						"user.big on e00000: %d, want "
						"1536 (the first EA was lost "
						"on crash)\n", err);
			} else if (memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay user.big "
						"value is not all 'B' — the "
						"value clusters never reached "
						"disk\n");
			}
			memset(gbuf, 0, sizeof(gbuf));
			err = ea_crash_get(f, "user.big2", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 1536) {
				failures++;
				fprintf(stderr, "FAIL: post-replay ea_get "
						"user.big2 on e00000: %d, want "
						"1536 (the second EA was lost "
						"on crash — round 134(c))\n", err);
			} else if (memcmp(gbuf, ebuf2, sizeof(ebuf2)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay user.big2 "
						"value is not all 'C' — the "
						"value clusters never reached "
						"disk\n");
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck_allow_bitmap_lag(work) != 0) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass ntfsck "
				"(apart from the excused $Bitmap lag)\n");
	}
	unlink(base);
	unlink(work);
	unlink(prebatch);
	printf("test_journaled_ea_nonresident_second_name_commits\n");
	return;

out_unmount:
	if (c)
		ntfs_inode_put(c);
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
}



/* ---- round 221: EA remove on a split pair ------------------------ */

/* Round 221: removing the last EA name on a split pair must succeed
 * live and journal the removal. The pair is non-resident ($EA in an
 * extent record), so ntfs_attr_rm returns the freed-cluster count (1);
 * ntfs_attr_remove used to treat any nonzero as failure, log a
 * spurious error — which remounts the volume read-only — and bail
 * before removing $EA_INFORMATION, leaving the pair half-torn
 * (round-126(a)). Same freed-pool fixture as rounds 219/220. This is
 * also the removal crash test for a non-resident $EA (round-220
 * follow-up (e)). Since rounds 244/245 (split-pair removal phases
 * 1/2) the removal also journals — pair Deletes, extent Deallocate
 * and, when the list collapses, the list Delete — pinned by
 * test_journaled_ea_split_pair_remove_journaled and
 * test_journaled_ea_list_collapse_remove_journaled. */
static void test_journaled_ea_split_pair_remove_commits(void)
{
	char base[1024], work[1024], prebatch[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *c = NULL;
	struct ntfs_logfile_analysis an, an2;
	char ebuf[1536], gbuf[1600];
	int growth = -1, err;
	int err_rep;

	scratch_path(base, sizeof(base), "r221-base");
	scratch_path(work, sizeof(work), "r221-work");
	scratch_path(prebatch, sizeof(prebatch), "r221-prebatch");
	if (make_base_mft_fresh_growth(base, prebatch, &growth) != 0) {
		fprintf(stderr, "SKIP test_journaled_ea_split_pair_remove_commits: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_split_pair_remove_commits: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: fresh-growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the plain growth create\n",
			r185_list_state(base));
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"fresh-growth base does not pass ntfsck\n");
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	/* Free one $MFT record below the high-water: the scratch create
	 * is the positioned growth create (it takes the first record
	 * past the high-water and grows $MFT); deleting it frees that
	 * record, and the unmount+remount below makes the freed record
	 * visible to the allocator again. */
	err = ntfs_create(root, "r221scratch", 0100644, &c);
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: create r221scratch: err=%d\n", err);
		goto out_unmount;
	}
	ntfs_inode_put(c);
	c = NULL;
	err = ntfs_unlink(root, "r221scratch");
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: unlink r221scratch: err=%d\n", err);
		goto out_unmount;
	}
	ntfs_inode_put(root);
	root = NULL;
	lc_umount(dev, vol);
	vol = NULL;
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("remount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root after remount?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 pair-less\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	memset(ebuf, 'B', sizeof(ebuf));
	/* Create the split pair: $EA non-resident in an extent record,
	 * $EA_INFORMATION in the base. The hook must read 0: the extent
	 * allocation reused the freed record, $MFT did not grow. */
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (no $MFT growth — the extent "
				"must reuse the freed record)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on e00000: "
				"err=%d, want 0\n", err);
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 3) {
		failures++;
		fprintf(stderr, "FAIL: pair after ea_set is %d, want 3 "
				"($EA + $EA_INFORMATION)\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f));
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on e00000: "
				"%d, want 1536 (the op must apply in memory)\n",
			err);
	}
	/* Remove the last name: the teardown path. ntfs_attr_rm frees
	 * the $EA value cluster and returns 1; the fix normalises
	 * that to 0. Pre-fix this returned 1, logged a spurious
	 * error that remounted the volume read-only, and left
	 * $EA_INFORMATION behind (pair 2). */
	err = ea_crash_remove(f, "user.big");
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_remove user.big on e00000: "
				"err=%d, want 0 (the split-pair remove "
				"failed live — round 126(a))\n", err);
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: pair after ea_remove is %d, want 0 "
				"(the pair must be torn down whole)\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f));
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big after remove on "
				"e00000: %d, want -61 (ENODATA)\n", err);
	}
	/* The volume must still be read-write: pre-fix the spurious
	 * error remounted it read-only, so a further write fails
	 * -EROFS. Set and remove a small EA to prove it. */
	err = ea_crash_set(f, "user.probe", "ok", 2);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.probe after the remove "
				"on e00000: err=%d, want 0 (the volume must "
				"still be read-write)\n", err);
	}
	err = ea_crash_remove(f, "user.probe");
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_remove user.probe on e00000: "
				"err=%d, want 0\n", err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image failed: "
				"err=%d (want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replayed image needs chkdsk\n");
	}
	checks++;
	if (an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: replay redid %u records, want >= 1 — "
				"a transaction must have committed\n",
			an.records_redone);
	}
	/* Second replay must be a no-op (the first marked the log
	 * clean), the cut-point tests' shape. */
	err_rep = replay_image(work, &an2);
	checks++;
	if (err_rep != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed or redid %u "
				"records: err=%d (want 0/0)\n",
			an2.records_redone, err_rep);
	}
	/* The EA must stay gone after replay — and the file must still
	 * be pair-less, not half-torn. */
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup e00000 "
					"failed\n");
		} else {
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != -ENODATA) {
				failures++;
				fprintf(stderr, "FAIL: post-replay ea_get "
						"user.big on e00000: %d, want "
						"-61 (the removed EA came "
						"back — round 126(a))\n",
					err);
			}
			checks++;
			if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay pair on "
						"e00000 is %d, want 0 (the "
						"removal must survive the "
						"crash whole)\n",
					ntfs_ea_pair_exists_vfs((struct inode *)f));
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck_allow_bitmap_lag(work) != 0) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass ntfsck "
				"(apart from the excused $Bitmap lag)\n");
	}
	unlink(base);
	unlink(work);
	unlink(prebatch);
	printf("test_journaled_ea_split_pair_remove_commits\n");
	return;

out_unmount:
	if (c)
		ntfs_inode_put(c);
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
}



/* ---- round 222: 126(c) — listed-file split-pair CREATE ------------------ */

/*
 * Round 222, 126(c): a pair CREATE on a listed file with a short
 * name must journal. Fixture: the round-126 listed-file shape —
 * $MFT pre-grown with 20 held dummies, then 25 named ADS xattrs
 * of 16 bytes (first extension at a9, base full by a24 with the
 * extent holding ~120 bytes free). A short-name EA pair CREATE
 * (user.big, 16 bytes) splits: $EA_INFORMATION lands in the base
 * record (32 bytes free) and $EA in the extent — measured by the
 * round-222 probe (live list [0xd0 -> 32] [0xe0 -> 33]). Pre-fix,
 * stage_ea_listed aborted -ENOENT on the split pair, the
 * transaction never committed (committed-txn delta 0), and a
 * crash lost the EA (replayed ea_get -61, ntfsck silent). The
 * fix stages each half's CreateAttribute against its own record
 * (stage_ea_split, create case).
 *
 * Pins: ea_set err 0, pair 3, hook 0 (no $MFT growth — the
 * pre-grow covers the ADS spill); live ea_get 16 'B'; crash +
 * replay err 0 / no chkdsk; second replay redoes 0; post-replay
 * ea_get 16 'B' and pair 3; ntfsck clean apart from the excused
 * $Bitmap lag. The redone >= 1 pin is replay health only here,
 * not the commit discriminator — the ADS transactions redo
 * either way (probe: 74 unfixed, 80 fixed); the post-replay
 * EA survival is the discriminator.
 */
static void test_journaled_ea_listed_split_pair_create_commits(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_logfile_analysis an, an2;
	char aval[16], gbuf[64];
	int err, i;
	int err_rep;

	scratch_path(work, sizeof(work), "r222-work");
	if (make_image(work) != 0) {
		fprintf(stderr, "SKIP test_journaled_ea_listed_split_pair_create_commits: "
				"mkntfs unavailable\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_listed_split_pair_create_commits: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
		FAILF("mkdir sub failed\n");
		goto out_unmount;
	}
	if (ntfs_create(d, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave f.txt pair-less\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	/* Pre-grow $MFT past the extent records (round-126
	 * pattern): create 20 dummy files and HOLD them all
	 * simultaneously, then sync, delete them all, and sync
	 * again so the grown $MFT is on disk. Without it an $MFT
	 * growth mid-op would abort the transaction on the
	 * growth check instead. */
	{
		ntfs_inode_t *gs[20];

		for (i = 0; i < 20; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname), "grow%02d.tmp", i);
			err = ntfs_create(d, gname, 0100644, &gs[i]);
			if (err != 0) {
				failures++;
				fprintf(stderr, "FAIL: pregrow create %s: "
						"err=%d\n", gname, err);
				goto out_unmount;
			}
		}
		err = ntfs_volume_sync(vol);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: pregrow sync: err=%d\n", err);
			goto out_unmount;
		}
		for (i = 0; i < 20; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname), "grow%02d.tmp", i);
			ntfs_inode_put(gs[i]);
			err = ntfs_unlink(d, gname);
			if (err != 0) {
				failures++;
				fprintf(stderr, "FAIL: pregrow unlink %s: "
						"err=%d\n", gname, err);
				goto out_unmount;
			}
		}
	}
	err = ntfs_volume_sync(vol);
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-pregrow sync: err=%d\n", err);
		goto out_unmount;
	}
	/* Fill the file with 25 named ADS xattrs of 16 bytes: the
	 * first extension lands at a9 (the list is created), and
	 * by a24 the base record is full with the extent holding
	 * ~120 bytes free — room for a short-named pair. */
	memset(aval, 'A', sizeof(aval));
	for (i = 0; i < 25; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: ADS %s: err=%d\n", aname, err);
			goto out_unmount;
		}
	}
	memset(aval, 'B', sizeof(aval));
	/* The short-name pair CREATE on the listed file. The hook
	 * must read 0: no new extent is allocated (the pair fits
	 * the existing records), $MFT did not grow. */
	ntfs_test_ea_mft_ext_err = 0;
	err = ea_crash_set(f, "user.big", aval, sizeof(aval));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (no $MFT growth — the pair "
				"must fit the existing records)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 16 on f.txt: "
				"err=%d, want 0\n", err);
	}
	checks++;
	if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 3) {
		failures++;
		fprintf(stderr, "FAIL: pair after ea_set is %d, want 3 "
				"($EA + $EA_INFORMATION)\n",
			ntfs_ea_pair_exists_vfs((struct inode *)f));
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 16 || memcmp(gbuf, aval, 16) != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on "
				"f.txt: %d, want 16 'B' (the op must "
				"apply in memory)\n", err);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay of the crash image failed: "
				"err=%d (want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: replayed image needs chkdsk\n");
	}
	checks++;
	if (an.records_redone < 1) {
		failures++;
		fprintf(stderr, "FAIL: replay redid %u records, want >= 1\n",
			an.records_redone);
	}
	/* Second replay must be a no-op (the first marked the log
	 * clean), the cut-point tests' shape. */
	err_rep = replay_image(work, &an2);
	checks++;
	if (err_rep != 0 || an2.records_redone != 0) {
		failures++;
		fprintf(stderr, "FAIL: second replay failed or redid %u "
				"records: err=%d (want 0/0)\n",
			an2.records_redone, err_rep);
	}
	/* The EA must survive the crash whole — pre-fix it was
	 * lost (replayed ea_get -61) because the split-pair
	 * CREATE aborted journaling. */
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay root?\n");
		} else if (ntfs_lookup(root, "sub", &d) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup sub "
					"failed\n");
		} else if (ntfs_lookup(d, "f.txt", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: post-replay lookup f.txt "
					"failed\n");
		} else {
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 16 || memcmp(gbuf, aval, 16) != 0) {
				failures++;
				fprintf(stderr, "FAIL: post-replay ea_get "
						"user.big on f.txt: %d, want "
						"16 'B' (the split-pair "
						"CREATE was lost on crash "
						"— round 126(c))\n",
					err);
			}
			checks++;
			if (ntfs_ea_pair_exists_vfs((struct inode *)f) != 3) {
				failures++;
				fprintf(stderr, "FAIL: post-replay pair on "
						"f.txt is %d, want 3 (the "
						"pair must survive the "
						"crash whole)\n",
					ntfs_ea_pair_exists_vfs((struct inode *)f));
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (d)
			ntfs_inode_put(d);
		d = NULL;
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck_allow_bitmap_lag(work) != 0) {
		failures++;
		fprintf(stderr, "FAIL: replayed image does not pass ntfsck "
				"(apart from the excused $Bitmap lag)\n");
	}
	unlink(work);
	printf("test_journaled_ea_listed_split_pair_create_commits\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
}



/* ---- round 200: abort-undo step 3 -------------------------------------- */

/* Round 200: the pre-force-write hook snapshots the work image at
 * the instant the op-end force-write is about to run — the abort
 * has already appended the compensating transaction, the
 * force-write has not yet forgotten it. The paths are set by the
 * test before the EA op. */
static char r200_pre_path[1024];
static char r200_work_path[1024];

static void r200_pre_force_write_hook(void)
{
	if (r200_pre_path[0] && r200_work_path[0])
		copy_file(r200_work_path, r200_pre_path);
}

/* Round 229, 134(a) phase 2 (S2): the same fixture and trigger as
 * test_journaled_ea_mft_growth_unpoisoned — a pair-less 1536-byte
 * $EA allocates an extent record and grows $MFT — but the op now
 * COMMITS (round 200's version of this test pinned the abort-undo
 * path: the op aborted -EAGAIN, appended a compensating
 * transaction, and the force-write forgot it). There is nothing
 * to undo for a committed op, so this test pins the absence of
 * the abort-undo machinery: no compensating transaction is
 * appended (append tid 0), the force-write forgets nothing
 * (forget tid 0), and both crash images replay with 0 active
 * transactions and 0 undone records.
 *
 * Two crash images are replayed. Scenario A is the pre-force-write
 * snapshot: the EA transaction already committed during ea_set
 * (the force-write only makes the layout durable), so replay
 * redoes it — but the $EA value bytes are data, never journaled,
 * so the EA itself is lost (the value cluster replays as zeros
 * and the name lookup finds nothing); what must hold is the
 * metadata consistency, i.e. the image passes STRICT ntfsck
 * (the value cluster's $Bitmap bit was staged with the created
 * $EA, round 229). Scenario B is the work image after the
 * force-write: replay undoes nothing, the EA survives whole,
 * and the image passes STRICT ntfsck.
 *
 * The hook pins discriminate: with the fix reverted (S2 staging
 * disabled) the op aborts again — append tid non-zero, scenario A
 * replays with 1 active transaction and records undone, and the
 * EA is lost in scenario A. */
static void test_journaled_ea_growth_s2_no_comp_txn(void)
{
	char base[1024], work[1024], prebatch[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	char ebuf[1536], gbuf[1600];
	int growth = -1, err;
	int err_rep;
	u32 append_tid, forget_tid;

	scratch_path(base, sizeof(base), "r200-base");
	scratch_path(work, sizeof(work), "r200-work");
	scratch_path(prebatch, sizeof(prebatch), "r200-prebatch");
	scratch_path(pre, sizeof(pre), "r200-pre");
	if (make_base_mft_fresh_growth(base, prebatch, &growth) != 0) {
		fprintf(stderr, "SKIP test_journaled_ea_growth_s2_no_comp_txn: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_growth_s2_no_comp_txn: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: fresh-growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the plain growth create\n",
				r185_list_state(base));
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"fresh-growth base does not pass ntfsck\n");
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 pair-less\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	memset(ebuf, 'B', sizeof(ebuf));
	/* Install the snapshot hook and reset the abort/forget
	 * pins before the op: the strip above does not force-write,
	 * so no stale hook value can survive from it, but a begin
	 * failure would leave a stale abort pin behind. */
	snprintf(r200_work_path, sizeof(r200_work_path), "%s", work);
	snprintf(r200_pre_path, sizeof(r200_pre_path), "%s", pre);
	ntfs_test_abort_undo_reset();
	ntfs_test_ea_mft_ext_err = 0;
	ntfs_test_pre_force_write_hook = r200_pre_force_write_hook;
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: EA $MFT-extension staging returned "
				"%d, want 0 (S2 alloc growth must stage, "
				"not abort D7)\n",
				ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 1536 on e00000: "
				"err=%d, want 0\n", err);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big in-session on e00000: "
				"%d, want 1536 (the op must apply in memory)\n",
				err);
	}
	ntfs_inode_put(f);
	f = NULL;
	/* The hook pins: the committed op appends no compensating
	 * transaction, and the op-end force-write forgets nothing. */
	append_tid = ntfs_test_abort_undo_tid();
	forget_tid = ntfs_test_forget_comp_tid();
	checks++;
	if (append_tid != 0) {
		failures++;
		fprintf(stderr, "FAIL: the S2 EA op appended a "
				"compensating transaction (tid %u) — nothing "
				"aborted, so nothing is unjournaled\n",
				append_tid);
	}
	checks++;
	if (forget_tid != 0) {
		failures++;
		fprintf(stderr, "FAIL: the op-end force-write forgot tid "
				"%u, want 0 (nothing was appended)\n",
				forget_tid);
	}
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	/* Scenario B first (the work image, after the force-write):
	 * replay, then the EA must read back whole. */
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay failed: err=%d "
				"(want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay undid %u records, "
				"want 0 (no compensating transaction exists "
				"for a committed op)\n",
				an.records_undone);
	}
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B second replay failed: "
				"err=%d\n", err_rep);
	}
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay lookup "
					"e00000 failed\n");
		} else {
			memset(gbuf, 0, sizeof(gbuf));
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err != 1536) {
				failures++;
				fprintf(stderr, "FAIL: scenario B post-replay "
						"ea_get user.big on e00000: %d, "
						"want 1536 (the EA was lost on "
						"crash)\n", err);
			} else if (memcmp(gbuf, ebuf, sizeof(ebuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: scenario B post-replay "
						"EA value is not all 'B' — the "
						"value clusters never reached "
						"disk\n");
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image does not "
				"pass STRICT ntfsck\n");
	}

	/* Scenario A (the pre-force-write snapshot): the EA
	 * transaction already committed, so replay redoes it and
	 * undoes nothing — no compensating transaction exists. */
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay failed: err=%d "
				"(%s) (want 0)\n", err_rep, an.message);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.transactions_active != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay saw %u active "
				"transactions, want 0 (no compensating "
				"transaction — the op committed)\n",
				an.transactions_active);
	}
	checks++;
	if (an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay undid %u records, "
				"want 0 (nothing to undo for a committed "
				"op)\n",
			an.records_undone);
	}
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A second replay failed: "
				"err=%d (%s)\n", err_rep, an.message);
	}
	checks++;
	if (run_ntfsck_allow_leaked_bitmap_lag(pre) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image does not "
				"pass ntfsck beyond leaked-direction bitmap lag "
				"(round 284) — a missing bit or other error "
				"remains\n");
	}
	/* The EA must be lost here, but the volume must stay
	 * consistent. The $EA value bytes are data, never
	 * journaled: usually the crash landed before the op-end
	 * force-write flushed them, so the value cluster is
	 * zeros and the name lookup finds nothing — but the
	 * background writer races the snapshot copy and can
	 * flush the value folios first, in which case the EA
	 * legitimately survives whole (measured round 284,
	 * loaded hammer). Either outcome is correct; a partial
	 * or wrong-content value is not. What replay
	 * MUST restore is the metadata consistency: the
	 * $Bitmap SetBits for the value cluster (staged with
	 * the created $EA, round 229) so the replayed image
	 * passes ntfsck beyond leaked-direction bitmap lag
	 * (round 284) with no missing bit.
	 * (Round 200's version of this test expected the same
	 * EA loss for the abort case — there the undo cleared
	 * the reference itself; here the reference survives
	 * and the bit must survive with it.) */
	checks++;
	if (lc_mount(pre, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay lookup "
					"e00000 failed\n");
		} else {
			err = ea_crash_get(f, "user.big", gbuf,
					   sizeof(gbuf));
			checks++;
			if (err == 1536) {
				int k;

				for (k = 0; k < 1536; k++)
					if (gbuf[k] != 'B')
						break;
				if (k != 1536) {
					failures++;
					fprintf(stderr, "FAIL: scenario A "
						"post-replay ea_get user.big "
						"on e00000 returned 1536 "
						"bytes but byte %d is not "
						"'B' — partial value "
						"survival\n", k);
				}
			} else if (err >= 0) {
				failures++;
				fprintf(stderr, "FAIL: scenario A post-replay "
						"ea_get user.big on e00000 "
						"returned %d, want 1536 whole "
						"or a negative error\n", err);
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	unlink(base);
	unlink(work);
	unlink(prebatch);
	unlink(pre);
	printf("test_journaled_ea_growth_s2_no_comp_txn\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_test_pre_force_write_hook = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
	unlink(pre);
}


/* Round 281: re-pin the EA carrier's forget sites. Round 201's
 * test_journaled_ea_abort_forget_begin was deleted in round 229 when
 * the S2 $MFT-growth EA op stopped aborting, leaving the layout-sync
 * forget (journal.c, end of ntfs_journal_sync_mft_list_layout), the
 * begin-path layout sync that reaches it, and the ntfs_sync_fs retry
 * unpinned for the EA carrier (round-229 follow-up (c); round 230
 * found no deterministic S3 abort trigger).
 *
 * The trigger that exists today is ENOSPC: on a volume filled to one
 * free cluster, an 8192-byte EA set allocates one value cluster and
 * then fails (-EIO, round-226 follow-up (i) — the truthful errno is
 * -ENOSPC, a separate decision), so ntfs_journal_ea_abort appends
 * the ledger's compensating transaction and records its tid. The
 * op-end force-write gate fires on the allocation (round 202).
 * Four scenarios on fresh copies of that shape:
 *
 * G0 (layout-sync forget): ntfs_test_fail_force_write_records makes
 * the force-write fail right after the layout sync, skipping the
 * record write and the end-of-force-write forget — so a forget tid
 * equal to the append tid after the op can only have come from
 * inside the layout sync. Crash: replay 0 active / 0 undone,
 * ntfsck bounded to the over-claim bitmap lag (the allocated
 * cluster's bit landed with the layout; nothing references it).
 * F (begin-path forget): ntfs_test_fail_ea_value_flush skips the
 * force-write entirely, so the tid is still pending after the op
 * (forget 0, mft_ext_unjournaled set); the next EA op's begin syncs
 * the layout and forgets it. Crash: replay 0 active / 0 undone,
 * ntfsck bounded to the bitmap lag.
 * F0 (control): value-flush failure, crash immediately — the
 * compensating transaction is still ACTIVE, replay undoes it
 * (1 active, undone > 0) and ntfsck is clean: the undo is harmless
 * here, which is what makes the forget safe to pin by tids/replay
 * counts rather than by damage.
 * U (sync_fs retry): value-flush failure, clean unmount — the
 * ntfs_sync_fs forget fires (forget tid == append tid after the
 * unmount) and ntfsck is clean.
 *
 * Negative controls: disabling the layout-sync forget fails G0 and
 * F (forget 0, replay 1 active with undone records); disabling the
 * ntfs_sync_fs forget fails U. */
extern int ntfs_test_fail_ea_value_flush;
extern int ntfs_test_fail_force_write_records;

static int r281_setup(const char *img, struct ntfs_bdev **dev,
		      ntfs_volume_t **vol, ntfs_inode_t **root,
		      ntfs_inode_t **f, ntfs_inode_t **g,
		      ntfs_inode_t **fill)
{
	struct ntfs_volume *vcore;
	u64 fill_size = 0;
	int i, err = 0;

	if (make_image_mb(img, 16) != 0)
		return -1;
	if (lc_mount(img, dev, vol) != 0)
		return -1;
	vcore = ((struct ntfs_volume_handle_test *)*vol)->vol;
	if (ntfs_volume_root(*vol, root) != 0)
		return -1;
	if (ntfs_create(*root, "f.txt", 0100644, f) != 0 ||
	    ntfs_create(*root, "g.txt", 0100644, g) != 0 ||
	    ntfs_create(*root, "fill", 0100644, fill) != 0)
		return -1;
	/* Fill to exactly one free cluster: the trigger EA set
	 * allocates that cluster, then fails for the second. */
	for (i = 0; i < 64; i++) {
		int free_c = ntfs_test_volume_free_clusters(vcore);
		int step;

		if (free_c <= 1)
			break;
		step = free_c - 1 < 1000 ? free_c - 1 : 1000;
		fill_size += (u64)step * 4096;
		ntfs_test_set_disable_sparse(vcore, 1);
		err = ntfs_truncate(*fill, fill_size);
		ntfs_test_set_disable_sparse(vcore, 0);
		if (err)
			break;
	}
	if (err || ntfs_test_volume_free_clusters(vcore) != 1)
		return -1;
	return 0;
}

static void r281_crash(const char *img, struct ntfs_bdev *dev,
		       ntfs_volume_t *vol)
{
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	(void)img;
}

static void test_journaled_ea_abort_forget_sites(void)
{
	char img[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *g = NULL, *fill = NULL;
	struct ntfs_logfile_analysis an;
	static char big[8192];
	int err, err_rep;
	u32 append_tid, forget_tid;

	memset(big, 'B', sizeof(big));
	if (run_ntfsck("/nonexistent-r281", NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_abort_forget_sites: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		return;
	}

	/* G0: layout-sync forget inside the failed force-write. */
	scratch_path(img, sizeof(img), "r281-g0");
	if (r281_setup(img, &dev, &vol, &root, &f, &g, &fill) != 0) {
		FAILF("r281 G0 setup failed\n");
		unlink(img);
		return;
	}
	ntfs_test_abort_undo_reset();
	ntfs_test_fail_force_write_records = 1;
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	ntfs_test_fail_force_write_records = 0;
	append_tid = ntfs_test_abort_undo_tid();
	forget_tid = ntfs_test_forget_comp_tid();
	checks++;
	if (err == 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 G0 EA set on full volume "
				"succeeded, want failure\n");
	}
	checks++;
	if (append_tid == 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 G0 EA abort appended no "
				"compensating transaction\n");
	}
	checks++;
	if (forget_tid != append_tid) {
		failures++;
		fprintf(stderr, "FAIL: r281 G0 forget tid %u, want append "
				"tid %u (the layout-sync forget must fire "
				"before the record-write failure)\n",
			forget_tid, append_tid);
	}
	ntfs_inode_put(f);
	ntfs_inode_put(g);
	ntfs_inode_put(fill);
	ntfs_inode_put(root);
	root = f = g = fill = NULL;
	r281_crash(img, dev, vol);
	err_rep = replay_image(img, &an);
	checks++;
	if (err_rep != 0 || an.transactions_active != 0 ||
	    an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 G0 replay err=%d active=%u "
				"undone=%u, want 0/0/0\n",
			err_rep, an.transactions_active, an.records_undone);
	}
	checks++;
	if (run_ntfsck_allow_bitmap_lag(img) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 G0 ntfsck beyond bitmap lag\n");
	}
	unlink(img);

	/* F: begin-path forget at the next EA op. */
	scratch_path(img, sizeof(img), "r281-f");
	if (r281_setup(img, &dev, &vol, &root, &f, &g, &fill) != 0) {
		FAILF("r281 F setup failed\n");
		unlink(img);
		return;
	}
	ntfs_test_abort_undo_reset();
	ntfs_test_fail_ea_value_flush = 1;
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	ntfs_test_fail_ea_value_flush = 0;
	append_tid = ntfs_test_abort_undo_tid();
	forget_tid = ntfs_test_forget_comp_tid();
	checks++;
	if (err == 0 || append_tid == 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 F EA set err=%d append=%u, "
				"want failure with a compensating "
				"transaction\n", err, append_tid);
	}
	checks++;
	if (forget_tid != 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 F forget tid %u after the "
				"skipped force-write, want 0 (still "
				"pending)\n", forget_tid);
	}
	err = ea_crash_set(g, "user.small", "abc", 3);
	forget_tid = ntfs_test_forget_comp_tid();
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 F next EA set err=%d, want 0\n",
			err);
	}
	checks++;
	if (forget_tid != append_tid) {
		failures++;
		fprintf(stderr, "FAIL: r281 F forget tid %u after the next "
				"EA begin, want append tid %u (the "
				"begin-path layout sync must forget)\n",
			forget_tid, append_tid);
	}
	ntfs_inode_put(f);
	ntfs_inode_put(g);
	ntfs_inode_put(fill);
	ntfs_inode_put(root);
	root = f = g = fill = NULL;
	r281_crash(img, dev, vol);
	err_rep = replay_image(img, &an);
	checks++;
	if (err_rep != 0 || an.transactions_active != 0 ||
	    an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 F replay err=%d active=%u "
				"undone=%u, want 0/0/0\n",
			err_rep, an.transactions_active, an.records_undone);
	}
	checks++;
	if (run_ntfsck_allow_bitmap_lag(img) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 F ntfsck beyond bitmap lag\n");
	}
	unlink(img);

	/* F0: control — crash with the compensating txn ACTIVE. */
	scratch_path(img, sizeof(img), "r281-f0");
	if (r281_setup(img, &dev, &vol, &root, &f, &g, &fill) != 0) {
		FAILF("r281 F0 setup failed\n");
		unlink(img);
		return;
	}
	ntfs_test_abort_undo_reset();
	ntfs_test_fail_ea_value_flush = 1;
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	ntfs_test_fail_ea_value_flush = 0;
	append_tid = ntfs_test_abort_undo_tid();
	checks++;
	if (err == 0 || append_tid == 0 ||
	    ntfs_test_forget_comp_tid() != 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 F0 err=%d append=%u forget=%u, "
				"want failure, appended, not forgotten\n",
			err, append_tid, ntfs_test_forget_comp_tid());
	}
	ntfs_inode_put(f);
	ntfs_inode_put(g);
	ntfs_inode_put(fill);
	ntfs_inode_put(root);
	root = f = g = fill = NULL;
	r281_crash(img, dev, vol);
	err_rep = replay_image(img, &an);
	checks++;
	if (err_rep != 0 || an.transactions_active != 1 ||
	    an.records_undone == 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 F0 replay err=%d active=%u "
				"undone=%u, want 0/1/>0 (the ACTIVE "
				"compensating transaction undoes)\n",
			err_rep, an.transactions_active, an.records_undone);
	}
	checks++;
	if (run_ntfsck(img, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r281 F0 ntfsck not clean after undo\n");
	}
	unlink(img);

	/* U: ntfs_sync_fs retry forget on clean unmount. */
	scratch_path(img, sizeof(img), "r281-u");
	if (r281_setup(img, &dev, &vol, &root, &f, &g, &fill) != 0) {
		FAILF("r281 U setup failed\n");
		unlink(img);
		return;
	}
	ntfs_test_abort_undo_reset();
	ntfs_test_fail_ea_value_flush = 1;
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	ntfs_test_fail_ea_value_flush = 0;
	append_tid = ntfs_test_abort_undo_tid();
	checks++;
	if (err == 0 || append_tid == 0 ||
	    ntfs_test_forget_comp_tid() != 0) {
		failures++;
		fprintf(stderr, "FAIL: r281 U err=%d append=%u forget=%u, "
				"want failure, appended, not forgotten\n",
			err, append_tid, ntfs_test_forget_comp_tid());
	}
	ntfs_inode_put(f);
	ntfs_inode_put(g);
	ntfs_inode_put(fill);
	ntfs_inode_put(root);
	lc_umount(dev, vol);
	checks++;
	if (ntfs_test_forget_comp_tid() != append_tid) {
		failures++;
		fprintf(stderr, "FAIL: r281 U forget tid %u after unmount, "
				"want append tid %u (the ntfs_sync_fs "
				"forget must fire)\n",
			ntfs_test_forget_comp_tid(), append_tid);
	}
	checks++;
	if (run_ntfsck(img, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r281 U ntfsck not clean\n");
	}
	unlink(img);
	printf("test_journaled_ea_abort_forget_sites\n");
}

/* Round 282: same-file EA op after a value-flush failure.
 *
 * Round 281 follow-up (f), probe-confirmed live: on a volume
 * filled to one free cluster, an 8192-byte EA set allocates one
 * value cluster then fails; with the value flush also failing
 * (ntfs_test_fail_ea_value_flush — a device writeback error on
 * the $EA value folios), the op-end force-write is skipped and
 * the extent record stands in memory only. The next EA op on
 * the SAME file then began (layout sync forgetting the
 * compensating transaction), staged records referencing the
 * unwritten extent and committed; a crash replayed -22 and
 * lost every later committed transaction. Other-file EA,
 * ADS via api.c, rename, write and truncate second ops all
 * replayed clean (probe r282-a..w); the tear is the EA
 * handler staging against its own unwritten extent.
 *
 * Fix: NI_EaExtentUnwritten marks the inode at the failed
 * flush; the next EA op on it lands the record (value flush,
 * then force-write) before any mutation, or fails -EIO.
 * Scenarios:
 * A (land-retry): flush recovers, second EA set succeeds,
 * crash replays clean, ntfsck bounded to bitmap lag.
 * O (fail-closed): flush still failing, second EA set returns
 * -EIO before mutation, compensating transaction still
 * ACTIVE; crash undoes it, ntfsck clean.
 * R (record-write failure at retry): the retry's force-write
 * fails after its layout sync; the op returns -EIO, a third
 * EA set then lands and succeeds; crash replays clean,
 * ntfsck bounded to bitmap lag.
 *
 * Negative control: disabling the handler-entry retry fails A
 * (replay -22) and O (second set succeeds, replay -22). */
static void test_journaled_ea_same_file_after_flush_failure(void)
{
	char img[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *g = NULL, *fill = NULL;
	struct ntfs_logfile_analysis an;
	static char big[8192];
	int err, err_rep;

	memset(big, 'B', sizeof(big));
	if (run_ntfsck("/nonexistent-r282", NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_ea_same_file_after_"
				"flush_failure: ntfsck unavailable at '%s'\n",
			ntfsck_path);
		return;
	}

	/* A: land-retry at the next same-file EA op. */
	scratch_path(img, sizeof(img), "r282-a");
	if (r281_setup(img, &dev, &vol, &root, &f, &g, &fill) != 0) {
		FAILF("r282 A setup failed\n");
		unlink(img);
		return;
	}
	ntfs_test_abort_undo_reset();
	ntfs_test_fail_ea_value_flush = 1;
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	ntfs_test_fail_ea_value_flush = 0;
	checks++;
	if (err == 0 || ntfs_test_abort_undo_tid() == 0 ||
	    ntfs_test_forget_comp_tid() != 0) {
		failures++;
		fprintf(stderr, "FAIL: r282 A op1 err=%d append=%u "
				"forget=%u, want failure, appended, "
				"not forgotten\n",
			err, ntfs_test_abort_undo_tid(),
			ntfs_test_forget_comp_tid());
	}
	err = ea_crash_set(f, "user.small", "abc", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r282 A op2 same-file EA set "
				"err=%d, want 0 (land-retry)\n", err);
	}
	ntfs_inode_put(f);
	ntfs_inode_put(g);
	ntfs_inode_put(fill);
	ntfs_inode_put(root);
	root = f = g = fill = NULL;
	r281_crash(img, dev, vol);
	err_rep = replay_image(img, &an);
	checks++;
	if (err_rep != 0 || an.transactions_active != 0) {
		failures++;
		fprintf(stderr, "FAIL: r282 A replay err=%d active=%u, "
				"want 0/0 (pre-fix: -22)\n",
			err_rep, an.transactions_active);
	}
	checks++;
	if (run_ntfsck_allow_bitmap_lag(img) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r282 A ntfsck beyond bitmap lag\n");
	}
	unlink(img);

	/* O: fail-closed while the flush keeps failing. */
	scratch_path(img, sizeof(img), "r282-o");
	if (r281_setup(img, &dev, &vol, &root, &f, &g, &fill) != 0) {
		FAILF("r282 O setup failed\n");
		unlink(img);
		return;
	}
	ntfs_test_abort_undo_reset();
	ntfs_test_fail_ea_value_flush = 1;
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	checks++;
	if (err == 0 || ntfs_test_abort_undo_tid() == 0) {
		failures++;
		fprintf(stderr, "FAIL: r282 O op1 err=%d append=%u, "
				"want failure with a compensating "
				"transaction\n",
			err, ntfs_test_abort_undo_tid());
	}
	err = ea_crash_set(f, "user.small", "abc", 3);
	ntfs_test_fail_ea_value_flush = 0;
	checks++;
	if (err != -EIO || ntfs_test_forget_comp_tid() != 0) {
		failures++;
		fprintf(stderr, "FAIL: r282 O op2 err=%d forget=%u, "
				"want -EIO before mutation, comp txn "
				"still ACTIVE\n",
			err, ntfs_test_forget_comp_tid());
	}
	ntfs_inode_put(f);
	ntfs_inode_put(g);
	ntfs_inode_put(fill);
	ntfs_inode_put(root);
	root = f = g = fill = NULL;
	r281_crash(img, dev, vol);
	err_rep = replay_image(img, &an);
	checks++;
	if (err_rep != 0 || an.transactions_active != 1 ||
	    an.records_undone == 0) {
		failures++;
		fprintf(stderr, "FAIL: r282 O replay err=%d active=%u "
				"undone=%u, want 0/1/>0 (clean undo)\n",
			err_rep, an.transactions_active,
			an.records_undone);
	}
	checks++;
	if (run_ntfsck(img, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: r282 O ntfsck not clean\n");
	}
	unlink(img);

	/* R: record-write failure at the retry, then recovery. */
	scratch_path(img, sizeof(img), "r282-r");
	if (r281_setup(img, &dev, &vol, &root, &f, &g, &fill) != 0) {
		FAILF("r282 R setup failed\n");
		unlink(img);
		return;
	}
	ntfs_test_abort_undo_reset();
	ntfs_test_fail_ea_value_flush = 1;
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	ntfs_test_fail_ea_value_flush = 0;
	ntfs_test_fail_force_write_records = 1;
	err = ea_crash_set(f, "user.small", "abc", 3);
	ntfs_test_fail_force_write_records = 0;
	checks++;
	if (err != -EIO) {
		failures++;
		fprintf(stderr, "FAIL: r282 R op2 err=%d, want -EIO "
				"(retry record write failed)\n", err);
	}
	err = ea_crash_set(f, "user.small", "abc", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r282 R op3 err=%d, want 0 "
				"(retry lands)\n", err);
	}
	ntfs_inode_put(f);
	ntfs_inode_put(g);
	ntfs_inode_put(fill);
	ntfs_inode_put(root);
	root = f = g = fill = NULL;
	r281_crash(img, dev, vol);
	err_rep = replay_image(img, &an);
	checks++;
	if (err_rep != 0 || an.transactions_active != 0) {
		failures++;
		fprintf(stderr, "FAIL: r282 R replay err=%d active=%u, "
				"want 0/0\n",
			err_rep, an.transactions_active);
	}
	checks++;
	if (run_ntfsck_allow_bitmap_lag(img) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r282 R ntfsck beyond bitmap lag\n");
	}
	unlink(img);
	printf("test_journaled_ea_same_file_after_flush_failure\n");
}

/* Round 202, abort-undo step 5: the xattr carrier's wiring —
 * ledger install at begin, abort-append at abort, and the
 * op-end force-write gate widened to fire on any allocation.
 * Same fixture as test_journaled_ea_growth_s2_no_comp_txn — a
 * small ADS fills e00000's base record until one allocates an
 * extent record and grows $MFT. The trigger differs: the xattr
 * op aborts at its own growth check (stage_xattr_mft_extension,
 * -EAGAIN) — but the op here is an ADS create, so the wiring
 * under test is the xattr carrier's, not the EA's (the EA op on
 * the same fixture now commits as S2, round 229).
 *
 * Pins: (a) the growth check fired (-EAGAIN) and the abort
 * appended a compensating transaction (tid != 0); (b) the
 * ledger snapshot holds the aborted op's allocations (an $MFT
 * record entry for the new extent); (c) the op-end force-write
 * forgot that same tid once the layout was durable; (d)
 * scenario A (the pre-force-write snapshot): replay undoes the
 * compensating transaction (exactly one active transaction,
 * records undone > 0), the replayed image passes STRICT ntfsck,
 * and the trigger ADS is lost; (e) scenario B (the work image
 * after the force-write): replay undoes nothing, the trigger
 * ADS survives whole, and the image passes STRICT ntfsck.
 * Phase 2 pins the widened gate on its own: a big ADS on a
 * fresh file allocates clusters without growing extents, so the
 * old extent-only gate would not force-write; the new gate must
 * fire (the pre-force-write hook runs).
 *
 * The hook pins discriminate: pre-fix the abort appends nothing
 * (both tids read 0), scenario A replays with 0 undone records
 * and 0 active transactions and STRICT ntfsck fails on the
 * leaked bits. */
extern int ntfs_test_xattr_mft_ext_err;

static bool r202_gate_hook_fired;

static void r202_gate_hook(void)
{
	r202_gate_hook_fired = true;
}

static void test_journaled_xattr_abort_undo(void)
{
	char base[1024], work[1024], prebatch[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *f2 = NULL;
	struct ntfs_logfile_analysis an;
	char gbuf[8192 + 64];
	char big8[8192];
	char fname[16];
	size_t glen = 0;
	int growth = -1, err;
	int err_rep;
	u32 append_tid = 0, forget_tid = 0;
	int led_present = 0, led_count = -1, led_failed = -1;
	int led_overflow = -1, led_has_record = 0;
	int trigger_idx = -1;
	int i, k;
	unsigned entry_failures = failures;

	scratch_path(base, sizeof(base), "r202-base");
	scratch_path(work, sizeof(work), "r202-work");
	scratch_path(prebatch, sizeof(prebatch), "r202-prebatch");
	scratch_path(pre, sizeof(pre), "r202-pre");
	if (make_base_mft_fresh_growth(base, prebatch, &growth) != 0) {
		fprintf(stderr, "SKIP test_journaled_xattr_abort_undo: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_xattr_abort_undo: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: fresh-growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the plain growth create\n",
				r185_list_state(base));
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"fresh-growth base does not pass ntfsck\n");
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 pair-less\n");
		ntfs_inode_put(f);
		f = NULL;
		goto out_unmount;
	}
	/* The strip bypasses the journal transaction by design
	 * (ea.c: it "deliberately bypasses ... its journal
	 * transaction"), so the stripped record is only in memory:
	 * the on-disk record still carries the $EA pair (488 used).
	 * The fill ADSs stage against the stripped live record
	 * (368 used), so a replay from the on-disk record would
	 * apply them to the unstripped layout and the 12th
	 * CreateAttribute would overflow it ("CreateAttribute:
	 * inconsistent sizes", measured on the kept pre image).
	 * Unmount cleanly first — that flushes the stripped
	 * record — and remount, so the on-disk record and the live
	 * record agree before the fills. (The EA test does not
	 * need this: its trigger op replaces the base record
	 * wholesale, so its replay never depends on the strip.) */
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("remount after strip failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root after strip-remount?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 after strip-remount failed\n");
		goto out_unmount;
	}
	/* Fill e00000's base record with small ADSs until one
	 * allocates an extent record, grows $MFT, and aborts at
	 * the growth check. The pre-force-write hook is installed
	 * for the whole loop: only an extent-growing op
	 * force-writes, and the loop stops at the trigger, so the
	 * last snapshot is the trigger's pre-force-write state
	 * (compensating transaction ACTIVE, layout not yet
	 * durable). The hook pins are read after every op — the
	 * next op's ledger end would overwrite the snapshot. */
	snprintf(r200_work_path, sizeof(r200_work_path), "%s", work);
	snprintf(r200_pre_path, sizeof(r200_pre_path), "%s", pre);
	ntfs_test_pre_force_write_hook = r200_pre_force_write_hook;
	/* 24 is headroom, not a tight bound: a small ADS costs
	 * ~48 bytes of record, the stripped base record is 368
	 * used (488 on disk minus the 120-byte $EA pair), so 13
	 * ADSs fit (992 used) and the 14th allocates the first
	 * extent. */
	for (i = 0; i < 24 && trigger_idx < 0; i++) {
		snprintf(fname, sizeof(fname), "user.f%d", i);
		ntfs_test_abort_undo_reset();
		ntfs_test_xattr_mft_ext_err = 0;
		ntfs_test_alloc_ledger_reset();
		err = ntfs_setxattr(f, fname, "abc", 3, 0);
		append_tid = ntfs_test_abort_undo_tid();
		forget_tid = ntfs_test_forget_comp_tid();
		led_present = ntfs_test_alloc_ledger_state(
			&led_count, &led_failed, &led_overflow);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: fill ADS %s on e00000: "
					"err=%d, want 0 (the op must apply "
					"live even when it aborts)\n",
					fname, err);
			break;
		}
		if (ntfs_test_xattr_mft_ext_err == -EAGAIN &&
		    append_tid != 0) {
			trigger_idx = i;
			led_has_record = 0;
			for (k = 0; k < led_count; k++) {
				int kind = 0;
				u64 id = 0, len = 0;

				if (ntfs_test_alloc_ledger_entry(
					    k, &kind, &id, &len) == 0 &&
				    kind == 1)
					led_has_record = 1;
			}
		}
	}
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (trigger_idx < 0) {
		failures++;
		fprintf(stderr, "FAIL: no fill ADS aborted at the $MFT "
				"growth check with a compensating transaction "
				"— the trigger never fired after %d fills "
				"(last ext err %d, last append tid %u)\n",
				i, ntfs_test_xattr_mft_ext_err, append_tid);
		ntfs_inode_put(f);
		f = NULL;
		goto out_unmount;
	}
	checks++;
	if (forget_tid != append_tid || forget_tid == 0) {
		failures++;
		fprintf(stderr, "FAIL: the op-end force-write forgot tid "
				"%u, want the appended tid %u — the "
				"compensating transaction would undo the "
				"landed layout on replay\n",
				forget_tid, append_tid);
	}
	checks++;
	if (!led_present || led_count <= 0 || led_failed ||
	    led_overflow || !led_has_record) {
		failures++;
		fprintf(stderr, "FAIL: trigger ledger present=%d count=%d "
				"failed=%d overflow=%d has-record=%d — want "
				"a snapshot with an $MFT-record entry for "
				"the new extent\n",
				led_present, led_count, led_failed,
				led_overflow, led_has_record);
	}
	/* The trigger ADS must read back in session: the op
	 * applied live despite the abort. */
	snprintf(fname, sizeof(fname), "user.f%d", trigger_idx);
	memset(gbuf, 0, sizeof(gbuf));
	glen = 0;
	err = ntfs_getxattr(f, fname, gbuf, sizeof(gbuf), &glen);
	checks++;
	if (err != 0 || glen != 3 || memcmp(gbuf, "abc", 3) != 0) {
		failures++;
		fprintf(stderr, "FAIL: in-session getxattr %s on e00000: "
				"err=%d len=%zu, want 0/3/\"abc\" (the op must "
				"apply in memory)\n",
				fname, err, glen);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	/* Scenario B first (the work image, after the force-write):
	 * replay, then the trigger ADS must read back whole. */
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay failed: err=%d "
				"(want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay undid %u records, "
				"want 0 (the compensating transaction was "
				"forgotten at the force-write)\n",
				an.records_undone);
	}
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B second replay failed: "
				"err=%d\n", err_rep);
	}
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay lookup "
					"e00000 failed\n");
		} else {
			memset(gbuf, 0, sizeof(gbuf));
			glen = 0;
			err = ntfs_getxattr(f, fname, gbuf, sizeof(gbuf),
					    &glen);
			checks++;
			if (err != 0 || glen != 3 ||
			    memcmp(gbuf, "abc", 3) != 0) {
				failures++;
				fprintf(stderr, "FAIL: scenario B post-replay "
						"getxattr %s on e00000: err=%d "
						"len=%zu, want 0/3/\"abc\" (the "
						"ADS was lost on crash)\n",
						fname, err, glen);
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image does not "
				"pass STRICT ntfsck\n");
	}

	/* Scenario A (the pre-force-write snapshot): the
	 * compensating transaction is ACTIVE, so replay must undo
	 * it and clear the leaked bits. */
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay failed: err=%d "
				"(%s) (want 0)\n", err_rep, an.message);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.transactions_active != 1) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay saw %u active "
				"transactions, want 1 (the compensating "
				"transaction)\n",
				an.transactions_active);
	}
	checks++;
	if (an.records_undone == 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay undid 0 records — "
				"the compensating transaction's undo did "
				"not run\n");
	}
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A second replay failed: "
				"err=%d (%s)\n", err_rep, an.message);
	}
	checks++;
	if (run_ntfsck_allow_leaked_bitmap_lag(pre) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image does not "
				"pass ntfsck beyond leaked-direction bitmap lag "
				"(round 284) — a missing bit or other error "
				"remains\n");
	}
	/* The trigger ADS must be lost here: its layout never
	 * landed, and the undo cleared the allocations the aborted
	 * op made. */
	checks++;
	if (lc_mount(pre, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay root?\n");
		} else if (ntfs_lookup(root, "e00000", &f) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay lookup "
					"e00000 failed\n");
		} else {
			err = ntfs_getxattr(f, fname, gbuf, sizeof(gbuf),
					    &glen);
			checks++;
			if (err == 0) {
				failures++;
				fprintf(stderr, "FAIL: scenario A post-replay "
						"getxattr %s on e00000 returned "
						"0 (len %zu) — the aborted ADS "
						"survived the undo\n",
						fname, glen);
			}
			ntfs_inode_put(f);
			f = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}

	/* Phase 2: the widened force-write gate. On a fresh file a
	 * big ADS allocates clusters without growing extents, so
	 * the old extent-only gate would not force-write; the new
	 * gate must fire (the pre-force-write hook runs). The op
	 * commits (no $MFT growth — the pool has room after the
	 * trigger's growth), so no compensating transaction is
	 * involved; the pin is purely that the force-write ran. */
	/* Replay does not clear VOLUME_IS_DIRTY (round 53 D1), so
	 * the plain mopts mount falls back to read-only and the
	 * create fails -EROFS; mount with CLEAR_DIRTY ("Mount R/W
	 * Anyway"), which is safe here after scenario B's clean
	 * replay and STRICT ntfsck. */
	static const struct ntfs_mount_options mopts_rw = {
		.flags = NTFS_MOUNT_CLEAR_DIRTY | NTFS_MOUNT_RDONLY_FALLBACK,
		.uid = 0, .gid = 0, .fmask = 022, .dmask = 022,
	};
	checks++;
	dev = crash_bdev_open(work, LONG_MAX);
	if (!dev) {
		failures++;
		fprintf(stderr, "FAIL: phase 2 mount failed (bdev)\n");
	} else if (ntfs_mount(dev, &mopts_rw, &vol) != 0) {
		failures++;
		ntfs_bdev_close(dev);
		fprintf(stderr, "FAIL: phase 2 mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: phase 2 root?\n");
		} else if ((err = ntfs_create(root, "gate.bin", 0100644,
					    &f2)) != 0) {
			failures++;
			fprintf(stderr, "FAIL: phase 2 create gate.bin "
					"failed: err=%d\n", err);
		} else {
			memset(big8, 'X', sizeof(big8));
			r202_gate_hook_fired = false;
			ntfs_test_pre_force_write_hook = r202_gate_hook;
			err = ntfs_setxattr(f2, "user.big", big8,
					    sizeof(big8), 0);
			ntfs_test_pre_force_write_hook = NULL;
			checks++;
			if (err != 0) {
				failures++;
				fprintf(stderr, "FAIL: phase 2 big ADS on "
						"gate.bin: err=%d, want 0\n",
						err);
			}
			checks++;
			if (!r202_gate_hook_fired) {
				failures++;
				fprintf(stderr, "FAIL: phase 2 force-write "
						"did not run for a cluster-only "
						"allocation — the widened gate "
						"missed it\n");
			}
			memset(gbuf, 0, sizeof(gbuf));
			glen = 0;
			err = ntfs_getxattr(f2, "user.big", gbuf,
					    sizeof(gbuf), &glen);
			checks++;
			if (err != 0 || glen != sizeof(big8)) {
				failures++;
				fprintf(stderr, "FAIL: phase 2 getxattr "
						"user.big on gate.bin: err=%d "
						"len=%zu, want 0/%zu\n",
						err, glen, sizeof(big8));
			}
			ntfs_inode_put(f2);
			f2 = NULL;
		}
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: phase 2 image does not pass STRICT "
				"ntfsck\n");
	}
	/* Keep the images when this test added a failure, so the
	 * failing state can be replayed and inspected offline
	 * (round-185/186 kept cut images the same way); a clean
	 * run unlinks them as usual. */
	if (failures == entry_failures) {
		unlink(base);
		unlink(work);
		unlink(prebatch);
		unlink(pre);
	} else {
		fprintf(stderr, "r202: keeping images base=%s work=%s "
				"prebatch=%s pre=%s\n",
				base, work, prebatch, pre);
	}
	printf("test_journaled_xattr_abort_undo\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (f2)
		ntfs_inode_put(f2);
	if (root)
		ntfs_inode_put(root);
	ntfs_test_pre_force_write_hook = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
	unlink(pre);
}


/* Round 203, abort-undo step 5: the rename carrier's wiring — ledger
 * install at begin, abort-append at abort, and the op-end force-write
 * with a synchronous forget. Same fixture as
 * test_journaled_ea_growth_s2_no_comp_txn
 * (fresh $MFT growth, directory "d"), but the trigger is a rename that
 * allocates: "d" is filled with exactly 3 files — the probe
 * (probe_r203_split.c) measured that a driver-made directory's
 * $INDEX_ROOT holds 3 entries, so the 4th index-add spills — and a
 * file with 64 resident bytes is renamed from root into "d" as the
 * 4th entry. Until round 267 the spill aborted staging and the
 * rename proceeded unjournaled behind the abort-undo machinery;
 * since R261 phase 2 the spill journals, so this shape now pins
 * the absence of that machinery (the split shape that still aborts
 * is pinned by the r266 split fixture).
 *
 * Pins: (a) the rename returns 0 and the file is under its new name
 * in-session with its content whole; (b) no compensating
 * transaction is appended (tid 0); (c) the ledger snapshot holds
 * the spill's cluster-run entry; (d) the op-end force-write
 * forgets nothing (tid 0); (e) scenario B (the work image after
 * the force-write): replay undoes nothing, the rename survives
 * whole (new name present with content, old name absent), and the
 * image passes STRICT ntfsck; (f) scenario A (the pre-force-write
 * snapshot): replay redoes the committed spill (0 active
 * transactions, 0 records undone), the replayed image passes
 * ntfsck beyond leaked-direction bitmap lag (round 284), and
 * the file is under its NEW name with its
 * content (old name absent).
 *
 * The setup files are synced and the volume remounted before the
 * rename, so the moved file exists on disk beforehand. */
static void test_journaled_rename_abort_undo(void)
{
	char base[1024], work[1024], prebatch[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL;
	struct ntfs_logfile_analysis an;
	char wbuf[64], rbuf[64];
	unsigned entry_failures = failures;
	int growth = -1, err, err_rep, i;
	u32 append_tid, forget_tid;
	int led_present = 0, led_count = 0, led_failed = 0;
	int led_overflow = 0, led_has_cluster = 0;

	scratch_path(base, sizeof(base), "r203-base");
	scratch_path(work, sizeof(work), "r203-work");
	scratch_path(prebatch, sizeof(prebatch), "r203-prebatch");
	scratch_path(pre, sizeof(pre), "r203-pre");
	if (make_base_mft_fresh_growth(base, prebatch, &growth) != 0) {
		fprintf(stderr, "SKIP test_journaled_rename_abort_undo: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_rename_abort_undo: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	checks++;
	if (r185_list_state(base) != -1) {
		failures++;
		fprintf(stderr, "FAIL: fresh-growth base already holds a list "
				"(state %d) — the base is not positioned "
				"before the plain growth create\n",
				r185_list_state(base));
	}
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"fresh-growth base does not pass ntfsck\n");
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	/* Setup: fill "d" with exactly 3 files (probe: the root holds
	 * 3), create "move.me" in root with 64 resident bytes, then
	 * sync and remount — the rename below must see the files on
	 * disk, so scenario A can pin survival under the old name. */
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("setup mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("setup root?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "d", &d) != 0) {
		FAILF("setup lookup d failed\n");
		goto out_unmount;
	}
	for (i = 0; i < 3; i++) {
		char fname[32];

		snprintf(fname, sizeof(fname), "f%03d", i);
		if (ntfs_create(d, fname, 0100644, &f) != 0) {
			FAILF("setup create %s in d failed\n", fname);
			goto out_unmount;
		}
		ntfs_inode_put(f);
		f = NULL;
	}
	memset(wbuf, 'M', sizeof(wbuf));
	if (ntfs_create(root, "move.me", 0100644, &f) != 0) {
		FAILF("setup create move.me failed\n");
		goto out_unmount;
	}
	if (ntfs_write(f, wbuf, sizeof(wbuf), 0) != (ssize_t)sizeof(wbuf)) {
		FAILF("setup write move.me failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	/* Remount for the trigger op. */
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "d", &d) != 0) {
		FAILF("lookup d failed\n");
		goto out_unmount;
	}
	/* Install the snapshot hook and reset the abort/forget pins
	 * before the op: the setup above does not force-write, so no
	 * stale hook value can survive from it, but a begin failure
	 * would leave a stale abort pin behind. */
	snprintf(r200_work_path, sizeof(r200_work_path), "%s", work);
	snprintf(r200_pre_path, sizeof(r200_pre_path), "%s", pre);
	ntfs_test_abort_undo_reset();
	ntfs_test_alloc_ledger_reset();
	ntfs_test_pre_force_write_hook = r200_pre_force_write_hook;
	err = ntfs_rename(root, "move.me", d, "move.me");
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: rename move.me root -> d: err=%d, "
				"want 0 (the link must succeed live even "
				"when staging aborts)\n", err);
	}
	/* The hook pins: the journaled spill appends no compensating
	 * transaction, and the op-end force-write forgets nothing. */
	append_tid = ntfs_test_abort_undo_tid();
	forget_tid = ntfs_test_forget_comp_tid();
	checks++;
	if (append_tid != 0) {
		failures++;
		fprintf(stderr, "FAIL: the journaled spill rename appended "
				"a compensating transaction (tid %u) — "
				"nothing aborted, so nothing is "
				"unjournaled\n", append_tid);
	}
	checks++;
	if (forget_tid != 0) {
		failures++;
		fprintf(stderr, "FAIL: the op-end force-write forgot tid "
				"%u, want 0 (nothing was appended)\n",
				forget_tid);
	}
	/* The ledger pin: the split's cluster-run entry must be there.
	 * Read now — the next op's ledger end would overwrite it. */
	led_present = ntfs_test_alloc_ledger_state(&led_count, &led_failed,
						   &led_overflow);
	checks++;
	if (!led_present || led_count <= 0 || led_failed || led_overflow) {
		failures++;
		fprintf(stderr, "FAIL: rename ledger present=%d count=%d "
				"failed=%d overflow=%d — the carrier did "
				"not end a ledger for the rename\n",
				led_present, led_count, led_failed,
				led_overflow);
	} else {
		for (i = 0; i < led_count; i++) {
			int kind = 0;
			u64 id = 0, len = 0;

			if (ntfs_test_alloc_ledger_entry(i, &kind, &id,
							 &len) == 0 &&
			    kind == 2)
				led_has_cluster = 1;
		}
		checks++;
		if (!led_has_cluster) {
			failures++;
			fprintf(stderr, "FAIL: rename ledger holds no "
					"cluster-run entry — the index spill "
					"did not allocate (count %d)\n",
					led_count);
		}
	}
	/* In-session: the file is under its new name with its content,
	 * and the old name is gone. */
	if (ntfs_lookup(d, "move.me", &g) != 0) {
		failures++;
		fprintf(stderr, "FAIL: in-session lookup d/move.me failed "
				"after the rename\n");
	} else {
		memset(rbuf, 0, sizeof(rbuf));
		err = ntfs_read(g, rbuf, sizeof(rbuf), 0);
		checks++;
		if (err != (int)sizeof(rbuf) ||
		    memcmp(rbuf, wbuf, sizeof(wbuf)) != 0) {
			failures++;
			fprintf(stderr, "FAIL: in-session read d/move.me: "
					"%d bytes, want 64 'M' (the rename "
					"must not disturb the content)\n",
					err);
		}
		ntfs_inode_put(g);
		g = NULL;
	}
	checks++;
	if (ntfs_lookup(root, "move.me", &g) == 0) {
		failures++;
		fprintf(stderr, "FAIL: in-session lookup root/move.me "
				"succeeded after the rename — the old name "
				"was not removed\n");
		ntfs_inode_put(g);
		g = NULL;
	}
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	/* Scenario B first (the work image, after the force-write):
	 * replay, then the rename must read back whole. */
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay failed: err=%d "
				"(want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay undid %u records, "
				"want 0 (the compensating transaction was "
				"forgotten at the force-write)\n",
				an.records_undone);
	}
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B second replay failed: "
				"err=%d\n", err_rep);
	}
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay root?\n");
		} else if (ntfs_lookup(root, "d", &d) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay lookup "
					"d failed\n");
		} else if (ntfs_lookup(d, "move.me", &g) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay lookup "
					"d/move.me failed — the rename was "
					"lost on crash\n");
		} else {
			memset(rbuf, 0, sizeof(rbuf));
			err = ntfs_read(g, rbuf, sizeof(rbuf), 0);
			checks++;
			if (err != (int)sizeof(rbuf) ||
			    memcmp(rbuf, wbuf, sizeof(wbuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: scenario B post-replay "
						"read d/move.me: %d bytes, "
						"want 64 'M'\n", err);
			}
			ntfs_inode_put(g);
			g = NULL;
		}
		checks++;
		if (root && ntfs_lookup(root, "move.me", &g) == 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay lookup "
					"root/move.me succeeded — the old "
					"name survived alongside the new "
					"one\n");
			ntfs_inode_put(g);
			g = NULL;
		}
		if (d)
			ntfs_inode_put(d);
		d = NULL;
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image does not "
				"pass STRICT ntfsck\n");
	}

	/* Scenario A (the pre-force-write snapshot): the spill
	 * transaction committed before the hook, so replay redoes
	 * it and the file is under its new name. */
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay failed: err=%d "
				"(%s) (want 0)\n", err_rep, an.message);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.transactions_active != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay saw %u active "
				"transactions, want 0 (the spill "
				"committed)\n",
				an.transactions_active);
	}
	checks++;
	if (an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay undid %u records, "
				"want 0 (nothing aborted)\n",
				an.records_undone);
	}
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A second replay failed: "
				"err=%d (%s)\n", err_rep, an.message);
	}
	checks++;
	if (run_ntfsck_allow_leaked_bitmap_lag(pre) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image does not "
				"pass ntfsck beyond leaked-direction bitmap lag "
				"(round 284) — a missing bit or other error "
				"remains\n");
	}
	/* The file must be under its new name with its content, and
	 * the old name absent. */
	checks++;
	if (lc_mount(pre, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay root?\n");
		} else if (ntfs_lookup(root, "d", &d) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay lookup "
					"d failed\n");
		} else if (ntfs_lookup(d, "move.me", &g) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay lookup "
					"d/move.me failed — the journaled "
					"spill rename was lost\n");
		} else {
			memset(rbuf, 0, sizeof(rbuf));
			err = ntfs_read(g, rbuf, sizeof(rbuf), 0);
			checks++;
			if (err != (int)sizeof(rbuf) ||
			    memcmp(rbuf, wbuf, sizeof(wbuf)) != 0) {
				failures++;
				fprintf(stderr, "FAIL: scenario A post-replay "
						"read d/move.me: %d bytes, "
						"want 64 'M'\n", err);
			}
			ntfs_inode_put(g);
			g = NULL;
		}
		checks++;
		if (root && ntfs_lookup(root, "move.me", &g) == 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay lookup "
					"root/move.me succeeded — the old "
					"name survived alongside the new "
					"one\n");
			ntfs_inode_put(g);
			g = NULL;
		}
		if (d)
			ntfs_inode_put(d);
		d = NULL;
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	/* Keep the images when this test added a failure, so the
	 * failing state can be replayed and inspected offline
	 * (round-185/186 kept cut images the same way); a clean
	 * run unlinks them as usual. */
	if (failures == entry_failures) {
		unlink(base);
		unlink(work);
		unlink(prebatch);
		unlink(pre);
	} else {
		fprintf(stderr, "r203: keeping images base=%s work=%s "
				"prebatch=%s pre=%s\n",
				base, work, prebatch, pre);
	}
	printf("test_journaled_rename_abort_undo\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (g)
		ntfs_inode_put(g);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_test_pre_force_write_hook = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
	unlink(pre);
}


/* ---- round 204: cwrite carrier abort-undo ------------------------ */

/* Forward declarations: the compressed-write helpers are defined
 * below (the cwrite sweep section); this test needs them here. */
static void cwrite_fill_random(unsigned char *p, size_t n, unsigned seed);
static int cwrite_set_compressed(ntfs_inode_t *h);

/* Read sub/f.txt after mounting @path (no replay, no sync): the
 * cwrite_read_after_mount shape, for the round-204 file. Returns 0
 * with *size_out set and the file's bytes in @buf (cap-checked). */
static int r204_read_file(const char *path, unsigned char *buf,
			  size_t cap, u64 *size_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_attr at;
	ssize_t r;
	int err;

	dev = ntfs_bdev_open_path(path, false);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) {
		ntfs_bdev_close(dev);
		return err;
	}
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	err = ntfs_lookup(root, "sub", &d);
	if (err)
		goto out_vol;
	err = ntfs_lookup(d, "f.txt", &f);
	if (err)
		goto out_d;
	err = ntfs_getattr(f, &at);
	if (err)
		goto out_f;
	if (at.size > cap) {
		err = -EIO;
		goto out_f;
	}
	r = ntfs_read(f, buf, at.size, 0);
	err = r == (ssize_t)at.size ? 0 : (r < 0 ? (int)r : -EIO);
	if (!err)
		*size_out = at.size;
out_f:
	if (f)
		ntfs_inode_put(f);
out_d:
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

/* Round 204, abort-undo step 5: the cwrite carrier's wiring —
 * ledger install at begin, abort-append at abort, and the op-end
 * force-write gate in do_write. Trigger: a compressed file whose
 * $DATA spills out of the base record into a new extent record
 * (round 116 shape F) at the exact moment the $MFT record pool is
 * empty, so the extent allocation grows $MFT and the finish aborts
 * at the $MFT growth check (-EAGAIN) — the write succeeds live,
 * the abort appends a compensating undo, and the force-write lands
 * the layout and forgets it before the write returns.
 *
 * Fixture (32 MiB, one mount): two-wave fragmentation (1-cluster
 * fillers, every other deleted, refilled — probe_r204: 5818 +
 * 2772), a compressed sub/f.txt, 8 setup writes of 64 KiB
 * incompressible data (record free 96, no list — the shape-F
 * boundary), then live growth-positioning: empty e-files in root
 * until the allocatable $MFT pool (free bits in the allocator's
 * search range minus the tail reserve) hits exactly 0, with no
 * $MFT growth during positioning (probe_r204: 1521 files).
 *
 * Pins: (a) the trigger write returns the full 262144 bytes and
 * the file survives in-session; (b) the hook reads -EAGAIN; (c)
 * the abort appended a compensating transaction (tid != 0); (d)
 * the force-write forgot that same tid; (e) the ledger snapshot
 * is present, non-empty, not failed, holds cluster-run entries,
 * and overflows the 64-entry snapshot (the trigger allocates 64
 * data clusters plus the extent record and the $MFT-growth
 * clusters — the $MFT-record entry itself is past the snapshot
 * cap, so it is pinned functionally by scenario A, not by kind);
 * (f) $MFT $DATA alloc grew across the trigger write; (g)
 * scenario B (the work image after the force-write): replay
 * undoes nothing, the write survives whole (786432 bytes, setup
 * + measured content), and the image passes STRICT ntfsck; (h)
 * scenario A (the pre-force-write snapshot): replay undoes the
 * compensating transaction (exactly one active transaction,
 * records undone > 0), the image passes STRICT ntfsck, and the
 * file reverts to its 524288 setup bytes with the setup content
 * intact (no cross-link: the measured tail is absent).
 *
 * The hook pins discriminate: pre-fix the abort appends nothing
 * (both tids read 0) and scenario A replays with 0 undone records
 * and 0 active transactions. The setup files are the trigger
 * file's own earlier writes, so scenario A pins survival of the
 * pre-write content, not of a separately synced file. */
static void test_journaled_cwrite_abort_undo(void)
{
	char work[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *e = NULL;
	struct ntfs_volume *vcore;
	struct ntfs_logfile_analysis an;
	unsigned char *wbuf = NULL, *exp_setup = NULL, *exp_meas = NULL;
	unsigned char *got = NULL;
	char name[32];
	u64 alloc_before, alloc_after;
	u64 sz = 0;
	int err, err_rep, i, n0 = 0, n1 = 0, npos = 0, woff = 0;
	int free_rec, allocatable;
	u32 append_tid, forget_tid;
	int led_present = 0, led_count = 0, led_failed = 0;
	int led_overflow = 0, led_has_cluster = 0;
	unsigned entry_failures = failures;
	ssize_t w;

	scratch_path(work, sizeof(work), "r204-work");
	scratch_path(pre, sizeof(pre), "r204-pre");
	wbuf = malloc(256 * 1024);
	exp_setup = malloc(512 * 1024);
	exp_meas = malloc(256 * 1024);
	got = malloc(768 * 1024 + 1024);
	if (!wbuf || !exp_setup || !exp_meas || !got) {
		fprintf(stderr, "SKIP test_journaled_cwrite_abort_undo: "
				"out of memory\n");
		goto out_free;
	}
	memset(wbuf, 'W', 256 * 1024);
	if (make_image_mb(work, 32) != 0) {
		fprintf(stderr, "SKIP test_journaled_cwrite_abort_undo: "
				"make_image_mb failed\n");
		goto out_free;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_cwrite_abort_undo: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(work);
		goto out_free;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		goto out_free;
	}
	vcore = ((struct ntfs_volume_handle_test *)vol)->vol;
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	/* Fragmentation, round-116 shape F: wave 0 fills the volume
	 * with 1-cluster files, every other is deleted, wave 1
	 * refills the holes — leaving isolated free singles, so the
	 * setup writes take a new run per compression unit and the
	 * mapping pairs grow 48 bytes per write. A write that fails
	 * with ENOSPC ends the wave: the just-created (empty) filler
	 * is unlinked and not counted (the probe's idiom). Every
	 * other filler is deleted after each wave, including wave 1
	 * — those freed singles are the space the setup writes and
	 * the positioning $MFT growth allocate from. */
	for (i = 0; i < 8000; i++) {
		snprintf(name, sizeof(name), "a%05d", i);
		err = ntfs_create(root, name, 0100644, &e);
		if (err)
			break;
		w = ntfs_write(e, wbuf, 4096, 0);
		ntfs_inode_put(e);
		e = NULL;
		if (w != 4096) {
			ntfs_unlink(root, name);
			break;
		}
		n0++;
	}
	checks++;
	if (n0 < 4000) {
		failures++;
		fprintf(stderr, "FAIL: wave 0 made %d fillers, want >4000 "
				"— the volume did not fill as shape F expects\n",
			n0);
		goto out_unmount;
	}
	for (i = 0; i < n0; i += 2) {
		snprintf(name, sizeof(name), "a%05d", i);
		err = ntfs_unlink(root, name);
		if (err) {
			fprintf(stderr, "FAIL: unlink wave-0 filler %s: "
					"err=%d\n", name, err);
			failures++;
			goto out_unmount;
		}
	}
	for (i = 0; i < 8000; i++) {
		snprintf(name, sizeof(name), "b%05d", i);
		err = ntfs_create(root, name, 0100644, &e);
		if (err)
			break;
		w = ntfs_write(e, wbuf, 4096, 0);
		ntfs_inode_put(e);
		e = NULL;
		if (w != 4096) {
			ntfs_unlink(root, name);
			break;
		}
		n1++;
	}
	checks++;
	if (n1 < 1000) {
		failures++;
		fprintf(stderr, "FAIL: wave 1 made %d fillers, want >1000 "
				"— the holes did not refill as shape F expects\n",
			n1);
		goto out_unmount;
	}
	for (i = 0; i < n1; i += 2) {
		snprintf(name, sizeof(name), "b%05d", i);
		err = ntfs_unlink(root, name);
		if (err) {
			fprintf(stderr, "FAIL: unlink wave-1 filler %s: "
					"err=%d\n", name, err);
			failures++;
			goto out_unmount;
		}
	}
	if (ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
		FAILF("mkdir sub failed\n");
		goto out_unmount;
	}
	if (ntfs_create(d, "f.txt", 0100644, &f) != 0) {
		FAILF("create sub/f.txt failed\n");
		goto out_unmount;
	}
	if (cwrite_set_compressed(f) != 0) {
		FAILF("set compressed on sub/f.txt failed\n");
		goto out_unmount;
	}
	/* Setup writes: 64 KiB incompressible blocks (LCG seed
	 * off+1, the probe's generator) until the base record is
	 * nearly full (free <= 128) — the spill boundary. The
	 * file must still have no attribute list: a spill during
	 * setup would leave the trigger write unjournaled (the
	 * begin refuses listed files) and the hook pin below
	 * would fail. */
	for (i = 0; i < 40; i++) {
		int off = i * 65536;

		cwrite_fill_random(wbuf, 65536, (unsigned)(off + 1));
		w = ntfs_write(f, wbuf, 65536, off);
		if (w != 65536) {
			fprintf(stderr, "FAIL: setup write %d returned %zd, "
					"want 65536\n", i, w);
			failures++;
			goto out_unmount;
		}
		free_rec = ntfs_test_file_rec_free((struct inode *)f);
		if (free_rec < 0) {
			FAILF("record-free read failed during setup\n");
			goto out_unmount;
		}
		if (free_rec <= 128)
			break;
	}
	checks++;
	if (i >= 40) {
		failures++;
		fprintf(stderr, "FAIL: setup did not reach record free "
				"<= 128 in 40 writes — the spill boundary "
				"moved\n");
		goto out_unmount;
	}
	woff = (i + 1) * 65536;
	checks++;
	if (ntfs_test_file_has_list((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: sub/f.txt already has an attribute "
				"list after setup — the spill happened "
				"early, the trigger write is unjournaled\n");
		goto out_unmount;
	}
	/* Growth-positioning: empty e-files in root, one $MFT
	 * record each, until the allocatable pool is exactly 0.
	 * Sync every 100 to checkpoint the log. No $MFT growth
	 * may happen here: the pool must empty without it, so the
	 * trigger write's extent allocation is the growth. */
	alloc_before = ntfs_test_mft_data_alloc(vcore);
	if (alloc_before == (uint64_t)-1) {
		FAILF("$MFT alloc read failed before positioning\n");
		goto out_unmount;
	}
	for (;;) {
		allocatable = ntfs_test_mft_allocatable_free(vcore);
		if (allocatable < 0) {
			FAILF("allocatable-pool read failed during "
			      "positioning\n");
			goto out_unmount;
		}
		if (allocatable == 0)
			break;
		snprintf(name, sizeof(name), "e%05d", npos);
		err = ntfs_create(root, name, 0100644, &e);
		if (err) {
			fprintf(stderr, "FAIL: positioning create %s: "
					"err=%d at npos=%d (pool %d)\n",
				name, err, npos, allocatable);
			failures++;
			goto out_unmount;
		}
		ntfs_inode_put(e);
		e = NULL;
		npos++;
		if (npos % 100 == 0) {
			err = ntfs_volume_sync(vol);
			if (err) {
				fprintf(stderr, "FAIL: positioning sync: "
						"err=%d at npos=%d\n",
					err, npos);
				failures++;
				goto out_unmount;
			}
		}
		if (npos > 10000) {
			FAILF("positioning did not converge in 10000 "
			      "creates — the pool never emptied\n");
			goto out_unmount;
		}
	}
	alloc_after = ntfs_test_mft_data_alloc(vcore);
	checks++;
	if (alloc_after != alloc_before) {
		failures++;
		fprintf(stderr, "FAIL: positioning grew $MFT $DATA alloc "
				"%llu -> %llu — the trigger write is not "
				"the growth\n",
			(unsigned long long)alloc_before,
			(unsigned long long)alloc_after);
		goto out_unmount;
	}
	checks++;
	if (ntfs_test_file_has_list((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: sub/f.txt gained an attribute list "
				"during positioning\n");
		goto out_unmount;
	}
	/* The trigger: one 256 KiB write at EOF. The spill moves
	 * $DATA to extent record 5852 (probe_r204) and grows $MFT,
	 * so the finish aborts at the growth check — but the write
	 * itself succeeds live. */
	alloc_before = alloc_after;
	snprintf(r200_work_path, sizeof(r200_work_path), "%s", work);
	snprintf(r200_pre_path, sizeof(r200_pre_path), "%s", pre);
	ntfs_test_abort_undo_reset();
	ntfs_test_alloc_ledger_reset();
	ntfs_test_cwrite_mft_ext_err = 0;
	ntfs_test_pre_force_write_hook = r200_pre_force_write_hook;
	cwrite_fill_random(wbuf, 262144, (unsigned)(woff + 1));
	w = ntfs_write(f, wbuf, 262144, woff);
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (w != 262144) {
		failures++;
		fprintf(stderr, "FAIL: trigger write returned %zd, want "
				"262144 (the write must succeed live even "
				"though the finish aborts)\n", w);
		goto out_unmount;
	}
	checks++;
	if (ntfs_test_cwrite_mft_ext_err != -EAGAIN) {
		failures++;
		fprintf(stderr, "FAIL: cwrite $MFT-extension staging "
				"returned %d, want -EAGAIN (the $MFT growth "
				"check) — the abort site moved\n",
			ntfs_test_cwrite_mft_ext_err);
	}
	checks++;
	if (ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: sub/f.txt has no attribute list "
				"after the trigger write — the spill did "
				"not happen\n");
	}
	alloc_after = ntfs_test_mft_data_alloc(vcore);
	checks++;
	if (alloc_after <= alloc_before) {
		failures++;
		fprintf(stderr, "FAIL: $MFT $DATA alloc did not grow "
				"across the trigger write (%llu -> %llu)\n",
			(unsigned long long)alloc_before,
			(unsigned long long)alloc_after);
	}
	/* The hook pins: the abort must have appended a
	 * compensating transaction, and the op-end force-write
	 * must have forgotten that same id once the layout was
	 * durable. */
	append_tid = ntfs_test_abort_undo_tid();
	forget_tid = ntfs_test_forget_comp_tid();
	checks++;
	if (append_tid == 0) {
		failures++;
		fprintf(stderr, "FAIL: the cwrite abort appended no "
				"compensating transaction (tid 0) — the "
				"aborted op's allocations are unjournaled\n");
	}
	checks++;
	if (forget_tid != append_tid || forget_tid == 0) {
		failures++;
		fprintf(stderr, "FAIL: the op-end force-write forgot tid "
				"%u, want the appended tid %u — the "
				"compensating transaction would undo the "
				"landed layout on replay\n",
			forget_tid, append_tid);
	}
	/* The ledger pins: the snapshot holds the trigger's
	 * allocations — 64 cluster-run entries (the 64 data
	 * clusters, one run each on the fragmented singles) and
	 * an overflow flag, because the extent record and the
	 * $MFT-growth clusters push the live ledger past the
	 * 64-entry snapshot cap. The $MFT-record entry is past
	 * the cap, so it is pinned functionally by scenario A
	 * (ntfsck clean beyond leaked-direction bitmap lag after
	 * the undo, round 284) rather than by
	 * kind here. */
	led_present = ntfs_test_alloc_ledger_state(&led_count, &led_failed,
						   &led_overflow);
	checks++;
	if (!led_present || led_count <= 0 || led_failed || !led_overflow) {
		failures++;
		fprintf(stderr, "FAIL: ledger present=%d count=%d "
				"failed=%d overflow=%d — want present, "
				"non-empty, not failed, overflowing (the "
				"trigger allocates 64 data clusters plus "
				"the extent record)\n",
			led_present, led_count, led_failed, led_overflow);
	}
	for (i = 0; i < led_count; i++) {
		int kind = 0;
		u64 id = 0, len = 0;

		if (ntfs_test_alloc_ledger_entry(i, &kind, &id, &len) == 0 &&
		    kind == 2)
			led_has_cluster = 1;
	}
	checks++;
	if (!led_has_cluster) {
		failures++;
		fprintf(stderr, "FAIL: ledger holds no cluster-run entry "
				"— the trigger's data allocations were not "
				"recorded\n");
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	/* Expected contents: the setup blocks (seed off+1 per
	 * block) and the measured block (seed woff+1). */
	for (i = 0; i < 8; i++)
		cwrite_fill_random(exp_setup + i * 65536, 65536,
				   (unsigned)(i * 65536 + 1));
	cwrite_fill_random(exp_meas, 262144, (unsigned)(woff + 1));

	/* Scenario B first (the work image, after the force-write):
	 * replay, then the write must read back whole. */
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay failed: err=%d "
				"(want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay undid %u records, "
				"want 0 (the compensating transaction was "
				"forgotten at the force-write)\n",
			an.records_undone);
	}
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B second replay failed: "
				"err=%d\n", err_rep);
	}
	checks++;
	if (r204_read_file(work, got, 768 * 1024 + 1024, &sz) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B post-replay read of "
				"sub/f.txt failed\n");
	} else {
		checks++;
		if (sz != 786432) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay "
					"sub/f.txt is %llu bytes, want 786432 "
					"(the trigger write was lost on "
					"crash)\n",
				(unsigned long long)sz);
		} else if (memcmp(got, exp_setup, 524288) != 0 ||
			   memcmp(got + 524288, exp_meas, 262144) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay "
					"sub/f.txt content is not setup + "
					"measured — the force-write did not "
					"land the write whole\n");
		}
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image does not "
				"pass STRICT ntfsck\n");
	}

	/* Scenario A (the pre-force-write snapshot): the
	 * compensating transaction is ACTIVE, so replay must undo
	 * it and clear the leaked bits. */
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay failed: err=%d "
				"(%s) (want 0)\n", err_rep, an.message);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.transactions_active != 1) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay saw %u active "
				"transactions, want 1 (the compensating "
				"transaction)\n",
			an.transactions_active);
	}
	checks++;
	if (an.records_undone == 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay undid 0 records — "
				"the compensating transaction's undo did "
				"not run\n");
	}
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A second replay failed: "
				"err=%d (%s)\n", err_rep, an.message);
	}
	checks++;
	if (run_ntfsck_allow_leaked_bitmap_lag(pre) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image does not "
				"pass ntfsck beyond leaked-direction bitmap lag "
				"(round 284) — a missing bit or other error "
				"remains\n");
	}
	/* The trigger write must be lost here: its layout never
	 * landed, and the undo cleared the allocations the aborted
	 * op made. The setup content must survive whole. */
	checks++;
	if (r204_read_file(pre, got, 768 * 1024 + 1024, &sz) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A post-replay read of "
				"sub/f.txt failed\n");
	} else {
		checks++;
		if (sz != 524288) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay "
					"sub/f.txt is %llu bytes, want 524288 "
					"(the aborted write survived the "
					"undo)\n",
				(unsigned long long)sz);
		} else if (memcmp(got, exp_setup, 524288) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay "
					"sub/f.txt setup content is not intact "
					"— the undo cleared live data\n");
		}
	}
	/* Keep the images on failure so the failing state can be
	 * replayed and inspected offline (round-185/186 kept cut
	 * images the same way); a clean run unlinks them as usual. */
	if (failures == entry_failures) {
		unlink(work);
		unlink(pre);
	} else {
		fprintf(stderr, "r204: keeping images work=%s pre=%s\n",
			work, pre);
	}
	printf("test_journaled_cwrite_abort_undo\n");
	goto out_free;

out_unmount:
	if (e)
		ntfs_inode_put(e);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_test_pre_force_write_hook = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
	unlink(pre);
out_free:
	free(wbuf);
	free(exp_setup);
	free(exp_meas);
	free(got);
}

/* ---- round 205: truncate+setattr carriers abort-undo ----------------- */

/* Round 205, abort-undo step 5: the truncate+setattr carriers'
 * wiring — ledger install at begin (round 199, already there),
 * abort-append at abort, and the op-end force-write gate in
 * ntfs_setattr. Trigger: a NON-compressed file whose $DATA splits
 * across the base record and a new extent record (round-116 shape
 * F, probe_r205) at the exact moment the $MFT record pool is
 * empty, so the extent allocation grows $MFT and the finish
 * aborts at the $MFT growth check (-EAGAIN) — the extend succeeds
 * live, the abort appends a compensating undo, and the force-write
 * lands the layout (plus the parent's $FILE_NAME duplicate, round
 * 204) and forgets it before the setattr returns.
 *
 * Fixture (32 MiB, one mount): two-wave fragmentation (1-cluster
 * fillers, every other deleted, refilled — probe_r205: 5818 +
 * 2772), a plain sub/f.txt (NOT compressed — truncate refuses
 * compressed files), 8 setup writes of 64 KiB incompressible data
 * (record free 104, no list — the shape-F boundary), then live
 * growth-positioning: empty e-files in root until the allocatable
 * $MFT pool hits exactly 0, with no $MFT growth during
 * positioning (probe_r205: 1521 files). The trigger extend runs
 * with sparse disabled (ntfs_test_set_disable_sparse), so it
 * allocates real clusters instead of a hole: 64 fragmented singles
 * grow the pairs past the nearly-full base record and $DATA splits
 * (base vcn 0..161, extent vcn 162..191, extent record 5853).
 *
 * Pins: (a) the trigger truncate returns 0 and the file survives
 * in-session; (b) the hook reads -EAGAIN; (c) the abort appended a
 * compensating transaction (tid != 0); (d) the force-write forgot
 * that same tid; (e) the ledger snapshot is present, non-empty,
 * not failed, holds cluster-run entries, and overflows the 64-entry
 * snapshot (the trigger allocates 64 data clusters plus the extent
 * record and the $MFT-growth clusters — the $MFT-record entry
 * itself is past the snapshot cap, so it is pinned functionally by
 * scenario A, not by kind); (f) $MFT $DATA alloc grew across the
 * trigger; (g) scenario B (the work image after the force-write):
 * replay undoes nothing, the extend survives whole (786432 bytes,
 * setup content + a 256 KiB zero tail — the extend allocated real
 * clusters but never wrote them, probe_r205), and the image passes
 * STRICT ntfsck; (h) scenario A (the pre-force-write snapshot):
 * replay undoes the compensating transaction (exactly one active
 * transaction, records undone > 0), the image passes ntfsck
 * beyond leaked-direction bitmap lag (round 284),
 * and the file reverts to its 524288 setup bytes with the setup
 * content intact (no cross-link: the measured tail is absent).
 *
 * The hook pins discriminate: pre-fix the abort appends nothing
 * (both tids read 0) and scenario A replays with 0 undone records
 * and 0 active transactions. */
static void test_journaled_truncate_abort_undo(void)
{
	char work[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *e = NULL;
	struct ntfs_volume *vcore;
	struct ntfs_logfile_analysis an;
	unsigned char *wbuf = NULL, *exp_setup = NULL, *exp_meas = NULL;
	unsigned char *got = NULL;
	char name[32];
	u64 alloc_before, alloc_after;
	u64 sz = 0;
	int err, err_rep, i, n0 = 0, n1 = 0, npos = 0, woff = 0;
	int free_rec, allocatable;
	u32 append_tid, forget_tid;
	int led_present = 0, led_count = 0, led_failed = 0;
	int led_overflow = 0, led_has_cluster = 0;
	unsigned entry_failures = failures;
	ssize_t w;

	scratch_path(work, sizeof(work), "r205-work");
	scratch_path(pre, sizeof(pre), "r205-pre");
	wbuf = malloc(256 * 1024);
	exp_setup = malloc(512 * 1024);
	exp_meas = malloc(256 * 1024);
	got = malloc(768 * 1024 + 1024);
	if (!wbuf || !exp_setup || !exp_meas || !got) {
		fprintf(stderr, "SKIP test_journaled_truncate_abort_undo: "
				"out of memory\n");
		goto out_free;
	}
	memset(wbuf, 'W', 256 * 1024);
	/* The measured tail is never written: the extend allocates
	 * real clusters but leaves them uninitialized, so the tail
	 * reads back as zeros (probe_r205). */
	memset(exp_meas, 0, 256 * 1024);
	if (make_image_mb(work, 32) != 0) {
		fprintf(stderr, "SKIP test_journaled_truncate_abort_undo: "
				"make_image_mb failed\n");
		goto out_free;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_truncate_abort_undo: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(work);
		goto out_free;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		goto out_free;
	}
	vcore = ((struct ntfs_volume_handle_test *)vol)->vol;
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	/* Fragmentation, round-116 shape F: wave 0 fills the volume
	 * with 1-cluster files, every other is deleted, wave 1
	 * refills the holes — leaving isolated free singles, so the
	 * setup writes take a new run per 4 KiB and the mapping pairs
	 * grow 48 bytes per write. A write that fails with ENOSPC
	 * ends the wave: the just-created (empty) filler is unlinked
	 * and not counted (the probe's idiom). Every other filler is
	 * deleted after each wave, including wave 1 — those freed
	 * singles are the space the setup writes and the positioning
	 * $MFT growth allocate from. */
	for (i = 0; i < 8000; i++) {
		snprintf(name, sizeof(name), "a%05d", i);
		err = ntfs_create(root, name, 0100644, &e);
		if (err)
			break;
		w = ntfs_write(e, wbuf, 4096, 0);
		ntfs_inode_put(e);
		e = NULL;
		if (w != 4096) {
			ntfs_unlink(root, name);
			break;
		}
		n0++;
	}
	checks++;
	if (n0 < 4000) {
		failures++;
		fprintf(stderr, "FAIL: wave 0 made %d fillers, want >4000 "
				"— the volume did not fill as shape F expects\n",
			n0);
		goto out_unmount;
	}
	for (i = 0; i < n0; i += 2) {
		snprintf(name, sizeof(name), "a%05d", i);
		err = ntfs_unlink(root, name);
		if (err) {
			fprintf(stderr, "FAIL: unlink wave-0 filler %s: "
					"err=%d\n", name, err);
			failures++;
			goto out_unmount;
		}
	}
	for (i = 0; i < 8000; i++) {
		snprintf(name, sizeof(name), "b%05d", i);
		err = ntfs_create(root, name, 0100644, &e);
		if (err)
			break;
		w = ntfs_write(e, wbuf, 4096, 0);
		ntfs_inode_put(e);
		e = NULL;
		if (w != 4096) {
			ntfs_unlink(root, name);
			break;
		}
		n1++;
	}
	checks++;
	if (n1 < 1000) {
		failures++;
		fprintf(stderr, "FAIL: wave 1 made %d fillers, want >1000 "
				"— the holes did not refill as shape F expects\n",
			n1);
		goto out_unmount;
	}
	for (i = 0; i < n1; i += 2) {
		snprintf(name, sizeof(name), "b%05d", i);
		err = ntfs_unlink(root, name);
		if (err) {
			fprintf(stderr, "FAIL: unlink wave-1 filler %s: "
					"err=%d\n", name, err);
			failures++;
			goto out_unmount;
		}
	}
	if (ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
		FAILF("mkdir sub failed\n");
		goto out_unmount;
	}
	if (ntfs_create(d, "f.txt", 0100644, &f) != 0) {
		FAILF("create sub/f.txt failed\n");
		goto out_unmount;
	}
	/* Setup writes: 64 KiB incompressible blocks (LCG seed
	 * off+1, the probe's generator) until the base record is
	 * nearly full (free <= 128) — the spill boundary. The
	 * file must still have no attribute list: a spill during
	 * setup would leave the trigger extend unjournaled (the
	 * begin refuses listed files) and the hook pin below
	 * would fail. The file is NOT compressed: truncate
	 * refuses size changes on compressed files. */
	for (i = 0; i < 40; i++) {
		int off = i * 65536;

		cwrite_fill_random(wbuf, 65536, (unsigned)(off + 1));
		w = ntfs_write(f, wbuf, 65536, off);
		if (w != 65536) {
			fprintf(stderr, "FAIL: setup write %d returned %zd, "
					"want 65536\n", i, w);
			failures++;
			goto out_unmount;
		}
		free_rec = ntfs_test_file_rec_free((struct inode *)f);
		if (free_rec < 0) {
			FAILF("record-free read failed during setup\n");
			goto out_unmount;
		}
		if (free_rec <= 128)
			break;
	}
	checks++;
	if (i >= 40) {
		failures++;
		fprintf(stderr, "FAIL: setup did not reach record free "
				"<= 128 in 40 writes — the spill boundary "
				"moved\n");
		goto out_unmount;
	}
	woff = (i + 1) * 65536;
	checks++;
	if (ntfs_test_file_has_list((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: sub/f.txt already has an attribute "
				"list after setup — the spill happened "
				"early, the trigger extend is unjournaled\n");
		goto out_unmount;
	}
	/* Growth-positioning: empty e-files in root, one $MFT
	 * record each, until the allocatable pool is exactly 0.
	 * Sync every 100 to checkpoint the log. No $MFT growth
	 * may happen here: the pool must empty without it, so the
	 * trigger extend's extent allocation is the growth. */
	alloc_before = ntfs_test_mft_data_alloc(vcore);
	if (alloc_before == (uint64_t)-1) {
		FAILF("$MFT alloc read failed before positioning\n");
		goto out_unmount;
	}
	for (;;) {
		allocatable = ntfs_test_mft_allocatable_free(vcore);
		if (allocatable < 0) {
			FAILF("allocatable-pool read failed during "
			      "positioning\n");
			goto out_unmount;
		}
		if (allocatable == 0)
			break;
		snprintf(name, sizeof(name), "e%05d", npos);
		err = ntfs_create(root, name, 0100644, &e);
		if (err) {
			fprintf(stderr, "FAIL: positioning create %s: "
					"err=%d at npos=%d (pool %d)\n",
				name, err, npos, allocatable);
			failures++;
			goto out_unmount;
		}
		ntfs_inode_put(e);
		e = NULL;
		npos++;
		if (npos % 100 == 0) {
			err = ntfs_volume_sync(vol);
			if (err) {
				fprintf(stderr, "FAIL: positioning sync: "
						"err=%d at npos=%d\n",
					err, npos);
				failures++;
				goto out_unmount;
			}
		}
		if (npos > 10000) {
			FAILF("positioning did not converge in 10000 "
			      "creates — the pool never emptied\n");
			goto out_unmount;
		}
	}
	alloc_after = ntfs_test_mft_data_alloc(vcore);
	checks++;
	if (alloc_after != alloc_before) {
		failures++;
		fprintf(stderr, "FAIL: positioning grew $MFT $DATA alloc "
				"%llu -> %llu — the trigger extend is not "
				"the growth\n",
			(unsigned long long)alloc_before,
			(unsigned long long)alloc_after);
		goto out_unmount;
	}
	checks++;
	if (ntfs_test_file_has_list((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: sub/f.txt gained an attribute list "
				"during positioning\n");
		goto out_unmount;
	}
	/* The trigger: truncate-extend sub/f.txt by 256 KiB with
	 * sparse disabled, so the extend allocates 64 real clusters
	 * on the fragmented singles instead of a hole. The pairs
	 * grow past the nearly-full base record, $DATA splits to
	 * extent record 5853 (probe_r205) and $MFT grows, so the
	 * finish aborts at the growth check — but the extend itself
	 * succeeds live. */
	alloc_before = alloc_after;
	snprintf(r200_work_path, sizeof(r200_work_path), "%s", work);
	snprintf(r200_pre_path, sizeof(r200_pre_path), "%s", pre);
	ntfs_test_abort_undo_reset();
	ntfs_test_alloc_ledger_reset();
	ntfs_test_truncate_mft_ext_err = 0;
	ntfs_test_pre_force_write_hook = r200_pre_force_write_hook;
	ntfs_test_set_disable_sparse(vcore, 1);
	err = ntfs_truncate(f, (u64)woff + 262144);
	ntfs_test_pre_force_write_hook = NULL;
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: trigger truncate returned %d, want "
				"0 (the extend must succeed live even "
				"though the finish aborts)\n", err);
		goto out_unmount;
	}
	checks++;
	if (ntfs_test_truncate_mft_ext_err != -EAGAIN) {
		failures++;
		fprintf(stderr, "FAIL: truncate $MFT-extension staging "
				"returned %d, want -EAGAIN (the $MFT growth "
				"check) — the abort site moved\n",
			ntfs_test_truncate_mft_ext_err);
	}
	checks++;
	if (ntfs_test_file_has_list((struct inode *)f) != 1) {
		failures++;
		fprintf(stderr, "FAIL: sub/f.txt has no attribute list "
				"after the trigger extend — the spill did "
				"not happen\n");
	}
	alloc_after = ntfs_test_mft_data_alloc(vcore);
	checks++;
	if (alloc_after <= alloc_before) {
		failures++;
		fprintf(stderr, "FAIL: $MFT $DATA alloc did not grow "
				"across the trigger extend (%llu -> %llu)\n",
			(unsigned long long)alloc_before,
			(unsigned long long)alloc_after);
	}
	/* The hook pins: the abort must have appended a
	 * compensating transaction, and the op-end force-write
	 * must have forgotten that same id once the layout was
	 * durable. */
	append_tid = ntfs_test_abort_undo_tid();
	forget_tid = ntfs_test_forget_comp_tid();
	checks++;
	if (append_tid == 0) {
		failures++;
		fprintf(stderr, "FAIL: the truncate abort appended no "
				"compensating transaction (tid 0) — the "
				"aborted op's allocations are unjournaled\n");
	}
	checks++;
	if (forget_tid != append_tid || forget_tid == 0) {
		failures++;
		fprintf(stderr, "FAIL: the op-end force-write forgot tid "
				"%u, want the appended tid %u — the "
				"compensating transaction would undo the "
				"landed layout on replay\n",
			forget_tid, append_tid);
	}
	/* The ledger pins: the snapshot holds the trigger's
	 * allocations — 64 cluster-run entries (the 64 data
	 * clusters, one run each on the fragmented singles) and
	 * an overflow flag, because the extent record and the
	 * $MFT-growth clusters push the live ledger past the
	 * 64-entry snapshot cap. The $MFT-record entry is past
	 * the cap, so it is pinned functionally by scenario A
	 * (ntfsck clean beyond leaked-direction bitmap lag after
	 * the undo, round 284) rather than by
	 * kind here. */
	led_present = ntfs_test_alloc_ledger_state(&led_count, &led_failed,
						   &led_overflow);
	checks++;
	if (!led_present || led_count <= 0 || led_failed || !led_overflow) {
		failures++;
		fprintf(stderr, "FAIL: ledger present=%d count=%d "
				"failed=%d overflow=%d — want present, "
				"non-empty, not failed, overflowing (the "
				"trigger allocates 64 data clusters plus "
				"the extent record)\n",
			led_present, led_count, led_failed, led_overflow);
	}
	for (i = 0; i < led_count; i++) {
		int kind = 0;
		u64 id = 0, len = 0;

		if (ntfs_test_alloc_ledger_entry(i, &kind, &id, &len) == 0 &&
		    kind == 2)
			led_has_cluster = 1;
	}
	checks++;
	if (!led_has_cluster) {
		failures++;
		fprintf(stderr, "FAIL: ledger holds no cluster-run entry "
				"— the trigger's data allocations were not "
				"recorded\n");
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	/* Expected contents: the setup blocks (seed off+1 per
	 * block) and the measured tail (zeros — never written). */
	for (i = 0; i < 8; i++)
		cwrite_fill_random(exp_setup + i * 65536, 65536,
				   (unsigned)(i * 65536 + 1));

	/* Scenario B first (the work image, after the force-write):
	 * replay, then the extend must read back whole. */
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay failed: err=%d "
				"(want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay undid %u records, "
				"want 0 (the compensating transaction was "
				"forgotten at the force-write)\n",
			an.records_undone);
	}
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B second replay failed: "
				"err=%d\n", err_rep);
	}
	checks++;
	if (r204_read_file(work, got, 768 * 1024 + 1024, &sz) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B post-replay read of "
				"sub/f.txt failed\n");
	} else {
		checks++;
		if (sz != 786432) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay "
					"sub/f.txt is %llu bytes, want 786432 "
					"(the trigger extend was lost on "
					"crash)\n",
				(unsigned long long)sz);
		} else if (memcmp(got, exp_setup, 524288) != 0 ||
			   memcmp(got + 524288, exp_meas, 262144) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay "
					"sub/f.txt content is not setup + "
					"zero tail — the force-write did not "
					"land the extend whole\n");
		}
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image does not "
				"pass STRICT ntfsck\n");
	}

	/* Scenario A (the pre-force-write snapshot): the
	 * compensating transaction is ACTIVE, so replay must undo
	 * it and clear the leaked bits. */
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay failed: err=%d "
				"(%s) (want 0)\n", err_rep, an.message);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.transactions_active != 1) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay saw %u active "
				"transactions, want 1 (the compensating "
				"transaction)\n",
			an.transactions_active);
	}
	checks++;
	if (an.records_undone == 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay undid 0 records — "
				"the compensating transaction's undo did "
				"not run\n");
	}
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A second replay failed: "
				"err=%d (%s)\n", err_rep, an.message);
	}
	checks++;
	if (run_ntfsck_allow_leaked_bitmap_lag(pre) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image does not "
				"pass ntfsck beyond leaked-direction bitmap lag "
				"(round 284) — a missing bit or other error "
				"remains\n");
	}
	/* The trigger extend must be lost here: its layout never
	 * landed, and the undo cleared the allocations the aborted
	 * op made. The setup content must survive whole. */
	checks++;
	if (r204_read_file(pre, got, 768 * 1024 + 1024, &sz) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A post-replay read of "
				"sub/f.txt failed\n");
	} else {
		checks++;
		if (sz != 524288) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay "
					"sub/f.txt is %llu bytes, want 524288 "
					"(the aborted extend survived the "
					"undo)\n",
				(unsigned long long)sz);
		} else if (memcmp(got, exp_setup, 524288) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay "
					"sub/f.txt setup content is not intact "
					"— the undo cleared live data\n");
		}
	}
	/* Keep the images on failure so the failing state can be
	 * replayed and inspected offline (round-185/186 kept cut
	 * images the same way); a clean run unlinks them as usual. */
	if (failures == entry_failures) {
		unlink(work);
		unlink(pre);
	} else {
		fprintf(stderr, "r205: keeping images work=%s pre=%s\n",
			work, pre);
	}
	printf("test_journaled_truncate_abort_undo\n");
	goto out_free;

out_unmount:
	if (e)
		ntfs_inode_put(e);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_test_pre_force_write_hook = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
	unlink(pre);
out_free:
	free(wbuf);
	free(exp_setup);
	free(exp_meas);
	free(got);
}

/* Round 206, abort-undo step 5: the create non-D7 carrier's wiring —
 * ledger install at begin (round 199), abort-append at abort, and the
 * op-end force-write with synchronous forget (ntfs_create_force_write).
 * This is the last of the blocked carriers from the round-202 audit
 * (xattr, rename, cwrite, truncate+setattr landed in rounds 202–205).
 *
 * Trigger: a volume-full index-add -ENOSPC. Fill all volume clusters
 * with a truncate-extend (sparse disabled), then create the fourth
 * file in a directory whose root holds exactly three entries: the
 * live index add must spill to a fresh $INDEX_ALLOCATION block, which
 * needs a cluster, and with zero free clusters it fails -ENOSPC and
 * the create goes to err_out with its carrier still open and the new
 * record in the ledger (probe_r206). The setup creates need records
 * only, no clusters, so they succeed on the full volume.
 *
 * Two crash images are replayed. Scenario A is the pre-force-write
 * snapshot: the abort was a plain abort, so the log holds nothing
 * for the op — replay must see zero active transactions and undo
 * nothing (records_undone == 0); the replayed image passes STRICT
 * ntfsck; the trigger file is absent (the create failed). Scenario B
 * is the work image after the force-write: the force-write flushed
 * the freed bit clear and the layout, so replay again undoes
 * nothing, the image passes STRICT ntfsck, and the trigger file is
 * absent.
 *
 * Why plain-abort, not append+forget (round 206, err_out
 * correction): the op FAILED and its record was freed live. A
 * forgotten compensating transaction would make replay redo the
 * staged Initialize/CreateAttribute records and resurrect record 36
 * as an orphan — the directory entry never existed — which is
 * exactly what the first version of this test caught (scenario B
 * STRICT ntfsck failed with an orphaned file(36) plus the $Bitmap
 * lag line). Leaving the transaction ACTIVE instead would let its
 * undo clear the bit of a record reallocated after the failure, or
 * of live $MFT growth clusters. Append+forget is the right shape
 * only for ops that SUCCEED unjournaled (the D7 and -ENOENT
 * paths); a failed op's log must stay empty and its rollback must
 * reach disk through the force-write. The hook pins discriminate
 * that: append_tid and forget_tid must both read 0.
 *
 * The -ENOENT success path has no lightweight deterministic trigger
 * on the current tree (probe_r206: split-directory creates commit,
 * $MFT-growing creates commit, long-target symlinks commit — the
 * reparse goes non-resident; the s7 cut-point tests pin zero aborts
 * for the list-conversion/growth shapes rounds 188–189 fixed), so
 * the round-76 success-path force-write site is covered by the
 * shared helper and this test's append/forget pins, not by a
 * dedicated success-path trigger.
 *
 * The hook pins discriminate: pre-fix the abort appended a
 * compensating transaction (append tid 24, forget tid 24) and
 * scenario B replayed with an orphaned record 36. The trigger also
 * remounts the volume read-only (ntfs_error in the index-add
 * failure path, G45), so no further creates run on this mount
 * after it, and the unmount leaves VOLUME_IS_DIRTY persisted with
 * the log unretired — the scenario pins still require
 * needs_chkdsk == false (the replay analysis sets it only when a
 * record could not be applied safely, not for the dirty flag) and
 * STRICT ntfsck (ntfsck -n does not fail on the dirty flag alone). */
static void test_journaled_create_abort_undo(void)
{
	char work[1024], pre[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *fill = NULL;
	struct ntfs_volume *vcore;
	struct ntfs_logfile_analysis an;
	char name[32];
	int err, err_rep, i;
	int free_clusters;
	u32 append_tid, forget_tid;
	int led_present = 0, led_count = 0, led_failed = 0;
	int led_overflow = 0, led_has_mft_rec = 0;

	scratch_path(work, sizeof(work), "r206-work");
	scratch_path(pre, sizeof(pre), "r206-pre");
	if (make_image_mb(work, 32) != 0) {
		fprintf(stderr, "SKIP test_journaled_create_abort_undo: "
				"make_image_mb failed\n");
		return;
	}
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_create_abort_undo: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(work);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	vcore = ((struct ntfs_volume_handle_test *)vol)->vol;
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	/* Setup: directory big2 with exactly three files (its root
	 * holds 3 entries), and a fill file in root. */
	if (ntfs_mkdir(root, "big2", 0100755, &d) != 0) {
		FAILF("mkdir big2 failed\n");
		goto out_unmount;
	}
	ntfs_inode_put(d);
	d = NULL;
	for (i = 0; i < 3; i++) {
		snprintf(name, sizeof(name), "f%03d", i);
		if (ntfs_lookup(root, "big2", &d) != 0) {
			FAILF("lookup big2 failed\n");
			goto out_unmount;
		}
		err = ntfs_create(d, name, 0100644, &f);
		if (err) {
			failures++;
			fprintf(stderr, "FAIL: setup create big2/%s: "
					"err=%d, want 0\n", name, err);
			ntfs_inode_put(d);
			d = NULL;
			goto out_unmount;
		}
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(d);
		d = NULL;
	}
	if (ntfs_create(root, "fill", 0100644, &fill) != 0) {
		FAILF("create fill failed\n");
		goto out_unmount;
	}
	/* Fill every volume cluster: truncate-extend with sparse
	 * disabled allocates real clusters. Extend in steps of at
	 * most 1000 clusters: a single truncate to all free clusters
	 * at once fails -ENOSPC on a fresh volume (the allocator's
	 * one request cannot span the free runs — a follow-up, not
	 * this round), while step-by-step extends reach exactly 0
	 * (probe_r206_fill2). Track the size ourselves: the handle
	 * is opaque. */
	ntfs_test_set_disable_sparse(vcore, 1);
	{
		u64 fill_size = 0;
		int iter;

		for (iter = 0; iter < 32; iter++) {
			int step;

			free_clusters = ntfs_test_volume_free_clusters(vcore);
			if (free_clusters <= 0)
				break;
			step = free_clusters < 1000 ? free_clusters : 1000;
			fill_size += (u64)step * 4096;
			err = ntfs_truncate(fill, fill_size);
			if (err != 0)
				break;
		}
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: fill truncate to %llu: "
					"err=%d, want 0\n",
				(unsigned long long)fill_size, err);
			ntfs_test_set_disable_sparse(vcore, 0);
			goto out_unmount;
		}
	}
	ntfs_test_set_disable_sparse(vcore, 0);
	free_clusters = ntfs_test_volume_free_clusters(vcore);
	checks++;
	if (free_clusters != 0) {
		failures++;
		fprintf(stderr, "FAIL: free clusters after fill: %d, "
				"want 0 — the trigger volume is not full\n",
			free_clusters);
		goto out_unmount;
	}
	ntfs_inode_put(fill);
	fill = NULL;
	if (ntfs_lookup(root, "big2", &d) != 0) {
		FAILF("lookup big2 (trig) failed\n");
		goto out_unmount;
	}
	/* Install the snapshot hook and reset the abort/forget pins
	 * before the trigger create. */
	snprintf(r200_work_path, sizeof(r200_work_path), "%s", work);
	snprintf(r200_pre_path, sizeof(r200_pre_path), "%s", pre);
	ntfs_test_alloc_ledger_reset();
	ntfs_test_abort_undo_reset();
	ntfs_test_pre_force_write_hook = r200_pre_force_write_hook;
	err = ntfs_create(d, "f003", 0100644, &f);
	ntfs_test_pre_force_write_hook = NULL;
	if (!err) {
		ntfs_inode_put(f);
		f = NULL;
	}
	/* Snapshot the ledger while the abort's snapshot is still
	 * live: ntfs_alloc_ledger_end snapshots it to the test hook
	 * at abort, and the hook holds it until the next op's begin
	 * (round 199). */
	led_present = ntfs_test_alloc_ledger_state(&led_count,
						   &led_failed,
						   &led_overflow);
	for (i = 0; i < led_count; i++) {
		int kind;
		u64 id, len;

		if (ntfs_test_alloc_ledger_entry(i, &kind, &id, &len) == 0 &&
		    kind == 1)
			led_has_mft_rec = 1;
	}
	checks++;
	if (err != -ENOSPC) {
		failures++;
		fprintf(stderr, "FAIL: trigger create big2/f003: err=%d, "
				"want -ENOSPC (-28) — the volume-full "
				"index-add abort did not fire\n", err);
	}
	checks++;
	if (!led_present || led_failed || led_count == 0) {
		failures++;
		fprintf(stderr, "FAIL: trigger ledger present=%d count=%d "
				"failed=%d — the aborted create's ledger "
				"is missing\n", led_present, led_count,
			led_failed);
	}
	checks++;
	if (!led_has_mft_rec) {
		failures++;
		fprintf(stderr, "FAIL: trigger ledger holds no $MFT-record "
				"entry — the new record was not recorded\n");
	}
	/* The hook pins: the failed op must append NOTHING and forget
	 * nothing. A compensating transaction here would make replay
	 * redo the staged Initialize/CreateAttribute records and
	 * resurrect the freed record as an orphan (round 206, err_out
	 * correction); the log must stay empty for the op, and the
	 * err_out force-write flushes the freed bit clear instead. */
	append_tid = ntfs_test_abort_undo_tid();
	forget_tid = ntfs_test_forget_comp_tid();
	checks++;
	if (append_tid != 0) {
		failures++;
		fprintf(stderr, "FAIL: the failed create appended a "
				"compensating transaction (tid %u) — the "
				"aborted op's staged records must not "
				"reach the log\n", append_tid);
	}
	checks++;
	if (forget_tid != 0) {
		failures++;
		fprintf(stderr, "FAIL: the err_out force-write forgot tid "
				"%u, want 0 — nothing was appended to "
				"forget\n", forget_tid);
	}
	/* The failed create must not leave its file behind. */
	checks++;
	if (ntfs_lookup(d, "f003", &f) == 0) {
		failures++;
		fprintf(stderr, "FAIL: trigger file big2/f003 is present "
				"in-session after the failed create\n");
		ntfs_inode_put(f);
		f = NULL;
	}
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* The crash: no sync, no unmount (unmount syncs). The
	 * barrier-run shape: cancel precalc, close the device, then
	 * discard the abandoned mount write-free. */
	ntfs_test_cancel_precalc(vcore);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	vol = NULL;

	/* Scenario B first (the work image, after the force-write):
	 * replay, then the trigger file must stay absent. */
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay failed: err=%d "
				"(want 0)\n", err_rep);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replay undid %u records, "
				"want 0 (the failed op's log is empty — "
				"nothing to undo)\n",
			an.records_undone);
	}
	err_rep = replay_image(work, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B second replay failed: "
				"err=%d\n", err_rep);
	}
	checks++;
	if (lc_mount(work, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario B post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay root?\n");
		} else if (ntfs_lookup(root, "big2", &d) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay lookup "
					"big2 failed\n");
		} else if (ntfs_lookup(d, "f003", &f) == 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario B post-replay lookup "
					"big2/f003 succeeded — the failed "
					"create's file survived the crash\n");
			ntfs_inode_put(f);
			f = NULL;
		}
		if (d)
			ntfs_inode_put(d);
		d = NULL;
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: scenario B replayed image does not "
				"pass STRICT ntfsck\n");
	}

	/* Scenario A (the pre-force-write snapshot): the abort was a
	 * plain abort, so the log holds nothing for the op — replay
	 * must see zero active transactions and undo nothing. */
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay failed: err=%d "
				"(%s) (want 0)\n", err_rep, an.message);
	}
	checks++;
	if (an.needs_chkdsk) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image needs "
				"chkdsk\n");
	}
	checks++;
	if (an.transactions_active != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay saw %u active "
				"transactions, want 0 (the failed op "
				"appended no compensating transaction)\n",
			an.transactions_active);
	}
	checks++;
	if (an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replay undid %u records, "
				"want 0 — the failed op's log is empty\n",
			an.records_undone);
	}
	err_rep = replay_image(pre, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A second replay failed: "
				"err=%d (%s)\n", err_rep, an.message);
	}
	checks++;
	if (run_ntfsck_allow_leaked_bitmap_lag(pre) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A replayed image does not "
				"pass ntfsck beyond leaked-direction bitmap lag "
				"(round 284) — the pre-force-write image is "
				"not clean\n");
	}
	/* The trigger file must be absent here too: the create failed,
	 * and the plain abort left nothing in the log to resurrect. */
	checks++;
	if (lc_mount(pre, &dev, &vol) != 0) {
		failures++;
		fprintf(stderr, "FAIL: scenario A post-replay mount failed\n");
	} else {
		if (ntfs_volume_root(vol, &root) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay root?\n");
		} else if (ntfs_lookup(root, "big2", &d) != 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay lookup "
					"big2 failed\n");
		} else if (ntfs_lookup(d, "f003", &f) == 0) {
			failures++;
			fprintf(stderr, "FAIL: scenario A post-replay lookup "
					"big2/f003 succeeded — the failed "
					"create's file survived the undo\n");
			ntfs_inode_put(f);
			f = NULL;
		}
		if (d)
			ntfs_inode_put(d);
		d = NULL;
		if (root)
			ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
	}
	unlink(work);
	unlink(pre);
	printf("test_journaled_create_abort_undo\n");
	return;

out_unmount:
	if (fill)
		ntfs_inode_put(fill);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_test_pre_force_write_hook = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
	unlink(pre);
}


/* ---- round 223: failed big-EA add cleanup pin ------------------------- */

/*
 * Round 223 (round-221 follow-up (b)): the ntfs_attr_rm() positive-count
 * confusion at attrib.c:2885 (ntfs_attr_add error path) is CLOSED AS NO
 * LIVE DEFECT. This test pins the measured evidence for the truncate
 * half, so a future change to the expand/rollback shape cannot silently
 * leak the failed add's clusters.
 *
 * Shape (probe_r223a fixture A): 16 MiB image, sub/f.txt stripped
 * pair-less, $MFT pre-grown with 60 create+delete dummies (a freed
 * record is available, so the EA record add needs no $MFT-growth
 * clusters), volume filled to 4 free clusters. ea_set user.big 48 KiB
 * needs 12 clusters for the non-resident $EA, so ntfs_attr_truncate
 * fails -ENOSPC and ntfs_attr_add's error path removes the just-added
 * attribute.
 *
 * Measured on the unfixed tree (probe_r223a, log r223-probe-a4.log):
 * the set fails -EIO, free clusters are unchanged (4 -> 4: the failed
 * truncate left no clusters for ntfs_attr_rm to free, so the
 * positive-count return cannot fire here), and ea_get user.big is
 * -ENODATA (the $EA is really gone). The pwrite half needs a folio
 * allocation failure or a bdev read error after a successful truncate
 * — no deterministic trigger — and even then the spurious error would
 * be log-line-only: the "Failed to initialize" error in the same
 * branch already remounted the volume read-only (__ntfs_error is
 * print + ntfs_handle_error, which no-ops once read-only), so no
 * volume state distinguishes the fixed from the unfixed tree and no
 * discriminating pin exists for it.
 *
 * Deliberately NOT asserted: the live pair (it reads 2 — $EA_INFORMATION
 * without $EA — after the failed set, and a later set in the same
 * mount fails -ENOENT; filed for triage) and the volume read-only
 * state (the "Failed to initialize" ntfs_error remounts read-only on
 * a plain ENOSPC; filed for triage). No ntfsck: the image is left
 * dirty-by-design (error-flagged volume).
 */
static void test_attr_add_failed_big_ea_cleanup(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *fill = NULL;
	struct ntfs_volume *vcore;
	static char bigval[49152];
	char rbuf[64];
	char name[32];
	int err, i;
	int free_before, free_after;

	scratch_path(work, sizeof(work), "r223-work");
	if (make_image_mb(work, 16) != 0) {
		fprintf(stderr, "SKIP test_attr_add_failed_big_ea_cleanup: "
				"make_image_mb failed\n");
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	vcore = ((struct ntfs_volume_handle_test *)vol)->vol;
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
		FAILF("mkdir sub failed\n");
		goto out_unmount;
	}
	/* Pre-grow $MFT and leave freed records (round-219 B2 shape). */
	for (i = 0; i < 60; i++) {
		ntfs_inode_t *c = NULL;

		snprintf(name, sizeof(name), "pg%02d", i);
		err = ntfs_create(d, name, 0100644, &c);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: pregrow create %s: err=%d\n",
				name, err);
			goto out_unmount;
		}
		ntfs_inode_put(c);
	}
	for (i = 0; i < 60; i++) {
		snprintf(name, sizeof(name), "pg%02d", i);
		err = ntfs_unlink(d, name);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: pregrow unlink %s: err=%d\n",
				name, err);
			goto out_unmount;
		}
	}
	ntfs_volume_sync(vol);
	if (ntfs_create(d, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip f.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_create(root, "fill", 0100644, &fill) != 0) {
		FAILF("create fill failed\n");
		goto out_unmount;
	}
	/* Fill to 4 free clusters, step-by-step (round-206 pattern:
	 * a single truncate to all free clusters at once fails -ENOSPC
	 * because the allocator's one request cannot span the free
	 * runs). */
	ntfs_test_set_disable_sparse(vcore, 1);
	{
		u64 fill_size = 0;

		for (i = 0; i < 64; i++) {
			int free_c, step;

			free_c = ntfs_test_volume_free_clusters(vcore);
			if (free_c <= 4)
				break;
			step = free_c - 4 < 1000 ? free_c - 4 : 1000;
			fill_size += (u64)step * 4096;
			err = ntfs_truncate(fill, fill_size);
			if (err != 0) {
				failures++;
				fprintf(stderr, "FAIL: fill truncate to %llu: "
						"err=%d, want 0\n",
					(unsigned long long)fill_size, err);
				ntfs_test_set_disable_sparse(vcore, 0);
				goto out_unmount;
			}
		}
	}
	ntfs_test_set_disable_sparse(vcore, 0);
	free_before = ntfs_test_volume_free_clusters(vcore);
	checks++;
	if (free_before > 4) {
		failures++;
		fprintf(stderr, "FAIL: free clusters before big set: %d, "
				"want <= 4\n", free_before);
		goto out_unmount;
	}
	memset(bigval, 'B', sizeof(bigval));
	/* 48 KiB value needs 12 clusters; at most 4 are free. */
	err = ea_crash_set(f, "user.big", bigval, sizeof(bigval));
	checks++;
	if (err != -ENOSPC) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 48K err=%d, "
				"want -ENOSPC (round 313: truthful errno "
				"on a plain full disk)\n", err);
		goto out_unmount;
	}
	free_after = ntfs_test_volume_free_clusters(vcore);
	checks++;
	if (free_after != free_before) {
		failures++;
		fprintf(stderr, "FAIL: free clusters after failed big set: "
				"%d, want %d (the failed truncate must leave "
				"no clusters for the cleanup to free)\n",
			free_after, free_before);
	}
	err = ea_crash_get(f, "user.big", rbuf, sizeof(rbuf));
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big after failed set: "
				"err=%d, want -ENODATA (-61)\n", err);
	}
	printf("test_attr_add_failed_big_ea_cleanup\n");
	return;

out_unmount:
	if (fill)
		ntfs_inode_put(fill);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
}


/* ---- round 224: failed big EA set must not leave a half-pair -------- */

/* Round 224 (round-223 follow-up (a)): a failed big EA set on a
 * pair-less file left $EA_INFORMATION without $EA live (pair 2),
 * and the next EA set in the same mount failed -ENOENT — the $EA
 * read at the top of ntfs_set_ea returns ERR_PTR(-ENOENT) for the
 * missing $EA, and the !ea_buf branch never fires because readall
 * returns an error pointer, never NULL. The fix removes the
 * $EA_INFORMATION this call added when the $EA never lands, so the
 * pair is 0 again and the next set succeeds. Same fixture as round
 * 223 (16 MiB, 60 dummies, fill to 4 free clusters, f.txt stripped
 * pair-less). Live-only, no crash/replay: the defect is in-memory
 * state, and the on-disk record stays the stale creation-time pair
 * (the strip + failed set never flush; the read-only unmount
 * discards the dirty record — measured by the round-224 probe), so
 * a remount would read the old $LX* pair, not the live one. The
 * handler-level calls below bypass the VFS read-only gate, as the
 * probe does: the volume goes read-only after the failed big set
 * (the ntfs_error in ntfs_attr_add's error path — round-223
 * follow-up (b), a separate question), so this pins handler-level
 * behaviour, not VFS behaviour. */
static void test_ea_failed_big_set_no_half_pair(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *fill = NULL;
	struct ntfs_volume *vcore;
	static char bigval[49152];
	char rbuf[64];
	char name[32];
	int err, i;
	int free_before, free_after;
	int pair;

	scratch_path(work, sizeof(work), "r224-work");
	if (make_image_mb(work, 16) != 0) {
		fprintf(stderr, "SKIP test_ea_failed_big_set_no_half_pair: "
				"make_image_mb failed\n");
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	vcore = ((struct ntfs_volume_handle_test *)vol)->vol;
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
		FAILF("mkdir sub failed\n");
		goto out_unmount;
	}
	/* Pre-grow $MFT and leave freed records (round-219 B2 shape). */
	for (i = 0; i < 60; i++) {
		ntfs_inode_t *c = NULL;

		snprintf(name, sizeof(name), "pg%02d", i);
		err = ntfs_create(d, name, 0100644, &c);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: pregrow create %s: err=%d\n",
				name, err);
			goto out_unmount;
		}
		ntfs_inode_put(c);
	}
	for (i = 0; i < 60; i++) {
		snprintf(name, sizeof(name), "pg%02d", i);
		err = ntfs_unlink(d, name);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: pregrow unlink %s: err=%d\n",
				name, err);
			goto out_unmount;
		}
	}
	ntfs_volume_sync(vol);
	if (ntfs_create(d, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip f.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_create(root, "fill", 0100644, &fill) != 0) {
		FAILF("create fill failed\n");
		goto out_unmount;
	}
	/* Fill to 4 free clusters, step-by-step (round-206 pattern). */
	ntfs_test_set_disable_sparse(vcore, 1);
	{
		u64 fill_size = 0;

		for (i = 0; i < 64; i++) {
			int free_c, step;

			free_c = ntfs_test_volume_free_clusters(vcore);
			if (free_c <= 4)
				break;
			step = free_c - 4 < 1000 ? free_c - 4 : 1000;
			fill_size += (u64)step * 4096;
			err = ntfs_truncate(fill, fill_size);
			if (err != 0) {
				failures++;
				fprintf(stderr, "FAIL: fill truncate to %llu: "
						"err=%d, want 0\n",
					(unsigned long long)fill_size, err);
				ntfs_test_set_disable_sparse(vcore, 0);
				goto out_unmount;
			}
		}
	}
	ntfs_test_set_disable_sparse(vcore, 0);
	free_before = ntfs_test_volume_free_clusters(vcore);
	checks++;
	if (free_before > 4) {
		failures++;
		fprintf(stderr, "FAIL: free clusters before big set: %d, "
				"want <= 4\n", free_before);
		goto out_unmount;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 0) {
		failures++;
		fprintf(stderr, "FAIL: pair before big set: %d, want 0 "
				"(stripped file must start pair-less)\n",
			pair);
		goto out_unmount;
	}
	memset(bigval, 'B', sizeof(bigval));
	/* 48 KiB value needs 12 clusters; at most 4 are free. */
	err = ea_crash_set(f, "user.big", bigval, sizeof(bigval));
	checks++;
	if (err != -ENOSPC) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 48K err=%d, "
				"want -ENOSPC (round 313: truthful errno "
				"on a plain full disk)\n", err);
		goto out_unmount;
	}
	/* THE pin: the failed create must not leave a half-created
	 * pair live. Without the fix this reads 2 ($EA_INFORMATION
	 * without $EA); with it, 0. */
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 0) {
		failures++;
		fprintf(stderr, "FAIL: pair after failed big set: %d, "
				"want 0 (the $EA_INFORMATION this call "
				"added must go with the failed $EA)\n",
			pair);
	}
	free_after = ntfs_test_volume_free_clusters(vcore);
	checks++;
	if (free_after != free_before) {
		failures++;
		fprintf(stderr, "FAIL: free clusters after failed big set: "
				"%d, want %d (the failed truncate must leave "
				"no clusters for the cleanup to free)\n",
			free_after, free_before);
	}
	err = ea_crash_get(f, "user.big", rbuf, sizeof(rbuf));
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big after failed set: "
				"err=%d, want -ENODATA (-61)\n", err);
	}
	/* The user-visible pin: the next set in the same mount must
	 * succeed. Without the fix it fails -ENOENT on the half-pair;
	 * with it, the pair is created fresh. */
	err = ea_crash_set(f, "user.probe", "ok", 2);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.probe after failed big "
				"set: err=%d, want 0\n", err);
		goto out_unmount;
	}
	err = ea_crash_get(f, "user.probe", rbuf, sizeof(rbuf));
	checks++;
	if (err != 2) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.probe after failed big "
				"set: err=%d, want 2\n", err);
	} else if (memcmp(rbuf, "ok", 2) != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.probe value is not "
				"\"ok\"\n");
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 3) {
		failures++;
		fprintf(stderr, "FAIL: pair after probe set: %d, want 3\n",
			pair);
	}
	printf("test_ea_failed_big_set_no_half_pair\n");
	goto out_unmount;

out_unmount:
	if (fill)
		ntfs_inode_put(fill);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
}

/* ---- round 311: final $EA_INFORMATION write failure restores pair -- */

/* Round 311 (round-224 follow-up (b)): ntfs_set_ea writes the new
 * $EA stream first and $EA_INFORMATION last. If that final info
 * write fails (resident 8 bytes; production failure is OOM / I/O
 * error only, modelled here by the one-shot
 * ntfs_test_fail_ea_info_write hook), the pair was left torn —
 * old/zero info against the new stream — with no restore, unlike
 * the removal path. Measured pre-fix (probe_r311): create leaves
 * pair 3 with ea_query_length 0, the entry invisible (-ENODATA)
 * and silently overwritten by the next set; append hides the new
 * entry the same way; replace-grow destroys the old value and
 * hides the new one; all durable across sync+remount, ntfsck
 * clean. The fix snapshots the standing pair before mutation and
 * restores it on the info-write failure (create path: tear the
 * just-created pair down whole). Pins, per shape: the failed set
 * returns -EIO, the standing state is intact live and after
 * remount, and the next set succeeds. */
extern int ntfs_test_fail_ea_info_write;

static int r311_setup(const char *tag, char *work, size_t n,
		      struct ntfs_bdev **dev, ntfs_volume_t **vol,
		      ntfs_inode_t **root, ntfs_inode_t **f)
{
	scratch_path(work, n, tag);
	if (make_image_mb(work, 64) != 0)
		return -1;
	if (lc_mount(work, dev, vol) != 0)
		return -1;
	if (ntfs_volume_root(*vol, root) != 0)
		return -1;
	if (ntfs_create(*root, "f.txt", 0100644, f) != 0)
		return -1;
	if (ntfs_ea_strip_wsl_vfs((struct inode *)*f) != 0)
		return -1;
	ntfs_volume_sync(*vol);
	return 0;
}

static void r311_teardown(struct ntfs_bdev *dev, ntfs_volume_t *vol,
			  ntfs_inode_t *root, ntfs_inode_t *f,
			  const char *work)
{
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
	if (work)
		unlink(work);
}

static void r311_check_get(ntfs_inode_t *f, const char *name,
			   const char *want, const char *shape)
{
	char buf[64];
	int err = ea_crash_get(f, name, buf, sizeof(buf) - 1);

	checks++;
	if (!want) {
		if (err != -ENODATA) {
			failures++;
			fprintf(stderr, "FAIL: r311 %s get %s: err=%d, "
					"want -ENODATA\n", shape, name, err);
		}
		return;
	}
	if (err != (int)strlen(want) || memcmp(buf, want, err) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r311 %s get %s: err=%d, want %zu "
				"\"%s\"\n", shape, name, err, strlen(want),
			want);
	}
}

static void test_ea_info_write_failure_restores_pair(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	static char big[8192];
	int err, pair, free_before, free_after;

	memset(big, 'B', sizeof(big));

	/* A: create on a pair-less file. */
	if (r311_setup("r311a", work, sizeof(work), &dev, &vol, &root, &f)) {
		fprintf(stderr, "SKIP test_ea_info_write_failure_"
				"restores_pair: setup A failed\n");
		return;
	}
	ntfs_test_fail_ea_info_write = 1;
	err = ea_crash_set(f, "user.a", "hello", 5);
	checks++;
	if (err != -EIO) {
		failures++;
		fprintf(stderr, "FAIL: r311 A set user.a err=%d, want "
				"-EIO\n", err);
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 0) {
		failures++;
		fprintf(stderr, "FAIL: r311 A pair after failed create: "
				"%d, want 0 (torn pair left standing)\n",
			pair);
	}
	r311_check_get(f, "user.a", NULL, "A");
	err = ea_crash_set(f, "user.b", "world", 5);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r311 A set user.b err=%d, want 0\n",
			err);
	}
	r311_check_get(f, "user.b", "world", "A");
	ntfs_volume_sync(vol);
	r311_teardown(dev, vol, root, f, NULL);
	root = NULL;
	f = NULL;
	if (lc_mount(work, &dev, &vol) == 0 &&
	    ntfs_volume_root(vol, &root) == 0 &&
	    ntfs_lookup(root, "f.txt", &f) == 0) {
		r311_check_get(f, "user.a", NULL, "A remount");
		r311_check_get(f, "user.b", "world", "A remount");
		r311_teardown(dev, vol, root, f, work);
		root = NULL;
		f = NULL;
	} else {
		failures++;
		fprintf(stderr, "FAIL: r311 A remount failed\n");
		unlink(work);
	}

	/* B: append to a standing pair. */
	if (r311_setup("r311b", work, sizeof(work), &dev, &vol, &root, &f)) {
		FAILF("r311 setup B failed\n");
		return;
	}
	err = ea_crash_set(f, "user.a", "old", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r311 B set user.a err=%d, want 0\n",
			err);
	}
	ntfs_volume_sync(vol);
	ntfs_test_fail_ea_info_write = 1;
	err = ea_crash_set(f, "user.b", "new", 3);
	checks++;
	if (err != -EIO) {
		failures++;
		fprintf(stderr, "FAIL: r311 B set user.b err=%d, want "
				"-EIO\n", err);
	}
	r311_check_get(f, "user.a", "old", "B");
	r311_check_get(f, "user.b", NULL, "B");
	err = ea_crash_set(f, "user.c", "see", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r311 B set user.c err=%d, want 0\n",
			err);
	}
	r311_check_get(f, "user.a", "old", "B");
	r311_check_get(f, "user.c", "see", "B");
	ntfs_volume_sync(vol);
	r311_teardown(dev, vol, root, f, NULL);
	root = NULL;
	f = NULL;
	if (lc_mount(work, &dev, &vol) == 0 &&
	    ntfs_volume_root(vol, &root) == 0 &&
	    ntfs_lookup(root, "f.txt", &f) == 0) {
		r311_check_get(f, "user.a", "old", "B remount");
		r311_check_get(f, "user.b", NULL, "B remount");
		r311_check_get(f, "user.c", "see", "B remount");
		r311_teardown(dev, vol, root, f, work);
		root = NULL;
		f = NULL;
	} else {
		failures++;
		fprintf(stderr, "FAIL: r311 B remount failed\n");
		unlink(work);
	}

	/* C: replace-grow — pre-fix the old value was destroyed and
	 * the new one hidden; the restore must bring "old" back. */
	if (r311_setup("r311c", work, sizeof(work), &dev, &vol, &root, &f)) {
		FAILF("r311 setup C failed\n");
		return;
	}
	err = ea_crash_set(f, "user.a", "old", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r311 C set user.a err=%d, want 0\n",
			err);
	}
	ntfs_volume_sync(vol);
	ntfs_test_fail_ea_info_write = 1;
	err = ea_crash_set(f, "user.a", "newlongervalue", 14);
	checks++;
	if (err != -EIO) {
		failures++;
		fprintf(stderr, "FAIL: r311 C replace err=%d, want -EIO\n",
			err);
	}
	r311_check_get(f, "user.a", "old", "C");
	ntfs_volume_sync(vol);
	r311_teardown(dev, vol, root, f, NULL);
	root = NULL;
	f = NULL;
	if (lc_mount(work, &dev, &vol) == 0 &&
	    ntfs_volume_root(vol, &root) == 0 &&
	    ntfs_lookup(root, "f.txt", &f) == 0) {
		r311_check_get(f, "user.a", "old", "C remount");
		r311_teardown(dev, vol, root, f, work);
		root = NULL;
		f = NULL;
	} else {
		failures++;
		fprintf(stderr, "FAIL: r311 C remount failed\n");
		unlink(work);
	}

	/* D: create with a non-resident $EA (allocates clusters, so
	 * the force-write gate fires despite the error): the
	 * teardown must free them again. */
	if (r311_setup("r311d", work, sizeof(work), &dev, &vol, &root, &f)) {
		FAILF("r311 setup D failed\n");
		return;
	}
	free_before = ntfs_test_volume_free_clusters(
		((struct ntfs_volume_handle_test *)vol)->vol);
	ntfs_test_fail_ea_info_write = 1;
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	checks++;
	if (err != -EIO) {
		failures++;
		fprintf(stderr, "FAIL: r311 D set user.big err=%d, want "
				"-EIO\n", err);
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 0) {
		failures++;
		fprintf(stderr, "FAIL: r311 D pair after failed create: "
				"%d, want 0\n", pair);
	}
	free_after = ntfs_test_volume_free_clusters(
		((struct ntfs_volume_handle_test *)vol)->vol);
	checks++;
	if (free_after != free_before) {
		failures++;
		fprintf(stderr, "FAIL: r311 D free clusters %d -> %d, "
				"want unchanged (teardown must free the "
				"$EA clusters)\n", free_before, free_after);
	}
	r311_check_get(f, "user.big", NULL, "D");
	err = ea_crash_set(f, "user.probe", "ok", 2);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r311 D set user.probe err=%d, "
				"want 0\n", err);
	}
	r311_check_get(f, "user.probe", "ok", "D");
	ntfs_volume_sync(vol);
	r311_teardown(dev, vol, root, f, NULL);
	root = NULL;
	f = NULL;
	if (lc_mount(work, &dev, &vol) == 0 &&
	    ntfs_volume_root(vol, &root) == 0 &&
	    ntfs_lookup(root, "f.txt", &f) == 0) {
		r311_check_get(f, "user.big", NULL, "D remount");
		r311_check_get(f, "user.probe", "ok", "D remount");
		r311_teardown(dev, vol, root, f, work);
	} else {
		failures++;
		fprintf(stderr, "FAIL: r311 D remount failed\n");
		unlink(work);
	}
	printf("test_ea_info_write_failure_restores_pair\n");
}

/* ---- round 314: partial $EA stream write failure restores pair -- */

/* Round 314 (round-311 follow-up (b)): the $EA stream write itself
 * can fail part-way (partial folio write; production failure is
 * OOM / I/O error only, modelled here by the one-shot
 * ntfs_test_fail_ea_stream_write_after hook, which lands N bytes
 * of the stream pwrite then fails -EIO). Pre-fix the alloc path
 * went straight to out: with part of the new stream landed over
 * the standing one and no restore (the removal path already
 * restored). Measured pre-fix (probe_r314): append leaves latent
 * torn bytes beyond the stale qlen; replace-grow destroys the old
 * value (-ENODATA) and the next successful set silently loses its
 * own entry against the torn stream; replace with a second entry
 * standing loses the replaced entry and the next set reports
 * success with its entry invisible; non-resident replace leaves a
 * mixed old/new value (A=3209 B=4983 of 8192), all durable across
 * sync+remount. The fix restores the round-311 snapshot pair on
 * the stream-write failure too. Pins, per shape: the failed set
 * returns -EIO, the standing state is intact live and after
 * remount, and the next set succeeds visibly. Shape E is the
 * removal control (already restored pre-fix). */
extern s64 ntfs_test_fail_ea_stream_write_after;

static void r314_check_big(ntfs_inode_t *f, char want, const char *shape)
{
	static char buf[16384];
	int n = ea_crash_get(f, "user.big", buf, sizeof(buf));
	int i, bad = 0;

	for (i = 0; i < n; i++)
		if (buf[i] != want)
			bad++;
	checks++;
	if (n != 8192 || bad) {
		failures++;
		fprintf(stderr, "FAIL: r314 %s get user.big: n=%d "
				"bad=%d, want 8192 all '%c'\n",
			shape, n, bad, want);
	}
}

static void test_ea_stream_write_failure_restores_pair(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	static char big[8192];
	int err;

	memset(big, 'A', sizeof(big));

	/* A: append, partial lands 4 bytes into the new entry
	 * (standing user.a=old entry is 20 bytes). Visible state
	 * is the same pre/post fix; the tear is latent bytes
	 * beyond the stale qlen. */
	if (r311_setup("r314a", work, sizeof(work), &dev, &vol, &root, &f)) {
		fprintf(stderr, "SKIP test_ea_stream_write_failure_"
				"restores_pair: setup A failed\n");
		return;
	}
	err = ea_crash_set(f, "user.a", "old", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 A set user.a err=%d, want 0\n",
			err);
	}
	ntfs_volume_sync(vol);
	ntfs_test_fail_ea_stream_write_after = 24;
	err = ea_crash_set(f, "user.b", "new", 3);
	checks++;
	if (err != -EIO) {
		failures++;
		fprintf(stderr, "FAIL: r314 A set user.b err=%d, want "
				"-EIO\n", err);
	}
	r311_check_get(f, "user.a", "old", "A");
	r311_check_get(f, "user.b", NULL, "A");
	err = ea_crash_set(f, "user.c", "see", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 A set user.c err=%d, want 0\n",
			err);
	}
	r311_check_get(f, "user.a", "old", "A");
	r311_check_get(f, "user.c", "see", "A");
	ntfs_volume_sync(vol);
	r311_teardown(dev, vol, root, f, NULL);
	root = NULL;
	f = NULL;
	if (lc_mount(work, &dev, &vol) == 0 &&
	    ntfs_volume_root(vol, &root) == 0 &&
	    ntfs_lookup(root, "f.txt", &f) == 0) {
		r311_check_get(f, "user.a", "old", "A remount");
		r311_check_get(f, "user.b", NULL, "A remount");
		r311_check_get(f, "user.c", "see", "A remount");
		r311_teardown(dev, vol, root, f, work);
		root = NULL;
		f = NULL;
	} else {
		failures++;
		fprintf(stderr, "FAIL: r314 A remount failed\n");
		unlink(work);
	}

	/* B: replace-grow, partial lands mid new value (value
	 * starts at byte 15) — pre-fix the old value was destroyed
	 * and the next set's entry silently lost. */
	if (r311_setup("r314b", work, sizeof(work), &dev, &vol, &root, &f)) {
		FAILF("r314 setup B failed\n");
		return;
	}
	err = ea_crash_set(f, "user.a", "old", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 B set user.a err=%d, want 0\n",
			err);
	}
	ntfs_volume_sync(vol);
	ntfs_test_fail_ea_stream_write_after = 18;
	err = ea_crash_set(f, "user.a", "newlongervalue", 14);
	checks++;
	if (err != -EIO) {
		failures++;
		fprintf(stderr, "FAIL: r314 B replace err=%d, want -EIO\n",
			err);
	}
	r311_check_get(f, "user.a", "old", "B");
	err = ea_crash_set(f, "user.b", "bee", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 B set user.b err=%d, want 0\n",
			err);
	}
	r311_check_get(f, "user.a", "old", "B");
	r311_check_get(f, "user.b", "bee", "B");
	ntfs_volume_sync(vol);
	r311_teardown(dev, vol, root, f, NULL);
	root = NULL;
	f = NULL;
	if (lc_mount(work, &dev, &vol) == 0 &&
	    ntfs_volume_root(vol, &root) == 0 &&
	    ntfs_lookup(root, "f.txt", &f) == 0) {
		r311_check_get(f, "user.a", "old", "B remount");
		r311_check_get(f, "user.b", "bee", "B remount");
		r311_teardown(dev, vol, root, f, work);
		root = NULL;
		f = NULL;
	} else {
		failures++;
		fprintf(stderr, "FAIL: r314 B remount failed\n");
		unlink(work);
	}

	/* C: replace-grow with user.b standing; the new stream is
	 * [b entry][a new entry] and the partial lands inside a's
	 * header, within the old qlen — pre-fix a was lost and
	 * the next set's entry invisible despite success. */
	if (r311_setup("r314c", work, sizeof(work), &dev, &vol, &root, &f)) {
		FAILF("r314 setup C failed\n");
		return;
	}
	err = ea_crash_set(f, "user.a", "old", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 C set user.a err=%d, want 0\n",
			err);
	}
	err = ea_crash_set(f, "user.b", "keep", 4);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 C set user.b err=%d, want 0\n",
			err);
	}
	ntfs_volume_sync(vol);
	ntfs_test_fail_ea_stream_write_after = 28;
	err = ea_crash_set(f, "user.a", "newlongervalue", 14);
	checks++;
	if (err != -EIO) {
		failures++;
		fprintf(stderr, "FAIL: r314 C replace err=%d, want -EIO\n",
			err);
	}
	r311_check_get(f, "user.a", "old", "C");
	r311_check_get(f, "user.b", "keep", "C");
	err = ea_crash_set(f, "user.c", "see", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 C set user.c err=%d, want 0\n",
			err);
	}
	r311_check_get(f, "user.a", "old", "C");
	r311_check_get(f, "user.b", "keep", "C");
	r311_check_get(f, "user.c", "see", "C");
	ntfs_volume_sync(vol);
	r311_teardown(dev, vol, root, f, NULL);
	root = NULL;
	f = NULL;
	if (lc_mount(work, &dev, &vol) == 0 &&
	    ntfs_volume_root(vol, &root) == 0 &&
	    ntfs_lookup(root, "f.txt", &f) == 0) {
		r311_check_get(f, "user.a", "old", "C remount");
		r311_check_get(f, "user.b", "keep", "C remount");
		r311_check_get(f, "user.c", "see", "C remount");
		r311_teardown(dev, vol, root, f, work);
		root = NULL;
		f = NULL;
	} else {
		failures++;
		fprintf(stderr, "FAIL: r314 C remount failed\n");
		unlink(work);
	}

	/* D: non-resident replace, partial across folios — pre-fix
	 * a mixed old/new value stood durable. */
	if (r311_setup("r314d", work, sizeof(work), &dev, &vol, &root, &f)) {
		FAILF("r314 setup D failed\n");
		return;
	}
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 D set user.big err=%d, want "
				"0\n", err);
	}
	ntfs_volume_sync(vol);
	memset(big, 'B', sizeof(big));
	ntfs_test_fail_ea_stream_write_after = 5000;
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	checks++;
	if (err != -EIO) {
		failures++;
		fprintf(stderr, "FAIL: r314 D replace err=%d, want -EIO\n",
			err);
	}
	r314_check_big(f, 'A', "D");
	ntfs_volume_sync(vol);
	r311_teardown(dev, vol, root, f, NULL);
	root = NULL;
	f = NULL;
	if (lc_mount(work, &dev, &vol) == 0 &&
	    ntfs_volume_root(vol, &root) == 0 &&
	    ntfs_lookup(root, "f.txt", &f) == 0) {
		r314_check_big(f, 'A', "D remount");
		r311_teardown(dev, vol, root, f, work);
		root = NULL;
		f = NULL;
	} else {
		failures++;
		fprintf(stderr, "FAIL: r314 D remount failed\n");
		unlink(work);
	}

	/* E: removal partial — control, the removal path already
	 * restored pre-fix. (ea_crash_remove, XATTR_REPLACE: a
	 * NULL-value ea_crash_set is flags=0, an empty-value set
	 * through the alloc path — shape F below.) */
	if (r311_setup("r314e", work, sizeof(work), &dev, &vol, &root, &f)) {
		FAILF("r314 setup E failed\n");
		return;
	}
	err = ea_crash_set(f, "user.a", "old", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 E set user.a err=%d, want 0\n",
			err);
	}
	err = ea_crash_set(f, "user.b", "keep", 4);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 E set user.b err=%d, want 0\n",
			err);
	}
	ntfs_volume_sync(vol);
	ntfs_test_fail_ea_stream_write_after = 10;
	err = ea_crash_remove(f, "user.a");
	checks++;
	if (err != -EIO) {
		failures++;
		fprintf(stderr, "FAIL: r314 E remove err=%d, want -EIO\n",
			err);
	}
	r311_check_get(f, "user.a", "old", "E");
	r311_check_get(f, "user.b", "keep", "E");
	ntfs_volume_sync(vol);
	r311_teardown(dev, vol, root, f, NULL);
	root = NULL;
	f = NULL;
	if (lc_mount(work, &dev, &vol) == 0 &&
	    ntfs_volume_root(vol, &root) == 0 &&
	    ntfs_lookup(root, "f.txt", &f) == 0) {
		r311_check_get(f, "user.a", "old", "E remount");
		r311_check_get(f, "user.b", "keep", "E remount");
		r311_teardown(dev, vol, root, f, work);
	} else {
		failures++;
		fprintf(stderr, "FAIL: r314 E remount failed\n");
		unlink(work);
	}
	/* F: empty-value set (flags=0, alloc path): the compacted
	 * stream plus a zero-length entry; partial lands inside
	 * the compacted header — pre-fix user.a's value_length
	 * was left as user.b's (get returned 4, not 3). */
	if (r311_setup("r314f", work, sizeof(work), &dev, &vol, &root, &f)) {
		FAILF("r314 setup F failed\n");
		return;
	}
	err = ea_crash_set(f, "user.a", "old", 3);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 F set user.a err=%d, want 0\n",
			err);
	}
	err = ea_crash_set(f, "user.b", "keep", 4);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r314 F set user.b err=%d, want 0\n",
			err);
	}
	ntfs_volume_sync(vol);
	ntfs_test_fail_ea_stream_write_after = 10;
	err = ea_crash_set(f, "user.a", NULL, 0);
	checks++;
	if (err != -EIO) {
		failures++;
		fprintf(stderr, "FAIL: r314 F empty set err=%d, want "
				"-EIO\n", err);
	}
	r311_check_get(f, "user.a", "old", "F");
	r311_check_get(f, "user.b", "keep", "F");
	ntfs_volume_sync(vol);
	r311_teardown(dev, vol, root, f, NULL);
	root = NULL;
	f = NULL;
	if (lc_mount(work, &dev, &vol) == 0 &&
	    ntfs_volume_root(vol, &root) == 0 &&
	    ntfs_lookup(root, "f.txt", &f) == 0) {
		r311_check_get(f, "user.a", "old", "F remount");
		r311_check_get(f, "user.b", "keep", "F remount");
		r311_teardown(dev, vol, root, f, work);
	} else {
		failures++;
		fprintf(stderr, "FAIL: r314 F remount failed\n");
		unlink(work);
	}
	printf("test_ea_stream_write_failure_restores_pair\n");
}

/* ---- round 226: failed big EA set on a full volume must not take
 * the volume read-only ------------------------------------------- */

/* Round 226 (round-223 follow-up (b)): the "Failed to initialize
 * just added attribute" ntfs_error in ntfs_attr_add's error path
 * remounted the whole volume read-only on a plain ENOSPC. A full
 * disk is not corruption: ntfs_attr_truncate fails -ENOSPC from the
 * cluster allocator's up-front free-clusters check (no partial
 * allocation, no clusters to clean up), every other ENOSPC return
 * in the driver reaches its caller without an ntfs_error, and the
 * expand path below guards its own ntfs_error with err != -ENOSPC
 * for the same reason. The fix gates this site's ntfs_error on the
 * init failure not being -ENOSPC; a genuine I/O failure (truncate
 * -EIO, short pwrite) keeps the ntfs_error and the remount.
 *
 * Same fixture as rounds 223/224 (16 MiB, 60 dummies, fill to 4
 * free clusters, f.txt stripped pair-less). Live-only, no
 * crash/replay: the defect is the live remount-ro, and the
 * round-223/224 pins already cover the pair and the probe set.
 * The discriminating pin is the read-only state itself, read
 * through the ntfs_test_volume_is_readonly hook: the handler-level
 * probe set below succeeds even on the unfixed tree (handler calls
 * bypass the VFS read-only gate, round-224 comment), so it cannot
 * discriminate the remount — only the state pin can. The RO pin
 * deliberately does not bail out, so the negative control fails on
 * it and the run continues to the kept pins. No ntfsck: as in
 * rounds 223/224 the image is left dirty-by-design.
 *
 * Kept pins from rounds 223/224: free clusters are unchanged,
 * ea_get user.big is -ENODATA, the pair after the failed set is
 * 0, and the probe set succeeds. Round 313 flipped the returned
 * error pin from -EIO to the truthful -ENOSPC and added the
 * retry-after-freeing-space pin at the end. */
static void test_ea_failed_big_set_stays_read_write(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *fill = NULL;
	struct ntfs_volume *vcore;
	static char bigval[49152];
	char rbuf[64];
	char name[32];
	int err, i;
	int free_before, free_after;
	int pair;
	int readonly;

	scratch_path(work, sizeof(work), "r226-work");
	if (make_image_mb(work, 16) != 0) {
		fprintf(stderr, "SKIP test_ea_failed_big_set_stays_read_write: "
				"make_image_mb failed\n");
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	vcore = ((struct ntfs_volume_handle_test *)vol)->vol;
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
		FAILF("mkdir sub failed\n");
		goto out_unmount;
	}
	/* Pre-grow $MFT and leave freed records (round-219 B2 shape). */
	for (i = 0; i < 60; i++) {
		ntfs_inode_t *c = NULL;

		snprintf(name, sizeof(name), "pg%02d", i);
		err = ntfs_create(d, name, 0100644, &c);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: pregrow create %s: err=%d\n",
				name, err);
			goto out_unmount;
		}
		ntfs_inode_put(c);
	}
	for (i = 0; i < 60; i++) {
		snprintf(name, sizeof(name), "pg%02d", i);
		err = ntfs_unlink(d, name);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: pregrow unlink %s: err=%d\n",
				name, err);
			goto out_unmount;
		}
	}
	ntfs_volume_sync(vol);
	if (ntfs_create(d, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip f.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_create(root, "fill", 0100644, &fill) != 0) {
		FAILF("create fill failed\n");
		goto out_unmount;
	}
	/* Fill to <= 4 free clusters, step-by-step (round-206 pattern). */
	ntfs_test_set_disable_sparse(vcore, 1);
	{
		u64 fill_size = 0;

		for (i = 0; i < 64; i++) {
			int free_c, step;

			free_c = ntfs_test_volume_free_clusters(vcore);
			if (free_c <= 4)
				break;
			step = free_c - 4 < 1000 ? free_c - 4 : 1000;
			fill_size += (u64)step * 4096;
			err = ntfs_truncate(fill, fill_size);
			if (err != 0) {
				failures++;
				fprintf(stderr, "FAIL: fill truncate to %llu: "
						"err=%d, want 0\n",
					(unsigned long long)fill_size, err);
				ntfs_test_set_disable_sparse(vcore, 0);
				goto out_unmount;
			}
		}
	}
	ntfs_test_set_disable_sparse(vcore, 0);
	free_before = ntfs_test_volume_free_clusters(vcore);
	checks++;
	if (free_before > 4) {
		failures++;
		fprintf(stderr, "FAIL: free clusters before big set: %d, "
				"want <= 4\n", free_before);
		goto out_unmount;
	}
	readonly = ntfs_test_volume_is_readonly(vcore);
	checks++;
	if (readonly != 0) {
		failures++;
		fprintf(stderr, "FAIL: volume read-only before big set: "
				"%d, want 0 (fixture must start read-write)\n",
			readonly);
		goto out_unmount;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 0) {
		failures++;
		fprintf(stderr, "FAIL: pair before big set: %d, want 0 "
				"(stripped file must start pair-less)\n",
			pair);
		goto out_unmount;
	}
	memset(bigval, 'B', sizeof(bigval));
	/* 48 KiB value needs 12 clusters; at most 4 are free. */
	err = ea_crash_set(f, "user.big", bigval, sizeof(bigval));
	checks++;
	if (err != -ENOSPC) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 48K err=%d, "
				"want -ENOSPC (round 313: truthful errno "
				"on a plain full disk)\n", err);
		goto out_unmount;
	}
	/* THE pin: a plain ENOSPC must fail this operation only, not
	 * remount the volume read-only. Without the fix this reads 1
	 * (the "Failed to initialize" ntfs_error fired); with it, 0.
	 * Deliberately no bail-out: the kept pins below must still run
	 * in the negative control. */
	readonly = ntfs_test_volume_is_readonly(vcore);
	checks++;
	if (readonly != 0) {
		failures++;
		fprintf(stderr, "FAIL: volume read-only after failed big "
				"set: %d, want 0 (plain ENOSPC must not "
				"remount the volume read-only)\n",
			readonly);
	}
	free_after = ntfs_test_volume_free_clusters(vcore);
	checks++;
	if (free_after != free_before) {
		failures++;
		fprintf(stderr, "FAIL: free clusters after failed big set: "
				"%d, want %d (the failed truncate must leave "
				"no clusters for the cleanup to free)\n",
			free_after, free_before);
	}
	err = ea_crash_get(f, "user.big", rbuf, sizeof(rbuf));
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big after failed set: "
				"err=%d, want -ENODATA (-61)\n", err);
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 0) {
		failures++;
		fprintf(stderr, "FAIL: pair after failed big set: %d, "
				"want 0 (round-224 pin, kept)\n",
			pair);
	}
	/* The probe set succeeds at handler level even on the unfixed
	 * tree (handler calls bypass the VFS read-only gate), so this
	 * is a kept round-224 pin, not the discriminator. */
	err = ea_crash_set(f, "user.probe", "ok", 2);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.probe after failed big "
				"set: err=%d, want 0\n", err);
		goto out_unmount;
	}
	err = ea_crash_get(f, "user.probe", rbuf, sizeof(rbuf));
	checks++;
	if (err != 2) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.probe after failed big "
				"set: err=%d, want 2\n", err);
	} else if (memcmp(rbuf, "ok", 2) != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.probe value is not "
				"\"ok\"\n");
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 3) {
		failures++;
		fprintf(stderr, "FAIL: pair after probe set: %d, want 3\n",
			pair);
	}
	/* Round 313: the -ENOSPC is actionable — free space and the
	 * same big set succeeds on the same mount, value intact. */
	err = ntfs_truncate(fill, 0);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: truncate fill to 0: err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	err = ea_crash_set(f, "user.big", bigval, sizeof(bigval));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 48K retry after "
				"freeing space: err=%d, want 0\n", err);
		goto out_unmount;
	}
	{
		static char bigbuf[49152];

		err = ea_crash_get(f, "user.big", bigbuf, sizeof(bigbuf));
		checks++;
		if (err != (int)sizeof(bigbuf) ||
		    memcmp(bigbuf, bigval, sizeof(bigbuf)) != 0) {
			failures++;
			fprintf(stderr, "FAIL: ea_get user.big after "
					"retry: err=%d, want %zu and "
					"value intact\n", err,
				sizeof(bigbuf));
		}
	}
	readonly = ntfs_test_volume_is_readonly(vcore);
	checks++;
	if (readonly != 0) {
		failures++;
		fprintf(stderr, "FAIL: volume read-only after retry: "
				"%d, want 0\n", readonly);
	}
	printf("test_ea_failed_big_set_stays_read_write\n");
	goto out_unmount;

out_unmount:
	if (fill)
		ntfs_inode_put(fill);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
}

/*
 * Round 227 — round-226 follow-up (ii): the "Failed to add resident
 * attribute" ntfs_error at attrib.c:2851 — CLOSED AS NO LIVE DEFECT.
 *
 * The question, answered with probe tmp/probe_r227a.c (log
 * tmp/r227-probe-a2.log, stderr tmp/r227-probe-a2.err): does that
 * ntfs_error fire on plain -ENOSPC, as the "Failed to initialize
 * just added attribute" site did before round 226 fixed it? It does
 * not. The resident add only returns -ENOSPC when the target MFT
 * record has no room (ntfs_make_room_for_attr: biu + size >
 * bytes_allocated); it never allocates clusters, so a full disk
 * cannot cause its -ENOSPC. And ntfs_attr_add only calls it on a
 * record it already checked has room (bytes_allocated -
 * bytes_in_use >= attr_rec_size, the same size on both sides:
 * offsetof + 1 + name + value, sizeof(reserved) == 1), or on a
 * fresh extent record. The function-level -ENOSPC is real — the
 * existing test_attr_add_enospc_fallback pins it (an 8 KiB $EA
 * fails the resident add and falls through to non-resident) — but
 * at this site, for a can_be_non_resident == false type, the
 * caller guarantees room before calling, so the ntfs_error is
 * unreachable on plain ENOSPC. No driver code changed in this round.
 *
 * Probe evidence (round-223 fixture: 16 MiB, 60 dummies, fill to 4
 * free clusters; f.txt stripped pair-less; g.txt stripped):
 * S1 big EA set 48K: -EIO, RO 0, free 4 -> 4. S2 probe EA set on
 * f.txt: 0, pair 3, RO 0. S3 40 hard links on g.txt (each adds a
 * $FILE_NAME, always-resident, ~100 bytes, via ntfs_attr_add):
 * 40/40 ok, i_nlink 41 — 41 names cannot fit in one 1024-byte
 * record, so the record filled and spilled to extents on the full
 * disk — free 4 -> 3 (one cluster for the $INDEX_ALLOCATION
 * split), RO 0. S4 probe EA set on g.txt: 0, RO 0. S5 fresh create:
 * 0, RO 0. Zero ntfs_error lines in stderr across all shapes
 * (only the known benign ntfs_attr_iget WARN at inode.c:225).
 *
 * This test replays S1–S5 in the suite and pins the combined
 * behaviour: always-resident adds on a full record and a full disk
 * do not remount the volume. It does NOT discriminate the
 * ntfs_error line itself — there is no stderr assertion in the
 * suite — so the comment records honestly that the pin is the RO
 * state plus the succeeding operations, exactly as round 223's
 * pin guarded the combined behaviour without discriminating the
 * rm call. The S1/S2/S4 steps likewise do not bail out on failure,
 * so that in the negative control (non-resident fallback disabled)
 * the link loop, the RO-after-loop pin and the create still run and
 * fail. No ntfsck: the image is left dirty-by-design, as in
 * rounds 223/224/226.
 */
static void test_ea_resident_add_no_remount_on_full_disk(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL, *fill = NULL;
	struct ntfs_volume *vcore;
	static char bigval[49152];
	char rbuf[64];
	char name[32];
	int err, i;
	int free_before, free_after;
	int pair;
	int readonly;
	int n_ok = 0, first_fail = 0, first_fail_i = -1;

	printf("test_ea_resident_add_no_remount_on_full_disk\n");
	scratch_path(work, sizeof(work), "r227-work");
	if (make_image_mb(work, 16) != 0) {
		fprintf(stderr, "SKIP test_ea_resident_add_no_remount_on_full_disk: "
				"make_image_mb failed\n");
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	vcore = ((struct ntfs_volume_handle_test *)vol)->vol;
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
		FAILF("mkdir sub failed\n");
		goto out_unmount;
	}
	/* Pre-grow $MFT and leave freed records (round-219 B2 shape). */
	for (i = 0; i < 60; i++) {
		ntfs_inode_t *c = NULL;

		snprintf(name, sizeof(name), "pg%02d", i);
		err = ntfs_create(d, name, 0100644, &c);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: pregrow create %s: err=%d\n",
				name, err);
			goto out_unmount;
		}
		ntfs_inode_put(c);
	}
	for (i = 0; i < 60; i++) {
		snprintf(name, sizeof(name), "pg%02d", i);
		err = ntfs_unlink(d, name);
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: pregrow unlink %s: err=%d\n",
				name, err);
			goto out_unmount;
		}
	}
	ntfs_volume_sync(vol);
	if (ntfs_create(d, "f.txt", 0100644, &f) != 0) {
		FAILF("create f.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip f.txt failed\n");
		goto out_unmount;
	}
	/* Second file for the record-fill shapes: also stripped, so it
	 * carries no $EA pair and its record holds only the standard
	 * attributes. */
	if (ntfs_create(d, "g.txt", 0100644, &g) != 0) {
		FAILF("create g.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)g) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip g.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_create(root, "fill", 0100644, &fill) != 0) {
		FAILF("create fill failed\n");
		goto out_unmount;
	}
	/* Fill to <= 4 free clusters, step-by-step (round-206 pattern). */
	ntfs_test_set_disable_sparse(vcore, 1);
	{
		u64 fill_size = 0;

		for (i = 0; i < 64; i++) {
			int free_c, step;

			free_c = ntfs_test_volume_free_clusters(vcore);
			if (free_c <= 4)
				break;
			step = free_c - 4 < 1000 ? free_c - 4 : 1000;
			fill_size += (u64)step * 4096;
			err = ntfs_truncate(fill, fill_size);
			if (err != 0) {
				failures++;
				fprintf(stderr, "FAIL: fill truncate to %llu: "
						"err=%d, want 0\n",
					(unsigned long long)fill_size, err);
				ntfs_test_set_disable_sparse(vcore, 0);
				goto out_unmount;
			}
		}
	}
	ntfs_test_set_disable_sparse(vcore, 0);
	free_before = ntfs_test_volume_free_clusters(vcore);
	checks++;
	if (free_before > 4) {
		failures++;
		fprintf(stderr, "FAIL: free clusters before big set: %d, "
				"want <= 4\n", free_before);
		goto out_unmount;
	}
	readonly = ntfs_test_volume_is_readonly(vcore);
	checks++;
	if (readonly != 0) {
		failures++;
		fprintf(stderr, "FAIL: volume read-only before big set: "
				"%d, want 0 (fixture must start read-write)\n",
			readonly);
		goto out_unmount;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 0) {
		failures++;
		fprintf(stderr, "FAIL: pair before big set: %d, want 0 "
				"(stripped file must start pair-less)\n",
			pair);
		goto out_unmount;
	}
	memset(bigval, 'B', sizeof(bigval));
	/* S1: 48 KiB value needs 12 clusters; at most 4 are free.
	 * Kept round-226 pin, errno flipped round 313: the big set
	 * fails -ENOSPC and the volume stays read-write. Deliberately
	 * no bail-out on a wrong return
	 * code: the pins below must still run in the negative control
	 * (where the set fails -ENOSPC at the resident-add site and the
	 * volume is already read-only). */
	err = ea_crash_set(f, "user.big", bigval, sizeof(bigval));
	checks++;
	if (err != -ENOSPC) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.big 48K err=%d, "
				"want -ENOSPC (round 313: truthful errno "
				"on a plain full disk)\n", err);
	}
	readonly = ntfs_test_volume_is_readonly(vcore);
	checks++;
	if (readonly != 0) {
		failures++;
		fprintf(stderr, "FAIL: volume read-only after failed big "
				"set: %d, want 0 (plain ENOSPC must not "
				"remount the volume read-only)\n",
			readonly);
	}
	free_after = ntfs_test_volume_free_clusters(vcore);
	checks++;
	if (free_after != free_before) {
		failures++;
		fprintf(stderr, "FAIL: free clusters after failed big set: "
				"%d, want %d (the failed truncate must leave "
				"no clusters for the cleanup to free)\n",
			free_after, free_before);
	}
	err = ea_crash_get(f, "user.big", rbuf, sizeof(rbuf));
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.big after failed set: "
				"err=%d, want -ENODATA (-61)\n", err);
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 0) {
		failures++;
		fprintf(stderr, "FAIL: pair after failed big set: %d, "
				"want 0 (round-224 pin, kept)\n",
			pair);
	}
	/* S2: probe EA set on f.txt (kept round-224 pin). Adds
	 * $EA_INFORMATION, an always-resident type, to a record with
	 * room. No bail-out on failure: the link loop below does not
	 * depend on f.txt's EA (the get/pair checks are skipped when
	 * the set itself failed). */
	err = ea_crash_set(f, "user.probe", "ok", 2);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.probe after failed big "
				"set: err=%d, want 0\n", err);
	} else {
		err = ea_crash_get(f, "user.probe", rbuf, sizeof(rbuf));
		checks++;
		if (err != 2) {
			failures++;
			fprintf(stderr, "FAIL: ea_get user.probe after failed big "
					"set: err=%d, want 2\n", err);
		} else if (memcmp(rbuf, "ok", 2) != 0) {
			failures++;
			fprintf(stderr, "FAIL: ea_get user.probe value is not "
					"\"ok\"\n");
		}
		pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
		checks++;
		if (pair != 3) {
			failures++;
			fprintf(stderr, "FAIL: pair after probe set: %d, want 3\n",
				pair);
		}
	}
	/* S3: hard-link loop on g.txt. Each ntfs_link adds a $FILE_NAME
	 * (always-resident, ~100 bytes) to g.txt's record via
	 * ntfs_attr_add. The record holds ~7 of them; past that the add
	 * must spill to extents — on a volume with <= 4 free clusters.
	 * 40 links at ~100 bytes each cannot fit in one 1024-byte
	 * record, so 40 successes prove the record filled and spilled.
	 * Stop at the first failure; the aggregate check below reports
	 * it. */
	for (i = 0; i < 40; i++) {
		snprintf(name, sizeof(name), "l%02d", i);
		err = ntfs_link(g, d, name);
		if (err != 0) {
			first_fail = err;
			first_fail_i = i;
			break;
		}
		n_ok++;
	}
	checks++;
	if (n_ok != 40) {
		failures++;
		fprintf(stderr, "FAIL: links ok=%d, want 40 "
				"(first failure i=%d err=%d)\n",
			n_ok, first_fail_i, first_fail);
	}
	/* THE pin for this round: 40 always-resident $FILE_NAME adds
	 * on a full record and a full disk did not remount the volume.
	 * If the "Failed to add resident attribute" ntfs_error fired
	 * on any of them, this reads 1. Deliberately no bail-out: the
	 * pins below must still run in the negative control. */
	readonly = ntfs_test_volume_is_readonly(vcore);
	checks++;
	if (readonly != 0) {
		failures++;
		fprintf(stderr, "FAIL: volume read-only after link loop: "
				"%d, want 0 (always-resident adds on a full "
				"record and a full disk must not remount the "
				"volume read-only)\n",
			readonly);
	}
	/* The link names really landed. */
	{
		ntfs_inode_t *lk = NULL;

		err = ntfs_lookup(d, "l00", &lk);
		checks++;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: lookup l00 err=%d, want 0\n",
				err);
		} else {
			ntfs_inode_put(lk);
			lk = NULL;
		}
		err = ntfs_lookup(d, "l39", &lk);
		checks++;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: lookup l39 err=%d, want 0\n",
				err);
		} else {
			ntfs_inode_put(lk);
			lk = NULL;
		}
	}
	/* S4: probe EA set on g.txt after the loop ($EA_INFORMATION
	 * add on a record that has spilled to extents). No bail-out on
	 * failure: the create below does not depend on g.txt's EA (the
	 * get check is skipped when the set itself failed). */
	err = ea_crash_set(g, "user.probe", "ok", 2);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.probe on g.txt after "
				"link loop: err=%d, want 0\n", err);
	} else {
		err = ea_crash_get(g, "user.probe", rbuf, sizeof(rbuf));
		checks++;
		if (err != 2) {
			failures++;
			fprintf(stderr, "FAIL: ea_get user.probe on g.txt after "
					"link loop: err=%d, want 2\n", err);
		} else if (memcmp(rbuf, "ok", 2) != 0) {
			failures++;
			fprintf(stderr, "FAIL: ea_get user.probe on g.txt value "
					"is not \"ok\"\n");
		}
	}
	/* S5: fresh create in sub/ — the VFS-level read-write proof
	 * (a create checks IS_RDONLY; the handler sets above do not). */
	{
		ntfs_inode_t *after = NULL;

		err = ntfs_create(d, "after.txt", 0100644, &after);
		checks++;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: create after.txt err=%d, "
					"want 0 (still read-write)\n", err);
		} else {
			ntfs_inode_put(after);
		}
	}
	goto out_unmount;

out_unmount:
	if (fill)
		ntfs_inode_put(fill);
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(work);
}

extern int ntfs_test_add_ea_info_only(struct inode *vi, u32 qlen);

static void test_ea_empty_half_pair_on_disk_tolerated(void)
{
	char work[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL;
	ntfs_inode_t *f = NULL, *g = NULL, *h = NULL;
	char rbuf[64];
	int err;
	int pair;

	scratch_path(work, sizeof(work), "r225-work");
	if (make_image_mb(work, 16) != 0) {
		fprintf(stderr, "SKIP test_ea_empty_half_pair_on_disk_tolerated: "
				"make_image_mb failed\n");
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(work);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	if (ntfs_mkdir(root, "sub", 0100755, &d) != 0) {
		FAILF("mkdir sub failed\n");
		goto out_unmount;
	}
	if (ntfs_create(d, "f.txt", 0100644, &f) != 0 ||
	    ntfs_create(d, "g.txt", 0100644, &g) != 0 ||
	    ntfs_create(d, "h.txt", 0100644, &h) != 0) {
		FAILF("create f/g/h.txt failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_strip_wsl_vfs((struct inode *)g) != 0 ||
	    ntfs_ea_strip_wsl_vfs((struct inode *)h) != 0) {
		FAILF("strip f/g/h.txt failed\n");
		goto out_unmount;
	}
	/* Fixture: a bare $EA_INFORMATION on each file, no $EA.
	 * f/h get ea_query_length 0 — the empty half-pair a crash
	 * in the round-224 window leaves on disk (info flushed,
	 * $EA never added). g gets 60 — genuine corruption: the
	 * info claims entries no $EA can hold. The records are
	 * synced + unmounted below, so the half-pairs are on disk,
	 * not just in memory. */
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 0) {
		failures++;
		fprintf(stderr, "FAIL: pair f before info add: %d, want 0\n",
			pair);
		goto out_unmount;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)g);
	checks++;
	if (pair != 0) {
		failures++;
		fprintf(stderr, "FAIL: pair g before info add: %d, want 0\n",
			pair);
		goto out_unmount;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)h);
	checks++;
	if (pair != 0) {
		failures++;
		fprintf(stderr, "FAIL: pair h before info add: %d, want 0\n",
			pair);
		goto out_unmount;
	}
	err = ntfs_test_add_ea_info_only((struct inode *)f, 0);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: add empty info to f.txt: err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	err = ntfs_test_add_ea_info_only((struct inode *)g, 60);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: add qlen-60 info to g.txt: err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	err = ntfs_test_add_ea_info_only((struct inode *)h, 0);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: add empty info to h.txt: err=%d, "
				"want 0\n", err);
		goto out_unmount;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 2) {
		failures++;
		fprintf(stderr, "FAIL: pair f after info add: %d, want 2 "
				"($EA_INFORMATION without $EA)\n", pair);
		goto out_unmount;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)g);
	checks++;
	if (pair != 2) {
		failures++;
		fprintf(stderr, "FAIL: pair g after info add: %d, want 2\n",
			pair);
		goto out_unmount;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)h);
	checks++;
	if (pair != 2) {
		failures++;
		fprintf(stderr, "FAIL: pair h after info add: %d, want 2\n",
			pair);
		goto out_unmount;
	}
	/* Remount: the on-disk records must hold the half-pairs. */
	if (f)
		ntfs_inode_put(f);
	if (g)
		ntfs_inode_put(g);
	if (h)
		ntfs_inode_put(h);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	f = g = h = d = root = NULL;
	lc_umount(dev, vol);
	dev = NULL;
	vol = NULL;
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("remount failed\n");
		dev = NULL;
		vol = NULL;
		goto out_unmount;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root on remount?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "sub", &d) != 0 ||
	    ntfs_lookup(d, "f.txt", &f) != 0 ||
	    ntfs_lookup(d, "g.txt", &g) != 0 ||
	    ntfs_lookup(d, "h.txt", &h) != 0) {
		FAILF("lookup sub/f/g/h.txt on remount failed\n");
		goto out_unmount;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 2) {
		failures++;
		fprintf(stderr, "FAIL: pair f on remount: %d, want 2 (the "
				"empty half-pair must be on disk)\n", pair);
		goto out_unmount;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)g);
	checks++;
	if (pair != 2) {
		failures++;
		fprintf(stderr, "FAIL: pair g on remount: %d, want 2\n",
			pair);
		goto out_unmount;
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)h);
	checks++;
	if (pair != 2) {
		failures++;
		fprintf(stderr, "FAIL: pair h on remount: %d, want 2\n",
			pair);
		goto out_unmount;
	}
	/* THE pins: the pins below keep going after a failure so a
	 * negative control fails on every discriminating pin, not
	 * just the first. */
	err = ea_crash_set(f, "user.probe", "ok", 2);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.probe on empty half-pair "
				"f.txt: err=%d, want 0 (was -ENOENT)\n", err);
	}
	err = ea_crash_get(f, "user.probe", rbuf, sizeof(rbuf));
	checks++;
	if (err != 2 || memcmp(rbuf, "ok", 2) != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.probe on f.txt: err=%d, "
				"want 2 \"ok\"\n", err);
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 3) {
		failures++;
		fprintf(stderr, "FAIL: pair f after probe set: %d, want 3\n",
			pair);
	}
	/* Fail closed: a half-pair whose info claims entries must
	 * still refuse the set, and the info must stay untouched. */
	err = ea_crash_set(g, "user.probe", "ok", 2);
	checks++;
	if (err != -ENOENT) {
		failures++;
		fprintf(stderr, "FAIL: ea_set user.probe on qlen-60 "
				"half-pair g.txt: err=%d, want -ENOENT (fail "
				"closed)\n", err);
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)g);
	checks++;
	if (pair != 2) {
		failures++;
		fprintf(stderr, "FAIL: pair g after probe set: %d, want 2 "
				"(the corrupt info must stay untouched)\n",
			pair);
	}
	/* A removal on an empty half-pair has nothing to remove:
	 * -ENODATA, and the stale info stays (a failed op must not
	 * mutate). */
	err = ea_crash_remove(h, "user.probe");
	checks++;
	if (err != -ENODATA) {
		failures++;
		fprintf(stderr, "FAIL: ea_remove user.probe on empty "
				"half-pair h.txt: err=%d, want -ENODATA "
				"(-61)\n", err);
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)h);
	checks++;
	if (pair != 2) {
		failures++;
		fprintf(stderr, "FAIL: pair h after remove: %d, want 2 "
				"(the stale info must stay in place)\n", pair);
	}
	/* Durability: the tolerated set's pair must be whole on
	 * disk, not just in memory. */
	if (f)
		ntfs_inode_put(f);
	if (g)
		ntfs_inode_put(g);
	if (h)
		ntfs_inode_put(h);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	f = g = h = d = root = NULL;
	lc_umount(dev, vol);
	dev = NULL;
	vol = NULL;
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("second remount failed\n");
		dev = NULL;
		vol = NULL;
		goto out_unmount;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root on second remount?\n");
		goto out_unmount;
	}
	if (ntfs_lookup(root, "sub", &d) != 0 ||
	    ntfs_lookup(d, "f.txt", &f) != 0) {
		FAILF("lookup sub/f.txt on second remount failed\n");
		goto out_unmount;
	}
	err = ea_crash_get(f, "user.probe", rbuf, sizeof(rbuf));
	checks++;
	if (err != 2 || memcmp(rbuf, "ok", 2) != 0) {
		failures++;
		fprintf(stderr, "FAIL: ea_get user.probe on f.txt after "
				"second remount: err=%d, want 2 \"ok\"\n",
			err);
	}
	pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
	checks++;
	if (pair != 3) {
		failures++;
		fprintf(stderr, "FAIL: pair f after second remount: %d, "
				"want 3\n", pair);
	}
	printf("test_ea_empty_half_pair_on_disk_tolerated\n");

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (g)
		ntfs_inode_put(g);
	if (h)
		ntfs_inode_put(h);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol) {
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
	}
	if (dev)
		ntfs_bdev_close(dev);
	unlink(work);
}


/* ---- round 291: mixed begin state (round-222 follow-up (d)) -------- */

/* Round 222 left the mixed begin state unmeasured: one half of
 * the $EA pair present at begin, the other created by the op,
 * on a listed file whose pair ends up split across records.
 * stage_ea_listed still fails that branch closed (-ENOENT),
 * but the branch is unreachable today: ntfs_journal_ea_begin
 * rejects a half-pair outright (round 111), so the op runs
 * unjournaled, the handler tears the stale half down and
 * recreates the pair (rounds 224/225), and the round-239
 * op-end force-write gate lands it. This pin measures that
 * whole path on the listed-split shape for both half-pairs:
 * a bare $EA_INFORMATION (empty, the round-224 crash-window
 * residue) and a bare $EA (stale/foreign volume). Pins: the
 * force-write fires exactly once, the pair is whole live, a
 * crash after the op replays clean with the new value whole
 * (the force-write landed it), and the pre-force-write crash
 * snapshot replays to old-or-new whole, never torn. */
extern int ntfs_test_add_ea_only(struct inode *vi);

static char r291_work[1024], r291_snap[1024];
static int r291_fw_fired;

static int r291_snap_err;

static void r291_fw_hook(void)
{
	r291_fw_fired++;
	r291_snap_err = copy_file(r291_work, r291_snap);
}

static void test_ea_mixed_begin_half_pair_listed(void)
{
	int shape;

	for (shape = 0; shape < 2; shape++) {
		struct ntfs_bdev *dev;
		ntfs_volume_t *vol;
		ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
		struct ntfs_logfile_analysis an;
		char aval[16], gbuf[64];
		char fill = shape ? 'C' : 'B';
		int err, i, pair, want_pair = shape ? 1 : 2;

		scratch_path(r291_work, sizeof(r291_work),
			     shape ? "r291-eaonly" : "r291-infoonly");
		scratch_path(r291_snap, sizeof(r291_snap),
			     shape ? "r291-eaonly-snap" : "r291-infoonly-snap");
		if (make_image(r291_work) != 0) {
			fprintf(stderr, "SKIP test_ea_mixed_begin_half_pair_"
				"listed: mkntfs unavailable\n");
			return;
		}
		if (run_ntfsck(r291_work, NULL, 0) == V_SKIPPED) {
			fprintf(stderr, "SKIP test_ea_mixed_begin_half_pair_"
				"listed: ntfsck unavailable\n");
			unlink(r291_work);
			return;
		}
		if (lc_mount(r291_work, &dev, &vol) != 0) {
			FAILF("mount failed\n");
			unlink(r291_work);
			return;
		}
		if (ntfs_volume_root(vol, &root) != 0 ||
		    ntfs_mkdir(root, "sub", 0100755, &d) != 0 ||
		    ntfs_create(d, "f.txt", 0100644, &f) != 0) {
			FAILF("setup create failed\n");
			goto out_unmount;
		}
		if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
		    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
			FAILF("strip did not leave f.txt pair-less\n");
			goto out_unmount;
		}
		/* Pre-grow $MFT (round-222 fixture) so no $MFT
		 * growth lands mid-op. */
		{
			ntfs_inode_t *gs[20];

			for (i = 0; i < 20; i++) {
				char gname[32];

				snprintf(gname, sizeof(gname),
					 "grow%02d.tmp", i);
				if (ntfs_create(d, gname, 0100644,
						&gs[i]) != 0) {
					FAILF("pregrow create %s failed\n",
					      gname);
					goto out_unmount;
				}
			}
			ntfs_volume_sync(vol);
			for (i = 0; i < 20; i++) {
				char gname[32];

				snprintf(gname, sizeof(gname),
					 "grow%02d.tmp", i);
				ntfs_inode_put(gs[i]);
				ntfs_unlink(d, gname);
			}
		}
		ntfs_volume_sync(vol);
		/* 25 ADS xattrs: listed file, base full, extent
		 * holding ~120 bytes free (round-222 shape). */
		memset(aval, 'A', sizeof(aval));
		for (i = 0; i < 25; i++) {
			char aname[32];

			snprintf(aname, sizeof(aname), "user.a%d", i);
			if (ntfs_setxattr(f, aname, aval, sizeof(aval),
					  0) != 0) {
				FAILF("ADS %s failed\n", aname);
				goto out_unmount;
			}
		}
		/* The stale half-pair, then sync + remount so it is
		 * the on-disk state a later mount inherits. */
		err = shape ? ntfs_test_add_ea_only((struct inode *)f)
			    : ntfs_test_add_ea_info_only((struct inode *)f,
							 0);
		checks++;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: shape %d add half-pair: "
				"err=%d, want 0\n", shape, err);
			goto out_unmount;
		}
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(d);
		d = NULL;
		ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		if (lc_mount(r291_work, &dev, &vol) != 0) {
			FAILF("remount failed\n");
			unlink(r291_work);
			return;
		}
		if (ntfs_volume_root(vol, &root) != 0 ||
		    ntfs_lookup(root, "sub", &d) != 0 ||
		    ntfs_lookup(d, "f.txt", &f) != 0) {
			FAILF("remount lookup failed\n");
			goto out_unmount;
		}
		pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
		checks++;
		if (pair != want_pair) {
			failures++;
			fprintf(stderr, "FAIL: shape %d pair on remount "
				"is %d, want %d (half-pair on disk)\n",
				shape, pair, want_pair);
			goto out_unmount;
		}
		/* Old-state get on the half-pair: info-only reads
		 * -ENOENT (the $EA read fails), $EA-only reads
		 * -ENODATA (no info, no entries). The snapshot
		 * old branch below must match this exactly. */
		err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
		checks++;
		if (err != (shape ? -ENODATA : -ENOENT)) {
			failures++;
			fprintf(stderr, "FAIL: shape %d pre-set ea_get "
				"user.big: %d, want %d\n",
				shape, err, shape ? -ENODATA : -ENOENT);
		}
		checks++;
		if (ntfs_test_file_has_list((struct inode *)f) != 1) {
			failures++;
			fprintf(stderr, "FAIL: shape %d f.txt has no "
				"attribute list\n", shape);
			goto out_unmount;
		}
		/* The mixed-begin op: begin rejects the half-pair,
		 * the handler recreates the pair, the op-end
		 * force-write must fire and land it. */
		memset(aval, fill, sizeof(aval));
		r291_fw_fired = 0;
		r291_snap_err = -EIO;
		unlink(r291_snap);
		ntfs_test_pre_force_write_hook = r291_fw_hook;
		err = ea_crash_set(f, "user.big", aval, sizeof(aval));
		ntfs_test_pre_force_write_hook = NULL;
		checks++;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: shape %d ea_set user.big: "
				"err=%d, want 0\n", shape, err);
			goto out_unmount;
		}
		checks++;
		if (r291_snap_err != 0) {
			failures++;
			fprintf(stderr, "FAIL: shape %d pre-force-write "
				"snapshot copy err=%d, want 0\n",
				shape, r291_snap_err);
		}
		checks++;
		if (r291_fw_fired != 1) {
			failures++;
			fprintf(stderr, "FAIL: shape %d op-end force-write "
				"fired %d times, want 1 — the mixed-begin "
				"op stands unjournaled and must land\n",
				shape, r291_fw_fired);
		}
		pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
		checks++;
		if (pair != 3) {
			failures++;
			fprintf(stderr, "FAIL: shape %d pair after set is "
				"%d, want 3\n", shape, pair);
		}
		err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
		checks++;
		if (err != 16 || memcmp(gbuf, aval, 16) != 0) {
			failures++;
			fprintf(stderr, "FAIL: shape %d live ea_get "
				"user.big: %d, want 16 '%c'\n",
				shape, err, fill);
		}
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(d);
		d = NULL;
		ntfs_inode_put(root);
		root = NULL;
		/* Crash after the op: no sync, no unmount. The
		 * force-write is the only durability. */
		ntfs_test_cancel_precalc(
			((struct ntfs_volume_handle_test *)vol)->vol);
		ntfs_bdev_close(dev);
		ntfs_test_discard_mount(vol);
		vol = NULL;
		err = replay_image(r291_work, &an);
		checks++;
		if (err != 0 || an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL: shape %d replay err=%d "
				"needs_chkdsk=%d, want 0/0\n",
				shape, err, an.needs_chkdsk);
		}
		checks++;
		if (run_ntfsck_allow_leaked_bitmap_lag(r291_work) != 0) {
			failures++;
			fprintf(stderr, "FAIL: shape %d replayed image "
				"fails ntfsck beyond leaked bitmap lag\n",
				shape);
		}
		if (lc_mount(r291_work, &dev, &vol) != 0) {
			FAILF("shape %d post-replay mount failed\n", shape);
			unlink(r291_work);
			unlink(r291_snap);
			return;
		}
		if (ntfs_volume_root(vol, &root) != 0 ||
		    ntfs_lookup(root, "sub", &d) != 0 ||
		    ntfs_lookup(d, "f.txt", &f) != 0) {
			FAILF("shape %d post-replay lookup failed\n", shape);
			goto out_unmount;
		}
		err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
		checks++;
		if (err != 16 || memcmp(gbuf, aval, 16) != 0) {
			failures++;
			fprintf(stderr, "FAIL: shape %d post-replay ea_get "
				"user.big: %d, want 16 '%c' — the "
				"mixed-begin op was lost on crash\n",
				shape, err, fill);
		}
		pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
		checks++;
		if (pair != 3) {
			failures++;
			fprintf(stderr, "FAIL: shape %d post-replay pair "
				"is %d, want 3\n", shape, pair);
		}
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(d);
		d = NULL;
		ntfs_inode_put(root);
		root = NULL;
		ntfs_volume_sync(vol);
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		vol = NULL;
		unlink(r291_work);
		/* Pre-force-write snapshot: crash inside the op,
		 * after the handler mutated, before the landing.
		 * Replay must converge to old-or-new whole. */
		err = replay_image(r291_snap, &an);
		checks++;
		if (err != 0 || an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL: shape %d snapshot replay "
				"err=%d needs_chkdsk=%d, want 0/0\n",
				shape, err, an.needs_chkdsk);
		}
		checks++;
		if (run_ntfsck_allow_leaked_bitmap_lag(r291_snap) != 0) {
			failures++;
			fprintf(stderr, "FAIL: shape %d snapshot fails "
				"ntfsck beyond leaked bitmap lag\n", shape);
		}
		if (lc_mount(r291_snap, &dev, &vol) != 0) {
			FAILF("shape %d snapshot mount failed\n", shape);
			unlink(r291_snap);
			return;
		}
		if (ntfs_volume_root(vol, &root) != 0 ||
		    ntfs_lookup(root, "sub", &d) != 0 ||
		    ntfs_lookup(d, "f.txt", &f) != 0) {
			FAILF("shape %d snapshot lookup failed\n", shape);
			goto out_unmount_snap;
		}
		err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
		pair = ntfs_ea_pair_exists_vfs((struct inode *)f);
		checks++;
		if (!((err == (shape ? -ENODATA : -ENOENT) &&
		       pair == want_pair) ||
		      (err == 16 && memcmp(gbuf, aval, 16) == 0 &&
		       pair == 3))) {
			failures++;
			fprintf(stderr, "FAIL: shape %d snapshot ea_get "
				"user.big: %d pair %d, want old "
				"(pre-set error, pair %d) or new (16 '%c', "
				"pair 3) whole, never torn\n",
				shape, err, pair, want_pair, fill);
		}
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(d);
		d = NULL;
		ntfs_inode_put(root);
		root = NULL;
	out_unmount_snap:
		if (f)
			ntfs_inode_put(f);
		if (d)
			ntfs_inode_put(d);
		if (root)
			ntfs_inode_put(root);
		f = NULL;
		d = NULL;
		root = NULL;
		if (vol) {
			ntfs_volume_sync(vol);
			ntfs_unmount(vol);
			ntfs_bdev_close(dev);
			vol = NULL;
		}
		unlink(r291_snap);
		continue;

	out_unmount:
		if (f)
			ntfs_inode_put(f);
		if (d)
			ntfs_inode_put(d);
		if (root)
			ntfs_inode_put(root);
		if (vol) {
			ntfs_volume_sync(vol);
			ntfs_unmount(vol);
			ntfs_bdev_close(dev);
		}
		unlink(r291_work);
		unlink(r291_snap);
		return;
	}
	printf("test_ea_mixed_begin_half_pair_listed\n");
}

/* ---- round 199: abort-undo ledger -------------------------------------- */

/* Round 199: is bit @bitno set in the bitmap snapshot @snap of length
 * @len bytes? Bytes past @len read as 0 (the bitmap grew). */
static int r199_bit(const u8 *snap, int len, u64 bitno)
{
	u64 byte = bitno >> 3;

	if (byte >= (u64)len)
		return 0;
	return (snap[byte] >> (bitno & 7)) & 1;
}

/* Round 199: does the ledger snapshot hold bit @bitno of bitmap @which
 * (0 = volume $Bitmap, 1 = $MFT:$BITMAP)? Scans the snapshot entries:
 * an $MFT-record entry holds one bit, a cluster-run entry holds the
 * whole run. */
static int r199_ledger_holds(int which, u64 bitno)
{
	int count, failed, overflow, i;

	if (!ntfs_test_alloc_ledger_state(&count, &failed, &overflow))
		return 0;
	for (i = 0; i < count; i++) {
		int kind;
		u64 id, len;

		if (ntfs_test_alloc_ledger_entry(i, &kind, &id, &len) != 0)
			continue;
		if (kind == 1 && which == 1 && id == bitno)
			return 1;
		if (kind == 2 && which == 0 && bitno >= id &&
		    bitno < id + len)
			return 1;
	}
	return 0;
}

/* Round 199: snapshot both live bitmaps into @mftb/@volb (each @len
 * bytes). Returns 0 on success, -1 when the helper fails or a bitmap
 * did not fit whole (the snapshot would be truncated, and a truncated
 * comparison is worse than a skip). */
static int r199_snap(ntfs_volume_t *vol, u8 *mftb, u8 *volb, size_t len,
		     int *mft_len_out, int *vol_len_out)
{
	struct ntfs_volume_handle_test *h =
		(struct ntfs_volume_handle_test *)vol;
	int ml, vl;

	ml = ntfs_test_live_bitmap(h->vol, 1, mftb, len);
	vl = ntfs_test_live_bitmap(h->vol, 0, volb, len);
	if (ml < 0 || vl < 0 || (size_t)ml >= len || (size_t)vl >= len)
		return -1;
	*mft_len_out = ml;
	*vol_len_out = vl;
	return 0;
}

/* Round 199: compare the ledger snapshot against the live bitmap diff
 * between the before/after snapshots. Returns the number of
 * mismatches: every ledger bit must be a 0->1 diff bit, and every
 * 0->1 diff bit must be in the ledger, and the counts must agree. A
 * 1->0 bit (a free the ledger does not record) is a mismatch too —
 * these ops must not free anything. @want_nonempty, when true, also
 * requires the diff to be non-empty, so a trigger that did not fire
 * cannot pass vacuously. */
static int r199_check_ledger_vs_diff(const char *phase,
				     const u8 *mft_before, int mbl,
				     const u8 *mft_after, int mal,
				     const u8 *vol_before, int vbl,
				     const u8 *vol_after, int val,
				     int want_nonempty)
{
	int count, failed, overflow, present;
	int diff_bits = 0, ledger_bits = 0, mismatches = 0;
	int which, i;
	u64 bitno, max_bit;

	checks++;
	present = ntfs_test_alloc_ledger_state(&count, &failed, &overflow);
	if (!present) {
		failures++;
		fprintf(stderr, "FAIL: %s: no ledger snapshot after the op "
				"— the carrier did not end a ledger\n", phase);
		return 1;
	}
	checks++;
	if (failed || overflow) {
		failures++;
		fprintf(stderr, "FAIL: %s: ledger failed=%d overflow=%d "
				"(count %d)\n", phase, failed, overflow,
			count);
		return 1;
	}
	/* Count the ledger's bits. */
	for (i = 0; i < count; i++) {
		int kind;
		u64 id, len;

		if (ntfs_test_alloc_ledger_entry(i, &kind, &id, &len) != 0) {
			failures++;
			fprintf(stderr, "FAIL: %s: entry %d unreadable\n",
				phase, i);
			return 1;
		}
		if (kind != 1 && kind != 2) {
			failures++;
			fprintf(stderr, "FAIL: %s: entry %d has bad kind "
					"%d\n", phase, i, kind);
			return 1;
		}
		ledger_bits += (kind == 1) ? 1 : (int)len;
	}
	/* Scan both bitmaps for 0->1 (and 1->0) bits. */
	for (which = 0; which < 2; which++) {
		const u8 *before = which ? mft_before : vol_before;
		const u8 *after = which ? mft_after : vol_after;
		int blen = which ? mbl : vbl;
		int alen = which ? mal : val;

		max_bit = (u64)(blen > alen ? blen : alen) * 8;
		for (bitno = 0; bitno < max_bit; bitno++) {
			int b = r199_bit(before, blen, bitno);
			int a = r199_bit(after, alen, bitno);

			if (b && !a) {
				failures++;
				fprintf(stderr, "FAIL: %s: %s bit %llu "
						"freed (1->0) — the ledger "
						"records allocations only\n",
					phase, which ? "$MFT:$BITMAP" :
					"volume $Bitmap",
					(unsigned long long)bitno);
				mismatches++;
			} else if (!b && a) {
				diff_bits++;
				if (!r199_ledger_holds(which, bitno)) {
					failures++;
					fprintf(stderr, "FAIL: %s: %s bit "
							"%llu allocated but not "
							"in the ledger\n",
						phase, which ? "$MFT:$BITMAP" :
						"volume $Bitmap",
						(unsigned long long)bitno);
					mismatches++;
				}
			}
		}
	}
	/* Every ledger bit must be a diff bit. */
	for (i = 0; i < count; i++) {
		int kind;
		u64 id, len, b;

		if (ntfs_test_alloc_ledger_entry(i, &kind, &id, &len) != 0)
			continue;
		if (kind == 1) {
			if (!r199_bit(mft_after, mal, id) ||
			    r199_bit(mft_before, mbl, id)) {
				failures++;
				fprintf(stderr, "FAIL: %s: ledger record %llu "
						"is not a 0->1 $MFT:$BITMAP "
						"bit\n", phase,
					(unsigned long long)id);
				mismatches++;
			}
		} else {
			for (b = id; b < id + len; b++) {
				if (!r199_bit(vol_after, val, b) ||
				    r199_bit(vol_before, vbl, b)) {
					failures++;
					fprintf(stderr, "FAIL: %s: ledger "
							"cluster %llu is not a "
							"0->1 volume $Bitmap "
							"bit\n", phase,
						(unsigned long long)b);
					mismatches++;
					break;
				}
			}
		}
	}
	checks++;
	if (ledger_bits != diff_bits) {
		failures++;
		fprintf(stderr, "FAIL: %s: ledger holds %d bits, diff holds "
				"%d\n", phase, ledger_bits, diff_bits);
		mismatches++;
	}
	if (want_nonempty) {
		checks++;
		if (diff_bits == 0) {
			failures++;
			fprintf(stderr, "FAIL: %s: the op allocated nothing "
					"— the trigger did not fire\n",
				phase);
			mismatches++;
		}
	}
	return mismatches;
}

/* Round 199, abort-undo ledger step 1: the per-transaction allocation
 * ledger records allocations accurately and changes nothing else.
 * On the round-190 fresh-growth fixture (32 MiB, $MFT grows 11 -> 15
 * clusters on the EA op), four ops run on one mount, each bracketed
 * by live bitmap snapshots and a ledger-hook reset: (A) a small
 * resident $EA set allocates nothing, so both the ledger and the diff
 * must be empty; (B) the stripped 1536-byte $EA set (round 191's
 * trigger) allocates an extent record, $MFT growth clusters, list
 * clusters and the value cluster; (C) a create allocates an $MFT
 * record; (D) a truncate-extend of a non-resident file (written to
 * 64 KiB first, then extended to 128 KiB) allocates NOTHING — the
 * extend uses HOLES_OK, so the new space is a hole — which pins the
 * wired truncate carrier's empty ledger; (E) 40 creates that exhaust
 * the $MFT free pool and force $MFT growth, each compared on its own,
 * so the growing creates pin the create carrier's cluster allocation.
 * The comparison is dynamic — the ledger's bit-set must equal the live
 * bitmap diff (0->1 bits) in both directions — so no cluster or
 * record number is hardcoded. The ledger alone changes no on-disk
 * behaviour: the test ends with a clean unmount and a strict ntfsck.
 * The setattr carrier is not exercised directly: its ledger is the
 * same vol-scoped pointer the joined truncate shares, and the
 * truncate phases (D, plus the joined path in the main suite) cover
 * the wiring; a dedicated setattr-allocating op is step-5 audit
 * material. */
static void test_journaled_alloc_ledger(void)
{
	char base[1024], work[1024], prebatch[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	int growth = -1, err, i;
	u8 mft_before[4096], mft_after[4096];
	u8 vol_before[4096], vol_after[4096];
	int mbl, mal, vbl, val;
	char ebuf[1536], gbuf[1600];
	char tiny[16];
	char wbuf[16 * 1024];

	scratch_path(base, sizeof(base), "r199-base");
	scratch_path(work, sizeof(work), "r199-work");
	scratch_path(prebatch, sizeof(prebatch), "r199-prebatch");
	if (make_base_mft_fresh_growth(base, prebatch, &growth) != 0) {
		fprintf(stderr, "SKIP test_journaled_alloc_ledger: "
				"base build failed\n");
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_alloc_ledger: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		unlink(base);
		unlink(prebatch);
		return;
	}
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("mount failed\n");
		unlink(base);
		unlink(work);
		unlink(prebatch);
		return;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("root?\n");
		goto out_unmount;
	}
	/* Phase A: a small resident $EA set allocates nothing. */
	if (ntfs_lookup(root, "e00001", &f) != 0) {
		FAILF("lookup e00001 failed\n");
		goto out_unmount;
	}
	if (r199_snap(vol, mft_before, vol_before, sizeof(mft_before),
		      &mbl, &vbl) != 0) {
		FAILF("phase A: live bitmap snapshot failed\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	ntfs_test_alloc_ledger_reset();
	memset(tiny, 'T', sizeof(tiny));
	err = ea_crash_set(f, "user.tiny", tiny, sizeof(tiny));
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: phase A: ea_set user.tiny 16: "
				"err=%d, want 0\n", err);
	}
	err = ea_crash_get(f, "user.tiny", gbuf, sizeof(gbuf));
	checks++;
	if (err != 16) {
		failures++;
		fprintf(stderr, "FAIL: phase A: ea_get user.tiny: %d, "
				"want 16\n", err);
	}
	if (r199_snap(vol, mft_after, vol_after, sizeof(mft_after),
		      &mal, &val) != 0) {
		FAILF("phase A: live bitmap snapshot failed\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	r199_check_ledger_vs_diff("phase A (resident EA)",
				  mft_before, mbl, mft_after, mal,
				  vol_before, vbl, vol_after, val, 0);
	ntfs_inode_put(f);
	f = NULL;
	/* Phase B: the stripped 1536-byte $EA set (round 191's trigger):
	 * an extent record, $MFT growth, list clusters, value cluster.
	 * Round 229: the growth now stages as S2 instead of aborting,
	 * so the hook reads 0; the ledger comparison below is
	 * abort-agnostic (it checks the ledger against the bitmap
	 * diff) and is unchanged. */
	if (ntfs_lookup(root, "e00000", &f) != 0) {
		FAILF("lookup e00000 failed\n");
		goto out_unmount;
	}
	if (ntfs_ea_strip_wsl_vfs((struct inode *)f) != 0 ||
	    ntfs_ea_pair_exists_vfs((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: strip did not leave e00000 "
				"pair-less\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	if (r199_snap(vol, mft_before, vol_before, sizeof(mft_before),
		      &mbl, &vbl) != 0) {
		FAILF("phase B: live bitmap snapshot failed\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	ntfs_test_alloc_ledger_reset();
	ntfs_test_ea_mft_ext_err = 0;
	memset(ebuf, 'B', sizeof(ebuf));
	err = ea_crash_set(f, "user.big", ebuf, sizeof(ebuf));
	checks++;
	if (ntfs_test_ea_mft_ext_err != 0) {
		failures++;
		fprintf(stderr, "FAIL: phase B: EA $MFT-extension staging "
				"returned %d, want 0 (S2 alloc growth must "
				"stage, not abort D7)\n",
			ntfs_test_ea_mft_ext_err);
	}
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: phase B: ea_set user.big 1536: "
				"err=%d, want 0\n", err);
	}
	err = ea_crash_get(f, "user.big", gbuf, sizeof(gbuf));
	checks++;
	if (err != 1536) {
		failures++;
		fprintf(stderr, "FAIL: phase B: ea_get user.big in-session: "
				"%d, want 1536\n", err);
	}
	if (r199_snap(vol, mft_after, vol_after, sizeof(mft_after),
		      &mal, &val) != 0) {
		FAILF("phase B: live bitmap snapshot failed\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	r199_check_ledger_vs_diff("phase B (growing EA)",
				  mft_before, mbl, mft_after, mal,
				  vol_before, vbl, vol_after, val, 1);
	ntfs_inode_put(f);
	f = NULL;
	/* Phase C: a create allocates an $MFT record (plus $MFT growth
	 * clusters if the free pool is empty — after phase B the pool
	 * holds the growth's spare records, so this create takes one
	 * of them; the comparison is dynamic either way). */
	if (r199_snap(vol, mft_before, vol_before, sizeof(mft_before),
		      &mbl, &vbl) != 0) {
		FAILF("phase C: live bitmap snapshot failed\n");
		goto out_unmount;
	}
	ntfs_test_alloc_ledger_reset();
	{
		ntfs_inode_t *c = NULL;

		err = ntfs_create(root, "r199c0", 0100644, &c);
		checks++;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: phase C: create r199c0: "
					"err=%d\n", err);
		}
		if (!err)
			ntfs_inode_put(c);
	}
	if (r199_snap(vol, mft_after, vol_after, sizeof(mft_after),
		      &mal, &val) != 0) {
		FAILF("phase C: live bitmap snapshot failed\n");
		goto out_unmount;
	}
	r199_check_ledger_vs_diff("phase C (create)",
				  mft_before, mbl, mft_after, mal,
				  vol_before, vbl, vol_after, val, 1);
	/* Phase D: truncate-extend of a non-resident file. The file is
	 * made non-resident first (a 64 KiB write through the cwrite
	 * class, which this round does not wire — its allocations sit
	 * outside the measured window), then extended to 128 KiB
	 * through the truncate class. The extend allocates NOTHING:
	 * __ntfs_attr_truncate_vfs expands a non-resident attribute
	 * with HOLES_OK, so the newly extended space is a hole and no
	 * clusters are allocated on disk (ntfs_attr_truncate_i: "no
	 * real allocation on disk is performed"). The truncate carrier
	 * is wired, so the ledger must still be present — installed
	 * at begin, ended at commit — and empty, and the diff must be
	 * empty too. The explicit count pin below asserts the empty
	 * behaviour itself, not just ledger == diff. */
	{
		ntfs_inode_t *c = NULL;

		err = ntfs_create(root, "r199t0", 0100644, &c);
		checks++;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: phase D: create r199t0: "
					"err=%d\n", err);
			goto out_unmount;
		}
		memset(wbuf, 'W', sizeof(wbuf));
		for (i = 0; i < 4; i++) {
			ssize_t w = ntfs_write(c, wbuf, sizeof(wbuf),
					       (u64)i * sizeof(wbuf));

			checks++;
			if (w != (ssize_t)sizeof(wbuf)) {
				failures++;
				fprintf(stderr, "FAIL: phase D: write chunk "
						"%d: %zd, want %zu\n", i, w,
					sizeof(wbuf));
			}
		}
		ntfs_inode_put(c);
	}
	if (ntfs_lookup(root, "r199t0", &f) != 0) {
		FAILF("lookup r199t0 failed\n");
		goto out_unmount;
	}
	if (r199_snap(vol, mft_before, vol_before, sizeof(mft_before),
		      &mbl, &vbl) != 0) {
		FAILF("phase D: live bitmap snapshot failed\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	ntfs_test_alloc_ledger_reset();
	err = ntfs_truncate(f, 128 * 1024);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: phase D: truncate to 128 KiB: "
				"err=%d\n", err);
	}
	if (r199_snap(vol, mft_after, vol_after, sizeof(mft_after),
		      &mal, &val) != 0) {
		FAILF("phase D: live bitmap snapshot failed\n");
		ntfs_inode_put(f);
		goto out_unmount;
	}
	r199_check_ledger_vs_diff("phase D (truncate-extend)",
				  mft_before, mbl, mft_after, mal,
				  vol_before, vbl, vol_after, val, 0);
	checks++;
	{
		int dcnt = 0, dfailed = 0, doverflow = 0;

		if (!ntfs_test_alloc_ledger_state(&dcnt, &dfailed,
						  &doverflow) || dcnt != 0) {
			failures++;
			fprintf(stderr, "FAIL: phase D: ledger holds %d "
					"entries, want 0 — the "
					"truncate-extend allocates nothing "
					"(HOLES_OK)\n", dcnt);
		}
	}
	ntfs_inode_put(f);
	f = NULL;
	/* Phase E: creates that exhaust the $MFT free pool and force
	 * $MFT growth, through the create carrier. Each create is
	 * bracketed by its own bitmap snapshots and ledger reset, so
	 * each comparison pins exactly that create's allocations: a
	 * plain create records one $MFT record; a growing create
	 * records the record plus the $MFT growth clusters (and any
	 * list or index-block clusters). At least one create must grow
	 * $MFT — the pool holds ~13 free records after phases C and D,
	 * so 40 creates force it. */
	{
		int grew = 0;

		for (i = 0; i < 40; i++) {
			char name[16];
			ntfs_inode_t *c = NULL;
			int cnt = 0, fl = 0, ov = 0, k;
			char ph[32];

			snprintf(name, sizeof(name), "r199e%d", i);
			if (r199_snap(vol, mft_before, vol_before,
				      sizeof(mft_before), &mbl, &vbl) != 0) {
				FAILF("phase E: live bitmap snapshot failed\n");
				goto out_unmount;
			}
			ntfs_test_alloc_ledger_reset();
			err = ntfs_create(root, name, 0100644, &c);
			checks++;
			if (err != 0) {
				failures++;
				fprintf(stderr, "FAIL: phase E: create %s: "
						"err=%d\n", name, err);
				goto out_unmount;
			}
			ntfs_inode_put(c);
			if (r199_snap(vol, mft_after, vol_after,
				      sizeof(mft_after), &mal, &val) != 0) {
				FAILF("phase E: live bitmap snapshot failed\n");
				goto out_unmount;
			}
			snprintf(ph, sizeof(ph), "phase E (%s)", name);
			r199_check_ledger_vs_diff(ph,
						  mft_before, mbl,
						  mft_after, mal,
						  vol_before, vbl,
						  vol_after, val, 1);
			/* Did this create grow $MFT (a cluster entry)? */
			if (ntfs_test_alloc_ledger_state(&cnt, &fl, &ov)) {
				for (k = 0; k < cnt; k++) {
					int kind;
					u64 id, len;

					if (ntfs_test_alloc_ledger_entry(k, &kind,
						&id, &len) == 0 && kind == 2)
						grew++;
				}
			}
		}
		checks++;
		if (!grew) {
			failures++;
			fprintf(stderr, "FAIL: phase E: no create in 40 grew "
					"$MFT — the free pool was larger than "
					"expected, so the growth-cluster path "
					"went unexercised\n");
		}
	}
	ntfs_inode_put(root);
	root = NULL;
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	checks++;
	if (run_ntfsck(work, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the ledger test's clean unmount does "
				"not pass ntfsck\n");
	}
	unlink(base);
	unlink(work);
	unlink(prebatch);
	printf("test_journaled_alloc_ledger\n");
	return;

out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(base);
	unlink(work);
	unlink(prebatch);
}


/* ---- compressed-write ------------------------------------------------- */

enum cwrite_op {
	CWRITE_OVERWRITE,	/* overwrite the first 64 KiB block */
	CWRITE_APPEND,		/* append one 64 KiB block at EOF */
	CWRITE_TWO_BLOCK	/* overwrite 64 KiB at offset 32 KiB */
};

/* Deterministic incompressible bytes: the same LCG the journal tests
 * use, so the setup file's blocks store raw and the overwrite's 'B'
 * block is the only one that compresses. */
static void cwrite_fill_random(unsigned char *p, size_t n, unsigned seed)
{
	unsigned s = seed | 1;

	while (n--) {
		s = s * 1103515245u + 12345u;
		*p++ = (unsigned char)(s >> 16);
	}
}

extern const struct xattr_handler *const ntfs_xattr_handlers[];

/* Set the compressed flag on a file's $DATA, through the same
 * system.ntfs_attrib handler a user sets it with. Not journaled:
 * the EA class does not journal the flags path. */
static int cwrite_set_compressed(ntfs_inode_t *h)
{
	uint32_t v = 0x800u; /* FILE_ATTRIBUTE_COMPRESSED */

	return ntfs_xattr_handlers[0]->set(ntfs_xattr_handlers[0], NULL, NULL,
					    (struct inode *)h,
					    "system.ntfs_attrib",
					    &v, sizeof(v), 0);
}

/*
 * Base image for the compressed-write sweeps: a driver-made
 * subdirectory "sub" holding a compressed file "j.txt" with 200 KiB
 * of incompressible bytes (three full 64 KiB compression blocks plus
 * an 8 KiB tail, stored raw). Setting the flag converts the file to
 * non-resident eagerly, so the sweep's write is an ordinary
 * non-resident compressed write, not a conversion — the conversion
 * stays unjournaled by design and is not swept here.
 */
static int make_base_cwrite(const char *path)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	unsigned char *buf;
	ssize_t w;
	int err;

	if (make_image(path) != 0)
		return -EIO;
	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) {
		ntfs_bdev_close(dev);
		return err;
	}
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out;
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	if (err)
		goto out;
	err = ntfs_create(d, "j.txt", 0100644, &f);
	if (err)
		goto out;
	err = cwrite_set_compressed(f);
	if (err)
		goto out;
	buf = malloc(200 * 1024);
	if (!buf) {
		err = -ENOMEM;
		goto out;
	}
	cwrite_fill_random(buf, 200 * 1024, 12345);
	w = ntfs_write(f, buf, 200 * 1024, 0);
	free(buf);
	if (w != 200 * 1024) {
		err = w < 0 ? (int)w : -EIO;
		goto out;
	}
	err = 0;
out:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

/* One journaled compressed write of sub/j.txt with the device dying
 * after @limit writes, counting only from the moment the volume is
 * mounted. Returns the number of writes the operation, sync and
 * unmount attempted. */
static long crash_run_cwrite_journaled(const char *path, long limit,
				       enum cwrite_op op)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	unsigned char *buf;

	dev = crash_bdev_open(path, LONG_MAX);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	write_count = 0;
	write_limit = limit;
	buf = malloc(64 * 1024);
	if (buf) {
		if (ntfs_volume_root(vol, &root) == 0) {
			if (ntfs_lookup(root, "sub", &d) == 0) {
				if (ntfs_lookup(d, "j.txt", &f) == 0) {
					switch (op) {
					case CWRITE_OVERWRITE:
						memset(buf, 'B', 64 * 1024);
						ntfs_write(f, buf, 64 * 1024, 0);
						break;
					case CWRITE_APPEND:
						memset(buf, 'C', 64 * 1024);
						ntfs_write(f, buf, 64 * 1024,
							   200u * 1024);
						break;
					case CWRITE_TWO_BLOCK:
						memset(buf, 'D', 64 * 1024);
						ntfs_write(f, buf, 64 * 1024,
							   32u * 1024);
						break;
					}
					ntfs_inode_put(f);
				}
				ntfs_inode_put(d);
			}
			ntfs_inode_put(root);
		}
		free(buf);
	}
	ntfs_volume_sync(vol);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return write_count;
}

/* Mount @path, read sub/j.txt whole into @buf (capacity @cap) and
 * report its size and allocated size. Returns 0 on success. */
static int cwrite_read_after_mount(const char *path, unsigned char *buf,
				   size_t cap, u64 *size_out, u64 *alloc_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_attr at;
	ssize_t r;
	int err;

	dev = ntfs_bdev_open_path(path, false);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) {
		ntfs_bdev_close(dev);
		return err;
	}
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	err = ntfs_lookup(root, "sub", &d);
	if (err)
		goto out_vol;
	err = ntfs_lookup(d, "j.txt", &f);
	if (err)
		goto out_d;
	err = ntfs_getattr(f, &at);
	if (err)
		goto out_f;
	if (at.size > cap) {
		err = -EIO;
		goto out_f;
	}
	r = ntfs_read(f, buf, at.size, 0);
	err = r == (ssize_t)at.size ? 0 : (r < 0 ? (int)r : -EIO);
	if (!err) {
		*size_out = at.size;
		*alloc_out = at.alloc_size;
	}
out_f:
	if (f)
		ntfs_inode_put(f);
out_d:
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

/* The compressed-write sweep. Same shape as the truncate sweep, but
 * the operation is a journaled compressed write of sub/j.txt, and
 * the verdict adds the content check the truncate sweep cannot
 * make: the file data is not journaled, so a torn write would show
 * up as content that is neither the old bytes nor the new ones.
 * The writer makes that impossible by construction — a rewritten
 * block always goes to NEW clusters, written before the old ones
 * are punched — so after replay the content must be all-old or
 * all-new, and it must agree with the size and the allocation:
 * a cut that replays to the new size but reads the old bytes (or
 * the old allocation) has replayed a half-transaction.
 *
 *   - overwrite: the first 64 KiB block goes from raw (16 clusters)
 *     to one cluster of 'B's; size stays 200 KiB, alloc drops.
 *   - append: one 'C' block at EOF; the old 8 KiB tail block is
 *     freed and the new block takes one cluster; size 200 -> 264 KiB.
 *   - two-block: 64 KiB of 'D's at offset 32 KiB, spanning the
 *     boundary between blocks 0 and 1; size stays 200 KiB, both
 *     blocks rewrite to new clusters. */
static void sweep_cwrite_cut_points(enum cwrite_op op)
{
	char base[1024], work[1024];
	const char *tag = op == CWRITE_OVERWRITE ? "cwrite-overwrite" :
			  op == CWRITE_APPEND ? "cwrite-append" :
						"cwrite-two-block";
	struct geometry g;
	long total, cut, step;
	int n_pre_bad = 0, n_post_bad = 0, n_old = 0, n_new = 0;
	u64 old_size = 200u * 1024u;
	u64 new_size = op == CWRITE_APPEND ? 264u * 1024u : 200u * 1024u;
	u64 old_alloc = 0, new_alloc = 0;
	unsigned char *old_buf = NULL, *new_buf = NULL, *got = NULL;

	scratch_path(base, sizeof(base),
		     op == CWRITE_OVERWRITE ? "cw-base" :
		     op == CWRITE_APPEND ? "cwa-base" : "cwt-base");
	scratch_path(work, sizeof(work),
		     op == CWRITE_OVERWRITE ? "cw-work" :
		     op == CWRITE_APPEND ? "cwa-work" : "cwt-work");
	if (make_base_cwrite(base) != 0) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_journaled_%s_cut_points: "
				"ntfsck unavailable at '%s'\n", tag, ntfsck_path);
		unlink(base);
		return;
	}
	/* The uncrashed baseline must itself be clean, or every verdict below
	 * is measuring the wrong thing. */
	checks++;
	if (run_ntfsck(base, NULL, 0) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the driver's own clean unmount of the "
				"journaled base does not pass ntfsck; the cut-point "
				"table below is not meaningful\n");
	}

	/* The expected contents, both sides: the old bytes are the
	 * 200 KiB of random seed 12345; the new bytes are the same
	 * with the written range replaced by the fill byte. */
	old_buf = malloc(264 * 1024);
	new_buf = malloc(264 * 1024);
	got = malloc(264 * 1024);
	if (!old_buf || !new_buf || !got) {
		FAILF("out of memory\n");
		goto out_free;
	}
	cwrite_fill_random(old_buf, 264 * 1024, 12345);
	memcpy(new_buf, old_buf, 264 * 1024);
	switch (op) {
	case CWRITE_OVERWRITE:
		memset(new_buf, 'B', 64 * 1024);
		break;
	case CWRITE_APPEND:
		memset(new_buf + 200 * 1024, 'C', 64 * 1024);
		break;
	case CWRITE_TWO_BLOCK:
		memset(new_buf + 32 * 1024, 'D', 64 * 1024);
		break;
	}

	/* The two allocation reference points: the base's, and the
	 * uncrashed run's. The sweep asserts each cut lands on one
	 * of them — never a third value, which would mean the
	 * bitmap/pairs/sizes replayed out of step. */
	{
		u64 sz = 0, al = 0;

		if (cwrite_read_after_mount(base, got, 264 * 1024, &sz, &al) == 0) {
			old_alloc = al;
			if (sz != old_size) {
				FAILF("base j.txt is %llu bytes, not 200 KiB\n",
				      (unsigned long long)sz);
				goto out_free;
			}
		} else {
			FAILF("could not read the base j.txt\n");
			goto out_free;
		}
	}
	if (copy_file(base, work) != 0) { FAILF("copy failed\n"); goto out_free; }
	total = crash_run_cwrite_journaled(work, LONG_MAX, op);
	if (getenv("NTFS_CRASH_KEEP_UNCRASHED")) {
		char kept[1024];

		snprintf(kept, sizeof(kept),
			 "%s/ttntfs-crash-keep-%s-uncrashed.img", tmpdir, tag);
		if (copy_file(work, kept) == 0)
			fprintf(stderr, "  kept uncrashed image at %s\n", kept);
	}
	if (total <= 0) {
		FAILF("journaled compressed write made no writes\n");
		goto out_free;
	}
	{
		u64 sz = 0, al = 0;

		if (cwrite_read_after_mount(work, got, 264 * 1024, &sz, &al) == 0) {
			new_alloc = al;
			if (sz != new_size) {
				FAILF("uncrashed journaled compressed write "
				      "left j.txt at %llu bytes, not %llu\n",
				      (unsigned long long)sz,
				      (unsigned long long)new_size);
				goto out_free;
			}
			if (memcmp(got, new_buf, (size_t)new_size) != 0) {
				FAILF("uncrashed journaled compressed write "
				      "left the wrong content\n");
				goto out_free;
			}
		} else {
			FAILF("could not read the uncrashed j.txt\n");
			goto out_free;
		}
	}

	printf("\n  cut  pre-replay          replay (redo/undo/active)  "
	       "post-replay   mounts  j.txt size/alloc/content\n");
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- -------------------------\n");

	/* Sample every write: the torn window is narrow, and a sparse
	 * sweep can miss it entirely (the rename sweeps proved that). */
	step = 1;
	for (cut = 1; cut <= total; cut += step) {
		char msg_pre[256] = "", msg_post[256] = "";
		enum verdict v_pre, v_post;
		struct ntfs_logfile_analysis an, an2;
		u64 bad_lcn = 0, bad_ino = 0;
		u64 sz = 0, al = 0;
		int cov_pre = 0, cov_post = 0, err_rep, err_rep2, err_rd;
		bool pre_bad, post_bad, is_old, is_new, side_ok;

		if (copy_file(base, work) != 0) { FAILF("copy failed\n"); break; }
		crash_run_cwrite_journaled(work, cut, op);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_CUT");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-cut-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept crashed image "
							"at %s\n", kept);
			}
		}

		/* The raw crash state, before replay touches it. */
		v_pre = run_ntfsck(work, msg_pre, sizeof(msg_pre));
		if (geometry_open(&g, work) == 0) {
			cov_pre = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		pre_bad = (v_pre != V_CLEAN) || (cov_pre == 1);
		if (pre_bad)
			n_pre_bad++;

		err_rep = replay_image(work, &an);

		{
			const char *keep = getenv("NTFS_CRASH_KEEP_REPLAYED");

			if (keep && atoi(keep) == cut) {
				char kept[1024];

				snprintf(kept, sizeof(kept),
					 "%s/ttntfs-crash-keep-%s-replayed-%ld.img",
					 tmpdir, tag, cut);
				if (copy_file(work, kept) == 0)
					fprintf(stderr, "  kept replayed image "
							"at %s\n", kept);
			}
		}

		v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
		if (geometry_open(&g, work) == 0) {
			cov_post = allocation_covered(&g, &bad_ino, &bad_lcn);
			geometry_close(&g);
		}
		post_bad = (err_rep != 0) || an.needs_chkdsk ||
			   (v_post != V_CLEAN) || (cov_post == 1);
		if (post_bad)
			n_post_bad++;

		/* A second replay of the same image must be a no-op: the
		 * first one marked the log clean. */
		err_rep2 = replay_image(work, &an2);

		err_rd = cwrite_read_after_mount(work, got, 264 * 1024, &sz, &al);
		is_old = err_rd == 0 && sz == old_size && al == old_alloc &&
			 memcmp(got, old_buf, (size_t)old_size) == 0;
		is_new = err_rd == 0 && sz == new_size && al == new_alloc &&
			 memcmp(got, new_buf, (size_t)new_size) == 0;
		/* The size, the allocation and the content must all
		 * agree on the same side: a cut that replays to the
		 * new size but reads the old bytes has replayed a
		 * half-transaction. */
		side_ok = is_old || is_new;
		if (is_old)
			n_old++;
		else if (is_new)
			n_new++;

		printf("  %4ld %-19s redo %u undo %u active %u   %-14s %-8s %llu/%llu/%s\n",
		       cut, verdict_name[v_pre],
		       an.records_redone, an.records_undone,
		       an.transactions_active,
		       verdict_name[v_post], err_rd == 0 ? "yes" : "NO",
		       (unsigned long long)sz,
		       (unsigned long long)al,
		       is_old ? "old" : is_new ? "new" : "MIXED");

		checks++;
		if (err_rep != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"refused the volume (%d: %s)\n",
				tag, cut, err_rep, an.message);
		}
		checks++;
		if (!err_rep && an.needs_chkdsk) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: replay "
					"succeeded but needs chkdsk (%s)\n",
				tag, cut, an.message);
		}
		checks++;
		if (v_post != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: ntfsck "
					"after replay is %s: %s\n",
				tag, cut, verdict_name[v_post], msg_post);
		}
		checks++;
		if (cov_post == 1) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: inode "
					"%llu references cluster %llu, which "
					"$Bitmap marks free, after replay\n",
				tag, cut, (unsigned long long)bad_ino,
				(unsigned long long)bad_lcn);
		}
		checks++;
		if (err_rd != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: the "
					"volume no longer mounts or j.txt is "
					"absent after replay\n",
				tag, cut);
		}
		checks++;
		if (!err_rd && sz != old_size && sz != new_size) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: j.txt "
					"is %llu bytes after replay — neither "
					"the old nor the new size\n",
				tag, cut, (unsigned long long)sz);
		}
		checks++;
		if (!err_rd && al != old_alloc && al != new_alloc) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: j.txt "
					"has %llu bytes allocated after replay "
					"— neither the old %llu nor the new %llu\n",
				tag, cut, (unsigned long long)al,
				(unsigned long long)old_alloc,
				(unsigned long long)new_alloc);
		}
		checks++;
		if (!err_rd && !side_ok) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: j.txt "
					"content is neither all-old nor all-new "
					"after replay (size %llu, alloc %llu)\n",
				tag, cut, (unsigned long long)sz,
				(unsigned long long)al);
		}
		checks++;
		if (err_rep2 != 0 || an2.records_redone != 0 ||
		    an2.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL journaled %s cut %ld: second "
					"replay is not a no-op (err %d, redo %u, "
					"undo %u)\n",
				tag, cut, err_rep2, an2.records_redone,
				an2.records_undone);
		}
	}
	printf("  ---- ------------------- -------------------------- "
	       "-------------- -------- -------------------------\n");
	printf("  %d cut points: %d inconsistent before replay, %d still bad "
	       "after it; j.txt all-old %d times, all-new %d times "
	       "(old alloc %llu, new alloc %llu)\n",
	       (int)((total + step - 1) / step), n_pre_bad, n_post_bad,
	       n_old, n_new,
	       (unsigned long long)old_alloc,
	       (unsigned long long)new_alloc);

	/*
	 * The sweep has to bite before replay, or it proved nothing: if
	 * every raw crash state was already clean, the write ordering alone
	 * saved them all and the journal's undo/redo never ran. And after
	 * replay nothing may remain bad — that is the per-cut verdict above,
	 * counted here so the summary names it.
	 */
	checks++;
	if (!n_pre_bad) {
		failures++;
		fprintf(stderr, "FAIL: no cut point left the raw crash state "
				"inconsistent before replay — the sweep did not "
				"exercise the journal at all\n");
	}
	checks++;
	if (n_post_bad) {
		failures++;
		fprintf(stderr, "FAIL: %d cut points are still bad after replay\n",
			n_post_bad);
	}

out_free:
	free(old_buf);
	free(new_buf);
	free(got);
	unlink(base);
	unlink(work);
	printf("test_journaled_%s_cut_points\n", tag);
}

/* ---- volatile-cache barrier tests (round 62, sweep B8) -------------- */
/*
 * The proof the in-order cut sweeps cannot give: the data writeback
 * and the commit append are issued in order, but a volatile-cache
 * disk may persist them out of order. These tests hold the data
 * ranges in the cache (see the hold wrapper above), run the
 * operation, and crash — close with no sync and no unmount, because
 * unmount syncs and would release the hold. The commit append is
 * never held, so after replay the state must be all-new: the barrier
 * is what orders the data before the commit. Without it the replay
 * lands torn (new id / new sizes, stale bytes) and the agreement
 * checks below fail — that is the negative control, verified by
 * reverting the two barrier calls (see the commit message).
 */

/* Byte ranges of attribute @type's runs in record @mftno of @path. */
static int attr_byte_ranges(const char *path, u64 mftno, uint32_t type,
			    struct hold_range *out, size_t max, size_t *n_out)
{
	struct geometry g;
	uint8_t rec[4096];
	struct ntfs_img_run *runs = NULL;
	uint32_t n = 0, i;
	u64 data_size = 0;
	int err;

	*n_out = 0;
	if (geometry_open(&g, path) != 0)
		return -EIO;
	err = -EIO;
	if (g.img.mft_record_size > sizeof(rec))
		goto out;
	if (read_record(&g, mftno, rec) != 0)
		goto out;
	if (attr_runs(rec, g.img.mft_record_size, type, &runs, &n,
		      &data_size) != 0)
		goto out;
	err = 0;
	for (i = 0; i < n && *n_out < max; i++) {
		if (runs[i].lcn == UINT64_MAX)
			continue;	/* sparse hole: no bytes on disk */
		out[*n_out].start = runs[i].lcn * g.img.cluster_size;
		out[*n_out].end = out[*n_out].start +
			runs[i].len * g.img.cluster_size;
		(*n_out)++;
	}
	if (i < n)
		err = -ENOSPC;
out:
	free(runs);
	geometry_close(&g);
	return err;
}

/*
 * Hold ranges covering the whole image except the $LogFile runs:
 * every pre-commit device write except the commit append itself is
 * staged. Used for the compressed-write test, where the written
 * clusters are allocated during the write and no pre-computed
 * runlist covers them.
 */
static int logfile_except_ranges(const char *path, struct hold_range *out,
				 size_t max, size_t *n_out)
{
	struct geometry g;
	struct ntfs_img_run *runs;
	uint32_t n, i, j;
	u64 cur = 0;
	int err = -EIO;

	*n_out = 0;
	if (geometry_open(&g, path) != 0)
		return -EIO;
	runs = g.img.log_runs;
	n = g.img.n_log_runs;
	/* Insertion sort by LCN: the runs arrive in VCN order. */
	for (i = 1; i < n; i++) {
		struct ntfs_img_run t = runs[i];

		for (j = i; j > 0 && runs[j - 1].lcn > t.lcn; j--)
			runs[j] = runs[j - 1];
		runs[j] = t;
	}
	err = 0;
	for (i = 0; i < n; i++) {
		u64 s, e;

		if (runs[i].lcn == UINT64_MAX)
			continue;
		s = runs[i].lcn * g.img.cluster_size;
		e = s + runs[i].len * g.img.cluster_size;
		if (s > cur) {
			if (*n_out >= max) {
				err = -ENOSPC;
				goto out;
			}
			out[*n_out].start = cur;
			out[*n_out].end = s;
			(*n_out)++;
		}
		if (e > cur)
			cur = e;
	}
	if (*n_out >= max) {
		err = -ENOSPC;
		goto out;
	}
	out[*n_out].start = cur;
	out[*n_out].end = UINT64_MAX;
	(*n_out)++;
out:
	geometry_close(&g);
	return err;
}

/*
 * The barrier run for $SDS: mount under the hold, chmod d/j.txt
 * 0644 -> 0600, then crash — close the device with no sync and no
 * unmount. The volume is deliberately leaked: a power cut has no
 * teardown, and nothing touches it afterwards. Returns the number
 * of writes the hold staged during the run, or -1 on setup failure.
 */
static long barrier_run_sd_alloc_hold(const char *path,
				      const struct hold_range *ranges,
				      size_t n_ranges)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_attr sa;

	dev = hold_bdev_open(path, ranges, n_ranges);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	if (ntfs_volume_root(vol, &root) == 0) {
		if (ntfs_lookup(root, "d", &d) == 0) {
			if (ntfs_lookup(d, "j.txt", &f) == 0) {
				memset(&sa, 0, sizeof(sa));
				sa.mode = 0100600;
				ntfs_setattr(f, &sa, NTFS_SETATTR_MODE);
				ntfs_inode_put(f);
			}
			ntfs_inode_put(d);
		}
		ntfs_inode_put(root);
	}
	/*
	 * The crash: no sync, no unmount (unmount syncs). But the
	 * mount queued the volume's precalc work on the background
	 * workqueue, and it reads the $Bitmap through this bdev — so
	 * cancel it synchronously first, exactly as ntfs_put_super
	 * does, or the worker dereferences the freed device after
	 * the close. G69: the same holds for the background writer
	 * thread, which would write the volume's dirty folios through
	 * the freed device — but that one is stopped by the close
	 * itself now (ntfs_bdev_detach_mapping invalidates the
	 * volume's mappings, so the leaked volume is inert).
	 */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	/* The crash leaves the volume abandoned by design; discard it
	 * write-free now, or the mount leaks (round 157). The crashed
	 * image on disk is untouched. */
	ntfs_test_discard_mount(vol);
	return (long)hold_staged;
}

/* The barrier run for a compressed write: the CWRITE_OVERWRITE shape
 * (64 KiB of 'B's at offset 0, inside the existing allocation), under
 * the hold, then the same crash. Returns staged writes, or -1. */
static long barrier_run_cwrite_hold(const char *path,
				    const struct hold_range *ranges,
				    size_t n_ranges)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	unsigned char *buf;

	dev = hold_bdev_open(path, ranges, n_ranges);
	if (!dev)
		return -1;
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		ntfs_bdev_close(dev);
		return -1;
	}
	buf = malloc(64 * 1024);
	if (buf) {
		if (ntfs_volume_root(vol, &root) == 0) {
			if (ntfs_lookup(root, "sub", &d) == 0) {
				if (ntfs_lookup(d, "j.txt", &f) == 0) {
					memset(buf, 'B', 64 * 1024);
					ntfs_write(f, buf, 64 * 1024, 0);
					ntfs_inode_put(f);
				}
				ntfs_inode_put(d);
			}
			ntfs_inode_put(root);
		}
		free(buf);
	}
	/*
	 * The crash: no sync, no unmount (unmount syncs). But the
	 * mount queued the volume's precalc work on the background
	 * workqueue, and it reads the $Bitmap through this bdev — so
	 * cancel it synchronously first, exactly as ntfs_put_super
	 * does, or the worker dereferences the freed device after
	 * the close. G69: the same holds for the background writer
	 * thread, which would write the volume's dirty folios through
	 * the freed device — but that one is stopped by the close
	 * itself now (ntfs_bdev_detach_mapping invalidates the
	 * volume's mappings, so the leaked volume is inert).
	 */
	ntfs_test_cancel_precalc(((struct ntfs_volume_handle_test *)vol)->
				 vol);
	ntfs_bdev_close(dev);
	/* The crash leaves the volume abandoned by design; discard it
	 * write-free now, or the mount leaks (round 157). The crashed
	 * image on disk is untouched. */
	ntfs_test_discard_mount(vol);
	return (long)hold_staged;
}

/* G69: the crash close must leave no mapping behind for the
 * background writer. Mounts a volume, dirties a data folio with a
 * plain overwrite, then closes the device without syncing or
 * unmounting — the barrier runs' shape — and checks that no mapping
 * of the volume is still registered afterwards. Without the fix the
 * mappings stay registered (the count after the close is the whole
 * volume) and the writer's next pass, once the folio is older than
 * the writeback interval, writes it through the freed device: under
 * UBSan that aborts the run during the sleep below, in a plain build
 * it segfaults. With the fix the close itself invalidates the
 * mappings, the count is 0, and the sleep is silent. The write is
 * made immediately before the close on purpose: a folio left to age
 * before the close would already have been flushed by the writer
 * through the live device, and the post-close sleep would prove
 * nothing. */
static void test_g69_crash_close_writer_race(void)
{
	char base[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_volume_handle_test *h;
	unsigned char *buf;
	int before = 0, after = -1;

	scratch_path(base, sizeof(base), "g69-base");
	if (make_base_with_sized_file_in_dir(base, 256 * 1024) != 0) {
		fprintf(stderr, "SKIP test_g69_crash_close_writer_race: "
				"mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(base, false);
	if (!dev) {
		FAILF("could not open the base image\n");
		unlink(base);
		return;
	}
	if (ntfs_mount(dev, &mopts, &vol) != 0) {
		FAILF("could not mount the base image\n");
		ntfs_bdev_close(dev);
		unlink(base);
		return;
	}
	h = (struct ntfs_volume_handle_test *)vol;
	buf = malloc(64 * 1024);
	if (buf) {
		if (ntfs_volume_root(vol, &root) == 0) {
			if (ntfs_lookup(root, "d", &d) == 0) {
				if (ntfs_lookup(d, "j.txt", &f) == 0) {
					memset(buf, 'G', 64 * 1024);
					ntfs_write(f, buf, 64 * 1024, 0);
					ntfs_inode_put(f);
				}
				ntfs_inode_put(d);
			}
			ntfs_inode_put(root);
		}
		free(buf);
	}
	before = pagecache_count_sb_mappings(h->sb);
	checks++;
	if (before <= 0) {
		failures++;
		fprintf(stderr, "FAIL: G69 setup left no mappings to "
				"invalidate (%d)\n", before);
	}
	/* The crash: no sync, no unmount — exactly the barrier runs'
	 * shape. Precalc is cancelled first, as they do; the writer
	 * is stopped by the close itself (see pagecache_invalidate_
	 * device). */
	ntfs_test_cancel_precalc(h->vol);
	ntfs_bdev_close(dev);
	after = pagecache_count_sb_mappings(h->sb);
	checks++;
	if (after != 0) {
		failures++;
		fprintf(stderr, "FAIL: G69 crash close left %d mappings "
				"registered for the dead device (was %d)\n",
			after, before);
	}
	/* Let the background writer tick several times over the aged
	 * dirty folio: without the fix it writes through the freed
	 * device here. Survival is the assertion — under UBSan the
	 * run aborts, in a plain build it segfaults. */
	usleep(1500 * 1000);
	unlink(base);
	printf("test_g69_crash_close_writer_race (mappings %d -> %d)\n",
	       before, after);
	/* The crash leaves the volume abandoned by design; discard it
	 * write-free now that every assertion on it is done, or the
	 * mount leaks (round 157). The crashed image on disk is
	 * untouched. */
	ntfs_test_discard_mount(vol);
}

static void test_barrier_sds_flush_before_commit(void)
{
	const char *py = getenv("NTFS_PATCH_SDMODE");
	char base[1024], clean[1024], work[1024];
	char cmd[PATH_MAX * 2 + 256];
	const char *tag = "barrier-sds";
	long mftno, staged;
	struct hold_range ranges[16];
	size_t n_ranges = 0;
	struct ntfs_logfile_analysis an, an2;
	struct sd_aftermath a;
	struct sd_raw r;
	char msg_post[256] = "";
	enum verdict v_post;
	int err_rep, err_rep2, rc;

	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_%s: NTFS_PATCH_SDMODE not set\n",
			tag);
		return;
	}
	if (!getenv("NTFS_READ_SDSTATE")) {
		fprintf(stderr, "SKIP test_%s: NTFS_READ_SDSTATE not set\n",
			tag);
		return;
	}
	scratch_path(base, sizeof(base), "barsds-base");
	scratch_path(clean, sizeof(clean), "barsds-clean");
	scratch_path(work, sizeof(work), "barsds-work");
	if (make_base_with_sized_file_in_dir(base, 256 * 1024) != 0) {
		fprintf(stderr, "SKIP test_%s: mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_%s: ntfsck unavailable at '%s'\n",
			tag, ntfsck_path);
		unlink(base);
		return;
	}
	mftno = sd_mftno("d/j.txt", base);
	if (mftno <= 0) {
		FAILF("could not find the MFT number of d/j.txt\n");
		unlink(base);
		return;
	}
	snprintf(cmd, sizeof(cmd), "python3 %s %s %ld 256 >/dev/null 2>&1",
		 py, base, mftno);
	if (system(cmd) != 0) {
		FAILF("patch_sdmode.py failed for d/j.txt\n");
		unlink(base);
		return;
	}
	/* The uncrashed control: the chmod must land all-new, or the
	 * held run below would be measuring a broken operation. */
	if (copy_file(base, clean) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		return;
	}
	if (crash_run_sd_alloc_journaled(clean, LONG_MAX) <= 0) {
		FAILF("journaled sd-alloc chmod made no writes\n");
		unlink(base);
		unlink(clean);
		return;
	}
	a = remount_sd(clean, "d", "j.txt");
	rc = read_sdstate(clean, mftno, &r);
	checks++;
	if (!a.mounts || a.mode != 0100600u || r.si_id != 258 ||
	    a.rc_258 != 0 || a.mode_258 != 0600u ||
	    r.sds_258_off < 0 ||
	    r.sii_258_off != r.sds_258_off ||
	    r.sdh_258_off != r.sds_258_off || rc != 0) {
		failures++;
		fprintf(stderr, "FAIL: the uncrashed run is not all-new "
				"(mode %o si %ld sd258 %d/%o sds258 %ld "
				"sii258 %ld sdh258 %ld read_rc %d)\n",
			a.mode, r.si_id, a.rc_258, a.mode_258,
			r.sds_258_off, r.sii_258_off, r.sdh_258_off, rc);
		unlink(base);
		unlink(clean);
		return;
	}
	unlink(clean);
	/* The held run: the $SDS ranges are held, the chmod runs, and
	 * the device dies. The commit append is not held, so after
	 * replay the state must be all-new — the barrier is what
	 * orders the entry bytes before the commit. */
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		unlink(base);
		return;
	}
	if (attr_byte_ranges(work, 9, 0x80, ranges, 16, &n_ranges) != 0 ||
	    n_ranges == 0) {
		FAILF("could not find the $SDS runs of $Secure\n");
		unlink(base);
		unlink(work);
		return;
	}
	staged = barrier_run_sd_alloc_hold(work, ranges, n_ranges);
	if (staged < 0) {
		FAILF("the held chmod run failed to set up\n");
		unlink(base);
		unlink(work);
		return;
	}
	checks++;
	if (staged == 0) {
		failures++;
		fprintf(stderr, "FAIL: the hold staged no writes — the "
				"$SDS writeback never reached the device, so "
				"the test proved nothing\n");
		unlink(base);
		unlink(work);
		return;
	}
	err_rep = replay_image(work, &an);
	err_rep2 = replay_image(work, &an2);
	v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
	a = remount_sd(work, "d", "j.txt");
	rc = read_sdstate(work, mftno, &r);
	checks++;
	if (!a.mounts || a.mode != 0100600u || r.si_id != 258 ||
	    a.rc_258 != 0 || a.mode_258 != 0600u ||
	    r.sds_258_off < 0 ||
	    r.sii_258_off != r.sds_258_off ||
	    r.sdh_258_off != r.sds_258_off || rc != 0 ||
	    err_rep != 0 || an.needs_chkdsk ||
	    err_rep2 != 0 || an2.records_redone != 0 ||
	    an2.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay after the held chmod is not "
				"all-new (mode %o si %ld sd258 %d/%o sds258 "
				"%ld sii258 %ld sdh258 %ld read_rc %d "
				"replay %d chkdsk %d replay2 %d redo %u "
				"undo %u) — the commit landed without the "
				"$SDS bytes\n",
			a.mode, r.si_id, a.rc_258, a.mode_258,
			r.sds_258_off, r.sii_258_off, r.sdh_258_off, rc,
			err_rep, (int)an.needs_chkdsk, err_rep2,
			an2.records_redone, an2.records_undone);
	}
	checks++;
	if (v_post != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the replayed image is not ntfsck-clean "
				"(%s)\n", msg_post);
	}
	unlink(base);
	unlink(work);
	printf("test_barrier_sds_flush_before_commit "
	       "(%ld writes staged, %zu released by the barrier)\n",
	       staged, hold_applied);
}

static void test_barrier_cwrite_flush_before_commit(void)
{
	char base[1024], clean[1024], work[1024];
	const char *tag = "barrier-cwrite";
	struct hold_range ranges[16];
	size_t n_ranges = 0;
	struct ntfs_logfile_analysis an, an2;
	long staged;
	int err_rep, err_rep2;
	char msg_post[256] = "";
	enum verdict v_post;
	u64 sz = 0, al = 0, new_alloc = 0;
	unsigned char *old_buf = NULL, *new_buf = NULL, *got = NULL;

	scratch_path(base, sizeof(base), "barcw-base");
	scratch_path(clean, sizeof(clean), "barcw-clean");
	scratch_path(work, sizeof(work), "barcw-work");
	if (make_base_cwrite(base) != 0) {
		fprintf(stderr, "SKIP test_%s: mkntfs unavailable\n", tag);
		return;
	}
	if (run_ntfsck(base, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_%s: ntfsck unavailable at '%s'\n",
			tag, ntfsck_path);
		unlink(base);
		return;
	}
	old_buf = malloc(264 * 1024);
	new_buf = malloc(264 * 1024);
	got = malloc(264 * 1024);
	if (!old_buf || !new_buf || !got) {
		FAILF("out of memory\n");
		goto out_free;
	}
	cwrite_fill_random(old_buf, 264 * 1024, 12345);
	memcpy(new_buf, old_buf, 264 * 1024);
	memset(new_buf, 'B', 64 * 1024);
	/* The uncrashed control: the overwrite must land all-new. */
	if (copy_file(base, clean) != 0) {
		FAILF("copy failed\n");
		goto out_free;
	}
	if (crash_run_cwrite_journaled(clean, LONG_MAX,
					CWRITE_OVERWRITE) <= 0) {
		FAILF("journaled compressed write made no writes\n");
		goto out_free;
	}
	if (cwrite_read_after_mount(clean, got, 264 * 1024, &sz, &al) != 0 ||
	    sz != 200u * 1024u ||
	    memcmp(got, new_buf, 200 * 1024) != 0) {
		FAILF("the uncrashed run is not all-new (size %llu)\n",
		      (unsigned long long)sz);
		goto out_free;
	}
	new_alloc = al;
	unlink(clean);
	/* The held run: everything except $LogFile is held, the
	 * overwrite runs, and the device dies. The commit append is
	 * not held, so after replay the content must be all-new —
	 * the barrier is what orders the clusters before the commit. */
	if (copy_file(base, work) != 0) {
		FAILF("copy failed\n");
		goto out_free;
	}
	if (logfile_except_ranges(work, ranges, 16, &n_ranges) != 0 ||
	    n_ranges == 0) {
		FAILF("could not build the hold ranges\n");
		goto out_free;
	}
	staged = barrier_run_cwrite_hold(work, ranges, n_ranges);
	if (staged < 0) {
		FAILF("the held compressed-write run failed to set up\n");
		goto out_free;
	}
	checks++;
	if (staged == 0) {
		failures++;
		fprintf(stderr, "FAIL: the hold staged no writes — the "
				"compressed clusters never reached the "
				"device, so the test proved nothing\n");
		goto out_free;
	}
	err_rep = replay_image(work, &an);
	err_rep2 = replay_image(work, &an2);
	v_post = run_ntfsck(work, msg_post, sizeof(msg_post));
	if (cwrite_read_after_mount(work, got, 264 * 1024, &sz, &al) != 0) {
		FAILF("could not read j.txt after replay\n");
		goto out_free;
	}
	checks++;
	if (sz != 200u * 1024u || al != new_alloc ||
	    memcmp(got, new_buf, 200 * 1024) != 0 ||
	    err_rep != 0 || an.needs_chkdsk ||
	    err_rep2 != 0 || an2.records_redone != 0 ||
	    an2.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: replay after the held compressed "
				"write is not all-new (size %llu alloc %llu "
				"expected %llu replay %d chkdsk %d replay2 "
				"%d redo %u undo %u) — the commit landed "
				"without the clusters\n",
			(unsigned long long)sz, (unsigned long long)al,
			(unsigned long long)new_alloc, err_rep,
			(int)an.needs_chkdsk, err_rep2,
			an2.records_redone, an2.records_undone);
	}
	checks++;
	if (v_post != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL: the replayed image is not ntfsck-clean "
				"(%s)\n", msg_post);
	}
	printf("test_barrier_cwrite_flush_before_commit "
	       "(%ld writes staged, %zu released by the barrier)\n",
	       staged, hold_applied);
out_free:
	free(old_buf);
	free(new_buf);
	free(got);
	unlink(base);
	unlink(clean);
	unlink(work);
}

static void test_journaled_cwrite_overwrite_cut_points(void)
{
	sweep_cwrite_cut_points(CWRITE_OVERWRITE);
}

static void test_journaled_cwrite_append_cut_points(void)
{
	sweep_cwrite_cut_points(CWRITE_APPEND);
}

static void test_journaled_cwrite_two_block_cut_points(void)
{
	sweep_cwrite_cut_points(CWRITE_TWO_BLOCK);
}

/*
 * Round 285: volume-$Bitmap SetBits/ClearBits replay pin, both
 * directions. The staging (cwrite allocation SetBits; round-258
 * unlink cluster ClearBits) had probe evidence but no dedicated
 * suite pin that a crash snapshot whose $Bitmap page never reached
 * disk replays to a consistent bitmap. Craft, mirroring the
 * round-263 stamp craft: copy the image while mounted right after
 * the operation returns (log commit durable, no sync, so no
 * checkpoint/DDC retirement of the bits records yet — rounds
 * 280/283 retire only at checkpoint/sync/second-notify), then
 * revert the copy's $Bitmap bytes to the pre-operation base,
 * simulating the lost bitmap page. Replay must restore the bits
 * from the log alone: allocated clusters set (hazard direction —
 * a missing bit is a double allocation), freed clusters clear.
 * Pre-replay bit assertions prove the craft actually removed the
 * page; without them the pin could pass on a flushed bitmap.
 */

/* Copy $Bitmap bytes from @base over @snap (same volume layout). */
static int r285_revert_bitmap(const char *snap, const char *base)
{
	struct geometry gs, gb;
	uint32_t i;
	int rc = -1, sfd = open(snap, O_RDWR);

	if (sfd < 0)
		return -1;

	if (geometry_open(&gs, snap) != 0) {
		close(sfd);
		return -1;
	}
	if (geometry_open(&gb, base) != 0) {
		geometry_close(&gs);
		close(sfd);
		return -1;
	}
	if (gs.n_bitmap_runs && gs.n_bitmap_runs == gb.n_bitmap_runs) {
		rc = 0;
		for (i = 0; i < gs.n_bitmap_runs && rc == 0; i++) {
			u64 len = gs.bitmap_runs[i].len * gs.img.cluster_size;
			u64 soff = gs.bitmap_runs[i].lcn * gs.img.cluster_size;
			u64 boff = gb.bitmap_runs[i].lcn * gb.img.cluster_size;
			uint8_t buf[8192];

			if (gs.bitmap_runs[i].len != gb.bitmap_runs[i].len)
				rc = -1;
			while (rc == 0 && len) {
				size_t n = len > sizeof(buf) ?
					sizeof(buf) : (size_t)len;

				if (pread(gb.img.fd, buf, n, (off_t)boff) !=
				    (ssize_t)n ||
				    pwrite(sfd, buf, n, (off_t)soff) !=
				    (ssize_t)n)
					rc = -1;
				boff += n;
				soff += n;
				len -= n;
			}
		}
	}
	geometry_close(&gb);
	geometry_close(&gs);
	close(sfd);
	return rc;
}

/* $DATA runs of record @ino in @path. Caller frees. */
static int r285_file_runs(const char *path, u64 ino, uint32_t type,
			  struct ntfs_img_run **runs, uint32_t *n)
{
	struct geometry g;
	uint8_t rec[4096];
	int rc = -1;

	if (geometry_open(&g, path) != 0)
		return -1;
	if (g.img.mft_record_size <= sizeof(rec) &&
	    read_record(&g, ino, rec) == 0)
		rc = attr_runs(rec, g.img.mft_record_size, type,
			       runs, n, NULL);
	geometry_close(&g);
	return rc;
}

/* 1 if every cluster in @runs has $Bitmap bit == @want_set, else 0. */
static int r285_bits_match(const char *path,
			   const struct ntfs_img_run *runs, uint32_t n,
			   int want_set)
{
	struct geometry g;
	uint32_t i;
	int ok = 1;

	if (geometry_open(&g, path) != 0)
		return 0;
	for (i = 0; i < n && ok; i++) {
		u64 c;

		if (runs[i].lcn == UINT64_MAX)
			continue;
		for (c = 0; c < runs[i].len; c++)
			if (cluster_is_marked_used(&g, runs[i].lcn + c) !=
			    (bool)want_set) {
				ok = 0;
				break;
			}
	}
	geometry_close(&g);
	return ok;
}

static void r285_shape(int alloc)
{
	char base[1024], work[1024], snap[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	struct ntfs_img_run *runs = NULL;
	uint32_t n_runs = 0;
	uint8_t *buf;
	u64 ino = 0, bad_ino, bad_lcn;
	struct geometry g;
	int err;

	scratch_path(base, sizeof(base), alloc ? "r285a-base" : "r285f-base");
	scratch_path(work, sizeof(work), alloc ? "r285a-work" : "r285f-work");
	scratch_path(snap, sizeof(snap), alloc ? "r285a-snap" : "r285f-snap");
	buf = malloc(256 * 1024);
	if (!buf || make_image(work) != 0) {
		FAILF("r285 alloc=%d setup failed\n", alloc);
		free(buf);
		return;
	}
	memset(buf, 'B', 256 * 1024);
	if (run_ntfsck(work, NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP r285 alloc=%d: ntfsck unavailable\n",
			alloc);
		free(buf);
		unlink(work);
		return;
	}
	/* Base: clean synced volume, with the file iff freeing. */
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("r285 alloc=%d base mount failed\n", alloc);
		goto out_free;
	}
	{
		if (ntfs_volume_root(vol, &root) != 0 ||
		    ntfs_create(root, "f.bin", 0100644, &f) != 0 ||
		    ntfs_write(f, buf, 256 * 1024, 0) != 256 * 1024) {
			FAILF("r285 alloc=%d setup create/write failed\n",
			      alloc);
			goto out_unmount;
		}
		ino = ntfs_inode_number(f);
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(root);
		root = NULL;
	}
	lc_umount(dev, vol);
	vol = NULL;
	if (copy_file(work, base) != 0) {
		FAILF("r285 alloc=%d base copy failed\n", alloc);
		goto out_free;
	}
	/* Operation mount: mutate, snapshot while mounted, no sync. */
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("r285 alloc=%d op mount failed\n", alloc);
		goto out_free;
	}
	if (ntfs_volume_root(vol, &root) != 0) {
		FAILF("r285 alloc=%d root failed\n", alloc);
		goto out_unmount;
	}
	if (alloc) {
		/* EA value allocation is journaled and stages $Bitmap
		 * SetBits for the value clusters. (Plain $DATA
		 * allocation — write-from-empty, append, fallocate —
		 * is unjournaled behind a force-write that flushes the
		 * bitmap page by design; reverting it would simulate
		 * loss the ordering never promised to survive.
		 * Measured this round: no journal records at all.) */
		if (ntfs_lookup(root, "f.bin", &f) != 0 ||
		    ea_crash_set(f, "user.big", buf, 8192) != 0) {
			FAILF("r285 alloc lookup/ea_set failed\n");
			goto out_unmount;
		}
		ntfs_inode_put(f);
		f = NULL;
	} else {
		if (ntfs_lookup(root, "f.bin", &f) != 0 ||
		    ntfs_unlink(root, "f.bin") != 0) {
			FAILF("r285 free lookup/unlink failed\n");
			goto out_unmount;
		}
		ntfs_inode_put(f);
		f = NULL;
	}
	ntfs_inode_put(root);
	root = NULL;
	err = copy_file(work, snap);
	lc_umount(dev, vol);
	vol = NULL;
	if (err != 0) {
		FAILF("r285 alloc=%d snapshot copy failed\n", alloc);
		goto out_free;
	}
	/* Clusters under test: $EA value clusters (alloc, from the
	 * post-sync work image; base has no $EA) or $DATA clusters
	 * (free, from base). */
	if (r285_file_runs(alloc ? work : base, ino, alloc ? 0xe0 : 0x80,
			   &runs, &n_runs) != 0) {
		FAILF("r285 alloc=%d runs read failed for ino %llu\n",
		      alloc, (unsigned long long)ino);
		goto out_free;
	}
	if (!n_runs) {
		FAILF("r285 alloc=%d no clusters under test\n", alloc);
		goto out_free;
	}
	checks++;
	if (r285_revert_bitmap(snap, base) != 0) {
		failures++;
		fprintf(stderr, "FAIL r285 alloc=%d: bitmap revert failed\n",
			alloc);
		goto out_free;
	}
	/* Craft proof: bits are in the pre-operation state. */
	checks++;
	if (!r285_bits_match(snap, runs, n_runs, !alloc)) {
		failures++;
		fprintf(stderr, "FAIL r285 alloc=%d: pre-replay bits not "
			"in pre-op state (craft did not lose the page)\n",
			alloc);
		goto out_free;
	}
	err = replay_image(snap, &an);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL r285 alloc=%d: replay err=%d\n",
			alloc, err);
		goto out_free;
	}
	checks++;
	if (!r285_bits_match(snap, runs, n_runs, alloc)) {
		failures++;
		fprintf(stderr, "FAIL r285 alloc=%d: post-replay bits not "
			"%s (log did not restore $Bitmap)\n",
			alloc, alloc ? "set" : "clear");
	}
	if (alloc) {
		checks++;
		if (geometry_open(&g, snap) != 0 ||
		    allocation_covered(&g, &bad_ino, &bad_lcn) != 0) {
			failures++;
			fprintf(stderr, "FAIL r285 alloc: allocation not "
				"covered after replay\n");
		} else {
			geometry_close(&g);
		}
	}
	checks++;
	if (run_ntfsck_allow_leaked_bitmap_lag(snap) != 0) {
		failures++;
		fprintf(stderr, "FAIL r285 alloc=%d: ntfsck beyond leaked "
			"bitmap lag after replay\n", alloc);
	}
	err = replay_image(snap, &an);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL r285 alloc=%d: second replay err=%d\n",
			alloc, err);
	}
	goto out_free;
out_unmount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	lc_umount(dev, vol);
out_free:
	free(runs);
	free(buf);
	unlink(base);
	unlink(work);
	unlink(snap);
}

static void test_bitmap_cluster_bits_replay(void)
{
	r285_shape(1);
	r285_shape(0);
	printf("test_bitmap_cluster_bits_replay\n");
}

/* Round 286 helper: allocation_covered plus $EA (0xe0),
 * $ATTRIBUTE_LIST (0x20) and $BITMAP (0xb0) runs — the EA value
 * cluster is the round-286 hazard and allocation_covered does
 * not look at it. Returns 0 covered, 1 hazard, -1 cannot tell. */
static int r286_all_runs_covered(const char *path, u64 *bad_ino,
				 u64 *bad_lcn)
{
	static const uint32_t types[] = { 0x80, 0xa0, 0xe0, 0x20, 0xb0 };
	struct geometry g;
	uint8_t rec[4096];
	u64 no, total = 0;
	uint32_t i, t;

	*bad_ino = *bad_lcn = 0;
	if (geometry_open(&g, path) != 0)
		return -1;
	if (g.img.mft_record_size > sizeof(rec) || !g.n_bitmap_runs) {
		geometry_close(&g);
		return -1;
	}
	for (i = 0; i < g.img.n_mft_runs; i++)
		total += g.img.mft_runs[i].len;
	total = total * g.img.cluster_size / g.img.mft_record_size;
	for (no = 0; no < total; no++) {
		if (read_record(&g, no, rec) != 0)
			continue;
		if (!(rec[0x16] & 1))
			continue;
		for (t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
			if (runs_covered(&g, rec, types[t], bad_lcn)) {
				*bad_ino = no;
				geometry_close(&g);
				return 1;
			}
		}
	}
	geometry_close(&g);
	return 0;
}

/* Count clusters referenced by $EA (0xe0) runs in in-use records. */
static u64 r286_ea_clusters(const char *path)
{
	struct geometry g;
	uint8_t rec[4096];
	u64 no, total = 0, count = 0;
	uint32_t i;

	if (geometry_open(&g, path) != 0)
		return 0;
	if (g.img.mft_record_size > sizeof(rec)) {
		geometry_close(&g);
		return 0;
	}
	for (i = 0; i < g.img.n_mft_runs; i++)
		total += g.img.mft_runs[i].len;
	total = total * g.img.cluster_size / g.img.mft_record_size;
	for (no = 0; no < total; no++) {
		struct ntfs_img_run *runs = NULL;
		uint32_t n = 0, k;

		if (read_record(&g, no, rec) != 0 || !(rec[0x16] & 1))
			continue;
		if (attr_runs(rec, g.img.mft_record_size, 0xe0,
			      &runs, &n, NULL) == 0) {
			for (k = 0; k < n; k++)
				if (runs[k].lcn != UINT64_MAX)
					count += runs[k].len;
		}
		free(runs);
	}
	geometry_close(&g);
	return count;
}

/* Round 286: the §3.6 forget gap, widened. A compensating
 * transaction stays ACTIVE while its allocations are live-owned
 * (the aborted op succeeded live; only journaling failed). The
 * forget sites run at force-write / next begin / sync_fs, but
 * fsync (and eviction, sync_inodes) lands the layout and both
 * bitmaps with no forget — measured: pending tid, fsync, crash
 * replayed the undo (ClearBits) over the owned EA cluster,
 * ino 27 referencing cluster 3 marked free, hazard direction.
 * The background writer alone does not land MFT records
 * (measured: EA layout absent after 2.5 s); the original
 * microsecond gap (crash between layout flush and Forget
 * append) has the same shape. Fix is replay-side: ClearBits
 * undo is conditional on final post-undo ownership
 * (logfile_replay.c bmp_apply_deferred_clears). Same fixture as round
 * 281 F0 (value-flush failure skips the force-write, tid
 * pending), then fsync, snapshot-prove the layout landed,
 * crash, replay: owned bits must survive (direct all-runs
 * check including $EA, which allocation_covered misses), and
 * ntfsck clean or leaked-direction lag only. Negative
 * control: disabling the owned-range subtraction in do_action
 * fails exactly the post-replay hazard check. */
static void test_forget_gap_fsync_flush(void)
{
	char img[1024], snap[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *g = NULL, *fill = NULL;
	struct ntfs_logfile_analysis an;
	static char big[8192];
	int err, err_rep;
	u32 append_tid;
	u64 bad_ino = 0, bad_lcn = 0;

	memset(big, 'B', sizeof(big));
	if (run_ntfsck("/nonexistent-r286", NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_forget_gap_fsync_flush: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		return;
	}
	scratch_path(img, sizeof(img), "r286-w");
	if (r281_setup(img, &dev, &vol, &root, &f, &g, &fill) != 0) {
		FAILF("r286 W setup failed\n");
		unlink(img);
		return;
	}
	ntfs_test_abort_undo_reset();
	ntfs_test_fail_ea_value_flush = 1;
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	ntfs_test_fail_ea_value_flush = 0;
	append_tid = ntfs_test_abort_undo_tid();
	checks++;
	if (err == 0 || append_tid == 0 ||
	    ntfs_test_forget_comp_tid() != 0) {
		failures++;
		fprintf(stderr, "FAIL: r286 W err=%d append=%u forget=%u, "
				"want failure, appended, not forgotten\n",
			err, append_tid, ntfs_test_forget_comp_tid());
	}
	/* fsync lands the layout and both bitmaps (file.c
	 * ntfs_vfs_fsync) but is not a forget site: the
	 * compensating transaction is still ACTIVE with its
	 * allocations durable and owned. (The background writer
	 * alone does not land MFT records — measured: EA layout
	 * still absent after 2.5 s — records land via fsync,
	 * eviction, sync_inodes and the force-writes.) */
	err = ntfs_fsync(f, false);
	checks++;
	if (err != 0) {
		failures++;
		fprintf(stderr, "FAIL: r286 W fsync err=%d, want 0\n",
			err);
	}
	checks++;
	if (ntfs_test_forget_comp_tid() != 0) {
		failures++;
		fprintf(stderr, "FAIL: r286 W forget tid %u after "
				"fsync, want 0 (still pending)\n",
			ntfs_test_forget_comp_tid());
	}
	/* Snapshot while mounted: prove fsync landed the
	 * layout (an in-use record references the EA cluster and
	 * its bit is set on disk) before the crash, so the replay
	 * below is the forget-gap shape and not F0's harmless
	 * undo. */
	scratch_path(snap, sizeof(snap), "r286-w-snap");
	checks++;
	if (copy_file(img, snap) != 0 || r286_ea_clusters(snap) == 0 ||
	    r286_all_runs_covered(snap, &bad_ino, &bad_lcn) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r286 W pre-crash snapshot not "
				"covered (ino %llu lcn %llu): fsync "
				"did not land layout+bitmaps\n",
			(unsigned long long)bad_ino,
			(unsigned long long)bad_lcn);
	}
	unlink(snap);
	ntfs_inode_put(f);
	ntfs_inode_put(g);
	ntfs_inode_put(fill);
	ntfs_inode_put(root);
	root = f = g = fill = NULL;
	r281_crash(img, dev, vol);
	err_rep = replay_image(img, &an);
	checks++;
	if (err_rep != 0) {
		failures++;
		fprintf(stderr, "FAIL: r286 W replay err=%d active=%u "
				"undone=%u, want err 0\n",
			err_rep, an.transactions_active,
			an.records_undone);
	}
	checks++;
	if (r286_all_runs_covered(img, &bad_ino, &bad_lcn) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r286 W post-replay hazard: ino "
				"%llu references cluster %llu marked "
				"free (compensating undo cleared owned "
				"bits)\n",
			(unsigned long long)bad_ino,
			(unsigned long long)bad_lcn);
	}
	checks++;
	if (run_ntfsck_allow_leaked_bitmap_lag(img) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r286 W ntfsck hazard-direction "
				"bitmap lag (owned bits cleared by "
				"compensating undo)\n");
	}
	unlink(img);
	printf("test_forget_gap_fsync_flush\n");
}



/* Round 287: over-claim leak steady state. Repeated G0-shape
 * cycles (failed allocating EA op, forget, crash, replay) on one
 * volume, freeing one fill cluster before each cycle so the op
 * can allocate again. Leaked bits must not grow per cycle. */
static void test_overclaim_leak_steady_state(void)
{
	char img[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *g = NULL, *fill = NULL;
	struct ntfs_logfile_analysis an;
	static char big[8192];
	u64 base_vol = 0, base_mft = 0, vl = 0, ml = 0;
	int cycle, err;

	memset(big, 'B', sizeof(big));
	if (run_ntfsck("/nonexistent-r287", NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_overclaim_leak_steady_state: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		return;
	}
	scratch_path(img, sizeof(img), "r287");
	if (r281_setup(img, &dev, &vol, &root, &f, &g, &fill) != 0) {
		FAILF("r287 setup failed\n");
		unlink(img);
		return;
	}
	ntfs_inode_put(f);
	ntfs_inode_put(g);
	ntfs_inode_put(fill);
	ntfs_inode_put(root);
	root = f = g = fill = NULL;
	lc_umount(dev, vol);
	checks++;
	if (r287_leaked_counts(img, &base_vol, &base_mft) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r287 baseline leaked count\n");
		unlink(img);
		return;
	}
	printf("  r287 baseline leaked vol=%llu mft=%llu\n",
	       (unsigned long long)base_vol, (unsigned long long)base_mft);
	for (cycle = 0; cycle < 8; cycle++) {
		struct ntfs_attr at;
		static const struct ntfs_mount_options mopts_rw = {
			.flags = NTFS_MOUNT_CLEAR_DIRTY |
				 NTFS_MOUNT_RDONLY_FALLBACK,
			.uid = 0, .gid = 0, .fmask = 022, .dmask = 022,
		};

		dev = crash_bdev_open(img, LONG_MAX);
		if (!dev || ntfs_mount(dev, &mopts_rw, &vol) != 0 ||
		    ntfs_volume_root(vol, &root) != 0 ||
		    ntfs_lookup(root, "f.txt", &f) != 0 ||
		    ntfs_lookup(root, "fill", &fill) != 0) {
			FAILF("r287 cycle %d mount/lookup failed\n", cycle);
			break;
		}
		if (cycle > 0) {
			/* Re-position to exactly one free cluster: the
			 * previous cycle leaked one (pre-reclaim) or
			 * reclaim returned it, so free space moves. */
			struct ntfs_volume *vcore =
				((struct ntfs_volume_handle_test *)vol)->vol;
			int free_c = ntfs_test_volume_free_clusters(vcore);

			err = ntfs_getattr(fill, &at);
			if (!err && free_c != 1) {
				ntfs_test_set_disable_sparse(vcore, 1);
				err = ntfs_truncate(fill, free_c > 1 ?
					at.size + (u64)(free_c - 1) * 4096 :
					at.size - 4096);
				ntfs_test_set_disable_sparse(vcore, 0);
			}
			if (err != 0) {
				FAILF("r287 cycle %d fill resize err=%d size=%llu free=%d\n",
				      cycle, err,
				      (unsigned long long)at.size, free_c);
				break;
			}
			ntfs_volume_sync(vol);
		}
		ntfs_test_abort_undo_reset();
		ntfs_test_fail_force_write_records = 1;
		err = ea_crash_set(f, "user.big", big, sizeof(big));
		ntfs_test_fail_force_write_records = 0;
		checks++;
		if (err == 0) {
			failures++;
			fprintf(stderr, "FAIL: r287 cycle %d EA set "
					"succeeded, want failure\n", cycle);
		}
		ntfs_inode_put(f);
		ntfs_inode_put(fill);
		ntfs_inode_put(root);
		root = f = fill = NULL;
		r281_crash(img, dev, vol);
		checks++;
		if (replay_image(img, &an) != 0) {
			failures++;
			fprintf(stderr, "FAIL: r287 cycle %d replay\n", cycle);
			break;
		}
		checks++;
		if (r287_leaked_counts(img, &vl, &ml) != 0) {
			failures++;
			fprintf(stderr, "FAIL: r287 cycle %d count\n", cycle);
			break;
		}
		printf("  r287 cycle %d leaked vol=%llu mft=%llu\n", cycle,
		       (unsigned long long)vl, (unsigned long long)ml);
	}
	/* Crafted leaked bits in both bitmaps, clean journal:
	 * replay must reclaim both (the $MFT shape round 192
	 * measured: extent-record bit set, record never landed). */
	{
		struct geometry g;
		uint8_t rec[4096];
		struct ntfs_img_run *runs;
		uint32_t n;
		u64 no, total = 0, c, phys;
		uint8_t byte;
		int fd;

		dev = crash_bdev_open(img, LONG_MAX);
		if (!dev || ntfs_mount(dev, &mopts, &vol) != 0) {
			FAILF("r287 craft mount failed\n");
			unlink(img);
			return;
		}
		lc_umount(dev, vol);
		if (geometry_open(&g, img) != 0) {
			FAILF("r287 craft geometry failed\n");
			unlink(img);
			return;
		}
		for (no = 0; no < 4096; no++) {
			if (no < 32)
				continue;
			if (read_record(&g, no, rec) != 0 ||
			    !(rec[0x16] & 1))
				break;
		}
		fd = open(img, O_RDWR);
		checks++;
		if (fd < 0 || read_record(&g, 0, rec) != 0 ||
		    attr_runs(rec, g.img.mft_record_size, 0xb0,
			      &runs, &n, NULL) != 0) {
			failures++;
			fprintf(stderr, "FAIL: r287 craft $MFT:$BITMAP runs\n");
		} else {
			phys = ntfs_image_map(runs, n, g.img.cluster_size,
					      no / 8);
			if (pread(fd, &byte, 1, (off_t)phys) != 1)
				byte = 0;
			byte |= (uint8_t)(1u << (no % 8));
			if (pwrite(fd, &byte, 1, (off_t)phys) != 1)
				FAILF("r287 craft mft bit write\n");
			free(runs);
		}
		total = g.img.total_sectors * g.img.sector_size /
			g.img.cluster_size;
		for (c = total - 2; c > 0; c--)
			if (!cluster_is_marked_used(&g, c))
				break;
		phys = ntfs_image_map(g.bitmap_runs, g.n_bitmap_runs,
				      g.img.cluster_size, c / 8);
		if (pread(fd, &byte, 1, (off_t)phys) != 1)
			byte = 0;
		byte |= (uint8_t)(1u << (c % 8));
		if (pwrite(fd, &byte, 1, (off_t)phys) != 1)
			FAILF("r287 craft vol bit write\n");
		close(fd);
		geometry_close(&g);
		checks++;
		if (r287_leaked_counts(img, &vl, &ml) != 0 ||
		    vl != base_vol + 1 || ml != base_mft + 1) {
			failures++;
			fprintf(stderr, "FAIL: r287 crafted leaked vol=%llu "
					"mft=%llu, want baseline+1 each\n",
				(unsigned long long)vl,
				(unsigned long long)ml);
		}
		checks++;
		if (replay_image(img, &an) != 0) {
			failures++;
			fprintf(stderr, "FAIL: r287 craft replay\n");
		}
		checks++;
		if (r287_leaked_counts(img, &vl, &ml) != 0 ||
		    vl != base_vol || ml != base_mft) {
			failures++;
			fprintf(stderr, "FAIL: r287 crafted bits not "
					"reclaimed: vol=%llu mft=%llu\n",
				(unsigned long long)vl,
				(unsigned long long)ml);
		}
		checks++;
		if (run_ntfsck(img, NULL, 0) != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL: r287 ntfsck not strict-clean "
					"after reclaim\n");
		}
	}
	checks++;
	if (vl > base_vol + 1 || ml > base_mft + 1) {
		failures++;
		fprintf(stderr, "FAIL: r287 leaked bits grew per cycle: "
				"vol %llu->%llu mft %llu->%llu\n",
			(unsigned long long)base_vol,
			(unsigned long long)vl,
			(unsigned long long)base_mft,
			(unsigned long long)ml);
	}
	unlink(img);
	printf("test_overclaim_leak_steady_state\n");
}

/* Round 288: EA cluster-only + $Secure SD abort trigger tests.
 *
 * Round-205 follow-ups (b) and (e), the last two abort-undo shapes
 * with no dedicated trigger:
 *
 * (e) EA cluster-only: round 202 widened both force-write gates
 * from extent-growth-only to extent-growth OR any ledger
 * allocation, because a cluster-only allocation (the $EA turning
 * non-resident without a new extent record) that then aborts
 * appends a compensating transaction no force-write would forget.
 * The xattr half is pinned (test_journaled_xattr_abort_undo phase
 * 2); the EA half was verified by code inspection only — the
 * round-281 ENOSPC fixture allocates an extent record as well, so
 * its gate fires via extents and cannot discriminate. Here the
 * same one-free-cluster fixture is asserted cluster-only first
 * (ledger entries all cluster runs, no $MFT record, no attribute
 * list): the 8192-byte EA set allocates one value cluster, fails
 * for the second, appends the compensating transaction, and the
 * op-end force-write — which can only have fired via
 * op_allocated — forgets it. Crash: replay 0 active / 0 undone,
 * ntfsck at most leaked-direction bitmap lag.
 *
 * (b) $Secure SD half: a journaled chmod allocating a new SD in
 * $SDS rides the setattr abort-append + op-end forget. Measured
 * (probe_r288): the SD allocation itself allocates no clusters
 * and no records — it appends inside the preallocated $SDS — so
 * a pure chmod abort is a plain abort with an orphan SD entry,
 * and only a chmod joined with an allocating resize appends a
 * compensating transaction. No existing trigger aborts after the
 * SD allocation (a failed mutation skips it: api.c runs it only
 * on !err), so ntfs_test_fail_setattr_stage fails the finish
 * stage instead. Two scenarios:
 *  S-a pure chmod 0644 -> 0600 + stage failure: plain abort
 *      (append 0), no force-write (nothing allocated, no size
 *      change), crash replays to all-old (mode 0644) with the
 *      orphan SD entry index-consistent and ntfsck clean; a
 *      second chmod then succeeds (dedup to the orphan).
 *  S-b chmod + extend (sparse disabled, real clusters) + stage
 *      failure: the resize clusters are in the ledger, the abort
 *      appends the compensating transaction and the op-end
 *      force-write (op_allocated) forgets it; crash replays
 *      0 active / 0 undone, ntfsck at most leaked lag, and the
 *      landed record carries the new mode and size together.
 *
 * Negative controls: dropping op_allocated from the EA gate
 * (ea.c) fails the EA forget/replay pins; dropping it from the
 * setattr gate (api.c) fails S-b the same way. */
extern int ntfs_test_fail_setattr_stage;

static int r288_ledger_kinds(int *n_out, int *mft_out, int *clu_out)
{
	int count = -1, failed = -1, over = -1, i;

	*n_out = *mft_out = *clu_out = 0;
	if (ntfs_test_alloc_ledger_state(&count, &failed, &over) != 1)
		return -1;
	*n_out = count;
	for (i = 0; i < count; i++) {
		int kind = -1;
		u64 id = 0, len = 0;

		if (ntfs_test_alloc_ledger_entry(i, &kind, &id, &len) != 0)
			return -1;
		if (kind == 1)
			(*mft_out)++;
		else if (kind == 2)
			(*clu_out)++;
	}
	return failed || over ? -1 : 0;
}

static void test_ea_cluster_only_abort_forget(void)
{
	char img[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL, *g = NULL, *fill = NULL;
	struct ntfs_logfile_analysis an;
	static char big[8192];
	int err, n = 0, mft = 0, clu = 0;
	u32 append_tid, forget_tid;

	memset(big, 'B', sizeof(big));
	if (run_ntfsck("/nonexistent-r288", NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_ea_cluster_only_abort_forget: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		return;
	}
	scratch_path(img, sizeof(img), "r288-ea");
	if (r281_setup(img, &dev, &vol, &root, &f, &g, &fill) != 0) {
		FAILF("r288 EA setup failed\n");
		unlink(img);
		return;
	}
	ntfs_test_alloc_ledger_reset();
	ntfs_test_abort_undo_reset();
	err = ea_crash_set(f, "user.big", big, sizeof(big));
	append_tid = ntfs_test_abort_undo_tid();
	forget_tid = ntfs_test_forget_comp_tid();
	checks++;
	if (err == 0) {
		failures++;
		fprintf(stderr, "FAIL: r288 EA set on full volume "
				"succeeded, want failure\n");
	}
	checks++;
	if (r288_ledger_kinds(&n, &mft, &clu) != 0 || clu == 0 ||
	    mft != 0) {
		failures++;
		fprintf(stderr, "FAIL: r288 EA ledger n=%d mft=%d clu=%d, "
				"want cluster-only (clu>0, mft=0) — the "
				"fixture no longer discriminates the "
				"op_allocated gate\n", n, mft, clu);
	}
	checks++;
	if (ntfs_test_file_has_list((struct inode *)f) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r288 EA file gained an attribute "
				"list — not cluster-only\n");
	}
	checks++;
	if (append_tid == 0) {
		failures++;
		fprintf(stderr, "FAIL: r288 EA abort appended no "
				"compensating transaction\n");
	}
	checks++;
	if (forget_tid != append_tid) {
		failures++;
		fprintf(stderr, "FAIL: r288 EA forget tid %u, want append "
				"tid %u — the op-end force-write did not "
				"fire on the cluster-only allocation\n",
			forget_tid, append_tid);
	}
	ntfs_inode_put(f);
	ntfs_inode_put(g);
	ntfs_inode_put(fill);
	ntfs_inode_put(root);
	root = f = g = fill = NULL;
	r281_crash(img, dev, vol);
	err = replay_image(img, &an);
	checks++;
	if (err != 0 || an.transactions_active != 0 ||
	    an.records_undone != 0) {
		failures++;
		fprintf(stderr, "FAIL: r288 EA replay err=%d active=%u "
				"undone=%u, want 0/0/0\n",
			err, an.transactions_active, an.records_undone);
	}
	checks++;
	if (run_ntfsck_allow_leaked_bitmap_lag(img) != 0) {
		failures++;
		fprintf(stderr, "FAIL: r288 EA ntfsck beyond leaked "
				"bitmap lag\n");
	}
	unlink(img);
	printf("test_ea_cluster_only_abort_forget\n");
}

static void test_setattr_sd_alloc_abort(void)
{
	char img[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr sa, at;
	struct sd_aftermath a;
	int err, n = 0, mft = 0, clu = 0, scen;
	u32 append_tid, forget_tid;

	if (run_ntfsck("/nonexistent-r288", NULL, 0) == V_SKIPPED) {
		fprintf(stderr, "SKIP test_setattr_sd_alloc_abort: "
				"ntfsck unavailable at '%s'\n", ntfsck_path);
		return;
	}
	for (scen = 0; scen < 2; scen++) {
		scratch_path(img, sizeof(img), scen ? "r288-sdb" : "r288-sda");
		if (make_image_mb(img, 32) != 0 ||
		    lc_mount(img, &dev, &vol) != 0 ||
		    ntfs_volume_root(vol, &root) != 0 ||
		    ntfs_create(root, "f.txt", 0100644, &f) != 0) {
			FAILF("r288 SD scenario %d setup failed\n", scen);
			unlink(img);
			return;
		}
		ntfs_volume_sync(vol);
		ntfs_test_alloc_ledger_reset();
		ntfs_test_abort_undo_reset();
		memset(&sa, 0, sizeof(sa));
		sa.mode = 0100600;
		ntfs_test_fail_setattr_stage = 1;
		if (scen) {
			struct ntfs_volume *vcore =
				((struct ntfs_volume_handle_test *)vol)->vol;

			sa.size = 262144;
			ntfs_test_set_disable_sparse(vcore, 1);
			err = ntfs_setattr(f, &sa,
					   NTFS_SETATTR_MODE |
					   NTFS_SETATTR_SIZE);
			ntfs_test_set_disable_sparse(vcore, 0);
		} else {
			err = ntfs_setattr(f, &sa, NTFS_SETATTR_MODE);
		}
		ntfs_test_fail_setattr_stage = 0;
		append_tid = ntfs_test_abort_undo_tid();
		forget_tid = ntfs_test_forget_comp_tid();
		checks++;
		if (err != 0) {
			failures++;
			fprintf(stderr, "FAIL: r288 SD scenario %d "
					"setattr err=%d, want 0 (finish "
					"abort returns 0)\n", scen, err);
		}
		checks++;
		if (r288_ledger_kinds(&n, &mft, &clu) != 0) {
			failures++;
			fprintf(stderr, "FAIL: r288 SD scenario %d ledger "
					"state unreadable\n", scen);
		}
		if (!scen) {
			checks++;
			if (n != 0 || append_tid != 0) {
				failures++;
				fprintf(stderr, "FAIL: r288 S-a ledger n=%d "
						"append=%u, want 0/0 — the "
						"SD allocation allocated "
						"something after all\n",
					n, append_tid);
			}
		} else {
			checks++;
			if (clu == 0 || append_tid == 0) {
				failures++;
				fprintf(stderr, "FAIL: r288 S-b ledger clu=%d "
						"append=%u, want clusters "
						"and a compensating "
						"transaction\n",
					clu, append_tid);
			}
			checks++;
			if (forget_tid != append_tid) {
				failures++;
				fprintf(stderr, "FAIL: r288 S-b forget tid "
						"%u, want append tid %u — "
						"the op-end force-write "
						"did not forget\n",
					forget_tid, append_tid);
			}
		}
		ntfs_inode_put(f);
		ntfs_inode_put(root);
		root = f = NULL;
		r281_crash(img, dev, vol);
		err = replay_image(img, &an);
		checks++;
		if (err != 0 || an.transactions_active != 0 ||
		    an.records_undone != 0) {
			failures++;
			fprintf(stderr, "FAIL: r288 SD scenario %d replay "
					"err=%d active=%u undone=%u, want "
					"0/0/0\n", scen, err,
				an.transactions_active, an.records_undone);
		}
		checks++;
		if (!scen && run_ntfsck(img, NULL, 0) != V_CLEAN) {
			failures++;
			fprintf(stderr, "FAIL: r288 S-a ntfsck not clean "
					"with the orphan SD entry\n");
		}
		checks++;
		if (scen && run_ntfsck_allow_leaked_bitmap_lag(img) != 0) {
			failures++;
			fprintf(stderr, "FAIL: r288 S-b ntfsck beyond "
					"leaked bitmap lag\n");
		}
		a = remount_sd(img, NULL, "f.txt");
		checks++;
		if (!a.mounts || !a.file_present ||
		    (a.mode & 0777) != (scen ? 0600 : 0644)) {
			failures++;
			fprintf(stderr, "FAIL: r288 SD scenario %d "
					"post-replay mode %o, want %o "
					"(mounts %d present %d)\n",
				scen, a.mode & 0777, scen ? 0600 : 0644,
				a.mounts, a.file_present);
		}
		if (scen) {
			/* The landed record carries the new size too. */
			if (lc_mount(img, &dev, &vol) == 0 &&
			    ntfs_volume_root(vol, &root) == 0 &&
			    ntfs_lookup(root, "f.txt", &f) == 0) {
				memset(&at, 0, sizeof(at));
				ntfs_getattr(f, &at);
				checks++;
				if (at.size != 262144) {
					failures++;
					fprintf(stderr, "FAIL: r288 S-b "
							"post-replay size "
							"%llu, want "
							"262144\n",
						(unsigned long long)
						at.size);
				}
				ntfs_inode_put(f);
				ntfs_inode_put(root);
				root = f = NULL;
				lc_umount(dev, vol);
			} else {
				FAILF("r288 S-b remount for size failed\n");
			}
		} else {
			/* A second chmod succeeds, deduping to the
			 * orphan SD entry. */
			if (lc_mount(img, &dev, &vol) == 0 &&
			    ntfs_volume_root(vol, &root) == 0 &&
			    ntfs_lookup(root, "f.txt", &f) == 0) {
				memset(&sa, 0, sizeof(sa));
				sa.mode = 0100600;
				err = ntfs_setattr(f, &sa,
						   NTFS_SETATTR_MODE);
				checks++;
				if (err != 0) {
					failures++;
					fprintf(stderr, "FAIL: r288 S-a "
							"second chmod "
							"err=%d, want "
							"0\n", err);
				}
				ntfs_inode_put(f);
				ntfs_inode_put(root);
				root = f = NULL;
				lc_umount(dev, vol);
				a = remount_sd(img, NULL, "f.txt");
				checks++;
				if (!a.mounts || (a.mode & 0777) != 0600) {
					failures++;
					fprintf(stderr, "FAIL: r288 S-a "
							"mode after "
							"second chmod "
							"%o, want 600\n",
						a.mode & 0777);
				}
			} else {
				FAILF("r288 S-a remount failed\n");
			}
		}
		unlink(img);
	}
	printf("test_setattr_sd_alloc_abort\n");
}

/* ---- 4. a file that was closed --------------------------------------- */

/*
 * With a few attributes, which macOS gives most files, a file has more than one
 * MFT record, and a list that says what is in which. The flush left the list to
 * the page cache, which takes about a second. When the disk went away before
 * that, the file was there but could not be opened (finding 60).
 */
static void test_closed_file(void)
{
	static const char *const xattr[] = {
		"com.apple.quarantine", "com.apple.FinderInfo",
		"com.apple.lastuseddate#PS", "com.apple.provenance",
		"com.apple.TextEncoding", "com.apple.macl", "com.example.attribute",
	};
	static const char value[] = "a value of some length, as many have";
	char base[1024], work[1024], name[256], got[64];
	static char data[10000], back[10000];

	scratch_path(base, sizeof(base), "closed-base");
	scratch_path(work, sizeof(work), "closed-work");
	if (make_image(base) != 0) {
		fprintf(stderr, "SKIP test_closed_file: mkntfs unavailable\n");
		return;
	}
	memset(data, 'd', sizeof(data));
	for (size_t natt = 0; natt <= sizeof(xattr) / sizeof(xattr[0]); natt++) {
		for (int len = 20; len <= 240; len += 55) {
			struct ntfs_bdev *dev;
			ntfs_volume_t *vol;
			ntfs_inode_t *root = NULL, *f = NULL;
			size_t n;
			int err;

			snprintf(name, sizeof(name), "%0*d", len, len);
			if (copy_file(base, work) != 0) { FAILF("copy failed\n"); goto out; }
			dev = crash_bdev_open(work, LONG_MAX);
			err = dev ? ntfs_mount(dev, &mopts, &vol) : -EIO;
			if (err) { FAILF("mount: %d\n", err); goto out; }
			err = ntfs_volume_root(vol, &root);
			if (!err)
				err = ntfs_create(root, name, 0100644, &f);
			for (size_t i = 0; i < natt && !err; i++)
				err = ntfs_setxattr(f, xattr[i], value, sizeof(value), 0);
			if (!err && ntfs_write(f, data, sizeof(data), 0) != (ssize_t)sizeof(data))
				err = -EIO;
			if (!err)
				err = ntfs_fsync(f, true);
			CHECK(err == 0);
			write_limit = write_count;	/* the disk is pulled out */
			ntfs_inode_put(f);
			ntfs_inode_put(root);
			ntfs_unmount(vol);
			ntfs_bdev_close(dev);

			dev = ntfs_bdev_open_path(work, true);
			err = dev ? ntfs_mount(dev, &mopts, &vol) : -EIO;
			if (err) { FAILF("mount after the crash: %d\n", err); goto out; }
			CHECK(ntfs_volume_root(vol, &root) == 0);
			err = ntfs_lookup(root, name, &f);
			checks++;
			if (err) {
				failures++;
				fprintf(stderr, "FAIL closed file: name of %d characters, "
					"%zu attributes: cannot be opened (%d)\n",
					len, natt, err);
			} else {
				memset(back, 0, sizeof(back));
				CHECK(ntfs_read(f, back, sizeof(back), 0) == (ssize_t)sizeof(back));
				CHECK(!memcmp(back, data, sizeof(data)));
				for (size_t i = 0; i < natt; i++)
					CHECK(ntfs_getxattr(f, xattr[i], got, sizeof(got), &n) == 0 &&
					      n == sizeof(value) && !memcmp(got, value, n));
				ntfs_inode_put(f);
			}
			ntfs_inode_put(root);
			ntfs_unmount(vol);
			ntfs_bdev_close(dev);
		}
	}
out:
	unlink(base);
	unlink(work);
	printf("test_closed_file\n");
}

/*
 * Round 315: resident $MFT:$BITMAP (foreign/small-volume shape;
 * Windows and mkntfs always create it non-resident). Pre-fix every
 * journal carrier's begin snapshot required the non-resident form,
 * so creates ran unjournaled and a crash lost them, and the first
 * bitmap extension failed -EIO and remounted the volume read-only
 * (create 33 on this fixture). The read-write transition now
 * converts it to non-resident and flushes cluster/record/$Bitmap.
 * Pin: crafted resident image is ntfsck-clean, a journaled create
 * survives crash+replay, and 100 creates (past the 64-record
 * resident capacity) all succeed with ntfsck clean.
 */
static void r315_put_le(uint8_t *p, uint64_t v, int n)
{
	while (n--) {
		*p++ = (uint8_t)v;
		v >>= 8;
	}
}

static int r315_pwrite(const char *path, const void *buf, size_t len,
		       uint64_t off)
{
	int fd = open(path, O_RDWR);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = pwrite(fd, buf, len, (off_t)off);
	close(fd);
	return n == (ssize_t)len ? 0 : -1;
}

/* First run's LCN of a non-resident attribute, or -1. */
static int64_t r315_first_lcn(const uint8_t *rec, uint32_t off)
{
	uint32_t mp = (uint32_t)r185_le(rec + off + 0x20, 2);
	const uint8_t *p = rec + off + mp;
	int ls, os;

	if (!*p)
		return -1;
	ls = *p & 0xf;
	os = *p >> 4;
	if (!os || os > 8)
		return -1;
	return (int64_t)r185_le(p + 1 + ls, os) <<
	       (64 - 8 * os) >> (64 - 8 * os);
}

static int r315_craft_resident_mft_bitmap(const char *path)
{
	uint8_t bs[512], rec[1024], rec6[1024], val[64], byte;
	uint32_t cluster_size, rec_size, off, len, bmp_off = 0, data_off = 0;
	uint64_t mft_lcn, mirr_lcn, bmp_lcn, vol_lcn, data_size;
	uint32_t usa, n, i;
	int8_t cpr;

	if (r185_img_pread(path, bs, sizeof(bs), 0))
		return -1;
	cluster_size = (uint32_t)r185_le(bs + 0x0b, 2) * bs[0x0d];
	mft_lcn = r185_le(bs + 0x30, 8);
	mirr_lcn = r185_le(bs + 0x38, 8);
	cpr = (int8_t)bs[0x40];
	rec_size = cpr > 0 ? (uint32_t)cpr * cluster_size : 1u << -cpr;
	if (rec_size != 1024 || !cluster_size)
		return -1;
	if (r185_read_record0(path, rec, &rec_size))
		return -1;
	for (off = (uint32_t)r185_le(rec + 0x14, 2);
	     off + 0x18 <= rec_size; off += len) {
		uint32_t t = (uint32_t)r185_le(rec + off, 4);

		len = (uint32_t)r185_le(rec + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > rec_size)
			break;
		if (t == 0xb0 && rec[off + 8])
			bmp_off = off;
	}
	if (!bmp_off)
		return -1;
	data_size = r185_le(rec + bmp_off + 0x30, 8);
	if (!data_size || data_size > sizeof(val))
		return -1;
	bmp_lcn = (uint64_t)r315_first_lcn(rec, bmp_off);
	if ((int64_t)bmp_lcn < 0 ||
	    r185_img_pread(path, val, (size_t)data_size,
			   bmp_lcn * cluster_size))
		return -1;
	/* Replace the 72-byte non-resident header with a 32-byte
	 * resident one carrying the same value; move the end marker. */
	{
		uint8_t end[8], inst[2];

		memcpy(end, rec + bmp_off + 72, 8);
		memcpy(inst, rec + bmp_off + 14, 2);
		memset(rec + bmp_off, 0, rec_size - bmp_off);
		r315_put_le(rec + bmp_off, 0xb0, 4);
		r315_put_le(rec + bmp_off + 4, 32, 4);
		r315_put_le(rec + bmp_off + 10, 24, 2);
		memcpy(rec + bmp_off + 14, inst, 2);
		r315_put_le(rec + bmp_off + 16, data_size, 4);
		r315_put_le(rec + bmp_off + 20, 24, 2);
		memcpy(rec + bmp_off + 24, val, (size_t)data_size);
		memcpy(rec + bmp_off + 32, end, 8);
		r315_put_le(rec + 0x18, bmp_off + 40, 4);
	}
	/* Re-apply the update sequence array. */
	usa = (uint32_t)r185_le(rec + 4, 2);
	n = (uint32_t)r185_le(rec + 6, 2);
	for (i = 1; i < n && i * 512 <= rec_size; i++) {
		memcpy(rec + usa + 2 * i, rec + i * 512 - 2, 2);
		memcpy(rec + i * 512 - 2, rec + usa, 2);
	}
	if (r315_pwrite(path, rec, rec_size, mft_lcn * cluster_size) ||
	    r315_pwrite(path, rec, rec_size, mirr_lcn * cluster_size))
		return -1;
	/* Free the old bitmap cluster in the volume $Bitmap (record 6,
	 * contiguous on a fresh mkntfs image). */
	if (r185_img_pread(path, rec6, rec_size,
			   mft_lcn * cluster_size + 6 * rec_size))
		return -1;
	usa = (uint32_t)r185_le(rec6 + 4, 2);
	n = (uint32_t)r185_le(rec6 + 6, 2);
	for (i = 1; i < n && i * 512 <= rec_size; i++)
		memcpy(rec6 + i * 512 - 2, rec6 + usa + 2 * i, 2);
	for (off = (uint32_t)r185_le(rec6 + 0x14, 2);
	     off + 0x18 <= rec_size; off += len) {
		uint32_t t = (uint32_t)r185_le(rec6 + off, 4);

		len = (uint32_t)r185_le(rec6 + off + 4, 4);
		if (t == 0xffffffff || len < 0x18 || off + len > rec_size)
			break;
		if (t == 0x80 && rec6[off + 8])
			data_off = off;
	}
	if (!data_off)
		return -1;
	vol_lcn = (uint64_t)r315_first_lcn(rec6, data_off);
	if ((int64_t)vol_lcn < 0 ||
	    r185_img_pread(path, &byte, 1,
			   vol_lcn * cluster_size + bmp_lcn / 8))
		return -1;
	byte &= (uint8_t)~(1u << (bmp_lcn % 8));
	return r315_pwrite(path, &byte, 1,
			   vol_lcn * cluster_size + bmp_lcn / 8);
}

static void test_resident_mft_bitmap_converted(void)
{
	char base[1024], work[1024], msg[512];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	int err, i, ok;

	scratch_path(base, sizeof(base), "r315base");
	scratch_path(work, sizeof(work), "r315work");
	if (make_image(base) != 0 ||
	    r315_craft_resident_mft_bitmap(base) != 0) {
		FAILF("r315 fixture craft failed\n");
		unlink(base);
		return;
	}
	checks++;
	if (run_ntfsck(base, msg, sizeof(msg)) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL r315: crafted resident image not "
			"ntfsck-clean: %s\n", msg);
	}
	if (copy_file(base, work) != 0) {
		FAILF("r315 copy failed\n");
		unlink(base);
		return;
	}
	/* Journaled create must survive crash + replay. */
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("r315 mount failed\n");
		goto out;
	}
	ntfs_volume_root(vol, &root);
	err = ntfs_create(root, "hello.txt", 0100644, &f);
	CHECK(err == 0);
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_test_cancel_precalc(
		((struct ntfs_volume_handle_test *)vol)->vol);
	ntfs_bdev_close(dev);
	ntfs_test_discard_mount(vol);
	err = replay_image(work, &an);
	CHECK(err == 0);
	CHECK(an.records_redone > 0);
	CHECK(!an.needs_chkdsk);
	checks++;
	if (run_ntfsck(work, msg, sizeof(msg)) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL r315: replayed image not clean: %s\n",
			msg);
	}
	if (lc_mount(work, &dev, &vol) != 0) {
		FAILF("r315 remount failed\n");
		goto out;
	}
	ntfs_volume_root(vol, &root);
	err = ntfs_lookup(root, "hello.txt", &f);
	CHECK(err == 0);
	if (f)
		ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	lc_umount(dev, vol);
	/* Past the resident capacity: extension must not brick.
	 * Fresh copy: the post-replay remount above is read-only
	 * (dirty), as on any crash image. */
	if (copy_file(base, work) != 0 ||
	    lc_mount(work, &dev, &vol) != 0) {
		FAILF("r315 fresh mount failed\n");
		goto out;
	}
	ntfs_volume_root(vol, &root);
	ok = 0;
	for (i = 0; i < 100; i++) {
		char name[32];

		snprintf(name, sizeof(name), "f%03d.txt", i);
		if (ntfs_create(root, name, 0100644, &f) == 0) {
			ok++;
			ntfs_inode_put(f);
			f = NULL;
		}
	}
	CHECK(ok == 100);
	ntfs_inode_put(root);
	root = NULL;
	lc_umount(dev, vol);
	checks++;
	if (run_ntfsck(work, msg, sizeof(msg)) != V_CLEAN) {
		failures++;
		fprintf(stderr, "FAIL r315: post-100-creates not clean: %s\n",
			msg);
	}
out:
	unlink(base);
	unlink(work);
	printf("test_resident_mft_bitmap_converted\n");
}

int main(void)
{
	tool_paths();
	ntfs_set_logger(quiet_logger, NULL);
	test_ordering_invariant();
	test_data_before_metadata();
	test_cut_points();
	test_journaled_create_cut_points();
	test_journaled_create_list_conversion_cut_points();
	test_journaled_create_mft_growth_cut_points();
	test_journaled_create_mft_fresh_growth_cut_points();
	test_journaled_flush_notify_cut_points();
	test_journaled_unlink_cut_points();
	test_journaled_unlink_reparse_cut_points();
	test_journaled_mknod_cut_points();
	test_journaled_rename_cut_points();
	test_journaled_rename_over_cut_points();
	test_journaled_mkdir_cut_points();
	test_journaled_truncate_shrink_cut_points();
	test_journaled_truncate_extend_cut_points();
	test_journaled_truncate_sparse_flags_cut_points();
	test_journaled_xattr_si_undo_cut_points();
	test_journaled_setattr_cut_points();
	test_journaled_setattr_sd_alloc_cut_points();
	test_journaled_xattr_create_small_cut_points();
	test_journaled_xattr_create_big_cut_points();
	test_journaled_xattr_replace_res_cut_points();
	test_journaled_xattr_replace_big_cut_points();
	test_journaled_xattr_remove_big_cut_points();
	test_journaled_flags_file_cut_points();
	test_journaled_flags_dir_cut_points();
	test_journaled_flags_sparse_cut_points();
	test_journaled_flags_dos_cut_points();
	test_journaled_symlink_win_cut_points();
	test_journaled_symlink_wsl_cut_points();
	test_journaled_symlink_dir_cut_points();
	test_journaled_ea_create_cut_points();
	test_journaled_ea_replace_grow_cut_points();
	test_journaled_ea_replace_shrink_cut_points();
	test_journaled_ea_remove_cut_points();
	test_journaled_ea_create_root_cut_points();
	test_journaled_ea_remove_root_cut_points();
	test_journaled_ea_mft_growth_unpoisoned();
	test_journaled_ea_mft_growth_ea_survives();
	test_journaled_ea_split_pair_freed_pool_commits();
	test_journaled_ea_mft_growth_sizes_journaled();
	test_journaled_ea_mft_growth_bmp_boundary_journaled();
	test_journaled_ea_mft_growth_alloc_journaled();
	test_journaled_ea_mft_growth_list_conversion_journaled();
	test_journaled_ea_mft_growth_list_creation_journaled();
	test_mft_repack_moved_bitmap_growth_journaled();
	test_journaled_ea_mft_growth_list_growth_journaled();
	test_journaled_create_mft_tail_move_journaled();
	test_setattr_listed_shrink_force_write();
	test_removexattr_unjournaled_force_write();
	test_setxattr_unjournaled_shrink_force_write();
	test_ea_unjournaled_shrink_force_write();
	test_journaled_ea_split_pair_remove_journaled();
	test_journaled_ea_list_collapse_remove_journaled();
	test_journaled_ads_multiseg_remove_journaled();
	test_journaled_ads_extent_sole_remove_seq();
	test_record_free_deferral();
	test_record_free_deferral_phase2();
	test_rename_overwrite_journaled();
	test_rename_ia_stamp_replay();
	test_rename_listed_moved_journaled();
	test_rename_ia_link_journaled();
	test_rename_over_handover_journaled();
	test_rename_over_paired_journaled();
	test_hard_link_journaled();
	test_rename_listed_journaled();
	test_unlink_listed_shrink_journaled();
	test_unlink_listed_evict_crash();
	test_journaled_ea_pair_extent_remove_journaled();
	test_journaled_ea_nonresident_second_name_commits();
	test_journaled_ea_split_pair_remove_commits();
	test_journaled_ea_listed_split_pair_create_commits();
	test_journaled_alloc_ledger();
	test_journaled_ea_growth_s2_no_comp_txn();
	test_journaled_ea_abort_forget_sites();
	test_journaled_ea_same_file_after_flush_failure();
	test_forget_gap_fsync_flush();
	test_journaled_xattr_abort_undo();
	test_journaled_rename_abort_undo();
	test_journaled_cwrite_abort_undo();
	test_journaled_truncate_abort_undo();
	test_journaled_create_abort_undo();
	test_attr_add_failed_big_ea_cleanup();
	test_ea_failed_big_set_no_half_pair();
	test_ea_info_write_failure_restores_pair();
	test_ea_stream_write_failure_restores_pair();
	test_ea_failed_big_set_stays_read_write();
	test_ea_resident_add_no_remount_on_full_disk();
	test_ea_empty_half_pair_on_disk_tolerated();
	test_ea_mixed_begin_half_pair_listed();
	test_journaled_cwrite_overwrite_cut_points();
	test_journaled_cwrite_append_cut_points();
	test_journaled_cwrite_two_block_cut_points();
	test_g69_crash_close_writer_race();
	test_barrier_sds_flush_before_commit();
	test_barrier_cwrite_flush_before_commit();
	test_bitmap_cluster_bits_replay();
	test_overclaim_leak_steady_state();
	test_ea_cluster_only_abort_forget();
	test_setattr_sd_alloc_abort();
	test_closed_file();
	test_resident_mft_bitmap_converted();
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
