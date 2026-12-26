/* SPDX-License-Identifier: MIT */
#include <initguid.h>

#include "AppleDpAudio.h"

#ifndef CDECL
#define CDECL
#endif
#ifndef BOOL
typedef int BOOL;
#endif
#ifndef FLOAT
typedef float FLOAT;
#endif
typedef unsigned long DWORD;
typedef unsigned short WORD;
typedef unsigned char BYTE;
#ifndef WINAPI
#define WINAPI __stdcall
#endif
#ifndef CALLBACK
#define CALLBACK __stdcall
#endif
#ifndef APIENTRY
#define APIENTRY WINAPI
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif
typedef struct tagRECT { LONG left; LONG top; LONG right; LONG bottom; } RECT;
typedef struct tagSIZE { LONG cx; LONG cy; } SIZE;
typedef struct tagPOINT { LONG x; LONG y; } POINT;
typedef DWORD COLORREF;
typedef unsigned int UINT;
typedef int INT;
#ifndef NEAR
#define NEAR
#endif
#ifndef FAR
#define FAR
#endif
typedef struct tagBITMAPINFOHEADER {
    DWORD biSize;
    LONG  biWidth;
    LONG  biHeight;
    WORD  biPlanes;
    WORD  biBitCount;
    DWORD biCompression;
    DWORD biSizeImage;
    LONG  biXPelsPerMeter;
    LONG  biYPelsPerMeter;
    DWORD biClrUsed;
    DWORD biClrImportant;
} BITMAPINFOHEADER;

#include <ks.h>
#include <mmreg.h>
#include <ksmedia.h>

/* {7c4a9101-2d8e-4f12-9a3b-1c8d7e6f5a01} -- Display Audio 1 (dcpext0) */
DEFINE_GUID(GUID_APPLE_DP_AUDIO_PORT0, 0x7c4a9101, 0x2d8e, 0x4f12, 0x9a, 0x3b,
            0x1c, 0x8d, 0x7e, 0x6f, 0x5a, 0x01);

/* {7c4a9102-2d8e-4f12-9a3b-1c8d7e6f5a02} -- Display Audio 2 (dcpext1) */
DEFINE_GUID(GUID_APPLE_DP_AUDIO_PORT1, 0x7c4a9102, 0x2d8e, 0x4f12, 0x9a, 0x3b,
            0x1c, 0x8d, 0x7e, 0x6f, 0x5a, 0x02);

/* {7c4a9103-2d8e-4f12-9a3b-1c8d7e6f5a03} -- Display Audio 3 (dcpext2) */
DEFINE_GUID(GUID_APPLE_DP_AUDIO_PORT2, 0x7c4a9103, 0x2d8e, 0x4f12, 0x9a, 0x3b,
            0x1c, 0x8d, 0x7e, 0x6f, 0x5a, 0x03);

/* {7c4a9104-2d8e-4f12-9a3b-1c8d7e6f5a04} -- Display Audio 4 (dcpext3 / Built-in HDMI) */
DEFINE_GUID(GUID_APPLE_DP_AUDIO_PORT3, 0x7c4a9104, 0x2d8e, 0x4f12, 0x9a, 0x3b,
            0x1c, 0x8d, 0x7e, 0x6f, 0x5a, 0x04);

#define DP_AUDIO_PIN_HOST_RENDER 0u
#define DP_AUDIO_PIN_BRIDGE      1u
#define DP_AUDIO_PIN_COUNT       2u

typedef struct _DP_AUDIO_CIRCUIT_CTX {
    PDP_AUDIO_PORT Port;
} DP_AUDIO_CIRCUIT_CTX, *PDP_AUDIO_CIRCUIT_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DP_AUDIO_CIRCUIT_CTX, DpAudioGetCircuitCtx)

typedef struct _DP_AUDIO_STREAM_CTX {
    PDP_AUDIO_PORT Port;
    PACX_RTPACKET  Packets;
    ULONG          SampleRate;
    ULONG          Channels;
    ULONG          SampleBits;
} DP_AUDIO_STREAM_CTX, *PDP_AUDIO_STREAM_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DP_AUDIO_STREAM_CTX, DpAudioGetStreamCtx)

static VOID DpAudioFillPcmFormat(PKSDATAFORMAT_WAVEFORMATEXTENSIBLE Fmt,
                                 ULONG Rate, ULONG Channels, ULONG ValidBits,
                                 ULONG ContainerBits)
{
    RtlZeroMemory(Fmt, sizeof(*Fmt));
    Fmt->DataFormat.FormatSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    Fmt->DataFormat.SampleSize = Channels * (ContainerBits / 8u);
    Fmt->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    Fmt->DataFormat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    Fmt->DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;

    Fmt->WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    Fmt->WaveFormatExt.Format.nChannels = (WORD)Channels;
    Fmt->WaveFormatExt.Format.nSamplesPerSec = Rate;
    Fmt->WaveFormatExt.Format.wBitsPerSample = (WORD)ContainerBits;
    Fmt->WaveFormatExt.Format.nBlockAlign = (WORD)(Channels * (ContainerBits / 8u));
    Fmt->WaveFormatExt.Format.nAvgBytesPerSec =
        Rate * Fmt->WaveFormatExt.Format.nBlockAlign;
    Fmt->WaveFormatExt.Format.cbSize =
        sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);

    Fmt->WaveFormatExt.Samples.wValidBitsPerSample = (WORD)ValidBits;
    Fmt->WaveFormatExt.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    Fmt->WaveFormatExt.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
}

static NTSTATUS DpAudioPopulateFormatList(WDFDEVICE Device, ACXDATAFORMATLIST List)
{
    static const struct {
        ULONG Rate;
        ULONG ValidBits;
        ULONG ContainerBits;
    } Formats[] = {
        /* The link carries 24 bits in 32 at every rate; the mixer converts the rest. */
        { 48000u, 24u, 32u }, /* default */
        { 44100u, 24u, 32u },
        { 32000u, 24u, 32u },
    };
    WDF_OBJECT_ATTRIBUTES Attrs;
    NTSTATUS Status;
    ULONG i;

    for (i = 0; i < ARRAYSIZE(Formats); ++i) {
        KSDATAFORMAT_WAVEFORMATEXTENSIBLE Fmt;
        ACX_DATAFORMAT_CONFIG FmtCfg;
        ACXDATAFORMAT DataFmt = NULL;

        DpAudioFillPcmFormat(&Fmt, Formats[i].Rate, 2u,
                             Formats[i].ValidBits, Formats[i].ContainerBits);
        WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
        Attrs.ParentObject = List;
        ACX_DATAFORMAT_CONFIG_INIT_KS(&FmtCfg, &Fmt);
        Status = AcxDataFormatCreate(Device, &Attrs, &FmtCfg, &DataFmt);
        if (!NT_SUCCESS(Status))
            return Status;
        Status = AcxDataFormatListAddDataFormat(List, DataFmt);
        if (!NT_SUCCESS(Status))
            return Status;
        if (i == 0u) {
            Status = AcxDataFormatListAssignDefaultDataFormat(List, DataFmt);
            if (!NT_SUCCESS(Status))
                return Status;
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioCreateFormatList(WDFDEVICE Device, ACXDATAFORMATLIST *OutList)
{
    ACX_DATAFORMAT_LIST_CONFIG ListCfg;
    WDF_OBJECT_ATTRIBUTES Attrs;
    ACXDATAFORMATLIST List = NULL;
    NTSTATUS Status;

    WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
    Attrs.ParentObject = Device;
    ACX_DATAFORMAT_LIST_CONFIG_INIT(&ListCfg);
    Status = AcxDataFormatListCreate(Device, &Attrs, &ListCfg, &List);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = DpAudioPopulateFormatList(Device, List);
    if (!NT_SUCCESS(Status))
        return Status;

    *OutList = List;
    return STATUS_SUCCESS;
}

/* ---- ACX Stream callbacks ---- */

static VOID DpAudioFreeStreamPackets(PDP_AUDIO_STREAM_CTX Ctx)
{
    PDP_AUDIO_RENDER Render = &Ctx->Port->Render;
    PMDL Mdl;
    PUCHAR Va;

    WdfSpinLockAcquire(Ctx->Port->HwLock);
    Mdl = Render->Mdl;
    Va = Render->Va;
    RtlZeroMemory(Render, sizeof(*Render));
    WdfSpinLockRelease(Ctx->Port->HwLock);

    if (Mdl != NULL) {
        if (Va != NULL)
            MmUnmapLockedPages(Va, Mdl);
        MmFreePagesFromMdl(Mdl);
        ExFreePool(Mdl);
    }
    if (Ctx->Packets != NULL) {
        ExFreePoolWithTag(Ctx->Packets, DP_AUDIO_POOL_TAG);
        Ctx->Packets = NULL;
    }
}

/* Packets the client released are played; everything else is silence. A client that
 * never sets a packet writes straight into the buffer and is read as it goes. */
static ULONG DpAudioPlayableBytes(const DP_AUDIO_RENDER *Render, ULONG Packet)
{
    LONG Ahead;

    if (!Render->ClientPacketValid)
        return Render->PacketSize;
    Ahead = (LONG)(Render->LastClientPacket - Packet);
    if (Ahead < 0 || (ULONG)Ahead >= Render->PacketCount)
        return 0u;
    if (Render->EosValid && Packet == Render->EosPacket)
        return Render->EosLength;
    return Render->PacketSize;
}

BOOLEAN DpAudioRenderPeriodLocked(PDP_AUDIO_PORT Port, ULONGLONG Qpc, ULONG *CompletedPacket)
{
    PDP_AUDIO_RENDER Render = &Port->Render;
    ULONG Chunk = Render->ChunkBytes;
    ULONG Packet, InPacket, Playable, Slot, i;
    volatile LONG *Dst;
    const LONG *Src;

    if (Render->Va == NULL || Chunk == 0u || Chunk != Port->PeriodBytes ||
        Port->Ring.RingVa == NULL)
        return FALSE;

    Packet = (ULONG)(Render->CopiedBytes / Render->PacketSize);
    InPacket = (ULONG)(Render->CopiedBytes % Render->PacketSize);
    Playable = DpAudioPlayableBytes(Render, Packet);
    Playable = (Playable > InPacket) ? min(Playable - InPacket, Chunk) : 0u;
    if (Playable == 0u)
        Render->UnderrunChunks++;

    /* PeriodsCompleted already counts the period that just ended. */
    Slot = (ULONG)((Port->PeriodsCompleted - 1u + DP_AUDIO_LEAD_PERIODS) % DP_AUDIO_DMA_PERIODS);
    Dst = (volatile LONG *)((PUCHAR)Port->Ring.RingVa + (SIZE_T)Slot * Chunk);
    Src = (const LONG *)(Render->Va +
                         (SIZE_T)((Render->CopiedBytes / Render->PacketSize) % Render->PacketCount) *
                             Render->PacketSize + InPacket);
    /* The client's 24 bits are at the top of the word, the port's at the bottom. */
    for (i = 0; i < Playable / sizeof(LONG); ++i)
        Dst[i] = Src[i] >> 8;
    for (; i < Chunk / sizeof(LONG); ++i)
        Dst[i] = 0;
    KeMemoryBarrier();

    Render->CopiedBytes += Chunk;
    Render->LastQpc = Qpc;
    if (InPacket + Chunk < Render->PacketSize)
        return FALSE;
    *CompletedPacket = Packet;
    return TRUE;
}

static NTSTATUS DpAudioEvtStreamPrepareHardware(ACXSTREAM Stream)
{
    UNREFERENCED_PARAMETER(Stream);
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtStreamReleaseHardware(ACXSTREAM Stream)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);
    if (Ctx && Ctx->Port) {
        PDP_AUDIO_PORT Port = Ctx->Port;
        PDP_AUDIO_RENDER Render = &Port->Render;

        WdfWaitLockAcquire(Port->StreamLock, NULL);
        if (Port->ActiveStream == Stream) {
            DpAudioPortStopStream(Port);
            WdfSpinLockAcquire(Port->HwLock);
            Port->ActiveStream = NULL;
            Render->CopiedBytes = 0;
            Render->LastQpc = 0;
            Render->LastClientPacket = 0;
            Render->ClientPacketValid = FALSE;
            Render->EosValid = FALSE;
            WdfSpinLockRelease(Port->HwLock);
        }
        WdfWaitLockRelease(Port->StreamLock);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtStreamRun(ACXSTREAM Stream)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);
    NTSTATUS Status;

    if (Ctx == NULL || Ctx->Port == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfWaitLockAcquire(Ctx->Port->StreamLock, NULL);
    if (Ctx->Packets == NULL ||
        (Ctx->Port->ActiveStream != NULL && Ctx->Port->ActiveStream != Stream)) {
        WdfWaitLockRelease(Ctx->Port->StreamLock);
        return STATUS_INVALID_DEVICE_STATE;
    }
    Ctx->Port->ActiveStream = Stream;
    Status = DpAudioPortStartStream(Ctx->Port, Ctx->SampleRate,
                                    Ctx->Channels, Ctx->SampleBits);
    WdfWaitLockRelease(Ctx->Port->StreamLock);
    return Status;
}

static NTSTATUS DpAudioEvtStreamPause(ACXSTREAM Stream)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);

    if (Ctx == NULL || Ctx->Port == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfWaitLockAcquire(Ctx->Port->StreamLock, NULL);
    DpAudioPortStopStream(Ctx->Port);
    WdfWaitLockRelease(Ctx->Port->StreamLock);
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtStreamGetHwLatency(ACXSTREAM Stream, ULONG *FifoSize, ULONG *Delay)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);
    ULONGLONG Frames;

    if (Ctx == NULL || Ctx->Port == NULL || Ctx->SampleRate == 0u)
        return STATUS_INVALID_DEVICE_STATE;
    Frames = (ULONGLONG)Ctx->Port->Render.ChunkBytes / DP_AUDIO_CLIENT_FRAME_BYTES *
             DP_AUDIO_LEAD_PERIODS;
    *FifoSize = 0x1000u; /* the FIFO limit the channel is set to */
    *Delay = (ULONG)(Frames * 10000000u / Ctx->SampleRate);
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtStreamAllocateRtPackets(ACXSTREAM Stream, ULONG PacketCount,
                                                  ULONG PacketSize, PACX_RTPACKET *Packets)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);
    PHYSICAL_ADDRESS Low, High, Skip;
    PDP_AUDIO_PORT Port;
    PACX_RTPACKET Pkts = NULL;
    PMDL Mdl = NULL;
    PVOID Va = NULL;
    SIZE_T Bytes;
    ULONG Chunk, i;
    NTSTATUS Status;

    if (Ctx == NULL || Ctx->Port == NULL || Packets == NULL || PacketCount == 0u ||
        PacketCount > 64u || PacketSize == 0u || PacketSize > 1024u * 1024u ||
        (PacketSize % DP_AUDIO_CLIENT_FRAME_BYTES) != 0u)
        return STATUS_INVALID_PARAMETER;
    Port = Ctx->Port;

    /* Short DMA periods, so the fixed lead costs little; always a divisor of the packet. */
    Chunk = PacketSize;
    while ((Chunk % (2u * DP_AUDIO_CLIENT_FRAME_BYTES)) == 0u &&
           Chunk / 2u >= DP_AUDIO_CHUNK_MIN_BYTES)
        Chunk /= 2u;

    WdfWaitLockAcquire(Port->StreamLock, NULL);
    if (Ctx->Packets != NULL || Port->Render.Mdl != NULL) {
        Status = STATUS_DEVICE_BUSY;
        goto done;
    }
    Status = DpAudioPortConfigureRing(Port, Chunk);
    if (!NT_SUCCESS(Status))
        goto done;

    Status = STATUS_INSUFFICIENT_RESOURCES;
    Pkts = (PACX_RTPACKET)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                          sizeof(ACX_RTPACKET) * PacketCount,
                                          DP_AUDIO_POOL_TAG);
    Bytes = ROUND_TO_PAGES((SIZE_T)PacketSize * PacketCount);
    Low.QuadPart = 0;
    High.QuadPart = -1;
    Skip.QuadPart = 0;
    Mdl = MmAllocatePagesForMdlEx(Low, High, Skip, Bytes, MmCached,
                                  MM_ALLOCATE_FULLY_REQUIRED);
    if (Mdl != NULL)
        Va = MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority | MdlMappingNoExecute);
    if (Pkts == NULL || Va == NULL)
        goto fail;
    RtlZeroMemory(Va, Bytes);

    /* One buffer, described by the first packet; the others are offsets into it. */
    for (i = 0; i < PacketCount; ++i) {
        ACX_RTPACKET_INIT(&Pkts[i]);
        if (i == 0u)
            WDF_MEMORY_DESCRIPTOR_INIT_MDL(&Pkts[i].RtPacketBuffer, Mdl, (ULONG)Bytes);
        else
            Pkts[i].RtPacketBuffer.Type = WdfMemoryDescriptorTypeInvalid;
        Pkts[i].RtPacketOffset = i * PacketSize;
        Pkts[i].RtPacketSize = PacketSize;
    }

    WdfSpinLockAcquire(Port->HwLock);
    RtlZeroMemory(&Port->Render, sizeof(Port->Render));
    Port->Render.Mdl = Mdl;
    Port->Render.Va = (PUCHAR)Va;
    Port->Render.PacketCount = PacketCount;
    Port->Render.PacketSize = PacketSize;
    Port->Render.ChunkBytes = Chunk;
    WdfSpinLockRelease(Port->HwLock);
    Ctx->Packets = Pkts;
    *Packets = Pkts;
    Status = STATUS_SUCCESS;
    goto done;

fail:
    if (Mdl != NULL) {
        if (Va != NULL)
            MmUnmapLockedPages(Va, Mdl);
        MmFreePagesFromMdl(Mdl);
        ExFreePool(Mdl);
    }
    if (Pkts != NULL)
        ExFreePoolWithTag(Pkts, DP_AUDIO_POOL_TAG);
    DpAudioPortReleaseRing(Port);
done:
    WdfWaitLockRelease(Port->StreamLock);
    return Status;
}

static VOID DpAudioEvtStreamFreeRtPackets(ACXSTREAM Stream, PACX_RTPACKET Packets,
                                         ULONG PacketCount)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);

    UNREFERENCED_PARAMETER(Packets);
    UNREFERENCED_PARAMETER(PacketCount);

    if (Ctx == NULL || Ctx->Port == NULL || Ctx->Packets == NULL)
        return;
    WdfWaitLockAcquire(Ctx->Port->StreamLock, NULL);
    DpAudioPortReleaseRing(Ctx->Port);
    DpAudioFreeStreamPackets(Ctx);
    WdfWaitLockRelease(Ctx->Port->StreamLock);
}

static NTSTATUS DpAudioEvtStreamSetRenderPacket(ACXSTREAM Stream, ULONG Packet,
                                                ULONG Flags, ULONG EosPacketLength)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);
    PDP_AUDIO_RENDER Render;
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG Current;
    LONG Ahead;

    if (Ctx == NULL || Ctx->Port == NULL || Ctx->Packets == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if ((Flags & ~(ULONG)KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) != 0u)
        return STATUS_INVALID_PARAMETER;
    Render = &Ctx->Port->Render;
    if ((Flags & KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) != 0u &&
        EosPacketLength > Render->PacketSize)
        return STATUS_INVALID_PARAMETER;

    WdfSpinLockAcquire(Ctx->Port->HwLock);
    Current = (ULONG)(Render->CopiedBytes / Render->PacketSize);
    Ahead = (LONG)(Packet - Current);
    if (Render->EosValid) {
        Status = STATUS_INVALID_DEVICE_STATE;
    } else if (Ahead < 0) {
        Status = STATUS_DATA_LATE_ERROR;
    } else if ((ULONG)Ahead >= Render->PacketCount) {
        Status = STATUS_DATA_OVERRUN;
    } else {
        Render->LastClientPacket = Packet;
        Render->ClientPacketValid = TRUE;
        if ((Flags & KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) != 0u) {
            Render->EosValid = TRUE;
            Render->EosPacket = Packet;
            Render->EosLength = EosPacketLength & ~(DP_AUDIO_CLIENT_FRAME_BYTES - 1u);
        }
    }
    WdfSpinLockRelease(Ctx->Port->HwLock);
    return Status;
}

static NTSTATUS DpAudioEvtStreamGetCurrentPacket(ACXSTREAM Stream, PULONG CurrentPacket)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);
    PDP_AUDIO_RENDER Render;

    if (Ctx == NULL || Ctx->Port == NULL || Ctx->Packets == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    Render = &Ctx->Port->Render;
    WdfSpinLockAcquire(Ctx->Port->HwLock);
    *CurrentPacket = (ULONG)(Render->CopiedBytes / Render->PacketSize);
    WdfSpinLockRelease(Ctx->Port->HwLock);
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtStreamGetPresentationPosition(ACXSTREAM Stream,
                                                        PULONGLONG PositionInBlocks,
                                                        PULONGLONG QPCPosition)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);
    PDP_AUDIO_RENDER Render;
    ULONGLONG Bytes, Lead, Qpc;

    if (Ctx == NULL || Ctx->Port == NULL || Ctx->Packets == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    Render = &Ctx->Port->Render;
    WdfSpinLockAcquire(Ctx->Port->HwLock);
    Bytes = Render->CopiedBytes;
    Qpc = Render->LastQpc;
    /* What was copied is heard a fixed lead later. A client without packets paces its
     * writes by this position, so it gets the read position instead. */
    Lead = (Render->PacketCount > 1u)
               ? (ULONGLONG)Render->ChunkBytes * DP_AUDIO_LEAD_PERIODS
               : 0u;
    WdfSpinLockRelease(Ctx->Port->HwLock);

    *PositionInBlocks = ((Bytes > Lead) ? Bytes - Lead : 0u) / DP_AUDIO_CLIENT_FRAME_BYTES;
    *QPCPosition = (Qpc != 0u) ? Qpc : (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtCircuitCreateStream(WDFDEVICE Device, ACXCIRCUIT Circuit,
                                              ACXPIN Pin, PACXSTREAM_INIT StreamInit,
                                              ACXDATAFORMAT StreamFormat,
                                              const GUID *SignalProcessingMode,
                                              ACXOBJECTBAG VarArguments)
{
    PDP_AUDIO_CIRCUIT_CTX CirCtx = DpAudioGetCircuitCtx(Circuit);
    ACX_STREAM_CALLBACKS StreamCb;
    ACX_RT_STREAM_CALLBACKS RtCb;
    WDF_OBJECT_ATTRIBUTES Attrs;
    PDP_AUDIO_STREAM_CTX Ctx;
    ACXSTREAM Stream = NULL;
    ULONG Rate, Channels, Bits;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(SignalProcessingMode);
    UNREFERENCED_PARAMETER(VarArguments);

    if (CirCtx == NULL || CirCtx->Port == NULL || !CirCtx->Port->Present)
        return STATUS_DEVICE_NOT_READY;
    if (AcxPinGetId(Pin) != DP_AUDIO_PIN_HOST_RENDER)
        return STATUS_NOT_SUPPORTED;

    Rate = AcxDataFormatGetSampleRate(StreamFormat);
    Channels = AcxDataFormatGetChannelsCount(StreamFormat);
    Bits = AcxDataFormatGetValidBitsPerSample(StreamFormat);
    if (Channels != 2u || (Rate != 32000u && Rate != 44100u && Rate != 48000u) ||
        Bits != 24u || AcxDataFormatGetBitsPerSample(StreamFormat) != 32u) {
        return STATUS_NOT_SUPPORTED;
    }

    ACX_STREAM_CALLBACKS_INIT(&StreamCb);
    StreamCb.EvtAcxStreamPrepareHardware = DpAudioEvtStreamPrepareHardware;
    StreamCb.EvtAcxStreamReleaseHardware = DpAudioEvtStreamReleaseHardware;
    StreamCb.EvtAcxStreamRun = DpAudioEvtStreamRun;
    StreamCb.EvtAcxStreamPause = DpAudioEvtStreamPause;
    Status = AcxStreamInitAssignAcxStreamCallbacks(StreamInit, &StreamCb);
    if (!NT_SUCCESS(Status))
        return Status;

    ACX_RT_STREAM_CALLBACKS_INIT(&RtCb);
    RtCb.EvtAcxStreamGetHwLatency = DpAudioEvtStreamGetHwLatency;
    RtCb.EvtAcxStreamAllocateRtPackets = DpAudioEvtStreamAllocateRtPackets;
    RtCb.EvtAcxStreamFreeRtPackets = DpAudioEvtStreamFreeRtPackets;
    RtCb.EvtAcxStreamSetRenderPacket = DpAudioEvtStreamSetRenderPacket;
    RtCb.EvtAcxStreamGetCurrentPacket = DpAudioEvtStreamGetCurrentPacket;
    RtCb.EvtAcxStreamGetPresentationPosition = DpAudioEvtStreamGetPresentationPosition;
    Status = AcxStreamInitAssignAcxRtStreamCallbacks(StreamInit, &RtCb);
    if (!NT_SUCCESS(Status))
        return Status;

    AcxStreamInitSetAcxRtStreamSupportsNotifications(StreamInit);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attrs, DP_AUDIO_STREAM_CTX);
    Status = AcxRtStreamCreate(Device, Circuit, &Attrs, &StreamInit, &Stream);
    if (!NT_SUCCESS(Status))
        return Status;

    Ctx = DpAudioGetStreamCtx(Stream);
    RtlZeroMemory(Ctx, sizeof(*Ctx));
    Ctx->Port = CirCtx->Port;
    Ctx->SampleRate = Rate;
    Ctx->Channels = Channels;
    Ctx->SampleBits = Bits;
    return STATUS_SUCCESS;
}

/* ---- Jack dynamic presence ---- */

static NTSTATUS DpAudioEvtJackRetrievePresenceState(ACXJACK Jack, PBOOLEAN IsConnected)
{
    PDP_AUDIO_CIRCUIT_CTX JackCtx = DpAudioGetCircuitCtx(Jack);

    if (IsConnected == NULL)
        return STATUS_INVALID_PARAMETER;
    *IsConnected = (JackCtx && JackCtx->Port &&
                    InterlockedCompareExchange(&JackCtx->Port->SinkConnected, 0, 0) != 0)
                       ? TRUE
                       : FALSE;
    return STATUS_SUCCESS;
}

VOID DpAudioAcxNotifyJackChange(PDP_AUDIO_PORT Port, BOOLEAN Connected)
{
    UNREFERENCED_PARAMETER(Connected);
    if (Port != NULL && Port->Jack != NULL)
        AcxJackChangeStateNotification(Port->Jack);
}

/* ---- Circuit creation (up to 4 external DisplayPort / HDMI Audio render endpoints) ---- */

static NTSTATUS DpAudioCreateOneCircuit(PDP_AUDIO_DEVICE Dev, ULONG PortIdx)
{
    static const PCWSTR kPortNames[DP_AUDIO_MAX_PORTS] = {
        L"Apple Display Audio 1",
        L"Apple Display Audio 2",
        L"Apple Display Audio 3",
        L"Apple Display Audio 4",
    };
    static const GUID *const kPortGuids[DP_AUDIO_MAX_PORTS] = {
        &GUID_APPLE_DP_AUDIO_PORT0,
        &GUID_APPLE_DP_AUDIO_PORT1,
        &GUID_APPLE_DP_AUDIO_PORT2,
        &GUID_APPLE_DP_AUDIO_PORT3,
    };
    WDFDEVICE Device = Dev->WdfDevice;
    PDP_AUDIO_PORT Port;
    PACXCIRCUIT_INIT CirInit = NULL;
    ACX_PIN_CONFIG PinCfg;
    ACX_JACK_CONFIG JackCfg;
    ACX_JACK_CALLBACKS JackCb;
    ACXDATAFORMATLIST FmtList = NULL;
    ACXPIN Pins[DP_AUDIO_PIN_COUNT];
    ACXJACK Jack = NULL;
    ACXCIRCUIT Circuit = NULL;
    WDF_OBJECT_ATTRIBUTES Attrs;
    PDP_AUDIO_CIRCUIT_CTX CirCtx;
    UNICODE_STRING Name;
    NTSTATUS Status;

    if (PortIdx >= DP_AUDIO_MAX_PORTS)
        return STATUS_INVALID_PARAMETER;
    Port = &Dev->Ports[PortIdx];
    RtlInitUnicodeString(&Name, kPortNames[PortIdx]);

    CirInit = AcxCircuitInitAllocate(Device);
    if (CirInit == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    AcxCircuitInitSetComponentId(CirInit, kPortGuids[PortIdx]);
    Status = AcxCircuitInitAssignName(CirInit, &Name);
    if (!NT_SUCCESS(Status))
        goto fail;

    AcxCircuitInitSetCircuitType(CirInit, AcxCircuitTypeRender);
    Status = AcxCircuitInitAssignAcxCreateStreamCallback(CirInit,
                                                         DpAudioEvtCircuitCreateStream);
    if (!NT_SUCCESS(Status))
        goto fail;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attrs, DP_AUDIO_CIRCUIT_CTX);
    Attrs.ParentObject = Device;
    Status = AcxCircuitCreate(Device, &Attrs, &CirInit, &Circuit);
    if (!NT_SUCCESS(Status))
        goto fail;
    CirInit = NULL;

    CirCtx = DpAudioGetCircuitCtx(Circuit);
    CirCtx->Port = Port;

    Status = DpAudioCreateFormatList(Device, &FmtList);
    if (!NT_SUCCESS(Status))
        return Status;

    /* Pin 0: Host-facing render sink pin. */
    ACX_PIN_CONFIG_INIT_ID(&PinCfg, DP_AUDIO_PIN_HOST_RENDER);
    PinCfg.Type = AcxPinTypeSink;
    PinCfg.Communication = AcxPinCommunicationSink;
    PinCfg.Category = &KSCATEGORY_AUDIO;
    PinCfg.MaxStreams = 1u;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
    Attrs.ParentObject = Circuit;
    Status = AcxPinCreate(Circuit, &Attrs, &PinCfg, &Pins[0]);
    if (!NT_SUCCESS(Status))
        return Status;

    /* Populate both RAW and DEFAULT format lists (matching AppleAopT8152Acx). */
    {
        ACXDATAFORMATLIST RawList = AcxPinGetRawDataFormatList(Pins[0]);
        if (RawList != NULL) {
            Status = DpAudioPopulateFormatList(Device, RawList);
            if (!NT_SUCCESS(Status))
                return Status;
        }
    }

    Status = AcxPinAssignModeDataFormatList(Pins[0], &AUDIO_SIGNALPROCESSINGMODE_DEFAULT,
                                            FmtList);
    if (!NT_SUCCESS(Status))
        return Status;

    /* Pin 1: Bridge pin to HDMI / DisplayPort external sink with dynamic ACXJACK. */
    ACX_PIN_CONFIG_INIT_ID(&PinCfg, DP_AUDIO_PIN_BRIDGE);
    PinCfg.Type = AcxPinTypeSource;
    PinCfg.Communication = AcxPinCommunicationNone;
    PinCfg.Category = &KSNODETYPE_HDMI_INTERFACE;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
    Attrs.ParentObject = Circuit;
    Status = AcxPinCreate(Circuit, &Attrs, &PinCfg, &Pins[1]);
    if (!NT_SUCCESS(Status))
        return Status;

    ACX_JACK_CALLBACKS_INIT(&JackCb);
    JackCb.EvtAcxJackRetrievePresenceState = DpAudioEvtJackRetrievePresenceState;
    ACX_JACK_CONFIG_INIT(&JackCfg);
    JackCfg.Description.ChannelMapping = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    JackCfg.Description.Color = 0x00000000;
    JackCfg.Description.ConnectionType = AcxConnTypeOtherDigital;
    JackCfg.Description.GeoLocation = AcxGeoLocHDMI;
    JackCfg.Description.GenLocation = AcxGenLocPrimaryBox;
    JackCfg.Description.PortConnection = AcxPortConnJack;
    JackCfg.Flags = AcxJackConfigJackDetection;
    JackCfg.Callbacks = &JackCb;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attrs, DP_AUDIO_CIRCUIT_CTX);
    Attrs.ParentObject = Pins[1];
    Status = AcxJackCreate(Pins[1], &Attrs, &JackCfg, &Jack);
    if (!NT_SUCCESS(Status))
        return Status;
    DpAudioGetCircuitCtx(Jack)->Port = Port;

    Status = AcxPinAddJacks(Pins[1], &Jack, 1u);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = AcxCircuitAddPins(Circuit, Pins, DP_AUDIO_PIN_COUNT);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = AcxDeviceAddCircuit(Device, Circuit);
    if (!NT_SUCCESS(Status))
        return Status;

    Port->Circuit = Circuit;
    Port->HostPin = Pins[0];
    Port->BridgePin = Pins[1];
    Port->Jack = Jack;
    return STATUS_SUCCESS;

fail:
    if (CirInit != NULL)
        AcxCircuitInitFree(CirInit);
    return Status;
}

NTSTATUS DpAudioAcxInitializeDevice(WDFDEVICE Device)
{
    ACX_DEVICE_CONFIG Cfg;
    ACX_DEVICE_CONFIG_INIT(&Cfg);
    return AcxDeviceInitialize(Device, &Cfg);
}

NTSTATUS DpAudioAcxCreateCircuits(PDP_AUDIO_DEVICE Dev)
{
    NTSTATUS Status;
    ULONG i;

    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        if (!Dev->Ports[i].Present)
            continue;
        Status = DpAudioCreateOneCircuit(Dev, i);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    return STATUS_SUCCESS;
}
