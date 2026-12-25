/* SPDX-License-Identifier: MIT */
#include "agx_initdata.h"

#include <stddef.h>
#include <string.h>

const struct ntasi_agx_initdata_ver ntasi_agx_initdata_ver_g13 = {
    .gen = 13,
    .x = false,
    .fw_major = 12,
    .fw_minor = 3,
};

const struct ntasi_agx_initdata_ver ntasi_agx_initdata_ver_g14 = {
    .gen = 14,
    .x = false,
    .fw_major = 12,
    .fw_minor = 3,
};

/* gen=14, x=true: the only x==true instance in this file. Real selector for
 * T6020/T6021/T6022 (M2 Pro/Max/Ultra) -- see agx_initdata.h's "VERSION
 * SCOPE" and ntasi_agx_initdata_ver_g14x's own doc comment. */
const struct ntasi_agx_initdata_ver ntasi_agx_initdata_ver_g14x = {
    .gen = 14,
    .x = true,
    .fw_major = 12,
    .fw_minor = 3,
};

const struct ntasi_agx_initdata_ver ntasi_agx_initdata_ver_g14x_v13_5 = {
    .gen = 14,
    .x = true,
    .fw_major = 13,
    .fw_minor = 5,
};

/* UatLevelInfo.__init__, initdata.py:2104-2113. */
void ntasi_agx_initdata_uat_level_info_make(struct ntasi_agx_initdata_uat_level_info *out,
                                             uint8_t index_shift, uint16_t num_entries,
                                             uint64_t phys_mask)
{
    if (out == NULL)
        return;

    out->unk_1 = 14;
    out->unk_2 = 14;
    out->unk_3 = 8;
    out->index_shift = index_shift;
    out->unk_4 = 0x4000;
    out->num_entries = num_entries;
    out->unk_8 = 1;
    out->phys_mask = phys_mask;
    out->index_mask = ((uint64_t)(num_entries - 1)) << index_shift;
}

/* R_FAULT_INFO, hw/agx.py:15-24. */
void ntasi_agx_fault_info_decode(uint64_t reg, struct ntasi_agx_fault_info_reg *out)
{
    if (out == NULL)
        return;

    out->addr = (reg >> 30) & 0x3ffffffffull; /* bits 63:30, 34 bits */
    out->sideband = (uint8_t)((reg >> 23) & 0x7fu);   /* bits 29:23 */
    out->context = (uint8_t)((reg >> 17) & 0x3fu);    /* bits 22:17 */
    out->unit = (uint8_t)((reg >> 9) & 0xffu);        /* bits 16:9 */
    out->level = (uint8_t)((reg >> 7) & 0x3u);         /* bits 8:7 */
    out->unk_5 = (uint8_t)((reg >> 5) & 0x3u);          /* bits 6:5 */
    out->read = ((reg >> 4) & 0x1u) != 0;                /* bit 4 */

    uint8_t reason_raw = (uint8_t)((reg >> 1) & 0x7u); /* bits 3:1 */
    out->reason_raw = reason_raw;
    out->reason = (reason_raw <= NTASI_AGX_FAULT_REASON_UNK)
                      ? (enum ntasi_agx_fault_reason)reason_raw
                      : NTASI_AGX_FAULT_REASON_UNK;

    out->faulted = (reg & 0x1u) != 0; /* bit 0 */
}

static bool ntasi_agx_initdata_address_valid(uint64_t address)
{
    return address != 0 && (address & UINT64_C(7)) == 0;
}

int ntasi_agx_initdata_g14x_v13_5_build(
    struct ntasi_agx_initdata_root_verstamped *root,
    struct ntasi_agx_initdata_region_b_g14x *runtime_pointers,
    const struct ntasi_agx_initdata_g14x_v13_5_addresses *addresses)
{
    const uint64_t required[] = {
        addresses == NULL ? 0 : addresses->region_a,
        addresses == NULL ? 0 : addresses->runtime_pointers,
        addresses == NULL ? 0 : addresses->globals,
        addresses == NULL ? 0 : addresses->fw_status,
        addresses == NULL ? 0 : addresses->stats_vtx,
        addresses == NULL ? 0 : addresses->stats_frag,
        addresses == NULL ? 0 : addresses->stats_comp,
        addresses == NULL ? 0 : addresses->hwdata_a,
        addresses == NULL ? 0 : addresses->unkptr_190,
        addresses == NULL ? 0 : addresses->unkptr_198,
        addresses == NULL ? 0 : addresses->hwdata_b,
        addresses == NULL ? 0 : addresses->unkptr_1b8,
        addresses == NULL ? 0 : addresses->buffer_mgr_ctl_gpu,
        addresses == NULL ? 0 : addresses->buffer_mgr_ctl_fw,
    };

    if (root == NULL || runtime_pointers == NULL || addresses == NULL)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT;
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
        if (!ntasi_agx_initdata_address_valid(required[i]))
            return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS;
    }
    if (addresses->fwlog_buf != 0 &&
        !ntasi_agx_initdata_address_valid(addresses->fwlog_buf))
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS;

    memset(root, 0, sizeof(*root));
    memset(runtime_pointers, 0, sizeof(*runtime_pointers));

    root->ver_info[0] = 0xb390u;
    root->ver_info[1] = 0x70f8u;
    root->ver_info[2] = 0x0601u;
    root->ver_info[3] = 0x00b0u;
    root->regionA_addr = addresses->region_a;
    root->regionB_addr = addresses->runtime_pointers;
    root->regionC_addr = addresses->globals;
    root->fw_status_addr = addresses->fw_status;
    root->uat_page_size = 0x4000u;
    root->uat_page_bits = 14u;
    root->uat_num_levels = 3u;
    ntasi_agx_initdata_uat_level_info_make(
        &root->uat_level_info[0], 36u, 8u,
        NTASI_AGX_INITDATA_G14X_V13_5_UAT_PHYS_MASK);
    ntasi_agx_initdata_uat_level_info_make(
        &root->uat_level_info[1], 25u, 2048u,
        NTASI_AGX_INITDATA_G14X_V13_5_UAT_PHYS_MASK);
    ntasi_agx_initdata_uat_level_info_make(
        &root->uat_level_info[2], 14u, 2048u,
        NTASI_AGX_INITDATA_G14X_V13_5_UAT_PHYS_MASK);
    root->host_mapped_fw_allocations = 1u;

    runtime_pointers->stats_ta_addr = addresses->stats_vtx;
    runtime_pointers->stats_3d_addr = addresses->stats_frag;
    runtime_pointers->stats_cp_addr = addresses->stats_comp;
    runtime_pointers->hwdata_a_addr = addresses->hwdata_a;
    runtime_pointers->fault_info_addr = addresses->unkptr_190;
    runtime_pointers->unkptr_198 = addresses->unkptr_198;
    runtime_pointers->hwdata_b_addr = addresses->hwdata_b;
    runtime_pointers->hwdata_b_addr2 = addresses->hwdata_b;
    runtime_pointers->fwlog_ring2 = addresses->fwlog_buf;
    runtime_pointers->unkptr_1b8 = addresses->unkptr_1b8;
    runtime_pointers->buffer_mgr_ctl_gpu_addr = addresses->buffer_mgr_ctl_gpu;
    runtime_pointers->buffer_mgr_ctl_addr = addresses->buffer_mgr_ctl_fw;
    runtime_pointers->unk_6b38 = 0xffu;
    return NTASI_AGX_INITDATA_G14X_V13_5_OK;
}

int ntasi_agx_initdata_g14x_v13_5_stats_frag_init(void *buffer,
                                                   size_t buffer_size)
{
    const int32_t minus_one = -1;

    if (buffer == NULL)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT;
    if (buffer_size < NTASI_AGX_INITDATA_G14X_V13_5_STATS_FRAG_SIZE)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE;
    memset(buffer, 0, NTASI_AGX_INITDATA_G14X_V13_5_STATS_FRAG_SIZE);
    memcpy((uint8_t *)buffer +
               NTASI_AGX_INITDATA_G14X_V13_5_FRAG_CUR_STAMP_OFFSET,
           &minus_one, sizeof(minus_one));
    memcpy((uint8_t *)buffer +
               NTASI_AGX_INITDATA_G14X_V13_5_FRAG_UNK_ID_OFFSET,
           &minus_one, sizeof(minus_one));
    return NTASI_AGX_INITDATA_G14X_V13_5_OK;
}

int ntasi_agx_initdata_g14x_v13_5_work_stats_addresses(
    const struct ntasi_agx_initdata_g14x_v13_5_addresses *addresses,
    uint64_t work_stats[3])
{
    uint64_t next[3];

    if (addresses == NULL || work_stats == NULL ||
        addresses->stats_vtx == 0u || addresses->stats_frag == 0u ||
        addresses->stats_comp == 0u ||
        (addresses->stats_vtx & 7u) != 0u ||
        (addresses->stats_frag & 7u) != 0u ||
        (addresses->stats_comp & 7u) != 0u ||
        addresses->stats_vtx >
            UINT64_MAX -
                NTASI_AGX_INITDATA_G14X_V13_5_WORK_STATS_VTX_OFFSET ||
        addresses->stats_frag >
            UINT64_MAX -
                NTASI_AGX_INITDATA_G14X_V13_5_WORK_STATS_FRAG_OFFSET)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS;

    next[0] = addresses->stats_vtx +
        NTASI_AGX_INITDATA_G14X_V13_5_WORK_STATS_VTX_OFFSET;
    next[1] = addresses->stats_frag +
        NTASI_AGX_INITDATA_G14X_V13_5_WORK_STATS_FRAG_OFFSET;
    next[2] = addresses->stats_comp +
        NTASI_AGX_INITDATA_G14X_V13_5_WORK_STATS_COMP_OFFSET;
    memcpy(work_stats, next, sizeof(next));
    return NTASI_AGX_INITDATA_G14X_V13_5_OK;
}

int ntasi_agx_initdata_g14x_v13_5_calibration_sizes_validate(
    size_t hwdata_a_size, size_t hwdata_b_size, size_t globals_size)
{
    if (hwdata_a_size != NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE ||
        hwdata_b_size != NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE ||
        globals_size != NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE;
    return NTASI_AGX_INITDATA_G14X_V13_5_OK;
}

static bool ntasi_agx_initdata_blob_has_data(const uint8_t *blob,
                                              size_t size)
{
    for (size_t i = 0; i < size; i++) {
        if (blob[i] != 0)
            return true;
    }
    return false;
}

int ntasi_agx_initdata_g14x_v13_5_calibration_blobs_validate(
    const void *hwdata_a, size_t hwdata_a_size,
    const void *hwdata_b, size_t hwdata_b_size,
    const void *globals, size_t globals_size)
{
    int rc = ntasi_agx_initdata_g14x_v13_5_calibration_sizes_validate(
        hwdata_a_size, hwdata_b_size, globals_size);

    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return rc;
    if (hwdata_a == NULL || hwdata_b == NULL || globals == NULL)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT;
    if (!ntasi_agx_initdata_blob_has_data((const uint8_t *)hwdata_a,
                                          hwdata_a_size) ||
        !ntasi_agx_initdata_blob_has_data((const uint8_t *)hwdata_b,
                                          hwdata_b_size) ||
        !ntasi_agx_initdata_blob_has_data((const uint8_t *)globals,
                                          globals_size))
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE;
    return NTASI_AGX_INITDATA_G14X_V13_5_OK;
}

/* --------------------------------------------------------------------
 * The preboot handoff stamp: identify the blobs, do not merely detect them.
 * -------------------------------------------------------------------- */

typedef char ntasi_agx_handoff_stamp_size_check
    [(sizeof(struct ntasi_agx_handoff_stamp_v1) ==
      NTASI_AGX_HANDOFF_STAMP_SIZE)
         ? 1
         : -1];

uint32_t ntasi_agx_initdata_handoff_crc32(const void *data, size_t length)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t crc = 0xffffffffu;
    size_t index;

    if (data == NULL)
        return 0u;
    for (index = 0; index < length; index++) {
        unsigned bit;

        crc ^= bytes[index];
        for (bit = 0; bit < 8u; bit++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

size_t ntasi_agx_initdata_handoff_stamp_offset(size_t map_size,
                                                size_t payload_size)
{
    size_t offset;

    if (map_size < NTASI_AGX_HANDOFF_STAMP_SIZE)
        return 0u;
    offset = map_size - NTASI_AGX_HANDOFF_STAMP_SIZE;
    /*
     * The stamp must sit strictly beyond the payload. If it did not, the
     * has-data scan below would be reading stamp bytes and an all-zero
     * payload would look populated -- which is exactly the
     * correlate-vs-identify defect this whole mechanism exists to remove.
     */
    if (payload_size == 0u || payload_size > offset)
        return 0u;
    return offset;
}

static int ntasi_agx_handoff_stamp_read(
    const void *aperture, size_t map_size, size_t payload_size, uint32_t role,
    struct ntasi_agx_handoff_stamp_v1 *out)
{
    size_t offset = ntasi_agx_initdata_handoff_stamp_offset(map_size,
                                                             payload_size);
    struct ntasi_agx_handoff_stamp_v1 stamp;
    uint32_t recorded;

    if (offset == 0u)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_ARGUMENT;

    memcpy(&stamp, (const uint8_t *)aperture + offset, sizeof(stamp));

    if (stamp.signature != NTASI_AGX_HANDOFF_SIGNATURE ||
        stamp.version != NTASI_AGX_HANDOFF_VERSION ||
        stamp.structure_size != NTASI_AGX_HANDOFF_STAMP_SIZE)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_STAMP;
    if (stamp.role != role)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_INCOHERENT;
    if (stamp.reserved0 != 0u || stamp.reserved1 != 0u ||
        stamp.reserved2 != 0u || stamp.reserved3 != 0u)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_STAMP;

    recorded = stamp.stamp_crc32;
    stamp.stamp_crc32 = 0u;
    if (recorded == 0u ||
        ntasi_agx_initdata_handoff_crc32(&stamp, sizeof(stamp)) != recorded)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_STAMP;
    stamp.stamp_crc32 = recorded;

    *out = stamp;
    return NTASI_AGX_INITDATA_HANDOFF_OK;
}

struct ntasi_agx_handoff_expect {
    uint32_t builder_arm;
    uint32_t chip_id;
    uint32_t gpu_gen;
    uint32_t gpu_variant;
    uint32_t gpu_core;
    uint32_t fw_major;
    uint32_t fw_minor;
    size_t hwdata_a_size;
    size_t hwdata_b_size;
    size_t globals_size;
    size_t hwdata_a_map_size;
    size_t hwdata_b_map_size;
    size_t globals_map_size;
};

/* Does this stamp describe the initdata graph THIS BINARY was compiled
 * against? Every field below has a different internal layout on the other
 * side of its check, so none of them is decoration. */
static int ntasi_agx_handoff_stamp_identity(
    const struct ntasi_agx_handoff_stamp_v1 *stamp,
    const struct ntasi_agx_handoff_expect *expect)
{
    if (stamp->generator_abi != NTASI_AGX_HANDOFF_GENERATOR_ABI)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_VARIANT;
    if (stamp->builder_arm != expect->builder_arm)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_VARIANT;
    if (stamp->chip_id != expect->chip_id ||
        stamp->gpu_gen != expect->gpu_gen ||
        stamp->gpu_variant != expect->gpu_variant ||
        stamp->gpu_core != expect->gpu_core)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_VARIANT;
    if (stamp->firmware_compat_maj != expect->fw_major ||
        stamp->firmware_compat_min != expect->fw_minor)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_VARIANT;
    if (stamp->hwdata_a_size != expect->hwdata_a_size ||
        stamp->hwdata_b_size != expect->hwdata_b_size ||
        stamp->globals_size != expect->globals_size)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_VARIANT;
    if (stamp->hwdata_a_map_size != expect->hwdata_a_map_size ||
        stamp->hwdata_b_map_size != expect->hwdata_b_map_size ||
        stamp->globals_map_size != expect->globals_map_size)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_VARIANT;
    /*
     * gpu_rev_id and num_cores are RECORDED but not gated: they vary between
     * individual units and do not change the initdata layout. Gating on
     * them would refuse a legitimate machine; ignoring them would lose the
     * evidence. They are carried so telemetry can show them.
     */
    return NTASI_AGX_INITDATA_HANDOFF_OK;
}

static int ntasi_agx_handoff_validate_expect(
    const struct ntasi_agx_handoff_expect *expect,
    const void *hwdata_a, size_t hwdata_a_map_size,
    const void *hwdata_b, size_t hwdata_b_map_size,
    const void *globals, size_t globals_map_size,
    struct ntasi_agx_handoff_stamp_v1 *stamp_out)
{
    const size_t payload_size[NTASI_AGX_HANDOFF_ROLE_COUNT] = {
        expect->hwdata_a_size,
        expect->hwdata_b_size,
        expect->globals_size,
    };
    const void *aperture[NTASI_AGX_HANDOFF_ROLE_COUNT];
    size_t map_size[NTASI_AGX_HANDOFF_ROLE_COUNT];
    struct ntasi_agx_handoff_stamp_v1 stamp[NTASI_AGX_HANDOFF_ROLE_COUNT];
    uint32_t claimed_crc[NTASI_AGX_HANDOFF_ROLE_COUNT];
    uint32_t role;
    int rc;

    if (hwdata_a == NULL || hwdata_b == NULL || globals == NULL)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_ARGUMENT;
    if (hwdata_a_map_size != expect->hwdata_a_map_size ||
        hwdata_b_map_size != expect->hwdata_b_map_size ||
        globals_map_size != expect->globals_map_size)
        return NTASI_AGX_INITDATA_HANDOFF_ERR_ARGUMENT;

    aperture[0] = hwdata_a;
    aperture[1] = hwdata_b;
    aperture[2] = globals;
    map_size[0] = hwdata_a_map_size;
    map_size[1] = hwdata_b_map_size;
    map_size[2] = globals_map_size;

    /*
     * Placeholder first, so the common, expected, harmless case keeps its own
     * distinct verdict instead of being reported as a stamp problem.
     */
    for (role = 0; role < NTASI_AGX_HANDOFF_ROLE_COUNT; role++) {
        if (!ntasi_agx_initdata_blob_has_data((const uint8_t *)aperture[role],
                                              payload_size[role]))
            return NTASI_AGX_INITDATA_HANDOFF_ERR_PLACEHOLDER;
    }

    for (role = 0; role < NTASI_AGX_HANDOFF_ROLE_COUNT; role++) {
        rc = ntasi_agx_handoff_stamp_read(aperture[role], map_size[role],
                                          payload_size[role], role,
                                          &stamp[role]);
        if (rc != NTASI_AGX_INITDATA_HANDOFF_OK)
            return rc;
    }

    rc = ntasi_agx_handoff_stamp_identity(&stamp[0], expect);
    if (rc != NTASI_AGX_INITDATA_HANDOFF_OK)
        return rc;

    /*
     * One generation run, not three. Compare every byte except `role` and the
     * stamp's own CRC32 -- comparing the fields individually would silently
     * stop covering any field added later.
     */
    for (role = 1; role < NTASI_AGX_HANDOFF_ROLE_COUNT; role++) {
        struct ntasi_agx_handoff_stamp_v1 a = stamp[0];
        struct ntasi_agx_handoff_stamp_v1 b = stamp[role];

        a.role = 0u;
        b.role = 0u;
        a.stamp_crc32 = 0u;
        b.stamp_crc32 = 0u;
        if (memcmp(&a, &b, sizeof(a)) != 0)
            return NTASI_AGX_INITDATA_HANDOFF_ERR_INCOHERENT;
    }

    claimed_crc[0] = stamp[0].hwdata_a_crc32;
    claimed_crc[1] = stamp[0].hwdata_b_crc32;
    claimed_crc[2] = stamp[0].globals_crc32;
    for (role = 0; role < NTASI_AGX_HANDOFF_ROLE_COUNT; role++) {
        if (ntasi_agx_initdata_handoff_crc32(aperture[role],
                                             payload_size[role]) !=
            claimed_crc[role])
            return NTASI_AGX_INITDATA_HANDOFF_ERR_CONTENT;
    }

    if (stamp_out != NULL)
        *stamp_out = stamp[0];
    return NTASI_AGX_INITDATA_HANDOFF_OK;
}

static const struct ntasi_agx_handoff_expect ntasi_agx_handoff_expect_g14x = {
    NTASI_AGX_HANDOFF_BUILDER_G14X_V13_5,
    NTASI_AGX_HANDOFF_EXPECT_CHIP_ID,
    NTASI_AGX_HANDOFF_EXPECT_GPU_GEN,
    NTASI_AGX_HANDOFF_EXPECT_GPU_VARIANT,
    NTASI_AGX_HANDOFF_EXPECT_GPU_CORE,
    NTASI_AGX_HANDOFF_EXPECT_FW_MAJ,
    NTASI_AGX_HANDOFF_EXPECT_FW_MIN,
    NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE,
    NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE,
    NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE,
    NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_MAP_SIZE,
    NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_MAP_SIZE,
    NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE,
};

/* T6000/G13S, one die, firmware 13.5. The identity codes are m1n1's
 * GpuCore::G13S (aura/rust/src/gpu/hw/mod.rs: G13S = 12) and the ASCII 'S'
 * variant the same enum publishes. */
static const struct ntasi_agx_handoff_expect ntasi_agx_handoff_expect_g13 = {
    NTASI_AGX_HANDOFF_BUILDER_G13_V13_5,
    0x6000u,
    13u,
    0x53u,
    12u,
    13u,
    5u,
    NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_SIZE,
    NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_SIZE,
    NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE,
    NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_MAP_SIZE,
    NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_MAP_SIZE,
    NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_MAP_SIZE,
};

int ntasi_agx_initdata_g14x_v13_5_handoff_validate(
    const void *hwdata_a, size_t hwdata_a_map_size,
    const void *hwdata_b, size_t hwdata_b_map_size,
    const void *globals, size_t globals_map_size,
    struct ntasi_agx_handoff_stamp_v1 *stamp_out)
{
    return ntasi_agx_handoff_validate_expect(
        &ntasi_agx_handoff_expect_g14x,
        hwdata_a, hwdata_a_map_size, hwdata_b, hwdata_b_map_size,
        globals, globals_map_size, stamp_out);
}

int ntasi_agx_initdata_g13_v13_5_handoff_validate(
    const void *hwdata_a, size_t hwdata_a_map_size,
    const void *hwdata_b, size_t hwdata_b_map_size,
    const void *globals, size_t globals_map_size,
    struct ntasi_agx_handoff_stamp_v1 *stamp_out)
{
    return ntasi_agx_handoff_validate_expect(
        &ntasi_agx_handoff_expect_g13,
        hwdata_a, hwdata_a_map_size, hwdata_b, hwdata_b_map_size,
        globals, globals_map_size, stamp_out);
}

struct ntasi_agx_initdata_allocation_spec {
    enum ntasi_agx_initdata_allocation_role role;
    enum ntasi_agx_initdata_allocation_access access;
    size_t data_size;
};

static size_t ntasi_agx_initdata_align(size_t value, size_t alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

static size_t ntasi_agx_initdata_map_size(size_t data_size)
{
    return (data_size + 0x3fffu) & ~(size_t)0x3fffu;
}

int ntasi_agx_initdata_g14x_v13_5_pending_submissions(
    void *globals, size_t globals_size, uint32_t **pending_submissions)
{
    uintptr_t address;

    if (globals == NULL || pending_submissions == NULL)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT;
    if (globals_size != NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE ||
        NTASI_AGX_INITDATA_G14X_V13_5_PENDING_SUBMISSIONS_OFFSET >
            globals_size - sizeof(uint32_t))
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE;
    address = (uintptr_t)globals +
              NTASI_AGX_INITDATA_G14X_V13_5_PENDING_SUBMISSIONS_OFFSET;
    if ((address & (sizeof(uint32_t) - 1u)) != 0)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS;
    *pending_submissions = (uint32_t *)address;
    return NTASI_AGX_INITDATA_G14X_V13_5_OK;
}

int ntasi_agx_initdata_g14x_v13_5_plan_make(
    struct ntasi_agx_initdata_g14x_v13_5_plan *plan)
{
    static const struct ntasi_agx_initdata_allocation_spec specs[] = {
        {NTASI_AGX_INITDATA_ALLOC_ROOT,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         sizeof(struct ntasi_agx_initdata_root_verstamped)},
        {NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         sizeof(struct ntasi_agx_initdata_region_b_g14x)},
        {NTASI_AGX_INITDATA_ALLOC_GLOBALS,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_HWDATA_A,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_HWDATA_B,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_STATS_VTX,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G14X_V13_5_STATS_VTX_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_STATS_FRAG,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G14X_V13_5_STATS_FRAG_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_STATS_COMP,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G14X_V13_5_STATS_COMP_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_UNKPTR_190,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW, 0x80u},
        {NTASI_AGX_INITDATA_ALLOC_UNKPTR_198,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW, 0xc0u},
        {NTASI_AGX_INITDATA_ALLOC_UNKPTR_1B8,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW, 0x1000u},
        {NTASI_AGX_INITDATA_ALLOC_FW_STATUS,
         NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW,
         sizeof(struct ntasi_agx_initdata_fw_status)},
        {NTASI_AGX_INITDATA_ALLOC_REGION_A,
         NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RO,
         NTASI_AGX_INITDATA_REGIONA_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_BUFFER_MGR,
         NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL, 0x4000u},
        {NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED,
         NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW,
         NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_SIZE},
    };
    uint64_t private_cursor = NTASI_AGX_INITDATA_IOVA_PRIVATE_START;
    uint64_t shared_cursor = NTASI_AGX_INITDATA_IOVA_SHARED_START;
    uint64_t shared_ro_cursor = NTASI_AGX_INITDATA_IOVA_SHARED_RO_START;

    if (plan == NULL)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT;
    if (sizeof(specs) / sizeof(specs[0]) != NTASI_AGX_INITDATA_ALLOC_COUNT)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE;
    memset(plan, 0, sizeof(*plan));

    for (size_t i = 0; i < sizeof(specs) / sizeof(specs[0]); i++) {
        const struct ntasi_agx_initdata_allocation_spec *spec = &specs[i];
        struct ntasi_agx_initdata_allocation *allocation =
            &plan->allocations[i];
        uint64_t *cursor = NULL;
        uint64_t range_end = 0;

        if ((size_t)spec->role != i || spec->data_size == 0)
            return NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE;
        allocation->role = spec->role;
        allocation->access = spec->access;
        allocation->data_size = spec->data_size;
        allocation->map_size = ntasi_agx_initdata_map_size(spec->data_size);
        if (allocation->map_size == 0)
            return NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE;

        switch (spec->access) {
        case NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW:
            cursor = &private_cursor;
            range_end = NTASI_AGX_INITDATA_IOVA_PRIVATE_END;
            break;
        case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW:
            cursor = &shared_cursor;
            range_end = NTASI_AGX_INITDATA_IOVA_SHARED_END;
            break;
        case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RO:
            cursor = &shared_ro_cursor;
            range_end = NTASI_AGX_INITDATA_IOVA_SHARED_RO_END;
            break;
        case NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL:
            allocation->dva = NTASI_AGX_INITDATA_BUFFER_MGR_LOW;
            allocation->secondary_dva = NTASI_AGX_INITDATA_BUFFER_MGR_HIGH;
            continue;
        default:
            return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT;
        }
        if (*cursor > range_end || allocation->map_size > range_end - *cursor)
            return NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE;
        allocation->dva = *cursor;
        *cursor += allocation->map_size;
    }
    return NTASI_AGX_INITDATA_G14X_V13_5_OK;
}

int ntasi_agx_initdata_g14x_v13_5_channel_layout_make(
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout *layout)
{
    /*
     * Per-channel firmware message size, G14X/V13.5 branch of m1n1's
     * channels.py table: RunCmdQueue/DeviceControl 0x30 (the 0x40 variants are
     * gated G14-and-not-G14X), Event/KTrace 0x38, Stats 0x40 (V >= V13_0B4),
     * FWCtl 0x14. Index 14 (FWLog) is 0x38 here and that is NOT the 0xd8
     * FWLogMsg from channels.py: the 0xd8 x 0x100 x 6 log ring is a SEPARATE
     * allocation, NTASI_AGX_INITDATA_G14X_V13_5_FWLOG_PAYLOAD_SIZE (0x51000),
     * published to firmware as runtime_pointers->fwlog_ring2. Raising this
     * entry to 0xd8 double-counts that ring, breaks the shared-region size
     * assertion below, and the driver refuses to start.
     */
    static const uint32_t message_sizes[] = {
        0x30u, 0x30u, 0x30u, 0x30u, 0x30u, 0x30u,
        0x30u, 0x30u, 0x30u, 0x30u, 0x30u, 0x30u,
        0x30u, 0x38u, 0x38u, 0x38u, 0x40u, 0x14u,
    };
    static const uint32_t message_counts[] = {
        0x100u, 0x100u, 0x100u, 0x100u, 0x100u, 0x100u,
        0x100u, 0x100u, 0x100u, 0x100u, 0x100u, 0x100u,
        0x100u, 0x100u, 0x100u, 0x200u, 0x100u, 0x100u,
    };
    size_t private_cursor = 0;
    size_t shared_cursor = 0;

    if (layout == NULL)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT;
    if (sizeof(message_sizes) / sizeof(message_sizes[0]) !=
            NTASI_AGX_INITDATA_CHANNEL_TOTAL_COUNT ||
        sizeof(message_counts) / sizeof(message_counts[0]) !=
            NTASI_AGX_INITDATA_CHANNEL_TOTAL_COUNT)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE;
    memset(layout, 0, sizeof(*layout));

    for (size_t channel = 0;
         channel < NTASI_AGX_INITDATA_CHANNEL_TOTAL_COUNT; channel++) {
        struct ntasi_agx_initdata_channel_layout_entry *entry =
            &layout->channels[channel];

        entry->message_size = message_sizes[channel];
        entry->message_count = message_counts[channel];
        entry->subchannels =
            channel == NTASI_AGX_INITDATA_CHAN_FWLOG ? 6u : 1u;
        entry->state_size =
            channel == NTASI_AGX_INITDATA_CHAN_FWCTL ? 0x20u :
            0x30u * entry->subchannels;
        shared_cursor = ntasi_agx_initdata_align(
            shared_cursor, NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_ALIGN);
        entry->state_offset = shared_cursor;
        shared_cursor += entry->state_size;
        entry->ring_size = (size_t)entry->message_size *
                           (size_t)entry->message_count *
                           (size_t)entry->subchannels;
        entry->ring_access =
            channel <= NTASI_AGX_INITDATA_CHAN_DEVCTRL ?
                NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE :
                NTASI_AGX_INITDATA_CHANNEL_RING_SHARED;
    }

    for (size_t channel = 0;
         channel < NTASI_AGX_INITDATA_CHANNEL_TOTAL_COUNT; channel++) {
        struct ntasi_agx_initdata_channel_layout_entry *entry =
            &layout->channels[channel];
        size_t *cursor =
            entry->ring_access == NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ?
                &private_cursor : &shared_cursor;

        *cursor = ntasi_agx_initdata_align(
            *cursor, NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_ALIGN);
        entry->ring_offset = *cursor;
        *cursor += entry->ring_size;
    }

    shared_cursor = ntasi_agx_initdata_align(
        shared_cursor, NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_ALIGN);
    layout->fwlog_payload_offset = shared_cursor;
    layout->fwlog_payload_size =
        NTASI_AGX_INITDATA_G14X_V13_5_FWLOG_PAYLOAD_SIZE;
    shared_cursor += layout->fwlog_payload_size;
    layout->private_data_size = private_cursor;
    layout->private_map_size = ntasi_agx_initdata_map_size(private_cursor);
    layout->shared_data_size = shared_cursor;
    layout->shared_map_size = ntasi_agx_initdata_map_size(shared_cursor);

    if (layout->private_data_size !=
            NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_SIZE ||
        layout->private_map_size !=
            NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_MAP_SIZE ||
        layout->shared_data_size !=
            NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_SIZE ||
        layout->shared_map_size !=
            NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_MAP_SIZE)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_SIZE;
    return NTASI_AGX_INITDATA_G14X_V13_5_OK;
}

int ntasi_agx_initdata_g14x_v13_5_channels_publish(
    struct ntasi_agx_initdata_region_b_g14x *runtime_pointers,
    struct ntasi_agx_initdata_fw_status *fw_status,
    uint64_t private_dva, size_t private_size,
    uint64_t shared_dva, size_t shared_size)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    int rc;

    if (runtime_pointers == NULL || fw_status == NULL)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT;
    if (private_dva == 0 || shared_dva == 0 ||
        (private_dva & 0x3fffu) != 0 || (shared_dva & 0x3fffu) != 0 ||
        private_size != NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_SIZE ||
        shared_size != NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_SIZE ||
        private_dva > UINT64_MAX - private_size ||
        shared_dva > UINT64_MAX - shared_size)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS;
    rc = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return rc;

    for (size_t channel = 0; channel < NTASI_AGX_INITDATA_CHANNEL_COUNT;
         channel++) {
        const struct ntasi_agx_initdata_channel_layout_entry *entry =
            &layout.channels[channel];
        runtime_pointers->channels.chan[channel].state_addr =
            shared_dva + entry->state_offset;
        runtime_pointers->channels.chan[channel].ringbuffer_addr =
            (entry->ring_access == NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ?
                private_dva : shared_dva) + entry->ring_offset;
    }
    fw_status->fwctl_channel.state_addr = shared_dva +
        layout.channels[NTASI_AGX_INITDATA_CHAN_FWCTL].state_offset;
    fw_status->fwctl_channel.ringbuffer_addr = shared_dva +
        layout.channels[NTASI_AGX_INITDATA_CHAN_FWCTL].ring_offset;
    runtime_pointers->fwlog_ring2 =
        shared_dva + layout.fwlog_payload_offset;
    return NTASI_AGX_INITDATA_G14X_V13_5_OK;
}

int ntasi_agx_initdata_g14x_v13_5_plan_addresses(
    const struct ntasi_agx_initdata_g14x_v13_5_plan *plan,
    struct ntasi_agx_initdata_g14x_v13_5_addresses *addresses)
{
    struct ntasi_agx_initdata_g14x_v13_5_plan expected;
    int rc;

    if (plan == NULL || addresses == NULL)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT;
    rc = ntasi_agx_initdata_g14x_v13_5_plan_make(&expected);
    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return rc;
    for (size_t i = 0; i < NTASI_AGX_INITDATA_ALLOC_COUNT; i++) {
        const struct ntasi_agx_initdata_allocation *actual =
            &plan->allocations[i];
        const struct ntasi_agx_initdata_allocation *wanted =
            &expected.allocations[i];
        if (actual->role != wanted->role || actual->access != wanted->access ||
            actual->dva != wanted->dva ||
            actual->secondary_dva != wanted->secondary_dva ||
            actual->data_size != wanted->data_size ||
            actual->map_size != wanted->map_size)
            return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ADDRESS;
    }

    memset(addresses, 0, sizeof(*addresses));
    addresses->region_a =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_REGION_A].dva;
    addresses->runtime_pointers =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS].dva;
    addresses->globals =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS].dva;
    addresses->fw_status =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_FW_STATUS].dva;
    addresses->stats_vtx =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_STATS_VTX].dva;
    addresses->stats_frag =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_STATS_FRAG].dva;
    addresses->stats_comp =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_STATS_COMP].dva;
    addresses->hwdata_a =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_A].dva;
    addresses->unkptr_190 =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_UNKPTR_190].dva;
    addresses->unkptr_198 =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_UNKPTR_198].dva;
    addresses->hwdata_b =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_B].dva;
    addresses->unkptr_1b8 =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_UNKPTR_1B8].dva;
    addresses->buffer_mgr_ctl_gpu =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_BUFFER_MGR].dva;
    addresses->buffer_mgr_ctl_fw =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_BUFFER_MGR].secondary_dva;
    return NTASI_AGX_INITDATA_G14X_V13_5_OK;
}


int ntasi_agx_initdata_g13_v13_5_build(
    struct ntasi_agx_initdata_root_verstamped *root,
    struct ntasi_agx_initdata_region_b *runtime_pointers,
    const struct ntasi_agx_initdata_g13_v13_5_addresses *addresses)
{
    const uint64_t required[] = {
        addresses == NULL ? 0 : addresses->region_a,
        addresses == NULL ? 0 : addresses->runtime_pointers,
        addresses == NULL ? 0 : addresses->globals,
        addresses == NULL ? 0 : addresses->fw_status,
        addresses == NULL ? 0 : addresses->stats_vtx,
        addresses == NULL ? 0 : addresses->stats_frag,
        addresses == NULL ? 0 : addresses->stats_comp,
        addresses == NULL ? 0 : addresses->hwdata_a,
        addresses == NULL ? 0 : addresses->unkptr_190,
        addresses == NULL ? 0 : addresses->unkptr_198,
        addresses == NULL ? 0 : addresses->hwdata_b,
        addresses == NULL ? 0 : addresses->unkptr_1b8,
        addresses == NULL ? 0 : addresses->buffer_mgr_ctl_gpu,
        addresses == NULL ? 0 : addresses->buffer_mgr_ctl_fw,
    };

    if (root == NULL || runtime_pointers == NULL || addresses == NULL)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_ARGUMENT;
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
        if (!ntasi_agx_initdata_address_valid(required[i]))
            return NTASI_AGX_INITDATA_G13_V13_5_ERR_ADDRESS;
    }
    if (addresses->fwlog_buf != 0 &&
        !ntasi_agx_initdata_address_valid(addresses->fwlog_buf))
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_ADDRESS;

    memset(root, 0, sizeof(*root));
    memset(runtime_pointers, 0, sizeof(*runtime_pointers));

    root->ver_info[0] = 0x6ba0u;
    root->ver_info[1] = 0x1f28u;
    root->ver_info[2] = 0x0601u;
    root->ver_info[3] = 0x00b0u;
    root->regionA_addr = addresses->region_a;
    root->regionB_addr = addresses->runtime_pointers;
    root->regionC_addr = addresses->globals;
    root->fw_status_addr = addresses->fw_status;
    root->uat_page_size = 0x4000u;
    root->uat_page_bits = 14u;
    root->uat_num_levels = 3u;
    ntasi_agx_initdata_uat_level_info_make(
        &root->uat_level_info[0], 36u, 8u,
        NTASI_AGX_INITDATA_G13_V13_5_UAT_PHYS_MASK);
    ntasi_agx_initdata_uat_level_info_make(
        &root->uat_level_info[1], 25u, 2048u,
        NTASI_AGX_INITDATA_G13_V13_5_UAT_PHYS_MASK);
    ntasi_agx_initdata_uat_level_info_make(
        &root->uat_level_info[2], 14u, 2048u,
        NTASI_AGX_INITDATA_G13_V13_5_UAT_PHYS_MASK);
    root->host_mapped_fw_allocations = 1u;

    runtime_pointers->stats_ta_addr = addresses->stats_vtx;
    runtime_pointers->stats_3d_addr = addresses->stats_frag;
    runtime_pointers->stats_cp_addr = addresses->stats_comp;
    runtime_pointers->hwdata_a_addr = addresses->hwdata_a;
    runtime_pointers->fault_info_addr = addresses->unkptr_190;
    runtime_pointers->unkptr_198 = addresses->unkptr_198;
    runtime_pointers->hwdata_b_addr = addresses->hwdata_b;
    runtime_pointers->hwdata_b_addr2 = addresses->hwdata_b;
    runtime_pointers->fwlog_ring2 = addresses->fwlog_buf;
    runtime_pointers->unkptr_1b8 = addresses->unkptr_1b8;
    runtime_pointers->unkptr_1c0 =
        addresses->hwdata_a + NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C0_OFFSET;
    runtime_pointers->unkptr_1c8 =
        addresses->hwdata_a + NTASI_AGX_INITDATA_G13_V13_5_UNKPTR_1C8_OFFSET;
    runtime_pointers->buffer_mgr_ctl_gpu_addr = addresses->buffer_mgr_ctl_gpu;
    runtime_pointers->buffer_mgr_ctl_addr = addresses->buffer_mgr_ctl_fw;
    runtime_pointers->unk_6b38 = 0xffu;
    return NTASI_AGX_INITDATA_G13_V13_5_OK;
}

int ntasi_agx_initdata_g13_v13_5_pending_submissions(
    void *globals, size_t globals_size, uint32_t **pending_submissions)
{
    uintptr_t address;

    if (globals == NULL || pending_submissions == NULL)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_ARGUMENT;
    if (globals_size != NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE ||
        NTASI_AGX_INITDATA_G13_V13_5_PENDING_SUBMISSIONS_OFFSET >
            globals_size - sizeof(uint32_t))
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_SIZE;
    address = (uintptr_t)globals +
              NTASI_AGX_INITDATA_G13_V13_5_PENDING_SUBMISSIONS_OFFSET;
    if ((address & (sizeof(uint32_t) - 1u)) != 0)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_ADDRESS;
    *pending_submissions = (uint32_t *)address;
    return NTASI_AGX_INITDATA_G13_V13_5_OK;
}

int ntasi_agx_initdata_g13_v13_5_stats_frag_init(void *buffer,
                                                 size_t buffer_size)
{
    const int32_t minus_one = -1;

    if (buffer == NULL)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_ARGUMENT;
    if (buffer_size < NTASI_AGX_INITDATA_G13_V13_5_STATS_FRAG_SIZE)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_SIZE;
    memset(buffer, 0, NTASI_AGX_INITDATA_G13_V13_5_STATS_FRAG_SIZE);
    memcpy((uint8_t *)buffer +
               NTASI_AGX_INITDATA_G13_V13_5_FRAG_CUR_STAMP_OFFSET,
           &minus_one, sizeof(minus_one));
    memcpy((uint8_t *)buffer +
               NTASI_AGX_INITDATA_G13_V13_5_FRAG_UNK_ID_OFFSET,
           &minus_one, sizeof(minus_one));
    return NTASI_AGX_INITDATA_G13_V13_5_OK;
}

int ntasi_agx_initdata_g13_v13_5_work_stats_addresses(
    const struct ntasi_agx_initdata_g13_v13_5_addresses *addresses,
    uint64_t work_stats[3])
{
    uint64_t next[3];

    if (addresses == NULL || work_stats == NULL ||
        addresses->stats_vtx == 0u || addresses->stats_frag == 0u ||
        addresses->stats_comp == 0u ||
        (addresses->stats_vtx & 7u) != 0u ||
        (addresses->stats_frag & 7u) != 0u ||
        (addresses->stats_comp & 7u) != 0u ||
        addresses->stats_vtx >
            UINT64_MAX -
                NTASI_AGX_INITDATA_G13_V13_5_WORK_STATS_VTX_OFFSET ||
        addresses->stats_frag >
            UINT64_MAX -
                NTASI_AGX_INITDATA_G13_V13_5_WORK_STATS_FRAG_OFFSET)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_ADDRESS;

    next[0] = addresses->stats_vtx +
        NTASI_AGX_INITDATA_G13_V13_5_WORK_STATS_VTX_OFFSET;
    next[1] = addresses->stats_frag +
        NTASI_AGX_INITDATA_G13_V13_5_WORK_STATS_FRAG_OFFSET;
    next[2] = addresses->stats_comp +
        NTASI_AGX_INITDATA_G13_V13_5_WORK_STATS_COMP_OFFSET;
    memcpy(work_stats, next, sizeof(next));
    return NTASI_AGX_INITDATA_G13_V13_5_OK;
}

int ntasi_agx_initdata_g13_v13_5_calibration_sizes_validate(
    size_t hwdata_a_size, size_t hwdata_b_size, size_t globals_size)
{
    if (hwdata_a_size != NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_SIZE ||
        hwdata_b_size != NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_SIZE ||
        globals_size != NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_SIZE;
    return NTASI_AGX_INITDATA_G13_V13_5_OK;
}

int ntasi_agx_initdata_g13_v13_5_calibration_blobs_validate(
    const void *hwdata_a, size_t hwdata_a_size,
    const void *hwdata_b, size_t hwdata_b_size,
    const void *globals, size_t globals_size)
{
    int rc = ntasi_agx_initdata_g13_v13_5_calibration_sizes_validate(
        hwdata_a_size, hwdata_b_size, globals_size);

    if (rc != NTASI_AGX_INITDATA_G13_V13_5_OK)
        return rc;
    if (hwdata_a == NULL || hwdata_b == NULL || globals == NULL)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_ARGUMENT;
    if (!ntasi_agx_initdata_blob_has_data((const uint8_t *)hwdata_a,
                                          hwdata_a_size) ||
        !ntasi_agx_initdata_blob_has_data((const uint8_t *)hwdata_b,
                                          hwdata_b_size) ||
        !ntasi_agx_initdata_blob_has_data((const uint8_t *)globals,
                                          globals_size))
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_SIZE;
    return NTASI_AGX_INITDATA_G13_V13_5_OK;
}

int ntasi_agx_initdata_g13_v13_5_channel_layout_make(
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout *layout)
{
    return ntasi_agx_initdata_g14x_v13_5_channel_layout_make(layout);
}

int ntasi_agx_initdata_g13_v13_5_channels_publish(
    struct ntasi_agx_initdata_region_b *runtime_pointers,
    struct ntasi_agx_initdata_fw_status *fw_status,
    uint64_t private_dva, size_t private_size,
    uint64_t shared_dva, size_t shared_size)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    int rc;

    if (runtime_pointers == NULL || fw_status == NULL)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_ARGUMENT;
    if (private_dva == 0 || shared_dva == 0 ||
        (private_dva & 0x3fffu) != 0 || (shared_dva & 0x3fffu) != 0 ||
        private_size != NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_SIZE ||
        shared_size != NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_SIZE ||
        private_dva > UINT64_MAX - private_size ||
        shared_dva > UINT64_MAX - shared_size)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_ADDRESS;
    rc = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return rc;

    for (size_t channel = 0; channel < NTASI_AGX_INITDATA_CHANNEL_COUNT;
         channel++) {
        const struct ntasi_agx_initdata_channel_layout_entry *entry =
            &layout.channels[channel];
        runtime_pointers->channels.chan[channel].state_addr =
            shared_dva + entry->state_offset;
        runtime_pointers->channels.chan[channel].ringbuffer_addr =
            (entry->ring_access == NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ?
                private_dva : shared_dva) + entry->ring_offset;
    }
    fw_status->fwctl_channel.state_addr = shared_dva +
        layout.channels[NTASI_AGX_INITDATA_CHAN_FWCTL].state_offset;
    fw_status->fwctl_channel.ringbuffer_addr = shared_dva +
        layout.channels[NTASI_AGX_INITDATA_CHAN_FWCTL].ring_offset;
    runtime_pointers->fwlog_ring2 =
        shared_dva + layout.fwlog_payload_offset;
    return NTASI_AGX_INITDATA_G13_V13_5_OK;
}

int ntasi_agx_initdata_g13_v13_5_plan_make(
    struct ntasi_agx_initdata_g14x_v13_5_plan *plan)
{
    static const struct ntasi_agx_initdata_allocation_spec specs[] = {
        {NTASI_AGX_INITDATA_ALLOC_ROOT,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         sizeof(struct ntasi_agx_initdata_root_verstamped)},
        {NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         sizeof(struct ntasi_agx_initdata_region_b)},
        {NTASI_AGX_INITDATA_ALLOC_GLOBALS,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_HWDATA_A,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_HWDATA_B,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_STATS_VTX,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G13_V13_5_STATS_VTX_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_STATS_FRAG,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G13_V13_5_STATS_FRAG_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_STATS_COMP,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G13_V13_5_STATS_COMP_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_UNKPTR_190,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW, 0x80u},
        {NTASI_AGX_INITDATA_ALLOC_UNKPTR_198,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW, 0xc0u},
        {NTASI_AGX_INITDATA_ALLOC_UNKPTR_1B8,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW, 0x1000u},
        {NTASI_AGX_INITDATA_ALLOC_FW_STATUS,
         NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW,
         sizeof(struct ntasi_agx_initdata_fw_status)},
        {NTASI_AGX_INITDATA_ALLOC_REGION_A,
         NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RO,
         NTASI_AGX_INITDATA_REGIONA_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_BUFFER_MGR,
         NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL, 0x4000u},
        {NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE,
         NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW,
         NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_PRIVATE_SIZE},
        {NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED,
         NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW,
         NTASI_AGX_INITDATA_G14X_V13_5_CHANNEL_SHARED_SIZE},
    };
    uint64_t private_cursor = NTASI_AGX_INITDATA_IOVA_PRIVATE_START;
    uint64_t shared_cursor = NTASI_AGX_INITDATA_IOVA_SHARED_START;
    uint64_t shared_ro_cursor = NTASI_AGX_INITDATA_IOVA_SHARED_RO_START;

    if (plan == NULL)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_ARGUMENT;
    if (sizeof(specs) / sizeof(specs[0]) != NTASI_AGX_INITDATA_ALLOC_COUNT)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_SIZE;
    memset(plan, 0, sizeof(*plan));

    for (size_t i = 0; i < sizeof(specs) / sizeof(specs[0]); i++) {
        const struct ntasi_agx_initdata_allocation_spec *spec = &specs[i];
        struct ntasi_agx_initdata_allocation *allocation =
            &plan->allocations[i];
        uint64_t *cursor = NULL;
        uint64_t range_end = 0;

        if ((size_t)spec->role != i || spec->data_size == 0)
            return NTASI_AGX_INITDATA_G13_V13_5_ERR_SIZE;
        allocation->role = spec->role;
        allocation->access = spec->access;
        allocation->data_size = spec->data_size;
        allocation->map_size = ntasi_agx_initdata_map_size(spec->data_size);
        if (allocation->map_size == 0)
            return NTASI_AGX_INITDATA_G13_V13_5_ERR_SIZE;

        switch (spec->access) {
        case NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW:
            cursor = &private_cursor;
            range_end = NTASI_AGX_INITDATA_IOVA_PRIVATE_END;
            break;
        case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW:
            cursor = &shared_cursor;
            range_end = NTASI_AGX_INITDATA_IOVA_SHARED_END;
            break;
        case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RO:
            cursor = &shared_ro_cursor;
            range_end = NTASI_AGX_INITDATA_IOVA_SHARED_RO_END;
            break;
        case NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL:
            allocation->dva = NTASI_AGX_INITDATA_BUFFER_MGR_LOW;
            allocation->secondary_dva = NTASI_AGX_INITDATA_BUFFER_MGR_HIGH;
            continue;
        default:
            return NTASI_AGX_INITDATA_G13_V13_5_ERR_ARGUMENT;
        }
        if (*cursor > range_end || allocation->map_size > range_end - *cursor)
            return NTASI_AGX_INITDATA_G13_V13_5_ERR_SIZE;
        allocation->dva = *cursor;
        *cursor += allocation->map_size;
    }
    return NTASI_AGX_INITDATA_G13_V13_5_OK;
}

int ntasi_agx_initdata_g13_v13_5_plan_addresses(
    const struct ntasi_agx_initdata_g14x_v13_5_plan *plan,
    struct ntasi_agx_initdata_g13_v13_5_addresses *addresses)
{
    struct ntasi_agx_initdata_g14x_v13_5_plan expected;
    int rc;

    if (plan == NULL || addresses == NULL)
        return NTASI_AGX_INITDATA_G13_V13_5_ERR_ARGUMENT;
    rc = ntasi_agx_initdata_g13_v13_5_plan_make(&expected);
    if (rc != NTASI_AGX_INITDATA_G13_V13_5_OK)
        return rc;
    for (size_t i = 0; i < NTASI_AGX_INITDATA_ALLOC_COUNT; i++) {
        const struct ntasi_agx_initdata_allocation *actual =
            &plan->allocations[i];
        const struct ntasi_agx_initdata_allocation *wanted =
            &expected.allocations[i];
        if (actual->role != wanted->role || actual->access != wanted->access ||
            actual->dva != wanted->dva ||
            actual->secondary_dva != wanted->secondary_dva ||
            actual->data_size != wanted->data_size ||
            actual->map_size != wanted->map_size)
            return NTASI_AGX_INITDATA_G13_V13_5_ERR_ADDRESS;
    }

    memset(addresses, 0, sizeof(*addresses));
    addresses->region_a =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_REGION_A].dva;
    addresses->runtime_pointers =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS].dva;
    addresses->globals =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS].dva;
    addresses->fw_status =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_FW_STATUS].dva;
    addresses->stats_vtx =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_STATS_VTX].dva;
    addresses->stats_frag =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_STATS_FRAG].dva;
    addresses->stats_comp =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_STATS_COMP].dva;
    addresses->hwdata_a =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_A].dva;
    addresses->unkptr_190 =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_UNKPTR_190].dva;
    addresses->unkptr_198 =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_UNKPTR_198].dva;
    addresses->hwdata_b =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_B].dva;
    addresses->unkptr_1b8 =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_UNKPTR_1B8].dva;
    addresses->buffer_mgr_ctl_gpu =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_BUFFER_MGR].dva;
    addresses->buffer_mgr_ctl_fw =
        plan->allocations[NTASI_AGX_INITDATA_ALLOC_BUFFER_MGR].secondary_dva;
    return NTASI_AGX_INITDATA_G13_V13_5_OK;
}

int ntasi_agx_initdata_clear_pending_stamps(
    bool g13, void *globals, size_t globals_size)
{
    size_t expected_size = g13 ? NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE
                               : NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE;
    size_t offset = g13 ? NTASI_AGX_INITDATA_G13_V13_5_PENDING_STAMPS_OFFSET
                        : NTASI_AGX_INITDATA_G14X_V13_5_PENDING_STAMPS_OFFSET;

    if (globals == NULL || globals_size < expected_size)
        return NTASI_AGX_INITDATA_G14X_V13_5_ERR_ARGUMENT;
    memset((uint8_t *)globals + offset, 0,
           NTASI_AGX_INITDATA_PENDING_STAMPS_BYTES);
    return NTASI_AGX_INITDATA_G14X_V13_5_OK;
}
