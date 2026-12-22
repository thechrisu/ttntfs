# Journaling the $INDEX_ALLOCATION link add for rename — design

Round-257 follow-up (b), carried through rounds 258–259. Round 261.
Design only; no driver code changes in this round.

## 0. Summary

Rename already journals — through the unlink carrier, in live
order: the replaced target's removal (staged by `ntfs_delete`
itself), the link (`ntfs_journal_rename_stage_link`: a
CreateAttribute for the new $FILE_NAME plus an
AddIndexEntryRoot for the new entry), then the old name's
removal. The hole is exactly one staging helper:
`stage_link` finds the new entry only in the destination
directory's $INDEX_ROOT (`find_index_entry_by_key` on the base
record). When the entry lands in an $INDEX_ALLOCATION block —
the root directory once it has grown an IA, any big directory —
the lookup misses, staging returns -ENOENT, the whole
transaction aborts (discarding the already-staged target-delete
records), and the rename proceeds unjournaled. Round 257
measured the consequence (crash copy after the rename returned
replayed to ntfsck 4, new name pointing at the freed target
record) and landed the contained fix: an op-end force-write
gate (`mutated && !journaled_commit`) so the after-state lands
before rename returns. Two residuals remain, both recorded in
round 257: the in-mutation crash window (a crash between the
target's evict free reaching disk and the force-write), and
the held-target shape (target still open elsewhere evicts
outside the flush; orphan/bitmap-leak until writeback, index
already landed).

**Verdict: journal the IA link add by reusing create's
snapshot-diff machinery, generalised carrier-agnostically, in
three implementation phases — plain IA Add first, then spill,
then split/cascade — with every shape create cannot describe
failing closed to today's abort + round-257 force-write.**
No new replay opcodes are needed: AddIndexEntryAllocation,
whole-block UpdateNonresidentValue, whole-value
UpdateResidentValue (root), UpdateMappingPairs,
SetNewAttributeSizes, SetBits/ClearBits and CreateAttribute
(IA/$BITMAP on spill) all exist and are proven by the create
class. The delete halves of rename need nothing new: target
and old-name deletes already stage IA deletes, separator
promotions and split-on-promotion through the unlink carrier
(rounds 109/125/135/141/142/161/166), and round 258 completed
their cluster-clear staging.

Four scoping decisions, each argued below:

1. **Snapshot immediately before the link, inside
   `__ntfs_link`, not at rename begin.** Create's split/spill
   staging is a diff against a pre-add snapshot; the diff
   baseline must be the destination index as it stands after
   the target delete and before the link add, or the diff
   would try to describe the target delete a second time.
   The snapshot also needs the $FILE_NAME key, which only
   exists inside `__ntfs_link` (it builds `fn` there).
   Thread the carrier (`struct ntfs_journal_unlink **`) into
   `__ntfs_link`; snapshot after `fn` is built, before
   `ntfs_index_add_filename`. A snapshot failure aborts the
   transaction and the link proceeds unjournaled — it never
   fails the rename.
2. **Extract, don't duplicate.** Create's snapshot fields and
   staging functions are typed on `struct ntfs_journal_txn`.
   Copying them into the unlink carrier would duplicate the
   split staging (~1,500 lines with the G40a/b/c validators)
   and guarantee drift. Extract the snapshot state into an
   embedded `struct ntfs_index_snap` and make the staging
   functions take a small context (volume, log transaction,
   snapshot, stamp list). Mechanical, behaviour-preserving
   for create, gated as its own phase.
3. **Plain Add before split/spill.** The common IA shape —
   entry lands in an existing leaf, no split, no spill — is
   most big-directory renames, including the round-257 root
   overwrite tear. It needs the snapshot only to *detect*
   split/spill and fail closed; staging is one
   AddIndexEntryAllocation record. Spill (destination has no
   IA and the root overflows) and split/cascade follow,
   reusing create's staging wholesale.
4. **No force-write gate retired.** The round-257 gate stays
   as the net for every fail-closed shape; the round-203
   allocation/extent-growth gate stays as belt-and-braces on
   journaled shapes, as in every other carrier. Narrowing is
   a later evaluate-only question (§8).

One adjacent finding from the audit, flagged for phase 0:
**`ntfs_journal_rename_commit` does not stamp IB_LSN or the
root-extent MR_LSN**, although rename's delete halves can
already stage DeleteIndexEntryAllocation and extent-root
records into the same carrier whose `stamp_ib` /
`root_stamp_mref` lists the unlink commit stamps. Whether
that is a live tear today (post-commit IA flush + crash
re-applying an offset delete) or covered by replay's
identity compare (round 258) must be measured; phase 1 adds
the stamps regardless, via a commit helper shared with
unlink (§5.3).

**Clone-base note.** Written in the design clone, whose tree
predates rounds 257–259 (no `mutated`/`journaled_commit`
tracking in `namei.c`, no `stage_record_cluster_clears`, no
`oa_dead_incarnation`; the R251 doc is at its round-251
state). Code citations and line numbers are the design
clone's tree. Behaviour of rounds 257–259 is taken from
REPORT.md in the main clone (read-only this round). Live
fork head at design time: `b1ff61d06c64` (round 259).
Re-verify every citation at merge and at each phase; expect
drift in `namei.c` (round-257 gate), `journal.c` (round-258
cluster clears) and `logfile_replay.c` (round-259).

## 1. The hole, exactly

### 1.1 Rename's transaction today

`__ntfs_vfs_rename` (`core/vfs/namei.c:1980` in the design
clone) begins an unlink-carrier transaction before the mrec
locks (lock order: `log_txn_lock` then `mrec_lock`), then,
locks held throughout:

1. Target removal, when renaming over an existing inode:
   `ntfs_delete(new_ni, new_dir_ni, uname_new, …, &ut)`.
   `ntfs_delete` stages as it mutates: index delete
   (root, IA block, or separator promotion), $FILE_NAME
   DeleteAttribute (DOS+WIN32 pair as two pairs), $R entry
   removal at link-count 0, Deallocate + $MFT:$BITMAP
   ClearBits per record, and since round 258 volume-$Bitmap
   ClearBits over every non-resident attribute run.
2. The link: `__ntfs_link(old_ni, new_dir_ni, uname_new, …)`
   builds the new $FILE_NAME value, adds the index entry
   (`ntfs_index_add_filename`), then adds the $FILE_NAME
   attribute and bumps the link count. Note the live order
   is index first, attribute second — the reverse of
   create.
3. Link staging: `ntfs_journal_rename_stage_link(ut, old_ni,
   new_dir_ni, uname_new, …)` (`core/vfs/journal.c:13710`).
   It finds the new $FILE_NAME in the moved file's base
   record by name **and parent** (a cross-directory rename
   to the same name briefly holds two), stages
   CreateAttribute with RESIDENT_ATTR_IS_INDEXED set on the
   copy (the replay's link-count bump keys on it), then
   finds the index entry by key in the destination's
   $INDEX_ROOT and stages AddIndexEntryRoot.
4. Old-name removal: `ntfs_delete(old_ni, old_dir_ni,
   uname_old, …, &ut)`, staging as in step 1. On failure it
   tries to delete the new name instead (rollback), also
   through `&ut`.
5. Commit at `err_out`, locks still held:
   `ntfs_journal_rename_commit` appends, stamps MR_LSN into
   moved/old-dir/new-dir/target records and $Reparse's
   record, ends the abort-undo ledger, lowers the WAL gate.

Any staging failure anywhere aborts the transaction
(`ntfs_journal_unlink_abort`: compensating undo appended for
the ledger's allocations, round 203) and the rename proceeds
unjournaled. Since round 257 the op-end force-write gate
then lands IA pages, layout, participant records and both
bitmaps, with a second layout+bitmap flush after the iputs
so the target evict free's bitmap clears land.

### 1.2 Where stage_link aborts

`find_index_entry_by_key` scans only the base record's
$INDEX_ROOT value. It returns -ENOENT when:

- the entry landed in an $INDEX_ALLOCATION block (the
  subject of this design);
- the $INDEX_ROOT itself lives in an extent record
  (D14 relocation; create resolves the root through the
  $ATTRIBUTE_LIST, `resolve_index_root` — rename does not);
- the root attribute is absent/non-resident/corrupt.

The CreateAttribute half has already been staged when the
index half misses; the abort discards it along with the
target-delete records. Nothing is half-journaled — the
failure mode is all-or-nothing — but "nothing" includes
shapes whose delete halves were fully describable.

Round 257's probe matrix (REPORT.md round 257): after-copy
tear for root overwrite, subdir→root, listed target,
empty-dir target, symlink target, big-subdir IA overwrite,
held target at evict; clean for subdir overwrite and
root→subdir (journaled — entry in root), no-target and
hardlink target (lost but consistent). The destination
directory having an IA is the whole discriminator; the root
directory acquires one early in a volume's life, so in
practice most overwrites in `/` and in any grown directory
are unjournaled today.

### 1.3 What journaling buys, precisely

- **In-mutation window closed for journaled shapes.** With
  the transaction describing target delete + link + old
  delete, a crash anywhere before commit replays to pre-op
  state (undo of the ACTIVE transaction / redo-then-undo
  sandwich), and after commit to post-op state. The
  round-257 window — target evict free durable, index and
  records dirty — exists only because the log describes
  nothing. (Extent frees inside the mutation are already
  deferred behind the WAL gate by round 254 when the
  freeing thread owns the transaction; base frees at evict
  are described by the staged Deallocate, round 256.)
- **Held-target residual closed for journaled shapes.**
  The staged Deallocate + cluster ClearBits (round 258)
  describe the target's free at link-count 0; replay
  applies them after a crash whether or not the still-open
  target ever evicted. The live evict, when it eventually
  runs, writes the same end state. Subject to the phase-0
  probe of evict-after-commit ordering (§9).
- **Abort-undo composition for free.** Allocations the
  link makes (IA block clusters on split/spill, $IA $BITMAP
  growth, an extent record) are already recorded in the
  abort-undo ledger installed at unlink begin (round 203);
  a staging abort already appends the compensating undo and
  the force-write already forgets it. Journaling the add
  changes only whether the staged records commit.

What it does not buy: atomicity of case-only rename (two
transactions via a temporary name, unchanged), $SI
mtime/ctime journaling (the standing setattr-class gap),
or anything for shapes that still fail closed (§7).

## 2. Create's machinery, audited

Create journals the same index add in three shapes,
selected after the live add by where the entry landed
(`stage_index_entry_allocation`, `journal.c:2786`):

- **Plain IA Add** (round 53): lookup by $FILE_NAME key
  through an index context, AddIndexEntryAllocation at the
  entry's offset in its block, IA opened in the writer
  (`ntfs_log_writer_open_attr`, deduped by type/file
  ref/name), block recorded for commit-time IB_LSN stamp.
  Collation pre-check first: a name the filename collation
  rejects must never reach `ntfs_index_lookup`, which would
  `ntfs_error` and remount read-only; such names abort to
  unjournaled.
- **Spill** (round 63, F23): destination had no IA; the add
  overflowed the root into a fresh block 0.
  `stage_index_spill` (`journal.c:9683`) stages the whole
  transformation: root shrink (whole-value
  UpdateResidentValue, old from the pre-add snapshot),
  CreateAttribute for $INDEX_ALLOCATION and its $BITMAP
  (targeting whichever record holds them), whole-block
  UpdateNonresidentValue for block 0 (subsumes the Add),
  volume-$Bitmap SetBits for the block's clusters, $IA
  $BITMAP bit, and — when the directory has an
  $ATTRIBUTE_LIST — the list value update (round 138;
  resident list at snapshot aborts). Bytes-per-index is set
  on the writer's open attribute so replay re-protects the
  whole block.
- **Split** (round 88, G33; cascade/reparent round 145):
  the add split an existing leaf, possibly cascading.
  `stage_index_split` (`journal.c:8216`) diffs live state
  against the pre-add snapshot and stages, in order: root
  whole-value update (median insertion / reparent),
  IA pairs (UpdateMappingPairs) and sizes
  (SetNewAttributeSizes on the first segment), old-block
  whole-block write (real undo), new blocks whole-block
  (Noop undo) + volume SetBits, $IA $BITMAP bits, changed
  ancestors bottom-up. Validators cover the
  mid-transaction shapes create has met: root relocation
  (G40a, round 94), IA last-segment move (G40b, round 95),
  $IA $BITMAP going non-resident (G40c, round 96),
  multi-segment IA (G48/G49, rounds 90/92; every segment's
  pairs since round 147), freed-vcn repack reuse (round
  177). Anything unrecognised aborts.

Detection is snapshot-based, because the entry's block alone
does not prove a split (the entry can stay in the old half):
spill = snapshot had no IA and entry is in block 0; split =
entry in a different block than the snapshot target, **or**
IA grew by whole blocks (`ia_grew_by_blocks`), **or** the
snapshot target block shrank (`old_block_shrank`).

### 2.1 The snapshots

Taken in `__ntfs_create` immediately before
`ntfs_index_add_filename`, under the directory mrec lock,
mutually exclusive by IA presence:

- `ntfs_journal_snapshot_index_root` (`journal.c:3003`),
  only when no IA: pre-spill $INDEX_ROOT value bytes, the
  record holding the root, and the directory's
  $ATTRIBUTE_LIST value + sizes (round 138).
- `ntfs_journal_snapshot_index_split` (`journal.c:3346`),
  only when an IA exists: root value + offset + holding
  record; IA pairs+sizes (last segment, first segment, and
  every segment); base record and last-segment record whole
  bytes (Deallocate undo payloads for G40a/b); directory
  list value; $IA $BITMAP value + pairs; target leaf block
  bytes + vcn; ancestor block chain (round 145) with depth
  and parent-is-root flag. The target leaf is found by
  looking up the new $FILE_NAME key — the insertion point —
  hence the snapshot needs `fn`.

Both return 0-without-snapshotting when their shape cannot
occur, and -ENOENT when the state cannot be described
(caller aborts to unjournaled). Snapshot state lives in
`struct ntfs_journal_txn` fields `snap_root*`,
`snap_spill_*`, `snap_split_*` (`journal.c:240`–`397`),
initialised at begin, freed at carrier end
(`free_mft_snapshots`-adjacent code, `journal.c:823`+).

### 2.2 The unlink carrier, by contrast

`struct ntfs_journal_unlink` (`journal.c:10771`) is small:
volume, log transaction, $Reparse record number, the
`stamp_ib[8]` list, `root_stamp_mref`. Its delete staging
is live-read, not diff-based — with one exception:
`r135_stage_split` (`journal.c:11520`), which stages a
separator promotion that splits its parent by snapshotting
adjacent to performing the live split itself, then diffing.
That precedent matters: the unlink carrier already contains
snapshot-diff staging, with its own snapshot struct
(`r135_split_snap`) taken inside the staging call because
the split has not happened yet at that point. Rename's link
add is the opposite timing — the live add (and any
split/spill) has already happened when `stage_link` runs —
so the snapshot must be taken before `__ntfs_link`, exactly
as create does. There is no way to reconstruct the pre-add
root/block bytes afterwards.

### 2.3 Replay side

No new opcodes. The writer API (`core/logfile/ntfs_logfile.h`)
already exposes every record create's staging emits, and
replay already applies them in the shapes needed:
AddIndexEntryAllocation (offset insert with identity
checks), whole-block UpdateNonresidentValue, root
UpdateResidentValue with resize, pairs/sizes, bitmap bits,
CreateAttribute. Round 259's dead-incarnation skip and
round 258's identity compare are replay-side tolerances
that compose unchanged. One replay property to re-verify
in phase 0: AddIndexEntryAllocation undo (delete at offset)
composing with a same-transaction DeleteIndexEntryAllocation
for the old name in the same block, in both orders of
offset (new entry before/after old entry) — create never
stages an add and a delete against one block in one
transaction; rename same-directory does.

## 3. Design

### 3.1 Carrier-agnostic index snapshot/staging context

Extract create's snapshot fields into

```c
struct ntfs_index_snap {
	/* snap_root*, snap_spill_*, snap_split_* verbatim */
};
```

embedded in both `struct ntfs_journal_txn` (create) and
`struct ntfs_journal_unlink` (rename). The staging and
snapshot functions take

```c
struct ntfs_index_stage_ctx {
	struct ntfs_volume *vol;
	ntfs_log_txn_t *t;
	struct ntfs_index_snap *snap;
	/* stamp list: pointer + count + capacity, or a
	 * record_stamp callback */
};
```

Functions generalised (create call sites become thin
wrappers, behaviour identical):

- `ntfs_journal_snapshot_index_root`,
  `ntfs_journal_snapshot_index_split` (snapshot halves);
- `stage_index_entry_allocation` (plain Add + shape
  detection), `stage_index_spill`, `stage_index_split`;
- helpers they alone use: `ia_grew_by_blocks`,
  `old_block_shrank`, `parent_block_median_len`, resolvers
  (`resolve_index_root`, `resolve_index_allocation{,_first}`,
  `resolve_index_bitmap{,_nonresident}` — several already
  shared with unlink staging), `stage_ia_bitmap_bits` and
  the G40 validators.

The stamp list differs in size today (create
`R145_MAX_STAMP`, unlink 8). Unify on the create bound in
both carriers: a rename can touch the link's blocks plus
both deletes' blocks, strictly more than a plain unlink;
8 was sized for delete-only shapes (round 110). Dropping a
stamp silently (current full-list behaviour) re-opens the
re-application hazard for that block, so the bound must
cover cascade depth + delete blocks; `R145_MAX_STAMP`
already encodes the cascade bound.

This extraction is phase 1a: mechanical, no behaviour
change, proven by the existing create/unlink/rename suites
and a negative control of "no diff in staged records" on
the journal tests. It is the riskiest-looking step and the
least semantically interesting; keeping it separate from
the rename behaviour change is what makes each phase's
gate failures attributable.

Alternative considered and rejected: give rename a create
carrier for the link half and commit two transactions.
Two transactions break atomicity (crash between target
delete commit and link commit loses both names — worse
than today's unjournaled-but-force-written outcome) and
the WAL gate/ledger are per-transaction singletons.
Alternative rejected: duplicate the fields and staging
into the unlink carrier. The split staging's validator
surface (G40a/b/c, repack, multi-segment) is exactly the
code that must not exist twice.

### 3.2 Snapshot point and threading

`__ntfs_link` gains a `struct ntfs_journal_unlink **jtp`
parameter (NULL from `ntfs_vfs_link` — hard-link journaling
is out of scope, §10). Inside, after `fn` is fully built
and before `ntfs_index_add_filename`:

```c
if (jtp && *jtp) {
	err = ntfs_journal_rename_snapshot_link(*jtp, dir_ni, fn, fn_len);
	if (err) { abort; *jtp = NULL; err = 0; }
}
```

where the snapshot helper runs both create snapshots
(root + split; each no-ops when its shape cannot occur)
against the unlink carrier's embedded `ntfs_index_snap`.
Locking: rename holds old/new inode and both directory
mrec locks at this point; create holds the directory lock
for its snapshots. The snapshot maps the directory record
and possibly extent records and reads IA blocks through
the page cache — same lock environment as create's, plus
the moved/target inode locks, which the snapshot never
touches. No new lock ordering: `log_txn_lock` is already
held (begin), mrec locks already held, snapshot takes no
lock create's does not.

Why not snapshot in `__ntfs_vfs_rename` before calling
`__ntfs_link`? It would need a `fn` key: constructing one
there duplicates `__ntfs_link`'s value build (flags, sizes,
times, parent ref) and risks the snapshot lookup key
diverging from the entry actually added — collation reads
only name/type today, but the design should not depend on
that staying true. Threading also puts the snapshot
adjacent to the add, minimising the window where the
snapshot can go stale: between snapshot and add, nothing
else mutates the destination index (locks held, renames
serialised by rename_mutex + i_rwsem), which is the same
adjacency argument `r135_stage_split` relies on.

Baseline correctness: the snapshot is taken **after** the
target delete. If the target delete split/promoted/freed
in the destination index, those records are already staged
and the snapshot captures the post-delete layout; the
link diff then describes only the link. If the target
delete's staging aborted the transaction, `ut` is NULL and
no snapshot is taken. Same-directory rename: one snapshot,
of the shared directory, at the same point.

### 3.3 Staging: stage_link v2

`ntfs_journal_rename_stage_link` keeps its signature and
its $FILE_NAME half unchanged (base-record find by
name+parent, CreateAttribute with INDEXED flag; $FILE_NAME
in an extent still aborts, §7). The index half becomes:

1. Resolve the root through the $ATTRIBUTE_LIST
   (`resolve_index_root`); scan it for the entry by key
   (existing `find_index_entry_by_key` on the holding
   record). Found → AddIndexEntryRoot as today, recording
   `root_stamp_mref` when the root lives in an extent.
2. Not in root → the generalised
   `stage_index_entry_allocation` with the rename context:
   collation pre-check, lookup, then shape detection
   against the snapshot — plain Add, spill, or split,
   per phase (§9). Shapes beyond the current phase abort
   (-ENOENT) exactly as a lookup miss does today.
3. Record every touched block in the carrier stamp list
   (plain Add: entry's block; spill: block 0; split: old,
   new and ancestor blocks — create's recording, inherited).

Staging order within the transaction is unchanged live
order: target delete records, CreateAttribute ($FILE_NAME),
index add records, old-name delete records. Two order
properties to pin in tests:

- **Same block, add then delete.** Same-directory rename
  where both entries live in one IA leaf: replay applies
  Add at its post-target-delete offset, then
  DeleteIndexEntryAllocation at its post-add offset (the
  old-name staging reads live state after the add). Undo
  runs in reverse: delete's undo re-inserts the old entry,
  then add's undo excises the new. Offsets are consistent
  because each record was staged against the layout its
  replay predecessor produces. This is the same argument
  the root path already relies on (journal.h rename
  comment), extended to IA blocks; phase 0 verifies the
  replay handlers' offset/identity checks accept it in
  both offset orders.
- **Split/spill subsumes the Add; old delete stages
  against the new layout.** Whole-block records carry the
  post-add block bytes; the old-name delete then stages
  offset records against post-split layout, and replay
  applies block writes before the delete. Undo: delete
  undo first (against post-split layout), then block
  undos restore pre-split bytes. Composition is the
  r135/r141 precedent (split records, then promotion
  offset records) with add/delete roles swapped.

### 3.4 What snapshots rename needs — and does not

Destination directory: the full create snapshot set
(§2.1), taken at the §3.2 point. That is root value +
holding record, IA pairs/sizes (all segments), base and
last-segment record bytes, directory list value, $IA
$BITMAP value+pairs, target leaf + ancestors — or, in the
no-IA case, root value + holding record + list value/sizes.

Source directory: **no snapshot.** The old-name delete is
staged live-read by existing unlink staging, including its
own adjacent snapshot when the delete itself splits a
parent (`r135_stage_split`). Cross-directory rename
therefore snapshots only the destination. Same-directory:
the one snapshot serves the link; both deletes stage
live-read around it.

Moved file: no snapshot. The $FILE_NAME CreateAttribute is
staged from live bytes as today; link-count movement is
carried by the INDEXED-flag bump/decrement pair. If
`ntfs_attr_add` spills the $FILE_NAME to an extent or
converts the record to listed form, `find_file_name_attr`
misses and the transaction aborts — existing fail-closed,
unchanged (§7). Directory rename: no `..` entry exists to
update (NTFS synthesises it; the driver maintains none),
and the moved directory's own index is untouched; the
empty-dir target's index dies with its record under the
staged Deallocate.

### 3.5 Commit stamps

`ntfs_journal_rename_commit` gains, after the record
stamps: IB_LSN stamp for every `stamp_ib` entry and the
root-extent MR_LSN stamp when `root_stamp_mref` is set —
factored into a helper shared with
`ntfs_journal_unlink_commit`, which does both today
(`journal.c:10979`+). This is required for the link Add
(offset-based, re-application duplicates or refuses), and
it also closes the pre-existing question of §0/§5.3 for
the delete halves. Stamp list bound unified per §3.1.

## 4. Shape matrix

Destination-index shape at link time → staging → phase:

| Shape | Today | Design | Phase |
|---|---|---|---|
| Entry in $INDEX_ROOT (base record) | journaled | unchanged | — |
| Entry in root, root in extent record | abort | resolve + AddIndexEntryRoot + root stamp | 1 |
| Entry in IA leaf, no split | abort | AddIndexEntryAllocation + IB stamp | 1 |
| Spill: no IA, root overflows to block 0 | abort | create spill staging | 2 |
| Split leaf, entry in new half | abort | create split staging | 3 |
| Split leaf, entry stays in old half | abort | split staging (growth/shrink detection) | 3 |
| Cascade / root reparent | abort | split staging (round-145 levels) | 3 |
| Split reusing freed vcn (repack) | abort | split staging (round-177 path) | 3 |
| Root relocation / segment move / bitmap non-resident mid-add | abort | G40a/b/c validated shapes only | 3 |
| Multi-segment IA split | abort | split staging (rounds 90/147) | 3 |
| Anything create's validators reject | abort | abort (unchanged net) | — |

Cross-cutting shapes, all phases: no target / overwrite /
hardlink target (no free) / held target / listed target /
empty-dir target / symlink target; same-dir / cross-dir /
subdir→root / root→subdir; DOS+WIN32 pair on target or old
name; case-only (two transactions); reparse moved file
($R key unchanged by rename); object ID on either deleted
name (abort at `ntfs_journal_unlink_check`, unchanged).

## 5. Crash, replay and abort composition

### 5.1 Commit path

Crash before commit append completes: transaction ACTIVE
in the log; replay redoes the staged prefix then undoes
it (the established sandwich), restoring target, old name
and pre-link index layout — whole-block undos restore
pre-split bytes, Add undo excises the new entry,
CreateAttribute undo removes the $FILE_NAME and decrements
the count, delete undos re-insert target/old entries.
Crash after commit, before flush: redo applies the whole
rename; IB_LSN/MR_LSN stamps make a second replay skip
offset records on already-flushed blocks/records. Crash
after flush: stamps skip everything; state is post-op.
The in-mutation window of round 257 exists only on shapes
that still abort.

### 5.2 Abort path and the ledger

Staging failure at any point (snapshot, stage_link, either
delete) aborts as today: compensating undo appended for
ledger allocations (IA clusters, bitmap growth, extent
records), forgotten by the round-257 force-write once the
layout is durable. The snapshot itself allocates only
memory. One new abort position: snapshot taken, live add
splits, split staging (phase < 3) refuses — the live split
stands (valid transformation), comp txn covers its cluster
bits, force-write lands it, exactly the create abort shape
and the r135 failure shape. `mft_ext_unjournaled` handling
on abort (round 203) unchanged.

Commit-path ledger: allocations described by staged
records (split/spill SetBits, pairs/sizes) need no comp
txn; ledger ends at commit as today. Allocations the
staged records do **not** describe — an $MFT extent record
for the moved $FILE_NAME (aborts anyway, §7), a new IA
segment record on segment append (G40b shape), directory
list growth realloc — remain the create class's known
edges, inherited with create's validators: described,
validated, or abort. Phase 0 audits which of these a
rename can actually trigger that a create cannot (the
destination directory is pre-existing and may be listed,
multi-segment, extent-rooted in combinations create's
fixtures cover singly).

### 5.3 The pre-existing stamp question

Rename's delete halves stage IA offset deletes today, and
`record_unlink_stamp_ib` records their blocks — but
`ntfs_journal_rename_commit` never stamps them (design
clone `journal.c:13800`+; verify at live head, rounds
257–259 did not touch rename commit per REPORT.md).
Unlink commit stamps because a post-commit flush + crash
would otherwise re-apply the offset delete onto the
flushed block. For rename the same argument applies to
target/old-name IA deletes. Mitigations that may already
cover it: replay's DeleteIndexEntryAllocation identity
compare (round 258: header/parent/name) skips a delete
whose entry is no longer at the offset — but a successor
entry with the same name (the new link itself, same-dir
overwrite: target entry deleted, new entry added at a
nearby offset) is precisely the aliasing case identity
compare cannot distinguish by name alone; parent and
header must differ or the skip is wrong. Phase 0 must
probe: journaled rename with IA target delete, flush IA
block post-commit, crash copy, replay — tear or clean.
Either way phase 1 lands the stamps (§3.5); if the probe
tears at live head, that is a live defect to fix ahead of
the phase plan, not inside it.

### 5.4 Second replay / idempotence

Stamps (§3.5) plus whole-block records' LSN checks give
the create class's idempotence. The same-block add+delete
pair (§3.3) is the new composition; its second-replay
behaviour is a phase-1 pin, not an assumption.

## 6. Interaction with the round-257 force-write gate

- Journaled IA rename (phases 1–3 shapes):
  `journaled_commit` true, mutated-gate does not fire.
  The round-203 gate (extent growth or `op_allocated`)
  still fires on split/spill/extent shapes and force-writes
  + forgets (no comp txn pending on commit; forget is a
  no-op retry). Kept deliberately: every carrier keeps its
  op-end net, and the flush also lands the target evict
  bitmap clears early. Narrowing either gate is
  evaluate-only, later (§8).
- Aborted shapes: unchanged — gate fires, after-state
  lands, residuals as round 257 recorded.
- Held target, journaled: residual closed per §1.3,
  probe-verified. Held target, aborted: residual stands.

## 7. Fail-closed boundaries (stay unjournaled + force-write)

- $FILE_NAME for the new name outside the moved file's
  base record (extent spill on `ntfs_attr_add`, listed
  moved file with FN in extent).
- Object ID on target or old name (existing check);
  $R entry for a deleted reparse point not in $Reparse
  root (existing).
- Illegal-collation new name (existing pre-check in the
  generalised staging; snapshot lookup likewise).
- Snapshot cannot describe destination state (root/IA/
  bitmap/list resolve failure, allocation failure).
- Spill with resident directory list at snapshot
  (round-138 limit), root moved mid-add beyond the
  validated shape (D14 residual).
- Split shapes create's validators reject: cascade deeper
  than the ancestor bound, repack shapes beyond round 177,
  G40a/b/c unvalidated variants, multi-segment beyond the
  segment cap, bitmap transitions not shape C.
- Destination directory list growth requiring realloc
  beyond snapshot clusters (spill staging's existing
  requirement).
- No writer / journal inactive: `ut` NULL from begin,
  rename unjournaled as today; round-257 gate is the net
  (mutated tracking is carrier-independent — verify at
  merge, it landed after the design clone's base).
- Case-only rename: two transactions, each journaled per
  its shape; the pair is not atomic (unchanged).

## 8. Residuals and honest limits

- In-mutation window and held-target leak remain for every
  §7 shape. The prize is proportional to how many real
  renames journal; root/big-dir plain-Add is expected to
  be the bulk, phase 0 measures fixture proportions only,
  not workload proportions.
- Snapshot cost: every journaled rename into an IA
  directory copies root + IA pairs + leaf + ancestors
  (create pays the same per create). Rename is rarer than
  create; no perf claim either way without measurement.
- The generalised staging inherits create's validator
  limits verbatim; rename-specific combinations (target
  delete reshaping the destination index immediately
  before the snapshot; old delete reshaping it after the
  add) are new compositions of proven parts, not proven
  themselves — hence probe-first phases and cut-point
  sweeps per phase, mirroring
  `test_journaled_rename_cut_points` /
  `test_journaled_rename_over_cut_points`.
- Delete-error-after-mutation (old-name delete fails,
  rollback delete of new name) staging composition is
  unprobed; if rollback staging fails the transaction
  aborts and the gate nets it. Phase 0 includes the shape
  if positionable.
- Hard-link (`ntfs_vfs_link`) remains wholly unjournaled,
  IA or not. Threading `jtp` through `__ntfs_link` makes
  it journalable later with the same machinery; not this
  design's scope (§10).

## 9. Phase plan

### Phase 0 — probe (no driver change landed)

Fixtures, each: rename, crash copies at in-mutation hook /
rename return / post-flush, replay, STRICT ntfsck, lookup
both names, second replay:

1. Root IA overwrite (round-257 tear shape) and big-subdir
   IA overwrite, plain Add (no split): confirm abort point
   is stage_link index half, force-write fires, after copy
   clean, in-mutation copy tears.
2. Spill-forcing: destination root near-full, no IA;
   rename into it (no target and overwrite variants).
   Confirm spill occurs and is the abort shape.
3. Split-forcing: fill a leaf to split threshold (create
   fixtures' method), rename into it; entry-in-new and
   entry-stays variants; cascade if positionable.
4. Held target (open fd on target) journaled-shape
   simulation: cannot journal yet — measure today's
   residual precisely for the phase-1 pin baseline.
5. Stamp question (§5.3): journaled rename whose target
   delete stages DeleteIndexEntryAllocation (entry in IA,
   new entry in root — positionable?), flush IA post-commit,
   crash, replay. Tear ⇒ live defect, fix first.
6. Same-block add+delete replay composition: hand-stage or
   simulate via create+unlink records if direct fixture is
   not positionable pre-implementation; else defer pin to
   phase 1 and record why.
7. Snapshot feasibility: `fn` threading point, lock
   environment, snapshot cost on the big-dir fixture;
   audit create staging functions' carrier coupling
   (every `t->` field touched) to size the §3.1 extraction.

Deliverable: evidence + design corrections, docs-only.

### Phase 1a — extraction (mechanical)

§3.1 context/snapshot extraction; create wrappers;
stamp-list bound unified. No behaviour change: journal and
crash suites green, staged-record counts on existing
rename/create tests unchanged. Negative control: none
meaningful beyond suite equality — say so in the commit.

### Phase 1 — plain IA Add + extent root + commit stamps

Snapshot threading (§3.2), stage_link v2 (§3.3) with
split/spill detection aborting, commit stamps (§3.5).
Pins: root IA overwrite and big-subdir overwrite journal
(fw mutated-gate silent), in-mutation and after copies
replay clean STRICT, held-target journaled shape, same-dir
same-block add+delete both offset orders, cross-dir
subdir→root, extent-root destination if positionable,
second replay no-op, cut-point sweep for IA overwrite.
Negative control: stage_link index half reverted to
root-only ⇒ exactly the IA pins fail (abort + tear
in-mutation), restore SHA-256 verified.

### Phase 2 — spill

Enable `stage_index_spill` in the rename context. Pins:
spill rename no-target + overwrite, listed destination
(non-resident list), resident-list abort shape, cut
points. Negative control: spill detection forced abort ⇒
spill pins fail to unjournaled shape only.

### Phase 3 — split / cascade / reparent

Enable `stage_index_split`. Pins: split entry-in-new,
entry-stays, cascade, root reparent, repack-reuse if
positionable, multi-segment IA, G40 shapes as fixtures
allow (record unpositionable ones, create precedent).
Negative control as phase 2.

### Phase 4 — evaluate only

Narrow the round-203/257 gates for journaled IA renames?
Journal hard-link via the same threading? Each verdict
with evidence; no implementation without a further round.

## 10. Out of scope

- Hard-link journaling (`ntfs_vfs_link` passes NULL).
- Case-only rename atomicity; $SI timestamp journaling.
- $FILE_NAME-in-extent staging for the moved file.
- Object-ID $Extend index staging; $R-in-IA staging.
- Any replay opcode or log-format change.
- Force-write gate retirement (phase 4 evaluates only).

## 11. Open questions for phase 0

1. §5.3 stamp tear: live today or covered by identity
   compare? (Decides whether a fix jumps the queue.)
2. Does the target delete ever reshape the destination
   index into a state the snapshot then misdescribes
   (e.g. leaf freed, separator promoted, then link splits
   the same parent)? Snapshot is post-delete, so it should
   not — probe the composed shape.
3. Directory-list growth during spill/split in a listed
   destination: described by create staging, or abort?
   Create fixtures cover listed parents singly; rename's
   destination may also be the source (same-dir) with the
   old delete still to stage against the grown list.
4. `ntfs_attr_add` $FILE_NAME spill frequency in fixtures:
   if common for listed moved files, is FN-in-extent
   staging worth its own design, or does abort+gate
   suffice?
5. Snapshot cost on very large directories (ancestor
   chain + segment pairs): measure; if material, a
   plain-Add-only fast path (snapshot leaf + IA sizes
   only, abort on any growth signal) is the fallback —
   but only with evidence, not pre-emptively.
