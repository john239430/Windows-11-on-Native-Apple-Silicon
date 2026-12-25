/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <stdint.h>
/* Packet rules of the N1 Bluetooth function, free of any Windows dependency so
 * tests/e2e/centauri-bluetooth can run them on a host. All buffers are
 * caller-owned copies, never device-visible DMA storage, except the command
 * descriptor of CenBtPrepareCommand, which is not posted yet. */

/* Ring slot payloads (footers) that bound what the stack may send. */
#define CEN_BT_ACL_FOOTER 2592u
#define CEN_BT_LE_FOOTER   256u
#define CEN_BT_ISO_FOOTER  260u
#define CEN_BT_LINKS 8u

typedef struct _CEN_BT_REPORT_COUNTS {
    uint32_t Reports, PhyFixed, ScanResponseFixed, Truncated;
} CEN_BT_REPORT_COUNTS;
typedef struct _CEN_BT_LINK {
    uint8_t Used, Address[6];
    uint16_t Handle;
} CEN_BT_LINK;
typedef struct _CEN_BT_HCI {
    uint8_t Hrb;            /* firmware has the extended (HRB) link commands */
    uint8_t CreatePending;  /* one extended Create Connection awaits status */
    uint16_t SyncWire, SyncStandard; /* same for a synchronous setup */
    CEN_BT_LINK Links[CEN_BT_LINKS]; /* ACL links of an extended type */
    uint8_t LinkType[4096]; /* by handle: 0 none, 1 BR/EDR, 2 LE */
    uint32_t ExtendedLinks, ExtendedSyncs, BufferClamps;
    uint32_t AcceptListScans, AcceptListConnects;
} CEN_BT_HCI;

/* Host Reset: every connection and pending translation is gone. */
void CenBtHciReset(CEN_BT_HCI *Hci);
/* Nonzero if the stack may send this command. */
int CenBtCommandValid(const uint8_t *Packet, size_t Length);
/* Rewrite a validated command in place for the firmware. Capacity is the size
 * of the buffer. Returns the new length, or 0 to retry later. */
size_t CenBtPrepareCommand(CEN_BT_HCI *Hci, uint8_t *Packet, size_t Length, size_t Capacity);
/* Rewrite an event in place for the stack and track links. */
void CenBtNormalizeEvent(CEN_BT_HCI *Hci, uint8_t *Packet, size_t Length);
CEN_BT_REPORT_COUNTS CenBtNormalizeScanReports(uint8_t *Data, size_t Length);
/* HCI length of a received ring payload of Wire bytes; 0 if malformed. */
size_t CenBtEventLength(const uint8_t *Packet, size_t Wire);
size_t CenBtAclLength(const uint8_t *Packet, size_t Wire);
