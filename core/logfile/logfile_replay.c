// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 TechTag GmbH
/*
 * $LogFile replay: ARIES-style analysis, redo and undo passes.
 *
 * Structure follows Paragon's fs/ntfs3/fslog.c log_replay()/do_action(),
 * with two deliberate differences:
 *
 *  1. Nothing is written while passes run. Every modification lands in an
 *     in-memory overlay (MFT records by number, clusters by LCN). Only when
 *     all three passes complete without an incoherence is the overlay
 *     flushed, in order, through the apply vtable. A dry run stops before
 *     the flush and hands back the plan.
 *  2. Any record that cannot be applied safely aborts the replay
 *     (needs_chkdsk). fslog.c skips such records and marks the volume dirty;
 *     we prefer to leave the volume untouched for chkdsk.
 */
#include "logfile_internal.h"

#define SPARSE_LCN	((uint64_t)-1)

/* ---- Overlay ----------------------------------------------------------- */

struct ovl_mft {
	uint64_t mft_no;
	uint8_t *rec;		/* deprotected record */
	bool dirty, bad;
	/* On-disk flags/sequence as first loaded (round 259): the
	 * dead-incarnation check must tell a record already free
	 * on disk from one this replay freed itself. */
	uint16_t init_flags, init_seq;
	bool init_valid;
};

struct ovl_clu {
	uint64_t lcn;
	uint8_t *data;
	bool dirty, used;
};

struct run {
	uint64_t vcn, lcn, len;	/* lcn == SPARSE_LCN for holes */
};

/* Cap on the $MFT:$DATA segment records an open attribute tracks
 * (round 55): one entry per segment record holding the attribute.
 * $MFT:$DATA rarely exceeds a handful of segments (each record
 * holds ~900 bytes of pairs); past the cap the extra segments are
 * simply not recorded, and the pairs-refresh check falls back to
 * the base record only for them. */
#define OA_MAX_SEGS 32

struct open_attr {
	bool loaded, failed;
	bool in_extent;		/* some runs came from an $ATTRIBUTE_LIST extent */
	uint64_t mft_no;
	uint32_t type;
	uint16_t name_len;	/* utf16 units */
	uint8_t name[2 * 255];
	uint32_t bytes_per_index;
	bool resident;
	uint64_t alloc_size, data_size;
	struct run *runs;
	uint32_t nruns, cap_runs;
	struct run *ovr;	/* per-vcn overrides from the dirty page table */
	uint32_t novr, cap_ovr;
	/* Segment records holding this attribute (round 55): the base
	 * record plus every $ATTRIBUTE_LIST extent record, with the
	 * segment's lowest VCN. The pairs-refresh check uses it to
	 * tell a $MFT:$DATA continuation segment in an extent record
	 * (whose pairs ARE $MFT:$DATA's runs) from another file's
	 * $DATA (whose pairs are not). */
	uint64_t seg_mft[OA_MAX_SEGS];
	uint64_t seg_vcn[OA_MAX_SEGS];
	uint32_t nseg;
};

/* Round 150: most Deallocates a single transaction can stage (the
 * driver frees at most one record per operation, plus the G40a
 * whole-record replacement's one). */
#define R150_MAX_PEND_DEALLOC 32

struct replay {
	ntfs_logfile_t *log;
	const struct ntfs_log_apply *ap;
	bool dry_run;
	struct ntfs_log_replay_result *res;
	uint32_t cs, rs;	/* cluster size, mft record size */

	struct ovl_mft *mft;
	uint32_t nmft, cap_mft;
	struct ovl_clu *clu;	/* open-addressing hash */
	uint32_t clu_cap, clu_used;

	struct open_attr *oa;	/* indexed by (offset - RT_HEADER_SIZE) / esize */
	uint32_t noa;

	struct open_attr mftdata;	/* $MFT:$DATA runs from record 0, for aliasing checks */
	bool mft_loaded;

	/* Round 150: Deallocates deferred to their transaction's
	 * Commit record (r150_defer_dealloc / r150_resolve_deallocs).
	 * At most one transaction's worth is ever pending: records
	 * are walked in LSN order and a transaction's records are
	 * contiguous, so the Commit record resolves everything
	 * pending. Overflow applies immediately (the old behavior). */
	struct r150_pend_dealloc {
		uint64_t mft_no;
		uint64_t lsn;		/* the Deallocate record's own LSN */
		uint32_t target_attr;	/* $MFT:$DATA open-attribute offset */
		uint64_t target_vcn;
		bool superseded;	/* an Initialize for this record
					 * followed in the same transaction */
	} pend_dealloc[R150_MAX_PEND_DEALLOC];
	uint32_t npend_dealloc;

	/* Round 286: conditional ClearBits undo. A compensating
	 * transaction (abort-append, rounds 199-206) stays ACTIVE
	 * while its allocations are live-owned; the forget sites
	 * (force-write, next begin, sync_fs) retire it once the
	 * layout is durable, but the layout can also land via
	 * fsync, eviction or sync_inodes — none of them forget —
	 * and a crash in the original microsecond gap between
	 * the layout flush and the Forget append has the same
	 * shape. Replay then undoes ClearBits over owned bits:
	 * hazard direction (double allocation). Volume-bitmap
	 * ClearBits undos are therefore deferred past the undo
	 * pass and applied conditional on ownership in the
	 * FINAL post-undo state (bmp_apply_deferred_clears):
	 * clear exactly the bits no in-use record references
	 * once redo+undo have settled. Final ownership is the
	 * discriminator pre-replay ownership is not — a normal
	 * ACTIVE transaction whose flushed layout the undo
	 * removes must still clear its bits (create cut points
	 * leaked when this was tried pre-replay, gate run 1),
	 * while a compensating layout that survives undo keeps
	 * its bits. Worst case degrades to the leaked-bit
	 * over-claim chkdsk reclaims. */
	struct bmp_undo_target {
		uint32_t tid;
		uint32_t ta;		/* open-attribute offset */
		uint64_t bit;		/* absolute bit in the bitmap */
		uint32_t bits;
	} *bmp_targets;
	uint32_t nbmp_targets, cap_bmp_targets;
	struct bmp_owned_range {
		uint32_t ta;
		uint64_t bit;
		uint64_t bits;
	} *bmp_owned;
	uint32_t nbmp_owned, cap_bmp_owned;
};

static int ovl_clu_grow(struct replay *r);

static struct ovl_clu *ovl_clu_find(struct replay *r, uint64_t lcn, bool create)
{
	uint32_t i, mask;

	if (!r->clu_cap) {
		if (!create || ovl_clu_grow(r))
			return NULL;
	}
	if (create && r->clu_used * 2 >= r->clu_cap && ovl_clu_grow(r))
		return NULL;
	mask = r->clu_cap - 1;
	i = (uint32_t)(lcn * 0x9E3779B97F4A7C15ull >> 32) & mask;
	for (;;) {
		struct ovl_clu *c = &r->clu[i];
		if (!c->used) {
			if (!create)
				return NULL;
			c->used = true;
			c->lcn = lcn;
			c->data = NULL;
			c->dirty = false;
			r->clu_used++;
			return c;
		}
		if (c->lcn == lcn)
			return c;
		i = (i + 1) & mask;
	}
}

static int ovl_clu_grow(struct replay *r)
{
	uint32_t ncap = r->clu_cap ? r->clu_cap * 2 : 1024;
	struct ovl_clu *old = r->clu;
	uint32_t ocap = r->clu_cap, i;

	r->clu = calloc(ncap, sizeof(*r->clu));
	if (!r->clu) {
		r->clu = old;
		return -ENOMEM;
	}
	r->clu_cap = ncap;
	r->clu_used = 0;
	for (i = 0; i < ocap; i++) {
		if (old[i].used) {
			struct ovl_clu *c = ovl_clu_find(r, old[i].lcn, true);
			c->data = old[i].data;
			c->dirty = old[i].dirty;
		}
	}
	free(old);
	return 0;
}

/* Cluster with data loaded (from overlay or device). */
static int ovl_get_cluster(struct replay *r, uint64_t lcn, struct ovl_clu **out)
{
	struct ovl_clu *c = ovl_clu_find(r, lcn, true);
	int err;

	if (!c)
		return -ENOMEM;
	if (!c->data) {
		c->data = malloc(r->cs);
		if (!c->data)
			return -ENOMEM;
		err = r->ap->read_clusters(r->ap->ctx, lcn, 1, c->data);
		if (err) {
			free(c->data);
			c->data = NULL;
			return lfs_seterr(r->log, err < 0 ? err : -EIO, "read cluster %llu failed",
					  (unsigned long long)lcn);
		}
	}
	*out = c;
	return 0;
}

static struct ovl_mft *ovl_mft_lookup(struct replay *r, uint64_t mft_no)
{
	uint32_t i;

	for (i = 0; i < r->nmft; i++)
		if (r->mft[i].mft_no == mft_no)
			return &r->mft[i];
	return NULL;
}

/*
 * MFT record from overlay or device, deprotected. If @init and the record
 * cannot be read or is not a FILE record, a zeroed record is returned
 * (InitializeFileRecordSegment overwrites it entirely).
 */
static int ovl_get_mft(struct replay *r, uint64_t mft_no, bool init, struct ovl_mft **out)
{
	struct ovl_mft *m = ovl_mft_lookup(r, mft_no);
	int err;

	if (m) {
		*out = m;
		return 0;
	}
	if (r->nmft == r->cap_mft) {
		uint32_t ncap = r->cap_mft ? r->cap_mft * 2 : 64;
		struct ovl_mft *n = realloc(r->mft, ncap * sizeof(*n));
		if (!n)
			return -ENOMEM;
		r->mft = n;
		r->cap_mft = ncap;
	}
	m = &r->mft[r->nmft];
	memset(m, 0, sizeof(*m));
	m->mft_no = mft_no;
	m->rec = malloc(r->rs);
	if (!m->rec)
		return -ENOMEM;
	err = r->ap->read_mft_record(r->ap->ctx, mft_no, m->rec);
	if (!err && lf_get32(m->rec) == LFS_MAGIC_FILE) {
		bool torn = false;
		err = lfs_fixup_post_read(m->rec, r->rs, LFS_SECTOR_SIZE, &torn);
		if (err || torn) {
			/* Unusable like a BAAD record; every op but Initialize refuses it. */
			lfs_msg(r->log, 1, "mft record %llu: %s update sequence array",
				(unsigned long long)mft_no, err ? "malformed" : "torn");
			m->bad = true;
			err = 0;
		}
	} else if (!err && lf_get32(m->rec) == LFS_MAGIC_BAAD) {
		m->bad = true;
	} else if (err || init) {
		if (!init) {
			free(m->rec);
			return lfs_seterr(r->log, -EIO, "read mft record %llu failed",
					  (unsigned long long)mft_no);
		}
		memset(m->rec, 0, r->rs);
		err = 0;
	}
	if (err) {
		free(m->rec);
		return err;
	}
	if (!m->bad && lf_get32(m->rec) == LFS_MAGIC_FILE) {
		m->init_flags = lf_get16(m->rec + MR_FLAGS);
		m->init_seq = lf_get16(m->rec + MR_SEQUENCE);
		m->init_valid = true;
	}
	r->nmft++;
	*out = m;
	return 0;
}

int lfs_plan_add(ntfs_logfile_t *log, const struct ntfs_log_plan_entry *e)
{
	if (log->plan_len == log->plan_cap) {
		uint32_t ncap = log->plan_cap ? log->plan_cap * 2 : 256;
		struct ntfs_log_plan_entry *n = realloc(log->plan, ncap * sizeof(*n));
		if (!n)
			return -ENOMEM;
		log->plan = n;
		log->plan_cap = ncap;
	}
	log->plan[log->plan_len++] = *e;
	return 0;
}

/*
 * do_action() result for a record that was examined and deliberately not
 * applied (target already carries a later lsn). Positive so callers can
 * tell it from success (0) and errors (< 0) and keep the redo/undo counts
 * honest.
 */
#define LFS_SKIPPED 1

static int plan_skip(struct replay *r, uint64_t lsn, uint16_t op, bool undo, const char *why)
{
	struct ntfs_log_plan_entry e;
	int err;

	memset(&e, 0, sizeof(e));
	e.kind = NTFS_PLAN_SKIPPED;
	e.lsn = lsn;
	e.op = op;
	e.undo = undo;
	snprintf(e.why, sizeof(e.why), "%s", why);
	err = lfs_plan_add(r->log, &e);
	return err ? err : LFS_SKIPPED;
}

/* ---- Round 150: LSN-based Deallocate skip ----------------------- */
/*
 * A Deallocate's effect-based application transiently frees its
 * record in the replay overlay; a later record in the window that
 * must load the record via oa_load then fails check_file_record
 * (round 133). The Deallocate is often STALE: its record was
 * re-allocated by a later transaction and flushed, so the on-disk
 * record is already the new incarnation and the free must not
 * apply at all.
 *
 * The discriminator is the transaction's commit LSN, not the
 * Deallocate record's own LSN: the live commit stamps MR_LSN =
 * last_lsn(T) (the Commit record's own LSN) into each record the
 * transaction touched, while the flag clear itself happens at
 * evict, after the commit — so a record flushed after the commit
 * carries an MR_LSN that claims this effect while the flag is
 * still set, and comparing against the Deallocate record's LSN
 * would wrongly skip a live free (the stale-flush race: on-disk
 * MR_LSN == last_lsn(T) is the deleted file's own incarnation,
 * and skipping there leaves the flag set on a record with no
 * $FILE_NAME, which ntfsck fails).
 *
 * The rule, resolved at the transaction's Commit record where
 * last_lsn(T) is known (it IS the Commit record's LSN):
 *   - superseded (an Initialize for the same record followed in
 *     this transaction, the G40a whole-record replacement): skip.
 *   - overlay MR_LSN > last_lsn(T): the record was re-allocated
 *     by a later committed transaction and flushed; the
 *     Deallocate is stale: skip. The overlay MR_LSN is a sound
 *     proxy for the on-disk MR_LSN here: the overlay starts as
 *     the on-disk bytes and the high-water stamp only moves it
 *     forward to applied records' LSNs, all of which are <
 *     last_lsn(T) at Commit time (this transaction's own records
 *     and earlier ones) — so overlay MR_LSN > last_lsn(T) iff
 *     on-disk MR_LSN > last_lsn(T).
 *   - otherwise: apply (clear IN_USE, bump the sequence, stamp
 *     MR_LSN to the Deallocate record's LSN, as the old path did).
 *
 * This fixes the transient window ONLY when the new incarnation
 * is already on disk. When it is not (on-disk MR_LSN <=
 * last_lsn(T)), a load before the Initialize cannot succeed
 * regardless of the skip — the overlay record lacks the new
 * attribute — and the staging order (Initialize first) or the
 * round-133 flush-before-commit workaround remains necessary.
 * The undo pass never defers: a Deallocate reached as an undo op
 * applies immediately, as before.
 */
static bool r150_defer_dealloc(struct replay *r, uint64_t mft_no,
			       uint64_t lsn, uint32_t target_attr,
			       uint64_t target_vcn)
{
	struct r150_pend_dealloc *p;

	if (r->npend_dealloc >= R150_MAX_PEND_DEALLOC)
		return false;
	p = &r->pend_dealloc[r->npend_dealloc++];
	p->mft_no = mft_no;
	p->lsn = lsn;
	p->target_attr = target_attr;
	p->target_vcn = target_vcn;
	p->superseded = false;
	return true;
}

static void r150_mark_superseded(struct replay *r, uint64_t mft_no)
{
	uint32_t i;

	for (i = 0; i < r->npend_dealloc; i++)
		if (r->pend_dealloc[i].mft_no == mft_no)
			r->pend_dealloc[i].superseded = true;
}

/* ---- NTFS structure helpers ------------------------------------------- */

static bool mft_ref_no(const uint8_t *ref, uint64_t *no, uint16_t *seq)
{
	*no = lf_get32(ref) | ((uint64_t)lf_get16(ref + 4) << 32);
	if (seq)
		*seq = lf_get16(ref + 6);
	return true;
}

/* Validate an MFT record enough to walk its attributes safely.
 * Structure only: FILE magic, USA fixup bounds, attribute offsets,
 * bytes allocated/in use, and the attribute walk. Deliberately no
 * IN_USE gate -- see check_file_record for the gated wrapper. */
bool check_file_record_struct(const uint8_t *rec, uint32_t rs)
{
	uint16_t fo = lf_get16(rec + MR_USA_OFS), fn = lf_get16(rec + MR_USA_COUNT);
	uint16_t ao = lf_get16(rec + MR_ATTRS_OFFSET);
	uint32_t used = lf_get32(rec + MR_BYTES_IN_USE);
	uint32_t off;

	if (lf_get32(rec) != LFS_MAGIC_FILE)
		return false;
	if (fo > LFS_SECTOR_SIZE - ((rs >> LFS_SECTOR_SHIFT) + 1) * 2 ||
	    (uint32_t)(fn - 1) * LFS_SECTOR_SIZE != rs)
		return false;
	if (ao < MR_FIXUP_OFFSET_1 || ao > rs - AT_RESIDENT_SIZE || (ao & 7))
		return false;
	if (lf_get32(rec + MR_BYTES_ALLOCATED) != rs || used > rs || used < ao)
		return false;
	for (off = ao;;) {
		uint32_t type, len;
		if (off + 4 > rs)
			return false;
		type = lf_get32(rec + off + AT_TYPE);
		if (type == ATTR_TYPE_END)
			break;
		if (off + AT_RESIDENT_SIZE > rs)
			return false;
		len = lf_get32(rec + off + AT_LENGTH);
		if (len < AT_RESIDENT_SIZE || (len & 7) || off + len > rs)
			return false;
		if (rec[off + AT_NAME_LENGTH] &&
		    lf_get16(rec + off + AT_NAME_OFFSET) + rec[off + AT_NAME_LENGTH] * 2u > len)
			return false;
		if (rec[off + AT_NON_RESIDENT] == 0) {
			uint32_t vl = lf_get32(rec + off + AT_VALUE_LENGTH);
			uint16_t vo = lf_get16(rec + off + AT_VALUE_OFFSET);
			if (vl >= len || vo + vl > len)
				return false;
		} else if (rec[off + AT_NON_RESIDENT] == 1) {
			if (len < AT_NONRESIDENT_SIZE)
				return false;
			if (lf_get16(rec + off + AT_MAPPING_PAIRS_OFFSET) > len)
				return false;
			if (lf_get64(rec + off + AT_LOWEST_VCN) > lf_get64(rec + off + AT_HIGHEST_VCN) + 1)
				return false;
		} else {
			return false;
		}
		off += len;
	}
	return used >= off + 4;
}

/* The IN_USE-requiring wrapper: the replay and check A call sites
 * keep exactly their old behaviour. A freed record fails here even
 * when its bytes are still structurally valid. */
bool check_file_record(const uint8_t *rec, uint32_t rs)
{
	if (!(lf_get16(rec + MR_FLAGS) & MFT_RECORD_IN_USE))
		return false;
	return check_file_record_struct(rec, rs);
}

/* Does record_off point exactly at an attribute boundary in @rec? */
static bool check_if_attr(const uint8_t *rec, uint32_t rs, uint16_t ro)
{
	uint32_t o = lf_get16(rec + MR_ATTRS_OFFSET);

	while (o < ro) {
		uint32_t asize;
		if (o + 8 > rs)
			return false;
		if (lf_get32(rec + o + AT_TYPE) == ATTR_TYPE_END)
			break;
		asize = lf_get32(rec + o + AT_LENGTH);
		if (!asize)
			break;
		o += asize;
	}
	return o == ro;
}

/*
 * Round 269: find an attribute in @rec byte-identical to the
 * CreateAttribute payload @data (the resident INDEXED flag aside:
 * the staging copy carries it to key the link-count bump, the
 * on-disk attribute does not). Returns its offset, or -1 when no
 * such attribute is present or the payload is not a well-formed
 * attribute. The instance id is part of the comparison, so a
 * same-type/same-value attribute from another incarnation never
 * matches.
 */
static int find_identical_attr(const uint8_t *rec, uint32_t rs,
			       const uint8_t *data, uint32_t dlen)
{
	uint32_t asize, used, o;

	if (dlen < AT_RESIDENT_SIZE)
		return -1;
	asize = lf_get32(data + AT_LENGTH);
	if ((asize & 7) || asize < AT_RESIDENT_SIZE || asize > dlen ||
	    asize > rs)
		return -1;
	used = lf_get32(rec + MR_BYTES_IN_USE);
	if (used > rs)
		used = rs;
	o = lf_get16(rec + MR_ATTRS_OFFSET);
	while (o + 8 <= used) {
		uint32_t len = lf_get32(rec + o + AT_LENGTH);

		if (lf_get32(rec + o + AT_TYPE) == ATTR_TYPE_END)
			break;
		if ((len & 7) || len < AT_RESIDENT_SIZE || o + len > used)
			break;
		if (len == asize &&
		    !memcmp(rec + o, data, AT_RES_FLAGS) &&
		    (rec[o + AT_RES_FLAGS] == data[AT_RES_FLAGS] ||
		     (!data[AT_NON_RESIDENT] &&
		      ((rec[o + AT_RES_FLAGS] ^ data[AT_RES_FLAGS]) &
		       ~ATTR_RES_FLAG_INDEXED) == 0)) &&
		    !memcmp(rec + o + AT_RES_FLAGS + 1,
			    data + AT_RES_FLAGS + 1,
			    asize - AT_RES_FLAGS - 1))
			return (int)o;
		o += len;
	}
	return -1;
}

/*
 * Round 273: the UpdateResidentValue / WriteEndOfFileRecordSegment
 * mirror of find_identical_attr. Those opcodes carry no attribute
 * identity, but the opposite payload is the exact pre-image, so
 * when the staged offset no longer points at the target (the
 * round-269 abort-append + force-write compaction) a unique match
 * of one side's payload identifies it: applied-side match means
 * the flush already landed the update, pre-image match means
 * apply there. Identity must be strong, because a wrong match
 * writes into the wrong attribute where refusing would only lose
 * the journal: resident attributes only, payload at least 8
 * bytes, value bounds and attribute length exactly consistent,
 * and the match unique in the record (ambiguity is reported and
 * the caller keeps the plain path / refusal). A length-changing
 * update additionally requires the payload to reach the end of
 * the value, since the resize arithmetic derives the new length
 * from the payload end. Short field updates (a 1-byte bitmap
 * clear, a 4-byte security_id) stay fail-closed as before.
 */
static int find_resident_value(const uint8_t *rec, uint32_t rs,
			       uint16_t aoff, const uint8_t *data,
			       uint32_t dlen, bool tail_exact,
			       uint16_t exclude, bool *ambiguous)
{
	uint32_t used, o;
	int found = -1;

	*ambiguous = false;
	if (dlen < 8)
		return -1;
	used = lf_get32(rec + MR_BYTES_IN_USE);
	if (used > rs)
		used = rs;
	o = lf_get16(rec + MR_ATTRS_OFFSET);
	while (o + 8 <= used) {
		uint32_t len = lf_get32(rec + o + AT_LENGTH);
		const uint8_t *attr = rec + o;
		uint32_t voff, vlen;

		if (lf_get32(attr + AT_TYPE) == ATTR_TYPE_END)
			break;
		if ((len & 7) || len < AT_RESIDENT_SIZE || o + len > used)
			break;
		if (o != exclude && !attr[AT_NON_RESIDENT]) {
			voff = lf_get16(attr + AT_VALUE_OFFSET);
			vlen = lf_get32(attr + AT_VALUE_LENGTH);
			if (voff >= AT_RESIDENT_SIZE && aoff >= voff &&
			    aoff + dlen <= voff + vlen &&
			    len == LF_ALIGN8(voff + vlen) &&
			    (!tail_exact ||
			     (aoff + dlen == voff + vlen &&
			      len == LF_ALIGN8(aoff + dlen))) &&
			    !memcmp(attr + aoff, data, dlen)) {
				if (found >= 0) {
					*ambiguous = true;
					return -1;
				}
				found = (int)o;
			}
		}
		o += len;
	}
	return found;
}

/*
 * Round 273: WriteEndOfFileRecordSegment identity. The payload is
 * the whole record tail from some attribute to the END marker, so
 * a unique boundary whose tail to bytes_in_use equals one side's
 * payload exactly (END marker included) identifies the target the
 * same way. Our writer never stages this opcode; it arrives in
 * foreign logs, where the same flush-then-pin shape applies.
 */
static int find_record_tail(const uint8_t *rec, uint32_t rs,
			    const uint8_t *data, uint32_t dlen,
			    uint16_t exclude, bool *ambiguous)
{
	uint32_t used, o;
	int found = -1;

	*ambiguous = false;
	if (dlen < AT_RESIDENT_SIZE + 8 ||
	    lf_get32(data + dlen - 8) != ATTR_TYPE_END)
		return -1;
	used = lf_get32(rec + MR_BYTES_IN_USE);
	if (used > rs)
		used = rs;
	o = lf_get16(rec + MR_ATTRS_OFFSET);
	while (o + 8 <= used) {
		uint32_t len = lf_get32(rec + o + AT_LENGTH);

		if (lf_get32(rec + o + AT_TYPE) == ATTR_TYPE_END)
			break;
		if ((len & 7) || len < AT_RESIDENT_SIZE || o + len > used)
			break;
		if (o != exclude && LF_ALIGN8(o + dlen) == used &&
		    o + dlen <= rs && !memcmp(rec + o, data, dlen)) {
			if (found >= 0) {
				*ambiguous = true;
				return -1;
			}
			found = (int)o;
		}
		o += len;
	}
	return found;
}

/*
 * Round 275: the UpdateMappingPairs / SetNewAttributeSizes mirror
 * of find_resident_value. Neither opcode carries attribute
 * identity, but each payload is the exact state one side writes:
 * the mapping-pairs header (flags, name_off, pairs_off) plus the
 * pairs, from which highest_vcn is derived; or the four sizes.
 * When the staged offset no longer points at the target (the
 * round-269 abort-append + force-write compaction) a unique
 * non-resident attribute matching one side exactly identifies
 * it: applied-side match means the flush already landed the
 * update, pre-image match means apply there. Identity must be
 * strong, because a wrong match writes into the wrong attribute
 * where refusing would only lose the journal: every field the
 * opcode writes must match, the pairs tail past the payload must
 * be zero slack, highest_vcn must be the value the pairs derive,
 * and the match must be unique in the record (ambiguity is
 * reported and the caller keeps the plain path / refusal).
 * Sizes are low-entropy, so a sizes update with an all-zero side
 * (truncate to empty, extend from empty) is not recoverable and
 * stays fail-closed as before.
 */
static int decode_mapping_pairs(struct open_attr *oa, const uint8_t *mp,
				uint32_t mp_len, uint64_t svcn);

static bool mapping_pairs_state_matches(const uint8_t *attr,
					const uint8_t *data, uint32_t dlen)
{
	struct open_attr tmp;
	uint16_t poff;
	uint32_t pairs_len, len, i;
	bool ok;

	if (dlen < MP_HDR_SIZE + 1 || !attr[AT_NON_RESIDENT])
		return false;
	poff = lf_get16(data + MP_HDR_PAIRS_OFF);
	pairs_len = dlen - MP_HDR_SIZE;
	len = lf_get32(attr + AT_LENGTH);
	if (poff < AT_NONRESIDENT_SIZE || len < poff + pairs_len ||
	    lf_get16(attr + AT_FLAGS) != lf_get16(data + MP_HDR_FLAGS) ||
	    lf_get16(attr + AT_NAME_OFFSET) !=
		    lf_get16(data + MP_HDR_NAME_OFF) ||
	    lf_get16(attr + AT_MAPPING_PAIRS_OFFSET) != poff ||
	    memcmp(attr + poff, data + MP_HDR_SIZE, pairs_len))
		return false;
	for (i = poff + pairs_len; i < len; i++)
		if (attr[i])
			return false;
	memset(&tmp, 0, sizeof(tmp));
	if (decode_mapping_pairs(&tmp, data + MP_HDR_SIZE, pairs_len,
				 lf_get64(attr + AT_LOWEST_VCN))) {
		free(tmp.runs);
		return false;
	}
	ok = tmp.nruns ?
		     lf_get64(attr + AT_HIGHEST_VCN) ==
			     tmp.runs[tmp.nruns - 1].vcn +
				     tmp.runs[tmp.nruns - 1].len - 1 :
		     lf_get64(attr + AT_HIGHEST_VCN) ==
			     lf_get64(attr + AT_LOWEST_VCN) - 1;
	free(tmp.runs);
	return ok;
}

static bool attr_sizes_state_matches(const uint8_t *attr,
				     const uint8_t *data, uint32_t dlen)
{
	if (dlen < 0x18 || !attr[AT_NON_RESIDENT])
		return false;
	if (lf_get64(attr + AT_ALLOCATED_SIZE) != lf_get64(data + NAS_ALLOC) ||
	    lf_get64(attr + AT_INITIALIZED_SIZE) != lf_get64(data + NAS_VALID) ||
	    lf_get64(attr + AT_DATA_SIZE) != lf_get64(data + NAS_DATA))
		return false;
	/* compressed_size is written only in the long form; a
	 * short-form attribute cannot carry a nonzero total, so a
	 * payload claiming one does not describe it. */
	if (lf_get16(attr + AT_MAPPING_PAIRS_OFFSET) >= AT_NONRESIDENT_EX_SIZE)
		return dlen < NAS_SIZE ||
		       lf_get64(attr + AT_COMPRESSED_SIZE) ==
			       lf_get64(data + NAS_TOTAL);
	return dlen < NAS_SIZE || lf_get64(data + NAS_TOTAL) == 0;
}

static int find_nonresident_state(const uint8_t *rec, uint32_t rs,
				  const uint8_t *data, uint32_t dlen,
				  uint16_t exclude, bool *ambiguous,
				  bool (*match)(const uint8_t *,
						const uint8_t *, uint32_t))
{
	uint32_t used, o;
	int found = -1;

	*ambiguous = false;
	used = lf_get32(rec + MR_BYTES_IN_USE);
	if (used > rs)
		used = rs;
	o = lf_get16(rec + MR_ATTRS_OFFSET);
	while (o + 8 <= used) {
		uint32_t len = lf_get32(rec + o + AT_LENGTH);

		if (lf_get32(rec + o + AT_TYPE) == ATTR_TYPE_END)
			break;
		if ((len & 7) || len < AT_RESIDENT_SIZE || o + len > used)
			break;
		if (o != exclude && match(rec + o, data, dlen)) {
			if (found >= 0) {
				*ambiguous = true;
				return -1;
			}
			found = (int)o;
		}
		o += len;
	}
	return found;
}

static bool check_if_index_root(const uint8_t *rec, uint32_t rs, uint16_t ro)
{
	return check_if_attr(rec, rs, ro) && ro + 8 <= rs &&
	       lf_get32(rec + ro + AT_TYPE) == ATTR_TYPE_INDEX_ROOT &&
	       rec[ro + AT_NON_RESIDENT] == 0;
}

/* Index header checks (ntfs3 check_index_header). */
static bool check_index_header(const uint8_t *hdr, uint32_t bytes)
{
	uint32_t de_off = lf_get32(hdr + IH_ENTRIES_OFFSET);
	uint32_t used = lf_get32(hdr + IH_INDEX_LENGTH);
	uint32_t total = lf_get32(hdr + IH_ALLOCATED_SIZE);
	bool sub = lf_get32(hdr + IH_FLAGS) & INDEX_HDR_HAS_SUBNODES;
	uint32_t min_de = IE_MIN_SIZE + (sub ? 8 : 0);
	uint32_t o;

	if (bytes < IH_SIZE || de_off > bytes - min_de || used > bytes || total > bytes ||
	    de_off + min_de > used || used > total)
		return false;
	for (o = de_off;;) {
		uint16_t esize;
		if (o + IE_MIN_SIZE > used)
			return false;
		esize = lf_get16(hdr + o + IE_LENGTH);
		if (esize < min_de || o + esize > used)
			return false;
		if (((lf_get16(hdr + o + IE_FLAGS) & INDEX_ENTRY_NODE) != 0) != sub)
			return false;
		if (lf_get16(hdr + o + IE_FLAGS) & INDEX_ENTRY_END)
			break;
		o += esize;
	}
	return true;
}

static bool check_index_buffer(const uint8_t *ib, uint32_t bytes)
{
	uint16_t fo, fn;

	if (lf_get32(ib) != LFS_MAGIC_INDX)
		return false;
	fo = lf_get16(ib + IB_USA_OFS);
	fn = lf_get16(ib + IB_USA_COUNT);
	if (fo > LFS_SECTOR_SIZE - ((bytes >> LFS_SECTOR_SHIFT) + 1) * 2)
		return false;
	if ((uint32_t)(fn - 1) * LFS_SECTOR_SIZE != bytes)
		return false;
	return check_index_header(ib + IB_INDEX_HEADER, bytes - IB_INDEX_HEADER);
}

/* Is @ao an entry boundary inside the index root at @attr? */
static bool check_if_root_index(const uint8_t *attr, uint16_t ao)
{
	uint32_t asize = lf_get32(attr + AT_LENGTH);
	uint16_t vo = lf_get16(attr + AT_VALUE_OFFSET);
	const uint8_t *hdr = attr + vo + IR_INDEX_HEADER;
	uint32_t de_off = lf_get32(hdr + IH_ENTRIES_OFFSET);
	uint32_t o = vo + IR_INDEX_HEADER + de_off;

	while (o < ao) {
		uint16_t esize;
		if (o + IE_MIN_SIZE >= asize)
			break;
		esize = lf_get16(attr + o + IE_LENGTH);
		if (!esize)
			break;
		o += esize;
	}
	return o == ao;
}

static bool check_if_alloc_index(const uint8_t *ib, uint32_t attr_off)
{
	const uint8_t *hdr = ib + IB_INDEX_HEADER;
	uint32_t de_off = lf_get32(hdr + IH_ENTRIES_OFFSET);
	uint32_t used = lf_get32(hdr + IH_INDEX_LENGTH);
	uint32_t o = IB_INDEX_HEADER + de_off;

	while (o < attr_off) {
		uint16_t esize;
		if (de_off + IE_MIN_SIZE > used)
			break;
		esize = lf_get16(hdr + de_off + IE_LENGTH);
		if (!esize)
			break;
		o += esize;
		de_off += esize;
	}
	return o == attr_off;
}

/* Is the entry in @data (an AddIndexEntryAllocation redo payload)
 * already present in the index block @ib? (round 88, G33 (A).)
 *
 * The commit-time LSN stamp normally lets the replay skip an Add
 * whose block was already flushed, but a writeback can flush the
 * block between the live add and the stamp, leaving the block with
 * the new entry and a stale LSN. Re-applying the Add would then
 * duplicate the entry (or refuse for want of room). The entry is
 * identified by its file reference, its parent directory reference
 * and its name — the fields a later $FILE_NAME update does not
 * change. A match means the Add is already applied: skip it.
 */
static bool index_entry_already_present(const uint8_t *ib,
					const uint8_t *data, uint32_t dlen)
{
	const uint8_t *hdr = ib + IB_INDEX_HEADER;
	uint32_t de_off = lf_get32(hdr + IH_ENTRIES_OFFSET);
	uint32_t used = lf_get32(hdr + IH_INDEX_LENGTH);
	const uint8_t *dkey, *dname;
	uint16_t dkey_len;
	uint8_t dname_len;
	uint32_t o = de_off;

	if (dlen < IE_KEY + 66 + 2)
		return false;
	dkey = data + IE_KEY;
	dkey_len = lf_get16(data + IE_KEY_LENGTH);
	if (dkey_len < 66 || IE_KEY + dkey_len > dlen)
		return false;
	dname_len = dkey[64];
	if (66 + (uint32_t)dname_len * 2 > dkey_len)
		return false;
	dname = dkey + 66;
	while (o + IE_MIN_SIZE <= used) {
		const uint8_t *e = hdr + o;
		uint16_t esize = lf_get16(e + IE_LENGTH);
		uint16_t ekey_len;
		const uint8_t *ekey;
		uint8_t ename_len;

		if (esize < IE_MIN_SIZE || o + esize > used)
			return false;
		if (lf_get16(e + IE_FLAGS) & INDEX_ENTRY_END)
			break;
		ekey_len = lf_get16(e + IE_KEY_LENGTH);
		if (ekey_len >= 66 && IE_KEY + ekey_len <= esize) {
			ekey = e + IE_KEY;
			ename_len = ekey[64];
			if (ename_len == dname_len &&
			    66 + (uint32_t)ename_len * 2 <= ekey_len &&
			    memcmp(e, data, 8) == 0 &&
			    memcmp(ekey, dkey, 8) == 0 &&
			    memcmp(ekey + 66, dname,
				   (size_t)dname_len * 2) == 0)
				return true;
		}
		o += esize;
	}
	return false;
}

/* Grow/shrink an attribute record inside an MFT record. */
static void change_attr_size(uint8_t *rec, uint8_t *attr, uint32_t nsize)
{
	uint32_t asize = lf_get32(attr + AT_LENGTH);
	uint32_t used = lf_get32(rec + MR_BYTES_IN_USE);
	uint32_t next_off = (uint32_t)(attr - rec) + asize;

	memmove(attr + nsize, attr + asize, used - next_off);
	lf_put32(rec + MR_BYTES_IN_USE, used + nsize - asize);
	lf_put32(attr + AT_LENGTH, nsize);
}

/* Bitmap set/clear on little-endian bit order. */
static void bitmap_op(uint8_t *bm, uint32_t bit, uint32_t nbits, bool set)
{
	while (nbits--) {
		if (set)
			bm[bit >> 3] |= (uint8_t)(1u << (bit & 7));
		else
			bm[bit >> 3] &= (uint8_t)~(1u << (bit & 7));
		bit++;
	}
}

/* ---- Run lists --------------------------------------------------------- */

static int runs_add(struct run **runs, uint32_t *n, uint32_t *cap, uint64_t vcn, uint64_t lcn, uint64_t len)
{
	if (*n == *cap) {
		uint32_t ncap = *cap ? *cap * 2 : 16;
		struct run *nr = realloc(*runs, ncap * sizeof(*nr));
		if (!nr)
			return -ENOMEM;
		*runs = nr;
		*cap = ncap;
	}
	(*runs)[*n].vcn = vcn;
	(*runs)[*n].lcn = lcn;
	(*runs)[*n].len = len;
	(*n)++;
	return 0;
}

/* Decode NTFS mapping pairs starting at svcn. */
static int decode_mapping_pairs(struct open_attr *oa, const uint8_t *mp, uint32_t mp_len, uint64_t svcn)
{
	uint64_t vcn = svcn;
	int64_t lcn = 0;
	uint32_t i = 0;

	while (i < mp_len && mp[i]) {
		uint8_t hdr = mp[i++];
		uint8_t ls = hdr & 0xf, os = hdr >> 4;
		uint64_t len = 0;
		int64_t delta = 0;
		uint32_t k;
		int err;

		if (!ls || ls > 8 || os > 8 || i + ls + os > mp_len)
			return -EINVAL;
		for (k = 0; k < ls; k++)
			len |= (uint64_t)mp[i + k] << (8 * k);
		i += ls;
		if (!len)
			return -EINVAL;
		if (os) {
			for (k = 0; k < os; k++)
				delta |= (int64_t)mp[i + k] << (8 * k);
			if (mp[i + os - 1] & 0x80)
				delta |= -((int64_t)1 << (8 * os));
			i += os;
			lcn += delta;
			if (lcn < 0)
				return -EINVAL;
			err = runs_add(&oa->runs, &oa->nruns, &oa->cap_runs, vcn, (uint64_t)lcn, len);
		} else {
			err = runs_add(&oa->runs, &oa->nruns, &oa->cap_runs, vcn, SPARSE_LCN, len);
		}
		if (err)
			return err;
		vcn += len;
	}
	return 0;
}

/* Run list only: what the attribute's own mapping pairs say. */
static bool run_lookup_mapped(const struct open_attr *oa, uint64_t vcn, uint64_t *lcn)
{
	uint32_t i;

	for (i = 0; i < oa->nruns; i++) {
		const struct run *rl = &oa->runs[i];
		if (vcn >= rl->vcn && vcn < rl->vcn + rl->len) {
			*lcn = rl->lcn == SPARSE_LCN ? SPARSE_LCN : rl->lcn + (vcn - rl->vcn);
			return true;
		}
	}
	return false;
}

/* Dirty-page overrides (LCNs logged by NTFS) take precedence over the run list. */
static bool run_lookup(const struct open_attr *oa, uint64_t vcn, uint64_t *lcn)
{
	uint32_t i;

	for (i = 0; i < oa->novr; i++) {
		if (oa->ovr[i].vcn == vcn) {
			*lcn = oa->ovr[i].lcn;
			return true;
		}
	}
	return run_lookup_mapped(oa, vcn, lcn);
}

static bool oa_is_mft_data(const struct open_attr *oa)
{
	return oa->mft_no == 0 && oa->type == ATTR_TYPE_DATA && !oa->name_len;
}

static int run_override(struct open_attr *oa, uint64_t vcn, uint64_t lcn)
{
	uint32_t i;

	for (i = 0; i < oa->novr; i++) {
		if (oa->ovr[i].vcn == vcn) {
			oa->ovr[i].lcn = lcn;
			return 0;
		}
	}
	return runs_add(&oa->ovr, &oa->novr, &oa->cap_ovr, vcn, lcn, 1);
}

/* Read/write @bytes of an attribute at byte offset @vbo through its runs. */
static int attr_io(struct replay *r, struct open_attr *oa, uint64_t vbo, uint8_t *buf, uint32_t bytes,
		   bool write, uint64_t *first_lcn)
{
	uint32_t cs = r->cs;

	if (first_lcn)
		*first_lcn = SPARSE_LCN;
	while (bytes) {
		uint64_t vcn = vbo / cs, lcn;
		uint32_t off = (uint32_t)(vbo % cs);
		uint32_t n = cs - off < bytes ? cs - off : bytes;
		struct ovl_clu *c;
		int err;

		if (!run_lookup(oa, vcn, &lcn) || lcn == SPARSE_LCN)
			return lfs_seterr(r->log, -EINVAL, "attribute vcn %llu unmapped", (unsigned long long)vcn);
		if (first_lcn && *first_lcn == SPARSE_LCN)
			*first_lcn = lcn;
		err = ovl_get_cluster(r, lcn, &c);
		if (err)
			return err;
		if (write) {
			memcpy(c->data + off, buf, n);
			c->dirty = true;
		} else {
			memcpy(buf, c->data + off, n);
		}
		buf += n;
		bytes -= n;
		vbo += n;
	}
	return 0;
}

/* ---- Open attributes --------------------------------------------------- */

static uint8_t *oa_entry(struct replay *r, uint32_t off)
{
	if (!lfs_table_entry_ok(&r->log->oatbl, off))
		return NULL;
	return r->log->oatbl.buf + off;
}

static struct open_attr *oa_slot(struct replay *r, uint32_t off)
{
	uint32_t idx;

	if (!r->log->oatbl.buf || off < RT_HEADER_SIZE)
		return NULL;
	idx = (off - RT_HEADER_SIZE) / lfs_table_esize(&r->log->oatbl);
	if (idx >= r->noa)
		return NULL;
	return &r->oa[idx];
}

static bool attr_matches(const uint8_t *attr, uint32_t type, const uint8_t *name, uint16_t name_len)
{
	if (lf_get32(attr + AT_TYPE) != type || attr[AT_NAME_LENGTH] != name_len)
		return false;
	return !name_len || !memcmp(attr + lf_get16(attr + AT_NAME_OFFSET), name, name_len * 2u);
}

static int oa_load_extent(struct replay *r, struct open_attr *oa, const uint8_t *attr)
{
	uint32_t alen = lf_get32(attr + AT_LENGTH);
	uint16_t mpo;

	if (attr[AT_NON_RESIDENT] == 0) {
		oa->resident = true;
		oa->data_size = lf_get32(attr + AT_VALUE_LENGTH);
		return 0;
	}
	mpo = lf_get16(attr + AT_MAPPING_PAIRS_OFFSET);
	if (mpo >= alen)
		return -EINVAL;
	if (!lf_get64(attr + AT_LOWEST_VCN)) {
		oa->alloc_size = lf_get64(attr + AT_ALLOCATED_SIZE);
		oa->data_size = lf_get64(attr + AT_DATA_SIZE);
	}
	return decode_mapping_pairs(oa, attr + mpo, alen - mpo, lf_get64(attr + AT_LOWEST_VCN));
}

/* Record one segment record holding this attribute (round 55).
 * No-op past the cap or for a duplicate. Only non-resident
 * attributes have runs, so only those are recorded. */
static void oa_record_seg(struct open_attr *oa, uint64_t mft_no, uint64_t lowest_vcn)
{
	uint32_t i;

	for (i = 0; i < oa->nseg; i++)
		if (oa->seg_mft[i] == mft_no && oa->seg_vcn[i] == lowest_vcn)
			return;
	if (oa->nseg >= OA_MAX_SEGS)
		return;
	oa->seg_mft[oa->nseg] = mft_no;
	oa->seg_vcn[oa->nseg] = lowest_vcn;
	oa->nseg++;
}

/* Is (mft_no, lowest_vcn) a segment of this open attribute? */
static bool oa_seg_contains(const struct open_attr *oa, uint64_t mft_no, uint64_t lowest_vcn)
{
	uint32_t i;

	for (i = 0; i < oa->nseg; i++)
		if (oa->seg_mft[i] == mft_no && oa->seg_vcn[i] == lowest_vcn)
			return true;
	return false;
}

/* Rebuild an open attribute's run union from the overlay records of
 * its segments (round 55): after a pairs update to one segment, the
 * union is all segments' runs together, not the updated segment's
 * runs alone — replacing it with one segment's runs would drop the
 * other segments' VCNs and unmap their records. Reads each segment
 * record from the overlay (so it sees pairs already applied by
 * earlier records of this replay) and re-decodes its pairs. */
static int oa_rebuild_runs(struct replay *r, struct open_attr *oa)
{
	uint32_t i;

	free(oa->runs);
	oa->runs = NULL;
	oa->nruns = 0;
	oa->cap_runs = 0;
	for (i = 0; i < oa->nseg; i++) {
		struct ovl_mft *m;
		uint32_t eo;
		int err = ovl_get_mft(r, oa->seg_mft[i], false, &m);

		if (err)
			return err;
		if (m->bad || !check_file_record(m->rec, r->rs))
			return -EINVAL;
		for (eo = lf_get16(m->rec + MR_ATTRS_OFFSET);
		     lf_get32(m->rec + eo + AT_TYPE) != ATTR_TYPE_END;
		     eo += lf_get32(m->rec + eo + AT_LENGTH)) {
			const uint8_t *attr = m->rec + eo;

			if (attr_matches(attr, oa->type, oa->name, oa->name_len) &&
			    attr[AT_NON_RESIDENT] &&
			    lf_get64(attr + AT_LOWEST_VCN) == oa->seg_vcn[i]) {
				err = oa_load_extent(r, oa, attr);
				if (err)
					return err;
			}
		}
	}
	return 0;
}

/* Read the whole value of a resident-or-nonresident attribute in @rec. */
static int read_attr_value(struct replay *r, const uint8_t *attr, uint8_t **out, uint32_t *len)
{
	struct open_attr tmp;
	int err;

	if (attr[AT_NON_RESIDENT] == 0) {
		*len = lf_get32(attr + AT_VALUE_LENGTH);
		*out = malloc(*len ? *len : 1);
		if (!*out)
			return -ENOMEM;
		memcpy(*out, attr + lf_get16(attr + AT_VALUE_OFFSET), *len);
		return 0;
	}
	memset(&tmp, 0, sizeof(tmp));
	err = oa_load_extent(r, &tmp, attr);
	if (err) {
		free(tmp.runs);
		return err;
	}
	*len = (uint32_t)tmp.data_size;
	*out = malloc(*len ? *len : 1);
	if (!*out) {
		free(tmp.runs);
		return -ENOMEM;
	}
	err = attr_io(r, &tmp, 0, *out, *len, false, NULL);
	free(tmp.runs);
	if (err)
		free(*out);
	return err;
}

/*
 * Resolve an open attribute: find the attribute (type + name) in the base
 * record and, through $ATTRIBUTE_LIST, in extent records; collect its runs.
 */
static int oa_load(struct replay *r, uint32_t off, struct open_attr **out)
{
	struct open_attr *oa = oa_slot(r, off);
	const uint8_t *oe = oa_entry(r, off);
	struct ovl_mft *m;
	const uint8_t *rec;
	uint32_t ao, o, rs = r->rs;
	const uint8_t *attr_list = NULL;
	int err;

	*out = NULL;
	if (!oa || !oe)
		return lfs_seterr(r->log, -EINVAL, "open attribute entry 0x%x not allocated", off);
	if (oa->loaded)
		goto done;
	oa->loaded = true;
	if (r->log->crst_major) {
		oa->type = lf_get32(oe + OA1_TYPE);
		oa->bytes_per_index = lf_get32(oe + OA1_BYTES_PER_INDEX);
		mft_ref_no(oe + OA1_FILE_REF, &oa->mft_no, NULL);
	} else {
		oa->type = lf_get32(oe + OA0_TYPE);
		oa->bytes_per_index = lf_get32(oe + OA0_BYTES_PER_INDEX);
		mft_ref_no(oe + OA0_FILE_REF, &oa->mft_no, NULL);
	}
	/* Name from the attribute names dump. */
	if (r->log->attr_names) {
		uint32_t p = 0;
		while (p + AN_NAME <= r->log->attr_names_len) {
			uint16_t eo = lf_get16(r->log->attr_names + p + AN_OFFSET);
			uint16_t nb = lf_get16(r->log->attr_names + p + AN_NAME_BYTES);
			if (!eo)
				break;
			if (p + AN_NAME + nb > r->log->attr_names_len)
				break;
			if (eo == off && nb <= sizeof(oa->name)) {
				oa->name_len = nb / 2;
				memcpy(oa->name, r->log->attr_names + p + AN_NAME, nb);
			}
			p += AN_NAME + nb;
		}
	}

	err = ovl_get_mft(r, oa->mft_no, false, &m);
	if (err) {
		oa->failed = true;
		return err;
	}
	rec = m->rec;
	if (m->bad || !check_file_record(rec, r->rs)) {
		oa->failed = true;
		return lfs_seterr(r->log, -EINVAL, "open attribute 0x%x: mft record %llu unusable", off,
				  (unsigned long long)oa->mft_no);
	}
	ao = lf_get16(rec + MR_ATTRS_OFFSET);
	for (o = ao; lf_get32(rec + o + AT_TYPE) != ATTR_TYPE_END; o += lf_get32(rec + o + AT_LENGTH)) {
		const uint8_t *attr = rec + o;
		if (lf_get32(attr + AT_TYPE) == ATTR_TYPE_ATTRIBUTE_LIST)
			attr_list = attr;
		if (attr_matches(attr, oa->type, oa->name, oa->name_len)) {
			err = oa_load_extent(r, oa, attr);
			if (err) {
				oa->failed = true;
				return err;
			}
			if (attr[AT_NON_RESIDENT])
				oa_record_seg(oa, oa->mft_no, lf_get64(attr + AT_LOWEST_VCN));
		}
	}
	if (attr_list) {
		uint8_t *al;
		uint32_t al_len, p;

		err = read_attr_value(r, attr_list, &al, &al_len);
		if (err) {
			oa->failed = true;
			return err;
		}
		for (p = 0; p + AL_NAME <= al_len;) {
			uint16_t elen = lf_get16(al + p + AL_LENGTH);
			uint64_t ref_no;
			if (elen < AL_NAME || p + elen > al_len)
				break;
			mft_ref_no(al + p + AL_MFT_REFERENCE, &ref_no, NULL);
			if (lf_get32(al + p + AL_TYPE) == oa->type && al[p + AL_NAME_LENGTH] == oa->name_len &&
			    (!oa->name_len || !memcmp(al + p + al[p + AL_NAME_OFFSET], oa->name, oa->name_len * 2u)) &&
			    ref_no != oa->mft_no) {
				struct ovl_mft *em;
				uint64_t lvcn = lf_get64(al + p + AL_LOWEST_VCN);
				uint32_t eo;
				oa->in_extent = true;
				err = ovl_get_mft(r, ref_no, false, &em);
				if (err) {
					free(al);
					oa->failed = true;
					return lfs_seterr(r->log, -EINVAL, "open attribute 0x%x: extent record %llu unusable",
							  off, (unsigned long long)ref_no);
				}
				if (em->bad || !check_file_record(em->rec, r->rs)) {
					/* Round 188: the list may name an
					 * extent whose record has not landed
					 * on disk yet — the log carries the
					 * Initialize that creates it (the
					 * conversion's new $MFT segment,
					 * record 16, at cuts where the list
					 * already landed but the extent
					 * record has not). Skip the segment
					 * here; it is picked up by a later
					 * oa_load once the Initialize has
					 * applied. A genuinely corrupt
					 * extent with no Initialize in the
					 * log stays unrecorded, so any op
					 * needing its runs still fails. */
					p += elen;
					continue;
				}
				for (eo = lf_get16(em->rec + MR_ATTRS_OFFSET);
				     lf_get32(em->rec + eo + AT_TYPE) != ATTR_TYPE_END;
				     eo += lf_get32(em->rec + eo + AT_LENGTH)) {
					const uint8_t *attr = em->rec + eo;
					if (attr_matches(attr, oa->type, oa->name, oa->name_len) &&
					    attr[AT_NON_RESIDENT] && lf_get64(attr + AT_LOWEST_VCN) == lvcn) {
						err = oa_load_extent(r, oa, attr);
						if (err) {
							free(al);
							oa->failed = true;
							return err;
						}
						oa_record_seg(oa, ref_no, lvcn);
					}
				}
			}
			p += elen;
		}
		free(al);
	}
	/* F28, Part 1: the image's $MFT run list must follow the union
	 * just built from the on-disk list (plus any list records
	 * replayed so far). The image loads segment 0 only; without
	 * this a replay whose redo range holds no $MFT pairs update
	 * reads with a segment-0-only list and fails on the first
	 * record in an extent segment. Both runs: the dry run reads
	 * through the same list (see the pairs handler). update_mft_runs
	 * merges into the image's list (round 188 union: it never
	 * shrinks it, so a segment gained mid-transaction survives the
	 * undo pass's roll-back); it writes nothing to disk. Not on
	 * the `loaded` fast path: the union did not change, and the
	 * refresh already ran when it was built. */
	if (oa_is_mft_data(oa) && oa->nruns && r->ap->update_mft_runs) {
		int urc = r->ap->update_mft_runs(r->ap->ctx,
			(const struct ntfs_log_run *)oa->runs, oa->nruns);

		if (urc) {
			oa->failed = true;
			return lfs_seterr(r->log, -EINVAL, "open attribute 0x%x: cannot refresh $MFT runs", off);
		}
	}
	(void)rs;
done:
	if (oa->failed)
		return -EINVAL;
	*out = oa;
	return 0;
}

/*
 * Round 259: does open attribute @off name a dead incarnation?
 * The dirty page table can outlive the file: a page dirtied by a
 * committed transaction (e.g. $ATTRIBUTE_LIST value updates while
 * ADS were added) stays in the checkpointed DPT until a later
 * checkpoint retires it, but the file may since have been deleted
 * -- unjournaled, with the round-258 force-write landing the
 * record free -- and the record may even have been re-allocated
 * to a new file. Redoing the old page update then has no target:
 * oa_load refuses the freed record (IN_USE gate), and against a
 * re-allocated record it would load the new file's attribute and
 * write the old incarnation's bytes over it. The G45 rule for MFT
 * ops applies here too: a structurally intact record that is
 * free, or whose sequence no longer matches the open attribute's
 * file reference, makes the action a no-op. A BAAD/torn record
 * is not a dead incarnation and still refuses. Returns the skip
 * reason, or NULL when the target is live (or unprovable).
 *
 * The free must be the on-disk state, not one this replay
 * applied: a Deallocate redo freeing the record earlier in the
 * window, with a later action still targeting it, is the
 * round-150 B2 shape (an Initialize follows in the same
 * transaction) and keeps refusing -- silently dropping that
 * committed update would lose data for a live file, while the
 * M1 update targets a file already deleted on disk. A record
 * free on disk but resurrected by an Initialize redo before the
 * action is IN_USE in the overlay by then and not skipped.
 */
static const char *oa_dead_incarnation(struct replay *r, uint32_t off)
{
	const uint8_t *oe = oa_entry(r, off);
	struct ovl_mft *m;
	uint64_t mft_no;
	uint16_t seq;

	if (!oe)
		return NULL;
	if (r->log->crst_major)
		mft_ref_no(oe + OA1_FILE_REF, &mft_no, &seq);
	else
		mft_ref_no(oe + OA0_FILE_REF, &mft_no, &seq);
	if (ovl_get_mft(r, mft_no, false, &m) || m->bad ||
	    !check_file_record_struct(m->rec, r->rs))
		return NULL;
	if (!(lf_get16(m->rec + MR_FLAGS) & MFT_RECORD_IN_USE) &&
	    m->init_valid && !(m->init_flags & MFT_RECORD_IN_USE))
		return "target record already free";
	/* Sequence against the on-disk incarnation, not the
	 * overlay: a Deallocate redo bumps the overlay sequence,
	 * which must not make its own transaction's later actions
	 * look re-allocated (round-150 B2). */
	if (seq && m->init_valid && m->init_seq != seq)
		return "target record re-allocated";
	return NULL;
}

/*
 * An MFT operation changed a record: any open attribute resolved through
 * that record (base or extent) must be re-read from the overlay before it
 * is used again, since its run list or size may have changed. Dirty-page
 * overrides survive (they come from the log, not the record).
 */
static void oa_invalidate_mft(struct replay *r, uint64_t mft_no)
{
	uint32_t i;

	for (i = 0; i < r->noa; i++) {
		struct open_attr *oa = &r->oa[i];
		if (!oa->loaded)
			continue;
		if (oa->mft_no == mft_no || oa->in_extent) {
			free(oa->runs);
			oa->runs = NULL;
			oa->nruns = oa->cap_runs = 0;
			oa->loaded = false;
			oa->failed = false;
			oa->resident = false;
			oa->alloc_size = oa->data_size = 0;
		}
	}
	if (r->mft_loaded && mft_no == 0) {
		free(r->mftdata.runs);
		memset(&r->mftdata, 0, sizeof(r->mftdata));
		r->mft_loaded = false;
	}
}

/* $MFT:$DATA run list straight from record 0 (through the overlay). */
static int mft_runs_load(struct replay *r)
{
	struct ovl_mft *m;
	uint32_t o;
	int err;

	if (r->mft_loaded)
		return 0;
	err = ovl_get_mft(r, 0, false, &m);
	if (err)
		return err;
	if (m->bad || !check_file_record(m->rec, r->rs))
		return lfs_seterr(r->log, -EINVAL, "mft record 0 unusable");
	memset(&r->mftdata, 0, sizeof(r->mftdata));
	for (o = lf_get16(m->rec + MR_ATTRS_OFFSET); lf_get32(m->rec + o + AT_TYPE) != ATTR_TYPE_END;
	     o += lf_get32(m->rec + o + AT_LENGTH)) {
		const uint8_t *attr = m->rec + o;
		if (lf_get32(attr + AT_TYPE) == ATTR_TYPE_DATA && !attr[AT_NAME_LENGTH] && attr[AT_NON_RESIDENT]) {
			err = oa_load_extent(r, &r->mftdata, attr);
			if (err)
				return lfs_seterr(r->log, -EINVAL, "mft record 0: undecodable $DATA runs");
			break;
		}
	}
	if (!r->mftdata.nruns)
		return lfs_seterr(r->log, -EINVAL, "mft record 0: no non-resident $DATA");
	r->mft_loaded = true;
	return 0;
}

/*
 * Round 258: does the index entry at @e differ from the deleted
 * entry @undo, by identity? The $FILE_NAME dup fields between
 * the parent reference and the name (times, allocated/data
 * sizes, flags, and the packed-EA-size/reparse-tag union at key
 * offset 60) legitimately disagree between the live entry the
 * unlink staged from and the entry on disk: the cached entry is
 * refreshed by ntfs_inode_sync_filename (which also zeroes the
 * union), while the flushed block can still carry the create's
 * packed EA size and pre-write sizes. A whole-entry compare
 * then skips a delete that has NOT been applied, leaving a
 * stale entry pointing at the freed record (ntfsck index-entry
 * corruption). Compare identity only — entry header, parent
 * reference, name length/type/name, the same fields the Add
 * duplicate check uses — so the round-109 protection against
 * excising a different entry (a recreated file has a bumped
 * sequence in its reference; a successor has a different name
 * or reference) stands. Only $FILE_NAME-keyed entries (key
 * length >= 66) get the identity compare; other indexes
 * compare whole.
 */
static bool index_entry_differs(const uint8_t *e, const uint8_t *undo,
				uint16_t esize)
{
	uint16_t key_len = lf_get16(undo + IE_KEY_LENGTH);

	if (key_len < 66 || IE_KEY + 66 > esize)
		return memcmp(e, undo, esize) != 0;
	return memcmp(e, undo, IE_KEY + 8) != 0 ||
	       memcmp(e + IE_KEY + 64, undo + IE_KEY + 64,
		      esize - (IE_KEY + 64)) != 0;
}

/* ---- do_action --------------------------------------------------------- */

struct action_ctx {
	uint64_t lsn;			/* record lsn (redo) or 0 (undo) */
	const uint8_t *lr;		/* client record header */
	uint32_t rec_len;
	uint16_t op;
	const uint8_t *data;
	uint32_t dlen;
	bool undo;
};

static bool op_is_mft(uint16_t op)
{
	switch (op) {
	case LOP_InitializeFileRecordSegment:
	case LOP_DeallocateFileRecordSegment:
	case LOP_WriteEndOfFileRecordSegment:
	case LOP_CreateAttribute:
	case LOP_DeleteAttribute:
	case LOP_CreateAttributeKeepLink:
	case LOP_DeleteAttributeKeepLink:
	case LOP_UpdateResidentValue:
	case LOP_UpdateMappingPairs:
	case LOP_SetNewAttributeSizes:
	case LOP_AddIndexEntryRoot:
	case LOP_DeleteIndexEntryRoot:
	case LOP_SetIndexEntryVcnRoot:
	case LOP_UpdateFileNameRoot:
	case LOP_UpdateRecordDataRoot:
	case LOP_ZeroEndOfFileRecord:
		return true;
	default:
		return false;
	}
}

static bool op_is_attr(uint16_t op)
{
	switch (op) {
	case LOP_UpdateNonresidentValue:
	case LOP_AddIndexEntryAllocation:
	case LOP_DeleteIndexEntryAllocation:
	case LOP_WriteEndOfIndexBuffer:
	case LOP_SetIndexEntryVcnAllocation:
	case LOP_UpdateFileNameAllocation:
	case LOP_SetBitsInNonresidentBitMap:
	case LOP_ClearBitsInNonresidentBitMap:
	case LOP_UpdateRecordDataAllocation:
		return true;
	default:
		return false;
	}
}

/* The four table dumps (LOGFILE.md §3 step 4): snapshots of the
 * restart tables, appended by the writer with the last
 * transaction's tid. They are not transaction activity. */
static bool op_is_table_dump(uint16_t op)
{
	switch (op) {
	case LOP_OpenAttributeTableDump:
	case LOP_AttributeNamesDump:
	case LOP_DirtyPageTableDump:
	case LOP_TransactionTableDump:
		return true;
	default:
		return false;
	}
}

static bool can_skip_action(uint16_t op)
{
	switch (op) {
	case LOP_Noop:
	case LOP_DeleteDirtyClusters:
	case LOP_HotFix:
	case LOP_EndTopLevelAction:
	case LOP_PrepareTransaction:
	case LOP_CommitTransaction:
	case LOP_ForgetTransaction:
	case LOP_CompensationLogRecord:
	case LOP_OpenNonresidentAttribute:
	case LOP_OpenAttributeTableDump:
	case LOP_AttributeNamesDump:
	case LOP_DirtyPageTableDump:
	case LOP_TransactionTableDump:
		return true;
	default:
		return false;
	}
}

/* Skip when the target already carries this lsn or newer (redo only). */
static bool lsn_already_applied(const uint8_t *hdr, uint64_t rlsn)
{
	if (!rlsn)
		return false;
	if (lf_get32(hdr) == LFS_MAGIC_HOLE)
		return true;
	return lf_get64(hdr + 8) >= rlsn;
}

#define INCOHERENT(r, ...) (lfs_seterr((r)->log, -EINVAL, __VA_ARGS__))

/* Round 150: resolve the current transaction's deferred Deallocates
 * at its Commit record (clsn == last_lsn(T)). See the design note
 * above r150_defer_dealloc. */
static int r150_resolve_deallocs(struct replay *r, uint64_t clsn)
{
	uint32_t i;
	int err = 0;

	for (i = 0; i < r->npend_dealloc; i++) {
		struct r150_pend_dealloc *p = &r->pend_dealloc[i];
		struct ovl_mft *m;
		struct ntfs_log_plan_entry pe;
		uint8_t *rec;
		uint64_t cur_lsn;
		int sk;

		if (p->superseded) {
			sk = plan_skip(r, p->lsn,
				       LOP_DeallocateFileRecordSegment, false,
				       "deallocate superseded by Initialize in same transaction");
			if (sk < 0) {
				err = sk;
				goto out;
			}
			continue;
		}
		err = ovl_get_mft(r, p->mft_no, false, &m);
		if (err)
			goto out;
		rec = m->rec;
		if (m->bad) {
			err = INCOHERENT(r, "lsn 0x%llx: cannot deallocate BAAD mft record %llu",
					 (unsigned long long)p->lsn,
					 (unsigned long long)p->mft_no);
			goto out;
		}
		if (!(lf_get16(rec + MR_FLAGS) & MFT_RECORD_IN_USE)) {
			sk = plan_skip(r, p->lsn,
				       LOP_DeallocateFileRecordSegment, false,
				       "mft record already free");
			if (sk < 0) {
				err = sk;
				goto out;
			}
			continue;
		}
		cur_lsn = lf_get64(rec + MR_LSN);
		if (cur_lsn > clsn) {
			sk = plan_skip(r, p->lsn,
				       LOP_DeallocateFileRecordSegment, false,
				       "deallocate stale: record re-allocated past commit LSN");
			if (sk < 0) {
				err = sk;
				goto out;
			}
			continue;
		}
		/* Apply: the old path's effect, at the Commit record. */
		lf_put16(rec + MR_FLAGS,
			 lf_get16(rec + MR_FLAGS) & ~MFT_RECORD_IN_USE);
		lf_put16(rec + MR_SEQUENCE,
			 lf_get16(rec + MR_SEQUENCE) + 1);
		if (p->lsn > cur_lsn)
			lf_put64(rec + MR_LSN, p->lsn);
		m->dirty = true;
		m->bad = false;
		oa_invalidate_mft(r, p->mft_no);
		memset(&pe, 0, sizeof(pe));
		pe.lsn = p->lsn;
		pe.op = LOP_DeallocateFileRecordSegment;
		pe.undo = false;
		pe.target_attr = p->target_attr;
		pe.target_vcn = p->target_vcn;
		pe.kind = NTFS_PLAN_MFT_RECORD;
		pe.mft_no = p->mft_no;
		err = lfs_plan_add(r->log, &pe);
		if (err)
			goto out;
		r->res->records_redone++;
	}
out:
	r->npend_dealloc = 0;
	return err;
}

static int do_action(struct replay *r, uint32_t target_attr, const struct action_ctx *a)
{
	const uint8_t *lr = a->lr;
	uint16_t roff = lf_get16(lr + NR_RECORD_OFFSET);
	uint16_t aoff = lf_get16(lr + NR_ATTRIBUTE_OFFSET);
	uint64_t cbo = (uint64_t)lf_get16(lr + NR_CLUSTER_BLOCK_OFFSET) << LFS_SECTOR_SHIFT;
	uint64_t tvo = lf_get64(lr + NR_TARGET_VCN) * r->cs;
	uint64_t vbo = cbo + tvo;
	uint32_t rs = r->rs, cs = r->cs;
	const uint8_t *data = a->data;
	uint32_t dlen = a->dlen;
	uint16_t op = a->op;
	struct ntfs_log_plan_entry pe;
	int err = 0;

	memset(&pe, 0, sizeof(pe));
	pe.lsn = a->lsn;
	pe.op = op;
	pe.undo = a->undo;
	pe.target_attr = target_attr;
	pe.target_vcn = lf_get64(lr + NR_TARGET_VCN);

	if (op_is_mft(op)) {
		uint64_t mft_no = vbo / rs;
		struct ovl_mft *m;
		uint8_t *rec, *attr;
		uint32_t asize, used, nsize, esize;
		struct open_attr *oa;
		uint16_t lcns = lf_get16(lr + NR_LCNS_TO_FOLLOW);

		/*
		 * Heuristic H1: an MFT operation must be logged against the
		 * $MFT:$DATA open attribute, and every page LCN the record
		 * carries must agree with where $MFT's own run list (record 0,
		 * as modified by earlier records of this replay) puts that vcn.
		 *
		 * The comparison is against the mapping pairs only, never the
		 * dirty-page overrides: those are seeded from the very LCNs
		 * being checked, which made the earlier form of this check a
		 * tautology. MFT records are written by number through the
		 * apply vtable (as fslog.c reads them through mi_get()), so the
		 * volume's mapping is what will be used; a log that disagrees
		 * with it about where $MFT lives must not be applied.
		 */
		err = oa_load(r, target_attr, &oa);
		if (err)
			return INCOHERENT(r, "lsn 0x%llx: mft op targets unloadable attribute 0x%x",
					  (unsigned long long)a->lsn, target_attr);
		if (!oa_is_mft_data(oa))
			return INCOHERENT(r, "lsn 0x%llx: mft op targets attribute 0x%x which is not $MFT:$DATA",
					  (unsigned long long)a->lsn, target_attr);
		{
			uint64_t tvcn = lf_get64(lr + NR_TARGET_VCN), lcn, logged;
			uint32_t i;
			for (i = 0; i < lcns; i++) {
				logged = lf_get64(lr + NR_PAGE_LCNS + 8 * i);
				if (!logged)
					continue;
				if (!run_lookup_mapped(oa, tvcn + i, &lcn) || lcn != logged)
					return INCOHERENT(r, "lsn 0x%llx: logged lcn %llu for $MFT vcn %llu does not match $MFT's run list",
							  (unsigned long long)a->lsn, (unsigned long long)logged,
							  (unsigned long long)(tvcn + i));
			}
		}
		if (mft_no >= (uint64_t)1 << 48)
			return INCOHERENT(r, "lsn 0x%llx: absurd mft record number", (unsigned long long)a->lsn);

		err = ovl_get_mft(r, mft_no, op == LOP_InitializeFileRecordSegment, &m);
		if (err)
			return err;
		rec = m->rec;
		if (op != LOP_DeallocateFileRecordSegment && op != LOP_InitializeFileRecordSegment) {
			if (m->bad)
				return INCOHERENT(r, "lsn 0x%llx: mft record %llu is BAAD",
						  (unsigned long long)a->lsn, (unsigned long long)mft_no);
			if (lsn_already_applied(rec, a->lsn))
				return plan_skip(r, a->lsn, op, a->undo, "mft record already at or past lsn");
			/*
			 * G45 (round 171): an attribute op targeting a
			 * record that is already free on disk is a
			 * no-op -- the record is gone, so the attribute
			 * is gone with it. The shape is a committed
			 * delete whose flag-clear reached the disk at
			 * evict while its other effects did not: the
			 * live driver frees the record (Deallocate
			 * record in the log, flag cleared in the
			 * record's bytes at evict, after the commit)
			 * and the writeback flushes that one record
			 * before the unmount drops the rest, so the
			 * on-disk record is free, still carries its
			 * attributes, and has MR_LSN 0 -- the evict
			 * write does not stamp an LSN, so the
			 * LSN skip above cannot tell the delete
			 * landed. The redo then hits the record's
			 * DeleteAttribute (the $FILE_NAME removal)
			 * before its Deallocate, and check_file_record
			 * refuses it because the record is not in
			 * use -- refusing the whole journal and
			 * leaving the volume stuck (the $MFT:$BITMAP
			 * ClearBits that follows it never runs, so
			 * ntfsck still reports the record's bit set).
			 * Skipping here lets the replay reach the
			 * Deallocate ("already free") and the
			 * ClearBits, which are the effects that
			 * matter. A free on-disk record only ever
			 * reflects a committed delete's evict write:
			 * the flag is cleared in memory at evict,
			 * after the commit, so writeback can only
			 * flush it once the delete is committed --
			 * an active transaction's record is still
			 * in use. And the skip is symmetric for
			 * undo: do_action is shared, and an active
			 * transaction's undo restores the record
			 * (the Deallocate's Initialize undo) before
			 * any attribute undo reaches it, so the
			 * record is in use again by then. A record
			 * whose bytes are not a FILE record at all,
			 * or a BAAD/torn one, still refuses below
			 * and above; only a structurally intact free
			 * record is skipped.
			 */
			if (lf_get32(rec) == LFS_MAGIC_FILE &&
			    !(lf_get16(rec + MR_FLAGS) & MFT_RECORD_IN_USE))
				return plan_skip(r, a->lsn, op, a->undo, "mft record already free");
			if (!check_file_record(rec, r->rs))
				return INCOHERENT(r, "lsn 0x%llx: mft record %llu fails validation",
						  (unsigned long long)a->lsn, (unsigned long long)mft_no);
		} else if (op == LOP_DeallocateFileRecordSegment) {
			/*
			 * Round 150: the skip is LSN-based, resolved at the
			 * transaction's Commit record — not here, and not
			 * against this record's own LSN. The record's MR_LSN
			 * is stamped at commit time with the transaction's
			 * last LSN, which is PAST this record's LSN — but the
			 * flag clear the record describes happens at evict,
			 * after the commit, so a record flushed after the
			 * commit carries an MR_LSN that claims this effect
			 * while the flag is still set. Comparing against
			 * this record's LSN would leave the flag set and
			 * ntfsck would fail the record for having no
			 * $FILE_NAME. The Commit record's LSN IS last_lsn(T),
			 * so the decision is deferred there (r150_defer_dealloc
			 * below; resolved by r150_resolve_deallocs): skip only
			 * when the overlay MR_LSN exceeds the commit LSN (the
			 * record was re-allocated by a later transaction and
			 * flushed) or the Initialize in this transaction
			 * superseded the free. The effect-based skip below
			 * stays: when the flag is already clear the effect is
			 * present (the free already landed on disk or a
			 * previous replay applied it), and a second replay is
			 * still a no-op.
			 */
			if (!m->bad && !(lf_get16(rec + MR_FLAGS) & MFT_RECORD_IN_USE))
				return plan_skip(r, a->lsn, op, a->undo, "mft record already free");
			if (m->bad)
				return INCOHERENT(r, "lsn 0x%llx: cannot deallocate BAAD mft record %llu",
						  (unsigned long long)a->lsn, (unsigned long long)mft_no);
			/* Round 150: on redo, defer the free to the Commit
			 * record. The undo path applies immediately, as
			 * before; a full pending list also applies
			 * immediately (the old behavior). */
			if (!a->undo &&
			    r150_defer_dealloc(r, mft_no, a->lsn, target_attr,
					       lf_get64(lr + NR_TARGET_VCN)))
				return LFS_SKIPPED;
		} else {
			/* Round 150: an Initialize for a record with a deferred
			 * Deallocate in this transaction supersedes it: the
			 * transaction's intent is to replace the record, so the
			 * free never takes effect (the G40a whole-record
			 * replacement shape). Marked even when this Initialize
			 * itself is skipped below: its bytes are already present
			 * then, and the Deallocate is still superseded. */
			if (!a->undo)
				r150_mark_superseded(r, mft_no);
			/* Initialize: skip only if a valid record already
			 * carries a later lsn (H2) — and is IN USE, or
			 * the overlay has never been dirtied.
			 * Round 126: a record freed by an earlier
			 * Deallocate in the log and re-allocated by
			 * this Initialize is free in the overlay (the
			 * Deallocate was simulated, the flag cleared)
			 * while the on-disk record already carries
			 * the new incarnation's later MR_LSN, so the
			 * LSN skip alone would leave the overlay
			 * record free and the next op targeting it
			 * fails validation ("mft record %llu fails
			 * validation", flags 0x0 — measured on an EA
			 * second-extension crash snapshot whose
			 * extent reuses a freed dummy record). The
			 * flag alone is not the discriminator: on a
			 * second replay of a create+unlink log the
			 * record is free on disk and the Initialize
			 * IS stale (the Deallocate follows it in the
			 * log and clears the flag again), so it must
			 * still be skipped — there the overlay was
			 * never dirtied, while here the simulated
			 * Deallocate dirtied it. A stale Initialize
			 * cannot resurrect a freed record past the
			 * end of the log: a later Deallocate for the
			 * same record, if any, still clears the flag
			 * afterwards. */
			if (!m->bad && lf_get32(rec) == LFS_MAGIC_FILE &&
			    lsn_already_applied(rec, a->lsn) &&
			    ((lf_get16(rec + MR_FLAGS) & MFT_RECORD_IN_USE) ||
			     !m->dirty))
				return plan_skip(r, a->lsn, op, a->undo, "mft record already at or past lsn");
		}
		if (roff >= rs)
			return INCOHERENT(r, "lsn 0x%llx: record offset %u out of range", (unsigned long long)a->lsn, roff);
		attr = rec + roff;

		switch (op) {
		case LOP_InitializeFileRecordSegment:
			if (roff + dlen > rs)
				return INCOHERENT(r, "InitializeFileRecordSegment overflows record");
			memcpy(rec + roff, data, dlen);
			break;
		case LOP_DeallocateFileRecordSegment:
			lf_put16(rec + MR_FLAGS, lf_get16(rec + MR_FLAGS) & ~MFT_RECORD_IN_USE);
			lf_put16(rec + MR_SEQUENCE, lf_get16(rec + MR_SEQUENCE) + 1);
			break;
		case LOP_WriteEndOfFileRecordSegment: {
			/*
			 * Round 273: shifted-target tolerance, as
			 * for CreateAttribute in round 269. When
			 * the staged offset is not a boundary, or
			 * the tail there matches neither side's
			 * payload, a unique exact tail match
			 * elsewhere identifies the target: applied
			 * side already present -> skip, pre-image
			 * side present -> write the tail there.
			 * No unique match keeps the plain path /
			 * refusal.
			 */
			const uint8_t *idp;
			uint32_t idlen;
			bool plain = check_if_attr(rec, rs, roff) &&
				     roff + dlen <= rs;

			if (a->undo) {
				idlen = lf_get16(lr + NR_REDO_LENGTH);
				idp = lf_get16(lr + NR_REDO_OFFSET) + idlen <=
					      a->rec_len ?
					      lr + lf_get16(lr + NR_REDO_OFFSET) :
					      NULL;
			} else {
				idlen = lf_get16(lr + NR_UNDO_LENGTH);
				idp = lf_get16(lr + NR_UNDO_OFFSET) + idlen <=
					      a->rec_len ?
					      lr + lf_get16(lr + NR_UNDO_OFFSET) :
					      NULL;
			}
			if (!plain ||
			    (memcmp(attr, data, dlen) &&
			     (!idp || roff + idlen > rs ||
			      memcmp(attr, idp, idlen)))) {
				bool amb_a, amb_b;
				int applied = find_record_tail(rec, rs, data,
							       dlen, roff,
							       &amb_a);
				int pre = idp ? find_record_tail(rec, rs, idp,
								 idlen, roff,
								 &amb_b) :
						-1;

				if (!amb_a && !amb_b && applied >= 0 &&
				    pre < 0)
					return plan_skip(r, a->lsn, op,
							 a->undo,
							 "record tail already written");
				if (!amb_a && !amb_b && pre >= 0 &&
				    applied < 0) {
					roff = (uint16_t)pre;
					attr = rec + roff;
					plain = true;
				}
			}
			if (!plain)
				return INCOHERENT(r, "WriteEndOfFileRecordSegment: bad offsets");
			memmove(attr, data, dlen);
			lf_put32(rec + MR_BYTES_IN_USE, LF_ALIGN8(roff + dlen));
			break;
		}
		case LOP_CreateAttribute:
		case LOP_CreateAttributeKeepLink:
			if (dlen < AT_RESIDENT_SIZE)
				return INCOHERENT(r, "CreateAttribute: short data");
			asize = lf_get32(data + AT_LENGTH);
			used = lf_get32(rec + MR_BYTES_IN_USE);
			/*
			 * Round 269: the effect is already in the
			 * record — skip instead of refusing the
			 * whole journal. The shape is an aborted
			 * operation's staged records appended as a
			 * compensating transaction (abort-append,
			 * round 200), then force-written and
			 * forgotten: the flush landed the attribute
			 * (at a shifted offset, once the old
			 * $FILE_NAME delete that followed it
			 * compacted the record) without stamping
			 * MR_LSN, and the forget checkpoint's
			 * dirty-page table still pins redo at this
			 * record when the flush notification was
			 * suppressed or blocked (retirement is
			 * best-effort by design). The staged offset
			 * is then not an attribute boundary in the
			 * flushed record and the size check below
			 * refused replay (-22), losing every later
			 * committed transaction with it. An
			 * identical attribute (instance included)
			 * already present can only be this create's
			 * own effect, so skipping is exact; the
			 * link count was already counted live.
			 */
			if (find_identical_attr(rec, rs, data, dlen) >= 0)
				return plan_skip(r, a->lsn, op, a->undo,
						 "attribute already present");
			if (!check_if_attr(rec, rs, roff) || (asize & 7) || asize > dlen || asize < AT_RESIDENT_SIZE ||
			    asize > rs - used || roff > used)
				return INCOHERENT(r, "CreateAttribute: inconsistent sizes");
			memmove(attr + asize, attr, used - roff);
			memcpy(attr, data, asize);
			lf_put32(rec + MR_BYTES_IN_USE, used + asize);
			if (lf_get16(rec + MR_NEXT_ATTR_ID) <= lf_get16(data + AT_INSTANCE))
				lf_put16(rec + MR_NEXT_ATTR_ID, lf_get16(data + AT_INSTANCE) + 1);
			/* Round 189: the keep-link Create (the undo of a
			 * keep-link Delete) leaves the link count alone
			 * — the attribute moved records, it did not
			 * gain a directory reference. */
			if (op != LOP_CreateAttributeKeepLink &&
			    !attr[AT_NON_RESIDENT] && (attr[AT_RES_FLAGS] & ATTR_RES_FLAG_INDEXED))
				lf_put16(rec + MR_LINK_COUNT, lf_get16(rec + MR_LINK_COUNT) + 1);
			break;
		case LOP_DeleteAttribute:
		case LOP_DeleteAttributeKeepLink: {
			/*
			 * Round 269, the CreateAttribute mirror: the
			 * opposite side of the record carries the
			 * deleted attribute's bytes (the undo of a
			 * redo Delete, the redo of an undo Delete).
			 * When the flush already landed the delete,
			 * the attribute is absent and the staged
			 * offset points into its successor — skip
			 * instead of refusing the journal. When it
			 * is present at a shifted offset, delete it
			 * there. A boundary at the staged offset
			 * carrying the same type and instance is
			 * this delete's target even if its value
			 * moved since staging, so that case keeps
			 * the plain path below.
			 */
			const uint8_t *idp;
			uint32_t idlen, idoff;
			int found;

			if (a->undo) {
				idoff = lf_get16(lr + NR_REDO_OFFSET);
				idlen = lf_get16(lr + NR_REDO_LENGTH);
			} else {
				idoff = lf_get16(lr + NR_UNDO_OFFSET);
				idlen = lf_get16(lr + NR_UNDO_LENGTH);
			}
			idp = (idoff + idlen <= a->rec_len) ? lr + idoff : NULL;
			found = idp ? find_identical_attr(rec, rs, idp, idlen)
				    : -1;
			if (idp && idlen >= AT_RESIDENT_SIZE &&
			    !(lf_get32(idp + AT_LENGTH) & 7) &&
			    lf_get32(idp + AT_LENGTH) >= AT_RESIDENT_SIZE &&
			    lf_get32(idp + AT_LENGTH) <= idlen &&
			    !(check_if_attr(rec, rs, roff) &&
			      roff + AT_RESIDENT_SIZE <= rs &&
			      lf_get32(rec + roff + AT_TYPE) ==
				      lf_get32(idp + AT_TYPE) &&
			      lf_get16(rec + roff + AT_INSTANCE) ==
				      lf_get16(idp + AT_INSTANCE))) {
				if (found < 0)
					return plan_skip(r, a->lsn, op, a->undo,
							 "attribute already absent");
				roff = (uint16_t)found;
				attr = rec + roff;
			}
			if (!check_if_attr(rec, rs, roff))
				return INCOHERENT(r, "DeleteAttribute: bad offset");
			asize = lf_get32(attr + AT_LENGTH);
			used = lf_get32(rec + MR_BYTES_IN_USE);
			if (!asize || roff + asize > used)
				return INCOHERENT(r, "DeleteAttribute: bad size");
			/* Round 189: the keep-link Delete (a $FILE_NAME
			 * moving to an extent record) leaves the link
			 * count alone — the base record still holds the
			 * directory reference. A plain Delete here would
			 * drop $MFT's link count to 0 and ntfsck flags
			 * the orphan. */
			if (op != LOP_DeleteAttributeKeepLink &&
			    !attr[AT_NON_RESIDENT] && (attr[AT_RES_FLAGS] & ATTR_RES_FLAG_INDEXED))
				lf_put16(rec + MR_LINK_COUNT, lf_get16(rec + MR_LINK_COUNT) - 1);
			memmove(attr, attr + asize, used - asize - roff);
			lf_put32(rec + MR_BYTES_IN_USE, used - asize);
			break;
		}
		case LOP_UpdateResidentValue: {
			uint16_t data_off;
			/*
			 * Round 273: shifted-target tolerance, as
			 * for CreateAttribute in round 269. When
			 * the staged offset is not a boundary, or
			 * the resident value there matches neither
			 * side's payload (the staged offset landed
			 * on a different attribute after the flush
			 * compacted the record — the plain path
			 * would write into it), a unique strong
			 * match elsewhere identifies the target:
			 * applied side -> skip, pre-image side ->
			 * apply there. No unique match keeps the
			 * plain path / refusal, so short field
			 * updates and non-resident header updates
			 * behave exactly as before.
			 */
			const uint8_t *idp;
			uint32_t idlen;
			bool resize, plain;

			if (a->undo) {
				idlen = lf_get16(lr + NR_REDO_LENGTH);
				idp = lf_get16(lr + NR_REDO_OFFSET) + idlen <=
					      a->rec_len ?
					      lr + lf_get16(lr + NR_REDO_OFFSET) :
					      NULL;
			} else {
				idlen = lf_get16(lr + NR_UNDO_LENGTH);
				idp = lf_get16(lr + NR_UNDO_OFFSET) + idlen <=
					      a->rec_len ?
					      lr + lf_get16(lr + NR_UNDO_OFFSET) :
					      NULL;
			}
			resize = lf_get16(lr + NR_REDO_LENGTH) !=
				 lf_get16(lr + NR_UNDO_LENGTH);
			plain = check_if_attr(rec, rs, roff) &&
				roff + AT_RESIDENT_SIZE <= rs &&
				lf_get32(attr + AT_TYPE) != ATTR_TYPE_END &&
				aoff + dlen <= lf_get32(attr + AT_LENGTH);
			if (plain && !attr[AT_NON_RESIDENT]) {
				uint32_t voff = lf_get16(attr + AT_VALUE_OFFSET);
				uint32_t vlen = lf_get32(attr + AT_VALUE_LENGTH);
				bool applied = aoff >= voff &&
					       aoff + dlen <= voff + vlen &&
					       !memcmp(attr + aoff, data,
						       dlen);
				bool pre = idp && aoff >= voff &&
					   aoff + idlen <= voff + vlen &&
					   !memcmp(attr + aoff, idp, idlen);

				if (!applied && !pre)
					plain = false;
			}
			if (!plain) {
				bool amb_a, amb_b;
				int applied = find_resident_value(rec, rs,
								  aoff, data,
								  dlen, resize,
								  roff, &amb_a);
				int pre = idp ? find_resident_value(rec, rs,
								    aoff, idp,
								    idlen,
								    resize,
								    roff,
								    &amb_b) :
						-1;

				if (!amb_a && !amb_b && applied >= 0 &&
				    pre < 0)
					return plan_skip(r, a->lsn, op,
							 a->undo,
							 "resident value already updated");
				if (!amb_a && !amb_b && pre >= 0 &&
				    applied < 0) {
					roff = (uint16_t)pre;
					attr = rec + roff;
					plain = true;
				}
			}
			nsize = aoff + dlen;
			if (!plain && !check_if_attr(rec, rs, roff))
				return INCOHERENT(r, "UpdateResidentValue: bad offset");
			asize = lf_get32(attr + AT_LENGTH);
			used = lf_get32(rec + MR_BYTES_IN_USE);
			if (lf_get16(lr + NR_REDO_LENGTH) == lf_get16(lr + NR_UNDO_LENGTH)) {
				if (nsize > asize)
					return INCOHERENT(r, "UpdateResidentValue: overflow");
				memmove(attr + aoff, data, dlen);
				break;
			}
			if (nsize > asize && nsize - asize > rs - used)
				return INCOHERENT(r, "UpdateResidentValue: no room");
			nsize = LF_ALIGN8(nsize);
			data_off = lf_get16(attr + AT_VALUE_OFFSET);
			if (nsize < asize) {
				memmove(attr + aoff, data, dlen);
				data = NULL;
			}
			memmove(attr + nsize, attr + asize, used - roff - asize);
			lf_put32(rec + MR_BYTES_IN_USE, used + nsize - asize);
			lf_put32(attr + AT_LENGTH, nsize);
			lf_put32(attr + AT_VALUE_LENGTH, aoff + dlen - data_off);
			if (data)
				memmove(attr + aoff, data, dlen);
			break;
		}
		case LOP_UpdateMappingPairs: {
			/* The payload is the MP_HDR_SIZE header (flags,
			 * name_off, pairs_off) plus the pairs. The header
			 * fields are applied first: a sparse flip moves
			 * the pairs by 8, so the pairs must be written
			 * under the header they belong to, and the undo
			 * payload is the only copy of the old header.
			 * The record's ATTRIBUTE_OFFSET is the redo
			 * pairs_off; on undo the header carries the old
			 * one instead. */
			uint16_t poff;
			const uint8_t *pairs;
			uint32_t pairs_len;
			/*
			 * Round 275: shifted-target tolerance, as
			 * for UpdateResidentValue in round 273.
			 * When the staged offset is not a boundary,
			 * or the non-resident attribute there
			 * matches neither side's header + pairs
			 * (the staged offset landed on a different
			 * attribute after the flush compacted the
			 * record — the plain path would write the
			 * pairs into it), a unique exact match
			 * elsewhere identifies the target: applied
			 * side -> skip, pre-image side -> apply
			 * there. No unique match keeps the plain
			 * path / refusal. An attribute at the
			 * staged offset matching either side is
			 * the target even when the update then
			 * fails the consistency checks below, so
			 * recovery never second-guesses it.
			 */
			const uint8_t *idp;
			uint32_t idlen;
			bool at_target;

			if (dlen < MP_HDR_SIZE)
				return INCOHERENT(r, "UpdateMappingPairs: short data");
			poff = lf_get16(data + MP_HDR_PAIRS_OFF);
			pairs = data + MP_HDR_SIZE;
			pairs_len = dlen - MP_HDR_SIZE;
			nsize = poff + pairs_len;
			asize = lf_get32(attr + AT_LENGTH);
			used = lf_get32(rec + MR_BYTES_IN_USE);
			if (a->undo) {
				idlen = lf_get16(lr + NR_REDO_LENGTH);
				idp = lf_get16(lr + NR_REDO_OFFSET) + idlen <=
					      a->rec_len ?
					      lr + lf_get16(lr + NR_REDO_OFFSET) :
					      NULL;
			} else {
				idlen = lf_get16(lr + NR_UNDO_LENGTH);
				idp = lf_get16(lr + NR_UNDO_OFFSET) + idlen <=
					      a->rec_len ?
					      lr + lf_get16(lr + NR_UNDO_OFFSET) :
					      NULL;
			}
			at_target = check_if_attr(rec, rs, roff) &&
				    roff + AT_NONRESIDENT_SIZE <= rs &&
				    (mapping_pairs_state_matches(attr, data,
								 dlen) ||
				     (idp && mapping_pairs_state_matches(
						     attr, idp, idlen)));
			if (!at_target && idp) {
				bool amb_a, amb_b;
				int applied, pre;

				if (idlen == dlen && !memcmp(data, idp, dlen))
					return plan_skip(r, a->lsn, op,
							 a->undo,
							 "mapping pairs already updated");
				applied = find_nonresident_state(
					rec, rs, data, dlen, roff, &amb_a,
					mapping_pairs_state_matches);
				pre = find_nonresident_state(
					rec, rs, idp, idlen, roff, &amb_b,
					mapping_pairs_state_matches);
				if (!amb_a && !amb_b && applied >= 0 &&
				    pre < 0)
					return plan_skip(r, a->lsn, op,
							 a->undo,
							 "mapping pairs already updated");
				if (!amb_a && !amb_b && pre >= 0 &&
				    applied < 0) {
					roff = (uint16_t)pre;
					attr = rec + roff;
					asize = lf_get32(attr + AT_LENGTH);
				}
			}
			if (!check_if_attr(rec, rs, roff) || !attr[AT_NON_RESIDENT] ||
			    poff < AT_NONRESIDENT_SIZE || poff > asize ||
			    (nsize > asize && nsize - asize > rs - used))
				return INCOHERENT(r, "UpdateMappingPairs: inconsistent");
			lf_put16(attr + AT_FLAGS, lf_get16(data + MP_HDR_FLAGS));
			lf_put16(attr + AT_NAME_OFFSET, lf_get16(data + MP_HDR_NAME_OFF));
			lf_put16(attr + AT_MAPPING_PAIRS_OFFSET, poff);
			nsize = LF_ALIGN8(nsize);
			memmove(attr + nsize, attr + asize, used - roff - asize);
			lf_put32(rec + MR_BYTES_IN_USE, used + nsize - asize);
			lf_put32(attr + AT_LENGTH, nsize);
			memmove(attr + poff, pairs, pairs_len);
			/* Recompute highest_vcn from the new mapping pairs.
			 * Then refresh the cached runs — but only when this
			 * op rewrites a segment of $MFT:$DATA itself. The oa
			 * in this branch is always $MFT:$DATA (H1), yet the
			 * op may target another record's attribute (e.g.
			 * record 40's $DATA, logged against the $MFT:$DATA
			 * handle because MFT ops are); those pairs must never
			 * touch $MFT:$DATA's runs. The segment list tells
			 * them apart: a $MFT:$DATA continuation segment in
			 * an extent record (round 55) IS $MFT:$DATA's runs
			 * and must refresh them, while another file's $DATA
			 * is not in the list. The old mft_no == 0 test
			 * missed the extent segments, so a $MFT extension
			 * past the split left the image's run list at the
			 * old size and the write-back of a record in the
			 * extension failed -ENOENT. The refresh rebuilds the
			 * union from all segments' overlay records: replacing
			 * it with the updated segment's runs alone would drop
			 * the other segments' VCNs. Without the refresh, a
			 * $MFT extension staged by an earlier record in the
			 * same transaction is invisible to the records that
			 * follow it, and the replay refuses the volume
			 * (round 53). */
			{
				struct open_attr tmp;
				uint16_t mpo = lf_get16(attr + AT_MAPPING_PAIRS_OFFSET);
				/* F28, Part 2: a $MFT:$DATA segment created
				 * mid-replay may not be in the segment list
				 * (its creation went unjournaled and its list
				 * entry never reached disk). Its pairs update
				 * arrives here all the same; record it first
				 * so the rebuild + refresh below runs. The
				 * criterion is definitional: a record whose
				 * base is $MFT IS an $MFT extent (a base
				 * field of exactly 0 means a base record; a
				 * base number nonzero means another file's
				 * extent). The extent record is already in
				 * the overlay cache, so the rebuild decodes
				 * its pairs without a disk read. */
				if (lf_get32(attr + AT_TYPE) == ATTR_TYPE_DATA &&
				    !attr[AT_NAME_LENGTH] && attr[AT_NON_RESIDENT] &&
				    !oa_seg_contains(oa, mft_no, lf_get64(attr + AT_LOWEST_VCN))) {
					uint64_t base_no = 0;
					bool is_mft_extent = (mft_no == 0);

					if (!is_mft_extent && lf_get64(rec + MR_BASE_RECORD) != 0) {
						mft_ref_no(rec + MR_BASE_RECORD, &base_no, NULL);
						is_mft_extent = (base_no == 0);
					}
					if (is_mft_extent)
						oa_record_seg(oa, mft_no, lf_get64(attr + AT_LOWEST_VCN));
				}
				bool is_mft_data = (lf_get32(attr + AT_TYPE) == ATTR_TYPE_DATA &&
						    !attr[AT_NAME_LENGTH] &&
						    oa_seg_contains(oa, mft_no, lf_get64(attr + AT_LOWEST_VCN)));
				memset(&tmp, 0, sizeof(tmp));
				if (decode_mapping_pairs(&tmp, attr + mpo, nsize - mpo, lf_get64(attr + AT_LOWEST_VCN))) {
					free(tmp.runs);
					return INCOHERENT(r, "UpdateMappingPairs: undecodable runs");
				}
				if (tmp.nruns)
					lf_put64(attr + AT_HIGHEST_VCN,
						 tmp.runs[tmp.nruns - 1].vcn + tmp.runs[tmp.nruns - 1].len - 1);
				else
					/* No runs at all: the pairs are just a
					 * terminator, so the highest VCN is one
					 * below the lowest — -1 for a base extent,
					 * the value the attribute-creation path
					 * writes for an empty non-resident
					 * attribute (attrib.c). Leaving the old
					 * value here corrupts the record: undoing
					 * a pairs update back to an empty runlist
					 * (e.g. a truncate of an empty sparse file
					 * that crashes mid-transaction) left
					 * highest_vcn at the new value while the
					 * pairs said empty, and ntfsck reports
					 * "highest_vcn(...) last_vcn(0x0)". Found
					 * by the round-71 (C10) crash sweep. */
					lf_put64(attr + AT_HIGHEST_VCN,
						 lf_get64(attr + AT_LOWEST_VCN) - 1);
				if (!is_mft_data) {
					free(tmp.runs);
					break;
				}
				free(tmp.runs);
				if (oa_rebuild_runs(r, oa))
					return INCOHERENT(r, "UpdateMappingPairs: cannot rebuild $MFT runs");
				/* The image's own run list must follow: it is
				 * what maps MFT record numbers to disk offsets
				 * for the write-back, and it still describes
				 * the on-disk $MFT size. Without this the
				 * write-back of a record in the extension
				 * fails -ENOENT (round 53). Both runs, not
				 * real-only (F28 §4): the dry run reads
				 * through the same list, and a dry run that
				 * cannot read an extent-segment record fails
				 * the replay before the real run starts.
				 * update_mft_runs merges into the image's
				 * list (round 188 union: it never shrinks
				 * it); it writes nothing to disk. */
				if (r->ap->update_mft_runs) {
					int urc = r->ap->update_mft_runs(
						r->ap->ctx,
						(const struct ntfs_log_run *)oa->runs,
						oa->nruns);
					if (urc)
						return INCOHERENT(r, "UpdateMappingPairs: cannot refresh $MFT runs");
				}
			}
			break;
		}
		case LOP_SetNewAttributeSizes: {
			/*
			 * Round 275: shifted-target tolerance, as
			 * for UpdateMappingPairs above. Sizes are
			 * low-entropy, so recovery additionally
			 * requires both sides to carry a nonzero
			 * size: a truncate-to-empty or
			 * extend-from-empty update stays
			 * fail-closed. An attribute at the staged
			 * offset matching either side is the
			 * target, as above.
			 */
			const uint8_t *idp;
			uint32_t idlen;
			bool at_target;

			if (a->undo) {
				idlen = lf_get16(lr + NR_REDO_LENGTH);
				idp = lf_get16(lr + NR_REDO_OFFSET) + idlen <=
					      a->rec_len ?
					      lr + lf_get16(lr + NR_REDO_OFFSET) :
					      NULL;
			} else {
				idlen = lf_get16(lr + NR_UNDO_LENGTH);
				idp = lf_get16(lr + NR_UNDO_OFFSET) + idlen <=
					      a->rec_len ?
					      lr + lf_get16(lr + NR_UNDO_OFFSET) :
					      NULL;
			}
			at_target = check_if_attr(rec, rs, roff) &&
				    roff + AT_NONRESIDENT_SIZE <= rs &&
				    (attr_sizes_state_matches(attr, data,
							      dlen) ||
				     (idp && attr_sizes_state_matches(
						     attr, idp, idlen)));
			if (!at_target && idp && dlen >= 0x18 &&
			    idlen >= 0x18) {
				bool amb_a, amb_b;
				int applied, pre;
				bool zero_side =
					(!lf_get64(data + NAS_ALLOC) &&
					 !lf_get64(data + NAS_VALID) &&
					 !lf_get64(data + NAS_DATA)) ||
					(!lf_get64(idp + NAS_ALLOC) &&
					 !lf_get64(idp + NAS_VALID) &&
					 !lf_get64(idp + NAS_DATA));

				if (idlen == dlen && !memcmp(data, idp, dlen))
					return plan_skip(r, a->lsn, op,
							 a->undo,
							 "attribute sizes already updated");
				if (!zero_side) {
					applied = find_nonresident_state(
						rec, rs, data, dlen, roff,
						&amb_a,
						attr_sizes_state_matches);
					pre = find_nonresident_state(
						rec, rs, idp, idlen, roff,
						&amb_b,
						attr_sizes_state_matches);
					if (!amb_a && !amb_b && applied >= 0 &&
					    pre < 0)
						return plan_skip(
							r, a->lsn, op, a->undo,
							"attribute sizes already updated");
					if (!amb_a && !amb_b && pre >= 0 &&
					    applied < 0) {
						roff = (uint16_t)pre;
						attr = rec + roff;
					}
				}
			}
			if (!check_if_attr(rec, rs, roff) || !attr[AT_NON_RESIDENT] || dlen < 0x18)
				return INCOHERENT(r, "SetNewAttributeSizes: inconsistent");
			lf_put64(attr + AT_ALLOCATED_SIZE, lf_get64(data + NAS_ALLOC));
			lf_put64(attr + AT_DATA_SIZE, lf_get64(data + NAS_DATA));
			lf_put64(attr + AT_INITIALIZED_SIZE, lf_get64(data + NAS_VALID));
			/* compressed_size exists only when the mapping pairs
			 * start after it. A short-form attribute is exactly
			 * 0x48 long with its pairs at 0x40, so the length
			 * check alone would write the total over the pairs. */
			if (dlen >= NAS_SIZE && lf_get16(attr + AT_MAPPING_PAIRS_OFFSET) >= AT_NONRESIDENT_EX_SIZE)
				lf_put64(attr + AT_COMPRESSED_SIZE, lf_get64(data + NAS_TOTAL));
			break;
		}
		case LOP_AddIndexEntryRoot: {
			uint8_t *hdr, *e1;
			if (dlen < IE_MIN_SIZE)
				return INCOHERENT(r, "AddIndexEntryRoot: short data");
			esize = lf_get16(data + IE_LENGTH);
			if (!check_if_index_root(rec, rs, roff) || !check_if_root_index(attr, aoff) ||
			    esize > dlen || esize < IE_MIN_SIZE ||
			    esize > lf_get32(rec + MR_BYTES_ALLOCATED) - lf_get32(rec + MR_BYTES_IN_USE))
				return INCOHERENT(r, "AddIndexEntryRoot: inconsistent");
			hdr = attr + lf_get16(attr + AT_VALUE_OFFSET) + IR_INDEX_HEADER;
			used = lf_get32(hdr + IH_INDEX_LENGTH);
			e1 = attr + aoff;
			if (e1 > hdr + used)
				return INCOHERENT(r, "AddIndexEntryRoot: entry past used");
			change_attr_size(rec, attr, lf_get32(attr + AT_LENGTH) + esize);
			memmove(e1 + esize, e1, (size_t)(hdr + used - e1));
			memmove(e1, data, esize);
			lf_put32(attr + AT_VALUE_LENGTH, lf_get32(attr + AT_VALUE_LENGTH) + esize);
			lf_put32(hdr + IH_INDEX_LENGTH, used + esize);
			lf_put32(hdr + IH_ALLOCATED_SIZE, lf_get32(hdr + IH_ALLOCATED_SIZE) + esize);
			break;
		}
		case LOP_DeleteIndexEntryRoot: {
			uint8_t *hdr, *e1, *e2;
			if (!check_if_index_root(rec, rs, roff) || !check_if_root_index(attr, aoff))
				return INCOHERENT(r, "DeleteIndexEntryRoot: inconsistent");
			hdr = attr + lf_get16(attr + AT_VALUE_OFFSET) + IR_INDEX_HEADER;
			used = lf_get32(hdr + IH_INDEX_LENGTH);
			e1 = attr + aoff;
			esize = lf_get16(e1 + IE_LENGTH);
			if (e1 + esize > hdr + used || !esize)
				return INCOHERENT(r, "DeleteIndexEntryRoot: entry past used");
			e2 = e1 + esize;
			memmove(e1, e2, (size_t)(hdr + used - e2));
			lf_put32(attr + AT_VALUE_LENGTH, lf_get32(attr + AT_VALUE_LENGTH) - esize);
			lf_put32(hdr + IH_INDEX_LENGTH, used - esize);
			lf_put32(hdr + IH_ALLOCATED_SIZE, lf_get32(hdr + IH_ALLOCATED_SIZE) - esize);
			change_attr_size(rec, attr, lf_get32(attr + AT_LENGTH) - esize);
			break;
		}
		case LOP_SetIndexEntryVcnRoot: {
			uint8_t *e;
			if (!check_if_index_root(rec, rs, roff) || !check_if_root_index(attr, aoff) || dlen < 8)
				return INCOHERENT(r, "SetIndexEntryVcnRoot: inconsistent");
			e = attr + aoff;
			esize = lf_get16(e + IE_LENGTH);
			if (esize < IE_MIN_SIZE + 8 || aoff + esize > lf_get32(attr + AT_LENGTH))
				return INCOHERENT(r, "SetIndexEntryVcnRoot: bad entry");
			lf_put64(e + esize - 8, lf_get64(data));
			break;
		}
		case LOP_UpdateFileNameRoot: {
			uint8_t *e;
			if (!check_if_index_root(rec, rs, roff) || !check_if_root_index(attr, aoff) || dlen < FN_DUP_SIZE)
				return INCOHERENT(r, "UpdateFileNameRoot: inconsistent");
			e = attr + aoff;
			if (aoff + IE_KEY + FN_DUP_OFFSET + FN_DUP_SIZE > lf_get32(attr + AT_LENGTH))
				return INCOHERENT(r, "UpdateFileNameRoot: entry overflow");
			memmove(e + IE_KEY + FN_DUP_OFFSET, data, FN_DUP_SIZE);
			break;
		}
		case LOP_UpdateRecordDataRoot: {
			uint8_t *e;
			uint16_t doff;
			if (!check_if_index_root(rec, rs, roff) || !check_if_root_index(attr, aoff))
				return INCOHERENT(r, "UpdateRecordDataRoot: inconsistent");
			e = attr + aoff;
			doff = lf_get16(e + IE_DATA_OFFSET);
			if (aoff + doff + dlen > lf_get32(attr + AT_LENGTH))
				return INCOHERENT(r, "UpdateRecordDataRoot: overflow");
			memmove(e + doff, data, dlen);
			break;
		}
		case LOP_ZeroEndOfFileRecord:
			if (roff + dlen > rs)
				return INCOHERENT(r, "ZeroEndOfFileRecord: overflow");
			memset(attr, 0, dlen);
			break;
		default:
			return INCOHERENT(r, "unexpected mft op %u", op);
		}
		/* Round 109: the MR_LSN is a high-water mark — never
		 * stamp it backwards (same as the index-block LSN
		 * above: an old record replayed against a block the
		 * live path already flushed past it must not drag
		 * the watermark back and re-open younger records
		 * to re-application). */
		if (a->lsn) {
			uint64_t cur_lsn = lf_get64(rec + MR_LSN);

			if (a->lsn > cur_lsn)
				lf_put64(rec + MR_LSN, a->lsn);
		}
		m->dirty = true;
		m->bad = false;
		switch (op) {
		case LOP_InitializeFileRecordSegment:
		case LOP_DeallocateFileRecordSegment:
		case LOP_WriteEndOfFileRecordSegment:
		case LOP_CreateAttribute:
		case LOP_DeleteAttribute:
		case LOP_CreateAttributeKeepLink:
		case LOP_DeleteAttributeKeepLink:
		case LOP_UpdateResidentValue:
		case LOP_UpdateMappingPairs:
		case LOP_SetNewAttributeSizes:
		case LOP_ZeroEndOfFileRecord:
			oa_invalidate_mft(r, mft_no);
			break;
		default:
			break;
		}
		pe.kind = NTFS_PLAN_MFT_RECORD;
		pe.mft_no = mft_no;
		return lfs_plan_add(r->log, &pe);
	}

	if (op_is_attr(op)) {
		struct open_attr *oa;
		uint64_t lco = (uint64_t)lf_get16(lr + NR_LCNS_TO_FOLLOW) * cs;
		uint32_t bytes;
		uint8_t *buf, *ib, *hdr, *e;
		uint64_t first_lcn;
		bool deprotected = false;

		err = oa_load(r, target_attr, &oa);
		if (err) {
			const char *dead = oa_dead_incarnation(r, target_attr);

			if (dead)
				return plan_skip(r, a->lsn, op, a->undo, dead);
			return err;
		}
		{
			const char *dead = oa_dead_incarnation(r, target_attr);

			if (dead)
				return plan_skip(r, a->lsn, op, a->undo, dead);
		}
		bytes = op == LOP_UpdateNonresidentValue ? dlen : 0;
		if (oa->type == ATTR_TYPE_INDEX_ALLOCATION && bytes < oa->bytes_per_index)
			bytes = oa->bytes_per_index;
		if (!bytes) {
			if (lco <= cbo)
				return INCOHERENT(r, "lsn 0x%llx: cluster offset beyond logged clusters",
						  (unsigned long long)a->lsn);
			bytes = (uint32_t)(lco - cbo);
		}
		bytes += roff;
		if (oa->type == ATTR_TYPE_INDEX_ALLOCATION)
			bytes = (bytes + 511) & ~511u;
		if (bytes > 64u * 1024 * 1024)
			return INCOHERENT(r, "lsn 0x%llx: absurd transfer size %u", (unsigned long long)a->lsn, bytes);
		buf = malloc(bytes);
		if (!buf)
			return -ENOMEM;
		err = attr_io(r, oa, vbo, buf, bytes, false, &first_lcn);
		if (err) {
			free(buf);
			return err;
		}
		ib = buf + roff;
		if (oa->type == ATTR_TYPE_INDEX_ALLOCATION && lf_get32(ib) == LFS_MAGIC_INDX) {
			bool torn = false;

			if (lfs_fixup_post_read(ib, bytes - roff, LFS_SECTOR_SIZE, &torn) || torn) {
				free(buf);
				return INCOHERENT(r, "lsn 0x%llx: index block torn",
						  (unsigned long long)a->lsn);
			}
			deprotected = true;
		}
		/* Round 109: the block LSN is a high-water mark.
		 * Save it before the op runs: a payload write (a
		 * split's UpdateNonresidentValue, or an index op)
		 * can overwrite the LSN field with a stale/zero
		 * value, and stamping only the record LSN afterwards
		 * would leave it below the on-disk LSN. The delete's
		 * skip check (lsn_already_applied) then fails and the
		 * delete re-applies onto the already-flushed block,
		 * excising the entry now at that offset. Keep
		 * max(pre-op, record). */
		uint64_t old_ib_lsn = 0;

		if (oa->type == ATTR_TYPE_INDEX_ALLOCATION &&
		    lf_get32(ib) == LFS_MAGIC_INDX)
			old_ib_lsn = lf_get64(ib + IB_LSN);

		switch (op) {
		case LOP_UpdateNonresidentValue:
			/* Round 109: an UpdateNonresidentValue on an
			 * $INDEX_ALLOCATION block is a block write (a
			 * split laying down the post-split block). It must
			 * skip when the block already reflects it, or it
			 * overwrites newer disk content — e.g. a separator
			 * a later live delete promoted into the block —
			 * with stale split-time bytes, and the promoted
			 * entry is lost because no log record re-adds it
			 * as a separator. (buf is the block start; ib is
			 * buf + roff, the update location.) */
			if (oa->type == ATTR_TYPE_INDEX_ALLOCATION &&
			    lf_get32(buf) == LFS_MAGIC_INDX &&
			    lsn_already_applied(buf, a->lsn)) {
				free(buf);
				return plan_skip(r, a->lsn, op, a->undo,
						 "index block already at or past lsn");
			}
			if (lco < cbo + roff + dlen) {
				free(buf);
				return INCOHERENT(r, "UpdateNonresidentValue: overflow");
			}
			memcpy(buf + roff, data, dlen);
			/* Round 109: preserve the block LSN across the
			 * payload write (see old_ib_lsn above): the
			 * split's payload can carry a stale/zero LSN,
			 * and the stamp below only runs for the index-op
			 * case. Keep max(pre-op, record) before the
			 * re-protect, or the delete's skip check fails. */
			if (oa->type == ATTR_TYPE_INDEX_ALLOCATION &&
			    lf_get32(ib) == LFS_MAGIC_INDX && a->lsn) {
				uint64_t cur_lsn = lf_get64(ib + IB_LSN);
				uint64_t want = old_ib_lsn > a->lsn ? old_ib_lsn : a->lsn;

				if (want > cur_lsn)
					lf_put64(ib + IB_LSN, want);
			}
			/*
			 * Protect whenever the RESULT is an index block, not only
			 * when one arrived from disk.
			 *
			 * A record can be the first thing ever written into a
			 * freshly allocated cluster: measured 2026-09-17 on a real
			 * Windows 10 crash capture, the block at attr 0x68 vcn 8
			 * was all zeros on disk and an UpdateNonresidentValue of
			 * 2000 bytes laid down its INDX header. Because it did not
			 * arrive as INDX, `deprotected` stayed false, so no update
			 * sequence array was applied on the way out -- and the next
			 * record, reading it back, deprotected a block that had
			 * never been protected. That reported "index block torn"
			 * and refused the replay, where Windows completed all 50
			 * operations.
			 */
			if ((deprotected || lf_get32(ib) == LFS_MAGIC_INDX) &&
			    lfs_fixup_pre_write(ib, bytes - roff, LFS_SECTOR_SIZE)) {
				free(buf);
				return INCOHERENT(r, "UpdateNonresidentValue: cannot re-protect index block");
			}
			break;
		case LOP_SetBitsInNonresidentBitMap:
		case LOP_ClearBitsInNonresidentBitMap: {
			uint32_t boff, bits;
			if (dlen < BR_SIZE) {
				free(buf);
				return INCOHERENT(r, "bitmap op: short data");
			}
			boff = lf_get32(data + BR_BITMAP_OFF);
			bits = lf_get32(data + BR_BITS);
			if (cbo + ((uint64_t)boff + 7) / 8 > lco || cbo + ((uint64_t)boff + bits + 7) / 8 > lco ||
			    roff + ((uint64_t)boff + bits + 7) / 8 > bytes) {
				free(buf);
				return INCOHERENT(r, "bitmap op: range outside logged clusters");
			}
			if (a->undo && op == LOP_ClearBitsInNonresidentBitMap &&
			    !oa->name_len &&
			    ((oa->mft_no == 6 && oa->type == ATTR_TYPE_DATA) ||
			     (oa->mft_no == 0 && oa->type == ATTR_TYPE_BITMAP))) {
				/* Round 286: defer volume-bitmap ClearBits
				 * undo to bmp_apply_deferred_clears, which
				 * clears only bits unowned in the final
				 * post-undo state. */
				struct bmp_undo_target *t;

				if (r->nbmp_targets == r->cap_bmp_targets) {
					uint32_t ncap = r->cap_bmp_targets ?
						r->cap_bmp_targets * 2 : 16;
					struct bmp_undo_target *n = realloc(
						r->bmp_targets, ncap * sizeof(*n));
					if (!n) {
						free(buf);
						return -ENOMEM;
					}
					r->bmp_targets = n;
					r->cap_bmp_targets = ncap;
				}
				t = &r->bmp_targets[r->nbmp_targets++];
				t->tid = 0;
				t->ta = target_attr;
				t->bit = (tvo + cbo) * 8 + boff;
				t->bits = bits;
				free(buf);
				return plan_skip(r, a->lsn, op, a->undo,
						 "bitmap clear deferred to final ownership");
			}
			bitmap_op(buf + roff, boff, bits, op == LOP_SetBitsInNonresidentBitMap);
			break;
		}
		default:
			/* Index allocation ops. */
			if (lf_get32(ib) == LFS_MAGIC_BAAD) {
				free(buf);
				return INCOHERENT(r, "index block is BAAD");
			}
			if (lsn_already_applied(ib, a->lsn)) {
				free(buf);
				return plan_skip(r, a->lsn, op, a->undo, "index block already at or past lsn");
			}
			if (!check_index_buffer(ib, bytes - roff) || !check_if_alloc_index(ib, aoff)) {
				free(buf);
				return INCOHERENT(r, "lsn 0x%llx: index block fails validation", (unsigned long long)a->lsn);
			}
			hdr = ib + IB_INDEX_HEADER;
			e = ib + aoff;
			{
				uint32_t used = lf_get32(hdr + IH_INDEX_LENGTH);
				uint32_t total = lf_get32(hdr + IH_ALLOCATED_SIZE);
				uint32_t esize;

				switch (op) {
				case LOP_AddIndexEntryAllocation:
					if (dlen < IE_MIN_SIZE)
						goto bad_ib;
					/* Idempotent replay (round 88,
					 * G33 (A)): the entry may already
					 * be in the block (flushed between
					 * the live add and the commit-time
					 * LSN stamp). Skip it rather than
					 * duplicating it or refusing. */
					{
						bool dup = index_entry_already_present(ib,
										       data,
										       dlen);

						if (dup) {
							free(buf);
							return plan_skip(r, a->lsn,
									 op, a->undo,
									 "index entry already present");
						}
					}
					esize = lf_get16(data + IE_LENGTH);
					if (esize > dlen || used + esize > total || e > hdr + used)
						goto bad_ib;
					memmove(e + esize, e, (size_t)(hdr + used - e));
					memcpy(e, data, esize);
					lf_put32(hdr + IH_INDEX_LENGTH, used + esize);
					break;
				case LOP_DeleteIndexEntryAllocation:
					esize = lf_get16(e + IE_LENGTH);
					if (!esize || e + esize > hdr + used)
						goto bad_ib;
					/* Round 109: the delete is offset-based,
					 * so it is not idempotent — if the block
					 * already reflects the delete (post-commit
					 * flush + crash), the entry now at this
					 * offset is a different one (a recreated
					 * file, or the successor the live rm
					 * promoted into a removed separator's
					 * slot) and re-applying excises it. The
					 * undo payload carries the deleted entry
					 * bytes; compare before deleting and skip
					 * when they differ. The LSN check above
					 * cannot be relied on here: the live
					 * delete's IB_LSN stamp goes through a
					 * pwrite that the index-context sync-write
					 * can clobber, so the disk LSN can predate
					 * the delete. */
					{
						uint16_t uoff =
							lf_get16(a->lr + NR_UNDO_OFFSET);
						uint16_t ulen =
							lf_get16(a->lr + NR_UNDO_LENGTH);

						/* Round 263: a different-size
						 * entry at the offset is also a
						 * different entry: the deleted
						 * entry's length is the undo
						 * length, so if the delete has
						 * not been applied the entry at
						 * the offset has exactly that
						 * length. The size-equality
						 * precondition left the
						 * different-size successor
						 * unprotected when the IB_LSN
						 * stamp was missing or clobbered
						 * (rename delete halves, round
						 * 263 probe: successor excised,
						 * ntfsck 4). */
						if (ulen && uoff + ulen <= a->rec_len &&
						    (ulen != esize ||
						     index_entry_differs(e, a->lr + uoff, ulen))) {
							free(buf);
							return plan_skip(r, a->lsn,
									 op, a->undo,
									 "index entry at offset differs from deleted entry");
						}
					}
					memmove(e, e + esize, (size_t)(hdr + used - (e + esize)));
					lf_put32(hdr + IH_INDEX_LENGTH, used - esize);
					break;
				case LOP_WriteEndOfIndexBuffer:
					if (aoff + dlen > IB_INDEX_HEADER + total)
						goto bad_ib;
					lf_put32(hdr + IH_INDEX_LENGTH, dlen + (uint32_t)(e - hdr));
					memmove(e, data, dlen);
					break;
				case LOP_SetIndexEntryVcnAllocation:
					esize = lf_get16(e + IE_LENGTH);
					if (dlen < 8 || esize < IE_MIN_SIZE + 8 || e + esize > hdr + used)
						goto bad_ib;
					lf_put64(e + esize - 8, lf_get64(data));
					break;
				case LOP_UpdateFileNameAllocation:
					if (dlen < FN_DUP_SIZE || e + IE_KEY + FN_DUP_OFFSET + FN_DUP_SIZE > hdr + used)
						goto bad_ib;
					memmove(e + IE_KEY + FN_DUP_OFFSET, data, FN_DUP_SIZE);
					break;
				case LOP_UpdateRecordDataAllocation: {
					uint16_t doff = lf_get16(e + IE_DATA_OFFSET);
					if (e + doff + dlen > hdr + total)
						goto bad_ib;
					memmove(e + doff, data, dlen);
					break;
				}
				default:
					goto bad_ib;
				}
			}
		/* Round 109: the LSN is a high-water mark — never stamp
		 * it backwards. The redo pass replays records in LSN
		 * order, but the dirty-page table can span records
		 * older than the on-disk block (an $INDEX_ALLOCATION
		 * flush emits no DDC, so its DPT entry pins first_lsn
		 * back to the first create). Replaying those old Adds
		 * stamped the block with their (older) LSNs, driving
		 * it backwards past the delete's LSN, so the delete's
		 * skip check (lsn_already_applied) failed and it
		 * re-applied onto the already-flushed block, excising
		 * the entry now at that offset. Stamp the max. */
		if (a->lsn) {
			uint64_t cur_lsn = lf_get64(ib + IB_LSN);
			uint64_t want = old_ib_lsn > a->lsn ? old_ib_lsn : a->lsn;

			if (want > cur_lsn)
				lf_put64(ib + IB_LSN, want);
		}
			if (lfs_fixup_pre_write(ib, bytes - roff, LFS_SECTOR_SIZE)) {
bad_ib:
				free(buf);
				return INCOHERENT(r, "lsn 0x%llx: index operation %s inconsistent",
						  (unsigned long long)a->lsn, ntfs_log_op_name(op));
			}
			break;
		}
		err = attr_io(r, oa, vbo, buf, bytes, true, NULL);
		free(buf);
		if (err)
			return err;
		pe.kind = NTFS_PLAN_CLUSTERS;
		pe.lcn = first_lcn;
		pe.count = (bytes + (uint32_t)(vbo % cs) + cs - 1) / cs;
		return lfs_plan_add(r->log, &pe);
	}
	return INCOHERENT(r, "lsn 0x%llx: op %u (%s) has no apply handler",
			  (unsigned long long)a->lsn, op, ntfs_log_op_name(op));
}

/* ---- Dirty page table helpers ----------------------------------------- */

static uint8_t *find_dp(ntfs_logfile_t *log, uint32_t target_attr, uint64_t vcn)
{
	uint8_t *dp = NULL;

	while ((dp = lfs_table_next(&log->dptbl, dp))) {
		uint64_t dv = lf_get64(dp + DP1_VCN);
		if (lf_get32(dp + DP1_TARGET_ATTR) == target_attr && vcn >= dv &&
		    vcn < dv + lf_get32(dp + DP1_LCNS_FOLLOW))
			return dp;
	}
	return NULL;
}

/* ---- Passes ------------------------------------------------------------ */

/* Round 286: record one owned sub-range for the conditional
 * ClearBits undo. */
static int bmp_mark_owned(struct replay *r, uint32_t ta, uint64_t bit,
			  uint64_t bits)
{
	struct bmp_owned_range *o;

	if (!bits)
		return 0;
	if (r->nbmp_owned == r->cap_bmp_owned) {
		uint32_t ncap = r->cap_bmp_owned ? r->cap_bmp_owned * 2 : 16;
		struct bmp_owned_range *n = realloc(r->bmp_owned,
						    ncap * sizeof(*n));
		if (!n)
			return -ENOMEM;
		r->bmp_owned = n;
		r->cap_bmp_owned = ncap;
	}
	o = &r->bmp_owned[r->nbmp_owned++];
	o->ta = ta;
	o->bit = bit;
	o->bits = bits;
	return 0;
}

/* Mark the intersection of [@bit, @bit+@bits) with target @t owned. */
static int bmp_mark_intersection(struct replay *r,
				 const struct bmp_undo_target *t,
				 uint64_t bit, uint64_t bits)
{
	uint64_t lo = bit > t->bit ? bit : t->bit;
	uint64_t hi = bit + bits < t->bit + t->bits ?
		bit + bits : t->bit + t->bits;

	if (hi <= lo)
		return 0;
	return bmp_mark_owned(r, t->ta, lo, hi - lo);
}

/* Final-state record @no: overlay if replay touched/loaded it,
 * else disk. Returns malloc'd deprotected record or NULL with
 * *@incomplete set when it might be an in-use record we cannot
 * read (torn/BAAD/unreadable); a never-written record returns
 * NULL with *@incomplete clear. */
static uint8_t *bmp_final_record(struct replay *r, uint64_t no,
				 bool *incomplete)
{
	struct ovl_mft *m = ovl_mft_lookup(r, no);
	uint8_t *rec;

	*incomplete = false;
	if (m) {
		if (m->bad) {
			*incomplete = true;
			return NULL;
		}
		rec = malloc(r->rs);
		if (!rec) {
			*incomplete = true;
			return NULL;
		}
		memcpy(rec, m->rec, r->rs);
		return rec;
	}
	rec = malloc(r->rs);
	if (!rec) {
		*incomplete = true;
		return NULL;
	}
	if (r->ap->read_mft_record(r->ap->ctx, no, rec)) {
		free(rec);
		*incomplete = true;
		return NULL;
	}
	if (lf_get32(rec) != LFS_MAGIC_FILE) {
		free(rec);
		return NULL;
	}
	if (lfs_fixup_post_read(rec, r->rs, LFS_SECTOR_SIZE, NULL)) {
		free(rec);
		*incomplete = true;
		return NULL;
	}
	return rec;
}

/*
 * Round 286: apply deferred ClearBits undos (volume bitmaps
 * only; do_action defers them) conditional on ownership in
 * the FINAL post-undo state. Pre-replay ownership cannot
 * distinguish a compensating transaction whose layout is
 * live-owned (fsync landed it; undo must not clear) from a
 * normal ACTIVE transaction whose flushed layout the undo
 * itself removes (create cut points; bits must clear or they
 * leak). Final ownership distinguishes both: clear exactly
 * the bits no in-use record references after redo+undo.
 * Incomplete scan marks every cluster target owned (leak is
 * the safe side).
 */
static int bmp_apply_deferred_clears(struct replay *r)
{
	uint32_t i;
	bool any_cluster = false, scan_incomplete = false;
	int err;

	if (!r->nbmp_targets)
		return 0;
	for (i = 0; i < r->nbmp_targets; i++) {
		struct bmp_undo_target *t = &r->bmp_targets[i];
		struct open_attr *oa;

		if (!t->bits || oa_load(r, t->ta, &oa) || oa->name_len)
			continue;
		if (oa->mft_no == 6 && oa->type == ATTR_TYPE_DATA) {
			any_cluster = true;
		} else if (oa->mft_no == 0 && oa->type == ATTR_TYPE_BITMAP) {
			uint64_t b;

			for (b = 0; b < t->bits; b++) {
				bool incomplete;
				uint8_t *rec = bmp_final_record(r, t->bit + b,
								&incomplete);
				bool owned = incomplete ||
					(rec && (lf_get16(rec + MR_FLAGS) &
						 MFT_RECORD_IN_USE));

				free(rec);
				if (owned) {
					err = bmp_mark_owned(r, t->ta,
							     t->bit + b, 1);
					if (err)
						return err;
				}
			}
		}
	}
	if (any_cluster) {
		err = mft_runs_load(r);
		if (err) {
			scan_incomplete = true;
		} else {
			uint64_t no, total = r->mftdata.data_size / r->rs;

			for (no = 0; no < total; no++) {
				bool incomplete;
				uint8_t *rec = bmp_final_record(r, no,
								&incomplete);
				uint32_t o;

				if (!rec) {
					if (incomplete)
						scan_incomplete = true;
					continue;
				}
				if (!(lf_get16(rec + MR_FLAGS) &
				      MFT_RECORD_IN_USE)) {
					free(rec);
					continue;
				}
				if (!check_file_record_struct(rec, r->rs)) {
					scan_incomplete = true;
					free(rec);
					continue;
				}
				for (o = lf_get16(rec + MR_ATTRS_OFFSET);
				     lf_get32(rec + o + AT_TYPE) !=
					     ATTR_TYPE_END;
				     o += lf_get32(rec + o + AT_LENGTH)) {
					const uint8_t *attr = rec + o;
					struct open_attr tmp;
					uint32_t k;

					if (!attr[AT_NON_RESIDENT])
						continue;
					memset(&tmp, 0, sizeof(tmp));
					if (oa_load_extent(r, &tmp, attr)) {
						scan_incomplete = true;
						free(tmp.runs);
						continue;
					}
					for (k = 0; k < tmp.nruns; k++) {
						if (tmp.runs[k].lcn ==
						    SPARSE_LCN)
							continue;
						for (i = 0;
						     i < r->nbmp_targets;
						     i++) {
							struct bmp_undo_target *t =
								&r->bmp_targets[i];
							struct open_attr *oa;

							if (!t->bits ||
							    oa_load(r, t->ta,
								    &oa) ||
							    oa->name_len ||
							    oa->mft_no != 6 ||
							    oa->type !=
								    ATTR_TYPE_DATA)
								continue;
							err = bmp_mark_intersection(
								r, t,
								tmp.runs[k].lcn,
								tmp.runs[k].len);
							if (err) {
								free(tmp.runs);
								free(rec);
								return err;
							}
						}
					}
					free(tmp.runs);
				}
				free(rec);
			}
		}
		if (scan_incomplete) {
			for (i = 0; i < r->nbmp_targets; i++) {
				struct bmp_undo_target *t = &r->bmp_targets[i];
				struct open_attr *oa;

				if (!t->bits || oa_load(r, t->ta, &oa) ||
				    oa->name_len || oa->mft_no != 6 ||
				    oa->type != ATTR_TYPE_DATA)
					continue;
				err = bmp_mark_owned(r, t->ta, t->bit,
						     t->bits);
				if (err)
					return err;
			}
		}
	}

	/* Clear the non-owned subranges through the overlay. */
	for (i = 0; i < r->nbmp_targets; i++) {
		struct bmp_undo_target *t = &r->bmp_targets[i];
		struct open_attr *oa;
		uint64_t cur, end;
		bool cleared_any = false;

		if (!t->bits || oa_load(r, t->ta, &oa))
			continue;
		cur = t->bit;
		end = t->bit + t->bits;
		while (cur < end) {
			uint64_t next = end;
			uint32_t j;
			bool owned = false;

			for (j = 0; j < r->nbmp_owned; j++) {
				struct bmp_owned_range *ow = &r->bmp_owned[j];
				uint64_t oend = ow->bit + ow->bits;

				if (ow->ta != t->ta || oend <= cur ||
				    ow->bit >= end)
					continue;
				if (ow->bit <= cur) {
					owned = true;
					if (oend < next)
						next = oend;
				} else if (ow->bit < next) {
					next = ow->bit;
				}
			}
			if (!owned && cur / 8 < oa->data_size) {
				uint64_t byte_lo = cur / 8;
				uint64_t byte_hi = (next + 7) / 8;
				uint32_t nbytes;
				uint8_t *buf;

				if (byte_hi > oa->data_size)
					byte_hi = oa->data_size;
				nbytes = (uint32_t)(byte_hi - byte_lo);
				buf = malloc(nbytes ? nbytes : 1);
				if (!buf)
					return -ENOMEM;
				err = attr_io(r, oa, byte_lo, buf, nbytes,
					      false, NULL);
				if (!err) {
					bitmap_op(buf,
						  (uint32_t)(cur - byte_lo * 8),
						  (uint32_t)(next - cur),
						  false);
					err = attr_io(r, oa, byte_lo, buf,
						      nbytes, true, NULL);
				}
				free(buf);
				if (err)
					return err;
				cleared_any = true;
			}
			cur = next;
		}
		if (cleared_any)
			r->res->records_undone++;
	}
	return 0;
}

static int analysis_pass(struct replay *r, uint64_t *rlsn_out)
{
	ntfs_logfile_t *log = r->log;
	struct lfs_record rec;
	uint64_t lsn = log->checkpoint_lsn, rlsn = 0;
	int err;

	if (!log->trtbl.buf) {
		err = lfs_table_init(&log->trtbl, TR_SIZE, 5);
		if (err)
			return err;
	}
	if (!log->oatbl.buf) {
		err = lfs_table_init(&log->oatbl, (uint16_t)log->bytes_per_attr_entry, 8);
		if (err)
			return err;
	}

	err = lfs_read_record(log, lsn, &rec);
	if (err)
		return err;
	for (;;) {
		uint64_t next;
		const uint8_t *lr;
		uint32_t tid;
		uint16_t redo_op;
		uint8_t *tr;

		err = lfs_next_lsn(log, &rec, &next);
		lfs_free_record(&rec);
		if (err)
			return err;
		if (!next)
			break;
		lsn = next;
		err = lfs_read_record(log, lsn, &rec);
		if (err)
			return err;
		r->res->records_analyzed++;
		if (!rlsn)
			rlsn = lsn;
		if (lf_get32(rec.hdr + LR_RECORD_TYPE) != LFS_RECORD_TYPE_CLIENT)
			continue;
		if (!lfs_check_client_rec(&rec, log->bytes_per_attr_entry, NULL)) {
			lfs_free_record(&rec);
			return lfs_seterr(log, -EINVAL, "analysis: malformed client record at lsn 0x%llx",
					  (unsigned long long)lsn);
		}
		lr = rec.data;
		tid = lf_get32(rec.hdr + LR_TRANSACTION_ID);
		redo_op = lf_get16(lr + NR_REDO_OP);

		/* Transaction table upkeep. Table dumps are not
		 * transaction activity: they carry the last
		 * transaction's tid by construction (lw_dump_table
		 * appends with 0x18) but they are snapshots of the
		 * tables, and a dump that lands after its transaction
		 * was forgotten — the close checkpoint's dumps, when
		 * the crash cut the close before its restart record —
		 * would otherwise re-allocate the freed entry as
		 * ACTIVE and report a phantom active transaction with
		 * nothing to undo. The dumps are handled by the
		 * checkpoint-load path (and hit the switch's default
		 * case here), so they need no upkeep at all.
		 * DeleteDirtyClusters is log-client bookkeeping too
		 * (the flush notification, Phase 4 step 2): it carries
		 * the same 0x18 tid by construction but names no
		 * transaction, so upkeep would resurrect a forgotten
		 * transaction as a phantom ACTIVE one at that tid. */
		tr = NULL;
		if (!op_is_table_dump(redo_op) &&
		    redo_op != LOP_DeleteDirtyClusters) {
			if (!lfs_table_entry_ok(&log->trtbl, tid)) {
				tr = lfs_table_alloc_at(&log->trtbl, tid);
				if (!tr) {
					lfs_free_record(&rec);
					return lfs_seterr(log, -EINVAL, "analysis: bad transaction id 0x%x", tid);
				}
				tr[TR_STATE] = TRANSACTION_ACTIVE;
				lf_put64(tr + TR_FIRST_LSN, lsn);
			}
			tr = log->trtbl.buf + tid;
			lf_put64(tr + TR_PREV_LSN, lsn);
			lf_put64(tr + TR_UNDO_NEXT_LSN, lsn);
			if (lf_get16(lr + NR_UNDO_OP) == LOP_CompensationLogRecord)
				lf_put64(tr + TR_UNDO_NEXT_LSN, lf_get64(rec.hdr + LR_CLIENT_UNDO_NEXT_LSN));
		}

		if (op_is_mft(redo_op) || op_is_attr(redo_op)) {
			uint16_t ta = lf_get16(lr + NR_TARGET_ATTRIBUTE);
			uint64_t tvcn = lf_get64(lr + NR_TARGET_VCN);
			uint16_t lcns = lf_get16(lr + NR_LCNS_TO_FOLLOW);
			uint8_t *dp = find_dp(log, ta, tvcn);
			uint32_t per_page, i;

			if (!dp) {
				if (log->dptbl.buf) {
					per_page = (lfs_table_esize(&log->dptbl) - DP1_SIZE) / 8;
				} else {
					per_page = log->clst_per_page;
					err = lfs_table_init(&log->dptbl, (uint16_t)(DP1_SIZE + 8 * per_page), 32);
					if (err) {
						lfs_free_record(&rec);
						return err;
					}
				}
				dp = lfs_table_alloc(&log->dptbl);
				if (!dp) {
					lfs_free_record(&rec);
					return -ENOMEM;
				}
				lf_put32(dp + DP1_TARGET_ATTR, ta);
				lf_put32(dp + DP1_TRANSFER_LEN, per_page * r->cs);
				lf_put32(dp + DP1_LCNS_FOLLOW, per_page);
				lf_put64(dp + DP1_VCN, tvcn & ~((uint64_t)per_page - 1));
				lf_put64(dp + DP1_OLDEST_LSN, lsn);
			}
			per_page = lf_get32(dp + DP1_LCNS_FOLLOW);
			for (i = 0; i < lcns; i++) {
				uint64_t j = tvcn - lf_get64(dp + DP1_VCN) + i;
				if (j < per_page)
					lf_put64(dp + DP1_PAGE_LCNS + 8 * j, lf_get64(lr + NR_PAGE_LCNS + 8 * i));
			}
			continue;
		}
		switch (redo_op) {
		case LOP_DeleteDirtyClusters: {
			uint16_t rlen = lf_get16(lr + NR_REDO_LENGTH);
			const uint8_t *rg = lr + lf_get16(lr + NR_REDO_OFFSET);
			uint32_t n = rlen / LR_RANGE_SIZE, k;
			for (k = 0; k < n; k++) {
				uint64_t l0 = lf_get64(rg + k * LR_RANGE_SIZE);
				uint64_t le = l0 + lf_get64(rg + k * LR_RANGE_SIZE + 8) - 1;
				uint8_t *dp = NULL;
				while ((dp = lfs_table_next(&log->dptbl, dp))) {
					uint32_t cnt = lf_get32(dp + DP1_LCNS_FOLLOW), j;
					for (j = 0; j < cnt; j++) {
						uint64_t l = lf_get64(dp + DP1_PAGE_LCNS + 8 * j);
						if (l >= l0 && l <= le)
							lf_put64(dp + DP1_PAGE_LCNS + 8 * j, 0);
					}
				}
			}
			/* Round 283: an entry whose slots are all retired
			 * is dropped, mirroring the writer. Retirement
			 * means the page was durable at that point; if a
			 * later record re-dirties it, that starts a new
			 * epoch and the recreated entry's oldest_lsn is
			 * that record's. Keeping the entry would keep
			 * its ancient oldest_lsn, and redo would re-apply
			 * every superseded record for the page — measured
			 * tearing a bitmap: stale ClearBits redone after
			 * the clusters were reallocated unjournaled,
			 * clearing owned clusters' bits. */
			{
				uint8_t *dp = NULL;
				while ((dp = lfs_table_next(&log->dptbl, dp))) {
					uint32_t cnt = lf_get32(dp + DP1_LCNS_FOLLOW), j;
					bool empty = true;
					for (j = 0; j < cnt; j++) {
						if (lf_get64(dp + DP1_PAGE_LCNS + 8 * j)) {
							empty = false;
							break;
						}
					}
					if (empty)
						lfs_table_free_idx(&log->dptbl,
							lfs_table_off(&log->dptbl, dp));
				}
			}
			break;
		}
		case LOP_OpenNonresidentAttribute: {
			uint16_t ta = lf_get16(lr + NR_TARGET_ATTRIBUTE);
			uint16_t redo_off = lf_get16(lr + NR_REDO_OFFSET);
			uint8_t *oe = lfs_table_alloc_at(&log->oatbl, ta);
			if (!oe || redo_off + log->bytes_per_attr_entry > rec.data_len) {
				lfs_free_record(&rec);
				return lfs_seterr(log, -EINVAL, "analysis: bad OpenNonresidentAttribute");
			}
			memcpy(oe + 4, lr + redo_off + 4, log->bytes_per_attr_entry - 4);
			/* The undo data carries the attribute name; stash it in the
			 * names blob so oa_load finds it. */
			if (lf_get16(lr + NR_UNDO_LENGTH)) {
				uint16_t nb = lf_get16(lr + NR_UNDO_LENGTH);
				uint32_t nl = log->attr_names_len;
				uint8_t *nn = realloc(log->attr_names, nl + AN_NAME + nb + AN_NAME);
				if (!nn) {
					lfs_free_record(&rec);
					return -ENOMEM;
				}
				/* Drop the terminating zero entry if present. */
				if (nl >= AN_NAME && !lf_get16(nn + nl - AN_NAME))
					nl -= AN_NAME;
				lf_put16(nn + nl + AN_OFFSET, ta);
				lf_put16(nn + nl + AN_NAME_BYTES, nb);
				memcpy(nn + nl + AN_NAME, lr + lf_get16(lr + NR_UNDO_OFFSET), nb);
				lf_put32(nn + nl + AN_NAME + nb, 0);
				log->attr_names = nn;
				log->attr_names_len = nl + AN_NAME + nb + AN_NAME;
			}
			break;
		}
		case LOP_HotFix: {
			uint16_t ta = lf_get16(lr + NR_TARGET_ATTRIBUTE);
			uint64_t tvcn = lf_get64(lr + NR_TARGET_VCN);
			uint8_t *dp = find_dp(log, ta, tvcn);
			if (dp) {
				uint64_t j = tvcn - lf_get64(dp + DP1_VCN);
				if (lf_get64(dp + DP1_PAGE_LCNS + 8 * j))
					lf_put64(dp + DP1_PAGE_LCNS + 8 * j, lf_get64(lr + NR_PAGE_LCNS));
			}
			break;
		}
		case LOP_EndTopLevelAction:
			lf_put64(tr + TR_PREV_LSN, lsn);
			lf_put64(tr + TR_UNDO_NEXT_LSN, lf_get64(rec.hdr + LR_CLIENT_UNDO_NEXT_LSN));
			break;
		case LOP_PrepareTransaction:
			tr[TR_STATE] = TRANSACTION_PREPARED;
			break;
		case LOP_CommitTransaction:
			tr[TR_STATE] = TRANSACTION_COMMITTED;
			break;
		case LOP_ForgetTransaction:
			lfs_table_free_idx(&log->trtbl, tid);
			break;
		default:
			break;
		}
	}

	/* Redo lsn: lowest of dirty page oldest lsns and transaction first lsns. */
	{
		uint8_t *e = NULL;
		while ((e = lfs_table_next(&log->dptbl, e))) {
			uint64_t l = lf_get64(e + DP1_OLDEST_LSN);
			if (l && (!rlsn || l < rlsn))
				rlsn = l;
		}
		e = NULL;
		while ((e = lfs_table_next(&log->trtbl, e))) {
			uint64_t l = lf_get64(e + TR_FIRST_LSN);
			if (l && (!rlsn || l < rlsn))
				rlsn = l;
			if (e[TR_STATE] == TRANSACTION_COMMITTED)
				r->res->transactions_committed++;
			else if (e[TR_STATE] == TRANSACTION_ACTIVE)
				r->res->transactions_active++;
		}
	}
	r->res->dirty_pages = lfs_table_total(&log->dptbl);
	*rlsn_out = rlsn;
	return 0;
}

/* Seed run overrides from the dirty page table. */
static int prepare_dirty_pages(struct replay *r)
{
	ntfs_logfile_t *log = r->log;
	uint8_t *dp = NULL;
	int err;

	while ((dp = lfs_table_next(&log->dptbl, dp))) {
		uint32_t ta = lf_get32(dp + DP1_TARGET_ATTR);
		uint32_t cnt = lf_get32(dp + DP1_LCNS_FOLLOW), i;
		struct open_attr *oa;

		if (!lfs_table_entry_ok(&log->oatbl, ta))
			continue;
		err = oa_load(r, ta, &oa);
		if (err) {
			/* Attribute no longer exists: its pages cannot matter. */
			lfs_msg(log, 1, "dirty page for unavailable attribute 0x%x ignored", ta);
			continue;
		}
		for (i = 0; i < cnt; i++) {
			uint64_t vcn = lf_get64(dp + DP1_VCN) + i;
			uint64_t lcn = lf_get64(dp + DP1_PAGE_LCNS + 8 * i);
			uint64_t size = (vcn + 1) * r->cs, cur;

			if (!lcn)
				continue;
			/*
			 * $MFT:$DATA is never remapped from the log: MFT records are
			 * addressed by number and H1 verifies the logged LCNs against
			 * record 0's run list instead (fslog.c only exempts the first
			 * four records; the rest of its override is unused because it
			 * reads records through mi_get()).
			 */
			if (oa_is_mft_data(oa))
				continue;
			/* Never remap the first system records of $MFTMirr either. */
			if (oa->mft_no <= MFT_REC_MIRR && oa->type == ATTR_TYPE_DATA &&
			    size < (uint64_t)(MFT_REC_VOL + 1) * r->rs)
				continue;
			if (run_lookup(oa, vcn, &cur) && cur == lcn)
				continue;
			err = run_override(oa, vcn, lcn);
			if (err)
				return err;
		}
	}
	return 0;
}

static int redo_pass(struct replay *r, uint64_t rlsn)
{
	ntfs_logfile_t *log = r->log;
	struct lfs_record rec;
	uint64_t lsn = rlsn;
	int err;

	if (!lfs_table_total(&log->dptbl) || !rlsn)
		return 0;
	err = lfs_read_record(log, lsn, &rec);
	if (err)
		return err;
	for (;;) {
		const uint8_t *lr = rec.data;
		uint16_t lcns, ta, op;
		uint64_t tvcn, lcn;
		uint8_t *dp;
		struct open_attr *oa;
		struct action_ctx a;
		uint32_t dlen, saved_len, i;
		uint64_t next;

		if (lf_get32(rec.hdr + LR_RECORD_TYPE) != LFS_RECORD_TYPE_CLIENT)
			goto next_rec;
		{
			const char *why = NULL;

			if (!lfs_check_client_rec(&rec, log->bytes_per_attr_entry, &why)) {
				lfs_free_record(&rec);
				return lfs_seterr(log, -EINVAL,
						  "redo: malformed client record at lsn 0x%llx: %s",
						  (unsigned long long)lsn, why ? why : "?");
			}
		}
		/* Round 150: resolve the current transaction's deferred
		 * Deallocates at its Commit record. lsn IS last_lsn(T)
		 * (the Commit record's own LSN), which is exactly the
		 * discriminator the stale-flush guard needs. Commit
		 * records carry no target attribute and never reach
		 * do_action, so they are resolved here instead. */
		if (lf_get16(lr + NR_REDO_OP) == LOP_CommitTransaction) {
			err = r150_resolve_deallocs(r, lsn);
			if (err)
				goto fail;
			goto next_rec;
		}
		lcns = lf_get16(lr + NR_LCNS_TO_FOLLOW);
		if (!lcns)
			goto next_rec;
		ta = lf_get16(lr + NR_TARGET_ATTRIBUTE);
		tvcn = lf_get64(lr + NR_TARGET_VCN);
		dp = find_dp(log, ta, tvcn);
		if (!dp || lsn < lf_get64(dp + DP1_OLDEST_LSN))
			goto next_rec;
		err = oa_load(r, ta, &oa);
		if (err) {
			const char *dead = oa_dead_incarnation(r, ta);

			if (dead) {
				err = plan_skip(r, lsn,
						lf_get16(lr + NR_REDO_OP),
						false, dead);
				if (err < 0)
					goto fail;
				goto next_rec;
			}
			lfs_free_record(&rec);
			return lfs_seterr(log, -EINVAL, "redo: lsn 0x%llx targets unloadable attribute 0x%x",
					  (unsigned long long)lsn, ta);
		}
		{
			const char *dead = oa_dead_incarnation(r, ta);

			if (dead) {
				err = plan_skip(r, lsn,
						lf_get16(lr + NR_REDO_OP),
						false, dead);
				if (err < 0)
					goto fail;
				goto next_rec;
			}
		}
		if (!run_lookup(oa, tvcn, &lcn) || lcn == SPARSE_LCN) {
			/*
			 * A truncated attribute may legitimately have lost the page
			 * (fslog.c skips too). $MFT never shrinks, so an MFT record
			 * outside $MFT's run list means the log and record 0 disagree.
			 */
			if (op_is_mft(lf_get16(lr + NR_REDO_OP))) {
				err = lfs_seterr(log, -EINVAL, "redo: lsn 0x%llx targets $MFT vcn %llu outside its run list",
						 (unsigned long long)lsn, (unsigned long long)tvcn);
				goto fail;
			}
			err = plan_skip(r, lsn, lf_get16(lr + NR_REDO_OP), false, "target vcn not allocated");
			if (err < 0)
				goto fail;
			goto next_rec;
		}
		dlen = lf_get16(lr + NR_REDO_LENGTH);
		saved_len = dlen;
		/* Shorten by clusters deleted since (DeleteDirtyClusters zeroed them). */
		for (i = lcns; i; i--) {
			uint64_t j = tvcn - lf_get64(dp + DP1_VCN);
			uint32_t voff = lf_get16(lr + NR_RECORD_OFFSET) + lf_get16(lr + NR_ATTRIBUTE_OFFSET) +
					(lf_get16(lr + NR_CLUSTER_BLOCK_OFFSET) << LFS_SECTOR_SHIFT);
			uint32_t alen;
			if (lf_get64(dp + DP1_PAGE_LCNS + 8 * (j + i - 1)))
				break;
			if (!saved_len)
				saved_len = 1;
			alen = (i - 1) * r->cs;
			if (voff >= alen)
				dlen = 0;
			else if (voff + dlen > alen)
				dlen = alen - voff;
		}
		if (!dlen && saved_len)
			goto next_rec;
		op = lf_get16(lr + NR_REDO_OP);
		if (can_skip_action(op))
			goto next_rec;
		memset(&a, 0, sizeof(a));
		a.lsn = lsn;
		a.lr = lr;
		a.rec_len = rec.data_len;
		a.op = op;
		a.data = lr + lf_get16(lr + NR_REDO_OFFSET);
		a.dlen = dlen;
		err = do_action(r, ta, &a);
		if (err < 0)
			goto fail;
		if (err == 0)
			r->res->records_redone++;
next_rec:
		err = lfs_next_lsn(log, &rec, &next);
		lfs_free_record(&rec);
		if (err)
			return err;
		if (!next)
			return 0;
		lsn = next;
		err = lfs_read_record(log, lsn, &rec);
		if (err)
			return err;
		continue;
fail:
		lfs_free_record(&rec);
		return err;
	}
}

static int undo_pass(struct replay *r)
{
	ntfs_logfile_t *log = r->log;
	uint8_t *tr = NULL;
	int err;

	while ((tr = lfs_table_next(&log->trtbl, tr))) {
		uint64_t lsn = lf_get64(tr + TR_UNDO_NEXT_LSN);
		struct lfs_record rec;

		if (tr[TR_STATE] != TRANSACTION_ACTIVE || !lsn)
			continue;
		while (lsn) {
			const uint8_t *lr;
			uint16_t op, ta;
			struct action_ctx a;

			if (!lfs_lsn_in_file(log, lsn))
				break;
			err = lfs_read_record(log, lsn, &rec);
			if (err)
				return err;
			if (lf_get32(rec.hdr + LR_RECORD_TYPE) != LFS_RECORD_TYPE_CLIENT ||
			    !lfs_check_client_rec(&rec, log->bytes_per_attr_entry, NULL)) {
				lfs_free_record(&rec);
				return lfs_seterr(log, -EINVAL, "undo: malformed record at lsn 0x%llx",
						  (unsigned long long)lsn);
			}
			lr = rec.data;
			op = lf_get16(lr + NR_UNDO_OP);
			ta = lf_get16(lr + NR_TARGET_ATTRIBUTE);
			if (op != LOP_Noop && !can_skip_action(op)) {
				memset(&a, 0, sizeof(a));
				a.lsn = 0;
				a.lr = lr;
				a.rec_len = rec.data_len;
				a.op = op;
				a.undo = true;
				a.data = lr + lf_get16(lr + NR_UNDO_OFFSET);
				a.dlen = lf_get16(lr + NR_UNDO_LENGTH);
				err = do_action(r, ta, &a);
				if (err < 0) {
					lfs_free_record(&rec);
					return err;
				}
				if (err == 0)
					r->res->records_undone++;
			}
			lsn = lf_get64(rec.hdr + LR_CLIENT_UNDO_NEXT_LSN);
			lfs_free_record(&rec);
		}
	}
	return 0;
}

/* ---- Flush ------------------------------------------------------------- */

/*
 * $MFTMirr's $DATA, for the copies flush_overlay() and heal_mirror()
 * keep in it. If its record is unusable, @mirr is left without runs
 * and no copy is written: the mirror is a backup, and doing without
 * must not stop the replay. Loaded before any loop over the overlay
 * records: ovl_get_mft() can realloc r->mft, which would invalidate
 * a loop pointer into it (G65, round 124 — the old in-loop load
 * needed a re-acquire; loading first removes the hazard). Round 297,
 * upstream finding 37 (24d602d).
 */
static void load_mirror(struct replay *r, struct open_attr *mirr)
{
	struct ovl_mft *m;
	uint32_t o;

	memset(mirr, 0, sizeof(*mirr));
	if (ovl_get_mft(r, MFT_REC_MIRR, false, &m) || m->bad ||
	    !check_file_record(m->rec, r->rs))
		return;
	for (o = lf_get16(m->rec + MR_ATTRS_OFFSET);
	     lf_get32(m->rec + o + AT_TYPE) != ATTR_TYPE_END;
	     o += lf_get32(m->rec + o + AT_LENGTH)) {
		if (lf_get32(m->rec + o + AT_TYPE) == ATTR_TYPE_DATA &&
		    !m->rec[o + AT_NAME_LENGTH]) {
			if (oa_load_extent(r, mirr, m->rec + o))
				mirr->nruns = 0;
			return;
		}
	}
}

/*
 * Write @rec, MFT record @mft_no as it stands in $MFT, to its place
 * in $MFTMirr, if the mirror holds that record: the first four, or
 * as many as fill a cluster when that is more. A stale copy of one
 * of the first 16 makes the next mount read-only for errors
 * (check_mft_mirror compares those), and ntfs-3g refuses the volume.
 * A record can span clusters (512-byte ones), so each cluster is
 * looked up, compared and rewritten on its own — the old code wrote
 * one cluster per record for records 0-3 only, which left records
 * 4-15 stale at clusters above 4 KiB and copied a whole record into
 * a one-cluster buffer at 512-byte clusters (heap overflow, half
 * the record on disk). Only clusters whose bytes differ are
 * written. Returns the number of clusters written. Finding 37.
 */
static int write_mirror(struct replay *r, const struct open_attr *mirr,
			uint64_t mft_no, const uint8_t *rec)
{
	uint64_t vbo = mft_no * r->rs, lcn;
	uint32_t done, ofs, n;
	uint8_t *cl;
	int written = 0;

	if (!mirr->nruns || vbo + r->rs > mirr->data_size)
		return 0;
	cl = malloc(r->cs);
	if (!cl)
		return 0;
	for (done = 0; done < r->rs; done += n) {
		ofs = (uint32_t)((vbo + done) % r->cs);
		n = r->cs - ofs < r->rs - done ? r->cs - ofs : r->rs - done;
		if (!run_lookup(mirr, (vbo + done) / r->cs, &lcn) ||
		    lcn == SPARSE_LCN ||
		    r->ap->read_clusters(r->ap->ctx, lcn, 1, cl))
			break;
		if (memcmp(cl + ofs, rec + done, n) == 0)
			continue;
		memcpy(cl + ofs, rec + done, n);
		if (r->ap->write_clusters(r->ap->ctx, lcn, 1, cl))
			break;
		written++;
	}
	free(cl);
	return written;
}

/*
 * Heal $MFTMirr for every record it holds. A crash between a system
 * record's $MFT writeback and its mirror bio leaves the mirror stale
 * by that write
 * — the unmount's dirty-flag clear in record 3 is the routine case,
 * and round 64's eager dirty-flag write (docs/F24-EAGER-DIRTY-DESIGN.md)
 * is another: it is the first write of a mutating operation, before
 * anything reaches the log, so the log is still clean and a torn
 * mirror from its split pair has no replay to heal it unless this
 * runs on a clean log too. No log record ever touches record 3, so
 * the redo/undo passes never put it in the overlay. Records 4-15
 * (the root folder is 5) have the same torn-pair shape at clusters
 * above 4 KiB, where the mirror holds them and check_mft_mirror
 * compares them: healing only 0-3 left the volume read-only for
 * errors on every mount (finding 37). After replay $MFT is
 * authoritative: bring the mirror into agreement for every record
 * it holds, re-checking the ones the flush loop synced (a record
 * it synced compares equal and is skipped). The comparison and the
 * copy use the raw on-disk bytes: protecting a copy would bump the
 * USN (lfs_fixup_pre_write increments it on every call), so a
 * freshly protected record never matches the bytes on disk and the
 * "healed" mirror would then mismatch $MFT. A record that fails
 * validation (on a deprotected copy) is left alone — the mirror
 * stays the better copy and chkdsk owns it. A mirror write failure
 * is not fatal — the volume is still consistent, only its backup is
 * stale — so it is counted, not returned. Runs on every successful
 * real (non-dry) replay, including a clean log: on a consistent
 * volume the comparison finds nothing to do and nothing is written.
 */
static void heal_mirror(struct replay *r)
{
	struct open_attr mirr;
	uint64_t i, nrec;

	load_mirror(r, &mirr);
	if (!mirr.nruns) {
		free(mirr.runs);
		return;
	}
	/* Every record the mirror holds; the cap only bounds a corrupt
	 * data_size (a well-formed mirror is four records or one
	 * cluster, at most 64 records). */
	nrec = mirr.data_size / r->rs;
	if (nrec > 4096)
		nrec = 4096;
	for (i = 0; i < nrec; i++) {
		uint8_t *raw, *rec;
		int written;

		raw = malloc(r->rs);
		if (!raw)
			break;
		if (r->ap->read_mft_record(r->ap->ctx, i, raw)) {
			free(raw);
			continue;
		}
		/* Validate on a deprotected copy; compare and copy raw. */
		rec = malloc(r->rs);
		if (!rec) {
			free(raw);
			break;
		}
		memcpy(rec, raw, r->rs);
		if (lf_get32(rec) != LFS_MAGIC_FILE ||
		    lfs_fixup_post_read(rec, r->rs, LFS_SECTOR_SIZE, NULL) ||
		    !check_file_record(rec, r->rs)) {
			free(rec);
			free(raw);
			continue;
		}
		free(rec);
		written = write_mirror(r, &mirr, i, raw);
		if (written > 0) {
			r->res->mirror_records_healed++;
			r->res->clusters_written += written;
		}
		free(raw);
	}
	free(mirr.runs);
}

static int flush_overlay(struct replay *r)
{
	uint32_t i;
	int err;
	struct open_attr mirr;

	/* Round 153: mirr is a stack local, not in r->oa[], so
	 * replay_free never frees mirr.runs — every return below
	 * must free it first (heal_mirror frees its own at the
	 * end; this function returns early, so it frees inline).
	 * Round 297 (finding 37): loaded before the loop, so the
	 * ovl_get_mft() realloc cannot invalidate a loop pointer
	 * (G65) and every record the mirror holds is kept current,
	 * not just 0-3. */
	load_mirror(r, &mirr);
	for (i = 0; i < r->nmft; i++) {
		struct ovl_mft *m = &r->mft[i];
		uint8_t *copy;

		if (!m->dirty)
			continue;
		copy = malloc(r->rs);
		if (!copy) {
			free(mirr.runs);
			return -ENOMEM;
		}
		memcpy(copy, m->rec, r->rs);
		if (lf_get32(copy) == LFS_MAGIC_FILE && lfs_fixup_pre_write(copy, r->rs, LFS_SECTOR_SIZE)) {
			free(copy);
			free(mirr.runs);
			return lfs_seterr(r->log, -EINVAL, "mft record %llu: cannot protect",
					  (unsigned long long)m->mft_no);
		}
		err = r->ap->write_mft_record(r->ap->ctx, m->mft_no, copy);
		if (err) {
			free(copy);
			free(mirr.runs);
			return lfs_seterr(r->log, err < 0 ? err : -EIO, "write mft record %llu failed",
					  (unsigned long long)m->mft_no);
		}
		r->res->mft_records_written++;
		/* Keep $MFTMirr in sync for every record it holds. */
		write_mirror(r, &mirr, m->mft_no, copy);
		free(copy);
	}
	/* Round 153: mirr is dead after this loop — free its runs here
	 * so the cluster/sync returns below stay leak-free. */
	free(mirr.runs);
	/* Clusters: coalesce runs of consecutive dirty lcns. */
	for (i = 0; i < r->clu_cap; i++) {
		struct ovl_clu *c = &r->clu[i];
		uint64_t lcn;
		uint32_t n = 0, k;
		uint8_t *buf;
		struct ovl_clu *cc;

		if (!c->used || !c->dirty)
			continue;
		lcn = c->lcn;
		/* Walk back to the start of the dirty run. */
		while (lcn > 0 && (cc = ovl_clu_find(r, lcn - 1, false)) && cc->dirty)
			lcn--;
		while ((cc = ovl_clu_find(r, lcn + n, false)) && cc->dirty && n < 256)
			n++;
		buf = malloc((size_t)n * r->cs);
		if (!buf)
			return -ENOMEM;
		for (k = 0; k < n; k++) {
			cc = ovl_clu_find(r, lcn + k, false);
			memcpy(buf + (size_t)k * r->cs, cc->data, r->cs);
			cc->dirty = false;
		}
		err = r->ap->write_clusters(r->ap->ctx, lcn, n, buf);
		free(buf);
		if (err)
			return lfs_seterr(r->log, err < 0 ? err : -EIO, "write clusters %llu+%u failed",
					  (unsigned long long)lcn, n);
		r->res->clusters_written += n;
	}
	if (r->ap->sync) {
		err = r->ap->sync(r->ap->ctx);
		if (err) {
			/* Everything above succeeded; only the barrier did not.
			 * Tell the caller, so it can say so instead of implying
			 * the volume is half-written. */
			r->res->flush_failed = true;
			return lfs_seterr(r->log, err < 0 ? err : -EIO,
					  "the device refused the final flush");
		}
	}
	return 0;
}

/*
 * Heuristic H3: the overlay keeps MFT records and clusters separately. A
 * dirty cluster that lies inside $MFT:$DATA would race the record writes,
 * so such a plan is refused (NTFS logs MFT changes as record operations,
 * never as cluster writes to $MFT).
 */
static int check_overlay_aliasing(struct replay *r)
{
	uint32_t i, k;
	int err;

	for (i = 0; i < r->clu_cap; i++) {
		struct ovl_clu *c = &r->clu[i];
		if (!c->used || !c->dirty)
			continue;
		err = mft_runs_load(r);
		if (err)
			return err;
		for (k = 0; k < r->mftdata.nruns; k++) {
			const struct run *rl = &r->mftdata.runs[k];
			if (rl->lcn != SPARSE_LCN && c->lcn >= rl->lcn && c->lcn < rl->lcn + rl->len)
				return lfs_seterr(r->log, -EINVAL,
						  "cluster %llu written by replay lies inside $MFT",
						  (unsigned long long)c->lcn);
		}
	}
	return 0;
}

static void replay_free(struct replay *r)
{
	uint32_t i;

	free(r->mftdata.runs);
	free(r->mftdata.ovr);
	free(r->bmp_targets);
	free(r->bmp_owned);

	for (i = 0; i < r->nmft; i++)
		free(r->mft[i].rec);
	free(r->mft);
	for (i = 0; i < r->clu_cap; i++)
		if (r->clu[i].used)
			free(r->clu[i].data);
	free(r->clu);
	for (i = 0; i < r->noa; i++) {
		free(r->oa[i].runs);
		free(r->oa[i].ovr);
	}
	free(r->oa);
}

int ntfs_logfile_replay(ntfs_logfile_t *log, const struct ntfs_log_apply *apply, bool dry_run,
			struct ntfs_log_replay_result *result)
{
	struct replay r;
	uint64_t rlsn = 0;
	int err;

	memset(result, 0, sizeof(*result));
	if (!apply || !apply->read_mft_record || !apply->read_clusters ||
	    (!dry_run && (!apply->write_mft_record || !apply->write_clusters)))
		return -EINVAL;

	memset(&r, 0, sizeof(r));
	r.log = log;
	r.ap = apply;
	r.dry_run = dry_run;
	r.res = result;
	r.cs = log->geom.cluster_size;
	r.rs = log->geom.mft_record_size;
	log->plan_len = 0;

	if (log->state == NTFS_LOG_EMPTY || log->state == NTFS_LOG_CLEAN) {
		/* Nothing to replay, but the mirror may still be stale:
		 * a crash between a record 0-3 $MFT writeback and its
		 * mirror bio leaves the mirror behind with a clean log
		 * (round 64's eager dirty-flag write is the first write
		 * of an operation, before anything reaches the log; the
		 * unmount's flag clear lands after the log was retired).
		 * The heal at out: covers it. */
		err = 0;
		goto out;
	}
	if (log->state == NTFS_LOG_CORRUPT || log->state == NTFS_LOG_UNSUPPORTED)
		return -EINVAL;
	if (log->state == NTFS_LOG_CHKDSK)
		return lfs_seterr(log, -EINVAL, "restart page written by chkdsk: let Windows finish");

	err = lfs_tail_scan(log);
	if (err)
		goto out;
	err = lfs_load_checkpoint(log);
	if (err == -ENOENT) {
		err = 0;	/* no checkpoint: nothing was ever logged */
		goto out;
	}
	if (err)
		goto out;
	if (!log->checkpoint_lsn) {
		err = 0;
		goto out;
	}
	err = analysis_pass(&r, &rlsn);
	if (err)
		goto out;
	result->redo_lsn = rlsn;
	if (!lfs_table_total(&log->dptbl) && !lfs_table_total(&log->trtbl)) {
		lfs_msg(log, 2, "analysis: no dirty pages and no open transactions");
		err = 0;
		goto out;
	}
	/* Open attribute slots. */
	r.noa = log->oatbl.buf ? (log->oatbl.bytes - RT_HEADER_SIZE) / lfs_table_esize(&log->oatbl) : 0;
	r.oa = calloc(r.noa ? r.noa : 1, sizeof(*r.oa));
	if (!r.oa) {
		err = -ENOMEM;
		goto out;
	}
	err = prepare_dirty_pages(&r);
	if (err)
		goto out;
	err = redo_pass(&r, rlsn);
	if (err)
		goto out;
	err = undo_pass(&r);
	if (err)
		goto out;
	err = bmp_apply_deferred_clears(&r);
	if (err)
		goto out;
	err = check_overlay_aliasing(&r);
	if (err)
		goto out;
	if (!dry_run) {
		err = flush_overlay(&r);
		if (err)
			goto out;
	}
	err = 0;
out:
	/*
	 * Heal $MFTMirr last, on every successful real replay — after
	 * the flush, so it reads the final on-disk records, and on a
	 * clean log too (see the CLEAN early-out above). Never on a
	 * dry run (it writes) and never after a failed replay.
	 */
	if (!dry_run && !err)
		heal_mirror(&r);
	if (err == -EINVAL)
		result->needs_chkdsk = true;
	result->plan = log->plan;
	result->plan_len = log->plan_len;
	replay_free(&r);
	return err;
}
