// SPDX-License-Identifier: GPL-2.0
/*
 * G63-ATTR-PWRITE-LOCK-DESIGN.md - the direct attribute pwrite
 * resident-memcpy race.
 *
 * Sweep item G63, round 122. Filed in round 108 (G44 §5): G44 fixed
 * ntfs_inode_attr_pread() and resident_read()/resident_write() to take
 * the base record's lock for named $DATA streams, and deferred the
 * pwrite site to a separate round with its own caller audit. That
 * audit is this round's work.
 *
 * ## 1. What the race is
 *
 * ntfs_inode_attr_pwrite() (core/vfs/inode.c:4415) takes NO lock
 * across the resident memcpy. It takes ni->mrec_lock — the ATTRIBUTE
 * inode's own lock — only around ntfs_enlarge_attribute(), then calls
 * __ntfs_inode_resident_attr_pwrite() (inode.c:4214) unlocked. That
 * helper computes addr from ctx->attr (a pointer into the BASE MFT
 * record) and memcpys the caller's bytes into the record, then
 * mark_mft_record_dirty()s it. The record writers —
 * ntfs_attr_record_resize(), ntfs_make_room_for_attr(),
 * ntfs_resident_attr_record_add() — memmove the BASE record under
 * base_ni->mrec_lock (e.g. ntfs_delete(), namei.c:1108, need_lock=true
 * takes ni->mrec_lock across ntfs_attr_record_rm()). For a named
 * $DATA stream ni is an attribute inode created by ntfs_attr_iget();
 * each such inode has its OWN mrec_lock, which the record writers
 * never take. So a direct pwrite races the same memmove D16 closed
 * on the folio path and G44 closed for pread/resident_read/
 * resident_write: the lookup decodes value_length / value_offset out
 * of ctx->attr and the memcpy writes the value while a concurrent
 * link/unlink relocates the attribute underneath — writing at a stale
 * offset, i.e. corrupting the record. The lookup at the top of
 * pwrite is also unlocked, so ctx->attr itself can be torn by a
 * concurrent memmove. For a regular file ni IS the base inode, so
 * the lock would be right there; the bug is specific to attribute
 * inodes (NInoAttr), and worst for named $DATA streams.
 *
 * The non-resident path is NOT affected: __ntfs_inode_non_resident_attr_pwrite()
 * never dereferences ctx->attr (verified by grep over the function)
 * and writes through the page cache, serialized by folio locks
 * (D16). Only the resident memcpy (and the lookup/enlarge that feed
 * it) need the lock.
 *
 * ## 2. Caller audit (why the fix is shaped the way it is)
 *
 * Every in-tree caller of ntfs_inode_attr_pwrite():
 *
 * a. AT_DATA (named $DATA streams) — the only callers are the $SDS
 *    writers in core/ntfs/security.c: ntfs_sds_write_entry() (1260,
 *    1266) and ntfs_sds_stuff_block() (1335), both reached only from
 *    ntfs_sd_alloc_new() (1500). Both ntfs_sd_alloc_new() call sites
 *    hold secure_alloc_lock and NO mrec_lock: ntfs_sd_chmod_alloc()
 *    (security.c:1670) and ntfs_journal_setattr_sd_alloc()
 *    (journal.c:11112). The journal path's comment states the lock
 *    order explicitly: secure_alloc_lock -> mrec_lock, "nothing takes
 *    them in the reverse order". A blocking base-lock take inside
 *    pwrite therefore cannot deadlock at the $SDS sites. Note $SDS
 *    is non-resident in practice almost immediately (the first
 *    stuff_block grows it past the record), so the resident $SDS
 *    memcpy is a narrow window — but the API is generic and the
 *    race is directly drivable (see §4), so the fix belongs in the
 *    API, not in the $SDS callers.
 * b. ntfs_attr_add() init pwrite (core/ntfs/attrib.c:2882): resident
 *    attributes return earlier via ntfs_resident_attr_record_add(),
 *    so this pwrite runs ONLY for non-resident adds. Under the
 *    restructure it takes the folio path and never takes the base
 *    lock — the deadlock G44 §5 feared (init pwrite retaking
 *    ni->mrec_lock under __ntfs_create's ni->mrec_lock +
 *    dir_ni->mrec_lock) does not occur. The concern dissolves once
 *    the lock take is scoped to the resident branch.
 * c. Metadata attributes (non-AT_DATA) — keep the attribute inode's
 *    own lock (current behaviour), so no deadlock shape changes:
 *    $EA (ea.c:34, ntfs_write_ea; callers hold the file's base lock
 *    across ntfs_set_ea — G44 §2b.1), $ATTRIBUTE_LIST
 *    (attrlist.c:266, 447), $REPARSE_POINT (reparse.c:744),
 *    $INDEX_ALLOCATION $BITMAP (index.c:1114; called from
 *    ntfs_ir_reparent / ntfs_ib_split under the dir lock, i.e. the
 *    base lock is already held by the caller, which is what
 *    serializes that memcpy today), $INDEX_ALLOCATION blocks
 *    (index.c:147, ntfs_ib_write; journal.c:1234,
 *    stamp_index_block_lsn — $IA is always non-resident: a 4 KiB
 *    block cannot fit in a 1 KiB record, so these take the folio
 *    path and never take the lock). Retargeting the metadata sites
 *    to the base lock needs the _locked variants — G64 family, not
 *    folded in here.
 * d. enlarge under the base lock is safe: ntfs_attr_truncate() and
 *    the resize/expand/shrink helpers it calls take no mutex
 *    themselves (verified by grep); the locked_ni parameter of the
 *    truncate_i_locked() family is about the runlist lock, not
 *    mrec_lock. Holding the base lock across enlarge is in fact
 *    necessary — truncate memmoves the base record, and it must be
 *    serialized against concurrent memmoves.
 * e. The VFS write path does NOT use this function (ntfs_write ->
 *    do_write -> resident_write, fixed in G44), and ntfs_setxattr
 *    begins a journal transaction that would serialize the
 *    unlinker — so, as in G44, the test drives the race through the
 *    direct API (see §4).
 *
 * ## 3. Design decision
 *
 * ntfs_inode_attr_pwrite (inode.c): restructure, mirroring the G44
 * pread restructure (not a blanket retarget):
 *   - Lock-free residency peek (NInoNonResident(ni)); non-resident
 *     -> folio path, NO mrec_lock (same as today: lookup + enlarge
 *     under the attr lock, then __ntfs_inode_non_resident_attr_pwrite).
 *   - Resident + ni->type == AT_DATA -> BLOCKING base_ni->mrec_lock
 *     (base_ntfs_ino). Justified by §2a/§2b: no path holds the base
 *     lock across an AT_DATA pwrite.
 *   - Resident + non-AT_DATA (metadata) -> keep the attribute
 *     inode's own lock (current behaviour). G64 family.
 *   - Lookup + enlarge move UNDER the taken lock in the resident
 *     branch (the old code looked up unlocked, so ctx->attr could
 *     be torn by a concurrent memmove before the memcpy).
 *   - Conversion checks, as in pread: after the lookup, if
 *     ctx->attr->non_resident, unlock and goto the folio path; after
 *     enlarge, if NInoNonResident(ni) (enlarge grew the attribute
 *     out of the record), unlock and goto the folio path. The folio
 *     path's symmetric check routes a (hypothetical) conversion to
 *     resident back to the resident branch.
 *   - Hook site "attr_pwrite_resident" after lookup + enlarge,
 *     before __ntfs_inode_resident_attr_pwrite(), for the race test.
 *
 * Residual: a non-AT_DATA resident pwrite still uses the attr lock,
 * so a concurrent unlink memmove can still race those writes when
 * the caller does not itself hold the base lock (EA/index callers
 * mostly do; load/reparse paths do not). Same residual as pread,
 * G64 family.
 *
 * ## 4. The race, proven (test)
 *
 * test_direct_ads_pwrite_race in core/tests/test_links.c (one case,
 * deterministic — same rendezvous machinery as D16's
 * test_resident_iomap_race and G44's test_direct_ads_race, reusing
 * ntfs_test_lock_hook and the ads_* helpers). Fixture:
 * copy_fixture("ads-race") (basic-4k.img, as G44). File "v", named
 * stream "user.stream" (384 bytes), pattern A byte[i] = (u8)i,
 * pattern B byte[i] = (u8)(255 - i). 384 bytes on purpose, sized to
 * the record (G44 §4: after create the base record is 480/1024;
 * after the 384-byte write it is 864/1024, leaving 160 free — enough
 * for the second $FILE_NAME (96 bytes), so the link keeps both names
 * in the base record before $DATA).
 *
 * The writer thread replaces the stream with pattern B through
 * ntfs_inode_attr_pwrite() DIRECTLY on the ADS inode opened via
 * ntfs_attr_iget (inode.h already declares both for this file), and
 * pauses at the "attr_pwrite_resident" hook — after lookup + enlarge,
 * before the memcpy — while the unlink thread unlinks the second hard
 * link "v3". Neither ntfs_write (fixed in G44, takes the base lock)
 * nor ntfs_setxattr (begins a journal transaction that serializes
 * the unlinker) can drive this race; only the direct API can. Checks:
 * hook fired, unlinker started, writer rc 0, unlink rc 0, unlink
 * blocked, read-back exactly pattern B (a torn write reads back a
 * mix of A and B).
 *
 * Negative controls:
 *   - Control 1 (hook-only): inode.c restored to the live-head blob
 *     via gh_api.py, then ONLY the hook call re-added (no lock
 *     change). Expect test_links failures exactly in
 *     test_direct_ads_pwrite_race: "unlink completed before the copy
 *     — writer not serialized" + torn write bytes.
 *   - Control 2 (full revert of inode.c to the live-head blob, test
 *     kept): expect "hook never fired" failures (the revert removes
 *     the hook too) — weak control, proves the test needs the hook.
 * With the fix: test_links 0 failures.
 *
 * ## 5. Follow-ups (filed, not folded in)
 *
 * G64 (proposed, round 108): non-AT_DATA pread/pwrite wrong-lock
 * race — needs ntfs_inode_attr_pread_locked() /
 * ntfs_inode_attr_pwrite_locked() + ntfs_attr_readall_locked() and a
 * `locked` flag threaded through ntfs_get_ea / ntfs_set_ea and the
 * $BITMAP readall in ntfs_ibm_get_free (G44 §2b.9). This round keeps
 * the attr lock for metadata pwrite, same residual as pread.
 *
 * ## 6. Triage row
 *
 * Sweep item G63 (filed round 108, G44 §5) -> fixed (this round).
 * Diff: core/vfs/inode.c (pwrite restructure + hook),
 * docs/G63-ATTR-PWRITE-LOCK-DESIGN.md (this file),
 * core/tests/test_links.c (test_direct_ads_pwrite_race).
 */
