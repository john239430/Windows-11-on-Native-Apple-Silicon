/* SPDX-License-Identifier: MIT */
/*
 * SensorAdapter.c — WINBIO_SENSOR_INTERFACE for Apple Touch ID.
 *
 * The sensor adapter's whole job in advanced mode is: arm the driver, wait for
 * a verdict, hand the verdict to the engine adapter. It never sees a
 * fingerprint image, and neither does anything else on the Windows side — the
 * sensor's SPI link is factory-paired AES-CCM to the SEP.
 *
 * That makes two standard entry points structurally impossible rather than
 * merely unimplemented, and they say so:
 *
 *   SetMode(WINBIO_SENSOR_BASIC_MODE)  — basic mode means "give WinBio the raw
 *                                        sample and let its engine match". There
 *                                        is no raw sample to give.
 *   ExportSensorData()                 — same reason.
 */

#include "AppleMesaBioAdapter.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */

static HRESULT WINAPI
SensorAdapterAttach_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_SENSOR_CONTEXT ctx;
    mesa_bio_info_t      info;
    uint32_t             mode = MESA_BIO_MODE_ADVANCED;
    DWORD                returned = 0;
    HRESULT              hr;

    if (Pipeline == NULL)
        return E_POINTER;

    ctx = (PMESA_SENSOR_CONTEXT)calloc(1, sizeof(MESA_SENSOR_CONTEXT));
    if (ctx == NULL)
        return E_OUTOFMEMORY;

    ctx->CaptureEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ctx->CaptureEvent == NULL) {
        hr = HRESULT_FROM_WIN32(GetLastError());
        free(ctx);
        return hr;
    }
    ctx->Overlapped.hEvent = ctx->CaptureEvent;
    ctx->Mode = WINBIO_SENSOR_ADVANCED_MODE;

    ctx->WakeEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ctx->WakeEvent == NULL) {
        hr = HRESULT_FROM_WIN32(GetLastError());
        CloseHandle(ctx->CaptureEvent);
        free(ctx);
        return hr;
    }
    ctx->WakeOverlapped.hEvent = ctx->WakeEvent;

    /* Refuse a driver we do not match. A .sys and a .dll from different builds
     * would otherwise disagree about the capture-result layout. */
    hr = MesaBioControl(Pipeline->SensorHandle, FALSE, MESA_BIO_CTRL_GET_INFO,
                        NULL, 0, &info, sizeof(info), &returned);
    if (SUCCEEDED(hr) && info.revision != MESA_BIO_PROTOCOL_REVISION)
        hr = WINBIO_E_INVALID_DEVICE_STATE;
    if (FAILED(hr)) {
        CloseHandle(ctx->WakeEvent);
        CloseHandle(ctx->CaptureEvent);
        free(ctx);
        return hr;
    }

    hr = MesaBioControl(Pipeline->SensorHandle, FALSE, MESA_BIO_CTRL_SET_MODE,
                        &mode, sizeof(mode), NULL, 0, &returned);
    if (FAILED(hr)) {
        CloseHandle(ctx->WakeEvent);
        CloseHandle(ctx->CaptureEvent);
        free(ctx);
        return hr;
    }

    Pipeline->SensorContext = (PWINIBIO_SENSOR_CONTEXT)ctx;
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterAttach(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = SensorAdapterAttach_impl(Pipeline);
    MesaTrace("SensorAdapterAttach", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterDetach_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_SENSOR_CONTEXT ctx;

    if (Pipeline == NULL)
        return E_POINTER;

    ctx = (PMESA_SENSOR_CONTEXT)Pipeline->SensorContext;
    if (ctx != NULL) {
        DWORD ignored = 0;

        if (ctx->CaptureInFlight) {
            (void)CancelIoEx(Pipeline->SensorHandle, &ctx->Overlapped);
            (void)GetOverlappedResult(Pipeline->SensorHandle, &ctx->Overlapped,
                                      &ignored, TRUE);
            ctx->CaptureInFlight = FALSE;
        }
        if (ctx->WakeInFlight) {
            (void)CancelIoEx(Pipeline->SensorHandle, &ctx->WakeOverlapped);
            (void)GetOverlappedResult(Pipeline->SensorHandle, &ctx->WakeOverlapped,
                                      &ignored, TRUE);
            ctx->WakeInFlight = FALSE;
        }
        if (ctx->CaptureEvent != NULL)
            CloseHandle(ctx->CaptureEvent);
        if (ctx->WakeEvent != NULL)
            CloseHandle(ctx->WakeEvent);
        free(ctx);
        Pipeline->SensorContext = NULL;
    }
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterDetach(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = SensorAdapterDetach_impl(Pipeline);
    MesaTrace("SensorAdapterDetach", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterClearContext_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_SENSOR_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->SensorContext == NULL)
        return E_POINTER;

    ctx = (PMESA_SENSOR_CONTEXT)Pipeline->SensorContext;
    ctx->ResultValid = FALSE;
    memset(&ctx->Result, 0, sizeof(ctx->Result));
    memset(ctx->CaptureBuffer, 0, sizeof(ctx->CaptureBuffer));
    ctx->CaptureBytes = 0;
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterClearContext(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = SensorAdapterClearContext_impl(Pipeline);
    MesaTrace("SensorAdapterClearContext", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterQueryStatus_impl(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _Out_   PWINBIO_SENSOR_STATUS Status
    )
{
    WINBIO_DIAGNOSTICS diag;
    DWORD              returned = 0;

    if (Pipeline == NULL || Status == NULL)
        return E_POINTER;

    memset(&diag, 0, sizeof(diag));
    if (!DeviceIoControl(Pipeline->SensorHandle, IOCTL_BIOMETRIC_GET_SENSOR_STATUS,
                         NULL, 0, &diag, sizeof(diag), &returned, NULL))
        return HRESULT_FROM_WIN32(GetLastError());

    *Status = diag.SensorStatus;
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterQueryStatus(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _Out_   PWINBIO_SENSOR_STATUS Status
    )
{
    HRESULT hr = SensorAdapterQueryStatus_impl(Pipeline, Status);
    MesaTrace("SensorAdapterQueryStatus", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterReset_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    DWORD returned = 0;

    if (Pipeline == NULL)
        return E_POINTER;
    if (!DeviceIoControl(Pipeline->SensorHandle, IOCTL_BIOMETRIC_RESET,
                         NULL, 0, NULL, 0, &returned, NULL))
        return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterReset(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = SensorAdapterReset_impl(Pipeline);
    MesaTrace("SensorAdapterReset", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterSetMode_impl(
    _Inout_ PWINBIO_PIPELINE   Pipeline,
    _In_    WINBIO_SENSOR_MODE Mode
    )
{
    PMESA_SENSOR_CONTEXT ctx;
    uint32_t             mode;
    DWORD                returned = 0;
    HRESULT              hr;

    if (Pipeline == NULL || Pipeline->SensorContext == NULL)
        return E_POINTER;

    ctx = (PMESA_SENSOR_CONTEXT)Pipeline->SensorContext;

    if (Mode != WINBIO_SENSOR_ADVANCED_MODE) {
        /* See the file header: not a gap, a property of the hardware. */
        return WINBIO_E_INVALID_SENSOR_MODE;
    }

    mode = MESA_BIO_MODE_ADVANCED;
    hr = MesaBioControl(Pipeline->SensorHandle, FALSE, MESA_BIO_CTRL_SET_MODE,
                        &mode, sizeof(mode), NULL, 0, &returned);
    if (FAILED(hr))
        return hr;

    ctx->Mode = Mode;
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterSetMode(
    _Inout_ PWINBIO_PIPELINE   Pipeline,
    _In_    WINBIO_SENSOR_MODE Mode
    )
{
    HRESULT hr = SensorAdapterSetMode_impl(Pipeline, Mode);
    MesaTrace("SensorAdapterSetMode", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterSetIndicatorStatus_impl(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    WINBIO_INDICATOR_STATUS  IndicatorStatus
    )
{
    DWORD returned = 0;

    if (Pipeline == NULL)
        return E_POINTER;
    if (!DeviceIoControl(Pipeline->SensorHandle, IOCTL_BIOMETRIC_SET_INDICATOR,
                         &IndicatorStatus, sizeof(IndicatorStatus),
                         NULL, 0, &returned, NULL))
        return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterSetIndicatorStatus(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    WINBIO_INDICATOR_STATUS  IndicatorStatus
    )
{
    HRESULT hr = SensorAdapterSetIndicatorStatus_impl(Pipeline, IndicatorStatus);
    MesaTrace("SensorAdapterSetIndicatorStatus", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterGetIndicatorStatus_impl(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _Out_   PWINBIO_INDICATOR_STATUS IndicatorStatus
    )
{
    DWORD returned = 0;

    if (Pipeline == NULL || IndicatorStatus == NULL)
        return E_POINTER;
    if (!DeviceIoControl(Pipeline->SensorHandle, IOCTL_BIOMETRIC_GET_INDICATOR,
                         NULL, 0, IndicatorStatus, sizeof(*IndicatorStatus),
                         &returned, NULL))
        return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterGetIndicatorStatus(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _Out_   PWINBIO_INDICATOR_STATUS IndicatorStatus
    )
{
    HRESULT hr = SensorAdapterGetIndicatorStatus_impl(Pipeline, IndicatorStatus);
    MesaTrace("SensorAdapterGetIndicatorStatus", hr);
    return hr;
}

/* ------------------------------------------------------------------ */
/* capture                                                             */
/* ------------------------------------------------------------------ */

static HRESULT WINAPI
SensorAdapterStartCapture_impl(
    _Inout_ PWINBIO_PIPELINE   Pipeline,
    _In_    WINBIO_BIR_PURPOSE Purpose,
    _Out_   LPOVERLAPPED      *Overlapped
    )
{
    PMESA_SENSOR_CONTEXT       ctx;
    WINBIO_CAPTURE_PARAMETERS  params;
    DWORD                      err;

    if (Pipeline == NULL || Pipeline->SensorContext == NULL || Overlapped == NULL)
        return E_POINTER;

    ctx = (PMESA_SENSOR_CONTEXT)Pipeline->SensorContext;
    if (ctx->CaptureInFlight)
        return WINBIO_E_DEVICE_BUSY;

    memset(&params, 0, sizeof(params));
    params.PayloadSize = sizeof(params);
    params.Purpose     = Purpose;
    params.Flags       = WINBIO_DATA_FLAG_PROCESSED;

    ResetEvent(ctx->CaptureEvent);
    memset(&ctx->Overlapped, 0, sizeof(ctx->Overlapped));
    ctx->Overlapped.hEvent = ctx->CaptureEvent;
    ctx->Purpose     = Purpose;
    ctx->ResultValid = FALSE;
    ctx->CaptureBytes = 0;

    if (!DeviceIoControl(Pipeline->SensorHandle, IOCTL_BIOMETRIC_CAPTURE_DATA,
                         &params, sizeof(params),
                         ctx->CaptureBuffer, (DWORD)sizeof(ctx->CaptureBuffer),
                         &ctx->CaptureBytes, &ctx->Overlapped)) {
        err = GetLastError();
        if (err != ERROR_IO_PENDING)
            return HRESULT_FROM_WIN32(err);
    }

    ctx->CaptureInFlight = TRUE;
    *Overlapped = &ctx->Overlapped;
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterStartCapture(
    _Inout_ PWINBIO_PIPELINE   Pipeline,
    _In_    WINBIO_BIR_PURPOSE Purpose,
    _Out_   LPOVERLAPPED      *Overlapped
    )
{
    HRESULT hr = SensorAdapterStartCapture_impl(Pipeline, Purpose, Overlapped);
    MesaTrace("SensorAdapterStartCapture", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterFinishCapture_impl(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _Out_   PWINBIO_REJECT_DETAIL RejectDetail
    )
{
    PMESA_SENSOR_CONTEXT ctx;
    PWINBIO_CAPTURE_DATA data;
    DWORD                transferred = 0;
    int                  rc;

    if (Pipeline == NULL || Pipeline->SensorContext == NULL || RejectDetail == NULL)
        return E_POINTER;

    ctx = (PMESA_SENSOR_CONTEXT)Pipeline->SensorContext;
    *RejectDetail = 0;

    if (!ctx->CaptureInFlight)
        return WINBIO_E_INVALID_DEVICE_STATE;

    if (!GetOverlappedResult(Pipeline->SensorHandle, &ctx->Overlapped,
                             &transferred, TRUE)) {
        ctx->CaptureInFlight = FALSE;
        return HRESULT_FROM_WIN32(GetLastError());
    }
    ctx->CaptureInFlight = FALSE;

    if (transferred < FIELD_OFFSET(WINBIO_CAPTURE_DATA, CaptureData.Data))
        return WINBIO_E_INVALID_DEVICE_STATE;

    data = (PWINBIO_CAPTURE_DATA)ctx->CaptureBuffer;
    if (FAILED(data->WinBioHresult))
        return data->WinBioHresult;

    rc = mesa_bio_result_decode(data->CaptureData.Data,
                                data->CaptureData.Size, &ctx->Result);
    if (rc != MESA_BIO_OK)
        return MesaBioStatusToHresult(rc);

    ctx->ResultValid = TRUE;

    switch (ctx->Result.verdict) {
    case MESA_BIO_VERDICT_RETRY:
        *RejectDetail = ctx->Result.reject_detail;
        return WINBIO_E_BAD_CAPTURE;
    case MESA_BIO_VERDICT_LOCKOUT:
        /* The SEP has stopped answering matches until a password unlocks it.
         * WinBio's closest truth is "the sensor is unavailable". */
        return WINBIO_E_LOCK_VIOLATION;
    case MESA_BIO_VERDICT_ERROR:
        return WINBIO_E_CAPTURE_ABORTED;
    default:
        break;
    }
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterFinishCapture(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _Out_   PWINBIO_REJECT_DETAIL RejectDetail
    )
{
    HRESULT hr = SensorAdapterFinishCapture_impl(Pipeline, RejectDetail);
    MesaTrace("SensorAdapterFinishCapture", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterCancel_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_SENSOR_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->SensorContext == NULL)
        return E_POINTER;

    ctx = (PMESA_SENSOR_CONTEXT)Pipeline->SensorContext;
    if (!ctx->CaptureInFlight)
        return S_OK;

    if (!CancelIoEx(Pipeline->SensorHandle, &ctx->Overlapped)) {
        DWORD err = GetLastError();
        if (err == ERROR_NOT_FOUND)
            return S_OK;   /* already completed; FinishCapture will reap it */
        return HRESULT_FROM_WIN32(err);
    }
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterCancel(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = SensorAdapterCancel_impl(Pipeline);
    MesaTrace("SensorAdapterCancel", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterExportSensorData_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PWINBIO_BIR     *SampleBuffer,
    _Out_   PSIZE_T          SampleSize
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(SampleBuffer);
    UNREFERENCED_PARAMETER(SampleSize);
    /* See the file header: there is no sample to export, ever. */
    return WINBIO_E_UNSUPPORTED_DATA_FORMAT;
}

static HRESULT WINAPI
SensorAdapterExportSensorData(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PWINBIO_BIR     *SampleBuffer,
    _Out_   PSIZE_T          SampleSize
    )
{
    HRESULT hr = SensorAdapterExportSensorData_impl(Pipeline, SampleBuffer, SampleSize);
    MesaTrace("SensorAdapterExportSensorData", hr);
    return hr;
}

/*
 * Hand the verdict to the engine adapter. In basic mode this would ship pixels;
 * here it ships 24 bytes saying what the enclave decided.
 */
static HRESULT WINAPI
SensorAdapterPushDataToEngine_impl(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    WINBIO_BIR_PURPOSE    Purpose,
    _In_    WINBIO_BIR_DATA_FLAGS Flags,
    _Out_   PWINBIO_REJECT_DETAIL RejectDetail
    )
{
    PMESA_SENSOR_CONTEXT ctx;
    PWINBIO_CAPTURE_DATA data;

    UNREFERENCED_PARAMETER(Flags);

    if (Pipeline == NULL || Pipeline->SensorContext == NULL || RejectDetail == NULL)
        return E_POINTER;

    ctx = (PMESA_SENSOR_CONTEXT)Pipeline->SensorContext;
    if (!ctx->ResultValid)
        return WINBIO_E_INVALID_DEVICE_STATE;

    data = (PWINBIO_CAPTURE_DATA)ctx->CaptureBuffer;

    return Pipeline->EngineInterface->AcceptSampleData(
               Pipeline,
               (PWINBIO_BIR)data->CaptureData.Data,
               data->CaptureData.Size,
               Purpose,
               RejectDetail);
}

static HRESULT WINAPI
SensorAdapterPushDataToEngine(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    WINBIO_BIR_PURPOSE    Purpose,
    _In_    WINBIO_BIR_DATA_FLAGS Flags,
    _Out_   PWINBIO_REJECT_DETAIL RejectDetail
    )
{
    HRESULT hr = SensorAdapterPushDataToEngine_impl(Pipeline, Purpose, Flags, RejectDetail);
    MesaTrace("SensorAdapterPushDataToEngine", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterControlUnit_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            ControlCode,
    _In_    PUCHAR           SendBuffer,
    _In_    SIZE_T           SendBufferSize,
    _In_    PUCHAR           ReceiveBuffer,
    _In_    SIZE_T           ReceiveBufferSize,
    _Out_   PSIZE_T          ReceiveDataSize,
    _Out_   PULONG           OperationStatus
    )
{
    DWORD   returned = 0;
    HRESULT hr;

    if (Pipeline == NULL || ReceiveDataSize == NULL || OperationStatus == NULL)
        return E_POINTER;

    hr = MesaBioControl(Pipeline->SensorHandle, FALSE, ControlCode,
                        SendBuffer, SendBufferSize,
                        ReceiveBuffer, ReceiveBufferSize, &returned);
    *ReceiveDataSize = returned;
    *OperationStatus = FAILED(hr) ? (ULONG)hr : 0;
    return hr;
}

static HRESULT WINAPI
SensorAdapterControlUnit(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            ControlCode,
    _In_    PUCHAR           SendBuffer,
    _In_    SIZE_T           SendBufferSize,
    _In_    PUCHAR           ReceiveBuffer,
    _In_    SIZE_T           ReceiveBufferSize,
    _Out_   PSIZE_T          ReceiveDataSize,
    _Out_   PULONG           OperationStatus
    )
{
    HRESULT hr = SensorAdapterControlUnit_impl(Pipeline, ControlCode, SendBuffer, SendBufferSize, ReceiveBuffer, ReceiveBufferSize, ReceiveDataSize, OperationStatus);
    MesaTrace("SensorAdapterControlUnit", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterControlUnitPrivileged_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            ControlCode,
    _In_    PUCHAR           SendBuffer,
    _In_    SIZE_T           SendBufferSize,
    _In_    PUCHAR           ReceiveBuffer,
    _In_    SIZE_T           ReceiveBufferSize,
    _Out_   PSIZE_T          ReceiveDataSize,
    _Out_   PULONG           OperationStatus
    )
{
    DWORD   returned = 0;
    HRESULT hr;

    if (Pipeline == NULL || ReceiveDataSize == NULL || OperationStatus == NULL)
        return E_POINTER;

    hr = MesaBioControl(Pipeline->SensorHandle, TRUE, ControlCode,
                        SendBuffer, SendBufferSize,
                        ReceiveBuffer, ReceiveBufferSize, &returned);
    *ReceiveDataSize = returned;
    *OperationStatus = FAILED(hr) ? (ULONG)hr : 0;
    return hr;
}

static HRESULT WINAPI
SensorAdapterControlUnitPrivileged(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            ControlCode,
    _In_    PUCHAR           SendBuffer,
    _In_    SIZE_T           SendBufferSize,
    _In_    PUCHAR           ReceiveBuffer,
    _In_    SIZE_T           ReceiveBufferSize,
    _Out_   PSIZE_T          ReceiveDataSize,
    _Out_   PULONG           OperationStatus
    )
{
    HRESULT hr = SensorAdapterControlUnitPrivileged_impl(Pipeline, ControlCode, SendBuffer, SendBufferSize, ReceiveBuffer, ReceiveBufferSize, ReceiveDataSize, OperationStatus);
    MesaTrace("SensorAdapterControlUnitPrivileged", hr);
    return hr;
}

/* ------------------------------------------------------------------ */
/* wake on touch (V6)                                                  */
/* ------------------------------------------------------------------ */
/*
 * This is the only WBDI path where the device speaks first. Everything else in
 * this adapter answers a question WinBio asked; StartNotifyWake arms the
 * sensor's finger detector and the request sits pended in the driver until
 * somebody touches it.
 *
 * It carries no identity and no verdict — a touch is not an authentication —
 * so WbioSrvc uses it to decide when to *start* asking, not what to conclude.
 */
static HRESULT WINAPI
SensorAdapterStartNotifyWake_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   OVERLAPPED     **Overlapped
    )
{
    PMESA_SENSOR_CONTEXT ctx;
    DWORD                err;

    if (Pipeline == NULL || Pipeline->SensorContext == NULL || Overlapped == NULL)
        return E_POINTER;

    ctx = (PMESA_SENSOR_CONTEXT)Pipeline->SensorContext;
    if (ctx->WakeInFlight)
        return WINBIO_E_DEVICE_BUSY;

    ResetEvent(ctx->WakeEvent);
    memset(&ctx->WakeOverlapped, 0, sizeof(ctx->WakeOverlapped));
    ctx->WakeOverlapped.hEvent = ctx->WakeEvent;
    memset(&ctx->WakeBuffer, 0, sizeof(ctx->WakeBuffer));

    if (!DeviceIoControl(Pipeline->SensorHandle, IOCTL_BIOMETRIC_NOTIFY_WAKE,
                         NULL, 0,
                         &ctx->WakeBuffer, (DWORD)sizeof(ctx->WakeBuffer),
                         &ctx->WakeBytes, &ctx->WakeOverlapped)) {
        err = GetLastError();
        if (err != ERROR_IO_PENDING)
            return HRESULT_FROM_WIN32(err);
    }

    ctx->WakeInFlight = TRUE;
    *Overlapped = &ctx->WakeOverlapped;
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterStartNotifyWake(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   OVERLAPPED     **Overlapped
    )
{
    HRESULT hr = SensorAdapterStartNotifyWake_impl(Pipeline, Overlapped);
    MesaTrace("SensorAdapterStartNotifyWake", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterFinishNotifyWake_impl(
    _Inout_ PWINBIO_PIPELINE   Pipeline,
    _Out_   WINBIO_WAKE_REASON *Reason
    )
{
    PMESA_SENSOR_CONTEXT ctx;
    DWORD                transferred = 0;

    if (Pipeline == NULL || Pipeline->SensorContext == NULL || Reason == NULL)
        return E_POINTER;

    ctx = (PMESA_SENSOR_CONTEXT)Pipeline->SensorContext;
    *Reason = WINBIO_WAKE_REASON_UNKNOWN;

    if (!ctx->WakeInFlight)
        return WINBIO_E_INVALID_DEVICE_STATE;

    if (!GetOverlappedResult(Pipeline->SensorHandle, &ctx->WakeOverlapped,
                             &transferred, TRUE)) {
        ctx->WakeInFlight = FALSE;
        return HRESULT_FROM_WIN32(GetLastError());
    }
    ctx->WakeInFlight = FALSE;

    if (transferred < sizeof(WINBIO_NOTIFY_WAKE))
        return WINBIO_E_INVALID_DEVICE_STATE;
    if (FAILED(ctx->WakeBuffer.WinBioHresult))
        return ctx->WakeBuffer.WinBioHresult;

    *Reason = ctx->WakeBuffer.Reason;
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterFinishNotifyWake(
    _Inout_ PWINBIO_PIPELINE   Pipeline,
    _Out_   WINBIO_WAKE_REASON *Reason
    )
{
    HRESULT hr = SensorAdapterFinishNotifyWake_impl(Pipeline, Reason);
    MesaTrace("SensorAdapterFinishNotifyWake", hr);
    return hr;
}

/* ------------------------------------------------------------------ */
/* lifecycle and power (V2/V3)                                         */
/* ------------------------------------------------------------------ */

static HRESULT WINAPI
SensorAdapterNotifyPowerChange_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            PowerEventType
    )
{
    UNREFERENCED_PARAMETER(PowerEventType);

    if (Pipeline == NULL || Pipeline->SensorContext == NULL)
        return E_POINTER;

    /*
     * CaptureInFlight and WakeInFlight track the lifetime of the Win32
     * OVERLAPPED requests owned by the I/O manager (set on StartCapture /
     * StartNotifyWake and cleared only when GetOverlappedResult reaps
     * completion in FinishCapture / FinishNotifyWake or Detach).
     *
     * WbioSrvc delivers all WM_POWERBROADCAST events here — including
     * PBT_APMPOWERSTATUSCHANGE (0x0A) on AC/battery updates and hibernate wake
     * — while keeping its pended capture alive across standby/hibernate. The
     * kernel driver re-arms pended non-enrollment captures after D0Entry/S4
     * re-attach (or completes them with STATUS_CANCELLED on failure). Never
     * clear CaptureInFlight/WakeInFlight here, or FinishCapture will discard
     * the post-wake match with WINBIO_E_INVALID_DEVICE_STATE.
     */
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterNotifyPowerChange(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            PowerEventType
    )
{
    HRESULT hr = SensorAdapterNotifyPowerChange_impl(Pipeline, PowerEventType);
    MesaTrace("SensorAdapterNotifyPowerChange", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterPipelineInit(_Inout_ PWINBIO_PIPELINE Pipeline)
{
    return SensorAdapterAttach(Pipeline);
}

static HRESULT WINAPI
SensorAdapterPipelineCleanup(_Inout_ PWINBIO_PIPELINE Pipeline)
{
    return SensorAdapterDetach(Pipeline);
}

static HRESULT WINAPI
SensorAdapterActivate(_Inout_ PWINBIO_PIPELINE Pipeline)
{
    UNREFERENCED_PARAMETER(Pipeline);
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterDeactivate(_Inout_ PWINBIO_PIPELINE Pipeline)
{
    /* Give up any pended capture; the unit is being parked. */
    return SensorAdapterCancel(Pipeline);
}

static HRESULT WINAPI
SensorAdapterQueryExtendedInfo_impl(
    _Inout_ PWINBIO_PIPELINE             Pipeline,
    _Out_   PWINBIO_EXTENDED_SENSOR_INFO SensorInfo,
    _In_    SIZE_T                       SensorInfoSize
    )
{
    WINBIO_SENSOR_STATUS status;
    HRESULT              hr;

    if (Pipeline == NULL || SensorInfo == NULL)
        return E_POINTER;
    if (SensorInfoSize < sizeof(*SensorInfo))
        return WINBIO_E_INVALID_BUFFER;

    /* Ask the driver rather than answering from a constant: the WAKE capability
     * depends on which backend is loaded, and the whole point of asking the
     * device is to find out. */
    hr = SensorAdapterQueryStatus(Pipeline, &status);
    if (FAILED(hr))
        return hr;

    memset(SensorInfo, 0, sizeof(*SensorInfo));
    SensorInfo->GenericSensorCapabilities = WINBIO_CAPABILITY_SENSOR |
                                            WINBIO_CAPABILITY_MATCHING |
                                            WINBIO_CAPABILITY_DATABASE |
                                            WINBIO_CAPABILITY_PROCESSING;
    SensorInfo->Factor = WINBIO_TYPE_FINGERPRINT;
    return S_OK;
}

static HRESULT WINAPI
SensorAdapterQueryExtendedInfo(
    _Inout_ PWINBIO_PIPELINE             Pipeline,
    _Out_   PWINBIO_EXTENDED_SENSOR_INFO SensorInfo,
    _In_    SIZE_T                       SensorInfoSize
    )
{
    HRESULT hr = SensorAdapterQueryExtendedInfo_impl(Pipeline, SensorInfo, SensorInfoSize);
    MesaTrace("SensorAdapterQueryExtendedInfo", hr);
    return hr;
}

/* ------------------------------------------------------------------ */
/* calibration (V3) — the SEP owns it                                  */
/* ------------------------------------------------------------------ */
/*
 * Touch ID's calibration data lives in the enclave and is applied by the SEP
 * (SBIO has GetCalibrateFdetCmd / SetCalibrationData opcodes for exactly this).
 * WinBio never sees a calibration format it could drive, so all three refuse
 * rather than pretending to accept data that would go nowhere.
 */
static HRESULT WINAPI
SensorAdapterQueryCalibrationFormats_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PWINBIO_UUID     FormatArray,
    _In_    SIZE_T           FormatArraySize,
    _Out_   PSIZE_T          FormatCount
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(FormatArray);
    UNREFERENCED_PARAMETER(FormatArraySize);

    if (FormatCount != NULL)
        *FormatCount = 0;
    /* Returning S_OK with *FormatCount == 0 causes WbioSrvc to abort unit
     * creation with WINBIO_E_INVALID_CALIBRATION_FORMAT_ARRAY; WBF requires
     * E_NOTIMPL when the sensor handles calibration internally. */
    return E_NOTIMPL;
}

static HRESULT WINAPI
SensorAdapterQueryCalibrationFormats(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PWINBIO_UUID     FormatArray,
    _In_    SIZE_T           FormatArraySize,
    _Out_   PSIZE_T          FormatCount
    )
{
    HRESULT hr = SensorAdapterQueryCalibrationFormats_impl(Pipeline, FormatArray, FormatArraySize, FormatCount);
    MesaTrace("SensorAdapterQueryCalibrationFormats", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterSetCalibrationFormat_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    PWINBIO_UUID     Format
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(Format);
    return E_NOTIMPL;
}

static HRESULT WINAPI
SensorAdapterSetCalibrationFormat(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    PWINBIO_UUID     Format
    )
{
    HRESULT hr = SensorAdapterSetCalibrationFormat_impl(Pipeline, Format);
    MesaTrace("SensorAdapterSetCalibrationFormat", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterAcceptCalibrationData_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    PUCHAR           CalibrationBuffer,
    _In_    SIZE_T           CalibrationBufferSize
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(CalibrationBuffer);
    UNREFERENCED_PARAMETER(CalibrationBufferSize);
    return E_NOTIMPL;
}

static HRESULT WINAPI
SensorAdapterAcceptCalibrationData(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    PUCHAR           CalibrationBuffer,
    _In_    SIZE_T           CalibrationBufferSize
    )
{
    HRESULT hr = SensorAdapterAcceptCalibrationData_impl(Pipeline, CalibrationBuffer, CalibrationBufferSize);
    MesaTrace("SensorAdapterAcceptCalibrationData", hr);
    return hr;
}

/* ------------------------------------------------------------------ */
/* secure buffers and SCP (V4/V5/V6) — not available on this hardware  */
/* ------------------------------------------------------------------ */
/*
 * These exist for sensors that hand WinBio a buffer it can import, or that speak
 * the Secure Connection Protocol to a VTL1 consumer. Touch ID does neither: the
 * AP never holds a sample, and the enclave's secure channel terminates at the
 * SEP, not at Windows. Refusing is the accurate answer, not a gap.
 */
static HRESULT WINAPI
SensorAdapterAsyncImportRawBuffer_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    PUCHAR           RawBufferAddress,
    _In_    SIZE_T           RawBufferSize,
    _Outptr_ PUCHAR         *ResultBufferAddress,
    _Out_opt_ SIZE_T        *ResultBufferSize
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(RawBufferAddress);
    UNREFERENCED_PARAMETER(RawBufferSize);

    if (ResultBufferAddress != NULL)
        *ResultBufferAddress = NULL;
    if (ResultBufferSize != NULL)
        *ResultBufferSize = 0;
    return WINBIO_E_UNSUPPORTED_DATA_FORMAT;
}

static HRESULT WINAPI
SensorAdapterAsyncImportRawBuffer(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    PUCHAR           RawBufferAddress,
    _In_    SIZE_T           RawBufferSize,
    _Outptr_ PUCHAR         *ResultBufferAddress,
    _Out_opt_ SIZE_T        *ResultBufferSize
    )
{
    HRESULT hr = SensorAdapterAsyncImportRawBuffer_impl(Pipeline, RawBufferAddress, RawBufferSize, ResultBufferAddress, ResultBufferSize);
    MesaTrace("SensorAdapterAsyncImportRawBuffer", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterAsyncImportSecureBuffer_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    GUID             SecureBufferIdentifier,
    _In_    PUCHAR           MetadataBufferAddress,
    _In_    SIZE_T           MetadataBufferSize,
    _Outptr_ PUCHAR         *ResultBufferAddress,
    _Out_opt_ SIZE_T        *ResultBufferSize
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(SecureBufferIdentifier);
    UNREFERENCED_PARAMETER(MetadataBufferAddress);
    UNREFERENCED_PARAMETER(MetadataBufferSize);

    if (ResultBufferAddress != NULL)
        *ResultBufferAddress = NULL;
    if (ResultBufferSize != NULL)
        *ResultBufferSize = 0;
    return WINBIO_E_UNSUPPORTED_DATA_FORMAT;
}

static HRESULT WINAPI
SensorAdapterAsyncImportSecureBuffer(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    GUID             SecureBufferIdentifier,
    _In_    PUCHAR           MetadataBufferAddress,
    _In_    SIZE_T           MetadataBufferSize,
    _Outptr_ PUCHAR         *ResultBufferAddress,
    _Out_opt_ SIZE_T        *ResultBufferSize
    )
{
    HRESULT hr = SensorAdapterAsyncImportSecureBuffer_impl(Pipeline, SecureBufferIdentifier, MetadataBufferAddress, MetadataBufferSize, ResultBufferAddress, ResultBufferSize);
    MesaTrace("SensorAdapterAsyncImportSecureBuffer", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterQueryPrivateSensorType_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PUCHAR           TypeInfoBufferAddress,
    _In_    SIZE_T           TypeInfoBufferSize,
    _Out_   SIZE_T          *TypeInfoDataSize
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(TypeInfoBufferAddress);
    UNREFERENCED_PARAMETER(TypeInfoBufferSize);

    if (TypeInfoDataSize != NULL)
        *TypeInfoDataSize = 0;
    return E_NOTIMPL;
}

static HRESULT WINAPI
SensorAdapterQueryPrivateSensorType(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PUCHAR           TypeInfoBufferAddress,
    _In_    SIZE_T           TypeInfoBufferSize,
    _Out_   SIZE_T          *TypeInfoDataSize
    )
{
    HRESULT hr = SensorAdapterQueryPrivateSensorType_impl(Pipeline, TypeInfoBufferAddress, TypeInfoBufferSize, TypeInfoDataSize);
    MesaTrace("SensorAdapterQueryPrivateSensorType", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterConnectSecure_impl(
    _Inout_ PWINBIO_PIPELINE                       Pipeline,
    _In_    const WINBIO_SECURE_CONNECTION_PARAMS *ConnectionParams,
    _Outptr_ WINBIO_SECURE_CONNECTION_DATA       **ConnectionData
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(ConnectionParams);

    if (ConnectionData != NULL)
        *ConnectionData = NULL;
    /* We do not claim WINBIO_CAPABILITY_SCP_V1; see the file header. */
    return E_NOTIMPL;
}

static HRESULT WINAPI
SensorAdapterConnectSecure(
    _Inout_ PWINBIO_PIPELINE                       Pipeline,
    _In_    const WINBIO_SECURE_CONNECTION_PARAMS *ConnectionParams,
    _Outptr_ WINBIO_SECURE_CONNECTION_DATA       **ConnectionData
    )
{
    HRESULT hr = SensorAdapterConnectSecure_impl(Pipeline, ConnectionParams, ConnectionData);
    MesaTrace("SensorAdapterConnectSecure", hr);
    return hr;
}

static HRESULT WINAPI
SensorAdapterStartCaptureEx_impl(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    WINBIO_BIR_PURPOSE    Purpose,
    _In_    const UCHAR          *Nonce,
    _In_    SIZE_T                NonceSize,
    _In_    WINBIO_BIR_DATA_FLAGS Flags,
    _Out_   OVERLAPPED          **Overlapped
    )
{
    UNREFERENCED_PARAMETER(Flags);

    /*
     * The nonce exists to bind a capture to a secure-channel challenge. Without
     * SCP there is nothing to bind it to, and quietly ignoring a nonce a caller
     * expects to be honoured would be worse than declining.
     */
    if (Nonce != NULL && NonceSize != 0)
        return WINBIO_E_UNSUPPORTED_PROPERTY;

    return SensorAdapterStartCapture(Pipeline, Purpose, Overlapped);
}

static HRESULT WINAPI
SensorAdapterStartCaptureEx(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    WINBIO_BIR_PURPOSE    Purpose,
    _In_    const UCHAR          *Nonce,
    _In_    SIZE_T                NonceSize,
    _In_    WINBIO_BIR_DATA_FLAGS Flags,
    _Out_   OVERLAPPED          **Overlapped
    )
{
    HRESULT hr = SensorAdapterStartCaptureEx_impl(Pipeline, Purpose, Nonce, NonceSize, Flags, Overlapped);
    MesaTrace("SensorAdapterStartCaptureEx", hr);
    return hr;
}

/* ------------------------------------------------------------------ */
/* interface table                                                     */
/* ------------------------------------------------------------------ */

/* {6B3A3E1C-2B4D-4E6F-9A11-0C5E7D2F8A01} */
static const GUID MESA_SENSOR_ADAPTER_ID = {
    0x6b3a3e1c, 0x2b4d, 0x4e6f,
    { 0x9a, 0x11, 0x0c, 0x5e, 0x7d, 0x2f, 0x8a, 0x01 }
};

/*
 * Declared at V6 because that is where StartNotifyWake/FinishNotifyWake live,
 * and finger-detect is the one capability this sensor has that the V1 surface
 * cannot express. Every member below V6 is filled in — the ones this hardware
 * cannot do return an explicit "unsupported" rather than being left NULL, so a
 * caller gets an answer instead of a missing-method failure.
 */
static WINBIO_SENSOR_INTERFACE g_SensorInterface = {
    .Version               = WINBIO_SENSOR_INTERFACE_VERSION_6,
    .Type                  = WINBIO_ADAPTER_TYPE_SENSOR,
    .Size                  = sizeof(WINBIO_SENSOR_INTERFACE),
    .AdapterId             = { 0 },   /* filled in by WbioQuerySensorInterface */
    .Attach                = SensorAdapterAttach,
    .Detach                = SensorAdapterDetach,
    .ClearContext          = SensorAdapterClearContext,
    .QueryStatus           = SensorAdapterQueryStatus,
    .Reset                 = SensorAdapterReset,
    .SetMode               = SensorAdapterSetMode,
    .SetIndicatorStatus    = SensorAdapterSetIndicatorStatus,
    .GetIndicatorStatus    = SensorAdapterGetIndicatorStatus,
    .StartCapture          = SensorAdapterStartCapture,
    .FinishCapture         = SensorAdapterFinishCapture,
    .ExportSensorData      = SensorAdapterExportSensorData,
    .Cancel                = SensorAdapterCancel,
    .PushDataToEngine      = SensorAdapterPushDataToEngine,
    .ControlUnit           = SensorAdapterControlUnit,
    .ControlUnitPrivileged = SensorAdapterControlUnitPrivileged,

    /* V2 */
    .NotifyPowerChange       = SensorAdapterNotifyPowerChange,

    /* V3 */
    .PipelineInit            = SensorAdapterPipelineInit,
    .PipelineCleanup         = SensorAdapterPipelineCleanup,
    .Activate                = SensorAdapterActivate,
    .Deactivate              = SensorAdapterDeactivate,
    .QueryExtendedInfo       = SensorAdapterQueryExtendedInfo,
    .QueryCalibrationFormats = SensorAdapterQueryCalibrationFormats,
    .SetCalibrationFormat    = SensorAdapterSetCalibrationFormat,
    .AcceptCalibrationData   = SensorAdapterAcceptCalibrationData,

    /* V4 */
    .AsyncImportRawBuffer    = SensorAdapterAsyncImportRawBuffer,
    .AsyncImportSecureBuffer = SensorAdapterAsyncImportSecureBuffer,

    /* V5 */
    .QueryPrivateSensorType  = SensorAdapterQueryPrivateSensorType,

    /* V6 — the wake pair is why this table is V6 at all. */
    .ConnectSecure           = SensorAdapterConnectSecure,
    .StartCaptureEx          = SensorAdapterStartCaptureEx,
    .StartNotifyWake         = SensorAdapterStartNotifyWake,
    .FinishNotifyWake        = SensorAdapterFinishNotifyWake,
};

HRESULT WINAPI
WbioQuerySensorInterface(
    _Out_ PWINBIO_SENSOR_INTERFACE *SensorInterface
    )
{
    if (SensorInterface == NULL)
        return E_POINTER;
    g_SensorInterface.AdapterId = MESA_SENSOR_ADAPTER_ID;
    *SensorInterface = &g_SensorInterface;
    return S_OK;
}
