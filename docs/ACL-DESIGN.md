# ACL / security-descriptor mapping — design (stream B, §2.2)

Written 2026-11-27, stream B. Status: v1 (read path) live since
round 34; §3.1 (DACL rewrite), §3.2 (`$Secure` allocation) and §3.3
(journal hook) all landed round 37 — the §2.2 write path v2 is
complete. This doc decides the mapping before any code lands, because
the wrong mapping locks users out of their own files or silently
grants access Windows denies.

## 0. The finding that decides everything: FSKit has no ACL surface

FSKit exposes permissions only as mode/uid/gid (+ BSD flags).
`FSItem.Attributes` has no ACL field and there is no get/set ACL
operation in FSKit; Apple DTS (Aug 2026 forum reply) says requesting
ACL support is reasonable — i.e. it is not present. Consequences:

- A full Windows-SD ↔ macOS-ACL mapping cannot be surfaced to Finder
  or any macOS client through the filesystem interface, now or in any
  SDK this driver targets. Any design that assumes an FSKit ACL op is
  dead on arrival.
- The only permission surface is the one the driver already returns:
  `mode_of()` in `core/vfs/api.c` → `FSItem.Attributes.mode/uid/gid`.
  The volume mounts noowners (`restrictsOwnershipChanges`, uid/gid are
  the mount's, `doesNotSupportSettingFilePermissions`).
- What Paragon/Tuxera actually do, and what §2.2 means in practice,
  is therefore **map the NTFS DACL to Unix mode bits** — not expose
  ACLs. That is implementable inside FSKit, and it is what v1 does.

What v1 is NOT: POSIX ACLs via `$EA` (`CONFIG_NTFS_FS_POSIX_ACL`).
That path stores ACLs as `system.posix_acl_access` / `..._default`
extended attributes — a Linux/WSL interop format, distinct from the
Windows security descriptor. FSKit never calls `get_acl`/`set_acl`,
so enabling it has no user-visible effect; it would only change
create behaviour (extra `$LXACL` EAs) for no macOS benefit. Enabling
it is a separate WSL-interop decision, not part of SD mapping.

## 1. Where the data lives (all already in the tree)

- Every file's `$STANDARD_INFORMATION` (v3) carries `security_id`
  (`core/ntfs/layout.h`, `struct standard_information.ver.v3`).
  It is read at inode load already (`core/vfs/inode.c`).
- NTFS 3.0+ stores each unique SD once in `$Secure:$SDS`, keyed by
  `security_id` via the `$SII` index (hash via `$SDH`).
  `$Secure` is loaded at mount (`vol->secure_ino`, `core/ntfs/super.c`).
- `$SDS` entry, verified against the Linux NTFS `layout.h` doc and
  the NTFS documentation (and to be confirmed empirically against a
  real mkntfs image before the lookup lands):
  20-byte header — `hash` u32, `security_id` u32, `offset` u64,
  `length` u32 (total entry size incl. header) — then the
  self-relative SD, entry padded to a 16-byte boundary. Entries are
  sorted by `security_id`. Each SD is stored twice, second copy at
  +0x40000 (256 KiB, the Windows cache manager's max size).
- The SD itself (`struct security_descriptor_relative`, layout.h):
  revision, control flags (`SE_DACL_PRESENT`, `SE_SELF_RELATIVE`),
  owner/group/sacl/dacl byte offsets. SIDs (`struct ntfs_sid`),
  ACE types (`ACCESS_ALLOWED_ACE_TYPE` 0, `ACCESS_DENIED_ACE_TYPE` 1,
  object ACEs 5–8, audit/alarm 2–3), inheritance flags
  (`INHERIT_ONLY_ACE` 0x08), and the generic/specific access masks
  are all already defined in `core/ntfs/layout.h`.

No new on-disk format is invented. v1 only reads.

## 2. v1 scope: SD → Unix mode, read path only

### 2.1 The one question: who is the macOS user in Windows terms?

The returned uid **is** the mounting user, so the kernel applies the
owner bits to them. A literal DACL→mode mapping (owner SID → owner
bits, group SID → group bits, Everyone → other bits) would therefore
report the access of the *Windows owner*, not of the user sitting at
the Mac — a file whose DACL grants `Users` read and `Administrators`
full control would come out `0700`-ish for the wrong principal, and
the mounting user would be locked out of files any Windows local
user can read. v1 instead computes the **effective access of a normal
interactive Windows user**, because that is the user at the keyboard:

- **Owner bits**: union of allow ACEs for the *interactive-user set* —
  Everyone (`S-1-1-0`), Authenticated Users (`S-1-5-11`), Users
  (`S-1-5-32-545`), Interactive (`S-1-5-4`) — plus allow ACEs naming
  the owner SID itself.
- **Group bits**: allow ACEs naming the group SID; if the group SID
  has none, fall back to the other bits.
- **Other bits**: allow ACEs naming Everyone only.
- **Deny ACEs**: a deny for a principal in the interactive-user set
  removes those bits from owner (and from other, for an Everyone
  deny); a deny for the owner SID removes owner bits; a deny for the
  group SID removes group bits. Denies for SIDs this driver cannot
  resolve (domain SIDs, unknown principals) are **ignored** —
  fail-open, recorded below. Honouring an unresolvable deny by
  clearing bits for everybody would lock users out of files Windows
  grants them; ignoring it preserves today's behaviour for exactly
  those files.
- **Inherit-only ACEs** (`INHERIT_ONLY_ACE`) are skipped: they do not
  apply to the object itself.
- **Object ACEs** (types 5–8) and audit/alarm ACEs (2–3) are skipped:
  they carry object-specific or auditing semantics this mapping does
  not model.
- **Generic rights** map to the file/dir-specific sets:
  `GENERIC_READ` → r (+ list/traverse for dirs), `GENERIC_WRITE` →
  w (+ add file/subdir for dirs), `GENERIC_EXECUTE` → x (+ traverse),
  `GENERIC_ALL` → rwx. Specific bits: `FILE_READ_DATA` /
  `FILE_LIST_DIRECTORY` → r, `FILE_WRITE_DATA` / `FILE_ADD_FILE` → w,
  `FILE_APPEND_DATA` / `FILE_ADD_SUBDIRECTORY` → w, `FILE_EXECUTE` /
  `FILE_TRAVERSE` → x. `DELETE` / `WRITE_DAC` / `WRITE_OWNER` /
  `READ_CONTROL` / `SYNCHRONIZE` do not map to mode bits.
- **NULL DACL** (`SE_DACL_PRESENT` clear, or dacl offset 0) means
  full access in Windows → `0777` (which is today's behaviour anyway).
- **Empty DACL** (present, zero ACEs) means nobody has access in
  Windows. v1 deliberately does **not** report `0000`: it falls back
  to today's behaviour (`0777 & ~mask`). That is fail-open and it is
  a known limitation, not an oversight — v1 must not make any file
  less accessible than it is today, and an empty DACL is rare enough
  (Windows almost never creates one) that locking the user out is the
  worse failure. A later `strict_acl` mount option could opt into
  fail-closed; it is a follow-up, not v1.
- **Anything unparseable** — bad revision, offsets outside the SD,
  truncated ACE/SID, unknown `security_id`, missing `$Secure`, `$SDS`
  read failure — falls back to today's behaviour and never fails the
  inode load. The parser is pure and bounds-checked on every read;
  a crafted SD must produce an error, never an out-of-bounds read
  (ASan + UBSan + the fuzz corpus cover this; see §5).

### 2.2 Precedence (unchanged except for the new step)

1. Symlink → `0777` (as today).
2. Per-file `$LXMOD` EA present → that mode wins (WSL files keep
   their exact mode; upstream 4d730a4dd78c).
3. **NEW: SD-derived mode** (this doc) — only when no `$LXMOD`.
4. Otherwise the mount masks (`0777 & ~fmask` / `~dmask`).
5. `FILE_ATTR_READONLY` still clears write bits on non-directories;
   read-only mounts still clear write bits (as today).

### 2.3 Lookup and caching

- Lookup is by `security_id` from `$SI`, in `$Secure:$SDS`.
  v1 does a linear scan of `$SDS` (typical volumes: a handful of
  distinct SDs; the stream is small) rather than walking the `$SII`
  B+ tree — less new index code, same result. If a volume's `$SDS`
  grows large enough for the scan to matter, the `$SII` walk is a
  follow-up; measure before optimising.
- Result is cached per volume, keyed by `security_id`, bounded
  (64 entries, FIFO eviction), storing the computed perm bits.
  Inode load then costs one cache hit per file after the first of
  each SD. SDs never change through this driver in v1, so no
  invalidation is needed in v1. The write path (§3) does not need
  invalidation either: it never mutates an existing SD, it mints a
  new SD with a new `security_id`, so every cached id's perm bits
  stay valid; the chmod'd inode reports via `$LXMOD`, which wins
  in `mode_of()` anyway.
- If the first `$SDS` copy fails validation, try the second copy at
  +0x40000 before giving up — Windows keeps both for exactly this.
- Computed once at inode load (one `ntfs_inode` flag + perm bits,
  same pattern as `HasLXMOD`), consumed by `mode_of()` on every
  getattr. Inode load is once per icache entry; getattr is hot.
  Never look the SD up per getattr.

## 3. Write path (v2)

`chmod` today writes the mode to the `$LXMOD` EA (WSL form) and
leaves the SD untouched — Windows still sees the old DACL. The v2
write path updates the DACL to match the new mode, in three steps:
§3.1 the DACL rewrite (pure function, landed round 37), §3.2 the
`$Secure` allocation, §3.3 the journal hook. One journaled
transaction per chmod; fail-open on corrupt/unknown SDs (the chmod
writes `$LXMOD` only, SD untouched).

### 3.1 DACL rewrite — `ntfs_sd_rewrite_dacl()` (landed round 37)

Pure function, no I/O, no globals — `core/ntfs/security.c`, tested
in `core/tests/test_sd.c` (including a sweep of all 512 modes for
files and directories, which pins the deny construction). It takes
an SD + a mode and returns a new SD whose DACL grants exactly that
mode when re-parsed by `ntfs_sd_dacl_mode()`:

- Validation mirrors the parser exactly (same order, same errors);
  any failure returns `-EINVAL` and the caller fails open.
- Owner/group SIDs and the SACL are preserved verbatim. Control
  flags are preserved except `SE_DACL_PRESENT` is set and
  `SE_DACL_DEFAULTED` is cleared (the new DACL is explicit); the
  DACL revision is preserved (2 or 4), a fresh DACL is revision 2.
  A SACL is present only when the bit is set and the offset is
  nonzero, and must fit the buffer, else `-EINVAL`.
- Kept, byte-identical and in order: ACEs for principals outside
  the interactive set (unknown/domain SIDs, SYSTEM, Administrators),
  audit/alarm/object ACEs (not access ACEs), and inherit-only ACEs
  (they do not affect this file, only children, so a chmod must not
  remove them).
- Dropped: ALLOW/DENY, non-inherit-only ACEs for the interactive
  principals (owner / Creator Owner, group / Creator Group,
  Everyone, Authenticated Users, Users, Interactive).
- New ACEs use specific rights only (`FILE_READ_DATA` /
  `FILE_WRITE_DATA|FILE_APPEND_DATA` / `FILE_EXECUTE`, plus
  `FILE_DELETE_CHILD` for write on directories) — no `GENERIC_*` —
  so the result round-trips exactly through `ntfs_mask_to_rwx()`.
  New ACEs are explicit (`flags` 0, non-inheriting; chmod is
  per-file), denies first (canonical order), then allows.
- The new ACEs, per class (SID = the file's owner/group SID, else
  Creator Owner / Creator Group; other is always Everyone):
  - owner ALLOW when owner rwx != 0; group ALLOW when group rwx
    != 0; other ALLOW when other rwx != 0.
  - The owner class is the union of the owner SID and the
    interactive principals, so an Everyone ALLOW also grants the
    owner: when other has bits the owner lacks, those bits are
    denied to the owner SID (`other & ~owner`).
  - The group class falls back to other when no group ACE was
    seen, so a zero group with nonzero other needs a DENY to the
    group SID (full mask, which also marks the group seen).
  - Mode 000 is a single DENY to Everyone (it zeroes owner and
    other through the deny, and the group through the other
    fallback). A NULL or empty DACL builds a fresh DACL from the
    SIDs on the same rules.
- Shared owner/group SID: mkntfs's default SDs (and many Windows
  SDs) carry the same SID as owner and group (Administrators,
  S-1-5-32-544). One ALLOW to that SID then grants BOTH the owner
  and the group class, so the two classes cannot be set
  independently through it: the group bits go to the shared SID,
  the owner-only bits (owner & ~group) go to Authenticated Users
  (which feeds the owner class only), and the excess ((group |
  other) & ~owner) is denied to the same interactive SID, which
  caps the owner without touching the group or other class. A zero
  group with nonzero other still needs the group marked seen, but
  a DENY to the shared SID would deny the owner too, so it goes to
  Creator Group instead (group class only). This is the exact
  inverse of the parser's class model; the sweep covers it with a
  second input shape (owner = group = Administrators, SYSTEM +
  Administrators read ACEs, as in the image's entries 256/257 —
  which is how the bug was found: rewriting 256 to 0600 came back
  0660 before this construction existed).
- Output is `kvmalloc`'d; the caller frees it with `kvfree()`
  (same convention as the `$SDS` lookup). A DACL near 64 KiB whose
  new size or ACE count would overflow the u16 header fields fails
  with `-EINVAL` instead of emitting a truncated size.

### 3.2 `$Secure` allocation — `ntfs_sd_chmod_alloc()` (landed round 37)

Allocate a new SD in `$SDS` (dedup by byte compare), update the
`$SDH`/`$SII` indexes, and set the file's `security_id` in `$SI`.
Hooked into `ntfs_setattr` (`core/vfs/api.c`): after the journal
finish/abort block, before `inode_unlock`, gated on
`(ia.ia_valid & ATTR_MODE) && !err`, return value ignored
(fail-open — the `$LXMOD` write already records the mode). Runs
after the transaction on purpose: the allocation is unjournaled
in commit C (the journal hook is §3.3, commit D) and must not run
inside the open transaction. The journal finish stages `$SI`
bytes 0..35 only, so the offset-52 write cannot be clobbered by
it.

- No input SD → fail open, mint nothing: a file with no `$SI`
  security_id (driver-created, v1.2 `$SI`) returns `-ENODATA`
  and the chmod is `$LXMOD`-only. No fresh SD is invented for a
  file that never had one — so the `$SI` v1.2→v3 growth
  (`ntfs_resident_attr_value_resize`) is NOT needed in commit C;
  it stays available for a later step if fresh SDs are ever
  minted for driver-created files.
- Hash: `ntfs_security_hash`, ported from the vendored ntfs-3g
  (`tools/.local/src/ntfs-3g-2026.7.7/libntfs-3g/security.c`:
  sum of LE32 words, `rol(hash, 3)` per word). Verified exactly
  against the image's entries 256 (`0xf80312f0`) and 257
  (`0x00b32451`); copy 2 at +0x40000 is byte-identical;
  `$SDS` data size `0x41000`, initialized size `0x400FC`
  (the earlier "data size `0x400FC`" was the initialized size).
- Dedup by a linear `$SDS` scan comparing SD bytes (the v1
  pattern); a hash collision falls back to the byte compare. A
  dedup hit heals copy 2 (`ntfs_sds_ensure_copy2`) and re-inserts
  the indexes, so a torn earlier attempt self-heals on retry.
- New id: max existing `security_id` + 1, floor
  `FIRST_SECURITY_ID` (`0x100`), max `0xFFFFFFFF` → `-ENOSPC`.
  Append at the end of copy 1 and copy 2 (+0x40000), 16-byte
  aligned; an entry never straddles a 256 KiB block boundary
  (pushed to the next even block); a fresh block is stuffed with
  256 KiB of zeros so `$SDS` is not sparse. `$SDS` writes use
  `ntfs_inode_attr_pwrite`, which grows the stream itself — no
  separate fallocate.
- `$SDH`/`$SII` inserts via `ntfs_index_ctx_get` +
  `ntfs_ie_add` with the ntfs-3g entry images, verified against
  the image's `$Secure` roots: `$SII` 40 bytes (`data_off` 20,
  key = `security_id`), `$SDH` 48 bytes (`data_off` 24, key =
  hash+`security_id`, `fill3 0x00490049` in the tail padding);
  payload 20 bytes (hash, securid, dataoffsl, dataoffsh,
  datasize); `$SDH` sorted by (hash, id), `$SII` by id; both
  roots resident, root-only on a fresh volume. Order: `$SDS`
  data first, then `$SII`, then `$SDH`; the file's `$SI`
  security_id is written last (pointer-last discipline).
- Three index-layer fixes this needed (all firsts for a
  non-directory index insert — upstream never inserted into one,
  so the latent gaps never fired there):
  - The context must be built on the `$INDEX_ROOT` attribute
    inode (`ntfs_attr_iget(..., AT_INDEX_ROOT, ...)`), not on
    `$Secure`'s base inode: `ntfs_ir_truncate()` grows the root
    via `ntfs_attr_truncate(idx_ni)`, which looks the attribute
    up by (type, name, name_len), and the base inode is a file
    inode (AT_DATA, unnamed) whose lookup misses. Directories
    work because their base inode IS the index inode.
  - `ntfs_index_ctx_get()` substituted the base inode for ANY
    inode with `nr_extents == -1`, which attribute inodes also
    carry; it now substitutes only when `NInoAttr` is clear.
    `ntfs_ir_lookup()` resolves an attribute inode to its base
    for the search context, so `actx->ntfs_ino` stays a base
    inode and `mark_mft_record_dirty()` does not trip its
    `WARN_ON(NInoAttr)`.
  - `COLLATION_NTOFS_SECURITY_HASH` (0x12, the `$SDH` rule) was
    rejected by `ntfs_is_collation_rule_supported()` and had no
    comparator: added, as the `NTOFS_ULONGS` element-wise
    comparison (the `$SDH` key is two le32s, hash then id).
    `COLLATION_NTOFS_SID` (0x11, `$Quota` `$O`) is deliberately
    still unsupported — no comparator exists for it.
  - A present key is looked up first and the insert skipped:
    `ntfs_ie_add()` reports a present key with `ntfs_error()`,
    and the errors=remount-ro policy would take the volume
    read-only for what is an expected retry, not corruption.
- Read-path fix found by the same work: `$SDS` copy 2 is
  byte-identical to copy 1, so its entries carry copy-1 offsets;
  `ntfs_sds_scan_copy()` now validates `hdr.offset` against
  `pos - base`, not `pos` (copy 2's first entry failed the old
  check, so a missing id came back `-EINVAL` instead of
  `-ENODATA`).
- Serialization: a per-volume mutex `vol->secure_alloc_lock`
  covers the whole scan→append→indexes sequence (two concurrent
  chmods must not scan the same max id and append over each
  other). The `$SI` update stays outside that lock (per-file;
  the chmod path already holds the file's inode_lock). The
  `$Secure` record's `mrec_lock` is held around the index
  lookup/insert, as directory callers do.
- Crash analysis: a crash mid-allocation can leave an orphaned
  `$SDS` entry or a partial index pair (harmless — the next
  chmod dedups the orphaned entry and retries the indexes); an
  `$SI` pointing at a missing entry fails open in the read path;
  `$LXMOD` already holds the new mode durably. `$SDS` writes use
  pwrite sync=false (consistent with the EA write); durability
  comes from commit D's journaling.
- Fail-open: no `$Secure` / no `$SDS` / lookup failure /
  malformed SD / `$SDS` full / index failure → chmod writes
  `$LXMOD` only, SD untouched. On any index failure the file's
  `$SI` is NOT set, so the orphaned `$SDS` entry is reused by
  the next chmod for the same mode.

### 3.3 Journal hook — `ntfs_journal_setattr_sd_alloc()` (landed round 37)

One transaction per chmod, joining the setattr class
(`core/vfs/journal.c`, `core/vfs/api.c`):

- `ntfs_setattr` calls `ntfs_journal_setattr_sd_alloc(st, ni, mode,
  is_dir)` after `ntfs_vfs_setattr` returns and before the finish
  block takes the file's `mrec_lock` — only when the setattr is
  journaled (`st != NULL`), the mode changed and `vfs_setattr`
  succeeded. When `st == NULL` the unjournaled
  `ntfs_sd_chmod_alloc` runs after the finish block, exactly as in
  commit C. The allocation does the same live writes as commit C
  (rewrite, `$SDS` append, `$SII`/`$SDH` inserts, `$SI` write),
  plus a `$SDS` snapshot taken BEFORE the live writes and a `$SDS`
  data flush (below), and records everything the finish needs to
  stage in the carrier (`sd_alloc_done`, `sd_old_id`, `sd_new_id`,
  `sd_hash`, `sd_sii_inserted`, `sd_sdh_inserted`, `sd_sds_snap`,
  `sd_sds_old_rl`/`sd_sds_old_count`, `secure_mft_no` — all
  initialised at begin; kmalloc does not zero).
- Staging runs in the finish, from the carrier — so no
  `secure_failed` flag is needed: a staging failure aborts the
  whole transaction like the truncate pattern, and the live writes
  stand (an orphaned `$SDS` entry, deduped on retry), never a
  half-staged transaction. A failure inside the allocation function
  itself fails open and returns 0 with nothing recorded, so the
  finish stages no `$Secure` records and the chmod's SD is left
  stale — commit C's outcome.
- `$SI` bytes 52..56 (`security_id` — the setattr class's 36-byte
  snapshot does not reach it): a 4-byte `UpdateResidentValue` via
  `ntfs_log_txn_update_resident`, the `create_si_flags` pattern
  (`journal.c`), verified against `st->si_attr_off` /
  `st->si_value_off` with value_length ≥ 56; staged only on change.
  No `$SI` v1→v3 growth: a file with no `$SI` security_id mints
  nothing (fail open, `$LXMOD` only) — the growth sketched in the
  plan was dropped, the `$SI` record is only touched when it
  already carries an id.
- `$SDS` delta (only when the append moved it): the snapshot is
  `$Secure`'s `$SDS` attribute (`snapshot_mft_attr` on `$Secure`'s
  mapped record, the xattr ADS pattern) plus the `$SDS` runlist
  copied from its attribute inode (the truncate pattern). At stage
  the live attribute is compared against the snapshot: a header
  change (flags, name or pairs offset) aborts with `-ENOENT` (the
  xattr rule); pairs → `UpdateMappingPairs`, then sizes →
  `SetNewAttributeSizes`, then the `$Bitmap` delta via
  `lcn_ranges_sub` on the decompressed runlists +
  `stage_bitmap_range_txn`. No `$FILE_NAME` part (`$Secure`'s dup
  sizes do not change — `$SDS` is not `$Secure`'s unnamed `$DATA`).
- `$SDH`/`$SII`: one `AddIndexEntryRoot` per entry ACTUALLY
  inserted — `ntfs_sd_index_insert_one` reports inserted vs
  already-present, because `AddIndexEntryRoot` inserts
  unconditionally and staging a present entry would duplicate it
  on replay. The entry is found by a linear walk of the
  `$INDEX_ROOT` (`find_secure_index_entry`, key bytes at offset 16,
  the `ntfs_journal_create_index` pattern). `-ENOENT` (block spill)
  aborts the `$Secure` half and the whole transaction with it.
  ORDER MATTERS: `$SDH` is staged before `$SII`. Inserting into
  `$SDH` grows its `$INDEX_ROOT`, which shifts the `$SII` attribute
  later in `$Secure`'s record (`$SII` moves 512 -> 560 on a fresh
  image), and the staged offsets are computed on the live record
  (after both inserts). The replay applies the records in log order
  to the disk record, so the `$SDH` record must be applied first,
  bringing the layout to the live state, before the `$SII` record
  (whose `record_off` is the shifted 560). Staged the other way
  round, the `$SII` record's `check_if_index_root` reads entry
  bytes as an attribute header and the analysis refuses the volume
  (`-EINVAL`, "AddIndexEntryRoot: inconsistent") — found by the
  crash sweep, cuts 9-16. The entry offsets WITHIN each attribute
  need no such care: an insertion point is always an entry boundary
  in the disk root, so `check_if_root_index` lands on it either
  way. General rule for any transaction that inserts into two
  roots in one record: stage the earlier attribute's insert first.
- Commit stamps `MR_LSN` into `$Secure`'s record too
  (`secure_mft_no`, the create txn's `reparse_mft_no` pattern):
  `AddIndexEntryRoot` is not idempotent, so the replay's per-record
  skip check needs the stamp. `$SDS` pairs/sizes are absolute
  values (idempotent) but the stamp covers them all.
- `$SDS` entry-bytes durability (Option A, flush-before-commit): no
  log record carries non-resident data — `LOP_UpdateNonresidentValue`
  (0x08) does carry it on replay, but no writer API exists for it
  and building one is out of scope for this commit. So
  `ntfs_sd_alloc_new(..., flush_data=true)` calls
  `filemap_write_and_wait_range` on the `$SDS` attribute inode's
  mapping over the written ranges after the writes, before the
  index inserts (only dirty folios are written, so the 256 KiB gap
  costs nothing; a flush failure fails the allocation, fail-open).
  Crash contract: commit ⇒ entry bytes durable ⇒ replayed state
  genuinely all-new; cut before the flush ⇒ commit never happens ⇒
  replay undoes to all-old. Cost: one synchronous writeback per
  chmod; no log-format change. Caveat: relies on pwrite-level
  ordering (the log `append()` is synchronous); on a real
  volatile-cache disk a `ntfs_bdev_flush` barrier between the
  `$SDS` writeback and the commit append would be needed for the
  same guarantee — same class as the compressed-write precedent,
  recorded as a known limitation.
- Lock order: `inode_lock` (held by `api.c`) → `log_txn_lock`
  (held by the setattr begin for the whole txn) →
  `secure_alloc_lock` → `$Secure` `mrec_lock` / file `mrec_lock`.
  The allocation takes `mrec_lock` while `log_txn_lock` is held —
  consistent with the setattr order. `secure_alloc_lock` nests
  inside `log_txn_lock`; nothing takes `log_txn_lock` while holding
  `secure_alloc_lock`. The stage takes `$Secure`'s `mrec_lock`
  nested (`NTFS_EXTEND_MUTEX_PARENT`, the create-reparse shape)
  while the finish holds the file's.
- Refactor shared by both paths: `ntfs_sd_chmod_prepare` (read id,
  lookup old SD, rewrite — the first half of the old alloc) and
  `ntfs_sd_alloc_new` (second half, now with `flush_data` and
  `inserted`/`hash` out-params). The unjournaled path calls them
  with `flush_data=false`.
- Known limitation, found while testing: the setattr EA stage
  aborts the whole transaction (`-ENOENT`) when the `$EA` value
  LENGTH changes. A chmod on a file whose `$EA` pair is
  present-but-empty (e.g. after the `$LXMOD` strip) grows the `$EA`
  value, so that chmod's transaction aborts and the SD allocation
  is unjournaled (commit-C outcome: the mode is still correct via
  `$LXMOD`, the SD is still allocated live, only the journaling is
  lost). The common cases commit: `$LXMOD` present (in-place
  update, same length) or the `$EA` pair absent (`CreateAttribute`
  ×2). The abort is the documented safe fallback, not a bug — but
  it means the journal hook does not cover the empty-`$EA`-pair
  case. (`test_sd_alloc` exercises that case through the
  unjournaled path; the journal test keeps `$LXMOD` for this
  reason.)
- Also observed while testing: a mode-only chmod stages no
  `$SI`-36 and no `$FILE_NAME` record — `stage_si_36` and
  `stage_filename_dup` skip identical values, and a mode-only chmod
  changes no times and the READONLY flag does not move.
- `$SDS` size note (resolves the commit-C open question): a fresh
  mkntfs `$SDS` has data_size 0x400FC (end of the last entry); the
  fixture's is 0x41000. The "driver reported 0x40178" seen in commit
  C was the INITIALIZED size after appending entry 258 (0x40100 +
  120), not data_size.
- Tests: `test_setattr_sd_alloc_journaled` (`core/tests/
  test_journal.c`) pins the record sequence — Open, `$SI`-52..56,
  `$SDS` `SetNewAttributeSizes` (0x400FC → 0x40178), `$SII` +
  `$SDH` `AddIndexEntryRoot` (keys le32 258 and le32 hash + le32
  258, both targeting `$Secure`'s record), `$EA`, Commit, Forget;
  replay 0 redone; remount mode 0600 with `ntfs_sd_mode(258)` ==
  0600 and 259 == `-ENODATA`; second replay no-op. The walk needs
  a sacrificial utimens first: the remount leaves the log writer
  uncheckpointed, so the first commit checkpoints and retires its
  own records from the walk. `sweep_setattr_sd_alloc_cut_points`
  (`core/tests/test_crash.c`, step 1) pins the crash contract per
  cut: after replay the outcome is all-old (mode 0644, `$SI` 256,
  SD 0440, no 258 anywhere) or all-new (mode 0600, `$SI` 258, SD
  0600, `$SII`/`$SDH` data offsets equal to the `$SDS` entry offset
  the scan finds), with `tools/mkfixtures/read_sdstate.py` reading
  the raw bytes off the unmounted image — the only check that
  catches a dangling index entry, which ntfsck would not flag.

Crash contract: before commit → old mode everywhere; after commit →
new mode everywhere (the `$LXMOD` write and the SD rewrite are ONE
transaction, when the transaction commits — see the empty-`$EA`-pair
limitation above). Second replay no-op.

Probe note (test-only, not a driver bug): the crash sweep's probe
mounts read-write to read the `$LXMOD` mode, but a crashed-then-
replayed volume is still marked dirty — the crash run's clean
unmount, which clears `VOLUME_IS_DIRTY`, never ran, and the replay
does not clear the flag — so the probe's mount legitimately falls
back to read-only (`NTFS_RO_DIRTY`) and `mode_of()` strips the
write bits on the cuts where the unmount's flag-clear write had not
yet landed. The sweep compares the mode with the write bits masked
out (0444 old, 0400 new), which still discriminates exactly. Whether
the replay (or the mount, after a successful replay) should clear
`VOLUME_IS_DIRTY` was a pre-existing mount/recovery question — it is
settled by round 53, decision D1 (docs/DIRTY-VOLUME-DESIGN.md §5):
replay does NOT clear the flag. A crashed volume stays read-only
until chkdsk or the explicit Mount R/W Anyway override (`CLEAR_DIRTY`),
because the flag can mean more than an unclean log (an unclean
unmount, a torn write the journal does not cover) and clearing it on
replay would silently paper over exactly the damage the flag exists
to report. The masked-mode comparison in the sweep stays as-is.

ACL-sets note: `CONFIG_NTFS_FS_POSIX_ACL` is not defined in this
port, so `ntfs_set_acl_ex` is compiled out and there is no live
ACL-sets path — the chmod path (`ntfs_setattr` →
`ntfs_vfs_setattr` → `ntfs_ea_set_wsl_inode`) IS the v2 write
path, and its `$EA` half is already journaled by the setattr
class. If POSIX ACLs are ever enabled, `ntfs_set_acl_ex`'s direct
`ntfs_set_ea` calls need the EA-class hook (begin outside
`ntfs_set_ea`, in the caller) — same pattern as the xattr handler.

Also out of v1: enabling `CONFIG_NTFS_FS_POSIX_ACL` (WSL interop,
separate decision), a `strict_acl` mount option, the `$SII` index
walk, and SID→uid/gid mapping (no canonical mapping exists for
domain SIDs; uid/gid stay the mount's under noowners).

## 4. What "done" looks like for v1

1. `docs/ACL-DESIGN.md` (this file) + `docs/GAPS.md` §2.2 updated.
2. `core/ntfs/security.c` (+ header): pure SD parser
   (`ntfs_sd_parse`, `ntfs_sd_dacl_mode`) — no I/O, no globals,
   every offset/length validated before use.
3. `$SDS` lookup + per-volume cache, hooked into inode load and
   consumed by `mode_of()`.
4. `core/tests/test_sd.c`: parser tests on synthetic SDs (typical
   Windows DACL, NULL DACL, empty DACL, deny ACEs, inherit-only,
   generic rights, object/audit ACEs skipped, truncated/malformed
   inputs at every boundary) — each failing without the code — plus
   an integration test on an mkntfs image (lookup by `security_id`,
   parse, derived mode pinned against the observed `$SDS` bytes).
5. Pre-push 9/9 green incl. ASan; branch pushes only (no CI on
   branch pushes — local pre-push is the validation, stated honestly
   in the commit messages).

## 5. Safety notes

- Read-only change: v1 writes nothing to disk. A bug can misreport
  a mode, never corrupt a volume. The fallback (today's behaviour)
  bounds every failure.
- The parser is on-disk input: every length/offset is validated
  against the buffer before dereference; no `memcpy` of
  attacker-controlled lengths. SD blobs are in the fuzz corpus as
  of round 207 (§5.2 done): `tools/fuzz/corpus/seed-sd.img` carries
  one file per SD shape the parser handles (typical, Everyone,
  NULL/empty DACL, deny ACEs, inherit-only, object/audit ACEs,
  generic rights, group/creator, shared owner/group SID, SACL, and
  two directories), built by `tools/fuzz/mkseeds.c` and pinned end
  to end by `tmp/probe_r207_sd.c` (26/26 driver modes match the
  parser's verdicts), so the fuzz walk parses every shape on every
  run and mutations of `$SDS` bytes have coverage signal.
- The mapping is fail-open by design (§2.1): it can only grant what
  Windows grants to a normal interactive user, never less than today
  except where the DACL clearly denies the interactive-user set.
  The one deliberate over-grant is the empty-DACL fallback, recorded
  above.
