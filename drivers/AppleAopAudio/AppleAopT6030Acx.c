/* SPDX-License-Identifier: MIT */
/*
 * Apple T6030 / J514s (M3 Pro) ACX 1.1 internal microphone capture circuit.
 *
 * CAPTURE ONLY: publishes a single AcxCircuitTypeCapture circuit
 *   "Apple Internal Microphones"
 * supporting 48 kHz 2ch 16-bit PCM (default), 2ch 32-bit PCM, 2ch float32,
 * and raw 3ch float32.  Pure integer sample conversion (zero FPU/NEON).
 */

#include <initguid.h>

#include "AppleAopAudio.h"
#include "AppleAopT6030.h"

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

/* {8a603001-4b12-4f0a-9122-010203040511} -- T6030 internal microphone circuit */
DEFINE_GUID(GUID_APPLE_T6030_HPAI_COMPONENT, 0x8a603001, 0x4b12, 0x4f0a, 0x91, 0x22,
            0x01, 0x02, 0x03, 0x04, 0x05, 0x11);

#define T6030_PIN_HOST   0u
#define T6030_PIN_BRIDGE 1u
#define T6030_PIN_COUNT  2u

typedef struct _T6030_CIRCUIT_CTX {
    PNTASI_AOP_T6030_STATE State;
} T6030_CIRCUIT_CTX, *PT6030_CIRCUIT_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(T6030_CIRCUIT_CTX, T6030GetCircuitCtx)

typedef struct _T6030_STREAM_CTX {
    PNTASI_AOP_T6030_STATE State;
    NTASI_T6030_ACX_HOOK   Hook;
    PACX_RTPACKET          Packets;
    PMDL                   PacketMdl;
} T6030_STREAM_CTX, *PT6030_STREAM_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(T6030_STREAM_CTX, T6030GetStreamCtx)

/* ======================================================================== */
/*  DMA Timer Data Pump (called under State->DmaLock at DISPATCH_LEVEL)     */
/* ======================================================================== */

VOID AppleAopT6030AcxDeliverCaptureLocked(PNTASI_T6030_ACX_HOOK Hook,
                                          const VOID *DmaData,
                                          ULONG Frames)
{
    ULONG framesLeft = Frames;
    ULONG srcFrame = 0u;
    ULONG totalBytes;

    if (Hook == NULL || !Hook->Running || Hook->PacketBuffer == NULL ||
        Hook->PacketSize == 0u || Hook->FrameBytes == 0u || Hook->PacketCount == 0u)
        return;

    totalBytes = Hook->PacketCount * Hook->PacketSize;

    while (framesLeft > 0u) {
        ULONG inPacket = Hook->ByteOffset % Hook->PacketSize;
        ULONG spaceBytes = Hook->PacketSize - inPacket;
        ULONG spaceFrames = spaceBytes / Hook->FrameBytes;
        ULONG chunkFrames = (framesLeft < spaceFrames) ? framesLeft : spaceFrames;
        PUCHAR dst = Hook->PacketBuffer + Hook->ByteOffset;
        const uint32_t *src = ((const uint32_t *)DmaData) + (SIZE_T)srcFrame * 3u;

        if (chunkFrames == 0u) {
            Hook->ByteOffset = 0u;
            break;
        }

        ntasi_t6030_convert_hpai_frames(&Hook->Dsp, src, dst, chunkFrames,
                                        Hook->Channels, Hook->BitsPerSample,
                                        Hook->IsFloat != FALSE);

        Hook->ByteOffset += chunkFrames * Hook->FrameBytes;
        Hook->FramesTransferred += chunkFrames;
        srcFrame += chunkFrames;
        framesLeft -= chunkFrames;

        if (Hook->ByteOffset % Hook->PacketSize == 0u) {
            LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);
            ULONG completed = Hook->CurrentPacket;

            Hook->LastPacketQpc = (ULONGLONG)qpc.QuadPart;
            Hook->CurrentPacket++;
            Hook->PacketsCompleted++;
            if (Hook->ByteOffset >= totalBytes)
                Hook->ByteOffset = 0u;

            (VOID)AcxRtStreamNotifyPacketComplete(Hook->Stream, completed,
                                                  Hook->LastPacketQpc);
        }
    }
}

/* ======================================================================== */
/*  Data Format List Helpers                                                */
/* ======================================================================== */

static VOID T6030FillWaveFormat(PKSDATAFORMAT_WAVEFORMATEXTENSIBLE Fmt,
                                WORD Channels, WORD ContainerBits, WORD ValidBits,
                                DWORD ChannelMask, BOOLEAN IsFloat)
{
    WORD blockAlign = (WORD)(Channels * (ContainerBits / 8u));
    const GUID *sub = IsFloat ? &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
                              : &KSDATAFORMAT_SUBTYPE_PCM;

    RtlZeroMemory(Fmt, sizeof(*Fmt));
    Fmt->DataFormat.FormatSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    Fmt->DataFormat.SampleSize = blockAlign;
    Fmt->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    Fmt->DataFormat.SubFormat = *sub;
    Fmt->DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;

    Fmt->WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    Fmt->WaveFormatExt.Format.nChannels = Channels;
    Fmt->WaveFormatExt.Format.nSamplesPerSec = 48000u;
    Fmt->WaveFormatExt.Format.wBitsPerSample = ContainerBits;
    Fmt->WaveFormatExt.Format.nBlockAlign = blockAlign;
    Fmt->WaveFormatExt.Format.nAvgBytesPerSec = 48000u * blockAlign;
    Fmt->WaveFormatExt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);

    Fmt->WaveFormatExt.Samples.wValidBitsPerSample = ValidBits;
    Fmt->WaveFormatExt.dwChannelMask = ChannelMask;
    Fmt->WaveFormatExt.SubFormat = *sub;
}

static NTSTATUS T6030AddFormat(WDFDEVICE Device, ACXDATAFORMATLIST List,
                               WORD Channels, WORD ContainerBits, WORD ValidBits,
                               DWORD ChannelMask, BOOLEAN IsFloat, BOOLEAN MakeDefault)
{
    KSDATAFORMAT_WAVEFORMATEXTENSIBLE fmt;
    ACX_DATAFORMAT_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES attrs;
    ACXDATAFORMAT df = NULL;
    NTSTATUS status;

    T6030FillWaveFormat(&fmt, Channels, ContainerBits, ValidBits, ChannelMask, IsFloat);
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = List;
    ACX_DATAFORMAT_CONFIG_INIT_KS(&cfg, &fmt);
    status = AcxDataFormatCreate(Device, &attrs, &cfg, &df);
    if (!NT_SUCCESS(status))
        return status;
    status = AcxDataFormatListAddDataFormat(List, df);
    if (!NT_SUCCESS(status))
        return status;
    if (MakeDefault)
        status = AcxDataFormatListAssignDefaultDataFormat(List, df);
    return status;
}

static NTSTATUS T6030PopulateFormatList(WDFDEVICE Device, ACXDATAFORMATLIST List)
{
    const DWORD maskStereo = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    const DWORD maskTri = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER;
    NTSTATUS status;

    /* Default 48 kHz 2ch 16-bit PCM for broad Windows app compatibility,
     * plus 2ch 32-bit PCM, 2ch float32, and raw 3ch float32. */
    status = T6030AddFormat(Device, List, 2u, 16u, 16u, maskStereo, FALSE, TRUE);
    if (NT_SUCCESS(status))
        status = T6030AddFormat(Device, List, 2u, 32u, 32u, maskStereo, FALSE, FALSE);
    if (NT_SUCCESS(status))
        status = T6030AddFormat(Device, List, 2u, 32u, 32u, maskStereo, TRUE, FALSE);
    if (NT_SUCCESS(status))
        status = T6030AddFormat(Device, List, 3u, 32u, 32u, maskTri, TRUE, FALSE);
    return status;
}

/* ======================================================================== */
/*  ACX Stream Callbacks                                                    */
/* ======================================================================== */

static VOID T6030FreePackets(PT6030_STREAM_CTX Ctx)
{
    if (Ctx->Packets != NULL) {
        ExFreePoolWithTag(Ctx->Packets, NTASI_T6030_POOL_TAG);
        Ctx->Packets = NULL;
    }
    if (Ctx->PacketMdl != NULL) {
        MmFreePagesFromMdl(Ctx->PacketMdl);
        ExFreePool(Ctx->PacketMdl);
        Ctx->PacketMdl = NULL;
    }
    Ctx->Hook.PacketBuffer = NULL;
    Ctx->Hook.PacketCount = 0u;
    Ctx->Hook.PacketSize = 0u;
    Ctx->Hook.ByteOffset = 0u;
}

static NTSTATUS T6030EvtStreamPrepareHardware(ACXSTREAM Stream)
{
    PT6030_STREAM_CTX ctx = T6030GetStreamCtx(Stream);
    return (ctx != NULL && ctx->State != NULL) ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
}

static NTSTATUS T6030EvtStreamReleaseHardware(ACXSTREAM Stream)
{
    PT6030_STREAM_CTX ctx = T6030GetStreamCtx(Stream);
    if (ctx != NULL && ctx->State != NULL)
        AppleAopT6030StreamStop(ctx->State);
    return STATUS_SUCCESS;
}

static ULONG T6030ReadMicGainDb(WDFDEVICE Device)
{
    DECLARE_CONST_UNICODE_STRING(valName, L"MicGainDb");
    WDFKEY key = NULL;
    ULONG val = NTASI_T6030_DEFAULT_MIC_GAIN_DB;
    NTSTATUS st;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return val;

    if (Device != NULL) {
        st = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
                                      KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
        if (NT_SUCCESS(st)) {
            st = WdfRegistryQueryULong(key, &valName, &val);
            WdfRegistryClose(key);
            key = NULL;
            if (NT_SUCCESS(st))
                return (val <= NTASI_T6030_MAX_MIC_GAIN_DB) ? val : NTASI_T6030_MAX_MIC_GAIN_DB;
        }
    }

    st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(st)) {
        st = WdfRegistryQueryULong(key, &valName, &val);
        WdfRegistryClose(key);
        if (NT_SUCCESS(st))
            return (val <= NTASI_T6030_MAX_MIC_GAIN_DB) ? val : NTASI_T6030_MAX_MIC_GAIN_DB;
    }

    return NTASI_T6030_DEFAULT_MIC_GAIN_DB;
}

static NTSTATUS T6030EvtStreamRun(ACXSTREAM Stream)
{
    PT6030_STREAM_CTX ctx = T6030GetStreamCtx(Stream);
    ULONG gainDb;
    NTSTATUS status;

    if (ctx == NULL || ctx->State == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    gainDb = T6030ReadMicGainDb(ctx->State->Device);

    WdfSpinLockAcquire(ctx->State->DmaLock);
    ctx->Hook.ByteOffset = 0u;
    ctx->Hook.CurrentPacket = 0u;
    ctx->Hook.PacketsCompleted = 0ULL;
    ctx->Hook.FramesTransferred = 0ULL;
    ctx->Hook.LastPacketQpc = 0ULL;
    ntasi_t6030_mic_dsp_init(&ctx->Hook.Dsp, gainDb);
    ctx->State->Status.ActiveMicGainDb = gainDb;
    ctx->Hook.Running = TRUE;
    WdfSpinLockRelease(ctx->State->DmaLock);

    status = AppleAopT6030StreamStart(ctx->State);
    if (!NT_SUCCESS(status)) {
        WdfSpinLockAcquire(ctx->State->DmaLock);
        ctx->Hook.Running = FALSE;
        WdfSpinLockRelease(ctx->State->DmaLock);
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS T6030EvtStreamPause(ACXSTREAM Stream)
{
    PT6030_STREAM_CTX ctx = T6030GetStreamCtx(Stream);

    if (ctx == NULL || ctx->State == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->State->DmaLock);
    ctx->Hook.Running = FALSE;
    WdfSpinLockRelease(ctx->State->DmaLock);

    AppleAopT6030StreamStop(ctx->State);
    return STATUS_SUCCESS;
}

static NTSTATUS T6030EvtStreamGetHwLatency(ACXSTREAM Stream, ULONG *FifoSize, ULONG *Delay)
{
    UNREFERENCED_PARAMETER(Stream);
    *FifoSize = 16u;
    *Delay = (NTASI_T6030_DMA_TIMER_MS + 10u) * 10000u;
    return STATUS_SUCCESS;
}

static NTSTATUS T6030EvtStreamAllocateRtPackets(ACXSTREAM Stream, ULONG PacketCount,
                                                ULONG PacketSize, PACX_RTPACKET *Packets)
{
    PT6030_STREAM_CTX ctx = T6030GetStreamCtx(Stream);
    PACX_RTPACKET packets = NULL;
    PMDL mdl = NULL;
    PUCHAR buffer = NULL;
    PHYSICAL_ADDRESS lowAddr;
    PHYSICAL_ADDRESS highAddr;
    PHYSICAL_ADDRESS skipBytes;
    SIZE_T totalBytes;
    SIZE_T allocBytes;
    ULONG i;
    NTSTATUS status;

    if (ctx == NULL || ctx->State == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (PacketCount == 0u || PacketCount > 64u || PacketSize == 0u ||
        PacketSize > (1u << 20) || (PacketSize % ctx->Hook.FrameBytes) != 0u)
        return STATUS_INVALID_PARAMETER;

    WdfSpinLockAcquire(ctx->State->DmaLock);
    ctx->Hook.Running = FALSE;
    WdfSpinLockRelease(ctx->State->DmaLock);
    T6030FreePackets(ctx);

    totalBytes = (SIZE_T)PacketCount * (SIZE_T)PacketSize;
    allocBytes = (totalBytes + PAGE_SIZE - 1u) & ~(SIZE_T)(PAGE_SIZE - 1u);

    packets = (PACX_RTPACKET)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             sizeof(ACX_RTPACKET) * PacketCount,
                                             NTASI_T6030_POOL_TAG);
    if (packets == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    lowAddr.QuadPart = 0LL;
    highAddr.QuadPart = -1LL;
    skipBytes.QuadPart = 0LL;
    mdl = MmAllocatePagesForMdlEx(lowAddr, highAddr, skipBytes, allocBytes,
                                  MmCached, MM_ALLOCATE_FULLY_REQUIRED);
    if (mdl == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    buffer = (PUCHAR)MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
    if (buffer == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    ACX_RTPACKET_INIT(&packets[0]);
    WDF_MEMORY_DESCRIPTOR_INIT_MDL(&packets[0].RtPacketBuffer, mdl, (ULONG)allocBytes);
    packets[0].RtPacketOffset = 0u;
    packets[0].RtPacketSize = PacketSize;

    for (i = 1u; i < PacketCount; i++) {
        ACX_RTPACKET_INIT(&packets[i]);
        packets[i].RtPacketBuffer.Type = WdfMemoryDescriptorTypeInvalid;
        packets[i].RtPacketOffset = i * PacketSize;
        packets[i].RtPacketSize = PacketSize;
    }

    WdfSpinLockAcquire(ctx->State->DmaLock);
    ctx->Packets = packets;
    ctx->PacketMdl = mdl;
    ctx->Hook.PacketBuffer = buffer;
    ctx->Hook.PacketCount = PacketCount;
    ctx->Hook.PacketSize = PacketSize;
    ctx->Hook.ByteOffset = 0u;
    WdfSpinLockRelease(ctx->State->DmaLock);

    *Packets = packets;
    return STATUS_SUCCESS;

fail:
    if (mdl != NULL) {
        MmFreePagesFromMdl(mdl);
        ExFreePool(mdl);
    }
    if (packets != NULL)
        ExFreePoolWithTag(packets, NTASI_T6030_POOL_TAG);
    return status;
}

static VOID T6030EvtStreamFreeRtPackets(ACXSTREAM Stream, PACX_RTPACKET Packets,
                                        ULONG PacketCount)
{
    PT6030_STREAM_CTX ctx = T6030GetStreamCtx(Stream);

    UNREFERENCED_PARAMETER(Packets);
    UNREFERENCED_PARAMETER(PacketCount);

    if (ctx == NULL)
        return;

    if (ctx->State != NULL) {
        WdfSpinLockAcquire(ctx->State->DmaLock);
        ctx->Hook.Running = FALSE;
        WdfSpinLockRelease(ctx->State->DmaLock);
    }
    T6030FreePackets(ctx);
}

static NTSTATUS T6030EvtStreamGetCapturePacket(ACXSTREAM Stream,
                                               PULONG LastCapturePacket,
                                               PULONGLONG QPCPacketStart,
                                               PBOOLEAN MoreData)
{
    PT6030_STREAM_CTX ctx = T6030GetStreamCtx(Stream);
    LARGE_INTEGER qpc;

    if (ctx == NULL || ctx->State == NULL || ctx->Hook.PacketCount == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    qpc = KeQueryPerformanceCounter(NULL);
    WdfSpinLockAcquire(ctx->State->DmaLock);
    *LastCapturePacket = (ULONG)ctx->Hook.PacketsCompleted - 1u;
    *QPCPacketStart = (ctx->Hook.LastPacketQpc != 0ULL) ? ctx->Hook.LastPacketQpc
                                                        : (ULONGLONG)qpc.QuadPart;
    WdfSpinLockRelease(ctx->State->DmaLock);

    *MoreData = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS T6030EvtStreamGetCurrentPacket(ACXSTREAM Stream, PULONG CurrentPacket)
{
    PT6030_STREAM_CTX ctx = T6030GetStreamCtx(Stream);

    if (ctx == NULL || ctx->State == NULL || ctx->Hook.PacketCount == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->State->DmaLock);
    *CurrentPacket = ctx->Hook.CurrentPacket;
    WdfSpinLockRelease(ctx->State->DmaLock);
    return STATUS_SUCCESS;
}

static NTSTATUS T6030EvtStreamGetPresentationPosition(ACXSTREAM Stream,
                                                      PULONGLONG PositionInBlocks,
                                                      PULONGLONG QPCPosition)
{
    PT6030_STREAM_CTX ctx = T6030GetStreamCtx(Stream);
    LARGE_INTEGER qpc;

    if (ctx == NULL || ctx->State == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    qpc = KeQueryPerformanceCounter(NULL);
    WdfSpinLockAcquire(ctx->State->DmaLock);
    *PositionInBlocks = ctx->Hook.FramesTransferred;
    WdfSpinLockRelease(ctx->State->DmaLock);
    *QPCPosition = (ULONGLONG)qpc.QuadPart;
    return STATUS_SUCCESS;
}

static VOID T6030EvtStreamCleanup(WDFOBJECT Object)
{
    PT6030_STREAM_CTX ctx = T6030GetStreamCtx((ACXSTREAM)Object);

    if (ctx == NULL || ctx->State == NULL)
        return;

    WdfSpinLockAcquire(ctx->State->DmaLock);
    ctx->Hook.Running = FALSE;
    if (ctx->State->StreamHook == &ctx->Hook)
        ctx->State->StreamHook = NULL;
    WdfSpinLockRelease(ctx->State->DmaLock);

    AppleAopT6030StreamStop(ctx->State);
    T6030FreePackets(ctx);
}

static NTSTATUS T6030EvtCircuitCreateStream(WDFDEVICE Device, ACXCIRCUIT Circuit,
                                            ACXPIN Pin, PACXSTREAM_INIT StreamInit,
                                            ACXDATAFORMAT StreamFormat,
                                            const GUID *SignalProcessingMode,
                                            ACXOBJECTBAG VarArguments)
{
    PT6030_CIRCUIT_CTX cctx = T6030GetCircuitCtx(Circuit);
    PNTASI_AOP_T6030_STATE st;
    ULONG rate;
    ULONG channels;
    ULONG bits;
    GUID subFmt;
    BOOLEAN isFloat;
    BOOLEAN ok;
    ACX_STREAM_CALLBACKS streamCb;
    ACX_RT_STREAM_CALLBACKS rtCb;
    WDF_OBJECT_ATTRIBUTES attrs;
    ACXSTREAM stream = NULL;
    PT6030_STREAM_CTX sctx;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(SignalProcessingMode);
    UNREFERENCED_PARAMETER(VarArguments);

    if (cctx == NULL || cctx->State == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (AcxPinGetId(Pin) != T6030_PIN_HOST)
        return STATUS_NOT_SUPPORTED;

    st = cctx->State;
    rate = AcxDataFormatGetSampleRate(StreamFormat);
    channels = AcxDataFormatGetChannelsCount(StreamFormat);
    bits = AcxDataFormatGetBitsPerSample(StreamFormat);
    subFmt = AcxDataFormatGetSubFormat(StreamFormat);
    isFloat = IsEqualGUID(&subFmt, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) ? TRUE : FALSE;

    if (rate != 48000u)
        return STATUS_NOT_SUPPORTED;

    ok = (channels == 3u && bits == 32u && isFloat) ||
         (channels == 2u && bits == 32u && isFloat) ||
         (channels == 2u && bits == 32u && !isFloat) ||
         (channels == 2u && bits == 16u && !isFloat);
    if (!ok)
        return STATUS_NOT_SUPPORTED;

    ACX_STREAM_CALLBACKS_INIT(&streamCb);
    streamCb.EvtAcxStreamPrepareHardware = T6030EvtStreamPrepareHardware;
    streamCb.EvtAcxStreamReleaseHardware = T6030EvtStreamReleaseHardware;
    streamCb.EvtAcxStreamRun = T6030EvtStreamRun;
    streamCb.EvtAcxStreamPause = T6030EvtStreamPause;
    status = AcxStreamInitAssignAcxStreamCallbacks(StreamInit, &streamCb);
    if (!NT_SUCCESS(status))
        return status;

    ACX_RT_STREAM_CALLBACKS_INIT(&rtCb);
    rtCb.EvtAcxStreamGetHwLatency = T6030EvtStreamGetHwLatency;
    rtCb.EvtAcxStreamAllocateRtPackets = T6030EvtStreamAllocateRtPackets;
    rtCb.EvtAcxStreamFreeRtPackets = T6030EvtStreamFreeRtPackets;
    rtCb.EvtAcxStreamGetCurrentPacket = T6030EvtStreamGetCurrentPacket;
    rtCb.EvtAcxStreamGetPresentationPosition = T6030EvtStreamGetPresentationPosition;
    rtCb.EvtAcxStreamGetCapturePacket = T6030EvtStreamGetCapturePacket;
    status = AcxStreamInitAssignAcxRtStreamCallbacks(StreamInit, &rtCb);
    if (!NT_SUCCESS(status))
        return status;

    AcxStreamInitSetAcxRtStreamSupportsNotifications(StreamInit);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, T6030_STREAM_CTX);
    attrs.EvtCleanupCallback = T6030EvtStreamCleanup;
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = AcxRtStreamCreate(Device, Circuit, &attrs, &StreamInit, &stream);
    if (!NT_SUCCESS(status))
        return status;

    sctx = T6030GetStreamCtx(stream);
    RtlZeroMemory(sctx, sizeof(*sctx));
    sctx->State = st;
    sctx->Hook.Stream = stream;
    sctx->Hook.Channels = channels;
    sctx->Hook.BitsPerSample = bits;
    sctx->Hook.FrameBytes = channels * (bits / 8u);
    sctx->Hook.IsFloat = isFloat;
    ntasi_t6030_mic_dsp_init(&sctx->Hook.Dsp, NTASI_T6030_DEFAULT_MIC_GAIN_DB);

    WdfSpinLockAcquire(st->DmaLock);
    if (st->StreamHook != NULL) {
        WdfSpinLockRelease(st->DmaLock);
        sctx->State = NULL;
        return STATUS_DEVICE_BUSY;
    }
    st->StreamHook = &sctx->Hook;
    WdfSpinLockRelease(st->DmaLock);
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/*  Capture Circuit Creation                                                */
/* ======================================================================== */

NTSTATUS AppleAopT6030AcxCreateCircuit(PNTASI_AOP_T6030_STATE State)
{
    WDFDEVICE device;
    PACXCIRCUIT_INIT init = NULL;
    ACX_PIN_CONFIG pinCfg;
    ACX_DATAFORMAT_LIST_CONFIG listCfg;
    ACXDATAFORMATLIST fmtList = NULL;
    ACXDATAFORMATLIST rawList;
    ACXPIN pins[T6030_PIN_COUNT];
    WDF_OBJECT_ATTRIBUTES attrs;
    ACXCIRCUIT circuit = NULL;
    PT6030_CIRCUIT_CTX cctx;
    NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(nameHpai, L"Apple Internal Microphones");

    if (State == NULL || State->Device == NULL)
        return STATUS_INVALID_PARAMETER;

    device = State->Device;
    init = AcxCircuitInitAllocate(device);
    if (init == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    AcxCircuitInitSetComponentId(init, &GUID_APPLE_T6030_HPAI_COMPONENT);
    status = AcxCircuitInitAssignName(init, &nameHpai);
    if (!NT_SUCCESS(status))
        goto fail;

    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeCapture);
    status = AcxCircuitInitAssignAcxCreateStreamCallback(init, T6030EvtCircuitCreateStream);
    if (!NT_SUCCESS(status))
        goto fail;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, T6030_CIRCUIT_CTX);
    attrs.ParentObject = device;
    status = AcxCircuitCreate(device, &attrs, &init, &circuit);
    if (!NT_SUCCESS(status))
        goto fail;
    init = NULL;

    cctx = T6030GetCircuitCtx(circuit);
    cctx->State = State;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    ACX_DATAFORMAT_LIST_CONFIG_INIT(&listCfg);
    status = AcxDataFormatListCreate(device, &attrs, &listCfg, &fmtList);
    if (!NT_SUCCESS(status))
        return status;

    status = T6030PopulateFormatList(device, fmtList);
    if (!NT_SUCCESS(status))
        return status;

    /* Pin 0: Host-facing capture source pin */
    ACX_PIN_CONFIG_INIT_ID(&pinCfg, T6030_PIN_HOST);
    pinCfg.Type = AcxPinTypeSource;
    pinCfg.Communication = AcxPinCommunicationSink;
    pinCfg.Category = &KSCATEGORY_AUDIO;
    pinCfg.MaxStreams = 1u;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attrs, &pinCfg, &pins[0]);
    if (!NT_SUCCESS(status))
        return status;

    rawList = AcxPinGetRawDataFormatList(pins[0]);
    if (rawList != NULL) {
        status = T6030PopulateFormatList(device, rawList);
        if (!NT_SUCCESS(status))
            return status;
    }

    status = AcxPinAssignModeDataFormatList(pins[0], &AUDIO_SIGNALPROCESSINGMODE_DEFAULT,
                                            fmtList);
    if (!NT_SUCCESS(status))
        return status;

    /* Pin 1: Bridge pin to internal microphone array */
    ACX_PIN_CONFIG_INIT_ID(&pinCfg, T6030_PIN_BRIDGE);
    pinCfg.Type = AcxPinTypeSink;
    pinCfg.Communication = AcxPinCommunicationNone;
    pinCfg.Category = &KSNODETYPE_MICROPHONE_ARRAY;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attrs, &pinCfg, &pins[1]);
    if (!NT_SUCCESS(status))
        return status;

    status = AcxCircuitAddPins(circuit, pins, T6030_PIN_COUNT);
    if (!NT_SUCCESS(status))
        return status;

    status = AcxDeviceAddCircuit(device, circuit);
    if (!NT_SUCCESS(status))
        return status;

    State->CircuitHpai = circuit;
    State->Status.CircuitCreated = 1u;
    return STATUS_SUCCESS;

fail:
    if (init != NULL)
        AcxCircuitInitFree(init);
    return status;
}

VOID AppleAopT6030AcxDetachCircuit(PNTASI_AOP_T6030_STATE State)
{
    if (State == NULL || State->CircuitHpai == NULL)
        return;

    T6030GetCircuitCtx(State->CircuitHpai)->State = NULL;
    State->CircuitHpai = NULL;
}
