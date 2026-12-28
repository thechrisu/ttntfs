// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 TechTag GmbH
/*
 * aops.c - page cache backend for the user-space port.
 *
 * PORT: replaces fs/ntfs/aops.c and the iomap callbacks in fs/ntfs/iomap.c.
 * The port's page cache (platform/pagecache) asks for whole PAGE_SIZE folios
 * through address_space_operations.read_folio / write_folio, both called
 * with the folio locked. Every ntfs inode has one of two tables:
 *
 *   ntfs_aops      resident attributes are copied from/to the mft record
 *                  (ntfs_read_iomap_begin_resident / write_iomap_end_resident
 *                  upstream); non-resident attributes go VCN -> LCN through
 *                  the run list to the device; compressed data is decoded by
 *                  compress.c; holes and the area beyond initialized_size
 *                  read as zero.
 *   ntfs_mft_aops  same reads; writes go through mft.c's ntfs_write_mft_block
 *                  which applies the MST fixups and skips records whose
 *                  inodes are dirty in memory (ntfs_mft_writepages upstream).
 *
 * This file also provides the direct device I/O helpers the read/write fast
 * path in api.c uses (docs/PORTING.md §3, rule 3) and the zero-range helper
 * that stands in for iomap_zero_range().
 *
 * Locking: a folio lock nests outside the inode's run list lock and outside
 * the mft folio locks taken by map_mft_record(). The write side must never
 * wait on an mrec_lock (see ntfs_write_folio_resident): paths hold
 * mrec_lock and then lock folios, so writeback trylocks and re-dirties.
 * So a folio is made dirty only when the run list under it is in
 * memory (ntfs_vfs_map_page(), finding 61).
 * The read side is different (round 78, docs/D16-RESIDENT-IOMAP-
 * READS-DESIGN.md §3b): ntfs_read_folio_resident() takes
 * base_ni->mrec_lock with a blocking mutex_lock, because no path holds
 * mrec_lock across a resident folio fill — the one mrec-under-lock folio
 * touch (__ntfs_inode_resident_attr_pwrite()) uses __filemap_get_folio(),
 * which never calls read_folio, and every other folio reader touches
 * non-resident folios. A blocking lock is also required rather than a
 * trylock: read_mapping_folio() drops the folio and returns the error,
 * and cached_read() has no retry, so trylock contention would surface
 * as spurious -EAGAIN read failures.
 */

#include <linux/writeback.h>
#include <linux/blkdev.h>
#include <linux/bio.h>

#include "attrib.h"
#include "mft.h"
#include "ntfs.h"
#include "debug.h"
#include "vfs.h"
#include "journal.h"	/* PORT: Phase 4 step 2 flush notification */

/* ---- run list mapping ------------------------------------------------- */

/*
 * ntfs_vfs_map_vcn - map @vcn to an lcn and the run length from there
 * @ni:		inode whose attribute to map
 * @vcn:	vcn to map
 * @max:	upper bound on *@count
 * @count:	on return, clusters from @vcn to the end of the run (<= @max)
 *
 * Maps the run list on demand. Returns the lcn (>= 0), LCN_HOLE / LCN_DELALLOC
 * for unallocated space, LCN_ENOENT beyond the end of the attribute, or a
 * negative LCN_E* code on error.
 */
/*
 * The same with the runlist.lock held for reading by the caller. It
 * is dropped and taken again if a part of the run list has to be
 * read in, but not after the vcn was found. Round 297 (finding 59).
 */
static s64 ntfs_vfs_map_vcn_nolock(struct ntfs_inode *ni, s64 vcn, s64 max,
				   s64 *count)
{
	struct runlist_element *rl;
	s64 lcn;

	*count = 1;
	lcn = ntfs_attr_vcn_to_lcn_nolock(ni, vcn, false);
	if (lcn >= LCN_HOLE) {
		rl = __ntfs_attr_find_vcn_nolock(&ni->runlist, vcn);
		if (!IS_ERR(rl) && rl->length > vcn - rl->vcn)
			*count = min(max, rl->length - (vcn - rl->vcn));
	}
	return lcn;
}

s64 ntfs_vfs_map_vcn(struct ntfs_inode *ni, s64 vcn, s64 max, s64 *count)
{
	s64 lcn;

	down_read(&ni->runlist.lock);
	lcn = ntfs_vfs_map_vcn_nolock(ni, vcn, max, count);
	up_read(&ni->runlist.lock);
	return lcn;
}

static int ntfs_vfs_lcn_error(struct ntfs_inode *ni, s64 lcn)
{
	switch ((int)lcn) {
	case LCN_ENOMEM:
		return -ENOMEM;
	default:
		ntfs_error(ni->vol->sb,
			   "Failed to map vcn of inode 0x%llx (lcn %lld). Run chkdsk.",
			   ni->mft_no, (long long)lcn);
		return -EIO;
	}
}

/*
 * ntfs_vfs_map_page - have the run list under a page in memory
 * @ni:		inode whose attribute the page belongs to, non-resident
 * @pos:	any offset within the page
 *
 * PORT (upstream 7c03226, finding 61): to be called before a page is
 * made dirty, by whoever does that. A part of the run list that is
 * not in memory is read from the file's MFT record, and nobody may
 * change that record meanwhile: a writer has the file's i_rwsem or
 * its mrec_lock to see to it. Those who write the page to the
 * device later, a sync and the page cache's own thread, have
 * neither, and with the folio locked they cannot wait for one.
 */
int ntfs_vfs_map_page(struct ntfs_inode *ni, loff_t pos)
{
	struct ntfs_volume *vol = ni->vol;
	s64 vcn, end_vcn, lcn, count;
	unsigned long flags;
	loff_t end;

	if (NInoFullyMapped(ni))
		return 0;
	pos = round_down(pos, PAGE_SIZE);
	read_lock_irqsave(&ni->size_lock, flags);
	end = min_t(loff_t, ni->allocated_size, pos + PAGE_SIZE);
	read_unlock_irqrestore(&ni->size_lock, flags);
	if (pos >= end)
		return 0;
	vcn = ntfs_bytes_to_cluster(vol, pos);
	end_vcn = ntfs_bytes_to_cluster(vol, end - 1) + 1;
	for (; vcn < end_vcn; vcn += count) {
		lcn = ntfs_vfs_map_vcn(ni, vcn, end_vcn - vcn, &count);
		if (lcn < LCN_HOLE)
			return ntfs_vfs_lcn_error(ni, lcn);
	}
	return 0;
}

/* Device write through a bio so the raw device mapping (used by
 * compress.c) is invalidated by the bio layer. */
static int ntfs_vfs_dev_write(struct ntfs_volume *vol, const void *buf,
			      u64 dev_off, size_t len)
{
	struct bio *bio;
	int err;

	bio = bio_alloc(vol->sb->s_bdev, 1, REQ_OP_WRITE, GFP_NOIO);
	if (!bio)
		return -ENOMEM;
	bio->bi_iter.bi_sector = dev_off >> SECTOR_SHIFT;
	if (!bio_add_vmalloc_chunk(bio, (void *)buf, (unsigned int)len)) {
		bio_put(bio);
		return -EIO;
	}
	err = submit_bio_wait(bio);
	bio_put(bio);
	return err;
}

/*
 * Walk the runs of [pos, pos + len) of a non-resident attribute and hand
 * each contiguous device extent (or hole) to @fn. @pos and @len are sector
 * aligned. Holes are reported with lcn == LCN_HOLE; a vcn beyond the
 * attribute's allocation with lcn == LCN_ENOENT. With @locked the
 * caller holds the runlist.lock for reading and keeps it until @fn
 * is done with the extent (finding 59).
 */
typedef int (*ntfs_vfs_extent_fn)(struct ntfs_inode *ni, s64 lcn, u64 dev_off,
				  loff_t pos, size_t len, void *arg);

static int ntfs_vfs_walk_runs(struct ntfs_inode *ni, loff_t pos, size_t len,
			      bool locked, ntfs_vfs_extent_fn fn, void *arg)
{
	struct ntfs_volume *vol = ni->vol;
	loff_t end = pos + len;
	int err;

	while (pos < end) {
		s64 vcn = ntfs_bytes_to_cluster(vol, pos);
		unsigned int vcn_ofs = ntfs_bytes_to_cluster_off(vol, pos);
		s64 lcn, count;
		size_t chunk;

		s64 max = ntfs_bytes_to_cluster(vol,
					round_up(end, vol->cluster_size)) - vcn;

		lcn = locked ? ntfs_vfs_map_vcn_nolock(ni, vcn, max, &count) :
			       ntfs_vfs_map_vcn(ni, vcn, max, &count);
		if (lcn < LCN_HOLE && lcn != LCN_ENOENT)
			return ntfs_vfs_lcn_error(ni, lcn);
		if (lcn == LCN_ENOENT) {
			/* Beyond the allocation: one report for the rest. */
			return fn(ni, LCN_ENOENT, 0, pos, end - pos, arg);
		}
		chunk = min_t(size_t, ntfs_cluster_to_bytes(vol, count) - vcn_ofs,
			      (size_t)(end - pos));
		if (lcn >= 0)
			err = fn(ni, lcn, ntfs_cluster_to_bytes(vol, lcn) + vcn_ofs,
				 pos, chunk, arg);
		else
			err = fn(ni, LCN_HOLE, 0, pos, chunk, arg);
		if (err)
			return err;
		pos += chunk;
	}
	return 0;
}

/* ---- read ------------------------------------------------------------- */

struct ntfs_vfs_buf {
	u8 *base;		/* buffer covering [start, start + len) */
	loff_t start;
	bool writeback;		/* a folio of the cache: the attribute may change */
};

static int ntfs_vfs_read_extent(struct ntfs_inode *ni, s64 lcn, u64 dev_off,
				loff_t pos, size_t len, void *arg)
{
	struct ntfs_vfs_buf *b = arg;
	u8 *dst = b->base + (pos - b->start);

	if (lcn < 0) {
		memset(dst, 0, len);
		return 0;
	}
	return ntfs_bdev_read(ni->vol->sb->s_bdev, dst, dev_off, len);
}

/*
 * ntfs_vfs_direct_read - read file data straight from the device
 *
 * @pos and @len must be multiples of the device's logical block size. The
 * caller has clipped the range to initialized_size (bytes beyond it are
 * zero by definition) and has flushed cached pages for the range.
 */
int ntfs_vfs_direct_read(struct inode *vi, void *buf, loff_t pos, size_t len)
{
	struct ntfs_vfs_buf b = { .base = buf, .start = pos };

	return ntfs_vfs_walk_runs(NTFS_I(vi), pos, len, false,
				  ntfs_vfs_read_extent, &b);
}

/*
 * ntfs_read_folio_resident - fill a folio from a resident attribute
 *
 * Upstream d9e00c457d4a ("ntfs: serialize resident iomap reads with
 * mrec_lock", round 78, docs/D16-RESIDENT-IOMAP-READS-DESIGN.md):
 * the lookup walks base_ni->mrec and the copy reads out of it, while
 * the record-resize writers memmove the same buffer under
 * base_ni->mrec_lock — so the whole lookup + copy runs under that
 * lock. The lock is the BASE inode's (attribute inodes have their own
 * distinct mrec_lock, which the writers never take). It is a blocking
 * mutex_lock, not a trylock: no path holds mrec_lock across a resident
 * folio fill (see the file header comment), and a trylock failure would
 * surface as a spurious -EAGAIN read failure with no retry above.
 */
static int ntfs_read_folio_resident(struct inode *vi, struct folio *folio)
{
	struct ntfs_inode *base_ni, *ni = NTFS_I(vi);
	struct ntfs_attr_search_ctx *ctx;
	loff_t pos = folio_pos(folio), i_size;
	u32 attr_len;
	int err;

	if (NInoAttr(ni))
		base_ni = ni->ext.base_ntfs_ino;
	else
		base_ni = ni;

	mutex_lock(&base_ni->mrec_lock);
	ctx = ntfs_attr_get_search_ctx(base_ni, NULL);
	if (!ctx) {
		err = -ENOMEM;
		goto out;
	}
	err = ntfs_attr_lookup(ni->type, ni->name, ni->name_len,
			CASE_SENSITIVE, 0, NULL, 0, ctx);
	if (unlikely(err)) {
		if (err == -ENOENT)
			err = -EIO;
		goto out;
	}
	if (unlikely(ctx->attr->non_resident)) {
		/* Raced with a conversion; the caller retries through the
		 * non-resident path on the next read. */
		err = -EAGAIN;
		goto out;
	}

	attr_len = le32_to_cpu(ctx->attr->data.resident.value_length);
	if (unlikely(attr_len > ni->initialized_size))
		attr_len = ni->initialized_size;
	i_size = i_size_read(vi);
	if (unlikely(attr_len > i_size))
		attr_len = i_size;	/* Race with shrinking truncate. */

	if (pos < attr_len) {
		size_t n = min_t(size_t, attr_len - pos, PAGE_SIZE);
		u8 *kattr = (u8 *)ctx->attr +
			le16_to_cpu(ctx->attr->data.resident.value_offset);

		/* D16 test hook (see vfs.h): the test rendezvous here,
		 * after the lookup, with attr_len and kattr computed and
		 * before the copy — a writer's unlink memmove must not
		 * interleave with the memcpy. */
		if (ntfs_test_lock_hook)
			ntfs_test_lock_hook("resident_read");
		memcpy(folio->data, kattr + pos, n);
		if (n < PAGE_SIZE)
			folio_zero_segment(folio, n, PAGE_SIZE);
	} else {
		folio_zero_segment(folio, 0, PAGE_SIZE);
	}
	folio_mark_uptodate(folio);
out:
	if (ctx)
		ntfs_attr_put_search_ctx(ctx);
	mutex_unlock(&base_ni->mrec_lock);
	return err;
}

static int ntfs_read_folio_non_resident(struct inode *vi, struct folio *folio)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	loff_t pos = folio_pos(folio), init_size, i_size;
	unsigned long flags;
	struct ntfs_vfs_buf b = { .base = folio->data, .start = pos };
	size_t len;
	int err;

	read_lock_irqsave(&ni->size_lock, flags);
	init_size = ni->initialized_size;
	i_size = i_size_read(vi);
	read_unlock_irqrestore(&ni->size_lock, flags);
	if (init_size > i_size)
		init_size = i_size;

	if (pos >= init_size) {
		folio_zero_segment(folio, 0, PAGE_SIZE);
		folio_mark_uptodate(folio);
		return 0;
	}
	/* Read whole device blocks; the tail beyond initialized_size is
	 * zeroed below (it is inside the allocation or reported as
	 * LCN_ENOENT and zero-filled by the walker). */
	len = min_t(size_t, PAGE_SIZE,
		    round_up(init_size - pos, 1UL << vi->i_blkbits));
	err = ntfs_vfs_walk_runs(ni, pos, len, false, ntfs_vfs_read_extent, &b);
	if (err)
		return err;
	if (init_size - pos < PAGE_SIZE)
		folio_zero_segment(folio, init_size - pos, PAGE_SIZE);
	folio_mark_uptodate(folio);
	return 0;
}

/*
 * ntfs_read_folio - fill a page cache folio
 *
 * Mirrors upstream ntfs_read_folio(): encrypted data is refused, compressed
 * unnamed $DATA is decoded by compress.c (which, as in the kernel, unlocks
 * the folio itself: re-take the lock so the caller's unlock balances).
 */
static int ntfs_read_folio(struct address_space *mapping, struct folio *folio)
{
	struct inode *vi = mapping->host;
	struct ntfs_inode *ni = NTFS_I(vi);
	int err;

	if (ni->type != AT_INDEX_ALLOCATION) {
		if (NInoEncrypted(ni))
			return -EOPNOTSUPP;
		/*
		 * WOF decompression (round 47, docs/WOF-DESIGN.md §4
		 * step 6): a WOF file's unnamed $DATA is a sparse
		 * stream holding no data; wof.c decodes the chunks
		 * from the WofCompressedData stream into this folio.
		 * Same order as upstream (before the NInoCompressed
		 * branch), and the same folio-lock dance: wof.c
		 * unlocks the folio itself, so re-take the lock.
		 * Gate off (NTFS_WOF_COMPRESSION undefined) keeps
		 * the round-42 loud refusal -- never silent zeros.
		 */
		if (NInoWofCompressed(ni)) {
#ifdef NTFS_WOF_COMPRESSION
			err = ntfs_read_wof_compressed_block(folio);
			folio_lock(folio);
			return err;
#else
			return -EOPNOTSUPP;
#endif
		}
		if (NInoNonResident(ni) && NInoCompressed(ni)) {
			err = ntfs_read_compressed_block(folio);
			folio_lock(folio);
			return err;
		}
	}
	if (!NInoNonResident(ni)) {
		if (ni->type == AT_INDEX_ALLOCATION || ni->type == AT_INDEX_ROOT) {
			/* Small index without an allocation: nothing here. */
			folio_zero_segment(folio, 0, PAGE_SIZE);
			folio_mark_uptodate(folio);
			return 0;
		}
		return ntfs_read_folio_resident(vi, folio);
	}
	return ntfs_read_folio_non_resident(vi, folio);
}

/* ---- write ------------------------------------------------------------ */

static int ntfs_vfs_write_extent(struct ntfs_inode *ni, s64 lcn, u64 dev_off,
				 loff_t pos, size_t len, void *arg)
{
	struct ntfs_vfs_buf *b = arg;
	const u8 *src = b->base + (pos - b->start);

	if (lcn == LCN_ENOENT) {
		unsigned long flags;
		bool shorter;

		/*
		 * PORT (upstream 36daf80, finding 48): the file can
		 * have been cut short since
		 * ntfs_write_folio_non_resident() looked at its size.
		 * That is not an error, and nothing is lost that is
		 * not meant to go.
		 */
		read_lock_irqsave(&ni->size_lock, flags);
		shorter = pos >= ni->allocated_size;
		read_unlock_irqrestore(&ni->size_lock, flags);
		if (b->writeback && shorter)
			return 0;
		ntfs_error(ni->vol->sb,
			   "Write beyond allocation of inode 0x%llx (pos 0x%llx).",
			   ni->mft_no, (unsigned long long)pos);
		return -EIO;
	}
	if (lcn < 0) {
		/*
		 * A hole under dirty data. The write paths allocate before
		 * they dirty a folio, so the only way here is a dirty page
		 * whose tail spans a hole created by an extending truncate;
		 * that tail is zero and needs no I/O.
		 */
		return 0;
	}
	return ntfs_vfs_dev_write(ni->vol, src, dev_off, len);
}

/*
 * ntfs_vfs_direct_write - write file data straight to the device
 *
 * @pos/@len sector aligned; clusters must be allocated (holes are skipped
 * as zero, so the caller must have allocated the range first).
 */
int ntfs_vfs_direct_write(struct inode *vi, const void *buf, loff_t pos, size_t len)
{
	struct ntfs_vfs_buf b = { .base = (u8 *)buf, .start = pos };

	return ntfs_vfs_walk_runs(NTFS_I(vi), pos, len, false,
				  ntfs_vfs_write_extent, &b);
}

static int ntfs_write_folio_non_resident(struct inode *vi, struct folio *folio)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	loff_t pos = folio_pos(folio), limit;
	unsigned long flags;
	struct ntfs_vfs_buf b = { .base = folio->data, .start = pos,
				  .writeback = true };
	size_t len;
	int err;

	/*
	 * Write everything the allocation covers: the parts of the folio
	 * beyond initialized_size/i_size are zero (or, for metadata, the
	 * valid tail of the attribute) and writing them is harmless, while
	 * clipping to a size that another thread is about to extend would
	 * lose data.
	 */
	read_lock_irqsave(&ni->size_lock, flags);
	limit = ni->allocated_size;
	read_unlock_irqrestore(&ni->size_lock, flags);
	if (pos >= limit)
		return 0;
	len = min_t(size_t, PAGE_SIZE, round_up(limit - pos, 1UL << vi->i_blkbits));
	/*
	 * Clusters are taken away from an attribute with this lock held
	 * for writing (ntfs_non_resident_attr_shrink frees them and
	 * truncates the run list under it, and only truncates the pages
	 * afterwards), or after its pages are gone. Held until the folio
	 * is on the device, the lock keeps them from having another
	 * owner by then: the folio would overwrite his data. With
	 * clusters smaller than a page, the folio a file or a value ends
	 * in also covers clusters that go when it is cut short (round
	 * 297, finding 59).
	 */
	down_read(&ni->runlist.lock);
	err = ntfs_vfs_walk_runs(ni, pos, len, true, ntfs_vfs_write_extent, &b);
	up_read(&ni->runlist.lock);
	return err;
}

/*
 * Resident attribute: the folio is a view of the value in the mft record
 * (upstream ntfs_write_iomap_end_resident). Needs the mrec_lock; a folio
 * lock must not wait for it (paths hold mrec_lock and then lock folios), so
 * try once and leave the folio dirty for the next pass otherwise.
 */
static int ntfs_write_folio_resident(struct inode *vi, struct folio *folio)
{
	struct ntfs_inode *base_ni, *ni = NTFS_I(vi);
	struct ntfs_attr_search_ctx *ctx;
	loff_t pos = folio_pos(folio);
	u32 attr_len;
	int err = 0;

	if (NInoAttr(ni))
		base_ni = ni->ext.base_ntfs_ino;
	else
		base_ni = ni;

	if (!mutex_trylock(&base_ni->mrec_lock)) {
		folio_redirty_for_writepage(NULL, folio);
		return 0;
	}
	ctx = ntfs_attr_get_search_ctx(base_ni, NULL);
	if (!ctx) {
		err = -ENOMEM;
		goto unlock;
	}
	err = ntfs_attr_lookup(ni->type, ni->name, ni->name_len,
			       CASE_SENSITIVE, 0, NULL, 0, ctx);
	if (err) {
		if (err == -ENOENT)
			err = -EIO;
		goto out;
	}
	if (ctx->attr->non_resident) {
		ntfs_attr_put_search_ctx(ctx);
		mutex_unlock(&base_ni->mrec_lock);
		return ntfs_write_folio_non_resident(vi, folio);
	}
	attr_len = le32_to_cpu(ctx->attr->data.resident.value_length);
	if (pos < attr_len) {
		u8 *kattr = (u8 *)ctx->attr +
			le16_to_cpu(ctx->attr->data.resident.value_offset);

		memcpy(kattr + pos, folio->data, min_t(size_t, attr_len - pos, PAGE_SIZE));
		mark_mft_record_dirty(ctx->ntfs_ino);
	}
out:
	ntfs_attr_put_search_ctx(ctx);
unlock:
	mutex_unlock(&base_ni->mrec_lock);
	return err;
}

static int ntfs_write_folio(struct address_space *mapping, struct folio *folio)
{
	struct inode *vi = mapping->host;
	struct ntfs_inode *ni = NTFS_I(vi);
	int err;

	if (NVolShutdown(ni->vol))
		return -EIO;
	/*
	 * PORT: WAL gate (docs/JOURNAL-DESIGN.md Phase 2). The $MFT:$BITMAP
	 * folio carries the bit the create transaction just set; while
	 * the transaction is open its SetBits record is not durable yet,
	 * so the folio must not reach the disk. Defer it — re-dirty and
	 * return 0, the next writeback picks it up — following the
	 * trylock-fail precedent in ntfs_write_folio_resident. The
	 * folio stays locked for the caller, as usual here. Only this
	 * mapping is gated: resident-attribute folios only copy bytes
	 * into the in-memory MFT record, and that record is gated at
	 * its own $MFT folio in ntfs_write_mft_block().
	 */
	if (ni->mft_no == FILE_MFT && ni->type == AT_BITMAP &&
	    atomic_read(&ni->vol->log_txn_open) > 0) {
		folio_redirty_for_writepage(NULL, folio);
		return 0;
	}
	/*
	 * PORT: WAL gate (docs/JOURNAL-DESIGN.md Phase 2), round 100
	 * (G53). The volume $Bitmap folio carries the bits the
	 * transaction just set or cleared; while the transaction is
	 * open its SetBits/ClearBits records are not durable yet, so
	 * the folio must not reach the disk — the background writer
	 * flushed it mid-transaction (round-100 probe: two hits in
	 * one loaded test_crash run), putting a mid-transaction
	 * bitmap on disk ahead of the log, and a crash cut before
	 * the commit then left old pairs over a bitmap the log
	 * cannot repair ("inode 32 references cluster 2560/2608,
	 * $Bitmap marks free, after replay"). Defer it — re-dirty
	 * and return 0, the next writeback picks it up — exactly
	 * like the $MFT:$BITMAP folio above.
	 */
	if (ni->mft_no == FILE_Bitmap && ni->type == AT_DATA &&
	    atomic_read(&ni->vol->log_txn_open) > 0) {
		folio_redirty_for_writepage(NULL, folio);
		return 0;
	}
	/*
	 * PORT: WAL gate (docs/JOURNAL-DESIGN.md Phase 2), round 100
	 * (G53, second site). An $INDEX_ALLOCATION folio carries the
	 * index blocks the transaction just split or reparented; while
	 * the transaction is open its split records are not durable
	 * yet, so the folio must not reach the disk — the background
	 * writer flushed root $INDEX_ALLOCATION folios mid-transaction
	 * (round-100 probe: eight hits in one loaded test_journal run),
	 * and the flush notification then appended DeleteDirtyClusters
	 * ahead of the transaction's own records, shifting the
	 * test_journal exact-walk pins (land 6). Defer it — re-dirty
	 * and return 0, the next writeback picks it up — exactly like
	 * the $MFT:$BITMAP and volume $Bitmap folios above.
	 */
	if (ni->type == AT_INDEX_ALLOCATION &&
	    atomic_read(&ni->vol->log_txn_open) > 0) {
		folio_redirty_for_writepage(NULL, folio);
		return 0;
	}
	if (ni->type != AT_INDEX_ALLOCATION) {
		if (NInoEncrypted(ni))
			return -EOPNOTSUPP;
		if (NInoNonResident(ni) && NInoCompressed(ni)) {
			/*
			 * compress.c writes compression blocks itself
			 * (ntfs_compress_write) and leaves the folios clean;
			 * a dirty folio here has nothing to add.
			 */
			return 0;
		}
	}
	if (!NInoNonResident(ni)) {
		if (ni->type == AT_INDEX_ALLOCATION || ni->type == AT_INDEX_ROOT)
			return 0;
		return ntfs_write_folio_resident(vi, folio);
	}
	err = ntfs_write_folio_non_resident(vi, folio);
	if (err)
		return err;
	/*
	 * Phase 4 step 2: the flush notification. The folio just
	 * reached the volume (ntfs_vfs_walk_runs writes synchronously
	 * in this port; on a real async kernel this must move to bio
	 * completion). Only journaled metadata notifies: $MFT:$BITMAP
	 * and $Bitmap:$DATA (AT_BITMAP covers the first; the second is
	 * the $Bitmap base inode, type AT_DATA, so it needs the
	 * mft_no check) and $INDEX_ALLOCATION folios, and
	 * $ATTRIBUTE_LIST folios. File data folios never notify
	 * (data is not journaled); resident-attribute folios only
	 * copy bytes into the in-memory MFT record, which is gated
	 * at its $MFT folio. The list's value IS journaled — a
	 * non-resident list's bytes are staged as an
	 * UpdateNonresidentValue (round 67 F27, round 107 G42) —
	 * so its DPT entry must retire when the folio flushes:
	 * without it first_lsn pins at the value record, the log
	 * fills during a burst of creates, and appends fail
	 * -ENOSPC (round 107, mft_coalesce: the list-value
	 * UpdNonresVal alone reproduced it). The whole folio is
	 * the written range: the writer covers everything the
	 * allocation spans, and the hook skips any vcn with no LCN
	 * (a hole past the allocation, e.g. a folio tail). Runs
	 * while the folio is still locked. No-op when journaling
	 * is inactive or nothing matches; errors are dropped —
	 * retirement is best-effort.
	 */
	if (ni->type == AT_BITMAP || ni->type == AT_INDEX_ALLOCATION ||
	    ni->type == AT_ATTRIBUTE_LIST ||
	    (ni->mft_no == FILE_Bitmap && ni->type == AT_DATA))
		ntfs_journal_notify_flushed(ni->vol, ni, folio_pos(folio),
					    PAGE_SIZE);
	return 0;
}

/*
 * $MFT: mft.c's ntfs_write_mft_block() (exported for the port) applies the
 * MST fixups, skips records owned by dirty in-memory inodes and syncs the
 * mirror. Like a kernel ->writepage it unlocks the folio and ends writeback
 * itself, so re-take the lock for our caller; folio_end_writeback() twice is
 * harmless.
 */
static int ntfs_mft_write_folio(struct address_space *mapping, struct folio *folio)
{
	struct writeback_control wbc = { .sync_mode = WB_SYNC_ALL };
	int err;

	if (NVolShutdown(NTFS_I(mapping->host)->vol))
		return -EIO;
	err = ntfs_write_mft_block(folio, &wbc);
	folio_lock(folio);
	return err;
}

const struct address_space_operations ntfs_aops = {
	.read_folio	= ntfs_read_folio,
	.write_folio	= ntfs_write_folio,
};

const struct address_space_operations ntfs_mft_aops = {
	.read_folio	= ntfs_read_folio,
	.write_folio	= ntfs_mft_write_folio,
};

/* ---- zeroing ---------------------------------------------------------- */

/*
 * ntfs_dio_zero_range - zero a device byte range
 * @offset/@length: device offsets (as upstream's blkdev_issue_zeroout use)
 */
int ntfs_dio_zero_range(struct inode *vi, loff_t offset, loff_t length)
{
	struct ntfs_volume *vol = NTFS_I(vi)->vol;
	size_t chunk = min_t(size_t, length, 1UL << 20);
	void *zero;
	int err = 0;

	if ((offset | length) & (SECTOR_SIZE - 1))
		return -EINVAL;
	if (!length)
		return 0;
	zero = kzalloc(chunk, GFP_NOFS);
	if (!zero)
		return -ENOMEM;
	while (length > 0 && !err) {
		size_t n = min_t(size_t, length, chunk);

		err = ntfs_vfs_dev_write(vol, zero, offset, n);
		offset += n;
		length -= n;
	}
	kfree(zero);
	return err;
}

static int ntfs_vfs_zero_extent(struct ntfs_inode *ni, s64 lcn, u64 dev_off,
				loff_t pos, size_t len, void *arg)
{
	if (lcn < 0)
		return 0;	/* holes and space beyond the allocation are zero */
	return ntfs_dio_zero_range(VFS_I(ni), dev_off, len);
}

/*
 * ntfs_vfs_zero_range - zero [start, start + len) of a non-resident attribute
 *
 * Stands in for iomap_zero_range(): partial pages go through the page cache
 * (so an in-memory copy stays coherent), whole pages are zeroed on the
 * device and dropped from the cache. Holes are left alone.
 */
int ntfs_vfs_zero_range(struct inode *vi, loff_t start, loff_t len)
{
	struct ntfs_inode *ni = NTFS_I(vi);
	struct address_space *mapping = vi->i_mapping;
	loff_t pos = start, end = start + len;
	int err = 0;

	if (len <= 0)
		return 0;
	if (!NInoNonResident(ni)) {
		/* Resident: the value is zero-extended by the resize. */
		return 0;
	}
	while (pos < end && !err) {
		unsigned int page_off = pos & ~PAGE_MASK;
		size_t n;

		if (page_off || end - pos < (loff_t)PAGE_SIZE) {
			struct folio *folio;

			n = min_t(size_t, PAGE_SIZE - page_off, end - pos);
			err = ntfs_vfs_map_page(ni, pos);
			if (err)
				break;
			folio = read_mapping_folio(mapping, pos >> PAGE_SHIFT, NULL);
			if (IS_ERR(folio)) {
				err = PTR_ERR(folio);
				break;
			}
			folio_lock(folio);
			folio_zero_range(folio, page_off, n);
			folio_mark_dirty(folio);
			folio_unlock(folio);
			folio_put(folio);
		} else {
			n = round_down(end - pos, PAGE_SIZE);
			err = filemap_write_and_wait_range(mapping, pos, pos + n - 1);
			if (err)
				break;
			invalidate_inode_pages2_range(mapping, pos >> PAGE_SHIFT,
						      (pos + n - 1) >> PAGE_SHIFT);
			err = ntfs_vfs_walk_runs(ni, pos, n, false, ntfs_vfs_zero_extent, NULL);
		}
		pos += n;
	}
	return err;
}
