/* SPDX-License-Identifier: MIT */
#ifndef APPLE_PMP_IOCTL_H_
#define APPLE_PMP_IOCTL_H_

#include <stdint.h>

/* {c94a6e71-41b3-4f82-9e55-8a31d7f04b12} */
#ifdef DEFINE_GUID
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_PMP,
            0xc94a6e71, 0x41b3, 0x4f82,
            0x9e, 0x55, 0x8a, 0x31, 0xd7, 0xf0, 0x4b, 0x12);
#endif

#define APPLE_PMP_DEVICE_TYPE 0x8A50u

#ifdef CTL_CODE
#define IOCTL_APPLE_PMP_QUERY_STATUS \
    CTL_CODE(APPLE_PMP_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_PMP_AGX_HANDSHAKE \
    CTL_CODE(APPLE_PMP_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_PMP_SET_GPU_BUSY \
    CTL_CODE(APPLE_PMP_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_PMP_SET_FLOOR_OVERRIDE \
    CTL_CODE(APPLE_PMP_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#else
#define IOCTL_APPLE_PMP_QUERY_STATUS       0x8A502000u
#define IOCTL_APPLE_PMP_AGX_HANDSHAKE      0x8A502004u
#define IOCTL_APPLE_PMP_SET_GPU_BUSY       0x8A502008u
#define IOCTL_APPLE_PMP_SET_FLOOR_OVERRIDE 0x8A50200Cu
#endif

#define APPLE_PMP_FLOOR_OVERRIDE_AUTO  0u
#define APPLE_PMP_FLOOR_OVERRIDE_RAISE 1u
#define APPLE_PMP_FLOOR_OVERRIDE_DROP  2u

#pragma pack(push, 1)

typedef struct _APPLE_PMP_STATUS_OUT {
    uint32_t Version;
    uint32_t ChipId;
    uint32_t BoardId;
    uint32_t DramVendorId;
    uint32_t Running;
    uint32_t Ready;
    uint32_t Crashed;
    uint32_t Retired;
    uint32_t RtkitBootStep;
    int32_t  RtkitBootStatus;
    int32_t  LastError;
    uint32_t RpcCount;
    uint32_t MallocLive;
    uint32_t MallocBytes;
    uint32_t IoregCount;
    uint32_t AgxSupported;
    uint32_t AgxEnabled;
    uint32_t AgxBit;
    uint32_t AgxId;
    uint32_t FloorSupported;
    uint32_t FloorRaised;
    uint32_t FloorFaulted;
    uint32_t FloorOverride;
    uint32_t FloorClass21;
    uint32_t FloorClass25;
    uint32_t FloorConfirmCount;
    uint32_t GpuBusy;
    uint32_t DartFaultReg;
    uint64_t DartFaultAddr;
    uint64_t PmpStatusWord;
    uint64_t DvfsState0;
    uint64_t PsReqWord;
    uint64_t PsAckWord;
    uint64_t FloorDesiredWord;
    uint64_t FastDieCe[3];
} APPLE_PMP_STATUS_OUT, *PAPPLE_PMP_STATUS_OUT;

typedef struct _APPLE_PMP_AGX_HANDSHAKE_IN {
    uint32_t Enable;
    uint32_t Flags;
} APPLE_PMP_AGX_HANDSHAKE_IN, *PAPPLE_PMP_AGX_HANDSHAKE_IN;

typedef struct _APPLE_PMP_AGX_HANDSHAKE_OUT {
    int32_t  Result;
    uint32_t AgxBit;
    uint32_t AgxId;
    uint32_t Reserved;
    uint64_t PsReqWord;
    uint64_t PsAckWord;
    uint64_t PmpStatusWord;
} APPLE_PMP_AGX_HANDSHAKE_OUT, *PAPPLE_PMP_AGX_HANDSHAKE_OUT;

typedef struct _APPLE_PMP_GPU_BUSY_IN {
    uint32_t Busy;
    uint32_t Reserved;
} APPLE_PMP_GPU_BUSY_IN, *PAPPLE_PMP_GPU_BUSY_IN;

typedef struct _APPLE_PMP_FLOOR_OVERRIDE_IN {
    uint32_t Mode;    /* APPLE_PMP_FLOOR_OVERRIDE_* */
    uint32_t Class21; /* Optional override when non-zero */
    uint32_t Class25; /* Optional override when non-zero */
    uint32_t Reserved;
} APPLE_PMP_FLOOR_OVERRIDE_IN, *PAPPLE_PMP_FLOOR_OVERRIDE_IN;

#pragma pack(pop)

#endif /* APPLE_PMP_IOCTL_H_ */
