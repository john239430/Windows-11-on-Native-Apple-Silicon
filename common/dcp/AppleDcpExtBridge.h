/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_EXT_BRIDGE_H
#define ASI_APPLE_DCP_EXT_BRIDGE_H

/*
 * Kernel-mode callback bridge & handoff ABI shared between:
 *   - AppleDisplayExt.sys (EP 0x29 dcpav-audio-interface-epic owner)
 *   - AppleDpAudio.sys    (KMDF + ACX 1.1 owner for ACPI\AURA8183 \_SB.DPAU)
 *   - Mu AuraDcpExtAcpiPublisher.c (reserved DPAU handoff page)
 */

#include <stdint.h>
#include <stdbool.h>

#define AURORA_DCP_AV_AUDIO_CALLBACK_NAME   L"\\Callback\\AuroraDcpAvAudioV1"
#define AURORA_DCP_AV_AUDIO_MAGIC           UINT32_C(0x44504155) /* 'DPAU' */
#define AURORA_DCP_EXT_VERSION              1u
#define AURORA_DCP_EXT_MAX_PORTS            2u

/* ---- AV Audio Bridge (\Callback\AuroraDcpAvAudioV1) ---- */

typedef enum _AURORA_DCP_AV_AUDIO_MSG_KIND {
    AURORA_DCP_AV_MSG_SINK_PLUG   = 1, /* AppleDisplayExt -> AppleDpAudio */
    AURORA_DCP_AV_MSG_SINK_UNPLUG = 2, /* AppleDisplayExt -> AppleDpAudio */
    AURORA_DCP_AV_MSG_QUERY_SINKS = 3, /* AppleDpAudio -> AppleDisplayExt */
    AURORA_DCP_AV_MSG_LINK_OP     = 4, /* AppleDpAudio -> AppleDisplayExt (sync) */
    AURORA_DCP_AV_MSG_POWER_HOLD  = 5, /* AppleDpAudio -> AppleDisplayExt (sync) */
} AURORA_DCP_AV_AUDIO_MSG_KIND;

typedef struct _AURORA_DCP_AV_AUDIO_CALLBACK_MSG {
    uint32_t Magic;
    uint32_t Version;
    uint32_t Kind;          /* AURORA_DCP_AV_AUDIO_MSG_KIND */
    uint32_t PortIndex;     /* 0 or 1 */
    uint32_t Connected;     /* non-zero when plugged */
    uint32_t MaxChannels;   /* 2..8 */
    uint32_t RateMask;      /* CTA-861 rate mask */
    uint32_t BitDepthMask;  /* CTA-861 bit-depth mask */
    uint32_t LinkOp;        /* enum asi_dcp_av_link_op */
    uint32_t Format;        /* 1 = LPCM */
    uint32_t Channels;      /* 2, 6, 8 */
    uint32_t SampleBits;    /* 16, 24 */
    uint32_t SampleRate;    /* 32000, 44100, 48000, ... */
    uint32_t PowerHold;     /* 1 = hold awake, 0 = release */
    int32_t  Status;        /* out: 0 on success, negative error otherwise */
    uint32_t LinkRunning;   /* out: for OP_QUERY */
} AURORA_DCP_AV_AUDIO_CALLBACK_MSG;

/* ---- Reserved DPAU handoff page from Mu AuraDcpExtAcpiPublisher.c ---- */

#define AURORA_DPAU_HANDOFF_MAGIC   UINT32_C(0x55415044) /* 'DPAU' */
#define AURORA_DPAU_HANDOFF_VERSION 1u
#define AURORA_DPAU_HANDOFF_SIZE    (64u * 1024u)
#define AURORA_DPAU_MAX_SECTIONS    16u

#define AURORA_DPAU_SEC_CED_TUNABLES 1u
#define AURORA_DPAU_SEC_SSW_TUNABLES 2u

#define AURORA_DPAU_MAX_TUNABLES     128u

typedef struct _AURORA_DPAU_HANDOFF_HEADER {
    uint32_t Magic;
    uint32_t Version;
    uint32_t PortMask;
    uint32_t SectionCount;
    uint32_t TotalBytes;
    uint32_t Reserved;
} AURORA_DPAU_HANDOFF_HEADER;

typedef struct _AURORA_DPAU_SECTION {
    uint32_t Type;
    uint16_t Port;
    uint16_t Reserved;
    uint32_t Offset;
    uint32_t Length;
} AURORA_DPAU_SECTION;

typedef struct _AURORA_DPAU_TUNABLE_ENTRY {
    uint32_t Offset;
    uint32_t Mask;
    uint32_t Value;
} AURORA_DPAU_TUNABLE_ENTRY;

typedef struct _AURORA_DPAU_PORT_TUNABLES {
    uint32_t CedCount;
    uint32_t SswCount;
    AURORA_DPAU_TUNABLE_ENTRY Ced[AURORA_DPAU_MAX_TUNABLES];
    AURORA_DPAU_TUNABLE_ENTRY Ssw[AURORA_DPAU_MAX_TUNABLES];
} AURORA_DPAU_PORT_TUNABLES;

#endif
