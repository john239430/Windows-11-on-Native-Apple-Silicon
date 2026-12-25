#!/bin/sh
# SPDX-License-Identifier: MIT
#
# usage: run-host-tests.sh [--out DIR] [--tree DIR] [--cc PATH] [--python PATH]
#   --out DIR      the run's own output folder; it must be absent or empty. It
#                  keeps every binary, the replay records and result.json.
#                  Without it the run uses a fresh temporary folder and deletes it.
#   --tree DIR     the driver source to test: a checkout or an export holding
#                  drivers/ (default: the tree this script is in). The decoders
#                  are this checkout's tools/.
#   --cc PATH      the plain-phase compiler (default /usr/bin/cc); never $CC.
#   --python PATH  the python3 for the decoders and the result (default below).
# Exit 0 only when all 20 plain and 20 ASan/UBSan builds ran and passed and at
# least one gate record and one crash record decoded to their expectations
# (result.json "PASS"). A missing tool is "cannot run: input missing", never a
# skip. See REPAIR-20261118.md.

set -eu

# The run trusts nothing it inherits. It re-executes itself once under an
# emptied environment and /bin/sh with a fixed PATH, so a clang or python3
# earlier on PATH, CC, sanitizer options or DYLD_INSERT_LIBRARIES cannot decide
# the verdict. It passes on HOME, TMPDIR and the two J813_* inputs. The names it
# dropped are recorded in result.json (environment.dropped).
GATE_PATH=/usr/bin:/bin:/usr/sbin:/sbin
# The exported names as this shell holds them. The shell's own `export -p`,
# not /usr/bin/env: system protection strips DYLD_* from what a protected
# program sees, so env would hide a preload that this shell's children get.
gate_env_names() {
    export -p | PATH="$GATE_PATH" sed -n -e 's/^export \([A-Za-z_][A-Za-z0-9_]*\).*/\1/p' \
        -e 's/^declare -x \([A-Za-z_][A-Za-z0-9_]*\).*/\1/p'
}
gate_env_clean() {
    [ "${PATH:-}" = "$GATE_PATH" ] || return 1
    for n in $(gate_env_names); do
        case $n in
        PATH | HOME | TMPDIR | PWD | OLDPWD | SHLVL | _ | GATE_REEXEC | GATE_DROPPED) ;;
        J813_SESSION_REPLAY_DIR | J813_CRASHLOG_CAPTURE) ;;
        *) return 1 ;;
        esac
    done
}
if ! gate_env_clean; then
    if [ -n "${GATE_REEXEC:-}" ]; then
        echo "FAIL: the environment is not clean after the re-exec" >&2
        exit 1
    fi
    dropped=$(gate_env_names |
        PATH="$GATE_PATH" grep -v -x -E 'HOME|TMPDIR|J813_SESSION_REPLAY_DIR|J813_CRASHLOG_CAPTURE' |
        PATH="$GATE_PATH" sort -u | PATH="$GATE_PATH" tr '\n' ' ')
    # The marker is this shell's process id: exec keeps it, so after a real
    # re-exec GATE_REEXEC equals $$.
    exec /usr/bin/env -i PATH="$GATE_PATH" HOME="${HOME:-/var/empty}" TMPDIR="${TMPDIR:-/tmp}" \
        GATE_REEXEC=$$ GATE_DROPPED="$dropped" \
        ${J813_SESSION_REPLAY_DIR+"J813_SESSION_REPLAY_DIR=$J813_SESSION_REPLAY_DIR"} \
        ${J813_CRASHLOG_CAPTURE+"J813_CRASHLOG_CAPTURE=$J813_CRASHLOG_CAPTURE"} \
        /bin/sh "$0" "$@"
fi
# A run that did not re-execute (the caller handed over an environment that
# was already the allowed set) records "not re-executed", not GATE_DROPPED:
# that list is the caller's to write then. Even after a re-exec it is only
# what the first pass wrote, so it is a record, not a proof.
if [ "${GATE_REEXEC:-}" = "$$" ]; then gate_reexecuted=1; else gate_reexecuted=0; fi
# git reads no configuration but the repository's own. HOME passes through,
# and with it the caller's ~/.gitconfig; /usr/bin/git (Xcode's) also reads a
# system file of its own. GIT_CONFIG_NOSYSTEM drops that one.
GIT_CONFIG_GLOBAL=/dev/null
GIT_CONFIG_NOSYSTEM=1
export GIT_CONFIG_GLOBAL GIT_CONFIG_NOSYSTEM

# The toolchain: cc and clang from /usr/bin; python3 is one named interpreter,
# Homebrew's python@3.11 by absolute path (coordinator's ruling, 2026-11-18).
# The session-v7 decoder needs Python 3.10 or later (`dict | None`):
# /usr/bin/python3 is 3.9.6 and fails 12 of the 17 replay records, while
# python3.11 decodes all 17. Not whatever python3 is first on PATH. A run on
# another toolchain says so in result.json's first lines
# (toolchain_matches_baseline, toolchain_differs) and in the verdict line, and
# does not fail for it. Every python3 call is -I -B (no user site, no
# PYTHON* variables, no __pycache__ written).
resolve_gate_python() {
    for cand in \
        /opt/homebrew/opt/python@3.11/bin/python3.11 \
        /opt/homebrew/bin/python3 \
        /usr/local/bin/python3 \
        /usr/bin/python3; do
        if [ -x "$cand" ] && "$cand" -I -B -c 'import sys; sys.exit(0 if sys.version_info >= (3, 10) else 1)' 2>/dev/null; then
            printf '%s\n' "$cand"
            return 0
        fi
    done
    command -v python3 2>/dev/null || printf '%s\n' /opt/homebrew/opt/python@3.11/bin/python3.11
}
GATE_PYTHON=$(resolve_gate_python)
BASELINE_TOOLCHAIN="cc: Apple clang version 21.0.0 (clang-2100.4.1.1) | clang: Apple clang version 21.0.0 (clang-2100.4.1.1) | python3: Python 3.11.18"

EXPECTED_PLAIN=20
EXPECTED_SANITIZE=20

script_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tools=$(CDPATH= cd -- "$script_root/../.." && pwd)/tools
out_arg=
tree_arg=
cc_arg=$(command -v cc 2>/dev/null || echo /usr/bin/cc)
python_arg=$GATE_PYTHON
while [ $# -gt 0 ]; do
    case $1 in
    --out) out_arg=$2; shift 2 ;;
    --tree) tree_arg=$2; shift 2 ;;
    --cc) cc_arg=$2; shift 2 ;;
    --python) python_arg=$2; shift 2 ;;
    *) echo "usage: $0 [--out DIR] [--tree DIR] [--cc PATH] [--python PATH]" >&2; exit 2 ;;
    esac
done
if [ -n "$out_arg" ]; then
    mkdir -p "$out_arg"
    listing=$(ls -A "$out_arg") # an assignment, so a failing ls stops the run
    if [ -n "$listing" ]; then
        echo "FAIL: output folder $out_arg is not empty; a stale result or binary could pass for this run's" >&2
        exit 1
    fi
    out=$(CDPATH= cd -- "$out_arg" && pwd)
    keep=1
else
    out=$(mktemp -d "${TMPDIR:-/tmp}/apple-display-tests.XXXXXX")
    keep=0
fi
started=$(date '+%Y-%m-%d %H:%M:%S %Z')
printf '{"result": "incomplete", "started": "%s"}\n' "$started" > "$out/result.json"
plain_ran=0
sanitize_ran=0
records=0
crashlogs=0
step=setup
error=
finished=0

# result.json from the counters; PASS only when finish() asks for it.
cc_bin=
clang_bin=
python_bin=
toolchain=
disagree=
write_result() { # result error
    if [ -n "$python_bin" ] && [ -x "$python_bin" ]; then
        gate_dropped=
        if [ "$gate_reexecuted" = 1 ]; then gate_dropped=${GATE_DROPPED:-}; fi
        RESULT=$1 ERROR=$2 OUT=$out TREE_DIR=${tree:-} SCRIPT=$script_root/tests/run-host-tests.sh \
        SCRIPT_ROOT=$script_root TOOLS=$tools STARTED=$started STEP=$step \
        PLAIN=$plain_ran SANITIZE=$sanitize_ran RECORDS=$records CRASHLOGS=$crashlogs \
        EXPECTED="plain=$EXPECTED_PLAIN asan-ubsan=$EXPECTED_SANITIZE" \
        CC_BIN=$cc_bin CLANG_BIN=$clang_bin PY_BIN=$python_bin TOOLCHAIN=$toolchain \
        BASELINE_TOOLCHAIN=$BASELINE_TOOLCHAIN GATE_PATH=$GATE_PATH DROPPED=$gate_dropped \
        REEXECUTED=$gate_reexecuted \
        "$python_bin" -I -B - <<'EOF'
import hashlib, json, os, shutil, subprocess, time
from pathlib import Path
E = os.environ
git_path = shutil.which("git") or "/usr/bin/git"
def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest() if Path(p).is_file() else None
def git(*a):
    r = subprocess.run([git_path, "--no-optional-locks", "-C", E["SCRIPT_ROOT"]] + list(a),
                       capture_output=True, text=True)
    return r.stdout.strip() if r.returncode == 0 else None
def version(p):
    if not p:
        return None
    r = subprocess.run([p, "--version"], capture_output=True, text=True)
    return ((r.stdout or r.stderr).splitlines() or [None])[0]
def line(*cmd):
    try:
        r = subprocess.run(list(cmd), capture_output=True, text=True)
    except OSError:
        return None
    return ((r.stdout or "").splitlines() or [None])[0] if r.returncode == 0 else None
tree = Path(E["TREE_DIR"]) if E["TREE_DIR"] else None
# A toolchain that differs from the baselines' does not fail the run; it is said in
# the result's first lines, part by part.
differs = [("%s (the baselines': %s)" % (now, then)) for now, then in
           zip(E["TOOLCHAIN"].split(" | "), E["BASELINE_TOOLCHAIN"].split(" | ")) if now != then]
if len(E["TOOLCHAIN"].split(" | ")) != len(E["BASELINE_TOOLCHAIN"].split(" | ")):
    differs.append("toolchain %r (the baselines': %r)" % (E["TOOLCHAIN"], E["BASELINE_TOOLCHAIN"]))
# /usr/bin/cc and /usr/bin/clang are xcrun shims: the compiler that ran is the
# selected Xcode's (DEVELOPER_DIR and SDKROOT are unset after env -i).
xcrun_clang = line("/usr/bin/xcrun", "-f", "clang")
xcode = {"xcode_select_p": line("/usr/bin/xcode-select", "-p"),
         "xcrun_f_clang": xcrun_clang, "xcrun_f_clang_version": version(xcrun_clang),
         "xcrun_f_cc": line("/usr/bin/xcrun", "-f", "cc")}
reexecuted = E["REEXECUTED"] == "1"
report = {
    "result": E["RESULT"],
    "toolchain_matches_baseline": E["TOOLCHAIN"] == E["BASELINE_TOOLCHAIN"],
    "toolchain_differs": differs or None,
    "error": E["ERROR"] or None, "failed_at": None if E["RESULT"] == "PASS" else E["STEP"],
    "scope": "host: AppleDisplay portable cores, 20 C suites and 20 ASan/UBSan reruns, and the J813 session "
             "replay's gate and crash records decoded against their expectations; no hardware, no WDK",
    "started": E["STARTED"], "finished": time.strftime("%Y-%m-%d %H:%M:%S %Z"),
    "tree": str(tree) if tree else None,
    "tree_note": (tree / "TREE").read_text().strip() if tree and (tree / "TREE").is_file() else None,
    "harness": E["SCRIPT"], "harness_sha256": sha(E["SCRIPT"]),
    "harness_commit": git("rev-parse", "HEAD"),
    "harness_clean": git("status", "--porcelain", "--", E["SCRIPT"], E["TOOLS"]) == "",
    "tools": {n: {"path": str(Path(E["TOOLS"]) / n), "sha256": sha(Path(E["TOOLS"]) / n)}
              for n in ("decode-apple-display-direct-session-v7.py", "decode-apple-display-direct-crashlog.py")},
    "expected": {k: int(v) for k, v in (x.split("=") for x in E["EXPECTED"].split())},
    "ran": {"plain": int(E["PLAIN"]), "asan-ubsan": int(E["SANITIZE"])},
    "decoded": {"gate_records": int(E["RECORDS"]), "crash_records": int(E["CRASHLOGS"])},
    "cases": int(E["PLAIN"]) + int(E["SANITIZE"]) + int(E["RECORDS"]) + int(E["CRASHLOGS"]),
    "environment": {"path": E["GATE_PATH"], "reexecuted": reexecuted,
                    "dropped": E["DROPPED"].split() if reexecuted else "not re-executed",
                    "dropped_means": ("inherited and ignored: the run re-executed under env -i and /bin/sh; "
                                      "the names as its first pass listed them (a record, not a proof)")
                                     if reexecuted else
                                     "the caller's environment was already the allowed set: no re-exec",
                    "sanitizer_options": {"UBSAN_OPTIONS": "halt_on_error=1", "ASAN_OPTIONS": None,
                                          "LSAN_OPTIONS": None}},
    "toolchain": dict({k: {"path": E[v] or None, "realpath": os.path.realpath(E[v]) if E[v] else None,
                           "version": version(E[v])}
                       for k, v in (("cc", "CC_BIN"), ("clang", "CLANG_BIN"), ("python3", "PY_BIN"))},
                      git={"path": git_path, "version": version(git_path),
                           "config": "the repository's own only (GIT_CONFIG_GLOBAL=/dev/null, "
                                     "GIT_CONFIG_NOSYSTEM=1)"},
                      xcode=xcode),
    "toolchain_baseline": E["BASELINE_TOOLCHAIN"],
}
(Path(E["OUT"]) / "result.json").write_text(json.dumps(report, indent=1) + "\n")
EOF
        # The file must say what the shell decided: the shell holds the
        # verdict, and the Python above only writes it down.
        file_verdict=$(sed -n 's/^ "result": "\([A-Za-z]*\)",$/\1/p' "$out/result.json" | head -1)
        if [ "$file_verdict" != "$1" ]; then
            disagree="the verdict disagrees: the suite's own $1, result.json ${file_verdict:-unreadable}"
            echo "FAIL: $disagree" >&2
            mv "$out/result.json" "$out/result.disagreed.json"
            printf '{"result": "FAILED", "error": "%s"}\n' "$disagree" > "$out/result.json"
            return 1
        fi
    else
        printf '{"result": "%s", "error": "%s"}\n' "$1" "$2" > "$out/result.json"
    fi
}
on_exit() {
    status=$?
    if [ "$finished" = 0 ]; then
        [ -n "$error" ] || error="failed at $step (exit $status)"
        echo "apple-display host suite: FAILED: $error" >&2
        write_result FAILED "$error" || true
    fi
    if [ "$keep" = 0 ]; then rm -rf "$out"; fi
    # /bin/sh on macOS (bash 3.2) leaves $? at 0 when a syntax error ends the
    # script under this trap: a run that did not finish must not exit 0.
    if [ "$finished" = 0 ] && [ "$status" = 0 ]; then exit 1; fi
}
trap on_exit EXIT
trap 'exit 130' HUP INT TERM
input_missing() {
    error="cannot run: input missing: $1"
    echo "FAIL: $error" >&2
    exit 1
}

if [ -n "$tree_arg" ]; then
    root=$(CDPATH= cd -- "$tree_arg/drivers/AppleDisplay" 2>/dev/null && pwd) ||
        input_missing "the tree $tree_arg has no drivers/AppleDisplay"
else
    root=$script_root
fi
tree=$(CDPATH= cd -- "$root/../.." && pwd)
# Every tool by absolute path, recorded with its version.
abs_tool() { # what path
    case $2 in /*) ;; *) input_missing "$1 must be an absolute path, not $2" ;; esac
    [ -x "$2" ] || input_missing "$1 at $2"
}
abs_tool "the plain compiler (--cc)" "$cc_arg"
cc_bin=$cc_arg
clang_bin=$(command -v clang) || input_missing "clang on $GATE_PATH (the $EXPECTED_SANITIZE ASan/UBSan builds)"
abs_tool clang "$clang_bin"
abs_tool "python3 (the record decoders, --python)" "$python_arg"
python_bin=$python_arg
toolchain="cc: $("$cc_bin" --version 2>&1 | head -1) | clang: $("$clang_bin" --version 2>&1 | head -1) | python3: $("$python_bin" --version 2>&1 | head -1)"
for t in decode-apple-display-direct-session-v7.py decode-apple-display-direct-crashlog.py; do
    [ -f "$tools/$t" ] || input_missing "tools/$t"
done
echo "toolchain: $toolchain"
[ "$toolchain" = "$BASELINE_TOOLCHAIN" ] ||
    echo "NOTE: the toolchain differs from the baselines' ($BASELINE_TOOLCHAIN); result.json says so"

# UBSan reports and carries on by default; halt_on_error makes a report the
# non-zero exit that fails the build_and_run below. Set outright: inherited
# values are ignored (recorded in result.json).
UBSAN_OPTIONS=halt_on_error=1
export UBSAN_OPTIONS
unset ASAN_OPTIONS LSAN_OPTIONS

build_and_run() {
    compiler=$1
    name=$2
    shift 2

    step=$name
    # The sanitizer lines below name clang: run the resolved, absolute one.
    if [ "$compiler" = clang ]; then compiler=$clang_bin; fi
    rm -f "$out/$name"
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" -o "$out/$name"
    "$out/$name"
    case $name in
    *-sanitize) sanitize_ran=$((sanitize_ran + 1)) ;;
    *) plain_ran=$((plain_ran + 1)) ;;
    esac
}

compiler=$cc_bin
build_and_run "$compiler" brightness \
    "$root/AppleDisplayBrightnessCore.c" \
    "$root/tests/AppleDisplayBrightnessCoreTests.c"
build_and_run "$compiler" j813 \
    "$root/AppleDisplayDirectCore.c" "$root/../AppleDart/AppleDartCore.c" \
    "$root/../AppleDart/AppleDartT8110HandoffMmioCore.c" \
    "$root/tests/AppleDisplayDirectCoreTests.c"
if command -v clang >/dev/null 2>&1; then
    build_and_run clang j813-sanitize -fsanitize=address,undefined \
        "$root/AppleDisplayDirectCore.c" "$root/../AppleDart/AppleDartCore.c" \
        "$root/../AppleDart/AppleDartT8110HandoffMmioCore.c" \
        "$root/tests/AppleDisplayDirectCoreTests.c"
fi
j813_session_sources="$root/AppleDisplayDirectSessionCore.c
    $root/AppleDisplayDirectScanoutCore.c
    $root/AppleDisplayDirectCore.c
    $root/AppleDisplayModeCore.c
    $root/../AppleDart/AppleDartCore.c
    $root/../AppleDart/AppleDartHandoffCore.c
    $root/../AppleDart/AppleDartT8110HandoffMmioCore.c
    $root/../AppleRtkit/AppleAscCore.c
    $root/../AppleRtkit/AppleRtkitCore.c
    $root/../AppleRtkit/AppleRtkitRuntimeCore.c
    $root/../AppleRtkit/AppleAfkCore.c
    $root/../AppleRtkit/AppleAfkRuntimeCore.c
    $root/../AppleDcp/AppleDcpRtkitTransportCore.c
    $root/../AppleDcp/AppleDcpAfkTransportCore.c
    $root/../AppleDcp/AppleDcpDcpepCore.c
    $root/../AppleDcp/AppleDcpDcpepRuntimeCore.c
    $root/../AppleDcp/AppleDcpIomfbCore.c
    $root/../AppleDcp/AppleDcpIomfbV26ClientCore.c
    $root/../AppleDcp/AppleDcpIomfbV26Core.c
    $root/../AppleDcp/AppleDcpIomfbV27Core.c
    $root/../AppleDcp/AppleDcpSystemV26Core.c
    $root/tests/AppleDisplayDirectSessionCoreTests.c"
# Simulated-DCP replay of the J813 session. J813_SESSION_REPLAY_DIR, if set,
# receives one JSONL transcript per run (the repeatable artifact).
J813_SESSION_REPLAY_DIR=${J813_SESSION_REPLAY_DIR:-$out/j813-replay}
export J813_SESSION_REPLAY_DIR
mkdir -p "$J813_SESSION_REPLAY_DIR"
# Only this run's records may be decoded: an old record and its expect file
# would decode as "matches".
listing=$(ls -A "$J813_SESSION_REPLAY_DIR")
if [ -n "$listing" ]; then
    error="replay folder $J813_SESSION_REPLAY_DIR is not empty; its records are not this run's"
    exit 1
fi
# shellcheck disable=SC2086
build_and_run "$compiler" j813-session $j813_session_sources
if command -v clang >/dev/null 2>&1; then
    # shellcheck disable=SC2086
    build_and_run clang j813-session-sanitize -fsanitize=address,undefined \
        $j813_session_sources
fi
# The gate records the replay wrote must decode to what the run did. Counted:
# a run that decoded no gate record or no crash record is a failure.
step=decode
for record in "$J813_SESSION_REPLAY_DIR"/*.record.bin; do
    [ -e "$record" ] || break
    "$python_bin" -I -B "$tools/decode-apple-display-direct-session-v7.py" \
        "$record" --expect "${record%.record.bin}.expect.json"
    records=$((records + 1))
done
for record in "$J813_SESSION_REPLAY_DIR"/*.crashlog.bin; do
    [ -e "$record" ] || break
    "$python_bin" -I -B "$tools/decode-apple-display-direct-crashlog.py" \
        "$record" --expect "${record%.crashlog.bin}.expect.json"
    crashlogs=$((crashlogs + 1))
done
if [ "$records" -eq 0 ] || [ "$crashlogs" -eq 0 ]; then
    error="zero records decoded: $records gate records, $crashlogs crash records"
    exit 1
fi
# Items 80-84: boot 109's real crashlog region, decoded raw. Set by
# tests/check-direct-crashlog-capture.sh; the harness above already failed
# if the file is missing or its SHA-256 differs.
if [ -n "${J813_CRASHLOG_CAPTURE:-}" ]; then
    "$python_bin" -I -B "$tools/decode-apple-display-direct-crashlog.py" \
        "$J813_CRASHLOG_CAPTURE" --expect \
        "$J813_SESSION_REPLAY_DIR/j813-crashlog-b109-raw.expect.json"
fi
build_and_run "$compiler" cursor \
    "$root/AppleDisplayCursorCore.c" \
    "$root/tests/AppleDisplayCursorCoreTests.c"
build_and_run "$compiler" iomfb-mode \
    "$root/AppleDisplayIomfbModeCore.c" \
    "$root/tests/AppleDisplayIomfbModeCoreTests.c"
build_and_run "$compiler" gpu-interface \
    "$root/tests/AppleDisplayGpuInterfaceTests.c"
build_and_run "$compiler" direct-v3-diagnostics \
    "$root/tests/AppleDisplayDirectV3DiagnosticsTests.c"
build_and_run "$compiler" start-telemetry \
    "$root/tests/AppleDisplayStartTelemetryTests.c"
build_and_run "$compiler" mode-set-rebuild \
    "$root/tests/AppleDisplayModeSetRebuildTests.c"
build_and_run "$compiler" mode-set-census \
    "$root/tests/AppleDisplayModeSetCensusTests.c"
build_and_run "$compiler" j813-dmm \
    "$root/AppleDisplayDirectDmmCore.c" "$root/tests/AppleDisplayDirectDmmTests.c"
build_and_run "$compiler" mode \
    "$root/AppleDisplayModeCore.c" "$root/tests/AppleDisplayModeCoreTests.c"
build_and_run "$compiler" edid \
    "$root/AppleDisplayModeCore.c" "$root/AppleDisplayEdidCore.c" \
    "$root/tests/AppleDisplayEdidCoreTests.c"
build_and_run "$compiler" present \
    "$root/AppleDisplayModeCore.c" "$root/AppleDisplayPresentCore.c" \
    "$root/tests/AppleDisplayPresentCoreTests.c"
build_and_run "$compiler" dcp-resources \
    "$root/AppleDisplayDcpResourceCore.c" \
    "$root/tests/AppleDisplayDcpResourceCoreTests.c"
build_and_run "$compiler" scanout-map \
    "$root/../AppleDart/AppleDartCore.c" \
    "$root/../AppleDart/AppleDartHandoffCore.c" \
    "$root/AppleDisplayScanoutMapCore.c" \
    "$root/tests/AppleDisplayScanoutMapCoreTests.c"
build_and_run "$compiler" scanout-state \
    "$root/AppleDisplayScanoutStateCore.c" \
    "$root/tests/AppleDisplayScanoutStateCoreTests.c"
build_and_run "$compiler" swap \
    "$root/AppleDisplaySwapCore.c" \
    "$root/tests/AppleDisplaySwapCoreTests.c"
build_and_run "$compiler" transaction \
    "$root/AppleDisplayTransactionCore.c" \
    "$root/tests/AppleDisplayTransactionCoreTests.c"
build_and_run "$compiler" isr \
    "$root/AppleDisplayIsrCore.c" \
    "$root/tests/AppleDisplayIsrCoreTests.c"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang brightness-sanitize \
        "$root/AppleDisplayBrightnessCore.c" \
        "$root/tests/AppleDisplayBrightnessCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang cursor-sanitize \
        "$root/AppleDisplayCursorCore.c" \
        "$root/tests/AppleDisplayCursorCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang iomfb-mode-sanitize \
        "$root/AppleDisplayIomfbModeCore.c" \
        "$root/tests/AppleDisplayIomfbModeCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang gpu-interface-sanitize \
        "$root/tests/AppleDisplayGpuInterfaceTests.c" \
        -fsanitize=address,undefined
    build_and_run clang direct-v3-diagnostics-sanitize \
        "$root/tests/AppleDisplayDirectV3DiagnosticsTests.c" \
        -fsanitize=address,undefined
    build_and_run clang start-telemetry-sanitize \
        "$root/tests/AppleDisplayStartTelemetryTests.c" \
        -fsanitize=address,undefined
    build_and_run clang mode-set-rebuild-sanitize \
        "$root/tests/AppleDisplayModeSetRebuildTests.c" \
        -fsanitize=address,undefined
    build_and_run clang mode-set-census-sanitize \
        "$root/tests/AppleDisplayModeSetCensusTests.c" \
        -fsanitize=address,undefined
    build_and_run clang j813-dmm-sanitize \
        "$root/AppleDisplayDirectDmmCore.c" \
        "$root/tests/AppleDisplayDirectDmmTests.c" \
        -fsanitize=address,undefined
    build_and_run clang mode-sanitize \
        "$root/AppleDisplayModeCore.c" "$root/tests/AppleDisplayModeCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang edid-sanitize \
        "$root/AppleDisplayModeCore.c" "$root/AppleDisplayEdidCore.c" \
        "$root/tests/AppleDisplayEdidCoreTests.c" -fsanitize=address,undefined
    build_and_run clang present-sanitize \
        "$root/AppleDisplayModeCore.c" "$root/AppleDisplayPresentCore.c" \
        "$root/tests/AppleDisplayPresentCoreTests.c" -fsanitize=address,undefined
    build_and_run clang dcp-resources-sanitize \
        "$root/AppleDisplayDcpResourceCore.c" \
        "$root/tests/AppleDisplayDcpResourceCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang scanout-map-sanitize \
        "$root/../AppleDart/AppleDartCore.c" \
        "$root/../AppleDart/AppleDartHandoffCore.c" \
        "$root/AppleDisplayScanoutMapCore.c" \
        "$root/tests/AppleDisplayScanoutMapCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang scanout-state-sanitize \
        "$root/AppleDisplayScanoutStateCore.c" \
        "$root/tests/AppleDisplayScanoutStateCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang swap-sanitize \
        "$root/AppleDisplaySwapCore.c" \
        "$root/tests/AppleDisplaySwapCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang transaction-sanitize \
        "$root/AppleDisplayTransactionCore.c" \
        "$root/tests/AppleDisplayTransactionCoreTests.c" \
        -fsanitize=address,undefined
    build_and_run clang isr-sanitize \
        "$root/AppleDisplayIsrCore.c" \
        "$root/tests/AppleDisplayIsrCoreTests.c" \
        -fsanitize=address,undefined
fi

# A complete run, or a failure: every declared build ran (set -e stopped at the
# first that failed).
step=verdict
if [ "$plain_ran" -ne "$EXPECTED_PLAIN" ] || [ "$sanitize_ran" -ne "$EXPECTED_SANITIZE" ]; then
    error="partial run: plain $plain_ran of $EXPECTED_PLAIN, asan-ubsan $sanitize_ran of $EXPECTED_SANITIZE"
    exit 1
fi
if ! write_result PASS ""; then
    error=$disagree
    exit 1
fi
finished=1
toolchain_note=
[ "$toolchain" = "$BASELINE_TOOLCHAIN" ] || toolchain_note=" [the toolchain differs from the baselines']"
echo "apple-display host suite: PASS (plain $plain_ran/$EXPECTED_PLAIN, asan-ubsan $sanitize_ran/$EXPECTED_SANITIZE, decoded $records gate + $crashlogs crash records)$toolchain_note"
