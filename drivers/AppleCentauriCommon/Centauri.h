/* SPDX-License-Identifier: MIT */
#pragma once
#include <ntddk.h>
#include <wdf.h>

/* Versioned, kernel-only contract with the N1 platform/Control owner.
 * DMA addresses belong to the endpoint's DART domain, never CPU physical
 * addresses. No implementation may substitute the Broadcom RID/SID constants.
 * See WINDOWS.md for the outstanding platform-provider integration. */
#define CEN_PLATFORM_VERSION 1
#define CEN_PROFILE_25G76 0x32354776u
#define CEN_TAG '1NeC'
#define CEN_ALPHA 1u
#define CEN_BETA 2u
#define CEN_MAX_PACKET 4096u
#define CEN_FIFO_COUNT 64u

typedef struct _CEN_DMA {
    PUCHAR Va;
    UINT64 DeviceAddress;
    SIZE_T Length;
    PVOID Token;
} CEN_DMA;

typedef struct _CEN_PLATFORM_INTERFACE {
    INTERFACE Header;
    ULONG ChipId;
    ULONG BoardId; /* 813 for J813; not an ADT register address. */
    ULONG FirmwareProfile;
    /* Acquire ensures Control has booted and supplied the memory-swap image.
     * It returns an exclusive lease with exec=2 and IPC=0, with no old DMA
     * context live. Control and its allocations stay pinned until all leases
     * are released. Prepare may return DEVICE_NOT_READY while Control boots. */
    NTSTATUS (*Acquire)(PVOID Context, WDFDEVICE Device, ULONG Function,
                        PVOID *Lease);
    /* Coherent or noncached CPU memory, mapped read/write for this function.
     * The platform owns allocations independently of the client's WDF tree. */
    NTSTATUS (*Allocate)(PVOID Lease, SIZE_T Length, SIZE_T Alignment,
                         CEN_DMA *Buffer);
    /* TRUE means this function can no longer issue or complete any DMA.
     * A failure MUST retain the lease and every mapping until platform reset. */
    BOOLEAN (*Quiesce)(PVOID Lease);
    VOID (*Free)(PVOID Lease, CEN_DMA *Buffer);
    VOID (*Release)(PVOID Lease);
    /* This function's BAR, sub-allocated by the bus from its own exclusive
     * ACPI BAR-window grant. The radio PDO reports no PnP resources (a child
     * range inside the parent's grant fails arbitration: N1-11/N1-12 Code 12,
     * 0xC0000018), so the radio maps this range. Zero length: not provided. */
    PHYSICAL_ADDRESS BarStart;
    ULONG BarLength;
    /* Appended; present only when Header.Size covers it (CEN_PLATFORM_HAS_
     * RECOVERY). Asks the owner to recover the whole N1 by restarting itself
     * (port cycle and firmware reload), once per owner start and rate-limited
     * by the owner. PASSIVE_LEVEL, without the consumer's own locks. Reason is
     * a CEN_RECOVERY_* code. CaptureCrash must be FALSE if a network key was
     * ever staged in this firmware session: the owner then records no
     * firmware memory, so no crash record can contain key material. */
    VOID (*RequestRecovery)(PVOID Lease, ULONG Reason, BOOLEAN CaptureCrash);
    /* Appended; present only when Header.Size covers it. The loaded image's own
     * "Rev a.b.c" as a << 16 | b << 8 | c (0 = not found). */
    ULONG FirmwareRevision;
} CEN_PLATFORM_INTERFACE;
#define CEN_PLATFORM_FIRMWARE_REVISION(I) \
    ((I)->Header.Size >= RTL_SIZEOF_THROUGH_FIELD(CEN_PLATFORM_INTERFACE, FirmwareRevision) ? (I)->FirmwareRevision : 0u)
#define CEN_PLATFORM_HAS_RECOVERY(I) \
    ((I)->Header.Size >= RTL_SIZEOF_THROUGH_FIELD(CEN_PLATFORM_INTERFACE, RequestRecovery) && (I)->RequestRecovery)
#define CEN_RECOVERY_FAULT 1u /* session fault seen by the consumer's poll */
#define CEN_RECOVERY_START 2u /* D0 entry failed with a session fault */
#define CEN_RECOVERY_TEST  3u /* admin-armed one-shot test fault */
#define CEN_RECOVERY_REUSE 4u /* owner only: a function started again in the same firmware session */
#define CEN_RECOVERY_RESUME 5u /* D0 after D3: the firmware load cannot start this function again */

/* New interface, deliberately distinct from AppleBcmCommon's v1 ABI. */
extern const GUID GUID_CENTAURI_PLATFORM_INTERFACE;

typedef struct _CEN_DEVICE {
    WDFDEVICE Device;
    WDFWAITLOCK Lock;
    PUCHAR Bar;
    SIZE_T BarLength;
    ULONG Function;
    CEN_PLATFORM_INTERFACE Platform;
    PVOID Lease;
    CEN_DMA Context, Window;
    ULONG Index[4];
    USHORT TrCount, CrCount, MainHead, MainTag;
    ULONG MainTr, MainCr, Messages;
    ULONG ExecRegister, IpcRegister, ContextRegister, ControlRegister;
    ULONG Doorbell;
    BOOLEAN InterfaceHeld, Published, Faulted, Running;
    NTSTATUS LastError;
    /* Diagnostics only: last CenPrepare/CenPrepareWindow check entered (0 after
     * success) and the identity read (vendor | device << 16). */
    ULONG Step, Identity;
    /* First fault: site, status, CenNow() ms, and the exec/IPC values seen
     * (FaultRegsValid once captured, by CenHealthy or at CenFaultAt). */
    ULONG FaultSite, FaultExec, FaultIpc, FaultCount;
    NTSTATUS FaultStatus;
    UINT64 FaultTime;
    BOOLEAN FaultRegsValid;
} CEN_DEVICE;

typedef struct _CEN_PACKET {
    ULONG Length;
    UCHAR Bytes[CEN_MAX_PACKET];
} CEN_PACKET;
typedef struct _CEN_FIFO {
    KSPIN_LOCK Lock;
    ULONG Read, Write;
    CEN_PACKET Packets[CEN_FIFO_COUNT];
} CEN_FIFO;

USHORT CenGet16(const VOID *Bytes);
ULONG CenGet32(const VOID *Bytes);
VOID CenPut16(VOID *Bytes, USHORT Value);
VOID CenPut32(VOID *Bytes, ULONG Value);
VOID CenPut64(VOID *Bytes, UINT64 Value);
NTSTATUS CenPrepare(CEN_DEVICE *C, WDFDEVICE Device,
                    WDFCMRESLIST Resources, ULONG Function);
/* Same contract with the window given directly: the bus-provided BAR range a
 * radio removed from PnP arbitration because it lies inside the bus's own
 * exclusive grant (see AppleCentauriWifi WifiFilterResources). */
NTSTATUS CenPrepareWindow(CEN_DEVICE *C, WDFDEVICE Device, PHYSICAL_ADDRESS Start,
                          SIZE_T Length, ULONG Function);
NTSTATUS CenStart(CEN_DEVICE *C);
NTSTATUS CenStop(CEN_DEVICE *C);
NTSTATUS CenRelease(CEN_DEVICE *C);
/* Ask the platform owner to recover the N1 (see RequestRecovery); a no-op
 * without a lease or on an owner that does not provide it. PASSIVE_LEVEL. */
VOID CenRequestRecovery(CEN_DEVICE *C, ULONG Reason, BOOLEAN CaptureCrash);
/* CenFault keeps the FIRST fault's site (file id << 16 | line), status and ms
 * time (AppleCentauriWifiFaultV1); later faults do not overwrite LastError. */
NTSTATUS CenFaultAt(CEN_DEVICE *C, NTSTATUS Status, ULONG Site);
#ifndef CEN_FILE_ID
#define CEN_FILE_ID 0
#endif
#define CenFault(C, S) CenFaultAt((C), (S), ((ULONG)CEN_FILE_ID << 16) | (ULONG)__LINE__)
/* Diagnostics-only readers that never fault (0xBADC0DE0 / 0xFFFF if unavailable;
 * CenRaw returns 0xBADC0DE1 without MMIO once the first fault saw exec all-ones). */
ULONG CenRaw(CEN_DEVICE *C, ULONG Offset);
USHORT CenRawIndex(CEN_DEVICE *C, ULONG Array, USHORT Ring);
BOOLEAN CenHealthy(CEN_DEVICE *C);
USHORT CenIndex(CEN_DEVICE *C, ULONG Array, USHORT Ring);
VOID CenPublish(CEN_DEVICE *C, ULONG Array, USHORT Ring, USHORT Value);
VOID CenDoorbell(CEN_DEVICE *C, ULONG Register, ULONG Value);
NTSTATUS CenMessage(CEN_DEVICE *C, const VOID *Message, USHORT Length);
VOID CenDelay(ULONG Milliseconds);
UINT64 CenNow(VOID);
VOID CenFifoInitialize(CEN_FIFO *Q);
BOOLEAN CenFifoPush(CEN_FIFO *Q, const VOID *Packet, ULONG Length);
BOOLEAN CenFifoPeek(CEN_FIFO *Q, CEN_PACKET *Packet);
VOID CenFifoPop(CEN_FIFO *Q);
VOID CenFifoClear(CEN_FIFO *Q);
NTSTATUS CenReadAddress(WDFDEVICE Device, PCUNICODE_STRING Name, UCHAR Address[6]);
NTSTATUS CenReadBinary(WDFDEVICE Device, PCUNICODE_STRING Name, PVOID Value, ULONG Length);
