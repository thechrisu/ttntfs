// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * NTFS kernel collation handling.
 *
 * Copyright (c) 2004 Anton Altaparmakov
 *
 * Part of this file is based on code from the NTFS-3G.
 * and is copyrighted by the respective authors below:
 * Copyright (c) 2004 Anton Altaparmakov
 * Copyright (c) 2005 Yura Pakhuchiy
 */

#include "collate.h"
#include "debug.h"
#include "ntfs.h"

#include <linux/sort.h>

static int ntfs_collate_binary(struct ntfs_volume *vol,
		const void *data1, const u32 data1_len,
		const void *data2, const u32 data2_len)
{
	int rc;

	rc = memcmp(data1, data2, min(data1_len, data2_len));
	if (!rc && (data1_len != data2_len)) {
		if (data1_len < data2_len)
			rc = -1;
		else
			rc = 1;
	}
	return rc;
}

static int ntfs_collate_ntofs_ulong(struct ntfs_volume *vol,
		const void *data1, const u32 data1_len,
		const void *data2, const u32 data2_len)
{
	int rc;
	u32 d1 = le32_to_cpup(data1), d2 = le32_to_cpup(data2);

	if (data1_len != data2_len || data1_len != 4)
		return -EINVAL;

	if (d1 < d2)
		rc = -1;
	else {
		if (d1 == d2)
			rc = 0;
		else
			rc = 1;
	}
	return rc;
}

/*
 * ntfs_collate_ntofs_ulongs - Which of two le32 arrays should be listed first
 * @vol: ntfs volume
 * @data1: first ulong array to collate
 * @data1_len: length in bytes of @data1
 * @data2: second ulong array to collate
 * @data2_len: length in bytes of @data2
 *
 * Returns: -1, 0 or 1 depending of how the arrays compare
 */
static int ntfs_collate_ntofs_ulongs(struct ntfs_volume *vol,
		const void *data1, const u32 data1_len,
		const void *data2, const u32 data2_len)
{
	int len;
	const __le32 *p1 = data1, *p2 = data2;
	u32 d1, d2;

	if (data1_len != data2_len || data1_len & 3) {
		ntfs_error(vol->sb, "data1_len or data2_len not valid\n");
		return -1;
	}

	len = data1_len;
	do {
		d1 = le32_to_cpup(p1);
		p1++;
		d2 = le32_to_cpup(p2);
		p2++;
	} while (d1 == d2 && (len -= 4) > 0);
	return cmp_int(d1, d2);
}

/*
 * ntfs_collate_file_name - Which of two filenames should be listed first
 * @vol: ntfs volume
 * @data1: first filename to collate
 * @data1_len: length in bytes of @data1(unused)
 * @data2: second filename to collate
 * @data2_len: length in bytes of @data2(unused)
 */
static int ntfs_collate_file_name(struct ntfs_volume *vol,
		const void *data1, const u32 data1_len,
		const void *data2, const u32 data2_len)
{
	int rc;

	rc = ntfs_file_compare_values(data1, data2, -EINVAL,
			IGNORE_CASE, vol->upcase, vol->upcase_len);
	if (!rc)
		rc = ntfs_file_compare_values(data1, data2,
			-EINVAL, CASE_SENSITIVE, vol->upcase, vol->upcase_len);
	return rc;
}

/*
 * ntfs_collate_ntofs_sid - Which of two SIDs should be listed first
 * @vol: ntfs volume (unused)
 * @data1: first SID to collate
 * @data1_len: length in bytes of @data1
 * @data2: second SID to collate
 * @data2_len: length in bytes of @data2
 *
 * SIDs compare field by field in on-disk order -- revision, sub-authority
 * count, identifier authority, sub-authorities -- which is the first-byte-
 * most-significant rule every NTFS collation follows (COLLATION_BINARY:
 * "the first byte is most significant"), with the NTOFS family's le32-
 * numeric rule for the sub-authorities. The identifier authority is 6
 * bytes big-endian, so memcmp over it is numeric. The sub-authorities
 * MUST compare as le32 values, not as raw bytes: RID 500 (f4 01 00 00)
 * sorts before RID 1000 (e8 03 00 00), and RID 1 before RID 256, both
 * of which a raw memcmp inverts. A SID that is a prefix of another
 * sorts first, as a consequence of the count comparison; the count is
 * more significant than the sub-authorities, so S-1-5-32-544 (count 2)
 * sorts before S-1-5-21-...-500 (count 4) even though 32 > 21.
 *
 * No upstream implementation exists to port: fs/ntfs, ntfs-3g/libntfs
 * and ntfs3 all leave the SID slot NULL (the 2005 libntfs table
 * still reads NULL for the SID slot, and the January 2026 fs/ntfs
 * patch series keeps it NULL). The order above is the ascending SID
 * values of layout.h. Count-vs-authority precedence is unobservable
 * on real SIDs (every non-5 authority has count 1; every count > 1
 * SID has authority 5); the count-vs-subs precedence is the
 * observable one and is pinned by test_quota_o_sid_collation.
 *
 * Returns: -1, 0 or 1 depending on how the SIDs compare, or -EINVAL
 * for a malformed SID (shorter than 8 bytes, length != 8 + 4 *
 * sub_authority_count, or count over the MS-DTYP maximum of 15).
 * Like ntfs_collate_ntofs_ulong it reports -EINVAL silently: the
 * caller (ntfs_ie_lookup) logs the collation error.
 */
static int ntfs_collate_ntofs_sid(struct ntfs_volume *vol,
		const void *data1, const u32 data1_len,
		const void *data2, const u32 data2_len)
{
	const struct ntfs_sid *s1 = data1, *s2 = data2;
	u32 d1, d2;
	int i, rc;

	if (data1_len < 8 || data2_len < 8)
		return -EINVAL;
	if (data1_len != 8u + 4u * s1->sub_authority_count ||
	    data2_len != 8u + 4u * s2->sub_authority_count)
		return -EINVAL;
	if (s1->sub_authority_count > 15 || s2->sub_authority_count > 15)
		return -EINVAL;

	if (s1->revision != s2->revision)
		return s1->revision < s2->revision ? -1 : 1;
	if (s1->sub_authority_count != s2->sub_authority_count)
		return s1->sub_authority_count < s2->sub_authority_count ? -1 : 1;
	rc = memcmp(s1->identifier_authority.value,
		    s2->identifier_authority.value, 6);
	if (rc)
		return rc < 0 ? -1 : 1;
	for (i = 0; i < s1->sub_authority_count; i++) {
		d1 = le32_to_cpu(s1->sub_authority[i]);
		d2 = le32_to_cpu(s2->sub_authority[i]);
		if (d1 != d2)
			return d1 < d2 ? -1 : 1;
	}
	return 0;
}

/*
 * ntfs_collate - collate two data items using a specified collation rule
 * @vol:	ntfs volume to which the data items belong
 * @cr:		collation rule to use when comparing the items
 * @data1:	first data item to collate
 * @data1_len:	length in bytes of @data1
 * @data2:	second data item to collate
 * @data2_len:	length in bytes of @data2
 *
 * Collate the two data items @data1 and @data2 using the collation rule @cr
 * and return -1, 0, ir 1 if @data1 is found, respectively, to collate before,
 * to match, or to collate after @data2. return -EINVAL if an error occurred.
 */
int ntfs_collate(struct ntfs_volume *vol, __le32 cr,
		const void *data1, const u32 data1_len,
		const void *data2, const u32 data2_len)
{
	switch (le32_to_cpu(cr)) {
	case le32_to_cpu(COLLATION_BINARY):
		return ntfs_collate_binary(vol, data1, data1_len,
					   data2, data2_len);
	case le32_to_cpu(COLLATION_FILE_NAME):
		return ntfs_collate_file_name(vol, data1, data1_len,
					      data2, data2_len);
	case le32_to_cpu(COLLATION_NTOFS_ULONG):
		return ntfs_collate_ntofs_ulong(vol, data1, data1_len,
						data2, data2_len);
	case le32_to_cpu(COLLATION_NTOFS_SID):
		return ntfs_collate_ntofs_sid(vol, data1, data1_len,
					      data2, data2_len);
	case le32_to_cpu(COLLATION_NTOFS_SECURITY_HASH):
		/*
		 * $SDH keys are (hash, security_id): two le32s, ordered
		 * hash-first then security_id -- exactly the ULONGS
		 * element-wise comparison.
		 */
		return ntfs_collate_ntofs_ulongs(vol, data1, data1_len,
						 data2, data2_len);
	case le32_to_cpu(COLLATION_NTOFS_ULONGS):
		return ntfs_collate_ntofs_ulongs(vol, data1, data1_len,
						 data2, data2_len);
	default:
		ntfs_error(vol->sb, "Unknown collation rule 0x%x",
			   le32_to_cpu(cr));
		return -EINVAL;
	}
}
