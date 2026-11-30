// SPDX-License-Identifier: GPL-2.0-or-later
<!--
  Runlist-locking port design.
  Status: design only (round 50, commit 1). No runlist-locking code exists
  in the port yet, except the ntfs_attr_map_cluster() rollback, which was
  backported in U20 (core/ntfs/attrib.c:5082) and is completed by this port.
  Upstream: Linux fs/ntfs, v7.1 -> v7.3 drift triage,
  docs/UPSTREAM-TRIAGE-7.3.md (1 commit, 91709ba5d6d7).
  Pristine v7.3 sources: upstream/linux-v7.3/fs/ntfs/.
-->

# Runlist locking — port design

## 0. Summary

Upstream commit `91709ba5d6d7` ("ntfs: protect runlist updates with the
runlist lock") fixes a real race: `ntfs_non_resident_attr_shrink()` freed
clusters and truncated the in-memory runlist while holding **no** runlist
lock, so a concurrent reader — which maps VCNs under the runlist *read*
lock (`core/vfs/aops.c:60`) — could walk a runlist whose array was freed
or shortened under it, and could read clusters that had just been freed
and handed to another file. The commit does three things:

1. **Shrink takes the lock.** `ntfs_non_resident_attr_shrink()` takes
   the runlist write lock around the free + truncate + mapping-pairs
   update, and again around the resident conversion.
2. **`_locked` plumbing.** `ntfs_attr_update_mapping_pairs()`,
   `ntfs_attrlist_update()`, `ntfs_attr_expand()` and
   `ntfs_attr_truncate_i()` gain `_locked` variants taking a
   `locked_ni` — the inode whose runlist write lock the caller already
   holds — so a mapping-pairs update that needs an attribute-list
   change does not re-take a lock it already holds. When the locked
   inode *is* the attribute-list inode, the update returns `-ENOSPC`
   instead of recursing; a new `defer_attrlist` flag makes the
   expand-rollback mapping-pairs restore return `-ENOSPC` instead of
   attempting an attribute-list change under a read lock.
3. **Rollback in `ntfs_attr_map_cluster()`.** A newly allocated run is
   merged into the runlist *before* the mapping pairs are written; if
   the write fails, the clusters are freed and both the in-memory
   runlist and the on-disk mapping pairs are restored from a saved
   copy, and the volume is marked in error if either rollback step
   fails.

Part 3 is **already in the port** (U20, `core/ntfs/attrib.c:5082`) — this
round only renames its two `ntfs_attr_update_mapping_pairs()` calls to
the `_locked` form. Parts 1 and 2 are the port.

Decisions recorded here (D1–D9) are the port's standing choices; a later
round that overturns one must update this document in the same commit.

**Scope is the one upstream commit.** No new lock types, no lock-order
changes, no repack (`b1d732e62a5b` stays needs-work), no resident-iomap
locking (`d9e00c457d4a` stays needs-work), no rename ABBA reordering
(`eb94f5a41a19` stays needs-work). The on-disk protocol is unchanged:
no new fields, no new mapping-pairs format, no journal-class change.

## 1. What upstream fixed

### 1a. The shrink race

`ntfs_non_resident_attr_shrink()` (pre-patch) did, in order, with no
runlist lock held:

- `ntfs_attr_map_whole_runlist(ni)` — builds `ni->runlist.rl`,
- `ntfs_cluster_free(ni, first_free_vcn, -1, ctx)` — frees the tail
  clusters in `$Bitmap`,
- `ntfs_rl_truncate_nolock(vol, &ni->runlist, first_free_vcn)` —
  shortens the in-memory runlist (may `kvfree` and replace the array),
- `ntfs_attr_update_mapping_pairs(ni, 0)` — writes the new pairs.

`ntfs_cluster_free()` and `ntfs_rl_truncate_nolock()` both require the
runlist write lock (their `_nolock` suffixes say so). A reader holding
the read lock (`ntfs_read_folio`, `core/vfs/aops.c:60`) maps a VCN by
walking `ni->runlist.rl` via `ntfs_attr_find_vcn_nolock()`; between the
free and the mapping-pairs write the reader can observe a runlist that
still maps the freed clusters (reads what another file now owns), or an
array that `ntfs_rl_truncate_nolock()` has just freed (use-after-free
in the walk). The same window exists for `ntfs_attr_make_resident()`
at the end of shrink, which rewrites the record while a reader may
still be mapping it.

The fix takes the write lock for the whole free + truncate + pairs
sequence, and again for the resident conversion, skipping the take
when the caller already holds it (`runlist_locked = locked_ni == ni`).

### 1b. The `_locked` plumbing and the deadlock it prevents

`ntfs_attr_update_mapping_pairs()` can need an attribute-list change
mid-update: the mapping pairs may outgrow the record (then it moves
attributes out and calls `ntfs_attrlist_update()`), or the lowest-VCN
update may need the list rewritten. `ntfs_attrlist_update()` in turn
truncates/expands the `$ATTRIBUTE_LIST` attribute, which takes that
attribute's runlist lock (in its own rollback, and in the page-cache
truncate). If the caller already holds the runlist lock of the inode
being updated, and that inode *is* the attribute-list inode, the
nested update would re-take the same write lock — a write lock is not
recursive, so that is a self-deadlock. The same re-entry exists one
level up: the mapping-pairs update for the `$ATTRIBUTE_LIST` attribute
itself must not run the free-space + attrlist-update step while its
own lock is held.

Upstream's answer is a `locked_ni` parameter threaded through the
four functions that can reach the attrlist update:

- `__ntfs_attr_update_mapping_pairs(ni, from_vcn, locked_ni,
  defer_attrlist)` (static) + `ntfs_attr_update_mapping_pairs_locked(ni,
  from_vcn, locked_ni)` (defer false) + the old public wrapper
  (locked_ni NULL).
- `ntfs_attr_update_meta(a, ni, m, ctx, locked_ni, defer_attrlist)` —
  when `defer_attrlist` is set it returns `-ENOSPC` instead of
  adding/updating the attribute list.
- `ntfs_attrlist_update_locked(base_ni, locked_ni)` + the old public
  wrapper — returns `-ENOSPC` (after `iput`) when the attribute-list
  inode *is* `locked_ni`, with the comment "Truncation and page-cache
  writes can reacquire this runlist lock."
- `ntfs_attr_expand_locked()` / `ntfs_attr_truncate_i_locked()` +
  wrappers, threading `locked_ni` down to `ntfs_non_resident_attr_expand()`.

`defer_attrlist` is true at exactly one call site: the expand
rollback, which restores the old mapping pairs while holding the
runlist *read* lock. Under a read lock it may not attempt an
attribute-list change at all, so the restore returns `-ENOSPC` and
the caller logs "Failed to restore old mapping pairs". The in-memory
runlist was already restored, so the on-disk pairs are repaired by
the next update that succeeds.

### 1c. The map-cluster rollback (already ported)

`ntfs_attr_map_cluster()` merges a newly allocated run into the
runlist *before* writing the mapping pairs. If the write fails,
upstream frees the clusters, checks the free count matches
(`err2 != clu_count` — the port checks `alloc_count`, see D3),
restores the in-memory runlist from a `kmemdup`'d copy, and rewrites
the on-disk pairs; either rollback step failing marks the volume in
error (`NVolSetErrors`). The port backported this in U20
(`core/ntfs/attrib.c:5082`, `docs/UPSTREAM-BUGS.md`); the two
`ntfs_attr_update_mapping_pairs(ni, 0)` calls inside it are the only
map-cluster hunks left for this round, and they become
`_locked(ni, 0, ni)` because every caller holds `ni`'s runlist write
lock (§2).

## 2. Current state in the port — the lock audit

Every `ntfs_attr_update_mapping_pairs()` call site in the port, and
whether `ni`'s runlist write lock is held there. Verified by reading
each site; "held" means a `down_write(&ni->runlist.lock)` dominates
the call on every path that reaches it.

| Site | Lock held? | What the call does |
|---|---|---|
| `attrib.c:4208` shrink | **No — the bug** | Writes pairs for the truncated runlist after freeing clusters with no lock held |
| `attrib.c:4479` expand (main) | No (callers vary, §3) | Writes pairs for the extended runlist |
| `attrib.c:4543` expand (rollback) | Read lock only (`down_read`, when `need_lock`) | Restores the old pairs after a failed update |
| `attrib.c:5120, 5140` map_cluster | Yes (all callers: fallocate, api.c fill path) | Writes pairs for the merged run / restores them on rollback (U20) |
| `attrib.c:5400` insert_range | Yes (`down_write` above) | Writes pairs for the inserted hole |
| `attrib.c:5485` collapse_range | Yes (`down_write` above) | Writes pairs after collapsing |
| `attrib.c:5563` punch_hole | Yes (`down_write` above) | Writes pairs for the punched hole |
| `attrib.c:5750` fallocate | Yes (mrec_lock + `down_write`) | Writes pairs when the runlist is dirty |
| `compress.c:1503, 1522` write_cb_swap | Yes (`down_write` at swap entry) | Writes pairs for the swapped block / restores them on rollback (U22) |
| `core/vfs/file.c:90` trim_prealloc | Yes (mrec_lock + `down_write`) | Writes pairs after trimming preallocation |
| `core/vfs/inode.c:2977` __ntfs_write_inode | Yes (`down_write` in the RunlistDirty block) | Writes pairs for a dirty runlist on writeback |
| `core/vfs/api.c:1480, 1500` punch_clusters | Yes (mrec_lock + `down_write`) | Writes pairs for the punched hole / restores them (port-only site, D2) |
| `mft.c:1237` mft_attr_extend | Varies by caller (§4) | Writes pairs after extending $MFT / $MFTMirr |
| `mft.c:1545` bitmap-extend undo | Yes (`down_write` at 1291 dominates) | Restores pairs after a failed $MFT bitmap extend |
| `mft.c:1977` data-extend undo | **No** (`up_write` at 1882/1885 dominates) | Restores pairs after a failed $MFT data extend — upstream leaves it plain |

Readers: `ntfs_read_folio` (`core/vfs/aops.c:60`) takes
`down_read(&ni->runlist.lock)` around the VCN→LCN walk, so the
shrink race in §1a is reachable in the port whenever a truncate
runs concurrently with a read of the same file. Writers:
`ntfs_write_cb`'s allocation path fills holes through
`ntfs_attr_map_cluster()` under the write lock (api.c:1333), and
`ntfs_attr_fallocate()` takes the write lock around its
`ntfs_attr_map_cluster()` calls.

`ntfs_attr_map_whole_runlist()` (`attrib.c:3187`) takes **no** lock
itself — it builds `ni->runlist.rl` in place, so every caller that
mutates the runlist afterwards must hold the write lock. Shrink
calls it with no lock held today; expand calls it with no lock held
unless its caller holds it (`__ntfs_attr_truncate_vfs` does,
`ntfs_attr_expand` / `ntfs_attr_truncate_i` do not — see §3).

## 3. The locking model

The rules this port follows; nothing in this round changes them.

- **R1 — what the runlist lock protects.** `ni->runlist.rl`,
  `ni->runlist.count`, `ni->allocated_size`, and the on-disk mapping
  pairs derived from them. Any mutation of the array or the sizes,
  and any mapping-pairs write built from the array, runs under the
  write lock; any VCN→LCN walk runs under the read lock.
- **R2 — order.** `mrec_lock` → `runlist.lock`, never the reverse.
  Every site that takes both takes `mrec_lock` first (fallocate,
  trim_prealloc, punch_clusters, the api.c fill path). No site in
  this round takes a folio lock under the runlist lock.
- **R3 — `locked_ni` means "already held by this inode".** A
  `_locked` variant never takes `locked_ni`'s runlist lock itself;
  it takes any *other* inode's lock it needs, and returns `-ENOSPC`
  instead of an operation that would re-take `locked_ni`'s lock.
  `locked_ni == NULL` means "not held — take it where the old code
  took it" (expand's rollback, shrink's internal take).
- **R4 — expand's main body runs without the runlist lock unless
  its caller holds it.** Upstream does not change this, and neither
  does this port: `ntfs_attr_expand()` / `ntfs_attr_truncate_i()`
  call expand with `locked_ni == NULL`, and expand mutates the
  runlist under no lock, exactly as before. The race that fix
  §1a closes is the shrink one (free + truncate + pairs while a
  reader walks); expand's equivalent window is pre-existing upstream
  behaviour, out of scope for this commit. The expand *rollback*
  is made safe by the `defer_attrlist` restore (§1b).
- **R5 — the attribute-list update is the only cross-inode lock
  step.** `ntfs_attrlist_update_locked(base_ni, locked_ni)` touches
  the `$ATTRIBUTE_LIST` inode (`attr_ni`), which is a different
  inode from `locked_ni` in every case except when the mapping-pairs
  update is for the attribute-list attribute itself. The guard
  (`attr_ni == locked_ni` → `-ENOSPC`) is the only place the
  plumbing inspects identity.
- **R6 — `locked_ni` never crosses the vfs/core boundary as a
  parameter.** The triage doc asked how it threads through the
  FSKit-vfs write paths; the answer is that it does not need to.
  The vfs callers that already hold the lock
  (`ntfs_vfs_trim_prealloc`, `__ntfs_write_inode`, the api.c fill
  path) pass their own `ni`, because the lock they hold is always
  the inode being updated. The write path itself
  (`ntfs_write_cb`) lives in `core/ntfs/compress.c` in the port, not
  in the vfs glue, and its lock-holding site is
  `ntfs_write_cb_swap()`.

## 4. Port sequence

One upstream commit, one code commit (after this design commit).
Each hunk below is `upstream → port`, with the port's line numbers.

### 4a. `core/ntfs/attrib.c` — the core

- `ntfs_attr_update_meta()` (:3486): gains `locked_ni,
  defer_attrlist`. When `defer_attrlist` is set, return `-ENOSPC`
  instead of adding/updating the attribute list. The
  `ntfs_attrlist_update(base_ni)` call (:3536) becomes
  `ntfs_attrlist_update_locked(base_ni, locked_ni)`. Otherwise
  verbatim.
- `ntfs_attr_update_mapping_pairs()` (:3625): becomes static
  `__ntfs_attr_update_mapping_pairs(ni, from_vcn, locked_ni,
  defer_attrlist)`, plus public
  `ntfs_attr_update_mapping_pairs_locked(ni, from_vcn, locked_ni)`
  (defer false) and the old public wrapper (locked_ni NULL).
  Inside: the `ntfs_attr_update_meta` call passes the new
  parameters; the `AT_ATTRIBUTE_LIST` branch takes upstream's
  post-patch shape — `ctx = NULL` after the put (the port's
  `put_err_out` does `if (ctx) ntfs_attr_put_search_ctx(ctx)`, so
  a later `goto put_err_out` would otherwise use the freed ctx),
  the `locked_ni == ni || defer_attrlist` → `-ENOSPC` check, and
  the errno-preserving `err = ntfs_inode_free_space(...)` /
  `err = ntfs_attrlist_update_locked(...)` shape (D4 — the port's
  branch predates it and discards the errno today); the
  "add attribute list" branch gains the `defer_attrlist` →
  `-ENOSPC` check; the new `defer_attrlist` check goes before
  "Update lowest vcn"; the lowest-vcn branch calls
  `ntfs_attrlist_update_locked(base_ni, locked_ni)`.
- `ntfs_non_resident_attr_shrink()` (:4107): gains `locked_ni`;
  `runlist_locked = locked_ni == ni`; takes the write lock around
  the free + truncate + pairs sequence when not already held,
  with an `unlock_runlist:` exit for the error paths; calls
  `ntfs_attr_update_mapping_pairs_locked(ni, 0, ni)`; wraps the
  resident conversion in the lock the same way. The fork's
  `truncate_inode_pages()` call stays where it is, after the
  lock is released — it drops page-cache folios, not runlist
  state, and needs no runlist lock (D9).
- `ntfs_non_resident_attr_expand()` (:4287): `need_lock` (bool)
  becomes `locked_ni` (pointer); the rollback's truncate and
  read-locked restore are guarded by `ni != locked_ni`; the
  main pairs update becomes
  `ntfs_attr_update_mapping_pairs_locked(ni, 0, locked_ni)`; the
  rollback restore becomes
  `__ntfs_attr_update_mapping_pairs(ni, 0, locked_ni, true)`
  (defer, D6). The fork's compressed-terminator rounding stays.
- `__ntfs_attr_truncate_vfs()` (:4819): expand call passes `ni`
  (the lock is held around it); shrink call passes `NULL`.
- `ntfs_attr_expand()` (:4851) → `ntfs_attr_expand_locked()` +
  wrapper; `ntfs_attr_truncate_i()` (:4905) →
  `ntfs_attr_truncate_i_locked()` + wrapper. Callers are
  unchanged (the wrappers keep the old signatures); the fork's
  directory-compressed PORT comment in `ntfs_attr_truncate_i`
  stays.
- `ntfs_attr_map_cluster()` (:4971): the two
  `ntfs_attr_update_mapping_pairs(ni, 0)` calls (:5120, :5140)
  become `_locked(ni, 0, ni)` (D3 — completing U20). The
  `alloc_count` check (not upstream's `clu_count`) stays: the
  port frees everything the allocator returned, which without
  U14 can be a second run (U20 PORT comment).
- `ntfs_non_resident_attr_insert_range()` (:5400),
  `ntfs_non_resident_attr_collapse_range()` (:5485),
  `ntfs_non_resident_attr_punch_hole()` (:5563),
  `ntfs_attr_fallocate()` (:5750): the calls become
  `_locked(ni, 0, ni)` — each site already holds the write lock
  (§2).

### 4b. `core/ntfs/attrib.h` — declarations

Add `ntfs_attr_update_mapping_pairs_locked()`,
`ntfs_attr_expand_locked()`, `ntfs_attr_truncate_i_locked()`.

### 4c. `core/ntfs/attrlist.c` / `attrlist.h` — adapted, no repack (D1)

- `ntfs_attrlist_repack()` does **not** exist in the port, so the
  repack hunks do not port at all. `b1d732e62a5b` stays needs-work.
- `ntfs_attrlist_update()` (:70) → `ntfs_attrlist_update_locked
  (base_ni, locked_ni)` + wrapper. The guard
  (`attr_ni == locked_ni` → `iput`, `-ENOSPC`) and the
  `ntfs_attr_truncate_i_locked(..., locked_ni)` threading port
  verbatim. The port's truncate-to-0 fallback on `-ENOSPC` for
  `FILE_MFT` stays, calling plain `ntfs_attr_truncate(attr_ni, 0)`
  (D5 — safe by the guard: the fallback only runs when
  `locked_ni != attr_ni`, so the plain truncate cannot re-take
  `attr_ni`'s lock). The port has no
  `NTFS_MAX_ATTR_LIST_SIZE` reserve block and no repack retry;
  neither is added here.
- `attrlist.h`: add the `ntfs_attrlist_update_locked()`
  declaration.

### 4d. `core/ntfs/compress.c` — adapted (D2's sibling)

Upstream changes the `ntfs_attr_update_mapping_pairs()` call in
`ntfs_write_cb()`. The port's `ntfs_write_cb()` has no direct
call — the lock-holding site is `ntfs_write_cb_swap()` (:1445),
which holds the write lock from entry. Its two calls (:1503,
:1522) become `_locked(ni, 0, ni)`.

### 4e. `core/vfs/file.c`, `core/vfs/inode.c` — the vfs callers

- `ntfs_vfs_trim_prealloc()` (:90): the call becomes
  `_locked(ni, 0, ni)` — the function holds `mrec_lock` + the
  runlist write lock around it.
- `__ntfs_write_inode()` (:2977): the call in the RunlistDirty
  block becomes `_locked(ni, 0, ni)` — the block holds the write
  lock around it.

### 4f. `core/ntfs/mft.c` — lock state per caller

- `ntfs_mft_attr_extend()` (:1216): gains `locked_ni`; its call
  becomes `_locked(ni, 0, locked_ni)`.
- Bitmap extend (:1434): call becomes
  `ntfs_mft_attr_extend(mftbmp_ni, mftbmp_ni)` — the
  `down_write` at 1291 dominates and every `up_write` before
  1434 is an error return, so the lock is held.
- Bitmap-extend undo (:1545): becomes
  `_locked(mftbmp_ni, 0, mftbmp_ni)` — the lock is still held
  (the `up_write` is at 1553, after the undo).
- Data extend (:1892): call becomes
  `ntfs_mft_attr_extend(mft_ni, NULL)` — the `up_write` at
  1882/1885 dominates, so the lock is *not* held.
- Data-extend undo (:1977): **not touched** — upstream does not
  touch it either; the lock is not held there (the `up_write` at
  1957 dominates).

### 4g. `core/vfs/api.c` — port-only site (D2)

`punch_clusters()` (:1453) holds `mrec_lock` + the runlist write
lock and calls `ntfs_attr_update_mapping_pairs()` twice (:1480,
:1500). Upstream has no equivalent (its punch path is
`ntfs_non_resident_attr_punch_hole()`). Both calls become
`_locked(ni, 0, ni)`, the same reasoning as punch_hole.

## 5. Crash-safety

The hard constraint — if the computer crashes or any component
fails, including the drive suddenly being disconnected, the volume
must always be left in a good state — is unchanged by this round,
and this section states why, not just that it is.

- **No on-disk protocol change.** The mapping pairs written are
  byte-identical to before; the lock only serializes *who* writes
  them and *when*. A crash mid-update leaves the same states the
  driver already had to survive: the old pairs (update never
  started), the new pairs (update finished), or a partially
  written record (the update was interrupted). The last case is
  what the existing crash model already covers: the volume is
  found dirty, `ntfsck` / chkdsk repairs it, and the driver's
  own checks (`ntfs_attr_update_mapping_pairs` re-reads the record
  on the next mount) do not trust a torn pair array.
- **The rollback never makes a crash worse.** `ntfs_attr_map_cluster()`
  (U20) and `ntfs_write_cb_swap()` (U22) restore the in-memory
  runlist *before* rewriting the on-disk pairs, and mark the volume
  in error if the rewrite fails — so a crash after a failed restore
  leaves the volume marked dirty (repaired on the next mount),
  never silently mapping clusters the file no longer owns. This
  round does not change either rollback's order, only the function
  the pairs update goes through.
- **The `-ENOSPC` deferral is fail-closed, not fail-open.** When
  the attrlist update is deferred, the caller gets `-ENOSPC` and
  the operation fails *without* writing anything: the expand
  rollback logs the failure and returns the original error, and
  the mapping-pairs update that hit the guard returns `-ENOSPC`
  to a caller that retries the whole update later (writeback
  retries; `__ntfs_write_inode` leaves the runlist dirty). No
  half-written attribute-list entry is ever left behind, because
  the deferred path writes nothing at all.
- **The shrink lock does not widen the crash window.** Shrink
  holds the runlist lock longer than before (free + truncate +
  pairs under one hold), but the lock is purely in-memory: a crash
  while it is held releases it with the process, and the on-disk
  state is whatever the last completed mapping-pairs write left.
  Holding the lock longer cannot create a new on-disk state.
- **Journal interplay: none.** The mapping-pairs update goes
  through `mark_mft_record_dirty()` as before; the journal wraps
  the same setattr/create transactions it wrapped before, and this
  round adds no new journal class and no new transaction. The
  `$LogFile` replay story is unchanged.

## 6. Test plan

Two new test groups in `core/tests/test_alloc.c` (the allocation /
truncate suite; `main()` calls each group in order). Both use the
file's existing `make_image()` / `mount_rw()` helpers.

### 6a. `test_attrlist_update_locked_guard` — deterministic

Builds a file with an `$ATTRIBUTE_LIST` (hard links, the
test_links.c §20 method: each link adds a `$FILE_NAME` to the
1024-byte base MFT record until it overflows into an extension
record with an `$ATTRIBUTE_LIST`), then calls a new test hook
`ntfs_attrlist_update_locked_self_vfs(vi)` (added in
`core/ntfs/attrlist.c`, mirroring the existing
`ntfs_attrlist_update_vfs` hook — the test TU cannot include
`inode.h`, so the hook does the `NTFS_I()` conversion). The hook
igets the file's `$ATTRIBUTE_LIST` inode, takes its runlist write
lock, calls `ntfs_attrlist_update_locked(base_ni, attr_ni)`, and
releases the lock. With the fix the call returns `-ENOSPC`
immediately (the guard fires); the test asserts exactly that.

The test is self-validating about its setup. Before calling the
hook it calls the public `ntfs_attrlist_update_vfs(vi)` and asserts
it returns 0, proving the attribute list is stable and up to date
(so its size is already correct). That matters for the control:
without the guard, the hook's inner `ntfs_attr_truncate_i_locked()`
is a no-op (size already correct) and the `pwrite` succeeds, so the
call returns 0 — the guard is the *only* thing that can produce
`-ENOSPC` here. The guard is a pointer-identity check
(`attr_ni == locked_ni`); the hook passes `attr_ni` as `locked_ni`
to assert the lock is held, per the parameter's contract (R3),
and takes the lock for real so the scenario is genuine.

**Negative control:** with the guard removed (the `attr_ni ==
locked_ni` check deleted), the hook returns 0 instead of
`-ENOSPC`, and the test fails. No deadlock is expected in the
control: `locked_ni` is threaded through
`ntfs_attr_truncate_i_locked()` into shrink/expand, which skip
the lock take when `locked_ni == ni`, so no lock is re-taken.
(The deadlock the guard exists to prevent is the page-cache
writeback re-acquisition — a `pwrite` inside the update
triggering writeback of the same inode, which re-takes its
runlist lock — and, upstream, the `ntfs_attrlist_repack()`
re-entry, which the port does not have (D1). Neither is
deterministic in a test, which is why the control is the return
value, not a hang.)

### 6b. `test_shrink_expand_concurrent` — structural

Two pthreads on one volume, following the round-49
`test_wof_concurrent` pattern (fresh mount per round, per-thread
failure counters — the shared `CHECK` globals are not
thread-safe): thread A repeatedly truncates a large non-resident
file down and back up (shrink + expand through the public
`ntfs_truncate` path), thread B repeatedly reads the whole file
and checks its bytes. After N rounds the test remounts and runs
`ntfsck -n` (via the fixture-suite path used by the other tests).
It asserts no I/O errors, byte-exact contents, and a clean
`ntfsck`.

**Negative control:** the pre-patch shrink restored from GitHub
(the round-49 blob) is run against the same test, and the result
is stated honestly: the race window is timing-dependent, so the
control may or may not fail. If it does not reproduce, the test
is structural (it exercises the new code paths under real
concurrency), not a timing proof — the same standing as the
round-49 test, which passed on pre-rework code too. The
deterministic proof for this round is the guard test (§6a).

## 7. Decisions

- **D1 — No repack.** The `ntfs_attrlist_repack()` hunks do not
  port: the function does not exist in the port. `b1d732e62a5b`
  stays needs-work, and this round does not add a repack.
- **D2 — `punch_clusters()` gets `_locked`.** `core/vfs/api.c`
  is port-only (upstream's punch path is
  `ntfs_non_resident_attr_punch_hole()`). Both of its mapping-pairs
  calls become `_locked(ni, 0, ni)` because the function holds the
  write lock.
- **D3 — Map-cluster calls become `_locked`, completing U20.**
  The rollback itself was backported earlier; only the two call
  sites change. The port's `alloc_count` check (not upstream's
  `clu_count`) stays, per the U20 PORT comment.
- **D4 — Errno-preserving shape in the `AT_ATTRIBUTE_LIST`
  branch.** The port's branch discards the errno (`return
  -ENOSPC` / `return -EIO`); this round takes upstream's
  post-patch `err = ...; if (err) return err;` shape, so the real
  error propagates.
- **D5 — The truncate-to-0 fallback stays, unthreaded.** In
  `ntfs_attrlist_update_locked()`, the `FILE_MFT` `-ENOSPC`
  fallback keeps calling plain `ntfs_attr_truncate(attr_ni, 0)`.
  It is safe by the guard: the fallback only runs when
  `locked_ni != attr_ni`, so the plain truncate cannot re-take
  `attr_ni`'s lock. No `ntfs_attr_truncate_locked()` is added.
  The port's `NTFS_MAX_ATTR_LIST_SIZE` reserve block is not added
  either (the port predates it).
- **D6 — Expand rollback defers, and the failure is logged, not
  fatal.** The restore calls
  `__ntfs_attr_update_mapping_pairs(ni, 0, locked_ni, true)`; if
  it returns an error the caller logs "Failed to restore old
  mapping pairs" and returns the original error, exactly as
  upstream. The in-memory runlist was already restored, so the
  next successful update repairs the disk.
- **D7 — One new test hook.** `ntfs_attrlist_update_locked_self_vfs()`
  in `core/ntfs/attrlist.c`, mirroring the existing
  `ntfs_attrlist_update_vfs` hook and its comment about the test
  TU. No new public API beyond the `_locked` functions themselves.
- **D8 — No lock-order or lock-type changes.** `mrec_lock` →
  `runlist.lock` everywhere; no new locks; the read path keeps
  taking the read lock.
- **D9 — `truncate_inode_pages()` stays outside the shrink lock.**
  It drops page-cache folios past the new size; a concurrent
  reader maps through the already-truncated runlist and fails
  cleanly, so it needs no runlist lock. It stays where it is, after
  the free + truncate + pairs block releases the lock.

## 8. Non-goals and open items

- The expand main-body window (§3 R4) is pre-existing upstream
  behaviour and is not closed here.
- The five other needs-work items (`$MFT` repack, dynamic MFT tail
  reservation, index root relocation, rename ABBA, resident iomap
  reads) are untouched; the repack is the closest cousin of this
  round and stays queued.
- No `-Werror` and no warning fixes in this round (Chris declined
  the warnings cleanup for now, 30 Nov 13:41).
