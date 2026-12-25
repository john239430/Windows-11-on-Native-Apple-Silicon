#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for the J414s / J516c SD host controller miniport.
#
# No hardware is touched: no m1n1 proxy connection, no /dev/cu.usbmodem*, no
# PCI access.  The GL9755's sub-word read defect is REPRODUCED in a simulated
# controller so the fix is proven rather than asserted.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
driver_dir=$(CDPATH= cd -- "$here/.." && pwd)

core_out=$(mktemp -d "${TMPDIR:-/tmp}/apple-sdhost-tests.XXXXXX")
trap 'rm -rf "$core_out"' EXIT HUP INT TERM

build_and_run_core() {
    compiler=$1
    name=$2
    shift 2
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$driver_dir/AppleSdHostCore.c" "$here/AppleSdHostCoreTests.c" \
        -o "$core_out/$name"
    "$core_out/$name"
}

build_and_run_core "${CC:-cc}" sdhost-core
if command -v clang >/dev/null 2>&1; then
    build_and_run_core clang sdhost-core-sanitize -fsanitize=address,undefined
else
    echo "apple-sdhost: SKIP sanitizer pass (no clang)"
fi

"$here/run-dart-core-tests.sh"

# Portable regex/substring assertions using Python 3 so this suite runs under
# POSIX /bin/sh on macOS and Linux without requiring ripgrep (rg).
python3 - "$driver_dir" <<'PY'
import pathlib, re, sys

driver_dir = pathlib.Path(sys.argv[1])
sdhost_c = (driver_dir / "AppleSdHost.c").read_text(encoding="utf-8")
filter_c = (driver_dir / "AppleSdHostFilter.c").read_text(encoding="utf-8")
sdhost_inx = (driver_dir / "AppleSdHost.inx").read_text(encoding="utf-8")

def fail(msg: str) -> None:
    print(f"FAIL: {msg}", file=sys.stderr)
    sys.exit(1)

def must_match(text: str, pattern: str, msg: str, flags: int = re.S) -> None:
    if not re.search(pattern, text, flags):
        fail(msg)

def must_not_match(text: str, pattern: str, msg: str, flags: int = re.S) -> None:
    if re.search(pattern, text, flags):
        fail(msg)

# PnP cleanup must wait only for this driver's poll DPC.  A global DPC flush
# can block an SD restart behind an unrelated high-rate device indefinitely.
must_not_match(sdhost_c, r"KeFlushQueuedDpcs\s*\(", "AppleSdHost cleanup globally flushes DPCs")
for api in (
    "ExInitializeRundownProtection",
    "ExAcquireRundownProtection",
    "ExReleaseRundownProtection",
    "ExWaitForRundownProtectionRelease",
):
    if api not in sdhost_c:
        fail(f"AppleSdHost poll rundown is missing {api}")
for path in ("AppleSdHostQueueTelemetry", "AppleSdHostPollRoutine", "AppleSdHostRequestDpc"):
    must_match(
        sdhost_c,
        rf"static VOID {path}.*ExAcquireRundownProtection.*ExReleaseRundownProtection",
        f"{path} is not protected by per-slot rundown",
    )
print("AppleSdHost: DPC and telemetry paths use per-slot rundown")

# Driver Type B is advertised and therefore must be accepted.
must_match(
    sdhost_c,
    r"case SdSetDriverType:.*SdDriverTypeB.*STATUS_SUCCESS",
    "AppleSdHost advertises Driver Type B but does not accept it",
)
print("AppleSdHost: advertised Driver Type B is accepted")

# SdResetHw carries no ResetType payload and SDPORT ignores its return value.
must_match(
    sdhost_c,
    r"case SdResetHw:.*status = STATUS_SUCCESS;.*case SdResetHost:.*Parameters\.ResetType",
    "AppleSdHost treats advisory SdResetHw as a destructive reset",
)
print("AppleSdHost: advisory hardware reset preserves configured host state")

# Restart power cycle includes the SD discharge interval.
must_match(
    sdhost_c,
    r"AppleSdHostWritePowerControl\(Slot, 0u\);.*ntasi_sdhost_stall\(&Slot->Bus, 2000u\);.*sequence\.main_rail",
    "AppleSdHost power cycle does not hold the card rail off",
)
print("AppleSdHost: restart power cycle includes the SD discharge interval")

# GL9755 probe toggles PCI D3hot -> D0 with mandatory 10 ms waits.
must_match(
    sdhost_c,
    r"AppleSdHostResetPciFunction.*APPLE_SDHOST_PCI_PM_D3HOT.*SdPortWait\(10000u\);.*APPLE_SDHOST_PCI_PM_STATE_MASK.*SdPortWait\(10000u\);",
    "AppleSdHost is missing the GL9755 PCI PM reset sequence",
)
print("AppleSdHost: GL9755 probe performs the guarded PCI PM reset")

# Write-protect sampling waits for powered hardware.
must_match(
    sdhost_c,
    r"AppleSdHostGetWriteProtectState.*writeProtected = FALSE;.*CurrentPowerControl != 0u.*NTASI_SDHOST_STATE_WRITE_PROTECT",
    "AppleSdHost caches GL9755 write protect before card power",
)
print("AppleSdHost: write-protect sampling waits for powered hardware")

# Cleanup quiesces private paths without completing SDPORT-owned requests.
must_match(
    sdhost_c,
    r"static VOID AppleSdHostCleanup.*slot->Stopping = TRUE;.*slot->CurrentRequest = NULL;.*ExWaitForRundownProtectionRelease",
    "AppleSdHost cleanup does not quiesce its private request path",
)
must_not_match(
    sdhost_c,
    r"static VOID AppleSdHostCleanup.*SdPortCompleteRequest",
    "AppleSdHost cleanup completes an SDPORT-owned request",
)
print("AppleSdHost: cleanup leaves intrusive request teardown to SDPORT")

# Resource filter drains asynchronous IRPs before unload and uses stable image path.
must_match(
    filter_c,
    r"IRP_MN_REMOVE_DEVICE.*IoCallDriver.*IoReleaseRemoveLockAndWait.*IoDetachDevice.*IoDeleteDevice",
    "AppleSdHostFilter does not forward, drain, detach and delete in order",
)
must_match(
    filter_c,
    r"AppleSdHostFilterForwardLocked.*IoSetCompletionRoutine.*AppleSdHostFilterForwardCompletion",
    "AppleSdHostFilter releases asynchronous IRPs before completion",
)
must_match(
    filter_c,
    r"AppleSdHostFilterForwardCompletion.*IoReleaseRemoveLock",
    "AppleSdHostFilter releases asynchronous IRPs before completion",
)
if "AppleSdHostFilter_CopyFiles = 12" not in sdhost_inx or r"ServiceBinary = %12%\AppleSdHostFilter.sys" not in sdhost_inx:
    fail("AppleSdHostFilter does not use a stable service image path")
print("AppleSdHost: resource filter drains asynchronous IRPs before unload")
print("AppleSdHost: resource filter unload and stable-image contracts hold")

# Telemetry work is closed and drained on cleanup.
must_match(
    sdhost_c,
    r"TelemetryStopping.*AppleSdHostQueueTelemetry.*TelemetryStopping.*ExAcquireRundownProtection",
    "telemetry work can outlive SD miniport cleanup",
)
must_match(
    sdhost_c,
    r"TelemetryStopping, 1.*ExWaitForRundownProtectionRelease.*IoFreeWorkItem",
    "telemetry work can outlive SD miniport cleanup",
)
print("AppleSdHost: telemetry work is closed and drained on cleanup")

# DMA is advertised only behind proven dart-apcie1 bypass.
must_match(
    sdhost_c,
    r"slot->DmaEnabled = \(slot->DartBypassEnabled &&.*slot->Caps\.adma2 &&.*slot->Caps\.address_64bit\)",
    "AppleSdHost enables DMA without proving dart-apcie1 bypass",
)
must_match(
    sdhost_c,
    r"if \(slot->DmaEnabled\).*ScatterGatherDma = 1u;.*Address64Bit = 1u;.*\} else \{.*DmaDescriptorSize = 0u;.*PioTransferMaxThreshold = MAXULONG;.*ScatterGatherDma = 0u;.*Address64Bit = 0u",
    "AppleSdHost has no PIO-only path when dart-apcie1 is not in bypass",
)
print("AppleSdHost: DMA is advertised only behind proven dart-apcie1 bypass")

must_match(
    sdhost_c,
    r"AppleSdHostProbeDart.*MmMapIoSpaceEx.*PAGE_READONLY.*ntasi_sd_dart_probe.*MmUnmapIoSpace",
    "AppleSdHost DART capability probe is not transient and read-only",
)
must_match(
    sdhost_c,
    r"AppleSdHostProbeDart\(slot\);.*AppleSdHostEnableDartBypass\(slot",
    "AppleSdHost writes DART state before its hardware probe",
)
must_match(
    sdhost_c,
    r"static VOID AppleSdHostEnableDartBypass.*Slot->DartProbeStatus != NTASI_SD_DART_OK.*return;.*PARAMS4_FULL_BYPASS.*return;.*AppleSdHostSetBusMaster\(Miniport, FALSE.*ntasi_sd_dart_enable_bypass",
    "AppleSdHost DART bypass is not fail-closed behind probe and bus master",
)
must_match(
    sdhost_c,
    r"ntasi_sd_dart_enable_bypass.*AppleSdHostSetBusMaster\(Miniport, TRUE",
    "AppleSdHost leaves PCI bus mastering disabled after the DART transition",
)
must_match(
    sdhost_c,
    r"ExWaitForRundownProtectionRelease.*AppleSdHostDisableDartBypass",
    "AppleSdHost leaves dart-apcie1 in bypass after cleanup",
)
print("AppleSdHost: DART bypass is probe-gated, bus-master-safe and undone on cleanup")

# High Speed is gated on a read-back PLL transition.
must_match(
    sdhost_c,
    r"Supported\.HighSpeed =.*slot->HighSpeedEnabled && slot->Caps\.high_speed",
    "AppleSdHost advertises High Speed without its PLL transition",
)
must_match(
    sdhost_c,
    r"case SdBusSpeedSDR25:.*!Slot->Caps\.high_speed \|\| !Slot->HighSpeedEnabled.*STATUS_NOT_SUPPORTED",
    "AppleSdHost sets High Speed Enable without its PLL transition",
)
must_match(
    sdhost_c,
    r"static VOID AppleSdHostProgramHighSpeedPll.*GLI_WRITE_PROTECT,.*plan\.write_protect_unlocked.*readback == plan\.pll_final.*GLI_WRITE_PROTECT,.*plan\.write_protect_locked",
    "AppleSdHost can leave the GL9755 vendor write protect unlocked",
)
print("AppleSdHost: High Speed is gated on a read-back PLL transition")

# SDPORT command authorization tables are installed.
must_match(
    sdhost_inx,
    r'"SdCmdFlags",1,.*0A,19.*25,01',
    "AppleSdHost does not publish SDPORT command authorization tables",
)
must_match(
    sdhost_inx,
    r'"SdAppCmdFlags",1,.*06,01.*33,01',
    "AppleSdHost does not publish SDPORT command authorization tables",
)
print("AppleSdHost: SDPORT command authorization tables are installed")

# PIO continuation does not overwrite failure telemetry.
must_match(
    sdhost_c,
    r"!NT_SUCCESS\(Result\).*Result != STATUS_MORE_PROCESSING_REQUIRED",
    "AppleSdHost records the normal PIO continuation as a failure",
)
print("AppleSdHost: PIO continuation does not overwrite failure telemetry")

# Immediate bounded polling preserves multi-block PIO.
must_match(
    sdhost_c,
    r"KeSetTimerEx.*KeInsertQueueDpc\(&Slot->PollKickDpc.*APPLE_SDHOST_FAST_POLL_COUNT.*SdPortWait\(APPLE_SDHOST_FAST_POLL_US\)",
    "AppleSdHost PIO still depends on the periodic timer cadence",
)
if "MaximumBlockCount = 0xFFFFu" not in sdhost_c or "Supported.AutoCmd12 = 1" not in sdhost_c:
    fail("AppleSdHost does not advertise multi-block PIO")
print("AppleSdHost: immediate bounded polling preserves multi-block PIO")

# ADMA2 StartTransfer phase completes immediately (data already moved in CommandWithTransfer).
must_match(
    sdhost_c,
    r"case SdRequestTypeStartTransfer:.*SdTransferMethodSgDma.*SdPortCompleteRequest\(Request, STATUS_SUCCESS\);.*return STATUS_SUCCESS;",
    "AppleSdHost rejects SDPORT's ADMA2 StartTransfer phase",
)
print("AppleSdHost: ADMA2 StartTransfer phase completes immediately")

# PIO keeps every dword access on the fixed data port.
must_not_match(
    sdhost_c,
    r"SdPort(Read|Write)RegisterBufferUlong\([^;]*,\s*words\s*\)",
    "AppleSdHost PIO walks past the fixed SDHCI data port",
)
if sdhost_c.count("&wordBuffer[index], 1u)") != 2:
    fail("AppleSdHost PIO does not access the fixed FIFO one dword at a time")
print("AppleSdHost: PIO keeps every dword access on the fixed data port")
PY

# The access-width contract against the built ARM64 image, when one exists.
image="${APPLE_SDHOST_IMAGE:-$driver_dir/../../build/apple-sdhost/AppleSdHost.sys}"
if [ -f "$image" ]; then
    python3 "$driver_dir/check-access-width.py" "$image"

    probe="$core_out/mutated.sys"
    python3 - "$image" "$probe" <<'PY'
import sys
data = bytearray(open(sys.argv[1], "rb").read())
old = b"SdPortReadRegisterUlong\x00"
new = b"SdPortReadRegisterUshort"
index = data.find(old)
if index < 0:
    raise SystemExit("could not find the import name to mutate")
data[index:index + len(new)] = new
open(sys.argv[2], "wb").write(bytes(data))
PY
    if python3 "$driver_dir/check-access-width.py" "$probe" >/dev/null 2>&1; then
        echo "FAIL: check-access-width.py accepted an image with extra sub-word reads" >&2
        exit 1
    fi
    echo "apple-sdhost: access-width checker rejects a sub-word regression"
else
    echo "apple-sdhost: SKIP image check (build with drivers/AppleSdHost/build-macos.sh)"
fi

echo "AppleSdHost host tests: PASS"
