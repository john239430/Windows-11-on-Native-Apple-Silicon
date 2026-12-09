/* SPDX-License-Identifier: MIT */
/*
 * AppleAvdIoctl.h - Shared user/kernel ABI for AppleAvd.sys (M5 / T8142 AVD).
 *
 * Exposes \\.\AppleAvd for zero-copy DMA buffer management and hardware
 * instruction-stream submission to the open-source MIT CM3 queue firmware
 * (AVQ1 ABI 2 + AVM2 multi-VP pools) on Apple M5 (T8142 / Hibiscus AVD).
 */
#pragma once

#include <stdint.h>

#define APPLE_AVD_DEVICE_NAME    L"\\Device\\AppleAvd"
#define APPLE_AVD_SYMLINK_NAME   L"\\DosDevices\\AppleAvd"
#define APPLE_AVD_USER_PATH      "\\\\.\\AppleAvd"
#define APPLE_AVD_USER_PATH_W    L"\\\\.\\AppleAvd"

#define FILE_DEVICE_APPLE_AVD    0x00008360u

#define IOCTL_AVD_GET_CAPS \
    CTL_CODE(FILE_DEVICE_APPLE_AVD, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_AVD_ALLOC_BUF \
    CTL_CODE(FILE_DEVICE_APPLE_AVD, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_AVD_FREE_BUF \
    CTL_CODE(FILE_DEVICE_APPLE_AVD, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_AVD_SUBMIT \
    CTL_CODE(FILE_DEVICE_APPLE_AVD, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_AVD_RESET \
    CTL_CODE(FILE_DEVICE_APPLE_AVD, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

/* Codec IDs match AVD hardware register / header codec mode numbering. */
#define APPLE_AVD_CODEC_HEVC     0u
#define APPLE_AVD_CODEC_H264     1u
#define APPLE_AVD_CODEC_VP9      2u
#define APPLE_AVD_CODEC_AV1      3u

/* Capability bits (matches avd->capabilities). */
#define APPLE_AVD_CAP_HEVC       (1u << 0)
#define APPLE_AVD_CAP_H264       (1u << 1)
#define APPLE_AVD_CAP_VP9        (1u << 2)
#define APPLE_AVD_CAP_AV1        (1u << 3)

/* Hardware / codec quirks reported to user-mode instruction packers. */
#define APPLE_AVD_QUIRK_HEVC_V5_HEADER    (1u << 2)
#define APPLE_AVD_QUIRK_H264_MV_128       (1u << 4)
#define APPLE_AVD_QUIRK_NO_RECOVERY_RESET (1u << 5)
#define APPLE_AVD_QUIRK_DIRECT_HOST       (1u << 6)

/* Maximum instruction words accepted in a single IOCTL_AVD_SUBMIT call. */
#define APPLE_AVD_MAX_PROG_WORDS 16384u

/* Maximum DMA buffers owned per open handle. */
#define APPLE_AVD_MAX_BUFS_PER_HANDLE 256u

typedef struct _AVD_CAPS_OUT {
    uint32_t AbiVersion;         /* 1 */
    uint32_t HwVersion;          /* readl(ctrl + 0), expect 0x40020 on T8142 */
    uint32_t Capabilities;       /* APPLE_AVD_CAP_* */
    uint32_t Quirks;             /* APPLE_AVD_QUIRK_* */
    uint32_t QfwActive;          /* 1 when AVQ1 ABI 2 firmware is active */
    uint32_t FifoSlots;          /* hardware instruction FIFO slots (15) */
    uint32_t MultiVp;            /* 1 when AVM2 pool record negotiated */
    uint32_t VpPool[4];          /* bitmask of hardware VP indices per codec */
    uint32_t DartVersion;        /* DART PARAMS3[15:0] */
    uint32_t DartVaWidth;        /* DART PARAMS3[21:16] */
    uint32_t DartPaWidth;        /* DART PARAMS3[29:24] */
    uint32_t DartPageSize;       /* 16384 */
    uint32_t Ready;              /* 1 when HW + FW booted cleanly */
    uint32_t LastError;          /* last NTSTATUS or FW error */
    uint32_t LastDartError;      /* last DART error register snapshot */
    uint32_t Reserved0;
    uint64_t LastDartFaultAddr;  /* last DART faulting IOVA */
    uint64_t FramesDecoded;      /* total successful submissions */
    uint64_t FrameErrors;        /* total failed/timed-out submissions */
    uint64_t Resets;             /* total hardware resets performed */
} AVD_CAPS_OUT;

typedef struct _AVD_ALLOC_BUF_IN {
    uint64_t Size;               /* requested bytes (rounded up to 16 KiB) */
    uint32_t Flags;              /* reserved, pass 0 */
    uint32_t Reserved;
} AVD_ALLOC_BUF_IN;

typedef struct _AVD_ALLOC_BUF_OUT {
    uint64_t Handle;             /* opaque buffer ID for IOCTL_AVD_FREE_BUF */
    uint64_t Iova;               /* 16 KiB-aligned DART IOVA */
    uint64_t UserVa;             /* user-mode mapped pointer (cached RW) */
    uint64_t Size;               /* actual allocated size (16 KiB multiple) */
} AVD_ALLOC_BUF_OUT;

typedef struct _AVD_FREE_BUF_IN {
    uint64_t Handle;
} AVD_FREE_BUF_IN;

typedef struct _AVD_SUBMIT_IN {
    uint32_t Codec;              /* APPLE_AVD_CODEC_* */
    uint32_t ProgWords;          /* number of u32 words in Words[] */
    uint32_t PpKicks;            /* >= 1 (extra = PpKicks - 1) */
    uint32_t TimeoutMs;          /* 0 = default (2000 ms) */
    uint32_t Flags;              /* reserved, pass 0 */
    uint32_t Reserved;
    uint32_t Words[1];           /* variable-length array of ProgWords u32s */
} AVD_SUBMIT_IN;

typedef struct _AVD_SUBMIT_OUT {
    uint32_t Status;             /* 0 = OK, 1 = FW decode error, 2 = timeout/IO */
    uint32_t VpUsed;             /* hardware VP index used */
    uint32_t NotifyWord;         /* raw mailbox1 completion word */
    uint32_t DescStatus;         /* SRAM descriptor D_STATUS */
    uint32_t ElapsedUs;          /* hardware execution time in microseconds */
    uint32_t DartError;          /* nonzero if DART fault latched */
    uint64_t DartFaultAddr;      /* DART faulting IOVA if DartError != 0 */
    uint32_t VpStatus[8];        /* VP diagnostic registers on error */
} AVD_SUBMIT_OUT;
