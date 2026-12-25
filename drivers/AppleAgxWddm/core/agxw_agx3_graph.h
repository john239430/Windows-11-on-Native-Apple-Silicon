/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G17_GRAPH_H
#define AGXW_G17_GRAPH_H
#include "agxw_kernel_uat.h"
#define AGXW_G17_OBJECT_COUNT 15u
#define AGXW_G17_MAPPING_COUNT 43u
/* common26 (GPU firmware 26B123, macOS 27.2 layout) adds the KICK_SHARED page
 * and the two firmware log buffers the host publishes before init. */
#define AGXW_G17_OBJECT_COUNT_26B123 18u
#define AGXW_G17_MAPPING_COUNT_26B123 46u
#define AGXW_G17_OBJECT_COUNT_MAX 18u
#define AGXW_G17_MAX_OBJECT_PAGES 94u
#define AGXW_G17_PROFILE_25G76 UINT32_C(0x32354776)
#define AGXW_G17_PROFILE_26B123 UINT32_C(0x32364231)
#define AGXW_G17_PROFILE_J700_26B123 UINT32_C(0x4a373030)
#define AGXW_G17_PROFILE_J704_26B123 UINT32_C(0x4a373034)
#define AGXW_G17_PROFILE_J714_26B123 UINT32_C(0x4a373134)
#define AGXW_G17_PROFILE_J716C_26B123 UINT32_C(0x4a373136)
#define AGXW_G17_PROFILE_J775D_26B123 UINT32_C(0x4a373735)
/* macOS 27.3 (26C60/26C62, RTKit-3514.60.8): same object/mapping topology as
 * 26B123 with bumped ROOT ver_info and +4 byte forced-idle timeout slot in HwDataA. */
#define AGXW_G17_PROFILE_26C62 UINT32_C(0x32364332)
#define AGXW_G17_PROFILE_J700_26C62 UINT32_C(0x6a373030)
#define AGXW_G17_PROFILE_J704_26C62 UINT32_C(0x6a373034)
#define AGXW_G17_PROFILE_J714_26C62 UINT32_C(0x6a373134)
#define AGXW_G17_PROFILE_J716C_26C62 UINT32_C(0x6a373136)
#define AGXW_G17_PROFILE_J775D_26C62 UINT32_C(0x6a373735)

static inline int agxw_g17_profile_is_26c62(uint32_t profile)
{
    return profile == AGXW_G17_PROFILE_26C62 ||
           profile == AGXW_G17_PROFILE_J700_26C62 ||
           profile == AGXW_G17_PROFILE_J704_26C62 ||
           profile == AGXW_G17_PROFILE_J714_26C62 ||
           profile == AGXW_G17_PROFILE_J716C_26C62 ||
           profile == AGXW_G17_PROFILE_J775D_26C62;
}

static inline int agxw_g17_profile_is_common26(uint32_t profile)
{
    return profile == AGXW_G17_PROFILE_26B123 ||
           profile == AGXW_G17_PROFILE_J700_26B123 ||
           profile == AGXW_G17_PROFILE_J704_26B123 ||
           profile == AGXW_G17_PROFILE_26C62 ||
           profile == AGXW_G17_PROFILE_J700_26C62 ||
           profile == AGXW_G17_PROFILE_J704_26C62;
}

static inline int agxw_g17_profile_is_m5_graph(uint32_t profile)
{
    return profile == AGXW_G17_PROFILE_J714_26B123 ||
           profile == AGXW_G17_PROFILE_J716C_26B123 ||
           profile == AGXW_G17_PROFILE_J775D_26B123 ||
           profile == AGXW_G17_PROFILE_J714_26C62 ||
           profile == AGXW_G17_PROFILE_J716C_26C62 ||
           profile == AGXW_G17_PROFILE_J775D_26C62;
}
enum agxw_g17_object_id
{
    AGXW_G17_PRIMARY_INITDATA,
    AGXW_G17_SECONDARY_INITDATA,
    AGXW_G17_PRIVATE_CLUSTER,
    AGXW_G17_SHARED_CLUSTER,
    AGXW_G17_REGION_A,
    AGXW_G17_REGION_C,
    AGXW_G17_FWCTL,
    AGXW_G17_PB_DESCRIPTOR,
    AGXW_G17_UMA_DESCRIPTOR,
    AGXW_G17_QOS,
    AGXW_G17_AON_PTD,
    AGXW_G17_COMPLETION_0,
    AGXW_G17_COMPLETION_1,
    AGXW_G17_COMPLETION_2,
    AGXW_G17_COMPLETION_3,
    AGXW_G17_KICK_SHARED,
    AGXW_G17_FW_LOG_GFX,
    AGXW_G17_FW_LOG_GFX1
};
enum agxw_g17_state
{
    AGXW_G17_EMPTY,
    AGXW_G17_PREPARED,
    AGXW_G17_BOUND,
    AGXW_G17_PUBLISHED,
    AGXW_G17_RETAINED
};
enum agxw_g17_result
{
    AGXW_G17_OK,
    AGXW_G17_ARGUMENT = -1,
    AGXW_G17_ALLOCATION = -2,
    AGXW_G17_MAPPING = -3,
    AGXW_G17_CLEANUP = -4,
    AGXW_G17_OWNERSHIP = -5
};
struct agxw_g17_buffer
{
    void *cpu;
    uint64_t *pages;
    uint64_t cookie;
    uint32_t page_count;
};
struct agxw_g17_ops
{
    void *context;
    /* Sole-owner, pre-publication API. Return writable normal RAM, one exact
     * 16-KiB physical page per entry, stable metadata and unique ownership.
     * The backend must not alias these allocations with its page tables or
     * other clients, and must not start/register firmware from any callback. */
    /* Failure must leave a zero buffer. A nonzero failure result is retained. */
    int (*allocate)(void *, uint32_t object, uint32_t pages, struct agxw_g17_buffer *);
    /* Failure leaves ownership/metadata unchanged; success consumes it. */
    int (*release)(void *, struct agxw_g17_buffer *);
    /* Complete CPU->device cache visibility and ordering before returning. */
    int (*sync)(void *, const struct agxw_g17_buffer *);
};
struct agxw_g17_object_info
{
    uint64_t va;
    uint32_t bytes;
    uint32_t protection;
};
struct agxw_g17_graph
{
    struct agxw_g17_ops ops;
    struct agxw_g17_buffer buffers[AGXW_G17_OBJECT_COUNT_MAX];
    struct agxw_kernel_uat_mapper *mapper;
    uint32_t profile, object_count;
    enum agxw_g17_state state;
    uint32_t owned_count, mapped_count;
    int platform_error;
};
/* 25G76 table (the original profile). */
const struct agxw_g17_object_info *agxw_g17_object(uint32_t object);
/* Object table of one firmware profile; NULL for an unknown profile or id. */
const struct agxw_g17_object_info *agxw_g17_profile_object(uint32_t profile,
                                                           uint32_t object);
uint32_t agxw_g17_profile_object_count(uint32_t profile);
void agxw_g17_graph_init(struct agxw_g17_graph *);
int agxw_g17_graph_build(struct agxw_g17_graph *, const struct agxw_g17_ops *,
                         uint32_t firmware_profile, uint64_t timestamp);
int agxw_g17_graph_bind(struct agxw_g17_graph *, struct agxw_kernel_uat_mapper *,
                        struct ntasi_agx_uat_path_snapshot *, size_t journal_count);
int agxw_g17_graph_release(struct agxw_g17_graph *,
                           struct ntasi_agx_uat_path_snapshot *, size_t journal_count);
/* Records external publication/uncertainty; does not publish. No release or
 * invented drain proof exists for these states in this slice. */
int agxw_g17_graph_retain(struct agxw_g17_graph *, int published);
#endif
