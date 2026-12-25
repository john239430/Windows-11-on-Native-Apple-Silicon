/* SPDX-License-Identifier: MIT */
/*
 * AuroraUasp.h - Windows ARM64 StorPort virtual miniport + USBD 3.x transport
 * definitions for USB Attached SCSI (UAS).
 */

#pragma once

#include <ntddk.h>
#include <ntstrsafe.h>
#include <usb.h>
#include <usbdlib.h>
#include <usbioctl.h>
#include <storport.h>
#include <srbhelper.h>

#include "AuroraUaspCore.h"

#define AURORA_UASP_DIAG_BUF_SIZE         8192u

#define AURORA_UASP_POOL_TAG              'psUA'
#define AURORA_UASP_MAX_TRANSFER_LENGTH   (512u * 1024u)
#define AURORA_UASP_MAX_PHYSICAL_BREAKS   129u
#define AURORA_UASP_MAX_LUNS              16u
#define AURORA_UASP_SYNC_TIMEOUT_MS       5000u
#define AURORA_UASP_DRAIN_TIMEOUT_MS      5000u

/* Recovery request bitmask flags */
#define AURORA_RECOVER_CMD_PIPE           0x00000001L
#define AURORA_RECOVER_STATUS_PIPE        0x00000002L
#define AURORA_RECOVER_DATA_IN_PIPE       0x00000004L
#define AURORA_RECOVER_DATA_OUT_PIPE      0x00000008L
#define AURORA_RECOVER_LUN_RESET          0x00000010L
#define AURORA_RECOVER_PORT_RESET         0x00000020L

#define UASP_LOG(_format, ...)                                                \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,                       \
               "AuroraUasp: " _format, __VA_ARGS__)

typedef struct _AURORA_UASP_SRB_EXT {
    ULONG SlotIndex;
    USHORT Tag;
    UCHAR Reserved[2];
} AURORA_UASP_SRB_EXT, *PAURORA_UASP_SRB_EXT;

typedef struct _AURORA_UASP_PIPE {
    UCHAR EndpointAddress;
    UCHAR PipeId;
    USHORT MaxPacketSize;
    USBD_PIPE_HANDLE DefaultPipeHandle;
    ULONG StreamCount;
    PUSBD_STREAM_INFORMATION Streams;
} AURORA_UASP_PIPE, *PAURORA_UASP_PIPE;

typedef struct _AURORA_UASP_SUB_IRP {
    BOOLEAN Submitting;
    BOOLEAN Submitted;
    BOOLEAN Completed;
    aurora_uasp_urb_outcome Outcome;
    NTSTATUS NtStatus;
    USBD_STATUS UsbdStatus;
    ULONG BytesTransferred;
} AURORA_UASP_SUB_IRP, *PAURORA_UASP_SUB_IRP;

typedef struct _AURORA_UASP_ADAPTER AURORA_UASP_ADAPTER, *PAURORA_UASP_ADAPTER;

typedef struct _AURORA_UASP_CMD_SLOT {
    PAURORA_UASP_ADAPTER Adapter;
    ULONG SlotIndex;
    USHORT Tag;
    KSPIN_LOCK Lock;

    BOOLEAN Active;
    BOOLEAN AbortRequested;
    BOOLEAN HasData;
    BOOLEAN DataIsIn;
    BOOLEAN UseStreams;
    BOOLEAN NonStreamReadySeen;

    LONG PendingRefs;
    USBD_PIPE_HANDLE StatusPipeHandle;

    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG DataRequested;
    PMDL PartialMdl;

    PIRP CmdIrp;
    PIRP StatusIrp;
    PIRP DataIrp;

    PURB CmdUrb;
    PURB StatusUrb;
    PURB DataUrb;

    UCHAR CmdBuffer[AURORA_UAS_CMD_IU_MAX_SIZE];
    UCHAR StatusBuffer[AURORA_UAS_STATUS_BUF_SIZE];

    AURORA_UASP_SUB_IRP CmdSub;
    AURORA_UASP_SUB_IRP StatusSub;
    AURORA_UASP_SUB_IRP DataSub;

    BOOLEAN StatusIuValid;
    aurora_uasp_status_iu StatusIu;
} AURORA_UASP_CMD_SLOT, *PAURORA_UASP_CMD_SLOT;

struct _AURORA_UASP_ADAPTER {
    PDEVICE_OBJECT AdapterDeviceObject;
    PDEVICE_OBJECT PhysicalDeviceObject;
    PDEVICE_OBJECT LowerDeviceObject;

    USBD_HANDLE UsbdHandle;
    USBD_CONFIGURATION_HANDLE ConfigurationHandle;
    PUSB_CONFIGURATION_DESCRIPTOR ConfigDescriptor;
    ULONG ConfigDescriptorLength;

    aurora_uasp_interface_info InterfaceInfo;

    AURORA_UASP_PIPE CmdPipe;
    AURORA_UASP_PIPE StatusPipe;
    AURORA_UASP_PIPE DataInPipe;
    AURORA_UASP_PIPE DataOutPipe;

    ULONG NegotiatedStreamCount;
    ULONG StreamCount;
    ULONG CmdSlotCount;
    BOOLEAN StreamsOpen;

    KSPIN_LOCK IoGateLock;
    KSPIN_LOCK PoolLock;
    aurora_uasp_tag_pool TagPool;
    PAURORA_UASP_CMD_SLOT Slots;

    volatile LONG ActiveIoCount;
    KEVENT DrainEvent;

    volatile LONG Removing;
    volatile LONG SurpriseRemoved;
    volatile LONG Stopping;
    volatile LONG DeviceFailed;
    volatile LONG Recovering;
    volatile LONG RecoveryQueued;
    volatile LONG RecoveryMask;
    volatile LONG ResetTargetLun;

    KSPIN_LOCK ResetLock;
    PSTORAGE_REQUEST_BLOCK PendingResetSrb;
    PIO_WORKITEM RecoveryWorkItem;
    KEVENT RecoveryIdleEvent;

    /* Dedicated synchronous Task Management resources (Tag 1 / Stream 1) */
    PIRP TmCmdIrp;
    PIRP TmStatusIrp;
    PURB TmCmdUrb;
    PURB TmStatusUrb;
    UCHAR TmCmdBuffer[AURORA_UAS_TM_IU_SIZE];
    UCHAR TmStatusBuffer[AURORA_UAS_STATUS_BUF_SIZE];

    /* Bring-up diagnostic ring flushed to Services\AuroraUasp\Parameters\DiagLog */
    KSPIN_LOCK DiagLock;
    ULONG DiagLen;
    volatile LONG DiagCmdCount;
    CHAR DiagBuf[AURORA_UASP_DIAG_BUF_SIZE];
};
