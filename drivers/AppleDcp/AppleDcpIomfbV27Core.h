/* SPDX-License-Identifier: MIT */
/* Wire layout derived from the MIT option of the Asahi Linux DCP driver.
 * Copyright 2021 Alyssa Rosenzweig
 * Copyright The Asahi Linux Contributors */
#ifndef ASI_APPLE_DCP_IOMFB_V27_CORE_H
#define ASI_APPLE_DCP_IOMFB_V27_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 26A428 / firmware 27.0 only. This is NOT the 25G H17P/H17G ABI.
 * Deliberately separate from the 12.x/13.x client. No hardware access,
 * session creation, mapping ownership, or completion retirement occurs here.
 * The caller must qualify firmware and adopt its live session before use.
 */
#define ASI_DCP_V27_SURFACE_SIZE 0x22cu
#define ASI_DCP_V27_SWAP_SIZE 0xff4u
#define ASI_DCP_V27_3_SWAP_SIZE 0x1144u
#define ASI_DCP_V27_START_SIZE 0x10u
#define ASI_DCP_V27_COMPLETE_SIZE 0x730u
#define ASI_DCP_V27_COMPLETE_TAG 594u
#define ASI_DCP_V27_BACKGROUND UINT32_C(0x80000000)

enum asi_dcp_v27_status {
    ASI_DCP_V27_OK = 0,
    ASI_DCP_V27_ERR_ARGUMENT = -270,
    ASI_DCP_V27_ERR_SIZE = -271,
    ASI_DCP_V27_ERR_RANGE = -272,
    ASI_DCP_V27_ERR_WIRE = -273
};

enum asi_dcp_v27_method {
    ASI_DCP_V27_START_SIGNAL,
    ASI_DCP_V27_SWAP_START,
    ASI_DCP_V27_SWAP_SUBMIT,
    ASI_DCP_V27_SET_DISPLAY_DEVICE,
    ASI_DCP_V27_IS_MAIN_DISPLAY,
    ASI_DCP_V27_SET_DIGITAL_OUT_MODE,
    ASI_DCP_V27_GET_COLOR_REMAP_MODE,
    ASI_DCP_V27_FIRST_CLIENT_OPEN,
    ASI_DCP_V27_LAST_CLIENT_CLOSE,
    ASI_DCP_V27_ABORT_SWAPS,
    ASI_DCP_V27_SET_POWER_STATE,
    ASI_DCP_V27_METHOD_COUNT
};

/* Returns NULL for an unknown method. Tags are display-order ASCII;
 * the dcpep framing codec performs their wire byte reversal. */
const char *asi_dcp_v27_method_tag(enum asi_dcp_v27_method method);
/* Firmware 27.2 renumbered IOMobileFramebufferAP (+50: A451, A456, A458, ...). */
const char *asi_dcp_v27_2_method_tag(enum asi_dcp_v27_method method);
/* Firmware 27.3 (26C60/26C62) inserted one method at A521, shifting A521..A542
 * by +1 (ABORT_SWAPS A529->A530, SET_POWER_STATE A534->A535) while keeping
 * A451..A520 unchanged. */
const char *asi_dcp_v27_3_method_tag(enum asi_dcp_v27_method method);

struct asi_dcp_v27_rect { uint32_t x, y, width, height; };

struct asi_dcp_v27_surface {
    uint32_t width, height, stride;
    /* Size of the already-mapped allocation, including any stride padding. */
    uint64_t mapped_size;
    uint64_t iova;
    bool premultiplied;
};

struct asi_dcp_v27_plane {
    bool present;
    struct asi_dcp_v27_surface surface;
    struct asi_dcp_v27_rect src, dst;
};

struct asi_dcp_v27_swap {
    uint32_t swap_id;
    /* Low four bits update slots, including absent slots to clear them.
     * Bit 31 updates the background. Completed mirrors enabled on wire. */
    uint32_t enabled;
    uint32_t background;
    struct asi_dcp_v27_plane planes[4];
    /* AGTCNTVCTSS / native 24 MHz continuous ticks on T6050, NOT the
     * redirected architectural counter or Windows QPC ticks. Zero disables
     * timestamps. Conversion/clock acquisition belongs to the platform. */
    uint64_t timestamp, previous_submit_timestamp;
    bool brightness_update;
    uint32_t brightness_nits;
    bool clear;
};

struct asi_dcp_v27_submit_reply {
    bool out_value;
    uint32_t out_u32;
    uint32_t firmware_status;
};

struct asi_dcp_v27_completion {
    uint32_t swap_id;
    uint32_t info_count;
    bool data_present;
    /* This is an observation, never permission to release a mapping.
     * The lifetime core must match the exact outstanding swap/session. */
};

/* Input structs and output buffers must not overlap. All validation precedes
 * output writes; errors leave the destination unchanged. Explicit byte
 * marshaling supports unaligned buffers without packed-struct dereferences.
 * Only linear single-plane BGRA8 is supported by this initial codec. */
int asi_dcp_v27_surface_pack(void *out, size_t size,
                            const struct asi_dcp_v27_surface *surface);
int asi_dcp_v27_swap_pack(void *out, size_t size,
                         const struct asi_dcp_v27_swap *swap);
int asi_dcp_v27_3_swap_pack(void *out, size_t size,
                           const struct asi_dcp_v27_swap *swap);
int asi_dcp_v27_start_pack(void *out, size_t size, uint32_t swap_id,
                          uint64_t client, bool client_null);
int asi_dcp_v27_start_reply(const void *data, size_t size,
                           uint32_t *swap_id, uint32_t *firmware_status);
int asi_dcp_v27_submit_reply_parse(const void *data, size_t size,
                                 struct asi_dcp_v27_submit_reply *reply);
int asi_dcp_v27_completion_parse(unsigned int tag, const void *data, size_t size,
                               struct asi_dcp_v27_completion *completion);

/* Pack a unified session's asi_dcp_h17g_swap (BGRA8 or L10R, P3_D65 or
 * native colorspace, full brightness ceiling/activation/unity block) into the
 * 0xff4-byte firmware 27.0/27.2 or 0x1144-byte firmware 27.3 wire record. */
struct asi_dcp_h17g_swap;
int asi_dcp_v27_swap_pack_h17g(void *out, size_t size,
                               const struct asi_dcp_h17g_swap *swap);
int asi_dcp_v27_3_swap_pack_h17g(void *out, size_t size,
                                 const struct asi_dcp_h17g_swap *swap);
int asi_dcp_v27_blank_pack(void *out, size_t size, uint32_t swap_id,
                           uint32_t max_nits);
int asi_dcp_v27_3_blank_pack(void *out, size_t size, uint32_t swap_id,
                             uint32_t max_nits);

#endif
