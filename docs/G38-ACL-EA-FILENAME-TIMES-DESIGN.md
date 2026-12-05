# G38: stage $FILE_NAME times in the ACL (chmod) and EA-handler classes

Round 104, 5 Dec 2026. Status: landed (commit TBD).

## The gap

G38 (filed round 73, follow-up c): "ACL/ea ctime bumps set no
FileNameDirty." Round 103 closed the api.c ADS-xattr half
(`ntfs_setxattr` / `ntfs_removexattr` set FileNameDirty, and the
xattr class stages the $FILE_NAME record). Two live paths were
still open, both measured by probes `tmp/probe_r104a.c` /
`tmp/probe_r104b.c` on the unfixed tree (live head e7f8fc6e6095).
Setup: sub/j.txt, T0 utimens 2020-01-02 03:04:05 UTC + sync, T1
utimens 2021-06-07 08:09:10 UTC, then the op. Both probes use
`truncate_setup`-style fixtures (256 KiB file, $LX* $EA pair
present from create).

### The ACL half is not a missing flag — the ctime bump itself is missing

`ntfs_set_acl_ex` is compiled out: CONFIG_NTFS_FS_POSIX_ACL is
not defined anywhere in the build config, and the archive holds
no `ntfs_set_acl` / `ntfs_init_acl` symbols (ACL-DESIGN.md §3.4).
There is no live ACL-sets path to fix; enabling POSIX ACLs is
out of v1, a separate decision.

The live §2.2 ACL write path is chmod
(`ntfs_setattr` MODE → `ntfs_vfs_setattr` →
`ntfs_ea_set_wsl_inode`, which rewrites the $LXMOD $EA). A
mode-only chmod bumped NO ctime at all:

- Probe (T1 unsynced): chmod transaction [53..58] = Open [53],
  a single 60-byte UpdateResidentValue [54] (the $LXMOD $EA
  update), Commit, Forget, 2 DDCs. No $SI36 record, no
  $FILE_NAME record. The $SI ctime stayed at create time.
- Probe (T1 synced): chmod transaction [55..58] = Open [55],
  URV [56] redo_len=60 undo_len=60 record_off=392 ($EA value),
  Commit [57], Forget [58].

Root cause in code: `ntfs_vfs_setattr` (core/vfs/file.c:308)
bumps ctime only when ATTR_CTIME is in `ia_valid`, and
`ntfs_setattr` (core/vfs/api.c:276) adds ATTR_CTIME only for
FLAGS changes (api.c:357–363) or SIZE. MODE does not add it, and
no ctime call exists anywhere in core/ntfs/security.c. So a
mode-only chmod left $SI ctime at create time — violating the
port's own convention (every other metadata mutation bumps
ctime: FLAGS branch, xattr class, EA handler, truncate) and
upstream VFS `setattr_copy` semantics. FileNameDirty was set
only when `ia_valid` had ATTR_SIZE | ATTR_MTIME | ATTR_CTIME |
ATTR_ATIME; a mode-only chmod sets none of those.

### The EA-handler half: ctime bump with no FileNameDirty, no $FILE_NAME record

The VFS xattr handler's $EA path (core/ntfs/ea.c `ntfs_setxattr`,
the $EA class) bumps ctime at its `out:` label with no
FileNameDirty, and `ntfs_journal_ea_finish` (journal.c:11301)
stages only `stage_si_36` + `stage_ea` — no $FILE_NAME. Both
symptoms proven by probe_r104b (T1 synced, consuming the flag):

- Live: after the EA op + sync, si_ct=134409771472017113 vs
  fn_ct=134409771471646518, agree=0 — $SI carries the EA op's
  new ctime, the own $FILE_NAME keeps the T1 ctime (symptom (a)).
- Walk: EA transaction [55..60] = Open [55], SI36 [56]
  (36 bytes, redo ctime=new, undo ctime=T1), URV [57] 8 bytes
  at record_off=360 ($EA_INFORMATION), URV [58] redo 80/undo 60
  at record_off=392 ($EA value, grew by the new entry), Commit
  [59], Forget [60], DDC [61]. **No $FILE_NAME record**
  (symptom (b)).

The flags path (system.ntfs_attrib / system.dos_attrib) goes
through the setattr transaction (round 60) and already sets
FileNameDirty when flags change (ea.c:1243) — not the gap.

## The fix

Three files, mirroring round 103 (journal.c + api.c/ea.c, one
item):

- `core/vfs/api.c` (`ntfs_setattr`): MODE ctime bump mirroring
  the FLAGS branch — when `(valid & NTFS_SETATTR_MODE)` and the
  permission bits actually change, add ATTR_CTIME with
  `current_time(vi)` if not already present. A chmod to the
  same mode bumps nothing; UID/GID stay no-ops under noowners.
  `ntfs_vfs_setattr`'s existing ATTR_CTIME → FileNameDirty line
  then sets the flag, and the existing setattr staging
  (`stage_si_36` + `stage_filename_dup`) journals the times.
- `core/ntfs/ea.c` (handler `out:` label): `NInoSetFileNameDirty(ni)`
  next to the ctime bump, inside `if (!err)`. Idempotent for the
  flags path (already sets the flag); guarded against failed ops.
- `core/vfs/journal.c`: new static `stage_ea_filename(struct
  ntfs_journal_ea *et, struct ntfs_inode *ni, const struct
  mft_record *mrec)` mirroring `stage_xattr_filename` exactly
  (sizes unchanged = current values; times_old = `et->si_old`,
  times_new = `si_build` at stage time; flags_old from
  si_old+32, flags_new = `le32_to_cpu(ni->flags)`), wired into
  `ntfs_journal_ea_finish` after `stage_ea`, before the
  empty-transaction check — "$FILE_NAME last, the setattr
  class's order". `stage_filename_dup` handles the round-98
  $INDEX_ALLOCATION fallback internally, so entries in IA blocks
  are staged too (as UpdateFileNameAllocation, opening the IA
  attribute in the writer — one extra Open record in the
  transaction). No replay change: redo is a fixed-byte write,
  re-application is a no-op (round-98 precedent).

The handler order is confirmed: the ctime bump at `out:` runs
BEFORE the EA finish, so `si_build` at stage time reads the new
ctime. `ntfs_set_acl_ex` needs nothing (compiled out).

## Shape after the fix

Probe re-runs on the fixed tree:

- chmod transaction [55..60]: Open [55], SI36 [56] (36 bytes,
  redo ctime=new 134409772894526119, undo ctime=T1
  134409772893998297), $LXMOD $EA [57] (60 bytes at
  record_off=392), FN [58] (redo ctime=new, undo ctime=T1 —
  agrees exactly with its $SI record on both sides), Commit
  [59], Forget [60]. Total 63 records (was 60, +3: SI36 + FN +
  1 DDC for the parent's flushed page). Live after op+sync
  agree=1 with the ctime actually moved.
- EA transaction [55..61]: Open [55], SI36 [56] (redo
  ctime=new 134409772896941745, undo ctime=T1
  134409772896222384), $EA_INFORMATION [57], $EA [58], FN [59]
  (redo/undo agree exactly with SI36), Commit [60], Forget
  [61]. Total 64 (was 62, +2: FN + 1 DDC). Live after op+sync
  agree=1 with T1 synced (si_ct == fn_ct ==
  134409772896941745).

## Test

Two new tests (`core/tests/test_journal.c`, round-73/102/103
style), plus re-pins. `rec_seen` gains per-index
`redo_len_idx`/`undo_len_idx` so a test can tell two same-op
records apart (the EA pair's $EA_INFORMATION 8-byte update
from its $EA value update).

- `test_chmod_filename_times_journaled`: live pins $SI == own
  $FILE_NAME == parent entry after a synced chmod 0644→0600
  (ctime moved off create-time ctime, mtime/atime T1, crtime
  untouched), mode reads back 0600, size 256 KiB, ntfsck clean.
  Journal pins the 59-record walk (setup 41 + baseline 5 +
  baseline-sync 2 + T1 setattr 5 + chmod 6): the chmod's $SI
  [54] (redo ctime now, undo T1-time ctime), $LXMOD $EA [55]
  (60 bytes, mode 0100644 → 0100600), $FILE_NAME [56] (same
  times as its $SI), Commit [57], Forget [58]. Replay pins $SI
  and the parent entry agreeing on the chmod's new ctime, the
  own $FILE_NAME at its pre-crash on-disk ctime (round-73
  boundary), mode 0600, ntfsck clean, second replay a no-op.
- `test_ea_filename_times_journaled`: same shape via the
  `ea_set` handler helper with user.a="abc". Live pins $SI ==
  own $FILE_NAME == parent entry, EA reads back, ntfsck clean.
  Journal pins the 60-record walk: the EA set's $SI [54],
  $EA_INFORMATION [55] (8 bytes), $EA [56] (60 → 80 bytes),
  $FILE_NAME [57] (same times as its $SI), Commit [58],
  Forget [59]. Replay pins $SI and the parent entry agreeing
  on the EA set's new ctime, own $FILE_NAME at its pre-crash
  on-disk ctime, EA reads back, ntfsck clean, second replay
  a no-op.

Re-pinned existing tests (all walks change by the added
records): the two MODE setattr tests (ctime now moves — redo
later than undo, undo the create-time ctime),
`test_setattr_sd_alloc_journaled` (chmod txn gains $SI36 +
$FILE_NAME: Open, $SI-52..56, $SDS sizes, $SDH Add, $SII Add,
$SI36, $EA, $FILE_NAME, Commit, Forget), the EA-path tests
(+1 $FILE_NAME record per EA txn, +1 DDC per test for the
parent's now-flushed page), and the root-file EA test (EA txn
gains a second Open for the $IA attribute + the FN-Alloc
record; replay redoes exactly 1 — the FN-Alloc — the round-98
precedent: IA blocks carry no MR_LSN to skip against, while
the live refresh writes the block synchronously).

## Honest limitations

- No dedicated crash test exercises a loser chmod or loser EA
  transaction (the undo path the gap left undescribed). The
  walk pins the undo payloads; the replay pins the committed
  path.
- The removexattr handler path uses the same EA finish, so it
  gains the $FILE_NAME staging too; no separate removexattr
  test pins its walk shape.
- The round-103 unpinned ctime-advance quirk applies to both
  new tests: the own-$FILE_NAME ctime is pinned against the
  value measured on disk right after the T0 sync, not against
  the getattr snapshot — the mechanism is still unpinned.
- `ntfs_set_acl_ex` remains compiled out. If POSIX ACLs are
  ever enabled, its direct `ntfs_set_ea` calls need the
  EA-class hook (begin outside `ntfs_set_ea`, in the caller) —
  the same pattern as the xattr handler (ACL-DESIGN.md §3.4).
