/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiCore.h"
#include "AppleBcmWifiTelemetry.h"

#include <string.h>

#define SHARED_FLAGS_OFFSET              0u
#define SHARED_MAX_RXBUFPOST_OFFSET      34u
#define SHARED_RX_DATA_OFFSET            36u
#define SHARED_HTOD_MAILBOX_OFFSET       40u
#define SHARED_DTOH_MAILBOX_OFFSET       44u
#define SHARED_RING_INFO_OFFSET          48u
#define SHARED_FLAGS2_OFFSET             80u
#define SHARED_FLAGS3_OFFSET             108u
#define SHARED_REQUIRED_SIZE             112u

static uint16_t
AppleBcmReadLe16(const uint8_t *Bytes)
{
    return (uint16_t)((uint16_t)Bytes[0] | (uint16_t)((uint16_t)Bytes[1] << 8));
}

static uint32_t
AppleBcmReadLe32(const uint8_t *Bytes)
{
    return (uint32_t)Bytes[0] | ((uint32_t)Bytes[1] << 8) |
           ((uint32_t)Bytes[2] << 16) | ((uint32_t)Bytes[3] << 24);
}

static void
AppleBcmWriteLe16(uint8_t *Bytes, uint16_t Value)
{
    Bytes[0] = (uint8_t)(Value & 0xffu);
    Bytes[1] = (uint8_t)((Value >> 8) & 0xffu);
}

static void
AppleBcmWriteLe32(uint8_t *Bytes, uint32_t Value)
{
    Bytes[0] = (uint8_t)(Value & 0xffu);
    Bytes[1] = (uint8_t)((Value >> 8) & 0xffu);
    Bytes[2] = (uint8_t)((Value >> 16) & 0xffu);
    Bytes[3] = (uint8_t)((Value >> 24) & 0xffu);
}

static uint16_t
AppleBcmReadBe16(const uint8_t *Bytes)
{
    return (uint16_t)(((uint16_t)Bytes[0] << 8) | (uint16_t)Bytes[1]);
}

static uint32_t
AppleBcmReadBe32(const uint8_t *Bytes)
{
    return ((uint32_t)Bytes[0] << 24) | ((uint32_t)Bytes[1] << 16) |
           ((uint32_t)Bytes[2] << 8) | (uint32_t)Bytes[3];
}

int
AppleBcmWifiPlanTxFrame(const uint8_t *Prefix, size_t PrefixLength,
                        size_t FrameLength,
                        struct apple_bcm_wifi_tx_frame_plan *Plan)
{
    static const uint8_t llcPrefix[6] = {0xaau, 0xaau, 0x03u,
                                         0x00u, 0x00u, 0x00u};
    size_t requiredPrefix;
    size_t headerLength = 24u;
    uint16_t frameControl;
    int toDs;
    int fromDs;
    int qos;
    int order;

    if (Prefix == NULL || Plan == NULL ||
        FrameLength < APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE)
        return 0;

    requiredPrefix = FrameLength < APPLE_BCM_WIFI_TX_PREFIX_SIZE
                         ? FrameLength
                         : APPLE_BCM_WIFI_TX_PREFIX_SIZE;
    if (PrefixLength < requiredPrefix)
        return 0;

    memset(Plan, 0, sizeof(*Plan));
    memcpy(Plan->ethernet_header, Prefix,
           APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE);
    Plan->payload_offset = APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE;
    Plan->ethernet_length = FrameLength;
    Plan->kind = APPLE_BCM_WIFI_TX_FRAME_ETHERNET;

    if (FrameLength < 24u)
        return 1;

    frameControl = (uint16_t)((uint16_t)Prefix[0] |
                              (uint16_t)((uint16_t)Prefix[1] << 8));
    /* Protocol version zero and type=data.  Anything else is already an
     * Ethernet packet from the compatibility path, not a malformed 802.11
     * data packet. */
    if ((Prefix[0] & 0x03u) != 0u || (Prefix[0] & 0x0cu) != 0x08u)
        return 1;

    Plan->frame_control = frameControl;
    toDs = (Prefix[1] & 0x01u) != 0u;
    fromDs = (Prefix[1] & 0x02u) != 0u;
    qos = (Prefix[0] & 0x80u) != 0u;
    order = (Prefix[1] & 0x80u) != 0u;
    if (toDs && fromDs)
        headerLength += 6u;
    if (qos)
        headerLength += 2u;
    if (qos && order)
        headerLength += 4u;

    if (FrameLength < headerLength + 8u ||
        memcmp(Prefix + headerLength, llcPrefix, sizeof(llcPrefix)) != 0) {
        Plan->kind = APPLE_BCM_WIFI_TX_FRAME_INVALID_NATIVE_WIFI;
        return 1;
    }

    if (toDs && !fromDs) {
        memcpy(Plan->ethernet_header, Prefix + 16u, 6u);
        memcpy(Plan->ethernet_header + 6u, Prefix + 10u, 6u);
    } else if (!toDs && fromDs) {
        memcpy(Plan->ethernet_header, Prefix + 4u, 6u);
        memcpy(Plan->ethernet_header + 6u, Prefix + 16u, 6u);
    } else if (toDs && fromDs) {
        memcpy(Plan->ethernet_header, Prefix + 16u, 6u);
        memcpy(Plan->ethernet_header + 6u, Prefix + 24u, 6u);
    } else {
        memcpy(Plan->ethernet_header, Prefix + 4u, 6u);
        memcpy(Plan->ethernet_header + 6u, Prefix + 10u, 6u);
    }
    Plan->ethernet_header[12] = Prefix[headerLength + 6u];
    Plan->ethernet_header[13] = Prefix[headerLength + 7u];
    Plan->payload_offset = headerLength + 8u;
    Plan->ethernet_length = APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE +
                            FrameLength - Plan->payload_offset;
    Plan->kind = APPLE_BCM_WIFI_TX_FRAME_NATIVE_WIFI;
    return 1;
}

/* ==========================================================================
 * BAR classification
 * ========================================================================== */

int
AppleBcmWifiClassifySyntheticBars(const uint32_t *Lengths, size_t Count,
                                  size_t *Bar0Index, size_t *Bar2Index)
{
    size_t index;
    size_t bar0 = SIZE_MAX;
    size_t bar2 = SIZE_MAX;

    if (Lengths == NULL || Bar0Index == NULL || Bar2Index == NULL || Count != 2)
        return 0;

    for (index = 0; index < Count; index++) {
        if (Lengths[index] == APPLE_BCM_WIFI_SYNTHETIC_BAR0_SIZE) {
            if (bar0 != SIZE_MAX)
                return 0;
            bar0 = index;
        } else if (Lengths[index] == APPLE_BCM_WIFI_SYNTHETIC_BAR2_SIZE) {
            if (bar2 != SIZE_MAX)
                return 0;
            bar2 = index;
        } else {
            return 0;
        }
    }

    if (bar0 == SIZE_MAX || bar2 == SIZE_MAX)
        return 0;
    *Bar0Index = bar0;
    *Bar2Index = bar2;
    return 1;
}

/*
 * Physical BAR classification. drivers/AppleBcmWifi/README.md is
 * explicit that PCI resource order must not be assumed to be BAR0-then-BAR2
 * in general, but also gives BAR0 a fixed, exact size (32 KiB register
 * aperture) that BAR2 does not share. This function trusts WDF's resource
 * list order (which follows the device's own BAR index order; a 64-bit
 * BAR0 occupies one translated memory resource, not two, so a real two-BAR
 * device produces exactly two ordered memory resources here) but still
 * requires BAR0's length to be the documented exact 32 KiB, rather than
 * blindly taking whichever resource comes first. BAR2 is only sanity
 * checked (non-zero, within a generous bound) since its real size has never
 * been captured from hardware.
 */
int
AppleBcmWifiClassifyPhysicalBars(const uint32_t *Lengths, size_t Count,
                                 size_t *Bar0Index, size_t *Bar2Index)
{
    size_t small;
    size_t large;

    if (Lengths == NULL || Bar0Index == NULL || Bar2Index == NULL || Count != 2)
        return 0;

    /*
     * Identify the two apertures by SIZE, not by resource-list position. The
     * register aperture is orders of magnitude smaller than the TCM (measured:
     * 64 KiB vs 16 MiB), so the classification is unambiguous, and it no
     * longer depends on the PCI bus driver reporting BAR0 before BAR2 -- a
     * detail this driver has no business relying on.
     */
    if (Lengths[0] == Lengths[1])
        return 0;
    small = Lengths[0] < Lengths[1] ? 0u : 1u;
    large = 1u - small;

    /* BAR0 is validated as a range; see the note in AppleBcmWifiCore.h for why
     * the previous exact match against 32 KiB was wrong for real hardware. */
    if (Lengths[small] < APPLE_BCM_WIFI_PHYSICAL_BAR0_MIN_SIZE ||
        Lengths[small] > APPLE_BCM_WIFI_PHYSICAL_BAR0_MAX_SIZE)
        return 0;
    /* ...and must actually cover every register the driver touches. */
    if (Lengths[small] < APPLE_BCM_WIFI_PHYSICAL_BAR0_REQUIRED_SIZE)
        return 0;
    if (Lengths[large] < APPLE_BCM_WIFI_PHYSICAL_BAR2_MIN_SIZE ||
        Lengths[large] > APPLE_BCM_WIFI_PHYSICAL_BAR2_MAX_SIZE)
        return 0;

    *Bar0Index = small;
    *Bar2Index = large;
    return 1;
}

/* ==========================================================================
 * Shared-memory / msgbuf shared-info parsing (existing, unchanged)
 * ========================================================================== */

int
AppleBcmWifiParseSharedInfo(const void *Tcm, size_t TcmSize,
                            uint32_t TcmBase, uint32_t SharedAddress,
                            APPLE_BCM_WIFI_SHARED_INFO *Info)
{
    const uint8_t *shared;
    uint32_t offset;
    uint32_t flags;
    uint8_t version;

    if (Tcm == NULL || Info == NULL || SharedAddress < TcmBase)
        return 0;
    offset = SharedAddress - TcmBase;
    if ((size_t)offset > TcmSize || TcmSize - offset < SHARED_REQUIRED_SIZE)
        return 0;

    shared = (const uint8_t *)Tcm + offset;
    flags = AppleBcmReadLe32(shared + SHARED_FLAGS_OFFSET);
    version = (uint8_t)(flags & APPLE_BCM_WIFI_SHARED_VERSION_MASK);
    if (version < APPLE_BCM_WIFI_SHARED_MIN_VERSION ||
        version > APPLE_BCM_WIFI_SHARED_MAX_VERSION)
        return 0;

    memset(Info, 0, sizeof(*Info));
    Info->Address = SharedAddress;
    Info->Flags = flags;
    Info->Flags2 = AppleBcmReadLe32(shared + SHARED_FLAGS2_OFFSET);
    Info->Flags3 = AppleBcmReadLe32(shared + SHARED_FLAGS3_OFFSET);
    Info->MaxReceiveBufferPosts =
        AppleBcmReadLe16(shared + SHARED_MAX_RXBUFPOST_OFFSET);
    if (Info->MaxReceiveBufferPosts == 0)
        Info->MaxReceiveBufferPosts = 255;
    Info->ReceiveDataOffset = AppleBcmReadLe32(shared + SHARED_RX_DATA_OFFSET);
    Info->HostToDeviceMailboxAddress =
        AppleBcmReadLe32(shared + SHARED_HTOD_MAILBOX_OFFSET);
    Info->DeviceToHostMailboxAddress =
        AppleBcmReadLe32(shared + SHARED_DTOH_MAILBOX_OFFSET);
    Info->RingInfoAddress =
        AppleBcmReadLe32(shared + SHARED_RING_INFO_OFFSET);
    Info->Version = version;
    Info->DmaIndexSize = (flags & APPLE_BCM_WIFI_SHARED_DMA_INDEX) == 0 ? 0 :
        ((flags & APPLE_BCM_WIFI_SHARED_DMA_2B_INDEX) != 0 ? 2 : 4);
    Info->MailboxViaControlRing =
        (uint8_t)((flags & APPLE_BCM_WIFI_SHARED_USE_MAILBOX) == 0);
    return 1;
}

/*
 * brcmf_pcie_dhi_ringinfo, read from TCM at shared->ring_info_addr. Layout
 * cited from linux/drivers/net/wireless/broadcom/brcm80211/brcmfmac/pcie.c.
 */
int
AppleBcmWifiParseRingInfo(const void *Tcm, size_t TcmSize, uint32_t TcmBase,
                          uint32_t RingInfoAddress,
                          APPLE_BCM_WIFI_RING_INFO *Info)
{
    const uint8_t *base;
    uint32_t offset;

    if (Tcm == NULL || Info == NULL || RingInfoAddress < TcmBase)
        return 0;
    offset = RingInfoAddress - TcmBase;
    if ((size_t)offset > TcmSize ||
        TcmSize - offset < sizeof(APPLE_BCM_WIFI_RING_INFO))
        return 0;

    base = (const uint8_t *)Tcm + offset;
    Info->RingMemoryAddress = AppleBcmReadLe32(base + 0);
    Info->H2DWriteIndexAddress = AppleBcmReadLe32(base + 4);
    Info->H2DReadIndexAddress = AppleBcmReadLe32(base + 8);
    Info->D2HWriteIndexAddress = AppleBcmReadLe32(base + 12);
    Info->D2HReadIndexAddress = AppleBcmReadLe32(base + 16);
    Info->H2DWriteIndexHostAddress.Low = AppleBcmReadLe32(base + 20);
    Info->H2DWriteIndexHostAddress.High = AppleBcmReadLe32(base + 24);
    Info->H2DReadIndexHostAddress.Low = AppleBcmReadLe32(base + 28);
    Info->H2DReadIndexHostAddress.High = AppleBcmReadLe32(base + 32);
    Info->D2HWriteIndexHostAddress.Low = AppleBcmReadLe32(base + 36);
    Info->D2HWriteIndexHostAddress.High = AppleBcmReadLe32(base + 40);
    Info->D2HReadIndexHostAddress.Low = AppleBcmReadLe32(base + 44);
    Info->D2HReadIndexHostAddress.High = AppleBcmReadLe32(base + 48);
    Info->MaxFlowRings = AppleBcmReadLe16(base + 52);
    Info->MaxSubmissionRings = AppleBcmReadLe16(base + 54);
    Info->MaxCompletionRings = AppleBcmReadLe16(base + 56);
    return 1;
}

/*
 * The host-memory (DMA) index buffer layout of brcmf_pcie_init_ringbuffers()
 * (pcie.c:1437-1466), as pure arithmetic so the host tests can pin it against
 * the reference's accumulation. See the struct comment in AppleBcmWifiCore.h
 * for the derivation; every offset below reproduces one "address +=" step.
 */
int
AppleBcmWifiComputeDmaIndexLayout(uint16_t MaxSubmissionRings,
                                  uint16_t MaxCompletionRings,
                                  uint8_t IndexSize,
                                  struct apple_bcm_wifi_dma_index_layout *Out)
{
    uint32_t submissionBytes;
    uint32_t completionBytes;

    if (Out == NULL)
        return 0;
    if (IndexSize != 2 && IndexSize != 4)
        return 0;
    if (MaxSubmissionRings == 0 || MaxCompletionRings == 0)
        return 0;
    /* The reference bounds max_flowrings at 512 right before this math
     * (pcie.c:1407-1410); 1024 bounds both counts in the same spirit and
     * keeps (S + C) * sz * 2 far inside uint32_t. */
    if (MaxSubmissionRings > 1024 || MaxCompletionRings > 1024)
        return 0;

    submissionBytes = (uint32_t)MaxSubmissionRings * IndexSize;
    completionBytes = (uint32_t)MaxCompletionRings * IndexSize;

    Out->h2d_write_offset = 0;
    Out->h2d_read_offset = submissionBytes;
    Out->d2h_write_offset = 2u * submissionBytes;
    Out->d2h_read_offset = 2u * submissionBytes + completionBytes;
    Out->total_size = 2u * submissionBytes + 2u * completionBytes;
    Out->index_size = IndexSize;
    return 1;
}

void
AppleBcmWifiGetCommonRingLayout(
    struct apple_bcm_wifi_ring_layout Out[APPLE_BCM_WIFI_COMMON_RING_COUNT])
{
    /* Cited from drivers/AppleBcmWifi/README.md's ring table; item
     * sizes independently cross-checked against
     * BRCMF_{H2D,D2H}_MSGRING_*_ITEMSIZE(_PRE_V7) in msgbuf.c. */
    Out[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT].max_items = 64;
    Out[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT].item_size_pre_v7 = 40;
    Out[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT].item_size_v7 = 40;

    Out[APPLE_BCM_WIFI_RING_H2D_RXPOST_SUBMIT].max_items = 2048;
    Out[APPLE_BCM_WIFI_RING_H2D_RXPOST_SUBMIT].item_size_pre_v7 = 32;
    Out[APPLE_BCM_WIFI_RING_H2D_RXPOST_SUBMIT].item_size_v7 = 32;

    Out[APPLE_BCM_WIFI_RING_D2H_CONTROL_COMPLETE].max_items = 64;
    Out[APPLE_BCM_WIFI_RING_D2H_CONTROL_COMPLETE].item_size_pre_v7 = 24;
    Out[APPLE_BCM_WIFI_RING_D2H_CONTROL_COMPLETE].item_size_v7 = 24;

    Out[APPLE_BCM_WIFI_RING_D2H_TX_COMPLETE].max_items = 1024;
    Out[APPLE_BCM_WIFI_RING_D2H_TX_COMPLETE].item_size_pre_v7 = 16;
    Out[APPLE_BCM_WIFI_RING_D2H_TX_COMPLETE].item_size_v7 = 24;

    Out[APPLE_BCM_WIFI_RING_D2H_RX_COMPLETE].max_items = 2048;
    Out[APPLE_BCM_WIFI_RING_D2H_RX_COMPLETE].item_size_pre_v7 = 32;
    Out[APPLE_BCM_WIFI_RING_D2H_RX_COMPLETE].item_size_v7 = 40;
}

uint16_t
AppleBcmWifiRingItemSize(const struct apple_bcm_wifi_ring_layout *Layout,
                         uint8_t SharedVersion)
{
    if (Layout == NULL)
        return 0;
    return SharedVersion >= 7 ? Layout->item_size_v7 : Layout->item_size_pre_v7;
}

/* ==========================================================================
 * IOCTL request/completion + response/event buffer post builders
 * ========================================================================== */

void
AppleBcmWifiBuildIoctlRequest(APPLE_BCM_WIFI_IOCTL_REQUEST *Request,
                              uint32_t RequestId, uint16_t TransactionId,
                              uint32_t Command, uint64_t BufferAddress,
                              uint16_t InputLength, uint16_t OutputLength)
{
    memset(Request, 0, sizeof(*Request));
    Request->Header.Type = APPLE_BCM_WIFI_MSG_IOCTL_PTR_REQUEST;
    Request->Header.RequestId = RequestId;
    Request->Command = Command;
    Request->TransactionId = TransactionId;
    Request->InputLength = InputLength;
    Request->OutputLength = OutputLength;
    Request->BufferAddress.Low = (uint32_t)BufferAddress;
    Request->BufferAddress.High = (uint32_t)(BufferAddress >> 32);
}

int
AppleBcmWifiParseIoctlCompletion(
    const APPLE_BCM_WIFI_IOCTL_COMPLETION *Completion,
    uint16_t ExpectedTransactionId, uint16_t *FirmwareStatus,
    uint16_t *ResponseLength, uint32_t *ResponseBufferId)
{
    if (Completion == NULL ||
        Completion->Header.Type != APPLE_BCM_WIFI_MSG_IOCTL_COMPLETE ||
        Completion->TransactionId != ExpectedTransactionId)
        return 0;
    if (FirmwareStatus != NULL)
        *FirmwareStatus = Completion->Completion.Status;
    if (ResponseLength != NULL)
        *ResponseLength = Completion->ResponseLength;
    if (ResponseBufferId != NULL)
        *ResponseBufferId = Completion->Header.RequestId;
    return 1;
}

void
AppleBcmWifiBuildResponseBufferPost(
    APPLE_BCM_WIFI_RESPONSE_BUFFER_POST *Post, uint8_t MessageType,
    uint32_t RequestId, uint64_t BufferAddress, uint16_t BufferLength)
{
    memset(Post, 0, sizeof(*Post));
    Post->Header.Type = MessageType;
    Post->Header.RequestId = RequestId;
    Post->HostBufferLength = BufferLength;
    Post->HostBufferAddress.Low = (uint32_t)BufferAddress;
    Post->HostBufferAddress.High = (uint32_t)(BufferAddress >> 32);
}

_Static_assert(sizeof(APPLE_BCM_WIFI_MESSAGE_HEADER) == 8,
               "Broadcom msgbuf header ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_IOCTL_REQUEST) == 40,
               "Broadcom msgbuf ioctl request ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_IOCTL_COMPLETION) == 24,
               "Broadcom msgbuf ioctl completion ABI changed");

/* ==========================================================================
 * Common-ring index math (ported from brcmfmac commonring.c)
 * ========================================================================== */

void
AppleBcmWifiRingStateInit(struct apple_bcm_wifi_ring_state *State,
                          uint16_t Depth, uint16_t ItemLength)
{
    State->depth = Depth;
    State->item_len = ItemLength;
    State->read_index = 0;
    State->write_index = 0;
    State->was_full = 0;
}

static uint16_t
AppleBcmWifiRingAvailable(const struct apple_bcm_wifi_ring_state *State)
{
    if (State->read_index <= State->write_index)
        return (uint16_t)(State->depth - State->write_index + State->read_index);
    return (uint16_t)(State->read_index - State->write_index);
}

int
AppleBcmWifiRingReserveForWrite(struct apple_bcm_wifi_ring_state *State,
                                uint16_t *SlotIndex)
{
    uint16_t available;

    if (State == NULL || SlotIndex == NULL || State->depth == 0)
        return 0;
    available = AppleBcmWifiRingAvailable(State);
    if (available > 1) {
        *SlotIndex = State->write_index;
        State->write_index = (uint16_t)(State->write_index + 1u);
        if (State->write_index == State->depth)
            State->write_index = 0;
        if (available > (uint16_t)(State->depth / 8u))
            State->was_full = 0;
        return 1;
    }
    State->was_full = 1;
    return 0;
}

void
AppleBcmWifiRingObserveReadIndex(struct apple_bcm_wifi_ring_state *State,
                                 uint16_t DeviceReadIndex)
{
    if (State != NULL)
        State->read_index = DeviceReadIndex;
}

void
AppleBcmWifiRingObserveWriteIndex(struct apple_bcm_wifi_ring_state *State,
                                  uint16_t DeviceWriteIndex)
{
    if (State != NULL)
        State->write_index = DeviceWriteIndex;
}

uint16_t
AppleBcmWifiRingReadAvailable(const struct apple_bcm_wifi_ring_state *State,
                              uint16_t *FirstIndex)
{
    uint16_t count;

    if (State == NULL || FirstIndex == NULL)
        return 0;
    if (State->write_index >= State->read_index)
        count = (uint16_t)(State->write_index - State->read_index);
    else
        count = (uint16_t)(State->depth - State->read_index);
    *FirstIndex = State->read_index;
    return count;
}

void
AppleBcmWifiRingCompleteRead(struct apple_bcm_wifi_ring_state *State,
                             uint16_t Count)
{
    if (State == NULL || State->depth == 0)
        return;
    State->read_index = (uint16_t)(State->read_index + Count);
    if (State->read_index >= State->depth)
        State->read_index = (uint16_t)(State->read_index - State->depth);
}

/* ==========================================================================
 * Backplane / EROM (PL-368 DMP) discovery
 *
 * Ported from brcmfmac, NOT from bcma. See the long note in
 * AppleBcmWifiCore.h for why the reference changed and what the bcma port
 * got wrong on BCM4388.
 *
 * Constants below are copied verbatim from
 * linux/drivers/net/wireless/broadcom/brcm80211/brcmfmac/chip.c:24-72.
 * ========================================================================== */

#define DMP_DESC_TYPE_MSK 0x0000000fu
#define DMP_DESC_EMPTY 0x00000000u
#define DMP_DESC_VALID 0x00000001u
#define DMP_DESC_COMPONENT 0x00000001u
#define DMP_DESC_MASTER_PORT 0x00000003u
#define DMP_DESC_ADDRESS 0x00000005u
#define DMP_DESC_ADDRSIZE_GT32 0x00000008u
#define DMP_DESC_EOT 0x0000000fu

#define DMP_COMP_DESIGNER 0xfff00000u
#define DMP_COMP_DESIGNER_S 20u
#define DMP_COMP_PARTNUM 0x000fff00u
#define DMP_COMP_PARTNUM_S 8u
#define DMP_COMP_REVISION 0xff000000u
#define DMP_COMP_REVISION_S 24u
#define DMP_COMP_NUM_SWRAP 0x00f80000u
#define DMP_COMP_NUM_SWRAP_S 19u
#define DMP_COMP_NUM_MWRAP 0x0007c000u
#define DMP_COMP_NUM_MWRAP_S 14u

#define DMP_SLAVE_ADDR_BASE 0xfffff000u
#define DMP_SLAVE_TYPE 0x000000c0u
#define DMP_SLAVE_TYPE_S 6u
#define DMP_SLAVE_TYPE_SLAVE 0u
#define DMP_SLAVE_TYPE_BRIDGE 1u
#define DMP_SLAVE_TYPE_SWRAP 2u
#define DMP_SLAVE_TYPE_MWRAP 3u
#define DMP_SLAVE_SIZE_TYPE 0x00000030u
#define DMP_SLAVE_SIZE_TYPE_S 4u
#define DMP_SLAVE_SIZE_4K 0u
#define DMP_SLAVE_SIZE_8K 1u
#define DMP_SLAVE_SIZE_16K 2u
#define DMP_SLAVE_SIZE_DESC 3u

/*
 * A DMP_SLAVE_SIZE_DESC region's size lives in the SAME field of the size
 * descriptor that a base lives in for an address descriptor: the top twenty
 * bits, i.e. a 4 KiB-granular byte count. bcma's scanner spells the mask
 * SCAN_SIZE_SZ 0xfffff000 and applies it exactly this way; brcmfmac fetches
 * the word and never decodes it, which is why the mask has to be restated
 * here rather than reused.
 */
#define DMP_SIZE_DESC_SZ DMP_SLAVE_ADDR_BASE

/*
 * Decode a region's extent in bytes, or 0 when it cannot be represented.
 *
 * Zero is returned for a declared 64-bit size on purpose. A region larger
 * than 4 GiB is not something this driver can address through a 32-bit
 * backplane window, and silently truncating the high half would produce a
 * plausible-looking small number -- the worst possible failure for a value
 * whose whole job is to decide whether an address is inside the firmware RAM.
 */
static uint32_t
EromRegionSize(uint32_t SizeType, uint32_t SizeDescriptor, int SizeIs64Bit)
{
    switch (SizeType) {
    case DMP_SLAVE_SIZE_4K:
        return 0x1000u;
    case DMP_SLAVE_SIZE_8K:
        return 0x2000u;
    case DMP_SLAVE_SIZE_16K:
        return 0x4000u;
    case DMP_SLAVE_SIZE_DESC:
        if (SizeIs64Bit)
            return 0u;
        return SizeDescriptor & DMP_SIZE_DESC_SZ;
    default:
        return 0u;
    }
}

/*
 * Record one address descriptor. Pure observation: it has no return value
 * because no caller may branch on it, and it silently stops recording once
 * full because losing a late region must never change the walk.
 */
static void
EromNoteRegion(struct apple_bcm_wifi_erom_result *Out, uint16_t CoreId,
               uint32_t AddressDescriptor, uint32_t SizeDescriptor,
               uint32_t SizeType, int SizeIs64Bit)
{
    struct apple_bcm_wifi_erom_region *slot;

    if (Out == NULL)
        return;
    if (Out->region_count >= APPLE_BCM_WIFI_EROM_MAX_REGIONS) {
        Out->regions_truncated = 1;
        return;
    }
    slot = &Out->regions[Out->region_count];
    slot->core_id = CoreId;
    slot->slave_type =
        (uint8_t)((AddressDescriptor & DMP_SLAVE_TYPE) >> DMP_SLAVE_TYPE_S);
    slot->size_type = (uint8_t)SizeType;
    slot->address_descriptor = AddressDescriptor;
    slot->size_descriptor = SizeDescriptor;
    slot->base = AddressDescriptor & DMP_SLAVE_ADDR_BASE;
    slot->size = EromRegionSize(SizeType, SizeDescriptor, SizeIs64Bit);
    Out->region_count++;
}

struct erom_cursor {
    const uint32_t *words;
    size_t count;
    size_t pos;
    int exhausted;
};

/*
 * brcmf_chip_dmp_get_desc(), chip.c:813-830. The one addition is the bounds
 * check: brcmfmac reads the live device one descriptor at a time and can run
 * forever, while this driver walks a fixed-size snapshot. Running off the end
 * of the snapshot is reported as an end-of-table so every loop terminates,
 * and is recorded separately so "the snapshot was too small" can never be
 * mistaken for "the table ended here".
 */
static uint32_t
EromDmpGetDesc(struct erom_cursor *Cursor, uint8_t *Type)
{
    uint32_t value;
    uint8_t type;

    if (Cursor->pos >= Cursor->count) {
        Cursor->exhausted = 1;
        if (Type != NULL)
            *Type = (uint8_t)DMP_DESC_EOT;
        return DMP_DESC_EOT;
    }
    value = Cursor->words[Cursor->pos];
    Cursor->pos++;
    if (Type != NULL) {
        type = (uint8_t)(value & DMP_DESC_TYPE_MSK);
        if ((uint32_t)(type & (uint8_t)~(uint8_t)DMP_DESC_ADDRSIZE_GT32) ==
            DMP_DESC_ADDRESS)
            type = (uint8_t)DMP_DESC_ADDRESS;
        *Type = type;
    }
    return value;
}

/* brcmfmac's `*eromaddr -= 4`. A no-op once the snapshot is exhausted, so a
 * short buffer cannot make the cursor walk backwards forever. */
static void
EromDmpUnget(struct erom_cursor *Cursor)
{
    if (!Cursor->exhausted && Cursor->pos > 0)
        Cursor->pos--;
}

/*
 * brcmf_chip_dmp_get_regaddr(), chip.c:833-897, line for line.
 *
 * Returns 1 when the component's descriptor list was consumed up to (but not
 * including) the next component descriptor -- *RegBase and/or *WrapBase may
 * legitimately still be 0, which is exactly how m1n1's observed BCM4388 map
 * ends up with eight cores at base 0x00000000 (trace_wlan.py:469,471,
 * 474-479).
 * Returns 0 for brcmfmac's -EILSEQ and -EFAULT cases, i.e. "do not add this
 * core", leaving the cursor where brcmfmac leaves it.
 */
static int
EromDmpGetRegAddr(struct erom_cursor *Cursor, uint32_t *RegBase,
                  uint32_t *WrapBase, struct apple_bcm_wifi_erom_result *Out,
                  uint16_t CoreId)
{
    uint8_t desc = 0;
    uint32_t value;
    uint32_t sizeDescriptor;
    uint32_t slaveType;
    uint32_t sizeType;
    uint32_t wrapType;
    int sizeIs64Bit;

    *RegBase = 0;
    *WrapBase = 0;

    value = EromDmpGetDesc(Cursor, &desc);
    if ((uint32_t)desc == DMP_DESC_MASTER_PORT) {
        wrapType = DMP_SLAVE_TYPE_MWRAP;
    } else if ((uint32_t)desc == DMP_DESC_ADDRESS) {
        EromDmpUnget(Cursor);
        wrapType = DMP_SLAVE_TYPE_SWRAP;
    } else {
        EromDmpUnget(Cursor);
        return 0; /* -EILSEQ */
    }

    do {
        /* locate address descriptor */
        do {
            value = EromDmpGetDesc(Cursor, &desc);
            if ((uint32_t)desc == DMP_DESC_EOT) {
                EromDmpUnget(Cursor);
                return 0; /* -EFAULT: unexpected table end */
            }
        } while ((uint32_t)desc != DMP_DESC_ADDRESS &&
                 (uint32_t)desc != DMP_DESC_COMPONENT);

        /* stop if we crossed the current component border */
        if ((uint32_t)desc == DMP_DESC_COMPONENT) {
            EromDmpUnget(Cursor);
            return 1;
        }

        /* skip upper 32-bit address descriptor */
        if (value & DMP_DESC_ADDRSIZE_GT32)
            (void)EromDmpGetDesc(Cursor, NULL);

        sizeType = (value & DMP_SLAVE_SIZE_TYPE) >> DMP_SLAVE_SIZE_TYPE_S;

        /* next size descriptor can be skipped */
        sizeDescriptor = 0;
        sizeIs64Bit = 0;
        if (sizeType == DMP_SLAVE_SIZE_DESC) {
            sizeDescriptor = EromDmpGetDesc(Cursor, NULL);
            if (sizeDescriptor & DMP_DESC_ADDRSIZE_GT32) {
                sizeIs64Bit = 1;
                (void)EromDmpGetDesc(Cursor, NULL);
            }
        }

        /*
         * THE CAPTURE. Placed HERE, after every descriptor word belonging to
         * this region has been consumed and BEFORE the `continue` that drops
         * it, because those two facts are what make it a pure side effect:
         * the cursor is in the identical position it would be in without this
         * call, and the regions that reach it are exactly the ones brcmfmac
         * discards plus the ones it keeps. Nothing below reads anything this
         * writes.
         */
        EromNoteRegion(Out, CoreId, value, sizeDescriptor, sizeType,
                       sizeIs64Bit);

        /* look for 4K or 8K register regions */
        if (sizeType != DMP_SLAVE_SIZE_4K && sizeType != DMP_SLAVE_SIZE_8K)
            continue;

        slaveType = (value & DMP_SLAVE_TYPE) >> DMP_SLAVE_TYPE_S;

        /* only regular slave and wrapper */
        if (*RegBase == 0 && slaveType == DMP_SLAVE_TYPE_SLAVE)
            *RegBase = value & DMP_SLAVE_ADDR_BASE;
        if (*WrapBase == 0 && slaveType == wrapType)
            *WrapBase = value & DMP_SLAVE_ADDR_BASE;
    } while (*RegBase == 0 || *WrapBase == 0);

    return 1;
}

/* brcmf_chip_dmp_erom_scan(), chip.c:905-967. */
int
AppleBcmWifiEromWalk(const uint32_t *Erom, size_t WordCount,
                     struct apple_bcm_wifi_erom_result *Out)
{
    struct erom_cursor cursor;
    uint8_t descType = 0;
    uint32_t value;

    if (Erom == NULL || Out == NULL)
        return 0;
    memset(Out, 0, sizeof(*Out));
    cursor.words = Erom;
    cursor.count = WordCount;
    cursor.pos = 0;
    cursor.exhausted = 0;

    while ((uint32_t)descType != DMP_DESC_EOT) {
        uint16_t core_id;
        uint16_t manuf;
        uint8_t revision;
        uint8_t master_wrappers;
        uint8_t slave_wrappers;
        uint32_t base_address = 0;
        uint32_t wrapper_address = 0;

        value = EromDmpGetDesc(&cursor, &descType);
        if (!(value & DMP_DESC_VALID))
            continue;
        if ((uint32_t)descType == DMP_DESC_EMPTY)
            continue;
        /* need a component descriptor */
        if ((uint32_t)descType != DMP_DESC_COMPONENT)
            continue;

        core_id = (uint16_t)((value & DMP_COMP_PARTNUM) >> DMP_COMP_PARTNUM_S);
        manuf = (uint16_t)((value & DMP_COMP_DESIGNER) >> DMP_COMP_DESIGNER_S);

        /* next descriptor must be a component descriptor as well */
        value = EromDmpGetDesc(&cursor, &descType);
        if ((value & DMP_DESC_TYPE_MSK) != DMP_DESC_COMPONENT) {
            /* brcmfmac: WARN_ON(...) then return -EFAULT (chip.c:934-937).
             * Keep the cores found so far -- brcmf_chip_recognition()
             * discards the scan's return value entirely (chip.c:1043) and
             * lets brcmf_chip_cores_check() judge the result. */
            Out->malformed = 1;
            break;
        }

        master_wrappers =
            (uint8_t)((value & DMP_COMP_NUM_MWRAP) >> DMP_COMP_NUM_MWRAP_S);
        slave_wrappers =
            (uint8_t)((value & DMP_COMP_NUM_SWRAP) >> DMP_COMP_NUM_SWRAP_S);
        revision =
            (uint8_t)((value & DMP_COMP_REVISION) >> DMP_COMP_REVISION_S);

        /*
         * "need core with ports" (chip.c:940-943). Note this filters on
         * WRAPPERS, not slave ports -- and the two exemptions are exactly the
         * two cores m1n1 observed on BCM4388 with no wrapper at all:
         * gci 0x840 at 0x18010000 and pmu 0x827 at 0x18012000
         * (trace_wlan.py:472-473).
         */
        if (master_wrappers + slave_wrappers == 0 &&
            core_id != APPLE_BCM_WIFI_CORE_ID_PMU &&
            core_id != APPLE_BCM_WIFI_CORE_ID_GCI)
            continue;

        /* try to obtain register address info */
        if (!EromDmpGetRegAddr(&cursor, &base_address, &wrapper_address, Out,
                               core_id))
            continue;

        if (Out->core_count < APPLE_BCM_WIFI_EROM_MAX_CORES) {
            struct apple_bcm_wifi_core_info *slot =
                &Out->cores[Out->core_count];

            slot->core_id = core_id;
            slot->manufacturer = manuf;
            slot->revision = revision;
            slot->base_address = base_address;
            slot->wrapper_address = wrapper_address;
            Out->core_count++;
        } else {
            Out->truncated = 1;
        }
    }

    Out->words_used = cursor.pos;
    Out->words_exhausted = cursor.exhausted;
    return (cursor.exhausted == 0 && Out->malformed == 0) ? 1 : 0;
}

/*
 * brcmf_chip_get_core() (chip.c) matches on the core ID alone and does not
 * look at the designer field at all. This used to additionally REQUIRE
 * designer == 0x4bf, which is a constraint neither reference driver imposes
 * and one more way to turn a perfectly good EROM into
 * STATUS_DEVICE_CONFIGURATION_ERROR. A Broadcom-designed match is still
 * preferred when the table happens to contain both, so behaviour on a
 * well-formed table is unchanged.
 */
int
AppleBcmWifiEromFindCore(const struct apple_bcm_wifi_erom_result *Result,
                         uint16_t CoreId, struct apple_bcm_wifi_core_info *Out)
{
    size_t i;
    int found = 0;

    if (Result == NULL || Out == NULL)
        return 0;
    for (i = 0; i < Result->core_count; i++) {
        if (Result->cores[i].core_id != CoreId)
            continue;
        if (Result->cores[i].manufacturer == APPLE_BCM_WIFI_EROM_MANUF_BCM) {
            *Out = Result->cores[i];
            return 1;
        }
        if (!found) {
            *Out = Result->cores[i];
            found = 1;
        }
    }
    return found;
}

int
AppleBcmWifiEromFindRegionContaining(
    const struct apple_bcm_wifi_erom_result *Result, uint32_t Base,
    uint32_t Length, struct apple_bcm_wifi_erom_region *Out)
{
    size_t i;

    if (Result == NULL || Out == NULL || Length == 0u)
        return 0;
    for (i = 0; i < Result->region_count; i++) {
        const struct apple_bcm_wifi_erom_region *region = &Result->regions[i];

        if (region->slave_type != DMP_SLAVE_TYPE_SLAVE)
            continue;
        if (region->size == 0u)
            continue;
        if (Base < region->base)
            continue;
        /* Subtraction, never `base + size`: the addition wraps at the top of
         * the backplane and 0xfffff000 + 0x1000 == 0 compares below every
         * base, which would make the LAST region in the table match nothing
         * and a wrapped query match everything. Same shape as every other
         * bound in this driver, for the same reason. */
        if (Base - region->base > region->size - Length)
            continue;
        if (Length > region->size)
            continue;
        *Out = *region;
        return 1;
    }
    return 0;
}

int
AppleBcmWifiEromLargestSlaveRegion(
    const struct apple_bcm_wifi_erom_result *Result,
    struct apple_bcm_wifi_erom_region *Out)
{
    size_t i;
    int found = 0;

    if (Result == NULL || Out == NULL)
        return 0;
    for (i = 0; i < Result->region_count; i++) {
        const struct apple_bcm_wifi_erom_region *region = &Result->regions[i];

        if (region->slave_type != DMP_SLAVE_TYPE_SLAVE)
            continue;
        /* A register block is not a candidate for the firmware RAM. Filtering
         * on the SIZE TYPE rather than on the byte count keeps this honest:
         * an 8 KiB region declared through a size descriptor is still not a
         * register block, and a 4K-type region can never be the RAM however
         * the numbers happen to compare. */
        if (region->size_type == DMP_SLAVE_SIZE_4K ||
            region->size_type == DMP_SLAVE_SIZE_8K)
            continue;
        if (region->size == 0u)
            continue;
        if (!found || region->size > Out->size) {
            *Out = *region;
            found = 1;
        }
    }
    return found;
}

/* ==========================================================================
 * The BAR0 sliding-window contract, as one decidable function
 * ==========================================================================
 *
 * brcmf_pcie_buscore_prep_addr() (pcie.c:1840-1849) is the whole rule:
 *
 *     ret_addr = addr & (BRCMF_PCIE_BAR0_REG_SIZE - 1);
 *     addr    &= ~(BRCMF_PCIE_BAR0_REG_SIZE - 1);
 *     pci_write_config_dword(pdev, BRCMF_PCIE_BAR0_WINDOW, addr);
 *
 * with BRCMF_PCIE_BAR0_REG_SIZE == 0x1000 (pcie.c:123) and
 * BRCMF_PCIE_BAR0_WINDOW == 0x80 (pcie.c:122).
 *
 * WHY THIS IS A SEPARATE, PURE FUNCTION RATHER THAN INLINE ARITHMETIC.
 *
 * On this platform an MMIO read the endpoint does not answer is an
 * Unsupported Request, which arrives as a synchronous external abort. Under
 * m1n1's hypervisor that abort is TRAPPED and the entire guest stops dead --
 * it is not a returned 0xffffffff as it would be on a PC. So an access whose
 * legality is uncertain must never be issued: returning an error is strictly
 * better than attempting the read. Making the decision a pure function is
 * what lets it be tested exhaustively on the host, off the hardware.
 *
 * Returns 1 and fills *PageBase / *PageOffset when the access is legal.
 * Returns 0 -- fail closed, no dereference -- when it is not.
 */
int
AppleBcmWifiPlanWindowedAccess(uint32_t BackplaneAddress, uint32_t Length,
                               uint32_t Bar0Length, uint32_t *PageBase,
                               uint32_t *PageOffset)
{
    uint32_t offset;

    if (PageBase == NULL || PageOffset == NULL)
        return 0;
    /* A zero-length access has no defined window and no reason to exist. */
    if (Length == 0 || Length > APPLE_BCM_WIFI_BAR0_WINDOW_BYTES)
        return 0;
    /* The window is 4 KiB and it is mapped at BAR0 + 0. A BAR0 shorter than
     * one granule cannot host it at all; on J414s BAR0 is 0x10000, so this
     * is a guard against a differently-sized part, not against this one. */
    if (Bar0Length < APPLE_BCM_WIFI_BAR0_WINDOW_BYTES)
        return 0;

    offset = BackplaneAddress & (APPLE_BCM_WIFI_BAR0_WINDOW_BYTES - 1u);
    /*
     * An access that would straddle the end of the window silently reads the
     * WRONG BACKPLANE PAGE for its tail, because the window register does not
     * move mid-access. brcmfmac never issues one (every windowed access there
     * is a single 16- or 32-bit register), and neither may this driver: a
     * caller that wants more must split at the page boundary itself.
     */
    if (offset + Length > APPLE_BCM_WIFI_BAR0_WINDOW_BYTES)
        return 0;

    *PageOffset = offset;
    *PageBase = BackplaneAddress & ~(APPLE_BCM_WIFI_BAR0_WINDOW_BYTES - 1u);
    return 1;
}

/* ==========================================================================
 * The BAR2 (TCM) aperture contract, as one decidable function
 * ==========================================================================
 *
 * MEASURED, 2026-07-31, boot-boot-agw-batt.log:959-971. The driver read the
 * top-of-RAM shared-address word and the guest stopped dead:
 *
 *   HV: stage 1 translation failed at VA 0x5c14dfffc
 *   ELR = 0xfffff8038e6dde04   (AppleBcmWifi.sys + 0xde04, the READ_REGISTER_
 *                               ULONG inside HwRead32)
 *   ESR = 0x92000010           EC=0x24 DABORT_LOWER, ISS=0x10 -- a synchronous
 *                              EXTERNAL abort, not a translation fault
 *   x0  = 0xffffdff159e00000   Bar2, the mapped aperture base
 *   x1  = 0x004dfffc           the offset -- RamBase + RamSize - 4
 *   x30 = 0xfffff8038e6dfddc   AppleBcmWifi.sys + 0xfddc, i.e. the return
 *                              address inside TcmRead32
 *
 * The offset is 0x4dfffc and the aperture PnP granted is 16 MiB, so the
 * access was 4.87 MiB INSIDE its own BAR. Fitting in the BAR was never the
 * question. The endpoint claims every address inside a BAR it decodes, and
 * answers the ones it does not back with an Unsupported Request -- which on
 * this platform is a trapped external abort and a physical reboot.
 *
 * So the aperture bound below is necessary and NOT sufficient, and the gate
 * that would actually have caught this one is `window_proven`: no TCM access
 * at all until the RAM geometry has been derived from the memory core and the
 * memory core has been observed up. brcmf_chip_sysmem_ramsize() does exactly
 * that and does it FIRST (chip.c:661-662 resets the core if it is not up,
 * :664 then reads coreinfo); this driver used a pair of constants and read
 * the TCM with the memory core in whatever state iBoot left it.
 *
 * Returns 1 only when the access is legal. Returns 0 -- fail closed, no
 * dereference -- otherwise, and always stores a verdict.
 */
int
AppleBcmWifiPlanTcmAccess(const struct apple_bcm_wifi_tcm_bounds *Bounds,
                          uint32_t Offset, uint32_t Length,
                          enum apple_bcm_wifi_tcm_verdict *Verdict)
{
    enum apple_bcm_wifi_tcm_verdict scratch;
    uint32_t ram_end;

    if (Verdict == NULL)
        Verdict = &scratch;
    *Verdict = APPLE_BCM_WIFI_TCM_UNMAPPED;
    if (Bounds == NULL || Bounds->bar2_length == 0u)
        return 0;

    if (Length == 0u || Length > Bounds->bar2_length) {
        *Verdict = APPLE_BCM_WIFI_TCM_BAD_LENGTH;
        return 0;
    }
    /* Written as a subtraction against the granted length so it cannot
     * overflow, whatever a firmware-supplied offset happens to be. */
    if (Offset > Bounds->bar2_length - Length) {
        *Verdict = APPLE_BCM_WIFI_TCM_OUT_OF_APERTURE;
        return 0;
    }

    /* Everything above is arithmetic the driver can do the moment BAR2 is
     * mapped. Everything below needs geometry that had to be measured. */
    if (!Bounds->window_proven) {
        *Verdict = APPLE_BCM_WIFI_TCM_WINDOW_UNPROVEN;
        return 0;
    }
    /* A "proven" window with no size is a contradiction; treat it as
     * unproven rather than letting the ram_end arithmetic below decide. */
    if (Bounds->ram_size == 0u ||
        Bounds->ram_base > Bounds->bar2_length ||
        Bounds->ram_size > Bounds->bar2_length - Bounds->ram_base) {
        *Verdict = APPLE_BCM_WIFI_TCM_WINDOW_UNPROVEN;
        return 0;
    }

    /*
     * THE RESET-VECTOR EXEMPTION IS GONE (0.41.0.0). MEASURED, DO NOT
     * REINSTATE WITHOUT NEW MEASUREMENT.
     *
     * It used to let any access of <= APPLE_BCM_WIFI_TCM_RESET_VECTOR_BYTES
     * at TCM offset 0 through, because brcmf_pcie_download_fw_nvram() writes
     * the reset vector there (pcie.c:1900-1906).
     *
     * On 2026-08-06, with the aperture PROVEN OPEN in m1n1 by the sys_mem
     * reset->up edge, the whole window was swept:
     *
     *   BAR2+0x000000  abort        BAR2+0x200000  0xdd404082
     *   BAR2+0x100000  abort        BAR2+0x280000  0x08864190
     *                               BAR2+0x3ffffc  0xe0362ac2
     *
     * The aperture is live from RamBase (0x200000) upward and DEAD BELOW IT
     * even when everything works. TCM offset 0 is not "the start of RAM", it
     * is outside the decode. So the exemption pointed the one access
     * upstream makes outside the RAM window at an address this part does not
     * claim -- a posted write into nothing, which this driver has already
     * seen hang a machine once (see the 0.25.0.0 note above), and a fatal
     * external abort if anything ever read it back.
     *
     * The reset vector must be written inside the RAM window or not at all;
     * the signed-boot path does not write it, and that is now the only
     * supported path on this part.
     */

    /*
     * Subtraction form, never `Offset + Length > end`. The addition wraps:
     * 0xfffffffc + 4 is 0, which is <= any end and so PASSES. Refusing an
     * over-long Length FIRST is what makes the subtraction below safe --
     * ram_base + ram_size - Length is then never less than ram_base, and
     * ram_base + ram_size itself cannot overflow because the window was
     * already proven to fit inside bar2_length above.
     */
    if (Length > Bounds->ram_size) {
        *Verdict = APPLE_BCM_WIFI_TCM_OUT_OF_RAM_WINDOW;
        return 0;
    }
    ram_end = Bounds->ram_base + Bounds->ram_size;
    if (Offset < Bounds->ram_base || Offset > ram_end - Length) {
        *Verdict = APPLE_BCM_WIFI_TCM_OUT_OF_RAM_WINDOW;
        return 0;
    }

    *Verdict = APPLE_BCM_WIFI_TCM_OK;
    return 1;
}

enum apple_bcm_wifi_tcm_backend
AppleBcmWifiSelectTcmBackend(const struct apple_bcm_wifi_tcm_bounds *Bounds,
                             int BackplanePermitted)
{
    if (Bounds == NULL || Bounds->ram_size == 0u)
        return APPLE_BCM_WIFI_TCM_BACKEND_NONE;

    /*
     * THE BACKPLANE ROUTE DOES NOT NEED THE BAR2 GRANT (0.44.0.0).
     *
     * It reaches SRAM through BAR0's 4 KiB dynamic window, so BAR2's length
     * -- and BAR2's decode, which is what has killed this machine eleven
     * times -- is not a precondition for it. The only geometry it needs is a
     * RAM window that was actually derived from the memory core.
     *
     * MEASURED 2026-08-06 in m1n1, after the sys_mem edge, BOTH DIRECTIONS:
     * a word written through the BAR0 window is visible through BAR2, and a
     * word written through BAR2 is visible through the window. One memory,
     * two coherent paths. The +0x11084 abort family that got this route
     * disabled was a COLD-CHIP artifact -- the same "before the edge"
     * distinction that explains every other dead-vs-live result on this part.
     */
    if (BackplanePermitted) {
        if (!Bounds->window_proven)
            return APPLE_BCM_WIFI_TCM_BACKEND_NONE;
        return APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE;
    }

    if (!AppleBcmWifiPlanTcmAccess(Bounds, Bounds->ram_base, Bounds->ram_size,
                                   NULL))
        return APPLE_BCM_WIFI_TCM_BACKEND_NONE;
    return APPLE_BCM_WIFI_TCM_BACKEND_BAR2;
}

int
AppleBcmWifiShouldClaimInterrupt(int MessageSignaled, int StatusReadable,
                                 uint32_t Status,
                                 uint32_t UnderstoodStatusMask)
{
    if (MessageSignaled)
        return 1;
    if (!StatusReadable || Status == 0u)
        return 0;
    return (Status & UnderstoodStatusMask) != 0u;
}

/*
 * The BAR0-window route's translation. See the long block on
 * apple_bcm_wifi_tcm_backend in AppleBcmWifiCore.h for why this route exists.
 *
 * It reuses the BAR2 planner's RAM-window rule verbatim and drops only the
 * bar2_length test, because BAR2 plays no part. The reset-vector exemption at
 * TCM offset 0 was removed from BOTH planners in 0.41.0.0 -- keeping the two
 * routes in agreement about which accesses are legal, and agreeing on what
 * was measured rather than on what upstream assumes. See the sweep recorded
 * in AppleBcmWifiPlanTcmAccess().
 *
 * The final check is the one the BAR2 planner never needed: the backplane
 * address must not wrap 32 bits. The BAR0 window register is a 32-bit
 * backplane address, so a base that pushes the top of the RAM window past
 * 0xffffffff would silently alias to a low address -- and the low backplane
 * is where the RAM itself lives, so the aliased write would land somewhere
 * plausible and be impossible to tell from a correct one.
 */
int
AppleBcmWifiPlanTcmBackplaneAccess(uint32_t BackplaneBase, uint32_t RamBase,
                                   uint32_t RamSize, uint32_t Offset,
                                   uint32_t Length, uint32_t *BackplaneAddress,
                                   enum apple_bcm_wifi_tcm_verdict *Verdict)
{
    enum apple_bcm_wifi_tcm_verdict scratch;
    uint32_t ram_end;

    if (Verdict == NULL)
        Verdict = &scratch;
    *Verdict = APPLE_BCM_WIFI_TCM_WINDOW_UNPROVEN;
    if (BackplaneAddress == NULL)
        return 0;
    *BackplaneAddress = 0u;

    if (Length == 0u) {
        *Verdict = APPLE_BCM_WIFI_TCM_BAD_LENGTH;
        return 0;
    }
    if (RamSize == 0u || RamBase > UINT32_MAX - RamSize) {
        *Verdict = APPLE_BCM_WIFI_TCM_WINDOW_UNPROVEN;
        return 0;
    }
    ram_end = RamBase + RamSize;

    /* Subtraction form throughout, never `Offset + Length`: the addition wraps
     * at 0xfffffffc + 4 == 0, which compares <= every bound and therefore
     * PASSES. This is the shape that produced the 2026-07-31 freeze. */
    if (Offset > UINT32_MAX - Length) {
        *Verdict = APPLE_BCM_WIFI_TCM_BAD_LENGTH;
        return 0;
    }

    /* The reset-vector exemption is gone here too (0.41.0.0); see the
     * measurement recorded in AppleBcmWifiPlanTcmAccess(). Offset 0 is
     * outside the decode even when the aperture is fully open, so the RAM
     * window is now the only region either planner will pass. */
    if (Length > RamSize) {
        *Verdict = APPLE_BCM_WIFI_TCM_OUT_OF_RAM_WINDOW;
        return 0;
    }
    if (Offset < RamBase || Offset > ram_end - Length) {
        *Verdict = APPLE_BCM_WIFI_TCM_OUT_OF_RAM_WINDOW;
        return 0;
    }

    /* No aliasing: base + offset + length - 1 must stay inside 32 bits. */
    if (BackplaneBase > UINT32_MAX - (Offset + Length - 1u)) {
        *Verdict = APPLE_BCM_WIFI_TCM_OUT_OF_APERTURE;
        return 0;
    }

    *BackplaneAddress = BackplaneBase + Offset;
    *Verdict = APPLE_BCM_WIFI_TCM_OK;
    return 1;
}

/*
 * The latched BAR0 window bound. See AppleBcmWifiCore.h for why it exists and
 * why it is a subtraction.
 */
int
AppleBcmWifiPlanLatchedAccess(uint32_t Offset, uint32_t Length,
                              uint32_t Bar0Length)
{
    if (Length == 0u || Length > APPLE_BCM_WIFI_BAR0_WINDOW_BYTES)
        return 0;
    /* The window lives at BAR0 + 0, so a BAR0 shorter than one granule
     * cannot host it. */
    if (Bar0Length < APPLE_BCM_WIFI_BAR0_WINDOW_BYTES)
        return 0;
    /* Subtraction, never `Offset + Length > granule`: the addition wraps and
     * an offset of 0xfffffffc would pass. */
    return Offset <= APPLE_BCM_WIFI_BAR0_WINDOW_BYTES - Length;
}

/*
 * The sys_mem bring-up gate. The evidence, the rejected alternatives and the
 * reason this is the one non-stale proof available are all in
 * AppleBcmWifiCore.h; this is only the decision.
 *
 * The order of the two tests is what makes it safe, and it is not the order
 * brcmf_chip_ai_iscoreup() uses. Mainline computes one boolean; this needs
 * three outcomes, and the middle one -- "not up, but provably harmless to
 * touch" -- is defined by the RESET bit alone. So RESET is examined on its
 * own after the combined up-test fails, and BRING_UP is returned only when it
 * is SET. Nothing here infers "in reset" from "not up": that inference is
 * false exactly in the FGC-set case, which is the case that could be live.
 */
int
AppleBcmWifiPlanSysMemBringUp(uint32_t Ioctl, uint32_t ResetCtl,
                              enum apple_bcm_wifi_sysmem_verdict *Verdict)
{
    enum apple_bcm_wifi_sysmem_verdict scratch;
    int inReset;

    if (Verdict == NULL)
        Verdict = &scratch;

    inReset = (ResetCtl & APPLE_BCM_WIFI_AI_RESET) != 0u;

    /* brcmf_chip_ai_iscoreup(), chip.c:271-275: both halves, both required. */
    if (!inReset &&
        (Ioctl & (APPLE_BCM_WIFI_AI_IOCTL_FGC | APPLE_BCM_WIFI_AI_IOCTL_CLK)) ==
            APPLE_BCM_WIFI_AI_IOCTL_CLK) {
        *Verdict = APPLE_BCM_WIFI_SYSMEM_ALREADY_UP;
        return 1;
    }

    /* The one and only authorisation to touch the core. A core in reset is
     * executing nothing, and chip.c:358-361 skips the assert-reset half in
     * exactly this state, so the sequence that follows is a bring-up with no
     * take-down phase at all. */
    if (inReset) {
        *Verdict = APPLE_BCM_WIFI_SYSMEM_BRING_UP;
        return 1;
    }

    /* Out of reset, but not up: FGC forced on, or the clock gated off. Such a
     * core may be serving something, and the mainline path would assert reset
     * on it (chip.c:363-375). This is the surviving refusal. */
    *Verdict = APPLE_BCM_WIFI_SYSMEM_REFUSE_NOT_IN_RESET;
    return 0;
}

/*
 * The sys_mem RAM geometry decode. The citations, the mainline divergence and
 * the evidence for it are on the declarations in AppleBcmWifiCore.h; these are
 * only the two lines of arithmetic.
 */
uint32_t
AppleBcmWifiSysMemBankSize(uint32_t BankInfo)
{
    return ((BankInfo & APPLE_BCM_WIFI_SOCRAM_BANKINFO_SZMASK) + 1u) *
           APPLE_BCM_WIFI_SOCRAM_BANKINFO_SZBASE;
}

int
AppleBcmWifiDecodeSysMemGeometry(uint32_t CoreInfo, uint32_t CoreRevision,
                                 struct apple_bcm_wifi_sysmem_geometry *Geometry)
{
    struct apple_bcm_wifi_sysmem_geometry scratch;
    uint32_t lastIndex;

    if (Geometry == NULL)
        Geometry = &scratch;

    /* Every candidate first, so a refusal still reports all of them. */
    Geometry->legacy_sram_banks =
        (CoreInfo & APPLE_BCM_WIFI_SYSMEM_SRCI_SRNB_MASK) >>
        APPLE_BCM_WIFI_SYSMEM_SRCI_SRNB_SHIFT;
    Geometry->legacy_rom_banks =
        (CoreInfo & APPLE_BCM_WIFI_SYSMEM_SRCI_ROMNB_MASK) >>
        APPLE_BCM_WIFI_SYSMEM_SRCI_ROMNB_SHIFT;
    Geometry->socram_sram_banks =
        (CoreInfo & APPLE_BCM_WIFI_SRCI_SRNB_MASK) >>
        APPLE_BCM_WIFI_SRCI_SRNB_SHIFT;

    /* siutils.c:7045-7051. The gate is the SYS_MEM core's revision, not the
     * chip's and not the PCIe2 core's. */
    Geometry->used_new_layout =
        (CoreRevision >= APPLE_BCM_WIFI_SYSMEM_NEW_LAYOUT_REV) ? 1u : 0u;
    if (Geometry->used_new_layout != 0u) {
        Geometry->sram_banks =
            (CoreInfo & APPLE_BCM_WIFI_SYSMEM_SRCI_NEW_SRNB_MASK) >>
            APPLE_BCM_WIFI_SYSMEM_SRCI_NEW_SRNB_SHIFT;
        Geometry->rom_banks =
            (CoreInfo & APPLE_BCM_WIFI_SYSMEM_SRCI_NEW_ROMNB_MASK) >>
            APPLE_BCM_WIFI_SYSMEM_SRCI_NEW_ROMNB_SHIFT;
    } else {
        Geometry->sram_banks = Geometry->legacy_sram_banks;
        Geometry->rom_banks = Geometry->legacy_rom_banks;
    }

    /* The ROM banks are skipped by starting the walk past them, exactly as
     * siutils.c:7057 does with `i + nrb`. */
    Geometry->first_sram_bank = Geometry->rom_banks;

    if (Geometry->sram_banks == 0u)
        return 0;

    /* An index at or above SYSMEM_BANKIDX_ROM_MASK sets the ROM selector bit
     * instead of naming a bank, so the walk would silently read ROM. Refuse a
     * geometry that cannot be walked rather than walk part of it. */
    lastIndex = Geometry->first_sram_bank + Geometry->sram_banks - 1u;
    if (lastIndex > APPLE_BCM_WIFI_SYSMEM_MAX_BANK_INDEX)
        return 0;

    return 1;
}

/*
 * The firmware image's own RAM size, if it carries one.
 * Port of brcmf_pcie_adjust_ramsize() (pcie.c:1595-1614) -- see the note in
 * AppleBcmWifiCore.h for why this returns the value rather than assigning it.
 */
int
AppleBcmWifiAdjustRamSize(const uint8_t *Firmware, uint32_t FirmwareLength,
                          uint32_t *RamSize)
{
    uint32_t magic;
    uint32_t newsize;
    const uint8_t *field;

    if (Firmware == NULL || RamSize == NULL)
        return 0;
    if (FirmwareLength < APPLE_BCM_WIFI_RAMSIZE_OFFSET + 8u)
        return 0;

    field = Firmware + APPLE_BCM_WIFI_RAMSIZE_OFFSET;
    magic = (uint32_t)field[0] | ((uint32_t)field[1] << 8) |
            ((uint32_t)field[2] << 16) | ((uint32_t)field[3] << 24);
    if (magic != APPLE_BCM_WIFI_RAMSIZE_MAGIC)
        return 0;

    newsize = (uint32_t)field[4] | ((uint32_t)field[5] << 8) |
              ((uint32_t)field[6] << 16) | ((uint32_t)field[7] << 24);
    *RamSize = newsize;
    return 1;
}

/* ==========================================================================
 * Which OTP region, if any, this chip actually has
 * ==========================================================================
 *
 * Direct port of brcmf_pcie_read_otp()'s chip dispatch
 * (pcie.c:2053-2078 in the Asahi tree checked out at
 * .../linux-yuka-m5/drivers/net/wireless/broadcom/brcm80211/brcmfmac/pcie.c):
 *
 *     case BRCM_CC_4355_CHIP_ID: coreid = CHIPCOMMON; base = 0x8c0;  words = 0xb2;
 *     case BRCM_CC_4364_CHIP_ID: coreid = CHIPCOMMON; base = 0x8c0;  words = 0x1a0;
 *     case BRCM_CC_4377_CHIP_ID:
 *     case BRCM_CC_4378_CHIP_ID: coreid = GCI;        base = 0x1120; words = 0x170;
 *     case BRCM_CC_4387_CHIP_ID: coreid = GCI;        base = 0x113c; words = 0x170;
 *     default:  / * OTP not supported on this chip * /  return 0;
 *
 * THE POINT OF THIS FUNCTION IS THE `default` CASE.
 *
 * BCM4388 is NOT in that table. The one driver that runs this silicon family
 * over PCIe reads no Wi-Fi OTP at all on 4388: brcmf_pcie_read_otp() returns
 * 0 immediately, devinfo->otp.valid stays false, and the Apple
 * firmware-selection path at pcie.c:2262-2265 is simply skipped. That is not
 * an oversight to be filled in with a guess -- it is the reference behaviour,
 * and this driver now matches it.
 *
 * What this driver used to do instead was read a whole 4 KiB page at a
 * hard-coded GCI + 0x1000, a location the m1n1 OTP capture path
 * itself labels "a documented hypothesis set, not settled fact". The nearest
 * chip the reference does support, 4387, reads 0x170 words (0x2e0 bytes) from
 * GCI + 0x113c -- so the page read began 0x13c bytes BEFORE the reference
 * region and ran 0xbe4 bytes PAST its end. MEASURED consequence on J414s: the
 * read reached backplane GCI + 0x1800, the endpoint did not decode it, and
 * the resulting external abort froze the guest under m1n1.
 *
 * Returns 1 when the chip has a defined OTP region (Out is filled), 0 when it
 * has none (Out->supported is cleared). 0 is a NORMAL, non-fatal answer.
 */
/*
 * See the contract in AppleBcmWifiCore.h. Kept here, pure and testable,
 * rather than as an inline mask at each call site: the 0.12.0.0 bugcheck was
 * an inline mask that nobody had written.
 */
int
AppleBcmWifiAccessIsNaturallyAligned(uint32_t Address, uint32_t Width)
{
    if (Width != 1u && Width != 2u && Width != 4u && Width != 8u)
        return 0;
    return (Address & (Width - 1u)) == 0u;
}

/*
 * See the contract in AppleBcmWifiCore.h. Order matters: the most severe
 * condition wins, because each later check is only meaningful if the earlier
 * ones passed. "Config space says all-ones" must be decided before anything
 * is read OUT of that all-ones value, or a dead function looks like a device
 * with every capability bit set.
 */
uint32_t
AppleBcmWifiClassifyDeviceLiveness(uint32_t VendorDevice,
                                   uint32_t CommandStatus, uint32_t Bar2Base,
                                   uint32_t ExpectedBar2Base,
                                   uint32_t LinkStatus, int LinkStatusValid,
                                   uint32_t LinkCapabilities)
{
    uint32_t command = CommandStatus & 0xffffu;
    uint32_t status = (CommandStatus >> 16) & 0xffffu;

    /* An Unsupported Request completed by the root complex reads as all-ones.
     * A vendor ID of 0xffff is not a device. */
    if (VendorDevice == 0xffffffffu || (VendorDevice & 0xffffu) == 0xffffu ||
        (VendorDevice & 0xffffu) == 0u)
        return (uint32_t)APPLE_BCM_WIFI_LIVENESS_FUNCTION_GONE;
    if (CommandStatus == 0xffffffffu)
        return (uint32_t)APPLE_BCM_WIFI_LIVENESS_FUNCTION_GONE;

    /*
     * The link is only part of the verdict when it could actually be read --
     * a missing PCI Express capability is not evidence either way -- AND when
     * the port implements Data Link Layer Link Active Reporting (Link
     * Capabilities bit 20). Without that capability bit the spec leaves Link
     * Status bit 13 permanently 0, and MEASURED 2026-08-03 on this unit that
     * is exactly the state: bit 13 clear (Link Status 0x1012) on the same
     * poll iteration whose config reads returned 0x443414e4 -- and a config
     * cycle that completes has, by construction, traversed the link. The
     * function's own successful answer outranks an optional status bit.
     */
    if (LinkStatusValid &&
        (LinkCapabilities & APPLE_BCM_WIFI_PCIE_LINK_ACTIVE_REPORTING) != 0 &&
        (LinkStatus & APPLE_BCM_WIFI_PCIE_LINK_ACTIVE) == 0)
        return (uint32_t)APPLE_BCM_WIFI_LIVENESS_LINK_DOWN;

    /* A function-level reset clears Memory Space Enable. Every BAR access
     * while it is clear is an Unsupported Request -- which on this platform
     * is an external abort, not a 0xffffffff. */
    if ((command & APPLE_BCM_WIFI_PCI_COMMAND_MEMORY_SPACE) == 0)
        return (uint32_t)APPLE_BCM_WIFI_LIVENESS_MEMORY_DISABLED;

    /* ...and it also reverts the BARs to zero. Comparing against the base the
     * OS actually assigned catches a reset that left memory decode on. Only
     * checked when the caller knows what to expect. */
    if (ExpectedBar2Base != 0u &&
        (Bar2Base & ~0xfu) != (ExpectedBar2Base & ~0xfu))
        return (uint32_t)APPLE_BCM_WIFI_LIVENESS_BAR_LOST;

    /*
     * Signaled Target Abort is checked BEFORE the generic error mask and is
     * fail-closed, unlike every other latched bit. It means this function
     * refused a transaction addressed TO it -- i.e. an address inside its own
     * BAR is not backed. Continuing to read that BAR is not a risk worth
     * taking a second time, and on this platform the second time is an
     * external abort, not a returned 0xffffffff.
     */
    if ((status & APPLE_BCM_WIFI_PCI_STATUS_SIGNALED_TARGET_ABORT) != 0)
        return (uint32_t)APPLE_BCM_WIFI_LIVENESS_TCM_UNBACKED;

    if ((status & APPLE_BCM_WIFI_PCI_STATUS_ERROR_MASK) != 0)
        return (uint32_t)APPLE_BCM_WIFI_LIVENESS_ERROR_LATCHED;

    return (uint32_t)APPLE_BCM_WIFI_LIVENESS_OK;
}

int
AppleBcmWifiLivenessPermitsBarAccess(uint32_t Liveness)
{
    return Liveness == (uint32_t)APPLE_BCM_WIFI_LIVENESS_OK ||
           Liveness == (uint32_t)APPLE_BCM_WIFI_LIVENESS_ERROR_LATCHED;
}

/*
 * See the contract in AppleBcmWifiCore.h. D1/D2/D3 and PrepareForHibernation
 * come back to D0 within this start (if they come back at all); D3Final does
 * not; anything else is not a value WDF hands out and is treated as final.
 */
int
AppleBcmWifiD0ExitTargetIsFinal(uint32_t TargetState)
{
    switch (TargetState) {
    case APPLE_BCM_WIFI_WDF_POWER_DEVICE_D1:
    case APPLE_BCM_WIFI_WDF_POWER_DEVICE_D2:
    case APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3:
    case APPLE_BCM_WIFI_WDF_POWER_DEVICE_PREPARE_FOR_HIBERNATION:
        return 0;
    default:
        return 1;
    }
}

uint32_t
AppleBcmWifiPlanD0Exit(uint32_t TargetState, int Synthetic, int GateClosed)
{
    /* Stopping the timer and draining are always safe (neither touches the
     * device) and always needed: the gate must not close under a holder. */
    uint32_t plan = APPLE_BCM_WIFI_D0_EXIT_STOP_POLL |
                    APPLE_BCM_WIFI_D0_EXIT_DRAIN |
                    APPLE_BCM_WIFI_D0_EXIT_CLOSE_GATE;
    int final = AppleBcmWifiD0ExitTargetIsFinal(TargetState);

    if (final)
        plan |= APPLE_BCM_WIFI_D0_EXIT_FINAL;
    if (Synthetic)
        plan |= APPLE_BCM_WIFI_D0_EXIT_SYNTHETIC;
    if (GateClosed)
        plan |= APPLE_BCM_WIFI_D0_EXIT_ALREADY_CLOSED;

    /* The device steps need real hardware, a gate that is still open (the
     * proof that nothing has already declared the function out of D0), and
     * a target that actually powers the function down -- every one except
     * the hibernation-path target, which keeps the device usable. */
    if (!Synthetic && !GateClosed &&
        TargetState !=
            APPLE_BCM_WIFI_WDF_POWER_DEVICE_PREPARE_FOR_HIBERNATION) {
        plan |= APPLE_BCM_WIFI_D0_EXIT_HW_STOP | APPLE_BCM_WIFI_D0_EXIT_QUIESCE;
        /* Sleep / hibernate / Fast Startup: D0 may come back in this start,
         * and the firmware will not be there when it does. */
        if (!final)
            plan |= APPLE_BCM_WIFI_D0_EXIT_RESTART_ON_REENTRY;
    }
    return plan;
}

uint32_t
AppleBcmWifiReleaseQuiescePreconditions(int ChipIdentified, int Bar0Mapped,
                                        int BusAcquired, int GateClosed)
{
    uint32_t state = APPLE_BCM_WIFI_RELEASE_QUIESCE_ATTEMPTED;

    if (!ChipIdentified)
        state |= APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_CHIP;
    if (!Bar0Mapped)
        state |= APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BAR0;
    if (!BusAcquired)
        state |= APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BUS;
    if (GateClosed)
        state |= APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NOT_D0;
    return state;
}

/*
 * See the contract in AppleBcmWifiCore.h. As in the liveness classifier, an
 * all-ones answer is decided before any bit is read out of it, or a function
 * that has left the bus looks like one in D3hot with decode enabled.
 */
uint32_t
AppleBcmWifiClassifyFunctionDecode(uint32_t VendorDevice,
                                   uint32_t CommandStatus, int PmcsrValid,
                                   uint32_t Pmcsr)
{
    if (VendorDevice == 0xffffffffu || (VendorDevice & 0xffffu) == 0xffffu ||
        (VendorDevice & 0xffffu) == 0u || CommandStatus == 0xffffffffu)
        return (uint32_t)APPLE_BCM_WIFI_FUNCTION_DECODE_FUNCTION_GONE;
    if (!PmcsrValid)
        return (uint32_t)APPLE_BCM_WIFI_FUNCTION_DECODE_PM_UNREADABLE;
    if (Pmcsr == 0xffffffffu)
        return (uint32_t)APPLE_BCM_WIFI_FUNCTION_DECODE_FUNCTION_GONE;
    /* Power state before decode: in D3hot the BARs decode nothing whatever
     * the Command register says, so NOT_D0 is the more exact verdict. */
    if ((Pmcsr & APPLE_BCM_WIFI_PCI_PMCSR_STATE_MASK) != 0u)
        return (uint32_t)APPLE_BCM_WIFI_FUNCTION_DECODE_NOT_D0;
    if ((CommandStatus & APPLE_BCM_WIFI_PCI_COMMAND_MEMORY_SPACE) == 0u)
        return (uint32_t)APPLE_BCM_WIFI_FUNCTION_DECODE_MEMORY_DISABLED;
    return (uint32_t)APPLE_BCM_WIFI_FUNCTION_DECODE_D0;
}

int
AppleBcmWifiFunctionDecodePermitsBarAccess(uint32_t Verdict)
{
    return Verdict == (uint32_t)APPLE_BCM_WIFI_FUNCTION_DECODE_D0;
}

int
AppleBcmWifiOtpPlanForChip(uint32_t ChipCommonId,
                           struct apple_bcm_wifi_otp_plan *Out)
{
    uint32_t chip = ChipCommonId & 0xffffu;

    if (Out == NULL)
        return 0;
    Out->supported = 0;
    Out->core_id = 0;
    Out->core_offset = 0;
    Out->word_count = 0;

    switch (chip) {
    case APPLE_BCM_WIFI_CHIP_ID_4355:
        Out->core_id = APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON;
        Out->core_offset = 0x8c0u;
        Out->word_count = 0xb2u;
        break;
    case APPLE_BCM_WIFI_CHIP_ID_4364:
        Out->core_id = APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON;
        Out->core_offset = 0x8c0u;
        Out->word_count = 0x1a0u;
        break;
    case APPLE_BCM_WIFI_CHIP_ID_4377:
    case APPLE_BCM_WIFI_CHIP_ID_4378:
        Out->core_id = APPLE_BCM_WIFI_CORE_ID_GCI;
        Out->core_offset = 0x1120u;
        Out->word_count = 0x170u;
        break;
    case APPLE_BCM_WIFI_CHIP_ID_4387:
        Out->core_id = APPLE_BCM_WIFI_CORE_ID_GCI;
        Out->core_offset = 0x113cu;
        Out->word_count = 0x170u;
        break;
    case APPLE_BCM_WIFI_CHIP_ID_4388:
        /*
         * ADDED 2026-08-01, and the whole reason wifi_module/wifi_vendor/
         * wifi_version came back as empty strings from a live boot whose
         * otp_status was 0: this case did not exist, so the default arm below
         * returned "no OTP region" and the driver never issued a read at all.
         * The manifest-vs-OTP cross-check in AppleBcmWifiLoadManifest() only
         * compares when wifi_module[0] != '\0', so it silently did not run --
         * nothing verified that the staged firmware belonged to this unit.
         *
         * AsahiLinux/linux `asahi` e8efe09, pcie.c:2429-2433:
         *
         *     case BRCM_CC_4388_CHIP_ID:
         *             coreid = BCMA_CORE_GCI;
         *             base   = 0x115c;
         *             words  = 0x150;
         *
         * which is the same GCI +0x115c / 0x150 words that
         * drivers/AppleBcmWifi/README.md already documented, so this
         * is two independent sources agreeing, not one being trusted.
         *
         * Project memory says the BCM4388 OTP needs the vendor config windows
         * 0x70/0x74/0x78/0x80/0x84 before BAR0 +0x415c is readable. That note
         * is about the FIXED-window path the Bluetooth function uses; this is
         * the DYNAMIC backplane window (config 0x80) pointed at the GCI core's
         * enumerated base, which is the path Asahi Linux uses on this exact
         * part and the one AppleBcmWifiReadBackplaneOtpWords16() implements.
         * If the read comes back all-ones anyway, the raw words are now in
         * telemetry (otp_first_words) and that settles it in one boot.
         */
        Out->core_id = APPLE_BCM_WIFI_CORE_ID_GCI;
        Out->core_offset = 0x115cu;
        Out->word_count = 0x150u;
        break;
    default:
        /* brcmfmac: "OTP not supported on this chip" (pcie.c:2434-2436). */
        return 0;
    }
    Out->supported = 1;
    return 1;
}

/*
 * Resolve a plan against the cores the EROM walk actually found.
 *
 * brcmfmac does exactly this and no more:
 *     core = brcmf_chip_get_core(devinfo->ci, coreid);
 *     if (!core) { brcmf_err("No OTP core\n"); return -ENODEV; }
 *     base = brcmf_pcie_buscore_prep_addr(pdev, base + core->base);
 * (pcie.c:2080-2112). The base is the ENUMERATED core's base, never a
 * constant: a hard-coded core address is an address nothing has confirmed the
 * part decodes, which is how the frozen-guest read at GCI + 0x1800 happened.
 *
 * Also refuses a region that would cross the 4 KiB window boundary, because
 * the caller would then have to move the window mid-read. Both supported
 * regions are comfortably inside one page (0x1120 + 0x2e0 = 0x1400 -> the
 * page at core+0x1000; 0x8c0 + 0x164 -> the page at core+0x0), so this
 * rejects only a table entry that was mistyped, never a real one.
 */
int
AppleBcmWifiOtpResolveRegion(const struct apple_bcm_wifi_erom_result *Cores,
                             const struct apple_bcm_wifi_otp_plan *Plan,
                             uint32_t *BackplaneAddress, uint32_t *ByteCount)
{
    struct apple_bcm_wifi_core_info core;
    uint32_t address;
    uint32_t bytes;

    if (Cores == NULL || Plan == NULL || BackplaneAddress == NULL ||
        ByteCount == NULL || !Plan->supported || Plan->word_count == 0)
        return 0;
    if (!AppleBcmWifiEromFindCore(Cores, Plan->core_id, &core))
        return 0;

    bytes = Plan->word_count * 2u;
    address = core.base_address + Plan->core_offset;
    /* Overflow of the 32-bit backplane address space is not a real case, but
     * an unchecked wrap would turn a typo into an arbitrary window. */
    if (address < core.base_address || bytes / 2u != Plan->word_count)
        return 0;
    if ((address & (APPLE_BCM_WIFI_BAR0_WINDOW_BYTES - 1u)) + bytes >
        APPLE_BCM_WIFI_BAR0_WINDOW_BYTES)
        return 0;

    *BackplaneAddress = address;
    *ByteCount = bytes;
    return 1;
}

/* ==========================================================================
 * Wi-Fi OTP TLV parsing (ported from the m1n1 OTP capture path)
 * ========================================================================== */

static int
OtpFindSysVendorSection(const uint8_t *Data, size_t Length,
                        const uint8_t **PayloadOut, size_t *PayloadLenOut)
{
    size_t index = 0;
    int found = 0;

    if (Length < 2)
        return 0;
    while (index + 1 < Length) {
        uint8_t tag = Data[index];
        uint8_t len;

        if (tag == APPLE_BCM_WIFI_OTP_TAG_END)
            break;
        len = Data[index + 1];
        if (index + 2u + len > Length)
            break;
        if (tag == APPLE_BCM_WIFI_OTP_TAG_SYS_VENDOR) {
            if (found)
                return 0; /* ambiguous: more than one section */
            found = 1;
            if (PayloadOut != NULL)
                *PayloadOut = Data + index + 2;
            if (PayloadLenOut != NULL)
                *PayloadLenOut = len;
        }
        index += 2u + len;
    }
    return found;
}

/* Tries to interpret Data[0] as an OTP TLV tag byte with Data[1] as its
 * length -- i.e. treats Data as the START of a (possible) TLV entry without
 * requiring it to be reached by walking a chain from offset 0. This is the
 * primitive select_wifi_otp() in the Python tool builds on: it is tried
 * once at the documented GCI+0x15c hypothesis and, on failure, at every
 * byte offset in a bounded scan, because the GCI OTP page is a raw memory
 * dump with unrelated bytes before the TLV region, not a clean TLV chain
 * starting at byte 0 (unlike the compact dedicated Bluetooth OTP blob,
 * which is one). */
static int
OtpTryTagAt(const uint8_t *Data, size_t Length, const uint8_t **PayloadOut,
           size_t *PayloadLenOut)
{
    uint8_t len;

    if (Length < 2 || Data[0] != APPLE_BCM_WIFI_OTP_TAG_SYS_VENDOR)
        return 0;
    len = Data[1];
    if ((size_t)2 + len > Length)
        return 0;
    *PayloadOut = Data + 2;
    *PayloadLenOut = len;
    return 1;
}

/* Splits a SYS_VENDOR payload into its chip_params/board_params strings and
 * extracts a single-character tag's value ("Tag=value", space-separated).
 * TagChar identifies which of the two strings to search (chip or board) is
 * selected by the caller via ChipNotBoard. */
static int
OtpParamsGetTag(const char *Text, size_t TextLength, char TagChar, char *Out,
                size_t OutSize)
{
    size_t index = 0;

    while (index < TextLength) {
        char tag;
        size_t value_start;
        size_t value_end;
        size_t value_len;

        while (index < TextLength && Text[index] == ' ')
            index++;
        if (index >= TextLength)
            break;
        tag = Text[index];
        index++;
        if (index >= TextLength || Text[index] != '=')
            return 0; /* malformed */
        index++;
        value_start = index;
        value_end = value_start;
        while (value_end < TextLength && Text[value_end] != ' ')
            value_end++;
        value_len = value_end - value_start;
        if (tag == TagChar) {
            if (value_len >= OutSize)
                return 0;
            memcpy(Out, Text + value_start, value_len);
            Out[value_len] = '\0';
            return 1;
        }
        index = value_end;
    }
    return 0;
}

static int
OtpSplitSysVendor(const uint8_t *Payload, size_t PayloadLength,
                  const char **ChipParams, size_t *ChipLength,
                  const char **BoardParams, size_t *BoardLength)
{
    const uint8_t *rest;
    size_t rest_length;
    size_t chip_end;
    size_t board_start;
    size_t board_end;
    size_t i;

    if (PayloadLength < 6)
        return 0;
    if (AppleBcmReadLe32(Payload) != APPLE_BCM_WIFI_OTP_SYS_VENDOR_HEADER)
        return 0;
    rest = Payload + 4;
    rest_length = PayloadLength - 4;

    chip_end = SIZE_MAX;
    for (i = 0; i < rest_length; i++) {
        if (rest[i] == '\0') {
            chip_end = i;
            break;
        }
    }
    if (chip_end == SIZE_MAX)
        return 0;
    board_start = chip_end + 1;
    board_end = SIZE_MAX;
    for (i = board_start; i < rest_length; i++) {
        if (rest[i] == '\0') {
            board_end = i;
            break;
        }
    }
    if (board_end == SIZE_MAX)
        return 0;

    *ChipParams = (const char *)rest;
    *ChipLength = chip_end;
    *BoardParams = (const char *)(rest + board_start);
    *BoardLength = board_end - board_start;
    return 1;
}

int
AppleBcmWifiParseWifiOtpPage(const uint8_t *Page, size_t PageSize,
                             struct apple_bcm_wifi_otp_identity *Out)
{
    const uint8_t *payload = NULL;
    size_t payload_length = 0;
    const char *chip_params;
    size_t chip_length;
    const char *board_params;
    size_t board_length;
    uint32_t tlv_offset;
    int have_candidate = 0;

    if (Page == NULL || Out == NULL)
        return 0;

    /* Phase 1: the documented GCI+0x15c hypothesis. */
    if (PageSize > APPLE_BCM_WIFI_OTP_WIFI_DOC_OFFSET) {
        const uint8_t *candidate_payload;
        size_t candidate_length;
        if (OtpTryTagAt(Page + APPLE_BCM_WIFI_OTP_WIFI_DOC_OFFSET,
                       PageSize - APPLE_BCM_WIFI_OTP_WIFI_DOC_OFFSET,
                       &candidate_payload, &candidate_length) &&
            OtpSplitSysVendor(candidate_payload, candidate_length,
                              &chip_params, &chip_length, &board_params,
                              &board_length)) {
            payload = candidate_payload;
            payload_length = candidate_length;
            tlv_offset = APPLE_BCM_WIFI_OTP_WIFI_DOC_OFFSET;
            have_candidate = 1;
        }
    }

    /* Phase 2: a bounded scan, accepted only if the match is unique --
     * matching select_wifi_otp()'s fail-closed-on-ambiguity contract. */
    if (!have_candidate) {
        size_t offset;
        size_t match_count = 0;
        size_t match_offset = 0;

        for (offset = 0; offset + 2u <= PageSize; offset++) {
            const uint8_t *candidate_payload;
            size_t candidate_length;
            if (!OtpTryTagAt(Page + offset, PageSize - offset,
                            &candidate_payload, &candidate_length))
                continue;
            if (!OtpSplitSysVendor(candidate_payload, candidate_length,
                                   &chip_params, &chip_length, &board_params,
                                   &board_length))
                continue;
            match_count++;
            match_offset = offset;
            payload = candidate_payload;
            payload_length = candidate_length;
        }
        if (match_count != 1)
            return 0; /* absent or ambiguous: fail closed */
        tlv_offset = (uint32_t)match_offset;
        /* Re-split the winning candidate (board_params/chip_params from the
         * loop already point at it, but re-derive for clarity/safety). */
        if (!OtpSplitSysVendor(payload, payload_length, &chip_params,
                               &chip_length, &board_params, &board_length))
            return 0;
    }

    (void)chip_params;
    (void)chip_length;
    memset(Out, 0, sizeof(*Out));
    Out->tlv_offset = tlv_offset;
    if (!OtpParamsGetTag(board_params, board_length, 'M', Out->wifi_module,
                         sizeof(Out->wifi_module)))
        return 0;
    if (!OtpParamsGetTag(board_params, board_length, 'V', Out->wifi_vendor,
                         sizeof(Out->wifi_vendor)))
        return 0;
    if (!OtpParamsGetTag(board_params, board_length, 'm', Out->wifi_version,
                         sizeof(Out->wifi_version)))
        return 0;
    return 1;
}

int
AppleBcmWifiWifiRevisionLetter(uint32_t ChipCommonId, char *RevisionLetter)
{
    uint32_t chip = ChipCommonId & 0xffffu;
    uint32_t revision = (ChipCommonId >> 16) & 0xfu;

    if ((chip != APPLE_BCM_WIFI_CHIP_ID_4378 &&
         chip != APPLE_BCM_WIFI_CHIP_ID_4387 &&
         chip != APPLE_BCM_WIFI_CHIP_ID_4388) ||
        RevisionLetter == NULL)
        return 0;
    *RevisionLetter = (revision <= 3u) ? 'B' : 'C';
    return 1;
}

uint32_t
AppleBcmWifiRamBaseForChip(uint32_t ChipCommonId)
{
    switch (ChipCommonId & 0xffffu) {
    case APPLE_BCM_WIFI_CHIP_ID_4378:
        return APPLE_BCM_WIFI_4378_RAM_BASE;
    case APPLE_BCM_WIFI_CHIP_ID_4387:
        return APPLE_BCM_WIFI_4387_RAM_BASE;
    case APPLE_BCM_WIFI_CHIP_ID_4388:
        return APPLE_BCM_WIFI_4388_RAM_BASE;
    default:
        return 0u;
    }
}

uint32_t
AppleBcmWifiRamSizePriorForChip(uint32_t ChipCommonId)
{
    switch (ChipCommonId & 0xffffu) {
    case APPLE_BCM_WIFI_CHIP_ID_4387:
        return APPLE_BCM_WIFI_4387_RAM_SIZE;
    case APPLE_BCM_WIFI_CHIP_ID_4388:
        return APPLE_BCM_WIFI_4388_RAM_SIZE;
    default:
        return 0u;
    }
}

/* Bluetooth OTP is BAR0+0x415c, 0xe0 bytes, same TLV/SYS_VENDOR layout with
 * chip tag 's' (stepping) and board tag 'V' (vendor). Exposed for
 * completeness/testing even though AppleBcmBluetooth owns consuming it. */
int
AppleBcmWifiParseBluetoothOtp(const uint8_t *Otp, size_t OtpSize, char *Stepping,
                              size_t SteppingSize, char *Vendor,
                              size_t VendorSize)
{
    const uint8_t *payload;
    size_t payload_length;
    const char *chip_params;
    size_t chip_length;
    const char *board_params;
    size_t board_length;

    if (Otp == NULL || Stepping == NULL || Vendor == NULL)
        return 0;
    if (!OtpFindSysVendorSection(Otp, OtpSize, &payload, &payload_length))
        return 0;
    if (!OtpSplitSysVendor(payload, payload_length, &chip_params, &chip_length,
                           &board_params, &board_length))
        return 0;
    if (!OtpParamsGetTag(chip_params, chip_length, 's', Stepping, SteppingSize))
        return 0;
    if (!OtpParamsGetTag(board_params, board_length, 'V', Vendor, VendorSize))
        return 0;
    return 1;
}

/* ==========================================================================
 * SHA-256 (FIPS 180-4)
 * ========================================================================== */

static const uint32_t kSha256InitialState[8] = {
    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};

static const uint32_t kSha256RoundConstants[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
    0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
    0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
    0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
    0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
    0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
    0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
    0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static uint32_t
Sha256RotateRight(uint32_t Value, uint32_t Bits)
{
    return (Value >> Bits) | (Value << (32u - Bits));
}

static void
Sha256ProcessBlock(uint32_t State[8], const uint8_t Block[64])
{
    uint32_t schedule[64];
    uint32_t a, b, c, d, e, f, g, h;
    int i;

    for (i = 0; i < 16; i++)
        schedule[i] = AppleBcmReadBe32(Block + (size_t)i * 4);
    for (i = 16; i < 64; i++) {
        uint32_t s0 = Sha256RotateRight(schedule[i - 15], 7) ^
                      Sha256RotateRight(schedule[i - 15], 18) ^
                      (schedule[i - 15] >> 3);
        uint32_t s1 = Sha256RotateRight(schedule[i - 2], 17) ^
                      Sha256RotateRight(schedule[i - 2], 19) ^
                      (schedule[i - 2] >> 10);
        schedule[i] = schedule[i - 16] + s0 + schedule[i - 7] + s1;
    }

    a = State[0]; b = State[1]; c = State[2]; d = State[3];
    e = State[4]; f = State[5]; g = State[6]; h = State[7];

    for (i = 0; i < 64; i++) {
        uint32_t s1 = Sha256RotateRight(e, 6) ^ Sha256RotateRight(e, 11) ^
                      Sha256RotateRight(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + s1 + ch + kSha256RoundConstants[i] + schedule[i];
        uint32_t s0 = Sha256RotateRight(a, 2) ^ Sha256RotateRight(a, 13) ^
                      Sha256RotateRight(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = s0 + maj;

        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }

    State[0] += a; State[1] += b; State[2] += c; State[3] += d;
    State[4] += e; State[5] += f; State[6] += g; State[7] += h;
}

void
AppleBcmWifiSha256Init(struct apple_bcm_wifi_sha256_context *Context)
{
    memcpy(Context->state, kSha256InitialState, sizeof(Context->state));
    Context->total_length = 0;
    Context->buffered = 0;
}

void
AppleBcmWifiSha256Update(struct apple_bcm_wifi_sha256_context *Context,
                         const void *Data, size_t Length)
{
    const uint8_t *bytes = (const uint8_t *)Data;

    Context->total_length += (uint64_t)Length;
    while (Length > 0) {
        size_t take = 64 - Context->buffered;
        if (take > Length)
            take = Length;
        memcpy(Context->buffer + Context->buffered, bytes, take);
        Context->buffered += take;
        bytes += take;
        Length -= take;
        if (Context->buffered == 64) {
            Sha256ProcessBlock(Context->state, Context->buffer);
            Context->buffered = 0;
        }
    }
}

void
AppleBcmWifiSha256Final(struct apple_bcm_wifi_sha256_context *Context,
                        uint8_t Digest[32])
{
    uint64_t bit_length = Context->total_length * 8u;
    uint8_t pad = 0x80u;
    uint8_t zero = 0x00u;
    uint8_t length_bytes[8];
    int i;

    AppleBcmWifiSha256Update(Context, &pad, 1);
    while (Context->buffered != 56)
        AppleBcmWifiSha256Update(Context, &zero, 1);
    for (i = 0; i < 8; i++)
        length_bytes[i] = (uint8_t)(bit_length >> (56 - i * 8));
    /* Append directly: this is exactly 8 bytes and buffered is already 56,
     * so it completes one final block without recursing through the
     * length-tracking Update() (total_length must not include the length
     * suffix itself). */
    memcpy(Context->buffer + 56, length_bytes, 8);
    Sha256ProcessBlock(Context->state, Context->buffer);
    Context->buffered = 0;

    for (i = 0; i < 8; i++) {
        Digest[i * 4 + 0] = (uint8_t)(Context->state[i] >> 24);
        Digest[i * 4 + 1] = (uint8_t)(Context->state[i] >> 16);
        Digest[i * 4 + 2] = (uint8_t)(Context->state[i] >> 8);
        Digest[i * 4 + 3] = (uint8_t)(Context->state[i]);
    }
}

static int
HexNibble(char Character, uint8_t *Out)
{
    if (Character >= '0' && Character <= '9') {
        *Out = (uint8_t)(Character - '0');
        return 1;
    }
    if (Character >= 'a' && Character <= 'f') {
        *Out = (uint8_t)(Character - 'a' + 10);
        return 1;
    }
    if (Character >= 'A' && Character <= 'F') {
        *Out = (uint8_t)(Character - 'A' + 10);
        return 1;
    }
    return 0;
}

int
AppleBcmWifiSha256DigestMatchesHex(const uint8_t Digest[32], const char *Hex64)
{
    size_t i;

    if (Hex64 == NULL || strlen(Hex64) != 64)
        return 0;
    for (i = 0; i < 32; i++) {
        uint8_t high, low;
        if (!HexNibble(Hex64[i * 2], &high) ||
            !HexNibble(Hex64[i * 2 + 1], &low))
            return 0;
        if ((uint8_t)((high << 4) | low) != Digest[i])
            return 0;
    }
    return 1;
}

/* ==========================================================================
 * Firmware manifest parsing. This is a bounded, allocation-free JSON-subset
 * reader for the exact schema-2 shape in
 * integration/hardware/wireless/j414s-bcm4388-manifest.example.json,
 * enforcing the same contract as tools/validate-apple-bcm-wireless-firmware.py
 * (identity fields, OTP field patterns, firmware_source.wifi_family
 * derivation, per-role source_name conventions, and the 9-required/
 * 1-optional role set).
 * ========================================================================== */

#define JSON_MAX_DEPTH 16

struct json_cursor {
    const char *data;
    size_t length;
    size_t pos;
};

static void
JsonSkipWhitespace(struct json_cursor *Cursor)
{
    while (Cursor->pos < Cursor->length) {
        char c = Cursor->data[Cursor->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            Cursor->pos++;
        else
            break;
    }
}

static int
JsonPeek(struct json_cursor *Cursor, char *Out)
{
    if (Cursor->pos >= Cursor->length)
        return 0;
    *Out = Cursor->data[Cursor->pos];
    return 1;
}

static int
JsonConsume(struct json_cursor *Cursor, char Expected)
{
    char c;
    if (!JsonPeek(Cursor, &c) || c != Expected)
        return 0;
    Cursor->pos++;
    return 1;
}

static int
JsonParseString(struct json_cursor *Cursor, char *Out, size_t OutSize)
{
    size_t written = 0;
    char c;

    if (OutSize == 0 || !JsonConsume(Cursor, '"'))
        return 0;
    for (;;) {
        if (!JsonPeek(Cursor, &c))
            return 0;
        Cursor->pos++;
        if (c == '"') {
            Out[written] = '\0';
            return 1;
        }
        if (c == '\\') {
            char escape;
            if (!JsonPeek(Cursor, &escape))
                return 0;
            Cursor->pos++;
            switch (escape) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            default: return 0; /* \u and anything else: fail closed */
            }
        } else if ((unsigned char)c < 0x20u) {
            return 0;
        }
        if (written + 1 >= OutSize)
            return 0; /* would truncate: reject rather than silently cut */
        Out[written] = c;
        written++;
    }
}

static int
JsonParseInt(struct json_cursor *Cursor, int *Out)
{
    int negative = 0;
    long value = 0;
    char c;
    int any = 0;

    if (JsonPeek(Cursor, &c) && c == '-') {
        negative = 1;
        Cursor->pos++;
    }
    while (JsonPeek(Cursor, &c) && c >= '0' && c <= '9') {
        value = value * 10 + (c - '0');
        Cursor->pos++;
        any = 1;
        if (value > 1000000L)
            return 0;
    }
    if (!any)
        return 0;
    *Out = (int)(negative ? -value : value);
    return 1;
}

static int JsonSkipValue(struct json_cursor *Cursor, int Depth);

static int
JsonExpectLiteral(struct json_cursor *Cursor, const char *Literal)
{
    size_t i;
    for (i = 0; Literal[i] != '\0'; i++) {
        if (!JsonConsume(Cursor, Literal[i]))
            return 0;
    }
    return 1;
}

static int
JsonSkipValue(struct json_cursor *Cursor, int Depth)
{
    char c;
    char scratch[APPLE_BCM_WIFI_MANIFEST_MAX_PATH];

    if (Depth > JSON_MAX_DEPTH)
        return 0;
    JsonSkipWhitespace(Cursor);
    if (!JsonPeek(Cursor, &c))
        return 0;
    if (c == '"')
        return JsonParseString(Cursor, scratch, sizeof(scratch));
    if (c == '{') {
        Cursor->pos++;
        JsonSkipWhitespace(Cursor);
        if (JsonPeek(Cursor, &c) && c == '}') {
            Cursor->pos++;
            return 1;
        }
        for (;;) {
            JsonSkipWhitespace(Cursor);
            if (!JsonParseString(Cursor, scratch, sizeof(scratch)))
                return 0;
            JsonSkipWhitespace(Cursor);
            if (!JsonConsume(Cursor, ':'))
                return 0;
            if (!JsonSkipValue(Cursor, Depth + 1))
                return 0;
            JsonSkipWhitespace(Cursor);
            if (JsonConsume(Cursor, ','))
                continue;
            if (JsonConsume(Cursor, '}'))
                break;
            return 0;
        }
        return 1;
    }
    if (c == '[') {
        Cursor->pos++;
        JsonSkipWhitespace(Cursor);
        if (JsonPeek(Cursor, &c) && c == ']') {
            Cursor->pos++;
            return 1;
        }
        for (;;) {
            if (!JsonSkipValue(Cursor, Depth + 1))
                return 0;
            JsonSkipWhitespace(Cursor);
            if (JsonConsume(Cursor, ','))
                continue;
            if (JsonConsume(Cursor, ']'))
                break;
            return 0;
        }
        return 1;
    }
    if (c == 't')
        return JsonExpectLiteral(Cursor, "true");
    if (c == 'f')
        return JsonExpectLiteral(Cursor, "false");
    if (c == 'n')
        return JsonExpectLiteral(Cursor, "null");
    if (c == '-' || (c >= '0' && c <= '9')) {
        int dummy;
        return JsonParseInt(Cursor, &dummy);
    }
    return 0;
}

struct json_known_field {
    const char *key;
    char *out;
    size_t out_size;
    int seen;
};

/* Parses a `{ "key": "value", ... }` object where every value is a JSON
 * string. Known keys (matched by exact name) are copied into their target
 * buffer and marked seen; behavior for keys outside Fields depends on
 * AllowExtra. All Fields must end up seen or this fails (a missing known
 * key is as much a contract violation as an unknown one when AllowExtra is
 * false, and mirrors the Python validator's `section.get(key) != value`
 * treatment of an absent key when AllowExtra is true). */
static int
JsonParseKnownStringObject(struct json_cursor *Cursor,
                           struct json_known_field *Fields, size_t FieldCount,
                           int AllowExtra, int Depth)
{
    char c;
    size_t i;

    JsonSkipWhitespace(Cursor);
    if (!JsonConsume(Cursor, '{'))
        return 0;
    JsonSkipWhitespace(Cursor);
    if (JsonPeek(Cursor, &c) && c == '}') {
        Cursor->pos++;
    } else {
        for (;;) {
            char key[64];
            int matched = 0;

            JsonSkipWhitespace(Cursor);
            if (!JsonParseString(Cursor, key, sizeof(key)))
                return 0;
            JsonSkipWhitespace(Cursor);
            if (!JsonConsume(Cursor, ':'))
                return 0;
            JsonSkipWhitespace(Cursor);
            for (i = 0; i < FieldCount; i++) {
                if (strcmp(Fields[i].key, key) == 0) {
                    if (!JsonParseString(Cursor, Fields[i].out,
                                         Fields[i].out_size))
                        return 0;
                    Fields[i].seen = 1;
                    matched = 1;
                    break;
                }
            }
            if (!matched) {
                if (!AllowExtra)
                    return 0;
                if (!JsonSkipValue(Cursor, Depth + 1))
                    return 0;
            }
            JsonSkipWhitespace(Cursor);
            if (JsonConsume(Cursor, ','))
                continue;
            if (JsonConsume(Cursor, '}'))
                break;
            return 0;
        }
    }
    for (i = 0; i < FieldCount; i++) {
        if (!Fields[i].seen)
            return 0;
    }
    return 1;
}

static const char *const kManifestRoleNames[APPLE_BCM_WIFI_MANIFEST_ROLE_COUNT] = {
    "wifi_firmware",
    "wifi_nvram",
    "wifi_clm",
    "wifi_txcap",
    "wifi_calibration_msf",
    "wifi_signature",
    "bluetooth_firmware",
    "bluetooth_ptb",
    "bluetooth_taurus_bf_calibration",
    "bluetooth_taurus_calibration",
};

static void
ManifestSetError(char *Error, size_t ErrorSize, const char *Message)
{
    size_t length;

    if (Error == NULL || ErrorSize == 0)
        return;
    length = strlen(Message);
    if (length >= ErrorSize)
        length = ErrorSize - 1;
    memcpy(Error, Message, length);
    Error[length] = '\0';
}

static int
ParseManifestFilesArray(struct json_cursor *Cursor,
                        struct apple_bcm_wifi_manifest *Out, char *Error,
                        size_t ErrorSize)
{
    char c;

    JsonSkipWhitespace(Cursor);
    if (!JsonConsume(Cursor, '[')) {
        ManifestSetError(Error, ErrorSize, "files must be an array");
        return 0;
    }
    JsonSkipWhitespace(Cursor);
    if (JsonPeek(Cursor, &c) && c == ']') {
        Cursor->pos++;
        return 1;
    }
    for (;;) {
        char role_name[64] = {0};
        char path[APPLE_BCM_WIFI_MANIFEST_MAX_PATH] = {0};
        char source_name[APPLE_BCM_WIFI_MANIFEST_MAX_NAME] = {0};
        char sha256_hex[APPLE_BCM_WIFI_MANIFEST_SHA256_HEX] = {0};
        int have_role = 0, have_path = 0, have_source = 0, have_sha = 0;
        int role_index = -1;
        size_t r;

        JsonSkipWhitespace(Cursor);
        if (!JsonConsume(Cursor, '{')) {
            ManifestSetError(Error, ErrorSize, "file entry is not an object");
            return 0;
        }
        JsonSkipWhitespace(Cursor);
        if (!(JsonPeek(Cursor, &c) && c == '}')) {
            for (;;) {
                char key[32];

                JsonSkipWhitespace(Cursor);
                if (!JsonParseString(Cursor, key, sizeof(key))) {
                    ManifestSetError(Error, ErrorSize,
                                     "file entry key is not a string");
                    return 0;
                }
                JsonSkipWhitespace(Cursor);
                if (!JsonConsume(Cursor, ':')) {
                    ManifestSetError(Error, ErrorSize, "expected ':'");
                    return 0;
                }
                JsonSkipWhitespace(Cursor);
                if (strcmp(key, "role") == 0) {
                    if (!JsonParseString(Cursor, role_name, sizeof(role_name)))
                        return 0;
                    have_role = 1;
                } else if (strcmp(key, "path") == 0) {
                    if (!JsonParseString(Cursor, path, sizeof(path)))
                        return 0;
                    have_path = 1;
                } else if (strcmp(key, "source_name") == 0) {
                    if (!JsonParseString(Cursor, source_name,
                                         sizeof(source_name)))
                        return 0;
                    have_source = 1;
                } else if (strcmp(key, "sha256") == 0) {
                    if (!JsonParseString(Cursor, sha256_hex,
                                         sizeof(sha256_hex)))
                        return 0;
                    have_sha = 1;
                } else {
                    if (!JsonSkipValue(Cursor, 2))
                        return 0;
                }
                JsonSkipWhitespace(Cursor);
                if (JsonConsume(Cursor, ','))
                    continue;
                if (JsonConsume(Cursor, '}'))
                    break;
                ManifestSetError(Error, ErrorSize, "malformed file entry");
                return 0;
            }
        } else {
            Cursor->pos++;
        }
        if (!have_role || !have_path || !have_source || !have_sha) {
            ManifestSetError(Error, ErrorSize,
                             "each file entry must contain a string role");
            return 0;
        }
        for (r = 0; r < APPLE_BCM_WIFI_MANIFEST_ROLE_COUNT; r++) {
            if (strcmp(kManifestRoleNames[r], role_name) == 0) {
                role_index = (int)r;
                break;
            }
        }
        if (role_index < 0) {
            ManifestSetError(Error, ErrorSize, "unknown role");
            return 0;
        }
        if (Out->files[role_index].present) {
            ManifestSetError(Error, ErrorSize, "duplicate role");
            return 0;
        }
        if (strlen(sha256_hex) != 64) {
            ManifestSetError(Error, ErrorSize,
                             "sha256 must be a 64-digit hex digest");
            return 0;
        }
        {
            size_t k;
            for (k = 0; k < 64; k++) {
                uint8_t nibble;
                if (!HexNibble(sha256_hex[k], &nibble)) {
                    ManifestSetError(Error, ErrorSize,
                                     "sha256 must be a 64-digit hex digest");
                    return 0;
                }
            }
        }
        Out->files[role_index].present = 1;
        memcpy(Out->files[role_index].path, path, strlen(path) + 1);
        memcpy(Out->files[role_index].source_name, source_name,
              strlen(source_name) + 1);
        memcpy(Out->files[role_index].sha256_hex, sha256_hex,
              strlen(sha256_hex) + 1);

        JsonSkipWhitespace(Cursor);
        if (JsonConsume(Cursor, ','))
            continue;
        if (JsonConsume(Cursor, ']'))
            break;
        ManifestSetError(Error, ErrorSize, "malformed files array");
        return 0;
    }
    return 1;
}

static int
IsAllAlphaNumeric(const char *Text)
{
    if (Text == NULL || Text[0] == '\0')
        return 0;
    for (; *Text != '\0'; Text++) {
        char c = *Text;
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z')))
            return 0;
    }
    return 1;
}

static int
IsRevisionPattern(const char *Text)
{
    return Text != NULL && strlen(Text) == 2 &&
           ((Text[0] >= 'A' && Text[0] <= 'Z') ||
            (Text[0] >= 'a' && Text[0] <= 'z')) &&
           Text[1] >= '0' && Text[1] <= '9';
}

static int
IsVersionPattern(const char *Text)
{
    const char *dot;
    const char *p;

    if (Text == NULL)
        return 0;
    dot = strchr(Text, '.');
    if (dot == NULL || dot == Text)
        return 0;
    for (p = Text; p < dot; p++) {
        if (*p < '0' || *p > '9')
            return 0;
    }
    if (*(dot + 1) == '\0')
        return 0;
    for (p = dot + 1; *p != '\0'; p++) {
        if (*p < '0' || *p > '9')
            return 0;
    }
    return 1;
}

static void
ToUpperAscii(const char *In, char *Out, size_t OutSize)
{
    size_t i;
    size_t length = strlen(In);

    if (length >= OutSize)
        length = OutSize - 1;
    for (i = 0; i < length; i++) {
        char c = In[i];
        Out[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    }
    Out[length] = '\0';
}

static int
CaseInsensitiveEqualN(const char *A, const char *B, size_t Length)
{
    size_t i;
    for (i = 0; i < Length; i++) {
        char ca = A[i];
        char cb = B[i];
        if (ca >= 'a' && ca <= 'z')
            ca = (char)(ca - 'a' + 'A');
        if (cb >= 'a' && cb <= 'z')
            cb = (char)(cb - 'a' + 'A');
        if (ca != cb)
            return 0;
    }
    return 1;
}

static int
UpperSubstringContains(const char *Haystack, const char *NeedleUpper)
{
    size_t haystack_len = strlen(Haystack);
    size_t needle_len = strlen(NeedleUpper);
    size_t i;

    if (needle_len == 0 || needle_len > haystack_len)
        return 0;
    for (i = 0; i + needle_len <= haystack_len; i++) {
        if (CaseInsensitiveEqualN(Haystack + i, NeedleUpper, needle_len))
            return 1;
    }
    return 0;
}

struct manifest_platform {
    const char *target;
    const char *compatible;
    const char *board_type;
    const char *board_token;
    const char *board_token_upper;
    const char *board_file_prefix;
    const char *pci_wifi;
    const char *pci_bluetooth;
    const char *chip;
};

static const struct manifest_platform kManifestPlatforms[] = {
    /* M1 (BCM4378 / 14e4:4425) */
    {"J313", "apple,j313", "apple,shikoku", "shikoku", "SHIKOKU",
     "shikoku-X3", "14e4:4425", "14e4:5f69", "BCM4378"},
    {"J293", "apple,j293", "apple,honshu", "honshu", "HONSHU",
     "honshu", "14e4:4425", "14e4:5f69", "BCM4378"},
    /* M2 13" MBP (BCM4378 / 14e4:4425) */
    {"J493", "apple,j493", "apple,kyushu", "kyushu", "KYUSHU",
     "kyushu", "14e4:4425", "14e4:5f69", "BCM4378"},
    /* M1 Pro/Max & M2 Air (BCM4387 / 14e4:4433) */
    {"J314s", "apple,j314s", "apple,maldives", "maldives", "MALDIVES",
     "maldives", "14e4:4433", "14e4:5f71", "BCM4387"},
    {"J314c", "apple,j314c", "apple,maldives", "maldives", "MALDIVES",
     "maldives", "14e4:4433", "14e4:5f71", "BCM4387"},
    {"J316s", "apple,j316s", "apple,madagascar", "madagascar", "MADAGASCAR",
     "madagascar", "14e4:4433", "14e4:5f71", "BCM4387"},
    {"J316c", "apple,j316c", "apple,madagascar", "madagascar", "MADAGASCAR",
     "madagascar", "14e4:4433", "14e4:5f71", "BCM4387"},
    {"J413", "apple,j413", "apple,hokkaido", "hokkaido", "HOKKAIDO",
     "hokkaido", "14e4:4433", "14e4:5f71", "BCM4387"},
    {"J415", "apple,j415", "apple,snake", "snake", "SNAKE",
     "snake", "14e4:4433", "14e4:5f71", "BCM4387"},
    /* M2 Pro/Max (BCM4388 / 14e4:4434) */
    {"J414s", "apple,j414s", "apple,tokara", "tokara", "TOKARA", "tokara",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J414c", "apple,j414c", "apple,tokara", "tokara", "TOKARA", "tokara",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J416s", "apple,j416s", "apple,amami", "amami", "AMAMI", "amami",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J416c", "apple,j416c", "apple,amami", "amami", "AMAMI", "amami",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    /* M3 Air / Base MBP / Pro / Max (BCM4388 / 14e4:4434) */
    {"J504", "apple,j504", "apple,tresco", "tresco", "TRESCO", "tresco",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J613", "apple,j613", "apple,dnieper", "dnieper", "DNIEPER", "dnieper",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J615", "apple,j615", "apple,tuzla", "tuzla", "TUZLA", "tuzla",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J514s", "apple,j514s", "apple,texa", "texa", "TEXA", "texa",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J514c", "apple,j514c", "apple,texa", "texa", "TEXA", "texa",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J514m", "apple,j514m", "apple,texa", "texa", "TEXA", "texa",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J516s", "apple,j516s", "apple,jura", "jura", "JURA", "jura",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J516c", "apple,j516c", "apple,jura", "jura", "JURA", "jura",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J516m", "apple,j516m", "apple,jura", "jura", "JURA", "jura",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    /* M4 Air / Base MBP / Pro / Max (BCM4388 / 14e4:4434) */
    {"J713", "apple,j713", "apple,garden", "garden", "GARDEN", "garden",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J715", "apple,j715", "apple,kos", "kos", "KOS", "kos",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J604", "apple,j604", "apple,guam", "guam", "GUAM", "guam",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J614s", "apple,j614s", "apple,mriya", "mriya", "MRIYA", "mriya",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J614c", "apple,j614c", "apple,mriya", "mriya", "MRIYA", "mriya",
     "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J616s", "apple,j616s", "apple,hostomel", "hostomel", "HOSTOMEL",
     "hostomel", "14e4:4434", "14e4:5f72", "BCM4388"},
    {"J616c", "apple,j616c", "apple,hostomel", "hostomel", "HOSTOMEL",
     "hostomel", "14e4:4434", "14e4:5f72", "BCM4388"},
    /* M5 Base MBP 14" (BCM4388 / 14e4:4434) */
    {"J704", "apple,j704", "apple,linosa", "linosa", "LINOSA", "linosa",
     "14e4:4434", "14e4:5f72", "BCM4388"},
};

struct manifest_dynamic_platform {
    struct manifest_platform platform;
    char board_token[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char board_token_upper[APPLE_BCM_WIFI_MANIFEST_FIELD];
};

static const struct manifest_platform *
ManifestPlatformFor(const struct apple_bcm_wifi_manifest *Manifest)
{
    size_t i;

    if (Manifest == NULL)
        return NULL;
    for (i = 0; i < sizeof(kManifestPlatforms) / sizeof(kManifestPlatforms[0]);
         i++) {
        const struct manifest_platform *platform = &kManifestPlatforms[i];

        if (strcmp(Manifest->machine_target, platform->target) == 0 &&
            strcmp(Manifest->machine_compatible, platform->compatible) == 0 &&
            strcmp(Manifest->machine_board_type, platform->board_type) == 0)
            return platform;
    }
    return NULL;
}

static const struct manifest_platform *
ManifestPlatformResolve(
    const struct apple_bcm_wifi_manifest *Manifest,
    const struct apple_bcm_wifi_adt_identity *LiveMachine,
    struct manifest_dynamic_platform *DynStorage)
{
    const struct manifest_platform *known;

    if (Manifest == NULL)
        return NULL;

    known = ManifestPlatformFor(Manifest);
    if (LiveMachine != NULL && DynStorage != NULL &&
        LiveMachine->target[0] != '\0' &&
        LiveMachine->compatible[0] != '\0' &&
        LiveMachine->board_type[0] != '\0' &&
        strlen(Manifest->machine_target) == strlen(LiveMachine->target) &&
        CaseInsensitiveEqualN(Manifest->machine_target, LiveMachine->target,
                              strlen(LiveMachine->target)) &&
        strcmp(Manifest->machine_compatible, LiveMachine->compatible) == 0 &&
        strcmp(Manifest->machine_board_type, LiveMachine->board_type) == 0) {
        const char *token;
        size_t token_len;
        const char *pci_wifi = NULL;
        const char *pci_bt = NULL;
        const char *chip = NULL;

        /* Prefer known entry when present so board-specific file prefixes
         * (e.g. shikoku-X3 on J313) are preserved verbatim. */
        if (known != NULL)
            return known;

        if (strncmp(LiveMachine->board_type, "apple,", 6u) != 0)
            return NULL;
        token = LiveMachine->board_type + 6u;
        token_len = strlen(token);
        if (token_len == 0 || token_len >= sizeof(DynStorage->board_token))
            return NULL;
        if (strcmp(Manifest->pci_chip, "BCM4378") == 0) {
            pci_wifi = "14e4:4425";
            pci_bt = "14e4:5f69";
            chip = "BCM4378";
        } else if (strcmp(Manifest->pci_chip, "BCM4387") == 0) {
            pci_wifi = "14e4:4433";
            pci_bt = "14e4:5f71";
            chip = "BCM4387";
        } else if (strcmp(Manifest->pci_chip, "BCM4388") == 0) {
            pci_wifi = "14e4:4434";
            pci_bt = "14e4:5f72";
            chip = "BCM4388";
        } else {
            return NULL;
        }

        memcpy(DynStorage->board_token, token, token_len + 1u);
        ToUpperAscii(token, DynStorage->board_token_upper,
                     sizeof(DynStorage->board_token_upper));
        DynStorage->platform.target = Manifest->machine_target;
        DynStorage->platform.compatible = Manifest->machine_compatible;
        DynStorage->platform.board_type = Manifest->machine_board_type;
        DynStorage->platform.board_token = DynStorage->board_token;
        DynStorage->platform.board_token_upper = DynStorage->board_token_upper;
        DynStorage->platform.board_file_prefix = DynStorage->board_token;
        DynStorage->platform.pci_wifi = pci_wifi;
        DynStorage->platform.pci_bluetooth = pci_bt;
        DynStorage->platform.chip = chip;
        return &DynStorage->platform;
    }

    return known;
}

static int
SourceNameIsBoardFile(const char *SourceName, const char *Board,
                      const char *Extension)
{
    size_t board_len = strlen(Board);
    size_t extension_len = strlen(Extension);

    return strlen(SourceName) == board_len + 1u + extension_len &&
           strncmp(SourceName, Board, board_len) == 0 &&
           SourceName[board_len] == '.' &&
           strcmp(SourceName + board_len + 1u, Extension) == 0;
}

/* "P-<board>[-ANTENNA]_M-MODULE_V-VENDOR__m-VERSION.txt", per
 * WIFI_NVRAM_SOURCE in tools/validate-apple-bcm-wireless-firmware.py. */
static int
ValidateWifiNvramSourceName(const char *SourceName,
                            const struct apple_bcm_wifi_manifest *Manifest,
                            const struct manifest_platform *Platform,
                            char *Error, size_t ErrorSize)
{
    const struct manifest_platform *platform =
        Platform != NULL ? Platform : ManifestPlatformFor(Manifest);
    const char *p = SourceName;
    const char *board;
    size_t board_len;
    const char *module_start;
    const char *vendor_start;
    const char *version_start;
    const char *dot;
    size_t module_len, vendor_len, version_len;
    char antenna[APPLE_BCM_WIFI_MANIFEST_FIELD];
    size_t antenna_len = 0;

    if (platform == NULL) {
        ManifestSetError(Error, ErrorSize,
                         "wifi_nvram source has no board identity");
        return 0;
    }
    board = platform->board_token;
    board_len = strlen(board);
    if (strncmp(p, "P-", 2u) != 0 || strncmp(p + 2, board, board_len) != 0) {
        ManifestSetError(Error, ErrorSize,
                         "wifi_nvram.source_name is not a board-matched Apple "
                         "NVRAM name");
        return 0;
    }
    p += 2u + board_len;
    if (*p == '-') {
        const char *antenna_start = p + 1;
        const char *scan = antenna_start;
        while (*scan != '\0' && *scan != '_')
            scan++;
        antenna_len = (size_t)(scan - antenna_start);
        if (antenna_len == 0 || antenna_len >= sizeof(antenna)) {
            ManifestSetError(Error, ErrorSize,
                             "wifi_nvram.source_name antenna suffix is "
                             "malformed");
            return 0;
        }
        memcpy(antenna, antenna_start, antenna_len);
        antenna[antenna_len] = '\0';
        p = scan;
    }
    if (strncmp(p, "_M-", 3) != 0) {
        ManifestSetError(Error, ErrorSize,
                         "wifi_nvram.source_name is not a board-matched "
                         "Apple NVRAM name");
        return 0;
    }
    p += 3;
    module_start = p;
    while (*p != '\0' && *p != '_')
        p++;
    module_len = (size_t)(p - module_start);
    if (strncmp(p, "_V-", 3) != 0) {
        ManifestSetError(Error, ErrorSize,
                         "wifi_nvram.source_name is not a board-matched "
                         "Apple NVRAM name");
        return 0;
    }
    p += 3;
    vendor_start = p;
    while (*p != '\0' && *p != '_')
        p++;
    vendor_len = (size_t)(p - vendor_start);
    if (strncmp(p, "__m-", 4) != 0) {
        ManifestSetError(Error, ErrorSize,
                         "wifi_nvram.source_name is not a board-matched "
                         "Apple NVRAM name");
        return 0;
    }
    p += 4;
    version_start = p;
    dot = strstr(p, ".txt");
    if (dot == NULL) {
        ManifestSetError(Error, ErrorSize,
                         "wifi_nvram.source_name is not a Tokara Apple "
                         "NVRAM name");
        return 0;
    }
    version_len = (size_t)(dot - version_start);
    if (dot[4] != '\0') {
        ManifestSetError(Error, ErrorSize,
                         "wifi_nvram.source_name is not a Tokara Apple "
                         "NVRAM name");
        return 0;
    }

    if (module_len != strlen(Manifest->otp_wifi_module) ||
        strncmp(module_start, Manifest->otp_wifi_module, module_len) != 0) {
        ManifestSetError(Error, ErrorSize,
                         "wifi_nvram module does not match otp.wifi_module");
        return 0;
    }
    if (vendor_len != strlen(Manifest->otp_wifi_vendor) ||
        strncmp(vendor_start, Manifest->otp_wifi_vendor, vendor_len) != 0) {
        ManifestSetError(Error, ErrorSize,
                         "wifi_nvram vendor does not match otp.wifi_vendor");
        return 0;
    }
    if (version_len != strlen(Manifest->otp_wifi_version) ||
        strncmp(version_start, Manifest->otp_wifi_version, version_len) != 0) {
        ManifestSetError(Error, ErrorSize,
                         "wifi_nvram version does not match otp.wifi_version");
        return 0;
    }
    if (antenna_len != 0 &&
        strcmp(antenna, Manifest->otp_antenna_sku) != 0) {
        ManifestSetError(Error, ErrorSize,
                         "wifi_nvram antenna suffix does not match "
                         "otp.antenna_sku");
        return 0;
    }
    return 1;
}

/* "BCM4388{stepping}_..._Tokara_..._{VENDOR}_....{bin,ptb}", per
 * BLUETOOTH_SOURCE in tools/validate-apple-bcm-wireless-firmware.py. Only
 * the one proven OTP-vendor-to-name mapping ('u' -> "USI") is accepted;
 * anything else fails closed exactly like the Python validator. */
static int
ValidateBluetoothSourceName(const char *SourceName, const char *Suffix,
                            const struct apple_bcm_wifi_manifest *Manifest,
                            const struct manifest_platform *Platform,
                            char *Error, size_t ErrorSize)
{
    const struct manifest_platform *platform =
        Platform != NULL ? Platform : ManifestPlatformFor(Manifest);
    const char *chip;
    size_t chip_len;
    size_t length = strlen(SourceName);
    size_t suffix_len = strlen(Suffix);
    char stepping_upper[3];
    char expected_vendor_name[8];

    if (platform == NULL) {
        ManifestSetError(Error, ErrorSize,
                         "bluetooth source has no board identity");
        return 0;
    }
    chip = platform->chip;
    chip_len = strlen(chip);
    /* The Python regex (BLUETOOTH_SOURCE) is case-insensitive throughout. */
    if (length < chip_len + 3u ||
        !CaseInsensitiveEqualN(SourceName, chip, chip_len)) {
        ManifestSetError(Error, ErrorSize,
                         "bluetooth source_name is not a board-matched name");
        return 0;
    }
    if (SourceName[chip_len + 2u] != '_') {
        ManifestSetError(Error, ErrorSize,
                         "bluetooth source_name is not a board-matched name");
        return 0;
    }
    stepping_upper[0] = SourceName[chip_len];
    stepping_upper[1] = SourceName[chip_len + 1u];
    stepping_upper[2] = '\0';
    if (!IsRevisionPattern(stepping_upper)) {
        ManifestSetError(Error, ErrorSize,
                         "bluetooth source_name is not a board-matched name");
        return 0;
    }
    if (!CaseInsensitiveEqualN(stepping_upper, Manifest->otp_bluetooth_stepping,
                               2)) {
        ManifestSetError(Error, ErrorSize,
                         "bluetooth stepping does not match "
                         "otp.bluetooth_stepping");
        return 0;
    }
    {
        char board_needle[24];
        size_t board_len = strlen(platform->board_token_upper);

        if (board_len + 3u > sizeof(board_needle)) {
            ManifestSetError(Error, ErrorSize,
                             "bluetooth source_name board token is too long");
            return 0;
        }
        board_needle[0] = '_';
        memcpy(board_needle + 1, platform->board_token_upper, board_len);
        board_needle[1 + board_len] = '\0';
        if (!UpperSubstringContains(SourceName, board_needle)) {
            ManifestSetError(Error, ErrorSize,
                             "bluetooth source_name is not a board-matched "
                             "name");
            return 0;
        }
    }
    if (length < suffix_len + 1 || SourceName[length - suffix_len - 1] != '.' ||
        !CaseInsensitiveEqualN(SourceName + length - suffix_len, Suffix,
                               suffix_len)) {
        ManifestSetError(Error, ErrorSize, "bluetooth source_name suffix "
                         "does not match the expected role");
        return 0;
    }
    if (strcmp(Manifest->otp_bluetooth_vendor, "u") == 0) {
        ToUpperAscii("USI", expected_vendor_name, sizeof(expected_vendor_name));
    } else if (strcmp(Manifest->otp_bluetooth_vendor, "a") == 0) {
        ToUpperAscii("AMKOR", expected_vendor_name, sizeof(expected_vendor_name));
    } else if (strcmp(Manifest->otp_bluetooth_vendor, "m") == 0) {
        ToUpperAscii("MUR", expected_vendor_name, sizeof(expected_vendor_name));
    } else {
        ManifestSetError(Error, ErrorSize,
                         "bluetooth OTP vendor has no proven macOS-filename "
                         "mapping");
        return 0;
    }
    {
        char needle[10];
        needle[0] = '_';
        memcpy(needle + 1, expected_vendor_name, strlen(expected_vendor_name));
        needle[1 + strlen(expected_vendor_name)] = '_';
        needle[2 + strlen(expected_vendor_name)] = '\0';
        if (!UpperSubstringContains(SourceName, needle)) {
            ManifestSetError(Error, ErrorSize,
                             "bluetooth source_name vendor does not match "
                             "otp.bluetooth_vendor");
            return 0;
        }
    }
    return 1;
}

int
AppleBcmWifiManifestParseForMachine(
    const char *Json, size_t JsonLength,
    const struct apple_bcm_wifi_adt_identity *LiveMachine,
    struct apple_bcm_wifi_manifest *Out, char *Error, size_t ErrorSize)
{
    struct json_cursor cursor;
    char c;
    int have_schema_version = 0;
    int have_machine = 0, have_pci = 0, have_otp = 0;
    int have_firmware_source = 0, have_files = 0;
    size_t role;
    struct manifest_dynamic_platform dyn_platform;
    const struct manifest_platform *platform = NULL;
    char expected_family[APPLE_BCM_WIFI_MANIFEST_MAX_NAME];
    char revision_upper[APPLE_BCM_WIFI_MANIFEST_FIELD];

    if (Json == NULL || Out == NULL) {
        ManifestSetError(Error, ErrorSize, "no manifest buffer supplied");
        return 0;
    }
    memset(Out, 0, sizeof(*Out));
    cursor.data = Json;
    cursor.length = JsonLength;
    cursor.pos = 0;

    JsonSkipWhitespace(&cursor);
    if (!JsonConsume(&cursor, '{')) {
        ManifestSetError(Error, ErrorSize, "manifest root must be an object");
        return 0;
    }
    JsonSkipWhitespace(&cursor);
    if (!(JsonPeek(&cursor, &c) && c == '}')) {
        for (;;) {
            char key[32];

            JsonSkipWhitespace(&cursor);
            if (!JsonParseString(&cursor, key, sizeof(key))) {
                ManifestSetError(Error, ErrorSize, "expected a key string");
                return 0;
            }
            JsonSkipWhitespace(&cursor);
            if (!JsonConsume(&cursor, ':')) {
                ManifestSetError(Error, ErrorSize, "expected ':'");
                return 0;
            }
            JsonSkipWhitespace(&cursor);

            if (strcmp(key, "schema_version") == 0) {
                if (!JsonParseInt(&cursor, &Out->schema_version)) {
                    ManifestSetError(Error, ErrorSize,
                                     "schema_version must be an integer");
                    return 0;
                }
                have_schema_version = 1;
            } else if (strcmp(key, "machine") == 0) {
                struct json_known_field fields[3];
                fields[0].key = "target";
                fields[0].out = Out->machine_target;
                fields[0].out_size = sizeof(Out->machine_target);
                fields[0].seen = 0;
                fields[1].key = "compatible";
                fields[1].out = Out->machine_compatible;
                fields[1].out_size = sizeof(Out->machine_compatible);
                fields[1].seen = 0;
                fields[2].key = "board_type";
                fields[2].out = Out->machine_board_type;
                fields[2].out_size = sizeof(Out->machine_board_type);
                fields[2].seen = 0;
                if (!JsonParseKnownStringObject(&cursor, fields, 3, 1, 1)) {
                    ManifestSetError(Error, ErrorSize,
                                     "machine must contain target, "
                                     "compatible, board_type");
                    return 0;
                }
                have_machine = 1;
            } else if (strcmp(key, "pci") == 0) {
                struct json_known_field fields[3];
                fields[0].key = "wifi";
                fields[0].out = Out->pci_wifi;
                fields[0].out_size = sizeof(Out->pci_wifi);
                fields[0].seen = 0;
                fields[1].key = "bluetooth";
                fields[1].out = Out->pci_bluetooth;
                fields[1].out_size = sizeof(Out->pci_bluetooth);
                fields[1].seen = 0;
                fields[2].key = "chip";
                fields[2].out = Out->pci_chip;
                fields[2].out_size = sizeof(Out->pci_chip);
                fields[2].seen = 0;
                if (!JsonParseKnownStringObject(&cursor, fields, 3, 1, 1)) {
                    ManifestSetError(Error, ErrorSize,
                                     "pci must contain wifi, bluetooth, chip");
                    return 0;
                }
                have_pci = 1;
            } else if (strcmp(key, "otp") == 0) {
                struct json_known_field fields[7];
                fields[0].key = "wifi_chip_revision";
                fields[0].out = Out->otp_wifi_chip_revision;
                fields[0].out_size = sizeof(Out->otp_wifi_chip_revision);
                fields[0].seen = 0;
                fields[1].key = "wifi_module";
                fields[1].out = Out->otp_wifi_module;
                fields[1].out_size = sizeof(Out->otp_wifi_module);
                fields[1].seen = 0;
                fields[2].key = "wifi_vendor";
                fields[2].out = Out->otp_wifi_vendor;
                fields[2].out_size = sizeof(Out->otp_wifi_vendor);
                fields[2].seen = 0;
                fields[3].key = "wifi_version";
                fields[3].out = Out->otp_wifi_version;
                fields[3].out_size = sizeof(Out->otp_wifi_version);
                fields[3].seen = 0;
                fields[4].key = "antenna_sku";
                fields[4].out = Out->otp_antenna_sku;
                fields[4].out_size = sizeof(Out->otp_antenna_sku);
                fields[4].seen = 0;
                fields[5].key = "bluetooth_stepping";
                fields[5].out = Out->otp_bluetooth_stepping;
                fields[5].out_size = sizeof(Out->otp_bluetooth_stepping);
                fields[5].seen = 0;
                fields[6].key = "bluetooth_vendor";
                fields[6].out = Out->otp_bluetooth_vendor;
                fields[6].out_size = sizeof(Out->otp_bluetooth_vendor);
                fields[6].seen = 0;
                if (!JsonParseKnownStringObject(&cursor, fields, 7, 0, 1)) {
                    ManifestSetError(Error, ErrorSize,
                                     "otp must contain exactly the 7 "
                                     "required selector fields");
                    return 0;
                }
                have_otp = 1;
            } else if (strcmp(key, "firmware_source") == 0) {
                struct json_known_field fields[1];
                fields[0].key = "wifi_family";
                fields[0].out = Out->firmware_source_wifi_family;
                fields[0].out_size = sizeof(Out->firmware_source_wifi_family);
                fields[0].seen = 0;
                if (!JsonParseKnownStringObject(&cursor, fields, 1, 1, 1)) {
                    ManifestSetError(Error, ErrorSize,
                                     "firmware_source must contain "
                                     "wifi_family");
                    return 0;
                }
                have_firmware_source = 1;
            } else if (strcmp(key, "files") == 0) {
                if (!ParseManifestFilesArray(&cursor, Out, Error, ErrorSize))
                    return 0;
                have_files = 1;
            } else {
                if (!JsonSkipValue(&cursor, 1)) {
                    ManifestSetError(Error, ErrorSize,
                                     "malformed value for an unknown key");
                    return 0;
                }
            }

            JsonSkipWhitespace(&cursor);
            if (JsonConsume(&cursor, ','))
                continue;
            if (JsonConsume(&cursor, '}'))
                break;
            ManifestSetError(Error, ErrorSize, "expected ',' or '}'");
            return 0;
        }
    } else {
        cursor.pos++;
    }

    if (!have_schema_version || Out->schema_version != 2) {
        ManifestSetError(Error, ErrorSize, "schema_version must be 2");
        return 0;
    }
    if (have_machine)
        platform = ManifestPlatformResolve(Out, LiveMachine, &dyn_platform);
    if (!have_machine || platform == NULL) {
        ManifestSetError(Error, ErrorSize, "machine identity mismatch");
        return 0;
    }
    if (!have_pci || strcmp(Out->pci_wifi, platform->pci_wifi) != 0 ||
        strcmp(Out->pci_bluetooth, platform->pci_bluetooth) != 0 ||
        strcmp(Out->pci_chip, platform->chip) != 0) {
        ManifestSetError(Error, ErrorSize, "pci identity mismatch");
        return 0;
    }
    if (!have_otp) {
        ManifestSetError(Error, ErrorSize, "otp section is required");
        return 0;
    }
    if (!IsRevisionPattern(Out->otp_wifi_chip_revision) ||
        !IsAllAlphaNumeric(Out->otp_wifi_module) ||
        !IsAllAlphaNumeric(Out->otp_wifi_vendor) ||
        !IsVersionPattern(Out->otp_wifi_version) ||
        !IsAllAlphaNumeric(Out->otp_antenna_sku) ||
        !IsRevisionPattern(Out->otp_bluetooth_stepping) ||
        !IsAllAlphaNumeric(Out->otp_bluetooth_vendor)) {
        ManifestSetError(Error, ErrorSize,
                         "otp field has an invalid format");
        return 0;
    }
    if (!have_firmware_source) {
        ManifestSetError(Error, ErrorSize, "firmware_source is required");
        return 0;
    }
    ToUpperAscii(Out->otp_wifi_chip_revision, revision_upper,
                sizeof(revision_upper));
    {
        int written = 0;
        const char *prefix;
        size_t prefix_len;
        size_t revision_len;

        if (strcmp(platform->chip, "BCM4378") == 0)
            prefix = "C-4378__s-";
        else if (strcmp(platform->chip, "BCM4387") == 0)
            prefix = "C-4387__s-";
        else
            prefix = "C-4388__s-";
        prefix_len = strlen(prefix);
        revision_len = strlen(revision_upper);
        if (prefix_len + revision_len < sizeof(expected_family)) {
            memcpy(expected_family, prefix, prefix_len);
            memcpy(expected_family + prefix_len, revision_upper, revision_len);
            expected_family[prefix_len + revision_len] = '\0';
            written = 1;
        }
        if (!written || strcmp(Out->firmware_source_wifi_family,
                               expected_family) != 0) {
            ManifestSetError(Error, ErrorSize,
                             "firmware_source.wifi_family does not match "
                             "the captured chip revision");
            return 0;
        }
    }
    if (!have_files) {
        ManifestSetError(Error, ErrorSize, "files is required");
        return 0;
    }
    for (role = 0; role < APPLE_BCM_WIFI_MANIFEST_ROLE_COUNT; role++) {
        int is_bcm4378 = strcmp(Out->pci_chip, "BCM4378") == 0;
        int optional =
            APPLE_BCM_WIFI_ROLE_IS_OPTIONAL((enum apple_bcm_wifi_manifest_role)role) ||
            (is_bcm4378 &&
             (role == APPLE_BCM_WIFI_ROLE_BLUETOOTH_TAURUS_BF_CALIBRATION ||
              role == APPLE_BCM_WIFI_ROLE_BLUETOOTH_TAURUS_CALIBRATION));
        if (!optional && !Out->files[role].present) {
            ManifestSetError(Error, ErrorSize, "missing a required role");
            return 0;
        }
    }

    /* Fixed source_name roles. */
    {
        const struct {
            enum apple_bcm_wifi_manifest_role role;
            const char *extension;
        } kBoardFiles[] = {
            {APPLE_BCM_WIFI_ROLE_WIFI_FIRMWARE, "trx"},
            {APPLE_BCM_WIFI_ROLE_WIFI_CLM, "clmb"},
            {APPLE_BCM_WIFI_ROLE_WIFI_TXCAP, "txcb"},
            {APPLE_BCM_WIFI_ROLE_WIFI_SIGNATURE, "sig"},
        };
        const struct {
            enum apple_bcm_wifi_manifest_role role;
            const char *expected;
        } kFixed[] = {
            {APPLE_BCM_WIFI_ROLE_WIFI_CALIBRATION_MSF,
             "wifi-calibration-msf.bin"},
            {APPLE_BCM_WIFI_ROLE_BLUETOOTH_TAURUS_BF_CALIBRATION,
             "bluetooth-taurus-calibration-bf.bin"},
            {APPLE_BCM_WIFI_ROLE_BLUETOOTH_TAURUS_CALIBRATION,
             "bluetooth-taurus-calibration.bin"},
        };
        size_t i;
        for (i = 0; i < sizeof(kBoardFiles) / sizeof(kBoardFiles[0]); i++) {
            const struct apple_bcm_wifi_manifest_file *file =
                &Out->files[kBoardFiles[i].role];
            if (file->present &&
                !SourceNameIsBoardFile(file->source_name,
                                       platform->board_file_prefix,
                                       kBoardFiles[i].extension)) {
                ManifestSetError(Error, ErrorSize,
                                 "source_name does not match the fixed "
                                 "board filename for this role");
                return 0;
            }
        }
        for (i = 0; i < sizeof(kFixed) / sizeof(kFixed[0]); i++) {
            const struct apple_bcm_wifi_manifest_file *file =
                &Out->files[kFixed[i].role];
            if (file->present &&
                strcmp(file->source_name, kFixed[i].expected) != 0) {
                ManifestSetError(Error, ErrorSize,
                                 "source_name does not match the fixed "
                                 "filename for this role");
                return 0;
            }
        }
    }

    if (!ValidateWifiNvramSourceName(
            Out->files[APPLE_BCM_WIFI_ROLE_WIFI_NVRAM].source_name, Out,
            platform, Error, ErrorSize))
        return 0;
    if (!ValidateBluetoothSourceName(
            Out->files[APPLE_BCM_WIFI_ROLE_BLUETOOTH_FIRMWARE].source_name,
            "bin", Out, platform, Error, ErrorSize))
        return 0;
    if (!ValidateBluetoothSourceName(
            Out->files[APPLE_BCM_WIFI_ROLE_BLUETOOTH_PTB].source_name, "ptb",
            Out, platform, Error, ErrorSize))
        return 0;

    return 1;
}

int
AppleBcmWifiManifestParse(const char *Json, size_t JsonLength,
                          struct apple_bcm_wifi_manifest *Out, char *Error,
                          size_t ErrorSize)
{
    return AppleBcmWifiManifestParseForMachine(Json, JsonLength, NULL, Out,
                                               Error, ErrorSize);
}

const struct apple_bcm_wifi_manifest_file *
AppleBcmWifiManifestGetFile(const struct apple_bcm_wifi_manifest *Manifest,
                            enum apple_bcm_wifi_manifest_role Role)
{
    if (Manifest == NULL || (size_t)Role >= APPLE_BCM_WIFI_MANIFEST_ROLE_COUNT)
        return NULL;
    if (!Manifest->files[Role].present)
        return NULL;
    return &Manifest->files[Role];
}

int
AppleBcmWifiManifestVerifyRole(const struct apple_bcm_wifi_manifest_file *File,
                               const void *Data, size_t DataLength)
{
    struct apple_bcm_wifi_sha256_context context;
    uint8_t digest[32];

    if (File == NULL || !File->present || (Data == NULL && DataLength != 0))
        return 0;
    AppleBcmWifiSha256Init(&context);
    AppleBcmWifiSha256Update(&context, Data, DataLength);
    AppleBcmWifiSha256Final(&context, digest);
    return AppleBcmWifiSha256DigestMatchesHex(digest, File->sha256_hex);
}

/* ==========================================================================
 * Broadcom FIL/IOVAR command builders (cited from fwil.h/fwil.c/
 * fwil_types.h/brcmu_wifi.h -- see AppleBcmWifiCore.h for the full citation)
 * ========================================================================== */

static void
DirectCmdBuildLe32(struct apple_bcm_wifi_iovar_op *Op, uint32_t Command,
                   uint32_t Value)
{
    Op->command = Command;
    AppleBcmWriteLe32(Op->payload, Value);
    Op->payload_length = 4;
}

static void
IovarBuildLe32(struct apple_bcm_wifi_iovar_op *Op, const char *Name,
              uint32_t Value)
{
    size_t name_len = strlen(Name) + 1;

    Op->command = APPLE_BCM_WIFI_C_SET_VAR;
    memcpy(Op->payload, Name, name_len);
    AppleBcmWriteLe32(Op->payload + name_len, Value);
    Op->payload_length = (uint16_t)(name_len + 4);
}

/*
 * struct brcmf_wsec_pmk_le (fwil_types.h:795-801), CORRECTED 0.73.0.0
 * (audit W4-2) from the 132-byte mainline-2019 shape to the 262-byte shape
 * the Asahi tree actually sends:
 *
 *     +0   __le16 key_len   octets of key material, NOT the struct size
 *     +2   __le16 flags     0 = raw PMK; BRCMF_WSEC_PASSPHRASE = passphrase
 *     +4   u8     key[256]  BRCMF_WSEC_MAX_SAE_PASSWORD_LEN
 *     +260 __le16 opt_len   0 -- no optional TLVs
 *     262 total, and brcmf_set_wsec() sends sizeof(pmk), the whole 262
 *     (cfg80211.c:1369-1377), never a truncation to key_len.
 *
 * A 132-byte body against firmware expecting 262 meant flags and the key
 * tail were read from whatever followed the buffer -- an association that
 * fails with a correct-looking PMK, which is the audit's W4-2.
 */
_Static_assert(APPLE_BCM_WIFI_WSEC_PMK_LE_SIZE ==
                   2u + 2u + APPLE_BCM_WIFI_SAE_PASSWORD_MAX_LEN + 2u,
               "brcmf_wsec_pmk_le is key_len + flags + key[256] + opt_len");

/*
 * The "cur_etheraddr" iovar as a raw 6-byte blob write: the NUL-terminated
 * iovar name followed by the 6 MAC octets, sent with APPLE_BCM_WIFI_C_SET_VAR.
 * A MAC is a byte blob, NOT a 32-bit scalar -- IovarBuildLe32 would byte-swap
 * and truncate it -- so this is a distinct generic-byte-payload builder. It
 * mirrors the read path in AppleBcmWifiEvtCreateAdapter (which GETs the same
 * iovar into 6 bytes); the readback after this SET compares byte-for-byte.
 */
void
BuildSetMacAddressOp(struct apple_bcm_wifi_iovar_op *Op, const uint8_t mac[6])
{
    static const char kCurEtherAddr[] = "cur_etheraddr";
    size_t name_len = sizeof(kCurEtherAddr); /* includes NUL */

    Op->command = APPLE_BCM_WIFI_C_SET_VAR;
    memcpy(Op->payload, kCurEtherAddr, name_len);
    memcpy(Op->payload + name_len, mac, 6);
    Op->payload_length = (uint16_t)(name_len + 6);
}

static int
BuildSetPmkOp(struct apple_bcm_wifi_iovar_op *Op, const uint8_t *Key,
              size_t KeyLength, uint16_t Flags)
{
    if (KeyLength > APPLE_BCM_WIFI_SAE_PASSWORD_MAX_LEN)
        return 0;
    memset(Op->payload, 0, APPLE_BCM_WIFI_WSEC_PMK_LE_SIZE);
    AppleBcmWriteLe16(Op->payload + 0, (uint16_t)KeyLength);
    AppleBcmWriteLe16(Op->payload + 2, Flags);
    memcpy(Op->payload + 4, Key, KeyLength);
    /* +260 opt_len stays 0. */
    Op->command = APPLE_BCM_WIFI_C_SET_WSEC_PMK;
    Op->payload_length = APPLE_BCM_WIFI_WSEC_PMK_LE_SIZE;
    return 1;
}

/* struct brcmf_wsec_sae_pwd_le { __le16 key_len; u8 key[256]; } == 258
 * bytes (fwil_types.h:809-812), iovar "sae_password" -- the CYW vendor
 * delivery only (cyw/core.c:27-51). The wcc/Apple path never sends this
 * iovar; it uses BuildSetPmkOp with BRCMF_WSEC_PASSPHRASE instead
 * (wcc/core.c:16-21). Was 130 bytes (key[128]) until 0.73.0.0. */
_Static_assert(APPLE_BCM_WIFI_SAE_PWD_LE_SIZE ==
                   2u + APPLE_BCM_WIFI_SAE_PASSWORD_MAX_LEN,
               "brcmf_wsec_sae_pwd_le is key_len + key[256]");

static int
BuildSaePasswordOp(struct apple_bcm_wifi_iovar_op *Op, const uint8_t *Psk,
                   size_t PskLength)
{
    static const char kName[] = "sae_password";
    size_t name_len = sizeof(kName); /* includes NUL */

    if (PskLength > APPLE_BCM_WIFI_SAE_PASSWORD_MAX_LEN)
        return 0;
    memcpy(Op->payload, kName, name_len);
    memset(Op->payload + name_len, 0, APPLE_BCM_WIFI_SAE_PWD_LE_SIZE);
    AppleBcmWriteLe16(Op->payload + name_len, (uint16_t)PskLength);
    memcpy(Op->payload + name_len + 2, Psk, PskLength);
    Op->command = APPLE_BCM_WIFI_C_SET_VAR;
    Op->payload_length = (uint16_t)(name_len + APPLE_BCM_WIFI_SAE_PWD_LE_SIZE);
    return 1;
}

/*
 * The "wpaie" iovar: the association security IE (RSNE or WPA vendor IE),
 * verbatim including its 2-byte TLV header, exactly as
 * brcmf_cfg80211_connect() forwards it (cfg80211.c:2199-2217). A NULL/zero
 * IE is the CLEAR form -- brcmfmac issues that both for an IE-less connect
 * and to scrub the user-space RSNE before an SAE-offload join
 * (cfg80211.c:2302). Clearing matters here for the same reason sup_wpa=0
 * does: the firmware session outlives one association, and a stale RSNE
 * from a previous connect would be replayed into the next assoc request.
 */
static int
BuildWpaIeOp(struct apple_bcm_wifi_iovar_op *Op, const uint8_t *Ie,
             size_t IeLength)
{
    static const char kName[] = "wpaie";
    size_t name_len = sizeof(kName); /* includes NUL */

    /* A TLV cannot exceed 2 + 255, and anything larger would not be the
     * verbatim element the AP will compare against. */
    if (IeLength > 257u)
        return 0;
    if (Ie == NULL && IeLength != 0u)
        return 0;
    memcpy(Op->payload, kName, name_len);
    if (IeLength != 0u)
        memcpy(Op->payload + name_len, Ie, IeLength);
    Op->command = APPLE_BCM_WIFI_C_SET_VAR;
    Op->payload_length = (uint16_t)(name_len + IeLength);
    return 1;
}

/*
 * Derives the "mfp" value from an RSNE, mirroring brcmf_set_key_mgmt()'s
 * quick parse (cfg80211.c:1965-1992): skip version + group cipher, skip the
 * counted pairwise and AKM suite lists, then read the RSN capabilities and
 * map MFPR (bit 6) -> REQUIRED, MFPC (bit 7) -> CAPABLE, neither -> NONE.
 *
 * Ie points at the TLV START (id, len, body), IeLength covers it all.
 * Returns -1 when the element is not an RSNE or ends before the RSN
 * capabilities -- the reference's every goto skip_mfp_config, i.e. "emit no
 * mfp op", NOT an error.
 */
static int
DeriveMfpFromRsnIe(const uint8_t *Ie, size_t IeLength)
{
    size_t offset;
    uint16_t count;
    uint16_t rsn_cap;

    if (Ie == NULL || IeLength < 2u)
        return -1;
    if (Ie[0] != 48u /* WLAN_EID_RSN */)
        return -1;
    if ((size_t)Ie[1] + 2u > IeLength)
        return -1;
    IeLength = (size_t)Ie[1] + 2u; /* trust the element's own length */

    /* TLV_HDR_LEN + WPA_IE_VERSION_LEN + WPA_IE_MIN_OUI_LEN
     * (cfg80211.c:1973): header, version, group cipher suite. */
    offset = 2u + 2u + 4u;

    /* Pairwise cipher suite count + suites (cfg80211.c:1974-1978). */
    if (offset + 2u > IeLength)
        return -1;
    count = (uint16_t)((uint16_t)Ie[offset] |
                       (uint16_t)((uint16_t)Ie[offset + 1u] << 8));
    offset += 2u;
    if ((size_t)count > (IeLength - offset) / 4u)
        return -1;
    offset += (size_t)count * 4u;

    /* AKM suite count + suites (cfg80211.c:1979-1983). */
    if (offset + 2u > IeLength)
        return -1;
    count = (uint16_t)((uint16_t)Ie[offset] |
                       (uint16_t)((uint16_t)Ie[offset + 1u] << 8));
    offset += 2u;
    if ((size_t)count > (IeLength - offset) / 4u)
        return -1;
    offset += (size_t)count * 4u;

    /* RSN capabilities (cfg80211.c:1984-1992). */
    if (offset + 2u > IeLength)
        return -1;
    rsn_cap = (uint16_t)((uint16_t)Ie[offset] |
                         (uint16_t)((uint16_t)Ie[offset + 1u] << 8));
    if ((rsn_cap & 0x0040u) != 0u) /* RSN_CAP_MFPR_MASK, BIT(6) */
        return (int)APPLE_BCM_WIFI_MFP_REQUIRED;
    if ((rsn_cap & 0x0080u) != 0u) /* RSN_CAP_MFPC_MASK, BIT(7) */
        return (int)APPLE_BCM_WIFI_MFP_CAPABLE;
    return (int)APPLE_BCM_WIFI_MFP_NONE;
}

int
AppleBcmWifiDeriveMfpFromIe(const uint8_t *Ie, size_t IeLength)
{
    return DeriveMfpFromRsnIe(Ie, IeLength);
}

/*
 * Extracts the RSNE's group management cipher suite -- the 4-byte selector
 * after the (optional) PMKID list, e.g. 00-0F-AC:6 for BIP-CMAC-128 --
 * exactly the walk brcmf_set_key_mgmt() performs once mfp is known
 * (cfg80211.c:2011-2022): skip RSN_CAP_LEN, read the PMKID count, skip
 * count * 16, and take the next 4 bytes IF they carry the 802.11 RSN OUI
 * (00-0F-AC). The reference then hands those verbatim bytes to firmware as
 * the "bip" iovar (brcmf_fil_bsscfg_data_set(ifp, "bip", group_mgmt_cs, 4)),
 * which is how the chip learns WHICH BIP flavor protects broadcast
 * management frames. Returns 1 and fills OutSuite, or 0 when the element
 * ends first or the OUI is foreign (both of which the reference treats as
 * "no bip write", not an error).
 */
static int
DeriveBipSuiteFromRsnIe(const uint8_t *Ie, size_t IeLength,
                        uint8_t OutSuite[4])
{
    size_t offset;
    uint16_t count;

    if (Ie == NULL || IeLength < 2u || Ie[0] != 48u /* WLAN_EID_RSN */)
        return 0;
    if ((size_t)Ie[1] + 2u > IeLength)
        return 0;
    IeLength = (size_t)Ie[1] + 2u;

    /* Header + version + group cipher, then the two counted suite lists --
     * the same offsets DeriveMfpFromRsnIe() above just validated. */
    offset = 2u + 2u + 4u;
    if (offset + 2u > IeLength)
        return 0;
    count = (uint16_t)((uint16_t)Ie[offset] |
                       (uint16_t)((uint16_t)Ie[offset + 1u] << 8));
    offset += 2u;
    if ((size_t)count > (IeLength - offset) / 4u)
        return 0;
    offset += (size_t)count * 4u;
    if (offset + 2u > IeLength)
        return 0;
    count = (uint16_t)((uint16_t)Ie[offset] |
                       (uint16_t)((uint16_t)Ie[offset + 1u] << 8));
    offset += 2u;
    if ((size_t)count > (IeLength - offset) / 4u)
        return 0;
    offset += (size_t)count * 4u;

    /* RSN capabilities (RSN_CAP_LEN, cfg80211.c:2011). */
    if (offset + 2u > IeLength)
        return 0;
    offset += 2u;

    /* PMKID count + PMKIDs (RSN_PMKID_COUNT_LEN + count * WLAN_PMKID_LEN,
     * cfg80211.c:2012-2014). */
    if (IeLength - offset < 2u)
        return 0;
    count = (uint16_t)((uint16_t)Ie[offset] |
                       (uint16_t)((uint16_t)Ie[offset + 1u] << 8));
    offset += 2u;
    if ((size_t)count > (IeLength - offset) / 16u)
        return 0;
    offset += (size_t)count * 16u;

    /* Group management cipher suite (WPA_IE_MIN_OUI_LEN,
     * cfg80211.c:2015-2021): 00-0F-AC (RSN_OUI) or nothing. */
    if (IeLength - offset < 4u)
        return 0;
    if (Ie[offset] != 0x00u || Ie[offset + 1u] != 0x0fu ||
        Ie[offset + 2u] != 0xacu)
        return 0;
    memcpy(OutSuite, Ie + offset, 4u);
    return 1;
}

/*
 * The join scan+assoc halves shared by the ext-join iovar and the SET_SSID
 * fallback. Every offset is against fwil_types.h:
 *
 *     ssid_le  (fwil_types.h:393-397):  __le32 SSID_len; u8 SSID[32]  -> 36
 *     scan_le  (fwil_types.h:688-703):  u8 scan_type; u8 PAD[3];
 *              __le32 nprobes/active_time/passive_time/home_time      -> 20
 *     assoc_le    (fwil_types.h:590-605): u8 bssid[6]; __le16 bssid_cnt;
 *              __le32 chanspec_num; __le16 chanspec_list[]         -> 12+2n
 *     assoc_v1_le (fwil_types.h:607-624): __le16 version; __le16 flags;
 *              then the assoc_le fields                            -> 16+2n
 *
 * (The 0.32.0.0 correction -- the 3-byte scan PAD and the 2-byte bssid_cnt
 * that were once omitted, shifting every later field -- is preserved
 * verbatim in these writers and pinned by TestExtendedJoinLayout().)
 */

static size_t
JoinWriteSsidLe(uint8_t *Body, const uint8_t *Ssid, size_t SsidLength)
{
    AppleBcmWriteLe32(Body, (uint32_t)SsidLength);
    memcpy(Body + 4, Ssid, SsidLength);
    return 36u;
}

static size_t
JoinWriteScanLe(uint8_t *Body)
{
    /* brcmf_joinscan_set_common_v0v1_params() with no channel hint
     * (join_param.c:118-135): scan_type 0, every time and probe count -1.
     * The same scan_le shape serves v0 and v1 ext-join alike. */
    Body[0] = 0;                                 /* scan_type */
    /* Body[1..3]: PAD[3], already zero.                      */
    AppleBcmWriteLe32(Body + 4, 0xffffffffu);    /* nprobes      */
    AppleBcmWriteLe32(Body + 8, 0xffffffffu);    /* active_time  */
    AppleBcmWriteLe32(Body + 12, 0xffffffffu);   /* passive_time */
    AppleBcmWriteLe32(Body + 16, 0xffffffffu);   /* home_time    */
    return 20u;
}

static void
JoinWriteBssid(uint8_t *Out, const uint8_t Bssid[6], int HaveBssid)
{
    if (HaveBssid)
        memcpy(Out, Bssid, 6);
    else
        /* brcmf_joinscan_set_bssid() (join_param.c:34-41) uses the BROADCAST
         * address for "any BSS", not zeros. A zero BSSID is a real address as
         * far as the matcher is concerned. */
        memset(Out, 0xff, 6);
}

/*
 * The extended join, iovar "join" (bsscfgidx 0 -> plain iovar, fwil.c:259),
 * in the NEGOTIATED version (audit W4-1):
 *
 *   v0: brcmf_ext_join_params_le (fwil_types.h:721-726)
 *       ssid_le @0, scan_le @36, assoc_le @56; 70 bytes with the one
 *       zeroed chanspec_list slot this driver has always emitted.
 *   v1: brcmf_ext_join_params_v1_le (fwil_types.h:728-735)
 *       __le16 version = 1 @0, u16 pad @2, ssid_le @4, scan_le @40,
 *       assoc_v1_le @60 with its OWN version = 1 and flags = 0 -- both
 *       version fields are written, exactly as
 *       brcmf_get_struct_for_connect_v1() does (join_param.c:186-218);
 *       78 bytes with the trailing slot.
 *
 * Which one the firmware wants is decided by the "join_ver" iovar (its
 * major, directly) or failing that "wlc_ver" (major >= 17 and the
 * enumerated 14.2/14.4/16.1+ branches are v1), feature.c:363-392. Sending
 * v0 to a v1 firmware is version-rejected -- which is why the caller must
 * negotiate rather than assume, and why the SET_SSID fallback below exists.
 */
static int
BuildJoinOp(struct apple_bcm_wifi_iovar_op *Op, const uint8_t *Ssid,
            size_t SsidLength, const uint8_t Bssid[6], int HaveBssid,
            uint8_t JoinVersion)
{
    static const char kName[] = "join";
    size_t name_len = sizeof(kName);
    uint8_t body[APPLE_BCM_WIFI_EXT_JOIN_V1_BODY_BYTES];
    size_t body_len;
    size_t offset = 0;

    if (SsidLength > APPLE_BCM_WIFI_SSID_MAX_LEN)
        return 0;
    memset(body, 0, sizeof(body));

    if (JoinVersion == 0u) {
        body_len = APPLE_BCM_WIFI_EXT_JOIN_V0_BODY_BYTES;
    } else if (JoinVersion == 1u) {
        body_len = APPLE_BCM_WIFI_EXT_JOIN_V1_BODY_BYTES;
        AppleBcmWriteLe16(body + 0, 1u); /* version */
        /* +2 u16 pad stays 0 */
        offset = 4u;
    } else {
        /* An unnegotiated or future version is refused, not guessed at. */
        return 0;
    }

    offset += JoinWriteSsidLe(body + offset, Ssid, SsidLength);
    offset += JoinWriteScanLe(body + offset);

    if (JoinVersion == 1u) {
        AppleBcmWriteLe16(body + offset, 1u); /* assoc version */
        offset += 2;
        AppleBcmWriteLe16(body + offset, 0u); /* assoc flags */
        offset += 2;
    }
    JoinWriteBssid(body + offset, Bssid, HaveBssid);
    offset += 6;
    AppleBcmWriteLe16(body + offset, 0); /* bssid_cnt: 0 = single bssid */
    offset += 2;
    AppleBcmWriteLe32(body + offset, 0); /* chanspec_num: 0 = all channels */
    offset += 4;
    AppleBcmWriteLe16(body + offset, 0); /* chanspec_list[0], unused */
    offset += 2;

    if (offset != body_len)
        return 0;

    Op->command = APPLE_BCM_WIFI_C_SET_VAR;
    memcpy(Op->payload, kName, name_len);
    memcpy(Op->payload + name_len, body, body_len);
    Op->payload_length = (uint16_t)(name_len + body_len);
    return 1;
}

/* Layout arithmetic pinned so an edit to either constant fails the build:
 * v0 = 36 + 20 + 12 + one 2-byte chanspec slot; v1 adds the 4-byte
 * version+pad prologue and the 4-byte assoc version+flags. */
_Static_assert(APPLE_BCM_WIFI_EXT_JOIN_V0_BODY_BYTES ==
                   36u + 20u + 12u + 2u,
               "ext join v0 body arithmetic changed");
_Static_assert(APPLE_BCM_WIFI_EXT_JOIN_V1_BODY_BYTES ==
                   4u + 36u + 20u + 16u + 2u,
               "ext join v1 body arithmetic changed");
_Static_assert(APPLE_BCM_WIFI_JOIN_FALLBACK_V0_BYTES == 36u + 12u,
               "join fallback v0 arithmetic changed");
_Static_assert(APPLE_BCM_WIFI_JOIN_FALLBACK_V1_BYTES == 36u + 16u,
               "join fallback v1 arithmetic changed");

int
AppleBcmWifiBuildJoinFallbackOp(const uint8_t *Ssid, size_t SsidLength,
                                const uint8_t Bssid[6], int HaveBssid,
                                uint8_t JoinVersion,
                                struct apple_bcm_wifi_iovar_op *Op)
{
    /*
     * brcmf_join_params{_v1} (fwil_types.h:673-682): the ext-join minus its
     * scan_le, sent as the direct BRCMF_C_SET_SSID command when the "join"
     * iovar is rejected (cfg80211.c:2341-2356). With chanspec_num == 0
     * there is no trailing chanspec slot -- matching the reference's
     * struct_size(join_params, params_le.chanspec_list, chanspec_num)
     * arithmetic (join_param.c:224-232), NOT the ext-join's always-one-slot
     * convention.
     *
     * (join_param.c's v1 extractor memcpy()s only the v0-sized 12-byte
     * assoc prefix into the v1 output struct, leaving the v1 struct's OWN
     * chanspec_num zero -- a reference quirk that is byte-identical to
     * writing the fields properly when chanspec_num is 0, which is the only
     * case this builder emits.)
     */
    uint8_t body[APPLE_BCM_WIFI_JOIN_FALLBACK_V1_BYTES];
    size_t body_len;
    size_t offset;

    if (Op == NULL || Ssid == NULL || SsidLength == 0 ||
        SsidLength > APPLE_BCM_WIFI_SSID_MAX_LEN)
        return 0;
    memset(body, 0, sizeof(body));

    offset = JoinWriteSsidLe(body, Ssid, SsidLength);
    if (JoinVersion == 0u) {
        body_len = APPLE_BCM_WIFI_JOIN_FALLBACK_V0_BYTES;
    } else if (JoinVersion == 1u) {
        body_len = APPLE_BCM_WIFI_JOIN_FALLBACK_V1_BYTES;
        AppleBcmWriteLe16(body + offset, 1u); /* assoc version */
        offset += 2;
        AppleBcmWriteLe16(body + offset, 0u); /* assoc flags */
        offset += 2;
    } else {
        return 0;
    }
    JoinWriteBssid(body + offset, Bssid, HaveBssid);
    offset += 6;
    /* bssid_cnt and chanspec_num stay 0: single BSSID, all channels. */
    offset += 2u + 4u;
    if (offset != body_len)
        return 0;

    Op->command = APPLE_BCM_WIFI_C_SET_SSID;
    memset(Op->payload, 0, sizeof(Op->payload));
    memcpy(Op->payload, body, body_len);
    Op->payload_length = (uint16_t)body_len;
    return 1;
}

size_t
AppleBcmWifiBuildConnectSequenceEx(
    const uint8_t *Ssid, size_t SsidLength, const uint8_t Bssid[6],
    int HaveBssid, enum apple_bcm_wifi_security Security,
    const uint8_t *Psk, size_t PskLength,
    const struct apple_bcm_wifi_connect_options *Options,
    struct apple_bcm_wifi_iovar_op *Ops, size_t MaxOps)
{
    static const struct apple_bcm_wifi_connect_options kDefaults = {
        0u, (uint8_t)APPLE_BCM_WIFI_FW_VENDOR_WCC, 0u, NULL, 0u, 0u, {0u, 0u, 0u, 0u},
    };
    size_t n = 0;
    uint32_t wsec;
    uint32_t wpa_auth;
    uint32_t auth;

    if (Options == NULL)
        Options = &kDefaults;

    if (Ssid == NULL || SsidLength == 0 ||
        SsidLength > APPLE_BCM_WIFI_SSID_MAX_LEN || Ops == NULL || MaxOps < 8)
        return 0;
    if (Options->join_version > 1u)
        return 0;
    if (Options->vendor != (uint8_t)APPLE_BCM_WIFI_FW_VENDOR_WCC &&
        Options->vendor != (uint8_t)APPLE_BCM_WIFI_FW_VENDOR_CYW)
        return 0;
    if (Options->ie == NULL && Options->ie_length != 0u)
        return 0;
    if (Options->mfp_hint > (uint8_t)APPLE_BCM_WIFI_MFP_REQUIRED)
        return 0;

    switch (Security) {
    case APPLE_BCM_WIFI_SECURITY_OPEN:
        wsec = 0;
        wpa_auth = APPLE_BCM_WIFI_WPA_AUTH_DISABLED;
        auth = APPLE_BCM_WIFI_AUTH_OPEN_SYSTEM;
        break;
    case APPLE_BCM_WIFI_SECURITY_WPA2_PSK:
        if (Psk == NULL || PskLength == 0 ||
            PskLength > APPLE_BCM_WIFI_PSK_MAX_LEN)
            return 0;
        wsec = APPLE_BCM_WIFI_WSEC_AES_ENABLED;
        wpa_auth = APPLE_BCM_WIFI_WPA2_AUTH_PSK;
        auth = APPLE_BCM_WIFI_AUTH_OPEN_SYSTEM;
        break;
    case APPLE_BCM_WIFI_SECURITY_WPA3_SAE:
        if (Psk == NULL || PskLength == 0 ||
            PskLength > APPLE_BCM_WIFI_SAE_PASSWORD_MAX_LEN)
            return 0;
        wsec = APPLE_BCM_WIFI_WSEC_AES_ENABLED;
        wpa_auth = APPLE_BCM_WIFI_WPA3_AUTH_SAE_PSK;
        /* "auth" = 3 for SAE (brcmf_set_auth_type, cfg80211.c:1641-1644;
         * audit W4-2). 0 here left firmware doing open-system 802.11 auth,
         * and an SAE AP refuses that before the commit exchange starts. */
        auth = APPLE_BCM_WIFI_AUTH_SAE;
        break;
    case APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST:
        /*
         * The host supplicant owns the passphrase. Being GIVEN one here is a
         * caller bug, not something to quietly ignore: it would mean the WDI
         * layer had extracted key material from a connect request that
         * structurally cannot carry any.
         */
        if (Psk != NULL || PskLength != 0)
            return 0;
        wsec = APPLE_BCM_WIFI_WSEC_AES_ENABLED;
        wpa_auth = APPLE_BCM_WIFI_WPA2_AUTH_PSK;
        auth = APPLE_BCM_WIFI_AUTH_OPEN_SYSTEM;
        break;
    case APPLE_BCM_WIFI_SECURITY_WPA2_ENTERPRISE_HOST:
        if (Psk != NULL || PskLength != 0)
            return 0;
        wsec = APPLE_BCM_WIFI_WSEC_AES_ENABLED;
        wpa_auth = APPLE_BCM_WIFI_WPA2_AUTH_UNSPECIFIED;
        auth = APPLE_BCM_WIFI_AUTH_OPEN_SYSTEM;
        break;
    case APPLE_BCM_WIFI_SECURITY_WPA2_ENTERPRISE_SHA256_HOST:
        if (Psk != NULL || PskLength != 0)
            return 0;
        wsec = APPLE_BCM_WIFI_WSEC_AES_ENABLED;
        wpa_auth = APPLE_BCM_WIFI_WPA2_AUTH_1X_SHA256;
        auth = APPLE_BCM_WIFI_AUTH_OPEN_SYSTEM;
        break;
    default:
        return 0;
    }

    /*
     * "wpaie" first, exactly where brcmf_cfg80211_connect() issues it
     * (cfg80211.c:2199-2217, before any of the mode commands): the caller's
     * RSNE/WPA IE verbatim, or the CLEAR form when there is none -- a stale
     * RSNE from a previous association in this firmware session would
     * otherwise ride along into the next assoc request. The one exception
     * is IE-less SAE, whose own branch below already ends with the clear
     * (cfg80211.c:2302); emitting it here too would say the same thing to
     * the firmware twice.
     */
    if (Options->ie_length != 0u ||
        Security != APPLE_BCM_WIFI_SECURITY_WPA3_SAE) {
        if (n >= MaxOps ||
            !BuildWpaIeOp(&Ops[n], Options->ie, Options->ie_length))
            return 0;
        n++;
    }

    if (MaxOps - n < 4u)
        return 0;
    DirectCmdBuildLe32(&Ops[n], APPLE_BCM_WIFI_C_SET_INFRA, 1);
    n++;
    /* Open-system 802.11 authentication for everything EXCEPT SAE: WPA2
     * authenticates via the 4-way handshake, not the legacy shared-key
     * mechanism, but SAE is a real 802.11 authentication algorithm and
     * firmware must be told (value 3, cfg80211.c:1641-1644). */
    DirectCmdBuildLe32(&Ops[n], APPLE_BCM_WIFI_C_SET_AUTH, auth);
    n++;
    DirectCmdBuildLe32(&Ops[n], APPLE_BCM_WIFI_C_SET_WSEC, wsec);
    n++;

    /*
     * "mfp", derived from the RSNE's RSN-capability bits exactly as
     * brcmf_set_key_mgmt() derives it (cfg80211.c:1965-2010; audit W4-5) --
     * and in the same position: after wsec, BEFORE the final wpa_auth
     * write. Only an RSNE can carry the bits; a WPA1 vendor IE or a
     * too-short RSNE yields no op, which is the reference's own
     * skip_mfp_config. Without this an MFP-REQUIRED AP (every WPA3-only
     * network) rejects the association with reason ROBUST_MGMT_POLICY.
     *
     * The OS override (0.99.0.0): a nonzero mfp_hint means the host stack
     * asked for 802.11w on this connection out-of-band
     * (WDI_CONNECTION_SETTINGS.MFPEnabled), so the value is raised to at
     * least CAPABLE -- and the op is emitted even when the IE walk alone
     * would have been silent. REQUIRED is never lowered.
     *
     * "bip" follows mfp when mfp is on and the RSNE names a 00-0F-AC group
     * management cipher suite, byte-for-byte the reference's
     * brcmf_fil_bsscfg_data_set(ifp, "bip", group_mgmt_cs, 4)
     * (cfg80211.c:2011-2022): 802.11w protects broadcast deauth/disassoc
     * with an IGTK, and without this write the chip does not know which
     * BIP flavor (CMAC-128 for suite 6) the IGTK delivered later through
     * wsec_key index 4/5 belongs to.
     */
    {
        int mfp = -1;

        if (Options->ie_length != 0u)
            mfp = DeriveMfpFromRsnIe(Options->ie, Options->ie_length);
        if (Options->mfp_hint != 0u && mfp < (int)Options->mfp_hint)
            mfp = (int)Options->mfp_hint;

        if (mfp >= 0) {
            if (n >= MaxOps)
                return 0;
            IovarBuildLe32(&Ops[n], "mfp", (uint32_t)mfp);
            n++;
        }
        if (mfp > (int)APPLE_BCM_WIFI_MFP_NONE) {
            uint8_t suite[4];
            int haveSuite = 0;

            if (Options->ie_length != 0u &&
                DeriveBipSuiteFromRsnIe(Options->ie, Options->ie_length,
                                        suite)) {
                haveSuite = 1;
            } else if (Options->have_bip_suite != 0u) {
                memcpy(suite, Options->bip_suite, sizeof(suite));
                haveSuite = 1;
            }

            if (haveSuite) {
                static const char kBipName[] = "bip";

                if (n >= MaxOps)
                    return 0;
                memcpy(Ops[n].payload, kBipName, sizeof(kBipName));
                memcpy(Ops[n].payload + sizeof(kBipName), suite,
                       sizeof(suite));
                Ops[n].command = APPLE_BCM_WIFI_C_SET_VAR;
                Ops[n].payload_length =
                    (uint16_t)(sizeof(kBipName) + sizeof(suite));
                n++;
            }
        }
    }

    if (n >= MaxOps)
        return 0;
    IovarBuildLe32(&Ops[n], "wpa_auth", wpa_auth);
    n++;

    if (Security == APPLE_BCM_WIFI_SECURITY_WPA2_PSK) {
        if (MaxOps - n < 2u)
            return 0;
        IovarBuildLe32(&Ops[n], "sup_wpa", 1);
        n++;
        /* flags 0: raw PMK material for the firmware supplicant
         * (brcmf_set_pmk, cfg80211.c:1387-1390). */
        if (!BuildSetPmkOp(&Ops[n], Psk, PskLength, 0))
            return 0;
        n++;
    } else if (APPLE_BCM_WIFI_SECURITY_IS_HOST_RSN((uint8_t)Security)) {
        /*
         * sup_wpa = 0, and this IS brcmfmac's own behaviour rather than a
         * divergence.
         *
         * CORRECTED 2026-08-05, from the reference source rather than from
         * memory: cfg80211.c:2270-2293 writes this iovar in BOTH directions.
         * The `if (profile->use_fwsup != BRCMF_PROFILE_FWSUP_NONE)` arm writes
         * 1; the else arm at cfg80211.c:2293 writes 0. brcmf_set_key_mgmt()
         * resets use_fwsup to BRCMF_PROFILE_FWSUP_NONE unconditionally at
         * cfg80211.c:1827, and for plain WPA2-PSK with no PSK handed down by
         * the host it stays NONE -- so upstream running a host supplicant
         * takes the else arm and writes exactly this.
         *
         * An earlier revision of this comment claimed brcmfmac "never writes
         * 0" and justified the write as defensive. That was wrong and is
         * corrected in place rather than deleted, because the reason it
         * mattered still holds independently: the firmware session outlives a
         * single association here (a device restart re-runs this path against
         * a chip still running the image a previous instance downloaded), so
         * a leftover sup_wpa=1 would leave firmware waiting for a PMK the
         * host supplicant never sends. That presents as an association which
         * completes and then passes no traffic.
         *
         * No PMK and no BRCMF_C_SET_WSEC_PMK: with a host supplicant that
         * command is never issued at all, so the passphrase never reaches the
         * chip. Windows derives the PTK/GTK and pushes them down through
         * WDI_SET_ADD_CIPHER_KEYS -> AppleBcmWifiBuildAddCipherKeyOp().
         */
        if (n >= MaxOps)
            return 0;
        IovarBuildLe32(&Ops[n], "sup_wpa", 0);
        n++;
    } else if (Security == APPLE_BCM_WIFI_SECURITY_WPA3_SAE) {
        /*
         * SAE OFFLOAD, THE WCC WAY (corrected 0.73.0.0, audit W4-2).
         *
         * Three commands, in brcmf_cfg80211_connect()'s order for the
         * FWSUP_SAE profile:
         *
         *   sup_wpa = 1     the firmware supplicant runs the SAE exchange
         *                   (cfg80211.c:2284-2289 -- FWSUP_SAE is not
         *                   FWSUP_NONE, so the enable arm is taken);
         *   "wpaie" clear   "clean up user-space RSNE" (cfg80211.c:2302):
         *                   firmware builds its own RSNE for an offloaded
         *                   SAE association;
         *   the password    by VENDOR dispatch (cfg80211.c:2308,
         *                   brcmf_fwvid_set_sae_password):
         *                     WCC -> BRCMF_C_SET_WSEC_PMK, 262-byte
         *                            brcmf_wsec_pmk_le, flags =
         *                            BRCMF_WSEC_PASSPHRASE (wcc/core.c);
         *                     CYW -> the "sae_password" iovar
         *                            (cyw/core.c).
         *
         * The pre-0.73 shape -- "sae_password" alone, no sup_wpa, no auth=3
         * -- was the cyw delivery pointed at Apple firmware: the iovar does
         * not exist there, so the password never arrived at all.
         */
        if (MaxOps - n < 3u)
            return 0;
        IovarBuildLe32(&Ops[n], "sup_wpa", 1);
        n++;
        if (!BuildWpaIeOp(&Ops[n], NULL, 0))
            return 0;
        n++;
        if (Options->vendor == (uint8_t)APPLE_BCM_WIFI_FW_VENDOR_CYW) {
            if (!BuildSaePasswordOp(&Ops[n], Psk, PskLength))
                return 0;
        } else {
            if (!BuildSetPmkOp(&Ops[n], Psk, PskLength,
                               APPLE_BCM_WIFI_WSEC_PASSPHRASE))
                return 0;
        }
        n++;
    }

    if (n >= MaxOps ||
        !BuildJoinOp(&Ops[n], Ssid, SsidLength, Bssid, HaveBssid,
                     Options->join_version))
        return 0;
    n++;

    return n;
}

size_t
AppleBcmWifiBuildConnectSequence(const uint8_t *Ssid, size_t SsidLength,
                                 const uint8_t Bssid[6], int HaveBssid,
                                 enum apple_bcm_wifi_security Security,
                                 const uint8_t *Psk, size_t PskLength,
                                 struct apple_bcm_wifi_iovar_op *Ops,
                                 size_t MaxOps)
{
    /* NULL options = join v0, vendor WCC, no RSNE -- see the WIRING FLAG in
     * AppleBcmWifiCore.h. */
    return AppleBcmWifiBuildConnectSequenceEx(Ssid, SsidLength, Bssid,
                                              HaveBssid, Security, Psk,
                                              PskLength, NULL, Ops, MaxOps);
}

void
AppleBcmWifiBuildDisconnectOpEx(struct apple_bcm_wifi_iovar_op *Op,
                                const uint8_t Bssid[6], uint16_t ReasonCode)
{
    /* struct brcmf_scb_val_le { __le32 val; u8 ea[6]; } plus the 2-byte
     * tail pad its 4-byte alignment demands -- brcmf_cfg80211_disconnect()
     * sends sizeof(scbval) == 12 (cfg80211.c:2386-2390). Restored 0.73.0.0
     * (audit W4-6). */
    memset(Op->payload, 0, APPLE_BCM_WIFI_SCB_VAL_LE_SIZE);
    AppleBcmWriteLe32(Op->payload + 0, (uint32_t)ReasonCode);
    if (Bssid != NULL)
        memcpy(Op->payload + 4, Bssid, 6);
    Op->command = APPLE_BCM_WIFI_C_DISASSOC;
    Op->payload_length = APPLE_BCM_WIFI_SCB_VAL_LE_SIZE;
}

void
AppleBcmWifiBuildDisconnectOp(struct apple_bcm_wifi_iovar_op *Op)
{
    AppleBcmWifiBuildDisconnectOpEx(Op, NULL,
                                    APPLE_BCM_WIFI_REASON_DEAUTH_LEAVING);
}

/* ==========================================================================
 * Firmware event parsing (cited from fweh.h; see AppleBcmWifiCore.h)
 * ========================================================================== */

int
AppleBcmWifiParseEvent(const uint8_t *Buffer, size_t Length,
                       struct apple_bcm_wifi_event *Out)
{
    if (Buffer == NULL || Out == NULL || Length < 72)
        return 0;
    /* EtherType 0x886C (ETH_P_LINK_CTL) at eth.h_proto, bytes 12..13,
     * big-endian like every Ethernet type field. The reference refuses any
     * frame without it BEFORE looking at the OUI (brcmf_fweh_process_skb,
     * fweh.h:373-375) -- an ordinary data frame that strays into the event
     * path must not be parsed as an event just because bytes 19..21 of its
     * payload happen to spell an OUI. Added 0.73.0.0 (audit W4-6). */
    if (AppleBcmReadBe16(Buffer + 12) != APPLE_BCM_WIFI_ETHER_TYPE_BRCM)
        return 0;
    /* Broadcom OUI 00:10:18 at brcm_ethhdr.oui (offset 19..21). */
    if (Buffer[19] != 0x00u || Buffer[20] != 0x10u || Buffer[21] != 0x18u)
        return 0;
    /* usr_subtype == BCMILCP_BCM_SUBTYPE_EVENT (1), big-endian at 22..23. */
    if (AppleBcmReadBe16(Buffer + 22) != 1u)
        return 0;

    memset(Out, 0, sizeof(*Out));
    Out->version = AppleBcmReadBe16(Buffer + 24);
    Out->flags = AppleBcmReadBe16(Buffer + 26);
    Out->event_code = AppleBcmReadBe32(Buffer + 28);
    Out->status = AppleBcmReadBe32(Buffer + 32);
    Out->reason = AppleBcmReadBe32(Buffer + 36);
    Out->auth_type = (int32_t)AppleBcmReadBe32(Buffer + 40);
    Out->data_length = AppleBcmReadBe32(Buffer + 44);
    memcpy(Out->address, Buffer + 48, 6);
    Out->interface_index = Buffer[70];
    Out->bss_config_index = Buffer[71];
    if ((uint64_t)Out->data_length > (uint64_t)(Length - 72))
        return 0;
    /* Only publish the payload pointer once data_length has been proven to fit
     * inside Buffer, so a consumer can trust the pair without re-checking. */
    Out->data = (Out->data_length != 0) ? (Buffer + 72) : NULL;
    return 1;
}

/* ==========================================================================
 * Completion-ring drain arbitration (see AppleBcmWifiCore.h for why this
 * replaced the InterruptSeen gate)
 * ========================================================================== */

int
AppleBcmWifiPollShouldDrain(int RingsLive, int FirmwareMayPost, int TokenTaken)
{
    if (!RingsLive || !FirmwareMayPost)
        return 0;
    return TokenTaken ? 1 : 0;
}

int
AppleBcmWifiSizingQuirkPrecondition(int Bar0Mapped, uint32_t Bar0Length,
                                    uint32_t RequiredLength,
                                    uint32_t CommandStatus,
                                    int ApertureAnswered)
{
    if (!Bar0Mapped)
        return APPLE_BCM_WIFI_SIZING_QUIRK_BAR0_UNMAPPED;
    if (Bar0Length < RequiredLength)
        return APPLE_BCM_WIFI_SIZING_QUIRK_BAR0_TOO_SHORT;
    if (CommandStatus == 0xffffffffu)
        return APPLE_BCM_WIFI_SIZING_QUIRK_CONFIG_ALL_ONES;
    /* PCI COMMAND bit 1 == Memory Space Enable. */
    if ((CommandStatus & 0x2u) == 0u)
        return APPLE_BCM_WIFI_SIZING_QUIRK_MEMORY_DECODE_OFF;
    if (!ApertureAnswered)
        return APPLE_BCM_WIFI_SIZING_QUIRK_APERTURE_SILENT;
    return APPLE_BCM_WIFI_SIZING_QUIRK_OK;
}

/* ==========================================================================
 * Cipher key programming (see AppleBcmWifiCore.h for the wire layout and the
 * pairwise/group conventions this encodes)
 * ========================================================================== */

int
AppleBcmWifiBuildAddCipherKeyOp(uint32_t KeyIndex, const uint8_t *KeyData,
                                size_t KeyLength, uint32_t Algo,
                                enum apple_bcm_wifi_key_kind Kind,
                                const uint8_t PeerMac[6], const uint8_t *Rsc,
                                size_t RscLength,
                                struct apple_bcm_wifi_iovar_op *Op)
{
    static const char name[] = "wsec_key";
    const size_t name_len = sizeof(name); /* includes the NUL */
    uint8_t *key;
    uint32_t flags = 0;

    if (Op == NULL || KeyData == NULL || KeyLength == 0 ||
        KeyLength > APPLE_BCM_WIFI_MAX_KEY_LEN ||
        KeyIndex >= APPLE_BCM_WIFI_MAX_DEFAULT_KEYS)
        return 0;
    if (Rsc != NULL && RscLength != 6u)
        return 0;
    switch (Algo) {
    case APPLE_BCM_WIFI_CRYPTO_ALGO_WEP1:
    case APPLE_BCM_WIFI_CRYPTO_ALGO_TKIP:
    case APPLE_BCM_WIFI_CRYPTO_ALGO_WEP128:
    case APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM:
        break;
    default:
        /* CRYPTO_ALGO_OFF is a deletion, not an installation, and every other
         * value is one this driver has not proven it can drive. Refuse rather
         * than pass an unknown algorithm through to firmware. */
        return 0;
    }

    if (Kind == APPLE_BCM_WIFI_KEY_PAIRWISE) {
        int all_zero = 1;
        size_t i;

        if (PeerMac == NULL)
            return 0;
        for (i = 0; i < 6u; i++) {
            if (PeerMac[i] != 0) {
                all_zero = 0;
                break;
            }
        }
        /* An all-zero or multicast peer address on a pairwise key produces a
         * key firmware accepts and never matches a frame against. Both are
         * refusals, not silent corrections. */
        if (all_zero || (PeerMac[0] & 0x01u) != 0)
            return 0;
    } else if (Kind != APPLE_BCM_WIFI_KEY_GROUP) {
        return 0;
    }

    if (name_len + APPLE_BCM_WIFI_WSEC_KEY_LE_SIZE >
        APPLE_BCM_WIFI_IOVAR_MAX_PAYLOAD)
        return 0;

    memset(Op->payload, 0, sizeof(Op->payload));
    memcpy(Op->payload, name, name_len);
    key = Op->payload + name_len;

    AppleBcmWriteLe32(key + 0, KeyIndex);
    AppleBcmWriteLe32(key + 4, (uint32_t)KeyLength);
    memcpy(key + 8, KeyData, KeyLength);
    AppleBcmWriteLe32(key + 112, Algo);
    /* cfg80211.c:2599-2600: only a NON-ext (group/default) key is primary. */
    if (Kind == APPLE_BCM_WIFI_KEY_GROUP)
        flags = APPLE_BCM_WIFI_PRIMARY_KEY;
    AppleBcmWriteLe32(key + 116, flags);

    if (Rsc != NULL) {
        /* cfg80211.c:2603-2613, byte order preserved exactly. */
        uint32_t hi = ((uint32_t)Rsc[5] << 24) | ((uint32_t)Rsc[4] << 16) |
                      ((uint32_t)Rsc[3] << 8) | (uint32_t)Rsc[2];
        uint16_t lo = (uint16_t)(((uint16_t)Rsc[1] << 8) | (uint16_t)Rsc[0]);

        AppleBcmWriteLe32(key + 132, 1u); /* iv_initialized */
        AppleBcmWriteLe32(key + 140, hi);
        AppleBcmWriteLe16(key + 144, lo);
    }

    if (Kind == APPLE_BCM_WIFI_KEY_PAIRWISE)
        memcpy(key + 156, PeerMac, 6u);

    Op->command = APPLE_BCM_WIFI_C_SET_VAR;
    Op->payload_length =
        (uint16_t)(name_len + APPLE_BCM_WIFI_WSEC_KEY_LE_SIZE);
    return 1;
}

int
AppleBcmWifiBuildDeleteCipherKeyOp(uint32_t KeyIndex,
                                   enum apple_bcm_wifi_key_kind Kind,
                                   const uint8_t PeerMac[6],
                                   struct apple_bcm_wifi_iovar_op *Op)
{
    static const char name[] = "wsec_key";
    const size_t name_len = sizeof(name); /* includes the NUL */
    uint8_t *key;

    if (Op == NULL || KeyIndex >= APPLE_BCM_WIFI_MAX_DEFAULT_KEYS)
        return 0;
    if (Kind == APPLE_BCM_WIFI_KEY_PAIRWISE) {
        int all_zero = 1;
        size_t i;

        if (PeerMac == NULL)
            return 0;
        for (i = 0; i < 6u; i++) {
            if (PeerMac[i] != 0) {
                all_zero = 0;
                break;
            }
        }
        if (all_zero || (PeerMac[0] & 0x01u) != 0)
            return 0;
    } else if (Kind != APPLE_BCM_WIFI_KEY_GROUP) {
        return 0;
    }

    if (name_len + APPLE_BCM_WIFI_WSEC_KEY_LE_SIZE >
        APPLE_BCM_WIFI_IOVAR_MAX_PAYLOAD)
        return 0;

    memset(Op->payload, 0, sizeof(Op->payload));
    memcpy(Op->payload, name, name_len);
    key = Op->payload + name_len;

    AppleBcmWriteLe32(key + 0, KeyIndex);
    AppleBcmWriteLe32(key + 4, 0u); /* len = 0 deletes the slot */
    AppleBcmWriteLe32(key + 112, APPLE_BCM_WIFI_CRYPTO_ALGO_OFF);
    AppleBcmWriteLe32(key + 116, 0u);
    if (Kind == APPLE_BCM_WIFI_KEY_PAIRWISE)
        memcpy(key + 156, PeerMac, 6u);

    Op->command = APPLE_BCM_WIFI_C_SET_VAR;
    Op->payload_length =
        (uint16_t)(name_len + APPLE_BCM_WIFI_WSEC_KEY_LE_SIZE);
    return 1;
}

/* ==========================================================================
 * Chanspec decoding (see AppleBcmWifiCore.h: there are TWO encodings and the
 * WL_CHANSPEC_* block in brcmu_wifi.h mixes them)
 * ========================================================================== */

int
AppleBcmWifiDecodeChanspec(uint16_t Chanspec, uint32_t IoType,
                           struct apple_bcm_wifi_chanspec *Out)
{
    if (Out == NULL)
        return 0;
    memset(Out, 0, sizeof(*Out));
    Out->raw = Chanspec;
    Out->channel = (uint8_t)(Chanspec & APPLE_BCM_WIFI_CHANSPEC_CHAN_MASK);
    if (Out->channel == 0)
        return 0;
    /* 0 means "BRCMF_C_GET_VERSION has never been read", which is not a
     * default to fall back from: the two encodings disagree about the same
     * bit patterns, so guessing would publish confidently wrong widths. */
    if (IoType == 0)
        return 0;

    if (IoType == APPLE_BCM_WIFI_D11N_IOTYPE) {
        switch (Chanspec & APPLE_BCM_WIFI_CHSPEC_D11N_BND_MASK) {
        case APPLE_BCM_WIFI_CHSPEC_D11N_BND_2G:
            Out->band = (uint8_t)APPLE_BCM_WIFI_BAND_2GHZ;
            break;
        case APPLE_BCM_WIFI_CHSPEC_D11N_BND_5G:
            Out->band = (uint8_t)APPLE_BCM_WIFI_BAND_5GHZ;
            break;
        default:
            /* D11N has no 6 GHz and no other assigned band value. */
            return 0;
        }
        switch (Chanspec & APPLE_BCM_WIFI_CHSPEC_D11N_BW_MASK) {
        case APPLE_BCM_WIFI_CHSPEC_D11N_BW_10:
            Out->width_mhz = 10u;
            break;
        case APPLE_BCM_WIFI_CHSPEC_D11N_BW_20:
            Out->width_mhz = 20u;
            break;
        case APPLE_BCM_WIFI_CHSPEC_D11N_BW_40:
            Out->width_mhz = 40u;
            break;
        default:
            Out->width_mhz = 0u;
            break;
        }
        return 1;
    }

    /* D11AC, which is brcmu_d11_attach()'s else-branch and what an 802.11ax
     * part such as the BCM4388 is expected to report. */
    switch (Chanspec & APPLE_BCM_WIFI_CHSPEC_D11AC_BND_MASK) {
    case APPLE_BCM_WIFI_CHSPEC_D11AC_BND_2G:
        Out->band = (uint8_t)APPLE_BCM_WIFI_BAND_2GHZ;
        break;
    case APPLE_BCM_WIFI_CHSPEC_D11AC_BND_5G:
        Out->band = (uint8_t)APPLE_BCM_WIFI_BAND_5GHZ;
        break;
    case APPLE_BCM_WIFI_CHSPEC_D11AC_BND_6G:
        Out->band = (uint8_t)APPLE_BCM_WIFI_BAND_6GHZ;
        break;
    default:
        /* 0x8000 is BND_4G, which this driver has no band for. */
        return 0;
    }
    switch (Chanspec & APPLE_BCM_WIFI_CHSPEC_D11AC_BW_MASK) {
    case APPLE_BCM_WIFI_CHSPEC_D11AC_BW_10:
        Out->width_mhz = 10u;
        break;
    case APPLE_BCM_WIFI_CHSPEC_D11AC_BW_20:
        Out->width_mhz = 20u;
        break;
    case APPLE_BCM_WIFI_CHSPEC_D11AC_BW_40:
        Out->width_mhz = 40u;
        break;
    case APPLE_BCM_WIFI_CHSPEC_D11AC_BW_80:
        Out->width_mhz = 80u;
        break;
    case APPLE_BCM_WIFI_CHSPEC_D11AC_BW_160:
        Out->width_mhz = 160u;
        break;
    default:
        /* BW_320 (0x0000) is indistinguishable from "no bits set", and
         * 80+80 (0x3000) is not a single contiguous width. Neither can be
         * published. */
        Out->width_mhz = 0u;
        break;
    }
    return 1;
}

size_t
AppleBcmWifiParseChanspecList(const uint8_t *Buffer, size_t Length,
                              uint32_t IoType,
                              struct apple_bcm_wifi_chanspec *Out,
                              size_t MaxOut)
{
    uint32_t count;
    size_t written = 0;
    size_t i;

    if (Buffer == NULL || Out == NULL || MaxOut == 0 || Length < 4u ||
        IoType == 0)
        return 0;
    count = (uint32_t)Buffer[0] | ((uint32_t)Buffer[1] << 8) |
            ((uint32_t)Buffer[2] << 16) | ((uint32_t)Buffer[3] << 24);
    if (count == 0)
        return 0;
    /* The reply must actually contain the entries it claims. A count larger
     * than the buffer is a malformed reply, not a truncated one to salvage.
     *
     * FOUR bytes per entry, not two (corrected 0.74.0.0). The wire struct is
     * brcmf_chanspec_list { __le32 count; __le32 element[]; }
     * (fwil_types.h:933-936) and the reference reads each chanspec as the
     * LOW 16 BITS of a 32-bit element:
     *     ch.chspec = (u16)le32_to_cpu(list->element[i]);
     * (brcmf_construct_chaninfo, cfg80211.c:7029). The previous le16 parse
     * here would have decoded a REAL firmware reply as chanspecs
     * interleaved with their own zero high halves -- every other "entry"
     * a zero channel -- while looking like working code against the le16
     * fixtures its tests supplied. */
    if ((uint64_t)count * 4u > (uint64_t)(Length - 4u))
        return 0;

    for (i = 0; i < (size_t)count && written < MaxOut; i++) {
        uint16_t raw = (uint16_t)((uint16_t)Buffer[4 + i * 4] |
                                  ((uint16_t)Buffer[5 + i * 4] << 8));

        /* Undecodable entries are skipped, not published, and do not abort
         * the rest of the list: firmware may report a chanspec shape this
         * driver has no name for, and dropping one entry is correct where
         * inventing one is not. */
        if (AppleBcmWifiDecodeChanspec(raw, IoType, &Out[written]))
            written++;
    }
    return written;
}

/* ==========================================================================
 * Firmware event mask (see AppleBcmWifiCore.h for why PSK_SUP is excluded)
 * ========================================================================== */

/* 27 == DIV_ROUND_UP(BRCMF_WCC_E_LAST, 8): the wcc (Apple) vendor branch
 * declares 213 event codes (wcc/core.c:14) and fweh.c:358 sizes the mask
 * from that count. */
_Static_assert(APPLE_BCM_WIFI_EVENT_MASK_BYTES == (213u + 7u) / 8u,
               "event mask no longer sized for the wcc event count");

/*
 * Writes the 27-byte enabled-event bit array into Mask (which must already
 * be zero). One place, two iovar framings ("event_msgs" and
 * "event_msgs_ext") -- the bits must never diverge between them.
 */
static int
AppleBcmWifiFillEventMask(uint8_t *Mask)
{
    static const uint8_t enabled[] = {
        (uint8_t)APPLE_BCM_WIFI_EVENT_SET_SSID,
        /* DEAUTH(5), ROAM(19) and MIC_ERROR(17) joined at 0.73.0.0 (audit
         * W4-4); all three have brcmfmac handlers on the connect path
         * (brcmf_notify_connect_status for the first two,
         * brcmf_notify_mic_status for the third) and firmware only emits
         * what the mask enables. */
        (uint8_t)APPLE_BCM_WIFI_EVENT_DEAUTH,
        (uint8_t)APPLE_BCM_WIFI_EVENT_DEAUTH_IND,
        (uint8_t)APPLE_BCM_WIFI_EVENT_DISASSOC_IND,
        (uint8_t)APPLE_BCM_WIFI_EVENT_LINK,
        (uint8_t)APPLE_BCM_WIFI_EVENT_MIC_ERROR,
        (uint8_t)APPLE_BCM_WIFI_EVENT_ROAM,
        (uint8_t)APPLE_BCM_WIFI_EVENT_IF,
        (uint8_t)APPLE_BCM_WIFI_EVENT_ESCAN_RESULT,
    };
    size_t i;

    for (i = 0; i < sizeof(enabled) / sizeof(enabled[0]); i++) {
        uint8_t code = enabled[i];

        /* Every code must fit the mask, or the bit would land outside it and
         * enable something else entirely. */
        if ((size_t)(code / 8u) >= APPLE_BCM_WIFI_EVENT_MASK_BYTES)
            return 0;
        Mask[code / 8u] = (uint8_t)(Mask[code / 8u] | (1u << (code % 8u)));
    }
    return 1;
}

int
AppleBcmWifiBuildEventMaskOp(struct apple_bcm_wifi_iovar_op *Op)
{
    static const char name[] = "event_msgs";
    const size_t name_len = sizeof(name); /* includes the NUL */

    if (Op == NULL)
        return 0;
    if (name_len + APPLE_BCM_WIFI_EVENT_MASK_BYTES >
        APPLE_BCM_WIFI_IOVAR_MAX_PAYLOAD)
        return 0;

    memset(Op->payload, 0, sizeof(Op->payload));
    memcpy(Op->payload, name, name_len);
    if (!AppleBcmWifiFillEventMask(Op->payload + name_len))
        return 0;

    Op->command = APPLE_BCM_WIFI_C_SET_VAR;
    Op->payload_length =
        (uint16_t)(name_len + APPLE_BCM_WIFI_EVENT_MASK_BYTES);
    return 1;
}

int
AppleBcmWifiBuildEventMaskExtOp(struct apple_bcm_wifi_iovar_op *Op)
{
    /*
     * struct brcmf_eventmsgs_ext_le (fwil_types.h:1577-1583) as
     * brcmf_fweh_activate_events() sends it (fweh.c:524-533): version 1,
     * command EVENTMSGS_SET_MASK (3), len = the mask length, maxgetsize 0
     * (it is a GET-side field; the SET path leaves the kzalloc zero), then
     * the same 27-byte mask the plain iovar carries.
     */
    static const char name[] = "event_msgs_ext";
    const size_t name_len = sizeof(name); /* includes the NUL */
    uint8_t *body;

    if (Op == NULL)
        return 0;
    if (name_len + 4u + APPLE_BCM_WIFI_EVENT_MASK_BYTES >
        APPLE_BCM_WIFI_IOVAR_MAX_PAYLOAD)
        return 0;

    memset(Op->payload, 0, sizeof(Op->payload));
    memcpy(Op->payload, name, name_len);
    body = Op->payload + name_len;
    body[0] = 1u; /* EVENTMSGS_VER, fwil_types.h:1565 */
    body[1] = 3u; /* EVENTMSGS_SET_MASK, fwil_types.h:1558-1563 */
    body[2] = (uint8_t)APPLE_BCM_WIFI_EVENT_MASK_BYTES;
    body[3] = 0u; /* maxgetsize */
    if (!AppleBcmWifiFillEventMask(body + 4))
        return 0;

    Op->command = APPLE_BCM_WIFI_C_SET_VAR;
    Op->payload_length =
        (uint16_t)(name_len + 4u + APPLE_BCM_WIFI_EVENT_MASK_BYTES);
    return 1;
}

int
AppleBcmWifiBuildCountrySetOp(struct apple_bcm_wifi_iovar_op *Op,
                              const char Alpha2[2], int32_t Rev)
{
    static const char name[] = "country";
    const size_t name_len = sizeof(name); /* 8 bytes including NUL */
    uint8_t *body;
    uint32_t rawRev;

    if (Op == NULL || Alpha2 == NULL)
        return 0;
    if (Alpha2[0] < 'A' || Alpha2[0] > 'Z' ||
        Alpha2[1] < 'A' || Alpha2[1] > 'Z')
        return 0;
    if ((Alpha2[0] == 'X' && Alpha2[1] == 'X') ||
        (Alpha2[0] == 'X' && Alpha2[1] == 'Z') ||
        (Alpha2[0] == 'Z' && Alpha2[1] == 'Z'))
        return 0;
    if (name_len + APPLE_BCM_WIFI_COUNTRY_WIRE_BYTES >
        APPLE_BCM_WIFI_IOVAR_MAX_PAYLOAD)
        return 0;

    memset(Op->payload, 0, sizeof(Op->payload));
    memcpy(Op->payload, name, name_len);
    body = Op->payload + name_len;
    body[0] = (uint8_t)Alpha2[0];
    body[1] = (uint8_t)Alpha2[1];
    rawRev = (uint32_t)Rev;
    body[4] = (uint8_t)(rawRev & 0xffu);
    body[5] = (uint8_t)((rawRev >> 8) & 0xffu);
    body[6] = (uint8_t)((rawRev >> 16) & 0xffu);
    body[7] = (uint8_t)((rawRev >> 24) & 0xffu);
    body[8] = (uint8_t)Alpha2[0];
    body[9] = (uint8_t)Alpha2[1];

    Op->command = APPLE_BCM_WIFI_C_SET_VAR;
    Op->payload_length =
        (uint16_t)(name_len + APPLE_BCM_WIFI_COUNTRY_WIRE_BYTES);
    return 1;
}

int
AppleBcmWifiParseCountryReply(const uint8_t *Buffer, size_t Length,
                              struct apple_bcm_wifi_country *Out)
{
    uint32_t rawRev;

    if (Buffer == NULL || Out == NULL ||
        Length < APPLE_BCM_WIFI_COUNTRY_WIRE_BYTES)
        return 0;

    memset(Out, 0, sizeof(*Out));
    Out->country_abbrev[0] = (char)Buffer[0];
    Out->country_abbrev[1] = (char)Buffer[1];
    Out->country_abbrev[2] = (char)Buffer[2];
    Out->country_abbrev[3] = '\0';
    rawRev = (uint32_t)Buffer[4] | ((uint32_t)Buffer[5] << 8) |
             ((uint32_t)Buffer[6] << 16) | ((uint32_t)Buffer[7] << 24);
    Out->rev = (int32_t)rawRev;
    Out->ccode[0] = (char)Buffer[8];
    Out->ccode[1] = (char)Buffer[9];
    Out->ccode[2] = (char)Buffer[10];
    Out->ccode[3] = '\0';
    return 1;
}
