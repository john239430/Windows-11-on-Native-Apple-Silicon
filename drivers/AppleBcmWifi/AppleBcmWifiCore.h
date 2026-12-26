/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_WIFI_CORE_H
#define APPLE_BCM_WIFI_CORE_H

#include <stddef.h>
#include <stdint.h>

#define APPLE_BCM_WIFI_VENDOR_ID              0x14e4u
#define APPLE_BCM4378_WIFI_DEVICE_ID           0x4425u
#define APPLE_BCM4387_WIFI_DEVICE_ID           0x4433u
#define APPLE_BCM4388_WIFI_DEVICE_ID           0x4434u

#define APPLE_BCM_WIFI_4378_RAM_BASE           0x00352000u
#define APPLE_BCM_WIFI_4387_RAM_BASE           0x00740000u
#define APPLE_BCM_WIFI_4387_RAM_SIZE           0x001f9000u
#define APPLE_BCM_WIFI_4388_RAM_BASE           0x00200000u
#define APPLE_BCM_WIFI_4388_RAM_SIZE           0x002e0000u

#define APPLE_BCM_WIFI_SYNTHETIC_BAR0_SIZE      0x00010000u
#define APPLE_BCM_WIFI_SYNTHETIC_BAR2_SIZE      0x00800000u

/*
 * Physical BAR geometry.
 *
 * MEASURED ON THE TARGET. Both BARs were sized by writing all-ones and reading
 * back the mask on the live J414s (bus1:dev0:fn0, 14e4:4434):
 *
 *   BAR0: 64 KiB, 64-bit, non-prefetchable   -- register aperture
 *   BAR2: 16 MiB, 64-bit, non-prefetchable   -- TCM
 *
 * This CORRECTS drivers/AppleBcmWifi/README.md:83, which describes
 * BAR0 as a "32 KiB register aperture" -- a value inherited from brcmfmac's
 * BRCMF_PCIE_REG_MAP_SIZE (32 * 1024, pcie.c:119), i.e. how much of BAR0
 * mainline chooses to map, not how large the BAR actually is. The old
 * exact-match check against 0x8000 would therefore have rejected the real
 * hardware outright.
 *
 * BAR0 is now validated as a RANGE rather than an exact size. An exact match
 * buys nothing here: what actually matters is that the aperture covers the
 * highest register this driver touches, which is the fixed PCIe-enum window at
 * +0x2000 plus the 64-bit mailbox mask at +0xc34, i.e. 0x2c34. Pinning an
 * exact size just makes the driver brittle against a differently-sized BAR on
 * another unit, which is exactly what happened here.
 *
 * The BCM4388 firmware RAM window (m1n1-derived, 0x200000 + 0x2e0000 =
 * 0x4e0000) sits comfortably inside the measured 16 MiB BAR2, which is
 * independent corroboration of both facts.
 */
#define APPLE_BCM_WIFI_PHYSICAL_BAR0_MEASURED_SIZE 0x00010000u
#define APPLE_BCM_WIFI_PHYSICAL_BAR0_MIN_SIZE   0x00008000u
#define APPLE_BCM_WIFI_PHYSICAL_BAR0_MAX_SIZE   0x00100000u
#define APPLE_BCM_WIFI_PHYSICAL_BAR2_MEASURED_SIZE 0x01000000u
#define APPLE_BCM_WIFI_PHYSICAL_BAR2_MIN_SIZE   0x00080000u
#define APPLE_BCM_WIFI_PHYSICAL_BAR2_MAX_SIZE   0x04000000u

/*
 * THE VALUE THE WORKING SIBLING FUNCTION PROGRAMS INTO ITS OWN 0x84, recorded
 * here as a REFERENCE and deliberately NOT written to fn0.
 *
 * BCM4377_PCIECFG_BAR2_WINDOW_DEFAULT == 0x19000000, written unconditionally
 * by bcm4377_init_cfg() for every variant (hci_bcm4377.c:57). What makes it
 * load-bearing evidence rather than a same-family constant is what the
 * Bluetooth driver does NEXT on BCM4388 specifically: its variant carries
 * `.bar2_offset = 0x200000` (hci_bcm4377.c:2515) and every register access is
 * `bar2 + bar2_offset + BCM4377_BAR2_<reg>` (:843-844, :1871-1875,
 * :1932-1941), so BOOTSTAGE lands at BAR2 + 0x400454 -- FOUR MEGABYTES into
 * the aperture, twice as deep as our RamBase. Our own port carries the same
 * arithmetic (AppleBcmBluetooth.h:50-58, AppleBcmBluetoothCore.c:254, and the
 * README section "BAR2 addressing is a two-part sum").
 *
 * A Bluetooth function that reaches bootstage has therefore READ BAR2 well
 * past 0x200000. That kills the "BAR2 physically decodes only 2 MB on this
 * silicon" story outright: the aperture reaches wherever 0x84 points it.
 *
 * AND IT IS MEASURED ON THIS MACHINE, not merely implied by upstream source.
 * AppleBcmBluetooth's live start record --
 *   HKLM\SYSTEM\CurrentControlSet\Control\Class\{e0cbf06c-...}\0000\
 *       StartTelemetry
 * -- reads magic "ABBT", stage 21, status 0. Stage 21 is
 * AppleBcmBtStageTransportReady, the LAST value in
 * APPLE_BCM_BT_TELEMETRY_STAGE, downstream of FirmwareBooted (13),
 * RtiState1/2 (14/15), CoreRingsReady (16), ExtendedRingsReady (17),
 * CalibrationSent (18), PtbSent (19) and BdAddrChecked (20) -- every one of
 * which reads BOOTSTAGE or RTI_STATUS through BAR2 at >= 0x400454.
 *
 * DO NOT INFER APERTURE DEPTH FROM AN ABORT ADDRESS -- this has now been
 * wrong in both directions. The Bluetooth fault later the same night was at
 * FAR 0x5c20f0408; if fn1's BAR2 base is 0x5c2000000 that is offset 0xf0408,
 * BELOW 0x200000. So the same function aborts LOW in one boot and reads DEEP
 * in another. An abort address is evidence about DEVICE STATE at the instant
 * of access -- rails, reset, whether the window was still programmed -- and
 * says nothing about a fixed decode depth. "It aborted at X, therefore the
 * aperture ends before X" is not a valid step.
 *
 * WHY IT IS STILL NOT WRITTEN HERE. Two reasons, and the second is the real
 * one. First, 0x19000000 is fn1's window, chosen for the Bluetooth core's
 * variables; the Wi-Fi TCM is a different backplane region and copying the
 * number is the same-family guess this driver refuses. Second, an earlier
 * hardware probe DID write 0x19000000 to fn0 and got a window that decoded
 * [0, 0x200000) -- stopping exactly at RamBase -- so the value is
 * measured-wrong for this function. The right next step is to establish fn0's
 * correct window from the endpoint's own registers or from m1n1, not to
 * iterate write-and-see on a machine where a wrong aperture wedges.
 */
#define APPLE_BCM_WIFI_FN1_BAR2_WINDOW_REFERENCE 0x19000000u

/* Highest byte offset the driver reads or writes inside BAR0: the fixed
 * PCIe-enum window (+0x2000, BRCMF_PCIE_BARO_PCIE_ENUM_OFFSET, pcie.c:127)
 * plus the 64-bit-layout MAILBOXMASK at +0xc34 (pcie.c:148), plus its width. */
#define APPLE_BCM_WIFI_PHYSICAL_BAR0_REQUIRED_SIZE 0x00002c38u

#define APPLE_BCM_WIFI_SHARED_MIN_VERSION      5u
#define APPLE_BCM_WIFI_SHARED_MAX_VERSION      7u
#define APPLE_BCM_WIFI_SHARED_VERSION_MASK     0x000000ffu
#define APPLE_BCM_WIFI_SHARED_DMA_INDEX        0x00010000u
#define APPLE_BCM_WIFI_SHARED_DMA_2B_INDEX     0x00100000u
#define APPLE_BCM_WIFI_SHARED_USE_MAILBOX      0x02000000u
#define APPLE_BCM_WIFI_SHARED_HOST_READY_DB1   0x10000000u
#define APPLE_BCM_WIFI_SHARED_DAR              0x80000000u

#define APPLE_BCM_WIFI_MSG_IOCTL_PTR_REQUEST   0x09u
#define APPLE_BCM_WIFI_MSG_IOCTL_PTR_REQUEST_ACK 0x0au
#define APPLE_BCM_WIFI_MSG_IOCTLRESP_BUF_POST  0x0bu
#define APPLE_BCM_WIFI_MSG_IOCTL_COMPLETE      0x0cu
#define APPLE_BCM_WIFI_MSG_EVENT_BUF_POST      0x0du
#define APPLE_BCM_WIFI_MSG_WL_EVENT            0x0eu
#define APPLE_BCM_WIFI_MSG_TX_POST             0x0fu
#define APPLE_BCM_WIFI_MSG_TX_STATUS           0x10u
#define APPLE_BCM_WIFI_MSG_RX_BUFFER_POST      0x11u
#define APPLE_BCM_WIFI_MSG_RX_COMPLETE         0x12u
#define APPLE_BCM_WIFI_MSG_FLOW_RING_CREATE        0x03u
#define APPLE_BCM_WIFI_MSG_FLOW_RING_CREATE_CMPLT  0x04u
#define APPLE_BCM_WIFI_MSG_FLOW_RING_DELETE        0x05u
#define APPLE_BCM_WIFI_MSG_FLOW_RING_DELETE_CMPLT  0x06u

/* msgbuf_tx_msghdr::flags, cited from msgbuf.c:62-65. The frame type lives
 * in the low 3 bits and the 802.1p priority in bits 7:5; a zero flags byte
 * is neither 802.3 nor 802.11 and leaves the frame type unspecified. */
#define APPLE_BCM_WIFI_PKT_FLAGS_FRAME_802_3   0x01u
#define APPLE_BCM_WIFI_PKT_FLAGS_FRAME_802_11  0x02u
#define APPLE_BCM_WIFI_PKT_FLAGS_FRAME_MASK    0x07u
#define APPLE_BCM_WIFI_PKT_FLAGS_PRIO_SHIFT    5u

/*
 * WiFiCx's Native-WLAN data path supplies 802.11 MSDUs, while Broadcom's
 * full-MAC msgbuf interface consumes Ethernet frames.  TX only needs the
 * largest possible 802.11 data header (Address4 + QoS + HT control) plus the
 * RFC 1042 LLC/SNAP header to plan that conversion; the payload can then be
 * copied straight into the DART-mapped device buffer.
 */
#define APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE     14u
#define APPLE_BCM_WIFI_TX_PREFIX_SIZE           44u

enum apple_bcm_wifi_tx_frame_kind {
    APPLE_BCM_WIFI_TX_FRAME_ETHERNET = 0,
    APPLE_BCM_WIFI_TX_FRAME_NATIVE_WIFI = 1,
    APPLE_BCM_WIFI_TX_FRAME_INVALID_NATIVE_WIFI = 2,
};

struct apple_bcm_wifi_tx_frame_plan {
    uint8_t ethernet_header[APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE];
    size_t payload_offset;
    size_t ethernet_length;
    uint16_t frame_control;
    /* enum apple_bcm_wifi_tx_frame_kind */
    uint8_t kind;
};

/*
 * Plans the Native-WLAN-to-msgbuf boundary without touching the payload.
 * Prefix contains the first min(FrameLength, APPLE_BCM_WIFI_TX_PREFIX_SIZE)
 * bytes of the packet.  Existing Ethernet input remains accepted because
 * some NetAdapterCx builds have supplied already-decapsulated packets despite
 * the Native-WLAN medium declaration.  Returns zero only for a malformed
 * buffer contract (too short, truncated prefix, or NULL output).
 */
int AppleBcmWifiPlanTxFrame(const uint8_t *Prefix, size_t PrefixLength,
                            size_t FrameLength,
                            struct apple_bcm_wifi_tx_frame_plan *Plan);

typedef struct _APPLE_BCM_WIFI_DMA_ADDRESS {
    uint32_t Low;
    uint32_t High;
} APPLE_BCM_WIFI_DMA_ADDRESS;

#pragma pack(push, 1)
typedef struct _APPLE_BCM_WIFI_MESSAGE_HEADER {
    uint8_t Type;
    uint8_t InterfaceIndex;
    uint8_t Flags;
    uint8_t Reserved;
    uint32_t RequestId;
} APPLE_BCM_WIFI_MESSAGE_HEADER;

typedef struct _APPLE_BCM_WIFI_IOCTL_REQUEST {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    uint32_t Command;
    uint16_t TransactionId;
    uint16_t InputLength;
    uint16_t OutputLength;
    uint16_t Reserved0[3];
    APPLE_BCM_WIFI_DMA_ADDRESS BufferAddress;
    uint32_t Reserved1[2];
} APPLE_BCM_WIFI_IOCTL_REQUEST;

typedef struct _APPLE_BCM_WIFI_COMPLETION_HEADER {
    uint16_t Status;
    uint16_t FlowRingId;
} APPLE_BCM_WIFI_COMPLETION_HEADER;

typedef struct _APPLE_BCM_WIFI_IOCTL_COMPLETION {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    APPLE_BCM_WIFI_COMPLETION_HEADER Completion;
    uint16_t ResponseLength;
    uint16_t TransactionId;
    uint32_t Command;
    uint32_t Reserved;
} APPLE_BCM_WIFI_IOCTL_COMPLETION;

/*
 * msgbuf_rx_ioctl_resp_or_event, cited from linux/drivers/net/wireless/
 * broadcom/brcm80211/brcmfmac/msgbuf.c. Posts either an IOCTL response
 * buffer (MSGBUF_TYPE_IOCTLRESP_BUF_POST) or an event buffer
 * (MSGBUF_TYPE_EVENT_BUF_POST) on the H2D control submit ring -- both use
 * this same 40-byte layout, matching that ring's item size.
 */
typedef struct _APPLE_BCM_WIFI_RESPONSE_BUFFER_POST {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    uint16_t HostBufferLength;
    uint16_t Reserved0[3];
    APPLE_BCM_WIFI_DMA_ADDRESS HostBufferAddress;
    uint32_t Reserved1[4];
} APPLE_BCM_WIFI_RESPONSE_BUFFER_POST;

/*
 * msgbuf_tx_msghdr, cited from the same source. Posted on a per-flow TX
 * ring (BRCMF_H2D_TXFLOWRING_ITEMSIZE == 48).
 */
typedef struct _APPLE_BCM_WIFI_TX_POST {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    uint8_t EthernetHeader[14];
    uint8_t Flags;
    uint8_t SegmentCount;
    APPLE_BCM_WIFI_DMA_ADDRESS MetadataBufferAddress;
    APPLE_BCM_WIFI_DMA_ADDRESS DataBufferAddress;
    uint16_t MetadataBufferLength;
    uint16_t DataLength;
    uint32_t Reserved0;
} APPLE_BCM_WIFI_TX_POST;

/* msgbuf_rx_bufpost, posted on the H2D RX buffer post ring. */
typedef struct _APPLE_BCM_WIFI_RX_BUFFER_POST {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    uint16_t MetadataBufferLength;
    uint16_t DataBufferLength;
    uint32_t Reserved0;
    APPLE_BCM_WIFI_DMA_ADDRESS MetadataBufferAddress;
    APPLE_BCM_WIFI_DMA_ADDRESS DataBufferAddress;
} APPLE_BCM_WIFI_RX_BUFFER_POST;

/* msgbuf_tx_status, arrives on the D2H TX complete ring (pre-v7 16 bytes;
 * v7 grows to 24 bytes with fields this driver does not yet decode -- the
 * ring item stride still comes from the negotiated shared-info version so
 * ring bookkeeping stays correct even though the extra v7 bytes are
 * unparsed). */
typedef struct _APPLE_BCM_WIFI_TX_STATUS {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    APPLE_BCM_WIFI_COMPLETION_HEADER Completion;
    uint16_t MetadataLength;
    uint16_t TxStatus;
} APPLE_BCM_WIFI_TX_STATUS;

/* msgbuf_rx_complete, arrives on the D2H RX complete ring (pre-v7 32 bytes;
 * v7 grows to 40, same caveat as TX status above). */
typedef struct _APPLE_BCM_WIFI_RX_COMPLETE {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    APPLE_BCM_WIFI_COMPLETION_HEADER Completion;
    uint16_t MetadataLength;
    uint16_t DataLength;
    uint16_t DataOffset;
    uint16_t Flags;
    uint32_t RxStatus0;
    uint32_t RxStatus1;
    uint32_t Reserved0;
} APPLE_BCM_WIFI_RX_COMPLETE;

/* msgbuf_rx_event: the D2H control-complete-ring notification that an
 * event buffer (posted via APPLE_BCM_WIFI_RESPONSE_BUFFER_POST) is now
 * filled; the actual brcmf_event payload lives in that buffer. */
typedef struct _APPLE_BCM_WIFI_RX_EVENT {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    APPLE_BCM_WIFI_COMPLETION_HEADER Completion;
    uint16_t EventDataLength;
    uint16_t SequenceNumber;
    uint16_t Reserved0[4];
} APPLE_BCM_WIFI_RX_EVENT;

/* msgbuf_tx_flowring_create_req, posted on the H2D control submit ring. */
typedef struct _APPLE_BCM_WIFI_FLOWRING_CREATE_REQUEST {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    uint8_t DestinationAddress[6];
    uint8_t SourceAddress[6];
    uint8_t TrafficIdentifier;
    uint8_t InterfaceFlags;
    uint16_t FlowRingId;
    uint8_t TrafficClass;
    uint8_t Priority;
    uint16_t InterruptVector;
    uint16_t MaxItems;
    uint16_t ItemLength;
    APPLE_BCM_WIFI_DMA_ADDRESS FlowRingAddress;
} APPLE_BCM_WIFI_FLOWRING_CREATE_REQUEST;

typedef struct _APPLE_BCM_WIFI_FLOWRING_DELETE_REQUEST {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    uint16_t FlowRingId;
    uint16_t Reason;
    uint32_t Reserved0[7];
} APPLE_BCM_WIFI_FLOWRING_DELETE_REQUEST;

/* Shared 24-byte response shape for flow-ring create/delete/flush,
 * arriving on the D2H control complete ring. */
typedef struct _APPLE_BCM_WIFI_FLOWRING_RESPONSE {
    APPLE_BCM_WIFI_MESSAGE_HEADER Header;
    APPLE_BCM_WIFI_COMPLETION_HEADER Completion;
    uint32_t Reserved0[3];
} APPLE_BCM_WIFI_FLOWRING_RESPONSE;

/*
 * brcmf_pcie_dhi_ringinfo, cited from pcie.c. Read from TCM at the shared
 * info's ring_info_addr; describes where the 5 common ring descriptors
 * (APPLE_BCM_WIFI_RING_MEMORY, below) live and where the read/write index
 * arrays are.
 */
typedef struct _APPLE_BCM_WIFI_RING_INFO {
    uint32_t RingMemoryAddress;
    uint32_t H2DWriteIndexAddress;
    uint32_t H2DReadIndexAddress;
    uint32_t D2HWriteIndexAddress;
    uint32_t D2HReadIndexAddress;
    APPLE_BCM_WIFI_DMA_ADDRESS H2DWriteIndexHostAddress;
    APPLE_BCM_WIFI_DMA_ADDRESS H2DReadIndexHostAddress;
    APPLE_BCM_WIFI_DMA_ADDRESS D2HWriteIndexHostAddress;
    APPLE_BCM_WIFI_DMA_ADDRESS D2HReadIndexHostAddress;
    uint16_t MaxFlowRings;
    uint16_t MaxSubmissionRings;
    uint16_t MaxCompletionRings;
} APPLE_BCM_WIFI_RING_INFO;

/* One 16-byte ring-memory descriptor slot inside the array pointed to by
 * RingInfo.RingMemoryAddress: BRCMF_RING_MAX_ITEM_OFFSET==4,
 * BRCMF_RING_LEN_ITEMS_OFFSET==6, BRCMF_RING_MEM_BASE_ADDR_OFFSET==8. */
typedef struct _APPLE_BCM_WIFI_RING_MEMORY {
    uint32_t Reserved0;
    uint16_t MaxItems;
    uint16_t ItemLength;
    APPLE_BCM_WIFI_DMA_ADDRESS BaseAddress;
} APPLE_BCM_WIFI_RING_MEMORY;
#pragma pack(pop)

_Static_assert(sizeof(APPLE_BCM_WIFI_RESPONSE_BUFFER_POST) == 40,
               "Broadcom msgbuf response/event buffer-post ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_TX_POST) == 48,
               "Broadcom msgbuf TX post ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_RX_BUFFER_POST) == 32,
               "Broadcom msgbuf RX buffer-post ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_TX_STATUS) == 16,
               "Broadcom msgbuf TX status (pre-v7) ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_RX_COMPLETE) == 32,
               "Broadcom msgbuf RX complete (pre-v7) ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_RX_EVENT) == 24,
               "Broadcom msgbuf RX event ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_FLOWRING_CREATE_REQUEST) == 40,
               "Broadcom msgbuf flow-ring create request ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_FLOWRING_DELETE_REQUEST) == 40,
               "Broadcom msgbuf flow-ring delete request ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_FLOWRING_RESPONSE) == 24,
               "Broadcom msgbuf flow-ring response ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_RING_INFO) == 58,
               "Broadcom msgbuf ring-info ABI changed");
_Static_assert(sizeof(APPLE_BCM_WIFI_RING_MEMORY) == 16,
               "Broadcom msgbuf ring-memory descriptor ABI changed");

/*
 * The five common rings, in BRCMF_NROF_COMMON_MSGRINGS order. Depths and
 * item sizes are cited from drivers/AppleBcmWifi/README.md's ring
 * table; the item sizes independently match
 * BRCMF_{H2D,D2H}_MSGRING_*_ITEMSIZE in msgbuf.c. The RXPOST/RX_COMPLETE
 * depth of 2048 (vs. 1024 in the generic mainline brcmfmac tables that
 * predate BCM4387/4388 support) is taken from the project doc and is NOT
 * independently confirmed against a BCM4388-aware kernel tree -- flag any
 * hardware capture that disagrees.
 */
enum apple_bcm_wifi_common_ring_id {
    APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT = 0,
    APPLE_BCM_WIFI_RING_H2D_RXPOST_SUBMIT = 1,
    APPLE_BCM_WIFI_RING_D2H_CONTROL_COMPLETE = 2,
    APPLE_BCM_WIFI_RING_D2H_TX_COMPLETE = 3,
    APPLE_BCM_WIFI_RING_D2H_RX_COMPLETE = 4,
    APPLE_BCM_WIFI_COMMON_RING_COUNT = 5,
    APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT = 2,
};

/*
 * The id the firmware knows a flow ring by.
 *
 * This was APPLE_BCM_WIFI_COMMON_RING_COUNT (5), reasoned from "flow rings
 * come after the common rings". That reasoning counts the D2H rings, and the
 * firmware does not: BRCMF_H2D_MSGRING_FLOWRING_IDSTART is 2
 * (linux .../brcmfmac/bus.h:17), i.e. the flow rings continue the *H2D
 * submission* ring numbering, after control-submit (0) and rxpost-submit (1).
 * brcmfmac uses it both ways round -- pcie.c:1359 assigns
 * `ring->id = i + IDSTART` and msgbuf.c:888/1244/1273 subtracts it back off a
 * completion -- and pcie.c:1356-1371 gives flow ring i the H2D write-index
 * slot at `h2d_w_idx_ptr + (2 + i) * idx_offset`, so for every H2D ring the
 * slot index and the ring id are THE SAME NUMBER.
 *
 * That equality is what made the old value fatal rather than cosmetic: this
 * driver already computed its index slot correctly as
 * APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT (2), but announced the ring to the
 * firmware as id 5. The firmware would then have watched write-index slot 5
 * -- a slot the driver never touches -- and every transmitted frame would
 * have been posted into a ring nobody was reading. TX would have been
 * silently, completely dead, with no error anywhere.
 */
#define APPLE_BCM_WIFI_FLOWRING_ID_START APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT

struct apple_bcm_wifi_ring_layout {
    uint16_t max_items;
    uint16_t item_size_pre_v7;
    uint16_t item_size_v7;
};

/* Fills Out[APPLE_BCM_WIFI_COMMON_RING_COUNT] with the standard layout. */
void AppleBcmWifiGetCommonRingLayout(
    struct apple_bcm_wifi_ring_layout Out[APPLE_BCM_WIFI_COMMON_RING_COUNT]);
uint16_t AppleBcmWifiRingItemSize(const struct apple_bcm_wifi_ring_layout *Layout,
                                   uint8_t SharedVersion);

typedef struct _APPLE_BCM_WIFI_SHARED_INFO {
    uint32_t Address;
    uint32_t Flags;
    uint32_t Flags2;
    uint32_t Flags3;
    uint32_t RingInfoAddress;
    uint32_t HostToDeviceMailboxAddress;
    uint32_t DeviceToHostMailboxAddress;
    uint32_t ReceiveDataOffset;
    uint16_t MaxReceiveBufferPosts;
    uint8_t Version;
    uint8_t DmaIndexSize;
    uint8_t MailboxViaControlRing;
} APPLE_BCM_WIFI_SHARED_INFO;

int AppleBcmWifiParseSharedInfo(const void *Tcm, size_t TcmSize,
                                uint32_t TcmBase, uint32_t SharedAddress,
                                APPLE_BCM_WIFI_SHARED_INFO *Info);
int AppleBcmWifiClassifySyntheticBars(const uint32_t *Lengths, size_t Count,
                                      size_t *Bar0Index, size_t *Bar2Index);
int AppleBcmWifiClassifyPhysicalBars(const uint32_t *Lengths, size_t Count,
                                     size_t *Bar0Index, size_t *Bar2Index);
void AppleBcmWifiBuildIoctlRequest(APPLE_BCM_WIFI_IOCTL_REQUEST *Request,
                                   uint32_t RequestId, uint16_t TransactionId,
                                   uint32_t Command, uint64_t BufferAddress,
                                   uint16_t InputLength,
                                   uint16_t OutputLength);
/*
 * The IOCTL request's msgbuf request_id is a FIXED SENTINEL, not a counter:
 *   request->msg.request_id = cpu_to_le32(BRCMF_IOCTL_REQ_PKTID);
 * (msgbuf.c:456, with BRCMF_IOCTL_REQ_PKTID 0xFFFE at msgbuf.c:54). The
 * incrementing value goes in trans_id (msgbuf.c:458), and trans_id is the
 * only field that correlates a completion with its request.
 */
#define APPLE_BCM_WIFI_IOCTL_REQ_PKTID 0xfffeu

/*
 * ExpectedTransactionId is the correlator. The completion's own request_id
 * is deliberately NOT compared against the request's: in msgbuf it is the
 * pktid of the IOCTLRESP BUFFER the firmware consumed to answer
 * (msgbuf.c:866 assigns it to ioctl_resp_pktid, which is then looked up in
 * rx_pktids), so it identifies a host buffer, not a request. Requiring the
 * two to be equal -- as this used to -- means no completion can ever match,
 * every IOCTL ends in STATUS_IO_TIMEOUT, and the timeout looks exactly like
 * an undelivered interrupt.
 *
 * *ResponseBufferId, when non-NULL, receives that buffer pktid so the caller
 * can repost the right buffer, which is what brcmfmac does next
 * (brcmf_msgbuf_rxbuf_ioctlresp_post, msgbuf.c:871-872).
 */
int AppleBcmWifiParseIoctlCompletion(
    const APPLE_BCM_WIFI_IOCTL_COMPLETION *Completion,
    uint16_t ExpectedTransactionId, uint16_t *FirmwareStatus,
    uint16_t *ResponseLength, uint32_t *ResponseBufferId);
void AppleBcmWifiBuildResponseBufferPost(
    APPLE_BCM_WIFI_RESPONSE_BUFFER_POST *Post, uint8_t MessageType,
    uint32_t RequestId, uint64_t BufferAddress, uint16_t BufferLength);
int AppleBcmWifiParseRingInfo(const void *Tcm, size_t TcmSize, uint32_t TcmBase,
                              uint32_t RingInfoAddress,
                              APPLE_BCM_WIFI_RING_INFO *Info);

/*
 * Host-memory (DMA) ring-index layout, ported from
 * brcmf_pcie_init_ringbuffers() (pcie.c:1412-1470). When the firmware
 * advertises BRCMF_PCIE_SHARED_DMA_INDEX (and the driver can allocate the
 * buffer -- pcie.c:1412-1419 falls back to TCM indices only on that alloc
 * failing) the reference keeps ALL FOUR read/write index arrays in ONE host
 * DMA buffer and programs each array's device-visible address into the
 * ringinfo hostaddr fields (h2d_w/h2d_r/d2h_w/d2h_r_idx_hostaddr,
 * ringinfo bytes 20/28/36/44). The firmware then DMAs the indices from host
 * memory instead of serving them out of TCM. The byte offsets of the arrays
 * inside that one buffer, from pcie.c:1437-1466 with
 * S = max_submissionrings, C = max_completionrings, sz = dma_idx_sz:
 *
 *   h2d write indices at 0          (S slots)
 *   h2d read  indices at S*sz       (S slots)
 *   d2h write indices at 2*S*sz     (C slots)
 *   d2h read  indices at 2*S*sz+C*sz (C slots)
 *   total = (S + C) * sz * 2        (the exact bufsz of pcie.c:1413-1414)
 *
 * The per-ring slot stride is sz (idx_offset = devinfo->dma_idx_sz,
 * pcie.c:1434), NOT the TCM mode's sizeof(u32) -- that difference is the
 * whole reason this struct exists rather than reusing the TCM arithmetic.
 */
struct apple_bcm_wifi_dma_index_layout {
    uint32_t h2d_write_offset;
    uint32_t h2d_read_offset;
    uint32_t d2h_write_offset;
    uint32_t d2h_read_offset;
    uint32_t total_size;
    uint8_t index_size; /* the validated sz: 2 or 4 */
};

/*
 * Returns 1 and fills *Out, or 0 when the inputs cannot describe a real
 * layout: IndexSize not 2 or 4, either ring count zero, or either count
 * beyond 1024 (the reference rejects max_flowrings > 512 at the same spot,
 * pcie.c:1407-1410; 1024 bounds both counts with the same intent and keeps
 * every product below comfortably inside uint32_t).
 */
int AppleBcmWifiComputeDmaIndexLayout(
    uint16_t MaxSubmissionRings, uint16_t MaxCompletionRings,
    uint8_t IndexSize, struct apple_bcm_wifi_dma_index_layout *Out);

/*
 * ---------------------------------------------------------------------
 * Common-ring index math, ported from linux/drivers/net/wireless/broadcom/
 * brcm80211/brcmfmac/commonring.c (brcmf_commonring_*). Generic over a
 * caller-owned depth/item_len pair; this driver keeps the ring buffer
 * itself in a WDF common buffer and only uses this module for the
 * reserve/advance/wrap arithmetic, never for the actual DMA.
 * ---------------------------------------------------------------------
 */
struct apple_bcm_wifi_ring_state {
    uint16_t depth;
    uint16_t item_len;
    uint16_t read_index;
    uint16_t write_index;
    uint8_t was_full;
};

void AppleBcmWifiRingStateInit(struct apple_bcm_wifi_ring_state *State,
                                uint16_t Depth, uint16_t ItemLength);
/* Returns 1 and sets *SlotIndex to a free write slot, advancing
 * write_index; returns 0 if the ring is full (was_full stays honest across
 * calls exactly like the Linux implementation). */
int AppleBcmWifiRingReserveForWrite(struct apple_bcm_wifi_ring_state *State,
                                    uint16_t *SlotIndex);
void AppleBcmWifiRingObserveReadIndex(struct apple_bcm_wifi_ring_state *State,
                                      uint16_t DeviceReadIndex);
void AppleBcmWifiRingObserveWriteIndex(struct apple_bcm_wifi_ring_state *State,
                                       uint16_t DeviceWriteIndex);
/* Returns the number of unread device-owned entries starting at
 * *FirstIndex (0 if none). */
uint16_t AppleBcmWifiRingReadAvailable(const struct apple_bcm_wifi_ring_state *State,
                                       uint16_t *FirstIndex);
void AppleBcmWifiRingCompleteRead(struct apple_bcm_wifi_ring_state *State,
                                  uint16_t Count);

/*
 * ---------------------------------------------------------------------
 * Backplane / EROM (PL-368 DMP) discovery.
 *
 * WHICH REFERENCE, AND WHY IT CHANGED.
 *
 * This used to be a port of linux/drivers/bcma/scan.c's
 * bcma_get_next_core(), which walks the table by matching every address
 * descriptor against an EXPECTED PORT INDEX. That algorithm is correct for
 * the SoC/SSB parts bcma drives, but it is the wrong reference for a
 * PCIe-attached Broadcom Wi-Fi part, and on BCM4388 it fails closed:
 *
 *   bcma copes with slave wrappers that sit on a port index other than 0 via
 *   an explicit fudge -- `u8 hack = (ports[1] == 1) ? 0 : 1;`
 *   (linux/drivers/bcma/scan.c:404) -- and the port here omitted it. Any
 *   component with more than one slave port therefore left its SWRAP
 *   descriptor unconsumed; the next iteration read that descriptor where a
 *   component identifier was expected, declared the table malformed, and
 *   returned STATUS_DEVICE_CONFIGURATION_ERROR (0xC0000182) from
 *   AppleBcmWifiHwIdentify() -- with ChipCommon already read correctly at
 *   SI_ENUM_BASE, which is exactly the failure signature MEASURED on J414s.
 *
 * The reference used now is brcmfmac's own scanner, which is what actually
 * drives the Apple BCM4377/4378/4387 parts over PCIe -- same family, same
 * host topology, same BAR0 window:
 *   brcmf_chip_dmp_erom_scan()   chip.c:905-967
 *   brcmf_chip_dmp_get_regaddr() chip.c:833-897
 *   brcmf_chip_dmp_get_desc()    chip.c:813-830
 * It never matches on port indices at all: it scans forward for the first
 * 4K/8K SLAVE descriptor and the first 4K/8K wrapper descriptor of the
 * appropriate kind, and stops at the next component descriptor. It also
 * never fails on an unexpected descriptor -- unknown descriptors are simply
 * skipped -- so the whole "malformed table" failure class disappears.
 *
 * Corroboration that this is the right algorithm for THIS part: m1n1's
 * hardware-observed BCM4388 map (trace_wlan.py:462-482) contains entries
 * that only brcmfmac's algorithm can produce -- six cores with base
 * 0x00000000 but a wrapper (which happens exactly when no 4K/8K SLAVE
 * descriptor is found before the next component), and gci/pmu with NO
 * wrapper at all, which are precisely the two core IDs brcmfmac whitelists
 * in its `nmw + nsw == 0` filter (chip.c:940-943).
 * ---------------------------------------------------------------------
 */
#define APPLE_BCM_WIFI_EROM_MANUF_BCM 0x4bfu
/* linux/include/linux/bcma/bcma.h:6 BCMA_MANUF_ARM. The 0xFFF placeholder
 * components m1n1 observed twice on this part (trace_wlan.py:480-481) carry
 * this designer. */
#define APPLE_BCM_WIFI_EROM_MANUF_ARM 0x43bu

#define APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON 0x800u
/*
 * 0x80e is BCMA_CORE_INTERNAL_MEM (SOCRAM), and it is NOT this part's memory
 * core. BCM4388's is BCMA_CORE_SYS_MEM == 0x849 (bcma.h:111,159; m1n1's
 * hardware-derived map at trace_wlan.py:470), and an EROM search for 0x80e on
 * this part finds nothing.
 *
 * This used to be spelled APPLE_BCM_WIFI_CORE_ID_SYSMEM == 0x80e and called
 * "sysmem", with the correction living only in AppleBcmWifiHardware.h -- so
 * the WRONG constant was the one visible to anything that includes only this
 * header, which is every host test. Writing a test against the sys_mem core
 * is exactly when the wrong one is within reach, so it is gone rather than
 * merely commented on. The correct value is defined HERE, once.
 */
#define APPLE_BCM_WIFI_CORE_ID_SYS_MEM    0x849u
#define APPLE_BCM_WIFI_CORE_ID_D11        0x812u
#define APPLE_BCM_WIFI_CORE_ID_PMU        0x827u
#define APPLE_BCM_WIFI_CORE_ID_PCIE2      0x83cu
#define APPLE_BCM_WIFI_CORE_ID_ARM_CR4    0x83eu
#define APPLE_BCM_WIFI_CORE_ID_GCI        0x840u
#define APPLE_BCM_WIFI_CORE_ID_ARM_CA7    0x847u

struct apple_bcm_wifi_core_info {
    uint16_t core_id;
    uint16_t manufacturer;
    uint8_t revision;
    uint32_t base_address;
    uint32_t wrapper_address;
};

#define APPLE_BCM_WIFI_EROM_MAX_CORES 24u

/*
 * ==========================================================================
 * THE ADDRESS DESCRIPTORS brcmfmac THROWS AWAY -- AND WHY THIS DRIVER KEEPS
 * THEM (0.28.0.0).
 * ==========================================================================
 *
 * brcmf_chip_dmp_get_regaddr() (chip.c:815-884) is looking for ONE thing: a
 * core's 4 KiB or 8 KiB REGISTER block. Everything else in the component's
 * address-descriptor list is read and discarded, at four separate points:
 *
 *   chip.c:862-867  a DMP_SLAVE_SIZE_DESC region's explicit size descriptor
 *                   is fetched into `szdesc` and never used;
 *   chip.c:870-872  `if (sztype != 4K && sztype != 8K) continue;` -- every
 *                   region that is not a register block is DROPPED;
 *   chip.c:877-878  only the FIRST slave region is kept;
 *   chip.c:881      the loop stops as soon as it has a reg and a wrap base,
 *                   so later descriptors are never even read.
 *
 * struct brcmf_core (chip.h:49-53) has one `base` and one `wrap` and no room
 * for a second region, so the information is not merely unused -- there is
 * nowhere to put it.
 *
 * THAT IS EXACTLY THE DESCRIPTOR THAT WOULD NAME THE FIRMWARE RAM. The
 * sys_mem core (0x849) publishes its 4 KiB REGISTER block at backplane
 * 0x18024000 -- which is what the walk keeps, what m1n1's hand-written table
 * records (trace_wlan.py:470), and what this driver reads bank geometry from
 * today. The multi-megabyte SRAM SLAVE region is a different descriptor in
 * the same list, it is a DMP_SLAVE_SIZE_DESC region because 2.875 MiB is
 * neither 4K nor 8K, and it is dropped by chip.c:872 before anyone sees it.
 *
 * m1n1's table was built from brcmfmac's view, so it inherited the same blind
 * spot: its SRAM_BASE = 0x200000 (trace_wlan.py:459) is brcmfmac's
 * `brcmf_chip_tcm_rambase()` constant, used as a BAR2 OFFSET, and is not an
 * independent observation of a backplane address at all.
 *
 * SO THE ENDPOINT'S OWN SELF-DESCRIPTION HAS NEVER BEEN READ, even though
 * this driver has been reading the EROM successfully on every start since
 * 0.13.0.0. Capturing it costs NO BUS TRANSACTION OF ANY KIND: the EROM
 * snapshot is already in host memory when the walk runs, and this is extra
 * parsing of a buffer that has already been fetched.
 *
 * THE WALK'S BEHAVIOUR IS UNCHANGED. Not "compatible" -- unchanged. Every
 * assignment to *RegBase and *WrapBase, every `continue`, every early return
 * and every cursor movement is exactly what it was, because a bring-up path
 * that has been correct for fifteen builds is not something to renegotiate in
 * order to add an observation. The capture is a pure side effect.
 */
#define APPLE_BCM_WIFI_EROM_MAX_REGIONS 32u

struct apple_bcm_wifi_erom_region {
    /* The owning component's part number, so a region can be attributed. */
    uint16_t core_id;
    /* DMP_SLAVE_TYPE_{SLAVE,BRIDGE,SWRAP,MWRAP}. */
    uint8_t slave_type;
    /* DMP_SLAVE_SIZE_{4K,8K,16K,DESC}. */
    uint8_t size_type;
    /* The RAW address descriptor word, kept alongside the decoded base so a
     * decode mistake in this file cannot destroy the evidence. This project
     * has decoded a sys_mem coreinfo with the wrong field layout for two
     * boots; raw words are what made that recoverable. */
    uint32_t address_descriptor;
    /* The RAW size descriptor word for a DMP_SLAVE_SIZE_DESC region, or 0
     * when the size came from the size-type field instead. */
    uint32_t size_descriptor;
    /* address_descriptor & DMP_SLAVE_ADDR_BASE. */
    uint32_t base;
    /* Bytes, decoded from size_type or from size_descriptor. Zero means the
     * region declared a 64-bit size this driver will not guess at. */
    uint32_t size;
};

struct apple_bcm_wifi_erom_result {
    struct apple_bcm_wifi_core_info cores[APPLE_BCM_WIFI_EROM_MAX_CORES];
    size_t core_count;
    /* Every address descriptor seen, in EROM order, including the ones
     * brcmf_chip_dmp_get_regaddr() discards. */
    struct apple_bcm_wifi_erom_region regions[APPLE_BCM_WIFI_EROM_MAX_REGIONS];
    size_t region_count;
    /* The EROM published more address descriptors than there is room for.
     * Distinct from `truncated`, which is about components. */
    int regions_truncated;
    /* The EROM held more components than APPLE_BCM_WIFI_EROM_MAX_CORES. */
    int truncated;
    /* The snapshot ran out of words before an end-of-table descriptor was
     * reached, i.e. APPLE_BCM_WIFI_EROM_MAX_WORDS is too small for this
     * part. The cores found so far are still valid. */
    int words_exhausted;
    /* A component identifier's second word was not itself a component
     * descriptor. brcmfmac WARN_ON()s and aborts the scan here
     * (chip.c:934-937); so does this, keeping whatever it already found. */
    int malformed;
    /* Number of descriptor words actually consumed, for logging. */
    size_t words_used;
};

/*
 * Erom is an array of little-endian 32-bit descriptor words (WordCount of
 * them), already read from the live backplane window into host memory.
 *
 * Returns 1 when the walk reached a genuine end-of-table descriptor inside
 * the snapshot without a malformed component pair -- INCLUDING the case
 * where that yields zero cores. Returns 0 only when the snapshot was
 * exhausted first or a component pair was malformed.
 *
 * Deciding whether the cores that were found are the ones the driver needs
 * is deliberately NOT this function's job; that is the caller's, exactly as
 * brcmf_chip_dmp_erom_scan()'s result is judged separately by
 * brcmf_chip_cores_check() (chip.c:524-566).
 */
int AppleBcmWifiEromWalk(const uint32_t *Erom, size_t WordCount,
                         struct apple_bcm_wifi_erom_result *Out);
int AppleBcmWifiEromFindCore(const struct apple_bcm_wifi_erom_result *Result,
                             uint16_t CoreId,
                             struct apple_bcm_wifi_core_info *Out);

/*
 * Find the EROM SLAVE region that wholly contains [Base, Base+Length).
 *
 * This is the question the backplane route needs answered and the one no
 * reference implementation asks: if the firmware RAM really is at backplane
 * `Base`, the chip's own enumeration table says so, and the answer costs
 * nothing to obtain because the table is already in memory.
 *
 * Wrapper regions are excluded -- a wrapper is a per-core control block and
 * containing a RAM window would be a coincidence, not a mapping. Regions with
 * a zero decoded size are excluded for the same reason a zero-length access
 * is refused everywhere else in this driver: an unknown extent cannot contain
 * anything.
 *
 * Returns 1 and fills *Out on a hit, 0 otherwise. Length 0 is a refusal, not
 * a trivially-satisfied query.
 */
int AppleBcmWifiEromFindRegionContaining(
    const struct apple_bcm_wifi_erom_result *Result, uint32_t Base,
    uint32_t Length, struct apple_bcm_wifi_erom_region *Out);

/*
 * The largest SLAVE region in the table that is not a register block, i.e.
 * the best structural candidate for the firmware RAM when
 * AppleBcmWifiEromFindRegionContaining() misses. Recorded so a boot that
 * refutes the assumed base still says where to look next.
 */
int AppleBcmWifiEromLargestSlaveRegion(
    const struct apple_bcm_wifi_erom_result *Result,
    struct apple_bcm_wifi_erom_region *Out);

/*
 * ---------------------------------------------------------------------
 * The BAR0 sliding window, and the OTP region -- decided offline.
 *
 * BRCMF_PCIE_BAR0_REG_SIZE (pcie.c:123) is the size of the backplane page
 * that config 0x80 slides across BAR0 + 0. It is the ONLY bound that matters
 * for a windowed access: BAR0's total length (0x10000 on J414s) is not, and
 * clamping to it would let a 4 KiB-straddling access through.
 * ---------------------------------------------------------------------
 */
#define APPLE_BCM_WIFI_BAR0_WINDOW_BYTES 0x1000u

int AppleBcmWifiPlanWindowedAccess(uint32_t BackplaneAddress, uint32_t Length,
                                   uint32_t Bar0Length, uint32_t *PageBase,
                                   uint32_t *PageOffset);

/*
 * ---------------------------------------------------------------------
 * The BAR2 (TCM) aperture contract, as one decidable function.
 *
 * BAR0's sliding window and BAR2 are DIFFERENT problems and this is a
 * different planner. BAR0 is a 4 KiB page slid by config 0x80; BAR2 is a
 * directly-mapped aperture whose length comes from the TRANSLATED resource
 * list -- never from a constant, because the PnP arbiter, not the driver,
 * decides where and how large it is. On the 2026-07-31 boot the arbiter
 * placed this function's BAR2 at bus 0xC1000000/16 MiB while the sibling
 * Bluetooth function got 0xC0000000/16 MiB; a driver that had assumed either
 * base or either length would have been wrong about one of them.
 *
 * Same blast radius as the BAR0 planner, and the same rule: on this platform
 * an MMIO read the endpoint does not answer is an Unsupported Request, which
 * arrives as a synchronous external abort, which m1n1 traps, which stops the
 * whole guest and costs a physical reboot. Returning an error is strictly
 * better than issuing the access, so anything not PROVEN legal is refused.
 *
 * The load-bearing member is `window_proven`. Fitting inside the BAR is
 * necessary and NOT sufficient: the endpoint claims every address inside its
 * BAR, so an offset the aperture covers but the silicon does not back is
 * answered with an Unsupported Request rather than ignored. The RAM geometry
 * must therefore be DERIVED from the memory core and the memory core must
 * have been observed up before the first TCM access is issued -- which is
 * what brcmf_chip_sysmem_ramsize() (chip.c:657-676) does, and what this
 * driver did not do.
 * ---------------------------------------------------------------------
 */

/* Why a TCM access was refused. One-for-one with the
 * APPLE_BCM_WIFI_BACKPLANE_TCM_* telemetry codes, so a refusal that reaches
 * the registry record can be read back without consulting this header. */
enum apple_bcm_wifi_tcm_verdict {
    APPLE_BCM_WIFI_TCM_OK = 0,
    /* BAR2 is not mapped at all, so there is no aperture to bound against. */
    APPLE_BCM_WIFI_TCM_UNMAPPED = 1,
    /* Zero-length, or longer than the whole aperture. */
    APPLE_BCM_WIFI_TCM_BAD_LENGTH = 2,
    /* offset + length runs past the mapped BAR2 length. */
    APPLE_BCM_WIFI_TCM_OUT_OF_APERTURE = 3,
    /* The RAM geometry has not been derived and proven yet. */
    APPLE_BCM_WIFI_TCM_WINDOW_UNPROVEN = 4,
    /* Inside BAR2, but outside the RAM the memory core says it backs. */
    APPLE_BCM_WIFI_TCM_OUT_OF_RAM_WINDOW = 5,
};

struct apple_bcm_wifi_tcm_bounds {
    /* From the TRANSLATED resource list. Never a constant. */
    uint32_t bar2_length;
    /* brcmf_chip_tcm_rambase()'s per-chip table has no 4388 entry
     * (chip.c:710-753 stops at 4387 => 0x740000 and otherwise returns
     * INVALID_RAMBASE), so this one value is necessarily an observation. */
    uint32_t ram_base;
    /* DERIVED from the memory core, or overridden by the firmware image's own
     * ramsize record -- never assumed. */
    uint32_t ram_size;
    /* Non-zero once ram_base/ram_size are derived AND the memory core has
     * been observed out of reset with its clock on. */
    int window_proven;
};

/*
 * brcmf_pcie_buscore_activate() writes the reset vector to TCM offset ZERO
 * (pcie.c:1900-1906, `brcmf_pcie_write_tcm32(devinfo, 0, rstvec)`), which is
 * outside [ram_base, ram_base+ram_size). It is the only such access the
 * reference driver makes, so it is the only one allowed here.
 */
#define APPLE_BCM_WIFI_TCM_RESET_VECTOR_BYTES 4u

int AppleBcmWifiPlanTcmAccess(const struct apple_bcm_wifi_tcm_bounds *Bounds,
                              uint32_t Offset, uint32_t Length,
                              enum apple_bcm_wifi_tcm_verdict *Verdict);

/*
 * ---------------------------------------------------------------------
 * THE SECOND ROUTE TO TCM: THE BAR0 BACKPLANE WINDOW. (0.27.0.0)
 * ---------------------------------------------------------------------
 *
 * WHY THERE IS A SECOND ROUTE AT ALL. Nine boots have now established that
 * BAR2 on fn0 is unusable and that no test this driver may run can make it
 * usable: a BAR2 READ at an address the endpoint does not claim is an
 * Unsupported Request -> synchronous external abort -> bugcheck, and a BAR2
 * WRITE to the same address does not retire at all and WEDGED the machine on
 * 2026-08-01. Both were measured. So the aperture cannot be probed from
 * inside Windows, and the download cannot use it.
 *
 * BUT BAR2 IS NOT THE ONLY WAY TO REACH THE FIRMWARE RAM. The Wi-Fi RAM is a
 * BACKPLANE SLAVE like every other core on this die, and the BAR0 window --
 * PCI config 0x80, 4 KiB granule -- reaches any backplane address. That
 * window is the aperture this driver already uses for absolutely everything
 * that works today: the EROM snapshot (1 024 words, ~256 window moves per
 * boot), ChipCommon's chipid, the sys_mem core's bank registers, the AI
 * reset/ioctl registers, and the OTP read whose success is what proves the
 * vendor windows are programmed. It has answered on every boot ever recorded
 * on this unit.
 *
 * AND IT IS IN THE SAFE TRANSACTION CLASS, WHICH BAR2 IS NOT. The safety
 * property this driver settled on after the wedge is "cannot fail to
 * complete", and it is a property of who TERMINATES the transaction:
 *
 *   - BAR2 is terminated by the endpoint's BAR2 decoder. If that decoder does
 *     not claim the address there is no completion and no error -- the CPU
 *     stops behind the store. THIS IS THE WEDGE.
 *   - BAR0 is a FIXED aperture the endpoint always claims. Every BAR0
 *     transaction is accepted and completed by the PCIe core regardless of
 *     what the backplane behind the window does; a backplane address nothing
 *     answers is resolved INSIDE the endpoint, not on the host's bus.
 *
 * So a BAR0-windowed write cannot wedge the host, and a BAR0-windowed read is
 * exactly the transaction the driver already issues hundreds of times per
 * boot. Moving the firmware download onto it adds no new risk class.
 *
 * WHAT IS NOT KNOWN, AND HOW IT IS ESTABLISHED RATHER THAN ASSUMED. The
 * backplane address of the firmware RAM. Two independent sources say TCM
 * offset X is backplane address X on this part, i.e. the RAM is at backplane
 * RamBase = 0x200000:
 *
 *   - m1n1's tracer, written by watching macOS on this exact silicon, models
 *     BAR2 as a FLAT, UNWINDOWED map of the backplane: it reads the SRAM end
 *     at `tcm_base + SRAM_BASE + SRAM_SIZE - 8` (trace_wlan.py:692) and
 *     declares config 0x84 as BAR1_WINDOW without ever reading or writing it.
 *   - brcmfmac's `ci->rambase` is a BACKPLANE address on every non-PCIe bus
 *     it supports: the SDIO path writes the same firmware image at
 *     `bus->ci->rambase` through SBSDIO's backplane window
 *     (brcmf_sdiod_ramrw()), and the PCIe path then reuses the same number as
 *     a TCM offset. The two agree only if the TCM aperture is based at
 *     backplane 0.
 *
 * That is corroboration, not proof, so the driver does not act on it: the
 * caller must round-trip a write and a read at BOTH ends of the RAM window
 * through this route before any of it is used. See
 * AppleBcmWifiHwProbeBackplaneTcm(). If the round-trip fails the download is
 * refused exactly as it is today, and the failing values are recorded.
 * ---------------------------------------------------------------------
 */
enum apple_bcm_wifi_tcm_backend {
    /* Nothing has been proven; every TCM access is refused. The 0.25/0.26
     * behaviour, and still the default. */
    APPLE_BCM_WIFI_TCM_BACKEND_NONE = 0,
    /* Direct BAR2 dereference. Requires TcmDecodeProven, which nothing in
     * this driver can set. Kept so the enum can never be read as "BAR2 is
     * merely unselected". */
    APPLE_BCM_WIFI_TCM_BACKEND_BAR2 = 1,
    /* The BAR0 config-0x80 backplane window, proven by round-trip. */
    APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE = 2,
};

/*
 * Select the TCM route from geometry alone.
 *
 * BackplanePermitted picks the BAR0 4 KiB windowed route, which never touches
 * BAR2 and therefore needs no BAR2 grant -- only a RAM window that was
 * genuinely derived from the memory core. MEASURED 2026-08-06 in m1n1 after
 * the sys_mem edge: writes through either route are immediately visible
 * through the other, in both directions. It is a real route, not diagnostic
 * history.
 *
 * Otherwise the direct BAR2 contract applies: a full, derived RAM window
 * inside the translated BAR2 grant, the same one brcmfmac uses before mapping
 * resource 2 as TCM.
 */
enum apple_bcm_wifi_tcm_backend AppleBcmWifiSelectTcmBackend(
    const struct apple_bcm_wifi_tcm_bounds *Bounds, int BackplanePermitted);

/* A dedicated MSI belongs to this function even when firmware cleared the
 * mailbox status before the CPU entered the ISR. A shared line still requires
 * a readable, understood status bit. Kept pure for exhaustive host tests. */
int AppleBcmWifiShouldClaimInterrupt(int MessageSignaled, int StatusReadable,
                                     uint32_t Status,
                                     uint32_t UnderstoodStatusMask);

/*
 * Translate a TCM offset into a backplane address for the BAR0-window route.
 *
 * `BackplaneBase` is the backplane address that TCM offset 0 maps to. It is
 * zero under the flat model above and is a service Parameter so an
 * alternative can be A/B'd on hardware without a rebuild -- one boot per
 * candidate instead of one build per candidate.
 *
 * The bounds are the SAME as the BAR2 planner's RAM-window rule, deliberately:
 * the RAM window is a statement about what the SILICON BACKS, and that does
 * not change with the route taken to reach it. What is NOT checked here is
 * bar2_length, because BAR2 plays no part.
 *
 * Returns 1 and stores the backplane address on success, 0 otherwise, and
 * always stores a verdict.
 */
int AppleBcmWifiPlanTcmBackplaneAccess(uint32_t BackplaneBase,
                                       uint32_t RamBase, uint32_t RamSize,
                                       uint32_t Offset, uint32_t Length,
                                       uint32_t *BackplaneAddress,
                                       enum apple_bcm_wifi_tcm_verdict *Verdict);

/*
 * The LATCHED BAR0 window bound, as one decidable function.
 *
 * Once AppleBcmWifiHwLatchPcie2Window() has pointed config 0x80 at the PCIe2
 * core and left it there, a mailbox access is a bare BAR0 + offset read, legal
 * at any IRQL because it touches no config space. The bound is the 4 KiB
 * WINDOW GRANULE, not BAR0's length: BAR0 is 0x10000 on J414s, so bounding by
 * it would accept an offset of 0x8000, which is a different fixed sub-aperture
 * entirely.
 *
 * Pure and separate for the same reason the other two are, and because the
 * bound it replaces was written as an ADDITION -- `Offset + 4 > granule` --
 * which wraps at Offset 0xfffffffc and therefore PASSED. Latent, since every
 * caller passes a constant <= 0xc34, but it is the same shape as the bound
 * that froze the guest and the compiler does not enforce "no caller does that".
 */
int AppleBcmWifiPlanLatchedAccess(uint32_t Offset, uint32_t Length,
                                  uint32_t Bar0Length);

/*
 * ---------------------------------------------------------------------
 * The AI/AIDMP agent (wrapper) registers, and the sys_mem bring-up gate.
 *
 * [ARCH] Wrapper registers, common to every bcma core, cited from
 * linux/include/linux/bcma/bcma_regs.h:29-42:
 *   BCMA_IOCTL     0x0408   (BCMA_IOCTL_CLK 0x1, BCMA_IOCTL_FGC 0x2)
 *   BCMA_RESET_CTL 0x0800   (BCMA_RESET_CTL_RESET 0x1)
 *
 * These live here rather than in AppleBcmWifiHardware.h so the planner below
 * -- the one piece of the reset path that is pure decision -- can be compiled
 * and tested on the host against the same definitions the driver uses.
 * ---------------------------------------------------------------------
 */
#define APPLE_BCM_WIFI_AI_IOCTL 0x0408u
#define APPLE_BCM_WIFI_AI_IOCTL_CLK 0x0001u
#define APPLE_BCM_WIFI_AI_IOCTL_FGC 0x0002u
#define APPLE_BCM_WIFI_AI_RESET_CTL 0x0800u
#define APPLE_BCM_WIFI_AI_RESET 0x0001u

/*
 * ---------------------------------------------------------------------
 * May this driver bring the memory core up?
 *
 * brcmf_chip_sysmem_ramsize() brings it up whenever it is not up
 * (chip.c:661-662):
 *
 *     if (!brcmf_chip_iscoreup(&sysmem->pub))
 *             brcmf_chip_resetcore(&sysmem->pub, 0, 0, 0);
 *
 * Until 0.9.0.0 this driver refused unconditionally instead, on the theory
 * that fn1 of the same PCI device is the Bluetooth controller running
 * firmware out of the same die, so a memory-core reset would take Bluetooth
 * down underneath a driver this one does not own. On 2026-08-01 that refusal
 * was the single thing blocking Wi-Fi: stage 5, backplane_detail 22, every
 * other status field success.
 *
 * TWO FINDINGS RETIRE THE UNCONDITIONAL REFUSAL.
 *
 * (1) BLUETOOTH DOES NOT LIVE IN THIS CORE.
 *
 *     Its firmware is never written into any chip SRAM at all. bcm4377_boot()
 *     dma_alloc_coherent()s a HOST buffer, memcpy()s the image into it, and
 *     hands the chip the host DMA address -- FW_LO/FW_HI/FW_SIZE take
 *     lower_32_bits(fw_dma)/upper_32_bits(fw_dma)/fw->size
 *     (hci_bcm4377.c:1856-1875) -- then rings BAR0+0x140. The chip fetches
 *     the image itself; nothing about the transfer passes through the Wi-Fi
 *     function's memory core.
 *
 *     Its control/variable block is not in this backplane either. fn1's BAR2
 *     is a WINDOW, programmed through PCI config register 0x84
 *     (BCM4377_PCIECFG_BAR2_WINDOW, hci_bcm4377.c:54) and pointed at backplane
 *     0x19000000 (BCM4377_PCIECFG_BAR2_WINDOW_DEFAULT, :57) unconditionally
 *     for every variant including BCM4388 by bcm4377_init_cfg()
 *     (:2180-2181). The Wi-Fi sys_mem core is at backplane 0x18024000 with its
 *     wrapper at 0x18124000 (m1n1 trace_wlan.py:470), and not one of the
 *     nineteen cores m1n1 observed on this backplane lies at or above
 *     0x19000000 -- the highest address in the whole table is 0x18132000
 *     (trace_wlan.py:463-481).
 *
 *     For contrast, fn0's BAR2 is not windowed at all: brcmfmac ioremap()s it
 *     whole (pcie.c:1806-1812) and defines no config 0x84 anywhere. The two
 *     functions reach memory by different mechanisms into different regions.
 *
 *     BCM4388's `.bar2_offset = 0x200000` (hci_bcm4377.c:2515), absent on
 *     BCM4387 (:2497-2510), is an offset applied INSIDE that 0x19000000
 *     window -- every BAR2 access in the Bluetooth driver is
 *     `bar2 + hw->bar2_offset + BCM4377_BAR2_*`, and the BCM4377_BAR2_*
 *     constants already carry a 0x200000 of their own (:78-90). Its numerical
 *     equality with the Wi-Fi SRAM_BASE of 0x200000 (trace_wlan.py:459) is a
 *     coincidence between two independent per-chip constants, in two
 *     different apertures, on two different functions. It is not evidence of
 *     sharing, and it was the main thing that looked like evidence of sharing.
 *
 * (2) IT WOULD NOT MATTER EVEN IF (1) WERE WRONG.
 *
 *     The gate below authorises a bring-up in exactly one state: the core is
 *     HELD IN RESET. A core in AI reset executes nothing and serves nothing,
 *     so no firmware -- Bluetooth's or anyone's -- can be running out of it,
 *     whatever the die layout turns out to be. And brcmf_chip_ai_coredisable()
 *     SKIPS its assert-reset half in precisely that case (chip.c:358-361,
 *     "if core is already in reset, skip reset" -> goto in_reset_configure),
 *     so brcmf_chip_resetcore(sysmem, 0, 0, 0) against an already-in-reset
 *     core is a pure BRING-UP. It never drives anything down, so it has no
 *     blast radius to contain.
 *
 * (2) is the load-bearing argument, because it does not depend on (1) being
 * right, and because it is the only available proof that CANNOT BE STALE: it
 * is a read of the reset bit of the exact core about to be touched, taken at
 * the moment of the decision, through the path already proven working on this
 * part. The alternatives were all considered and all rejected:
 *
 *   - fn1's PCI config space. Not reachable at all: BUS_INTERFACE_STANDARD's
 *     GetBusData is scoped to the PDO it was queried from, and that is fn0.
 *     Even if it were reachable, Bus Master Enable says a driver got as far
 *     as starting the device, not that firmware is live, and it stays set
 *     behind a driver that started and then failed.
 *   - a core-is-up check on Bluetooth's own wrapper. Bluetooth's cores are
 *     not in this function's EROM, so there is no wrapper address to read;
 *     obtaining one would mean pointing the window outside the enumerated
 *     backplane, which is the unbacked-access case that costs a physical
 *     reboot.
 *   - a flag published by AppleBcmBluetooth. Stale by construction after a
 *     bugcheck, a surprise removal, or a start that never ran -- and the
 *     start order of the two functions is not defined on Windows. On
 *     2026-08-01 the Bluetooth driver published no record at all, which this
 *     mechanism could not distinguish from "not started yet".
 *   - a handoff value from m1n1. Fixed at boot; it cannot observe a Bluetooth
 *     driver that starts afterwards.
 *
 * THE REFUSAL IS KEPT, NARROWED. The other way "not up" can be false is that
 * the core is OUT of reset but its IOCTL clock bits are not the up pattern --
 * brcmf_chip_ai_iscoreup() requires (IOCTL & (FGC|CLK)) == CLK, chip.c:272-273,
 * so FGC set, or CLK clear, both read as not-up. Such a core is not in reset
 * and may be serving something, and the mainline sequence WOULD assert reset
 * on it (chip.c:363-375). That case keeps the old refusal, under its own
 * telemetry code, so the two situations can never be confused in a record.
 * ---------------------------------------------------------------------
 */
enum apple_bcm_wifi_sysmem_verdict {
    /* (IOCTL & (FGC|CLK)) == CLK and RESET_CTL.RESET == 0. The core is up.
     * Read the bank registers; issue nothing. */
    APPLE_BCM_WIFI_SYSMEM_ALREADY_UP = 0,
    /* RESET_CTL.RESET == 1. The core is held in reset, so nothing is
     * executing out of it, and the mainline bring-up cannot take anything
     * down. Authorised. */
    APPLE_BCM_WIFI_SYSMEM_BRING_UP = 1,
    /* RESET_CTL.RESET == 0 but the IOCTL clock bits are not the up pattern.
     * The core is not in reset, so it may be live. Refuse. */
    APPLE_BCM_WIFI_SYSMEM_REFUSE_NOT_IN_RESET = 2,
};

/*
 * Returns 1 when the caller may go on to read the bank registers -- either
 * immediately (ALREADY_UP) or after performing the bring-up (BRING_UP) -- and
 * 0 when it must refuse. Always stores a verdict.
 */
int AppleBcmWifiPlanSysMemBringUp(uint32_t Ioctl, uint32_t ResetCtl,
                                  enum apple_bcm_wifi_sysmem_verdict *Verdict);

/*
 * brcmf_chip_get_raminfo() refuses a derived size above this
 * (chip.c:805-808, BRCMF_CHIP_MAX_MEMSIZE).
 *
 * VERIFIED against the live part, not just against mainline: m1n1's
 * WLANBackplane4388 observed SRAM_SIZE = 0x2e0000 (2.875 MiB,
 * trace_wlan.py:460), which is comfortably under this bound. So a BCM4388 that
 * answers truthfully cannot trip it, and a record that says it did is a record
 * about the READ, not about the bound.
 */
#define APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE (4u * 1024u * 1024u)

/*
 * ---------------------------------------------------------------------
 * sys_mem RAM geometry decode.
 *
 * THE SYS_MEM COREINFO IS NOT SOCRAM'S SRCI. THIS IS THE 2026-08-01 BUG.
 *
 * Two boots derived a bank count of ZERO from a live, healthy sys_mem core.
 * MEASURED on J414s at 0.10.0.0: the core is up and stays up (IOCTL 0x1 and
 * RESET_CTL 0x0 both before and after), it sits at exactly the base and
 * wrapper m1n1 recorded (0x18024000 / 0x18124000), and its coreinfo reads
 * 0x08171800 -- a real value, neither 0 nor 0xffffffff. The register block was
 * answering all along. The DECODE was wrong.
 *
 * brcmf_chip_sysmem_ramsize() (chip.c:657-676) reads the bank count with
 * SRCI_SRNB_MASK, which is 0xf0 -- a SOCRAM field, applied to a sys_mem core
 * because SYSMEMREGOFFS and SOCRAMREGOFFS happen to be the same macro
 * (chip.c:203-204). Sharing a register OFFSET is not sharing a register
 * LAYOUT, and this driver inherited the conflation along with the port. In
 * 0.10.0.0 it made it worse by widening that same wrong field to five bits.
 * Both readings of 0x08171800 give 0, which is exactly what the hardware
 * reported.
 *
 * Broadcom's own sys_mem header is unambiguous. From bcmdhd's sbsysmem.h
 * (BCM4389 vendor tree, include/sbsysmem.h:99-123, which is the same core
 * generation as BCM4388):
 *
 *     #define SYSMEM_SRCI_ROMNB_MASK      0x3e0        // bits [9:5]
 *     #define SYSMEM_SRCI_ROMNB_SHIFT     5
 *     #define SYSMEM_SRCI_SRNB_MASK       0x1f         // bits [4:0]
 *     #define SYSMEM_SRCI_SRNB_SHIFT      0
 *     // "Above bits are obsolete and replaced with below in rev 12"
 *     #define SYSMEM_SRCI_NEW_ROMNB_MASK  0xff000000u  // bits [31:24]
 *     #define SYSMEM_SRCI_NEW_ROMNB_SHIFT 24u
 *     #define SYSMEM_SRCI_NEW_SRNB_MASK   0xff0000u    // bits [23:16]
 *     #define SYSMEM_SRCI_NEW_SRNB_SHIFT  16u
 *
 * Not one of those fields overlaps SOCRAM's SRNB at bits [7:4]. And the
 * selection is by the SYS_MEM CORE's revision, si_sysmem_size()
 * (siutils.c:7045-7051):
 *
 *     if (si_corerev(sih) < 12) { nrb = ...ROMNB...; nb = ...SRNB...; }
 *     else                      { nrb = ...NEW_ROMNB; nb = ...NEW_SRNB; }
 *     for (i = 0; i < nb; i++)
 *             memsize += sysmem_banksize(sii, regs, i + nrb);
 *
 * m1n1 read this part's sys_mem core as (0x849, REV 12, base 0x18024000,
 * wrapper 0x18124000) (trace_wlan.py:470). Rev 12 is precisely the revision
 * the comment names, so the NEW fields apply, and on the live coreinfo:
 *
 *     nb  = (0x08171800 & 0x00ff0000) >> 16 = 0x17 = 23 SRAM banks
 *     nrb = (0x08171800 & 0xff000000) >> 24 = 0x08 =  8 ROM banks
 *
 * 23 banks x 128 KiB is 0x2e0000 -- m1n1's independently observed SRAM_SIZE,
 * to the byte (trace_wlan.py:460). Two unrelated sources agree on 23, which is
 * the strongest confirmation available without a datasheet.
 *
 * PATTERN-MATCHING WOULD HAVE PICKED THE WRONG FIELD. 0x08171800 also has 0x18
 * == 24 sitting at bits [12:8], one more than the answer and in the dangerous
 * direction: 24 banks would derive 0x300000, OVER the real RAM, and an
 * over-large window is the frozen-guest failure. The field layout above is
 * read out of Broadcom's header, not fitted to the number.
 *
 * ROM BANKS COME FIRST IN THE INDEX SPACE. The walk starts at nrb, not 0
 * ("Number of ROM banks, SW need to skip the ROM banks", siutils.c:7043).
 * Starting at 0 would have summed 8 ROM banks and only 15 of the 23 SRAM
 * banks, and -- because the banks are uniform -- would still have produced a
 * plausible-looking total. It would have been wrong silently.
 *
 * These functions live here, next to the bring-up gate, for the reason that
 * one does: so the decode can be compiled and tested on the host against the
 * exact constants the kernel path uses. The register OFFSETS stay in
 * AppleBcmWifiHardware.h, because those are addresses, not decisions.
 * ---------------------------------------------------------------------
 */
/* sbsysmem.h:163,181 -- identical to SOCRAM's, and now confirmed rather than
 * assumed: SYSMEM_BANKINFO_SZMASK 0x7f, SYSMEM_BANKINFO_SZBASE 8192. */
#define APPLE_BCM_WIFI_SOCRAM_BANKINFO_SZMASK 0x0000007fu
#define APPLE_BCM_WIFI_SOCRAM_BANKINFO_SZBASE 8192u
/* sbsysmem.h:115-118, the pre-rev-12 layout. */
#define APPLE_BCM_WIFI_SYSMEM_SRCI_SRNB_MASK 0x0000001fu
#define APPLE_BCM_WIFI_SYSMEM_SRCI_SRNB_SHIFT 0u
#define APPLE_BCM_WIFI_SYSMEM_SRCI_ROMNB_MASK 0x000003e0u
#define APPLE_BCM_WIFI_SYSMEM_SRCI_ROMNB_SHIFT 5u
/* sbsysmem.h:120-123, the rev-12-and-later layout. BCM4388 is rev 12. */
#define APPLE_BCM_WIFI_SYSMEM_SRCI_NEW_SRNB_MASK 0x00ff0000u
#define APPLE_BCM_WIFI_SYSMEM_SRCI_NEW_SRNB_SHIFT 16u
#define APPLE_BCM_WIFI_SYSMEM_SRCI_NEW_ROMNB_MASK 0xff000000u
#define APPLE_BCM_WIFI_SYSMEM_SRCI_NEW_ROMNB_SHIFT 24u
/* siutils.c:7045 -- the revision at which the fields above take over. */
#define APPLE_BCM_WIFI_SYSMEM_NEW_LAYOUT_REV 12u
/*
 * sbsysmem.h:164, SYSMEM_BANKIDX_ROM_MASK. Bit 7 of bankidx is a ROM selector,
 * so a bank INDEX of 0x80 or more is not a bank index at all -- it would flip
 * the walk onto ROM without saying so. Every index the walk uses is required
 * to stay below it, which also bounds the total: at most 128 banks of at most
 * 1 MiB, so the sum cannot overflow 32 bits.
 */
#define APPLE_BCM_WIFI_SYSMEM_BANKIDX_ROM_MASK 0x00000080u
#define APPLE_BCM_WIFI_SYSMEM_MAX_BANK_INDEX 0x7fu

/*
 * brcmfmac's SOCRAM bank-count field, kept ONLY so a record can show what the
 * mainline port would have decoded next to what the hardware actually says.
 * It is not used to size anything. chip.c:158-160, :669.
 */
#define APPLE_BCM_WIFI_SRCI_SRNB_MASK 0x000000f0u
#define APPLE_BCM_WIFI_SRCI_SRNB_SHIFT 4u

/*
 * banksize = ((bankinfo & SZMASK) + 1) * SZBASE.
 *
 * The one piece of the old port that was right, and now sourced from the
 * sys_mem header rather than the SOCRAM one: sysmem_banksize()
 * (siutils.c:6973-6988) computes
 *
 *     banksize = SYSMEM_BANKINFO_SZBASE * ((bankinfo & SYSMEM_BANKINFO_SZMASK) + 1);
 *
 * which is arithmetically identical to brcmf_chip_socram_banksize()
 * (chip.c:579-591). Bounded: 0x7f + 1 == 128 units of 8192, i.e. at most 1 MiB
 * per bank.
 */
uint32_t AppleBcmWifiSysMemBankSize(uint32_t BankInfo);

/*
 * The decoded sys_mem bank geometry. Every candidate reading is kept, not just
 * the operative one, because the whole reason this file has a second version
 * of this decode is that a single number in a record could not be checked
 * against anything.
 */
struct apple_bcm_wifi_sysmem_geometry {
    /* The operative counts, from the layout the core revision selects. */
    uint32_t sram_banks;
    uint32_t rom_banks;
    /* The first bank index the walk uses. ROM banks occupy [0, rom_banks) and
     * the SRAM banks follow, so this is rom_banks (siutils.c:7057). */
    uint32_t first_sram_bank;
    /* The pre-rev-12 reading of the same word, recorded for comparison. */
    uint32_t legacy_sram_banks;
    uint32_t legacy_rom_banks;
    /* What brcmf_chip_sysmem_ramsize() would have decoded -- the SOCRAM field.
     * On BCM4388 this is 0, which is the entire bug, stated as a number. */
    uint32_t socram_sram_banks;
    /* Which layout was selected: 1 for the rev >= 12 fields, 0 for the older
     * ones. Recorded so a record shows the branch, not just its result. */
    uint32_t used_new_layout;
};

/*
 * Decodes CoreInfo against the layout CoreRevision selects, filling *Geometry
 * unconditionally (so every candidate is available even on refusal).
 *
 * Returns 1 when the geometry is USABLE -- at least one SRAM bank, and every
 * index the walk would touch below SYSMEM_BANKIDX_ROM_MASK -- and 0 otherwise.
 * A zero return is a refusal to walk, never a zero-sized answer: the caller
 * must not turn it into a RAM size.
 */
int AppleBcmWifiDecodeSysMemGeometry(
    uint32_t CoreInfo, uint32_t CoreRevision,
    struct apple_bcm_wifi_sysmem_geometry *Geometry);

/*
 * The firmware image may carry its own RAM size, and when it does it WINS.
 * brcmf_pcie_adjust_ramsize() (pcie.c:1595-1614):
 *
 *     if (data_len < BRCMF_RAMSIZE_OFFSET + 8) return;
 *     field = (__le32 *)&data[BRCMF_RAMSIZE_OFFSET];
 *     if (le32_to_cpup(field) != BRCMF_RAMSIZE_MAGIC) return;
 *     field++;
 *     devinfo->ci->ramsize = le32_to_cpup(field);
 *
 * with BRCMF_RAMSIZE_MAGIC 0x534d4152 ("SMAR") and BRCMF_RAMSIZE_OFFSET 0x6c
 * (pcie.c:286-287). Mainline assigns the new size unconditionally; this
 * driver returns it instead so the caller can re-run the fit checks before
 * anything is written, because here an over-large size is not a bad download
 * but a frozen guest.
 *
 * Returns 1 and stores the image's size in *RamSize when the record is
 * present, 0 when it is absent (leaving *RamSize untouched).
 */
#define APPLE_BCM_WIFI_RAMSIZE_MAGIC UINT32_C(0x534d4152)
#define APPLE_BCM_WIFI_RAMSIZE_OFFSET 0x6cu

int AppleBcmWifiAdjustRamSize(const uint8_t *Firmware, uint32_t FirmwareLength,
                              uint32_t *RamSize);

/* Chip identifiers, from linux/include/linux/brcmphy.h-adjacent
 * brcm_hw_ids.h (BRCM_CC_xxxx_CHIP_ID) as used by
 * brcmf_pcie_read_otp()'s switch.
 *
 * CORRECTED 2026-08-01. This comment used to say 0x4388 was "deliberately
 * ABSENT from AppleBcmWifiOtpPlanForChip(): the reference driver has no OTP
 * entry for it". That was true of MAINLINE brcmfmac and false of the driver
 * that actually runs this part. AsahiLinux/linux branch `asahi` (commit
 * e8efe09), drivers/net/wireless/broadcom/brcm80211/brcmfmac/pcie.c:2429-2433,
 * has:
 *
 *     case BRCM_CC_4388_CHIP_ID:
 *             coreid = BCMA_CORE_GCI;
 *             base   = 0x115c;
 *             words  = 0x150;
 *             break;
 *
 * which is exactly the "0x150 16-bit words at GCI +0x115c" this repository's
 * own drivers/AppleBcmWifi/README.md already documented. The plan
 * table below now carries it, and the empty wifi_module/wifi_vendor/
 * wifi_version in the 2026-08-01 live telemetry are explained by its previous
 * absence: the driver never issued the read. */
#define APPLE_BCM_WIFI_CHIP_ID_4355 0x4355u
#define APPLE_BCM_WIFI_CHIP_ID_4364 0x4364u
#define APPLE_BCM_WIFI_CHIP_ID_4377 0x4377u
#define APPLE_BCM_WIFI_CHIP_ID_4378 0x4378u
#define APPLE_BCM_WIFI_CHIP_ID_4387 0x4387u
#define APPLE_BCM_WIFI_CHIP_ID_4388 0x4388u

struct apple_bcm_wifi_otp_plan {
    /* 0 means "this chip has no OTP region the reference driver reads", which
     * is a normal, non-fatal answer. It is NOT the answer for BCM4388 any
     * more -- see the correction above pcie.c:2429-2433. */
    int supported;
    uint16_t core_id;
    uint32_t core_offset;
    uint32_t word_count; /* 16-bit words, exactly as brcmfmac counts them */
};

/*
 * ---------------------------------------------------------------------
 * Natural alignment, as a decidable function.
 * ---------------------------------------------------------------------
 *
 * THE BUGCHECK THIS EXISTS FOR. Driver 0.12.0.0 took the machine down at
 * device start with SYSTEM_THREAD_EXCEPTION_NOT_HANDLED (0x7E) /
 * STATUS_DATATYPE_MISALIGNMENT: a 32-bit store to BAR2 + 0x42a697. On ARM64 a
 * BAR mapping is Device memory, where an unaligned access of width > 1 is a
 * fault rather than a slow path -- so an MMIO address that has not been
 * proven aligned for the width being used is exactly as dangerous as one that
 * has not been proven decoded, and until now only the latter had a gate.
 *
 * Width must be a power of two in [1,8]; anything else is refused rather than
 * silently treated as "no constraint", because a caller passing a width it
 * computed is exactly the caller most likely to have computed it wrong.
 *
 * Returns 1 when Address is a legal address for a Width-byte access.
 */
int AppleBcmWifiAccessIsNaturallyAligned(uint32_t Address, uint32_t Width);

/*
 * ---------------------------------------------------------------------
 * Device liveness, from CONFIG SPACE ONLY, as a decidable function.
 * ---------------------------------------------------------------------
 *
 * THE ABORT THIS EXISTS FOR. Driver 0.13.0.0, 2026-08-01: after the signed
 * CA7 release, the completion poll's first read of the top-of-RAM word took a
 * guest data abort that m1n1 trapped:
 *
 *     ESR = 0x92000010   EC=0x24 DABORT_LOWER, DFSC=0b010000
 *     FAR = 0x5c14dfffc  == Bar2 + 0x4dfffc == RamBase + RamSize - 4
 *
 * DFSC 0x10 is a SYNCHRONOUS EXTERNAL ABORT, not a translation fault and not
 * a misalignment: the load reached the fabric and the endpoint refused it.
 *
 * THE PLATFORM DIFFERENCE, STATED PLAINLY. brcmfmac polls straight through
 * this (pcie.c:2107-2122: msleep(50), then read_ram32(ramsize - 4), a hundred
 * times) because on the platforms it was written for a read of a
 * non-responding PCIe endpoint returns 0xffffffff and the driver simply sees
 * a value it does not like. Here the same read is an external abort, which no
 * driver-side construct can catch -- SEH does not cover it, and under m1n1 it
 * stops the guest outright. So upstream's poll is NOT directly portable, and
 * the difference has to be paid for on this side.
 *
 * WHAT THIS FUNCTION CAN AND CANNOT DO. Config-space cycles are terminated by
 * the root complex, so they are strictly safer than an MMIO read into the
 * endpoint's BAR. They therefore detect the whole "the function went away"
 * family -- link down, function reset, BARs reloaded, memory decode turned
 * off -- BEFORE anything touches a BAR. They CANNOT detect a device that is
 * up and decoding but has transiently stopped backing one region of its TCM,
 * which is the other candidate mechanism here. That limit is the reason the
 * caller also settles, also probes BAR0 first, and still fails closed.
 *
 * All inputs are raw register values so the whole verdict is reproducible
 * offline from the telemetry record.
 */
enum apple_bcm_wifi_device_liveness {
    APPLE_BCM_WIFI_LIVENESS_UNKNOWN = 0,
    /* Config space answers, the function is present, memory decode is on, the
     * BAR still holds the address the OS programmed, and the link (if it
     * could be read) is up. A BAR access may be attempted. */
    APPLE_BCM_WIFI_LIVENESS_OK = 1,
    /* The config read itself failed -- BUS_INTERFACE_STANDARD returned short.
     * Nothing may be concluded, so nothing may be touched. */
    APPLE_BCM_WIFI_LIVENESS_CONFIG_UNREADABLE = 2,
    /* Vendor/device reads all-ones: the root complex is completing the cycle
     * as an Unsupported Request. The function is gone or the link is down. */
    APPLE_BCM_WIFI_LIVENESS_FUNCTION_GONE = 3,
    /* PCIe Link Status says the data link layer is not active. */
    APPLE_BCM_WIFI_LIVENESS_LINK_DOWN = 4,
    /* PCI Command bit 1 (Memory Space Enable) is clear -- a function reset
     * reverts it, and every BAR access would be an Unsupported Request. */
    APPLE_BCM_WIFI_LIVENESS_MEMORY_DISABLED = 5,
    /* BAR2 no longer holds the base the OS assigned: the function was reset
     * underneath us and the aperture this driver mapped is not backed. */
    APPLE_BCM_WIFI_LIVENESS_BAR_LOST = 6,
    /* The function is usable, but PCI Status has latched an abort/parity bit.
     * Reported rather than blocking, because it is evidence about a PAST
     * transaction, not a prediction about the next one. */
    APPLE_BCM_WIFI_LIVENESS_ERROR_LATCHED = 7,
    /*
     * THE 2026-08-01 MEASUREMENT, AS A VERDICT OF ITS OWN.
     *
     * The function is present, decoding memory, bus-mastering, and still
     * holding the BAR the OS assigned -- and it is TARGET-ABORTING reads of
     * an address inside that BAR:
     *
     *     wifi vendor/device = 0x443414e4   (alive)
     *     bt   vendor/device = 0x5f7214e4   (alive -- no chip-wide reset)
     *     command/status     = 0x08100406
     *                          command 0x0406 = memory space + bus master
     *                          status  0x0810 = caps list + SIGNALED TARGET
     *                                           ABORT (bit 11)
     *     BAR2               = 0xc1000004   (base intact, 64-bit type)
     *
     * So the device did NOT leave the bus; one region inside its BAR stopped
     * being backed. That is a completely different diagnosis from
     * FUNCTION_GONE and calls for a completely different fix, which is why it
     * is a distinct verdict rather than a shade of ERROR_LATCHED.
     *
     * Detected from PCI Status bit 11, which the driver CLEARS before the CA7
     * release so that finding it set afterwards is evidence about this boot.
     * It is fail-closed for BAR access: once the endpoint has target-aborted
     * once, the next read is not safe either.
     */
    APPLE_BCM_WIFI_LIVENESS_TCM_UNBACKED = 8,
};

/* PCI Command register, bit 1. */
#define APPLE_BCM_WIFI_PCI_COMMAND_MEMORY_SPACE 0x0002u
/* PCI Status register bits that mean a transaction was aborted, in the high
 * half of the dword at config 0x04. */
#define APPLE_BCM_WIFI_PCI_STATUS_ERROR_MASK 0xf900u
/* PCI Express Link Status, bit 13: Data Link Layer Link Active. */
#define APPLE_BCM_WIFI_PCIE_LINK_ACTIVE 0x2000u
/* PCI Express Link Capabilities, bit 20: Data Link Layer Link Active
 * Reporting Capable. Link Status bit 13 is only DEFINED when this is set
 * (PCIe Base spec, Link Capabilities); on a port that does not implement the
 * feature the status bit reads 0 forever, up or down. */
#define APPLE_BCM_WIFI_PCIE_LINK_ACTIVE_REPORTING 0x00100000u

/*
 * Returns an enum apple_bcm_wifi_device_liveness. LinkStatusValid is 0 when
 * the PCI Express capability could not be located, in which case the link is
 * simply not part of the verdict rather than assumed good or bad.
 *
 * LinkCapabilities is the dword at capability + 0x0C, and it GATES the
 * LINK_DOWN verdict. MEASURED 2026-08-03 on the live J414s, 0.29.0.0, the
 * first boot whose completion poll ever ran the liveness ladder with the
 * function healthy: Link Status read 0x1012 -- bit 13 clear -- on the same
 * iteration whose config reads answered vendor/device 0x443414e4, a clean
 * command/status 0x00100406 and an intact BAR2. A link that is actually down
 * cannot complete a config cycle to the endpoint at all (that is
 * FUNCTION_GONE's all-ones signature), so bit-13-clear alongside working
 * config space means the bit is not implemented, not that the link is down.
 * The old contract read that state as LINK_DOWN and blinded all 100 poll
 * iterations of a boot whose firmware image was verified resident in RAM.
 *
 * OK and ERROR_LATCHED both mean "a BAR access may be attempted"; every other
 * value means it may not.
 */
uint32_t AppleBcmWifiClassifyDeviceLiveness(uint32_t VendorDevice,
                                            uint32_t CommandStatus,
                                            uint32_t Bar2Base,
                                            uint32_t ExpectedBar2Base,
                                            uint32_t LinkStatus,
                                            int LinkStatusValid,
                                            uint32_t LinkCapabilities);

/* PCI Status bit 11, Signaled Target Abort: THIS function aborted a
 * transaction someone else initiated. Distinct from bit 13, Received Master
 * Abort, which is about a transaction this function initiated. */
#define APPLE_BCM_WIFI_PCI_STATUS_SIGNALED_TARGET_ABORT 0x0800u

/* Does this verdict permit touching a BAR? */
int AppleBcmWifiLivenessPermitsBarAccess(uint32_t Liveness);

int AppleBcmWifiOtpPlanForChip(uint32_t ChipCommonId,
                               struct apple_bcm_wifi_otp_plan *Out);
int AppleBcmWifiOtpResolveRegion(const struct apple_bcm_wifi_erom_result *Cores,
                                 const struct apple_bcm_wifi_otp_plan *Plan,
                                 uint32_t *BackplaneAddress,
                                 uint32_t *ByteCount);

/*
 * ---------------------------------------------------------------------
 * Wi-Fi OTP TLV parsing, ported from this project's own
 * the m1n1 OTP capture path (parse_otp_tlv / parse_sys_vendor /
 * parse_params / select_wifi_otp), so the runtime driver and the offline
 * capture tool share one algorithm instead of two independently
 * maintained implementations.
 * ---------------------------------------------------------------------
 */
#define APPLE_BCM_WIFI_OTP_TAG_END 0x00u
#define APPLE_BCM_WIFI_OTP_TAG_SYS_VENDOR 0x15u
#define APPLE_BCM_WIFI_OTP_SYS_VENDOR_HEADER 0x00000008u
#define APPLE_BCM_WIFI_OTP_FIELD_MAX 16u
/* GCI +0x115c per drivers/AppleBcmWifi/README.md, i.e. +0x15c
 * relative to the GCI OTP data page (GCI core offset 0x1000) that
 * the m1n1 OTP capture path dumps as WIFI_OTP_PAGE. This is a
 * documented hypothesis, not a hardware-confirmed fact (see
 * drivers/AppleBcmWifi/README.md section 2.4). */
#define APPLE_BCM_WIFI_OTP_WIFI_DOC_OFFSET 0x15cu

struct apple_bcm_wifi_otp_identity {
    char wifi_module[APPLE_BCM_WIFI_OTP_FIELD_MAX];
    char wifi_vendor[APPLE_BCM_WIFI_OTP_FIELD_MAX];
    char wifi_version[APPLE_BCM_WIFI_OTP_FIELD_MAX];
    uint32_t tlv_offset;
};

/* Looks for exactly one parseable SYS_VENDOR TLV inside Page[0..PageSize)
 * and extracts the M=/V=/m= board selectors. Returns 1 on a unique,
 * complete match, 0 on absent/ambiguous/incomplete (fail closed, matching
 * the Python tool's select_wifi_otp contract). */
int AppleBcmWifiParseWifiOtpPage(const uint8_t *Page, size_t PageSize,
                                 struct apple_bcm_wifi_otp_identity *Out);
/* ChipCommon "chipid" register (chip in bits[15:0], revision in
 * bits[19:16]) -> B0/C0 family letter per the documented rev<=3/rev>=4
 * threshold. Returns 1 and fills *RevisionLetter ('B' or 'C') if the chip
 * field matches 0x4378, 0x4387 or 0x4388, 0 otherwise. */
int AppleBcmWifiWifiRevisionLetter(uint32_t ChipCommonId, char *RevisionLetter);
uint32_t AppleBcmWifiRamBaseForChip(uint32_t ChipCommonId);
uint32_t AppleBcmWifiRamSizePriorForChip(uint32_t ChipCommonId);
/* Bluetooth OTP (BAR0 +0x415c, 0xe0 bytes) shares the same TLV/SYS_VENDOR
 * layout with chip tag 's' (stepping) and board tag 'V' (vendor). Exposed
 * here only for shared testing of the TLV parser; AppleBcmBluetooth.sys
 * owns actually reading and consuming Bluetooth OTP. */
int AppleBcmWifiParseBluetoothOtp(const uint8_t *Otp, size_t OtpSize,
                                  char *Stepping, size_t SteppingSize,
                                  char *Vendor, size_t VendorSize);

/*
 * ---------------------------------------------------------------------
 * SHA-256 (FIPS 180-4), used only to verify firmware-manifest blob
 * hashes against the machine-captured manifest. No kernel CNG dependency;
 * host-tested against the standard empty-string and "abc" test vectors.
 * ---------------------------------------------------------------------
 */
struct apple_bcm_wifi_sha256_context {
    uint32_t state[8];
    uint64_t total_length;
    uint8_t buffer[64];
    size_t buffered;
};

void AppleBcmWifiSha256Init(struct apple_bcm_wifi_sha256_context *Context);
void AppleBcmWifiSha256Update(struct apple_bcm_wifi_sha256_context *Context,
                              const void *Data, size_t Length);
void AppleBcmWifiSha256Final(struct apple_bcm_wifi_sha256_context *Context,
                             uint8_t Digest[32]);
/* Case-insensitive compare of Digest against a 64-character hex string. */
int AppleBcmWifiSha256DigestMatchesHex(const uint8_t Digest[32],
                                       const char *Hex64);

/*
 * ---------------------------------------------------------------------
 * Firmware/NVRAM/CLM/TXCAP/calibration manifest consumption, per the
 * schema in integration/hardware/wireless/j414s-bcm4388-manifest.example.json
 * and enforced offline by tools/validate-apple-bcm-wireless-firmware.py.
 * This is a from-scratch, bounded, allocation-free JSON-subset parser
 * (kernel pool is never involved in the Core layer); AppleBcmWifi.c owns
 * reading the manifest file and each blob file from disk and calls into
 * this module only with buffers it already holds.
 * ---------------------------------------------------------------------
 */
#define APPLE_BCM_WIFI_MANIFEST_MAX_PATH 260u
#define APPLE_BCM_WIFI_MANIFEST_MAX_NAME 96u
#define APPLE_BCM_WIFI_MANIFEST_FIELD 24u
#define APPLE_BCM_WIFI_MANIFEST_SHA256_HEX 65u
#define APPLE_BCM_WIFI_MANIFEST_ERROR_MAX 128u

enum apple_bcm_wifi_manifest_role {
    APPLE_BCM_WIFI_ROLE_WIFI_FIRMWARE = 0,
    APPLE_BCM_WIFI_ROLE_WIFI_NVRAM,
    APPLE_BCM_WIFI_ROLE_WIFI_CLM,
    APPLE_BCM_WIFI_ROLE_WIFI_TXCAP,
    APPLE_BCM_WIFI_ROLE_WIFI_CALIBRATION_MSF,
    APPLE_BCM_WIFI_ROLE_WIFI_SIGNATURE,
    APPLE_BCM_WIFI_ROLE_BLUETOOTH_FIRMWARE,
    APPLE_BCM_WIFI_ROLE_BLUETOOTH_PTB,
    APPLE_BCM_WIFI_ROLE_BLUETOOTH_TAURUS_BF_CALIBRATION,
    APPLE_BCM_WIFI_ROLE_BLUETOOTH_TAURUS_CALIBRATION,
    APPLE_BCM_WIFI_MANIFEST_ROLE_COUNT
};

/* wifi_signature is the only optional role; everything else (9 roles) is
 * required, matching REQUIRED_ROLES/OPTIONAL_ROLES in
 * tools/validate-apple-bcm-wireless-firmware.py. */
#define APPLE_BCM_WIFI_ROLE_IS_OPTIONAL(role) \
    ((role) == APPLE_BCM_WIFI_ROLE_WIFI_SIGNATURE)

struct apple_bcm_wifi_manifest_file {
    int present;
    char path[APPLE_BCM_WIFI_MANIFEST_MAX_PATH];
    char source_name[APPLE_BCM_WIFI_MANIFEST_MAX_NAME];
    char sha256_hex[APPLE_BCM_WIFI_MANIFEST_SHA256_HEX];
};

struct apple_bcm_wifi_manifest {
    int schema_version;
    char machine_target[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char machine_compatible[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char machine_board_type[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char pci_wifi[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char pci_bluetooth[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char pci_chip[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char otp_wifi_chip_revision[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char otp_wifi_module[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char otp_wifi_vendor[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char otp_wifi_version[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char otp_antenna_sku[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char otp_bluetooth_stepping[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char otp_bluetooth_vendor[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char firmware_source_wifi_family[APPLE_BCM_WIFI_MANIFEST_MAX_NAME];
    struct apple_bcm_wifi_manifest_file
        files[APPLE_BCM_WIFI_MANIFEST_ROLE_COUNT];
};

/* Optional live-ADT machine identity passed by the Windows driver so any
 * Broadcom MacBook board whose live ADT target-type + brcm,board-type /
 * module-instance matches the staged manifest is admitted dynamically. */
struct apple_bcm_wifi_adt_identity {
    char target[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char compatible[APPLE_BCM_WIFI_MANIFEST_FIELD];
    char board_type[APPLE_BCM_WIFI_MANIFEST_FIELD];
};

/* Parses and validates Json[0..JsonLength) against the schema-2 contract
 * (identity fields, OTP field patterns, firmware_source.wifi_family
 * derivation, and per-role source_name conventions for the Wi-Fi roles).
 * On failure, writes a NUL-terminated diagnostic into Error (if non-NULL)
 * and returns 0; the caller must not trust *Out. This function does not
 * touch a filesystem or verify blob hashes -- see
 * AppleBcmWifiManifestVerifyRole for that, which the caller drives once
 * per role after reading the role's file into memory. */
int AppleBcmWifiManifestParse(const char *Json, size_t JsonLength,
                              struct apple_bcm_wifi_manifest *Out,
                              char *Error, size_t ErrorSize);
int AppleBcmWifiManifestParseForMachine(
    const char *Json, size_t JsonLength,
    const struct apple_bcm_wifi_adt_identity *LiveMachine,
    struct apple_bcm_wifi_manifest *Out, char *Error, size_t ErrorSize);
/* Convenience accessor mirroring the Python validator's role lookup. */
const struct apple_bcm_wifi_manifest_file *AppleBcmWifiManifestGetFile(
    const struct apple_bcm_wifi_manifest *Manifest,
    enum apple_bcm_wifi_manifest_role Role);
/* Hashes Data[0..DataLength) and compares against File->sha256_hex. */
int AppleBcmWifiManifestVerifyRole(
    const struct apple_bcm_wifi_manifest_file *File, const void *Data,
    size_t DataLength);

/*
 * ---------------------------------------------------------------------
 * Broadcom FIL/IOVAR command builders, cited from linux/drivers/net/
 * wireless/broadcom/brcm80211/brcmfmac/{fwil.h,fwil.c,fwil_types.h,
 * brcmu_wifi.h}. These build the exact byte payload brcmf_fil_cmd_data_set
 * / brcmf_fil_iovar_data_set send over the msgbuf IOCTL channel; they do
 * not themselves touch a ring or a device. Only the primary interface
 * (bsscfgidx 0) is modeled, which collapses brcmf_fil_bsscfg_data_set to
 * a plain iovar per fwil.c's own bsscfgidx==0 fast path.
 * ---------------------------------------------------------------------
 */
#define APPLE_BCM_WIFI_C_GET_VERSION 1u
#define APPLE_BCM_WIFI_C_UP 2u
#define APPLE_BCM_WIFI_C_DOWN 3u
#define APPLE_BCM_WIFI_C_SET_INFRA 20u
#define APPLE_BCM_WIFI_C_SET_AUTH 22u
#define APPLE_BCM_WIFI_C_SET_SSID 26u
/* fwil.h:40. The direct scan command; the ONLY thing this driver uses it for
 * is the scan ABORT (brcmf_notify_escan_complete's fw_abort arm,
 * cfg80211.c:869-878, sends the request==NULL scan-params body as
 * BRCMF_C_SCAN). See AppleBcmWifiBuildScanAbort() in AppleBcmWifiScanCore.h. */
#define APPLE_BCM_WIFI_C_SCAN 50u
#define APPLE_BCM_WIFI_C_DISASSOC 52u
#define APPLE_BCM_WIFI_C_SET_PM 86u
#define APPLE_BCM_WIFI_C_SET_SCB_AUTHORIZE 121u
#define APPLE_BCM_WIFI_C_SET_WSEC 134u
#define APPLE_BCM_WIFI_C_SET_FAKEFRAG 219u
#define APPLE_BCM_WIFI_C_GET_VAR 262u
#define APPLE_BCM_WIFI_C_SET_VAR 263u
#define APPLE_BCM_WIFI_C_SET_WSEC_PMK 268u

#define APPLE_BCM_WIFI_WSEC_WEP_ENABLED 0x0001u
#define APPLE_BCM_WIFI_WSEC_TKIP_ENABLED 0x0002u
#define APPLE_BCM_WIFI_WSEC_AES_ENABLED 0x0004u
#define APPLE_BCM_WIFI_WSEC_SWFLAG 0x0008u

#define APPLE_BCM_WIFI_WPA_AUTH_DISABLED 0x0000u
#define APPLE_BCM_WIFI_WPA_AUTH_UNSPECIFIED 0x0002u
#define APPLE_BCM_WIFI_WPA_AUTH_PSK 0x0004u
#define APPLE_BCM_WIFI_WPA2_AUTH_UNSPECIFIED 0x0040u
#define APPLE_BCM_WIFI_WPA2_AUTH_PSK 0x0080u
#define APPLE_BCM_WIFI_WPA2_AUTH_1X_SHA256 0x1000u
#define APPLE_BCM_WIFI_WPA2_AUTH_PSK_SHA256 0x8000u
#define APPLE_BCM_WIFI_WPA3_AUTH_SAE_PSK 0x40000u

/* "auth" values, brcmf_set_auth_type() (cfg80211.c:1631-1649): 0 open
 * system, 1 shared key, 2 automatic, 3 SAE. Sent as the direct
 * BRCMF_C_SET_AUTH command here (bsscfgidx 0 collapses the bsscfg iovar,
 * fwil.c:259). */
#define APPLE_BCM_WIFI_AUTH_OPEN_SYSTEM 0u
#define APPLE_BCM_WIFI_AUTH_SHARED_KEY 1u
#define APPLE_BCM_WIFI_AUTH_AUTOMATIC 2u
#define APPLE_BCM_WIFI_AUTH_SAE 3u

#define APPLE_BCM_WIFI_SSID_MAX_LEN 32u
#define APPLE_BCM_WIFI_PSK_MAX_LEN 64u

/*
 * struct brcmf_wsec_pmk_le (fwil_types.h:795-801):
 *     __le16 key_len; __le16 flags; u8 key[256]; __le16 opt_len;
 * 262 bytes, and brcmf_set_wsec() (cfg80211.c:1357-1384) ALWAYS sends
 * sizeof(pmk) -- the whole 262 -- as BRCMF_C_SET_WSEC_PMK, whatever key_len
 * says. The 132-byte shape this driver used through 0.72.0.0 was mainline's
 * OLD struct (key[128], no opt_len); the Asahi tree that actually drives
 * Apple firmware grew key[] to BRCMF_WSEC_MAX_SAE_PASSWORD_LEN == 256
 * (fwil_types.h:76) so the same command can carry an SAE passphrase.
 *
 * flags: BRCMF_WSEC_PASSPHRASE (BIT(0), fwil_types.h:74) marks the key
 * material as a passphrase rather than a raw PMK. The wcc (Apple) vendor
 * dispatch sends the SAE password exactly this way:
 * brcmf_wcc_set_sae_pwd() -> brcmf_set_wsec(ifp, pwd, len,
 * BRCMF_WSEC_PASSPHRASE) (wcc/core.c:16-21).
 */
#define APPLE_BCM_WIFI_WSEC_PMK_LE_SIZE 262u
#define APPLE_BCM_WIFI_WSEC_PASSPHRASE 0x0001u
#define APPLE_BCM_WIFI_SAE_PASSWORD_MAX_LEN 256u
/* struct brcmf_wsec_sae_pwd_le (fwil_types.h:809-812): __le16 key_len;
 * u8 key[256]; -- the "sae_password" iovar body, cyw vendor path only
 * (cyw/core.c:27-51). */
#define APPLE_BCM_WIFI_SAE_PWD_LE_SIZE 258u

/* struct brcmf_scb_val_le (fwil_types.h:815-818): __le32 val; u8 ea[6];
 * sizeof == 12 with the trailing alignment pad, and
 * brcmf_cfg80211_disconnect() sends sizeof(scbval) (cfg80211.c:2388-2390). */
#define APPLE_BCM_WIFI_SCB_VAL_LE_SIZE 12u
/* IEEE 802.11 reason code 3, "deauthenticated because sending STA is
 * leaving" -- the default when the caller has no better reason. */
#define APPLE_BCM_WIFI_REASON_DEAUTH_LEAVING 3u

/* "mfp" iovar values, fwil_types.h:178-180, written by brcmf_set_key_mgmt()
 * from the RSNE's RSN capabilities (cfg80211.c:1987-2010): MFPR (bit 6) ->
 * REQUIRED, else MFPC (bit 7) -> CAPABLE, else NONE. */
#define APPLE_BCM_WIFI_MFP_NONE 0u
#define APPLE_BCM_WIFI_MFP_CAPABLE 1u
#define APPLE_BCM_WIFI_MFP_REQUIRED 2u

/*
 * WHICH VENDOR BRANCH THE FIRMWARE IS. brcmfmac dispatches a small set of
 * operations by fwvid; the one that matters to these builders is how the SAE
 * password reaches the chip (brcmf_fwvid_set_sae_password):
 *
 *   WCC (Apple-branch firmware, what every Apple OTP part loads):
 *       BRCMF_C_SET_WSEC_PMK carrying the 262-byte brcmf_wsec_pmk_le with
 *       flags = BRCMF_WSEC_PASSPHRASE (wcc/core.c:16-21).
 *   CYW (Cypress/Infineon branch): the "sae_password" iovar carrying the
 *       258-byte brcmf_wsec_sae_pwd_le (cyw/core.c:27-51).
 *
 * BCM4388 with Apple firmware is WCC; CYW is kept only so the selector is a
 * decision rather than an assumption baked into the byte stream.
 */
enum apple_bcm_wifi_fw_vendor {
    APPLE_BCM_WIFI_FW_VENDOR_WCC = 0,
    APPLE_BCM_WIFI_FW_VENDOR_CYW = 1,
};

enum apple_bcm_wifi_security {
    APPLE_BCM_WIFI_SECURITY_OPEN = 0,
    /*
     * FIRMWARE-OFFLOADED supplicant: sup_wpa=1 plus the PSK pushed to the
     * chip, which is brcmfmac's model when BRCMF_FEAT_FWSUP is present. This
     * is NOT the model WiFiCx uses -- see _WPA2_PSK_HOST below -- and it is
     * kept only because the builder and its tests document the contrast, and
     * because a future AP/P2P role might want it.
     */
    APPLE_BCM_WIFI_SECURITY_WPA2_PSK,
    APPLE_BCM_WIFI_SECURITY_WPA3_SAE,
    /*
     * ==================================================================
     * WPA2-PSK WITH THE **HOST** SUPPLICANT. THIS IS THE WINDOWS MODEL.
     * ==================================================================
     *
     * The choice between this and the firmware offload above was the open
     * question in README.md, and the WDK settles it. Three independent facts,
     * all from the pinned WDK's own headers:
     *
     *   1. WDI_TASK_CONNECT's parameter container carries authentication and
     *      cipher SELECTORS and no key material of any kind
     *      (TlvGenerated_.hpp:3995). There is nowhere in a connect request to
     *      put a PSK or a PMK.
     *   2. Keys arrive afterwards, separately, in WDI_SET_ADD_CIPHER_KEYS
     *      (message id 29), whose container is nothing but key bytes
     *      (TlvGenerated_.hpp:4359-4401). A driver that had given the PSK to
     *      firmware would have nothing to do with them.
     *   3. WIFI_ADAPTER_WAKE_CAPABILITIES declares FourWayHandshakeRequest --
     *      a wake reason. The device WAKES THE HOST to run the handshake,
     *      which is only meaningful if the host owns it.
     *
     * So Windows runs the 4-way handshake and pushes the derived PTK/GTK
     * down; the firmware must be told the cipher and AKM but must NOT be
     * given the passphrase, and must NOT be put into supplicant mode.
     *
     * The sequence is brcmfmac's connect minus exactly the offload steps: no
     * "sup_wpa" = 1, no BRCMF_C_SET_WSEC_PMK. Keys are programmed later by
     * AppleBcmWifiBuildAddCipherKeyOp().
     */
    APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST,
    /*
     * 802.1X Enterprise with the Windows host supplicant (WPA2-Enterprise and
     * WPA3-Enterprise 128-bit): Windows runs EAP + 4-way handshake over 0x888E
     * EAPOL and pushes PTK/GTK/IGTK via WDI_SET_ADD_CIPHER_KEYS.
     *   - WPA2_ENTERPRISE_HOST:        wpa_auth = 0x0040 (AKM 00-0F-AC:01)
     *   - WPA2_ENTERPRISE_SHA256_HOST: wpa_auth = 0x1000 (AKM 00-0F-AC:05)
     */
    APPLE_BCM_WIFI_SECURITY_WPA2_ENTERPRISE_HOST,
    APPLE_BCM_WIFI_SECURITY_WPA2_ENTERPRISE_SHA256_HOST,
};

#define APPLE_BCM_WIFI_SECURITY_IS_HOST_RSN(s) \
    ((s) == (uint8_t)APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST || \
     (s) == (uint8_t)APPLE_BCM_WIFI_SECURITY_WPA2_ENTERPRISE_HOST || \
     (s) == (uint8_t)APPLE_BCM_WIFI_SECURITY_WPA2_ENTERPRISE_SHA256_HOST)

/* One IOVAR/FIL command ready to submit over the msgbuf IOCTL channel:
 * Command is a BRCMF_C_* id (SET_VAR for a named iovar, or a direct
 * command id such as SET_INFRA); Payload/PayloadLength is the exact byte
 * buffer to place at the IOCTL request's data pointer. */
/* 272 (0.73.0.0; was 192, before that 160). The sizing member is now the cyw
 * "sae_password" iovar: 13 name bytes plus the 258-byte
 * brcmf_wsec_sae_pwd_le = 271. The 262-byte SET_WSEC_PMK body and a
 * worst-case "wpaie" (6 name bytes + a 257-byte IE = 263) fit under the same
 * roof, as does the 192-byte bound's original tenant, "wsec_key" (9 + 164). */
#define APPLE_BCM_WIFI_IOVAR_MAX_PAYLOAD 272u

struct apple_bcm_wifi_iovar_op {
    uint32_t command;
    uint16_t payload_length;
    uint8_t payload[APPLE_BCM_WIFI_IOVAR_MAX_PAYLOAD];
};

/*
 * ---------------------------------------------------------------------
 * THE EXTENDED JOIN IS VERSIONED, AND THE VERSION IS THE FIRMWARE'S CALL
 * (0.73.0.0, audit W4-1).
 * ---------------------------------------------------------------------
 *
 * brcmfmac negotiates the join/assoc struct shape at feature time
 * (feature.c:363-392): the "join_ver" iovar's major picks it directly; when
 * that iovar does not exist, "wlc_ver" decides -- wlc major >= 17 (or the
 * enumerated 14.2/14.4/16.1+ branches) means v1, else v0
 * (feature.c:26-35,375-385). The two wire shapes (fwil_types.h:721-734):
 *
 *   v0  brcmf_ext_join_params_le:
 *       ssid_le(36) + join_scan_params_le(20) + assoc_params_le(12+2n)
 *   v1  brcmf_ext_join_params_v1_le:
 *       __le16 version=1; u16 pad;
 *       ssid_le(36) + join_scan_params_le(20) + assoc_params_V1_le(16+2n)
 *       where assoc v1 prepends __le16 version=1; __le16 flags to the v0
 *       assoc fields (fwil_types.h:607-624), and BOTH version fields are
 *       set to 1 (join_param.c brcmf_get_struct_for_connect_v1).
 *
 * Body sizes as this driver emits them -- chanspec_num 0 with one zeroed
 * chanspec_list slot, the same convention the pinned v0 layout has always
 * used:
 */
#define APPLE_BCM_WIFI_EXT_JOIN_V0_BODY_BYTES 70u
#define APPLE_BCM_WIFI_EXT_JOIN_V1_BODY_BYTES 78u

/*
 * THE SET_SSID FALLBACK. brcmf_cfg80211_connect() does not treat a rejected
 * "join" iovar as fatal: it strips the scan half off the ext-join struct and
 * sends the remainder -- brcmf_join_params{_v1}: ssid_le + assoc params --
 * as the direct BRCMF_C_SET_SSID command (cfg80211.c:2341-2356,
 * join_param.c brcmf_get_join_from_ext_join_v0/v1). Older firmware without
 * the iovar still associates that way. Sizes with chanspec_num == 0 (no
 * trailing chanspec, exactly the reference's struct_size arithmetic):
 */
#define APPLE_BCM_WIFI_JOIN_FALLBACK_V0_BYTES 48u
#define APPLE_BCM_WIFI_JOIN_FALLBACK_V1_BYTES 52u

/*
 * Builds the BRCMF_C_SET_SSID fallback op for the negotiated JoinVersion
 * (0 or 1; anything else is refused). Returns 1 and fills *Op, or 0.
 *
 * WIRING FLAG: issuing this belongs AFTER a version-rejected "join" iovar,
 * which is runtime sequencing in AppleBcmWifiHardware.c/Wdi.c (the iovar-op
 * runner would need to distinguish "join failed, fall back" from "connect
 * failed"). This module only guarantees the bytes are right.
 */
int AppleBcmWifiBuildJoinFallbackOp(const uint8_t *Ssid, size_t SsidLength,
                                    const uint8_t Bssid[6], int HaveBssid,
                                    uint8_t JoinVersion,
                                    struct apple_bcm_wifi_iovar_op *Op);

/*
 * Options for the versioned connect-sequence builder.
 *
 *   join_version   the negotiated join struct version (see above): 0 or 1.
 *   vendor         enum apple_bcm_wifi_fw_vendor; selects how an SAE
 *                  password is delivered. WCC is the Apple default.
 *   ie             the association security IE exactly as the supplicant
 *                  built it -- the RSNE (id 48) for WPA2/WPA3, or the WPA
 *                  vendor IE -- INCLUDING its 2-byte TLV header, or NULL.
 *                  Forwarded verbatim as the "wpaie" iovar
 *                  (cfg80211.c:2199-2217) so firmware puts the host's exact
 *                  RSNE in its (re)assoc request; without it firmware
 *                  synthesizes one from wsec/wpa_auth and an AP that
 *                  RSNE-matches (MFP bits, PMKID, AKM order) refuses the
 *                  association. When the IE is an RSNE its RSN-capability
 *                  bits also yield the "mfp" iovar (cfg80211.c:1965-2010),
 *                  without which an MFP-REQUIRED AP is unjoinable.
 *   ie_length      bytes at ie, 0..257.
 *   mfp_hint       0, or nonzero when the OS asked for 802.11w on this
 *                  connection (WDI_CONNECTION_SETTINGS.MFPEnabled,
 *                  TlvGenerated_.hpp:1799: "802.11w capabilities must be
 *                  advertised only if this is TRUE"). A nonzero hint RAISES
 *                  the RSNE-derived mfp value to at least
 *                  APPLE_BCM_WIFI_MFP_CAPABLE -- including when the IE is
 *                  absent or carries no RSN-capability field -- and never
 *                  lowers REQUIRED. brcmfmac has no such input because
 *                  cfg80211 encodes the request purely in the RSNE; WDI
 *                  carries it out-of-band as well, and honoring only the
 *                  IE would ignore an explicit OS instruction.
 */
struct apple_bcm_wifi_connect_options {
    uint8_t join_version;
    uint8_t vendor;
    uint8_t mfp_hint; /* 0 = none, 1 = CAPABLE, 2 = REQUIRED */
    const uint8_t *ie;
    size_t ie_length;
    uint8_t have_bip_suite;
    uint8_t bip_suite[4];
};

/* Worst case the versioned builder can emit: wpaie, infra, auth, wsec, mfp,
 * bip, wpa_auth, sup_wpa, wpaie-clear (SAE), password/PMK, join = 11; 12
 * leaves slack for the next audit finding rather than none. */
#define APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS 12u

/*
 * The "mfp" value AppleBcmWifiBuildConnectSequenceEx will program for a
 * given association security IE, exposed so the WDI layer can RECORD what
 * the firmware was told and report the same negotiation back in the
 * association result (MulticastMgmtCipherAlgorithm) instead of guessing.
 * Returns APPLE_BCM_WIFI_MFP_{NONE,CAPABLE,REQUIRED}, or -1 when the IE is
 * not an RSNE or ends before the RSN capabilities (the reference's
 * skip_mfp_config, cfg80211.c:1962-1985 -- "emit no mfp op", not an error).
 */
int AppleBcmWifiDeriveMfpFromIe(const uint8_t *Ie, size_t IeLength);

/*
 * Fills a sequence of IOVAR ops implementing the real brcmfmac connect
 * order (cfg80211.c brcmf_cfg80211_connect): wpaie, infra, auth type, wsec,
 * mfp (when an RSNE was supplied), wpa_auth, sup_wpa + password/PMK for the
 * offloaded modes, then the extended join in the NEGOTIATED version.
 * Returns the number of ops written into Ops (capacity MaxOps), or 0 on an
 * unsupported/invalid combination.
 *
 * Options may be NULL: that is join v0, vendor WCC, no IE -- exactly what
 * the legacy wrapper below passes.
 */
size_t AppleBcmWifiBuildConnectSequenceEx(
    const uint8_t *Ssid, size_t SsidLength, const uint8_t Bssid[6],
    int HaveBssid, enum apple_bcm_wifi_security Security,
    const uint8_t *Psk, size_t PskLength,
    const struct apple_bcm_wifi_connect_options *Options,
    struct apple_bcm_wifi_iovar_op *Ops, size_t MaxOps);

/*
 * The pre-0.73 signature, kept because AppleBcmWifiWdi.c calls it. It is
 * AppleBcmWifiBuildConnectSequenceEx with NULL Options: join v0, vendor
 * WCC, no RSNE.
 *
 * WIRING FLAG (audit W4-1/W4-5): AppleBcmWifiWdi.c should move to the Ex
 * builder with (a) the join version negotiated from the "join_ver"/"wlc_ver"
 * iovars -- a query AppleBcmWifiHardware.c has to issue once at init,
 * alongside the BRCMF_C_GET_VERSION it already sends -- and (b) the RSNE
 * from WDI_TLV_CONNECT_PARAMETERS, so RSNE-matched and MFP-required APs
 * become joinable. Until then this wrapper preserves today's behavior:
 * v0 join, no wpaie/mfp.
 */
size_t AppleBcmWifiBuildConnectSequence(
    const uint8_t *Ssid, size_t SsidLength, const uint8_t Bssid[6],
    int HaveBssid, enum apple_bcm_wifi_security Security,
    const uint8_t *Psk, size_t PskLength,
    struct apple_bcm_wifi_iovar_op *Ops, size_t MaxOps);

/*
 * Disconnect: BRCMF_C_DISASSOC carrying struct brcmf_scb_val_le { __le32
 * val = reason code; u8 ea[6] = BSSID; } -- 12 bytes with the tail pad --
 * exactly as brcmf_cfg80211_disconnect() sends it (cfg80211.c:2386-2390).
 * Restored by 0.73.0.0 (audit W4-6): the empty-payload form told firmware
 * neither WHO to deauthenticate nor WHY, so the AP-side deauth carried a
 * garbage reason.
 *
 * Bssid may be NULL (all-zero ea) when the caller does not know the peer;
 * the reference always knows it (profile->bssid).
 */
/*
 * Build a "cur_etheraddr" SET op (name + 6 raw MAC bytes, C_SET_VAR). Used by
 * the DOT11_RESET / SET_ADAPTER_CONFIGURATION per-port MAC path; the six bytes
 * are copied verbatim, never integer-converted. Op must be zeroed by the
 * caller.
 */
void BuildSetMacAddressOp(struct apple_bcm_wifi_iovar_op *Op,
                          const uint8_t mac[6]);

void AppleBcmWifiBuildDisconnectOpEx(struct apple_bcm_wifi_iovar_op *Op,
                                     const uint8_t Bssid[6],
                                     uint16_t ReasonCode);

/* Legacy signature (AppleBcmWifiWdi.c calls it): DISASSOC with reason 3
 * (DEAUTH_LEAVING) and a zero ea.
 * WIRING FLAG: Wdi.c's disconnect/reset handlers should pass
 * wdi->ConnectBssid and the WDI-supplied Disassociation reason through
 * AppleBcmWifiBuildDisconnectOpEx instead. */
void AppleBcmWifiBuildDisconnectOp(struct apple_bcm_wifi_iovar_op *Op);

/*
 * ---------------------------------------------------------------------
 * CIPHER KEY PROGRAMMING -- the host-supplicant half of the association.
 * ---------------------------------------------------------------------
 *
 * Ported from brcmf_cfg80211_add_key() (cfg80211.c:2549-2704) and
 * send_key_to_dongle() (cfg80211.c), which converts struct brcmf_wsec_key to
 * struct brcmf_wsec_key_le and sends it as the "wsec_key" iovar.
 *
 * The wire struct is fwil_types.h's brcmf_wsec_key_le, and its layout is
 * load-bearing because it is full of explicit padding that the firmware reads
 * positionally:
 *
 *     offset  size  field
 *          0     4  index          key index (0..5)
 *          4     4  len            key length in bytes
 *          8    32  data           key material (WLAN_MAX_KEY_LEN == 32)
 *         40    72  pad_1[18]
 *        112     4  algo           CRYPTO_ALGO_*
 *        116     4  flags          BRCMF_PRIMARY_KEY (1 << 1) or 0
 *        120    12  pad_2[3]
 *        132     4  iv_initialized
 *        136     4  pad_3
 *        140     4  rxiv.hi
 *        144     2  rxiv.lo
 *        146     2  (tail padding of the anonymous rxiv struct)
 *        148     8  pad_4[2]
 *        156     6  ea             peer MAC, pairwise keys only
 *        162     2  (tail padding)
 *        164        total
 *
 * THE PAIRWISE/GROUP DISTINCTION IS NOT A FLAG, IT IS TWO CONVENTIONS AT
 * ONCE, and getting either half wrong installs a working-looking key that
 * decrypts nothing:
 *
 *   pairwise  ea = the peer's MAC, flags = 0
 *   group     ea = all zero,       flags = BRCMF_PRIMARY_KEY
 *
 * brcmfmac expresses this as `ext_key` (cfg80211.c:2585-2601): a key with a
 * mac_addr that is not a WEP cipher is an "ext key", it gets the MAC copied
 * into ea, and it does NOT get BRCMF_PRIMARY_KEY. Everything else does.
 *
 * The RSC (receive sequence counter) is six bytes on the wire and is
 * unpacked into rxiv exactly as cfg80211.c:2603-2613 does -- note the byte
 * order, which is neither plain LE nor plain BE over the six bytes:
 *     hi = seq[5]<<24 | seq[4]<<16 | seq[3]<<8 | seq[2]
 *     lo = seq[1]<<8  | seq[0]
 * and iv_initialized is set only when a 6-byte RSC was supplied.
 */
#define APPLE_BCM_WIFI_WSEC_KEY_LE_SIZE 164u
#define APPLE_BCM_WIFI_MAX_KEY_LEN 32u
#define APPLE_BCM_WIFI_MAX_DEFAULT_KEYS 6u
#define APPLE_BCM_WIFI_PRIMARY_KEY 0x2u /* BRCMF_PRIMARY_KEY, fwil_types.h:79 */

/* brcmu_wifi.h:210-223. Only the ones this driver can honestly claim are
 * named; the rest exist so an unexpected value is not silently coerced.
 *
 * THE IGTK HAS NO ALGO OF ITS OWN (0.99.0.0). brcmfmac programs the
 * 802.11w BIP-CMAC-128 integrity group key as a plain wsec_key with
 * algo CRYPTO_ALGO_AES_CCM -- cfg80211.c's WLAN_CIPHER_SUITE_AES_CMAC arm
 * (case WLAN_CIPHER_SUITE_AES_CMAC: key->algo = CRYPTO_ALGO_AES_CCM;
 * val = AES_ENABLED) -- at key index 4 or 5, with the group-key
 * conventions (ea zero, BRCMF_PRIMARY_KEY). The GCM/CMAC-256 constants
 * below are transcribed for completeness (brcmu_wifi.h:218-223) but the
 * builder still refuses them: the reference gates them behind
 * BRCMF_FEAT_GCMP and this driver has never proven that feature on Apple
 * firmware. */
#define APPLE_BCM_WIFI_CRYPTO_ALGO_OFF 0u
#define APPLE_BCM_WIFI_CRYPTO_ALGO_WEP1 1u
#define APPLE_BCM_WIFI_CRYPTO_ALGO_TKIP 2u
#define APPLE_BCM_WIFI_CRYPTO_ALGO_WEP128 3u
#define APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM 4u
#define APPLE_BCM_WIFI_CRYPTO_ALGO_AES_GCM 14u
#define APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM256 15u
#define APPLE_BCM_WIFI_CRYPTO_ALGO_AES_GCM256 16u
#define APPLE_BCM_WIFI_CRYPTO_ALGO_BIP_CMAC256 17u
#define APPLE_BCM_WIFI_CRYPTO_ALGO_BIP_GMAC 18u
#define APPLE_BCM_WIFI_CRYPTO_ALGO_BIP_GMAC256 19u

enum apple_bcm_wifi_key_kind {
    APPLE_BCM_WIFI_KEY_PAIRWISE = 0,
    APPLE_BCM_WIFI_KEY_GROUP = 1,
};

/*
 * Builds the "wsec_key" iovar op for one key.
 *
 * KeyIndex   0..5 (BRCMF_MAX_DEFAULT_KEYS, cfg80211.h:90)
 * KeyData    KeyLength bytes, 1..32
 * Algo       APPLE_BCM_WIFI_CRYPTO_ALGO_*
 * Kind       pairwise or group; decides ea and BRCMF_PRIMARY_KEY per above
 * PeerMac    required for pairwise, ignored for group
 * Rsc        NULL, or exactly 6 bytes
 *
 * Returns 1 and fills *Op, or 0 on any invalid combination -- including a
 * pairwise key with no peer MAC, an all-zero peer MAC for a pairwise key, and
 * a multicast peer MAC, each of which would install a key the firmware
 * accepts and never uses.
 */
int AppleBcmWifiBuildAddCipherKeyOp(uint32_t KeyIndex, const uint8_t *KeyData,
                                    size_t KeyLength, uint32_t Algo,
                                    enum apple_bcm_wifi_key_kind Kind,
                                    const uint8_t PeerMac[6],
                                    const uint8_t *Rsc, size_t RscLength,
                                    struct apple_bcm_wifi_iovar_op *Op);

int AppleBcmWifiBuildDeleteCipherKeyOp(uint32_t KeyIndex,
                                       enum apple_bcm_wifi_key_kind Kind,
                                       const uint8_t PeerMac[6],
                                       struct apple_bcm_wifi_iovar_op *Op);



/*
 * ---------------------------------------------------------------------
 * FIRMWARE EVENT MASK -- "event_msgs".
 * ---------------------------------------------------------------------
 *
 * WHY THIS EXISTS AT ALL. Until 0.32.0.0 this driver NEVER set event_msgs,
 * so whatever the firmware image defaults to was what it got. brcmfmac sets
 * it explicitly at every attach: brcmf_fweh_activate_events() (fweh.c) walks
 * its handler table, sets one bit per event it has a handler for, adds
 * BRCMF_E_IF unconditionally, and writes the bitmask with the "event_msgs"
 * iovar. Relying on a firmware default for the events the driver's entire
 * connect and scan state machine is built on is an unproven assumption of
 * exactly the kind this project does not keep.
 *
 * AND IT DISARMS A LANDMINE BY CONSTRUCTION. BRCMF_E_PSK_SUP (46) is the
 * firmware supplicant's progress event. brcmf_is_nonetwork() (cfg80211.c)
 * reads:
 *
 *     if (event == BRCMF_E_PSK_SUP &&
 *         status != BRCMF_E_STATUS_FWSUP_COMPLETED)
 *             return true;          // i.e. "connection failed"
 *
 * with NO use_fwsup guard -- so in brcmfmac any PSK_SUP event that is not a
 * completion aborts the association, whether or not the firmware supplicant
 * is the one running. This driver uses the HOST supplicant and sets
 * sup_wpa = 0, so firmware should not emit PSK_SUP at all; "should not" is
 * not a mechanism. The event is deliberately NOT enabled here, so the
 * question of what this driver would do with one cannot arise.
 *
 * The mask is a little-endian bit array indexed by event code, one bit per
 * code, exactly as Linux's setbit(a, i) writes it:
 *     mask[i / 8] |= 1 << (i % 8)
 * and its length is DIV_ROUND_UP(num_event_codes, 8) (fweh.c:358).
 *
 * THE LENGTH IS PER-VENDOR, AND 16 WAS THE WRONG VENDOR (corrected
 * 0.73.0.0, audit W4-4). num_event_codes comes from the fwvid allocation:
 * the wcc (Apple) branch declares BRCMF_WCC_E_LAST == 213 event codes
 * (wcc/core.c:14,23-34), so the mask brcmfmac writes to THIS firmware is
 * DIV_ROUND_UP(213, 8) == 27 bytes. The 16 this driver used through
 * 0.72.0.0 was sized off the base enumeration's highest code (127); a
 * 16-byte "event_msgs" set leaves bytes 16..26 of the firmware's mask AS
 * THEY WERE rather than zero -- i.e. the write did not fully replace the
 * default mask it was meant to replace.
 *
 * ONLY the events this driver actually consumes are enabled. An event with no
 * handler is not free: it costs a posted event buffer, a completion-ring
 * entry and a DPC round trip, and on this platform the DPC never runs because
 * MSI has never delivered -- so it costs a poll tick instead.
 */
#define APPLE_BCM_WIFI_EVENT_MASK_BYTES 27u
#define APPLE_BCM_WIFI_EVENT_IF 54u

/* Builds the "event_msgs" iovar op enabling exactly SET_SSID(0), DEAUTH(5),
 * DEAUTH_IND(6), DISASSOC_IND(12), LINK(16), MIC_ERROR(17), ROAM(19),
 * IF(54) and ESCAN_RESULT(69), and nothing else -- in particular NOT
 * PSK_SUP(46). DEAUTH/ROAM/MIC_ERROR were missing until 0.73.0.0 (audit
 * W4-4): an AP-initiated deauth arrived only as the later LINK-down with no
 * reason code, a firmware roam changed the BSSID under the stack silently,
 * and a TKIP MIC failure could not trigger 802.11's mandated
 * countermeasures. Returns 1 on success. */
int AppleBcmWifiBuildEventMaskOp(struct apple_bcm_wifi_iovar_op *Op);

/*
 * The same mask in the "event_msgs_ext" form: struct brcmf_eventmsgs_ext_le
 * { u8 version = 1; u8 command = EVENTMSGS_SET_MASK (3); u8 len = mask
 * bytes; u8 maxgetsize; u8 mask[]; } (fwil_types.h:1558-1592). brcmfmac
 * uses this form whenever the firmware advertises the iovar
 * (BRCMF_FEAT_EVENT_MSGS_EXT, probed by a GET of "event_msgs_ext",
 * feature.c:353; sent at fweh.c:526-533) -- the plain "event_msgs" iovar
 * caps at 128 codes, and events above 127 (the vendor extensions) can only
 * be enabled through this one. None of the nine events this driver enables
 * is above 127 yet, so the two forms currently program identical bits.
 *
 * WIRING FLAG: choosing ext-vs-plain requires the feature probe, which is a
 * live GET in AppleBcmWifi.c/Hardware.c init. Until that lands,
 * AppleBcmWifi.c keeps sending the plain form.
 */
int AppleBcmWifiBuildEventMaskExtOp(struct apple_bcm_wifi_iovar_op *Op);

/*
 * ---------------------------------------------------------------------
 * CHANSPEC DECODING -- the plumbing for band/PHY/channel publication.
 * ---------------------------------------------------------------------
 *
 * WHY THIS EXISTS AND WHY IT PUBLISHES NOTHING BY ITSELF.
 *
 * WiFiCx wants a band list (WIFI_BAND_INFO: ValidPhyTypeList,
 * ValidChannelTypes, ChannelWidthList) and a PHY list. This driver has always
 * declined to supply them on the grounds that a fabricated channel list is
 * worse than an absent one -- it invites the stack to ask for channels the
 * firmware will reject and turns a missing capability into a scan that
 * silently returns nothing. That judgement stands.
 *
 * What was missing is the other half: a way to publish what the DEVICE says.
 * The "chanspecs" iovar returns the regulatory-filtered channel list for the
 * current locale as an array of 16-bit chanspecs, so the table can be
 * MEASURED. This is the decoder; the caller queries the iovar, decodes each
 * entry, and publishes only what came back. A failed query yields zero
 * entries and nothing is published -- fail-closed by construction.
 *
 * ==========================================================================
 * THERE ARE TWO CHANSPEC ENCODINGS AND THEY ARE NOT COMPATIBLE. (Corrected
 * 2026-08-05, second pass.)
 * ==========================================================================
 *
 * A first version of this decoder was written against the WL_CHANSPEC_*
 * block in brcmu_wifi.h:43-67 and WAS WRONG. That block is a MIXTURE of the
 * two encodings -- it pairs the D11AC masks (BW 0x3800, band 0xc000) with the
 * D11N bandwidth VALUES (10/20/40 = 0x0400/0x0800/0x0c00) -- which is why
 * `(chspec & WL_CHANSPEC_BW_MASK) == WL_CHANSPEC_BW_40` can never be true and
 * CHSPEC_IS40()/CHSPEC_IS10() (brcmu_wifi.h:118-119, :112-113) are
 * unreachable. That block is legacy and brcmfmac's cfg80211 path does not use
 * it to encode or decode anything, which is why nobody noticed.
 *
 * The authority is brcmu_d11.h plus brcmutil/d11.c, and brcmfmac selects
 * between the two at runtime: brcmu_d11_attach() (d11.c) installs
 * brcmu_d11n_{enc,dec}chspec when io_type == BRCMU_D11N_IOTYPE (1) and
 * brcmu_d11ac_{enc,dec}chspec otherwise, where io_type comes from
 * BRCMF_C_GET_VERSION (cfg80211.c:8587-8592).
 *
 *   D11N   (brcmu_d11.h:39-50)
 *     sideband  mask 0x0300
 *     bandwidth mask 0x0c00  10=0x0400  20=0x0800  40=0x0c00
 *     band      mask 0x3000  5G=0x1000  2G=0x2000
 *
 *   D11AC  (brcmu_d11.h:57-105)
 *     sideband  mask 0x0700
 *     bandwidth mask 0x3800  10=0x0800  20=0x1000  40=0x1800
 *                            80=0x2000 160=0x2800 320=0x0000 80+80=0x3000
 *     band      mask 0xc000  2G=0x0000  4G=0x8000  5G=0xc000  6G=0x4000
 *
 * THE COST OF THE ORIGINAL MISTAKE, STATED SO IT IS NOT REPEATED: under D11AC
 * -- which is what an 802.11ax part like the BCM4388 speaks -- a real 20 MHz
 * chanspec is 0x1000 and a real 40 MHz chanspec is 0x1800. NEITHER appeared
 * in the old table, so every ordinary channel would have decoded with an
 * unknown width, and 0x0800 (which the old table called "20 MHz") is actually
 * D11AC's 10 MHz. The capability table would have been silently wrong while
 * looking like working code.
 *
 * The io type is therefore an INPUT here, exactly as it is a field of
 * brcmu_d11inf, and an unknown io type is refused rather than defaulted --
 * fail-closed, because publishing a channel width derived from a guessed
 * encoding is the failure this whole function exists to avoid.
 *
 * WHICH ONE THIS PART USES IS NOT YET MEASURED. The BCM4388 is 802.11ax and
 * will almost certainly report D11AC, but this driver has never read
 * BRCMF_C_GET_VERSION's value on hardware, so the decoder does not assume it.
 * AppleBcmWifiHwQueryFirmwareVersion() already issues that command; wiring
 * its result into these calls is the remaining step.
 *
 * The one genuine ambiguity that survives in D11AC: BW_320 is 0x0000, which
 * is also "no bandwidth bits set". A zero bandwidth field cannot be told from
 * 320 MHz by inspecting one chanspec, so it is reported as UNKNOWN rather
 * than guessed either way. 80+80 likewise has no single contiguous width.
 */
#define APPLE_BCM_WIFI_D11N_IOTYPE 1u
#define APPLE_BCM_WIFI_D11AC_IOTYPE 2u

#define APPLE_BCM_WIFI_CHANSPEC_CHAN_MASK 0x00ffu

/* brcmu_d11.h:44-50 */
#define APPLE_BCM_WIFI_CHSPEC_D11N_BW_MASK 0x0c00u
#define APPLE_BCM_WIFI_CHSPEC_D11N_BW_10 0x0400u
#define APPLE_BCM_WIFI_CHSPEC_D11N_BW_20 0x0800u
#define APPLE_BCM_WIFI_CHSPEC_D11N_BW_40 0x0c00u
#define APPLE_BCM_WIFI_CHSPEC_D11N_BND_MASK 0x3000u
#define APPLE_BCM_WIFI_CHSPEC_D11N_BND_5G 0x1000u
#define APPLE_BCM_WIFI_CHSPEC_D11N_BND_2G 0x2000u

/* brcmu_d11.h:92-105 */
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BW_MASK 0x3800u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BW_10 0x0800u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BW_20 0x1000u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BW_40 0x1800u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BW_80 0x2000u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BW_160 0x2800u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BW_8080 0x3000u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BW_320 0x0000u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BND_MASK 0xc000u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BND_2G 0x0000u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BND_4G 0x8000u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BND_5G 0xc000u
#define APPLE_BCM_WIFI_CHSPEC_D11AC_BND_6G 0x4000u

enum apple_bcm_wifi_chanspec_band {
    APPLE_BCM_WIFI_BAND_UNKNOWN = 0,
    APPLE_BCM_WIFI_BAND_2GHZ,
    APPLE_BCM_WIFI_BAND_5GHZ,
    APPLE_BCM_WIFI_BAND_6GHZ,
};

struct apple_bcm_wifi_chanspec {
    uint16_t raw;
    uint8_t channel;
    /* enum apple_bcm_wifi_chanspec_band */
    uint8_t band;
    /* 0 when the width could not be determined -- see the BW_320 note. */
    uint16_t width_mhz;
};

/* Decodes one chanspec under the encoding named by IoType (1 = D11N,
 * anything else = D11AC, matching brcmu_d11_attach()'s own test). Returns 1
 * when the channel number and band are both meaningful; a zero channel number
 * and an unassigned band value are both refused, since either is what a
 * truncated or all-zero iovar reply looks like. width_mhz may be 0 on
 * success; that is a known-unknown, not a failure. */
int AppleBcmWifiDecodeChanspec(uint16_t Chanspec, uint32_t IoType,
                               struct apple_bcm_wifi_chanspec *Out);

/*
 * Decodes a whole "chanspecs" iovar reply: struct brcmf_chanspec_list -- a
 * little-endian __le32 count followed by that many __le32 elements, each
 * carrying one chanspec in its LOW 16 BITS (fwil_types.h:933-936;
 * brcmf_construct_chaninfo reads `(u16)le32_to_cpu(list->element[i])`,
 * cfg80211.c:7029). CORRECTED 0.74.0.0: this comment and the parser
 * previously claimed __le16 entries, a shape no firmware sends. Writes at
 * most MaxOut entries and returns the number written; returns 0 on any
 * malformed reply (short buffer, count larger than the buffer can hold, a
 * count of zero, or an IoType of 0 meaning the firmware version was never
 * read), which is the fail-closed path -- a caller that publishes only what
 * this returns cannot publish a fabricated table, nor one decoded under a
 * guessed encoding.
 */
size_t AppleBcmWifiParseChanspecList(const uint8_t *Buffer, size_t Length,
                                     uint32_t IoType,
                                     struct apple_bcm_wifi_chanspec *Out,
                                     size_t MaxOut);

/*
 * ---------------------------------------------------------------------
 * Firmware event parsing, cited from fweh.h (struct brcmf_event_msg_be /
 * BRCMF_E_* codes) and msgbuf.c (events arrive via a posted event buffer,
 * referenced by the D2H control-complete ring's APPLE_BCM_WIFI_RX_EVENT
 * notification). The wire struct is big-endian; this parses it into a
 * host-order result.
 * ---------------------------------------------------------------------
 */
#define APPLE_BCM_WIFI_EVENT_SET_SSID 0u
#define APPLE_BCM_WIFI_EVENT_DEAUTH 5u
#define APPLE_BCM_WIFI_EVENT_DEAUTH_IND 6u
#define APPLE_BCM_WIFI_EVENT_DISASSOC_IND 12u
#define APPLE_BCM_WIFI_EVENT_LINK 16u
#define APPLE_BCM_WIFI_EVENT_MIC_ERROR 17u
#define APPLE_BCM_WIFI_EVENT_ROAM 19u
#define APPLE_BCM_WIFI_EVENT_PSK_SUP 46u
#define APPLE_BCM_WIFI_EVENT_ESCAN_RESULT 69u

/* ETH_P_LINK_CTL (linux if_ether.h), the EtherType Broadcom event frames
 * carry in eth.h_proto at bytes 12..13 of the 72-byte framing. The reference
 * DOES check it -- brcmf_fweh_process_skb() refuses any frame whose protocol
 * is not this before it looks at the OUI (fweh.h:373-375; skb->protocol is
 * eth_type_trans()'s read of these exact two bytes). Until 0.73.0.0 this
 * driver validated only the OUI and subtype (audit W4-6). */
#define APPLE_BCM_WIFI_ETHER_TYPE_BRCM 0x886cu

#define APPLE_BCM_WIFI_E_STATUS_SUCCESS 0u
#define APPLE_BCM_WIFI_E_STATUS_FAIL 1u
/* [4388] brcmfmac fweh.h:122,126. An escan reports each BSS with status
 * PARTIAL and terminates the sweep with SUCCESS (or ABORT if it was cut
 * short); the terminating event carries no BSS payload. Distinguishing the
 * two is what separates "another network found" from "scan finished". */
#define APPLE_BCM_WIFI_E_STATUS_ABORT 4u
#define APPLE_BCM_WIFI_E_STATUS_PARTIAL 8u

struct apple_bcm_wifi_event {
    uint16_t version;
    uint16_t flags;
    uint32_t event_code;
    uint32_t status;
    uint32_t reason;
    int32_t auth_type;
    uint32_t data_length;
    uint8_t address[6];
    uint8_t interface_index;
    uint8_t bss_config_index;
    /*
     * The event-specific payload that follows the 72-byte framing, i.e.
     * Buffer + 72, already bounds-checked against data_length. NULL when the
     * event carries no payload. This points INTO the caller's buffer and is
     * only valid for as long as that buffer is: the completion DPC reposts the
     * event buffer to firmware the moment the handler returns, so a consumer
     * must copy anything it needs before then.
     *
     * Needed because escan results (BRCMF_E_ESCAN_RESULT) carry the entire BSS
     * description in this payload, and without it the decoded event says only
     * how many bytes were dropped on the floor.
     */
    const uint8_t *data;
};

/* Buffer must contain the full brcm event framing: a 14-byte Ethernet
 * header, the 10-byte Broadcom OUI sub-header, then the 48-byte
 * brcmf_event_msg_be body (72 bytes total) followed by event-specific
 * data. Validates the EtherType (0x886C at bytes 12..13 -- see
 * APPLE_BCM_WIFI_ETHER_TYPE_BRCM; corrected 0.73.0.0, an earlier comment
 * here claimed the reference skips this check and it does not,
 * fweh.h:373-375), the Broadcom OUI (00:10:18) and the BCM event subtype
 * (1) in the brcm_ethhdr before trusting anything. Returns 1 and fills
 * *Out on success. */
int AppleBcmWifiParseEvent(const uint8_t *Buffer, size_t Length,
                           struct apple_bcm_wifi_event *Out);

/* ==========================================================================
 * WHO DRAINS THE COMPLETION RINGS. (0.32.0.0)
 * ==========================================================================
 *
 * This driver has two drain sources -- the MSI DPC and the PASSIVE_LEVEL poll
 * timer -- and AppleBcmWifiDrainRing() is written for exactly one drainer at a
 * time. Until 0.32.0.0 the arbitration was the flag InterruptSeen: the poll
 * tick became a no-op forever the moment ONE interrupt was claimed.
 *
 * THAT IS THE BLUETOOTH BUG, IN THIS DRIVER, WAITING. AppleBcmBluetooth
 * 0.17.0.0 item 3 states the rule this violates outright: the poll "is NOT
 * stopped outright -- an interrupt path that works for command replies but
 * drops one unsolicited message would strand exactly the event this whole
 * change exists to deliver, and a stopped timer could not recover it." The
 * timer object here already implements the demotion half of that design
 * (AppleBcmWifi.c, AppleBcmWifiEvtPollTimer), and then the service function it
 * calls threw the guarantee away.
 *
 * It has never fired on this machine, and that is not a defence: MEASURED on
 * the live J414s, every telemetry record for BOTH functions of this part reads
 * InterruptCount = 0 -- MSI has never delivered a single message here -- so
 * InterruptSeen has never been TRUE and the dead branch has never been taken.
 * The first boot on which MSI half-works is the boot that loses a completion,
 * and it would present as a hang with clean counters.
 *
 * The replacement is mutual exclusion instead of permanent surrender: a single
 * busy token that either drainer claims for the length of its sweep. The DPC
 * wins ties by construction -- it runs at DISPATCH_LEVEL and the poll runs at
 * PASSIVE_LEVEL, so a poll tick that loses the token simply returns and the
 * next tick picks up whatever the DPC did not finish. A DPC that loses it (the
 * poll is mid-sweep on another processor) also returns; its work is not lost,
 * because the poll sweep in flight re-reads every ring's device-owned write
 * index before it finishes.
 *
 * This function is the decision, isolated from WDF and from the interlocked
 * primitive so it can be exhaustively host-tested. Returns non-zero when the
 * caller should proceed to drain.
 *
 *   RingsLive        the common rings exist and their TCM indices are valid
 *   FirmwareMayPost  firmware is in a state where it can have written a
 *                    completion. The poll timer proves this with HostReady --
 *                    it has no status word to consult, so the host-ready
 *                    doorbell is the only evidence available to it.
 *   TokenTaken       the busy token was successfully claimed by this caller
 *
 * Note what is deliberately NOT an input: InterruptSeen. Whether MSI has ever
 * delivered has no bearing on whether a ring that has completions in it should
 * be drained.
 */
int AppleBcmWifiPollShouldDrain(int RingsLive, int FirmwareMayPost,
                                int TokenTaken);

/* ==========================================================================
 * THE TCM APERTURE SIZING QUIRK'S PRECONDITION GATE (0.32.0.0)
 * ==========================================================================
 *
 * WHY A GATE AT ALL. 0.32.0.0 turned brcmf_pcie_attach()'s REG_BAR2_CONFIG
 * write-back on by default, which puts MMIO on the ordinary boot path of the
 * function whose BAR2 store wedged this machine on 2026-08-01 with no fault
 * code and no record. A wedge is strictly worse than an abort -- it destroys
 * the boot AND the evidence -- so the step has to be gated on conditions that
 * are checked rather than assumed.
 *
 * WHAT THE GATE IS ACTUALLY WORTH, STATED HONESTLY. It cannot make an
 * external abort survivable: an aborted MMIO read in a driver thread is a
 * bugcheck on ARM64, and no gate changes that. What it CAN do is refuse to
 * issue the access at all unless the aperture has already answered in THIS
 * boot -- which converts "m1n1's tracer says BAR0+0x2000 is the PCIe2 core on
 * macOS" into "this driver read that aperture eight times a moment ago and
 * the machine is still running".
 *
 * AND THE MARGINAL RISK IS SMALLER THAN IT LOOKS, which is the part that
 * justifies default-ON. AppleBcmWifiHwReadBar2ConfigReadOnly() ALREADY runs
 * unconditionally on every start, immediately before this, and it already
 * performs EIGHT writes to BAR0+0x2000+CONFIGADDR and EIGHT reads from
 * BAR0+0x2000+CONFIGDATA -- the same aperture, the same page, the same two
 * registers. MEASURED on start_generation 514 it returned
 * {0x19, 0x8001f, 0, 0, 2, 0, 0xe, 0} -- plausible, not all-ones -- and the
 * boot survived to publish the record. The quirk's entire marginal delta over
 * what already happens is ONE additional write, to CONFIGDATA, of the value
 * just read from it. If this aperture could wedge the machine, the driver
 * would already wedge sixteen accesses earlier, on every boot, including
 * every boot that has succeeded.
 *
 * The inputs, and what each one rules out:
 *
 *   Bar0Mapped        BAR0 is mapped at all. Rules out a MmMapIoSpace that
 *                     failed and left a NULL base.
 *   Bar0Length        the granted BAR0 length. Checked against
 *                     RequiredLength so the access is inside the resource the
 *                     arbiter actually gave us -- pure arithmetic, no bus
 *                     transaction.
 *   RequiredLength    highest byte the quirk will touch, plus one.
 *   CommandStatus     PCI config 0x04 read immediately before the first
 *                     access. Memory Space Enable (bit 1) MUST be set: BAR
 *                     decode is off without it and the endpoint claims
 *                     nothing, which is exactly the shape of a non-retiring
 *                     posted write. An all-ones value means the function has
 *                     left the bus entirely.
 *   ApertureAnswered  non-zero when the read-only REG_BAR2_CONFIG block that
 *                     ran a moment ago came back as something other than all
 *                     0xffffffff. This is the in-boot proof described above.
 *
 * Returns one of enum apple_bcm_wifi_sizing_quirk_precondition. Zero means
 * every precondition held; anything else names the first one that did not and
 * the caller MUST NOT issue the quirk.
 */
enum apple_bcm_wifi_sizing_quirk_precondition {
    APPLE_BCM_WIFI_SIZING_QUIRK_OK = 0,
    APPLE_BCM_WIFI_SIZING_QUIRK_BAR0_UNMAPPED = 1,
    APPLE_BCM_WIFI_SIZING_QUIRK_BAR0_TOO_SHORT = 2,
    /* Config space returned all-ones: the function is off the bus. */
    APPLE_BCM_WIFI_SIZING_QUIRK_CONFIG_ALL_ONES = 3,
    /* Command bit 1 clear: memory decode is disabled, so BAR0 claims nothing
     * and a store into it has no completion path AND no error path. */
    APPLE_BCM_WIFI_SIZING_QUIRK_MEMORY_DECODE_OFF = 4,
    /* The unconditional read-only pass over the same two registers came back
     * all-ones, so the aperture is not answering in this boot. */
    APPLE_BCM_WIFI_SIZING_QUIRK_APERTURE_SILENT = 5,
};

int AppleBcmWifiSizingQuirkPrecondition(int Bar0Mapped, uint32_t Bar0Length,
                                        uint32_t RequiredLength,
                                        uint32_t CommandStatus,
                                        int ApertureAnswered);

/*
 * Leaving D0, and what may touch BAR0/BAR2 afterwards.
 *
 * KMDF tears a started device down in this order (stop, remove, surprise
 * removal while in D0, rebalance, system power-off):
 *
 *   EvtDeviceD0ExitPreInterruptsDisabled -> interrupts disconnected
 *   -> EvtDeviceD0Exit(TargetState)
 *   -> the Dx IRP goes down: pci.sys moves the function to D3hot
 *   -> EvtDeviceReleaseHardware
 *
 * so ReleaseHardware runs with the function already out of D0. A BAR read
 * there is a PCIe Unsupported Request, and Apple's root complex turns an
 * Unsupported Request on a read into a synchronous external abort that kills
 * the whole guest (MEASURED: ESR 0x92000410, DFSC 0x10). Config space is
 * terminated by the root complex and stays safe in D3hot. The last point at
 * which the device is guaranteed to decode is EvtDeviceD0Exit, so that is
 * where the firmware quiesce runs, and every BAR accessor is gated shut
 * before D0Exit returns.
 *
 * Portable mirrors of WDF_POWER_DEVICE_STATE. The driver C_ASSERTs each one
 * against the WDK enum, so a host test and the driver cannot disagree.
 */
#define APPLE_BCM_WIFI_WDF_POWER_DEVICE_INVALID 0u
#define APPLE_BCM_WIFI_WDF_POWER_DEVICE_D0 1u
#define APPLE_BCM_WIFI_WDF_POWER_DEVICE_D1 2u
#define APPLE_BCM_WIFI_WDF_POWER_DEVICE_D2 3u
#define APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3 4u
#define APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3_FINAL 5u
#define APPLE_BCM_WIFI_WDF_POWER_DEVICE_PREPARE_FOR_HIBERNATION 6u

/*
 * AppleBcmWifiPlanD0Exit -- which steps EvtDeviceD0Exit runs, as flags.
 * The flags are also the order the driver runs them in, low bit first:
 *
 *   STOP_POLL  stop the poll timer and wait for a running tick.
 *   DRAIN      mark the device closing and wait for every rundown holder
 *              (an IOCTL wait in a WDI work item, the ring-service DPC, a
 *              poll tick) to leave. Nothing new can start after this.
 *   HW_STOP    mask the mailbox and stop the rings (BAR0, device in D0).
 *   QUIESCE    the release-slot F0 SSRESET: the firmware stops DMA before
 *              ReleaseHardware hands the DART back.
 *   CLOSE_GATE no BAR0/BAR2 access is issued again until D0Entry or
 *              PrepareHardware reopens it.
 *
 * Every exit stops, drains and closes: the function is about to leave D0
 * whatever the target. Every exit that powers the function down also stops
 * the rings and quiesces the firmware while it is still in D0:
 *
 *   D3Final              stop, remove, surprise removal, rebalance, and a
 *                        failed device restarting. ReleaseHardware follows
 *                        with the function already in D3hot.
 *   D1 / D2 / D3         a system sleep or hibernate, which is also what a
 *                        Fast Startup "Shut down" is (MEASURED on the J514s:
 *                        the third copy of the abort came 448 s into a boot,
 *                        during Start -> Shut down). No ReleaseHardware
 *                        follows, so nothing else would ever stop the BAR
 *                        readers, and the firmware does not survive the trip
 *                        on this platform (the function loses power, or is
 *                        reset on the way back). RESTART_ON_REENTRY says so:
 *                        when D0 comes back in this start, the driver asks
 *                        for a device restart instead of talking to a
 *                        firmware that is no longer there.
 *   PrepareForHibernation  only for a device on the hibernation path, which
 *                        must stay usable to write the image; this driver
 *                        never claims that path, so the firmware is left
 *                        alone (the gate still closes).
 *
 * A state outside the WDF enum is treated as final -- a quiesced firmware is
 * the fail-closed answer when nobody can say whether D0 comes back.
 *
 * Nothing that touches the device is planned when the device is synthetic
 * (no hardware behind the BARs) or when the gate is already closed (a
 * failed D0 entry quiesced in place and closed it); FINAL, SYNTHETIC and
 * ALREADY_CLOSED are then informational.
 */
#define APPLE_BCM_WIFI_D0_EXIT_STOP_POLL 0x0001u
#define APPLE_BCM_WIFI_D0_EXIT_DRAIN 0x0002u
#define APPLE_BCM_WIFI_D0_EXIT_HW_STOP 0x0004u
#define APPLE_BCM_WIFI_D0_EXIT_QUIESCE 0x0008u
#define APPLE_BCM_WIFI_D0_EXIT_CLOSE_GATE 0x0010u
#define APPLE_BCM_WIFI_D0_EXIT_ALREADY_CLOSED 0x0020u
#define APPLE_BCM_WIFI_D0_EXIT_FINAL 0x0040u
#define APPLE_BCM_WIFI_D0_EXIT_SYNTHETIC 0x0080u
#define APPLE_BCM_WIFI_D0_EXIT_RESTART_ON_REENTRY 0x0100u

int AppleBcmWifiD0ExitTargetIsFinal(uint32_t TargetState);

uint32_t AppleBcmWifiPlanD0Exit(uint32_t TargetState, int Synthetic,
                                int GateClosed);

/*
 * AppleBcmWifiReleaseQuiescePreconditions -- the APPLE_BCM_WIFI_RELEASE_
 * QUIESCE_* receipt bits (AppleBcmWifiTelemetry.h) for a quiesce attempt
 * BEFORE any bus access. ATTEMPTED is always set; any SKIPPED_* bit means the
 * caller MUST NOT issue a config or BAR access for the quiesce. GateClosed is
 * the BAR access gate: closed means the function has left (or is leaving) D0,
 * and that refusal is SKIPPED_NOT_D0.
 */
uint32_t AppleBcmWifiReleaseQuiescePreconditions(int ChipIdentified,
                                                 int Bar0Mapped,
                                                 int BusAcquired,
                                                 int GateClosed);

/*
 * AppleBcmWifiClassifyFunctionDecode -- a config-space-only proof that the
 * function is in D0 and decoding memory, taken immediately before a BAR
 * access whose safety would otherwise rest on the WDF callback order alone.
 *
 *   VendorDevice   config 0x00.
 *   CommandStatus  config 0x04; Memory Space Enable is bit 1.
 *   PmcsrValid     non-zero when the PCI Power Management capability (ID
 *                  0x01) was found and its control/status dword read.
 *   Pmcsr          that dword (cap + 4). Bits [1:0] are the power state:
 *                  0 = D0, 3 = D3hot.
 *
 * Only APPLE_BCM_WIFI_FUNCTION_DECODE_D0 permits a BAR access. A missing PM
 * capability fails closed: on this part it is always present, so not finding
 * it means config space is not answering the way the proof needs.
 */
enum apple_bcm_wifi_function_decode {
    APPLE_BCM_WIFI_FUNCTION_DECODE_UNKNOWN = 0,
    APPLE_BCM_WIFI_FUNCTION_DECODE_D0 = 1,
    /* The bus-interface config read itself failed (the caller records it). */
    APPLE_BCM_WIFI_FUNCTION_DECODE_CONFIG_UNREADABLE = 2,
    /* Vendor ID 0x0000/0xffff, or an all-ones Command/Status or PMCSR. */
    APPLE_BCM_WIFI_FUNCTION_DECODE_FUNCTION_GONE = 3,
    /* No PM capability, or its control/status register was not read. */
    APPLE_BCM_WIFI_FUNCTION_DECODE_PM_UNREADABLE = 4,
    /* PMCSR power state is D1, D2 or D3hot. */
    APPLE_BCM_WIFI_FUNCTION_DECODE_NOT_D0 = 5,
    /* D0, but Memory Space Enable is clear (an FLR, or decode turned off). */
    APPLE_BCM_WIFI_FUNCTION_DECODE_MEMORY_DISABLED = 6,
};

#define APPLE_BCM_WIFI_PCI_CAP_ID_POWER_MANAGEMENT 0x01u
#define APPLE_BCM_WIFI_PCI_PMCSR_STATE_MASK 0x0003u

uint32_t AppleBcmWifiClassifyFunctionDecode(uint32_t VendorDevice,
                                            uint32_t CommandStatus,
                                            int PmcsrValid, uint32_t Pmcsr);

int AppleBcmWifiFunctionDecodePermitsBarAccess(uint32_t Verdict);

/*
 * Broadcom "country" iovar wire format (brcmfmac fwil_types.h:1036,
 * struct brcmf_fil_country_le, 12 bytes). Every Apple Silicon DTS sets
 * brcm,ccode-map-trivial, meaning ISO-3166 alpha-2 maps directly to
 * country_abbrev == ccode with rev = 0 (falling back to rev = -1 if firmware
 * requests default revision selection).
 */
#define APPLE_BCM_WIFI_COUNTRY_BUF_SZ 4u
#define APPLE_BCM_WIFI_COUNTRY_WIRE_BYTES 12u

struct apple_bcm_wifi_country {
    char country_abbrev[APPLE_BCM_WIFI_COUNTRY_BUF_SZ];
    int32_t rev;
    char ccode[APPLE_BCM_WIFI_COUNTRY_BUF_SZ];
};

int AppleBcmWifiBuildCountrySetOp(struct apple_bcm_wifi_iovar_op *Op,
                                  const char Alpha2[2], int32_t Rev);
int AppleBcmWifiParseCountryReply(const uint8_t *Buffer, size_t Length,
                                  struct apple_bcm_wifi_country *Out);

#endif
