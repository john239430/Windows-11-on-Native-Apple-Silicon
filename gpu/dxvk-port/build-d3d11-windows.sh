#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Cross-build DXVK's d3d11.dll + dxgi.dll for Windows-on-ARM64.
#
# Modeled directly on gpu/dxvk-port/build-dxgi-windows.sh (same pin, same
# clean-archive reconstruction, same PE/export/import audit) but builds the
# *pair* required for app-local D3D11: DXVK's d3d11.dll queries DXVK-private
# interfaces (IDXGIVkInteropFactory / IDXGIVkMonitorInfo, src/dxgi/dxgi_interfaces.h)
# on the DXGI objects it receives, so it must be deployed next to DXVK's own
# dxgi.dll, never Microsoft's.
set -euo pipefail

port=${0:A:h}
project_dir=${port:h:h}
dxvk_source=${DXVK_SOURCE:?set DXVK_SOURCE}
dxvk_pin=1a5919b7edd111887648d1e8bf0c32733e2e00d3
toolchains=${TOOLCHAINS:?set TOOLCHAINS}
build_root=${BUILD_ROOT:-$project_dir/build}
target=${1:-arm64}
# Which deployment shape.  These are NOT interchangeable, and the difference
# is the module names:
#
#   applocal (DEFAULT)  stock DXVK, zero patches -> d3d11.dll + dxgi.dll.
#                       The colliding names ARE the mechanism: Windows finds
#                       the DLL next to the executable before System32's.
#
#   umd                 patched -> dxvk_d3d11.dll + dxvk_dxgi.dll, with d3d11
#                       bound to DXVK's own DXGI.  For anything loaded INSIDE
#                       a D3D process, where "d3d11.dll" already resolves to
#                       the runtime and using that name recurses forever.
variant=${2:-${DXVK_VARIANT:-applocal}}

case $target in
    arm64)
        triple=aarch64-w64-mingw32
        cross_file=$port/cross-aarch64-windows.txt
        pe_machine=ARM64
        ;;
    x64)
        triple=x86_64-w64-mingw32
        cross_file=$port/cross-x86_64-windows.txt
        pe_machine=AMD64
        ;;
    *)
        print -u2 "usage: $0 [arm64|x64] [applocal|umd]"
        exit 2
        ;;
esac

case $variant in
    applocal)
        out_component=dxvk-d3d11-windows
        dll_prefix=
        ;;
    umd)
        out_component=dxvk-d3d11-umd-windows
        dll_prefix=dxvk_
        ;;
    *)
        print -u2 "usage: $0 [arm64|x64] [applocal|umd]"
        exit 2
        ;;
esac

meson=$toolchains/mesa-venv/bin/meson
ninja=${NINJA:-/opt/homebrew/bin/ninja}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
objdump=${LLVM_OBJDUMP:-/opt/homebrew/opt/llvm/bin/llvm-objdump}
strip=${LLVM_STRIP:-$toolchains/llvm-mingw/bin/llvm-strip}
for required in "$meson" "$ninja" "$readobj" "$objdump" "$strip"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

actual_pin=$(git -C "$dxvk_source" rev-parse HEAD)
[[ $actual_pin == $dxvk_pin ]] || {
    print -u2 "DXVK source is $actual_pin; required pin is $dxvk_pin"
    exit 2
}
submodule_status=$(git -C "$dxvk_source" submodule status --recursive)
if print -r -- "$submodule_status" | rg -q '^[+-U]'; then
    print -u2 "DXVK has an uninitialized or incorrectly pinned submodule"
    exit 2
fi

mkdir -p "$build_root"
scratch_owned=0
if [[ -n ${DXVK_SCRATCH:-} ]]; then
    scratch=$DXVK_SCRATCH
else
    scratch=$(mktemp -d "$build_root/dxvk-d3d11.XXXXXX")
    scratch_owned=1
fi
cleanup() {
    if [[ ${KEEP_SCRATCH:-0} == 1 || $scratch_owned != 1 ]]; then
        print -u2 "preserving DXVK scratch tree: $scratch"
        return
    fi
    case $scratch in
        "$build_root"/dxvk-d3d11.*) rm -rf -- "$scratch" ;;
        *) print -u2 "refusing to remove unexpected scratch path: $scratch" ;;
    esac
}
trap cleanup EXIT INT TERM

provenance_args=(--source "$dxvk_source" --toolchains "$toolchains" \
    --cross "$cross_file" --script "${0:A}" --scratch "$scratch" \
    --variant "$variant" --arch "$target" --tool "meson=$meson" \
    --tool "ninja=$ninja" --tool "readobj=$readobj" --tool "objdump=$objdump" \
    --tool "strip=$strip")
python3 "$port/build-provenance.py" prepare "$provenance_args[@]"

# Always materialize the exact archive and patches into a fresh scratch tree.
# Reusing meson.build/build.ninja cannot establish which inputs made the DLLs.
{
    git -C "$dxvk_source" archive "$dxvk_pin" | tar -xf - -C "$scratch"
    while read -r submodule_pin submodule_path description; do
        submodule_pin=${submodule_pin#[-+U]}
        [[ $(git -C "$dxvk_source/$submodule_path" rev-parse HEAD) == $submodule_pin ]] || {
            print -u2 "submodule checkout does not match pin: $submodule_path"
            exit 2
        }
        mkdir -p "$scratch/$submodule_path"
        git -C "$dxvk_source/$submodule_path" archive "$submodule_pin" |
            tar -xf - -C "$scratch/$submodule_path"
    done < <(print -r -- "$submodule_status")

    # Archive scratch may live inside Aurora's worktree. Give git apply an
    # actual root here so it cannot silently filter every hunk as outside the
    # current subdirectory of an enclosing repository.
    git -C "$scratch" init --quiet
    [[ $(git -C "$scratch" rev-parse --show-toplevel) == ${scratch:A} ]] || {
        print -u2 "DXVK scratch is not its own Git root"
        exit 2
    }
    patch_list=()
    if [[ $variant == umd && -d $port/patches ]]; then
        patch_list=($port/patches/*.patch(N))
    fi
    for p in "$patch_list[@]"; do
        print "applying ${p:t}"
        # Patch files are kept whitespace-clean even where the pinned upstream
        # source has whitespace-only context lines. Ignore context whitespace,
        # but still require every non-whitespace token and hunk location to
        # match the exact pinned DXVK tree.
        git -C "$scratch" apply --ignore-whitespace --verbose "$p" || {
            print -u2 "failed to apply ${p:t}"
            exit 2
        }
        git -C "$scratch" apply --reverse --check --ignore-whitespace "$p" || {
            print -u2 "postimage verification failed for ${p:t}"
            exit 2
        }
        print "verified applied postimage ${p:t}"
    done
}

resolved_cross_file=$scratch/cross-$target.txt
export PATH=$toolchains/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:$PATH
export SOURCE_DATE_EPOCH=$(git -C "$dxvk_source" show -s --format=%ct "$dxvk_pin")
build_dir=$scratch/build-win-$target
# --buildtype=release -Db_ndebug=true are NOT optional.  Meson's defaults are
# buildtype=debug / optimization=0 / b_ndebug=false, and DXVK is the D3D11
# implementation DWM itself runs on: an assert there abort()s the compositor.
# Measured 2026-08-18 -- dwm.exe faulting every ~5s in ucrtbase.dll with
# exception 0xc0000409 (fast-fail/abort) at a FIXED offset, 85 distinct pids
# through the ICD in one session.  Each death leaks its GPU allocations (the
# AGBP carveout is not a WDDM segment, so VidMm cannot reclaim them), which is
# what drives the pool to high_water=65531 and 764 D3DERR_OUTOFVIDEOMEMORY.
# The honeykrisp ICD already carried this fix (build-windows.sh -Db_ndebug);
# DXVK never did, so it shipped unoptimized with asserts live.
# --wrap-mode=nodownload: builds never fetch; dependencies come from $TOOLCHAINS.
"$meson" setup "$build_dir" "$scratch" --cross-file="$resolved_cross_file" \
    --wrap-mode=nodownload --buildtype=release -Db_ndebug=true \
    -Denable_d3d8=false -Denable_d3d9=false
"$ninja" -C "$build_dir" "src/dxgi/${dll_prefix}dxgi.dll" "src/d3d11/${dll_prefix}d3d11.dll"

out=$build_root/$out_component/$target
mkdir -p "$out/bin" "$out/symbols"
for name in dxgi d3d11; do
    dll=$build_dir/src/$name/$dll_prefix$name.dll
    [[ -f $dll ]] || { print -u2 "missing DXVK artifact: $dll"; exit 3; }
    cp "$dll" "$out/symbols/$dll_prefix$name.unstripped.dll"
    cp "$dll" "$out/bin/$dll_prefix$name.dll"
    "$strip" "$out/bin/$dll_prefix$name.dll"
done

check_machine_and_exports() {
    local dll=$1; shift
    local headers=$($readobj --file-headers --coff-exports "$dll")
    [[ $headers == *"IMAGE_FILE_MACHINE_$pe_machine"* ]] || {
        print -u2 "${dll:t} has the wrong PE machine"
        exit 3
    }
    local symbol
    for symbol in "$@"; do
        print -r -- "$headers" | rg -Fq "Name: $symbol" || {
            print -u2 "${dll:t} is missing export $symbol"
            exit 3
        }
    done
}

check_machine_and_exports "$out/bin/${dll_prefix}dxgi.dll" \
    CreateDXGIFactory CreateDXGIFactory1 CreateDXGIFactory2 \
    DXGIDeclareAdapterRemovalSupport DXGIGetDebugInterface1
check_machine_and_exports "$out/bin/${dll_prefix}d3d11.dll" \
    D3D11CreateDevice D3D11CreateDeviceAndSwapChain \
    D3D11CoreCreateDevice D3D11On12CreateDevice
if [[ $variant == umd ]]; then
    check_machine_and_exports "$out/bin/${dll_prefix}dxgi.dll" \
        AuroraCreateDXGIFactoryForDeviceV1
    check_machine_and_exports "$out/bin/${dll_prefix}d3d11.dll" \
        AuroraD3D11CreateDeviceV1
fi

for dll in "$out/bin/${dll_prefix}dxgi.dll" "$out/bin/${dll_prefix}d3d11.dll"; do
    imports=$($objdump -p "$dll")
    if print -r -- "$imports" | rg -qi \
        'DLL Name: (libwinpthread|libgcc|libstdc\+\+)'; then
        print -u2 "${dll:t} has a non-system MinGW runtime dependency"
        exit 3
    fi
    print -r -- "-- ${dll:t} imports --"
    print -r -- "$imports" | sed -n 's/^[[:space:]]*DLL Name: //p' | sort -u > "$out/${dll:t:r}-imports.txt"
    cat "$out/${dll:t:r}-imports.txt"
done

# The whole point of the umd variant is that these DLLs cannot be confused
# with the runtime, so assert it on the produced binaries rather than trusting
# the patch to have worked.  A rename that leaves the .def LIBRARY directive
# alone still emits an import table naming DXGI.DLL, which is the exact bug
# this variant exists to remove.
if [[ $variant == umd ]]; then
    d3d11_imports=$($objdump -p "$out/bin/dxvk_d3d11.dll" |
        sed -n 's/^[[:space:]]*DLL Name: //p')
    if print -r -- "$d3d11_imports" | grep -Fxiq 'dxgi.dll'; then
        print -u2 "dxvk_d3d11.dll still imports the SYSTEM dxgi.dll:"
        print -u2 -- "$d3d11_imports"
        exit 3
    fi
    if ! print -r -- "$d3d11_imports" | grep -Fxiq 'dxvk_dxgi.dll'; then
        print -u2 "dxvk_d3d11.dll does not import dxvk_dxgi.dll:"
        print -u2 -- "$d3d11_imports"
        exit 3
    fi
    for forbidden in "$out/bin/d3d11.dll" "$out/bin/dxgi.dll"; do
        [[ -e $forbidden ]] && {
            print -u2 "umd variant emitted a runtime-colliding name: $forbidden"
            exit 3
        }
    done
else
    # And the app-local variant must keep the colliding names, because that is
    # how app-local resolution selects it at all.
    for required in "$out/bin/d3d11.dll" "$out/bin/dxgi.dll"; do
        [[ -f $required ]] || {
            print -u2 "app-local variant is missing $required"
            exit 3
        }
    done
fi

{
    print "DXVK commit: $dxvk_pin"
    print -r -- "DXVK version: $(rg -o "version : '[^']+'" "$scratch/meson.build" | head -1)"
    print "Architecture: $target ($triple)"
    if [[ $variant == umd && -d $port/patches ]] && [[ -n $(print -l $port/patches/*.patch(N)) ]]; then
        print "Patches:"
        for p in $port/patches/*.patch(N); do print "  ${p:t}"; done
    else
        print "Patches: none"
    fi
    print "Variant: $variant"
    if [[ $variant == umd ]]; then
        print "Build target: UMD-safe D3D11 (dxvk_d3d11.dll + dxvk_dxgi.dll, DXVK-internal DXGI)"
    else
        print "Build target: app-local D3D11 runtime replacement (d3d11.dll + dxgi.dll)"
    fi
    print "Meson options: -Denable_d3d8=false -Denable_d3d9=false"
    print
    print "Submodules:"
    print -r -- "$submodule_status"
} > "$out/BUILD-MANIFEST.txt"
python3 "$port/build-provenance.py" finalize "$provenance_args[@]" --output "$out"
(cd "$out" && shasum -a 256 bin/*.dll symbols/*.dll BUILD-RECEIPT.json \
    BUILD-MANIFEST.txt > SHA256SUMS.txt)

print "DXVK D3D11 Windows $target package built at $out"
cat "$out/SHA256SUMS.txt"
