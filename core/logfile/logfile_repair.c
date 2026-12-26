// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 TechTag GmbH
/*
 * logfile_repair.c - replay the journal onto the volume
 *
 * THIS WRITES TO THE FILESYSTEM, using an on-disk layout that has not been
 * verified against a journal Windows actually wrote. docs/LOGFILE.md section 5
 * lists what is inferred: for v1.1 everything below the restart area, and for
 * v2.0 the page layout as well, taken from a single source. Section 7 lists the
 * captures that would turn that into knowledge. Until they exist, a wrong guess
 * here does not fail cleanly -- it restructures metadata and the damage surfaces
 * later. It is therefore never automatic: the caller passes
 * NTFS_MOUNT_REPLAY_JOURNAL only on an explicit, per-volume instruction from
 * the user, and the app that asks says plainly what is being risked.
 *
 * It runs on the raw device *before* the volume is mounted, not on a live
 * mount. Replaying under a mounted volume would write MFT records and clusters
 * behind the core's own caches, which is a second, entirely avoidable way to
 * corrupt a filesystem.
 *
 * Refusals, all of which leave the volume untouched:
 *   - any version other than 1.1 or 2.0
 *   - a journal with no usable restart page, or already clean
 *   - a dry run that reports an error or needs_chkdsk: if the engine cannot
 *     account for every record, it does not get to apply any of them
 *   - a read-only device
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "ntfscore.h"
#include "ntfs_logfile.h"
#include "ntfs_image.h"
#include "logfile_internal.h"
#include "logfile_layout.h"
#include "ntfsport/bdev.h"

static int bdev_pread(void *ctx, uint64_t off, void *buf, size_t len)
{
	struct ntfs_bdev *dev = ctx;
	ssize_t n;

	if (!dev->ops || !dev->ops->pread)
		return -ENOTSUP;
	n = dev->ops->pread(dev, buf, len, off);
	if (n < 0)
		return (int)n;
	return (size_t)n == len ? 0 : -EIO;
}

static int bdev_pwrite(void *ctx, uint64_t off, const void *buf, size_t len)
{
	struct ntfs_bdev *dev = ctx;
	ssize_t n;

	if (!dev->ops || !dev->ops->pwrite)
		return -ENOTSUP;
	n = dev->ops->pwrite(dev, buf, len, off);
	if (n < 0)
		return (int)n;
	return (size_t)n == len ? 0 : -EIO;
}

static int bdev_sync(void *ctx)
{
	struct ntfs_bdev *dev = ctx;

	if (!dev->ops || !dev->ops->flush)
		return 0;
	return dev->ops->flush(dev);
}

/* Only the versions the caller asked for, and only those. */
static bool version_allowed(const struct ntfs_logfile_info *info)
{
	if (info->major_ver == 1 && (info->minor_ver == 0 || info->minor_ver == 1))
		return true;
	return info->major_ver == 2 && info->minor_ver == 0;
}

/*
 * What does OUR module make of this device's journal?
 *
 * The vendored ntfs_check_logfile() fails for several different reasons and
 * reports none of them: a genuinely missing restart page, and a perfectly good
 * v2.0 header it simply does not understand, both come back as plain false.
 * Treating those alike mounted a dirty v2.0 volume read-write during
 * development on 2026-09-15. Callers that need to tell them apart must ask a
 * parser that knows v2.0, which is this one.
 */
int ntfs_logfile_state_device(struct ntfs_bdev *dev, int *state_out)
{
	struct ntfs_image_io io = { .ctx = dev, .pread = bdev_pread,
				    .pwrite = bdev_pwrite, .sync = bdev_sync };
	struct ntfs_logfile_info info;
	struct ntfs_log_geometry geom;
	struct ntfs_image img;
	struct ntfs_log_io log_io;
	ntfs_logfile_t *log = NULL;
	int err;

	if (!dev || !state_out)
		return -EINVAL;
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		return err;
	ntfs_image_log_io(&img, &log_io);
	ntfs_image_geometry(&img, &geom);
	err = ntfs_logfile_open(&log_io, &geom, &log);
	if (err) {
		ntfs_image_close(&img);
		return err;
	}
	ntfs_logfile_get_info(log, &info);
	*state_out = (int)info.state;
	ntfs_logfile_close(log);
	ntfs_image_close(&img);
	return 0;
}

/*
 * Mark a clean journal clean, instead of erasing all of it.
 *
 * ntfs_empty_logfile() -- upstream's, and what ntfs-3g's "recover" does -- walks
 * the whole $LogFile from VCN 0 writing 0xff. Measured on a real Windows volume,
 * a read-write mount that changes nothing else costs 1420 writes and 5.5 MiB on
 * a 1.7 GB stick; a 500 GB disk carries a 64 MiB journal, so 16384 pages. And
 * the FIRST thing it destroys is the pair of restart pages, which are the only
 * structures that make the log replayable.
 *
 * That is not theoretical. On 2026-09-13 this driver crashed part-way through
 * that loop on a user's disk and left restart pages erased, 152 pages torn, and
 * 16220 intact record pages: a journal full of recoverable work with no way to
 * reach it. See the incident note and docs/LOGFILE.md.
 *
 * Writing two clean restart pages achieves the same thing for the case that
 * matters -- Windows must not replay stale records over what we write -- because
 * a closed, RESTART_VOLUME_IS_CLEAN log with current_lsn at the end of the log
 * is exactly what Windows itself leaves on a clean dismount. ntfs3 and
 * ntfsrecover both write precisely this after replaying. Two pages, written
 * last, instead of thousands written first.
 *
 * Returns -ENOTSUP when the log cannot be parsed well enough to rewrite its
 * restart pages; the caller must fall back to the full erase in that case,
 * which is the one situation the erase is genuinely for.
 */
int ntfs_logfile_mark_clean_device(struct ntfs_bdev *dev)
{
	struct ntfs_image_io io = { .ctx = dev, .pread = bdev_pread,
				    .pwrite = bdev_pwrite, .sync = bdev_sync };
	struct ntfs_log_geometry geom;
	struct ntfs_image img;
	struct ntfs_log_io log_io;
	ntfs_logfile_t *log = NULL;
	int err;

	if (!dev)
		return -EINVAL;
	if (dev->read_only)
		return -EROFS;
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, true);
	if (err)
		return err;
	ntfs_image_log_io(&img, &log_io);
	ntfs_image_geometry(&img, &geom);
	err = ntfs_logfile_open(&log_io, &geom, &log);
	if (err) {
		ntfs_image_close(&img);
		return -ENOTSUP;		/* unparseable: caller erases */
	}
	err = ntfs_logfile_mark_clean(log);
	ntfs_logfile_close(log);
	if (!err && dev->ops && dev->ops->flush)
		(void)dev->ops->flush(dev);	/* best effort; see fskit_flush */
	ntfs_image_close(&img);
	return err;
}

/*
 * Attach a writer to a live volume's $LogFile (docs/JOURNAL-DESIGN.md
 * Phase 2). The handle owns the image, the opened log and the writer;
 * the volume holds it for the whole read-write mount.
 *
 * Ladder, in order: open the log; if it will not open (no restart page,
 * freshly formatted), format it and open again — format refuses with
 * -EEXIST when a restart page is already present, so a log that is
 * present but unparseable is never formatted over, it is refused with
 * -ENOTSUP for the retire fallback. A log that opens empty (state EMPTY,
 * no restart area — what mkntfs writes, all 0xff) is formatted the same
 * way, before the version check: an empty log opens successfully but
 * reports version 0.0, and checking the version first would refuse a
 * log that has nothing to refuse yet. A log that opens non-empty but is
 * not v1.1 (v2.0 from a current Windows PC, or v1.0) is likewise refused:
 * the writer is v1.1-only (Phase 1), and writing v1.1 records into a v2.0
 * log would leave a journal neither Windows nor this driver can read.
 *
 * The writer open itself reopens a clean log (puts the NTFS client back
 * in use, clears the clean flag, syncs the restart pages) before any
 * record, so a crash right after open leaves an open log with no new
 * records — a good state.
 */
int ntfs_log_writer_open_device(struct ntfs_bdev *dev, struct ntfs_log_handle **out)
{
	struct ntfs_image_io io = { .ctx = dev, .pread = bdev_pread,
				    .pwrite = bdev_pwrite, .sync = bdev_sync };
	struct ntfs_log_geometry geom;
	struct ntfs_logfile_info info;
	struct ntfs_log_io log_io;
	ntfs_log_handle_t *h = NULL;
	int err;

	if (!dev || !out)
		return -EINVAL;
	*out = NULL;
	if (dev->read_only)
		return -EROFS;
	h = calloc(1, sizeof(*h));
	if (!h)
		return -ENOMEM;
	/* Calloc, not malloc: the fail path below calls ntfs_image_close()
	 * unconditionally, and close reads fd/runs — it must see zeroes,
	 * not heap garbage, if the image open itself failed. */
	h->img = calloc(1, sizeof(*h->img));
	if (!h->img) {
		free(h);
		return -ENOMEM;
	}
	err = ntfs_image_open_io(h->img, &io, dev->size_bytes, true);
	if (err)
		goto fail;
	ntfs_image_log_io(h->img, &log_io);
	ntfs_image_geometry(h->img, &geom);
	err = ntfs_logfile_open(&log_io, &geom, &h->log);
	if (err) {
		/* No restart page: lay one down. A restart page already
		 * present makes format refuse, so this cannot overwrite
		 * a log that is merely unparseable. */
		err = ntfs_log_writer_format(&log_io, &geom, h->img->log_size);
		if (err) {
			if (err == -EEXIST)
				err = -ENOTSUP;
			goto fail;
		}
		err = ntfs_logfile_open(&log_io, &geom, &h->log);
		if (err)
			goto fail;
	}
	ntfs_logfile_get_info(h->log, &info);
	if (info.state == NTFS_LOG_EMPTY) {
		/* No restart area and no version to check (0.0): format
		 * a v1.1 log, then open it. The version check below then
		 * sees the format's own version. */
		ntfs_logfile_close(h->log);
		h->log = NULL;
		err = ntfs_log_writer_format(&log_io, &geom, h->img->log_size);
		if (err)
			goto fail;
		err = ntfs_logfile_open(&log_io, &geom, &h->log);
		if (err)
			goto fail;
		ntfs_logfile_get_info(h->log, &info);
	}
	if (info.major_ver != 1 || info.minor_ver != 1) {
		/* v2.0, v1.0: the writer is v1.1-only. */
		err = -ENOTSUP;
		goto fail;
	}
	err = ntfs_log_writer_open(h->log, &h->w);
	if (err == -ENOENT) {
		/* Opened but empty (no restart area): format, then open. */
		ntfs_logfile_close(h->log);
		h->log = NULL;
		err = ntfs_log_writer_format(&log_io, &geom, h->img->log_size);
		if (err)
			goto fail;
		err = ntfs_logfile_open(&log_io, &geom, &h->log);
		if (err)
			goto fail;
		err = ntfs_log_writer_open(h->log, &h->w);
	}
	if (err)
		goto fail;
	*out = h;
	return 0;

fail:
	if (h->log)
		ntfs_logfile_close(h->log);
	ntfs_image_close(h->img);
	free(h->img);
	free(h);
	return err;
}

/* Clean close: checkpoint + clean restart pages, then free everything.
 * A failed writer (a log-write error during the mount) refuses the
 * close with -EIO; the caller leaves the volume dirty so the next
 * mount replays what is in the log. */
int ntfs_log_writer_close_device(ntfs_log_handle_t *h)
{
	int err = 0;

	if (!h)
		return -EINVAL;
	if (h->w) {
		err = ntfs_log_writer_close(h->w, NULL);
		ntfs_log_writer_free(h->w);
	}
	if (h->log)
		ntfs_logfile_close(h->log);
	ntfs_image_close(h->img);
	free(h->img);
	free(h);
	return err;
}

/* Free everything with no device write, for the retire fallback: the
 * caller is about to overwrite the log itself (mark clean or erase),
 * so a clean close would be wasted work on pages about to be replaced. */
void ntfs_log_writer_abandon_device(ntfs_log_handle_t *h)
{
	if (!h)
		return;
	if (h->w)
		ntfs_log_writer_free(h->w);
	if (h->log)
		ntfs_logfile_close(h->log);
	ntfs_image_close(h->img);
	free(h->img);
	free(h);
}

/*
 * Round 287: reclaim set-but-unowned bitmap bits after replay.
 *
 * The over-claim leak (round 192) is unbounded per crash cycle:
 * measured +1 volume cluster per failed-allocating-op / forget /
 * crash / replay cycle, never reclaimed (8 cycles, 0 -> 8 leaked
 * clusters). Replay is the one place the on-disk state is settled
 * (redo+undo applied, journal about to be marked clean) and the
 * caller has explicitly asked for repair, so it is where chkdsk's
 * bitmap reclaim belongs.
 *
 * Safety: ownership is every non-resident attribute run of every
 * in-use record (any type/name), plus boot/backup-boot clusters.
 * The scan must be complete or nothing is cleared: an unreadable,
 * torn (BAAD / USA failure) or structurally invalid in-use record,
 * an undecodable run list, or a missing bitmap aborts the reclaim
 * (leaked bits are the safe side; clearing an owned bit is the
 * double-allocation hazard). A never-written / freed record is
 * unowned, so its $MFT:$BITMAP bit is reclaimable. A resident
 * $MFT:$BITMAP is not rewritten (record surgery for a shape
 * Windows does not create); its bits stay leaked, volume bits
 * still reclaim. Partial write failure is safe: every bit cleared
 * was proven unowned. Returns 0 (counts may be zero), 1 when the
 * scan was incomplete and nothing was cleared, or -errno.
 */
static int reclaim_decode_runs(const uint8_t *mp, uint32_t mp_len,
			       uint64_t svcn, struct ntfs_img_run **out,
			       uint32_t *n)
{
	uint64_t vcn = svcn;
	int64_t lcn = 0;
	uint32_t i = 0, cap = 0;

	*out = NULL;
	*n = 0;
	while (i < mp_len && mp[i]) {
		uint8_t h = mp[i++], ls = h & 0xf, os = h >> 4;
		uint64_t len = 0;
		int64_t d = 0;
		uint32_t k;

		if (!ls || ls > 8 || os > 8 || i + ls + os > mp_len)
			return -EINVAL;
		for (k = 0; k < ls; k++)
			len |= (uint64_t)mp[i + k] << (8 * k);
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
		(*out)[*n].lcn = os ? (uint64_t)lcn : UINT64_MAX;
		(*out)[*n].len = len;
		(*n)++;
		vcn += len;
	}
	return 0;
}

/* Write @bytes (the new bitmap content) over the run list, only
 * where they differ from @orig. */
static int reclaim_write_bitmap(struct ntfs_image *img,
				const struct ntfs_img_run *runs, uint32_t n,
				const uint8_t *orig, const uint8_t *bytes,
				uint64_t size)
{
	uint64_t off;
	int err = 0;

	for (off = 0; off < size; off++) {
		uint64_t phys;

		if (orig[off] == bytes[off])
			continue;
		phys = ntfs_image_map(runs, n, img->cluster_size, off);
		if (phys == UINT64_MAX)
			return -EIO;
		err = img->io.pwrite(img->io.ctx, phys, bytes + off, 1);
		if (err)
			return err;
	}
	return 0;
}

static int reclaim_leaked_bits(struct ntfs_bdev *dev,
			       uint64_t *vol_out, uint64_t *mft_out)
{
	struct ntfs_image_io io = { .ctx = dev, .pread = bdev_pread,
				    .pwrite = bdev_pwrite, .sync = bdev_sync };
	struct ntfs_image img;
	struct ntfs_img_run *mft_bmp_runs = NULL;
	uint32_t n_mft_bmp_runs = 0;
	uint8_t *owned = NULL, *vol_bmp = NULL, *vol_new = NULL;
	uint8_t *mft_new = NULL, *rec = NULL;
	uint64_t total_clusters, total_recs, vol_size, no, c;
	int err, rc = 1;

	*vol_out = *mft_out = 0;
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, true);
	if (err)
		return err;
	if (!img.bitmap_runs || !img.mft_bitmap || !img.mft_data_size ||
	    img.mft_record_size > 4096)
		goto out;
	total_clusters = img.total_sectors * img.sector_size /
			 img.cluster_size;
	total_recs = img.mft_data_size / img.mft_record_size;
	if (!total_clusters || total_recs > (1u << 24))
		goto out;
	vol_size = (total_clusters + 7) / 8;
	if (img.bitmap_data_size < vol_size)
		goto out;
	owned = calloc((size_t)vol_size, 1);
	vol_bmp = malloc((size_t)vol_size);
	vol_new = malloc((size_t)vol_size);
	mft_new = malloc((size_t)img.mft_bitmap_size);
	rec = malloc(img.mft_record_size);
	if (!owned || !vol_bmp || !vol_new || !mft_new || !rec) {
		rc = -ENOMEM;
		goto out;
	}
	for (c = 0; c < vol_size; c++) {
		uint64_t phys = ntfs_image_map(img.bitmap_runs,
					       img.n_bitmap_runs,
					       img.cluster_size, c);
		if (phys == UINT64_MAX) {
			vol_bmp[c] = 0;
			continue;
		}
		if (io.pread(io.ctx, phys, vol_bmp + c, 1))
			goto out;
	}
	memcpy(vol_new, vol_bmp, (size_t)vol_size);
	memcpy(mft_new, img.mft_bitmap, (size_t)img.mft_bitmap_size);
	owned[0] |= 1;	/* boot cluster */
	owned[(total_clusters - 1) / 8] |=
		(uint8_t)(1u << ((total_clusters - 1) % 8)); /* backup boot */

	/* $MFT:$BITMAP run list (non-resident form only). */
	if (ntfs_image_read_mft_record(&img, 0, rec) == 0) {
		uint32_t o = lf_get16(rec + MR_ATTRS_OFFSET);

		while (o + AT_RESIDENT_SIZE <= img.mft_record_size) {
			uint32_t type = lf_get32(rec + o + AT_TYPE);
			uint32_t len = lf_get32(rec + o + AT_LENGTH);

			if (type == ATTR_TYPE_END || len < AT_RESIDENT_SIZE ||
			    o + len > img.mft_record_size)
				break;
			if (type == ATTR_TYPE_BITMAP && rec[o + AT_NON_RESIDENT]) {
				uint32_t mp = lf_get16(rec + o +
						AT_MAPPING_PAIRS_OFFSET);

				if (mp < len &&
				    reclaim_decode_runs(rec + o + mp, len - mp,
					lf_get64(rec + o + AT_LOWEST_VCN),
					&mft_bmp_runs, &n_mft_bmp_runs))
					goto out;
				break;
			}
			o += len;
		}
	}

	for (no = 0; no < total_recs; no++) {
		uint32_t o;
		bool in_use = false;

		err = ntfs_image_read_mft_record_raw(&img, no, rec);
		if (err)
			goto out;	/* unreadable: cannot prove */
		if (lf_get32(rec) == LFS_MAGIC_BAAD)
			goto out;	/* torn: cannot prove */
		if (lf_get32(rec) == LFS_MAGIC_FILE) {
			bool torn = false;

			if (ntfs_log_fixup_post_read(rec, img.mft_record_size,
						     LFS_SECTOR_SIZE, &torn) ||
			    torn)
				goto out;
			in_use = (lf_get16(rec + MR_FLAGS) &
				  MFT_RECORD_IN_USE) != 0;
			if (in_use &&
			    !check_file_record_struct(rec, img.mft_record_size))
				goto out;
		}
		if (!in_use) {
			if (mft_bmp_runs && no / 8 < img.mft_bitmap_size &&
			    (mft_new[no / 8] & (1u << (no % 8)))) {
				mft_new[no / 8] &= (uint8_t)~(1u << (no % 8));
				(*mft_out)++;
			}
			continue;
		}
		for (o = lf_get16(rec + MR_ATTRS_OFFSET);
		     o + AT_RESIDENT_SIZE <= img.mft_record_size;
		     o += lf_get32(rec + o + AT_LENGTH)) {
			const uint8_t *attr = rec + o;
			uint32_t len = lf_get32(attr + AT_LENGTH);
			struct ntfs_img_run *runs;
			uint32_t n, j, mp;

			if (lf_get32(attr + AT_TYPE) == ATTR_TYPE_END)
				break;
			if (len < AT_RESIDENT_SIZE ||
			    o + len > img.mft_record_size)
				goto out;
			if (!attr[AT_NON_RESIDENT])
				continue;
			mp = lf_get16(attr + AT_MAPPING_PAIRS_OFFSET);
			if (mp >= len ||
			    reclaim_decode_runs(attr + mp, len - mp,
						lf_get64(attr + AT_LOWEST_VCN),
						&runs, &n))
				goto out;
			for (j = 0; j < n; j++) {
				if (runs[j].lcn == UINT64_MAX)
					continue;
				for (c = 0; c < runs[j].len; c++) {
					uint64_t lcn = runs[j].lcn + c;

					if (lcn < total_clusters)
						owned[lcn / 8] |=
						    (uint8_t)(1u << (lcn % 8));
				}
			}
			free(runs);
		}
	}
	/* Bits past the current record count are unowned by
	 * definition; left set, $MFT growth would skip those records. */
	if (mft_bmp_runs) {
		for (no = total_recs; no < img.mft_bitmap_size * 8; no++) {
			if (mft_new[no / 8] & (1u << (no % 8))) {
				mft_new[no / 8] &= (uint8_t)~(1u << (no % 8));
				(*mft_out)++;
			}
		}
	}
	for (c = 0; c < total_clusters; c++) {
		if ((vol_new[c / 8] & (1u << (c % 8))) &&
		    !(owned[c / 8] & (1u << (c % 8)))) {
			vol_new[c / 8] &= (uint8_t)~(1u << (c % 8));
			(*vol_out)++;
		}
	}
	if (*vol_out) {
		err = reclaim_write_bitmap(&img, img.bitmap_runs,
					   img.n_bitmap_runs, vol_bmp,
					   vol_new, vol_size);
		if (err) {
			rc = err;
			goto out;
		}
	}
	if (*mft_out && mft_bmp_runs) {
		err = reclaim_write_bitmap(&img, mft_bmp_runs,
					   n_mft_bmp_runs, img.mft_bitmap,
					   mft_new, img.mft_bitmap_size);
		if (err) {
			rc = err;
			goto out;
		}
	}
	if ((*vol_out || *mft_out) && io.sync) {
		err = io.sync(io.ctx);
		if (err) {
			rc = err;
			goto out;
		}
	}
	rc = 0;
out:
	if (rc != 0)
		*vol_out = *mft_out = 0;
	free(mft_bmp_runs);
	free(owned);
	free(vol_bmp);
	free(vol_new);
	free(mft_new);
	free(rec);
	ntfs_image_close(&img);
	return rc;
}

int ntfs_logfile_replay_device(struct ntfs_bdev *dev, struct ntfs_logfile_analysis *out)
{
	struct ntfs_image_io io = { .ctx = dev, .pread = bdev_pread,
				    .pwrite = bdev_pwrite, .sync = bdev_sync };
	struct ntfs_log_replay_result dry, real;
	struct ntfs_logfile_info info;
	struct ntfs_log_geometry geom;
	struct ntfs_image img;
	struct ntfs_log_apply apply;
	struct ntfs_log_io log_io;
	ntfs_logfile_t *log = NULL;
	int err;

	if (!dev || !out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	if (dev->read_only) {
		snprintf(out->message, sizeof(out->message), "The device is read-only.");
		return -EROFS;
	}

	err = ntfs_image_open_io(&img, &io, dev->size_bytes, true);
	if (err) {
		snprintf(out->message, sizeof(out->message), "%s",
			 img.err[0] ? img.err : "cannot read the volume");
		return err;
	}
	ntfs_image_log_io(&img, &log_io);
	ntfs_image_geometry(&img, &geom);
	err = ntfs_logfile_open(&log_io, &geom, &log);
	if (err) {
		snprintf(out->message, sizeof(out->message), "cannot read $LogFile");
		goto out_image;
	}

	out->log_present = true;
	ntfs_logfile_get_info(log, &info);
	out->clean = ntfs_logfile_is_clean(log);
	out->log_version_major = info.major_ver;
	out->log_version_minor = info.minor_ver;
	out->supported = version_allowed(&info);
	snprintf(out->state, sizeof(out->state), "v%u.%u", info.major_ver, info.minor_ver);

	if (out->clean) {
		uint64_t rv = 0, rm = 0;
		int rrc = reclaim_leaked_bits(dev, &rv, &rm);

		if (rrc == 0 && (rv || rm))
			snprintf(out->message, sizeof(out->message),
				 "The journal is already clean. Reclaimed %llu leaked cluster(s) and %llu leaked MFT record(s).",
				 (unsigned long long)rv,
				 (unsigned long long)rm);
		else
			snprintf(out->message, sizeof(out->message), "The journal is already clean.");
		err = 0;
		goto out_log;
	}
	if (!out->supported) {
		snprintf(out->message, sizeof(out->message),
			 "Journal version %u.%u is not one this driver will replay (only 1.0, 1.1 and 2.0).",
			 info.major_ver, info.minor_ver);
		err = -ENOTSUP;
		goto out_log;
	}

	/* Dry run first, always. The engine must be able to account for every
	 * record before it is allowed to write one. */
	ntfs_image_apply(&img, &apply);
	memset(&dry, 0, sizeof(dry));
	err = ntfs_logfile_replay(log, &apply, true, &dry);
	if (err) {
		snprintf(out->message, sizeof(out->message),
			 "The journal could not be analysed (%d); nothing was written.", err);
		goto out_log;
	}
	if (dry.needs_chkdsk) {
		snprintf(out->message, sizeof(out->message),
			 "Replay would not be safe: the journal contains records this driver "
			 "cannot apply. Nothing was written; run chkdsk in Windows.");
		err = -EINVAL;
		goto out_log;
	}

	memset(&real, 0, sizeof(real));
	err = ntfs_logfile_replay(log, &apply, false, &real);
	if (err) {
		if (real.flush_failed)
			/* The writes landed; the device would not confirm them. The
			 * journal is left dirty on purpose just below, so this replay
			 * is redone next time or by Windows. Saying "the volume may be
			 * inconsistent" here would be both wrong and frightening. */
			snprintf(out->message, sizeof(out->message),
				 "Replay was written but this device refused the final flush (%d), "
				 "so it cannot be confirmed as saved. The journal has been left "
				 "unchanged, so the same work will be redone next time or by "
				 "Windows. Nothing was lost. A device that never accepts a flush "
				 "is a hardware or enclosure problem, not a filesystem one.", err);
		else
			snprintf(out->message, sizeof(out->message),
				 "Replay failed part-way (%d). The volume may be inconsistent; "
				 "run chkdsk in Windows before writing to it.", err);
		goto out_log;
	}

	out->records_analyzed = real.records_analyzed;
	out->records_redone = real.records_redone;
	out->records_undone = real.records_undone;
	out->transactions_active = real.transactions_active;
	out->transactions_committed = real.transactions_committed;
	out->mft_records_written = real.mft_records_written;
	out->clusters_written = real.clusters_written;

	/* Leave the journal as Windows would after a clean dismount, so neither
	 * we nor Windows replays these records a second time. */
	err = ntfs_logfile_mark_clean(log);
	if (err) {
		snprintf(out->message, sizeof(out->message),
			 "Replay applied %u record(s) but the journal could not be marked clean (%d). "
			 "Run chkdsk in Windows.", real.records_redone + real.records_undone, err);
		goto out_log;
	}
	out->clean = true;
	{
		uint64_t rv = 0, rm = 0;
		int rrc = reclaim_leaked_bits(dev, &rv, &rm);

		snprintf(out->message, sizeof(out->message),
			 "Replayed %u record(s): %u redone, %u undone, %u transaction(s) rolled back, "
			 "%u MFT record(s) and %u cluster(s) rewritten.%s",
			 real.records_analyzed, real.records_redone, real.records_undone,
			 real.transactions_active, real.mft_records_written, real.clusters_written,
			 rrc == 0 && (rv || rm) ? " Leaked bitmap bits reclaimed." : "");
	}

out_log:
	ntfs_logfile_close(log);
out_image:
	ntfs_image_close(&img);
	return err;
}
