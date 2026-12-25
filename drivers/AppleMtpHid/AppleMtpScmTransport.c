/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Portable Apple T8152 (M6) MTP SCM-over-RTKit shared-memory ring transport.
 */

#include "AppleMtpScmTransport.h"
#include "AppleDockChannel.h"

#include <stddef.h>

static uint32_t
AppleMtpScmRingUsed(
    uint32_t Producer,
    uint32_t Consumer,
    uint32_t Capacity
    )
{
    if (Producer >= Consumer)
        return Producer - Consumer;
    return Capacity - (Consumer - Producer);
}

static void
AppleMtpScmRingCopyOut(
    const volatile uint8_t *Data,
    uint32_t Capacity,
    uint32_t Offset,
    uint8_t *Out,
    uint32_t Length
    )
{
    uint32_t i;

    for (i = 0U; i < Length; i++) {
        uint32_t pos = Offset + i;
        if (pos >= Capacity)
            pos -= Capacity;
        Out[i] = Data[pos];
    }
}

static void
AppleMtpScmRingCopyIn(
    volatile uint8_t *Data,
    uint32_t Capacity,
    uint32_t Offset,
    const uint8_t *In,
    uint32_t Length
    )
{
    uint32_t i;

    for (i = 0U; i < Length; i++) {
        uint32_t pos = Offset + i;
        if (pos >= Capacity)
            pos -= Capacity;
        Data[pos] = In[i];
    }
}

APPLE_MTP_SCM_STATUS
AppleMtpScmRingAttach(
    APPLE_MTP_SCM_RING *Ring,
    void *Base,
    uint32_t TotalBytes,
    int IsTx
    )
{
    uint32_t capacity;
    uint32_t prod;
    uint32_t cons;

    if (Ring == NULL || Base == NULL ||
        TotalBytes <= APPLE_MTP_SCM_RING_HEADER_SIZE + 16U ||
        (TotalBytes & 3U) != 0U) {
        return AppleMtpScmErrArgument;
    }

    capacity = TotalBytes - APPLE_MTP_SCM_RING_HEADER_SIZE;
    Ring->Indices = (volatile uint32_t *)Base;
    Ring->Data = (volatile uint8_t *)Base + APPLE_MTP_SCM_RING_HEADER_SIZE;
    Ring->Capacity = capacity;

    prod = Ring->Indices[0];
    cons = Ring->Indices[1];
    if (prod >= capacity || (prod & 3U) != 0U ||
        cons >= capacity || (cons & 3U) != 0U) {
        return AppleMtpScmErrBadIndex;
    }

    Ring->Pos = IsTx ? prod : cons;
    return AppleMtpScmOk;
}

APPLE_MTP_SCM_STATUS
AppleMtpScmRingRx(
    APPLE_MTP_SCM_RING *Ring,
    uint8_t *Buffer,
    uint32_t BufferCapacity,
    uint32_t *FrameLength
    )
{
    uint32_t prod;
    uint32_t cons;
    uint32_t used;
    uint8_t hdr[APPLE_DOCKCHANNEL_PACKET_HEADER_SIZE];
    uint16_t bodyLen;
    uint32_t frameLen;
    uint32_t nextCons;

    if (Ring == NULL || Ring->Indices == NULL || Ring->Data == NULL ||
        FrameLength == NULL || (Buffer == NULL && BufferCapacity != 0U)) {
        return AppleMtpScmErrArgument;
    }
    *FrameLength = 0U;

    prod = Ring->Indices[0];
    cons = Ring->Indices[1];
    if (prod >= Ring->Capacity || (prod & 3U) != 0U || cons != Ring->Pos)
        return AppleMtpScmErrBadIndex;

    used = AppleMtpScmRingUsed(prod, cons, Ring->Capacity);
    if (used < APPLE_DOCKCHANNEL_PACKET_HEADER_SIZE +
                   APPLE_DOCKCHANNEL_PACKET_CHECKSUM_SIZE) {
        return AppleMtpScmEmpty;
    }

    AppleMtpScmRingCopyOut(Ring->Data, Ring->Capacity, cons, hdr,
                           APPLE_DOCKCHANNEL_PACKET_HEADER_SIZE);
    if (hdr[0] != APPLE_DOCKCHANNEL_PACKET_HEADER_SIZE)
        return AppleMtpScmErrBadFrame;

    bodyLen = (uint16_t)((uint16_t)hdr[2] | ((uint16_t)hdr[3] << 8));
    if ((bodyLen & 3U) != 0U)
        return AppleMtpScmErrBadFrame;

    frameLen = (uint32_t)APPLE_DOCKCHANNEL_PACKET_HEADER_SIZE +
               (uint32_t)bodyLen +
               (uint32_t)APPLE_DOCKCHANNEL_PACKET_CHECKSUM_SIZE;
    if (frameLen >= Ring->Capacity)
        return AppleMtpScmErrBadFrame;
    if (used < frameLen)
        return AppleMtpScmEmpty;

    nextCons = cons + frameLen;
    if (nextCons >= Ring->Capacity)
        nextCons -= Ring->Capacity;

    if (frameLen > BufferCapacity) {
        Ring->Pos = nextCons;
        Ring->Indices[1] = nextCons;
        return AppleMtpScmSkipped;
    }

    AppleMtpScmRingCopyOut(Ring->Data, Ring->Capacity, cons, Buffer, frameLen);
    Ring->Pos = nextCons;
    Ring->Indices[1] = nextCons;
    *FrameLength = frameLen;
    return AppleMtpScmOk;
}

APPLE_MTP_SCM_STATUS
AppleMtpScmRingTx(
    APPLE_MTP_SCM_RING *Ring,
    const uint8_t *Frame,
    uint32_t FrameLength
    )
{
    uint32_t prod;
    uint32_t cons;
    uint32_t used;
    uint32_t freeBytes;
    uint32_t nextProd;

    if (Ring == NULL || Ring->Indices == NULL || Ring->Data == NULL ||
        Frame == NULL) {
        return AppleMtpScmErrArgument;
    }
    if (FrameLength == 0U || (FrameLength & 3U) != 0U ||
        FrameLength + 4U >= Ring->Capacity) {
        return AppleMtpScmErrBadFrame;
    }

    prod = Ring->Indices[0];
    cons = Ring->Indices[1];
    if (prod != Ring->Pos || cons >= Ring->Capacity || (cons & 3U) != 0U)
        return AppleMtpScmErrBadIndex;

    used = AppleMtpScmRingUsed(prod, cons, Ring->Capacity);
    freeBytes = (Ring->Capacity - 1U) - used;
    if (freeBytes < FrameLength + 4U)
        return AppleMtpScmFull;

    AppleMtpScmRingCopyIn(Ring->Data, Ring->Capacity, prod, Frame, FrameLength);
    nextProd = prod + FrameLength;
    if (nextProd >= Ring->Capacity)
        nextProd -= Ring->Capacity;
    Ring->Pos = nextProd;
    Ring->Indices[0] = nextProd;
    return AppleMtpScmOk;
}
