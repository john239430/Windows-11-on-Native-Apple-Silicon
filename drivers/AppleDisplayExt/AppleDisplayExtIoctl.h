/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

#ifndef CTL_CODE
#define FILE_DEVICE_UNKNOWN 0x00000022
#define METHOD_BUFFERED     0
#define METHOD_IN_DIRECT    1
#define FILE_ANY_ACCESS     0
#define CTL_CODE(DeviceType, Function, Method, Access) \
    (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#endif

#define APPLE_DISPEXT_NT_DEVICE_NAME      L"\\Device\\AppleDisplayExt"
#define APPLE_DISPEXT_DOS_DEVICE_NAME     L"\\DosDevices\\AppleDisplayExt"
#define APPLE_DISPEXT_WIN32_DEVICE_NAME   "\\\\.\\AppleDisplayExt"
#define APPLE_DISPEXT_WIN32_DEVICE_NAME_W L"\\\\.\\AppleDisplayExt"

#define APPLE_DISPEXT_MAX_MODES           128u

/* Driver state machine values */
#define APPLE_DISPEXT_STATE_INIT          0u
#define APPLE_DISPEXT_STATE_RTKIT_UP      1u
#define APPLE_DISPEXT_STATE_DPTX_READY    2u
#define APPLE_DISPEXT_STATE_HPD_HIGH      3u
#define APPLE_DISPEXT_STATE_STREAMING     4u
#define APPLE_DISPEXT_STATE_ERROR         5u

typedef struct _APPLE_DISPEXT_TIMING_MODE {
    uint32_t Valid;
    uint32_t Width;
    uint32_t Height;
    uint16_t FpsFrac;
    uint16_t FpsInt;
    uint32_t Reserved[2];
} APPLE_DISPEXT_TIMING_MODE;

typedef struct _APPLE_DISPEXT_STATUS {
    uint32_t Version;
    uint32_t State;
    uint32_t PortIndex;
    uint32_t DpConnected;
    uint32_t Hpd;
    uint32_t PowerOn;
    uint32_t LinkRateMbps;
    uint32_t ActiveLanes;
    uint32_t TimingModeCount;
    uint32_t ColorModeCount;
    uint32_t ActiveWidth;
    uint32_t ActiveHeight;
    uint32_t ActiveFps;
    uint32_t ActiveStride;
    uint32_t SwapCount;
    uint32_t DptxApCallCount;
    int32_t  LastError;
    uint32_t LastStep;
    uint64_t RtkitEndpointsMask;
    uint64_t FbIova[2];
    APPLE_DISPEXT_TIMING_MODE Modes[APPLE_DISPEXT_MAX_MODES];
} APPLE_DISPEXT_STATUS;

typedef struct _APPLE_DISPEXT_SET_MODE_REQ {
    uint32_t Width;
    uint32_t Height;
    uint32_t FpsInt;
} APPLE_DISPEXT_SET_MODE_REQ;

#define APPLE_DISPEXT_PRESENT_FLAG_BLANK  1u

typedef struct _APPLE_DISPEXT_PRESENT_REQ {
    uint32_t Width;
    uint32_t Height;
    uint32_t Pitch;
    uint32_t Flags;
} APPLE_DISPEXT_PRESENT_REQ;

#define IOCTL_APPLE_DISPEXT_GET_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_DISPEXT_SET_MODE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_DISPEXT_PRESENT_FRAME \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_IN_DIRECT, FILE_ANY_ACCESS)
#define IOCTL_APPLE_DISPEXT_TEST_PATTERN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_DISPEXT_RECONNECT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _APPLE_DISPEXT_COLOR_MODE {
    uint32_t Valid;
    uint32_t Colorimetry;
    uint32_t Eotf;
    uint32_t Encoding;
    uint32_t Bpp;
    uint32_t Pad;
} APPLE_DISPEXT_COLOR_MODE;

typedef struct _APPLE_DISPEXT_COLOR_INFO {
    uint32_t ActiveColorIdx;
    uint32_t ColorModeCount;
    uint32_t LayerFmt;
    uint32_t LayerColorspace;
    uint32_t LayerEotf;
    uint32_t UseSetSurface;
    APPLE_DISPEXT_COLOR_MODE Modes[16];
} APPLE_DISPEXT_COLOR_INFO;

typedef struct _APPLE_DISPEXT_COLOR_CFG {
    uint32_t ColorIdx;       /* 0xFFFFFFFF = keep current */
    uint32_t LayerFmt;       /* 0 = keep current */
    uint32_t LayerColorspace;/* 0xFFFFFFFF = keep current */
    uint32_t LayerEotf;      /* 0 = keep current */
    uint32_t UseSetSurface;  /* 0 = SWAP_SET_LAYER, 1 = SET_SURFACE */
} APPLE_DISPEXT_COLOR_CFG;

#define IOCTL_APPLE_DISPEXT_GET_COLOR_INFO \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x806, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_DISPEXT_SET_COLOR_CFG \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x807, METHOD_BUFFERED, FILE_ANY_ACCESS)
