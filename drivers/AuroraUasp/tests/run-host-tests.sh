#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/aurora-uasp-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

compiler=${CC:-cc}
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Werror -O2 \
    "$root/AuroraUaspCore.c" "$root/tests/test_uasp_core.c" \
    -o "$out/test_uasp_core"
"$out/test_uasp_core"

if command -v clang >/dev/null 2>&1; then
    clang -std=c11 -Wall -Wextra -Wpedantic -Werror -O1 \
        -fsanitize=address,undefined \
        "$root/AuroraUaspCore.c" "$root/tests/test_uasp_core.c" \
        -o "$out/test_uasp_core_san"
    "$out/test_uasp_core_san"
fi
