/* SPDX-License-Identifier: MIT */
/*
 * BCM4388 (Apple "Kos" module) Bluetooth over PCIe: register map and shared-memory protocol.
 *
 * The protocol facts are those of Linux's drivers/bluetooth/hci_bcm4377.c
 *   SPDX-License-Identifier: GPL-2.0-only OR MIT
 *   Copyright (C) The Asahi Linux Contributors
 * used here under its MIT option; this is an independent Windows implementation.
 */
#pragma once

/* PCI config space (BCM4388 values) */
#define BT_CFG_BAR0_WINDOW1        0x80
#define BT_CFG_BAR0_WINDOW2        0x70
#define BT_CFG_BAR0_CORE2_WINDOW1  0x74
#define BT_CFG_BAR0_CORE2_WINDOW2  0x78
#define BT_CFG_BAR2_WINDOW         0x84
#define BT_CFG_SUBSYSTEM_CTRL      0x88
#define BT4388_BAR0_WINDOW1        0x18002000u
#define BT4388_BAR0_WINDOW2        0x18109000u
#define BT_CORE2_WINDOW1_DEFAULT   0x18011000u
#define BT4388_CORE2_WINDOW2       0x18106000u
#define BT_BAR2_WINDOW_DEFAULT     0x19000000u

/* BAR0 */
#define BT_BAR0_FW_DOORBELL        0x140
#define BT_BAR0_RTI_CONTROL        0x144
#define BT_BAR0_SLEEP_CONTROL      0x150
#define   BT_SLEEP_UNQUIESCE       0
#define   BT_SLEEP_AWAKE           2
#define   BT_SLEEP_QUIESCE         3
#define BT_BAR0_DOORBELL           0x174
#define BT_BAR0_HOST_WINDOW_LO     0x590
#define BT_BAR0_HOST_WINDOW_HI     0x594
#define BT_BAR0_HOST_WINDOW_SIZE   0x598
#define BT4388_OTP_OFFSET          0x415c
#define BT_OTP_SIZE                0xe0
#define BT_OTP_SYS_VENDOR          0x15
#define BT_OTP_VENDOR_HDR          0x00000008u
#define BT_DMA_MASK                0xfffffe00u

/* BAR2 (BCM4388: everything at 0x200000 more than on BCM4377) */
#define BT4388_BAR2_OFFSET         0x200000u
#define BT_BAR2_BOOTSTAGE          0x200454
#define BT_BAR2_FW_LO              0x200478
#define BT_BAR2_FW_HI              0x20047c
#define BT_BAR2_FW_SIZE            0x200480
#define BT_BAR2_CONTEXT_ADDR_LO    0x20048c
#define BT_BAR2_CONTEXT_ADDR_HI    0x200450
#define BT_BAR2_RTI_STATUS         0x20045c
#define BT_BAR2_RTI_WINDOW_LO      0x200494
#define BT_BAR2_RTI_WINDOW_HI      0x200498
#define BT_BAR2_RTI_WINDOW_SIZE    0x20049c

#define BT_N_TRANSFER_RINGS        9
#define BT_N_COMPLETION_RINGS      6
#define BT_MAX_RING_SIZE           256
#define BT_RING_N_ENTRIES          128
#define BT_CONTROL_MSG_SIZE        0x34

#define BT_MAX_EVENT_PAYLOAD       (260 + 2)    /* HCI_MAX_EVENT_SIZE + HCI_EVENT_HDR_SIZE */
#define BT_MAX_ACL_PAYLOAD         (1028 + 4)   /* HCI_MAX_FRAME_SIZE + HCI_ACL_HDR_SIZE */
#define BT_MAX_SCO_PAYLOAD         (255 + 3)

#define BT_XFER_FLAG_PAYLOAD_MAPPED     0x01
#define BT_XFER_FLAG_PAYLOAD_IN_FOOTER  0x02
#define BT_XFER_RING_FLAG_VIRTUAL       0x80
#define BT_XFER_RING_FLAG_SYNC          0x100

enum { XR_CONTROL = 0, XR_HCI_H2D = 1, XR_HCI_D2H = 2, XR_SCO_H2D = 3, XR_SCO_D2H = 4, XR_ACL_H2D = 5,
       XR_ACL_D2H = 6, XR_COUNT = 7 };
enum { CR_CONTROL_ACK = 0, CR_HCI_ACL_ACK = 1, CR_HCI_ACL_EVENT = 2, CR_SCO_ACK = 3, CR_SCO_EVENT = 4,
       CR_COUNT = 5 };
enum { DB_CONTROL = 0, DB_HCI_H2D = 1, DB_HCI_D2H = 2, DB_ACL_H2D = 3, DB_ACL_D2H = 4, DB_SCO = 6 };

#define BT_MSG_CREATE_XFER_RING       1
#define BT_MSG_CREATE_COMPLETION_RING 2
#define BT_MSG_DESTROY_XFER_RING      3
#define BT_MSG_DESTROY_COMPLETION_RING 4

#define BT_CALIBRATION_CHUNK 0xe6
#define BT_PTB_CHUNK         0xcf

#pragma pack(push, 1)
typedef struct _BT_XFER_ENTRY {
    UCHAR flags;
    USHORT len;
    UCHAR rsvd0;
    ULONG64 payload;
    USHORT id;
    UCHAR rsvd1[2];
} BT_XFER_ENTRY;

typedef struct _BT_COMP_ENTRY {
    UCHAR flags;
    UCHAR rsvd0;
    USHORT ring_id;
    USHORT msg_id;
    ULONG len;
    UCHAR rsvd1[6];
} BT_COMP_ENTRY;

typedef struct _BT_CREATE_COMP_MSG {
    UCHAR msg_type;
    UCHAR header_size;
    UCHAR footer_size;
    UCHAR rsvd0;
    USHORT id;
    USHORT id_again;
    ULONG64 ring_iova;
    USHORT n_elements;
    ULONG unk;
    UCHAR rsvd1[6];
    USHORT msi;
    USHORT intmod_delay;
    ULONG intmod_bytes;
    USHORT rsvd2;
    ULONG rsvd3;
    UCHAR rsvd4[10];
} BT_CREATE_COMP_MSG;

typedef struct _BT_CREATE_XFER_MSG {
    UCHAR msg_type;
    UCHAR header_size;
    UCHAR footer_size;
    UCHAR rsvd0;
    USHORT ring_id;
    USHORT ring_id_again;
    ULONG64 ring_iova;
    UCHAR rsvd1[8];
    USHORT n_elements;
    USHORT completion_ring_id;
    USHORT doorbell;
    USHORT flags;
    UCHAR rsvd2[20];
} BT_CREATE_XFER_MSG;

typedef struct _BT_DESTROY_MSG {
    UCHAR msg_type;
    UCHAR pad0;
    USHORT ring_id;
    UCHAR pad1[48];
} BT_DESTROY_MSG;

typedef struct _BT_CONTEXT {
    USHORT version;
    USHORT size;
    ULONG enabled_caps;
    ULONG64 peripheral_info_addr;
    ULONG64 completion_ring_heads_addr;
    ULONG64 xfer_ring_tails_addr;
    ULONG64 completion_ring_tails_addr;
    ULONG64 xfer_ring_heads_addr;
    USHORT n_completion_rings;
    USHORT n_xfer_rings;
    ULONG64 control_completion_ring_addr;
    ULONG64 control_xfer_ring_addr;
    USHORT control_xfer_ring_n_entries;
    USHORT control_completion_ring_n_entries;
    USHORT control_xfer_ring_doorbell;
    USHORT control_completion_ring_doorbell;
    USHORT control_xfer_ring_msi;
    USHORT control_completion_ring_msi;
    UCHAR control_xfer_ring_header_size;
    UCHAR control_xfer_ring_footer_size;
    UCHAR control_completion_ring_header_size;
    UCHAR control_completion_ring_footer_size;
    USHORT rsvd0;
    USHORT rsvd1;
    ULONG64 scratch_pad;
    ULONG scratch_pad_size;
    ULONG rsvd3;
} BT_CONTEXT;

typedef struct _BT_RING_STATE {
    USHORT completion_ring_head[BT_N_COMPLETION_RINGS];
    USHORT completion_ring_tail[BT_N_COMPLETION_RINGS];
    USHORT xfer_ring_head[BT_N_TRANSFER_RINGS];
    USHORT xfer_ring_tail[BT_N_TRANSFER_RINGS];
} BT_RING_STATE;
#pragma pack(pop)

C_ASSERT(sizeof(BT_XFER_ENTRY) == 0x10);
C_ASSERT(sizeof(BT_COMP_ENTRY) == 0x10);
C_ASSERT(sizeof(BT_CREATE_COMP_MSG) == BT_CONTROL_MSG_SIZE);
C_ASSERT(sizeof(BT_CREATE_XFER_MSG) == BT_CONTROL_MSG_SIZE);
C_ASSERT(sizeof(BT_DESTROY_MSG) == BT_CONTROL_MSG_SIZE);
C_ASSERT(sizeof(BT_CONTEXT) == 0x68);
