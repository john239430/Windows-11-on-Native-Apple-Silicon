/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * User-mode bridge IOCTLs for AppleSpi3Diag keyboard remapping and Fn-row mode.
 * Shared between AppleSpi3Diag.sys and user-mode utilities (for example
 * tools/apple-kbd-bridge.ps1).
 */

/* {a6d37e40-8b21-4d7c-9e14-2c5b8f3a1092} */
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_SPI3_KBD,
    0xa6d37e40, 0x8b21, 0x4d7c,
    0x9e, 0x14, 0x2c, 0x5b, 0x8f, 0x3a, 0x10, 0x92);

#define APPLE_SPI3_KBD_SYMLINK_NAME L"\\DosDevices\\AppleSpi3Kbd"

#define APPLE_SPI3_KBD_DEVICE_TYPE 0x8A32u
#define APPLE_SPI3_KBD_CONFIG_VERSION 1u

#define IOCTL_APPLE_SPI3_GET_KBD_CONFIG \
    CTL_CODE(APPLE_SPI3_KBD_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_APPLE_SPI3_SET_KBD_CONFIG \
    CTL_CODE(APPLE_SPI3_KBD_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct _APPLE_SPI3_KBD_CONFIG {
    UINT32 Version;     /* Must be APPLE_SPI3_KBD_CONFIG_VERSION (1) */
    UINT32 FnMode;      /* 0=F-keys only, 1=Media/brightness first, 2=F-keys first */
    UINT32 SwapOptCmd;  /* 1=Command->Alt & Option->Win (default), 0=Mac physical */
    UINT32 SwapFnCtrl;  /* 0=Control->Control & Fn->Fn (default), 1=Fn<->Left Control */
} APPLE_SPI3_KBD_CONFIG, *PAPPLE_SPI3_KBD_CONFIG;
