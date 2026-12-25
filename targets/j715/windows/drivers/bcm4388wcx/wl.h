/* SPDX-License-Identifier: ISC */
/*
 * bcm4388wl.sys: Wi-Fi for the M4 Macs (first the MacBook Air J715, module "kos"): the BCM4388 module's Wi-Fi function
 * (PCIe function 0) on Windows.
 *
 * The chip/firmware/msgbuf protocol facts come from Linux's brcmfmac (ISC License,
 * Copyright (c) 2010-2014 Broadcom Corporation; BCM4388 support by Hector Martin, Daniel Berlin and
 * Michael Reeves, Asahi Linux). This is an independent Windows implementation under the same ISC terms:
 *
 * Permission to use, copy, modify, and/or distribute this software for any purpose with or without fee
 * is hereby granted, provided that the above copyright notice and this permission notice appear in all
 * copies. THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS
 * SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS.
 */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include "../common/hv_wlan_info.h"

#define WL_TAG 'lW88'
#define DMA_BARRIER() __asm__ __volatile__("dsb sy" ::: "memory")

/* backplane cores */
#define CORE_CHIPCOMMON 0x800
#define CORE_80211      0x812
#define CORE_PMU        0x827
#define CORE_PCIE2      0x83C
#define CORE_ARM_CR4    0x83E
#define CORE_GCI        0x840
#define CORE_ARM_CA7    0x847   /* BCM4388: CA7 + SYSMEM instead of a CR4 */
#define CORE_SYS_MEM    0x849
#define WRAP_IOCTL      0x408
#define WRAP_RESET_CTL  0x800
#define IOCTL_CLK       0x1
#define IOCTL_FGC       0x2
#define CR4_CPUHALT     0x20
#define D11_PHYCLOCKEN  0x4
#define D11_PHYRESET    0x8

/* footers below NVRAM (Apple signed firmware) */
#define FW_SIG_MAGIC    0xfeedfe51u
#define MEMMAP_MAGIC    0xfeedfe53u
#define VSTATUS_MAGIC   0xfeedfe54u
#define END_MAGIC       0xfeed0e2du
#define SEED_MAGIC      0xfeedc0deu

/* shared RAM */
#define SH_FLAGS            0
#define SH_CONSOLE          20
#define SH_MAX_RXBUFPOST    34
#define SH_RX_DATAOFFSET    36
#define SH_RING_INFO        48
#define SH_SCRATCH_LEN      52
#define SH_SCRATCH_ADDR     56
#define SH_RINGUPD_LEN      64
#define SH_RINGUPD_ADDR     68
#define SH_HOST_CAP         84
#define SH_HOST_CAP2        112
#define SHF_DMA_INDEX       0x10000u
#define SHF_DMA_2B_IDX      0x100000u
#define SHF_USE_MAILBOX     0x2000000u
#define SHF_HOSTRDY_DB1     0x10000000u
#define SHF_DAR             0x80000000u

/* msgbuf */
#define MSG_FLOW_RING_CREATE       0x3
#define MSG_FLOW_RING_CREATE_CMPLT 0x4
#define MSG_FLOW_RING_DELETE       0x5
#define MSG_FLOW_RING_DELETE_CMPLT 0x6
#define MSG_IOCTLPTR_REQ           0x9
#define MSG_IOCTLPTR_REQ_ACK       0xA
#define MSG_IOCTLRESP_BUF_POST     0xB
#define MSG_IOCTL_CMPLT            0xC
#define MSG_EVENT_BUF_POST         0xD
#define MSG_WL_EVENT               0xE
#define MSG_TX_POST                0xF
#define MSG_TX_STATUS              0x10
#define MSG_RXBUF_POST             0x11
#define MSG_RX_CMPLT               0x12
#define MSG_D2H_MAILBOX_DATA       0x24
#define IOCTL_REQ_PKTID            0xFFFE

#define RING_CTRL_SUBMIT 0
#define RING_RXPOST      1
#define RING_CTRL_CMPLT  2
#define RING_TX_CMPLT    3
#define RING_RX_CMPLT    4
#define NCOMMON          5

#define N_CTRL_BUFS   16    /* 8 ioctl responses + 8 events */
#define CTRL_BUF_SZ   8192
/* RX buffers: as many are posted as the firmware's max_rxbufpost allows (255 when it gives none, as brcmfmac), up to
 * this; 1.0.0.24 raised it from 256. Upstream Glass PR #84 raised its pool to 1024 the same way: it posts
 * min(max_rxbufpost, 1024), never more than the firmware allows. 2 MiB of the 8 MiB DMA window; their packet ids
 * (PKTID_RX + k) stay below PKTID_TX. */
#define N_RX_BUFS     1024
#define N_TX_BUFS     256
#define PKT_BUF_SZ    2048
#define FLOW_ITEMS    512
#define FLOW_ITEMSZ   48
#define PKTID_CTRL    0x0000
#define PKTID_RX      0x1000
#define PKTID_TX      0x2000
C_ASSERT(N_RX_BUFS <= PKTID_TX - PKTID_RX);

/* fwil */
#define C_GET_VERSION   1
#define C_UP            2
#define C_DOWN          3
#define C_SET_INFRA     20
#define C_SET_AUTH      22
#define C_GET_BSSID     23
#define C_SET_SSID      26
#define C_DISASSOC      52
#define C_SET_PM        86
#define C_SET_AP        118
#define C_SET_SCB_AUTHORIZE 121 /* the peer's 6-byte address: its station entry (SCB) is 802.1X-authorized */
#define C_GET_RSSI      127
#define C_SET_WSEC      134
#define C_GET_FAKEFRAG  218
#define C_SET_FAKEFRAG  219     /* frame bursting (brcmfmac: "frameburst mode") */
#define C_GET_VAR       262
#define C_SET_VAR       263
#define C_SET_WSEC_PMK  268

/* events */
#define E_SET_SSID     0
#define E_AUTH         3
#define E_DEAUTH       5
#define E_DEAUTH_IND   6
#define E_ASSOC        7
#define E_DISASSOC     11
#define E_DISASSOC_IND 12
#define E_LINK         16
#define E_PSK_SUP      46
#define E_IF           54
#define E_ESCAN_RESULT 69

typedef struct _WL_RING {
    PUCHAR Va;
    ULONG Iova;
    USHORT Depth, ItemSz;
    USHORT W, R;           /* our copy */
    ULONG WIdx, RIdx;      /* where the indices live (idx buffer offset or TCM address) */
} WL_RING;

typedef struct _WL_TXBUF {
    BOOLEAN Busy;
} WL_TXBUF;

typedef struct _WL_DEV WL_DEV, *PWL_DEV;

typedef VOID WL_RX_FN(PWL_DEV d, PUCHAR frame, ULONG len);
typedef VOID WL_EVENT_FN(PWL_DEV d, ULONG type, ULONG status, ULONG reason, ULONG flags, PUCHAR data, ULONG len);

struct _WL_DEV {
    /* mappings */
    HV_WLAN_INFO *Info;
    PUCHAR InfoVa;
    SIZE_T InfoLen;
    PUCHAR Bar0, Bar2, Cfg;
    SIZE_T Bar0Len, Bar2Len;
    PUCHAR Dma;
    SIZE_T DmaLen;
    ULONG DmaIova;
    ULONG DmaNext;
    /* chip */
    ULONG Chip, ChipRev;
    struct { USHORT Id; UCHAR Rev; ULONG Base, Wrap; } Cores[32];
    ULONG NCores;
    ULONG RamBase, RamSize;
    ULONG MboxInt, MboxMask, H2dMb0, H2dMb1;
    UCHAR P2Rev;
    CHAR OtpModule[16], OtpVendor[16], OtpVersion[16];
    CHAR Instance[16]; /* the Wi-Fi module (kos, garden, guam, ...): the board file's P- field */
    /* shared */
    ULONG Shared, Flags, Version, RxDataOffset, MaxRxBufPost, Console;
    ULONG IdxSz;
    PUCHAR IdxVa;
    WL_RING Ring[NCOMMON];
    WL_RING Flow;
    ULONG FlowIdW, FlowIdR;
    BOOLEAN FlowUp;
    BOOLEAN FlowCreated;  /* the firmware has flowring 2 (created, not yet deleted) */
    KEVENT FlowEvent;     /* flowring create/delete completed */
    ULONG FlowId;
    /* buffers */
    PUCHAR CtrlVa[N_CTRL_BUFS];
    ULONG CtrlIova[N_CTRL_BUFS];
    PUCHAR RxVa, TxVa, IoctlVa;
    ULONG RxIova, TxIova, IoctlIova;
    BOOLEAN TxBusy[N_TX_BUFS];
    ULONG TxNext, TxInFlight;
    ULONG RxPosted;
    /* ioctl */
    KEVENT IoctlDone;
    FAST_MUTEX IoctlLock;
    volatile LONG IoctlStatus;
    volatile ULONG IoctlLen, IoctlPktid;
    USHORT TransId;
    /* locks */
    KSPIN_LOCK TxLock, CtrlLock;
    /* callbacks */
    WL_RX_FN *OnRx;
    WL_EVENT_FN *OnEvent;
    UCHAR EvAddr[6]; /* the address of the event OnEvent is called for (brcmf_event_msg addr) */
    PVOID Owner;
    UCHAR Mac[6];
    BOOLEAN Up;
    BOOLEAN Booted;  /* this start booted the firmware (WlChipStop resets it at release) */
    /* completion servicing: from the MSI's DPC, or the 10 ms fallback timer if MSIs do not arrive */
    volatile LONG DpcBusy;
    LONG Isrs, PollHits;
    /* log: the newest ~32 KiB (older lines are dropped in halves), copied to the registry by WlLogFlush */
    KSPIN_LOCK LogLock; /* zero = an initialized spin lock */
    CHAR Log[32768];
    ULONG LogLen;
    volatile LONG LogSeq; /* lines logged so far */
    BOOLEAN NoFileLog;    /* no copy to E:\wl-log.txt (set while the device stops: no file I/O at shutdown) */
    /* WlStats in the service key: RX done, TX posted, TX done, TX refused (no slot), firmware events, RX frames
     * dropped with the staging FIFO full (wl_wificx.c), device mailbox messages, unused */
    LONG Stats[8];
};

/* wl_chip.c */
extern WCHAR g_WlRegPath[260]; /* the driver's service key (DriverEntry's RegistryPath): logs go there */
VOID WlSetRegPath(PCUNICODE_STRING reg);
VOID WlLog(PWL_DEV d, PCSTR fmt, ...);
VOID WlLogFlush(PWL_DEV d);
NTSTATUS WlChipBoot(PWL_DEV d);
NTSTATUS WlIovarSetErr(PWL_DEV d, PCSTR name, const VOID *data, ULONG len, PLONG fwerr); /* fwerr: the firmware's BCME code */
VOID WlChipStop(PWL_DEV d);          /* PASSIVE: watchdog-reset the firmware this start booted (before unmapping) */          /* PASSIVE: enumerate, download, shared RAM, rings, buffers */
NTSTATUS WlIovarGet(PWL_DEV d, PCSTR name, PVOID data, ULONG len);
NTSTATUS WlIovarSet(PWL_DEV d, PCSTR name, const VOID *data, ULONG len);
NTSTATUS WlIovarSetInt(PWL_DEV d, PCSTR name, ULONG v);
NTSTATUS WlIoctl(PWL_DEV d, ULONG cmd, PVOID buf, ULONG len, BOOLEAN set, PLONG fwerr);
NTSTATUS WlIoctlInt(PWL_DEV d, ULONG cmd, ULONG v);
BOOLEAN WlIsr(PWL_DEV d);                /* DIRQL: ack; TRUE: run the DPC */
BOOLEAN WlService(PWL_DEV d);            /* DISPATCH: WlDpc unless another CPU is in it; TRUE if it ran */
VOID WlDpc(PWL_DEV d);                   /* DISPATCH: drain the completion rings */
NTSTATUS WlTx(PWL_DEV d, const UCHAR *frame, ULONG len, ULONG prio); /* DISPATCH ok */
NTSTATUS WlFlowCreate(PWL_DEV d, const UCHAR *da);  /* PASSIVE: deletes an old one first, waits up to 500 ms */
VOID WlFlowDelete(PWL_DEV d);                         /* PASSIVE: delete flowring 2 if it exists, wait up to 500 ms */
VOID WlConsoleDump(PWL_DEV d);
