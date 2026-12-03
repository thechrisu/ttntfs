// SPDX-License-Identifier: GPL-2.0
/*
 * D15-MREC-LOCK-ABBA-DESIGN.md - port of upstream eb94f5a41a19
 * ("ntfs: fix mrec_lock ABBA deadlock in rename", Peiyang He,
 * 2026-06-30, Fixes: af0db57d4293 "ntfs: update inode operations").
 *
 * Sweep item D15, round 77, second round of section D (remaining drift
 * ports). The upstream commit is in docs/UPSTREAM-TRIAGE-7.3.md as
 * needs-work: "Both sides of the ABBA exist in the port and need the
 * upstream reordering designed in: rename takes old inode -> old dir
 * -> target inode -> target dir, while fsync takes child -> parent".
 *
 * ## 1. What upstream changes
 *
 * The deadlock is a lock-order inversion between rename and fsync.
 * Upstream ntfs_rename() takes, in order: old inode, old directory,
 * then (for an existing target) the target inode, then (for a
 * cross-directory rename) the target directory. Upstream
 * ntfs_file_fsync(), ntfs_dir_fsync() and __ntfs_write_inode() take
 * an inode's mrec_lock and then its parent directory's mrec_lock
 * (child -> parent). So rename holding the old directory and waiting
 * for the target inode deadlocks against fsync holding the target
 * inode and waiting for its parent directory — and the same shape
 * with the target directory against a directory fsync.
 *
 * The fix (fs/ntfs/namei.c only) reorders the takes:
 *
 *   1. Resolve the existing target inode before taking any lock.
 *   2. Take the target inode's mrec_lock before any parent
 *      directory's mrec_lock (new subclass NTFS_INODE_MUTEX_NORMAL_2,
 *      taken after the old inode's NORMAL).
 *   3. For a cross-directory rename where the target parent is a
 *      descendant of the source parent, take the target parent
 *      before the source parent (PARENT then PARENT_2), so the
 *      directory order matches the child -> parent order fsync
 *      uses. Otherwise keep source parent first, target parent
 *      second. The descendant test is is_subdir(new_dentry->d_parent,
 *      old_dentry->d_parent) on dentries.
 *   4. Move the BeingDeleted checks for the target inode and the
 *      target directory up front, next to the source checks, and
 *      drop the inner takes of the target directory lock from the
 *      target-exists and no-target branches. Unlock in the mirror
 *      order (directories in reverse take order, then target inode,
 *      then old inode).
 *
 * ## 2. The two sides of the ABBA in the port
 *
 * Rename side — core/vfs/namei.c __ntfs_vfs_rename() (the kernel's
 * ntfs_rename() without dentries; the public ntfs_vfs_rename() in
 * the same file only looks names up and calls it):
 *
 *   old_ni NORMAL -> old_dir_ni PARENT -> new_ni NORMAL_2
 *     -> new_dir_ni PARENT_2
 *
 * Fsync side — child -> parent in both fsync functions:
 *
 *   core/vfs/file.c ntfs_vfs_fsync(): ni NORMAL_CHILD, then for
 *     each $FILE_NAME, the parent directory's mrec_lock NORMAL
 *     (file.c:152-161).
 *   core/ntfs/dir.c ntfs_dir_fsync(): ni NORMAL_CHILD, then the
 *     parent directory's mrec_lock NORMAL (dir.c:1211-1220).
 *
 * Note on the upstream message: it also names __ntfs_write_inode()
 * as taking child then parent. In this port __ntfs_write_inode()
 * (core/vfs/inode.c:2959) takes only the inode's own mrec_lock;
 * the child -> parent order lives in the two fsync functions,
 * which call write_inode_now() only after dropping the parent
 * lock. The ABBA pair in the port is therefore exactly
 * rename vs the two fsyncs, and the fix belongs in rename alone.
 *
 * The subclasses are already the upstream ones (core/ntfs/inode.h
 * NTFS_INODE_MUTEX_NORMAL / PARENT / NORMAL_CHILD / PARENT_2 /
 * NORMAL_2) — but in this platform mutex_lock_nested() is a plain
 * mutex_lock (platform/include/linux/mutex.h: "Lockdep subclasses
 * have no meaning here"), so the subclasses order nothing at
 * runtime. The deadlock is a real pthread-mutex deadlock, and the
 * fix must be the take order itself, not the labels.
 *
 * ## 3. Lock-order map: rename is the sole violator
 *
 * Every other mrec_lock nesting in the port already takes child
 * before parent, i.e. in the direction fsync uses:
 *
 *   __ntfs_create (namei.c:461): ni NORMAL -> dir PARENT.
 *   ntfs_vfs_unlink (namei.c:1745): vi NORMAL -> dir PARENT.
 *   __ntfs_link / link paths (namei.c:1102, 1816): ni NORMAL
 *     -> dir PARENT.
 *   ntfs_inode_sync_filename (inode.c:2834, called from
 *     __ntfs_write_inode while holding ni's lock): index
 *     (parent) PARENT — child first, parent second.
 *   ntfs_vfs_fsync / ntfs_dir_fsync: child NORMAL_CHILD ->
 *     parent NORMAL (§2).
 *
 * Only __ntfs_vfs_rename takes a parent (old_dir PARENT) before a
 * child that fsync can hold (new_ni NORMAL_2, new_dir PARENT_2).
 * The fix is therefore confined to __ntfs_vfs_rename; no other
 * function changes its order.
 *
 * ## 4. Porting decisions
 *
 * a. is_subdir already exists — export it. core/vfs/api.c:787 has
 *    a static is_subdir(dir, ancestor_ino) that walks the parent
 *    chain via ntfs_vfs_parent_ino() (bounded at 4096 steps,
 *    returns 1 for dir-or-descendant, 0 for not, negative on
 *    error). It is used by the api.c rename entry for the
 *    "directory must not be moved into its own subtree" check.
 *    The port renames it ntfs_vfs_is_subdir(), drops the static,
 *    declares it in core/vfs/vfs.h, and updates the api.c call
 *    site. The walk is the port's equivalent of upstream's
 *    dentry is_subdir(): same semantics (dir-or-descendant),
 *    same direction (new_dir against old_dir).
 * b. new_ni is resolved before any lock is taken, as upstream
 *    does. new_dir_first is computed before any lock is taken,
 *    via ntfs_vfs_is_subdir(new_dir, old_dir_ni->mft_no) when
 *    old_dir != new_dir.
 * c. The walk is valid because the parent chain cannot change
 *    under the rename: the public entry (api.c ntfs_rename())
 *    holds the per-volume rename_mutex and both directories'
 *    i_rwsem (lock_two_dirs) across the call, serializing
 *    renames, and the same entry refuses moving a directory
 *    into its own subtree, so the chain has no cycle for a
 *    rename to walk. The 4096-step bound is kept as the
 *    safety net for a corrupt on-disk tree.
 * d. On a walk error (iget failure, unreadable $FILE_NAME,
 *    -ELOOP), the rename proceeds in the old directory order
 *    (old_dir first). The walk result is an ordering hint, not
 *    a correctness gate: upstream has no failure path here
 *    (dentry walk cannot fail), and failing a rename that
 *    would have succeeded is worse than keeping the old order
 *    for a volume that is already unreadable. This is recorded
 *    in the code comment, not hidden.
 * e. The BeingDeleted checks for new_ni and new_dir_ni move up
 *    front with the source checks, all under `goto err_out`.
 *    That is safe here because err_out's journal block aborts
 *    the transaction when err is set (err is -ENOENT on this
 *    path), which is exactly what the old code did explicitly
 *    before `goto unlock_old`. The inner takes of
 *    new_dir_ni->mrec_lock and their BeingDeleted checks are
 *    removed from the target-exists and no-target branches, as
 *    upstream does.
 * f. Unlock order mirrors upstream: same directory -> unlock
 *    old_dir; new_dir_first -> unlock old_dir then new_dir;
 *    otherwise -> unlock new_dir then old_dir; then unlock
 *    new_ni if set; then old_ni. For plain pthread mutexes
 *    unlock order cannot deadlock, but mirroring upstream keeps
 *    the subclass nesting consistent.
 * g. Nothing else moves: the journal begin stays before the
 *    locks (log_txn_lock then mrec_lock, as in __ntfs_create);
 *    VOLUME_IS_DIRTY is already set by the public wrapper
 *    (ntfs_vfs_set_dirty before __ntfs_vfs_rename), so
 *    upstream's pre-lock flag set has no port equivalent to
 *    add; the commit still runs at err_out before the unlocks.
 *
 * ## 5. Why the descendant check is load-bearing
 *
 * The check is not an optimisation. Take the three directory
 * shapes for a cross-directory rename (P = old_dir, Q = new_dir):
 *
 *   Q descends from P. fsync(Q) takes Q then its parent chain,
 *     which climbs through P (or an intermediate dir between Q
 *     and P). Rename taking P then Q can cycle with that chain
 *     (a three-thread cycle via an intermediate dir's fsync is
 *     enough). Upstream's order — Q before P — follows the
 *     fsync chain direction, so no cycle.
 *   Q does not descend from P (siblings, or disjoint subtrees).
 *     No fsync chain rooted at Q can reach P (fsync follows
 *     parent pointers upward, and P is not an ancestor of Q),
 *     so P-before-Q cannot cycle with a Q-rooted fsync. The
 *     old order is safe here, and upstream keeps it.
 *   Q == P (same directory) is not a cross-directory rename;
 *     only one directory lock is taken.
 *
 * And the target inode: fsync(new_ni) takes new_ni then its
 * parent (P in the same-dir case, Q in the cross-dir case).
 * Rename taking new_ni before any directory lock follows that
 * direction in both cases, so no cycle through the target
 * inode either. §6 enumerates the full case list.
 *
 * ## 6. Lock-ordering re-check (no ABBA remains)
 *
 * Lock pairs are (holder -> waiter) edges. The fsync side
 * contributes only child -> parent edges: (file, its parent
 * dir) and (dir, its parent dir). After the fix, rename
 * contributes:
 *
 *   (old_ni, new_ni), (old_ni, dirs), (new_ni, dirs) — all
 *     child-before-parent: old_ni's parent is old_dir, new_ni's
 *     parent is old_dir (same-dir) or new_dir (cross-dir); in
 *     every case the target inode is taken before its parent.
 *   (new_dir, old_dir) only when new_dir descends from
 *     old_dir — the fsync direction for that pair.
 *   (old_dir, new_dir) only when new_dir does NOT descend
 *     from old_dir — and then no fsync edge goes from new_dir
 *     (or anything under it) to old_dir, because fsync edges
 *     follow parent pointers upward and old_dir is not an
 *     ancestor of new_dir.
 *
 * Every rename edge therefore agrees with the direction of
 * every fsync edge on the same pair of locks, so the two
 * operations cannot form a wait cycle. The same argument
 * covers __ntfs_write_inode (it takes only its own lock) and
 * the §3 sites (all child -> parent already). No other
 * operation takes two mrec_locks in the opposite direction:
 * the only other multi-mrec_lock holders are the create/link/
 * unlink paths, all child -> parent (§3).
 *
 * ## 7. Test design — forcing the interleaving
 *
 * The deadlock needs two threads inside the two functions at
 * once, in a specific interleaving. The window between the two
 * lock takes is a few instructions, so timing alone will not
 * hit it reliably. The test therefore uses a rendezvous hook
 * (precedent: round 62's ntfs_test_cancel_precalc() in
 * core/ntfs/super.c, a real driver function the test calls
 * directly):
 *
 *   void (*ntfs_test_lock_hook)(const char *site) — defined in
 *   core/vfs/namei.c, declared in core/vfs/vfs.h, NULL by
 *   default (zero behaviour change when unset). Call sites:
 *     "rename:old_ni" / "rename:new_ni" / "rename:old_dir" /
 *       "rename:new_dir" — after each mrec_lock take in
 *       __ntfs_vfs_rename();
 *     "fsync" — in ntfs_vfs_fsync() and ntfs_dir_fsync(),
 *       after the child lock is taken and before any parent
 *       lock is taken.
 *
 *   The test (test_rename_abba in core/tests/test_links.c)
 *   installs a callback that rendezvous on the pair that
 *   deadlocks on the old tree: at "rename:old_dir" it waits
 *   (bounded, 3 s) for the fsync side to have taken its child
 *   lock; at "fsync" it records that the child lock is held
 *   and waits (bounded, 3 s) for the rename side to have
 *   reached its hook. Then both sides proceed to the lock
 *   they are waiting for.
 *
 *   On the OLD tree the rendezvous is reached — rename holds
 *   old_dir, fsync holds the child — and both sides then block
 *   on each other's lock: a real deadlock, caught by the
 *   test's 15 s watchdog (join timeout), which fails the test.
 *   On the NEW tree the rendezvous at "rename:old_dir" can
 *   never complete, because rename holds the child lock
 *   before it takes old_dir, so fsync blocks before its hook;
 *   the rename hook times out after 3 s, rename completes,
 *   fsync completes. Both threads finishing within the
 *   watchdog is the pass. The 3 s wait is the price of
 *   determinism: it is a rendezvous with a generous timeout,
 *   not a timing assertion (round 54's lesson), and it fires
 *   only while the test has the hook installed.
 *
 *   Cases (each on a fresh mount, fresh fixture):
 *     A. Same directory, existing target: rename root/f to
 *        root/target, racing fsync(target). Old tree
 *        deadlocks; new tree completes.
 *     B. Cross-directory, descendant: rename P/f to P/Q/target
 *        (target exists), racing dir-fsync(Q). Old tree
 *        deadlocks; new tree completes.
 *     C. Cross-directory, siblings (control): rename P/f to
 *        S/target, racing dir-fsync(S). Completes on both
 *        trees — proves the test does not false-positive.
 *     D. No existing target (control): rename root/f to
 *        root/g, racing fsync(f). Completes on both trees.
 *   After each case the test asserts the rename took effect
 *   (target present, old name gone), fsync returned 0, and
 *   ntfsck -n is clean. The hook is cleared after every case,
 *   and the ABBA test runs last in main() so a watchdog
 *   failure cannot poison later tests (the watchdog _exits
 *   the binary after printing the failure).
 *
 *   Negative control: revert ONLY the lock-order hunks in
 *   __ntfs_vfs_rename (script ~/workspace/ttntfs-work/
 *   r77-revert-order.py), keeping the hook call sites and the
 *   test. The hook sites are order-independent (after each
 *   lock take), so the revert is a small mechanical edit and
 *   the test must fail cases A and B by watchdog timeout on
 *   the reverted tree. Restore byte-identical afterwards
 *   (sha256 verified) and re-run green.
 *
 * ## 8. Honest limitations
 *
 *   - The test proves the two-thread rename/fsync deadlock is
 *     gone for the two shapes that could deadlock (A, B). The
 *     claim that no other ABBA exists rests on the §6 case
 *     enumeration, not on a test — there is no lockdep in this
 *     platform (subclasses are compiled away), so no test can
 *     enumerate all lock pairs.
 *   - The hook is test-only machinery in production lock
 *     paths (rename, both fsyncs). It is a single NULL-checked
 *     indirect call per lock take, installed only by the test.
 *   - The descendant walk reads $FILE_NAME records without
 *     holding mrec_lock; it is valid only because renames are
 *     serialized (§4c). A concurrent rename of the same
 *     directories from another caller that bypasses api.c
 *     would make the order decision stale — but that caller
 *     would already be racing the rename itself.
 *   - On a walk error the rename falls back to the old
 *     directory order (§4d): the ABBA is not fixed for that
 *     one rename, on a volume that is already unreadable.
 */
