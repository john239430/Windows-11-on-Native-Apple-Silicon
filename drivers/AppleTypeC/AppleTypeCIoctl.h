/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

#ifndef CTL_CODE
#define FILE_DEVICE_UNKNOWN 0x00000022
#define METHOD_BUFFERED     0
#define FILE_ANY_ACCESS     0
#define CTL_CODE(DeviceType, Function, Method, Access) \
    (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#endif

#define APPLE_TYPEC_DOS_DEVICE_NAME     L"\\DosDevices\\AppleTypeC"
#define APPLE_TYPEC_WIN32_DEVICE_NAME   "\\\\.\\AppleTypeC"
#define APPLE_TYPEC_NT_DEVICE_NAME      L"\\Device\\AppleTypeC"

/* Shared Mu -> Windows zero-blob tunable handoff table ABI (matches Mu AuraJ813UsbDevices.h). */
#define AURA_USBC_HANDOFF_MAGIC          0x54435541u /* 'AUCT' */
#define AURA_USBC_HANDOFF_VERSION        1u

#define AURA_USBC_SEC_ATCPHY_AXI2AF      0x01u
#define AURA_USBC_SEC_ATCPHY_COMMON_B    0x02u
#define AURA_USBC_SEC_ATCPHY_LANE0_USB   0x03u
#define AURA_USBC_SEC_ATCPHY_LANE1_USB   0x04u
#define AURA_USBC_SEC_ATCPHY_LANE0_CIO   0x05u
#define AURA_USBC_SEC_ATCPHY_LANE1_CIO   0x06u
#define AURA_USBC_SEC_ATCPHY_USB2_DFLT   0x07u
#define AURA_USBC_SEC_ATCPHY_USB2_HOST   0x08u
#define AURA_USBC_SEC_ATCPHY_USB2_DEV    0x09u
#define AURA_USBC_SEC_ATCPHY_LIOA        0x0Au
#define AURA_USBC_SEC_DWC3_GBL_DFLT      0x10u
#define AURA_USBC_SEC_DWC3_GBL_HOST      0x11u
#define AURA_USBC_SEC_DWC3_LINK_DFLT     0x12u
#define AURA_USBC_SEC_DWC3_DBG_DFLT      0x13u
#define AURA_USBC_SEC_DWC3_PIPEHANDLER   0x14u
#define AURA_USBC_SEC_DWC3_CFG_HOST      0x15u
#define AURA_USBC_SEC_ACIO_RC            0x20u
#define AURA_USBC_SEC_ACIO_NHI           0x21u
#define AURA_USBC_SEC_ACIO_PCIE_ADAPTER  0x22u
#define AURA_USBC_SEC_ACIO_ROUTER_AP_FW  0x23u
#define AURA_USBC_SEC_ACIO_DROM          0x24u
#define AURA_USBC_SEC_DART_ACIO          0x25u
#define AURA_USBC_SEC_APCIEC_RC          0x30u
#define AURA_USBC_SEC_APCIEC_FABRIC      0x31u
#define AURA_USBC_SEC_APCIEC_DEBUG       0x32u
#define AURA_USBC_SEC_APCIEC_PORT0_CFG   0x33u
#define AURA_USBC_SEC_DART_APCIEC        0x34u
#define AURA_USBC_SEC_PCIE_POLICY        0x35u

#define AURA_USBC_SEC_FLAG_RAW           0x0001u

#define AURA_USB4_PCIE_POLICY_VERSION    1u
#define AURA_USB4_MAX_POLICY_PORTS       4u

#define AURA_USB4_IOMMU_IDENTITY         0u
#define AURA_USB4_IOMMU_STRICT           1u
#define AURA_USB4_IOMMU_BYPASS           2u
#define AURA_USB4_IOMMU_DISABLED         3u
#define AURA_USB4_IOMMU_COUNT            4u

#pragma pack(push, 1)

typedef struct _AURA_USBC_TUNABLE_TRIPLE {
    uint32_t Offset;
    uint32_t Mask;
    uint32_t Value;
} AURA_USBC_TUNABLE_TRIPLE;

typedef struct _AURA_USBC_HANDOFF_SECTION {
    uint16_t SectionId;
    uint16_t PortIndex;
    uint16_t Flags;
    uint16_t Reserved;
    uint32_t DataOffset;
    uint32_t DataSize;
} AURA_USBC_HANDOFF_SECTION;

typedef struct _AURA_USBC_HANDOFF_HEADER {
    uint32_t Magic;
    uint32_t Version;
    uint32_t TotalSize;
    uint32_t UsedBytes;
    uint32_t ChipId;
    uint32_t BoardId;
    uint32_t GuestPortMask;
    uint32_t SectionCount;
    uint32_t Crc32;
    uint32_t Reserved;
} AURA_USBC_HANDOFF_HEADER;

typedef struct _AURA_USB4_PORT_PCI_WINDOWS {
    uint64_t EcamBase;
    uint64_t EcamSize;
    uint64_t Mmio64Base;
    uint64_t Mmio64Size;
    uint64_t Mmio32Base;
    uint64_t Mmio32Size;
    uint64_t Pref32Base;
    uint64_t Pref32Size;
} AURA_USB4_PORT_PCI_WINDOWS;

typedef struct _AURA_USB4_PCIE_POLICY {
    uint32_t                   Version;
    uint8_t                    IommuMode;
    uint8_t                    ResizableBarEnable;
    uint16_t                   Reserved0;
    uint64_t                   DramBase;
    uint64_t                   DramSize;
    AURA_USB4_PORT_PCI_WINDOWS Ports[AURA_USB4_MAX_POLICY_PORTS];
} AURA_USB4_PCIE_POLICY;

#pragma pack(pop)

/* ATCPHY modes */
#define APPLE_TYPEC_MODE_AUTO   0u
#define APPLE_TYPEC_MODE_OFF    1u
#define APPLE_TYPEC_MODE_USB2   2u
#define APPLE_TYPEC_MODE_USB3   3u
#define APPLE_TYPEC_MODE_USB4   4u

/* PIPEHANDLER mux targets */
#define APPLE_TYPEC_PIPE_DUMMY  0u
#define APPLE_TYPEC_PIPE_USB3   1u
#define APPLE_TYPEC_PIPE_USB4   2u

#define APPLE_TYPEC_MAX_PORTS   4u

typedef struct _APPLE_TYPEC_PORT_STATUS {
    uint32_t Present;
    uint32_t PortIndex;
    uint32_t HpmUsid;
    uint32_t ModeFourCc;       /* Ace3 0x03 MODE, e.g. 'APP ' */
    uint32_t AceStatus;        /* Ace3 0x1A STATUS */
    uint32_t AceDataStatus;    /* Ace3 0x5F DATA_STATUS */
    uint32_t AcePowerStatus;   /* Ace3 0x3F POWER_STATUS */
    uint32_t ActivePdo;        /* Ace3 0x34 ACTIVE_CONTRACT_PDO */
    uint32_t PartnerVid;       /* Decoded from RX_ID_SOP (0x48) */
    uint32_t PartnerPid;
    uint32_t PlugPresent;
    uint32_t Flipped;
    uint32_t PowerRoleSource;
    uint32_t DataRoleHost;
    uint32_t Usb2Conn;
    uint32_t Usb3Conn;
    uint32_t Usb3Gen2;
    uint32_t Usb4Conn;
    uint32_t TbtConn;
    uint32_t DpConn;
    uint32_t CableSpeed;       /* TBT_CABLE_SPEED [27:25]: 4=40G, 3=20G */
    uint32_t OverrideMode;     /* APPLE_TYPEC_MODE_* (0 = AUTO) */
    uint32_t ActivePhyMode;    /* APPLE_TYPEC_MODE_OFF..USB4 */
    uint32_t PipeState;        /* APPLE_TYPEC_PIPE_* */
    uint32_t RegPowerCtrl;     /* core + 0x20000 */
    uint32_t RegLaneMode;      /* core + 0x60 */
    uint32_t RegCrossbar;      /* core + 0x64 */
    uint32_t RegRcal1;         /* core + 0x804 */
    uint32_t RegPipeMux;       /* pipehandler + 0x0C */
    uint32_t RegPipeAon;       /* pipehandler + 0x1C */
    uint32_t RegPipeNso;       /* pipehandler + 0x20 */
    uint32_t RegUsb2UsbCtl;    /* usb2phy + 0x00 */
    uint32_t RegUsb2Ctl;       /* usb2phy + 0x04 */
    uint32_t RegUsb2Sig;       /* usb2phy + 0x08 */
    uint32_t ReconfigCount;
    uint32_t LastError;
} APPLE_TYPEC_PORT_STATUS;

typedef struct _APPLE_TYPEC_STATUS_RESPONSE {
    uint32_t Version;
    uint32_t ChipId;
    uint32_t BoardId;
    uint32_t GuestPortMask;
    uint32_t HandoffValid;
    uint32_t HandoffSections;
    uint32_t InterruptCount;
    uint32_t PollTicks;
    APPLE_TYPEC_PORT_STATUS Ports[APPLE_TYPEC_MAX_PORTS];
} APPLE_TYPEC_STATUS_RESPONSE;

typedef struct _APPLE_TYPEC_MODE_REQUEST {
    uint32_t PortIndex;
    uint32_t Mode;     /* APPLE_TYPEC_MODE_* */
    uint32_t Flipped;  /* Only used if ForceFlip != 0 */
    uint32_t ForceFlip;
} APPLE_TYPEC_MODE_REQUEST;

typedef struct _APPLE_TYPEC_PIPE_REQUEST {
    uint32_t PortIndex;
    uint32_t PipeTarget; /* APPLE_TYPEC_PIPE_* */
} APPLE_TYPEC_PIPE_REQUEST;

typedef struct _APPLE_TYPEC_CMD_REQUEST {
    uint32_t PortIndex;
    char     FourCc[4];
    uint32_t DataInLen;
    uint8_t  DataIn[16];
} APPLE_TYPEC_CMD_REQUEST;

typedef struct _APPLE_TYPEC_CMD_RESPONSE {
    uint32_t Status;
    uint32_t DataOutLen;
    uint8_t  DataOut[16];
} APPLE_TYPEC_CMD_RESPONSE;

#define IOCTL_APPLE_TYPEC_GET_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_TYPEC_SET_MODE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_TYPEC_SET_PIPE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_TYPEC_SEND_CMD \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_TYPEC_FORCE_POLL \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)
