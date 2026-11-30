// SPDX-License-Identifier: GPL-2.0-or-later
<!--
  WOF (Windows Overlay Filter) port design.
  Status: design only (round 42). No WOF code exists in the port yet.
  Upstream: Linux fs/ntfs, v7.1 -> v7.3 drift triage, docs/UPSTREAM-TRIAGE-7.3.md
  (9 commits, one feature). Pristine v7.3 sources: upstream/linux-v7.3/fs/ntfs/.
-->

# WOF (Windows Overlay Filter) — port design

## 0. Summary

WOF is Windows "system compression" (Compact OS): files whose content is
stored compressed in a named `$DATA` stream and decompressed on read. The
port cannot read such files today — worse, it reads them as **silent zeros**
(§2). Upstream added the whole feature in 9 commits between v7.1 and v7.3
(+2,647/−207 lines, most of it new files). This document is the design for
porting it: the on-disk format, what the port lacks, the port sequence (one
commit per upstream commit), the fork-specific divergences, the crash-safety
story, and the test plan.

Decisions recorded here (D1–D12) are the port's standing choices; a later
round that overturns one must update this document in the same commit.

**Scope is read-only.** Upstream refuses every write to a WOF file
(`-EOPNOTSUPP`); the port does the same. There is no WOF write support, no
compression of new data, no `compact.exe` equivalent in this design.

## 1. What WOF is — the on-disk format

A WOF-compressed file is an ordinary regular file with three extra facts:

1. **`$STANDARD_INFORMATION` flags** carry `FILE_ATTR_SPARSE_FILE |
   FILE_ATTR_REPARSE_POINT` (0x200 | 0x400).
2. **`$REPARSE_POINT`** has tag `IO_REPARSE_TAG_WOF` (0x80000017) and a
   16-byte payload, `struct wof_reparse_data`:
   `version` (1), `provider` (1 = WIM, 2 = FILE), `provider_version` (1),
   `compression_format` (0 = XPRESS4K, 1 = LZX, 2 = XPRESS8K, 3 =
   XPRESS16K). Only provider FILE is decompressible; WIM-provider files
   are a different feature (a WIM image backing) and are out of scope.
   The format selects the compression unit: 4 KiB (XPRESS4K), 8 KiB
   (XPRESS8K), 16 KiB (XPRESS16K), 32 KiB (LZX).
3. **Two `$DATA` streams.** The *unnamed* `$DATA` is sparse and holds no
   data — its `data_size` is the logical file size, its clusters are
   holes. The content lives in a *named* `$DATA` stream
   `"WofCompressedData"` (17 UTF-16 code units), which holds the chunk
   table followed by the compressed chunks.

**Chunk table.** The named stream is `table_size + chunk data`, where
`table_size = (chunk_count - 1) * bytes_per_off` and `bytes_per_off` is 4
when the *base file's* size is < 4 GiB, else 8. The table holds
`chunk_count - 1` offsets: the first chunk starts at 0 (implicit), each
entry is the end offset of its chunk, the last chunk runs to the end of
the stream minus the table. A chunk's compressed size is the difference
of successive offsets. A chunk stored uncompressed has `src_len ==
dst_len` and is copied verbatim. A chunk is at most one compression unit;
the last chunk may be short. `chunk_count = ceil(i_size / comp_unit)`.

**Codecs.** XPRESS (Huffman variant, 512-symbol code) and LZX (fixed
32 KiB window, subtable-based Huffman decoder, E8 call-target
postprocessing). Both formats are identical to the ones used in WIM
archives. The decompressors are ports of Eric Biggers' wimlib code via
the ntfs-3g-system-compression plugin.

**Where the data comes from.** Windows writes WOF files (`compact.exe`,
Compact OS); the driver never creates them. A volume can also carry
WOF files created on another machine — the driver must handle arbitrary
volumes, including ones whose chunk tables are corrupt (§6).

## 2. Current state in the port — silent zeros

| Piece | Upstream v7.3 | Port today (round 47) |
|---|---|---|
| `IO_REPARSE_TAG_WOF` constant | `layout.h` | exists (`core/ntfs/layout.h:2278`, 0x80000017) |
| `NInoWofCompressed` flag | `inode.h` NI enum | exists as `NI_WofCompressed` (round 42) |
| Reparse parse case | `reparse.c` | exists — lenient parse, upstream's final `2bef615ebf28` state (round 42) |
| `wof.c` | 757 lines | exists — ~470 lines, fallback decode only, design D4 (round 47) |
| `ntfs_codec.h` | 54 lines | exists — 46 lines, all five codecs (round 44) |
| `lib/` decompressors | 1,458 lines (5 files) | exist — verbatim from upstream (round 43) |
| Read-path routing | `aops.c` | exists — `ntfs_read_folio` WOF branch + `do_read` via `cached_read` (round 47) |
| Write guards | `file.c`, `ea.c`, `inode.c`, `attrib.c` | exist (round 42) |

Consequence: a WOF file loads as an ordinary sparse regular file and
reads return the unnamed stream's holes — **all zeros, with success**.
That is silent wrong data, strictly worse than an error. The first port
step (§4, step 5) converts it to a loud `-EOPNOTSUPP`; the later steps
convert that to correct data (decision D3). After round 47 the
non-resident case reads correct data; resident WOF (step 7) still
refuses `-EOPNOTSUPP`.

## 3. The 9 upstream commits

In dependency order (the triage doc lists them in a different order).
Sizes from the pristine v7.3 copy and the cached diffs
(`~/workspace/ttntfs-work/upstream-scratch/commits/`).

| # | Commit | Subject | Size | What it adds |
|---|---|---|---|---|
| 1 | `f39cd3f7fcaf` | port lzx/xpress decompressors from ntfs-3g-system-compression | +1,458 (5 new files) | `lib/decompress_common.{c,h}`, `lib/lib.h`, `lib/lzx_decompress.c`, `lib/xpress_decompress.c` |
| 2 | `f2240a2ff4db` | introduce transparent compression codec interface | +46 (1 new file) | `ntfs_codec.h`: `struct ntfs_codec_ops`, `enum ntfs_codec_id` |
| 3 | `7ddb3fef3532` | implement codec ops for LZX and XPRESS | +55 | `ntfs_{lzx32k,xpress4k,xpress8k,xpress16k}_codec_ops` (scratch_size + decompress_chunk wrappers) |
| 4 | `c34e33a60fc7` | define LZNT1 codec ops under transparent codec interface | +10/−2 | `ntfs_lznt1_codec_ops` binding the existing `ntfs_decompress` / `ntfs_compress_block`; 2 call sites switch to the ops table |
| 5 | `d38ce59d16d5` | add WOF compression config option | +11 | `CONFIG_NTFS_FS_WOF_COMPRESSION` Kconfig gate |
| 6 | `760c9d271d40` | parse REPARSE_TAG_WOF | +136/−61 | `NI_WofCompressed` flag, `wof_reparse_data` + validation, `ntfs_make_symlink` → `ntfs_parse_reparse`, block_size_bits 12–15 by format |
| 7 | `2bef615ebf28` | add non-resident WOF decompression | +674 new `wof.c`, +16/−3 `aops.c`, +21/−1 `ea.c`, +37/−10 `file.c`, +7/−2 `inode.c`, +1/−1 `attrib.c`, +28/−31 `reparse.c`, +4 `ntfs.h`, +3 `super.c`, +1/−1 Makefile, +2/−2 `bdev-io.c` | `wof.c` (chunk table, block reader, per-format workspaces), read-path routing, all the write guards |
| 8 | `a7b842f182d1` | support resident WOF decompression | +94/−42 in `wof.c` | chunk table + chunk reads from a resident attribute payload via `ntfs_attr_lookup` |
| 9 | `41a52ba4a5fe` | read WOF chunks outside the decompression lock | +79/−48 in `wof.c` | per-call input buffer; workspace lock only around decompression (measured: 8 MiB xpress4k file, lock held 348 ms → 24.6 ms page-cache, 978 ms → 36.6 ms throttled 100 MB/s) |

Total: +2,647/−207. The feature is read-only: every write path refuses
with `-EOPNOTSUPP` (write, truncate/size change, fallocate, mmap, direct
I/O, `SEEK_HOLE`/`SEEK_DATA`, fiemap, bmap, swap, page mkwrite →
`VM_FAULT_SIGBUS`).

## 4. Port sequence — one commit per upstream commit

**D1 — Sequence is dependency order, one upstream commit per fork commit,
serial pushes, CI green before the next** (the standing coordinator rule).
The steps below are the port order; each step names its fork files.

1. **`f39cd3f7fcaf` — `lib/`.** Add `core/ntfs/lib/` with the 5 files
   verbatim (including their SPDX headers: MIT for `decompress_common`,
   GPL-2.0-or-later for `lzx_decompress`/`xpress_decompress`). Build:
   `core/CMakeLists.txt` globs only `ntfs/*.c` (non-recursive), so add a
   `file(GLOB NTFS_LIB_SOURCES ... ntfs/lib/*.c)` line and add it to the
   `ntfscore` target — do not flatten the files into `ntfs/`, the
   upstream layout is the documentation. Adaptations: `kmalloc_obj` has
   no fork shim (use `kmalloc(sizeof *d)`); the `linux/` includes
   resolve through the existing platform shim headers (`compiler.h`,
   `string.h`, `types.h`, `slab.h`, `unaligned.h`, `array_size.h`,
   `bits.h` — verify each at port time, add a shim only if one is
   genuinely missing). No behaviour change to any existing code; the
   test is that the new objects build and the existing suites pass.
2. **`f2240a2ff4db` — `ntfs_codec.h`.** Add `core/ntfs/ntfs_codec.h`
   verbatim (46 lines). It references `struct compress_context`
   (forward-declared in the header) and `struct page` (the fork's
   folio-prefix page, `platform/include/linux/mm_types.h`). No users yet;
   the test is compilation + the existing suites.
3. **`7ddb3fef3532` — LZX/XPRESS codec ops.** Append the 4 ops tables
   to `lib/lzx_decompress.c` / `lib/xpress_decompress.c` and the
   `extern` declarations to `ntfs_codec.h`, guarded by the WOF config
   macro (D5). No users yet.
4. **`c34e33a60fc7` — LZNT1 codec ops.** Bind the fork's existing
   `static ntfs_decompress()` (`core/ntfs/compress.c:172`) and `static
   ntfs_compress_block()` (`core/ntfs/compress.c:1097`) behind
   `ntfs_lznt1_codec_ops` at the end of `compress.c`, and switch the 2
   call sites (`ntfs_read_compressed_block` ~line 791,
   `ntfs_write_cb` ~line 1581) to the ops table. **No behaviour change:**
   the existing `test_compress` suite is the test, and it must pass
   unchanged. This is the only step that touches live compression code.
5. **`d38ce59d16d5` + `760c9d271d40` — config gate + reparse parse.**
   Two upstream commits, but the gate without the parse gates nothing
   and the parse without the gate has no off-switch; land them as two
   serial fork commits in this order (gate first, parse second), not
   one combined commit. See D5 (gate shape) and D7 (no rename).
   The parse step adds `NI_WofCompressed` to the `inode.h` enum +
   `NINO_FNS`, the `wof_reparse_data` struct + validation to
   `core/ntfs/reparse.c`, the WOF case in `ntfs_make_symlink()` (sets
   the flag, `block_size_bits` 12–15, `block_size = 1 << bits`, mode
   read-only `~0222`), and the `NInoSparse && !NInoWofCompressed`
   carve-outs at the fork's inode-load sites (`core/vfs/inode.c:816,
   1003, 1157, 1374` — the same sites upstream touched) so a WOF file
   is not treated as a plain sparse file. **This step converts silent
   zeros to loud `-EOPNOTSUPP`** (D3): the read-path hook lands here
   refusing WOF reads, with the full write-guard set from step 6's
   `file.c`/`ea.c` hunks that do not depend on `wof.c`. The named
   stream is not opened yet.
6. **`2bef615ebf28` — `wof.c` + routing + guards.** Add
   `core/ntfs/wof.c` (757 lines, adapted per §5), declare
   `ntfs_read_wof_compressed_block()` in `core/ntfs/ntfs.h:223` next to
   `ntfs_read_compressed_block()`, route it from
   `core/vfs/aops.c:ntfs_read_folio()` before the `NInoCompressed`
   branch (same order as upstream), and land the remaining guard hunks
   (`attrib.c` sparse carve-out, `ea.c` `ntfs_validate_fattr` + fattr
   upper-byte preservation at the `core/ntfs/ea.c:1112` site,
   `inode.c` native-compression conflict error, `super.c` workspace
   free at exit). The `bdev-io.c` hunk (`enum req_op` → `blk_opf_t`)
   is a Linux 6.x API rename with no fork equivalent — **do not port
   it** (record as not-applicable in the triage row).
7. **`a7b842f182d1` — resident WOF.** Chunk-table and chunk reads from
   a resident `WofCompressedData` payload via `ntfs_attr_lookup`
   under `base_ni->mrec_lock` (the fork already has
   `ntfs_attr_get_search_ctx` / `ntfs_attr_lookup`, used by
   `ntfs_read_folio_resident` in `core/vfs/aops.c`). `decomp_size`
   replaces the `U32_MAX` bound; zero-size chunk → `-EINVAL`.
   Landed in round 48 (see §7 T6 for the test and its limits).
8. **`41a52ba4a5fe` — lock rework.** Per-call input buffer, workspace
   lock only around decompression. Ported as its own commit after step
   6, not folded into it (D6). Landed in round 49: `input`/`input_size`
   removed from `struct ntfs_wof_workspace`; new
   `ntfs_wof_input_size()` helper and `ntfs_wof_decompress_chunk()`
   helper (fallback decode only — no `try_direct` per D4);
   `ntfs_read_wof_compressed_block()` allocates the input per call
   via `kvmalloc`, parses the table and reads chunks outside the
   mutex, decompresses under it. Lock-ordering re-check (§6) done
   in the round: the driver's `mrec_lock` → `runlist->lock` order
   is preserved and no folio lock is taken under the workspace
   mutex in phase 1. See §7 T9 for the test and its controls.

**D2 — The `lib/` files are ported verbatim** (modulo the §5 shim
notes). They are Eric Biggers' code with a long external test history;
local edits are a liability, not a contribution. Any fork-local fix to
`lib/` must be a separate commit that says so.

## 5. Fork-specific adaptations

### 5.1 Kernel APIs `wof.c` needs — verified against the fork

| Upstream API | Fork status |
|---|---|
| `struct mutex`, `mutex_lock/unlock` | present (`platform/include/linux/mutex.h`; `compress.c` already uses a global `ntfs_cb_lock`) |
| `kvmalloc` / `kvzalloc` / `kvfree` | present (`platform/include/linux/slab.h` — malloc wrappers) |
| `kmalloc_obj` | **absent** — trivial shim at port time (`kmalloc(sizeof *d)`) |
| `memalloc_nofs_save/restore` | present, no-op inline (`slab.h:86`) |
| `SECTOR_SIZE` / `SECTOR_SHIFT` | present (`platform/include/linux/blkdev.h`) |
| `get_unaligned_le32/64` | present (`platform/include/asm/byteorder.h`) |
| `check_add_overflow` / `check_mul_overflow` | present (`platform/include/linux/overflow.h`) |
| `DIV_ROUND_UP_ULL`, `div_u64` | present (`kernel.h`, `math64.h` — verify `div_u64` spelling at port time) |
| `down_read` / `up_read`, `struct rw_semaphore` | present (`runlist.h:45`; `compress.c` uses them) |
| `ntfs_bdev_read(dev, buf, offset, count)` | present (`platform/include/ntfsport/bdev.h`) — same shape as upstream's call in `ntfs_bdev_read_from_rl` |
| `ntfs_rl_vcn_to_lcn`, `__ntfs_attr_find_vcn_nolock` | present (`runlist.h:74`, `attrib.h:65-67`) — `ntfs_bdev_read_from_rl` ports nearly verbatim |
| `ntfs_attr_iget(base, AT_DATA, name, len)` | present (`core/ntfs/inode.h:338`) — opens the `WofCompressedData` stream exactly as upstream does |
| `ntfs_attr_lookup` + search ctx, `mrec_lock` | present (used by `ntfs_read_folio_resident`) |
| `folio_mark/clear_uptodate`, `folio_lock/unlock`, `folio_zero_segment`, `memcpy_to_folio`, `flush_dcache_folio` (no-op) | present (`mm_types.h`, `pagemap.h`) |
| `kmap_local_page` | present (`highmem.h:11` — returns `folio->data` directly) |
| `__filemap_get_folio` | present (`pagemap.h`; used in `core/vfs/api.c`, `core/vfs/inode.c`) |
| `vmap` / `vunmap` | a fork shim exists (`slab.h:53` comment: "returns a contiguous copy or a direct pointer") — **verify its semantics at port time; the direct-decode path (D4) is deferred, so this is not on the critical path** |
| `folio_contains` | **absent** — one-line helper at port time if the direct path ever lands (fork folios are single-page, so it is `index == folio->index`) |

### 5.2 The folio model — why the fallback path comes first

Upstream `wof.c` has two decode destinations: *direct* (decode straight
into the target folio(s), via `ntfs_wof_collect_dest` +
`vmap` over up to 8 folios for a 32 KiB chunk) and *fallback* (decode
into `ws->output`, `memcpy` the folio's slice). The fork's folios are
single-page (`PAGE_SIZE`, `NTFS_PAGE_SHIFT` 12 by default, 14 as an
alternative) with `folio->data` as plain malloc'd memory, and a 4 KiB
page can hold at most one 4 KiB chunk whole — an 8/16/32 KiB chunk always
spans several folios.

**D4 — Phase 1 ports only the fallback path.** It is correct for every
chunk size and every page size, needs no folio collection and no `vmap`,
and is the path upstream itself falls back to whenever direct decode
returns `-EAGAIN`. The direct path is a later optimization (recorded as
a follow-up, not part of this port): when it comes, the fork version is
simpler than upstream's, because `folio->data` is directly addressable —
decode into the single target folio when the chunk lies wholly inside
it, else fall back. Do not port `ntfs_wof_collect_dest` /
`ntfs_wof_decode_folios_direct` in phase 1.

Page-size note: `NTFS_PAGE_SHIFT` 14 (16 KiB pages, the Apple Silicon
configuration) changes nothing about chunk handling — the fallback path
is page-size agnostic — but the WOF tests must run under both page
sizes (§7), because a folio can then hold up to four 4 KiB chunks and
the chunk loop must not assume folio == chunk.

### 5.3 Config gate

**D5 — No Kconfig in the fork; the gate is a build macro.**
`d38ce59d16d5`'s `CONFIG_NTFS_FS_WOF_COMPRESSION` becomes
`NTFS_WOF_COMPRESSION`, default-on (`#ifndef` / `#define 1`) in
`platform/include/ntfsport/config.h`, and the `#ifdef` guards in
`ntfs_codec.h`, `wof.c` and the `lib/` ops tables mirror upstream's
`#ifdef CONFIG_NTFS_FS_WOF_COMPRESSION`. Gate off means: the flag is
still parsed (so the file is *detected*), but the read returns
`-EOPNOTSUPP` — never silent zeros (D3). There is no runtime mount
option for WOF; upstream has none either.

### 5.4 The reparse rename — do NOT adopt it

**D7 — The fork keeps `ntfs_make_symlink()` — no rename, no semantic
change to failure handling.** Upstream `760c9d271d40` renamed
`ntfs_make_symlink(ni)` to `ntfs_parse_reparse(ni, &mode)` and changed
failure semantics: an unreadable or invalid reparse point now hard-errors
inode load (`-EFSCORRUPTED`). The fork's version is NTFS-3G-derived,
not upstream-derived: it takes an extra `bool dir_record` parameter
(the mount-point-on-non-directory check), returns the mode (not an
error), and on invalid data silently clears `FILE_ATTR_REPARSE_POINT`
and lets the inode load succeed. That fail-open behaviour is
load-bearing — a corrupt reparse point must not fail a whole inode
load, and the fork's junction/symlink handling depends on the
`dir_record` parameter upstream never had. The port therefore adds a
WOF `case` to the existing `ntfs_make_symlink()` and to the existing
`valid_reparse_data()`, and keeps the name, signature and fail-open
semantics. What *is* adopted from upstream is the *lenient* WOF
validation in the parse step itself: `2bef615ebf28` moved the strict
checks out of `valid_reparse_data`, so the fork's WOF case in
`valid_reparse_data()` checks only the payload size (structural), and
the version/provider/format checks live in the `ntfs_make_symlink()`
WOF case, leniently — a WOF payload with an unknown version, a WIM
provider, or an unknown format still sets `NInoWofCompressed` but
leaves `block_size_bits` 0, so the inode loads fine and the read fails
`-EOPNOTSUPP`. A payload that is too short for the 16-byte struct is
the only thing `valid_reparse_data()` rejects, and it is treated like
any other invalid reparse point (flag cleared, file loads as a plain
file). The two layers must not be confused; the port commit message
must state which layer a given check lives in. (Correction, round 42:
the design as first landed described the strict checks as living in
`valid_reparse_data()`; the implementation follows upstream's final
`2bef615ebf28` state instead, for the reason above — a WIM-provider
file downgraded to a plain file would read as silent zeros.)

### 5.5 Everything else ports as written

- `ni->itype.compressed.block_size` / `block_size_bits` already exist
  (`core/ntfs/inode.h:125-134`) — the WOF parse reuses them exactly as
  upstream does. The fork's inode-load sites already distinguish
  `ATTR_COMPRESSION_MASK` / `ATTR_IS_SPARSE` (`core/vfs/inode.c:816,
  1003, 1157, 1374`); the WOF port adds the `&& !NInoWofCompressed`
  carve-outs at the same sites upstream touched.
- The `ea.c` fattr hunk ports verbatim: the fork has the identical
  `fattr = cpu_to_le32(*(u8 *)value)` line at `core/ntfs/ea.c:1112`,
  and `ntfs_new_attr_flags()` at `core/ntfs/ea.c:850`.
- The `file.c` guards port verbatim: the fork has the same three
  `NInoCompressed || NInoEncrypted` `-EOPNOTSUPP` sites
  (`core/vfs/file.c:53` trim, `:231` setattr-size, `:531` fallocate);
  each gains `|| NInoWofCompressed(ni)`, plus the new guards
  (`do_write` in `core/vfs/api.c`, the `ntfs_vfs_setattr` size path
  via `ntfs_setattr_size`). The fork has NO `llseek`/`fiemap`/`mmap`/
  direct-I/O/`bmap`/`swap` operations at all, so upstream's guards
  for those have no fork equivalent and nothing to port — the
  fork's only read entry is `ntfs_read`/`do_read` and its only
  write entry is `ntfs_write`/`do_write`.
- Fork divergence found at port time (round 42): upstream's single
  read hook in `ntfs_read_folio` suffices upstream because the
  kernel read path always goes through the page cache. The fork's
  `do_read` (`core/vfs/api.c`) has two more paths that bypass it —
  `resident_read()` for resident `$DATA`, and
  `ntfs_vfs_direct_read()` for page-aligned mid-ranges — and an
  all-hole WOF file's read takes a third (the `memset` zeros path
  when `initialized_size` is 0, never touching a folio). The
  detection commit therefore refuses in `do_read` itself, next to
  the encrypted check, and keeps the `ntfs_read_folio` hook as
  defence in depth for the folio entry point.
- The `bdev-io.c` hunk does **not** port (Linux API rename, no fork
  equivalent) — record as not-applicable in the triage row.
- `ntfs_wof_free_workspaces()` is called from the module-exit path
  upstream (`super.c`); the fork's equivalent is the volume-teardown /
  library-unload path — wire it to the same place the fork frees its
  global compression buffers (`ntfs_cb_lock` in `compress.c`), not to
  a Linux-only exit function.

## 6. Crash-safety story

WOF is read-only in the driver, so there is **no journal class** for it
and no WOF record type. The crash-safety argument is that the feature
cannot make a volume worse, in four parts:

1. **The read path writes nothing.** Chunk reads are pure `ntfs_bdev_read`
   calls; decompression writes only to workspace scratch and page-cache
   folios. A crash mid-read leaves nothing behind — there is no partial
   state to replay, and replay treats a volume with WOF files exactly
   like one without them.
2. **Every mutation path refuses.** Writes, size changes, fallocate,
   mmap, direct I/O, `SEEK_HOLE`/`SEEK_DATA`, fiemap and bmap all return
   `-EOPNOTSUPP` before touching anything (§3). A WOF file's content
   can only change on Windows; the driver never rewrites a chunk, a
   chunk-table entry, or the reparse payload.
3. **The flags guard is the safety-critical piece.** `ntfs_validate_fattr`
   (`ea.c`) refuses any `system.ntfs_attrib` write that would clear
   `FILE_ATTR_SPARSE_FILE` or `FILE_ATTR_REPARSE_POINT` on a WOF file,
   and the fattr upper-byte preservation stops a `$LXMOD`-style write
   from clobbering the upper flag bytes. Clearing either flag would
   orphan the `WofCompressedData` stream and present the unnamed
   stream's zeros as content — the same silent-wrong-data hazard §2
   describes, caused by a metadata write instead of a read. The guard
   must land with the parse step (step 5), not with `wof.c`.
4. **Untrusted on-disk data is bounded.** The chunk table is attacker-
   controlled (any volume can carry it). Every bound upstream checks
   must port with it: `off[1] > off[0]`, `off[1] <= chunk_data_size`,
   `chunk_size <= decomp_size`, `chunk_size != 0`, table size vs
   `data_size`, single-chunk `chunk_data_size <= decomp_size`, and the
   sector-buffer size check. Violations return `-EINVAL`; the volume
   stays mounted and the file unreadable. Inside the decompressors the
   same rule holds: `lz_copy` validates offset/length against the
   output window, the Huffman table builder has the defensive
   `decode_table_size` bound, and bitstream overrun reads as zeroes.
   A corrupt chunk table or chunk must never produce an out-of-bounds
   read or write — the tests in §7 must cover each bound with a
   crafted fixture, not just the happy path.

Lock ordering (step 8's shape): the workspace mutex is per-format
global; the chunk reads (which take `runlist->lock` and, for resident
streams, `base_ni->mrec_lock`) happen **outside** it, and the lock is
taken only around decompression. The intermediate step-6 shape nests
those locks inside the workspace mutex — correct, but contended; step 8
removes the nesting. Either way the driver's existing order
(`mrec_lock` → `runlist->lock`) is preserved, and no folio lock is ever
taken under the workspace mutex in phase 1 (the deferred direct path
would take neighbouring folio locks — it must re-check ordering before
it lands).

**What the journal never sees.** The §1.2 journal carriers (create,
truncate, setattr, xattr, compressed-write) never touch the
`WofCompressedData` stream: a chmod on a WOF file goes through the
§2.2 ACL path (journaled `$SDS` work, same as any file) and does not
touch the compressed stream; a size change is refused before any
carrier begins. There is no WOF carrier to design.

## 7. Test plan

New suite `core/tests/test_wof.c`, registered in the top-level
`CMakeLists.txt` next to `test_compress` and in ctest. Fixture builder
`tools/mkfixtures/patch_wof.py` (Python, following the existing
`patch_reparse.py` / `patch_short_sdh.py` pattern): takes a scratch
image and adds a WOF file — reparse point with a chosen format/version/
provider, unnamed sparse `$DATA` of a chosen logical size, named
`WofCompressedData` stream with a chosen chunk table and chunk payloads
(`add_wof_stream`, round 47 — see §8 for the patcher-owns-the-stream
decision). Fixture-preparing tests must carry the `have_fixture` guard (round-39
lesson: macOS CI runs ctest before building fixtures).

- **T1 routing (discriminating).** A WOF file with *stored* chunks
  (compressed size == decompressed size, copied verbatim — no encoder
  needed) reads back its plaintext. Negative control: with the routing
  reverted the same read returns zeros (the current behaviour) — the
  test must fail on the unpatched tree, not merely pass on the patched
  one.
- **T2 codecs.** Real XPRESS4K / XPRESS8K / XPRESS16K / LZX chunks
  decode byte-identical. **Decided in round 47: hand-crafted streams,
  no blobs, no Python encoder.** The test builds the streams itself
  (`build_xpress_run`, `build_lzx_verbatim_run` via a 16-bit-LE
  MSB-first bitwriter in `core/tests/test_wof.c`): XPRESS runs of
  `A`/`B` from the round-43 header + bit pattern, LZX verbatim blocks
  with a 2-symbol maincode (one literal + symbol 256). The LZX
  maincode is 496 symbols (256 literals + 30 offset slots x 8 length
  headers) — the second half is 240 symbols, not 256; emitting 256
  misaligns the stream by 16 bits. An LZX uncompressed (stored) block
  can never pass through `wof.c`: it is 32,784 bytes out for 32,768
  in, which trips the chunk-size check (`chunk_size > decomp_size`
  → `-EINVAL`); stored blocks work only at the lib level. The
  fixture itself is built by the patcher, not the test (see §8):
  the driver writes the stream bytes through the public API, then
  `patch_wof.py` `add_wof_stream` re-homes the clusters into the
  named stream.
- **T3 chunk-table validation.** Each bound in §6(4) gets a crafted
  corrupt fixture (backwards offsets, offset past end of stream, chunk
  bigger than its decompressed size, zero-size chunk, table bigger
  than the stream, single chunk bigger than the file): read returns
  `-EINVAL` and the volume stays mounted.
- **T4 unknown version/format/provider.** WOF payload with an unknown
  version, a WIM provider, or an unknown format: inode loads fine,
  read returns `-EOPNOTSUPP`, no crash.
- **T5 write refusal.** Write, truncate, fallocate, mmap and direct
  I/O on a WOF file all return `-EOPNOTSUPP` and the content is
  unchanged afterwards.
- **T6 resident WOF.** Small file with a resident `WofCompressedData`
  stream reads correctly; resident chunk-table reads do not take the
  runlist lock path. Landed in round 48 as `test_wof_resident`
  (`core/tests/test_wof.c`, `test_wof` 8645/0): stored 100-byte,
  XPRESS 512-byte and LZX 512-byte single-chunk files read back
  exactly (whole + mid-chunk partial), a resident stream whose single
  chunk is bigger than the file reads `-EINVAL`, writes stay refused,
  and ntfsck passes the fixture. The patcher gained
  `add_wof_stream_resident` (`tools/mkfixtures/patch_wof.py`): the
  stream bytes come from a side file, never from a cluster, and the
  resident value offset is 8-aligned (0x40, not 0x3A — ntfsck
  rejects a misaligned value offset). Two limits, both honest:
  the real codecs need a 512-byte file, because the XPRESS chunk
  carries a 256-byte Huffman table and the LZX verbatim block a
  ~126-byte header, so for a 100-byte file the chunk is bigger than
  the file and the new `decomp_size` bound (correctly) rejects it;
  and no multi-chunk resident case exists, because the smallest
  2-chunk XPRESS stream is ~1029 bytes and cannot fit the free
  space of a 1024-byte MFT record — the resident chunk-table read
  path is therefore covered by inspection, not by a test (its
  `ntfs_attr_lookup` idiom under `mrec_lock` is shared with
  `ntfs_read_folio_resident`).
- **T7 spanning.** A file with 8 KiB / 16 KiB / 32 KiB units on 4 KiB
  pages (chunks spanning 2/4/8 folios), plus a short tail chunk, reads
  correctly — this is the test that pins the fallback path.
- **T8 flags guard.** Clearing `SPARSE_FILE` or `REPARSE_POINT` via
  `system.ntfs_attrib` returns `-EPERM`; the flags on disk are
  unchanged.
- **T9 lock rework (step 8).** Concurrent readers of WOF files do not
  serialize on the workspace mutex — a timing assertion in the shape
  of upstream's measurement (8 MiB file, lock hold time dominated by
  I/O before, by decompression after), or, if timing proves flaky
  under load, a structural test (reads complete while another reader
  is blocked in I/O). Do not ship a flaky timing test; prefer the
  structural one. Decided in round 49: structural test
  `test_wof_concurrent` (`core/tests/test_wof.c`, 42 checks) — two
  pthreads read two 1 MiB XPRESS4K files (all-'A' vs all-'B'
  plaintext, so any input-buffer aliasing is detectable) on one
  volume in 3 fresh-mount rounds, so every read decompresses cold;
  per-thread failure counters (the shared `CHECK` globals are not
  thread-safe). The test passes on pre-rework code too (serialized,
  but correct); discrimination is the hybrid negative control
  (lock-per-chunk with the shared `ws->input` restored), which
  fails 3/3 with data mismatches — and the race also corrupts the
  chunk-table parse, leaving the volume dirty so the next mount is
  refused. Two test-design traps found in the round: a repeated
  whole-file read hits the page cache and never reaches `wof.c`
  (hence the fresh mount per round), and the control's shared
  buffer must be sized for the largest workspace (lzx32k, 33280
  bytes), not the first caller's. `test_wof` 8687 checks, 0
  failures.
- **Page-size matrix.** T1, T2, T7 run under both `NTFS_PAGE_SHIFT`
  12 and 14. A folio holding four 4 KiB chunks must not confuse the
  chunk loop.

## 8. What this design does not decide

- **Direct decode** (D4) — deferred optimization, shape sketched in
  §5.2. Needs the lock-ordering re-check in §6 before it lands.
- **Codec-fixture source** (T2) — decided in round 47: hand-crafted
  streams in the test, no blobs, no Python encoder (see §7 T2).
- **Fixture ownership — decided in round 47: the patcher owns the
  stream.** The `WofCompressedData` stream is built by
  `tools/mkfixtures/patch_wof.py` (`add_wof_stream`), not by the
  test. The driver does public-API work only (write the stream bytes
  into the unnamed `$DATA`, which allocates the clusters); the
  patcher does offline surgery (re-home those clusters into the
  named stream verbatim, restore the unnamed `$DATA` as a sparse
  hole of the logical size, add the reparse point). No `$Bitmap`
  changes — the clusters were already allocated. This follows the
  fork's fixture philosophy (driver does public-API work, patcher
  does offline surgery) and the design's anticipation that
  `patch_wof.py` would gain stream creation when the decompressor
  landed. Two sparse-file layout rules the patcher must honour,
  both learned from a driver-made sparse file and ntfsck: the
  unnamed `$DATA`'s `allocated_size` is the hole range rounded up
  (holes count — `0` trips libntfs's VCN-coverage check), and its
  mapping pairs start at `mp_ofs` 72, leaving 0x40 for
  `compressed_size` 0 (a runlist at 0x40 overlaps that field and
  ntfsck reads the hole bytes as the allocated size).
- **WIM-provider files** — out of scope; they stay `-EOPNOTSUPP`
  (unknown provider → `block_size_bits` 0 → read refuses).
- **WOF compression (writing)** — out of scope, permanently unless a
  later design re-opens it. Nothing in this design precludes it, but
  it would need a journal class for the `WofCompressedData` stream
  and a chunk-table allocator, which is a feature of the same size
  again.
- **The `f2b2aeeaadce` large-pages item** (16 KiB pages need a
  page-size design decision) is orthogonal: WOF works under both page
  sizes via the fallback path, and does not depend on that item.

## 9. Sequencing and effort

Port order is §4 steps 1–8. Steps 1–3 are new files with no users
(low risk, mostly mechanical). Step 4 is the only one touching live
compression code (guarded by the unchanged `test_compress` suite).
Step 5 is the behaviour change that matters most to users (silent
zeros → loud refusal). Step 6 is the bulk of the new code (757-line
`wof.c` plus the routing and guards). Steps 7–8 are refinements of
step 6. The design doc itself is this file; the triage rows for the 9
commits move `needs-work` → `ported` (or `not-applicable` for the
`bdev-io.c` hunk) as their steps land, and `docs/GAPS.md` §5.3 carries
the running tally.

Related prior work: §1.2 Phase 3 compressed-write journaling
(`docs/JOURNAL-DESIGN.md`, step 3) is the closest neighbour — it
establishes the all-old/all-new crash contract for LZNT1-compressed
writes. WOF reuses its *read* vocabulary (compression units, runlist
walks, `ntfs_bdev_read`) but needs none of its journal machinery,
because WOF files are never written by this driver (§6).
