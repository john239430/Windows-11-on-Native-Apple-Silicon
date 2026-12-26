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
    ULONG                   XartWritesRequested; /* XartWrites (default 1) and not XartReadOnly */
    /*
     * Native xART write window (Windows owns the SSD): validated window from the handoff, the
     * \Device\HarddiskN\Partition0 whose GPT matched it, and whether writes are still allowed
     * this boot (cleared for good on any failed write or read-back).
     */
    mesa_j804_xart_window_t XartWindow;
    BOOLEAN                 XartWindowValid;
    BOOLEAN                 XartNative;
    BOOLEAN                 XartNativeDisabled;
    ULONG                   XartNativeWrites;
    WCHAR                   XartDiskPath[48];
    WCHAR                   AcpiBoardName[MESA_J804_BOARD_NAME_MAX + 1U];
    ULONG                   XartGuardLevel;      /* Registry DWORD XartGuardLevel (0..2)  */
    BOOLEAN                 HwMapped;
    BOOLEAN                 IsR3;
    BOOLEAN                 SpiMode2;
    BOOLEAN                 ColdBoot;
    BOOLEAN                 Sepos13;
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
    BOOLEAN                 BootAck1;
    BOOLEAN                 BootAck2;
    BOOLEAN                 BootImg4Ack;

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
    uint32_t                DiagPhaseAMs;
    uint32_t                DiagPhaseARx;
    uint32_t                DiagPhaseBMs;
    uint32_t                DiagPhaseBRx;

    /* Capture-path telemetry (opcodes and status words only) */
    uint32_t                DiagLastSbioOp;
    uint32_t                DiagLastSbioErr;
    uint32_t                DiagLastSbioRc;
    uint32_t                DiagCapStep;
    uint32_t                DiagCapRc;
    uint32_t                DiagCapBegins;
    uint32_t                DiagCapFrames;
    uint32_t                DiagCapVerdict;
    uint32_t                DiagCapReject;
    uint32_t                DiagCapFrameLen;
    uint32_t                DiagCapPolls;
    uint32_t                DiagCapLastStatus;
    uint32_t                DiagCapFail[8];     /* per step: read, crc, image, assess, unusable, result */
    uint32_t                DiagAssessFeedback;
    uint32_t                DiagAssessProblem;
    uint32_t                DiagAssessDirt;
    uint32_t                EnrolCounter;       /* images in this enrolment, from 0 (as Linux) */

    /* Keystore layer (AppleMesaBioJ804Keystore.c): identity keybag, enrolment
     * context and catacombs, ported from Aurora Linux sks.rs / sbio.rs. */
    uint8_t                *KsImg;              /* SKS request image (OOL in size) */
    uint8_t                *KsResp;             /* SKS response copy (OOL out size) */
    BOOLEAN                 KsWedged;           /* an SKS reply was lost this boot */
    BOOLEAN                 KsHaveBag;          /* KsUuid/KsSecret hold the stored bag */
    BOOLEAN                 KsProvisioned;      /* bag created this boot */
    BOOLEAN                 KsDesignated;
    BOOLEAN                 KsSnapshotBound;
    BOOLEAN                 KsEmptyContextPrepared;
    BOOLEAN                 KsRestored;
    BOOLEAN                 KsEndpointInited;   /* Sepos13 GET_CAPABILITIES + SET_ENV done */
    uint32_t                KsIpcVersion;       /* SKS IPC header version: 1 or 2 */
    uint8_t                 KsUuid[16];         /* stored lookup UUID (keybag.bin) */
    uint8_t                 KsBagUuid[16];      /* enclave COPY_UUID(source) */
    uint8_t                 KsSecret[32];
    uint32_t                DiagKsStep;
    uint32_t                DiagKsStatus;
    uint32_t                DiagKsFlags;
    uint32_t                DiagEnrolStep;
    uint32_t                DiagEnrolStatus;
    ULONGLONG               LastBringupMs;
    BOOLEAN                 SensorHeld;         /* PLATFORM_IDENTITY sent this load */
    BOOLEAN                 AwaitLift;          /* last touch's finger may still be down */
    BOOLEAN                 StartPending;       /* capture armed, start_capture after lift */
    ULONGLONG               LiftDeadlineMs;
    uint32_t                DiagLiftDropped;
    uint32_t                DiagLiftTimeouts;
    uint32_t                DiagOrphansPruned;
    BOOLEAN                 IndexHasRecords;    /* set by the driver core before a capture */
    BOOLEAN                 MatchOpen;          /* OPERATION_DEVICE_LIST sent for this match */
    uint32_t                DiagMatchScrd;
    uint32_t                DiagMatchPolicy;
    uint32_t                DiagPolicyLen, DiagPolicyW0, DiagPolicyW1, DiagPolicyW2, DiagPolicyW3;
    uint32_t                DiagProtUnlock;
    uint32_t                DiagMatchFails;
    BOOLEAN                 KsPersistenceOwed;  /* a template update is not yet saved */
    uint32_t                DiagPostMatch, DiagBgOps, DiagTemplateUpdates, DiagPersistFails;
    MESA_J804_SLOT_MAP      EnrolBaseline[MESA_BIO_MAX_SLOTS]; /* identities before BEGIN_ENROL */
    uint32_t                DiagRebringups;
    uint32_t                DiagAssessErr;
    uint32_t                DiagAssessLen;
    uint32_t                DiagRelayErr;
} MESA_J804_BACKEND, *PMESA_J804_BACKEND;

/* Helpers shared by AppleMesaBioJ804.c and AppleMesaBioJ804Keystore.c */
ULONGLONG MesaJ804NowMs(void);
VOID      MesaJ804SleepMs(ULONG Ms);
VOID      MesaJ804WaitStep(ULONG *SpinUs, ULONG SleepMs);
VOID      MesaJ804LogMsg(PMESA_J804_BACKEND B, const char *Msg);
int       MesaJ804MboxSend(PMESA_J804_BACKEND B, mesa_j804_msg_t Msg);
ULONG     MesaJ804PumpMailbox(PMESA_J804_BACKEND B, ULONG MaxMsgs);
int       MesaJ804SbioTransfer(PMESA_J804_BACKEND B, uint16_t Opcode, const uint8_t *TxPayload,
                               size_t TxLen, uint32_t *SbioErrOut, uint8_t *RxBuf,
                               size_t RxCap, size_t *RxLenOut);
int       MesaJ804SbioCallOk(PMESA_J804_BACKEND B, uint16_t Opcode,
                             const uint8_t *Tx, size_t TxLen,
                             uint8_t *Rx, size_t RxCap, size_t *RxLenOut);
int       MesaJ804ScrdCall(PMESA_J804_BACKEND B, const uint8_t *Cmd, size_t CmdLen,
                           uint8_t *RxBuf, size_t RxCap, size_t *RxLenOut, int32_t *StatusOut);

/* Keystore layer (AppleMesaBioJ804Keystore.c). All run at PASSIVE_LEVEL. */
NTSTATUS MesaJ804KsEnsureDir(PMESA_J804_BACKEND B);
int  MesaJ804KsInit(PMESA_J804_BACKEND B);           /* allocations          */
VOID MesaJ804KsRelease(PMESA_J804_BACKEND B);
int  MesaJ804KsSaveXartPrevious(void *Ctx, const mesa_xart_key_t *Key,
                                const uint8_t *Value, size_t Len, uint8_t Why);
VOID MesaJ804KsBringup(PMESA_J804_BACKEND B);        /* keybag + restore     */
int  MesaJ804KsBeginEnrol(PMESA_J804_BACKEND B);     /* context, ACM, BEGIN  */
int  MesaJ804KsPersistEnrolment(PMESA_J804_BACKEND B);
int  MesaJ804KsPersistDeletion(PMESA_J804_BACKEND B);
VOID MesaJ804KsPublishDiag(PMESA_J804_BACKEND B);
int  MesaJ804KsSaveIndex(PMESA_J804_BACKEND B, const mesa_bio_index_t *Index);
int  MesaJ804KsLoadIndex(PMESA_J804_BACKEND B, mesa_bio_index_t *Index);
VOID MesaJ804PruneOrphans(PMESA_J804_BACKEND B, const mesa_bio_index_t *Index);
VOID MesaJ804KsBeforeMatch(PMESA_J804_BACKEND B);
VOID MesaJ804KsAfterMatch(PMESA_J804_BACKEND B);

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

/*
 * Check whether Aura cold-booted SEP since PrepareHardware (e.g., S4 resume).
 * When TRUE, clears hardware-live flags and resets the one-shot EP_SHMEM guard
 * so an in-place re-attach (or fallback PnP restart) re-attaches SEP and
 * re-powers SPI2/Mesa without touching unpowered MMIO.
 */
BOOLEAN
MesaJ804NeedsColdRestart(
    _Inout_ PMESA_J804_BACKEND Backend
    );

/*
 * Re-attach SEP, restore keystore/catacombs, and bring up the Mesa sensor
 * in-place on the existing MMIO/DMA mappings after S4 hibernate or Fast Startup.
 */
int
MesaJ804ColdReattachInPlace(
    _Inout_ PMESA_J804_BACKEND Backend
    );

mesa_bio_backend_t *
mesa_bio_j804_construct(
    _Inout_ PMESA_J804_BACKEND Backend
    );

#endif /* APPLE_MESA_BIO_J804_H */
