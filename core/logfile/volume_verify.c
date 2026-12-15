// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 TechTag GmbH
/*
 * volume_verify.c - the §2.4 core-side read-only checks for startCheck.
 *
 * Round 214 implements check A ($MFTMirr compare) per
 * docs/R213-VERIFY-READONLY-CHECKS-DESIGN.md; checks C ($MFT record
 * sanity) and B ($Bitmap consistency) follow in later rounds, one per
 * round, and fill their fields of struct ntfs_volume_verify then.
 *
 * Read-only guarantee (design D1, §4): the checks run on the
 * ntfs_image reader with an io struct that carries pread only (pwrite
 * NULL). There is no write callback to call, no file descriptor opened
 * for writing, and no mount. This file never calls img_pwrite and never
 * opens the image writable; the test pins the image byte-identical
 * before and after every run.
 *
 * Failure semantics (design D3, §5): warn-only. No finding here changes
 * startCheck's exit status or blocks a mount; the mount path is the
 * authority on mountability. A finding's action is always "run chkdsk
 * in Windows". The messages follow the design's §5 rules: a hard
 * finding names the check, the record and the action; a dirty-volume
 * stale mirror never says "corrupt"; a cannot-check never says "clean"
 * or "passed"; no message claims the volume is verified, healthy or
 * safe.
 *
 * Dirty state for the A1 wording comes from the $VOLUME_INFORMATION
 * flags (VOLUME_IS_DIRTY, set eagerly by the first write of a mutating
 * operation and cleared on a clean unmount). If the flags cannot be
 * read, the volume is treated as clean: an A1 mismatch is then a
 * finding, the conservative direction. The driver syncs the mirror on
 * every write of records 0..mftmirr_size-1 (core/ntfs/mft.c), so no
 * benign clean-volume A1 case arises from the write path (design §8
 * Q2, checked this round); a clean-volume A1 stays a finding.
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>

#include "ntfscore.h"
#include "ntfs_logfile.h"
#include "logfile_internal.h"
#include "logfile_layout.h"
#include "ntfs_image.h"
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

/* $VOLUME_INFORMATION flags (core/ntfs/layout.h:1799). */
#define NTFS_VERIFY_VOLUME_IS_DIRTY	0x0001u

/* The mirror-size rule (core/ntfs/super.c:903-915): 4 records, or
 * records-per-cluster when the cluster is larger than four records. */
static uint32_t mftmirr_size_for(uint32_t cluster_size, uint32_t record_size)
{
	if (cluster_size <= 4 * record_size)
		return 4;
	return cluster_size / record_size;
}

/*
 * Validate a raw record on a deprotected copy: FILE magic, USA fixup,
 * then the attribute walk. The caller's scratch buffer holds the copy;
 * the raw bytes are never modified, so they stay comparable.
 */
static bool validate_record_copy(const uint8_t *raw, uint8_t *copy, uint32_t rs)
{
	bool torn = false;

	memcpy(copy, raw, rs);
	if (lf_get32(copy) != LFS_MAGIC_FILE)
		return false;
	if (ntfs_log_fixup_post_read(copy, rs, LFS_SECTOR_SIZE, &torn) || torn)
		return false;
	return check_file_record(copy, rs);
}

enum a_finding {
	A_FINDING_NONE = 0,
	A_FINDING_CLEAN_A1,	/* both valid, differ, clean volume */
	A_FINDING_A2,		/* $MFT invalid, mirror valid */
	A_FINDING_A3,		/* both invalid */
	A_FINDING_MIRR_INVALID	/* $MFT valid, mirror invalid */
};

int ntfs_volume_verify(struct ntfs_bdev *dev, struct ntfs_volume_verify *out)
{
	struct ntfs_image_io io = { .ctx = dev, .pread = bdev_pread };
	struct ntfs_image img;
	uint32_t rs, nmirr, i;
	uint8_t *raw_mft = NULL, *raw_mirr = NULL, *tmp = NULL;
	enum a_finding first_finding = A_FINDING_NONE;
	uint32_t first_finding_rec = 0, first_stale_rec = UINT32_MAX;
	bool dirty = false;
	int err;

	if (!dev || !out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));

	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err) {
		snprintf(out->message, sizeof(out->message), "%s",
			 img.err[0] ? img.err : "cannot read the volume");
		return err;
	}
	rs = img.mft_record_size;
	nmirr = mftmirr_size_for(img.cluster_size, rs);

	{
		uint16_t vol_flags = 0;

		if (ntfs_image_volume_info(&img, NULL, 0, NULL, NULL, &vol_flags) == 0)
			dirty = (vol_flags & NTFS_VERIFY_VOLUME_IS_DIRTY) != 0;
	}

	raw_mft = malloc(rs);
	raw_mirr = malloc(rs);
	tmp = malloc(rs);
	if (!raw_mft || !raw_mirr || !tmp) {
		err = -ENOMEM;
		goto out_image;
	}

	out->mirror_checked = true;
	out->mirror_passed = true;

	/* A4: the mirror cannot vouch for anything when its $DATA is
	 * missing or shorter than the mirror size. */
	if (!img.n_mirr_runs || img.mirr_data_size < (uint64_t)nmirr * rs) {
		out->mirror_checked = false;
		out->mirror_passed = false;
		snprintf(out->mirror_reason, sizeof(out->mirror_reason),
			 "$MFTMirr $DATA is missing or shorter than %u records", nmirr);
		goto done;
	}

	for (i = 0; i < nmirr; i++) {
		bool mft_ok, mirr_ok;

		if (ntfs_image_read_mft_record_raw(&img, i, raw_mft)) {
			out->mirror_checked = false;
			out->mirror_passed = false;
			snprintf(out->mirror_reason, sizeof(out->mirror_reason),
				 "cannot read $MFT record %u", i);
			goto done;
		}
		if (ntfs_image_read_mirr_record_raw(&img, i, raw_mirr)) {
			/* A4: the mirror record itself is unreadable. */
			out->mirror_checked = false;
			out->mirror_passed = false;
			snprintf(out->mirror_reason, sizeof(out->mirror_reason),
				 "cannot read mirror record %u", i);
			goto done;
		}
		out->records_checked++;

		/* Validate on deprotected copies; compare the raw bytes. */
		mft_ok = validate_record_copy(raw_mft, tmp, rs);
		mirr_ok = validate_record_copy(raw_mirr, tmp, rs);
		if (mft_ok && mirr_ok) {
			if (memcmp(raw_mft, raw_mirr, rs) != 0) {
				/* A1: both valid, differ. */
				out->mirror_mismatches++;
				if (first_stale_rec == UINT32_MAX)
					first_stale_rec = i;
				if (!dirty) {
					out->records_bad++;
					out->mirror_passed = false;
					if (first_finding == A_FINDING_NONE) {
						first_finding = A_FINDING_CLEAN_A1;
						first_finding_rec = i;
					}
				}
			}
		} else if (!mft_ok && mirr_ok) {
			/* A2: $MFT corrupt, the mirror holds the better copy. */
			out->mirror_invalid_mft++;
			out->records_bad++;
			out->mirror_passed = false;
			if (first_finding == A_FINDING_NONE) {
				first_finding = A_FINDING_A2;
				first_finding_rec = i;
			}
		} else if (!mft_ok && !mirr_ok) {
			/* A3: both copies corrupt. */
			out->mirror_invalid_mft++;
			out->records_bad++;
			out->mirror_passed = false;
			if (first_finding == A_FINDING_NONE) {
				first_finding = A_FINDING_A3;
				first_finding_rec = i;
			}
		} else {
			/* $MFT valid, mirror corrupt. The design's taxonomy
			 * names no outcome for this case; it is a finding
			 * about the mirror, counted on its own. */
			out->mirror_invalid_mirror++;
			out->records_bad++;
			out->mirror_passed = false;
			if (first_finding == A_FINDING_NONE) {
				first_finding = A_FINDING_MIRR_INVALID;
				first_finding_rec = i;
			}
		}
	}

done:
	if (!out->mirror_checked) {
		snprintf(out->message, sizeof(out->message),
			 "Check A ($MFTMirr compare) could not run: %s.",
			 out->mirror_reason);
	} else if (out->records_bad == 0 && out->mirror_mismatches == 0) {
		snprintf(out->message, sizeof(out->message),
			 "$MFTMirr agrees with $MFT on all %u records.",
			 out->records_checked);
	} else if (out->records_bad == 0) {
		if (out->mirror_mismatches == 1)
			snprintf(out->message, sizeof(out->message),
				 "Mirror record %u is stale; replay will heal it.",
				 first_stale_rec);
		else
			snprintf(out->message, sizeof(out->message),
				 "Mirror is stale on %u records (first record %u); "
				 "replay will heal it.",
				 out->mirror_mismatches, first_stale_rec);
	} else {
		switch (first_finding) {
		case A_FINDING_CLEAN_A1:
			snprintf(out->message, sizeof(out->message),
				 "Mirror disagrees with $MFT on record %u on a clean "
				 "volume; run chkdsk in Windows.",
				 first_finding_rec);
			break;
		case A_FINDING_A2:
			snprintf(out->message, sizeof(out->message),
				 "$MFT record %u is corrupt (the mirror holds the "
				 "better copy); run chkdsk in Windows.",
				 first_finding_rec);
			break;
		case A_FINDING_A3:
			snprintf(out->message, sizeof(out->message),
				 "Both copies of record %u are corrupt; run chkdsk "
				 "in Windows.", first_finding_rec);
			break;
		case A_FINDING_MIRR_INVALID:
			snprintf(out->message, sizeof(out->message),
				 "Mirror record %u is corrupt; run chkdsk in Windows.",
				 first_finding_rec);
			break;
		default:
			snprintf(out->message, sizeof(out->message),
				 "%u record(s) disagree with the mirror; run chkdsk "
				 "in Windows.", out->records_bad);
			break;
		}
	}

	free(raw_mft);
	free(raw_mirr);
	free(tmp);
out_image:
	ntfs_image_close(&img);
	return err;
}
