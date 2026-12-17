#!/usr/bin/env bash
# tests/test_render_smoke.sh — headless render gate for plusalator-tui.
# Renders the UI tree into a fixed 100x30 Screen (no pty, no terminal-size
# detection — Dimension::Full() yields 0x0 without a real terminal) and
# asserts on the rendered text. Deterministic: same input, same output.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/build-tui/plusalator-tui"
TMPDIR=${TMPDIR:-/data/data/com.termux/files/usr/tmp}
export TMPDIR
mkdir -p "$TMPDIR"

if [ ! -x "$BIN" ]; then
  echo "FAIL: $BIN not found; build it first with: make tui"
  exit 1
fi

PASS=0
FAIL=0

assert_contains() { # <label> <needle> <file>
  if grep -qF -- "$2" "$3"; then
    PASS=$((PASS + 1))
  else
    FAIL=$((FAIL + 1))
    echo "FAIL: $1: rendered screen is missing '$2'"
  fi
}

# 1. Fresh screen: chrome only, no transcript entries yet.
OUT="$TMPDIR/plusalator-tui-smoke-empty.txt"
"$BIN" --render-smoke > "$OUT"
assert_contains "empty screen shows the title" "Plusalator" "$OUT"
assert_contains "empty screen shows the prompt ornament" "plusa" "$OUT"
assert_contains "empty screen shows the input arrow" "➤" "$OUT"
assert_contains "empty screen shows the help hint" "Ctrl+Q" "$OUT"
assert_contains "empty screen shows the variables pane" "variables" "$OUT"
assert_contains "empty screen shows the placeholder" "Type an expression" "$OUT"
assert_contains "empty screen status line" "20 vars · 0 funcs · rad" "$OUT"

# 2. A sample expression flows through the model into the render.
OUT="$TMPDIR/plusalator-tui-smoke-eval.txt"
"$BIN" --render-smoke "2+3" > "$OUT"
assert_contains "eval shows the echoed input" "2+3" "$OUT"
assert_contains "eval shows the result" "= 5" "$OUT"

# 3. Engine errors render caret-style diagnostics.
OUT="$TMPDIR/plusalator-tui-smoke-err.txt"
"$BIN" --render-smoke "2 3" > "$OUT"
assert_contains "error shows the caret" "^" "$OUT"
assert_contains "error shows the engine message" \
  "implicit multiplication between two numbers" "$OUT"

# 4. Variable assignment bridges into the rendered variables pane + status.
OUT="$TMPDIR/plusalator-tui-smoke-var.txt"
"$BIN" --render-smoke "zz = 40 + 2" > "$OUT"
assert_contains "assignment shows the result" "= 42" "$OUT"
assert_contains "assignment shows the variable" "zz" "$OUT"
assert_contains "assignment updates the status line" "21 vars · 0 funcs · rad" "$OUT"

# 5. The help command renders inside the transcript.
OUT="$TMPDIR/plusalator-tui-smoke-help.txt"
"$BIN" --render-smoke "help" > "$OUT"
assert_contains "help renders its key table" "Esc then q" "$OUT"
assert_contains "help renders the command list" "assign a variable" "$OUT"

echo "render smoke: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]