# Allocation tracking + journaled abort undo — design

Round-192 follow-up (2), part 2. Round 196.

## 0. Summary

Round 192 measured the leak: an aborted allocating transaction sets
bitmap bits in memory during the operation itself, and the background
writer flushes them to disk ~1 s later, ahead of the content they
describe. Replay does not clear them — it only ever *sets* bits —
so they survive replay, remounts, and clean unmounts. The leak is
bounded (1 `$MFT` record + 1 cluster per aborted allocating op)
and non-destructive (bits only ever over-claim), and round 192
accepted it as a crash-window space leak rather than land a half-fix.

This design files the durable general fix: record, per transaction,
every allocation the transaction makes, and journal an undo for
those allocations so replay can clear the bits even when the
transaction aborted before staging anything. It is a multi-round
redesign, not a one-round fix, and it has two hard parts that the
partial (writer-ordering) design does not:

1. **The undo must be conditional on the layout never having
   landed.** Replay's undo is unconditional. The live file still
   references its allocations in memory after the abort (the EA op
   *succeeded* live, unjournaled), so clearing the bits on the live
   path would let the allocator reuse them while the live file
   references them — live corruption (round 192's rejection).
   The undo may only run at replay, and only while the
   referencing layout is still not on disk. The design resolves
   this with a forget protocol tied to the force-write net (§3.4),
   not with a conditional undo record.
2. **The log must not accumulate one permanent ACTIVE transaction
   per aborted allocating op.** An appended-but-uncommitted
   transaction stays in the transaction table until it is
   forgotten; the forget must be ordered after the layout flush
   *and* after the bitmap flush (§3.4–3.5).

The writer-ordering design (`docs/R192-WRITER-ORDERING-DESIGN.md`)
is the cheaper first step and should land first: its step 1
(bitmap-flush-after-layout in the force-write paths) is a
prerequisite for the forget step here. This design's first
incremental step is the ledger alone, with no behaviour change
(§6).

A measurement caveat, as in the writer-ordering design: every
number in round 192 predates round 194, which gave the EA class
an op-end force-write. The leak shape on the live head needs
re-measurement before implementation (§6, step 0).

## 1. The gap, measured (round 192)

Same fixture and numbers as the writer-ordering design §1
(`probe_r192a.c`, round-185 base, stripped pair-less 1536-byte
`$EA`); the facts that matter here are the *log* facts:

- The bits are set in memory during `ea_set` (live-bitmap
  snapshots after-EA = after-sleep = the full 37 + 2 bits).
- The EA transaction aborts at the `$MFT` growth check
  (`stage_ea_mft_extension` returns `-EAGAIN`; round 195 pinned
  the site: growth check, `nstaged=0`, flag set). **Nothing is
  ever staged** — `nstaged=0` — so nothing is ever appended to
  the log for this transaction.
- `ntfs_log_txn_abort` (`core/logfile/logfile_write.c:2619`)
  frees the transaction-table entry and drops the dirty-page
  entries the transaction staged that no record referenced
  (sweep B4). Its comment is true: "Nothing was ever appended:
  staging was in memory only." Records live only in `t->stage`
  (`struct ntfs_log_txn`, `core/logfile/logfile_write.c:1505`)
  until `ntfs_log_txn_commit` walks the stage buffer and calls
  `txn_append_one` per record, then appends the single
  `CommitTransaction` record (`LOP_CommitTransaction`, 0x1a).
- Replay therefore has no trace of the aborted transaction at
  all: no redo, no undo, no transaction-table entry. The
  allocations exist only as dirty bitmap folios, which the
  background writer flushes. Post-replay ntfsck shows exactly
  the two `Cluster bitmap` lines (`Inode(6:80)`, `Inode(0:b0)`);
  the true leak per aborted EA op is 1 `$MFT` record + 1 value
  cluster (6348/1199, 6353/1203), unowned post-replay.
- The 32 clusters 1135–1196 are the deliberate G30 reserve
  (round 85; round 193 shrank the first call to 8 KiB) — owned
  by the list, not leaked.

The precedent for fixing an abort leak at abort time with
per-transaction tracking is sweep B4
(`docs/B4-ABORT-CLEANUP-DESIGN.md`): aborted transactions
leaked dirty-page entries because `ntfs_log_txn_abort` freed
only the table entry; the fix tracks staged keys per
transaction in the writer (`writer_note_staged`,
`writer_drop_unclaimed_staged`) and drops them at abort. This
design follows the same pattern — track at the operation, act
at abort — but the action here is a *log append*, not a
table drop, and that is what makes it a redesign rather than
a fix.

## 2. What replay already provides

No new log opcode is needed. The log already has the pair this
design needs:

- `LOP_SetBitsInNonresidentBitMap` (0x15) / redo: set bits.
- `LOP_ClearBitsInNonresidentBitMap` (0x16) / undo: clear bits.
- Replay applies undo records for transactions that are ACTIVE
  (never committed) at the end of analysis — that is the
  standard "roll back uncommitted work" path, and the
  SetBits/ClearBits pair is already exercised that way
  (`core/logfile/tests/test_logfile.c:924`, `1816`).
- Replay's redo skips a record whose target already carries the
  LSN or newer (`lsn_already_applied`, `logfile_replay.c`),
  so a SetBits redo for a bit the writer already flushed is a
  safe no-op.

What is missing is *getting the allocation records into the log
for a transaction that aborts before staging anything*. The
abort path today drops everything; the design changes the abort
path to append instead, for the allocation records only.

## 3. The proposed mechanism

### 3.1 The ledger: per-transaction allocation tracking

Each journaled-transaction carrier gains an allocation ledger —
a small list of what the transaction allocated, recorded as the
allocations happen:

- Entry: kind (`MFT record` | `cluster run`), identifier
  (record number | start LCN + length), and the bitmap that
  owns it (`$MFT:$BITMAP` | volume `$Bitmap`).
- Carriers: `ntfs_journal_txn_t` (create class,
  `core/vfs/journal.c:1240` area) and `struct ntfs_journal_ea`
  (`core/vfs/journal.c:18420`, which already carries the
  `$MFT`-extension snapshot scalars `mft_data_alloc/size`,
  `mft_bmp_alloc/size`, `mft_list_len` and the
  `mft_ext_nstaged` count). Later: the setattr / truncate /
  cwrite carriers, if they are found to allocate.
- Hook points — where bits are actually set:
  - `$MFT` record allocation: `ntfs_mft_record_alloc`
    (`core/ntfs/mft.c:2712`), which sets the `$MFT:$BITMAP`
    bit for the new record (and, when the allocation grows
    `$MFT`, the `$MFT $DATA` cluster bits).
  - Cluster allocation: the lcn allocator
    (`core/ntfs/lcnalloc.c`), which sets volume-`$Bitmap`
    bits via `ntfs_bitmap_set_bits_in_run`
    (`core/ntfs/bitmap.c:120`).
- Association: the allocator does not know the transaction.
  Two options. (a) Thread a ledger pointer through the
  allocator call sites — invasive, many call sites, and the
  allocator is also called from unjournaled paths (which must
  record nothing). (b) A vol-scoped "current ledger" pointer,
  set at transaction begin and cleared at finish/abort, read by
  the allocator hooks when non-NULL. The journaled classes
  already serialize begins under `log_txn_lock` (create begin
  takes it, `journal.c:1257`; EA begin/abort take and release
  it), so at most one journaled transaction is open per volume
  at a time and (b) is sound — provided the ledger is also
  cleared on every early-exit path, including begin failure.
  Recommend (b) first; fall back to (a) if a second concurrent
  journaled transaction class is ever introduced.
- Failure mode: ledger allocation failure (OOM) must degrade to
  exactly today's behaviour — flag set, no undo journaled —
  never to a wrong undo. The ledger is a `kmalloc`'d growable
  array; on allocation failure the carrier records
  `ledger_failed = true` and the abort path skips the append.

### 3.2 Variant 1 (eager): stage SetBits records as allocations happen

As each allocation lands, stage a record into `t->stage`: redo
`LOP_SetBitsInNonresidentBitMap`, undo
`LOP_ClearBitsInNonresidentBitMap`, targeting the bitmap
attribute with the run's LCNs. On commit these ride with the
transaction as normal. On abort, instead of dropping the stage
buffer, append the staged records as an ACTIVE transaction (no
`CommitTransaction` record) — see §3.3.

- Pro: covers aborts at any point, including mid-staging (a
  later stage site fails after some records were staged).
- Con: the allocator now stages log records — a new dependency
  from `core/ntfs` into the log writer, and staging can fail
  (`-ENOMEM` from `txn_stage`'s realloc) mid-allocation, which
  the allocator must handle by failing the allocation (not by
  silently proceeding unjournaled — that would reintroduce the
  leak silently).

### 3.3 Variant 2 (abort-time): build the records from the ledger at abort

At abort, if the ledger is non-empty, build the SetBits /
ClearBits pairs from the ledger entries and append them as an
ACTIVE transaction. No staging happens during the operation
itself.

- Pro: no allocator/log dependency during the op; the abort
  path is the only new code that touches the log.
- Con: covers only the abort-at-finish shape (the EA case:
  `nstaged=0`, abort at the growth check). An abort mid-staging
  — a later stage site fails after records were staged — would
  need the staged records *plus* the ledger records appended
  together; the staged buffer is dropped by `ntfs_log_txn_abort`
  today, so variant 2 must either keep the staged records too
  (converging on variant 1) or accept that mid-staging aborts
  are out of scope for the first cut.

Recommend variant 2 first (ledger + abort-time append), and
variant 1 only if a mid-staging abort case is found in the
sweep tail. The EA case — the only proven leaker — is exactly
the abort-at-finish shape.

### 3.4 The append-without-commit primitive, and the forget protocol

The abort path needs a new writer primitive:
`ntfs_log_txn_abort_append(t)` — append `t->stage` (variant 1)
or the ledger-built records (variant 2) to the log *without*
the `CommitTransaction` record, leaving the transaction ACTIVE
in the transaction table so the next replay rolls it back
(undo = ClearBits). This is the one genuinely new piece of log
machinery; everything else reuses existing ops and paths.

The forget protocol is what makes the unconditional undo safe.
An ACTIVE transaction whose undo clears bits is only correct
while the referencing layout is still not on disk. Once the
layout lands, the bits are owned and the undo must be gone:

- The compensating transaction's tid is recorded on the volume
  (small list under `log_txn_lock`, next to
  `mft_ext_unjournaled`).
- When the layout is force-written — the create-begin flag path
  (`ntfs_journal_sync_mft_list_layout`, `journal.c:9897`,
  called at `journal.c:1257` when `mft_ext_unjournaled` is
  set) or the EA op-end force-write (round 194, `ea.c`) — the
  force-write helper also appends `ForgetTransaction` for each
  recorded compensating tid, **ordered after** the layout flush.
  The flag is cleared at the same time, as today.
- If the force-write fails, the flag stays set *and* the tids
  stay recorded, for the next begin to retry — the same
  best-effort contract as the flag itself (round 76).
- The unmount path must do the same: a clean unmount syncs the
  volume, which lands the layout; if the compensating tids are
  not forgotten there, the *next* mount's replay would see an
  ACTIVE transaction and clear bits for allocations that are now
  owned — live corruption. The forget-on-unmount is a required
  sub-step, not an optimisation.

### 3.5 The forget needs the bitmap flush first

There is an ordering trap inside §3.4. The force-write flushes
the layout but not the bitmap folios (§5 of the writer-ordering
design): after the force-write, the layout is durable but the
bits are still only in memory. If the forget is appended at
that point and the volume then crashes before the writer flushes
the bitmaps, replay sees no compensating transaction (it was
forgotten) and no SetBits records for the EA's bits — the
under-claim window: referenced allocations with clear bits on
disk, and nothing re-sets them.

So the forget step must flush the bitmap mappings
(`filemap_write_and_wait` on `vol->mftbmp_ino` /
`vol->lcnbmp_ino`) *before* appending `Forget`, in the same
order as the layout flush: layout first, bitmaps second, forget
last. This is exactly the writer-ordering design's step 1
(bitmap-flush-after-layout), and it is a prerequisite for this
design — do not implement the forget before step 1 lands. Note
the symmetry: while the compensating transaction is
*unforgotten*, its SetBits redo actually *repairs* the
under-claim at replay (replay redoes the bits), so the
under-claim window only opens after the forget — which is why
the forget must wait for the bitmap flush.

### 3.6 What replay does with the compensating transaction

- Crash before any force-write: replay sees the ACTIVE
  compensating transaction, applies its undo (ClearBits) —
  correct, because the layout never landed and nothing
  references the allocations. The bits are cleared; the space
  is reclaimable; ntfsck is clean.
- Crash after the force-write + bitmap flush + forget: replay
  sees no compensating transaction; the bits are on disk and
  owned. Correct.
- Crash between the force-write and the forget: replay sees
  the ACTIVE transaction and clears the bits — but the layout
  is already durable, so the bits are owned. **Wrong.** This
  is the residual window of the forget protocol: it is bounded
  by the gap between the layout flush and the Forget append,
  which is two log appends with no crash-relevant work between
  them — but a crash can still land there, and the log has no
  atomic "flush + forget" primitive. The mitigation is to make
  the gap as small as possible (forget immediately after the
  bitmap flush returns, in the same helper, under the same
  lock) and to accept the residual as vanishingly small but
  non-zero. Record it honestly: this design shrinks the leak
  window from "~1 s, every aborted allocating op" to "the
  microseconds between two log appends in the force-write
  helper". If that residual is unacceptable, the alternative is
  the conditional undo (§4.3), which is strictly harder.
- Second replay: after the first replay applies the undo and
  checkpoints, the compensating transaction is resolved; a
  second replay is a no-op for it (same as any rolled-back
  transaction).

## 4. What it fixes, what it cannot fix, risks

### 4.1 Fixes

- The leak, fully, for every aborting class that gets a ledger:
  replay clears the bits for allocations whose layout never
  landed. Post-replay ntfsck is clean on the round-192 fixture
  (today: exactly the two `Cluster bitmap` lines, 2 errors left).
- The under-claim window *while the compensating transaction
  is unforgotten*: replay redoes the SetBits, so a crash in
  that window lands consistent.
- It is general: any aborting class that allocates (EA today;
  create/xattr/truncate/cwrite as carriers are added) gets the
  same net, instead of one flag per class.

### 4.2 Cannot fix

- The residual forget gap (§3.6): crash between the layout
  flush and the Forget append clears owned bits. Vanishingly
  small, non-zero, no atomic primitive available.
  **Closed round 286:** the gap proved wider than microseconds
  — fsync/eviction/sync_inodes land the layout with no forget
  at all (measured tear: pending compensating transaction,
  fsync, crash, undo cleared the owned EA cluster). Replay's
  ClearBits undo is now conditional on pre-replay on-disk
  ownership for the two volume bitmaps
  (`bmp_apply_deferred_clears` in logfile_replay.c): owned bits are
  not cleared, degrading to the leaked-bit over-claim. The
  §4.3 conditional-undo alternative, scoped to ACTIVE
  transactions' bitmap targets only, so the ownership scan
  runs only when such a target exists.
- Aborts in classes without a ledger: the net only covers
  carriers that were given one. A new allocating class that
  forgets to add a ledger leaks exactly as today — the ledger
  is opt-in per carrier, so this needs a sweep-wide audit at
  the end (grep for `ntfs_mft_record_alloc` and cluster
  allocation call sites without a ledger).
- OOM during the abort-time append: if the compensating append
  itself fails (log full — the G51 wall — or `-ENOMEM`), the
  design degrades to today's leak, with the flag still set.
  The append must never fail the *operation* — the op already
  aborted — but it must be visible: count it (a test hook like
  `ntfs_test_ea_mft_ext_err`, round 195) so a silent
  degradation is detectable in tests.

### 4.3 Alternatives considered and rejected

- **Replay-time ownership scan.** Replay (or mount after
  replay) scans all `$MFT` records and clears bitmap bits with
  no owner — the round-192 owner scan as a mount-time pass.
  Rejected: O(volume) scan on every replay; ownership rules
  are fragile (list-reserve slack looks unreferenced, extent
  records in the `$MFT` pool look unreferenced until their list
  lands, the `$MFT` pool itself); and it is chkdsk's job, done
  offline. The journaled-undo approach reuses the log's existing
  rollback semantics instead.
- **Conditional undo records.** Give the ClearBits undo a
  predicate ("clear only if unreferenced") evaluated at replay.
  Strictly harder than the forget protocol: replay would need
  the ownership scan anyway, and the predicate language does
  not exist in the log format. Revisit only if the forget gap
  (§3.6) proves unacceptable in practice.
- **Abort-time dirty-page drop / clear bits on abort** and
  **allocator defers bit-setting until commit**: both rejected
  in round 192 and still rejected — the op succeeded live, so
  the live references forbid clearing; and there is no commit
  for a live-unjournaled op.
- **Checkpoint-time reaper** (B4's rejected option): a
  checkpoint that drops stale entries does not apply — the leak
  is on-disk bits, not writer-table entries, and the checkpoint
  cannot know an allocation is dead without the ledger.

### 4.4 Risks and interactions

- **A missed forget site is live corruption, worse than the
  leak.** Every path that makes a compensating transaction's
  allocations durable must forget it: create-begin flag path,
  EA op-end force-write, unmount, and any future force-write
  caller. The audit is: grep for `ntfs_journal_sync_mft_list_layout`
  callers (today `journal.c:1259`, `16217`, `18755`) and for
  `ntfs_setxattr_force_write_extent` callers — every one must
  go through the single forget helper, never inline the flush.
- **Round 150 Deallocate deferral.** The undo pass resolves
  deferred Deallocates at the transaction's Commit record
  (`r150_resolve_deallocs`, `logfile_replay.c`). A compensating
  transaction has no Commit record, so a ClearBits undo for a
  record that also has a pending Deallocate in the same
  transaction must not be reordered past it. The compensating
  transaction stages *only* SetBits/ClearBits pairs, never
  Deallocates, so the interaction is contained — but the replay
  plan builder must be tested with a compensating transaction
  interleaved with a normal one.
- **Log-full pressure (G51).** Compensating appends consume log
  space on the abort path, when the log may already be near
  full. The append must respect the flush-on-pressure path
  (`ntfs_journal_maybe_flush_log`) or degrade to the leak
  (flag set, counted) rather than failing the abort.
- **Checkpoint/forget interplay.** The transaction-table dump
  already carries ACTIVE entries; the compensating transaction
  appears there like any uncommitted transaction. The Forget
  append must be checkpointed before the volume is considered
  to have forgotten it — i.e. the forget helper must not return
  success until the checkpoint covering the Forget is durable,
  or a crash could resurrect the ACTIVE entry and clear owned
  bits. In practice the periodic checkpoint covers it; the
  helper should force a checkpoint when it forgets (bounded:
  one per force-write, which is already a rare path).
- **The ledger is new per-transaction state.** Initialise every
  field at begin (`kmalloc` does not zero — round 25); free it
  on every exit path (commit, abort, begin failure). A leaked
  ledger is a memory leak on a hot path.

## 5. Test plan

- **Ledger pin (test-only first step):** a test hook exposing
  the ledger (counts + entries) for the EA fixture; assert the
  ledger holds exactly the EA op's allocations (record 6348,
  value cluster 1199, `$MFT` growth clusters) and is empty for
  a non-allocating op. Negative control: hook removed, test
  fails.
- **Abort-undo pin:** the round-192 fixture, crash cut after
  the writer flush (bits on disk, layout not landed), replay,
  assert the bits are clear and ntfsck is clean (today: the two
  `Cluster bitmap` lines). Negative control: compensating
  append disabled, test fails exactly on the ntfsck pin.
- **Forget-timing matrix:** crash cuts at (i) before the
  force-write, (ii) between force-write and forget, (iii)
  after the forget, (iv) at unmount — (i) bits cleared by
  replay, (iii)/(iv) bits set and owned, (ii) the known
  residual (§3.6, documented, not asserted clean).
- **Regression:** the full crash suite plus the round-191/194
  EA tests must stay green; the forget helper must not change
  the s7 begin-sync pins.

## 6. Recommended sequencing

**Step 0 — re-measure on the live head (first).** As in the
writer-ordering design §6: re-run the round-192 probe against
the live head and measure both the over-claim leak and the
post-194 under-claim window. Do not implement on round-192
numbers alone.

**Step 1 — the writer-ordering design's step 1
(bitmap-flush-after-layout).** Prerequisite for the forget
(§3.5). Land it first, on its own.

**Step 2 — the ledger only (this design's first step).**
Add the ledger to the EA carrier (the only proven leaker) with
a test hook exposing it; no behaviour change, no log appends.
Pin the ledger contents on the round-192 fixture. 1 round.

**Step 3 — abort-time append (variant 2).** The new
`ntfs_log_txn_abort_append` primitive + the EA abort path
using it; replay-undo pin from §5. 1–2 rounds.

**Step 4 — the forget protocol.** The vol-scoped compensating
tid list, the forget helper (flush bitmaps, append Forget,
force checkpoint), wired into the create-begin flag path, the
EA op-end force-write, and unmount. Forget-timing matrix from
§5. 1–2 rounds.

**Step 5 — sweep-wide audit.** Grep every allocation call site
for a ledger; add carriers for create/xattr/truncate/cwrite as
found. 1 round.

Total: 3–4 rounds after the writer-ordering step 1, plus the
re-measurement. Do not start step 3 before step 1 lands — the
forget needs the bitmap flush, and an unforgotten compensating
transaction without it leaves the under-claim window open.

## 7. Scope estimate

- Step 2 (ledger): 1 round.
- Step 3 (abort-time append): 1–2 rounds (the writer primitive
  is new log machinery; the replay-undo pin needs the crash-cut
  matrix).
- Step 4 (forget protocol): 1–2 rounds (three call sites +
  unmount + checkpoint interaction).
- Step 5 (audit): 1 round.

Total 4–6 rounds including the writer-ordering step 1. The
sweep tail should weigh this against the defect's severity:
bounded, non-destructive, 1 record + 1 cluster per aborted
allocating op, same class as the `$Bitmap` lag the codebase
already tolerates. If the tail is short, steps 2–5 are the
place to stop; steps 0–1 alone are worth doing for the
under-claim hazard.
