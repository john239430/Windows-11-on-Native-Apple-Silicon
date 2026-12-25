#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Cross-build AppleAgxWddm.sys (WDDM render miniport, ARM64) from macOS.
#
# Same toolchain shape as drivers/AppleDisplay/build-macos.sh, because both are
# WDM-class display miniports linking displib.lib rather than KMDF drivers:
#   clang-cl --target=aarch64-pc-windows-msvc  +  lld-link /driver
#
# What this proves and what it does not:
#   PROVES  -- the DRIVER_INITIALIZATION_DATA table populates against the
#              pinned WDK's real struct, every DDI prototype matches, and the
#              cap structures have the fields this driver assigns.
#   DOES NOT PROVE -- anything about the current runtime behaviour. Loading,
#              hardware start, paging, submission and completion still need a
#              target boot using the exact artifact produced here.

set -euo pipefail

driver_dir=${0:A:h}
project_dir=${driver_dir:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:-${ASI_ASAHI_WORKSPACE:-}}
out=${OUT_DIR:-${BUILD_ROOT:-$project_dir/build}/apple-agx-wddm}

if [[ -n ${WDK_ROOT:-} ]]; then
    wdk=$WDK_ROOT
elif [[ -n $asahi_root ]]; then
    wdk=$asahi_root/build/deps/wdk-arm64-26100.6584/package/c
else
    print -u2 "error: set WDK_ROOT (or AURORA_ASAHI_WORKSPACE)"
    exit 1
fi
if [[ -n ${SDK_ROOT:-} ]]; then
    sdk=$SDK_ROOT
elif [[ -n $asahi_root ]]; then
    sdk=$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c
else
    print -u2 "error: set SDK_ROOT (or AURORA_ASAHI_WORKSPACE)"
    exit 1
fi
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64
if [[ -n ${SDK_LIB_ROOT:-} ]]; then
    sdk_lib=$SDK_LIB_ROOT
elif [[ -n $asahi_root ]]; then
    sdk_lib=$asahi_root/build/deps/windows-sdk-cpp-arm64-26100.6584/package/c
else
    sdk_lib=$sdk
fi

CLANG_CL=${CLANG_CL:-$([[ -x /opt/homebrew/opt/llvm/bin/clang-cl ]] && echo /opt/homebrew/opt/llvm/bin/clang-cl || command -v clang-cl || echo /opt/homebrew/opt/llvm/bin/clang-cl)}
LINKER=${LINKER:-$([[ -x /opt/homebrew/bin/lld-link ]] && echo /opt/homebrew/bin/lld-link || command -v lld-link || echo /opt/homebrew/bin/lld-link)}
LLVM_READOBJ=${LLVM_READOBJ:-$([[ -x /opt/homebrew/opt/llvm/bin/llvm-readobj ]] && echo /opt/homebrew/opt/llvm/bin/llvm-readobj || command -v llvm-readobj || echo /opt/homebrew/opt/llvm/bin/llvm-readobj)}
LLVM_OBJDUMP=${LLVM_OBJDUMP:-$([[ -x /opt/homebrew/opt/llvm/bin/llvm-objdump ]] && echo /opt/homebrew/opt/llvm/bin/llvm-objdump || command -v llvm-objdump || echo /opt/homebrew/opt/llvm/bin/llvm-objdump)}

for tool in "$CLANG_CL" "$LINKER" "$LLVM_OBJDUMP"; do
    if [[ ! -x $tool ]]; then
        print -u2 "error: $tool not found; install Homebrew LLVM"
        exit 1
    fi
done
if [[ ! -d $wdk_include ]]; then
    print -u2 "error: WDK headers not at $wdk_include (set WDK_ROOT or AURORA_ASAHI_WORKSPACE)"
    exit 1
fi

rm -rf "$out"
mkdir -p "$out/shim"

# clang-cl rejects the MSVC token paste in the WDK's wdm.h. Every kernel driver
# in this repo applies the same one-line shim.
sed 's/&##_variable/\&_variable/g' "$wdk_include/km/wdm.h" > "$out/shim/wdm.h"

cflags=(
    --target=aarch64-pc-windows-msvc
    # This is the production miniport. CPU-virtual paging can translate
    # thousands of logical PTEs in one VidMm callback; clang-cl's implicit
    # /Od turns the bounded ledger walks into multi-minute kernel stalls.
    /c /std:c11 /O2 /W4 /WX /kernel /GS /guard:cf /Zl
    /DAPPLE_DISPLAY_DIRECT_SESSION=1 /DAPPLE_DISPLAY_DIRECT_BURST=0
    # Windows may enable strict alignment checking in kernel threads.  The
    # portable AGX serializers intentionally operate on packed firmware ABI
    # records, so prohibit Clang from widening byte/word accesses into an
    # unaligned X/D/Q load or store anywhere in the miniport.
    /clang:-mstrict-align
    /I "$out/shim"
    /I "$wdk_include/km/crt"
    /I "$wdk_include/km"
    /I "$wdk_include/shared"
    /I "$sdk_include/shared"
    /I "$sdk_include/ucrt"
    /I "$driver_dir/core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-uat-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-resource-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-carveout-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/apple-pmgr-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-rtkit-transport-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-initdata-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-dsd-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-hwdata-iomap-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-time-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-bo-backing-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/agx-recovery-core"
    /I "$project_dir/drivers/AppleAgxGpu/cores/kmd-uapi-core"
    /I "$project_dir/drivers/AppleAgxGpu/src/portable"
    /I "$project_dir/drivers/AppleRtkit"
    /I "$project_dir/drivers/AppleDart"
    /I "$project_dir/drivers/AppleDcp"
    /I "$project_dir/drivers/AppleDisplay"
    /I "$driver_dir/km"
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    # HVCI. NOTE: this define is INERT on its own -- it only remaps the legacy
    # ExAllocatePoolWithTag family, and only once
    # ExInitializeDriverRuntime(DrvRtPoolNxOptIn) has run, which DriverEntry
    # does. Defining it without that call is protection that reads as present
    # and provides none; task #12 caught exactly that here.
    #
    # It covers allocations inside WDK header inlines we do not control. Our
    # own call sites use ExAllocatePool2 and MmMapIoSpaceEx; the kernel-safety
    # lint rejects regressions to executable or legacy APIs.
    /DPOOL_NX_OPTIN=1
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
    # Same suppression set drivers/AppleDisplay/build-macos.sh:41-47 uses.
    # Every one of these fires inside WDK headers, not in our code.
    /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
    /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
    /clang:-Wno-unused-command-line-argument)
# Load-regression bisect switches (see agxw_contract.h / the dcpep runtime
# header).  Example: AGXW_EXTRA_DEFINES="/DAGXW_ENABLE_IOMFB_CLIENT=0" builds
# the image without the IOMFB hang-fix delta.  Empty by default.
if [[ -n ${AGXW_EXTRA_DEFINES:-} ]]; then
    cflags+=(${=AGXW_EXTRA_DEFINES})
fi


sources=(
    "$driver_dir/km/AppleAgxWddm.c"
    "$driver_dir/km/AppleAgxWddmCaps.c"
    "$driver_dir/km/AppleAgxWddmCompletion.c"
    "$driver_dir/km/AppleAgxWddmContext.c"
    "$driver_dir/km/AppleAgxWddmDevice.c"
    "$driver_dir/km/AppleAgxWddmDisplay.c"
    "$driver_dir/km/AppleAgxWddmDirectBinding.c"
    "$driver_dir/km/AppleAgxWddmEscape.c"
    "$driver_dir/km/AppleAgxWddmFirmware.c"
    "$driver_dir/km/AppleAgxWddmUnifiedGpu.c"
    "$driver_dir/km/AppleAgxWddmUnified.c"
    "$driver_dir/core/agxw_unified_resources.c"
    "$driver_dir/core/agxw_unified_admission.c"
    "$driver_dir/core/agxw_unified_noprod.c"
    "$driver_dir/core/agxw_unified_cadence.c"
    "$driver_dir/km/AppleAgxWddmUnifiedRender.c"
    "$driver_dir/km/AppleAgxWddmHardware.c"
    "$driver_dir/km/AppleAgxWddmHwSched.c"
    "$driver_dir/km/AppleAgxWddmMemory.c"
    "$driver_dir/km/AppleAgxWddmMemoryPool.c"
    "$driver_dir/km/AppleAgxWddmMemoryCdd.c"
    "$driver_dir/km/AppleAgxWddmPaging.c"
    "$driver_dir/km/AppleAgxWddmPagingTwins.c"
    "$driver_dir/km/AppleAgxWddmProcess.c"
    "$driver_dir/km/AppleAgxWddmProbe.c"
    "$driver_dir/km/AppleAgxWddmProfile.c"
    "$driver_dir/km/AppleAgxWddmJ715.c"
    "$driver_dir/km/AppleAgxWddmJ715Gpu.c"
    "$driver_dir/g16/agx16_initdata.c"
    "$driver_dir/g16/agx16_session.c"
    "$driver_dir/g16/agx16_rtkit.c"
    "$driver_dir/g16/agx16_render.c"
    "$driver_dir/g16/agx16_graph_compute.c"
    "$driver_dir/km/AppleAgxWddmQueue.c"
    "$driver_dir/km/AppleAgxWddmRecovery.c"
    "$driver_dir/km/AppleAgxWddmRender.c"
    "$driver_dir/km/AppleAgxWddmRtkit.c"
    "$driver_dir/km/AppleAgxWddmSubmit.c"
    "$driver_dir/km/AppleAgxWddmSubmitSync.c"
    "$driver_dir/km/AppleAgxWddmUat.c"
    "$driver_dir/core/agxw_barrier_elision.c"
    "$driver_dir/core/agxw_backing_pool.c"
    "$driver_dir/core/agxw_contract.c"
    "$driver_dir/core/agxw_completion.c"
    "$driver_dir/core/agxw_clock.c"
    "$driver_dir/core/agxw_cdd_copy.c"
    "$driver_dir/core/agxw_dma_copy.c"
    "$driver_dir/core/agxw_context.c"
    "$driver_dir/core/agxw_context0.c"
    "$driver_dir/core/agxw_direct_binding.c"
    "$driver_dir/core/agxw_firmware.c"
    "$driver_dir/core/agxw_hardware.c"
    "$driver_dir/core/agxw_history.c"
    "$driver_dir/core/agxw_lifecycle.c"
    "$driver_dir/core/agxw_kernel_uat.c"
    "$driver_dir/core/agxw_agx3_graph.c"
    "$driver_dir/core/agxw_agx3_boot.c"
    "$driver_dir/core/agxw_g15_boot.c"
    "$driver_dir/core/agxw_g16_boot.c"
    "$driver_dir/core/agxw_g14_v27_2_boot.c"
    "$driver_dir/core/agxw_g18_uma.c"
    "$driver_dir/core/agxw_g18_compute.c"
    "$driver_dir/core/agxw_g18_render.c"
    "$driver_dir/core/agxw_g18_boot.c"
    "$driver_dir/core/agxw_g16x_boot.c"
    "$driver_dir/core/agxw_agx3_render.c"
    "$driver_dir/core/agxw_agx3_sksm.c"
    "$driver_dir/core/agxw_agx3_bundle.c"
    "$driver_dir/core/agxw_agx3_job.c"
    "$driver_dir/core/agxw_g15_job.c"
    "$driver_dir/core/agxw_g16_job.c"
    "$driver_dir/core/agxw_g14_v27_2_job.c"
    "$driver_dir/core/agxw_g18_job.c"
    "$driver_dir/core/agxw_g16x_job.c"
    "$driver_dir/core/agxw_agx3_mc.c"
    "$driver_dir/core/agxw_agx3_translate.c"
    "$driver_dir/core/agxw_agx3_compute.c"
    "$driver_dir/core/agxw_agx3_refusal.c"
    "$driver_dir/core/agxw_agx3_params.c"
    "$driver_dir/core/agxw_agx3_pmc.c"
    "$driver_dir/core/agxw_kernel_policy.c"
    "$driver_dir/core/agxw_memory.c"
    "$driver_dir/core/agxw_paging.c"
    "$driver_dir/core/agxw_queue.c"
    "$driver_dir/core/agxw_render.c"
    "$driver_dir/core/agxw_resources.c"
    "$driver_dir/core/agxw_scanout.c"
    "$driver_dir/core/agxw_startmode.c"
    "$driver_dir/core/agxw_submit.c"
    "$driver_dir/core/agxw_submit_resolution.c"
    "$driver_dir/core/agxw_tdr_policy.c"
    "$driver_dir/core/agxw_uat_backend.c"
    "$driver_dir/core/agxw_vm.c"
    "$driver_dir/core/agxw_profile.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-bo-backing-core/agx_bo_backing.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-recovery-core/agx_recovery.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-uat-core/agx_uat.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-resource-core/agx_resource.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-carveout-core/agx_carveout.c"
    "$project_dir/drivers/AppleAgxGpu/cores/apple-pmgr-core/apple_pmgr.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-rtkit-transport-core/agx_rtkit_transport.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-initdata-core/agx_initdata.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-dsd-core/agx_dsd.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-hwdata-iomap-core/agx_hwdata_iomap.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_heap.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_heap_set.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_queue.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_queue_backing.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_buffer_backing.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_buffer_growth.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_buffer_slot.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_queue_tpc.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_event_backing.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_owner.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_event_drain.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_event_completion.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_submit_plan.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_memory.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_bindings.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_materialize.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_ring.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_submission_ring_publish.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_channel_publish.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_notifier_threshold.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_transport_commit.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_publication_coordinator.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_vm_heap.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_compute_work.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_render_work.c"
    "$project_dir/drivers/AppleAgxGpu/cores/agx-time-core/agx_time.c"
    "$project_dir/drivers/AppleAgxGpu/src/portable/agxkmd_t6020_params.c"
    "$project_dir/drivers/AppleDart/AppleDartCore.c"
    "$project_dir/drivers/AppleDart/AppleDartHandoffCore.c"
    "$project_dir/drivers/AppleDart/AppleDartInheritedLookupCore.c"
    "$project_dir/drivers/AppleDart/AppleDartT8110HandoffMmioCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpRtkitTransportCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpAfkTransportCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpIbootCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpIbootPolicyCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpIbootRuntimeCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpServiceCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpDcpepCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpDcpepRuntimeCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpIomfbCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayDartPlatform.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayDcpPlatform.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayDcpResourceCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayRtkitPlatform.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayBrightnessCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayCursorCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayIomfbModeCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayModeCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayEdidCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayPresentCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayScanoutMapCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayScanoutStateCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplaySwapCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayTransactionCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayIsrCore.c"
    "$project_dir/drivers/AppleDart/AppleDartX1n1Core.c"
    "$project_dir/drivers/AppleDart/AppleDartX1n1Platform.c"
    "$project_dir/drivers/AppleDcp/AppleDcpIomfbV27Core.c"
    "$project_dir/drivers/AppleDcp/AppleDcpIomfbV26Core.c"
    "$project_dir/drivers/AppleDcp/AppleDcpIomfbV26ClientCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpSystemV26Core.c"
    "$project_dir/drivers/AppleRtkit/AppleAfkCore.c"
    "$project_dir/drivers/AppleRtkit/AppleAfkRuntimeCore.c"
    "$project_dir/drivers/AppleRtkit/AppleAscCore.c"
    "$project_dir/drivers/AppleRtkit/AppleRtkitCore.c"
    "$project_dir/drivers/AppleRtkit/AppleRtkitRuntimeCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayDirectCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayDirectPlatform.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayDirectSessionCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayDirectScanoutCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayDirectSessionPlatform.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayDirectDmmCore.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplay.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayAsync.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayInterfaces.c"
)

objs=()
for src in $sources; do
    obj="$out/${src:t:r}.obj"
    print "  CC  ${src:t}"
    extra_flags=()
    if [[ $src == "$project_dir/drivers/AppleDisplay/AppleDisplay.c" ||
          $src == "$project_dir/drivers/AppleDisplay/AppleDisplayAsync.c" ||
          $src == "$project_dir/drivers/AppleDisplay/AppleDisplayInterfaces.c" ]]; then
        # Standalone-only AddDevice/DriverEntry callbacks are deliberately
        # unreachable in library mode; the full miniport owns those outer
        # lifecycle boundaries.
        extra_flags=(/DAPPLE_DISPLAY_EMBEDDED_LIBRARY=1
                     /clang:-Wno-unused-function)
    fi
    # J715 (M4): the agx16 G16G core (g16/, our MIT copy, written for /W3) and
    # the KMD file that runs it, which needs the core's headers.
    if [[ $src == "$driver_dir/km/AppleAgxWddmJ715Gpu.c" ||
          $src == "$driver_dir/core/agxw_g16_job.c" ]]; then
        extra_flags=(/I "$driver_dir/g16")
    fi
    if [[ $src == "$driver_dir"/g16/*.c ]]; then
        extra_flags=(/I "$driver_dir/g16" /W3 /WX-)
    fi
    "$CLANG_CL" $cflags $extra_flags /Fo"$obj" -- "$src"
    objs+=("$obj")
done

# Cmdstream firmware records are packed, and their u64 fields legitimately
# begin at offsets such as 0x04, 0x3c, and 0x6d.  Windows enables alignment
# checking for kernel code: a compiler-folded STR/STUR xN at one of those
# offsets raises STATUS_DATATYPE_MISALIGNMENT even though Apple ARM64 hardware
# itself supports unaligned accesses.  Inspect every object that owns the
# bytewise LE writer and reject any 64-bit store whose encoded displacement is
# not naturally aligned.  Also pin the exact scene builder that faulted in
# .293: packed-scene zeroing must not contain any compiler-generated SIMD
# store, regardless of displacement.
python3 - "$LLVM_OBJDUMP" "$out" <<'PY'
import re
import subprocess
import sys

objdump, out = sys.argv[1:]
objects = (
    "agx_cmdstream.obj",
    "agx_compute_work.obj",
    "agx_render_work.obj",
    "agx_buffer_backing.obj",
    "agx_queue_backing.obj",
    "agx_notifier_threshold.obj",
    "agx_submission_materialize.obj",
)
single = re.compile(
    r"\b(?:str|stur)\s+(?:x(?:[0-9]+|zr)|d[0-9]+),\s*"
    r"\[[^\]]+?,\s*#(-?(?:0x[0-9a-fA-F]+|[0-9]+))\]"
)
pair = re.compile(
    r"\bstp\s+(?:x(?:[0-9]+|zr)|d[0-9]+),\s*"
    r"(?:x(?:[0-9]+|zr)|d[0-9]+),\s*"
    r"\[[^\]]+?,\s*#(-?(?:0x[0-9a-fA-F]+|[0-9]+))\]"
)
unaligned_simd = re.compile(r"\bstur\s+q[0-9]+")
violations = []
for obj in objects:
    text = subprocess.check_output(
        [objdump, "-d", f"{out}/{obj}"], text=True
    )
    for line in text.splitlines():
        match = single.search(line) or pair.search(line)
        if match is not None and int(match.group(1), 0) % 8 != 0:
            violations.append(f"{obj}: {line.strip()}")
        if unaligned_simd.search(line) is not None:
            violations.append(f"{obj}: {line.strip()}")
    if obj == "agx_submission_materialize.obj":
        in_scene = False
        for line in text.splitlines():
            symbol = re.search(r"<([^>]+)>:$", line)
            if symbol is not None:
                in_scene = symbol.group(1) == "scene_build"
                continue
            if (in_scene and "[sp" not in line and
                    re.search(r"\b(?:str|stur|stp)\s+q[0-9]+", line)):
                violations.append(f"{obj}: scene_build: {line.strip()}")
if violations:
    sys.exit(
        "error: cmdstream ARM64 object contains alignment-faulting packed "
        "wide store:\n" + "\n".join(violations)
    )
print(
    "packed-u64-store-codegen: OK "
    f"({len(objects)} ARM64 cmdstream objects)"
)
PY

# DxgkDdiCreateContext enters the queue backend through a deep dxgkrnl stack.
# Pin the compiled user-queue frame, not merely its source spelling: an
# innocent-looking local aggregate previously produced a 0x850-byte frame and
# live ARM64 PANIC_STACK_SWITCH.  The transient graph workspace is nonpaged,
# so AgxwQueueCreate itself must stay at or below 0x200 bytes.
python3 - "$LLVM_OBJDUMP" "$out/AppleAgxWddmQueue.obj" <<'PY'
import re
import subprocess
import sys

objdump, obj = sys.argv[1:]
text = subprocess.check_output([objdump, "-d", obj], text=True)
match = re.search(
    r"<AgxwQueueCreate>:(.*?)(?=\n[0-9a-fA-F]+ <|\Z)", text, re.S
)
if match is None:
    sys.exit("error: AgxwQueueCreate missing from ARM64 object")
amounts = [
    int(value, 0)
    for value in re.findall(
        r"\bsub\s+sp,\s*sp,\s*#(0x[0-9a-fA-F]+|[0-9]+)",
        match.group(1),
    )
]
if not amounts:
    sys.exit("error: AgxwQueueCreate stack frame is not inspectable")
frame = sum(amounts)
if frame > 0x200:
    sys.exit(
        f"error: AgxwQueueCreate ARM64 frame 0x{frame:x} exceeds 0x200"
    )
print(f"queue-create-stack: OK (ARM64 frame 0x{frame:x})")
PY

# TDR runs on dxgkrnl recovery stacks while normal GPU work is wedged.  Pin
# every in-place boundary frame from the compiled ARM64 objects so generated
# layout aggregates or later diagnostics cannot silently consume ~1 KiB at
# the worst possible point.  Count both explicit `sub sp` allocations and
# ARM64 pre-indexed register-save allocations.
python3 - "$LLVM_OBJDUMP" "$out" <<'PY'
import re
import subprocess
import sys

objdump, out = sys.argv[1:]
gates = (
    ("AppleAgxWddm.obj", "AgxwInPlaceTdrHaltedBoundary", 0x200),
    ("AppleAgxWddmRecovery.obj", "AgxwRecoveryHaltResume", 0x200),
    (
        "AppleAgxWddmCompletion.obj",
        "AgxwCompletionDiscardEventTailAfterFirmwareHaltLocked",
        0x200,
    ),
    (
        "AppleAgxWddmCompletion.obj",
        "AgxwCompletionAbandonAfterDmaStopLocked",
        0x200,
    ),
    (
        "AppleAgxWddmQueue.obj",
        "AgxwQueuePrepareInPlaceFirmwareEpochLocked",
        0x200,
    ),
    (
        "AppleAgxWddmQueue.obj",
        "AgxwQueuePublishInPlaceFirmwareEpochLocked",
        0x200,
    ),
)
frames = []
objects = {}
for obj, function, limit in gates:
    if obj not in objects:
        objects[obj] = subprocess.check_output(
            [objdump, "-d", f"{out}/{obj}"], text=True
        )
    match = re.search(
        rf"<{re.escape(function)}>:(.*?)(?=\n[0-9a-fA-F]+ <|\Z)",
        objects[obj],
        re.S,
    )
    if match is None:
        sys.exit(f"error: {function} missing from ARM64 object")
    body = match.group(1)
    frame = sum(
        int(value, 0)
        for value in re.findall(
            r"\bsub\s+sp,\s*sp,\s*#(0x[0-9a-fA-F]+|[0-9]+)",
            body,
        )
    )
    frame += sum(
        int(value, 0)
        for value in re.findall(
            r"\[sp,\s*#-(0x[0-9a-fA-F]+|[0-9]+)\]!", body
        )
    )
    if frame > limit:
        sys.exit(
            f"error: {function} ARM64 frame 0x{frame:x} "
            f"exceeds 0x{limit:x}"
        )
    frames.append(f"{function}=0x{frame:x}")
print("tdr-recovery-stack: OK (" + ", ".join(frames) + ")")
PY

print "  LD  AppleAgxWddm.sys"
"$LINKER" /driver /machine:arm64 /subsystem:native,10.0 /guard:cf \
    /nodefaultlib /tsaware:no /entry:DriverEntry \
    /libpath:"$wdk_lib" \
    /out:"$out/AppleAgxWddm.sys" \
    /map:"$out/AppleAgxWddm.map" \
    $objs \
    displib.lib ntoskrnl.lib hal.lib libcntpr.lib bufferoverflowfastfailk.lib

# Gate the final linked image, including LTO/codegen effects and direct calls
# across object boundaries. Windows ARM64 kernel stacks are finite and dxgkrnl
# enters several DDIs through deep system call chains; keep every KMD frame to
# 4 KiB and every statically resolvable in-driver chain to 8 KiB.
python3 "$driver_dir/tests/check-linked-kernel-stack.py" \
    --sys "$out/AppleAgxWddm.sys" \
    --map "$out/AppleAgxWddm.map" \
    --readobj "$LLVM_READOBJ" \
    --objdump "$LLVM_OBJDUMP" \
    --frame-limit 0x1000 --chain-limit 0x2000 \
    --bounded-self-recursion skip_value=17 \
    --bounded-self-recursion h17g_skip_value=9 \
    --bounded-self-recursion crashlog_walk_container=4

# Acceptance gates, in the house style: assert the properties that matter
# rather than trusting the link succeeded.
if ! "$LLVM_READOBJ" --file-headers "$out/AppleAgxWddm.sys" | grep -q 'IMAGE_FILE_MACHINE_ARM64'; then
    print -u2 "error: output is not an ARM64 PE"
    exit 1
fi
# A WDDM miniport does not IMPORT dxgkrnl: displib.lib is a self-contained shim
# that loads it at runtime (DlpLoadDxgkrnl -> \Device\DxgKrnl, the DXGKrnl
# service key). Proving those UTF-16 strings are present is how we know
# DxgkInitialize actually linked rather than being dead-stripped.
# macOS `strings` has no -el, so read the bytes directly, as
# drivers/AppleDisplay/build-macos.sh:134 does.
python3 - "$out/AppleAgxWddm.sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
for needle in ("\\Device\\DxgKrnl", "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\DXGKrnl"):
    if data.find(needle.encode("utf-16-le")) < 0:
        sys.exit(f"error: displib.lib did not link (missing {needle})")
PY

# INF: resolve the architecture stamp and prove nothing is left unresolved.
# An INF that still contains $TOKEN$ installs as a literal and fails in ways
# that look like a driver bug rather than a packaging one.
sed -e 's/\$ARCH\$/arm64/g' "$driver_dir/AppleAgxWddm.inx" > "$out/AppleAgxWddm.inf"
if grep -qE '\$[A-Za-z][A-Za-z0-9_]*\$' "$out/AppleAgxWddm.inf"; then
    print -u2 "AppleAgxWddm.inf contains unresolved stamp variables"
    grep -nE '\$[A-Za-z][A-Za-z0-9_]*\$' "$out/AppleAgxWddm.inf" >&2
    exit 1
fi
cp "$driver_dir/asahi_d3dkmt_icd.json" "$out/asahi_d3dkmt_icd.json"

(cd "$out" && shasum -a 256 AppleAgxWddm.sys AppleAgxWddm.inf asahi_d3dkmt_icd.json > SHA256SUMS.txt)

print "built $out/AppleAgxWddm.sys"
print "built $out/AppleAgxWddm.inf"
