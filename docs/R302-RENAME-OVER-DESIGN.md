# Rename-over: space-first ordering + entry handover inside the journal — design

Round-301 follow-up, the last L piece of upstream `35e041b`
(f26/39/40, "rename on full disk fails cleanly"). Round 302.
Design only; no driver code changes in this round.

**Clone-base note.** Written in the design clone, whose tree
predates round 257 (no `mutated`/`journaled_commit` tracking, no
`ntfs_lookup_uname`, no IA link staging). All code citations are
therefore from the main clone at live head
`1c5df39c7fc29ae4ecd322b841e505d3530f946f` (round 301), read
read-only this round, plus the upstream patch as fetched in
round 300 (`tmp/r300-up35-core_vfs_namei.c.patch`,
`tmp/r300-up35-core_ntfs_index.c.patch` in the main work tree).
Re-verify every citation at merge and at each phase.

## 0. Summary

First, a terminology correction that changes the design.
The queued item has been carried as "rename-over delete-first".
Upstream `35e041b` does the opposite: `ntfs_rename_over()`
deletes the target **last**, and never removes its directory
entry at all. Everything that can need space happens first and
can be undone — the new $FILE_NAME attribute on the moved file,
unpairing a DOS/WIN32 target name, deleting the old name — and
only then does the target's existing index entry change hands
in place (`ntfs_index_replace_filename()`: same entry, same
length, new key bytes and mref), followed by the space-free
tail of the target delete ($FILE_NAME removal, link-count
drop, $R/object-id cleanup, record-free staging). A failed
rename-over on a full volume therefore leaves both files with
the names they had (except that a paired target can lose the
partner it was not called by), and a rename-over that needs no
net new entry succeeds on a volume with no free cluster.

The fork today does the kernel order — delete target, link,
delete old name (`__ntfs_vfs_rename`, `core/vfs/namei.c`) —
journaled through the unlink carrier with IA link staging
(rounds 261–271) and the round-257 op-end force-write gate.
That machinery gives crash atomicity for describable shapes
and a clean post-return state for the rest, but it does not
give *failure* atomicity: if the link or the old-name delete
fails with -ENOSPC after the target delete has mutated, the
rename returns an error and the replaced file is gone anyway.
That is upstream finding 39, and it is the whole remaining
gap. Rounds 300–301 already took the surrounding pieces
(-ENOSPC no longer remounts read-only, `ntfs_attrlist_reserve`,
stored-case delete/rename), so what is left is purely the
ordering plus the entry handover.

**Verdict: adopt upstream's ordering inside the fork's single
unlink-carrier transaction.** Space-needing steps first, each
staged as it mutates exactly as today; the handover staged as
a whole-value update of the $INDEX_ROOT or the IA block
(UpdateResidentValue / UpdateNonresidentValue — no new replay
opcodes); the target-delete tail staged by the existing
unlink staging helpers. Every shape that cannot be staged
fails closed to *live handover + abort + round-257
force-write*, never back to the legacy delete-first order —
by the time staging could fail, the target is still intact,
and reverting to legacy order would reintroduce the data
loss this design exists to remove. The legacy order survives
only as a preflight eligibility fallback, decided before any
mutation, for shapes the handover cannot describe at all.

Four scoping decisions, each argued below:

1. **Handover staging is a whole-value update, not a
   Delete+Add pair.** The entry keeps its offset and length;
   the before/after images of the root value or IA block are
   exactly what split staging already writes
   (UpdateNonresidentValue carrying the used portion), undo
   is the before image, and IB_LSN/MR_LSN stamps (round 263)
   make second replay a no-op. A DeleteIndexEntry +
   AddIndexEntry pair at the same offset would compose with
   replay's offset/identity rules (rounds 258/269/273) in
   ways that need their own proof; whole-value needs none.
   Cost: one log record up to an IA block's used portion per
   rename-over. Accepted (§3.3); phase 0 confirms replay
   accepts it at separator entries.
2. **Split `stage_link`, don't fork it.** The attr half
   (CreateAttribute + $ATTRIBUTE_LIST growth snapshot,
   rounds 266/271) is needed before the old-name delete; the
   index half (snapshot-diff Add/spill/split) is not needed
   at all on the handover path. Extract
   `ntfs_journal_rename_stage_link_attr()`; the existing
   no-target rename and hard-link paths keep calling the
   composed `stage_link` unchanged.
3. **`ntfs_unpair_name` / `ntfs_name_stands_alone` /
   `ntfs_new_file_name` are needed after all.** Round 301
   deferred them because stored-case did not need them. The
   handover does: the entry handed over must not be half of
   a DOS/WIN32 pair, the surviving half must become POSIX
   or it can never be deleted again, and the $FILE_NAME
   value must be built before any index mutation.
   `ntfs_new_file_name` is a mechanical extraction from
   `__ntfs_link`; unpair/stands-alone need journal staging
   upstream does not have (§3.5).
4. **No force-write gate retired, legacy path kept behind
   preflight.** The round-257/203 gates stay as the net for
   every fail-closed shape, as in R261. The legacy
   delete→link→delete order remains reachable only when
   preflight (before any mutation) finds the handover
   indescribable; removing it is a later evaluate-only
   question once eligibility coverage is measured (§7, §9
   phase 4).

## 1. The hole, exactly

### 1.1 Rename-over in the fork today

`__ntfs_vfs_rename` (main clone `core/vfs/namei.c:2269`)
begins an unlink-carrier transaction before the mrec locks
(lock order `log_txn_lock` then `mrec_lock`), takes D15 lock
order (old inode, target inode, directories), then, locks
held throughout:

1. Empty-dir check for a directory target, then
   `ntfs_delete(new_ni, new_dir_ni, uname_new, …, &ut)` —
   index remove (root, IA block, or separator promotion),
   $FILE_NAME removal, link-count drop, $R removal and
   record/cluster free staging at link-count 0. Staging
   failures abort the transaction; the delete proceeds
   unjournaled.
2. `__ntfs_link(old_ni, new_dir_ni, uname_new, …, &ut)` —
   builds the $FILE_NAME value, snapshots the destination
   index (and a listed moved file's $ATTRIBUTE_LIST) for
   stage-time diffing, adds the index entry
   (`ntfs_index_add_filename`), then adds the $FILE_NAME
   attribute; on attr-add failure it removes the index
   entry again (rollback; failure there is
   "inconsistent metadata" + `ntfs_error`).
3. `ntfs_journal_rename_stage_link(ut, …)` stages the
   CreateAttribute and the index Add (plain IA Add round
   266, spill 267, split/cascade/reparent 268, listed
   moved file 271). A staging failure aborts the
   transaction; the rename proceeds unjournaled.
4. `ntfs_delete(old_ni, old_dir_ni, uname_old, …, &ut)`.
   On failure it tries to delete the new name instead
   (rollback), also through `&ut`; since round 300 an
   -ENOSPC here is not `ntfs_error` (both names standing
   is recoverable by the caller).
5. `ntfs_journal_rename_stage_list_final` (round 271),
   timestamps, then commit or abort at `err_out` under the
   locks; cleanup of deleted inodes after unlock; the
   round-203/257 force-write gate
   (`op_allocated || extent growth || (mutated &&
   !journaled_commit)`) lands IA pages, layout, records
   and both bitmaps before return, with a second
   layout+bitmap flush after the iputs in
   `ntfs_vfs_rename` when the rename stood unjournaled.

### 1.2 Where it loses the target

Three -ENOSPC points sit *after* step 1 has mutated:

- **Step 2, index add.** Adding the entry can split an IA
  block or spill the root; both need clusters. On a full
  volume the add fails -ENOSPC, `__ntfs_vfs_rename` goes
  to `err_out` with `err != 0`, the transaction aborts
  (staged target-delete records discarded; abort-undo
  compensates only the allocation ledger, round 203), the
  force-write gate lands the live state — which is
  "target deleted, moved file still under its old name".
  The rename failed and the replaced file is gone.
- **Step 2, attr add.** The $FILE_NAME attribute can need
  an extent record or $ATTRIBUTE_LIST growth. The index
  entry is rolled back, but the target is already deleted:
  same end state as above.
- **Step 4, old-name delete.** Index remove can need a
  cluster (separator promotion where the successor entry
  is longer and the block must split — upstream's
  `ntfs_index_remove` comment). Failure leaves the moved
  file with both names and the target gone; the rollback
  delete of the new name can fail the same way, and since
  round 300 that is deliberately not a filesystem error,
  so the caller is told -ENOSPC with the target already
  lost.

A fourth shape is a success-path failure rather than data
loss: rename-over is net-zero in directory entries, yet
step 2's add can demand a split cluster that step 1's
remove did not free (different block, or the remove was a
plain leaf delete). On a genuinely full volume the rename
fails even though no net space is needed. Upstream's
handover cannot run out of space by construction.

**Measured vs inferred, honestly.** The fork-side shapes
above are *inferred* from the code order at head
`1c5df39c7fc2` plus upstream's finding-39 analysis and
their full-volume tests; they were not probed this round
(the design clone predates round 257 and the main tree is
read-only in a design round). Phase 0 (§9) must reproduce
all three -ENOSPC points and the net-zero success shape on
the fork before any implementation phase lands. If phase 0
shows a shape is already covered another way (e.g. the
allocation ledger or `ntfs_attrlist_reserve` headroom makes
a point unreachable), the phase plan shrinks accordingly —
but the ordering argument does not depend on reachability
rates, only on the order of mutation vs failure.

### 1.3 What the fork already covers (do not re-fix)

- Crash atomicity of the whole rename for describable
  shapes, including IA destination, spill, split, listed
  moved file, held target (staged Deallocate + cluster
  ClearBits, round 258) — rounds 261–271. The handover
  must not regress any of it; §5 is written against these
  invariants.
- Post-return cleanliness for indescribable shapes:
  round-257 force-write + post-iput flush.
- -ENOSPC is not a filesystem error at the rename sites
  (round 300); the volume stays read-write.
- Stored-case target: `uname_new` arriving at
  `__ntfs_vfs_rename` is the stored spelling, the replaced
  target keeps its spelling, same-inode and case-only
  shapes are resolved in `ntfs_vfs_rename` before this
  function is called (round 301). The handover inherits
  all of that: the entry it replaces is found by the
  stored name, and the new key carries the same bytes.
- Locking: D15 order, file i_rwsem (round 298),
  rename-onto-ancestor refused before file locks,
  deleted-target cleanup after unlock. The new order
  mutates the same inodes under the same locks; no lock
  change is needed or wanted.

## 2. Upstream `35e041b`, audited

The rename-over part of the commit is four pieces in
`core/vfs/namei.c` plus one in `core/ntfs/index.c`:

- **`ntfs_new_file_name(ni, ni_mrec, dir_ni, name, …)`** —
  `__ntfs_link`'s $FILE_NAME construction split out:
  parent mref, POSIX type, dup-info sizes/flags (directory
  zeroing, sparse/compressed size, hidden-dotfile), times.
  Pure construction, no mutation. Fork: extract verbatim
  from `__ntfs_link`, checking the fork's fn construction
  for divergences (EA packed-size union field, reparse
  tag — the index copy and record copy of $FILE_NAME
  legitimately differ at offset 60; today `__ntfs_link`
  uses one fn for both index add and attr add, and the
  handover does the same, so no new divergence is
  introduced, but phase 1 must diff the two constructions
  field by field).
- **`ntfs_unpair_name(ni, dir_ni, name, …)`** — if the
  named $FILE_NAME is WIN32 or DOS and its partner exists,
  remove the partner's index entry and $FILE_NAME
  attribute, drop link count, then
  `ntfs_name_stands_alone` on the survivor. The partner
  index remove is the only space-needing step and it
  comes first. Returns 0 also when not paired.
- **`ntfs_name_stands_alone(ctx, dir_ni)`** — flips the
  surviving half's type to POSIX in both the index entry
  key and the $FILE_NAME attribute. Takes no space. Also
  called from `__ntfs_delete`'s error path: if the WIN32
  half's index remove fails after the DOS half went, the
  survivor is made POSIX so the file stays deletable.
- **`__ntfs_delete(…, new_fn, new_mref)`** — `ntfs_delete`
  with an optional handover: instead of
  `ntfs_index_remove`, `ntfs_index_replace_filename`
  hands the entry to the new inode; the rest of the
  delete (attr remove, link count, $R, free) is
  unchanged. The name must not be half of a pair.
- **`ntfs_index_replace_filename(dir_ni, fn, mref)`** —
  index lookup by the new fn (same name, so same key
  position), key-length equality check (-EIO on
  mismatch), overwrite mref + key bytes in place, mark
  root record dirty or write the IA block
  (`ntfs_icx_ib_write`). No allocation.
- **`ntfs_rename_over(old…, new…)`** — the ordering:
  build fn, `ntfs_attr_add` the new $FILE_NAME on the
  moved file + link_count++, `ntfs_unpair_name` on the
  target, `ntfs_delete` the old name, then — "no way
  back from here, and nothing that needs space" —
  `__ntfs_delete` the target with handover. Errors in
  the space-needing steps roll back the attr add
  (find + `ntfs_attr_record_rm` + link_count--); rollback
  failure is `ntfs_error` "inconsistent metadata". A
  handover failure is likewise `ntfs_error` and the
  error is returned with the old name already gone.

What upstream does **not** have, and the fork must add:
any journal staging (upstream has no $LogFile writer),
the abort-undo ledger interaction, IB_LSN/MR_LSN stamps,
the force-write gate, listed-file $ATTRIBUTE_LIST
staging, and the D15/round-298 lock order (already in
the fork; upstream's rename_over runs under whatever
locks its caller took, which in the fork is the existing
set — no change).

What upstream changed that the fork should **not** take:
the case-only rename rework in `ntfs_vfs_rename` (both
spellings momentarily in the directory, $I30 exact-name
ordering). Round 301 deliberately kept the .ntfstmp
dance because the journal staging was built and verified
around it; nothing in the handover needs the upstream
case handling, since case-only and same-inode shapes
never reach rename-over (§4). Also not taken:
`ntfs_ir_make_space()` read-only on index outgrowing its
record — open upstream too, separate item.

## 3. Design

### 3.1 New order inside `__ntfs_vfs_rename`

Only the `new_inode != NULL` branch changes. Begin,
extent counts, listed-same-inode fail-closed check, D15
locks, BeingDeleted checks and the empty-dir check are
unchanged and stay before any mutation. Then:

```
preflight (no mutation): handover eligibility (§3.2)
  └─ ineligible ──► legacy order (today's steps 1–5)
eligible:
  1. fn = ntfs_new_file_name(old_ni, …, new_dir_ni, uname_new)
  2. snapshot moved file's $ATTRIBUTE_LIST (if listed) for
     stage_link_attr growth diff   [journal, if ut]
  3. ntfs_attr_add(old_ni, AT_FILE_NAME, fn); link_count++
        └─ err ──► err_out (nothing else mutated)
  4. stage_link_attr(ut, old_ni, new_dir_ni, uname_new)
        └─ staging err ──► abort ut, proceed unjournaled
  5. ntfs_unpair_name(new_ni, new_dir_ni, uname_new, &ut)
        └─ err ──► rollback attr add, err_out
  6. ntfs_delete(old_ni, old_dir_ni, uname_old, &ut)
        └─ err ──► rollback attr add, err_out
  7. stage_list_final(ut, old_ni)   [round 271, as today]
        └─ staging err ──► abort ut, proceed unjournaled
  8. handover preflight: locate target entry, check key
     length, capture before-image   [journal, if ut]
        └─ err ──► restore old link (§3.6), err_out
  9. __ntfs_delete(new_ni, new_dir_ni, uname_new,
                   HANDOVER fn/mref, &ut)
        stages: whole-value handover update, target
        $FILE_NAME DeleteAttribute, $R removal, free
        staging — the existing unlink helpers
 10. timestamps; commit/abort at err_out; cleanup;
     force-write gate — all as today
```

`mutated` is set at step 3 (first mutation), not at
preflight. `op_allocated` capture moves to just before
step 8 (allocations complete by then: attr add, unpair
partner remove and old delete are removal-only except
attr-add extent/list growth; the handover allocates
nothing). The ledger is live from begin to commit/abort
exactly as today, so abort-undo composition is unchanged
(§5.2).

Note what disappears from the rename-over path: the
destination-index snapshot inside `__ntfs_link`
(`ntfs_journal_rename_snapshot_link`) and the whole
index-Add staging diff. Rename-over no longer splits,
spills or reparents the destination index, so the
G40a/b/c fail-closed shapes (rounds 272–276) do not
arise on this path at all. They remain for no-target
rename and hard link, untouched.

### 3.2 Preflight eligibility

Decided after locks, before mutation; failure means
legacy order, with the reason recorded for phase-4
coverage measurement. Eligible requires:

- Target entry locatable by stored name in the
  destination index (root — including extent-record root
  via the existing `resolve_index_root` path from round
  266 — or IA block, leaf or separator) with key length
  equal to the new fn length. Name bytes are the stored
  spelling on both sides, so lengths match by
  construction; the check is corruption defence, as
  upstream.
- Moved file's link count non-zero (upstream checks in
  rename_over; `__ntfs_link` checks today — keep the
  check, move it to preflight so it precedes mutation).
- Not the listed same-inode shape (already fail-closed
  to force-write before locks; it also stays on legacy
  order — in practice unreachable, §4).

Explicitly **not** eligibility conditions: journal
transaction open (begin failure → new order unjournaled
+ force-write; live failure atomicity does not depend
on the journal), target has object ID (journal check
aborts the transaction inside the delete tail, as
today; live order still protects the target), target
is a reparse point / symlink / empty directory / held
open elsewhere (§4), destination index has an IA,
moved file is listed (attr staging + list-final cover
it, rounds 266/271).

### 3.3 Handover staging: whole-value update

New journal helper, e.g.
`ntfs_journal_rename_stage_handover(ut, new_dir_ni,
uname_new, fn, mref)`:

- Locate the entry (shared lookup with the live
  `ntfs_index_replace_filename` — one lookup, used for
  preflight, before-image capture and the live replace,
  so the three cannot disagree about which entry).
- Capture the before image: whole $INDEX_ROOT value
  (resident, in whichever record holds it) or the IA
  block's used portion, following split staging's
  whole-block convention.
- After the live replace, stage UpdateResidentValue
  (root) or UpdateNonresidentValue (IA block) with
  before/after images, and register the stamp target:
  IB_LSN for the IA block, root-extent MR_LSN for an
  extent-held root — the round-263
  `stamp_unlink_index_targets` lists, which
  `ntfs_journal_rename_commit` already stamps.
- Staging failure (log full, allocation for the record
  buffer): abort the transaction, proceed with the live
  handover unjournaled behind the force-write gate.
  Never fall back to legacy order at this point (§0).

Why not Delete+Add staging: the delete half is
offset-based with identity compare (round 258) and
shifted-offset tolerance (rounds 273/275); composing
delete-then-add at one offset inside a transaction
whose undo must restore the target entry exactly is a
new replay proof. Whole-value update is already proven
by split/spill staging, its undo is the before image,
and its redo is idempotent under the stamps. The only
cost is log space, bounded by one IA block.

Separator entries: the target entry may be an internal
separator (subnode pointer set). Replacing key+mref in
place keeps name ordering (same name bytes) and leaves
the subnode pointer untouched; the whole-block image
covers it without promotion logic. Phase 0 must probe
a separator target explicitly, including replay undo
restoring the separator.

### 3.4 `__ntfs_delete` mode split

Fork `ntfs_delete(ni, dir_ni, name, name_len, need_lock,
&jtp)` gains a mode, mirroring upstream's `new_fn`
parameter but journal-aware:

- `DELETE_ENTRY` — today, unchanged (unlink, old-name
  delete, rollback deletes, legacy rename-over).
- `HANDOVER_ENTRY(fn, mref)` — step 9 only: stage
  handover (§3.3) instead of `ntfs_journal_unlink_stage_index`,
  live `ntfs_index_replace_filename` instead of
  `ntfs_index_remove`; everything after (stage_attr,
  attr_record_rm, link count, list shrink staging, $R,
  stage_free, cleanup flag) identical.

The DOS/WIN32 pair walk inside `ntfs_delete` (two-step
pair removal) must not run in handover mode: unpair
(step 5) has already reduced the target to one POSIX
name. Assert/return -EINVAL if a pair is found in
handover mode — that is a programming error or
corruption, and it is detected before the live replace
if the check is placed with the entry lookup.

### 3.5 Unpair / stands-alone staging

Upstream's unpair is three mutations: partner index
remove, partner $FILE_NAME remove (+ link count), type
flip on the survivor (index key + attribute). Fork
staging:

- Partner index remove: existing
  `ntfs_journal_unlink_stage_index` on the partner fn,
  before the live remove, as in `ntfs_delete`.
- Partner $FILE_NAME remove: existing
  `ntfs_journal_unlink_stage_attr` + list-shrink staging
  if the target is listed (round 274 shape).
- Type flip: the index-key byte is subsumed by the
  handover whole-value update *only if* the before
  image is captured after the flip — but then undo of
  the handover restores a POSIX-typed entry while undo
  of the partner delete re-adds the DOS partner: a
  POSIX+DOS pair, which `ntfs_delete`'s pair walk does
  not expect. Two clean options, phase 0 decides by
  probe: (a) capture the handover before-image *before*
  unpair, so undo restores the WIN32 entry and the
  partner delete undo re-adds its pair — but the
  after-image must then be built from the post-flip,
  post-handover bytes, and any other entry the unpair
  touched in the same block (partner in same leaf) is
  inside both images, which is correct only if staging
  order/undo order compose; (b) stage the type flip
  explicitly as a small UpdateResidentValue on the
  target record + whole-value update of the entry's
  block/root, ordered before the partner-delete
  staging so undo runs flip-last. Option (b) is more
  records but each is independently proven; (a) is
  fewer records with a composition proof. Default to
  (b) unless phase 0 shows (a) trivially safe.
  The attribute-side type byte is likewise staged
  (UpdateResidentValue on the target record) or, if
  option (a), captured in the staged DeleteAttribute
  before-image — same decision.
- Failure inside unpair: partner index remove -ENOSPC
  is the expected shape; nothing else has mutated on
  the target, rollback is just the attr-add undo
  (step 5 error path). Partner attr remove failure
  after its entry went: stands-alone flip first (as
  upstream's delete error path), then error out; the
  target keeps one POSIX name — deletable, rename
  failed, moved file untouched. Journal: abort;
  force-write lands the live state.

`ntfs_name_stands_alone` in plain `ntfs_delete`'s
error path (upstream hunk) is the same helper; taking
it for unlink too is phase 3 scope, decided there —
it fixes a real pair-delete failure shape independent
of rename.

### 3.6 Rollback and the point of no return

- Steps 3–6 errors: rollback = remove the added
  $FILE_NAME (find by parent+name, `ntfs_attr_record_rm`,
  link_count--), abort transaction, `mutated` stays
  true if anything mutated (attr churn, partner loss)
  so the force-write gate lands the live state when
  unjournaled. Rollback failure: `ntfs_error`, volume
  read-only — upstream's answer, kept; it needs a
  second independent failure.
- Step 8 preflight error (entry vanished, key length
  mismatch — corruption class, since locks are held
  and renames serialised): old name is already deleted
  and the new attr added. Restore attempt: re-link the
  old name (`__ntfs_link(old_ni, old_dir_ni, uname_old,
  NULL)` unjournaled after aborting `ut`), then
  rollback the new attr. If restore succeeds, return
  the preflight error with both files as they were
  (minus partner). If it fails, `ntfs_error` +
  read-only. This is deliberately stronger than
  upstream (which returns the handover error with the
  old name gone); §11 asks the parent to confirm.
- Step 9 errors: by construction only I/O or
  corruption (no allocation). Same restore attempt if
  the entry was not yet replaced; if the replace
  landed but a later tail step failed (attr remove,
  $R, free staging is non-fatal abort-only), the
  rename has effectively happened — return success if
  the live state is the post-rename state and only
  staging failed (abort + force-write), else
  `ntfs_error` + read-only with the error returned.
  Phase 0 enumerates which tail steps can fail live
  vs staging-only; the design rule is: staging failure
  never fails the rename (standing rule), live failure
  after the replace is a volume error, not a clean
  -errno.

## 4. Shape matrix

| shape | path | notes |
|---|---|---|
| Plain file over file, root entry | handover | Whole-root UpdateResidentValue. |
| Plain file over file, IA leaf entry | handover | Whole-block UpdateNonresidentValue + IB_LSN stamp. The common big-directory/root case. |
| Target entry is IA separator | handover | In-place key/mref replace, subnode untouched; phase-0 probe + replay pin required. |
| Destination root in extent record | handover | Root resolved via round-266 path; root-extent MR_LSN stamp. |
| DOS/WIN32 paired target | handover, phase 3 | Unpair first (§3.5); partner loss on later failure is accepted (upstream semantics). Before phase 3: preflight-ineligible → legacy. |
| Cross-directory | handover | Attr fn parent = new dir; old delete in old dir; stamps cover both dirs + moved + target records. |
| Empty-dir target, file or dir moved | handover | Empty check pre-mutation as today; target tail is the dir delete tail. Moved dir's $FILE_NAME parent updates via fn; no dotdot entry exists in NTFS. |
| Non-empty dir target / type mismatch | refused pre-mutation | Existing checks in `ntfs_vfs_rename` / empty-dir check; unchanged. |
| Symlink/reparse target | handover | $R removal in delete tail, staged as today. |
| Object-ID target | handover, unjournaled | Journal check aborts txn in delete tail (today's behaviour); live order + force-write. In-mutation window as today. |
| Held-open target | handover | Link count 0, BeingDeleted, staged free describes evict; entry points at moved file from the replace on — the round-257 held-target window (index landed, evict outside flush) does not arise on the success path. |
| Listed moved file | handover | List snapshot before attr add, growth staged in stage_link_attr, shrink staged by list-final after old delete (rounds 266/271 order preserved). |
| Listed target | handover | List-shrink staging in delete tail (round 274); partner removal likewise if paired. |
| Same inode, another own name | no-op, never reaches here | Round-301 POSIX no-op in `ntfs_vfs_rename`. Listed same-inode fail-closed check stays as belt-and-braces. |
| Case-only rename | .ntfstmp dance, never reaches here | Two no-target renames; handover not involved. Phase 0 verifies the second leg cannot present a target. |
| Rename onto ancestor / target == old_dir | refused pre-lock | Round 298; unchanged. |
| Full volume, net-zero entries | handover succeeds | No index allocation anywhere in the path; attr add may still need an extent record — if that fails, clean -ENOSPC, target intact. |
| Log full at staging | handover, unjournaled | Abort + force-write; never legacy order after preflight (§3.3). |
| Journal begin failure | handover, unjournaled | As above; `mutated && !journaled_commit` gate. |

## 5. Crash, replay and abort composition

### 5.1 Commit path

Staged record order = live order: CreateAttribute (new
$FILE_NAME) [+ list growth records], partner
DeleteIndexEntry + DeleteAttribute [+ flip records,
§3.5], old-name DeleteIndexEntry + DeleteAttribute
[+ list shrink], list-final, handover whole-value
update, target DeleteAttribute, $R DeleteIndexEntry,
Deallocate + ClearBits (record + clusters, round 258).
Commit appends the commit record and stamps MR_LSN
(moved, old dir, new dir, target, $Reparse) + IB_LSN /
root-extent stamps, exactly the round-263/266 commit
helper. Crash before commit: ACTIVE transaction, replay
undoes in reverse — handover before-image restored
(target entry back), old name re-added, partner
re-added, new attr deleted — pre-op state. Crash after
commit: redo to post-op; stamps make a second replay
skip. The entry at every replay intermediate state
points at a record whose $FILE_NAME state the same
transaction describes; there is no window where the
entry points at a freed record, which was the
round-257 tear.

### 5.2 Abort path and the ledger

Abort (staging failure, or live error at err_out)
discards staged records via plain abort or the
compensating abort-append for ledger allocations
(round 203): attr-add extent record / list clusters
are ledger entries from begin, so their bits are
compensated if the live rollback did not already free
them, and the force-write forgets the compensating
transaction once layout is durable. Live rollback
(§3.6) is what restores names; the journal abort only
ensures replay does not resurrect staged halves. The
two must not double-restore: rollback runs live under
the locks before err_out; abort at err_out touches
only the log. Crash between live rollback and abort
record durability: replay undoes the ACTIVE staged
records onto a disk that may already hold rolled-back
bytes — this is the existing abort composition every
carrier relies on (identity compare round 258,
shifted-offset tolerance rounds 273/275, dead-incarnation
skip round 259); phase 0 adds a crash copy at exactly
this point for the handover shape rather than assuming.

### 5.3 Failure-atomicity vs crash-atomicity

The design's claim is deliberately narrow: *live*
failure (any -ENOSPC, and preflight corruption) leaves
both names as they were, partner loss excepted; *crash*
atomicity is whatever the journal already provides for
the shape (full for staged shapes, force-write
post-return for fail-closed shapes, in-mutation window
unchanged for unjournaled shapes). Handover does not
widen any crash window: the target entry is never
absent, and the moved file's new $FILE_NAME exists
before its entry does (an orphan attr with parent =
new dir, described by the staged CreateAttribute;
undo removes it, redo keeps it and the handover
completes it).

### 5.4 Second replay / idempotence

Whole-value redo after the after-image already landed:
IB_LSN/MR_LSN stamps gate re-apply, as split staging.
Undo after before-image landed: same stamps. The
DeleteAttribute/CreateAttribute pair for the two
$FILE_NAMEs on different records has no interaction.
Partner-delete undo re-adding a DOS entry beside a
POSIX survivor is the one composition §3.5 option (a)
would create; option (b) avoids it by construction.

## 6. Interaction with the force-write gates

Both gates keep firing exactly as today
(`op_allocated`, extent growth, `mutated &&
!journaled_commit`, post-iput flush when unjournaled).
On the handover path `op_allocated` will fire whenever
the attr add allocated, journaled or not — belt-and-
braces, as R261 decided for the IA Add. No gate is
narrowed in this design; phase 4 may measure how often
the handover path stands unjournaled and whether the
legacy path is still reachable at all.

## 7. Fail-closed boundaries

- Preflight-ineligible (§3.2): legacy order, journaled
  or not as today. Counted for phase 4.
- Staging failure at any point after preflight: abort,
  live handover order continues unjournaled, force-write
  at op end. Never legacy order.
- Paired target before phase 3 lands: preflight-
  ineligible → legacy (phase 2 ships without pair
  support rather than half-supporting it).
- Handover live failure: restore attempt, else
  `ntfs_error` + read-only (§3.6). Not a clean -errno
  path; upstream agrees.
- `ntfs_ir_make_space()` read-only shape: untouched,
  separate item; if it fires inside unpair partner
  remove or old delete, it behaves as today (volume
  error), and the rollback still runs.

## 8. Residuals and honest limits

- Partner loss on failed rename-over of a paired target
  is accepted upstream semantics, not a defect; the
  surviving name is POSIX-typed and fully usable.
- Whole-block log records: rename-over in a big
  directory writes up to an IA block's used portion to
  $LogFile. Bursts of rename-overs fill the log faster
  than plain unlinks; flush-on-pressure at begin
  (round 109) already covers the carrier. Phase 0
  measures log growth per handover vs per legacy
  rename-over; if it is a problem, the Delete+Add
  staging alternative is the fallback, with its own
  replay proof.
- In-mutation crash window for unjournaled shapes
  (object-ID target, begin failure, staging abort)
  remains, as in every carrier. Handover shrinks its
  consequence (entry never absent, target never freed
  before the replace) but does not close it.
- The restore attempt (§3.6) is new live code on a
  corruption-class path; it can itself fail. It is
  bounded (one __ntfs_link + one attr remove) and its
  failure mode is the upstream one (read-only).
- Eligibility coverage is unknown until measured;
  if preflight rejects common shapes, phase 4 keeps
  legacy order indefinitely and the tally note must
  say so.

## 9. Phase plan

### Phase 0 — probe (no driver change landed)

On the main-clone tree at merge-time head, with
full-volume fixtures in the style of
`test_full_volume_list_names` / `test_enospc_names`:

1. Reproduce the three §1.2 -ENOSPC points and the
   net-zero success shape on today's order; record
   which are reachable and the exact end states.
   (Inferred → measured, or the design shrinks.)
2. Separator-entry target: confirm index lookup finds
   it, key-length check passes, and a hand-built
   whole-block UpdateNonresidentValue replays undo/redo
   correctly (crash copies pre/post commit, second
   replay).
3. Paired target: decide §3.5 option (a) vs (b) by
   probing replay of partner-delete undo beside a
   POSIX survivor.
4. Case-only dance second leg presents no target;
   same-inode shapes never reach `__ntfs_vfs_rename`
   with `new_ni == old_ni` except the listed
   fail-closed shape.
5. Log growth per handover vs legacy; tail-step
   failure enumeration for §3.6 step 9.
6. Crash copy between live rollback and abort (§5.2).

**Phase 0 results (round 304, measured 2026-12-29).** Shapes (1)
and (4) are one event and reachable: single rename-over into a big
directory always succeeds at zero free clusters (same entry size,
same position), but sequential rename-over in sorted order
unbalances the tree until a re-add must split a full IA block —
189/200 succeed, 11 fail -ENOSPC with the target gone (plain
link/create at a failed position also -ENOSPC, attributing the
failure to the index add). Shape (2) is reachable: moved record
needing $ATTRIBUTE_LIST conversion, ordinary records exhausted,
only tail-reserve records free — rename -ENOSPC, target gone;
freeing one record first makes it succeed. Shape (3)'s old-name
delete point was not reached: 2,100 plain unlinks on full volumes
never failed, and rename failures first attributed there were
link-step failures. Separator targets rename over fine today
(sequential sweep covers them); hand-built whole-block replay,
paired-target staging, and the rollback/abort crash copy were not
probed (no raw-record injection hook, no DOS-pair fixture, no
mid-rename crash hook) and move to phase 2/3 pins. Legacy IA
rename-over is 16 log records; handover trades two small index
records for one whole-block update (up to 2x4096 B payload).
Tail steps after the replace: only `ntfs_attr_record_rm` can fail
live; every staging step aborts-only; $R/object-id removals return
void. Pins: `test_rename_over_full_index`,
`test_rename_over_full_attr` in test_faults.c record the measured
target-loss end states for phase 2 to flip.

### Phase 1 — extraction (mechanical, behaviour-preserving)

`ntfs_new_file_name` out of `__ntfs_link`;
`stage_link` split into attr/index halves with the
composed helper unchanged for existing callers;
`ntfs_delete` mode parameter with only `DELETE_ENTRY`
used; `ntfs_index_replace_filename` landed unused or
behind the mode. Gate + existing rename pins
(rounds 257/266–271/298/300/301) green, no behaviour
change claimed.

### Phase 2 — handover for unpaired targets

Preflight + new order + whole-value staging +
rollback/restore (§3.6). Paired target stays legacy
via preflight. Pins: full-volume rename-over matrix
(each §1.2 point now clean -ENOSPC or success, target
intact), crash copies at each step boundary
(undo to pre-op, redo to post-op, second replay),
separator target, cross-directory, empty-dir target,
held target, listed moved/target, log-full staging
abort → unjournaled handover + force-write. Negative
control: revert namei/journal/index hunks, pins fail
at the predicted points.

**Phase 1+2 results (round 305, 2026-12-29).** Landed
together: `ntfs_new_file_name` extraction, `stage_link`
attr/index split with the composed helper unchanged,
snapshot split, `__ntfs_delete` handover mode,
`ntfs_index_replace_filename`, preflight eligibility
(paired DOS/WIN32 targets stay legacy), the new order,
whole-value handover staging (UpdateResidentValue /
UpdateNonresidentValue with real undo, IB_LSN /
root-extent stamps), rollback and restore. The phase-0
pins flipped: the sequential full-volume sweep loses no
target, and the attribute-add shape fails clean -ENOSPC
with the target intact. A separator/IA sweep plus
empty-directory target crash pin was added; cross-dir,
held, listed moved/target shapes ride the existing
r266/r271/r274 pins through the new order. Log-full
staging abort is not separately pinned (no staging
fault hook); it follows the standing abort +
force-write rule. Pin cost trimmed: the attribute
pin's free-one control image dropped (attribution
measured in phase 0) and the index sweep cut 200 -> 185
(legacy losses at 173-178, 193-197).

### Phase 3 — paired targets

Unpair + stands-alone with §3.5 staging (option from
phase 0); preflight pair rejection removed. Pins:
paired target success, partner-remove -ENOSPC clean
failure, failure after unpair leaves POSIX survivor
deletable, crash/replay compositions. Decide here
whether plain unlink takes the stands-alone error
path too; if yes, pin pair-delete failure separately.

**Phase 3 results (round 306, 2026-12-30).** Landed
with §3.5 option (b), explicit staging:
`ntfs_journal_rename_stage_name_flip` stages the
survivor flip as a whole-value entry update with a
synthesized after-image (type byte POSIX) plus a
one-byte resident update of the $FILE_NAME type,
ordered before the partner-delete staging so undo
runs flip-last; `ntfs_unpair_name` then removes the
partner (existing unlink staging) and flips the
survivor live; `ntfs_name_stands_alone` is the live
flip. Preflight now accepts exactly the named name
plus at most its pair partner in the destination
directory; any other name there keeps the legacy
order, whose delete leaves the other names standing.
Plain unlink took the stands-alone error path too
(the §11.4 decision): a WIN32 index-remove failure
after the DOS half went flips the survivor to POSIX,
and `ntfs_vfs_unlink` force-writes after a failed
delete that may have mutated. Pins: paired
full-volume attribute-add shape fails clean -ENOSPC
with the pair whole; partner-remove failure (test
hook) leaves the pair intact and the rename
retryable; pair-delete failure (test hook) leaves a
POSIX survivor a second unlink deletes; IA sweep of
40 paired targets plus a root pair renamed over its
DOS name journals throughout (force-write hook
silent), crash copy replays clean, second replay
redoes 0, STRICT ntfsck clean. Test pairs are built
from two hard links with types flipped in place by
`ntfs_test_set_name_type` (the driver creates POSIX
names only; no DOS-pair fixture existed).

### Phase 4 — evaluate only

Measure preflight rejection rate and unjournaled rate
on the handover path across the suite; decide whether
legacy order can be deleted or stays as the permanent
fail-closed net; update the triage doc tally
(`35e041b` ported, or partly ported with the residual
named). No gate narrowing without its own evidence.

**Phase 4 verdict (round 306, 2026-12-30).** Legacy
order stays as the permanent fail-closed net; it is
not dead code. After phase 3 the preflight rejects
only: same-inode rename (case-only, the .ntfstmp
dance), zero-link-count target, a target carrying
other names in the destination directory (a
legitimate hard-link shape whose other names the
legacy delete leaves standing — handover would need
its own design and pins to preserve them), and an
unlocatable or mismatched entry (corruption). Every
rename-over shape in the suite takes the handover
order and journals (force-write hook silent in the
phase 2/3 pins); the unjournaled path remains the
staging-failure abort behind the force-write gate.
Deleting legacy would buy nothing measurable and
lose the fail-closed net for corruption shapes.
Triage tally: `35e041b` ported, with the upstream
case-rename rework not taken by design (§2) and
`ntfs_ir_make_space()` read-only still open upstream.

## 10. Out of scope

- Upstream case-rename rework (§2); .ntfstmp dance stays.
- `ntfs_ir_make_space()` read-only (open upstream).
- Round-226 (i) -EIO vs -ENOSPC decision; G40c
  residuals; round-224 (b); round-177 (a).
- No-target rename and hard-link ordering (no target
  to lose; link-then-delete-old is already
  failure-atomic enough: failure leaves both names).
- Windows items, signing — blocked as recorded.

## 11. Open questions for the parent

1. Restore attempt on handover/preflight failure
   (§3.6) vs upstream's plain `ntfs_error` + return:
   design recommends restore; it is new code on a
   corruption path, so it is the parent's call.
2. Whole-block log record per IA handover (§3.3/§8):
   accept, or require phase 0 to also prove the
   Delete+Add staging alternative before phase 2?
3. Legacy path retention: phase 4 decides on
   measurement; is there a coverage bar (e.g. zero
   preflight rejections across the suite) the parent
   wants set now?
4. Stands-alone in plain unlink (phase 3 decision):
   in scope for this item or a separate follow-up?
