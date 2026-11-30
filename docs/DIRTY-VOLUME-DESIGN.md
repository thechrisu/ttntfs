# Dirty volumes — real proof: design note (round 53)

**Scope:** compatibility programme item 1 (queue,
`~/workspace/goals/tt-ntfs-native-close-the-gaps-to-paragon/hidden_files/compatibility-queue.md`).
Closes `docs/GAPS.md` §1.2's mount-level gap ("It does not prove a real dirty
volume mounts — that needs a real `$LogFile` with a dirty journal") and settles
the open question from round 37 (`docs/ACL-DESIGN.md` §3.3): whether
replay/mount should clear `VOLUME_IS_DIRTY`.

**Status:** design first, code second. The probes behind this doc are
throwaway (`~/workspace/ttntfs-work/tmp/r53_probe.c`, `r53_probe2.c` — never
committed); every number below was measured on 30 Nov 2026 against the seed
at `1e600696b523`.

## 0. Decisions up front

- **D1 — Replay does NOT clear `VOLUME_IS_DIRTY`.** A volume whose flag is
  set stays read-only (`NTFS_RO_DIRTY`) after a successful replay. Read-write
  requires chkdsk or the explicit Mount R/W Anyway override (round 39,
  upstream `0e89ccc`). This pins the existing conservative behaviour; it does
  not change it. Reasoning in §5.
- **D2 — The flag-set fixture is hand-marked, not VM-killed.** The
  guest-VM-kill route does **not** produce a volume-dirty volume with this
  driver (measured §2): the flag is memory-only until inode writeback, and
  sync clears it first. The harness route is `mark_dirty_on_disk` (the
  `test_mount.c` idiom, both `$MFT` and `$MFTMirr` copies) applied to a
  journal-dirty image — byte-for-byte the on-disk state a Windows crash
  leaves. The VM-kill route stays an optional torn-volume soak, not the proof.
- **D3 — The proof found a real replay defect, and the round fixes it
  first.** An immediate snapshot after creates that extend `$MFT` refuses
  replay with `needs_chkdsk` (§3). The proof test (§4, leg C) fails until the
  fix lands, so the fix is part of this round, not a follow-up.
- **D4 — The proof test lives in `core/tests/test_mount.c`** (the mount
  idiom: `mount_it()`, `copy_fixture()`, `have_fixture()` skip guard). The
  guest run exercises it automatically — no new script (§6).

## 1. Two kinds of "dirty" — measured, not assumed

A volume can be dirty in two independent ways, and the round's first probe
showed the seed is only one of them:

| | journal-dirty (`$LogFile` unclean) | volume-dirty (`VOLUME_IS_DIRTY` set) |
|---|---|---|
| What it means | Restart area says replay required; un-checkpointed transactions exist | `$Volume` record flags bit 0 set, in `$MFT` record 3 (and `$MFTMirr`) |
| Set by | The journal writer, on first record after a clean log | `ntfs_set_volume_flags()` — VFS write paths (`ntfs_write`, `ntfs_removexattr`, `ntfs_vfs_fsync`, `ntfs_vfs_fallocate`, `ntfs_vfs_set_dirty` from create/unlink/rename in `namei.c`); low-level `ntfs_create` does **not** set it |
| Cleared by | `ntfs_logfile_replay_device()` (marks the log clean after applying) or `ntfs_logfile_mark_clean_device()` (retire, 2 restart pages) | `ntfs_sync_fs()` when there are no errors (`core/ntfs/super.c:2044`); clean unmount; the Mount R/W Anyway override |
| Detected at mount by | `logfile_clean == 0` → `NTFS_RO_LOGFILE` | `dirty == 1` → `NTFS_RO_DIRTY` |

Measured on the committed seed (`tools/fuzz/corpus/seed-dirty-log.img`, built
by `tools/fuzz/mkdirtyseed.c`: 5 journaled creates in a fresh dir, sync,
snapshot while still mounted):

- `ntfslog`: State DIRTY (replay required), v1.1 log, restart `current_lsn
  0x40a33`, oldest `0x40808`, checkpoint at `0x408e9` with 1 committed
  transaction, 3 dirty pages, 3 open attributes.
- Probe (no replay): mount err 0, RO, reason LOGFILE, `dirty=0`,
  `logfile_clean=0` — and lookup still found 5/5 creates, because
  `ntfs_volume_sync` flushed the metadata before the snapshot, so the redo
  is redundant for file visibility on this seed.
- Probe (replay): mount err 0, RW, reason NONE, `dirty=0`,
  `logfile_clean=1`, 5/5 creates; 2nd mount RW/NONE; replay + CLEAR_DIRTY
  RW/NONE.

So the seed is journal-dirty but **not** volume-dirty. The assumed
"replay → RO/DIRTY" outcome is wrong for this seed — the flag was never set.
Any proof that only uses the seed proves the log half and says nothing about
the flag half.

## 2. How a genuinely dirty volume is produced

### 2.1 The queue's candidate route (guest VM kill) — assessed: not workable for the flag

The queue suggests: write via the driver in the guest VM, then kill the VM
mid-write / disconnect, leaving the dirty flag set and a `$LogFile` with
un-checkpointed transactions. Measured against the harness (same driver code
as the guest port), the second half holds and the first does not:

- **Journal-dirty: yes.** A write + immediate snapshot (no sync, no unmount)
  leaves the log unclean with the transaction records durable (WAL: the
  commit flushes the log synchronously before the metadata folios are
  eligible for writeback). Probe S3 (§3) has exactly this shape.
- **Volume-dirty: no.** Probe S2 (write via `ntfs_write`, sleep 3 s for
  writeback, snapshot without sync/unmount) has `VOLUME_IS_DIRTY` **clear**
  on disk — verified twice, by the mount's `info.dirty` and by a direct
  byte parse of record 3's `$VOLUME_INFORMATION` (flags `0x0000`,
  version `0x0103`).

Mechanism (`core/ntfs/super.c:431` `ntfs_set_volume_flags` →
`ntfs_write_volume_flags` → `mark_mft_record_dirty`):
`__mark_mft_record_dirty` (`core/ntfs/mft.c:422`) only marks the VFS inode
dirty (`I_DIRTY_DATASYNC`). It does not dirty the page containing the record,
so the background writer — which flushes dirty *pages* on a 200 ms tick for
folios dirty longer than 1000 ms (`platform/pagecache/pagecache.c`,
`WRITER_TICK_NS`, `NTFS_WRITEBACK_INTERVAL_MS`) — never picks the `$Volume`
record up. The record reaches disk only via inode writeback (sync, unmount,
eviction under memory pressure), and sync clears the flag first when there
are no errors. A kill/yank therefore freezes the flag in whatever state the
last sync/unmount left it (clear), with the log unclean.

Consequence: with this driver, a VM kill produces a journal-dirty,
volume-clean image — the same half the seed already covers. It cannot
produce the flag-set state, in the guest or the harness. (Windows *does*
write the flag eagerly at mount/first-write, which is why a real Windows
crash leaves it set; our driver does not — recorded as a follow-up in §7,
not fixed in this round.)

### 2.2 The harness routes (measured)

Three snapshot shapes, all built from a fresh `mkntfs` image with the
seed-builder recipe (`mkdirtyseed.c`: fresh dir, 5 creates) plus a data write:

- **S1 — synced (the committed seed).** Journal-dirty, flag-clear. Proves
  the ladder + log-clean + `ntfsck` (§4 leg A).
- **S2 — write + 3 s writeback wait, snapshot without sync/unmount.**
  Journal-dirty, flag-clear (measured). Records the flag-persistence gap
  (§2.1); the test does **not** assert on S2's flag — pinning it would
  enshrine the gap.
- **S3 — snapshot immediately after the 5th create (no sync, no sleep).**
  Journal-dirty, flag-clear, metadata unflushed. The redo-application proof
  (§4 leg C): the 5th file must be absent pre-replay and present after.
  Deterministic, not racy: the writer only flushes folios dirty longer than
  1000 ms, and the snapshot copy starts milliseconds after the create, so no
  flush can have happened; if scheduling ever delays the copy past 1 s, the
  pre-replay absence assertion fails loudly instead of passing silently.

### 2.3 The flag-set route: hand-marking is the exact crash state

`mark_dirty_on_disk` (already in `test_mount.c`, used by the clear-dirty
tests) sets the flag in **both** `$MFT` record 3 and the `$MFTMirr` copy.
Applied to a journal-dirty image (S1 seed copy, or an S3-shaped image), it
produces byte-for-byte the on-disk state a Windows crash leaves: flag set in
both copies, `$LogFile` unclean with un-checkpointed transactions. This is
the fixture for §4 leg B. It is not a cheat — it is the only route to that
state without a Windows machine, and the state it produces is exactly the
state the mount ladder is specified against.

## 3. Finding: replay refuses a real post-extension crash (needs_chkdsk)

Probing S3 (the immediate snapshot) found a genuine defect, not a fixture
artefact. `ntfslog --apply` on S3:

```
lsn 0x40ac1  [error] redo: lsn 0x4083b targets $MFT vcn 8 outside its run list
Dry-run replay:
  replay refused: redo: lsn 0x4083b targets $MFT vcn 8 outside its run list (Invalid argument)
Replay result: analyzed 30, redone 1, undone 0, ... NEEDS CHKDSK
```

The mount ladder agrees: S3 with replay mounts RO, reason LOGFILE,
`logfile_clean=0`, 0/5 files found — replay refused, nothing applied.

### 3.1 Evidence chain

The first transaction's records (parsed from the log; LSN → file offset via
`lfs_lsn_to_vbo`, `core/logfile/logfile_internal.h:130`):

| LSN | Redo op | Target |
|---|---|---|
| `0x40808` | `OpenNonresidentAttribute` | attr `0x18` (`$MFT:$DATA`), vcn 0 |
| `0x40818` | `OpenNonresidentAttribute` | attr `0x40` (`$Bitmap`), vcn 0 |
| `0x40828` | `SetNewAttributeSizes` | attr `0x18`, vcn 0 — the **one** redone record |
| `0x4083b` | `InitializeFileRecordSegment` | attr `0x18`, **vcn 8** — the failing record |
| `0x40857`… | `CreateAttribute` ×5, `AddIndexEntryRoot` (vcn 6), `SetBitsInNonresidentBitMap`, `CommitTransaction` | attr `0x18`, vcn 8 |

**No `UpdateMappingPairs` record exists anywhere in the log.** The creates
extended `$MFT:$DATA` (new MFT records live at vcn 8, cluster 12 — the
dirty-page table says so: `dp 0x68: attr 0x18 vcn 8 … lcn[12]`), the writer
journaled the size growth (`SetNewAttributeSizes` at `0x40828`) but never
journaled the mapping-pairs update that adds the new run. On disk, record 0's
`$MFT:$DATA` still says `highest_vcn=6`, `alloc=28672` (7 clusters) — the
extension exists only in memory and in the dirty-page table's LCN hints.

### 3.2 Two compounding causes

- **(a) Writer gap.** The `$MFT:$DATA` extension's `UpdateMappingPairs` is
  never journaled. `docs/JOURNAL-DESIGN.md` Phase 2 step 3 says the create
  journals "the `$MFT` `$DATA` size extension (`SetNewAttributeSizes`, staged
  first) plus `UpdateMappingPairs` when the runs change" — the measured log
  contradicts the doc for the `$MFT` case (the pairs update is missing; the
  exact writer branch that skips it is pinned in implementation). This
  breaks a crash-consistency invariant: **every on-disk state transition a
  redo depends on must itself be journaled.** The redo of
  `InitializeFileRecordSegment` at vcn 8 depends on the run assignment
  vcn 8 → lcn 12, which is not in the log.
- **(b) Replay gap.** Even with the pairs in the log, the replay would
  fail: `redo_pass` (`core/logfile/logfile_replay.c:1862`) validates every
  MFT-op target VCN against `oa->runs`, loaded **once** from on-disk record 0
  by `oa_load` (cached, `loaded=true`, never refreshed). Applying an
  `UpdateMappingPairs` updates the overlay record's bytes (and recomputes
  `highest_vcn` from the new pairs, `logfile_replay.c:1196`) but never
  re-decodes them into `oa->runs`. And the dirty-page-override path
  deliberately skips `$MFT:$DATA` (`logfile_replay.c:~1791`,
  "`$MFT:$DATA` is never remapped from the log: MFT records are addressed by
  number and H1 verifies the logged LCNs against record 0's run list
  instead") — so the `dp 0x68 … lcn[12]` hint is not used either. The
  validation assumes record 0's run list is current, which holds after a
  sync (record 0 flushed) but not after a crash mid-extension.

Why the crash sweeps never caught it: `test_crash`'s journaled-create cut
points never extend `$MFT` (small fixture, few records), so the extension
path was never exercised with an unflushed record 0. The seed replays fine
for the same reason — its sync flushed the extension before the snapshot.

### 3.3 Fix shape (implementation pins the exact sites)

1. **Writer: journal the `UpdateMappingPairs` for the `$MFT:$DATA`
   extension** — the log must be complete (invariant in §3.2). This is the
   primary fix.
2. **Replay: refresh the run view when an `UpdateMappingPairs` is applied**
   — after the apply handler updates the overlay record's pairs, re-decode
   them into the target open attribute's `runs` (at least for `$MFT:$DATA`),
   so subsequent records targeting the new VCNs validate against the
   log-applied state, not the stale on-disk state.
3. **Rejected alternative: trust the dirty-page LCNs for `$MFT:$DATA`**
   (drop the `oa_is_mft_data` skip in the override path). That would make S3
   replay, but it weakens H1 — the cross-check that detects log/disk
   incoherence — by letting the log dictate where `$MFT` lives. The log must
   *describe* the extension (fix 1) and the replay must *track* it (fix 2);
   the dirty-page table stays a hint, not an authority, for `$MFT`.

Safety of the fix: the failure mode today is a safe refusal (`needs_chkdsk`,
volume stays RO, nothing applied) — not corruption. The fix turns a refusal
into a replay; it must therefore be proven by §4 leg C (redo lands the files,
`ntfsck -n` clean, second replay a no-op) and by the full existing suite
(`test_crash` cut-point sweeps, `test_journal`, `test_mount`) with no
regression. The writer change adds a record class to the create path, so the
sweeps' expectations must be re-measured, not assumed.

## 4. The mount/replay proof — what each piece proves

New tests in `core/tests/test_mount.c` (mount idiom, `have_fixture` skip
guard where tooling is absent — macOS CI runs ctest before fixtures are
built, so a missing `mkntfs` skips, never fails). Fixtures are built in-test
from a fresh `mkntfs` image with the seed-builder recipe, not committed as
binaries — except leg A, which reuses the committed seed.

| Leg | Fixture | Mounts | Asserts — and what they prove |
|---|---|---|---|
| **A. Journal-dirty, flag-clear** | Committed seed copy | (1) no replay (2) replay | (1) RO / `NTFS_RO_LOGFILE`, `logfile_clean=0` — the ladder refuses RW without replay. (2) RW / NONE, `logfile_clean=1`, 5/5 creates, `ntfsck -n` clean, second replay a no-op (`records_redone 0` via `replay_path`). Proves: a real dirty journal replays through the real mount ladder and lands a good state. |
| **B. Journal-dirty + flag-set (D1)** | Seed copy + `mark_dirty_on_disk` | (1) no replay (2) replay (3) replay + `CLEAR_DIRTY` (4) plain | (1) RO / LOGFILE — the log reason is reported first. (2) RO / `NTFS_RO_DIRTY`, `logfile_clean=1`, flag still set on disk in **both** copies — **this pins D1**: replay cleans the log and does not clear the flag. (3) RW / NONE, flag cleared on disk in both copies. (4) RW / NONE without the override — the clear persisted. Proves: the flag decision and the override composition (§5). |
| **C. Redo application (D3)** | Fresh image, 5 creates, **immediate** snapshot (§2.2 S3) | (1) no replay (2) replay | (1) the 5th file (and any unflushed creates) **absent** — pre-replay absence is the diagnostic that the snapshot really is unflushed; a flushed snapshot fails loudly here. (2) 5/5 present, `ntfsck -n` clean, second replay a no-op. Proves: redo actually reconstructs unflushed metadata at mount level — the piece no existing test proves (`test_journal.c:1137` and `test_crash.c:1359` call `ntfs_logfile_replay_device` directly; the fuzz check only mounts the seed read-only and walks it). **Fails before the §3 fix, passes after.** |
| D. Flag-only, clean journal | (already covered) | — | Existing clear-dirty tests on `empty.img` + hand-marked flag. Referenced, not new. |

What the harness + `ntfsck` prove, stated honestly: the mount ladder's
decisions (RO reason, RW after replay, flag persistence), the replay
engine's redo on a real log through the real mount path, and on-disk
goodness as `ntfsck` judges it (`-n`, no repair) plus remount read-back.
What they do **not** prove: that the macOS FSKit driver mounts the volume
(the guest mount test is signing-blocked, §6), or that Windows accepts the
replayed volume (Phase 5 round trip, queue item 4, needs Windows).

## 5. The `VOLUME_IS_DIRTY` decision (D1) — reasoning

**Replay (and the mount, after a successful replay) does not clear the flag.**

1. **Replay proves only what the log describes.** The writer journals only
   covered classes. Unjournaled today: mkdir `$SI` flags, parent `$SI` mtime
   on create/unlink/rename, EA length-grow, resident→non-resident
   conversion, fallocate, extending writes during writeback. A volume can
   carry damage in those classes that replay cannot see. Clearing the flag
   on replay would stop Windows checking a volume with damage replay cannot
   prove absent.
2. **The flag and the log are independent signals.** The log says "these
   transactions were not checkpointed"; the flag says "this volume was not
   cleanly dismounted". A clean log after replay discharges the first, not
   the second. Conflating them would silently paper over the second.
3. **The conservative behaviour is already the implemented behaviour**
   (`docs/ACL-DESIGN.md` §3.3 probe note: "a crashed volume staying
   read-only until chkdsk is the conservative behavior"). This round pins it
   with leg B rather than changing it; the crash-sweep probe's masked mode
   comparison (0444 old / 0400 new) stays as-is.
4. **Crash-safety.** The hard constraint: a crash/disconnect at any instant
   leaves a good state. A torn volume must be detected, never silently
   papered over. Leaving the flag set after replay is a *detection*
   (the volume presents as dirty until checked), not a failure to repair —
   the repair (replay) happened, and the flag says "still verify me".

The flag is cleared only by: `chkdsk` (Windows, the intended path), a clean
unmount/sync with no errors, or the explicit per-volume Mount R/W Anyway
override (§6) — all of which are deliberate acts, never a side effect of
replaying.

## 6. Composition with Mount R/W Anyway (round 39, upstream `0e89ccc`)

The override already composes exactly as D1 needs; this round pins the
composition with leg B, it does not change it. Ordering, from
`docs/CLEAR-DIRTY-DESIGN.md` §2 (unchanged):

1. **Replay comes before clearing.** Replay runs before `get_tree()`, only
   on explicit `NTFS_MOUNT_REPLAY_JOURNAL`; the override never causes a
   replay by itself.
2. **Dirty is checked last.** After replay, the ladder reports
   `NTFS_RO_DIRTY` when the flag is set; the override is consulted only
   when the flag is the volume's one reason to stay read-only.
3. **Clear in memory only; written only once RW.** The flag is cleared in
   memory at mount and persisted by the volume's own writeback once RW —
   so a crash between the override mount and the writeback still leaves the
   flag set on disk (the volume is dirty again, correctly).

Leg B exercises all three: replay succeeds (log clean) → RO/DIRTY (dirty
checked last) → replay + `CLEAR_DIRTY` → RW with the flag cleared in both
copies → plain mount RW (the clear persisted).

## 7. What is proven where — Linux harness vs guest

- **Linux harness (this VM):** the §3 fix, the §4 test legs A–C,
  `test_crash` / `test_journal` / `test_mount` suites, `ntfsck -n` checks.
  This is the proof this round lands.
- **Guest (macOS arm64):** the new `test_mount.c` tests run automatically
  under the existing guest automation — no new script is needed. Ready
  command for the user on their Mac:
  `bash ~/ttntfs-vm/run-guest-tests.sh`
  (full run; `--quick` for the fast path). It starts the VM if stopped,
  copies the guest script in, pulls the repo, and runs the toolchain /
  ctest / UBSan / fixtures / ASan path mirroring `tools/ci.sh`. The guest
  run exercises the same legs on arm64 with the real Darwin toolchain.
- **Not proven by either:** the FSKit mount itself (the mount test in CI /
  guest is signing-blocked — paid signing declined 25 Nov 2026, free
  personal-team signing cannot carry the FSKit entitlement; settled, not
  re-proposed) and Windows acceptance of the replayed volume (queue item 4,
  Phase 5, needs Windows).

## 8. Implementation plan (commits, one gap/port each, serial pushes)

1. **Docs-only:** this design doc. Push first.
2. **Fix, writer half (§3.2a):** journal `UpdateMappingPairs` for the
   `$MFT:$DATA` extension. Pin the exact writer branch that skips it;
   correct `docs/JOURNAL-DESIGN.md` Phase 2 step 3 if it overstates the
   current coverage.
3. **Fix, replay half (§3.2b):** refresh the open attribute's run list when
   an `UpdateMappingPairs` is applied (at least for `$MFT:$DATA`). Keep H1's
   cross-check intact — the refresh comes from the log-applied pairs, not
   from trusting the dirty-page table.
4. **Test:** §4 legs A–C in `core/tests/test_mount.c`, with the
   `have_fixture` skip guard. Leg C must fail on the pre-fix tree (verify
   by running it before the fix lands, or by asserting against the known
   S3 refusal) and pass after.
5. **Docs:** update `docs/GAPS.md` §1.2/§1.3 (including the stale §1.3
   boundary — the port *does* write `$LogFile` records now, and
   `mkdirtyseed` materialises a real dirty log; only *Windows-written*
   logs remain the Phase 5 item) and `docs/ACL-DESIGN.md` §3.3 (the open
   question is settled by D1; the probe note's masked comparison stays).

Pre-push gate per round rules: `tools/pre-push.sh`, 8 stages, before each
push; push only via `push_to_fork.py --message-file`, never commit locally
first; verify the pushed commit message on GitHub after each push.

## 9. Follow-ups (recorded, not in scope)

- **Flag persistence (§2.1).** The driver does not write
  `VOLUME_IS_DIRTY` eagerly — a yank after writes leaves the flag clear on
  disk. Windows sets it eagerly, so a real Windows crash leaves it set.
  The blast radius is limited (Windows still sees the unclean log and
  replays), but an eager flag write on first RW mount/write is the correct
  fix and belongs to the journal/write line, not this round.
- **§3.7 torn-first-page wart** (`docs/JOURNAL-DESIGN.md` §3.7): when the
  tail scan stops at its very first page, the walk fails `-EINVAL` instead
  of truncating. Safe refusal, not silent papering — recorded, not in scope
  unless the proof hits it.
- **Unjournaled classes (§5.1).** The list is the reason D1 is conservative;
  each class is its own journal-phase work.
- **Carried round-51/52 follow-ups** (fix only if touched): (c) the cluster
  allocator returns the first 2-cluster hole for a 64-cluster contig
  request, so the repack's organic reserve trigger can't fire (round 52
  tested the reserve path via hooks; allocator unfixed — design D8); (a)
  journal snapshot not extent-aware for record 0 attributes; (b) suspected
  pre-existing mapping-pairs bug with wide LCN deltas. Note (b) is adjacent
  to the §3 fix — if the implementation touches mapping-pairs decoding,
  re-check (b) rather than assuming it is unrelated.
