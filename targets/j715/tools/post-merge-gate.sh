#!/bin/sh
# SPDX-License-Identifier: MIT
#
# The J715 fork's post-merge gate: after an upstream merge, every host suite the merge
# reviewer runs, in one command, with one verdict.
#
#   1. drivers/AppleAgxWddm/tests/run-host-tests.sh  (the GPU driver's cores, the J715 G16G
#      backend's agxw-g16-job suite included, plain and ASan/UBSan, and the kernel-API safety gate)
#   2. drivers/AppleDisplay/tests/run-host-tests.sh
#   3. drivers/AppleDcp/tests/run-host-tests.sh
#   4. tests/AppleAdtCoreTests.c, built and run as its own "Host row" line says
#   5. optional (--agx16 DIR): g16/ byte-identical to the agx16 core it copies
#
# usage: nice -n 19 sh targets/j715/tools/post-merge-gate.sh [--out DIR] [--agx16 DIR]
#   --out DIR    the run's own folder; it must be absent or empty. It keeps every suite's output
#                folder and log. Default: a fresh temporary folder, kept and named at the end.
#   --agx16 DIR  an agx16 tree (include/ and src/) that drivers/AppleAgxWddm/g16/ must match file
#                for file. Without it the mirror is not checked, and the summary says so.
#
# Exit 0 only when every step ran and passed. It builds no driver: AppleAgxWddm.sys's own build
# (drivers/AppleAgxWddm/build-macos.sh, with the WDK kits) runs check-linked-kernel-stack.py and
# stays a separate step.

set -u

root=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
out=
agx16=
while [ $# -gt 0 ]; do
    case $1 in
    --out) [ $# -ge 2 ] || { echo "usage: $0 [--out DIR] [--agx16 DIR]" >&2; exit 2; }; out=$2; shift 2 ;;
    --agx16) [ $# -ge 2 ] || { echo "usage: $0 [--out DIR] [--agx16 DIR]" >&2; exit 2; }; agx16=$2; shift 2 ;;
    *) echo "usage: $0 [--out DIR] [--agx16 DIR]" >&2; exit 2 ;;
    esac
done
if [ -n "$out" ]; then
    mkdir -p "$out" || exit 1
    if [ -n "$(ls -A "$out")" ]; then
        echo "FAIL: $out is not empty; a stale result could pass for this run's" >&2
        exit 1
    fi
    out=$(CDPATH= cd -- "$out" && pwd)
else
    out=$(mktemp -d "${TMPDIR:-/tmp}/j715-post-merge-gate.XXXXXX") || exit 1
fi

failed=0
summary=
note() {
    summary="$summary$1
"
    echo "$1"
}
# step NAME COMMAND...: run it with its output in $out/NAME.log, judged by its exit status.
step() {
    name=$1
    shift
    echo "== $name"
    "$@" > "$out/$name.log" 2>&1
    status=$?
    if [ "$status" -eq 0 ]; then
        note "PASS  $name"
    else
        failed=$((failed + 1))
        note "FAIL  $name (exit $status; $out/$name.log)"
        tail -n 20 "$out/$name.log"
    fi
}

# A suite's result.json must say PASS too: an exit status alone could come from a wrapper.
result_pass() {
    grep -q '"result": "PASS"' "$1/result.json" 2>/dev/null
}

step apple-agx-wddm /bin/sh "$root/drivers/AppleAgxWddm/tests/run-host-tests.sh" --out "$out/apple-agx-wddm"
if ! result_pass "$out/apple-agx-wddm"; then
    failed=$((failed + 1))
    note "FAIL  apple-agx-wddm: result.json does not say PASS"
fi
step apple-display /bin/sh "$root/drivers/AppleDisplay/tests/run-host-tests.sh" --out "$out/apple-display"
if ! result_pass "$out/apple-display"; then
    failed=$((failed + 1))
    note "FAIL  apple-display: result.json does not say PASS"
fi
step apple-dcp /bin/sh "$root/drivers/AppleDcp/tests/run-host-tests.sh"
mkdir -p "$out/adt"
step adt-core /bin/sh -c 'cc -std=c11 -Wall -Wextra -Werror "$1" -o "$2" && "$2"' sh \
    "$root/tests/AppleAdtCoreTests.c" "$out/adt/AppleAdtCoreTests"

if [ -n "$agx16" ]; then
    mirror() {
        g16=$root/drivers/AppleAgxWddm/g16
        bad=0
        for f in agx16.h agx16_render.h agx16_session.h; do
            cmp "$agx16/include/$f" "$g16/$f" || bad=1
        done
        for f in agx16_graph_compute.c agx16_initdata.c agx16_params_g16g.h agx16_render.c \
            agx16_rtkit.c agx16_session.c; do
            cmp "$agx16/src/$f" "$g16/$f" || bad=1
        done
        # every source file in g16/ is one of the above
        for f in "$g16"/*.c "$g16"/*.h; do
            case ${f##*/} in
            agx16.h | agx16_render.h | agx16_session.h | agx16_graph_compute.c | agx16_initdata.c | \
                agx16_params_g16g.h | agx16_render.c | agx16_rtkit.c | agx16_session.c) ;;
            *) echo "g16/${f##*/} has no agx16 original"; bad=1 ;;
            esac
        done
        return $bad
    }
    step g16-mirror mirror
else
    note "SKIP  g16-mirror (no --agx16 DIR given)"
fi

echo
echo "post-merge gate: $out"
printf '%s' "$summary"
if [ "$failed" -ne 0 ]; then
    echo "post-merge gate: FAILED ($failed)"
    exit 1
fi
echo "post-merge gate: PASS"
exit 0
