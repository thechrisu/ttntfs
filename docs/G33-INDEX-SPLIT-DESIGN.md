# G33 — stage the index-block split (AddIndexEntryAllocation replay refusal on a nearly-full index block)

Sweep item G33 (round 67 follow-up). Replay refuses an
AddIndexEntryAllocation when the target index block is the product of
a block split: the live path splits a nearly-full $INDEX_ALLOCATION
block and adds the entry to the new block, but the split itself is
never journaled, so the replay has no block to add to and refuses
the whole replay.

## 1. Measured root cause (round 88 probes)

Two independent constructions reproduce the refusal on the current
tree (head 3d80dc9, round 87), both deterministically.

### 1a. Clean root, 30 mkdirs (probe_r88b)

32 MiB mkntfs image, 30 subdirectories created in the root in one
go, raw crash snapshot (copy while mounted, no sync), direct
dry-run replay:

* Dry-run replay fails: err -22, analyzed 446, redone 304,
  last_error `lsn 0x82a43: index block fails validation`.
* The refused record: AddIndexEntryAllocation, target_vcn 1,
  attr_off 1984, entry `g00029` (96 bytes).
* The 29 preceding Adds target vcn 0 at attr_off 1240..3928
  (96 bytes each). The 30th add does not fit vcn 0
  (1232 + 29*96 = 4016 used of 4072; one more entry would be
  4112), so the live path splits vcn 0 and adds `g00029` to the
  new block vcn 1.
* The g00029 transaction's records (log walk): OpenAttrs,
  UpdateMappingPairs ($MFT $DATA), SetNewAttributeSizes ($MFT
  $DATA), SetBits (target 0x68, the new cluster's bit),
  Initialize + 5x CreateAttribute (record 15), UpdateResidentValue,
  AddIndexEntryAllocation (vcn 1, attr_off 1984), SetBits ($MFT
  $BITMAP), Commit. There is NO UpdateMappingPairs extending the
  root's $INDEX_ALLOCATION runlist to vcn 1, NO
  UpdateNonresidentValue carrying either block's contents, and NO
  $INDEX_ROOT record for the median the split inserted there.
* On disk the root's $INDEX_ALLOCATION is still vcn 0-0 (one
  block, LSN 0x0, used 1232, 13 entries — none of the 29 adds
  flushed). The replay's image of the attribute therefore has no
  vcn 1 at all: the handler reads the block at vcn 1 through a
  runlist that ends at vcn 0, gets zeros, and `check_index_buffer`
  fails (magic != INDX) → `INCOHERENT "index block fails
  validation"` (logfile_replay.c, the validation gate before the
  op switch).

### 1b. F27 construction (probe_r88c/r88d)

Same refusal from the round-67 construction (3000 x 8 KiB files,
unlink every other one, sync, then root mkdirs, raw snapshot):

* Refusal at batch 0: dry-run err -22, analyzed 814, redone 291,
  last_error `lsn 0x20b438: index block fails validation`.
* The refused record: AddIndexEntryAllocation, target_vcn 150,
  attr_off 1984, entry `d02990` — a fragmentation-phase file
  create, not a mkdir. Its transaction is one of the ~12 tail
  creates the post-fragmentation sync did not retire. The two
  preceding Adds target vcn 149 at attr_off 3808 and 3904;
  vcn 149 is full, so the live path splits it and adds `d02990`
  to the new block vcn 150. Same shape as 1a, at scale (150
  blocks, not 2).

### 1c. What the item text described vs what reproduces

The item text cites the Add's own bounds check (`used + esize >
total`, e.g. 3992 + 96 > 4072) with "the on-disk block already
has the entry but the LSN skip doesn't trigger". That is a
different refusal site (the Add's `bad_ib`, logfile_replay.c)
from the one that reproduces here (the validation gate,
`check_index_buffer` / `check_if_alloc_index`). The two are
related but distinct, distinguished by flush timing:

* (B) Split not journaled (this round): the split's new block
  does not exist in the replay's image at all — the refusal
  above. Deterministic in both constructions.
* (A) LSN stamp gap (separate, §6): the live path never stamps
  an $INDEX_ALLOCATION block's LSN at commit (only MFT records
  get MR_LSN stamps in journal.c; the only live INDX LSN write
  is `ib->lsn = 0` in `ntfs_ib_alloc`, core/ntfs/index.c:993).
  When a block IS flushed after its add and the Add record is
  still in the redo range, the replay's LSN skip
  (`lsn_already_applied`, logfile_replay.c) cannot fire, so the
  replay re-adds an entry that is already on disk — a duplicate
  when there is room, the `used + esize > total` refusal when
  the block is nearly full. Reachable in principle; not yet
  reproduced (the split refusal fires first in every
  construction tried, since the replay stops at the first
  refusal). §6 records the verification plan for (A) after this
  fix lands.

The fix below addresses (B). It also removes (A) for split
creates (the Add is subsumed by the new-block write, so there
is no Add record to re-apply). (A) for plain (non-split) Adds
DID reproduce in this round (see §6) and is fixed here too:
a commit-time LSN stamp plus a replay-side idempotency check
(§2f).

## 2. Fix: stage the split

Follow the F23 spill pattern (round 63): snapshot before the
live add, stage after it. The create path already snapshots
the $INDEX_ROOT before the add
(`ntfs_journal_snapshot_index_root`, only when the parent has
no $INDEX_ALLOCATION); a split needs the same treatment for a
parent that HAS one.

### 2a. Snapshot (new `ntfs_journal_snapshot_index_split`, before the add)

Called from `__ntfs_create` next to the root snapshot, only
when the parent has an $INDEX_ALLOCATION. It captures, into
new `snap_split_*` fields on `struct ntfs_journal_txn`
(separate from `snap_root*`, which the spill staging gates
on — see §2d):

* The $INDEX_ROOT $I30 value bytes (pre-split, for the median
  record's undo).
* The $INDEX_ALLOCATION attribute's mapping-pairs bytes +
  sizes (allocated / initialized / data / compressed) +
  attribute offset in the record (pre-split, for the pairs and
  sizes records' undos and the roff-shift guard).
* The target leaf block's bytes (pre-split, for the old-block
  record's undo) and its vcn. The target block is found by a
  lookup for the entry's insertion position
  (`ntfs_index_lookup`, expecting -ENOENT) — the same
  positioning `ntfs_ie_add` relies on internally. The bytes
  are read via `ntfs_inode_attr_pread` on the IA inode and
  deprotected with `post_read_mst_fixup` (the page cache holds
  the USA-protected bytes; the staged record must carry the
  deprotected bytes, as the spill's `icx->ib` copy does).
* The lookup runs the same collation pre-check as
  `stage_index_entry_allocation` (illegal names → -ENOENT, skip
  the snapshot) so it can never turn a bad name into
  `ntfs_error` / remount-ro.

Any snapshot failure returns -ENOENT and the create proceeds
unjournaled (the existing fallback), exactly as a root
snapshot failure does.

Cost: one extra index lookup per create into an IA-backed
directory (the staging already does one after the add, and
the live add does one internally). Correctness first; the
cost is one B-tree descent, not a scan.

### 2b. Staging (new `stage_index_split`, after the add)

Called from `stage_index_entry_allocation` when the looked-up
entry sits in a block that did not exist at snapshot time
(the entry's block vcn != the snapshot target vcn). It
stages, in this order (the order is load-bearing, §2c):

1. UpdateResidentValue on the $INDEX_ROOT value (redo =
   post-split root bytes from the live record, undo =
   snapshot root bytes). The median the split inserted.
2. UpdateMappingPairs on the directory's $INDEX_ALLOCATION
   (redo = post-split pairs from the live record, undo =
   snapshot pairs). Extends the runlist to the new block.
   Mirrors `stage_mft_attr_seg`: the pairs/sizes are the live
   bytes read from the record, never reconstructed; the
   record offset may move, but only by the root growth staged
   in (1) — any other shift aborts (-ENOENT).
3. SetNewAttributeSizes on the $INDEX_ALLOCATION (redo =
   post-split sizes, undo = snapshot sizes). The attribute
   grows by one block.
4. UpdateNonresidentValue on the OLD block (redo = post-split
   old-block bytes, undo = snapshot target-block bytes) via
   `ntfs_log_txn_update_nonresident_undo` (the real-undo
   variant from round 67, F27). The old block's bytes are read
   live after the add via `pread` + `post_read_mst_fixup`.
   The undo is load-bearing: unlike the spill's fresh block,
   the old block persists, so a rollback must restore the
   moved entries or they are lost.
5. UpdateNonresidentValue on the NEW block (redo = post-split
   new-block bytes from `icx->ib`, including the new entry, so
   the Add is subsumed and NOT staged; undo = Noop via
   `ntfs_log_txn_update_nonresident`). The paired SetBits
   undo (already staged by the cluster-allocation staging)
   frees the cluster on rollback, so the contents are
   irrelevant there — the spill's justification, verbatim.

The new block's LCNs come from the IA runs (one LCN per
cluster, as the spill does); `ntfs_log_writer_set_bytes_per_index`
is set for the attribute (the spill's USA fixup note applies
identically — the replay reads `max(dlen, bytes_per_index)`
bytes and re-protects the whole block).

### 2c. Why this order

* The root record must come first: it grows the record and
  shifts the $INDEX_ALLOCATION attribute's offset. The pairs
  and sizes records are staged with the POST-growth offset
  (read live after the add), so the replay applies them
  against the already-grown record. (The spill stages the
  root first for the mirror-image reason: the IA's offset
  lies inside the old larger root.)
* The pairs record must precede the block writes: the
  replay's `oa_load` reads the attribute's runs from the
  record as it stands when each record applies, so the
  block writes resolve vcn N only after the pairs record
  has extended the runlist.
* Rollback (reverse order) restores the pre-split state:
  new-block contents irrelevant (cluster freed by the
  SetBits undo), old block restored by its real undo, sizes
  and pairs restored, root restored.

### 2d. Guards: when the split cannot be described, abort

`stage_index_split` returns -ENOENT (create proceeds
unjournaled) when any of these holds — never stage a
half-described split:

* The IA pairs gained != 1 vcn (a cascading split: the
  median's insertion split the parent too, allocating more
  than one new block).
* The entry's block is not the new block, or the new block's
  vcn is not the pairs' new vcn.
* The root's post-split bytes are not the snapshot bytes
  plus exactly one median entry (a parent-block split
  instead of a root median, or the root could not grow).
* The old block's post-split bytes are not a prefix of its
  snapshot bytes (the cut did not just truncate the tail).
* The snapshot fields are absent (snapshot skipped or
  failed).

The spill gate in `stage_index_entry_allocation`
(`snap_root_ok && block_vcn == 0`) is unchanged: the split
snapshot lives in separate `snap_split_*` fields, so a
plain Add to block vcn 0 of an existing IA can never be
mistaken for a first spill.

### 2f. The LSN stamp gap (A): fixed in this round (§6)

(A) reproduced in the F27 construction (d02991, LSN 0, block
already containing d02991–d02999) and is fixed here by two
independent mechanisms:

* Commit-time stamp. `ntfs_journal_create_commit` stamps the
  touched $INDEX_ALLOCATION blocks' LSNs with the
  transaction's `last_lsn` (`record_stamp_ib` /
  `stamp_index_block_lsn`, core/vfs/journal.c): the block's
  LSN is written with `ntfs_attr_iget` + `pwrite` at
  `vcn * block_size + 8` (bytes 8–15 are not USA slots).
  Covered: plain Adds, split old + new + parent blocks, and
  first-spill vcn 0. The stamp makes the replay's LSN skip
  (`lsn_already_applied`) fire for an already-flushed block.
* Replay-side idempotency. `index_entry_already_present`
  (core/logfile/logfile_replay.c) skips an Add whose entry
  (file mref + parent mref + name) is already in the target
  block, instead of duplicating it or refusing. This covers
  the case where the stamp did not reach disk (crash between
  stamp and flush) and is the defence in depth.

Both are needed: the stamp is the primary fix (it also keeps
the block's LSN honest for later transactions); the
idempotency check is what makes a nearly-full block safe
when the stamp is absent.

### 2g. Implementation notes (as landed)

* `pairs_grew_by_one_run` decodes both runlists into arrays
  (`pairs_decode_runs`, `PAIRS_MAX_RUNS` 512) and diffs them,
  so it handles an appended run, an extended last run, and a
  hole-fill / reused-freed-vcn (sizes guard accepts
  grown-by-one-block OR unchanged).
* `stage_index_split` derives `new_vcn` from the pairs
  (not from the snapshot data size) and handles the entry in
  either block: when the entry stays in the old block it
  preads the new block for the staging image.
* Entry-in-old-block split detection uses the new helpers
  `ia_grew_by_one_block` + `old_block_shrank`.
* Median into an intermediate parent block (not the root)
  IS in scope: the parent block is staged as an intermediate
  parent (via the `parent_block_median_len` diff). Cascading
  splits (parent splits too) are still out of scope (§2d).

### 2h. Bitmap stages (found by ntfsck, round 88)

The split staging initially omitted two bitmap updates and
the replayed image failed ntfsck (exit 4): "Index allocation
subnode of inode(5) is in not allocated bitmap cluster" and
"Checked index bitmap and on disk index bitmap are
different". Both are staged in `stage_index_split` after
the new-block record:

* $Bitmap SetBits for the new block's cluster(s)
  (`stage_bitmap_range_txn`, one SetBits per contiguous run
  of the new block's LCNs — the round-53 leg-C pattern, same
  as the $MFT-extension bitmap staging and the spill's
  per-run SetBits). The IA $DATA extension allocates the
  clusters but the journal records only the pairs/sizes, so
  without this the replayed $Bitmap marks them free. (An
  earlier draft of this doc claimed the cluster-allocation
  staging already covered this — it does not for the split's
  new block; the SetBits in the measured transactions
  covered the $MFT growth, not the IA block.)
* $IA $BITMAP bit for the new vcn (UpdateResidentValue on
  the $BITMAP $I30 attribute: new = live bytes with the bit
  set, old = live bytes with the bit cleared — the bit was
  clear before the split, the block is newly allocated). The
  live split sets the bit with a raw pwrite (`ntfs_ibm_set`),
  which is not journaled. Aborts to unjournaled if the
  bitmap would need to grow (the bit's byte is past its
  length) or the bit is not set live.

With these, the clean-root replayed image is ntfsck-clean.

### 2e. What is NOT staged here

* The $MFT $BITMAP SetBits for the new MFT record and the
  $MFT extension records: already staged, untouched.

## 3. Scope and non-goals

* Create path only (`__ntfs_create` → `ntfs_index_add_filename`).
  Rename and unlink also add/remove index entries and can
  split (rename-into-a-full-directory spill is already a
  known follow-up); they stage through different sites
  (`stage_index_entry_root` / delete paths) and are out of
  scope for this round — a split there still aborts to
  unjournaled via the existing -ENOENT fallback if it cannot
  be staged, and is a candidate follow-up item.
* Cascading splits (parent splits too) abort to unjournaled
  (§2d); staging them is a follow-up if a construction is
  found.
* Median into an intermediate parent block IS in scope
  (§2g): the parent block is staged as an intermediate
  parent. The remaining gap is the unlink side (§7).
* No log-format change. `fskit/` untouched.

## 4. Test

New test in `core/tests/test_journal.c`
(`test_create_journaled_index_split`), mirroring the
F27/F28 construction at small scale so it runs fast:

* 32 MiB image; create subdirectories in the root in small
  batches (no sync between batches); after each batch take
  a raw crash snapshot (copy while mounted, no sync) and
  replay it with `ntfs_logfile_replay_device`.
* The batch that splits the root's first index block is the
  discriminating one: pre-fix the replay refuses (-22,
  `index block fails validation`); post-fix it succeeds.
* Post-replay assertions: every created subdirectory is
  present (lookup after mount), the replayed image is
  ntfsck-clean, and a second replay redoes 0 records.
* A cut-point sweep over the split transaction (the F27
  test's pattern): at every cut, replay converges and the
  entries present after replay are a prefix of the created
  ones (no duplicates, no orphans).
* Negative control: the fix reverted (staging files
  restored to main blobs, tests kept) — the split-batch
  replay fails -22 and the post-replay lookups fail.

Also re-run the F27-style probe (probe_r88c: fragmentation
+ batches) as the large-scale check: pre-fix it refuses at
batch 0 (`d02990`, vcn 150); post-fix it must replay clean
through all batches. As landed it advances to batch 2
(`g00011`, vcn 150, `used 3992 + esize 96 > total 4072`)
and stops there — see §7; the clean-root test above is the
discriminating G33 test, and the F27 probe's remaining
refusal is a separate unlink-journaling gap, not a split
staging failure (135 splits stage successfully, err 0).

## 5. Settled decisions

Unchanged: D1, F24 eager-set/lazy-clear, errseq, MR_LSN
stamp, list-growth journaling, F28 refresh + §7 fix,
F29 contract, C9 gate, C10 flags-source, round-71
highest_vcn, C11 xattr snapshot, C12 $FILE_NAME times,
C13 $O comparator, round-74 reparent fix, D14 relocation,
D15 rename lock order, D16 resident iomap lock, E17
reparent grow-before-header, G30 incremental reserve,
G31 zone-end scan bound, G32 extent index-root resolution
+ SetBits relative-bit fix.

## 6. The LSN stamp gap (A): reproduced and fixed in this round

(A) DID reproduce in the F27 construction: record d02991
(LSN 0, block already containing d02991–d02999) refused
with `used + esize > total` because the live path never
stamped the $INDEX_ALLOCATION block's LSN, so the replay's
LSN skip could not fire. Fixed in this round (§2f) by the
commit-time stamp (`record_stamp_ib` / `stamp_index_block_lsn`)
plus the replay-side idempotency check
(`index_entry_already_present`). The clean-root probe
(probe_r88b) verifies both: replay err 0, 450 analyzed /
310 redone, no duplicate entries.

## 7. Follow-up: unlinking $INDEX_ALLOCATION-block entries is not journaled

The F27-style probe (probe_r88c) still refuses at batch 2
(`g00011`, vcn 150, `used 3992 + esize 96 > total 4072`).
Diagnosis (round 88, batch-2 snapshot `ttntfs-r88c-24827-snap.img`):
the replay's vcn 150 holds d02970–d02990 (21 entries, both
odd and even) at the point d02991's Add is processed, while
the on-disk block holds only the odd ones (d02971–d02999).
The 21-entry image comes from a split record staged before
the unlinks; the unlink of an IA-block entry stages only
DeleteIndexEntryRoot (the root entry), never a delete for
the IA block, so the replay resurrects the unlinked even
entries (d02970, d02972, …, d02990) and the block overflows
on the later mkdir Adds. The duplicate check is correct
here: d02991 genuinely is not in the replay's block at that
point, so it is added (not skipped). The fix is to stage a
DeleteIndexEntryAllocation (or equivalent) when an unlink
removes an entry from an IA block — same pattern as the
split staging (§2), separate round. This gap is distinct
from G33's split staging (135 splits stage successfully,
err 0) and does not affect the clean-root construction,
which has no unlinks.

## 8. Round-91 status: RESOLVED — G33 landed (split staging + G48 + G50 + G32 counts + the test_alloc fix); the round-90 BLOCKED state below is history

Round 90 completed G48, G50 and the G32 counts fix, and
test_journal is 9579 checks, 0 failures — the round-88 count,
so the +36 check-count delta round 89 noted (9615 vs 9579) is
gone: it was an artifact of the incomplete G48 (the sizes
records targeting the last segment, whose sizes are 0, changed
the walk counts). But the pre-push gate is red: test_alloc
fails deterministically (reserve-organic fixture build,
test_alloc.c:2815), and the tree must not be pushed while a
pre-existing suite regresses. Do NOT push this round until
test_alloc passes.

* F28 (`test_mft_segment_mid_replay`): n01750 present after
  replay. Root cause was the G48 sizes half, not the pairs:
  the last-segment resolver (round 90, first half) staged
  the split's pairs against the last segment correctly — the
  replay wrote record 9050 with correct bytes (pairs 336–379,
  highest 379) — but the sizes were staged against the last
  segment too, whose sizes are 0 (extent segments carry 0;
  the whole-attribute totals live in the FIRST segment,
  lowest_vcn 0, in the base record). Record 5's $IA stayed at
  alloc=data=init=1490944 (364 clusters, the pre-split
  total) while the pairs covered 380 vcns, so ntfsck saw
  data_size past the pairs and the tail IA blocks (vcn 364+)
  were unscannable — 5923 errors, all tracing to that one
  stale data_size. The fix stages the sizes against the
  FIRST segment (`snap_split_ia_first`, new txn field;
  `ia_grew_by_one_block` and the stage sizes guard now read
  the first segment). The log carries no sizes record for
  record 5's $IA at all — the 16 vcn-2262 sizes records were
  the last segment staging 0 → 0 (no-ops). Single-segment
  IAs are unchanged by construction (first == last).
* List growth (`test_create_journaled_list_growth`):
  replayed non-resident snapshot now ntfsck-clean. Root
  cause was G50, not the list: the last phase-N create failed
  -ENOSPC at commit after the live index add, and
  `__ntfs_create`'s err_out freed the MFT record without
  removing the live-added entry, leaving a dangling
  f.txt→6440 entry (ntfsck "Index entry is corrupted" in
  parent 6439). The fix tracks `index_added` and removes the
  entry in err_out right after the journal abort (reverse
  order), same pattern as `ntfs_link`'s rollback; a removal
  failure is reported but does not mask the original error.
  Negative control (rollback removed): exactly the ntfsck
  check fails (exit 4).
* G32 (`test_g32_index_root_extent_journaled`): counts now
  pass with the new bound diff ≤ splits + 2 (alloc 114, root
  120, splits 4, diff 6). Splits are counted in the log walk
  by the split's new-block record — UpdateNonresidentValue
  on the $INDEX_ALLOCATION (ta 0x90) with a LOP_Noop undo.
  The root-median signal (UpdateResidentValue on 0x18 with
  an AT_INDEX_ROOT redo) was measured and rejected: it reads
  0 here, because most splits send their median to an
  intermediate block, not the root (the design note's
  "AT_INDEX_ROOT (0x90)" first word was also wrong — the
  value starts with the indexed type 0x30; neither 0x30/1
  nor 0x90/1 matched). The slack is 2: one for the
  log-window start boundary, one for the residual split-guard
  aborts (G49). Negative control (bound back to ≤ 1): exactly
  the counts check fails.

G48's honest limitation stands: a split reusing a freed vcn
in a NON-last segment still aborts (only the last segment's
pairs/sizes are snapshotted). The sizes are now
first-segment-scoped; only the pairs remain last-segment-scoped.

### 8a. The test_alloc blocker (round-88 G33 staging regression)

Pre-push 7/8: only `ci.sh --quick` failed (1114 s). Plain
ctest 21/22 — `alloc` fails (735 checks, 1 failure,
reserve-organic fixture build, test_alloc.c:2815). UBSan
ctest 20/22 — `alloc` fails the same way, plus `crash`
SEGFAULT (does NOT reproduce standalone under UBSan — load
flake, see below). The alloc failure reproduces standalone
and deterministically, on a clean rebuild.

Bisect (all with clean rebuilds — an early "round-88 passes"
reading was a stale-binary artifact, and a "G50 is the cause"
reading fell with it; the `cmake --build --target test_alloc`
incremental step did not reliably relink libntfscore.a, so
every bisect step below was re-verified with the binary
removed first):
* round-87 main blobs (journal.c, namei.c, logfile_replay.c):
  test_alloc PASSES.
* round-88 full tree (journal.c, namei.c, logfile_replay.c,
  journal.h from tmp/r89-backup): test_alloc FAILS.
* round-88 + main logfile_replay.c: FAILS (replay exonerated).
* round-88 journal.c + main namei.c + main logfile_replay.c:
  PASSES. So the trigger is round-88's namei.c — the single
  hunk that calls `ntfs_journal_snapshot_index_split` in
  `__ntfs_create` before the index add. With main namei.c the
  snapshot is never taken, the staging never runs, and splits
  go unjournaled (the pre-G33 behaviour) — no corruption.

Failure mode: during the fixture build (700 x 32 KiB creates,
every other deleted, unmount, remount, empty creates to
20000), a non-resident attribute write fails -EIO
(`__ntfs_inode_non_resident_attr_pwrite`), `ntfs_mapping_
pairs_decompress` reports "LCN >= nr_clusters", and
`__ntfs_bitmap_set_bits_in_run` fails "Failed to map first
page (error -5)". The volume goes read-only; a later mount
fails "cannot mount read-write because $LogFile is not
clean", so the fixture build returns -1. The corruption is
in the $IA/$Bitmap pairs path — the split staging's snapshot
or staged records (pairs, sizes, SetBits) are the only new
writers there. The exact bad record is NOT yet identified:
candidates are the staged pairs (wrong segment's pairs, or
a pairs record whose LCNs are stale at staging time) and
the staged SetBits (wrong bits, corrupting $Bitmap on
replay). A probe that dumps the root $IA pairs and $Bitmap
after each remount in the fixture-build pattern is the next
step; it belongs to a dedicated round, not this one.

The crash SEGFAULT (UBSan, gate only) does not reproduce
standalone (ctest crash under UBSan exit 0). It is the
load-flake class (round-74 rule territory), not a
deterministic defect — but it cannot be claimed as such
until a full green ci.sh exists, which the alloc failure
blocks. Re-run the gate once the alloc bug is fixed.

### Round 91 — RESOLVED (4 Dec 2026): the staged split records were innocent

The blocker is fixed and the G33 work is pushed in the round-91
commit. The bisect's blame of round-88's `namei.c` was a trigger,
not a cause: with the snapshot call present, splits are staged and
the log fills; with main `namei.c`, splits go unjournaled and the
log stays small. The staged pairs / sizes / SetBits records were
never corrupt — on-disk dumps through batch 71 were clean, and
the log was filling because its oldest LSN never advanced.

Root cause, measured with temporary printk instrumentation (all
removed; probe `probe_r91a.c`, logs `r91-*.log`): a dirty-page-
table entry for `$MFT:$DATA` page 163 (records 652–655) pinned
`first_lsn` at the Initialize LSN `0xbf13c` from batch 4 onward.
The entry never retired because the flush notification for its
cluster never fired after the entry was created: record 655's
single-record write was notified only if no sibling in the
cluster was dirty, and record 653's inode still carried a stale
`I_DIRTY_DATASYNC` — its `$MFT` record was already on disk
(`NInoDirty` clear, `I_DIRTY_SYNC` clear, on-disk record 653
reads `e01015`); only the VFS datasync flag lingered, because
the VFS clears it only when writeback runs the inode through
`->write_inode`.

Fix (`core/ntfs/mft.c`, `mft_cluster_other_dirty`, one line):
drop `I_DIRTY_DATASYNC` from the dirty test, keeping
`NInoDirty` and `I_DIRTY_SYNC`. `mark_mft_record_dirty()`
always sets `NInoDirty` alongside `I_DIRTY_DATASYNC`, so a
record with unwritten `$MFT` bytes always carries `NInoDirty`
until written; `I_DIRTY_DATASYNC` alone is the file-data
datasync flag, not a signal of unwritten `$MFT` bytes. The
guard's only caller is the single-record flush notification
in `write_mft_record`; the round-76 evict hole (guard blind
to an evicted inode) is unaffected.

Evidence (ctest env): `test_alloc` 739 checks, 0 failures
(was 735/1; +4 is the fixture now completing), plain and
UBSan, both 22/22; `test_journal` 9615 checks, 0 failures
(clean-split, F28, G32, list-growth ntfsck clean). Negative
control: reverting the one line reproduces 735/1; restoring
it byte-identical (sha256-verified) returns 739/0. The UBSan
`crash` SEGFAULT from round 90 did not recur (crash passed
in 149.82 s under UBSan). Pre-push 8/8 green (1103 s).

Count note: `test_journal` reads 9615 here, not the 9579
round 90 recorded as the baseline. The count varies run to
run between 9579 and 9615 on identical trees — round-90's
own logs contain both values, and round 91 measured 9615
on the fixed tree and on the reverted tree alike, always
with 0 failures. The 9579 figure was one run's count, not
a stable baseline; the count is not a pass criterion, the
failure count is. The exact 36-check source was not pinned
down (same 61 test functions run in both counts; no
per-record CHECK loop accounts for it); it is recorded
here rather than claimed resolved.

Follow-up (not in this fix): `ntfs_may_write_mft_record`
still uses `I_DIRTY_DATASYNC` in its skip test, so the folio
path still blocks the cluster notify for a DATASYNC-only-
dirty sibling; the single-record notify now retires the
entry, but the two sites encode the same predicate and
should be reconciled in a later round if it ever pins again.

## 9. Open: G49 — split-staging guard redesign (separate round)

The guard aborts are the remaining split-staging gap. A
temporary round-90 measurement on the G32 fixture read 1
reparent abort (root shrank 368→56 — the reparent stub,
`ntfs_ir_reparent` evacuating the root into a new IA block)
and 10 sizes-guard aborts (cascading split: the IA grew by
2 clusters, the parent split too), 0 pairs-guard aborts.
In F28 phase N round 89 measured 61 guard aborts. Each abort
drops the Add and the create proceeds unjournaled, so those
entries are lost on a crash before sync. The fix is the
guard redesign from the round-89 investigation: generalise
the pairs diff to a list of new blocks (N = 1 or 2), handle
the reparent stub (root becomes a 56-byte stub, the evac
block holds the old root entries + median) and the cascade
parent (itself a split block, staged with live bytes + Noop
undo), with a range-based entry diff and a multiset-diff
helper for the checks. Ordered force-write of the split was
considered and REJECTED as a fallback (no atomicity — a
crash mid-force leaves an inconsistent on-disk index the
log cannot repair). When G49 lands, the G32 bound (§8)
should tighten from splits + 2 to splits + 1.
