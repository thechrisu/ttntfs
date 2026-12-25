// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 TechTag GmbH
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "ntfs_image.h"
#include "logfile_layout.h"

static int seterr(struct ntfs_image *img, int err, const char *msg)
{
	snprintf(img->err, sizeof(img->err), "%s", msg);
	return err;
}

static int pread_all(int fd, uint64_t off, void *buf, size_t len);
static int pwrite_all(int fd, uint64_t off, const void *buf, size_t len);

static int img_fd_pread(void *ctx, uint64_t off, void *buf, size_t len)
{
	return pread_all(((struct ntfs_image *)ctx)->fd, off, buf, len);
}

static int img_fd_pwrite(void *ctx, uint64_t off, const void *buf, size_t len)
{
	return pwrite_all(((struct ntfs_image *)ctx)->fd, off, buf, len);
}

static int ntfs_image_parse(struct ntfs_image *img, uint32_t cluster_size,
			    uint32_t mft_record_size, bool allow_raw);

static int img_pread(struct ntfs_image *img, uint64_t off, void *buf, size_t len)
{
	return img->io.pread(img->io.ctx, off, buf, len);
}

static int img_pwrite(struct ntfs_image *img, uint64_t off, const void *buf, size_t len)
{
	if (!img->io.pwrite)
		return -EROFS;
	return img->io.pwrite(img->io.ctx, off, buf, len);
}

static int pread_all(int fd, uint64_t off, void *buf, size_t len)
{
	uint8_t *p = buf;
	while (len) {
		ssize_t n = pread(fd, p, len, (off_t)off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (!n)
			return -EIO;
		p += n;
		off += (uint64_t)n;
		len -= (size_t)n;
	}
	return 0;
}

static int pwrite_all(int fd, uint64_t off, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	while (len) {
		ssize_t n = pwrite(fd, p, len, (off_t)off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		p += n;
		off += (uint64_t)n;
		len -= (size_t)n;
	}
	return 0;
}

uint64_t ntfs_image_map(const struct ntfs_img_run *runs, uint32_t n, uint32_t cs, uint64_t vbo)
{
	uint64_t vcn = vbo / cs;
	uint32_t i;

	for (i = 0; i < n; i++) {
		if (vcn >= runs[i].vcn && vcn < runs[i].vcn + runs[i].len) {
			if (runs[i].lcn == UINT64_MAX)
				return UINT64_MAX;
			return (runs[i].lcn + (vcn - runs[i].vcn)) * cs + vbo % cs;
		}
	}
	return UINT64_MAX;
}

static int decode_runs(const uint8_t *mp, uint32_t mp_len, uint64_t svcn,
		       struct ntfs_img_run **out, uint32_t *n)
{
	uint64_t vcn = svcn;
	int64_t lcn = 0;
	uint32_t i = 0, cap = 0;
	int rc = 0;

	*out = NULL;
	*n = 0;
	while (i < mp_len && mp[i]) {
		uint8_t h = mp[i++], ls = h & 0xf, os = h >> 4;
		uint64_t len = 0;
		int64_t d = 0;
		uint32_t k;
		if (!ls || ls > 8 || os > 8 || i + ls + os > mp_len) {
			rc = -EINVAL;
			goto fail;
		}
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
			if (lcn < 0) {
				rc = -EINVAL;
				goto fail;
			}
		}
		if (*n == cap) {
			cap = cap ? cap * 2 : 8;
			struct ntfs_img_run *nr = realloc(*out, cap * sizeof(*nr));
			if (!nr) {
				rc = -ENOMEM;
				goto fail;
			}
			*out = nr;
		}
		(*out)[*n].vcn = vcn;
		(*out)[*n].lcn = os ? (uint64_t)lcn : UINT64_MAX;
		(*out)[*n].len = len;
		(*n)++;
		vcn += len;
	}
	return 0;

fail:
	/*
	 * A malformed run list must not leave a half-built list behind:
	 * the callers treat any error as "no run list" and never free
	 * *out. The fuzzer found the leak (GAPS.md §5.2): a $LogFile
	 * whose run list decoded far enough to allocate, then hit a bad
	 * pair, leaked the partial list on every mount attempt.
	 */
	free(*out);
	*out = NULL;
	*n = 0;
	return rc;
}

/* Read MFT record @no through the $MFT run list (record 0 via mft_lcn). */
int ntfs_image_read_mft_record(struct ntfs_image *img, uint64_t no, uint8_t *rec)
{
	uint64_t off;
	int err;
	bool torn;

	if (!img->n_mft_runs)
		off = img->mft_lcn * img->cluster_size + no * img->mft_record_size;
	else
		off = ntfs_image_map(img->mft_runs, img->n_mft_runs, img->cluster_size,
				     no * img->mft_record_size);
	if (off == UINT64_MAX)
		return -ENOENT;
	err = img_pread(img, off, rec, img->mft_record_size);
	if (err)
		return err;
	if (lf_get32(rec) != LFS_MAGIC_FILE)
		return -EINVAL;
	err = ntfs_log_fixup_post_read(rec, img->mft_record_size, LFS_SECTOR_SIZE, &torn);
	if (err || torn)
		return -EINVAL;
	return 0;
}

/* Read MFT record @no raw: the stored bytes, no fixup, no magic check. */
int ntfs_image_read_mft_record_raw(struct ntfs_image *img, uint64_t no, uint8_t *rec)
{
	uint64_t off;

	if (!img->n_mft_runs)
		off = img->mft_lcn * img->cluster_size + no * img->mft_record_size;
	else
		off = ntfs_image_map(img->mft_runs, img->n_mft_runs, img->cluster_size,
				     no * img->mft_record_size);
	if (off == UINT64_MAX)
		return -ENOENT;
	return img_pread(img, off, rec, img->mft_record_size);
}

/* Read $MFTMirr record @no raw, through the mirror's own $DATA runs. */
int ntfs_image_read_mirr_record_raw(struct ntfs_image *img, uint64_t no, uint8_t *rec)
{
	uint64_t off;

	if (!img->n_mirr_runs)
		return -ENOENT;
	if (no * img->mft_record_size >= img->mirr_data_size)
		return -ENOENT;
	off = ntfs_image_map(img->mirr_runs, img->n_mirr_runs, img->cluster_size,
			     no * img->mft_record_size);
	if (off == UINT64_MAX)
		return -ENOENT;
	return img_pread(img, off, rec, img->mft_record_size);
}

/* Read one byte of the $Bitmap $DATA at byte offset @off (check B). */
int ntfs_image_read_bitmap_byte(struct ntfs_image *img, uint64_t off, uint8_t *byte)
{
	uint64_t phys;

	if (!img->n_bitmap_runs)
		return -ENOENT;
	phys = ntfs_image_map(img->bitmap_runs, img->n_bitmap_runs, img->cluster_size,
			      off);
	if (phys == UINT64_MAX) {
		/* A hole has no clusters: sparse semantics, the bits
		 * are clear. */
		*byte = 0;
		return 0;
	}
	return img_pread(img, phys, byte, 1);
}

/*
 * UTF-16LE to UTF-8, sized for a volume label. Self-contained on purpose: this
 * file is deliberately free of the kernel compat headers the rest of the core
 * uses, and a label is at most 128 UTF-16 code units.
 */
static void utf16le_to_utf8(const uint8_t *in, size_t in_bytes, char *out, size_t out_size)
{
	size_t i = 0, o = 0;

	if (!out_size)
		return;
	while (i + 1 < in_bytes) {
		uint32_t c = (uint32_t)in[i] | ((uint32_t)in[i + 1] << 8);

		i += 2;
		if (c >= 0xd800 && c < 0xdc00 && i + 1 < in_bytes) {
			uint32_t lo = (uint32_t)in[i] | ((uint32_t)in[i + 1] << 8);

			if (lo >= 0xdc00 && lo < 0xe000) {
				c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00);
				i += 2;
			}
		}
		if (!c)
			break;
		if (c < 0x80) {
			if (o + 1 >= out_size) break;
			out[o++] = (char)c;
		} else if (c < 0x800) {
			if (o + 2 >= out_size) break;
			out[o++] = (char)(0xc0 | (c >> 6));
			out[o++] = (char)(0x80 | (c & 0x3f));
		} else if (c < 0x10000) {
			if (o + 3 >= out_size) break;
			out[o++] = (char)(0xe0 | (c >> 12));
			out[o++] = (char)(0x80 | ((c >> 6) & 0x3f));
			out[o++] = (char)(0x80 | (c & 0x3f));
		} else {
			if (o + 4 >= out_size) break;
			out[o++] = (char)(0xf0 | (c >> 18));
			out[o++] = (char)(0x80 | ((c >> 12) & 0x3f));
			out[o++] = (char)(0x80 | ((c >> 6) & 0x3f));
			out[o++] = (char)(0x80 | (c & 0x3f));
		}
	}
	out[o] = '\0';
}

#define NTFS_MFT_NO_VOLUME	3	/* $Volume */

int ntfs_image_volume_info(struct ntfs_image *img, char *label, size_t label_size,
			   uint8_t *major, uint8_t *minor, uint16_t *vol_flags)
{
	uint32_t o, rs;
	uint8_t *rec;
	int err;

	if (!img || img->raw)
		return -EINVAL;
	if (label && label_size)
		label[0] = '\0';
	rs = img->mft_record_size;
	rec = malloc(rs);
	if (!rec)
		return -ENOMEM;
	err = ntfs_image_read_mft_record(img, NTFS_MFT_NO_VOLUME, rec);
	if (err)
		goto out;

	err = -ENOENT;
	o = lf_get16(rec + MR_ATTRS_OFFSET);
	while (o + AT_RESIDENT_SIZE <= rs) {
		uint32_t type = lf_get32(rec + o + AT_TYPE), len = lf_get32(rec + o + AT_LENGTH);
		uint32_t vlen, voff;

		if (type == ATTR_TYPE_END)
			break;
		if (len < AT_RESIDENT_SIZE || (len & 7) || o + len > rs) {
			err = -EINVAL;
			goto out;
		}
		/* Both attributes are resident on every volume Windows creates;
		 * a non-resident one is not worth a run list walk here. */
		if (rec[o + AT_NON_RESIDENT])
			goto next;
		vlen = lf_get32(rec + o + AT_VALUE_LENGTH);
		voff = lf_get16(rec + o + AT_VALUE_OFFSET);
		if (voff > len || vlen > len - voff)
			goto next;
		if (type == ATTR_TYPE_VOLUME_NAME) {
			if (label && label_size)
				utf16le_to_utf8(rec + o + voff, vlen, label, label_size);
			err = 0;
		} else if (type == ATTR_TYPE_VOLUME_INFORMATION && vlen >= 12) {
			const uint8_t *v = rec + o + voff;

			if (major)
				*major = v[8];
			if (minor)
				*minor = v[9];
			if (vol_flags)
				*vol_flags = lf_get16(v + 10);
			err = 0;
		}
next:
		o += len;
	}
out:
	free(rec);
	return err;
}

static int find_data_runs(struct ntfs_image *img, const uint8_t *rec, struct ntfs_img_run **runs,
			  uint32_t *n, uint64_t *data_size);

/*
 * G74: $MFT extent segments. Record 0's $DATA covers segment 0 only; a
 * grown $MFT holds further $DATA segments in extent records named by
 * record 0's $ATTRIBUTE_LIST. The helpers below follow that list (in
 * lowest_vcn order, reading each extent record through the runs
 * accumulated so far) so the image can read $MFT records beyond the
 * first segment. Best-effort throughout: any unreadable or
 * inconsistent step stops the walk and leaves the runs accumulated so
 * far, which is never worse than the old segment-0-only list -- a
 * segment whose extent record is not reachable through earlier
 * segments stays unreachable here, and the replay's pairs handler
 * (F28 Part 1) can still supply its runs from the log.
 */
#define NTFS_IMAGE_MAX_MFT_SEGS 1024
#define NTFS_IMAGE_MAX_MFT_LIST (1024 * 1024)

static uint64_t img_runs_end(const struct ntfs_img_run *runs, uint32_t n)
{
	uint64_t end = 0;
	uint32_t i;

	for (i = 0; i < n; i++)
		if (runs[i].vcn + runs[i].len > end)
			end = runs[i].vcn + runs[i].len;
	return end;
}

/* Read @dsize bytes of a non-resident attribute value straight from the
 * volume: the attribute's own mapping pairs give physical clusters, so
 * no $MFT indirection is needed. Holes read as zeroes. */
static int read_list_value_nonres(struct ntfs_image *img, const uint8_t *attr,
				  uint32_t alen, uint8_t *buf, uint64_t dsize)
{
	struct ntfs_img_run *runs = NULL;
	uint32_t n = 0, i;
	uint64_t done = 0;
	uint16_t mpo;
	int err;

	mpo = lf_get16(attr + AT_MAPPING_PAIRS_OFFSET);
	if (mpo >= alen)
		return -EINVAL;
	err = decode_runs(attr + mpo, alen - mpo, lf_get64(attr + AT_LOWEST_VCN), &runs, &n);
	if (err)
		return err;
	for (i = 0; i < n && done < dsize; i++) {
		uint64_t run_bytes = runs[i].len * img->cluster_size;
		uint64_t take = run_bytes;

		if (take > dsize - done)
			take = dsize - done;
		if (runs[i].lcn == UINT64_MAX) {
			memset(buf + done, 0, (size_t)take);
		} else {
			err = img_pread(img, runs[i].lcn * img->cluster_size, buf + done, (size_t)take);
			if (err) {
				free(runs);
				return err;
			}
		}
		done += take;
	}
	free(runs);
	return done == dsize ? 0 : -EIO;
}

/* Read one $MFT extent segment's $DATA runs through the runs loaded so
 * far and append them. False stops the walk (best-effort). */
static bool append_mft_segment(struct ntfs_image *img, uint64_t lvcn, uint64_t mref)
{
	uint8_t *erec;
	struct ntfs_img_run *seg = NULL, *nr;
	uint32_t nseg = 0, i;
	uint64_t ds;
	int err;

	/* $MFT $DATA segments partition the VCN space contiguously: a
	 * segment must start exactly where the runs so far end. Anything
	 * else is a corrupt list, not a segment to trust. */
	if (lvcn != img_runs_end(img->mft_runs, img->n_mft_runs))
		return false;
	erec = malloc(img->mft_record_size);
	if (!erec)
		return false;
	err = ntfs_image_read_mft_record(img, mref, erec);
	if (err) {
		free(erec);
		return false;
	}
	err = find_data_runs(img, erec, &seg, &nseg, &ds);
	free(erec);
	if (err || !nseg || seg[0].vcn != lvcn || img_runs_end(seg, nseg) <= lvcn) {
		free(seg);
		return false;
	}
	nr = realloc(img->mft_runs, (img->n_mft_runs + nseg) * sizeof(*nr));
	if (!nr) {
		free(seg);
		return false;
	}
	img->mft_runs = nr;
	for (i = 0; i < nseg; i++)
		img->mft_runs[img->n_mft_runs++] = seg[i];
	free(seg);
	return true;
}

/* Extend img->mft_runs with the $DATA segments named by record 0's
 * $ATTRIBUTE_LIST. Best-effort: no list, or any unreadable step,
 * leaves the segment-0-only list exactly as before. */
static void load_mft_extent_runs(struct ntfs_image *img, const uint8_t *rec0)
{
	uint32_t o = lf_get16(rec0 + MR_ATTRS_OFFSET), rs = img->mft_record_size;
	const uint8_t *list_attr = NULL;
	uint32_t list_len = 0, alen = 0;
	uint8_t *list = NULL;
	uint32_t p, nsegs = 0;

	while (o + AT_RESIDENT_SIZE <= rs) {
		uint32_t type = lf_get32(rec0 + o + AT_TYPE), len = lf_get32(rec0 + o + AT_LENGTH);

		if (type == ATTR_TYPE_END)
			break;
		if (len < AT_RESIDENT_SIZE || (len & 7) || o + len > rs)
			return;
		if (type == ATTR_TYPE_ATTRIBUTE_LIST) {
			list_attr = rec0 + o;
			alen = len;
			break;
		}
		o += len;
	}
	if (!list_attr)
		return;
	if (!list_attr[AT_NON_RESIDENT]) {
		uint32_t vlen = lf_get32(list_attr + AT_VALUE_LENGTH);
		uint16_t voff = lf_get16(list_attr + AT_VALUE_OFFSET);

		if (voff > alen || vlen > alen - voff)
			return;
		list = malloc(vlen ? vlen : 1);
		if (!list)
			return;
		memcpy(list, list_attr + voff, vlen);
		list_len = vlen;
	} else {
		uint64_t dsize = lf_get64(list_attr + AT_DATA_SIZE);

		if (!dsize || dsize > NTFS_IMAGE_MAX_MFT_LIST)
			return;
		list = malloc((size_t)dsize);
		if (!list)
			return;
		if (read_list_value_nonres(img, list_attr, alen, list, dsize)) {
			free(list);
			return;
		}
		list_len = (uint32_t)dsize;
	}
	/* Entries arrive in (type, name, lowest_vcn) order, so the $DATA
	 * segments are seen in lowest_vcn order. */
	for (p = 0; p + AL_NAME <= list_len;) {
		uint16_t elen = lf_get16(list + p + AL_LENGTH);
		uint64_t lvcn, mref;

		if (elen < AL_NAME || p + elen > list_len)
			break;
		if (lf_get32(list + p + AL_TYPE) == ATTR_TYPE_DATA &&
		    list[p + AL_NAME_LENGTH] == 0) {
			lvcn = lf_get64(list + p + AL_LOWEST_VCN);
			mref = lf_get64(list + p + AL_MFT_REFERENCE) & 0xffffffffffffULL;
			if (lvcn && mref && nsegs < NTFS_IMAGE_MAX_MFT_SEGS) {
				if (!append_mft_segment(img, lvcn, mref))
					break;
				nsegs++;
			}
		}
		p += elen;
	}
	free(list);
}

static int find_data_runs(struct ntfs_image *img, const uint8_t *rec, struct ntfs_img_run **runs,
			  uint32_t *n, uint64_t *data_size)
{
	uint32_t o = lf_get16(rec + MR_ATTRS_OFFSET), rs = img->mft_record_size;

	while (o + AT_RESIDENT_SIZE <= rs) {
		uint32_t type = lf_get32(rec + o + AT_TYPE), len = lf_get32(rec + o + AT_LENGTH);
		if (type == ATTR_TYPE_END)
			break;
		if (len < AT_RESIDENT_SIZE || (len & 7) || o + len > rs)
			return -EINVAL;
		if (type == ATTR_TYPE_DATA && !rec[o + AT_NAME_LENGTH]) {
			uint16_t mpo;
			if (!rec[o + AT_NON_RESIDENT])
				return -EINVAL;
			mpo = lf_get16(rec + o + AT_MAPPING_PAIRS_OFFSET);
			if (mpo >= len)
				return -EINVAL;
			*data_size = lf_get64(rec + o + AT_DATA_SIZE);
			return decode_runs(rec + o + mpo, len - mpo, lf_get64(rec + o + AT_LOWEST_VCN), runs, n);
		}
		o += len;
	}
	return -ENOENT;
}

/*
 * Round 215 (check C): read record 0's $BITMAP attribute -- the $MFT
 * allocation bitmap -- into img->mft_bitmap. Best-effort: any failure
 * leaves it NULL and check C reports cannot-check. It never fails the
 * open: the analyse path opens the same image and must keep working
 * on a volume whose $MFT:$BITMAP is damaged. The $BITMAP is
 * non-resident on every volume Windows creates, but a small real
 * volume could in principle hold it resident, so both forms are read.
 * The bitmap size is capped: a claimed size far beyond what the $MFT
 * record count could cover is a corrupt attribute, not an allocation.
 *
 * The attribute is identified by type alone (0xb0 in record 0): the
 * $MFT:$BITMAP attribute is unnamed (name_length 0 on the
 * basic-4k.img fixture and on every volume Windows/mkntfs creates),
 * and record 0 holds exactly one $BITMAP attribute. Matching on a
 * "$BITMAP" name would never match; the name is the attribute type's
 * name, not a stored name field.
 */
#define NTFS_IMAGE_MAX_MFT_BITMAP (64u * 1024u * 1024u)

static void load_mft_bitmap(struct ntfs_image *img, const uint8_t *rec0)
{
	uint32_t o = lf_get16(rec0 + MR_ATTRS_OFFSET), rs = img->mft_record_size;
	const uint8_t *attr = NULL;
	uint32_t alen = 0;

	while (o + AT_RESIDENT_SIZE <= rs) {
		uint32_t type = lf_get32(rec0 + o + AT_TYPE), len = lf_get32(rec0 + o + AT_LENGTH);

		if (type == ATTR_TYPE_END)
			break;
		if (len < AT_RESIDENT_SIZE || (len & 7) || o + len > rs)
			return;
		if (type == ATTR_TYPE_BITMAP) {
			attr = rec0 + o;
			alen = len;
			break;
		}
		o += len;
	}
	if (!attr)
		return;
	if (!attr[AT_NON_RESIDENT]) {
		uint32_t vlen = lf_get32(attr + AT_VALUE_LENGTH);
		uint16_t voff = lf_get16(attr + AT_VALUE_OFFSET);
		uint8_t *buf;

		if (voff > alen || vlen > alen - voff || !vlen)
			return;
		buf = malloc(vlen);
		if (!buf)
			return;
		memcpy(buf, attr + voff, vlen);
		img->mft_bitmap = buf;
		img->mft_bitmap_size = vlen;
		return;
	}
	{
		uint64_t dsize = lf_get64(attr + AT_DATA_SIZE);
		uint8_t *buf;

		if (!dsize || dsize > NTFS_IMAGE_MAX_MFT_BITMAP)
			return;
		buf = malloc((size_t)dsize);
		if (!buf)
			return;
		if (read_list_value_nonres(img, attr, alen, buf, dsize)) {
			free(buf);
			return;
		}
		img->mft_bitmap = buf;
		img->mft_bitmap_size = dsize;
	}
}

/*
 * Parse the volume: boot sector geometry, then the $MFT and $LogFile run lists.
 * Split out of ntfs_image_open() so a caller that already has the bytes -- the
 * driver, over its own block device -- gets the same parser rather than a
 * second, subtly different NTFS reader.
 */
int ntfs_image_open_io(struct ntfs_image *img, const struct ntfs_image_io *io,
		       uint64_t size, bool writable)
{
	if (!img || !io || !io->pread)
		return -EINVAL;
	memset(img, 0, sizeof(*img));
	img->fd = -1;
	img->io = *io;
	img->writable = writable;
	img->file_size = size;
	return ntfs_image_parse(img, 0, 0, false);
}

/*
 * Geometry and run lists from the bytes already reachable through img->io.
 * Shared by both entry points so a volume is read exactly one way.
 */
static int ntfs_image_parse(struct ntfs_image *img, uint32_t cluster_size,
			    uint32_t mft_record_size, bool allow_raw)
{
	uint8_t bs[512];
	int err;
	uint32_t magic;
	int8_t cpr;
	uint8_t *rec;

	if (img->file_size < 512)
		return seterr(img, -EINVAL, "volume too small");
	err = img_pread(img, 0, bs, sizeof(bs));
	if (err)
		return seterr(img, err, "cannot read first sector");
	magic = lf_get32(bs);
	if (allow_raw &&
	    (magic == LFS_MAGIC_RSTR || magic == LFS_MAGIC_CHKD || magic == LFS_MAGIC_EMPTY ||
	     magic == LFS_MAGIC_RCRD)) {
		img->raw = true;
		img->cluster_size = cluster_size ? cluster_size : 4096;
		img->mft_record_size = mft_record_size ? mft_record_size : 1024;
		img->sector_size = 512;
		img->log_size = img->file_size;
		return 0;
	}
	if (memcmp(bs + 3, "NTFS    ", 8))
		return seterr(img, -EINVAL, "not an NTFS boot sector and not a $LogFile dump");
	img->sector_size = lf_get16(bs + 0x0b);
	if (bs[0x0d] >= 0xf4) {
		/*
		 * Windows 10+: sectors per cluster as a power of two. Same
		 * 0xf4 threshold as the driver's parse_ntfs_boot_sector:
		 * below it the byte is a plain count, and 1u << (256 - spc)
		 * would shift by up to 127 -- undefined behaviour. The
		 * fuzzer found the analogous shift below (GAPS.md §5.2).
		 * With the 0xf4 threshold the shift is 1..12, always defined.
		 */
		img->cluster_size = img->sector_size * (1u << (256 - bs[0x0d]));
	} else {
		img->cluster_size = img->sector_size * bs[0x0d];
	}
	img->total_sectors = lf_get64(bs + 0x28);
	img->mft_lcn = lf_get64(bs + 0x30);
	img->mftmirr_lcn = lf_get64(bs + 0x38);
	/*
	 * The record-size byte is signed: negative means 2^(-cpr) bytes.
	 * -cpr runs to 128 for a crafted boot sector, and 1u << 56 is
	 * undefined behaviour -- the fuzzer's finding (GAPS.md §5.2).
	 * The check below only allows up to 65536, so reject anything
	 * that would shift past that before shifting.
	 */
	cpr = (int8_t)bs[0x40];
	if (cpr < -16)
		return seterr(img, -EINVAL, "implausible boot sector geometry");
	img->mft_record_size = cpr < 0 ? 1u << -cpr : (uint32_t)cpr * img->cluster_size;
	cpr = (int8_t)bs[0x44];
	if (cpr < -16)
		return seterr(img, -EINVAL, "implausible boot sector geometry");
	img->index_block_size = cpr < 0 ? 1u << -cpr : (uint32_t)cpr * img->cluster_size;
	if (!img->sector_size || !img->cluster_size || img->mft_record_size < 512 ||
	    img->mft_record_size > 65536 || (img->mft_record_size & 511))
		return seterr(img, -EINVAL, "implausible boot sector geometry");

	rec = malloc(img->mft_record_size);
	if (!rec)
		return -ENOMEM;
	err = ntfs_image_read_mft_record(img, 0, rec);
	if (err) {
		free(rec);
		return seterr(img, err, "cannot read MFT record 0");
	}
	{
		uint64_t ds;
		err = find_data_runs(img, rec, &img->mft_runs, &img->n_mft_runs, &ds);
		if (!err)
			img->mft_data_size = ds;
	}
	if (err) {
		free(rec);
		return seterr(img, err, "MFT record 0: no usable $DATA run list");
	}
	/* G74: follow record 0's $ATTRIBUTE_LIST for the $DATA segments
	 * beyond segment 0 (best-effort; see load_mft_extent_runs). */
	load_mft_extent_runs(img, rec);
	/* Round 215 (check C): $MFT:$BITMAP, the in-use signal for the
	 * record-sanity walk. Best-effort; a NULL bitmap makes check C
	 * cannot-check. The two failure paths below free it, like the
	 * run lists: a failed parse leaves nothing allocated behind. */
	load_mft_bitmap(img, rec);
	err = ntfs_image_read_mft_record(img, 2, rec);
	if (err) {
		free(rec);
		/* $MFT's run list is already decoded; the callers return
		 * on a failed open without closing the image, so a failed
		 * parse must leave nothing allocated behind. Same below. */
		free(img->mft_runs);
		img->mft_runs = NULL;
		img->n_mft_runs = 0;
		free(img->mft_bitmap);
		img->mft_bitmap = NULL;
		img->mft_bitmap_size = 0;
		return seterr(img, err, "cannot read MFT record 2 ($LogFile)");
	}
	err = find_data_runs(img, rec, &img->log_runs, &img->n_log_runs, &img->log_size);
	if (err) {
		free(rec);
		free(img->mft_runs);
		img->mft_runs = NULL;
		img->n_mft_runs = 0;
		free(img->mft_bitmap);
		img->mft_bitmap = NULL;
		img->mft_bitmap_size = 0;
		return seterr(img, err, "$LogFile: no usable $DATA run list");
	}
	/*
	 * Step 0 (round 214): the $MFTMirr (record 1) and $Bitmap
	 * (record 6) run lists, for the verify checks. Best-effort: a
	 * record that cannot be read, or a $DATA that is resident or
	 * undecodable, leaves that list empty and the check reports
	 * cannot-check. It never fails the open: the analyse path opens
	 * the same image and must keep working on a volume whose mirror
	 * or bitmap is damaged.
	 */
	err = ntfs_image_read_mft_record(img, 1, rec);
	if (!err)
		err = find_data_runs(img, rec, &img->mirr_runs, &img->n_mirr_runs,
				     &img->mirr_data_size);
	if (err) {
		free(img->mirr_runs);
		img->mirr_runs = NULL;
		img->n_mirr_runs = 0;
		img->mirr_data_size = 0;
	}
	err = ntfs_image_read_mft_record(img, 6, rec);
	if (!err)
		err = find_data_runs(img, rec, &img->bitmap_runs, &img->n_bitmap_runs,
				     &img->bitmap_data_size);
	if (err) {
		free(img->bitmap_runs);
		img->bitmap_runs = NULL;
		img->n_bitmap_runs = 0;
		img->bitmap_data_size = 0;
	}
	free(rec);
	return 0;
}

int ntfs_image_open(struct ntfs_image *img, const char *path, bool writable,
		    uint32_t cluster_size, uint32_t mft_record_size)
{
	struct stat st;
	int err;

	memset(img, 0, sizeof(*img));
	img->io.ctx = img;
	img->io.pread = img_fd_pread;
	img->io.pwrite = writable ? img_fd_pwrite : NULL;
	img->io.sync = NULL;
	img->fd = open(path, writable ? O_RDWR : O_RDONLY);
	if (img->fd < 0)
		return seterr(img, -errno, "cannot open file");
	img->writable = writable;
	if (fstat(img->fd, &st)) {
		err = -errno;
		close(img->fd);
		img->fd = -1;
		return seterr(img, err, "fstat failed");
	}
	img->file_size = (uint64_t)st.st_size;
	/*
	 * A failed parse leaves nothing allocated behind (see
	 * ntfs_image_parse), and the callers return on a failed open
	 * without closing the image, so close the fd here too -- the
	 * same leak family as the run lists above, one descriptor
	 * per failed open instead of one allocation.
	 */
	err = ntfs_image_parse(img, cluster_size, mft_record_size, true);
	if (err) {
		close(img->fd);
		img->fd = -1;
	}
	return err;
}

void ntfs_image_close(struct ntfs_image *img)
{
	if (img->fd >= 0)
		close(img->fd);
	img->fd = -1;
	free(img->mft_runs);
	free(img->log_runs);
	free(img->mirr_runs);
	free(img->bitmap_runs);
	img->mft_runs = img->log_runs = NULL;
	img->mirr_runs = img->bitmap_runs = NULL;
	free(img->mft_bitmap);
	img->mft_bitmap = NULL;
	img->mft_bitmap_size = 0;
}

/* ---- ntfs_log_io ------------------------------------------------------- */

static int log_rw(struct ntfs_image *img, uint64_t off, void *buf, size_t len, bool write)
{
	uint8_t *p = buf;

	if (img->raw)
		return write ? img_pwrite(img, off, buf, len) : img_pread(img, off, buf, len);
	while (len) {
		uint64_t phys = ntfs_image_map(img->log_runs, img->n_log_runs, img->cluster_size, off);
		size_t n = img->cluster_size - (size_t)(off % img->cluster_size);
		int err;
		if (n > len)
			n = len;
		if (phys == UINT64_MAX) {
			if (write)
				return -EIO;
			memset(p, 0xff, n);
		} else {
			err = write ? img_pwrite(img, phys, p, n) : img_pread(img, phys, p, n);
			if (err)
				return err;
		}
		p += n;
		off += n;
		len -= n;
	}
	return 0;
}

static int io_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	return log_rw(ctx, off, buf, len, false);
}

static int io_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
	return log_rw(ctx, off, (void *)buf, len, true);
}

static int io_flush(void *ctx)
{
	struct ntfs_image *img = ctx;

	return img->io.sync ? img->io.sync(img->io.ctx) : 0;
}

void ntfs_image_log_io(struct ntfs_image *img, struct ntfs_log_io *io)
{
	memset(io, 0, sizeof(*io));
	io->ctx = img;
	io->size = img->log_size;
	io->read = io_read;
	io->write = img->writable ? io_write : NULL;
	io->flush = img->writable ? io_flush : NULL;
}

void ntfs_image_geometry(const struct ntfs_image *img, struct ntfs_log_geometry *g)
{
	g->cluster_size = img->cluster_size;
	g->mft_record_size = img->mft_record_size;
	g->sector_size = img->sector_size;
}

/* ---- ntfs_log_apply ---------------------------------------------------- */

static int ap_read_mft(void *ctx, uint64_t no, void *buf)
{
	struct ntfs_image *img = ctx;
	uint64_t off = ntfs_image_map(img->mft_runs, img->n_mft_runs, img->cluster_size,
				      no * img->mft_record_size);
	if (off == UINT64_MAX)
		return -ENOENT;
	return img_pread(img, off, buf, img->mft_record_size);
}

static int ap_write_mft(void *ctx, uint64_t no, const void *buf)
{
	struct ntfs_image *img = ctx;
	uint64_t off = ntfs_image_map(img->mft_runs, img->n_mft_runs, img->cluster_size,
				      no * img->mft_record_size);
	if (off == UINT64_MAX)
		return -ENOENT;
	img->writes_mft++;
	return img_pwrite(img, off, buf, img->mft_record_size);
}

static int ap_read_clusters(void *ctx, uint64_t lcn, uint32_t count, void *buf)
{
	struct ntfs_image *img = ctx;
	return img_pread(img, lcn * img->cluster_size, buf, (size_t)count * img->cluster_size);
}

static int ap_write_clusters(void *ctx, uint64_t lcn, uint32_t count, const void *buf)
{
	struct ntfs_image *img = ctx;
	img->writes_clusters += count;
	return img_pwrite(img, lcn * img->cluster_size, buf, (size_t)count * img->cluster_size);
}

static int ap_sync(void *ctx)
{
	struct ntfs_image *img = ctx;
	if (img->io.sync)
		return img->io.sync(img->io.ctx);
	return fsync(img->fd) ? -errno : 0;
}

/* Round 188: merge the incoming $MFT runs with the image's
 * current list instead of replacing it. The replay re-installs
 * the run list on every MFT op (oa_load re-reads the overlay's
 * $ATTRIBUTE_LIST after each invalidation), and during the undo
 * pass the list rolls back to its pre-transaction form — but the
 * overlay still holds dirty records in a segment the transaction
 * gained, and the write-back maps through this list. Replacing
 * it with the rolled-back list unmaps those records and the
 * flush fails -ENOENT (measured on the conversion sweep's cut
 * 40: record 6348, VCN 1587). The union keeps every segment ever
 * seen: the incoming runs win where they overlap the old ones
 * (they are the current overlay truth), the old runs fill the
 * gaps. $MFT:$DATA only grows in this driver, so a VCN kept by
 * the union still belongs to $MFT. Both lists are sorted by VCN
 * and internally non-overlapping; the result is sorted the same
 * way. */
static int ap_update_mft_runs(void *ctx, const struct ntfs_log_run *runs,
			      uint32_t nruns)
{
	struct ntfs_image *img = ctx;
	struct ntfs_img_run *out;
	uint32_t i, j, n_out = 0, cap;
	int err = 0;

	/* Capacity: the new runs plus, per old run, at most one
	 * surviving piece per new run it overlaps plus one. */
	cap = nruns + img->n_mft_runs * (nruns + 1) + 1;
	out = malloc(cap * sizeof(*out));
	if (!out)
		return -ENOMEM;
	for (i = 0; i < nruns; i++) {
		out[n_out].vcn = runs[i].vcn;
		out[n_out].lcn = runs[i].lcn;
		out[n_out].len = runs[i].len;
		n_out++;
	}
	/* Add the parts of the old runs that no new run covers. */
	for (i = 0; i < img->n_mft_runs; i++) {
		uint64_t ov = img->mft_runs[i].vcn;
		uint64_t ol = img->mft_runs[i].len;
		uint64_t oe = ov + ol;

		for (j = 0; j < nruns && runs[j].vcn < oe; j++) {
			uint64_t nv = runs[j].vcn;
			uint64_t ne = nv + runs[j].len;

			if (ne <= ov)
				continue;
			if (nv > ov) {
				/* Piece before this new run. */
				if (n_out == cap) {
					err = -ENOMEM;
					goto fail;
				}
				out[n_out].vcn = ov;
				out[n_out].lcn = img->mft_runs[i].lcn +
					(ov - img->mft_runs[i].vcn);
				out[n_out].len = nv - ov;
				n_out++;
			}
			if (ne >= oe) {
				ov = oe;
				break;
			}
			ov = ne;
		}
		if (ov < oe) {
			if (n_out == cap) {
				err = -ENOMEM;
				goto fail;
			}
			out[n_out].vcn = ov;
			out[n_out].lcn = img->mft_runs[i].lcn +
				(ov - img->mft_runs[i].vcn);
			out[n_out].len = oe - ov;
			n_out++;
		}
	}
	/* Sort by VCN (insertion sort; the list is short). The sort
	 * is stable, and the new runs were added first, so where a
	 * new run and an old piece start at the same VCN the new
	 * run sorts first and wins the first-match map. */
	for (i = 1; i < n_out; i++) {
		struct ntfs_img_run tmp = out[i];

		j = i;
		while (j > 0 && out[j - 1].vcn > tmp.vcn) {
			out[j] = out[j - 1];
			j--;
		}
		out[j] = tmp;
	}
	free(img->mft_runs);
	img->mft_runs = out;
	img->n_mft_runs = n_out;
	return 0;
fail:
	free(out);
	return err;
}

void ntfs_image_apply(struct ntfs_image *img, struct ntfs_log_apply *ap)
{
	memset(ap, 0, sizeof(*ap));
	ap->ctx = img;
	ap->read_mft_record = ap_read_mft;
	ap->read_clusters = ap_read_clusters;
	ap->update_mft_runs = ap_update_mft_runs;
	if (img->writable) {
		ap->write_mft_record = ap_write_mft;
		ap->write_clusters = ap_write_clusters;
		ap->sync = ap_sync;
	}
}
