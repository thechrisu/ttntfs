// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 TechTag GmbH
//
// Design: show the mount-failure reason in the dialog (compatibility item 11)
//
// The case behind it: on 1 Dec 2026 the user tried the upstream release on a
// real 4 TB disk (disk4s1) and got "Could not be mounted: error 0x0000C001.
// It may not contain NTFS, or may need repair in Windows." Paragon mounts the
// same volume fine. The code is the DiskArbitration dissenter status
// (DiskInventory.describe(): `error 0x%08X`, DADissenterGetStatus) — 0xC001 =
// 49153, a generic DiskManagement dissenter error. The text is the app's
// generic message (DiskInventory.swift:278). Neither diagnoses anything.
// Meanwhile the extension already logs the core's real mount-failure reason
// to the unified log (subsystem `ch.techtag.ntfs`, error level).

## 1. What was established (research, 1 Dec 2026)

### 1.1 The dissenter cannot carry the reason (synchronous route unavailable)

- The app sees only what `describe()` returns: `DADissenterGetStatusString`
  (a system string for known DAReturn codes; NULL for 0xC001, hence the hex
  fallback) or the status int formatted as `error 0x%08X`.
- The extension never creates the dissenter — diskarbitrationd does, when the
  FSKit mount fails — and there is no API for the extension to attach text
  to it. Nothing in this repo, and nothing in the FSKit/DiskArbitration SDK
  surface it uses, can put the reason into the dissenter.
- The exact provenance of 0xC001 is unverified from Linux (no macOS here to
  test against); it does not matter for the design, because no code path
  available to us can change what the dissenter carries. If Apple ever
  documents a way to attach a string, this can move — there is none today.

### 1.2 The reason is known at failure time, in the extension

The core logs a specific `ntfs_error` line on (nearly) every mount-failure
path, and the extension's logger callback (`installCoreLogger`,
Errors.swift) already receives every error-level line. Verified strings on
the mount path (core/ntfs/super.c, core/vfs/super_glue.c):

| Refusal | Core message |
|---|---|
| Boot sector unreadable | "Unable to read primary boot sector." |
| Boot sector not NTFS | "Primary boot sector is invalid." |
| Boot sector parse fails | (parse checks, super.c:662-823, each with its own line) |
| 64-bit clusters | "Cannot handle 64-bit clusters." |
| $MFT/$MFTMirr beyond volume | "MFT LCN (...) is beyond end of volume. Weird." / "$MFTMirr LCN ..." |
| $MFT unreadable | "Failed to read $MFT." |
| $MFTMirr unreadable | "Failed to read $MFTMirr." |
| $MFTMirr mismatch | "$MFTMirr location mismatch. Run chkdsk." |
| $Bitmap / $MFT/$BITMAP load fails | "Failed to load $Bitmap." / "Failed to load $MFT/$BITMAP attribute." |
| RW remount refused | "cannot mount read-write because ..." (platform_log ERR, super_glue.c) |
| Hibernation discard refused | "$MFTMirr does not match $MFT; not discarding ..." / "could not discard the hibernation image ..." |

The return code also carries meaning, and it is load-bearing: `ntfs_fill_super`
returns `-EIO` when the device refused a read (`bdev->io_err` set) and
`-EINVAL` otherwise (super.c:2727-2731 — "-EINVAL is load-bearing: Disk
Arbitration reads it as 'not an NTFS volume, offer the disk to another
driver'"). `ntfs_probe_light` returns `-ENXIO` for not-NTFS geometry and
`-EIO` for an unreadable boot sector. The read-only fallback is always
requested (Options.swift:162 sets `NTFS_MOUNT_RDONLY_FALLBACK`), so a
mount failing outright with `-EROFS` is unreachable in practice.

Not every failure path logs an error line: `ntfs_fill_super`'s tail returns
`-EIO`/`-EINVAL` with only a debug line. The errno fallback (below) covers
those.

### 1.3 The extension-to-app channel already exists

`MountStatus` (fskit/Shared/MountStatus.swift) is a JSON file in the app
group (`<group>/Library/Application Support/mount-status.json`), written by
the extension on activate/deactivate/unload and read by the app on refresh
and after actions. It already handles the hard parts: one extension process
per volume (advisory lock on a sidecar file serialises the processes),
atomic writes, and decode-tolerant reads (a bad entry must not nuke every
volume's status — the 2026-09-14 lesson documented in that file).

## 2. Mechanism

A second file in the same directory, `mount-failures.json`, carrying one
record per volume that failed to mount. Same patterns as MountStatus:
advisory lock, atomic write, `decodeIfPresent` defaults, missing or
unreadable file means no failures. A separate file (not an extra key in
mount-status.json) so a decode failure in one can never take out the other.

### 2.1 Record (new shared type `MountFailure`, in fskit/Shared/)

```swift
struct MountFailure: Codable, Equatable {
    var bsdName: String
    var reason: String        // one complete sentence, e.g. "Failed to read $MFT."
    var errno: Int            // the core's negative errno, for diagnostics; not shown
    var failedAt: Date
}
```

`reason` is a complete sentence, stored with its trailing period. The app
shows it verbatim — it does not parse or reword core text.

### 2.2 Capturing the reason (extension only)

Extend `installCoreLogger`'s callback to stash the last error-level core
message in a lock-protected module global. The callback is a C function
pointer (captures nothing), so the state has to be global — the same reason
the existing `log` is a file-global. Wrap each core call that can fail a
mount with a begin/take pair:

- `NTFSVolume.activate`: reset before `ntfs_mount`, read after failure;
  reset again before `ntfs_volume_root`, read after failure — a
  successful mount can log non-fatal errors, so the root window must be
  fresh, not inherited from the mount.
- `NTFSFileSystem.loadResource`: reset before `ntfs_probe_light`, read
  after failure.
- `NTFSFileSystem.probeResource`: same, on the error reply — but NOT on
  `.notRecognized`: declining a volume is not a failure, and publishing on
  every probe of a non-NTFS partition would fill the file with noise.
- `NTFSFileSystem.startCheck`: same, on the `didComplete(error:)` path —
  the system runs a check before mounting, so a check refusal is a mount
  refusal from the user's perspective.

The window is the call itself; `activate` is serialised per volume by
`stateLock`, and FSKit runs one extension process per volume, so the
captured line belongs to that attempt. (A probe instance and a serving
instance are different processes with separate globals.)

### 2.3 Reason priority (extension, at the publish point)

1. The last core error-level message captured during the failed call —
   the exact `ntfs_error` line. This is the real reason.
2. Else, a sentence mapped from the returned errno (honest, generic):
   `EIO` → "The disk could not be read."; `EINVAL` → "The volume is not
   a supported NTFS filesystem."; `ENXIO` → "The volume does not contain
   an NTFS filesystem."; `ENOMEM` → "There was not enough memory to mount
   the volume."; `ENOTSUP` → "The volume uses a feature this driver does
   not support."; anything else → "Mount failed (error N)." — the code,
   not a guessed cause.
3. Else (no capture, no rc — e.g. the app-side "no such device"): publish
   nothing. The app falls back to the current text.

Never invent a reason. A record is published only when (1) or (2)
produced a sentence.

### 2.4 Publishing, and clearing on success

- On failure at any of the §2.2 points: `MountFailure.publish(...)` for
  that BSD name.
- On successful activate: `MountStatus.publish` also removes any failure
  record for that BSD name, so a later mount does not consult a stale one.
  (Belt and braces — the freshness rule in §2.5 already bounds it.)

### 2.5 Reading it (app only)

After `mountQuietly` returns a problem, `mount()` (and the other call
sites below) reads `MountFailure.readAll()`, looks up the partition's BSD
name, and uses the record only if it is fresh: `failedAt` within the last
120 seconds, tolerating up to 60 seconds of clock skew the other way.
The record is written during the attempt the app just made, so it is
seconds old; anything older is from another disk that wore the same BSD
name or a background probe, and must not be shown. The extension cannot
supply the attachmentID (it would need IOKit in the extension process);
timestamp + BSD name + "read immediately after our own attempt" is the
practical key, and the fallback covers any doubt.

### 2.6 The note (app, one pure static helper)

All five "Could not be mounted" call sites route through a new pure static
helper, `DiskInventory.mountNote(problem:failureReason:)` (same pattern as
the `noteHasExpired` helpers — pure and static so NTFSTests can cover it
without IOKit):

- Reason known: `"Could not be mounted: \(reason)"`. The dissenter code
  is dropped from the dialog — it is the thing users cannot act on — and
  the generic "It may not contain NTFS, or may need repair in Windows."
  suffix is dropped too: when the reason is known, the guess is noise.
  The code and the rc stay in the unified log (`posixError` already logs
  them), so nothing is lost for bug reports.
- Reason unknown: the current text, byte-identical:
  `"Could not be mounted: \(problem). It may not contain NTFS, or may need repair in Windows."`

Call sites: `mount()`, `discardHibernation`, `mountReadWriteAnyway`,
`handOver`, `replayJournal` — each currently formats its own
`"Could not be mounted: \(problem)"`. The presence of a fresh failure
record also implicitly attributes the failure to our driver: a failure by
another driver produces no record, so the fallback (with the code) shows.

## 3. What the dialog shows

| Refusal | Dialog (reason known) |
|---|---|
| Boot sector unreadable | Could not be mounted: Unable to read primary boot sector. |
| Boot sector not NTFS | Could not be mounted: Primary boot sector is invalid. |
| Parse / unsupported | Could not be mounted: Unsupported NTFS filesystem. (or the specific parse line) |
| $MFT unreadable | Could not be mounted: Failed to read $MFT. |
| $MFTMirr mismatch | Could not be mounted: $MFTMirr location mismatch. Run chkdsk. |
| 4K-sector block-size failure | Could not be mounted: Unable to set device block size to sector size (4096). |
| Device read errors, no core line | Could not be mounted: The disk could not be read. |
| No record at all | Could not be mounted: error 0x0000C001. It may not contain NTFS, or may need repair in Windows. (unchanged) |

## 4. What must NOT change

- The mount decision itself. This is diagnostics only: a volume that
  failed before must still fail, with a better message. No change to the
  probe/load/activate logic, the read-only fallback, the dissenter path,
  or any core mount code. The only core-adjacent change is none: the
  capture lives entirely in the extension's logger callback.
- The `MountStatus` schema and file. The failure record is a separate
  file and type.
- Safety: the failure record is a diagnostic write to the app-group
  container, never to the volume. A failure to write it is silent (the
  dialog falls back).

## 5. Tests (NTFSTests, macOS CI)

- `MountFailure` round-trip: encode/decode, missing keys (old-file
  compat via `decodeIfPresent`), malformed file → `[:]`, missing file
  → `[:]`.
- Freshness: 10 s old → used; 1 h old → ignored; 10 min old → ignored;
  30 s in the future (skew) → used; 10 min in the future → ignored.
- Note composition: reason known → `"Could not be mounted: <reason>"`
  with exactly one trailing period; reason unknown → the current text
  byte-identical; a failure for `disk4s1` does not apply to `disk4s2`.
- The Swift build + NTFSTests run on macOS CI; the C core is untouched,
  so the Linux pre-push stages only prove no regression.

## 6. Follow-ups (not this round)

- The exact provenance of dissenter status 0xC001 (what diskarbitrationd
  puts there for an FSKit mount failure) is still unverified; it does not
  affect this design, but it would settle whether the errno ever reaches
  the app today.
- The disk4s1 diagnosis itself (which refusal that volume hits) still
  needs the user's `core:` log lines; this round only makes the next such
  failure self-diagnosing.
- If a mount ever fails with no record and no useful dissenter code, the
  remaining route is the app correlating recent unified-log lines for
  that BSD name — deliberately not built here: the status file carries
  the same information with no log parsing and no sandbox questions.
