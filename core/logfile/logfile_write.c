// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 TechTag GmbH
/*
 * logfile_write.c - the $LogFile (LFS journal) WRITER.
 *
 * The mirror image of the replay engine: where logfile_open/pages/records/
 * tables parse restart pages, record pages and checkpoints, this file
 * produces them. Phase 1 of docs/JOURNAL-DESIGN.md: LFS infrastructure
 * only (append, LSN allocation, page sequencing, tail copies, restart-area
 * maintenance). No integration with the mutation paths yet (Phase 2) and
 * no checkpoint emission yet (a later commit in this phase).
 *
 * Layout the writer produces (v1.1 only; v2.0 logs are refused):
 * restart pages at 0 and 1, tail-copy pages at 2 and 3, record pages from
 * page 4, records as a 0x30-byte LFS header followed by client data that
 * may continue on the next page (from data_off) and wrap to the first
 * record page with the sequence number incremented. That is exactly the
 * layout the test builder in tests/test_logfile.c produces and the reader
 * accepts; the writer is held to the reader as oracle.
 *
 * Durability contract (docs/JOURNAL-DESIGN.md §0 — crash or disconnect at
 * any instant must leave a good state):
 *
 * - append() is synchronous: every page the record touches is written to
 *   the device before append() returns. The restart area is NOT flushed
 *   per record; it is flushed by sync() (and, later, checkpoint/close).
 *   A crash after append() but before sync() leaves the record on the
 *   device and a stale restart area, and the next open recovers the true
 *   end with the tail scan — that is what the tail scan is for.
 *   One exception, once per log lifetime: the FIRST record also flushes
 *   the restart area. The scan derives its expected sequence number from
 *   the restart area's current_lsn, and a current_lsn of 0 yields
 *   sequence 0 while real records carry sequence >= 1, so a log with
 *   records but a never-flushed restart area would be unreadable. The
 *   first append establishes the invariant "current_lsn == 0 iff no
 *   records exist"; later appends may lag, which the scan tolerates
 *   because the sequence still matches.
 * - Before a page that already holds durable record content is rewritten
 *   in place, a copy of the NEW page image is written to a tail-copy
 *   page. A crash between the two writes leaves either the old page
 *   (record absent, restart area does not point past it) or the tail
 *   copy (record present, the scan supersedes the page with it) — never
 *   a torn new page with no copy. A crash during the tail-copy write
 *   leaves a torn copy the scan ignores, and the old page stands.
 * - Pages are written single-page I/O (page_count = 1, page_position = 1,
 *   RESTART_SINGLE_PAGE_IO in the restart area), which is the layout the
 *   reader's tail scan validates; multi-page *records* still span pages
 *   through the continuation protocol, which is orthogonal to the
 *   transfer bookkeeping.
 * - A record is laid out and checked for wrap BEFORE any page is
 *   written, so a refused append (log full) writes nothing.
 * - Any io->write failure puts the writer into a failed state: further
 *   appends return -EIO. A log-write failure is a volume error, not a
 *   retryable operation failure — NTFS treats it the same way. The
 *   on-disk state is still either old-page or new-copy (see above), so
 *   the next open recovers cleanly; what the failure forbids is
 *   continuing to write on a device that would not take the log.
 * - A record is refused with -ENOSPC when it would overwrite the
 *   oldest live page: the layout may use only the free pages, those
 *   strictly after the cursor up to (not including) the oldest live
 *   page. A wrap around the end of the file is allowed when it stays
 *   inside that range — which is what a checkpoint makes possible, by
 *   advancing the oldest live LSN past the records it covers (before
 *   any checkpoint the oldest record sits on the first page, so no
 *   wrap is possible). The wrap itself needs no first_lsn advance:
 *   the pages it overwrites held only dispensable records.
 * - Appends keep a checkpoint reserve: a record is refused with
 *   -ENOSPC if it would leave fewer free pages than a checkpoint needs
 *   (one page per non-empty table dump, one for the restart record,
 *   one of margin). Without the reserve a full log could not be
 *   checkpointed at all, and the checkpoint is what frees the log.
 *   Checkpoint appends themselves are exempt from the reserve.
 *
 * What a crash at the worst instant leaves, per operation:
 * - mid-append, before the tail copy: old page, record absent.
 * - mid-append, after the tail copy, before the in-place page: tail
 *   copy, record present via the scan's override.
 * - mid-append, during the in-place page write: torn page; the scan
 *   stops there, the log ends at the previous record, the record is
 *   absent. (The tail copy, if it landed, supersedes instead.)
 * - mid-sync (restart pages): one restart page updated, one stale;
 *   both carry the same LSN, so either is a good state.
 */
#include "logfile_internal.h"
#include <pthread.h>

#define LW_PAGE_SIZE LFS_DEFAULT_PAGE_SIZE	/* 4096; v1.1 writer only */
#define LW_TAIL_SLOTS 2			/* v1.x keeps two tail copies */

/* Sweep B4: one staged key — a (target_attr, page-aligned vcn) a
 * live transaction staged. The side table (ntfs_log_writer.skeys)
 * is memory-only and never dumped: it exists so an abort (or a
 * failed commit) can drop exactly the dirty-page entries that
 * transaction staged and no other live transaction claimed. */
struct log_staged_key {
	uint32_t tid;
	uint32_t target_attr;
	uint64_t vcn;
};

struct ntfs_log_writer {
	ntfs_logfile_t *log;
	uint8_t *ra;			/* restart area copy, kept current */
	uint32_t ra_len;
	uint8_t *page_buf;		/* deprotected image of cur_page */
	uint32_t cur_page;		/* vbo of the page being appended to */
	uint32_t off;			/* next free byte offset in cur_page */
	uint64_t seq;			/* sequence number for new records */
	uint64_t prev_lsn;		/* client_prev_lsn for the next record */
	uint64_t last_lsn;		/* lsn of the last appended record */
	uint32_t last_len;		/* client_data_length of the last record */
	uint64_t first_lsn;		/* lsn of the oldest live record (0 none) */
	uint64_t checkpoint_lsn;	/* lsn of the last checkpoint (0 none) */
	uint16_t client_idx;
	uint16_t client_seq;
	uint32_t tail_slot;		/* next tail-copy page vbo */
	bool failed;
	bool checkpointed;
	bool in_checkpoint;		/* checkpoint appends: reserve-exempt */
	bool in_retire;		/* DeleteDirtyClusters appends: reserve-exempt (round 144) */
	bool closed;			/* clean close done: no more records */
	/* Phase 4 step 2: guards all writer state (cursor, tables,
	 * restart area). Recursive: checkpoint/commit nest appends.
	 * Lock order: log_txn_lock -> lock, folio lock -> lock; the
	 * lock never nests with anything (appends do device I/O only,
	 * staging is memory only), so no inversion is possible. The
	 * flush notification takes only this lock, never log_txn_lock
	 * — taking the driver's transaction lock from writeback would
	 * invert against a commit blocked on a folio lock. Every
	 * public writer/txn entry point takes it; the internal
	 * lw_append/lw_sync assume it is held. */
	pthread_mutex_t lock;
	uint32_t checkpoint_every;	/* commits between checkpoints (Phase 4);
					   1 = every commit, the Phase 2 behaviour */
	uint32_t commits_since_checkpoint;

	/* Restart tables, maintained in memory and dumped by checkpoint().
	 * Phase 1: only the open-attribute table is populated (by
	 * ntfs_log_writer_open_attr()); the transaction and dirty-page
	 * tables gain entries in Phase 2. A table with no allocated
	 * entries is not dumped at all (the reader skips a zero length). */
	struct lfs_table trtbl, dptbl, oatbl;
	uint8_t *attr_names;		/* attribute-names dump blob */
	uint32_t attr_names_len, attr_names_cap;
	/* Sweep B4: staged-keys side table (memory-only, never
	 * dumped). One entry per distinct key a live transaction
	 * staged; a tid is in it iff it has staged keys and has not
	 * ended. Guarded by lock: staging (txn_add) and commit/abort
	 * all hold it. The writer is calloc'd, so this starts
	 * empty. */
	struct log_staged_key *skeys;
	uint32_t nskeys, skeys_cap;
	/* Round 283: pending DeleteDirtyClusters retirements.
	 * Flush notifications queue their ranges here instead of
	 * appending immediately; the queue is flushed (one device
	 * barrier, then the records, then slot zeroing) at the
	 * next checkpoint, or early when it grows past
	 * LW_PEND_RETIRE_MAX ranges. Staging a page cancels its
	 * clusters from the queue (txn_dirty_page), so a page
	 * re-dirtied after its notification is never retired by
	 * the stale range. Guarded by lock; writer is calloc'd. */
	struct ntfs_log_range *pend_retire;
	uint32_t npend_retire, pend_retire_cap;
};

/* ---- helpers ----------------------------------------------------------- */

static uint32_t lw_bits(uint64_t v)
{
	uint32_t bits = 0;

	while (v) {
		v >>= 1;
		bits++;
	}
	return bits;
}

static void lw_page_init(uint8_t *p)
{
	memset(p, 0, LW_PAGE_SIZE);
	lf_put32(p + PG_MAGIC, LFS_MAGIC_RCRD);
	lf_put16(p + PG_USA_OFS, PG_USA);
	lf_put16(p + PG_USA_COUNT, LW_PAGE_SIZE / LFS_SECTOR_SIZE + 1);
	lf_put16(p + PG_PAGE_COUNT, 1);
	lf_put16(p + PG_PAGE_POSITION, 1);
	lf_put16(p + PG_NEXT_RECORD_OFFSET, (uint16_t)LF_ALIGN8(PG_USA + (LW_PAGE_SIZE / LFS_SECTOR_SIZE + 1) * 2));
}

/*
 * Build one restart page (deprotected) from @ra at @ra_ofs. The header
 * layout mirrors lb_restart() in the tests and mark_clean(): v1.1, XP+
 * client array at 0x40.
 */
static void lw_restart_page(uint8_t *page, const uint8_t *ra, uint32_t ra_ofs, uint16_t usn)
{
	memset(page, 0, LW_PAGE_SIZE);
	lf_put32(page + RP_MAGIC, LFS_MAGIC_RSTR);
	lf_put16(page + RP_USA_OFS, RP_HEADER_SIZE);
	lf_put16(page + RP_USA_COUNT, LW_PAGE_SIZE / LFS_SECTOR_SIZE + 1);
	lf_put32(page + RP_SYSTEM_PAGE_SIZE, LW_PAGE_SIZE);
	lf_put32(page + RP_LOG_PAGE_SIZE, LW_PAGE_SIZE);
	lf_put16(page + RP_RESTART_AREA_OFFSET, (uint16_t)ra_ofs);
	lf_put16(page + RP_MINOR_VER, 1);
	lf_put16(page + RP_MAJOR_VER, 1);
	memcpy(page + ra_ofs, ra, RA_SIZE_XP + CR_SIZE);
	lf_put16(page + RP_HEADER_SIZE, usn);
}

static int lw_write_page(ntfs_logfile_t *log, uint32_t vbo, const uint8_t *page)
{
	uint8_t *copy = malloc(log->page_size);
	int err;

	if (!copy)
		return -ENOMEM;
	memcpy(copy, page, log->page_size);
	err = lfs_fixup_pre_write(copy, log->page_size, LFS_SECTOR_SIZE);
	if (err) {
		free(copy);
		return err;
	}
	err = log->io.write(log->io.ctx, vbo, copy, log->page_size);
	free(copy);
	if (err)
		return err < 0 ? err : -EIO;
	return 0;
}

/* Forward declarations: defined in the sync/append sections below. */
static int lw_sync(ntfs_log_writer_t *w);

/* ---- format ------------------------------------------------------------ */

/*
 * Lay down two v1.1 restart pages (open, NTFS client, no records yet)
 * over an all-0xff $LogFile. The record area is left 0xff; the first
 * append fills it. Refuses a log that already has a restart page.
 */
int ntfs_log_writer_format(const struct ntfs_log_io *io, const struct ntfs_log_geometry *geom,
			   uint64_t size)
{
	uint8_t head[LFS_SECTOR_SIZE];
	uint8_t *page, *ra, *cr;
	uint32_t ra_ofs, ca_ofs = RA_SIZE_XP, seq_bits;
	int err, i;

	if (!io || !io->write || !geom || !geom->cluster_size || !geom->mft_record_size)
		return -EINVAL;
	if (!size || size > io->size || (size & (LW_PAGE_SIZE - 1)) ||
	    size < (LFS_MIN_RECORD_PAGES + 2) * LW_PAGE_SIZE)
		return -EINVAL;
	/* A restart page already present means this log is not fresh. */
	err = io->read(io->ctx, 0, head, sizeof(head));
	if (err)
		return err < 0 ? err : -EIO;
	if (lf_get32(head) == LFS_MAGIC_RSTR || lf_get32(head) == LFS_MAGIC_CHKD)
		return -EEXIST;

	page = calloc(1, LW_PAGE_SIZE);
	if (!page)
		return -ENOMEM;
	ra_ofs = LF_ALIGN8(RP_HEADER_SIZE + (LW_PAGE_SIZE / LFS_SECTOR_SIZE + 1) * 2);
	/* seq_number_bits = 67 - bits(file_size), as the reader validates. */
	seq_bits = 67 - lw_bits(size);

	ra = page + ra_ofs;
	lf_put64(ra + RA_CURRENT_LSN, 0);
	lf_put16(ra + RA_LOG_CLIENTS, 1);
	lf_put16(ra + RA_CLIENT_FREE_LIST, LFS_NO_CLIENT);
	lf_put16(ra + RA_CLIENT_IN_USE_LIST, 0);
	lf_put16(ra + RA_FLAGS, RESTART_SINGLE_PAGE_IO);
	lf_put32(ra + RA_SEQ_NUMBER_BITS, seq_bits);
	lf_put16(ra + RA_RESTART_AREA_LENGTH, (uint16_t)(ca_ofs + CR_SIZE));
	lf_put16(ra + RA_CLIENT_ARRAY_OFFSET, (uint16_t)ca_ofs);
	lf_put64(ra + RA_FILE_SIZE, size);
	lf_put32(ra + RA_LAST_LSN_DATA_LENGTH, 0);
	lf_put16(ra + RA_LOG_RECORD_HEADER_LENGTH, LR_HEADER_SIZE);
	lf_put16(ra + RA_LOG_PAGE_DATA_OFFSET, (uint16_t)LF_ALIGN8(PG_USA + (LW_PAGE_SIZE / LFS_SECTOR_SIZE + 1) * 2));
	lf_put32(ra + RA_RESTART_LOG_OPEN_COUNT, 1);

	cr = ra + ca_ofs;
	lf_put64(cr + CR_OLDEST_LSN, 0);
	lf_put64(cr + CR_CLIENT_RESTART_LSN, 0);
	lf_put16(cr + CR_PREV_CLIENT, LFS_NO_CLIENT);
	lf_put16(cr + CR_NEXT_CLIENT, LFS_NO_CLIENT);
	lf_put16(cr + CR_SEQ_NUMBER, 1);
	lf_put32(cr + CR_CLIENT_NAME_LENGTH, 8);
	lf_put16(cr + CR_CLIENT_NAME + 0, 'N');
	lf_put16(cr + CR_CLIENT_NAME + 2, 'T');
	lf_put16(cr + CR_CLIENT_NAME + 4, 'F');
	lf_put16(cr + CR_CLIENT_NAME + 6, 'S');

	for (i = 0; i < 2; i++) {
		uint8_t *copy = malloc(LW_PAGE_SIZE);

		if (!copy) {
			free(page);
			return -ENOMEM;
		}
		/* Fresh usa value per page, as mark_clean does. */
		lf_put32(page + RP_MAGIC, LFS_MAGIC_RSTR);
		lf_put16(page + RP_USA_OFS, RP_HEADER_SIZE);
		lf_put16(page + RP_USA_COUNT, LW_PAGE_SIZE / LFS_SECTOR_SIZE + 1);
		lf_put32(page + RP_SYSTEM_PAGE_SIZE, LW_PAGE_SIZE);
		lf_put32(page + RP_LOG_PAGE_SIZE, LW_PAGE_SIZE);
		lf_put16(page + RP_RESTART_AREA_OFFSET, (uint16_t)ra_ofs);
		lf_put16(page + RP_MINOR_VER, 1);
		lf_put16(page + RP_MAJOR_VER, 1);
		lf_put16(page + RP_HEADER_SIZE, (uint16_t)(0x100 + i));
		memcpy(copy, page, LW_PAGE_SIZE);
		err = lfs_fixup_pre_write(copy, LW_PAGE_SIZE, LFS_SECTOR_SIZE);
		if (!err)
			err = io->write(io->ctx, (uint64_t)i * LW_PAGE_SIZE, copy, LW_PAGE_SIZE);
		free(copy);
		if (err) {
			free(page);
			return err < 0 ? err : -EIO;
		}
	}
	free(page);
	return 0;
}

/* ---- open -------------------------------------------------------------- */

/* Copy the last checkpoint's tables into the writer, if one exists. */
static int lw_adopt_checkpoint(ntfs_log_writer_t *w, ntfs_logfile_t *log)
{
	int err = lfs_load_checkpoint(log);

	if (err && err != -ENOENT)
		return err;
	if (err)
		return 0;
	if (log->trtbl.buf) {
		err = lfs_table_copy(&w->trtbl, log->trtbl.buf, log->trtbl.bytes);
		if (err)
			return err;
	}
	if (log->dptbl.buf) {
		err = lfs_table_copy(&w->dptbl, log->dptbl.buf, log->dptbl.bytes);
		if (err)
			return err;
	}
	if (log->oatbl.buf) {
		err = lfs_table_copy(&w->oatbl, log->oatbl.buf, log->oatbl.bytes);
		if (err)
			return err;
	}
	if (log->attr_names_len) {
		w->attr_names = malloc(log->attr_names_len);
		if (!w->attr_names)
			return -ENOMEM;
		memcpy(w->attr_names, log->attr_names, log->attr_names_len);
		w->attr_names_len = log->attr_names_len;
		w->attr_names_cap = log->attr_names_len;
	}
	return 0;
}

/* Find the NTFS client record in the restart-area client array by name. */
static int lw_find_client(ntfs_logfile_t *log, uint16_t *idx_out)
{
	const uint8_t *ra = log->ra;
	uint16_t ca_ofs = lf_get16(ra + RA_CLIENT_ARRAY_OFFSET);
	uint16_t nr = lf_get16(ra + RA_LOG_CLIENTS);
	uint16_t i;

	for (i = 0; i < nr; i++) {
		const uint8_t *cr = ra + ca_ofs + (size_t)i * CR_SIZE;

		if (lf_get32(cr + CR_CLIENT_NAME_LENGTH) == 8 &&
		    lf_get16(cr + CR_CLIENT_NAME + 0) == 'N' && lf_get16(cr + CR_CLIENT_NAME + 2) == 'T' &&
		    lf_get16(cr + CR_CLIENT_NAME + 4) == 'F' && lf_get16(cr + CR_CLIENT_NAME + 6) == 'S') {
			*idx_out = i;
			return 0;
		}
	}
	return -ENOENT;
}

int ntfs_log_writer_open(ntfs_logfile_t *log, ntfs_log_writer_t **out)
{
	ntfs_log_writer_t *w;
	int err;

	*out = NULL;
	if (!log || !log->io.write)
		return -ENOTSUP;
	if (log->major_ver >= 2)
		return -ENOTSUP;	/* v1.1 writer only in Phase 1 */
	if (log->state == NTFS_LOG_EMPTY || !log->ra)
		return -ENOENT;	/* format first */
	if (log->state == NTFS_LOG_CORRUPT || log->state == NTFS_LOG_UNSUPPORTED)
		return -EINVAL;
	if (log->page_size != LW_PAGE_SIZE)
		return -ENOTSUP;	/* writer assumes 4096-byte pages */

	/* Recover the true end first: the restart area may lag the pages. */
	err = lfs_tail_scan(log);
	if (err)
		return err;

	w = calloc(1, sizeof(*w));
	if (!w)
		return -ENOMEM;
	w->log = log;
	w->ra_len = log->ra_len;
	w->ra = malloc(w->ra_len);
	w->page_buf = malloc(log->page_size);
	if (!w->ra || !w->page_buf) {
		free(w->ra);
		free(w->page_buf);
		free(w);
		return -ENOMEM;
	}
	memcpy(w->ra, log->ra, w->ra_len);

	/* Phase 4 step 2: the writer lock (see the struct comment).
	 * Initialised here, after the ra/page_buf allocations, so the
	 * direct-free path above (which runs before it) has no mutex
	 * to destroy; every failure path below frees via
	 * ntfs_log_writer_free(), which destroys it. */
	{
		pthread_mutexattr_t attr;
		bool attr_ok = pthread_mutexattr_init(&attr) == 0;
		int merr = attr_ok ?
			pthread_mutexattr_settype(&attr,
						  PTHREAD_MUTEX_RECURSIVE) : -1;

		if (!merr)
			merr = pthread_mutex_init(&w->lock, &attr);
		if (attr_ok)
			pthread_mutexattr_destroy(&attr);
		if (merr) {
			free(w->ra);
			free(w->page_buf);
			free(w);
			return -ENOMEM;
		}
	}

	/*
	 * Adopt the last checkpoint's tables, so a checkpoint written by
	 * this session does not drop what an earlier session registered.
	 * No checkpoint yet is fine (-ENOENT); a corrupt one refuses the
	 * open rather than writing on top of it.
	 */
	err = lw_adopt_checkpoint(w, log);
	if (err) {
		ntfs_log_writer_free(w);
		return err;
	}

	err = lw_find_client(log, &w->client_idx);
	if (err) {
		ntfs_log_writer_free(w);
		return err;
	}
	{
		uint16_t ca_ofs = lf_get16(w->ra + RA_CLIENT_ARRAY_OFFSET);
		const uint8_t *cr = w->ra + ca_ofs + (size_t)w->client_idx * CR_SIZE;

		w->client_seq = lf_get16(cr + CR_SEQ_NUMBER);
		w->checkpoint_lsn = lf_get64(cr + CR_CLIENT_RESTART_LSN);
		w->checkpointed = w->checkpoint_lsn != 0;
		w->first_lsn = lf_get64(cr + CR_OLDEST_LSN);
		/* Phase 4 step 3: the default is the periodic policy
		 * (NTFS_LOG_CHECKPOINT_EVERY_DEFAULT, 128) — the first
		 * commit always checkpoints, and a commit checkpoints
		 * again once the counter reaches the policy. */
		w->checkpoint_every = NTFS_LOG_CHECKPOINT_EVERY_DEFAULT;
		w->commits_since_checkpoint = 0;
	}
	w->seq = log->seq_num;
	if (!log->current_lsn)
		w->seq = 1;	/* sequence 0 is never written */
	w->prev_lsn = log->last_lsn;
	w->last_lsn = log->last_lsn;
	w->last_len = lf_get32(w->ra + RA_LAST_LSN_DATA_LENGTH);
	w->tail_slot = 2 * log->page_size;

	/*
	 * Reopen a clean (closed) log: put the client back in use and clear
	 * the clean flag, so appends after this point belong to this session.
	 * The restart pages go out now, before any record, so a crash right
	 * after open leaves an open log with no new records — a good state.
	 */
	if (lf_get16(w->ra + RA_CLIENT_IN_USE_LIST) == LFS_NO_CLIENT) {
		lf_put16(w->ra + RA_CLIENT_IN_USE_LIST, w->client_idx);
		lf_put16(w->ra + RA_CLIENT_FREE_LIST, LFS_NO_CLIENT);
		lf_put16(w->ra + RA_FLAGS, lf_get16(w->ra + RA_FLAGS) & ~RESTART_VOLUME_IS_CLEAN);
		err = lw_sync(w);
		if (err) {
			ntfs_log_writer_free(w);
			return err;
		}
	}

	/* Position the append cursor. */
	w->cur_page = log->next_page;
	if (log->reuse_tail) {
		bool torn = false;

		err = lfs_read_page(log, w->cur_page, w->page_buf, &torn);
		if (err || torn) {
			/* The partial page is unreadable: the scan already
			 * truncated the log before it, so start it fresh. */
			lw_page_init(w->page_buf);
			w->off = log->data_off;
		} else {
			w->off = lf_get16(w->page_buf + PG_NEXT_RECORD_OFFSET);
			if (w->off < log->data_off || w->off >= log->page_size) {
				lw_page_init(w->page_buf);
				w->off = log->data_off;
			}
		}
	} else {
		lw_page_init(w->page_buf);
		w->off = log->data_off;
	}
	*out = w;
	return 0;
}

void ntfs_log_writer_free(ntfs_log_writer_t *w)
{
	if (!w)
		return;
	pthread_mutex_destroy(&w->lock);
	lfs_table_free(&w->trtbl);
	lfs_table_free(&w->dptbl);
	lfs_table_free(&w->oatbl);
	free(w->skeys);
	free(w->pend_retire);
	free(w->attr_names);
	free(w->ra);
	free(w->page_buf);
	free(w);
}

/* ---- sync: flush the restart area -------------------------------------- */

/*
 * Write both restart pages from the writer's in-memory restart area.
 * The area is updated last, after the record pages it describes are
 * durable: append() updates the in-memory copy only, sync() writes it.
 * Both pages carry the same LSN, so a crash between the two writes
 * leaves either page as a good state.
 */
/* Internal sync: assumes the writer lock is held (see the struct
 * comment). The public ntfs_log_writer_sync() wraps it. */
static int lw_sync(ntfs_log_writer_t *w)
{
	ntfs_logfile_t *log = w->log;
	uint8_t *page;
	uint32_t ra_ofs = log->ra_ofs;
	int err, i;

	if (w->failed)
		return -EIO;
	lf_put64(w->ra + RA_CURRENT_LSN, w->last_lsn);
	lf_put32(w->ra + RA_LAST_LSN_DATA_LENGTH, w->last_len);
	{
		uint16_t ca_ofs = lf_get16(w->ra + RA_CLIENT_ARRAY_OFFSET);
		uint8_t *cr = w->ra + ca_ofs + (size_t)w->client_idx * CR_SIZE;

		lf_put64(cr + CR_OLDEST_LSN, w->first_lsn);
		lf_put64(cr + CR_CLIENT_RESTART_LSN, w->checkpoint_lsn);
		lf_put16(cr + CR_SEQ_NUMBER, w->client_seq);
	}

	page = malloc(log->page_size);
	if (!page)
		return -ENOMEM;
	for (i = 0; i < 2; i++) {
		lw_restart_page(page, w->ra, ra_ofs, (uint16_t)(0x1000 + i + (log->open_log_count & 0xff)));
		err = lw_write_page(log, (uint32_t)i * log->page_size, page);
		if (err) {
			w->failed = true;
			free(page);
			return err;
		}
	}
	free(page);
	log->current_lsn = w->last_lsn;
	log->last_lsn = w->last_lsn;
	return 0;
}

/* Flush the restart area. Takes the writer lock; the internal
 * lw_sync() (above) is what the append/checkpoint/close paths call
 * with it held. */
int ntfs_log_writer_sync(ntfs_log_writer_t *w)
{
	int err;

	if (!w)
		return -EINVAL;
	pthread_mutex_lock(&w->lock);
	err = lw_sync(w);
	pthread_mutex_unlock(&w->lock);
	return err;
}

/* ---- append ------------------------------------------------------------ */

/*
 * Write the deprotected page image in @w->page_buf to @vbo. When the
 * on-disk page already holds record content, a copy of the NEW image
 * goes to a tail-copy page first (see the file header).
 */
static int lw_flush_page(ntfs_log_writer_t *w, uint32_t vbo)
{
	ntfs_logfile_t *log = w->log;
	uint8_t *disk = malloc(log->page_size);
	int err;

	if (!disk)
		return -ENOMEM;
	err = log->io.read(log->io.ctx, vbo, disk, log->page_size);
	if (!err && lf_get32(disk) == LFS_MAGIC_RCRD) {
		uint8_t *copy = malloc(log->page_size);

		if (!copy) {
			free(disk);
			return -ENOMEM;
		}
		memcpy(copy, w->page_buf, log->page_size);
		/* v1.x tail copies carry the duplicated page's file offset
		 * where last_lsn belongs; the scan only trusts copies that
		 * end a record, which this image does when a record ends
		 * on the page. */
		lf_put64(copy + PG_LAST_LSN, vbo);
		lf_put16(copy + PG_PAGE_COUNT, 1);
		lf_put16(copy + PG_PAGE_POSITION, 1);
		err = lw_write_page(log, w->tail_slot, copy);
		free(copy);
		if (err) {
			free(disk);
			return err;
		}
		w->tail_slot = w->tail_slot == 2 * log->page_size ?
			3 * log->page_size : 2 * log->page_size;
	}
	free(disk);
	if (err)
		return err;
	return lw_write_page(log, vbo, w->page_buf);
}

/* Pages a @total-byte record occupies starting at offset @off. */
static uint32_t lw_pages_for(ntfs_logfile_t *log, uint32_t off, uint32_t total)
{
	uint32_t cap = log->page_size - log->data_off;
	uint32_t left = total, n = 1;

	if (left <= log->page_size - off)
		return 1;
	left -= log->page_size - off;
	while (left > cap) {
		left -= cap;
		n++;
	}
	return n + 1;
}

/* Number of record pages in the log area. */
static uint32_t lw_page_count(ntfs_logfile_t *log)
{
	return (log->l_size - log->first_page) / log->page_size;
}

/* Pages strictly after @page, up to (not including) the oldest live page. */
static uint32_t lw_pages_free(ntfs_log_writer_t *w, uint32_t page)
{
	ntfs_logfile_t *log = w->log;
	uint32_t oldest, p = page, n = 0, total = lw_page_count(log);

	if (!w->first_lsn)
		return total;		/* empty log: everything is free */
	oldest = lfs_lsn_to_vbo(log, w->first_lsn) & ~log->page_mask;
	/* Advance before comparing: when the cursor sits on the oldest
	 * page, every other page is free (the live records are all on
	 * this page, ahead of the cursor). */
	p = lfs_next_page_off(log, p);
	while (p != oldest) {
		n++;
		p = lfs_next_page_off(log, p);
		if (n > total)
			break;		/* cannot happen */
	}
	return n;
}

/* Pages a checkpoint needs: one per non-empty table dump, one for the
 * restart record, one of margin. */
static uint32_t lw_reserve_pages(ntfs_log_writer_t *w)
{
	ntfs_logfile_t *log = w->log;
	uint32_t p = 2;		/* restart record + margin */

	if (w->trtbl.buf && lfs_table_total(&w->trtbl))
		p += lw_pages_for(log, log->data_off, LR_HEADER_SIZE + NR_HEADER_SIZE + 8 + LF_ALIGN8(w->trtbl.bytes));
	if (w->dptbl.buf && lfs_table_total(&w->dptbl))
		p += lw_pages_for(log, log->data_off, LR_HEADER_SIZE + NR_HEADER_SIZE + 8 + LF_ALIGN8(w->dptbl.bytes));
	if (w->attr_names_len)
		p += lw_pages_for(log, log->data_off, LR_HEADER_SIZE + NR_HEADER_SIZE + 8 + LF_ALIGN8(w->attr_names_len));
	if (w->oatbl.buf && lfs_table_total(&w->oatbl))
		p += lw_pages_for(log, log->data_off, LR_HEADER_SIZE + NR_HEADER_SIZE + 8 + LF_ALIGN8(w->oatbl.bytes));
	return p;
}

/* Internal append: assumes the writer lock is held (see the struct
 * comment). The public ntfs_log_writer_append() wraps it. */
static int lw_append(ntfs_log_writer_t *w, uint32_t record_type, uint32_t transaction_id,
		     uint64_t undo_next_lsn, const void *data, uint32_t data_len,
		     uint64_t *lsn_out)
{
	ntfs_logfile_t *log = w->log;
	uint8_t *stage;
	uint32_t total, left, pos, room, n;
	uint64_t lsn, seq = w->seq;
	uint32_t page = w->cur_page;
	uint32_t off = w->off;
	bool multi;
	int err;

	if (w->failed)
		return -EIO;
	if (w->closed)
		return -EINVAL;	/* clean close done: reopen to write more */
	if (record_type != LFS_RECORD_TYPE_CLIENT && record_type != LFS_RECORD_TYPE_CLIENT_RESTART)
		return -EINVAL;
	if (!data && data_len)
		return -EINVAL;
	if (data_len > 0x00ffffffu)
		return -EINVAL;
	total = LR_HEADER_SIZE + data_len;
	/* The record must fit in the log area with a page to spare, and must
	 * not wrap without a checkpoint (see the file header). */
	if ((uint64_t)total > (uint64_t)(log->l_size - log->first_page) - log->page_size)
		return -ENOSPC;
	if (off + LR_HEADER_SIZE > log->page_size) {
		page = lfs_next_page_off(log, page);
		if (page == log->first_page)
			seq++;
		off = log->data_off;
	}
	/* Pre-check the wrap and the checkpoint reserve with the adjusted
	 * start: a refused append writes nothing (the layout below only
	 * runs after this passes). The wrap is refused even with a
	 * checkpoint until the wrap commit advances first_lsn past
	 * overwritten pages; the reserve keeps a checkpoint emittable. */
	{
		uint32_t need = lw_pages_for(log, off, total);
		uint32_t free_after = lw_pages_free(w, page);

		if (need - 1 > free_after)
			return -ENOSPC;
		if (!w->in_checkpoint && !w->in_retire &&
		    free_after - (need - 1) < lw_reserve_pages(w))
			return -ENOSPC;
	}
	multi = off + total > log->page_size;

	stage = malloc(total);
	if (!stage)
		return -ENOMEM;
	lsn = lfs_vbo_to_lsn(log, page + off, seq);
	memset(stage, 0, LR_HEADER_SIZE);
	lf_put64(stage + LR_THIS_LSN, lsn);
	lf_put64(stage + LR_CLIENT_PREV_LSN, w->prev_lsn);
	lf_put64(stage + LR_CLIENT_UNDO_NEXT_LSN, undo_next_lsn);
	lf_put32(stage + LR_CLIENT_DATA_LENGTH, data_len);
	lf_put16(stage + LR_CLIENT_SEQ_NUMBER, w->client_seq);
	lf_put16(stage + LR_CLIENT_INDEX, w->client_idx);
	lf_put32(stage + LR_RECORD_TYPE, record_type);
	lf_put32(stage + LR_TRANSACTION_ID, transaction_id);
	lf_put16(stage + LR_FLAGS, multi ? LFS_RECORD_MULTI_PAGE : 0);
	if (data_len)
		memcpy(stage + LR_HEADER_SIZE, data, data_len);

	/* Lay the staged record out page by page, flushing as we go. */
	left = total;
	pos = off;
	for (;;) {
		room = log->page_size - pos;
		n = left < room ? left : room;
		memcpy(w->page_buf + pos, stage + (total - left), n);
		/* Every page the record touches carries its lsn as last_lsn. */
		lf_put64(w->page_buf + PG_LAST_LSN, lsn);
		pos += n;
		left -= n;
		if (!left) {
			uint32_t end = LF_ALIGN8(pos);

			lf_put32(w->page_buf + PG_FLAGS, LFS_PAGE_LOG_RECORD_END);
			lf_put64(w->page_buf + PG_LAST_END_LSN, lsn);
			lf_put16(w->page_buf + PG_NEXT_RECORD_OFFSET,
				 (uint16_t)(end > log->page_size ? log->page_size : end));
			err = lw_flush_page(w, page);
			if (err)
				break;
			w->cur_page = page;
			w->off = end > log->page_size ? log->page_size : end;
			break;
		}
		/* The record continues: this page is full, so the next record
		 * starts on the following page — but an earlier record may
		 * already have ended on this page, and its end marker must
		 * survive: the reader checks PG_FLAGS/LAST_END_LSN when it
		 * finishes reading that (multi-page) record. Only clear the
		 * flag when no record has ended here yet. */
		if (!(lf_get32(w->page_buf + PG_FLAGS) & LFS_PAGE_LOG_RECORD_END))
			lf_put32(w->page_buf + PG_FLAGS, 0);
		lf_put16(w->page_buf + PG_NEXT_RECORD_OFFSET, (uint16_t)log->page_size);
		err = lw_flush_page(w, page);
		if (err)
			break;
		page = lfs_next_page_off(log, page);
		if (page == log->first_page)
			seq++;
		lw_page_init(w->page_buf);
		pos = log->data_off;
	}
	free(stage);
	if (err) {
		w->failed = true;
		return err;
	}
	w->seq = seq;
	{
		bool first = w->last_lsn == 0;

		w->prev_lsn = lsn;
		w->last_lsn = lsn;
		w->last_len = data_len;
		if (!w->first_lsn)
			w->first_lsn = lsn;
		log->current_lsn = lsn;
		log->last_lsn = lsn;
		if (first) {
			/* Establish "current_lsn == 0 iff no records":
			 * the scan cannot recover records the restart area
			 * never heard of (see the file header). */
			err = lw_sync(w);
			if (err)
				return err;
		}
	}
	if (lsn_out)
		*lsn_out = lsn;
	return 0;
}

/* Append one record. Takes the writer lock; the internal lw_append()
 * (above) is what the checkpoint/commit paths call with it held. */
int ntfs_log_writer_append(ntfs_log_writer_t *w, uint32_t record_type, uint32_t transaction_id,
			   uint64_t undo_next_lsn, const void *data, uint32_t data_len,
			   uint64_t *lsn_out)
{
	int err;

	if (!w)
		return -EINVAL;
	pthread_mutex_lock(&w->lock);
	err = lw_append(w, record_type, transaction_id, undo_next_lsn,
			data, data_len, lsn_out);
	pthread_mutex_unlock(&w->lock);
	return err;
}

/* ---- open-attribute registration --------------------------------------- */

/*
 * Register an open attribute in the writer's in-memory table. Phase 2
 * calls this when a transaction opens an attribute; the checkpoint
 * dumps the table, so the attribute survives a crash and a reopen.
 * The name, if any, is appended to the attribute-names blob with the
 * entry's table offset, which is how the reader pairs names to
 * entries. Returns the entry's table offset in *attr_id_out.
 */
/*
 * Find the name for an open-attribute table entry, if it has one.
 * The names blob is a sequence of (entry offset, byte length, UTF-16LE
 * bytes) records, terminated by a zero entry — the same scan
 * txn_append_open_records uses. Returns the name pointer (into the
 * blob) and its byte length, or NULL/0 when the entry is unnamed.
 */
static const uint16_t *oatbl_name_for(ntfs_log_writer_t *w, uint32_t off,
				      uint16_t *name_bytes_out)
{
	uint32_t p = 0;

	while (p + AN_NAME <= w->attr_names_len) {
		uint16_t eo = lf_get16(w->attr_names + p + AN_OFFSET);
		uint16_t nb = lf_get16(w->attr_names + p + AN_NAME_BYTES);

		/* G51: a zero entry is alignment padding (or a terminator)
		 * left by an older writer's dump/load round-trip; names
		 * stored after it are still live, so skip it instead of
		 * treating it as the end of the blob. A zero offset with a
		 * nonzero length is corrupt, not padding: stop there. */
		if (!eo && !nb) {
			p += AN_NAME;
			continue;
		}
		if (!eo || p + AN_NAME + nb > w->attr_names_len)
			break;
		if (eo == off) {
			*name_bytes_out = nb;
			return (const uint16_t *)(w->attr_names + p + AN_NAME);
		}
		p += AN_NAME + nb;
	}
	*name_bytes_out = 0;
	return NULL;
}

int ntfs_log_writer_open_attr(ntfs_log_writer_t *w, uint32_t type,
			      uint64_t mft_no, uint16_t mft_seq,
			      const uint16_t *name, uint16_t name_len,
			      uint32_t *attr_id_out)
{
	uint8_t *e;
	uint32_t off;
	int err = 0;

	if (!w)
		return -EINVAL;
	pthread_mutex_lock(&w->lock);
	if (w->failed) {
		err = -EIO;
		goto out;
	}
	if (w->closed) {
		err = -EINVAL;
		goto out;
	}
	if (!w->oatbl.buf) {
		err = lfs_table_init(&w->oatbl, OA1_SIZE, 16);
		if (err)
			goto out;
	}
	/* Dedup (round 53): return the existing entry when the same
	 * attribute is already open, instead of allocating a fresh
	 * one. Without this, every create in an allocation-indexed
	 * directory opened the same $INDEX_ALLOCATION again, and the
	 * table grew one entry per create; the checkpoint dumps the
	 * whole table, so the log filled up and creates started
	 * failing -ENOSPC with clusters still free (test_names_wall:
	 * 99 names, 301 clusters free). The entry carries only type,
	 * file ref and name — the runs are resolved by replay from
	 * the on-disk record — so sharing it across transactions is
	 * safe, and OPEN_RECORD_LSN is informational only. */
	{
		uint64_t want_ref = (mft_no & 0xffffffffffffull) |
				    ((uint64_t)mft_seq << 48);
		uint8_t *e2 = NULL;

		while ((e2 = lfs_table_next(&w->oatbl, e2))) {
			const uint16_t *en;
			uint16_t enb;

			if (lf_get32(e2 + OA1_TYPE) != type)
				continue;
			if (lf_get64(e2 + OA1_FILE_REF) != want_ref)
				continue;
			en = oatbl_name_for(w, lfs_table_off(&w->oatbl, e2),
					    &enb);
			if (name_len) {
				if (!en || enb != (uint16_t)(name_len * 2) ||
				    memcmp(en, name, (size_t)name_len * 2) != 0)
					continue;
			} else if (en) {
				continue;
			}
			if (attr_id_out)
				*attr_id_out = lfs_table_off(&w->oatbl, e2);
			goto out;
		}
	}
	e = lfs_table_alloc(&w->oatbl);
	if (!e) {
		err = -ENOMEM;
		goto out;
	}
	off = lfs_table_off(&w->oatbl, e);
	lf_put32(e + OA1_TYPE, type);
	lf_put64(e + OA1_FILE_REF,
		 (mft_no & 0xffffffffffffull) | ((uint64_t)mft_seq << 48));
	lf_put64(e + OA1_OPEN_RECORD_LSN, w->last_lsn);
	if (name_len) {
		uint32_t need = w->attr_names_len + 4 + (uint32_t)name_len * 2;
		uint8_t *nb = w->attr_names;

		if (need > w->attr_names_cap) {
			uint32_t cap = w->attr_names_cap ? w->attr_names_cap : 64;

			while (cap < need)
				cap *= 2;
			nb = realloc(w->attr_names, cap);
			if (!nb) {
				err = -ENOMEM;
				goto out;
			}
			w->attr_names = nb;
			w->attr_names_cap = cap;
		}
		lf_put16(w->attr_names + w->attr_names_len, (uint16_t)off);
		lf_put16(w->attr_names + w->attr_names_len + 2, (uint16_t)(name_len * 2));
		memcpy(w->attr_names + w->attr_names_len + 4, name, (size_t)name_len * 2);
		w->attr_names_len = need;
	}
	if (attr_id_out)
		*attr_id_out = off;
out:
	pthread_mutex_unlock(&w->lock);
	return err;
}

/* Round 63, F23: set the OA1 entry's BYTES_PER_INDEX field. See
 * the ntfs_logfile.h declaration for why the replay needs it. */
int ntfs_log_writer_set_bytes_per_index(ntfs_log_writer_t *w,
					uint32_t attr_id, uint32_t bytes)
{
	uint8_t *e;
	int err = 0;

	if (!w)
		return -EINVAL;
	pthread_mutex_lock(&w->lock);
	if (w->failed) {
		err = -EIO;
		goto out;
	}
	if (w->closed) {
		err = -EINVAL;
		goto out;
	}
	if (!w->oatbl.buf || !lfs_table_entry_ok(&w->oatbl, attr_id)) {
		err = -EINVAL;
		goto out;
	}
	e = w->oatbl.buf + attr_id;
	lf_put32(e + OA1_BYTES_PER_INDEX, bytes);
out:
	pthread_mutex_unlock(&w->lock);
	return err;
}

/* ---- checkpoint emission ----------------------------------------------- */

/*
 * Append one restart table as a client record with a dump opcode.
 * The redo payload is the table bytes; there is no undo. The record
 * uses transaction id 0x18 (the first transaction-table entry): the
 * replay analysis pass allocates an entry for every client record's
 * tid, and tid 0 is rejected, so a dump must not use it.
 */
static int lw_dump_table(ntfs_log_writer_t *w, uint16_t op,
			 const uint8_t *data, uint32_t len, uint64_t *lsn_out)
{
	uint32_t hdr = NR_HEADER_SIZE + 8;	/* lcns = 0 */
	uint32_t total = hdr + LF_ALIGN8(len);
	uint8_t *cdata;
	int err;

	if (len > 0xffff)
		return -E2BIG;
	cdata = malloc(total);
	if (!cdata)
		return -ENOMEM;
	memset(cdata, 0, total);
	lf_put16(cdata + NR_REDO_OP, op);
	lf_put16(cdata + NR_UNDO_OP, LOP_Noop);
	lf_put16(cdata + NR_REDO_OFFSET, (uint16_t)hdr);
	lf_put16(cdata + NR_REDO_LENGTH, (uint16_t)len);
	lf_put16(cdata + NR_UNDO_OFFSET, (uint16_t)total);
	lf_put16(cdata + NR_UNDO_LENGTH, 0);
	memcpy(cdata + hdr, data, len);
	err = lw_append(w, LFS_RECORD_TYPE_CLIENT, 0x18, 0,
				     cdata, total, lsn_out);
	free(cdata);
	return err;
}

/*
 * Emit a checkpoint: dump each non-empty restart table, then an
 * NTFS_RESTART record naming them, then sync the restart area so the
 * new checkpoint is referenced before any later wrap can destroy the
 * checkpoint it supersedes.
 *
 * The checkpoint's start_of_checkpoint is the first dump's LSN (or 0,
 * which the reader takes as the restart record's own LSN, when every
 * table is empty). Records before it become dispensable: the tables
 * carry the state, and the oldest live LSN advances to it — which is
 * what makes wraps possible: append() may use only the free pages,
 * and before any checkpoint the oldest record sits on the first page,
 * so no wrap fits. An active transaction's first record is never
 * passed over (Phase 2 populates the transaction table; none exist
 * yet).
 *
 * Crash contract: every dump and the restart record are appended
 * synchronously, and the final sync is part of the call, so a crash
 * at any instant leaves either the old checkpoint (restart area
 * still points at it, its pages intact) or the new one (restart area
 * updated, dumps durable). A crash mid-checkpoint leaves a partial
 * checkpoint that is never referenced — the reader loads the old one.
 */
/* Forward declaration: defined in the flush-notification section. */
static int lw_flush_pending_retire(ntfs_log_writer_t *w,
				   bool barrier_done);

static int lw_checkpoint_inner(ntfs_log_writer_t *w, uint64_t *lsn_out)
{
	uint64_t oa_lsn = 0, an_lsn = 0, dp_lsn = 0, tr_lsn = 0;
	uint32_t oa_len = 0, an_len = 0, dp_len = 0, tr_len = 0;
	uint64_t first_dump = 0, rlsn;
	uint8_t crst[CRST_SIZE];
	uint8_t *e;
	int err;

	/* Round 283: flush queued retirements before the dumps,
	 * so the dirty-page dump omits the retired entries and
	 * first_lsn can advance past them — after the barrier
	 * that makes their pages durable. Best-effort: a failed
	 * barrier or refused append keeps the entries (first_lsn
	 * simply does not advance past them) and the checkpoint
	 * proceeds; only a failed writer stops it. */
	(void)lw_flush_pending_retire(w, false);
	if (w->failed)
		return -EIO;
	if (w->trtbl.buf && lfs_table_total(&w->trtbl)) {
		err = lw_dump_table(w, LOP_TransactionTableDump,
				    w->trtbl.buf, w->trtbl.bytes, &tr_lsn);
		if (err)
			return err;
		tr_len = w->trtbl.bytes;
		if (!first_dump)
			first_dump = tr_lsn;
	}
	if (w->dptbl.buf && lfs_table_total(&w->dptbl)) {
		err = lw_dump_table(w, LOP_DirtyPageTableDump,
				    w->dptbl.buf, w->dptbl.bytes, &dp_lsn);
		if (err)
			return err;
		dp_len = w->dptbl.bytes;
		if (!first_dump)
			first_dump = dp_lsn;
	}
	if (w->attr_names_len) {
		err = lw_dump_table(w, LOP_AttributeNamesDump,
				    w->attr_names, w->attr_names_len, &an_lsn);
		if (err)
			return err;
		an_len = w->attr_names_len;
		if (!first_dump)
			first_dump = an_lsn;
	}
	if (w->oatbl.buf && lfs_table_total(&w->oatbl)) {
		err = lw_dump_table(w, LOP_OpenAttributeTableDump,
				    w->oatbl.buf, w->oatbl.bytes, &oa_lsn);
		if (err)
			return err;
		oa_len = w->oatbl.bytes;
		if (!first_dump)
			first_dump = oa_lsn;
	}

	memset(crst, 0, sizeof(crst));
	lf_put32(crst + CRST_MAJOR_VER, 1);
	lf_put32(crst + CRST_MINOR_VER, 1);
	lf_put64(crst + CRST_START_OF_CHECKPOINT, first_dump);
	lf_put64(crst + CRST_OPEN_ATTR_TABLE_LSN, oa_lsn);
	lf_put32(crst + CRST_OPEN_ATTR_TABLE_LEN, oa_len);
	lf_put64(crst + CRST_ATTR_NAMES_LSN, an_lsn);
	lf_put32(crst + CRST_ATTR_NAMES_LEN, an_len);
	lf_put64(crst + CRST_DIRTY_PAGE_TABLE_LSN, dp_lsn);
	lf_put32(crst + CRST_DIRTY_PAGE_TABLE_LEN, dp_len);
	lf_put64(crst + CRST_TRANSACTION_TABLE_LSN, tr_lsn);
	lf_put32(crst + CRST_TRANSACTION_TABLE_LEN, tr_len);
	err = lw_append(w, LFS_RECORD_TYPE_CLIENT_RESTART, 0, 0,
				     crst, sizeof(crst), &rlsn);
	if (err)
		return err;

	w->checkpoint_lsn = rlsn;
	w->checkpointed = true;
	w->first_lsn = first_dump ? first_dump : rlsn;
	/* The restart area's oldest LSN is the oldest record still
	 * needed. The checkpoint's own dumps are the floor, but a
	 * transaction's records and a dirty page's records stay needed
	 * until the transaction is forgotten AND its pages are flushed
	 * to the volume — the redo pass reads them through
	 * lfs_read_record, which refuses anything before oldest. The
	 * earlier form only kept active/prepared transactions, so a
	 * committed transaction's records (still referenced by its
	 * dirty pages) fell outside [oldest, last] and replay could
	 * never redo them. */
	e = NULL;
	while ((e = lfs_table_next(&w->trtbl, e))) {
		uint64_t fl = lf_get64(e + TR_FIRST_LSN);

		if (fl && fl < w->first_lsn)
			w->first_lsn = fl;
	}
	e = NULL;
	while ((e = lfs_table_next(&w->dptbl, e))) {
		uint64_t ol = lf_get64(e + DP1_OLDEST_LSN);

		if (ol && ol < w->first_lsn)
			w->first_lsn = ol;
	}
	err = lw_sync(w);
	if (err)
		return err;
	if (lsn_out)
		*lsn_out = rlsn;
	return 0;
}

int ntfs_log_writer_checkpoint(ntfs_log_writer_t *w, uint64_t *lsn_out)
{
	int err;

	if (!w)
		return -EINVAL;
	pthread_mutex_lock(&w->lock);
	if (w->failed) {
		pthread_mutex_unlock(&w->lock);
		return -EIO;
	}
	if (w->closed) {
		pthread_mutex_unlock(&w->lock);
		return -EINVAL;
	}
	w->in_checkpoint = true;
	err = lw_checkpoint_inner(w, lsn_out);
	w->in_checkpoint = false;
	if (!err)
		w->commits_since_checkpoint = 0;
	pthread_mutex_unlock(&w->lock);
	return err;
}

uint32_t ntfs_log_writer_free_pages(ntfs_log_writer_t *w)
{
	uint32_t n;

	if (!w)
		return 0;
	pthread_mutex_lock(&w->lock);
	if (w->failed || w->closed || !w->log) {
		pthread_mutex_unlock(&w->lock);
		return 0;
	}
	n = lw_pages_free(w, w->cur_page);
	pthread_mutex_unlock(&w->lock);
	return n;
}

/* Round 144: free pages a flush-on-pressure must see before it starts,
 * or the flush deadlocks the log it is trying to free. A flush
 * (sync + checkpoint) consumes log space twice: once for the
 * DeleteDirtyClusters record per flushed dirty page (one record per
 * dirty-page-table entry, ~100 bytes each — LR_HEADER 48 + NR_HEADER
 * 32 + 16 bytes of ranges — costed here at 256 bytes, 2.5x), and
 * once for the checkpoint dump of the tables (lw_reserve_pages,
 * which itself grows with the dirty-page table). The old fixed
 * 32-page trigger left no room for either once the table grew: on a
 * 1024 MB image the table reached ~800 entries, the retirement
 * burst plus the dump needed ~33 pages against 31 free, the
 * retirements of the oldest entries were refused, first_lsn stayed
 * pinned at the oldest $MFT:$DATA page, the checkpoint freed
 * nothing, and every later create failed -ENOSPC with 96% of
 * clusters free (probe_r144a: stall at k=6257, free_after=12 vs
 * reserve=13). The headroom scales with the table, so the flush
 * always has room to complete; the fixed 32-page floor still
 * governs small tables. Takes the writer lock. */
uint32_t ntfs_log_writer_flush_headroom_pages(ntfs_log_writer_t *w)
{
	uint32_t dpt_total, ddc_pages, headroom;

	if (!w)
		return 0;
	pthread_mutex_lock(&w->lock);
	if (w->failed || w->closed || !w->log) {
		pthread_mutex_unlock(&w->lock);
		return 0;
	}
	dpt_total = w->dptbl.buf ? lfs_table_total(&w->dptbl) : 0;
	ddc_pages = (dpt_total * 256u + w->log->page_size - 1) /
		w->log->page_size;
	headroom = lw_reserve_pages(w) + ddc_pages + 2;
	pthread_mutex_unlock(&w->lock);
	return headroom;
}

/* Phase 4 step 1: how often a commit carries a checkpoint. The default
 * is 1 (every commit, the Phase 2 behaviour); the design (§4.3) starts
 * the periodic policy at 128 once the driver flips it. 0 clamps to 1:
 * a checkpoint is what makes the log replayable at all (a log with no
 * checkpoint replays nothing), so "never checkpoint" is not a policy.
 * The first commit always checkpoints regardless of this setting (see
 * ntfs_log_txn_commit), so a fresh log always gains one. */
int ntfs_log_writer_set_checkpoint_every(ntfs_log_writer_t *w, uint32_t n)
{
	if (!w)
		return -EINVAL;
	pthread_mutex_lock(&w->lock);
	if (w->closed) {
		pthread_mutex_unlock(&w->lock);
		return -EINVAL;
	}
	w->checkpoint_every = n ? n : 1;
	pthread_mutex_unlock(&w->lock);
	return 0;
}

/* ---- flush notification (Phase 4 step 2) ------------------------------ */

/* Forward declaration: defined in the transactions section below. */
static int txn_build_crec(uint16_t redo_op, uint16_t undo_op,
			  uint32_t target_attr, uint16_t lcns,
			  uint16_t record_off, uint16_t attr_off,
			  uint16_t cluster_off, uint64_t target_vcn,
			  const uint64_t *page_lcns, const void *redo,
			  uint16_t redo_len, const void *undo, uint16_t undo_len,
			  uint8_t **out, uint32_t *out_len);

/*
 * Round 283: deferred retirement queue. A DeleteDirtyClusters
 * record is a log truncation point for every page class, not
 * just bitmaps: if it survives a crash/disconnect while the
 * retired page's bytes are lost or reordered in a volatile
 * device cache, replay skips the redo that page needed and the
 * stale page stands (measured for bitmaps in round 280; the
 * same skip tears $MFT record pages, index blocks and
 * UpdateNonresidentValue metadata — the checkpoint's first_lsn
 * advance only publishes a retirement, so ordering the
 * retirement orders the advance too). The barrier that makes
 * retirement safe is a device flush, and paying it per flush
 * notification is prohibitive (journal-1 measurement: 38,818
 * matched notifications, 3,961 of them bitmap, 576
 * checkpoints). Notifications therefore queue their ranges;
 * the queue flushes — one barrier, then the records, then the
 * slot zeroing — at the next checkpoint, or early once it
 * holds LW_PEND_RETIRE_MAX ranges. Retirement stays
 * best-effort: a failed barrier or refused append keeps the
 * queue (and the table entries) for a later retry, and a
 * crash before the flush simply redoes the pages.
 *
 * A page re-dirtied after its notification must not be retired
 * by the queued range: staging cancels the page's clusters
 * from the queue (txn_dirty_page). Cancellation is by LCN, so
 * it also covers a cluster re-staged under a different entry.
 * All queue helpers assume the writer lock is held.
 */
#define LW_PEND_RETIRE_MAX 2048u
/* One DeleteDirtyClusters record per queued range, as prompt
 * retirement appended one per notification: the barrier is the
 * cost being amortised, not the records, and keeping the record
 * composition unchanged keeps every exact-walk pin meaningful. */
#define LW_RETIRE_CHUNK 1u

static int lw_pend_retire_reserve(ntfs_log_writer_t *w, uint32_t extra)
{
	uint32_t cap;
	struct ntfs_log_range *p;

	if (w->npend_retire + extra <= w->pend_retire_cap)
		return 0;
	cap = w->pend_retire_cap ? w->pend_retire_cap : 64;
	while (cap < w->npend_retire + extra)
		cap *= 2;
	p = realloc(w->pend_retire, (size_t)cap * sizeof(*p));
	if (!p)
		return -ENOMEM;
	w->pend_retire = p;
	w->pend_retire_cap = cap;
	return 0;
}

static int lw_pend_retire_add(ntfs_log_writer_t *w, uint64_t lcn,
			      uint64_t len)
{
	if (!len)
		return 0;
	/* No merging: one queued range per notification range, so
	 * the flush appends the same DeleteDirtyClusters records
	 * prompt retirement did (see LW_RETIRE_CHUNK). Overlap
	 * cannot accumulate: a notification overlapping the queue
	 * flushes it first (second-notify rule in
	 * ntfs_log_writer_delete_dirty_clusters). */
	if (lw_pend_retire_reserve(w, 1))
		return -ENOMEM;
	w->pend_retire[w->npend_retire].lcn = lcn;
	w->pend_retire[w->npend_retire].len = len;
	w->npend_retire++;
	return 0;
}

/* Remove one cluster from the queue (staging re-dirtied it).
 * Losing the rest of a split range to an allocation failure is
 * safe: those clusters simply stay unretired. */
static void lw_pend_retire_cancel(ntfs_log_writer_t *w, uint64_t lcn)
{
	uint32_t i;

	for (i = 0; i < w->npend_retire; i++) {
		uint64_t s = w->pend_retire[i].lcn;
		uint64_t e = s + w->pend_retire[i].len;

		if (lcn < s || lcn >= e)
			continue;
		if (e - s == 1) {
			w->pend_retire[i] =
				w->pend_retire[--w->npend_retire];
		} else if (lcn == s) {
			w->pend_retire[i].lcn = s + 1;
			w->pend_retire[i].len--;
		} else if (lcn == e - 1) {
			w->pend_retire[i].len--;
		} else if (!lw_pend_retire_reserve(w, 1)) {
			w->pend_retire[i].len = lcn - s;
			w->pend_retire[w->npend_retire].lcn = lcn + 1;
			w->pend_retire[w->npend_retire].len = e - lcn - 1;
			w->npend_retire++;
		} else {
			w->pend_retire[i] =
				w->pend_retire[--w->npend_retire];
		}
		return;
	}
}

/* Zero the slots @ranges cover and drop entries that become
 * all-zero. The retirement record must already be appended. */
static void lw_zero_retired(ntfs_log_writer_t *w,
			    const struct ntfs_log_range *ranges,
			    uint32_t nranges)
{
	uint8_t *e;
	uint32_t i;

	e = NULL;
	while ((e = lfs_table_next(&w->dptbl, e))) {
		uint32_t cnt = lf_get32(e + DP1_LCNS_FOLLOW), j;

		for (j = 0; j < cnt; j++) {
			uint64_t l = lf_get64(e + DP1_PAGE_LCNS + 8 * j);

			if (!l)
				continue;
			for (i = 0; i < nranges; i++) {
				if (l >= ranges[i].lcn &&
				    l < ranges[i].lcn + ranges[i].len) {
					lf_put64(e + DP1_PAGE_LCNS + 8 * j, 0);
					break;
				}
			}
		}
	}
	e = NULL;
	while ((e = lfs_table_next(&w->dptbl, e))) {
		uint32_t cnt = lf_get32(e + DP1_LCNS_FOLLOW), j;
		bool empty = true;

		for (j = 0; j < cnt; j++) {
			if (lf_get64(e + DP1_PAGE_LCNS + 8 * j)) {
				empty = false;
				break;
			}
		}
		if (empty)
			lfs_table_free_idx(&w->dptbl,
					   lfs_table_off(&w->dptbl, e));
	}
}

/* Append one DeleteDirtyClusters record for @ranges and zero
 * the slots it retires. tid 0x18 is the log-client bookkeeping
 * tid the table dumps use; the record names no transaction.
 * Reserve-exempt like a checkpoint append (round 144): it is
 * what lets the next checkpoint advance first_lsn. A refused
 * append writes nothing and leaves the table untouched. */
static int lw_append_retire(ntfs_log_writer_t *w,
			    const struct ntfs_log_range *ranges,
			    uint32_t nranges)
{
	uint8_t *payload, *c;
	uint32_t i, n;
	int err;

	payload = malloc((size_t)nranges * LR_RANGE_SIZE);
	if (!payload)
		return -ENOMEM;
	for (i = 0; i < nranges; i++) {
		lf_put64(payload + (size_t)i * LR_RANGE_SIZE, ranges[i].lcn);
		lf_put64(payload + (size_t)i * LR_RANGE_SIZE + 8,
			 ranges[i].len);
	}
	err = txn_build_crec(LOP_DeleteDirtyClusters, LOP_Noop, 0, 0, 0, 0,
			     0, 0, NULL, payload,
			     (uint16_t)(nranges * LR_RANGE_SIZE),
			     NULL, 0, &c, &n);
	free(payload);
	if (err)
		return err;
	w->in_retire = true;
	err = lw_append(w, LFS_RECORD_TYPE_CLIENT, 0x18, 0, c, n, NULL);
	w->in_retire = false;
	free(c);
	if (err)
		return err;
	lw_zero_retired(w, ranges, nranges);
	return 0;
}

/*
 * Flush the pending retirement queue: one device barrier, then
 * the DeleteDirtyClusters records, zeroing slots per appended
 * chunk. The barrier makes every queued page durable before
 * any retirement record can survive a crash, for all page
 * classes (round 283; round 280 paid it for bitmaps only).
 * A failed barrier appends nothing and keeps the queue; a
 * refused append keeps the unappended remainder. Either way
 * the table entries stay and a later flush retries.
 */
static int lw_flush_pending_retire(ntfs_log_writer_t *w, bool barrier_done)
{
	int err;

	if (!w->npend_retire)
		return 0;
	if (!barrier_done && w->log->io.flush) {
		err = w->log->io.flush(w->log->io.ctx);
		if (err)
			return err;
	}
	while (w->npend_retire) {
		uint32_t chunk = w->npend_retire < LW_RETIRE_CHUNK ?
			w->npend_retire : LW_RETIRE_CHUNK;

		err = lw_append_retire(w, w->pend_retire, chunk);
		if (err)
			return err;
		w->npend_retire -= chunk;
		memmove(w->pend_retire, w->pend_retire + chunk,
			(size_t)w->npend_retire * sizeof(*w->pend_retire));
	}
	return 0;
}

/*
 * Retire dirty pages whose clusters reached the volume (docs/
 * JOURNAL-DESIGN.md §4.3 step 2). Round 283: the notification
 * only queues its ranges (see the deferred-retirement comment
 * above); the DeleteDirtyClusters record, the device barrier
 * before it and the slot zeroing happen when the queue flushes
 * at the next checkpoint, or early once the queue is full.
 * Retirement is best-effort; correctness never depends on it
 * (an unretired entry only costs log space, and a crash before
 * the flush redoes the page). When no slot matches, nothing is
 * queued and 0 is returned, so the driver may call it without
 * first consulting the table and a stale or duplicate
 * notification is harmless. A queue-full flush can return the
 * barrier's or append's error; the queue is kept for a retry.
 *
 * Caller contract: the ranges are the clusters of one synchronous
 * write that has completed, and a range's lcn + len does not
 * overflow. The call runs under the folio lock for the flushed
 * page, so no mutation of that page can interleave between the
 * write and this call; any later mutation re-stages the page,
 * which cancels its clusters from the queue, so the zeroing can
 * only ever retire changes already on the volume.
 * Takes only the writer lock, never log_txn_lock.
 */
int ntfs_log_writer_delete_dirty_clusters(ntfs_log_writer_t *w,
					  const struct ntfs_log_range *ranges,
					  uint32_t nranges,
					  bool dedupe_queued)
{
	uint32_t i;
	bool any = false;
	uint8_t *e;
	int err = 0;

	if (!w || !ranges || !nranges || nranges > 0xffffu / LR_RANGE_SIZE)
		return -EINVAL;
	pthread_mutex_lock(&w->lock);
	if (w->failed || w->closed) {
		err = w->failed ? -EIO : -EINVAL;
		goto out;
	}
	/* A cluster already queued is being notified again: the
	 * page was re-dirtied (unjournaled — staging would have
	 * cancelled the queue entry) and written back since the
	 * first notification. Flush the queue first, so the
	 * retirement of the earlier state is durable before this
	 * writeback's state can be torn against it by replay
	 * redoing the earlier records onto it (the SetBits
	 * resurrection shape: an unjournaled clear landing after
	 * a queued retirement). Round 299: @dedupe_queued skips
	 * the flush for page classes whose records redo
	 * idempotently onto the newest durable bytes — an index
	 * block is notified by its folio writeback and again by
	 * the filename sync's synchronous write in the same sync,
	 * and flushing between them costs a device barrier per
	 * metadata sync for no ordering gain: the queued
	 * retirement still appends behind the queue's barrier,
	 * after both writes are durable. */
	if (!dedupe_queued) {
		uint32_t k;
		bool again = false;

		for (k = 0; k < w->npend_retire && !again; k++) {
			uint64_t s = w->pend_retire[k].lcn;
			uint64_t e = s + w->pend_retire[k].len;

			for (i = 0; i < nranges; i++) {
				if (ranges[i].lcn < e &&
				    s < ranges[i].lcn + ranges[i].len) {
					again = true;
					break;
				}
			}
		}
		if (again) {
			err = lw_flush_pending_retire(w, false);
			if (err)
				goto out;
		}
	}
	/* Does any slot match? Unmatched ranges are not queued:
	 * a queued range zeroes by LCN at flush time, and only
	 * staging cancellation protects a cluster staged later —
	 * queueing ranges that match nothing today would rely on
	 * that alone. */
	e = NULL;
	while ((e = lfs_table_next(&w->dptbl, e)) && !any) {
		uint32_t cnt = lf_get32(e + DP1_LCNS_FOLLOW), j;

		for (j = 0; j < cnt && !any; j++) {
			uint64_t l = lf_get64(e + DP1_PAGE_LCNS + 8 * j);

			if (!l)
				continue;
			for (i = 0; i < nranges; i++) {
				if (l >= ranges[i].lcn &&
				    l < ranges[i].lcn + ranges[i].len) {
					any = true;
					break;
				}
			}
		}
	}
	if (!any)
		goto out;
	for (i = 0; i < nranges; i++) {
		if (dedupe_queued) {
			uint32_t k;
			bool queued = false;

			for (k = 0; k < w->npend_retire; k++) {
				uint64_t s = w->pend_retire[k].lcn;
				uint64_t e = s + w->pend_retire[k].len;

				if (ranges[i].lcn < e &&
				    s < ranges[i].lcn + ranges[i].len) {
					queued = true;
					break;
				}
			}
			if (queued)
				continue;
		}
		err = lw_pend_retire_add(w, ranges[i].lcn, ranges[i].len);
		if (err) {
			/* Queue allocation failed: flush what is
			 * queued and retry once, rather than report
			 * a writeback error for a best-effort
			 * retirement. */
			err = lw_flush_pending_retire(w, false);
			if (err)
				goto out;
			err = lw_pend_retire_add(w, ranges[i].lcn,
						 ranges[i].len);
			if (err)
				goto out;
		}
	}
	if (w->npend_retire > LW_PEND_RETIRE_MAX)
		err = lw_flush_pending_retire(w, false);
out:
	pthread_mutex_unlock(&w->lock);
	return err;
}

/*
 * Flush queued retirements now (round 283). The sync path calls
 * this after its own device flush: a sync is a retirement point
 * in the driver's semantics (after it, replay must not redo
 * records whose pages the sync made durable — an unjournaled
 * mutation after the sync would otherwise be torn by the
 * resurrection of the records it superseded), and the sync's
 * barrier already ordered the pages, so @barrier_done skips a
 * second one. A failed barrier or refused append keeps the
 * queue for a later retry.
 */
int ntfs_log_writer_flush_retirements(ntfs_log_writer_t *w,
				      bool barrier_done)
{
	int err;

	if (!w)
		return -EINVAL;
	pthread_mutex_lock(&w->lock);
	if (w->failed || w->closed)
		err = w->failed ? -EIO : -EINVAL;
	else
		err = lw_flush_pending_retire(w, barrier_done);
	pthread_mutex_unlock(&w->lock);
	return err;
}

/* ---- clean close ------------------------------------------------------- */

/*
 * Close the log cleanly: emit a final checkpoint, then mark the volume
 * clean and free the NTFS client in the restart area, and sync. The
 * reader judges a log clean when no client is in use or the
 * RESTART_VOLUME_IS_CLEAN flag is set; the close sets both, matching
 * what format() writes for a fresh log.
 *
 * Crash contract: the checkpoint lands first, so a crash before or
 * during the close leaves a dirty log whose latest checkpoint is
 * durable — replayable, a good state, just not clean. A crash during
 * the final sync leaves one restart page clean-closed and one dirty;
 * either is a good state (same LSN; the reader replays from the
 * checkpoint or skips it). A second close returns -EINVAL, as do
 * appends, checkpoints and open-attribute registrations after the
 * close; reopening the writer on the closed log starts a new
 * session (the clean flag is cleared and the client put back in
 * use by writer_open()).
 */
int ntfs_log_writer_close(ntfs_log_writer_t *w, uint64_t *lsn_out)
{
	uint64_t rlsn;
	int err;

	if (!w)
		return -EINVAL;
	pthread_mutex_lock(&w->lock);
	if (w->failed) {
		pthread_mutex_unlock(&w->lock);
		return -EIO;
	}
	if (w->closed) {
		pthread_mutex_unlock(&w->lock);
		return -EINVAL;
	}
	err = ntfs_log_writer_checkpoint(w, &rlsn);
	if (err) {
		pthread_mutex_unlock(&w->lock);
		return err;
	}
	lf_put16(w->ra + RA_FLAGS,
		 lf_get16(w->ra + RA_FLAGS) | RESTART_VOLUME_IS_CLEAN);
	lf_put16(w->ra + RA_CLIENT_IN_USE_LIST, LFS_NO_CLIENT);
	lf_put16(w->ra + RA_CLIENT_FREE_LIST, w->client_idx);
	err = lw_sync(w);
	if (err) {
		pthread_mutex_unlock(&w->lock);
		return err;
	}
	w->closed = true;
	if (lsn_out)
		*lsn_out = rlsn;
	pthread_mutex_unlock(&w->lock);
	return 0;
}

/* ---- transactions (Phase 2) -------------------------------------------- */

struct ntfs_log_txn {
	ntfs_log_writer_t *w;
	uint32_t tid;
	uint8_t *stage;		/* staged records: u32 length + bytes each */
	size_t stage_len, stage_cap;
	uint32_t nstaged;
	uint32_t undo_records, undo_bytes;
	uint64_t first_lsn, last_lsn;
	bool done;
};

/*
 * Build one NTFS client record (the NTFS header + redo/undo payloads),
 * the production form of the test builder in tests/test_logfile.c.
 * Redo/undo offsets are 8-aligned, as lfs_check_client_rec requires;
 * a missing payload leaves its offset at the end and its length 0.
 */
static int txn_build_crec(uint16_t redo_op, uint16_t undo_op,
			  uint32_t target_attr, uint16_t lcns,
			  uint16_t record_off, uint16_t attr_off,
			  uint16_t cluster_off, uint64_t target_vcn,
			  const uint64_t *page_lcns, const void *redo,
			  uint16_t redo_len, const void *undo, uint16_t undo_len,
			  uint8_t **out, uint32_t *out_len)
{
	uint32_t hdr = NR_HEADER_SIZE + 8u * (lcns ? lcns : 1), o = hdr, i;
	uint8_t *c;

	if ((redo && !redo_len) || (undo && !undo_len))
		return -EINVAL;
	c = malloc(hdr + LF_ALIGN8(redo_len) + LF_ALIGN8(undo_len));
	if (!c)
		return -ENOMEM;
	memset(c, 0, hdr);
	lf_put16(c + NR_REDO_OP, redo_op);
	lf_put16(c + NR_UNDO_OP, undo_op);
	lf_put16(c + NR_TARGET_ATTRIBUTE, (uint16_t)target_attr);
	lf_put16(c + NR_LCNS_TO_FOLLOW, lcns);
	lf_put16(c + NR_RECORD_OFFSET, record_off);
	lf_put16(c + NR_ATTRIBUTE_OFFSET, attr_off);
	lf_put16(c + NR_CLUSTER_BLOCK_OFFSET, cluster_off);
	lf_put64(c + NR_TARGET_VCN, target_vcn);
	for (i = 0; i < lcns; i++)
		lf_put64(c + NR_PAGE_LCNS + 8 * i, page_lcns[i]);
	if (redo_len) {
		lf_put16(c + NR_REDO_OFFSET, (uint16_t)o);
		lf_put16(c + NR_REDO_LENGTH, redo_len);
		memcpy(c + o, redo, redo_len);
		o = LF_ALIGN8(o + redo_len);
	} else {
		lf_put16(c + NR_REDO_OFFSET, (uint16_t)o);
	}
	if (undo_len) {
		lf_put16(c + NR_UNDO_OFFSET, (uint16_t)o);
		lf_put16(c + NR_UNDO_LENGTH, undo_len);
		memcpy(c + o, undo, undo_len);
		o = LF_ALIGN8(o + undo_len);
	} else {
		lf_put16(c + NR_UNDO_OFFSET, (uint16_t)o);
	}
	*out = c;
	*out_len = o;
	return 0;
}

static int txn_stage(ntfs_log_txn_t *t, const uint8_t *rec, uint32_t len)
{
	size_t need = t->stage_len + 4 + len;
	if (need > t->stage_cap) {
		size_t cap = t->stage_cap ? t->stage_cap : 1024;
		uint8_t *nb;

		while (cap < need)
			cap *= 2;
		nb = realloc(t->stage, cap);
		if (!nb)
			return -ENOMEM;
		t->stage = nb;
		t->stage_cap = cap;
	}
	lf_put32(t->stage + t->stage_len, len);
	memcpy(t->stage + t->stage_len + 4, rec, len);
	t->stage_len = need;
	t->nstaged++;
	return 0;
}

/*
 * Register the dirty page a record touches in the writer's dirty-page
 * table, so the checkpoint's dump carries it (oldest_lsn = the first
 * record that touched the page; page_lcns filled from the record).
 * The entry covers one log page's worth of clusters
 * (clst_per_page, the same value the reader uses); a record's vcn
 * lands at slot (target_vcn - entry vcn).
 */
/* Sweep B4: record that @tid staged (@target_attr, @vcn). Deduped
 * per (tid, attr, vcn): a transaction that stages the same page
 * twice claims it once. On allocation failure returns -ENOMEM and
 * the stage fails — the dirty-page entry then stays untracked and
 * an abort leaves it behind, the pre-fix behaviour, in the OOM
 * corner only; correctness is unaffected. */
static int writer_note_staged(ntfs_log_writer_t *w, uint32_t tid,
			      uint32_t target_attr, uint64_t vcn)
{
	uint32_t i;

	for (i = 0; i < w->nskeys; i++) {
		if (w->skeys[i].tid == tid &&
		    w->skeys[i].target_attr == target_attr &&
		    w->skeys[i].vcn == vcn)
			return 0;
	}
	if (w->nskeys == w->skeys_cap) {
		uint32_t ncap = w->skeys_cap ? w->skeys_cap * 2 : 16;
		struct log_staged_key *n;

		n = realloc(w->skeys, (size_t)ncap * sizeof(*n));
		if (!n)
			return -ENOMEM;
		w->skeys = n;
		w->skeys_cap = ncap;
	}
	w->skeys[w->nskeys].tid = tid;
	w->skeys[w->nskeys].target_attr = target_attr;
	w->skeys[w->nskeys].vcn = vcn;
	w->nskeys++;
	return 0;
}

/* Drop @tid's staged keys from the side table (swap-remove). */
static void writer_drop_staged_keys(ntfs_log_writer_t *w, uint32_t tid)
{
	uint32_t i = 0;

	while (i < w->nskeys) {
		if (w->skeys[i].tid == tid)
			w->skeys[i] = w->skeys[--w->nskeys];
		else
			i++;
	}
}

/* Does any live transaction other than @tid stage (@target_attr,
 * @vcn)? The side table is the live-claims registry. */
static bool writer_key_claimed(ntfs_log_writer_t *w, uint32_t tid,
			       uint32_t target_attr, uint64_t vcn)
{
	uint32_t i;

	for (i = 0; i < w->nskeys; i++) {
		if (w->skeys[i].tid != tid &&
		    w->skeys[i].target_attr == target_attr &&
		    w->skeys[i].vcn == vcn)
			return true;
	}
	return false;
}

/* Sweep B4: drop the dirty-page entries @tid staged that no record
 * ever referenced and no other live transaction staged, then drop
 * @tid's staged keys. An entry qualifies only when its oldest_lsn
 * is still 0 — oldest_lsn != 0 means another transaction appended
 * a record for that page, so the entry is live and stays — and
 * only when no other live transaction staged the same key, because
 * the record-append path stamps the entry only if it exists: it
 * does not create a missing entry, so removing one a live
 * transaction staged would lose that transaction's committed redo
 * (see docs/B4-ABORT-CLEANUP-DESIGN.md §3). The append path is
 * deliberately not taught to create the entry — it does not know
 * the page LCNs, and a zero-LCN entry would misdirect replay. */
static void writer_drop_unclaimed_staged(ntfs_log_writer_t *w, uint32_t tid)
{
	uint32_t i = 0;

	while (i < w->nskeys) {
		uint32_t ta;
		uint64_t vcn;
		uint8_t *e;

		if (w->skeys[i].tid != tid) {
			i++;
			continue;
		}
		ta = w->skeys[i].target_attr;
		vcn = w->skeys[i].vcn;
		/* Drop this tid's key first: the claim check below must
		 * not see this tid's own entry. The swap-remove moves a
		 * fresh entry into slot i, which the loop re-examines
		 * without advancing. */
		w->skeys[i] = w->skeys[--w->nskeys];
		if (writer_key_claimed(w, tid, ta, vcn))
			continue;
		e = NULL;
		while ((e = lfs_table_next(&w->dptbl, e))) {
			if (lf_get32(e + DP1_TARGET_ATTR) == ta &&
			    lf_get64(e + DP1_VCN) == vcn &&
			    !lf_get64(e + DP1_OLDEST_LSN)) {
				lfs_table_free_idx(&w->dptbl,
						   lfs_table_off(&w->dptbl, e));
				break;
			}
		}
	}
}

static int txn_dirty_page(ntfs_log_txn_t *t, uint32_t target_attr,
			  uint64_t target_vcn, const uint64_t *page_lcns,
			  uint16_t lcns)
{
	ntfs_log_writer_t *w = t->w;
	uint32_t per_page = w->log->clst_per_page;
	uint64_t vcn = target_vcn & ~((uint64_t)per_page - 1);
	uint8_t *e = NULL;
	uint16_t i;
	int err;

	if (!w->dptbl.buf) {
		err = lfs_table_init(&w->dptbl,
				     (uint16_t)(DP1_SIZE + 8 * per_page), 32);
		if (err)
			return err;
	}
	while ((e = lfs_table_next(&w->dptbl, e))) {
		if (lf_get32(e + DP1_TARGET_ATTR) == target_attr &&
		    lf_get64(e + DP1_VCN) == vcn)
			break;
	}
	if (!e) {
		e = lfs_table_alloc(&w->dptbl);
		if (!e)
			return -ENOMEM;
		lf_put32(e + DP1_TARGET_ATTR, target_attr);
		lf_put32(e + DP1_TRANSFER_LEN, per_page * w->log->geom.cluster_size);
		lf_put32(e + DP1_LCNS_FOLLOW, per_page);
		lf_put64(e + DP1_VCN, vcn);
		/* oldest_lsn is set by the first record that lands here,
		 * below, once its lsn is known (at commit); mark it with a
		 * sentinel the commit pass recognises. */
		lf_put64(e + DP1_OLDEST_LSN, 0);
	}
	for (i = 0; i < lcns; i++) {
		uint64_t j = target_vcn - vcn + i;

		if (j < per_page)
			lf_put64(e + DP1_PAGE_LCNS + 8 * j, page_lcns[i]);
		/* Round 283: staging re-dirties this page, so a
		 * retirement queued by an earlier flush
		 * notification must not retire it. */
		if (page_lcns[i] && w->npend_retire)
			lw_pend_retire_cancel(w, page_lcns[i]);
	}
	/* Sweep B4: note the staged key (page-aligned vcn, the
	 * dirty-page table's key) so an abort can drop exactly this
	 * transaction's entries. */
	return writer_note_staged(w, t->tid, target_attr, vcn);
}

int ntfs_log_txn_begin(ntfs_log_writer_t *w, ntfs_log_txn_t **out)
{
	ntfs_log_txn_t *t;
	uint8_t *e;
	int err;

	*out = NULL;
	if (!w)
		return -EINVAL;
	pthread_mutex_lock(&w->lock);
	if (w->failed || w->closed) {
		pthread_mutex_unlock(&w->lock);
		return -EIO;
	}
	if (!w->trtbl.buf) {
		err = lfs_table_init(&w->trtbl, TR_SIZE, 8);
		if (err) {
			pthread_mutex_unlock(&w->lock);
			return err;
		}
	}
	t = calloc(1, sizeof(*t));
	if (!t) {
		pthread_mutex_unlock(&w->lock);
		return -ENOMEM;
	}
	e = lfs_table_alloc(&w->trtbl);
	if (!e) {
		free(t);
		pthread_mutex_unlock(&w->lock);
		return -ENOMEM;
	}
	t->w = w;
	t->tid = lfs_table_off(&w->trtbl, e);
	e[TR_STATE] = TRANSACTION_ACTIVE;
	*out = t;
	pthread_mutex_unlock(&w->lock);
	return 0;
}

static void txn_free(ntfs_log_txn_t *t)
{
	free(t->stage);
	free(t);
}

/* Stage one record and register its dirty page. */
static int txn_add(ntfs_log_txn_t *t, uint16_t redo_op, uint16_t undo_op,
		   uint32_t target_attr, uint16_t lcns, uint16_t record_off,
		   uint16_t attr_off, uint16_t cluster_off, uint64_t target_vcn,
		   const uint64_t *page_lcns, const void *redo, uint16_t redo_len,
		   const void *undo, uint16_t undo_len)
{
	uint8_t *c;
	uint32_t n;
	int err;

	if (!t || t->done)
		return -EINVAL;
	/* Staging mutates the writer's dirty-page table
	 * (txn_dirty_page), so it takes the writer lock — the staging
	 * choke point for all ntfs_log_txn_*() builders. */
	pthread_mutex_lock(&t->w->lock);
	err = txn_build_crec(redo_op, undo_op, target_attr, lcns, record_off,
			     attr_off, cluster_off, target_vcn, page_lcns,
			     redo, redo_len, undo, undo_len, &c, &n);
	if (err)
		goto out;
	err = txn_stage(t, c, n);
	free(c);
	if (err)
		goto out;
	err = txn_dirty_page(t, target_attr, target_vcn, page_lcns, lcns);
	if (err)
		goto out;
	if (undo_len) {
		t->undo_records++;
		t->undo_bytes += undo_len;
	}
	err = 0;
out:
	pthread_mutex_unlock(&t->w->lock);
	return err;
}

int ntfs_log_txn_init_record(ntfs_log_txn_t *t, uint32_t mft_attr,
			     uint64_t target_vcn, uint16_t cluster_off,
			     uint64_t page_lcn, const void *rec, uint32_t rec_len)
{
	if (!rec || !rec_len || rec_len > 0xffff)
		return -EINVAL;
	return txn_add(t, LOP_InitializeFileRecordSegment,
		       LOP_DeallocateFileRecordSegment, mft_attr, 1, 0, 0,
		       cluster_off, target_vcn, &page_lcn, rec,
		       (uint16_t)rec_len, NULL, 0);
}

/*
 * DeallocateFileRecordSegment: the record at @target_vcn is freed on
 * redo (IN_USE cleared, sequence bumped) and restored on undo by the
 * Initialize carrying @rec (the record bytes as they stood when the
 * free was staged). The mirror of ntfs_log_txn_init_record, which
 * stages Initialize-redo / Deallocate-undo for a fresh record.
 * The redo carries no payload — the apply needs only the record
 * number — and the undo carries the whole used record, so an undone
 * free restores the record byte-identical (including its $FILE_NAME,
 * which the paired DeleteAttribute undo then re-adds only if the
 * staged bytes predate its removal; stage the bytes after the
 * removal so the two undos compose instead of duplicating it).
 */
int ntfs_log_txn_deallocate_record(ntfs_log_txn_t *t, uint32_t mft_attr,
				   uint64_t target_vcn, uint16_t cluster_off,
				   uint64_t page_lcn, const void *rec,
				   uint32_t rec_len)
{
	if (!rec || !rec_len || rec_len > 0xffff)
		return -EINVAL;
	return txn_add(t, LOP_DeallocateFileRecordSegment,
		       LOP_InitializeFileRecordSegment, mft_attr, 1, 0, 0,
		       cluster_off, target_vcn, &page_lcn, NULL, 0,
		       rec, (uint16_t)rec_len);
}

int ntfs_log_txn_create_attr(ntfs_log_txn_t *t, uint32_t mft_attr,
			     uint64_t target_vcn, uint16_t cluster_off,
			     uint64_t page_lcn, uint16_t record_off,
			     const void *attr, uint32_t attr_len)
{
	if (!attr || !attr_len || attr_len > 0xffff)
		return -EINVAL;
	return txn_add(t, LOP_CreateAttribute, LOP_DeleteAttribute, mft_attr,
		       1, record_off, 0, cluster_off, target_vcn, &page_lcn,
		       attr, (uint16_t)attr_len, NULL, 0);
}

int ntfs_log_txn_add_index_root(ntfs_log_txn_t *t, uint32_t mft_attr,
				uint64_t target_vcn, uint16_t cluster_off,
				uint64_t page_lcn, uint16_t record_off,
				uint16_t attr_off, const void *entry,
				uint32_t entry_len)
{
	if (!entry || !entry_len || entry_len > 0xffff)
		return -EINVAL;
	return txn_add(t, LOP_AddIndexEntryRoot, LOP_DeleteIndexEntryRoot,
		       mft_attr, 1, record_off, attr_off, cluster_off,
		       target_vcn, &page_lcn, entry, (uint16_t)entry_len,
		       NULL, 0);
}

/*
 * AddIndexEntryAllocation: the entry at @attr_off bytes into the index
 * block at @target_vcn in the $INDEX_ALLOCATION attribute @mft_attr.
 * @record_off is the block's offset in the read buffer (0: the block
 * starts the buffer); @cluster_off the entry's cluster offset (0: the
 * block is cluster-aligned). The redo inserts the entry, the undo
 * deletes it at the same offset; both carry the entry bytes as the
 * redo payload (the undo derives the entry length from the entry
 * itself, as the Root variant does). The replay already applies this
 * op (logfile_replay.c); the writer is what was missing (round 53:
 * without it every create whose entry lands in an $INDEX_ALLOCATION
 * block aborted its transaction, discarding the $MFT extension the
 * create had staged, and the replay then refused the volume).
 */
int ntfs_log_txn_add_index_allocation(ntfs_log_txn_t *t, uint32_t mft_attr,
				      uint64_t target_vcn, uint16_t cluster_off,
				      uint64_t page_lcn, uint16_t record_off,
				      uint16_t attr_off, const void *entry,
				      uint32_t entry_len)
{
	if (!entry || !entry_len || entry_len > 0xffff)
		return -EINVAL;
	return txn_add(t, LOP_AddIndexEntryAllocation,
		       LOP_DeleteIndexEntryAllocation,
		       mft_attr, 1, record_off, attr_off, cluster_off,
		       target_vcn, &page_lcn, entry, (uint16_t)entry_len,
		       NULL, 0);
}

int ntfs_log_txn_delete_attr(ntfs_log_txn_t *t, uint32_t mft_attr,
			     uint64_t target_vcn, uint16_t cluster_off,
			     uint64_t page_lcn, uint16_t record_off,
			     const void *attr, uint32_t attr_len)
{
	if (!attr || !attr_len || attr_len > 0xffff)
		return -EINVAL;
	return txn_add(t, LOP_DeleteAttribute, LOP_CreateAttribute, mft_attr,
		       1, record_off, 0, cluster_off, target_vcn, &page_lcn,
		       NULL, 0, attr, (uint16_t)attr_len);
}

int ntfs_log_txn_delete_attr_keep_link(ntfs_log_txn_t *t, uint32_t mft_attr,
				       uint64_t target_vcn, uint16_t cluster_off,
				       uint64_t page_lcn, uint16_t record_off,
				       const void *attr, uint32_t attr_len)
{
	if (!attr || !attr_len || attr_len > 0xffff)
		return -EINVAL;
	return txn_add(t, LOP_DeleteAttributeKeepLink,
		       LOP_CreateAttributeKeepLink, mft_attr,
		       1, record_off, 0, cluster_off, target_vcn, &page_lcn,
		       NULL, 0, attr, (uint16_t)attr_len);
}

int ntfs_log_txn_delete_index_root(ntfs_log_txn_t *t, uint32_t mft_attr,
				   uint64_t target_vcn, uint16_t cluster_off,
				   uint64_t page_lcn, uint16_t record_off,
				   uint16_t attr_off, const void *entry,
				   uint32_t entry_len)
{
	if (!entry || !entry_len || entry_len > 0xffff)
		return -EINVAL;
	return txn_add(t, LOP_DeleteIndexEntryRoot, LOP_AddIndexEntryRoot,
		       mft_attr, 1, record_off, attr_off, cluster_off,
		       target_vcn, &page_lcn, NULL, 0, entry,
		       (uint16_t)entry_len);
}

/*
 * DeleteIndexEntryAllocation: the mirror of delete_index_root for an
 * entry in an $INDEX_ALLOCATION block (round 109, the unlink-IA gap):
 * the redo deletes the entry at @attr_off in the block at @target_vcn
 * (empty redo payload — the replay reads the entry's length from the
 * block), the undo re-adds the entry bytes at the same offset.
 */
int ntfs_log_txn_delete_index_allocation(ntfs_log_txn_t *t,
					 uint32_t mft_attr,
					 uint64_t target_vcn,
					 uint16_t cluster_off,
					 uint64_t page_lcn,
					 uint16_t record_off,
					 uint16_t attr_off,
					 const void *entry,
					 uint32_t entry_len)
{
	if (!entry || !entry_len || entry_len > 0xffff)
		return -EINVAL;
	return txn_add(t, LOP_DeleteIndexEntryAllocation,
		       LOP_AddIndexEntryAllocation,
		       mft_attr, 1, record_off, attr_off, cluster_off,
		       target_vcn, &page_lcn, NULL, 0, entry,
		       (uint16_t)entry_len);
}

/*
 * SetIndexEntryVcnAllocation (round 165, follow-up (d)): repoint one
 * NODE/END entry's sub-VCN in an $INDEX_ALLOCATION block. The redo
 * writes @new_vcn (8 bytes LE) at the end of the entry at @attr_off
 * in the block at @target_vcn; the undo writes @old_vcn at the same
 * place (same op both ways, as for UpdateResidentValue — the replay
 * handler at logfile_replay.c applies the payload symmetrically).
 * The entry must carry a VCN slot (length >= IE_MIN_SIZE + 8: a NODE
 * entry, or the 24-byte END entry of a node block); a 16-byte leaf
 * END entry has no slot and the replay refuses the record.
 * Used for the reparent_end shape, where the live removal repoints
 * the parent's END entry at the separator's child instead of
 * deleting a next entry.
 */
int ntfs_log_txn_set_index_entry_vcn_allocation(ntfs_log_txn_t *t,
						uint32_t mft_attr,
						uint64_t target_vcn,
						uint16_t cluster_off,
						uint64_t page_lcn,
						uint16_t record_off,
						uint16_t attr_off,
						uint64_t new_vcn,
						uint64_t old_vcn)
{
	uint8_t newb[8], oldb[8];

	lf_put64(newb, new_vcn);
	lf_put64(oldb, old_vcn);
	return txn_add(t, LOP_SetIndexEntryVcnAllocation,
		       LOP_SetIndexEntryVcnAllocation,
		       mft_attr, 1, record_off, attr_off, cluster_off,
		       target_vcn, &page_lcn, newb, 8, oldb, 8);
}

int ntfs_log_txn_update_resident(ntfs_log_txn_t *t, uint32_t mft_attr,
				 uint64_t target_vcn, uint16_t cluster_off,
				 uint64_t page_lcn, uint16_t record_off,
				 uint16_t attr_off, const void *new_val,
				 uint16_t new_len, const void *old_val,
				 uint16_t old_len)
{
	if (!new_val || !new_len || !old_val || !old_len)
		return -EINVAL;
	return txn_add(t, LOP_UpdateResidentValue, LOP_UpdateResidentValue,
		       mft_attr, 1, record_off, attr_off, cluster_off,
		       target_vcn, &page_lcn, new_val, new_len, old_val,
		       old_len);
}

/*
 * UpdateNonresidentValue: @new_len bytes at @record_off/@attr_off
 * (the byte offset within the attribute's value) in the non-resident
 * attribute @mft_attr at @target_vcn take @new_val on redo. The undo
 * is LOP_Noop with no payload: the pre-image was written to the
 * device before staging (an index-allocation block the spill just
 * laid down), so it is unrecoverable — and irrelevant, since the
 * paired SetBits undo + CreateAttribute undos free the clusters the
 * bytes sit in. The replay's undo loop skips LOP_Noop outright, and
 * the redo handler reads max(dlen, bytes_per_index) via attr_io and
 * re-protects with lfs_fixup_pre_write when the result is INDX, so
 * the staged bytes must be the deprotected form. @page_lcns carries
 * one LCN per cluster the value spans (lcns entries); txn_add
 * registers them all as dirty pages for the attribute.
 */
int ntfs_log_txn_update_nonresident(ntfs_log_txn_t *t, uint32_t mft_attr,
				    uint64_t target_vcn, uint16_t cluster_off,
				    const uint64_t *page_lcns, uint16_t lcns,
				    uint16_t record_off, uint16_t attr_off,
				    const void *new_val, uint16_t new_len)
{
	if (!new_val || !new_len || !page_lcns || !lcns)
		return -EINVAL;
	return txn_add(t, LOP_UpdateNonresidentValue, LOP_Noop,
		       mft_attr, lcns, record_off, attr_off, cluster_off,
		       target_vcn, page_lcns, new_val, new_len, NULL, 0);
}

/*
 * UpdateNonresidentValue with a real undo (round 67, F27): @new_len
 * bytes at @record_off/@attr_off in the non-resident attribute
 * @mft_attr at @target_vcn take @new_val on redo and @old_val on
 * undo. Unlike ntfs_log_txn_update_nonresident (whose LOP_Noop undo
 * is correct only when the pre-image is already on disk, as in the
 * round-63 spill), the pre-image here is NOT on disk — that is the
 * defect: $MFT's $ATTRIBUTE_LIST grows in the page cache and a crash
 * before writeback leaves the on-disk list short. The undo pass
 * applies the undo op/payload through the same do_action path as the
 * redo, so the old bytes are written back on abort/rollback; the
 * caller stages the attribute's pairs first, so the redo reads the
 * new clusters and the undo (applied after the pairs undo restores
 * the old runs, undo records run in reverse staging order) reads
 * the old ones. Both payloads must be non-empty (txn_add rejects
 * a zero length); the caller backs the diff off by a byte when one
 * value is a strict prefix of the other.
 */
int ntfs_log_txn_update_nonresident_undo(ntfs_log_txn_t *t, uint32_t mft_attr,
				    uint64_t target_vcn, uint16_t cluster_off,
				    const uint64_t *page_lcns, uint16_t lcns,
				    uint16_t record_off, uint16_t attr_off,
				    const void *new_val, uint16_t new_len,
				    const void *old_val, uint16_t old_len)
{
	if (!new_val || !new_len || !old_val || !old_len ||
	    !page_lcns || !lcns)
		return -EINVAL;
	return txn_add(t, LOP_UpdateNonresidentValue,
		       LOP_UpdateNonresidentValue,
		       mft_attr, lcns, record_off, attr_off, cluster_off,
		       target_vcn, page_lcns, new_val, new_len,
		       old_val, old_len);
}

/*
 * UpdateFileNameRoot: the duplicated $FILE_NAME values (FN_DUP_SIZE
 * bytes at FN_DUP_OFFSET into the index entry's key, at @attr_off in
 * the $INDEX_ROOT attribute at @record_off in the parent's record)
 * take @new_dup on redo and @old_dup on undo. The redo and undo ops
 * are the same (LOP_UpdateFileNameRoot); the payload is the dup
 * bytes only, not the whole entry — the name and times are not
 * touched. The replay writes the payload at the entry's dup offset
 * (see logfile_replay.c), so the caller must pass the entry's offset
 * in the attribute, not the record.
 */
int ntfs_log_txn_update_filename_root(ntfs_log_txn_t *t, uint32_t mft_attr,
				      uint64_t target_vcn, uint16_t cluster_off,
				      uint64_t page_lcn, uint16_t record_off,
				      uint16_t attr_off, const void *new_dup,
				      const void *old_dup)
{
	if (!new_dup || !old_dup)
		return -EINVAL;
	return txn_add(t, LOP_UpdateFileNameRoot, LOP_UpdateFileNameRoot,
		       mft_attr, 1, record_off, attr_off, cluster_off,
		       target_vcn, &page_lcn, new_dup, FN_DUP_SIZE, old_dup,
		       FN_DUP_SIZE);
}

/*
 * UpdateFileNameAllocation: the duplicated $FILE_NAME values (FN_DUP_SIZE
 * bytes at FN_DUP_OFFSET into the index entry's key, at @attr_off in the
 * index block at @target_vcn in the $INDEX_ALLOCATION attribute @mft_attr)
 * take @new_dup on redo and @old_dup on undo. The mirror of
 * UpdateFileNameRoot for an entry that lives in an $INDEX_ALLOCATION
 * block (round 98, G34): the replay already applies this op (redo and
 * undo) through the attr-op path, the writer is what was missing — without
 * it every setattr/truncate on a file in a full directory aborted its
 * transaction unjournaled. @record_off is the block's offset in the read
 * buffer (0: the block starts the buffer), as for AddIndexEntryAllocation.
 * No IB LSN stamp is needed: the redo is a fixed-byte write at a fixed
 * offset, so re-applying it is a no-op, and the undo always applies
 * (undo actions carry lsn 0, so the LSN skip never fires) — unlike Add,
 * which duplicates the entry on re-application.
 */
int ntfs_log_txn_update_filename_allocation(ntfs_log_txn_t *t,
					    uint32_t mft_attr,
					    uint64_t target_vcn,
					    uint16_t cluster_off,
					    uint64_t page_lcn,
					    uint16_t record_off,
					    uint16_t attr_off,
					    const void *new_dup,
					    const void *old_dup)
{
	if (!new_dup || !old_dup)
		return -EINVAL;
	return txn_add(t, LOP_UpdateFileNameAllocation,
		       LOP_UpdateFileNameAllocation,
		       mft_attr, 1, record_off, attr_off, cluster_off,
		       target_vcn, &page_lcn, new_dup, FN_DUP_SIZE, old_dup,
		       FN_DUP_SIZE);
}

/*
 * SetBits/ClearBits in a non-resident bitmap. @bit is the ABSOLUTE bit
 * number in the bitmap attribute (a cluster number for $Bitmap, a
 * record number for $MFT:$BITMAP). The logged offset is relative to
 * the start of the logged range: the replay reads the cluster range
 * starting at vbo = target_vcn * cluster_size + cluster_off * 512
 * into its buffer and applies the bit at that buffer-relative
 * offset (its bounds check adds cbo to boff/8, and bitmap_op
 * indexes the buffer from roff). Storing the absolute bit here
 * landed it cluster_off * 512 bytes too far into the attribute
 * whenever the bit's byte sits past the first sector of its
 * cluster (cluster_off != 0) — the bits for high clusters/records
 * were written into the slack past the bitmap data, so after replay
 * neither $Bitmap nor $MFT:$BITMAP marked them (G32: the F28
 * fixture replayed with a $Bitmap mismatch and unfindable tail
 * directories, although the log carried the SetBits records).
 * The relative offset is bit - vbo * 8; it is in [0, 4096) because
 * cluster_off is the sector containing the bit's byte (attr_coords).
 */
int ntfs_log_txn_set_bitmap(ntfs_log_txn_t *t, uint32_t bitmap_attr,
			    uint64_t target_vcn, uint16_t cluster_off,
			    uint64_t page_lcn, uint32_t bit, uint32_t nbits,
			    bool set)
{
	uint8_t br[BR_SIZE];
	uint64_t cs, vbo, rel_bit;

	if (!t || !t->w || !t->w->log)
		return -EINVAL;
	cs = t->w->log->geom.cluster_size;
	if (!cs)
		return -EINVAL;
	vbo = target_vcn * cs + (uint64_t)cluster_off * 512;
	if (vbo * 8 > bit)
		return -EINVAL;
	rel_bit = bit - vbo * 8;
	if (rel_bit > UINT32_MAX)
		return -EINVAL;

	lf_put32(br + BR_BITMAP_OFF, (uint32_t)rel_bit);
	lf_put32(br + BR_BITS, nbits);
	return txn_add(t,
		       set ? LOP_SetBitsInNonresidentBitMap : LOP_ClearBitsInNonresidentBitMap,
		       set ? LOP_ClearBitsInNonresidentBitMap : LOP_SetBitsInNonresidentBitMap,
		       bitmap_attr, 1, 0, 0, cluster_off, target_vcn,
		       &page_lcn, br, BR_SIZE, br, BR_SIZE);
}

/*
 * SetNewAttributeSizes: the attribute at @record_off in the MFT record
 * at @target_vcn takes the new sizes on redo and the old sizes on undo.
 * The payload is always NAS_SIZE (32) bytes: the three sizes plus the
 * compressed size at NAS_TOTAL, which the replay applies only when the
 * attribute is long enough to carry it (AT_NONRESIDENT_EX_SIZE).
 * The target is the $MFT:$DATA open attribute — the record is addressed
 * through $MFT:$DATA's runs, whatever attribute inside record 0 the
 * sizes belong to (see ntfs_journal_create_mft_sizes).
 */
int ntfs_log_txn_set_attr_sizes(ntfs_log_txn_t *t, uint32_t mft_attr,
				uint64_t target_vcn, uint16_t cluster_off,
				uint64_t page_lcn, uint16_t record_off,
				uint64_t new_alloc, uint64_t new_valid,
				uint64_t new_data, uint64_t new_total,
				uint64_t old_alloc, uint64_t old_valid,
				uint64_t old_data, uint64_t old_total)
{
	uint8_t redo[NAS_SIZE], undo[NAS_SIZE];

	lf_put64(redo + NAS_ALLOC, new_alloc);
	lf_put64(redo + NAS_VALID, new_valid);
	lf_put64(redo + NAS_DATA, new_data);
	lf_put64(redo + NAS_TOTAL, new_total);
	lf_put64(undo + NAS_ALLOC, old_alloc);
	lf_put64(undo + NAS_VALID, old_valid);
	lf_put64(undo + NAS_DATA, old_data);
	lf_put64(undo + NAS_TOTAL, old_total);
	return txn_add(t, LOP_SetNewAttributeSizes, LOP_SetNewAttributeSizes,
		       mft_attr, 1, record_off, 0, cluster_off, target_vcn,
		       &page_lcn, redo, NAS_SIZE, undo, NAS_SIZE);
}

/*
 * UpdateMappingPairs: the mapping pairs of the attribute at
 * @record_off in the MFT record at @target_vcn are replaced wholesale
 * — @new_pairs at @attr_off on redo, @old_pairs at @old_attr_off on
 * undo. The pairs are the attribute's full run list, not a delta; the
 * replay recomputes highest_vcn from them. Each payload is prefixed
 * with the MP_HDR_SIZE header (flags, name_off, pairs_off) the pairs
 * sit under: a sparse flip moves all three, so the pairs alone do not
 * describe the attribute and the undo payload is the only copy of the
 * old header. @attr_off is the redo pairs_off; it duplicates the
 * redo header's pairs_off.
 */
int ntfs_log_txn_update_mapping_pairs(ntfs_log_txn_t *t, uint32_t mft_attr,
				      uint64_t target_vcn, uint16_t cluster_off,
				      uint64_t page_lcn, uint16_t record_off,
				      uint16_t attr_off,
				      uint16_t new_flags, uint16_t new_name_off,
				      const void *new_pairs, uint16_t new_len,
				      uint16_t old_flags, uint16_t old_name_off,
				      uint16_t old_attr_off,
				      const void *old_pairs, uint16_t old_len)
{
	uint8_t *redo = NULL, *undo = NULL;
	int err;

	if (!new_pairs || !new_len || !old_pairs || !old_len)
		return -EINVAL;
	redo = malloc(MP_HDR_SIZE + new_len);
	undo = malloc(MP_HDR_SIZE + old_len);
	if (!redo || !undo) {
		err = -ENOMEM;
		goto out;
	}
	lf_put16(redo + MP_HDR_FLAGS, new_flags);
	lf_put16(redo + MP_HDR_NAME_OFF, new_name_off);
	lf_put16(redo + MP_HDR_PAIRS_OFF, attr_off);
	lf_put16(redo + MP_HDR_PAIRS_OFF + 2, 0);
	memcpy(redo + MP_HDR_SIZE, new_pairs, new_len);
	lf_put16(undo + MP_HDR_FLAGS, old_flags);
	lf_put16(undo + MP_HDR_NAME_OFF, old_name_off);
	lf_put16(undo + MP_HDR_PAIRS_OFF, old_attr_off);
	lf_put16(undo + MP_HDR_PAIRS_OFF + 2, 0);
	memcpy(undo + MP_HDR_SIZE, old_pairs, old_len);
	err = txn_add(t, LOP_UpdateMappingPairs, LOP_UpdateMappingPairs,
		      mft_attr, 1, record_off, attr_off, cluster_off,
		      target_vcn, &page_lcn, redo, MP_HDR_SIZE + new_len,
		      undo, MP_HDR_SIZE + old_len);
out:
	free(redo);
	free(undo);
	return err;
}

/* Append one record on the commit path, checkpointing once and retrying
 * if the log is full to the reserve with uncheckpointed commits pending.
 * A refused append is side-effect-free (the reserve/wrap pre-check runs
 * before any staging), so the retry is safe. A checkpoint never passes
 * an active transaction's first record or a dirty page's oldest LSN
 * (lw_checkpoint_inner), so records already appended for this
 * transaction stay live; it frees only the pages before the oldest live
 * record. If the retry still fails, the commit fails and the caller
 * falls back to unjournaled — never a corrupt log. (Without a flush
 * notification the checkpoint may free nothing: dirty-page entries pin
 * first_lsn until their pages reach the volume. That is Phase 4 step 2;
 * this helper is the safety valve, not the wrap fix.) */
static int txn_append_retry(ntfs_log_writer_t *w, uint32_t type, uint32_t tid,
			    uint64_t undo_next, const void *data, uint32_t len,
			    uint64_t *lsn_out)
{
	int err;

	err = lw_append(w, type, tid, undo_next, data, len,
				     lsn_out);
	if (err == -ENOSPC && w->commits_since_checkpoint > 0) {
		if (ntfs_log_writer_checkpoint(w, NULL) == 0)
			err = lw_append(w, type, tid, undo_next,
						     data, len, lsn_out);
	}
	return err;
}

/* Append one staged record; update the transaction-table entry. */
static int txn_append_one(ntfs_log_txn_t *t, const uint8_t *rec, uint32_t len,
			  uint64_t *lsn_out)
{
	ntfs_log_writer_t *w = t->w;
	uint8_t *e;
	uint64_t lsn;
	int err;

	err = txn_append_retry(w, LFS_RECORD_TYPE_CLIENT, t->tid,
			       t->last_lsn, rec, len, &lsn);
	if (err)
		return err;
	e = w->trtbl.buf + t->tid;
	lf_put64(e + TR_PREV_LSN, lsn);
	lf_put64(e + TR_UNDO_NEXT_LSN, lsn);
	if (!t->first_lsn)
		t->first_lsn = lsn;
	t->last_lsn = lsn;
	lf_put64(e + TR_FIRST_LSN, t->first_lsn);
	lf_put32(e + TR_UNDO_RECORDS, t->undo_records);
	lf_put32(e + TR_UNDO_BYTES, t->undo_bytes);
	/* The dirty-page entry this record touched takes its oldest LSN
	 * from it when it has none yet (sentinel 0 from txn_dirty_page).
	 * Only this record's page: stamping every unset entry with the
	 * first record's LSN would move a later record's page earlier
	 * than the record that first touched it. */
	{
		uint32_t ta = lf_get16(rec + NR_TARGET_ATTRIBUTE);
		uint64_t tvcn = lf_get64(rec + NR_TARGET_VCN);
		uint32_t per_page = w->log->clst_per_page;
		uint64_t vcn = tvcn & ~((uint64_t)per_page - 1);
		uint8_t *dp = NULL;

		while ((dp = lfs_table_next(&w->dptbl, dp))) {
			if (lf_get32(dp + DP1_TARGET_ATTR) == ta &&
			    lf_get64(dp + DP1_VCN) == vcn &&
			    !lf_get64(dp + DP1_OLDEST_LSN))
				lf_put64(dp + DP1_OLDEST_LSN, lsn);
		}
	}
	if (lsn_out)
		*lsn_out = lsn;
	return 0;
}

/* Append one OpenNonresidentAttribute record per distinct attribute the
 * transaction touches, before its data records. Replay's analysis learns
 * the open-attribute table from these records (docs/LOGFILE.md §3 step
 * 4): without them, a transaction whose commit checkpoint never lands
 * is unreplayable — the reader fails "open attribute entry ... not
 * allocated" even though the data records are all durable. That was the
 * first create after a mount (step-3 crash sweep cuts 22/25): the two
 * attributes were opened at writer-open and only the commit's checkpoint
 * would have registered them.
 *
 * The redo payload is the writer's open-attribute table entry for the
 * attribute (OA1_SIZE bytes; the reader copies bytes 4..OA1_SIZE and
 * ignores the table-entry header in bytes 0..3). The undo payload is
 * the attribute name, if it has one (the reader stashes it in the
 * names blob); unnamed attributes carry no undo. The record's
 * target_vcn is 0 and it carries no page LCNs: it touches no page, so
 * it must not stamp any dirty-page oldest LSN, and it is appended
 * directly (not via txn_append_one) for the same reason — but it does
 * set the transaction's first_lsn, since it is the transaction's first
 * record. The data records' undo chain is unaffected (the first data
 * record's header undo_next is 0, and the undo pass never reaches
 * these records: their undo op is Noop).
 *
 * The OA1_OPEN_RECORD_LSN field in the copied entry still holds the
 * value from open_attr time: the record's own LSN is only known after
 * the append. The field is informational only — replay never uses it
 * for a decision (it is surfaced by the ntfslog tooling) — and the
 * checkpoint dump carries the same value, so the two paths agree.
 */
static int txn_append_open_records(ntfs_log_txn_t *t)
{
	ntfs_log_writer_t *w = t->w;
	uint32_t *seen;
	size_t nseen = 0, pos = 0;
	int err = 0;

	seen = malloc((t->nstaged ? t->nstaged : 1) * sizeof(*seen));
	if (!seen)
		return -ENOMEM;
	while (pos < t->stage_len) {
		uint32_t len = lf_get32(t->stage + pos);
		const uint8_t *rec = t->stage + pos + 4;
		uint32_t ta = lf_get16(rec + NR_TARGET_ATTRIBUTE);
		size_t i;
		bool dup = false;

		for (i = 0; i < nseen; i++) {
			if (seen[i] == ta) {
				dup = true;
				break;
			}
		}
		if (!dup) {
			const uint8_t *e;
			const uint16_t *name = NULL;
			uint16_t name_len = 0;
			uint32_t p = 0;
			uint8_t *ce;
			uint32_t n;
			uint64_t lsn;

			seen[nseen++] = ta;
			if (!lfs_table_entry_ok(&w->oatbl, ta)) {
				err = -EINVAL;
				break;
			}
			e = w->oatbl.buf + ta;
			/* The attribute's name, if it has one, lives in
			 * the names blob as (entry offset, byte length,
			 * UTF-16LE bytes), terminated by a zero entry. */
			while (p + AN_NAME <= w->attr_names_len) {
				uint16_t eo = lf_get16(w->attr_names + p + AN_OFFSET);
				uint16_t nb = lf_get16(w->attr_names + p + AN_NAME_BYTES);

				if (!eo || p + AN_NAME + nb > w->attr_names_len)
					break;
				if (eo == ta) {
					name = (const uint16_t *)(w->attr_names + p + AN_NAME);
					name_len = nb;
					break;
				}
				p += AN_NAME + nb;
			}
			err = txn_build_crec(LOP_OpenNonresidentAttribute, LOP_Noop,
					     ta, 0, 0, 0, 0, 0, NULL,
					     e, OA1_SIZE,
					     name, name_len, &ce, &n);
			if (err)
				break;
			err = txn_append_retry(w, LFS_RECORD_TYPE_CLIENT,
					     t->tid, 0, ce, n, &lsn);
			free(ce);
			if (err)
				break;
			if (!t->first_lsn)
				t->first_lsn = lsn;
		}
		pos += 4 + len;
	}
	free(seen);
	return err;
}

bool ntfs_log_txn_is_empty(ntfs_log_txn_t *t)
{
	return !t || !t->nstaged;
}

int ntfs_log_txn_commit(ntfs_log_txn_t *t, uint64_t *first_lsn_out,
			uint64_t *last_lsn_out)
{
	ntfs_log_writer_t *w;
	uint8_t *e;
	size_t pos = 0;
	uint32_t appended = 0;
	uint64_t clsn = 0;
	int err = 0;	if (!t || t->done)
		return -EINVAL;
	w = t->w;
	t->done = true;
	/* The whole commit appends under the writer lock: the staged
	 * records, the open records, Commit, the periodic checkpoint
	 * and Forget all mutate the writer's cursor and tables, and
	 * the flush notification (Phase 4 step 2) takes the same lock
	 * from writeback. */
	pthread_mutex_lock(&w->lock);
	if (!t->nstaged) {
		/* Nothing was ever staged: free the empty entry. */
		lfs_table_free_idx(&w->trtbl, t->tid);
		if (first_lsn_out)
			*first_lsn_out = 0;
		if (last_lsn_out)
			*last_lsn_out = 0;
		txn_free(t);
		pthread_mutex_unlock(&w->lock);
		return 0;
	}
	/* The open records come first: replay's analysis needs the
	 * attributes registered before it can apply any data record
	 * (see txn_append_open_records). A failure here fails the
	 * commit; the caller falls back to an unjournaled operation
	 * rather than logging a transaction replay cannot apply. */
	err = txn_append_open_records(t);
	while (!err && pos < t->stage_len) {
		uint32_t len = lf_get32(t->stage + pos);
		uint64_t lsn;

		err = txn_append_one(t, t->stage + pos + 4, len, &lsn);
		if (err)
			break;
		appended++;
		pos += 4 + len;
	}
	if (!err) {
		/* Commit point: the single CommitTransaction record. Its
		 * undo_next points at the last data record, so an undo pass
		 * that somehow reaches it starts at the right place. */
		uint32_t n;
		uint8_t *ce;

		err = txn_build_crec(LOP_CommitTransaction, LOP_Noop, 0, 0,
				     0, 0, 0, 0, NULL, NULL, 0, NULL, 0,
				     &ce, &n);
		if (!err) {
			err = txn_append_retry(w, LFS_RECORD_TYPE_CLIENT,
					       t->tid, t->last_lsn, ce,
					       n, &clsn);
			free(ce);
		}
	}
	if (!err) {
		e = w->trtbl.buf + t->tid;
		e[TR_STATE] = TRANSACTION_COMMITTED;
		lf_put64(e + TR_PREV_LSN, clsn);
		lf_put64(e + TR_UNDO_NEXT_LSN, t->last_lsn);
		/* Phase 4 step 1: the checkpoint is periodic, not per
		 * commit (docs/JOURNAL-DESIGN.md §4.3). Replay walks forward
		 * from the last checkpoint through every later record,
		 * building the transaction and dirty-page tables as it
		 * goes, so a committed transaction without its own
		 * checkpoint still redoes — the only invisible case is a
		 * log with no checkpoint at all, which the first commit
		 * always prevents. (The Phase 2 comment that said a
		 * committed-but-uncheckpointed transaction is invisible
		 * was wrong in general; the proof is
		 * test_writer_periodic_checkpoint.) */
		w->commits_since_checkpoint++;
		if (!w->checkpointed ||
		    w->commits_since_checkpoint >= w->checkpoint_every)
			err = ntfs_log_writer_checkpoint(w, NULL);
	}
	if (!err) {
		/* Forget: the entry is freed for future checkpoints. The
		 * record is walked after the checkpoint, so analysis frees
		 * its own copy too. */
		uint32_t n;
		uint8_t *ce;

		err = txn_build_crec(LOP_ForgetTransaction, LOP_Noop, 0, 0,
				     0, 0, 0, 0, NULL, NULL, 0, NULL, 0,
				     &ce, &n);
		if (!err) {
			err = txn_append_retry(w, LFS_RECORD_TYPE_CLIENT,
					       t->tid, t->last_lsn, ce,
					       n, NULL);
			free(ce);
		}
		if (!err)
			lfs_table_free_idx(&w->trtbl, t->tid);
	}
	if (err && !appended)
		lfs_table_free_idx(&w->trtbl, t->tid);
	/* On failure with records appended, the transaction stays ACTIVE
	 * in the writer's table: its records are on the log and the next
	 * replay rolls them back. The handle is freed either way. */
	if (err)
		/* Sweep B4: the handle is freed either way, so a failed
		 * commit never appends again — drop the dirty-page
		 * entries it staged that no record referenced and no
		 * other live transaction staged. On success the entries
		 * stay (they are stamped and live); only the side-table
		 * keys are dropped. */
		writer_drop_unclaimed_staged(w, t->tid);
	else
		writer_drop_staged_keys(w, t->tid);
	if (first_lsn_out)
		*first_lsn_out = t->first_lsn;
	if (last_lsn_out)
		*last_lsn_out = clsn ? clsn : t->last_lsn;
	txn_free(t);
	pthread_mutex_unlock(&w->lock);
	return err;
}

uint32_t ntfs_log_txn_nstaged(ntfs_log_txn_t *t)
{
	return t ? t->nstaged : 0;
}

int ntfs_log_txn_abort(ntfs_log_txn_t *t)
{
	ntfs_log_writer_t *w;

	if (!t || t->done)
		return -EINVAL;
	w = t->w;
	t->done = true;
	/* Nothing was ever appended: staging was in memory only. */
	pthread_mutex_lock(&w->lock);
	/* Sweep B4: drop the dirty-page entries this transaction
	 * staged that no record ever referenced and no other live
	 * transaction staged (see writer_drop_unclaimed_staged). */
	writer_drop_unclaimed_staged(w, t->tid);
	lfs_table_free_idx(&w->trtbl, t->tid);
	pthread_mutex_unlock(&w->lock);
	txn_free(t);
	return 0;
}

int ntfs_log_txn_abort_append(ntfs_log_txn_t *t, uint32_t *tid_out)
{
	ntfs_log_writer_t *w;
	size_t pos = 0;
	uint32_t appended = 0;
	uint32_t tid;
	int err = 0;

	if (!t || t->done)
		return -EINVAL;
	w = t->w;
	tid = t->tid;
	t->done = true;
	/* The whole append runs under the writer lock, the commit
	 * order: the staged records, the open records and the
	 * table entry all mutate the writer's cursor and tables. */
	pthread_mutex_lock(&w->lock);
	if (!t->nstaged) {
		/* Nothing was ever staged: free the empty entry. */
		lfs_table_free_idx(&w->trtbl, tid);
		if (tid_out)
			*tid_out = 0;
		txn_free(t);
		pthread_mutex_unlock(&w->lock);
		return 0;
	}
	/* The open records come first, as in a commit: replay's
	 * analysis needs the attributes registered before it can
	 * apply any data record. */
	err = txn_append_open_records(t);
	while (!err && pos < t->stage_len) {
		uint32_t len = lf_get32(t->stage + pos);
		uint64_t lsn;

		err = txn_append_one(t, t->stage + pos + 4, len, &lsn);
		if (err)
			break;
		appended++;
		pos += 4 + len;
	}
	/* No CommitTransaction record and no Forget: the entry
	 * stays ACTIVE with its undo_next pointing at the last
	 * data record (txn_append_one maintains it), so the next
	 * replay's undo pass rolls these records back. On failure
	 * with nothing appended the entry is freed (an abort in
	 * all but name); on failure with records appended it stays
	 * ACTIVE, the failed-commit shape. */
	if (err && !appended)
		lfs_table_free_idx(&w->trtbl, tid);
	if (err)
		/* Sweep B4: the handle is freed either way, so a
		 * failed append never appends again — drop the
		 * dirty-page entries it staged that no record
		 * referenced and no other live transaction staged.
		 * On success the entries stay (they are stamped
		 * and live); only the side-table keys are dropped. */
		writer_drop_unclaimed_staged(w, tid);
	else
		writer_drop_staged_keys(w, tid);
	if (tid_out)
		*tid_out = (err && !appended) ? 0 : tid;
	txn_free(t);
	pthread_mutex_unlock(&w->lock);
	return err;
}

int ntfs_log_txn_forget_tid(ntfs_log_writer_t *w, uint32_t tid)
{
	uint8_t *e;
	uint8_t *ce;
	uint32_t n;
	uint64_t last_lsn;
	int err = 0;

	if (!w || !tid)
		return -EINVAL;
	pthread_mutex_lock(&w->lock);
	if (!lfs_table_entry_ok(&w->trtbl, tid)) {
		/* Already forgotten (or never existed): nothing
		 * to do. */
		pthread_mutex_unlock(&w->lock);
		return 0;
	}
	e = w->trtbl.buf + tid;
	if (e[TR_STATE] != TRANSACTION_ACTIVE) {
		/* Committed transactions forget themselves at
		 * commit; a second forget is a no-op. */
		pthread_mutex_unlock(&w->lock);
		return 0;
	}
	last_lsn = lf_get64(e + TR_UNDO_NEXT_LSN);
	err = txn_build_crec(LOP_ForgetTransaction, LOP_Noop, 0, 0,
			     0, 0, 0, 0, NULL, NULL, 0, NULL, 0,
			     &ce, &n);
	if (!err) {
		err = txn_append_retry(w, LFS_RECORD_TYPE_CLIENT,
				       tid, last_lsn, ce, n, NULL);
		free(ce);
	}
	if (!err)
		lfs_table_free_idx(&w->trtbl, tid);
	if (!err)
		/* Design §4.4: force a checkpoint after the
		 * forget, so it is durable before the caller
		 * relies on it. The writer lock is recursive,
		 * so this is safe while holding it. The Forget
		 * record itself is already on the log and
		 * effective on replay even if the checkpoint
		 * fails; the error is reported honestly. */
		err = ntfs_log_writer_checkpoint(w, NULL);
	pthread_mutex_unlock(&w->lock);
	return err;
}
