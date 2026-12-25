/* SPDX-License-Identifier: MIT */
#pragma once
/* Include windows.h/winioctl.h in user mode, ntddk.h in kernel mode first.
 * All controls are METHOD_BUFFERED and restricted to administrators by the
 * device ACL. No pointer or CPU/DMA address crosses this interface, and no
 * control takes key material: Windows' own supplicant runs the handshake.
 * ABI 2 retired the connect (0xa12) and key-staging (0xa14) controls; those
 * function codes complete as invalid device requests and are not reused. */
#define CEN_WIFI_ABI 2u
/* Private device interface on the Wi-Fi FDO. NetAdapterCx sends opens without
 * an NDIS reference string to the client's queues; the FDO stays unnamed so
 * NDIS owns its miniport naming. Access comes from the INF device ACL. */
#define CEN_WIFI_INTERFACE_GUID \
    { 0xa81a0d71, 0xdbe7, 0x44c1, { 0xa9, 0x1a, 0xf3, 0x1a, 0xba, 0xf7, 0xc0, 0x5b } }
#define IOCTL_CEN_WIFI_STATUS CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa10, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_CEN_WIFI_SCAN CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa11, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_CEN_WIFI_DISCONNECT CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa13, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define CEN_BSS_LIMIT 64u

typedef struct _CEN_WIFI_BSS {
    UCHAR Bssid[6];
    UCHAR Channel, Band; /* ACI 0=2.4 GHz, 1=5 GHz. 6 GHz is not qualified. */
    CHAR Rssi;
    UCHAR SsidLength;
    UCHAR Ssid[32];
    USHORT RsnCapabilities;
    UCHAR Wpa2Ccmp;
    UCHAR Flags; /* CEN_BSS_*; was Reserved (always 0), so the ABI size is unchanged */
} CEN_WIFI_BSS;
/* Flags, from the beacon/probe response. AKM bits are set only when the RSN
 * element's group and a pairwise cipher are CCMP-128. PHY bits name the
 * highest capability elements the BSS advertises. */
#define CEN_BSS_AKM_8021X 0x01u  /* 00-0f-ac:1, WPA2-Enterprise */
#define CEN_BSS_AKM_SAE 0x02u    /* 00-0f-ac:8 (informational: SAE is not implemented) */
#define CEN_BSS_AKM_PSK256 0x04u /* 00-0f-ac:6 (informational) */
#define CEN_BSS_OPEN 0x08u       /* Privacy bit clear, no RSN and no WPA element */
#define CEN_BSS_PHY_HT 0x10u
#define CEN_BSS_PHY_VHT 0x20u
#define CEN_BSS_PHY_HE 0x40u
#define CEN_BSS_PHY_EHT 0x80u
typedef struct _CEN_WIFI_SCAN_RESULT {
    ULONG Version, Count;
    CEN_WIFI_BSS Entries[CEN_BSS_LIMIT];
} CEN_WIFI_SCAN_RESULT;
typedef struct _CEN_WIFI_STATUS {
    ULONG Version, Ready, Connected, Faulted;
    LONG LastStatus;
    ULONG TxSubmitted, TxCompleted, TxFailed, RxDelivered, RxDropped;
} CEN_WIFI_STATUS;

