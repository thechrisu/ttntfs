#!/bin/bash
# Guards the §2.4 replay wording (round 212): journal replay is
# implemented and enabled opt-in since round 53, so no fskit/ Swift
# source may claim it is not enabled or that it stays refused. The
# Windows-journal caveat is still true (§1.5: no real v2.0 log image),
# so the kept clause must survive any future rewording of the message.
#
#   1. Denylist over fskit/*.swift (code strings and comments alike —
#      the stale claims lived in both): "replay is not enabled" in any
#      case, and "replay itself stays refused".
#   2. Positive pin: NTFSFileSystem.swift still contains "has not yet
#      been checked against a journal" — the kept §1.5 clause.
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

echo "replay messages (round 53: replay is opt-in, not refused)"

# --- 1. no stale replay-refusal claim in the Swift sources -----------------
HITS_ENABLED=$(grep -rEin "replay is not enabled" "$FSKIT" --include='*.swift' 2>/dev/null || true)
check "no 'replay is not enabled' in fskit/ Swift sources" '[ -z "$HITS_ENABLED" ]'
[ -n "$HITS_ENABLED" ] && printf '%s\n' "$HITS_ENABLED" >&2
HITS_REFUSED=$(grep -rEn "replay itself stays refused" "$FSKIT" --include='*.swift' 2>/dev/null || true)
check "no 'replay itself stays refused' in fskit/ Swift sources" '[ -z "$HITS_REFUSED" ]'
[ -n "$HITS_REFUSED" ] && printf '%s\n' "$HITS_REFUSED" >&2

# --- 2. the kept §1.5 clause survives --------------------------------------
# The startCheck message keeps "has not yet been checked against a
# journal Windows wrote" until §1.5 lands a real v2.0 log image; the
# string is split across two Swift literals, so pin the first fragment.
check "NTFSFileSystem.swift keeps the Windows-journal clause" \
  "grep -q 'has not yet been checked against a journal' '$FSKIT/NTFSExtension/NTFSFileSystem.swift'"

echo "replay-messages: $pass passed, $fail failed"
[ "$fail" = 0 ]
