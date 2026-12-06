// SPDX-License-Identifier: GPL-2.0
/*
 * G44-DIRECT-ADS-LOCK-DESIGN.md - the direct ADS read/write wrong-lock
 * race.
 *
 * Sweep item G44, round 108. Filed in round 78 (D16 §3f): D16 fixed
 * ntfs_read_folio_resident() to take base_ni->mrec_lock, and deferred
 * the direct-path sites to a separate round with their own caller
 * audit. That audit is this round's work.
 *
 * ## 1. What the race is
 *
 * resident_read() (core/vfs/api.c:1066) and resident_write()
 * (core/vfs/api.c:1620) lock ni->mrec_lock but look up the attribute
 * in base_of(ni) (helper at api.c:1061). ntfs_inode_attr_pread()
 * (core/vfs/inode.c:3919) locks ni->mrec_lock but looks up in
 * ni->ext.base_ntfs_ino. For a named $DATA stream ni is an attribute
 * inode created by ntfs_attr_iget(); each such inode has its OWN
 * mrec_lock (mutex_init in __ntfs_init_inode, inode.c:446; attribute
 * inodes even have their own lockdep class), which the record writers
 * never take. The writers — ntfs_attr_record_resize(),
 * ntfs_make_room_for_attr(), ntfs_resident_attr_record_add() — memmove
 * the BASE record under base_ni->mrec_lock (e.g. ntfs_delete(),
 * namei.c:1108, need_lock=true takes ni->mrec_lock across
 * ntfs_attr_record_rm()). So a direct ADS read/write races the same
 * memmove D16 closed on the folio path: the lookup decodes
 * value_length / value_offset out of ctx->attr (a pointer into the
 * base record), and the memcpy reads or writes the value, while a
 * concurrent link/unlink relocates the attribute underneath. For a
 * regular file ni IS the base inode, so the lock is right there; the
 * bug is specific to named $DATA streams (NInoAttr).
 *
 * pread is the worst of the three named sites: it carries
 * WARN_ON(!NInoAttr(ni)) — it is ONLY for attribute inodes, so its
 * lock is ALWAYS the wrong one. It takes the lock at the top, before
 * the residency check; the non-resident branch releases it before the
 * folio loop.
 *
 * A fourth site, NOT in the brief, was found in the audit:
 * ntfs_inode_attr_pwrite() (core/vfs/inode.c:4250) takes NO lock at
 * all across the resident memcpy — it takes ni->mrec_lock only around
 * ntfs_enlarge_attribute, then calls __ntfs_inode_resident_attr_pwrite()
 * (inode.c:4049) unlocked. Worse than pread. Filed as follow-up G63
 * (see §5), not folded in: its fix needs its own caller audit, and
 * the evidence shows a retargeted pwrite would deadlock in
 * __ntfs_create (namei.c:466-467 holds ni->mrec_lock + dir_ni->mrec_lock
 * across ntfs_attr_add at namei.c:562/615/662, and ntfs_attr_add's init
 * pwrite at attrib.c:2882 would retake ni->mrec_lock).
 *
 * ## 2. Caller audit (why the fix is shaped the way it is)
 *
 * a. resident_read / resident_write — a blocking base-lock retarget
 *    is SAFE. Their only callers are ntfs_read() (api.c:1213,
 *    inode_lock_shared only), ntfs_write() (api.c:2051, inode_lock
 *    exclusive only), xattr get (api.c:2200, inode_lock_shared(avi)
 *    then do_read) and xattr set (api.c:2399/2433, inode_lock(avi)
 *    then do_write; the mrec_locks around ntfs_attr_truncate /
 *    ntfs_attr_add are taken and released BEFORE do_write). No
 *    mrec_lock is held at the call. do_write treats resident_write
 *    -EAGAIN as "retry via cached path" (api.c:1770s); do_read treats
 *    resident_read -EAGAIN the same way. So the fix mirrors D16:
 *    blocking mutex_lock(&base_of(ni)->mrec_lock).
 *
 * b. pread — a blanket BLOCKING base-lock retarget is UNSAFE. Three
 *    confirmed deadlock shapes, plus two dissolved concerns:
 *    1. EA deterministic deadlock: ntfs_listxattr() (core/ntfs/ea.c:715)
 *       takes NTFS_I(inode)->mrec_lock (the file's base lock) and calls
 *       ntfs_attr_readall(ni, AT_EA_INFORMATION/AT_EA, ...) while
 *       holding it. ntfs_attr_readall() (core/ntfs/attrib.c:5600+) ->
 *       ntfs_inode_attr_pread() on the attr inode whose base IS that
 *       file. A blocking base-lock take in pread is a recursive
 *       deadlock, every time. Same shape in ntfs_getxattr (ea.c:841:
 *       mutex_lock(&ni->mrec_lock) around ntfs_get_ea()), and
 *       ntfs_ea_remove_lxmod_vfs (ea.c:524) holds vi->mrec_lock around
 *       ntfs_set_ea (pwrite side). A torn ($EA_INFORMATION, $EA) pair
 *       is caught by the existing guards (ntfs_get_ea: ea_info_qlen >
 *       all_ea_size -> -EIO; listxattr's walk is bounded by
 *       ea_info_qsize with guard ea_info_qsize > ea_buf_size -> out).
 *    2. Dir-lock / $IA deadlock: readdir (core/ntfs/dir.c:849) holds
 *       ndir->mrec_lock across ntfs_index_ctx_get + ntfs_index_lookup
 *       (dir.c:871, unlock at 1096); ntfs_index_lookup() (index.c:857)
 *       descends via ntfs_ib_read() (index.c:2032) -> pread on ia_ni,
 *       whose base is the directory. A blocking base-lock take at the
 *       TOP of pread deadlocks. $IA is always non-resident, so the
 *       resident branch is never taken for $IA — but the current
 *       top-of-function lock take must not become a base-lock take.
 *    3. Readdir -> reparse ABBA: ntfs_reparse_tag_dt_types()
 *       (core/ntfs/reparse.c:382) does ntfs_attr_readall(NTFS_I(vi),
 *       AT_REPARSE_POINT, ...) on a child file; called from
 *       ntfs_filldir (dir.c:712, readdir/lookup path, under the
 *       parent dir lock). Taking the CHILD file's base lock there
 *       while holding the parent dir lock reverses D15's order
 *       (rename takes file lock NORMAL before dir lock PARENT,
 *       namei.c:1985-1997; D15 design doc docs/D15-MREC-LOCK-ABBA-
 *       DESIGN.md §2/§6: established order is child -> parent).
 *       A blocking pread retarget would violate that. A non-blocking
 *       (trylock) take creates a parent->child edge that never waits,
 *       so no cycle.
 *    4. Object-id: ntfs_delete_object_id_index()
 *       (core/ntfs/object_id.c:146) takes xoni->mrec_lock ($ObjId
 *       index dir) then calls remove_object_id_index(NTFS_I(attr_vi),
 *       xo) -> pread on the file's $OBJECT_ID. With trylock the ABBA
 *       is neutralized (no blocking wait) and there is no self-hold
 *       (this thread holds only the $ObjId dir lock), so trylock on
 *       the file's base lock succeeds.
 *    5. Repack — concern DISSOLVED: ntfs_attrlist_repack()
 *       (core/ntfs/attrlist.c:217) preads the $ATTRIBUTE_LIST. Its only
 *       production callers are in ntfs_attrlist_update_locked()
 *       (attrlist.c:357, 430), both guarded by NInoNonResident(attr_ni)
 *       and base_ni->mft_no == FILE_MFT — the list is non-resident at
 *       repack time, so the restructured pread takes the folio loop
 *       with no lock. (Third caller attrlist.c:159 is a test hook.)
 *       A repack -EAGAIN would otherwise propagate as a hard error
 *       (update_locked returns retry_err as-is except -ENOSPC -> 0 on
 *       the mid_alloc path).
 *    6. $SDS ($Secure $DATA) preads (core/ntfs/security.c:842/870/
 *       1191/1211/1290/1300, via sds_scan): base is $Secure; callers
 *       hold secure_alloc_lock (journal.c:10344 path) or no mrec_lock
 *       (security.c:1680 path). No caller holds $Secure's mrec_lock
 *       across an sds pread. $Secure's mrec_lock IS taken at
 *       security.c:1459, but that function does ntfs_index_lookup on
 *       the $SDH/$SII index root ($IA, non-resident -> folio loop, no
 *       lock), not an sds pread. Safe.
 *    7. Load path: load_attribute_list (core/ntfs/attrib.c:897, pread
 *       on $ATTRIBUTE_LIST) and reparse direct preads
 *       (ntfs_make_symlink reparse.c:208, ntfs_make_interix_symlink
 *       reparse.c:520, ntfs_interix_dt_types reparse.c:614) run during
 *       inode load (ntfs_read_locked_inode, inode.c:648): that function
 *       takes NO mrec_lock at all (verified by grep over lines
 *       648-1000), and ntfs_read_locked_attr_inode (inode.c:1329-1420)
 *       also takes none — so iget does not take the base lock. Load
 *       path safe for a blocking base lock.
 *    8. journal.c snapshot preads (journal.c:1721/2244/2296/2364, in
 *       ntfs_journal_snapshot_index_split and old_block_shrank): $IA,
 *       non-resident -> safe under the restructure. journal.c:1215 is
 *       a pwrite (stamp_index_block_lsn), out of scope.
 *    9. EA _locked-variant scope (investigated, REJECTED as too
 *       invasive for this round): a trylock-based pread would
 *       deterministically fail (-EAGAIN) at the EA self-hold sites,
 *       so they would need ntfs_inode_attr_pread_locked() +
 *       ntfs_attr_readall_locked() plus threading a `locked` flag
 *       through ntfs_get_ea (locked callers: getxattr ea.c:842, ACL
 *       get ea.c:1393; unlocked: WSL load via ntfs_ea_get_wsl_inode)
 *       and ntfs_set_ea (locked callers: remove_lxmod ea.c:525,
 *       handler $EA set ea.c:1267, ACL set ea.c:1463/1475, WSL set
 *       ea.c:597-631 — WSL set is ALWAYS called with the file lock
 *       held: file.c:371-372 setattr, namei.c:466-467->745 create
 *       (unlocks at 945/946), ACL set ea.c:1473) and the $BITMAP
 *       readall in ntfs_ibm_get_free (index.c:1144, called from
 *       ntfs_ir_reparent index.c:1340 and ntfs_ib_split index.c:1713,
 *       under the dir lock, bitmap can be resident). That
 *       proliferation was rejected; instead the pread retarget is
 *       type-scoped (see §3).
 *
 * ## 3. Design decision
 *
 * resident_read / resident_write (api.c): retarget to
 * base_of(ni)->mrec_lock, BLOCKING (D16 mirror). Safe per §2a.
 *
 * ntfs_inode_attr_pread (inode.c): restructure, not a blanket
 * retarget:
 *   - Lock-free residency peek (NInoNonResident(ni)); non-resident
 *     -> folio loop, NO mrec_lock (fixes the $IA/dir-lock deadlock
 *     by construction; the folio loop already ran without the lock
 *     in the old code).
 *   - Resident + ni->type == AT_DATA (named $DATA streams, incl.
 *     $SDS) -> BLOCKING base_ni->mrec_lock (base_ntfs_ino).
 *     Justified by enumeration: no path holds the base lock across
 *     a $DATA pread (§2b items 6-8).
 *   - Resident + non-AT_DATA (metadata: $EA, $EA_INFORMATION,
 *     $BITMAP, $ATTRIBUTE_LIST, $REPARSE_POINT, $OBJECT_ID) -> keep
 *     the attribute inode's own lock (current behaviour). Their
 *     retarget needs the _locked variants (§2b item 9) — filed as
 *     follow-up G64 (see §5).
 *   - Re-clamp i_size under the lock in the resident branch (a
 *     concurrent truncate may have shrunk it since the lock-free
 *     peek); pos > isize -> -EINVAL under the lock, as before.
 *   - NEW conversion check in the resident branch: after the lookup,
 *     if ctx->attr->non_resident, unlock and goto folio_loop (the
 *     old code did not check this and would have memcpy'd from a
 *     non-resident header). Label folio_loop: placed before
 *     index = pos >> PAGE_SHIFT;.
 *   - The pread isize clamp for the non-resident path stays lock-free
 *     (same tolerance as the old code, which released the lock before
 *     the folio loop).
 *
 * pwrite: NOT fixed here; filed as follow-up G63 (§5).
 *
 * Residual: a non-AT_DATA pread still uses the attr lock, so a
 * concurrent unlink memmove can still race those reads when the caller
 * does not itself hold the base lock (EA/index callers mostly do;
 * load/reparse paths do not). Documented as a residual, follow-up G64.
 *
 * ## 4. The race, proven (test)
 *
 * test_direct_ads_race in core/tests/test_links.c (one case,
 * deterministic — same rendezvous machinery as D16's
 * test_resident_iomap_race, reusing ntfs_test_lock_hook). Fixture:
 * copy_fixture("ads-race") (basic-4k.img, as D16 does with "resid").
 * File "v", named stream "user.stream" (384 bytes), pattern A
 * byte[i] = (u8)i, pattern B byte[i] = (u8)(255 - i). 384 bytes on
 * purpose, sized to the record (D16 §4: after create the base record
 * is 480/1024; after the 384-byte write it is 864/1024, leaving 160
 * free — enough for the second $FILE_NAME (96 bytes), so the link
 * keeps both names in the base record before $DATA; at 512 bytes the
 * link cannot fit and the unlink memmoves an extent record instead).
 *
 * Read phase: reader thread reads the stream (ntfs_getxattr, which
 * stores xattrs as named $DATA via ntfs_attr_iget + do_read ->
 * resident_read) while the unlink thread unlinks the second hard link
 * "v2". Hook sites "resident_read_direct" / "resident_write_direct"
 * in resident_read/resident_write fire after the lookup/attr_len
 * computation, before the memcpy (mirrors the D16 "resident_read"
 * hook in aops.c:258-259). Checks: hook fired, unlinker started,
 * reader rc 0, unlink rc 0, unlink blocked, exact bytes (a torn read
 * shows out[0] = 96, want 0 — the unlink memmoves the $DATA value
 * down by the 96-byte $FILE_NAME).
 *
 * Write phase: re-link as "v3", writer thread replaces the stream
 * with pattern B while the unlinker unlinks "v3"; same checks plus
 * read-back must equal pattern B exactly (a torn write reads back a
 * mix of A[0..95] + B[0..287]). The writer uses ntfs_write on the ADS
 * inode opened via ntfs_attr_iget (layout.h/inode.h already declare
 * both for this file), NOT ntfs_setxattr: setxattr begins an xattr
 * journal transaction (api.c:2373) that serializes the unlinker behind
 * the writer, so the race never fires. ntfs_write begins no journal
 * transaction for a non-compressed resident write (the cwrite begin in
 * do_write, api.c:1713, is compressed-only), so the unlinker is free
 * to run mid-write and the race is exposed. (First version of the
 * write phase used setxattr and passed on both trees for exactly this
 * reason; the hook-only control below is what caught it.)
 *
 * Lesson learned during test development: the test file's ea_set /
 * ea_get helpers drive ntfs_xattr_handlers[0], the $EA handler (ea.c:800
 * ntfs_getxattr, ea.c:1127 ntfs_setxattr, $EA attribute via
 * ntfs_attr_readall -> pread) — NOT a named $DATA stream. The first run
 * failed with "hook never fired" in both phases for that reason. The
 * fix: use the PUBLIC API ntfs_setxattr / ntfs_getxattr (ntfscore.h;
 * api.c:2194/2350), which store xattrs as named $DATA (AT_DATA) via
 * ntfs_attr_iget + do_read/do_write -> resident_read/resident_write.
 * (Test comment at test_links.c:91 explains the two paths.)
 * ntfs_getxattr returns 0 on success with *len_out = bytes;
 * ntfs_setxattr(..., flags=0) creates-or-replaces.
 *
 * Negative controls:
 *   - Control 1 (full revert of api.c + inode.c to the live-head
 *     blobs via gh_api.py, test kept): test_links 1276 checks, 4
 *     failures — but all 4 were "hook never fired" + "not
 *     serialized", because the revert removed the hooks too. WEAK
 *     control: it proves the test needs the hook, not that it
 *     detects the race.
 *   - Control 2 (hook-only, the proper control): api.c restored to
 *     live head, then ONLY the two hook calls re-added (lock stays
 *     ni->mrec_lock); inode.c left at live head (pread does not
 *     affect this test). test_links 1276 checks, 4 failures, all in
 *     test_direct_ads_race: read phase "unlink completed before the
 *     copy — reader not serialized" + "torn read — out[1] = 0, want
 *     1"; write phase "unlink completed before the copy — writer not
 *     serialized" + "torn write — out[0] = 0, want 255". (The torn
 *     bytes are not the clean 96-byte shift the D16 test shows: the
 *     memcpy source is recomputed from ctx->attr after the hook
 *     returns, so after the memmove it reads value_offset out of the
 *     shifted record — garbage, but deterministically wrong bytes.
 *     The race is real either way.) With the fix: test_links 1276
 *     checks, 0 failures.
 *
 * ## 5. Follow-ups (filed, not folded in)
 *
 * G63 (proposed): ntfs_inode_attr_pwrite() takes NO lock across the
 * resident memcpy (inode.c:4250; lock only around
 * ntfs_enlarge_attribute, then __ntfs_inode_resident_attr_pwrite()
 * unlocked). Worse than pread. Its fix needs its own caller audit:
 * the evidence shows a retargeted pwrite would deadlock in
 * __ntfs_create (namei.c:466-467 holds ni->mrec_lock +
 * dir_ni->mrec_lock across ntfs_attr_add at namei.c:562/615/662;
 * ntfs_attr_add's init pwrite at attrib.c:2882 would retake
 * ni->mrec_lock).
 *
 * G64 (proposed): non-AT_DATA pread still uses the attribute inode's
 * own lock, so a concurrent unlink memmove can still race metadata
 * reads (EA, $EA_INFORMATION, $BITMAP, $ATTRIBUTE_LIST,
 * $REPARSE_POINT, $OBJECT_ID) when the caller does not itself hold
 * the base lock. Retargeting them needs ntfs_inode_attr_pread_locked()
 * + ntfs_attr_readall_locked() and threading a `locked` flag through
 * ntfs_get_ea / ntfs_set_ea and the $BITMAP readall in
 * ntfs_ibm_get_free (§2b item 9) — too invasive for this round.
 *
 * ## 6. Triage row
 *
 * Sweep item G44 (filed round 78, D16 §3f) -> fixed (this round).
 * Diff: core/vfs/api.c +29 (resident_read/resident_write base-lock
 * retarget + hooks), core/vfs/inode.c +64 (pread restructure),
 * core/tests/test_links.c +325 (test_direct_ads_race). 404
 * insertions / 14 deletions.
 */
