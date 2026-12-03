// SPDX-License-Identifier: GPL-2.0
/*
 * D14-INDEX-ROOT-RELOCATION-DESIGN.md - port of upstream 9badcfb91bc3
 * ("ntfs: allow index root relocation", Namjae Jeon, 2026-08-19).
 *
 * Sweep item D14, round 75, first round of section D (remaining drift
 * ports). The upstream commit is in docs/UPSTREAM-TRIAGE-7.3.md as
 * needs-work with the design question "whether the port wants index
 * roots in extent records at all".
 *
 * ## 1. What upstream changes
 *
 * Before the commit, ntfs_ir_reparent() had one relocation path: when
 * shrinking the resident $INDEX_ROOT to its LARGE_INDEX stub failed
 * with -ENOSPC, it created the $ATTRIBUTE_LIST if missing and moved
 * the root to an extent MFT record at once. The commit reworks that
 * path in four ways (fs/ntfs/index.c, attrib.c, inode.c, inode.h):
 *
 *   1. Retry first: if the directory has no $ATTRIBUTE_LIST yet, create
 *      it and retry the resize before relocating anything. Creating the
 *      list runs ntfs_inode_free_space(), which moves other attributes
 *      out of the base record, so the retry often succeeds in place and
 *      the root never leaves the base record.
 *   2. Do not relocate a root that is already external: if the root's
 *      record is not the base record, fail cleanly instead of moving it
 *      to yet another extent record.
 *   3. Roll back: if persisting the $ATTRIBUTE_LIST fails after the
 *      move, move the root back to the base record (new
 *      ntfs_ir_move_to_base()) instead of leaving it stranded in an
 *      extent the list does not point at.
 *   4. Free the empties: new ntfs_inode_free_empty_extents() frees
 *      extent MFT records left empty by relocation or rollback, and
 *      ntfs_inode_add_attrlist() frees them on its rollback path too.
 *      ntfs_attr_record_move_away() frees a freshly allocated extent
 *      when the move into it fails.
 *   5. Preserve bitmap-allocation errors: ntfs_ibm_add(),
 *      ntfs_ibm_get_free() and ntfs_ib_split() return the real error
 *      from ntfs_attr_add()/ntfs_ibm_set() instead of masking it as
 *      -EINVAL (or -1 for the get_free caller).
 *
 * ## 2. The design question, answered
 *
 * The triage question is whether the port wants index roots in extent
 * records at all. The answer is that it already has them: the old
 * relocation path is live code, and the round-75 probe (below) drives
 * a directory's root into an extent record on the current tree. This
 * commit does not introduce relocation; it makes relocation a last
 * resort, adds the rollback the old path lacks, and stops leaking the
 * empty extent records the old path leaves behind. The port takes the
 * whole commit.
 *
 * ## 3. The port's current shape (pre-port)
 *
 * core/ntfs/index.c ntfs_ir_reparent() is the pre-commit shape
 * verbatim: -EINVAL on ntfs_ibm_get_free() failure, the combined
 * `(ret == -ENOSPC) && (ctx->al_entry ||
 * !ntfs_inode_add_attrlist())` condition, move_away + attrlist_update
 * with no rollback, and -EINVAL in ntfs_ib_split(). core/ntfs/
 * attrib.c ntfs_attr_record_move_away() returns the move error and
 * leaks the freshly allocated extent record. core/vfs/inode.c
 * ntfs_inode_add_attrlist() has no free_empty_extents tracking, and
 * ntfs_inode_free_space() still skips AT_INDEX_ROOT ("goto retry"),
 * pinning the root to the base record whenever free_space runs.
 *
 * ## 4. Porting decisions
 *
 * a. ntfs_ir_move_to_base() is new, static, in core/ntfs/index.c.
 *    Upstream passes icx->idx_ni to ntfs_attr_record_move_to() and
 *    ntfs_attrlist_update(). The port passes ntfs_icx_base_ni(icx)
 *    (round 74) for those two calls and for the mft_no comparison:
 *    for a non-directory index (e.g. $Quota $O) idx_ni is an
 *    attribute inode, and the attrlist/free calls must name the base
 *    inode. The root lookup itself stays on icx->idx_ni, as upstream
 *    has it. ntfs_inode_free_empty_extents() likewise takes the base
 *    inode.
 * b. ntfs_ibm_get_free(): the port already returns PTR_ERR(bm) when
 *    ntfs_attr_readall() fails (upstream's old code returned (s64)-1;
 *    upstream's new code returns -EIO). The port keeps PTR_ERR --
 *    the real error, which is what the commit wants. Only the
 *    ntfs_ibm_set() propagation is new here: a set failure returns
 *    its errno instead of forcing vcn to -1.
 * c. ntfs_inode_free_empty_extents() is new, in core/vfs/inode.c,
 *    declared in core/ntfs/inode.h, mirroring upstream exactly:
 *    extent_lock around the walk, map each extent, free it when
 *    bytes_in_use - attrs_offset == 8 (only the END marker left),
 *    ntfs_mft_record_free() then ntfs_inode_close() (which removes
 *    the entry from the extent array, so a freed slot is not
 *    incremented). Lock order is extent_lock -> mftbmp_lock (inside
 *    ntfs_mft_record_free); no path takes them in the reverse order
 *    (ntfs_mft_record_alloc takes mftbmp_lock but never extent_lock),
 *    so no new ABBA. The caller must hold ni->mrec_lock (held by
 *    __ntfs_create across the reparent, and by the add_attrlist
 *    callers upstream constrains the same way) and must ensure no
 *    on-disk list references an empty extent -- true at both call
 *    sites, where the list was just updated (rollback) or just
 *    removed (add_attrlist rollback).
 * d. ntfs_inode_add_attrlist() mirrors upstream's flag exactly:
 *    free_empty_extents starts true, is cleared once the
 *    $ATTRIBUTE_LIST record is added, is set again only when the
 *    rollback removal of that record succeeds, and is honoured at
 *    the end of the rollback path (put ctx, free, goto err_out).
 *    Early failures that jump straight to put_err_out do not free.
 * e. ntfs_inode_free_space() drops the AT_INDEX_ROOT skip and gains
 *    upstream's comment: the root must stay resident, but its record
 *    may move to an extent when the base record needs room for the
 *    list. This is what lets add_attrlist's free_space move the root
 *    out in the first place -- and what makes the retry in (1)
 *    able to succeed: free_space can now move the root itself as
 *    well as the other attributes.
 * f. No journal change. The reparent runs inside the journaled
 *    create transaction, and the new code calls the same primitives
 *    the old code called (ntfs_inode_add_attrlist,
 *    ntfs_attr_record_move_away, ntfs_attrlist_update) in a
 *    different order and condition. The journal stages $MFT's
 *    $ATTRIBUTE_LIST only (round 67); a parent directory's list
 *    creation and attribute moves mid-create are unstaged in the
 *    old code too, so this port introduces no new unstaged
 *    operation. It does narrow one pre-existing hole: with the old
 *    code the root could move to an extent mid-transaction, so the
 *    staged $INDEX_ROOT records (keyed to the base record) could
 *    apply to a record that no longer holds the root on replay.
 *    With the new code that still happens only when the record is
 *    so full that even after add_attrlist the resize fails. That
 *    residual hole is filed as a new sweep item (see §7), not fixed
 *    here.
 *
 * ## 5. Reproducer (proven on the old tree, probe_r75.c)
 *
 * The resize inside ntfs_ir_reparent() only fails when the root
 * holds zero entries and the record is within 120 bytes of full:
 * ntfs_attr_record_resize() refuses an $INDEX_ROOT growth when
 * new_muse + 120 > alloc_size while old_size + 120 <= alloc_size
 * (core/ntfs/attrib.c). The stub is 56 bytes of value against a
 * 48-byte empty root, so the resize grows by 8 bytes and fails
 * exactly when the record's bytes_in_use is in (896, 904] at resize
 * time. The $BITMAP (40 bytes) and $INDEX_ALLOCATION (80 bytes)
 * adds run before the resize, so the record must hold 776..784
 * bytes before the reparent. Construction, on a 64 MB mkntfs image
 * (1024-byte records):
 *
 *   - mkdir a short-named directory: record 544 bytes used, root
 *     empty (48-byte value), no $ATTRIBUTE_LIST.
 *   - ntfs_setxattr "fill", 204 bytes: a resident named $DATA of
 *     240 bytes, record 784 bytes used.
 *   - create a 255-character file inside: the 592-byte index entry
 *     cannot fit (truncate fails), the reparent runs, the resize
 *     fails (904 - 80 + 88 = 912; 912 + 120 > 1024 and
 *     904 + 120 <= 1024).
 *
 * Old code: the root is relocated to an extent record (record 33 in
 * the probe run; $FILE_NAME/$SECURITY_DESCRIPTOR/$DATA moved there
 * by add_attrlist's free_space first). The directory stays readable
 * and ntfsck stays clean -- the defect is a silent layout
 * regression, not corruption: the root leaves the base record when
 * creating the list first would have let it stay.
 *
 * New code: add_attrlist moves $FILE_NAME/$SECURITY_DESCRIPTOR/
 * $DATA out (freeing 448 bytes), the retry resize succeeds in
 * place, and the root stays in the base record.
 *
 * A second probe (filler 424 bytes, record 1000 used) shows the
 * error-preservation hunks are not organically observable: when the
 * record is that full, ntfs_attr_add() self-heals by creating the
 * list and moving attributes out, so ntfs_ibm_add() never sees the
 * failure the -EINVAL mask used to hide. Those hunks are ported
 * for upstream fidelity and noted as untested in §7.
 *
 * ## 6. Tests (core/tests/test_bigdir.c)
 *
 * test_index_root_relocation_retry: the construction above, with
 * the filler size computed from the measured record use (not
 * hard-coded) so it survives layout drift: read the directory's
 * base record bytes_in_use after mkdir, set filler = (784 - used -
 * 32) & ~7 (the ADS record is 8-aligned). Assert after the
 * 255-character create that the $INDEX_ROOT lives in the base
 * record (new root_mft_no() helper: scan the base record, then the
 * records named by the $ATTRIBUTE_LIST), that the file is
 * lookable-up, that ntfsck -n is clean, and that a remount still
 * finds it. Negative control: the old code relocates the root to
 * an extent record, so root_mft_no() != dir_no fails the test.
 *
 * ## 7. Honest limitations / follow-ups (filed, not fixed here)
 *
 * - The rollback helper ntfs_ir_move_to_base() and the
 *   ntfs_inode_free_empty_extents() calls have no organic test:
 *   forcing ntfs_attrlist_update() to fail after a move needs an
 *   I/O error, and no empty extent is left behind by any organic
 *   run found. They are ported verbatim from upstream and covered
 *   by the suite as regression (no behaviour change on the
 *   exercised paths).
 * - The bitmap-error hunks (ntfs_ibm_add / ntfs_ibm_get_free /
 *   ntfs_ib_split) have no organic test: ntfs_attr_add() absorbs
 *   the ENOSPC by creating the list and moving attributes out
 *   (probe 2), and bitmap read/set failures need I/O errors.
 * - NEW SWEEP ITEM (journal): a root relocation that still happens
 *   mid-transaction leaves the staged $INDEX_ROOT records keyed to
 *   a base record that no longer holds the root; the journal does
 *   not stage the parent directory's $ATTRIBUTE_LIST creation or
 *   the move. The old code hit this whenever the record was full;
 *   the new code only when the record stays full after
 *   add_attrlist. Needs its own round (crash-cut proof).
 * - CVE-2026-72211 ("grow index root value before reparent header
 *   update", a later upstream fix to the same function) is NOT
 *   this commit and is NOT ported here; it is a candidate for a
 *   later drift round.
 *
 * ## 8. Settled decisions (untouched)
 *
 * D1, the F24 eager-set/lazy-clear split, errseq reporting, the
 * record-0 MR_LSN stamp, list-growth journaling, the F28 runs
 * refresh, the F29 builder contract, the C9 si_flags gate, the C10
 * flags-source, the round-71 replay highest_vcn reset, the C11
 * xattr $SI snapshot, the C12 $FILE_NAME times handling, the C13
 * $O SID comparator, and the round-74 reparent stale-copy fix
 * (ntfs_icx_base_ni) are all untouched; the port reuses the
 * round-74 helper rather than re-deriving it.
 *
 * ## 9. Interaction: the F28 test fails on the new layout (BLOCKS the push)
 *
 * The port is upstream-faithful and its own test is green, but the
 * pre-existing `test_mft_segment_mid_replay` (F28, round 68) fails
 * deterministically on the new tree (test_journal 7911 checks, 3
 * failures; 0 failures on the old tree), so round 75 cannot push until
 * this is resolved. The diagnosis, proven with standalone probes
 * (`probe_r75d`/`r75e`/`r75f`/`r75g`/`r75h`/`r75i` in
 * `~/workspace/ttntfs-work/`, kept for the follow-up round):
 *
 * - The $MFT growth trajectory is IDENTICAL old vs new (3031 records
 *   after the preamble, 6722 after phase 1, 6782 after phase 2, +200
 *   per 100 phase-N pairs, list 160 -> 192 bytes at pair ~1400).
 *   The port does not change allocation.
 * - What changes is the root directory's INDEX layout, exactly as
 *   upstream intends (commit message: a resident record "may be
 *   moved to an extent MFT record when the base record needs room
 *   for the list"; free_space's AT_INDEX_ROOT skip is removed):
 *   old tree has $INDEX_ROOT in base record 5 and $INDEX_ALLOCATION
 *   in extent 4944; new tree has $INDEX_ROOT in extent 4944 and
 *   $INDEX_ALLOCATION in base record 5 (FULL, 1024 bytes, 79 runs,
 *   second segment in record 9050). Both snapshots are ntfsck-clean.
 * - The layout change changes the journal: mkdirs stage
 *   AddIndexEntryRoot instead of AddIndexEntryAllocation +
 *   UpdateResidentValue, and no UpdateMappingPairs records appear in
 *   the surviving window. Per-transaction journal volume drops ~12%
 *   (1436 -> 1262 bytes/txn), so the log-pressure checkpoint fires
 *   later and the surviving redo window shrinks (~223 pairs on the
 *   old tree, ~81 on the new tree).
 * - The replay then fails in redo_pass (-22, `redo: lsn 0x528db3
 *   targets $MFT vcn 2615 outside its run list`, op
 *   InitializeFileRecordSegment): record 31 ($MFT:$DATA segment 2,
 *   lowest_vcn 2346) on disk covers only vcns ..2605, while the redo
 *   needs vcn 2615. The mapping-pairs update extending the runs past
 *   2605 was journaled (~pair 1839) but is neither flushed to disk
 *   nor inside the redo range. This is the F28 design doc §7
 *   residual corner (a pairs update retired by the checkpoint before
 *   its page was flushed), now deterministically reachable because
 *   the new layout shortens the redo window. It is a PRE-EXISTING
 *   journal/checkpoint limitation, not a D14 defect: the port stages
 *   every pairs update (a 300-pair run on the new tree shows
 *   pairs=12, sizes_max=pairs_max=7), and the on-disk state is valid.
 * - What it is NOT: not a staging gap (pairs ARE journaled), not
 *   on-disk corruption (ntfsck clean both trees), not the known
 *   load-sensitive F28 intermittency (that one has records_redone >
 *   0; here the dry run fails before redoing anything).
 * - The F28 test's precondition (a sizes/pairs record with
 *   target_vcn != 0 in the surviving log) is layout-sensitive: as
 *   coded it counts ANY attribute's records, and on the old tree it
 *   was satisfied by the root's $INDEX_ALLOCATION growth records.
 *   A sync-boundary recalibration (sync to pair 1400 instead of
 *   900) was tried and REJECTED: it still shows pairs=0 and it
 *   breaks the n01750 post-replay lookup.
 *
 * Resolution (round 76): the dedicated §7-corner round fixed it,
 * so this port can now push. Round 76 found the corner is the
 * abort hole, not just the checkpoint/DPT retire-while-dirty:
 * a create transaction stages the $MFT extension and the new
 * record's Initialize, then aborts on -ENOENT (the index entry
 * went to an $INDEX_ALLOCATION block), discarding the staged
 * records; the record exists in memory, unjournaled, and later
 * journaled transactions reference it. The fix forces the $MFT
 * extension to disk before the next journaled create (begin-sync
 * on `mft_ext_unjournaled`) and forces the new record itself to
 * disk at the end of an unjournaled create; it also closes the
 * I_DIRTY guard hole (flush-notification guards checked only
 * NInoDirty, but mark_mft_record_dirty sets only the VFS flag)
 * and the evict hole (evict committed only on NInoDirty).
 * The F28 test's precondition changed from a log-shape walk to
 * the direct list-length check (the fix legitimately removes
 * extent-targeting sizes/pairs from the redo range). Evidence:
 * test_journal 7912 checks, 0 failures (was 7911 checks, 3
 * failures); negative controls reverting the force-write, or
 * reverting the begin-sync, each restore the replay -22 (7912
 * checks, 2 failures). The $MFT-extent guard hole (Hole 2)
 * remains an open follow-up (a guard fix caused ENOSPC; the
 * correct fix is a cluster-coalescing write). See
 * docs/F28-MID-REPLAY-SEGMENT-DESIGN.md §7 for the full record.
 */
