# Deferring the record-free write under an open transaction — design

Round-247 phase-4 verdict (1), deferred to its own design round.
Round 251. Design only; no driver code changes in this round.

## 0. Summary

`ntfs_mft_record_free` writes the freed record to disk inside the
live mutation, before the carrier's finish stages and commits the
transaction that describes the removal. A crash in
[record-free … commit append] therefore leaves the freed extent
record durable while the base record still lists it: torn list,
ntfsck exit 4, `ea_get` −5 (R240 design §5.1; round 247 measured
the pre-hook segment at 0.31–0.36 ms of a 0.40–0.50 ms op, the
tear window a subset). Phases 1–3 of the R240 design (rounds
244–246, plus 248–249) closed the post-commit window; this is
the remaining pre-commit window, and deferring the free's write
is the only closer.

**Verdict: defer, in the folio-slot form, gated to the
transaction owner's own extent-record frees.** Round 247 measured
the naive form (skip `write_mft_record` while `log_txn_open > 0`)
and rejected it: the freed bytes live in the private `ni->mrec`
buffer, nobody owns flushing them, and after op + iput + unmount
the record was still in-use on disk with its bitmap bit clear —
sequence bump lost, so allocator reuse can alias a stale mft
reference. The correct form copies the freed bytes into the
record's $MFT folio slot (in on-disk MST-fixup form), marks the
folio dirty, and lets the existing WAL gate hold the folio until
the transaction commits or aborts. The folio becomes the owner
the naive form lacked; clean unmount, sync, and background
writeback all flush it through paths that already exist.

Three scoping decisions, each argued below:

1. **Own-transaction predicate, not the global counter.** Defer
   only when the freeing thread owns the open journal
   transaction (the abort-undo ledger owner, round 200). A free
   that merely coincides with another thread's transaction keeps
   today's synchronous write; deferring it would trade the tear
   for the round-247 orphan/alias hazard on an op the log does
   not describe (§4.1).
2. **Extent records only, first.** Base-record frees under an
   open transaction stay synchronous until a later phase proves
   them (§7). Every measured tear shape is an extent free; the
   base free's inode-lifetime hazards (BeingDeleted, cached
   attribute inodes, finding 27) are a separate audit.
3. **No force-write gate retired, no staging change.** The
   Deallocate + ClearBits staging of rounds 244–249 is
   unchanged; deferral only moves when the live freed bytes
   reach disk, from mid-mutation to post-commit writeback.
   Replay semantics are untouched (§5).

**Clone-base note.** Written in the design clone at round 225
(`03eebdf6dfe2`). Line numbers are the main clone's working tree
at live head `39e816a3c85f` (round 250) as read this round; the
main clone's local HEAD lags the fork (stale index, standing
rule), so citations were verified against the working-tree files
rounds 244–250 landed in, not `git log`. Re-verify at merge and
at each implementation phase.

## 1. The window, exactly

### 1.1 Where the write happens today

`ntfs_mft_record_free` (`core/ntfs/mft.c:3345`):

1. `map_mft_record(ni)` — `ni_mrec` is the private cached buffer
   `ni->mrec` (map returns it directly when `ni->folio` is set,
   `mft.c:212`); the folio slot still holds the pre-free bytes.
2. Clear `MFT_RECORD_IN_USE` (or the keep-reserved form, §3.4),
   bump the sequence number (0xffff→1, nonzero ++, zero stays).
3. `ntfs_get_block_mft_record` resolves the record's LCNs.
4. `NInoSetDirty(ni)`; `write_mft_record(ni, ni_mrec, 0)`
   (`mft.c:3409`) — sync=0, async `submit_bio` (inline in this
   port). **No WAL gate**: the write proceeds with a transaction
   open; only the flush-notification/coalescer inside
   `write_mft_record_nolock` is suppressed while
   `log_txn_open > 0` (`mft.c:1058`, G54). Mirror records
   (< `mftmirr_size`) are synced before the bio when `!sync`.
   `write_one_mft_record_bytes` copies `ni_mrec` into the folio
   slot, applies MST fixups in the slot, and bios the slot
   chunk — so today the folio slot and disk agree after the
   free, and `NInoDirty` is cleared by the write.
5. Clear the `$MFT:$BITMAP` bit (dirty-only; the bitmap folio is
   WAL-gated, `core/vfs/aops.c:502`), credit the free count,
   rewind the tail reserve if applicable.

So the leading edge of the tear is step 4: freed bytes durable,
base record (list shrink/collapse, pair Deletes) dirty in memory
only, no log transaction yet. The bitmap bit clear in step 5 is
*not* part of the tear — it is dirty-only and gated — which is
why the hook-copy crash shows bit still set post-replay
(round 243) while the record is already free.

### 1.2 Which ops the window applies to

Any journaled op whose live mutation empties and frees an extent
record before its finish commits. Measured shapes: split-pair EA
removal (R2/R3), list collapse, multi-segment ADS removal,
extent-sole ADS removal, single-record pair-in-extent EA removal
(rounds 243–249). By construction the same window exists for
every carrier whose mutation routes through
`ntfs_attr_record_rm` (`core/ntfs/attrib.c:2567`) or
`ntfs_inode_free_empty_extents` (`core/vfs/inode.c:3928`) inside
an open transaction: unlink, rename, xattr/EA set and remove,
truncate/setattr shrink, cwrite, create spill. §3 audits each
caller class; the design must not assume EA removal is the only
beneficiary or the only risk.

Unjournaled ops (begin NULL: symlink/special, half-pair,
compressed/encrypted ADS, maintenance paths) have no commit to
defer behind; their frees stay synchronous and the
round-236–239 force-write gates remain their net. Deferral
closes nothing for them and must not pretend to (§7).

### 1.3 Size of the prize

Round 247: total op 0.40–0.50 ms, pre-hook (mutation + staging
+ commit append/sync) 0.31–0.36 ms, force-write 0.05–0.14 ms.
The tear window is [first extent free … commit append] inside
the pre-hook segment — sub-millisecond, one syscall, but the
outcome is a torn volume (ntfsck 4), not a lost update. That is
worse than the §3.6 forget gap it is usually compared to
(R192 design §3.6: microseconds between layout flush and Forget
append, outcome = owned bits cleared, repairable by chkdsk).
The forget gap was accepted; this window was explicitly *not*
closed as accepted in round 247, because a correct form exists
and the blast radius, while wide, is auditable. This design is
that audit.

## 2. The mechanism

### 2.1 Folio-slot deferral

In `ntfs_mft_record_free`, at the step-4 write, when the
deferral predicate (§4.1) holds:

1. Lock `ni->folio` (the same lock `write_mft_record` takes,
   `core/ntfs/mft.h:67`).
2. Copy `ni_mrec` into the slot at `ni->folio_ofs`
   (`mft.c:682` is the existing copy site in
   `write_one_mft_record_bytes`).
3. Apply `pre_write_mst_fixup` to the slot copy. **Load-bearing:**
   the folio slot holds on-disk form everywhere else (alloc path
   `mft.c:3180`, write path `mft.c:686`), and
   `ntfs_write_mft_block` bios slot bytes as-is. A slot holding
   post-fixup (in-memory) form would write a record whose sector
   trailers are wrong. If fixup fails, fall back to the
   synchronous write (fail closed, §7) — do not leave a
   half-copied slot dirty.
4. `ntfs_mft_mark_dirty(folio)` (`mft.c:3899`,
   `iomap_dirty_folio`) and clear `NInoDirty(ni)` — ownership of
   the freed bytes transfers from the inode to the folio. This
   mirrors what the synchronous write does today (TestClearDirty
   in `write_mft_record_nolock`) and is what makes
   `ntfs_may_write_mft_record` willing to write the slot later
   (§2.3).
5. Unlock, proceed to the bitmap clear exactly as today. The
   free count credit and reserve rewind are in-memory allocator
   state; they already happen before any durability today.

Nothing else in the function changes. In particular the bitmap
clear stays after the (now deferred) record write, preserving
today's crash ordering argument in the form §5 needs: record
bytes never reach disk before the commit, bitmap bit never
reaches disk before the commit either (its folio is gated), so
pre-commit crash = neither landed; post-commit crash = replay
applies Deallocate + ClearBits from the log regardless of which
folios flushed.

### 2.2 Why the folio does not flush early

Three existing gates, no new one:

- **Folio writeback**: `ntfs_write_mft_block` returns early,
  re-dirtying the folio, while `log_txn_open > 0`
  (`mft.c:3583`). This covers background writeback, sync, and
  `ntfs_mft_writepages`. The counter is global, so the folio
  also waits out any *other* transaction open at flush time —
  conservative, already the behaviour for every dirty $MFT
  folio, and bounded by the longest carrier op.
- **Direct record writes**: `write_mft_record` for a *sibling*
  record copies only the sibling's slot and bios only its chunk
  (`folio_size = mft_record_size / mft_lcn_count` at
  `folio_ofs + offset`, `mft.c:694-725`); it does not carry the
  freed slot. The cluster coalescer, which does write dirty
  extent siblings, is skipped while a transaction is open
  (`mft.c:1058`). `__ntfs_write_inode` defers per-extent and
  base writes while a transaction is open, rechecking under
  `mrec_lock` (`core/vfs/inode.c:3349,3501,3552`), except the
  evict-only `force` path (§3.3).
- **Bitmap folios**: $MFT:$BITMAP and volume $Bitmap writeback
  defer while a transaction is open (`aops.c:502,522`), so the
  bit clear cannot overtake the commit either.

The one path that writes $MFT bytes ungated is
`write_mft_record` itself — the very call being deferred, its
rollback rewrite (§4.3), and the evict force-write. §3 audits
each.

### 2.3 Why the folio does flush eventually

After commit/abort the counter drops and ordinary writeback
reaches the folio. `ntfs_write_mft_block` walks records in the
folio and asks `ntfs_may_write_mft_record` (`mft.c:1194`) per
record. For the freed extent slot: the extent inode was closed
by the caller after the free (`ntfs_attr_record_rm` closes it,
`attrib.c:2625`; alloc-rollback sites close or leak-close per
§3.2), so it is not attached to the base; the slot's
`base_mft_record` still names the base. If the base is in
icache, no attached extent matches, and the slot is written
(`mft.c:1337` "not attached → write"). If the base is *not* in
icache, may-write returns false and the round-232
`any_dirty_blocked` re-dirty keeps the folio dirty for a later
flush (`mft.c:3777`). That is a liveness dependency to pin, not
assume: phase 0 must measure the base-evicted-before-flush
shape (§8). If it can strand the slot past clean unmount, the
fix is in may-write (a slot whose IN_USE is clear is safe to
write regardless of base presence — nothing can be mid-mutation
on a free record; the sequence number in the slot is the
bumped one) — a small, separately-argued change, not folded in
silently.

Clean unmount and sync flush dirty $MFT folios through the same
writeback; the round-247 orphan (in-use on disk after unmount)
is exactly what folio ownership prevents. Pin it (§8).

### 2.4 Sequence numbers and allocator reuse

The bumped sequence number is in the slot bytes. The allocator
reads the slot from the same folio when reusing the record
(`ntfs_mft_record_alloc`, `mft.c:3126-3177`: reads folio,
checks IN_USE, preserves `sequence_number` across reformat), so
reuse before flush sees IN_USE clear and the bumped sequence —
no alias, which was the naive form's fatal flaw. Reuse
*overwrites* the slot with the new record's bytes and marks the
folio dirty again (`ntfs_mft_mark_dirty`, `mft.c:3218,3232`);
latest bytes win in a single folio, and the freed form never
needs to reach disk once the record is reallocated. Crash
ordering for reuse is §5.3.

One allocator subtlety: reuse can happen inside the *same*
transaction that freed the record (free extent, then spill
allocates it back). The log then holds Deallocate (staged at
finish from begin snapshots) and Initialize for the same record
in one transaction; replay's round-150 deferral resolves
Deallocate-vs-Initialize in one transaction
(`logfile_replay.c:1272`). Deferral does not change what is
staged, so this is inherited, not new — but phase 0 should
confirm the shape is positionable and replay-clean, because
deferral removes the synchronous write that today makes the
on-disk intermediate state accidentally match the log's story.

## 3. Per-caller-class audit

Fourteen production free sites. Classes, with the deferral
verdict for each. "Own txn" = the caller's own carrier
transaction can be open at the free.

### 3.1 Extent free in `ntfs_attr_record_rm` (`attrib.c:2616`)

The measured tear shape. Own txn: yes (unlink, rename, xattr,
EA, setattr/truncate via generic paths). **Defer** (extent,
owner predicate). Caller closes the extent inode on success;
on free error returns `-EIO` with the attribute and list entry
already removed — deferral does not change error semantics
(the deferred path has no I/O to fail; fixup failure falls
back to synchronous, whose error propagates as today).
Keep-reserved possible only if the emptied record is a $MFT
extent — excluded by §3.4.

Also `ntfs_inode_free_empty_extents` (`inode.c:3957`): same
class (empty-extent sweep from add-attrlist rollback, index
root move-to-base), own txn inherited. **Defer** on the same
predicate. Its error discipline (first error kept, sweep
continues, failed extent retried next sweep) is unaffected:
a deferred free reports success, as a synchronous one does.

### 3.2 Alloc-rollback frees

`ntfs_attr_add` `free_err_out` (`attrib.c:2936`),
`ntfs_attr_record_move_away` (`attrib.c:3517`),
`__ntfs_attr_update_mapping_pairs` five sites
(`attrib.c:4051,4099,4106,4118,4132`). The record was allocated
in the same op; its Initialize may be staged in the open
transaction, and the allocation is in the abort-undo ledger.
Own txn: yes.

**Defer, with the comp-txn analysis of §5.2.** The record was
never referenced by any durable layout (the op is rolling
back); whether its freed bytes land before or after the commit
is unobservable except through the bitmap bit, which the ledger
/ compensating transaction already owns. Deferring is in fact
*more* consistent here: today the synchronous write puts a
free record on disk whose bit the log's SetBits (Initialize
side) or comp-txn ClearBits (abort side) will fight over at
replay; deferred, the slot flushes after the transaction
resolves and replay's Deallocate/Initialize ordering decides
the record's fate from the log alone.

Close discipline at these sites is inconsistent today (some
close `ext_ni`, some do not); deferral must not depend on the
close. It does not: ownership is the folio, and clearing
`NInoDirty` (§2.1 step 4) means a leaked extent inode cannot
later force-write its stale `mrec` over a reused slot — wait,
it can: `__ntfs_write_inode` writes extents whose inode is
dirty; a leaked, clean extent inode is skipped. But if
something re-dirties it (it should not; the record is freed),
the write would resurrect freed bytes over a reused record.
That hazard exists today with the synchronous write too
(finding-27 class) and is not worsened; record it, do not fix
it here.

### 3.3 Base-record free: evict and create-rollback

`ntfs_delete_base_inode` (`inode.c:2380,2388`, evict only,
`i_nlink == 0`) and `__ntfs_create` `err_out`
(`core/vfs/namei.c:1094,1100`, own txn already plain-aborted
or consumed before the frees; force-write after flushes the
bit clear).

**Do not defer (phase 1 boundary).** Neither site has its own
transaction open, so the owner predicate already excludes them
in the common case. The residual case is a *concurrent*
transaction: evict explicitly expects one (G77 comment,
`inode.c:2447`), and its force-write past the WAL gate exists
because eviction is terminal — there is no next writeback for
that inode. Deferring an evict free to folio ownership would
probably work (the folio outlives the inode) but interacts
with BeingDeleted writeback blocking (`ntfs_test_inode_wb`
returns false for BeingDeleted, `mft.c:1135`; may-write then
blocks the slot while the base inode is being deleted) and
with the unlink carrier's own Deallocate staging, which
describes the base free from the *unlink* transaction while
the live free happens later at evict, possibly under a
different transaction or none. That is a design of its own;
the extent-only boundary keeps it out. Base frees via
`ntfs_attr_record_rm` with `ni == base_ni` (last attribute
removed inside a carrier) also stay synchronous in phase 1 —
unmeasured shape, same boundary.

### 3.4 Keep-reserved records 12–15

`keep_reserved` (`mft.c:3370`): $MFT extent in records 12–15;
free restores the unnamed in-use form, zeroes
`base_mft_record`, bumps sequence, writes, returns without
touching the bitmap. **Never defer.** There is no bitmap bit
and no Deallocate describing this state; the record must stay
in-use on disk for the bootstrap reserve logic
(`mft_reserved_is_free`, `mft.c:1432`) to read correctly, and
a crash with the pre-free extent form on disk plus a committed
$MFT layout no longer naming it is a new torn shape for zero
benefit (the $MFT-growth carrier's own staging owns this
record's story). Predicate excludes `keep_reserved` outright;
phase 0 pins that a 12–15 free under an open transaction still
writes synchronously.

### 3.5 Bitmap-clear rollback inside the free

Today: bitmap clear fails → best-effort bit re-set, restore
IN_USE/sequence/`base_mft_record` in `ni_mrec`, rewrite
synchronously, return error. With deferral the slot holds
freed bytes (fixup form) while `ni_mrec` holds the restored
form; the rollback rewrite must also restore the slot, or the
dirty folio will later flush freed bytes for a record the
caller believes is live again. **Design: rollback re-copies
the restored `ni_mrec` into the slot, re-applies fixup,
re-marks dirty** — i.e. the rollback path uses the same
slot-copy helper as the deferral, unconditionally when the
free was deferred. If the rollback slot copy itself fails
(fixup), fall back to today's synchronous rewrite, which
overwrites slot and disk together (`write_one` copies
`ni_mrec` into the slot first). The `-ENOMEM` write path
(converted to success + redirty, `mft.c:1075`) disappears
under deferral — no allocation, no bio — which removes the
existing quirk where the bitmap clears behind a merely-dirty
record. Note also the pre-existing quirk at
`ntfs_get_block_mft_record` failure (IN_USE/seq mutated in
`ni_mrec`, unrestored, not dirty): deferral does not touch it;
record it as a follow-up, not a silent fix.

### 3.6 Sibling writes spanning the freed slot

Audited in §2.2: direct sibling writes bio only their own
chunk; the coalescer is gated; folio writeback is gated.
Residual: cluster size smaller than record size (record spans
clusters, `mft_lcn_count > 1`) — the freed record's own chunks
are all in its slot; a sibling in the *same folio* is a
different record. Cluster larger than the folio: writeback
notifies nothing (`nvcns == 0`) but still writes records
may-write approves, gated by the counter first. $MFTMirr:
records < `mftmirr_size` are system records; extent frees
there are keep-reserved or $MFT extents — excluded by §3.4
and the extent-of-user-file scope. Phase 1 predicate includes
`mft_no >= FILE_first_user` (24) as a belt-and-braces bound so
no mirrored record can defer even if a future caller frees one
under a transaction.

### 3.7 Allocator reuse before flush

§2.4. Same-transaction reuse, next-op reuse, and reuse after
abort are §5.2–5.3. The in-memory free count and reserve
rewind already credit the record before durability today;
deferral does not change allocator visibility, only disk
visibility.

## 4. The predicate and its failure modes

### 4.1 Own-transaction, via the ledger owner

Defer iff all of:

- `log_txn_open > 0`;
- `vol->alloc_ledger` installed and
  `pthread_equal(vol->alloc_ledger_owner, pthread_self())`
  (round-200 guard, `journal.c:1496` precedent; owner recorded
  at every carrier begin, `journal.c:1548`, cleared at end);
- extent record (`ni->nr_extents < 0`), base is not $MFT
  itself, not `keep_reserved`, `mft_no >= FILE_first_user`;
- `ni->folio` present (it is, post-map; assert, fall back if
  not).

Why not the global counter alone: a free on thread B while
thread A's transaction is open would defer behind A's commit.
B's op is unjournaled (or journaled under a transaction that
has not begun); its force-write gate, if any, flushes bitmaps
but the $MFT folio stays gated until A commits. Crash in that
gap: bitmap bit clear durable, record in-use on disk, sequence
bump only in the lost folio — the round-247 orphan plus alias
hazard, on an op the log cannot repair. The WAL gates accept
the global counter because deferring *writeback* is always
safe (bytes stay dirty, owner alive); deferring a *free* is
safe only when the log describes the free. Owner predicate it
is.

Nested/overlapping transactions on one thread: the ledger is
vol-scoped singular; a second begin overwrites owner/ledger
(today's behaviour — carriers do not nest). Deferral inherits
that constraint; phase 0 confirms no carrier begins inside
another's mutation.

### 4.2 What if the transaction never commits

Abort: §5.2. Carrier thread dies / volume shutdown with folio
dirty: shutdown suppresses writeback notification and
`ntfs_mft_writepages` returns `-EIO` on `NVolShutdown`; the
slot bytes are lost, disk holds pre-free record + (gated,
unflushed) bitmap — consistent pre-op state, replay undoes or
ignores the uncommitted transaction. That is the desired
crash semantics, and it is why deferral is safe where the
naive skip was not: the naive form lost the bytes on *clean*
unmount too.

### 4.3 Errors

Deferred path errors: fixup failure only → synchronous
fallback. Bitmap-clear failure → §3.5 slot restore. Folio
writeback error later: existing writeback error handling
(`sb_wb_err`, sync_fs reporting); the record stays free in
memory, bit clear in memory, slot dirty — same class as any
$MFT folio write error today. No new error surface returns to
the freeing caller, which is correct: the free already
reported success in every shape where the synchronous write
succeeded, and deferral must not invent failures after the
list entry is gone.

## 5. Crash / replay consequences

### 5.1 Commit path (the window closed)

Crash before commit append: disk holds pre-free extent record,
base record pre-removal (its folio gated / dirty in memory),
bitmap bit set. The uncommitted transaction, if partially
appended, is undone by replay (Deletes' undo Creates compose
on the intact extent; Deallocate undo Initialize restores
begin bytes over the intact record — idempotent). Post-replay:
pair present, list intact, ntfsck clean. **The tear is gone**:
there is no crash point where the freed extent is durable and
the base is stale, because the freed bytes cannot reach disk
before the commit that describes them.

Crash after commit, before folio flush: replay redoes Deletes
(G45 skip does not trigger — extent still in-use on disk, so
Deletes apply normally), Deallocate (applies, not
already-free skip), ClearBits. Post-replay: pair gone, record
free with bumped sequence, bit clear, ntfsck clean. Same
outcome as today's post-commit crash, reached by the
non-skip path — pin the log walk difference honestly in tests
(redone counts may shift vs rounds 244–249 pins; that is
expected, not a regression).

Crash after folio flush: as today; already-free skips.

### 5.2 Abort path and comp-txn interplay

Stage failure → staged buffer discarded, abort-append comp
transaction clears ledger allocations, force-write lands the
live removal and forgets the comp transaction (rounds
199–206, unchanged). The freed slot is dirty in the folio;
the force-write flushes base record and bitmaps directly
(bypassing folio writeback for the records it writes), and
the $MFT folio flushes at next writeback/sync/unmount. Crash
between abort-append and folio flush: replay undoes the comp
transaction (ClearBits for allocations; the freed record was
not an allocation, so nothing in the comp txn names it),
force-write may or may not have landed the base. Worst case
is today's abort crash shape (live removal half-landed,
force-write is the net) — deferral does not worsen it,
because the freed bytes being *absent* from disk is the
pre-op state, and the base/list state on disk is whatever
the force-write reached, exactly as today minus the freed
record having jumped ahead. If anything the abort shape
improves: base stale + extent intact is consistent; base
stale + extent freed was the tear.

Alloc-rollback free + abort: record allocated and freed in
one op, Initialize staged, ledger holds the allocation.
Abort-append clears the bit; slot holds freed bytes dirty.
Crash before flush: replay undoes comp txn (bit clear),
record on disk is whatever Initialize redo/undo left —
Initialize undo restores begin bytes (pre-alloc form) or the
record was never written. Either way bit clear + record not
referenced. Consistent.

Forget ordering (round 192): the force-write forgets comp
transactions after bitmap flush. Deferral adds no comp
transaction and does not move the forget; the §3.6 forget gap
is unchanged, neither widened nor narrowed. State that
plainly so nobody claims otherwise.

### 5.3 Reuse ordering

Record freed (deferred), reused by a later op, crash before
either folio flush: disk holds pre-free record; log holds
txn1 (Deallocate + ClearBits, committed) and txn2
(Initialize + SetBits, committed or not). Replay applies in
log order; round-150 Deallocate deferral/LSN skip prevents
txn1's Deallocate freeing the reallocated record. This is
existing machinery; deferral only changes which bytes are on
disk when replay starts (pre-free instead of freed), and
replay was already correct for both (already-free skip vs
apply). Pin the reuse shape in phase 2 (§8) rather than
arguing it here.

### 5.4 Second replay

No-op, as today: Deallocate already-free skip, Deletes
target absent attributes in a free record (G45), bit ops
idempotent.

## 6. Interaction with force-write gates

None retired, none narrowed (round 247 verdict 2 stands).
The EA gate still fires on extent shrink after commit; its
force-write lands base + bitmaps and forgets comp
transactions. It does not flush the freed slot (the extent
inode is closed; force-write writes base and live extents) —
the slot flushes via folio writeback, which the gate's
bitmap flush does not wait for. Is that a durability hole
for the *acknowledged* op? Post-op crash before slot flush
is §5.1 post-commit: replay redoes from the log. The op is
durable via the log, as every journaled op is; the slot is
checkpoint state. No change.

## 7. Fail-closed boundaries (stay synchronous)

1. No own transaction (unjournaled op, begin NULL, maintenance
   paths, concurrent-transaction-only): synchronous. The log
   does not describe the free; deferral would orphan it.
2. Base-record frees (evict, create-rollback, last-attribute
   base free): synchronous in phase 1 (§3.3).
3. Keep-reserved 12–15 and any `mft_no < FILE_first_user`:
   synchronous (§3.4, §3.6).
4. $MFT's own extents (base == FILE_MFT): synchronous. $MFT
   growth staging (D7, rounds 228–235) owns those records'
   story; do not interleave.
5. Fixup failure, missing folio, slot copy impossible:
   synchronous fallback, error semantics as today.
6. Shutdown / read-only volume: free should not be happening;
   if it does, synchronous path's existing error handling
   applies. Deferral predicate adds `!NVolShutdown(vol)`.
7. Replay/offline paths: no transaction, predicate false by
   construction. The replay apply-callback namesake
   (`ap->write_mft_record`) is untouched.

## 8. Phased implementation plan

One defect per commit. Each phase: full pre-push gate 8/8
(read the summary line; state run number honestly), crash
suite, negative control reverting only the phase's change.

### Phase 0 — Probe (no driver change)

- Confirm the tear still reproduces pre-commit: hook or
  fault-injection snapshot *inside* the mutation, after
  `ntfs_attr_record_rm` frees the extent, before finish —
  fixture A/B shapes from round 247. If no in-mutation crash
  point exists in the test harness, add the probe hook as
  test-only scaffolding and record that phase 1's pin needs
  it. Expected today: ntfsck 4, `ea_get` −5.
- Measure may-write liveness (§2.3): freed slot, base evicted
  before folio flush, then sync + clean unmount — does the
  slot land? (Probe with the naive skip is *not* sufficient;
  it orphans bytes. Simulate slot-copy in the probe or defer
  this measurement to phase 1's first test and record the
  dependency.)
- Confirm no carrier nests a begin inside another's mutation
  (grep + ledger-owner assertion count), and that every
  carrier that can free an extent installs the ledger before
  mutation (7 begin sites today).
- Confirm same-transaction free-then-reuse is positionable
  (§2.4) or record fixture infeasibility.

**Phase 0 results (round 253, head `4e08565bb7af`, probe-only;
temporary instrumentation reverted byte-identical).**

1. **Tear confirmed.** No in-mutation crash point existed in
   the harness; a temporary hook at the end of
   `ntfs_mft_record_free` (after bitmap clear, before
   finish/commit) snapshot the work image. Fixture A
   (split-collapse, extent 32): pre-replay ntfsck 4, replay
   redone 0, ntfsck 4, `ea_get` −5. Fixture B
   (split-survives, extent 33): ntfsck 4, redone 26 (earlier
   ADS transactions only), `ea_get` −5. Post-commit hook
   copies replay clean (redone 11/97, ntfsck 0). Phase 1's
   pin needs the in-mutation hook as test-only scaffolding.
   With the §2.1 deferral simulated (slot copy + fixup +
   mark-dirty + clear `NInoDirty`, §4.1 predicate), both
   in-mutation copies are the clean pre-op state (ntfsck 0,
   `ea_get` 1536) and hook copies replay clean with redone
   13/99 (+2: Deallocate/ClearBits now redo the freed bytes).
2. **Liveness strands; allowance required.** EA removal
   cannot strand this way (op-end force-write flushes the
   folio while the base is held; slot landed post-remove
   even under a held WAL gate + 4300-lookup LRU flood,
   cache at the 4096 cap). Journaled removexattr of an
   extent-sole ADS (no force-write) strands exactly as
   §2.3 feared: base evicted before flush, freed record
   still in-use on disk (seq unbumped) after sync + clean
   unmount, `$MFT:$BITMAP` bit clear, ntfsck 0 (orphan
   tolerated). The IN_USE-clear may-write allowance
   simulated in the probe lands the slot at sync
   (flags 0, seq bumped). **Phase 1 must include the
   allowance** (§9, §10.3 resolved: measured, not
   speculative).
3. **No carrier nesting.** 7 ledger begin sites; call sites
   audited (EA setattr/EA begins are separate branches;
   truncate-in joins the setattr transaction, no new
   ledger). A temporary counter in
   `ntfs_alloc_ledger_begin` recorded 0 nested begins
   across the probe shapes and a full `test_crash` run
   (13825 checks, 0 failures, with deferral + allowance
   simulated; 28 deferred frees). Own-transaction
   predicate stands.
4. **Same-transaction free-then-reuse not positionable**
   via EA replace (1536/8192/16, in-place, no free), ADS
   replace extent-sole 256→8192 (no free), or rename
   overwrite of a listed file (extent freed in-mutation —
   another tear shape, ntfsck 4 — but no record allocated
   in the same op; rename unjournaled in the walk).
   Fixture infeasibility recorded for phase 2. Next-op
   reuse measured instead: flood creates reused the freed
   record with the bumped sequence preserved from the slot
   (no alias), ntfsck 0.

### Phase 1 — Extent-free deferral (the mechanism)

- Predicate (§4.1) + slot copy/fixup/mark-dirty/clear-dirty
  (§2.1) + rollback slot restore (§3.5), all inside
  `ntfs_mft_record_free` plus a small helper, **plus the
  may-write IN_USE-clear allowance** (§8 phase 0 result 2).
  No carrier changes; no staging changes.
- Tests: in-mutation crash copy on fixture A (split-collapse)
  and B (split-survives): post-replay pair present-or-gone
  consistently, ntfsck 0 STRICT, `ea_get` matches list state,
  second replay 0. Hook-copy (post-commit) pins updated for
  the non-skip replay path (§5.1) with the walk difference
  recorded. Clean-unmount pin: freed record free on disk,
  sequence bumped, bit clear (the round-247 orphan shape,
  now passing). Keep-reserved pin: 12–15 free under open
  transaction writes synchronously. Concurrent-transaction
  pin if positionable: free on another thread while a
  transaction is open stays synchronous.
- Negative control: predicate forced false → in-mutation
  crash copy tears exactly as phase 0 measured (ntfsck 4);
  all other pins pass, proving the pin discriminates the
  pre-commit window specifically.

### Phase 2 — Reuse and abort shapes

- Free-then-reuse same transaction and next-op reuse crash
  copies (§5.3); alloc-rollback free + abort crash copy
  (§5.2); bitmap-clear-failure rollback slot restore
  (fault injection if a trigger exists, else probe-only with
  reason). Fix only what these expose, one defect per commit;
  if all pass on phase-1 code, this phase is test-only pins.

**Phase 1 results (round 254, landed `e8513f12e1ec`).** Extent-free
deferral in folio-slot form plus the may-write IN_USE-clear
allowance, as designed. In-mutation crash copies on fixtures
A/B replay to the clean pre-op state; clean-unmount orphan
shape lands; negative control (predicate forced off) tears
exactly as phase 0 measured. Keep-reserved 12–15 free under
an open transaction proved not positionable locally ($MFT
extent allocation never takes 12–15); the predicate exclusion
is the same code path as the $MFT-extent synchronous pin.

**Phase 2 results (round 255).** All positionable shapes pass
on phase-1 code; no driver defect exposed. The only driver
change is test scaffolding: a one-shot fault hook
(`ntfs_test_bitmap_clear_fail`) for the bitmap-clear rollback,
which has no deterministic natural trigger.

1. **Next-op reuse.** Fixture A removal defers the extent
   free; the next create reuses the freed record with the
   bumped sequence preserved from the slot. Crash copy after
   the reuse create replays Deallocate then Initialize in log
   order, STRICT ntfsck clean, EA gone, reused file present
   at the freed record number, second replay a no-op.
2. **Abort after a deferred free.** Multi-segment ADS
   shrink-replace frees the continuation record in-mutation,
   staging fails closed, the op lands via the force-write
   net. In-mutation and pre-force-write copies are the clean
   pre-op state; after-op image has the shrunk ADS, bit
   clear, STRICT ntfsck clean. Discriminating pin: predicate
   forced off tears the in-mutation copy.
3. **Alloc-rollback free + abort.** Failed big EA set on a
   nearly-full volume allocates an extent, fails, cleanup
   frees it deferred inside the EA transaction; abort appends
   a compensating transaction, force-write forgets it.
   In-mutation copy is the pre-op state; pre-force-write copy
   replays the compensating undo, STRICT ntfsck clean.
4. **Bitmap-clear rollback slot restore.** Fault-injected
   bit-clear failure on a deferred free: rollback restores
   the folio slot, so after sync + unmount the record is in
   use on disk with its pre-free sequence and bit set. The
   rollback error path itself leaves a half-removed pair and
   remounts read-only (pre-existing, ntfsck exit 4 with or
   without deferral) — no ntfsck pin on that shape.
5. **Same-transaction free-then-reuse** remains not
   positionable (phase 0 shapes stand; alloc-rollback in
   item 3 is the reverse order in one transaction). Closed
   as fixture infeasibility, recorded in the test.

### Phase 3 — Evaluate base-record frees

- Only with phase 1–2 evidence: evict free under concurrent
  transaction, unlink-carrier Deallocate vs evict-time live
  free ordering, BeingDeleted may-write interaction,
  last-attribute base free inside a carrier. Verdict may be
  keep synchronous permanently; record either way. Do not
  fold into phase 1.

**Phase 3 results (round 256, evaluate-only; verdict: keep
base-record frees synchronous permanently, closed not-needed
unless a future carrier frees a base record inside its own
mutation with Deallocate staging).**

1. **No live path frees a base record under its own open
   transaction.** Re-audit of all 14 free sites at head
   `5e62b959a59d`: extent-only sites are `attr_record_move_away`,
   the five `__ntfs_attr_update_mapping_pairs` rollbacks,
   `ntfs_inode_free_empty_extents`, the $MFT-extent test hook,
   and the extent halves of `ntfs_delete_base_inode` /
   `__ntfs_create` err_out. Base-capable sites: (i)
   `ntfs_delete_base_inode` (evict only, `i_nlink == 0`) — the
   unlink/rename carrier has already committed or aborted
   before the iput that evicts; the Deallocate + ClearBits
   were staged at link-count-zero inside that transaction
   (`ntfs_journal_unlink_stage_free`), the physical free is
   post-commit by construction. (ii) `__ntfs_create` err_out —
   the create transaction is plain-aborted before the frees
   (round 206), force-write after. (iii)
   `ntfs_attr_record_rm` with `ni == base_ni` (last attribute
   removed) — every live caller removes one attribute type
   (EA pair, ADS, reparse, $FILE_NAME in `ntfs_delete`,
   $VOLUME_NAME, $ATTRIBUTE_LIST rollback, mapping-pairs
   deallocation pass); the base always retains
   $STANDARD_INFORMATION/$FILE_NAME/$DATA-class attributes, so
   the record never empties. Only a foreign record holding a
   single attribute could reach it, and no carrier stages a
   base Deallocate for that shape — staging would abort to
   the force-write net. (iv) `ntfs_attr_add` `free_err_out`
   with `attr_ni` the base — only if the base was already
   empty before the add (fresh create record, first
   $STANDARD_INFORMATION add failing); no deterministic
   trigger, and the create err_out free + force-write is the
   net either way.
2. **Measured crash shapes (probe, hook snapshot inside
   `ntfs_mft_record_free`).** Plain unlink: base free at evict
   after commit; hook/after copies pre-replay ntfsck 4
   (bitmap bit not yet landed), replay redone 3, ntfsck 0,
   lookup -ENOENT, second replay no-op. Open-file unlink:
   pre-evict copy (link-0 record in use on disk) replays
   redone 5 to the freed state, ntfsck 0 — the committed
   Deallocate describes the free before it physically
   happens. Evict under a held WAL gate (concurrent
   transaction simulation): identical to plain unlink,
   replay repairs. The synchronous base write is therefore
   not a tear source in the journaled shapes: the log
   already describes the end state, and replay reaches it
   from either side of the physical free.
3. **The tears that do exist are not base-deferral-fixable.**
   Rename-overwrite crash copies stay ntfsck 4 post-replay
   (target freed, index still naming it, lookup fails):
   the rename ran unjournaled in the walk (round-253 shape,
   no rename transaction in the log), so there is no own
   transaction to defer behind — the predicate would not
   fire. Listed-file unlink hook copy (snapshot at the
   extent free inside evict) replays the base free but
   stays ntfsck 4 (stale index entry + cluster-bitmap
   difference): evict-time index/cluster flush ordering,
   not base-write timing. Both recorded as follow-ups for
   the parent; neither is closed by deferring the base
   write, and deferring it behind a concurrent transaction
   would recreate the §4.1 orphan/alias hazard.
4. **Simulation confirms the predicate would never fire.**
   Temporarily removing the extent-only check (reverted
   byte-identical, SHA-256 verified) and re-running all
   five shapes changed nothing: deferred counter stayed 0
   in every shape, crash outcomes identical. Extending the
   predicate to base records is dead code today.
5. **What a future base deferral would need, if a carrier
   ever frees a base in-mutation:** a may-write allowance
   ahead of the BeingDeleted/icache check (today a
   BeingDeleted or dirty cached base blocks the slot, and
   the round-254 IN_USE-clear allowance sits in the extent
   branch only — a deferred base slot could strand until
   evict, re-dirtying via round-232); cached attribute
   inode invalidation (finding-27 class: attr inodes hashed
   under the record number must not write the freed form
   over a reused record); abort-undo composition for a
   base Deallocate staged by that carrier; and reuse pins
   for the base slot. Sibling-bio and coalescer analysis
   carries over unchanged from §2.2/§3.6. None of this is
   justified without a live in-mutation base free.

## 9. Risks and honest residuals

- **The window moves, for unjournaled ops it stays.** Begin-NULL
  removals still tear pre-force-write exactly as today
  (rounds 237–239 gates bound it to the syscall). Deferral
  does not claim otherwise.
- **Folio liveness dependency** (§2.3): phase 0 measured the
  strand (journaled removexattr + base eviction, §8); phase 1
  must include the may-write IN_USE-clear allowance. No
  longer an unknown.
- **Global-counter flush delay**: a long open transaction
  delays the slot flush (and every dirty $MFT folio) — existing
  WAL behaviour, not new, but deferral adds one more folio
  whose flush matters for checkpoint retirement. DPT entries
  for the freed cluster stay pinned until flush + notify;
  round-232 re-dirty logic is the net. Watch log-fill in the
  burst fixture (mft_coalesce / round-232 shape) in phase 1's
  gate.
- **Leaked extent inode re-dirty** (§3.2): pre-existing,
  unchanged.
- **§3.6 forget gap**: unchanged (§5.2).
- **Cluster larger than folio** (8 KiB+ clusters; default
  4 KiB = folio): folio writeback never notifies or re-dirties
  (`nvcns == 0`, `mft.c:3561,3772`) and the coalescer silently
  skips regular-extent siblings in other folios of the cluster
  (`mft.c:935`) — pre-existing holes in flush retirement that
  deferral neither creates nor fixes, but a deferred slot in
  that geometry flushes without notification, so phase 1's
  burst/log-fill watch (§9 above) must include a large-cluster
  fixture or record the geometry as untested.
- **Destroy discards**: final address-space destroy drops
  still-dirty folios without writeback; unmount durability
  rests on sync + commit + force-evict completing first.
  Deferral adds the freed slot to what that sequence must
  flush — the clean-unmount pin (§8 phase 1) is the guard.
- **Async bio reality**: sync=0 write is inline in this port;
  on a real async kernel today's "synchronous" free write is
  actually async submission, so the tear window there is
  already racy in both directions. Deferral is correct under
  either model; do not claim the port's inline I/O as the
  semantics.

## 10. Open questions, with recommendations

1. **Predicate via ledger owner or a dedicated deferral-owner
   field?** Recommend ledger owner (exists, all carriers,
   round-200 precedent); dedicated field only if a carrier
   that frees extents is found without a ledger.
2. **Extent-only phase 1, or include base frees?** Recommend
   extent-only (§3.3); base is phase 3 evaluate.
3. **may-write IN_USE-clear allowance in phase 1 or only if
   phase 0 strands?** Phase 0 stranded (§8); include the
   allowance in phase 1.
4. **Clear `NInoDirty` on defer, or leave for write_inode?**
   Recommend clear (§2.1 step 4): folio is owner; a dirty
   extent inode blocks may-write and invites stale-mrec
   resurrection.
5. **Retire/narrow any force-write?** No (§6, round 247).
6. **GAPS.md line?** Check at implementation; the residual is
   recorded in REPORT.md and the R240 design, and this design
   does not assert a GAPS.md statement it cannot verify from
   the design clone.
