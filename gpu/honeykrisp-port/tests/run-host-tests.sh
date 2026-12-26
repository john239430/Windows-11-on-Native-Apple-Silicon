#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Behavioral host tests for the Honeykrisp Windows D3DKMT winsys.
#
# MESA_SOURCE is required because the tested sources are the applied Mesa
# worktree that will actually be built. Patch text is packaging input, not an
# executable interface, so this gate never reconstructs sources from patches
# or inspects implementation spelling.
#
# The native suites exercise the portable D3DKMT state machines and Aurora's
# exact scanout-stride policy, first normally and then under ASan/UBSan. The
# final gate compiles the same Mesa declarations alongside the real Windows SDK
# D3DKMT headers and checks their ABI with static assertions.

set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
port=$(dirname "$here")
project_dir=$(dirname "$(dirname "$port")")
wddm_core=${AGXW_CONTRACT_CORE:-$project_dir/drivers/AppleAgxWddm/core}
uat_core=$project_dir/drivers/AppleAgxGpu/cores/agx-uat-core

if [ -z "${MESA_SOURCE:-}" ]; then
    echo "MESA_SOURCE must name the applied Honeykrisp Mesa worktree" >&2
    exit 2
fi
if [ ! -d "$MESA_SOURCE" ]; then
    echo "MESA_SOURCE is not a directory: $MESA_SOURCE" >&2
    exit 2
fi
mesa_source=$(CDPATH= cd -- "$MESA_SOURCE" && pwd)
# unified-windows Mesa keeps the driver in src/aurora; older branches in
# src/asahi.
mesa_driver=src/asahi
if [ -d "$mesa_source/src/aurora/lib" ]; then
    mesa_driver=src/aurora
fi
lib_src=$mesa_source/$mesa_driver/lib
scanout_src=$mesa_source/$mesa_driver/vulkan

for source in \
    "$lib_src/agx_d3dkmt_core.c" \
    "$lib_src/agx_d3dkmt_core.h" \
    "$lib_src/agx_d3dkmt_core_tests.c" \
    "$lib_src/agx_d3dkmt.h" \
    "$lib_src/agx_d3dkmt_conformance.cpp" \
    "$wddm_core/agxw_contract.c" \
    "$wddm_core/agxw_contract.h"; do
    if [ ! -f "$source" ]; then
        echo "missing required host-test source: $source" >&2
        exit 2
    fi
done

# Aurora's scanout-stride policy (patch 0059) is a DXVK present feature. The
# J813 G17 branch defers it, so its test runs only where the header exists.
have_scanout=0
if [ -f "$scanout_src/hk_aurora_scanout.h" ]; then
    have_scanout=1
fi

mesa_revision=$(git -C "$mesa_source" rev-parse --short=12 HEAD 2>/dev/null || true)
if [ -n "$mesa_revision" ]; then
    echo "==> Mesa source: $mesa_source ($mesa_revision)"
else
    echo "==> Mesa source: $mesa_source"
fi

out=$(mktemp -d "${TMPDIR:-/tmp}/honeykrisp-d3dkmt-tests.XXXXXX")
cleanup() { rm -rf "$out"; }
trap cleanup EXIT HUP INT TERM

compiler=${CC:-cc}
sanitizer=${SANITIZER_CC:-clang}

build_and_run() {
    name=$1
    shift
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Werror -pthread \
        -I"$lib_src" -I"$wddm_core" "$@" -o "$out/$name"
    "$out/$name"
}

build_and_run_sanitized() {
    name=$1
    shift
    "$sanitizer" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -pthread -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I"$lib_src" -I"$wddm_core" "$@" -o "$out/$name-san"
    "$out/$name-san"
}

# Mesa's chip table for the J715 suite: agx_chip.c and the small probe beside
# the test, built with Mesa's warning level (its agx_chip.h and asahi_drm.h are
# not -Wpedantic clean) into $out/j715-<tag>-<unit>.o, and linked into the
# strictly built test.
j715_chip_objects() {
    tag=$1
    if [ "$tag" = san ]; then
        set -- "$sanitizer" -fsanitize=address,undefined -fno-omit-frame-pointer
    else
        set -- "$compiler"
    fi
    for unit in "$here/HkJ715ChipAdmission.c" "$lib_src/agx_chip.c"; do
        "$@" -std=c11 -Wall -Wextra -Werror -pthread \
            -I"$mesa_source/include" -I"$mesa_source/src" -I"$lib_src" \
            -I"$wddm_core" -I"$uat_core" -c "$unit" \
            -o "$out/j715-$tag-$(basename "$unit" .c).o" || return 1
    done
}

suites() {
    runner=$1

    "$runner" d3dkmt-core \
        "$lib_src/agx_d3dkmt_core.c" \
        "$wddm_core/agxw_contract.c" \
        "$lib_src/agx_d3dkmt_core_tests.c"
    # J813 GET_PARAMS bytes from the KMD's own builder, through the winsys
    # core: recognition, VM_CREATE reservations, a USC-window bind and a
    # submit naming a USC-window buffer. Needs a J813 Mesa (agx_m5_va.h).
    if [ -f "$lib_src/agx_m5_va.h" ] && [ -f "$wddm_core/agxw_agx3_params.c" ]; then
        "$runner" hk-j813-params \
            -I"$uat_core" \
            "$lib_src/agx_d3dkmt_core.c" \
            "$wddm_core/agxw_contract.c" \
            "$wddm_core/agxw_agx3_params.c" \
            "$wddm_core/agxw_profile.c" \
            "$here/HkJ813ParamsTests.c"
    else
        echo "==> SKIPPED: hk-j813-params (no J813 Mesa or KMD params builder)"
    fi
    # J715 (M4, profile 23) GET_PARAMS from the KMD's builder through the
    # unified-windows winsys core and Mesa's chip table: identity, admission,
    # the native-AGX3 VM plan around both J715 driver ranges, the context at
    # 2^40, binds and a v3 submit the profile validator admits. Needs a
    # src/aurora Mesa (agx3c_va.h) and a core with the J715 profile.
    if [ -f "$lib_src/agx3c_va.h" ] && [ -f "$lib_src/agx_chip.c" ] &&
       [ -f "$wddm_core/agxw_agx3_params.c" ] &&
       grep -q 'AGXW_PROFILE_J715' "$wddm_core/agxw_profile.h"; then
        j715_tag=plain
        if [ "$runner" = build_and_run_sanitized ]; then
            j715_tag=san
        fi
        j715_chip_objects "$j715_tag" || return 1
        "$runner" hk-j715-params \
            -I"$uat_core" -I"$here" \
            "$lib_src/agx_d3dkmt_core.c" \
            "$wddm_core/agxw_contract.c" \
            "$wddm_core/agxw_agx3_params.c" \
            "$wddm_core/agxw_profile.c" \
            "$here/HkJ715ParamsTests.c" \
            "$out/j715-$j715_tag-HkJ715ChipAdmission.o" \
            "$out/j715-$j715_tag-agx_chip.o"
    else
        echo "==> SKIPPED: hk-j715-params (no src/aurora Mesa or no J715 profile)"
    fi
    if [ "$have_scanout" = 1 ]; then
        "$runner" aurora-scanout-stride \
            -I"$scanout_src" \
            "$here/HkAuroraScanoutTests.c"
    else
        echo "==> SKIPPED: aurora-scanout-stride (no hk_aurora_scanout.h in this Mesa)"
    fi
}

echo "==> Native behavioral tests"
suites build_and_run

if command -v "$sanitizer" >/dev/null 2>&1; then
    echo "==> Native behavioral tests under ASan/UBSan"
    suites build_and_run_sanitized
else
    echo "==> SKIPPED: ASan/UBSan behavioral tests"
    echo "    sanitizer compiler not found: $sanitizer"
fi

# D3DKMT ABI conformance against the real Windows SDK headers. Copy only the
# D3D headers into an isolated include directory so the SDK's windows.h family
# cannot shadow llvm-mingw's platform headers.
toolchains=${TOOLCHAINS:-$HOME/toolchains}
sdk_default=$HOME/Developer/Asahi/windows-on-apple-silicon/build/deps/windows-sdk-cpp-26100.6584/package/c/Include/10.0.26100.0/shared
sdk=${WINDOWS_SDK_SHARED:-$sdk_default}

conformance_ran=0
for triple in aarch64-w64-mingw32 x86_64-w64-mingw32; do
    cxx=$toolchains/llvm-mingw/bin/$triple-clang++
    if [ ! -x "$cxx" ] || [ ! -f "$sdk/d3dkmthk.h" ]; then
        continue
    fi

    iso=$out/sdk-isolated-$triple
    mkdir -p "$iso"
    cp "$sdk/d3dkmthk.h" "$sdk/d3dkmdt.h" "$sdk/d3dukmdt.h" "$iso/"

    echo "==> D3DKMT ABI conformance ($triple)"
    "$cxx" -fsyntax-only -std=c++17 -w \
        -I"$iso" -I"$lib_src" -I"$wddm_core" \
        "$lib_src/agx_d3dkmt_conformance.cpp"
    conformance_ran=1
done

if [ "$conformance_ran" = 0 ]; then
    echo "==> SKIPPED: D3DKMT ABI conformance"
    echo "    needs llvm-mingw (TOOLCHAINS=$toolchains) and a Windows SDK"
    echo "    (WINDOWS_SDK_SHARED=$sdk)"
    echo "    The vendored D3DKMT layout in agx_d3dkmt.h is UNVERIFIED."
fi

echo "honeykrisp-d3dkmt behavioral host tests: OK"
