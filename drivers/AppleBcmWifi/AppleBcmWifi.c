/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifi.h"
#include "../AppleWifiCommon/WifiCountryWin.h"
#include "../../common/adt/AppleAdtCore.h"

#include <intrin.h>
#include <string.h>

/*
 * KdPrintEx itself is a macro that expands to nothing when DBG is not
 * defined (see km/wdm.h: `#if DBG ... #define KdPrintEx(_x_) DbgPrintEx _x_
 * #else #define KdPrintEx(_x_) #endif`), and this driver's macOS
 * cross-build (tools/driver build bcm-wifi) does not define DBG --
 * unlike the sibling AppleBcmBluetooth build, which passes /DDBG=1. Calling
 * the DBG-gated wrapper here would make every WIFI_LOG call silently
 * compile to nothing in that configuration, which is exactly the kind of
 * silent-logging-loss this work is supposed to fix. DbgPrintEx itself is
 * declared unconditionally in wdm.h (gated only on NTDDI_VERSION), so this
 * calls it directly: same DPFLTR_IHVDRIVER_ID component, same
 * nt!KdPrintCircularBuffer destination, but never compiled away regardless
 * of how a given build defines DBG.
 */
#define WIFI_LOG(_level, _format, ...)                                      \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_level), "AppleBcmWifi: "              \
               _format, __VA_ARGS__)

/* APPLE_BCM_WIFI_POOL_TAG now lives in AppleBcmWifi.h so the hardware
 * bring-up module shares it. */

/*
 * PCI config-space access uses the well-known, unchanged-since-NT
 * GUID_BUS_INTERFACE_STANDARD ({496B8280-6F25-11D0-BEAF-08002BE2092F},
 * wdmguid.h). Declared locally rather than pulled from wdmguid.h because
 * that header is not part of this project's stripped WDK include shim (see
 * AppleBcmBluetooth.c for the sibling driver's identical declaration and
 * provenance note). A wrong value here fails closed: WdfFdoQueryForInterface
 * simply returns failure and physical bring-up stops with a logged reason.
 */
static const GUID AppleBcmWifiGuidBusInterfaceStandard = {
    0x496b8280, 0x6f25, 0x11d0,
    { 0xbe, 0xaf, 0x08, 0x00, 0x2b, 0xe2, 0x09, 0x2f }
};

/*
 * WDI task message IDs (WDI_TASK_OPEN/CLOSE/SCAN/CONNECT/DOT11_RESET/
 * DISCONNECT/SET_RADIO_STATE) come from the WDK's own km/dot11wificxintf.h,
 * pulled in transitively through <wificx.h>; they are not redefined here.
 * Only OPEN/CLOSE carry no parameters (EmptyMessageStructureType in
 * km/wlan/2.0/TlvGenerated_.hpp); every other task's actual parameter block
 * is TLV-encoded by a Microsoft WDI marshalling layer this project has no
 * verified access to decode (see the block comment above
 * AppleBcmWifiEvtSendCommand for why that is not guessed at here).
 */

static NTSTATUS AppleBcmWifiEvtPrepareHardwareSynthetic(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated);
static NTSTATUS AppleBcmWifiEvtPrepareHardwarePhysical(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated);
static VOID AppleBcmWifiPublishTelemetry(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                         BOOLEAN Flush, uint32_t Site);
static VOID AppleBcmWifiServicePendingPeer(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context);
static NTSTATUS AppleBcmWifiStartInterruptDependentPhase(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, BOOLEAN IsReattach);
static VOID AppleBcmWifiReleaseDartClient(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context);

/*
 * Live-diagnostics root (0.115.0.0). Read by the m1n1 hypervisor at a fixed
 * .data VA to root a pointer walk into WiFiCx's per-port state. See the
 * APPLE_BCM_WIFI_DIAG comment in AppleBcmWifi.h. Left in .data so the reader
 * can locate it by the magic tag; written once at adapter-create and updated
 * whenever a LINK_STATE_CHANGE is sent.
 */
APPLE_BCM_WIFI_DIAG g_AppleBcmWifiDiag;

/* ==========================================================================
 * Registry configuration
 * ========================================================================== */

static BOOLEAN
AppleBcmWifiIsSyntheticTransport(WDFDEVICE Device)
{
    DECLARE_CONST_UNICODE_STRING(valueName, APPLE_BCM_WIFI_REG_SYNTHETIC_TRANSPORT);
    WDFKEY key;
    ULONG value = 0;
    NTSTATUS status;

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "no hardware key / SyntheticTransport unreadable (0x%08lx); "
                "treating as a physical device\n",
                status);
        return FALSE;
    }
    status = WdfRegistryQueryULong(key, &valueName, &value);
    WdfRegistryClose(key);
    return NT_SUCCESS(status) && value == 1;
}

static BOOLEAN
AppleBcmWifiIsDartBypass(WDFDEVICE Device)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"DartBypass");
    WDFKEY key;
    ULONG value = 0;
    NTSTATUS status;

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
        return FALSE;
    status = WdfRegistryQueryULong(key, &valueName, &value);
    WdfRegistryClose(key);
    return NT_SUCCESS(status) && value != 0;
}

/*
 * Read the exact-machine Wi-Fi address captured from Apple's ADT. Apple board
 * NVRAM does not contain macaddr=, so cur_etheraddr is merely a fresh random
 * locally-administered fallback after every firmware load unless the platform
 * supplies this six-byte value. Keep it in the service Parameters key: it is
 * machine provisioning data, not a package-wide INF default.
 */
static BOOLEAN
AppleBcmWifiReadProvisionedMac(UCHAR Mac[6])
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"ProvisionedMacAddress");
    WDFKEY key;
    ULONG actualLength = 0;
    ULONG valueType = REG_NONE;
    NTSTATUS status;
    static const UCHAR zero[6] = {0};
    static const UCHAR broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

    RtlZeroMemory(Mac, 6);
    status = WdfDriverOpenParametersRegistryKey(
        WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
        return FALSE;
    status = WdfRegistryQueryValue(key, &valueName, 6, Mac, &actualLength,
                                   &valueType);
    WdfRegistryClose(key);
    if (!NT_SUCCESS(status) || valueType != REG_BINARY || actualLength != 6 ||
        (Mac[0] & 1u) != 0 || RtlEqualMemory(Mac, zero, 6) ||
        RtlEqualMemory(Mac, broadcast, 6)) {
        RtlZeroMemory(Mac, 6);
        return FALSE;
    }
    return TRUE;
}

/*
 * Fallback when no explicit ProvisionedMacAddress registry override is set:
 * read the machine's factory Wi-Fi MAC directly from the live EL2 ADT
 * (/arm-io/wlan local-mac-address or /chosen mac-address-wifi0). Physical
 * hardware only (never called on the synthetic QEMU transport).
 */
static BOOLEAN
AppleBcmWifiReadLiveAdtMac(UCHAR Mac[6])
{
    RtlZeroMemory(Mac, 6);
#if defined(_M_ARM64) || defined(__aarch64__)
    PHYSICAL_ADDRESS adtPhys;
    uint64_t mmfr0 = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0));
    uint64_t adtPa = AppleAdtAuraEl2PaFromMmfr0(mmfr0);
    const uint8_t *probe;
    const uint8_t *full;
    uint32_t chipId;
    uint32_t mapBytes;
    int found;

    adtPhys.QuadPart = (LONGLONG)adtPa;
    probe = (const uint8_t *)MmMapIoSpaceEx(adtPhys, APPLE_ADT_PROBE_BYTES,
                                            PAGE_READONLY);
    if (probe == NULL)
        return FALSE;
    chipId = AppleAdtDetectChipId(probe, APPLE_ADT_PROBE_BYTES);
    MmUnmapIoSpace((PVOID)probe, APPLE_ADT_PROBE_BYTES);
    if (chipId == 0u)
        return FALSE;

    mapBytes = AppleAdtMapBytesForChip(chipId);
    full = (const uint8_t *)MmMapIoSpaceEx(adtPhys, mapBytes, PAGE_READONLY);
    if (full == NULL)
        return FALSE;
    found = AppleAdtQueryWifiMac(full, mapBytes, Mac);
    MmUnmapIoSpace((PVOID)full, mapBytes);
    if (!found) {
        RtlZeroMemory(Mac, 6);
        return FALSE;
    }
    return TRUE;
#else
    return FALSE;
#endif
}

static BOOLEAN
AppleBcmWifiReadLiveAdtIdentity(struct apple_bcm_wifi_adt_identity *Out)
{
    if (Out == NULL)
        return FALSE;
    RtlZeroMemory(Out, sizeof(*Out));
#if defined(_M_ARM64) || defined(__aarch64__)
    PHYSICAL_ADDRESS adtPhys;
    uint64_t mmfr0 = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0));
    uint64_t adtPa = AppleAdtAuraEl2PaFromMmfr0(mmfr0);
    const uint8_t *probe;
    const uint8_t *full;
    uint32_t chipId;
    uint32_t mapBytes;
    APPLE_ADT_WIRELESS_IDENTITY id;
    int found;

    adtPhys.QuadPart = (LONGLONG)adtPa;
    probe = (const uint8_t *)MmMapIoSpaceEx(adtPhys, APPLE_ADT_PROBE_BYTES,
                                            PAGE_READONLY);
    if (probe == NULL)
        return FALSE;
    chipId = AppleAdtDetectChipId(probe, APPLE_ADT_PROBE_BYTES);
    MmUnmapIoSpace((PVOID)probe, APPLE_ADT_PROBE_BYTES);
    if (chipId == 0u)
        return FALSE;

    mapBytes = AppleAdtMapBytesForChip(chipId);
    full = (const uint8_t *)MmMapIoSpaceEx(adtPhys, mapBytes, PAGE_READONLY);
    if (full == NULL)
        return FALSE;
    found = AppleAdtQueryWirelessIdentity(full, mapBytes, &id);
    MmUnmapIoSpace((PVOID)full, mapBytes);
    if (!found || !id.TargetValid || !id.BoardValid)
        return FALSE;

    RtlCopyMemory(Out->target, id.Target,
                  min(sizeof(Out->target) - 1u, strlen(id.Target)));
    RtlCopyMemory(Out->compatible, id.Compatible,
                  min(sizeof(Out->compatible) - 1u, strlen(id.Compatible)));
    RtlCopyMemory(Out->board_type, id.BoardType,
                  min(sizeof(Out->board_type) - 1u, strlen(id.BoardType)));
    return TRUE;
#else
    return FALSE;
#endif
}

static BOOLEAN
AppleBcmWifiResolveInitialCountry(WDFDEVICE Device, char Alpha2Out[2],
                                  enum apple_wifi_country_source *SourceOut,
                                  BOOLEAN *PinnedOut)
{
    DECLARE_CONST_UNICODE_STRING(countryName, APPLE_BCM_WIFI_REG_COUNTRY);
    WDFKEY key = NULL;
    BOOLEAN present = FALSE;

    if (SourceOut != NULL)
        *SourceOut = APPLE_WIFI_COUNTRY_SRC_NONE;
    if (PinnedOut != NULL)
        *PinnedOut = FALSE;

    /* 1. Explicit per-device WifiCountry override (REG_SZ or REG_BINARY). */
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
                                            KEY_READ, WDF_NO_OBJECT_ATTRIBUTES,
                                            &key))) {
        BOOLEAN ok = AppleWifiWinQueryCountryValue(key, &countryName, Alpha2Out,
                                                   &present);
        WdfRegistryClose(key);
        if (ok) {
            if (SourceOut != NULL)
                *SourceOut = APPLE_WIFI_COUNTRY_SRC_REGISTRY;
            if (PinnedOut != NULL)
                *PinnedOut = TRUE;
            return TRUE;
        }
        if (present) {
            WIFI_LOG(DPFLTR_WARNING_LEVEL, "%s",
                     "device WifiCountry registry value is invalid; ignoring "
                     "and falling back to Windows region / 802.11d\n");
        }
    }

    /* 2. Explicit service Parameters WifiCountry override (alongside
     *    ProvisionedMacAddress). */
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        BOOLEAN ok = AppleWifiWinQueryCountryValue(key, &countryName, Alpha2Out,
                                                   &present);
        WdfRegistryClose(key);
        if (ok) {
            if (SourceOut != NULL)
                *SourceOut = APPLE_WIFI_COUNTRY_SRC_REGISTRY;
            if (PinnedOut != NULL)
                *PinnedOut = TRUE;
            return TRUE;
        }
        if (present) {
            WIFI_LOG(DPFLTR_WARNING_LEVEL, "%s",
                     "service WifiCountry registry value is invalid; ignoring "
                     "and falling back to Windows region / 802.11d\n");
        }
    }

    /* 3. Windows system Geo (Name / Nation) or LocaleName region subtag. */
    return AppleWifiWinReadSystemCountry(Alpha2Out, SourceOut);
}

/* ==========================================================================
 * Low-level BAR0/BAR2 register access
 * ========================================================================== */

static ULONG
AppleBcmWifiRead32(PUCHAR Base, ULONG Offset)
{
    return READ_REGISTER_ULONG((PULONG)(Base + Offset));
}

static VOID
AppleBcmWifiWrite32(PUCHAR Base, ULONG Offset, ULONG Value)
{
    WRITE_REGISTER_ULONG((PULONG)(Base + Offset), Value);
}

static NTSTATUS
AppleBcmWifiWait32(PUCHAR Base, ULONG Offset, ULONG Expected,
                   ULONG TimeoutMilliseconds)
{
    LARGE_INTEGER interval;
    ULONG elapsed;

    interval.QuadPart = -10 * 1000;
    for (elapsed = 0; elapsed < TimeoutMilliseconds; elapsed++) {
        if (AppleBcmWifiRead32(Base, Offset) == Expected)
            return STATUS_SUCCESS;
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }
    return STATUS_IO_TIMEOUT;
}

/* ==========================================================================
 * Start telemetry (see AppleBcmWifiTelemetry.h for the record layout and
 * why it lives under PLUGPLAY_REGKEY_DRIVER rather than
 * PLUGPLAY_REGKEY_DEVICE)
 * ========================================================================== */

/*
 * AddDevice-phase breadcrumb.
 *
 * MEASURED 2026-07-31: this devnode sat at CM_PROB_FAILED_ADD / 0xC00000BB and
 * later 0xC0000182 with NO AppleBcmWifiStartTelemetryV1 value anywhere, which
 * cost hours because the two possible readings -- "the image never loaded" and
 * "EvtDeviceAdd ran and failed" -- were indistinguishable. The start-telemetry
 * record cannot close that gap: it is written with
 * WdfDeviceOpenRegistryKey(PLUGPLAY_REGKEY_DRIVER), which needs a WDFDEVICE,
 * and the two calls most likely to fail here (NetDeviceInitConfig and
 * WifiDeviceInitConfig) both run BEFORE WdfDeviceCreate.
 *
 * So this writes two plain REG_DWORDs under the service's own Parameters key
 * via WdfDriverOpenParametersRegistryKey, which needs only the WDFDRIVER and
 * therefore works from the very first line of EvtDeviceAdd. The same API is
 * already used by AppleKbdBacklight, AppleMtpHid and AppleSerial -- all three
 * of which start correctly on this machine, so the mechanism is proven here
 * rather than assumed.
 *
 * Reading it back offline needs no decoder:
 *   HKLM\SYSTEM\CurrentControlSet\Services\AppleBcmWifi\Parameters
 *       AppleBcmWifiAddDeviceStep    (see enum apple_bcm_wifi_add_device_step)
 *       AppleBcmWifiAddDeviceStatus  (the NTSTATUS, 0 while still in progress)
 *
 * An ABSENT pair now means the image never loaded (a WDF bind failure); a
 * present pair names the exact call that refused.
 */
enum apple_bcm_wifi_add_device_step {
    APPLE_BCM_WIFI_ADD_STEP_ENTERED = 1,
    APPLE_BCM_WIFI_ADD_STEP_NET_DEVICE_INIT_CONFIG = 2,
    APPLE_BCM_WIFI_ADD_STEP_WIFI_DEVICE_INIT_CONFIG = 3,
    APPLE_BCM_WIFI_ADD_STEP_DEVICE_CREATE = 4,
    APPLE_BCM_WIFI_ADD_STEP_INTERRUPT_CREATE = 5,
    APPLE_BCM_WIFI_ADD_STEP_WIFI_DEVICE_INITIALIZE = 6,
    APPLE_BCM_WIFI_ADD_STEP_COMPLETE = 7,
};

static VOID
AppleBcmWifiRecordAddDeviceStep(enum apple_bcm_wifi_add_device_step Step,
                                NTSTATUS Status)
{
    DECLARE_CONST_UNICODE_STRING(stepName, L"AppleBcmWifiAddDeviceStep");
    DECLARE_CONST_UNICODE_STRING(statusName, L"AppleBcmWifiAddDeviceStatus");
    WDFKEY key;
    NTSTATUS open;

    open = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_SET_VALUE,
                                              WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(open)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "add-device breadcrumb not written: cannot open the service "
                "Parameters key (0x%08lx)\n",
                open);
        return;
    }
    (VOID)WdfRegistryAssignULong(key, &stepName, (ULONG)Step);
    (VOID)WdfRegistryAssignULong(key, &statusName, (ULONG)Status);
    WdfRegistryClose(key);
}

static VOID
AppleBcmWifiInitTelemetry(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    RtlZeroMemory(&Context->StartTelemetry, sizeof(Context->StartTelemetry));
    Context->StartTelemetry.signature = APPLE_BCM_WIFI_TELEMETRY_SIGNATURE;
    Context->StartTelemetry.version = APPLE_BCM_WIFI_TELEMETRY_VERSION;
    Context->StartTelemetry.size = (uint32_t)sizeof(Context->StartTelemetry);
    Context->StartTelemetry.stage = APPLE_BCM_WIFI_STAGE_DEVICE_ADD;
    Context->StartTelemetry.terminal_status = (int32_t)STATUS_PENDING;
    /* Sentinel: "clmload was never attempted" must be distinguishable from a
     * download that ran and returned STATUS_SUCCESS (0). */
    Context->StartTelemetry.clm_status = (int32_t)STATUS_DEVICE_NOT_READY;
}

/*
 * Stamp the unwind step and publish immediately.
 *
 * PUBLISHING AT EVERY STEP IS THE WHOLE POINT, and it is why this is a
 * separate helper rather than a field assignment. A teardown that faults
 * halfway leaves the last COMPLETED step in the registry; a record written
 * only at the end of teardown would be exactly the record that never gets
 * written when teardown is what crashes.
 *
 * Both callers -- PrepareHardware's own unwind and EvtDeviceReleaseHardware
 * -- run at PASSIVE_LEVEL, so the registry write is legal. The publish path
 * checks that itself now regardless.
 */
static VOID
AppleBcmWifiSetTeardownStage(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                             enum apple_bcm_wifi_teardown_stage Stage)
{
    Context->StartTelemetry.teardown_stage = (uint32_t)Stage;
    AppleBcmWifiPublishTelemetry(Context, FALSE,
                                 APPLE_BCM_WIFI_PUBLISH_SITE_RELEASE_HARDWARE);
}

static VOID
AppleBcmWifiSetStage(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                     enum apple_bcm_wifi_stage Stage, NTSTATUS StageStatus)
{
    Context->StartTelemetry.stage = (uint32_t)Stage;
    switch (Stage) {
    case APPLE_BCM_WIFI_STAGE_TRANSPORT_GATE:
        Context->StartTelemetry.gate_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_RESOURCES_PARSED:
        Context->StartTelemetry.resources_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_BAR_MAPPED:
        Context->StartTelemetry.bar_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_BACKPLANE_IDENTIFIED:
        Context->StartTelemetry.backplane_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_OTP_READ:
        Context->StartTelemetry.otp_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_MANIFEST_LOADED:
        Context->StartTelemetry.manifest_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_DART_CLIENT_ACQUIRED:
        Context->StartTelemetry.dart_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_INTERRUPT_CREATED:
        Context->StartTelemetry.interrupt_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_FIRMWARE_DOWNLOADED:
        Context->StartTelemetry.firmware_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_SHARED_MEMORY_READY:
        Context->StartTelemetry.shared_memory_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_COMMON_RINGS_READY:
        Context->StartTelemetry.ring_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_GET_VERSION_COMPLETE:
        Context->StartTelemetry.get_version_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_ADAPTER_CREATED:
        Context->StartTelemetry.adapter_status = (int32_t)StageStatus;
        break;
    case APPLE_BCM_WIFI_STAGE_NONE:
    case APPLE_BCM_WIFI_STAGE_DEVICE_ADD:
    case APPLE_BCM_WIFI_STAGE_COMPLETE:
    default:
        break;
    }
    AppleBcmWifiPublishTelemetry(Context, FALSE,
                                 APPLE_BCM_WIFI_PUBLISH_SITE_SET_STAGE);
}

/*
 * A start counter that outlives the device object.
 *
 * The device context is zeroed at every EvtDeviceAdd, so nothing in it can
 * distinguish the first start from the fifteenth -- and a devnode restart
 * creates a NEW device object every time. The service Parameters key is the
 * same place the aperture-quirk breadcrumb already uses for cross-restart
 * attribution, and it is the natural home for this.
 *
 * Best-effort by construction: if the key cannot be opened or written the
 * function returns what it read (or 0), and bring-up is not affected. A
 * diagnostic that can fail a start is worse than no diagnostic.
 */
static ULONG
AppleBcmWifiBumpStartGeneration(VOID)
{
    DECLARE_CONST_UNICODE_STRING(valueName, APPLE_BCM_WIFI_REG_START_GENERATION);
    WDFKEY key;
    ULONG value = 0;

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_READ | KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES,
            &key)))
        return 0;
    if (!NT_SUCCESS(WdfRegistryQueryULong(key, &valueName, &value)))
        value = 0;
    value++;
    (VOID)WdfRegistryAssignULong(key, &valueName, value);
    WdfRegistryClose(key);
    return value;
}

static VOID
AppleBcmWifiPublishTelemetry(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                             BOOLEAN Flush, uint32_t Site)
{
    DECLARE_CONST_UNICODE_STRING(valueName, APPLE_BCM_WIFI_TELEMETRY_VALUE);
    WDFKEY key;
    NTSTATUS status;

    /*
     * ==================================================================
     * IRQL GATE. THIS FUNCTION DOES REGISTRY I/O.
     * ==================================================================
     *
     * WdfDeviceOpenRegistryKey / WdfRegistryAssignValue / ZwFlushKey all
     * REQUIRE PASSIVE_LEVEL. Calling them from a DPC is not a slow path, it
     * is an immediate IRQL_NOT_LESS_OR_EQUAL -- which is precisely the
     * bugcheck this driver took on 2026-08-01 during a PnP removal.
     *
     * Every call site today is PASSIVE: AppleBcmWifiSetStage() runs from
     * PrepareHardware, D0EntryPostInterruptsEnabled and ReleaseHardware, and
     * AppleBcmWifiSetBackplaneDetail() -- which IS reachable from the
     * DISPATCH-level ring paths -- deliberately only stamps a field and does
     * NOT publish. That is a property of the current call graph, not
     * something the compiler enforces, and "only PASSIVE callers today" is
     * exactly the kind of invariant that decays.
     *
     * So it is checked. A refusal costs one unpublished record and is counted
     * where the next reader will see it; the alternative costs the machine.
     */
    Context->StartTelemetry.publish_count++;
    if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
        Context->StartTelemetry.publish_irql_refusals++;
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "REFUSING to publish telemetry at IRQL %u: this function does "
                "registry I/O, which requires PASSIVE_LEVEL, and issuing it "
                "here would bugcheck with IRQL_NOT_LESS_OR_EQUAL. This is a "
                "driver bug -- some call site reached the publish path from a "
                "DPC or with a spinlock held\n",
                (unsigned)KeGetCurrentIrql());
        return;
    }

    Context->StartTelemetry.flags = 0;
    if (Context->SyntheticDevice)
        Context->StartTelemetry.flags |= APPLE_BCM_WIFI_TELEMETRY_FLAG_SYNTHETIC;
    if (Context->FirmwareReady)
        Context->StartTelemetry.flags |= APPLE_BCM_WIFI_TELEMETRY_FLAG_FIRMWARE_READY;
    if (Context->ManifestLoaded)
        Context->StartTelemetry.flags |= APPLE_BCM_WIFI_TELEMETRY_FLAG_MANIFEST_PRESENT;
    if (Context->DartClientActive)
        Context->StartTelemetry.flags |= APPLE_BCM_WIFI_TELEMETRY_FLAG_DART_CLIENT_ACTIVE;
    Context->StartTelemetry.bar0_physical_address =
        (uint64_t)Context->Bar0Physical.QuadPart;
    Context->StartTelemetry.bar2_physical_address =
        (uint64_t)Context->Bar2Physical.QuadPart;
    Context->StartTelemetry.bar0_length = Context->Bar0Length;
    Context->StartTelemetry.bar2_length = Context->Bar2Length;
    /* v76: BAR accesses the gate refused after D0Exit. Interlocked on the
     * context because the refusal can happen at DISPATCH_LEVEL. */
    Context->StartTelemetry.hw_gate_refusals =
        (uint32_t)ReadAcquire(&Context->HwBarGateRefusals);
    Context->StartTelemetry.chip_id = Context->ChipCommonId;
    Context->StartTelemetry.window_readback_mismatches =
        (uint32_t)Context->Hardware.WindowReadbackMismatches;
    /*
     * MSGBUF COUNTERS (0.53.0.0). Copied HERE, at publish time, and nowhere
     * else. They are Interlocked LONGs on the hardware block because every
     * one of them is incremented from a path that reaches DISPATCH_LEVEL, and
     * this function is the only place in the driver guaranteed to be at
     * PASSIVE_LEVEL -- it enforces that itself, a few lines above. Copying
     * here is what lets AppleBcmWifiHwServiceRings() remain a pure stamper
     * that never publishes.
     *
     * Every one of these has a real setter. There is no field in this block
     * that is declared and then only ever read.
     */
    Context->StartTelemetry.doorbell_writes =
        (uint32_t)Context->Hardware.DoorbellWrites;
    Context->StartTelemetry.doorbell_attempts =
        (uint32_t)Context->Hardware.DoorbellAttempts;
    Context->StartTelemetry.doorbell_completions =
        (uint32_t)Context->Hardware.DoorbellCompletions;
    Context->StartTelemetry.submit_site_entries =
        (uint32_t)Context->Hardware.SubmitSiteEntries;
    Context->StartTelemetry.service_rings_passes =
        (uint32_t)Context->Hardware.ServiceRingsPasses;
    Context->StartTelemetry.service_rings_messages =
        (uint32_t)Context->Hardware.ServiceRingsMessages;
    Context->StartTelemetry.service_rings_sweeps =
        (uint32_t)Context->Hardware.ServiceRingsSweeps;
    Context->StartTelemetry.poll_service_passes =
        (uint32_t)Context->Hardware.PollServicePasses;
    Context->StartTelemetry.poll_service_messages =
        (uint32_t)Context->Hardware.PollServiceMessages;
    Context->StartTelemetry.drain_collisions =
        (uint32_t)Context->Hardware.DrainCollisions;
    if (Context->OtpIdentity.wifi_module[0] != '\0') {
        RtlCopyMemory(Context->StartTelemetry.wifi_module,
                     Context->OtpIdentity.wifi_module,
                     sizeof(Context->StartTelemetry.wifi_module) - 1);
        RtlCopyMemory(Context->StartTelemetry.wifi_vendor,
                     Context->OtpIdentity.wifi_vendor,
                     sizeof(Context->StartTelemetry.wifi_vendor) - 1);
        RtlCopyMemory(Context->StartTelemetry.wifi_version,
                     Context->OtpIdentity.wifi_version,
                     sizeof(Context->StartTelemetry.wifi_version) - 1);
    }

    /*
     * Written under PLUGPLAY_REGKEY_DRIVER (the driver's own software key),
     * not PLUGPLAY_REGKEY_DEVICE. A real defect was found in
     * AppleDisplay.c's equivalent (device-key open failure hit a bare
     * `return;` and the telemetry silently never landed); every failure
     * path here is logged instead.
     */
    status = WdfDeviceOpenRegistryKey(Context->Device, PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES,
                                      &key);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "telemetry not published: cannot open driver registry key "
                "(0x%08lx)\n",
                status);
        return;
    }
    /*
     * THE SITE IS STAMPED HERE, INSIDE THE PUBLISH, AFTER THE KEY IS OPEN AND
     * IMMEDIATELY BEFORE THE BYTES GO OUT. That ordering is the whole point:
     * the image on disk names the call site that produced IT, so a reader can
     * always tell where the boundary between measured and unmeasured falls in
     * the record they are holding. Stamping it at the call site instead would
     * leave the previous site's value in any record a refusal produced.
     */
    Context->StartTelemetry.publish_last_site = Site;
    /*
     * THE TRAJECTORY, NOT JUST THE ENDPOINT (0.55.0.0). A shift register:
     * oldest falls off the front, newest is always the last byte. gen 96's
     * publish_count of 25 was a number with no shape -- normal for a start
     * that stamps eight stages, seven download steps and six teardown stages,
     * and indistinguishable from a loop. The order tells them apart.
     */
    {
        uint8_t *head = Context->StartTelemetry.publish_site_history;
        uint8_t *tail = Context->StartTelemetry.publish_site_history_ext;
        /*
         * One 32-entry sequence stored as two contiguous 16-byte halves --
         * appended rather than widened, because this record appends and never
         * inserts. Shifted half by half so every index stays inside its own
         * declared array: walking off the end of the first one would be
         * undefined behaviour that happens to work, which is not a thing this
         * driver gets to rely on.
         */
        uint8_t carry = tail[0];

        RtlMoveMemory(&head[0], &head[1],
                      APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT - 1u);
        head[APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT - 1u] = carry;
        RtlMoveMemory(&tail[0], &tail[1],
                      APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT - 1u);
        tail[APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT - 1u] = (uint8_t)Site;
    }
    status = WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                    (ULONG)sizeof(Context->StartTelemetry),
                                    &Context->StartTelemetry);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "telemetry not published: WdfRegistryAssignValue failed "
                "(0x%08lx)\n",
                status);
    }
    {
        DECLARE_CONST_UNICODE_STRING(countryVal, L"ActiveCountry");
        DECLARE_CONST_UNICODE_STRING(sourceVal, L"ActiveCountrySource");
        DECLARE_CONST_UNICODE_STRING(revVal, L"ActiveCountryRev");
        WCHAR countryStr[3];

        if (Context->ActiveCountryValid) {
            countryStr[0] = (WCHAR)(UCHAR)Context->ActiveCountry[0];
            countryStr[1] = (WCHAR)(UCHAR)Context->ActiveCountry[1];
            countryStr[2] = L'\0';
        } else {
            countryStr[0] = L'X';
            countryStr[1] = L'Z';
            countryStr[2] = L'\0';
        }
        (VOID)WdfRegistryAssignValue(key, &countryVal, REG_SZ,
                                     sizeof(countryStr), countryStr);
        (VOID)WdfRegistryAssignULong(key, &sourceVal,
                                     (ULONG)Context->ActiveCountrySource);
        (VOID)WdfRegistryAssignULong(key, &revVal,
                                     (ULONG)Context->ActiveCountryRev);
    }

    /*
     * ==================================================================
     * THE RETRY STORM DESTROYS THE RECORD THAT MATTERS. MIRROR IT.
     * ==================================================================
     *
     * MEASURED 2026-08-06: generation 93 is the only start that has ever
     * reached the msgbuf layer. It never returned, PnP tore the devnode down
     * and retried, and generations 94, 95 and 96 each overwrote this single
     * registry value in turn. By the time anyone could look at 93 a second
     * time it was gone.
     *
     * That is not bad luck, it is the shape of the problem: on a device PnP
     * retries after every failure, the informative run is ALWAYS the first
     * one, and the first one is ALWAYS the one destroyed. Every diagnosis
     * from here has to survive the retries that follow it.
     *
     * So the same bytes go to one of four generation-keyed slots as well.
     * Four consecutive starts survive in full, and a storm becomes four
     * complete records rather than one wreck plus three overwrites.
     *
     * ON EVERY PUBLISH, not only terminal ones -- generation 93 never reached
     * a terminal publish at all, so a mirror that only ran at the end would
     * have preserved exactly nothing about the one run that mattered.
     *
     * Under the SAME already-open key: one extra value assignment, no extra
     * open, close or flush. 0.53 added a thousand config-space window moves
     * to the path it was measuring and that is very likely why generation 93
     * stopped where it did; this driver does not get to make that mistake
     * twice.
     *
     * Best-effort throughout. A slot that cannot be written is logged and
     * ignored: a diagnostic that can fail a start is worse than no
     * diagnostic.
     */
    {
        /* Built with RtlInitUnicodeString rather than RTL_CONSTANT_STRING:
         * that macro divides sizeof(array) by sizeof(a type-check call) and
         * clang rejects the idiom under -Wsizeof-array-div, which this build
         * compiles as an error. */
        static const PCWSTR slotNames[APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT] = {
            L"AppleBcmWifiStartTelemetryGen00",
            L"AppleBcmWifiStartTelemetryGen01",
            L"AppleBcmWifiStartTelemetryGen02",
            L"AppleBcmWifiStartTelemetryGen03",
            L"AppleBcmWifiStartTelemetryGen04",
            L"AppleBcmWifiStartTelemetryGen05",
            L"AppleBcmWifiStartTelemetryGen06",
            L"AppleBcmWifiStartTelemetryGen07",
            L"AppleBcmWifiStartTelemetryGen08",
            L"AppleBcmWifiStartTelemetryGen09",
            L"AppleBcmWifiStartTelemetryGen10",
            L"AppleBcmWifiStartTelemetryGen11",
            L"AppleBcmWifiStartTelemetryGen12",
            L"AppleBcmWifiStartTelemetryGen13",
            L"AppleBcmWifiStartTelemetryGen14",
            L"AppleBcmWifiStartTelemetryGen15",
            L"AppleBcmWifiStartTelemetryGen16",
            L"AppleBcmWifiStartTelemetryGen17",
            L"AppleBcmWifiStartTelemetryGen18",
            L"AppleBcmWifiStartTelemetryGen19",
            L"AppleBcmWifiStartTelemetryGen20",
            L"AppleBcmWifiStartTelemetryGen21",
            L"AppleBcmWifiStartTelemetryGen22",
            L"AppleBcmWifiStartTelemetryGen23",
        };
        ULONG slot = (ULONG)(Context->StartTelemetry.start_generation %
                             APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT);
        UNICODE_STRING slotName;
        NTSTATUS slotStatus;

        RtlInitUnicodeString(&slotName, slotNames[slot]);
        slotStatus =
            WdfRegistryAssignValue(key, &slotName, REG_BINARY,
                                   (ULONG)sizeof(Context->StartTelemetry),
                                   &Context->StartTelemetry);

        if (!NT_SUCCESS(slotStatus))
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                     "generation slot %lu not written (0x%08lx); the live "
                     "record still landed\n",
                     slot, slotStatus);
    }

    if (Flush) {
        WDFKEY flushKey = key;
        HANDLE rawHandle = WdfRegistryWdmGetHandle(flushKey);
        if (rawHandle != NULL)
            (VOID)ZwFlushKey(rawHandle);
    }
    WdfRegistryClose(key);
}

VOID
AppleBcmWifiPublishCountryState(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    DECLARE_CONST_UNICODE_STRING(countryVal, L"ActiveCountry");
    DECLARE_CONST_UNICODE_STRING(sourceVal, L"ActiveCountrySource");
    DECLARE_CONST_UNICODE_STRING(revVal, L"ActiveCountryRev");
    WDFKEY key = NULL;
    WCHAR countryStr[3];

    if (Context == NULL || Context->Device == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Context->Device,
                                             PLUGPLAY_REGKEY_DRIVER,
                                             KEY_SET_VALUE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;

    if (Context->ActiveCountryValid) {
        countryStr[0] = (WCHAR)(UCHAR)Context->ActiveCountry[0];
        countryStr[1] = (WCHAR)(UCHAR)Context->ActiveCountry[1];
        countryStr[2] = L'\0';
    } else {
        countryStr[0] = L'X';
        countryStr[1] = L'Z';
        countryStr[2] = L'\0';
    }
    (VOID)WdfRegistryAssignValue(key, &countryVal, REG_SZ,
                                 sizeof(countryStr), countryStr);
    (VOID)WdfRegistryAssignULong(key, &sourceVal,
                                 (ULONG)Context->ActiveCountrySource);
    (VOID)WdfRegistryAssignULong(key, &revVal,
                                 (ULONG)Context->ActiveCountryRev);
    WdfRegistryClose(key);
}

/*
 * The exported publish. See AppleBcmWifiHwPublishTelemetryNow() in
 * AppleBcmWifiHardware.h for why the backplane probe needs it.
 *
 * FLUSHED, unlike the stage publisher. A stage publish is followed by more
 * driver code that will publish again; a probe publish may be the last thing
 * this machine ever does, because the very next access can abort. A record
 * sitting in a lazily-written hive is not a record.
 */
VOID
AppleBcmWifiHwPublishTelemetryNow(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    AppleBcmWifiPublishTelemetry(Context, TRUE,
                                 APPLE_BCM_WIFI_PUBLISH_SITE_HARDWARE_PROBE);
}

/*
 * The same publish, naming its own site -- and optionally skipping ZwFlushKey.
 *
 * SKIPPING THE FLUSH IS NOT A SHORTCUT. A synchronous hive flush inside a PnP
 * start callback is itself a hazard, and 0.53 gen 93 could not rule out that
 * its single new flush was where execution stopped. The value still reaches
 * the registry; only the forced write-through is skipped, and on a machine
 * that stays alive -- which this one now does -- the lazy write lands. Use
 * Flush = TRUE only where the record may genuinely be this machine's last
 * words.
 */
VOID
AppleBcmWifiHwPublishTelemetryAtSite(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                     uint32_t Site, BOOLEAN Flush)
{
    AppleBcmWifiPublishTelemetry(Context, Flush, Site);
}

/* ==========================================================================
 * Synthetic (QEMU) bootstrap -- unchanged behavior, now logged
 * ========================================================================== */

static NTSTATUS
AppleBcmWifiCreateControlBuffer(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    WDF_DMA_ENABLER_CONFIG dmaConfig;
    NTSTATUS status;

    if (Context->ControlBuffer != NULL)
        return STATUS_SUCCESS;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaConfig, WdfDmaProfilePacket,
                                APPLE_BCM_WIFI_DMA_SIZE);
    dmaConfig.WdmDmaVersionOverride = 3;
    status = WdfDmaEnablerCreate(Context->Device, &dmaConfig,
                                 WDF_NO_OBJECT_ATTRIBUTES,
                                 &Context->DmaEnabler);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "WdfDmaEnablerCreate failed 0x%08lx\n",
                status);
        return status;
    }
    status = WdfCommonBufferCreate(Context->DmaEnabler,
                                   APPLE_BCM_WIFI_DMA_SIZE,
                                   WDF_NO_OBJECT_ATTRIBUTES,
                                   &Context->ControlBuffer);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "WdfCommonBufferCreate failed 0x%08lx\n",
                status);
    }
    return status;
}

static NTSTATUS
AppleBcmWifiBootstrapSynthetic(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    static const UCHAR expectedIdentity[APPLE_BCM_WIFI_TEST_IDENTITY_SIZE] =
        "BCM4388-QEMU";
    PUCHAR base;
    PHYSICAL_ADDRESS logical;
    APPLE_BCM_WIFI_IOCTL_REQUEST *request;
    APPLE_BCM_WIFI_IOCTL_COMPLETION *completion;
    USHORT firmwareStatus;
    USHORT responseLength;
    NTSTATUS status;

    /*
     * The synthetic transport's doorbell block is a FIXED aperture, not a
     * windowed one, so it is bounded by BAR0's length -- the one place in this
     * driver where that is the right bound. AppleBcmWifiClassifySyntheticBars()
     * should already have guaranteed it; checking anyway costs nothing and
     * keeps "form a BAR0 address without a bound" from existing anywhere in
     * this file.
     */
    if (Context->Bar0 == NULL ||
        APPLE_BCM_WIFI_TEST_STATUS + sizeof(ULONG) > Context->Bar0Length) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "synthetic BAR0 is only 0x%lx bytes; the doorbell block ends "
                "at 0x%x and would be read outside the aperture\n",
                Context->Bar0Length,
                APPLE_BCM_WIFI_TEST_STATUS + (unsigned)sizeof(ULONG));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    status = AppleBcmWifiCreateControlBuffer(Context);
    if (!NT_SUCCESS(status))
        return status;
    base = WdfCommonBufferGetAlignedVirtualAddress(Context->ControlBuffer);
    logical = WdfCommonBufferGetAlignedLogicalAddress(Context->ControlBuffer);
    RtlZeroMemory(base, APPLE_BCM_WIFI_DMA_SIZE);
    request = (APPLE_BCM_WIFI_IOCTL_REQUEST *)base;
    completion = (APPLE_BCM_WIFI_IOCTL_COMPLETION *)(
        base + APPLE_BCM_WIFI_COMPLETION_OFFSET);
    AppleBcmWifiBuildIoctlRequest(
        request, 1, 1, APPLE_BCM_WIFI_TEST_COMMAND_ID,
        (ULONGLONG)logical.QuadPart + APPLE_BCM_WIFI_PAYLOAD_OFFSET,
        0, APPLE_BCM_WIFI_TEST_IDENTITY_SIZE);
    KeMemoryBarrier();
    AppleBcmWifiWrite32(Context->Bar0, APPLE_BCM_WIFI_TEST_REQUEST_LO,
                        logical.LowPart);
    AppleBcmWifiWrite32(Context->Bar0, APPLE_BCM_WIFI_TEST_REQUEST_HI,
                        logical.HighPart);
    AppleBcmWifiWrite32(Context->Bar0, APPLE_BCM_WIFI_TEST_DOORBELL_OFFSET, 1);
    status = AppleBcmWifiWait32(Context->Bar0,
                                APPLE_BCM_WIFI_TEST_STATUS,
                                APPLE_BCM_WIFI_TEST_COMPLETE, 1000);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "synthetic bootstrap timed out waiting for doorbell "
                "completion (0x%08lx)\n",
                status);
        return status;
    }
    KeMemoryBarrier();
    if (!AppleBcmWifiParseIoctlCompletion(completion, 1, &firmwareStatus,
                                           &responseLength, NULL) ||
        firmwareStatus != 0 ||
        responseLength != APPLE_BCM_WIFI_TEST_IDENTITY_SIZE ||
        RtlCompareMemory(base + APPLE_BCM_WIFI_PAYLOAD_OFFSET,
                         expectedIdentity, sizeof(expectedIdentity)) !=
            sizeof(expectedIdentity)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "synthetic bootstrap identity/completion mismatch "
                "(fw-status=%u resp-len=%u)\n",
                firmwareStatus, responseLength);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    WIFI_LOG(DPFLTR_INFO_LEVEL, "%s",
            "synthetic bootstrap identity exchange succeeded\n");
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * File I/O (manifest + blob loading)
 * ========================================================================== */

static NTSTATUS
AppleBcmWifiReadFile(PCUNICODE_STRING Path, ULONG MaxSize, PUCHAR *Buffer,
                     ULONG *Length)
{
    OBJECT_ATTRIBUTES objectAttributes;
    IO_STATUS_BLOCK ioStatus;
    HANDLE fileHandle = NULL;
    FILE_STANDARD_INFORMATION info;
    PUCHAR buffer;
    NTSTATUS status;

    *Buffer = NULL;
    *Length = 0;

    InitializeObjectAttributes(&objectAttributes, (PUNICODE_STRING)Path,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL,
                               NULL);
    status = ZwCreateFile(&fileHandle, GENERIC_READ | SYNCHRONIZE,
                          &objectAttributes, &ioStatus, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                          NULL, 0);
    if (!NT_SUCCESS(status))
        return status;

    status = ZwQueryInformationFile(fileHandle, &ioStatus, &info, sizeof(info),
                                    FileStandardInformation);
    if (!NT_SUCCESS(status)) {
        ZwClose(fileHandle);
        return status;
    }
    if (info.EndOfFile.QuadPart <= 0 ||
        (ULONGLONG)info.EndOfFile.QuadPart > (ULONGLONG)MaxSize) {
        ZwClose(fileHandle);
        return STATUS_FILE_TOO_LARGE;
    }

    buffer = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                     (SIZE_T)info.EndOfFile.QuadPart,
                                     APPLE_BCM_WIFI_POOL_TAG);
    if (buffer == NULL) {
        ZwClose(fileHandle);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = ZwReadFile(fileHandle, NULL, NULL, NULL, &ioStatus, buffer,
                        (ULONG)info.EndOfFile.QuadPart, NULL, NULL);
    ZwClose(fileHandle);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(buffer, APPLE_BCM_WIFI_POOL_TAG);
        return status;
    }

    *Buffer = buffer;
    *Length = (ULONG)ioStatus.Information;
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmWifiOpenManifestPathString(WDFDEVICE Device, WDFSTRING *StringOut)
{
    DECLARE_CONST_UNICODE_STRING(valueName, APPLE_BCM_WIFI_REG_MANIFEST_PATH);
    WDFKEY key;
    NTSTATUS status;

    *StringOut = NULL;
    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
        return status;
    status = WdfStringCreate(NULL, WDF_NO_OBJECT_ATTRIBUTES, StringOut);
    if (!NT_SUCCESS(status)) {
        WdfRegistryClose(key);
        return status;
    }
    status = WdfRegistryQueryString(key, &valueName, *StringOut);
    WdfRegistryClose(key);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(*StringOut);
        *StringOut = NULL;
    }
    return status;
}

static NTSTATUS
AppleBcmWifiOpenBlobPath(const char *AnsiPath, PUNICODE_STRING Out)
{
    ANSI_STRING ansi;

    RtlInitAnsiString(&ansi, AnsiPath);
    return RtlAnsiStringToUnicodeString(Out, &ansi, TRUE);
}

/*
 * Reads the manifest JSON referenced by the device's "ManifestPath"
 * registry value (an NT-form path, e.g. "\??\C:\wireless\manifest.json";
 * this driver does not attempt DOS-to-NT path translation), validates it
 * against the schema-2 contract, cross-checks its captured OTP identity
 * against this unit's own live OTP read (never load a package captured
 * from a different unit), and hash-verifies every Wi-Fi-role blob file it
 * references. This never writes the blob bytes into the device -- see
 * README.md for exactly how far the physical path goes and why.
 *
 * *Configured is set to FALSE (with a STATUS_SUCCESS return) only when
 * "ManifestPath" itself is absent/unreadable -- that is a normal,
 * non-failing state ("no package staged yet"), and is kept strictly
 * distinct from "a path was configured but the file/manifest/hash is
 * wrong" (Configured=TRUE, a real failure status), since both can
 * otherwise surface the same NTSTATUS (e.g. STATUS_OBJECT_NAME_NOT_FOUND
 * from a missing registry value vs. a missing file) and must not be
 * conflated by the caller.
 */
static NTSTATUS
AppleBcmWifiLoadManifest(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                         PBOOLEAN Configured)
{
    static const enum apple_bcm_wifi_manifest_role kWifiRoles[] = {
        APPLE_BCM_WIFI_ROLE_WIFI_FIRMWARE,
        APPLE_BCM_WIFI_ROLE_WIFI_NVRAM,
        APPLE_BCM_WIFI_ROLE_WIFI_CLM,
        APPLE_BCM_WIFI_ROLE_WIFI_TXCAP,
        APPLE_BCM_WIFI_ROLE_WIFI_CALIBRATION_MSF,
    };
    WDFSTRING pathString = NULL;
    UNICODE_STRING path;
    PUCHAR manifestBuffer = NULL;
    ULONG manifestLength = 0;
    char error[APPLE_BCM_WIFI_MANIFEST_ERROR_MAX];
    NTSTATUS status;
    int parsed;
    size_t i;

    *Configured = FALSE;
    status = AppleBcmWifiOpenManifestPathString(Context->Device, &pathString);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "no ManifestPath configured (0x%08lx); firmware manifest "
                "consumption stays disabled\n",
                status);
        return STATUS_SUCCESS;
    }
    *Configured = TRUE;
    WdfStringGetUnicodeString(pathString, &path);

    /*
     * TRIM THE REG_SZ TERMINATOR BEFORE THE PATH IS USED.
     *
     * WdfRegistryQueryString()'s contract does not state whether the
     * UNICODE_STRING it produces counts the value's terminating NUL inside
     * Length; the KMDF 1.33 header this driver builds against declares only
     * the prototype, and the behaviour lives in Wdf01000.sys. If it does,
     * every ZwCreateFile below is asked to open "...\manifest.json\0" -- a
     * name that does not exist -- and the failure is INVISIBLE, because
     * "%wZ" stops printing at the NUL and logs the broken name identically
     * to the correct one.
     *
     * Rather than depend on an unstated contract, trim and say what was
     * trimmed. The reported-vs-used character counts in the log below settle
     * the question on one boot, for both this driver and AppleBcmBluetooth,
     * which has the same pattern.
     */
    {
        USHORT reportedChars = (USHORT)(path.Length / sizeof(WCHAR));

        while (path.Length >= sizeof(WCHAR) &&
               path.Buffer[(path.Length / sizeof(WCHAR)) - 1] == L'\0')
            path.Length = (USHORT)(path.Length - sizeof(WCHAR));

        if (path.Length == 0) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                    "ManifestPath is present but empty once its REG_SZ "
                    "terminator is trimmed\n");
            WdfObjectDelete(pathString);
            return STATUS_OBJECT_NAME_INVALID;
        }
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "ManifestPath = %wZ (WDF reported %u code units, %u after "
                "trimming trailing NULs)\n",
                &path, reportedChars,
                (USHORT)(path.Length / sizeof(WCHAR)));
        /*
         * The path must be NT object-manager form (\??\C:\... or \DosDevices
         * \...). A Win32-form "C:\NTASI\wireless\manifest.json" is not
         * openable by ZwCreateFile without a RootDirectory, and would fail
         * with a generic name error that reads like "the file is missing".
         */
        if (path.Length < 2 * sizeof(WCHAR) || path.Buffer[0] != L'\\') {
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                    "ManifestPath %wZ is not an NT object-manager path; it "
                    "must start with \\??\\ (e.g. \\??\\C:\\NTASI\\wireless\\"
                    "manifest.json), not a Win32 drive letter\n",
                    &path);
            WdfObjectDelete(pathString);
            return STATUS_OBJECT_PATH_SYNTAX_BAD;
        }
    }

    status = AppleBcmWifiReadFile(&path, APPLE_BCM_WIFI_MANIFEST_MAX_FILE_SIZE,
                                  &manifestBuffer, &manifestLength);
    WdfObjectDelete(pathString);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "failed to read the manifest file (0x%08lx)\n", status);
        return status;
    }

    RtlZeroMemory(error, sizeof(error));
    {
        struct apple_bcm_wifi_adt_identity liveId;
        BOOLEAN haveLiveId = AppleBcmWifiReadLiveAdtIdentity(&liveId);
        parsed = AppleBcmWifiManifestParseForMachine(
            (const char *)manifestBuffer, manifestLength,
            haveLiveId ? &liveId : NULL, &Context->Manifest,
            error, sizeof(error));
    }
    ExFreePoolWithTag(manifestBuffer, APPLE_BCM_WIFI_POOL_TAG);
    if (!parsed) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "manifest failed validation: %s\n",
                error);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (Context->OtpIdentity.wifi_module[0] != '\0' &&
        (strcmp(Context->Manifest.otp_wifi_module,
                Context->OtpIdentity.wifi_module) != 0 ||
         strcmp(Context->Manifest.otp_wifi_vendor,
                Context->OtpIdentity.wifi_vendor) != 0 ||
         strcmp(Context->Manifest.otp_wifi_version,
                Context->OtpIdentity.wifi_version) != 0)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                "manifest OTP identity does not match this unit's live OTP "
                "read; refusing to use a package captured from a different "
                "unit\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (Context->ChipRevisionLetter != 0 &&
        (Context->Manifest.otp_wifi_chip_revision[0] & ~0x20) !=
            (Context->ChipRevisionLetter & ~0x20)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "manifest chip revision '%s' does not match this unit's "
                "live ChipCommon revision '%c'\n",
                Context->Manifest.otp_wifi_chip_revision,
                Context->ChipRevisionLetter);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (i = 0; i < ARRAYSIZE(kWifiRoles); i++) {
        const struct apple_bcm_wifi_manifest_file *file =
            AppleBcmWifiManifestGetFile(&Context->Manifest, kWifiRoles[i]);
        UNICODE_STRING blobPath;
        PUCHAR blobBuffer = NULL;
        ULONG blobLength = 0;

        if (file == NULL) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                    "manifest is missing a required Wi-Fi role\n");
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        status = AppleBcmWifiOpenBlobPath(file->path, &blobPath);
        if (!NT_SUCCESS(status)) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                    "cannot convert manifest path for role %Iu (0x%08lx)\n",
                    i, status);
            return status;
        }
        status = AppleBcmWifiReadFile(&blobPath,
                                      APPLE_BCM_WIFI_BLOB_MAX_FILE_SIZE,
                                      &blobBuffer, &blobLength);
        RtlFreeUnicodeString(&blobPath);
        if (!NT_SUCCESS(status)) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                    "cannot read manifest blob for role %Iu (0x%08lx)\n", i,
                    status);
            return status;
        }
        if (!AppleBcmWifiManifestVerifyRole(file, blobBuffer, blobLength)) {
            ExFreePoolWithTag(blobBuffer, APPLE_BCM_WIFI_POOL_TAG);
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                    "manifest blob hash mismatch for role %Iu (%s)\n", i,
                    file->source_name);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "manifest role verified: %s (%lu bytes)\n",
                file->source_name, blobLength);
        ExFreePoolWithTag(blobBuffer, APPLE_BCM_WIFI_POOL_TAG);
    }

    Context->ManifestLoaded = TRUE;
    return STATUS_SUCCESS;
}

/*
 * Re-read one manifest role's blob and re-verify its SHA-256 before handing
 * the bytes to the device.
 *
 * AppleBcmWifiLoadManifest() already hash-verified every Wi-Fi role at
 * bring-up, but it freed each buffer immediately rather than holding tens of
 * megabytes of pool for the whole start path. So the two blobs that actually
 * get pushed into the chip are re-read here -- and re-verified, not merely
 * re-read. Verifying twice is cheap next to a firmware download, and it means
 * the bytes that reach the TCM are the bytes that were hashed, with no window
 * in between in which the file could have changed.
 */
static NTSTATUS
AppleBcmWifiLoadVerifiedBlob(const struct apple_bcm_wifi_manifest_file *File,
                             PUCHAR *Buffer, PULONG Length)
{
    UNICODE_STRING blobPath;
    NTSTATUS status;

    *Buffer = NULL;
    *Length = 0;
    if (File == NULL || !File->present)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    status = AppleBcmWifiOpenBlobPath(File->path, &blobPath);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmWifiReadFile(&blobPath, APPLE_BCM_WIFI_BLOB_MAX_FILE_SIZE,
                                  Buffer, Length);
    RtlFreeUnicodeString(&blobPath);
    if (!NT_SUCCESS(status))
        return status;

    if (!AppleBcmWifiManifestVerifyRole(File, *Buffer, *Length)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "blob %s failed its manifest SHA-256 on re-read; refusing to "
                "push unverified bytes into the chip\n",
                File->source_name);
        ExFreePoolWithTag(*Buffer, APPLE_BCM_WIFI_POOL_TAG);
        *Buffer = NULL;
        *Length = 0;
        return STATUS_DEVICE_DATA_ERROR;
    }
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * PCI config-space access + backplane/EROM/OTP discovery (physical only)
 * ========================================================================== */

static NTSTATUS
AppleBcmWifiAcquireBusInterface(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    NTSTATUS status;

    status = WdfFdoQueryForInterface(
        Context->Device, &AppleBcmWifiGuidBusInterfaceStandard,
        (PINTERFACE)&Context->BusInterface, sizeof(Context->BusInterface), 1,
        NULL);
    if (NT_SUCCESS(status))
        Context->BusInterfaceAcquired = TRUE;
    return status;
}

static VOID
AppleBcmWifiReleaseBusInterface(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    if (Context->BusInterfaceAcquired &&
        Context->BusInterface.InterfaceDereference != NULL) {
        Context->BusInterface.InterfaceDereference(Context->BusInterface.Context);
    }
    Context->BusInterfaceAcquired = FALSE;
}

/*
 * PCI config-space access, the dynamic BAR0 backplane window, and chip
 * identification now live in AppleBcmWifiHardware.c so that the bring-up
 * engine and the OTP reader share ONE implementation of the config-0x80
 * windowing rule. AppleBcmWifiDiscoverBackplane() has been replaced by
 * AppleBcmWifiHwIdentify(), which additionally walks the EROM for the cores
 * firmware download needs, selects the PCIe2 register layout from the live
 * core revision, and establishes the firmware RAM window.
 */

/*
 * ==========================================================================
 * Wi-Fi OTP -- and the read that froze the guest.
 * ==========================================================================
 *
 * WHAT THIS USED TO DO, AND WHAT IT COST.
 *
 * It read a full 4 KiB page at a hard-coded backplane address:
 *
 *     AppleBcmWifiReadBackplaneBytes(Context,
 *         APPLE_BCM_WIFI_GCI_CORE_BASE + 0x1000,   // == 0x18011000
 *         page, 0x1000);
 *
 * MEASURED on J414s, 2026-07-31: partway through that page the endpoint
 * stopped answering. The read at BAR0 + 0x800 -- backplane 0x18011800, with
 * config 0x80 holding 0x18011000, both confirmed by reading the frozen
 * machine's config space -- was an Unsupported Request, which on this SoC is
 * a synchronous external abort (ESR 0x92000010, EC 0x24, DFSC 0b010000).
 * m1n1's hypervisor trapped it and the entire Windows guest stopped. The same
 * address had already put this machine into an exception loop TWICE at the
 * m1n1 proxy while capturing OTP offline.
 *
 * Neither the address nor the length was ever evidence-backed.
 * the m1n1 OTP capture path says so in its own module docstring:
 * "the GCI location below is a documented hypothesis set, not settled fact".
 *
 * WHAT THE REFERENCE DRIVER ACTUALLY DOES.
 *
 * brcmf_pcie_read_otp() (pcie.c:2045-2127 in the Asahi tree at
 * .../linux-yuka-m5/.../brcmfmac/pcie.c) dispatches on the chip id, and for
 * the nearest supported part reads 0x170 SIXTEEN-BIT words from GCI + 0x113c
 * -- 0x2e0 bytes. The old page read therefore began 0x13c bytes before that
 * region and ran 0xbe4 bytes past its end; 0x18011800 is 0x3e4 bytes beyond
 * anything the reference ever touches.
 *
 * And for BCM4388 the reference reads NOTHING:
 *
 *     default:
 *             /​* OTP not supported on this chip *​/
 *             return 0;
 *
 * devinfo->otp.valid stays false and the Apple firmware-selection path at
 * pcie.c:2262-2265 is skipped. That is the behaviour this driver now has.
 *
 * WHY NOT PROGRAM THE hci_bcm4377 VENDOR WINDOWS INSTEAD?
 *
 * Because no reference does that on the Wi-Fi function. bcm4377_init_cfg()'s
 * config 0x70/0x74/0x78/0x84/0x88 writes are the BLUETOOTH function's
 * (drivers/AppleBcmBluetooth owns them, and the OTP capture tool applies them
 * only to fn1 -- capture_wifi() deliberately does not). brcmfmac writes only
 * 0x80 and 0x70 on fn0. Writing 0x84 on fn0 would repoint the BAR2/TCM
 * aperture the firmware download depends on. Following Asahi here means not
 * inventing a scheme; and it costs nothing, because the selectors this driver
 * needs are already carried by the Bluetooth OTP's SYS_VENDOR section.
 *
 * The identity is left empty when the chip has no OTP region, which the
 * manifest cross-check in AppleBcmWifiLoadManifest() already tolerates: it
 * only compares when wifi_module[0] != '\0'.
 */
static NTSTATUS
AppleBcmWifiReadWifiOtp(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    struct apple_bcm_wifi_otp_plan plan;
    uint32_t backplaneAddress = 0;
    uint32_t byteCount = 0;
    PUCHAR region;
    NTSTATUS status;

    RtlZeroMemory(&Context->OtpIdentity, sizeof(Context->OtpIdentity));

    if (!AppleBcmWifiOtpPlanForChip(Context->ChipCommonId, &plan)) {
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "chip 0x%04lx has no OTP region in brcmf_pcie_read_otp()'s "
                "table, so none is read -- exactly as brcmfmac returns 0 and "
                "leaves otp.valid false. Firmware selection falls back to the "
                "manifest, whose selectors come from the Bluetooth OTP\n",
                Context->ChipCommonId & 0xffffu);
        Context->StartTelemetry.backplane_detail =
            (uint32_t)APPLE_BCM_WIFI_BACKPLANE_OTP_CHIP_UNSUPPORTED;
        Context->StartTelemetry.otp_detail =
            (uint32_t)APPLE_BCM_WIFI_BACKPLANE_OTP_CHIP_UNSUPPORTED;
        return STATUS_SUCCESS;
    }

    if (!AppleBcmWifiOtpResolveRegion(&Context->Erom, &plan, &backplaneAddress,
                                      &byteCount)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "chip 0x%04lx wants its OTP in core 0x%03x, which the EROM "
                "walk did not enumerate; its base address is unknown and no "
                "read may be guessed at (brcmfmac: \"No OTP core\")\n",
                Context->ChipCommonId & 0xffffu, plan.core_id);
        Context->StartTelemetry.backplane_detail =
            (uint32_t)APPLE_BCM_WIFI_BACKPLANE_OTP_CORE_MISSING;
        Context->StartTelemetry.otp_detail =
            (uint32_t)APPLE_BCM_WIFI_BACKPLANE_OTP_CORE_MISSING;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    region = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, byteCount,
                                     APPLE_BCM_WIFI_POOL_TAG);
    if (region == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    WIFI_LOG(DPFLTR_INFO_LEVEL,
            "reading %lu OTP word(s) at backplane 0x%08lx (core 0x%03x + "
            "0x%lx)\n",
            plan.word_count, backplaneAddress, plan.core_id, plan.core_offset);
    status = AppleBcmWifiReadBackplaneOtpWords16(Context, backplaneAddress,
                                                 region, byteCount);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "OTP read failed (0x%08lx)\n", status);
        ExFreePoolWithTag(region, APPLE_BCM_WIFI_POOL_TAG);
        return status;
    }

    /*
     * Record the first four words RAW, before any parse. On 2026-08-01 the
     * whole OTP question was unanswerable offline: otp_status read 0 and the
     * identity strings were empty, and there was no way to tell "the region
     * is not answering" from "the region answered and the TLV walk did not
     * find a SYS_VENDOR section" from "the read was never issued" -- which is
     * what had actually happened. 0xffffffff here is an aperture that is not
     * decoding; 0x00000000 is a region that is decoding and empty; anything
     * else is data the parser can be argued with about.
     */
    {
        ULONG word;
        ULONG available = byteCount / 4u;

        for (word = 0;
             word < RTL_NUMBER_OF(Context->StartTelemetry.otp_first_words) &&
             word < available;
             word++) {
            Context->StartTelemetry.otp_first_words[word] =
                (uint32_t)region[word * 4u] |
                ((uint32_t)region[word * 4u + 1u] << 8) |
                ((uint32_t)region[word * 4u + 2u] << 16) |
                ((uint32_t)region[word * 4u + 3u] << 24);
        }
    }

    if (!AppleBcmWifiParseWifiOtpPage(region, byteCount,
                                      &Context->OtpIdentity)) {
        /*
         * DELIBERATE DEVIATION FROM UPSTREAM, and a deliberate softening of
         * this driver's own previous behaviour.
         *
         * brcmf_pcie_setup() treats a failed OTP parse as fatal, and so did
         * this function. But the 4388 OTP window (GCI +0x115c, 0x150 words,
         * asahi pcie.c:2429-2433) has never once been read on this machine --
         * the plan table had no 4388 entry until today, so the access below
         * is new hardware behaviour on a path that currently reaches stage 10.
         * Making a brand-new read fatal would trade a firmware-download
         * failure that is understood for an OTP failure that is not, and cost
         * a boot to learn nothing.
         *
         * So: the identity is left empty (which the manifest cross-check in
         * AppleBcmWifiLoadManifest() already tolerates -- it only compares
         * when wifi_module[0] != '\0'), the refusal is named in
         * backplane_detail and otp_detail, and the raw words recorded above
         * say whether the region answered at all. If the next boot shows a
         * region that reads real data, this can become fatal in one line.
         */
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "no unique parseable Wi-Fi SYS_VENDOR TLV in the 0x%lx-byte "
                "OTP region at backplane 0x%08lx (first words 0x%08lx "
                "0x%08lx 0x%08lx 0x%08lx). The board selectors fall back to "
                "the manifest's captured identity, and the manifest-vs-OTP "
                "cross-check does NOT run -- nothing is verifying that the "
                "staged firmware belongs to this unit\n",
                byteCount, backplaneAddress,
                (ULONG)Context->StartTelemetry.otp_first_words[0],
                (ULONG)Context->StartTelemetry.otp_first_words[1],
                (ULONG)Context->StartTelemetry.otp_first_words[2],
                (ULONG)Context->StartTelemetry.otp_first_words[3]);
        Context->StartTelemetry.otp_detail =
            (uint32_t)APPLE_BCM_WIFI_BACKPLANE_OTP_PARSE_FAILED;
        Context->StartTelemetry.backplane_detail =
            (uint32_t)APPLE_BCM_WIFI_BACKPLANE_OTP_PARSE_FAILED;
        RtlZeroMemory(&Context->OtpIdentity, sizeof(Context->OtpIdentity));
        ExFreePoolWithTag(region, APPLE_BCM_WIFI_POOL_TAG);
        return STATUS_SUCCESS;
    }
    ExFreePoolWithTag(region, APPLE_BCM_WIFI_POOL_TAG);
    Context->StartTelemetry.otp_detail =
        (uint32_t)APPLE_BCM_WIFI_BACKPLANE_OK;

    WIFI_LOG(DPFLTR_INFO_LEVEL,
            "Wi-Fi OTP: module=%s vendor=%s version=%s (tlv-offset=0x%lx)\n",
            Context->OtpIdentity.wifi_module, Context->OtpIdentity.wifi_vendor,
            Context->OtpIdentity.wifi_version,
            (ULONG)Context->OtpIdentity.tlv_offset);
    return STATUS_SUCCESS;
}

/*
 * Acquire the DART client slot and map the single DMA arena.
 *
 * AppleDart.sys now publishes the reconciled client interface
 * (drivers/AppleBcmCommon/AppleDartClientAbi.h), so this is a real operation
 * rather than the hard stop it used to be. It still fails closed: it never
 * fabricates a token, never invents an IOVA, and never proceeds on a mapping
 * that ntasi_dart_client_validate_map_reply() did not independently accept
 * against the partition the provider itself reported.
 *
 * Wi-Fi is RID 0x100 on SID 1. Bluetooth is RID 0x101 on the SAME SID 1 --
 * MEASURED: they are fn0 and fn1 of one physical PCIe device (bus1:dev0), and
 * pcie0's `iommu-map-mask = <0xff00>` drops the device and function bits, so
 * the hardware genuinely puts both on one stream with one page table. The
 * provider keeps them in separate IOVA accounting partitions inside that
 * shared table, and either function may start first.
 */
static NTSTATUS
AppleBcmWifiAcquireDartClient(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    NTSTATUS status;

    status = AppleBcmDartClientOpen(Context->Device, &Context->DartClient,
                                    "AppleBcmWifi");
    if (!NT_SUCCESS(status))
        return status;

    if (AppleBcmWifiIsDartBypass(Context->Device) &&
        (Context->ChipCommonId & 0xffffu) == APPLE_BCM_WIFI_CHIP_ID_4387) {
        AppleBcmDartClientSetBypassTarget(
            &Context->DartClient, APPLE_BCM_DART_T6000_APCIE0_PA,
            APPLE_T6000_DART_WIFI_SID,
            (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T6000);
    }

    status = AppleBcmDartClientAcquire(&Context->DartClient,
                                       NTASI_DART_CLIENT_WIFI_RID,
                                       NTASI_DART_CLIENT_SID,
                                       "AppleBcmWifi");
    if (!NT_SUCCESS(status)) {
        AppleBcmDartClientClose(&Context->DartClient, "AppleBcmWifi");
        return status;
    }

    status = AppleBcmDartArenaCreate(&Context->DartClient, &Context->Arena,
                                     APPLE_BCM_WIFI_ARENA_BYTES,
                                     "AppleBcmWifi");
    if (!NT_SUCCESS(status)) {
        AppleBcmDartClientClose(&Context->DartClient, "AppleBcmWifi");
        return status;
    }

    WIFI_LOG(DPFLTR_INFO_LEVEL,
            "DART arena ready: %lu KiB at iova 0x%llx\n",
            (ULONG)(Context->Arena.Length / 1024u),
            (unsigned long long)Context->Arena.Iova);
    return STATUS_SUCCESS;
}

static VOID
AppleBcmWifiReleaseDartClient(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    AppleBcmDartArenaDestroy(&Context->DartClient, &Context->Arena,
                             "AppleBcmWifi");
    AppleBcmDartClientClose(&Context->DartClient, "AppleBcmWifi");
    Context->DartClientActive = FALSE;
}

/* ==========================================================================
 * Interrupt handling (physical only)
 *
 * drivers/AppleBcmWifi/README.md requires: "A measured per-function
 * status source must let the ISR positively identify, mask, and acknowledge
 * its own interrupt. Unknown semantics mean the ISR must return FALSE;
 * copying an offset from a related chip is forbidden."
 *
 * That requirement is now MET rather than deferred, and not by copying from a
 * related chip:
 *
 *   - The status/mask/ack registers are the PCIe2 core's MAILBOXINT /
 *     MAILBOXMASK pair. brcmfmac selects between two layouts purely on the
 *     PCIe2 core revision (pcie.c:2473-2477), and this driver evaluates that
 *     same gate against the revision it reads out of the LIVE EROM -- see
 *     AppleBcmWifiHwIdentify(). Nothing assumes which chip this is.
 *   - Positive identification: the ISR claims the interrupt only when
 *     MAILBOXINT reads nonzero AND at least one bit it understands (a D2H
 *     doorbell, or FN0 on the legacy layout) is set. A nonzero status with no
 *     understood bit is left unclaimed so a sharing partner is not masked.
 *   - Acknowledge is write-1-to-clear of the same register, exactly as
 *     brcmf_pcie_isr_thread() does (pcie.c:947-950).
 *
 * MSI delivery is not yet active on this platform. The ISR is therefore
 * written to be correct when it does arrive, while every wait in the bring-up
 * path is independently bounded and falls back to explicit, logged polling --
 * so a missing interrupt produces a diagnosable timeout, never a hang and
 * never a false success. AppleBcmWifiHwStop() reports the final claimed /
 * spurious / DPC counts so "no interrupt ever arrived" is recorded as a fact.
 * ========================================================================== */

BOOLEAN
AppleBcmWifiEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageId)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetContext(WdfInterruptGetDevice(Interrupt));

    UNREFERENCED_PARAMETER(MessageId);

    if (!AppleBcmWifiHwIsr(
            context,
            (BOOLEAN)(context->InterruptFacts.ConnectedMessageSignaled ||
                      (!context->InterruptFacts.ConnectedInfoValid &&
                       context->InterruptFacts.ResourceMessageSignaled))))
        return FALSE;
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID
AppleBcmWifiEvtInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetContext(WdfInterruptGetDevice(Interrupt));

    UNREFERENCED_PARAMETER(AssociatedObject);
    AppleBcmWifiHwDpc(context);
}

/* ==========================================================================
 * The PASSIVE-LEVEL completion-ring poll fallback.
 *
 * Mirrored from the MEASURED AppleBcmBluetooth design rather than invented:
 * on this platform MSI has never delivered (Bluetooth's live record:
 * InterruptCount=0, DrainFromDpc=0, PolledFallbackUsed=1, DrainFromTimer=
 * 4514 -- the radio works BECAUSE a timer drains its rings), and Wi-Fi's own
 * bounded waits only poll while an IOCTL is in flight, so without this timer
 * every unsolicited completion -- scan results, firmware events, RX -- sits
 * in the ring until the next command happens by.
 *
 * The callback runs at PASSIVE_LEVEL because on the backplane TCM backend a
 * ring-index access is a config-space window move; KMDF refuses periodic
 * passive timers, so the timer is one-shot and re-arms itself, and
 * PollStopping closes the stop-vs-re-arm race a periodic timer never has.
 * ========================================================================== */

static EVT_WDF_WORKITEM AppleBcmWifiEvtPollWorkItem;

/*
 * Bluetooth's clamp, semantics preserved exactly: an ABSENT value answers the
 * ACTIVE default; a PRESENT value keeps 0 as 0 (so the caller can refuse it
 * by name) and is otherwise floored and capped.
 */
static ULONG
AppleBcmWifiClampPollIntervalMs(ULONG Requested, ULONG Present)
{
    if (!Present)
        return APPLE_BCM_WIFI_POLL_INTERVAL_DEFAULT_MS;
    if (Requested == 0)
        return 0;
    if (Requested < APPLE_BCM_WIFI_POLL_INTERVAL_FLOOR_MS)
        return APPLE_BCM_WIFI_POLL_INTERVAL_FLOOR_MS;
    if (Requested > APPLE_BCM_WIFI_POLL_INTERVAL_CAP_MS)
        return APPLE_BCM_WIFI_POLL_INTERVAL_CAP_MS;
    return Requested;
}

static ULONG
AppleBcmWifiReadDriverDword(WDFDEVICE Device, PCUNICODE_STRING Name,
                            ULONG Default, BOOLEAN *Present)
{
    WDFKEY key;
    ULONG value = Default;

    if (Present != NULL)
        *Present = FALSE;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DRIVER,
                                             KEY_READ,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return Default;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, Name, &value))) {
        if (Present != NULL)
            *Present = TRUE;
    } else {
        value = Default;
    }
    WdfRegistryClose(key);
    return value;
}

static VOID
AppleBcmWifiCreatePollTimer(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                            WDFDEVICE Device)
{
    DECLARE_CONST_UNICODE_STRING(pollName, L"PollIntervalMs");
    DECLARE_CONST_UNICODE_STRING(idleName, L"PollIdleIntervalMs");
    WDF_TIMER_CONFIG timerConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    BOOLEAN present = FALSE;
    ULONG requested;
    NTSTATUS status;

    requested = AppleBcmWifiReadDriverDword(
        Device, &pollName, APPLE_BCM_WIFI_POLL_INTERVAL_DEFAULT_MS, &present);
    Context->PollIntervalMs =
        AppleBcmWifiClampPollIntervalMs(requested, present ? 1u : 0u);
    /*
     * AN EXPLICIT PollIntervalMs=0 IS REFUSED, from day one. Bluetooth
     * learned this on hardware (2026-08-03): a stale 0 in the driver software
     * key -- which survives every INF reinstall -- silently disabled its
     * timer, and with MSI undelivered the radio then failed POST-START with
     * every start gate green. On a platform without interrupt delivery a
     * disabled poll is not a tuning choice, it is a deterministic datapath
     * failure wearing one. An operator who wants the slowest supportable
     * poll can ask for 1000.
     */
    if (Context->PollIntervalMs == 0) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "PollIntervalMs=0 is configured on this devnode and REFUSED: "
                "with MSI undelivered on this platform a disabled poll timer "
                "leaves unsolicited completions with no drain source at all "
                "(measured killing the Bluetooth radio post-start, "
                "2026-08-03). Running at the default %u ms instead\n",
                APPLE_BCM_WIFI_POLL_INTERVAL_DEFAULT_MS);
        Context->PollIntervalMs = APPLE_BCM_WIFI_POLL_INTERVAL_DEFAULT_MS;
    }
    /*
     * NOT routed through the clamp when ABSENT: the clamp answers the ACTIVE
     * default (32) for any absent value -- that is its contract with the
     * active knob -- and Bluetooth measured the composition silently
     * demoting 512 to 32 (its live record read PollIdleIntervalMs=32 with no
     * override anywhere in the hive). An explicit 0 stays honoured: "never
     * demote" only ever costs wakeups.
     */
    present = FALSE;
    requested = AppleBcmWifiReadDriverDword(
        Device, &idleName, APPLE_BCM_WIFI_POLL_IDLE_DEFAULT_MS, &present);
    Context->PollIdleIntervalMs =
        present ? AppleBcmWifiClampPollIntervalMs(requested, 1u)
                : APPLE_BCM_WIFI_POLL_IDLE_DEFAULT_MS;

    WIFI_LOG(DPFLTR_INFO_LEVEL, "poll fallback: %lu ms active, %lu ms idle\n",
            Context->PollIntervalMs, Context->PollIdleIntervalMs);

    /* One-shot, self-re-arming: KMDF refuses periodic passive timers, and
     * the callback must run at PASSIVE_LEVEL for the backplane TCM backend's
     * window moves. */
    WDF_TIMER_CONFIG_INIT(&timerConfig, AppleBcmWifiEvtPollTimer);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerConfig, &attributes, &Context->PollTimer);
    if (!NT_SUCCESS(status)) {
        /* Non-fatal, exactly as in Bluetooth: the bounded IOCTL waits still
         * poll, so bring-up completes; only unsolicited completions lose
         * their drain, and that is logged rather than fatal. */
        Context->PollTimer = NULL;
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "poll timer creation failed (0x%08lx); unsolicited "
                "completions (scan results, events, RX) will only be drained "
                "while an IOCTL wait is polling\n",
                status);
    }

    /* High-resolution adaptive polling backed by EX_TIMER_HIGH_RESOLUTION + a
     * PASSIVE_LEVEL WDFWORKITEM so datapath throughput is not capped by
     * Windows' 15.6 ms system clock tick. */
    {
        WDF_WORKITEM_CONFIG workConfig;
        WDF_OBJECT_ATTRIBUTES workAttrs;

        WDF_WORKITEM_CONFIG_INIT(&workConfig, AppleBcmWifiEvtPollWorkItem);
        workConfig.AutomaticSerialization = FALSE;
        WDF_OBJECT_ATTRIBUTES_INIT(&workAttrs);
        workAttrs.ParentObject = Device;
        if (!NT_SUCCESS(WdfWorkItemCreate(&workConfig, &workAttrs,
                                          &Context->PollWorkItem))) {
            Context->PollWorkItem = NULL;
        }
    }
}

/*
 * Screen off may stop the poll only where interrupts have proven to arrive.
 * MEASURED on J416s, where MSI never delivers: with the poll stopped nothing
 * drains the rings, Wi-Fi goes silent within a second, commands time out and
 * WiFiCx resets the device until Windows removes the adapter (code 43).
 */
static BOOLEAN
AppleBcmWifiPollPaused(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    return InterlockedCompareExchange(&Context->DisplayOff, 0, 0) != 0 &&
           InterlockedCompareExchange(&Context->Hardware.InterruptsClaimed, 0,
                                      0) > 0;
}

static BOOLEAN
AppleBcmWifiCanFastPollAtDispatch(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    return Context != NULL && !Context->SyntheticDevice &&
           (Context->ChipCommonId & 0xffffu) == APPLE_BCM_WIFI_CHIP_ID_4387 &&
           Context->LinkUp && Context->Hardware.RingsLive &&
           Context->Hardware.HostReady && Context->Hardware.DmaIndexMode &&
           (Context->Hardware.Pcie2WindowLatched ||
            Context->Hardware.FixedPcie2Verified) &&
           InterlockedCompareExchange(&Context->DisplayOff, 0, 0) == 0 &&
           InterlockedCompareExchange(&Context->RuntimeRecoveryInProgress, 0,
                                      0) == 0 &&
           !AppleBcmWifiHwBarGateIsClosed(Context);
}

static VOID
AppleBcmWifiArmHighResPollTimer(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                LONGLONG DueTime)
{
    if (!ExAcquireRundownProtection(&Context->PollTimerRundown))
        return;
    if (!Context->PollStopping && !AppleBcmWifiPollPaused(Context) &&
        Context->HighResPollTimer != NULL)
        (VOID)ExSetTimer(Context->HighResPollTimer, DueTime, 0, NULL);
    ExReleaseRundownProtection(&Context->PollTimerRundown);
}

static VOID
AppleBcmWifiPausePollTimerForDisplayOff(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    if (ExAcquireRundownProtection(&Context->PollTimerRundown)) {
        if (Context->HighResPollTimer != NULL)
            (VOID)ExCancelTimer(Context->HighResPollTimer, NULL);
        ExReleaseRundownProtection(&Context->PollTimerRundown);
    }
    if (Context->PollTimer != NULL)
        (VOID)WdfTimerStop(Context->PollTimer, FALSE);
}

static VOID
AppleBcmWifiResumePollTimerForDisplayOn(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    ULONG interval;

    if (!ExAcquireRundownProtection(&Context->PollTimerRundown))
        return;
    if (!Context->PollStopping && !AppleBcmWifiPollPaused(Context)) {
        interval = Context->PollTimerBackedOff ? Context->PollIdleIntervalMs
                                               : Context->PollIntervalMs;
        if (Context->HighResPollTimer != NULL) {
            LONGLONG dueTime =
                (Context->PollTimerBackedOff && interval != 0)
                    ? -((LONGLONG)interval * 10000LL)
                    : -10000LL;
            (VOID)InterlockedExchange(&Context->PollIdleStreak, 0);
            (VOID)InterlockedExchange(&Context->PollWorkItemOwnsRearm, 0);
            (VOID)ExSetTimer(Context->HighResPollTimer, dueTime, 0, NULL);
        } else if (Context->PollTimer != NULL && interval != 0) {
            (VOID)WdfTimerStart(Context->PollTimer,
                                WDF_REL_TIMEOUT_IN_MS(interval));
        }
    }
    ExReleaseRundownProtection(&Context->PollTimerRundown);
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kBcmWifiGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static NTSTATUS
AppleBcmWifiDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        (PAPPLE_BCM_WIFI_DEVICE_CONTEXT)Context;
    LONG off;
    LONG prev;

    if (context == NULL || SettingGuid == NULL || Value == NULL ||
        ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kBcmWifiGuidConsoleDisplayState,
                        sizeof(GUID)))
        return STATUS_SUCCESS;

    off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    prev = InterlockedExchange(&context->DisplayOff, off);

    if (off != 0) {
        if (prev == 0 && !context->SyntheticDevice && !context->PollStopping &&
            context->FirmwareReady && context->Hardware.HostReady &&
            context->Hardware.FirmwareRunning) {
            uint32_t pmFast = 2u; /* PM_FAST with 20 ms pm2_sleep_ret */
            (VOID)AppleBcmWifiHwSetIovarU32(context, "pm2_sleep_ret", 20u);
            (VOID)AppleBcmWifiHwIoctl(context, APPLE_BCM_WIFI_C_SET_PM,
                                      &pmFast, sizeof(pmFast), NULL, 0, NULL);
        }
        if (AppleBcmWifiPollPaused(context))
            AppleBcmWifiPausePollTimerForDisplayOff(context);
    } else if (prev != 0 && !context->PollStopping && context->FirmwareReady &&
               context->Hardware.FirmwareRunning) {
        AppleBcmWifiResumePollTimerForDisplayOn(context);
        if (!context->SyntheticDevice && context->Hardware.HostReady) {
            uint32_t pmOff = 0u; /* Restore low-latency PM_OFF when awake */
            (VOID)AppleBcmWifiHwIoctl(context, APPLE_BCM_WIFI_C_SET_PM,
                                      &pmOff, sizeof(pmOff), NULL, 0, NULL);
        }
    }
    return STATUS_SUCCESS;
}

static VOID
AppleBcmWifiHighResPollCallback(_In_ PEX_TIMER Timer,
                                _In_opt_ PVOID CallbackContext)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        (PAPPLE_BCM_WIFI_DEVICE_CONTEXT)CallbackContext;

    UNREFERENCED_PARAMETER(Timer);
    if (context == NULL ||
        !ExAcquireRundownProtection(&context->PollTimerRundown)) {
        return;
    }
    if (context->PollStopping || AppleBcmWifiPollPaused(context)) {
        ExReleaseRundownProtection(&context->PollTimerRundown);
        return;
    }
    if (AppleBcmWifiCanFastPollAtDispatch(context) &&
        context->HighResPollTimer != NULL) {
        LONG before = InterlockedCompareExchange(
            &context->Hardware.ServiceRingsMessages, 0, 0);
        LONG after;
        LONG drained;
        ULONG tick;
        LONGLONG dueTime;

        AppleBcmWifiHwServiceRings(context);
        after = InterlockedCompareExchange(
            &context->Hardware.ServiceRingsMessages, 0, 0);
        drained = after - before;
        tick = (ULONG)InterlockedIncrement(&context->PollTicks);
        if (InterlockedCompareExchange(&context->PendingPeerOp, 0, 0) !=
                APPLE_BCM_WIFI_PEER_OP_NONE ||
            InterlockedCompareExchange(&context->WdiTraceDirty, 0, 0) != 0 ||
            (tick & 511u) == 0u) {
            if (context->PollWorkItem != NULL)
                WdfWorkItemEnqueue(context->PollWorkItem);
        }
        if (!context->PollStopping && !AppleBcmWifiPollPaused(context)) {
            if (drained >= 8) {
                (VOID)InterlockedExchange(&context->PollIdleStreak, 0);
                dueTime = -1500LL; /* 150 us high-rate A-MPDU burst drain */
            } else if (drained > 0) {
                (VOID)InterlockedExchange(&context->PollIdleStreak, 0);
                dueTime = -2500LL; /* 250 us active datapath drain */
            } else {
                LONG streak = InterlockedIncrement(&context->PollIdleStreak);
                if (streak <= 100)
                    dueTime = -5000LL;  /* 500 us for ~50 ms */
                else if (streak <= 350)
                    dueTime = -10000LL; /* 1 ms warm tail for ~250 ms */
                else
                    dueTime = -20000LL; /* 2 ms linked idle */
            }
            (VOID)ExSetTimer(context->HighResPollTimer, dueTime, 0, NULL);
        }
        ExReleaseRundownProtection(&context->PollTimerRundown);
        return;
    }
    if (context->PollWorkItem != NULL) {
        (VOID)InterlockedExchange(&context->PollWorkItemOwnsRearm, 1);
        WdfWorkItemEnqueue(context->PollWorkItem);
    }
    ExReleaseRundownProtection(&context->PollTimerRundown);
}

static VOID
AppleBcmWifiRunPollTick(PAPPLE_BCM_WIFI_DEVICE_CONTEXT context,
                        BOOLEAN UseHighRes)
{
    ULONG interval;
    ULONG processed;
    LONG claimed;

    if (context->PollStopping || AppleBcmWifiPollPaused(context))
        return;
    (VOID)InterlockedIncrement(&context->PollTicks);
    processed = AppleBcmWifiHwPollService(context);

    /*
     * Apply any peer add/remove the link-state edge recorded. Done here because
     * this callback runs at PASSIVE_LEVEL (WdfExecutionLevelPassive) -- the only
     * level WifiAdapterAddPeer/RemovePeer permit -- and because a LINK event
     * drained by AppleBcmWifiHwPollService above lands the op in the same tick.
     */
    AppleBcmWifiServicePendingPeer(context);

    /*
     * Persist the WDI command trace (v52) at PASSIVE. EvtWifiDeviceSendCommand
     * runs up to DISPATCH_LEVEL, so the dispatch only updates the in-memory
     * counters/ledger and sets WdiTraceDirty; this passive timer is where they
     * reach the registry, so a stalled WiFiCx bring-up names the offending
     * command on the next telemetry read.
     */
    if (InterlockedExchange(&context->WdiTraceDirty, 0) != 0)
        AppleBcmWifiPublishTelemetry(context, TRUE,
                                     APPLE_BCM_WIFI_PUBLISH_SITE_WDI_DISPATCH);

    /*
     * A claimed mailbox interrupt does not prove that RX completions interrupt
     * too. On BCM4387 while linked, keep bounded completion polling active so
     * a 512 ms watchdog cannot stall TCP before missed polls accumulate.
     */
    if ((context->ChipCommonId & 0xffffu) == APPLE_BCM_WIFI_CHIP_ID_4387 &&
        context->LinkUp) {
        context->PollTimerBackedOff = FALSE;
        context->PollNoMsiMsgStreak = 0;
        context->PollLastInterruptsClaimed =
            InterlockedCompareExchange(&context->Hardware.InterruptsClaimed,
                                       0, 0);
        interval = min(context->PollIntervalMs, 4u);
        if (processed >= 8u) {
            ULONG pass;
            for (pass = 0; pass < 3u && !context->PollStopping; ++pass) {
                ULONG more = AppleBcmWifiHwPollService(context);
                processed += more;
                if (more < 8u)
                    break;
            }
        }
    } else {
        claimed = InterlockedCompareExchange(&context->Hardware.InterruptsClaimed,
                                             0, 0);
        if (context->PollIdleIntervalMs != 0 &&
            claimed > context->PollLastInterruptsClaimed) {
            context->PollLastInterruptsClaimed = claimed;
            context->PollNoMsiMsgStreak = 0;
            if (!context->PollTimerBackedOff) {
                context->PollTimerBackedOff = TRUE;
                WIFI_LOG(DPFLTR_INFO_LEVEL,
                        "MSI delivery confirmed (%ld claimed); the completion-ring "
                        "poll backs off from %lu ms to %lu ms\n",
                        claimed, context->PollIntervalMs,
                        context->PollIdleIntervalMs);
            }
        } else if (processed != 0 && context->PollTimerBackedOff) {
            if (++context->PollNoMsiMsgStreak >= 8u) {
                context->PollTimerBackedOff = FALSE;
                context->PollNoMsiMsgStreak = 0;
                WIFI_LOG(DPFLTR_INFO_LEVEL,
                        "poll drained %lu messages with no new MSI (%ld claimed); "
                        "restoring active poll interval %lu ms\n",
                        processed, claimed, context->PollIntervalMs);
            }
        } else if (processed == 0) {
            context->PollNoMsiMsgStreak = 0;
        }
        interval = context->PollTimerBackedOff ? context->PollIdleIntervalMs
                                               : context->PollIntervalMs;
    }
    if (context->PollStopping || AppleBcmWifiPollPaused(context))
        return;

    if (UseHighRes) {
        BOOLEAN ownsRearm =
            InterlockedExchange(&context->PollWorkItemOwnsRearm, 0) != 0;
        LONGLONG dueTime;
        if (AppleBcmWifiCanFastPollAtDispatch(context)) {
            if (!ownsRearm)
                return;
            (VOID)InterlockedExchange(&context->PollIdleStreak, 0);
            dueTime = -2500LL;
        } else if (context->PollTimerBackedOff) {
            dueTime = -((LONGLONG)interval * 10000LL);
        } else if (processed > 0) {
            (VOID)InterlockedExchange(&context->PollIdleStreak, 0);
            dueTime = -5000LL; /* 500 us while packets are flowing */
        } else {
            LONG streak = InterlockedIncrement(&context->PollIdleStreak);
            if (streak <= 50)
                dueTime = -10000LL; /* 1 ms warm tail for ~50 ms */
            else
                dueTime = -((LONGLONG)interval * 10000LL);
        }
        AppleBcmWifiArmHighResPollTimer(context, dueTime);
    } else if (context->PollTimer != NULL) {
        (VOID)WdfTimerStart(context->PollTimer,
                            WDF_REL_TIMEOUT_IN_MS(interval));
    }
}

static VOID
AppleBcmWifiEvtPollWorkItem(_In_ WDFWORKITEM WorkItem)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetContext(WdfWorkItemGetParentObject(WorkItem));

    AppleBcmWifiRunPollTick(context, TRUE);
}

static VOID
AppleBcmWifiStartPollTimer(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    Context->PollStopping = FALSE;
    (VOID)InterlockedExchange(&Context->PollIdleStreak, 0);
    (VOID)InterlockedExchange(&Context->PollWorkItemOwnsRearm, 0);
    if (Context->PollWorkItem != NULL && Context->HighResPollTimer == NULL) {
        Context->HighResPollTimer = ExAllocateTimer(
            AppleBcmWifiHighResPollCallback, Context,
            EX_TIMER_HIGH_RESOLUTION);
    }
    if (Context->PollTimerRundownWaited) {
        ExReInitializeRundownProtection(&Context->PollTimerRundown);
        Context->PollTimerRundownWaited = FALSE;
    }
    if (AppleBcmWifiPollPaused(Context))
        return;
    if (Context->HighResPollTimer != NULL) {
        AppleBcmWifiArmHighResPollTimer(Context, -10000LL);
        WIFI_LOG(DPFLTR_INFO_LEVEL, "%s",
                "completion-ring adaptive high-res poll started (0.5ms active / 32ms idle)\n");
        return;
    }
    if (Context->PollTimer == NULL)
        return;
    (VOID)WdfTimerStart(Context->PollTimer,
                        WDF_REL_TIMEOUT_IN_MS(Context->PollIntervalMs));
    WIFI_LOG(DPFLTR_INFO_LEVEL,
            "completion-ring poll started at %lu ms\n",
            Context->PollIntervalMs);
}

/* PASSIVE_LEVEL only (ExDeleteTimer / WdfWorkItemFlush / WdfTimerStop with
 * wait). Idempotent. */
static VOID
AppleBcmWifiStopPollTimer(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PEX_TIMER highResTimer;

    /* Order matters:
     *   1. Mark PollStopping and run down PollTimerRundown so every
     *      concurrent ExSetTimer caller (TX advance / PollWorkItem /
     *      DisplayStateCallback) and HighResPollCallback DPC exits and no
     *      new one can enter.
     *   2. Delete HighResPollTimer with Cancel=TRUE, Wait=TRUE so no
     *      callback can fire or enqueue PollWorkItem afterwards.
     *   3. Flush PollWorkItem and stop the fallback WDFTIMER. */
    Context->PollStopping = TRUE;
    if (!Context->PollTimerRundownWaited) {
        ExWaitForRundownProtectionRelease(&Context->PollTimerRundown);
        ExRundownCompleted(&Context->PollTimerRundown);
        Context->PollTimerRundownWaited = TRUE;
    }
    highResTimer = Context->HighResPollTimer;
    Context->HighResPollTimer = NULL;
    if (highResTimer != NULL)
        (VOID)ExDeleteTimer(highResTimer, TRUE, TRUE, NULL);
    if (Context->PollWorkItem != NULL)
        WdfWorkItemFlush(Context->PollWorkItem);
    if (Context->PollTimer != NULL)
        (VOID)WdfTimerStop(Context->PollTimer, TRUE);
}

VOID
AppleBcmWifiEvtPollTimer(WDFTIMER Timer)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetContext(WdfTimerGetParentObject(Timer));

    AppleBcmWifiRunPollTick(context, FALSE);
}

/* ==========================================================================
 * DriverEntry / AddDevice
 * ========================================================================== */

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;

    WIFI_LOG(DPFLTR_INFO_LEVEL, "%s", "DriverEntry\n");
    WDF_DRIVER_CONFIG_INIT(&config, AppleBcmWifiEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath,
                           WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleBcmWifiEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_OBJECT_ATTRIBUTES attributes;
    WIFI_DEVICE_CONFIG wifiConfig;
    WDF_INTERRUPT_CONFIG interruptConfig;
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);
    AppleBcmWifiRecordAddDeviceStep(APPLE_BCM_WIFI_ADD_STEP_ENTERED,
                                    STATUS_SUCCESS);
    status = NetDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "NetDeviceInitConfig failed 0x%08lx\n",
                status);
        AppleBcmWifiRecordAddDeviceStep(
            APPLE_BCM_WIFI_ADD_STEP_NET_DEVICE_INIT_CONFIG, status);
        return status;
    }
    status = WifiDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "WifiDeviceInitConfig failed 0x%08lx\n",
                status);
        AppleBcmWifiRecordAddDeviceStep(
            APPLE_BCM_WIFI_ADD_STEP_WIFI_DEVICE_INIT_CONFIG, status);
        return status;
    }
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleBcmWifiEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleBcmWifiEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleBcmWifiEvtD0Entry;
    /*
     * The interrupt-dependent half of bring-up lives here and nowhere else.
     * KMDF connects a device's interrupts AFTER EvtDevicePrepareHardware and
     * AFTER EvtDeviceD0Entry, immediately before this callback. Anything that
     * waits on a firmware completion while running in PrepareHardware is
     * therefore waiting with the interrupt provably not connected: it can only
     * ever finish by polling, and a polled completion in that window is not
     * evidence about MSI, it is a tautology. Moving the doorbell, the mailbox
     * unmask and every command that expects an answer to this callback is what
     * makes "an interrupt arrived" a measurable claim at all.
     */
    callbacks.EvtDeviceD0EntryPostInterruptsEnabled =
        AppleBcmWifiEvtD0EntryPostInterruptsEnabled;
    /*
     * The last callback in which the function is guaranteed to decode its
     * BARs (0.149.0.0). Without it the poll timer, WDI command waits and the
     * release quiesce all ran on into D3hot, where a BAR read is a guest-
     * killing external abort -- MEASURED three times on the J514s, once at
     * Start -> Shut down. See AppleBcmWifiEvtD0Exit.
     */
    callbacks.EvtDeviceD0Exit = AppleBcmWifiEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                             APPLE_BCM_WIFI_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "WdfDeviceCreate failed 0x%08lx\n",
                status);
        AppleBcmWifiRecordAddDeviceStep(
            APPLE_BCM_WIFI_ADD_STEP_DEVICE_CREATE, status);
        return status;
    }
    context = AppleBcmWifiGetContext(device);
    RtlZeroMemory(context, sizeof(*context));
    ExInitializeRundownProtection(&context->HwRundown);
    ExInitializeRundownProtection(&context->PollTimerRundown);
    ExRundownCompleted(&context->PollTimerRundown);
    context->PollTimerRundownWaited = TRUE;
    context->Device = device;
    context->SyntheticDevice = AppleBcmWifiIsSyntheticTransport(device);
    AppleBcmWifiInitTelemetry(context);

    WIFI_LOG(DPFLTR_INFO_LEVEL, "device add: synthetic=%d\n",
            context->SyntheticDevice);

    if (!context->SyntheticDevice) {
        /*
         * One MSI message, affinity policy 3 (all-active), per
         * drivers/AppleBcmWifi/README.md; the INF's
         * [Physical_Install.NT.HW] section must apply the matching
         * Device_InterruptPolicy AddReg (fixed alongside this change --
         * see AppleBcmWifi.inx). The ISR is fail-closed (see
         * AppleBcmWifiEvtInterruptIsr above) until a real status/mask/ack
         * contract is measured on hardware.
         */
        WDF_INTERRUPT_CONFIG_INIT(&interruptConfig, AppleBcmWifiEvtInterruptIsr,
                                  AppleBcmWifiEvtInterruptDpc);
        status = WdfInterruptCreate(device, &interruptConfig,
                                    WDF_NO_OBJECT_ATTRIBUTES,
                                    &context->Interrupt);
        if (!NT_SUCCESS(status)) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL, "WdfInterruptCreate failed 0x%08lx\n",
                    status);
            AppleBcmWifiRecordAddDeviceStep(
                APPLE_BCM_WIFI_ADD_STEP_INTERRUPT_CREATE, status);
            return status;
        }
        /* The poll fallback that drains completions when that interrupt
         * never fires -- which on this platform is the measured norm. */
        AppleBcmWifiCreatePollTimer(context, device);

        {
            WDF_WORKITEM_CONFIG wiConfig;
            WDF_OBJECT_ATTRIBUTES wiAttributes;

            WDF_WORKITEM_CONFIG_INIT(&wiConfig,
                                     AppleBcmWifiEvtRuntimeRecoveryWorkItem);
            WDF_OBJECT_ATTRIBUTES_INIT(&wiAttributes);
            wiAttributes.ParentObject = device;
            if (!NT_SUCCESS(WdfWorkItemCreate(
                    &wiConfig, &wiAttributes,
                    &context->RuntimeRecoveryWorkItem))) {
                context->RuntimeRecoveryWorkItem = NULL;
            }
        }
    }

    WIFI_DEVICE_CONFIG_INIT(&wifiConfig, WDI_VERSION_LATEST,
                            AppleBcmWifiEvtSendCommand,
                            AppleBcmWifiEvtCreateAdapter, NULL);
    status = WifiDeviceInitialize(device, &wifiConfig);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "WifiDeviceInitialize failed 0x%08lx\n",
                status);
        /*
         * The WiFiCx class extension refused this device. The overwhelmingly
         * likely cause is INF-side: a WiFiCx miniport must pull in the inbox
         * virtual WiFi bus with Include=netvwifibus.inf / Needs=VWiFiBus.*,
         * and without it the WLAN stack has no vwifibus PDO to build on.
         */
        AppleBcmWifiRecordAddDeviceStep(
            APPLE_BCM_WIFI_ADD_STEP_WIFI_DEVICE_INITIALIZE, status);
        return status;
    }

    /*
     * Must follow WifiDeviceInitialize: WifiDeviceGetOsWdiVersion needs the
     * class extension attached before it can report the peer WDI version, and
     * that version is what the TLV library keys its container selection on.
     * A failure here is fatal to the WDI surface, so it is not swallowed --
     * without it every command would be encoded against version 0.
     */
    status = AppleBcmWifiWdiInitialize(context);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "AppleBcmWifiWdiInitialize failed 0x%08lx; the WDI command "
                "surface will refuse everything\n", status);
        AppleBcmWifiRecordAddDeviceStep(
            APPLE_BCM_WIFI_ADD_STEP_WIFI_DEVICE_INITIALIZE, status);
        return status;
    }

    AppleBcmWifiRecordAddDeviceStep(APPLE_BCM_WIFI_ADD_STEP_COMPLETE,
                                    STATUS_SUCCESS);
    return status;
}

/* ==========================================================================
 * EvtDevicePrepareHardware
 * ========================================================================== */

NTSTATUS
AppleBcmWifiEvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw,
                               WDFCMRESLIST ResourcesTranslated)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context = AppleBcmWifiGetContext(Device);
    NTSTATUS status;

    /*
     * Two counters, and they answer different questions.
     *
     * prepare_hardware_count is per DEVICE OBJECT: PnP can retry
     * PrepareHardware without re-running AddDevice, and a value above 1 means
     * "the previous start" and "the previous boot" are not the same thing.
     *
     * start_generation SURVIVES removal, because the context does not. On
     * this bench a devnode restart is the fastest way to exercise the driver,
     * so the start/refuse/remove cycle runs constantly and every record would
     * otherwise look like the first one -- making a fault that only appears
     * on the fifth cycle invisible.
     */
    context->StartTelemetry.prepare_hardware_count++;
    context->StartTelemetry.start_generation =
        AppleBcmWifiBumpStartGeneration();
    /*
     * A start powers the function up before this callback runs, so the BAR
     * gate a previous D0Exit closed reopens here -- the attach path below
     * touches BAR0 long before D0Entry. The per-start quiesce record starts
     * empty: ReleaseHardware must not mistake the LAST start's D0Exit
     * receipt for this one's.
     */
    if (AppleBcmWifiHwReopenBarGate(context))
        context->StartTelemetry.d0_gate_reopen_count++;
    context->QuiesceSiteThisStart = 0;
    context->FirmwareStoppedByD0Exit = FALSE;
    context->StartTelemetry.teardown_stage =
        (uint32_t)APPLE_BCM_WIFI_TEARDOWN_NONE;
    context->StartTelemetry.teardown_flags = 0;
    /*
     * FIRST attach or a WARM re-attach, decided before anything can fail
     * (0.69.0.0). Either signal -- a prior ReleaseHardware or a PnP
     * PrepareHardware retry -- means hardware state survives from a previous
     * start of this same device object, which is exactly the case the attach
     * SSRESET in D0Entry exists to erase. This deliberately says nothing
     * about machine warmth across a devnode REMOVE: the context dies with
     * the device object, and start_uptime_100ns (the v31 receipt) is the
     * cross-instance answer. Stamped on the synthetic path too, where it is
     * honest and harmless.
     */
    context->StartTelemetry.attach_kind =
        (context->StartTelemetry.release_hardware_count != 0 ||
         context->StartTelemetry.prepare_hardware_count > 1)
            ? APPLE_BCM_WIFI_ATTACH_KIND_REATTACH
            : APPLE_BCM_WIFI_ATTACH_KIND_FIRST;

    AppleBcmWifiSetStage(context, APPLE_BCM_WIFI_STAGE_TRANSPORT_GATE,
                         STATUS_SUCCESS);
    WIFI_LOG(DPFLTR_INFO_LEVEL,
            "prepare-hardware: synthetic=%d attempt=%lu generation=%lu\n",
            context->SyntheticDevice,
            (ULONG)context->StartTelemetry.prepare_hardware_count,
            (ULONG)context->StartTelemetry.start_generation);

    if (context->SyntheticDevice)
        status = AppleBcmWifiEvtPrepareHardwareSynthetic(context, ResourcesRaw,
                                                         ResourcesTranslated);
    else
        status = AppleBcmWifiEvtPrepareHardwarePhysical(context, ResourcesRaw,
                                                        ResourcesTranslated);

    if (NT_SUCCESS(status) && !context->SyntheticDevice &&
        context->DisplayStateHandle == NULL) {
        if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
                WdfDeviceWdmGetDeviceObject(Device),
                &kBcmWifiGuidConsoleDisplayState,
                AppleBcmWifiDisplayStateCallback,
                context,
                &context->DisplayStateHandle))) {
            context->DisplayStateHandle = NULL;
        }
    }

    context->StartTelemetry.terminal_status = (int32_t)status;
    /*
     * COMPLETE is only claimed on the synthetic path here. The physical path
     * is deliberately only half-done at this point -- the interrupt-dependent
     * phase has not run yet -- and claiming COMPLETE before it does is exactly
     * the kind of false success this driver is not allowed to report.
     */
    if (NT_SUCCESS(status) && context->SyntheticDevice)
        AppleBcmWifiSetStage(context, APPLE_BCM_WIFI_STAGE_COMPLETE, status);
    AppleBcmWifiPublishTelemetry(
        context, TRUE, APPLE_BCM_WIFI_PUBLISH_SITE_PREPARE_HARDWARE_END);
    return status;
}

static NTSTATUS
AppleBcmWifiParseMemoryResources(WDFCMRESLIST ResourcesRaw,
                                 WDFCMRESLIST ResourcesTranslated,
                                 PCM_PARTIAL_RESOURCE_DESCRIPTOR MemoryDescriptors[2],
                                 uint32_t MemoryLengths[2], ULONG *MemoryCount)
{
    ULONG rawCount = WdfCmResourceListGetCount(ResourcesRaw);
    ULONG translatedCount = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;

    *MemoryCount = 0;
    if (rawCount != translatedCount)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    for (index = 0; index < translatedCount; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR rawDescriptor =
            WdfCmResourceListGetDescriptor(ResourcesRaw, index);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL || rawDescriptor == NULL)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (descriptor->Type != CmResourceTypeMemory)
            continue;
        if (rawDescriptor->Type != CmResourceTypeMemory || *MemoryCount >= 2 ||
            rawDescriptor->u.Memory.Length != descriptor->u.Memory.Length)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        MemoryDescriptors[*MemoryCount] = descriptor;
        MemoryLengths[*MemoryCount] = descriptor->u.Memory.Length;
        (*MemoryCount)++;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmWifiEvtPrepareHardwareSynthetic(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                        WDFCMRESLIST ResourcesRaw,
                                        WDFCMRESLIST ResourcesTranslated)
{
    PCM_PARTIAL_RESOURCE_DESCRIPTOR memoryDescriptors[2] = { NULL, NULL };
    PCM_PARTIAL_RESOURCE_DESCRIPTOR bar0Descriptor;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR bar2Descriptor;
    uint32_t memoryLengths[2];
    size_t bar0Index;
    size_t bar2Index;
    ULONG memoryCount = 0;
    NTSTATUS status;

    status = AppleBcmWifiParseMemoryResources(ResourcesRaw, ResourcesTranslated,
                                              memoryDescriptors, memoryLengths,
                                              &memoryCount);
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_RESOURCES_PARSED, status);
    if (!NT_SUCCESS(status))
        return status;

    if (!AppleBcmWifiClassifySyntheticBars(memoryLengths, memoryCount,
                                            &bar0Index, &bar2Index)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                "synthetic BAR classification failed\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    bar0Descriptor = memoryDescriptors[bar0Index];
    bar2Descriptor = memoryDescriptors[bar2Index];
    Context->Bar0Length = bar0Descriptor->u.Memory.Length;
    Context->Bar2Length = bar2Descriptor->u.Memory.Length;
    Context->Bar0Physical = bar0Descriptor->u.Memory.Start;
    Context->Bar2Physical = bar2Descriptor->u.Memory.Start;
    /*
     * On T8103/T6000 (DartBypass=1), apcie hardware-rejects Device-nGnRnE writes
     * to PCIe BAR space and requires Device-nGnRE posted writes. Mapping
     * BAR0/BAR2 with PAGE_WRITECOMBINE combines with Aura's Stage-2 Device-nGnRE
     * attribute without triggering SErrors. Keep PAGE_NOCACHE on platforms
     * that use AppleDart.sys.
     */
    {
        ULONG barProtect = PAGE_READWRITE |
                           (AppleBcmWifiIsDartBypass(Context->Device)
                                ? PAGE_WRITECOMBINE
                                : PAGE_NOCACHE);

        Context->Bar0 = MmMapIoSpaceEx(bar0Descriptor->u.Memory.Start,
                                       Context->Bar0Length, barProtect);
        if (Context->Bar0 == NULL) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL, "%s", "MmMapIoSpaceEx(BAR0) failed\n");
            Context->Bar0Length = 0;
            Context->Bar2Length = 0;
            AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_BAR_MAPPED,
                                 STATUS_INSUFFICIENT_RESOURCES);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Context->Bar2 = MmMapIoSpaceEx(bar2Descriptor->u.Memory.Start,
                                       Context->Bar2Length, barProtect);
    }
    if (Context->Bar2 == NULL) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "%s", "MmMapIoSpaceEx(BAR2) failed\n");
        MmUnmapIoSpace(Context->Bar0, Context->Bar0Length);
        Context->Bar0 = NULL;
        Context->Bar0Length = 0;
        Context->Bar2Length = 0;
        AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_BAR_MAPPED,
                             STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_BAR_MAPPED,
                         STATUS_SUCCESS);

    status = AppleBcmWifiBootstrapSynthetic(Context);
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_GET_VERSION_COMPLETE,
                         status);
    if (!NT_SUCCESS(status)) {
        MmUnmapIoSpace(Context->Bar2, Context->Bar2Length);
        MmUnmapIoSpace(Context->Bar0, Context->Bar0Length);
        Context->Bar2 = NULL;
        Context->Bar0 = NULL;
        Context->Bar2Length = 0;
        Context->Bar0Length = 0;
        return status;
    }
    Context->FirmwareReady = TRUE;
    WIFI_LOG(DPFLTR_INFO_LEVEL, "%s",
            "synthetic transport ready; FirmwareReady = TRUE\n");
    return STATUS_SUCCESS;
}

/*
 * Physical bring-up, in full. Every stage is logged and recorded in start
 * telemetry, and every stage that can wait on the device is independently
 * bounded so a missing interrupt or a dead firmware produces a specific,
 * attributable timeout instead of a hang.
 *
 * The sequence is:
 *   resources -> BAR0/BAR2 map -> bus interface -> chip identify (EROM,
 *   PCIe2 register layout, RAM window) -> Wi-Fi OTP -> firmware manifest
 *   (hash-verified) -> DART client + arena -> quiesce -> firmware download ->
 *   shared info -> rings -> interrupt -> host-ready -> GET_VERSION
 *
 * This driver still never enables bus mastering itself: Windows' PCI bus
 * driver already did, before this callback ever runs
 * (drivers/AppleBcmWifi/README.md). What it now does do -- and
 * deliberately could not before -- is give the device DART-translated IOVAs
 * to originate transactions against, which is only safe because every one of
 * them was mapped by AppleDart.sys into this function's own partition of the
 * shared SID-1 domain.
 *
 * NOTE ON THE SHARED DEVICE: MEASURED, this is fn0 of a two-function device
 * whose fn1 is the Bluetooth controller. The native attach reset is deferred
 * to EvtDeviceD0Entry, after the real power transition; the deployment lane
 * keeps fn1 disabled until cross-function reset ownership is validated.
 */
static NTSTATUS
AppleBcmWifiEvtPrepareHardwarePhysical(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                       WDFCMRESLIST ResourcesRaw,
                                       WDFCMRESLIST ResourcesTranslated)
{
    PCM_PARTIAL_RESOURCE_DESCRIPTOR memoryDescriptors[2] = { NULL, NULL };
    PCM_PARTIAL_RESOURCE_DESCRIPTOR bar0Descriptor;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR bar2Descriptor;
    uint32_t memoryLengths[2];
    size_t bar0Index;
    size_t bar2Index;
    ULONG memoryCount = 0;
    NTSTATUS status;

    /*
     * Gates 1 and 2 of the five-gate MSI diagnosis, run before anything can
     * fail for an unrelated reason. Both are pure observation: they read the
     * live devnode policy and describe the resources PnP actually assigned, so
     * "did anything ever request a message interrupt for this function" is
     * answered on the wire even if bring-up stops two lines later. See
     * AppleBcmCommon/AppleBcmInterruptDiag.h for the full gate ladder.
     */
    RtlZeroMemory(&Context->InterruptFacts, sizeof(Context->InterruptFacts));
    Context->InterruptPhaseEligible = FALSE;
    Context->InterruptPhaseComplete = FALSE;

    /*
     * COLD OR WARM (0.46.0.0). Stamped first, because it is the one fact that
     * decides how to read everything below it: 0.44 wrote the whole image on
     * a live install and faulted at BAR2 + 0x200000 on the next cold boot,
     * same binary, same machine, within the hour. Until now that distinction
     * lived only in whoever ran the test remembering which it was.
     */
    Context->StartTelemetry.start_uptime_100ns =
        (uint64_t)KeQueryInterruptTime();
    AppleBcmInterruptDiagReadPolicy(Context->Device, "AppleBcmWifi",
                                    &Context->InterruptFacts);
    AppleBcmInterruptDiagDescribeResources(ResourcesRaw, ResourcesTranslated,
                                           "AppleBcmWifi",
                                           &Context->InterruptFacts);

    status = AppleBcmWifiParseMemoryResources(ResourcesRaw, ResourcesTranslated,
                                              memoryDescriptors, memoryLengths,
                                              &memoryCount);
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_RESOURCES_PARSED, status);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "physical resource parsing failed (0x%08lx)\n", status);
        return status;
    }

    if (!AppleBcmWifiClassifyPhysicalBars(memoryLengths, memoryCount,
                                          &bar0Index, &bar2Index)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "physical BAR classification failed (count=%lu, "
                "lengths=[0x%lx,0x%lx]); expected a small register aperture "
                "(measured 0x10000 on J414s, >=0x%lx required) plus a large "
                "TCM aperture (measured 0x1000000)\n",
                memoryCount, (ULONG)memoryLengths[0],
                memoryCount > 1 ? (ULONG)memoryLengths[1] : 0,
                (ULONG)APPLE_BCM_WIFI_PHYSICAL_BAR0_REQUIRED_SIZE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    bar0Descriptor = memoryDescriptors[bar0Index];
    bar2Descriptor = memoryDescriptors[bar2Index];
    Context->Bar0Length = bar0Descriptor->u.Memory.Length;
    Context->Bar2Length = bar2Descriptor->u.Memory.Length;
    Context->Bar0Physical = bar0Descriptor->u.Memory.Start;
    Context->Bar2Physical = bar2Descriptor->u.Memory.Start;
    /*
     * On T8103/T6000 (DartBypass=1), apcie hardware-rejects Device-nGnRnE writes
     * to PCIe BAR space and requires Device-nGnRE posted writes. Mapping
     * BAR0/BAR2 with PAGE_WRITECOMBINE combines with Aura's Stage-2 Device-nGnRE
     * attribute without triggering SErrors. Keep PAGE_NOCACHE on platforms
     * that use AppleDart.sys.
     */
    {
        ULONG barProtect = PAGE_READWRITE |
                           (AppleBcmWifiIsDartBypass(Context->Device)
                                ? PAGE_WRITECOMBINE
                                : PAGE_NOCACHE);

        Context->Bar0 = MmMapIoSpaceEx(bar0Descriptor->u.Memory.Start,
                                       Context->Bar0Length, barProtect);
        if (Context->Bar0 == NULL) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL, "%s", "MmMapIoSpaceEx(BAR0) failed\n");
            Context->Bar0Length = 0;
            Context->Bar2Length = 0;
            AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_BAR_MAPPED,
                                 STATUS_INSUFFICIENT_RESOURCES);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Context->Bar2 = MmMapIoSpaceEx(bar2Descriptor->u.Memory.Start,
                                       Context->Bar2Length, barProtect);
    }
    if (Context->Bar2 == NULL) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "%s", "MmMapIoSpaceEx(BAR2) failed\n");
        MmUnmapIoSpace(Context->Bar0, Context->Bar0Length);
        Context->Bar0 = NULL;
        Context->Bar0Length = 0;
        Context->Bar2Length = 0;
        AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_BAR_MAPPED,
                             STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_BAR_MAPPED,
                         STATUS_SUCCESS);
    WIFI_LOG(DPFLTR_INFO_LEVEL,
            "physical BAR0=%lu bytes BAR2=%lu bytes mapped\n",
            Context->Bar0Length, Context->Bar2Length);

    status = AppleBcmWifiAcquireBusInterface(Context);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "WdfFdoQueryForInterface(BUS_INTERFACE_STANDARD) failed "
                "(0x%08lx); cannot read PCI config space for backplane "
                "windowing\n",
                status);
        goto fail_unmap;
    }

    status = AppleBcmWifiHwIdentify(Context);
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_BACKPLANE_IDENTIFIED,
                         status);
    if (!NT_SUCCESS(status))
        goto fail_release_bus;

    status = AppleBcmWifiReadWifiOtp(Context);
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_OTP_READ, status);
    if (!NT_SUCCESS(status))
        goto fail_release_bus;

    /* Manifest consumption is optional at this stage: its absence (no
     * "ManifestPath" configured) is not a bring-up failure -- the operator
     * may not have a captured package yet -- but a configured-and-invalid
     * manifest is a hard stop. AppleBcmWifiLoadManifest's Configured
     * out-parameter (not NTSTATUS pattern-matching) is what distinguishes
     * the two, since "registry value missing" and "file missing" can
     * legitimately produce the same NTSTATUS. */
    {
        BOOLEAN manifestConfigured = FALSE;

        status = AppleBcmWifiLoadManifest(Context, &manifestConfigured);
        AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_MANIFEST_LOADED,
                             status);
        if (manifestConfigured && !NT_SUCCESS(status))
            goto fail_release_bus;
    }

    status = AppleBcmWifiAcquireDartClient(Context);
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_DART_CLIENT_ACQUIRED,
                         status);
    Context->DartClientActive = NT_SUCCESS(status);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "no DART provider (0x%08lx). Every device-visible buffer this "
                "driver needs must be mapped by AppleDart.sys into the "
                "SID-1 domain; without that the endpoint would fault on its "
                "first DMA. Stopping before any device-visible address is "
                "programmed\n",
                status);
        status = STATUS_DEVICE_NOT_READY;
        goto fail_release_bus;
    }

    /*
     * The dead-state baseline for the power-domain question (0.40.0.0).
     *
     * Taken here because this is the last point before KMDF's device-power
     * transition, so it is the closest Windows-side equivalent of the state
     * an `abg m1n1 eval` reads on a paused guest. Read-only; see
     * AppleBcmWifiHwSamplePowerDomain().
     */
    AppleBcmWifiHwSamplePowerDomain(Context,
                                    APPLE_BCM_WIFI_POWER_SLOT_PREPARE);

    /*
     * The interrupt object was created in EvtDeviceAdd for the physical path,
     * but the framework has NOT connected it yet -- that happens after
     * EvtDeviceD0Entry, immediately before
     * EvtDeviceD0EntryPostInterruptsEnabled. So this is exactly as far as
     * PrepareHardware may go: the rings exist and the firmware is resident,
     * but nothing has rung a doorbell, nothing has unmasked the device's
     * mailbox interrupt, and nothing is waiting for a completion.
     *
     * Its absence is recorded but is not fatal here, because a polled radio is
     * still a diagnosable radio; AppleBcmWifiStartInterruptDependentPhase()
     * says so loudly at the point where it actually matters.
     */
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_INTERRUPT_CREATED,
                         Context->Interrupt != NULL ? STATUS_SUCCESS
                                                    : STATUS_NOT_SUPPORTED);
    if (Context->Interrupt == NULL) {
        WIFI_LOG(DPFLTR_WARNING_LEVEL, "%s",
                "no WDFINTERRUPT was created for this device; the datapath "
                "will run entirely on bounded polling. Expect low throughput "
                "and check that the INF's MSI policy applied\n");
    }

    /*
     * Hand off to phase 2. Nothing below this point may wait on the device.
     */
    Context->InterruptPhaseEligible = TRUE;
    WIFI_LOG(DPFLTR_INFO_LEVEL, "%s",
            "prepare-hardware complete: BARs, identity, firmware manifest and "
            "DART are ready. The native attach reset waits for D0Entry; "
            "firmware release, ring construction and all device signalling "
            "wait until MSI is connected\n");
    return STATUS_SUCCESS;

    /*
     * ==================================================================
     * THE REFUSE-AND-UNWIND PATH, BREADCRUMBED AT EVERY STEP.
     * ==================================================================
     *
     * This driver's normal outcome is a refusal, so this is not an error
     * path taken once in a blue moon -- it is THE path, and on this bench it
     * runs on every devnode restart. It is instrumented exactly like the
     * start path because a fault here is otherwise only locatable from a
     * faulting address, which is how the 2026-08-01 IRQL_NOT_LESS_OR_EQUAL
     * had to be diagnosed.
     *
     * Each release below is idempotent -- AppleBcmWifiReleaseBusInterface()
     * is gated on BusInterfaceAcquired, AppleBcmDartClientClose() on
     * Acquired/NotificationHandle/Target, and the unmaps on NULL -- which
     * matters because the framework runs EvtDeviceReleaseHardware AFTER a
     * failed EvtDevicePrepareHardware, so every one of them is called a
     * SECOND time a moment from now. That double call is by design and is
     * safe; teardown_flags records whether the second caller found anything
     * still held, so a future regression in that property is visible instead
     * of fatal.
     */
fail_release_bus:
    AppleBcmWifiReleaseBusInterface(Context);
    AppleBcmWifiSetTeardownStage(
        Context, APPLE_BCM_WIFI_TEARDOWN_PREPARE_BUS_RELEASED);
fail_unmap:
    if (Context->Bar2 != NULL)
        MmUnmapIoSpace(Context->Bar2, Context->Bar2Length);
    if (Context->Bar0 != NULL)
        MmUnmapIoSpace(Context->Bar0, Context->Bar0Length);
    Context->Bar2 = NULL;
    Context->Bar0 = NULL;
    Context->Bar2Length = 0;
    Context->Bar0Length = 0;
    Context->Bar0Physical.QuadPart = 0;
    Context->Bar2Physical.QuadPart = 0;
    Context->StartTelemetry.prepare_hardware_failures++;
    AppleBcmWifiSetTeardownStage(Context,
                                 APPLE_BCM_WIFI_TEARDOWN_PREPARE_UNMAPPED);
    return NT_SUCCESS(status) ? STATUS_DEVICE_NOT_READY : status;
}

/* ==========================================================================
 * Phase 2: everything that can only be correct with the interrupt connected
 *
 * Runs from EvtDeviceD0EntryPostInterruptsEnabled. By the time the framework
 * calls that, it has already called IoConnectInterruptEx for this device's
 * WDFINTERRUPT and enabled it. That makes three things true here that were
 * false in PrepareHardware:
 *
 *   - WDF_INTERRUPT_INFO.MessageSignaled reflects the CONNECT's outcome, not
 *     the resource's intent, so a silent IoConnectInterruptEx fallback to a
 *     line interrupt becomes visible.
 *   - pci.sys has finished programming the endpoint's MSI capability, so
 *     reading it back answers "did anything ever request a message interrupt"
 *     from the one register that cannot lie.
 *   - The device's mailbox interrupt can be unmasked and a doorbell rung
 *     without the completion being structurally guaranteed to arrive as a
 *     poll.
 * ========================================================================== */

NTSTATUS
AppleBcmWifiEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context = AppleBcmWifiGetContext(Device);
    NTSTATUS status;

    InterlockedExchange(&context->D0ExitInProgress, 0);
    InterlockedExchange(&context->ConsecutiveIoctlTimeouts, 0);
    InterlockedExchange(&context->RuntimeRecoveryScheduled, 0);
    context->RuntimeRecoveryCount = 0;

    if (!context->SyntheticDevice && context->InterruptPhaseEligible &&
        context->InterruptPhaseComplete && context->FirmwareStoppedByD0Exit) {
        /*
         * In-place S4 / Fast Startup cold re-attach on the EXISTING PDO.
         *
         * Calling WdfDeviceSetFailed(WdfDeviceFailedAttemptRestart) triggers
         * SURPRISE_REMOVAL + ReenumerateSelf (new PDO) while sibling fn1 (BT)
         * stays live on the shared link, causing BCM4388 PCIe2 Error Attention
         * (err_type_fn0:0x100, err_type_fn1:0x100 -> TRAP 4) at first idle
         * dvfs:1->0. On S4 resume, pci.sys has ALREADY transitioned the
         * existing PDO cleanly from D3cold -> D0 with coherent link/PM/MSI
         * state, so re-acquiring the DART arena and cold-booting firmware in
         * place avoids SURPRISE_REMOVAL entirely.
         */
        WIFI_LOG(DPFLTR_INFO_LEVEL, "%s",
                 "D0 re-entry after sleep/hibernate D0Exit: starting in-place "
                 "cold re-attach on existing PDO\n");

        if (AppleBcmWifiHwReopenBarGate(context))
            context->StartTelemetry.d0_gate_reopen_count++;

        context->QuiesceSiteThisStart = 0;
        context->PollTimerBackedOff = FALSE;
        context->PollLastInterruptsClaimed = 0;
        context->PollNoMsiMsgStreak = 0;
        context->StartTelemetry.d0_sys_mem_edge_performed = 0u;
        context->StartTelemetry.tcm_reedge_performed = 0u;

        /* Re-acquire DART client & fresh 4 MiB arena: AppleDart cold-cleared
         * pre-S4 ClientL2 mappings, and Acquire triggers on-demand DART L1
         * restore if AppleDart's D0Entry has not run yet. */
        AppleBcmWifiReleaseDartClient(context);
        status = AppleBcmWifiAcquireDartClient(context);
        context->DartClientActive = NT_SUCCESS(status);
        if (!NT_SUCCESS(status)) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                     "in-place S4 re-attach: DART client re-acquire failed "
                     "(0x%08lx); falling back to device restart\n",
                     status);
            AppleBcmWifiHwCloseBarGate(context);
            return STATUS_SUCCESS;
        }

        status = AppleBcmWifiHwIdentify(context);
        if (!NT_SUCCESS(status)) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                     "in-place S4 re-attach: hardware identify failed "
                     "(0x%08lx); falling back to device restart\n",
                     status);
            AppleBcmWifiHwCloseBarGate(context);
            return STATUS_SUCCESS;
        }

        context->InPlaceReattachPending = TRUE;
        context->InterruptPhaseComplete = FALSE;
        /* Fall through directly to AppleBcmWifiHwSetPassive below. */
    } else {
        /*
         * The function is in D0 again: reopen the BAR gate a previous D0Exit
         * closed, BEFORE any early return, so every path out of here leaves the
         * gate matching the power state.
         */
        if (AppleBcmWifiHwReopenBarGate(context))
            context->StartTelemetry.d0_gate_reopen_count++;
    }

    if (context->SyntheticDevice)
        return STATUS_SUCCESS;
    if (!context->InterruptPhaseEligible)
        return STATUS_SUCCESS;
    if (context->InterruptPhaseComplete) {
        WIFI_LOG(DPFLTR_WARNING_LEVEL, "%s",
                 "D0 re-entry without ReleaseHardware: preserving the live "
                 "firmware instead of repeating the non-idempotent attach "
                 "reset\n");
        return STATUS_SUCCESS;
    }

    context->StartTelemetry.d0_entry_count++;
    context->StartTelemetry.d0_previous_state = (uint32_t)PreviousState;
    context->StartTelemetry.d0_attach_complete = 0u;

    /*
     * Hardware state established in PrepareHardware is not licensed to cross
     * the framework's device-power transition. KMDF calls this callback after
     * the parent bus has actually put the function in D0 and before it connects
     * the WDFINTERRUPT. This is therefore the one correct home for brcmfmac's
     * passive -> watchdog -> passive -> RAM-discovery attach sequence: late
     * enough that a D0 transition cannot invalidate it, and early enough that
     * MSI programming and firmware release still observe the resulting state.
     */
    AppleBcmWifiHwSamplePowerDomain(context, APPLE_BCM_WIFI_POWER_SLOT_D0_PRE);
    status = AppleBcmWifiHwSetPassive(context);
    AppleBcmWifiHwSamplePowerDomain(context, APPLE_BCM_WIFI_POWER_SLOT_D0_POST);
    context->StartTelemetry.d0_attach_status = (int32_t)status;
    context->StartTelemetry.d0_attach_complete = NT_SUCCESS(status) ? 1u : 0u;
    context->StartTelemetry.terminal_status = (int32_t)status;
    AppleBcmWifiPublishTelemetry(context, TRUE,
                                 APPLE_BCM_WIFI_PUBLISH_SITE_D0_ENTRY_ATTACH);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                 "native attach reset in D0Entry failed (0x%08lx)\n", status);
        /*
         * A failed D0Entry gets no D0Exit, and the function is powered down
         * before ReleaseHardware. This is the last moment it decodes: stop
         * and quiesce in place, then close the gate (0.149.0.0).
         */
        AppleBcmWifiHwStop(context);
        AppleBcmWifiHwQuiesceForRelease(
            context, APPLE_BCM_WIFI_QUIESCE_SITE_D0_ENTRY_FAILED);
        AppleBcmWifiHwCloseBarGate(context);
        AppleBcmWifiPublishTelemetry(context, TRUE,
                                     APPLE_BCM_WIFI_PUBLISH_SITE_D0_ENTRY_ATTACH);
        return status;
    }

    WIFI_LOG(DPFLTR_INFO_LEVEL, "%s",
             "D0 hardware ready: native attach reset and post-reset RAM "
             "discovery completed before interrupt connect\n");
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmWifiBootFirmwareAfterInterruptConnect(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    const struct apple_bcm_wifi_manifest_file *firmwareFile;
    const struct apple_bcm_wifi_manifest_file *nvramFile;
    const struct apple_bcm_wifi_manifest_file *signatureFile;
    PUCHAR firmware = NULL;
    PUCHAR nvram = NULL;
    PUCHAR signature = NULL;
    ULONG firmwareLength = 0;
    ULONG nvramLength = 0;
    ULONG signatureLength = 0;
    NTSTATUS status;

    if (!Context->ManifestLoaded) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                 "no verified Wi-Fi firmware manifest is staged\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    firmwareFile = AppleBcmWifiManifestGetFile(
        &Context->Manifest, APPLE_BCM_WIFI_ROLE_WIFI_FIRMWARE);
    nvramFile = AppleBcmWifiManifestGetFile(
        &Context->Manifest, APPLE_BCM_WIFI_ROLE_WIFI_NVRAM);
    signatureFile = AppleBcmWifiManifestGetFile(
        &Context->Manifest, APPLE_BCM_WIFI_ROLE_WIFI_SIGNATURE);
    if (firmwareFile == NULL || nvramFile == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    status = AppleBcmWifiLoadVerifiedBlob(firmwareFile, &firmware,
                                          &firmwareLength);
    if (NT_SUCCESS(status))
        status = AppleBcmWifiLoadVerifiedBlob(nvramFile, &nvram, &nvramLength);
    if (NT_SUCCESS(status) && signatureFile != NULL)
        status = AppleBcmWifiLoadVerifiedBlob(signatureFile, &signature,
                                              &signatureLength);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                 "cannot re-read/verify a firmware blob after MSI connect "
                 "(0x%08lx)\n",
                 status);
        goto cleanup;
    }

    status = AppleBcmWifiHwDownloadFirmware(
        Context, firmware, firmwareLength, nvram, nvramLength, signature,
        signatureLength);
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_FIRMWARE_DOWNLOADED,
                         status);
    if (!NT_SUCCESS(status))
        goto cleanup;

    status = AppleBcmWifiHwReadSharedInfo(Context);
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_SHARED_MEMORY_READY,
                         status);
    if (!NT_SUCCESS(status))
        goto cleanup;

    status = AppleBcmWifiHwInitRings(Context);
    AppleBcmWifiSetStage(Context, APPLE_BCM_WIFI_STAGE_COMMON_RINGS_READY,
                         status);

cleanup:
    if (signature != NULL)
        ExFreePoolWithTag(signature, APPLE_BCM_WIFI_POOL_TAG);
    if (nvram != NULL)
        ExFreePoolWithTag(nvram, APPLE_BCM_WIFI_POOL_TAG);
    if (firmware != NULL)
        ExFreePoolWithTag(firmware, APPLE_BCM_WIFI_POOL_TAG);
    return status;
}

static NTSTATUS
AppleBcmWifiConfigReadThunk(PVOID Context, ULONG Offset, PULONG Value)
{
    return AppleBcmWifiConfigRead32((PAPPLE_BCM_WIFI_DEVICE_CONTEXT)Context,
                                    Offset, Value);
}

static NTSTATUS
AppleBcmWifiStartInterruptDependentPhase(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, BOOLEAN IsReattach)
{
    NTSTATUS status;

    /* Gate 3: what the connect actually produced. */
    AppleBcmInterruptDiagDescribeConnected(Context->Interrupt, "AppleBcmWifi",
                                           &Context->InterruptFacts);

    /* Gate 4: what pci.sys actually programmed into the endpoint, compared
     * against the doorbell IOVA the DART provider reported for THIS boot
     * rather than a compiled-in constant. A zero here means no provider
     * answered, and the address is then reported without being judged. */
    (VOID)AppleBcmInterruptDiagReportMsi(AppleBcmWifiConfigReadThunk, Context,
                                         Context->DartClientActive
                                             ? Context->DartClient.MsiDoorbellIova
                                             : 0,
                                         "AppleBcmWifi",
                                         &Context->InterruptFacts);

    status = AppleBcmWifiBootFirmwareAfterInterruptConnect(Context);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                 "firmware boot after interrupt connect failed (0x%08lx)\n",
                 status);
        return status;
    }

    status = AppleBcmWifiHwStartDatapath(Context);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "datapath start failed (0x%08lx); no buffers were posted and "
                "host-ready was not signalled\n",
                status);
        return status;
    }

    /*
     * Start draining completions NOW, before the first command is issued:
     * the bounded IOCTL wait polls for its own answer, but any unsolicited
     * message the firmware sends between commands has only this timer.
     */
    AppleBcmWifiStartPollTimer(Context);

    /*
     * The first real proof that the firmware is alive and the msgbuf channel
     * works end to end: a command in, a matching completion out. This is now
     * also the first honest MSI measurement, because the interrupt is
     * connected while the command is outstanding.
     */
    {
        char version[128];

        RtlZeroMemory(version, sizeof(version));
        status = AppleBcmWifiHwQueryFirmwareVersion(Context, version,
                                                   sizeof(version));
        AppleBcmWifiSetStage(Context,
                             APPLE_BCM_WIFI_STAGE_GET_VERSION_COMPLETE,
                             status);
        if (!NT_SUCCESS(status)) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                    "firmware did not answer GET_VERSION (0x%08lx). The image "
                    "loaded and published its shared-info block, so the "
                    "msgbuf ring or the doorbell path is at fault -- or the "
                    "completion is being produced but never delivered. The "
                    "MSI-GATES line below distinguishes those cases\n",
                    status);
            return status;
        }
        WIFI_LOG(DPFLTR_INFO_LEVEL, "firmware version: %s\n", version);
    }

    /*
     * NEGOTIATE THE FIRMWARE INTERFACE VERSIONS (0.74.0.0, wiring the 0.73
     * builders): "join_ver"/"wlc_ver"/"scan_ver" plus the "event_msgs_ext"
     * probe, one time, on the transport GET_VERSION just proved -- the same
     * position brcmf_feat_attach() holds in the reference's bring-up
     * (feature.c:340-408, before fweh activation). Never fatal: every
     * absent iovar has the reference's own default.
     */
    AppleBcmWifiHwNegotiateProtocolVersions(Context);

    /*
     * DOWNLOAD THE CLM REGULATORY BLOB BEFORE THE EVENT MASK AND BRCMF_C_UP
     * (0.77.0.0). The BCM4388 firmware has NO built-in regulatory table, so
     * until tokara.clmb is pushed via "clmload" the "chanspecs" iovar returns
     * an EMPTY channel list and WlanSvc surfaces no Wi-Fi interface -- the exact
     * measured failure (chanspecs_status SUCCESS, chanspec_total 0). This is the
     * preinit position brcmf_c_process_clm_blob holds in the reference
     * (common.c:178-199, called at :342, before event activation and UP), and a
     * CLM-less wl subsystem is also the most likely reason the event-mask SET
     * below has been failing. Logged and recorded in telemetry, NOT fatal: a
     * radio with no channels is still a diagnosable radio, and letting the
     * adapter come up keeps the failure observable rather than silent.
     */
    {
        const struct apple_bcm_wifi_manifest_file *clmFile =
            AppleBcmWifiManifestGetFile(&Context->Manifest,
                                        APPLE_BCM_WIFI_ROLE_WIFI_CLM);
        PUCHAR clm = NULL;
        ULONG clmLength = 0;
        NTSTATUS clmStatus =
            AppleBcmWifiLoadVerifiedBlob(clmFile, &clm, &clmLength);

        if (NT_SUCCESS(clmStatus)) {
            uint32_t pushed = 0;

            clmStatus = AppleBcmWifiHwDownloadClm(Context, clm,
                                                  (uint32_t)clmLength, &pushed);
            Context->StartTelemetry.clm_bytes = pushed;
            ExFreePoolWithTag(clm, APPLE_BCM_WIFI_POOL_TAG);
        }
        Context->StartTelemetry.clm_status = (int32_t)clmStatus;
        if (!NT_SUCCESS(clmStatus)) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                    "CLM regulatory blob not loaded (0x%08lx): the firmware has "
                    "no regulatory table, so \"chanspecs\" will be empty and no "
                    "Wi-Fi interface will surface. This is the make-or-break "
                    "step for a usable radio\n",
                    clmStatus);
        } else {
            WIFI_LOG(DPFLTR_INFO_LEVEL,
                    "CLM regulatory blob downloaded: %lu bytes, firmware "
                    "clmload_status 0x%08lx\n",
                    (ULONG)Context->StartTelemetry.clm_bytes,
                    (ULONG)Context->StartTelemetry.clm_fw_status);
        }
    }

    /*
     * DOWNLOAD TXCAP (jura.txcb) AND FACTORY CALIBRATION (wifi-calibration-msf.bin)
     * BLOBS BEFORE BRCMF_C_UP, mirroring brcmf_c_preinit_dcmds() (common.c:369-381).
     * Both roles are already hash-verified by AppleBcmWifiLoadManifest().
     */
    {
        const struct apple_bcm_wifi_manifest_file *txcapFile =
            AppleBcmWifiManifestGetFile(&Context->Manifest,
                                        APPLE_BCM_WIFI_ROLE_WIFI_TXCAP);
        PUCHAR blob = NULL;
        ULONG blobLen = 0;
        uint32_t pushed = 0;
        uint32_t fwSt = 0xdeadbeefu;
        NTSTATUS st =
            AppleBcmWifiLoadVerifiedBlob(txcapFile, &blob, &blobLen);
        if (NT_SUCCESS(st)) {
            st = AppleBcmWifiHwDownloadBlob(Context, "txcapload",
                                            "txcapload_status", blob,
                                            (uint32_t)blobLen, &pushed, &fwSt);
            ExFreePoolWithTag(blob, APPLE_BCM_WIFI_POOL_TAG);
        }
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                 "TxCap blob download: status=0x%08lx bytes=%lu fw_status=0x%08lx\n",
                 (ULONG)st, (ULONG)pushed, (ULONG)fwSt);
    }
    {
        const struct apple_bcm_wifi_manifest_file *calFile =
            AppleBcmWifiManifestGetFile(
                &Context->Manifest, APPLE_BCM_WIFI_ROLE_WIFI_CALIBRATION_MSF);
        PUCHAR blob = NULL;
        ULONG blobLen = 0;
        uint32_t pushed = 0;
        uint32_t fwSt = 0xdeadbeefu;
        NTSTATUS st = AppleBcmWifiLoadVerifiedBlob(calFile, &blob, &blobLen);
        if (NT_SUCCESS(st)) {
            st = AppleBcmWifiHwDownloadBlob(Context, "calload",
                                            "calload_status", blob,
                                            (uint32_t)blobLen, &pushed, &fwSt);
            ExFreePoolWithTag(blob, APPLE_BCM_WIFI_POOL_TAG);
        }
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                 "Calibration blob download: status=0x%08lx bytes=%lu fw_status=0x%08lx\n",
                 (ULONG)st, (ULONG)pushed, (ULONG)fwSt);
    }

    /*
     * SET THE EVENT MASK BEFORE THE RADIO COMES UP (0.32.0.0).
     *
     * This driver never set "event_msgs" at all, so whatever the firmware
     * image defaults to was what the connect and scan state machines were
     * built on. brcmf_fweh_activate_events() (fweh.c) sets it explicitly at
     * every attach. It is written BEFORE BRCMF_C_UP because that is the
     * command after which firmware starts generating events -- setting the
     * mask afterwards would leave a window in which the default applies.
     *
     * THE FRAMING FOLLOWS THE PROBE (0.74.0.0): when the firmware
     * advertises "event_msgs_ext", the mask goes out in the ext framing --
     * exactly the reference's arbitration (fweh.c:524-533) -- else in the
     * plain form. The bits are identical either way (test-enforced in
     * AppleBcmWifiProtocolTests.c).
     *
     * It also disarms BRCMF_E_PSK_SUP by construction; see
     * AppleBcmWifiBuildEventMaskOp() for why that matters to a host
     * supplicant. A failure here is logged and NOT fatal: the firmware
     * default is what this driver has always run with, so falling back to it
     * is a return to the status quo rather than a new failure mode.
     */
    {
        /*
         * READ-MODIFY-WRITE the firmware's own event mask at its reported length
         * (0.84.0.0). The old from-scratch fixed-27-byte SET was rejected by this
         * Apple firmware (0xC000009C) in both the plain and ext framings -- it
         * mismatched the firmware's event count AND cleared every default bit.
         * AppleBcmWifiHwActivateEvents GETs the current mask, ORs SET_SSID/DEAUTH/
         * LINK/ESCAN_RESULT/... in, and writes it back at the same length, exactly
         * as brcmf_fweh_activate_events does. NOT fatal: on failure the firmware
         * keeps its default mask (the status quo), but scans/link events may then
         * not arrive.
         */
        NTSTATUS eventStatus = AppleBcmWifiHwActivateEvents(Context);
        if (NT_SUCCESS(eventStatus)) {
            WIFI_LOG(DPFLTR_INFO_LEVEL, "%s",
                    "firmware events activated (read-modify-write at the "
                    "firmware's mask length): SET_SSID, DEAUTH, DEAUTH_IND, "
                    "DISASSOC_IND, LINK, MIC_ERROR, ROAM, IF, ESCAN_RESULT\n");
        } else {
            WIFI_LOG(DPFLTR_WARNING_LEVEL,
                    "event mask activation failed (0x%08lx); firmware keeps its "
                    "default mask -- scan/link events may not arrive\n",
                    eventStatus);
        }
    }

    if ((Context->ChipCommonId & 0xffffu) == APPLE_BCM_WIFI_CHIP_ID_4387)
        AppleBcmWifiHwConfigureDonglePreUp(Context);

    /*
     * Bring the radio up (BRCMF_C_UP). After this the firmware will accept
     * scan and join commands and will start generating events.
     */
    status = AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_UP, NULL, 0, NULL, 0,
                                 NULL);
    if (!NT_SUCCESS(status)) {
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "BRCMF_C_UP failed (0x%08lx); the radio will not scan\n",
                status);
        return status;
    }
    WIFI_LOG(DPFLTR_INFO_LEVEL, "%s", "radio is up\n");

    if ((Context->ChipCommonId & 0xffffu) == APPLE_BCM_WIFI_CHIP_ID_4387) {
        AppleBcmWifiHwConfigureDongle(Context);
    } else {
        /* Disable 802.11 power save (BRCMF_C_SET_PM = PM_OFF) so DHCP/TCP traffic
         * does not stall waiting on DTIM/ListenInterval beacons. Do NOT send
         * "roam_off" here -- Apple BCM4388 tokara firmware wedges on DOT11_RESET
         * when roam_off=1 is set; firmware roams are handled cleanly in the event
         * path via unsolicited WDI_INDICATION_DISASSOCIATION + stray DISASSOC. */
        uint32_t pmOff = 0u;
        uint32_t one = 1u;
        NTSTATUS pmStatus = AppleBcmWifiHwIoctl(
            Context, APPLE_BCM_WIFI_C_SET_PM, &pmOff, sizeof(pmOff), NULL, 0,
            NULL);
        WIFI_LOG(DPFLTR_INFO_LEVEL, "BRCMF_C_SET_PM(PM_OFF) status=0x%08lx\n",
                 (ULONG)pmStatus);
        /* Match brcmfmac common.c:454 & cfg80211.c:9631: enable TX beamforming
         * and frameburst mode. */
        (VOID)AppleBcmWifiHwSetIovarU32(Context, "txbf", 1u);
        (VOID)AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_SET_FAKEFRAG, &one,
                                  sizeof(one), NULL, 0, NULL);
    }

    /*
     * PUBLISH THE MEASURED BAND/PHY CAPABILITIES BEFORE DECLARING THE
     * FIRMWARE READY (0.74.0.0). WlanSvc needs the band list before it
     * will surface a Wi-Fi interface, and this is the first moment the
     * radio can be ASKED for its regulatory channel table ("chanspecs"
     * answers for the locale the CLM load established). Publishing before
     * FirmwareReady keeps the ordering invariant: an adapter can only be
     * created (EvtCreateAdapter gates on FirmwareReady) AFTER whatever
     * capabilities exist have been published. A failed publication logs
     * and records itself but does not fail the start -- the transport is
     * proven, and a devnode with no published bands is diagnosable from
     * the v50 record where a failed start is not.
     */
    /*
     * APPLY INTERNATIONAL REGULATORY COUNTRY BEFORE CAPABILITY PUBLICATION.
     *
     * Apple board NVRAM leaves firmware at ccode=XZ/0 (worldwide safe floor)
     * after clmload. Resolve country from:
     *   1. Explicit WifiCountry (device or service Parameters key, pinned)
     *   2. Windows system Geo (Name / Nation) or LocaleName (unpinned, may be
     *      refined by 802.11d beacon consensus after scans)
     *   3. Firmware default XZ + 802.11d beacon adoption
     *
     * When unpinned, snapshot the chip-measured world/XZ chanspecs first so
     * WiFiCx's static channel-to-frequency map keeps international channels
     * (e.g. EU ch 12-13) usable if 802.11d changes the firmware country later.
     * Non-fatal: a refused country leaves firmware's existing CLM table intact.
     */
    if (IsReattach) {
        if (Context->ActiveCountryValid &&
            AppleWifiCountryIsValid(Context->ActiveCountry)) {
            (VOID)AppleBcmWifiHwSetCountry(Context, Context->ActiveCountry);
        }
        /* Band/PHY capabilities persist in WiFiCx across D3->D0; do not call
         * WifiDeviceSetBandCapabilities/SetPhyCapabilities again. */
        AppleBcmWifiWdiReapplyMacAfterReattach(Context);
        if (Context->Adapter != NULL) {
            static const UCHAR broadcast[6] = { 0xff, 0xff, 0xff,
                                                0xff, 0xff, 0xff };
            NTSTATUS flowStatus = AppleBcmWifiHwCreateTxFlowRing(
                Context, Context->MacAddress, broadcast);
            if (!NT_SUCCESS(flowStatus)) {
                WIFI_LOG(DPFLTR_ERROR_LEVEL,
                         "in-place S4 re-attach: TX flow ring creation failed "
                         "(0x%08lx); failing attempt so in-place retry can "
                         "recover without WiFiCx surprise-removal\n",
                         flowStatus);
                return flowStatus;
            }
        }
    } else {
        struct apple_bcm_wifi_country fwCountry;
        struct apple_bcm_wifi_radio_caps *baselineCaps = NULL;
        char desiredCountry[2] = { 0, 0 };
        enum apple_wifi_country_source countrySource =
            APPLE_WIFI_COUNTRY_SRC_NONE;
        BOOLEAN countryPinned = FALSE;

        if (NT_SUCCESS(AppleBcmWifiHwGetCountry(Context, &fwCountry))) {
            WIFI_LOG(DPFLTR_INFO_LEVEL,
                     "initial firmware country: abbrev=%.3s ccode=%.3s rev=%ld\n",
                     fwCountry.country_abbrev, fwCountry.ccode,
                     (long)fwCountry.rev);
            if (AppleWifiCountryIsValid(fwCountry.country_abbrev)) {
                Context->ActiveCountry[0] = fwCountry.country_abbrev[0];
                Context->ActiveCountry[1] = fwCountry.country_abbrev[1];
                Context->ActiveCountryValid = TRUE;
                Context->ActiveCountrySource = APPLE_WIFI_COUNTRY_SRC_FIRMWARE;
                Context->ActiveCountryRev = fwCountry.rev;
            }
        }

        if (AppleBcmWifiResolveInitialCountry(Context->Device, desiredCountry,
                                              &countrySource, &countryPinned)) {
            Context->CountryPinned = countryPinned;
            if (!countryPinned) {
                baselineCaps = (struct apple_bcm_wifi_radio_caps *)
                    ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*baselineCaps),
                                    APPLE_BCM_WIFI_POOL_TAG);
                if (baselineCaps != NULL &&
                    !NT_SUCCESS(AppleBcmWifiHwQueryRadioCapabilities(
                        Context, baselineCaps))) {
                    ExFreePoolWithTag(baselineCaps, APPLE_BCM_WIFI_POOL_TAG);
                    baselineCaps = NULL;
                }
            }
            if (NT_SUCCESS(AppleBcmWifiHwSetCountry(Context, desiredCountry))) {
                Context->ActiveCountrySource = countrySource;
            }
        } else {
            WIFI_LOG(DPFLTR_INFO_LEVEL, "%s",
                     "no WifiCountry or Windows Geo resolved; starting in "
                     "firmware world domain (802.11d auto-adoption enabled)\n");
        }

        AppleBcmWifiWdiPublishRadioCapabilitiesWithBaseline(Context,
                                                            baselineCaps);
        if (baselineCaps != NULL) {
            ExFreePoolWithTag(baselineCaps, APPLE_BCM_WIFI_POOL_TAG);
        }
    }

    Context->FirmwareStoppedByD0Exit = FALSE;
    Context->InPlaceReattachPending = FALSE;
    Context->FirmwareReady = TRUE;
    Context->RuntimeRecoveryThread = NULL;
    InterlockedExchange(&Context->RuntimeRecoveryInProgress, 0);
    /* Close DisplayOff -> DisplayOn race: if DisplayOn arrived after line 2817
     * but before FirmwareReady became TRUE, DisplayStateCallback skipped
     * starting the poll timer. */
    AppleBcmWifiStartPollTimer(Context);
    if (IsReattach && Context->Adapter != NULL) {
        AppleBcmWifiWdiNotifyPostReattachDisconnect(Context);
    }
    return STATUS_SUCCESS;
}

static VOID
AppleBcmWifiDelayMs(ULONG Milliseconds);
static BOOLEAN
AppleBcmWifiWaitForSiblingBtSettle(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context);

VOID
AppleBcmWifiScheduleRuntimeRecovery(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                    ULONG TrapAddress)
{
    if (Context == NULL || Context->SyntheticDevice ||
        Context->RuntimeRecoveryWorkItem == NULL ||
        InterlockedCompareExchange(&Context->D0ExitInProgress, 0, 0) != 0 ||
        Context->RuntimeRecoveryCount >= 3u) {
        return;
    }

    if (InterlockedCompareExchange(&Context->RuntimeRecoveryScheduled, 1, 0) !=
        0) {
        return;
    }

    WIFI_LOG(DPFLTR_WARNING_LEVEL,
             "firmware fault detected on live adapter (trap=0x%08lx, "
             "timeouts=%ld, recovery=%lu/3): scheduling in-place F0 cold "
             "re-attach\n",
             TrapAddress,
             InterlockedCompareExchange(&Context->ConsecutiveIoctlTimeouts, 0,
                                        0),
             Context->RuntimeRecoveryCount + 1u);

    /* Mark firmware not ready immediately so queued WDI IOCTLs fail fast
     * instead of stacking 2-second timeouts while recovery runs. */
    Context->FirmwareReady = FALSE;
    Context->Hardware.FirmwareRunning = FALSE;
    WdfWorkItemEnqueue(Context->RuntimeRecoveryWorkItem);
}

VOID
AppleBcmWifiEvtRuntimeRecoveryWorkItem(WDFWORKITEM WorkItem)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context = AppleBcmWifiGetContext(device);
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    const ULONG maxAttempts = 2u;
    ULONG attempt;

    if (context == NULL || context->SyntheticDevice ||
        InterlockedCompareExchange(&context->D0ExitInProgress, 0, 0) != 0 ||
        context->FirmwareStoppedByD0Exit) {
        if (context != NULL)
            InterlockedExchange(&context->RuntimeRecoveryScheduled, 0);
        return;
    }

    context->RuntimeRecoveryCount++;
    context->RuntimeRecoveryThread = PsGetCurrentThread();
    InterlockedExchange(&context->RuntimeRecoveryInProgress, 1);
    InterlockedExchange(&context->ConsecutiveIoctlTimeouts, 0);
    context->InPlaceReattachPending = TRUE;

    WIFI_LOG(DPFLTR_WARNING_LEVEL,
             "runtime firmware recovery %lu/3: starting in-place F0 cold "
             "re-attach on existing PDO\n",
             context->RuntimeRecoveryCount);

    for (attempt = 0; attempt < maxAttempts; attempt++) {
        if (InterlockedCompareExchange(&context->D0ExitInProgress, 0, 0) != 0)
            break;

        context->ReattachAttempt = attempt + 1u;
        context->SuppressGetVerSetFailed = (BOOLEAN)(attempt + 1u < maxAttempts);

        AppleBcmWifiStopPollTimer(context);
        AppleBcmWifiHwDrainAccessors(context);
        AppleBcmWifiHwStop(context);
        AppleBcmWifiHwQuiesceForRelease(
            context, APPLE_BCM_WIFI_QUIESCE_SITE_D0_POST_FAILED);
        AppleBcmWifiDelayMs(500);

        if (InterlockedCompareExchange(&context->D0ExitInProgress, 0, 0) != 0)
            break;

        (VOID)AppleBcmWifiHwReopenBarGate(context);
        context->QuiesceSiteThisStart = 0;
        context->PollTimerBackedOff = FALSE;
        context->PollLastInterruptsClaimed = 0;
        context->PollNoMsiMsgStreak = 0;
        context->StartTelemetry.d0_sys_mem_edge_performed = 0u;
        context->StartTelemetry.tcm_reedge_performed = 0u;

        AppleBcmWifiReleaseDartClient(context);
        status = AppleBcmWifiAcquireDartClient(context);
        context->DartClientActive = NT_SUCCESS(status);
        if (NT_SUCCESS(status))
            status = AppleBcmWifiHwIdentify(context);
        if (NT_SUCCESS(status))
            status = AppleBcmWifiHwSetPassive(context);
        if (!NT_SUCCESS(status)) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                     "runtime firmware recovery attempt %lu/%lu prep failed "
                     "(0x%08lx)\n",
                     attempt + 1u, maxAttempts, status);
            continue;
        }

        if (AppleBcmWifiWaitForSiblingBtSettle(context)) {
            status = AppleBcmWifiHwSetPassive(context);
            if (!NT_SUCCESS(status)) {
                WIFI_LOG(DPFLTR_WARNING_LEVEL,
                         "runtime firmware recovery post-fn1-settle "
                         "HwSetPassive failed (0x%08lx)\n",
                         status);
                continue;
            }
        }

        if (InterlockedCompareExchange(&context->D0ExitInProgress, 0, 0) != 0)
            break;

        status = AppleBcmWifiStartInterruptDependentPhase(context, TRUE);
        if (NT_SUCCESS(status)) {
            WIFI_LOG(DPFLTR_INFO_LEVEL,
                     "runtime firmware recovery succeeded on attempt %lu/%lu\n",
                     attempt + 1u, maxAttempts);
            break;
        }
        WIFI_LOG(DPFLTR_WARNING_LEVEL,
                 "runtime firmware recovery attempt %lu/%lu failed (0x%08lx)\n",
                 attempt + 1u, maxAttempts, status);
    }

    context->SuppressGetVerSetFailed = FALSE;
    context->ReattachAttempt = 0;
    context->InPlaceReattachPending = FALSE;
    context->RuntimeRecoveryThread = NULL;
    InterlockedExchange(&context->RuntimeRecoveryInProgress, 0);
    InterlockedExchange(&context->RuntimeRecoveryScheduled, 0);

    if (!NT_SUCCESS(status) &&
        InterlockedCompareExchange(&context->D0ExitInProgress, 0, 0) == 0) {
        AppleBcmWifiStopPollTimer(context);
        AppleBcmWifiHwDrainAccessors(context);
        AppleBcmWifiHwStop(context);
        AppleBcmWifiHwQuiesceForRelease(
            context, APPLE_BCM_WIFI_QUIESCE_SITE_D0_POST_FAILED);
        AppleBcmWifiHwCloseBarGate(context);
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                 "runtime firmware recovery exhausted %lu attempts (0x%08lx); "
                 "requesting device restart fallback\n",
                 maxAttempts, status);
        WdfDeviceSetFailed(device, WdfDeviceFailedAttemptRestart);
    }
}

static VOID
AppleBcmWifiDelayMs(ULONG Milliseconds)
{
    LARGE_INTEGER interval;

    interval.QuadPart = -((LONGLONG)Milliseconds * 10 * 1000);
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

/*
 * De-conflict fn0 (Wi-Fi) and sibling fn1 (Bluetooth) on cold S4 / Fast
 * Startup resume. When both functions cold-boot concurrently after PERST#,
 * fn1's firmware boot transitions shared BCM4388 PMU/subsystem rails
 * (config 0x88 bits 9:8 -> 0x300, PCIE2 PWR_CTL 0x230300 -> 0x3f0300), which
 * can wedge fn0's concurrent msgbuf bring-up (GET_VERSION timeout, ridx=0).
 * Wait briefly (bounded at 1500 ms so BT-absent systems never stall) for fn1
 * to finish booting; if fn1 transitioned during the wait, return TRUE so the
 * caller refreshes fn0's F0-scoped passive/SSRESET state before download.
 */
static BOOLEAN
AppleBcmWifiWaitForSiblingBtSettle(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    ULONG subsysInitial = 0xffffffffu;
    ULONG subsysNow = 0xffffffffu;
    ULONG waitedMs;

    if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_SUBSYSTEM_CONTROL,
            &subsysInitial)) ||
        subsysInitial == 0xffffffffu)
        return FALSE;

    if ((subsysInitial & 0x300u) != 0u)
        return FALSE;

    for (waitedMs = 0; waitedMs < 1200u; waitedMs += 50u) {
        AppleBcmWifiDelayMs(50);
        if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_SUBSYSTEM_CONTROL,
                &subsysNow)) ||
            subsysNow == 0xffffffffu)
            return TRUE;
        if ((subsysNow & 0x300u) != 0u) {
            AppleBcmWifiDelayMs(450);
            WIFI_LOG(DPFLTR_INFO_LEVEL,
                     "in-place S4 re-attach: sibling fn1 settled after "
                     "%lu ms (subsys 0x%08lx -> 0x%08lx); refreshing F0 "
                     "passive state before firmware download\n",
                     waitedMs + 50u, subsysInitial, subsysNow);
            return TRUE;
        }
    }

    WIFI_LOG(DPFLTR_INFO_LEVEL,
             "in-place S4 re-attach: sibling fn1 stayed idle after 1200 ms "
             "(subsys=0x%08lx); refreshing F0 passive/HT state before "
             "firmware download\n",
             subsysInitial);
    /* Always return TRUE after waiting: sitting idle >1 s lets BCM4388 PMU
     * drop backplane clock from HT (0x000b0040) to ALP (0x00050040), so
     * caller must refresh HwSetPassive() before firmware download. */
    return TRUE;
}

NTSTATUS
AppleBcmWifiEvtD0EntryPostInterruptsEnabled(WDFDEVICE Device,
                                            WDF_POWER_DEVICE_STATE
                                                PreviousState)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context = AppleBcmWifiGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    if (context->SyntheticDevice)
        return STATUS_SUCCESS;
    if (!context->InterruptPhaseEligible) {
        /* PrepareHardware stopped before the rings existed. It already logged
         * the specific reason; saying nothing here keeps the failure
         * attributable to one place. */
        return STATUS_SUCCESS;
    }
    if (context->InterruptPhaseComplete) {
        if (context->FirmwareStoppedByD0Exit) {
            /*
             * Back from a sleep or hibernate (a Fast Startup boot is one).
             * D0Exit stopped the rings and reset function 0 on the way down,
             * and the function lost power or was reset since, so the
             * firmware this start booted is gone. The interrupt phase is not
             * idempotent and cannot be re-run in place; a restart takes the
             * device through ReleaseHardware -> PrepareHardware -> a fresh
             * attach, which is the path a devnode restart exercises on every
             * bench cycle. Until then every command refuses cleanly
             * (FirmwareRunning is FALSE) and nothing reads TCM.
             */
            WIFI_LOG(DPFLTR_WARNING_LEVEL, "%s",
                     "D0 re-entry after a sleep/hibernate D0Exit: requesting "
                     "a device restart to boot the firmware again\n");
            WdfDeviceSetFailed(Device, WdfDeviceFailedAttemptRestart);
            return STATUS_SUCCESS;
        }
        /*
         * A D0 exit/entry cycle without an intervening ReleaseHardware. The
         * firmware is already resident and the rings are already live, so
         * re-running the boot would be actively wrong. Declining is honest;
         * silently re-running would corrupt a working device.
         */
        WIFI_LOG(DPFLTR_WARNING_LEVEL, "%s",
                "D0 re-entry without ReleaseHardware: the interrupt-dependent "
                "phase has already run and is not idempotent, so it is being "
                "skipped. This driver does not support D3 for this device\n");
        /* D0Exit stopped the poll timer without stopping the firmware (the
         * hibernation-path target): resume polling the live rings. */
        if (context->Hardware.FirmwareRunning)
            AppleBcmWifiStartPollTimer(context);
        return STATUS_SUCCESS;
    }

    {
        BOOLEAN isReattach = context->InPlaceReattachPending;
        const ULONG maxAttempts = isReattach ? 3u : 1u;
        BOOLEAN needRetryPrep = FALSE;
        ULONG attempt;

        if (isReattach && AppleBcmWifiWaitForSiblingBtSettle(context)) {
            NTSTATUS settleStatus = AppleBcmWifiHwSetPassive(context);
            if (!NT_SUCCESS(settleStatus)) {
                WIFI_LOG(DPFLTR_WARNING_LEVEL,
                         "in-place S4 re-attach: post-fn1-settle HwSetPassive "
                         "failed (0x%08lx); scheduling full in-place re-prep\n",
                         settleStatus);
                needRetryPrep = TRUE;
            }
        }

        status = STATUS_UNSUCCESSFUL;
        for (attempt = 0; attempt < maxAttempts; attempt++) {
            context->ReattachAttempt = isReattach ? (attempt + 1u) : 0u;
            context->SuppressGetVerSetFailed =
                (BOOLEAN)(isReattach && (attempt + 1u < maxAttempts));

            if (attempt > 0 || needRetryPrep) {
                needRetryPrep = FALSE;
                WIFI_LOG(DPFLTR_WARNING_LEVEL,
                         "in-place S4 re-attach: preparing clean in-place "
                         "retry on existing PDO (attempt %lu of %lu)\n",
                         attempt + 1u, maxAttempts);
                AppleBcmWifiStopPollTimer(context);
                AppleBcmWifiHwDrainAccessors(context);
                AppleBcmWifiHwStop(context);
                AppleBcmWifiHwQuiesceForRelease(
                    context, APPLE_BCM_WIFI_QUIESCE_SITE_D0_POST_FAILED);
                AppleBcmWifiDelayMs(500);

                (VOID)AppleBcmWifiHwReopenBarGate(context);
                context->QuiesceSiteThisStart = 0;
                context->PollTimerBackedOff = FALSE;
                context->PollLastInterruptsClaimed = 0;
                context->PollNoMsiMsgStreak = 0;
                context->StartTelemetry.d0_sys_mem_edge_performed = 0u;
                context->StartTelemetry.tcm_reedge_performed = 0u;

                AppleBcmWifiReleaseDartClient(context);
                status = AppleBcmWifiAcquireDartClient(context);
                context->DartClientActive = NT_SUCCESS(status);
                if (NT_SUCCESS(status))
                    status = AppleBcmWifiHwIdentify(context);
                if (NT_SUCCESS(status))
                    status = AppleBcmWifiHwSetPassive(context);
                if (!NT_SUCCESS(status)) {
                    WIFI_LOG(DPFLTR_ERROR_LEVEL,
                             "in-place S4 re-attach retry %lu prep failed "
                             "(0x%08lx)\n",
                             attempt + 1u, status);
                    continue;
                }
            }

            status =
                AppleBcmWifiStartInterruptDependentPhase(context, isReattach);
            if (NT_SUCCESS(status))
                break;
            WIFI_LOG(DPFLTR_WARNING_LEVEL,
                     "in-place S4 re-attach attempt %lu of %lu failed "
                     "(0x%08lx)\n",
                     attempt + 1u, maxAttempts, status);
        }

        context->SuppressGetVerSetFailed = FALSE;
        context->ReattachAttempt = 0;
        context->InterruptPhaseComplete = TRUE;
        context->InPlaceReattachPending = FALSE;

        AppleBcmInterruptDiagSummarize(&context->InterruptFacts,
                                       context->Hardware.InterruptsClaimed,
                                       "AppleBcmWifi");

        if (!NT_SUCCESS(status)) {
            AppleBcmWifiStopPollTimer(context);
            /*
             * Quiesce in place while the function still decodes (0.149.0.0):
             * whether or not the framework runs D0Exit after this failure, it
             * powers the function down before ReleaseHardware. The drain comes
             * first so no WDI command is mid-wait when the rings stop; the gate
             * then closes, and a D0Exit that does follow plans no device access.
             */
            AppleBcmWifiHwDrainAccessors(context);
            AppleBcmWifiHwStop(context);
            AppleBcmWifiHwQuiesceForRelease(
                context, APPLE_BCM_WIFI_QUIESCE_SITE_D0_POST_FAILED);
            AppleBcmWifiHwCloseBarGate(context);
            context->StartTelemetry.terminal_status = (int32_t)status;
            AppleBcmWifiPublishTelemetry(
                context, TRUE, APPLE_BCM_WIFI_PUBLISH_SITE_D0_POST_FAILED);
            if (isReattach) {
                WIFI_LOG(DPFLTR_ERROR_LEVEL,
                         "in-place S4 re-attach exhausted %lu attempts "
                         "(0x%08lx); requesting device restart fallback\n",
                         maxAttempts, status);
                WdfDeviceSetFailed(Device, WdfDeviceFailedAttemptRestart);
                return STATUS_SUCCESS;
            }
            return status;
        }
    }
    AppleBcmWifiSetStage(context, APPLE_BCM_WIFI_STAGE_COMPLETE, status);
    AppleBcmWifiPublishTelemetry(context, TRUE,
                                 APPLE_BCM_WIFI_PUBLISH_SITE_D0_POST_COMPLETE);
    return STATUS_SUCCESS;
}

/*
 * The portable plan is written against these values; a WDK whose enum moved
 * would silently turn "D3Final" into something else.
 */
C_ASSERT(WdfPowerDeviceInvalid == APPLE_BCM_WIFI_WDF_POWER_DEVICE_INVALID);
C_ASSERT(WdfPowerDeviceD0 == APPLE_BCM_WIFI_WDF_POWER_DEVICE_D0);
C_ASSERT(WdfPowerDeviceD1 == APPLE_BCM_WIFI_WDF_POWER_DEVICE_D1);
C_ASSERT(WdfPowerDeviceD2 == APPLE_BCM_WIFI_WDF_POWER_DEVICE_D2);
C_ASSERT(WdfPowerDeviceD3 == APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3);
C_ASSERT(WdfPowerDeviceD3Final == APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3_FINAL);
C_ASSERT(WdfPowerDevicePrepareForHibernation ==
         APPLE_BCM_WIFI_WDF_POWER_DEVICE_PREPARE_FOR_HIBERNATION);

/*
 * LEAVING D0 (0.149.0.0).
 *
 * MEASURED on the J514s, three times, the same instruction: a PASSIVE_LEVEL
 * TCM read through the BAR0 backplane window (TcmBackplaneCopyOut ->
 * HwRead32) took a synchronous external abort, ESR 0x92000410, and killed
 * the guest -- about 200 s and 271 s into boots whose Wi-Fi never associated,
 * and 448 s into a boot during Start -> Shut down with Fast Startup on.
 *
 * KMDF takes a device out of D0 as: this callback -> the Dx IRP, where
 * pci.sys puts the function in D3hot -> (for a stop or remove only)
 * ReleaseHardware. In D3hot a BAR read is an Unsupported Request, and this
 * root complex turns that into an abort. Before this callback existed nothing
 * stopped the 32 ms poll timer, a WDI work item's IOCTL wait, or the console
 * dump on an IOCTL timeout before the function stopped decoding -- and on a
 * sleep or hibernate there is no ReleaseHardware at all, so nothing EVER
 * stopped them. This is the last point at which the function is guaranteed
 * to decode, so everything that needs the device runs here, in the order
 * AppleBcmWifiPlanD0Exit() pins:
 *
 *   1. stop the poll timer (waits out a running tick)
 *   2. drain: mark closing, wait for every HwRundown holder to leave
 *   3. HwStop: mask and ack the mailbox, mark the rings dead
 *   4. the scoped F0 SSRESET quiesce, behind a config-space D0 proof -- so
 *      the firmware stops mastering before ReleaseHardware hands the DART
 *      back (the documented 0.69 order, now run while it is still safe)
 *   5. close the BAR gate
 *
 * Steps 3-4 are skipped for a synthetic device, for a gate a failed D0 entry
 * already closed, and for the hibernation-path target (never this device).
 * Returns STATUS_SUCCESS always: a D0Exit failure only makes the framework
 * mark the device failed, and the gate is closed either way.
 */
NTSTATUS
AppleBcmWifiEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context = AppleBcmWifiGetContext(Device);
    uint32_t plan;
    uint32_t steps = 0;

    plan = AppleBcmWifiPlanD0Exit(
        (uint32_t)TargetState, context->SyntheticDevice ? 1 : 0,
        AppleBcmWifiHwBarGateIsClosed(context) ? 1 : 0);

    context->StartTelemetry.d0_exit_count++;
    context->StartTelemetry.d0_exit_target_state = (uint32_t)TargetState;
    context->StartTelemetry.d0_exit_plan = plan;
    context->StartTelemetry.d0_exit_steps = 0;
    context->StartTelemetry.d0_exit_pnp_state =
        (uint32_t)WdfDeviceGetDevicePnpState(Device);
    context->StartTelemetry.d0_exit_power_policy_state =
        (uint32_t)WdfDeviceGetDevicePowerPolicyState(Device);
    context->StartTelemetry.d0_exit_uptime_100ns =
        (uint64_t)KeQueryInterruptTime();

    WIFI_LOG(DPFLTR_INFO_LEVEL,
             "D0Exit: target %d, plan 0x%03lx, pnp state 0x%lx, power "
             "policy state 0x%lx\n",
             (int)TargetState, (ULONG)plan,
             (ULONG)context->StartTelemetry.d0_exit_pnp_state,
             (ULONG)context->StartTelemetry.d0_exit_power_policy_state);

    if (!context->SyntheticDevice &&
        TargetState != WdfPowerDevicePrepareForHibernation) {
        InterlockedExchange(&context->D0ExitInProgress, 1);
        if ((plan & APPLE_BCM_WIFI_D0_EXIT_DRAIN) != 0)
            InterlockedExchange(&context->HwClosing, 1);
        if (context->RuntimeRecoveryWorkItem != NULL)
            WdfWorkItemFlush(context->RuntimeRecoveryWorkItem);
    }

    if ((plan & APPLE_BCM_WIFI_D0_EXIT_STOP_POLL) != 0) {
        AppleBcmWifiStopPollTimer(context);
        steps |= APPLE_BCM_WIFI_D0_EXIT_STOP_POLL;
    }
    if ((plan & APPLE_BCM_WIFI_D0_EXIT_DRAIN) != 0) {
        AppleBcmWifiHwDrainAccessors(context);
        steps |= APPLE_BCM_WIFI_D0_EXIT_DRAIN;
    }
    if ((plan & APPLE_BCM_WIFI_D0_EXIT_HW_STOP) != 0) {
        AppleBcmWifiHwStop(context);
        steps |= APPLE_BCM_WIFI_D0_EXIT_HW_STOP;
    }
    if ((plan & APPLE_BCM_WIFI_D0_EXIT_QUIESCE) != 0) {
        AppleBcmWifiHwQuiesceForRelease(context,
                                        APPLE_BCM_WIFI_QUIESCE_SITE_D0_EXIT);
        steps |= APPLE_BCM_WIFI_D0_EXIT_QUIESCE;
    }
    if ((plan & APPLE_BCM_WIFI_D0_EXIT_RESTART_ON_REENTRY) != 0) {
        context->FirmwareStoppedByD0Exit = TRUE;
        context->FirmwareReady = FALSE;
    }
    if ((plan & APPLE_BCM_WIFI_D0_EXIT_CLOSE_GATE) != 0) {
        AppleBcmWifiHwCloseBarGate(context);
        steps |= APPLE_BCM_WIFI_D0_EXIT_CLOSE_GATE;
    }

    context->StartTelemetry.d0_exit_steps = steps;
    /* Flushed: on a shutdown or a failed restart this may be the last record
     * the device ever writes. */
    AppleBcmWifiPublishTelemetry(context, TRUE,
                                 APPLE_BCM_WIFI_PUBLISH_SITE_D0_EXIT);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleBcmWifiEvtReleaseHardware(WDFDEVICE Device,
                               WDFCMRESLIST ResourcesTranslated)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context = AppleBcmWifiGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    WIFI_LOG(DPFLTR_INFO_LEVEL, "%s", "release-hardware\n");

    /*
     * WHAT WAS STILL HELD WHEN WE GOT HERE, recorded BEFORE anything is
     * released. On the refuse path PrepareHardware has already unwound, so a
     * healthy record shows ZERO. A non-zero value means the two unwind paths
     * disagree about who owns what -- the bug class that produces a
     * use-after-free during PnP removal.
     */
    context->StartTelemetry.release_hardware_count++;
    context->StartTelemetry.teardown_flags = 0;
    if (context->Bar0 != NULL)
        context->StartTelemetry.teardown_flags |=
            APPLE_BCM_WIFI_TEARDOWN_HELD_BAR0;
    if (context->Bar2 != NULL)
        context->StartTelemetry.teardown_flags |=
            APPLE_BCM_WIFI_TEARDOWN_HELD_BAR2;
    if (context->DartClientActive)
        context->StartTelemetry.teardown_flags |=
            APPLE_BCM_WIFI_TEARDOWN_HELD_DART;
    if (context->BusInterfaceAcquired)
        context->StartTelemetry.teardown_flags |=
            APPLE_BCM_WIFI_TEARDOWN_HELD_BUS_INTERFACE;
    if (context->Interrupt != NULL)
        context->StartTelemetry.teardown_flags |=
            APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT;
    if (context->FirmwareReady)
        context->StartTelemetry.teardown_flags |=
            APPLE_BCM_WIFI_TEARDOWN_HELD_FIRMWARE_READY;
    if (context->InterruptPhaseEligible)
        context->StartTelemetry.teardown_flags |=
            APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT_PHASE;
    AppleBcmWifiSetTeardownStage(context,
                                 APPLE_BCM_WIFI_TEARDOWN_RELEASE_ENTERED);

    if (context->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(context->DisplayStateHandle);
        context->DisplayStateHandle = NULL;
    }

    if (!context->SyntheticDevice) {
        BOOLEAN gateClosed;

        InterlockedExchange(&context->D0ExitInProgress, 1);
        InterlockedExchange(&context->HwClosing, 1);
        if (context->RuntimeRecoveryWorkItem != NULL)
            WdfWorkItemFlush(context->RuntimeRecoveryWorkItem);

        gateClosed = AppleBcmWifiHwBarGateIsClosed(context);

        /*
         * The poll timer first: its callback touches the rings and (on the
         * backplane backend) the config-space window, and both are about to
         * be torn down. Stop-with-wait is legal here (PASSIVE_LEVEL) and
         * PollStopping closes the callback's re-arm race. Normally D0Exit
         * stopped it already; stopping twice is harmless.
         */
        AppleBcmWifiStopPollTimer(context);
        /*
         * THE FUNCTION IS ALREADY IN D3HOT HERE (0.149.0.0). KMDF runs
         * D0Exit, then sends the Dx IRP, and only then calls this callback,
         * so with the gate closed every BAR read below would be the external
         * abort MEASURED on the J514s. D0Exit already stopped the rings and
         * quiesced the firmware while the function still decoded; this path
         * keeps that receipt and makes no device access. The gate is open
         * only when no D0Exit ran -- PrepareHardware failed and the function
         * never left D0 -- and then the quiesce below runs here, behind its
         * own config-space proof of D0.
         */
        context->StartTelemetry.release_gate_state = 0;
        if (gateClosed) {
            context->StartTelemetry.release_gate_state |=
                APPLE_BCM_WIFI_RELEASE_GATE_CLOSED_ON_ENTRY;
            if (context->QuiesceSiteThisStart != 0)
                context->StartTelemetry.release_gate_state |=
                    APPLE_BCM_WIFI_RELEASE_GATE_QUIESCED_IN_D0;
        } else {
            /* Nothing else may be mid-access while the release runs. */
            AppleBcmWifiHwDrainAccessors(context);
        }
        /*
         * Quiesce the device and hand the DART mappings back BEFORE the BARs
         * go away. The provider holds this function's client slot and its
         * arena PTEs until it is told otherwise; leaving them behind would
         * strand SID-1 mappings for a device that is no longer being driven,
         * and the next PrepareHardware would then find a carveout that no
         * longer matches the handoff descriptor's CRC. Previously this path
         * only cleared DartClientActive, which released nothing.
         */
        AppleBcmWifiHwStop(context);
        AppleBcmWifiSetTeardownStage(
            context, APPLE_BCM_WIFI_TEARDOWN_RELEASE_HW_STOPPED);
        /*
         * Leave function 0 RESET before its IOVAs vanish (0.69.0.0).
         * HwStop() masked the mailbox but the firmware itself is still
         * RUNNING -- the CA7 was released and nothing above ever takes that
         * back -- and the very next call retracts the DART arena it masters
         * DMA into. The reference ends teardown with the same scoped SSRESET
         * attach uses (brcmf_pcie_remove(), pcie.c:2977; brcmf_pcie_reset(),
         * pcie.c:1721) so the interval between driver lives is spent in
         * reset, not mid-master against a shared-domain DART. F0-scoped by
         * the same construction as the attach reset; refuses fail-closed
         * (recorded, zero device accesses) when its preconditions are gone
         * -- including the second ReleaseHardware call after a failed
         * PrepareHardware, where BAR0 is already unmapped.
         */
        if (!gateClosed) {
            AppleBcmWifiHwQuiesceForRelease(
                context, APPLE_BCM_WIFI_QUIESCE_SITE_RELEASE_HARDWARE);
            context->StartTelemetry.release_gate_state |=
                APPLE_BCM_WIFI_RELEASE_GATE_OPEN_QUIESCED_HERE;
        } else if (context->QuiesceSiteThisStart == 0) {
            /* Gate closed but nothing quiesced in D0 this start: record the
             * refusal (SKIPPED_NOT_D0, no device access) rather than leave
             * the receipt looking like the quiesce was never reached. */
            AppleBcmWifiHwQuiesceForRelease(
                context, APPLE_BCM_WIFI_QUIESCE_SITE_RELEASE_HARDWARE);
        }
        /* Firmware quiesced (or refused, recorded) BEFORE the DART handback:
         * the documented order is unchanged. Close the gate for good before
         * the BARs are unmapped. */
        AppleBcmWifiHwCloseBarGate(context);
        context->StartTelemetry.release_gate_state |=
            APPLE_BCM_WIFI_RELEASE_GATE_CLOSED_HERE;
        AppleBcmWifiSetTeardownStage(
            context, APPLE_BCM_WIFI_TEARDOWN_RELEASE_QUIESCED);
        AppleBcmWifiReleaseDartClient(context);
        AppleBcmWifiSetTeardownStage(
            context, APPLE_BCM_WIFI_TEARDOWN_RELEASE_DART_RELEASED);
        AppleBcmWifiReleaseBusInterface(context);
        AppleBcmWifiSetTeardownStage(
            context, APPLE_BCM_WIFI_TEARDOWN_RELEASE_BUS_RELEASED);
    }
    context->InterruptPhaseEligible = FALSE;
    context->InterruptPhaseComplete = FALSE;
    if (context->Bar0 != NULL) {
        MmUnmapIoSpace(context->Bar0, context->Bar0Length);
        context->Bar0 = NULL;
        context->Bar0Length = 0;
        context->Bar0Physical.QuadPart = 0;
    }
    if (context->Bar2 != NULL) {
        MmUnmapIoSpace(context->Bar2, context->Bar2Length);
        context->Bar2 = NULL;
        context->Bar2Length = 0;
        context->Bar2Physical.QuadPart = 0;
    }
    AppleBcmWifiSetTeardownStage(context,
                                 APPLE_BCM_WIFI_TEARDOWN_RELEASE_UNMAPPED);
    context->FirmwareReady = FALSE;
    context->DartClientActive = FALSE;
    AppleBcmWifiSetTeardownStage(context,
                                 APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * WDI command dispatch
 *
 * The whole surface lives in AppleBcmWifiWdi.c; this is only the framework
 * entry point that hands off to it.
 *
 * The note that used to sit here said the WDI parameter marshalling for
 * wificx 1.2 could not be verified because km/wlan/2.0/TlvGenerated_.hpp is
 * not on <wificx.h>'s include chain and no parser implementation was
 * available. The second half of that was wrong: the pinned WDK ships
 * Lib/10.0.26100.0/km/ARM64/wlan/2.0/WificxTLVGenParse.lib, a real ARM64
 * kernel-mode static library containing Microsoft's own TLV generator and
 * parser. The driver now links it and calls it, so the encoding is not
 * guessed at -- it is Microsoft's. See AppleBcmWifiWdi.h for the full
 * derivation, including why wlan/2.0 rather than wlan/1.0 is the right
 * pairing for WifiCx 1.2.
 * ========================================================================== */

VOID NTAPI
AppleBcmWifiEvtSendCommand(WDFDEVICE Device, WIFIREQUEST SendRequest)
{
    AppleBcmWifiWdiDispatch(Device, SendRequest);
}

NTSTATUS NTAPI
AppleBcmWifiEvtCreateAdapter(WDFDEVICE Device, NETADAPTER_INIT *AdapterInit)
{
    static const UCHAR syntheticAddress[6] = { 0x02, 0x41, 0x53,
                                               0x49, 0x00, 0x01 };
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context = AppleBcmWifiGetContext(Device);
    NET_ADAPTER_DATAPATH_CALLBACKS callbacks;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES linkCapabilities;
    NET_ADAPTER_LINK_LAYER_ADDRESS linkAddress;
    NET_ADAPTER_TX_CAPABILITIES txCapabilities;
    NET_ADAPTER_RX_CAPABILITIES rxCapabilities;
    WDF_OBJECT_ATTRIBUTES adapterAttributes;
    NETADAPTER adapter;
    NTSTATUS status;

    if (!context->FirmwareReady) {
        /*
         * THE ADAPTER-EXPOSURE GATE (audited 0.74.0.0). FirmwareReady is
         * TRUE only after firmware download, shared-info, rings, datapath,
         * GET_VERSION, version negotiation, the event mask, BRCMF_C_UP and
         * the capability publication have ALL succeeded in
         * AppleBcmWifiStartInterruptDependentPhase -- i.e. this gate is
         * "the transport is genuinely up", which is exactly what adapter
         * exposure must be conditioned on. The 0.70-era "devnode OK,
         * no adapter" shape was the OTHER side of this gate: GET_VERSION
         * timed out, FirmwareReady stayed FALSE, and whether WiFiCx ever
         * even called here was unrecorded. Now it is recorded either way.
         */
        context->StartTelemetry.adapter_state =
            APPLE_BCM_WIFI_ADAPTER_REFUSED_NOT_READY;
        context->StartTelemetry.adapter_exposure_status =
            (int32_t)STATUS_DEVICE_NOT_READY;
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                "create-adapter refused: FirmwareReady is FALSE\n");
        return STATUS_DEVICE_NOT_READY;
    }
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&callbacks,
                                        AppleBcmWifiEvtCreateTxQueue,
                                        AppleBcmWifiEvtCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(AdapterInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&adapterAttributes,
                                            APPLE_BCM_WIFI_OBJECT_CONTEXT);
    status = NetAdapterCreate(AdapterInit, &adapterAttributes, &adapter);
    if (!NT_SUCCESS(status)) {
        context->StartTelemetry.adapter_state =
            APPLE_BCM_WIFI_ADAPTER_CREATE_FAILED;
        context->StartTelemetry.adapter_exposure_status = (int32_t)status;
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "NetAdapterCreate failed 0x%08lx\n",
                status);
        return status;
    }
    AppleBcmWifiGetObjectContext(adapter)->DeviceContext = context;

    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&linkCapabilities,
                                              2400ULL * 1000 * 1000,
                                              2400ULL * 1000 * 1000);
    NetAdapterSetLinkLayerCapabilities(adapter, &linkCapabilities);
    NetAdapterSetLinkLayerMtuSize(adapter, 1500);
    /*
     * MAC address. The synthetic locally-administered address (02:41:53:...) is
     * used ONLY for the QEMU transport, where there is no real radio to have
     * one. On physical hardware the address comes from the firmware itself via
     * the "cur_etheraddr" iovar, which is what brcmfmac reads
     * (brcmf_c_preinit_dcmds). It is never invented: if the query fails, the
     * adapter is not started, because a wrong or made-up MAC on a real radio
     * would be an actively harmful thing to put on a network.
     */
    if (context->SyntheticDevice) {
        RtlCopyMemory(context->PermanentMac, syntheticAddress,
                      sizeof(context->PermanentMac));
        context->PermanentMacValid = TRUE;
        RtlCopyMemory(context->MacAddress, syntheticAddress,
                      sizeof(context->MacAddress));
        context->MacAddressValid = TRUE;
    } else {
        UCHAR address[6];
        uint16_t responseLength = 0;
        /* "cur_etheraddr" as a NUL-terminated iovar name, per fwil.c's
         * brcmf_fil_iovar_data_get framing. */
        static const char kCurEtherAddr[] = "cur_etheraddr";
        UCHAR request[sizeof(kCurEtherAddr) + 6];

        RtlZeroMemory(request, sizeof(request));
        RtlCopyMemory(request, kCurEtherAddr, sizeof(kCurEtherAddr));
        status = AppleBcmWifiHwIoctl(context, APPLE_BCM_WIFI_C_GET_VAR, request,
                                     (uint16_t)sizeof(request), address,
                                     (uint16_t)sizeof(address),
                                     &responseLength);
        if (!NT_SUCCESS(status) || responseLength < sizeof(address)) {
            context->StartTelemetry.adapter_state =
                APPLE_BCM_WIFI_ADAPTER_MAC_QUERY_FAILED;
            context->StartTelemetry.adapter_exposure_status =
                NT_SUCCESS(status) ? (int32_t)STATUS_DEVICE_DATA_ERROR
                                   : (int32_t)status;
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                    "cannot read the radio's own MAC address via the "
                    "cur_etheraddr iovar (0x%08lx, %u byte(s)); refusing to "
                    "start an adapter with a fabricated address\n",
                    status, responseLength);
            return NT_SUCCESS(status) ? STATUS_DEVICE_DATA_ERROR : status;
        }
        /*
         * Prefer the exact-machine ADT address over firmware's cur_etheraddr.
         * On Apple hardware the signed board NVRAM has no macaddr= record, so
         * cur_etheraddr is a new locally-administered fallback on every load.
         * Honor an explicit registry ProvisionedMacAddress override first, then
         * fall back to reading the factory MAC directly from the live EL2 ADT.
         */
        context->ProvisionedMacValid =
            AppleBcmWifiReadProvisionedMac(context->ProvisionedMac);
        if (context->ProvisionedMacValid) {
            WIFI_LOG(DPFLTR_INFO_LEVEL,
                     "using registry ProvisionedMacAddress "
                     "%02x:%02x:%02x:%02x:%02x:%02x\n",
                     context->ProvisionedMac[0], context->ProvisionedMac[1],
                     context->ProvisionedMac[2], context->ProvisionedMac[3],
                     context->ProvisionedMac[4], context->ProvisionedMac[5]);
        } else if (AppleBcmWifiReadLiveAdtMac(context->ProvisionedMac)) {
            context->ProvisionedMacValid = TRUE;
            WIFI_LOG(DPFLTR_INFO_LEVEL,
                     "using live ADT Wi-Fi MAC "
                     "%02x:%02x:%02x:%02x:%02x:%02x\n",
                     context->ProvisionedMac[0], context->ProvisionedMac[1],
                     context->ProvisionedMac[2], context->ProvisionedMac[3],
                     context->ProvisionedMac[4], context->ProvisionedMac[5]);
        }
        if (context->ProvisionedMacValid &&
            !RtlEqualMemory(address, context->ProvisionedMac, 6)) {
            struct apple_bcm_wifi_iovar_op setOp;
            UCHAR readback[6];
            UCHAR getReq[sizeof(kCurEtherAddr) + 6];
            uint16_t rlen = 0;
            NTSTATUS setStatus;
            NTSTATUS getStatus;

            RtlZeroMemory(&setOp, sizeof(setOp));
            BuildSetMacAddressOp(&setOp, context->ProvisionedMac);
            setStatus = AppleBcmWifiHwRunIovarOps(context, &setOp, 1);
            RtlZeroMemory(getReq, sizeof(getReq));
            RtlCopyMemory(getReq, kCurEtherAddr, sizeof(kCurEtherAddr));
            RtlZeroMemory(readback, sizeof(readback));
            getStatus = AppleBcmWifiHwIoctl(
                context, APPLE_BCM_WIFI_C_GET_VAR, getReq,
                (uint16_t)sizeof(getReq), readback, (uint16_t)sizeof(readback),
                &rlen);
            if (!NT_SUCCESS(setStatus) || !NT_SUCCESS(getStatus) ||
                rlen < sizeof(readback) ||
                !RtlEqualMemory(readback, context->ProvisionedMac, 6)) {
                WIFI_LOG(DPFLTR_ERROR_LEVEL,
                         "cannot apply provisioned ADT MAC "
                         "%02x:%02x:%02x:%02x:%02x:%02x "
                         "(set=0x%08lx get=0x%08lx len=%u)\n",
                         context->ProvisionedMac[0], context->ProvisionedMac[1],
                         context->ProvisionedMac[2], context->ProvisionedMac[3],
                         context->ProvisionedMac[4], context->ProvisionedMac[5],
                         (ULONG)setStatus, (ULONG)getStatus, rlen);
                return STATUS_DEVICE_DATA_ERROR;
            }
            RtlCopyMemory(address, readback, sizeof(address));
        }

        /* The provisioned/firmware address is the PERMANENT identity; never
         * rewritten by a per-port reset. */
        RtlCopyMemory(context->PermanentMac, address,
                      sizeof(context->PermanentMac));
        context->PermanentMacValid = TRUE;
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "permanent radio MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
                address[0], address[1], address[2], address[3], address[4],
                address[5]);

        /*
         * Precedence permanent < SET_ADAPTER_CONFIGURATION (0.139.0.0): if
         * WiFiCx configured an adapter MAC before the port existed, program it
         * to firmware now and verify the readback; only then does it become the
         * initial Port.CurrentMac. DOT11_RESET, the highest tier, is applied
         * later on its own OID. Failure falls back to the permanent MAC.
         */
        RtlCopyMemory(context->MacAddress, address, sizeof(context->MacAddress));
        if (!context->ProvisionedMacValid &&
            context->AdapterConfiguredMacValid &&
            !RtlEqualMemory(context->AdapterConfiguredMac, address, 6)) {
            struct apple_bcm_wifi_iovar_op setOp;
            UCHAR readback[6];
            uint16_t rlen = 0;
            NTSTATUS setStatus;
            NTSTATUS getStatus;
            UCHAR getReq[sizeof(kCurEtherAddr) + 6];

            RtlZeroMemory(&setOp, sizeof(setOp));
            BuildSetMacAddressOp(&setOp, context->AdapterConfiguredMac);
            setStatus = AppleBcmWifiHwRunIovarOps(context, &setOp, 1);

            RtlZeroMemory(getReq, sizeof(getReq));
            RtlCopyMemory(getReq, kCurEtherAddr, sizeof(kCurEtherAddr));
            RtlZeroMemory(readback, sizeof(readback));
            getStatus = AppleBcmWifiHwIoctl(
                context, APPLE_BCM_WIFI_C_GET_VAR, getReq,
                (uint16_t)sizeof(getReq), readback, (uint16_t)sizeof(readback),
                &rlen);
            context->StartTelemetry.firmware_set_mac_status = (int32_t)setStatus;
            context->StartTelemetry.firmware_get_mac_status = (int32_t)getStatus;
            if (NT_SUCCESS(setStatus) && NT_SUCCESS(getStatus) &&
                rlen >= sizeof(readback) &&
                RtlEqualMemory(readback, context->AdapterConfiguredMac, 6)) {
                RtlCopyMemory(context->MacAddress,
                              context->AdapterConfiguredMac,
                              sizeof(context->MacAddress));
                context->StartTelemetry.reset_mac_source =
                    APPLE_BCM_WIFI_MAC_SOURCE_ADAPTER_CFG;
                context->StartTelemetry.mac_generation++;
                RtlCopyMemory(context->StartTelemetry.firmware_mac_readback,
                              readback, 6);
                context->StartTelemetry.firmware_mac_verified = 1u;
                WIFI_LOG(DPFLTR_INFO_LEVEL,
                        "applied SET_ADAPTER_CONFIGURATION MAC "
                        "%02x:%02x:%02x:%02x:%02x:%02x as the initial "
                        "Port.CurrentMac\n",
                        readback[0], readback[1], readback[2], readback[3],
                        readback[4], readback[5]);
            } else {
                WIFI_LOG(DPFLTR_WARNING_LEVEL,
                        "could not program the adapter-configured MAC "
                        "(set=0x%08lx get=0x%08lx); using the permanent MAC\n",
                        (ULONG)setStatus, (ULONG)getStatus);
            }
        }
        context->MacAddressValid = TRUE;
    }
    /* PERMANENT link address is the firmware/OTP identity, never a MAC
     * override. CURRENT link address is Port.CurrentMac. */
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&linkAddress,
                                         sizeof(context->PermanentMac),
                                         context->PermanentMac);
    NetAdapterSetPermanentLinkLayerAddress(adapter, &linkAddress);
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&linkAddress,
                                         sizeof(context->MacAddress),
                                         context->MacAddress);
    NetAdapterSetCurrentLinkLayerAddress(adapter, &linkAddress);
    NET_ADAPTER_TX_CAPABILITIES_INIT(&txCapabilities, 1);
    txCapabilities.FragmentRingNumberOfElementsHint = 512;
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(
        &rxCapabilities, APPLE_BCM_WIFI_RX_STAGE_FRAME_SIZE, 1);
    rxCapabilities.FragmentRingNumberOfElementsHint = 512;
    NetAdapterSetDataPathCapabilities(adapter, &txCapabilities,
                                      &rxCapabilities);

    /*
     * RECEIVE FILTER CAPABILITIES (0.123.0.0) -- MANDATORY, and the fix for the
     * "medium never carries the 4-way handshake" bug. NDIS sets
     * OID_GEN_CURRENT_PACKET_FILTER when it brings the datapath up; a
     * NetAdapterCx driver that has not declared receive-filter capabilities
     * gives NetAdapterCx no filter to admit RX with, so every received frame
     * (the AP's EAPOL M1 included) is dropped before NDIS -- ReceivedUnicast
     * Packets stays 0 even as the driver delivers frames up, the supplicant
     * never sees M1, never emits M2, and WPA2 times out. The Microsoft WiFiCx
     * sample declares this in its NetvAdapter::ConfigureDataCapabilities; this
     * driver was omitting it. Advertise the standard station filter set
     * (directed/multicast/all-multicast/broadcast/promiscuous); NetAdapterCx
     * applies the OS's chosen filter to the system-managed RX buffers and
     * AppleBcmWifiEvtSetReceiveFilter records it.
     */
    {
        NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES rxFilterCaps;

        NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(
            &rxFilterCaps, AppleBcmWifiEvtSetReceiveFilter);
        rxFilterCaps.SupportedPacketFilters =
            NetPacketFilterFlagDirected | NetPacketFilterFlagMulticast |
            NetPacketFilterFlagAllMulticast | NetPacketFilterFlagBroadcast |
            NetPacketFilterFlagPromiscuous;
        rxFilterCaps.MaximumMulticastAddresses = 32;
        NetAdapterSetReceiveFilterCapabilities(adapter, &rxFilterCaps);
    }

    /*
     * The RX staging FIFO between the completion DPC and the RX advance
     * callback. Allocated once here rather than per-queue, because the DPC may
     * start producing frames as soon as the datapath is live -- which is
     * before NetAdapterCx has created any queue -- and dropping those would
     * lose exactly the first events an operator wants to see.
     */
    if (context->RxStage == NULL) {
        context->RxStage = (PAPPLE_BCM_WIFI_RX_STAGE_ENTRY)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            sizeof(APPLE_BCM_WIFI_RX_STAGE_ENTRY) *
                APPLE_BCM_WIFI_RX_STAGE_DEPTH,
            APPLE_BCM_WIFI_POOL_TAG);
        if (context->RxStage == NULL) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                    "cannot allocate the RX staging FIFO\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        KeInitializeSpinLock(&context->RxStageLock);
        context->RxStageHead = 0;
        context->RxStageTail = 0;
    }
    status = WifiAdapterInitialize(adapter);
    if (!NT_SUCCESS(status)) {
        context->StartTelemetry.adapter_state =
            APPLE_BCM_WIFI_ADAPTER_CREATE_FAILED;
        context->StartTelemetry.adapter_exposure_status = (int32_t)status;
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "WifiAdapterInitialize failed 0x%08lx\n",
                status);
        return status;
    }

    /*
     * 0.117 DIAG: capture the WiFiCx-assigned adapter TYPE and the port id.
     * The station-class indication subscriber (msgids 51-62 -> WifiCx+0x75e0)
     * is registered by WifiAdapterInitialize with a portid derived from the
     * port TYPE (STA type 1 -> portid 0). Our LINK_STATE_CHANGE carries an
     * all-zero WDI header (PortId 0), so it only matches a subscriber whose
     * portid filter is 0. If this adapter's type is not station, the
     * subscriber registers with portid != 0 and id-53 is dropped before the
     * media-connect handler -- the exact 0.116 symptom. Read live via the
     * diag block to confirm.
     */
    g_AppleBcmWifiDiag.WifiCxAdapterType = (ULONG)WifiAdapterGetType(adapter);
    g_AppleBcmWifiDiag.WifiCxPortId = WifiAdapterGetPortId(adapter);
    /* Cache for the LINK_STATE_CHANGE send path (0.118): the station-class
     * indication subscriber is keyed on this port id, not the connect task's
     * PortId 0. Captured here at PASSIVE_LEVEL; WifiAdapterGetPortId is not
     * callable from the (possibly DISPATCH) indication path. */
    context->Wdi.WifiCxPortId = (uint16_t)g_AppleBcmWifiDiag.WifiCxPortId;
    /* v67: surface the WiFiCx-assigned port id + adapter type in telemetry so
     * the PortId-consistency check does not need a debugger. */
    context->StartTelemetry.wificx_port_id =
        (uint16_t)g_AppleBcmWifiDiag.WifiCxPortId;
    context->StartTelemetry.wificx_adapter_type =
        (uint32_t)g_AppleBcmWifiDiag.WifiCxAdapterType;
    WIFI_LOG(DPFLTR_INFO_LEVEL,
             "WiFiCx adapter type=%lu portId=%lu\n",
             g_AppleBcmWifiDiag.WifiCxAdapterType,
             g_AppleBcmWifiDiag.WifiCxPortId);

    /*
     * Register zero-initialized media-change and WiFiCx wake capabilities
     * before NetAdapterStart, matching the reference IHV startup order while
     * explicitly advertising NO D3 PME# wake support. MediaConnect and
     * MediaDisconnect here are NetAdapterCx D3 wake-arming bits (not runtime
     * link-state reporting): D0Exit SSRESETs function 0, so arming PME across
     * Modern Standby -> Hibernate leaves sticky PMCSR.PME_Status=1
     * (0x0000c008) on S4 resume and triggers BCM4388 PCIe2 Error Attention /
     * TRAP 4.
     */
    {
        NET_ADAPTER_WAKE_MEDIA_CHANGE_CAPABILITIES wakeMediaCaps;
        WIFI_ADAPTER_WAKE_CAPABILITIES wakeCaps;

        NET_ADAPTER_WAKE_MEDIA_CHANGE_CAPABILITIES_INIT(&wakeMediaCaps);
        NetAdapterWakeSetMediaChangeCapabilities(adapter, &wakeMediaCaps);

        WIFI_ADAPTER_WAKE_CAPABILITIES_INIT(&wakeCaps);
        WifiAdapterSetWakeCapabilities(adapter, &wakeCaps);
    }

    /* The post-association Connected call must be a real state transition. */
    context->Adapter = adapter;

    if (!context->SyntheticDevice) {
        AppleBcmWifiSetOperationalMedia(
            context, MediaConnectStateDisconnected,
            AppleBcmWifiMediaSetStageAdapterInitialize, FALSE);
    }
    context->StartTelemetry.netadapter_start_enter++;
    status = NetAdapterStart(adapter);
    context->StartTelemetry.adapter_start_status = (int32_t)status; /* v53 */
    if (!NT_SUCCESS(status)) {
        context->StartTelemetry.adapter_state =
            APPLE_BCM_WIFI_ADAPTER_CREATE_FAILED;
        context->StartTelemetry.adapter_exposure_status = (int32_t)status;
        WIFI_LOG(DPFLTR_ERROR_LEVEL, "NetAdapterStart failed 0x%08lx\n",
                status);
        context->Adapter = NULL;
        return status;
    }
    context->LinkUp = FALSE;

    /*
     * Publish the live-diagnostics root now that the NETADAPTER exists. The
     * hypervisor reads g_AppleBcmWifiDiag to root a walk into WiFiCx's port
     * state (see APPLE_BCM_WIFI_DIAG). NetAdapterObjCtx is a real kernel
     * pointer inside the NETADAPTER object -- the neighbourhood the WiFiCx
     * port context is allocated in.
     */
    g_AppleBcmWifiDiag.DeviceContext = context;
    g_AppleBcmWifiDiag.NetAdapter = (PVOID)adapter;
    g_AppleBcmWifiDiag.NetAdapterObjCtx =
        (PVOID)AppleBcmWifiGetObjectContext(adapter);
    g_AppleBcmWifiDiag.WdfDevice = (PVOID)context->Device;
    RtlCopyMemory(g_AppleBcmWifiDiag.LocalMac, context->MacAddress,
                  sizeof(g_AppleBcmWifiDiag.LocalMac));
    g_AppleBcmWifiDiag.Magic = APPLE_BCM_WIFI_DIAG_MAGIC;

    /*
     * Create the single TX flow ring for the primary interface. brcmfmac keeps
     * one flow ring per (interface, destination, priority) tuple
     * (flowring.c); one ring for the primary interface's broadcast tuple is
     * enough to carry a real datapath, and adding per-destination rings later
     * is an optimisation rather than a correctness change.
     *
     * A failure here is not fatal to the adapter: the radio can still scan and
     * associate, and RX still works. TX is simply unavailable, which is
     * reported rather than hidden.
     */
    if (!context->SyntheticDevice) {
        static const UCHAR broadcast[6] = { 0xff, 0xff, 0xff,
                                            0xff, 0xff, 0xff };
        NTSTATUS flowStatus = AppleBcmWifiHwCreateTxFlowRing(
            context, context->MacAddress, broadcast);

        if (!NT_SUCCESS(flowStatus)) {
            WIFI_LOG(DPFLTR_ERROR_LEVEL,
                    "TX flow ring creation failed (0x%08lx); this adapter can "
                    "receive and associate but cannot transmit\n",
                    flowStatus);
        }
    }

    context->StartTelemetry.adapter_state = APPLE_BCM_WIFI_ADAPTER_CREATED;
    context->StartTelemetry.adapter_exposure_status = (int32_t)STATUS_SUCCESS;
    AppleBcmWifiSetStage(context, APPLE_BCM_WIFI_STAGE_ADAPTER_CREATED,
                         STATUS_SUCCESS);
    WIFI_LOG(DPFLTR_INFO_LEVEL, "%s", "adapter created\n");
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * NDIS datapath
 * ==========================================================================
 *
 * NetAdapterCx does not distinguish TX/RX queues by handle type --
 * NETTXQUEUE/NETRXQUEUE do not exist as separate types in this WDK; both
 * NetTxQueueCreate and NetRxQueueCreate hand back a plain NETPACKETQUEUE --
 * so a single shared advance callback cannot tell which ring-collection
 * accessor (NetTxQueueGetRingCollection vs NetRxQueueGetRingCollection) is
 * valid to call on it. Registering two distinct callbacks, one per queue,
 * avoids that ambiguity entirely.
 *
 * WHY THE DATAPATH COPIES. The device can only reach memory AppleDart.sys
 * mapped into this function's IOVA partition, i.e. the single arena. The OS's
 * TX fragments and RX buffers are ordinary system memory outside it. Mapping
 * them per packet would mean a page-table write plus a SID-1 TLB flush per
 * packet, on a domain shared with the Bluetooth function -- so the datapath
 * bounces through arena buffers instead. See the extended note in
 * AppleBcmWifiHardware.h.
 * ========================================================================== */

VOID
AppleBcmWifiSetOperationalMedia(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
    NET_IF_MEDIA_CONNECT_STATE MediaState,
    enum apple_bcm_wifi_media_set_stage Stage,
    BOOLEAN Force)
{
    NET_ADAPTER_LINK_STATE linkState;
    ULONG oldState;
    LONG64 sequence;

    if (Context->Adapter == NULL)
        return;

    oldState = Context->OperationalMediaState;
    if (!Force && oldState == (ULONG)MediaState)
        return;

    if (MediaState == MediaConnectStateDisconnected) {
        NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&linkState);
    } else if (MediaState == MediaConnectStateConnected) {
        NET_ADAPTER_LINK_STATE_INIT(
            &linkState, 2400ULL * 1000ULL * 1000ULL,
            MediaConnectStateConnected, MediaDuplexStateUnknown,
            NetAdapterPauseFunctionTypeUnsupported,
            NetAdapterAutoNegotiationFlagNone);
    } else {
        return;
    }

    sequence = InterlockedIncrement64(&Context->DatapathEventSequence);
    Context->StartTelemetry.set_link_state_old_state = oldState;
    Context->StartTelemetry.set_link_state_new_state = (uint32_t)MediaState;
    Context->StartTelemetry.set_link_state_stage = (uint32_t)Stage;
    Context->StartTelemetry.set_link_state_event_sequence = (uint64_t)sequence;
    Context->StartTelemetry.set_link_state_call_count++;
    Context->StartTelemetry.current_media_state = (uint32_t)MediaState;
    if (Stage == AppleBcmWifiMediaSetStageAdapterInitialize)
        Context->StartTelemetry.initial_link_state = (uint32_t)MediaState;

    NetAdapterSetLinkState(Context->Adapter, &linkState);
    Context->OperationalMediaState = (ULONG)MediaState;
    if (MediaState == MediaConnectStateConnected) {
        Context->StartTelemetry.media_set_connected_count++;
        Context->StartTelemetry.connect_step_mask |=
            APPLE_BCM_WIFI_CSTEP_MEDIA_SET;
    } else {
        Context->StartTelemetry.media_set_disconnected_count++;
    }
    (VOID)InterlockedExchange(&Context->WdiTraceDirty, 1);
}

static VOID
AppleBcmWifiNotifyRxAvailable(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    if (Context->RxQueue == NULL)
        return;
    /* Both a completion and the rearm backlog check can see the same
     * frames. Consume each NetAdapterCx notification request once. */
    if (InterlockedCompareExchange(&Context->RxNotificationEnabled, 0, 1) != 1) {
        Context->StartTelemetry.rx_notify_suppressed_disabled++;
        return;
    }

    Context->StartTelemetry.rx_notify_calls++;
    NetRxQueueNotifyMoreReceivedPacketsAvailable(Context->RxQueue);
}

/* RxStageLock must be held. Drops the NEW incoming frame on full so
 * RxStageTail remains exclusively owned by the consumer (EvtAdvanceRxQueue),
 * enabling single-lock batch dequeuing without per-packet spinlock traffic. */
static VOID
AppleBcmWifiStageReceiveLocked(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               const UCHAR *Frame, ULONG FrameLength)
{
    LONG head = Context->RxStageHead;
    LONG tail = InterlockedCompareExchange(&Context->RxStageTail, 0, 0);
    LONG next = (head + 1) % APPLE_BCM_WIFI_RX_STAGE_DEPTH;

    if (next == tail) {
        InterlockedIncrement(&Context->RxStageDropped);
        return;
    }
    Context->RxStage[head].Length = FrameLength;
    RtlCopyMemory(Context->RxStage[head].Frame, Frame, FrameLength);
    KeMemoryBarrier();
    InterlockedExchange(&Context->RxStageHead, next);
    InterlockedIncrement(&Context->RxIndicated);
}

VOID
AppleBcmWifiBeginEapolBuffering(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    KIRQL irql;

    if (Context->RxStage == NULL)
        return;

    KeAcquireSpinLock(&Context->RxStageLock, &irql);
    Context->StartTelemetry.eapol_dropped_epoch_change +=
        Context->PendingEapolCount;
    Context->PendingEapolHead = 0;
    Context->PendingEapolTail = 0;
    Context->PendingEapolCount = 0;
    Context->EapolBufferingActive = TRUE;
    Context->EapolReleaseReady = FALSE;
    KeReleaseSpinLock(&Context->RxStageLock, irql);
}

VOID
AppleBcmWifiClearBufferedEapol(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               BOOLEAN CountAsEpochChange)
{
    KIRQL irql;

    if (Context->RxStage == NULL)
        return;

    KeAcquireSpinLock(&Context->RxStageLock, &irql);
    if (CountAsEpochChange)
        Context->StartTelemetry.eapol_dropped_epoch_change +=
            Context->PendingEapolCount;
    Context->PendingEapolHead = 0;
    Context->PendingEapolTail = 0;
    Context->PendingEapolCount = 0;
    Context->EapolBufferingActive = FALSE;
    Context->EapolReleaseReady = FALSE;
    KeReleaseSpinLock(&Context->RxStageLock, irql);
}

VOID
AppleBcmWifiReleaseBufferedEapol(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    KIRQL irql;
    ULONG released = 0;

    if (Context->RxStage == NULL)
        return;

    KeAcquireSpinLock(&Context->RxStageLock, &irql);
    while (Context->PendingEapolCount != 0) {
        PAPPLE_BCM_WIFI_PENDING_EAPOL_FRAME pending =
            &Context->PendingEapol[Context->PendingEapolTail];
        LONG64 sequence;

        AppleBcmWifiStageReceiveLocked(Context, pending->Frame,
                                       pending->Length);
        Context->PendingEapolTail =
            (Context->PendingEapolTail + 1u) %
            APPLE_BCM_WIFI_PENDING_EAPOL_DEPTH;
        Context->PendingEapolCount--;
        Context->StartTelemetry.eapol_released++;
        sequence = InterlockedIncrement64(&Context->DatapathEventSequence);
        if (Context->StartTelemetry.first_eapol_release_sequence == 0)
            Context->StartTelemetry.first_eapol_release_sequence =
                (uint64_t)sequence;
        released++;
    }
    Context->EapolBufferingActive = FALSE;
    Context->EapolReleaseReady = TRUE;
    KeReleaseSpinLock(&Context->RxStageLock, irql);

    if (released != 0)
        AppleBcmWifiNotifyRxAvailable(Context);
}

/*
 * Producer side of the RX staging FIFO. Runs in the completion DPC, which
 * cannot touch a NET_RING (NetAdapterCx owns those indices and only the
 * advance callback may move them).
 *
 * On overrun the OLDEST frame is dropped and counted. Dropping the oldest
 * rather than the newest keeps the FIFO carrying the most recent traffic,
 * which is what a stalled receiver wants; either way the count is what makes
 * the condition visible instead of silent.
 */
BOOLEAN
AppleBcmWifiIndicateReceiveDeferred(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                    const UCHAR *Frame, ULONG FrameLength)
{
    KIRQL irql;
    BOOLEAN isEapol = FALSE;
    LONG64 sequence;

    if (Context->RxStage == NULL || FrameLength == 0 ||
        FrameLength > APPLE_BCM_WIFI_RX_STAGE_FRAME_SIZE)
        return FALSE;

    /* v59 EAPOL datapath trace: the mirror of the TX trace. If the AP's M1/M3
     * reach the host, they surface here as ethertype 0x888E with SA = the AP. */
    sequence = InterlockedIncrement64(&Context->DatapathEventSequence);
    if (FrameLength >= 14) {
        struct apple_bcm_wifi_start_telemetry_v1 *t = &Context->StartTelemetry;
        uint32_t et = ((uint32_t)Frame[12] << 8) | (uint32_t)Frame[13];
        t->dp_rx_total++;
        t->dp_rx_last_ethertype = et;
        RtlCopyMemory(t->dp_rx_last_sa, Frame + 6, 6);
        if (et == 0x888Eu) {
            isEapol = TRUE;
            t->dp_rx_eapol++;
            t->firmware_eapol_rx++;
            if (t->first_eapol_fw_sequence == 0)
                t->first_eapol_fw_sequence = (uint64_t)sequence;
        }
    }

    KeAcquireSpinLock(&Context->RxStageLock, &irql);
    if (isEapol && Context->EapolBufferingActive &&
        !Context->EapolReleaseReady) {
        if (Context->PendingEapolCount >=
            APPLE_BCM_WIFI_PENDING_EAPOL_DEPTH) {
            Context->StartTelemetry.eapol_buffer_overflow++;
        } else {
            PAPPLE_BCM_WIFI_PENDING_EAPOL_FRAME pending =
                &Context->PendingEapol[Context->PendingEapolHead];

            pending->Length = FrameLength;
            RtlCopyMemory(pending->Frame, Frame, FrameLength);
            Context->PendingEapolHead =
                (Context->PendingEapolHead + 1u) %
                APPLE_BCM_WIFI_PENDING_EAPOL_DEPTH;
            Context->PendingEapolCount++;
            Context->StartTelemetry.eapol_buffered++;
            if (Context->PendingEapolCount >
                Context->StartTelemetry.pending_eapol_peak)
                Context->StartTelemetry.pending_eapol_peak =
                    Context->PendingEapolCount;
        }
        KeReleaseSpinLock(&Context->RxStageLock, irql);
        return FALSE;
    }
    AppleBcmWifiStageReceiveLocked(Context, Frame, FrameLength);
    KeReleaseSpinLock(&Context->RxStageLock, irql);
    return TRUE;
}

/*
 * Ask NetAdapterCx to run the RX advance callback. Only meaningful once
 * the queue exists AND the framework has enabled notifications: the
 * EvtSetNotificationEnabled contract is edge-triggered, so waking it while
 * notifications are disabled is a violation. Frames staged while disabled
 * are not lost -- they stay in the FIFO and are flushed by the notify that
 * AppleBcmWifiEvtSetRxQueueNotification issues when the framework re-enables.
 */
VOID
AppleBcmWifiFlushRxNotification(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    AppleBcmWifiNotifyRxAvailable(Context);
}

VOID
AppleBcmWifiIndicateReceive(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                            const UCHAR *Frame, ULONG FrameLength)
{
    if (AppleBcmWifiIndicateReceiveDeferred(Context, Frame, FrameLength))
        AppleBcmWifiNotifyRxAvailable(Context);
}

/*
 * Record a deferred WiFiCx peer add/remove. Callable at any IRQL: publishes the
 * peer MAC under WdiLock and the op with an interlocked store, so the passive
 * poll timer (AppleBcmWifiServicePendingPeer) applies it at PASSIVE_LEVEL, which
 * is the only level WifiAdapterAddPeer/RemovePeer permit. A newer op simply
 * overwrites an unconsumed older one -- the link edge is the source of truth.
 */
static VOID
AppleBcmWifiRequestPeerOp(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, LONG Op,
                          const UCHAR *Address)
{
    KIRQL irql;

    KeAcquireSpinLock(&Context->WdiLock, &irql);
    RtlCopyMemory(Context->PendingPeerAddr, Address,
                  sizeof(Context->PendingPeerAddr));
    KeReleaseSpinLock(&Context->WdiLock, irql);
    (VOID)InterlockedExchange(&Context->PendingPeerOp, Op);
}

/*
 * Apply a pending peer op at PASSIVE_LEVEL (the poll timer). Mode 0 retains the
 * peer-address demux/AddPeer path. Mode 1 deliberately omits both, matching the
 * Microsoft sample when NETV_SUPPORT_TX_DEMUXING is undefined; connect
 * completion still runs here because association-frame fetches require PASSIVE.
 */
static VOID
AppleBcmWifiServicePendingPeer(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    LONG op;

    op = InterlockedExchange(&Context->PendingPeerOp,
                             APPLE_BCM_WIFI_PEER_OP_NONE);
    if (op == APPLE_BCM_WIFI_PEER_OP_NONE || Context->Adapter == NULL)
        return;

    if (op == APPLE_BCM_WIFI_PEER_OP_ADD) {
        if (!Context->SyntheticDevice &&
            (Context->ChipCommonId & 0xffffu) == APPLE_BCM_WIFI_CHIP_ID_4387) {
            AppleBcmWifiHwSetConnectedProfile(Context, TRUE);
        }
        Context->StartTelemetry.connect_step_mask |=
            APPLE_BCM_WIFI_CSTEP_SERVICE_PEER;
        Context->StartTelemetry.peer_add_skipped++;
        Context->StartTelemetry.single_queue_connects++;
        /* Association frame collection requires PASSIVE_LEVEL. */
        AppleBcmWifiWdiCompleteConnect(Context, TRUE);
    } else if (op == APPLE_BCM_WIFI_PEER_OP_REMOVE) {
        if (!Context->SyntheticDevice &&
            (Context->ChipCommonId & 0xffffu) == APPLE_BCM_WIFI_CHIP_ID_4387) {
            AppleBcmWifiHwSetConnectedProfile(Context, FALSE);
        }
        Context->StartTelemetry.peer_remove_skipped++;
        Context->PeerActive = FALSE;
    }
}

/*
 * Firmware events drive link state. The codes and the big-endian wire layout
 * are parsed by AppleBcmWifiParseEvent() (cited from fweh.h); this only maps
 * the decoded result onto NetAdapterCx's link state.
 */
VOID
AppleBcmWifiIndicateEvent(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                          const struct apple_bcm_wifi_event *Event)
{
    BOOLEAN up = Context->LinkUp;

    /*
     * v58 connect-event trace: record every firmware event (code/status/
     * reason/flags) into a 6-deep ring so a failed connect ("network not
     * available") can be traced to the exact firmware event that drove
     * AppleBcmWifiWdiCompleteConnect(FALSE). Cheap, lock-free, single-writer
     * (all events arrive on the same completion DPC).
     */
    {
        struct apple_bcm_wifi_start_telemetry_v1 *t = &Context->StartTelemetry;
        uint32_t slot = t->conn_evt_head % 6u;
        t->conn_evt_ring[slot][0] = Event->event_code;
        t->conn_evt_ring[slot][1] = Event->status;
        t->conn_evt_ring[slot][2] = Event->reason;
        t->conn_evt_ring[slot][3] = Event->flags;
        t->conn_evt_head = (t->conn_evt_head + 1u) % 6u;
        t->conn_evt_count++;
        t->conn_last_security = Context->Wdi.ConnectSecurity;
        t->conn_last_mfp = Context->Wdi.ConnectMfp;
    }

    switch (Event->event_code) {
    case APPLE_BCM_WIFI_EVENT_LINK:
        /* BRCMF_E_LINK carries the up/down sense in the flags' LINK bit; a
         * successful status with the link flag set means associated. */
        up = (Event->flags & 0x0001u) != 0;
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "firmware LINK event: %s (status=%lu reason=%lu)\n",
                up ? "up" : "down", Event->status, Event->reason);
        /*
         * A link-DOWN closes an outstanding disconnect synchronously -- no
         * peer-ordering constraint on teardown.
         *
         * A link-UP does NOT complete the connect here (0.106.0.0). WiFiCx only
         * starts the station datapath -- creates the per-peer TX queue, posts RX
         * buffers -- if WifiAdapterAddPeer has ALREADY run when it processes the
         * association-complete indication. The reference IHV driver
         * (WifiIhvPerformAssociation) calls AddPeer BEFORE indicating
         * association-complete for exactly this reason; doing it after (0.104/
         * 0.105) left the peer registered but the datapath never started
         * (tx_queue_created stayed 0, the staged EAPOL M1 was never delivered).
         * So on link-up we only request the peer add (below); the matching
         * AppleBcmWifiWdiCompleteConnect(TRUE) is issued by
         * AppleBcmWifiServicePendingPeer right AFTER WifiAdapterAddPeer, in this
         * same passive poll tick (the ring drain that delivered this event and
         * ServicePendingPeer run back-to-back in AppleBcmWifiEvtPollTimer).
         */
        if (!up) {
            AppleBcmWifiWdiCompleteDisconnect(Context);
            (VOID)AppleBcmWifiWdiIndicateUnsolicitedDisconnect(
                Context, APPLE_BCM_WIFI_UNSOLICITED_LINK_LOST, NULL);
        }
        break;
    case APPLE_BCM_WIFI_EVENT_DISASSOC_IND:
    case APPLE_BCM_WIFI_EVENT_DEAUTH_IND:
    case APPLE_BCM_WIFI_EVENT_DEAUTH:
        /*
         * DEAUTH(5) joined DEAUTH_IND(6)/DISASSOC_IND(12) in 0.74.0.0: the
         * 0.73 event mask enables it (audit W4-4) and brcmfmac's
         * brcmf_notify_connect_status treats all three as the same
         * link-loss (brcmf_is_linkdown includes DEAUTH), so an event that
         * now arrives must not fall into the default arm and change
         * nothing.
         */
        up = FALSE;
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "firmware %s event; link down (reason=%lu)\n",
                Event->event_code == APPLE_BCM_WIFI_EVENT_DISASSOC_IND
                    ? "DISASSOC_IND"
                    : (Event->event_code == APPLE_BCM_WIFI_EVENT_DEAUTH_IND
                           ? "DEAUTH_IND"
                           : "DEAUTH"),
                Event->reason);
        /* If a connect was in flight this is how it failed; otherwise complete
         * a host-requested disconnect or emit an unsolicited disassociation so
         * WlanSvc cleans up and reconnects cleanly instead of staying stuck in
         * "Connected, No Internet". */
        AppleBcmWifiWdiCompleteConnect(Context, FALSE);
        AppleBcmWifiWdiCompleteDisconnect(Context);
        (VOID)AppleBcmWifiWdiIndicateUnsolicitedDisconnect(
            Context,
            Event->event_code == APPLE_BCM_WIFI_EVENT_DISASSOC_IND
                ? APPLE_BCM_WIFI_UNSOLICITED_DISASSOC
                : APPLE_BCM_WIFI_UNSOLICITED_DEAUTH,
            NULL);
        break;
    case APPLE_BCM_WIFI_EVENT_ROAM:
        /*
         * ROAM(19). When BCM firmware autonomously switches to a different
         * BSSID on a multi-AP mesh network behind WiFiCx's back, do NOT
         * silently overwrite ConnectBssid: the new AP starts an EAPOL 4-way
         * handshake that WlanSvc ignores while believing it is still
         * authenticated to the old BSSID. Indicate an unsolicited
         * disassociation for the old BSSID and queue a generation-guarded
         * firmware DISASSOC for the stray BSSID so WlanSvc immediately
         * reconnects cleanly to the strongest AP with fresh keys.
         */
        if (Event->status == APPLE_BCM_WIFI_E_STATUS_SUCCESS &&
            Context->LinkUp) {
            KIRQL irql;
            BOOLEAN bssidChanged;

            KeAcquireSpinLock(&Context->WdiLock, &irql);
            bssidChanged = (BOOLEAN)!RtlEqualMemory(
                Context->Wdi.ConnectBssid, Event->address,
                sizeof(Context->Wdi.ConnectBssid));
            KeReleaseSpinLock(&Context->WdiLock, irql);

            if (bssidChanged) {
                WIFI_LOG(DPFLTR_WARNING_LEVEL,
                        "firmware ROAM event moved to new bssid "
                        "%02x:%02x:%02x:%02x:%02x:%02x underneath WiFiCx; "
                        "indicating disassociation for clean reconnect\n",
                        Event->address[0], Event->address[1],
                        Event->address[2], Event->address[3],
                        Event->address[4], Event->address[5]);
                up = FALSE;
                (VOID)AppleBcmWifiWdiIndicateUnsolicitedDisconnect(
                    Context, APPLE_BCM_WIFI_UNSOLICITED_ROAM, Event->address);
                break;
            }
        }
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "firmware ROAM event: status=%lu bssid "
                "%02x:%02x:%02x:%02x:%02x:%02x (same peer or link down; "
                "ignored)\n",
                Event->status, Event->address[0], Event->address[1],
                Event->address[2], Event->address[3], Event->address[4],
                Event->address[5]);
        return;
    case APPLE_BCM_WIFI_EVENT_MIC_ERROR:
        /*
         * MIC_ERROR(17), newly enabled. brcmfmac forwards this to
         * cfg80211_michael_mic_failure -- TKIP countermeasures. This driver
         * refuses TKIP outright at both the connect and the key-programming
         * boundary, so a MIC error against a CCMP-only configuration is a
         * firmware-level anomaly worth shouting about, not a state change
         * to fabricate. BRCMF_EVENT_MSG_GROUP (0x04) in flags names the
         * key kind, exactly as brcmf_notify_mic_status reads it.
         */
        WIFI_LOG(DPFLTR_ERROR_LEVEL,
                "firmware MIC_ERROR event (%s key, flags=0x%04x, "
                "peer %02x:%02x:%02x:%02x:%02x:%02x): this driver programs "
                "CCMP only, so a MIC failure should be impossible -- "
                "investigate before trusting this link\n",
                (Event->flags & 0x0004u) ? "group" : "pairwise", Event->flags,
                Event->address[0], Event->address[1], Event->address[2],
                Event->address[3], Event->address[4], Event->address[5]);
        return;
    case APPLE_BCM_WIFI_EVENT_SET_SSID:
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "firmware SET_SSID event: status=%lu (%s)\n", Event->status,
                Event->status == APPLE_BCM_WIFI_E_STATUS_SUCCESS
                    ? "join succeeded"
                    : "join failed");
        if (Event->status != APPLE_BCM_WIFI_E_STATUS_SUCCESS) {
            up = FALSE;
            /* The join itself was rejected -- there will be no LINK event, so
             * this is the only chance to complete the connect task. */
            AppleBcmWifiWdiCompleteConnect(Context, FALSE);
        }
        break;
    case APPLE_BCM_WIFI_EVENT_ESCAN_RESULT:
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "firmware escan result event: status=%lu %lu byte(s) of scan "
                "data\n",
                Event->status, Event->data_length);
        /*
         * Broadcom reports each BSS as a PARTIAL result and signals the end of
         * the sweep with a SUCCESS (or ABORT) status carrying no BSS payload.
         * Event->data points into the event buffer, which is reposted to
         * firmware as soon as this returns, so the indication path copies
         * everything it needs synchronously.
         */
        if (Event->status == APPLE_BCM_WIFI_E_STATUS_PARTIAL) {
            if (Event->data != NULL)
                AppleBcmWifiWdiIndicateScanResult(Context, Event->data,
                                                  Event->data_length);
        } else {
            AppleBcmWifiWdiCompleteScan(
                Context, Event->status == APPLE_BCM_WIFI_E_STATUS_SUCCESS);
        }
        return;
    case APPLE_BCM_WIFI_EVENT_PSK_SUP:
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "firmware PSK supplicant event: status=%lu reason=%lu\n",
                Event->status, Event->reason);
        break;
    default:
        WIFI_LOG(DPFLTR_INFO_LEVEL,
                "firmware event %lu (status=%lu reason=%lu, %lu byte(s))\n",
                Event->event_code, Event->status, Event->reason,
                Event->data_length);
        return;
    }

    if (up == Context->LinkUp || Context->Adapter == NULL)
        return;
    if (up) {
        /*
         * Only adopt a firmware LINK-up edge when Windows actually has a
         * WDI_TASK_CONNECT in flight. Firmware-autonomous re-associations
         * after a deauth/roam have no matching WDI connect task and used to
         * spin single_queue_connects/peer_remove_skipped endlessly while the
         * NetAdapter stayed disconnected.
         */
        if (!AppleBcmWifiWdiHasPendingConnect(Context)) {
            WIFI_LOG(DPFLTR_WARNING_LEVEL,
                    "ignoring unsolicited firmware LINK up from "
                    "%02x:%02x:%02x:%02x:%02x:%02x with no WDI_TASK_CONNECT "
                    "in flight; queuing stray DISASSOC\n",
                    Event->address[0], Event->address[1], Event->address[2],
                    Event->address[3], Event->address[4], Event->address[5]);
            AppleBcmWifiWdiQueueStrayDisassoc(Context, Event->address);
            return;
        }
        /* For wildcard-BSSID joins (PreferredBSSEntryList absent), record the
         * actual AP BSSID from the LINK-up event so ASSOCIATION_RESULT and
         * subsequent disassociation indications name the real peer. */
        {
            KIRQL irql;
            BOOLEAN bssidZero = TRUE;
            BOOLEAN eventNonZero = FALSE;
            ULONG i;

            KeAcquireSpinLock(&Context->WdiLock, &irql);
            for (i = 0; i < sizeof(Context->Wdi.ConnectBssid); ++i) {
                if (Context->Wdi.ConnectBssid[i] != 0u)
                    bssidZero = FALSE;
                if (Event->address[i] != 0u)
                    eventNonZero = TRUE;
            }
            if (bssidZero && eventNonZero) {
                RtlCopyMemory(Context->Wdi.ConnectBssid, Event->address,
                              sizeof(Context->Wdi.ConnectBssid));
            }
            KeReleaseSpinLock(&Context->WdiLock, irql);
        }
        Context->LinkUp = TRUE;
        Context->StartTelemetry.connect_step_mask |=
            APPLE_BCM_WIFI_CSTEP_LINKUP; /* v67 */
        AppleBcmWifiRequestPeerOp(Context, APPLE_BCM_WIFI_PEER_OP_ADD,
                                  Context->Wdi.ConnectBssid);
    } else {
        Context->LinkUp = FALSE;
        AppleBcmWifiHwDetachUnicastFlowRing(Context);
        AppleBcmWifiSetOperationalMedia(
            Context, MediaConnectStateDisconnected,
            AppleBcmWifiMediaSetStageDisconnect, FALSE);
        AppleBcmWifiClearBufferedEapol(Context, TRUE);
        /* Symmetric teardown: drop the peer so WiFiCx stops the data path. */
        AppleBcmWifiRequestPeerOp(Context, APPLE_BCM_WIFI_PEER_OP_REMOVE,
                                  Context->Wdi.ConnectBssid);
    }
}

/*
 * OID_GEN_CURRENT_PACKET_FILTER handler (0.123.0.0). THE MISSING DATAPATH
 * CONTRACT that kept the 4-way handshake from ever running.
 *
 * A NetAdapterCx driver must DECLARE receive-filter capabilities
 * (NetAdapterSetReceiveFilterCapabilities, below) and provide this callback,
 * or NDIS cannot set the current packet filter and NetAdapterCx delivers
 * NOTHING up the RX path. That is exactly what was observed on hardware: the
 * driver received the AP's EAPOL M1 and delivered it to NetAdapterCx
 * (dp_rx_delivered=3), yet Get-NetAdapterStatistics ReceivedUnicastPackets
 * stayed 0 -- NetAdapterCx dropped every frame because no packet filter was
 * ever established -- so the OS supplicant never saw M1, never sent M2
 * (dp_tx_total=0), and the handshake timed out ("Dynamic key exchange did not
 * succeed within configured time"). The Microsoft WiFiCx sample declares this
 * (netvadapterlibrary ConfigureDataCapabilities -> NetAdapterSetReceiveFilter
 * Capabilities with EvtSetReceiveFilter); this driver was the one skipping it.
 *
 * The firmware RX path already delivers only frames addressed to this station
 * plus the broadcast/multicast it was joined to, and NetAdapterCx applies the
 * requested filter to the system-managed RX buffers, so this handler only has
 * to record the filter and acknowledge -- there is no hardware filter to
 * program here.
 */
_Use_decl_annotations_
VOID NTAPI
AppleBcmWifiEvtSetReceiveFilter(NETADAPTER Adapter, NETRECEIVEFILTER Handle)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(Adapter)->DeviceContext;
    NET_PACKET_FILTER_FLAGS filter = NetReceiveFilterGetPacketFilter(Handle);

    (VOID)InterlockedExchange(&context->PacketFilter, (LONG)filter);
    WIFI_LOG(DPFLTR_INFO_LEVEL,
             "OID_GEN_CURRENT_PACKET_FILTER set to 0x%08lx; RX path enabled\n",
             (ULONG)filter);
}

NTSTATUS NTAPI
AppleBcmWifiEvtCreateTxQueue(NETADAPTER Adapter, NETTXQUEUE_INIT *TxQueueInit)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(Adapter)->DeviceContext;
    NET_PACKET_QUEUE_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    NETPACKETQUEUE queue;
    NTSTATUS status;

    NET_PACKET_QUEUE_CONFIG_INIT(&config, AppleBcmWifiEvtAdvanceTxQueue,
                                 AppleBcmWifiEvtSetTxQueueNotification,
                                 AppleBcmWifiEvtCancelTxQueue);
    config.EvtStart = AppleBcmWifiEvtStartTxQueue;
    config.EvtStop = AppleBcmWifiEvtStopTxQueue;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            APPLE_BCM_WIFI_OBJECT_CONTEXT);
    status = NetTxQueueCreate(TxQueueInit, &attributes, &config, &queue);
    if (!NT_SUCCESS(status))
        return status;

    /* Query the fragment virtual-address extension once, here, rather than in
     * the advance callback: the query is queue-scoped setup, not datapath. */
    {
        NET_EXTENSION_QUERY query;

        NET_EXTENSION_QUERY_INIT(&query, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                                 NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
                                 NetExtensionTypeFragment);
        NetTxQueueGetExtension(queue, &query,
                               &context->TxVirtualAddressExtension);
    }
    AppleBcmWifiGetObjectContext(queue)->DeviceContext = context;
    context->TxQueue = queue;
    /* v53 discriminator: WiFiCx created the TX datapath queue -> it got past
     * adapter config into the operational datapath. Persisted by the poll timer. */
    context->StartTelemetry.tx_queue_created++;
    (VOID)InterlockedExchange(&context->WdiTraceDirty, 1);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI
AppleBcmWifiEvtCreateRxQueue(NETADAPTER Adapter, NETRXQUEUE_INIT *RxQueueInit)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(Adapter)->DeviceContext;
    NET_PACKET_QUEUE_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    NETPACKETQUEUE queue;
    NTSTATUS status;

    NET_PACKET_QUEUE_CONFIG_INIT(&config, AppleBcmWifiEvtAdvanceRxQueue,
                                 AppleBcmWifiEvtSetRxQueueNotification,
                                 AppleBcmWifiEvtCancelRxQueue);
    config.EvtStart = AppleBcmWifiEvtStartRxQueue;
    config.EvtStop = AppleBcmWifiEvtStopRxQueue;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            APPLE_BCM_WIFI_OBJECT_CONTEXT);
    status = NetRxQueueCreate(RxQueueInit, &attributes, &config, &queue);
    if (!NT_SUCCESS(status))
        return status;

    {
        NET_EXTENSION_QUERY query;

        NET_EXTENSION_QUERY_INIT(&query, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                                 NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
                                 NetExtensionTypeFragment);
        NetRxQueueGetExtension(queue, &query,
                               &context->RxVirtualAddressExtension);
    }
    AppleBcmWifiGetObjectContext(queue)->DeviceContext = context;
    context->RxQueue = queue;
    context->StartTelemetry.rx_queue_created++; /* v53 discriminator */
    (VOID)InterlockedExchange(&context->WdiTraceDirty, 1);
    return STATUS_SUCCESS;
}

/*
 * RX notification gate. MANDATORY: NET_PACKET_QUEUE_CONFIG_INIT annotates
 * EvtSetNotificationEnabled _In_ (required), and passing NULL made
 * NetRxQueueCreate/NetTxQueueCreate bugcheck 0x19E (BUGCODE_NETADAPTER_DRIVER)
 * the instant the datapath started. Runs at PASSIVE_LEVEL.
 *
 * The producer (AppleBcmWifiIndicateReceive, completion DPC/poll) wakes the
 * framework per staged frame, but only while notifications are enabled. When
 * the framework re-enables, any frame that arrived during the disabled window
 * is still in the staging FIFO, so wake it once here if the FIFO is non-empty.
 * The flag is published (InterlockedExchange) BEFORE the backlog check so the
 * producer either observes "enabled" and wakes, or is caught by this check --
 * no wake is ever lost. An empty FIFO issues no wake, so the framework is never
 * re-entered with nothing to do (no busy loop).
 */
VOID NTAPI
AppleBcmWifiEvtSetRxQueueNotification(NETPACKETQUEUE PacketQueue,
                                     BOOLEAN NotificationEnabled)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(PacketQueue)->DeviceContext;
    KIRQL irql;
    BOOLEAN backlog;

    InterlockedExchange(&context->RxNotificationEnabled,
                        NotificationEnabled ? 1 : 0);
    context->StartTelemetry.rx_notification_enabled =
        NotificationEnabled ? 1u : 0u;
    if (!NotificationEnabled)
        return;

    KeAcquireSpinLock(&context->RxStageLock, &irql);
    backlog = (BOOLEAN)(context->RxStageHead != context->RxStageTail);
    KeReleaseSpinLock(&context->RxStageLock, irql);
    if (backlog)
        AppleBcmWifiNotifyRxAvailable(context);
}

VOID NTAPI
AppleBcmWifiEvtStartTxQueue(NETPACKETQUEUE PacketQueue)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(PacketQueue)->DeviceContext;

    context->StartTelemetry.tx_queue_start_count++;
}

VOID NTAPI
AppleBcmWifiEvtStartRxQueue(NETPACKETQUEUE PacketQueue)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(PacketQueue)->DeviceContext;

    context->StartTelemetry.rx_queue_start_count++;
}

VOID NTAPI
AppleBcmWifiEvtStopTxQueue(NETPACKETQUEUE PacketQueue)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(PacketQueue)->DeviceContext;

    InterlockedExchange(&context->TxNotificationEnabled, 0);
    InterlockedExchange(&context->TxBackpressured, 0);
    context->StartTelemetry.tx_queue_stop_count++;
}

VOID NTAPI
AppleBcmWifiEvtStopRxQueue(NETPACKETQUEUE PacketQueue)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(PacketQueue)->DeviceContext;

    context->StartTelemetry.rx_queue_stop_count++;
}

/*
 * TX notification gate. MANDATORY for the same reason as the RX gate.
 * AppleBcmWifiEvtAdvanceTxQueue transmits AND releases every packet in the same
 * pass -- there is no deferred TX-status completion in this driver, so there is
 * never asynchronous "more completed packets" work to announce and no
 * NetTxQueueNotifyMoreCompletedPacketsAvailable call is warranted. The callback
 * still must exist; it only records the state. Runs at PASSIVE_LEVEL.
 */
VOID
AppleBcmWifiNotifyTxSpaceAvailable(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    if (Context == NULL || Context->TxQueue == NULL)
        return;
    if (InterlockedCompareExchange(&Context->TxNotificationEnabled, 0, 0) == 0)
        return;
    if (InterlockedExchange(&Context->TxBackpressured, 0) != 0)
        NetTxQueueNotifyMoreCompletedPacketsAvailable(Context->TxQueue);
}

VOID NTAPI
AppleBcmWifiEvtSetTxQueueNotification(NETPACKETQUEUE PacketQueue,
                                     BOOLEAN NotificationEnabled)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(PacketQueue)->DeviceContext;

    InterlockedExchange(&context->TxNotificationEnabled,
                        NotificationEnabled ? 1 : 0);
    if (!NotificationEnabled)
        return;

    /* If EvtAdvanceTxQueue left unsubmitted packets due to TX flow-ring
     * backpressure, wake NetAdapterCx immediately if space has already opened
     * up (Dekker re-check against TX_STATUS completions). */
    if (InterlockedCompareExchange(&context->TxBackpressured, 0, 0) != 0 &&
        AppleBcmWifiHwHasTxSpace(context)) {
        if (InterlockedExchange(&context->TxBackpressured, 0) != 0)
            NetTxQueueNotifyMoreCompletedPacketsAvailable(PacketQueue);
    }
}

/*
 * WiFiCx exposes this adapter as NdisMediumNative802_11, so NetAdapterCx and
 * Native Wi-Fi exchange 802.11 MSDUs. The BCM4388 full-MAC msgbuf protocol is
 * an Ethernet data path. These two small adapters form the missing boundary:
 *
 *   firmware RX Ethernet-II -> From-DS 802.11 data + RFC 1042 LLC/SNAP
 *   OS TX native 802.11      -> Ethernet-II for Broadcom msgbuf
 *
 * Management frames remain on the WiFiCx command/indication path; this is
 * only the NetAdapterCx data queue. The synthesized receive sequence number is
 * monotonic modulo 4096 because firmware has already performed MPDU duplicate
 * filtering before delivering each Ethernet MSDU.
 */
#define APPLE_BCM_WIFI_DOT11_DATA_HEADER_SIZE 24u
#define APPLE_BCM_WIFI_LLC_SNAP_HEADER_SIZE 8u

static BOOLEAN
AppleBcmWifiEthernetToNativeWifi(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, const UCHAR *Ethernet,
    ULONG EthernetLength, UCHAR *Native, ULONG NativeCapacity,
    PULONG NativeLength)
{
    static const UCHAR llcPrefix[6] = {0xaau, 0xaau, 0x03u,
                                       0x00u, 0x00u, 0x00u};
    const UCHAR *bssid = Context->Wdi.ConnectBssid;
    USHORT sequenceControl;
    ULONG length;
    BOOLEAN haveBssid = FALSE;
    ULONG i;

    *NativeLength = 0;
    if (EthernetLength < 14u)
        return FALSE;
    length = EthernetLength + APPLE_BCM_WIFI_DOT11_DATA_HEADER_SIZE +
             APPLE_BCM_WIFI_LLC_SNAP_HEADER_SIZE - 14u;
    if (length > NativeCapacity)
        return FALSE;

    for (i = 0; i < 6u; ++i) {
        if (bssid[i] != 0u) {
            haveBssid = TRUE;
            break;
        }
    }

    RtlZeroMemory(Native, APPLE_BCM_WIFI_DOT11_DATA_HEADER_SIZE);
    Native[0] = 0x08u; /* type=data, subtype=data */
    Native[1] = 0x02u; /* From DS */
    RtlCopyMemory(Native + 4u, Ethernet, 6u); /* Address 1 = DA */
    RtlCopyMemory(Native + 10u, haveBssid ? bssid : Ethernet + 6u,
                  6u); /* Address 2 = BSSID/TA */
    RtlCopyMemory(Native + 16u, Ethernet + 6u, 6u); /* Address 3 = SA */
    sequenceControl = (USHORT)(((ULONG)InterlockedIncrement(
                                    &Context->RxDot11Sequence) &
                                0x0fffu)
                               << 4);
    Native[22] = (UCHAR)(sequenceControl & 0xffu);
    Native[23] = (UCHAR)(sequenceControl >> 8);
    RtlCopyMemory(Native + APPLE_BCM_WIFI_DOT11_DATA_HEADER_SIZE,
                  llcPrefix, sizeof(llcPrefix));
    Native[30] = Ethernet[12];
    Native[31] = Ethernet[13];
    RtlCopyMemory(Native + 32u, Ethernet + 14u, EthernetLength - 14u);
    *NativeLength = length;
    return TRUE;
}

static BOOLEAN
AppleBcmWifiPrepareTxPacket(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                            const NET_RING *FragmentRing,
                            const NET_PACKET *Packet, PULONG PreparedLength)
{
    struct apple_bcm_wifi_tx_frame_plan plan;
    UCHAR prefix[APPLE_BCM_WIFI_TX_PREFIX_SIZE];
    PUCHAR txBuffer;
    ULONG frameLength = 0;
    ULONG prefixLength = 0;
    ULONG fragmentIndex = Packet->FragmentIndex;
    ULONG remaining = Packet->FragmentCount;
    ULONG payloadCopied = 0;
    SIZE_T payloadOffset;

    *PreparedLength = 0;
    while (remaining-- > 0) {
        NET_FRAGMENT *fragment =
            NetRingGetFragmentAtIndex(FragmentRing, fragmentIndex);
        NET_FRAGMENT_VIRTUAL_ADDRESS *virtualAddress =
            NetExtensionGetFragmentVirtualAddress(
                &Context->TxVirtualAddressExtension, fragmentIndex);
        ULONG copyLength;

        if (virtualAddress == NULL || virtualAddress->VirtualAddress == NULL ||
            fragment->Offset > fragment->Capacity ||
            fragment->ValidLength > fragment->Capacity - fragment->Offset ||
            fragment->ValidLength >
                APPLE_BCM_WIFI_TX_BUFFER_SIZE - frameLength)
            return FALSE;

        copyLength = (ULONG)fragment->ValidLength;
        if (copyLength > sizeof(prefix) - prefixLength)
            copyLength = (ULONG)sizeof(prefix) - prefixLength;
        if (copyLength != 0) {
            RtlCopyMemory(prefix + prefixLength,
                          (PUCHAR)virtualAddress->VirtualAddress +
                              fragment->Offset,
                          copyLength);
            prefixLength += copyLength;
        }
        frameLength += (ULONG)fragment->ValidLength;
        fragmentIndex = NetRingIncrementIndex(FragmentRing, fragmentIndex);
    }

    if (!AppleBcmWifiPlanTxFrame(prefix, prefixLength, frameLength, &plan) ||
        plan.ethernet_length > APPLE_BCM_WIFI_TX_BUFFER_SIZE)
        return FALSE;

    txBuffer = AppleBcmWifiHwGetTxBuffer(Context);
    if (txBuffer == NULL)
        return FALSE;
    RtlCopyMemory(txBuffer, plan.ethernet_header,
                  APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE);

    fragmentIndex = Packet->FragmentIndex;
    remaining = Packet->FragmentCount;
    payloadOffset = plan.payload_offset;
    while (remaining-- > 0) {
        NET_FRAGMENT *fragment =
            NetRingGetFragmentAtIndex(FragmentRing, fragmentIndex);
        NET_FRAGMENT_VIRTUAL_ADDRESS *virtualAddress =
            NetExtensionGetFragmentVirtualAddress(
                &Context->TxVirtualAddressExtension, fragmentIndex);
        SIZE_T fragmentLength = fragment->ValidLength;

        if (payloadOffset >= fragmentLength) {
            payloadOffset -= fragmentLength;
        } else {
            SIZE_T copyLength = fragmentLength - payloadOffset;

            RtlCopyMemory(txBuffer + APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE +
                              payloadCopied,
                          (PUCHAR)virtualAddress->VirtualAddress +
                              fragment->Offset + payloadOffset,
                          copyLength);
            payloadCopied += (ULONG)copyLength;
            payloadOffset = 0;
        }
        fragmentIndex = NetRingIncrementIndex(FragmentRing, fragmentIndex);
    }

    if (payloadOffset != 0 ||
        payloadCopied !=
            (ULONG)(plan.ethernet_length -
                    APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE))
        return FALSE;

    if (plan.kind == APPLE_BCM_WIFI_TX_FRAME_NATIVE_WIFI) {
        Context->StartTelemetry.tx_native_frames_seen++;
        Context->StartTelemetry.tx_dot11_to_ethernet++;
        Context->StartTelemetry.tx_last_frame_control = plan.frame_control;
    } else {
        Context->StartTelemetry.tx_ethernet_passthrough++;
        if (plan.kind == APPLE_BCM_WIFI_TX_FRAME_INVALID_NATIVE_WIFI) {
            Context->StartTelemetry.tx_native_translate_failed++;
            Context->StartTelemetry.tx_last_frame_control = plan.frame_control;
        }
    }

    *PreparedLength = (ULONG)plan.ethernet_length;
    return TRUE;
}

/*
 * TX advance. Parse only the 802.11/SNAP prefix, then synthesize the Ethernet
 * header and copy the payload directly from NetAdapterCx fragments into the
 * current DART-mapped msgbuf slot. This matches brcmfmac's copy discipline as
 * closely as Windows permits: Linux DMA-maps the skb payload; our private DART
 * domain requires one payload copy, but no intermediate frame or memmove.
 *
 * When the TX flow ring is temporarily full, stop advancing BeginIndex/NextIndex
 * at the first unsubmitted packet instead of dropping it, and signal
 * TxBackpressured so TX_STATUS completions wake NetAdapterCx via
 * NetTxQueueNotifyMoreCompletedPacketsAvailable() once slots free up.
 */
VOID NTAPI
AppleBcmWifiEvtAdvanceTxQueue(NETPACKETQUEUE PacketQueue)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(PacketQueue)->DeviceContext;
    NET_RING_COLLECTION const *rings = NetTxQueueGetRingCollection(PacketQueue);
    NET_RING *packetRing = NetRingCollectionGetPacketRing(rings);
    NET_RING *fragmentRing = NetRingCollectionGetFragmentRing(rings);
    ULONG index;
    ULONG nextFragIndex = fragmentRing->BeginIndex;
    ULONG batchSubmitted = 0;
    BOOLEAN backpressured = FALSE;

    /* v61: proof the OS is polling this queue at all. */
    context->StartTelemetry.dp_tx_advance_calls++;

    if (InterlockedCompareExchange(&context->RuntimeRecoveryInProgress, 0, 0) !=
            0 ||
        !context->FirmwareReady || !AppleBcmWifiHwAccessBegin(context)) {
        for (index = packetRing->BeginIndex; index != packetRing->EndIndex;
             index = NetRingIncrementIndex(packetRing, index)) {
            NET_PACKET *packet = NetRingGetPacketAtIndex(packetRing, index);
            if (packet->Ignore == 0)
                InterlockedIncrement(&context->TxDropped);
        }
        InterlockedExchange(&context->TxBackpressured, 0);
        packetRing->BeginIndex = packetRing->EndIndex;
        packetRing->NextIndex = packetRing->EndIndex;
        fragmentRing->BeginIndex = fragmentRing->EndIndex;
        fragmentRing->NextIndex = fragmentRing->EndIndex;
        return;
    }

    for (index = packetRing->BeginIndex; index != packetRing->EndIndex;
         index = NetRingIncrementIndex(packetRing, index)) {
        NET_PACKET *packet = NetRingGetPacketAtIndex(packetRing, index);
        ULONG preparedLength;

        if (packet->Ignore != 0)
            continue;

        if (!AppleBcmWifiPrepareTxPacket(context, fragmentRing, packet,
                                         &preparedLength)) {
            InterlockedIncrement(&context->TxDropped);
        } else if (!AppleBcmWifiHwSubmitPreparedTransmitEx(context,
                                                           preparedLength,
                                                           FALSE)) {
            /* TX flow ring is temporarily full. Pause here without dropping
             * the packet; TX_STATUS completions will wake NetAdapterCx once
             * slots free up. */
            nextFragIndex = packet->FragmentIndex;
            InterlockedExchange(&context->TxBackpressured, 1);
            backpressured = TRUE;
            break;
        } else {
            InterlockedIncrement(&context->TxSubmitted);
            batchSubmitted++;
        }
    }

    if (batchSubmitted != 0) {
        AppleBcmWifiHwRingDoorbell(context);
        if (!context->PollStopping &&
            AppleBcmWifiCanFastPollAtDispatch(context) &&
            InterlockedExchange(&context->PollIdleStreak, 0) > 0) {
            AppleBcmWifiArmHighResPollTimer(context, -2500LL);
        }
    }

    AppleBcmWifiHwAccessEnd(context);

    if (backpressured) {
        packetRing->BeginIndex = index;
        packetRing->NextIndex = index;
        fragmentRing->BeginIndex = nextFragIndex;
        fragmentRing->NextIndex = nextFragIndex;
    } else {
        InterlockedExchange(&context->TxBackpressured, 0);
        packetRing->BeginIndex = packetRing->EndIndex;
        packetRing->NextIndex = packetRing->EndIndex;
        fragmentRing->BeginIndex = fragmentRing->EndIndex;
        fragmentRing->NextIndex = fragmentRing->EndIndex;
    }
}

/*
 * RX advance. Drains the staging FIFO into whatever OS-provided buffers the
 * ring is currently offering.
 *
 * The RX capabilities were declared system-managed
 * (NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED), so NetAdapterCx owns the
 * receive buffers and the driver copies into them -- which is exactly what is
 * needed anyway, since the device's own buffers live in the DART arena and
 * cannot be handed to the OS.
 */
VOID NTAPI
AppleBcmWifiEvtAdvanceRxQueue(NETPACKETQUEUE PacketQueue)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(PacketQueue)->DeviceContext;
    NET_RING_COLLECTION const *rings = NetRxQueueGetRingCollection(PacketQueue);
    NET_RING *packetRing = NetRingCollectionGetPacketRing(rings);
    NET_RING *fragmentRing = NetRingCollectionGetFragmentRing(rings);
    /*
     * 0.124.0.0 -- THE RX DATA PATH NEVER REACHED THE OS. This walked and
     * advanced NextIndex, which is WRONG: per net/ring.h, BeginIndex is "the
     * first element owned by the NetAdapter" and is what hands filled receive
     * buffers back to the OS; NextIndex is only an OPTIONAL private cursor the
     * framework never reads. Filling buffers and advancing NextIndex alone left
     * BeginIndex parked, so the framework saw every received frame as still
     * driver-owned and counted zero (Get-NetAdapterStatistics
     * ReceivedUnicastPackets stayed 0 even as dp_rx_delivered climbed). That is
     * why the WPA2 4-way handshake never ran: the AP's EAPOL M1 was copied into
     * an OS buffer but never RETURNED, so the supplicant never saw it and never
     * emitted M2. The TX advance already advances BeginIndex correctly (and the
     * WiFiCx/netvadapter sample drains RX via the BeginIndex iterator too); this
     * makes RX symmetric. NextIndex is left tracking the same cursor for the
     * backlog check but is no longer the mechanism that returns packets.
     */
    ULONG packetIndex = packetRing->BeginIndex;
    ULONG fragmentIndex = fragmentRing->BeginIndex;
    ULONG offered = 0;

    /* v61: proof the OS is servicing RX -- calls happen only when the
     * framework runs the queue, and BeginIndex != EndIndex only when it has
     * actually posted receive buffers. */
    context->StartTelemetry.dp_rx_advance_calls++;
    context->StartTelemetry.rx_evt_advance_calls++;
    context->StartTelemetry.rx_packet_begin_before = packetRing->BeginIndex;
    context->StartTelemetry.rx_packet_end_before = packetRing->EndIndex;
    context->StartTelemetry.rx_fragment_begin_before = fragmentRing->BeginIndex;
    context->StartTelemetry.rx_fragment_end_before = fragmentRing->EndIndex;

    {
        LONG tail = InterlockedCompareExchange(&context->RxStageTail, 0, 0);
        LONG head = InterlockedCompareExchange(&context->RxStageHead, 0, 0);

        KeMemoryBarrier();
        while (tail != head && packetIndex != packetRing->EndIndex &&
               fragmentIndex != fragmentRing->EndIndex) {
            NET_PACKET *packet;
            NET_FRAGMENT *fragment;
            NET_FRAGMENT_VIRTUAL_ADDRESS *virtualAddress;
            ULONG length = context->RxStage[tail].Length;

            fragment = NetRingGetFragmentAtIndex(fragmentRing, fragmentIndex);
            virtualAddress = NetExtensionGetFragmentVirtualAddress(
                &context->RxVirtualAddressExtension, fragmentIndex);
            if (virtualAddress == NULL || length > fragment->Capacity) {
                tail = (tail + 1) % APPLE_BCM_WIFI_RX_STAGE_DEPTH;
                InterlockedIncrement(&context->RxStageDropped);
                continue;
            }

            {
                ULONG nativeLength = 0;

                if (!AppleBcmWifiEthernetToNativeWifi(
                        context, context->RxStage[tail].Frame, length,
                        (PUCHAR)virtualAddress->VirtualAddress,
                        (ULONG)fragment->Capacity, &nativeLength)) {
                    tail = (tail + 1) % APPLE_BCM_WIFI_RX_STAGE_DEPTH;
                    InterlockedIncrement(&context->RxStageDropped);
                    context->StartTelemetry.rx_native_translate_failed++;
                    continue;
                }
                length = nativeLength;
                context->StartTelemetry.rx_ethernet_to_dot11++;
                context->StartTelemetry.rx_last_native_length = length;
                context->StartTelemetry.rx_last_frame_control = 0x0208u;
            }
            fragment->Offset = 0;
            fragment->ValidLength = length;
            fragment->Scratch = 1;

            packet = NetRingGetPacketAtIndex(packetRing, packetIndex);
            RtlZeroMemory(packet, sizeof(*packet));
            packet->FragmentIndex = fragmentIndex;
            packet->FragmentCount = 1;
            packet->Scratch = 1;
            packet->Layout.Layer2Type = NetPacketLayer2TypeIeee80211;
            packet->Layout.Layer2HeaderLength = 0;
            context->StartTelemetry.rx_last_layout_layer2_type =
                NetPacketLayer2TypeIeee80211;
            context->StartTelemetry.rx_last_layout_l2_length = 0;
            context->StartTelemetry.dp_rx_delivered++;
            context->StartTelemetry.rx_packets_offered++;
            offered++;

            tail = (tail + 1) % APPLE_BCM_WIFI_RX_STAGE_DEPTH;
            packetIndex = NetRingIncrementIndex(packetRing, packetIndex);
            fragmentIndex = NetRingIncrementIndex(fragmentRing, fragmentIndex);
        }
        KeMemoryBarrier();
        InterlockedExchange(&context->RxStageTail, tail);
    }

    /* Hand the filled receive buffers back to the OS by advancing BeginIndex
     * (see the header note above). Keep NextIndex in step so the notification
     * backlog check and any framework bookkeeping stay consistent. */
    /* NextIndex is the driver's private completed/post divider. Publish it
     * first, then return the completed descriptors through BeginIndex, which
     * is the index NetAdapterCx actually consumes (verified in Microsoft's
     * current NxRxXlat::EcIndicateNblsToNdis implementation). */
    packetRing->NextIndex = packetIndex;
    fragmentRing->NextIndex = fragmentIndex;
    KeMemoryBarrier();
    packetRing->BeginIndex = packetIndex;
    fragmentRing->BeginIndex = fragmentIndex;
    context->StartTelemetry.rx_packets_returned_to_os += offered;
    context->StartTelemetry.rx_packet_begin_after = packetRing->BeginIndex;
    context->StartTelemetry.rx_packet_end_after = packetRing->EndIndex;
    context->StartTelemetry.rx_fragment_begin_after = fragmentRing->BeginIndex;
    context->StartTelemetry.rx_fragment_end_after = fragmentRing->EndIndex;
}

/*
 * Cancellation must return everything the driver owns: drive Begin/Next to End
 * so the framework sees no driver-held packets. This MUST be split TX/RX exactly
 * like the advance callbacks above -- NetTxQueueGetRingCollection (table index
 * 66) and NetRxQueueGetRingCollection (index 61) are DISTINCT, type-checked
 * functions, and calling the TX accessor on the RX queue is a NetAdapterCx
 * contract violation that bugchecks 0x19E BUGCODE_NETADAPTER_DRIVER when the RX
 * queue is cancelled -- i.e. at datapath-stop / shutdown. A single shared cancel
 * callback (which called the TX accessor for both) was that bug; see the note at
 * the top of the datapath section for why one handle type cannot serve both.
 */
VOID NTAPI
AppleBcmWifiEvtCancelTxQueue(NETPACKETQUEUE PacketQueue)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context =
        AppleBcmWifiGetObjectContext(PacketQueue)->DeviceContext;
    NET_RING_COLLECTION const *rings = NetTxQueueGetRingCollection(PacketQueue);
    NET_RING *packetRing = NetRingCollectionGetPacketRing(rings);
    NET_RING *fragmentRing = NetRingCollectionGetFragmentRing(rings);

    InterlockedExchange(&context->TxBackpressured, 0);
    packetRing->BeginIndex = packetRing->EndIndex;
    packetRing->NextIndex = packetRing->EndIndex;
    fragmentRing->BeginIndex = fragmentRing->EndIndex;
    fragmentRing->NextIndex = fragmentRing->EndIndex;
}

VOID NTAPI
AppleBcmWifiEvtCancelRxQueue(NETPACKETQUEUE PacketQueue)
{
    NET_RING_COLLECTION const *rings = NetRxQueueGetRingCollection(PacketQueue);
    NET_RING *packetRing = NetRingCollectionGetPacketRing(rings);
    NET_RING *fragmentRing = NetRingCollectionGetFragmentRing(rings);

    packetRing->BeginIndex = packetRing->EndIndex;
    packetRing->NextIndex = packetRing->EndIndex;
    fragmentRing->BeginIndex = fragmentRing->EndIndex;
    fragmentRing->NextIndex = fragmentRing->EndIndex;
}
