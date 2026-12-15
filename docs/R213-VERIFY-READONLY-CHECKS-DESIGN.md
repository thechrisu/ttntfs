# R213 — §2.4 core-side read-only checks for `startCheck`: design

Design round (round 213, 15 Dec 2026). No code changed here; this doc
pins the check set, where each check lives, the read-only guarantee,
the failure semantics and the implementation sequencing for the
§2.4 item (2) from round 209 ("extend `startCheck` with core-side
read-only checks"). The implementation rounds that follow build
exactly what is specified here, one check per round.

## 0. Decisions, in one place

| # | Decision | Why (one line) |
|---|----------|----------------|
| D1 | All three checks run at the **image level**, through the `ntfs_image` reader, in a new `ntfs_volume_verify()` next to `ntfs_logfile_analyse()` | The reader's `io` struct carries `pread` only (`pwrite` NULL): the read-only guarantee is structural, not a policy flag |
| D2 | The check set is **A** `$MFTMirr` compare, **B** `$Bitmap` consistency (B1 coverage, B2 `$MFT:$BITMAP` vs `IN_USE`, B3 system-cluster ownership), **C** `$MFT` record sanity | Round 209's candidate list, confirmed against the tree — each check reuses an existing primitive (§1) |
| D3 | Failure semantics are **warn-only**: no finding from A/B/C changes `startCheck`'s exit status | The mount path is the authority on mountability; these checks cannot distinguish every benign lag from corruption on a dirty volume (§5) |
| D4 | On a **dirty volume**, B findings are downgraded to "unverified — the journal may explain this" | `$Bitmap` lag (round 158) means the on-disk bitmap can legitimately lag the log |
| D5 | Bitmap comparisons tolerate **over-claim** and flag only **under-claim** as corruption | The over-claim leak is the steady state (round 192): aborted ops leave bits set for unowned allocations |
| D6 | Check C validates **only `IN_USE` records**; free records are skipped entirely | A freed record's bytes are arbitrary (round-192 G0 image, record 44 has no `FILE` magic) |
| D7 | The mirror compare uses **raw bytes, full record size**, validated on deprotected copies first | `heal_mirror`'s exact method; protecting a copy bumps the USN, so a re-protected record never matches (§1.4) |
| D8 | Sequence numbers are **not** validated standalone | There is no reference to compare against; the live path checks a sequence only when a mref carries one (`core/ntfs/mft.c:309`) |
| D9 | Implementation order: **A, then C, then B**, then the Swift wiring | A reuses `heal_mirror`'s validation triple verbatim; C builds the walk B2 needs; B has the subtlest semantics and goes last |

## 1. What exists today (grounded survey)

Every claim below was read in the tree at head `434a97ba06e8` (round 212).
Line numbers are from that head.

### 1.1 `startCheck` today

`fskit/NTFSExtension/NTFSFileSystem.swift`, `startCheck` (the FSKit
check operation the system runs before mounting — what Disk Utility
First Aid invokes):

- `ntfs_probe(volume.device, &info)` — a full **read-only mount and
  unmount** (`NTFS_MOUNT_RDONLY | NTFS_MOUNT_RDONLY_FALLBACK`,
  `core/vfs/super_glue.c:561`). Reports label, versions, free space,
  hibernated / dirty / logfile-clean. A probe failure is a mount
  refusal from the user's perspective.
- Read-only journal analysis (`ntfs_logfile_analyse`, §1.2) unless
  `-q` (quick check skips it).
- Exit status today: clean → success; dirty/hibernated → success with
  a message (the mount will be read-only); not NTFS → error.
- No MFT walk, no index check, no bitmap check; `-y` cannot repair
  anything. No Verify/Repair button in the app; the mount-failure
  dialog directs the user to repair in Windows.

### 1.2 The read-only vehicle: the `ntfs_image` reader

`core/logfile/ntfs_image.{h,c}` is a minimal read-only NTFS reader
for the `$LogFile` tools, and it is the vehicle D1 chooses:

- `struct ntfs_image_io` (`ntfs_image.h`): `pread` mandatory,
  `pwrite` **NULL for read-only**, `sync` optional. The analyse path
  builds it as `{ .ctx = dev, .pread = bdev_pread }` — there is
  literally no write callback to call (`core/logfile/logfile_analyse.c`).
- `ntfs_image_open_io(img, io, size, writable=false)` parses the boot
  sector, the `$MFT` run list (record 0, following its
  `$ATTRIBUTE_LIST` for extent segments, G74) and the `$LogFile` run
  list (record 2). It already records `mftmirr_lcn` from the boot
  sector (`ntfs_image.c:577`, offset `0x38`).
- `read_mft_record(img, no, rec)` (`ntfs_image.c:164`, **static**
  today): reads any `$MFT` record through the `$MFT` runs, applies the
  USA fixup on the copy (`ntfs_log_fixup_post_read`), returns
  `-EINVAL` on bad magic or a torn record. This is the record reader
  checks A and C need; the implementation round exposes it (or adds a
  `ntfs_image_read_mft_record` wrapper) — a small, deliberate API
  addition, not a new reader.
- `find_data_runs(img, rec, ...)` (`ntfs_image.c:485`, static today):
  decodes the unnamed **non-resident** `$DATA` runs of a record.
  Returns `-EINVAL` if that `$DATA` is resident, `-ENOENT` if absent.
  Used today for `$MFT` (record 0) and `$LogFile` (record 2); the
  implementation round calls it the same way for `$MFTMirr` (record 1)
  and `$Bitmap` (record 6).
- `ntfs_logfile_analyse(dev, out)` (`core/include/ntfscore.h:366`,
  `core/logfile/logfile_analyse.c`): the pattern the new entry point
  mirrors — device in, result struct out, "returns 0 when the analysis
  ran, filling `out` (including the case 'this journal cannot be
  analysed')". Its result struct, `struct ntfs_logfile_analysis`
  (`ntfscore.h:354`), is the template for the new result struct (§3):
  booleans, counters, a `state[32]` string and a `message[256]` sentence.

### 1.3 The mirror comparison that already exists

The mount path **already compares** `$MFTMirr` against `$MFT` — the
new check A adds diagnosis, not the comparison itself:

- `check_mft_mirror(vol)` (`core/ntfs/super.c:1082`): compares records
  `0..mftmirr_size-1` (normally 4; the size rule is "4 if the cluster
  size holds four records, else records-per-cluster",
  `core/ntfs/super.c:903-915`) through the page-cache folios of the
  `$MFT` and `$MFTMirr` inodes. It skips the BAAD check for
  not-in-use records and compares only `bytes_in_use` bytes (falling
  back to the mirror's `bytes_in_use`, then the full record size).
- Called at load (`load_system_files`, `core/ntfs/super.c:1545`):
  on failure it sets `NVolSetErrors` and, on a read-write mount with
  `ON_ERRORS_REMOUNT_RO`, demotes the mount to read-only. It is
  re-run by the hibernation-discard gate before the errors flag is
  cleared (`core/vfs/super_glue.c:786`), because clearing the flag for
  hibernation alone would hide a mirror mismatch.
- What it does **not** do, and why check A is still needed: it returns
  a boolean only — no per-record detail, no distinction between "the
  mirror is stale" and "`$MFT` is corrupt" — and it does not validate
  the USA fixup or the attribute structure of either side. It also
  runs on the mounted volume, so it cannot report from `startCheck`
  before the probe's mount.
- `ntfs_probe` already runs this comparison inside `startCheck`'s
  mount, so a mirror mismatch today surfaces only as the volume
  mounting read-only with the errors flag set — silently, with no
  message naming the mirror.

### 1.4 The validation triple (`heal_mirror` / `check_file_record`)

`heal_mirror` (`core/logfile/logfile_replay.c:2720`) runs on every
successful real (non-dry) replay, including a clean log, and contains
the exact method check A reuses:

- Validate each `$MFT` record 0–3 **on a deprotected copy**: `FILE`
  magic, `lfs_fixup_post_read` (USA fixup), `check_file_record`.
- Compare and copy **raw** on-disk bytes: "protecting a copy would
  bump the USN (`lfs_fixup_pre_write` increments it on every call),
  so a freshly protected record never matches the bytes on disk".
- A record that fails validation is left alone — "the mirror stays
  the better copy and chkdsk owns it". A mirror write failure is
  counted, not fatal.
- `check_file_record` (`core/logfile/logfile_replay.c:385`, static
  today) validates: `FILE` magic; USA offset/count consistency;
  attributes-offset bounds and alignment; `IN_USE` set; `bytes
  allocated == record size`; `bytes in use` within
  `[attrs_offset, record size]`; and walks every attribute checking
  type/length/alignment, name bounds, resident value bounds, and for
  non-resident attributes the mapping-pairs offset and the
  lowest/highest VCN range. It does **not** check the sequence number.
- The mirror writer, `ntfs_sync_mft_mirror`
  (`core/ntfs/mft.c:485`), copies the **full** `mft_record_size`
  bytes (`memcpy(kmirr, m, vol->mft_record_size)`), so a full-record
  raw compare is the correct comparison — the existing mount-time
  comparison's `bytes_in_use` truncation is a gap check A closes.

### 1.5 Bitmap machinery — and what does not exist

- The `$MFT:$BITMAP` inode (`vol->mftbmp_ino`) is loaded at mount
  (`core/ntfs/super.c:1561`); the `$Bitmap` inode (`vol->lcnbmp_ino`,
  `core/ntfs/volume.h:249`) is the volume cluster bitmap, record 6
  (`$Bitmap:$DATA (record 6)`, `core/vfs/super_glue.c:421` comment).
- The bitmap helpers (`core/ntfs/bitmap.h`) are **write-side only**
  (set/clear bit/run); reads go through the allocator's page-cache
  scan (`find_next_zero_bit`, `core/ntfs/bitmap.c:68`) on the mounted
  volume. **No image-level bitmap reader exists** — check B reads the
  bitmap bytes directly through the image reader's `pread` (record 6
  `$DATA` runs via `find_data_runs`), which is new code but the same
  pattern as the `$LogFile` runs.
- Two steady-state facts constrain every bitmap comparison (§2, B):
  - **Over-claim leak (round 192):** aborted allocating ops leave
    one `$MFT` record bit and one cluster bit set for allocations that
    are unowned. Bounded, non-destructive, the steady state — bits
    only over-claim. Any bitmap check must therefore tolerate
    over-claim and flag only under-claim.
  - **`$Bitmap` lag (round 158):** the on-disk `$Bitmap` can lag the
    live/journal state; the ntfsck helper excuses exactly the
    `Cluster bitmap` repair class. On a dirty volume the on-disk
    bitmap may legitimately lag the log — hence D4.

### 1.6 What ntfsck catches (the oracle's boundaries)

`docs/TESTING.md` §5, measured, not assumed: `ntfsck -n` **does**
catch a dangling index entry and a `$Bitmap` that calls allocated
clusters free (both exit 4). It does **not** catch a zeroed MFT record
with no index entry pointing at it — "keep the in-test assertions as
well as the structural check". Consequences for this design:

- The new checks are a **subset** of ntfsck, in the app where ntfsck
  cannot run (round 209 §3c: sandboxed extension cannot exec a helper;
  app lacks the device; GPLv2 bundling is Chris's decision). They are
  not a replacement for ntfsck.
- Check C catches exactly the class ntfsck misses (a zeroed `IN_USE`
  record nothing points at) — that is its justification. Check B
  overlaps ntfsck's coverage; its value is availability in the app,
  not novelty — the design says so honestly.
- In tests, ntfsck `-n` is an independent oracle **where it applies**;
  for the zeroed-record class the test must assert via the new check
  itself, not via ntfsck.

## 2. The check set

All three checks run on the image reader (`ntfs_image_open_io`,
`writable=false`, `pwrite` NULL), on the same `struct ntfs_bdev`
`startCheck` already hands to `ntfs_probe` and
`ntfs_logfile_analyse`. Each check reports one of three outcomes:
**pass**, **finding** (with a per-check taxonomy below), or
**cannot-check** (with the reason — a check that cannot run must say
so, never silently pass).

### A. `$MFTMirr` compare

- **Input:** `$MFT` records `0..mftmirr_size-1` via `read_mft_record`
  (record 0's `$DATA` runs); `$MFTMirr` records via record 1's
  unnamed `$DATA` runs (`find_data_runs`, same pattern as `$LogFile`).
  `mftmirr_size` follows the mount rule (`super.c:903-915`): 4, or
  records-per-cluster when the cluster is larger than four records.
- **Method:** for each record `i`: validate the `$MFT` copy **and**
  the mirror copy on deprotected copies (`FILE` magic +
  `lfs_fixup_post_read` + `check_file_record`, the `heal_mirror`
  triple, §1.4). Then compare the **raw** on-disk bytes over the full
  record size.
- **Outcome taxonomy:**
  - **A1 — both valid, differ:** stale mirror. Expected routinely:
    a crash between a record 0–3 writeback and its mirror bio leaves
    the mirror stale by that write (the unmount dirty-flag clear and
    round 64's eager dirty-flag write are the routine cases —
    `heal_mirror` comment). Message: stale, replay will heal it on
    the next opt-in replay; mount proceeds.
  - **A2 — `$MFT` invalid, mirror valid:** `$MFT` record `i` is
    corrupt and the mirror holds the better copy. Message names the
    record and says chkdsk owns the repair; the mirror is **not**
    copied back (only replay heals a mirror, never the reverse —
    `heal_mirror` leaves invalid records alone).
  - **A3 — both invalid:** both copies corrupt. Message names the
    record; chkdsk owns it.
  - **A4 — mirror unreadable:** record 1 unreadable, its `$DATA`
    runs undecodable, or the mirror is shorter than `mftmirr_size`
    records. Outcome is **cannot-check**, not a pass and not a
    finding: the mirror cannot vouch for anything.
- **What A is not:** it does not repair anything, and it does not
  change the mount-time comparison (`check_mft_mirror` stays as-is);
  it diagnoses what the mount-time boolean cannot.

### B. `$Bitmap` consistency (on-disk only)

Round 209's caveat stands: allocated-vs-free against the live
allocator's view is not available pre-mount. B is three on-disk-only
sub-checks. All three share D5 (over-claim tolerated, under-claim is
the finding) and D4 (dirty-volume downgrade).

- **B1 — coverage:** the `$Bitmap` `$DATA` size must cover
  `total_clusters` bits (total clusters from the boot sector, as
  `ntfs_probe` already reports); the `$MFT:$BITMAP` `$DATA` size must
  cover the `$MFT` record count (`$MFT` `$DATA` size / record size).
  A short bitmap cannot describe the volume: **finding** (corrupt),
  on a clean or a dirty volume alike — size is not something the
  journal lags.
- **B2 — `$MFT:$BITMAP` vs `IN_USE`:** walk the `$MFT` (the same walk
  as check C, §2C — one walk serves both). For each record slot,
  compare the `$MFT:$BITMAP` bit with the record's `IN_USE` flag.
  - Bit set, record free → **over-claim**: tolerated, counted, and
    reported as "N over-claimed `$MFT:$BITMAP` bits (known benign
    leak, round 192)", not a finding.
  - Bit clear, record in use → **under-claim**: **finding**
    (corrupt). On a dirty volume this is downgraded per D4 (the
    journal may hold the bit — see §4).
- **B3 — system-cluster ownership:** the clusters of the `$MFT` runs,
  the `$MFTMirr` cluster(s) (single LCN from the boot sector,
  `mftmirr_size` records), the `$LogFile` runs, and the `$Bitmap`'s
  own runs must be marked allocated in `$Bitmap`. Under-claim is a
  **finding** (corrupt; D4 downgrade on a dirty volume). The runs for
  `$MFT` and `$LogFile` are already parsed by the image reader; the
  `$Bitmap`'s own runs are parsed for the check itself.
  - Explicitly **not** checked: the **MFT zone**. It is reserved free
    space; its clusters are free (bits clear) by design. A check that
    demanded those bits set would false-positive on every volume.
- **Explicitly out of B:** a general cluster-ownership audit (every
  file's runs against `$Bitmap`). That is a full allocation audit —
  fsck territory, ntfsck's job, not a "small" check. B checks only
  the system files whose runs the image reader already parses, plus
  the record bitmap.

### C. `$MFT` record sanity

- **Input:** every `$MFT` record `0..N-1`, `N = $MFT $DATA size /
  record size`, via `read_mft_record` (through the `$MFT` runs,
  following extent segments per G74 — the reader already does this).
- **Method, per record:** if `IN_USE` is set, validate `FILE` magic
  + USA fixup + `check_file_record`'s attribute walk (§1.4). If
  `IN_USE` is clear, **skip the record entirely** (D6). Report the
  first 8 bad records by number plus a total count — a badly corrupt
  volume must not flood the log with one line per record.
- **Findings:** a bad `IN_USE` record is a **finding** (corrupt),
  naming the record number and the failing validation (magic / USA /
  attribute walk). This catches the class ntfsck misses (§1.6): a
  zeroed `IN_USE` record nothing points at.
- **Not validated (D8 and scope):** sequence numbers (no reference to
  compare against — only the raw compare in A covers them, for
  records 0–3); `$ATTRIBUTE_LIST` cross-consistency between a base
  record and its extents (fsck territory); extent-ness beyond the
  attribute walk itself (`check_file_record` validates any record the
  same way, base or extent).
- **Cost:** a full `$MFT` read. On a large volume that is seconds of
  sequential reads — acceptable for a check operation
  (`ntfs_probe`'s full mount already takes seconds on a 1 TB disk),
  and skipped for `-q` like the journal analysis (§3).

## 3. Where each check lives

- **New C entry point** `ntfs_volume_verify(struct ntfs_bdev *dev,
  struct ntfs_volume_verify *out)`, implemented in a new
  `core/logfile/volume_verify.c` next to `logfile_analyse.c`, declared
  in `core/include/ntfscore.h` next to `ntfs_logfile_analyse`
  (`ntfscore.h:366`). It opens the image exactly as the analyse path
  does (`ntfs_image_open_io`, `writable=false`), runs A, then C+B2's
  shared walk, then B1/B3, and fills the result struct.
- **Result struct** `struct ntfs_volume_verify`, mirroring
  `struct ntfs_logfile_analysis` (`ntfscore.h:354`):
  per-check `bool checked` + `bool passed` + a `char reason[64]`
  for a cannot-check; counters `records_checked`,
  `records_bad`, `mirror_mismatches`, `mirror_invalid_mft`,
  `bitmap_underclaims`, `bitmap_overclaims`; a `message[256]` one-line
  summary. The exact field list is fixed by the implementation round;
  the contract is: every check reports checked/passed/reason, every
  finding is countable, and nothing in the struct claims more than
  the checks establish.
- **Swift wiring** (last implementation step, §7 step 4):
  `startCheck` calls `ntfs_volume_verify(volume.device, &result)`
  after the journal analysis, unless `-q`, and logs one line per
  check outcome via `task.logMessage`. No new Swift type is needed
  beyond the struct the bridging header already exposes:
  `fskit/Bridge/NTFSExtension-Bridging-Header.h` includes
  `ntfscore.h`, so a function declared there is visible to Swift
  with no extra plumbing.
- **Rejected alternative — mounted-volume level:** running the checks
  after `ntfs_probe`'s read-only mount, reusing `check_mft_mirror`
  and the `mftbmp_ino` / `lcnbmp_ino` page-cache reads. Rejected for
  three reasons: (1) the read-only guarantee would rest on auditing
  the whole mount path rather than on the absence of a write callback;
  (2) the mounted comparison is boolean-only with no per-record
  detail (§1.3); (3) the bitmap reads would go through the page cache
  of a volume the check did not open. The mount path is untouched by
  this design.
- **Prerequisites the implementation rounds add** (step 0, §7):
  expose `read_mft_record` (or add a `ntfs_image_read_mft_record`
  wrapper); parse `$Bitmap` runs (record 6) and `$MFTMirr` runs
  (record 1) in `ntfs_image_open_io` via the existing
  `find_data_runs`; share the `MFT_REC_MIRR` / `MFT_REC_VOL`
  constants, which today are local defines in
  `core/logfile/logfile_replay.c:21-22`.

## 4. The read-only guarantee

- **Structural:** the checks run on `struct ntfs_image_io` with
  `pwrite` NULL. There is no write callback to call, no file
  descriptor opened for writing, and no mount. This is the same
  guarantee `ntfs_logfile_analyse` already carries ("the replay
  engine's every write goes to an in-memory overlay" — here there is
  not even an overlay, only `pread`).
- **What the guarantee does not cover:** it does not cover the
  probe — `ntfs_probe` mounts read-only, and the read-only teardown
  writes nothing (`ntfs_glue_stop_writes`, `core/vfs/super_glue.c`),
  but the probe is a separate, pre-existing operation with its own
  guarantee; this design adds no writes to it. It also does not cover
  a concurrent writer: `startCheck` runs while FSKit holds the device
  (the same exclusive-access assumption `ntfs_logfile_analyse`
  already makes), but if another process writes the raw device
  mid-check, a record read before the write and its mirror read after
  it can disagree. That can only produce a **transient false
  finding**, never corruption — the check writes nothing, so the worst
  case is a stale message, and the warn-only semantics (§5) bound its
  blast radius to a log line.
- **Dirty volumes:** the checks read the on-disk state as it is.
  They do not replay, do not heal the mirror (that is replay's job,
  `heal_mirror`, on an opt-in replay), and do not clear
  `VOLUME_IS_DIRTY` (round 53: replay does not clear it either).
  A dirty volume's findings are therefore findings about the
  **on-disk** state, which the journal may supersede — hence D4 for
  B, and hence the message wording rules in §5.
- **Proving it in the implementation rounds:** the test pins (§7)
  assert the image is byte-identical before and after the check
  (SHA-256 of the image file), on a clean image and on each corrupt
  fixture. A check that writes is caught by the test, not by review.

## 5. Failure semantics: warn-only, and what the messages must say

- **Exit status:** no finding from A, B or C changes `startCheck`'s
  exit status. The outcomes stay exactly as §1.1 lists them: clean →
  success; dirty/hibernated → success with a message; not NTFS →
  error (from `ntfs_probe`, unchanged). Findings are reported with
  `task.logMessage` only.
- **Why warn-only, not refuse:** (1) the mount path is the authority
  on mountability — it already validates each record as it reads it
  (`post_read_mst_fixup` fails the read with `-EIO` on that file, not
  silent garbage) and already demotes a read-write mount to read-only
  on a mirror mismatch (`super.c:1545`); a second gate in `startCheck`
  could strand a volume the driver can mount read-only. (2) On a
  dirty volume these checks cannot distinguish every benign lag from
  corruption, so refusing would false-positive mount refusals. (3)
  The only repair path is chkdsk in Windows, so a finding's action is
  always "run chkdsk", never "refuse the mount".
- **Message rules (pinned — the implementation round's log lines must
  satisfy these):**
  - A hard finding names the check, the record/cluster, and the action:
    "run chkdsk in Windows". It never says "repaired", "fixed", or
    "safe to ignore".
  - A dirty-volume B finding never says "corrupt": it says
    "unverified — the journal may explain this; replay or chkdsk
    decides". (B1 size findings are exempt: size cannot lag the
    journal, so B1 may say "corrupt" on a dirty volume too.)
  - An A1 stale mirror never says "corrupt": it says "stale — replay
    will heal it" (and only on a dirty volume is staleness routine;
    on a **clean** volume an A1 mismatch is unexpected — the mirror
    should agree after a clean unmount — so a clean-volume A1 is
    reported as a finding, "mirror disagrees with $MFT on a clean
    volume; run chkdsk", not as routine staleness).
  - A cannot-check never says "clean" or "passed": it says which
    check could not run and why.
  - No message claims the volume is verified, healthy, or safe. The
    checks are three named checks, not a fsck; the log lines say what
    was checked, not what was proven about the rest of the volume.

## 6. What stays out of scope

- Index B-tree validation (dangling index entries are ntfsck's catch,
  §1.6); general cluster-ownership audit (§2B); `$ATTRIBUTE_LIST`
  cross-consistency; sequence-number validation (D8).
- Repair primitives of any kind; ntfsck write mode (unproven against
  driver invariants, round 209 §4); bundling ntfsck-plus (§2.4 item
  (3), Chris's GPLv2 decision); a privileged helper for app-side
  raw-device checks (§2.4 item (3), Chris's decision); §1.5's real
  v2.0 log image (§2.4 item (4)).
- Any change to the mount path: `load_system_files`,
  `check_mft_mirror`, `heal_mirror` and the hibernation-discard gate
  stay exactly as they are. Any change to `startCheck`'s exit status
  (§5). Porting a checker into the core (round 209 §3a: writing an
  fsck — out of scope as a half-built effort).

## 7. Implementation sequencing

One check per round, per the sweep's one-gap-per-commit rule. Each
step lands with its test pins and negative controls; no step lands
without them.

- **Step 0 — prerequisites** (rides with step 1, same round):
  expose `read_mft_record`; parse `$Bitmap` runs (record 6) and
  `$MFTMirr` runs (record 1) in `ntfs_image_open_io` via
  `find_data_runs`; share the `MFT_REC_*` constants. Pins: the image
  still opens and the analyse path is byte-identical in behaviour
  (existing `test_mount` / `test_logfile` suites green); a new unit
  pin reads record 6's `$DATA` runs on a `mkntfs` image and compares
  them with ntfsck's report of the same runs.
- **Step 1 — check A (mirror compare).** New `ntfs_volume_verify`
  entry point with only A wired. Fixtures (built with the
  `tools/mkfixtures/*.py` patch-script pattern): A1 mirror stale by
  one write (flip one byte in a mirror record); A2 `$MFT` record
  invalid + mirror valid (corrupt `$MFT` record 2's USA, keep the
  mirror); A3 both copies corrupt; A4 mirror unreadable (corrupt
  record 1's `$DATA` runs). Pins: each fixture reports exactly its
  taxonomy outcome, with the right record number; a clean image
  passes; the image is byte-identical (SHA-256) before/after every
  run. Negative control: revert the compare → A1/A2 pins fail.
- **Step 2 — check C (`$MFT` walk).** Adds the record walk and the
  `IN_USE`-only validation. Fixtures: a zeroed `IN_USE` record nothing
  points at (the TESTING.md §5 class ntfsck misses — assert via the
  new check, not via ntfsck); a USA-corrupted record
  (`tools/mkfixtures/patch_ib_usa.py` is the precedent for USA
  fixtures); a record with a bad attribute walk (length overrun).
  Pins: first-8 + total count reporting; free records skipped (a
  fixture with a garbage free record passes); image byte-identical.
  Negative control: revert the walk → pins fail.
- **Step 3 — check B (bitmap).** Adds B1/B2/B3 on the step-2 walk.
  Fixtures: short `$Bitmap` (B1); a cleared `$MFT:$BITMAP` bit for an
  in-use record (B2 under-claim); a cleared `$Bitmap` bit for a
  `$MFT` cluster (B3 under-claim); an over-claimed bit (B2/B3
  over-claim tolerated and counted, not a finding); the same B2/B3
  fixtures on a **dirty** image (journal not clean) report
  "unverified", not "corrupt". Pins: each fixture's exact outcome;
  ntfsck `-n` as the independent oracle for the B2/B3 under-claim
  fixtures (it catches the `$Bitmap` class, §1.6); image
  byte-identical. Negative control: revert the bitmap reads → pins
  fail.
- **Step 4 — Swift wiring.** `startCheck` calls
  `ntfs_volume_verify` after the journal analysis unless `-q`, logs
  one line per check outcome per §5, and changes no exit status.
  Pins: the message wording rules (§5) are pinned by the round-212
  precedent — a guard script (`fskit/scripts/tests/`, ctest) that
  fails the build on a forbidden phrase ("corrupt" in a dirty-volume
  B line is untestable statically; pin instead the exact log lines
  on a fixture volume in the Swift test target if it can drive
  `startCheck`, else pin the C-side message strings in the C test).
  macOS CI is the authority for the Swift half.

**Order rationale:** A first (smallest — reuses `heal_mirror`'s
validation triple verbatim, and its fixtures are one-byte flips); C
second (builds the walk B2 needs, and its fixtures already exist as
patterns); B last (depends on the walk, and its semantics — D4/D5 —
are the subtlest). The Swift wiring goes last so the C side is fully
pinned before anything user-visible changes.

## 8. Open questions for the implementation rounds

1. **Resident `$DATA` edge:** `find_data_runs` returns `-EINVAL`
   for a resident unnamed `$DATA`. On a real volume `$Bitmap` and
   `$MFTMirr` `$DATA` are non-resident, but if an implementation
   round meets a resident one, the check reports **cannot-check**,
   not pass and not fail. If the round finds resident `$DATA` is
   impossible (mkntfs/Windows always allocate it non-resident),
   record that instead.
2. **Clean-volume A1:** §5 pins a clean-volume A1 mismatch as a
   finding ("mirror disagrees on a clean volume"). If the
   implementation round finds a benign clean-volume A1 case (e.g. a
   mirror the driver itself left stale on a clean unmount — check
   the unmount path first), the semantic is revised to warn-only
   with the mechanism named, not silently kept.
3. **B2 under-claim on a clean volume:** §2 pins it as corruption.
   If the implementation round finds a benign clean-volume
   under-claim (e.g. a record freed without its bit clearing on some
   path), the semantic is revised the same way — with the mechanism
   named.
4. **Performance on huge `$MFT`:** check C reads the whole `$MFT`.
   Measure on the largest fixture; if it is slow enough to matter
   for a pre-mount check, the implementation round may cap the walk
   or make `-q` skip it — but it must not silently sample: a capped
   walk reports "checked first N records" as a cannot-check for the
   rest.
5. **`$MFT:$BITMAP` vs `$Bitmap` size sources:** B1 takes the `$MFT`
   record count from the `$MFT` `$DATA` size and the cluster count
   from the boot sector. If either source is itself corrupt, B1
   reports cannot-check for that sub-check rather than deriving a
   count from the corrupt value.

## 9. Risks and known traps (do not relearn these)

- **USN bump:** never compare a re-protected copy against raw disk
  bytes — `lfs_fixup_pre_write` increments the USN on every call, so
  a freshly protected record never matches (§1.4). Compare raw
  bytes; validate on deprotected copies.
- **`bytes_in_use` truncation:** the mount-time comparison compares
  only `bytes_in_use` bytes. Check A compares the full record —
  the mirror is maintained as full-record copies
  (`ntfs_sync_mft_mirror`, `core/ntfs/mft.c:485`). Do not copy the
  truncation.
- **Free-record bytes are arbitrary:** a freed record may have no
  `FILE` magic at all (round-192 G0 image, record 44). Check C must
  skip free records, not flag them.
- **Over-claim is the steady state:** do not flag a set bit for a
  free record/cluster (round 192). Only under-claim is a finding.
- **The MFT zone is free space:** its clusters' `$Bitmap` bits are
  clear by design. B3 must not demand them set.
- **Dirty-volume lag is real:** `$Bitmap` lag (round 158) means a
  dirty volume's bitmap disagreements may be journal-explained.
  Downgrade per D4; never call a dirty-volume B finding "corrupt".
- **A torn record 0 is a known observation** (round 66): if record 0
  itself fails validation, every check that depends on the `$MFT`
  runs reports cannot-check with that reason — the design does not
  ask the implementation to recover from it.
- **Do not move the check into the mount path:** the mounted
  comparison is boolean-only and the mount is the authority on
  mountability (§3, rejected alternative). The new checks diagnose;
  they do not gate.

## Appendix: symbol index (head `434a97ba06e8`)

- `startCheck`: `fskit/NTFSExtension/NTFSFileSystem.swift`
  (probe + journal analysis; `-q` skips the analysis).
- `ntfs_probe` / `ntfs_probe_light`:
  `core/include/ntfscore.h:153,159`;
  `core/vfs/super_glue.c:531,561`.
- `ntfs_logfile_analyse` / `struct ntfs_logfile_analysis`:
  `core/include/ntfscore.h:354,366`;
  `core/logfile/logfile_analyse.c` (io has `pwrite` NULL).
- `ntfs_image` / `ntfs_image_open_io` / `read_mft_record` /
  `find_data_runs`: `core/logfile/ntfs_image.h`;
  `core/logfile/ntfs_image.c:164,485,577,627`.
- `check_file_record` / `heal_mirror` / `MFT_REC_MIRR` (1) /
  `MFT_REC_VOL` (3): `core/logfile/logfile_replay.c:21-22,385,2720`.
- `check_mft_mirror` / `load_system_files` / `mftmirr_size` rule /
  `mftbmp_ino`: `core/ntfs/super.c:903-915,1082,1545,1561`.
- `ntfs_sync_mft_mirror` (full-record copy):
  `core/ntfs/mft.c:485`. Sequence check on mref:
  `core/ntfs/mft.c:309`.
- `$Bitmap` inode: `core/ntfs/volume.h:249`; record 6:
  `core/vfs/super_glue.c:421` comment. Bitmap helpers (write-side):
  `core/ntfs/bitmap.h`; allocator scan: `core/ntfs/bitmap.c:68`.
- Read-only teardown: `ntfs_glue_stop_writes`,
  `core/vfs/super_glue.c`. Hibernation re-verify:
  `core/vfs/super_glue.c:786`.
- Bridging header: `fskit/Bridge/NTFSExtension-Bridging-Header.h`
  (includes `ntfscore.h`).
- Oracle boundaries: `docs/TESTING.md` §5. GAPS §2.4:
  `docs/GAPS.md:1825`. GAPS §1.5: `docs/GAPS.md:1516`. Round-209
  design: `docs/R209-VERIFY-REPAIR-DESIGN.md` (§3b is this round's
  brief).
