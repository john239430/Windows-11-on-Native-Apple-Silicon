/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBio.h — KMDF WBDI driver for Apple Touch ID (sensor codename Mesa).
 *
 * Presents the Secure Enclave's biometric endpoint to the Windows Biometric
 * Framework as a WINBIO_SENSOR_ADVANCED_MODE sensor — one that captures,
 * extracts, matches and stores entirely on-device — which is not a design
 * choice so much as the only description that is true: the templates never
 * leave the SEP and the AP cannot see a single fingerprint pixel.
 *
 * Stack, top to bottom:
 *
 *   winbio.dll  (WinBioVerify / WinBioEnrollBegin / Hello credential provider)
 *     WbioSrvc  (Windows Biometric Service)
 *       adapters/  Sensor + Engine + Storage plug-ins (user mode, this repo)
 *         AppleMesaBio.sys                          <- this driver
 *           mesa_bio_backend_t                      <- AppleMesaBioBackend.h
 *             stub  (no hardware, bring-up)  |  sep  (SBIO endpoint 0x08)
 *
 * Why KMDF and not the UMDF that WBDI samples use: the lower edge is SEP
 * mailbox MMIO, a dart-sep DMA mapping and a coprocessor interrupt, none of
 * which is reachable from user mode. This matches the note already in
 * ../../../touchid/include/touchid_plat.h.
 */
#ifndef APPLE_MESA_BIO_H
#define APPLE_MESA_BIO_H

#include <ntddk.h>
#include <wdf.h>

/*
 * INITGUID so GUID_DEVINTERFACE_BIOMETRIC_READER is instantiated here rather
 * than left as an extern the linker cannot satisfy. The WBDI definitions come
 * from our own kernel-safe header, not the SDK's — see AppleMesaBioWbdi.h for
 * why the SDK's cannot be used from kernel mode.
 */
#include <initguid.h>
#include "AppleMesaBioWbdi.h"

#include "AppleMesaBioProtocol.h"
#include "AppleMesaBioBackend.h"

#ifndef MESA_BIO_ENABLE_J804
#define MESA_BIO_ENABLE_J804 1
#endif

#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
#include "AppleMesaBioJ804.h"
#endif

#if defined(MESA_BIO_ENABLE_SEP) && MESA_BIO_ENABLE_SEP
#include "AppleMesaBioPlat.h"
#include "AppleMesaBioSep.h"
#endif

#ifndef APPLE_MESA_BIO_ENABLE_DIAGNOSTICS
#define APPLE_MESA_BIO_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_MESA_BIO_ENABLE_DIAGNOSTICS
#define MESA_LOG(_level, _format, ...)                                          \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                                   \
               "AppleMesaBio: " _format, __VA_ARGS__))
#else
#define MESA_LOG(_level, _format, ...) do { } while (0)
#endif

/* The other half of the pin described in AppleMesaBioProtocol.h. */
C_ASSERT(sizeof(WINBIO_SENSOR_ATTRIBUTES)  == MESA_WBDI_SIZEOF_SENSOR_ATTRIBUTES);
C_ASSERT(sizeof(WINBIO_CAPTURE_DATA)       == MESA_WBDI_SIZEOF_CAPTURE_DATA);
C_ASSERT(sizeof(WINBIO_CAPTURE_PARAMETERS) == MESA_WBDI_SIZEOF_CAPTURE_PARAMETERS);
C_ASSERT(sizeof(WINBIO_DIAGNOSTICS)        == MESA_WBDI_SIZEOF_DIAGNOSTICS);
C_ASSERT(FIELD_OFFSET(WINBIO_CAPTURE_DATA, CaptureData.Data) ==
         MESA_WBDI_OFFSET_CAPTURE_DATA_BYTES);
C_ASSERT(sizeof(WINBIO_NOTIFY_WAKE)        == MESA_WBDI_SIZEOF_NOTIFY_WAKE);

/* SECURITY_MAX_SID_SIZE, pinned against the copy in AppleMesaBioCore.h that
 * keeps that file host-buildable. Guarded because the constant lives in
 * ntifs.h, which a plain KMDF driver does not otherwise need. */
#ifdef SECURITY_MAX_SID_SIZE
C_ASSERT(MESA_BIO_MAX_SID_BYTES == SECURITY_MAX_SID_SIZE);
#endif

/*
 * Capture timeouts are the backend's business, not the driver's: the backend is
 * the only party that knows whether a missing completion means "user walked
 * away" or "the enclave stopped answering". Both backends arm the shared timer
 * in begin_capture and complete or fail the capture from tick(). The driver
 * must therefore never start that timer itself — doing so would re-arm the due
 * time out from under the backend.
 */

typedef struct _APPLE_MESA_BIO_CONTEXT {
    WDFDEVICE  Device;
    WDFQUEUE   DefaultQueue;    /* parallel; all WBDI IOCTLs land here      */
    WDFQUEUE   CaptureQueue;    /* manual; holds the one pended CAPTURE_DATA */
    WDFQUEUE   WakeQueue;       /* manual; holds pended NOTIFY_WAKE requests  */
    WDFTIMER   Timer;           /* passive-level; backend tick + watchdog    */
    WDFWAITLOCK Lock;           /* guards Index/Enroll/Backend state         */
    WDFWORKITEM ReattachWorkItem; /* passive-level async S4 cold re-attach   */
    KEVENT      ReattachDone;     /* signaled when no S4 re-attach is active */
    volatile LONG ReattachPending;

    mesa_bio_backend_t *Backend;
    mesa_bio_stub_t     Stub;
#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
    MESA_J804_BACKEND   J804;
#endif
#if defined(MESA_BIO_ENABLE_SEP) && MESA_BIO_ENABLE_SEP
    MESA_PLAT           Plat;
    mesa_bio_sep_t      Sep;
#endif

    mesa_bio_index_t    Index;
    mesa_bio_enroll_t   Enroll;

    ULONG    Mode;              /* MESA_BIO_MODE_*                          */
    BOOLEAN  CaptureArmed;
    ULONG    CapturePurpose;    /* mesa_bio_purpose_t of the armed capture  */
    BOOLEAN  PresenceArmed;     /* finger-detect running in the backend     */
    BOOLEAN  FingerOn;          /* last presence edge we saw                */
} APPLE_MESA_BIO_CONTEXT, *PAPPLE_MESA_BIO_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_MESA_BIO_CONTEXT, AppleMesaBioGetContext)

DRIVER_INITIALIZE                   DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD           AppleMesaBioEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE     AppleMesaBioEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE     AppleMesaBioEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY             AppleMesaBioEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT              AppleMesaBioEvtD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL  AppleMesaBioEvtIoDeviceControl;
EVT_WDF_TIMER                       AppleMesaBioEvtTimer;
EVT_WDF_WORKITEM                    AppleMesaBioEvtReattachWorkItem;

/* MESA_BIO_MAX_SID_BYTES is the widest identity the index stores; the flat
 * identity the adapters pass down must not outgrow it. */
C_ASSERT(sizeof(((mesa_bio_identity_t *)0)->sid) == MESA_BIO_MAX_SID_BYTES);

#endif /* APPLE_MESA_BIO_H */
