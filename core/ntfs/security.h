// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ntfs_sd_dacl_mode() - map a Windows security descriptor's DACL to Unix
 * permission bits (docs/ACL-DESIGN.md §2).
 *
 * The parser and the DACL rewrite are pure (no I/O, no globals), so
 * they are testable offline on synthetic SDs. A crafted SD must
 * produce an error, never an out-of-bounds read: every offset/length
 * is validated against the buffer before it is dereferenced. The
 * $SDS lookup and the $Secure allocation (ntfs_sd_mode(),
 * ntfs_sd_chmod_alloc()) do I/O under the volume's locks.
 */
#ifndef NTFS_SECURITY_H
#define NTFS_SECURITY_H

#include <linux/types.h>

/*
 * Map @sd (a self-relative security descriptor, @len bytes) to Unix
 * permission bits (0000-0777, no type bits) for a file (@is_dir false)
 * or directory (@is_dir true).
 *
 * Returns 0 and stores the mode in @mode_out, or a negative errno:
 *   -EINVAL   malformed SD (bad revision, not self-relative, an offset
 *             outside the buffer, a truncated ACE/SID, an ACL that runs
 *             past its stated size, ...). The caller falls back to
 *             today's behaviour (0777 & ~mask) and never fails the load.
 *   -ENODATA  the SD carries no DACL information this mapping can use
 *             (empty DACL: present, zero ACEs). Also a caller fallback;
 *             -ENODATA (not a mode of 0000) is deliberate, so a test can
 *             tell "empty DACL" from "malformed".
 *
 * A NULL DACL (SE_DACL_PRESENT clear, or dacl offset 0) means full
 * access in Windows and maps to 0777, returned as 0.
 */
int ntfs_sd_dacl_mode(const void *sd, size_t len, bool is_dir,
		      unsigned int *mode_out);

/*
 * ntfs_sd_rewrite_dacl - build a new SD whose DACL grants @mode
 * (docs/ACL-DESIGN.md §3.1, the §2.2 write path's first step).
 *
 * Pure function: no I/O, no globals. The owner/group SIDs and the SACL
 * are preserved verbatim; ACEs for principals outside the interactive
 * set (unknown/domain SIDs, SYSTEM, Administrators), audit/alarm/object
 * ACEs and inherit-only ACEs are kept byte-identical, in order; the
 * interactive ALLOW/DENY ACEs are dropped and replaced with fresh ACEs
 * for the new mode (specific rights only, so the result round-trips
 * exactly through ntfs_sd_dacl_mode()). The owner class is the union of
 * the owner SID and the interactive principals, so when other has bits
 * the owner lacks, those bits are denied to the owner SID; the group
 * class falls back to other when no group ACE was seen, so a zero group
 * with nonzero other is denied to the group SID. Mode 000 is a single
 * DENY to Everyone. A NULL or empty DACL builds a fresh one from the
 * SIDs (owner SID, else Creator Owner; group SID, else Creator Group).
 *
 * Returns 0 with a kvmalloc'd SD in *@out (@out_len bytes; the caller
 * frees it with kvfree()), or a negative errno: -EINVAL for a malformed
 * SD (same validation as the parser) or a mode above 0777, -ENOMEM.
 * Every error means "fail open": the caller leaves the SD untouched
 * and the chmod writes $LXMOD only.
 */
int ntfs_sd_rewrite_dacl(const void *sd, size_t len, bool is_dir,
			 unsigned int mode, u8 **out, size_t *out_len);

/*
 * ntfs_sd_chmod_alloc - allocate (or dedup) the rewritten SD for a
 * chmod in $Secure and point the file's $SI at it (docs/ACL-DESIGN.md
 * §3.2). Reads the file's current security_id from its $SI, looks the
 * SD up in $SDS, rewrites it to @mode with ntfs_sd_rewrite_dacl(),
 * allocates the result in $SDS (dedup by byte compare, new id = max +
 * 1, entries written to both copies, $SDH/$SII updated), then stores
 * the new id in the file's $SI security_id field.
 *
 * Returns 0 on success, or a negative errno. Every error means
 * fail-open: the chmod has already written $LXMOD, so the file's mode
 * is correct and the SD is simply left stale. In particular a file
 * with no $SI security_id (driver-created, v1.2 $SI) returns -ENODATA
 * and mints nothing — no fresh SD is invented for a file that never
 * had one. Unjournaled (the journal hook is commit D): a crash
 * mid-allocation can leave an orphaned $SDS entry or a partial index
 * pair, both harmless — the next chmod dedups the orphaned entry and
 * retries the indexes, and an $SI pointing at a missing entry fails
 * open in the read path.
 */
int ntfs_sd_chmod_alloc(struct ntfs_volume *vol, struct ntfs_inode *ni,
			unsigned int mode, bool is_dir);

/* $Secure index names (globals in security.c): "$SDS", "$SDH", "$SII"
 * as UTF-16LE, 4 code units each (the trailing NUL is not counted). */
extern __le16 sds_name[], sdh_name[], sii_name[];

/*
 * ntfs_sd_chmod_prepare - first half of ntfs_sd_chmod_alloc: read the
 * file's current security_id from its $SI, look its SD up in $SDS and
 * rewrite it to @mode with ntfs_sd_rewrite_dacl().
 *
 * Returns 0 with *@old_id_out and a kvmalloc'd SD in *@new_sd_out
 * (*@new_len_out bytes; the caller frees it with kvfree()), or a
 * negative errno (fail-open for the caller: -ENODATA when the file has
 * no $SI security_id, so no fresh SD is invented for it).
 */
int ntfs_sd_chmod_prepare(struct ntfs_volume *vol, struct ntfs_inode *ni,
			  unsigned int mode, bool is_dir, u32 *old_id_out,
			  u8 **new_sd_out, size_t *new_len_out);

/*
 * ntfs_sd_alloc_new - allocate (or dedup) @sd (@len bytes) in $Secure:
 * dedup by byte compare, else append a new entry (both copies) and
 * insert the $SII/$SDH entries. The new (or deduped) id is returned in
 * *@id_out. The caller holds vol->secure_alloc_lock across the whole
 * scan-alloc-write sequence.
 *
 * @flush_data flushes the written $SDS ranges to the device before
 * returning (the journaled path's durability point: the entry bytes
 * must be durable before the transaction commits, because no log
 * record carries non-resident data). The unjournaled path passes
 * false, keeping the sync=false convention. @sii_inserted_out and
 * @sdh_inserted_out (both may be NULL) report whether each index
 * entry was actually inserted (false when it was already present — a
 * torn earlier attempt — so the journal stages only inserted entries;
 * AddIndexEntryRoot inserts unconditionally and would duplicate one).
 * @hash_out (may be NULL) returns the ntfs_security_hash of the SD,
 * which the journal needs as the $SDH key.
 */
int ntfs_sd_alloc_new(struct ntfs_volume *vol, const u8 *sd, size_t len,
		      bool flush_data, u32 *id_out, bool *sii_inserted_out,
		      bool *sdh_inserted_out, u32 *hash_out);

/*
 * ntfs_si_security_id / ntfs_si_set_security_id - read/write the $SI
 * security_id (v3 offset 52) of @ni's record, under its mrec_lock.
 * The read fails -ENODATA when the $SI is absent, non-resident or
 * shorter than the v3 security_id field (a driver-created file's
 * v1.2 $SI). The write fails the same way and marks the record dirty
 * on success.
 */
int ntfs_si_security_id(struct ntfs_inode *ni, u32 *id_out);
int ntfs_si_set_security_id(struct ntfs_inode *ni, u32 id);

/*
 * ntfs_sd_mode - the SD for a security_id, mapped to Unix mode bits.
 *
 * Looks the descriptor up in $Secure:$SDS (linear scan; the stream is
 * small and the result is cached per volume), parses it with
 * ntfs_sd_dacl_mode(), and returns the perm bits (0000-0777, no type
 * bits) in @mode_out. @is_dir selects the directory mapping
 * (FILE_DELETE_CHILD grants write on directories only).
 *
 * Returns 0, or a negative errno, all of which mean "fall back to
 * today's behaviour" for the caller, never "fail the inode load":
 *   -ENODATA  no $Secure, no $SDS, or no entry for @security_id
 *             (including @security_id 0: no SD assigned).
 *   -EINVAL   the $SDS entry or the SD fails validation.
 *   -EIO / -ENOMEM  the $SDS read itself failed.
 * Only successful parses are cached, so a failure re-reads $SDS on
 * the next load of the same id; that keeps a corrupt $SDS visible
 * instead of cached as "no mode".
 */
struct ntfs_volume;
int ntfs_sd_mode(struct ntfs_volume *vol, u32 security_id, bool is_dir,
		 unsigned int *mode_out);

/* Cache observability for tests: lifetime hits/misses of ntfs_sd_mode(). */
void ntfs_sd_cache_stats(struct ntfs_volume *vol, unsigned long *hits,
			 unsigned long *misses);

#endif /* NTFS_SECURITY_H */
