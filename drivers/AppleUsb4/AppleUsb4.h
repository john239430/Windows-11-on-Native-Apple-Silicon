/* SPDX-License-Identifier: MIT */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <stdint.h>

#include "../AppleTypeC/AppleTypeCIoctl.h"
#include "AppleUsb4Ioctl.h"
#include "AppleUsb4RouterCore.h"
#include "AppleUsb4TunnelCore.h"
#include "AppleUsb4PcieCore.h"

#define APPLE_USB4_TAG '4BsU'

/* Apple DART page size & NHI control ring sizes */
#define USB4_DART_PAGE_SIZE      0x4000u  /* 16 KiB */
#define USB4_DMA_IOVA_BASE       0x10000004000ULL /* Inside dart-acio vm-base 0x100_0000_0000 */
#define USB4_TX_RING_ENTRIES     16u
#define USB4_RX_RING_ENTRIES     17u
#define USB4_FRAME_STRIDE        256u
#define USB4_DMA_POOL_PAGES      4u       /* 64 KiB DMA pool for rings + TX/RX frame buffers */

#pragma pack(push, 1)
typedef struct _USB4_NHI_DESC {
    uint64_t Address;
    uint32_t Metadata;
    uint32_t Reserved;
} USB4_NHI_DESC;
#pragma pack(pop)

typedef struct _APPLE_USB4_DART_TABLES {
    /* Single contiguous backing allocation aligned up to 16 KiB (0x4000) for Apple DART */
    void            *RawAlloc;
    uint64_t        *L1Virt;
    PHYSICAL_ADDRESS L1Phys;
    uint64_t        *L2Virt;
    PHYSICAL_ADDRESS L2Phys;
    uint64_t        *L3Virt;
    PHYSICAL_ADDRESS L3Phys;
    uint8_t         *DmaPoolVirt;
    PHYSICAL_ADDRESS DmaPoolPhys;
    BOOLEAN          Allocated;
    BOOLEAN          FourLevel;
} APPLE_USB4_DART_TABLES;

#define APPLE_USB4_DART_MAX_SLABS   128u
#define APPLE_USB4_DART_SLAB_TABLES 64u   /* 64 * 16 KiB = 1 MiB per contiguous slab */

typedef struct _APPLE_USB4_DART_SLAB {
    void     *RawAlloc;
    uint8_t  *AlignedVa;
    uint64_t  AlignedPa;
    uint32_t  TotalTables;
    uint32_t  UsedTables;
} APPLE_USB4_DART_SLAB;

typedef struct _APPLE_USB4_DART_SLAB_POOL {
    APPLE_USB4_DART_SLAB Slabs[APPLE_USB4_DART_MAX_SLABS];
    uint32_t             SlabCount;
} APPLE_USB4_DART_SLAB_POOL;

typedef struct _APPLE_USB4_PORT_STATE {
    BOOLEAN         Present;
    uint32_t        PortIndex;

    /* Per-guest-port MMIO windows from ACPI\AURA8159 (14/port) or ACPI\AURA6039 (16/port) */
    volatile uint8_t *Nhi;             ULONG NhiLen;
    volatile uint8_t *Pdf;             ULONG PdfLen;          /* T6031 ACIO v1 PDF (+0x1DB0000) */
    volatile uint8_t *Rc;              ULONG RcLen;
    volatile uint8_t *PcieAdapter;     ULONG PcieAdapterLen;
    volatile uint8_t *RouterApFw;      ULONG RouterApFwLen;   /* T8142 only (NULL on T6031) */
    volatile uint8_t *Cpu;             ULONG CpuLen;
    volatile uint8_t *Mbox;            ULONG MboxLen;
    volatile uint8_t *Sram;            ULONG SramLen;
    volatile uint8_t *DartAcio;        ULONG DartAcioLen;
    volatile uint8_t *ApciecRc;        ULONG ApciecRcLen;
    volatile uint8_t *ApciecPort0;     ULONG ApciecPort0Len;
    volatile uint8_t *ApciecFabric;    ULONG ApciecFabricLen;
    volatile uint8_t *ApciecDebug;     ULONG ApciecDebugLen;  /* T6031 only */
    volatile uint8_t *ApciecLtssm;     ULONG ApciecLtssmLen;
    volatile uint8_t *ApciecIntr2Axi;  ULONG ApciecIntr2AxiLen; /* T6031 only */
    volatile uint8_t *DartApciec;      ULONG DartApciecLen;
    volatile uint8_t *ApciecEcam;      ULONG ApciecEcamLen;

    /* DART & NHI ring 0 DMA */
    APPLE_USB4_DART_TABLES Dart;
    BOOLEAN         DartIsV24;
    USB4_NHI_DESC  *TxRing;
    uint64_t        TxRingIova;
    USB4_NHI_DESC  *RxRing;
    uint64_t        RxRingIova;
    uint8_t        *TxBufs;
    uint64_t        TxBufsIova;
    uint8_t        *RxBufs;
    uint64_t        RxBufsIova;
    uint32_t        TxProd;
    uint32_t        RxCons;
    uint32_t        RxProd;
    uint8_t         CfgSeq;
    BOOLEAN         NhiActive;
    BOOLEAN         DartActive;
    BOOLEAN         RtkitActive;
    BOOLEAN         CioResetDone;
    BOOLEAN         Powered;

    /* Runtime state & telemetry */
    uint32_t        State;
    uint32_t        LastError;
    uint32_t        FailStage;
    uint32_t        CableInfo;
    uint32_t        HopCount;
    uint32_t        RtkitVersion;
    uint32_t        LastM3Stat;
    uint32_t        LastDartP1;
    uint32_t        LastDartP2;
    uint32_t        LastDartP3;
    uint32_t        DartFaultCount;

    uint16_t        HostVendorId;
    uint16_t        HostDeviceId;
    uint8_t         HostMaxPort;
    uint8_t         HostUsb4Version;
    uint8_t         HostLanePort;
    uint8_t         HostLaneSecPort;
    uint8_t         HostUsb3Port;
    uint8_t         HostPciePort;
    uint32_t        HostUuid[4];
    uint16_t        HostVseAppleCap;
    uint16_t        HostLaneCap;

    uint32_t        LaneCs0;
    uint32_t        LaneCs1;
    uint32_t        LinkSpeedGbps;
    uint32_t        LinkWidth;
    uint32_t        LinkBonded;
    uint32_t        LinkUp;

    uint32_t        PeerPresent;
    uint32_t        PeerIsXDomain;
    uint16_t        PeerVendorId;
    uint16_t        PeerDeviceId;
    uint8_t         PeerMaxPort;
    uint8_t         PeerUsb4Version;
    uint8_t         PeerUpLanePort;
    uint8_t         PeerUsb3UpPort;
    uint8_t         PeerPcieUpPort;
    uint32_t        PeerUuid[4];

    uint32_t        Usb3TunnelActive;
    uint32_t        PcieTunnelActive;
    uint32_t        PipeRoutedUsb4;
    uint32_t        PcieLinkUp;
    uint32_t        PcieRootId;
    uint32_t        PcieDownstreamId;

    /* Thunderbolt PCIe IOMMU (dart-apciec) & eGPU Resizable BAR state */
    APPLE_USB4_DART_DOMAIN       DartApciecStrictDomain;
    BOOLEAN                      DartApciecStrictReady;
    APPLE_USB4_DART_APCIEC_STATE DartApciecState;
    APPLE_USB4_PCIE_ENUM_RESULT  PcieEnum;

    uint32_t        TxPackets;
    uint32_t        RxPackets;
    volatile LONG   IrqCount;
    uint32_t        StartCount;
    uint32_t        DromLength;
    uint8_t         PendingXDomainTlw;
    uint8_t         PendingXDomainTls;
    BOOLEAN         XDomainProbeSent;
    BOOLEAN         ManualOverride;
} APPLE_USB4_PORT_STATE, *PAPPLE_USB4_PORT_STATE;

typedef struct _APPLE_USB4_SOC_PROFILE {
    uint32_t    ChipId;
    const char *Name;
    /* PMGR ATC{p}_CIO / ATC{p}_PCIE offsets within each 0x10-byte port stride */
    ULONG       PmgrCioSubOff;
    ULONG       PmgrPcieSubOff;
    /* CIO Reset register layout */
    uint32_t    CioResetReg;
    uint32_t    CioReqStride;
    uint32_t    CioBusyBaseBit;
    uint32_t    CioBusyStride;
    uint32_t    CioPreBusyMask;       /* Non-zero = poll fixed mask; 0 = poll per-port busy bit */
    /* AOP GPIO LSTX sideband configuration */
    BOOLEAN     HasAopGpioInCrs;      /* TRUE = shared mem[4]; FALSE = fallback PA */
    uint64_t    FallbackAopGpioPa;
    ULONG       FallbackAopGpioSize;
    uint32_t    LstxPins[APPLE_USB4_MAX_PORTS];
    /* Bring-up / teardown behavioral flags */
    BOOLEAN     LstxBeforeRtkit;      /* TRUE = mux before RTKit; FALSE = after RTKit */
    BOOLEAN     HoldLstxOnStop;
    BOOLEAN     StrictFwReadyCheck;   /* TRUE = abort immediately on M3_STAT BIT(31) assert */
    /* Per-port ACPI _CRS MMIO layout */
    BOOLEAN     HasAcioV1Layout;      /* TRUE = 16 mem/port (Pdf, Debug, Intr2Axi); FALSE = 14 mem/port */
} APPLE_USB4_SOC_PROFILE, *PAPPLE_USB4_SOC_PROFILE;

typedef struct _APPLE_USB4_DEVICE_CONTEXT {
    WDFDEVICE       Device;
    WDFWAITLOCK     Lock;
    WDFTIMER        PollTimer;
    WDFWORKITEM     PollWorkItem;
    BOOLEAN         Stopping;

    /* Shared MMIO windows from ACPI (\_SB.USB4) */
    volatile uint8_t *CioResetBase;    ULONG CioResetLen;
    volatile uint8_t *PmgrCioBase;     ULONG PmgrCioLen;
    volatile uint8_t *PmgrCioSubBase;  ULONG PmgrCioSubLen;
    uint8_t          *HandoffBase;     ULONG HandoffLen;
    volatile uint8_t *AopGpioBase;     ULONG AopGpioLen;      /* Optional AOP GPIO from _CRS */

    BOOLEAN           HandoffValid;
    const APPLE_USB4_SOC_PROFILE *Profile;
    uint32_t          ChipId;
    uint32_t          BoardId;
    uint32_t          GuestPortMask;
    uint32_t          HandoffSections;
    uint32_t          PollTicks;

    /* UEFI-configured Thunderbolt PCIe IOMMU & Resizable BAR policy + shared DART tables */
    AURA_USB4_PCIE_POLICY      PciePolicy;
    uint8_t                    PciePolicyFromHandoff;
    APPLE_USB4_DART_SLAB_POOL  DartPool;
    APPLE_USB4_DART_DOMAIN     SharedIdentityDomain;
    BOOLEAN                    SharedIdentityReady;

    WDFINTERRUPT      Interrupts[APPLE_USB4_MAX_PORTS * 7u];
    ULONG             InterruptCount;

    APPLE_USB4_PORT_STATE Ports[APPLE_USB4_MAX_PORTS];
} APPLE_USB4_DEVICE_CONTEXT, *PAPPLE_USB4_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_USB4_DEVICE_CONTEXT, AppleUsb4GetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleUsb4EvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleUsb4EvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleUsb4EvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleUsb4EvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleUsb4EvtD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleUsb4EvtIoDeviceControl;
EVT_WDF_INTERRUPT_ISR AppleUsb4EvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC AppleUsb4EvtInterruptDpc;
EVT_WDF_TIMER AppleUsb4EvtPollTimer;
EVT_WDF_WORKITEM AppleUsb4EvtPollWorkItem;
