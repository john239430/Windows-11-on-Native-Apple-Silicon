/* SPDX-License-Identifier: MIT */
/*
 * SIO-DMA backend for AppleDpAudio (M1-M3 / T6030 external DP/HDMI audio).
 *
 * Ownership note: drivers/AppleSio (NTAS0013) is currently a KMDF shell that
 * returns STATUS_NOT_IMPLEMENTED. Until AppleSio implements full hardware
 * bring-up and a shared channel-broker interface, this backend is the sole
 * owner of the SIO ASC RTKit session and dart-sio SID 0 (leaving shared
 * dart-sio SID 2 / MCA0 untouched).
 */
#include "AppleDpAudio.h"

#include <ntstrsafe.h>
#include <string.h>

#if defined(_M_ARM64)
#include <intrin.h>
#endif

#define DP_SIO_ASC_MBOX_OFFSET   0x8000u
#define DP_SIO_MAX_INFLIGHT      DP_AUDIO_LEAD_PERIODS /* 3: write slot BEFORE issuing it */
#define DP_SIO_CALL_TIMEOUT_MS   500ULL
#define DP_SIO_TERM_TIMEOUT_MS   300ULL

#define DP_PMGR_DEV_DISABLE      (UINT32_C(1) << 10)
#define DP_PMGR_RESET            (UINT32_C(1) << 31)

typedef struct _DP_SIO_PT_CACHE_ENTRY {
    UINT64           Key;
    PVOID            Va;
    PHYSICAL_ADDRESS Pa;
} DP_SIO_PT_CACHE_ENTRY;

/* Keep PT cache inside a module-static table guarded by single SIO instance per device
 * or attached lazily — allocate per-device via helper lookup over Sio->PtPool[]. */
static BOOLEAN DpSioPmgrSetOn(UINT64 PsPa, BOOLEAN PulseReset)
{
    PHYSICAL_ADDRESS PagePa;
    UINT32 Off;
    PUCHAR Map;
    volatile ULONG *Reg;
    ULONG Val, Spin;
    BOOLEAN WasOff;

    if (PsPa == 0ULL)
        return FALSE;

    PagePa.QuadPart = (LONGLONG)(PsPa & ~UINT64_C(0xFFF));
    Off = (UINT32)(PsPa & UINT64_C(0xFFF));
    Map = (PUCHAR)MmMapIoSpaceEx(PagePa, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
    if (Map == NULL)
        return FALSE;

    Reg = (volatile ULONG *)(Map + Off);
    Val = READ_REGISTER_ULONG(Reg);
    WasOff = (((Val >> 4) & 0xFu) != 0xFu);
    if (WasOff) {
        WRITE_REGISTER_ULONG(Reg, (Val & ~0xFu) | 0xFu);
        for (Spin = 0; Spin < 5000u; ++Spin) {
            if (((READ_REGISTER_ULONG(Reg) >> 4) & 0xFu) == 0xFu)
                break;
            KeStallExecutionProcessor(2);
        }
    }
    if (PulseReset && ((READ_REGISTER_ULONG(Reg) >> 4) & 0xFu) == 0xFu) {
        Val = READ_REGISTER_ULONG(Reg);
        WRITE_REGISTER_ULONG(Reg, Val | DP_PMGR_DEV_DISABLE);
        Val = READ_REGISTER_ULONG(Reg);
        WRITE_REGISTER_ULONG(Reg, Val | DP_PMGR_RESET);
        KeStallExecutionProcessor(10);
        Val = READ_REGISTER_ULONG(Reg);
        WRITE_REGISTER_ULONG(Reg, Val & ~DP_PMGR_RESET);
        Val = READ_REGISTER_ULONG(Reg);
        WRITE_REGISTER_ULONG(Reg, Val & ~DP_PMGR_DEV_DISABLE);
    }

    Val = READ_REGISTER_ULONG(Reg);
    MmUnmapIoSpace(Map, 0x1000u);
    return (((Val >> 4) & 0xFu) == 0xFu) ? TRUE : FALSE;
}

static BOOLEAN DpSioAllocContig(ULONG Bytes, DP_AUDIO_CONTIG_ALLOC *Out)
{
    ULONG Aligned;

    if (Out == NULL || Bytes == 0u)
        return FALSE;
    RtlZeroMemory(Out, sizeof(*Out));
    Aligned = (Bytes + DP_AUDIO_DART_PAGE_SIZE - 1u) & ~(DP_AUDIO_DART_PAGE_SIZE - 1u);
    Out->Va = DpAllocAligned16K(Aligned, &Out->RawVa, &Out->Pa);
    if (Out->Va == NULL)
        return FALSE;
    RtlZeroMemory(Out->Va, Aligned);
    Out->Bytes = Aligned;
    return TRUE;
}

static VOID DpSioFreeContig(DP_AUDIO_CONTIG_ALLOC *Alloc)
{
    if (Alloc != NULL && Alloc->RawVa != NULL) {
        MmFreeContiguousMemory(Alloc->RawVa);
        RtlZeroMemory(Alloc, sizeof(*Alloc));
    }
}

/* ---- 3-level 42-bit T8110 DART manager for shared dart-sio SID 0 ONLY ---- */

static VOID DpSioDartFlushSid0(PDP_AUDIO_SIO Sio)
{
    ULONG i;
    UINT32 Sid;

    if (Sio == NULL || Sio->DartVa == NULL)
        return;
    Sid = Sio->Adt.SioDartSid & 0xFFu;
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Sio->DartVa + DART_T8110_TLB_OP),
                         DART_T8110_TLB_OP_FLUSH_SID | Sid);
    for (i = 0; i < 4096u; ++i) {
        if ((READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Sio->DartVa + DART_T8110_TLB_OP)) &
             DART_T8110_TLB_OP_BUSY) == 0u) {
            break;
        }
        KeStallExecutionProcessor(1);
    }
}

static PVOID DpSioDartFindTableVaByPa(PDP_AUDIO_SIO Sio, UINT64 Pa)
{
    ULONG i;
    for (i = 0; i < Sio->PtPoolUsed; ++i) {
        if ((UINT64)Sio->PtPool[i].Pa.QuadPart == Pa)
            return Sio->PtPool[i].Va;
    }
    return NULL;
}

static PVOID DpSioDartEnsureChildTable(PDP_AUDIO_SIO Sio, UINT64 *ParentEntry)
{
    UINT64 Cur = *ParentEntry;
    if ((Cur & NTASI_SIO_DART_PTE_VALID) != 0u) {
        UINT64 ChildPa = (Cur & UINT64_C(0x3ffffffc00)) << 4;
        return DpSioDartFindTableVaByPa(Sio, ChildPa);
    }
    if (Sio->PtPoolUsed >= DP_AUDIO_SIO_MAX_PT_PAGES)
        return NULL;
    if (!DpSioAllocContig(DP_AUDIO_DART_PAGE_SIZE, &Sio->PtPool[Sio->PtPoolUsed]))
        return NULL;
    {
        DP_AUDIO_CONTIG_ALLOC *Tbl = &Sio->PtPool[Sio->PtPoolUsed++];
        KeMemoryBarrier();
        *ParentEntry = ntasi_sio_dart_encode_table_pte((UINT64)Tbl->Pa.QuadPart);
        KeMemoryBarrier();
        return Tbl->Va;
    }
}

static NTSTATUS DpSioDartMapRange(PDP_AUDIO_SIO Sio, UINT64 Iova, UINT64 Pa, UINT64 Size)
{
    UINT64 *L0;
    UINT64 Off;
    UINT64 AlignedSize;

    if (Sio == NULL || Sio->L0Table.Va == NULL || Size == 0ULL)
        return STATUS_INVALID_PARAMETER;
    if ((Iova & (DP_AUDIO_DART_PAGE_SIZE - 1u)) != 0ULL ||
        (Pa & (DP_AUDIO_DART_PAGE_SIZE - 1u)) != 0ULL) {
        return STATUS_INVALID_PARAMETER;
    }

    AlignedSize = (Size + DP_AUDIO_DART_PAGE_SIZE - 1u) & ~(UINT64)(DP_AUDIO_DART_PAGE_SIZE - 1u);
    L0 = (UINT64 *)Sio->L0Table.Va;

    for (Off = 0; Off < AlignedSize; Off += DP_AUDIO_DART_PAGE_SIZE) {
        UINT64 CurIova = Iova + Off;
        UINT64 CurPa = Pa + Off;
        UINT32 l0, l1, l2;
        UINT64 *L1, *L2;

        if (!ntasi_sio_dart_iova_valid(CurIova))
            return STATUS_INVALID_PARAMETER;

        l0 = ntasi_sio_dart_l0_index(CurIova);
        l1 = ntasi_sio_dart_l1_index(CurIova);
        l2 = ntasi_sio_dart_l2_index(CurIova);

        L1 = (UINT64 *)DpSioDartEnsureChildTable(Sio, &L0[l0]);
        if (L1 == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        L2 = (UINT64 *)DpSioDartEnsureChildTable(Sio, &L1[l1]);
        if (L2 == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;

        L2[l2] = ntasi_sio_dart_encode_leaf_pte(CurPa);
    }

    KeMemoryBarrier();
    if (Sio->Booted)
        DpSioDartFlushSid0(Sio);
    return STATUS_SUCCESS;
}

static VOID DpSioDartInstallSid0(PDP_AUDIO_SIO Sio)
{
    UINT32 Sid = Sio->Adt.SioDartSid & 0xFFu;
    UINT32 Ttbr = ntasi_sio_dart_encode_ttbr((UINT64)Sio->L0Table.Pa.QuadPart);
    volatile UCHAR *Base = (volatile UCHAR *)Sio->DartVa;

    /* Program ONLY the SIO SID (SID 0 on T6030). Never touch SID 2 (MCA0).
     * STREAM_ENABLE (0x0c00) is write-1-to-enable per stream bit on dart,t8110. */
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + DART_T8110_TTBR(Sid)), Ttbr);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + DART_T8110_TCR(Sid)),
                         NTASI_SIO_DART_TCR_42BIT_TXEN);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + DART_T8110_STREAM_ENABLE + ((Sid >> 5) * 4u)),
                         UINT32_C(1) << (Sid & 31u));
    KeMemoryBarrier();
    DpSioDartFlushSid0(Sio);
    Sio->DartInstalled = TRUE;
}

static VOID DpSioDartUninstallSid0(PDP_AUDIO_SIO Sio)
{
    UINT32 Sid;
    volatile UCHAR *Base;

    if (Sio == NULL || !Sio->DartInstalled || Sio->DartVa == NULL)
        return;

    Sid = Sio->Adt.SioDartSid & 0xFFu;
    Base = (volatile UCHAR *)Sio->DartVa;

    /* Disable ONLY the SIO SID (SID 0 on T6030), leaving shared dart-sio
     * streams (e.g. SID 2 / MCA0) untouched. STREAM_DISABLE (0x0c20) is
     * write-1-to-disable per stream bit on dart,t8110. */
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + DART_T8110_STREAM_DISABLE + ((Sid >> 5) * 4u)),
                         UINT32_C(1) << (Sid & 31u));
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + DART_T8110_TCR(Sid)), 0u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + DART_T8110_TTBR(Sid)), 0u);
    KeMemoryBarrier();
    DpSioDartFlushSid0(Sio);
    Sio->DartInstalled = FALSE;
}

/* ---- ASC & RTKit callbacks for SIO ---- */

static uint32_t DpSioAscCpuRead32(void *Opaque, uint32_t Offset)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    return READ_REGISTER_ULONG((volatile ULONG *)(Sio->AscVa + Offset));
}

static void DpSioAscCpuWrite32(void *Opaque, uint32_t Offset, uint32_t Value)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Sio->AscVa + Offset), Value);
}

static uint32_t DpSioAscMboxRead32(void *Opaque, uint32_t Offset)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    return READ_REGISTER_ULONG((volatile ULONG *)(Sio->AscVa + DP_SIO_ASC_MBOX_OFFSET + Offset));
}

static uint64_t DpSioAscMboxRead64(void *Opaque, uint32_t Offset)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(Sio->AscVa + DP_SIO_ASC_MBOX_OFFSET + Offset));
}

static void DpSioAscMboxWrite64(void *Opaque, uint32_t Offset, uint64_t Value)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Sio->AscVa + DP_SIO_ASC_MBOX_OFFSET + Offset), Value);
}

static void DpSioAscMboxWritePair(void *Opaque, uint32_t Offset, uint64_t Lo, uint64_t Hi)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    volatile ULONG64 *Base = (volatile ULONG64 *)(Sio->AscVa + DP_SIO_ASC_MBOX_OFFSET + Offset);
    WRITE_REGISTER_ULONG64(Base, Lo);
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG64(Base + 1, Hi);
}

static void DpSioAscService(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(5);
}

static int DpSioRtkitAllocShared(void *Opaque, uint8_t Endpoint, size_t Size,
                                 struct ntasi_rtkit_shared_buffer *Buffer)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    ULONG Aligned;
    UINT64 Iova;

    UNREFERENCED_PARAMETER(Endpoint);

    if (Sio == NULL || Buffer == NULL || Size == 0u ||
        Sio->RtkBufCount >= DP_AUDIO_SIO_MAX_RTK_BUFS) {
        return -1;
    }

    Aligned = (ULONG)((Size + DP_AUDIO_DART_PAGE_SIZE - 1u) & ~(DP_AUDIO_DART_PAGE_SIZE - 1u));
    if (!DpSioAllocContig(Aligned, &Sio->RtkBufs[Sio->RtkBufCount]))
        return -1;

    Iova = Sio->NextRtkIova;
    if (!NT_SUCCESS(DpSioDartMapRange(Sio, Iova,
                                      (UINT64)Sio->RtkBufs[Sio->RtkBufCount].Pa.QuadPart,
                                      Aligned))) {
        DpSioFreeContig(&Sio->RtkBufs[Sio->RtkBufCount]);
        return -1;
    }
    DpSioDartFlushSid0(Sio);

    Buffer->cpu_address = Sio->RtkBufs[Sio->RtkBufCount].Va;
    Buffer->device_address = Iova;
    Buffer->size = Aligned;
    Sio->RtkBufCount++;
    Sio->NextRtkIova += Aligned;
    return 0;
}

static void DpSioRtkitReleaseShared(void *Opaque, uint8_t Endpoint,
                                    struct ntasi_rtkit_shared_buffer *Buffer)
{
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Endpoint);
    if (Buffer != NULL)
        RtlZeroMemory(Buffer, sizeof(*Buffer));
}

static void DpSioRtkitCrashed(void *Opaque, const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    UNREFERENCED_PARAMETER(Crashlog);
    if (Sio != NULL)
        Sio->Crashed = TRUE;
}

static void DpSioRtkitPollIdle(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(10);
}

/* ---- SIO tag & mailbox pump (MboxLock held) ---- */

static LONG DpSioAllocTagLocked(PDP_AUDIO_SIO Sio, BOOLEAN IsAsyncIssue, ULONG PortIndex)
{
    ULONG i, Tag;

    /* Usable tags are 1..15 (tag 0 is reserved). */
    Tag = (Sio->LastTag % (NTASI_SIO_NTAGS - 1u)) + 1u;
    for (i = 0; i < NTASI_SIO_NTAGS - 1u; ++i) {
        if (!Sio->Tags[Tag].InUse) {
            RtlZeroMemory(&Sio->Tags[Tag], sizeof(Sio->Tags[Tag]));
            Sio->Tags[Tag].InUse = TRUE;
            Sio->Tags[Tag].IsAsyncIssue = IsAsyncIssue;
            Sio->Tags[Tag].PortIndex = PortIndex;
            Sio->LastTag = Tag;
            return (LONG)Tag;
        }
        Tag = (Tag % (NTASI_SIO_NTAGS - 1u)) + 1u;
    }
    return -1;
}

static VOID DpSioFreeTagLocked(PDP_AUDIO_SIO Sio, ULONG Tag)
{
    if (Tag > 0u && Tag < NTASI_SIO_NTAGS)
        RtlZeroMemory(&Sio->Tags[Tag], sizeof(Sio->Tags[Tag]));
}

static BOOLEAN DpSioIssueNextLocked(PDP_AUDIO_DEVICE Dev, PDP_AUDIO_PORT Port)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    LONG Tag;
    UINT32 DescIdx;
    UINT64 Msg;
    int rc;

    if (!Port->SioRunning || Port->SioTerminating || Port->SioIssuePending ||
        Port->SioInflight >= DP_SIO_MAX_INFLIGHT) {
        return FALSE;
    }

    Tag = DpSioAllocTagLocked(Sio, TRUE, Port->PortIndex);
    if (Tag < 0)
        return FALSE;

    DescIdx = Port->SioDescBase + (Port->SioNextPeriod % DP_AUDIO_DMA_PERIODS);
    Msg = ntasi_sio_build_issue_msg((UINT8)Port->SioChan, DescIdx, (UINT8)Tag);
    rc = ntasi_rtkit_runtime_send_application(&Sio->Rtkit, NTASI_SIO_RTKIT_EP, Msg);
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        DpSioFreeTagLocked(Sio, (ULONG)Tag);
        return FALSE;
    }
    Port->SioIssuePending = TRUE;
    return TRUE;
}

typedef struct _DP_SIO_COMPLETED_PKT {
    ACXSTREAM Stream;
    ULONG     Packet;
} DP_SIO_COMPLETED_PKT;

static VOID DpSioDrainMailbox(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    DP_SIO_COMPLETED_PKT Done[16];
    ULONG DoneCount = 0u;
    LARGE_INTEGER Qpc;
    ULONG Guard;

    if (!Sio->Booted || Sio->Crashed)
        return;

    Qpc = KeQueryPerformanceCounter(NULL);

    WdfSpinLockAcquire(Sio->MboxLock);
    for (Guard = 0; Guard < 64u; ++Guard) {
        struct ntasi_asc_message AppMsg;
        int rc;

        RtlZeroMemory(&AppMsg, sizeof(AppMsg));
        rc = ntasi_rtkit_runtime_service(&Sio->Rtkit, &AppMsg);
        if (rc == NTASI_RTKIT_RUNTIME_NO_MESSAGE)
            break;
        if (rc < 0) {
            if (rc == NTASI_RTKIT_RUNTIME_ERR_CRASHED)
                Sio->Crashed = TRUE;
            break;
        }
        if (rc != NTASI_RTKIT_RUNTIME_APP_MESSAGE || AppMsg.endpoint != NTASI_SIO_RTKIT_EP)
            continue;

        {
            struct ntasi_sio_msg_fields f;
            ntasi_sio_msg_decode(AppMsg.payload, &f);

            if (f.type == NTASI_SIO_MSG_STARTED ||
                f.type == NTASI_SIO_MSG_ACK ||
                f.type == NTASI_SIO_MSG_NACK) {
                BOOLEAN Ok = (f.type != NTASI_SIO_MSG_NACK);
                if (Ok) Sio->Acks++; else Sio->Nacks++;

                if (f.tag > 0u && f.tag < NTASI_SIO_NTAGS && Sio->Tags[f.tag].InUse) {
                    DP_AUDIO_SIO_TAG *T = &Sio->Tags[f.tag];
                    if (T->IsAsyncIssue) {
                        ULONG pIdx = T->PortIndex;
                        DpSioFreeTagLocked(Sio, f.tag);
                        if (pIdx < DP_AUDIO_MAX_PORTS) {
                            PDP_AUDIO_PORT Port = &Dev->Ports[pIdx];
                            Port->SioIssuePending = FALSE;
                            if (Ok && Port->SioRunning && !Port->SioTerminating) {
                                Port->SioNextPeriod = (Port->SioNextPeriod + 1u) % DP_AUDIO_DMA_PERIODS;
                                Port->SioInflight++;
                                (VOID)DpSioIssueNextLocked(Dev, Port);
                            } else if (!Ok) {
                                Port->DmaErrors++;
                                Port->LastErrorCause = 0x66u;
                            }
                        }
                    } else {
                        T->Acked = Ok;
                        T->ReplyData = f.data;
                        T->Done = TRUE;
                    }
                }
            } else if (f.type == NTASI_SIO_MSG_REPORT) {
                ULONG pIdx;
                Sio->Reports++;
                for (pIdx = 0; pIdx < DP_AUDIO_MAX_PORTS; ++pIdx) {
                    PDP_AUDIO_PORT Port = &Dev->Ports[pIdx];
                    if (Port->Present && Port->SioChan == (ULONG)f.ep && Port->SioRunning) {
                        ULONG Packet = 0u;
                        BOOLEAN PktDone = FALSE;

                        if (Port->SioInflight > 0u)
                            Port->SioInflight--;

                        WdfSpinLockAcquire(Port->HwLock);
                        Port->PeriodsCompleted++;
                        PktDone = DpAudioRenderPeriodLocked(Port, (ULONGLONG)Qpc.QuadPart, &Packet);
                        if (PktDone && Port->ActiveStream != NULL && DoneCount < ARRAYSIZE(Done)) {
                            Done[DoneCount].Stream = Port->ActiveStream;
                            Done[DoneCount].Packet = Packet;
                            WdfObjectReference(Port->ActiveStream);
                            DoneCount++;
                        }
                        WdfSpinLockRelease(Port->HwLock);

                        /* Fill happened BEFORE issuing the next descriptor (race-free). */
                        (VOID)DpSioIssueNextLocked(Dev, Port);
                        break;
                    }
                }
            }
        }
    }
    WdfSpinLockRelease(Sio->MboxLock);

    for (Guard = 0; Guard < DoneCount; ++Guard) {
        (VOID)AcxRtStreamNotifyPacketComplete(Done[Guard].Stream, Done[Guard].Packet,
                                              (ULONGLONG)Qpc.QuadPart);
        WdfObjectDereference(Done[Guard].Stream);
    }
}

/* PASSIVE_LEVEL synchronous SIO call. Caller holds Dev->Sio.CallLock. */
static NTSTATUS DpSioSyncCallLocked(PDP_AUDIO_DEVICE Dev, UINT64 MsgTemplate, UINT32 *OutData)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    LONG Tag;
    UINT64 Msg;
    ULONGLONG DeadlineMs;
    BOOLEAN Done = FALSE;
    BOOLEAN Acked = FALSE;
    UINT32 ReplyData = 0u;
    int rc;

    if (OutData != NULL)
        *OutData = 0u;

    WdfSpinLockAcquire(Sio->MboxLock);
    Tag = DpSioAllocTagLocked(Sio, FALSE, 0u);
    if (Tag < 0) {
        WdfSpinLockRelease(Sio->MboxLock);
        return STATUS_DEVICE_BUSY;
    }
    Msg = (MsgTemplate & ~(UINT64_C(0x3f) << 8)) | ((UINT64)(Tag & 0x3f) << 8);
    rc = ntasi_rtkit_runtime_send_application(&Sio->Rtkit, NTASI_SIO_RTKIT_EP, Msg);
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        DpSioFreeTagLocked(Sio, (ULONG)Tag);
        WdfSpinLockRelease(Sio->MboxLock);
        return STATUS_IO_DEVICE_ERROR;
    }
    WdfSpinLockRelease(Sio->MboxLock);

    DeadlineMs = (KeQueryInterruptTime() / 10000ULL) + DP_SIO_CALL_TIMEOUT_MS;
    for (;;) {
        DpSioDrainMailbox(Dev);

        WdfSpinLockAcquire(Sio->MboxLock);
        if (Sio->Tags[Tag].Done) {
            Done = TRUE;
            Acked = Sio->Tags[Tag].Acked;
            ReplyData = Sio->Tags[Tag].ReplyData;
            DpSioFreeTagLocked(Sio, (ULONG)Tag);
        }
        WdfSpinLockRelease(Sio->MboxLock);

        if (Done)
            break;
        if (Sio->Crashed || (KeQueryInterruptTime() / 10000ULL) >= DeadlineMs) {
            WdfSpinLockAcquire(Sio->MboxLock);
            DpSioFreeTagLocked(Sio, (ULONG)Tag);
            WdfSpinLockRelease(Sio->MboxLock);
            return STATUS_IO_TIMEOUT;
        }
        KeStallExecutionProcessor(50);
    }

    if (OutData != NULL)
        *OutData = ReplyData;
    return Acked ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

/* ---- High-resolution 1 ms timer (active streams only) + optional ACPI IRQ ---- */

static VOID DpSioTimerCallback(_In_ PEX_TIMER Timer, _In_opt_ PVOID Context)
{
    PDP_AUDIO_DEVICE Dev = (PDP_AUDIO_DEVICE)Context;
    UNREFERENCED_PARAMETER(Timer);
    if (Dev != NULL && InterlockedCompareExchange(&Dev->Sio.ActiveStreams, 0, 0) > 0)
        DpSioDrainMailbox(Dev);
}

static BOOLEAN DpSioEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDP_AUDIO_DEVICE Dev = DpAudioGetContext(WdfInterruptGetDevice(Interrupt));
    UNREFERENCED_PARAMETER(MessageID);

    if (Dev == NULL || !Dev->Sio.Booted || Dev->Sio.AscVa == NULL)
        return FALSE;

    if ((DpSioAscMboxRead32(&Dev->Sio, NTASI_ASC_MBOX_I2A_CONTROL) &
         NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u) {
        return FALSE;
    }

    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID DpSioEvtInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    PDP_AUDIO_DEVICE Dev = DpAudioGetContext(WdfInterruptGetDevice(Interrupt));
    UNREFERENCED_PARAMETER(AssociatedObject);
    if (Dev != NULL)
        DpSioDrainMailbox(Dev);
}

static VOID DpSioUpdateTimerState(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    LONG Active;

    if (Sio->PollTimer == NULL)
        return;

    Active = InterlockedCompareExchange(&Sio->ActiveStreams, 0, 0);
    if (Active > 0 && !Sio->TimerRunning) {
        EXT_SET_PARAMETERS Params;
        ExInitializeSetTimerParameters(&Params);
        /* 1 ms due time, 1 ms period; zero wakeups when Active == 0. */
        ExSetTimer(Sio->PollTimer, -10000LL, 10000LL, &Params);
        Sio->TimerRunning = TRUE;
    } else if (Active <= 0 && Sio->TimerRunning) {
        ExCancelTimer(Sio->PollTimer, NULL);
        Sio->TimerRunning = FALSE;
    }
}

/* ---- Live Aura EL2 ADT read ---- */

static BOOLEAN DpSioReadLiveAdt(APPLE_ADT_SIO_DPAUDIO_INFO *Out)
{
    PHYSICAL_ADDRESS AdtPa;
    const uint8_t *Probe;
    uint32_t ChipId = 0u;
    uint32_t FullSize;
    const uint8_t *Full;
    int Ok = 0;

#if defined(_M_ARM64)
    {
        uint64_t Mmfr0 = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0));
        AdtPa.QuadPart = (LONGLONG)AppleAdtAuraEl2PaFromMmfr0(Mmfr0);
    }
#else
    AdtPa.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;
#endif

    Probe = (const uint8_t *)MmMapIoSpaceEx(AdtPa, APPLE_ADT_PROBE_BYTES, PAGE_READONLY);
    if (Probe != NULL) {
        ChipId = AppleAdtDetectChipId(Probe, APPLE_ADT_PROBE_BYTES);
        MmUnmapIoSpace((PVOID)Probe, APPLE_ADT_PROBE_BYTES);
    }
    if (ChipId == 0u)
        return FALSE;

    FullSize = AppleAdtMapBytesForChip(ChipId);
    Full = (const uint8_t *)MmMapIoSpaceEx(AdtPa, FullSize, PAGE_READONLY);
    if (Full == NULL)
        return FALSE;

    Ok = AppleAdtQuerySioDpAudio(Full, FullSize, Out);
    MmUnmapIoSpace((PVOID)Full, FullSize);
    return (Ok != 0) ? TRUE : FALSE;
}

/* ---- SIO coprocessor boot sequence ---- */

static NTSTATUS DpSioStageAndMapTables(PDP_AUDIO_SIO Sio, enum ntasi_sio_fw_layout Layout,
                                       UINT64 IovaBase)
{
    struct ntasi_sio_adt_blobs Blobs;
    struct ntasi_sio_staged_fwdata Probe;
    int rc;
    ULONG i;

    RtlZeroMemory(&Blobs, sizeof(Blobs));
    Blobs.tunables        = Sio->Adt.Tunables;
    Blobs.tunables_len    = Sio->Adt.TunablesLen;
    Blobs.map_range       = Sio->Adt.MapRange;
    Blobs.map_range_len   = Sio->Adt.MapRangeLen;
    Blobs.dmashim         = Sio->Adt.Dmashim;
    Blobs.dmashim_len     = Sio->Adt.DmashimLen;
    Blobs.device_type     = Sio->Adt.DeviceType;
    Blobs.device_type_len = Sio->Adt.DeviceTypeLen;

    rc = ntasi_sio_build_fwdata(Layout, IovaBase, &Blobs, NULL, 0u, &Probe);
    if (rc != NTASI_SIO_OK || Probe.total_buf_bytes == 0u ||
        Probe.total_buf_bytes > 512u * 1024u) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (Sio->FwStage.Va == NULL || Sio->FwStage.Bytes < (ULONG)Probe.total_buf_bytes) {
        DpSioFreeContig(&Sio->FwStage);
        if (!DpSioAllocContig((ULONG)Probe.total_buf_bytes, &Sio->FwStage))
            return STATUS_INSUFFICIENT_RESOURCES;
    }

    rc = ntasi_sio_build_fwdata(Layout, IovaBase, &Blobs,
                                (uint8_t *)Sio->FwStage.Va, Sio->FwStage.Bytes,
                                &Sio->StagedFw);
    if (rc != NTASI_SIO_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    for (i = 0; i < Sio->StagedFw.num_regions; ++i) {
        const struct ntasi_sio_staged_region *Reg = &Sio->StagedFw.regions[i];
        NTSTATUS St = DpSioDartMapRange(
            Sio, Reg->iova,
            (UINT64)Sio->FwStage.Pa.QuadPart + (UINT64)Reg->buf_offset,
            Reg->size);
        if (!NT_SUCCESS(St))
            return St;
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static NTSTATUS DpSioBootCoproc(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    struct ntasi_asc_ops AscOps;
    struct ntasi_rtkit_runtime_ops RtkOps;
    NTSTATUS Status;
    UINT32 Proto = 0u;
    enum ntasi_sio_fw_layout InitialLayout;
    UINT64 IovaBase = NTASI_SIO_IOVA_BASE_DEFAULT;
    ULONG i;
    int rc;

    if (Sio->Booted)
        return STATUS_SUCCESS;

    /* 1. Power SIO + SIO_CPU + SPI_P + UART_P + AUDIO_P BEFORE starting SIO / key 0x23. */
    Sio->BootStage = 1u;
    for (i = 0; i < Sio->Adt.SioPmgrPsCount; ++i) {
        if (!DpSioPmgrSetOn(Sio->Adt.SioPmgrPsPas[i], FALSE)) {
            Sio->BootStatus = (ULONG)STATUS_DEVICE_POWER_FAILURE;
            return STATUS_DEVICE_POWER_FAILURE;
        }
    }

    /* 2. Allocate 42-bit 3-level DART L0 root & map firmware segments + shmem + fw tables. */
    Sio->BootStage = 2u;
    if (Sio->L0Table.Va == NULL && !DpSioAllocContig(DP_AUDIO_DART_PAGE_SIZE, &Sio->L0Table)) {
        Sio->BootStatus = (ULONG)STATUS_INSUFFICIENT_RESOURCES;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (Sio->Shmem.Va == NULL && !DpSioAllocContig(DP_AUDIO_DART_PAGE_SIZE, &Sio->Shmem)) {
        Sio->BootStatus = (ULONG)STATUS_INSUFFICIENT_RESOURCES;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Sio->NextRtkIova = DP_AUDIO_SIO_RTKIT_IOVA_BASE;

    for (i = 0; i < Sio->Adt.SegmentCount; ++i) {
        Status = DpSioDartMapRange(Sio, Sio->Adt.Segments[i].Remap,
                                   Sio->Adt.Segments[i].Phys,
                                   Sio->Adt.Segments[i].Size);
        if (!NT_SUCCESS(Status)) {
            Sio->BootStatus = (ULONG)Status;
            return Status;
        }
    }
    Status = DpSioDartMapRange(Sio, DP_AUDIO_SIO_SHMEM_IOVA,
                               (UINT64)Sio->Shmem.Pa.QuadPart,
                               DP_AUDIO_DART_PAGE_SIZE);
    if (!NT_SUCCESS(Status)) {
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }

    InitialLayout = (Sio->Adt.ChipId == 0x6030u || Sio->Adt.ChipId == 0x6031u ||
                     Sio->Adt.ChipId == 0x6032u)
                        ? NTASI_SIO_LAYOUT_T6030_V10
                        : NTASI_SIO_LAYOUT_V9;
    Status = DpSioStageAndMapTables(Sio, InitialLayout, IovaBase);
    if (!NT_SUCCESS(Status)) {
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }

    /* 3. Install dart-sio SID 0 (leaving SID 2 / MCA0 completely untouched). */
    Sio->BootStage = 3u;
    DpSioDartInstallSid0(Sio);

    /* 4. Boot SIO via RTKit. */
    Sio->BootStage = 4u;
    RtlZeroMemory(&AscOps, sizeof(AscOps));
    AscOps.cpu_read32         = DpSioAscCpuRead32;
    AscOps.cpu_write32        = DpSioAscCpuWrite32;
    AscOps.mailbox_read32     = DpSioAscMboxRead32;
    AscOps.mailbox_read64     = DpSioAscMboxRead64;
    AscOps.mailbox_write64    = DpSioAscMboxWrite64;
    AscOps.mailbox_write_pair = DpSioAscMboxWritePair;
    AscOps.service            = DpSioAscService;

    rc = ntasi_asc_init_variant(&Sio->Asc, &AscOps, &ntasi_asc_hw_v4, Sio, 200000u);
    if (rc != 0) {
        Sio->BootStatus = (ULONG)rc;
        return STATUS_UNSUCCESSFUL;
    }

    RtlZeroMemory(&RtkOps, sizeof(RtkOps));
    RtkOps.allocate_shared = DpSioRtkitAllocShared;
    RtkOps.release_shared  = DpSioRtkitReleaseShared;
    RtkOps.crashed         = DpSioRtkitCrashed;
    RtkOps.poll_idle       = DpSioRtkitPollIdle;

    rc = ntasi_rtkit_runtime_init(&Sio->Rtkit, &Sio->Asc, &RtkOps, Sio, 200000u);
    if (rc != 0) {
        Sio->BootStatus = (ULONG)rc;
        return STATUS_UNSUCCESSFUL;
    }
    Sio->Rtkit.boot_mode =
        ((DpSioAscCpuRead32(Sio, NTASI_ASC_CPU_CONTROL) & NTASI_ASC_CPU_CONTROL_START) != 0u)
            ? NTASI_RTKIT_BOOT_MODE_WAKE
            : NTASI_RTKIT_BOOT_MODE_COLD;
    Sio->Rtkit.cpu_start_exclusive = true;
    Sio->Rtkit.compat_flags = NTASI_RTKIT_COMPAT_LINUX_DCP_T8142 | NTASI_RTKIT_COMPAT_COREANALYTICS;

    rc = ntasi_rtkit_runtime_boot(&Sio->Rtkit);
    Sio->CpuStatus = DpSioAscCpuRead32(Sio, NTASI_ASC_CPU_STATUS);
    Sio->DartError = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Sio->DartVa + DART_T8110_ERROR));
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        Sio->BootStatus = ((ULONG)Sio->Rtkit.boot_step << 16) | ((ULONG)(-rc) & 0xFFFFu);
        return STATUS_IO_DEVICE_ERROR;
    }

    /* 5. Start RTKit endpoint 0x20 (EP_SIO). */
    Sio->BootStage = 5u;
    rc = ntasi_rtkit_runtime_start_endpoint(&Sio->Rtkit, NTASI_SIO_RTKIT_EP);
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        Sio->BootStatus = (ULONG)(-rc);
        return STATUS_IO_DEVICE_ERROR;
    }

    /* Mark booted so DpSioDrainMailbox can process EP 0x20 replies during SETUP. */
    Sio->Booted = TRUE;

    /* 6. Send MSG_START -> expect MSG_STARTED carrying protocol version (10 on T6030). */
    Sio->BootStage = 6u;
    WdfWaitLockAcquire(Sio->CallLock, NULL);
    Status = DpSioSyncCallLocked(Dev, ntasi_sio_build_start_msg(0u), &Proto);
    if (!NT_SUCCESS(Status)) {
        WdfWaitLockRelease(Sio->CallLock);
        Sio->Booted = FALSE;
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }
    Sio->ProtoVersion = Proto;

    /* Re-stage tables if firmware reported a different protocol than initial guess. */
    if (Proto >= 10u && InitialLayout == NTASI_SIO_LAYOUT_V9) {
        Status = DpSioStageAndMapTables(Sio, NTASI_SIO_LAYOUT_T6030_V10, IovaBase);
    } else if (Proto < 10u && InitialLayout != NTASI_SIO_LAYOUT_V9) {
        Status = DpSioStageAndMapTables(Sio, NTASI_SIO_LAYOUT_V9, IovaBase);
    }
    if (!NT_SUCCESS(Status)) {
        WdfWaitLockRelease(Sio->CallLock);
        Sio->Booted = FALSE;
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }

    /* 7. Send all staged firmware boot parameters (MSG_SETUP). */
    Sio->BootStage = 7u;
    Sio->ParamsSent = 0u;
    for (i = 0; i < Sio->StagedFw.num_params; ++i) {
        const struct ntasi_sio_fwparam *P = &Sio->StagedFw.params[i];
        Status = DpSioSyncCallLocked(Dev, ntasi_sio_build_setup_param_msg(P->key, P->value, 0u), NULL);
        if (!NT_SUCCESS(Status)) {
            WdfWaitLockRelease(Sio->CallLock);
            Sio->Booted = FALSE;
            Sio->BootStatus = (P->key << 16) | ((ULONG)Status & 0xFFFFu);
            return Status;
        }
        Sio->ParamsSent++;
    }

    /* 8. Register 4 KiB shared memory (param=1 addr>>12, param=2 size). */
    Sio->BootStage = 8u;
    Status = DpSioSyncCallLocked(Dev, ntasi_sio_build_shmem_addr_msg(DP_AUDIO_SIO_SHMEM_IOVA, 0u), NULL);
    if (NT_SUCCESS(Status)) {
        Status = DpSioSyncCallLocked(Dev, ntasi_sio_build_shmem_size_msg(NTASI_SIO_SHMEM_SIZE, 0u), NULL);
    }
    WdfWaitLockRelease(Sio->CallLock);

    Sio->DartError = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Sio->DartVa + DART_T8110_ERROR));
    if (!NT_SUCCESS(Status)) {
        Sio->Booted = FALSE;
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }

    Sio->BootStage = 10u;
    Sio->BootStatus = 0u;
    return STATUS_SUCCESS;
}

/* ---- Public SIO-DMA backend lifecycle & streaming hooks ---- */

VOID DpSioPublishTelemetry(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    const struct { PCWSTR Name; ULONG Value; } Values[] = {
        { L"SioBackend",     (Dev->Backend == DP_AUDIO_BACKEND_SIO) ? 1u : 0u },
        { L"SioBooted",      Sio->Booted ? 1u : 0u },
        { L"SioCrashed",     Sio->Crashed ? 1u : 0u },
        { L"SioBootStage",   Sio->BootStage },
        { L"SioBootStatus",  Sio->BootStatus },
        { L"SioProtoVersion",Sio->ProtoVersion },
        { L"SioParamsSent",  Sio->ParamsSent },
        { L"SioAcks",        Sio->Acks },
        { L"SioNacks",       Sio->Nacks },
        { L"SioReports",     Sio->Reports },
        { L"SioDartError",   Sio->DartError },
        { L"SioCpuStatus",   Sio->CpuStatus },
    };
    WDFKEY Key = NULL;
    ULONG i;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL ||
        !NT_SUCCESS(WdfDeviceOpenRegistryKey(Dev->WdfDevice, PLUGPLAY_REGKEY_DEVICE,
                                             KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        return;
    }
    for (i = 0; i < ARRAYSIZE(Values); ++i) {
        UNICODE_STRING Name;
        RtlInitUnicodeString(&Name, Values[i].Name);
        (VOID)WdfRegistryAssignULong(Key, &Name, Values[i].Value);
    }
    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        DECLARE_UNICODE_STRING_SIZE(Name, 32);
        if (!Dev->Ports[i].Present && i >= 2u)
            continue;
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Port%uSioChan", i)))
            (VOID)WdfRegistryAssignULong(Key, &Name, Dev->Ports[i].SioChan);
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Port%uSioCfg", i)))
            (VOID)WdfRegistryAssignULong(Key, &Name, Dev->Ports[i].SioConfigured ? 1u : 0u);
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Port%uSioCfgSt", i)))
            (VOID)WdfRegistryAssignULong(Key, &Name, Dev->Ports[i].SioCfgStatus);
    }
    WdfRegistryClose(Key);
}

NTSTATUS DpSioPrepareHardware(PDP_AUDIO_DEVICE Dev, WDFCMRESLIST ResourcesRaw,
                              WDFCMRESLIST ResourcesTranslated)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    PHYSICAL_ADDRESS Pa;
    WDF_OBJECT_ATTRIBUTES Attrs;
    ULONG Count = (ResourcesTranslated != NULL) ? WdfCmResourceListGetCount(ResourcesTranslated) : 0u;
    ULONG IrqSeen = 0u;
    ULONG i;
    NTSTATUS Status;

    if (!DpSioReadLiveAdt(&Sio->Adt))
        return STATUS_NOT_SUPPORTED;

    WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
    Attrs.ParentObject = Dev->WdfDevice;
    Status = WdfWaitLockCreate(&Attrs, &Sio->CallLock);
    if (!NT_SUCCESS(Status))
        return Status;

    WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
    Attrs.ParentObject = Dev->WdfDevice;
    Status = WdfSpinLockCreate(&Attrs, &Sio->MboxLock);
    if (!NT_SUCCESS(Status))
        return Status;

    Pa.QuadPart = (LONGLONG)Sio->Adt.SioAscPa;
    Sio->AscLen = (SIZE_T)Sio->Adt.SioAscSize;
    Sio->AscVa = (PUCHAR)MmMapIoSpaceEx(Pa, Sio->AscLen, PAGE_READWRITE | PAGE_NOCACHE);
    if (Sio->AscVa == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Pa.QuadPart = (LONGLONG)Sio->Adt.SioDartPa;
    Sio->DartLen = (SIZE_T)Sio->Adt.SioDartSize;
    Sio->DartVa = (volatile UINT32 *)MmMapIoSpaceEx(Pa, Sio->DartLen, PAGE_READWRITE | PAGE_NOCACHE);
    if (Sio->DartVa == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    /* Bind optional ACPI recv-not-empty IRQ (4th IRQ in /arm-io/sio interrupts, index 3). */
    for (i = 0; i < Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (Desc != NULL && Desc->Type == CmResourceTypeInterrupt) {
            if (IrqSeen == 3u) {
                WDF_INTERRUPT_CONFIG IntCfg;
                WDF_INTERRUPT_CONFIG_INIT(&IntCfg, DpSioEvtInterruptIsr, DpSioEvtInterruptDpc);
                IntCfg.InterruptRaw = WdfCmResourceListGetDescriptor(ResourcesRaw, i);
                IntCfg.InterruptTranslated = Desc;
                WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
                (VOID)WdfInterruptCreate(Dev->WdfDevice, &IntCfg, &Attrs, &Sio->Interrupt);
            }
            IrqSeen++;
        }
    }

    Sio->PollTimer = ExAllocateTimer(DpSioTimerCallback, Dev, EX_TIMER_HIGH_RESOLUTION);

    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        if (Sio->Adt.Ports[i].Valid) {
            PDP_AUDIO_PORT Port = &Dev->Ports[i];
            Port->Present     = TRUE;
            Port->SioChan     = Sio->Adt.Ports[i].DmaChan;
            Port->SioDescBase = i * DP_AUDIO_SIO_DESC_STRIDE;
        }
    }

    Sio->Initialized = TRUE;
    Dev->Backend = DP_AUDIO_BACKEND_SIO;
    DpSioPublishTelemetry(Dev);
    return STATUS_SUCCESS;
}

VOID DpSioReleaseHardware(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    ULONG i;

    /* 1. Terminate any active SIO audio channels while timer/ASC/DART are still live. */
    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        if (Dev->Ports[i].SioRunning)
            DpSioStopPortDma(&Dev->Ports[i]);
    }

    /* 2. Synchronously delete the poll timer so no DPC touches ASC/DART during teardown. */
    if (Sio->PollTimer != NULL) {
        ExDeleteTimer(Sio->PollTimer, TRUE, TRUE, NULL);
        Sio->PollTimer = NULL;
        Sio->TimerRunning = FALSE;
    }

    /* 3. Quiesce and halt the SIO ASC coprocessor BEFORE disabling DART or freeing
     *    page tables / DMA buffers so a still-running SIO cannot DMA through freed tables. */
    if (Sio->AscVa != NULL) {
        if (Sio->Booted && !Sio->Crashed) {
            (VOID)ntasi_rtkit_runtime_sleep_drain_application(&Sio->Rtkit);
        }
        {
            ULONG Ctrl = DpSioAscCpuRead32(Sio, NTASI_ASC_CPU_CONTROL);
            if ((Ctrl & NTASI_ASC_CPU_CONTROL_START) != 0u) {
                DpSioAscCpuWrite32(Sio, NTASI_ASC_CPU_CONTROL,
                                   Ctrl & ~NTASI_ASC_CPU_CONTROL_START);
                KeMemoryBarrier();
            }
        }
    }

    /* 4. Disable SIO-DART translation on ONLY the SIO SID and flush its TLB
     *    before unmapping MMIO or freeing L0Table / PtPool / firmware / shmem. */
    DpSioDartUninstallSid0(Sio);

    Sio->Booted = FALSE;
    Sio->Initialized = FALSE;

    if (Sio->AscVa != NULL) {
        MmUnmapIoSpace(Sio->AscVa, Sio->AscLen);
        Sio->AscVa = NULL;
    }
    if (Sio->DartVa != NULL) {
        MmUnmapIoSpace((PVOID)Sio->DartVa, Sio->DartLen);
        Sio->DartVa = NULL;
    }

    DpSioFreeContig(&Sio->FwStage);
    DpSioFreeContig(&Sio->Shmem);
    for (i = 0; i < Sio->RtkBufCount && i < DP_AUDIO_SIO_MAX_RTK_BUFS; ++i)
        DpSioFreeContig(&Sio->RtkBufs[i]);
    Sio->RtkBufCount = 0u;
    for (i = 0; i < Sio->PtPoolUsed && i < DP_AUDIO_SIO_MAX_PT_PAGES; ++i)
        DpSioFreeContig(&Sio->PtPool[i]);
    Sio->PtPoolUsed = 0u;
    DpSioFreeContig(&Sio->L0Table);
    Sio->Interrupt = NULL;
}

NTSTATUS DpSioD0Entry(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    ULONG i;

    /* Detect cold power loss (S4 hibernate): re-boot SIO & re-configure channels. */
    if (Sio->Booted && Sio->AscVa != NULL &&
        (DpSioAscCpuRead32(Sio, NTASI_ASC_CPU_CONTROL) & NTASI_ASC_CPU_CONTROL_START) == 0u) {
        Sio->Booted = FALSE;
        Sio->Crashed = FALSE;
        Sio->DartInstalled = FALSE;
        for (i = 0; i < Sio->RtkBufCount && i < DP_AUDIO_SIO_MAX_RTK_BUFS; ++i)
            DpSioFreeContig(&Sio->RtkBufs[i]);
        Sio->RtkBufCount = 0u;
        for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
            Dev->Ports[i].SioConfigured = FALSE;
            Dev->Ports[i].SioDpaPowered = FALSE;
            Dev->Ports[i].Powered = FALSE;
        }
    }

    (VOID)DpSioBootCoproc(Dev);
    DpSioPublishTelemetry(Dev);
    return STATUS_SUCCESS;
}

VOID DpSioD0Exit(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    if (Sio->PollTimer != NULL && Sio->TimerRunning) {
        ExCancelTimer(Sio->PollTimer, NULL);
        Sio->TimerRunning = FALSE;
    }
}

NTSTATUS DpSioMapPortRing(PDP_AUDIO_PORT Port)
{
    PDP_AUDIO_SIO Sio = &Port->Device->Sio;
    UINT64 RingIova = DP_AUDIO_SIO_PORT_RING_IOVA(Port->PortIndex);
    NTSTATUS Status;

    if (!Sio->Initialized || Sio->L0Table.Va == NULL || !Port->Ring.Mapped)
        return STATUS_DEVICE_NOT_READY;

    Status = DpSioDartMapRange(Sio, RingIova,
                               (UINT64)Port->Ring.RingPa.QuadPart,
                               Port->Ring.RingBytes);
    if (!NT_SUCCESS(Status))
        return Status;
    DpSioDartFlushSid0(Sio);
    Port->Ring.IovaBase = RingIova;
    return STATUS_SUCCESS;
}

static NTSTATUS DpSioEnsureDpaPowered(PDP_AUDIO_PORT Port)
{
    const APPLE_ADT_SIO_DP_PORT *AdtPort = &Port->Device->Sio.Adt.Ports[Port->PortIndex];
    ULONG i;

    for (i = 0; i < AdtPort->PmgrPsCount; ++i) {
        BOOLEAN IsLeaf = (i + 1u == AdtPort->PmgrPsCount);
        if (!DpSioPmgrSetOn(AdtPort->PmgrPsPas[i], IsLeaf && !Port->SioDpaPowered))
            return STATUS_DEVICE_POWER_FAILURE;
    }
    Port->SioDpaPowered = TRUE;
    Port->Powered = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS DpSioPowerUpPort(PDP_AUDIO_PORT Port)
{
    PDP_AUDIO_DEVICE Dev = Port->Device;
    NTSTATUS Status;

    if (!Dev->Sio.Booted) {
        Status = DpSioBootCoproc(Dev);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    return DpSioEnsureDpaPowered(Port);
}

NTSTATUS DpSioStartPortDma(PDP_AUDIO_PORT Port)
{
    PDP_AUDIO_DEVICE Dev = Port->Device;
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    NTSTATUS Status;
    ULONG i;

    if (!Sio->Booted) {
        Status = DpSioBootCoproc(Dev);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    if (Sio->Crashed || Sio->Shmem.Va == NULL)
        return STATUS_DEVICE_HARDWARE_ERROR;

    Status = DpSioEnsureDpaPowered(Port);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = DpSioMapPortRing(Port);
    if (!NT_SUCCESS(Status))
        return Status;

    /* Configure SIO channel once (Linux apple-sio.c: datashape=2 (32-bit), fifo/thr/limit=0x800). */
    if (!Port->SioConfigured) {
        struct ntasi_sio_shmem_chan_config *CfgShmem =
            (struct ntasi_sio_shmem_chan_config *)Sio->Shmem.Va;

        WdfWaitLockAcquire(Sio->CallLock, NULL);
        ntasi_sio_fill_chan_config(CfgShmem, NTASI_SIO_DATASHAPE_4B,
                                   0x800u, 0x800u, 0x800u);
        KeMemoryBarrier();
        Status = DpSioSyncCallLocked(Dev, ntasi_sio_build_configure_msg((UINT8)Port->SioChan, 0u), NULL);
        WdfWaitLockRelease(Sio->CallLock);
        Port->SioCfgStatus = (ULONG)Status;
        if (!NT_SUCCESS(Status)) {
            DpSioPublishTelemetry(Dev);
            return Status;
        }
        Port->SioConfigured = TRUE;
    }

    /* Populate cyclic descriptors in shmem+56 at this port's disjoint slot slice. */
    {
        struct ntasi_sio_coproc_desc *Descs =
            (struct ntasi_sio_coproc_desc *)((PUCHAR)Sio->Shmem.Va + NTASI_SIO_SHMEM_DESC_OFFSET);
        for (i = 0; i < DP_AUDIO_DMA_PERIODS; ++i) {
            ntasi_sio_fill_coproc_desc(
                &Descs[Port->SioDescBase + i],
                Port->Ring.IovaBase + (UINT64)i * Port->PeriodBytes,
                Port->PeriodBytes);
        }
        KeMemoryBarrier();
    }

    WdfSpinLockAcquire(Sio->MboxLock);
    Port->SioRunning      = TRUE;
    Port->SioTerminating  = FALSE;
    Port->SioIssuePending = FALSE;
    Port->SioNextPeriod   = 0u;
    Port->SioInflight     = 0u;
    (VOID)DpSioIssueNextLocked(Dev, Port);
    WdfSpinLockRelease(Sio->MboxLock);

    InterlockedIncrement(&Sio->ActiveStreams);
    DpSioUpdateTimerState(Dev);

    /* Pump briefly so the initial 3 descriptors are ACKed & queued before link START. */
    for (i = 0; i < 40u; ++i) {
        DpSioDrainMailbox(Dev);
        if (Port->SioInflight >= DP_SIO_MAX_INFLIGHT)
            break;
        KeStallExecutionProcessor(50);
    }

    DpSioPublishTelemetry(Dev);
    return STATUS_SUCCESS;
}

VOID DpSioStopPortDma(PDP_AUDIO_PORT Port)
{
    PDP_AUDIO_DEVICE Dev = Port->Device;
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    ULONGLONG DeadlineMs;

    if (!Port->SioRunning)
        return;

    WdfSpinLockAcquire(Sio->MboxLock);
    Port->SioTerminating = TRUE;
    WdfSpinLockRelease(Sio->MboxLock);

    if (Sio->Booted && !Sio->Crashed) {
        WdfWaitLockAcquire(Sio->CallLock, NULL);
        (VOID)DpSioSyncCallLocked(Dev, ntasi_sio_build_terminate_msg((UINT8)Port->SioChan, 0u), NULL);
        WdfWaitLockRelease(Sio->CallLock);

        DeadlineMs = (KeQueryInterruptTime() / 10000ULL) + DP_SIO_TERM_TIMEOUT_MS;
        while ((Port->SioInflight > 0u || Port->SioIssuePending) &&
               !Sio->Crashed && (KeQueryInterruptTime() / 10000ULL) < DeadlineMs) {
            DpSioDrainMailbox(Dev);
            KeStallExecutionProcessor(100);
        }
    }

    WdfSpinLockAcquire(Sio->MboxLock);
    Port->SioRunning      = FALSE;
    Port->SioTerminating  = FALSE;
    Port->SioIssuePending = FALSE;
    Port->SioInflight     = 0u;
    WdfSpinLockRelease(Sio->MboxLock);

    if (InterlockedDecrement(&Sio->ActiveStreams) < 0)
        InterlockedExchange(&Sio->ActiveStreams, 0);
    DpSioUpdateTimerState(Dev);
    DpSioPublishTelemetry(Dev);
}
