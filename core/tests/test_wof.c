/*
 * test_wof.c - WOF (Windows Overlay Filter) detection.
 *
 * Round 42, docs/WOF-DESIGN.md §4 step 5: a WOF-compressed file is
 * detected at inode load (NInoWofCompressed, set from the REPARSE_TAG_WOF
 * payload) and every path that would read or mutate it refuses, because
 * the unnamed $DATA is a sparse stream holding no data: reading it
 * through the ordinary path would return silent zeros. Round 47
 * (wof.c) replaces the read refusal with real decompression: a file
 * with a valid format and a WofCompressedData stream now reads back
 * its content (test_wof_decompress), while this group's stream-less
 * fixture fails in the decompressor -- -ENOENT for a valid format
 * with no stream (upstream returns the iget error verbatim), still
 * -EOPNOTSUPP for a WIM provider or an unknown format (no workspace
 * exists for those). Mutation paths still refuse -EOPNOTSUPP.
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
#include <pthread.h>

#include "ntfscore.h"
#include "ntfsport/bdev.h"
#include "ntfs_image.h"
#include "../ntfs/ea.h"
#include "../ntfs/lib/lib.h"
#include "../ntfs/ntfs_codec.h"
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

/*
 * test_wof_lib - the WOF lib/ decompressors decode hand-crafted valid
 * streams (round 43, docs/WOF-DESIGN.md §4 step 1).
 *
 * No encoder exists in the fork, so there is no compress -> decompress
 * round-trip to test. Instead each decompressor is fed a stream built
 * by hand from its own format, as the decompressor's source reads it:
 *
 * XPRESS: a Huffman code with exactly two 1-bit symbols, 'A' (0x41,
 * code 0) and 'B' (0x42, code 1) -- the 256-byte length header holds
 * those two lengths and zeroes elsewhere. All-zero bits decode 'A'
 * repeatedly; a leading 1 bit decodes 'B' first. This exercises the
 * real Huffman table build and symbol decode, not just the entry
 * point.
 *
 * LZX: one uncompressed block (type 3). The 4-bit header (type +
 * size flag) and the 16-bit block size are packed MSB-first into
 * 16-bit little-endian units, the way the bitstream reader consumes
 * them; then three nonzero recent offsets and the raw payload. The
 * payload holds no 0xE8 byte, so the E8 postprocess is a no-op.
 *
 * Discriminating: without the lib/ commit this file does not link
 * (undefined xpress_/lzx_ symbols). Full codec coverage with real
 * compressed chunks is design §7 T2, which needs Windows-made blobs
 * or a Python encoder and lands with the wof.c step.
 */
/* Hand-crafted valid streams, shared by test_wof_lib (direct lib/ calls)
 * and test_wof_codec_ops (the same streams through the ops tables).
 * See test_wof_lib's comment for how each stream is built. */
static const unsigned char xpress_hdr[256] = {
	[32] = 0x10, /* lens[65] ('A') = 1, high nibble */
	[33] = 0x01, /* lens[66] ('B') = 1, low nibble */
};
static const unsigned char xpress_bits_ab[4] = {
	0x00, 0x80, 0x00, 0x00, /* first bit 1 -> 'B', then 'A's */
};
/* LZX: one uncompressed 16-byte block. Header words: type 3 (011),
 * size-flag 0, size 16. Word 0 = 0110 000000000001 = 0x6001,
 * word 1 = 0x0000 (low 4 size bits + align padding). Stored LE. */
static const unsigned char lzx_in[32] = {
	0x01, 0x60, 0x00, 0x00,		/* header */
	0x01, 0x00, 0x00, 0x00,		/* recent[0] */
	0x01, 0x00, 0x00, 0x00,		/* recent[1] */
	0x01, 0x00, 0x00, 0x00,		/* recent[2] */
	'H', 'e', 'l', 'l', 'o', ',', ' ', 'W',
	'O', 'F', ' ', 'l', 'i', 'b', '!', '\0',
};

static void test_wof_lib(void)
{
	/* XPRESS: 256-byte length header + 4 zero bitstream bytes. */
	unsigned char in[256 + 4];
	unsigned char out[16];
	struct xpress_decompressor *xd;
	struct lzx_decompressor *ld;
	int rc;

	/* --- XPRESS --- */
	xd = xpress_allocate_decompressor();
	CHECK_MSG(xd != NULL, "xpress_allocate_decompressor");
	if (xd) {
		memset(in, 0, sizeof(in));
		memcpy(in, xpress_hdr, sizeof(xpress_hdr));
		memset(out, 0, sizeof(out));
		rc = xpress_decompress(xd, in, sizeof(in), out, sizeof(out));
		CHECK_EQ(rc, 0, "xpress all-A decode");
		CHECK_MSG(!memcmp(out, "AAAAAAAAAAAAAAAA", 16),
			  "xpress all-A output");
		CHECK_EQ(xpress_decompress(xd, in, 100, out, sizeof(out)),
			 -1, "xpress truncated input rejected");

		memcpy(in + 256, xpress_bits_ab, sizeof(xpress_bits_ab));
		memset(out, 0, sizeof(out));
		rc = xpress_decompress(xd, in, sizeof(in), out, 4);
		CHECK_EQ(rc, 0, "xpress BAAA decode");
		CHECK_MSG(!memcmp(out, "BAAA", 4), "xpress BAAA output");
		xpress_free_decompressor(xd);
	}

	/* --- LZX: one uncompressed 16-byte block --- */
	ld = lzx_allocate_decompressor();
	CHECK_MSG(ld != NULL, "lzx_allocate_decompressor");
	if (ld) {
		memset(out, 0, sizeof(out));
		rc = lzx_decompress(ld, lzx_in, sizeof(lzx_in),
				    out, sizeof(out));
		CHECK_EQ(rc, 0, "lzx uncompressed-block decode");
		CHECK_MSG(!memcmp(out, "Hello, WOF lib!", 15),
			  "lzx uncompressed-block output");
		CHECK_EQ(lzx_decompress(ld, lzx_in, 20, out, sizeof(out)),
			 -1, "lzx truncated input rejected");
		lzx_free_decompressor(ld);
	}
}

/*
 * test_wof_codec - the transparent compression codec interface
 * (round 44, docs/WOF-DESIGN.md §4 step 2, upstream f2240a2ff4db).
 *
 * ntfs_codec.h has no users yet: nothing in the driver calls through
 * struct ntfs_codec_ops. The test is therefore compilation plus
 * interface-level checks: the enum values (LZNT1 first, the WOF
 * codecs after it when the gate is on) and a dummy ops table whose
 * members are functions with exactly the signatures the header
 * declares -- a signature drift in the header fails compilation
 * here, and the table is called through, so the member types are
 * exercised, not just named.
 *
 * Discriminating: without the header this file does not compile
 * (unknown struct ntfs_codec_ops / NTFS_CODEC_LZNT1).
 */
static size_t dummy_scratch_size(u32 chunk_size)
{
	return chunk_size;
}

static int dummy_decompress_chunk(void *scratch, const void *src, size_t src_len,
				  void *dst, size_t dst_len, u32 chunk_size)
{
	(void)scratch; (void)src; (void)src_len;
	(void)dst; (void)dst_len; (void)chunk_size;
	return 0;
}

static int dummy_decompress_pages(struct page *dest_pages[], int completed_pages[],
				  int *dest_index, int *dest_ofs,
				  int dest_max_index, int dest_max_ofs,
				  int xpage, char *xpage_done,
				  u8 *cb_start, u32 cb_size,
				  loff_t i_size, s64 initialized_size)
{
	(void)dest_pages; (void)completed_pages;
	(void)dest_index; (void)dest_ofs;
	(void)dest_max_index; (void)dest_max_ofs;
	(void)xpage; (void)xpage_done;
	(void)cb_start; (void)cb_size;
	(void)i_size; (void)initialized_size;
	return 0;
}

static int dummy_compress_subblock(struct compress_context *pctx,
				   const char *inbuf, int bufsize, char *outbuf)
{
	(void)pctx; (void)inbuf; (void)bufsize; (void)outbuf;
	return 0;
}

static const struct ntfs_codec_ops dummy_codec_ops = {
	.id = NTFS_CODEC_LZNT1,
	.name = "dummy",
	.scratch_size = dummy_scratch_size,
	.decompress_chunk = dummy_decompress_chunk,
	.decompress_pages = dummy_decompress_pages,
	.compress_subblock = dummy_compress_subblock,
};

static void test_wof_codec(void)
{
	CHECK_EQ(NTFS_CODEC_LZNT1, 0, "NTFS_CODEC_LZNT1 == 0");
#ifdef NTFS_WOF_COMPRESSION
	CHECK_EQ(NTFS_CODEC_XPRESS4K, 1, "NTFS_CODEC_XPRESS4K == 1");
	CHECK_EQ(NTFS_CODEC_XPRESS8K, 2, "NTFS_CODEC_XPRESS8K == 2");
	CHECK_EQ(NTFS_CODEC_XPRESS16K, 3, "NTFS_CODEC_XPRESS16K == 3");
	CHECK_EQ(NTFS_CODEC_LZX32K, 4, "NTFS_CODEC_LZX32K == 4");
#endif
	CHECK_EQ(dummy_codec_ops.id, NTFS_CODEC_LZNT1, "ops table id");
	CHECK_MSG(dummy_codec_ops.name && !strcmp(dummy_codec_ops.name, "dummy"),
		  "ops table name");
	CHECK_EQ(dummy_codec_ops.scratch_size(4096), 4096, "scratch_size call");
	CHECK_EQ(dummy_codec_ops.decompress_chunk(NULL, NULL, 0, NULL, 0, 4096),
		 0, "decompress_chunk call");
	CHECK_EQ(dummy_codec_ops.decompress_pages(NULL, NULL, NULL, NULL,
						  0, 0, 0, NULL, NULL, 0, 0, 0),
		 0, "decompress_pages call");
	CHECK_EQ(dummy_codec_ops.compress_subblock(NULL, NULL, 0, NULL),
		 0, "compress_subblock call");
}

/*
 * test_wof_codec_ops - the LZX/XPRESS codec ops tables (round 45,
 * docs/WOF-DESIGN.md §4 step 3, upstream 7ddb3fef3532).
 *
 * The tables are the first users of the codec interface: each one
 * names its codec, reports the scratch size its decompressor needs,
 * and decodes a chunk through the table. The test feeds the same
 * hand-crafted streams test_wof_lib decodes directly (file-scope
 * xpress_hdr / xpress_bits_ab / lzx_in) through the ops tables
 * instead and compares the output: a table wired to the wrong
 * decompressor, or a scratch_size that under-reports, fails here.
 * The tables carry no decompress_pages / compress_subblock
 * (chunk-only, as upstream defines them), and scratch_size ignores
 * the chunk size (the decompressor state is one fixed-size struct
 * whatever the unit).
 *
 * Discriminating: without this commit the file does not link
 * (undefined ntfs_xpress4k_codec_ops / ntfs_lzx32k_codec_ops).
 * The full path (wof.c choosing a table by reparse format) is
 * design §7 T2 and lands with the wof.c step.
 */
static void test_wof_codec_ops(void)
{
#ifdef NTFS_WOF_COMPRESSION
	static const struct ntfs_codec_ops *const xpress_ops[] = {
		&ntfs_xpress4k_codec_ops,
		&ntfs_xpress8k_codec_ops,
		&ntfs_xpress16k_codec_ops,
	};
	static const u32 xpress_units[] = { 4096, 8192, 16384 };
	static const enum ntfs_codec_id xpress_ids[] = {
		NTFS_CODEC_XPRESS4K, NTFS_CODEC_XPRESS8K, NTFS_CODEC_XPRESS16K,
	};
	static const char *const xpress_names[] = {
		"xpress4k", "xpress8k", "xpress16k",
	};
	unsigned char in[256 + 4];
	unsigned char out[16];
	size_t i;
	int rc;

	/* --- table shape: id, name, chunk-only, scratch_size --- */
	for (i = 0; i < sizeof(xpress_ops) / sizeof(xpress_ops[0]); i++) {
		const struct ntfs_codec_ops *ops = xpress_ops[i];

		CHECK_EQ(ops->id, xpress_ids[i], "xpress ops id");
		CHECK_MSG(ops->name && !strcmp(ops->name, xpress_names[i]),
			  "xpress ops name");
		CHECK(ops->decompress_pages == NULL);
		CHECK(ops->compress_subblock == NULL);
		CHECK(ops->scratch_size != NULL);
		CHECK(ops->decompress_chunk != NULL);
		CHECK_MSG(ops->scratch_size(4096) == ops->scratch_size(16384),
			  "xpress scratch_size chunk-size independent");
		CHECK_MSG(ops->scratch_size(4096) > 0,
			  "xpress scratch_size nonzero");
	}
	CHECK_EQ(ntfs_lzx32k_codec_ops.id, NTFS_CODEC_LZX32K, "lzx ops id");
	CHECK_MSG(ntfs_lzx32k_codec_ops.name &&
		  !strcmp(ntfs_lzx32k_codec_ops.name, "lzx32k"),
		  "lzx ops name");
	CHECK(ntfs_lzx32k_codec_ops.decompress_pages == NULL);
	CHECK(ntfs_lzx32k_codec_ops.compress_subblock == NULL);
	CHECK(ntfs_lzx32k_codec_ops.scratch_size != NULL);
	CHECK(ntfs_lzx32k_codec_ops.decompress_chunk != NULL);
	CHECK_MSG(ntfs_lzx32k_codec_ops.scratch_size(4096) ==
		  ntfs_lzx32k_codec_ops.scratch_size(32768),
		  "lzx scratch_size chunk-size independent");
	CHECK_MSG(ntfs_lzx32k_codec_ops.scratch_size(4096) > 0,
		  "lzx scratch_size nonzero");

	/* --- decode through the tables --- */
	memset(in, 0, sizeof(in));
	memcpy(in, xpress_hdr, sizeof(xpress_hdr));
	for (i = 0; i < sizeof(xpress_ops) / sizeof(xpress_ops[0]); i++) {
		const struct ntfs_codec_ops *ops = xpress_ops[i];
		void *scratch = malloc(ops->scratch_size(xpress_units[i]));

		CHECK_MSG(scratch != NULL, "xpress ops scratch alloc");
		if (!scratch)
			continue;
		memset(scratch, 0, ops->scratch_size(xpress_units[i]));
		memset(out, 0, sizeof(out));
		rc = ops->decompress_chunk(scratch, in, sizeof(in),
					   out, sizeof(out), xpress_units[i]);
		CHECK_EQ(rc, 0, "xpress ops all-A decode");
		CHECK_MSG(!memcmp(out, "AAAAAAAAAAAAAAAA", 16),
			  "xpress ops all-A output");
		CHECK_EQ(ops->decompress_chunk(scratch, in, 100,
					       out, sizeof(out), xpress_units[i]),
			 -1, "xpress ops truncated input rejected");
		free(scratch);
	}
	/* BAAA through the 4K table only: the three tables share the
	 * wrapper, so one BAAA case pins the bitstream path. */
	{
		const struct ntfs_codec_ops *ops = &ntfs_xpress4k_codec_ops;
		void *scratch = malloc(ops->scratch_size(4096));

		CHECK_MSG(scratch != NULL, "xpress4k ops scratch alloc");
		if (scratch) {
			memcpy(in + 256, xpress_bits_ab, sizeof(xpress_bits_ab));
			memset(scratch, 0, ops->scratch_size(4096));
			memset(out, 0, sizeof(out));
			rc = ops->decompress_chunk(scratch, in, sizeof(in),
						   out, 4, 4096);
			CHECK_EQ(rc, 0, "xpress ops BAAA decode");
			CHECK_MSG(!memcmp(out, "BAAA", 4), "xpress ops BAAA output");
			free(scratch);
		}
	}
	/* LZX through its table. */
	{
		const struct ntfs_codec_ops *ops = &ntfs_lzx32k_codec_ops;
		void *scratch = malloc(ops->scratch_size(32768));

		CHECK_MSG(scratch != NULL, "lzx ops scratch alloc");
		if (scratch) {
			memset(scratch, 0, ops->scratch_size(32768));
			memset(out, 0, sizeof(out));
			rc = ops->decompress_chunk(scratch, lzx_in, sizeof(lzx_in),
						   out, sizeof(out), 32768);
			CHECK_EQ(rc, 0, "lzx ops uncompressed-block decode");
			CHECK_MSG(!memcmp(out, "Hello, WOF lib!", 15),
				  "lzx ops uncompressed-block output");
			CHECK_EQ(ops->decompress_chunk(scratch, lzx_in, 20,
						       out, sizeof(out), 32768),
				 -1, "lzx ops truncated input rejected");
			free(scratch);
		}
	}
#endif /* NTFS_WOF_COMPRESSION */
}

/*
 * test_wof_codec_ops_lznt1 - the LZNT1 codec ops table (round 46,
 * docs/WOF-DESIGN.md §4 step 4, upstream c34e33a60fc7).
 *
 * Unlike the LZX/XPRESS tables (chunk-only, design §4 step 3), the
 * LZNT1 table binds the live compression code: decompress_pages is
 * ntfs_decompress() and compress_subblock is ntfs_compress_block(),
 * both static in core/ntfs/compress.c. The table carries no
 * decompress_chunk / scratch_size (no chunk API for LZNT1), and
 * unlike the other tables it is not guarded by
 * NTFS_WOF_COMPRESSION: LZNT1 is the live codec, always built.
 *
 * A direct decode through the table is not reachable from this TU:
 * decompress_pages needs real struct page objects plus the global
 * ntfs_cb_lock (and uncompressed sub-blocks must be a full
 * NTFS_SB_SIZE), and compress_subblock needs a struct
 * compress_context, which is file-local to compress.c. The
 * functional check is therefore the test_compress suite, unchanged:
 * both call sites (ntfs_read_compressed_block, ntfs_write_cb) now go
 * through the table, so a table wired to the wrong functions breaks
 * compressed reads and writes there. This group pins the table shape
 * and the link dependency.
 *
 * Discriminating: without this commit the file does not link
 * (undefined ntfs_lznt1_codec_ops).
 */
static void test_wof_codec_ops_lznt1(void)
{
	CHECK_EQ(ntfs_lznt1_codec_ops.id, NTFS_CODEC_LZNT1, "lznt1 ops id");
	CHECK_MSG(ntfs_lznt1_codec_ops.name &&
		  !strcmp(ntfs_lznt1_codec_ops.name, "lznt1"),
		  "lznt1 ops name");
	CHECK(ntfs_lznt1_codec_ops.decompress_pages != NULL);
	CHECK(ntfs_lznt1_codec_ops.compress_subblock != NULL);
	CHECK(ntfs_lznt1_codec_ops.decompress_chunk == NULL);
	CHECK(ntfs_lznt1_codec_ops.scratch_size == NULL);
}

/* ---- WOF decompression (round 47) -------------------------------------- */

/*
 * test_wof_decompress - non-resident WOF decompression (round 47,
 * docs/WOF-DESIGN.md §4 step 6, upstream 2bef615ebf28).
 *
 * The fixtures are driver-made WOF files with a REAL WofCompressedData
 * stream: each file is created sparse through the driver and the
 * stream's bytes (table + chunks, built below) are written into the
 * file's unnamed $DATA through the public API, which allocates the
 * clusters; patch_wof.py then re-homes those clusters into the
 * named stream and restores the unnamed $DATA as a sparse hole of
 * the logical size, and adds the reparse point. No Windows round
 * trip and no checked-in blobs: every chunk is built from its own
 * format, by hand, in this file. The stream is built by the patcher
 * rather than here because creating a named $DATA stream needs
 * ntfs_attr_add(), which lives in core/ntfs/inode.h, and tests
 * cannot include that header (its struct ntfs_attr / ntfs_getattr
 * collide with the public ones in ntfscore.h -- see test_links.c
 * and the $EA hook in test_journal.c).
 *
 * Chunk builders (no encoder exists in the fork):
 *  - stored: the chunk IS the plaintext (src_len == dst_len), so any
 *    plaintext works; the table + routing are exercised, not a codec.
 *  - XPRESS: a run of one literal. The 256-byte Huffman header is the
 *    round-43 2-symbol table ('A' code 0, 'B' code 1); a run of 'A's
 *    is all-zero bits, 'B's all-one bits.
 *  - LZX: one verbatim block decoding a run of one literal. The
 *    block header, the precode (symbols 0/1/16, lengths 1/2/2) and
 *    the delta-coded maincode/lencode lengths are emitted by a
 *    bit-writer below; the data is out_len 1-bit codes. An LZX
 *    uncompressed block can NOT be used here: wof.c rejects a chunk
 *    whose stored size exceeds its decompressed size, and an
 *    uncompressed block carries 16 bytes of header over its payload.
 *    (The lib-level test still covers uncompressed blocks.)
 * Both real-codec builders are validated by decoding through the
 * ops table directly before any fixture is built, so a builder bug
 * fails here with a clear location instead of as a mystery in the
 * fixture read.
 *
 * Coverage (design §7): T1 (stored chunks, all four formats, plus
 * multi-chunk files and a short tail chunk), T2 (real XPRESS4K/8K/16K
 * and LZX chunks through wof.c -- the codec tables are chosen by
 * reparse format), T3 (six crafted corrupt chunk tables, each
 * returning -EINVAL with the volume still mounted), T7 (chunks
 * spanning 2/4/8/16 folios). T4/T5 stay in test_wof_detection.
 * The page-size matrix (NTFS_PAGE_SHIFT 14) is not run: no 16K-page
 * build exists in CI yet; the fallback path is page-size agnostic
 * by construction (it never assumes folio == chunk).
 *
 * Discriminating: without this commit ntfs_read on these files
 * returns -EOPNOTSUPP (round-42 refusal) or -ENOENT (no stream);
 * with it the reads return the plaintext. On the pre-wof.c tree
 * every good case below fails.
 */

/*
 * The WofCompressedData stream itself is built by patch_wof.py, not
 * here: creating a named $DATA stream needs ntfs_attr_add(), which
 * lives in core/ntfs/inode.h, and tests cannot include that header
 * (its struct ntfs_attr / ntfs_getattr collide with the public ones
 * in ntfscore.h -- see test_links.c and the $EA hook in
 * test_journal.c). So phase 1 writes each stream's bytes into the
 * file's unnamed $DATA through the public API (a normal write, which
 * allocates the clusters), and phase 2's patcher re-homes those
 * clusters into the named stream and restores the unnamed $DATA as
 * a sparse hole of the logical size. The file is truncated to the
 * stream length first, so the unnamed $DATA's data_size is the
 * stream length the patcher reads back.
 */

/* Chunk builders work in these scratch buffers (largest case: a
 * 64 KiB stored file, stream 64 KiB + table). */
/* 256 KiB: the concurrent group's 1 MiB xpress4k stream needs
 * ~198 KiB (256 chunks x 768 bytes + 1 KiB table). */
static u8 wof_stream_buf[256 * 1024];
static u8 wof_plain_buf[128 * 1024];

/*
 * build_xpress_run - one XPRESS chunk decoding a run of one literal.
 * The 256-byte header is the round-43 2-symbol table; the bitstream
 * is ceil(out_len/8) bytes of all-0 ('A') or all-1 ('B') bits.
 */
static int build_xpress_run(int sym, u32 out_len, u8 *out, size_t cap,
			    size_t *out_len_out)
{
	size_t need = sizeof(xpress_hdr) + (out_len + 7) / 8;

	if (cap < need)
		return -ENOMEM;
	memcpy(out, xpress_hdr, sizeof(xpress_hdr));
	memset(out + sizeof(xpress_hdr), sym == 'B' ? 0xff : 0,
	       (out_len + 7) / 8);
	*out_len_out = need;
	return 0;
}

/* A bit-writer emitting 16-bit little-endian units, MSB-first,
 * the order LZX reads them (decompress_common.h). */
struct bitwriter {
	u8 *buf;
	size_t cap, len;
	u32 acc;
	int nbits;
	bool failed;
};

static int bw_put(struct bitwriter *w, u32 val, int n)
{
	int i;

	if (w->failed)
		return -ENOMEM;
	for (i = n - 1; i >= 0; i--) {
		w->acc = (w->acc << 1) | ((val >> i) & 1u);
		if (++w->nbits == 16) {
			if (w->len + 2 > w->cap) {
				w->failed = true;
				return -ENOMEM;
			}
			w->buf[w->len++] = (u8)w->acc;
			w->buf[w->len++] = (u8)(w->acc >> 8);
			w->acc = 0;
			w->nbits = 0;
		}
	}
	return 0;
}

static int bw_flush(struct bitwriter *w)
{
	if (w->failed)
		return -ENOMEM;
	if (w->nbits) {
		while (w->nbits < 16) {
			w->acc <<= 1;
			w->nbits++;
		}
		if (w->len + 2 > w->cap)
			return -ENOMEM;
		w->buf[w->len++] = (u8)w->acc;
		w->buf[w->len++] = (u8)(w->acc >> 8);
		w->acc = 0;
		w->nbits = 0;
	}
	return 0;
}

/* Precode lengths (20 symbols): presyms 0, 1 and 16 have lengths 1, 2, 2;
 * canonical Huffman gives them the codes "0", "10" and "11". */
static const u8 lzx_precode_lens[20] = {
	1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0,
};

#define BW_PUT(w, v, n) do { if (bw_put((w), (v), (n))) return -ENOMEM; } while (0)

/*
 * build_lzx_verbatim_run - one LZX verbatim block decoding a run of
 * one literal (lit_sym 'A'/'B', i.e. 65/66). The maincode has only
 * two symbols of length 1 (lit_sym and 256, codes 0/1); every other
 * symbol has length 0. That is a COMPLETE Huffman code, which
 * make_huffman_decode_table() requires (an incomplete code returns
 * -1); the length code is empty (no matches, so lencode is never
 * consulted). The presym delta is SUBTRACTED from the old length
 * (lzx_read_codeword_lens: len = old - presym, mod 17), so a length
 * stays 0 with presym 0, and lit_sym / 256 reach length 1 from 0
 * with presym 16. The data is out_len 1-bit codes.
 * lzx_decompress() memsets the code lengths to 0 at entry, so the
 * delta-coded presyms start from 0.
 */
static int build_lzx_verbatim_run(int lit_sym, u32 out_len, u8 *out,
				  size_t cap, size_t *out_len_out)
{
	struct bitwriter w = { .buf = out, .cap = cap, .len = 0,
			       .acc = 0, .nbits = 0, .failed = false };
	int i;

	BW_PUT(&w, 1, 3);		/* verbatim block */
	BW_PUT(&w, 0, 1);		/* explicit size follows */
	BW_PUT(&w, out_len, 16);
	/* Maincode first half (symbols 0..255). */
	for (i = 0; i < 20; i++)
		BW_PUT(&w, lzx_precode_lens[i], 4);
	for (i = 0; i < lit_sym; i++)
		BW_PUT(&w, 0, 1);	/* presym 0: length stays 0 */
	BW_PUT(&w, 0b11, 2);		/* presym 16: length 0 -> 1 */
	for (i = lit_sym + 1; i < 256; i++)
		BW_PUT(&w, 0, 1);	/* presym 0: length stays 0 */
	/* Maincode second half (symbols 256..495): symbol 256 only.
	 * The maincode has 496 symbols (256 literals + 30 offset slots x
	 * 8 length headers), so the second half is 240 symbols, not 256.
	 */
	for (i = 0; i < 20; i++)
		BW_PUT(&w, lzx_precode_lens[i], 4);
	BW_PUT(&w, 0b11, 2);		/* presym 16: length 0 -> 1 */
	for (i = 257; i < 496; i++)
		BW_PUT(&w, 0, 1);	/* presym 0: length stays 0 */
	/* Length code: all zero (no matches used). */
	for (i = 0; i < 20; i++)
		BW_PUT(&w, lzx_precode_lens[i], 4);
	for (i = 0; i < 249; i++)
		BW_PUT(&w, 0, 1);	/* presym 0: delta +0 */
	/* Data: out_len literals, 1 bit each. */
	for (i = 0; i < (int)out_len; i++)
		BW_PUT(&w, 0, 1);
	if (bw_flush(&w))
		return -ENOMEM;
	*out_len_out = w.len;
	return 0;
}

enum wof_chunk_kind { WOF_STORED, WOF_XPRESS, WOF_LZX };

/*
 * wof_build_stream - build a WofCompressedData stream for a file of
 * @logical bytes with @unit-byte compression units: the chunk table
 * followed by the chunk payloads. @plain receives the logical
 * plaintext (what a correct read must return). Chunk i is a run of
 * @fill0 (even i) or @fill1 (odd i) for the real codecs, or a byte
 * pattern for stored chunks. The builders carry a 2-symbol table,
 * so both fills must be 'A' or 'B'. Returns 0 or -ENOMEM (buffer
 * too small).
 */
static int wof_build_stream(u32 logical, u32 unit, enum wof_chunk_kind kind,
			    int fill0, int fill1, u8 *stream, size_t stream_cap,
			    size_t *stream_len, u8 *plain, size_t plain_cap)
{
	u32 nchunks = (logical + unit - 1) / unit;
	u32 table_size = (nchunks - 1) * 4;
	size_t off = table_size;
	u32 i;

	if (plain_cap < logical || stream_cap < table_size)
		return -ENOMEM;
	for (i = 0; i < nchunks; i++) {
		u32 clen = logical - i * unit;
		size_t chunk_start = off - table_size;
		size_t pay_len = 0;
		int fill = (i & 1) ? fill1 : fill0;

		if (clen > unit)
			clen = unit;
		/* Fill the plaintext for this chunk. */
		if (kind == WOF_STORED) {
			u32 j;
			for (j = 0; j < clen; j++)
				plain[i * unit + j] =
					(u8)((i * unit + j) * 31 + 7);
		} else {
			memset(plain + i * unit, fill, clen);
		}
		switch (kind) {
		case WOF_STORED:
			if (off + clen > stream_cap)
				return -ENOMEM;
			memcpy(stream + off, plain + i * unit, clen);
			pay_len = clen;
			break;
		case WOF_XPRESS:
			if (build_xpress_run(fill, clen, stream + off,
					     stream_cap - off, &pay_len))
				return -ENOMEM;
			break;
		case WOF_LZX:
			if (build_lzx_verbatim_run(fill, clen, stream + off,
						   stream_cap - off, &pay_len))
				return -ENOMEM;
			break;
		default:
			return -EINVAL;
		}
		/* The table entry for this chunk (all but the last) is
		 * the end offset of its payload. */
		if (i + 1 < nchunks) {
			u32 end = (u32)chunk_start + (u32)pay_len;

			stream[i * 4] = end & 0xff;
			stream[i * 4 + 1] = (end >> 8) & 0xff;
			stream[i * 4 + 2] = (end >> 16) & 0xff;
			stream[i * 4 + 3] = (end >> 24) & 0xff;
		}
		off += pay_len;
	}
	*stream_len = off;
	return 0;
}

static void test_wof_decompress(void)
{
	static const struct {
		const char *name, *fmt;
		u32 logical, unit;
		enum wof_chunk_kind kind;
	} good[] = {
		/* T1 stored: one chunk per format. */
		{ "wofx4s.bin", "xpress4k", 4096, 4096, WOF_STORED },
		{ "wofx8s.bin", "xpress8k", 8192, 8192, WOF_STORED },
		{ "wofx16s.bin", "xpress16k", 16384, 16384, WOF_STORED },
		{ "woflzxs.bin", "lzx", 32768, 32768, WOF_STORED },
		/* T1 stored: multi-chunk (2/2/2/2 chunks). */
		{ "wofx4m.bin", "xpress4k", 12288, 4096, WOF_STORED },
		{ "wofx8m.bin", "xpress8k", 16384, 8192, WOF_STORED },
		{ "wofx16m.bin", "xpress16k", 32768, 16384, WOF_STORED },
		{ "woflzxm.bin", "lzx", 65536, 32768, WOF_STORED },
		/* T1 stored: short tail chunk (10000 = 2*4096 + 1808). */
		{ "wofx4t.bin", "xpress4k", 10000, 4096, WOF_STORED },
		/* T2 real codecs: one chunk per format. */
		{ "wofx4r.bin", "xpress4k", 4096, 4096, WOF_XPRESS },
		{ "wofx8r.bin", "xpress8k", 8192, 8192, WOF_XPRESS },
		{ "wofx16r.bin", "xpress16k", 16384, 16384, WOF_XPRESS },
		{ "woflzxr.bin", "lzx", 4096, 32768, WOF_LZX },
		/* T2 real codecs: multi-chunk (3 XPRESS chunks, 2 LZX). */
		{ "wofx4mr.bin", "xpress4k", 12288, 4096, WOF_XPRESS },
		{ "woflzxmr.bin", "lzx", 65536, 32768, WOF_LZX },
	};
	/* T3 corrupt chunk tables: each file's read must fail -EINVAL
	 * with the volume still mounted. The stream is built by hand:
	 * @table holds the raw table entries, @lens the payload
	 * lengths (filler bytes); @raw_len != 0 means the stream is
	 * exactly @raw_len filler bytes (bad-table: the stream is
	 * shorter than the table it claims). */
	static const struct {
		const char *name;
		u32 logical, unit;
		u32 table[2];
		u32 ntable;
		u32 lens[3];
		u32 nchunks;
		size_t raw_len;
	} bad[] = {
		/* Backwards offsets: chunk 1 ends before it starts. */
		{ "wofbadback.bin", 12288, 4096, { 4096, 100 }, 2,
		  { 4096, 4096, 4096 }, 3, 0 },
		/* Offset past the end of the chunk data. */
		{ "wofbadpast.bin", 8192, 4096, { 8292 }, 1,
		  { 4096, 4096 }, 2, 0 },
		/* Chunk bigger than its decompressed size. */
		{ "wofbadbig.bin", 8192, 4096, { 5000 }, 1,
		  { 5000, 4096 }, 2, 0 },
		/* Zero-size chunk (two equal consecutive offsets). */
		{ "wofbadzero.bin", 12288, 4096, { 4096, 4096 }, 2,
		  { 4096, 0, 4096 }, 3, 0 },
		/* Table bigger than the stream (4-byte stream, 3 chunks). */
		{ "wofbadtable.bin", 12288, 4096, { 0, 0 }, 0,
		  { 0, 0, 0 }, 0, 4 },
		/* Single chunk bigger than the file. */
		{ "wofbadsingle.bin", 4096, 4096, { 0 }, 0,
		  { 8192 }, 1, 0 },
	};
	const size_t ngood = ARRAY_SIZE(good), nbad = ARRAY_SIZE(bad);
	const char *py = getenv("NTFS_PATCH_WOF");
	ntfs_inode_t *root = NULL, *f = NULL;
	u64 mftno[21] = { 0 };
	u8 *buf;
	char cmd[PATH_MAX * 2 + 256];
	size_t i;
	int rc;

	printf("test_wof_decompress\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_wof_decompress: NTFS_PATCH_WOF not set\n");
		return;
	}
	if (make_image("wofd", 16) != 0)
		return;
	buf = malloc(128 * 1024);
	CHECK(buf != NULL);
	if (!buf) { unlink(scratch); return; }

	/* Validate the real-codec builders by decoding through the
	 * ops tables directly, before any fixture is built. */
	{
		const struct ntfs_codec_ops *ops = &ntfs_xpress4k_codec_ops;
		void *scratch;
		size_t len = 0;
		int rc2;

		CHECK_EQ(build_xpress_run('A', 4096, wof_stream_buf,
					  sizeof(wof_stream_buf), &len),
			 0, "xpress builder");
		scratch = malloc(ops->scratch_size(4096));
		CHECK_MSG(scratch != NULL, "xpress scratch alloc");
		if (scratch) {
			memset(scratch, 0, ops->scratch_size(4096));
			memset(buf, 0, 4096);
			rc2 = ops->decompress_chunk(scratch, wof_stream_buf,
						    len, buf, 4096, 4096);
			CHECK_EQ(rc2, 0, "xpress builder decode");
			memset(wof_plain_buf, 'A', 4096);
			CHECK_MSG(!memcmp(buf, wof_plain_buf, 4096),
				  "xpress builder output");
			free(scratch);
		}
	}
	{
		const struct ntfs_codec_ops *ops = &ntfs_lzx32k_codec_ops;
		void *scratch;
		size_t len = 0;
		int rc2;

		CHECK_EQ(build_lzx_verbatim_run('B', 32768, wof_stream_buf,
						sizeof(wof_stream_buf), &len),
			 0, "lzx builder");
		scratch = malloc(ops->scratch_size(32768));
		CHECK_MSG(scratch != NULL, "lzx scratch alloc");
		if (scratch) {
			memset(scratch, 0, ops->scratch_size(32768));
			memset(buf, 0, 32768);
			rc2 = ops->decompress_chunk(scratch, wof_stream_buf,
						    len, buf, 32768, 32768);
			CHECK_EQ(rc2, 0, "lzx builder decode");
			memset(wof_plain_buf, 'B', 32768);
			CHECK_MSG(!memcmp(buf, wof_plain_buf, 32768),
				  "lzx builder output");
			free(scratch);
		}
	}

	/* Phase 1: build all fixtures mounted. The driver writes each
	 * stream's bytes into the file's unnamed $DATA (a normal write
	 * through the public API, which allocates the clusters); the
	 * patcher re-homes those clusters into the named
	 * WofCompressedData stream in phase 2. Each file is truncated
	 * to the stream length first, so the unnamed $DATA's data_size
	 * is the stream length the patcher reads back. */
	if (mount_scratch()) { failures++; checks++; free(buf); unlink(scratch); return; }
	CHECK_EQ(ntfs_volume_root(g_vol, &root), 0, "root");
	if (!root) { umount_scratch(); free(buf); unlink(scratch); return; }
	for (i = 0; i < ngood; i++) {
		size_t slen = 0;

		CHECK_EQ(wof_build_stream(good[i].logical, good[i].unit,
					  good[i].kind, 'A', 'B', wof_stream_buf,
					  sizeof(wof_stream_buf), &slen,
					  wof_plain_buf, sizeof(wof_plain_buf)),
			 0, "build good stream");
		CHECK_EQ(ntfs_create(root, good[i].name, 0100644, &f), 0, "create");
		if (!f)
			continue;
		CHECK_EQ(set_data_flags(f, FATTR_SPARSE), 0, "make sparse");
		CHECK_EQ(ntfs_truncate(f, slen), 0, "extend with a hole");
		CHECK_EQ(ntfs_write(f, wof_stream_buf, slen, 0), (ssize_t)slen,
			 "write stream");
		mftno[i] = ntfs_inode_number(f);
		ntfs_inode_put(f); f = NULL;
	}
	for (i = 0; i < nbad; i++) {
		size_t slen = 0, off;
		u32 j;

		if (bad[i].raw_len) {
			memset(wof_stream_buf, 0xaa, bad[i].raw_len);
			slen = bad[i].raw_len;
		} else {
			for (j = 0; j < bad[i].ntable; j++) {
				wof_stream_buf[j * 4] = bad[i].table[j] & 0xff;
				wof_stream_buf[j * 4 + 1] =
					(bad[i].table[j] >> 8) & 0xff;
				wof_stream_buf[j * 4 + 2] =
					(bad[i].table[j] >> 16) & 0xff;
				wof_stream_buf[j * 4 + 3] =
					(bad[i].table[j] >> 24) & 0xff;
			}
			off = bad[i].ntable * 4;
			for (j = 0; j < bad[i].nchunks; j++) {
				memset(wof_stream_buf + off, 0xaa,
				       bad[i].lens[j]);
				off += bad[i].lens[j];
			}
			slen = off;
		}
		CHECK_EQ(ntfs_create(root, bad[i].name, 0100644, &f), 0, "create");
		if (!f)
			continue;
		CHECK_EQ(set_data_flags(f, FATTR_SPARSE), 0, "make sparse");
		CHECK_EQ(ntfs_truncate(f, slen), 0, "extend with a hole");
		CHECK_EQ(ntfs_write(f, wof_stream_buf, slen, 0), (ssize_t)slen,
			 "write stream");
		mftno[ngood + i] = ntfs_inode_number(f);
		ntfs_inode_put(f); f = NULL;
	}
	/* Plain control: a normal file, written through the driver. */
	CHECK_EQ(ntfs_create(root, "plain.bin", 0100644, &f), 0, "create plain");
	if (f) {
		for (i = 0; i < 4096; i++)
			wof_plain_buf[i] = (u8)(i * 7 + 3);
		CHECK_EQ(ntfs_write(f, wof_plain_buf, 4096, 0), 4096, "seed plain");
		ntfs_inode_put(f); f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(g_vol), 0, "volume sync");
	ntfs_inode_put(root);
	umount_scratch();

	/* Phase 2: patch the reparse points (and the streams) on.
	 * The extra argument is the file's logical size: the patcher
	 * moves the stream bytes out of the unnamed $DATA and restores
	 * it as a sparse hole of that size. */
	for (i = 0; i < ngood; i++) {
		if (!mftno[i]) {
			CHECK_MSG(0, "no MFT number for %s (create failed?)",
				  good[i].name);
			continue;
		}
		snprintf(cmd, sizeof(cmd), "python3 %s %s %llu %s %s %llu >/dev/null 2>&1",
			 py, scratch, (unsigned long long)mftno[i],
			 good[i].fmt, "file", (unsigned long long)good[i].logical);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_wof.py failed for %s (rc %d)", good[i].name, rc);
	}
	for (i = 0; i < nbad; i++) {
		if (!mftno[ngood + i]) {
			CHECK_MSG(0, "no MFT number for %s (create failed?)",
				  bad[i].name);
			continue;
		}
		snprintf(cmd, sizeof(cmd), "python3 %s %s %llu %s %s %llu >/dev/null 2>&1",
			 py, scratch, (unsigned long long)mftno[ngood + i],
			 "xpress4k", "file", (unsigned long long)bad[i].logical);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_wof.py failed for %s (rc %d)", bad[i].name, rc);
	}
	fsck("wof decompress patch");

	/* Phase 3: remount and verify reads. */
	if (mount_scratch()) {
		fprintf(stderr, "FAIL test_wof_decompress: remount failed\n");
		failures++; checks++; free(buf); unlink(scratch); return;
	}
	for (i = 0; i < ngood; i++) {
		size_t slen = 0;
		ssize_t n;
		u32 nchunks = (good[i].logical + good[i].unit - 1) /
			      good[i].unit;

		CHECK_EQ(wof_build_stream(good[i].logical, good[i].unit,
					  good[i].kind, 'A', 'B', wof_stream_buf,
					  sizeof(wof_stream_buf), &slen,
					  wof_plain_buf, sizeof(wof_plain_buf)),
			 0, "rebuild plain");
		f = open_root_file(good[i].name);
		CHECK_MSG(f != NULL, "lookup(%s)", good[i].name);
		if (!f)
			continue;
		n = ntfs_read(f, buf, good[i].logical, 0);
		CHECK_EQ(n, (ssize_t)good[i].logical, "read whole");
		CHECK_MSG(memcmp(buf, wof_plain_buf, good[i].logical) == 0,
			  "read matches plaintext");
		/* A read spanning a chunk boundary (or mid-chunk for
		 * single-chunk files) must match the same slice. */
		{
			u64 off = nchunks > 1 ? good[i].unit - 100 : 100;
			u32 len = nchunks > 1 ? 200 : 100;

			n = ntfs_read(f, buf, len, off);
			CHECK_EQ(n, (ssize_t)len, "read span");
			CHECK_MSG(memcmp(buf, wof_plain_buf + off, len) == 0,
				  "span matches plaintext");
		}
		/* The file stays read-only now that it decompresses. */
		if (i == 0) {
			n = ntfs_write(f, buf, 4, 0);
			CHECK_EQ(n, (ssize_t)-EOPNOTSUPP, "write refused");
		}
		ntfs_inode_put(f); f = NULL;
	}
	for (i = 0; i < nbad; i++) {
		ssize_t n;

		f = open_root_file(bad[i].name);
		CHECK_MSG(f != NULL, "lookup(%s)", bad[i].name);
		if (!f)
			continue;
		n = ntfs_read(f, buf, bad[i].logical, 0);
		CHECK_EQ(n, (ssize_t)-EINVAL, "corrupt table read");
		ntfs_inode_put(f); f = NULL;
	}
	/* The volume is still mounted and healthy after the -EINVALs. */
	f = open_root_file("plain.bin");
	CHECK_MSG(f != NULL, "lookup(plain.bin)");
	if (f) {
		CHECK_EQ(ntfs_read(f, buf, 4096, 0), 4096, "plain file reads");
		for (i = 0; i < 4096; i++)
			CHECK_EQ(buf[i], (u8)(i * 7 + 3), "plain bytes");
		ntfs_inode_put(f); f = NULL;
	}
	umount_scratch();
	fsck("wof decompress");
	free(buf);
	unlink(scratch);
}

/*
 * test_wof_resident (T6, round 48): the same decompression through a
 * RESIDENT WofCompressedData stream (upstream a7b842f182d1). The
 * stream bytes never touch a cluster: phase 1 only creates the file,
 * makes it sparse and truncates it to the logical size (a hole), and
 * writes the stream bytes to a side file the patcher inserts as the
 * resident attribute value. Without the port every read here returns
 * -EOPNOTSUPP (the caller refused resident streams outright), so
 * these cases discriminate the port: stored, real XPRESS and real
 * LZX single-chunk files must read back exactly, and a resident
 * stream whose single chunk is bigger than the file must fail
 * -EINVAL (the new decomp_size bound, checked inside
 * parse_wof_chunk_table), not -EOPNOTSUPP.
 *
 * No multi-chunk resident case: the smallest 2-chunk XPRESS stream
 * is ~1029 bytes (4 table + 768 chunk0 + 257 tail) and cannot fit
 * the free space of a 1024-byte MFT record, so the resident
 * chunk-table read path is unreachable in this environment. It is
 * covered by inspection: the resident branch of
 * parse_wof_chunk_table shares the ntfs_attr_lookup idiom (under
 * mrec_lock) with ntfs_read_folio_resident in core/vfs/aops.c, and
 * the single-chunk resident reads below already exercise the
 * resident branch of ntfs_read_wof_chunk.
 */
static void test_wof_resident(void)
{
	static const struct {
		const char *name, *fmt;
		u32 logical, unit;
		enum wof_chunk_kind kind;
	} good[] = {
		/* T6 resident: one chunk per codec, stored then real.
		 * The real codecs need a 512-byte file: the XPRESS
		 * chunk carries a 256-byte Huffman table and the LZX
		 * verbatim block a ~126-byte header, so for a 100-byte
		 * file the chunk is bigger than the file and the new
		 * decomp_size bound (correctly) rejects it -- a 512-byte
		 * file has room for the table/header under the bound. */
		{ "wofrx4.bin", "xpress4k", 100, 4096, WOF_STORED },
		{ "wofrx4r.bin", "xpress4k", 512, 4096, WOF_XPRESS },
		{ "wofrlzxr.bin", "lzx", 512, 32768, WOF_LZX },
	};
	/* T6 resident corrupt: single chunk (200 stored bytes) bigger
	 * than the file (100) -- read must fail -EINVAL. */
	static const struct {
		const char *name, *fmt;
		u32 logical, unit, stream_len;
	} bad = { "wofrbad.bin", "xpress4k", 100, 4096, 200 };
	const size_t ngood = ARRAY_SIZE(good);
	const char *py = getenv("NTFS_PATCH_WOF");
	ntfs_inode_t *root = NULL, *f = NULL;
	u64 mftno[4] = { 0 };
	char sfile[4][PATH_MAX];
	u8 *buf;
	char cmd[PATH_MAX * 2 + 256];
	size_t i;
	int rc;

	printf("test_wof_resident\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_wof_resident: NTFS_PATCH_WOF not set\n");
		return;
	}
	if (make_image("wofr", 16) != 0)
		return;
	buf = malloc(128 * 1024);
	CHECK(buf != NULL);
	if (!buf) { unlink(scratch); return; }

	/* Phase 1: create the files mounted. The driver only creates
	 * each file, makes it sparse and truncates it to the logical
	 * size (a hole); the stream bytes go to a side file, never
	 * into the unnamed $DATA, so no cluster is allocated for
	 * them and the patcher can insert them as a resident value. */
	if (mount_scratch()) { failures++; checks++; free(buf); unlink(scratch); return; }
	CHECK_EQ(ntfs_volume_root(g_vol, &root), 0, "root");
	if (!root) { umount_scratch(); free(buf); unlink(scratch); return; }
	for (i = 0; i < ngood; i++) {
		size_t slen = 0;
		FILE *sf;

		CHECK_EQ(wof_build_stream(good[i].logical, good[i].unit,
					  good[i].kind, 'A', 'B', wof_stream_buf,
					  sizeof(wof_stream_buf), &slen,
					  wof_plain_buf, sizeof(wof_plain_buf)),
			 0, "build resident stream");
		CHECK_EQ(ntfs_create(root, good[i].name, 0100644, &f), 0, "create");
		if (!f)
			continue;
		CHECK_EQ(set_data_flags(f, FATTR_SPARSE), 0, "make sparse");
		CHECK_EQ(ntfs_truncate(f, good[i].logical), 0, "extend with a hole");
		mftno[i] = ntfs_inode_number(f);
		ntfs_inode_put(f); f = NULL;
		snprintf(sfile[i], sizeof(sfile[i]), "%s.stream%zu", scratch, i);
		sf = fopen(sfile[i], "wb");
		CHECK_MSG(sf != NULL, "open stream file %s", sfile[i]);
		if (sf) {
			CHECK_EQ(fwrite(wof_stream_buf, 1, slen, sf),
				 slen, "write stream file");
			fclose(sf);
		}
	}
	{
		FILE *sf;

		memset(wof_stream_buf, 'A', bad.stream_len);
		CHECK_EQ(ntfs_create(root, bad.name, 0100644, &f), 0, "create bad");
		if (f) {
			CHECK_EQ(set_data_flags(f, FATTR_SPARSE), 0, "make sparse");
			CHECK_EQ(ntfs_truncate(f, bad.logical), 0, "extend with a hole");
			mftno[ngood] = ntfs_inode_number(f);
			ntfs_inode_put(f); f = NULL;
		}
		snprintf(sfile[ngood], sizeof(sfile[ngood]), "%s.stream%zu",
			 scratch, ngood);
		sf = fopen(sfile[ngood], "wb");
		CHECK_MSG(sf != NULL, "open stream file %s", sfile[ngood]);
		if (sf) {
			CHECK_EQ(fwrite(wof_stream_buf, 1, bad.stream_len, sf),
				 bad.stream_len, "write stream file");
			fclose(sf);
		}
	}
	/* Plain control: a normal file, written through the driver. */
	CHECK_EQ(ntfs_create(root, "plain.bin", 0100644, &f), 0, "create plain");
	if (f) {
		for (i = 0; i < 4096; i++)
			wof_plain_buf[i] = (u8)(i * 7 + 3);
		CHECK_EQ(ntfs_write(f, wof_plain_buf, 4096, 0), 4096, "seed plain");
		ntfs_inode_put(f); f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(g_vol), 0, "volume sync");
	ntfs_inode_put(root);
	umount_scratch();

	/* Phase 2: patch the reparse points and the resident streams
	 * on. The patcher reads the stream bytes from the side file. */
	for (i = 0; i < ngood; i++) {
		if (!mftno[i]) {
			CHECK_MSG(0, "no MFT number for %s (create failed?)",
				  good[i].name);
			continue;
		}
		snprintf(cmd, sizeof(cmd),
			 "python3 %s %s %llu %s resident %llu %s >/dev/null 2>&1",
			 py, scratch, (unsigned long long)mftno[i],
			 good[i].fmt, (unsigned long long)good[i].logical,
			 sfile[i]);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_wof.py failed for %s (rc %d)", good[i].name, rc);
		unlink(sfile[i]);
	}
	if (!mftno[ngood]) {
		CHECK_MSG(0, "no MFT number for %s (create failed?)", bad.name);
	} else {
		snprintf(cmd, sizeof(cmd),
			 "python3 %s %s %llu %s resident %llu %s >/dev/null 2>&1",
			 py, scratch, (unsigned long long)mftno[ngood],
			 bad.fmt, (unsigned long long)bad.logical,
			 sfile[ngood]);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_wof.py failed for %s (rc %d)", bad.name, rc);
		unlink(sfile[ngood]);
	}
	fsck("wof resident patch");

	/* Phase 3: remount and verify reads. */
	if (mount_scratch()) {
		fprintf(stderr, "FAIL test_wof_resident: remount failed\n");
		failures++; checks++; free(buf); unlink(scratch); return;
	}
	for (i = 0; i < ngood; i++) {
		size_t slen = 0;
		ssize_t n;

		CHECK_EQ(wof_build_stream(good[i].logical, good[i].unit,
					  good[i].kind, 'A', 'B', wof_stream_buf,
					  sizeof(wof_stream_buf), &slen,
					  wof_plain_buf, sizeof(wof_plain_buf)),
			 0, "rebuild plain");
		f = open_root_file(good[i].name);
		CHECK_MSG(f != NULL, "lookup(%s)", good[i].name);
		if (!f)
			continue;
		n = ntfs_read(f, buf, good[i].logical, 0);
		CHECK_EQ(n, (ssize_t)good[i].logical, "read whole");
		CHECK_MSG(memcmp(buf, wof_plain_buf, good[i].logical) == 0,
			  "read matches plaintext");
		/* A mid-chunk partial read must match the same slice. */
		n = ntfs_read(f, buf, 60, 40);
		CHECK_EQ(n, 60, "read span");
		CHECK_MSG(memcmp(buf, wof_plain_buf + 40, 60) == 0,
			  "span matches plaintext");
		/* The file stays read-only now that it decompresses. */
		if (i == 0) {
			n = ntfs_write(f, buf, 4, 0);
			CHECK_EQ(n, (ssize_t)-EOPNOTSUPP, "write refused");
		}
		ntfs_inode_put(f); f = NULL;
	}
	f = open_root_file(bad.name);
	CHECK_MSG(f != NULL, "lookup(%s)", bad.name);
	if (f) {
		ssize_t n = ntfs_read(f, buf, bad.logical, 0);

		CHECK_EQ(n, (ssize_t)-EINVAL, "oversized chunk read");
		ntfs_inode_put(f); f = NULL;
	}
	/* The volume is still mounted and healthy after the -EINVAL. */
	f = open_root_file("plain.bin");
	CHECK_MSG(f != NULL, "lookup(plain.bin)");
	if (f) {
		CHECK_EQ(ntfs_read(f, buf, 4096, 0), 4096, "plain file reads");
		for (i = 0; i < 4096; i++)
			CHECK_EQ(buf[i], (u8)(i * 7 + 3), "plain bytes");
		ntfs_inode_put(f); f = NULL;
	}
	umount_scratch();
	fsck("wof resident");
	free(buf);
	unlink(scratch);
}

/*
 * test_wof_concurrent (T9, round 49): the lock rework (upstream
 * 41a52ba4a5fe). Two threads read two different XPRESS4K files on
 * the same volume at the same time, so both contend on the one
 * xpress4k workspace. Before the rework the workspace lock was held
 * across the whole chunk loop, so the reads serialized on the disk
 * waits; after it the chunk reads run outside the lock (per-call
 * input buffer) and only decompression takes the lock.
 *
 * This is a structural test, not a timing one (design §7 T9: do not
 * ship a flaky timing test): it pins the invariant the rework
 * establishes, that two readers' chunk reads cannot alias each
 * other's input buffer. The two files carry constant, different
 * plaintext (all 'A' runs vs all 'B' runs), so a shared buffer
 * would decode the wrong bytes and the memcmp fails on every hit.
 * It passes on the pre-rework code too (serialized, but correct) --
 * the discrimination is the hybrid negative control: lock-per-chunk
 * with the shared ws->input restored fails it with data mismatches
 * (see the commit message). The CHECKs inside the threads are
 * per-thread counters, not the shared CHECK macro -- the globals
 * are not thread-safe.
 *
 * Page-cache trap (found by the first version of this test): a
 * whole-file read populates the folios, so a second read of the
 * same file never reaches wof.c and cannot race. The threaded
 * rounds therefore run on a fresh mount each time, and each thread
 * reads its file exactly once per round.
 */
struct wof_reader_arg {
	ntfs_inode_t *f;
	u8 *buf;
	const u8 *plain;
	u32 len;
	int iters;
	int failures;
};

static void *wof_reader_thread(void *arg)
{
	struct wof_reader_arg *a = arg;
	int i;

	for (i = 0; i < a->iters; i++) {
		ssize_t n = ntfs_read(a->f, a->buf, a->len, 0);

		if (n != (ssize_t)a->len) {
			a->failures++;
			continue;
		}
		if (memcmp(a->buf, a->plain, a->len) != 0)
			a->failures++;
	}
	return NULL;
}

static void test_wof_concurrent(void)
{
	static const struct {
		const char *name;
		int fill0, fill1;
	} files[] = {
		{ "wofconcA.bin", 'A', 'A' },
		{ "wofconcB.bin", 'B', 'B' },
	};
	const u32 logical = 1024 * 1024, unit = 4096;
	const int iters = 1, rounds = 3;
	const char *py = getenv("NTFS_PATCH_WOF");
	ntfs_inode_t *root = NULL, *f[2] = { NULL, NULL };
	u64 mftno[2] = { 0 };
	u8 *plain[2] = { NULL, NULL };
	u8 *rbuf[2] = { NULL, NULL };
	struct wof_reader_arg args[2];
	pthread_t th[2] = { 0, 0 };
	char cmd[PATH_MAX * 2 + 256];
	size_t i;
	int rc;

	printf("test_wof_concurrent\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_wof_concurrent: NTFS_PATCH_WOF not set\n");
		return;
	}
	if (make_image("wofc", 16) != 0)
		return;
	plain[0] = malloc(logical);
	plain[1] = malloc(logical);
	rbuf[0] = malloc(logical);
	rbuf[1] = malloc(logical);
	CHECK(plain[0] && plain[1] && rbuf[0] && rbuf[1]);
	if (!plain[0] || !plain[1] || !rbuf[0] || !rbuf[1])
		goto out_free;

	/* Phase 1: build both fixtures mounted. */
	if (mount_scratch()) { failures++; checks++; goto out_free; }
	CHECK_EQ(ntfs_volume_root(g_vol, &root), 0, "root");
	if (!root) { umount_scratch(); goto out_free; }
	for (i = 0; i < 2; i++) {
		size_t slen = 0;

		CHECK_EQ(wof_build_stream(logical, unit, WOF_XPRESS,
					  files[i].fill0, files[i].fill1,
					  wof_stream_buf,
					  sizeof(wof_stream_buf), &slen,
					  plain[i], logical),
			 0, "build concurrent stream");
		CHECK_EQ(ntfs_create(root, files[i].name, 0100644, &f[i]),
			 0, "create");
		if (!f[i])
			continue;
		CHECK_EQ(set_data_flags(f[i], FATTR_SPARSE), 0, "make sparse");
		CHECK_EQ(ntfs_truncate(f[i], slen), 0, "extend with a hole");
		CHECK_EQ(ntfs_write(f[i], wof_stream_buf, slen, 0),
			 (ssize_t)slen, "write stream");
		mftno[i] = ntfs_inode_number(f[i]);
		ntfs_inode_put(f[i]); f[i] = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(g_vol), 0, "volume sync");
	ntfs_inode_put(root);
	umount_scratch();

	/* Phase 2: patch both reparse points on. */
	for (i = 0; i < 2; i++) {
		if (!mftno[i]) {
			CHECK_MSG(0, "no MFT number for %s (create failed?)",
				  files[i].name);
			continue;
		}
		snprintf(cmd, sizeof(cmd), "python3 %s %s %llu %s %s %llu >/dev/null 2>&1",
			 py, scratch, (unsigned long long)mftno[i],
			 "xpress4k", "file", (unsigned long long)logical);
		rc = system(cmd);
		CHECK_MSG(rc == 0, "patch_wof.py failed for %s (rc %d)",
			  files[i].name, rc);
	}
	fsck("wof concurrent patch");

	/* Phase 3: remount, sanity-read single-threaded (this also
	 * proves the fixture is good before any threading), then drop
	 * the cache with an unmount so the threaded rounds really
	 * decompress. */
	if (mount_scratch()) {
		fprintf(stderr, "FAIL test_wof_concurrent: remount failed\n");
		failures++; checks++; goto out_free;
	}
	CHECK_MSG(memcmp(plain[0], plain[1], logical) != 0,
		  "concurrent fixtures differ");
	for (i = 0; i < 2; i++) {
		ssize_t n;

		f[i] = open_root_file(files[i].name);
		CHECK_MSG(f[i] != NULL, "lookup(%s)", files[i].name);
		if (!f[i])
			continue;
		n = ntfs_read(f[i], rbuf[i], logical, 0);
		CHECK_EQ(n, (ssize_t)logical, "sanity read whole");
		CHECK_MSG(memcmp(rbuf[i], plain[i], logical) == 0,
			  "sanity read matches plaintext");
		ntfs_inode_put(f[i]); f[i] = NULL;
	}
	umount_scratch();

	/* Phase 4: threaded rounds, one fresh mount each (cold page
	 * cache, so every read decompresses). Each thread reads its
	 * own file once per round. */
	for (int round = 0; round < rounds; round++) {
		if (mount_scratch()) {
			fprintf(stderr, "FAIL test_wof_concurrent: round %d remount failed\n", round);
			failures++; checks++; goto out_free;
		}
		for (i = 0; i < 2; i++) {
			f[i] = open_root_file(files[i].name);
			CHECK_MSG(f[i] != NULL, "round %d lookup(%s)", round, files[i].name);
			th[i] = 0;
			if (!f[i])
				continue;
			args[i].f = f[i];
			args[i].buf = rbuf[i];
			args[i].plain = plain[i];
			args[i].len = logical;
			args[i].iters = iters;
			args[i].failures = 0;
			rc = pthread_create(&th[i], NULL, wof_reader_thread, &args[i]);
			CHECK_EQ(rc, 0, "pthread_create");
			if (rc)
				args[i].failures++;
		}
		for (i = 0; i < 2; i++) {
			if (th[i])
				pthread_join(th[i], NULL);
			CHECK_EQ(args[i].failures, 0, "concurrent reader mismatches");
		}
		for (i = 0; i < 2; i++) {
			if (f[i]) {
				ntfs_inode_put(f[i]);
				f[i] = NULL;
			}
		}
		umount_scratch();
	}
	fsck("wof concurrent");
out_free:
	free(plain[0]);
	free(plain[1]);
	free(rbuf[0]);
	free(rbuf[1]);
	unlink(scratch);
}

static void test_wof_detection(void)
{
	static const struct {
		const char *name, *fmt, *provider;
		int read_err; /* what ntfs_read returns for a stream-less file */
	} cases[] = {
		{ "wof4k.bin",  "xpress4k", "file", -ENOENT },
			/* the ordinary case: valid format, so wof.c
			 * runs and finds no WofCompressedData stream
			 * (this fixture predates the decompressor and
			 * never had one) -- upstream returns the iget
			 * error verbatim, so -ENOENT, still loud */
		{ "wofwim.bin", "xpress4k", "wim", -EOPNOTSUPP },
			/* WIM provider: no FILE decompressor, must
			 * still refuse, not misread */
		{ "wofunk.bin", "unknown",  "file", -EOPNOTSUPP },
			/* unknown format: the lenient parse leaves
			 * block_size_bits 0, so wof.c refuses before
			 * looking for the stream */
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
		 * it refuses before any folio is touched -- and with
		 * wof.c (round 47) the refusal is the decompressor's
		 * own error for this fixture (see cases[]: -ENOENT
		 * for a valid format with no stream, -EOPNOTSUPP
		 * for a format no decompressor knows). */
		CHECK_EQ(ntfs_read(f, buf, WOF_SIZE, 0), cases[i].read_err,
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
		{ test_wof_lib, "wof_lib" },
		{ test_wof_codec, "wof_codec" },
		{ test_wof_codec_ops, "wof_codec_ops" },
		{ test_wof_codec_ops_lznt1, "wof_codec_ops_lznt1" },
		{ test_wof_detection, "wof_detection" },
		{ test_wof_decompress, "wof_decompress" },
		{ test_wof_resident, "wof_resident" },
		{ test_wof_concurrent, "wof_concurrent" },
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
