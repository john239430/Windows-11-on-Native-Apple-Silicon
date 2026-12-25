#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Cross-build the Aurora D3D11 user-mode display driver for Windows on ARM64
# from macOS.
#
# Toolchain choice: llvm-mingw, matching every other *user-mode* Windows
# artifact in this project (Honeykrisp ICD, DXVK, vkd3d-proton).  The kernel
# drivers use clang-cl/aarch64-pc-windows-msvc instead, but a UMD is an
# ordinary user-mode DLL and llvm-mingw gives it the same CRT and the same
# proven cross-file shape as gpu/dxvk-port and gpu/vkd3d-port.
#
# MEASURED 2026-08-05: llvm-mingw 20260616 (clang 22.1.8) compiles
# d3d10umddi.h with D3D11DDI_MINOR_HEADER_VERSION 3 against the pinned WDK
# 26100.6584 + SDK 26100.6584 headers, once those headers are staged onto the
# include path.  mingw-w64 does NOT ship any of d3d10umddi.h, d3dkmthk.h,
# d3dkmdt.h, d3dukmdt.h, d3dkmddi.h, dxgiddi.h or dxmini.h, so the staging step
# below is mandatory and is not an optimisation.
#
# Mesa's src/gallium/targets/d3d10umd/README.md documents the same header list
# for the same SDK/DDK version (10.0.26100.0) -- this staging is the upstream
# recipe, not an Aurora invention.
#
# Two SDK headers are deliberately NOT staged even though d3d10umddi.h pulls
# them in: winapifamily.h and d3d9types.h.  mingw ships its own, and shadowing
# them breaks windows.h (the SDK's winapifamily.h includes winpackagefamily.h,
# which mingw does not have).

set -euo pipefail

port=${0:A:h}
project_dir=${port:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:-${ASI_ASAHI_WORKSPACE:-$HOME/Developer/Asahi/windows-on-apple-silicon}}
build_root=${BUILD_ROOT:-$project_dir/build}
toolchains=${TOOLCHAINS:-$HOME/Toolchains}
gpu_diag=${AGX_GPU_DIAG:-0}

case $gpu_diag in
    0|1|2) ;;
    *) print -u2 "AGX_GPU_DIAG must be 0, 1, or 2"; exit 2 ;;
esac

wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0

triple=aarch64-w64-mingw32
cc=${CC:-$toolchains/llvm-mingw/bin/$triple-clang}
strip=${LLVM_STRIP:-$toolchains/llvm-mingw/bin/llvm-strip}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
nm=${LLVM_NM:-/opt/homebrew/opt/llvm/bin/llvm-nm}

out=$build_root/aurora-umd
gen=$port/ddi/aurora_devicefuncs_gen.inc

for required in "$cc" "$strip" "$readobj" "$nm" \
    "$wdk_include/um/d3d10umddi.h" \
    "$sdk_include/shared/d3dkmthk.h" \
    "$sdk_include/um/dxgiddi.h"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

# ---------------------------------------------------------------------------
# 1. The generated device-function table must match the pinned header exactly.
#    Checked before compiling so a WDK bump is a clear error here rather than a
#    confusing type error 150 lines into a generated file.
# ---------------------------------------------------------------------------
python3 "$port/tools/gen-devicefuncs.py" \
    --header "$wdk_include/um/d3d10umddi.h" \
    --output "$gen" --check || {
        print -u2 "aurora_devicefuncs_gen.inc is stale for WDK 26100.6584"
        print -u2 "regenerate: umd/tools/gen-devicefuncs.py --header \\"
        print -u2 "    $wdk_include/um/d3d10umddi.h --output $gen"
        exit 3
    }

# ---------------------------------------------------------------------------
# 2. Stage the DDI headers mingw does not ship.
# ---------------------------------------------------------------------------
rm -rf -- "$out"
mkdir -p "$out/winddk" "$out/obj"

for header in d3d10umddi.h d3dumddi.h \
    d3d10TokenizedProgramFormat.hpp \
    d3d11TokenizedProgramFormat.hpp \
    d3d12TokenizedProgramFormat.hpp; do
    cp "$wdk_include/um/$header" "$out/winddk/"
done
cp "$wdk_include/shared/d3dkmddi.h" "$out/winddk/"
for header in d3dkmthk.h d3dkmdt.h d3dukmdt.h; do
    cp "$sdk_include/shared/$header" "$out/winddk/"
done
for header in dxgiddi.h dxmini.h; do
    cp "$sdk_include/um/$header" "$out/winddk/"
done

# d3d10umddi.h's 201 namespace-scope initialized `const` objects have
# internal linkage in C++ but external linkage in C.  Triton is C, so every
# translation unit would otherwise define all 201 symbols and lld refuses the
# link.  Transform only the staged copy to the C spelling of the header's
# intended linkage; the tool pins the exact count so a WDK change fails loud.
python3 "$port/tools/staticize-wdk-c-constants.py" \
    "$out/winddk/d3d10umddi.h"

# ---------------------------------------------------------------------------
# 3. Compile.
# ---------------------------------------------------------------------------
cflags=(
    "-ffile-prefix-map=$project_dir=."
    -std=c11
    -O2
    -fno-strict-aliasing
    -Wall -Wextra -Werror
    # The WDK headers are MSVC-oriented; these diagnostics fire on the headers
    # themselves, not on Aurora code, and cannot be fixed here.  Mesa's
    # src/gallium/frontends/d3d10umd/meson.build:5-7 suppresses the same
    # -Wunknown-pragmas for the same reason.
    -Wno-unknown-pragmas
    -Wno-ignored-attributes
    -Wno-microsoft-enum-forward-reference
    # NOTE: WIN32_LEAN_AND_MEAN must NOT be defined.  MEASURED: with it, 20
    # `unknown type name 'NTSTATUS'` errors come out of d3dkmddi.h:1297 and
    # onwards, because mingw only reaches its NTSTATUS typedef through the
    # full windows.h chain.  Mesa papers over this in
    # include/winddk/winddk_compat.h:150-151 with `#define NTSTATUS LONG`;
    # pulling in the real declaration is preferable to redefining an OS type.
    -D_WIN32_WINNT=0x0A00
    -DNTDDI_VERSION=0x0A000010
    -DAGX_GPU_DIAG=$gpu_diag
    -I"$out/winddk"
    -I"$port/core"
    -I"$port/ddi"
)

sources=(
    "$port/core/aurora_umd_ddi.c"
    "$port/core/aurora_umd_format.c"
    "$port/core/aurora_umd_objsize.c"
    "$port/ddi/aurora_trap.c"
    "$port/ddi/aurora_adapter.c"
    "$port/ddi/aurora_device.c"
    "$port/ddi/aurora_devicefuncs.c"
    "$port/ddi/aurora_dxgi.c"
)

objects=()
for source in "$sources[@]"; do
    object=$out/obj/${source:t:r}.o
    "$cc" "$cflags[@]" -c "$source" -o "$object"
    objects+=("$object")
done

# The .def file is the export contract; --kill-at keeps the ARM64 names
# undecorated, matching what d3d11.dll resolves by GetProcAddress.
"$cc" -shared -o "$out/AuroraD3D11.dll" "$objects[@]" \
    "$port/ddi/AuroraD3D11.def" \
    -Wl,--kill-at \
    -lkernel32

cp "$out/AuroraD3D11.dll" "$out/AuroraD3D11.unstripped.dll"
"$strip" --strip-all "$out/AuroraD3D11.dll"

# ---------------------------------------------------------------------------
# 3b. The Milestone 0 harness (umd/probe).  Built alongside the driver because
#     it is the only thing that can currently exercise it, and because it must
#     be compiled against the same pinned DDI headers to agree on the ABI.
#     Stage A imports kernel32 only, so it runs in the WinPE ARM64 image this
#     project already boots in QEMU; Stage B resolves d3d11.dll lazily and
#     SKIPs where the D3D runtime is absent.
# ---------------------------------------------------------------------------
"$cc" "$cflags[@]" -c "$port/probe/aurora_ddiprobe.c" \
    -o "$out/obj/aurora_ddiprobe.o"
"$cc" -o "$out/aurora-ddiprobe.exe" "$out/obj/aurora_ddiprobe.o" \
    "$out/obj/aurora_umd_ddi.o" -lkernel32
cp "$out/aurora-ddiprobe.exe" "$out/aurora-ddiprobe.unstripped.exe"
"$strip" --strip-all "$out/aurora-ddiprobe.exe"

# The KIF-probe harness (umd/probe/aurora_kifprobe.c): creates one D3D11
# device so the file-gated KIF probe in the Triton UMD (compat/tritonKif.c)
# can run in EARLY mode inside a disposable process instead of DWM.
# d3d11.dll is resolved at runtime, so this too imports only kernel32.
"$cc" "$cflags[@]" -c "$port/probe/aurora_kifprobe.c" \
    -o "$out/obj/aurora_kifprobe.o"
"$cc" -o "$out/aurora-kifprobe.exe" "$out/obj/aurora_kifprobe.o" -lkernel32
cp "$out/aurora-kifprobe.exe" "$out/aurora-kifprobe.unstripped.exe"
"$strip" --strip-all "$out/aurora-kifprobe.exe"

# The AllocateCb-pair probe creates one recognizable, non-presentable D3D11
# texture. Triton replaces only that CreateResource with the opt-in donor /
# adopter callback transaction; the EXE performs no rendering or presentation.
# d3d11.dll remains a lazy runtime dependency, keeping the harness tiny and
# making its import surface independently auditable.
"$cc" "$cflags[@]" -c "$port/probe/aurora_allocpair_probe.c" \
    -o "$out/obj/aurora_allocpair_probe.o"
"$cc" -o "$out/aurora-allocpair-probe.exe" \
    "$out/obj/aurora_allocpair_probe.o" -lkernel32
cp "$out/aurora-allocpair-probe.exe" \
    "$out/aurora-allocpair-probe.unstripped.exe"
"$strip" --strip-all "$out/aurora-allocpair-probe.exe"

# ---------------------------------------------------------------------------
# 3c. The KMT-diagnostic UMD variant (umd/probe/aurora_kmt_diag.c) -- the same
#     driver objects plus 37 logging D3DKMT* stubs, for the Stage B SOFTWARE
#     path in the WinPE VM.  A probe asset, never packaged: the shipping DLL's
#     export surface stays exactly OpenAdapter10/OpenAdapter10_2 and is audited
#     below, while this variant exists to record which D3DKMT entry points the
#     runtime resolves from a software driver's module.
# ---------------------------------------------------------------------------
"$cc" "$cflags[@]" -c "$port/probe/aurora_kmt_diag.c" \
    -o "$out/obj/aurora_kmt_diag.o"
# The adapter/device TUs are recompiled with the trace hook live, so the diag
# DLL records which DDI entry points the runtime actually reaches.  Every
# other object is byte-identical with the shipping DLL's.
diag_objects=()
for source in "$sources[@]"; do
    case ${source:t} in
    aurora_adapter.c|aurora_device.c|aurora_trap.c|aurora_devicefuncs.c)
        object=$out/obj/${source:t:r}_diag.o
        "$cc" "$cflags[@]" -DAURORA_UMD_DIAG -c "$source" -o "$object"
        ;;
    *)
        object=$out/obj/${source:t:r}.o
        ;;
    esac
    diag_objects+=("$object")
done
"$cc" -shared -o "$out/AuroraD3D11_diag.dll" "$diag_objects[@]" \
    "$out/obj/aurora_kmt_diag.o" \
    "$port/ddi/AuroraD3D11.def" \
    -Wl,--kill-at \
    -lkernel32

# ---------------------------------------------------------------------------
# 3d. Link the vendored Triton D3D11 DDI bridge against Aurora's resource,
#     DXGI, present and renamed-DXVK factory seams.  This is a separate output
#     from the original skeleton so their two OpenAdapter implementations can
#     never be selected accidentally by link order.
#
#     The resource seam has no fake storage: ordinary resources are real DXVK
#     ID3D11 resources (Honeykrisp allocates them through D3DKMT), while
#     shared/open/present resources fail closed until OPAQUE_WIN32_KMT can make
#     the runtime allocation and Vulkan image the same object.
# ---------------------------------------------------------------------------
triton_sources=(
    "$project_dir/drivers/AppleAgxWddm/core/agxw_contract.c"
    "$port/compat/tritonDDI.c"
    "$port/vendor/triton/tritonVideo.c"
    "$port/vendor/triton/tritonState.c"
    "$port/vendor/triton/tritonView.c"
    "$port/compat/tritonQuery.c"
    "$port/vendor/triton/tritonShader.c"
    "$port/vendor/triton/tritonDxbc.c"
    "$port/compat/tritonResource.c"
    "$port/compat/tritonDxgi.c"
    "$port/compat/tritonPresent.c"
    "$port/compat/tritonKif.c"
    "$port/compat/tritonBridge.c"
    "$port/compat/tritonDdiGuard.c"
    "$port/compat/tritonFirstDraw.c"
    "$port/compat/tritonFdGate.c"
    "$port/compat/aurora_d3d11_factory.c"
    "$port/compat/npt_log.c"
)
triton_cflags=(
    "$cflags[@]"
    -Wno-unused-parameter
    -Wno-missing-field-initializers
    -I"$port/compat"
    -I"$port/vendor/triton"
    -I"$project_dir/drivers/AppleAgxWddm/core"
)
triton_objects=()
for source in "$triton_sources[@]"; do
    object=$out/obj/triton_${source:t:r}.o
    "$cc" "$triton_cflags[@]" -c "$source" -o "$object"
    triton_objects+=("$object")
done
"$cc" -shared -o "$out/AuroraD3D11Triton.dll" "$triton_objects[@]" \
    "$port/compat/AuroraD3D11Triton.def" \
    -Wl,--kill-at \
    -ldxguid -luuid -lgdi32 -ladvapi32 -lkernel32
cp "$out/AuroraD3D11Triton.dll" "$out/AuroraD3D11Triton.unstripped.dll"
"$strip" --strip-all "$out/AuroraD3D11Triton.dll"

# Windows' hybrid-discrete selection path must not load the full D3D UMD just
# to decide which GPU a process should use.  Build the separate allocation-free
# dList DLL required by WDDM 2.9+; its public contract is exactly two callbacks.
"$cc" "$cflags[@]" -c "$port/dlist/aurora_dlist.c" \
    -o "$out/obj/aurora_dlist.o"
"$cc" -shared -o "$out/AuroraDList.dll" "$out/obj/aurora_dlist.o" \
    "$port/dlist/AuroraDList.def" \
    -Wl,--kill-at \
    -lkernel32
cp "$out/AuroraDList.dll" "$out/AuroraDList.unstripped.dll"
"$strip" --strip-all "$out/AuroraDList.dll"

# The factory loads this exact, already-audited pair from beside the UMD.
# Do not silently fall back to app-local d3d11.dll/dxgi.dll: those names
# recurse into the system runtime when loaded from a UMD.
dxvk_umd_dir=${AURORA_DXVK_UMD_DIR:-$build_root/dxvk-d3d11-umd-windows/arm64/bin}
dxvk_umd_manifest=${AURORA_DXVK_UMD_MANIFEST:-${dxvk_umd_dir:h}/BUILD-MANIFEST.txt}
[[ -f $dxvk_umd_manifest ]] || {
    print -u2 "missing renamed DXVK UMD manifest: $dxvk_umd_manifest"
    exit 3
}
grep -Fq '0004-windows-lost-wake-fallback.patch' "$dxvk_umd_manifest" || {
    print -u2 'renamed DXVK UMD backend lacks the Windows lost-wake fallback'
    exit 3
}
grep -Fq '0011-wait-for-d3d11-signal-submission.patch' "$dxvk_umd_manifest" || {
    print -u2 'renamed DXVK UMD backend lacks the D3D11 Signal submission gate'
    exit 3
}
grep -Fq '0017-umd-private-instance-completion.patch' "$dxvk_umd_manifest" || {
    print -u2 "DXVK backend lacks private per-device instance/completion ABI"
    exit 2
}
for backend in dxvk_d3d11.dll dxvk_dxgi.dll; do
    [[ -f $dxvk_umd_dir/$backend ]] || {
        print -u2 "missing renamed DXVK UMD backend: $dxvk_umd_dir/$backend"
        print -u2 "build it with: gpu/dxvk-port/build-d3d11-windows.sh arm64 umd"
        exit 3
    }
    cp "$dxvk_umd_dir/$backend" "$out/$backend"
done

# ---------------------------------------------------------------------------
# 4. Audit the produced PE.  A UMD that is the wrong architecture, or that is
#    missing an entry point, fails at LoadLibrary time inside every D3D
#    application on the machine -- so these are checked here, not on the guest.
# ---------------------------------------------------------------------------
headers=$("$readobj" --file-headers "$out/AuroraD3D11.dll")
[[ $headers == *"IMAGE_FILE_MACHINE_ARM64"* ]] || {
    print -u2 "AuroraD3D11.dll is not ARM64"
    exit 3
}
[[ $headers == *"IMAGE_FILE_DLL"* ]] || {
    print -u2 "AuroraD3D11.dll is not a DLL"
    exit 3
}

exports=$("$readobj" --coff-exports "$out/AuroraD3D11.dll")
for symbol in OpenAdapter10 OpenAdapter10_2; do
    print -r -- "$exports" | grep -q "Name: $symbol\$" || {
        print -u2 "AuroraD3D11.dll does not export $symbol"
        exit 3
    }
done
# The shipping DLL must NOT have grown the diagnostic KMT surface.
if print -r -- "$exports" | grep -q "Name: D3DKMT"; then
    print -u2 "AuroraD3D11.dll exports D3DKMT* symbols; the KMT diagnostic"
    print -u2 "surface belongs only in AuroraD3D11_diag.dll"
    exit 3
fi
diag_exports=$("$readobj" --coff-exports "$out/AuroraD3D11_diag.dll")
for symbol in OpenAdapter10_2 D3DKMTQueryAdapterInfo D3DKMTCreateDevice; do
    print -r -- "$diag_exports" | grep -q "Name: $symbol\$" || {
        print -u2 "AuroraD3D11_diag.dll does not export $symbol"
        exit 3
    }
done

triton_headers=$("$readobj" --file-headers "$out/AuroraD3D11Triton.dll")
[[ $triton_headers == *"IMAGE_FILE_MACHINE_ARM64"* &&
   $triton_headers == *"IMAGE_FILE_DLL"* ]] || {
    print -u2 "AuroraD3D11Triton.dll is not an ARM64 DLL"
    exit 3
}
triton_exports=$("$readobj" --coff-exports "$out/AuroraD3D11Triton.dll")
# The public surface is OpenAdapter10_2 plus the three Aurora GPU in-process
# bridge entry points (compat/aurora_gpu_bridge.h) Honeykrisp resolves by
# GetProcAddress.  Every name is asserted present and the total is pinned, so
# neither a missing bridge export nor an accidental new one passes silently.
triton_expected_exports=(
    OpenAdapter10_2
    AuroraGpuBridgeAcquireCurrentThread
    AuroraGpuBridgeAcquireSingleActive
    AuroraGpuBridgeCount
    AuroraGpuResourceBridgeAcquireCurrentThread
    AuroraGpuResourceBridgeCompleteCurrentThread
)
for symbol in "$triton_expected_exports[@]"; do
    print -r -- "$triton_exports" | grep -q "Name: $symbol\$" || {
        print -u2 "AuroraD3D11Triton.dll does not export $symbol"
        exit 3
    }
done
[[ $(print -r -- "$triton_exports" | grep -c '^[[:space:]]*Name:') \
   == ${#triton_expected_exports[@]} ]] || {
    print -u2 "AuroraD3D11Triton.dll grew an unexpected public export"
    print -u2 "expected exactly: $triton_expected_exports"
    print -r -- "$triton_exports" | grep '^[[:space:]]*Name:' >&2
    exit 3
}
triton_imports=$("$readobj" --coff-imports "$out/AuroraD3D11Triton.dll")
if print -r -- "$triton_imports" | grep -qiE \
    'Name: (d3d11|dxgi|d3d10)[.]dll$'; then
    print -u2 "Triton UMD statically imports a system D3D/DXGI runtime"
    exit 3
fi
triton_symbols=$("$nm" "$out/AuroraD3D11Triton.unstripped.dll")
for symbol in tritonCreateResource tritonInstallDXGIFuncs \
              npt_d3d11_create_device_internal; do
    print -r -- "$triton_symbols" | grep -q " $symbol\$" || {
        print -u2 "Triton UMD is missing implementation symbol $symbol"
        exit 3
    }
done
strings -a "$out/AuroraD3D11Triton.dll" | grep -q '^dxvk_d3d11[.]dll$' || {
    print -u2 "Triton UMD does not name the audited renamed backend"
    exit 3
}

dlist_headers=$("$readobj" --file-headers "$out/AuroraDList.dll")
[[ $dlist_headers == *"IMAGE_FILE_MACHINE_ARM64"* &&
   $dlist_headers == *"IMAGE_FILE_DLL"* ]] || {
    print -u2 "AuroraDList.dll is not an ARM64 DLL"
    exit 3
}
dlist_exports=$("$readobj" --coff-exports "$out/AuroraDList.dll")
for symbol in QueryDListForApplication1 QueryDListForApplication2; do
    print -r -- "$dlist_exports" | grep -q "Name: $symbol\$" || {
        print -u2 "AuroraDList.dll does not export $symbol"
        exit 3
    }
done
[[ $(print -r -- "$dlist_exports" | grep -c '^[[:space:]]*Name:') == 2 ]] || {
    print -u2 "AuroraDList.dll grew an unexpected public export"
    exit 3
}
dlist_size=$(wc -c < "$out/AuroraDList.dll" | tr -d '[:space:]')
[[ $dlist_size -le 204800 ]] || {
    print -u2 "AuroraDList.dll exceeds Microsoft's 200 KiB dList bound"
    exit 3
}

for backend in dxvk_d3d11.dll dxvk_dxgi.dll; do
    backend_headers=$("$readobj" --file-headers --coff-exports "$out/$backend")
    [[ $backend_headers == *"IMAGE_FILE_MACHINE_ARM64"* &&
       $backend_headers == *"IMAGE_FILE_DLL"* ]] || {
        print -u2 "$backend is not an ARM64 DLL"
        exit 3
    }
done
backend_d3d11=$("$readobj" --coff-exports --coff-imports "$out/dxvk_d3d11.dll")
print -r -- "$backend_d3d11" | grep -q 'Name: AuroraD3D11CreateDeviceV1$' || {
    print -u2 "DXVK backend lacks private creation/completion export V1"
    exit 3
}
print -r -- "$backend_d3d11" | grep -q 'Name: D3D11CreateDevice$' || {
    print -u2 "dxvk_d3d11.dll exports no D3D11CreateDevice"
    exit 3
}
print -r -- "$backend_d3d11" | grep -qi 'Name: DXVK_DXGI[.]DLL$' || {
    print -u2 "dxvk_d3d11.dll does not import its renamed DXGI"
    exit 3
}
if print -r -- "$backend_d3d11" | grep -qi 'Name: DXGI[.]DLL$'; then
    print -u2 "dxvk_d3d11.dll imports the system DXGI runtime"
    exit 3
fi
backend_dxgi=$("$readobj" --coff-exports "$out/dxvk_dxgi.dll")
print -r -- "$backend_dxgi" | grep -q 'Name: AuroraCreateDXGIFactoryForDeviceV1$' || {
    print -u2 "DXVK backend lacks private factory/completion export V1"
    exit 3
}
print -r -- "$backend_dxgi" | grep -q 'Name: CreateDXGIFactory1$' || {
    print -u2 "dxvk_dxgi.dll exports no CreateDXGIFactory1"
    exit 3
}

probe_headers=$("$readobj" --file-headers "$out/aurora-ddiprobe.exe")
[[ $probe_headers == *"IMAGE_FILE_MACHINE_ARM64"* ]] || {
    print -u2 "aurora-ddiprobe.exe is not ARM64"
    exit 3
}
# Stage A must stay runnable where there is no D3D runtime at all, so a static
# import of d3d11.dll or dxgi.dll is a bug, not a detail.
probe_imports=$("$readobj" --coff-imports "$out/aurora-ddiprobe.exe")
if print -r -- "$probe_imports" | grep -qiE "Name: (d3d11|dxgi|d3d10)"; then
    print -u2 "aurora-ddiprobe.exe statically imports the D3D runtime;"
    print -u2 "stage A must resolve it lazily so WinPE can run the probe"
    exit 3
fi

allocpair_headers=$("$readobj" --file-headers \
    "$out/aurora-allocpair-probe.exe")
[[ $allocpair_headers == *"IMAGE_FILE_MACHINE_ARM64"* ]] || {
    print -u2 "aurora-allocpair-probe.exe is not ARM64"
    exit 3
}
allocpair_imports=$("$readobj" --coff-imports \
    "$out/aurora-allocpair-probe.exe")
if print -r -- "$allocpair_imports" | grep -qiE \
    "Name: (d3d11|dxgi|d3d10)"; then
    print -u2 "aurora-allocpair-probe.exe statically imports the D3D runtime"
    exit 3
fi

(cd "$out" && shasum -a 256 AuroraD3D11.dll AuroraD3D11.unstripped.dll \
    AuroraD3D11_diag.dll \
    AuroraD3D11Triton.dll AuroraD3D11Triton.unstripped.dll \
    AuroraDList.dll AuroraDList.unstripped.dll \
    dxvk_d3d11.dll dxvk_dxgi.dll \
    aurora-ddiprobe.exe aurora-ddiprobe.unstripped.exe \
    aurora-allocpair-probe.exe \
    aurora-allocpair-probe.unstripped.exe > SHA256SUMS.txt)

# ---------------------------------------------------------------------------
# 5. Backend provenance -- a GATE, not a comment.
#
#    The manifest's Backend line is *emitted by the verifier*, which derives it
#    from the binary.  This script cannot state a backend; it can only ask, and
#    a mismatch fails the build.
#
#    This exists because a sibling build shipped a manifest reading "Gallium
#    asahi (AGX GPU through D3DKMT)" for a DLL that was softpipe: the target
#    linked only driver_swrast, so the asahi driver was never compiled and the
#    build still exited 0.  The defect was not the wrong string -- it was that
#    the claim and the artifact had independent sources of truth.  Here they do
#    not.
#
#    AURORA_UMD_BACKEND is what this build believes it produced.  It is `none`
#    while every render entry point is a trap; it becomes a real backend only
#    when one is actually linked, and the verifier is what decides whether that
#    is true.
# ---------------------------------------------------------------------------
backend=${AURORA_UMD_BACKEND:-none}
backend_line=$(python3 "$port/tools/verify-backend-provenance.py" \
    "$out/AuroraD3D11.dll" --claim "$backend" \
    --unstripped "$out/AuroraD3D11.unstripped.dll" \
    --emit-manifest-line 2>&1 >/dev/null) || {
        # Re-run for the diagnosis; `|| true` because set -e would otherwise
        # kill the shell here with the verifier's status before the
        # deliberate exit below.
        python3 "$port/tools/verify-backend-provenance.py" \
            "$out/AuroraD3D11.dll" --claim "$backend" \
            --unstripped "$out/AuroraD3D11.unstripped.dll" >&2 || true
        print -u2 "refusing to write a manifest that misdescribes the artifact"
        exit 3
    }

{
    print "Aurora D3D11 user-mode display driver"
    print "Architecture: ARM64 (aarch64-w64-mingw32)"
    print "WDK:          26100.6584 (Include/10.0.26100.0)"
    print "SDK:          26100.6584 (Include/10.0.26100.0)"
    print "DDI headers:  D3D10DDI_MINOR_HEADER_VERSION 2, D3D11DDI_MINOR_HEADER_VERSION 3"
    print -r -- "$backend_line"
    print "Proof level:  compiles, links, exports audited; NEVER loaded by a D3D runtime"
    print "Blocked on:   WDDM render miniport (see umd/README.md)"
} > "$out/BUILD-MANIFEST.txt"

{
    print "Aurora native D3D11 UMD backend bundle"
    print "Architecture: ARM64 (aarch64-w64-mingw32)"
    print "UMD:          AuroraD3D11Triton.dll (OpenAdapter10_2)"
    print "dList:        AuroraDList.dll (WDDM 2.9+ high-performance preference)"
    print "Bridge:       vendored Triton D3D11 DDI -> D3D11 API"
    print "Backend:      dxvk_d3d11.dll + dxvk_dxgi.dll (renamed UMD-safe pair)"
    print "Allocator:    DXVK -> Vulkan ICD; Honeykrisp Windows uses D3DKMT/dxgkrnl"
    print "GPU diagnostics: $gpu_diag"
    print "Proof level:  links; ARM64/export/import/symbol/backend pair audited"
    print "Present:      strict linear local alias + KMD write-completion ordering"
} > "$out/TRITON-BUILD-MANIFEST.txt"

print "Aurora UMD built at $out"
cat "$out/BUILD-MANIFEST.txt"
cat "$out/TRITON-BUILD-MANIFEST.txt"
