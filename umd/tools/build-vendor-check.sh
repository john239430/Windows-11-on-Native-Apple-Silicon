#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Compile the vendored Triton translation units against Aurora's seam and
# report the remaining link surface.
#
# This is the standing check behind vendor/triton/BUILD-STATUS.md.  It exists
# because the portability claim in umd/README.md §10.2 should be re-verified by
# building, not re-argued from #include lists -- and because a re-vendor from
# upstream must be able to fail loudly here rather than at integration time.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
umd=$(dirname "$here")
project=$(dirname "$umd")
staged=${AURORA_WINDDK_DIR:-$umd/../build/aurora-umd/winddk}
mingw=${TOOLCHAINS:-$project/toolchains}/llvm-mingw/bin/aarch64-w64-mingw32-clang
[ -x "$mingw" ] || mingw=$HOME/Toolchains/llvm-mingw/bin/aarch64-w64-mingw32-clang
cc=${AURORA_UMD_CC:-${CC:-$mingw}}
nm=${LLVM_NM:-/opt/homebrew/opt/llvm/bin/llvm-nm}
gpu_diag=${AGX_GPU_DIAG:-0}

case "$gpu_diag" in
    0|1|2) ;;
    *) echo "AGX_GPU_DIAG must be 0, 1, or 2" >&2; exit 2 ;;
esac

[ -d "$staged" ] || { echo "run umd/build-macos.sh first (need $staged)"; exit 2; }

out=$(mktemp -d "${TMPDIR:-/tmp}/aurora-vendor-check.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

fail=0
for f in tritonDDI tritonVideo tritonState tritonView tritonQuery tritonShader tritonDxbc; do
    src="$umd/vendor/triton/$f.c"
    # Compatibility wrappers include the pinned vendored units.
    if [ "$f" = tritonQuery ] || [ "$f" = tritonDDI ]; then src="$umd/compat/$f.c"; fi
    if "$cc" -std=c11 -D_WIN32_WINNT=0x0A00 -O2 -c "$src" -o "$out/$f.o" \
        -I"$staged" -I"$umd/compat" -I"$umd/vendor/triton" \
        -Wno-unknown-pragmas -DAGX_GPU_DIAG="$gpu_diag" \
        2>"$out/$f.err"; then
        printf '  %-16s compiles\n' "$f.c"
    else
        printf '  %-16s FAILED\n' "$f.c"
        sed 's/^/      /' "$out/$f.err" | head -5
        fail=1
    fi
done
[ "$fail" -eq 0 ] || { echo "vendored Triton does not compile against the seam"; exit 1; }

"$nm" --defined-only "$out"/*.o 2>/dev/null | awk 'NF==3{print $3}' | sort -u > "$out/def"
"$nm" --undefined-only "$out"/*.o 2>/dev/null | awk 'NF==2{print $2}' | sort -u > "$out/und"
n=$(comm -23 "$out/und" "$out/def" | grep -vcE '^(__|_?imp_)' || true)
echo "  remaining link surface: $n symbols (see vendor/triton/BUILD-STATUS.md)"

# Compile Aurora's replacements too and prove that every project-owned symbol
# is now closed.  The remaining names are ordinary CRT calls and COM IIDs
# supplied by kernel32/UCRT/dxguid at the final DLL link in build-macos.sh.
for source_path in \
    "$project/drivers/AppleAgxWddm/core/agxw_contract.c" \
    "$umd/compat/tritonResource.c" \
    "$umd/compat/tritonDxgi.c" \
    "$umd/compat/tritonPresent.c" \
    "$umd/compat/tritonBridge.c" \
    "$umd/compat/tritonDdiGuard.c" \
    "$umd/compat/tritonFirstDraw.c" \
    "$umd/compat/tritonFdGate.c" \
    "$umd/compat/tritonKif.c" \
    "$umd/compat/aurora_d3d11_factory.c" \
    "$umd/compat/npt_log.c"; do
    f=$(basename "$source_path" .c)
    "$cc" -std=c11 -D_WIN32_WINNT=0x0A00 -O2 -c "$source_path" -o "$out/compat_$f.o" \
        -I"$staged" -I"$umd/compat" -I"$umd/vendor/triton" \
        -I"$project/drivers/AppleAgxWddm/core" \
        -DAGX_GPU_DIAG="$gpu_diag" \
        -Wno-unknown-pragmas
done
# Allowlist note: the entries below are genuine EXTERNALS, not missing project
# code -- kernel32/CRT imports that only resolve when linked for Windows.
# Acquire/ReleaseSRWLock{Exclusive,Shared} come from the runtime-device
# bridge's provider registry (compat/tritonBridge.c) and scanout transaction;
# The first-draw diagnostics also use Windows TLS, stdio, and string routines.
# Object files leave those unresolved until the final PE link. Anything NOT on this list that
# shows up is real missing code.
"$nm" --defined-only "$out"/*.o 2>/dev/null | awk 'NF==3{print $3}' | sort -u > "$out/all-def"
"$nm" --undefined-only "$out"/*.o 2>/dev/null | awk 'NF==2{print $2}' | sort -u > "$out/all-und"
comm -23 "$out/all-und" "$out/all-def" | grep -vE \
    '^(D3DKMTShareObjects$|_assert$|_tls_index$|fflush$|fprintf$|setvbuf$|strncmp$|strstr$|strtoul$|wcscat$|wcschr$|wcscpy$|wcslen$|wcsrchr$|__|_?imp_|IID_ID3D11Device[123]$|IID_ID3D11DeviceContext[123]$|IID_ID3D11Texture2D$|memcpy$|memset$|strcat$|strcmp$|strlen$|strrchr$|vsnprintf$|snprintf$|_exit$|getenv$|signal$|AcquireSRWLockExclusive$|ReleaseSRWLockExclusive$|AcquireSRWLockShared$|ReleaseSRWLockShared$)' \
    > "$out/project-und" || true
if [ -s "$out/project-und" ]; then
    echo "Aurora Triton seam still has unresolved project symbols:" >&2
    sed 's/^/  /' "$out/project-und" >&2
    exit 1
fi
echo "  integrated Aurora seam: 0 unresolved project symbols"
echo "aurora-umd vendored-triton build check: OK"
