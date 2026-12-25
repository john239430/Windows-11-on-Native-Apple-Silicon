#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# usage: build-windows.sh [arm64|x64] [agxkmd|d3dkmt]
#
# Two winsys backends are buildable from this one tree, and which one you get
# is an explicit choice, never a side effect:
#
#   agxkmd (DEFAULT)  patches 0004-0013, 0015-0034, 0047-0049 and 0051-0054,
#                     0057.  The ICD opens the KMD's private
#                     \\.\AGXKMD ioctl node directly.  This is the
#                     configuration that has enumerated a physical device on
#                     J414s hardware ("Apple M2 Pro (G14S B1)", 2026-08-05),
#                     and it needs only AppleAgxGpu.sys started.
#
#   d3dkmt            patches 0004-0016 and 0017-0068 as selected below.  The ICD goes through dxgkrnl
#                     (D3DKMTEnumAdapters2 / CreateAllocation2 /
#                     SubmitCommand), so Vulkan and D3D would share one
#                     allocator, one GPU VA regime and one handle namespace.
#                     It REQUIRES a functioning AppleAgxWddm render miniport;
#                     as of today that miniport's StartDevice still returns
#                     STATUS_NOT_IMPLEMENTED, so this build enumerates zero
#                     physical devices on hardware.  It is built, audited and
#                     packaged so the miniport has something to be tested
#                     against the moment it starts -- not because it works.
#
# Patch 0014 makes D3DKMT the *default* runtime path inside the ICD
# (NTAGX_DEVICE_PATH becomes the opt-in for the legacy node), which is why it
# is a separate build rather than an always-applied patch: applying it
# unconditionally would turn today's working Vulkan into non-working Vulkan.
#
# Mesa source (MESA_SOURCE), one of:
#
#   - exactly the upstream pin below: the patch stack is applied to a scratch
#     copy (G13/G14 only);
#   - a D3DKMT Mesa branch containing the pin and agx_device_d3dkmt.c;
#   - a D3DKMT Mesa branch containing the J813 G17 base (mesa_j813_base,
#     the M5 Linux Mesa) and agx_device_d3dkmt.c, e.g. j813-g17-windows.
#     That base needs native tools built from the same branch:
#     $TOOLCHAINS/mesa-clc-native-j813/bin/{mesa_clc,vtn_bindgen2,asahi_clc}
#     (MESA_CLC_NATIVE overrides; the G14-era asahi_clc cannot precompile
#     libagx for G17) and a native glslangValidator for the BVH shaders
#     ($TOOLCHAINS/glslang-native/bin, or GLSLANG_VALIDATOR).
#
# Both branch forms build only the d3dkmt winsys with HONEYKRISP_RENDER_AB
# unset.
#
# Pinned generated set (OFF unless both variables are set; J813 base only):
#
#   HONEYKRISP_PINNED_GENERATED=<dir> HONEYKRISP_PINNED_GENERATED_SHA256=<hex>
#
# replaces mesa_clc, vtn_bindgen2 and asahi_clc with pinned-generated-replay.py
# through a Meson native file. None of the three tools runs; their outputs
# (libagx/libpoly SPIR-V, bindgen headers and sources, libagx_shaders.{c,h})
# are copied from <dir>/files after <dir>/SHA256SUMS is checked against <hex>
# and every copied file against SHA256SUMS, and each mesa_clc step only when
# every file its compile read (the pin's INPUTS: the .cl sources, the headers
# they include, the generated genxml headers) is byte-equal in this tree; a pin
# without INPUTS is refused. Any mismatch, or an output the pin
# does not list, fails the build. The set is meant to come from the Linux build
# of the same Mesa (see the pin's tools.txt), so the DLL carries the same
# precompiled shaders as the Linux driver. After the build, the script checks
# build.ninja and a no-op `ninja -n` of those outputs that only the replay
# produced them.
set -euo pipefail

port=${0:A:h}
project_dir=${port:h:h}
mesa_source=${MESA_SOURCE:?set MESA_SOURCE}
mesa_pin=47c7d2f27d3718c43a4c8acee63d6883ecb0fe01
mesa_j813_base=cd05d39fcacc8d93259e60b5bac3ec418a77aee3
toolchains=${TOOLCHAINS:?set TOOLCHAINS}
build_root=${BUILD_ROOT:-$project_dir/build}
target=${1:-arm64}
winsys=${2:-${HONEYKRISP_WINSYS:-agxkmd}}
render_ab=${HONEYKRISP_RENDER_AB:-current}

case $render_ab in
    current|legacy-core) ;;
    *)
        print -u2 "HONEYKRISP_RENDER_AB must be current or legacy-core"
        exit 2
        ;;
esac
[[ $winsys == d3dkmt || $render_ab == current ]] || {
    print -u2 "HONEYKRISP_RENDER_AB is supported only by the D3DKMT build"
    exit 2
}

case $target in
    arm64)
        triple=aarch64-w64-mingw32
        cross_file=$port/cross-aarch64-windows.txt
        spirv_prefix=$toolchains/spirv-tools-aarch64-windows
        dxheaders_prefix=$toolchains/directx-headers-aarch64-windows
        pe_machine=ARM64
        ;;
    x64)
        triple=x86_64-w64-mingw32
        cross_file=$port/cross-x86_64-windows.txt
        spirv_prefix=$toolchains/spirv-tools-x86_64-windows
        dxheaders_prefix=$toolchains/directx-headers-x86_64-windows
        pe_machine=AMD64
        ;;
    *)
        print -u2 "usage: $0 [arm64|x64] [agxkmd|d3dkmt]"
        exit 2
        ;;
esac

wddm_core=$project_dir/drivers/AppleAgxWddm/core
gpu_diag=${AGX_GPU_DIAG:-0}
case $gpu_diag in
    0|1|2) ;;
    *) print -u2 "AGX_GPU_DIAG must be 0, 1, or 2"; exit 2 ;;
esac
# Public Mesa's per-submit completion tracking (hk_cmd_pending) on Windows:
# Mesa's HK_WIN32_COMPLETION_TRACKING (src/asahi/vulkan/hk_cmd_pool.h), on
# by default (drivers/AppleAgxWddm/core/agxw_agreement.h section 5) so compute
# submit packing and the pack cache run out of the box; set 0 to disable.
completion_tracking=${HONEYKRISP_COMPLETION_TRACKING:-1}
case $completion_tracking in
    0|1) ;;
    *) print -u2 "HONEYKRISP_COMPLETION_TRACKING must be 0 or 1"; exit 2 ;;
esac
# Precomputed rather than substituted inline: `set -e` is active, and a failing
# command substitution inside an assignment aborts the script in zsh.
patch_0017=", 0017 through 0029"
case $winsys in
    agxkmd)
        out_component=honeykrisp-windows
        patch_summary="0004 through 0008, 0010 through 0013, 0015, 0016$patch_0017, 0030 through 0034, 0047 through 0049, 0051 through 0054, 0057"
        build_kind="Honeykrisp production ICD (private \\\\.\\AGXKMD ioctl node; no shim)"
        ;;
    d3dkmt)
        if [[ $render_ab == legacy-core ]]; then
            out_component=honeykrisp-d3dkmt-legacy-render-ab-windows
            patch_summary="0004 through 0008, 0010 through 0016$patch_0017, 0030 through 0046, 0050, 0053 through 0056, 0059 through 0081"
            build_kind="Honeykrisp D3DKMT ICD diagnostic legacy-render A/B (current transport and safety contracts; pre-0047 render semantics)"
        else
            out_component=honeykrisp-d3dkmt-windows
            patch_summary="0004 through 0008, 0010 through 0016$patch_0017, 0030 through 0090"
            build_kind="Honeykrisp D3DKMT ICD (dxgkrnl; REQUIRES a working AppleAgxWddm miniport)"
        fi
        [[ -f $wddm_core/agxw_contract.h && -f $wddm_core/agxw_contract.c ]] || {
            print -u2 "missing AppleAgxWddm contract core: $wddm_core"
            exit 2
        }
        ;;
    *)
        print -u2 "usage: $0 [arm64|x64] [agxkmd|d3dkmt]"
        exit 2
        ;;
esac

meson=$toolchains/mesa-venv/bin/meson
ninja=${NINJA:-/opt/homebrew/bin/ninja}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
objdump=${LLVM_OBJDUMP:-/opt/homebrew/opt/llvm/bin/llvm-objdump}
strip=${LLVM_STRIP:-$toolchains/llvm-mingw/bin/llvm-strip}
strings=${LLVM_STRINGS:-/usr/bin/strings}
winpthread=$toolchains/llvm-mingw/$triple/lib/libwinpthread.a
kmd=$project_dir/drivers/AppleAgxGpu

actual_pin=$(git -C "$mesa_source" rev-parse HEAD)
source_mode=patch-stack
mesa_base=$mesa_pin
mesa_base_name="upstream pin (G13/G14)"
if [[ $actual_pin != $mesa_pin ]]; then
    if [[ $winsys != d3dkmt || $render_ab != current ]] ||
       ! git -C "$mesa_source" ls-files --error-unmatch \
           src/asahi/lib/agx_device_d3dkmt.c >/dev/null 2>&1; then
        print -u2 "Mesa source is $actual_pin; required upstream pin is $mesa_pin or an Aurora D3DKMT branch based on it or on the J813 base $mesa_j813_base"
        exit 2
    fi
    if git -C "$mesa_source" merge-base --is-ancestor "$mesa_pin" HEAD 2>/dev/null; then
        mesa_base=$mesa_pin
    elif git -C "$mesa_source" merge-base --is-ancestor "$mesa_j813_base" HEAD 2>/dev/null ||
         [[ -f "$mesa_source/src/asahi/clc/meson.build" ]]; then
        mesa_base=$mesa_j813_base
        mesa_base_name="J813 G17 Linux Mesa"
    else
        print -u2 "Mesa source is $actual_pin; required upstream pin is $mesa_pin or an Aurora D3DKMT branch based on it or on the J813 base $mesa_j813_base"
        exit 2
    fi
    source_mode=mesa-branch
    branch_name=$(git -C "$mesa_source" branch --show-current)
    [[ -n $branch_name ]] || branch_name=detached
    dirty_suffix=
    [[ -z $(git -C "$mesa_source" status --short) ]] || dirty_suffix=" + working tree"
    patch_summary="Mesa branch $branch_name @ ${actual_pin[1,12]}$dirty_suffix"
fi

# Native generators. libagx is precompiled by asahi_clc for every chip the
# driver supports, so it must come from the same Mesa as the driver: the
# G14-era tools do not know G17.
pinned_generated=${HONEYKRISP_PINNED_GENERATED:-}
pinned_generated_sha256=${HONEYKRISP_PINNED_GENERATED_SHA256:-}
if [[ -n $pinned_generated || -n $pinned_generated_sha256 ]]; then
    [[ -n $pinned_generated && $pinned_generated_sha256 =~ '^[0-9a-f]{64}$' ]] || {
        print -u2 "HONEYKRISP_PINNED_GENERATED needs HONEYKRISP_PINNED_GENERATED_SHA256 (64 lowercase hex digits of its SHA256SUMS)"
        exit 2
    }
    [[ $mesa_base == $mesa_j813_base ]] || {
        print -u2 "HONEYKRISP_PINNED_GENERATED is supported only on the J813 base"
        exit 2
    }
    pinned_generated=${pinned_generated:A}
fi

if [[ $mesa_base == $mesa_j813_base && -n $pinned_generated ]]; then
    # The replay stands in for all three generators; nothing native from
    # mesa-clc-native-j813 is required or put on PATH.
    clc_native=
    glslang=${GLSLANG_VALIDATOR:-$toolchains/glslang-native/bin/glslangValidator}
    native_tools=("$port/pinned-generated-replay.py" "$glslang")
    python3 -I "$port/pinned-generated-replay.py" --verify \
        "$pinned_generated" "$pinned_generated_sha256" || exit 2
elif [[ $mesa_base == $mesa_j813_base ]]; then
    clc_native=${MESA_CLC_NATIVE:-$toolchains/mesa-clc-native-j813}
    glslang=${GLSLANG_VALIDATOR:-$toolchains/glslang-native/bin/glslangValidator}
    native_tools=("$clc_native/bin/mesa_clc" "$clc_native/bin/vtn_bindgen2"
                  "$clc_native/bin/asahi_clc" "$glslang")
else
    clc_native=${MESA_CLC_NATIVE:-$toolchains/mesa-clc-native}
    glslang=
    native_tools=("$clc_native/bin/mesa_clc")
fi

# DirectX-Headers: src/vulkan/wsi/wsi_common_win32.cpp includes
# <directx/d3d12.h> and <dxguids/dxguids.h> in every Windows build. With
# --wrap-mode=nodownload Meson cannot fall back to the wrap, so the headers
# come from a cross-installed prefix (toolchain MANIFEST.json item
# directx-headers) found through pkg-config.
for required in "$meson" "$ninja" "$readobj" "$objdump" "$strip" "$strings" \
    "$winpthread" "$spirv_prefix/lib/pkgconfig/SPIRV-Tools.pc" \
    "$dxheaders_prefix/lib/pkgconfig/DirectX-Headers.pc" \
    "${native_tools[@]}"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$build_root"
if [[ $source_mode == mesa-branch ]]; then
    # Develop and build directly from the real Mesa worktree. Meson output is
    # kept under Aurora's build directory below, so the source checkout stays
    # a normal reviewable branch and incremental rebuilds remain fast.
    scratch=$mesa_source
    cleanup() { return; }
else
    # Legacy reproducibility fallback: materialize the historical patch stack
    # against the immutable upstream pin in a standalone temporary tree.
    scratch=$(mktemp -d /tmp/honeykrisp-mesa.XXXXXX)
    cleanup() {
        if [[ ${KEEP_SCRATCH:-0} == 1 ]]; then
            print -u2 "preserving Honeykrisp scratch tree: $scratch"
            return
        fi
        case $scratch in
            /tmp/honeykrisp-mesa.*) rm -rf -- "$scratch" ;;
            *) print -u2 "refusing to remove unexpected scratch path: $scratch" ;;
        esac
    }
fi
trap cleanup EXIT INT TERM

if [[ $source_mode == patch-stack ]]; then
git -C "$mesa_source" archive "$mesa_pin" | tar -xf - -C "$scratch"
for patch in "$port"/patches/000{4,5,6,7,8}-*.patch; do
    (cd "$scratch" && git apply "$patch")
done
(cd "$scratch" && git apply "$port/patches/0010-libagx-chip-include.patch")
(cd "$scratch" && git apply "$port/patches/0011-kmd-uapi-cross-property.patch")
(cd "$scratch" && git apply "$port/patches/0012-win-error-and-handle-safety.patch")
(cd "$scratch" && git apply "$port/patches/0013-win-gdi-wsi.patch")
# 0015 is applied to BOTH configurations: it checks allocation failures that
# were previously dereferenced unchecked, which is not backend-specific and is
# never the wrong thing to do.  It is independent of 0014 (disjoint files), so
# applying it first keeps the conditional below simple.
(cd "$scratch" && git apply "$port/patches/0015-shader-upload-alloc-diagnostics.patch")
(cd "$scratch" && git apply "$port/patches/0065-bound-AGX-disassembler-input.patch")
(cd "$scratch" && git apply "$port/patches/0016-bo-and-submit-identity-logging.patch")
# 0017 retires 0016's aliasing detector (a false positive -- serial map/unmap
# recycles the user VA) and adds the post-VM_BIND check that GPU VAs actually
# translate to their BO's physical pages.  It touches only agx_device_win.c,
# which 0014 does not modify, so it is independent of the winsys choice.
#
# The later correctness patches build on types and helpers introduced by this
# historical forensic series, so omitting it produces an invalid patch graph.
# AGX_GPU_DIAG is the sole production/forensic switch: patch 0082 compiles the
# probes and their call sites out below level 2.
    (cd "$scratch" && git apply "$port/patches/0017-uat-translation-diagnostic.patch")
    # 0018 reports the materialized firmware work item after every submit and
    # checks that the USC/CDM addresses resolve in the queue's VM.  It builds
    # on 0017's diagnostic surface, so it is gated by the same switch.
    (cd "$scratch" && git apply "$port/patches/0018-submit-work-item-diagnostic.patch")
    # 0019 makes that reader wait for the asynchronous work item instead of
    # racing it, and replaces the bare negative with the two KMD path counters
    # that distinguish "never built" from "looked too early".
    (cd "$scratch" && git apply "$port/patches/0019-async-work-item-wait.patch")
    # 0020 retires 0018's "usc_exec_base UNMAPPED is fatal" verdict -- that
    # base is a register value, never dereferenced -- and replaces it with the
    # carveout-occupancy check that actually detects shaders addressed outside
    # every mapping.
    (cd "$scratch" && git apply "$port/patches/0020-usc-carveout-check.patch")
    # 0021 dumps the CDM control stream through the physical page its leaf PTE
    # names, and downgrades 0019's overstated "NEVER materialized" verdict.
    (cd "$scratch" && git apply "$port/patches/0021-cdm-stream-dump.patch")
    # 0022 makes each CDM non-read name itself, so a failed read can never be
    # presented as a genuinely zeroed stream.
    (cd "$scratch" && git apply "$port/patches/0022-cdm-non-read-status.patch")
    # 0023 dumps the shader binary at the address the CDM stream names, with
    # the derivation done in userspace and labelled as observed, not decoded.
    (cd "$scratch" && git apply "$port/patches/0023-shader-binary-dump.patch")
    # 0024 surfaces the KMD's attribute-unknown REFUSAL, after 0023's probe
    # mapped a write-combining page as cached and bugchecked the machine.
    (cd "$scratch" && git apply "$port/patches/0024-attr-unknown-refusal.patch")
    # 0025 reads the uploaded shader back in USERSPACE, through the mapping
    # Mesa already holds -- no kernel physical read, no attribute question.
    (cd "$scratch" && git apply "$port/patches/0025-userspace-shader-readback.patch")
    # 0026 does the same for the LINKED EXECUTABLE -- the BO the CDM stream
    # actually points at.  0025 only covered the preamble.
    (cd "$scratch" && git apply "$port/patches/0026-linked-executable-readback.patch")
    # 0027 reads the KMD's completion-path counters -- does the mailbox
    # interrupt ever fire, and what actually signals the fence -- sampling
    # AFTER the wait ioctl returns rather than after submit, because the
    # counters are cumulative and submission is asynchronous.  Its own
    # NTAGX_FENCE_LOG switch, so the latency under measurement is not
    # perturbed by NTAGX_BO_LOG's 250 ms submit poll.
    (cd "$scratch" && git apply "$port/patches/0027-completion-path-counters.patch")
    # 0028 answers the question 0027 raised and could not close: with no fence
    # ever signalled by the driver, WHY does the wait return success without
    # pending?  It records which wait ioctl reached the kernel (0027 could not
    # tell "satisfied inline" from "never issued"), how every wait was
    # classified, every route that can signal a binary payload, and once, the
    # complete object state at the instant a wait was satisfied inline.
    # This patch deliberately uses exact, context-free replacements around
    # blank-line boundaries so a formatter cannot corrupt unified-diff space
    # prefixes again.  Removed lines still pin every replacement byte-for-byte.
    (cd "$scratch" && git apply --unidiff-zero \
        "$port/patches/0028-wait-clause-forensics.patch")
    # 0029 asks whether firmware ever did anything WITHOUT going through the
    # interrupt: 0027's drain counters all sit downstream of the mailbox ISR,
    # so they read zero together when the interrupt is what failed.
    (cd "$scratch" && git apply "$port/patches/0029-firmware-liveness.patch")
if [[ $winsys == d3dkmt ]]; then
    (cd "$scratch" && git apply "$port/patches/0014-winsys-d3dkmt.patch")
    # Resource-backed OPAQUE_WIN32 / OPAQUE_WIN32_KMT import/export. Kept
    # D3DKMT-only: the private AGXKMD node has no dxgkrnl resource namespace.
    (cd "$scratch" && git apply \
        "$port/patches/0035-asahi-add-D3DKMT-Win32-external-memory.patch")
    # D3DKMT reservations are 64 KiB-granular even though AGX binds native
    # 16 KiB pages. Align only the Windows reservation envelope.
    (cd "$scratch" && git apply \
        "$port/patches/0036-align-D3DKMT-GPUVA-reservations.patch")
    # Enumeration remains fail-closed, but NTAGX_ENUM_LOG=1 exposes the exact
    # D3DKMT/identity boundary responsible for a skipped adapter.
    (cd "$scratch" && git apply \
        "$port/patches/0037-log-D3DKMT-adapter-admission.patch")
    (cd "$scratch" && git apply \
        "$port/patches/0038-log-D3DKMT-paging-queue-open.patch")
    (cd "$scratch" && git apply \
        "$port/patches/0039-log-D3DKMT-params-and-device-open.patch")
    (cd "$scratch" && git apply \
        "$port/patches/0040-log-D3DKMT-UpdateGpuVA-failure.patch")
    # UpdateGpuVirtualAddress is synchronized against a real rendering
    # context, never hContext=0 or the unrelated paging-queue fence.
    (cd "$scratch" && git apply \
        "$port/patches/0041-bind-GPUVA-updates-to-WDDM-context.patch")
    # The dedicated VA context has no rendering signal to wait for. Skip only
    # that input wait; the paging context still signals the monitored fence.
    (cd "$scratch" && git apply \
        "$port/patches/0042-use-nonblocking-GPUVA-interlock.patch")
    # VidMm provides 64 KiB physical pages; the winsys pads allocation, VA and
    # bind envelopes while AGX continues to address native 16 KiB subpages.
    (cd "$scratch" && git apply \
        "$port/patches/0043-use-64K-D3DKMT-allocation-pages.patch")
    # A physical-device winsys and each logical-device winsys share dxgkrnl's
    # process/adapter VA space. Reference the fixed reservations instead of
    # colliding with the physical-device copy during vkCreateDevice.
    (cd "$scratch" && git apply \
        "$port/patches/0044-share-D3DKMT-GPUVA-reservations.patch")
    # A Vulkan physical-device winsys and its logical-device winsys also share
    # one dxgkrnl GPU-VA root. Keep one D3DKMT device/VM and give each winsys
    # independent paging queues, contexts and fences beneath it.
    (cd "$scratch" && git apply \
        "$port/patches/0045-share-D3DKMT-device-per-adapter.patch")
    # D3DKMT keeps a winsys object, not an NT HANDLE, in dev->hdev. Route the
    # common successful agx_close_device boundary through the ordered winsys
    # teardown so contexts and the shared dxgkrnl device are not process-exit
    # leaks.
    (cd "$scratch" && git apply \
        "$port/patches/0046-close-D3DKMT-winsys-on-device-teardown.patch")
fi
(cd "$scratch" && git apply "$port/patches/0030-fix-meta-copy-descriptor-layout.patch")
(cd "$scratch" && git apply "$port/patches/0031-propagate-windows-memory-map-failure.patch")
(cd "$scratch" && git apply "$port/patches/0032-propagate-sync-wait-device-loss.patch")
(cd "$scratch" && git apply "$port/patches/0033-fix-promoted-texture-state.patch")
(cd "$scratch" && git apply "$port/patches/0034-return-device-open-errors.patch")
# Honeykrisp knows its render targets even though the UAPI permits omitting
# attachment hints. Forward those exact ranges so firmware can perform the
# render-to-compute cache transition used by image-to-buffer copies. The patch
# also keeps synthetic records with their following hardware command when the
# default one-hardware-command submit splitter is active.
if [[ $winsys != d3dkmt || $render_ab == current ]]; then
    (cd "$scratch" && git apply \
        "$port/patches/0047-hk-fragment-attachment-hints.patch")
fi
# Make AGX_MESA_DEBUG=nopreamble truthful for Honeykrisp's internal meta
# shaders as a bounded render-to-texture diagnostic. The production default is
# unchanged; only the explicit debug option selects this path.
if [[ $winsys != d3dkmt || $render_ab == current ]]; then
    (cd "$scratch" && git apply \
        "$port/patches/0048-honor-nopreamble-for-internal-shaders.patch")
    (cd "$scratch" && git apply \
        "$port/patches/0049-log-fragment-attachment-debug.patch")
fi
if [[ $winsys == d3dkmt ]]; then
    (cd "$scratch" && git apply \
        "$port/patches/0050-import-borrowed-local-D3DKMT-allocation.patch")
fi
# The AGX immediate iadd/imad shift is limited to 0..4. Keep the domain fast
# path, but lower every other shift to the already-supported general BFI path
# so malformed backend-specific NIR cannot abort shader compilation.
if [[ $winsys != d3dkmt || $render_ab == current ]]; then
    (cd "$scratch" && git apply \
        "$port/patches/0051-lower-out-of-domain-imadshl.patch")
fi
# ST_VARY stores a 32-bit UVS component. NIR may retain a 16-bit mediump
# producer behind a logically 32-bit output, so perform the type-correct
# upconversion before creating the native store instruction.
if [[ $winsys != d3dkmt || $render_ab == current ]]; then
    (cd "$scratch" && git apply \
        "$port/patches/0052-upconvert-16bit-uvs-outputs.patch")
fi
# Descriptor-pool BO allocation happens before the VMA heap is initialized.
# Its failure path must free the bare Vulkan object instead of invoking the
# normal destructor on an uninitialized heap (captured as a LogonUI crash).
(cd "$scratch" && git apply \
    "$port/patches/0053-fix-descriptor-pool-preinit-cleanup.patch")
# The parallel-copy lowering context is a fixed ~64 KiB structure.  Leaving it
# automatic makes DWM's shader-compilation thread fault in __chkstk before the
# first desktop shader is emitted; its lifetime is one lowering invocation.
(cd "$scratch" && git apply \
    "$port/patches/0054-heap-agx-parallel-copy-context.patch")
# ISP occlusion results and firmware timestamps are GPU outputs too. Publish
# their exact userspace-owned ranges beside each hardware command so the KMD
# can bind completion writeback to the submission without guessing a size.
if [[ $winsys != d3dkmt || $render_ab == current ]]; then
    (cd "$scratch" && git apply \
        "$port/patches/0057-publish-nonshader-write-sets.patch")
fi

# VidMm enforces W^X. Generic RW BO capabilities must become RX once the BO
# is placed in Honeykrisp's dedicated USC executable VA window.
if [[ $winsys == d3dkmt ]]; then
    (cd "$scratch" && git apply \
        "$port/patches/0055-map-USC-read-execute-on-D3DKMT.patch")
    # Publish the exact adapter identity used to open the D3DKMT winsys so
    # Vulkan, DXGI and QueryDisplayConfig all name the same physical adapter.
    (cd "$scratch" && git apply \
        "$port/patches/0056-publish-D3DKMT-adapter-LUID.patch")
    # Shader compilation classifies descriptor-backed versus unenumerable
    # global writes. Snapshot push descriptors, resolve ordinary descriptor
    # sets at queue submit, and publish exact per-pipe attachment sets. The
    # versioned WDDM private-submit bit is emitted only when that enumeration
    # is complete; unsupported fragmented-write cases remain fail-closed.
    if [[ $render_ab == current ]]; then
        (cd "$scratch" && git apply \
            "$port/patches/0058-publish-general-shader-write-sets.patch")
    fi
    # The direct DCP path requires packed BGRA rows. Consume the matching
    # renamed-DXVK private record and override AIL's default cacheline stride
    # only for that strictly validated one-image scanout contract.
    (cd "$scratch" && git apply \
        "$port/patches/0059-honor-exact-Aurora-scanout-stride.patch")
    # Treat the USC window as an immutable production invariant at bind time,
    # validate the final operation array immediately before UpdateGpuVA, and
    # preserve a bounded diagnostic if the two independently stored bounds
    # ever disagree.
    (cd "$scratch" && git apply \
        "$port/patches/0060-guard-D3DKMT-USC-policy.patch")
    # Persistent Lock2 mappings do not imply a CPU-write -> GPU-read cache
    # ownership transfer.  Cache executable storage and publish each exact
    # upload range through D3DKMTInvalidateCache before it can be submitted.
    (cd "$scratch" && git apply \
        "$port/patches/0061-publish-CPU-written-executables.patch")
    # The compiler may place a dynamic BG/EOT main function after a prefix.
    # Point the USC shader record at the declared entry, matching Gallium and
    # the shared precompiled-program path rather than executing the BO base.
    (cd "$scratch" && git apply \
        "$port/patches/0062-use-main-offset-for-BG-EOT-shaders.patch")
    # Bounded userspace-only proof of the compiler bytes versus the exact
    # executable pool mapping after upload and cache publication.
    (cd "$scratch" && git apply \
        "$port/patches/0063-log-BG-EOT-upload-identity.patch")
    # Publish a versioned, bounded, canonical superset of every live
    # CPU-writable BO together with the late-written DMA header itself. The
    # KMD can then clean/gather exact pages and retain fragmented backing
    # through completion instead of guessing reads from command payloads.
    (cd "$scratch" && git apply \
        "$port/patches/0064-publish-complete-CPU-read-set.patch")
    # Contract-v3 read ranges describe native 16 KiB envelopes. Publish the
    # complete staging allocation rather than the smaller byte-exact DMA
    # payload, which the shared validator correctly rejects as unaligned.
    (cd "$scratch" && git apply \
        "$port/patches/0066-publish-native-staging-read-range.patch")
    # agx_va::addr is absolute for both main and USC heaps. Do not add the
    # USC base a second time when publishing or diagnosing a low-VA BO.
    (cd "$scratch" && git apply \
        "$port/patches/0067-keep-absolute-USC-read-addresses.patch")
    # D3DKMT does not document cancellation of an asynchronous CPU wait.
    # Infinite waits therefore block synchronously per call, while finite
    # waits poll the required CPU-visible fence mappings. This removes the
    # shared manual-reset event and its cross-thread/stale-signal aliasing.
    (cd "$scratch" && git apply \
        "$port/patches/0068-fix-D3DKMT-CPU-wait-aliasing.patch")
    # The borrowed local-allocation import (0050) failed 45/45 on hardware
    # with no driver-side breadcrumb: agx_d3dkmt_fail() is silent. Name the
    # refusing kernel call and its NTSTATUS -- MakeResident against a
    # foreign-device allocation is dxgkrnl handle scoping, not a KMD fault.
    (cd "$scratch" && git apply \
        "$port/patches/0069-log-borrowed-local-import-refusal.patch")
    # Shared resources created by the outer D3D runtime or as OS standard
    # allocations carry runtime/resource blobs this winsys never consumes.
    # Receive them bounded and unread so D3DKMTShareObjects-minted NT handles
    # from Aurora's UMD can be opened into Honeykrisp's own device -- the one
    # cross-device aliasing dxgkrnl permits. The pinned 32-byte AGXW
    # allocation blob remains the load-bearing validation.
    (cd "$scratch" && git apply \
        "$port/patches/0070-open-runtime-labeled-shared-resources.patch")
    # An opened KM allocation reports its 64 KiB-rounded size while the
    # importing image's allocationSize is a 16 KiB requirement; Vulkan
    # ignores allocationSize on imports, so only a SMALLER BO is refused.
    (cd "$scratch" && git apply \
        "$port/patches/0071-accept-larger-opened-allocations.patch")
    # No cross-device import of a bare dxgkrnl allocation exists (tagged
    # local import refused 242/242; ShareObjects rejects bare allocation
    # handles).  Mark the Aurora tight-linear scanout image's BO as the KMD
    # scanout-content donor so the desktop primary created next by the same
    # process adopts its physical pages inside AppleAgxWddm.
    (cd "$scratch" && git apply \
        "$port/patches/0072-mark-Aurora-scanout-donor-BO.patch")
    # SHARED-only BOs (notably timestamp/query storage) need Mesa's no-cache
    # lifetime but are not OS-exportable. Only SHAREABLE requests a WDDM
    # resource; explicit Win32 external allocations still set both bits.
    (cd "$scratch" && git apply \
        "$port/patches/0073-distinguish-shared-from-shareable-BOs.patch")
    # The advertised heap must be the AGBP carveout, not a share of system RAM.
    # Publishing ~6867 MiB against a 1 GiB pool makes a client over-commit,
    # hard-fail, and evict the compositor's own surfaces -- a black desktop
    # while presents and flips still succeed.
    (cd "$scratch" && git apply \
        "$port/patches/0074-default-sysmem-heap-to-agbp-capacity.patch")
    # Without this the client has NO budget signal and allocates until the
    # driver refuses, instead of evicting. That is what kept DWM rebuilding
    # its swapchain and the desktop black.
    (cd "$scratch" && git apply \
        "$port/patches/0075-advertise-memory-budget.patch")
    # hk_CreateEvent dereferenced a failed agx_bo_create, so an OOM BO
    # access-violated the caller instead of returning VK_ERROR_OUT_OF_DEVICE_
    # MEMORY -- dwm.exe and LogonUI.exe both died 0xc0000005 at
    # vulkan_asahi.dll+0xd5278.
    (cd "$scratch" && git apply \
        "$port/patches/0076-guard-hk-createevent-bo.patch")
    # FL 11_1 needs vertexPipelineStoresAndAtomics; hk gates it on a drirc
    # option that is never loaded on Windows, so every device came back 11_0
    # while the DDI advertised 11_1 and the runtime rejected it in a loop.
    (cd "$scratch" && git apply \
        "$port/patches/0077-enable-vertex-pipeline-stores-atomics.patch")
    # pack_assert is always on and ends in abort(), which for an ICD kills the
    # HOST -- dwm.exe crash-looped every ~19s on exactly this. Log the
    # offending instruction to a file instead of stderr, and do not abort.
    (cd "$scratch" && git apply \
        "$port/patches/0078-pack-assert-must-not-abort-the-host.patch")
    # An f16 ALU op cannot encode a 32-bit source (bit 9 is the size flag and
    # f16 reuses it as the float modifier). DWM's premultiplied-alpha shaders
    # produced exactly that, which 0078 turned from a host abort into a log.
    (cd "$scratch" && git apply \
        "$port/patches/0079-narrow-32bit-sources-on-f16-alu.patch")
    # UpdateGpuVirtualAddress already completed in live DWM captures, but the
    # finite polling loop remained asleep. Use D3DKMT's synchronous wait so
    # command submission does not depend on timer delivery.
    (cd "$scratch" && git apply \
        "$port/patches/0080-use-synchronous-VA-fence-wait.patch")
    # Geometry/tessellation lazily allocates a 128 MiB GPU heap. A transient
    # allocation failure must become a retryable Vulkan command-buffer error,
    # never a NULL dereference in the hosting process.
    (cd "$scratch" && git apply \
        "$port/patches/0081-propagate-geometry-heap-allocation-failures.patch")
    # The forensic series remains in the source graph because later
    # correctness work depends on it, but production must contain no probe
    # polling, environment parsing, stderr spam, or diagnostic file I/O.
    (cd "$scratch" && git apply \
        "$port/patches/0082-compile-gate-Windows-forensics.patch")
    # Runtime-device bridge (gpu/honeykrisp-port/bridge). Deliberately NOT a
    # patch file: it is overlaid onto the scratch tree instead, because the
    # patch-series workflow is painful to develop against. It is compiled in
    # unconditionally but INERT unless HONEYKRISP_RT_DEVICE=1 is set on the
    # guest, so the default path stays byte-for-byte the D3DKMTCreateDevice
    # behaviour and the two can be A/B'd on a single boot.
    "$port/bridge/apply-bridge.sh" "$scratch"
    # Host-coherent persistent mappings still require the complete safety set
    # on every submit, but its membership changes only when BOs are mapped,
    # activated, or retired. Cache that canonical census and reuse one private
    # submit blob per serial context instead of scanning/calloc/free each time.
    # Apply after the bridge overlay because it adds queue-lifetime diagnostics
    # around the context storage this patch extends.
    (cd "$scratch" && git apply \
        "$port/patches/0083-cache-submit-readset-membership.patch")
    # Empty Vulkan submits carry real timeline dependencies. Use the exact
    # blobless WDDM SynchronizationOnly context and propagate every transfer
    # failure instead of returning false VK_SUCCESS to DXVK/D3D11 fences.
    (cd "$scratch" && git apply \
        "$port/patches/0084-fix-empty-submit-sync-transfer.patch")
    # A signal-only empty submit is DXVK's D3D11 fence completion boundary.
    # Wait for the already-submitted queue timeline and publish its outputs
    # through the observable CPU fence path; a VM-only GPU context has no DMA
    # packet whose execution could make its callback pair authoritative.
    (cd "$scratch" && git apply \
        "$port/patches/0085-complete-signal-only-empty-submit-on-cpu.patch")
    # Preserve the last real-submit dependency chain in memory and write one
    # bounded record only if a signal-only completion finds the queue behind.
    # This is compiled out below diagnostic level 2.
    (cd "$scratch" && git apply \
        "$port/patches/0086-trace-first-queue-timeline-gap.patch")
    # A D3D11 fence can be attached to a real Vulkan submission rather than a
    # signal-only empty submit. At diagnostic level 2, wait for that submit's
    # private retire fence and verify every application output was published.
    (cd "$scratch" && git apply \
        "$port/patches/0087-validate-real-submit-output-fences.patch")
    # Live 0.1.668 disproved the private-retire wait: a client timed out after
    # all packet outputs were already current, and the diagnostic itself then
    # poisoned the device. DWM's missing fence never reached this seam. Keep
    # the passive signal-current history but remove the wait/fail-closed block.
    (cd "$scratch" && git apply \
        "$port/patches/0088-remove-real-submit-retire-poison.patch")
    # Mesa represents a binary signal with API value zero. Publish that output
    # through the provider's binary epoch operation; timeline_signal(0) is a
    # no-op and deadlocks vkQueueWaitIdle on the following epoch-one wait.
    (cd "$scratch" && git apply \
        "$port/patches/0089-signal-binary-empty-submit-output.patch")
    # Cached WDDM allocations now have elastic system-memory backing. Restore
    # the normal Windows UMA heap/budget and stop counting the protected
    # noncached scanout carveout as general Vulkan capacity.
    (cd "$scratch" && git apply \
        "$port/patches/0090-restore-dynamic-UMA-memory-budget.patch")
fi
fi

# Triton answers the bundled backend's MSAA sample-count mask locally while
# the outer D3D runtime is finalizing a device. Pin both the physical-device
# property and the exact image-format rule here so a Mesa update cannot change
# that cross-layer contract silently.
for source in \
    "$scratch/src/asahi/vulkan/hk_physical_device.c" \
    "$scratch/src/asahi/vulkan/hk_image.c"; do
    rg -U -q 'VK_SAMPLE_COUNT_1_BIT[[:space:]]*\|[[:space:]]*VK_SAMPLE_COUNT_2_BIT[[:space:]]*\|[[:space:]]*VK_SAMPLE_COUNT_4_BIT' \
        "$source" || {
        print -u2 "Honeykrisp MSAA mask changed in $source; update Triton contract"
        exit 3
    }
done
# The J813 base carries the same fix upstream, spelled relative to libagx/.
rg -Fq -e "join_paths(meson.project_source_root(), 'src/asahi')" \
    -e "join_paths(meson.current_source_dir(), '../')" \
    "$scratch/src/asahi/libagx/meson.build" || {
    print -u2 "libagx src/asahi include fix was not applied"
    sed -n '32,48p' "$scratch/src/asahi/libagx/meson.build" >&2
    exit 3
}
rg -Fq "meson.get_external_property('ntagx_kmd_uapi_core'" \
    "$scratch/src/asahi/lib/meson.build" || {
    print -u2 "KMD UAPI cross property fix was not applied"
    exit 3
}
rg -Fq 'path = "\\\\.\\AGXKMD";' \
    "$scratch/src/asahi/vulkan/hk_physical_device_win.c" || {
    print -u2 "Honeykrisp AGXKMD device path was not applied"
    exit 3
}
# Assert which backend this tree will actually reach at runtime, not just
# which patches were applied.  The AGXKMD literal survives patch 0014 (it
# becomes the NTAGX_DEVICE_PATH opt-in), so it cannot distinguish the two
# configurations on its own.
if [[ $winsys == d3dkmt ]]; then
    rg -Fq 'agx_d3dkmt_enumerate_adapters' \
        "$scratch/src/asahi/vulkan/hk_physical_device_win.c" || {
        print -u2 "0014 applied but enumeration is not D3DKMT-shaped"
        exit 3
    }
    rg -Fq '.KHR_external_memory_win32 = true' \
        "$scratch/src/asahi/vulkan/hk_physical_device.c" || {
        print -u2 "D3DKMT build does not advertise Win32 external memory"
        exit 3
    }
    rg -Fq 'agx_d3dkmt_bo_import_external' \
        "$scratch/src/asahi/vulkan/hk_device_memory.c" || {
        print -u2 "D3DKMT build is missing resource-backed external import"
        exit 3
    }
    rg -Fq 'properties.deviceLUIDValid = true' \
        "$scratch/src/asahi/vulkan/hk_physical_device.c" || {
        print -u2 "D3DKMT build does not publish its adapter LUID"
        exit 3
    }
else
    if rg -Fq 'agx_d3dkmt' "$scratch/src/asahi/vulkan/hk_physical_device_win.c"; then
        print -u2 "agxkmd build unexpectedly contains D3DKMT enumeration"
        exit 3
    fi
    rg -Fq 'if (!path)' "$scratch/src/asahi/vulkan/hk_physical_device_win.c" || {
        print -u2 "agxkmd build does not default to the AGXKMD node"
        exit 3
    }
fi

export TOOLCHAINS=$toolchains
if [[ -n $clc_native ]]; then
    export PATH=$toolchains/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:$clc_native/bin:$PATH
else
    export PATH=$toolchains/mesa-venv/bin:/opt/homebrew/opt/llvm/bin:$PATH
fi
if [[ -n $glslang ]]; then
    export PATH=${glslang:h}:$PATH
fi
export PKG_CONFIG_LIBDIR=$spirv_prefix/lib/pkgconfig:$dxheaders_prefix/lib/pkgconfig
# Wrap sources (zlib) come only from the pre-fetched, hash-pinned package cache;
# with --wrap-mode=nodownload Meson verifies the wrap hash and never downloads.
export MESON_PACKAGE_CACHE_DIR=${MESON_PACKAGE_CACHE_DIR:-$toolchains/meson-packagecache}

args="-mno-ms-bitfields -DAGX_GPU_DIAG=$gpu_diag -DHK_WIN32_COMPLETION_TRACKING=$completion_tracking -iquote $port/overlay -include $port/overlay/ntagx_drm_compat.h -I$kmd/cores/kmd-uapi-core -I$kmd/cores/kmd-syncobj-core"
# src/asahi/vulkan sources include the miniport contract too, and they are not
# covered by src/asahi/lib's include_directories(), so the D3DKMT build needs
# the contract core on the global include path as well.
if [[ $winsys == d3dkmt ]]; then
    args="$args -I$wddm_core"
fi
pinned_args=()
if [[ -n $pinned_generated ]]; then
    # Separate build and output directories: a Meson directory keeps the
    # native file it was configured with, and the two kinds of DLL must not
    # overwrite each other.
    build_dir=$build_root/honeykrisp-mesa-$winsys-$target-pinned
    resolved_cross_file=$build_root/honeykrisp-cross-$winsys-$target.txt
    out_component=$out_component-pinned-generated
    pinned_native_file=$build_root/honeykrisp-pinned-generated-$target.ini
    python3 - "$pinned_native_file" "${commands[python3]:A}" \
        "$port/pinned-generated-replay.py" "$pinned_generated" \
        "$pinned_generated_sha256" <<'PY'
import sys

out, python, replay, pin, sums = sys.argv[1:6]
def quote(s):
    if "'" in s or "\\" in s or "\n" in s:
        raise SystemExit(f"cannot quote {s!r} in a Meson native file")
    return f"'{s}'"
with open(out, "w", encoding="utf-8") as f:
    f.write("[binaries]\n")
    for tool in ("mesa_clc", "vtn_bindgen2", "asahi_clc"):
        argv = [python, "-I", replay, pin, sums, tool]
        f.write(f"{tool} = [{', '.join(quote(a) for a in argv)}]\n")
PY
    pinned_args=(--native-file="$pinned_native_file")
elif [[ $source_mode == mesa-branch ]]; then
    build_dir=$build_root/honeykrisp-mesa-$winsys-$target
    resolved_cross_file=$build_root/honeykrisp-cross-$winsys-$target.txt
else
    build_dir=$scratch/build-win-$target
    resolved_cross_file=$scratch/cross-$target.txt
fi

# A Meson build directory is permanently bound to the source directory from
# its first setup. Passing a different Mesa worktree to an existing directory
# does not retarget it: Meson regenerates and builds the old checkout while a
# later manifest would describe the newly requested commit. Recreate only this
# narrowly named output when its recorded source is not the requested tree.
if [[ -d $build_dir ]]; then
    meson_info=$build_dir/meson-info/meson-info.json
    if [[ ! -f $meson_info ]] ||
       ! rg -Fq '"source": "'"$scratch"'"' "$meson_info"; then
        case $build_dir in
            "$scratch"/build-win-*|"$build_root"/honeykrisp-mesa-*-*)
                rm -rf -- "$build_dir"
                ;;
            *) print -u2 "refusing to replace unexpected build path: $build_dir"; exit 3 ;;
        esac
    fi
fi
sed -e "s|[$]TOOLCHAINS|$toolchains|g" \
    -e "s|[$]NTAGX_KMD_UAPI_CORE|$kmd/cores/kmd-uapi-core|g" \
    -e "s|[$]NTAGX_WDDM_CONTRACT_CORE|$wddm_core|g" \
    -e "s|^pkg_config_libdir = \\['\\([^']*\\)'\\]\$|pkg_config_libdir = ['\\1', '$dxheaders_prefix/lib/pkgconfig']|" \
    "$cross_file" > "$resolved_cross_file"
rg -Fqx "pkg_config_libdir = ['$spirv_prefix/lib/pkgconfig', '$dxheaders_prefix/lib/pkgconfig']" \
    "$resolved_cross_file" || {
    print -u2 "cross file pkg_config_libdir does not name the DirectX-Headers prefix: $resolved_cross_file"
    exit 3
}

configure_mesa() {
    # Mesa's asserts must be COMPILED OUT.  meson's default buildtype is
    # "debug", which never defines NDEBUG, so every assert() in the runtime is
    # live inside whatever process loads the ICD -- and a Mesa assert calls
    # abort(), which fastfails that process.  Measured 2026-08-15: dwm.exe
    # died every ~16s with 0xc0000409 (FAST_FAIL_FATAL_APP_EXIT) whose stack
    # was dwmcore -> d3d11 -> vulkan_asahi!_assert, from
    # vk_drm_syncobj_finish (vk_drm_syncobj.c:97) via vk_common_DestroySemaphore.
    # That assert is written `ASSERTED int err = ...; assert(err == 0)` --
    # upstream release builds discard the error deliberately, so a failing
    # syncobj destroy is non-fatal EXCEPT in an assert-enabled build like ours.
    # b_ndebug=true restores upstream release semantics for the whole runtime,
    # not just this one site.
    #
    # --wrap-mode=nodownload: the build must never fetch anything. On
    # 2026-11-09 a configure without it let Meson's wrap system download zlib
    # and DirectX-Headers on its own. Every dependency comes pre-provided from
    # $TOOLCHAINS (see the toolchain manifest); a missing one fails configure.
    "$meson" setup "$build_dir" "$scratch" --cross-file="$resolved_cross_file" \
        "${pinned_args[@]}" \
        --wrap-mode=nodownload \
        --buildtype=release \
        -Doptimization=3 \
        -Ddebug=true \
        -Dzlib:default_library=static \
        -Db_ndebug=true \
        -Dvulkan-drivers=asahi -Dgallium-drivers= -Dplatforms=windows \
        -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
        -Dgles1=disabled -Dgles2=disabled -Dshared-glapi=disabled \
        -Dllvm=disabled -Dshared-llvm=disabled -Dzstd=disabled -Dvalgrind=disabled \
        -Dbuild-tests=false -Dtools= \
        -Dmesa-clc=system -Dprecomp-compiler=system \
        "-Dc_link_args=$winpthread" "-Dcpp_link_args=$winpthread" \
        "-Dc_args=$args" "-Dcpp_args=$args"
}

# llvm-mingw's trivial synchronization-library probe is intermittently
# observed to exit by signal on this host even though libsynchronization.a
# is present and the same link succeeds immediately afterward. Mesa's prior
# build log records this environmental failure; retry configuration twice.
attempt=1
until configure_mesa; do
    meson_log=$build_dir/meson-logs/meson-log.txt
    # Two shapes of the same environmental flakiness on this host: a probe
    # program that exits BY SIGNAL rather than with a status.  It was first
    # seen as llvm-mingw's synchronization-library probe; it has since also
    # been seen as `/usr/bin/bison --version` dying with SIGSEGV (status -11)
    # at meson.build:2258, on a bison that runs 5/5 times when tried by hand
    # immediately afterwards.  Retrying on the specific tool name would just
    # accumulate tool names, so match the signal-exit signature too.
    # A COMPILER CAPABILITY PROBE THAT DIES BY SIGNAL READS AS "CAPABILITY
    # ABSENT".  That is the same environmental flakiness as the two cases
    # below, wearing a different mask: observed 2026-08-06 as "C++ Compiler
    # does not support -std=c++14" from a toolchain that had just built this
    # exact configuration four times, and which built it again on retry.
    # Matching only the known strings meant the script declared it
    # deterministic and gave up, which is the worse failure mode -- a real
    # toolchain regression will still fail all three attempts.
    if [[ ! -f $meson_log ]] ||
       ! rg -q "C shared or static library 'synchronization' not found|Library synchronization found: NO|failed with status -[0-9]+|Compiler does not support -std=|sanity check|Could not run|Broken pipe" "$meson_log"; then
        print -u2 "Mesa configuration failed with a deterministic error; not retrying"
        exit 3
    fi
    if (( attempt >= 3 )); then
        print -u2 "Mesa configuration failed after $attempt attempts"
        exit 3
    fi
    attempt=$((attempt + 1))
    print -u2 "Mesa configuration attempt failed; retrying ($attempt/3)"
    case $build_dir in
        "$scratch"/build-win-*|"$build_root"/honeykrisp-mesa-*-*)
            rm -rf -- "$build_dir"
            ;;
        *) print -u2 "refusing to remove unexpected build path: $build_dir"; exit 3 ;;
    esac
done
"$ninja" -C "$build_dir"

dll=$build_dir/src/asahi/vulkan/vulkan_asahi.dll
[[ -f $dll ]] || { print -u2 "missing Honeykrisp artifact: $dll"; exit 3; }

out=$build_root/$out_component/$target
mkdir -p "$out/bin" "$out/icd" "$out/symbols"

if [[ -n $pinned_generated ]]; then
    # Proof that none of the three generators ran. Every command in the build
    # graph is checked: the tool names may appear only as the replay's tool
    # argument. A no-op `ninja -n` of the pinned outputs then shows that what
    # .ninja_log recorded for each of them is the command build.ninja holds
    # now, and every pinned path in the build directory must equal its
    # SHA256SUMS entry. The dry run names the pinned outputs because a
    # whole-graph one is never empty: Mesa's src/git_sha1.h depends on PHONY,
    # and a dry run cannot restat it, so everything above it shows as dirty.
    pinned_outputs=(${(f)"$(python3 -I "$port/pinned-generated-replay.py" --outputs \
        "$pinned_generated" "$pinned_generated_sha256")"})
    "$ninja" -C "$build_dir" -t commands > "$out/ninja-commands.txt"
    "$ninja" -C "$build_dir" -n -d explain "${pinned_outputs[@]}" \
        > "$out/ninja-noop.txt" 2>&1
    python3 -I - "$build_dir" "$out" "$port/pinned-generated-replay.py" \
        "$pinned_generated" "$pinned_generated_sha256" <<'PY' || exit 3
import hashlib
import os
import shlex
import sys

build, out, replay, pin, sums_sha = sys.argv[1:6]
tools = {"mesa_clc", "vtn_bindgen2", "asahi_clc"}
lines = []
def fail(msg):
    raise SystemExit(f"pinned generated proof failed: {msg}")
def sha(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()

if sha(os.path.join(pin, "SHA256SUMS")) != sums_sha:
    fail("SHA256SUMS changed during the build")
sums = {}
for line in open(os.path.join(pin, "SHA256SUMS"), encoding="utf-8"):
    if line.strip():
        digest, rel = line.split(None, 1)
        sums[os.path.normpath(rel.strip().lstrip("*"))] = digest
sums.pop("INPUTS", None)  # the pin's input record, not a build output

replays = []
for cmd in open(os.path.join(out, "ninja-commands.txt"), encoding="utf-8"):
    cmd = cmd.rstrip("\n")
    if "mesa-clc-native" in cmd:
        fail(f"command references the native generators: {cmd}")
    try:
        argv = shlex.split(cmd)
    except ValueError:
        argv = cmd.split()
    for i, tok in enumerate(argv):
        if os.path.basename(tok) not in tools:
            continue
        if not (tok in tools and i >= 3 and argv[i - 1] == sums_sha and
                argv[i - 2] == pin and argv[i - 3] == replay):
            fail(f"generator invoked outside the replay: {cmd}")
        replays.append((tok, argv[i + 1:]))

if sorted(t for t, _ in replays) != sorted(
        ["mesa_clc", "mesa_clc", "vtn_bindgen2", "vtn_bindgen2", "asahi_clc"]):
    fail(f"unexpected replay steps: {[t for t, _ in replays]}")
lines.append(f"build.ninja: {len(replays)} generator steps, all through "
             f"{os.path.basename(replay)}; no command runs mesa_clc, "
             "vtn_bindgen2 or asahi_clc")
for tool, args in sorted(replays):
    lines.append(f"  {tool} {' '.join(args)}")

noop = open(os.path.join(out, "ninja-noop.txt"), encoding="utf-8").read()
if "no work to do" not in noop:
    fail(f"ninja -n of the pinned outputs still has work:\n{noop}")
lines.append(f"ninja -n -d explain <the {len(sums)} pinned outputs> after the "
             "build: no work to do (each one's .ninja_log command hash "
             "matches build.ninja)")

logged = {}
with open(os.path.join(build, ".ninja_log"), encoding="utf-8") as f:
    header = f.readline().strip()
    for line in f:
        fields = line.rstrip("\n").split("\t")
        if len(fields) == 5:
            logged[os.path.normpath(fields[3])] = fields
lines.append(f".ninja_log ({header}) entries for the pinned outputs:")
for rel in sorted(sums):
    if rel not in logged:
        fail(f"{rel} has no .ninja_log entry")
    if sha(os.path.join(build, rel)) != sums[rel]:
        fail(f"{rel} in the build directory differs from the pin")
    lines.append(f"  {rel}  log-hash {logged[rel][4]}  sha256 {sums[rel]} (= pin)")

with open(os.path.join(out, "PINNED-GENERATED-PROOF.txt"), "w",
          encoding="utf-8") as f:
    f.write("\n".join(lines) + "\n")
print("\n".join(lines))
PY
fi
cp "$dll" "$out/symbols/vulkan_asahi.unstripped.dll"
cp "$dll" "$out/bin/vulkan_asahi.dll"
"$strip" "$out/bin/vulkan_asahi.dll"
if [[ $gpu_diag -lt 2 ]] &&
   "$strings" "$out/bin/vulkan_asahi.dll" | rg -q \
      'NTAGX_(BO:|WORK:|FENCE:|SUBMIT:|BG_EOT:|ENUM )|agx_d3dkmt_fail: NTSTATUS|agx_d3dkmt_device_lost:'; then
    print -u2 "AGX_GPU_DIAG=$gpu_diag artifact still contains forensic logging"
    exit 3
fi

# Render the ICD manifest.  The template carries a POSIX-shaped placeholder so
# that nothing can accidentally ship a POSIX path: the Vulkan loader only joins
# library_path with the manifest's own directory when the string contains the
# platform DIRECTORY_SYMBOL, which on Windows is '\', not '/'.  A path written
# with forward slashes therefore reaches LoadLibrary verbatim and fails with
# ERROR_INVALID_PARAMETER (87) -- measured on J414s on 2026-08-05, and visible
# in Vulkan-Loader's combine_manifest_directory_and_library_path().
#
# Set HONEYKRISP_ICD_LIBRARY_PATH to an absolute Windows path
# (C:\NTASI\...\bin\vulkan_asahi.dll) when the deployment root is known; the
# default keeps bin/ and icd/ siblings inside one relocatable bundle.  The
# substitution and the JSON escaping are done in Python, not sed, because a
# lone backslash in a JSON string is an escape sequence, so this file cannot
# be produced by naive text substitution without silently corrupting the path.
icd_library_path=${HONEYKRISP_ICD_LIBRARY_PATH:-'..\bin\vulkan_asahi.dll'}
python3 - "$port/asahi_icd.json.in" "$out/icd/asahi_icd.json" \
    "$icd_library_path" <<'PY'
import json
import sys

template_path, out_path, library_path = sys.argv[1:4]

if "/" in library_path:
    raise SystemExit(
        f"ICD library_path uses POSIX separators: {library_path!r}. "
        "The Vulkan loader only joins a relative library_path with the "
        "manifest's directory when it contains the platform DIRECTORY_SYMBOL, "
        "which is '\\' on Windows; a '/' path is handed to LoadLibrary "
        "verbatim and fails with ERROR_INVALID_PARAMETER (87).")
if "\\" not in library_path:
    raise SystemExit(
        f"ICD library_path is a bare filename: {library_path!r}. The loader "
        "would search the system library path instead of this bundle.")

template = open(template_path, encoding="utf-8").read()
rendered = template.replace(
    '"@ICD_LIBRARY_PATH@"', json.dumps(library_path))
if "@ICD_LIBRARY_PATH@" in rendered:
    raise SystemExit("asahi_icd.json.in has an unsubstituted placeholder")

# Parse what we are about to write, and check the round trip: this is the file
# the loader reads, so it has to be valid JSON whose decoded library_path is
# exactly the path we were asked for.
decoded = json.loads(rendered)["ICD"]["library_path"]
if decoded != library_path:
    raise SystemExit(
        f"ICD library_path did not survive JSON escaping: "
        f"{decoded!r} != {library_path!r}")

open(out_path, "w", encoding="utf-8").write(rendered)
PY

headers=$("$readobj" --file-headers --coff-exports "$out/bin/vulkan_asahi.dll")
[[ $headers == *"IMAGE_FILE_MACHINE_$pe_machine"* ]] || {
    print -u2 "vulkan_asahi.dll has the wrong PE machine"
    exit 3
}
export_count=$(print -r -- "$headers" | rg -c '^[[:space:]]+Name: ' || true)
[[ $export_count == 3 ]] || {
    print -u2 "vulkan_asahi.dll exports $export_count symbols; expected exactly three"
    exit 3
}
for symbol in vk_icdGetInstanceProcAddr vk_icdGetPhysicalDeviceProcAddr \
              vk_icdNegotiateLoaderICDInterfaceVersion; do
    print -r -- "$headers" | rg -q "^[[:space:]]+Name: $symbol$" || {
        print -u2 "missing ICD export: $symbol"
        exit 3
    }
done

# Load-safety audit.  The checks above all read directories the Windows
# loader never reaches if the image itself is malformed, which is how an ICD
# that failed LoadLibrary with ERROR_NOACCESS (998) once passed a green build.
# This validates the structures ntdll touches on the load path.  It is static,
# so it proves "not malformed", not "will load" -- see the script's header.
python3 "$port/verify-pe-loadable.py" "$out/bin/vulkan_asahi.dll" || {
    print -u2 "vulkan_asahi.dll failed the PE load-safety audit"
    exit 3
}

imports=$("$objdump" -p "$out/bin/vulkan_asahi.dll")
unexpected_imports=$(print -r -- "$imports" |
    sed -n 's/^[[:space:]]*DLL Name: //p' |
    rg -vi '^(api-ms-win-[a-z0-9.-]+\.dll|KERNEL32\.dll|USER32\.dll|GDI32\.dll)$' || true)
if [[ -n $unexpected_imports ]]; then
    print -u2 "vulkan_asahi.dll has imports outside the reviewed Windows system allowlist:"
    print -u2 -- "$unexpected_imports"
    exit 3
fi

# Libraries opened by name at run time never reach the import table. List every
# *.dll string outside the import/export directories and fail on one that is
# not in the script's approved list (each entry records its source line).
python3 -I "$port/verify-dll-name-strings.py" "$out/bin/vulkan_asahi.dll" \
    --json "$out/DLL-NAME-STRINGS.json" > "$out/DLL-NAME-STRINGS.txt" || {
    cat "$out/DLL-NAME-STRINGS.txt" >&2
    print -u2 "vulkan_asahi.dll names a DLL outside the import table that is not approved"
    exit 3
}

{
    print "Mesa base: $mesa_base ($mesa_base_name)"
    print "Mesa upstream pin: $mesa_pin"
    print "Mesa source HEAD: $actual_pin"
    print "Architecture: $target ($triple)"
    print "Winsys backend: $winsys"
    print "GPU diagnostics: $gpu_diag"
    print "Completion tracking (HK_WIN32_COMPLETION_TRACKING): $completion_tracking"
    print "MSAA attachment sample counts: 1,2,4"
    print "Patches: $patch_summary"
    if [[ -n $pinned_generated ]]; then
        print "Generated libagx/libpoly: pinned set $pinned_generated (SHA256SUMS $pinned_generated_sha256); mesa_clc, vtn_bindgen2 and asahi_clc not run (PINNED-GENERATED-PROOF.txt)"
    fi
    print "KMD UAPI source: drivers/AppleAgxGpu/cores/kmd-uapi-core"
    if [[ $winsys == d3dkmt ]]; then
        print "WDDM contract source: drivers/AppleAgxWddm/core"
    fi
    # -r: these two carry literal backslashes (\\.\AGXKMD, ..\bin\...), and
    # zsh's `print` would otherwise interpret \b and \v as escape sequences and
    # silently corrupt the record of what was built.
    print -r -- "Build kind: $build_kind"
    print -r -- "ICD library_path: $(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["ICD"]["library_path"])' "$out/icd/asahi_icd.json")"
} > "$out/BUILD-MANIFEST.txt"
(cd "$out" && shasum -a 256 \
    bin/vulkan_asahi.dll icd/asahi_icd.json \
    symbols/vulkan_asahi.unstripped.dll > SHA256SUMS.txt)

print "Honeykrisp Windows $target ($winsys) package built at $out"
cat "$out/BUILD-MANIFEST.txt"
cat "$out/SHA256SUMS.txt"
