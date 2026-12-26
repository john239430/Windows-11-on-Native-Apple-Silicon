/* SPDX-License-Identifier: MIT */
#include "ApplePmpProtocol.h"

#include <string.h>

/* PMPv2 EP 0x20 RPC opcodes */
#define OPC_GET_IOVA_TABLE 0x10u
#define OPC_MALLOC         0x12u
#define OPC_FREE           0x14u
#define OPC_SET_BUF        0x30u
#define OPC_REGISTER_IOREG 0x32u
#define OPC_SET_IOREG      0x34u
#define OPC_UPDATE_IOREG   0x36u
#define OPC_CONFIRM_IOREG  0x37u
#define OPC_ACK_MASK       0x01u
#define OPC_SHIFT          48u
#define MSG_IOVA_MASK      UINT64_C(0x0000FFFFFFFFFFFF)

/* PMPv2 EP 0x20 device-power command bits */
#define PWR_CMD_BIT        (UINT64_C(1) << 53)
#define PWR_CMD_SHIFT      44u
#define PWR_DEV_SHIFT      40u
#define PWR_EN_SHIFT       32u

/* PMPv1 (T8103) EP 0x20 opcodes */
#define V1_OPC_SHIFT       44u
#define V1_INIT_REQ        0x000u
#define V1_INIT_SHMEM      0x010u
#define V1_CAPS            0x020u
#define V1_CAPS_ACK        0x200u
#define V1_MAP             0x201u
#define V1_MAP_ACK         0x202u
#define V1_READY           0x203u
#define V1_EVENT           0x110u

#pragma pack(push, 1)
struct pmp_iova_table_entry {
    uint64_t host_addr;
    uint64_t pio_base;
    uint64_t size;
};
#pragma pack(pop)

static const struct apple_pmp_soc_profile g_soc_profiles[] = {
    /* M1 (T8103) - PMPv1 */
    { 0x8103u, "t8103", true,  32u, false, false, true,  false, true,  false, false, false, false, false, false, 0u, 0u, 0u, false, APPLE_PMP_AGX_NONE },
    /* M1 Pro / Max / Ultra (T6000 / T6001 / T6002) */
    { 0x6000u, "t6000", false, 36u, false, false, false, false, true,  true,  false, true,  true,  false, false, 3u, 2u, 0u, false, APPLE_PMP_AGX_T600X_PTD_VOTE },
    { 0x6001u, "t6001", false, 36u, false, false, false, false, true,  true,  false, true,  true,  false, false, 3u, 2u, 0u, false, APPLE_PMP_AGX_T600X_PTD_VOTE },
    { 0x6002u, "t6002", false, 36u, false, false, false, false, true,  true,  false, true,  true,  false, false, 3u, 2u, 0u, false, APPLE_PMP_AGX_T600X_PTD_VOTE },
    /* M2 (T8112) */
    { 0x8112u, "t8112", false, 36u, false, false, false, true,  true,  false, false, true,  false, false, false, 2u, 4u, 0u, false, APPLE_PMP_AGX_GENERIC_PTD },
    /* M2 Pro / Max / Ultra (T6020 / T6021 / T6022) */
    { 0x6020u, "t6020", false, 36u, false, false, false, false, true,  false, false, true,  true,  true,  false, 3u, 3u, 0u, false, APPLE_PMP_AGX_T602X_RTKIT_VOTE },
    { 0x6021u, "t6021", false, 36u, false, false, false, false, true,  false, false, true,  true,  true,  false, 3u, 3u, 0u, false, APPLE_PMP_AGX_T602X_RTKIT_VOTE },
    { 0x6022u, "t6022", false, 36u, false, false, false, false, true,  false, false, true,  true,  true,  false, 3u, 3u, 0u, false, APPLE_PMP_AGX_T602X_RTKIT_VOTE },
    /* M3 (T8122) */
    { 0x8122u, "t8122", false, 36u, false, false, false, false, true,  false, false, true,  false, false, true,  2u, 4u, 0u, false, APPLE_PMP_AGX_GENERIC_PTD },
    /* M3 Pro (T6030) */
    { 0x6030u, "t6030", false, 42u, false, false, true,  true,  false, false, false, true,  false, false, true,  2u, 4u, 2u, true,  APPLE_PMP_AGX_T6030_RTKIT_AND_PTD },
    /* M3 Max (T6031 / T6034) */
    { 0x6031u, "t6031", false, 42u, false, false, true,  true,  false, false, false, true,  true,  true,  true,  2u, 4u, 3u, false, APPLE_PMP_AGX_T6031_PTD_EDGE },
    { 0x6034u, "t6034", false, 42u, false, false, true,  true,  false, false, false, true,  true,  true,  true,  2u, 4u, 3u, false, APPLE_PMP_AGX_T6031_PTD_EDGE },
    /* M4 (T8132): dma_bits=36 matches Linux HW_CFG_T8132 (dma_mask: None) and
     * t8132.dtsi where pmp_dart omits apple,dma-range; apple_pmp_dart_init()
     * still auto-upgrades to 4-level if live ADT vm-base >= 64 GiB or iBoot
     * locked TCR.FOUR_LEVEL. */
    { 0x8132u, "t8132", false, 36u, false, true,  true,  true,  true,  false, true,  false, false, false, false, 0u, 0u, 2u, true,  APPLE_PMP_AGX_GENERIC_PTD },
    /* M4 Pro / Max (T6040 / T6041) */
    { 0x6040u, "t6040", false, 42u, true,  true,  false, false, true,  false, true,  false, false, false, false, 0u, 0u, 3u, false, APPLE_PMP_AGX_GENERIC_PTD },
    { 0x6041u, "t6041", false, 42u, true,  true,  false, false, true,  false, true,  false, false, false, false, 0u, 0u, 3u, false, APPLE_PMP_AGX_GENERIC_PTD },
    /* T8140 */
    { 0x8140u, "t8140", false, 42u, false, false, false, false, true,  false, false, false, false, false, false, 0u, 0u, 2u, false, APPLE_PMP_AGX_GENERIC_PTD },
    /* M5 (T8142) */
    { 0x8142u, "t8142", false, 42u, false, true,  false, false, true,  false, true,  false, false, false, false, 0u, 0u, 2u, true,  APPLE_PMP_AGX_GENERIC_PTD },
    /* M5 Pro / Max (T6050) */
    { 0x6050u, "t6050", false, 42u, false, false, false, false, true,  false, true,  false, false, false, false, 0u, 0u, 3u, false, APPLE_PMP_AGX_GENERIC_PTD },
    /* M6 (T8152) */
    { 0x8152u, "t8152", false, 42u, true,  true,  false, false, true,  false, true,  false, false, false, false, 0u, 0u, 2u, true,  APPLE_PMP_AGX_GENERIC_PTD },
};

static const struct apple_pmp_soc_profile g_generic_fallback = {
    0u, "generic-pmp-v2", false, 42u, false, true, false, false, true, false, true,
    false, false, false, false, 0u, 0u, 2u, true, APPLE_PMP_AGX_GENERIC_PTD
};

const struct apple_pmp_soc_profile *apple_pmp_lookup_profile(uint32_t chip_id)
{
    size_t i;

    for (i = 0; i < sizeof(g_soc_profiles) / sizeof(g_soc_profiles[0]); i++) {
        if (g_soc_profiles[i].chip_id == chip_id)
            return &g_soc_profiles[i];
    }
    return &g_generic_fallback;
}

void apple_pmp_protocol_init(struct apple_pmp_protocol *proto,
                             const struct apple_pmp_soc_profile *profile,
                             const AURA_PMP_HANDOFF_HEADER *handoff,
                             const void *handoff_blob,
                             struct apple_pmp_dart *dart,
                             struct ntasi_rtkit_runtime *rtkit)
{
    memset(proto, 0, sizeof(*proto));
    proto->profile = profile;
    proto->handoff = handoff;
    proto->handoff_blob = handoff_blob;
    proto->dart = dart;
    proto->rtkit = rtkit;
}

static uint32_t load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t load_le64(const uint8_t *p)
{
    return (uint64_t)load_le32(p) | ((uint64_t)load_le32(p + 4) << 32);
}

static int handle_v1_ep20(struct apple_pmp_protocol *proto, uint64_t msg)
{
    uint32_t opc = (uint32_t)(msg >> V1_OPC_SHIFT);
    uint64_t reply = 0;
    bool send = false;

    proto->rpc_count++;
    switch (opc) {
    case V1_INIT_REQ: {
        void *va = NULL;
        uint64_t dva = 0;
        uint32_t em_len = 0;
        const uint8_t *em_prop;

        if (proto->v1_shmem_va == NULL) {
            int rc = apple_pmp_dart_alloc_buffer(proto->dart, 0x10000u, &va, &dva);
            if (rc != APPLE_PMP_DART_OK) {
                proto->last_error = rc;
                return rc;
            }
            proto->v1_shmem_va = va;
            proto->v1_shmem_dva = dva;
            em_prop = AuraPmpFindProp(proto->handoff_blob, "energy-model-dram-configs", &em_len);
            if (em_prop != NULL && em_len > 0u && em_len <= 0x2000u)
                memcpy((uint8_t *)va + 0x2000u, em_prop, em_len);
            if (proto->dart->ops.barrier != NULL)
                proto->dart->ops.barrier(proto->dart->ops.ctx);
        }
        reply = ((uint64_t)V1_INIT_SHMEM << V1_OPC_SHIFT) |
                (proto->v1_shmem_dva & UINT64_C(0xFFFFFFFF));
        send = true;
        break;
    }
    case V1_CAPS:
        reply = ((uint64_t)V1_CAPS_ACK << V1_OPC_SHIFT) | UINT64_C(0x10003);
        send = true;
        break;
    case V1_MAP:
        reply = ((uint64_t)V1_MAP_ACK << V1_OPC_SHIFT) | UINT64_C(0x10000);
        send = true;
        break;
    case V1_READY:
        proto->v1_ready = true;
        return 0;
    case V1_EVENT:
        return 0;
    default:
        return 0;
    }

    if (send)
        return ntasi_rtkit_runtime_send_application(proto->rtkit, APPLE_PMP_APP_ENDPOINT, reply);
    return 0;
}

static int handle_get_iova_table(struct apple_pmp_protocol *proto, uint64_t *reply_out)
{
    uint32_t n;
    void *va = NULL;
    uint64_t dva = 0;
    struct pmp_iova_table_entry *table;
    uint64_t pio_base = APPLE_PMP_PIO_VM_BASE;
    uint32_t i;
    int rc;

    if (proto->iova_table_sent)
        return -1;
    proto->iova_table_sent = true;

    if (!proto->profile->use_pio_table || proto->handoff->PioRangeCount == 0u) {
        *reply_out = ((uint64_t)(OPC_GET_IOVA_TABLE | OPC_ACK_MASK) << OPC_SHIFT);
        return 0;
    }

    n = proto->handoff->PioRangeCount;
    if (n > APPLE_PMP_IOVA_TABLE_ENTRIES)
        n = APPLE_PMP_IOVA_TABLE_ENTRIES;

    rc = apple_pmp_dart_alloc_buffer(proto->dart,
                                     APPLE_PMP_IOVA_TABLE_ENTRIES * sizeof(*table),
                                     &va, &dva);
    if (rc != APPLE_PMP_DART_OK)
        return rc;
    table = (struct pmp_iova_table_entry *)va;

    for (i = 0; i < n; i++) {
        uint64_t phys = proto->handoff->PioRanges[i].PhysBase;
        uint64_t sz = proto->handoff->PioRanges[i].Size;
        uint64_t aligned_sz = (sz + APPLE_PMP_DART_PAGE_SIZE - 1u) &
                              ~(APPLE_PMP_DART_PAGE_SIZE - 1u);

        if (sz == 0u || sz > APPLE_PMP_PIO_STRIDE ||
            (phys & (APPLE_PMP_DART_PAGE_SIZE - 1u)) != 0u)
            continue;
        if (!proto->pio_mapped) {
            rc = apple_pmp_dart_map_pages(proto->dart, pio_base, phys, (size_t)aligned_sz, true);
            if (rc != APPLE_PMP_DART_OK) {
                for (uint32_t j = 0; j < i; j++) {
                    if (table[j].size != 0u) {
                        uint64_t usz = (table[j].size + APPLE_PMP_DART_PAGE_SIZE - 1u) &
                                       ~(APPLE_PMP_DART_PAGE_SIZE - 1u);
                        (void)apple_pmp_dart_unmap_pages(proto->dart, table[j].pio_base, (size_t)usz);
                    }
                }
                return rc;
            }
        }
        table[i].host_addr = phys;
        table[i].pio_base = pio_base;
        table[i].size = sz;
        pio_base += APPLE_PMP_PIO_STRIDE;
    }
    proto->pio_mapped = true;
    proto->iova_table_dva = dva;
    if (proto->dart->ops.barrier != NULL)
        proto->dart->ops.barrier(proto->dart->ops.ctx);

    *reply_out = ((uint64_t)(OPC_GET_IOVA_TABLE | OPC_ACK_MASK) << OPC_SHIFT) |
                 (dva & MSG_IOVA_MASK);
    return 0;
}

static int handle_malloc(struct apple_pmp_protocol *proto, uint64_t msg, uint64_t *reply_out)
{
    uint64_t size = msg & APPLE_PMP_MALLOC_SIZE_MAX;
    void *va = NULL;
    uint64_t dva = 0;
    int rc;

    if (size == 0u)
        size = 16u;
    if (size > APPLE_PMP_MALLOC_SIZE_MAX ||
        proto->pmp_malloc_live >= APPLE_PMP_MALLOC_LIVE_MAX ||
        proto->pmp_malloc_bytes + size > APPLE_PMP_MALLOC_TOTAL_MAX)
        return -12;

    rc = apple_pmp_dart_alloc_buffer(proto->dart, (size_t)size, &va, &dva);
    if (rc != APPLE_PMP_DART_OK)
        return rc;

    proto->pmp_malloc_live++;
    proto->pmp_malloc_bytes = proto->dart->live_bytes;
    *reply_out = ((uint64_t)(OPC_MALLOC | OPC_ACK_MASK) << OPC_SHIFT) |
                 (dva & MSG_IOVA_MASK);
    return 0;
}

static int handle_free(struct apple_pmp_protocol *proto, uint64_t msg, uint64_t *reply_out)
{
    uint64_t dva = msg & MSG_IOVA_MASK;
    size_t sz = 0;
    void *va = apple_pmp_dart_lookup(proto->dart, dva, &sz);

    if (va == NULL)
        return -5;
    if (apple_pmp_dart_free_buffer(proto->dart, dva) != APPLE_PMP_DART_OK)
        return -5;
    if (proto->pmp_malloc_live > 0u)
        proto->pmp_malloc_live--;
    proto->pmp_malloc_bytes = proto->dart->live_bytes;

    *reply_out = ((uint64_t)(OPC_FREE | OPC_ACK_MASK) << OPC_SHIFT);
    return 0;
}

static int handle_set_buf(struct apple_pmp_protocol *proto, uint64_t msg, uint64_t *reply_out)
{
    uint64_t dva = msg & MSG_IOVA_MASK;
    size_t sz = 0;
    const uint8_t *buf;

    if (proto->has_value_buf)
        return -5;
    buf = (const uint8_t *)apple_pmp_dart_lookup(proto->dart, dva, &sz);
    if (buf == NULL || sz < 8u)
        return -5;

    proto->value_buf_dva = load_le64(buf);
    proto->has_value_buf = true;
    *reply_out = ((uint64_t)(OPC_SET_BUF | OPC_ACK_MASK) << OPC_SHIFT);
    return 0;
}

static int handle_register_ioreg(struct apple_pmp_protocol *proto, uint64_t msg, uint64_t *reply_out)
{
    uint64_t dva = msg & MSG_IOVA_MASK;
    size_t buf_sz = 0;
    const uint8_t *desc;
    char name[49];
    uint32_t size;
    uint32_t fw_id = 0xFFFFFFFFu;
    uint32_t ack_idx;

    desc = (const uint8_t *)apple_pmp_dart_lookup(proto->dart, dva, &buf_sz);
    if (desc == NULL || buf_sz < 0x44u)
        return -5;

    memcpy(name, desc, 48u);
    name[48] = '\0';
    size = load_le32(desc + 0x40u);
    if (buf_sz >= 0x4Cu)
        fw_id = load_le32(desc + 0x48u);

    if (size == 0u && name[0] != '\0' && proto->has_value_buf) {
        uint32_t prop_len = 0;
        const uint8_t *prop = AuraPmpFindProp(proto->handoff_blob, name, &prop_len);
        size_t val_cap = 0;
        void *val_va = apple_pmp_dart_lookup(proto->dart, proto->value_buf_dva, &val_cap);

        if (prop != NULL && prop_len > 0u && val_va != NULL && prop_len <= val_cap) {
            memcpy(val_va, prop, prop_len);
            if (proto->dart->ops.barrier != NULL)
                proto->dart->ops.barrier(proto->dart->ops.ctx);
            size = prop_len;
            proto->ioreg_matched_prop++;
        } else {
            if (prop != NULL && prop_len > val_cap)
                proto->ioreg_oversized_count++;
            if (proto->ioreg_miss_count < 8u) {
                memcpy(proto->ioreg_misses[proto->ioreg_miss_count], name, 49u);
            }
            proto->ioreg_miss_count++;
        }
    }

    proto->ioreg_total_seen++;
    if (proto->ioreg_count < APPLE_PMP_MAX_IOREG_ENTRIES) {
        proto->ioregs[proto->ioreg_count].fw_id = fw_id;
        proto->ioregs[proto->ioreg_count].len = size;
        proto->ioreg_count++;
    } else {
        proto->ioreg_overflow++;
    }

    ack_idx = proto->profile->register_ack_index ? proto->ioreg_total_seen : 0u;
    *reply_out = ((uint64_t)(OPC_REGISTER_IOREG | OPC_ACK_MASK) << OPC_SHIFT) |
                 ((uint64_t)(ack_idx & 0xFFFFu) << 32) |
                 (uint64_t)size;
    return 0;
}

static int handle_set_ioreg(struct apple_pmp_protocol *proto, uint64_t msg, uint64_t *reply_out)
{
    uint32_t idx = (uint32_t)(msg & 0xFFFFu);
    uint32_t len = (idx < proto->ioreg_count) ? proto->ioregs[idx].len : 0u;

    *reply_out = ((uint64_t)(OPC_SET_IOREG | OPC_ACK_MASK) << OPC_SHIFT) | (uint64_t)len;
    return 0;
}

static int handle_update_ioreg(struct apple_pmp_protocol *proto, uint64_t msg, uint64_t *reply_out)
{
    uint32_t fw_id = (uint32_t)(msg & 0xFFFFu);
    uint32_t val = 0u;

    proto->update_ioreg_count++;
    if (proto->profile->confirm_ioreg_len) {
        uint32_t i;
        for (i = 0; i < proto->ioreg_count; i++) {
            if (proto->ioregs[i].fw_id == fw_id) {
                val = proto->ioregs[i].len;
                break;
            }
        }
    }
    if (val != 0u)
        proto->update_ioreg_nonzero++;

    *reply_out = ((uint64_t)OPC_CONFIRM_IOREG << OPC_SHIFT) | (uint64_t)val;
    return 0;
}

int apple_pmp_protocol_handle_ep20(struct apple_pmp_protocol *proto, uint64_t msg)
{
    uint8_t opc;
    uint64_t reply = 0;
    int rc = 0;

    if (proto == NULL)
        return -1;
    if (proto->profile->pmp_v1)
        return handle_v1_ep20(proto, msg);

    /* Check for serialized device-power command reply: bit 53 set, cmd in {0x0f, 0x10}. */
    if ((msg & PWR_CMD_BIT) != 0u) {
        uint8_t rcmd = (uint8_t)((msg >> PWR_CMD_SHIFT) & 0xFFu);
        if (rcmd == 0x0Fu || rcmd == 0x10u) {
            uint64_t expected = PWR_CMD_BIT | ((uint64_t)proto->pwr_cmd_expect << PWR_CMD_SHIFT);
            if (!proto->pwr_cmd_in_flight || msg != expected) {
                proto->pwr_cmd_failed = true;
                proto->last_error = -5;
                return -5;
            }
            proto->pwr_cmd_got_reply = true;
            return 0;
        }
    }

    opc = (uint8_t)((msg >> OPC_SHIFT) & 0xFFu);
    proto->rpc_count++;
    switch (opc) {
    case OPC_GET_IOVA_TABLE:
        rc = handle_get_iova_table(proto, &reply);
        break;
    case OPC_MALLOC:
        rc = handle_malloc(proto, msg, &reply);
        break;
    case OPC_FREE:
        rc = handle_free(proto, msg, &reply);
        break;
    case OPC_SET_BUF:
        rc = handle_set_buf(proto, msg, &reply);
        break;
    case OPC_REGISTER_IOREG:
        rc = handle_register_ioreg(proto, msg, &reply);
        break;
    case OPC_SET_IOREG:
        rc = handle_set_ioreg(proto, msg, &reply);
        break;
    case OPC_UPDATE_IOREG:
        rc = handle_update_ioreg(proto, msg, &reply);
        break;
    default:
        /* Ignore unrecognized non-fatal event messages on EP 0x20. */
        return 0;
    }

    if (rc != 0) {
        proto->last_error = rc;
        return rc;
    }
    return ntasi_rtkit_runtime_send_application(proto->rtkit, APPLE_PMP_APP_ENDPOINT, reply);
}

int apple_pmp_protocol_set_device_power(struct apple_pmp_protocol *proto,
                                        uint8_t cmd,
                                        uint8_t dev_id,
                                        bool enable,
                                        uint32_t max_polls,
                                        void (*delay_us)(void *ctx, uint32_t us),
                                        void *delay_ctx)
{
    uint64_t req;
    uint32_t i;
    int rc;

    if (proto == NULL || proto->rtkit == NULL || proto->profile->pmp_v1)
        return -1;
    if (proto->pwr_cmd_failed || proto->pwr_cmd_in_flight)
        return -5;
    if ((cmd != 0x0Eu && cmd != 0x0Fu) || dev_id > 15u)
        return -22;

    req = PWR_CMD_BIT |
          ((uint64_t)cmd << PWR_CMD_SHIFT) |
          ((uint64_t)dev_id << PWR_DEV_SHIFT) |
          ((uint64_t)(enable ? 1u : 0u) << PWR_EN_SHIFT);

    proto->pwr_cmd_in_flight = true;
    proto->pwr_cmd_got_reply = false;
    proto->pwr_cmd_expect = (uint8_t)(cmd + 1u);

    rc = ntasi_rtkit_runtime_send_application(proto->rtkit, APPLE_PMP_APP_ENDPOINT, req);
    if (rc != 0) {
        proto->pwr_cmd_in_flight = false;
        proto->pwr_cmd_failed = true;
        proto->last_error = rc;
        return rc;
    }

    for (i = 0; i < max_polls; i++) {
        struct ntasi_asc_message app_msg;
        int svc = ntasi_rtkit_runtime_service(proto->rtkit, &app_msg);

        if (svc == NTASI_RTKIT_RUNTIME_APP_MESSAGE &&
            app_msg.endpoint == APPLE_PMP_APP_ENDPOINT) {
            int hrc = apple_pmp_protocol_handle_ep20(proto, app_msg.payload);
            if (hrc != 0) {
                proto->pwr_cmd_in_flight = false;
                return hrc;
            }
            if (proto->pwr_cmd_got_reply) {
                proto->pwr_cmd_in_flight = false;
                return 0;
            }
            continue;
        }
        if (svc == NTASI_RTKIT_RUNTIME_OK)
            continue;
        if (svc < 0) {
            proto->pwr_cmd_in_flight = false;
            proto->pwr_cmd_failed = true;
            proto->last_error = svc;
            return svc;
        }
        if (delay_us != NULL)
            delay_us(delay_ctx, 100u);
    }

    proto->pwr_cmd_in_flight = false;
    proto->pwr_cmd_failed = true;
    proto->last_error = -110;
    return -110;
}
