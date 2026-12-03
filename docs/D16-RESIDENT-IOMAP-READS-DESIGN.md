// SPDX-License-Identifier: GPL-2.0
/*
 * D16-RESIDENT-IOMAP-READS-DESIGN.md - port of upstream d9e00c457d4a
 * ("ntfs: serialize resident iomap reads with mrec_lock", Hyeontae Lee,
 * 2026-07-25, Fixes: b041ca562526).
 *
 * Sweep item D16, round 78, last round of section D (remaining drift
 * ports). The upstream commit is in docs/UPSTREAM-TRIAGE-7.3.md as the
 * last needs-work row, with the design question "how long to hold the
 * lock in the folio-based read (write side uses trylock)".
 *
 * ## 1. What upstream changes
 *
 * fs/ntfs/iomap.c (+26/-6). ntfs_read_iomap_begin_resident() walked the
 * MFT record through ntfs_attr_lookup() -> ntfs_attr_find() without
 * taking ni->mrec_lock, while ntfs_attr_record_resize(),
 * ntfs_make_room_for_attr() and ntfs_resident_attr_record_add() memmove()
 * the same base_ni->mrec buffer under that lock. map_mft_record() only
 * takes a reference and does not serialize, so the reader can observe
 * torn attribute length and offset fields while a writer is relocating
 * the records. KCSAN reported the race between the mmap read fault path
 * and both link() and unlink() (write to mrec + 0x18, bytes_in_use,
 * 0x250 -> 0x1f0 — 96 bytes of one $FILE_NAME attribute being removed).
 *
 * The fix keeps base_ni->mrec_lock from the resident read iomap lookup
 * through iomap_end(): it protects both the attribute walk and the
 * subsequent copy from iomap->inline_data, which points into the MFT
 * record. The non-resident path is left alone: ntfs_lookup() already
 * holds the directory inode's mrec_lock when it reads an index folio
 * through read_mapping_folio(), and taking the lock in the shared
 * wrapper deadlocks there with recursive locking. The seek path uses
 * the same lookup helper but does not dereference iomap->inline_data,
 * so it releases the lock before returning (keep_mrec_lock=false),
 * whereas the regular read path records base_ni in iomap->private and
 * releases the lock from its iomap_end() callback.
 * (DEFINE_IOMAP_ITER_NEXT becomes DEFINE_IOMAP_ITER_NEXT_END.)
 *
 * Tested upstream with a reproducer that faults in a 16-byte resident
 * file while another thread runs link()/unlink() on it. Before: 40
 * KCSAN reports in about one second. After: no reports in 180 seconds
 * over 206,090 read iterations and 423,540 link/unlink cycles.
 *
 * ## 2. The port's current shape (pre-port)
 *
 * The port has no iomap; the equivalent of
 * ntfs_read_iomap_begin_resident() is ntfs_read_folio_resident()
 * (core/vfs/aops.c:184), the page-cache fill for a resident attribute:
 * it opens a search context on base_ni, runs ntfs_attr_lookup(), reads
 * value_length / value_offset out of ctx->attr (a pointer into
 * base_ni->mrec), and memcpys the value into the folio — holding NO
 * lock at any point. The writers are the same memmove sites upstream
 * names (ntfs_attr_record_resize, ntfs_make_room_for_attr,
 * ntfs_resident_attr_record_add, all operating on the raw mrec buffer
 * without taking the lock themselves); their callers hold
 * base_ni->mrec_lock — e.g. ntfs_delete() (core/vfs/namei.c:1108,
 * need_lock=true takes ni->mrec_lock across ntfs_attr_record_rm())
 * and __ntfs_link(). So the port has the exact upstream race in the
 * folio fill path.
 *
 * The write side is already serialized: ntfs_write_folio_resident()
 * (aops.c:392) takes base_ni->mrec_lock around its lookup + copy,
 * with mutex_trylock (see §3b for why the read side does not trylock).
 * The VFS direct paths are also locked: resident_read() /
 * resident_write() (core/vfs/api.c) take ni->mrec_lock around their
 * lookup + memcpy, and ntfs_inode_attr_pread() (core/vfs/inode.c:3803)
 * does the same. Those lock the ATTRIBUTE inode's own lock — see §3d.
 *
 * ## 3. Porting decisions
 *
 * a. Take base_ni->mrec_lock, not ni->mrec_lock. The mrec buffer
 *    belongs to the base inode, and the writers take the base inode's
 *    lock. Each ntfs_inode — including attribute inodes created by
 *    ntfs_attr_iget() — has its OWN mrec_lock (mutex_init in
 *    __ntfs_init_inode, core/vfs/inode.c:446; attribute inodes even
 *    have their own lockdep class, attr_inode_mrec_lock_class), which
 *    the writers never take. ntfs_read_folio_resident() already
 *    resolves base_ni (NInoAttr -> ni->ext.base_ntfs_ino); the fix
 *    locks that inode's lock, exactly like the write side already
 *    does. The lock is taken before ntfs_attr_get_search_ctx() and
 *    held through the memcpy; every exit path (including -ENOENT ->
 *    -EIO and the -EAGAIN conversion race) unlocks it.
 *
 * b. Blocking mutex_lock, not trylock. The triage question ("how long
 *    to hold the lock in the folio-based read (write side uses
 *    trylock)") is answered by the call graph, not by symmetry with
 *    the write side. The write side must trylock because writeback CAN
 *    run with mrec_lock held: __ntfs_inode_resident_attr_pwrite()
 *    holds the lock (its caller) and then locks folio 0 via
 *    __filemap_get_folio(), so a blocking write-side lock would ABBA
 *    against a path that holds mrec_lock and then locks a folio
 *    (aops.c header comment). The read side has no such caller: no
 *    path holds base_ni->mrec_lock across a resident folio fill.
 *    Enumerated, every read_mapping_folio() caller that could reach
 *    ntfs_read_folio_resident():
 *      - cached_read/cached_write (api.c): called from do_read/do_write
 *        under i_rwsem only; the resident branch never reaches them
 *        (resident_read/resident_write take the direct path).
 *      - ntfs_attr_set (attrib.c:2192): sole caller is mft.c:1800
 *        ($MFT:$BITMAP zeroing, non-resident, no lock held).
 *      - ntfs_inode_attr_pread folio loop (inode.c:3858): runs only
 *        after the lock is released, non-resident only.
 *      - __ntfs_inode_non_resident_attr_pwrite (inode.c:4025): reads
 *        non-resident folios only; ntfs_read_folio_non_resident takes
 *        no mrec_lock.
 *      - ntfs_compress_write (compress.c:1850): the mrec_lock at
 *        1796/1944 covers only ntfs_attr_expand(); the folio reads
 *        are outside it, on non-resident folios.
 *      - dir.c lookup/readdir (dir.c:332, 788, 1079): $INDEX_ALLOCATION
 *        and $MFT folios, all non-resident; the lookup releases the
 *        mft record before read_mapping_folio() (dir.c:312 comment).
 *      - ntfs_get_locked_folio callers (bitmap.c:52, super.c:2231/2345):
 *        $Bitmap / $MFT / $LogFile mappings, non-resident.
 *      - super_glue.c:294 (hiberfil.sys header check): no lock held,
 *        non-resident.
 *      - ntfs_dir_fsync (dir.c:1213): holds ni->mrec_lock but only
 *        calls write_inode_now() (mrec writes, no folio reads).
 *      - EA commit paths (ea.c:1220-1340): mrec_lock covers direct
 *        attr lookups only; no folio reads inside.
 *      - mft record allocation (mft.c:2470): holds $MFT's lock; the
 *        folios it touches ($MFT:$DATA, $MFT:$BITMAP) are non-resident.
 *      - The port has NO mmap fault path (file.c:265), so the
 *        upstream fault-under-lock shape does not exist here at all.
 *    A trylock would also be a behaviour regression: read_mapping_folio()
 *    drops the folio and returns the error on a read_folio failure, and
 *    cached_read() has no retry — transient contention would surface as
 *    a spurious -EAGAIN read failure. The blocking lock makes the folio
 *    fill wait, exactly as upstream does.
 *    Lock order: folio lock -> mrec_lock in the read path. The reverse
 *    order (mrec_lock -> resident folio fill) never occurs — the one
 *    mrec-under-lock folio touch, __ntfs_inode_resident_attr_pwrite(),
 *    uses __filemap_get_folio(), which never calls read_folio. So the
 *    read-side blocking lock cannot deadlock with any existing path.
 *    If a future path ever holds mrec_lock across a resident folio
 *    fill, it will deadlock loudly (pthread mutex, non-recursive) —
 *    the same failure mode round 77 proved for the rename ABBA — and
 *    the fix then is trylock + redirty, not silent tearing.
 *
 * c. No iomap_end / iomap->private machinery. Upstream needs the
 *    end callback because the iomap (with inline_data pointing into
 *    the mrec) outlives the begin call. In the port the whole read —
 *    lookup, length/offset decode, memcpy — is one synchronous
 *    function; the lock's lifetime is the function body. Nothing is
 *    recorded and nothing is deferred.
 *
 * d. No seek-path counterpart. Upstream's keep_mrec_lock=false branch
 *    exists because its seek path shares __ntfs_read_iomap_begin.
 *    The port's llseek is generic_file_llseek (dir.c:1282; file ops
 *    use the generic seek), which works from i_size only and never
 *    walks an attribute. There is no seek helper to port.
 *
 * e. Non-resident path untouched, as upstream: ntfs_read_folio_
 *    non_resident() takes no mrec_lock. The $INDEX_ALLOCATION /
 *    $INDEX_ROOT early-zero branch in ntfs_read_folio() is untouched.
 *
 * f. NOT fixed here (filed as a follow-up, §5): resident_read(),
 *    resident_write() and ntfs_inode_attr_pread() lock ni->mrec_lock.
 *    For a regular file ni IS the base inode, so that is the right
 *    lock. For a named $DATA stream (NInoAttr) ni is an attribute
 *    inode whose mrec_lock is a distinct mutex the writers never
 *    take — so a direct ADS read/write races the same memmove the
 *    folio fix closes. Retargeting those three sites to
 *    base_of(ni)->mrec_lock needs its own caller audit (pread/pwrite
 *    are called from reparse.c, ea.c, object_id.c, attrlist.c and
 *    index.c, some under locks), so it is a separate design round,
 *    not smuggled into this port. This commit fixes the folio path
 *    only, with base_ni resolved the same way the write side does.
 *
 * ## 4. The race, proven (test)
 *
 * test_resident_iomap_race in core/tests/test_links.c (one case,
 * deterministic — same rendezvous machinery as round 77's
 * test_rename_abba, reusing ntfs_test_lock_hook). Fixture: a 384-byte
 * resident file "v" holding byte[i] = i & 0xFF, hard-linked as "v2"
 * (link_count 2, so unlinking "v2" removes one $FILE_NAME attribute
 * from the record without freeing the file). The reader thread calls
 * read_mapping_folio() on folio 0 (invalidated first, so the fill
 * really runs); the writer thread unlinks "v2". A hook site
 * "resident_read" in ntfs_read_folio_resident() fires after the
 * lookup, with attr_len and kattr already computed, immediately
 * before the memcpy — the reader signals ready and waits (bounded
 * 3 s) for the writer to finish. Placing the hook before the memcpy
 * (rather than right after the lookup) is deliberate: a memmove
 * between the lookup and the length/offset decode could hand the
 * reader a wild value_offset; pinning the copy race keeps the
 * negative control a deterministic torn-bytes failure instead of a
 * wild read. The fix serializes the whole lookup + copy, so it
 * covers both shapes.
 *
 * The file is 384 bytes on purpose, sized to the record (probe-verified
 * 3 Dec, basic-4k.img fixture). After create the base record is
 * 480/1024 bytes: $SI, $FILE_NAME "v", $SECURITY_DESCRIPTOR, an empty
 * $DATA, $EA_INFORMATION and $EA (the $LXUID/$LXGID/$LXMOD EAs that
 * __ntfs_create writes on every non-symlink). After the 384-byte write
 * it is 864/1024, leaving 160 free — enough for the second $FILE_NAME
 * (96 bytes), so the link keeps both names in the base record before
 * $DATA. At 512 bytes the record is 992/1024 after the write and the
 * link cannot fit the new name: ntfs_attr_add evacuates $FILE_NAME and
 * $SECURITY_DESCRIPTOR to an extent record behind a non-resident
 * $ATTRIBUTE_LIST, so the unlink memmoves the extent record and never
 * touches the base record — the torn-bytes check cannot fire (the
 * 512-byte negative control failed only the blocked-writer assertion).
 * The 384-byte size is what makes the pattern check a real pin.
 *
 * Without the fix the writer's unlink memmoves the $DATA value down
 * by the removed $FILE_NAME record while the reader is paused, and
 * the memcpy reads shifted bytes (first byte 96 instead of 0) — the
 * test fails its pattern check, and the writer is provably NOT still
 * blocked when the reader proceeds (writer_done == 1 — a second,
 * timing pin, which is the only assertion the 512-byte shape could
 * fail). With the fix the unlink blocks on base_ni->mrec_lock until
 * the copy finishes, so the bytes are exact and the writer is provably
 * still blocked when the reader proceeds (writer_done == 0 at that
 * point). The test also asserts the hook fired (a folio that was
 * already uptodate would return without calling read_folio, passing
 * vacuously) and that the file stayed resident. A 15 s join watchdog
 * _exits(1) on a deadlock, as in round 77. After the race the volume
 * is checked with ntfsck.
 *
 * Negative control (lock lines only reverted, hook + test kept):
 * test_links 1098 checks, 2 failures — exactly the blocked-writer
 * assertion and the pattern check (out[0] = 96, want 0). Reverting
 * the whole aops.c to the main blob is NOT a valid control: it also
 * removes the hook, so the rendezvous never runs and the test fails
 * vacuously on the hook-fired assertion instead. Fix restored
 * byte-identical (sha256-verified) after the control.
 *
 * ## 5. Triage row
 *
 * docs/UPSTREAM-TRIAGE-7.3.md: d9e00c457d4a needs-work -> ported
 * (this round). Table counts become 76 ported, 14 already-covered,
 * 35 not-applicable, 0 needs-work (125 rows) — the needs-work list
 * is closed. NOTE: the doc header's tallies ("72 items", "4 items")
 * were stale before this round (the table itself said 75/1 after
 * round 77); this commit corrects the header to the true table
 * counts. No new "Porting order" entry is added, following rounds
 * 75/77 (that section stops at round 52; the row carries the round).
 */
