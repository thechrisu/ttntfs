#!/bin/bash
# tools/test-fuzz-stale.sh - self-test for the stale-binary guard in
# tools/fuzz.sh `check`.
#
#   tools/test-fuzz-stale.sh
#
# `check` used to build the standalone runners only when they were
# missing, so after any source change it silently exercised the stale
# binary -- a pass on old code. This test touches a runner source so
# it is newer than the binary, runs `fuzz.sh check`, and requires the
# binary to have been rebuilt (mtime at or after the source's). It
# then runs `check` again with everything current and requires the
# binary to be untouched, proving the guard is cmake's dependency
# check and not an unconditional rebuild.
set -uo pipefail
. "$(dirname "$0")/env.sh"

BIN="$NTFS_ROOT/build/ntfs_fuzz_standalone"
SRC="$NTFS_ROOT/core/fuzz/fuzz_mount.c"
fail=0

mtime() { stat -c %Y "$1" 2>/dev/null || stat -f %m "$1"; }

# Baseline: one check run so the binary exists and is current.
"$NTFS_TOOLS_DIR/fuzz.sh" check >/dev/null 2>&1 || {
	echo "FAIL: baseline fuzz.sh check failed" >&2; exit 1; }
[ -x "$BIN" ] || { echo "FAIL: $BIN missing after check" >&2; exit 1; }

# Make the source newer than the binary, then check again.
touch "$SRC"
src_mtime=$(mtime "$SRC")
"$NTFS_TOOLS_DIR/fuzz.sh" check >/dev/null 2>&1 || {
	echo "FAIL: fuzz.sh check failed with stale binary" >&2; exit 1; }
bin_mtime=$(mtime "$BIN")
if [ "$bin_mtime" -ge "$src_mtime" ]; then
	echo "PASS: stale standalone rebuilt by check"
else
	echo "FAIL: check exercised stale binary (bin $bin_mtime < src $src_mtime)" >&2
	fail=1
fi

# Everything current: a further check must not rebuild.
"$NTFS_TOOLS_DIR/fuzz.sh" check >/dev/null 2>&1 || {
	echo "FAIL: fuzz.sh check failed when current" >&2; exit 1; }
if [ "$(mtime "$BIN")" -eq "$bin_mtime" ]; then
	echo "PASS: current standalone not rebuilt"
else
	echo "FAIL: check rebuilt an up-to-date binary" >&2
	fail=1
fi

exit $fail
