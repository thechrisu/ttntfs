# Mount Read-Write Anyway — design note

**Decision (user, 29 Nov 2026, 21:51 GMT): port upstream `0e89ccc`.**
This supersedes the earlier "do not port" instruction. The override is a
safety-policy change, not a bug fix, so the design is recorded here before
any code lands. Port is round 39's first item, in three commits:
`0e89ccc`, then `2f9e578`, then `8dc8f08`.

Upstream (dr-kbadawi/ttntfs, main 0.5.0):

| commit | full SHA | subject |
|---|---|---|
| `0e89ccc` | `0e89ccc9aeae51092b7317763a41f4002ed2d6ef` | core+app: Mount Read-Write Anyway for a disk marked dirty |
| `2f9e578` | `2f9e5785614572d2564dcf62ccb51878e1c0b8dc` | test: skip the override's cases when there is no fixture |
| `8dc8f08` | `8dc8f080b0ad78150a59c6f63112309244783ea7` | app: a label that fits for the dirty-disk action |

Patches fetched 29 Nov 2026: `~/workspace/ttntfs-work/tmp/rw-anyway/`.

## 1. What it does

A new mount flag, `NTFS_MOUNT_CLEAR_DIRTY` (`1u << 11`, bit 11 is free in
the fork's `enum ntfs_mount_flags`). When the volume's one reason to stay
read-only is `VOLUME_IS_DIRTY`, and the user explicitly instructs it for
that volume, the flag is cleared and the volume mounts read-write. The
next mount needs no instruction: the volume counts as clean on the Mac
and in Windows, which will not check it.

What the user is told, in the confirmation (upstream wording, ported
verbatim): the dirty mark asks for chkdsk — a session that did not
finish, or Windows flagging the disk. Writing before chkdsk can make
existing damage worse, and clearing the mark stops Windows checking the
volume. The safe way is `chkdsk /f` in Windows first.

## 2. Ordering — the three rules the design stands on

**Replay comes before clearing.** A dirty volume's `$LogFile` is replayed
at mount only on the user's per-volume instruction (never automatic,
never a default — `docs/PORTING.md` §6), and the replay runs before
`ntfs_mount()` even loads the volume (`core/vfs/super_glue.c`,
`ntfs_mount()` replays first, result only logged). The override never
bypasses that: a dirty volume with an unclean journal reports
`NTFS_RO_LOGFILE`, not `NTFS_RO_DIRTY`, and the instruction is refused.
Replaying first is what makes the volume consistent; clearing the dirty
flag without replaying would leave the volume "clean" with unreplayed
transactions in the log. The journal is still never silently reset.

**The dirty flag is checked last.** `ntfs_mount()`'s read-only ladder
becomes: requested → device → hibernated → unsupported
(`VOLUME_MUST_MOUNT_RO_MASK & ~VOLUME_IS_DIRTY`) → journal → load
errors → **dirty, last**. So `NTFS_RO_DIRTY` means the dirty flag is the
only reason — what reason 3 tells the user, and what the flag can lift.
Every other reason keeps its own name and refuses the override.

**Clear in memory only; write only once read-write.** The flag is cleared
in memory (`ntfs_clear_volume_flags()`) before the ladder runs, so the
ladder judges the volume without it. It is written to disk only after
`ntfs_glue_make_rw()` has switched the volume read-write, via
`ntfs_glue_write_cleared_dirty()` (both copies, `$MFT`'s and
`$MFTMirr`'s, through `__ntfs_write_inode()`). If the volume stays
read-only for any other reason, the flag is put back in memory and
nothing has been written — the device sees zero writes.

## 3. Crash safety — what each failure leaves on disk

| Failure | On-disk outcome |
|---|---|
| Any other reason keeps the volume read-only (journal, hibernation, chkdsk's flag, load errors, read-only device, read-only request) | Nothing written at all; the flag still set in both copies. Proven by `test_clear_dirty_refused` (6 cases, device write count 0). |
| The switch to read-write is refused (e.g. `$LogFile` writes fail, so the journal cannot be retired) | Nothing reaches the disk; the volume stays read-only and dirty. Proven by `test_clear_dirty_switch_refused` (device writes == refused writes). |
| The cleared flag's own write fails part way (`$MFT`'s copy written, the mirror's refused) | The failed write takes the volume read-only through `ntfs_error()`; the unmount then leaves it marked dirty in both copies, as after any error in a read-write session — never half-clear. Proven by `test_clear_dirty_write_fails`. The teardown that does this is the finding-33 `ntfs_glue_stop_writes()`, keyed on `h->mounted_rw`; the port sets `mounted_rw` at the discard and make-rw sites and keeps it with `h->mounted_rw \|\| !sb_rdonly(sb)` so a failure already during the mount still counts. |

The half-clear state — `$MFT` saying clean while `$MFTMirr` says dirty —
can never persist: that is the one outcome the design forbids, and the
test pins it.

## 4. The line it never crosses

`VOLUME_MUST_MOUNT_RO_MASK` is `0xc027` (`core/ntfs/layout.h`). The
override masks out only `VOLUME_IS_DIRTY` (`0x0001`), so `0xc026` still
blocks with `NTFS_RO_UNSUPPORTED`: chkdsk's own flag (`0x8000`,
`VOLUME_MODIFIED_BY_CHKDSK`) and work Windows left unfinished. Those are
flags only Windows may clear. The override also never lifts hibernation
(the discard gate still requires a clean volume), never lifts a
read-only device or a read-only request, and never overrides load
errors.

The fork's `ntfs_glue_logfile_clean()` is stricter than upstream's in
one case, in the safe direction: a volume with no usable restart page
reports the journal unclean when the volume is dirty
(`core/vfs/super_glue.c`, `ntfs_glue_logfile_clean()`), so the override
is refused there with reason `NTFS_RO_LOGFILE` rather than clearing the
mark on a volume whose journal state could not be established.

## 5. Consent — one-shot, per volume, never a default

The app side mirrors the hibernation-discard and journal-replay pattern
exactly:

- The request is a BSD name in `pendingDirtyClear` (app-group defaults),
  set only behind the destructive confirmation (§1), consumed by the
  extension at mount (`NTFSMountOptions.takeDirtyClearRequest`), and
  withdrawn when the attempt ends whether the extension took it or not.
  BSD names are reused, so a request left behind by a failed attempt
  could clear the mark of the next disk to get the same name — the
  withdrawal is what stops that (same hazard as the discard request,
  `docs/UPSTREAM-BUGS.md`).
- `clearDirty` is never a stored preference and is not reachable from an
  option list (`-o cleardirty` etc. are rejected); the Swift test
  `testDestructiveOptionsAreOffByDefaultAndNotReachableFromAnOptionList`
  pins this, as it does for the discard and replay flags.
- The menu offers it only for a volume that is read-only for the dirty
  mark alone (`Partition.dirtyBlocked`: read-only, `roReason == 3`
  — `NTFS_RO_DIRTY` — not hibernated, journal clean), and only when our
  driver serves it. The `roReason`/`logfileClean` fields the app reads
  already exist in `fskit/Shared/MountStatus.swift` and are already
  published by the extension (`fskit/NTFSExtension/NTFSVolume.swift`).

## 6. Fork verification — every upstream premise checked in the fork's code

Checked 29 Nov 2026 by reading the fork at main `aaf78148` (round 38).
No premise failed; the last row was a test-time confirmation at round 38
— confirmed in round 84 (3 Dec 2026), see the row.

| Upstream premise | Fork status |
|---|---|
| `ntfs_clear/set_volume_flags` clear in memory only | Holds. `ntfs_write_volume_flags()` (`core/ntfs/super.c`) sets `vol->vol_flags` in the in-memory record and marks it dirty; nothing reaches the disk until `__ntfs_write_inode()`. The in-memory clear therefore cannot write before the ladder runs. |
| Bit 11 free for `NTFS_MOUNT_CLEAR_DIRTY` | Holds. Fork's `enum ntfs_mount_flags` uses bits 0–10; `1u << 11` is free. Insert after `NTFS_MOUNT_HIDE_DOT_FILES` (`1u << 10`) to keep numeric order. |
| `VOLUME_MUST_MOUNT_RO_MASK & ~VOLUME_IS_DIRTY` = `0xc026` still blocks | Holds. Mask is `0xc027` (`core/ntfs/layout.h`); masking out `0x0001` leaves `0xc026` — chkdsk's flag and unfinished Windows work. |
| `ntfs_glue_make_rw()` refuses a dirty volume, accepts once cleared in memory | Holds. It refuses on `vol->vol_flags & (VOLUME_IS_DIRTY \| VOLUME_MODIFIED_BY_CHKDSK \| VOLUME_MUST_MOUNT_RO_MASK)` (`core/vfs/super_glue.c`); the clear block runs before the ladder and the make-rw call, so it sees the cleared flags. |
| `ntfs_mount()` ladder order matches upstream's pre-patch order | Holds. Fork order: requested → device → hibernated → dirty → unsupported → logfile → errors (`core/vfs/super_glue.c`, `ntfs_mount()`). The port reorders to upstream's post-patch order (dirty last). |
| Replay runs before the ladder | Holds. Replay (when instructed) runs before `get_tree()`; `h->logfile_clean` is computed after it. A replayed-clean journal + dirty flag → `NTFS_RO_DIRTY` (clearable); an unreplayed unclean journal → `NTFS_RO_LOGFILE` (refused). |
| `info.dirty` / `info.ro_reason` track the cleared state | Holds. `ntfs_volume_get_info()` reports `info->dirty = h->dirty`, and the clear block sets `h->dirty = false` on clear and restores it on refusal. |
| Switch-refused test premise: the journal write happens at make-rw time | Holds. The fork's make-rw attaches the `$LogFile` writer (`ntfs_log_writer_open_device`, `core/logfile/logfile_repair.c`), and the writer open "reopens a clean log (puts the NTFS client back in use, clears the clean flag, syncs the restart pages) before any record" — i.e. it writes the restart pages at open. Refused log writes fail the open, the retire fallback fails the same way, `ntfs_error()` refuses the switch. |
| Clear-write-fails test premise: a failed mirror write takes the volume read-only | Holds. `write_mft_record_nolock()` (`core/ntfs/mft.c`) calls `ntfs_error()` on any I/O error, including a failed `$MFTMirr` sync, and `ntfs_error()` → `ntfs_handle_error()` switches the volume read-only. The finding-33 teardown then re-marks it dirty in both copies. |
| Test helpers exist (`vol_rec`, `locate_vol_rec`, `vol_flags_on_disk`, `mark_dirty_on_disk`, `open_counting`, `write_restart_pages`, `RESTART_VOLUME_IS_CLEAN`, `copy_fixture`, `write_count`, `fail_lo/fail_hi/fail_times`, `discard_case`) | Hold, all in `core/tests/test_mount.c`. The port adds `set_vol_flags_on_disk` (generalising `mark_dirty_on_disk`), `open_counting_mode` (generalising `open_counting`), extracts `make_hibernated()` from `discard_case()` (fork's finding-34 helper, same shape as upstream's), and adds `have_fixture()` (from `2f9e578`), `dirty_fixture()`, `dirty_in_both()`/`clean_in_both()`, `mirror_mismatch_on_disk()`. |
| Swift anchors exist | Hold. `journalBlocked`, `mountQuietly`/`unmountQuietly`, `confirmDiscard`/`replayJournal` (`fskit/NTFS/`); `takeOneShotRequest` 2-arg, `cFlags` with `REPLAY_JOURNAL` (`fskit/NTFSExtension/Options.swift`); the discard/replay take blocks (`fskit/NTFSExtension/NTFSFileSystem.swift`); `reasonText` cases 3 and 6 (`fskit/Shared/MountStatus.swift`); the `MountOptionsTests` flag table and the destructive-defaults test. `MountStatus` already carries `roReason`/`logfileClean`. |
| Mirror-mismatch load check (refusal case "errors found at load") | Confirmed (round 84, 3 Dec 2026). `test_clear_dirty_refused` case "errors found at load" (`core/tests/test_mount.c:2691`): `mirror_mismatch_on_disk()` flips one byte in `$MFTMirr`'s copy of record 3 (`$VOLUME_INFORMATION` reserved byte, never an update-sequence slot); the mount with `NTFS_MOUNT_CLEAR_DIRTY` stays read-only for `NTFS_RO_ERRORS` with 0 device writes and the dirty flag still set in both copies. `test_mount` 513/0 under ctest, no `SKIP`. Negative control (load-time `check_mft_mirror()` call disabled at `load_system_files`, discard re-check untouched): exactly 2 failures, both in this case — the mount goes read-write (reason 0), 13 device writes, flag cleared in both copies; no other test fails. Fixture-level control: the same dirty fixture without the flip mounts read-write (`test_clear_dirty_mounts_read_write`, 4 writes). Load path: `load_system_files()` → `check_mft_mirror()` → `NVolSetErrors()` on mismatch (`core/ntfs/super.c:1519`); the ladder reports `NTFS_RO_ERRORS` before the dirty reason, which is last (`core/vfs/super_glue.c:834`). |

## 7. Port plan (round 39, first item)

Three commits, serial pushes, pre-push green each (9 stages incl. ASan),
one upstream commit per fork commit:

1. **`0e89ccc`** — core (`core/include/ntfscore.h`,
   `core/vfs/super_glue.c`, `core/vfs/glue.h` comment),
   `core/tests/test_mount.c` (4 new tests + helper refactors),
   app (`fskit/NTFS/DiskInventory.swift`, `fskit/NTFS/MenuView.swift`,
   `fskit/NTFS/SharedSettings.swift`,
   `fskit/NTFSExtension/NTFSFileSystem.swift`,
   `fskit/NTFSExtension/Options.swift`,
   `fskit/NTFSTests/MountOptionsTests.swift`,
   `fskit/NTFSTests/MountStatusTests.swift`,
   `fskit/Shared/MountStatus.swift`), docs (`docs/PORTING.md`,
   `docs/TESTING.md`). Update `docs/GAPS.md` in the same commit and the
   triage row to landed.
2. **`2f9e578`** — test only: `have_fixture()` skip guard on the three
   clear-dirty tests that prepare fixtures (CI runs ctest before it
   builds the fixtures).
3. **`8dc8f08`** — label only: "Mount Read-Write Anyway" →
   "Mount R/W Anyway" in docs + Swift (button label that fits),
   including the `docs/UPSTREAM-BUGS.md` sentence the label appears in.

Counts to measure at port time (do not carry upstream's numbers over
blind): `TESTING.md` `mount` is (266) in the fork, upstream's went
(239) → (313); `NTFSTests` is (51) in the fork, upstream's went
(51) → (60). Measure the fork's post-port counts from the runs and
write those in.

## 8. Triage record

`docs/UPSTREAM-TRIAGE-0.5.0.md` row `0e89ccc`: needs-work → queued for
round 39, design recorded here, decision by the user 29 Nov 2026.
Companions `2f9e578` / `8dc8f08` stay "with `0e89ccc`". Needs-work tally
in that doc drops 6 → 5 (macOS 27 items only, deferred to §4.3).
