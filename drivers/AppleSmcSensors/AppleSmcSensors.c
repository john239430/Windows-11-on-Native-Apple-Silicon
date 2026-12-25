/* SPDX-License-Identifier: MIT */
/*
 * AppleSmcSensors — Native Windows 11 Sensor Collection + ACPI Thermal/Lid
 * OpRegion driver for Apple Silicon SMC sensors (J813 / T8142 MacBook Air M5).
 *
 * Reads live SMC telemetry via AppleSmcGpio's GUID_DEVINTERFACE_APPLE_SMC
 * diagnostic interface and exposes it through three native Windows surfaces:
 *   1. VHF HID Sensor Collection V2 (USAGE_PAGE 0x20, USAGE 0x0001) bound by
 *      inbox SensorsHid.dll -> Device Manager -> Sensors + Windows Sensor API
 *      (8 live thermal sensors + 1 custom power/voltage/current telemetry sensor)
 *   2. ACPI OEM OperationRegion 0x80 (RegisterOpRegionHandler) backing native
 *      ACPI ThermalZones (TZ00..TZ07 -> WMI MSAcpi_ThermalZoneTemperature)
 *      and ACPI Lid Switch (LID0 / PNP0C0D -> Device Manager ACPI Lid)
 *   3. Read-only diagnostic IOCTL (GUID_DEVINTERFACE_APPLE_SMC_SENSORS)
 *
 * Pure integer IEEE-754 decoding: no floating-point instructions in kernel mode.
 */

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include <hidport.h>
#include <vhf.h>
#include <gpio.h>
#include <ntstrsafe.h>
#include <oprghdlr.h>
#include <acpiioct.h>

#include "../AppleSmc/AppleSmcIoctl.h"
#include "../AppleSmcGpio/AppleSmcGpioIoctl.h"
#include "AppleSmcSensorsIoctl.h"
#include "AppleSmcSensorsHid.h"

#define SMCS_POOL_TAG 'ScmS'

/* ACPI OEM OperationRegion space for SMC ThermalZones + Lid */
#define SMCS_ACPI_OPREGION_SPACE 0x80u

#define SMCS_LOG(_level, _fmt, ...) \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level), "AppleSmcSensors: " _fmt, __VA_ARGS__))

NTSYSAPI NTSTATUS NTAPI ZwWaitForSingleObject(
    HANDLE Handle,
    BOOLEAN Alertable,
    PLARGE_INTEGER Timeout
);

#define SMCS_MAX_FALLBACKS 8u

typedef struct _SMCS_KEY_SPEC {
    char        Key[4];
    const char *Fallbacks[SMCS_MAX_FALLBACKS];
    const char *Name;
    const char *FriendlyName;
    uint32_t    UnitKind; /* 0=temp(mC), 1=mW, 2=mV, 3=mA, 4=level */
} SMCS_KEY_SPEC;

static const SMCS_KEY_SPEC g_TempSpecs[APPLE_SMC_TEMP_SENSOR_COUNT] = {
    { {'T','V','D','0'}, { "Tf06", "Tf04", "Tp0b", "Tp01", NULL },                 "SoC Die",       "Apple Silicon SoC Die",     0 },
    { {'T','p','0','0'}, { "Tp0b", "Tp05", "Tp04", "Tf16", "Tf14", "Tp09", NULL }, "CPU P-Cluster", "Apple Silicon CPU P-Core",  0 },
    { {'T','g','0','4'}, { "Tf34", "Tf24", "Tf36", "Tg0U", "Tg0X", "Tg0f", NULL }, "GPU Die",       "Apple Silicon GPU",         0 },
    { {'T','s','0','P'}, { "Ts0S", "Ts1S", "Tf44", "TAOL", "Tf46", NULL },         "Chassis Skin",  "Apple Chassis Skin",        0 },
    { {'T','H','0','T'}, { "TH0x", "TH0a", "TH0b", NULL },                         "NVMe SSD",      "Apple NVMe SSD",            0 },
    { {'T','B','0','T'}, { "TB1T", "TB2T", NULL },                                 "Battery Pack",  "Apple Battery Temp",        0 },
    { {'T','W','0','P'}, { "TW0p", NULL },                                         "Wi-Fi/BT",      "Apple Wi-Fi/BT Temp",       0 },
    { {'T','C','H','P'}, { "TaLP", "TaRF", NULL },                                 "Charger IC",    "Apple Charger Temp",        0 },
};

static const SMCS_KEY_SPEC g_ElecSpecs[APPLE_SMC_ELEC_SENSOR_COUNT] = {
    { {'P','S','T','R'}, { NULL,   NULL, NULL, NULL }, "System Power",     "System Power (mW)",     1 },
    { {'P','D','T','R'}, { NULL,   NULL, NULL, NULL }, "AC Input Power",   "AC Input Power (mW)",   1 },
    { {'P','P','0','b'}, { "PMVR", "PCPC", NULL, NULL }, "CPU P-Core Power", "CPU / Rail Power (mW)", 1 },
    { {'P','P','1','b'}, { "PHPC", "PCPG", NULL, NULL }, "GPU Power",        "GPU / Aux Power (mW)",  1 },
    { {'V','D','0','R'}, { NULL,   NULL, NULL, NULL }, "AC Input Voltage", "AC Input Voltage (mV)", 2 },
    { {'S','B','A','V'}, { NULL,   NULL, NULL, NULL }, "Battery Voltage",  "Battery Voltage (mV)",  2 },
    { {'I','D','0','R'}, { NULL,   NULL, NULL, NULL }, "AC Input Current", "AC Input Current (mA)", 3 },
    { {'m','T','P','L'}, { NULL,   NULL, NULL, NULL }, "Thermal Pressure", "Thermal Pressure",      4 },
};

typedef struct _SMCS_SENSOR_POLICY {
    uint8_t  ReportingState;
    uint8_t  PowerState;
    uint32_t ReportIntervalMs;
    uint16_t ChangeSensitivityCenti;
} SMCS_SENSOR_POLICY;

typedef struct _SMCS_CONTEXT {
    WDFDEVICE    Device;
    WDFSPINLOCK  StateLock;

    /* SMC link handle (owned exclusively by poll thread) */
    HANDLE       SmcHandle;
    BOOLEAN      SmcOpen;

    /* Poll thread */
    KEVENT       StopEvent;
    HANDLE       PollThreadHandle;
    PETHREAD     PollThreadObj;

    /* VHF child */
    VHFHANDLE    Vhf;
    LONG         VhfCreateStarted;
    UCHAR        HidDescriptor[4096];
    USHORT       HidDescriptorLen;

    /* ACPI OpRegion registration */
    PVOID        OpRegionHandle;
    BOOLEAN      OpRegionRegistered;

    /* Per-sensor HID policy (indexed 0..8 for Report IDs 1..9) */
    SMCS_SENSOR_POLICY Policy[SMC_HID_REPORT_ID_MAX];

    /* Live sensor snapshot (guarded by StateLock, or atomic read for OpRegion) */
    APPLE_SMC_SENSORS_SNAPSHOT Snap;

    /* Resolved per-board SMC keys (defaulting to primary key until probed) */
    char         TempKeys[APPLE_SMC_TEMP_SENSOR_COUNT][4];
    BOOLEAN      TempKeyResolved[APPLE_SMC_TEMP_SENSOR_COUNT];
    char         ElecKeys[APPLE_SMC_ELEC_SENSOR_COUNT][4];
    BOOLEAN      ElecKeyResolved[APPLE_SMC_ELEC_SENSOR_COUNT];

    /* Atomic cache for fast lock-free OpRegion reads (tenths of Kelvin / flags) */
    volatile LONG AcpiTempTenthsK[APPLE_SMC_TEMP_SENSOR_COUNT];
    volatile LONG AcpiLidOpen;
    volatile LONG AcpiSystemPowerMw;
    volatile LONG AcpiThermalPressure;

    /* Pause 1 s SMC sensor polling while console display is off (Modern Standby DRIPS). */
    PVOID         DisplayStateHandle;
    KEVENT        DisplayWakeEvent;
    volatile LONG DisplayOff;
} SMCS_CONTEXT, *PSMCS_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SMCS_CONTEXT, SmcsGetContext)

/* ------------------------------------------------ IEEE-754 integer helper - */

/*
 * Convert little-endian IEEE-754 float32 bits into signed milli-units (*1000)
 * using strictly integer arithmetic. Returns FALSE for NaN/Inf/overflow.
 */
static BOOLEAN
SmcsFloatBitsToMilli(uint32_t Bits, int32_t *OutMilli)
{
    int32_t  sign = (Bits & 0x80000000u) ? -1 : 1;
    int32_t  exp  = (int32_t)((Bits >> 23) & 0xFFu);
    uint32_t frac = Bits & 0x7FFFFFu;
    uint64_t mant;
    int32_t  shift;
    uint64_t scaled;

    if (exp == 0xFF)
        return FALSE; /* NaN / Inf */
    if (exp == 0) {
        *OutMilli = 0;
        return TRUE;
    }

    mant  = (uint64_t)(frac | 0x800000u) * 1000ULL;
    shift = exp - 127 - 23;

    if (shift >= 20)
        return FALSE; /* > ~1e9 milli-units */

    if (shift >= 0) {
        scaled = mant << (uint32_t)shift;
    } else if (shift <= -60) {
        scaled = 0;
    } else {
        uint32_t rshift = (uint32_t)(-shift);
        /* Round to nearest */
        scaled = (mant + (1ULL << (rshift - 1u))) >> rshift;
    }

    if (scaled > 0x7FFFFFFFULL)
        return FALSE;

    *OutMilli = (sign < 0) ? -(int32_t)scaled : (int32_t)scaled;
    return TRUE;
}

static int16_t
SmcsClampTempCenti(int32_t MilliC)
{
    int32_t centi = (MilliC >= 0) ? ((MilliC + 5) / 10) : ((MilliC - 5) / 10);
    if (centi < -4000) centi = -4000;
    if (centi > 15000) centi = 15000;
    return (int16_t)centi;
}

static LONG
SmcsMilliCToTenthsKelvin(int32_t MilliC)
{
    /* 0 C = 273.15 K -> 2732 tenths of K */
    LONG tenthsC = (LONG)((MilliC >= 0) ? ((MilliC + 50) / 100) : ((MilliC - 50) / 100));
    LONG k = 2732 + tenthsC;
    if (k < 2332) k = 2332; /* -40 C floor */
    if (k > 3932) k = 3932; /* +120 C ceiling */
    return k;
}

/* ----------------------------------------------------- SMC link transport - */

static VOID
SmcsLinkClose(PSMCS_CONTEXT Ctx)
{
    if (Ctx->SmcHandle != NULL) {
        (VOID)ZwClose(Ctx->SmcHandle);
        Ctx->SmcHandle = NULL;
    }
    Ctx->SmcOpen = FALSE;
}

static NTSTATUS
SmcsLinkOpen(PSMCS_CONTEXT Ctx)
{
    PWSTR symList = NULL;
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;

    if (Ctx->SmcOpen)
        return STATUS_SUCCESS;

    status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_APPLE_SMC, NULL, 0, &symList);
    if (!NT_SUCCESS(status))
        return status;

    if (symList == NULL || symList[0] == UNICODE_NULL) {
        if (symList != NULL)
            ExFreePool(symList);
        return STATUS_DEVICE_DOES_NOT_EXIST;
    }

    RtlInitUnicodeString(&name, symList);
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    RtlZeroMemory(&iosb, sizeof(iosb));

    status = ZwCreateFile(&Ctx->SmcHandle,
                          FILE_READ_DATA | SYNCHRONIZE,
                          &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    ExFreePool(symList);
    if (!NT_SUCCESS(status)) {
        Ctx->SmcHandle = NULL;
        return status;
    }

    Ctx->SmcOpen = TRUE;
    SMCS_LOG(DPFLTR_INFO_LEVEL, "opened GUID_DEVINTERFACE_APPLE_SMC\n");
    return STATUS_SUCCESS;
}

static NTSTATUS
SmcsReadKey(PSMCS_CONTEXT Ctx, const char Key[4], UCHAR *OutBuf, UCHAR MaxLen, UCHAR *OutLen, uint32_t *OutSessionUp)
{
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;

    if (!Ctx->SmcOpen)
        return STATUS_DEVICE_NOT_READY;

    RtlZeroMemory(&in, sizeof(in));
    RtlZeroMemory(&out, sizeof(out));
    RtlZeroMemory(&iosb, sizeof(iosb));

    in.Version  = APPLE_SMCGPIO_DIAG_VERSION;
    in.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    in.Size     = MaxLen;
    RtlCopyMemory(in.Key, Key, 4);

    status = ZwDeviceIoControlFile(Ctx->SmcHandle, NULL, NULL, NULL, &iosb,
                                   IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION,
                                   &in, sizeof(in), &out, sizeof(out));
    if (status == STATUS_PENDING)
        status = STATUS_INVALID_DEVICE_STATE;
    if (!NT_SUCCESS(status))
        return status;

    if (OutSessionUp != NULL)
        *OutSessionUp = out.SessionUp;

    if (!out.SessionUp || out.Size == 0 || out.Size > MaxLen)
        return STATUS_DEVICE_DATA_ERROR;

    RtlCopyMemory(OutBuf, out.Data, out.Size);
    if (OutLen != NULL)
        *OutLen = (UCHAR)out.Size;
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- VHF HID callbacks -- */

static VOID
SmcsBuildTempFeature(PSMCS_CONTEXT Ctx, uint32_t Idx, SMC_HID_TEMP_FEATURE *Feat)
{
    const SMCS_KEY_SPEC *spec = &g_TempSpecs[Idx];
    const SMCS_SENSOR_POLICY *pol = &Ctx->Policy[Idx];
    char modelBuf[8];

    RtlZeroMemory(Feat, sizeof(*Feat));
    Feat->ReportId               = (uint8_t)(SMC_HID_TEMP_REPORT_ID_BASE + Idx);
    Feat->ConnectionType         = HID_SENSOR_CONN_INTEGRATED;
    Feat->ReportingState         = pol->ReportingState;
    Feat->PowerState             = pol->PowerState;
    Feat->SensorStatus           = Ctx->Snap.Temps[Idx].Valid ? HID_SENSOR_STATE_READY : HID_SENSOR_STATE_INIT;
    Feat->ReportIntervalMs       = pol->ReportIntervalMs;
    Feat->MinReportIntervalMs    = 250u;
    Feat->ChangeSensitivityCenti = pol->ChangeSensitivityCenti;
    Feat->MaximumCenti           = 15000;
    Feat->MinimumCenti           = -4000;

    modelBuf[0] = Ctx->Snap.Temps[Idx].Key[0];
    modelBuf[1] = Ctx->Snap.Temps[Idx].Key[1];
    modelBuf[2] = Ctx->Snap.Temps[Idx].Key[2];
    modelBuf[3] = Ctx->Snap.Temps[Idx].Key[3];
    modelBuf[4] = '\0';

    AppleSmcSensorsFillUtf16(Feat->FriendlyName, SMC_HID_STR_CHARS, spec->FriendlyName);
    AppleSmcSensorsFillUtf16(Feat->Manufacturer, SMC_HID_STR_CHARS, "Apple");
    AppleSmcSensorsFillUtf16(Feat->Model,        SMC_HID_STR_CHARS, modelBuf);
}

static VOID
SmcsBuildTempInput(PSMCS_CONTEXT Ctx, uint32_t Idx, uint8_t EventCode, SMC_HID_TEMP_INPUT *Inp)
{
    RtlZeroMemory(Inp, sizeof(*Inp));
    Inp->ReportId = (uint8_t)(SMC_HID_TEMP_REPORT_ID_BASE + Idx);
    if (Ctx->Snap.Temps[Idx].Valid) {
        Inp->SensorState      = HID_SENSOR_STATE_READY;
        Inp->SensorEvent      = EventCode;
        Inp->TemperatureCenti = SmcsClampTempCenti(Ctx->Snap.Temps[Idx].MilliCelsius);
    } else {
        Inp->SensorState      = HID_SENSOR_STATE_NO_DATA;
        Inp->SensorEvent      = EventCode;
        Inp->TemperatureCenti = 0;
    }
}

static VOID
SmcsBuildCustomFeature(PSMCS_CONTEXT Ctx, SMC_HID_CUSTOM_FEATURE *Feat)
{
    const SMCS_SENSOR_POLICY *pol = &Ctx->Policy[SMC_HID_CUSTOM_REPORT_ID - 1u];

    RtlZeroMemory(Feat, sizeof(*Feat));
    Feat->ReportId            = SMC_HID_CUSTOM_REPORT_ID;
    Feat->ConnectionType      = HID_SENSOR_CONN_INTEGRATED;
    Feat->ReportingState      = pol->ReportingState;
    Feat->PowerState          = pol->PowerState;
    Feat->SensorStatus        = Ctx->Snap.SmcSessionUp ? HID_SENSOR_STATE_READY : HID_SENSOR_STATE_INIT;
    Feat->ReportIntervalMs    = pol->ReportIntervalMs;
    Feat->MinReportIntervalMs = 250u;

    AppleSmcSensorsFillUtf16(Feat->FriendlyName, SMC_HID_STR_CHARS, "Apple Silicon Power/Elec");
    AppleSmcSensorsFillUtf16(Feat->Manufacturer, SMC_HID_STR_CHARS, "Apple");
    AppleSmcSensorsFillUtf16(Feat->Model,        SMC_HID_STR_CHARS, "SMC-TELEM");
}

static VOID
SmcsBuildCustomInput(PSMCS_CONTEXT Ctx, uint8_t EventCode, SMC_HID_CUSTOM_INPUT *Inp)
{
    uint32_t i;
    RtlZeroMemory(Inp, sizeof(*Inp));
    Inp->ReportId    = SMC_HID_CUSTOM_REPORT_ID;
    Inp->SensorState = Ctx->Snap.SmcSessionUp ? HID_SENSOR_STATE_READY : HID_SENSOR_STATE_NO_DATA;
    Inp->SensorEvent = EventCode;
    for (i = 0; i < APPLE_SMC_ELEC_SENSOR_COUNT; i++) {
        Inp->Values[i] = Ctx->Snap.Elecs[i].Valid ? Ctx->Snap.Elecs[i].MilliUnits : 0;
    }
}

static VOID
SmcsEvtVhfGetFeature(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
)
{
    PSMCS_CONTEXT ctx = (PSMCS_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    UCHAR rid;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket == NULL || HidTransferPacket->reportBuffer == NULL) {
        VhfAsyncOperationComplete(VhfOperationHandle, status);
        return;
    }

    rid = HidTransferPacket->reportId;
    WdfSpinLockAcquire(ctx->StateLock);
    ctx->Snap.FeatureGets++;

    if (rid >= SMC_HID_TEMP_REPORT_ID_BASE &&
        rid < (SMC_HID_TEMP_REPORT_ID_BASE + SMC_HID_TEMP_COUNT)) {
        SMC_HID_TEMP_FEATURE feat;
        if (HidTransferPacket->reportBufferLen >= sizeof(feat)) {
            SmcsBuildTempFeature(ctx, rid - SMC_HID_TEMP_REPORT_ID_BASE, &feat);
            RtlCopyMemory(HidTransferPacket->reportBuffer, &feat, sizeof(feat));
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
    } else if (rid == SMC_HID_CUSTOM_REPORT_ID) {
        SMC_HID_CUSTOM_FEATURE feat;
        if (HidTransferPacket->reportBufferLen >= sizeof(feat)) {
            SmcsBuildCustomFeature(ctx, &feat);
            RtlCopyMemory(HidTransferPacket->reportBuffer, &feat, sizeof(feat));
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
    }

    WdfSpinLockRelease(ctx->StateLock);
    VhfAsyncOperationComplete(VhfOperationHandle, status);
}

static VOID
SmcsEvtVhfSetFeature(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
)
{
    PSMCS_CONTEXT ctx = (PSMCS_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    UCHAR rid;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket == NULL || HidTransferPacket->reportBuffer == NULL ||
        HidTransferPacket->reportBufferLen < 1) {
        VhfAsyncOperationComplete(VhfOperationHandle, status);
        return;
    }

    rid = HidTransferPacket->reportId;
    if (rid == 0)
        rid = HidTransferPacket->reportBuffer[0];

    WdfSpinLockAcquire(ctx->StateLock);
    ctx->Snap.FeatureSets++;

    if (rid >= SMC_HID_TEMP_REPORT_ID_BASE &&
        rid < (SMC_HID_TEMP_REPORT_ID_BASE + SMC_HID_TEMP_COUNT)) {
        if (HidTransferPacket->reportBufferLen >= sizeof(SMC_HID_TEMP_FEATURE)) {
            const SMC_HID_TEMP_FEATURE *feat =
                (const SMC_HID_TEMP_FEATURE *)HidTransferPacket->reportBuffer;
            SMCS_SENSOR_POLICY *pol = &ctx->Policy[rid - SMC_HID_TEMP_REPORT_ID_BASE];
            if (feat->ReportingState >= 1 && feat->ReportingState <= 6)
                pol->ReportingState = feat->ReportingState;
            if (feat->PowerState >= 1 && feat->PowerState <= 6)
                pol->PowerState = feat->PowerState;
            pol->ReportIntervalMs       = (feat->ReportIntervalMs < 250u) ? 250u : feat->ReportIntervalMs;
            pol->ChangeSensitivityCenti = feat->ChangeSensitivityCenti;
            status = STATUS_SUCCESS;
        }
    } else if (rid == SMC_HID_CUSTOM_REPORT_ID) {
        if (HidTransferPacket->reportBufferLen >= sizeof(SMC_HID_CUSTOM_FEATURE)) {
            const SMC_HID_CUSTOM_FEATURE *feat =
                (const SMC_HID_CUSTOM_FEATURE *)HidTransferPacket->reportBuffer;
            SMCS_SENSOR_POLICY *pol = &ctx->Policy[SMC_HID_CUSTOM_REPORT_ID - 1u];
            if (feat->ReportingState >= 1 && feat->ReportingState <= 6)
                pol->ReportingState = feat->ReportingState;
            if (feat->PowerState >= 1 && feat->PowerState <= 6)
                pol->PowerState = feat->PowerState;
            pol->ReportIntervalMs = (feat->ReportIntervalMs < 250u) ? 250u : feat->ReportIntervalMs;
            status = STATUS_SUCCESS;
        }
    }

    WdfSpinLockRelease(ctx->StateLock);
    VhfAsyncOperationComplete(VhfOperationHandle, status);
}

static VOID
SmcsEvtVhfGetInputReport(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
)
{
    PSMCS_CONTEXT ctx = (PSMCS_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    UCHAR rid;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket == NULL || HidTransferPacket->reportBuffer == NULL) {
        VhfAsyncOperationComplete(VhfOperationHandle, status);
        return;
    }

    rid = HidTransferPacket->reportId;
    WdfSpinLockAcquire(ctx->StateLock);

    if (rid >= SMC_HID_TEMP_REPORT_ID_BASE &&
        rid < (SMC_HID_TEMP_REPORT_ID_BASE + SMC_HID_TEMP_COUNT)) {
        SMC_HID_TEMP_INPUT inp;
        if (HidTransferPacket->reportBufferLen >= sizeof(inp)) {
            SmcsBuildTempInput(ctx, rid - SMC_HID_TEMP_REPORT_ID_BASE, HID_SENSOR_EVENT_POLL_RESP, &inp);
            RtlCopyMemory(HidTransferPacket->reportBuffer, &inp, sizeof(inp));
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
    } else if (rid == SMC_HID_CUSTOM_REPORT_ID) {
        SMC_HID_CUSTOM_INPUT inp;
        if (HidTransferPacket->reportBufferLen >= sizeof(inp)) {
            SmcsBuildCustomInput(ctx, HID_SENSOR_EVENT_POLL_RESP, &inp);
            RtlCopyMemory(HidTransferPacket->reportBuffer, &inp, sizeof(inp));
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
    }

    WdfSpinLockRelease(ctx->StateLock);
    VhfAsyncOperationComplete(VhfOperationHandle, status);
}

static VOID
SmcsEvtVhfWriteReport(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
)
{
    UNREFERENCED_PARAMETER(VhfClientContext);
    UNREFERENCED_PARAMETER(VhfOperationContext);
    UNREFERENCED_PARAMETER(HidTransferPacket);
    VhfAsyncOperationComplete(VhfOperationHandle, STATUS_NOT_SUPPORTED);
}

static NTSTATUS
SmcsCreateVhf(PSMCS_CONTEXT Ctx)
{
    VHF_CONFIG cfg;
    size_t descLen;
    NTSTATUS status;

    if (InterlockedCompareExchange(&Ctx->VhfCreateStarted, 1, 0) != 0)
        return STATUS_SUCCESS;

    descLen = AppleSmcSensorsBuildHidDescriptor(Ctx->HidDescriptor, sizeof(Ctx->HidDescriptor));
    if (descLen == 0 || descLen > 0xFFFFu) {
        SMCS_LOG(DPFLTR_ERROR_LEVEL, "HID descriptor build failed (len=%Iu)\n", descLen);
        Ctx->Snap.LastVhfStatus = STATUS_BUFFER_OVERFLOW;
        return STATUS_BUFFER_OVERFLOW;
    }
    Ctx->HidDescriptorLen = (USHORT)descLen;

    VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(Ctx->Device),
                    Ctx->HidDescriptorLen, Ctx->HidDescriptor);
    cfg.VhfClientContext                = Ctx;
    cfg.VendorID                        = 0x05AC; /* Apple */
    cfg.ProductID                       = 0x8155; /* J813 SMC Sensors */
    cfg.VersionNumber                   = 0x0100;
    cfg.EvtVhfAsyncOperationGetFeature     = SmcsEvtVhfGetFeature;
    cfg.EvtVhfAsyncOperationSetFeature     = SmcsEvtVhfSetFeature;
    cfg.EvtVhfAsyncOperationGetInputReport = SmcsEvtVhfGetInputReport;
    cfg.EvtVhfAsyncOperationWriteReport    = SmcsEvtVhfWriteReport;

    status = VhfCreate(&cfg, &Ctx->Vhf);
    if (NT_SUCCESS(status))
        status = VhfStart(Ctx->Vhf);

    Ctx->Snap.LastVhfStatus = (int32_t)status;
    if (!NT_SUCCESS(status)) {
        if (Ctx->Vhf != NULL) {
            VhfDelete(Ctx->Vhf, TRUE);
            Ctx->Vhf = NULL;
        }
        SMCS_LOG(DPFLTR_ERROR_LEVEL, "VhfCreate/Start failed: %08lX\n", (ULONG)status);
        return status;
    }

    Ctx->Snap.VhfStarted = 1u;
    SMCS_LOG(DPFLTR_INFO_LEVEL, "VHF HID Sensor Collection V2 started (%u bytes)\n",
             (ULONG)Ctx->HidDescriptorLen);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------ ACPI OpRegion 0x80 ------ */

static NTSTATUS EXPORT
SmcsAcpiOpRegionHandler(
    ULONG AccessType,
    PVOID OperationRegionObject,
    ULONG Address,
    ULONG Size,
    PULONG Data,
    ULONG_PTR Context,
    PACPI_OP_REGION_CALLBACK CompletionHandler,
    PVOID CompletionContext
)
{
    PSMCS_CONTEXT ctx = (PSMCS_CONTEXT)Context;
    ULONG value = 0;

    UNREFERENCED_PARAMETER(OperationRegionObject);
    UNREFERENCED_PARAMETER(CompletionHandler);
    UNREFERENCED_PARAMETER(CompletionContext);

    if (ctx == NULL || Data == NULL)
        return STATUS_INVALID_PARAMETER;

    /* Record diagnostic telemetry: high byte = call count, then AccessType/Size/Address */
    {
        uint32_t prev = ctx->Snap.Reserved;
        uint32_t calls = ((prev >> 24) + 1u) & 0xFFu;
        ctx->Snap.Reserved = (calls << 24) | ((AccessType & 0xFFu) << 16) |
                             ((Size & 0xFFu) << 8) | (Address & 0xFFu);
    }

    /*
     * Windows ACPI.sys encodes direction in the upper 16 bits or low bit
     * depending on cooked/raw mode. Ignore writes (bit 16 == 1 or AccessType == 1).
     */
    if (AccessType == ACPI_OPREGION_WRITE || ((AccessType >> 16) & 1u) != 0u)
        return STATUS_SUCCESS;

    if (Address < (APPLE_SMC_TEMP_SENSOR_COUNT * 4u) && (Address & 3u) == 0) {
        ULONG idx = Address >> 2;
        value = (ULONG)InterlockedCompareExchange(&ctx->AcpiTempTenthsK[idx], 0, 0);
        if (value == 0)
            value = 3002u; /* safe 27.0 C default before first SMC poll */
    } else if (Address == 0x20u) {
        value = (ULONG)InterlockedCompareExchange(&ctx->AcpiLidOpen, 0, 0);
    } else if (Address == 0x24u) {
        value = (ULONG)InterlockedCompareExchange(&ctx->AcpiSystemPowerMw, 0, 0);
    } else if (Address == 0x28u) {
        value = (ULONG)InterlockedCompareExchange(&ctx->AcpiThermalPressure, 0, 0);
    } else {
        value = 0u;
    }

    if (Size == 1u) {
        *(PUCHAR)Data = (UCHAR)(value & 0xFFu);
    } else if (Size == 2u) {
        *(PUSHORT)Data = (USHORT)(value & 0xFFFFu);
    } else {
        *Data = value;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
SmcsEvalAcpiNtfy(PSMCS_CONTEXT Ctx)
{
    WDFIOTARGET target;
    ACPI_EVAL_INPUT_BUFFER in;
    WDF_MEMORY_DESCRIPTOR inDesc;

    if (!Ctx->OpRegionRegistered)
        return STATUS_SUCCESS;

    target = WdfDeviceGetIoTarget(Ctx->Device);
    if (target == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    RtlZeroMemory(&in, sizeof(in));
    in.Signature     = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    in.MethodName[0] = 'N';
    in.MethodName[1] = 'T';
    in.MethodName[2] = 'F';
    in.MethodName[3] = 'Y';

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &in, sizeof(in));
    return WdfIoTargetSendIoctlSynchronously(target, NULL, IOCTL_ACPI_EVAL_METHOD,
                                             &inDesc, NULL, NULL, NULL);
}

static NTSTATUS
SmcsEvalAcpiReg(PSMCS_CONTEXT Ctx, ULONG ConnectState)
{
    WDFIOTARGET target;
    UCHAR inBuf[sizeof(ACPI_EVAL_INPUT_BUFFER_COMPLEX) + sizeof(ACPI_METHOD_ARGUMENT) * 2u];
    PACPI_EVAL_INPUT_BUFFER_COMPLEX in;
    PACPI_METHOD_ARGUMENT arg;
    WDF_MEMORY_DESCRIPTOR inDesc;
    NTSTATUS status;

    target = WdfDeviceGetIoTarget(Ctx->Device);
    if (target == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    RtlZeroMemory(inBuf, sizeof(inBuf));
    in = (PACPI_EVAL_INPUT_BUFFER_COMPLEX)inBuf;
    in->Signature        = ACPI_EVAL_INPUT_BUFFER_COMPLEX_SIGNATURE;
    in->MethodName[0]    = '_';
    in->MethodName[1]    = 'R';
    in->MethodName[2]    = 'E';
    in->MethodName[3]    = 'G';
    in->ArgumentCount    = 2u;

    arg = in->Argument;
    ACPI_METHOD_SET_ARGUMENT_INTEGER(arg, SMCS_ACPI_OPREGION_SPACE);
    arg = ACPI_METHOD_NEXT_ARGUMENT(arg);
    ACPI_METHOD_SET_ARGUMENT_INTEGER(arg, ConnectState);
    arg = ACPI_METHOD_NEXT_ARGUMENT(arg);

    in->Size = (ULONG)((PUCHAR)arg - (PUCHAR)inBuf);

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, inBuf, in->Size);
    status = WdfIoTargetSendIoctlSynchronously(target, NULL, IOCTL_ACPI_EVAL_METHOD,
                                               &inDesc, NULL, NULL, NULL);
    return status;
}

static VOID
SmcsRegisterOpRegion(PSMCS_CONTEXT Ctx)
{
    PDEVICE_OBJECT pdo;
    WCHAR enumName[32];
    ULONG outLen = 0;
    NTSTATUS status;

    if (Ctx->OpRegionRegistered)
        return;

    pdo = WdfDeviceWdmGetPhysicalDevice(Ctx->Device);
    if (pdo == NULL)
        return;

    /*
     * CRITICAL: RegisterOpRegionHandler() in ACPI.sys directly dereferences
     * ACPI's own PDO extension. Only call it on genuine ACPI-enumerated PDOs,
     * never on ROOT\ software devnodes!
     */
    RtlZeroMemory(enumName, sizeof(enumName));
    status = IoGetDeviceProperty(pdo, DevicePropertyEnumeratorName,
                                 sizeof(enumName) - sizeof(WCHAR),
                                 enumName, &outLen);
    if (!NT_SUCCESS(status) || _wcsicmp(enumName, L"ACPI") != 0) {
        Ctx->Snap.LastOpRegionStatus = STATUS_NOT_SUPPORTED;
        SMCS_LOG(DPFLTR_INFO_LEVEL, "skipping ACPI OpRegion (enumerator=%ws)\n", enumName);
        return;
    }

    status = RegisterOpRegionHandler(pdo,
                                     ACPI_OPREGION_ACCESS_AS_COOKED,
                                     SMCS_ACPI_OPREGION_SPACE,
                                     SmcsAcpiOpRegionHandler,
                                     Ctx,
                                     0,
                                     &Ctx->OpRegionHandle);
    Ctx->Snap.LastOpRegionStatus = (int32_t)status;
    if (NT_SUCCESS(status)) {
        NTSTATUS regSt;
        Ctx->OpRegionRegistered      = TRUE;
        Ctx->Snap.OpRegionRegistered = 1u;
        regSt = SmcsEvalAcpiReg(Ctx, 1u);
        if (!NT_SUCCESS(regSt))
            Ctx->Snap.LastOpRegionStatus = (int32_t)regSt;
        SMCS_LOG(DPFLTR_INFO_LEVEL, "registered ACPI OpRegion space 0x%02X (_REG=%08lX)\n",
                 SMCS_ACPI_OPREGION_SPACE, (ULONG)regSt);
    } else {
        SMCS_LOG(DPFLTR_WARNING_LEVEL, "RegisterOpRegionHandler(0x%02X) failed (%08lX)\n",
                 SMCS_ACPI_OPREGION_SPACE, (ULONG)status);
    }
}

static VOID
SmcsDeregisterOpRegion(PSMCS_CONTEXT Ctx)
{
    if (Ctx->OpRegionRegistered && Ctx->OpRegionHandle != NULL) {
        PDEVICE_OBJECT pdo = WdfDeviceWdmGetPhysicalDevice(Ctx->Device);
        (VOID)SmcsEvalAcpiReg(Ctx, 0u);
        if (pdo != NULL) {
            (VOID)DeRegisterOpRegionHandler(pdo, Ctx->OpRegionHandle);
        }
        Ctx->OpRegionHandle          = NULL;
        Ctx->OpRegionRegistered      = FALSE;
        Ctx->Snap.OpRegionRegistered = 0u;
    }
}

/* ----------------------------------------------------- 1 Hz poll worker --- */

static VOID
SmcsPollOnce(PSMCS_CONTEXT Ctx)
{
    UCHAR raw[8];
    UCHAR len = 0;
    uint32_t sessionUp = 0;
    uint32_t i;
    NTSTATUS st;

    if (!Ctx->SmcOpen) {
        st = SmcsLinkOpen(Ctx);
        WdfSpinLockAcquire(Ctx->StateLock);
        Ctx->Snap.LastSmcStatus = (int32_t)st;
        Ctx->Snap.SmcLinkUp     = Ctx->SmcOpen ? 1u : 0u;
        WdfSpinLockRelease(Ctx->StateLock);
        if (!NT_SUCCESS(st))
            return;
    }

    /* Read all 8 temperature sensors (with per-board fallback key probing) */
    for (i = 0; i < APPLE_SMC_TEMP_SENSOR_COUNT; i++) {
        int32_t milliC = 0;
        BOOLEAN valid = FALSE;

        if (!Ctx->TempKeyResolved[i]) {
            uint32_t c;
            BOOLEAN haveAny = FALSE;
            char firstKey[4];
            int32_t firstMilli = 0;

            st = SmcsReadKey(Ctx, g_TempSpecs[i].Key, raw, 4, &len, &sessionUp);
            if (NT_SUCCESS(st) && len == 4) {
                uint32_t bits = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
                                ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
                if (SmcsFloatBitsToMilli(bits, &milliC)) {
                    haveAny = TRUE;
                    RtlCopyMemory(firstKey, g_TempSpecs[i].Key, 4);
                    firstMilli = milliC;
                    /* Require > 1.0 C so stub 0.00 C keys (e.g. Tg04 on T6031)
                     * fall through to the board's live sensor key (e.g. Tf34). */
                    if (milliC > 1000) {
                        RtlCopyMemory(Ctx->TempKeys[i], g_TempSpecs[i].Key, 4);
                        Ctx->TempKeyResolved[i] = TRUE;
                        valid = TRUE;
                    }
                }
            }
            if (!Ctx->TempKeyResolved[i]) {
                for (c = 0; c < SMCS_MAX_FALLBACKS && g_TempSpecs[i].Fallbacks[c] != NULL; c++) {
                    st = SmcsReadKey(Ctx, g_TempSpecs[i].Fallbacks[c], raw, 4, &len, &sessionUp);
                    if (NT_SUCCESS(st) && len == 4) {
                        uint32_t bits = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
                                        ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
                        if (SmcsFloatBitsToMilli(bits, &milliC)) {
                            if (!haveAny) {
                                haveAny = TRUE;
                                RtlCopyMemory(firstKey, g_TempSpecs[i].Fallbacks[c], 4);
                                firstMilli = milliC;
                            }
                            if (milliC > 1000) {
                                RtlCopyMemory(Ctx->TempKeys[i], g_TempSpecs[i].Fallbacks[c], 4);
                                Ctx->TempKeyResolved[i] = TRUE;
                                valid = TRUE;
                                break;
                            }
                        }
                    }
                }
            }
            if (!Ctx->TempKeyResolved[i] && haveAny) {
                RtlCopyMemory(Ctx->TempKeys[i], firstKey, 4);
                Ctx->TempKeyResolved[i] = TRUE;
                milliC = firstMilli;
                valid = TRUE;
            }
            if (!Ctx->TempKeyResolved[i])
                RtlCopyMemory(Ctx->TempKeys[i], g_TempSpecs[i].Key, 4);
        } else {
            st = SmcsReadKey(Ctx, Ctx->TempKeys[i], raw, 4, &len, &sessionUp);
            if (NT_SUCCESS(st) && len == 4) {
                uint32_t bits = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
                                ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
                valid = SmcsFloatBitsToMilli(bits, &milliC);
            }
        }

        WdfSpinLockAcquire(Ctx->StateLock);
        Ctx->Snap.SmcSessionUp  = sessionUp;
        Ctx->Snap.LastSmcStatus = (int32_t)st;
        if (Ctx->TempKeyResolved[i])
            RtlCopyMemory(Ctx->Snap.Temps[i].Key, Ctx->TempKeys[i], 4);
        if (valid) {
            Ctx->Snap.Temps[i].MilliCelsius = milliC;
            Ctx->Snap.Temps[i].Valid        = 1u;
            InterlockedExchange(&Ctx->AcpiTempTenthsK[i], SmcsMilliCToTenthsKelvin(milliC));
        }
        WdfSpinLockRelease(Ctx->StateLock);
    }

    /*
     * On SoCs without a dedicated composite SoC Die key (e.g. T8142/J815, where
     * TVD0/Tf06/Tf04/Tp01 are absent), synthesize SoC Die (slot 0) as the max of
     * CPU P-cluster, CPU E-cluster (Te04), and GPU Die, matching Linux macsmc_soc_die.
     */
    if (!Ctx->TempKeyResolved[0]) {
        int32_t maxDie = 0;
        BOOLEAN haveDie = FALSE;
        int32_t eMilli = 0;

        st = SmcsReadKey(Ctx, "Te04", raw, 4, &len, &sessionUp);
        if (NT_SUCCESS(st) && len == 4) {
            uint32_t bits = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
                            ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
            if (SmcsFloatBitsToMilli(bits, &eMilli) && eMilli > 1000) {
                maxDie = eMilli;
                haveDie = TRUE;
            }
        }

        WdfSpinLockAcquire(Ctx->StateLock);
        if (Ctx->Snap.Temps[1].Valid &&
            (!haveDie || Ctx->Snap.Temps[1].MilliCelsius > maxDie)) {
            maxDie = Ctx->Snap.Temps[1].MilliCelsius;
            haveDie = TRUE;
        }
        if (Ctx->Snap.Temps[2].Valid &&
            (!haveDie || Ctx->Snap.Temps[2].MilliCelsius > maxDie)) {
            maxDie = Ctx->Snap.Temps[2].MilliCelsius;
            haveDie = TRUE;
        }
        if (haveDie) {
            RtlCopyMemory(Ctx->Snap.Temps[0].Key, "MAX ", 4);
            Ctx->Snap.Temps[0].MilliCelsius = maxDie;
            Ctx->Snap.Temps[0].Valid        = 1u;
            InterlockedExchange(&Ctx->AcpiTempTenthsK[0], SmcsMilliCToTenthsKelvin(maxDie));
        } else {
            Ctx->Snap.Temps[0].Valid        = 0u;
        }
        WdfSpinLockRelease(Ctx->StateLock);
    }

    /* Read all 8 electrical/power/thermal-pressure sensors */
    for (i = 0; i < APPLE_SMC_ELEC_SENSOR_COUNT; i++) {
        int32_t milliVal = 0;
        BOOLEAN valid = FALSE;

        if (!Ctx->ElecKeyResolved[i]) {
            uint32_t c;
            st = SmcsReadKey(Ctx, g_ElecSpecs[i].Key, raw, 4, &len, &sessionUp);
            if (NT_SUCCESS(st) && len == 4) {
                RtlCopyMemory(Ctx->ElecKeys[i], g_ElecSpecs[i].Key, 4);
                Ctx->ElecKeyResolved[i] = TRUE;
            } else {
                for (c = 0; c < SMCS_MAX_FALLBACKS && g_ElecSpecs[i].Fallbacks[c] != NULL; c++) {
                    st = SmcsReadKey(Ctx, g_ElecSpecs[i].Fallbacks[c], raw, 4, &len, &sessionUp);
                    if (NT_SUCCESS(st) && len == 4) {
                        RtlCopyMemory(Ctx->ElecKeys[i], g_ElecSpecs[i].Fallbacks[c], 4);
                        Ctx->ElecKeyResolved[i] = TRUE;
                        break;
                    }
                }
            }
            if (!Ctx->ElecKeyResolved[i])
                RtlCopyMemory(Ctx->ElecKeys[i], g_ElecSpecs[i].Key, 4);
        } else {
            st = SmcsReadKey(Ctx, Ctx->ElecKeys[i], raw, 4, &len, &sessionUp);
        }
        if (NT_SUCCESS(st) && len == 4) {
            if (g_ElecSpecs[i].UnitKind == 4u) {
                /* mTPL: big-endian or little-endian si32 (small 0..3 integer) */
                uint32_t be = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) |
                              ((uint32_t)raw[2] << 8)  | (uint32_t)raw[3];
                uint32_t le = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
                              ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
                milliVal = (int32_t)((be <= 16u) ? be : le);
                valid = TRUE;
                InterlockedExchange(&Ctx->AcpiThermalPressure, (LONG)milliVal);
            } else {
                uint32_t bits = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
                                ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
                valid = SmcsFloatBitsToMilli(bits, &milliVal);
                if (valid && i == 0) {
                    InterlockedExchange(&Ctx->AcpiSystemPowerMw, (LONG)(milliVal < 0 ? 0 : milliVal));
                }
            }
        }

        WdfSpinLockAcquire(Ctx->StateLock);
        if (Ctx->ElecKeyResolved[i])
            RtlCopyMemory(Ctx->Snap.Elecs[i].Key, Ctx->ElecKeys[i], 4);
        if (valid) {
            Ctx->Snap.Elecs[i].MilliUnits = milliVal;
            Ctx->Snap.Elecs[i].Valid      = 1u;
            if (g_ElecSpecs[i].UnitKind == 4u)
                Ctx->Snap.ThermalPressure = (uint32_t)(milliVal < 0 ? 0 : milliVal);
        }
        WdfSpinLockRelease(Ctx->StateLock);
    }

    /* Read MSLD (lid switch: 0 = OPEN, != 0 = CLOSED, verified live on J813) */
    {
        static const char kMsld[4] = { 'M','S','L','D' };
        st = SmcsReadKey(Ctx, kMsld, raw, 1, &len, &sessionUp);
        if (NT_SUCCESS(st) && len >= 1) {
            uint32_t lidOpen = (raw[0] == 0u) ? 1u : 0u;
            InterlockedExchange(&Ctx->AcpiLidOpen, (LONG)lidOpen);
            WdfSpinLockAcquire(Ctx->StateLock);
            Ctx->Snap.LidOpen  = lidOpen;
            Ctx->Snap.LidValid = 1u;
            WdfSpinLockRelease(Ctx->StateLock);
        }
    }

    /* Read bHLD (power/Touch ID button: bit 0 = held) */
    {
        static const char kBhld[4] = { 'b','H','L','D' };
        st = SmcsReadKey(Ctx, kBhld, raw, 4, &len, &sessionUp);
        if (NT_SUCCESS(st) && len == 4) {
            uint32_t val = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
                           ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
            WdfSpinLockAcquire(Ctx->StateLock);
            Ctx->Snap.PowerButtonDown = (val & 1u) ? 1u : 0u;
            WdfSpinLockRelease(Ctx->StateLock);
        }
    }

    WdfSpinLockAcquire(Ctx->StateLock);
    Ctx->Snap.PollCount++;
    {
        uint32_t polls = Ctx->Snap.PollCount;
        BOOLEAN doNotify = (polls == 1u || (polls % 3u) == 0u);
        WdfSpinLockRelease(Ctx->StateLock);
        if (doNotify)
            (VOID)SmcsEvalAcpiNtfy(Ctx);
    }

    /* Push HID Input reports to Windows SensorsHid.dll for active sensors */
    if (Ctx->Vhf != NULL) {
        HID_XFER_PACKET pkt;

        for (i = 0; i < SMC_HID_TEMP_COUNT; i++) {
            SMC_HID_TEMP_INPUT inp;
            BOOLEAN shouldSend = FALSE;

            WdfSpinLockAcquire(Ctx->StateLock);
            if (Ctx->Snap.Temps[i].Valid &&
                Ctx->Policy[i].ReportingState != HID_SENSOR_REP_NO_EVENTS &&
                Ctx->Policy[i].PowerState == HID_SENSOR_PWR_D0_FULL) {
                SmcsBuildTempInput(Ctx, i, HID_SENSOR_EVENT_DATA_UPD, &inp);
                shouldSend = TRUE;
            }
            WdfSpinLockRelease(Ctx->StateLock);

            if (shouldSend) {
                RtlZeroMemory(&pkt, sizeof(pkt));
                pkt.reportId        = inp.ReportId;
                pkt.reportBuffer    = (PUCHAR)&inp;
                pkt.reportBufferLen = sizeof(inp);
                if (NT_SUCCESS(VhfReadReportSubmit(Ctx->Vhf, &pkt))) {
                    WdfSpinLockAcquire(Ctx->StateLock);
                    Ctx->Snap.InputSubmits++;
                    WdfSpinLockRelease(Ctx->StateLock);
                }
            }
        }

        {
            SMC_HID_CUSTOM_INPUT cinp;
            BOOLEAN shouldSend = FALSE;

            WdfSpinLockAcquire(Ctx->StateLock);
            if (Ctx->Snap.SmcSessionUp &&
                Ctx->Policy[SMC_HID_CUSTOM_REPORT_ID - 1u].ReportingState != HID_SENSOR_REP_NO_EVENTS &&
                Ctx->Policy[SMC_HID_CUSTOM_REPORT_ID - 1u].PowerState == HID_SENSOR_PWR_D0_FULL) {
                SmcsBuildCustomInput(Ctx, HID_SENSOR_EVENT_DATA_UPD, &cinp);
                shouldSend = TRUE;
            }
            WdfSpinLockRelease(Ctx->StateLock);

            if (shouldSend) {
                RtlZeroMemory(&pkt, sizeof(pkt));
                pkt.reportId        = cinp.ReportId;
                pkt.reportBuffer    = (PUCHAR)&cinp;
                pkt.reportBufferLen = sizeof(cinp);
                if (NT_SUCCESS(VhfReadReportSubmit(Ctx->Vhf, &pkt))) {
                    WdfSpinLockAcquire(Ctx->StateLock);
                    Ctx->Snap.InputSubmits++;
                    WdfSpinLockRelease(Ctx->StateLock);
                }
            }
        }
    }
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kSmcsGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0,
    { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 }
};

static NTSTATUS
SmcsDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PSMCS_CONTEXT ctx = (PSMCS_CONTEXT)Context;
    ULONG state;
    LONG off;
    LONG prev;

    if (ctx == NULL || SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kSmcsGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    state = *(const ULONG *)Value;
    off = (state == 0u) ? 1 : 0;
    prev = InterlockedExchange(&ctx->DisplayOff, off);
    if (off == 0 && prev != 0)
        KeSetEvent(&ctx->DisplayWakeEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static VOID
SmcsPollThreadProc(PVOID StartContext)
{
    PSMCS_CONTEXT ctx = (PSMCS_CONTEXT)StartContext;
    LARGE_INTEGER interval;
    PVOID waitObjs[2];

    interval.QuadPart = -10000000LL; /* 1000 ms relative */
    waitObjs[0] = &ctx->StopEvent;
    waitObjs[1] = &ctx->DisplayWakeEvent;

    for (;;) {
        if (InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) != 0) {
            NTSTATUS st = KeWaitForMultipleObjects(
                2u, waitObjs, WaitAny, Executive, KernelMode, FALSE, NULL, NULL);
            if (st == STATUS_WAIT_0)
                break;
            continue;
        }
        SmcsPollOnce(ctx);
        if (KeWaitForSingleObject(&ctx->StopEvent, Executive, KernelMode, FALSE, &interval) == STATUS_SUCCESS)
            break;
    }

    SmcsLinkClose(ctx);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS
SmcsStartPolling(PSMCS_CONTEXT Ctx)
{
    OBJECT_ATTRIBUTES oa;
    NTSTATUS status;

    if (Ctx->PollThreadObj != NULL)
        return STATUS_SUCCESS;

    KeClearEvent(&Ctx->StopEvent);
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);

    status = PsCreateSystemThread(&Ctx->PollThreadHandle, THREAD_ALL_ACCESS, &oa,
                                  NULL, NULL, SmcsPollThreadProc, Ctx);
    if (!NT_SUCCESS(status))
        return status;

    status = ObReferenceObjectByHandle(Ctx->PollThreadHandle, SYNCHRONIZE,
                                       *PsThreadType, KernelMode,
                                       (PVOID *)&Ctx->PollThreadObj, NULL);
    if (!NT_SUCCESS(status)) {
        KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        (VOID)ZwClose(Ctx->PollThreadHandle);
        Ctx->PollThreadHandle = NULL;
        return status;
    }
    return STATUS_SUCCESS;
}

static VOID
SmcsStopPolling(PSMCS_CONTEXT Ctx)
{
    if (Ctx->PollThreadObj != NULL) {
        KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(Ctx->PollThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Ctx->PollThreadObj);
        Ctx->PollThreadObj = NULL;
    }
    if (Ctx->PollThreadHandle != NULL) {
        (VOID)ZwClose(Ctx->PollThreadHandle);
        Ctx->PollThreadHandle = NULL;
    }
}

/* ------------------------------------------------- Diagnostic IOCTL ------- */

static VOID
SmcsEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
)
{
    PSMCS_CONTEXT ctx = SmcsGetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t info = 0;

    UNREFERENCED_PARAMETER(InputBufferLength);

    if (IoControlCode == IOCTL_APPLE_SMC_SENSORS_GET_SNAPSHOT) {
        PVOID outBuf = NULL;
        size_t outLen = 0;

        if (OutputBufferLength < sizeof(APPLE_SMC_SENSORS_SNAPSHOT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(APPLE_SMC_SENSORS_SNAPSHOT), &outBuf, &outLen);
            if (NT_SUCCESS(status)) {
                WdfSpinLockAcquire(ctx->StateLock);
                RtlCopyMemory(outBuf, &ctx->Snap, sizeof(APPLE_SMC_SENSORS_SNAPSHOT));
                WdfSpinLockRelease(ctx->StateLock);
                info = sizeof(APPLE_SMC_SENSORS_SNAPSHOT);
            }
        }
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

/* ------------------------------------------------- WDF PnP / Power -------- */

static NTSTATUS
SmcsEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PSMCS_CONTEXT ctx = SmcsGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    SmcsRegisterOpRegion(ctx);

    /* Do an initial poll before VHF starts so SensorsHid gets real values immediately */
    SmcsPollOnce(ctx);

    if (ctx->Vhf == NULL) {
        status = SmcsCreateVhf(ctx);
        if (!NT_SUCCESS(status)) {
            SMCS_LOG(DPFLTR_WARNING_LEVEL, "VHF failed (%08lX); continuing with OpRegion/IOCTL\n",
                     (ULONG)status);
        }
    }

    status = SmcsStartPolling(ctx);
    if (!NT_SUCCESS(status)) {
        SMCS_LOG(DPFLTR_ERROR_LEVEL, "poll thread failed (%08lX)\n", (ULONG)status);
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
SmcsEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PSMCS_CONTEXT ctx = SmcsGetContext(Device);
    UNREFERENCED_PARAMETER(TargetState);

    SmcsStopPolling(ctx);
    return STATUS_SUCCESS;
}

static VOID
SmcsEvtSelfManagedIoCleanup(WDFDEVICE Device)
{
    PSMCS_CONTEXT ctx = SmcsGetContext(Device);

    if (ctx->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(ctx->DisplayStateHandle);
        ctx->DisplayStateHandle = NULL;
    }
    SmcsStopPolling(ctx);
    SmcsDeregisterOpRegion(ctx);
    if (ctx->Vhf != NULL) {
        VhfDelete(ctx->Vhf, TRUE);
        ctx->Vhf = NULL;
    }
    SmcsLinkClose(ctx);
}

static NTSTATUS
SmcsEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG qcfg;
    WDFDEVICE device;
    PSMCS_CONTEXT ctx;
    NTSTATUS status;
    uint32_t i;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry                = SmcsEvtD0Entry;
    pnp.EvtDeviceD0Exit                 = SmcsEvtD0Exit;
    pnp.EvtDeviceSelfManagedIoCleanup   = SmcsEvtSelfManagedIoCleanup;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, SMCS_CONTEXT);
    attrs.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status))
        return status;

    ctx = SmcsGetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;
    KeInitializeEvent(&ctx->StopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&ctx->DisplayWakeEvent, SynchronizationEvent, FALSE);
    if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(device),
            &kSmcsGuidConsoleDisplayState,
            SmcsDisplayStateCallback,
            ctx,
            &ctx->DisplayStateHandle))) {
        ctx->DisplayStateHandle = NULL;
    }

    status = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &ctx->StateLock);
    if (!NT_SUCCESS(status))
        return status;

    /* Initialize snapshot metadata & safe defaults */
    ctx->Snap.Version   = APPLE_SMC_SENSORS_SNAPSHOT_VERSION;
    ctx->Snap.Size      = sizeof(APPLE_SMC_SENSORS_SNAPSHOT);
    ctx->Snap.TempCount = APPLE_SMC_TEMP_SENSOR_COUNT;
    ctx->Snap.ElecCount = APPLE_SMC_ELEC_SENSOR_COUNT;
    ctx->Snap.LidOpen   = 1u;
    ctx->AcpiLidOpen    = 1;

    for (i = 0; i < APPLE_SMC_TEMP_SENSOR_COUNT; i++) {
        RtlCopyMemory(ctx->Snap.Temps[i].Key, g_TempSpecs[i].Key, 4);
        RtlStringCchCopyA(ctx->Snap.Temps[i].Name, sizeof(ctx->Snap.Temps[i].Name), g_TempSpecs[i].Name);
        ctx->AcpiTempTenthsK[i] = 3002; /* 27.0 C */
    }
    for (i = 0; i < APPLE_SMC_ELEC_SENSOR_COUNT; i++) {
        RtlCopyMemory(ctx->Snap.Elecs[i].Key, g_ElecSpecs[i].Key, 4);
        RtlStringCchCopyA(ctx->Snap.Elecs[i].Name, sizeof(ctx->Snap.Elecs[i].Name), g_ElecSpecs[i].Name);
        ctx->Snap.Elecs[i].UnitKind = g_ElecSpecs[i].UnitKind;
    }
    for (i = 0; i < SMC_HID_REPORT_ID_MAX; i++) {
        ctx->Policy[i].ReportingState         = HID_SENSOR_REP_ALL_EVENTS;
        ctx->Policy[i].PowerState             = HID_SENSOR_PWR_D0_FULL;
        ctx->Policy[i].ReportIntervalMs       = 1000u;
        ctx->Policy[i].ChangeSensitivityCenti = 10u; /* 0.10 C */
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = SmcsEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_APPLE_SMC_SENSORS, NULL);
    if (!NT_SUCCESS(status)) {
        SMCS_LOG(DPFLTR_WARNING_LEVEL, "device interface failed (%08lX)\n", (ULONG)status);
    }

    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, SmcsEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
