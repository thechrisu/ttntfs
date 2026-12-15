# R210 — macOS floor design: where the 26.0 deployment target can go

## 1. Question

GAPS.md §4.3: extend support to earlier macOS versions as far as FSKit
allows, and record exactly where the floor is and why. The deployment
target is 26.0 today, one FSKit API generation. Is that the floor, or
is it a choice?

## 2. Answer

**API floor: macOS 15.4.** Every FSKit symbol the driver calls shipped
in the 15.4 SDK (Xcode 16.3, `FSKIT_API_AVAILABILITY_V1` =
`API_AVAILABLE(macos(15.4))`), and every app-side API is macOS 14.0 or
older. No post-15.4 FSKit symbol is used. Full per-symbol table in
`tmp/r210-evidence.md` §1–§3.

**Effective floor: unproven.** Two independent third-party reports
(ntfs4mac, also an FSKit NTFS driver targeting 15.4) say macOS 15.x
is broken in practice: Disk Arbitration fails to probe FSKit modules
on 15.4/15.5 (FB17772372; automount from 15.6), and on 15.7.9 the
mount tool and fskitd disagree on the XPC mount message so
third-party FSKit volumes cannot mount at all. Both are unverified by
us. Until a real 15.x mount test runs, the honest floor to *claim* is
still 26.0 — the API allows 15.4, the runtime on 15.x is an open
question, and the enablement path (§4.4, matrix covers 26.3+ only) is
unverified below 26 as well.

## 3. What the audit found, per API generation

| Generation | Added | Used by this driver? |
|---|---|---|
| 15.4 (V1) | The whole FSKit surface the driver uses: FSUnaryFileSystem, FSVolume + Operations/XattrOperations, FSBlockDeviceResource, FSClient, FSProbeResult, FSContainerIdentifier, FSTask/FSTaskOptions, FSStatFSResult, FSDirectory* , FSMutableFileDataBuffer, FSItem, FSError, UnaryFileSystemExtension | Yes — all of it |
| 26.0 (V2) | FSPathURLResource, FSGenericURLResource, FSTask.cancellationHandler, FSVolume.enableOpenUnlinkEmulation | No |
| 26.4 (V2_4) | FSMountOptions, FSVolume.requestedMountOptions | No (our `NTFSMountOptions` is a different, own type) |
| 27.0 (V3) | FSClient.mountSingleVolume, openFileSystemExtensionsSettings, FSItem.tryReclaim, FSContext, Handler protocols (replacing Operations), DataCacheHandler, FSDataCacheError, SeekRegion, FSExtentType.readOnly, createMutableRawSpan | No |
| 27.3 (V3_3) | supportedRenameFlags et al. | No |

Deprecations (not floor issues): `FSVolume.Operations` and
`XattrOperations` are deprecated in the 27 SDK (introduced 15.4,
deprecated 27.0). They still compile and run. Migrating to the
Handler protocols is a separate round; building with the Xcode 27 SDK
will warn, not fail. The migration also changes reply shapes
(`FSVolumeHandlerResult`, `FSContext` with uid/gid) and is not a
mechanical rename — do not fold it into the target-lowering round.

## 4. Lowering the target — the follow-up round (not this one)

1. Change `MACOSX_DEPLOYMENT_TARGET` 26.0 → 15.4 in `fskit/project.yml`
   (source) and regenerate `fskit/NTFS.xcodeproj/project.pbxproj` with
   xcodegen on a Mac (the pbxproj is generated; do not hand-edit it).
   Note `ci.yml`'s comment that an older runner image cannot build the
   Swift tests — the macos-26 runner can build a 15.4 target (Xcode 26
   builds for deployment targets 12–27), so CI still runs; update the
   comment if it becomes wrong.
2. CI must go green on the new target (build + Swift tests + ASan).
   That proves the code compiles for 15.4. It proves nothing about
   running on 15.x.
3. A real 15.x mount test is the gate for claiming 15.4 support:
   install on a 15.6+ Mac (15.4/15.5 automount is reported broken),
   enable the module, mount a test volume read-write, run the fixture
   suite's mount-path checks. If the ntfs4mac 15.x reports reproduce,
   the floor stays at 26.0 for read-write and the record says so.
4. Re-verify enablement on 15.x (§4.4): the app's self-enable path
   was built against 26 behaviour; the System Settings switch path on
   15.x is untested.
5. If the 15.x test passes, update the floor in GAPS.md §4.3, the
   README, PORTING.md §6, and `docs/ENABLEMENT.md` (extend the matrix).

Guard: `fskit/scripts/tests/test-fskit-floor.sh` (ctest
`fskit_floor_script`, landed round 210) fails the build if a
post-15.4 FSKit symbol appears in fskit/ sources or the deployment
target drops below 15.4. A lowering round must keep it green.

## 5. Deliberately not done here

- The target is not lowered: no 15.x machine exists to test on
  (Chris's Mac is 27.2.1; CI runners are macos-26 only).
- No Handler-protocol migration (separate round; needs the 27 SDK and
  changes reply shapes).
- No enablement work below 26 (§4.4; needs the same 15.x test).
- The `FSSupportsServerURLs: false` manifest key (URL-based file
  systems, 26.0-era) is harmless on older OS — unknown keys are
  ignored — and is left alone.
