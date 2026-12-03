# Upstream triage: Linux v7.1 -> v7.3 (ntfs)

Triage of every commit between the pinned v7.1 and v7.3 in
`fs/ntfs` (the "ntfsplus" driver; `fs/ntfs3` is the separate Paragon
driver and is NOT covered here — see the scope note below), as
recorded in GAPS.md §5.3. 124 commits in the drift diff, plus one
more recovered from a merge aggregate (see the quota note below) —
**125 items**.

> Pin moved to v7.3 on 2026-11-29 (round 38): the pristine copy is now
> `upstream/linux-v7.3/fs/ntfs/`, and the next drift run compares v7.3
> against the latest stable tag. All 125 rows below were adjudicated
> before the move; the `needs-work` items are design-first features queued
> for later rounds, not untriaged drift. Round 41 landed the first of
> them (`115446b06fb7`); 6 remain after round 49; `9badcfb91bc3` landed
> in round 75; `eb94f5a41a19` landed in round 77; `d9e00c457d4a` landed
> in round 78; 0 remain — the needs-work list is closed.

## Verdicts (final — 0 remaining)

- **ported** — the port's vendored code contained the same bug and the
  fix applies. 76 items, all landed on main (38 by doc creation
  2026-11-26, 22 more in 19 commits the same day, plus `115446b06fb7`
  in round 41, the WOF steps in rounds 42–49, `9badcfb91bc3` in round 75,
  `eb94f5a41a19` in round 77, `d9e00c457d4a` in round 78). The "Porting order" section below is the order they
  landed in. (The draft tally said 61 port / 13 already-covered; the
  table as created has 60 port-track / 14 already-covered — the table
  is authoritative. The header tallies here were stale (72/4) until
  round 78 corrected them to the true table counts: 76 ported,
  14 already-covered, 35 not-applicable, 0 needs-work, 125 rows.)
- **already-covered** — the port already contains the fix's substance,
  either via its own implementation or via an earlier gap fix. 14 items.
- **not-applicable** — Linux-only (VFS op signatures, `mnt_idmap`,
  folio/pagecache/bio/kmap APIs, merges, mechanical renames with no
  behaviour change, FITRIM with no FSKit path). 35 items.
- **needs-work** — a feature or a fix that needs a design first. 0 items
  (16 at doc creation; `115446b06fb7` landed in round 41, the WOF
  steps in rounds 42–49, `9badcfb91bc3` in round 75,
  `eb94f5a41a19` in round 77, `d9e00c457d4a` in round 78 — the list
  is closed).

## Scope note: `fs/ntfs3` is a different driver

The drift tool tracks `fs/ntfs` (ntfsplus) only. `fs/ntfs3` (Paragon)
is a separate driver in the same tree with its own ~80-commit stream
in v7.1..v7.3 — none of it is triaged here, and its fixes do not
apply verbatim (different codebase). One was cross-checked in round
40 and landed: `5b76487f94da` ("validate $SDH entry size in
ntfs_insert_security", 2026-09-21) is the same bug class as the fork's
$SDH insert (round 37) — and the fork WAS vulnerable, at a different
site: its $SDH insert walks entries in `ntfs_ie_lookup()` and hands
each entry's key to `ntfs_collate()`, which reads the whole key (8
bytes for $SDH) past a crafted entry shorter than its key. Fixed in
`core/ntfs/index.c` (`key_length + offsetof(struct index_entry, key)
> length` → `ntfs_error` + `-ERANGE`), with ported-fix test
`test_sdh_short_entry` (`test_links` 931 checks, 0 failures; 4
failures without the fix). See GAPS.md §5.3 (round 40) for the
fail-open / remount-ro interaction the fix exposed. The doc's
original "`fs/ntfs3` (renamed to `fs/ntfs` mid-range)" phrasing was
wrong and is corrected above: at v7.1 the path is already `fs/ntfs`,
and `fs/ntfs3` is still a live parallel driver at v7.3.

## Method

Each commit's patch was read from the GitHub API (fetched 2026-11-25
into `~/workspace/ttntfs-work/upstream-scratch/commits/`, one JSON per
commit) and checked against the port tree (`core/ntfs/` for the
vendored core, `core/vfs/` for the FSKit glue). A first pass matched
removed/added lines against the port files; every commit was then
classified by hand from the patch and the port code at the cited
lines. Line numbers are the port tree at `30dc2fda` (§1.2 design).

Coverage check: all 124 drift-diff commits appear exactly once below.
One extra item, `cbe287fd65f1`, is not in the 124: the quota removal
only exists in the `dbad5db3a0bb` merge aggregate — no individual
commit touching `fs/ntfs/quota.c` is in the drift list — so it was
fetched separately from torvalds/linux and triaged here.

## Porting order (the 76 ported items, in the order they landed, highest first)

1. **Crash/corruption, one-liners first.** `dc09bf79b76f` (index_root
   heap OOB write in `ntfs_ir_to_ib`), `0ab6dc1ac460` + `7ed0028126b5`
   + `9969d58a9b04` + `8d139e3635c8` + `acb1095fd2db` (five bugs in the
   one function `ntfs_new_attr_flags` — port as a single commit),
   `eb67671cd814` (compressed write punches old clusters before the
   new data lands), `9692b1b4fc00` (reparse-index failure swallowed,
   symlink creation falsely succeeds), `cbe287fd65f1` (quota removal;
   the port's rw-remount path currently always fails with -EROFS).
2. **Bounds/validation.** `19cac7902a8a` + `fea9e4488f38` (mapping-pairs
   decoder: start-LCN bound, then run-end bound — port together),
   `766062a82e1c` (empty mapping pairs), `323751a604e7` +
   `cc9d09fef784` (boot-sector validation: sectors_per_cluster,
   MFT LCNs), `81684340963d` (usa_ofs), `d97a36bae86a` (MFT refs),
   `a83e82b0ec3a` + `ffc755828de1` (non-resident attribute validation),
   `8bed376124ab` (runlist realloc), `c8504fc1245f` ($AttrDef walk),
   `b8d6c528e9d5` (resident attr in runlist map), `650a2751c9ae` (EA
   size), `5b6eedd7cc29` (index_block fixup).
3. **Error propagation.** `56cc42a7b387` (ntfs_attr_readall),
   `8efe00b098b5` + `ba1b61ddaa76` (error codes collapsed to -EIO /
   literal -1), `ada728801999` (-ERANGE), `1923eeffa63e` (folio
   errors), `3d3de2aee17d` (DT_UNKNOWN), `ea6a67ef6445` ($LX* xattrs),
   `0ebe8f625ab0` (attrlist on inactive superblock),
   `41e1cf4ec10d` (EA stream rewrite), `772e4c8f2555` (empty EA pair),
   `ac727d86fb84` (HasEA on failure), `60038154b40e` (ctime on
   failure), `4dc8f4ee2d46` (fallocate EINTR), `8c5dc7587fdd` (EINTR
   as corruption), `607a9478833d` (dio zero-range).
4. **Locking/races (glue + core).** `88496c4ac5a6` + `81fe702ff176`
   (stale runlist dereference), `9cc5761b8f28` + `67aded1da114` +
   `5c32f0b8d791` (invalidate_lock / size extension),
   `4e646ecd4475` (stale page cache on shrink), `5f2a22b36fe3` +
   `be9e89ccb8e5` (free-cluster accounting), `631946431ddc` (MFT
   record accounting), `0e4c83990541` (sync_fs clears dirty on
   errors — journal-adjacent, see JOURNAL-DESIGN.md),
   `4d730a4dd78c` (chmod mode over mount masks), `71feaa7686fb`
   (windows_names ordering), `eb94f5a41a19` (mrec_lock ABBA deadlock
   in rename, round 77), `f72df3a4c33b` (system files
   immutable), `06769b8f23b4` (hole runlist leak),
   `cf06dcd57284` (kmap leak in MFT writeback),
   `98716c9fce21` (decompress off-by-one), `b54559689a00`
   (initialized size / page state), `3e497af63725` (compress ctx
   ENOMEM), `523307b8516f` (RECALL_ON_OPEN dropped).
5. **Performance-only ports (lowest).** `33200693eb22` (reuse
   compression context), `8cd2bf1d7af9` (reuse output workspace),
   `5b676a77f3e4` (skip reads for full overwrites). `f2b2aeeaadce`
   (large pages) is listed here, not with the correctness items:
   the port hard-codes 4K pages while macOS on Apple Silicon uses
   16K pages, so it needs a page-size design decision first, not a
   straight port.
6. **Round 41.** `115446b06fb7` (native_symlink mount option) — the
   first needs-work item, landed after the doc's creation; see the
   master table row.
7. **Round 42.** WOF design — `docs/WOF-DESIGN.md`. The 9 WOF commits
   stay needs-work until their port steps land; the design's §4 is the
   port sequence (one commit per upstream commit, dependency order),
   and §5–§6 record the fork divergences (no reparse rename, fallback
   decode path first, `NTFS_WOF_COMPRESSION` build macro) and the
   crash-safety story. Current behaviour the design names: WOF files
   read as silent zeros today; the parse step converts that to a loud
   `-EOPNOTSUPP`, the `wof.c` step to correct data.
8. **Round 42 (continued).** WOF detection landed — the parse step
   (`760c9d271d40`) plus the config gate (`d38ce59d16d5`): `NI_WofCompressed`
   flag, `wof_reparse_data` + lenient parse (upstream's final `2bef615ebf28`
   state — validation checks only the payload size, the parse checks
   version/provider/format leniently), read refusal in `do_read` (the
   fork's resident/direct read paths bypass `ntfs_read_folio`, so the
   refusal lives there, with the folio hook as defence in depth) and
   write/size/fallocate/trim guards plus the `ea.c` flags guard
   (`ntfs_validate_fattr`, verbatim) and the `NTFS_WOF_COMPRESSION`
   build macro. New `core/tests/test_wof.c` (78 checks) +
   `tools/mkfixtures/patch_wof.py`; the read assertion is discriminating
   (guard removed → read returns 8192 zeros). Tally now: 63 ported,
   14 already-covered, 35 not-applicable, 13 needs-work.
9. **Round 43.** WOF `lib/` landed — the `f39cd3f7fcaf` step
   (design §4 step 1): the 5 files verbatim from the upstream patch
   (`decompress_common.{c,h}`, `lib.h`, `lzx_decompress.c`,
   `xpress_decompress.c`) — not the pristine v7.3 versions, which
   already contain the step-3 ops tables + `ntfs_codec.h` include
   (`7ddb3fef3532`). Adaptations: `kmalloc_obj` →
   `kmalloc(sizeof(struct ...))` (no fork shim, per design); 3 new
   platform shims (`linux/array_size.h` → `kernel.h`, `linux/bits.h`
   → `bitops.h`, `linux/unaligned.h` → `asm/byteorder.h` — the
   symbols already existed, only the include-path spellings were
   missing). Build: `core/CMakeLists.txt` globs `ntfs/lib/*.c` into
   `ntfscore`. Test: new `test_wof_lib` group in
   `core/tests/test_wof.c` (10 checks) — hand-crafted XPRESS
   2-symbol Huffman stream decodes to `A`s/`BAAA`, hand-packed LZX
   uncompressed block decodes to `Hello, WOF lib!`, truncated inputs
   rejected; negative control: without `lib/` the test does not
   compile (missing `lib.h`). No encoder exists, so no round-trip;
   real compressed-chunk coverage is design §7 T2 with the `wof.c`
   step. Tally now: 64 ported, 14 already-covered, 35
   not-applicable, 12 needs-work.
10. **Round 44.** WOF codec interface landed — the `f2240a2ff4db` step
    (design §4 step 2): `core/ntfs/ntfs_codec.h` from the upstream patch
    (46 lines), the one adaptation design D5
    (`CONFIG_NTFS_FS_WOF_COMPRESSION` → `NTFS_WOF_COMPRESSION`, so the
    enum carries all five codecs in the fork build). No users yet. Test:
    new `test_wof_codec` group in `core/tests/test_wof.c` (11 checks) —
    enum values and a dummy ops table with exactly the declared
    signatures, called through the table; negative control: without the
    header the test does not compile. Tally now: 65 ported, 14
    already-covered, 35 not-applicable, 11 needs-work.
11. **Round 45.** WOF codec ops landed — the `7ddb3fef3532` step
    (design §4 step 3): the 4 ops tables
    (`ntfs_lzx32k_codec_ops`, `ntfs_xpress{4k,8k,16k}_codec_ops`)
    appended to `lib/lzx_decompress.c` / `lib/xpress_decompress.c`
    plus the 4 externs in `ntfs_codec.h`, the fork's first users of
    the codec interface. Adaptations: `CONFIG_NTFS_FS_WOF_COMPRESSION`
    → `NTFS_WOF_COMPRESSION` (design D5); ops tables wrapped in
    `#ifdef NTFS_WOF_COMPRESSION` per design §4 step 3 (upstream
    leaves them unguarded — the fork globs `lib/*.c`
    unconditionally). The `ntfs_lznt1_codec_ops` extern is not added
    here: it arrives with the LZNT1 step (`c34e33a60fc7`). Test: new
    `test_wof_codec_ops` group in `core/tests/test_wof.c` (51
    checks) — id/name/shape of all 4 tables, `scratch_size`
    chunk-size-independent and nonzero, decode through the tables of
    the same hand-crafted streams `test_wof_lib` decodes directly,
    truncated inputs rejected; negative control: the 4 symbols are
    defined in the new objects and absent from the pre-commit blobs
    on main. Tally now: 66 ported, 14 already-covered, 35
    not-applicable, 10 needs-work.
12. **Round 46.** LZNT1 codec ops landed — the `c34e33a60fc7` step:
    `ntfs_lznt1_codec_ops` binds the fork's existing live compression
    code (`ntfs_decompress()` / `ntfs_compress_block()`) behind the ops
    interface. Test: new `test_wof_codec_ops_lznt1` group (6 checks);
    `test_compress` unchanged 775/0; `test_wof` 78/0. Tally now: 67
    ported, 14 already-covered, 35 not-applicable, 9 needs-work.
13. **Round 47.** WOF non-resident decompression landed — the
    `2bef615ebf28` step (design §4 step 6): new `core/ntfs/wof.c`
    (fallback decode only, design D4), read-path routing in
    `core/vfs/aops.c` + `core/vfs/api.c`, teardown in `core/ntfs/super.c`.
    The round-42 hunks already matched upstream's final state and were
    not re-ported. Test: new `test_wof_decompress` group (4336 checks)
    — hand-built XPRESS/LZX streams decoded end-to-end through `wof.c`,
    fixture built by `patch_wof.py` `add_wof_stream`; `test_wof`
    4492/0. Tally now: 68 ported, 14 already-covered, 35
    not-applicable, 8 needs-work.
14. **Round 48.** WOF resident decompression landed — the
    `a7b842f182d1` step (design §4 step 7): the three upstream sites
    in `core/ntfs/wof.c` (resident branches in
    `parse_wof_chunk_table()` and `ntfs_read_wof_chunk()`, `decomp_size`
    bound, caller refusal removed). Test: new `test_wof_resident`
    group — stored 100-byte, XPRESS/LZX 512-byte single-chunk files
    read back exactly, oversized resident chunk reads `-EINVAL`,
    fixture built by `patch_wof.py` `add_wof_stream_resident`
    (8-aligned value offset); `test_wof` 8645/0, discrimination
    verified (13 failures with the round-47 `wof.c`). Tally now: 69
    ported, 14 already-covered, 35 not-applicable, 7 needs-work.
15. **Round 49.** WOF lock rework landed — the `41a52ba4a5fe` step
    (design §4 step 8, the last WOF step): the workspace no longer
    carries `input`/`input_size`; `ntfs_read_wof_compressed_block()`
    allocates a per-call input buffer via `kvmalloc`, parses the
    chunk table and reads each chunk outside the workspace mutex,
    and decompresses via the new `ntfs_wof_decompress_chunk()`
    helper (fallback decode only, design D4 — no `try_direct`),
    which takes the lock. Test: new `test_wof_concurrent` group
    (42 checks) — two threads read two 1 MiB XPRESS4K files
    (all-'A' vs all-'B' plaintext) on one volume in 3 fresh-mount
    rounds, so every read decompresses cold; `test_wof` 8687/0.
    Discrimination verified: the hybrid control (lock-per-chunk
    with the shared `ws->input` restored) fails 3/3 with data
    mismatches, and the race also leaves the volume dirty so the
    next mount is refused; the pre-rework round-48 `wof.c` passes
    3/3 (serialized, but correct). Tally now: 70 ported, 14
    already-covered, 35 not-applicable, 6 needs-work.
16. **Round 50.** Runlist locking landed — the `91709ba5d6d7`
    step. Design first (`docs/RUNLIST-LOCKING-DESIGN.md`, commit
    1): §2 audits every `ntfs_attr_update_mapping_pairs()` call
    site for whether `ni`'s runlist write lock is held (the bug:
    shrink holds none), §3 records the locking model (R1–R6),
    §5 the crash-safety story (no on-disk protocol change, the
    `-ENOSPC` deferral is fail-closed), §6 the test plan.
    Code (commit 2, design §4 port sequence): shrink takes the
    runlist write lock around free + truncate + mapping-pairs
    update and again around the resident conversion; `_locked`
    plumbing with `locked_ni` / `defer_attrlist` for
    `ntfs_attr_update_mapping_pairs()`, `ntfs_attrlist_update()`,
    `ntfs_attr_expand()` and `ntfs_attr_truncate_i()`; the
    map-cluster rollback calls become `_locked`, completing the
    U20 backport; the port-only `punch_clusters()` site gets
    `_locked`; no repack (the `ntfs_attrlist_repack()` hunks do
    not port). Fork divergences kept: the `AT_ATTRIBUTE_LIST`
    branch keeps its errno-preserving shape (free-space failure
    -ENOSPC, attrlist-update failure -EIO), the expand rollback
    defers (failure logged, not fatal), the truncate-to-0
    fallback calls plain `ntfs_attr_truncate`. Test: new
    `test_attrlist_update_locked_guard` (deterministic: the hook
    returns -ENOSPC with the guard, 0 without it) plus structural
    `test_shrink_expand_concurrent` (10 truncate down/up rounds
    against a concurrent reader; passes 3/3 on the pre-patch
    shrink too, so it is structural — the deterministic proof is
    the guard test); `test_alloc` 135 checks, 0 failures. Tally
    now: 71 ported, 14 already-covered, 35 not-applicable, 5
    needs-work.
17. **Round 51.** $MFT/$ATTRIBUTE LIST repack landed — the
    `b1d732e62a5b` step. Design first (`docs/MFT-REPACK-DESIGN.md`):
    new function, contiguous-reserve allocation, buffered $MFT-list
    rewrite with rollback. Code: `ntfs_attrlist_repack()` (pread
    into a buffer; single contiguous run via `ntfs_cluster_alloc`
    with `is_extension=true`, `is_contig=true`; runlist swap under
    the write lock; sync pwrite; rebuild mapping pairs; free old
    runs on success, restore on failure);
    `ntfs_attrlist_update_locked()` reworked (repack+retry on
    -ENOSPC, reserve preallocating to NTFS_MAX_ATTR_LIST_SIZE
    256 KiB); `i_size_write` moved to right after the truncate,
    before the reserve. Journal prerequisite in the same round: all
    seven journal-begin sites now `ntfs_warning()` not
    `ntfs_error()` (once $MFT grows its first extent, $BITMAP moves
    out of record 0 and the snapshot `find_attr()` fails -ENOENT).
    Test: `test_attrlist_repack`, `test_attrlist_repack_write_fail`,
    `test_mft_extent_stays_writable`; `test_alloc` 280 checks,
    0 failures. Tally now: 72 ported, 14 already-covered, 35
    not-applicable, 4 needs-work.
18. **Round 52.** Dynamic MFT tail reservation landed — the
    `6d8c197c9992` step. Design first
    (`docs/MFT-TAIL-RESERVE-DESIGN.md`): first-normal-record floor
    64 -> 24, record-400 give-up replaced by the per-allocation
    `mft_data_vcn` ceiling, in-memory tail reserve (up to 4
    records) created on bitmap-scan seeding and on tail init,
    skipped by normal allocation, consumed by $MFT metadata
    allocation, rewound on free/undo; bootstrap fallback 15/12/13/14
    via `mft_reserved_is_free()`. Code: `mft_bitmap_alloc_free_rec()`
    (renamed), `ntfs_mft_record_alloc()` gains `mft_data_vcn`,
    `ntfs_mft_record_free()` keeps records 12-15 reserved when freed
    as $MFT extents, two-record minimum in
    `ntfs_mft_data_extend_allocation_nolock()`. Test:
    `test_mft_tail_reserve`, `test_mft_reserve_consume`,
    `test_mft_first_normal_record_24`,
    `test_mft_extent_below_vcn`; `test_alloc` 464 checks,
    0 failures. Test fallout of the new allocation shape: journal
    sync counts move (create 19 -> 20 in 26 tests; symlink 3 -> 2;
    `cwrite_convert` 20 -> 18); the links usa_ofs test is now
    dynamic (triple search + fill-until-target); the faults reuse
    image moves 4 MB -> 6 MB (Finding-28 probe needs the total off
    a multiple of 8). Tally now: 73 ported, 14 already-covered, 35
    not-applicable, 3 needs-work.

## Needs-work (0)

Features and design-first items, in rough size order:

- **WOF (Windows Overlay Filter) — complete, all 9 commits landed.**
  `41a52ba4a5fe` (chunk reads outside the lock) LANDED in round 49
  — see the master table row. (Was: the parse step
  (`760c9d271d40`) and config gate (`d38ce59d16d5`) landed in round
  42 (see the master table), the `lib/` decompressors
  (`f39cd3f7fcaf`) in round 43, the codec interface
  (`f2240a2ff4db`) in round 44, the codec ops (`7ddb3fef3532`) in
  round 45, the LZNT1 codec ops (`c34e33a60fc7`) in round 46, the
  non-resident decompression (`2bef615ebf28`, new `wof.c`) in round
  47, and the resident decompression (`a7b842f182d1`) in round 48;
  WOF files are now detected and decoded, not refused. Design:
  `docs/WOF-DESIGN.md` (round 42) — port sequence §4, one commit
  per upstream commit; no WOF row remains needs-work.)
- **Runlist locking — `91709ba5d6d7`.** LANDED in round 50 — see
  the master table row. (Was: no `_locked` plumbing exists in the
  port at all. Design question: how `locked_ni` / `defer_attrlist`
  threads through the FSKit-vfs write paths, since the upstream
  `ntfs_write_cb` / `ntfs_trim_prealloc` callers live in the port's
  `core/vfs/` glue, not core. Answered in
  `docs/RUNLIST-LOCKING-DESIGN.md` §3: `locked_ni` never crosses
  the vfs/core boundary as a parameter — the vfs callers pass
  their own `ni`.)
- **$MFT/$ATTRIBUTE LIST repack — `b1d732e62a5b`.** LANDED in round 51
  — see the master table row. (Was: design landed in round 51
  (`docs/MFT-REPACK-DESIGN.md`): new function, contiguous-reserve
  allocation, and a buffered $MFT-list rewrite with rollback.)
- **Dynamic MFT tail reservation — `6d8c197c9992`.** LANDED in round 52
  — see the master table row. (Was: 334-line mft.c refactor
  (RESERVED 64 / record-400 cap replaced by an in-memory tail
  reserve). Land `631946431ddc` (MFT accounting) before or with it
  — they touch the same allocator.)
- **Index root relocation — `9badcfb91bc3`.** LANDED in round 75
  — see the master table row. (Was: design question is whether the
  port wants index roots in extent records at all.)
- **Native-symlink mount option — `115446b06fb7`.** LANDED in round
  41 — see the master table row. (Was: the port already decodes and
  creates native symlinks via its own implementation; only the
  `native_symlink=` option was missing.)
- **mrec_lock ABBA in rename — `eb94f5a41a19`.** LANDED in round 77
  — see the master table row. (Was: both sides of the ABBA exist
  in the port; needs the upstream reordering designed in (rename:
  old inode -> old dir -> target inode -> target dir; fsync:
  child -> parent).)
- **Resident iomap reads under mrec_lock — `d9e00c457d4a`.** LANDED
  in round 78 — see the master table row. (Was: the port has the
  equivalent unprotected resident-read path; needs design for how
  long to hold the lock in the folio-based read (write side uses
  trylock).)

## Already-covered (13) — worth knowing

- **Native Windows symlinks are already implemented independently.**
  `2b58f93a1313` (absolute paths), `517cd625ad79` (relative paths)
  and `d8f1df2e133f` (creation) are all covered by the port's own
  `ntfs_make_symlink()` / `ntfs_reparse_set_win_symlink()` — the
  port diverged from upstream here before 7.2, and its decoder
  handles absolute and relative targets plus mount-point reparse
  points. `121dedb3b666` and `05a5ff86a7f1` are covered the same
  way. The mount option (`115446b06fb7`) landed in round 41.
- **`229e8188307b`** ($MFTMirr write offset) — already fixed in the
  port with a PORT comment (UPSTREAM-BUGS finding 15).
- **`a79899ca38af`** (record-size UB) — the §5.2 bound caps the
  shift at 16, so the sign-bit UB is unreachable.
- **`6faa235a649e`** (bi_sector) — the port already fixed this at
  the source with a PORT comment noting upstream was wrong.
- **`0c32a42fd96a` / `d7aa04984f12` / `fc440366c470`** (inode-init
  failures) — the port's `ntfs_iget()` already unhashes, returns
  `ERR_PTR(err)` and drops failed inodes.

## Not-applicable (35) — why

- 11× `mnt_idmap` VFS churn (`03a56ee3418b`, `16d90b57d843`,
  `566707035a6e`, `59ffddf0fbeb`, `6bd532e33875`, `737362c7012a`,
  `7d0db72041b7`, `8ee61322bb53`, `c3150ded7bc0`, `e2f0d6d4569d`,
  `eb50cbe14ff9`): `const mnt_idmap*` signature changes. FSKit has
  no idmapped mounts; the port has no `mnt_idmap`.
- 6× merge commits (`1c3e8cef79ea`, `9ea8d6197d9f`, `ab5ed08f2d83`,
  `61c03dfde854`, `bfda5a01aa99`, `dbad5db3a0bb`): containers.
- VFS/iomap/bio/mm-only: `b2f1e6301efa`, `a380b9693c7a`,
  `044472d5ee7d`, `7a7bf7551624`, `0fecc393f206`, `77dc384207d5`.
- Mechanical, no behaviour change: `3a2c4d55e32a` (kmalloc_obj),
  `34d22551add7` / `eec908b5c0d3` (kmemdup), `5e150dc65d87`
  (NULL checks), `7266767f67e0` (WSL cleanup), `f98d80d51777`
  (inline), `a3976da121ae` / `f6ce4cbcc53c` (folio index),
  `8a81803f8750` (zero_user_segment), `6e03fbd5f772` (kmap — the
  port shims it), `a8a4681f2bfc` (bio per write unit).
- `03c6ecc4b4b1` (FITRIM): no FSKit path for TRIM (GAPS.md §2.3).

## Master table

| SHA | Subject | Verdict | Reason | Port evidence |
|---|---|---|---|---|
| `03a56ee3418b` | fs: port ->get_acl() to pass const mnt_idmap | **not-applicable** | Linux VFS idmapped-mount churn: const mnt_idmap* signature change; FSKit has no idmapped mounts, port has no mnt_idmap | core/ntfs/ea.c, ea.h (1-line signature change) |
| `03c6ecc4b4b1` | ntfs: fix FITRIM range alignment | **not-applicable** | Pre-fix code exists but FITRIM has no FSKit path - ntfs_trim_fs has no caller in the port | core/ntfs/bitmap.c:67,76-80; no caller in core/ |
| `044472d5ee7d` | iomap: consolidate bio submission | **not-applicable** | iomap bio-submission consolidation; aops.c/inode.c only, no port equivalent | Linux iomap/bio only |
| `05a5ff86a7f1` | ntfs: fix incorrect size of symbolic link | **already-covered** | Symlink size already set from target: dir-record branch sets i_size = strlen(ni->target), and getattr sizes via link_target() | core/vfs/inode.c:1041; core/vfs/api.c:229 |
| `06769b8f23b4` | ntfs: fix hole runlist memory leak in insert range error path | **ported** | Ported 2026-11-26: one line, `kfree(hole_rl)` added to the map_whole_runlist error path in ntfs_non_resident_attr_insert_range() (core/ntfs/attrib.c), matching the later paths that already free it. No new test, honestly: the function has zero callers in the port — upstream's caller is ntfs_insert_range() (FALLOC_FL_INSERT_RANGE) in fs/ntfs/file.c, which the port never ported (its fallocate is ntfs_attr_fallocate, no insert-range path) — so the leak is unreachable here, and the error path needs map_whole_runlist to fail on internal runlist state tests cannot construct. Ported for upstream fidelity, same precedent as 71feaa7686fb. | core/ntfs/attrib.c:5271-5274 vs :5276,5284 |
| `0ab6dc1ac460` | ntfs: move attribute payload before shrinking its record | **ported** | Ported 2026-11-25 (with 7ed0028126b5, 9969d58a9b04, 8d139e3635c8, acb1095fd2db, one commit): payload moved before the shrink; regression test test_attr_flags (core/tests/test_compress.c) - the shrink/re-enable case fails without the fix (lookup -95 after remount, ntfsck exit 4). | core/ntfs/ea.c:719; no old_arec_size/memmove in ntfs_new_attr_flags |
| `0c32a42fd96a` | ntfs: unhash failed inode reads | **already-covered** | Port's ntfs_iget() already calls remove_inode_hash(vi) on the init-failure path before dropping the inode | core/vfs/inode.c:181 |
| `0e4c83990541` | ntfs: do not mark the volume clean in sync_fs when errors were recorded | **ported** | Ported 2026-11-26: ntfs_sync_fs() (core/ntfs/super.c) now clears VOLUME_IS_DIRTY only when !NVolErrors(vol), matching put_super and the remount path. Discriminating test: test_write_fail_midtransfer() in core/tests/test_faults.c now ends with check_torn_volume_left_dirty() instead of check_image(). The torn transfer is the $Volume record write (fault writes the first 512 bytes, new USN, and fails on the second half), so $MFT record 3 is left with mismatched sector USNs; before the fix the sync rewrote the record while clearing the dirty bit, repairing the tear and hiding the error, so ntfsck called the image clean. With the fix the volume stays dirty with the torn record visible (asserted three ways: dirty bit still set on disk, torn USA, ntfsck reporting record 3); all three fail without the fix. Note: the upstream reproducer (a $MFTMirr mismatch leaving a read-write mount with errors set) is NOT the route used -- it is unreachable in this port, because the glue forces errors=remount-ro on every mount (core/vfs/super_glue.c:146), ntfs_glue_make_rw() refuses RW whenever NVolErrors is set, and a mirror-mismatch mount fails with -EROFS (verified empirically with a python patcher that flips one byte in the mirror's copy of record 1; patcher deleted). | core/ntfs/super.c:2026 |
| `0ebe8f625ab0` | ntfs: fail attrlist updates when the superblock is inactive | **ported** | Ported 2026-11-26, verbatim upstream: SB_ACTIVE guard at the top of ntfs_attrlist_update() (core/ntfs/attrlist.c), returns -EIO. New test test_attrlist_update_inactive_sb (core/tests/test_links.c): grows a list by hard-linking to overflow the 1024-byte base record, active update 0, inactive -EIO, restored 0; 525 checks, 0 failures with the fix, 1 failure without. Test hooks ntfs_attrlist_update_vfs()/ntfs_attrlist_need_vfs() in attrlist.c (test TU cannot include inode.h). | core/ntfs/attrlist.c:70-90 |
| `0fecc393f206` | ntfs: take invalidate_lock in ntfs_filemap_page_mkwrite() | **not-applicable** | Port has no page_mkwrite handler at all (no Linux mmap fault path in the FSKit glue) | n/a - no page_mkwrite in core/vfs/file.c |
| `115446b06fb7` | ntfs: add native_symlink mount option | **ported** (round 41) | Ported: `NV_NativeSymlinkRel` + bit ops (core/ntfs/volume.h), `native_symlink=raw\|rel` enum option + parse case (core/ntfs/super.c), `NTFS_MOUNT_NATIVE_SYMLINK_RAW` bit 12 + glue apply (core/include/ntfscore.h, core/vfs/super_glue.c), `link_target()` gates the `../` prefix on the flag (core/vfs/api.c). New test `test_native_symlink_option` (core/tests/test_links.c): depth-1 absolute junction reads `../sub` under rel and `sub` under raw, relative link unchanged in both; test_links 963 checks, 0 failures (was 931); negative control (gate reverted) fails exactly on the raw readlink. PORT: default is rel, not upstream's raw — upstream's raw default is motivated by bind-mounted subtrees, which the FSKit whole-volume mount model does not have, and raw-by-default would silently change every absolute link's readlink result (the port's decode strips the drive letter, so port-raw returns a bare relative-looking target that resolves against the link's parent). Upstream's `ntfs_show_options` hunk has no port equivalent (the port's show_options is a stub — no /proc/mounts). The `ntfs_readlink` no-`ni->target` fallback path already returns the target without the `../` prefix (pre-existing quirk, out of upstream scope — upstream has no such fallback); left as-is. | core/ntfs/volume.h, core/ntfs/super.c, core/include/ntfscore.h, core/vfs/super_glue.c, core/vfs/api.c:740 |
| `121dedb3b666` | ntfs: simplify ntfs_reparse_set_native_symlink() | **already-covered** | Port's equivalent writer never had the strlen loop; / to \ is done inline in the copy loop | core/ntfs/reparse.c:827 |
| `16d90b57d843` | fs: port xattr to const mnt_idmap | **not-applicable** | Linux VFS idmapped-mount churn: const mnt_idmap* signature change on xattr handlers | core/ntfs/ea.c |
| `1923eeffa63e` | ntfs: propagate folio errors | **ported** | Pre-fix line verbatim in the FGP_CREAT branch: __filemap_get_folio() failure is replaced with -ENOMEM instead of PTR_ERR(folio) (the adjacent partial-page branch already propagates correctly). Ported 2026-11-26 (one line, verbatim): ret = PTR_ERR(folio) in core/vfs/inode.c. The failure itself is not triggerable through the public API (no allocation-failure hook; only -EINVAL from a destroyed mapping, unreachable for a live attribute inode), so the propagation is proven by the verbatim diff per the round-8 precedent; new test test_folio_fullpage_write (core/tests/test_links.c) proves the FGP_CREAT branch is exercised (page-sized EA append to a non-resident $EA, same-mount + remount gets byte-exact), 501 checks 0 failures. Plain ctest 15/15, UBSan 15/15, fixtures 265/0/0. Writing that test exposed a second fork-found bug (GAPS.md §5.3): a page-sized write at an unaligned offset misplaces the data (offset assumed 0); fix follows. | core/vfs/inode.c:3631 |
| `19cac7902a8a` | ntfs: bound the free-cluster bitmap scan to the volume | **ported** | i_size unclamped to $Bitmap size, and mapping-pairs decoder has no lcn >= nr_clusters check at all. Ported 2026-11-26 (with fea9e4488f38, one commit): lcnalloc.c clamps i_size to min($Bitmap size, (nr_clusters+7)>>3); runlist.c rejects lcn >= nr_clusters at decode; regression test test_mapping_pairs_bounds (core/tests/test_compress.c) + tools/mkfixtures/patch_oob_run.py - both modes fail without the fix (reads return marker bytes past the volume end), -EIO with it. | core/ntfs/lcnalloc.c:301; core/ntfs/runlist.c:879-894 (no nr_clusters in file) |
| `1c3e8cef79ea` | Merge tag 'vfs-7.3-rc1.misc' of git://git.kernel.org/pub/scm/linux/kernel/git/vfs/vfs | **not-applicable** | Merge commit (vfs-7.3-rc1.misc); contents are the individual commits in this table | container |
| `229e8188307b` | ntfs: fix $MFTMirr write offset when it spans multiple folios | **already-covered** | Port already adds (folio->index << PAGE_SHIFT) to the mirror base; no cluster_size_mask truncation | core/ntfs/mft.c:512-513 (+ PORT comment, UPSTREAM-BUGS finding 15) |
| `2b58f93a1313` | ntfs: support following Windows native symlink with absolute paths | **already-covered** | Port's own decoder handles IO_REPARSE_TAG_SYMLINK/MOUNT_POINT absolute targets (prefix/drive-letter stripping) and link_target() rewrites them volume-relative | core/ntfs/reparse.c:194; core/vfs/api.c:624 |
| `2bd734ee2cc8` | ntfs: punch all-zero compressed blocks | **already-covered** | Port already punches the block when allocated, via its own cb_is_allocated guard (upstream punches unconditionally) | core/ntfs/compress.c:1418-1432 |
| `2bef615ebf28` | ntfs: add non-resident WOF decompression | **ported** (round 47) | New `core/ntfs/wof.c` (fallback decode only, design D4 — no direct folio decode; guard after includes so `NTFS_WOF_COMPRESSION` is visible), routing in `core/vfs/aops.c` (`ntfs_read_folio`, WOF branch before `NInoCompressed`) and `core/vfs/api.c` (`do_read` via `cached_read`, replacing the round-42 refusal), teardown in `core/ntfs/super.c` (`ntfs_wof_free_workspaces()`). The round-42 hunks (reparse lenient parse, `ea.c` fattr, `attrib.c` sparse carve-out, `file.c`/`api.c`/`inode.c` guards) already matched upstream's final state and were not re-ported. Test: new `test_wof_decompress` group (4336 checks) — hand-built XPRESS/LZX verbatim streams decoded end-to-end through `wof.c` (15 good cases incl. multi-chunk, short tail, whole-file + partial + write-refusal; 6 corrupt cases expecting `-EINVAL`), fixture built by `patch_wof.py` `add_wof_stream` (named `WofCompressedData` stream + sparse-hole unnamed `$DATA`, `mp_ofs` 72 / `compressed_size` 0 so ntfsck passes); `test_wof` 4492/0. LZX builder note: the maincode is 496 symbols (256 + 30x8), not 512 — the second half is 240 symbols. | core/ntfs/wof.c; core/ntfs/ntfs.h; core/vfs/aops.c; core/vfs/api.c; core/ntfs/super.c; core/tests/test_wof.c; tools/mkfixtures/patch_wof.py |
| `323751a604e7` | ntfs: reject invalid sectors_per_cluster in the boot sector | **ported** | Ported 2026-11-26 (with cc9d09fef784): old range test replaced with upstream's is_power_of_2 check in is_boot_sector_ntfs() (core/ntfs/super.c). New counting-bdev test test_boot_sector_spc_refused_early (core/tests/test_mount.c): spc=3 and spc=5 refused with zero reads past sector 0; without the fix the mount still fails (-EINVAL) but only after reading $MFT record 0 at offset 2048 (past0=1, maxoff=2048). | core/ntfs/super.c:528-529 |
| `33200693eb22` | ntfs: reuse the compression context during writes | **ported** | Ported 2026-11-26: ntfs_compress_block() takes the context as a parameter instead of kvzalloc/kvfree per 4 KiB sub-block; ntfs_write_cb() takes and passes it; ntfs_compress_write() allocates one context per write request and frees it in out:. Port adaptations: the port has no kvzalloc_obj, so the plain kvzalloc(sizeof(struct compress_context), GFP_NOFS) the old code used is kept, once per request; the port's ntfs_write_cb has no page_offset parameter, so ctx is its 5th argument. Measured on this VM (scratch 256 MiB image, 16 MiB compressible write, 5 reps each, same box): old median 216 ms (212/216/319/396/188), new median 92 ms (137/90/91/115/92) — ~2.4x faster, ranges do not overlap (new max 137 < old min 188). Correctness: the context's hash chains are reset per sub-block exactly as before (the memset in ntfs_compress_block is untouched); plain/UBSan/ASan ctest 15/15 each and fixtures 265/0/0 confirm no behaviour change, and the benchmark's remount read-back verifies byte-exact data. | core/ntfs/compress.c:1097,1115 |
| `34d22551add7` | ntfs: dir: use kmemdup() instead of kmalloc() and memcpy() | **not-applicable** | Mechanical kmalloc+memcpy to kmemdup, no behaviour change; port's readdir has no such pair | n/a |
| `3a2c4d55e32a` | treewide: refresh kmalloc_obj() conversions | **not-applicable** | Mechanical treewide rename, no behaviour change; port has no kmalloc_obj | n/a |
| `3d3de2aee17d` | ntfs: return DT_UNKNOWN on inode lookup failure in readdir | **ported** | Ported 2026-11-26: `return DT_UNKNOWN;` in ntfs_reparse_tag_dt_types() on ntfs_iget() failure (core/ntfs/reparse.c:304-309), one line verbatim upstream. New test test_reparse_dt_unknown_on_lookup_failure (core/tests/test_links.c): bogus mref returns DT_UNKNOWN, real symlink still DT_LNK; 504 checks, 0 failures with the fix, 1 failure without (returns 4294967294). | core/ntfs/reparse.c:304-309 |
| `3e497af63725` | ntfs: propagate compression context allocation errors | **ported** | Ported 2026-11-26, verbatim: ntfs_compress_block() return type unsigned int -> int (doc: "A negative error code if an error has been met"), caller ntfs_write_cb() declares `int sz;` and returns `err = sz; goto out;` when sz < 0. No new test, honestly: the error path needs kvzalloc() to fail inside ntfs_compress_block(), and the harness has no allocation-failure injection (test_faults.c injects device I/O faults only); the function is static with a single caller, so nothing reachable can force the path. | core/ntfs/compress.c:1097,1115-1116 |
| `41a52ba4a5fe` | ntfs: read WOF chunks outside the decompression lock | **ported** (round 49) | Ported per design §4 step 8 (the last WOF step): `struct ntfs_wof_workspace` no longer carries `input`/`input_size`; new `ntfs_wof_input_size()` helper (verbatim comment); `ntfs_wof_workspace_prepare()` tests `ws->output` and no longer allocates input; `ntfs_wof_free_workspaces()` no longer frees input; new `ntfs_wof_decompress_chunk()` helper (fork version — no `ntfs_wof_try_direct`, which does not exist in the fork per D4; fallback decode + folio copy only, lock taken only here); `ntfs_read_wof_compressed_block()` allocates a per-call `input` via `kvmalloc` before the loop, does table parse + chunk read outside the lock, decompresses via the helper, frees on new `out_free_input:` label. Lock-ordering re-check (design §6): chunk reads (taking `runlist->lock`, and `base_ni->mrec_lock` for resident streams) now happen outside the workspace mutex; the driver's existing order (`mrec_lock` → `runlist->lock`) is preserved; no folio lock is taken under the workspace mutex in phase 1. Test: new `test_wof_concurrent` group (42 checks) — two threads read two 1 MiB XPRESS4K files (all-'A' vs all-'B' plaintext) on one volume in 3 fresh-mount rounds, so every read decompresses cold; `test_wof` 8687/0. Discrimination verified: the hybrid control (lock-per-chunk with the shared `ws->input` restored) fails 3/3 with data mismatches, and the race also leaves the volume dirty so the next mount is refused; the pre-rework round-48 `wof.c` passes 3/3 (serialized, but correct). | core/ntfs/wof.c; core/tests/test_wof.c |
| `41e1cf4ec10d` | ntfs: rewrite EA stream before updating metadata | **ported** | Ported 2026-11-26: ntfs_set_ea() (core/ntfs/ea.c) builds the whole $EA stream in memory and rewrites it from offset zero; removal writes compacted $EA before $EA_INFORMATION with restore on failure; last-entry removal tears the pair down (that block was missing from the port entirely) with restore on $EA_INFORMATION-removal failure. PORT: snapshot uses kvzalloc + memcpy (no kvmemdup in the port). New tests test_ea_stream_rewrite + test_ea_pair_teardown (core/tests/test_links.c) + ntfs_ea_pair_exists_vfs() hook: 571 checks, 0 failures with the fix, 1 failure without (pair left behind). | core/ntfs/ea.c:191-450 |
| `4d730a4dd78c` | ntfs: respect per-file chmod mode over mount masks | **ported** | Ported 2026-11-26 (upstream's five hunks plus the port-necessary mode_of() half): ntfs_ea_get_wsl_inode() takes a bool *has_lxmod out-param and loads $LXUID/$LXGID best-effort (a missing optional EA no longer returns -EIO before $LXMOD is read); ntfs_read_locked_inode() applies dmask/fmask only when !has_lxmod (all three sites incl. the port's symlink branch); ntfs_setattr() no longer remasks in memory after persisting and propagates ntfs_ea_set_wsl_inode() errors; __ntfs_create() no longer masks at create. PORT-EXTRA: the mode users see comes from mode_of() in core/vfs/api.c, which computed perm from the masks unconditionally -- it now returns vi->i_mode & 07777 when the inode carries $LXMOD. That needs the flag to survive on the inode, so NI_HasLXMOD was added (core/ntfs/inode.h): set at load from has_lxmod, set in ntfs_ea_set_wsl_inode() on a successful $LXMOD store (covers create/setattr/xattr-set), cleared in ntfs_set_ea() when $LXMOD is removed and in ntfs_migrate_symlink_ea() (EA stripped entirely). Symlinks keep the unconditional 0777 in mode_of(). Discriminating test: test_permissions() in core/tests/test_links.c -- the old contract (create 0600 -> 0755, chmod 0644 -> 0755, chmod 0400 -> 0555, remount under new masks changes modes) is replaced by the new one (0600/0700/0400/0644 preserved, remount under fmask 077/dmask 027 leaves them unchanged, root without $LXMOD still follows the mask at 0750). Verified: 6 failures with the fix against the old expectations, 0 failures with the new ones; the new expectations fail on the old code at the same six points (measured). | core/ntfs/ea.c:400; core/vfs/file.c:328-330, core/vfs/inode.c:878 |
| `4dc8f4ee2d46` | ntfs: handle signal interruption in fallocate | **ported** | Ported verbatim 2026-11-26: both signal_pending() checks in ntfs_attr_fallocate() (core/ntfs/attrib.c) now goto a new signal_out: label that sets err = -EINTR only when no other error is pending. NOTE: signal_pending() is #defined 0 in this port (platform/include/linux/kernel.h:110 -- no task/signal model), so neither check can fire and no discriminating test is possible; the change is provably behavior-preserving here, applied for upstream fidelity. Affected loops exercised by existing fallocate coverage (test_compress.c 1MB keep_size fallocate). | core/ntfs/attrib.c:5635,5656,5683-5692 |
| `4e646ecd4475` | ntfs: drop stale page-cache when shrinking a non-resident attr | **ported** | Ported 2026-11-26: ntfs_non_resident_attr_shrink() (core/ntfs/attrib.c) now calls truncate_inode_pages(VFS_I(ni)->i_mapping, newsize) right after updating data/initialized size, verbatim upstream. NOTE: no discriminating test is possible through the public harness -- the reachable shrink-without-cache-drop path is the $EA replace (ntfs_write_ea() -> ntfs_attr_truncate(); the $DATA path already drops the cache in truncate_setsize before ntfs_truncate_vfs, and the ADS replace path drops it explicitly in core/vfs/api.c:1578), but the port's ntfs_write_folio_non_resident() returns 0 without writing for any folio at or past allocated_size, so a stale $EA folio is silently skipped at writeback: no -ENOENT, no write to freed clusters, and EA reads go through ntfs_attr_readall (direct pread), so the stale bytes are never visible. The stale folios are real (they linger dirty until writeback) and this drops them at the source; the fix is one verbatim call, exercised by the existing EA coverage (test_folio_fullpage_write, the EA replace tests). Same "no new test, port note explains why" precedent as 88496c4ac5a6 / 81fe702ff176. | core/ntfs/attrib.c |
| `517cd625ad79` | ntfs: support following Windows native symlink with relative paths | **already-covered** | Port's decoder handles relative native symlinks (SYMLINK_FLAG_RELATIVE check, UTF-16 to NLS conversion, separator normalisation) for file and directory records | core/ntfs/reparse.c:255; core/vfs/inode.c:872 |
| `523307b8516f` | ntfs: preserve RECALL_ON_OPEN on WSL special-file reparse points | **ported** | Ported 2026-11-26, verbatim: `ni->flags = fn->file_attributes \| (ni->flags & FILE_ATTRIBUTE_RECALL_ON_OPEN)` in __ntfs_create() (core/vfs/namei.c:663). New discriminating test test_wsl_special_file_survives_remount() (core/tests/test_links.c): a fifo and a socket, created via a new public ntfs_mknod() wrapper (core/vfs/api.c, core/include/ntfscore.h — ntfs_create() forces S_IFREG, so the WSL path was unreachable from the public API), must keep S_IFIFO/S_IFSOCK and the RECALL_ON_OPEN bit across a remount. Negative control (fix only reverted): test_links 620 checks / 5 failures — on-disk file_attributes 0x404 instead of 0x40404 at create, fifo back as the invalid mode 0110644 (S_IFREG OR'd onto S_IFIFO) after remount, file_attributes 0x4. With the fix 620 / 0. Notes: the socket's mode check alone cannot discriminate (S_IFSOCK already contains the S_IFREG bit, so the load fallback leaves it looking like a socket); the socket is discriminated by its file_attributes check. The `vi->i_mode \|= S_IFREG` fallback in inode.c produces the invalid two-type-bits mode on a genuinely corrupt reparse point — pre-existing load-path quirk, out of scope here. | core/vfs/namei.c:663 (set at :546-547; required at core/ntfs/reparse.c:127) |
| `566707035a6e` | fs: port ->mkdir() to pass const mnt_idmap | **not-applicable** | Linux VFS idmapped-mount churn: const mnt_idmap* on ->mkdir() | VFS op only; port has no namei.c |
| `56cc42a7b387` | ntfs: return errors from ntfs_attr_readall | **ported** | Ported 2026-11-26: all four readall failure paths return ERR_PTR() (iget, invalid size, kvmalloc, pread); callers propagate in ea.c (get/set/listxattr), index.c (ntfs_ibm_get_free), reparse.c (both sites, IS_ERR normalised to NULL before kvfree), plus the port-only readlink fallback in core/vfs/api.c (same normalisation, required by its out: kvfree). Regression test test_readall_error_propagates (core/tests/test_links.c) + fixture patcher tools/mkfixtures/patch_oob_ea.py (rewrites a non-resident $EA run out of the volume): get returns -EIO with the fix, -ENODATA without it. | core/ntfs/attrib.c:5217-5270; core/ntfs/ea.c:123,133; core/ntfs/index.c:1011-1013 |
| `59ffddf0fbeb` | fs: port acl to const mnt_idmap | **not-applicable** | Linux VFS idmapped-mount churn: const mnt_idmap* on ACL paths | core/ntfs/ea.c, ea.h |
| `5b676a77f3e4` | ntfs: skip reads for full compression unit overwrites | **ported** | Ported 2026-11-26: ntfs_compress_write() detects a full page-aligned compression-unit overwrite (full_cb) and grabs locked cache folios without reading them, keeping read-modify-write for partial units. Port adaptations: the port has no filemap_grab_folio, so the primitive was added to the platform (platform/pagecache/pagecache.c + platform/include/linux/pagemap.h — __filemap_get_folio with FGP_LOCK \| FGP_CREAT \| FGP_ACCESSED, which never calls read_folio); the port hard-codes 4K pages, so upstream's !page_offset and !(cb_size & (PAGE_SIZE - 1)) terms hold unconditionally and only !off && bytes == cb_size is tested (PORT comment at the site). Measured on this VM (same scratch benchmark as 33200693eb22, 16 MiB compressible write, 5 reps each): without the skip median 92.6 ms (92.4/100.7/105.2/92.6/88.9), with it median 85.1 ms (85.2/84.7/85.1/85.2/84.5) — ~8% faster, ranges do not overlap (new max 85.2 < old min 88.9) and variance collapses. Correctness: every byte of every grabbed folio is overwritten by the copy loop before ntfs_write_cb reads it, and the page-state loop marks folios uptodate only on success (item b54559689a00); partial units still take the read path. | core/ntfs/compress.c:1560 |
| `5b6eedd7cc29` | ntfs: avoid calling post_write_mst_fixup() for invalid index_block | **ported** | ntfs_ib_write returns early on pre_write_mst_fixup failure with no restore, and the caller still calls post_write_mst_fixup on any error. Ported 2026-11-26: post_write_mst_fixup() moved from ntfs_icx_ib_sync_write()'s error branch into ntfs_ib_write() after the pwrite, so it only runs when pre_write succeeded; new regression test test_ib_sync_write_no_post_fixup (core/tests/test_links.c) + fixture patcher tools/mkfixtures/patch_ib_usa.py (sets usa_count = 0 on the root's single INDX block). | core/ntfs/index.c:131-155; :166-190 |
| `5c32f0b8d791` | ntfs: use pagecache_isize_extended() on size extension | **ported** | Ported 2026-11-26: new pagecache_isize_extended() in platform/pagecache/pagecache.c (zeroes [from, to) in the folio straddling the old EOF and marks it dirty; no-op when from >= to or the folio is not cached) and the extension branches of ntfs_setattr_size() and ntfs_vfs_fallocate() (core/vfs/file.c) now call truncate_pagecache(old_size) + pagecache_isize_extended(old_size, new) instead of the old ntfs_vfs_zero_range() epilogue (which only ran when old_size % PAGE_SIZE != 0). NOTE: the zeroing half is behavior-preserving in this port -- the old zero_range also dirtied the folio, the read path zeroes past initialized_size on fill, and ntfs_truncate_vfs never raises initialized_size on extension -- and is pinned by the discriminating unit test test_isize_extended() in platform/pagecache/tests/test_pagecache.c (fails if the zero or the dirty mark is dropped) plus the characterization test test_size_extension_zeroes() in core/tests/test_links.c. | platform/pagecache/pagecache.c, core/vfs/file.c |
| `5e150dc65d87` | ntfs: reparse: remove redundant NULL checks before kvfree() | **not-applicable** | Mechanical NULL-check removal, no behaviour change; port still has the checks, harmlessly | core/ntfs/reparse.c:287 |
| `5f2a22b36fe3` | ntfs: skip free cluster decrement when rollback fails | **ported** | Ported 2026-11-26: ntfs_dec_free_clusters(vol, delta) in __ntfs_cluster_free()'s err_out now runs only when the rollback succeeded (else branch); a failed rollback used to subtract the negative errno, adding bogus clusters to vol->free_clusters. No discriminating test through the public harness: a failing rollback needs a bitmap-set failure on a run whose clear just succeeded (same bits, same folio, identical I/O path) or a runlist-map failure in the recursive call that the first call did not hit -- reachable only on a corrupt multi-extent file or failing disk, not deterministically craftable. Same "no new test, port note explains why" precedent as 4e646ecd4475 / 88496c4ac5a6. | core/ntfs/lcnalloc.c:1048 |
| `60038154b40e` | ntfs: do not update ctime when setxattr fails | **ported** | Ported 2026-11-26: the out: label in ntfs_setxattr() (core/ntfs/ea.c) now only updates ctime / marks dirty on success (if (!err) guard). New test test_ctime_untouched_on_setxattr_failure (core/tests/test_links.c) + ea_set_flags() helper: XATTR_CREATE on an existing name fails -EEXIST and ctime must not move (2s sleep makes a bump observable). 799 checks, 0 failures with the fix, 1 failure without. | core/ntfs/ea.c:1096-1105 |
| `607a9478833d` | ntfs: treat any nonzero dio zero-range return as an error | **ported** | Ported 2026-11-26: the check in ntfs_attr_fallocate() (core/ntfs/attrib.c) is now if (err) instead of if (err > 0). New test test_fallocate_zero_failure (core/tests/test_faults.c): fault-injected write failure during the zeroing write; fallocate returns -EIO with the fix, 0 without. Faults harness also fixed: dd bs=1m -> bs=1M (GNU dd rejects lowercase; whole suite was skipping here with 0 checks). | core/ntfs/attrib.c:5632-5639; core/tests/test_faults.c |
| `61c03dfde854` | Merge tag 'ntfs-for-7.2-rc3' of git://git.kernel.org/pub/scm/linux/kernel/git/linkinjeon/ntfs | **not-applicable** | Merge commit (ntfs-for-7.2-rc3); contents are the individual commits in this table | container |
| `631946431ddc` | ntfs: account for MFT records added during allocation | **ported** | Ported 2026-11-26 (six hunks): (1) ntfs_mft_bitmap_extend_initialized_nolock() no longer credits a fixed 64; (2) ntfs_mft_record_alloc() credits the records actually added, nr_new_mft_records = (i_size - old_data_size) >> mft_record_size_bits, before dropping the lock; (3) ntfs_mft_record_free() credits the record only when ntfs_bitmap_clear_bit() succeeded; (4) __get_nr_free_mft_records() always stores the clamped scan result; (5) ntfs_statfs() clamps f_ffree to [0, f_files] with a warning; (6) the NVolFreeClusterKnown gate is removed from inc/dec_free_mft_records. New discriminating test test_mft_free_records_track_extension() (core/tests/test_links.c): creates files until $MFT grows, then requires the live counter to equal the bitmap rescan after a remount. Verified: fails without the fix (free 29 vs true 45 after 16 files -- the $MFT data grows one record per file while the bitmap was already initialized past the new end, so the old code credited nothing) and passes with it. The check runs every 16 creates: checking only every 64 would miss the drift, because 64 creates happen to grow the $MFT by exactly one 64-record bitmap chunk. | core/ntfs/mft.c:1533,2687; core/ntfs/volume.h:255-268; core/ntfs/super.c:2247-2250,2317 |
| `650a2751c9ae` | ntfs: validate final EA attribute size | **ported** | Only new_ea_size is bounds-checked, after the old entry is already removed; no pre-removal check of ea_info_qsize - ea_size + new_ea_size. Ported 2026-11-26: ntfs_set_ea() in core/ntfs/ea.c now checks the final size before mutating (ea_info_qsize - ea_size + new_ea_size on replace, ea_info_qsize + new_ea_size on add, both -> -EFBIG via ntfs_attr_size_bounds_check against the $AttrDef $EA max 65536); the trailing check keeps only ea_packed > 0xffff. New regression test test_ea_final_size_validated (core/tests/test_links.c) drives $EA through the VFS xattr handler (ntfs_xattr_handlers[0]) because the public ntfs_setxattr() stores xattrs as ADS and never reaches ntfs_set_ea(); add case (7 x 8192 + an 8040, final stream 65572, packed 65525) and replace case (15 x 4096, replace one with 8192, final stream 65896, packed 65776). | core/ntfs/ea.c:250-262,301-309,336 |
| `67aded1da114` | ntfs: fix race between fallocate and mmap reads | **ported** | Ported 2026-11-26: ntfs_vfs_fallocate() (core/vfs/file.c) now takes filemap_invalidate_lock unconditionally before the punch/allocate switch (the compressed/encrypted check returns -EOPNOTSUPP before the lock); the old map_locked flag is gone. NOTE: the lock is unobservable in this port -- no mmap fault path and no shared taker of invalidate_lock anywhere -- so no discriminating test is possible; applied for upstream fidelity, lock order i_rwsem -> invalidate_lock. Covered by the fallocate half of test_size_extension_zeroes() in core/tests/test_links.c (characterization only: it passed with the old code too). | core/vfs/file.c |
| `6bd532e33875` | fs: port ->symlink() to pass const mnt_idmap | **not-applicable** | Linux VFS idmapped-mount churn: const mnt_idmap* on ->symlink() | VFS op only; port has no namei.c |
| `6d8c197c9992` | ntfs: use dynamic MFT tail reservation | **ported** (round 52) | Ported per docs/MFT-TAIL-RESERVE-DESIGN.md: mft_bitmap_alloc_free_rec() (renamed) scans from record 24, clamps the pass at max_mft_no, skips the reserve for normal allocation and reports a free run after the result; ntfs_mft_record_alloc() gains mft_data_vcn (max_mft_no = new extent's lowest-VCN byte offset in records), consumes the reserve for $MFT metadata extents, seeds it from tail growth (ll = (bit + 2) << bits, published after the $DATA update) and falls back to bootstrap records 15/12/13/14 via mft_reserved_is_free(); ntfs_mft_record_free() keeps records 12-15 reserved when freed as $MFT extents and rewinds reserve_pos on freeing the record just before the reserve; two-record minimum in ntfs_mft_data_extend_allocation_nolock(); call sites pass -1 except __ntfs_attr_update_mapping_pairs() (stop_vcn for $MFT unnamed $DATA). Tests: test_mft_tail_reserve, test_mft_reserve_consume, test_mft_first_normal_record_24, test_mft_extent_below_vcn; test_alloc 464 checks, 0 failures. Test fallout: journal sync counts move (create 19 -> 20 in 26 tests; symlink 3 -> 2; cwrite_convert 20 -> 18, no SetSizes on the fixture); test_links usa_ofs test made dynamic (triple search + fill-until-target); test_faults reuse image 4 MB -> 6 MB (Finding-28 probe needs the total off a multiple of 8). | core/ntfs/mft.c; core/ntfs/mft.h; core/ntfs/volume.h; core/ntfs/attrib.c; core/vfs/namei.c; core/tests/test_alloc.c; core/tests/test_journal.c; core/tests/test_links.c; core/tests/test_faults.c |
| `6e03fbd5f772` | ntfs: fix kmap_local_page() usage in compress | **not-applicable** | Linux highmem/kmap bug; port shims kmap_local_page to return folio data and kunmap_local to a no-op | platform/include/linux/highmem.h:11-14 |
| `6faa235a649e` | ntfs: compute bi_sector in 512-byte units | **already-covered** | Port already fixed this at the source: NTFS_B_TO_SECTOR and ntfs_bytes_to_sector() both shift by SECTOR_SHIFT (512-byte units), with a PORT comment noting upstream was wrong; only the dead nr_blocks block in ntfs_read_inode_mount remains | core/ntfs/ntfs.h:91; core/ntfs/ntfs.h:176 |
| `71feaa7686fb` | ntfs: apply Windows name checks only with windows_names | **ported** | Ported 2026-11-26: the two blocks in ntfs_check_bad_windows_name() (core/vfs/namei.c) swapped verbatim, so the NVolCheckWindowsNames early return now precedes ntfs_check_bad_char(). No new test: no discriminating test is possible through the public harness — the only caller is ntfs_vfs_validate_uname(), which already returns 0 when the flag is clear (core/vfs/namei.c:1091), so the upstream bug was already masked at every reachable path; the function takes the internal struct ntfs_volume *, which tests cannot construct (opaque handle). Verified empirically: test_names 471 checks, 0 failures both with and without the fix; the existing test_windows_illegal_allowed coverage (co:lon.txt created on an allowillegal mount) passes on old code too. | core/vfs/namei.c:65 |
| `7266767f67e0` | ntfs: clean up target name conversion for WSL symlinks | **not-applicable** | Behaviour-preserving cleanup only; port still uses the old __le16 signature with the ntfs_ucstonls round-trip, which works identically | core/ntfs/reparse.c:882 |
| `737362c7012a` | fs: port ->set_acl() to pass const mnt_idmap | **not-applicable** | Linux VFS idmapped-mount churn: const mnt_idmap* on ->set_acl() | core/ntfs/ea.c, ea.h |
| `760c9d271d40` | ntfs: parse REPARSE_TAG_WOF | **ported** (round 42, WOF detection) | `NI_WofCompressed` flag, `wof_reparse_data`, lenient parse in `ntfs_make_symlink()` (upstream's final `2bef615ebf28` state: validation checks only the payload size), read refusal in `do_read` + `ntfs_read_folio`, write/size/fallocate/trim guards, `ea.c` flags guard, inode carve-outs; new `test_wof.c` (78 checks) + `patch_wof.py`, read assertion discriminating (guard removed → 8192 zeros) | core/ntfs/reparse.c; core/ntfs/inode.h; core/vfs/inode.c; core/vfs/aops.c; core/vfs/api.c; core/vfs/file.c; core/ntfs/ea.c; core/ntfs/attrib.c |
| `766062a82e1c` | ntfs: reject invalid empty mapping pairs | **ported** | Ported 2026-11-26: both hunks verbatim in ntfs_mapping_pairs_decompress() (empty array refused unless zero-length attribute; genuinely-empty attribute reuses the old runlist); regression test test_empty_mapping_pairs (core/tests/test_compress.c) + fixture patcher tools/mkfixtures/patch_empty_mapping_pairs.py. Without the fix the read succeeds and returns the file's bytes as zeroes; with it, -EIO. | core/ntfs/runlist.c:772-775 |
| `772e4c8f2555` | ntfs: remove empty EA attribute pair | **already-covered** | Covered by the 41e1cf4ec10d port (2026-11-26): the teardown block it adds is a subset of what that port restored (the two $EA / $EA_INFORMATION removes, plus restore-on-failure); test_ea_pair_teardown verifies it. No separate change. | core/ntfs/ea.c |
| `77dc384207d5` | ntfs: avoid self-deadlock during inode eviction | **not-applicable** | Linux ntfs_writepages/iomap-writeback construct; port has no ntfs_writepages (per-folio writeback only) and ntfs_drop_big_inode() is a stub noting the kernel writeback race does not exist in the port | core/vfs/inode.c:380; core/ntfs/mft.c:2956 |
| `7a7bf7551624` | ntfs: convert iomap ops to ->iomap_next() | **not-applicable** | iomap ops converted to ->iomap_next(); iomap.c only | Linux iomap only |
| `7d0db72041b7` | fs: port ->mknod() to pass const mnt_idmap | **not-applicable** | Linux VFS idmapped-mount churn: const mnt_idmap* on ->mknod() | VFS op only; port has no namei.c |
| `7ddb3fef3532` | ntfs: implement codec ops for LZX and XPRESS | **ported** | Ported 2026-11-30 (round 45, WOF design §4 step 3): the 4 ops tables + externs from the upstream patch. Adaptations: `CONFIG_NTFS_FS_WOF_COMPRESSION` → `NTFS_WOF_COMPRESSION` (design D5); ops tables wrapped in `#ifdef NTFS_WOF_COMPRESSION` per design §4 step 3 (upstream leaves them unguarded — the fork globs `lib/*.c` unconditionally, so an off-gate build would otherwise fail on the guarded enum). The `ntfs_lznt1_codec_ops` extern is NOT added here: it arrives with the LZNT1 step (`c34e33a60fc7`, step 4), which adds it to `ntfs_codec.h`. Test: new `test_wof_codec_ops` group in `core/tests/test_wof.c` (51 checks): id/name/shape of all 4 tables, `scratch_size` chunk-size-independent and nonzero, decode through the tables of the same hand-crafted streams `test_wof_lib` decodes directly (XPRESS all-A + BAAA, LZX uncompressed block), truncated inputs rejected; negative control: the 4 symbols are defined in the new objects and absent from the pre-commit blobs on main, so without the commit the test does not link. No users yet — `wof.c` chooses a table by reparse format (design §7 T2). | core/ntfs/lib/lzx_decompress.c, core/ntfs/lib/xpress_decompress.c, core/ntfs/ntfs_codec.h |
| `7ed0028126b5` | ntfs: fix resident conversion in ntfs_new_attr_flags | **ported** | Ported 2026-11-25 (same commit): resident $DATA converted via ntfs_attr_make_non_resident before the flag is set; regression test test_attr_flags - the resident-conversion case fails without the fix (no compressed flag, lookup -95 after remount, ntfsck exit 4). | core/ntfs/ea.c:692 |
| `81684340963d` | ntfs: validate usa_ofs before preserving the update sequence number | **ported** | Ported 2026-11-26: upstream hunk verbatim in ntfs_mft_record_alloc() (core/ntfs/mft.c) -- usa_ofs must be even and usa_ofs+2 <= mft_record_size, else usn=0. New test test_mft_alloc_usa_ofs_validated (core/tests/test_links.c): create A/C/D, delete C (a page-aligned record), patch its usa_ofs to 1024, remount, create B reusing it; the reused record's USN must be a fresh small value. Without the fix it reads back 0x4948 ("FI" from the next record + 2 fixup increments); with the fix, 3. test_links 471 checks, 0 failures. | core/ntfs/mft.c:2454 |
| `81fe702ff176` | ntfs: avoid stale runlist element dereference in MFT writeback | **ported** | Ported 2026-11-26: ntfs_write_mft_block() (core/ntfs/mft.c) computes the remaining run length (rl_len) while the runlist lock is held and uses that scalar for the folio_sz decision after unlock. NOTE: unlike the fallocate twin, this race is theoretically reachable in the port (writeback is async while $MFT allocation extension runs on request threads), but no discriminating test is possible in the single-threaded UBSan harness; applied verbatim for upstream fidelity. The function is exercised by every test that creates files and syncs. | core/ntfs/mft.c:2818,2851-2864,2894 |
| `88496c4ac5a6` | ntfs: avoid stale runlist element dereference in fallocate | **ported** | Ported 2026-11-26: ntfs_attr_fallocate() (core/ntfs/attrib.c) snapshots rl->lcn/length/vcn into scalars under the read lock and uses only the scalars after unlocking; ntfs_dio_zero_range() is only called when balloc (new clusters allocated). NOTE: the race is not reachable in the port -- its mmap page_mkwrite leg has no counterpart here, and every runlist-realloc path runs under the same inode's i_rwsem while fallocate holds it exclusively. No discriminating test is possible in the single-threaded UBSan harness; applied verbatim for upstream fidelity. Affected loop exercised by existing fallocate coverage (test_fallocate_zero_failure, test_compress.c 1MB fallocate). | core/ntfs/attrib.c:5522,5601-5612,5637-5652 |
| `8a81803f8750` | ntfs: Use zero_user_segment() in handle_bounds_compressed_page() | **not-applicable** | Linux highmem zeroing API; port's memset on shimmed page_address is correct with no highmem | core/ntfs/compress.c:105-118 |
| `8bed376124ab` | ntfs: harden runlist realloc size calculations | **ported** | ntfs_rl_realloc still does unchecked old_size * sizeof(*rl) / new_size * sizeof(*rl); no check_mul_overflow, no shared gfp helper - the §5.2 hardening did not touch this function. Ported 2026-11-26: shared static inline ntfs_rl_realloc_gfp() helper with negative-size checks and check_mul_overflow on both counts; ntfs_rl_realloc() and ntfs_rl_realloc_nofail() are thin wrappers over it; new regression test test_rl_realloc_overflow (core/tests/test_compress.c) calls ntfs_rl_realloc() directly. | core/ntfs/runlist.c:74-94 |
| `8c5dc7587fdd` | ntfs: ignore interrupted inode reads as corruption | **ported** | Ported 2026-11-26: all five sites (map_mft_record in core/ntfs/mft.c; err_out of ntfs_read_locked_inode / _attr_inode / _index_inode and the $BITMAP iget failure in core/vfs/inode.c) now skip the corruption log and/or NVolSetErrors for -EINTR / -ERESTARTSYS. NOTE: neither error can reach these sites in the port (bdev retries EINTR; no signal model; nothing produces -ERESTARTSYS), so no discriminating test is possible; provably behavior-preserving here, applied verbatim for upstream fidelity. | core/ntfs/mft.c:216; core/vfs/inode.c:1236,1460,1672,1719 |
| `8cd2bf1d7af9` | ntfs: reuse compression output workspace across write units | **ported** | Ported 2026-11-26: ntfs_write_cb() no longer vmaps the input, kcalloc/alloc_pages/vmaps a fresh output workspace per unit — instead ntfs_compress_write() allocates one struct ntfs_compress_workspace (output pages + one vmap) per request, the compression loop reads each 4 KiB sub-block straight from its folio via kmap_local_page(), and the incompressible path copies the unit into the workspace with ntfs_copy_cb() instead of writing the input vmap. The bdev write now always writes ws->outbuf. Port adaptations (upstream's version is bio-based, the port writes via ntfs_bdev_write): no page_offset in the port, so ntfs_copy_cb takes no offset and the input offset is just p; the port's vmap is a copy, so the old code paid a full 64 KiB copy-in per unit plus a copy-back on vunmap — the new code avoids both. Measured on this VM (same scratch benchmark, 16 MiB writes, 5 reps each): incompressible (random data, exercises ntfs_copy_cb) old median 664 ms (664/706/791/610/569), new median 358 ms (358/390/351/346/453) — ~1.9x faster, ranges do not overlap; compressible old median 110 ms (103/112/110/124/106), new median 73 ms (94/72/73/75/71) — ~1.5x on medians, but the shared box's load swings ±15% between windows, so the compressible figure is stated with that caveat (an interleaved A/B run in a loaded window still favoured the new code 2 of 3 pairs). Correctness: input is read only through kmap_local_page on folios the caller holds locked; the workspace is freed in ntfs_compress_write()'s out: (never by ntfs_write_cb); the all-zeroes punch-hole path is untouched. | core/ntfs/compress.c:1350-1367 |
| `8d139e3635c8` | ntfs: fix incorrect MFT record pointer passed to ntfs_attr_record_resize | **ported** | Ported 2026-11-25 (same commit): resize uses ctx->mrec, not the base record m. No behavioural test - only reachable for an attribute in an extent record, which the flag toggle cannot produce through the test API; verified by the function being byte-identical to upstream v7.3. | core/ntfs/ea.c:719 |
| `8ee61322bb53` | fs: port ->rename() to pass const mnt_idmap | **not-applicable** | Linux VFS idmapped-mount churn: const mnt_idmap* on ->rename() | VFS op only; port has no namei.c |
| `8efe00b098b5` | ntfs: preserve error code in ntfs_resident_attr_record_add() | **ported** | Ported 2026-11-26 (with ba1b61ddaa76, one commit): put_err_out returned -EIO instead of err, defeating the -ENOSPC resident-to-non-resident fallback in ntfs_attr_add(); the non-resident hunk returned the literal -1 (propagated as -EPERM). Both now return err. New regression test test_attr_add_enospc_fallback (core/tests/test_links.c): sets an 8 KiB EA on /files/sz/0 in basic-4k.img (fixture file with no $EA, so ntfs_set_ea takes the ntfs_attr_add path); the resident record (~8.2 KiB) fits in no record, so the fallback must convert it to non-resident. Evidence: test_links 701 checks 0 failures with the fix; without it exactly 2 failures, the set returning -EIO (-5). The non-resident hunk has no behavioural test (the non-resident record is ~80 bytes and ntfs_attr_add only calls it on a record it already checked has room, so its put_err_out is unreachable through the public API); proven by the verbatim one-line diff. Plain ctest 15/15, UBSan ctest 15/15, run-tests.sh all 265 passed 0 failed with NTFS_REQUIRE_FSCK=1. | core/ntfs/attrib.c:2406,2545 |
| `91709ba5d6d7` | ntfs: protect runlist updates with the runlist lock | **ported** (round 50) | Ported per docs/RUNLIST-LOCKING-DESIGN.md §4: shrink takes the runlist write lock around free + truncate + mapping-pairs update and again around the resident conversion (unlock_runlist: label for the free-block error paths); _locked plumbing (locked_ni, defer_attrlist) for ntfs_attr_update_mapping_pairs() (__ntfs_attr_update_mapping_pairs + locked/plain wrappers), ntfs_attrlist_update() (guard: attr_ni == locked_ni returns -ENOSPC), ntfs_attr_expand() and ntfs_attr_truncate_i() (both split into _locked + plain wrappers; expand's need_lock bool becomes locked_ni, rollback takes the lock only when ni != locked_ni and restores pairs via __ntfs_attr_update_mapping_pairs(..., true)); __ntfs_attr_truncate_vfs passes ni to expand (it holds the lock) and NULL to shrink; map-cluster rollback calls become _locked(ni, 0, ni), completing the U20 backport (alloc_count check kept); the port-only punch_clusters() site gets _locked; mft.c ntfs_mft_attr_extend() gains locked_ni (bitmap-extend caller/undo pass mftbmp_ni, data-extend caller passes NULL, data-extend undo untouched per upstream); no repack (ntfs_attrlist_repack() does not exist in the port). Fork divergences kept: the AT_ATTRIBUTE_LIST branch keeps its errno-preserving shape (free-space failure -ENOSPC, attrlist-update failure -EIO), the expand rollback defers (failure logged, not fatal), the truncate-to-0 fallback calls plain ntfs_attr_truncate. Test: new test_attrlist_update_locked_guard (deterministic: hook returns -ENOSPC with the guard, 0 without it) + test_shrink_expand_concurrent (structural); test_alloc 135 checks, 0 failures. | core/ntfs/attrib.c; core/ntfs/attrib.h; core/ntfs/attrlist.c; core/ntfs/attrlist.h; core/ntfs/compress.c; core/ntfs/mft.c; core/tests/test_alloc.c; core/vfs/api.c; core/vfs/file.c; core/vfs/inode.c |
| `9692b1b4fc00` | ntfs: propagate reparse index insertion failure | **ported** | Ported 2026-11-25: `err = set_reparse_index(...); if (err && oldsize > 0)` — the failure now propagates even when there was no previous reparse data (oldsize == 0), which is the case that bit symlink creation. Regression test `test_reparse_index_failure_propagates` in core/tests/test_links.c with fixture patcher tools/mkfixtures/patch_stale_reparse.py (plants a stale $R entry for the record the next created file takes; the record number is learned at runtime from a sacrificial file, allocation is sequential from the fixture's highest used record 294). Evidence: test_links 657 checks 0 failures with the fix, 2 failures without it (create returns 0, half-created link left behind); plain ctest 15/15, UBSan ctest 15/15, `run-tests.sh all` 265 passed 0 failed with NTFS_REQUIRE_FSCK=1. | core/ntfs/reparse.c:618 |
| `98716c9fce21` | ntfs: fix off-by-one page overflow in ntfs_decompress() | **ported** | Ported 2026-11-26: one character, `dp_addr > dp_sb_end` to `dp_addr >= dp_sb_end` in the token-loop range check in ntfs_decompress() (core/ntfs/compress.c:356); the pre-tag check at :343 keeps `>` exactly as upstream. When a sub-block decompresses to exactly 4096 bytes with tags remaining, the old code parsed one more token and wrote past the sub-block end. No new test, honestly: ntfs_decompress() is static, reachable only through the full read path, and the boundary needs a byte-exact hand-crafted LZ77 stream — no compressed-stream fixture helper exists in the repo. Ported for upstream fidelity, same precedent as 71feaa7686fb. | core/ntfs/compress.c:356 |
| `9969d58a9b04` | ntfs: fix resource leak in ntfs_new_attr_flags | **ported** | Ported 2026-11-25 (same commit): no-change early return now goes through err_out (unmap_mft_record + ntfs_attr_put_search_ctx). No behavioural test - the map pin count is not observable from the test API; verified by the byte-identical diff to upstream v7.3. | core/ntfs/ea.c:682-683 |
| `9badcfb91bc3` | ntfs: allow index root relocation | **ported** | Round 75: whole commit ported — reparent retries after add_attrlist, no relocate of an already-external root, ntfs_ir_move_to_base rollback, ntfs_inode_free_empty_extents, bitmap errors preserved; new test_index_root_relocation_retry (test_bigdir 498/0, negative control fails the 2 root-location checks) | core/ntfs/index.c; core/ntfs/attrib.c; core/vfs/inode.c; core/ntfs/inode.h |
| `9cc5761b8f28` | ntfs: take invalidate_lock in ntfs_setattr_size() | **ported** | Ported 2026-11-26: ntfs_setattr_size() (core/vfs/file.c) takes filemap_invalidate_lock around the whole resize (unlocked on error too, restoring i_size first); the extension branch is truncate_pagecache(old_size) + i_size_write(new) + pagecache_isize_extended(old, new). NOTE: same unobservable-lock caveat as 67aded1da114 -- no mmap fault path, no shared invalidate_lock taker in the port, so no discriminating test is possible for the lock half; the extension zeroing is pinned by test_isize_extended() (platform/pagecache/tests/test_pagecache.c) and the setattr half of test_size_extension_zeroes() (core/tests/test_links.c). | core/vfs/file.c |
| `9ea8d6197d9f` | Merge tag 'vfs-7.3-rc1.iomap' of git://git.kernel.org/pub/scm/linux/kernel/git/vfs/vfs | **not-applicable** | Merge commit (vfs-7.3-rc1.iomap); contents are the individual commits in this table | container |
| `a380b9693c7a` | ntfs: drop redundant S_IFDIR from mkdir | **not-applicable** | VFS mkdir cleanup (redundant S_IFDIR); namei.c only | VFS op only |
| `a3976da121ae` | ntfs: Remove use of __folio_index in handle_bounds_compressed_page() | **not-applicable** | Linux folio-API rename with no behaviour change; port still uses __folio_index there | core/ntfs/compress.c:129 |
| `a79899ca38af` | ntfs: fix undefined behavior in mft/index record size calculation | **already-covered** | Literal 1 << remains, but the §5.2 bound caps the shift at 16 (1<<9-1<<16), so the sign-bit UB the fix targets is unreachable | core/ntfs/super.c:699,705,755,761 |
| `a7b842f182d1` | ntfs: support resident WOF decompression | **ported** | Ported in round 48 (design §4 step 7): the three upstream sites in `core/ntfs/wof.c` — `parse_wof_chunk_table()` gains the `decomp_size` param and the resident branch (lookup under `mrec_lock`, `ntfs_attr_lookup` idiom shared with `ntfs_read_folio_resident`), `ntfs_read_wof_chunk()` gains the same branch, and the caller drops the resident refusal and computes `decomp_size` before the table parse. Fork-local retentions: the `table_buf_size` sector-count check round 47 added, and the `(char *)` cast on the chunk pointer. Test: new `test_wof_resident` group (`core/tests/test_wof.c`) + `add_wof_stream_resident` in `tools/mkfixtures/patch_wof.py` (stream bytes from a side file, resident value offset 8-aligned at 0x40); `test_wof` 8645/0. Discrimination verified: with the round-47 `wof.c` restored the resident reads return `-EOPNOTSUPP` (13 failures). Limits (design §7 T6): real-codec cases are 512-byte files (the XPRESS 256-byte Huffman table / LZX ~126-byte header make a 100-byte file's chunk bigger than the file, which the new bound rejects); no multi-chunk resident case — the smallest 2-chunk XPRESS stream is ~1029 bytes and cannot fit a 1024-byte MFT record, so the resident table-read path is covered by inspection. | core/ntfs/wof.c |
| `a83e82b0ec3a` | ntfs: validate non-resident attribute offsets | **ported** | Same inline validator checks only mapping_pairs_offset bounds; no name_offset/name_end checks, no compressed_size room check. Ported 2026-11-26 (with ffc755828de1, one commit): inline validator in ntfs_attr_find() gains the name checks (name_offset >= min_len, name_end <= attr_len and <= mp_offset) and the 8-byte compressed_size room check for non-sparse/non-compressed attrs; new regression test test_nonres_attr_validation (core/tests/test_links.c) + fixture patcher tools/mkfixtures/patch_nonres_attr.py (room64 / sparse64 / mpinside). | core/ntfs/attrib.c:771-780 |
| `a8a4681f2bfc` | ntfs: submit one bio per compressed write unit | **not-applicable** | Linux bio-submission rework; port has no bio and already does a single direct write per unit | core/ntfs/compress.c:1483 |
| `ab5ed08f2d83` | Merge tag 'vfs-7.3-rc1.lookup' of git://git.kernel.org/pub/scm/linux/kernel/git/vfs/vfs | **not-applicable** | Merge commit (vfs-7.3-rc1.lookup); contents are the individual commits in this table | container |
| `ac727d86fb84` | ntfs: leave HasEA flag untouched on setxattr failure | **ported** | Ported 2026-11-26: the out: label in ntfs_set_ea() (core/ntfs/ea.c) now only updates HasEA on success (if (!err) guard). New test test_hasea_untouched_on_set_failure (core/tests/test_links.c): OOB-$EA fixture; a failed set leaves the flag alone, so the following get reports -EIO instead of -ENODATA. 797 checks, 0 failures with the fix, 1 failure without. | core/ntfs/ea.c:457-469 |
| `acb1095fd2db` | ntfs: fix memmove overlap in ntfs_new_attr_flags | **ported** | Ported 2026-11-25 (same commit): name moved after mapping pairs when the record shrinks while payload offsets increase. No behavioural test - the trigger is mathematically unreachable via the flag toggle (record changes by exactly +8/-8 for an empty file); verified by the byte-identical diff to upstream v7.3. | core/ntfs/ea.c:644-775 (no memmove in ntfs_new_attr_flags) |
| `ada728801999` | ntfs: return -ERANGE for undersized xattr buffer | **ported** | Ported 2026-11-26: two-line change in ntfs_getxattr() (system.dos_attrib / system.ntfs_attrib[_be] undersized buffers now -ERANGE, not -ENODATA). Regression test test_getxattr_erange (core/tests/test_links.c): 495 checks, 0 failures with the fix; 3 failures without it (all three undersized-buffer gets returning -ENODATA). | core/ntfs/ea.c:677,691 |
| `b1d732e62a5b` | ntfs: repack $MFT/$ATTRIBUTE LIST | **ported** (round 51) | Ported per docs/MFT-REPACK-DESIGN.md: ntfs_attrlist_repack() (guard FILE_MFT + non-resident + min>=0; pread into a buffer; single contiguous run via ntfs_cluster_alloc with is_extension=true, is_contig=true; runlist swap under the write lock; sync pwrite; rebuild mapping pairs; free old runs on success, restore on failure); ntfs_attrlist_update_locked() reworked (repack+retry on -ENOSPC for a non-resident $MFT list, real error propagation, reserve preallocating to NTFS_MAX_ATTR_LIST_SIZE 256 KiB); i_size_write moved to right after the truncate, before the reserve; attrib.c pairs-branch error propagation; inode.c submit_bio_wait return checked in the sync pwrite. Journal prerequisite in the same round: all seven journal-begin sites now ntfs_warning() not ntfs_error() (once $MFT grows its first extent, $BITMAP moves out of record 0 and the snapshot find_attr() fails -ENOENT). Tests: test_attrlist_repack, test_attrlist_repack_write_fail, test_mft_extent_stays_writable; test_alloc 280 checks, 0 failures. | core/ntfs/attrlist.c; core/ntfs/attrib.c; core/vfs/inode.c; core/vfs/namei.c; core/vfs/api.c; core/tests/test_alloc.c |
| `b2f1e6301efa` | Remove excl arg to ->create inode_operation | **not-applicable** | VFS ->create op signature change (excl arg removed); port has no namei.c | VFS op only |
| `b54559689a00` | ntfs: fix initialized size and page state after compressed writes | **ported** | Ported 2026-11-26: the `!copied -> -EFAULT` guard with new `release_pages:` label, and the page-state loop now `if (!err) { clear_dirty; mark_uptodate; } else { clear_uptodate; }` instead of `if (i < ip)` unconditionally, in ntfs_compress_write() (core/ntfs/compress.c). The initialized-size hunk was deliberately NOT ported per-block: the port already publishes initialized_size once at the end of the function, only for a write that ran to completion (PORT comment at :1633) — a more conservative choice than upstream's per-block publication, kept on purpose. New discriminating test: a pre-unmount read-back assertion in test_compressed_block_survives_failed_rewrite() (core/tests/test_compress.c) — after the ENOSPC failed overwrite, the old block must read back from the cache state, not the new bytes. Negative control (page-state hunk only reverted): test_compress 493 checks / 1 failure, exactly the new assertion (first_diff at test_compress.c:1729); with the fix 493 / 0. Lesson from this item: manual test runs must execute from the repo root — from build/ the relative tool paths (tools/.local/sbin/mkntfs) break, make_image() SKIPs silently, and the test is vacuous (0 checks, 0 failures, nothing tested). | core/ntfs/compress.c:1602-1611 |
| `b8d6c528e9d5` | ntfs: fix WARN_ON for resident attribute in ntfs_map_runlist_nolock() | **ported** | Ported 2026-11-26, verbatim: the WARN_ON(!ctx->attr->non_resident) in the ctx_needs_reset re-lookup of ntfs_map_runlist_nolock() (core/ntfs/attrib.c:177) is now `if (unlikely(!ctx->attr->non_resident)) { err = -EIO; goto err_out; }`, matching the sibling branch at :120 that already returns -EIO the same way. No new test, honestly (the earlier BLOCKED call is superseded by the coordinator rule: land with the reason stated): no failing-without-fix test is reachable through the public harness. The mount path (upstream's KASAN trigger via ntfs_empty_logfile) is unreachable: a resident $LogFile $DATA fails ntfs_check_logfile's minimum-size gate (40 KiB) before emptying, and the restart-page validation needs a full 4 KiB page that a ~950-byte resident value cannot hold. A white-box call needs struct ntfs_inode *, but the internal headers (inode.h/attrib.h) redefine public symbols (struct ntfs_attr, ntfs_setattr, ntfs_getattr) and cannot coexist with ntfscore.h in one TU; the public functions are declared only in ntfscore.h, so an internal-only test binary would need shadow declarations. The read path branches on NInoNonResident before any runlist mapping, so resident compressed files do not reach it either. The path needs an $ATTRIBUTE_LIST whose re-lookup lands on a resident extent — a candidate for an ASan fuzz seed in the §5.2 follow-up. In this port WARN_ON only logs and continues, so without the fix a crafted image would read garbage mapping pairs from the resident attr's union after the warning. | core/ntfs/attrib.c:177 |
| `ba1b61ddaa76` | ntfs: return real error from ntfs_non_resident_attr_record_add() | **ported** | Ported 2026-11-26 (with 8efe00b098b5, one commit): put_err_out returned the literal -1, propagated as -EPERM to userspace; now returns err. No behavioural test for this hunk (see 8efe00b098b5 row); proven by the verbatim one-line diff. | core/ntfs/attrib.c:2545 |
| `be9e89ccb8e5` | ntfs: only count successfully cleared runs when freeing clusters | **ported** | Ported 2026-11-26: ntfs_cluster_free_from_rl_nolock() now only adds a run's length to nr_freed when ntfs_bitmap_clear_run() succeeded (likely(!err)); error bookkeeping is else-if (!ret || ret == -ENOMEM). The old if/else inflated vol->free_clusters on a second run failing with the same errno as an earlier one, or any failure after a non-ENOMEM error was recorded. No discriminating test through the public harness: a failing bitmap clear needs a $Bitmap read failure, which a crafted runlist cannot produce -- the mapping-pairs decoder validates every run's LCN against nr_clusters at map time (core/ntfs/runlist.c:912,939), so an out-of-volume run never reaches the free code, and __ntfs_bitmap_set_bits_in_run() has no range check of its own (it succeeds by dirtying a past-EOF folio). Same "no new test, port note explains why" precedent as 4e646ecd4475 / 88496c4ac5a6. | core/ntfs/lcnalloc.c:55-58 |
| `bfda5a01aa99` | Merge tag 'ntfs-for-7.3-rc4' of git://git.kernel.org/pub/scm/linux/kernel/git/linkinjeon/ntfs | **not-applicable** | Merge commit (ntfs-for-7.3-rc4); contents are the individual commits in this table | container |
| `c3150ded7bc0` | fs: port ->getattr() to pass const mnt_idmap | **not-applicable** | Linux VFS idmapped-mount churn: const mnt_idmap* on ->getattr() | core/ntfs/inode.h |
| `c34e33a60fc7` | ntfs: define LZNT1 codec ops under transparent codec interface | **ported** | Ported 2026-11-30 (round 46, WOF design §4 step 4): `ntfs_lznt1_codec_ops` appended to `core/ntfs/compress.c` (id NTFS_CODEC_LZNT1, name "lznt1", decompress_pages = ntfs_decompress, compress_subblock = ntfs_compress_block) + extern in `core/ntfs/ntfs_codec.h` (unguarded — LZNT1 is the live codec, unlike the WOF-gated XPRESS/LZX externs); the 2 call sites switch to the table (`ntfs_read_compressed_block` :791, `ntfs_write_cb` :1581). No behaviour change: the table binds the same two static functions the call sites used directly. Test: new `test_wof_codec_ops_lznt1` group in `core/tests/test_wof.c` (6 checks): id/name/shape (decompress_pages + compress_subblock set, decompress_chunk + scratch_size NULL); a direct decode through the table is not reachable from the test TU (decompress_pages needs real struct pages + the global ntfs_cb_lock, and uncompressed sub-blocks must be a full NTFS_SB_SIZE; compress_subblock needs struct compress_context, file-local to compress.c), so the functional check is the test_compress suite unchanged (775 checks, 0 failures, same as baseline) — both call sites now go through the table. Negative control: the symbol is absent from all three pre-commit blobs on main (0 refs), so without the commit the test does not link. | core/ntfs/compress.c:791,1581; core/ntfs/ntfs_codec.h |
| `c8504fc1245f` | ntfs: bound $AttrDef table walk to the loaded table size | **ported** | Walk bounds only the entry start, not the whole 160-byte entry; loader also accepts any i_size > 0 instead of requiring >= one entry. Ported 2026-11-26: loop guard now requires the whole entry to lie within attrdef_size (<= attrdef_size - sizeof(*ad)), and load_and_init_attrdef() rejects i_size < sizeof(struct attr_def); new regression test test_attrdef_too_small_refused (core/tests/test_mount.c) + fixture patcher tools/mkfixtures/patch_attrdef_size.py (shrinks record 4 $DATA to 120 bytes). | core/ntfs/attrib.c:1599-1600; core/ntfs/super.c:1340 |
| `cc9d09fef784` | ntfs: reject invalid MFT LCNs from boot sector | **ported** | Ported 2026-11-26 (with 323751a604e7): s64 ll -> u64 ll in parse_ntfs_boot_sector(), (u64) cast dropped on the nr_clusters check, (u64) cast added on the vol->nr_clusters comparisons, %lli -> %llu (core/ntfs/super.c). Two new cases in test_boot_sector_geometry_refusals (core/tests/test_mount.c): mft_lcn and mftmirr_lcn with the high bit set (top byte 0x80) — both mount without the fix (the u64 shift in NTFS_CLU_TO_B wraps the high bit away) and are refused with it. | core/ntfs/super.c:616,789-799 |
| `cf06dcd57284` | ntfs: fix kmap_local leak in write_mft_record_nolock() error paths | **ported** | Ported 2026-11-26: upstream's two changes verbatim in write_mft_record_nolock() (core/ntfs/mft.c) — pre_write_mst_fixup failure now goes to new label unmap_err_out instead of err_out, and unmap_err_out runs kunmap_local(kaddr) before err_out, covering both that path and the put_bio_out path (bio_add_folio failure). No new test, honestly: in this port kunmap_local is a no-op shim (platform/include/linux/highmem.h:14) and kmap_local_folio just returns a pointer, so the leak has no observable effect here; the fix is upstream fidelity in case the shim ever becomes real. | core/ntfs/mft.c:561,599,614 |
| `d38ce59d16d5` | ntfs: add WOF compression config option | **ported** (round 42, WOF detection) | `NTFS_WOF_COMPRESSION` build macro (default-on) in `platform/include/ntfsport/config.h`, not Kconfig; gates the block-size assignment in the reparse parse. Detection itself is unconditional, so a WOF file on a gate-off build still fails loudly. | platform/include/ntfsport/config.h; core/ntfs/reparse.c |
| `d7aa04984f12` | ntfs: return errors from inode initialization | **already-covered** | Port's ntfs_iget() already returns ERR_PTR(err) for any init error, not just -ENOMEM | core/vfs/inode.c:175 |
| `d8f1df2e133f` | ntfs: support creating Windows native symlinks | **already-covered** | Native symlink creation already exists via the port's own ntfs_reparse_set_win_symlink() (per-link Windows-safety rule instead of a mount option); only the symlink= option itself is missing | core/ntfs/reparse.c:827; core/vfs/namei.c:537 |
| `d97a36bae86a` | ntfs: sanitize MFT references returned from ntfs_lookup_inode_by_name() | **ported** | Ported 2026-11-26: static inline ntfs_check_mref() added after I30 (core/ntfs/dir.c) and all four lookup return paths wrapped -- error-marked mrefs normalize to ERR_MREF(-EIO). New test test_lookup_err_mref_normalized (core/tests/test_links.c) + patcher tools/mkfixtures/patch_err_mref.py: the $I30 entry for victim.txt is set to error-bit \| 0x42 (the fixture's root index is large, so the entry lives in an $INDEX_ALLOCATION INDX block, not the $INDEX_ROOT). With the fix ntfs_lookup returns -EIO; without it, 0 with a bogus handle (MREF_ERR 66, which IS_ERR() misses). test_links 475 checks, 0 failures. | core/ntfs/dir.c:185,283,459,582 |
| `d9e00c457d4a` | ntfs: serialize resident iomap reads with mrec_lock | **ported** (round 78) | Ported per docs/D16-RESIDENT-IOMAP-READS-DESIGN.md: ntfs_read_folio_resident() (core/vfs/aops.c) now takes base_ni->mrec_lock with a blocking mutex_lock before ntfs_attr_get_search_ctx() and holds it through the memcpy, released from the out: label on every exit; the lock is the BASE inode's (attribute inodes have their own distinct mrec_lock, which the writers never take). Blocking, not trylock: no path holds mrec_lock across a resident folio fill (the one mrec-under-lock folio touch uses __filemap_get_folio(), which never calls read_folio), and read_mapping_folio() drops the folio and returns the error with no retry above, so trylock contention would surface as spurious -EAGAIN reads. No iomap_end/private machinery (the whole read is one synchronous function); no seek-path counterpart (the port's llseek is generic_file_llseek, i_size only); non-resident path untouched, as upstream. Test: new test_resident_iomap_race in core/tests/test_links.c — two-thread rendezvous via ntfs_test_lock_hook ("resident_read", after the lookup, before the memcpy): a 384-byte resident file (pattern bytes) linked as "v2", reader fills folio 0 while writer unlinks "v2"; with the fix the unlink blocks on the lock and the bytes are exact (test_links 1098/0). Negative control (lock lines only reverted, hook kept): 1098 checks, 2 failures — exactly the blocked-writer assertion and the pattern check (out[0] = 96, want 0). Sizing note: the file is 384 bytes, not 512, so the second $FILE_NAME fits in the base record (864/1024 after the write); at 512 bytes the record is 992/1024 and the link evacuates $FILE_NAME + $SECURITY_DESCRIPTOR to an extent record behind a non-resident $ATTRIBUTE_LIST, so the unlink never touches the base record and only the blocked-writer assertion can fail. The direct ADS read/write paths (resident_read/resident_write, ntfs_inode_attr_pread) still lock ni->mrec_lock, which is the wrong lock for a named $DATA stream — filed as sweep item G44, separate design round. | core/vfs/aops.c; core/tests/test_links.c |
| `dbad5db3a0bb` | Merge tag 'ntfs-for-7.2-rc1' of git://git.kernel.org/pub/scm/linux/kernel/git/linkinjeon/ntfs | **not-applicable** | Merge commit (ntfs-for-7.2-rc1); contents are the individual commits in this table - except the quota removal, which has no individual commit in the 124 (see cbe287fd65f1 below) | container |
| `dc09bf79b76f` | ntfs: Fix index_root heap OOB write in ntfs_ir_to_ib() | **ported** | ntfs_ir_to_ib memcpys all root entries into the fresh index block with no capacity check against allocated_size - entries_offset. Ported 2026-11-25: verbatim check in ntfs_ir_to_ib(); regression test test_index_root_oversized_reparent (core/tests/test_bigdir.c) + fixture patcher tools/mkfixtures/patch_ib_size.py. | core/ntfs/index.c:1039-1070 |
| `e2f0d6d4569d` | fs: port ->setattr() to pass const mnt_idmap | **not-applicable** | Linux VFS idmapped-mount churn: const mnt_idmap* on ->setattr() | core/ntfs/inode.h |
| `ea6a67ef6445` | ntfs: reject unprivileged writes to reserved $LX* xattrs | **ported** | Ported 2026-11-26: ntfs_is_reserved_lxattr() helper verbatim upstream + -EPERM check in ntfs_setxattr() (core/ntfs/ea.c). The port has no credential plumbing, so ntfs_caller_is_privileged() returns false (every handler caller is unprivileged); internal WSL creation bypasses the handler via ntfs_set_ea directly. New test test_reserved_lxattr_rejected (core/tests/test_links.c): 522 checks, 0 failures with the fix, 8 failures without. | core/ntfs/ea.c:919-955 |
| `eb50cbe14ff9` | fs: port ->create() to pass const mnt_idmap | **not-applicable** | Linux VFS idmapped-mount churn: const mnt_idmap* on ->create() | VFS op only; port has no namei.c |
| `eb67671cd814` | ntfs: write compressed data before replacing old clusters | **ported** | Old clusters are punched (1444) and the runlist merged before the new data is written (1483), so a failed write loses the old block. Ported 2026-11-25: allocate, write the new block, then punch + merge, with a shared free_rlc exit on failure; regression test test_compressed_block_survives_failed_rewrite (core/tests/test_compress.c) | core/ntfs/compress.c:1444,1483 |
| `eb94f5a41a19` | ntfs: fix mrec_lock ABBA deadlock in rename | **ported** (round 77) | Ported per docs/D15-MREC-LOCK-ABBA-DESIGN.md: target inode locked before any directory lock; target parent before source parent exactly when it descends from it (ntfs_vfs_is_subdir, exported from api.c's static is_subdir); BeingDeleted checks moved up front; unlock mirrors upstream. Test: new test_rename_abba in test_links.c — two-thread rendezvous via ntfs_test_lock_hook proves the old order deadlocks (negative control: watchdog timeout on the reverted tree) and the new order completes; test_links 1085/0. Walk-error fallback keeps the old directory order (design §4d). Note: the dir-fsync side is unreachable through the public API (i_rwsem serializes it); case B drives ntfs_vfs_fsync directly to pin the mrec order. | core/vfs/namei.c; core/vfs/api.c; core/vfs/vfs.h; core/vfs/file.c; core/ntfs/dir.c; core/tests/test_links.c |
| `eec908b5c0d3` | ntfs: mft: use kmemdup() instead of kmalloc() and memcpy() | **not-applicable** | Mechanical kmalloc+memcpy to kmemdup, no behaviour change (pair still present in port, harmless) | core/ntfs/mft.c:2541 |
| `f2240a2ff4db` | ntfs: introduce transparent compression codec interface | **ported** | Ported 2026-11-30 (round 44, WOF design §4 step 2): `core/ntfs/ntfs_codec.h` from the upstream patch (46 lines) — the one adaptation is design D5, `CONFIG_NTFS_FS_WOF_COMPRESSION` → `NTFS_WOF_COMPRESSION` (the fork's build macro, default-on), so the enum carries all five codecs in the fork build. No users yet. Test: new `test_wof_codec` group in `core/tests/test_wof.c` (11 checks): enum values (LZNT1 0, XPRESS4K 1, XPRESS8K 2, XPRESS16K 3, LZX32K 4) and a dummy ops table whose members are functions with exactly the declared signatures, called through the table; negative control: without the header the test does not compile. | core/ntfs/ntfs_codec.h |
| `f2b2aeeaadce` | ntfs: support large pages in compressed writes | **ported** | Ported 2026-11-26: pages_per_cb is now computed with DIV_ROUND_UP(offset_in_page + cb_size, PAGE_SIZE) (once from pos, recomputed per unit) instead of block_size >> PAGE_SHIFT; page_offset is threaded through ntfs_write_cb() and ntfs_copy_cb(); insz is block_size rather than pages_per_cb << PAGE_SHIFT; the full_cb condition is now upstream-verbatim (including !page_offset and !(cb_size & (PAGE_SIZE - 1))). The upstream else-branch memcpy/pages assignment and the bio sector math are already covered in better form by the item-12 port (ntfs_copy_cb + workspace; the port has no bio). Behaviour-neutral at PAGE_SIZE 4096 — every new computation reduces to the old value — so no new test can discriminate it here; the value is structural: the 4K assumption is gone from the compressed-write path, so a future move to host page sizes (macOS arm64 is 16K) cannot silently yield pages_per_cb = 0. Measured (same scratch benchmark, 16 MiB writes, 5 reps): compressible median 69 ms (69/85/69/65/65) vs 73 ms before, random median 341 ms (326/341/331/356/342) vs 358 ms before — both inside the box's ±15% load swing, i.e. no measurable change, which is the correct result for this port. | core/ntfs/compress.c:1320,1508; platform/include/ntfsport/config.h:17 |
| `f39cd3f7fcaf` | ntfs: port lzx/xpress decompressors from ntfs-3g-system-compression | **ported** | Ported 2026-11-30 (round 43, WOF design §4 step 1): the 5 files verbatim from the f39cd3f7fcaf patch (decompress_common.{c,h}, lib.h, lzx_decompress.c, xpress_decompress.c) — not the pristine v7.3 versions, which already contain the step-3 ops tables + ntfs_codec.h include (7ddb3fef3532). Adaptations: kmalloc_obj -> kmalloc(sizeof(struct ...)) (no fork shim, per design); 3 new platform shims (linux/array_size.h -> kernel.h, linux/bits.h -> bitops.h, linux/unaligned.h -> asm/byteorder.h — the symbols already existed, only the include-path spellings were missing). Build: core/CMakeLists.txt globs ntfs/lib/*.c into ntfscore. Test: new test_wof_lib group in core/tests/test_wof.c (10 checks): hand-crafted XPRESS 2-symbol Huffman stream decodes to 'A's/'BAAA', hand-packed LZX uncompressed block decodes to 'Hello, WOF lib!', truncated inputs rejected; negative control: without lib/ the test does not compile (missing lib.h). No encoder exists, so no round-trip; real compressed-chunk coverage is design §7 T2 with the wof.c step. | core/ntfs/lib/ |
| `f6ce4cbcc53c` | ntfs: Remove references to page->__folio_index | **not-applicable** | Linux folio-API rename with no behaviour change; port still uses __folio_index on its shimmed page/folio types | core/ntfs/compress.c:476 |
| `f72df3a4c33b` | ntfs: make system files immutable to prevent corruption | **ported** | Ported 2026-11-26: the unconditional mft_no < FILE_first_user && S_ISREG block added verbatim in ntfs_read_locked_inode() (core/vfs/inode.c), plus PORT-EXTRA enforcement — the port has no VFS enforcing IS_IMMUTABLE and the existing delete gate was option-gated on sys_immutable, which nothing ever passes, so the flag alone was unobservable: ntfs_write/ntfs_setattr/ntfs_fallocate/ntfs_setxattr/ntfs_removexattr now refuse immutable inodes with -EPERM (core/vfs/api.c), ntfs_vfs_unlink() no longer requires NVolSysImmutable, __ntfs_vfs_rename() refuses an immutable source or target. New discriminating test test_system_files_immutable() (core/tests/test_names.c): $Bitmap/$MFT refuse write/truncate/fallocate/chmod/setxattr/removexattr/rename/unlink; 498 checks, 0 failures with the fix, 492 checks / 10 failures without (flag block reverted; the unlinks are skipped on breach — unlinking $MFT out of the wreckage spins the driver forever instead of failing cleanly). | core/vfs/inode.c:1204 |
| `f98d80d51777` | ntfs: Inline zero_partial_compressed_page() | **not-applicable** | Pure code motion, no behaviour change; port still has the separate function | core/ntfs/compress.c:105 |
| `fbd74e665e18` | ntfs: file extension before write submission | **already-covered** | Port expands on data_size (stricter than upstream's allocated_size test) inside ntfs_compress_write; upstream's file.c/iomap.c move has no port equivalent | core/ntfs/compress.c:1529 |
| `fc440366c470` | ntfs: discard inodes that fail initialization | **already-covered** | Port already drops failed inodes (unhash + iput + ERR_PTR) instead of keeping a bad inode in cache, per its PORT comment | core/vfs/inode.c:175 |
| `fea9e4488f38` | ntfs: verify run length exceeding volume boundary | **ported** | Mapping-pairs decoder checks only lcn < -1 and zero-length runs; no lcn + length <= nr_clusters overflow/boundary check. Ported 2026-11-26 (with 19cac7902a8a, one commit): runlist.c checks lcn + length against nr_clusters with check_add_overflow, after the lcn >= nr_clusters check; same regression test test_mapping_pairs_bounds. | core/ntfs/runlist.c:879-894 |
| `ffc755828de1` | ntfs: Fix min_len for compressed/sparse attributes in ntfs_non_resident_attr_value_is_valid() | **ported** | Port has no ntfs_non_resident_attr_value_is_valid at all; the inline validator uses min_len 64 for all non-resident attrs, so a 64-71 byte sparse/compressed record passes. Ported 2026-11-26 (with a83e82b0ec3a, one commit): min_len += sizeof(compressed_size) when ATTR_IS_SPARSE | ATTR_COMPRESSION_MASK; isolated by the sparse64 case of test_nonres_attr_validation (room check is skipped for sparse attrs). | core/ntfs/attrib.c:771-772 |
| `cbe287fd65f1` | ntfs: remove unsupported quota handling | **ported** | Remove unsupported quota handling (not in the 124; recovered from the 7.2-rc1 merge aggregate). The port still has quota.c/quota.h, called from super.c:286 on rw remount - and the port's own super_glue.c:302 note says ntfs_mark_quotas_out_of_date() always fails (looks up $Quota under the wrong name "$I30"), so a rw remount currently returns -EROFS. Upstream removed the marker, the $Quota/$Q loading state and the volume flag; kept layout.h definitions. Port: delete quota.c/quota.h, the super.c:286 call, load_and_init_quota + vol->quota_ino/quota_q_ino, update the super_glue note. Ported 2026-11-26: deleted quota.c/quota.h, the reconfigure call, load_and_init_quota + call site, vol->quota_ino/quota_q_ino, NV_QuotaOutOfDate + bit ops, quota commit/iput sites; kept layout.h definitions; super_glue notes updated. Regression test test_quota_removal_remount_rw (core/tests/test_mount.c) drives the fs_context ops directly. | core/ntfs/super.c:20,252,286,1247-1310,1767-1768,1876-1878; core/vfs/super_glue.c:302 |
