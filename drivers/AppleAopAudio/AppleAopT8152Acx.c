/* SPDX-License-Identifier: MIT */
/*
 * Apple T8152 / J804 (M6 MacBook Pro) ACX 1.1 audio circuits.
 *
 * Publishes up to four independent ACX 1.1 circuits on the single ACPI\NTAS0081
 * device, matching what hardware brought up cleanly:
 *   1. "Apple Internal Microphones"      (Capture, hpai,  48 kHz 2ch/3ch PCM & Float)
 *   2. "Apple 3.5mm Headphones"          (Render,  cout,  48 kHz 2ch 16/24/32 PCM + ACXJACK)
 *   3. "Apple 3.5mm Headset Microphone"  (Capture, cin,   48 kHz 1ch 16/24/32 PCM + ACXJACK)
 *   4. "Apple Internal Speakers"         (Render,  spkr,  48 kHz 2ch PCM -> 6ch TDM on J804;
 *                                          J813: 4ch PCM -> 4ch TDM gated by speakerguardd v2)
 *
 * Pure integer conversion throughout (zero FPU/NEON instructions).
 */

#include <initguid.h>

#include "AppleAopAudio.h"
#include "AppleAopT8152.h"

/* Same minimal SDK-header shim as AppleAopAcx.c (no FPU usage anywhere). */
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

C_ASSERT(NTASI_T8152_RENDER_PACKET_FLAG_EOS == KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM);

/* Distinct Component IDs for the 4 T8152 ACX circuits */
DEFINE_GUID(GUID_APPLE_T8152_HPAI_COMPONENT, 0x8a152001, 0x4b12, 0x4f0a, 0x91, 0x22,
            0x01, 0x02, 0x03, 0x04, 0x05, 0x11);
DEFINE_GUID(GUID_APPLE_T8152_COUT_COMPONENT, 0x8a152002, 0x4b12, 0x4f0a, 0x91, 0x22,
            0x01, 0x02, 0x03, 0x04, 0x05, 0x22);
DEFINE_GUID(GUID_APPLE_T8152_CIN_COMPONENT,  0x8a152003, 0x4b12, 0x4f0a, 0x91, 0x22,
            0x01, 0x02, 0x03, 0x04, 0x05, 0x33);
DEFINE_GUID(GUID_APPLE_T8152_SPKR_COMPONENT, 0x8a152004, 0x4b12, 0x4f0a, 0x91, 0x22,
            0x01, 0x02, 0x03, 0x04, 0x05, 0x44);

#define T8152_PIN_HOST   0u
#define T8152_PIN_BRIDGE 1u
#define T8152_PIN_COUNT  2u

/* Per-circuit context */
typedef struct _T8152_CIRCUIT_CTX {
    PNTASI_AOP_T8152_STATE  State;
    NTASI_T8152_STREAM_KIND Kind;
} T8152_CIRCUIT_CTX, *PT8152_CIRCUIT_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(T8152_CIRCUIT_CTX, T8152GetCircuitCtx)

/* Per-jack context */
typedef struct _T8152_JACK_CTX {
    PNTASI_AOP_T8152_STATE State;
    BOOLEAN                IsHeadsetMic;
} T8152_JACK_CTX, *PT8152_JACK_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(T8152_JACK_CTX, T8152GetJackCtx)

/* Per-stream context */
typedef struct _T8152_STREAM_CTX {
    PNTASI_AOP_T8152_STATE      State;
    NTASI_T8152_STREAM_KIND     Kind;
    NTASI_T8152_ACX_STREAM_HOOK Hook;
    PACX_RTPACKET               Packets;
    PMDL                        PacketMdl;
} T8152_STREAM_CTX, *PT8152_STREAM_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(T8152_STREAM_CTX, T8152GetStreamCtx)

/* ======================================================================== */
/*  DMA Timer Data Pump (called under State->DmaLock at DISPATCH_LEVEL)     */
/* ======================================================================== */

VOID AppleAopT8152AcxDeliverCaptureLocked(PNTASI_T8152_ACX_STREAM_HOOK Hook,
                                          const VOID *DmaData,
                                          ULONG Frames,
                                          NTASI_T8152_STREAM_KIND Kind)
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

        if (chunkFrames == 0u) {
            Hook->ByteOffset = 0u;
            break;
        }

        if (Kind == NtasiT8152StreamHpai) {
            const uint32_t *src = ((const uint32_t *)DmaData) + (SIZE_T)srcFrame * 3u;
            ntasi_t8152_convert_hpai_frames(src, dst, chunkFrames,
                                            Hook->Channels, Hook->BitsPerSample,
                                            Hook->IsFloat != FALSE);
        } else if (Kind == NtasiT8152StreamCin) {
            const int32_t *src = ((const int32_t *)DmaData) + (SIZE_T)srcFrame;
            ntasi_t8152_convert_cin_frames(src, dst, chunkFrames, Hook->BitsPerSample);
        }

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

ULONG AppleAopT8152AcxFetchRenderLocked(PNTASI_T8152_ACX_STREAM_HOOK Hook,
                                        VOID *DmaOut,
                                        ULONG Frames,
                                        NTASI_T8152_STREAM_KIND Kind)
{
    ULONG framesLeft = Frames;
    ULONG produced = 0u;
    ULONG totalBytes;
    ULONG slots;

    if (Hook == NULL)
        return 0u;
    Hook->FetchCalls++;
    Hook->LastFetchFrames = 0u;
    if (!Hook->Running || Hook->PacketBuffer == NULL ||
        Hook->PacketSize == 0u || Hook->FrameBytes == 0u || Hook->PacketCount == 0u)
        return 0u;

    slots = (Kind == NtasiT8152StreamSpkr) ? Hook->SpkrSlots
          : (Kind == NtasiT8152StreamCout) ? 2u : 0u;
    if (slots == 0u)
        return 0u;
    totalBytes = Hook->PacketCount * Hook->PacketSize;

    /* Free-running cursor (AppleAopT8152Core ntasi_t8152_render_next_chunk). */
    while (framesLeft > 0u) {
        struct ntasi_t8152_render_cursor cur;
        bool silence = false;
        ULONG chunkFrames;
        int32_t *dst = ((int32_t *)DmaOut) + (SIZE_T)produced * slots;
        const UCHAR *src;

        cur.packet_count = Hook->PacketCount;
        cur.packet_size = Hook->PacketSize;
        cur.frame_bytes = Hook->FrameBytes;
        cur.byte_offset = Hook->ByteOffset;
        cur.current_packet = Hook->CurrentPacket;
        cur.last_client_packet = Hook->LastClientPacket;
        cur.client_packet_valid = (Hook->ClientPacketValid != FALSE);
        cur.eos_seen = (Hook->EosSeen != FALSE);
        cur.eos_packet = Hook->EosPacket;
        cur.eos_length = Hook->EosLength;
        chunkFrames = ntasi_t8152_render_next_chunk(&cur, framesLeft, &silence);
        if (chunkFrames == 0u)
            break;

        src = Hook->PacketBuffer + Hook->ByteOffset;
        if (silence) {
            RtlZeroMemory(dst, (SIZE_T)chunkFrames * slots * sizeof(int32_t));
            Hook->UnderrunFrames += chunkFrames;
        } else if (Kind == NtasiT8152StreamSpkr && Hook->SpkrSlots == NTASI_T8142_J815_SPKR_SLOTS &&
                   Hook->Channels == NTASI_T8142_J815_SPKR_SLOTS) {
            ntasi_t8142_convert_6ch_to_spkr_frames(src, dst, chunkFrames, Hook->BitsPerSample);
        } else if (Kind == NtasiT8152StreamSpkr && Hook->SpkrSlots == NTASI_T8142_SPKR_SLOTS) {
            if (Hook->Channels == NTASI_T8142_SPKR_SLOTS)
                ntasi_t8142_convert_4ch_to_spkr_frames(src, dst, chunkFrames, Hook->BitsPerSample);
            else
                ntasi_t8142_convert_to_spkr_frames(src, dst, chunkFrames, Hook->BitsPerSample);
        } else if (Kind == NtasiT8152StreamSpkr) {
            ntasi_t8152_convert_to_spkr_frames(src, dst, chunkFrames, Hook->BitsPerSample);
        } else {
            ntasi_t8152_convert_to_cout_frames(src, dst, chunkFrames, Hook->BitsPerSample);
        }

        Hook->ByteOffset += chunkFrames * Hook->FrameBytes;
        Hook->FramesTransferred += chunkFrames;
        produced += chunkFrames;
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
    Hook->LastFetchFrames = produced;
    return produced;
}

/* ======================================================================== */
/*  Data Format List Helpers                                                */
/* ======================================================================== */

static VOID T8152FillWaveFormat(PKSDATAFORMAT_WAVEFORMATEXTENSIBLE Fmt,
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

static NTSTATUS T8152AddFormat(WDFDEVICE Device, ACXDATAFORMATLIST List,
                               WORD Channels, WORD ContainerBits, WORD ValidBits,
                               DWORD ChannelMask, BOOLEAN IsFloat, BOOLEAN MakeDefault)
{
    KSDATAFORMAT_WAVEFORMATEXTENSIBLE fmt;
    ACX_DATAFORMAT_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES attrs;
    ACXDATAFORMAT df = NULL;
    NTSTATUS status;

    T8152FillWaveFormat(&fmt, Channels, ContainerBits, ValidBits, ChannelMask, IsFloat);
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

static NTSTATUS T8152PopulateFormatList(PNTASI_AOP_T8152_STATE State,
                                        NTASI_T8152_STREAM_KIND Kind,
                                        ACXDATAFORMATLIST List)
{
    WDFDEVICE Device = State->Device;
    NTSTATUS status;
    const DWORD maskStereo = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    const DWORD maskQuad = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                           SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
    const DWORD mask51 = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                         SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                         SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
    const DWORD maskTri = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER;

    switch (Kind) {
    case NtasiT8152StreamHpai:
        /* Default 48 kHz 2ch 16-bit PCM (works with every Windows app!), plus 2ch 32-bit
         * PCM, 2ch float32, and raw 3ch float32. */
        status = T8152AddFormat(Device, List, 2u, 16u, 16u, maskStereo, FALSE, TRUE);
        if (NT_SUCCESS(status))
            status = T8152AddFormat(Device, List, 2u, 32u, 32u, maskStereo, FALSE, FALSE);
        if (NT_SUCCESS(status))
            status = T8152AddFormat(Device, List, 2u, 32u, 32u, maskStereo, TRUE, FALSE);
        if (NT_SUCCESS(status))
            status = T8152AddFormat(Device, List, 3u, 32u, 32u, maskTri, TRUE, FALSE);
        break;

    case NtasiT8152StreamCout:
        /* Stereo 48 kHz: 32-bit (24 valid) default, 32-bit (32 valid), 24-bit, 16-bit. */
        status = T8152AddFormat(Device, List, 2u, 32u, 24u, maskStereo, FALSE, TRUE);
        if (NT_SUCCESS(status))
            status = T8152AddFormat(Device, List, 2u, 32u, 32u, maskStereo, FALSE, FALSE);
        if (NT_SUCCESS(status))
            status = T8152AddFormat(Device, List, 2u, 24u, 24u, maskStereo, FALSE, FALSE);
        if (NT_SUCCESS(status))
            status = T8152AddFormat(Device, List, 2u, 16u, 16u, maskStereo, FALSE, FALSE);
        break;

    case NtasiT8152StreamSpkr:
        if (State->Prof.Board == NtasiAopBoardJ813) {
            /* T8142: 4 (J813) or 6 (J815) distinct speaker lanes fed by sgv2_apo.dll. */
            ULONG spkrCh = State->Prof.SpkrSlots;
            DWORD spkrMask = (spkrCh == NTASI_T8142_J815_SPKR_SLOTS) ? mask51 : maskQuad;
            status = T8152AddFormat(Device, List, spkrCh, 32u, 24u, spkrMask, FALSE, TRUE);
            if (NT_SUCCESS(status))
                status = T8152AddFormat(Device, List, spkrCh, 32u, 32u, spkrMask, FALSE, FALSE);
            if (NT_SUCCESS(status))
                status = T8152AddFormat(Device, List, spkrCh, 24u, 24u, spkrMask, FALSE, FALSE);
            if (NT_SUCCESS(status))
                status = T8152AddFormat(Device, List, spkrCh, 16u, 16u, spkrMask, FALSE, FALSE);
        } else {
            /* J804: Stereo 48 kHz: 32-bit (24 valid) default, 32/32, 24/24, 16/16. */
            status = T8152AddFormat(Device, List, 2u, 32u, 24u, maskStereo, FALSE, TRUE);
            if (NT_SUCCESS(status))
                status = T8152AddFormat(Device, List, 2u, 32u, 32u, maskStereo, FALSE, FALSE);
            if (NT_SUCCESS(status))
                status = T8152AddFormat(Device, List, 2u, 24u, 24u, maskStereo, FALSE, FALSE);
            if (NT_SUCCESS(status))
                status = T8152AddFormat(Device, List, 2u, 16u, 16u, maskStereo, FALSE, FALSE);
        }
        break;

    case NtasiT8152StreamCin:
        /* Mono 48 kHz headset mic: 32-bit (24 valid) default, 24-bit, 16-bit. */
        status = T8152AddFormat(Device, List, 1u, 32u, 24u, SPEAKER_FRONT_CENTER, FALSE, TRUE);
        if (NT_SUCCESS(status))
            status = T8152AddFormat(Device, List, 1u, 24u, 24u, SPEAKER_FRONT_CENTER, FALSE, FALSE);
        if (NT_SUCCESS(status))
            status = T8152AddFormat(Device, List, 1u, 16u, 16u, SPEAKER_FRONT_CENTER, FALSE, FALSE);
        break;

    default:
        status = STATUS_INVALID_PARAMETER;
        break;
    }

    return status;
}

static NTSTATUS T8152CreateFormatList(PNTASI_AOP_T8152_STATE State,
                                      NTASI_T8152_STREAM_KIND Kind,
                                      ACXDATAFORMATLIST *OutList)
{
    WDFDEVICE Device = State->Device;
    ACX_DATAFORMAT_LIST_CONFIG listCfg;
    WDF_OBJECT_ATTRIBUTES attrs;
    ACXDATAFORMATLIST list = NULL;
    NTSTATUS status;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Device;
    ACX_DATAFORMAT_LIST_CONFIG_INIT(&listCfg);
    status = AcxDataFormatListCreate(Device, &attrs, &listCfg, &list);
    if (!NT_SUCCESS(status))
        return status;

    status = T8152PopulateFormatList(State, Kind, list);
    if (!NT_SUCCESS(status))
        return status;
    *OutList = list;
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/*  ACX Stream Callbacks                                                    */
/* ======================================================================== */

static VOID T8152FreePackets(PT8152_STREAM_CTX Ctx)
{
    if (Ctx->Packets != NULL) {
        ExFreePoolWithTag(Ctx->Packets, NTASI_T8152_POOL_TAG);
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

static NTSTATUS T8152EvtStreamPrepareHardware(ACXSTREAM Stream)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx(Stream);
    return (ctx != NULL && ctx->State != NULL) ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
}

static NTSTATUS T8152EvtStreamReleaseHardware(ACXSTREAM Stream)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx(Stream);
    if (ctx != NULL && ctx->State != NULL)
        AppleAopT8152StreamStop(ctx->State, ctx->Kind);
    return STATUS_SUCCESS;
}

static NTSTATUS T8152EvtStreamRun(ACXSTREAM Stream)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx(Stream);
    NTSTATUS status;

    if (ctx == NULL || ctx->State == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->State->DmaLock);
    ctx->Hook.ByteOffset = 0u;
    ctx->Hook.CurrentPacket = 0u;
    ctx->Hook.LastClientPacket = 0u;
    ctx->Hook.ClientPacketValid = FALSE;
    ctx->Hook.EosSeen = FALSE;
    ctx->Hook.EosPacket = 0u;
    ctx->Hook.EosLength = 0u;
    ctx->Hook.PacketsCompleted = 0ULL;
    ctx->Hook.FramesTransferred = 0ULL;
    ctx->Hook.FetchCalls = 0ULL;
    ctx->Hook.UnderrunFrames = 0ULL;
    ctx->Hook.LastFetchFrames = 0u;
    ctx->Hook.SetPacketCalls = 0u;
    ctx->Hook.SetPacketLast = 0u;
    ctx->Hook.SetPacketLastStatus = 0;
    ctx->Hook.Running = TRUE;
    WdfSpinLockRelease(ctx->State->DmaLock);

    status = AppleAopT8152StreamStart(ctx->State, ctx->Kind);
    WdfSpinLockAcquire(ctx->State->DmaLock);
    ctx->Hook.RunCount++;
    ctx->Hook.RunStatus = (LONG)status;
    WdfSpinLockRelease(ctx->State->DmaLock);
    AppleAopT8152RecordStreamDiag(ctx->State, (ULONG)ctx->Kind, 3u, status, 0u);
    if (!NT_SUCCESS(status)) {
        WdfSpinLockAcquire(ctx->State->DmaLock);
        ctx->Hook.Running = FALSE;
        WdfSpinLockRelease(ctx->State->DmaLock);
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS T8152EvtStreamPause(ACXSTREAM Stream)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx(Stream);

    if (ctx == NULL || ctx->State == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->State->DmaLock);
    ctx->Hook.Running = FALSE;
    WdfSpinLockRelease(ctx->State->DmaLock);

    AppleAopT8152StreamStop(ctx->State, ctx->Kind);
    return STATUS_SUCCESS;
}

static NTSTATUS T8152EvtStreamGetHwLatency(ACXSTREAM Stream, ULONG *FifoSize, ULONG *Delay)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx(Stream);

    *FifoSize = (ctx != NULL && ctx->Kind == NtasiT8152StreamHpai) ? 16u : 0x240u;
    *Delay = (NTASI_T8152_DMA_TIMER_MS + 10u) * 10000u;
    return STATUS_SUCCESS;
}

static NTSTATUS T8152EvtStreamAllocateRtPackets(ACXSTREAM Stream, ULONG PacketCount,
                                                ULONG PacketSize, PACX_RTPACKET *Packets)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx(Stream);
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
        PacketSize > (1u << 20) || (PacketSize % ctx->Hook.FrameBytes) != 0u) {
        AppleAopT8152RecordStreamDiag(ctx->State, (ULONG)ctx->Kind, 2u,
                                      STATUS_INVALID_PARAMETER,
                                      (PacketCount << 16) | (PacketSize & 0xFFFFu));
        return STATUS_INVALID_PARAMETER;
    }

    WdfSpinLockAcquire(ctx->State->DmaLock);
    ctx->Hook.Running = FALSE;
    WdfSpinLockRelease(ctx->State->DmaLock);
    T8152FreePackets(ctx);

    /*
     * ACX 1.1 strictly requires WdfMemoryDescriptorTypeMdl with page-aligned
     * physical pages (MmAllocatePagesForMdlEx) for packet 0 and
     * WdfMemoryDescriptorTypeInvalid with RtPacketOffset = i * PacketSize for
     * subsequent packets sharing the same contiguous buffer.
     */
    totalBytes = (SIZE_T)PacketCount * (SIZE_T)PacketSize;
    allocBytes = (totalBytes + PAGE_SIZE - 1u) & ~(SIZE_T)(PAGE_SIZE - 1u);

    packets = (PACX_RTPACKET)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             sizeof(ACX_RTPACKET) * PacketCount,
                                             NTASI_T8152_POOL_TAG);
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
    ctx->Hook.ClientPacketValid = FALSE;
    WdfSpinLockRelease(ctx->State->DmaLock);

    *Packets = packets;
    AppleAopT8152RecordStreamDiag(ctx->State, (ULONG)ctx->Kind, 2u, STATUS_SUCCESS,
                                  (PacketCount << 16) | (PacketSize & 0xFFFFu));
    return STATUS_SUCCESS;

fail:
    if (mdl != NULL) {
        MmFreePagesFromMdl(mdl);
        ExFreePool(mdl);
    }
    if (packets != NULL)
        ExFreePoolWithTag(packets, NTASI_T8152_POOL_TAG);
    AppleAopT8152RecordStreamDiag(ctx->State, (ULONG)ctx->Kind, 2u, status,
                                  (PacketCount << 16) | (PacketSize & 0xFFFFu));
    return status;
}

static VOID T8152EvtStreamFreeRtPackets(ACXSTREAM Stream, PACX_RTPACKET Packets,
                                        ULONG PacketCount)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx(Stream);

    UNREFERENCED_PARAMETER(Packets);
    UNREFERENCED_PARAMETER(PacketCount);

    if (ctx == NULL)
        return;

    if (ctx->State != NULL) {
        WdfSpinLockAcquire(ctx->State->DmaLock);
        ctx->Hook.Running = FALSE;
        WdfSpinLockRelease(ctx->State->DmaLock);
    }
    T8152FreePackets(ctx);
}

static NTSTATUS T8152EvtStreamGetCapturePacket(ACXSTREAM Stream,
                                               PULONG LastCapturePacket,
                                               PULONGLONG QPCPacketStart,
                                               PBOOLEAN MoreData)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx(Stream);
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

static NTSTATUS T8152EvtStreamSetRenderPacket(ACXSTREAM Stream, ULONG Packet,
                                              ULONG Flags, ULONG EosPacketLength)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx(Stream);
    NTSTATUS status = STATUS_SUCCESS;

    if (ctx == NULL || ctx->State == NULL || ctx->Hook.PacketCount == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->State->DmaLock);
    switch (ntasi_t8152_render_packet_verdict(ctx->Hook.CurrentPacket,
                                              ctx->Hook.PacketCount,
                                              ctx->Hook.EosSeen != FALSE,
                                              Packet, Flags)) {
    case NTASI_T8152_RPACKET_OK:
        ctx->Hook.LastClientPacket = Packet;
        ctx->Hook.ClientPacketValid = TRUE;
        if ((Flags & (ULONG)KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) != 0u) {
            ctx->Hook.EosSeen = TRUE;
            ctx->Hook.EosPacket = Packet;
            ctx->Hook.EosLength = (EosPacketLength < ctx->Hook.PacketSize)
                                      ? EosPacketLength
                                      : ctx->Hook.PacketSize;
        }
        break;
    case NTASI_T8152_RPACKET_LATE:
        status = STATUS_DATA_LATE_ERROR;
        break;
    case NTASI_T8152_RPACKET_OVERRUN:
        status = STATUS_DATA_OVERRUN;
        break;
    case NTASI_T8152_RPACKET_AFTER_EOS:
        status = STATUS_INVALID_DEVICE_STATE;
        break;
    default:
        status = STATUS_INVALID_PARAMETER;
        break;
    }
    ctx->Hook.SetPacketCalls++;
    ctx->Hook.SetPacketLast = Packet;
    ctx->Hook.SetPacketLastStatus = (LONG)status;
    WdfSpinLockRelease(ctx->State->DmaLock);
    return status;
}

static NTSTATUS T8152EvtStreamGetCurrentPacket(ACXSTREAM Stream, PULONG CurrentPacket)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx(Stream);

    if (ctx == NULL || ctx->State == NULL || ctx->Hook.PacketCount == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->State->DmaLock);
    *CurrentPacket = ctx->Hook.CurrentPacket;
    WdfSpinLockRelease(ctx->State->DmaLock);
    return STATUS_SUCCESS;
}

static NTSTATUS T8152EvtStreamGetPresentationPosition(ACXSTREAM Stream,
                                                      PULONGLONG PositionInBlocks,
                                                      PULONGLONG QPCPosition)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx(Stream);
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

static VOID T8152EvtStreamCleanup(WDFOBJECT Object)
{
    PT8152_STREAM_CTX ctx = T8152GetStreamCtx((ACXSTREAM)Object);

    if (ctx == NULL || ctx->State == NULL)
        return;

    WdfSpinLockAcquire(ctx->State->DmaLock);
    ctx->Hook.Running = FALSE;
    if (ctx->State->StreamHooks[ctx->Kind] == &ctx->Hook)
        ctx->State->StreamHooks[ctx->Kind] = NULL;
    WdfSpinLockRelease(ctx->State->DmaLock);

    AppleAopT8152StreamStop(ctx->State, ctx->Kind);
    T8152FreePackets(ctx);
}

static NTSTATUS T8152EvtCircuitCreateStream(WDFDEVICE Device, ACXCIRCUIT Circuit,
                                            ACXPIN Pin, PACXSTREAM_INIT StreamInit,
                                            ACXDATAFORMAT StreamFormat,
                                            const GUID *SignalProcessingMode,
                                            ACXOBJECTBAG VarArguments)
{
    PT8152_CIRCUIT_CTX cctx = T8152GetCircuitCtx(Circuit);
    PNTASI_AOP_T8152_STATE st;
    NTASI_T8152_STREAM_KIND kind;
    ULONG rate;
    ULONG channels;
    ULONG bits;
    GUID subFmt;
    BOOLEAN isFloat;
    BOOLEAN isRender;
    ACX_STREAM_CALLBACKS streamCb;
    ACX_RT_STREAM_CALLBACKS rtCb;
    WDF_OBJECT_ATTRIBUTES attrs;
    ACXSTREAM stream = NULL;
    PT8152_STREAM_CTX sctx;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(SignalProcessingMode);
    UNREFERENCED_PARAMETER(VarArguments);

    if (cctx == NULL || cctx->State == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (AcxPinGetId(Pin) != T8152_PIN_HOST)
        return STATUS_NOT_SUPPORTED;

    st = cctx->State;
    kind = cctx->Kind;
    rate = AcxDataFormatGetSampleRate(StreamFormat);
    channels = AcxDataFormatGetChannelsCount(StreamFormat);
    bits = AcxDataFormatGetBitsPerSample(StreamFormat);
    subFmt = AcxDataFormatGetSubFormat(StreamFormat);
    isFloat = IsEqualGUID(&subFmt, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) ? TRUE : FALSE;
    isRender = (kind == NtasiT8152StreamCout || kind == NtasiT8152StreamSpkr) ? TRUE : FALSE;

    if (rate != 48000u) {
        AppleAopT8152RecordStreamDiag(st, (ULONG)kind, 11u, STATUS_NOT_SUPPORTED, rate);
        return STATUS_NOT_SUPPORTED;
    }

    if (kind == NtasiT8152StreamHpai) {
        BOOLEAN ok = (channels == 3u && bits == 32u && isFloat) ||
                     (channels == 2u && bits == 32u && isFloat) ||
                     (channels == 2u && bits == 32u && !isFloat) ||
                     (channels == 2u && bits == 16u && !isFloat);
        if (!ok) {
            AppleAopT8152RecordStreamDiag(st, (ULONG)kind, 12u, STATUS_NOT_SUPPORTED,
                                          (channels << 16) | (bits << 8) | (isFloat ? 1u : 0u));
            return STATUS_NOT_SUPPORTED;
        }
    } else if (kind == NtasiT8152StreamCout) {
        if (isFloat || channels != 2u || (bits != 16u && bits != 24u && bits != 32u)) {
            AppleAopT8152RecordStreamDiag(st, (ULONG)kind, 12u, STATUS_NOT_SUPPORTED,
                                          (channels << 16) | (bits << 8) | (isFloat ? 1u : 0u));
            return STATUS_NOT_SUPPORTED;
        }
    } else if (kind == NtasiT8152StreamSpkr) {
        ULONG wantCh = (st->Prof.Board == NtasiAopBoardJ813) ? st->Prof.SpkrSlots : 2u;
        if (isFloat || channels != wantCh || (bits != 16u && bits != 24u && bits != 32u)) {
            AppleAopT8152RecordStreamDiag(st, (ULONG)kind, 12u, STATUS_NOT_SUPPORTED,
                                          (channels << 16) | (bits << 8) | (isFloat ? 1u : 0u));
            return STATUS_NOT_SUPPORTED;
        }
    } else if (kind == NtasiT8152StreamCin) {
        if (isFloat || channels != 1u || (bits != 16u && bits != 24u && bits != 32u)) {
            AppleAopT8152RecordStreamDiag(st, (ULONG)kind, 12u, STATUS_NOT_SUPPORTED,
                                          (channels << 16) | (bits << 8) | (isFloat ? 1u : 0u));
            return STATUS_NOT_SUPPORTED;
        }
    } else {
        return STATUS_NOT_SUPPORTED;
    }

    ACX_STREAM_CALLBACKS_INIT(&streamCb);
    streamCb.EvtAcxStreamPrepareHardware = T8152EvtStreamPrepareHardware;
    streamCb.EvtAcxStreamReleaseHardware = T8152EvtStreamReleaseHardware;
    streamCb.EvtAcxStreamRun = T8152EvtStreamRun;
    streamCb.EvtAcxStreamPause = T8152EvtStreamPause;
    status = AcxStreamInitAssignAcxStreamCallbacks(StreamInit, &streamCb);
    if (!NT_SUCCESS(status))
        return status;

    ACX_RT_STREAM_CALLBACKS_INIT(&rtCb);
    rtCb.EvtAcxStreamGetHwLatency = T8152EvtStreamGetHwLatency;
    rtCb.EvtAcxStreamAllocateRtPackets = T8152EvtStreamAllocateRtPackets;
    rtCb.EvtAcxStreamFreeRtPackets = T8152EvtStreamFreeRtPackets;
    rtCb.EvtAcxStreamGetCurrentPacket = T8152EvtStreamGetCurrentPacket;
    rtCb.EvtAcxStreamGetPresentationPosition = T8152EvtStreamGetPresentationPosition;
    if (isRender)
        rtCb.EvtAcxStreamSetRenderPacket = T8152EvtStreamSetRenderPacket;
    else
        rtCb.EvtAcxStreamGetCapturePacket = T8152EvtStreamGetCapturePacket;

    status = AcxStreamInitAssignAcxRtStreamCallbacks(StreamInit, &rtCb);
    if (!NT_SUCCESS(status))
        return status;

    AcxStreamInitSetAcxRtStreamSupportsNotifications(StreamInit);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, T8152_STREAM_CTX);
    attrs.EvtCleanupCallback = T8152EvtStreamCleanup;
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = AcxRtStreamCreate(Device, Circuit, &attrs, &StreamInit, &stream);
    if (!NT_SUCCESS(status)) {
        AppleAopT8152RecordStreamDiag(st, (ULONG)kind, 13u, status,
                                      (channels << 16) | (bits << 8) | (isFloat ? 1u : 0u));
        return status;
    }

    sctx = T8152GetStreamCtx(stream);
    RtlZeroMemory(sctx, sizeof(*sctx));
    sctx->State = st;
    sctx->Kind = kind;
    sctx->Hook.Stream = stream;
    sctx->Hook.Channels = channels;
    sctx->Hook.BitsPerSample = bits;
    sctx->Hook.FrameBytes = channels * (bits / 8u);
    sctx->Hook.IsFloat = isFloat;
    sctx->Hook.IsRender = isRender;
    sctx->Hook.SpkrSlots = st->Prof.SpkrSlots;

    WdfSpinLockAcquire(st->DmaLock);
    if (st->StreamHooks[kind] != NULL) {
        WdfSpinLockRelease(st->DmaLock);
        sctx->State = NULL;
        AppleAopT8152RecordStreamDiag(st, (ULONG)kind, 1u, STATUS_DEVICE_BUSY,
                                      (channels << 16) | (bits << 8) | (isFloat ? 1u : 0u));
        return STATUS_DEVICE_BUSY;
    }
    st->StreamHooks[kind] = &sctx->Hook;
    WdfSpinLockRelease(st->DmaLock);
    AppleAopT8152RecordStreamDiag(st, (ULONG)kind, 1u, STATUS_SUCCESS,
                                  (channels << 16) | (bits << 8) | (isFloat ? 1u : 0u));
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/*  ACX Jack Presence Callbacks & Notifications                             */
/* ======================================================================== */

static NTSTATUS T8152EvtJackRetrievePresence(ACXJACK Jack, PBOOLEAN IsConnected)
{
    PT8152_JACK_CTX jctx = T8152GetJackCtx(Jack);

    if (jctx == NULL || jctx->State == NULL) {
        *IsConnected = FALSE;
        return STATUS_SUCCESS;
    }
    *IsConnected = jctx->IsHeadsetMic ? jctx->State->JackHeadsetMicPresent
                                      : jctx->State->JackHeadphonePresent;
    return STATUS_SUCCESS;
}

VOID AppleAopT8152AcxNotifyJackState(PNTASI_AOP_T8152_STATE State,
                                     BOOLEAN HeadphonePresent,
                                     BOOLEAN HeadsetMicPresent)
{
    UNREFERENCED_PARAMETER(HeadphonePresent);
    UNREFERENCED_PARAMETER(HeadsetMicPresent);

    if (State == NULL)
        return;
    if (State->JackCout != NULL)
        AcxJackChangeStateNotification(State->JackCout);
    if (State->JackCin != NULL)
        AcxJackChangeStateNotification(State->JackCin);
}

/* ======================================================================== */
/*  Circuit Creation                                                        */
/* ======================================================================== */

static NTSTATUS T8152CreateOneCircuit(PNTASI_AOP_T8152_STATE State,
                                      NTASI_T8152_STREAM_KIND Kind,
                                      const GUID *ComponentId,
                                      PCUNICODE_STRING Name,
                                      BOOLEAN IsRender,
                                      const GUID *BridgeCategory,
                                      BOOLEAN WithJackDetect,
                                      ACXCIRCUIT *OutCircuit,
                                      ACXJACK *OutJack)
{
    WDFDEVICE device = State->Device;
    PACXCIRCUIT_INIT init = NULL;
    ACX_PIN_CONFIG pinCfg;
    ACXDATAFORMATLIST fmtList = NULL;
    ACXPIN pins[T8152_PIN_COUNT];
    WDF_OBJECT_ATTRIBUTES attrs;
    ACXCIRCUIT circuit = NULL;
    PT8152_CIRCUIT_CTX cctx;
    NTSTATUS status;

    init = AcxCircuitInitAllocate(device);
    if (init == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    AcxCircuitInitSetComponentId(init, ComponentId);
    status = AcxCircuitInitAssignName(init, Name);
    if (!NT_SUCCESS(status))
        goto fail;

    AcxCircuitInitSetCircuitType(init, IsRender ? AcxCircuitTypeRender
                                                : AcxCircuitTypeCapture);
    status = AcxCircuitInitAssignAcxCreateStreamCallback(init, T8152EvtCircuitCreateStream);
    if (!NT_SUCCESS(status))
        goto fail;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, T8152_CIRCUIT_CTX);
    attrs.ParentObject = device;
    status = AcxCircuitCreate(device, &attrs, &init, &circuit);
    if (!NT_SUCCESS(status))
        goto fail;
    init = NULL;

    cctx = T8152GetCircuitCtx(circuit);
    cctx->State = State;
    cctx->Kind = Kind;

    status = T8152CreateFormatList(State, Kind, &fmtList);
    if (!NT_SUCCESS(status))
        return status;

    /* Pin 0: Host-facing pin */
    ACX_PIN_CONFIG_INIT_ID(&pinCfg, T8152_PIN_HOST);
    pinCfg.Type = IsRender ? AcxPinTypeSink : AcxPinTypeSource;
    pinCfg.Communication = AcxPinCommunicationSink;
    pinCfg.Category = &KSCATEGORY_AUDIO;
    pinCfg.MaxStreams = 1u;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attrs, &pinCfg, &pins[0]);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * Populate the built-in RAW data format list on endpoints that do not
     * require an EFX protection APO.  J813 speakers route through speakerguardd's
     * DEFAULT-mode EFX APO (matching AppleMcaAcxRender.c), so leaving RAW empty
     * prevents clients from bypassing the protection APO via RAW mode.
     */
    if (!(State->Prof.Board == NtasiAopBoardJ813 && Kind == NtasiT8152StreamSpkr)) {
        ACXDATAFORMATLIST rawList = AcxPinGetRawDataFormatList(pins[0]);
        if (rawList != NULL) {
            status = T8152PopulateFormatList(State, Kind, rawList);
            if (!NT_SUCCESS(status))
                return status;
        }
    }

    status = AcxPinAssignModeDataFormatList(pins[0], &AUDIO_SIGNALPROCESSINGMODE_DEFAULT,
                                            fmtList);
    if (!NT_SUCCESS(status))
        return status;

    /* Pin 1: Bridge pin to physical endpoint */
    ACX_PIN_CONFIG_INIT_ID(&pinCfg, T8152_PIN_BRIDGE);
    pinCfg.Type = IsRender ? AcxPinTypeSource : AcxPinTypeSink;
    pinCfg.Communication = AcxPinCommunicationNone;
    pinCfg.Category = BridgeCategory;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attrs, &pinCfg, &pins[1]);
    if (!NT_SUCCESS(status))
        return status;

    if (WithJackDetect && OutJack != NULL) {
        ACX_JACK_CONFIG jackCfg;
        ACX_JACK_CALLBACKS jackCb;
        ACXJACK jack = NULL;
        PT8152_JACK_CTX jctx;

        ACX_JACK_CALLBACKS_INIT(&jackCb);
        jackCb.EvtAcxJackRetrievePresenceState = T8152EvtJackRetrievePresence;

        ACX_JACK_CONFIG_INIT(&jackCfg);
        jackCfg.Flags = AcxJackConfigJackDetection;
        jackCfg.Callbacks = &jackCb;
        jackCfg.Description.ChannelMapping =
            IsRender ? (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT) : SPEAKER_FRONT_CENTER;
        jackCfg.Description.Color = 0x00000000u;
        jackCfg.Description.ConnectionType = AcxConnType3Point5mm;
        jackCfg.Description.GeoLocation = AcxGeoLocLeft;
        jackCfg.Description.GenLocation = AcxGenLocPrimaryBox;
        jackCfg.Description.PortConnection = AcxPortConnJack;

        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, T8152_JACK_CTX);
        attrs.ParentObject = pins[1];
        status = AcxJackCreate(pins[1], &attrs, &jackCfg, &jack);
        if (!NT_SUCCESS(status))
            return status;

        jctx = T8152GetJackCtx(jack);
        jctx->State = State;
        jctx->IsHeadsetMic = IsRender ? FALSE : TRUE;

        status = AcxPinAddJacks(pins[1], &jack, 1u);
        if (!NT_SUCCESS(status))
            return status;
        *OutJack = jack;
    }

    status = AcxCircuitAddPins(circuit, pins, T8152_PIN_COUNT);
    if (!NT_SUCCESS(status))
        return status;

    status = AcxDeviceAddCircuit(device, circuit);
    if (!NT_SUCCESS(status))
        return status;

    *OutCircuit = circuit;
    return STATUS_SUCCESS;

fail:
    if (init != NULL)
        AcxCircuitInitFree(init);
    return status;
}

NTSTATUS AppleAopT8152AcxCreateCircuits(PNTASI_AOP_T8152_STATE State)
{
    NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(nameHpai, L"Apple Internal Microphones");
    DECLARE_CONST_UNICODE_STRING(nameCout, L"Apple 3.5mm Headphones");
    DECLARE_CONST_UNICODE_STRING(nameCin,  L"Apple 3.5mm Headset Microphone");
    DECLARE_CONST_UNICODE_STRING(nameSpkr, L"Apple Internal Speakers");

    if (State == NULL)
        return STATUS_INVALID_PARAMETER;

    /* 1. Internal Microphones (hpai) */
    if (State->SvcHpai.Attached) {
        status = T8152CreateOneCircuit(State, NtasiT8152StreamHpai,
                                       &GUID_APPLE_T8152_HPAI_COMPONENT, &nameHpai,
                                       FALSE, &KSNODETYPE_MICROPHONE_ARRAY, FALSE,
                                       &State->CircuitHpai, NULL);
        if (!NT_SUCCESS(status))
            return status;
    }

    /* 2. 3.5mm Headphones (cout) & 3. Headset Mic (cin) with ACXJACK presence */
    if (State->JackCodecReady && State->SvcCout.Attached) {
        status = T8152CreateOneCircuit(State, NtasiT8152StreamCout,
                                       &GUID_APPLE_T8152_COUT_COMPONENT, &nameCout,
                                       TRUE, &KSNODETYPE_HEADPHONES, TRUE,
                                       &State->CircuitCout, &State->JackCout);
        if (!NT_SUCCESS(status))
            return status;
    }
    if (State->JackCodecReady && State->SvcCin.Attached) {
        status = T8152CreateOneCircuit(State, NtasiT8152StreamCin,
                                       &GUID_APPLE_T8152_CIN_COMPONENT, &nameCin,
                                       FALSE, &KSNODETYPE_MICROPHONE, TRUE,
                                       &State->CircuitCin, &State->JackCin);
        if (!NT_SUCCESS(status))
            return status;
    }

    /* 4. Protected Internal Speakers (spkr) */
    if (State->AmpsReady && State->SvcSpkr.Attached) {
        status = T8152CreateOneCircuit(State, NtasiT8152StreamSpkr,
                                       &GUID_APPLE_T8152_SPKR_COMPONENT,
                                       &nameSpkr,
                                       TRUE, &KSNODETYPE_SPEAKER, FALSE,
                                       &State->CircuitSpkr, NULL);
        if (!NT_SUCCESS(status))
            return status;
    }

    return STATUS_SUCCESS;
}
