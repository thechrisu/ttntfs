# F23 — Index-allocation spill journaling (round 63)

Sweep item 23 (section F, journal follow-ups): round 53's dirty-volume
proof leg C was 3 files not 5 because the spill create's allocation-block
creation is still unjournaled.

Status: design only. Code not yet written.

## 1. The defect

Round 53's proof leg C (`test_dirty_volume_redo_applies`,
core/tests/test_mount.c) creates a directory `sub` and then files in it.
Measured layout (DIRTY-VOLUME-DESIGN.md §2.2): record 27 is `sub` — its
$INDEX_ROOT $I30 is EMPTY (END entry only) with an $INDEX_ALLOCATION $I30
+ $BITMAP $I30, all 5 entries in the allocation block (vcn 0, lcn 233).
The $INDEX_ROOT holds ~3 entries before spilling; the 4th create triggers
the spill. c5 commits (allocation already exists). So leg C is 3 files,
not 5: mkdir ✓, c1–c3 ✓, c4 (the spill create) still fails replay
("index block fails validation").

The spill mechanism (core/ntfs/index.c): `ntfs_ie_add` → root full →
`ntfs_ir_make_space` → `ntfs_ir_truncate` returns -ENOSPC →
`ntfs_ir_reparent`:

1. If SMALL_INDEX, `ntfs_ia_add` — `ntfs_ibm_add` creates AT_BITMAP $I30
   (resident, 8 zero bytes) if absent, `ntfs_attr_add` creates
   AT_INDEX_ALLOCATION $I30 (0 size), `ntfs_ia_open`.
2. `ntfs_ibm_get_free` allocates a block VCN and sets its bit via
   `ntfs_ibm_set` (`ntfs_ibm_modify`: pread byte, OR bit, pwrite).
3. `ntfs_ir_to_ib` copies all root entries incl. END into a new
   in-memory block (`ntfs_ib_alloc`: kvzalloc, magic INDX, usa_ofs/count,
   USN 1, lsn = 0, vcn, entries_offset, index_length 0, allocated_size,
   flags).
4. `ntfs_ib_write` pwrites the block to the $INDEX_ALLOCATION $DATA
   (extends the attribute, allocating clusters).
5. `ntfs_ir_nill` + root rewrite — root truncated to just the END entry
   with NODE flag, LARGE_INDEX, vcn set, via
   `ntfs_resident_attr_value_resize`.

Then `ntfs_ie_add` retries (returns -EAGAIN) and inserts the new entry
into the block. A block split during the spill create is impossible (root
holds ~3–9 entries max; the 4 KiB block starts nearly empty), so the new
entry is always in block vcn 0.

## 2. Why replay fails

The spill's `ntfs_ib_write` happens while the transaction is open, so the
WAL gate defers the device write; the snapshot is taken milliseconds after
the creates, before writeback, so the block's clusters (lcn 233) still
hold zeros in the snapshot file. The replay's AddIndexEntryAllocation
reads the block via attr_io, `check_index_buffer` requires INDX magic →
"index block fails validation" (logfile_replay.c:1566).

Only the AddIndexEntryAllocation record is staged today. The allocation
block itself is never journaled. The $INDEX_ROOT shrink, the
$INDEX_ALLOCATION + $BITMAP attribute creations, and the $MFT:$BITMAP bits
for the block's clusters are likewise unjournaled.

## 3. What replay already supports

`LOP_UpdateNonresidentValue` lays down a whole fresh index block —
measured 2026-09-17 on a real Windows 10 crash capture, the block at
attr 0x68 vcn 8 was all zeros on disk and an UpdateNonresidentValue of
2000 bytes laid down its INDX header. The handler
(logfile_replay.c ~1480–1560) reads `max(dlen, bytes_per_index)` via
attr_io, memcpys dlen bytes at buf+roff, and re-protects with
`lfs_fixup_pre_write` if the result is INDX. The staged bytes must be the
DEPROTECTED form (the replay re-protects); `icx->ib` in the staging path
is the deprotected in-memory block, so this holds.

The writer has NO UpdateNonresidentValue emitter (writer APIs are only:
init_record, deallocate_record, create_attr, add_index_root,
add_index_allocation, delete_attr, delete_index_root, update_resident,
update_filename_root, set_bitmap, set_attr_sizes, update_mapping_pairs,
commit, abort) — a new `ntfs_log_txn_update_nonresident` writer is
needed. `txn_add` takes explicit redo + undo payloads.

## 4. The fix: stage the spill as five records, Add subsumed

For the spill create, stage in order:

1. **UpdateResidentValue on the whole $INDEX_ROOT value** (old = pre-spill
   value captured by a snapshot before the add, new = current value;
   old/new lengths differ so the replay's resize path handles the shrink).
   Must come BEFORE CreateAttribute(IA): the IA attr's roff in the
   post-spill record lies inside the old larger root.
2. **CreateAttribute($INDEX_ALLOCATION)** via `stage_create_attr` (final
   attr record bytes incl. sizes + pairs; the replay's CreateAttribute
   inserts at roff, bumps bytes_in_use and next_attr_id, does not validate
   pairs against $Bitmap).
3. **CreateAttribute($BITMAP $I30)** via `stage_create_attr` (final bytes,
   bit 0 set).
4. **SetBits ($MFT:$BITMAP)** for the IA $DATA's new clusters (mirror
   `stage_mft_extension_bitmap`; the IA attr was empty before, so all its
   runs are new; reuse `stage_bitmap_range_txn`). The replay validates
   that the page's pre-state is zeros (`lco` empty check) — true here,
   since the allocation is fresh.
5. **UpdateNonresidentValue** carrying the block bytes as they are at
   stage time — INCLUDING the new entry — for the used portion only:
   `IB_INDEX_HEADER (0x18) + index_length` bytes (matching the observed
   Windows behaviour: 2000 bytes for a partially-filled block, not the
   full 4096). The tail beyond the used portion is zeros in the live
   block (kvzalloc) and stays zeros on replay. undo_op = LOP_Noop,
   undo NULL/0 (the pre-image is unrecoverable — written before staging —
   and irrelevant: the paired SetBits undo + CreateAttribute undo free
   the clusters).
   **The staging code must also set the IA attribute's
   `BYTES_PER_INDEX` in the writer's open-attribute entry
   (`ntfs_log_writer_set_bytes_per_index`, the volume's index block
   size) when it opens the attribute.** The replay handler reads
   `max(dlen, bytes_per_index)` and re-protects that many bytes with
   the update sequence array; the USA spans the whole block, so with
   the field at 0 (the writer never set it — no writer op staged an
   UpdateNonresidentValue before) the handler reads only dlen bytes
   and `lfs_fixup_pre_write` fails `(usa_count-1)*512 != dlen`, so
   replay refuses the whole log with "cannot re-protect index
   block" (found in leg-C diagnosis, round 63). Windows sets the
   field in its Open records, which is how its 2000-byte record
   replayed. The field is a property of the attribute, so it stays
   set on the shared (round 53 dedup) oatbl entry for later Adds;
   the Add handler does not need it (its byte count comes from
   `lcns * cluster_size` = the full block).
6. **No AddIndexEntryAllocation.** The block record subsumes the Add:
   this port stages AFTER the mutation (the block bytes at stage time
   already include the new entry), whereas Windows logs the block write
   BEFORE the insert and therefore still logs an Add. Staging both
   would double-insert. The design deliberately stages the final block
   bytes and omits the Add for the spill create.

### 4.1 Why this order is load-bearing

- The replay resolves an open attribute's runs FROM THE OVERLAY RECORD
  (`oa_load` / `oa_load_extent` — the oatbl entry carries only type, file
  ref and name; the runs come from the record). The on-disk dir record
  does NOT have the $INDEX_ALLOCATION attribute, so the CreateAttribute(IA)
  redo MUST precede any record that needs `oa_load(IA)` — the
  UpdateNonresidentValue and (were it staged) the Add. The order above
  satisfies this; `oa_invalidate_mft` after CreateAttribute makes the
  overlay re-read.
- The UpdateResidentValue(root) comes first because the IA attr's staged
  roff is only valid once the root has shrunk: in the snapshot record the
  root is still large, and the IA offset lies inside it.
- The SetBits (step 4) targets $MFT:$BITMAP ($Bitmap:$DATA), independent
  of the dir record; it can sit anywhere after the IA attr exists in the
  staging order, but placing it before the block record keeps the
  allocation described before the block that uses it.

### 4.2 Detection and snapshot

`ntfs_journal_create_index` has exactly one caller (namei.c:842 in
`__ntfs_create`; the namei.c:1365 `ntfs_index_add_filename` is in a
different function that does not journal). Begin (line 387) runs before
the add (line 824), so a new snapshot function
(e.g. `ntfs_journal_create_snapshot_index_root`) called from
`__ntfs_create` just before `ntfs_index_add_filename` can copy the
parent's $INDEX_ROOT value bytes + record whether $INDEX_ALLOCATION
exists, into new fields on `struct ntfs_journal_txn` (which already holds
snap_data/snap_bmp + snap_ok + reparse_mft_no; freed via
free_mft_snapshots on abort at journal.c:647 and commit at:719).

- Only snapshot when the parent has no IA (the only case a spill can
  occur); if the snapshot fails, abort the transaction (proceed
  unjournaled) rather than journal a half-described spill.
- At stage time, spill staging runs only when snapshot taken AND IA
  present now (covers the case where the root grew within the record
  instead of spilling).
- The parent dir's mrec_lock is held through the whole create, so no
  concurrent mutation of the parent record is possible.
- The spill staging lives inside `stage_index_entry_allocation`'s
  allocation branch, after the ctx lookup succeeds (icx->ib is the block,
  icx->entry the new entry) and after the IA attr is opened (the
  UpdateNonresidentValue needs the same target_attr). Guard: the new
  entry must be in block vcn 0 (assert; if not, -ENOENT → abort to
  unjournaled — a spill create's entry is always in block 0).
- The snapshot call is folded through `journal_stage` (namei.c:255):
  -ENOENT aborts the transaction and the create proceeds unjournaled,
  exactly as the existing staging sites do. Any other error fails the
  create, as before.

### 4.3 Undo order (reverse LSN)

UpdateNonresidentValue undo (Noop — bytes stay in freed clusters,
harmless), SetBits undo (clears bits), CreateAttribute undos
(DeleteAttribute IA + BITMAP), UpdateResidentValue undo (restores old
root value; room exists because the IA/BITMAP attrs were just deleted).

### 4.4 Second replay

- MFT ops (CreateAttribute IA/BITMAP, UpdateResidentValue root) are
  skipped on second replay via the parent record's MR_LSN (commit stamps
  parent_mrec with last_lsn; replay's `lsn_already_applied`).
- UpdateNonresidentValue has no LSN skip check: on second replay it
  re-lays the identical block bytes — final state identical, not a clean
  no-op but correct.
- SetBits is idempotent.
- The post-spill create (c5)'s Add is unaffected: after the spill's
  UpdateNonresidentValue re-lays the block (LSN 0, with the spill's
  entry), c5's Add applies (block LSN 0 < c5's LSN), inserts and stamps.
  Replay is in LSN order, so this holds on both passes.

## 5. Barriers (round 62 follow-up)

Round 62's enumeration table says: any future transaction class with a
data-before-commit dependency must get the same flush-before-commit
barrier at its commit point. The spill needs NO new barrier: the block
bytes are IN the log (the UpdateNonresidentValue redo carries them), so
the commit does not rely on the `ntfs_ib_write` pwrite having reached
disk — unlike the round-62 sites, where the $SDS bytes and compressed
clusters were NOT in the log. The dirty-page entry registered by the
UpdateNonresidentValue staging covers the checkpoint/wrap ordering
through the standard mechanism.

## 6. Scope boundary

Block splits (`ntfs_ib_split` creating a further block in an
ALREADY-EXISTING allocation) are a distinct gap, NOT this round: a split
needs different detection (a new block appeared during this create),
different accompanying records (IA $DATA growth — sizes/pairs, not
CreateAttribute; the index $BITMAP bit — resident UpdateResidentValue on
the $BITMAP value; the NODE entry in the parent block), and its own test.
The 5-file leg-C proof does not reach a split (c5 commits; splits need
~30+ entries per 4 KiB block). Fix the spill only; record splits as a
follow-up for the parent to queue.

## 7. Tests

- **Journal walk** (test_journal.c): extend the create walk for the
  spill create to assert the record sequence — UpdateResidentValue(root),
  CreateAttribute(IA), CreateAttribute(BITMAP), SetBits(IA clusters),
  UpdateNonresidentValue(block), NO AddIndexEntryAllocation — plus a
  payload check that the staged block bytes equal the live block's used
  portion byte-for-byte.
- **Leg C to 5 files** (test_mount.c `test_dirty_volume_redo_applies`):
  extend from 3 files to 5 (c4 = spill, c5 = post-spill). Assert j4, j5
  absent before replay (newest two, unflushed); after replay all 5
  present, ntfsck clean, second replay no-op.
- **Crash sweep** (test_crash.c, if it fits the existing sweep shape):
  cut points across a 5-create run, asserting all-old/all-new after
  replay + ntfsck clean. This is the gold standard for a journal fix
  (rounds 55/56 lesson: do not trust a design claim about replay until a
  test exercises it).
- **Negative control**: the pre-fix tree fails the leg-C test (c4 still
  fails replay) and the journal-walk test (no spill records staged);
  with the fix, all pass.

## 8. Composability

- Round 53 D1: replay does NOT clear VOLUME_IS_DIRTY — unchanged; the
  spill records are ordinary redo/undo records under the same commit.
- Round 55 segment list: the UpdateNonresidentValue targets the IA attr
  in the base record; no new segment is created (the IA attr lives in the
  parent's base record, not an extent).
- Round 56 resident-map fix: the $BITMAP $I30 is resident; its
  CreateAttribute stages final bytes — no runlist mapping of a resident
  attribute is involved.
- Round 58 abort cleanup: the spill records are staged through the same
  `txn_add` path, so their dirty-page entries are dropped at abort by the
  same staged-keys side table.
- Round 59 discard reorder: untouched (no discard path involvement).
- Round 60 EA flags: untouched (no xattr involvement).
- Round 61 (B7) first-torn-page truncation: untouched (reader wart).
- Round 62 (B8) barriers: no new barrier needed — §5.
