/* SPDX-License-Identifier: MIT */
/*
 * AppleMcaAudio ACX layer: one CAPTURE circuit for the headset microphone on
 * the 3.5 mm jack.  One host pin, one bridge pin, four formats.
 *
 * ==========================================================================
 * WHY ACX AND NOT PORTCLS
 * ==========================================================================
 * This driver's README used to argue for a PortCls WaveRT miniport.  That
 * argument is superseded.  PortCls miniports are COM-lite interfaces whose C
 * form needs hand-written vtables, whereas ACX is plain C over WDF handles, the
 * pinned WDK ships acxstub.lib for ARM64, and the sibling AppleAopAudio driver
 * has already proved the toolchain end to end.  A capture-only circuit with a
 * fixed channel count is close to the smallest thing ACX can express.
 *
 * ==========================================================================
 * THE MICROPHONE IS MONO.  THAT IS AN ADT FACT, NOT A SIMPLIFICATION.
 * ==========================================================================
 * /arm-io/mca2/mca2b/audio-codec-input declares ONE receive channel (mask 0x1)
 * at 32-bit slots.  The CS42L84's capture DAI is channels_min == channels_max
 * == 1 for the same reason: the headset ring carries one electret, not two.
 * Publishing a stereo endpoint here would mean inventing a second channel.
 *
 * NOTHING IN THIS FILE CAN RENDER.  The circuit type is AcxCircuitTypeCapture,
 * there is no render pin anywhere in it, and EvtAcxStreamSetRenderPacket is
 * left NULL so a mistaken render request fails instead of being serviced.
 *
 * The driver as a whole does have a render path -- the internal speakers, in
 * AppleMcaAcxRender.c -- and keeping it in a different translation unit is
 * what keeps the paragraph above true rather than aspirational.
 *
 * The headphone side of this same codec is reachable in hardware and is still
 * deliberately absent from the software: the speaker render path drives the
 * TAS2764 array on MCA cluster 0, not the CS42L84's line output.
 */

#include <initguid.h>

#include "AppleMcaAudio.h"

#include "AppleMcaKsCompat.h"

#include <ks.h>
/*
 * mmreg.h must come before ksmedia.h.  ksmedia.h guards
 * KSDATAFORMAT_WAVEFORMATEXTENSIBLE behind
 * `#if defined(_INC_MMSYSTEM) || defined(_INC_MMREG)`, so without this the
 * struct silently does not exist and the error points at an unrelated ACX
 * typedef.
 */
#include <mmreg.h>
#include <ksmedia.h>

/* {9a4b1c07-3e52-4a88-b6d1-71c0f4a9e332} -- AppleMcaAudio capture circuit */
DEFINE_GUID(GUID_APPLE_MCA_AUDIO_COMPONENT, 0x9a4b1c07, 0x3e52, 0x4a88, 0xb6, 0xd1, 0x71,
            0xc0, 0xf4, 0xa9, 0xe3, 0x32);

#define NTASI_MCA_PIN_HOST_CAPTURE 0u
#define NTASI_MCA_PIN_BRIDGE       1u
#define NTASI_MCA_PIN_COUNT        2u

/*
 * The rates the ADT's `data-sources` blob advertises for mca2b, intersected
 * with the CS42L84 PLL table rows for a bclk ratio of 64.  32-bit containers,
 * because the MCA receive slot is 32 bits wide and the DMA adapter's RX pad is
 * therefore zero: exposing 16-bit would mean the driver converting, and this
 * driver does not convert.
 */
#define NTASI_MCA_MIC_CHANNELS    1u
#define NTASI_MCA_MIC_SAMPLE_BITS 32u
#define NTASI_MCA_MIC_RATE_COUNT  4u

static const ULONG g_McaMicRates[NTASI_MCA_MIC_RATE_COUNT] = {
    48000u, 44100u, 96000u, 88200u,
};

typedef struct _NTASI_MCA_STREAM_CONTEXT {
    PNTASI_MCA_ADAPTER Adapter;
    ACXSTREAM          Stream;
    PACX_RTPACKET      Packets;
    PMDL              *PacketMdls;
    PUCHAR            *PacketBuffers;
    BOOLEAN            SingleBuffer;
    ULONG              PacketCount;
    ULONG              PacketSize;
    ULONG              WriteOffset; /* byte cursor inside Buffer */
    ULONGLONG          PacketsCompleted;
    ULONGLONG          FramesCaptured;
    ULONGLONG          LastPacketQpc;
    ULONG              SampleRate;
    BOOLEAN            Running;
} NTASI_MCA_STREAM_CONTEXT, *PNTASI_MCA_STREAM_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NTASI_MCA_STREAM_CONTEXT, AppleMcaGetStreamContext)

/* --------------------------------------------------------- the formats -- */

static VOID AppleMcaFillFormat(PKSDATAFORMAT_WAVEFORMATEXTENSIBLE Format, ULONG Rate)
{
    const WORD block_align =
        (WORD)(NTASI_MCA_MIC_CHANNELS * (NTASI_MCA_MIC_SAMPLE_BITS / 8u));

    RtlZeroMemory(Format, sizeof(*Format));

    Format->DataFormat.FormatSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    Format->DataFormat.Flags = 0;
    Format->DataFormat.SampleSize = block_align;
    Format->DataFormat.Reserved = 0;
    Format->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    Format->DataFormat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    Format->DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;

    Format->WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    Format->WaveFormatExt.Format.nChannels = (WORD)NTASI_MCA_MIC_CHANNELS;
    Format->WaveFormatExt.Format.nSamplesPerSec = Rate;
    Format->WaveFormatExt.Format.wBitsPerSample = (WORD)NTASI_MCA_MIC_SAMPLE_BITS;
    Format->WaveFormatExt.Format.nBlockAlign = block_align;
    Format->WaveFormatExt.Format.nAvgBytesPerSec = Rate * block_align;
    Format->WaveFormatExt.Format.cbSize =
        sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);

    /*
     * The CS42L84's ADC is 24-bit.  The MCA receive slot is 32 bits and the
     * DMA adapter's RX_MSB_PAD is 32 - 32 == 0, so the sample arrives
     * left-justified in a 32-bit container with the low bits undefined.
     * Declaring 24 valid bits inside a 32-bit container is the honest
     * description of that, and it is what stops the audio engine treating ADC
     * noise in the low byte as signal.
     */
    Format->WaveFormatExt.Samples.wValidBitsPerSample = 24;
    Format->WaveFormatExt.dwChannelMask = SPEAKER_FRONT_CENTER;
    Format->WaveFormatExt.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
}

static NTSTATUS AppleMcaCreateFormatList(WDFDEVICE Device, ACXDATAFORMATLIST *OutList)
{
    KSDATAFORMAT_WAVEFORMATEXTENSIBLE format;
    ACX_DATAFORMAT_CONFIG formatConfig;
    ACX_DATAFORMAT_LIST_CONFIG listConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    ACXDATAFORMAT dataFormat = NULL;
    ACXDATAFORMAT defaultFormat = NULL;
    ACXDATAFORMATLIST list = NULL;
    NTSTATUS status;
    ULONG i;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    ACX_DATAFORMAT_LIST_CONFIG_INIT(&listConfig);
    status = AcxDataFormatListCreate(Device, &attributes, &listConfig, &list);
    if (!NT_SUCCESS(status))
        return status;

    for (i = 0; i < NTASI_MCA_MIC_RATE_COUNT; i++) {
        AppleMcaFillFormat(&format, g_McaMicRates[i]);

        WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
        attributes.ParentObject = list;
        ACX_DATAFORMAT_CONFIG_INIT_KS(&formatConfig, &format);
        status = AcxDataFormatCreate(Device, &attributes, &formatConfig, &dataFormat);
        if (!NT_SUCCESS(status))
            return status;

        status = AcxDataFormatListAddDataFormat(list, dataFormat);
        if (!NT_SUCCESS(status))
            return status;

        if (i == 0)
            defaultFormat = dataFormat;
    }

    /* 48 kHz is first in the table and is the default: it is the rate the
     * speaker link already runs the rest of the complex at. */
    status = AcxDataFormatListAssignDefaultDataFormat(list, defaultFormat);
    if (!NT_SUCCESS(status))
        return status;

    *OutList = list;
    return STATUS_SUCCESS;
}

static BOOLEAN AppleMcaRateSupported(ULONG Rate)
{
    ULONG i;

    for (i = 0; i < NTASI_MCA_MIC_RATE_COUNT; i++) {
        if (g_McaMicRates[i] == Rate)
            return TRUE;
    }
    return FALSE;
}

/* ------------------------------------------------------ packet delivery -- */

/*
 * Called from the capture timer with CaptureLock held, once per completed DMA
 * period.  ACX packets and DMA periods are deliberately NOT the same size: the
 * OS picks the packet size and the DMA period is fixed by the ring geometry, so
 * this copies with a byte cursor and completes a packet whenever the cursor
 * crosses one.
 *
 * The copy also decouples the audio engine's shared buffer from DART-mapped
 * memory.  Handing ACX the DMA buffer directly would be zero-copy and would
 * mean the OS holding a pointer into a region a bus master is actively writing.
 * At 192 KB/s the copy is not worth arguing about.
 */
VOID AppleMcaAcxDeliverLocked(PNTASI_MCA_ADAPTER Adapter, const VOID *Frames,
                              ULONG FrameCount)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = (PNTASI_MCA_STREAM_CONTEXT)Adapter->AcxStreamContext;
    const UCHAR *source = (const UCHAR *)Frames;
    ULONG remaining;

    if (ctx == NULL || !ctx->Running || ctx->PacketBuffers == NULL ||
        ctx->PacketSize == 0u) {
        return;
    }

    remaining = FrameCount * (NTASI_MCA_MIC_CHANNELS * (NTASI_MCA_MIC_SAMPLE_BITS / 8u));

    while (remaining != 0u) {
        ULONG packet_index = ctx->WriteOffset / ctx->PacketSize;
        ULONG in_packet = ctx->WriteOffset % ctx->PacketSize;
        ULONG space = ctx->PacketSize - in_packet;
        ULONG chunk = (remaining < space) ? remaining : space;

        if (packet_index >= ctx->PacketCount) {
            /* Cannot happen: WriteOffset is kept modulo the whole buffer.
             * Refuse rather than write past the allocation. */
            ctx->WriteOffset = 0;
            return;
        }

        RtlCopyMemory(ctx->PacketBuffers[packet_index] + in_packet, source, chunk);
        source += chunk;
        remaining -= chunk;
        ctx->WriteOffset += chunk;
        ctx->FramesCaptured +=
            chunk / (NTASI_MCA_MIC_CHANNELS * (NTASI_MCA_MIC_SAMPLE_BITS / 8u));

        if (ctx->WriteOffset % ctx->PacketSize == 0u) {
            LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);

            ctx->LastPacketQpc = (ULONGLONG)qpc.QuadPart;
            ctx->PacketsCompleted++;
            if (ctx->WriteOffset >= ctx->PacketSize * ctx->PacketCount) {
                ctx->WriteOffset = 0;
            }
            (VOID)AcxRtStreamNotifyPacketComplete(ctx->Stream,
                                                  ctx->PacketsCompleted - 1ull,
                                                  ctx->LastPacketQpc);
        }
    }
}

/* ------------------------------------------------------ stream callbacks - */

static NTSTATUS AppleMcaEvtStreamPrepareHardware(ACXSTREAM Stream)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = AppleMcaGetStreamContext(Stream);

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    /*
     * Deliberately empty.  The codec, the cluster and the DART domain are
     * brought up in the device's PrepareHardware; an ACX stream transition must
     * not be able to re-run hardware bring-up.
     */
    return STATUS_SUCCESS;
}

static NTSTATUS AppleMcaEvtStreamReleaseHardware(ACXSTREAM Stream)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = AppleMcaGetStreamContext(Stream);

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_SUCCESS;

    AppleMcaJackStopCapture(ctx->Adapter);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleMcaEvtStreamRun(ACXSTREAM Stream)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = AppleMcaGetStreamContext(Stream);
    NTSTATUS status;

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    AppleMcaWakeCaptureTimer(ctx->Adapter);
    status = AppleMcaJackStartCapture(ctx->Adapter, ctx->SampleRate,
                                      NTASI_MCA_MIC_SAMPLE_BITS);
    if (!NT_SUCCESS(status))
        return status;

    WdfSpinLockAcquire(ctx->Adapter->CaptureLock);
    ctx->WriteOffset = 0;
    ctx->PacketsCompleted = 0;
    ctx->FramesCaptured = 0;
    ctx->Running = TRUE;
    ctx->Adapter->AcxStreamRunning = TRUE;
    WdfSpinLockRelease(ctx->Adapter->CaptureLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleMcaEvtStreamPause(ACXSTREAM Stream)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = AppleMcaGetStreamContext(Stream);

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->Adapter->CaptureLock);
    ctx->Running = FALSE;
    ctx->Adapter->AcxStreamRunning = FALSE;
    WdfSpinLockRelease(ctx->Adapter->CaptureLock);

    AppleMcaJackStopCapture(ctx->Adapter);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleMcaEvtStreamGetHwLatency(ACXSTREAM Stream, ULONG *FifoSize,
                                              ULONG *Delay)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = AppleMcaGetStreamContext(Stream);

    UNREFERENCED_PARAMETER(ctx);

    /*
     * ADMAC's per-channel FIFO threshold for a 4-byte word is 0x18 * 4 bytes.
     * The added delay is the poll cadence: with no interrupt connected, a
     * completed period is not visible to the host until the next timer tick, so
     * the honest number is the tick period in 100 ns units.
     */
    *FifoSize = 0x18u * (NTASI_MCA_MIC_SAMPLE_BITS / 8u);
    *Delay = NTASI_MCA_CAPTURE_TIMER_MS * 10000u;
    return STATUS_SUCCESS;
}

static VOID AppleMcaFreePacketArray(PNTASI_MCA_STREAM_CONTEXT Context)
{
    ULONG index;

    if (Context->PacketMdls != NULL) {
        for (index = 0; index < Context->PacketCount; index++) {
            if (Context->PacketMdls[index] != NULL) {
                PVOID raw = MmGetMdlVirtualAddress(Context->PacketMdls[index]);

                IoFreeMdl(Context->PacketMdls[index]);
                if (raw != NULL)
                    ExFreePoolWithTag(raw, NTASI_MCA_POOL_TAG);
            }
        }
        ExFreePoolWithTag(Context->PacketMdls, NTASI_MCA_POOL_TAG);
        Context->PacketMdls = NULL;
    }
    if (Context->PacketBuffers != NULL) {
        ExFreePoolWithTag(Context->PacketBuffers, NTASI_MCA_POOL_TAG);
        Context->PacketBuffers = NULL;
    }
    if (Context->Packets != NULL) {
        ExFreePoolWithTag(Context->Packets, NTASI_MCA_POOL_TAG);
        Context->Packets = NULL;
    }
    Context->SingleBuffer = FALSE;
    Context->PacketCount = 0;
    Context->PacketSize = 0;
    Context->WriteOffset = 0;
}

static NTSTATUS AppleMcaEvtStreamAllocateRtPackets(ACXSTREAM Stream, ULONG PacketCount,
                                                   ULONG PacketSize,
                                                   PACX_RTPACKET *Packets)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = AppleMcaGetStreamContext(Stream);
    PACX_RTPACKET packets = NULL;
    PMDL *mdls = NULL;
    PUCHAR *buffers = NULL;
    ULONG allocBytes;
    ULONG firstPacketOffset;
    NTSTATUS status;
    ULONG index;
    ULONG frame_bytes =
        NTASI_MCA_MIC_CHANNELS * (NTASI_MCA_MIC_SAMPLE_BITS / 8u);

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (PacketCount == 0u || PacketSize == 0u)
        return STATUS_INVALID_PARAMETER;
    /* A packet that is not a whole number of frames would put a sample across
     * a packet boundary, which the delivery cursor has no way to express. */
    if ((PacketSize % frame_bytes) != 0u)
        return STATUS_INVALID_PARAMETER;
    if (PacketCount > 64u || PacketSize > (1u << 20))
        return STATUS_INVALID_PARAMETER;

    AppleMcaFreePacketArray(ctx);

    packets = (PACX_RTPACKET)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             sizeof(ACX_RTPACKET) * PacketCount,
                                             NTASI_MCA_POOL_TAG);
    mdls = (PMDL *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                   sizeof(PMDL) * PacketCount,
                                   NTASI_MCA_POOL_TAG);
    buffers = (PUCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                        sizeof(PUCHAR) * PacketCount,
                                        NTASI_MCA_POOL_TAG);
    if (packets == NULL || mdls == NULL || buffers == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    allocBytes = (ULONG)ROUND_TO_PAGES((SIZE_T)PacketSize);
    firstPacketOffset = allocBytes - PacketSize;

    for (index = 0; index < PacketCount; index++) {
        PUCHAR raw = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, allocBytes,
                                             NTASI_MCA_POOL_TAG);
        ULONG offset = (index == 0u) ? firstPacketOffset : 0u;
        PMDL mdl;

        if (raw == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        mdl = IoAllocateMdl(raw, allocBytes, FALSE, FALSE, NULL);
        if (mdl == NULL) {
            ExFreePoolWithTag(raw, NTASI_MCA_POOL_TAG);
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        MmBuildMdlForNonPagedPool(mdl);
        mdls[index] = mdl;
        buffers[index] = raw + offset;

        ACX_RTPACKET_INIT(&packets[index]);
        WDF_MEMORY_DESCRIPTOR_INIT_MDL(&packets[index].RtPacketBuffer, mdl,
                                       allocBytes);
        packets[index].RtPacketOffset = offset;
        packets[index].RtPacketSize = PacketSize;
    }

    WdfSpinLockAcquire(ctx->Adapter->CaptureLock);
    ctx->Packets = packets;
    ctx->PacketMdls = mdls;
    ctx->PacketBuffers = buffers;
    ctx->SingleBuffer = FALSE;
    ctx->PacketCount = PacketCount;
    ctx->PacketSize = PacketSize;
    ctx->WriteOffset = 0;
    WdfSpinLockRelease(ctx->Adapter->CaptureLock);

    *Packets = packets;
    return STATUS_SUCCESS;

fail:
    if (mdls != NULL) {
        for (index = 0; index < PacketCount; index++) {
            if (mdls[index] != NULL) {
                PVOID raw = MmGetMdlVirtualAddress(mdls[index]);

                IoFreeMdl(mdls[index]);
                if (raw != NULL)
                    ExFreePoolWithTag(raw, NTASI_MCA_POOL_TAG);
            }
        }
        ExFreePoolWithTag(mdls, NTASI_MCA_POOL_TAG);
    }
    if (buffers != NULL)
        ExFreePoolWithTag(buffers, NTASI_MCA_POOL_TAG);
    if (packets != NULL)
        ExFreePoolWithTag(packets, NTASI_MCA_POOL_TAG);
    return status;
}

static VOID AppleMcaEvtStreamFreeRtPackets(ACXSTREAM Stream, PACX_RTPACKET Packets,
                                           ULONG PacketCount)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = AppleMcaGetStreamContext(Stream);

    UNREFERENCED_PARAMETER(Packets);
    UNREFERENCED_PARAMETER(PacketCount);

    if (ctx == NULL)
        return;

    if (ctx->Adapter != NULL) {
        WdfSpinLockAcquire(ctx->Adapter->CaptureLock);
        ctx->Running = FALSE;
        WdfSpinLockRelease(ctx->Adapter->CaptureLock);
    }
    AppleMcaFreePacketArray(ctx);
}

static NTSTATUS AppleMcaEvtStreamGetCapturePacket(ACXSTREAM Stream,
                                                  PULONG LastCapturePacket,
                                                  PULONGLONG QPCPacketStart,
                                                  PBOOLEAN MoreData)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = AppleMcaGetStreamContext(Stream);

    if (ctx == NULL || ctx->Adapter == NULL || ctx->PacketCount == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    /*
     * MONOTONIC, not modulo the packet count.  "The number advances with each
     * captured buffer.  From the packet number the OS can derive the packet
     * location within the audio buffer and can also derive the stream position
     * of the packet relative to start of stream" -- so a wrapped index tells
     * the OS the stream restarts every PacketCount packets, which is a
     * position that walks backwards several times a second.
     *
     * The last captured packet is the one before the current one, exactly as
     * Microsoft's own sample computes it.  Before anything has completed that
     * underflows to 0xFFFFFFFF, and it is left that way deliberately: the OS
     * is documented to call this after a packet-complete notification, and
     * answering 0 would claim packet 0 holds captured audio when nothing has
     * been captured at all.
     */
    WdfSpinLockAcquire(ctx->Adapter->CaptureLock);
    *LastCapturePacket = (ULONG)ctx->PacketsCompleted - 1u;
    *QPCPacketStart = ctx->LastPacketQpc;
    WdfSpinLockRelease(ctx->Adapter->CaptureLock);

    /* FALSE: one period is delivered per poll tick, so there is never a second
     * packet already waiting when this returns.  "If the driver returns FALSE,
     * then capture is operating at real time." */
    *MoreData = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleMcaEvtStreamGetCurrentPacket(ACXSTREAM Stream, PULONG CurrentPacket)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = AppleMcaGetStreamContext(Stream);

    if (ctx == NULL || ctx->Adapter == NULL || ctx->PacketCount == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    /* The monotonic index of the packet being filled now; see the note in
     * AppleMcaEvtStreamGetCapturePacket on why this is not reduced. */
    WdfSpinLockAcquire(ctx->Adapter->CaptureLock);
    *CurrentPacket = (ULONG)ctx->PacketsCompleted;
    WdfSpinLockRelease(ctx->Adapter->CaptureLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleMcaEvtStreamGetPresentationPosition(ACXSTREAM Stream,
                                                         PULONGLONG PositionInBlocks,
                                                         PULONGLONG QPCPosition)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = AppleMcaGetStreamContext(Stream);
    LARGE_INTEGER qpc;

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    qpc = KeQueryPerformanceCounter(NULL);

    WdfSpinLockAcquire(ctx->Adapter->CaptureLock);
    *PositionInBlocks = ctx->FramesCaptured;
    WdfSpinLockRelease(ctx->Adapter->CaptureLock);

    *QPCPosition = (ULONGLONG)qpc.QuadPart;
    return STATUS_SUCCESS;
}

static VOID AppleMcaEvtStreamCleanup(WDFOBJECT Object)
{
    PNTASI_MCA_STREAM_CONTEXT ctx = AppleMcaGetStreamContext((ACXSTREAM)Object);

    if (ctx == NULL || ctx->Adapter == NULL)
        return;

    WdfSpinLockAcquire(ctx->Adapter->CaptureLock);
    ctx->Running = FALSE;
    if (ctx->Adapter->AcxStreamContext == ctx) {
        ctx->Adapter->AcxStreamContext = NULL;
        ctx->Adapter->AcxStreamRunning = FALSE;
    }
    WdfSpinLockRelease(ctx->Adapter->CaptureLock);

    AppleMcaFreePacketArray(ctx);
}

static NTSTATUS AppleMcaEvtCircuitCreateStream(WDFDEVICE Device, ACXCIRCUIT Circuit,
                                               ACXPIN Pin, PACXSTREAM_INIT StreamInit,
                                               ACXDATAFORMAT StreamFormat,
                                               const GUID *SignalProcessingMode,
                                               ACXOBJECTBAG VarArguments)
{
    PNTASI_MCA_ADAPTER adapter = AppleMcaAdapterFromDevice(Device);
    ACX_STREAM_CALLBACKS streamCallbacks;
    ACX_RT_STREAM_CALLBACKS rtCallbacks;
    WDF_OBJECT_ATTRIBUTES attributes;
    PNTASI_MCA_STREAM_CONTEXT ctx;
    ACXSTREAM stream = NULL;
    ULONG rate;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Circuit);
    UNREFERENCED_PARAMETER(SignalProcessingMode);
    UNREFERENCED_PARAMETER(VarArguments);

    if (adapter == NULL || !adapter->JackReady || !adapter->DartInstalled)
        return STATUS_DEVICE_NOT_READY;
    if (AcxPinGetId(Pin) != NTASI_MCA_PIN_HOST_CAPTURE)
        return STATUS_NOT_SUPPORTED;

    rate = AcxDataFormatGetSampleRate(StreamFormat);
    if (!AppleMcaRateSupported(rate) ||
        AcxDataFormatGetChannelsCount(StreamFormat) != NTASI_MCA_MIC_CHANNELS ||
        AcxDataFormatGetBitsPerSample(StreamFormat) != NTASI_MCA_MIC_SAMPLE_BITS)
        return STATUS_NOT_SUPPORTED;

    ACX_STREAM_CALLBACKS_INIT(&streamCallbacks);
    streamCallbacks.EvtAcxStreamPrepareHardware = AppleMcaEvtStreamPrepareHardware;
    streamCallbacks.EvtAcxStreamReleaseHardware = AppleMcaEvtStreamReleaseHardware;
    streamCallbacks.EvtAcxStreamRun = AppleMcaEvtStreamRun;
    streamCallbacks.EvtAcxStreamPause = AppleMcaEvtStreamPause;
    status = AcxStreamInitAssignAcxStreamCallbacks(StreamInit, &streamCallbacks);
    if (!NT_SUCCESS(status))
        return status;

    ACX_RT_STREAM_CALLBACKS_INIT(&rtCallbacks);
    rtCallbacks.EvtAcxStreamGetHwLatency = AppleMcaEvtStreamGetHwLatency;
    rtCallbacks.EvtAcxStreamAllocateRtPackets = AppleMcaEvtStreamAllocateRtPackets;
    rtCallbacks.EvtAcxStreamFreeRtPackets = AppleMcaEvtStreamFreeRtPackets;
    rtCallbacks.EvtAcxStreamGetCapturePacket = AppleMcaEvtStreamGetCapturePacket;
    rtCallbacks.EvtAcxStreamGetCurrentPacket = AppleMcaEvtStreamGetCurrentPacket;
    rtCallbacks.EvtAcxStreamGetPresentationPosition =
        AppleMcaEvtStreamGetPresentationPosition;
    /* EvtAcxStreamSetRenderPacket stays NULL.  This circuit cannot render. */
    status = AcxStreamInitAssignAcxRtStreamCallbacks(StreamInit, &rtCallbacks);
    if (!NT_SUCCESS(status))
        return status;

    AcxStreamInitSetAcxRtStreamSupportsNotifications(StreamInit);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, NTASI_MCA_STREAM_CONTEXT);
    /*
     * The capture timer reaches into this context every tick.  Without a
     * cleanup callback the adapter would keep a pointer to it after ACX
     * deleted the stream object, and the next tick would write into freed
     * pool.  Registering the callback is not optional bookkeeping.
     */
    attributes.EvtCleanupCallback = AppleMcaEvtStreamCleanup;
    status = AcxRtStreamCreate(Device, Circuit, &attributes, &StreamInit, &stream);
    if (!NT_SUCCESS(status))
        return status;

    ctx = AppleMcaGetStreamContext(stream);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Adapter = adapter;
    ctx->Stream = stream;
    ctx->SampleRate = rate;

    WdfSpinLockAcquire(adapter->CaptureLock);
    adapter->AcxStreamContext = ctx;
    WdfSpinLockRelease(adapter->CaptureLock);
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------- the circuit -- */

typedef struct _NTASI_MCA_JACK_CONTEXT {
    PNTASI_MCA_ADAPTER Adapter;
    BOOLEAN            Headphones;
} NTASI_MCA_JACK_CONTEXT, *PNTASI_MCA_JACK_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NTASI_MCA_JACK_CONTEXT, AppleMcaGetJackContext)

static NTSTATUS AppleMcaEvtJackPresence(ACXJACK Jack, PBOOLEAN IsConnected)
{
    PNTASI_MCA_JACK_CONTEXT ctx = AppleMcaGetJackContext(Jack);
    PNTASI_MCA_ADAPTER adapter;

    if (ctx == NULL || ctx->Adapter == NULL || IsConnected == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    adapter = ctx->Adapter;

    *IsConnected = (BOOLEAN)(adapter->JackReady &&
        (ctx->Headphones ? adapter->JackTipState == NTASI_CS42L84_PLUG
                         : adapter->JackHeadsetType == NTASI_CS42L84_HS_HEADSET));
    return STATUS_SUCCESS;
}

NTSTATUS AppleMcaAcxCreateJack(PNTASI_MCA_ADAPTER Adapter, PVOID Pin,
                               BOOLEAN Headphones, PVOID *OutJack)
{
    ACX_JACK_CONFIG config;
    ACX_JACK_CALLBACKS callbacks;
    ACXJACK jack = NULL;
    PNTASI_MCA_JACK_CONTEXT ctx;
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    if (Adapter == NULL || Pin == NULL || OutJack == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    ACX_JACK_CALLBACKS_INIT(&callbacks);
    callbacks.EvtAcxJackRetrievePresenceState = AppleMcaEvtJackPresence;
    ACX_JACK_CONFIG_INIT(&config);
    /* On J316s the headphone pin is the only safe render endpoint, so keep it
     * enumerated across unplug while still requiring a detected tip and
     * verified speaker shutdown before unmuting the DAC. */
    if (Headphones && Adapter->J316s) {
        config.Flags = AcxJackConfigNoFlags;
    } else {
        config.Flags = AcxJackConfigJackDetection;
        config.Callbacks = &callbacks;
    }
    config.Description.ChannelMapping = Headphones
                                            ? (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT)
                                            : SPEAKER_FRONT_CENTER;
    config.Description.ConnectionType = AcxConnType3Point5mm;
    config.Description.GeoLocation = AcxGeoLocLeft;
    config.Description.GenLocation = AcxGenLocPrimaryBox;
    config.Description.PortConnection = AcxPortConnJack;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, NTASI_MCA_JACK_CONTEXT);
    attributes.ParentObject = (ACXPIN)Pin;
    status = AcxJackCreate((ACXPIN)Pin, &attributes, &config, &jack);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = AppleMcaGetJackContext(jack);
    ctx->Adapter = Adapter;
    ctx->Headphones = Headphones;
    status = AcxPinAddJacks((ACXPIN)Pin, &jack, 1u);
    if (NT_SUCCESS(status)) {
        *OutJack = jack;
    }
    return status;
}

VOID AppleMcaAcxNotifyJackState(PNTASI_MCA_ADAPTER Adapter)
{
    if (Adapter == NULL) {
        return;
    }
    if (!Adapter->J316s && Adapter->AcxHeadphoneJack != NULL) {
        AcxJackChangeStateNotification((ACXJACK)Adapter->AcxHeadphoneJack);
    }
    if (Adapter->AcxHeadsetMicJack != NULL) {
        AcxJackChangeStateNotification((ACXJACK)Adapter->AcxHeadsetMicJack);
    }
}

NTSTATUS AppleMcaAcxCreateCaptureCircuit(PNTASI_MCA_ADAPTER Adapter)
{
    WDFDEVICE device = Adapter->Device;
    PACXCIRCUIT_INIT circuitInit = NULL;
    ACX_PIN_CONFIG pinConfig;
    ACXDATAFORMATLIST formatList = NULL;
    ACXPIN pins[NTASI_MCA_PIN_COUNT];
    WDF_OBJECT_ATTRIBUTES attributes;
    ACXCIRCUIT circuit = NULL;
    NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(circuitName, L"Apple Headset Microphone");

    /*
     * Only publish an endpoint when there is really something behind it.  A
     * capture endpoint that returns silence would be selected as the default
     * microphone and would fail with no error anywhere, which is strictly worse
     * than having no microphone at all.
     */
    if (!Adapter->JackReady || !Adapter->DartInstalled) {
        return STATUS_DEVICE_NOT_READY;
    }

    circuitInit = AcxCircuitInitAllocate(device);
    if (circuitInit == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    AcxCircuitInitSetComponentId(circuitInit, &GUID_APPLE_MCA_AUDIO_COMPONENT);
    status = AcxCircuitInitAssignName(circuitInit, &circuitName);
    if (!NT_SUCCESS(status))
        goto fail;

    AcxCircuitInitSetCircuitType(circuitInit, AcxCircuitTypeCapture);

    status = AcxCircuitInitAssignAcxCreateStreamCallback(circuitInit,
                                                         AppleMcaEvtCircuitCreateStream);
    if (!NT_SUCCESS(status))
        goto fail;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = AcxCircuitCreate(device, &attributes, &circuitInit, &circuit);
    if (!NT_SUCCESS(status))
        goto fail;
    circuitInit = NULL; /* AcxCircuitCreate consumed it. */

    status = AppleMcaCreateFormatList(device, &formatList);
    if (!NT_SUCCESS(status))
        return status;

    /* Pin 0: the host-facing capture pin.  Data leaves the circuit here. */
    ACX_PIN_CONFIG_INIT_ID(&pinConfig, NTASI_MCA_PIN_HOST_CAPTURE);
    pinConfig.Type = AcxPinTypeSource;
    pinConfig.Communication = AcxPinCommunicationSink;
    pinConfig.Category = &KSCATEGORY_AUDIO;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attributes, &pinConfig, &pins[0]);
    if (!NT_SUCCESS(status))
        return status;

    status = AcxPinAssignModeDataFormatList(pins[0], &AUDIO_SIGNALPROCESSINGMODE_DEFAULT,
                                            formatList);
    if (!NT_SUCCESS(status))
        return status;

    /* Pin 1: the bridge to the physical jack. */
    ACX_PIN_CONFIG_INIT_ID(&pinConfig, NTASI_MCA_PIN_BRIDGE);
    pinConfig.Type = AcxPinTypeSink;
    pinConfig.Communication = AcxPinCommunicationNone;
    pinConfig.Category = &KSNODETYPE_MICROPHONE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attributes, &pinConfig, &pins[1]);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleMcaAcxCreateJack(Adapter, pins[1], FALSE, &Adapter->AcxHeadsetMicJack);
    if (!NT_SUCCESS(status))
        return status;

    status = AcxCircuitAddPins(circuit, pins, NTASI_MCA_PIN_COUNT);
    if (!NT_SUCCESS(status))
        return status;

    status = AcxDeviceAddCircuit(device, circuit);
    if (!NT_SUCCESS(status))
        return status;

    Adapter->AcxCircuit = circuit;
    Adapter->Telemetry.AcxCircuitCreated = TRUE;
    return STATUS_SUCCESS;

fail:
    if (circuitInit != NULL)
        AcxCircuitInitFree(circuitInit);
    return status;
}

/* ---------------------------------------------------------- device init -- */

NTSTATUS AppleMcaAcxPrepareDeviceInit(PWDFDEVICE_INIT DeviceInit)
{
    ACX_DEVICEINIT_CONFIG config;

    /*
     * This must run BEFORE WdfDeviceCreate.  Doing it afterwards is the classic
     * ACX mistake and shows up as a device that enumerates but has no audio
     * endpoint anywhere.
     */
    ACX_DEVICEINIT_CONFIG_INIT(&config);
    return AcxDeviceInitInitialize(DeviceInit, &config);
}

NTSTATUS AppleMcaAcxInitializeDevice(PNTASI_MCA_ADAPTER Adapter)
{
    ACX_DEVICE_CONFIG config;

    ACX_DEVICE_CONFIG_INIT(&config);
    return AcxDeviceInitialize(Adapter->Device, &config);
}
