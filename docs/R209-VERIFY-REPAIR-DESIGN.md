# R209 — §2.4 verify / repair design record

Re-examination round (round 209, 15 Dec 2026). No code changed here; this doc
records what was surveyed, what the safe subset is, which routes to a fuller
verify exist and what blocks each, and the narrowed next items. The §2.4
section text governs: read-only verify first; repair only where the driver
can prove the fix; anything beyond the safe subset needs a design decision
first, not a half-built fsck.

## 1. What the app verifies today

- `startCheck` (`fskit/NTFSExtension/NTFSFileSystem.swift`, the FSKit check
  operation the system runs before mounting — what Disk Utility First Aid
  invokes for the volume):
  - `ntfs_probe`: boot-sector validation plus a full read-only mount to
    report label, versions, free space, hibernated / dirty / logfile-clean.
  - Read-only journal analysis (`ntfs_logfile_analyse`): dry-run replay
    reporting records analyzed / redone / undone and `needs_chkdsk`.
  - No MFT walk, no index check, no bitmap check. `-y` cannot repair.
- Journal replay at mount (opt-in `NTFS_MOUNT_REPLAY_JOURNAL`; app
  "Replay Journal…" / "Close Journal…" with honest destructive
  confirmations). This is the safe subset, and it is done.
- Mount-time safety: eager dirty set, `$MFTMirr` heal on every successful
  replay, read-only teardown writes nothing.
- No Verify/Repair button in the app. The mount-failure dialog directs the
  user to repair in Windows.

## 2. The only real checker available

ntfsprogs-plus ntfsck 1.0.0 (pinned in `tools/build-ntfsprogs-plus.sh`):
walks the MFT, the index B-trees and the cluster bitmap. GPLv2. Test-only
in this tree, always read-only (`-n`). It does not catch everything
(`docs/TESTING.md:215`, measured).

## 3. Routes to a fuller verify

### 3a. Port a checker into the core (in-extension)

That is writing an fsck. Forbidden by the section text as a half-built
effort; a full one is months of work. Not a round; not started.

### 3b. Extend `startCheck` with core-side read-only checks (in-extension)

Plausible and small: the check already runs in the extension against the
live block device, read-only, pre-mount. Candidates: `$MFTMirr` record
compare against `$MFT` records 0–3, `$Bitmap` consistency (allocated vs
free against the live allocator's view is not available pre-mount; the
check would be on-disk only), `$MFT` record sanity (USA fixup, sequence).
Needs a design round first: each check needs its failure semantics pinned
(warn vs refuse the mount) and a test that proves it fires on a corrupt
image and stays silent on a clean one. This is the recommended next
engineering step after the stale-message fix.

### 3c. Bundle ntfsck-plus and run it from the app

Blocked on three independent grounds; all three must clear before this
route is viable:

1. The check runs in the extension, which is sandboxed
   (`NTFSExtension.entitlements`: FSKit module + app-sandbox + app-group
   only) and cannot exec a helper binary.
2. The app is unsandboxed but does not hold the device. ntfsck expects
   exclusive access, so the volume would have to be unmounted and the app
   would need raw-device access — i.e. a privileged helper (SMJobBless)
   the project does not have. Signing blocks it anyway (§4.5).
3. Bundling a GPLv2 binary is a licence/distribution decision, not a
   technical one. Chris's call.

## 4. Repair

Stays out. The driver has no repair primitives; ntfsck write mode is
unproven against driver invariants; ntfsck `-n` does not catch everything.
chkdsk in Windows remains the repair path. This is the section's original
wontfix stance, now held with evidence rather than asserted. A repair
feature needs a proven fix for a specific corruption class first — the
journal replay is the only such fix that exists, and it is already in.

## 5. Stale text found

- `startCheck`: "Replay is not enabled: the log layout it relies on has not
  yet been checked against a journal Windows wrote." First clause false
  since round 53 (replay is enabled, opt-in). Second clause still true
  (§1.5: no real v2.0 log image). Fix the first clause; keep the second
  until §1.5 lands.
- Still accurate, untouched: `DiskInventory.swift:522` (layout never checked
  against a journal Windows wrote) and the `confirmReplay` destructive
  message.

## 6. Narrowed next items

1. Fix the stale `startCheck` message (Swift string, separate round,
   macOS CI): say replay is available opt-in; keep the Windows-journal
   clause until §1.5 lands.
2. Design round for §3b: pin the core-side read-only checks for
   `startCheck` (candidates, failure semantics, corruption fixtures).
3. Decisions for Chris, not rounds: (a) GPLv2 bundling of ntfsck-plus;
   (b) whether an SMJobBless privileged helper for app-side raw-device
   checks is ever wanted.
4. §1.5 real v2.0 log image: once it lands, revisit the "never checked
   against a journal Windows wrote" clauses (§5, second half).
