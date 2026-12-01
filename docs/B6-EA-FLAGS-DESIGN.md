# B6: journal the EA handler's flags path (round 60, sweep item B6)

## 1. The defect

The VFS xattr handler's flags path — `ntfs_setxattr` in `core/ntfs/ea.c`,
`system.ntfs_attrib` / `system.ntfs_attrib_be` / `system.dos_attrib` —
changes `$SI` flags with **no journal transaction**. The `$EA` path in the
same handler begins an EA transaction (`ntfs_journal_ea_begin`); the flags
path just mutates `ni->flags`, marks the inode dirty, and returns success.
GAPS.md §1.2 Phase 3 EA already records this: the flags path "changes $SI
flags only, no $EA, and belongs to the setattr class".

The public `ntfs_setattr` (`core/vfs/api.c`) does NOT have this hole: it
begins a setattr transaction before the FLAGS mutations. Only the handler
entry point is unjournaled — a `setfattr -n system.ntfs_attrib` (or any
VFS setxattr on those names) is the hole.

Crash consequences, in order of severity:

1. **Durability loss of a completed operation.** The setxattr returns
   success with no `$LogFile` record. A crash before the MFT record's
   writeback lands loses the change. The user was told it succeeded.
2. **Parent `$FILE_NAME` dup vs `$SI` skew.** The flags path sets
   `NInoSetFileNameDirty(ni)`, so the parent index entry's dup
   `$FILE_NAME` (which carries `file_attributes`) is rewritten on
   writeback — a *different* MFT record from the file's own, flushed
   separately. The dup can land while the file's `$SI` does not, or
   vice versa. Replay has no record of either, so it cannot fix the
   skew.
3. **Replay-constructed `$SI`/`$DATA` mix, conversion case only.** When
   the SPARSE/COMPRESSED bit flips on an empty regular file,
   `ntfs_new_attr_flags` also rewrites the `$DATA` attribute header
   (flags bits, `compressed_size` field appearing/disappearing, the
   record layout shifting by 8 bytes). `$SI` and `$DATA` live in the
   *same* MFT record, so a torn write cannot split them — but a
   crash after commit and before the record's flush can: replay
   redoes the `$SI` flags (new) while the on-disk `$DATA` header
   stays old. The live driver never produces that state. For an
   empty file the mismatch is latent (no data to misread) until the
   first write, which would then allocate where a sparse file would
   leave a hole; `ntfsck` may also flag the `$SI`/`$DATA` flag
   disagreement.

## 2. The family

Three shapes, one fix:

| shape | trigger | on-disk effects |
|---|---|---|
| flags-only, byte | `system.dos_attrib` (1 byte) | `$SI` flags low byte only |
| flags-only, word | `system.ntfs_attrib[_be]` on a directory, or on a regular file where the SPARSE/COMPRESSED bits do not flip (no-op conversion, or the file is non-empty and the conversion is refused) | `$SI` flags only |
| conversion | `system.ntfs_attrib[_be]` on a regular file where SPARSE/COMPRESSED flips | `$SI` flags + `$DATA` attribute header/layout change |

The conversion runs only on **empty** files: `ntfs_new_attr_flags`
refuses a non-empty file (`-EOPNOTSUPP`, "Can't change
sparced/compressed for non-empty file"). So the `$DATA` change never
allocates or frees clusters, never touches `$Bitmap`, and never changes
sizes — the `$DATA` attribute stays empty (`data_size` 0, empty mapping
pairs). Its header flips resident→non-resident (empty file gaining
SPARSE/COMPRESSED, via `ntfs_attr_make_non_resident(ni, 0)`) or stays
non-resident with a changed header. No `$Bitmap` delta is staged for
either shape.

## 3. The fix

Reuse the **setattr transaction** in the handler's flags path — the
documented home for this change — with one addition:

* In the handler, after the flags value is computed and validated and
  before any mutation, call `ntfs_journal_setattr_begin`. On begin
  error, warn and proceed unjournaled with `st == NULL`, the `api.c`
  pattern. A begin that returns NULL (symlink/special file, attribute
  list, non-resident `$EA`, no writer) proceeds unjournaled, as today.
* For a regular file, also call a new
  `ntfs_journal_setattr_snapshot_data(st, ni)`, which snapshots the
  `$DATA` attribute's bytes and record offset as they stand at begin
  (whole `attr_record`, from the mapped base record). Directories have
  no `$DATA`; the snapshot is skipped and the stage step is a no-op.
  The snapshot is what gates the new stage step — `api.c` never calls
  it, so the plain setattr path is unaffected.
* The mutation runs unchanged (`ntfs_new_attr_flags` under `mrec_lock`,
  then the `set_fattr` block). On any error after the begin, abort the
  transaction.
* In the handler's `out:` block, after the existing ctime bump and
  under `mrec_lock` (the `$EA` finish's pattern), map the record and
  call `ntfs_journal_setattr_finish` — which stages and commits, or
  aborts on stage failure / no-op / truncate-marked-unjournaled.
  Exactly one of `et` / `st` is non-NULL per call: the flags path and
  the `$EA` path are mutually exclusive branches.

The setattr carrier already stages everything the flags-only shapes
need, with no changes:

* `$SI`: `stage_setattr_si` — `UpdateResidentValue` on the first 36
  bytes, old from the begin snapshot (in-memory state), new from
  in-memory state at stage. The ctime bump in `out:` happens before
  the finish, so the staged `$SI` carries the new ctime — the live
  bytes.
* Parent `$FILE_NAME`: `stage_setattr_filename` — `UpdateFileNameRoot`
  per `$FILE_NAME`, staged only on change; the new flags are the
  file's current flags, so a flags change stages the dup.
* `$EA` pair: `stage_setattr_ea` — unchanged bytes stage nothing.

### 3.1 The `$DATA` stage step

A new `stage_setattr_data`, called between `stage_setattr_si` and
`stage_setattr_ea` in `ntfs_journal_setattr_stage`, and only when the
begin-time `$DATA` snapshot exists. It compares the snapshot against
the live mapped record at stage time:

* unchanged → stage nothing.
* changed → `ntfs_log_txn_delete_attr` of the begin-time bytes at the
  begin-time offset, then `stage_create_attr` of the new `$DATA`
  bytes at their current offset.

This is the xattr class's proven pattern (`stage_xattr_ads`:
"Flipped resident/non-resident either way: delete the old attribute
and create the new one"), applied to the unnamed default `$DATA`
(`find_attr(mrec, AT_DATA, NULL, 0, &off)`). The redo applies the
delete then the create in order; the undo is the reverse, from the
records' own undo data. A `$DATA` that moved (offset changed for a
reason other than its own layout change) aborts — the stage refuses
to guess, the setattr rule.

### 3.2 Why the stage order is safe

`ntfs_journal_setattr_stage` runs: `$Secure`, `$SI`, `$DATA`,
`$EA`, `$FILE_NAME`. The offsets stay valid at replay time because:

* `$SI` sits **before** `$DATA` in the record, so the conversion's
  layout shift (which moves only `$DATA` and what follows it) cannot
  move `$SI`. Its begin-snapshotted offsets are valid when the `$SI`
  record is applied first.
* The `$DATA` Delete+Create is applied next and moves the record into
  its new layout.
* `$EA` sits **after** `$DATA`; its stage reads the *current*
  (post-conversion) offsets from the live mapped record, which are
  valid once the record is in its new layout.
* `$FILE_NAME` is in the parent's record, unaffected by the file's
  layout change.

### 3.3 The conversion must mark the file name dirty (live path)

The journal stages the parent `$FILE_NAME` dup, but the *live* path
must also update it in memory — that is what flushes the parent's
record at sync and retires the dup's dirty page, so a synced replay
skips it. The handler's `set_fattr` block marks the name dirty only
when `ni->flags != fattr` — but `ntfs_new_attr_flags` sets the
SPARSE/COMPRESSED bits in `ni->flags` itself during the conversion,
so by the time control reaches `set_fattr` the guard is already false
and the name is never marked dirty. The parent's on-disk dup then
goes stale (old flags) until a replay re-applies it: the conversion
case redid one `UpdateFileNameRoot` on every synced replay while the
flags-only shapes redid zero. Found by a temporary redo-pass trace
during round 60; the fix is in `ntfs_new_attr_flags` itself, where
the bits change: after the SPARSE/COMPRESSED updates it calls
`NInoSetFileNameDirty(ni)`. It only reaches there on a real change
(a no-change set returns early), and the handler already marks the
inode dirty on success, so the writeback runs
`ntfs_inode_sync_filename` and the parent's dup is flushed at sync.
With it the conversion case redids zero, like the flags-only shapes,
and the sync writes two `DeleteDirtyClusters` (file's and parent's
pages) instead of one.

## 4. Lock order

`inode_lock` (handler entry) → `log_txn_lock` (begin) → `mrec_lock`
(mutation and finish) — the `$EA` path's order, unchanged. The begin
maps the record itself, as `ntfs_journal_setattr_begin` does from
`api.c` under `inode_lock`.

The conversion's allocator call (`ntfs_attr_make_non_resident(ni, 0)`)
runs under the WAL gate. For an empty file it allocates no clusters —
the create and truncate classes already run real allocations under
the gate, so this is the weaker case.

## 5. Abort and no-op rules

* Begin NULL / begin error → unjournaled, as today.
* Mutation error (validation, WOF `-EPERM`, conversion
  `-EOPNOTSUPP`) → abort, nothing written.
* Stage failure (`$DATA` moved, `$EA` length change, `$FILE_NAME`
  outside the base record) → abort, the setattr rule; the op
  proceeds unjournaled.
* Nothing staged → abort, no log churn. Note a flags set that changes
  nothing still bumps ctime (the handler's `out:` block), so its
  `$SI` record stages — that is the live bytes, not churn.
* A commit failure marks the volume (`NVolSetErrors`), the `$EA`
  finish's rule: the next mount's replay undoes the partial
  transaction.

## 6. What this round does NOT do

* The xattr class's latent `$SI` one-step-too-far undo (mapped-record
  snapshot, two xattr transactions without a sync) — sweep C11, a
  separate item.
* Mkdir class never staging a `$SI` flags update — sweep C9.
* Truncate-class flags-source shape for handler-flagged sparse files
  — sweep C10. (Note: after this round a handler-flagged sparse file
  *is* journaled through the flags path; C10 is about the truncate
  class reading those flags as its source, a different direction.)
* The reader wart (JOURNAL-DESIGN.md §3.7) — sweep B7.
* The `$LogFile` v2.0 `mark_clean` downgrade — round-59 follow-up.

## 7. Tests and negative controls

* `core/tests/test_journal.c`, handler-driven via
  `ntfs_xattr_handlers[0]` (the `test_journal.c` `$EA` helpers'
  pattern): flags set/clear on a file and on a directory
  (`system.ntfs_attrib`, plus one `system.dos_attrib` byte case);
  sparse conversion on an empty file (set + clear). Each: walk the
  log (record count + op sequence — `$SI` UpdateResidentValue,
  `$FILE_NAME` UpdateFileNameRoot, and the `$DATA` Delete+Create for
  the conversion), replay, live-vs-replayed `$SI`/`$FILE_NAME`/flags
  agree, `ntfsck` clean.
* `core/tests/test_crash.c`, one cut-point sweep per op shape —
  flags set on a file, flags set on a directory, sparse conversion
  on an empty file, dos-attrib byte set. Per cut: pre-replay `ntfsck`
  + coverage, replay, post-replay `ntfsck` + coverage + remount
  read + second replay no-op. The sweeps must find 0 still-bad
  after replay.
* Negative controls: the new tests run against the pre-fix tree must
  fail — the flags change lost after replay (the flush did not land
  before the crash point), and the conversion mix (`$SI` new,
  `$DATA` old) after replay. The control is run by reverting only
  the fix, in the rounds 51–59 pattern.
