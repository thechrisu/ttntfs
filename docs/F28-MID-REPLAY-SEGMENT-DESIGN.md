# F28: A $MFT:$DATA segment created mid-replay isn't in the segment list — its pairs update wouldn't refresh the runs

## §0. Summary

The replay reads MFT records through the image's `$MFT` run list
(`img->mft_runs`), which is loaded at image open from record 0's
`$DATA` attribute alone — the FIRST segment only. The list is refreshed
to the full union of all `$MFT:$DATA` segments only in one place: the
`UpdateMappingPairs` handler, when the pairs update targets a segment
already in the open attribute's segment list (`is_mft_data`), and only
in a real run (`!r->dry_run`). A segment whose pairs update never
reaches that refresh leaves the image runs stale, and the first replay
record that needs an MFT record inside that segment fails
`-EIO` (`read mft record N failed`) — the whole replay fails.

There are two ways a segment's pairs update never reaches the refresh:

- **Case 1 (proven by the round-68 probe): the segment is already on
  disk.** Its `$ATTRIBUTE_LIST` entry and its pairs were flushed by
  writeback before the crash, so the pairs update's target page is not
  dirty at the checkpoint — the update is outside the redo range
  entirely (the probe's redo range is 8 records with no pairs update
  in it). The replay never applies it, so the refresh never runs,
  even though the on-disk list already names the segment.
- **Case 2 (the item as written): the segment is not in the on-disk
  list.** Its creation went unjournaled (the segment-creating
  transaction aborted on `stage_mft_attr -ENOENT`, round-67 F27 §1
  step 2) and its list entry was never flushed. A later journaled
  transaction stages a pairs update for the new segment; at replay
  the handler runs, but `is_mft_data` is false — the segment is not
  in the list the replay built from the on-disk `$ATTRIBUTE_LIST` —
  so the handler applies the pairs to the overlay record and breaks
  without rebuilding or refreshing.

The fix has two parts, both in `core/logfile/logfile_replay.c`:

- **Part 1 (case 1): refresh the image runs when the `$MFT:$DATA`
  open attribute is (re)built.** At the end of `oa_load`'s build path
  (not the `loaded` fast path), when the attribute is `$MFT:$DATA`
  (`oa_is_mft_data`) and has runs, call `update_mft_runs` with the
  union just built from the on-disk list (plus any list records
  replayed so far). This runs in BOTH dry and real runs (§4).
- **Part 2 (case 2): record the segment in the list when its pairs
  update arrives.** In the `UpdateMappingPairs` handler, before the
  `is_mft_data` computation, when the target is an unnamed
  non-resident `$DATA` attribute whose `(mft_no, lowest_vcn)` is not
  in the list, check whether the target record is `$MFT` itself
  (`mft_no == 0`) or an `$MFT` extent — its base record is record 0
  (`MR_BASE_RECORD` is a nonzero reference with record number 0).
  If so, `oa_record_seg` it first; the existing rebuild + refresh
  then runs as normal. The criterion is definitional (§3), not a
  heuristic: a record whose base is `$MFT` IS an `$MFT` extent.

Neither part changes D1 (replay does not clear `VOLUME_IS_DIRTY`),
the eager-set / lazy-clear split (F24), errseq reporting (F25), the
record-0 `MR_LSN` stamp (F26), or the list-growth journaling (F27).
No log-format change. No change to the writer.

## §1. The failure sequence (case 1, proven)

Setup (round-68 probe v2, 32 MiB image): fragmentation preamble +
growth until the `$ATTRIBUTE_LIST` is non-resident on disk (setup list
length 160), then 2000 mkdir+create pairs — synced in batches of 100
up to pair 1000, then a 1000-pair unsynced tail — snapshot with no
sync.

The replay of the snapshot fails in the DRY run:

```
F28TRACE redo lsn 0x69e26b op 11 (SetNewAttributeSizes) ta 0x18 tvcn 0
F28TRACE redo lsn 0x69e27e op 2 (InitializeFileRecordSegment) ta 0x18 tvcn 2593
F28TRACE redo lsn 0x69e29a op 5 (CreateAttribute) ta 0x18 tvcn 2593
F28TRACE redo lsn 0x69e2b2 op 5 (CreateAttribute) ta 0x18 tvcn 2593
F28TRACE redo lsn 0x69e2c0 op 5 (CreateAttribute) ta 0x18 tvcn 2593
F28TRACE redo lsn 0x69e2cf op 5 (CreateAttribute) ta 0x18 tvcn 2593
F28TRACE redo lsn 0x69e2e5 op 5 (CreateAttribute) ta 0x18 tvcn 2593
F28TRACE redo lsn 0x69e2fd op 12 (AddIndexEntryRoot) ta 0x18 tvcn 2593
F28TRACE redo fail lsn 0x69e2fd op 12 (AddIndexEntryRoot) err -5
F28TRACE replay dry=1 phase redo err -5 analyzed 377 redone 7
```

What each line means:

1. The redo range is 8 records (the analysis analyzed 377 records
   from the checkpoint, but the dirty-page table's oldest LSN starts
   the redo at `0x69e26b`). No `UpdateMappingPairs` record is in the
   range — the pairs updates for the `$MFT` segments are all already
   on disk (their target pages were flushed), so they are outside
   the redo range.
2. `SetNewAttributeSizes` at `tvcn 0` (record 0's `$DATA` sizes)
   succeeds. It calls `oa_load` for `$MFT:$DATA`, which builds the
   segment list from the on-disk list and the run union from them, so
   the H1 LCN check for the following records passes (the open
   attribute's runs cover vcn 2593 — the union includes the newest
   segment, whose entry is on disk). But nothing copies that union
   into the image's run list.
3. `InitializeFileRecordSegment` at vcn 2593 succeeds only because
   `init=true` returns a zeroed record when the read fails.
4. The four `CreateAttribute` records operate on that overlay
   record (already cached), so they succeed without a disk read.
5. `AddIndexEntryRoot` at vcn 2593 targets a DIFFERENT record in
   the new segment (the new directory's `$INDEX_ROOT`, for the
   `f.txt` create inside it). `ovl_get_mft` misses the overlay
   cache, `ap_read_mft` maps through `img->mft_runs` — still
   segment-0-only (vcn 0..859) — and returns `-ENOENT`, reported as
   `-EIO` (`read mft record N failed`). The dry run fails, so the
   real run never starts and the volume is left unreplayed.

The F28DBG probe instrumentation confirms the other half: in this
run ZERO pairs updates reach the handler before the failure — the
refresh never had a chance to run, in either run.

## §2. Why the image runs go stale

Three facts combine:

- `ntfs_image_parse` loads `img->mft_runs` from record 0's `$DATA`
  attribute only (`find_data_runs` on record 0). That is the first
  segment. Any record in an extent segment is outside the list
  until something refreshes it.
- The only refresh is `ap_update_mft_runs`, called from exactly one
  place: the `UpdateMappingPairs` handler, after `oa_rebuild_runs`,
  when `is_mft_data` is true — and only when `!r->dry_run` (the
  comment says "Real run only: the dry run writes nothing").
- `oa_load` builds the open attribute's run union from the on-disk
  list (record 0 + `$ATTRIBUTE_LIST` extent records) — the union
  already covers every on-disk segment — but never tells the image
  about it. The union and the image's list diverge from the first
  `oa_load` onward, and only a pairs update in the redo range
  reconciles them.

Round 55 built the segment list and the union; round 53 built the
refresh. Neither wired the union into the image at load time, so a
replay whose redo range contains no `$MFT` pairs update reads with a
segment-0-only run list. That is the F28 gap. (Round 67's
`read mft record 6907 failed` is the same gap on the 16 MiB image.)

## §3. Part 2: the base-record criterion is definitional

In the `UpdateMappingPairs` handler, the target record `rec` is the
overlay record for `mft_no` (already read successfully — the handler
only runs after `ovl_get_mft` succeeds). Its base record is at
`MR_BASE_RECORD` (offset `0x20`):

- `mft_no == 0` — the record IS `$MFT`. (Already in the list —
  `oa_record_seg` dedups — included for completeness.)
- Base reference nonzero with record number 0 — the record is an
  `$MFT` extent. Its `$DATA` attribute at this `lowest_vcn` is a
  `$MFT:$DATA` segment.
- Base reference exactly 0 — the record is a base record (e.g. file
  40's own record). Its `$DATA` is that file's, not `$MFT`'s.
- Base record number nonzero (e.g. 40) — the record is another
  file's extent. Its `$DATA` is that file's.

A record's base is set at record creation to the file's base record;
a record whose base is `$MFT` is an `$MFT` extent by definition.
There is no other way for a record to carry base 0 — the value comes
from the live driver's `InitializeFileRecordSegment` data (journaled)
or from the on-disk record (flushed by the live driver), never from
a guess. A corrupt base field on an otherwise-valid record (it
passed `check_file_record`, including the update sequence array)
would be needed to misclassify, and a misclassification fails the
replay loudly (the rebuilt runs would not map the records the redo
then needs) rather than silently — the replay fails closed and the
volume stays dirty for chkdsk. The `$MFT:$DATA` attribute in an
`$MFT` extent record is necessarily a segment of that attribute:
`$MFT` has exactly one unnamed `$DATA`, and the handler already
requires the attribute to be unnamed, non-resident `$DATA`.

The extent record is already in the overlay cache (the handler just
read it), so the subsequent `oa_rebuild_runs` decodes its pairs
without a disk read — no chicken-and-egg with the stale image runs.

## §4. Why the dry run needs the refresh too

The pairs handler's `!r->dry_run` guard assumes the run list matters
only for the write-back ("it is what maps MFT record numbers to disk
offsets for the write-back"). But `ap_read_mft` maps through the same
list for READS, and the dry run reads every record the redo touches.
A dry run that cannot read an extent-segment record fails the replay
before the real run starts — exactly the probe's failure. The guard
is therefore wrong for reads.

`update_mft_runs` only replaces the in-memory `img->mft_runs`
(malloc + pointer swap); it writes nothing to disk, so refreshing in
a dry run does not violate the dry run's no-disk-write contract. The
real run reuses the same image and re-applies the same records,
refreshing again as it goes (idempotent — the same union produces
the same list). Part 1 therefore refreshes in both runs, and Part 2's
handler refresh (which Part 2 triggers by making `is_mft_data`
true) likewise refreshes in both runs: the `!r->dry_run` guard is
removed at that site, with a comment recording why.

## §5. What the test proves

`test_mft_segment_mid_replay` (new, in `core/tests/test_journal.c`)
reproduces the probe-v2 setup inline on a 32 MiB image: fragmentation
preamble + growth until the list is non-resident on disk, then 2000
mkdir+create pairs with a 1000-pair unsynced tail, snapshot with no
sync, replay. It asserts:

- Preconditions (so it cannot pass vacuously — round-66 lesson): the
  on-disk `$MFT:$DATA` has a segment beyond the first (read from the
  on-disk `$ATTRIBUTE_LIST` entries), and the log's walk shows a
  sizes/pairs record targeting a vcn in that newest segment's range.
- Outcome: the replay succeeds; the directory created in the tail
  (after the newest segment was created) and its `f.txt` are present
  after replay; `ntfsck` is clean.
- Negative control (run by hand, recorded in the commit message):
  with the fix reverted, the replay fails `-EIO` at the
  `AddIndexEntryRoot` for a record in the newest segment, as in §1.

Honest limitation (round-67 lesson): the test proves the replay
succeeds end-to-end on this crash state, including records in a
segment whose pairs update is outside the redo range (case 1). It
does not isolate case 2 (an unlisted segment whose pairs update IS in
the redo range): constructing that state deterministically needs an
unjournaled segment creation whose list entry is still unflushed at
the snapshot, which the organic create path does not offer on
demand — writeback flushes the entry too readily. Part 2 is therefore
proven by reasoning (§3) plus the shared code path (the same rebuild
+ refresh the test exercises), not by a dedicated failing test; the
commit message and REPORT.md say so plainly.

## §6. Composability

- D1 unchanged: replay still does not clear `VOLUME_IS_DIRTY`.
- F24 unchanged: the eager dirty-flag write and the mirror heal
  (which runs at the end of every successful real replay) are
  untouched; the refresh happens before any of that.
- F25 unchanged: errseq reporting is untouched.
- F26 unchanged: the record-0 `MR_LSN` stamp is untouched. Note the
  stamp is what makes record-0 pairs updates skippable — the
  `SetNewAttributeSizes` at `tvcn 0` in §1 is the first redo record
  precisely because the record-0 updates that preceded it were
  already applied.
- F27 unchanged: the list-growth journaling is untouched. Part 1
  reads the list the way F27 leaves it (on disk, or as replayed by
  list records — a replayed list record invalidates the oa, so the
  next `oa_load` rebuilds the union from the updated list and
  refreshes again).
- B7 unchanged: the first-torn-page truncation still bounds the
  walk; the redo range is whatever the DPT yields.
- B8 unchanged: the flush-before-commit barriers are writer-side.
- Round 55/56 unchanged: the segment list, `oa_rebuild_runs`, and
  the resident-map guard are reused as-is; Part 1 only adds the
  refresh call, Part 2 only adds the `oa_record_seg` call.

## §7. Residual corner (not fixed here)

Crash during the real run's flush, between the extent record's write
and record 0's write: the first replay stamped the extent record's
`MR_LSN` (replay stamps each touched record on apply) and flushed
its pairs, but record 0's list entry did not land. A second replay
would skip the pairs update (`lsn_already_applied`, `MR_LSN`
stamped) while `oa_load` still lacks the segment — the same
unreadable-record failure, now via the skip path rather than the
redo-range path. Fixing it needs the refresh to also consider
segments named only by a skipped pairs update, which is a further
change to the skip path. It is a crash-inside-flush window (the
flush writes record 0 among the early records), not a crash-during-
normal-operation state, and it is out of this round's scope; it is
recorded here as a follow-up, not papered over.

## §8. Temporary instrumentation (removed before push)

- `F28DBG` in the `UpdateMappingPairs` handler (prints every pairs
  update's `is_mft_data` verdict and segment list).
- `F28TRACE` in `ntfs_logfile_replay` (phase + failing redo record)
  and in `redo_pass` (every redo record).
- `test_f28_probe` in `core/tests/test_journal.c` (the probe that
  produced §1), plus `make_image_mb` if the shipped test does not
  use it.
