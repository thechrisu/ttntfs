# tools/ — ntfsprogs, fixtures, `ntfscli`, differential tests

Everything here is host-side test infrastructure for the NTFS core
(`core/include/ntfscore.h`). Nothing in `tools/` is shipped. The reference
implementation throughout is **libntfs-3g / ntfsprogs 2026.7.7**, built from
source into `tools/.local/`; the second, independent reference is a Linux
7.1 kernel mount (see the last section).

```
tools/
  env.sh               shared paths; `. tools/env.sh` puts .local/{bin,sbin} on PATH
  build-ntfsprogs.sh   builds ntfs-3g 2026.7.7 (no FUSE) into tools/.local  [~25 s]
  common/              json.{c,h} (writer/parser), sha256.{c,h}: shared by the two C tools
  mkfixtures/          generates tools/images/*.img + *.manifest.json with libntfs-3g
  ntfscli/             CLI harness over ntfscore.h (probe/ls/cat/cp-in/mkdir/mv/rm/xattr/verify/bench)
  ntfscli-shim.sh      fake ntfscli answered by ntfs-3g; self-test of run-tests.sh
  perf-bench.sh        drives ntfscli bench; measures seq/rnd read/write on an image
  run-tests.sh         the differential test runner (verify / ground-truth / write)
  .local/              build products of build-ntfsprogs.sh          (ignored, never committed)
  images/              generated fixtures                             (ignored, never committed)
  build/               CMake trees and test logs                      (ignored)
```

## Running the checks: `tools/ci.sh`

One command for everything that can be checked without hardware, signing, or a
human:

```
tools/ci.sh            # all stages
tools/ci.sh --quick    # skip the fixture suite, the slow one
tools/ci.sh --asan     # only the ASan stage (see below)
tools/ci.sh --list     # what it will run
```

Stages: build the two NTFS toolchains, `ctest` (platform, mount decisions,
`$LogFile`, the enable-module script), the same `ctest` suite under UBSan,
`run-tests.sh all` with `NTFS_REQUIRE_FSCK=1`, the app's Swift unit tests,
and a Debug build of the app and extension. One stage failing does not stop
the rest, so a run tells you everything that is broken rather than the
first thing.

The same `ctest` suite under AddressSanitizer is a separate stage
(`tools/ci.sh --asan`, own `build-asan` dir) and runs on Linux and on
macOS 26. History: on macOS 26 ASan deadlocked inside its own initialiser
before `main()` (confirmed 2026-09-14, every test; one runaway burned a
core for 23 h), so the stage was Linux-only until 2026-11-26, when the
user asked for the macOS hang to be fixed rather than skipped. A
dedicated `asan` job in `.github/workflows/ci.yml` runs it on `macos-26`
-- that job re-tested it on the current runner image / Xcode, with the
then-current 60 s per-test `ctest` timeout bounding any hang, and the hang is gone:
run 45785443966's asan job executed all 14 tests in 35.56 s with no
stall, and run 45787227610's asan job went green (d3fbebe3 fixed the
stage's own summary assertion to accept the macOS ctest format). It
is not yet in the default `ci.sh` sequence; joining it would roughly
double the checks job's macOS time for a suite the `asan` job already
covers. The stage asserts the suite actually executed -- `ctest` must
report 100% passed over at least one test, with at least one Passed
line -- so a run that executes nothing fails loudly rather than reading
green (the 2026-09-14 failure mode).

Deliberately **not** run: `fskit/scripts/mount-test.sh`, which needs the FSKit
module enabled and a real mount, and `fskit/scripts/package.sh`, which needs the
Developer ID certificate. A release still needs a person.

`.github/workflows/ci.yml` runs the same script on `macos-26` and caches the
toolchains. The fork at `github.com/thechrisu/ttntfs` runs it on every push
to main. `tools/install-hooks.sh` installs a pre-push hook that runs
`tools/pre-push.sh` (below).

Why any of this exists: until 2026-09-14 nothing ran these suites unless someone
typed the command, and two failures sat unnoticed for a day each. `logfile_unit`
hung inside ASan's own initialiser, so its 243 checks never executed; and a
stale header aborted `ntfslog` on every fixture. Both were caught by tests that
already existed. A test nobody runs is not coverage.

## Fast local checks before pushing: `tools/pre-push.sh`

```
tools/pre-push.sh    # darwin, shellcheck, python, YAML, ci.sh --quick, fuzz check, port-diff, archs
```

This is what the pre-push hook runs, and it is the answer to "for every CI
check that fails, is there a fast local check". The stages, fast first:

| Stage | What it catches |
|---|---|
| `tools/check-darwin.sh` | macOS-only build breakage the Linux build cannot see. Preprocesses the whole C tree for `x86_64-apple-darwin` with no SDK (system headers are empty stubs in `tools/darwin-stubs/` that deliberately define nothing). It caught the `__GLIBC_PREREQ` failure of CI run 45661009566 — verified by negative test: restoring the buggy header makes it fail. Preprocess-only: it does not type-check or compile, which still needs the macOS SDK and stays CI's job. Requires clang. |
| shellcheck on `tools/*.sh` | shell bugs in the test infrastructure itself |
| `python3 -m py_compile` on `tools/*.py` | syntax errors in the guard / push helpers |
| YAML parse of `.github/workflows/*.yml` | a workflow that GitHub would refuse |
| `tools/ci.sh --quick` | toolchain + ctest + UBSan (skips the fixture suite) |
| `tools/fuzz.sh check` | seeds mount, regression images fail cleanly (standalone runner) |
| `tools/upstream-drift.sh port-diff` | what the port changed vs the pinned pristine copy (informational, <1s) |
| `tools/check-archs.sh` | the Xcode ARCHS and the CMake `CMAKE_OSX_ARCHITECTURES` default both name arm64 and x86_64 (GAPS.md §4.2); the generated project sets ARCHS nowhere. The real universal build is CI's job (`tools/ci.sh` checks both slices with `lipo`). Verified by negative test: reverting either side makes it fail. |

Not in the hook, by design: the fixture suite (`tools/run-tests.sh all`) is
slow — run it explicitly before pushing a change to the core; the ASan ctest
run (`tools/ci.sh --asan`, whole suite under AddressSanitizer in its own
`build-asan` dir, 300 s per-test timeout) is CI-only — the CI `asan` job runs
it on every push, and `tools/ci.sh --asan` still runs it locally on demand
(it left the hook in round 48, 2026-11-30, as a pre-push speedup; the
2026-09-14 macOS hang is gone on current Xcode, and its first run found three
leaks — an extent-inode `$MFT` folio, two pagecache test double-gets, eight
logfile test buffers — all fixed with regression evidence, GAPS.md §5.5); the Swift unit
tests, the app build, and the mount test need xcodebuild / signing / a real
mount and are CI-only or manual. See `docs/GAPS.md` §6 for the full
CI-stage-to-local-check mapping.

## Upstream drift: `tools/upstream-drift.sh`

Tier 0/1 files must stay diffable against upstream Linux `fs/ntfs`, so
kernel fixes can be merged (design rule 1 in `docs/PORTING.md`). The pin
(tag `v7.3`, commit in `upstream/UPSTREAM.md`) is the one source of truth.

```sh
tools/upstream-drift.sh port-diff                    # core/ntfs vs the pinned pristine copy; no network
tools/upstream-drift.sh upstream                     # pin vs latest stable v7.x; exits 1 on drift
tools/upstream-drift.sh upstream --tag v7.2          # pin vs a named tag
tools/upstream-drift.sh upstream --out drift.txt     # same report to a file (the CI artifact)
tools/test-upstream-drift.sh                         # self-test, no network (fixture repo, both exit paths)
```

`upstream` first verifies the vendored pristine copy still matches the
pinned tag byte-for-byte (a hand-edited `upstream/` is an error, exit 2),
then diffs the pinned `fs/ntfs` against the target's (per-file +/-, new
and removed files, including new subdirectories such as the WOF codec
`lib/` added in v7.3) and lists the commits that touched `fs/ntfs` in
between (GitHub API, path-filtered, paginated). The fetch is cheap on
purpose: only the two tag tips are fetched, depth 1, trees excluded
(`--filter=tree:0`), then `fs/ntfs` is sparse-checked out at each tag
— a full clone of torvalds/linux, or `git archive` in a blob-filtered
clone, downloads the whole history / whole tree and takes minutes.

`.github/workflows/upstream-drift.yml` runs it weekly (Sunday 04:00 UTC,
own concurrency group so it can never cancel a push run) and on demand.
The job fails on drift, which is the point: the report artifact is the
triage list. First report, 2026-11-25: v7.1 → v7.3 is 31 files changed
(+2944 −1411) and 124 commits — including WOF (LZX/XPRESS) support,
EA-stream fixes, compression-write fixes, a `$MFTMirr` write-offset fix
and an index_root heap OOB fix. Triage of those is a separate item
(`docs/GAPS.md` §5.3); the pin moves only after a triage, by refreshing
`upstream/` per `upstream/UPSTREAM.md`.

## Checking what we wrote: ntfsprogs-plus

`tools/build-ntfsprogs-plus.sh` builds [ntfsprogs-plus](https://github.com/ntfsprogs-plus/ntfsprogs-plus)
(pinned to 1.0.0) into `tools/.local-plus`, for one binary: its `ntfsck`, also
installed as `fsck.ntfs`. It is the only checker available without Windows that
actually verifies structure, walking the MFT, the index B-trees and the cluster
bitmap in six passes.

`run-tests.sh write` runs it with `-n` (check, never repair) on every fixture
after the write steps. Missing, it skips with a note; set `NTFS_REQUIRE_FSCK=1`
to make absence a failure, which is what CI should do.

Why it earns a second toolchain, demonstrated rather than argued: zero one
in-use MFT record in `basic-4k.img` and

| tool | verdict |
|---|---|
| Tuxera `ntfsfix -n` | "processed successfully", exit 0 |
| Tuxera `ntfsck` | `Unsupported: check_volume()`, a stub in 2026.7.7 |
| ntfsprogs-plus `ntfsck -n` | corrupt index entry, missing FILE magic, orphaned MFT, cluster bitmap mismatch; exit 4 |

It keeps its own prefix because both projects install `ntfsck`, `ntfsfix` and
`mkntfs`, and the suite needs Tuxera's `ntfsls`/`ntfscat`/`ntfsinfo` to stay the
ones on `PATH`. It is addressed by full path, never by shadowing.

It is not `chkdsk`. Windows defines NTFS, so agreement here is evidence rather
than proof, and the phase 2 gate still wants a `chkdsk /f` round trip. What this
buys is that the evidence arrives on every run instead of once per milestone.


## Quick start

```sh
tools/build-ntfsprogs.sh                # once: ntfsprogs + libntfs-3g into tools/.local
make -C tools/mkfixtures fixtures       # once: 7 images + manifests into tools/images (~7 s)
tools/run-tests.sh all                  # build ntfscli against build/libntfscore.a, run everything
```

`run-tests.sh` does the first two steps itself when their outputs are
missing, so `tools/run-tests.sh all` from a clean checkout is enough.

Requirements: Xcode command-line tools (clang, make, libtool, lipo), python3
(reads manifests; ships with the CLT), a cmake. macOS has no cmake and the
Homebrew one on this machine is an Intel binary, so `env.sh`'s `ensure_cmake`
pip-installs the official arm64 cmake+ninja wheels into `tools/.local/pip`
when none is on `PATH` (`NTFS_CMAKE=/path/to/cmake` overrides). No Homebrew
package is needed for anything in this directory.

## build-ntfsprogs.sh

```sh
tools/build-ntfsprogs.sh [--clean] [--version 2026.7.7]     # env: NTFS3G_VERSION, NTFS3G_JOBS
```

Downloads Tuxera's release tarball (sha256 pinned), configures with
`--disable-ntfs-3g` (no FUSE, no kernel bits) for the host architecture and
installs into `tools/.local`: `bin/{ntfsls,ntfscat,ntfsinfo,ntfscp,ntfsfix,
ntfsck,ntfscluster,ntfscmp,ntfstruncate,...}`, `sbin/{mkntfs,ntfsclone,
ntfslabel,ntfsresize,...}`, `lib/libntfs-3g.a`, `include/ntfs-3g/`.
Homebrew's ntfs-3g is not used (2017, x86_64). Notes: `ntfsck` in 2026.7.7 is
a quarantined stub (`Unsupported: check_volume()`, exit 1) and is reported as
SKIP by the runner; `ntfsfix -n` is the consistency check that counts.

## mkfixtures and the fixture catalogue

```sh
make -C tools/mkfixtures                 # builds ./mkfixtures against tools/.local/lib/libntfs-3g.a
make -C tools/mkfixtures fixtures        # = ./mkfixtures -o tools/images --mkntfs tools/.local/sbin/mkntfs
tools/mkfixtures/mkfixtures --help       # [-o OUTDIR] [--mkntfs PATH] [--seed N] [--force] [-v] [NAME...]
```

Each fixture is `mkntfs -F -Q -c <cluster> -L <label>` followed by a populate
function using the libntfs-3g inode API; then the image is unmounted,
re-mounted and walked again, and the manifest records what **libntfs-3g reads
back** (path, type, MFT number, size, sha256, nlink, compressed/sparse flags,
raw `file_attributes`, mtime/crtime at 100 ns, named streams with size and
sha256). Content is deterministic (xorshift64* seeded from the path and stream
name), the volume serial is set explicitly, so images are reproducible modulo
timestamps and allocation. Existing images are skipped unless `--force`.

| Image | Size / cluster | Entries | What it exercises |
|---|---|---|---|
| `basic-4k` | 256 MiB / 4 KiB | 234 (214 files) | `/files/sz/<size>/`: ~200 files of the interesting sizes (0, 1, 511, 512, 4095, 4096, 64 KiB, 1 MiB, 20 MiB), 1/3 text 2/3 random, spread over sub-directories so indexes have more than one block; `/nested/a/b/c/d`; hard links (one inode, three names, two directories); `/ads/with-streams.bin` with resident, 32-byte `com.apple.FinderInfo` and 300 KB streams; `/ads/only-stream.bin` (empty unnamed stream); `/times/` with 2001, 100 ns-precise 2009, pre-1970 and post-2038 timestamps, a directory with explicit times; `/empty-dir` |
| `cluster-512` | 128 MiB / 512 B | 231 | the same population without the 20 MiB files: smallest cluster, many runs per file |
| `cluster-64k` | 256 MiB / 64 KiB | 231 | the same at the largest cluster (index blocks smaller than a cluster; no compression possible) |
| `names` | 128 MiB / 4 KiB | 5058 (5033 files) | `/unicode/`: case-variants (`UPPER.TXT`/`upper.txt`/`Upper.Txt`), CJK, emoji (surrogate pairs), ZWJ family, NFC vs NFD `café`, combining stacks, leading space, `$`, quotes, dotfiles, C1 control; a Unicode directory; `/long/`: 255-UTF-16-unit names in ASCII and CJK (765 UTF-8 bytes) and a 255-unit directory; `/big/`: 5,000 entries in one directory inserted out of order (multi-level `$INDEX_ALLOCATION` B+ tree), resident and non-resident, plus 20 sub-directories |
| `compressed-sparse` | 128 MiB / 4 KiB | 23 | `/compressed/`: text, zeros, incompressible random, resident, `65537` bytes (one compression unit + 1), odd sizes, empty, a mixed file alternating compressible/incompressible 64 KiB blocks, a compressed file with a compressed ADS, a compressed directory whose children inherit the flag; `/sparse/`: data/hole/data with an unaligned write, hole-only (initialized_size 0), leading hole, sparse+compressed, a 1 GiB logical file with 8 KiB of data |
| `attrlist` | 64 MiB / 4 KiB | 11 | every file has an `$ATTRIBUTE_LIST`: `many-ads.bin` (40 resident streams overflow the 1 KiB base record), `fragmented.bin` (600 one-cluster extents, `$DATA` split over three MFT records; `interleaver.bin` holds the interleaved clusters), `kitchen-sink.bin` (300 KB + 12 streams + 6 hard links, each name another `$FILE_NAME` in the base record) |
| `empty` | 32 MiB / 4 KiB | 0 | freshly formatted; mount/unmount, `verify` with an empty manifest, the write tests on a blank volume |

Confirming the `attrlist` case (MFT numbers from the manifest):

```sh
. tools/env.sh
ntfsinfo -f -i 72 tools/images/attrlist.img | grep -E 'ATTRIBUTE_LIST|\$DATA'
#   Dumping attribute $ATTRIBUTE_LIST (0x20) from mft record 72 (0x48)
#   Dumping attribute $DATA (0x80) from mft record 72 (0x48)
#   Dumping attribute $DATA (0x80) from mft record 77 (0x4d)
#   Dumping attribute $DATA (0x80) from mft record 79 (0x4f)
```

How the fragmentation is forced: libntfs-3g's allocator takes an exact LCN
only as the hint of an *append*; anything else goes to the start of the
largest free range. mkfixtures reserves a contiguous region with one file,
fills the rest of the volume with another, deletes the reservation and then
appends one cluster at a time alternately to two files, so each append finds
its hint taken and lands on the next free cluster. The generator dies if the
result has fewer than 300 runs or no `$ATTRIBUTE_LIST`.

libntfs-3g quirks the generator works around are listed at the top of
`mkfixtures.c` and in `docs/progress/tools.md`.

## ntfscli

```
ntfscli [--ro] [--case-sensitive] [--allow-illegal] [--show-system] [--hide-hidden]
        [--no-fallback] [--discard] [-v|-vv|-q] COMMAND IMAGE [ARGS]

probe                        ntfs_probe(): is it NTFS? label/serial/sizes (no mount)
info                         mount + ntfs_volume_get_info()
ls [-R] [-l] [-a] [PATH]     list (default /); -l long, -a system files
stat PATH                    every ntfs_attr field + stream names (+ symlink target)
cat PATH                     unnamed stream to stdout
cp-out SRC DST               copy out (DST '-' = stdout)
cp-in HOST_SRC PATH          copy in (creates or truncates), fsync
mkdir | rmdir | rm PATH      mv OLD NEW      ln [-s] EXISTING|TARGET NEW
truncate PATH SIZE
xattr list|get|set|rm PATH [NAME] [VALUE|@FILE]    xattrs = named $DATA streams
sync                         ntfs_volume_sync()
verify MANIFEST [--no-data] [--no-times]
                             walk the volume against a mkfixtures manifest
bench [--size MiB] [--files N] [--dir PATH]
```

Exit status: 0 ok, 1 an operation failed (errno name printed), 2 usage,
3 `verify` found mismatches. Long listing: `<type c s a e> <nlink> <size>
<mtime ISO-8601, 100 ns> <name>[/]` (`c`ompressed, `s`parse, `a`ds,
`e`ncrypted).

Build (the `IMAGE` argument comes right after the command):

```sh
. tools/env.sh && ensure_cmake
# against the real core (top-level build first: cmake -S . -B build && cmake --build build)
cmake -S tools/ntfscli -B tools/build/ntfscli && cmake --build tools/build/ntfscli
# against core/stub (every operation returns ENOSYS; links without core/vfs)
cmake -S tools/ntfscli -B tools/build/ntfscli-stub -DNTFSCLI_USE_STUB=ON && cmake --build tools/build/ntfscli-stub
tools/build/ntfscli-stub/ntfscli probe tools/images/empty.img     # -> ENXIO, exit 1
```

Core selection in `ntfscli/CMakeLists.txt`: a `ntfscore` target (when added
from the top-level project) > `-DNTFSCORE_LIB=<path>` (default
`build/libntfscore.a`; `libntfsplatform.a` next to it is linked after the
core, then pthread) > `core/stub` (with `-DNTFSCLI_USE_STUB=ON`, or as a
fallback with a warning when the archive is missing). `-DNTFSCLI_SANITIZE=ON`
adds ASan+UBSan. The stub build compiles `bdev_compat.c` (a pread/pwrite
`ntfsport/bdev.h`); the real build gets `platform/src/bdev_file.c` from the
archive.

Architecture: if the archive was built by an x86_64 cmake (Homebrew's
`/usr/local/bin/cmake` runs under Rosetta and so does the `cc` it spawns),
`ld` silently ignores every member and all symbols come out undefined. The
CMake file checks `lipo -archs` and builds ntfscli for the archive's
architecture with a warning; the right fix is to configure the top-level tree
with a native cmake (`ensure_cmake` from `env.sh`).

## run-tests.sh

```
tools/run-tests.sh [options] MODE...        modes: build fixtures verify ground-truth write all
  --image NAME        only this fixture (repeatable)
  --core-lib PATH     libntfscore.a to link (default build/libntfscore.a, else a native
                      build of the top-level tree into tools/build/core)
  --stub              link ntfscli against core/stub (exercises the runner; everything fails)
  --ntfscli PATH      use this ntfscli binary (tools/ntfscli-shim.sh = ntfs-3g answering)
  --sanitize          ASan+UBSan ntfscli (and core, when it builds the core)
  --no-data --no-times    passed to `ntfscli verify`
  --quick / --max-files N ground-truth: hash at most 200 / N files per image, evenly spaced
  --keep              keep the scratch directory of write mode
  -v                  echo every command's output
```

Every check prints `PASS`/`FAIL`/`SKIP` with a one-line reason, a summary
ends the run, the exit status is 1 if anything failed (2 on setup errors),
and every command's full output is in `tools/build/test-logs/`. `LC_ALL` is
forced to a UTF-8 locale so ntfsprogs print names byte-exactly.

* **verify** — `ntfscli --ro verify IMG MANIFEST` per fixture: every manifest
  entry is looked up, `getattr` compared (type, size, nlink, compressed,
  sparse, MFT number, mtime, crtime), the unnamed stream and every named
  stream hashed, extra entries on the volume reported.
* **ground-truth** — per fixture, three checks that do not use the manifest
  for anything but stream names: (1) `ntfsls -R -l -F` and `ntfscli ls -R -l`
  are normalised to sorted `path<TAB>size` / `path/` lines and diffed;
  (2) every file (or an evenly spaced sample) is read with `ntfscat` and
  `ntfscli cat` and compared with `cmp`, exit statuses included; (3) every
  named stream in the manifest is read with `ntfscat -n` and `ntfscli xattr
  get`. Each read is a separate mount on both sides, so the full run over all
  seven images (5,500 files) takes about 2 minutes with ntfs-3g answering for
  both; `--quick` samples 200 files per image (30 s).
* **write** — per fixture, on an APFS-cloned scratch copy: `mkdir /rt-write`,
  `cp-in` a 3 MiB random file and a small one, overwrite, `mkdir` a
  sub-directory, `mv` into it, `mv` over an existing file, `truncate` shrink
  and grow, `xattr set` from a string and from a file, `xattr list`, `xattr
  rm`, `rm`, `rmdir`, `sync`. After each mutation the result is checked with
  ntfs-3g (`ntfsls`, `ntfscat`, `ntfscat -n`, `ntfsinfo -F`). Then `ntfsfix
  -n` must be clean, `ntfsck` runs (SKIP while it is a stub), the `ntfsls -R`
  listing must equal the pristine image's, and `ntfscli verify` against the
  original manifest must still pass.

Self-test of the runner (no core involved): `tools/run-tests.sh --ntfscli
tools/ntfscli-shim.sh ground-truth` must pass — the shim answers `ls`/`cat`/
`xattr get` with ntfsprogs, so this proves the normalisers, sampling and
hashing are sound. `tools/run-tests.sh --stub all` must fail every check
with `ENOSYS` and exit 1.

## A Linux 7.1 kernel mount as the second ground truth (documentation only)

ntfs-3g shares ancestry with the ported driver (both descend from
Altaparmakov's `fs/ntfs`), so agreement with it is necessary but not
sufficient. The independent reference is the in-tree Linux 7.1 `fs/ntfs`
driver itself, mounted on the same images. The cheapest way to get one on
Apple Silicon, without a GUI:

1. **Lima** (Virtualization.framework, arm64, shares `$HOME` with the guest):
   install the arm64 release tarball from github.com/lima-vm/lima (a native
   `brew install lima` needs an arm64 Homebrew; the one on this machine is
   Intel), then `limactl start --name ntfs --cpus 8 --memory 8
   template://ubuntu-lts`. The repository is visible in the guest at the same
   path, read-only by default; add a writable mount for `tools/images` in
   `~/.lima/ntfs/lima.yaml` (`mounts: - location: ~/Documents/NTFS/tools/images
   writable: true`) if the write tests are to run in the guest.
2. **Kernel**: distribution kernels lag; build 7.3 in the guest:
   `sudo apt install build-essential flex bison libssl-dev libelf-dev bc
   dwarves`, fetch `linux-7.3.tar.xz` from kernel.org, `make defconfig`,
   enable `CONFIG_NTFS_FS=y` and its write option in `menuconfig` (Filesystems
   → DOS/FAT/EXFAT/NT Filesystems → NTFS), `make -j8` (~15 min on an
   8-core M-series), `sudo make modules_install install`, reboot the VM
   (`limactl restart ntfs`) and confirm `uname -r` says 7.3. Alternatively
   `virtme-ng` (`pipx install virtme-ng; vng --build; vng --run`) boots the
   freshly built kernel with the guest's own root filesystem in QEMU
   without installing it — slower (nested virtualization is only available
   on M3+ / macOS 15+; otherwise TCG), but zero install steps.
3. **Mount and dump**:
   ```sh
   grep ntfs /proc/filesystems                                        # the 7.1 in-tree driver's name
   sudo mount -t ntfs -o loop,ro tools/images/basic-4k.img /mnt
   (cd /mnt && find . -type f -exec sha256sum {} + | sort -k2) > /tmp/basic-4k.kernel.sha
   ```
   and compare against the manifest (`path`, `sha256`) or against
   `ntfscli cp-out`. Named streams are not reachable through POSIX xattrs
   in the legacy-lineage driver, so ADS comparisons stay with ntfs-3g.
   For write-path ground truth, copy a scratch image into the guest, apply
   the same `run-tests.sh write` sequence through the kernel (`cp`, `mv`,
   `truncate`, `rm`), then `ntfscli verify` and `ntfsfix -n` it on the Mac.
4. The Windows side (`format`, `chkdsk /f` on USB media) is described in
   `docs/PORTING.md` §6 and `docs/LOGFILE.md` §7.

Not installed here: no VM is part of this checkout; `run-tests.sh` has no
kernel mode yet. When one is added it should consume the `find ... sha256sum`
listing above, which is the only exchange format needed.
