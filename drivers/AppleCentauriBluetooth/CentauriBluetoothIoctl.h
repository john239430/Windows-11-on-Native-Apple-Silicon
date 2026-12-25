/* SPDX-License-Identifier: MIT */
#pragma once
/* Include windows.h/winioctl.h or ntddk.h first. Read-only, administrator-only. */
#define IOCTL_CEN_BT_DIAGNOSTIC CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa20, METHOD_BUFFERED, FILE_READ_ACCESS)
typedef struct _CEN_BT_DIAGNOSTIC {
    ULONG Size, Version, Ready, Faulted, LastStatus;
    ULONG CommandsSent, InquiryCommands;
    ULONG LeLegacyParamCommands, LeLegacyEnableCommands, LeExtParamCommands, LeExtEnableCommands;
    ULONG ScanReplies, LastScanOpcode, LastScanStatus;
    ULONG EventsQueued, EventsDelivered, ExtendedReports, PhyFixedReports;
    ULONG ScanResponseFixedReports, TruncatedReportEvents, FifoBackpressure;
    /* Appended: HCI Resets after the first (radio turned back on). */
    ULONG Resets;
    /* Appended: frames dropped, rewrites for the firmware, recovery. */
    ULONG MalformedFrames, UnsupportedFrames, VoiceRouteFailed;
    ULONG ExtendedLinks, ExtendedSyncs, BufferClamps;
    ULONG AcceptListScans, AcceptListConnects, RecoveryRequested;
    /* Appended: 1 while the controller has Secure Connections turned on. */
    ULONG SecureConnections;
} CEN_BT_DIAGNOSTIC;
