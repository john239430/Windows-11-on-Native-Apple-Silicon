#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for AppleSdhc: the start-filter's rewrite policy plus the ADT
# evidence package.  Pure host work -- no hardware access, no m1n1 proxy
# connection, no /dev/cu.usbmodem*, nothing under m1n1/proxyclient is
# executed as a hardware tool (only imported as a library for ADT struct
# decoding, which is the sanctioned use documented in this repo's
# investigation notes).
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
driver_dir=$(dirname "$here")

echo "== AppleSdhc host tests =="
echo "-- Raw interrupt descriptor rewrite policy (AppleSdhcCore) --"
core_out="$(mktemp -d "${TMPDIR:-/tmp}/apple-sdhc-tests.XXXXXX")"
trap 'rm -rf "$core_out"' EXIT HUP INT TERM

build_and_run_core() {
  compiler="$1"
  name="$2"
  shift 2
  "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
      "$@" "$driver_dir/AppleSdhcCore.c" \
      "$here/AppleSdhcCoreTests.c" -o "$core_out/$name"
  "$core_out/$name"
}

build_and_run_core "${CC:-cc}" sdhc-core
if command -v clang >/dev/null 2>&1; then
  build_and_run_core clang sdhc-core-sanitize -fsanitize=address,undefined
fi

repo_root=$(CDPATH= cd -- "$driver_dir/../.." && pwd)
workspace_root=$(dirname "$repo_root")
m1n1_proxyclient="${AURORA_M1N1_PROXYCLIENT:-$workspace_root/m1n1/proxyclient}"
adt="${AURORA_ADT_PATH:-}"

if [ -n "$adt" ] && [ -d "$m1n1_proxyclient" ]; then
  echo
  echo "-- SD reader ADT contract --"
  PYTHONPATH="$m1n1_proxyclient" python3 "$driver_dir/verify-sdreader-adt.py" "$adt"

  echo
  echo "-- Negative test: missing ADT file must fail closed --"
  if PYTHONPATH="$m1n1_proxyclient" python3 "$driver_dir/verify-sdreader-adt.py" \
      "/nonexistent-adt-for-negative-test.bin" >/tmp/apple-sdhc-negative-test.log 2>&1; then
    echo "FAIL: verifier accepted a nonexistent ADT path (should have failed closed)" >&2
    cat /tmp/apple-sdhc-negative-test.log >&2
    exit 1
  fi
  echo "  [PASS] verifier correctly failed closed on a missing/invalid ADT"
else
  echo "apple-sdhc: SKIP ADT contract (set AURORA_ADT_PATH)"
fi

echo
echo "AppleSdhc host tests: PASS"
