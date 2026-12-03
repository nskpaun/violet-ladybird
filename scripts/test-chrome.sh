#!/usr/bin/env bash
# Host tests of the chrome's pure modules (no Ladybird, no violet crate):
# chrome/src/feedback.rs, the load progress bar, tap marks and the spinner.
#   ./scripts/test-chrome.sh
# RUSTC picks the compiler (default: rustc on PATH).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/host-tests"
mkdir -p "$OUT"
"${RUSTC:-rustc}" --edition=2021 --test -O "$ROOT/chrome/src/feedback.rs" -o "$OUT/feedback"
"$OUT/feedback"
