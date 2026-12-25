/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Portable Apple T8152 (M6) MTP SCM-over-RTKit shared-memory ring transport.
 *
 * On T8152/J804, MTP runs over an ASCWrap-v8 RTKit coprocessor (endpoint 0x20)
 * exchanging DockChannel-HID frames through 2 MiB TX/RX shared-memory rings
 * mapped on dart-sbr SID 4, rather than a DockChannel MMIO FIFO.
 *
 * Protocol contract matches aura/src/hv/windows/mtp_scm.h:
 *   - Ring layout: 8-byte header (u32 producer, u32 consumer), followed by
 *     `Capacity = Bytes - 8` data bytes wrapping byte-wise.
 *   - Producer and consumer indices are 4-byte aligned and < Capacity.
 *   - Frame layout: 8-byte DockChannel header (`hdr_len == 8`), `BodyLength`
 *     bytes (multiple of 4), and 4-byte checksum.
 *   - Doorbells on RTKit EP 0x20: 0x01 (IOP -> AP) and 0x02 (AP -> IOP).
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define APPLE_MTP_SCM_EP                 0x20U
#define APPLE_MTP_SCM_IOP_DOORBELL       0x01U
#define APPLE_MTP_SCM_AP_DOORBELL        0x02U
#define APPLE_MTP_SCM_IOP_FIFO           0xa0U
#define APPLE_MTP_SCM_WAKE_FIFO          0xa1U
#define APPLE_MTP_SCM_AP_FIFO            0xb0U
#define APPLE_MTP_SCM_POWER              0xfdU
#define APPLE_MTP_SCM_IOP_READY          0xfeU
#define APPLE_MTP_SCM_AHT_READY          0xffU
#define APPLE_MTP_SCM_POWER_ON           2U

#define APPLE_MTP_SCM_RING_HEADER_SIZE   8U
#define APPLE_MTP_SCM_RING_DEFAULT_BYTES UINT32_C(0x200000)
#define APPLE_MTP_SCM_WAKE_RING_BYTES    UINT32_C(0x4000)

typedef enum _APPLE_MTP_SCM_STATUS {
    AppleMtpScmOk = 0,
    AppleMtpScmEmpty = 1,
    AppleMtpScmFull = 2,
    AppleMtpScmSkipped = 3,
    AppleMtpScmErrArgument = -1,
    AppleMtpScmErrBadIndex = -2,
    AppleMtpScmErrBadFrame = -3
} APPLE_MTP_SCM_STATUS;

typedef struct _APPLE_MTP_SCM_RING {
    volatile uint32_t *Indices; /* [0] = producer, [1] = consumer */
    volatile uint8_t *Data;
    uint32_t Capacity;
    uint32_t Pos; /* RX: consumer we last published; TX: producer we last published */
} APPLE_MTP_SCM_RING;

/* Initialize a ring descriptor over an already-active shared-memory ring,
 * synchronizing Pos to the current hardware index (consumer for RX, producer
 * for TX) so prebooted rings can be adopted seamlessly without resetting. */
APPLE_MTP_SCM_STATUS
AppleMtpScmRingAttach(
    APPLE_MTP_SCM_RING *Ring,
    void *Base,
    uint32_t TotalBytes,
    int IsTx
    );

/* Pop the next complete DockChannel-HID frame from an RX SCM ring.
 * Never partially consumes a frame. Returns AppleMtpScmOk with *FrameLength
 * filled, AppleMtpScmEmpty when no complete frame is pending, AppleMtpScmSkipped
 * when a well-formed frame exceeded BufferCapacity (and was consumed), or a
 * negative error code when ring indices/framing are corrupt. */
APPLE_MTP_SCM_STATUS
AppleMtpScmRingRx(
    APPLE_MTP_SCM_RING *Ring,
    uint8_t *Buffer,
    uint32_t BufferCapacity,
    uint32_t *FrameLength
    );

/* Append one complete 4-byte-aligned DockChannel-HID frame to a TX SCM ring
 * and advance the producer index (caller must issue a memory barrier and ring
 * APPLE_MTP_SCM_AP_DOORBELL on RTKit EP 0x20). */
APPLE_MTP_SCM_STATUS
AppleMtpScmRingTx(
    APPLE_MTP_SCM_RING *Ring,
    const uint8_t *Frame,
    uint32_t FrameLength
    );

/* Encode a 64-bit RTKit SCM endpoint payload: low byte = Id, upper bytes = Payload. */
static inline uint64_t
AppleMtpScmEncodeMsg(
    uint8_t Id,
    uint64_t Payload
    )
{
    return (uint64_t)Id | (Payload & ~UINT64_C(0xff));
}
