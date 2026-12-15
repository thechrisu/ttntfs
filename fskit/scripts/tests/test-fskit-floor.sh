#!/bin/bash
# Guards the §4.3 macOS floor (round 210): the API floor is macOS 15.4,
# so no post-15.4 FSKit symbol may appear in the fskit/ sources, and the
# deployment target may not drop below 15.4.
#
#   1. Denylist: every FSKit symbol added in macOS 26.0 (V2), 26.4 (V2_4),
#      27.0 (V3) or 27.3 (V3_3), from the Xcode SDK header diffs
#      (see docs/R210-MACOS-FLOOR-DESIGN.md §3). Comment lines are
#      stripped before grepping: a symbol named in prose is not a use
#      (Options.swift's comment explaining the NTFSMountOptions prefix
#      names FSVolume.MountOptions).
#   2. Deployment target: fskit/project.yml and the generated
#      fskit/NTFS.xcodeproj/project.pbxproj must agree and be >= 15.4.
#      Today both say 26.0; a lowering round moves them together.
#
# Runs against the real tree with no side effects. Takes an optional
# root directory (default: the repo root, three levels up) so negative
# controls can run it against a temp copy with an injected violation.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT="${1:-$(cd "$HERE/../../.." && pwd)}"
FSKIT="$ROOT/fskit"
pass=0; fail=0
ok()   { pass=$((pass+1)); printf '  ok   %s\n' "$1"; }
bad()  { fail=$((fail+1)); printf '  FAIL %s\n' "$1" >&2; }
check(){ if eval "$2"; then ok "$1"; else bad "$1"; fi; }

[ -d "$FSKIT" ] || { echo "no fskit/ at $FSKIT" >&2; exit 2; }

echo "fskit floor (macOS 15.4)"

# --- 1. no post-15.4 FSKit symbol in the sources ---------------------------
# One pattern per line; \b keeps NTFSMountOptions (our own type) from
# matching the FSKit FSMountOptions typedef.
DENY='FSGenericURLResource|FSPathURLResource|cancellationHandler|enableOpenUnlinkEmulation|requestedMountOptions|mountSingleVolume|openFileSystemExtensionsSettings|tryReclaim|DataCacheHandler|AccessCheckHandler|XattrHandler|FSDataCacheError|FSContext|FSVolumeHandlerResult|createMutableRawSpan|FSExtentType|setCacheState|supportedRenameFlags|FSVolume\.MountOptions|FSVolume\.Handler|OpenCloseHandler|ReadWriteHandler|RenameHandler|SeekRegionHandler|PreallocateHandler|ItemDeactivationHandler|KernelOffloadedIOHandler|\bFSMountOptions\b'
# Strip comments into a temp copy, then grep the code that remains:
# `//` to end of line, single-line /* */ spans, and block-comment
# continuation lines starting with *. A symbol named in prose is not a
# use (Options.swift's comment explaining the NTFSMountOptions prefix
# names FSVolume.MountOptions). No code line in these sources starts
# with * and names an FSKit type, so the continuation rule cannot hide
# a real use.
TMPDIR_FLOOR=$(mktemp -d)
trap 'rm -rf "$TMPDIR_FLOOR"' EXIT
find "$FSKIT" \( -name '*.swift' -o -name '*.m' -o -name '*.h' -o -name '*.c' \) -print0 \
  | while IFS= read -r -d '' f; do
      rel="${f#$FSKIT/}"
      mkdir -p "$TMPDIR_FLOOR/$(dirname "$rel")"
      sed -E -e 's:/\*[^*]*\*/::g' -e 's://.*$::' -e '/^[[:space:]]*\*/d' "$f" > "$TMPDIR_FLOOR/$rel"
    done
HITS=$(grep -rEn "$DENY" "$TMPDIR_FLOOR" 2>/dev/null | sed "s|$TMPDIR_FLOOR/||" || true)
check "no post-15.4 FSKit symbol in fskit/ sources" '[ -z "$HITS" ]'
[ -n "$HITS" ] && printf '%s\n' "$HITS" >&2

# --- 2. deployment target >= 15.4, project.yml and pbxproj in sync ---------
# Pure-shell dotted-version compare: `sort -V` is a GNU extension and
# `wc -l` pads its count on macOS (BSD wc), so neither is portable
# here — the first version of this script failed on the macOS runner
# on exactly the wc padding ("pbxproj has a single deployment target").
ver_ge() {
  awk -v a="$1" -v b="$2" 'BEGIN {
    n = split(a, av, "."); m = split(b, bv, ".")
    for (i = 1; i <= (n > m ? n : m); i++) {
      x = (i <= n ? av[i] : 0) + 0; y = (i <= m ? bv[i] : 0) + 0
      if (x > y) exit 0; if (x < y) exit 1
    }
    exit 0
  }'
}
YML_TARGET=$(grep -A2 'deploymentTarget:' "$FSKIT/project.yml" | grep -oE 'macOS: "[0-9]+\.[0-9]+"' | grep -oE '[0-9]+\.[0-9]+' | head -1)
YML_BUILD=$(grep -oE 'MACOSX_DEPLOYMENT_TARGET: "[0-9]+\.[0-9]+"' "$FSKIT/project.yml" | grep -oE '[0-9]+\.[0-9]+' | head -1)
PBX_TARGETS=$(grep -oE 'MACOSX_DEPLOYMENT_TARGET = [0-9]+\.[0-9]+;' "$FSKIT/NTFS.xcodeproj/project.pbxproj" | grep -oE '[0-9]+\.[0-9]+' | sort -u)
check "project.yml deploymentTarget parses" '[ -n "$YML_TARGET" ]'
check "project.yml build setting parses" '[ -n "$YML_BUILD" ]'
check "pbxproj deployment targets parse" '[ -n "$PBX_TARGETS" ]'
check "project.yml targets agree ($YML_TARGET vs $YML_BUILD)" '[ "$YML_TARGET" = "$YML_BUILD" ]'
check "pbxproj has a single deployment target" '[ "$(printf "%s" "$PBX_TARGETS" | grep -c .)" = 1 ]'
check "pbxproj target matches project.yml ($PBX_TARGETS vs $YML_TARGET)" '[ "$PBX_TARGETS" = "$YML_TARGET" ]'
if [ -n "$YML_TARGET" ]; then
  check "deployment target $YML_TARGET >= 15.4" "ver_ge $YML_TARGET 15.4"
fi

echo "fskit-floor: $pass passed, $fail failed"
[ "$fail" = 0 ]
