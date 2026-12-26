#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for AppleAgxWddm's portable cores.
#
# Convention matches the rest of the repo (see drivers/AppleDart/tests/): each
# suite is a standalone C11 main() built with strict warnings-as-errors against
# host clang with NO WDK on the include path, then rebuilt and rerun under
# ASan/UBSan when clang is available.
#
# tests/run-platform-host-tests.sh picks this up automatically by glob.
#
# usage: run-host-tests.sh [--out DIR] [--tree DIR] [--m1n1-git DIR] [--cc PATH] [--python PATH]
#   --cc PATH       the plain-phase compiler (default /usr/bin/cc); never $CC.
#   --python PATH   the python3 for the safety checks and the verdict (default below).
#   --out DIR       the run's own output folder; it must be absent or empty. It
#                   keeps the input read from git, every binary, every log and
#                   result.json. Without it the run uses a fresh temporary
#                   folder and deletes it at exit.
#   --tree DIR      the source tree to test: a checkout or an export holding
#                   drivers/ (default: the tree this script is in). Every
#                   source, suite and safety-check script comes from it.
#   --m1n1-git DIR  also run the legacy J414s backing-pool parity suite: the
#                   driver's AGBP v1 layout (core/agxw_backing_pool.h) against
#                   src/gpu_backing_pool_abi.h at m1n1 3b04bd5, the retired
#                   m1n1 fork for the J414s (T6020, G14 'S'), read from this
#                   local m1n1 git repository. There is no default. Only its
#                   object store is read: the branch it has checked out does
#                   not matter. Nothing is fetched.
#
# Without --m1n1-git the legacy suite does not run. It is not part of the J813
# agreement (core/agxw_agreement.h, section 7). The run prints and records in
# result.json ("not_run") exactly one line saying so; that is not a failure.
#
# Exit 0 only when every declared suite and check ran and passed (result.json
# "PASS"): 38 plain suites, 39 with --m1n1-git. A missing input is a failure
# ("cannot run: input missing"), never a skip. See REPAIR-20261118.md.

set -eu

# The run trusts nothing it inherits. It re-executes itself once under an
# emptied environment and /bin/sh with a fixed PATH, so a clang or python3
# earlier on PATH, CC, sanitizer options or DYLD_INSERT_LIBRARIES cannot decide
# the verdict. It passes on HOME and TMPDIR only. The names it dropped are
# recorded in result.json (environment.dropped). AURORA_M1N1_ROOT is one of
# them now: the m1n1 repository comes from --m1n1-git alone.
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
        *) return 1 ;;
        esac
    done
}
if ! gate_env_clean; then
    if [ -n "${GATE_REEXEC:-}" ]; then
        echo "FAIL: the environment is not clean after the re-exec" >&2
        exit 1
    fi
    dropped=$(gate_env_names | PATH="$GATE_PATH" grep -v -x -E 'HOME|TMPDIR' |
        PATH="$GATE_PATH" sort -u | PATH="$GATE_PATH" tr '\n' ' ')
    # The marker is this shell's process id: exec keeps it, so after a real
    # re-exec GATE_REEXEC equals $$.
    exec /usr/bin/env -i PATH="$GATE_PATH" HOME="${HOME:-/var/empty}" TMPDIR="${TMPDIR:-/tmp}" \
        GATE_REEXEC=$$ GATE_DROPPED="$dropped" \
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

# The toolchain: cc and clang from /usr/bin (the programs every earlier baseline
# used), and one named python3 for our tooling, Homebrew's python@3.11 by
# absolute path (the coordinator's ruling for the display suite, applied here).
# Earlier baselines ran miniforge's 3.10.12 from PATH; /usr/bin/python3 is
# Xcode's 3.9.6. A run on another toolchain says so in result.json's first
# lines (toolchain_matches_baseline, toolchain_differs) and in the verdict
# line, and does not fail for it. Every python3 call is -I -B: HOME passes
# through, and without -I the caller's user site (usercustomize, .pth) would
# run inside the verdict; -B keeps __pycache__ out of the tested tree.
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

# The legacy J414s backing-pool parity suite (--m1n1-git only). Its input is
# gpu_backing_pool_abi.h as m1n1 3b04bd5 introduced it (2026-08-14 16:56:59),
# 2m45s before 21f54f6 added AgxwBackingPoolParityTests.c against it. Every later
# version of the file differs only in comments, whitespace and the copyright line.
# That m1n1 is the retired fork for the J414s; both sides of the parity are
# hard-coded to T6020 / G14 'S'. It certifies nothing about the J813.
M1N1_ABI_COMMIT=3b04bd5434affc34d97bdef931710021b913080b
M1N1_ABI_PATH=src/gpu_backing_pool_abi.h
LEGACY_PARITY_NOT_RUN="legacy J414s backing-pool parity: not run, not part of the J813 agreement (Aura produces no pool; the driver's J813 paths never acquire one)"

# What a complete run is. A run that does less is a failure, not a pass. The
# legacy J414s backing-pool parity suite is one more plain suite, counted only
# when --m1n1-git asks for it (below, after the arguments). J715's
# agxw-g16-job adds one plain and one ASan/UBSan suite to upstream's 37 and 36.
EXPECTED_PLAIN=38
EXPECTED_SANITIZE=37
EXPECTED_SAFETY=2

script_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out_arg=
tree_arg=
m1n1_arg=
legacy_parity=0
cc_arg=$(command -v cc 2>/dev/null || echo /usr/bin/cc)
python_arg=$GATE_PYTHON
while [ $# -gt 0 ]; do
    case $1 in
    --out) out_arg=$2; shift 2 ;;
    --tree) tree_arg=$2; shift 2 ;;
    --m1n1-git) m1n1_arg=$2; legacy_parity=1; shift 2 ;;
    --cc) cc_arg=$2; shift 2 ;;
    --python) python_arg=$2; shift 2 ;;
    *) echo "usage: $0 [--out DIR] [--tree DIR] [--m1n1-git DIR] [--cc PATH] [--python PATH]" >&2; exit 2 ;;
    esac
done
# Asked for explicitly, the legacy suite is declared and must run and pass.
if [ "$legacy_parity" = 1 ]; then EXPECTED_PLAIN=$((EXPECTED_PLAIN + 1)); fi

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
    out=$(mktemp -d "${TMPDIR:-/tmp}/apple-agx-wddm-tests.XXXXXX")
    keep=0
fi
finish_reached=0
cleanup() {
    status=$?
    if [ "$keep" = 0 ]; then rm -rf "$out"; fi
    # /bin/sh on macOS (bash 3.2) leaves $? at 0 when a syntax error, an
    # unbound variable or a failed ${x:?} ends the script under an EXIT trap:
    # a run that never reached finish() must not exit 0 (result.json still
    # says "incomplete").
    if [ "$finish_reached" != 1 ] && [ "$status" = 0 ]; then exit 1; fi
}
trap cleanup EXIT
trap 'cleanup; exit 130' HUP INT TERM
mkdir "$out/bin" "$out/logs" "$out/inputs"
: > "$out/suites.tsv"
started=$(date '+%Y-%m-%d %H:%M:%S %Z')

hdr=
hdr_blob=
cc_bin=
clang_bin=
python_bin=
toolchain=
not_run=
m1n1_git=$m1n1_arg
tree=${tree_arg:-$script_root/../..}
root=$tree/drivers/AppleAgxWddm

# Writes result.json from suites.tsv and judges the run: PASS only with no error,
# no failed row and every declared count met. Exits with the verdict.
finish() {
    finished_at=$(date '+%Y-%m-%d %H:%M:%S %Z')
    # Without its python3 the verdict cannot be computed: record the failure plainly.
    if [ -z "$python_bin" ] || [ ! -x "$python_bin" ]; then
        printf '{"result": "FAILED", "error": "%s"}\n' "${1:-no python3 for the verdict}" > "$out/result.json"
        finish_reached=1
        exit 1
    fi
    gate_dropped=
    if [ "$gate_reexecuted" = 1 ]; then gate_dropped=${GATE_DROPPED:-}; fi
    set +e
    OUT=$out ERROR=$1 TREE_DIR=$tree ROOT_DIR=$root SCRIPT=$script_root/tests/run-host-tests.sh \
    SCRIPT_ROOT=$script_root LEGACY_PARITY=$legacy_parity M1N1_GIT=$m1n1_git \
    ABI_COMMIT=$M1N1_ABI_COMMIT ABI_PATH=$M1N1_ABI_PATH NOT_RUN=$not_run \
    HDR=$hdr HDR_BLOB=$hdr_blob STARTED=$started FINISHED=$finished_at \
    CC_BIN=$cc_bin CLANG_BIN=$clang_bin PY_BIN=$python_bin TOOLCHAIN=$toolchain \
    BASELINE_TOOLCHAIN=$BASELINE_TOOLCHAIN GATE_PATH=$GATE_PATH DROPPED=$gate_dropped \
    REEXECUTED=$gate_reexecuted \
    EXPECTED="plain=$EXPECTED_PLAIN asan-ubsan=$EXPECTED_SANITIZE safety=$EXPECTED_SAFETY" \
    "$python_bin" -I -B - > "$out/logs/verdict.log" <<'EOF'
import hashlib, json, os, shutil, subprocess, sys
from pathlib import Path

E = os.environ
def version(p):
    if not p:
        return None
    r = subprocess.run([p, "--version"], capture_output=True, text=True)
    return ((r.stdout or r.stderr).splitlines() or [None])[0]
out = Path(E["OUT"])
def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()
expected = {k: int(v) for k, v in (x.split("=") for x in E["EXPECTED"].split())}
rows = [l.split("\t") for l in (out / "suites.tsv").read_text().splitlines() if l]
cases = [{"case": n, "phase": p, "verdict": v, "detail": d} for p, n, v, d in rows]
ran = {k: sum(1 for c in cases if c["phase"] == k) for k in expected}
passed = {k: sum(1 for c in cases if c["phase"] == k and c["verdict"] == "PASS") for k in expected}
failures = ["FAIL %s (%s): %s" % (c["case"], c["phase"], c["detail"]) for c in cases if c["verdict"] != "PASS"]
error = E["ERROR"] or None
if not error and not cases:
    error = "zero suites ran"
short = ["%s ran %d of %d" % (k, ran[k], expected[k]) for k in expected if ran[k] != expected[k]]
if not error and short:
    error = "partial run: " + "; ".join(short)
result = "PASS" if not error and not failures else "FAILED"

tree = Path(E["TREE_DIR"])
root = Path(os.path.normpath(E["ROOT_DIR"]))
# Every file a compile read, .c and headers, from the -MM lists; keyed relative to
# the tree (or to the output folder, for the input read from git).
def key(p):
    for base, tag in ((out, "<out>/"), (tree, "")):  # out first: it may sit inside the tree
        rel = os.path.relpath(p, base)
        if not rel.startswith(".."):
            return tag + rel
    return p
sources = {}
for deps in sorted((out / "logs").glob("*.deps")):
    for line in deps.read_text().replace("\\\n", " ").splitlines():
        for p in line.split(":", 1)[1].split() if ":" in line else []:
            p = os.path.normpath(p)
            if Path(p).is_file():
                sources[key(p)] = sha(p)
digest = hashlib.sha256("".join("%s %s\n" % (p, h)
                                for p, h in sorted(sources.items())).encode()).hexdigest()
def git(*a):
    # --no-optional-locks: status must not refresh the harness checkout's index.
    r = subprocess.run(["git", "--no-optional-locks", "-C", E["SCRIPT_ROOT"]] + list(a),
                       capture_output=True, text=True)
    return r.stdout.strip() if r.returncode == 0 else None
def line(*cmd):
    try:
        r = subprocess.run(list(cmd), capture_output=True, text=True)
    except OSError:
        return None
    return ((r.stdout or "").splitlines() or [None])[0] if r.returncode == 0 else None
# A toolchain that differs from the baselines' does not fail the run; it is said in
# the result's first lines, part by part.
differs = [("%s (the baselines': %s)" % (now, then)) for now, then in
           zip(E["TOOLCHAIN"].split(" | "), E["BASELINE_TOOLCHAIN"].split(" | ")) if now != then]
if len(E["TOOLCHAIN"].split(" | ")) != len(E["BASELINE_TOOLCHAIN"].split(" | ")):
    differs.append("toolchain %r (the baselines': %r)" % (E["TOOLCHAIN"], E["BASELINE_TOOLCHAIN"]))
# /usr/bin/cc and /usr/bin/clang are xcrun shims on macOS; on Linux xcrun is absent.
xcrun_clang = line("/usr/bin/xcrun", "-f", "clang")
xcode = {"xcode_select_p": line("/usr/bin/xcode-select", "-p"),
         "xcrun_f_clang": xcrun_clang, "xcrun_f_clang_version": version(xcrun_clang),
         "xcrun_f_cc": line("/usr/bin/xcrun", "-f", "cc")}
git_path = shutil.which("git") or "/usr/bin/git"
reexecuted = E["REEXECUTED"] == "1"
report = {
    "result": result,
    "toolchain_matches_baseline": E["TOOLCHAIN"] == E["BASELINE_TOOLCHAIN"],
    "toolchain_differs": differs or None,
    "error": error,
    "scope": "host: AppleAgxWddm portable cores, %d C suites, %d ASan/UBSan reruns, the kernel-API safety gate; "
             "no hardware, no WDK" % (expected["plain"], expected["asan-ubsan"]),
    "started": E["STARTED"], "finished": E["FINISHED"],
    "tree": os.path.normpath(str(tree)),
    "tree_note": (tree / "TREE").read_text().strip() if (tree / "TREE").is_file() else None,
    "harness": E["SCRIPT"], "harness_sha256": sha(E["SCRIPT"]),
    "harness_blob": subprocess.run(["git", "hash-object", E["SCRIPT"]], capture_output=True,
                                   text=True).stdout.strip() or None,
    "harness_commit": git("rev-parse", "HEAD"),
    "harness_clean": git("status", "--porcelain", "--", E["SCRIPT"]) == "",
    # Suites deliberately not run, each one line saying why (not a failure).
    "not_run": [E["NOT_RUN"]] if E["NOT_RUN"] else [],
    # The legacy J414s backing-pool parity suite's input, only when --m1n1-git asked for it.
    "inputs": {"gpu_backing_pool_abi.h": {
        "suite": "legacy J414s backing-pool parity (m1n1 3b04bd5, T6020 / G14 'S'; not part of the J813 agreement)",
        "repo": os.path.normpath(E["M1N1_GIT"]) if E["M1N1_GIT"] else None,
        "commit": E["ABI_COMMIT"], "path": E["ABI_PATH"],
        "blob": E["HDR_BLOB"] or None, "copy": E["HDR"] or None,
        "sha256": sha(E["HDR"]) if E["HDR"] and Path(E["HDR"]).is_file() else None}}
              if E["LEGACY_PARITY"] == "1" else {},
    "sanitizer_env": {
        "used": {"UBSAN_OPTIONS": "halt_on_error=1", "ASAN_OPTIONS": None, "LSAN_OPTIONS": None},
        "inherited_ignored": {k: ("dropped" if k in E["DROPPED"].split() else None)
                              for k in ("ASAN_OPTIONS", "UBSAN_OPTIONS", "LSAN_OPTIONS")}},
    "environment": {"path": E["GATE_PATH"], "reexecuted": reexecuted,
                    "dropped": E["DROPPED"].split() if reexecuted else "not re-executed",
                    "dropped_means": ("inherited and ignored: the run re-executed under env -i and /bin/sh; "
                                      "the names as its first pass listed them (a record, not a proof)")
                                     if reexecuted else
                                     "the caller's environment was already the allowed set: no re-exec"},
    "toolchain": dict({k: {"path": E[v] or None, "realpath": os.path.realpath(E[v]) if E[v] else None,
                           "version": version(E[v])}
                       for k, v in (("cc", "CC_BIN"), ("clang", "CLANG_BIN"), ("python3", "PY_BIN"))},
                      git={"path": git_path, "version": version(git_path),
                           "config": "the repository's own only (GIT_CONFIG_GLOBAL=/dev/null, "
                                     "GIT_CONFIG_NOSYSTEM=1)"},
                      xcode=xcode),
    "toolchain_baseline": E["BASELINE_TOOLCHAIN"],
    "expected": expected, "ran": ran, "passed": passed,
    "cases": cases, "failures": failures,
    "sources": sources, "sources_digest": digest,
}
(out / "result.json").write_text(json.dumps(report, indent=1) + "\n")
print("apple-agx-wddm host gate: %s (%s)%s%s" % (
    result, ", ".join("%s %d/%d" % (k, passed[k], expected[k]) for k in expected),
    (": " + error) if error else "",
    " [the toolchain differs from the baselines']" if differs else ""))
for f in failures:
    print(f)
sys.exit(0 if result == "PASS" else 1)
EOF
    status=$?
    cat "$out/logs/verdict.log"
    # The verdict once more, by this shell alone, from suites.tsv and the error.
    # The Python above wrote result.json, printed its line and chose its exit
    # status; nothing it runs can patch this. All three must say what the shell
    # says, or the run fails and says so.
    gate_verdict=$(awk -F '\t' -v want="$EXPECTED_PLAIN $EXPECTED_SANITIZE $EXPECTED_SAFETY" '
        { ran[$1]++; if ($3 != "PASS") bad = 1 }
        END {
            split(want, w, " ")
            if (ran["plain"] + 0 != w[1] + 0 || ran["asan-ubsan"] + 0 != w[2] + 0 || ran["safety"] + 0 != w[3] + 0) bad = 1
            print (NR > 0 && !bad) ? "PASS" : "FAILED"
        }' "$out/suites.tsv")
    [ -z "$1" ] || gate_verdict=FAILED
    file_verdict=$(sed -n 's/^ "result": "\([A-Z]*\)",$/\1/p' "$out/result.json" | head -1)
    printed_verdict=$(sed -n 's/^apple-agx-wddm host gate: \([A-Z]*\) .*/\1/p' "$out/logs/verdict.log" |
        head -1)
    if [ "$status" = 0 ]; then exit_verdict=PASS; else exit_verdict=FAILED; fi
    if [ "$gate_verdict" != "$file_verdict" ] || [ "$gate_verdict" != "$printed_verdict" ] ||
        [ "$gate_verdict" != "$exit_verdict" ]; then
        disagree="the verdict disagrees: the gate's own $gate_verdict, result.json ${file_verdict:-unreadable}, printed ${printed_verdict:-none}, exit $status"
        echo "FAIL: $disagree" >&2
        mv "$out/result.json" "$out/result.disagreed.json"
        printf '{"result": "FAILED", "error": "%s"}\n' "$disagree" > "$out/result.json"
        finish_reached=1
        exit 1
    fi
    finish_reached=1
    exit "$status"
}

input_missing() {
    echo "FAIL: cannot run: input missing: $1" >&2
    finish "cannot run: input missing: $1"
}

record() {
    printf '%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$4" >> "$out/suites.tsv"
}

# run_suite <phase> <name> <compiler and arguments...>: builds <name> fresh,
# runs it, and records PASS only for a clean build and a zero exit.
run_suite() {
    phase=$1
    name=$2
    shift 2
    bin=$out/bin/$name
    rm -f "$bin"
    printf '%s\n' "$@" > "$out/logs/$name.argv"
    set +e
    "$@" -o "$bin" > "$out/logs/$name.build.log" 2>&1
    status=$?
    set -e
    if [ "$status" -ne 0 ] || [ ! -x "$bin" ]; then
        cat "$out/logs/$name.build.log" >&2
        echo "FAIL $name: build exit $status" >&2
        record "$phase" "$name" FAIL "build exit $status"
        return 0
    fi
    # The files this compile read, headers included (-MM: the tree's and the
    # inputs', not the system's), for the sources digest. A separate pass, so
    # the compile line above stays as it is.
    set +e
    "$@" -MM -Wno-unused-command-line-argument > "$out/logs/$name.deps" 2> "$out/logs/$name.deps.log"
    status=$?
    set -e
    if [ "$status" -ne 0 ]; then
        cat "$out/logs/$name.deps.log" >&2
        echo "FAIL $name: dependency list exit $status" >&2
        record "$phase" "$name" FAIL "dependency list exit $status"
        return 0
    fi
    set +e
    "$bin" > "$out/logs/$name.run.log" 2>&1
    status=$?
    set -e
    cat "$out/logs/$name.run.log"
    if [ "$status" -ne 0 ]; then
        echo "FAIL $name: exit $status" >&2
        record "$phase" "$name" FAIL "exit $status"
    else
        record "$phase" "$name" PASS ""
    fi
}

# run_check <name> <command...>: a kernel-safety check, judged by its exit.
run_check() {
    name=$1
    shift
    set +e
    "$@" > "$out/logs/$name.log" 2>&1
    status=$?
    set -e
    cat "$out/logs/$name.log"
    if [ "$status" -ne 0 ]; then
        echo "FAIL $name: exit $status" >&2
        record safety "$name" FAIL "exit $status"
    else
        record safety "$name" PASS ""
    fi
}

# result.json says "incomplete" until finish() replaces it, so a run that dies
# part way never leaves a pass behind.
printf '{"result": "incomplete", "started": "%s"}\n' "$started" > "$out/result.json"

# Every tool by absolute path, python3 first (the verdict needs it), recorded
# with its version.
abs_tool() { # what path
    case $2 in /*) ;; *) input_missing "$1 must be an absolute path, not $2" ;; esac
    [ -x "$2" ] || input_missing "$1 at $2"
}
abs_tool "python3 (the safety checks and the verdict, --python)" "$python_arg"
python_bin=$python_arg
abs_tool "the plain compiler (--cc)" "$cc_arg"
cc_bin=$cc_arg
clang_bin=$(command -v clang) || input_missing "clang on $GATE_PATH (the $EXPECTED_SANITIZE ASan/UBSan runs)"
abs_tool clang "$clang_bin"
toolchain="cc: $("$cc_bin" --version 2>&1 | head -1) | clang: $("$clang_bin" --version 2>&1 | head -1) | python3: $("$python_bin" --version 2>&1 | head -1)"
echo "toolchain: $toolchain"
[ "$toolchain" = "$BASELINE_TOOLCHAIN" ] ||
    echo "NOTE: the toolchain differs from the baselines' ($BASELINE_TOOLCHAIN); result.json says so"

[ -d "$root/core" ] && [ -d "$root/tests" ] ||
    input_missing "the tree $tree has no drivers/AppleAgxWddm/core and tests"
tree=$(CDPATH= cd -- "$tree" && pwd)
root=$tree/drivers/AppleAgxWddm

compiler=$cc_bin

export GIT_NO_LAZY_FETCH=1 GIT_TERMINAL_PROMPT=0
# The legacy J414s backing-pool parity suite's one input, read only when
# --m1n1-git asks for the suite: the m1n1 ABI header from the named commit
# only, into this run's own folder. Nothing else in this run reads m1n1.
if [ "$legacy_parity" = 1 ]; then
    [ -n "$m1n1_git" ] || input_missing "--m1n1-git names no repository"
    [ -d "$m1n1_git" ] || input_missing "the m1n1 repository $m1n1_git (--m1n1-git) is not a directory"
    m1n1_git=$(CDPATH= cd -- "$m1n1_git" && pwd)
    git -C "$m1n1_git" cat-file -e "$M1N1_ABI_COMMIT^{commit}" 2>/dev/null ||
        input_missing "m1n1 commit $M1N1_ABI_COMMIT is not in the local repository $m1n1_git"
    git -C "$m1n1_git" cat-file -e "$M1N1_ABI_COMMIT:$M1N1_ABI_PATH" 2>/dev/null ||
        input_missing "$M1N1_ABI_PATH is not at m1n1 $M1N1_ABI_COMMIT in $m1n1_git"
    mkdir -p "$out/inputs/m1n1/src"
    hdr=$out/inputs/m1n1/$M1N1_ABI_PATH
    git -C "$m1n1_git" show "$M1N1_ABI_COMMIT:$M1N1_ABI_PATH" > "$hdr"
    hdr_blob=$(git -C "$m1n1_git" rev-parse "$M1N1_ABI_COMMIT:$M1N1_ABI_PATH")
    [ "$(git hash-object "$hdr")" = "$hdr_blob" ] ||
        input_missing "$hdr does not hash to blob $hdr_blob"
    # No other copy may be able to stand in for it, and the parity suite must
    # resolve exactly this one.
    shadow=$(find "$root" -name gpu_backing_pool_abi.h) # an assignment: a failing find stops the run
    if [ -n "$shadow" ]; then
        echo "FAIL: input substituted: the tree carries its own gpu_backing_pool_abi.h" >&2
        finish "input substituted: the tree carries its own gpu_backing_pool_abi.h"
    fi
    deps=$("$compiler" -std=c11 -I "$root/core" -I "$out/inputs/m1n1/src" -M \
        "$root/tests/AgxwBackingPoolParityTests.c" 2>&1) || deps=
    case $deps in
    *"$hdr"*) ;;
    *)
        echo "FAIL: input substituted: the legacy J414s backing-pool parity suite does not include $hdr" >&2
        finish "input substituted: the legacy J414s backing-pool parity suite does not include $hdr"
        ;;
    esac
    echo "input (legacy J414s backing-pool parity): $M1N1_ABI_PATH from m1n1 $M1N1_ABI_COMMIT (blob $hdr_blob) -> $hdr"
else
    not_run=$LEGACY_PARITY_NOT_RUN
fi

build_and_run() {
    name=$1
    shift
    run_suite plain "$name" "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -I "$root/core" "$@"
}

sanitize_and_run() {
    name=$1
    shift
    run_suite asan-ubsan "$name-sanitize" "$clang_bin" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer "$@"
}

build_and_run agxw-contract \
    "$root/core/agxw_contract.c" \
    "$root/tests/AgxwContractTests.c"

build_and_run agxw-backing-pool \
    "$root/core/agxw_backing_pool.c" \
    "$root/tests/AgxwBackingPoolTests.c"

# Legacy J414s backing-pool parity, only with --m1n1-git: the driver's AGBP v1
# layout against the J414s m1n1 fork's header, read above from the named
# commit, not whatever branch an m1n1 checkout happens to be on. Without it,
# the one "not run" line, and the verdict counts the other suites.
if [ "$legacy_parity" = 1 ]; then
    build_and_run legacy-j414s-backing-pool-parity \
        -I "$out/inputs/m1n1/src" \
        "$root/tests/AgxwBackingPoolParityTests.c"
else
    echo "$not_run"
fi

# The WDDM GET_PARAMS/GET_TIME implementation deliberately reuses the exact
# AppleAgxGpu portable producers. Build their J414s values in this driver's
# gate too, so integration cannot silently fall back to a zero-cluster record.
build_and_run agxw-properties \
    -I "$root/../AppleAgxGpu/cores/kmd-uapi-core" \
    -I "$root/../AppleAgxGpu/cores/agx-time-core" \
    -I "$root/../AppleAgxGpu/src/portable" \
    "$root/../AppleAgxGpu/cores/agx-time-core/agx_time.c" \
    "$root/../AppleAgxGpu/src/portable/agxkmd_t6020_params.c" \
    "$root/tests/AgxwPropertiesTests.c"

# The WDDM calibration DDI must correlate the exact nanosecond command-time
# domain used by AGX with a bracketing CPU QPC sample.  Keep the arithmetic and
# all fail-closed boundaries portable and exhaustively host-tested.
build_and_run agxw-clock \
    -I "$root/../AppleAgxGpu/cores/agx-time-core" \
    "$root/core/agxw_clock.c" \
    "$root/../AppleAgxGpu/cores/agx-time-core/agx_time.c" \
    "$root/tests/AgxwClockTests.c"

# The CRTC_VSYNC one-shot schedule: the callback's decision and the overlap of
# an older callback with a newer swap-completion re-phase, in both orders.
build_and_run agxw-vsync-schedule \
    "$root/tests/AgxwVsyncScheduleTests.c"

build_and_run agxw-history \
    "$root/core/agxw_history.c" \
    "$root/tests/AgxwHistoryTests.c"

# Page-table translation. -I into AppleAgxGpu's UAT core on purpose: this layer
# translates for that core rather than reimplementing it, and building against
# the real header is what proves the seam.
build_and_run agxw-paging \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_paging.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwPagingTests.c"

build_and_run agxw-dma-copy \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_dma_copy.c" \
    "$root/core/agxw_profile.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwDmaCopyTests.c"

build_and_run agxw-cdd-copy \
    -pthread \
    "$root/core/agxw_cdd_copy.c" \
    "$root/tests/AgxwCddCopyTests.c"

build_and_run agxw-render \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_render.c" \
    "$root/tests/AgxwRenderTests.c"

build_and_run agxw-memory \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_memory.c" \
    "$root/tests/AgxwMemoryTests.c"

build_and_run agxw-direct-binding \
    "$root/core/agxw_direct_binding.c" \
    "$root/tests/AgxwDirectBindingTests.c"

build_and_run agxw-submit-resolution \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_submit_resolution.c" \
    "$root/tests/AgxwSubmitResolutionTests.c"

build_and_run agxw-bo-backing \
    -I "$root/../AppleAgxGpu/cores/agx-bo-backing-core" \
    "$root/../AppleAgxGpu/cores/agx-bo-backing-core/agx_bo_backing.c" \
    "$root/../AppleAgxGpu/cores/agx-bo-backing-core/test_agx_bo_backing.c"

# TDR recovery is the exact Asahi fw_status halt/resume state machine. Keep its
# exhaustive ordered-write and bounded-poll gate in the unified KMD suite even
# though the WDK adapter itself is strict-cross-built below.
build_and_run agxw-recovery \
    -I "$root/../AppleAgxGpu/cores/agx-recovery-core" \
    "$root/../AppleAgxGpu/cores/agx-recovery-core/agx_recovery.c" \
    "$root/../AppleAgxGpu/cores/agx-recovery-core/test_agx_recovery.c"

build_and_run agxw-resources \
    -I "$root/../AppleAgxGpu/cores/agx-resource-core" \
    -I "$root/../AppleDisplay" \
    "$root/core/agxw_resources.c" \
    "$root/../AppleAgxGpu/cores/agx-resource-core/agx_resource.c" \
    "$root/../AppleDisplay/AppleDisplayDcpResourceCore.c" \
    "$root/tests/AgxwResourcesTests.c"

build_and_run agxw-j813-resources \
    -I "$root/../AppleDisplay" \
    -I "$root/../AppleDart" \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_unified_resources.c" \
    "$root/../AppleDisplay/AppleDisplayDirectCore.c" \
    "$root/../AppleDart/AppleDartCore.c" \
    "$root/../AppleDart/AppleDartT8110HandoffMmioCore.c" \
    "$root/tests/AgxwUnifiedResourcesTests.c"

build_and_run agxw-hardware \
    "$root/core/agxw_hardware.c" \
    "$root/tests/AgxwHardwareTests.c"

build_and_run agxw-lifecycle \
    "$root/core/agxw_lifecycle.c" \
    "$root/tests/AgxwLifecycleTests.c"

build_and_run agxw-firmware \
    "$root/core/agxw_firmware.c" \
    "$root/tests/AgxwFirmwareTests.c"

build_and_run agxw-context0 \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_context0.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwContext0Tests.c"

build_and_run agxw-kernel-uat \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_kernel_uat.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwKernelUatTests.c"

build_and_run agxw-kernel-policy \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    -I "$root/../AppleAgxGpu/cores/agx-initdata-core" \
    -I "$root/../AppleAgxGpu/cores/agx-hwdata-iomap-core" \
    -I "$root/../AppleAgxGpu/cores/agx-rtkit-transport-core" \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_kernel_policy.c" \
    "$root/tests/AgxwKernelPolicyTests.c"

# agxw_profile.c calls agxw_submit_private_validate_layout (agxw_contract.c)
# since df52231, so the VM suite links the contract as the context suite does.
build_and_run agxw-vm \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_vm.c" \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_profile.c" \
    "$root/tests/AgxwVmTests.c"

# Context identity owns a real retain on agxw_vm and delegates persistent
# queue materialization to the same proven ledger used by AppleAgxGpu.
build_and_run agxw-context \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_vm.c" \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_profile.c" \
    "$root/core/agxw_context.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
    "$root/tests/AgxwContextTests.c"

build_and_run agxw-queue \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_queue.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_heap.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_heap_set.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue_backing.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_buffer_backing.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
    "$root/tests/AgxwQueueTests.c"

build_and_run agxw-submit \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_submit.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submit_plan.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_ring.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
    "$root/tests/AgxwSubmitTests.c"

# WDDM may remove an index-zero cross-pipe barrier only after exact paired
# Event-stamp, queue-record, slot-generation and scheduler-terminal proof.
# This suite also materializes preserved/elided plans and pins ring order.
build_and_run agxw-g13-command \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
    "$root/tests/AgxwG13CommandTests.c"

build_and_run agxw-barrier-elision \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_barrier_elision.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_owner.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
    "$root/tests/AgxwBarrierElisionTests.c"

# The WDDM-only fragment-attachment A/B is implemented at the shared
# materializer seam. Exercise both the normal serializer and the opt-in
# suppression mode against one parsed attachment-bearing render plan.
build_and_run agxw-attachment-suppression \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submit_plan.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/test_agx_submission_materialize.c"

build_and_run agxw-completion \
    -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
    "$root/core/agxw_completion.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_owner.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_drain.c" \
    "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_completion.c" \
    "$root/tests/AgxwCompletionTests.c"

build_and_run agxw-uat-backend \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_uat_backend.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwUatBackendTests.c"

build_and_run agxw-scanout \
    "$root/core/agxw_scanout.c" \
    "$root/tests/AgxwScanoutTests.c"

build_and_run agxw-startmode \
    "$root/core/agxw_startmode.c" \
    "$root/tests/AgxwStartModeTests.c"

build_and_run agxw-tdr-policy \
    "$root/core/agxw_tdr_policy.c" \
    "$root/tests/AgxwTdrPolicyTests.c"

build_and_run agxw-g17-pipeline \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    -I "$root/../AppleAgxGpu/cores/kmd-uapi-core" \
    "$root/core/agxw_agx3_job.c" \
    "$root/core/agxw_g15_job.c" \
    "$root/core/agxw_g15_boot.c" \
    "$root/core/agxw_g16x_job.c" \
    "$root/core/agxw_g16x_boot.c" \
    "$root/core/agxw_g18_job.c" \
    "$root/core/agxw_g18_boot.c" \
    "$root/core/agxw_g18_uma.c" \
    "$root/core/agxw_g18_render.c" \
    "$root/core/agxw_g18_compute.c" \
    "$root/core/agxw_g14_v27_2_job.c" \
    "$root/core/agxw_g14_v27_2_boot.c" \
    "$root/core/agxw_agx3_bundle.c" \
    "$root/core/agxw_agx3_sksm.c" \
    "$root/core/agxw_agx3_render.c" \
    "$root/core/agxw_agx3_translate.c" \
    "$root/core/agxw_agx3_compute.c" \
    "$root/core/agxw_kernel_uat.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwG16JobStubs.c" \
    "$root/tests/AgxwAgx3PipelineTests.c"

# J715 (G16G): the job backend end to end with the agx16 core (g16/ is written for /W3, so this
# suite leaves out -Wconversion; everything else as strict as the rest).
run_suite plain agxw-g16-job "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Werror \
    -I "$root/core" -I "$root/g16" \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    -I "$root/../AppleAgxGpu/cores/kmd-uapi-core" \
    -I "$root/../AppleAgxGpu/cores/agx-time-core" \
    "$root/tests/AgxwG16JobTests.c" \
    "$root/core/agxw_agx3_job.c" \
    "$root/core/agxw_g16_job.c" \
    "$root/core/agxw_g15_job.c" \
    "$root/core/agxw_g15_boot.c" \
    "$root/core/agxw_g16x_job.c" \
    "$root/core/agxw_g16x_boot.c" \
    "$root/core/agxw_g18_job.c" \
    "$root/core/agxw_g18_boot.c" \
    "$root/core/agxw_g18_uma.c" \
    "$root/core/agxw_g18_render.c" \
    "$root/core/agxw_g18_compute.c" \
    "$root/core/agxw_g14_v27_2_job.c" \
    "$root/core/agxw_g14_v27_2_boot.c" \
    "$root/core/agxw_g16_boot.c" \
    "$root/core/agxw_agx3_boot.c" \
    "$root/core/agxw_agx3_bundle.c" \
    "$root/core/agxw_agx3_sksm.c" \
    "$root/core/agxw_agx3_render.c" \
    "$root/core/agxw_agx3_translate.c" \
    "$root/core/agxw_agx3_compute.c" \
    "$root/core/agxw_agx3_refusal.c" \
    "$root/core/agxw_kernel_uat.c" \
    "$root/core/agxw_profile.c" \
    "$root/core/agxw_contract.c" \
    "$root/core/agxw_agx3_graph.c" \
    "$root/core/agxw_clock.c" \
    "$root/../AppleAgxGpu/cores/agx-time-core/agx_time.c" \
    "$root/core/agxw_agx3_params.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/g16/agx16_session.c" \
    "$root/g16/agx16_initdata.c" \
    "$root/g16/agx16_render.c" \
    "$root/g16/agx16_graph_compute.c" \
    "$root/g16/agx16_rtkit.c"

build_and_run agxw-agx3-boot-regionc \
    -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
    "$root/core/agxw_agx3_boot.c" \
    "$root/core/agxw_agx3_graph.c" \
    "$root/core/agxw_g15_boot.c" \
    "$root/core/agxw_g16_boot.c" \
    "$root/core/agxw_g16x_boot.c" \
    "$root/core/agxw_g18_boot.c" \
    "$root/core/agxw_g14_v27_2_boot.c" \
    "$root/core/agxw_kernel_uat.c" \
    "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
    "$root/tests/AgxwAgx3BootRegionCTests.c"

# Kernel-API safety gate. Self-tests first: a guard nobody has seen fail is not
# a guard. Then scans our own sources for the legacy pool family, plain
# MmMapIoSpace (which maps EXECUTABLE on ARM64), and MmMapIoSpaceEx without
# PAGE_READWRITE|PAGE_NOCACHE.
run_check kernel-safety-selftest "$python_bin" -I -B "$root/tests/check-kernel-safety.py" --selftest
run_check kernel-safety "$python_bin" -I -B "$root/tests/check-kernel-safety.py"

# UBSan reports and carries on by default, so a report would leave a zero exit
# and a PASS row; halt_on_error makes it the non-zero exit the verdict reads.
# Set outright, not appended: an inherited abort_on_error=0:exitcode=0 turns an
# ASan or UBSan report into exit 0 whatever comes after it. Inherited values
# are ignored and recorded in result.json (sanitizer_env).
UBSAN_OPTIONS=halt_on_error=1
export UBSAN_OPTIONS
unset ASAN_OPTIONS LSAN_OPTIONS

if command -v clang >/dev/null 2>&1; then
    sanitize_and_run agxw-contract \
        -I "$root/core" \
        "$root/core/agxw_contract.c" \
        "$root/tests/AgxwContractTests.c"

    sanitize_and_run agxw-backing-pool \
        -I "$root/core" \
        "$root/core/agxw_backing_pool.c" \
        "$root/tests/AgxwBackingPoolTests.c"

    sanitize_and_run agxw-properties \
        -I "$root/../AppleAgxGpu/cores/kmd-uapi-core" \
        -I "$root/../AppleAgxGpu/cores/agx-time-core" \
        -I "$root/../AppleAgxGpu/src/portable" \
        "$root/../AppleAgxGpu/cores/agx-time-core/agx_time.c" \
        "$root/../AppleAgxGpu/src/portable/agxkmd_t6020_params.c" \
        "$root/tests/AgxwPropertiesTests.c"

    sanitize_and_run agxw-clock \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-time-core" \
        "$root/core/agxw_clock.c" \
        "$root/../AppleAgxGpu/cores/agx-time-core/agx_time.c" \
        "$root/tests/AgxwClockTests.c"

    sanitize_and_run agxw-vsync-schedule \
        -I "$root/core" \
        "$root/tests/AgxwVsyncScheduleTests.c"

    sanitize_and_run agxw-history \
        -I "$root/core" \
        "$root/core/agxw_history.c" \
        "$root/tests/AgxwHistoryTests.c"

    sanitize_and_run agxw-paging \
        -I "$root/core" -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_paging.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwPagingTests.c"

    sanitize_and_run agxw-dma-copy \
        -I "$root/core" -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_dma_copy.c" \
        "$root/core/agxw_profile.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwDmaCopyTests.c"

    sanitize_and_run agxw-cdd-copy \
        -pthread \
        -I "$root/core" \
        "$root/core/agxw_cdd_copy.c" \
        "$root/tests/AgxwCddCopyTests.c"

    sanitize_and_run agxw-render \
        -I "$root/core" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_render.c" \
        "$root/tests/AgxwRenderTests.c"

    sanitize_and_run agxw-memory \
        -I "$root/core" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_memory.c" \
        "$root/tests/AgxwMemoryTests.c"

    sanitize_and_run agxw-direct-binding \
        -I "$root/core" \
        "$root/core/agxw_direct_binding.c" \
        "$root/tests/AgxwDirectBindingTests.c"

    sanitize_and_run agxw-submit-resolution \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_submit_resolution.c" \
        "$root/tests/AgxwSubmitResolutionTests.c"

    sanitize_and_run agxw-bo-backing \
        -I "$root/../AppleAgxGpu/cores/agx-bo-backing-core" \
        "$root/../AppleAgxGpu/cores/agx-bo-backing-core/agx_bo_backing.c" \
        "$root/../AppleAgxGpu/cores/agx-bo-backing-core/test_agx_bo_backing.c"

    sanitize_and_run agxw-resources \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-resource-core" \
        -I "$root/../AppleDisplay" \
        "$root/core/agxw_resources.c" \
        "$root/../AppleAgxGpu/cores/agx-resource-core/agx_resource.c" \
        "$root/../AppleDisplay/AppleDisplayDcpResourceCore.c" \
        "$root/tests/AgxwResourcesTests.c"

    sanitize_and_run agxw-j813-resources \
        -I "$root/core" \
        -I "$root/../AppleDisplay" \
        -I "$root/../AppleDart" \
        -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_unified_resources.c" \
        "$root/../AppleDisplay/AppleDisplayDirectCore.c" \
        "$root/../AppleDart/AppleDartCore.c" \
        "$root/../AppleDart/AppleDartT8110HandoffMmioCore.c" \
        "$root/tests/AgxwUnifiedResourcesTests.c"

    sanitize_and_run agxw-hardware \
        -I "$root/core" \
        "$root/core/agxw_hardware.c" \
        "$root/tests/AgxwHardwareTests.c"

    sanitize_and_run agxw-lifecycle \
        -I "$root/core" \
        "$root/core/agxw_lifecycle.c" \
        "$root/tests/AgxwLifecycleTests.c"

    sanitize_and_run agxw-firmware \
        -I "$root/core" \
        "$root/core/agxw_firmware.c" \
        "$root/tests/AgxwFirmwareTests.c"

    sanitize_and_run agxw-context0 \
        -I "$root/core" -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_context0.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwContext0Tests.c"

    sanitize_and_run agxw-kernel-uat \
        -I "$root/core" -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_kernel_uat.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwKernelUatTests.c"

    sanitize_and_run agxw-kernel-policy \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        -I "$root/../AppleAgxGpu/cores/agx-initdata-core" \
        -I "$root/../AppleAgxGpu/cores/agx-hwdata-iomap-core" \
        -I "$root/../AppleAgxGpu/cores/agx-rtkit-transport-core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_kernel_policy.c" \
        "$root/tests/AgxwKernelPolicyTests.c"

    sanitize_and_run agxw-vm \
        -I "$root/core" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_vm.c" \
        -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_profile.c" \
        "$root/tests/AgxwVmTests.c"

    sanitize_and_run agxw-context \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_vm.c" \
        -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_profile.c" \
        "$root/core/agxw_context.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
        "$root/tests/AgxwContextTests.c"

    sanitize_and_run agxw-queue \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_queue.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_heap.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_heap_set.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue_backing.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_buffer_backing.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
        "$root/tests/AgxwQueueTests.c"

    sanitize_and_run agxw-submit \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_submit.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submit_plan.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_ring.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
        "$root/tests/AgxwSubmitTests.c"

    sanitize_and_run agxw-g13-command \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
        "$root/tests/AgxwG13CommandTests.c"

    sanitize_and_run agxw-barrier-elision \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_barrier_elision.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_owner.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
        "$root/tests/AgxwBarrierElisionTests.c"

    sanitize_and_run agxw-attachment-suppression \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submit_plan.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/test_agx_submission_materialize.c"

    sanitize_and_run agxw-completion \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-cmdstream-core" \
        "$root/core/agxw_completion.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_owner.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_drain.c" \
        "$root/../AppleAgxGpu/cores/agx-cmdstream-core/agx_event_completion.c" \
        "$root/tests/AgxwCompletionTests.c"

    sanitize_and_run agxw-uat-backend \
        -I "$root/core" -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_uat_backend.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwUatBackendTests.c"

    sanitize_and_run agxw-scanout \
        -I "$root/core" \
        "$root/core/agxw_scanout.c" "$root/tests/AgxwScanoutTests.c"

    sanitize_and_run agxw-startmode \
        -I "$root/core" \
        "$root/core/agxw_startmode.c" "$root/tests/AgxwStartModeTests.c"

    sanitize_and_run agxw-tdr-policy \
        -I "$root/core" \
        "$root/core/agxw_tdr_policy.c" \
        "$root/tests/AgxwTdrPolicyTests.c"

    sanitize_and_run agxw-g17-pipeline \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        -I "$root/../AppleAgxGpu/cores/kmd-uapi-core" \
        "$root/core/agxw_agx3_job.c" \
        "$root/core/agxw_g15_job.c" \
        "$root/core/agxw_g15_boot.c" \
        "$root/core/agxw_g16x_job.c" \
        "$root/core/agxw_g16x_boot.c" \
        "$root/core/agxw_g18_job.c" \
        "$root/core/agxw_g18_boot.c" \
        "$root/core/agxw_g18_uma.c" \
        "$root/core/agxw_g18_render.c" \
        "$root/core/agxw_g18_compute.c" \
        "$root/core/agxw_g14_v27_2_job.c" \
        "$root/core/agxw_g14_v27_2_boot.c" \
        "$root/core/agxw_agx3_bundle.c" \
        "$root/core/agxw_agx3_sksm.c" \
        "$root/core/agxw_agx3_render.c" \
        "$root/core/agxw_agx3_translate.c" \
        "$root/core/agxw_agx3_compute.c" \
        "$root/core/agxw_kernel_uat.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwG16JobStubs.c" \
        "$root/tests/AgxwAgx3PipelineTests.c"

    run_suite asan-ubsan agxw-g16-job-sanitize "$clang_bin" -std=c11 -Wall -Wextra -Wpedantic -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$root/core" -I "$root/g16" \
        -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        -I "$root/../AppleAgxGpu/cores/kmd-uapi-core" \
        -I "$root/../AppleAgxGpu/cores/agx-time-core" \
        "$root/tests/AgxwG16JobTests.c" \
        "$root/core/agxw_agx3_job.c" \
        "$root/core/agxw_g16_job.c" \
        "$root/core/agxw_g15_job.c" \
        "$root/core/agxw_g15_boot.c" \
        "$root/core/agxw_g16x_job.c" \
        "$root/core/agxw_g16x_boot.c" \
        "$root/core/agxw_g18_job.c" \
        "$root/core/agxw_g18_boot.c" \
        "$root/core/agxw_g18_uma.c" \
        "$root/core/agxw_g18_render.c" \
        "$root/core/agxw_g18_compute.c" \
        "$root/core/agxw_g14_v27_2_job.c" \
        "$root/core/agxw_g14_v27_2_boot.c" \
        "$root/core/agxw_g16_boot.c" \
        "$root/core/agxw_agx3_boot.c" \
        "$root/core/agxw_agx3_bundle.c" \
        "$root/core/agxw_agx3_sksm.c" \
        "$root/core/agxw_agx3_render.c" \
        "$root/core/agxw_agx3_translate.c" \
        "$root/core/agxw_agx3_compute.c" \
        "$root/core/agxw_agx3_refusal.c" \
        "$root/core/agxw_kernel_uat.c" \
        "$root/core/agxw_profile.c" \
        "$root/core/agxw_contract.c" \
        "$root/core/agxw_agx3_graph.c" \
        "$root/core/agxw_clock.c" \
        "$root/../AppleAgxGpu/cores/agx-time-core/agx_time.c" \
        "$root/core/agxw_agx3_params.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/g16/agx16_session.c" \
        "$root/g16/agx16_initdata.c" \
        "$root/g16/agx16_render.c" \
        "$root/g16/agx16_graph_compute.c" \
        "$root/g16/agx16_rtkit.c"

    sanitize_and_run agxw-agx3-boot-regionc \
        -I "$root/core" \
        -I "$root/../AppleAgxGpu/cores/agx-uat-core" \
        "$root/core/agxw_agx3_boot.c" \
        "$root/core/agxw_agx3_graph.c" \
        "$root/core/agxw_g15_boot.c" \
        "$root/core/agxw_g16_boot.c" \
        "$root/core/agxw_g16x_boot.c" \
        "$root/core/agxw_g18_boot.c" \
        "$root/core/agxw_g14_v27_2_boot.c" \
        "$root/core/agxw_kernel_uat.c" \
        "$root/../AppleAgxGpu/cores/agx-uat-core/agx_uat.c" \
        "$root/tests/AgxwAgx3BootRegionCTests.c"
else
    echo "FAIL: clang is not on PATH; the $EXPECTED_SANITIZE ASan/UBSan runs cannot run" >&2
fi

finish ""
