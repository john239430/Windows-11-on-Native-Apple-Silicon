/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioAdapter.h — shared state for the three WinBio plug-in adapters.
 *
 * WBF splits a biometric unit into a Sensor, an Engine and a Storage adapter.
 * For a basic sensor those are three genuinely different jobs. For an advanced
 * (match-on-chip) sensor they collapse into three views of one device, so all
 * three live in one DLL here — legitimate, because WbioSrvc looks up each by a
 * distinct export (WbioQuerySensorInterface / ...Engine... / ...Storage...) and
 * the INF may name the same binary three times.
 *
 * Division of labour:
 *   SensorAdapter    owns the device handle and the capture IOCTL
 *   EngineAdapter    turns a capture verdict into a WinBio match decision
 *   StorageAdapter   projects the driver's {SID,finger}->{slot} index as records
 *
 * All three reach the driver through Pipeline->SensorHandle, which WbioSrvc
 * opened for the unit; no adapter opens the device itself.
 *
 * NOTE ON FIRST BUILD: the WINBIO_*_INTERFACE structures are initialised by
 * field name (C designated initialisers) rather than positionally. That is
 * deliberate — this code was written without a WDK to hand, and a positional
 * initialiser that silently shifts by one member produces a driver that loads
 * and then calls the wrong function pointer. By name, a wrong or missing member
 * is a compile error. Expect to add members for the interface version the WDK
 * you build against declares.
 */
#ifndef APPLE_MESA_BIO_ADAPTER_H
#define APPLE_MESA_BIO_ADAPTER_H

#include <windows.h>
#include <winioctl.h>
#include <winbio_types.h>
#include <winbio_ioctl.h>
#include <winbio_adapter.h>

#include "../AppleMesaBioProtocol.h"

/*
 * This translation unit is the only one that sees both the SDK's WinBio headers
 * and our kernel-side transcription of them, so it is where the transcription is
 * proven. If AppleMesaBioWbdi.h ever drifts from the SDK — a renamed constant, a
 * struct that gained a field, a control code that moved — the adapter build
 * fails here instead of the driver mis-parsing an IOCTL on a live machine.
 */
C_ASSERT(MESA_BIO_REJECT_TOO_HIGH     == WINBIO_FP_TOO_HIGH);
C_ASSERT(MESA_BIO_REJECT_TOO_LOW      == WINBIO_FP_TOO_LOW);
C_ASSERT(MESA_BIO_REJECT_TOO_LEFT     == WINBIO_FP_TOO_LEFT);
C_ASSERT(MESA_BIO_REJECT_TOO_RIGHT    == WINBIO_FP_TOO_RIGHT);
C_ASSERT(MESA_BIO_REJECT_TOO_FAST     == WINBIO_FP_TOO_FAST);
C_ASSERT(MESA_BIO_REJECT_TOO_SLOW     == WINBIO_FP_TOO_SLOW);
C_ASSERT(MESA_BIO_REJECT_POOR_QUALITY == WINBIO_FP_POOR_QUALITY);
C_ASSERT(MESA_BIO_REJECT_TOO_SKEWED   == WINBIO_FP_TOO_SKEWED);
C_ASSERT(MESA_BIO_REJECT_TOO_SHORT    == WINBIO_FP_TOO_SHORT);
C_ASSERT(MESA_BIO_REJECT_MERGE_FAIL   == WINBIO_FP_MERGE_FAILURE);
C_ASSERT(MESA_BIO_MAX_SID_BYTES       == SECURITY_MAX_SID_SIZE);

/* Our vendor control codes must land on the WBDI vendor function. */
C_ASSERT(IOCTL_MESA_BIO_VENDOR == IOCTL_BIOMETRIC_VENDOR);

/* Sizes and offsets of every payload the driver builds by hand. */
C_ASSERT(sizeof(WINBIO_SENSOR_ATTRIBUTES)  == MESA_WBDI_SIZEOF_SENSOR_ATTRIBUTES);
C_ASSERT(sizeof(WINBIO_CAPTURE_DATA)       == MESA_WBDI_SIZEOF_CAPTURE_DATA);
C_ASSERT(sizeof(WINBIO_CAPTURE_PARAMETERS) == MESA_WBDI_SIZEOF_CAPTURE_PARAMETERS);
C_ASSERT(sizeof(WINBIO_DIAGNOSTICS)        == MESA_WBDI_SIZEOF_DIAGNOSTICS);
C_ASSERT(FIELD_OFFSET(WINBIO_CAPTURE_DATA, CaptureData.Data) ==
         MESA_WBDI_OFFSET_CAPTURE_DATA_BYTES);

/* ------------------------------------------------------------------ */
/* per-pipeline contexts                                               */
/* ------------------------------------------------------------------ */

typedef struct _MESA_SENSOR_CONTEXT {
    OVERLAPPED         Overlapped;
    HANDLE             CaptureEvent;
    WINBIO_SENSOR_MODE Mode;
    WINBIO_BIR_PURPOSE Purpose;
    BOOL               CaptureInFlight;

    /* The last verdict, decoded. This is what PushDataToEngine hands over and
     * what the engine adapter then reasons about. */
    mesa_bio_result_t  Result;
    BOOL               ResultValid;

    /* Raw WBDI reply, sized from the largest capture payload we ever ask for. */
    UCHAR              CaptureBuffer[sizeof(WINBIO_CAPTURE_DATA) + MESA_BIO_RESULT_SIZE + 64];
    DWORD              CaptureBytes;

    /*
     * Wake-on-touch runs concurrently with a capture and must not share the
     * capture's OVERLAPPED: WbioSrvc can legitimately be waiting for a finger to
     * arrive and for a capture to finish at the same time, and one event cannot
     * mean both.
     */
    OVERLAPPED         WakeOverlapped;
    HANDLE             WakeEvent;
    BOOL               WakeInFlight;
    WINBIO_NOTIFY_WAKE WakeBuffer;
    DWORD              WakeBytes;
} MESA_SENSOR_CONTEXT, *PMESA_SENSOR_CONTEXT;

typedef struct _MESA_ENGINE_CONTEXT {
    mesa_bio_result_t     Result;       /* last sample accepted from the sensor */
    BOOL                  ResultValid;
    BOOL                  EnrollmentOpen;
    mesa_bio_enroll_rsp_t Enrollment;   /* mirror of the driver's session       */
} MESA_ENGINE_CONTEXT, *PMESA_ENGINE_CONTEXT;

typedef struct _MESA_STORAGE_CONTEXT {
    BOOL                      DatabaseOpen;
    mesa_bio_index_enum_rsp_t Records;   /* snapshot taken at OpenDatabase/refresh */
    ULONG                     Cursor;    /* First/Next/GetCurrent walk position    */
    WINBIO_STORAGE_RECORD     Current;
    WINBIO_IDENTITY           CurrentIdentity;
} MESA_STORAGE_CONTEXT, *PMESA_STORAGE_CONTEXT;

/* ------------------------------------------------------------------ */
/* shared helpers (AdapterCommon.c)                                    */
/* ------------------------------------------------------------------ */

/* Issue one vendor control-unit op. `Privileged` picks the PRIVILEGED IOCTL. */
HRESULT MesaBioControl(
    HANDLE      Device,
    BOOL        Privileged,
    ULONG       ControlCode,
    const void *Input,
    size_t      InputSize,
    void       *Output,
    size_t      OutputSize,
    DWORD      *BytesReturned);

/* WINBIO_IDENTITY (SID form only) <-> the driver's flat identity. Any other
 * identity type is refused: an advanced sensor whose records are keyed by
 * anything but a SID cannot answer "is this the logged-on user". */
HRESULT MesaBioIdentityToFlat(const WINBIO_IDENTITY *Identity,
                              WINBIO_BIOMETRIC_SUBTYPE SubFactor,
                              mesa_bio_identity_t *Flat);
HRESULT MesaBioFlatToIdentity(const mesa_bio_identity_t *Flat,
                              WINBIO_IDENTITY *Identity,
                              WINBIO_BIOMETRIC_SUBTYPE *SubFactor);

/* Fetch the driver's index snapshot. */
HRESULT MesaBioReadIndex(HANDLE Device, mesa_bio_index_enum_rsp_t *Records);

/* Map a core status to the WinBio HRESULT the framework expects to see. */
HRESULT MesaBioStatusToHresult(int Status);

/* Bring-up trace; a no-op unless built with -DMESA_ADAPTER_TRACE. */
#ifdef MESA_ADAPTER_TRACE
void MesaTrace(const char *What, HRESULT Hr);
#else
#define MesaTrace(What, Hr) ((void)0)
#endif

#endif /* APPLE_MESA_BIO_ADAPTER_H */
