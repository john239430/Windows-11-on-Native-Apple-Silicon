/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioJ804.h — KMDF Touch ID hardware backend for J804 (T8152 / Apple M6).
 *
 * Binds to ACPI\NTAS00B0 (J804MES0) when five QWordMemory resources and a valid
 * EL2 "MESAJ804" handoff region are present. Drives the SEP post-office mailbox
 * alias, dart-sep SID 0 DMA arena, J8XART HVC, Apple SPI2 controller, and Mesa
 * V3 fingerprint sensor completely inside AppleMesaBio.sys.
 */
#ifndef APPLE_MESA_BIO_J804_H
#define APPLE_MESA_BIO_J804_H

#include <ntddk.h>
#include <wdf.h>

#include "AppleMesaBioBackend.h"
#include "AppleMesaBioJ804Proto.h"
#include "AppleMesaBioJ804Xart.h"

#define MESA_J804_POOL_TAG '48JM'

typedef struct _MESA_J804_RES_WIN {
    PHYSICAL_ADDRESS Phys;
    SIZE_T           Size;
    PVOID            Va;
} MESA_J804_RES_WIN;

typedef struct _MESA_J804_SLOT_MAP {
    BOOLEAN Valid;
    uint8_t Uuid[16];
} MESA_J804_SLOT_MAP;

typedef struct _MESA_J804_BACKEND {
    mesa_bio_backend_t      base;

    WDFDEVICE               Device;
    MESA_J804_RES_WIN       MboxWin;    /* Window 0: SEP post-office alias */
    MESA_J804_RES_WIN       SpiWin;     /* Window 1: Apple SPI2 controller */
    MESA_J804_RES_WIN       GpioWin;    /* Window 2: GPIO/PMGR alias       */
    MESA_J804_RES_WIN       HandoffWin; /* Window 3: RO EL2 handoff + manifests */
    MESA_J804_RES_WIN       ArenaWin;   /* Window 4: 4 MiB NC SEP DMA arena */

    mesa_j804_handoff_t     Handoff;
    mesa_xart_store_t      *XartStore;  /* NonPagedPoolNx allocation */

    /* Policy & state */
    ULONG                   XartWritesRequested; /* Registry DWORD XartWrites (default 0) */
    ULONG                   XartGuardLevel;      /* Registry DWORD XartGuardLevel (1..2)  */
    BOOLEAN                 HwMapped;
    BOOLEAN                 SepAttached;
    BOOLEAN                 XarmOolReady;
    BOOLEAN                 HasDeferredXarmQuery;
    uint8_t                 DeferredXarmQueryTag;
    BOOLEAN                 OolReady;
    BOOLEAN                 SbioReady;
    BOOLEAN                 ScrdReady;
    BOOLEAN                 SensorReady;
    BOOLEAN                 SensorKeyLoaded;
    BOOLEAN                 Calibrated;
    mesa_bio_sensor_state_t SensorState;

    /* Discovered endpoints bitmask */
    BOOLEAN                 EpControl;
    BOOLEAN                 EpXarm;
    BOOLEAN                 EpSbio;
    BOOLEAN                 EpSks;
    BOOLEAN                 EpScrd;

    /* Protocol sequence counters */
    uint8_t                 CtrlNextTag;
    uint8_t                 SksSeqCounter;
    uint32_t                CaptureCounter;
    uint32_t                ResultSequence;

    /* SEP lock & background notices */
    uint16_t                LockState;
    BOOLEAN                 HasLockState;
    BOOLEAN                 BgOpsPending;
    uint32_t                EnrolledCount;

    /* Active capture / presence state (driven from PASSIVE_LEVEL WDF timer) */
    BOOLEAN                 CaptureArmed;
    mesa_bio_purpose_t      CapturePurpose;
    uint8_t                 CaptureFaction;
    uint8_t                 CaptureSlot;
    ULONGLONG               CaptureDeadlineMs;
    BOOLEAN                 PresenceArmed;
    BOOLEAN                 LastFingerOn;
    BOOLEAN                 AcmOpen;
    uint8_t                 AcmHandle[MESA_SCRD_ACM_HANDLE_LEN];
    BOOLEAN                 EnrolSessionOpen;
    uint32_t                EnrolLastProgress;

    /* Enclave identity UUID -> WBDI slot mirror */
    MESA_J804_SLOT_MAP      SlotMap[MESA_BIO_MAX_SLOTS];

    /* Synchronized reply latches filled by MesaJ804PumpMailbox() */
    BOOLEAN                 CtrlWaitActive;
    uint8_t                 CtrlWaitTag;
    BOOLEAN                 CtrlReplyReady;
    uint32_t                CtrlReplyData;

    BOOLEAN                 SbioWaitActive;
    BOOLEAN                 SbioReplyReady;
    uint8_t                 SbioReplyMarker;
    uint16_t                SbioReplyOpcode;
    uint16_t                SbioReplySeq;
    uint32_t                SbioGrants;

    BOOLEAN                 SksWaitActive;
    uint8_t                 SksWaitSelector;
    uint8_t                 SksWaitSeq;
    BOOLEAN                 SksReplyReady;
    mesa_j804_sks_reply_t   SksReply;

    BOOLEAN                 ScrdWaitActive;
    uint8_t                 ScrdWaitRequest;
    BOOLEAN                 ScrdReplyReady;
    mesa_j804_scrd_reply_t  ScrdReply;

    /* Scratch transfer buffer for SBIO multi-chunk replies & sensor captures */
    uint8_t                *TransferBuf;
    SIZE_T                  TransferBufSize;

    /* Non-sensitive integer bring-up telemetry (never UUIDs/manifests/keys) */
    uint32_t                DiagSepStep;
    uint32_t                DiagHvcFlags;
    uint32_t                DiagXartValid;
    uint32_t                DiagRxCount;
    uint32_t                DiagXarmServed;
} MESA_J804_BACKEND, *PMESA_J804_BACKEND;

/*
 * Probe ACPI translated resources for a J804 Touch ID device (5 memory windows
 * + valid "MESAJ804" handoff). Returns STATUS_NOT_FOUND when the device is not
 * a J804 ACPI instance (e.g. ROOT\AppleMesaBio stub).
 */
NTSTATUS
MesaJ804ProbeAndMap(
    _Out_ PMESA_J804_BACKEND Backend,
    _In_  WDFDEVICE          Device,
    _In_  WDFCMRESLIST       ResourcesTranslated
    );

VOID
MesaJ804Unmap(
    _Inout_ PMESA_J804_BACKEND Backend
    );

mesa_bio_backend_t *
mesa_bio_j804_construct(
    _Inout_ PMESA_J804_BACKEND Backend
    );

#endif /* APPLE_MESA_BIO_J804_H */
