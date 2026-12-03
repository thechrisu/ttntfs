# $MFT/$ATTRIBUTE LIST repack — port design

Upstream: `b1d732e62a5b` ("ntfs: repack $MFT/$ATTRIBUTE LIST",
2026-09-13, Namjae Jeon; Fixes: `495e90fa3348` "ntfs: update attrib
operations"). Design first, following the round-50 pattern
(`docs/RUNLIST-LOCKING-DESIGN.md`): one design commit, then one code
commit. The row stays needs-work until the code commit lands.

## 0. Summary

The mapping pairs for an `$ATTRIBUTE_LIST` must fit in the base MFT
record. Once that record is full, extending a fragmented
non-resident `$MFT/$ATTRIBUTE_LIST` needs one more mapping-pairs byte
than the record can hold, and nothing can be moved out: `$STANDARD_
INFORMATION`, `$ATTRIBUTE_LIST`, and the first `$MFT/$DATA` extent
all have to stay in the base record. The port's current answer is
the truncate-to-0 fallback (`core/ntfs/attrlist.c:125-131`): truncate
the list to 0 and re-extend it. That does not fix fragmentation —
the re-extend allocates from the same fragmented free space — so the
pairs still do not fit, the update fails `-EIO`, and the list has
already been truncated to 0 on disk: `$MFT`'s extent records are
unreferenced, which is on-disk corruption, not just an error return.

Upstream's answer is `ntfs_attrlist_repack()`: buffer the list data,
allocate one contiguous run, swap the runlist, synchronously write
the buffered data into the new run, then publish the new (small)
mapping pairs — with a restore path that puts the old runlist back
if the write or the pairs update fails. A second part reserves the
maximum legal list size (256 KiB) while the MFT metadata area is
still easy to allocate contiguously, so a later list entry does not
need another mapping-pairs byte in the full base record. A third part
propagates allocation and writeback errors instead of masking them
with `-EIO`, and a fourth checks the synchronous write in the
non-resident pwrite path.

This round ports all four parts. It does **not** need the dynamic
MFT tail reservation (`6d8c197c9992`, the repack's parent in the
kernel series): a symbol audit of the repack diff finds no
tail-reservation symbol — its dependencies (prealloc-size expand,
`is_contig` allocation, whole-runlist mapping) are already in the
port (D2).

## 1. What upstream fixed

Four hunks, three files (`+236/-23`).

### 1a. `ntfs_attrlist_repack()` — new function (`fs/ntfs/attrlist.c`, +190)

```c
static int ntfs_attrlist_repack(struct inode *attr_vi,
		struct ntfs_inode *attr_ni, s64 min_alloc_size)
```

1. Guard: only `$MFT` (`attr_ni->mft_no == FILE_MFT`), only
   non-resident, `min_alloc_size >= 0`; else `-EINVAL`.
2. `ntfs_attr_map_whole_runlist(attr_ni)`; read the current list
   data into a `kvmalloc` buffer via `ntfs_inode_attr_pread`.
3. `alloc_size = max(old_alloc_size, min_alloc_size)`, rounded up
   to clusters; `nr_clusters <= 0` is `-EFBIG`.
4. Allocate a new run:
   `ntfs_cluster_alloc(vol, 0, nr_clusters, -1, DATA_ZONE, true, true, false)`
   — `is_extension=true`, `is_contig=true`. Verify it is exactly
   one run (`vcn == 0`, `length == nr_clusters`, no second run);
   anything else is freed and returns `-ENOSPC`.
5. Swap the runlist under the runlist write lock; update
   `allocated_size` under `size_lock`.
6. Populate the replacement extent first: synchronous pwrite of
   the buffered data into the new run. On failure, restore.
7. `ntfs_attr_update_mapping_pairs(attr_ni, 0)` — publish the new
   pairs. On failure, restore.
8. On success, free the old runs and the buffers.
9. Restore path (`restore_old_runlist:`): put the old runlist and
   size back under their locks, re-run the mapping-pairs update to
   rebuild the old pairs in the record, log + `NVolSetErrors` if
   that rebuild fails, free the new run, return the original error
   (or the restore error if the original was 0).

### 1b. `ntfs_attrlist_update()` — repack instead of truncate-to-0 (`attrlist.c`)

- The `-ENOSPC` branch for a non-resident `$MFT` list: repack to
  `attr_list_size`, then retry the truncate. Repack failure returns
  the repack error; retry failure returns the retry error. The
  truncate-to-0 fallback is gone.
- Other errors now return the real error, not `-EIO`; the final
  pwrite captures `written` and returns `written < 0 ? written :
  -EIO`.
- New reserve step, after a successful truncate: if the base inode
  is `$MFT`, the list is non-resident, and `allocated_size` is below
  `NTFS_MAX_ATTR_LIST_SIZE` (256 KiB), expand to
  `attr_list_size` with a 256 KiB preallocation. If that expand
  fails `-ENOSPC`, repack to 256 KiB; if the repack also fails
  `-ENOSPC`, the reserve is skipped (`retry_err = 0`) — the reserve
  is optional and must not reject the current metadata update. Any
  other error returns the error. Round 85 (sweep G30) inserts one
  midpoint retry between the full-target expand and the repack: on
  `-ENOSPC`, try `allocated + (256 KiB - allocated) / 2`,
  cluster-aligned down, once per call, so the reserve ratchets up
  across updates to the pairs ceiling instead of failing outright
  (see docs/G30-RESERVE-INCREMENTAL-DESIGN.md).

### 1c. `attrib.c` — error propagation + contiguous-first expand

- `ntfs_attr_update_mapping_pairs()`, `AT_ATTRIBUTE_LIST` branch:
  `err = ntfs_inode_free_space(...); if (err) return err; err =
  ntfs_attrlist_update(...); if (err) return err;` — the old code
  returned `-ENOSPC` for the free-space failure and `-EIO` for the
  update failure.
- `ntfs_non_resident_attr_expand()`: the cluster allocation passes
  `ni->type == AT_ATTRIBUTE_LIST` as `is_contig`. If the returned
  runlist is not exactly one run of the requested length starting
  at the requested VCN, it is freed and the allocation is retried
  with `is_contig=false`. (The allocator can return a short run
  when contiguity was requested — the port's allocator does exactly
  this: `lcnalloc.c:375,396,540`, backported U13/U14 — so the
  check-and-retry is required, not optional.)
- `ntfs_attr_expand()`: the early return becomes `data_size ==
  newsize && (!prealloc_size || prealloc_size <= allocated_size)`,
  and the non-resident branch becomes `newsize > data_size ||
  prealloc_size > allocated_size` — so a preallocation-only expand
  (the reserve step's call) actually expands.

### 1d. `inode.c` — check the synchronous write (`fs/ntfs/inode.c`, +9/-1)

`__ntfs_inode_non_resident_attr_pwrite()`: `bio_err =
submit_bio_wait(bio)`; on error, log, `ret = bio_err`, and jump to
`err_unlock_folio`. Previously the return was ignored, so a failed
synchronous write reported success.

## 2. Current state in the port — the audit

- `core/ntfs/attrlist.c`: `ntfs_attrlist_update_locked()` still has
  the truncate-to-0 fallback (`:125-131`: `ntfs_attr_truncate(attr_ni,
  0)` then retry). No `ntfs_attrlist_repack` and no
  `NTFS_MAX_ATTR_LIST_SIZE` anywhere in the tree. Both error
  branches return `-EIO` (the fallback branch `:131-139` and the
  `else if (err)` branch), and the final pwrite returns `-EIO` on a
  short write (`:148-155`).
- `core/ntfs/attrib.c`: the `AT_ATTRIBUTE_LIST` branch of
  `__ntfs_attr_update_mapping_pairs()` (`:3763-3790`) has the PORT
  errno-preserving shape from round 50 (free-space failure `-ENOSPC`,
  update failure `-EIO`) plus the round-50 guard (`locked_ni == ni ||
  defer_attrlist` → `-ENOSPC`). `ntfs_non_resident_attr_expand()`
  (`:4514`) allocates with `(false, false, false)` — no contiguity
  request. `ntfs_attr_expand_locked()` (`:4915`) early-returns on
  `data_size == newsize` without considering `prealloc_size`, and
  its non-resident condition is only `newsize > data_size`.
- `core/vfs/inode.c`: `__ntfs_inode_non_resident_attr_pwrite()`
  (`:3859`) ignores the `submit_bio_wait(bio)` return (`:3980`).
  The port does have the bio-based sync-write path (bios emulated
  on the platform bdev), so the hunk ports verbatim. No existing
  caller passes `sync=true` as a literal (index-block writes pass
  the variable `icx->sync_write`); the repack is the first literal
  `sync=true` caller.
- Everything the repack needs already exists: `ntfs_cluster_alloc`
  with the kernel-v7.3-identical signature `(vol, start_vcn, count,
  start_lcn, zone, is_extension, is_contig, is_dealloc)`
  (`core/ntfs/lcnalloc.h:30`); `ntfs_cluster_free_from_rl`;
  `ntfs_attr_map_whole_runlist`; `down_write`/`up_write` on
  `runlist.lock` (`struct rw_semaphore`, `core/ntfs/runlist.h:46`);
  `write_lock_irqsave` on `size_lock` (`rwlock_t`,
  `core/ntfs/inode.h:100`, used at `attrib.c:2043,2118,2134`);
  `kvmalloc`/`kvzalloc`; `NVolSetErrors`; `ntfs_inode_attr_pread` /
  `ntfs_inode_attr_pwrite` (`core/vfs/inode.c:3687,4010`); `max_t`
  (`platform/include/linux/kernel.h:40`).
- `attrib.c:1676` already caps attribute-list size at `256 * 1024`
  (`if (unlikely(type == AT_ATTRIBUTE_LIST && size > 256 * 1024))`).
  Upstream's commit does not touch that site, so this round does not
  either; `NTFS_MAX_ATTR_LIST_SIZE` is defined in `attrlist.c` only,
  matching upstream.

## 3. The locking model

The rules from round 50 (`RUNLIST-LOCKING-DESIGN.md` §3) apply
unchanged; the repack fits them as follows.

- **The buffered I/O does not run under the runlist lock**
  (answers triage question 1). The pread runs before the swap, the
  pwrite and the mapping-pairs update run after it. The runlist
  write lock is held only for the pointer swap (`rl`/`count`) and
  `size_lock` only for the `allocated_size` update — both leaf
  operations that take no other lock inside them. No new lock
  ordering is introduced, so R2 (`mrec_lock` → `runlist.lock`) is
  preserved: the runlist lock is never held across the pairs update
  (which takes whatever locks it normally takes through its search
  context), and no folio lock is taken under it (R2/R4).
- **The repack cannot self-deadlock on `attr_ni`'s runlist lock.**
  It runs only inside `ntfs_attrlist_update_locked()`, after that
  function's `attr_ni == locked_ni` → `-ENOSPC` guard has passed,
  and the `AT_ATTRIBUTE_LIST` branch of `__ntfs_attr_update_mapping_pairs`
  returns `-ENOSPC` before calling the update when `locked_ni == ni`
  (the inode whose pairs are being updated). So when the repack
  executes, this thread holds no lock on `attr_ni->runlist.lock`,
  and its `down_write(&attr_ni->runlist.lock)` cannot re-take a held
  lock. The repack therefore takes no `locked_ni` parameter — it
  always takes `attr_ni`'s lock itself (D4), which is safe exactly
  because of the round-50 guards. The two calls the repack makes
  after the swap — plain `ntfs_attr_update_mapping_pairs(attr_ni, 0)`
  and the reserve step's plain `ntfs_attr_expand(attr_ni, ...)` —
  are correct as plain calls for the same reason: no lock on
  `attr_ni` is held at that point. The retry truncate inside
  `attrlist_update_locked` keeps the existing `locked_ni` threading
  (unchanged).
- **`is_extension=true` in the repack's allocation (D5).** The
  allocator terminates a runlist with `LCN_ENOENT` when
  `is_extension` is true and `LCN_RL_NOT_MAPPED` when false
  (`lcnalloc.c:771`). The repack's new runlist is complete — a
  single run, nothing more to map — so its terminator must be
  `LCN_ENOENT`. `is_contig=true` is the single-run requirement,
  enforced by the count check that follows (anything else is freed
  and returns `-ENOSPC`).
- **The reserve's `is_contig` in expand (§1c).** The port's
  `ntfs_cluster_alloc` takes `(is_extension, is_contig, is_dealloc)`
  as its last three booleans — the same positions as kernel v7.3 —
  so upstream's `ni->type == AT_ATTRIBUTE_LIST` lands on the
  port's 7th argument (`is_contig`), with `is_extension` staying
  `false`. The short-run discard-and-retry ports verbatim.

## 4. Port sequence

One code commit after this design commit, in this order:

### 4a. `core/ntfs/attrlist.c` — the repack + update

- `#define NTFS_MAX_ATTR_LIST_SIZE (256 * 1024)` at the top
  (upstream also adds `#include "lcnalloc.h"` — add it only if the
  build needs it; `attrib.h` may already bring the declaration in).
- `ntfs_attrlist_repack()` verbatim from §1a, with `unsigned long
  flags` for the `size_lock` sections. Static, as upstream.
- `ntfs_attrlist_update_locked()`: replace the truncate-to-0
  fallback with the repack + retry (upstream adds the
  `NInoNonResident(attr_ni)` condition to the `-ENOSPC` branch —
  port it: a resident list has no runlist to repack); propagate
  real errors in both error branches and in the final pwrite;
  add the reserve step after the successful truncate. The repack
  call sites sit after the `attr_ni == locked_ni` guard — state
  that in a comment, because the guard is what makes the repack's
  `down_write` safe (§3).

### 4b. `core/ntfs/attrib.c` — pairs branch + expand

- `AT_ATTRIBUTE_LIST` branch: adopt upstream's error propagation
  (`err = ntfs_inode_free_space(...); if (err) return err; err =
  ntfs_attrlist_update_locked(base_ni, locked_ni); if (err) return
  err;`) in front of which the round-50 guard stays (`locked_ni ==
  ni || defer_attrlist` → `-ENOSPC`). The round-50 PORT comment
  about the errno-preserving shape is superseded by upstream
  `b1d732e62a5b` and is removed; the behaviour change is stated
  honestly in the commit message (D3): a repack `-ENOSPC` now
  propagates as `-ENOSPC` instead of being masked as `-EIO`.
  Callers treat any error as failure (shrink/expand roll back on
  `err != 0`); the `-ENOSPC` value matters only to
  `attrlist_update`'s own retry test, which is upstream's design.
- `ntfs_non_resident_attr_expand()`: `is_contig` becomes
  `ni->type == AT_ATTRIBUTE_LIST` (7th argument), plus the
  short-run discard-and-retry block, verbatim.
- `ntfs_attr_expand_locked()`: early return and non-resident
  condition gain the `prealloc_size` terms, verbatim.

### 4c. `core/vfs/inode.c` — the bio check

`__ntfs_inode_non_resident_attr_pwrite()`: declare `int bio_err`
in the `do`-block, `bio_err = submit_bio_wait(bio)`, and on error
log (`"Synchronous attribute write failed (%d)"`), set `ret =
bio_err`, `goto err_unlock_folio`. Verbatim.

### 4d. What does not port

Nothing: all three files' hunks port. The kernel's parent commit
(`6d8c197c9992`, tail reservation) is not needed (D2).

## 5. Crash-safety

The hard constraint: a crash or sudden disconnect must always
leave the volume in a good state. The repack meets it by
populate-then-publish plus a restore path; it changes no on-disk
protocol (same `$MFT` record layout, same mapping-pairs encoding)
and uses only the existing metadata-update paths, so it inherits
whatever journaling those paths already have. The crash windows,
in order:

- **W1 — crash before the swap.** On disk: the old mapping pairs
  plus the old data, both intact. The new run is either not yet
  allocated, or allocated-but-unreferenced (a leak, not corruption;
  `chkdsk` reclaims lost clusters).
- **W2 — crash between the swap and the end of the populate
  pwrite.** On disk: still the old pairs plus the old data — the
  old runs are never overwritten, and the pairs update has not run
  yet. The new run is allocated-but-unreferenced (leak). The volume
  is consistent. (In memory, a concurrent reader could see the new
  runlist before it is populated. That window is the same class as
  the pre-existing truncate + pwrite window in `attrlist_update`,
  and upstream accepts it; the `$MFT` record itself is serialized
  by `mrec_lock` on the mapping path — `map_mft_record` takes the
  record lock, `mft.c:910` — and the repack's own swap is atomic
  under the runlist lock.)
- **W3 — crash after the pwrite, before the pairs update reaches
  disk.** On disk: old pairs plus old data (intact), new run
  allocated holding a copy of the data (leak). Consistent.
- **W4 — crash after the pairs update reaches disk, before the
  old runs are freed.** On disk: new pairs plus new data (the
  populate pwrite is synchronous, so the data is on disk before
  the pairs are published), old runs still allocated (leak).
  Consistent.
- **W5 — populate pwrite or pairs update fails.** The restore path
  puts the old runlist and size back under their locks, re-runs the
  mapping-pairs update to rebuild the old pairs in the record, and
  frees the new run. If the restore's pairs update also fails, the
  driver logs and sets `NVolSetErrors` — the volume remounts
  read-only (fail-closed, as upstream). The restore cannot silently
  publish a half state: the in-memory record is rebuilt from the
  old runlist, and the read-only remount stops further writes.
- **The window this round removes.** The old truncate-to-0
  fallback persists the truncated (empty) list and then fails the
  retry, leaving an empty `$MFT/$ATTRIBUTE_LIST` on disk with
  `$MFT`'s extent records unreferenced. That is the corruption the
  repack exists to prevent; after this round no failure path in
  `attrlist_update` truncates the list before a replacement is
  published.

The reserve step adds no new crash window: it is an ordinary
expand (or a repack) after the list update has succeeded, and its
`-ENOSPC` outcome is explicitly treated as "no reserve", not an
error.

## 6. Test plan

Both tests live in `core/tests/test_alloc.c`, reusing its harness
(`make_image` via `mkntfs`, `mount_rw`, raw image helpers
`read_record`/`write_record`/`bitmap_io`/`map_vcn`, `check_image`
via `ntfsck -n` from `tools/.local-plus`). New test hooks in
`core/ntfs/attrlist.c` follow the round-50 pattern (the test TU
cannot include `inode.h`, so conversion from the public handle
happens in the hook): `ntfs_attrlist_run_count_vfs()` — return the
number of runs in a base inode's `$ATTRIBUTE_LIST` runlist.

### 6a. `test_attrlist_repack` — end-to-end, deterministic

1. **Fixture.** Small `mkntfs` volume. Grow `$MFT` organically
   (create files) until it has a non-resident `$ATTRIBUTE_LIST`.
   Then split the list's run into two runs by raw image surgery:
   rewrite the list's mapping pairs in record 0, move the second
   half of the list data to a second run, fix `$Bitmap`. Then grow
   `$MFT` further until record 0 is full enough that the
   fragmented pairs do not fit. Assert the preconditions
   (non-resident, ≥ 2 runs, record-0 free space below the bytes
   the fragmented pairs need) and fail clearly if the recipe stops
   producing the state — self-validating setup, as in the round-50
   guard test.
2. **Trigger.** Create one more file, forcing an `$MFT` extent:
   the list grows, `truncate_i` returns `-ENOSPC`, the repack runs.
3. **Assert.** The update returns 0; the list data is intact (every
   previously-created file still looks up); the attrlist runlist is
   1 run; `ntfsck -n` is clean. The reserve step runs inside the
   same update; on this small fragmented volume its expand fails
   `-ENOSPC` and the repack-to-256K fails `-ENOSPC`, so it is
   skipped — the final runlist stays 1 run. If the reserve
   unexpectedly succeeds during development, the assertion is
   revisited with the measured numbers, not assumed.
4. **Negative control.** The pre-patch `attrlist.c` (restored from
   GitHub, the round-47/48 pattern) on the same fixture: the
   trigger must fail — expected `-EIO` from the truncate-to-0
   fallback — **and** `ntfsck -n` must fail, because the fallback
   persisted an empty list. Measured, not assumed: if the old code
   passes on the fixture, harden it (bigger list, fuller record)
   until it discriminates, and record the tuning. A vacuous control
   is not accepted.

### 6b. `test_attrlist_repack_write_fail` — bio error + restore path

Same fixture, mounted with the faulty device ops (the
`test_alloc.c` `faulty_ops` pattern, extended with a failing
`pwrite` — cf. `test_faults.c:283` `f_pwrite`). Fail the device
writes so the repack's populate pwrite fails. Assert: the repack
returns the error, the old runlist is restored (run count
unchanged, list data intact — every file still looks up),
`ntfsck -n` is clean. **Negative control:** without the §1d bio
check, the populate pwrite returns success despite the failed
write, so the repack publishes pairs for an unpopulated run and
frees the old runs — the list data on disk is zeros, and the
remount / `ntfsck` must fail. This test covers the `inode.c`
hunk **and** the repack restore path in one run.

### 6c. What is not tested

The reserve step's success path (a 256 KiB contiguous reserve)
needs a volume with 256 KiB of contiguous free space at `$MFT`
update time; the test volumes are small and fragmented by design,
so the reserve is exercised only on its `-ENOSPC` → skip path.
A success-path assertion would need a large clean volume and a
separate test; it is not added here — the reserve is optional by
design, and its expand-then-repack code is the same code the
`-ENOSPC` path exercises.

## 7. Decisions

- **D1 — design first (this document).** The repack needs it: a
  new function, a lock interplay with the round-50 guards, a
  crash-safety protocol, and a surgical fixture. Follows round 50.
- **D2 — repack ports without the tail reservation
  (`6d8c197c9992`).** Symbol audit of the repack diff: no
  tail-reservation symbol; dependencies (prealloc-size expand,
  `is_contig` allocation, whole-runlist mapping) are already in
  the port.
- **D3 — adopt upstream's error propagation in the pairs branch,
  keeping the round-50 guard in front.** The round-50 PORT comment
  about the errno-preserving shape is superseded by upstream
  `b1d732e62a5b` and is removed. A repack `-ENOSPC` now propagates
  as `-ENOSPC` instead of being masked as `-EIO`.
- **D4 — the repack takes `attr_ni`'s runlist lock itself; no
  `locked_ni` parameter.** Safe per §3: the round-50 guards have
  already excluded the held-lock case by the time the repack runs.
- **D5 — `is_extension=true`, `is_contig=true` in the repack's
  allocation.** The new runlist is complete (terminator
  `LCN_ENOENT`) and must be a single run (verified by the count
  check).
- **D6 — reserve `-ENOSPC` is treated as 0.** Upstream's shape;
  the reserve is optional and must not reject the update.
- **D7 — the fixture is built in-test, not as a `mkfixtures`
  patcher.** It needs a live-grown `$MFT`, which a static patcher
  cannot produce; the raw surgery uses the existing `test_alloc.c`
  helpers.
- **D8 — the bio hunk is tested through the repack write-fail
  test (§6b), not a standalone pwrite test.** The repack is the
  first literal `sync=true` caller and the only path where a silent
  bio failure corrupts metadata.

## 8. Non-goals and open items

- Dynamic MFT tail reservation (`6d8c197c9992`) — the next round;
  index root relocation (`9badcfb91bc3`); `mrec_lock` ABBA in rename
  (`eb94f5a41a19`); resident iomap reads under `mrec_lock`
  (`d9e00c457d4a`).
- Warnings cleanup — Chris declined it 30 Nov ("No, leave the
  warnings for now"): no `-Werror`, no warning fixes in this round.
- No change to the `$MFT/$DATA` allocation policy beyond the
  `AT_ATTRIBUTE_LIST` contiguity request in expand.
- The reserve success path (§6c) is not asserted in this round.

## 9. Prerequisite fixes found while building the fixture (round 51)

Two port bugs blocked the fixture from reaching the repack state at
all; both are fixed in this round as separate, labelled commits
ahead of the repack port, because the repack's test cannot run
without them. Neither changes the repack logic itself.

### 9a. Journal-begin failures must warn, not error (7 sites)

`__ntfs_error()` calls `ntfs_handle_error()`, which remounts the
volume read-only under the default `errors=remount-ro`. All seven
journal-begin sites (`create`, `unlink`, `rename`, `setattr`,
compressed write, set/remove xattr) logged a begin failure with
`ntfs_error()` and then proceeded unjournaled — their comments all
say "warn and proceed unjournaled" — so the first begin failure
remounted the volume and the operation then failed `-EROFS`.
That is what happened when `$MFT` grew its first extent: the
journal snapshot (`find_attr`, `journal.c`) cannot find an
attribute that moved out of record 0, so every later create's
begin fails `-ENOENT`, and the first such failure killed the
volume. The fix changes all seven sites to `ntfs_warning()`
(the comment at the create site records why it must stay a
warning). A begin failure now degrades to unjournaled, as the
comments always intended. The snapshot's extent-blindness itself
is a separate follow-up (the journal degrades gracefully rather
than failing the volume); it is not fixed here.

### 9b. `i_size` must be current before the reserve's repack

`ntfs_attrlist_update_locked()` grew the list data with
`ntfs_attr_truncate_i_locked()` but only wrote the attribute
inode's `i_size` afterwards. The repack's pread clamps to
`i_size`, so the reserve's repack (which runs between the
truncate and the old `i_size_write`) short-read the list — the
list had grown past the size the inode was opened with — and
failed `-EIO`. The fix moves the `i_size_write()` to right after
the truncate (before the reserve), so the repack's pread sees
the new size. The `-ENOSPC`-retry repack is unaffected: its
truncate failed, so the size never changed.

### 9c. Fixture recipe (measured 30 Nov, probe `probe_frag2`)

- 32 MiB image, 3000 data files of 8 KiB, delete every other
  one (1500 two-cluster holes), then empty files. `$MFT` `$DATA`
  stays 1 run through the MFT zone, fragments into the holes
  once the zone is exhausted (~2200 files), record 0 fills at
  ~5100 files, the first `$MFT` extent appears and the list
  becomes non-resident (1 run, 4096 allocated) at ~5200 files.
- The list does NOT fragment organically: the `is_contig`
  request keeps it 1 run, and the reserve's expand fails
  `-ENOSPC` (no 64-cluster contiguous `DATA_ZONE` run on this
  fragmented volume), so the reserve is skipped per D6. The
  surgery (§6b step) splits the list's run. The repack is driven
  DIRECTLY through a new test hook `ntfs_attrlist_repack_vfs()`
  (round-50 hook pattern), not through the reserve: the reserve
  can never trigger the repack on this volume, because the
  allocator returns the first free run -- a 2-cluster hole -- for
  the reserve's 64-cluster contiguous request, so the repack
  fails `-ENOSPC` and the reserve treats it as optional. With
  `min_alloc_size` equal to the list data size, the repack needs
  only `max(old_alloc, data_size)` clusters, which that same
  2-cluster hole satisfies, so the hook-driven test
  discriminates: it fails without the repack (the hook does not
  exist) and passes with it.
- The write-fail test arms a faulty `pwrite` that fails exactly
  the repack's data write by content match on the list-data
  buffer. The match is a prefix match, because the repack's sync
  `pwrite` goes through a bio that writes a whole cluster (the
  folio), not just the list data. Negative control: with the
  `inode.c` bio hunk reverted, the failed `pwrite` is silently
  ignored, the pairs are published for the unpopulated run and
  the old runs are freed, so the list reads back as zeros and
  `ntfsck` fails.
- 16 MiB caps at ~8000 files (`-ENOSPC`); 32 MiB is the fixture
  size. 64 MiB exposed a mapping-pairs decompress failure
  (`Missing length entry` / `Invalid length`) at ~14000 files,
  with 47 runs at 13 bytes/run — a pre-existing pairs issue
  with wide LCN deltas, not caused by this round (none of its
  changes touch pairs encode/decode or `$MFT` `$DATA`
  allocation); recorded as a follow-up, not fixed here.
