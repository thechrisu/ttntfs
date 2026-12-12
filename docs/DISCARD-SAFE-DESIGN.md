# Discard must not disturb anything it doesn't own (round 59, sweep B5)

Finding 34 in docs/UPSTREAM-BUGS.md ("a failed discard of the hibernation
image left the volume writable") was fixed in round 36 by putting `SB_RDONLY`
back when the zeroing fails. Its "Still open" list names two more defects in
the same discard path. Both are fixed here, as one family: the discard path
destroys state it doesn't own, on both the failure and the success path.

## Defect 1 — the journal stays retired

`ntfs_mount()` discards a saved Windows session by switching the volume
read-write first (`ntfs_glue_make_rw()`, `core/vfs/super_glue.c`), which
touches the journal, and only then zeroing `hiberfil.sys`'s header
(`ntfs_glue_zero_hiberfil()`). When the zeroing fails, the volume goes back
read-only — but the journal does not come back:

* Writer opens (v1.1 clean log): the open itself reopens the log — puts the
  NTFS client back in use, clears the clean flag, syncs the restart pages
  (`core/logfile/logfile_repair.c`, `ntfs_log_writer_open_device`).
* Writer refuses (v2.0 log — every modern Windows hibernated volume — or
  unparseable): `ntfs_logfile_mark_clean_device()` rewrites the two restart
  pages; if that fails, `ntfs_empty_logfile()` erases the whole log.
* A failed zeroing puts neither back. Windows then resumes onto a journal it
  did not write.

Note `ntfs_logfile_mark_clean()` writes v1.1 restart pages unconditionally
(`RP_MAJOR_VER`/`RP_MINOR_VER` 1/1, `core/logfile/logfile_open.c`), so
retiring a v2.0 log also downgrades its version. That is a defect in the
retire path itself — it bites every RW mount of a v2.0 volume, not just the
discard — and is NOT fixed here; see Follow-ups.

## Defect 2 — a successful discard hides other errors found at load

The discard clears `NVolErrors()`, which the hibernation check sets to keep a
hibernated volume read-only. But `NVolErrors` is one bit (`NV_Errors`,
`core/ntfs/volume.h`) shared by every load check, and the discard's comment
("every other reason to stay read-only has been ruled out just above") is
wrong: the `$MFTMirr` comparison (`core/ntfs/super.c`, `load_system_files`)
sets the same bit, and the gate above the discard (`!h->dirty`,
`h->logfile_clean`, device writable) does not rule it out.

Reproduced during the finding-34 review: one byte flipped in `$MFTMirr`'s
copy of record 3, mount with `NTFS_MOUNT_DISCARD_HIBERNATION` came up
read-write with reason `NTFS_RO_NONE`, and a create succeeded. Without the
discard flag the same volume stays read-only.

Correction to the BUGS doc: it names the `$Quota` load (`super.c:1719`) as
the second setter. Quota handling was removed in 7.2 (see the
`ntfs_glue_make_rw` comment); no Quota setter remains on current main. The
live non-hibernation load errors that do not fail the mount are the
`$MFTMirr` comparison and the logfile-empty action (`super.c:1718`, reached
only when the superblock is non-read-only during `fill_super`, which the
`super_glue` mount path never is — the mount starts read-only and only
`ntfs_glue_make_rw()` flips it).

## Design

Zero the header BEFORE anything touches the journal, and re-verify the
`$MFTMirr` comparison BEFORE clearing the errors flag. The discard block
no longer calls `ntfs_glue_make_rw()` at all:

1. Gate as before (hibernated, want RW, device writable, journal clean,
   not dirty, flag set).
2. Re-run `check_mft_mirror(vol)` (pure read/compare, already loaded; now
   exported from `core/ntfs/super.c`). If it fails, skip the discard
   entirely: the volume stays read-only for `NTFS_RO_HIBERNATED`, errors
   stay set, nothing is written. The logfile side needs no re-check — the
   `h->logfile_clean` gate already covers it.
3. Zero the 4 KiB header with a raw device write (`ntfs_glue_zero_hiberfil`
   rewritten, same name and signature): resolve `hiberfil.sys`'s `$DATA`
   runs for `[0, 4096)` via `ntfs_attr_vcn_to_lcn_nolock`, `pwrite` the
   zeros run by run through `vol->sb->s_bdev`, then `flush`. Refuse
   (fail closed, stay read-only, journal untouched) when the file is
   resident, compressed, sparse, encrypted, WOF, or a run maps to a hole
   or fails to resolve. Invalidate the file's cached pages afterwards
   (`truncate_inode_pages`) — the hibernation check read page 0 into the
   cache, and a later read must see zeros.
4. On zero failure: restore `NVolErrors` if it was set. The journal is
   untouched — `make_rw` has not run — and the only device write attempted
   is the refused header write. The existing test's "nothing may follow
   the refused one" invariant holds exactly.
5. On zero success: `hib = 0`, `NVolErrors` stays clear (the re-verification
   proved hibernation was the sole load error). The normal flow below calls
   `ntfs_glue_make_rw()` once, exactly as for any clean volume — one journal
   handling, not two. `made_rw` (only ever set in the discard block) is
   removed and the branch collapsed.

The old VFS zero (`do_write` through the page cache) is replaced, not kept
alongside: it needs the volume read-write, which is exactly the ordering
that caused defect 1, and its write is page-cache only, so durability
before `hib = 0` would need a sync during mount. The raw write plus flush
is durable before `hib = 0` by construction.

## Durability / crash argument

The raw zero is the only write before `hib = 0`, and it is flushed before
`hib = 0` is set. A crash before the flush leaves the header intact on
disk: Windows resumes, the volume was never switched read-write, nothing
was written to it. A crash during the 4 KiB write leaves a torn header:
the `hibr` magic and the header checksum cannot both survive a torn
zero, so Windows treats the image as unresumable and boots — a torn zero
can only make the image unresumable, never make a corrupt image look
resumable. A crash after the flush leaves the image discarded and the
volume still read-only until the mount completes; the next mount sees no
hibernation and proceeds as a clean volume.

## Rejected alternatives

* Snapshot the two restart pages before `make_rw`, restore on failure:
  the restore is a best-effort raw write that can itself fail, leaving
  the journal modified with no further recourse; it also weakens the
  existing test invariant (restore writes would follow the refused one).
  The erase fallback cannot be snapshotted at all (whole log).
* Temporarily clear `SB_RDONLY`, VFS-zero, sync, restore: a global flag
  flip during mount with an error path that must never forget to restore
  it, plus sync-during-mount machinery the mount path never exercises.
* A no-destroy `make_rw` mode (refuse instead of retiring when the writer
  cannot open): on a v2.0 hibernated volume the writer never opens, so
  the discard would refuse every modern Windows hibernated volume — the
  feature's entire target. Unacceptable.

## Tests (`core/tests/test_mount.c`)

* Defect 1: after a failed discard, the `$LogFile` restart pages are
  byte-identical to before the mount (snapshot via `pread` at the log's
  first run, `attr_first_run(path, 2, 0x80, ...)`; compare after unmount).
  Existing assertions unchanged: exactly one refused write, no writes
  after it, still hibernated, `VOLUME_IS_DIRTY` clear in both copies.
  Negative control (old order restored): the restart pages differ.
* Defect 2: hibernated volume plus one byte flipped in `$MFTMirr`'s copy
  of record 3 (after `make_hibernated`, before the discard mount). Mount
  with `DISCARD_HIBERNATION | RDONLY_FALLBACK` must succeed read-only
  (`NTFS_RO_HIBERNATED`), refuse create/write with `-EROFS`, and leave
  the flipped byte and the dirty flag as found. Negative control (old
  code): mounts read-write and the create succeeds.
* `test_failed_discard_stays_read_only` itself needs no change: its
  assertions hold under the fix.

## Follow-ups (not this round)

* `ntfs_logfile_mark_clean()` writes v1.1 restart pages unconditionally:
  retiring a v2.0 log downgrades its version on ANY RW mount, not just
  the discard. Needs the retire path to write the log's own version.
* Finding 34's other two still-open items: "a failed discard leaves its
  request behind" (`fskit/NTFS/DiskInventory.swift`, one-shot request not
  withdrawn on failure, keyed by reusable BSD name) and "Discard
  Session… is offered where the discard cannot succeed" (menu offered
  for dirty/unclean-journal hibernated disks). Swift/UI side, not this
  round.
* Round 80 (sweep E18) closed both items above, plus the same shape in
  `replayJournal()`: `discardHibernation()` and `replayJournal()` now
  withdraw their one-shot request when the attempt ends (shared static
  `DiskInventory.withdrawOneShotRequest`, tested in
  `fskit/NTFSTests/DiscardRequestTests.swift`), and the menu offers
  "Discard Session…" only when `Partition.discardCanSucceed` — hibernated,
  mounted read-only, journal clean, dirty mark clear, exactly the core's
  discard gate in `super_glue.c`. The dirty mark is plumbed from the
  status file into `Partition.dirty` by `refresh()`; the journal state
  was already there as `logfileClean`. A hibernated disk that fails the
  gate now offers only Eject.
* Round 172 closed the G46 residual above: `discardCanSucceed` now also
  requires `mediaWritable` (IOMedia's "Writable" — the media's
  writability, which is the serving instance's `dev->read_only`
  inverted; the probe instance's read-only handle never mounts). A
  write-protected hibernated disk is no longer offered the action.
  Pinned by two new cases in `DiscardRequestTests` (media not writable
  alone, and with an unclean journal).
* Round 173 closed the Settings-toggle residual above: `discardCanSucceed`
  now also requires the toggle off. `Partition.readOnlySetting` carries
  the toggle from `SharedSettings.store` (read once per enumeration in
  `leafPartitions()`), and the gate refuses when it is on — the extension
  reads the same key on every mount, so a toggle-on volume remounts
  read-only and the core refuses the discard for want_rw false, after the
  serving instance has already spent the one-shot request. Pinned by two
  new cases in `DiscardRequestTests` (toggle on alone, and with an unclean
  journal). --rdonly is not a hole in the same way: it is a per-mount task
  option the discard remount (DADiskMount, nil options) never carries,
  while the toggle is a stored preference read on every mount.
