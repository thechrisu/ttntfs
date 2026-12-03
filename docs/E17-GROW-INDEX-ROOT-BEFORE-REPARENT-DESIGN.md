// SPDX-License-Identifier: GPL-2.0
/*
 * E17-GROW-INDEX-ROOT-BEFORE-REPARENT-DESIGN.md - port of upstream
 * 0bb508fb3b97 ("ntfs: grow index root value before reparent header
 * update", DaeMyung Kang, 2026-06-08; CVE-2026-72211).
 *
 * Sweep item E17, round 79, first round of section E (harness/docs).
 * The upstream commit is NOT in docs/UPSTREAM-TRIAGE-7.3.md (it
 * post-dates the v7.3 pin); the sweep doc files it as
 * "ntfs_ir_make_space() read-only-on-full-disk (upstream 0bb508fb)".
 * Round 75 filed the same commit as sweep item G40's CVE pointer
 * ("CVE-2026-72211 is NOT this commit and is NOT ported here;
 * candidate for a later drift round") -- this round IS that later
 * round, so E17 closes the G40 CVE pointer.
 *
 * ## 1. What upstream changes
 *
 * ntfs_ir_reparent() moves the resident index root entries into an
 * index block and leaves a small root stub containing the child VCN.
 * That stub can be LARGER than the existing resident value: an empty
 * root with value_length 48 has an index area of 32 bytes, while the
 * large-index root stub needs index_length and allocated_size of 40
 * bytes (entries_offset 16 + index_entry_header 16 + s64 8).
 *
 * Before the fix, the code published the larger index.index_length
 * and index.allocated_size BEFORE resizing the resident value. If
 * the resize returned -ENOSPC, the recovery path called
 * ntfs_inode_add_attrlist(), which looks attributes up again while
 * the root header says allocated_size 40 but the resident value
 * still only provides 32 bytes of index area. Lookup-time
 * $INDEX_ROOT validation then correctly rejects that transient
 * layout as corrupt. In the failing run the transient root had
 * value_len=48, index_size=32, index_length=40, allocated_size=40,
 * and ntfsprogs-plus ntfsck reported "Corrupt index root in MFT
 * record 1177". It reproduces as a generic/013 failure under qemu
 * (generic/013 fills the disk, so the resize fails with -ENOSPC).
 *
 * The fix (fs/ntfs/index.c, +48/-30): compute index_length and
 * ix_root_size up front; when the stub grows (ix_root_size >
 * old_value_length), resize the resident value BEFORE publishing
 * the larger root header. If the resize fails, the old root remains
 * valid for recovery lookups. Keep the existing header-before-resize
 * ordering for shrink or same-size cases (ix_root_size <=
 * old_value_length) so the resident value never temporarily exposes
 * an allocated_size beyond its bounds. The -ENOSPC recovery (list
 * creation / move-away retry) is restructured into one shared
 * resize_failed: label; the move-away retry logic itself is
 * unchanged.
 *
 * ## 2. The design question, answered
 *
 * Does the port have the same transient-corrupt-root window? YES,
 * in the same place. The port's ntfs_ir_reparent() (core/ntfs/
 * index.c:1309, D14-shaped) publishes ir->index.index_length /
 * allocated_size and only then calls ntfs_resident_attr_value_resize
 * (line 1377); on -ENOSPC it calls ntfs_inode_add_attrlist()
 * (line 1392) with the transient header in place. And the port HAS
 * the lookup-time validation, inlined in the inode-load path
 * (core/vfs/inode.c:1044-1052): index_end = &ir->index +
 * index_length must not pass ir_end = ir + value_length, else
 * "Directory index is corrupt" and the load fails (ntfs_error ->
 * volume read-only). Upstream's ntfs_index_root_inconsistent()
 * (fs/ntfs/index.c:553) is the same check factored out; the port
 * never ported the helper, but the inlined check is equivalent
 * for index_length (it does not check allocated_size, which the
 * transient state also inflates -- but index_length alone is
 * enough to reject it: 40 > 32).
 *
 * So the port HAS the transient window in memory: the port's
 * ntfs_ir_reparent() publishes the 40-byte header over a 32-byte
 * index area, and only then resizes. What the port does NOT have
 * is upstream's on-disk consequence -- see section 5, measured.
 * The port's journal + inode-private mrec copies (round 74
 * semantics) confine uncommitted record changes to the aborted
 * transaction: the transient header lives only in the $INDEX_ROOT
 * attribute inode's mrec copy, add_attrlist reads the BASE copy
 * (32/32) and its lookup never rejects, and the aborted inode's
 * copy dies with it, so the disk never sees the transient header.
 * The fix still matters: it removes a transiently-invalid
 * in-memory record that the recovery's own re-lookup (goto retry)
 * and any concurrent observer through the same attribute inode
 * could see, and it makes the port match upstream exactly.
 *
 * ## 3. The port's current shape (pre-port)
 *
 * core/ntfs/index.c ntfs_ir_reparent(), retry: block (lines
 * 1355-1441). The shape is upstream pre-fix plus the D14 recovery:
 *
 *   - ntfs_ir_nill(ir); set the node entry; flags = LARGE_INDEX;
 *     index_length = entries_offset + ie->length; allocated_size =
 *     index_length; ix_root_size = sizeof(index_root) -
 *     sizeof(index_header) + allocated_size; resize.
 *   - On -ENOSPC: if no $ATTRIBUTE_LIST, create it and retry; if
 *     the root is already external, fail; else move it away,
 *     update the list, roll back to base on list-update failure,
 *     and retry.
 *
 * The D14 recovery is what makes the transient window reachable in
 * the port: the first -ENOSPC goes to ntfs_inode_add_attrlist()
 * while the header is published. (On the D14 test's construction
 * the recovery succeeds and the retry repairs the record, so the
 * window is unobserved there -- the final state is consistent on
 * both trees. E17 needs the recovery to FAIL as well, which is
 * what the test construction in section 5 arranges.)
 *
 * ## 4. Porting decisions
 *
 * a. Follow upstream's reorder exactly, adapted to the D14-shaped
 *    recovery. Compute old_value_length, index_length
 *    (entries_offset + sizeof(index_entry_header) + sizeof(s64))
 *    and ix_root_size (offsetof(struct index_root, index) +
 *    index_length) before ntfs_ir_nill(). Note ix_root_size from
 *    the new formula equals the old one: offsetof(index_root,
 *    index) == sizeof(index_root) - sizeof(index_header).
 * b. Grow-first: if ix_root_size > old_value_length, resize
 *    before publishing; on failure goto resize_failed. The resize
 *    is safe before ntfs_ir_nill(): the attribute header stays at
 *    the same offset (only later attributes shift), the grown bytes
 *    are zeroed by ntfs_resident_attr_value_resize(), and nill
 *    operates within the OLD index_length either way.
 * c. Shrink/same-size: if ix_root_size <= old_value_length, keep
 *    the existing order (publish, then resize, on failure goto
 *    resize_failed). The resize cannot fail -ENOSPC when shrinking
 *    (ntfs_attr_record_resize only refuses growth past the record),
 *    so this branch is unreachable on failure in practice, but it
 *    is kept for the upstream-stated reason and for symmetry.
 * d. One shared resize_failed: label holding the D14 recovery
 *    verbatim (list-create retry, already-external fail,
 *    move-away + list update + rollback, retry). The recovery
 *    runs with the OLD root header in place in the grow case, so
 *    its lookups see a valid root -- that is the fix. The
 *    move_away extra (ix_root_size - value_length) is unchanged:
 *    on a failed grow the value is still old_value_length, so
 *    extra is the growth (8 bytes in the empty-root case).
 * e. No change to ntfs_ir_make_space(), ntfs_ir_truncate(), the
 *    $INDEX_ROOT load-time validation, or the D14 rollback helper.
 *    The ib allocation (ntfs_ibm_get_free) and ib write still run
 *    before the retry: block, as upstream.
 * f. The fix does NOT make a full-disk reparent succeed -- the
 *    operation still fails with -ENOSPC and ntfs_ir_make_space()
 *    still reports it via ntfs_error. What changes is only the
 *    in-memory record at the failure point: a valid old root
 *    instead of a transient corrupt one. The on-disk record is a
 *    valid old root on BOTH trees (probe-proven, section 5); the
 *    volume still goes read-only on the failed create (ntfs_error
 *    in the caller); the directory stays readable and ntfsck stays
 *    clean on both trees.
 *
 * ## 5. Reproducer (probe, on the OLD tree first)
 *
 * The construction (probe_r79.c) is the D14 construction plus a
 * disk-full budget, on a 2 MB mkntfs image (test_alloc's
 * make_image(_, 2) shape; 511 clusters, 1024-byte records --
 * geometry verified by the probe before anything else). Measured
 * numbers below are from the probe on the OLD tree (head
 * 402728555c06), 3 Dec 2026, all phases run in order 0, 1, 2, 4, 3:
 *
 *   - Fresh image: cluster_size=4096, mft_record_size=1024,
 *     total_clusters=511, free_clusters=334, total_mft=27,
 *     free_mft=8.
 *   - mkdir "grow": record 27, 544 bytes used, empty SMALL_INDEX
 *     root (value_len 48, index_length 32, allocated 32) --
 *     identical to the D14 numbers. Filler 208 -> record 784
 *     (top of the 776..784 D14 window). "burn" file created in
 *     the root (survives the fill; its ADS extents burn MFT
 *     slots with no cluster use). Pad file with exactly 4096
 *     bytes (1 cluster). After pad+burn: free_clusters=329,
 *     total_mft=34, free_mft=12.
 *   - Fill the root with empty 8-character names until create
 *     fails: 1099 created, then -ENOSPC. At failure:
 *     free_clusters=0, total_mft=1132, free_mft=11.
 *   - Image-size sweep (probe phase 0 takes an MB arg): at fill
 *     failure free_mft is ALWAYS 11 -- 3 MB (1731 names), 4 MB
 *     (2155), 5 MB (2156), 6 MB (2996), 8 MB (4688). Structural,
 *     not luck ($MFT grows in multi-record chunks; the last
 *     growth leaves 11 spare slots). No image size gives
 *     free_mft==0 at failure -- the sweep approach is dead.
 *   - The 11 free bits are (mostly) inside the dynamic tail
 *     reserve for $MFT metadata: mft_bitmap_alloc_free_rec()
 *     skips [reserve_pos, reserve_end) for non-$MFT allocations,
 *     and each successful allocation re-reserves the free run
 *     after it. Proven by the first burn attempt (loop to
 *     free_mft==0): the first ADS extent allocation succeeds
 *     (free_mft 11 -> 10, 14 ADS in), the second fails -ENOSPC
 *     ("Couldn't allocate MFT record" in ntfs_resident_attr_
 *     resize) and takes the volume read-only via ntfs_error
 *     (ro_reason=7), poisoning the rest of the probe. Usable
 *     extent slots at fill failure == 1, not 11.
 *   - Corrected burn (phase 4): add small named $DATA streams to
 *     "burn" until free_mft FIRST decreases, then STOP (27 ADS,
 *     free_mft 11 -> 10, volume still RW). Then delete "pad":
 *     +1 usable slot (pad's low record, outside the reserve)
 *     + 1 cluster -> budget free_clusters=1, free_mft=11
 *     (10 reserve tail bits + 1 usable).
 *   - Create a 255-character file in "grow": -ENOSPC (-28).
 *     Failure trace: the resize fails (D14 guard, attrib.c:1812:
 *     old_size 904 at resize time -- 784 + $BITMAP 40 +
 *     $INDEX_ALLOCATION 80 -- new_muse 912, 912+120 > 1024)
 *     -> add_attrlist -> free_space -> move_away ->
 *     mft_record_alloc -ENOSPC -> reparent fails ->
 *     ntfs_ir_make_space "Failed to modify INDEX_ROOT".
 *     After: free_clusters=0, free_mft=11, volume RO
 *     (ro_reason=7).
 *   - Sync, then read the "grow" record off the image: value_len
 *     48, index_length 32, allocated_size 32, VALID -- the OLD
 *     tree leaves a VALID record, not the 40/40 transient one.
 *     ntfsck -n: clean, no errors.
 *   - RO remount (NTFS_MOUNT_RDONLY -- a RW remount is refused,
 *     D1: the failed create left the volume dirty) succeeds
 *     (read_only=1, ro_reason=1); lookup "grow" -> ok; lookup
 *     the 255-char name -> -ENOENT (not created). After remount
 *     free_clusters=1, free_mft=11 (the abort freed the file
 *     record and the index-block cluster).
 *
 * KEY FINDING -- the upstream on-disk corruption does NOT
 * reproduce in this port. On the OLD tree the failed create
 * leaves a valid record, a readable directory, and a clean
 * ntfsck. The transient 40/40 header lives only in the
 * $INDEX_ROOT attribute inode's private mrec copy (round-74
 * stale-copy semantics): add_attrlist reads the BASE copy
 * (32/32) so its lookup never rejects, and the aborted
 * transaction's mrec copy dies with the inode, so the disk
 * never sees the transient header. The port's observable
 * old-tree behaviour is identical to the fixed tree's for every
 * on-disk assertion -- so the on-disk assertions CANNOT
 * discriminate and are regression pins only. The discriminating
 * assertion is the IN-MEMORY header at the resize failure,
 * observed via a test hook in ntfs_ir_reparent (section 6).
 * That is also why the probe's phase 3 could not be the test
 * on its own: it proves the construction and the clean abort,
 * not the fix.
 *
 * Mount boundaries (measured while building the test -- the
 * test mirrors the probe's per-phase mounts exactly):
 * - The burn's first setxattr FAILS -ENOSPC in a continuing
 *   session (its attr_add takes the $ATTRIBUTE_LIST path and
 *   the extent allocation finds no usable slot), while in a
 *   fresh mount it works (27 ADS, first extent alloc
 *   succeeds). A sync between fill and burn does NOT fix it.
 *   The dynamic tail reserve and the $MFT runlist state are
 *   rebuilt at mount; the reason the continuing session
 *   differs is NOT fully pinned down.
 * - The fill-failure free_mft is 11 in the probe (fresh mount
 *   per phase) and 12 in a continuing session: a one-record
 *   difference in the root-index split history across the
 *   mount boundary (the reserve is in-memory state, reset at
 *   mount). The test's budget checks are relative to the
 *   measured fill value, not absolute.
 * - Same-mount delete + abort (G45, filed): if the pad delete
 *   and the trigger run in ONE session, the trigger's abort
 *   leaves the delete's not-yet-flushed index/$Bitmap changes
 *   behind on disk -- ntfsck reports a stale "pad" entry in
 *   the root (parent 5, record 32 unopenable) plus $Bitmap
 *   mismatches (Inode(6:80), Inode(0:b0)), 3 errors left.
 *   The test therefore closes the session after the pad
 *   delete and triggers in a fresh mount, as the probe does.
 *
 * ## 6. Tests (core/tests/test_bigdir.c)
 *
 * New test test_index_root_grow_before_reparent, same file as the
 * D14 test (the reparent lives there). It runs the probe's
 * construction in-test: 2 MB image, "grow" + filler to the D14
 * window, pad file, "burn" file, fill-by-names to failure, burn
 * one extent (stop at the first free_mft decrease), delete pad,
 * then create the 255-char file (expect -ENOSPC).
 *
 * The DISCRIMINATING assertion is the in-memory header at the
 * resize failure, observed via a test hook in ntfs_ir_reparent:
 * ntfs_test_reparent_resize_hook(index_length, allocated_size,
 * value_length), called when the resident-value resize returns
 * (both trees call it at the same point, in the shared
 * resize_failed path). The test records the values and CHECKs
 * index_length == 32, allocated_size == 32, value_length == 48
 * (the old valid root). OLD tree records (40, 40, 48) -- the
 * transient header published before the failing resize -- so
 * exactly the hook assertions fail. NEW tree records
 * (32, 32, 48). The hook is test-only machinery (NULL by
 * default; one pointer dereference + branch in the failure
 * path only), the same precedent as the D15/D16 lock hooks in
 * core/vfs/vfs.h. The hook fires in the failure path only, so
 * it cannot affect a successful reparent.
 *
 * The test ALSO pins the regression facts (they pass on both
 * trees and are recorded as such, not as the discriminating
 * proof): on-disk record VALID (index_length 32 over a 32-byte
 * area, value_length 48), ntfsck clean, RO remount + lookup
 * "grow" succeeds, the 255-char name is absent (-ENOENT).
 * Budget guardrails that fail loudly if the construction
 * drifts: free_clusters == 1 after deleting pad; the burn
 * decreased free_mft by exactly 1. The negative control (fix
 * reverted, hook + test kept) must fail exactly the hook
 * assertions.
 *
 * The RO remount needs a readonly session_open variant: the
 * failed create leaves the volume dirty (F24 eager set), so a
 * RW remount is refused (D1). NTFS_MOUNT_RDONLY mounts it fine
 * and lookups work.
 *
 * The test runs in three sessions plus the RO remount, mirroring
 * the probe's per-phase mounts exactly (session 1: setup + fill;
 * session 2: burn + pad delete; session 3: trigger; session 4:
 * RO remount) -- see section 5 for why the mount boundaries
 * matter. Measured: test_bigdir 561 checks, 0 failures (was
 * 498/0). Negative control (fix reverted to the main blobs,
 * hook + test kept): 561 checks, 2 failures -- exactly the
 * hook index_length (40, want 32) and allocated_size (40,
 * want 32) assertions; the hook fired once and value_length
 * was 48. Fix restored byte-identical (sha256-verified) and
 * the suite re-ran green.
 *
 * ## 7. Honest limitations / follow-ups (filed, not fixed here)
 *
 * - The test proves the in-memory header at the resize failure
 *   is the old valid root (via the hook); it does not prove the
 *   transient window is unobservable to a concurrent lookup
 *   (the harness is single-threaded; the create holds
 *   dir_ni->mrec_lock across the reparent, and whether a
 *   concurrent lookup through the attribute inode's distinct
 *   lock could observe the window is unproven either way).
 * - The on-disk assertions (record VALID, ntfsck clean, RO
 *   remount + lookup) pass on BOTH trees (probe-proven) and are
 *   regression pins only, not the discriminating proof -- the
 *   upstream on-disk corruption class does not reproduce in this
 *   port (section 5), because the journal + inode-private mrec
 *   copies confine uncommitted record changes to the aborted
 *   transaction.
 * - The fix does not change the full-disk create failure itself
 *   (still -ENOSPC, still ntfs_error in the caller).
 * - G45 (filed, not fixed here): a failed create's abort in the
 *   same mount as a preceding delete leaves the delete's
 *   not-yet-flushed index/$Bitmap changes behind on disk
 *   (ntfsck: stale "pad" entry in the root, $Bitmap mismatch,
 *   3 errors). Needs its own design round -- it is an
 *   abort/journal interaction, not the reparent order.
 * - The continuing-session difference (burn's first setxattr
 *   failing -ENOSPC where a fresh mount succeeds, and the
 *   +-1 fill-failure free_mft) is NOT fully pinned down; the
 *   test mirrors the probe's mount boundaries rather than
 *   depending on it. A later round could pin whether the
 *   reserve/runlist rebuild at mount is the whole story.
 * - Upstream's ntfs_index_root_inconsistent() helper is still not
 *   ported as a helper (the port's inlined load-time check is
 *   equivalent for index_length but does not check allocated_size).
 *
 * ## 8. Settled decisions (untouched)
 *
 * D1, the F24 eager-set/lazy-clear split, errseq, the record-0
 * MR_LSN stamp, list-growth journaling, the F28 refresh + §7 fix,
 * the F29 builder contract, the C9 si_flags gate, the C10
 * flags-source, the round-71 replay highest_vcn reset, the C11
 * xattr $SI snapshot, the C12 $FILE_NAME times handling, the C13
 * $O comparator, the round-74 reparent stale-copy fix, the D14
 * relocation, the D15 rename lock order, the D16 resident iomap
 * lock. fskit/ untouched.
 */
