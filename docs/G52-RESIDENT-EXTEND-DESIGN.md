# G52: journal the resident→non-resident extend (round 99, sweep item G52)

## 1. The defect (measured, not assumed)

Extending an EMPTY resident file (0 bytes → 64 KiB) stages zero journal
records. Probe `probe_r99a.c` (round 99, `r99-probe-a.log`):

- Walk after create + truncate + sync: **26 records — the create's
  records only** (21 transaction records + 5 DeleteDirtyClusters from
  the sync). The extend contributed nothing.
- The live `$DATA` after the extend is non-resident, flags `0x8000`
  (SPARSE), alloc = data = 65536, init = 0, mapping pairs a single
  16-cluster hole run (`01 10 00`, terminator) — **no clusters
  allocated**. `$SI` flags `0x200` (SPARSE).
- The size lands via writeback on a clean unmount + sync (65536 after
  remount, ntfsck clean). A crash between the resize and the writeback
  loses the size change and the resident→non-resident conversion: the
  on-disk record is still the empty resident form, and replay has no
  record of the extend.

Round 98 measured the same shape (post-truncate walk s.n stuck at 26)
and filed it for triage; this round closes it.

## 2. The mechanism

The truncate class's journalability gate
(`ntfs_journal_truncate_begin` /
`ntfs_journal_truncate_begin_in`, `core/vfs/journal.c`) admits only
non-resident `$DATA`: a resident `$DATA` returns 0 with `jt == NULL`.
`ntfs_truncate_vfs` (`core/vfs/inode.c`) then marks the outer setattr
transaction unjournaled (`ntfs_journal_setattr_mark_truncate_unjournaled`),
and `ntfs_journal_setattr_finish` aborts the whole transaction — so
not even the `$SI`/`$FILE_NAME` records are staged, although both
would be describable. The resize itself (`__ntfs_attr_truncate_vfs`
→ `ntfs_resident_attr_resize` → `ntfs_attr_make_non_resident` +
`ntfs_non_resident_attr_expand`) stands, unlogged.

The journal.h scope note (truncate class, step 1) records the
exclusion deliberately: "a resident `$DATA` ... aborts the
transaction and proceeds unjournaled — the resident path needs its
own verification (the replay's UpdateResidentValue handles length
changes, but the header fields it must also move have not been
proven)". This round is that verification, for the extend shapes,
using a different primitive than UpdateResidentValue.

## 3. The fix

Reuse the round-60 (B6) `$DATA` header-change primitive, which
already stages a resident→non-resident conversion on an empty file
(`ntfs_attr_make_non_resident(ni, 0)`, SPARSE/COMPRESSED flip) as
**DeleteAttribute of the begin-time bytes + CreateAttribute of the
new bytes** (`stage_setattr_data`, `core/vfs/journal.c`). The
CreateAttribute redo carries the whole new attribute record — header,
sizes and mapping pairs — so it describes the conversion exactly,
including the size change the B6 case did not have (0 → 65536) and
the hole run. The replay's CreateAttribute installs the bytes
verbatim (size checks only, `logfile_replay.c`); no pairs/`$Bitmap`
validation runs against a hole run, which references no real
clusters.

Three small changes, all in the joined truncate path
(`ntfs_truncate_vfs`, `core/vfs/inode.c`):

1. **Snapshot, don't refuse — extends only.** When `begin_in`
   returns 0 with `jt == NULL` because the `$DATA` is resident —
   regular file, no attribute list, not compressed/encrypted — and
   the resize is an extend (`new_size > i_size`), snapshot the
   `$DATA` record bytes into the setattr carrier with
   `ntfs_journal_setattr_snapshot_data` (before the resize, the
   B6 call site pattern) and do NOT mark the outer transaction
   unjournaled. Shrinks keep today's behavior (unjournaled): the
   gate is deliberately extend-only, so no shrink shape changes
   behavior without its own verification. Any other unjournalable
   shape, or a snapshot failure, marks it unjournaled exactly as
   today.
2. **Allocation guard.** After the resize, if the snapshot was
   taken, scan the live runlist: any run with `lcn >= 0` means the
   resize allocated real clusters (a non-empty resident value
   copied out, or `disable_sparse` on the mount), whose `$Bitmap`
   bits no staged record covers — mark the outer transaction
   unjournaled and let the resize stand unlogged, as before. Hole
   runs (`LCN_HOLE`) and a missing runlist do not trip the guard.
   The guard is what keeps the fix to the shapes it can describe.
3. **Nothing else changes.** The outer setattr finish stages
   `$SI` (36 bytes: new times + SPARSE flag), the `$DATA`
   Delete+Create (via the existing `stage_setattr_data`), and the
   parent's `$FILE_NAME` (UpdateFileNameAllocation, the G34 shape:
   sizes 0 → 65536, flags SPARSE), then commits. The standalone
   truncate path (`st == NULL`, no outer transaction) is untouched.

Expected extend transaction (after the create's 26): Open
`$MFT:$DATA`, Open root `$IA`, UpdateResidentValue `$SI`,
DeleteAttribute `$DATA` (old resident bytes), CreateAttribute
`$DATA` (new non-resident bytes), UpdateFileNameAllocation,
Commit, Forget, plus the sync's DeleteDirtyClusters.

## 4. What is NOT covered (honest scope)

- **Non-empty resident extends that allocate.** A resident file with
  data (e.g. 100 bytes → 64 KiB) copies its value into newly
  allocated clusters; the guard trips and the extend proceeds
  unjournaled, as today. Journaling it needs the `$Bitmap` delta
  staged alongside the Delete+Create — a follow-up, not this round.
- **Non-resident shrink-to-zero** (the conversion back to resident
  via `ntfs_attr_make_resident`): the begin gate passes (non-resident
  at begin), then the stage refuses the now-resident attribute
  (`-ENOENT`) and the transaction aborts unjournaled, as today. Same
  primitive would describe it, but it is a different direction with
  its own verification — a follow-up, not this round.
- **The standalone path** (`st == NULL`): unchanged, unjournaled as
  today.
- **Stay-resident extends/shrinks** (e.g. 0 → 100 bytes, value still
  fits the record): the snapshot path stages extends too
  (Delete+Create of the resident record; `ntfs_resident_attr_value_resize`
  zeroes the new bytes in the record). They are verified by the same
  test file's second shape, not by a separate round. Resident
  **shrinks** are explicitly out of scope: the snapshot is gated on
  extends only, so a resident shrink proceeds unjournaled exactly as
  today — no behavior change without its own verification.

## 5. Test plan

New test `test_extend_empty_resident_journaled` in
`core/tests/test_journal.c`, modeled on
`test_truncate_in_root_journaled`:

- Create an empty `r.txt` in the root; walk pins the create's 26.
- Truncate 0 → 64 KiB, sync, snapshot; walk pins the extend's
  records (DeleteAttribute of the resident `$DATA`, CreateAttribute
  of the non-resident one, `$SI` with SPARSE, `$FILE_NAME` with
  sizes 0 → 65536).
- Crash snapshot (no sync after the truncate): replay redoes the
  `$SI`, `$DATA` Delete+Create and `$FILE_NAME` records; the file
  comes back at 65536, ntfsck clean. Second replay redoes 0.
- Negative control: fix reverted (tests kept) → the walk holds the
  create's 26 only and the crash replay leaves the file at 0.
- A second shape in the same test file covers the stay-resident
  extend (0 → 100 bytes): staged, replay converges, ntfsck clean.
- Full suite green: test_alloc 745/0, test_journal green within the
  known 9579↔9751 count variation, crash suite green.
