/* SPDX-License-Identifier: MIT */
/*
 * AppleUsb4Net.sys - NDIS 6.30 Ethernet Miniport over AppleUsb4 ThunderboltIP (USB4NET).
 *
 * Binds ROOT\AURORA_USB4NET and attaches to \Device\AppleUsb4 via the kernel-mode
 * direct-call interface (IOCTL_APPLE_USB4_NET_GET_IFACE) so Ethernet frames flow
 * directly across ACIO NHI Data Ring 1 at up to 40 Gbps (talking natively to macOS
 * Thunderbolt Bridge / Linux thunderbolt-net).
 */

#define NDIS_MINIPORT_DRIVER 1
#define NDIS630_MINIPORT     1

#include <ndis.h>
#include <stdint.h>

#include "../AppleUsb4/AppleUsb4Ioctl.h"

#define USB4NET_TAG                 'N4bU'
#define USB4NET_MTU                 1500u
#define USB4NET_ETH_HDR_SIZE        14u
#define USB4NET_MAX_FRAME_SIZE      (USB4NET_MTU + USB4NET_ETH_HDR_SIZE)
#define USB4NET_RX_BUF_SIZE         2048u
#define USB4NET_SUPER_BUF_SIZE      65536u
#define USB4NET_RX_POOL_COUNT       512u
#define USB4NET_RX_BATCH_MAX        64u
#define USB4NET_MAX_MCAST           32u
#define USB4NET_MAX_LINK_SPEED_BPS  40000000000ULL /* 40 Gbps */

#define USB4NET_LOG(_lvl, _fmt, ...) \
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, (_lvl), "AppleUsb4Net: " _fmt, ##__VA_ARGS__)

typedef struct _USB4NET_RX_SLOT {
    PNET_BUFFER_LIST Nbl;
    PMDL             Mdl;
    uint8_t         *Buf;
} USB4NET_RX_SLOT, *PUSB4NET_RX_SLOT;

typedef struct _USB4NET_ADAPTER {
    NDIS_HANDLE              MiniportHandle;
    NDIS_HANDLE              NblPool;

    /* Binding to \Device\AppleUsb4 */
    HANDLE                   Usb4Handle;
    BOOLEAN                  Bound;
    APPLE_USB4_NET_INTERFACE Iface;

    /* Adapter operational state */
    volatile LONG            Paused;
    volatile LONG            Halting;
    volatile LONG            OutstandingRx;
    BOOLEAN                  LinkConnected;
    uint32_t                 LinkSpeedGbps;
    ULONG                    PacketFilter;
    uint8_t                  PermanentMac[6];
    uint8_t                  CurrentMac[6];
    uint8_t                  MulticastList[USB4NET_MAX_MCAST][6];
    ULONG                    MulticastCount;

    /* Pre-allocated RX NBL/MDL/buffer pool + 64 KiB TSO reassembly scratch */
    USB4NET_RX_SLOT          RxSlots[USB4NET_RX_POOL_COUNT];
    uint32_t                 RxFreeStack[USB4NET_RX_POOL_COUNT];
    uint32_t                 RxFreeTop;
    KSPIN_LOCK               RxPoolLock;
    uint8_t                 *RxSuperBuf;

    /* Dedicated RX + link-monitor worker thread */
    PKTHREAD                 WorkerThread;
    KEVENT                   StopEvent;
    KEVENT                   WakeEvent;
    volatile LONG            DisplayOff;
    PVOID                    DisplayPowerHandle;

    /* NDIS statistics */
    uint64_t                 TxOk;
    uint64_t                 RxOk;
    uint64_t                 TxErr;
    uint64_t                 RxErr;
    uint64_t                 TxBytes;
    uint64_t                 RxBytes;
} USB4NET_ADAPTER, *PUSB4NET_ADAPTER;

static NDIS_HANDLE gMiniportDriverHandle = NULL;

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kUsb4NetGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static NTSTATUS
Usb4NetDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
)
{
    PUSB4NET_ADAPTER adp = (PUSB4NET_ADAPTER)Context;
    LONG off;
    LONG prev;

    if (adp == NULL || SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kUsb4NetGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    prev = InterlockedExchange(&adp->DisplayOff, off);
    if (off == 0 && prev != 0 && InterlockedCompareExchange(&adp->Halting, 0, 0) == 0) {
        KeSetEvent(&adp->WakeEvent, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_SUCCESS;
}

static const NDIS_OID gSupportedOids[] = {
    OID_GEN_SUPPORTED_LIST,
    OID_GEN_HARDWARE_STATUS,
    OID_GEN_MEDIA_SUPPORTED,
    OID_GEN_MEDIA_IN_USE,
    OID_GEN_MAXIMUM_LOOKAHEAD,
    OID_GEN_MAXIMUM_FRAME_SIZE,
    OID_GEN_LINK_SPEED,
    OID_GEN_TRANSMIT_BUFFER_SPACE,
    OID_GEN_RECEIVE_BUFFER_SPACE,
    OID_GEN_TRANSMIT_BLOCK_SIZE,
    OID_GEN_RECEIVE_BLOCK_SIZE,
    OID_GEN_VENDOR_ID,
    OID_GEN_VENDOR_DESCRIPTION,
    OID_GEN_VENDOR_DRIVER_VERSION,
    OID_GEN_CURRENT_PACKET_FILTER,
    OID_GEN_CURRENT_LOOKAHEAD,
    OID_GEN_DRIVER_VERSION,
    OID_GEN_MAXIMUM_TOTAL_SIZE,
    OID_GEN_MAC_OPTIONS,
    OID_GEN_MEDIA_CONNECT_STATUS,
    OID_GEN_MAXIMUM_SEND_PACKETS,
    OID_GEN_XMIT_OK,
    OID_GEN_RCV_OK,
    OID_GEN_XMIT_ERROR,
    OID_GEN_RCV_ERROR,
    OID_GEN_RCV_NO_BUFFER,
    OID_GEN_STATISTICS,
    OID_GEN_LINK_STATE,
    OID_GEN_LINK_PARAMETERS,
    OID_GEN_INTERRUPT_MODERATION,
    OID_802_3_PERMANENT_ADDRESS,
    OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST,
    OID_802_3_MAXIMUM_LIST_SIZE,
    OID_802_3_RCV_ERROR_ALIGNMENT,
    OID_802_3_XMIT_ONE_COLLISION,
    OID_802_3_XMIT_MORE_COLLISIONS,
};

/* -------------------------------------------------------------------------
 * AppleUsb4.sys Direct-Call Binding
 * ------------------------------------------------------------------------- */

static BOOLEAN BindUsb4Interface(PUSB4NET_ADAPTER Adp)
{
    if (Adp->Bound) {
        return TRUE;
    }

    UNICODE_STRING devName;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;

    RtlInitUnicodeString(&devName, APPLE_USB4_DEVICE_NAME);
    InitializeObjectAttributes(&oa, &devName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = ZwCreateFile(&h, GENERIC_READ | GENERIC_WRITE, &oa, &iosb, NULL,
                               FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return FALSE;
    }

    APPLE_USB4_NET_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    st = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb,
                               IOCTL_APPLE_USB4_NET_GET_IFACE,
                               NULL, 0, &iface, sizeof(iface));
    if (!NT_SUCCESS(st) ||
        iface.Version != APPLE_USB4_NET_IFACE_VERSION ||
        iface.Size != sizeof(iface) ||
        !iface.QueryLink || !iface.SendEthernet || !iface.RecvEthernet) {
        ZwClose(h);
        return FALSE;
    }

    Adp->Usb4Handle = h;
    Adp->Iface = iface;
    Adp->Bound = TRUE;

    uint8_t mac[6] = { 0 };
    BOOLEAN conn = FALSE;
    uint32_t gbps = 0;
    if (Adp->Iface.QueryLink(Adp->Iface.Context, &conn, &gbps, mac) &&
        (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0) {
        RtlCopyMemory(Adp->PermanentMac, mac, 6u);
        RtlCopyMemory(Adp->CurrentMac, mac, 6u);
    }

    USB4NET_LOG(DPFLTR_INFO_LEVEL, "bound to \\Device\\AppleUsb4 (mac=%02x:%02x:%02x:%02x:%02x:%02x)\n",
                Adp->CurrentMac[0], Adp->CurrentMac[1], Adp->CurrentMac[2],
                Adp->CurrentMac[3], Adp->CurrentMac[4], Adp->CurrentMac[5]);
    return TRUE;
}

static void UnbindUsb4Interface(PUSB4NET_ADAPTER Adp)
{
    Adp->Bound = FALSE;
    RtlZeroMemory(&Adp->Iface, sizeof(Adp->Iface));
    if (Adp->Usb4Handle) {
        ZwClose(Adp->Usb4Handle);
        Adp->Usb4Handle = NULL;
    }
}

static void IndicateLinkState(PUSB4NET_ADAPTER Adp, BOOLEAN Connected, uint32_t SpeedGbps)
{
    NDIS_LINK_STATE ls;
    RtlZeroMemory(&ls, sizeof(ls));
    ls.Header.Type     = NDIS_OBJECT_TYPE_DEFAULT;
    ls.Header.Revision = NDIS_LINK_STATE_REVISION_1;
    ls.Header.Size     = NDIS_SIZEOF_LINK_STATE_REVISION_1;
    ls.MediaConnectState = Connected ? MediaConnectStateConnected : MediaConnectStateDisconnected;
    ls.MediaDuplexState  = Connected ? MediaDuplexStateFull : MediaDuplexStateUnknown;
    ULONG64 bps = Connected ? ((ULONG64)(SpeedGbps ? SpeedGbps : 20u) * 1000000000ULL) : 0ULL;
    ls.XmitLinkSpeed     = bps;
    ls.RcvLinkSpeed      = bps;
    ls.PauseFunctions    = NdisPauseFunctionsUnsupported;

    NDIS_STATUS_INDICATION ind;
    RtlZeroMemory(&ind, sizeof(ind));
    ind.Header.Type     = NDIS_OBJECT_TYPE_STATUS_INDICATION;
    ind.Header.Revision = NDIS_STATUS_INDICATION_REVISION_1;
    ind.Header.Size     = NDIS_SIZEOF_STATUS_INDICATION_REVISION_1;
    ind.SourceHandle    = Adp->MiniportHandle;
    ind.StatusCode      = NDIS_STATUS_LINK_STATE;
    ind.StatusBuffer    = &ls;
    ind.StatusBufferSize = sizeof(ls);

    NdisMIndicateStatusEx(Adp->MiniportHandle, &ind);
    USB4NET_LOG(DPFLTR_INFO_LEVEL, "link state -> %s (%u Gbps)\n",
                Connected ? "CONNECTED" : "DISCONNECTED", SpeedGbps);
}

/* -------------------------------------------------------------------------
 * RX Slot Pool & Dedicated Burst-Drain Worker Thread
 * ------------------------------------------------------------------------- */

static NTSTATUS AllocRxPool(PUSB4NET_ADAPTER Adp)
{
    NET_BUFFER_LIST_POOL_PARAMETERS poolParams;
    RtlZeroMemory(&poolParams, sizeof(poolParams));
    poolParams.Header.Type      = NDIS_OBJECT_TYPE_DEFAULT;
    poolParams.Header.Revision  = NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    poolParams.Header.Size      = NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    poolParams.ProtocolId       = NDIS_PROTOCOL_ID_DEFAULT;
    poolParams.fAllocateNetBuffer = TRUE;
    poolParams.ContextSize      = 0;
    poolParams.PoolTag          = USB4NET_TAG;
    poolParams.DataSize         = 0;

    Adp->NblPool = NdisAllocateNetBufferListPool(Adp->MiniportHandle, &poolParams);
    if (!Adp->NblPool) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    KeInitializeSpinLock(&Adp->RxPoolLock);
    Adp->RxFreeTop = 0;

    Adp->RxSuperBuf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, USB4NET_SUPER_BUF_SIZE, USB4NET_TAG);
    if (!Adp->RxSuperBuf) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    for (uint32_t i = 0; i < USB4NET_RX_POOL_COUNT; i++) {
        uint8_t *buf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, USB4NET_RX_BUF_SIZE, USB4NET_TAG);
        if (!buf) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        PMDL mdl = IoAllocateMdl(buf, USB4NET_RX_BUF_SIZE, FALSE, FALSE, NULL);
        if (!mdl) {
            ExFreePoolWithTag(buf, USB4NET_TAG);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        MmBuildMdlForNonPagedPool(mdl);

        PNET_BUFFER_LIST nbl = NdisAllocateNetBufferAndNetBufferList(Adp->NblPool, 0, 0, mdl, 0, 0);
        if (!nbl) {
            IoFreeMdl(mdl);
            ExFreePoolWithTag(buf, USB4NET_TAG);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        nbl->SourceHandle = Adp->MiniportHandle;
        nbl->MiniportReserved[0] = (PVOID)(uintptr_t)i;

        Adp->RxSlots[i].Buf = buf;
        Adp->RxSlots[i].Mdl = mdl;
        Adp->RxSlots[i].Nbl = nbl;
        Adp->RxFreeStack[Adp->RxFreeTop++] = i;
    }
    return STATUS_SUCCESS;
}

static void FreeRxPool(PUSB4NET_ADAPTER Adp)
{
    for (uint32_t i = 0; i < USB4NET_RX_POOL_COUNT; i++) {
        if (Adp->RxSlots[i].Nbl) {
            NdisFreeNetBufferList(Adp->RxSlots[i].Nbl);
            Adp->RxSlots[i].Nbl = NULL;
        }
        if (Adp->RxSlots[i].Mdl) {
            IoFreeMdl(Adp->RxSlots[i].Mdl);
            Adp->RxSlots[i].Mdl = NULL;
        }
        if (Adp->RxSlots[i].Buf) {
            ExFreePoolWithTag(Adp->RxSlots[i].Buf, USB4NET_TAG);
            Adp->RxSlots[i].Buf = NULL;
        }
    }
    if (Adp->RxSuperBuf) {
        ExFreePoolWithTag(Adp->RxSuperBuf, USB4NET_TAG);
        Adp->RxSuperBuf = NULL;
    }
    if (Adp->NblPool) {
        NdisFreeNetBufferListPool(Adp->NblPool);
        Adp->NblPool = NULL;
    }
    Adp->RxFreeTop = 0;
}

static BOOLEAN PopRxSlot(PUSB4NET_ADAPTER Adp, uint32_t *OutIdx)
{
    KIRQL oldIrql;
    BOOLEAN ok = FALSE;
    KeAcquireSpinLock(&Adp->RxPoolLock, &oldIrql);
    if (Adp->RxFreeTop > 0) {
        *OutIdx = Adp->RxFreeStack[--Adp->RxFreeTop];
        ok = TRUE;
    }
    KeReleaseSpinLock(&Adp->RxPoolLock, oldIrql);
    return ok;
}

static void PushRxSlot(PUSB4NET_ADAPTER Adp, uint32_t Idx)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&Adp->RxPoolLock, &oldIrql);
    if (Adp->RxFreeTop < USB4NET_RX_POOL_COUNT) {
        Adp->RxFreeStack[Adp->RxFreeTop++] = Idx;
    }
    KeReleaseSpinLock(&Adp->RxPoolLock, oldIrql);
}

static uint32_t InetSumAdd(uint32_t sum, const uint8_t *buf, uint32_t len)
{
    uint32_t i = 0;
    while (i + 1u < len) {
        sum += ((uint32_t)buf[i] << 8) | (uint32_t)buf[i + 1u];
        i += 2u;
    }
    if (i < len) {
        sum += (uint32_t)buf[i] << 8;
    }
    return sum;
}

static uint16_t InetSumFold(uint32_t sum)
{
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xFFFFu);
}

typedef struct _USB4NET_RX_BATCH {
    PNET_BUFFER_LIST Head;
    PNET_BUFFER_LIST Tail;
    ULONG            Count;
    uint32_t         TotalIndicated;
} USB4NET_RX_BATCH;

static void FlushRxBatch(PUSB4NET_ADAPTER Adp, USB4NET_RX_BATCH *Batch)
{
    if (Batch->Count == 0) {
        return;
    }
    InterlockedAdd(&Adp->OutstandingRx, (LONG)Batch->Count);
    NdisMIndicateReceiveNetBufferLists(Adp->MiniportHandle, Batch->Head,
                                       NDIS_DEFAULT_PORT_NUMBER, Batch->Count, 0);
    Batch->TotalIndicated += Batch->Count;
    Batch->Head = NULL;
    Batch->Tail = NULL;
    Batch->Count = 0;
}

static BOOLEAN AcquireRxSlot(PUSB4NET_ADAPTER Adp, USB4NET_RX_BATCH *Batch, uint32_t *OutIdx)
{
    if (PopRxSlot(Adp, OutIdx)) {
        return TRUE;
    }
    FlushRxBatch(Adp, Batch);
    for (uint32_t spin = 0; spin < 200u; spin++) {
        if (InterlockedCompareExchange(&Adp->Halting, 0, 0) != 0 ||
            InterlockedCompareExchange(&Adp->Paused, 0, 0) != 0) {
            return FALSE;
        }
        if (PopRxSlot(Adp, OutIdx)) {
            return TRUE;
        }
        KeStallExecutionProcessor(10u);
    }
    return FALSE;
}

static void AppendRxSlot(PUSB4NET_ADAPTER Adp, USB4NET_RX_BATCH *Batch, uint32_t SlotIdx, uint32_t FrameLen)
{
    PUSB4NET_RX_SLOT slot = &Adp->RxSlots[SlotIdx];
    PNET_BUFFER nb = NET_BUFFER_LIST_FIRST_NB(slot->Nbl);
    NET_BUFFER_CURRENT_MDL(nb)        = slot->Mdl;
    NET_BUFFER_CURRENT_MDL_OFFSET(nb) = 0;
    NET_BUFFER_DATA_OFFSET(nb)        = 0;
    NET_BUFFER_DATA_LENGTH(nb)        = FrameLen;
    NET_BUFFER_LIST_NEXT_NBL(slot->Nbl) = NULL;
    NET_BUFFER_LIST_STATUS(slot->Nbl)   = NDIS_STATUS_SUCCESS;

    if (!Batch->Head) {
        Batch->Head = slot->Nbl;
        Batch->Tail = slot->Nbl;
    } else {
        NET_BUFFER_LIST_NEXT_NBL(Batch->Tail) = slot->Nbl;
        Batch->Tail = slot->Nbl;
    }
    Batch->Count++;
    Adp->RxOk++;
    Adp->RxBytes += FrameLen;
    if (Batch->Count >= USB4NET_RX_BATCH_MAX) {
        FlushRxBatch(Adp, Batch);
    }
}

/*
 * macOS AppleThunderboltIP and Linux thunderbolt-net send TSO4/TSO6 TCP super-frames
 * up to 64 KiB across ThunderboltIP Data Ring 1 and expect receivers without LRO to
 * split them into MTU-sized Ethernet frames. Segment oversized IPv4/IPv6 TCP frames
 * into standard 1500B-MTU frames with exact IP/TCP sequence numbers and checksums.
 */
static void DispatchRxPacket(PUSB4NET_ADAPTER Adp, USB4NET_RX_BATCH *Batch,
                             const uint8_t *Pkt, uint32_t PktLen)
{
    if (PktLen < USB4NET_ETH_HDR_SIZE || PktLen > USB4NET_SUPER_BUF_SIZE) {
        Adp->RxErr++;
        return;
    }

    if (PktLen <= USB4NET_MAX_FRAME_SIZE) {
        uint32_t slotIdx = 0;
        if (!AcquireRxSlot(Adp, Batch, &slotIdx)) {
            Adp->RxErr++;
            return;
        }
        RtlCopyMemory(Adp->RxSlots[slotIdx].Buf, Pkt, PktLen);
        AppendRxSlot(Adp, Batch, slotIdx, PktLen);
        return;
    }

    uint16_t ethType = ((uint16_t)Pkt[12] << 8) | (uint16_t)Pkt[13];

    if (ethType == 0x0800u && PktLen >= USB4NET_ETH_HDR_SIZE + 40u) {
        const uint8_t *ip = Pkt + USB4NET_ETH_HDR_SIZE;
        uint32_t ipHdrLen = (uint32_t)(ip[0] & 0x0Fu) * 4u;
        if ((ip[0] >> 4) != 4u || ipHdrLen < 20u || ip[9] != 6u ||
            USB4NET_ETH_HDR_SIZE + ipHdrLen + 20u > PktLen) {
            Adp->RxErr++;
            return;
        }
        const uint8_t *tcp = ip + ipHdrLen;
        uint32_t tcpHdrLen = (uint32_t)((tcp[12] >> 4) & 0x0Fu) * 4u;
        uint32_t hdrLen = USB4NET_ETH_HDR_SIZE + ipHdrLen + tcpHdrLen;
        if (tcpHdrLen < 20u || hdrLen >= PktLen || (ipHdrLen + tcpHdrLen) >= USB4NET_MTU) {
            Adp->RxErr++;
            return;
        }
        uint32_t payloadLen = PktLen - hdrLen;
        uint32_t mss = USB4NET_MTU - ipHdrLen - tcpHdrLen;
        uint16_t baseIpId = ((uint16_t)ip[4] << 8) | (uint16_t)ip[5];
        uint32_t baseSeq = ((uint32_t)tcp[4] << 24) | ((uint32_t)tcp[5] << 16) |
                           ((uint32_t)tcp[6] << 8)  | (uint32_t)tcp[7];
        uint8_t baseFlags = tcp[13];

        uint32_t segIdx = 0;
        for (uint32_t off = 0; off < payloadLen; off += mss, segIdx++) {
            uint32_t segLen = payloadLen - off;
            if (segLen > mss) segLen = mss;
            BOOLEAN isLast = (off + segLen >= payloadLen) ? TRUE : FALSE;

            uint32_t slotIdx = 0;
            if (!AcquireRxSlot(Adp, Batch, &slotIdx)) {
                Adp->RxErr++;
                return;
            }
            uint8_t *dst = Adp->RxSlots[slotIdx].Buf;
            RtlCopyMemory(dst, Pkt, hdrLen);
            RtlCopyMemory(dst + hdrLen, Pkt + hdrLen + off, segLen);

            uint8_t *segIp = dst + USB4NET_ETH_HDR_SIZE;
            uint16_t ipTot = (uint16_t)(ipHdrLen + tcpHdrLen + segLen);
            uint16_t ipId = (uint16_t)(baseIpId + segIdx);
            segIp[2] = (uint8_t)(ipTot >> 8);
            segIp[3] = (uint8_t)(ipTot & 0xFFu);
            segIp[4] = (uint8_t)(ipId >> 8);
            segIp[5] = (uint8_t)(ipId & 0xFFu);
            segIp[10] = 0;
            segIp[11] = 0;
            uint16_t ipCsum = InetSumFold(InetSumAdd(0u, segIp, ipHdrLen));
            segIp[10] = (uint8_t)(ipCsum >> 8);
            segIp[11] = (uint8_t)(ipCsum & 0xFFu);

            uint8_t *segTcp = segIp + ipHdrLen;
            uint32_t seq = baseSeq + off;
            segTcp[4] = (uint8_t)(seq >> 24);
            segTcp[5] = (uint8_t)((seq >> 16) & 0xFFu);
            segTcp[6] = (uint8_t)((seq >> 8) & 0xFFu);
            segTcp[7] = (uint8_t)(seq & 0xFFu);
            uint8_t flags = baseFlags;
            if (!isLast) flags &= (uint8_t)~0x09u; /* Clear FIN | PSH on intermediate segments */
            if (segIdx > 0u) flags &= (uint8_t)~0x80u; /* Clear CWR after first segment */
            segTcp[13] = flags;
            segTcp[16] = 0;
            segTcp[17] = 0;

            uint32_t tcpTot = tcpHdrLen + segLen;
            uint32_t sum = InetSumAdd(0u, segIp + 12u, 8u) + 6u + tcpTot;
            sum = InetSumAdd(sum, segTcp, tcpTot);
            uint16_t tcpCsum = InetSumFold(sum);
            segTcp[16] = (uint8_t)(tcpCsum >> 8);
            segTcp[17] = (uint8_t)(tcpCsum & 0xFFu);

            AppendRxSlot(Adp, Batch, slotIdx, hdrLen + segLen);
        }
        return;
    }

    if (ethType == 0x86DDu && PktLen >= USB4NET_ETH_HDR_SIZE + 60u) {
        const uint8_t *ip6 = Pkt + USB4NET_ETH_HDR_SIZE;
        if ((ip6[0] >> 4) != 6u || ip6[6] != 6u) {
            Adp->RxErr++;
            return;
        }
        const uint8_t *tcp = ip6 + 40u;
        uint32_t tcpHdrLen = (uint32_t)((tcp[12] >> 4) & 0x0Fu) * 4u;
        uint32_t hdrLen = USB4NET_ETH_HDR_SIZE + 40u + tcpHdrLen;
        if (tcpHdrLen < 20u || hdrLen >= PktLen || (40u + tcpHdrLen) >= USB4NET_MTU) {
            Adp->RxErr++;
            return;
        }
        uint32_t payloadLen = PktLen - hdrLen;
        uint32_t mss = USB4NET_MTU - 40u - tcpHdrLen;
        uint32_t baseSeq = ((uint32_t)tcp[4] << 24) | ((uint32_t)tcp[5] << 16) |
                           ((uint32_t)tcp[6] << 8)  | (uint32_t)tcp[7];
        uint8_t baseFlags = tcp[13];

        uint32_t segIdx = 0;
        for (uint32_t off = 0; off < payloadLen; off += mss, segIdx++) {
            uint32_t segLen = payloadLen - off;
            if (segLen > mss) segLen = mss;
            BOOLEAN isLast = (off + segLen >= payloadLen) ? TRUE : FALSE;

            uint32_t slotIdx = 0;
            if (!AcquireRxSlot(Adp, Batch, &slotIdx)) {
                Adp->RxErr++;
                return;
            }
            uint8_t *dst = Adp->RxSlots[slotIdx].Buf;
            RtlCopyMemory(dst, Pkt, hdrLen);
            RtlCopyMemory(dst + hdrLen, Pkt + hdrLen + off, segLen);

            uint8_t *segIp6 = dst + USB4NET_ETH_HDR_SIZE;
            uint32_t tcpTot = tcpHdrLen + segLen;
            segIp6[4] = (uint8_t)(tcpTot >> 8);
            segIp6[5] = (uint8_t)(tcpTot & 0xFFu);

            uint8_t *segTcp = segIp6 + 40u;
            uint32_t seq = baseSeq + off;
            segTcp[4] = (uint8_t)(seq >> 24);
            segTcp[5] = (uint8_t)((seq >> 16) & 0xFFu);
            segTcp[6] = (uint8_t)((seq >> 8) & 0xFFu);
            segTcp[7] = (uint8_t)(seq & 0xFFu);
            uint8_t flags = baseFlags;
            if (!isLast) flags &= (uint8_t)~0x09u;
            if (segIdx > 0u) flags &= (uint8_t)~0x80u;
            segTcp[13] = flags;
            segTcp[16] = 0;
            segTcp[17] = 0;

            uint32_t sum = InetSumAdd(0u, segIp6 + 8u, 32u) + 6u + tcpTot;
            sum = InetSumAdd(sum, segTcp, tcpTot);
            uint16_t tcpCsum = InetSumFold(sum);
            segTcp[16] = (uint8_t)(tcpCsum >> 8);
            segTcp[17] = (uint8_t)(tcpCsum & 0xFFu);

            AppendRxSlot(Adp, Batch, slotIdx, hdrLen + segLen);
        }
        return;
    }

    Adp->RxErr++;
}

static VOID Usb4NetWorkerThread(PVOID Context)
{
    PUSB4NET_ADAPTER adp = (PUSB4NET_ADAPTER)Context;
    LARGE_INTEGER idleDelay;
    idleDelay.QuadPart = -2000LL; /* 200 us when active & idle for sub-ms TCP RTT */
    LARGE_INTEGER slowDelay;
    slowDelay.QuadPart = -2500000LL; /* 250 ms while unbound, disconnected, paused, or display off */
    PVOID waitObjects[2] = { &adp->StopEvent, &adp->WakeEvent };

    uint32_t linkCheckDiv = 0;

    while (InterlockedCompareExchange(&adp->Halting, 0, 0) == 0) {
        BOOLEAN dispOff = InterlockedCompareExchange(&adp->DisplayOff, 0, 0) != 0;

        if (!adp->Bound) {
            if (!BindUsb4Interface(adp)) {
                NTSTATUS ws = KeWaitForMultipleObjects(
                    2, waitObjects, WaitAny, Executive, KernelMode, FALSE,
                    dispOff ? NULL : &slowDelay, NULL);
                if (ws == STATUS_WAIT_0)
                    break;
                continue;
            }
        }

        /* Periodically check link state (every ~200-250 ms, or immediately on bind/wake) */
        if (linkCheckDiv == 0) {
            BOOLEAN conn = FALSE;
            uint32_t gbps = 0;
            uint8_t mac[6] = { 0 };
            adp->Iface.QueryLink(adp->Iface.Context, &conn, &gbps, mac);
            if (conn != adp->LinkConnected || (conn && gbps != adp->LinkSpeedGbps)) {
                adp->LinkConnected = conn;
                adp->LinkSpeedGbps = gbps;
                IndicateLinkState(adp, conn, gbps);
            }
            linkCheckDiv = (dispOff || !adp->LinkConnected) ? 1u : 1000u;
        }
        linkCheckDiv--;

        if (!adp->LinkConnected || InterlockedCompareExchange(&adp->Paused, 0, 0) != 0) {
            /* Disconnected or paused: never spin at 5,000 Hz (200 us).
             * Sleep indefinitely while display is off (woken on DisplayOn/Restart/Halt)
             * or poll at 250 ms when display is on. */
            linkCheckDiv = 0;
            NTSTATUS ws = KeWaitForMultipleObjects(
                2, waitObjects, WaitAny, Executive, KernelMode, FALSE,
                dispOff ? NULL : &slowDelay, NULL);
            if (ws == STATUS_WAIT_0)
                break;
            continue;
        }

        /* High-throughput burst RX loop with 64 KiB TSO4/TSO6 segmentation */
        USB4NET_RX_BATCH batch = { NULL, NULL, 0, 0 };
        for (uint32_t pktIter = 0; pktIter < 128u; pktIter++) {
            if (InterlockedCompareExchange(&adp->Halting, 0, 0) != 0 ||
                InterlockedCompareExchange(&adp->Paused, 0, 0) != 0) {
                break;
            }
            uint32_t pktLen = 0;
            if (!adp->Iface.RecvEthernet(adp->Iface.Context, adp->RxSuperBuf,
                                         USB4NET_SUPER_BUF_SIZE, &pktLen)) {
                break;
            }
            DispatchRxPacket(adp, &batch, adp->RxSuperBuf, pktLen);
        }
        FlushRxBatch(adp, &batch);

        if (batch.TotalIndicated == 0) {
            PLARGE_INTEGER delay = dispOff ? &slowDelay : &idleDelay;
            if (dispOff)
                linkCheckDiv = 0;
            NTSTATUS ws = KeWaitForMultipleObjects(
                2, waitObjects, WaitAny, Executive, KernelMode, FALSE, delay, NULL);
            if (ws == STATUS_WAIT_0)
                break;
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* -------------------------------------------------------------------------
 * NDIS 6.30 Miniport Callbacks
 * ------------------------------------------------------------------------- */

static NDIS_STATUS MiniportInitializeEx(
    NDIS_HANDLE MiniportAdapterHandle,
    NDIS_HANDLE MiniportDriverContext,
    PNDIS_MINIPORT_INIT_PARAMETERS MiniportInitParameters
)
{
    UNREFERENCED_PARAMETER(MiniportDriverContext);
    UNREFERENCED_PARAMETER(MiniportInitParameters);

    PUSB4NET_ADAPTER adp = (PUSB4NET_ADAPTER)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*adp), USB4NET_TAG);
    if (!adp) {
        return NDIS_STATUS_RESOURCES;
    }
    RtlZeroMemory(adp, sizeof(*adp));
    adp->MiniportHandle = MiniportAdapterHandle;
    adp->Paused = 1;
    adp->PacketFilter = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_BROADCAST | NDIS_PACKET_TYPE_MULTICAST;

    /* Default locally administered MAC (updated from AppleUsb4 on bind) */
    adp->PermanentMac[0] = 0x22u;
    adp->PermanentMac[1] = 0xA0u;
    adp->PermanentMac[2] = 0x60u;
    adp->PermanentMac[3] = 0x31u;
    adp->PermanentMac[4] = 0x02u;
    adp->PermanentMac[5] = 0x40u;
    RtlCopyMemory(adp->CurrentMac, adp->PermanentMac, 6u);

    KeInitializeEvent(&adp->StopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&adp->WakeEvent, SynchronizationEvent, FALSE);

    /* Opportunistic bind before reporting MAC to NDIS */
    (void)BindUsb4Interface(adp);

    if (!NT_SUCCESS(AllocRxPool(adp))) {
        UnbindUsb4Interface(adp);
        ExFreePoolWithTag(adp, USB4NET_TAG);
        return NDIS_STATUS_RESOURCES;
    }

    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES regAttrs;
    RtlZeroMemory(&regAttrs, sizeof(regAttrs));
    regAttrs.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    regAttrs.Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    regAttrs.Header.Size     = NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    regAttrs.MiniportAdapterContext = adp;
    regAttrs.AttributeFlags  = NDIS_MINIPORT_ATTRIBUTES_NO_HALT_ON_SUSPEND |
                               NDIS_MINIPORT_ATTRIBUTES_SURPRISE_REMOVE_OK;
    regAttrs.CheckForHangTimeInSeconds = 0;
    regAttrs.InterfaceType   = NdisInterfaceInternal;

    NDIS_STATUS status = NdisMSetMiniportAttributes(MiniportAdapterHandle,
                                                    (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&regAttrs);
    if (status != NDIS_STATUS_SUCCESS) {
        FreeRxPool(adp);
        UnbindUsb4Interface(adp);
        ExFreePoolWithTag(adp, USB4NET_TAG);
        return status;
    }

    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES genAttrs;
    RtlZeroMemory(&genAttrs, sizeof(genAttrs));
    genAttrs.Header.Type          = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    genAttrs.Header.Revision      = NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    genAttrs.Header.Size          = NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    genAttrs.MediaType            = NdisMedium802_3;
    genAttrs.PhysicalMediumType   = NdisPhysicalMedium802_3;
    genAttrs.MtuSize              = USB4NET_MTU;
    genAttrs.MaxXmitLinkSpeed     = USB4NET_MAX_LINK_SPEED_BPS;
    genAttrs.MaxRcvLinkSpeed      = USB4NET_MAX_LINK_SPEED_BPS;
    genAttrs.XmitLinkSpeed        = NDIS_LINK_SPEED_UNKNOWN;
    genAttrs.RcvLinkSpeed         = NDIS_LINK_SPEED_UNKNOWN;
    genAttrs.MediaConnectState    = MediaConnectStateDisconnected;
    genAttrs.MediaDuplexState     = MediaDuplexStateFull;
    genAttrs.LookaheadSize        = USB4NET_MTU;
    genAttrs.MacOptions           = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA |
                                    NDIS_MAC_OPTION_TRANSFERS_NOT_PEND |
                                    NDIS_MAC_OPTION_NO_LOOPBACK;
    genAttrs.SupportedPacketFilters = NDIS_PACKET_TYPE_DIRECTED |
                                      NDIS_PACKET_TYPE_MULTICAST |
                                      NDIS_PACKET_TYPE_ALL_MULTICAST |
                                      NDIS_PACKET_TYPE_BROADCAST |
                                      NDIS_PACKET_TYPE_PROMISCUOUS;
    genAttrs.MaxMulticastListSize = USB4NET_MAX_MCAST;
    genAttrs.MacAddressLength     = 6u;
    RtlCopyMemory(genAttrs.PermanentMacAddress, adp->PermanentMac, 6u);
    RtlCopyMemory(genAttrs.CurrentMacAddress, adp->CurrentMac, 6u);
    genAttrs.RecvScaleCapabilities = NULL;
    genAttrs.AccessType           = NET_IF_ACCESS_BROADCAST;
    genAttrs.DirectionType        = NET_IF_DIRECTION_SENDRECEIVE;
    genAttrs.ConnectionType       = NET_IF_CONNECTION_DEDICATED;
    genAttrs.IfType               = IF_TYPE_ETHERNET_CSMACD;
    genAttrs.IfConnectorPresent   = TRUE;
    genAttrs.SupportedStatistics  = NDIS_STATISTICS_XMIT_OK_SUPPORTED |
                                    NDIS_STATISTICS_RCV_OK_SUPPORTED |
                                    NDIS_STATISTICS_XMIT_ERROR_SUPPORTED |
                                    NDIS_STATISTICS_RCV_ERROR_SUPPORTED |
                                    NDIS_STATISTICS_DIRECTED_FRAMES_RCV_SUPPORTED |
                                    NDIS_STATISTICS_DIRECTED_FRAMES_XMIT_SUPPORTED;
    genAttrs.SupportedPauseFunctions = NdisPauseFunctionsUnsupported;
    genAttrs.DataBackFillSize     = 0;
    genAttrs.ContextBackFillSize  = 0;
    genAttrs.SupportedOidList     = (PNDIS_OID)gSupportedOids;
    genAttrs.SupportedOidListLength = sizeof(gSupportedOids);

    status = NdisMSetMiniportAttributes(MiniportAdapterHandle,
                                        (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&genAttrs);
    if (status != NDIS_STATUS_SUCCESS) {
        FreeRxPool(adp);
        UnbindUsb4Interface(adp);
        ExFreePoolWithTag(adp, USB4NET_TAG);
        return status;
    }

    {
        PDEVICE_OBJECT fdo = NULL;
        NdisMGetDeviceProperty(MiniportAdapterHandle, NULL, &fdo, NULL, NULL, NULL);
        if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
                fdo,
                &kUsb4NetGuidConsoleDisplayState,
                Usb4NetDisplayStateCallback,
                adp,
                &adp->DisplayPowerHandle))) {
            adp->DisplayPowerHandle = NULL;
        }
    }

    HANDLE threadHandle = NULL;
    NTSTATUS ntSt = PsCreateSystemThread(&threadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                                         Usb4NetWorkerThread, adp);
    if (!NT_SUCCESS(ntSt)) {
        if (adp->DisplayPowerHandle != NULL) {
            PoUnregisterPowerSettingCallback(adp->DisplayPowerHandle);
            adp->DisplayPowerHandle = NULL;
        }
        FreeRxPool(adp);
        UnbindUsb4Interface(adp);
        ExFreePoolWithTag(adp, USB4NET_TAG);
        return NDIS_STATUS_RESOURCES;
    }
    ObReferenceObjectByHandle(threadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                              (PVOID *)&adp->WorkerThread, NULL);
    ZwClose(threadHandle);

    USB4NET_LOG(DPFLTR_INFO_LEVEL, "MiniportInitializeEx OK\n");
    return NDIS_STATUS_SUCCESS;
}

static VOID MiniportHaltEx(NDIS_HANDLE MiniportAdapterContext, NDIS_HALT_ACTION HaltAction)
{
    UNREFERENCED_PARAMETER(HaltAction);
    PUSB4NET_ADAPTER adp = (PUSB4NET_ADAPTER)MiniportAdapterContext;

    InterlockedExchange(&adp->Paused, 1);
    InterlockedExchange(&adp->Halting, 1);
    if (adp->DisplayPowerHandle != NULL) {
        PoUnregisterPowerSettingCallback(adp->DisplayPowerHandle);
        adp->DisplayPowerHandle = NULL;
    }
    KeSetEvent(&adp->StopEvent, IO_NO_INCREMENT, FALSE);

    if (adp->WorkerThread) {
        KeWaitForSingleObject(adp->WorkerThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(adp->WorkerThread);
        adp->WorkerThread = NULL;
    }

    /* Wait for NDIS to return all indicated RX NBLs before freeing pool */
    LARGE_INTEGER wait;
    wait.QuadPart = -10000LL;
    for (int i = 0; i < 500 && InterlockedCompareExchange(&adp->OutstandingRx, 0, 0) > 0; i++) {
        KeDelayExecutionThread(KernelMode, FALSE, &wait);
    }

    UnbindUsb4Interface(adp);
    FreeRxPool(adp);
    ExFreePoolWithTag(adp, USB4NET_TAG);
}

static NDIS_STATUS MiniportPause(NDIS_HANDLE MiniportAdapterContext, PNDIS_MINIPORT_PAUSE_PARAMETERS Params)
{
    UNREFERENCED_PARAMETER(Params);
    PUSB4NET_ADAPTER adp = (PUSB4NET_ADAPTER)MiniportAdapterContext;
    InterlockedExchange(&adp->Paused, 1);
    LARGE_INTEGER wait;
    wait.QuadPart = -10000LL;
    for (int i = 0; i < 200 && InterlockedCompareExchange(&adp->OutstandingRx, 0, 0) > 0; i++) {
        KeDelayExecutionThread(KernelMode, FALSE, &wait);
    }
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS MiniportRestart(NDIS_HANDLE MiniportAdapterContext, PNDIS_MINIPORT_RESTART_PARAMETERS Params)
{
    UNREFERENCED_PARAMETER(Params);
    PUSB4NET_ADAPTER adp = (PUSB4NET_ADAPTER)MiniportAdapterContext;
    InterlockedExchange(&adp->Paused, 0);
    KeSetEvent(&adp->WakeEvent, IO_NO_INCREMENT, FALSE);
    return NDIS_STATUS_SUCCESS;
}

static VOID MiniportSendNetBufferLists(
    NDIS_HANDLE MiniportAdapterContext,
    PNET_BUFFER_LIST NetBufferLists,
    NDIS_PORT_NUMBER PortNumber,
    ULONG SendFlags
)
{
    UNREFERENCED_PARAMETER(PortNumber);
    PUSB4NET_ADAPTER adp = (PUSB4NET_ADAPTER)MiniportAdapterContext;
    BOOLEAN dispatchLevel = NDIS_TEST_SEND_AT_DISPATCH_LEVEL(SendFlags);

    uint8_t stackBuf[2048];

    for (PNET_BUFFER_LIST nbl = NetBufferLists; nbl != NULL; nbl = NET_BUFFER_LIST_NEXT_NBL(nbl)) {
        if (!adp->Bound || !adp->LinkConnected || InterlockedCompareExchange(&adp->Paused, 0, 0) != 0) {
            NET_BUFFER_LIST_STATUS(nbl) = NDIS_STATUS_MEDIA_DISCONNECTED;
            adp->TxErr++;
            continue;
        }

        NDIS_STATUS nblStatus = NDIS_STATUS_SUCCESS;
        for (PNET_BUFFER nb = NET_BUFFER_LIST_FIRST_NB(nbl); nb != NULL; nb = NET_BUFFER_NEXT_NB(nb)) {
            ULONG len = NET_BUFFER_DATA_LENGTH(nb);
            if (len < USB4NET_ETH_HDR_SIZE || len > USB4NET_RX_BUF_SIZE) {
                nblStatus = NDIS_STATUS_INVALID_LENGTH;
                adp->TxErr++;
                continue;
            }

            uint8_t *heapBuf = NULL;
            uint8_t *copyTarget = stackBuf;
            if (len > sizeof(stackBuf)) {
                heapBuf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, len, USB4NET_TAG);
                if (!heapBuf) {
                    nblStatus = NDIS_STATUS_RESOURCES;
                    adp->TxErr++;
                    continue;
                }
                copyTarget = heapBuf;
            }

            const uint8_t *data = (const uint8_t *)NdisGetDataBuffer(nb, len, copyTarget, 1, 0);
            if (!data) {
                if (heapBuf) ExFreePoolWithTag(heapBuf, USB4NET_TAG);
                nblStatus = NDIS_STATUS_RESOURCES;
                adp->TxErr++;
                continue;
            }

            NTSTATUS txSt = STATUS_INSUFFICIENT_RESOURCES;
            for (int retry = 0; retry < 2; retry++) {
                txSt = adp->Iface.SendEthernet(adp->Iface.Context, data, len);
                if (txSt != STATUS_INSUFFICIENT_RESOURCES) {
                    break;
                }
                KeStallExecutionProcessor(5);
            }

            if (heapBuf) {
                ExFreePoolWithTag(heapBuf, USB4NET_TAG);
            }

            if (NT_SUCCESS(txSt)) {
                adp->TxOk++;
                adp->TxBytes += len;
            } else {
                nblStatus = NDIS_STATUS_FAILURE;
                adp->TxErr++;
            }
        }
        NET_BUFFER_LIST_STATUS(nbl) = nblStatus;
    }

    NdisMSendNetBufferListsComplete(
        adp->MiniportHandle,
        NetBufferLists,
        dispatchLevel ? NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0
    );
}

static VOID MiniportReturnNetBufferLists(
    NDIS_HANDLE MiniportAdapterContext,
    PNET_BUFFER_LIST NetBufferLists,
    ULONG ReturnFlags
)
{
    UNREFERENCED_PARAMETER(ReturnFlags);
    PUSB4NET_ADAPTER adp = (PUSB4NET_ADAPTER)MiniportAdapterContext;

    LONG returned = 0;
    PNET_BUFFER_LIST cur = NetBufferLists;
    while (cur != NULL) {
        PNET_BUFFER_LIST next = NET_BUFFER_LIST_NEXT_NBL(cur);
        NET_BUFFER_LIST_NEXT_NBL(cur) = NULL;
        uint32_t slotIdx = (uint32_t)(uintptr_t)cur->MiniportReserved[0];
        if (slotIdx < USB4NET_RX_POOL_COUNT) {
            PushRxSlot(adp, slotIdx);
        }
        returned++;
        cur = next;
    }
    if (returned > 0) {
        InterlockedAdd(&adp->OutstandingRx, -returned);
    }
}

static VOID MiniportCancelSend(NDIS_HANDLE MiniportAdapterContext, PVOID CancelId)
{
    UNREFERENCED_PARAMETER(MiniportAdapterContext);
    UNREFERENCED_PARAMETER(CancelId);
}

static VOID MiniportShutdownEx(NDIS_HANDLE MiniportAdapterContext, NDIS_SHUTDOWN_ACTION ShutdownAction)
{
    UNREFERENCED_PARAMETER(ShutdownAction);
    PUSB4NET_ADAPTER adp = (PUSB4NET_ADAPTER)MiniportAdapterContext;
    InterlockedExchange(&adp->Paused, 1);
    InterlockedExchange(&adp->Halting, 1);
    KeSetEvent(&adp->StopEvent, IO_NO_INCREMENT, FALSE);
}

static VOID MiniportDevicePnPEventNotify(NDIS_HANDLE MiniportAdapterContext, PNET_DEVICE_PNP_EVENT NetDevicePnPEvent)
{
    UNREFERENCED_PARAMETER(MiniportAdapterContext);
    UNREFERENCED_PARAMETER(NetDevicePnPEvent);
}

static NDIS_STATUS MiniportOidRequest(NDIS_HANDLE MiniportAdapterContext, PNDIS_OID_REQUEST OidRequest)
{
    PUSB4NET_ADAPTER adp = (PUSB4NET_ADAPTER)MiniportAdapterContext;
    NDIS_STATUS status = NDIS_STATUS_SUCCESS;

    if (OidRequest->RequestType == NdisRequestQueryInformation ||
        OidRequest->RequestType == NdisRequestQueryStatistics) {
        NDIS_OID oid = OidRequest->DATA.QUERY_INFORMATION.Oid;
        PVOID buf = OidRequest->DATA.QUERY_INFORMATION.InformationBuffer;
        ULONG len = OidRequest->DATA.QUERY_INFORMATION.InformationBufferLength;
        ULONG u32Val = 0;
        ULONG64 u64Val = 0;
        const void *src = &u32Val;
        ULONG srcLen = sizeof(u32Val);
        static const char vendorDesc[] = "Aurora Silicon Apple USB4 Thunderbolt Networking";
        NDIS_STATISTICS_INFO stats;
        NDIS_LINK_STATE linkState;
        NDIS_INTERRUPT_MODERATION_PARAMETERS intrMod;

        switch (oid) {
        case OID_GEN_SUPPORTED_LIST:
            src = gSupportedOids;
            srcLen = sizeof(gSupportedOids);
            break;
        case OID_GEN_HARDWARE_STATUS:
            u32Val = NdisHardwareStatusReady;
            break;
        case OID_GEN_MEDIA_SUPPORTED:
        case OID_GEN_MEDIA_IN_USE:
            u32Val = NdisMedium802_3;
            break;
        case OID_GEN_MAXIMUM_LOOKAHEAD:
        case OID_GEN_CURRENT_LOOKAHEAD:
        case OID_GEN_MAXIMUM_FRAME_SIZE:
            u32Val = USB4NET_MTU;
            break;
        case OID_GEN_MAXIMUM_TOTAL_SIZE:
        case OID_GEN_TRANSMIT_BLOCK_SIZE:
        case OID_GEN_RECEIVE_BLOCK_SIZE:
            u32Val = USB4NET_MAX_FRAME_SIZE;
            break;
        case OID_GEN_TRANSMIT_BUFFER_SPACE:
        case OID_GEN_RECEIVE_BUFFER_SPACE:
            u32Val = USB4NET_RX_POOL_COUNT * USB4NET_RX_BUF_SIZE;
            break;
        case OID_GEN_LINK_SPEED: {
            ULONG speed100bps = adp->LinkConnected
                                    ? (ULONG)((adp->LinkSpeedGbps ? adp->LinkSpeedGbps : 20u) * 10000000u)
                                    : 0u;
            u32Val = speed100bps;
            break;
        }
        case OID_GEN_VENDOR_ID:
            u32Val = 0x00A06031u;
            break;
        case OID_GEN_VENDOR_DESCRIPTION:
            src = vendorDesc;
            srcLen = sizeof(vendorDesc);
            break;
        case OID_GEN_VENDOR_DRIVER_VERSION:
            u32Val = 0x00010000u;
            break;
        case OID_GEN_DRIVER_VERSION:
            u32Val = (6u << 8) | 30u;
            srcLen = sizeof(USHORT);
            break;
        case OID_GEN_CURRENT_PACKET_FILTER:
            u32Val = adp->PacketFilter;
            break;
        case OID_GEN_MAC_OPTIONS:
            u32Val = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA |
                     NDIS_MAC_OPTION_TRANSFERS_NOT_PEND |
                     NDIS_MAC_OPTION_NO_LOOPBACK;
            break;
        case OID_GEN_MEDIA_CONNECT_STATUS:
            u32Val = adp->LinkConnected ? NdisMediaStateConnected : NdisMediaStateDisconnected;
            break;
        case OID_GEN_MAXIMUM_SEND_PACKETS:
            u32Val = 64u;
            break;
        case OID_GEN_XMIT_OK:
            u64Val = adp->TxOk;
            src = &u64Val;
            srcLen = (len >= sizeof(u64Val)) ? sizeof(u64Val) : sizeof(ULONG);
            break;
        case OID_GEN_RCV_OK:
            u64Val = adp->RxOk;
            src = &u64Val;
            srcLen = (len >= sizeof(u64Val)) ? sizeof(u64Val) : sizeof(ULONG);
            break;
        case OID_GEN_XMIT_ERROR:
            u32Val = (ULONG)adp->TxErr;
            break;
        case OID_GEN_RCV_ERROR:
            u32Val = (ULONG)adp->RxErr;
            break;
        case OID_GEN_RCV_NO_BUFFER:
        case OID_802_3_RCV_ERROR_ALIGNMENT:
        case OID_802_3_XMIT_ONE_COLLISION:
        case OID_802_3_XMIT_MORE_COLLISIONS:
            u32Val = 0u;
            break;
        case OID_GEN_STATISTICS:
            RtlZeroMemory(&stats, sizeof(stats));
            stats.Header.Type     = NDIS_OBJECT_TYPE_DEFAULT;
            stats.Header.Revision = NDIS_STATISTICS_INFO_REVISION_1;
            stats.Header.Size     = NDIS_SIZEOF_STATISTICS_INFO_REVISION_1;
            stats.SupportedStatistics = NDIS_STATISTICS_XMIT_OK_SUPPORTED |
                                        NDIS_STATISTICS_RCV_OK_SUPPORTED |
                                        NDIS_STATISTICS_XMIT_ERROR_SUPPORTED |
                                        NDIS_STATISTICS_RCV_ERROR_SUPPORTED |
                                        NDIS_STATISTICS_DIRECTED_FRAMES_RCV_SUPPORTED |
                                        NDIS_STATISTICS_DIRECTED_FRAMES_XMIT_SUPPORTED;
            stats.ifInErrors  = adp->RxErr;
            stats.ifOutErrors = adp->TxErr;
            stats.ifHCInOctets  = adp->RxBytes;
            stats.ifHCOutOctets = adp->TxBytes;
            stats.ifHCInUcastPkts  = adp->RxOk;
            stats.ifHCOutUcastPkts = adp->TxOk;
            src = &stats;
            srcLen = sizeof(stats);
            break;
        case OID_GEN_LINK_STATE:
            RtlZeroMemory(&linkState, sizeof(linkState));
            linkState.Header.Type     = NDIS_OBJECT_TYPE_DEFAULT;
            linkState.Header.Revision = NDIS_LINK_STATE_REVISION_1;
            linkState.Header.Size     = NDIS_SIZEOF_LINK_STATE_REVISION_1;
            linkState.MediaConnectState = adp->LinkConnected ? MediaConnectStateConnected : MediaConnectStateDisconnected;
            linkState.MediaDuplexState  = adp->LinkConnected ? MediaDuplexStateFull : MediaDuplexStateUnknown;
            linkState.XmitLinkSpeed     = adp->LinkConnected ? ((ULONG64)(adp->LinkSpeedGbps ? adp->LinkSpeedGbps : 20u) * 1000000000ULL) : 0ULL;
            linkState.RcvLinkSpeed      = linkState.XmitLinkSpeed;
            linkState.PauseFunctions    = NdisPauseFunctionsUnsupported;
            src = &linkState;
            srcLen = sizeof(linkState);
            break;
        case OID_GEN_INTERRUPT_MODERATION:
            RtlZeroMemory(&intrMod, sizeof(intrMod));
            intrMod.Header.Type     = NDIS_OBJECT_TYPE_DEFAULT;
            intrMod.Header.Revision = NDIS_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
            intrMod.Header.Size     = NDIS_SIZEOF_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
            intrMod.InterruptModeration = NdisInterruptModerationNotSupported;
            src = &intrMod;
            srcLen = sizeof(intrMod);
            break;
        case OID_802_3_PERMANENT_ADDRESS:
            src = adp->PermanentMac;
            srcLen = 6u;
            break;
        case OID_802_3_CURRENT_ADDRESS:
            src = adp->CurrentMac;
            srcLen = 6u;
            break;
        case OID_802_3_MAXIMUM_LIST_SIZE:
            u32Val = USB4NET_MAX_MCAST;
            break;
        case OID_802_3_MULTICAST_LIST:
            src = adp->MulticastList;
            srcLen = adp->MulticastCount * 6u;
            break;
        default:
            return NDIS_STATUS_NOT_SUPPORTED;
        }

        if (len < srcLen) {
            OidRequest->DATA.QUERY_INFORMATION.BytesNeeded = srcLen;
            return NDIS_STATUS_BUFFER_TOO_SHORT;
        }
        if (srcLen > 0) {
            RtlCopyMemory(buf, src, srcLen);
        }
        OidRequest->DATA.QUERY_INFORMATION.BytesWritten = srcLen;
        return NDIS_STATUS_SUCCESS;
    }

    if (OidRequest->RequestType == NdisRequestSetInformation) {
        NDIS_OID oid = OidRequest->DATA.SET_INFORMATION.Oid;
        PVOID buf = OidRequest->DATA.SET_INFORMATION.InformationBuffer;
        ULONG len = OidRequest->DATA.SET_INFORMATION.InformationBufferLength;

        switch (oid) {
        case OID_GEN_CURRENT_PACKET_FILTER:
            if (len < sizeof(ULONG)) {
                OidRequest->DATA.SET_INFORMATION.BytesNeeded = sizeof(ULONG);
                return NDIS_STATUS_INVALID_LENGTH;
            }
            adp->PacketFilter = *(ULONG *)buf;
            OidRequest->DATA.SET_INFORMATION.BytesRead = sizeof(ULONG);
            return NDIS_STATUS_SUCCESS;

        case OID_GEN_CURRENT_LOOKAHEAD:
            if (len < sizeof(ULONG)) {
                return NDIS_STATUS_INVALID_LENGTH;
            }
            OidRequest->DATA.SET_INFORMATION.BytesRead = sizeof(ULONG);
            return NDIS_STATUS_SUCCESS;

        case OID_802_3_MULTICAST_LIST:
            if ((len % 6u) != 0 || (len / 6u) > USB4NET_MAX_MCAST) {
                return NDIS_STATUS_INVALID_LENGTH;
            }
            adp->MulticastCount = len / 6u;
            if (len > 0) {
                RtlCopyMemory(adp->MulticastList, buf, len);
            }
            OidRequest->DATA.SET_INFORMATION.BytesRead = len;
            return NDIS_STATUS_SUCCESS;

        case OID_GEN_LINK_PARAMETERS:
            OidRequest->DATA.SET_INFORMATION.BytesRead = len;
            return NDIS_STATUS_SUCCESS;

        default:
            return NDIS_STATUS_NOT_SUPPORTED;
        }
    }

    return status;
}

static VOID MiniportCancelOidRequest(NDIS_HANDLE MiniportAdapterContext, PVOID RequestId)
{
    UNREFERENCED_PARAMETER(MiniportAdapterContext);
    UNREFERENCED_PARAMETER(RequestId);
}

static VOID MiniportDriverUnload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    if (gMiniportDriverHandle) {
        NdisMDeregisterMiniportDriver(gMiniportDriverHandle);
        gMiniportDriverHandle = NULL;
    }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS mpChar;
    RtlZeroMemory(&mpChar, sizeof(mpChar));

    mpChar.Header.Type     = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    mpChar.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    mpChar.Header.Size     = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;

    mpChar.MajorNdisVersion = 6;
    mpChar.MinorNdisVersion = 30;
    mpChar.MajorDriverVersion = 1;
    mpChar.MinorDriverVersion = 0;

    mpChar.InitializeHandlerEx        = MiniportInitializeEx;
    mpChar.HaltHandlerEx              = MiniportHaltEx;
    mpChar.UnloadHandler              = MiniportDriverUnload;
    mpChar.PauseHandler               = MiniportPause;
    mpChar.RestartHandler             = MiniportRestart;
    mpChar.OidRequestHandler          = MiniportOidRequest;
    mpChar.CancelOidRequestHandler    = MiniportCancelOidRequest;
    mpChar.SendNetBufferListsHandler  = MiniportSendNetBufferLists;
    mpChar.ReturnNetBufferListsHandler = MiniportReturnNetBufferLists;
    mpChar.CancelSendHandler          = MiniportCancelSend;
    mpChar.DevicePnPEventNotifyHandler = MiniportDevicePnPEventNotify;
    mpChar.ShutdownHandlerEx          = MiniportShutdownEx;

    NDIS_STATUS st = NdisMRegisterMiniportDriver(DriverObject, RegistryPath, NULL,
                                                 &mpChar, &gMiniportDriverHandle);
    if (st != NDIS_STATUS_SUCCESS) {
        USB4NET_LOG(DPFLTR_ERROR_LEVEL, "NdisMRegisterMiniportDriver failed 0x%08x\n", st);
        return STATUS_UNSUCCESSFUL;
    }

    USB4NET_LOG(DPFLTR_INFO_LEVEL, "AppleUsb4Net NDIS 6.30 miniport registered\n");
    return STATUS_SUCCESS;
}
