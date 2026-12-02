// SPDX-License-Identifier: GPL-2.0
/*
 * test_runlist.c - mapping-pairs encode/decode contract (round 69, F29).
 *
 * Direct round-trip test of ntfs_mapping_pairs_build() /
 * ntfs_mapping_pairs_decompress() on a fake in-memory volume. It proves
 * the Option A contract from docs/MAPPING-PAIRS-EMPTY-CHUNK-DESIGN.md:
 * a chunk always encodes >= 1 run, or the build fails with -ENOSPC and
 * the destination untouched -- never a zero-run chunk, which the decoder
 * rejects ("Invalid empty mapping pairs array", -EIO) and which would
 * remount a volume read-only under errors=remount-ro.
 *
 * Each case sweeps the chunk cap from 1 byte to the full pairs size and
 * walks the runlist chunk by chunk at that cap, asserting for every
 * chunk: either progress (stop_vcn advanced and the chunk decodes to
 * exactly the source runs in [chunk start, stop_vcn)) or zero progress
 * (stop_vcn unchanged and every destination byte still the sentinel).
 * The discriminating case is the design doc's §1 reproduction: a hole
 * run followed by a data run at LCN 900000, split with cap 3 -- on the
 * pre-fix build the second chunk comes out as the bytes 00 08 a0, an
 * empty pairs array for VCNs 4..11 that the decoder rejects.
 *
 * This test proves the build contract at the encode/decode boundary. It
 * does NOT prove the caller guard in __ntfs_attr_update_mapping_pairs()
 * end-to-end: no organic crowded-record + wide first run construction
 * is known, so the VFS-level test stays open (design doc §5/§7).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <inttypes.h>

/*
 * White-box: the test calls the driver's own build/decode functions, so
 * it sees the driver's own headers. core/ntfs/inode.h declares an
 * internal struct ntfs_attr and ntfs_getattr()/ntfs_setattr(), which
 * ntfscore.h also names; rename the internal ones, as core/vfs/api.c
 * does.
 */
#define ntfs_attr ntfs_attr_internal
#define ntfs_getattr ntfs_getattr_internal
#define ntfs_setattr ntfs_setattr_internal
#include "ntfs.h"
#undef ntfs_attr
#undef ntfs_getattr
#undef ntfs_setattr
#include "runlist.h"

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

/* ---- fake volume ----------------------------------------------------- */

/*
 * The build reads only vol->major_ver; the decoder also reads
 * vol->nr_clusters (LCN bounds), vol->cluster_size[_bits] (the
 * allocated-size/max-cluster accounting) and vol->sb for
 * __ntfs_error(), which tolerates NULL. No device, no mount.
 */
static struct ntfs_volume tvol;

static void init_vol(void)
{
	memset(&tvol, 0, sizeof(tvol));
	tvol.major_ver = 3;
	tvol.cluster_size = 4096;
	tvol.cluster_size_bits = 12;
	tvol.nr_clusters = 0x1000000; /* covers every LCN used below */
	tvol.sb = NULL;
}

/* ---- runlist literals ------------------------------------------------ */

#define RL(v, l, n) { (v), (l), (n) }
#define RL_END(v) { (v), LCN_ENOENT, 0 }

static s64 rl_total(const struct runlist_element *rl)
{
	s64 total = 0;

	for (; rl->length; rl++)
		total += rl->length;
	return total;
}

/* ---- fabricated attribute record for the decoder --------------------- */

/*
 * Decode @chunk_len bytes at @chunk as the mapping pairs of a fabricated
 * non-resident attribute record covering [lowest_vcn, highest_vcn].
 * allocated_size is set to exactly (highest_vcn - lowest_vcn + 1)
 * clusters, so the decoder's base-extent max-cluster accounting adds no
 * synthetic NOT_MAPPED run. Returns the decoded runlist (kvfree() it)
 * or an ERR_PTR.
 */
static struct runlist_element *decode_chunk(const s8 *chunk, int chunk_len,
		s64 lowest_vcn, s64 highest_vcn, size_t *count)
{
	static u8 abuf[4096];
	struct attr_record *a = (struct attr_record *)abuf;

	CHECK_MSG(chunk_len + 64 <= (int)sizeof(abuf),
		  "chunk too big for decode buffer: %d", chunk_len);
	if (chunk_len + 64 > (int)sizeof(abuf))
		return ERR_PTR(-EINVAL);
	memset(abuf, 0, sizeof(abuf));
	a->non_resident = 1;
	a->data.non_resident.lowest_vcn = cpu_to_le64(lowest_vcn);
	a->data.non_resident.highest_vcn = cpu_to_le64(highest_vcn);
	a->data.non_resident.allocated_size =
		cpu_to_le64((highest_vcn - lowest_vcn + 1) * 4096);
	a->data.non_resident.data_size =
		a->data.non_resident.allocated_size;
	a->data.non_resident.initialized_size =
		a->data.non_resident.allocated_size;
	a->data.non_resident.mapping_pairs_offset = cpu_to_le16(64);
	a->length = cpu_to_le32(64 + chunk_len);
	memcpy(abuf + 64, chunk, chunk_len);
	return ntfs_mapping_pairs_decompress(&tvol, a, NULL, count);
}

/*
 * The source runs overlapping [from, to) -- chunks always start and end
 * on run boundaries in the sweep, so this is an exact slice.
 */
static int slice_runs(const struct runlist_element *rl, s64 from, s64 to,
		struct runlist_element *out, int max)
{
	int n = 0;

	for (; rl->length; rl++) {
		if (rl->vcn >= to)
			break;
		if (rl->vcn + rl->length <= from)
			continue;
		if (n >= max)
			return -1;
		out[n++] = *rl;
	}
	return n;
}

static bool runs_match(const struct runlist_element *dec, size_t ndec,
		const struct runlist_element *src, int nsrc, s64 lowest_vcn)
{
	size_t i = 0;
	int j;

	/* Non-base chunks decode with a leading NOT_MAPPED run [0, lowest). */
	if (lowest_vcn > 0) {
		if (ndec < 1 || dec[0].vcn != 0 ||
		    dec[0].lcn != LCN_RL_NOT_MAPPED ||
		    dec[0].length != lowest_vcn)
			return false;
		i = 1;
	}
	if (ndec - i != (size_t)nsrc + 1)
		return false;
	for (j = 0; j < nsrc; j++, i++) {
		if (dec[i].vcn != src[j].vcn ||
		    dec[i].length != src[j].length)
			return false;
		if (src[j].lcn == LCN_HOLE) {
			if (dec[i].lcn != LCN_HOLE)
				return false;
		} else if (dec[i].lcn != src[j].lcn) {
			return false;
		}
	}
	/* Terminator: base chunks end LCN_ENOENT, non-base LCN_RL_NOT_MAPPED. */
	if (dec[i].length != 0)
		return false;
	if (lowest_vcn == 0) {
		if (dec[i].lcn != LCN_ENOENT)
			return false;
	} else if (dec[i].lcn != LCN_RL_NOT_MAPPED) {
		return false;
	}
	return dec[i].vcn == src[nsrc - 1].vcn + src[nsrc - 1].length;
}

/*
 * Check one built chunk: it decodes to exactly the source runs in
 * [from, to).
 */
static void check_chunk(const char *name, int cap, const s8 *dst,
		const struct runlist_element *rl, s64 from, s64 to)
{
	struct runlist_element slice[128];
	struct runlist_element *dec;
	size_t ndec = 0;
	int chunk_len, n;

	n = slice_runs(rl, from, to, slice, 128);
	CHECK_MSG(n > 0, "%s cap %d: no source runs in [%lld, %lld)",
		  name, cap, (long long)from, (long long)to);
	if (n <= 0)
		return;
	CHECK_MSG(slice[0].vcn == from,
		  "%s cap %d: chunk starts mid-run at %lld", name, cap,
		  (long long)from);
	chunk_len = ntfs_get_size_for_mapping_pairs(&tvol, rl, from, to - 1,
			0);
	CHECK_MSG(chunk_len > 0, "%s cap %d: get_size failed %d", name, cap,
		  chunk_len);
	if (chunk_len <= 0)
		return;
	CHECK_MSG(dst[chunk_len - 1] == 0,
		  "%s cap %d: chunk has no terminator at %d", name, cap,
		  chunk_len - 1);
	/*
	 * Note: bytes past the terminator may hold partial bytes of the
	 * next run (the build writes a run's length bytes before it
	 * learns the LCN bytes do not fit). That is the pre-existing
	 * partial-chunk shape -- the decoder stops at the terminator --
	 * and is NOT asserted here. Only the zero-progress case (no run
	 * encoded at all) must leave the destination untouched, which
	 * the sweep asserts separately.
	 */
	dec = decode_chunk(dst, chunk_len, from, to - 1, &ndec);
	CHECK_MSG(!IS_ERR(dec), "%s cap %d: chunk [%lld, %lld) does not decode: %ld",
		  name, cap, (long long)from, (long long)to,
		  dec ? (long)PTR_ERR(dec) : 0L);
	if (IS_ERR(dec))
		return;
	CHECK_MSG(runs_match(dec, ndec, slice, n, from),
		  "%s cap %d: chunk [%lld, %lld) decodes to different runs",
		  name, cap, (long long)from, (long long)to);
	kvfree(dec);
}

/* ---- the split sweep -------------------------------------------------- */

/*
 * Walk @rl chunk by chunk at every cap from 1 to the full pairs size.
 * At each cap, every chunk must either make progress (and decode to
 * exactly its source runs) or make zero progress with the destination
 * untouched. Returns the number of caps that hit zero progress (the
 * discriminator case must hit at least one: it exercises the fix).
 */
static int sweep_case(const char *name, struct runlist_element *rl)
{
	static s8 dst[2048];
	s64 total = rl_total(rl);
	int full = ntfs_get_size_for_mapping_pairs(&tvol, rl, 0, -1, 0);
	int zero_caps = 0;
	int cap;

	CHECK_MSG(full > 0, "%s: get_size failed %d", name, full);
	CHECK_MSG(full < (int)sizeof(dst),
		  "%s: runlist too big for sweep buffer: %d", name, full);
	if (full <= 0 || full >= (int)sizeof(dst))
		return 0;
	for (cap = 1; cap <= full; cap++) {
		s64 vcn = 0;

		for (;;) {
			s64 stop = -1;
			struct runlist_element *stop_rl = NULL;
			unsigned int de_cnt = 0;
			int err, i;
			bool untouched;

			memset(dst, 0xAA, sizeof(dst));
			err = ntfs_mapping_pairs_build(&tvol, dst, cap, rl,
					vcn, -1, &stop, &stop_rl, &de_cnt);
			if (err == 0) {
				CHECK_MSG(stop == total,
					  "%s cap %d: build ok but stop_vcn %lld != total %lld",
					  name, cap, (long long)stop,
					  (long long)total);
				if (stop == total)
					check_chunk(name, cap, dst, rl, vcn,
							stop);
				break;
			}
			CHECK_MSG(err == -ENOSPC,
				  "%s cap %d: build err %d", name, cap, err);
			if (err != -ENOSPC)
				break;
			if (stop == vcn) {
				/* Zero progress: the destination must be untouched. */
				untouched = true;
				for (i = 0; i < cap; i++) {
					if (dst[i] != (s8)0xAA) {
						untouched = false;
						break;
					}
				}
				CHECK_MSG(untouched,
					  "%s cap %d: zero-progress build touched dst (dst[0]=0x%02x dst[1]=0x%02x dst[2]=0x%02x)",
					  name, cap,
					  (unsigned char)dst[0],
					  cap > 1 ? (unsigned char)dst[1] : 0,
					  cap > 2 ? (unsigned char)dst[2] : 0);
				zero_caps++;
				break;
			}
			CHECK_MSG(stop > vcn,
				  "%s cap %d: stop_vcn went backwards: %lld < %lld",
				  name, cap, (long long)stop, (long long)vcn);
			if (stop <= vcn)
				break;
			check_chunk(name, cap, dst, rl, vcn, stop);
			vcn = stop;
		}
	}
	return zero_caps;
}

/* ---- cases ------------------------------------------------------------ */

/*
 * Design doc §1, the discriminating case: [hole 4, data @900000 len 8,
 * data @900000+0x8000 len 8], split with cap 3. The second chunk's first
 * run needs 5 bytes (1 header + 1 length + 3 LCN-delta) against a cap
 * of 3. On the pre-fix build it comes out as the bytes 00 08 a0 -- an
 * empty pairs array for VCNs 4..11 that the decoder rejects.
 */
static void test_empty_chunk_discriminator(void)
{
	struct runlist_element rl[] = {
		RL(0, LCN_HOLE, 4),
		RL(4, 900000, 8),
		RL(12, 900000 + 0x8000, 8),
		RL_END(20),
	};
	int zero_caps = sweep_case("empty-chunk", rl);

	CHECK_MSG(zero_caps > 0,
		  "empty-chunk: no cap hit zero progress -- the fix is not exercised");
	/*
	 * The decoder stays strict: the exact bytes the pre-fix build
	 * emitted for the second chunk must still be rejected.
	 */
	{
		static const s8 empty_chunk[] = { 0x00, 0x08, (s8)0xA0 };
		struct runlist_element *dec;
		size_t ndec = 0;

		dec = decode_chunk(empty_chunk, sizeof(empty_chunk), 4, 11,
				&ndec);
		CHECK_MSG(IS_ERR(dec),
			  "empty-chunk: decoder accepted the empty chunk 00 08 a0");
		if (!IS_ERR(dec))
			kvfree(dec);
		else
			CHECK_MSG(PTR_ERR(dec) == -EIO,
				  "empty-chunk: decoder rejected 00 08 a0 with %ld, not -EIO",
				  (long)PTR_ERR(dec));
	}
	printf("test_empty_chunk_discriminator\n");
}

/* Single data run, lengths at the signed significant-bytes boundaries. */
static void test_single_run_lengths(void)
{
	static const s64 lens[] = {
		0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000,
		0xFFFF, 0x10000, 0x7FFFFF, 0x800000,
	};
	size_t i;

	for (i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
		struct runlist_element rl[] = {
			RL(0, 1000, lens[i]),
			RL_END(lens[i]),
		};

		sweep_case("single-run", rl);
	}
	printf("test_single_run_lengths\n");
}

/* Two data runs, LCN deltas at the signed significant-bytes boundaries. */
static void test_two_run_deltas(void)
{
	static const s64 deltas[] = {
		0x7F, 0x80, 0x7FFF, 0x8000, -0x80, -0x81, 0x7FFFFF,
	};
	size_t i;

	for (i = 0; i < sizeof(deltas) / sizeof(deltas[0]); i++) {
		struct runlist_element rl[] = {
			RL(0, 0x1000, 8),
			RL(8, 0x1000 + deltas[i], 8),
			RL_END(16),
		};

		sweep_case("two-run-delta", rl);
	}
	/* Large negative delta: first run high, second run low. */
	{
		struct runlist_element rl[] = {
			RL(0, 0x800000, 8),
			RL(8, 0x1000, 8),
			RL_END(16),
		};

		sweep_case("two-run-neg-delta", rl);
	}
	printf("test_two_run_deltas\n");
}

/* 60-run fragmented runlist, split sweep over every cap. */
static void test_fragmented_60(void)
{
	struct runlist_element rl[61];
	s64 vcn = 0;
	int i;

	for (i = 0; i < 60; i++) {
		if (i % 3 == 2) {
			rl[i].vcn = vcn;
			rl[i].lcn = LCN_HOLE;
			rl[i].length = (i % 3) + 1;
		} else {
			rl[i].vcn = vcn;
			rl[i].lcn = 100000 + i * 0x1000 + (i % 7) * 0x123;
			rl[i].length = (i % 5) + 1;
		}
		vcn += rl[i].length;
	}
	rl[60].vcn = vcn;
	rl[60].lcn = LCN_ENOENT;
	rl[60].length = 0;
	sweep_case("fragmented-60", rl);
	printf("test_fragmented_60\n");
}

/* Holes interspersed with wide-delta data runs. */
static void test_holes_wide_deltas(void)
{
	struct runlist_element rl[] = {
		RL(0, LCN_HOLE, 4),
		RL(4, 0x900000, 8),
		RL(12, LCN_HOLE, 2),
		RL(14, 0x1000, 4),
		RL(18, LCN_HOLE, 16),
		RL(34, 0xE00000, 8),
		RL_END(42),
	};

	sweep_case("holes-wide-deltas", rl);
	printf("test_holes_wide_deltas\n");
}

/* Huge runs. */
static void test_huge_runs(void)
{
	struct runlist_element rl[] = {
		RL(0, 0x1000, 0x800000),
		RL(0x800000, LCN_HOLE, 0x100),
		RL(0x800100, 0x900000, 0x400000),
		RL_END(0xC00100),
	};

	sweep_case("huge-runs", rl);
	printf("test_huge_runs\n");
}

/* Hole-first with a high absolute LCN. */
static void test_hole_first_high_lcn(void)
{
	struct runlist_element rl[] = {
		RL(0, LCN_HOLE, 8),
		RL(8, 0xE00000, 8),
		RL(16, 0xE00000 + 0x8000, 8),
		RL_END(24),
	};
	int zero_caps = sweep_case("hole-first-high-lcn", rl);

	CHECK_MSG(zero_caps > 0,
		  "hole-first-high-lcn: no cap hit zero progress -- the fix is not exercised");
	printf("test_hole_first_high_lcn\n");
}

int main(void)
{
	init_vol();
	test_empty_chunk_discriminator();
	test_single_run_lengths();
	test_two_run_deltas();
	test_fragmented_60();
	test_holes_wide_deltas();
	test_huge_runs();
	test_hole_first_high_lcn();
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
