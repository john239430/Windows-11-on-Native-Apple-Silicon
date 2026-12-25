/* SPDX-License-Identifier: MIT */
/*
 * Windows IOCTL contract for AppleSepAttest (\\.\AuroraSepAttest).
 *
 * Strictly read-only, administrator/SYSTEM-only (SDDL_DEVOBJ_SYS_ALL_ADM_ALL),
 * mirroring Linux include/uapi/linux/apple_sep_attest.h (/dev/sep-attest).
 * Userspace supplies a freshness challenge nonce or allowlisted read selector,
 * never a raw SKS DER payload, key material, or mutating command.
 */
#ifndef APPLE_SEP_ATTEST_IOCTL_H_
#define APPLE_SEP_ATTEST_IOCTL_H_

#include <stdint.h>
#include "AppleSepAttestHandoff.h"

/* Device object names & symbolic link */
#define APPLE_SEP_ATTEST_NT_DEVICE_NAME  L"\\Device\\AuroraSepAttest"
#define APPLE_SEP_ATTEST_DOS_DEVICE_NAME L"\\DosDevices\\AuroraSepAttest"
#define APPLE_SEP_ATTEST_USER_PATH_W     L"\\\\.\\AuroraSepAttest"

/* {8e4a9c31-7b25-4d86-a3c1-5e72f908d41b} */
#ifdef DEFINE_GUID
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_SEP_ATTEST,
            0x8e4a9c31, 0x7b25, 0x4d86,
            0xa3, 0xc1, 0x5e, 0x72, 0xf9, 0x08, 0xd4, 0x1b);
#endif

#define APPLE_SEP_ATTEST_DEVICE_TYPE 0x8A52u

/* Maximum payload sizes enforced by both kernel driver and CLI collector */
#define APPLE_SEP_ATTEST_MAX_MBL_BYTES  (16u * 1024u)
#define APPLE_SEP_ATTEST_MAX_LPOL_BYTES (64u * 1024u)
#define APPLE_SEP_ATTEST_MAX_PNON_BYTES (80u * 1024u)
#define APPLE_SEP_ATTEST_MAX_SKS_BYTES  (32u * 1024u)

#ifdef CTL_CODE
#define IOCTL_AURORA_ATTEST_GET_HANDOFF \
    CTL_CODE(APPLE_SEP_ATTEST_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_AURORA_ATTEST_GET_INFO \
    CTL_CODE(APPLE_SEP_ATTEST_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_AURORA_ATTEST_READ_MBL \
    CTL_CODE(APPLE_SEP_ATTEST_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_AURORA_ATTEST_READ_LPOL \
    CTL_CODE(APPLE_SEP_ATTEST_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_AURORA_ATTEST_READ_PNON \
    CTL_CODE(APPLE_SEP_ATTEST_DEVICE_TYPE, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_AURORA_ATTEST_OSKA_DAK \
    CTL_CODE(APPLE_SEP_ATTEST_DEVICE_TYPE, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_AURORA_ATTEST_SYSKEY_PUB \
    CTL_CODE(APPLE_SEP_ATTEST_DEVICE_TYPE, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_AURORA_ATTEST_SYSKEY_CERT \
    CTL_CODE(APPLE_SEP_ATTEST_DEVICE_TYPE, 0x807, METHOD_BUFFERED, FILE_READ_ACCESS)

_Static_assert(IOCTL_AURORA_ATTEST_GET_HANDOFF == 0x8A526000u, "GET_HANDOFF CTL_CODE");
_Static_assert(IOCTL_AURORA_ATTEST_GET_INFO    == 0x8A526004u, "GET_INFO CTL_CODE");
_Static_assert(IOCTL_AURORA_ATTEST_READ_MBL    == 0x8A526008u, "READ_MBL CTL_CODE");
_Static_assert(IOCTL_AURORA_ATTEST_READ_LPOL   == 0x8A52600Cu, "READ_LPOL CTL_CODE");
_Static_assert(IOCTL_AURORA_ATTEST_READ_PNON   == 0x8A526010u, "READ_PNON CTL_CODE");
_Static_assert(IOCTL_AURORA_ATTEST_OSKA_DAK    == 0x8A526014u, "OSKA_DAK CTL_CODE");
_Static_assert(IOCTL_AURORA_ATTEST_SYSKEY_PUB  == 0x8A526018u, "SYSKEY_PUB CTL_CODE");
_Static_assert(IOCTL_AURORA_ATTEST_SYSKEY_CERT == 0x8A52601Cu, "SYSKEY_CERT CTL_CODE");
#else
#define IOCTL_AURORA_ATTEST_GET_HANDOFF 0x8A526000u
#define IOCTL_AURORA_ATTEST_GET_INFO    0x8A526004u
#define IOCTL_AURORA_ATTEST_READ_MBL    0x8A526008u
#define IOCTL_AURORA_ATTEST_READ_LPOL   0x8A52600Cu
#define IOCTL_AURORA_ATTEST_READ_PNON   0x8A526010u
#define IOCTL_AURORA_ATTEST_OSKA_DAK    0x8A526014u
#define IOCTL_AURORA_ATTEST_SYSKEY_PUB  0x8A526018u
#define IOCTL_AURORA_ATTEST_SYSKEY_CERT 0x8A52601Cu
#endif

/* Output buffer for IOCTL_AURORA_ATTEST_GET_HANDOFF (408 bytes) */
typedef struct _APPLE_SEP_ATTEST_HANDOFF_OUT {
    struct aura_windows_secboot_handoff Handoff;
    uint32_t HandoffValid;
    uint32_t HvcAvailable;
    uint64_t HvcLiveFlags;
    uint32_t HvcLiveMblSize;
    uint32_t HvcLiveMblEvents;
    uint64_t HvcRawOut2;
    uint64_t HvcRawOut3;
} APPLE_SEP_ATTEST_HANDOFF_OUT, *PAPPLE_SEP_ATTEST_HANDOFF_OUT;

/* Input buffer for IOCTL_AURORA_ATTEST_READ_PNON (8 bytes) */
typedef struct _APPLE_SEP_ATTEST_PNON_IN {
    uint32_t PnonOp;   /* Allowlisted: 0x0E, 0x26, 0x36, 0x3E */
    uint32_t Reserved; /* Must be 0 */
} APPLE_SEP_ATTEST_PNON_IN, *PAPPLE_SEP_ATTEST_PNON_IN;

/* Input buffer for IOCTL_AURORA_ATTEST_OSKA_DAK (56 bytes) */
typedef struct _APPLE_SEP_ATTEST_OSKA_DAK_IN {
    uint32_t SaltLen;  /* Must be 16..32 */
    uint32_t Reserved; /* Must be 0 */
    uint8_t  Salt[48];
} APPLE_SEP_ATTEST_OSKA_DAK_IN, *PAPPLE_SEP_ATTEST_OSKA_DAK_IN;

/* Input buffer for IOCTL_AURORA_ATTEST_SYSKEY_PUB / IOCTL_AURORA_ATTEST_SYSKEY_CERT (64 bytes) */
typedef struct _APPLE_SEP_ATTEST_SYSKEY_IN {
    uint32_t Skt;      /* 1=SIK, 2=UIK, 6=OIK, 9=DAK, 10=SDAK */
    uint32_t Skg;      /* 1=FACTORY (SIK only), 2=COMMITTED */
    uint32_t SaltLen;  /* 0 for PUB; 0..32 for CERT */
    uint32_t Reserved; /* Must be 0 */
    uint8_t  Salt[48];
} APPLE_SEP_ATTEST_SYSKEY_IN, *PAPPLE_SEP_ATTEST_SYSKEY_IN;

_Static_assert(sizeof(APPLE_SEP_ATTEST_HANDOFF_OUT) == 408u,
               "APPLE_SEP_ATTEST_HANDOFF_OUT size must be 408 bytes");
_Static_assert(sizeof(APPLE_SEP_ATTEST_PNON_IN) == 8u,
               "APPLE_SEP_ATTEST_PNON_IN size must be 8 bytes");
_Static_assert(sizeof(APPLE_SEP_ATTEST_OSKA_DAK_IN) == 56u,
               "APPLE_SEP_ATTEST_OSKA_DAK_IN size must be 56 bytes");
_Static_assert(sizeof(APPLE_SEP_ATTEST_SYSKEY_IN) == 64u,
               "APPLE_SEP_ATTEST_SYSKEY_IN size must be 64 bytes");

#endif /* APPLE_SEP_ATTEST_IOCTL_H_ */
