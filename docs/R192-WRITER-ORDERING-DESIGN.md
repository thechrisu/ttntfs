# Background-writer content-before-bitmap ordering — design

Round-192 follow-up (2), part 1. Round 196.

## 0. Summary

Round 192 measured the leak: an aborted allocating transaction sets
bitmap bits in memory during the operation itself, and the background
writer flushes them to disk ~1 s later, ahead of the content they
describe. A crash in that window leaves the bits durable while the
content never landed; replay does not clear them, so they survive
replay, remounts, and clean unmounts. The leak is bounded (1 `$MFT`
record + 1 cluster per aborted allocating op) and non-destructive
(bits only ever over-claim), and round 192 accepted it as a
crash-window space leak.

This design files the partial fix: apply the ordering
`pagecache_sync_sb` already uses — content mappings first, `$MFT`
(inode 0) mappings second, newest first — to the background writer's
periodic pass, so bitmap folios can only reach disk after the content
folios they describe. It shrinks the window; it cannot close it, for
three independent reasons (§4). It is the cheaper of the two round-192
designs and the right first step; the durable fix is the abort-undo
design in `docs/R192-ABORT-UNDO-DESIGN.md`, which depends on one
sub-step filed here (§6).

A measurement caveat up front: every number in round 192 predates
round 194, which gave the EA class an op-end force-write (the layout
now lands at op-end when extents grew). The leak shape on the live
head needs re-measurement before either design is implemented (§6,
step 0). In particular the force-write does not flush bitmap folios,
so the post-194 EA path has a mirror-image window — layout durable,
bits still in memory — whose crash outcome is under-claim, not
over-claim (§5).

## 1. The gap, measured (round 192)

Fixture: the round-185 base image (`tmp/r185a-48781-base.img`,
32 MiB), stripped pair-less 1536-byte `$EA` on e00000/e00001
(`~/workspace/ttntfs-work/probe_r192a.c`). All numbers from
`REPORT.md` round 192.

- The bits are set in memory **during** the `ea_set` call itself:
  live-bitmap snapshots after-EA and after-sleep are identical
  (the full 37 + 2 bits). The background writer only makes them
  durable ~1 s later.
- Stage A (EA #1, immediate discard): zero bitmap diffs on disk.
- Stage Asleep (EA #1, 2 s sleep, discard): `$MFT:$BITMAP` bits 16
  and 6348 SET; volume `$Bitmap` 37 bits SET (clusters 1134–1199
  plus 5440, 5441, 5444, 5445). Record 16 on disk still only `$SI`;
  no `$EA` value cluster anywhere on disk; on-disk record 0
  unchanged (resident list 128).
- Stage B (EA #1 + EA #2 + 1 create, fast discard, ~103 ms): zero
  bitmap diffs; on-disk record 0 now non-resident 160 (the create's
  begin force-write landed the layout). The force-write does not
  flush bitmaps, and the run was too fast for background writeback.
- Stage C (EA #1 + EA #2 + 1 create + sync + clean unmount): all
  bits on disk, full owner scan finds zero unreferenced bits,
  ntfsprogs-plus ntfsck CLEAN. Not observable after a clean unmount.
- Stage BSleep (EA #1 + EA #2 + 2 s sleep + 20 creates, discard):
  full leak on disk — `$MFT` bits 16, 6348, 6353; volume 38 bits.
- Replay succeeds (err 0, EA lost −61 by design) but does **not**
  clear the leaked bits — it only SETS the creates' bits. The
  leaked bits survive replay, remounts, and clean unmounts.
- Resolved: the 32 clusters 1135–1196 are the deliberate G30 reserve
  (round 85; round 193 has since shrunk the first call to 8 KiB) —
  owned by the list, not leaked. The **true leak per aborted EA op
  is 1 `$MFT` record + 1 value cluster** (6348/1199, 6353/1203),
  unowned post-replay.

## 2. The two write paths today

### 2.1 The background writer — no ordering

`writer_main` (`platform/pagecache/pagecache.c:1215`): ticks every
200 ms (`WRITER_TICK_NS`), cutoff = now − 1000 ms
(`NTFS_WRITEBACK_INTERVAL_MS`, `platform/include/ntfsport/config.h:22`),
one forward pass over the dirty registry in insertion order:

```c
for_each_dirty_mapping(NULL, false, false, writer_pass_fn, &cutoff);
```

`writer_pass_fn` (`pagecache.c:1163`) calls
`write_range(m, 0, (pgoff_t)-1, cutoff, NULL)`, which writes only
folios dirtied before the cutoff (`collect_dirty`, `pagecache.c:681`).
There is no ordering between mappings: whichever mapping the walk
reaches first flushes first, and a bitmap folio dirtied at T flushes
on the first tick after T + 1000 ms whether or not the content folio
it describes has flushed. The walk is global (`sb == NULL` — every
mounted volume) and holds `registry_lock` once per mapping.

### 2.2 The sync path — content first, inode 0 last

`pagecache_sync_sb` (`pagecache.c:1271`) does two passes:

```c
err = for_each_dirty_mapping(sb, false, false, sync_fn, &first);  /* non-inode-0, forward */
e   = for_each_dirty_mapping(sb, true,  true,  sync_fn, &last);   /* inode-0, reverse, prune */
```

`mapping_syncs_last` (`pagecache.c:1202`) selects mappings whose
host inode has `i_ino == 0` — `$MFT/$DATA` and its attribute
inodes, including `$MFT:$BITMAP`, which the driver gives `i_ino` 0
as well. The comment at `pagecache.c:1184` states the rationale:
a bitmap written without its `$MFT` record leaks space (chkdsk
reclaims it — safe); an `$MFT` record written without its bitmap
bit lets the next allocation reuse live clusters/records
(dangerous). So inode-0 mappings go in a second pass, newest
first, which puts `$MFT:$BITMAP` (created after `$MFT/$DATA`)
before the `$MFT` data itself. Note that `mft.c` writes `$MFT`
records synchronously through bios in `write_inode`; the ordering
covers the folios flushed by the cache (bitmaps, index allocations,
resident-attribute views, `$MFT` folios dirtied in place).

The volume `$Bitmap` is *not* inode 0 (it is record 6), so it
flushes in the first pass, with the other non-`$MFT` content.

## 3. The proposed change

Give `writer_main` the same two-pass shape as `pagecache_sync_sb`,
with the same predicate and the same pass structure, but adapted to
the writer's contract:

- Pass 1: forward walk over dirty mappings, `mapping_syncs_last`
  false — file data, index blocks, the volume `$Bitmap`, the
  `$EA` value clusters — with the shared cutoff.
- Pass 2: reverse walk over dirty mappings, `mapping_syncs_last`
  true — `$MFT/$DATA`, `$MFT:$BITMAP` and the other inode-0
  mappings, newest first — with the same cutoff.
- Do **not** prune: the writer never waits (`write_range` starts
  writeback but does not wait), so "clean" would not yet mean
  "nothing in flight" — the existing comment at `pagecache.c:1228`
  already records this. The sync path's second pass prunes because
  it waits; the writer's must not.
- Share the predicate: `mapping_syncs_last` and the pass structure
  must be one implementation used by both paths. Any divergence
  between the sync ordering and the writer ordering is a future bug
  source — the two paths must not be allowed to drift apart
  silently.

Concretely this is a change to `writer_main` plus a small
refactor of `sync_fn`/`writer_pass_fn` into a shared
per-mapping callback; no new data structures, no new log opcodes,
no journal changes.

## 4. What it fixes, and what it cannot fix

### 4.1 Fixes (narrows the window)

- The **value-cluster half** of the leak: a `$EA` value cluster
  (a non-inode-0 mapping) flushes in pass 1, the volume
  `$Bitmap` folio carrying its bit flushes in pass 1 too — but
  *after* it in registry order only if the registry happens to
  list it later. This is the first hole: within a pass the order
  is still registry insertion order, not dependency order. The
  two-pass shape guarantees cross-pass ordering only. The value
  cluster's folio is dirtied by the `pwrite` before the bitmap
  folio is dirtied by the allocator in the same op, so insertion
  order usually puts content first — usually, not always, and not
  by construction. A folio re-dirtied later re-enters the registry
  at the tail, which can invert the order.
- In the common case the window shrinks from "~1 s after the op,
  bits may land before content" to "bits may land before content
  only when the content folio was dirtied after the cutoff, or
  when registry order inverts within a pass".

### 4.2 Cannot fix

(a) **The `$MFT`-record half.** The `$MFT:$BITMAP` bit for a
newly allocated record (6348) and the extent record's own folio
are *both* inode-0 mappings; newest-first puts the bitmap
first — deliberately, per the sync comment's rationale
(record-without-bitmap is the dangerous direction). The two-pass
shape therefore preserves the leak direction for the `$MFT`
record half: the bit can still land before the record content.
Closing that half would need the opposite order inside inode 0
(record content before its bitmap bit), which contradicts the
sync rationale and would trade the leak for the reuse hazard.
A per-folio dependency order (content folio before the bitmap
folio that describes it) is the only ordering that closes both
halves — that is a different design (folio dependency tracking),
not this one.

(b) **The cutoff race.** The writer only flushes folios older
than the cutoff. A content folio dirtied *after* the cutoff
(e.g. a late `pwrite` in the same op, or a re-dirty) can still
lag a bitmap folio dirtied *before* it. The ordering is per
pass, not per folio age; the window narrows to roughly one
interval but never closes.

(c) **The force-write path.** `ntfs_journal_sync_mft_list_layout`
(`core/vfs/journal.c:9897`) flushes only the list data pages +
record 0 + the bdev mapping (`sync_blockdev`, which flushes
only the bdev's own mapping, not filesystem inode mappings).
It does not touch the `$MFT:$BITMAP` or volume `$Bitmap`
folios at all. Round 192 stage B measured the mirror image:
layout force-written, bitmaps lagging — a transient
under-claim that self-heals ~1 s later *if the volume stays
up*. The writer ordering does nothing for this path; a crash
between the force-write and the bitmap flush leaves referenced
allocations with clear bits on disk (§5).

(d) **Scope.** The writer is shared platform code; the change
touches every dirty mapping on every mounted volume, not just
the bitmaps. The two walks per tick double the registry walk
cost (and the per-mapping lock dance) on every 200 ms tick;
the reclaim pass is unaffected. The cost is small — the common
tick only walks dirty mappings — but it is paid by all
filesystems in the port, and any ordering regression (e.g. a
deadlock from the reverse walk's cursor handling — see the
cursor/pos discipline in `for_each_dirty_mapping`,
`pagecache.c:1066`) is a platform-wide regression, not an NTFS
one.

## 5. The mirror image: under-claim after a force-write

Round 192 stage B (pre-round-194 tree) showed the two `Cluster
bitmap` lines in the *opposite* direction: the force-write landed
the new layout (record 0 non-resident, runs covering the grown
`$MFT`, list referencing the new extent record) while the bitmap
folios had not flushed yet, so the computed bitmap has bits the
disk lacks. Round 192 called this transient because the bitmaps
flush ~1 s later — but that is only true if the volume stays up.
A crash in that window leaves referenced allocations with clear
bits on disk, and nothing re-sets them: replay only redoes bits
that were journaled, and the EA path's bits were never staged.
On the next mount the allocator, loading the on-disk bitmaps,
sees the record/cluster as free while a live `$ATTRIBUTE_LIST`
references it — a reuse hazard, strictly worse than the leak
(over-claim is safe; under-claim risks live corruption).

Round 194 makes this window matter more, not less: the EA op-end
force-write now lands the layout at op-end on every extent-growing
EA op, so the under-claim window opens on a routine path, not
only on the create-begin flag path. The window is ~1 s per op
(the writer flushes the bits soon after), and it closes on a
clean unmount (`pagecache_sync_sb` flushes everything), but it
is a real crash window on the live head and it has not been
re-measured post-194.

This is why §6 puts the bitmap-flush step first: flushing the
two bitmap folios *after* the layout in the force-write paths
closes the under-claim window, and it is a prerequisite for the
abort-undo design's forget step
(`docs/R192-ABORT-UNDO-DESIGN.md` §3.4).

## 6. Recommended sequencing

**Step 0 — re-measure on the live head (first).** Re-run the
round-192 probe (`probe_r192a.c`, round-185 base) against the
live head and measure both directions: (i) the over-claim leak
(bits flushed by the writer before the next begin — is the
window still ~1 s, and does the EA op-end force-write change
the shape?); (ii) the under-claim window (crash cut immediately
after the EA op-end force-write — are the bitmap bits on disk?
what does ntfsprogs-plus ntfsck say?). Do not implement either
design on round-192 numbers alone: they predate round 194.

**Step 1 — bitmap-flush-after-layout in the force-write paths
(the small, standalone improvement).** In
`ntfs_journal_sync_mft_list_layout` and in the EA op-end
force-write (`core/ntfs/ea.c`, after
`ntfs_setxattr_force_write_extent`), flush the `$MFT:$BITMAP`
and volume `$Bitmap` mappings (`filemap_write_and_wait` on
`vol->mftbmp_ino` / `vol->lcnbmp_ino`) *after* the layout
records. This closes the under-claim window: after any
force-write, layout and bits are durable together, and the bits
are owned (the layout references the allocations). It is safe
in the over-claim direction only — it writes the current
in-memory bitmap state, which can only over-claim — and it is
best-effort like the rest of the force-write (a failure leaves
`mft_ext_unjournaled` set for the next begin to retry). Pin
with a crash-cut test: cut immediately after the EA op, assert
the on-disk bitmaps carry the new bits *and* the layout, then
replay clean. This step is a prerequisite for the abort-undo
forget (§3.4 of the abort-undo design) and can land on its own.

**Step 2 — the writer two-pass (this design).** Implement §3,
with a test that pins the ordering: drive the round-192 fixture,
sleep past the cutoff, and assert the on-disk order (content
folios durable before the bitmap folios that describe them) across
the writer's passes. The test needs a cut *between* the passes
to discriminate — a single post-sleep assertion is not enough;
the probe must observe the disk state after pass 1 and before
pass 2, or the test is vacuous. Negative control: the old
single-pass writer must fail the ordering pin.

**Step 3 — abort-undo.** Only after steps 0–2 land. See
`docs/R192-ABORT-UNDO-DESIGN.md`.

## 7. Scope estimate

- Step 0 (re-measurement): 1 round (probe + evidence, no driver
  change).
- Step 1 (bitmap-flush-after-layout): 1 round (driver + crash-cut
  test + negative control).
- Step 2 (writer two-pass): 1 round (platform change + ordering
  test + negative control), plus gate/CI. The platform-wide
  blast radius is the risk — the test must cover the writer's
  normal paths (reclaim, G69 teardown, multi-volume) as well as
  the new ordering.

Total for this design: ~3 rounds. The abort-undo design is a
further 3–4 rounds after that, and it reuses step 1.

## 8. What is deliberately not built

- Per-folio dependency tracking (which content folio each bitmap
  folio describes). That closes both halves (§4.2a) but is a new
  subsystem in the pagecache — it belongs in the abort-undo
  design's ledger, not here.
- Changing the sync path's order (bitmap before `$MFT` data
  within inode 0). The sync rationale stands: record-without-bitmap
  is the dangerous direction.
- A writer-side prune or wait. The writer's no-wait contract is
  load-bearing (see the comment at `pagecache.c:1228`).
