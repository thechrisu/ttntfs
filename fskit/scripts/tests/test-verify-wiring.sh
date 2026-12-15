#!/bin/bash
# Guards the §2.4 Swift wiring (round 217, design R213 §7 step 4):
# startCheck calls ntfs_volume_verify after the journal analysis unless
# -q, logs the C-side message verbatim, and changes no exit status.
# The wording rules (design §5) are pinned where they live: the C-side
# message strings are asserted in test_mount.c (rounds 214-216 pin the
# A/B/C lines, including dirty-B "unverified"), and the Swift test
# target cannot drive startCheck (it needs a loaded volume + FSTask),
# so this script pins the wiring structure instead:
#
#   1. Exactly one ntfs_volume_verify call site in NTFSFileSystem.swift.
#   2. The call is after ntfs_logfile_analyse (after the journal
#      analysis) and inside the `if !quick` block (before the final
#      task.didComplete(error: nil) that closes the check).
#   3. No new completion path: startCheck still has exactly three
#      task.didComplete calls (no volume, probe failure, final nil),
#      so a verify finding can never change the exit status.
#   4. The verify log line is the C message verbatim — Swift adds no
#      verdict words of its own ("clean", "passed", "verified",
#      "healthy", "safe" never appear in a verify log line).
#
# Runs against the real tree with no side effects. Takes an optional
# root directory (default: the repo root, three levels up) so negative
# controls can run it against a temp copy with an injected violation.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT="${1:-$(cd "$HERE/../../.." && pwd)}"
SWIFT="$ROOT/fskit/NTFSExtension/NTFSFileSystem.swift"
pass=0; fail=0
ok()   { pass=$((pass+1)); printf '  ok   %s\n' "$1"; }
bad()  { fail=$((fail+1)); printf '  FAIL %s\n' "$1" >&2; }
check(){ if eval "$2"; then ok "$1"; else bad "$1"; fi; }

[ -f "$SWIFT" ] || { echo "no NTFSFileSystem.swift at $SWIFT" >&2; exit 2; }

echo "verify wiring (R213 §7 step 4: warn-only, no exit-status change)"

# --- 1. exactly one verify call site --------------------------------------
CALLS=$(grep -c "ntfs_volume_verify(volume.device" "$SWIFT" || true)
check "exactly one ntfs_volume_verify call in startCheck" '[ "$CALLS" = 1 ]'
[ "$CALLS" != 1 ] && printf '  call sites: %s\n' "$CALLS" >&2

# --- 2. after the journal analysis, inside `if !quick` --------------------
CALL_LINE=$(grep -n "ntfs_volume_verify(volume.device" "$SWIFT" | head -1 | cut -d: -f1)
ANALYSE_LINE=$(grep -n "ntfs_logfile_analyse(volume.device" "$SWIFT" | head -1 | cut -d: -f1)
QUICK_LINE=$(grep -n "if !quick {" "$SWIFT" | head -1 | cut -d: -f1)
DONE_LINE=$(grep -n "task.didComplete(error: nil)" "$SWIFT" | head -1 | cut -d: -f1)
# A missing anchor is a failure of the check that needs it, not a shell
# error: default every line number to 0 when its grep finds nothing.
CALL_LINE=${CALL_LINE:-0}; ANALYSE_LINE=${ANALYSE_LINE:-0}
QUICK_LINE=${QUICK_LINE:-0}; DONE_LINE=${DONE_LINE:-0}
check "verify call is after the journal analysis" '[ "$CALL_LINE" -gt "$ANALYSE_LINE" ]'
check "verify call is inside the !quick block" '[ "$CALL_LINE" -gt "$QUICK_LINE" ]'
check "verify call is before the final didComplete" '[ "$CALL_LINE" -lt "$DONE_LINE" ]'

# --- 3. no new completion path --------------------------------------------
# startCheck runs from `func startCheck` to the next function at the
# same indent (`func startFormat`); it must still complete exactly
# three ways (no volume, probe failure, final nil).
COMPLETIONS=$(awk '/func startCheck\(/,/    func startFormat\(/' "$SWIFT" | grep -c "task.didComplete(" || true)
check "startCheck still completes exactly three ways" '[ "$COMPLETIONS" = 3 ]'
[ "$COMPLETIONS" != 3 ] && printf '  didComplete calls in startCheck: %s\n' "$COMPLETIONS" >&2

# --- 4. the verify log line is the C message verbatim ----------------------
check "verify log line is the C message verbatim, no verdict of its own" \
  "grep -qF 'task.logMessage(\"ttntfs: \\(verifyMessage)\")' '$SWIFT'"

echo "verify-wiring: $pass passed, $fail failed"
[ "$fail" = 0 ]
