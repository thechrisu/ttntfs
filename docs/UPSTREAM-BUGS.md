# Known defects

Two ledgers, two numbering schemes, because they need different actions:

* **U1-U7** are bugs in the vendored Linux 7.1 `fs/ntfs` source. They are worth
  reporting upstream once reduced to kernel reproducers, and each is worked
  around or fixed here behind a `PORT:` comment marking the divergence.
* **5-16** are defects in this port, its ABI or its tooling, found mostly by the
  test suites written on 2026-09-14. The sequence starts at 5 because these two
  lists were one list until the upstream table grew past four rows; the numbers
  are referenced from commit messages and test comments, so they stay as they
  are.

Every open finding is pinned by a test that fails when the behaviour changes, so
fixing one means updating the test that documents it.

## Upstream: Linux 7.1 `fs/ntfs`

| # | Where | Symptom | Ours |
|---|---|---|---|
| U1 | `ntfs_mark_quotas_out_of_date` (`quota.c`) | Looks up `$Quota` under the `$I30` index and reads the key as data | Skipped on our mount path |
| U2 | `ntfs_attr_rm` (`attrib.c`) | Returns the freed-cluster count instead of 0 on success, so callers treating nonzero as error fail | Result normalised at the call site |
| U3 | `ntfs_attr_set_initialized_size` on an attribute inode | Maps a stale copy of the MFT record | Re-map after the call |
| U4 | Attribute `pwrite` over a hole | Leaves dirty folios over the hole, later written as data | Zero/invalidate around direct spans |
| U5 | `ntfs_compress_write` (`compress.c`) | Expands the attribute on `pos + count > allocated_size`, never on `> data_size`, so a write into the 64 KiB allocation rounding past EOF writes the block to disk and leaves `i_size` unchanged. The data is unreachable. | Condition changed to `data_size`, under `mrec_lock` as the uncompressed path does. `PORT:` comment at the divergence. |
| U6 | same | `initialized_size` is never advanced on the compressed path, so everything past the old EOF reads back as zeroes though the data is correct on disk. | Advanced to the end of what was written, once the loop completes, so a failure still leaves a size to roll back to. |
| U7 | `ntfs_write_cb` (`compress.c`) | The `allzeroes` shortcut returns before the punch-hole call, so writing zeroes over a block that holds data leaves the old contents. | `cb_is_allocated()` walks the run list: hole-blocks keep the fast path, allocated blocks punch. An unmappable run list counts as allocated, because a needless punch wastes a write while a skipped one loses data. |
| U8 | `NTFS_B_TO_SECTOR()` and `ntfs_bytes_to_sector()` (`ntfs.h`) | Shift by `sb->s_blocksize_bits`. Both results only ever reach `bio->bi_iter.bi_sector`, which the block layer defines in **512-byte units** whatever the device's logical block size is. `parse_ntfs_boot_sector()` raises `s_blocksize` to `vol->sector_size`, so on a volume whose sector size is not 512 the writer shifts by more than the reader and every metadata bio lands at `offset / (s_blocksize / 512)` -- one eighth of its intended place on 4Kn, straight over `$MFT` records 0-5. Upstream contradicts itself two functions later: `ntfs_write_mft_block()` compares `bio_end_sector(bio) >> (cluster_size_bits - 9)` against an LCN, which is only right in 512-byte units. | Both shift by `SECTOR_SHIFT`. `PORT:` comments. |
| U9 | `ntfs_sync_mft_mirror()` (`mft.c`) | Builds the mirror offset from the record's offset *inside its folio* and drops `folio->index` entirely. Invisible while several records share a page, which is every volume with 1024-byte MFT records; on 4Kn, `mkntfs` makes 4096-byte records, one per page, so the in-folio offset is 0 for all of them and every mirror copy is written onto slot 0. | Offset includes `(u64)folio->index << PAGE_SHIFT`. `PORT:` comment. |

U5-U7 were confirmed present verbatim in `upstream/linux-v7.1/fs/ntfs/compress.c`: the only differences between it and `core/ntfs/compress.c` are folio and bio accessors. They are Linux bugs, not porting bugs.

Found 2026-09-12 by the vfs stream; verified by `tools/run-tests.sh write`.

## This port: found 2026-09-14 by the new test suites

In our own code, our ABI or our tooling rather than upstream.

| # | Where | Symptom | Status |
|---|---|---|---|
| 5 **FIXED** | `core/ntfs/time.h` `ntfs2utc()` | Any pre-1970 instant that is not on a whole second comes back **denormalised**: `div_s64_rem` truncates toward zero, so `tv_nsec` is negative. NTFS tick 1 reads back as `tv_sec = -11644473599, tv_nsec = -999999900`. The value is arithmetically right and round-trips, so nothing on disk is harmed, but `struct ntfs_timespec` goes straight out over the public ABI to FSKit, which will assume `0 <= nsec < 10^9`. Hits any file Windows stamped before 1970: restored archives, deliberately backdated files. | **FIXED** 2026-09-14. `core/ntfs/time.h` is byte-identical to upstream, and upstream is not wrong to leave it: in the kernel the value only ever goes back through `utc2ntfs()`, which is exact for either representation. It matters here only because we copy the struct into `struct ntfs_timespec` and hand it over the public ABI, so the fix is port-level and carries a `PORT:` comment. Borrows a second when the remainder is negative; round trip re-verified at the ticks either side of both the 1601 and 1970 epochs, where the sign flips. |
| 6 **FIXED** |`core/include/ntfscore.h` | The `ntfs_setxattr()` comment names `XATTR_CREATE` and `XATTR_REPLACE` and **defines neither**. The core is built against `platform/include/linux/xattr.h`, where they are 1 and 2; Darwin's `<sys/xattr.h>` uses **2 and 4** for the same names, and `fskit/Bridge/NTFSExtension-Bridging-Header.h` hardcodes `0x1`/`0x2` as a third copy. A caller who includes the system header and means CREATE passes 2, which the core reads as REPLACE and fails with `ENOATTR`; one who means REPLACE passes 4, which reads as no flags and silently creates. | **FIXED** 2026-09-14, and there were **five** copies, not three: the fifth was `tools/ntfscli/main.c`, which defined Darwin's 2/4 **and** included `<sys/xattr.h>`, so anyone adding a `--create` option would have reached for the obvious name and got a silent REPLACE. FSKit's own `FSSetXattrPolicy` also numbers mustCreate=1 and mustReplace=2, identical to the core's by coincidence. The numbers now exist once, in `core/include/ntfs_xattr_flags.h` -- a separate file because `platform/include/linux/xattr.h` must derive from it and cannot include `ntfscore.h` (the public names collide with `core/ntfs`'s internal ones). Three guards: `_Static_assert` in `api.c`, which is the one translation unit that sees both spellings; another in `test_names.c` pinning that our values differ from Darwin's and that Darwin's CREATE is our REPLACE; and behavioural checks. Introducing a drift now fails the build. |
| 7 **FIXED** | `core/vfs/namei.c` `__ntfs_link` | **There is no 1023 hard-link cap.** `docs/PORTING.md` and this project's notes have referred to one; no such check exists anywhere in `core/` or `platform/`, and 1100 links were created successfully with `ntfsck -n` clean afterwards. `link_count` is a `__le16` incremented without a bound. Whether NTFS needs a cap is a separate question, but the documented one is not implemented. | **FIXED** 2026-09-14, and the finding was half wrong. No cap existed, correctly. But the 1023 came from `fskit/NTFSExtension/NTFSVolume.swift`'s `maximumLinkCount`, present since the first scaffold commit and enforced nowhere -- `docs/PORTING.md` never mentioned it. The right number is **1024 total**: Microsoft documents `CreateHardLinkW` as capping at 1023 *additional* links, past which Windows returns `ERROR_TOO_MANY_LINKS`. It is driver policy, not structure (`$FILE_NAME` spills into extents via `$ATTRIBUTE_LIST`, and the on-disk field holds 65535). ntfs3 uses 4000 and ntfs-3g has none, so both build volumes Windows cannot extend; we chose Windows interop. Now `NTFS_LINK_MAX` in `ntfscore.h`, enforced in `ntfs_link()` with `-EMLINK`, with the Swift pathconf reading the same constant rather than keeping a second copy. Deliberately **not** in `__ntfs_link()`, which `ntfs_rename()` also uses: a cap there would refuse renaming a file that sits at the limit even though the net count is unchanged, and the test asserts that rename still works. |
| 8 **FIXED** | `core/vfs/api.c` symlinks | `ntfs_write()` on a symlink inode succeeds and writes to its `$DATA` stream, while `getattr` reports `size` as the target length, so the two disagree. Not asserted either way: it was not possible to establish which behaviour is intended. | **FIXED** 2026-09-14. Characterised further first: the write persists across unmount, `ntfsck` stays clean, and `readlink` still works, because the target lives in `$REPARSE_POINT` rather than `$DATA`. So it was not corruption but a stray stream nothing reads plus an ABI self-contradiction. `ntfs_read`, `ntfs_write`, `ntfs_truncate` and `NTFS_SETATTR_SIZE` now return `-EINVAL` on a symlink, which is what Linux gives for an operation a file type does not have; mode and timestamps stay settable. Checked first that nothing legitimate needs the path: macOS resolves symlinks above the extension, and `ntfs_symlink` builds its target through `do_create`. |

## Compressed writes: three data-loss bugs (2026-09-14)

Found by `core/tests/test_compress.c`, the first thing ever to write to a
compressed file through this driver. **All three report success to the caller**,
and all three are pinned by tests marked `BUG:` so that fixing one fails the
test that documents it. `ntfsck` is clean in every case: the results are legal
NTFS, just not what the writer asked for.

Together they meant **appending to a compressed file did not work at all**
through the public ABI. All three are fixed as of 2026-09-14 and appending is
covered end to end by `test_compress.c: append`: 40 sequential 7000-byte writes
at EOF, a size that is no factor of 64 KiB, so the run crosses a block boundary
at every offset within a block -- inside the allocation rounding, exactly on it,
and past it -- compared byte-for-byte after a remount.

| # | Where | Symptom |
|---|---|---|
| 9 **FIXED** (= U5) | `ntfs_compress_write`, `core/ntfs/compress.c` | Expands the attribute only when `pos + count > allocated_size`, never on `> data_size`. A compressed file's allocation is rounded up to the 64 KiB block, so a write into that rounding **returns success, re-encodes the block, writes it to disk, and leaves `i_size` unchanged**. The bytes are on the platter and permanently unreachable. Measured on a 102400-byte file with 131072 allocated: `ntfs_write(ni, buf, 8192, 102400)` returns 8192 and the file is still 102400 bytes. |
| 10 **FIXED** (= U6) | same | `initialized_size` is never advanced on the compressed path. When a write does pass `allocated_size`, `ntfs_attr_expand` moves `data_size` and nothing touches `initialized_size`. Confirmed on disk with `ntfsinfo`: `Data size: 201000 / Initialized size: 102400`. Everything past the old EOF reads back as zeroes, before and after a remount, though the compressed data is correctly written. |
| 11 **FIXED** (= U7) | `ntfs_write_cb`, same file | The `allzeroes` branch does `goto out` with `err = 0` **before** `ntfs_non_resident_attr_punch_hole`. Writing 64 KiB of zeroes over a block that holds data returns 65536 and the previous contents read back byte-for-byte after a remount. Correct and cheap when the block was already a hole; data loss when it was not. |

Minor, not pinned: `ntfs_compress_write` returns `int` but assigns a `size_t`
byte count, so a single write above 2 GiB would overflow the return.

What does work, verified byte-for-byte after remount and `ntfsck`-clean:
in-place overwrite of compressed files (compressible, incompressible via the
store-raw fallback, unaligned tails, writes straddling and spanning compression
blocks) and resident-to-non-resident growth. The sparse read, seek and
`fallocate` paths are consistent.

## Error handling: three findings from fault injection (2026-09-14)

Found by `core/tests/test_faults.c`, the first fault injection this project has
had. All three were pinned as bugs; all three are fixed as of 2026-09-14 and
every pin now asserts the correct behaviour instead. Each one was reproduced
first, inverted and watched to fail, then fixed.

| # | Where | Symptom | Status |
|---|---|---|---|
| 12 **FIXED** | `core/vfs/file.c` `ntfs_fsync`, `core/ntfs/super.c` `ntfs_sync_fs` | **A failed device flush is silently dropped.** With the barrier refused, `ntfs_fsync()` and `ntfs_volume_sync()` both return **0**. fsync's entire contract is broken: the caller is told the data is on stable storage while it sits in a volatile write cache, which is exactly the case a power cut then loses. Both call sites discard the return (`blkdev_issue_flush(...)` with no assignment). | **FIXED** 2026-09-14 by keeping the return at both call sites, with a `PORT:` comment at each. Two corrections to the finding as written. (a) The reason given for it being ours was wrong: `blkdev_issue_flush()` does not return `void` in a 7.1-era kernel, it returns `int`, and ext4 and xfs both check it -- so the dropped return came over verbatim from upstream and is upstream's bug as much as ours. The vendored tree carries only `fs/ntfs`, so this cannot be confirmed against `upstream/` here; it is the reason the divergence is marked `PORT:` rather than silently matched to upstream. (b) Implementing the `errseq_t` path instead would **not** have fixed it: `errseq_t` carries *writeback* errors (`mapping_set_error()` during page writeback), and a refused device barrier never enters it in Linux either. The port already has that path in the simpler per-mapping form -- `address_space.wb_err`, drained by `filemap_write_and_wait()` -- so `sync_blockdev()` already returns writeback errors and nothing was missing there. The live divergence in `docs/progress/platform-review.md` stays, with a note on its scope. |
| 13 **FIXED** | `core/vfs/super_glue.c` | **`ro_reason` is never set when errors force a read-only switch.** After every metadata write is refused the volume correctly drops to read-only, but `ntfs_volume_get_info()` reports `ro_reason = NTFS_RO_NONE`. `NTFS_RO_ERRORS` exists in the ABI for exactly this and nothing assigns it, so the menu bar tells the user their disk went read-only for no stated reason when the true reason is failing hardware and they should copy data off now. | **FIXED** 2026-09-14. The reason ladder runs once, inside `ntfs_mount()`, before anything can fail, so the fix is in `ntfs_volume_get_info()`: a volume that is read-only now with `ro_reason == NTFS_RO_NONE` can only have got there through `ntfs_handle_error()` (`errors=remount-ro`), which is `NTFS_RO_ERRORS` by definition. Checked that this is the only way: every other `s_flags \|= SB_RDONLY` in the tree runs inside `ntfs_fill_super()`, before the ladder, and the port always enters `fill_super` read-only so those branches are dead anyway. The reason is latched into the handle because the switch is one-way for the life of the mount, and a mount that was already read-only for a stated reason keeps that reason. Two changes on the Swift side, because the core reporting it is no use if nothing shows it: `MountStatus.reasonText(7)` now leads with the action ("Copy your files off this volume now, then check it in Windows with chkdsk /f") instead of naming the error, and `NTFSVolume.synchronize()` calls a new `noticeReadOnlySwitch()` -- nothing called back to the extension when the core switched, so the menu bar kept showing the mount-time status forever. A sync is the first thing that happens after a failed write. |
| 14 **FIXED** | mount path | **An I/O error at mount is reported as `-EINVAL`.** A read failure on the boot sector, on `$MFT` record 0, or on the root directory's record all return `-EINVAL`, the same errno as a genuinely non-NTFS partition, and the log says "Not an NTFS volume". A user with a dying disk or a flaky cable is told their partition is not NTFS, which is the sentence that makes people reformat. `-EIO` is the honest answer. `$MFTMirr` is the one case that behaves, returning `-EROFS`. | **FIXED** 2026-09-14. The errno is not lost in one place: `ntfs_fill_super()` funnels every failure through one `return -EINVAL`, and the helpers above it return `bool` (`load_system_files`) or `NULL` (`read_ntfs_boot_sector`), so no errno ever exists to lose. Rather than unwind those signatures through upstream-derived code, the *device* now says whether it failed: `struct ntfs_bdev` gained a sticky `io_err`, set by `ntfs_bdev_read()`/`ntfs_bdev_write()` when `ops->pread`/`pwrite` fails or transfers short, and `ntfs_mount()` clears it before each attempt. `ntfs_fill_super()`'s single exit then returns `-EIO` when the device reported an error during the attempt and `-EINVAL` otherwise, with a `PORT:` comment. Deliberately **not** set by the wrapper's own range check, which means the caller asked past the end of the device -- not that the device is failing. `-EINVAL` staying put for a partition that is not NTFS is the load-bearing half, because Disk Arbitration reads it as "offer this disk to another driver": `test_not_ntfs_is_einval` pins it over a zeroed image and over a FAT-shaped boot sector, both on a device that never fails a read, and it was confirmed to catch an over-broad fix (widening the condition to "any block device" makes both cases fail). |

Verified not to be problems: `ntfs_volume_sync` returning 0 after a data write
failure is correct, because fsync already reported it and errors report once; a
torn buffered write returning the full count is correct, and the following sync
does report `-EIO`. **No injected fault left a volume `ntfsck` called dirty**,
and no failed mount wrote a single byte, checked with a fingerprint of the whole
image before and after.

## Finding 15 **FIXED**: any sector size but 512 destroyed the volume on the first write

The most serious defect found on 2026-09-14, by `core/tests/test_geometry.c`.

A volume whose logical sector size is 1024, 2048 or 4096 bytes mounted, read
correctly, and is then destroyed by the first metadata write. One `mkdir` is
enough: MFT records 0 to 5 come back freshly formatted -- record 0 with
`link_count` 0 and `bytes_in_use` 0x50, record 5 all zeroes -- and `ntfsck`
then says `Failed to load $MFT(0), recover from $MFTMirr`. Reproduced
independently outside the test: format with `mkntfs -s 4096 -c 4096`, confirm
`ntfsck` clean, mount read-write, one `mkdir` returning 0, volume unmountable.

Isolated carefully:

* a read-only mount is clean; a read-write mount that changes nothing is clean;
  the first MFT record allocation is what does it
* **not** the block layer: forcing `logical_block_size` to 512 on a 4Kn volume
  corrupts it identically
* **not** the MFT record size: sector 512 with 1024-byte records is clean,
  sector 1024 with 1024-byte records is not
* the one variable is `vol->sector_size`, which mount hands to
  `sb_set_blocksize()` (`core/ntfs/super.c`)

**FIXED 2026-09-14** (commit 2f7adcc). It was **two** unit errors, both
upstream's, now U8 and U9 in the table above: bio sector numbers divided by the
filesystem block size instead of 512, and the MFT mirror offset dropping the
page index. A single `mkdir` produced 38 device writes stepping by 512 instead
of 4096, straight across `$MFT` records 0-5 -- which is why forcing
`logical_block_size` to 512 changed nothing (mount puts it back) and why the
record size alone looked innocent.

The read-only guard in `super_glue.c` is gone and `write_clean` is true for
every geometry in `test_geometry.c`, so the suite tests the real thing rather
than the protection: 337 checks became 672, including byte-level assertions on
`$MFT` records 0-5 and on `$MFTMirr` against `$MFT`.

Verified three ways, because removing that guard exposes real hardware. At
512/512, 1024/1024, 2048/2048, 4096/4096 and 4096/64K: payload written through
the driver, unmounted, **remounted**, read back byte-for-byte identical, with
`ntfsck -n` clean each time. Then read again with ntfsprogs' own `ntfsls` and
`ntfscat`, a different implementation, which extracted the same bytes -- so this
is not our reader agreeing with our writer. Reverting both helpers to upstream's
shift produces 35 failures including the byte-level MFT assertions.

**Who this affected.** Fewer disks than it appears. NTFS records only the
logical sector size, so a 512e disk -- physically 4 KiB, logically 512, which is
most external SSDs -- is byte-identical to a 512n one and was never at risk. The
exposure was true 4Kn disks and volumes deliberately formatted with a larger
sector. `test_geometry.c` also pins a 512-sector volume on a 4 KiB-block device
as refused at mount with `-EINVAL`, which is the other half of that story.

## Finding 16 **FIXED**: an unaligned load in the LZ77 encoder

`ntfs_hash()` in `core/ntfs/compress.c` read `*(const u32 *)p` from an unaligned
pointer, with an upstream comment saying unaligned access is allowed. It is
allowed by the hardware and it is still undefined behaviour by the C standard,
so UBSan reports it -- and once `ctest under UBSan` became a CI stage on
2026-09-14 with `-fno-sanitize-recover`, it aborted `test_compress` and turned
the pipeline red.

**FIXED** the same day with `get_unaligned_le32()`, which is the memcpy form the
compiler folds back into a single load, so it costs nothing and makes the
little-endian assumption explicit rather than implied. Upstream bug, `PORT:`
comment at the divergence.

Worth noting how this was found: the agent that met it said plainly that it had
left it alone and not recorded it. It surfaced only because the whole set of
agent reports was re-read against what had actually been done.

## Finding 17 **FIXED** (one property unproven): journal replay was unreachable, and misreported a refused barrier

Found 2026-09-14 on the first real dirty volume this feature has ever met: a
Windows 10 v2.0 journal on a USB stick. Two distinct defects, one fixed.

### 17a: the one-shot request was eaten by the read-only probe **FIXED**

Disk Arbitration loads the extension **twice** for one mount: a probe instance
with a read-only handle, then a serving instance with a writable one, in a
different process. `loadResource` consumed the app's one-shot replay request in
whichever arrived first. That was always the probe, which then refused the very
work it had claimed, because `ntfs_logfile_replay_device()` returns `-EROFS` on
a read-only device. The serving instance found nothing pending.

Measured: pid 41749 `(ro)` took the request; pid 41750, the one that could have
acted, never saw it. So **the Replay Journal button had never done anything, on
any volume, ever** -- and silently, because the refusal was logged by an
instance that was about to be torn down.

Fixed in `NTFSFileSystem.loadResource`: one-shot requests are only consumed on a
writable handle. The hibernation discard request had the identical bug and the
identical fix. Verified: the writable instance now takes the request and the
core logs its result.

### 17b: a failed *barrier* was reported as a part-way failure — **FIXED**, one part still unproven

Corrected 2026-09-14, a few minutes after it was first written here. The first
account said replay "failed part-way" and "left the volume modified", implying
writes were abandoned mid-flush. **That was wrong**, and the correction matters
because the original reading was considerably more alarming than the truth.

The `-EIO` did not come from a write. It came from the final barrier:

    [bdev] flush: Error Domain=NSPOSIXErrorDomain Code=5 "Input/output error"

`ap_sync` -> `bdev_sync` -> `fskit_flush` -> `metadataFlushWithError:`. Every
redo write had already landed. `chkdsk /f` on the volume afterwards reported no
problems, which corroborates that the replay completed correctly rather than
half way.

And the flush failure is not specific to replay: **20 flush errors in 45 minutes**
on that USB stick. This is the same defect recorded during the performance work
-- `metadataFlush` fails on USB devices on this machine and succeeds on
disk-image-backed ones -- which was deliberately left alone at the time because
"whether a device that refuses to flush should fail the operation or merely warn
is a data-integrity decision for the user". It now also makes a successful
replay report itself as a possible corruption.

Both defects below were fixed on 2026-09-15; the third item is not a defect but
an unproven property, and it is the only part of this finding still open.

The real defects here were:

1. **The message was wrong and frightening.** A failed barrier means "this may
   not be durable yet", not "your volume may be inconsistent; run chkdsk".
   **FIXED**: `struct ntfs_log_replay_result` gained `flush_failed`, set only
   when every write succeeded and the barrier did not, and the repair layer now
   says the replay was written but could not be confirmed, the journal is
   unchanged, and the work will be redone. Covered by
   `test_flush_failure_is_not_a_partial_write`.
2. **The underlying flush failure was unaddressed. FIXED**, and it was ours:
   `FSResource.h` says `metadataFlushWithError:` flushes what was written with
   `delayedMetadataWriteFrom:`, which this bridge never calls -- every write goes
   through the direct `writeFrom:` path. We were flushing a buffer cache we never
   write to, and failing operations on it. The call is kept (correct for the
   delayed path, free), its failure is logged once per device and not
   propagated, which is what Apple's own FSKit FAT driver does. The cost is
   stated in `fskit/README.md`: FSKit exposes no barrier, so `fsync` cannot
   promise the data has left the device's write cache.
3. **Atomicity is still unproven — the one part of this finding still open.** Nothing here demonstrated a partial write,
   but nothing rules it out either: the flush writes records one at a time, so a
   genuine write error mid-way would leave exactly the state this finding
   originally described. The overlay protects the planning phase only.

What is now known to work, on a real Windows 10 v2.0 journal: the request
reaches the writable instance, the dry run accounts for every record, the writes
land, and Windows subsequently finds the volume clean. What is still unknown is
whether the *content* of those writes is correct -- chkdsk validates structure,
not intent -- and that remains the open part of phase 4.

## Finding 18 **FIXED**: replay refused a record Windows accepts

The first end-to-end phase 4 ground-truth run, 2026-09-15, on a real Windows 10
dirty v2.0 journal (`tools/phase4-capture/captures/run2-dirty.img`, kept).

**The good half.** Our analysis identified exactly the right work. It planned
`InitializeFileRecordSegment` on MFT records 43 and 44; before replay both were
all zeros, and after Windows replayed the same journal record 43 was an in-use
**directory** and record 44 an in-use **file** -- matching the directory and file
created on Windows before the stick was yanked. The engine's understanding of
this journal is correct.

**The bad half.** We never applied any of it. The dry run refused:

    redo: malformed client record at lsn 0x204c8d:
    redo data runs past the end of the record

and `needs_chkdsk` was set, so `--apply` correctly wrote nothing -- verified by
diffing our output against the input: **0 changed regions**. That refusal is also
the `-22` the driver reports when mounting this volume.

**The record, exactly:**

    redo_off 40  redo_len 4  undo_off 40  undo_len 0  data_len 40  lcns 1  target 0x18

`NR_HEADER_SIZE` (32) + `8 * lcns` (8) = 40, so the redo payload begins
immediately after the LCN array, which is sensible framing. But `data_len` says
the record ends at 40, so `40 + 4 > 40` and `lfs_check_client_rec()` rejects it.

**Windows replayed this record without complaint**, so the record is not
malformed -- our validator is too strict, or our `data_len` is short by at least
four bytes.

Two candidate causes, not yet distinguished:

1. **Our reassembly truncates a record that spans a page boundary.**
   `docs/LOGFILE.md` §5 already lists "v2.0 multi-page tail transfers --
   simplified vs fslog.c (page-by-page through `file_off`), inferred" as a known
   simplification. This is the shape that simplification would produce.
2. **Windows' own framing permits redo data beyond the declared length**, and
   reads it from the page buffer without checking. Then the check itself is
   wrong rather than the input.

### Fixed 2026-09-15

`data_len` turned out to be Windows' own `client_data_length`, read straight
from the record header, so the first candidate (our reassembly truncating a
page-spanning record) was **ruled out**. Windows simply writes records whose
redo payload starts at or past the length it declared, and reads that payload
from the page buffer without bounding it by the declared length.

**The first attempt at this fix was wrong, and the way it was caught is worth
keeping.** It extended the buffer and *read* the extra bytes from the page. The
record at `0x204c8d` is 88 bytes -- 48 of header plus the 40 it declares -- and
the next record begins at lsn `0x204c98`, exactly 88 bytes later, so those extra
bytes are the next record's header. Replay duly wrote `0x00204c98`, that
record's own LSN, into the user's file `d/i.txt`, where Windows had written four
zero bytes. Every summary check passed: the directory appeared, the MFT records
matched Windows on every field, `ntfsck` called the volume clean. Only reading
the file's contents showed it.

The payload is not there to be read. **The extension is zero-filled**, which
reproduces Windows byte for byte and never touches a neighbouring record.

The fix reads as far as the record actually reaches instead of as far as it says
it is: `struct lfs_record` gains `data_avail`, the read path sizes the buffer to
`max(client_data_length, redo_off + redo_len, undo_off + undo_len)` under the
same log-size bound the declared length already had, and the two payload checks
bound against `data_avail` rather than `data_len`. The check is not relaxed --
it becomes true by construction, and still refuses anything the log could not
hold.

**Result on the real journal.** The plan went from 6 operations to 8: the record
at `0x204c8d` decodes as `UpdateResidentValue` on MFT record 44, and `0x204cae`
as `UpdateFileNameRoot` on record 43. `--apply` then wrote 2 MFT records and 2
clusters and rewrote the restart pages clean, and `ntfsck -n` calls the result
clean.

**Compared against Windows' replay of the same journal**, our output matches:

| | ours | Windows |
|---|---|---|
| record 43 | seq 1, links 1, in-use **dir**, 432 bytes used | identical |
| record 44 | seq 1, links 1, in-use **file**, 296 bytes used | identical |

Record 44 is the decisive one: **only 2 bytes differ, at +0x1fe and +0x3fe**,
which are the two update-sequence fixup slots and differ on every write by
definition. Everything else is byte-identical, including the `$LogFile` LSN
stamp of `0x204c8d`. `d/i.txt` reads back `00 00 00 00` on both. Record 43 differs more because Windows mounted the volume after
replaying and wrote the directory again -- its LSN advanced to 0x20508b and its
USN bumped from 2 to 3, which is ordinary mount activity rather than a
disagreement about the journal.

**Do not simply delete the check.** It exists to stop a read running off the end
of a buffer. The fix has to either recover the missing bytes (if they are in the
page) or treat the payload as absent rather than failing the entire replay.

Also fixed here, and worth keeping regardless: `lfs_check_client_rec()` now
reports **which** of its six checks failed. It previously said only "malformed
client record", which was the sum total of the evidence for a rejection that
turned out to be wrong.

## Finding 19 **FIXED**: replay refused an index block it had written itself

Phase 4 scenario C, 2026-09-17. The first capture to exercise directory index
recovery, and it found a real limit.

**The capture.** 25 deletes and 25 creates issued against an 80-entry directory
on Windows 10, with the stick pulled mid-loop. 448 records, ten operation types,
including 28 `AddIndexEntryAllocation` and 26 `DeleteIndexEntryAllocation` --
against scenario A's three types. Saved as `scenC2-dirty.img` with its metadata.

**What we do.** Replay applies 148 records and then refuses:

    lsn 0x1806de5: index block torn

The record is `AddIndexEntryAllocation`, a 120-byte insert at offset 0x478 into
the index block at VCN 8. The block fails its update-sequence check, so its
contents cannot be trusted, and patching 120 bytes into an untrustworthy block
is refused. Nothing is written.

**What Windows does.** Applies all 50 operations. The directory comes back with
55 originals and 25 new entries, 80 total, and the journal clean. Windows
recovers a torn index block; we do not.

**The naive fix is worse than the refusal, which is the useful part.** Tolerating
the failed fixup and applying the insert anyway was tried: it produces **79
entries where Windows produces 80** -- one `zz-new-entry` missing. A silently
incomplete directory is worse than a loud refusal, so the check stays.

### Fixed 2026-09-17

**The block was not torn.** On disk, `attr 0x68 vcn 8` (lcn 190055) is **all
zeros** -- a cluster Windows had allocated and never written. The record at that
page's own `oldest_lsn`, `UpdateNonresidentValue`/2000, lays down its `INDX`
header. The *next* record reads the block back out of the replay's overlay, sees
`INDX`, checks the update sequence array, and finds no USNs -- because nothing
ever wrote them.

The cause is one line of asymmetry. `deprotected` was set only when a block
**arrived** as `INDX` from disk, and the outgoing `lfs_fixup_pre_write()` was
gated on it. A record that is the first thing ever written into a fresh cluster
therefore produced an `INDX` block with no update sequence array, and every
later read of it failed.

The fix protects on the **result** rather than the origin: if what we are about
to store is an index block, it gets its update sequence array, whatever was
there before.

**Two wrong turns on the way, both recorded because they were instructive.**
Tolerating the failed check gave 79 entries of 80 with one filename truncated.
Skipping the *inbound* deprotection for blocks already dirty in the overlay was
worse still -- names came back as `a-deliberately-long-fie-name` and
`...-to-fill-"ndex-blocks-78.txt`, which is USN bytes left sitting in the data.
Both confirmed that the asymmetry, not the check, was the fault.

**Result: byte-identical to Windows.** 80 entries, 25 of them new, `ntfsck`
clean, from the same journal Windows replayed. Scenario A still reproduces
Windows exactly, so the fix is not a trade.

**What this used to mean.** Our replay was not correct for index-heavy crash
recovery. The likely gap is dirty-page handling: a torn page has to be rebuilt by
replaying every update to it from its own `oldest_lsn` in the dirty page table,
rather than by patching whatever is on disk. We start from a single global
`redo_lsn` (0x1804af9 here) and treat the on-disk block as a base, which is only
valid when the block is intact.

Until this is understood, replay of a crash that caught a directory index
mid-update will refuse rather than half-apply. That is the right failure, and it
is why replay stays opt-in.

## Finding 20 **FIXED**: our symlinks were correct, and Windows could not follow them

Measured on Windows 10, 2026-09-17, against the phase 2 test tree.

**Hard links are fine.** `fsutil hardlink list` returns all four paths for a file
this driver hard-linked three times. Nothing to do.

**Extended attributes are fine.** `dir /r` shows them as ordinary NTFS alternate
data streams -- `hardlink-0.txt:com.apple.provenance:$DATA`, 11 bytes -- so the
xattr-to-ADS mapping round-trips to Windows correctly.

**Symlinks are structurally correct and practically unusable on Windows:**

    fsutil reparsepoint query symlink-relative
    Reparse Tag Value : 0xa000001d
    Reparse Data: 02 00 00 00 "link-target.txt"

`0xA000001D` is `IO_REPARSE_TAG_LX_SYMLINK` -- the **WSL** symlink tag, version 2,
target stored as UTF-8. The record is well formed and `chkdsk` accepts it. But:

* `type symlink-relative` fails with "The file cannot be accessed by the system".
  Native Windows does not follow WSL symlinks; only WSL does.
* plain `dir` does not list them at all. `dir /a` does. That is ours:
  `core/vfs/namei.c` sets `FILE_ATTR_SYSTEM` on every non-regular, non-directory
  inode, and `dir` hides system files by default.

**Two separable questions, and neither should be changed casually.**

*The tag.* **The first version of this paragraph was wrong, and the error was
load-bearing.** It said the WSL tag "is what Linux's ntfs3 and ntfs-3g write",
and used that to argue for keeping it as round-trip fidelity. Read from source
on 2026-09-17, neither half is true:

* **Linux ntfs3 writes the native tag**, `IO_REPARSE_TAG_SYMLINK` (0xA000000C),
  always, with no option (`fs/ntfs3/inode.c:1336`). Its `readlink` has **no
  case for the WSL tag** -- it falls to "Unknown Microsoft Tag" (`inode.c:2220`)
  and returns `-EINVAL`. So on an ntfs3 mount our symlinks stat as symlinks and
  cannot be read. That is a broken link, not fidelity.
* **ntfs-3g writes no reparse point at all by default.** It writes an *Interix*
  file: `FILE_ATTR_SYSTEM` plus a `$DATA` stream holding the magic `IntxLNK\1`
  and a UTF-16 target. It writes the WSL tag only under `-o special_files=wsl`,
  and its own man page says of both modes: *"Neither mode are interoperable with
  Windows."* Our driver cannot read Interix links at all -- a separate gap.
* ntfsprogs-plus 1.0.0 (local, `libntfs/reparse.c:1354`) and the vendored
  ntfsplus (`upstream/.../reparse.c:519`) do write the WSL tag. That is where we
  inherited it, and it is the minority position.

The corrected matrix: **`IO_REPARSE_TAG_SYMLINK` is followed by every reader
that exists** -- Windows, WSL, ntfs3, ntfs-3g, and our own native-read branch in
`core/vfs/api.c` (exercised for the first time during this research; it works).
`IO_REPARSE_TAG_LX_SYMLINK` is followed by WSL, ntfs-3g and us, refused by
Windows, and broken on ntfs3.

So the argument for the current tag does not survive contact with the source.
The real cost of switching is narrower than "fidelity": POSIX targets containing
`: * ? " < > |` cannot be expressed natively, and a Unix-absolute target like
`/usr/bin/foo` would be written the way ntfs3 writes it (`\usr\bin\foo`,
RELATIVE), which Windows resolves against the drive root -- wrong target, but a
well-formed link that was unopenable before.

**Microsoft itself chooses per link.** WSL's DrvFs writes a native symlink when
the target is relative and exists, and the WSL tag otherwise (documented, WSL
release notes build 17046). That is the strongest precedent for a per-link rule.

### Fixed 2026-09-17, and measured on Windows the same day

Symlinks are now written with `IO_REPARSE_TAG_SYMLINK` whenever the target can
be expressed in it, and with the WSL tag otherwise (commit 5355969). Verified on
the Windows 10 machine against a set written through the real FSKit path:

    dir
      <SYMLINK>   n-deep    [sub\deep.txt]
      <SYMLINK>   n-dir     [dir1]
      <SYMLINK>   n-rel     [target.txt]
      <SYMLINK>   n-unixabs [\usr\bin\foo]
      <JUNCTION>  w-bslash  [...]
      <JUNCTION>  w-colon   [...]
      <JUNCTION>  w-star    [...]

    type n-rel   -> the target
    type n-deep  -> deep target

    fsutil reparsepoint query n-rel
      Reparse Tag Value : 0xa000000c   Tag value: Symbolic Link
      00 00 14 00 14 00 14 00 01 00 00 00 t.a.r.g.e.t...t.x.t. t.a.r.g.e.t...t.x.t.

    chkdsk /f -> found no problems. 10 reparse records processed.

The three unknowns, answered:

1. **Windows follows a native symlink that also carries our WSL `$EA`.** `type`
   opens the target through it. The EA coexistence was not a blocker, so the
   EAs stay and nothing has to be dropped for `S_ISLNK`.
2. **`chkdsk` accepts the native tag with our `$Reparse` index layout.** No
   problems, and the reparse count is exactly right.
3. **A `\`-rooted RELATIVE target is a well-formed link.** `n-unixabs` lists as
   `<SYMLINK> [\usr\bin\foo]`. Nothing there to open, but it is a link, where
   before it was unopenable and hidden.

Also learned: a *file*-type symlink whose target is a directory (`n-dir`) lists
as `<SYMLINK>`, not `<SYMLINKD>`, and `dir n-dir` shows the link itself rather
than the directory contents. Windows distinguishes the two at creation and we do
not. Harmless for reading; worth a follow-up if `cd n-dir` matters to anyone.

The plain `dir` listing shows the native links unhidden -- that is the
`FILE_ATTR_SYSTEM` fix landing. The three WSL-tagged links still render as
`<JUNCTION> [...]`, which is Windows' way of saying "a reparse point I do not
follow"; those targets could not have been expressed natively, so that is the
intended outcome, not a defect.

**One procedural lesson worth more than the rest.** The first stick handed to
Windows carried WSL tags despite the new code, because the mount was served by
a stale extension instance that `fskitd` had kept resident across the reinstall.
It was diagnosed only after Windows reported the wrong tag. The tags should have
been read back from the MFT through the mount before the stick left the desk --
that takes ten seconds and needs no root -- and now they are.

What used to be here: "Three things must be measured on Windows before any
switch, none of them in the spec: whether Windows follows a native symlink whose file also carries the WSL
`$EA` we write; whether `chkdsk` accepts our `$Reparse` index layout under the new
tag; and what Explorer does with a `\`-rooted RELATIVE target. Also required
first: our `getattr` reports **size 0** for native symlinks after a remount,
because `ni->target` is only populated for the WSL tag. That must be fixed
before we write any, or every link we make will stat at zero bytes.

*The SYSTEM attribute.* Making symlinks invisible to `dir` is a smaller and more
clearly unhelpful side effect. Upstream sets it for device nodes and FIFOs, where
hiding them is reasonable; a symlink is an ordinary thing a user expects to see.
Dropping `FILE_ATTR_SYSTEM` for `S_ISLNK` specifically would cost nothing and is
worth doing on its own.

**User-visible today:** copy a tree containing symlinks from macOS to an NTFS
disk, open it on Windows, and the symlinks are invisible in Explorer and
unopenable from the command line. The data they point at is fine; the links are
not usable.

## Finding 21 **FIXED**: Windows directory symlinks and junctions read as empty folders

Inherited from upstream. `core/vfs/inode.c` decided an inode's type by
`MFT_RECORD_IS_DIRECTORY` before looking at the reparse point, and looked at the
reparse point only for file records. A `mklink /D` symlink or a `mklink /J`
junction is a directory record *with* a reparse point, so every one of them
loaded as an empty directory -- including the junctions Windows plants on every
system disk (`Documents and Settings` -> `Users`, `Application Data`, and so on).
`ntfs_reparse_tag_mode()` also had no case for `IO_REPARSE_TAG_MOUNT_POINT`, so
even a reparse-first check would have called a junction "unknown".

ntfs3, ntfs-3g and WSL all present them as symlinks. ntfsplus fixed the same bug
out of tree in June 2026 (commit 5e47664782 and two follow-ups); mainline v7.1
still has it.

**The trap the research found by trying it.** The obvious fix -- move the reparse
check ahead of the directory check -- makes every junction *unreadable*: a
junction tag mapped to mode 0, mode 0 falls into the file branch, the file
branch demands an unnamed `$DATA`, and the whole inode load fails on "$DATA
attribute is missing". The `$INDEX_ROOT` branch must stay keyed on the record
flag; only the *mode* decision moves. Done that way in `e1200b9`.

**Also fixed in the same change**, because the decoder had to be rewritten:

* An absolute native symlink (`\??\C:\target`) was returned as `/target` -- a
  host-absolute path against the Mac's root -- by the decoder written that
  morning. A volume-absolute target now drops its meaningless drive letter, and
  `readlink` prefixes one `../` per level between the link and the volume root,
  computed on demand from `$FILE_NAME` parent references. A junction one level
  deep to `\??\C:\sub` reads as `../sub`. `Volume{GUID}` and UNC targets are
  returned verbatim with slashes flipped: honest and dangling.
* The decoder read the PrintName; Windows reparses with the SubstituteName, and
  a `mountvol` mount point has an *empty* PrintName. SubstituteName first now.
* `readdir` typed a directory-record link as `DT_DIR` while `stat` said
  `S_IFLNK`. Reparse-first now, taking the tag from the index entry (which is
  what Windows' own `FindFirstFile` serves) and opening the inode only when that
  reads zero.
* `ntfs_vfs_link` refused hard links on `S_ISDIR` alone; a junction presented as
  `S_IFLNK` would have slipped past, and NTFS forbids hard-linking a directory
  record. A new `NI_DirRecord` inode flag, set at load, guards it.

**The sharp edge is safe.** `unlink` on a junction removes only the junction: the
emptiness check keys on the record flag, not the presented mode, so the target
and its contents survive. `rmdir` gets `ENOTDIR` from the kernel. Verified on a
byte-patched image with `ntfsck` clean afterwards.

**Test.** Nothing on macOS can create a junction, so
`tools/mkfixtures/patch_reparse.py` (the research agent's byte-patcher, checked
in) rewrites directories made by our driver into the exact bytes Windows leaves.
`test_windows_dir_links` covers both tags, relative and absolute, a
`Volume{GUID}`, a junction one level deep, and a cross-volume one, plus the
delete and hard-link edges. Restoring the directory-first check fails 26
assertions with "mode 40755 is not S_IFLNK".

**Verified against real Windows-made links, 2026-09-18.** The fixture above was
built from the spec and from reading other implementations; this is the same
read path against what Windows 10 actually wrote on the stick:

| Windows made | Mac sees | resolves |
|---|---|---|
| `mklink /J j-dir dir1` | link -> `../rt2/dir1` | yes |
| `mklink /D s-dir dir1` | link -> `dir1` | yes |
| `mklink /D s-abs F:\rt2\dir1` | link -> `../rt2/dir1` | yes |
| `mklink s-file target.txt` | link -> `target.txt` | yes |

The two absolute ones exercise the drive-letter drop and the `../`-per-level
prefix on real bytes. `cd` through the junction lands in `/rt2/dir1`; `find
-type l` lists all of them, so `stat` and `readdir` agree; `st_size` equals the
`readlink` length. `rm` on the real junction and the real absolute directory
symlink removed the link and left `dir1/file.txt` intact; `rmdir` refused with
ENOTDIR. All through the FSKit mount.

## Finding 22 **FIXED**: a symlink to a directory was written as a file-type link

Windows has two kinds of symbolic link and demands the choice at creation
(`mklink` vs `mklink /D`); POSIX has one. We always wrote file-type. Windows
followed those to a directory, but listed them as `<SYMLINK>` rather than
`<SYMLINKD>`, and `cd` through one from cmd failed (measured 2026-09-17).

Now, as WSL's DrvFs does (release notes, build 17046: the target "must be
relative, must not cross any mount points or symlinks, and must exist"), the
target is resolved at `symlink(2)` time and a directory record is written --
`MFT_RECORD_IS_DIRECTORY`, empty `$I30`, no unnamed `$DATA`, the index-present
bit in every `$FILE_NAME` -- when it names an existing directory here by a
relative path through no other link. Everything else stays file-type, which is
what every open implementation writes. Verified on Windows 10: `<SYMLINKD>`,
`dir d-link` lists the target's contents, `cd d-link` works, `chkdsk /f` clean.

Limits stated up front: a link created before its target (tar, git checkout,
cp -R ordering) is file-type, and a later rename of the target is not tracked.
Windows does not track it either. `88afa50`.

## Finding 23 **FIXED**: `$FILE_NAME`'s union held the EA size where the reparse tag belongs

`$FILE_NAME` has a four-byte union: packed EA size for an ordinary file, the
reparse tag for a reparse point. Upstream wrote the EA size unconditionally, so
the MFT-resident copy of every symlink we created claimed a reparse tag of
`0x2d` (45, the packed size of `$LXUID`/`$LXGID`/`$LXMOD`). The index copy was
corrected later by `ntfs_inode_sync_filename()`, which reads the real tag from
the attribute. So the two on-disk copies of one name disagreed. `ntfsinfo`
prints the MFT copy as `Reparse point tag: 0x0000002d`; `chkdsk` never counted
it as a problem.

**How it surfaced.** After a Windows round trip on 2026-09-17 -- `chkdsk /f`,
then a read-write session on the Mac -- symlinks on the test stick that had
listed as `<SYMLINK> [target.txt]` listed as zero-byte plain files, while links
created minutes earlier by the new build listed correctly. Windows reads the tag
from the directory index; the disagreement had been resolved in favour of the
wrong copy. Not data loss -- the reparse attribute was intact -- but Explorer and
`dir` stopped recognising every link on the volume.

**What is proven and what is not.** The MFT copy being wrong is measured. The
index copy could *not* be made to degrade through our own API: stat, readlink,
create, unlink, mkdir, a second symlink and setxattr all leave it correct. That
points at the Windows side of the trip reconciling from the MFT, most likely
`chkdsk`; the exact step is unproven and stays so. The root defect is not in
doubt, and writing the tag at create time removes the inconsistency that
anything could resolve the wrong way.

`test_symlink_filename_union_is_the_tag` reads the MFT copy back with `ntfsinfo`;
restoring the unconditional EA-size write fails it with "reads 0x0000002d".
`d95d728`.

### Confirmed, and the real cause found (2026-09-18)

The union fix above was necessary and **not sufficient**: links written by
`d95d728` -- both copies of the union correct -- degraded on the very next
round trip. Reading the damaged index block off the stick gave the answer:

    index entry union: 2d 00 0f 00   (packed_ea_size 0x2d, reserved 0x0f)
    MFT copies:        intact, tag 0xa000000c throughout

Nothing in this driver writes the EA form into an index entry. **`chkdsk`
does.** [MS-FSA] states that reparse points and extended attributes are
mutually exclusive; `chkdsk` recomputes each index entry's duplicated
`$FILE_NAME` from the MFT record, sees `$EA_INFORMATION`, and writes the EA
form of the union over the tag. By its rules the file cannot be a reparse
point, so it reports no problems. Windows then reads a reparse flag with an
unrecognisable tag and lists a zero-byte file.

Every symlink we ever wrote carried `$LXUID`/`$LXGID`/`$LXMOD`, because
upstream writes them on every inode. The research had flagged the coexistence
as outside the spec; it was set aside because Windows *follows* such links.
It does. `chkdsk` is what objects.

Fix, `e6b3418`: no `$EA` on symlinks, as Linux ntfs3 does. A symlink's mode is
0777 by definition and uid/gid are mount-wide under noowners, so nothing is
lost. Verified on Windows 10 with the exact sequence that had broken three
previous sets -- `dir`, `chkdsk /f`, a Mac read-write session in the same
directory, `dir` again: `<SYMLINKD>`, `<SYMLINK>`, `<SYMLINK>` all intact.
(The docs cited this commit as `e045c2e`; no such object exists in this
clone -- the hash was stale after a rebase. It is `e6b3418`.)

This also explains the very first observation in this thread: the 500 GB
disk's links listing as zero-byte files on 2026-09-17, after its `chkdsk /f`
three days earlier.

**Migration.** Links created by builds before `e6b3418` still carry `$EA` and
the next `chkdsk` will still rewrite their index entries. The reparse
attribute survives, so they still work on the Mac; only Windows' listing is
affected. Fixed 2026-11-25 (docs/GAPS.md §2.5): `ntfs_migrate_symlink_ea()`
strips `$EA` from such a link the first time it is loaded on a read-write
mount and re-syncs its index entry to the reparse tag; read-only mounts
leave it alone. Verified by `test_symlink_ea_migration` (fixture built with
`tools/mkfixtures/patch_ea.py`, chkdsk damage with `index_union.py`).

## Finding 24 **FIXED**: a compressed folder took the volume read-only on first use

Two upstream defects, one cause. Inode load sets `NInoCompressed` on a directory
whose `$INDEX_ROOT` carries the compression flag and documents it as an
inheritance marker -- "newly created files in that directory should be created
compressed". Two other places read the same flag as "this inode holds compressed
data":

* `ntfs_attr_truncate()` refused with `EOPNOTSUPP`. The first create in a
  compressed folder that had to grow the directory's `$INDEX_ROOT` failed inside
  `ntfs_ir_truncate()`, which reported through `ntfs_error()`, and
  `errors=remount-ro` took the volume read-only. One `echo > file`. `126042f`.
* `ntfs_resident_attr_resize()` stored the new index-root size through the
  compressed side of the `itype` union -- straight over `itype.index.block_size`.
  The next lookup compared an INDX block's 4096 against 480, called the directory
  corrupt, read-only again. Third file. On disk nothing was wrong. `a2a5eec`.

A directory's own attributes are never compressed data. Both sites now skip
`S_ISDIR`. Measured on a folder Windows had marked compressed, 2026-09-18,
reproduced against the fixture's `/compressed/inherit`.

**Test trap, recorded because two versions passed with the bug present:** the
second defect needs real-sized children AND short names. One-byte files never
grow the index root; long names overflow it into an INDX block at once, after
which inserts stop resizing the root. Short names grow it in several resident
resizes first. `test_create_in_compressed_directory` does that.

## Finding 25 (gap, FIXED 2026-11-25): files we create in a compressed folder are not compressed

`compact` on the round-trip folder: `1 are compressed and 12 are not`. The one is
Windows'. Ours carry attributes `0x00000000` where Windows and ntfs-3g inherit
`COMPRESSED` from the parent. The files are valid and `chkdsk` is clean; the
space saving the folder promises is simply not delivered for anything written
from the Mac. Feature gap. Implementing it means setting the flag and the
compression unit at create and routing the first write through the compressed
path, which exists and is now verified (below).

Fixed 2026-11-25 (see `docs/GAPS.md` §1.1): `super.c` sets `NV_Compression`,
`namei.c` inherits COMPRESSED for regular files, `do_write()` routes
non-resident compressed writes through `ntfs_compress_write()`, and
`ntfs_non_resident_attr_expand()` rounds the runlist terminator up to a
compression-block boundary. `test_compress` 412 checks 0 failures; ntfs-3g
reads a 200,000-byte file written into a compressed folder in full. A
Windows round trip (`chkdsk` clean, byte-for-byte) is still outstanding --
needs a Windows machine.

## Phase 2 compressed round trip: CLOSED (2026-09-18)

The last hole in phase 2. Three data-loss bugs had been fixed in the
compressed-write path this week, all upstream's, all verified only by our own
tools -- circular for a format we might misunderstand the same way twice.

Windows' verdict on a folder it had compressed, after twelve files written from
the Mac and its own compressed file modified in place and extended:

    chkdsk /f     -> no problems
    compact       -> win-made.bin  1048592 : 1033728  C   (still compressed)
    certutil      -> win-made.bin, c3-random.bin, c11-overwritten.bin: all match

`win-made.bin` is the row that matters: a Windows-compressed file that our
compressed-write code appended to and overwrote mid-stream, read back by
Windows byte for byte and still compressed. First independent confirmation of
that code path.


## Finding 29 **FIXED**: a write into a hole read back a deleted file's data

Found 2026-11-24 beside the allocator backports. Present in 0.4.2. A
data exposure, and `ntfsck -n` is clean throughout.

Sparse files have holes inside `initialized_size`: Windows' sparse files, disk
images and download managers all make them. A write into such a hole that did
not cover whole clusters got new clusters, and nothing zeroed them. After a
remount the file read back, around the written bytes, whatever those clusters
held before. Measured with 4 KiB clusters: 100 bytes written, 3,996 bytes of a
deleted file around them. With 64 KiB clusters it was 65,436.

Cause, `core/vfs/api.c`: `do_write()` maps the hole with `alloc_range()` and
zeroes nothing there. The pages at the edges of the write then go through
`cached_write()`, whose `read_mapping_folio()` reads each page through the new
mapping, from the disk. The page goes back out with the caller's bytes in the
middle of the old ones. Where a cluster is larger than a page, the pages of it
that the write does not touch are never written at all. A page-aligned 4 KiB
write into a 64 KiB cluster takes the direct path and reads nothing, and still
left 60 KiB. A write just past an `initialized_size` that a truncate left inside
a hole exposed the cluster's bytes below it: `do_write()`'s zeroing of the gap
up to the write had read them off the disk.

Upstream's write path does not read the new clusters. It takes buffered writes
into a hole as delayed allocation (`ntfs_write_simple_iomap_begin_non_resident()`).
The mapping is `IOMAP_F_NEW`, so iomap zeroes the folio around the write instead
of reading it, and `ntfs_zero_range()` zeroes the rest of the first and last
cluster in the page cache. Its direct I/O path allocates at once and zeroes
those two clusters on the device with `ntfs_dio_zero_range()`. The port
allocates at once for every write, so `alloc_range()` now zeroes as upstream's
direct I/O does. It fills one hole at a time and zeroes the hole's first and
last cluster when the write leaves part of that cluster below
`initialized_size`, before anything can read them. `PORT:` comment. Clusters
wholly past `initialized_size` read as zero, and the gap zeroing clears them
before `initialized_size` passes them. So an append costs nothing extra. A
write into a hole costs one more cluster write at each end it leaves unaligned,
as upstream's does.

What counts as new is what was a hole before the allocation, not what
`ntfs_attr_map_cluster()` reports. The first version of this fix trusted the
report, and the independent review found the gap. Without U14, a contiguous
request can come back in two runs: `ntfs_attr_map_cluster()` merges both into
the run list and reports the first alone, so the second looked allocated
already and its cluster was never zeroed. The review's white-box repro asks
for 6 clusters with the hint 4 before the end of the volume, on 0.4.2's
allocator. HEAD left 4,006 stale bytes, the first version 3,996, and this
version none. With the allocator branch the request is not split, so the case
cannot be reached through the public API once U14 lands. The repro needs the
allocator branch's crafted-`$Bitmap` setup and is not in the tree.

The test is `test_hole_write_zeroes` in `core/tests/test_geometry.c`. It runs on
all seven geometries mkntfs can build, because the cluster size decides how the
old bytes get through:

* Every free cluster is filled with `D` through a file that is then deleted.
* Five writes go into the hole of a sparse file: inside a cluster, across two,
  a whole page, from a cluster's start, and just past an `initialized_size` that
  a truncate left inside the hole.
* After a remount, every byte outside the writes must read back zero, and
  `ntfsck -n` must be clean.
* Each write is found on the image afterwards, and the cluster it landed on must
  have held something before. A fill that missed it fails instead of passing.

Without the fix there are 37 failures, and every stale byte is a `D`. With it
there are none. The same holds with the allocator branch's `lcnalloc.c` and
`runlist.c` (U13-U17): 37 failures without the fix, none with it.

### A write that fails part way (fixed 2026-11-24)

The fix above left one path open, and the review measured it. `alloc_range()`
fills every hole in the range before anything is written, and zeroes only the
edges. When a later hole could not be filled (`-ENOSPC`), or the zeroing or a
data write failed, `do_write()` rolled back the sizes only. The clusters mapped
so far stayed under `initialized_size` with their old contents. A write of 299
clusters into two holes, on a volume with 200 free clusters, returned
`-ENOSPC`, and after a remount the first hole read back 36,864 bytes of a
deleted file. `ntfsck -n` was clean. Pre-existing, and the same with the
allocator branch. Upstream does not map ahead of the data: its buffered write
allocates at writeback, and its direct I/O maps one extent per `iomap_begin`
and submits that extent's data before it maps the next, so `-ENOSPC` leaves
nothing of it unwritten. Its `write_iter` rolls back only the sizes, though,
so from reading v7.1 its direct I/O leaves the extent in flight the same way
when that extent's edge zeroing or data write fails. Not reported upstream.

Fix, `core/vfs/api.c`: `alloc_range()` records the ranges it maps in holes.
After each `ntfs_attr_map_cluster()` call a range takes in all that is mapped
from its start, so a second run that the allocator returned without the call
reporting it (no U14) is in it too. For a failed write, `do_write()` hands the
record to `release_holes()` before it rolls back the sizes. For each range,
`forget_range()` takes it out of the page cache without writing anything back:
the pages wholly inside go, and a page that also holds clusters that stay keeps
their bytes, dirty or not, with zeroes over the range. `punch_clusters()` then
makes the range a hole again and frees its clusters. It does the steps of
`ntfs_non_resident_attr_punch_hole()` itself, because that function refuses an
attribute inode, and its closing `mark_mft_record_dirty()` would warn for one.
`PORT:` comments.

The first version wrote the pages back and dropped them, as `cache_sync_range()`
does. The independent review showed the cost where clusters are smaller than a
page. With the device refusing writes for a while, the page that held an
earlier write's dirty bytes, in a cluster that stays, failed to write and was
dropped all the same, and the writeback error went with it. The earlier write
was lost, and a later `fsync()` returned 0.

Before a range's clusters are freed, `punch_clusters()` takes the lock of each
cached page at the range's two ends, which `forget_range()` kept. That waits out
a writeback that mapped the clusters before they became a hole, which could
otherwise write into them after another file has taken them. The second review
found that race by reading.

Where a range cannot be given back, the file keeps its clusters, zeroed on the
device. When the mapping-pairs update fails after the run list was punched, the
punched runs go back into the run list and the update is tried again, so that
`$Bitmap` and the attribute agree. Only if that merge fails too, for want of
memory, are the clusters left allocated to nothing: zeroed, reported by
`ntfs_error()`, and reclaimed by chkdsk. Upstream's punch hole leaves the hole
in the run list and the clusters allocated, and the next update that succeeds
leaks them. A consistent outcome is logged as a warning, anything else with
`ntfs_error()`, which can take the volume read-only. Both fallbacks were run
with the review's failure hooks in a scratch copy: the holes read zero on the
same mount and after a remount, the file keeps two zeroed clusters, and
`ntfsck -n` is clean. No test in the tree reaches them.

A range never takes in what a call that fails may have left behind. That is
the call's to clean up, which it does since U20, and freeing it here could free
clusters another file has taken since.

Two tests. Each fails without the fix and passes with it, on main's allocator
and with the allocator branch's `lcnalloc.c` and `runlist.c` (U13-U17):

* `test_failed_hole_write` in `core/tests/test_geometry.c`, on all seven
  geometries. The free clusters hold `D`, as in `test_hole_write_zeroes`. A
  write then covers a hole of 8 clusters and 64 clusters more of a second hole
  than are free. After a remount both holes must read zero and be holes again
  (`ntfs_seek_data_hole()`). The free count and the file's allocation must be
  what they were. The first hole's first cluster, which `zero_new_edges()`
  zeroes, must have held `D`, or the case fails as having tested nothing.
  Without the fix, 35 failures, 5 per geometry. The 8 clusters stay allocated
  and 7 of them read back as `D`.
* `test_write_fail_into_hole` in `core/tests/test_faults.c`, the zeroing-or-data
  half of the path, on 4 KiB clusters and on 512-byte ones. After the hole is
  mapped, the device refuses the write's data, and only that: the injector
  fails transfers that begin with the `W` the case writes. The cluster the
  refused data was aimed at must have held `D`. A second file takes a write
  that starts inside its hole and runs past its end, so that the release comes
  before `do_write()`'s truncate. The holes are read on the same mount as well,
  a page at a time through the cache. On 512-byte clusters an earlier write's
  `W` shares the first page and is refused while the fault is armed: it must
  reach the disk, or `fsync()` must say it did not. Without the fix, 18
  failures, 9 per cluster size. On 4 KiB clusters 11 clusters stay allocated,
  the first file's hole reads back 28,672 bytes of `D` and 3,996 of the failed
  write's `W`, and the second file's hole 4,096 and 3,996. The first version of
  the fix fails the earlier write's check, and a release that leaves the page
  cache alone fails the same-mount reads.

Both tests also write a named stream through `ntfs_setxattr()`, the other
caller of `do_write()`. Through the API a stream cannot show the exposure.
`ntfs_setxattr()` writes a whole value into an emptied stream, and
`do_write()`'s truncate back to the empty size frees whatever was mapped. The
stream cases are there to run `release_holes()` on an attribute inode and check
that the volume is clean afterwards. They pass with or without the fix. On an
idle volume only the device fault reaches the release for a stream: the
allocator fills the stream's one hole entirely or, with `-ENOSPC`, refuses it
before anything is mapped. Another file allocating between the calls could
leave it part filled.

`ntfs_attr_map_cluster()` itself, when its mapping-pairs update failed, freed the
clusters (before U14, only the first of two runs) and left them in the run list,
where `release_holes()` could write them into the attribute. Found by reading while fixing this path; it is U20, fixed by
backporting mainline's rollback.

Still open:

* **From reading the code: `ntfs_attr_fallocate()` drops a failed zeroing.** It
  tests `if (err > 0)` after `ntfs_dio_zero_range()`, which returns a negative
  errno, so on an I/O error the clusters it maps under `initialized_size` keep
  their old contents. Same in v7.1. Mainline checks the error.

## Finding 30 **FIXED** (= U18): a compressed block was written over another file

Found 2026-11-24 by reading the code beside the allocator backports, and
reproduced here. Present in 0.4.2, v7.1 and mainline. Upstream `cb9995b`.

The reproduction uses the `compressed-sparse` fixture:

1. Write 64 files of 8 clusters, fill the rest of the volume, then delete every
   other small file. That leaves 32 gaps of 8 clusters and nothing else free.
2. Rewrite block 1 of `/compressed/text-1m.txt` (2 clusters, compressed) with
   random bytes. They do not compress, so the block is stored raw and needs 16
   clusters.
3. The allocator returned the first 8-cluster gap, `ntfs_write_cb()` wrote
   64 KiB from it, and the write returned 65536.

After a remount the block had 8 of its 16 clusters, so it read as compressed,
and it failed with `-EILSEQ`. The next small file held the block's second half.
`ntfsck -n` was clean.

Before U14 a contiguous request could also come back in two runs, which the
same code wrote from the first cluster too. U14 turns that into a short run, so
the fix has to cover both.

The writer now asks again for whatever the block still lacks, and writes each
run its own part, looking the runs up in the block's own run list
(`ntfs_write_cb_runs()`). A block in several runs is valid NTFS, and the reader
maps it a cluster at a time. Only a concurrent allocation, or a memory or I/O
error, can make a later request in the loop fail, because the allocator refuses
up front unless the whole count is free.

PORT: upstream's fix merges the new runs into the attribute's run list as they
are allocated, because upstream punches the old block out first. The fork
already punches the old block last (upstream `eb67671cd814`), so the runs are
collected in a run list of the block's own until the old block is punched, and
the write goes from there. A failure before the punch gives the new clusters
back and leaves the old block as it was. If the mapping pairs cannot be written
after the punch, the block is punched again and left a hole, as a failure
always left it, rather than holding clusters with nothing of it written to
them. That last path is finding 32's, closed by U22.

The test is `test_fragmented_rewrite` in `core/tests/test_compress.c`: the
reproduction above, then after a remount:

* the whole file is compared: the new block, and every other byte unchanged;
* the 32 remaining small files are compared;
* `ntfsck -n` must be clean.

Before the write it checks the free count: the 32 gaps, plus less than one gap
more. After it, the block's 16 clusters are found on the image by their
contents, and must lie in two runs at least. A block that got 16 contiguous
clusters would have tested nothing, and the free count alone cannot rule that
out. Without the fix it fails four ways, on 0.4.2's allocator and on the
allocator branch's. With the fix it passes on both.

Finding 32 (U21) pins the two things this fix relies on but does not itself
change: the old block is punched last, not first, so a failed rewrite keeps
it, and a failed write drops the block's pages, so they do not hand back
bytes that never reached the disk. Both were already the fork's behaviour
(the punch-last order came with upstream `eb67671cd814`, the page handling
with the compressed writer's release path, and the runs' separation with
this fix); U21 adds the tests. See below.

Still open, found beside it, not fixed:

* **From reading the code, not reproduced: the compressed reader can see
  device pages older than the last write.** `ntfs_read_compressed_block()`
  reads clusters through the device's page cache (`bd_mapping`). The port's bio
  layer invalidates that cache on every write, but `ntfs_write_cb()` writes
  with `ntfs_bdev_write()`, which does not, before this fix and after it. A
  block written onto clusters whose device pages are still cached from an
  earlier compressed read would then decompress from the old bytes. This
  happens only when the file's own pages have been evicted, since reads are
  served from those first. Nothing on the disk is wrong, and a remount clears
  it.

## Finding 32 **FIXED** (= U21): a compressed rewrite that failed lost the block

Found 2026-11-24 beside finding 30, and reproduced here. Present in 0.4.2 and
v7.1. Mainline has the fix. Upstream `ab78590`.

The reproduction uses the `compressed-sparse` fixture:

1. Fill the volume until a fresh file cannot get one cluster. That leaves none
   free.
2. Rewrite block 1 of `/compressed/text-1m.txt` (2 clusters, compressed) with
   random bytes. They do not compress, so the block is stored raw and needs 16
   clusters.
3. `ntfs_write_cb()` punched the block, which freed its 2 clusters, and then
   asked for 16. The allocator refused, and the write returned `-ENOSPC`.

After a remount the block read back as 65,536 zeroes where it had held text,
and 2 more clusters were free. `ntfsck -n` was clean.

A device that refuses the block's write loses it as well. In 0.4.2 and v7.1
the write is the last step, after the new clusters are mapped and their
mapping pairs written. A refused write therefore leaves the block mapped to 16
clusters that were never written. Measured: 14 fewer free clusters (2 freed, 16
kept), and `ntfsck -n` clean. From the code, the block then reads back
whatever those clusters held, which can be a deleted file's data, as in
finding 29. Finding 30's fix punched the block again instead, which left a
hole.

The failed write got a second thing wrong. `ntfs_compress_write()` copies the
new bytes into the block's pages before it calls `ntfs_write_cb()`, and it left
them uptodate when that failed. On the same mount the block read back as the
refused bytes, whatever the order of the punch. A later write into the block
took the rest of the block from those pages and put the refused bytes on the
disk.

The fix is mainline's, in both functions:

* `ntfs_write_cb()` asks for the new clusters while the old block still holds
  its own, writes the block to them, and only then punches the old block and
  merges the new runs in. Until then the new runs are kept in a run list of
  their own, because the attribute's run list still maps the old block. A
  failure before the punch gives the new clusters back and leaves the old block
  as it was.
* `ntfs_compress_write()` marks the block's pages not uptodate when the write
  fails, so the block is read from the disk again.

PORT: in the fork, both halves were already in place before this commit: the
punch-last order came with upstream `eb67671cd814`, the page handling with the
compressed writer's release path, and the run list of the block's own with
U18. This commit adds the tests that pin them, the `PORT:` comments that say
so, and this section. U7's punch of a block that compresses to nothing is
unchanged. So are finding 30's allocation loop and `ntfs_write_cb_runs()`.

A rewrite now needs room for both blocks at once. On a volume with fewer free
clusters than the new block needs, it fails with `-ENOSPC` even when the new
block would have fitted in the old block's clusters. That is mainline's choice
too: reusing them means discarding the old block before the new one is safe.

A write of data to a compressed named stream is still refused, with
`-EOPNOTSUPP` from the punch, which does not handle named streams. It is now
refused only after its block has been allocated and written, and on a volume
without room it gets `-ENOSPC` instead. (Since U22 the refusal comes first,
before anything is allocated: see below.)

The tests are in `core/tests/test_compress.c`:

* `test_full_volume_rewrite` is the reproduction above, on a volume that must
  have no cluster free. The write must fail
  with `-ENOSPC` and leave the free count as it was. The block must read back
  unchanged on the same mount and after a remount, and `ntfsck -n` must be
  clean. A second rewrite follows with one repeated byte, which compresses to a
  single cluster that the block's own 2 could hold. It must be refused the same
  way, which pins the trade-off above. Last, the block is zeroed to count its
  clusters. The free clusters and the block's must come to fewer than the 16
  the first rewrite needs, or the old order would have succeeded and the case
  tested nothing.
* `test_rewrite_write_error` makes the same rewrite with room to spare, on a
  device that refuses the write that carries the block. The device must refuse
  it once, and the new clusters must be given back. A small write into the
  block follows on the same mount. The file must read back as before with only
  that write in it, on the same mount and after a remount.

Before the fix they fail 12 checks, and the old order lets the small rewrite
through. With the new order alone they fail 4: the three same-mount reads, and
the small write that put the refused bytes on the disk. With the page change
alone they fail 12. Measured in the fork by reverting each half in a scratch
copy (the punch order, then the page handling), on byte-identical code
otherwise: the order revert fails 14 checks in all, 12 of them in these two
tests (the other 2 are the `eb67671cd814` test, which pins the same order);
the page revert fails 5, 4 of them here (the fifth is the same test's
same-mount read).

### A failure after the punch (fixed 2026-11-25, U22)

The fix above punched the old block out and then merged the new runs in, with
a mapping-pairs update each, as mainline does. A failure between the two lost
the block. That was finding 32's last open path. A block of zeroes written over
one that holds data is punched on its own (U7), and that punch had the same
single update.

Three cases reach it. In each, the file's base record is filled with the
largest resident xattr, so that more mapping pairs need an attribute list, and
with it an extent record. Every read of `$MFT` is refused during the rewrite,
on a fresh mount, so that record cannot be mapped. The update then fails inside
`ntfs_inode_add_attrlist()`, before any mapping pairs are written, and
`ntfs_error()` takes the volume read-only.

* Block 1 of `random-1m.bin`, which is one run of 256 clusters. Taking the
  block out splits the run, so the punch's own update failed. The run list
  kept the hole, and the block read back as zeroes on the same mount. The
  failed update had also rewritten the compressed size, and that reached the
  disk: 983,040 bytes where the runs hold 1,048,576, after a remount too. The
  runs on the disk were still the old ones, so the data read back.
* The same block, rewritten with zeroes. The U7 punch failed the same way,
  with the same results.
* Block 1 of `text-1m.txt`, 2 clusters and a hole, with the free space in
  2-cluster gaps, so that the new raw block lies in 8 runs. The punch
  succeeded, and the second update failed. The block read back as zeroes on
  the same mount and after a remount, with 2 more clusters free and the
  compressed size 8 KiB smaller.

`ntfsck -n` was clean after all three. It does not compare a compressed size
with the run list (U22), so the cases that can break that check it themselves.
The read-only volume did not keep the hole off the disk. `ntfs_unmount()`
skipped its own sync on a read-only volume, but `ntfs_glue_teardown()` then
called `sync_filesystem()`, and the platform's, unlike Linux's, did not return
early for one: it wrote every dirty inode, the file's record included, and
`ntfs_sync_fs()` cleared `VOLUME_IS_DIRTY`. That was an issue of its own,
fixed as finding 33: now nothing but `VOLUME_IS_DIRTY` reaches the disk at
that unmount.

The fix is `ntfs_write_cb_swap()`. The old block's runs are swapped for the new
ones in memory (`ntfs_rl_punch_hole()`, then `ntfs_runlists_merge()`), and the
mapping pairs are written once. If that fails, the run list is put back from a
copy taken first, and the mapping pairs are written again, so that the record
describes the old block again, sizes included. That is what mainline's
`ntfs_attr_map_cluster()` does since 91709ba5d6d7. The old block's clusters are
freed only once the new runs are recorded, and any failure before that gives
the new clusters back. If writing the old pairs back fails too, the record may
map either set of runs or part of one. Then neither set is freed, a leak
rather than clusters that another file can take while a record maps them.
`NVolSetErrors()` flags the volume too, and since finding 33 and U23 that
reaches the disk as `VOLUME_IS_DIRTY`, so Windows runs chkdsk. The
U7 punch goes through the same function, with no new runs. `attrib.c` is
unchanged. `PORT:` comments.

The punch was also what refused a compressed named stream. The swap does not
use it, so `ntfs_write_cb()` now refuses one itself with `-EOPNOTSUPP`, before
anything is allocated. Writing a compressed named stream has never been
tested.

The tests are `test_split_run_update_fails`, `test_zero_block_update_fails` and
`test_fragmented_update_fails` in `core/tests/test_compress.c`, the three cases
above. The rewrite must fail with `-EIO`, and the device must have refused a
read of `$MFT`, or the case tested nothing. Then, on the same mount and after a
remount, the block must read back as it was, and the free count and the
compressed size must not have moved. `ntfsck -n` must be clean. Without the
fix they fail 12 checks on their own, and 7 with finding 33 in: its unmount
no longer writes the hole after the error, so the five checks after a remount
no longer see it, while the same-mount checks still do. With the fix, none. They check that the run list and the
sizes are put back. Without the second write of the pairs, the zero-block and
fragmented cases fail on their compressed size, the only part of the record the
failed update had changed, and the split case passes: a raw block for a raw
block leaves the size as it was.

The other failure points were driven with hooks in a scratch copy, on the
rewrite and on the U7 punch:

* the copies of the run lists, the mapping of the run list, the punch in
  memory, the merge, and an allocation failing part way through the loop;
* the update failing before it writes anything, and after it has written
  everything, with the second write of the pairs succeeding.

Each left the old block, the free count and the compressed size as they were,
on the same mount and after two remounts, and `ntfsck -n` was clean. The two
cases where the second write of the pairs fails too are the first open item
below.

Still open, not fixed:

* **A failure that comes after the update, or on top of a failed one, leaks
  clusters.** If freeing the old clusters fails once the new runs are recorded,
  the new block is complete and the old clusters leak. If the update and its
  retry both fail, neither set of clusters is freed. In the two shapes the
  hooks made, the block read back as the old data on the same mount and as
  the old or the new data after a remount, and a later write elsewhere did not
  change that. One of them left the new compressed size on the disk with the
  old runs, which `ntfsck -n` does not flag. A record left half written could
  read as neither. `ntfs_error()` takes the volume read-only in both cases, and
  `ntfsck -n` reports a cluster bitmap that differs from the disk's. No order avoids
  the first, because freeing first would let another file take the clusters
  while the old block still points to them. The first takes a `$Bitmap` page
  that cannot be read when it is needed, and the mount reads the whole bitmap
  through the page cache. The second takes two failures in a row.
* **`ntfs_non_resident_attr_punch_hole()` keeps the single-update form.**
  `ntfs_write_cb()` no longer calls it, but the punch hole of `fallocate()` on
  an uncompressed file does. When its mapping-pairs update fails, the run list
  keeps the hole, the old clusters stay allocated, and the sizes may already be
  rewritten. Mainline has the same function.
* **Fixed as finding 33: a volume that an error took read-only was still
  synced at unmount.** The sync wrote every dirty inode and cleared
  `VOLUME_IS_DIRTY`, so Windows was not asked to run chkdsk. Skipping the sync
  alone was not enough: in the review, the dirty inode was then written back
  after `ntfs_put_super()` had freed the volume, and the process crashed.
  Found while measuring this case.
* **No CI test reaches a failure inside the driver other than the update, nor
  an update that fails after it has written pairs.** The device wrapper can
  refuse reads and writes, but the bitmap and the run lists are in memory by
  the time they are used, and the only update failure it reaches comes before
  anything is written. Only the hooks reached the rest.

## Finding 33 **FIXED**: unmounting a read-only volume wrote to it

Found 2026-11-25 while measuring U22, and reproduced here. Present in 0.4.2.
U23 is the upstream half.

`ntfs_unmount()` skips its sync on a read-only volume, but
`ntfs_glue_teardown()` then called the platform's `sync_filesystem()`, which,
unlike Linux's, does not return early for a read-only super block. It wrote
every dirty inode, and `ntfs_sync_fs()` cleared `VOLUME_IS_DIRTY`.

* **A read-only mount of a volume marked dirty.** `VOLUME_IS_DIRTY` is still
  set after a session on this Mac that was cut off mid-write, or one that hit
  an error, and Windows sets it when it flags a disk for chkdsk. The mount
  keeps such a volume read-only ("run chkdsk in Windows") when asked with
  `NTFS_MOUNT_RDONLY_FALLBACK`, as the app always asks. Its unmount wrote
  `$Volume`'s record and its `$MFTMirr` copy with the flag cleared, so Windows
  would not run chkdsk. Measured on `empty.img` with the flag set: 2 device
  writes at unmount, and the flags went from 0x0001 to 0x0000. The same with a
  read-only mount by request, and when the flag made a read-write mount fail,
  since the failed mount's teardown synced as well.
* **A probe.** `ntfs_probe()` mounts read-only by request and unmounts, and the
  extension's check runs it. So in 0.4.2, merely checking a volume marked
  dirty cleared the mark.
* **A read-write volume that an error took read-only.** Its unmount wrote
  whatever was dirty in memory, including what the failed operation had left
  half done, and cleared the flag. U22 measured the cost: a compressed block
  that a failed rewrite had punched out reached the disk as a hole.

The teardown also left the inodes nothing held to `sb_free()`, which evicted
them after `put_super` had freed the volume. Evicting a clean inode does not use
the volume, so this did no harm while the sync came first. Skipping the sync
alone leaves dirty inodes to that eviction, which writes them through
`ni->vol`, and the process crashed.

The fix is in `core/vfs/super_glue.c`, with one change in
`platform/src/inode.c`; U23's is in `core/ntfs/super.c`:

* The teardown of a read-only volume skips the sync. After the sync of a
  read-write volume it tests for read-only again, since an error in that sync
  takes the volume read-only.
* If the mount had ended read-write, so that an error took the volume
  read-only, `ntfs_glue_stop_writes()` sets `VOLUME_IS_DIRTY` and writes
  `$Volume`'s record alone, with its mirror copy, through
  `__ntfs_write_inode()`. It writes the record even when it is not marked
  dirty: the error may have been that record's own write failing part way,
  which leaves the record torn on the disk.
* `NVolSetShutdown()` then makes `__ntfs_write_inode()` and the `$MFT` and
  page-cache writeback refuse, which is how `ntfs_put_super()`'s commits and
  the evictions write.
* The inodes nothing holds are evicted before `put_super`, as Linux's
  `generic_shutdown_super()` does. The platform's `evict_inodes()` now skips
  an inode still held without a warning, as Linux's does, since the volume
  still holds its system inodes then; `sb_free()` reports any left at the end.
* A read-write unmount is unchanged.

Untouched: the read-write cycle and the journal. A read-write session sets
`VOLUME_IS_DIRTY` on its first write and clears it when it syncs or unmounts
cleanly, as upstream's `ntfs_put_super()` does and as 0.4.2 was checked to
match on Windows. The journal is still marked clean on a read-write mount, and
Replay and Close Journal are unchanged. Windows itself does not use this flag
for an unsafe removal, a crash or Fast Startup: in every phase-4 capture of
such a disk (`tools/phase4-capture/captures`, record 3), `$Volume`'s flags were
0x0080 with the dirty bit clear, and Windows marked the disk dirty through the
journal only. So the read-only mounts this fix concerns are of a disk whose
session on this Mac was cut off mid-write, a session that hit an error, or a
disk Windows itself flagged for chkdsk.

The read-write unmount was measured against main, on `empty.img`, in three
sessions: a file written and fsynced; a file written and left dirty for the
unmount; and a directory made, a file written into it with an xattr, renamed
out, and a second file written and deleted. Each unmount made the same device
writes as main's, in offset, length and order (4, 23 and 25 writes). The
images matched byte for byte except for timestamps, in records, in their
index entries, and in the third session in 16 bytes of an index block's slack,
where the deleted file's entry had been.

After an error, the unmount adds nothing to the disk but the flag, and chkdsk
is asked to check what is there. Changes not yet on the disk are lost, as in a
crash, and what is there need not be consistent: see the first item under
"Still open". The old unmount completed the picture by writing everything,
whatever a failed operation had left half done included, and then marked the
volume clean.

What the user sees: after an error of ours, the next mount is read-only, and
the app shows read-only reason 3, whose advice ("Run chkdsk /f in Windows, or
eject it properly there") assumes that Windows set the flag.

The tests are in `core/tests/test_mount.c`:

* `test_ro_unmount_keeps_dirty`: `empty.img`, with `VOLUME_IS_DIRTY` set in both
  copies of `$Volume`'s record, opened four ways: mounted with
  `NTFS_MOUNT_RDONLY_FALLBACK`, mounted with `NTFS_MOUNT_RDONLY`, refused a
  read-write mount, and probed with `ntfs_probe()`. None of them may make a
  device write, the flag must still be set in both copies, and `ntfsck -n`
  must be clean.
* `test_error_ro_unmount`: a read-write mount, a file written and synced, then
  more of it written and a second file created, with no sync. The device
  refuses the next write into `$MFT`, during an fsync, which must fail and
  leave the volume read-only for `NTFS_RO_ERRORS`. The image is copied when
  the fsync has returned. The unmount must then write `$Volume`'s record and
  its copy and nothing else: two device writes, no byte changed outside those
  records, and the flag set in both. The second file's inode is dirty and
  unreferenced at the unmount, so the eviction order is exercised: a teardown
  that skips the sync but evicts after `put_super` crashes here, with a
  segmentation fault, or an abort under UBSan. The test also runs with
  `MallocScribble=1`, so that a quieter use of freed memory is likely to crash
  too.
* `test_errors_rw_unmount`, for U23: x.bin's bit is cleared in `$MFT`'s bitmap
  on the image, so the next create is offered x.bin's record, finds it in use,
  and takes another. The volume stays writable with `NVolErrors()` set. A sync
  and the unmount must both leave the flag set, in both copies, and `ntfsck -n`
  must be clean.
* The whole of `test_mount` counts the warnings that an inode outlived its
  unmount, and there must be none. Evicting before `put_super` without the
  quieter `evict_inodes()` logged 231 of them.

Without the fix they fail 16 checks: 14 in `test_mount` (12 in
`test_ro_unmount_keeps_dirty`, 2 in `test_error_ro_unmount`) and 2 in
`test_faults.c`. The U23 test (`test_errors_rw_unmount`) does not fail
without the fix in the fork, and that is expected, not a gap in the
test: the fork's first-write paths (`core/vfs/api.c`, `core/vfs/file.c`)
persist `VOLUME_IS_DIRTY` to the disk before any sync runs, and the
pre-existing clear-guard (`0e4c83990541`) already preserves it at the
sync and the unmount, so the flag is set either way. The set-on-errors
half closes the remaining hole — an error with no preceding write in
the session, where the flag is clear in memory and on disk — which no
test reaches: it would need read-fault injection, and the harness only
refuses writes. `test_write_fail_midtransfer` in `test_faults.c` is
reworked for the fix rather than passing as before: its torn transfer
is `$Volume`'s own record, which the unmount now writes whole again,
so the check pins dirty + whole + ntfsck-clean instead of
torn-survives.

A consequence for tests that inject an error and then remount: the volume now
comes back marked dirty, and a read-write mount of it is refused unless
`NTFS_MOUNT_RDONLY_FALLBACK` is set (see `docs/TESTING.md`).

Not taken from mainline: its `ntfs_sync_fs()` no longer clears the flag on a
healthy volume either. The flag then stays set on the disk from the first write
until a clean unmount, so a crash or a removal without eject asks Windows for
chkdsk. That is a change of policy, left for a decision of its own.

Still open:

* **Writes after an error, before the unmount.** Left as in 0.4.2 on purpose,
  by the user's decision of 2026-11-26. Stopping them can leave a disk that
  chkdsk must repair where finishing them would not.
  `test_write_fail_midtransfer` (`test_faults.c`) showed it with a barrier that
  refused every write after the error: its sync stopped at the torn write,
  leaving root's index naming a record past the end of `$MFT`, while a sync
  allowed to finish leaves an image that `ntfsck -n` finds clean. Either way
  the dirty mark makes Windows check the disk. None of these paths tests the
  read-only state: the page-cache and `$MFT` writeback test only
  `NVolShutdown()`, which the teardown sets, and `write_mft_record()` tests
  neither. Measured on a volume an error had taken read-only:
  * The rest of the failing operation. In `test_error_ro_unmount` the device
    refused a.bin's record, and the fsync made 8 more writes after it, root's
    index among them. That index names b.bin, whose record never reached the
    disk: `ntfsck -n` reports "Index entry is corrupted" and offers to remove
    the entry.
  * The page cache's background writer wrote another file's dirty page 3 s
    after the error.
  * The last put of a deleted file that was still open freed its record
    through `write_mft_record()`. FSKit's reclaimItem makes that last put.
  * The inode cache's shrink past `NTFS_INODE_CACHE_MAX` writes back each
    dirty inode it drops: 1 write for one dirty inode.
* **The inode cache's shrink can deadlock, before any error.** `iput()` shrinks
  the cache synchronously, eviction calls `iput()` again
  (`ntfs_evict_big_inode()`), and writing back a dirty inode runs
  `ntfs_inode_sync_filename()`, whose index lookup calls `iput()` again. With
  many dirty inodes in one directory the recursion blocks on a mutex held
  further up the same stack. Measured on main (`bfd3eb1`): creating more than
  4096 files in one directory, each written to, with no sync in between, hangs
  at about file 4096, with no progress for 60 s and 2 s of CPU in 10 minutes.
  It needs more than `NTFS_INODE_CACHE_MAX` dirty, unreferenced inodes. FSKit
  syncs often enough that the app is unlikely to reach it; `ntfscli` and other
  callers of the API can. To be fixed after 0.5.0 (the user's decision,
  2026-11-26).

## Finding 34 **FIXED**: a failed discard of the hibernation image left the volume writable

Found 2026-11-25 by the review of finding 33. Present in 0.4.2. It is in the
port's own code, `core/vfs/super_glue.c`, so it has no U number.

With `NTFS_MOUNT_DISCARD_HIBERNATION`, `ntfs_mount()` discards the saved Windows
session of a hibernated volume that is otherwise clean. It switches the volume
read-write with `ntfs_glue_make_rw()`, which retires the journal, then zeroes
the header of `hiberfil.sys`. When the zeroing failed, a comment said the
read-only decision below would keep the volume read-only. That decision only
names the reason, and nothing switched the volume back:

* With `NTFS_MOUNT_RDONLY_FALLBACK`, as the app always asks, the mount
  succeeded with the volume writable, while the log said "staying read-only".
  `ntfs_volume_get_info()` reported it read-write, with no reason. Measured: a
  create and a write both went through, and 16 device writes followed the
  refused one, among them the hibernation header and `VOLUME_IS_DIRTY`.
* Without the fallback, the mount failed, and its teardown synced the
  read-write volume. With U23 that sync set `VOLUME_IS_DIRTY` on the
  hibernated volume: 2 writes.

The fix, as it stands after round 59 (sweep B5), never switches the volume
read-write before the zero: `ntfs_glue_zero_hiberfil()` zeroes the header
with a raw device write while the volume is still read-only, and the normal
flow switches it read-write only after the zero succeeds. A failed zero
leaves the volume read-only for `NTFS_RO_HIBERNATED`, and nothing more
reaches it. (The original fix put `SB_RDONLY` back when the zeroing failed;
the reorder in round 59 made the put-back unnecessary, and `made_rw` went
away with it.)

`test_failed_discard_stays_read_only` in `test_mount.c` makes its own
hibernated volume: `empty.img` with a `hiberfil.sys` whose header starts
"hibr". The device refuses the header's write, which the discard makes
straight to the disk. With the fallback, the mount must succeed read-only for
`NTFS_RO_HIBERNATED` and refuse a create and a write with `-EROFS`. Without
it, the mount must fail with `-EROFS`. Either way no device write may follow
the refused one, the header must still read "hibr", and `VOLUME_IS_DIRTY` must
stay clear in both copies. Without the fix the test fails 11 checks.

Fixed in round 59 (sweep B5; design in `docs/DISCARD-SAFE-DESIGN.md`), as two
defects of one family -- the discard destroyed state it did not own:

* **The journal stays retired.** The discard now zeroes the hibernation
  image's header with a raw device write (`ntfs_glue_zero_hiberfil()` in
  `core/vfs/api.c`, run by run through the file's `$DATA` runs, flushed)
  before `ntfs_glue_make_rw()` touches the journal, while the volume is
  still read-only. A refused zero leaves the journal byte-identical.
  `test_failed_discard_leaves_journal_untouched` in `test_mount.c` snapshots
  the `$LogFile` restart pages before the mount and compares them after a
  failed discard; without the fix the pages differ and 3 device writes
  precede the refusal.
* **A successful discard hides other errors found at load.** The discard
  now re-runs the `$MFTMirr` comparison (`check_mft_mirror()`,
  `super.c:1501`, exported from `super.c` for this) before clearing
  `NVolErrors()`, and skips the discard entirely when it fails. (The
  `$Quota` load named in the paragraph above as a second setter is stale:
  quota handling was removed in 7.2 and no Quota setter remains in
  `super.c`. The only other non-fatal load setter is the logfile-empty
  action at `super.c:1724`, which the mount path never reaches -- it needs
  a non-read-only superblock, and the mount starts read-only.)
  `test_discard_with_mft_mirror_mismatch_stays_read_only` flips one byte in
  `$MFTMirr`'s copy of record 3: without the fix the mount comes up
  read-write with reason `NTFS_RO_NONE`, the create succeeds, the header is
  zeroed, and the read-write mount even rewrites the flipped byte from
  `$MFT`; with the fix it stays read-only for `NTFS_RO_HIBERNATED` with no
  device write at all. A third test, `test_discard_succeeds_read_write`,
  covers the happy path: the mount comes up read-write and the header is
  zeros on the disk. `test_mount.c` 468 checks, 0 failures; the two defect
  tests fail 9 checks without the fix.

Fixed in round 80 (sweep E18), both Swift/UI items:
* **A failed discard leaves its request behind.** `discardHibernation()` in
  `fskit/NTFS/DiskInventory.swift` now withdraws its one-shot request when
  the attempt ends, whether the extension took it or not — the same rule
  Mount R/W Anyway already followed. The withdraw is the shared static
  `DiskInventory.withdrawOneShotRequest(_:key:in:)`, tested with a
  throwaway defaults suite. The same shape in `replayJournal()` (a failed
  replay left `pendingJournalReplay` behind) is fixed in the same commit.
  `fskit/NTFSTests/DiscardRequestTests.swift` pins the helper; the
  wiring itself (the async action calling it) is verified by inspection,
  like the other DiskArbitration paths — no Swift test can drive them.
* **Discard Session… is offered where the discard cannot succeed.** The
  menu now offers it only when `Partition.discardCanSucceed`: hibernated,
  mounted read-only, journal clean, dirty mark clear — exactly the core's
  discard gate in `super_glue.c`. The dirty mark is plumbed through the
  status file into `Partition.dirty` (`refresh()`); the journal state was
  already there as `logfileClean`. Hibernation masks both in the core's
  reason ranking, which is why the menu could not use `roReason` for this.
  `DiscardRequestTests` pins the truth table. A hibernated disk that fails
  the gate now offers only Eject.
