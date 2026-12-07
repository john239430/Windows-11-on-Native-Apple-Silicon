/* SPDX-License-Identifier: MIT */
/*
 * The info page aura serves for the J715's Wi-Fi/Bluetooth module (src/aura/src/hv/windows/hv_wlan.h,
 * which is authoritative: keep the two in step). Read-only, at the first memory resource of the
 * ACPI devices NTAS4388 (Wi-Fi) and NTAS438B (Bluetooth).
 */
#pragma once

#define HV_WLAN_INFO_MAGIC   0x4e494c57u /* "WLIN" */
#define HV_WLAN_INFO_VERSION 1u
#define HV_WLAN_INFO_SIZE    0x10000u

#define HV_WLAN_FN_WIFI 0
#define HV_WLAN_FN_BT   1

#define HV_WLAN_RAIL_ON 0x1u
#define HV_WLAN_LINK_UP 0x2u
#define HV_WLAN_WIFI_OK 0x4u
#define HV_WLAN_BT_OK   0x8u

#define HV_WLAN_BLOB_BT_CAL_BF 0
#define HV_WLAN_BLOB_BT_CAL    1
#define HV_WLAN_BLOB_WIFI_CAL  2
#define HV_WLAN_BLOBS          4

#pragma pack(push, 1)
typedef struct _HV_WLAN_FN {
    ULONG id;
    ULONG class_rev;
    ULONG64 cfg;
    ULONG64 bar[6];
    ULONG64 bar_size[6];
    ULONG64 dma_ipa;
    ULONG64 dma_size;
    ULONG64 dma_iova;
    ULONG gsiv;
    ULONG msi_vector;
    ULONG sid;
    ULONG rsvd;
} HV_WLAN_FN;

typedef struct _HV_WLAN_INFO {
    ULONG magic;
    ULONG version;
    ULONG flags;
    ULONG link;
    HV_WLAN_FN fn[2];
    UCHAR wifi_mac[8];
    UCHAR bt_addr[8];
    CHAR module_instance[16];
    CHAR antenna_sku[8];
    ULONG blob_off[HV_WLAN_BLOBS];
    ULONG blob_len[HV_WLAN_BLOBS];
} HV_WLAN_INFO;
#pragma pack(pop)

C_ASSERT(sizeof(HV_WLAN_FN) == 152);
C_ASSERT(FIELD_OFFSET(HV_WLAN_INFO, fn) == 16);
C_ASSERT(FIELD_OFFSET(HV_WLAN_INFO, wifi_mac) == 320);
