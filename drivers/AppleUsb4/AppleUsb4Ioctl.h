/* SPDX-License-Identifier: MIT */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif
#include <stdint.h>

#define APPLE_USB4_DEVICE_NAME       L"\\Device\\AppleUsb4"
#define APPLE_USB4_DOS_DEVICE_NAME   L"\\DosDevices\\AppleUsb4"
#define APPLE_USB4_WIN32_DEVICE_NAME "\\\\.\\AppleUsb4"

#define FILE_DEVICE_APPLE_USB4       0x8159u

#define IOCTL_APPLE_USB4_GET_STATUS \
    CTL_CODE(FILE_DEVICE_APPLE_USB4, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_USB4_START \
    CTL_CODE(FILE_DEVICE_APPLE_USB4, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_USB4_STOP \
    CTL_CODE(FILE_DEVICE_APPLE_USB4, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_USB4_CFG_READ \
    CTL_CODE(FILE_DEVICE_APPLE_USB4, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_USB4_CFG_WRITE \
    CTL_CODE(FILE_DEVICE_APPLE_USB4, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_USB4_PROBE_LINK \
    CTL_CODE(FILE_DEVICE_APPLE_USB4, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_USB4_QUIESCE \
    CTL_CODE(FILE_DEVICE_APPLE_USB4, 0x806, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_USB4_GET_NET_STATUS \
    CTL_CODE(FILE_DEVICE_APPLE_USB4, 0x807, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_USB4_NET_GET_IFACE \
    CTL_CODE(FILE_DEVICE_APPLE_USB4, 0x808, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define APPLE_USB4_TBIP_OFF             0u
#define APPLE_USB4_TBIP_DISCOVERING     1u
#define APPLE_USB4_TBIP_LOGGING_IN      2u
#define APPLE_USB4_TBIP_CONNECTED       3u

#define APPLE_USB4_MAX_PORTS 4u

#define APPLE_USB4_STATE_OFF            0u
#define APPLE_USB4_STATE_STARTING       1u
#define APPLE_USB4_STATE_RTKIT_UP       2u
#define APPLE_USB4_STATE_NHI_UP         3u
#define APPLE_USB4_STATE_LINK_UP        4u
#define APPLE_USB4_STATE_TUNNELS_UP     5u
#define APPLE_USB4_STATE_XDOMAIN        6u
#define APPLE_USB4_STATE_ERROR          7u

#define APPLE_USB4_IOMMU_IDENTITY       0u
#define APPLE_USB4_IOMMU_STRICT         1u
#define APPLE_USB4_IOMMU_BYPASS         2u
#define APPLE_USB4_IOMMU_DISABLED       3u

#pragma pack(push, 1)

typedef struct _APPLE_USB4_PORT_STATUS {
    uint32_t Present;
    uint32_t PortIndex;
    uint32_t State;
    uint32_t LastError;
    uint32_t FailStage;

    uint32_t CableInfo;
    uint32_t HopCount;
    uint32_t RtkitVersion;
    uint32_t M3Stat;
    uint32_t DartParams1;
    uint32_t DartParams2;
    uint32_t DartParams3;
    uint32_t DartFaultCount;

    /* Host router (route 0) identity */
    uint16_t HostVendorId;
    uint16_t HostDeviceId;
    uint8_t  HostMaxPort;
    uint8_t  HostUsb4Version;
    uint8_t  HostLanePort;
    uint8_t  HostUsb3Port;
    uint8_t  HostPciePort;
    uint8_t  Reserved0[3];
    uint32_t HostUuid[4];

    /* Physical USB4 lane telemetry */
    uint32_t LaneCapOffset;
    uint32_t LaneCs0;
    uint32_t LaneCs1;
    uint32_t LinkSpeedGbps;   /* Total aggregate Gbps: 10, 20, 40 */
    uint32_t LinkWidth;       /* 1 or 2 lanes */
    uint32_t LinkBonded;
    uint32_t LinkUp;

    /* Downstream router (route 1) or XDomain peer */
    uint32_t PeerPresent;
    uint32_t PeerIsXDomain;
    uint16_t PeerVendorId;
    uint16_t PeerDeviceId;
    uint8_t  PeerMaxPort;
    uint8_t  PeerUsb4Version;
    uint8_t  PeerUsb3UpPort;
    uint8_t  PeerPcieUpPort;
    uint32_t PeerUuid[4];

    /* Active tunnels & counters */
    uint32_t Usb3TunnelActive;
    uint32_t PcieTunnelActive;
    uint32_t PipeRoutedUsb4;
    uint32_t PcieLinkUp;
    uint32_t PcieRootId;
    uint32_t PcieDownstreamId;

    uint32_t TxPackets;
    uint32_t RxPackets;
    uint32_t IrqCount;
    uint32_t StartCount;
    uint32_t DromLength;

    /* Thunderbolt PCIe IOMMU (dart-apciec) & eGPU Resizable BAR telemetry (v2) */
    uint8_t  IommuRequestedMode;
    uint8_t  IommuActiveMode;
    uint8_t  IommuActive;
    uint8_t  IommuBypassFallback;
    uint8_t  IommuFourLevel;
    uint8_t  RebarPolicyEnabled;
    uint8_t  EgpuPresent;
    uint8_t  EgpuRebarSupported;
    uint8_t  EgpuRebarActive;
    uint8_t  EgpuRebarBarIndex;
    uint16_t EgpuBdf;
    uint16_t EgpuVendorId;
    uint16_t EgpuDeviceId;
    uint32_t EgpuClassCode;
    uint32_t EgpuRebarBarSizeMiB;
    uint32_t EgpuRebarMaxSupportedMiB;
    uint32_t IommuFaultCount;
    uint64_t IommuMappedMiB;
    uint64_t EgpuVramBarBase;
    uint64_t PortMmio64Base;
    uint64_t PortMmio64Size;
} APPLE_USB4_PORT_STATUS, *PAPPLE_USB4_PORT_STATUS;

typedef struct _APPLE_USB4_STATUS_RESPONSE {
    uint32_t Version;
    uint32_t ChipId;
    uint32_t BoardId;
    uint32_t GuestPortMask;
    uint32_t HandoffValid;
    uint32_t HandoffSections;
    uint32_t PollTicks;
    uint32_t PolicyFromHandoff;
    uint8_t  PolicyIommuMode;
    uint8_t  PolicyRebarEnable;
    uint16_t ReservedPolicy;
    uint32_t ReservedPolicy2;
    uint64_t PolicyDramBase;
    uint64_t PolicyDramSize;
    APPLE_USB4_PORT_STATUS Ports[APPLE_USB4_MAX_PORTS];
} APPLE_USB4_STATUS_RESPONSE, *PAPPLE_USB4_STATUS_RESPONSE;

typedef struct _APPLE_USB4_PORT_REQUEST {
    uint32_t PortIndex;
    uint32_t CableInfoOverride; /* 0 = auto from AppleTypeC */
    uint32_t Flags;
} APPLE_USB4_PORT_REQUEST, *PAPPLE_USB4_PORT_REQUEST;

typedef struct _APPLE_USB4_CFG_REQUEST {
    uint32_t PortIndex;
    uint64_t Route;
    uint8_t  Space;
    uint8_t  AdapterPort;
    uint16_t Offset;
    uint32_t Value;
} APPLE_USB4_CFG_REQUEST, *PAPPLE_USB4_CFG_REQUEST;

typedef struct _APPLE_USB4_CFG_RESPONSE {
    uint32_t Status;
    uint32_t Value;
} APPLE_USB4_CFG_RESPONSE, *PAPPLE_USB4_CFG_RESPONSE;

typedef struct _APPLE_USB4_PORT_NET_STATUS {
    uint32_t Present;
    uint32_t ProxyUsb4Only;
    uint32_t TbIpState;
    uint8_t  HostNhiPort;
    uint8_t  LocalTxHop;
    uint8_t  RemoteTxHop;
    uint8_t  UseE2e;
    uint32_t PeerPrtcstns;
    uint32_t PeerHasNetwork;
    uint32_t LoginSent;
    uint32_t LoginReceived;
    uint32_t Ring1Active;
    uint32_t LinkSpeedGbps;
    uint8_t  LocalMac[6];
    uint8_t  PeerMac[6];
    uint64_t DataTxFrames;
    uint64_t DataRxFrames;
    uint64_t EthTxPackets;
    uint64_t EthRxPackets;
    uint64_t EthTxBytes;
    uint64_t EthRxBytes;
    uint64_t RxDrops;
    uint32_t PropsQueried;
    uint32_t PropsLen;
    uint32_t LoginRxCount;
    uint32_t LoginRespRxCount;
    uint32_t LogoutRxCount;
    uint32_t StatusRxCount;
    uint32_t DiagLoginRx[4];
    uint32_t DiagLoginRespRx[4];
    uint32_t DiagLoginRespMacLen;
} APPLE_USB4_PORT_NET_STATUS, *PAPPLE_USB4_PORT_NET_STATUS;

typedef struct _APPLE_USB4_NET_STATUS_RESPONSE {
    uint32_t Version;
    uint32_t ProxyUsb4PortMask;
    uint32_t ActiveNetPort; /* 0xFFFFFFFF if none connected */
    uint32_t Reserved;
    APPLE_USB4_PORT_NET_STATUS Ports[APPLE_USB4_MAX_PORTS];
} APPLE_USB4_NET_STATUS_RESPONSE, *PAPPLE_USB4_NET_STATUS_RESPONSE;

#pragma pack(pop)

#ifdef _KERNEL_MODE
/* Direct kernel-mode data-plane interface returned by IOCTL_APPLE_USB4_NET_GET_IFACE */
#define APPLE_USB4_NET_IFACE_VERSION 1u

typedef BOOLEAN (*PFN_APPLE_USB4_NET_QUERY_LINK)(
    void *Context,
    BOOLEAN *OutConnected,
    uint32_t *OutSpeedGbps,
    uint8_t OutLocalMac[6]
);

typedef NTSTATUS (*PFN_APPLE_USB4_NET_SEND_ETH)(
    void *Context,
    const uint8_t *Frame,
    uint32_t Length
);

typedef BOOLEAN (*PFN_APPLE_USB4_NET_RECV_ETH)(
    void *Context,
    uint8_t *OutBuf,
    uint32_t BufCap,
    uint32_t *OutLen
);

typedef void (*PFN_APPLE_USB4_NET_GET_STATS)(
    void *Context,
    uint64_t *OutTxPkts,
    uint64_t *OutRxPkts,
    uint64_t *OutTxBytes,
    uint64_t *OutRxBytes,
    uint64_t *OutRxDrops
);

typedef struct _APPLE_USB4_NET_INTERFACE {
    uint32_t                       Version;
    uint32_t                       Size;
    void                          *Context;
    PFN_APPLE_USB4_NET_QUERY_LINK  QueryLink;
    PFN_APPLE_USB4_NET_SEND_ETH    SendEthernet;
    PFN_APPLE_USB4_NET_RECV_ETH    RecvEthernet;
    PFN_APPLE_USB4_NET_GET_STATS   GetStats;
} APPLE_USB4_NET_INTERFACE, *PAPPLE_USB4_NET_INTERFACE;
#endif
