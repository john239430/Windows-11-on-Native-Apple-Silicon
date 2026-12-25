/* SPDX-License-Identifier: MIT */
#include "ApplePmpReport.h"
#include "ApplePmpIoctl.h"

#include <string.h>

#define PTD_RANGE_REC_SIZE     32u
#define SOC_DEV_REC_SIZE       0x7Cu
#define SOC_DEV_NAME_OFF       0x74u
#define SOC_DEV_DVFS_OFF       0x2Cu
#define MCACHE_STREAM_REC_SIZE 44u
#define MCACHE_MODE_DYNAMIC    3u
#define MCACHE_MAX_QUOTA_REQ   0x0FFFu

/* 30 ms tick constants matching Linux pmp-floor-gov.h */
#define FLOOR_RAISE_TICKS     2u  /* 60 ms consecutive demand */
#define FLOOR_HOLD_TICKS     17u  /* ~510 ms hold after idle */
#define FLOOR_COOLDOWN_TICKS  3u  /* ~90 ms min interval */
#define FLOOR_CONFIRM_TICKS  34u  /* ~1020 ms confirm deadline */

static uint32_t load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t load_le64(const uint8_t *p)
{
    return (uint64_t)load_le32(p) | ((uint64_t)load_le32(p + 4) << 32);
}

static bool ptd_r_valid(const struct apple_pmp_report *rep, uint32_t entry)
{
    return rep->has_ptd && (uint64_t)entry * 16u + 8u <= rep->ptd_update_off;
}

static bool ptd_w_valid(const struct apple_pmp_report *rep, uint32_t entry)
{
    return rep->has_ptd &&
           (uint64_t)rep->ptd_update_off + (uint64_t)entry * 8u + 8u <= rep->ptd_size;
}

static uint64_t ptd_read64(const struct apple_pmp_report *rep, uint32_t entry)
{
    if (!ptd_r_valid(rep, entry))
        return 0u;
    return rep->ops.read64(rep->ops.ctx, entry * 16u);
}

static uint32_t ptd_read32(const struct apple_pmp_report *rep, uint32_t entry)
{
    if (!ptd_r_valid(rep, entry))
        return 0u;
    return rep->ops.read32(rep->ops.ctx, entry * 16u);
}

static void ptd_write64(const struct apple_pmp_report *rep, uint32_t entry, uint64_t val)
{
    if (!ptd_w_valid(rep, entry))
        return;
    rep->ops.write64(rep->ops.ctx, rep->ptd_update_off + entry * 8u, val);
}

static uint64_t encode_floor_word5(uint8_t c21, uint8_t c22, uint8_t c23, uint8_t c24, uint8_t c25)
{
    return APPLE_PMP_FLOOR_VALID |
           ((uint64_t)(c21 & 0xFu) << 32) |
           ((uint64_t)(c22 & 0xFu) << 36) |
           ((uint64_t)(c23 & 0xFu) << 40) |
           ((uint64_t)(c24 & 0xFu) << 44) |
           ((uint64_t)(c25 & 0xFu) << 48);
}

static bool name_eq8(const uint8_t *rec_name, const char *lit)
{
    size_t n = strlen(lit);
    if (n > 8u)
        return false;
    if (memcmp(rec_name, lit, n) != 0)
        return false;
    for (size_t i = n; i < 8u; i++) {
        if (rec_name[i] != 0u)
            return false;
    }
    return true;
}

void apple_pmp_report_init(struct apple_pmp_report *rep,
                           const struct apple_pmp_ptd_ops *ops,
                           const struct apple_pmp_soc_profile *profile,
                           const AURA_PMP_HANDOFF_HEADER *handoff,
                           const void *handoff_blob)
{
    const uint8_t *prop;
    uint32_t prop_len = 0;

    memset(rep, 0, sizeof(*rep));
    rep->ops = *ops;
    rep->profile = profile;
    rep->pacc0_client_idx = -1;

    if ((handoff->Flags & AURA_PMP_FLAG_HAS_PTD) != 0u &&
        handoff->PtdBase != 0u && handoff->PtdSize >= 0x20000u) {
        rep->has_ptd = true;
        rep->ptd_size = (uint32_t)handoff->PtdSize;
        rep->ptd_update_off = handoff->PtdUpdateOffset ? handoff->PtdUpdateOffset : 0x10000u;
    }

    if (handoff_blob == NULL)
        return;

    /* 1. Parse iop-pmp*-nub/ptd-range dynamically across all M-series SoCs. */
    prop = AuraPmpFindProp(handoff_blob, "ptd-range", &prop_len);
    if (prop != NULL && prop_len >= PTD_RANGE_REC_SIZE) {
        uint32_t count = prop_len / PTD_RANGE_REC_SIZE;
        uint32_t i;
        for (i = 0; i < count; i++) {
            const uint8_t *r = prop + i * PTD_RANGE_REC_SIZE;
            uint32_t id   = load_le32(r + 0x00u);
            uint32_t base = load_le32(r + 0x04u);
            uint32_t cnt  = load_le32(r + 0x08u);
            char name[17];

            if (base > 0x10000u || cnt == 0u)
                continue;
            memcpy(name, r + 0x10u, 16u);
            name[16] = '\0';

            if (id == 2u || strcmp(name, "PMP-STATUS") == 0) {
                rep->has_status = true;
                rep->status_entry = base;
            } else if (id == 3u || strcmp(name, "DVFS-STATE") == 0) {
                rep->has_dvfs_state = true;
                rep->dvfs_state_base = base;
                rep->dvfs_state_count = cnt;
            } else if (id == 10u || strcmp(name, "SOC-DEV-PS-REQ") == 0) {
                rep->has_ps_req = true;
                rep->ps_req_base = base;
            } else if (id == 11u || strcmp(name, "SOC-DEV-PS-ACK") == 0) {
                rep->has_ps_ack = true;
                rep->ps_ack_base = base;
            } else if (id == 12u || strcmp(name, "SOC-DEV-DVFS") == 0) {
                rep->has_soc_dvfs = true;
                rep->soc_dvfs_base = base;
                rep->soc_dvfs_count = cnt;
            } else if (strcmp(name, "FAST-DIE-CE") == 0) {
                rep->has_fast_die = true;
                rep->fast_die_base = base;
                rep->fast_die_count = cnt;
            } else if (id == 33u || strcmp(name, "PMP-TO-GFX") == 0) {
                rep->has_pmp_to_gfx = true;
                rep->pmp_to_gfx_entry = base;
            } else if (id == 13u || strcmp(name, "SOC-DEV-BWR") == 0) {
                rep->has_soc_bwr = true;
                rep->soc_bwr_base = base;
                rep->soc_bwr_count = cnt;
            } else if (id == 15u || strcmp(name, "MC-DRV-TO-CTRL") == 0) {
                rep->has_mc_drv_to_ctrl = true;
                rep->mc_drv_base = base;
                rep->mc_drv_count = cnt;
            } else if (id == 18u || strcmp(name, "MC-CTRL-TO-DRV") == 0) {
                rep->has_mc_ctrl_to_drv = true;
                rep->mc_ctrl_base = base;
                rep->mc_ctrl_count = cnt;
            }
        }
    }

    /* Default PMP-STATUS is always entry 1 (+0x10) on PMPv2. */
    if (rep->has_ptd && !rep->has_status) {
        rep->has_status = true;
        rep->status_entry = 1u;
    }

    /* 2. Parse dvfs-domain (28 B/record) & soc-device-ps-group bitmask. */
    prop = AuraPmpFindProp(handoff_blob, "dvfs-domain", &prop_len);
    if (prop != NULL && prop_len >= 28u) {
        uint32_t dcnt = prop_len / 28u;
        uint32_t di;
        for (di = 0; di < dcnt; di++) {
            const uint8_t *dr = prop + di * 28u;
            uint32_t dom_id = load_le32(dr + 0x00u);
            uint32_t states = load_le32(dr + 0x04u);
            if (dom_id < APPLE_PMP_MAX_DVFS_DOMAINS && states > 0u) {
                rep->dvfs_domain_states[dom_id] = (uint8_t)(states > 32u ? 32u : states);
            }
            if (name_eq8(dr + 0x0Cu, "AFR") && states > 1u) {
                rep->afr_domain_id = dom_id;
                rep->afr_max_state = (uint8_t)((states - 1u) & 0xFu);
            }
        }
    }

    prop = AuraPmpFindProp(handoff_blob, "soc-device-ps-group", &prop_len);
    if (prop != NULL && prop_len == 8u)
        rep->ps_group_mask = load_le64(prop);

    /* 3. Parse soc-device (124 B/record): locate AGX and CPU floor clients. */
    prop = AuraPmpFindProp(handoff_blob, "soc-device", &prop_len);
    if (prop != NULL && prop_len >= SOC_DEV_REC_SIZE) {
        uint32_t count = prop_len / SOC_DEV_REC_SIZE;
        uint32_t dvfs_ord = 0u;
        uint32_t i;

        for (i = 0; i < count; i++) {
            const uint8_t *r = prop + i * SOC_DEV_REC_SIZE;
            uint32_t dev_id   = load_le32(r + 0x00u);
            uint32_t dvfs_sel = load_le32(r + SOC_DEV_DVFS_OFF);
            const uint8_t *nm = r + SOC_DEV_NAME_OFF;

            if (!rep->agx_found &&
                (name_eq8(nm, "AGX") || name_eq8(nm, "GFX_"))) {
                rep->agx_found = true;
                rep->agx_bit = i;
                rep->agx_id = dev_id;
                if (dvfs_sel != 0u && rep->has_soc_dvfs &&
                    dvfs_ord < rep->soc_dvfs_count) {
                    rep->agx_has_dvfs = true;
                    rep->agx_dvfs_entry = rep->soc_dvfs_base + dvfs_ord;
                    rep->agx_c21_domain = load_le32(r + 0x1Cu);
                    rep->agx_c22_domain = load_le32(r + 0x20u);
                }
            }
            if (!rep->disp_found &&
                (name_eq8(nm, "DISPINT") || name_eq8(nm, "DISP") || name_eq8(nm, "DISP0"))) {
                rep->disp_found = true;
                rep->disp_bit = i;
                if (dvfs_sel != 0u && rep->has_soc_dvfs &&
                    dvfs_ord < rep->soc_dvfs_count) {
                    uint32_t def_dom = load_le32(r + 0x18u);
                    rep->disp_has_dvfs = true;
                    rep->disp_dvfs_entry = rep->soc_dvfs_base + dvfs_ord;
                    rep->disp_def_domain = def_dom;
                    if (def_dom > 0u && def_dom < APPLE_PMP_MAX_DVFS_DOMAINS &&
                        rep->dvfs_domain_states[def_dom] > 1u) {
                        uint32_t max_lvl = (uint32_t)rep->dvfs_domain_states[def_dom] - 1u;
                        rep->disp_def_max = (uint8_t)(max_lvl > 0x1Fu ? 0x1Fu : max_lvl);
                    }
                }
            }
            if (rep->dispext_count < APPLE_PMP_MAX_DISPEXT &&
                (name_eq8(nm, "DISPEXT0") || name_eq8(nm, "DISPEXT1") ||
                 name_eq8(nm, "DISPEXT2") || name_eq8(nm, "DISPEXT3"))) {
                struct apple_pmp_dispext_dev *de = &rep->dispext[rep->dispext_count++];
                de->bit = i;
                if (dvfs_sel != 0u && rep->has_soc_dvfs &&
                    dvfs_ord < rep->soc_dvfs_count) {
                    uint32_t def_dom = load_le32(r + 0x18u);
                    de->has_dvfs = true;
                    de->dvfs_entry = rep->soc_dvfs_base + dvfs_ord;
                    de->def_domain = def_dom;
                    if (def_dom > 0u && def_dom < APPLE_PMP_MAX_DVFS_DOMAINS &&
                        rep->dvfs_domain_states[def_dom] > 1u) {
                        uint32_t max_lvl = (uint32_t)rep->dvfs_domain_states[def_dom] - 1u;
                        de->def_max = (uint8_t)(max_lvl > 0x1Fu ? 0x1Fu : max_lvl);
                    }
                }
            }
            if (!rep->ans_found && name_eq8(nm, "ANS")) {
                rep->ans_found = true;
                rep->ans_bit = i;
            }

            if (dvfs_sel != 0u) {
                bool is_cpu = name_eq8(nm, "EACC0") || name_eq8(nm, "EACC") ||
                              name_eq8(nm, "PACC0") || name_eq8(nm, "PACC1");
                if (is_cpu && rep->has_soc_dvfs &&
                    dvfs_ord < rep->soc_dvfs_count &&
                    rep->cpu_client_count < APPLE_PMP_MAX_CPU_CLIENTS) {
                    struct apple_pmp_cpu_client *c =
                        &rep->cpu_clients[rep->cpu_client_count];
                    memcpy(c->name, nm, 8u);
                    c->name[8] = '\0';
                    c->soc_dev_index = i;
                    c->dvfs_entry = rep->soc_dvfs_base + dvfs_ord;
                    if (name_eq8(nm, "PACC0"))
                        rep->pacc0_client_idx = (int32_t)rep->cpu_client_count;
                    rep->cpu_client_count++;
                }
                dvfs_ord++;
            }
        }
    }

    /* 4. Parse dynamic MCC/SLC memory-cache quota metadata (if present on this SoC). */
    prop = AuraPmpFindProp(handoff_blob, "mc_quota_req_ptd_count", &prop_len);
    if (prop != NULL && prop_len == 4u)
        rep->mc_quota_req_count = load_le32(prop);
    prop = AuraPmpFindProp(handoff_blob, "mc_quota_rsp_ptd_count", &prop_len);
    if (prop != NULL && prop_len == 4u)
        rep->mc_quota_rsp_count = load_le32(prop);
    prop = AuraPmpFindProp(handoff_blob, "mc_cmd_ptd_count", &prop_len);
    if (prop != NULL && prop_len == 4u)
        rep->mc_cmd_count = load_le32(prop);
    prop = AuraPmpFindProp(handoff_blob, "mc_cmd_ack_ptd_count", &prop_len);
    if (prop != NULL && prop_len == 4u)
        rep->mc_cmd_ack_count = load_le32(prop);

    prop = AuraPmpFindProp(handoff_blob, "mcache-stream", &prop_len);
    if (prop != NULL && prop_len >= MCACHE_STREAM_REC_SIZE &&
        (prop_len % MCACHE_STREAM_REC_SIZE) == 0u) {
        uint32_t count = prop_len / MCACHE_STREAM_REC_SIZE;
        uint32_t seen_mask = 0u;
        uint32_t i;
        for (i = 0; i < count; i++) {
            const uint8_t *r = prop + i * MCACHE_STREAM_REC_SIZE;
            uint32_t grp  = load_le32(r + 0x0Cu);
            uint32_t mode = load_le32(r + 0x18u);
            if (grp >= 32u)
                continue;
            /* Match PMP firmware first-occurrence deduplication per quota group. */
            if ((seen_mask & (1u << grp)) != 0u)
                continue;
            seen_mask |= (1u << grp);
            if (mode == MCACHE_MODE_DYNAMIC)
                rep->mc_dynamic_group_mask |= (1u << grp);
        }
    }

    if (rep->has_ptd && rep->has_mc_drv_to_ctrl && rep->has_mc_ctrl_to_drv &&
        rep->mc_quota_req_count > 0u && rep->mc_quota_req_count <= 8u &&
        rep->mc_cmd_count >= 1u &&
        rep->mc_quota_req_count + rep->mc_cmd_count <= rep->mc_drv_count &&
        rep->mc_quota_rsp_count <= 8u && rep->mc_cmd_ack_count >= 1u &&
        rep->mc_quota_rsp_count + rep->mc_cmd_ack_count <= rep->mc_ctrl_count &&
        rep->mc_dynamic_group_mask != 0u) {
        uint32_t max_groups = rep->mc_quota_req_count * 4u;
        if (max_groups < 32u)
            rep->mc_dynamic_group_mask &= (1u << max_groups) - 1u;
        if (rep->mc_dynamic_group_mask != 0u)
            rep->mc_supported = true;
    }

    /* 5. Configure floor governor if SoC profile supports it and all PTD pieces exist. */
    if (rep->has_ptd && rep->profile->floor_enable &&
        rep->has_soc_dvfs && rep->has_dvfs_state && rep->dvfs_state_count >= 1u &&
        rep->cpu_client_count >= 2u && rep->pacc0_client_idx >= 0 &&
        (rep->profile->floor_class21 != 0u || rep->profile->floor_class25 != 0u)) {
        rep->floor_supported = true;
        rep->floor_c21 = rep->profile->floor_class21;
        rep->floor_c25 = rep->profile->floor_class25;
        rep->floor_on_word = encode_floor_word5(rep->floor_c21, rep->floor_c22,
                                                rep->floor_c23, rep->floor_c24,
                                                rep->floor_c25);
        rep->floor_desired_word = APPLE_PMP_FLOOR_VALID;
    }
}

bool apple_pmp_report_is_ready(struct apple_pmp_report *rep)
{
    uint64_t status;

    if (rep == NULL || rep->crashed || !rep->has_ptd || !rep->has_status)
        return false;

    status = ptd_read64(rep, rep->status_entry);
    rep->last_status_word = status;
    if (rep->crashed)
        return false;

    if (rep->profile->running_any)
        return status != 0u;
    return status == UINT64_C(1);
}

void apple_pmp_report_mark_crashed(struct apple_pmp_report *rep)
{
    if (rep != NULL) {
        rep->crashed = true;
        rep->floor_faulted = true;
    }
}

void apple_pmp_report_sample_telemetry(struct apple_pmp_report *rep)
{
    if (rep == NULL || !rep->has_ptd)
        return;

    if (rep->has_status)
        rep->last_status_word = ptd_read64(rep, rep->status_entry);
    if (rep->has_dvfs_state) {
        uint32_t cnt = rep->dvfs_state_count;
        if (cnt > 4u)
            cnt = 4u;
        for (uint32_t i = 0; i < cnt; i++)
            rep->last_dvfs_state[i] = ptd_read64(rep, rep->dvfs_state_base + i);
        rep->last_dvfs_state0 = rep->last_dvfs_state[0];
    }
    if (rep->has_ps_req)
        rep->last_ps_req = ptd_read64(rep, rep->ps_req_base);
    if (rep->has_ps_ack)
        rep->last_ps_ack = ptd_read64(rep, rep->ps_ack_base);
    if (rep->has_fast_die && rep->profile->fast_die_lanes > 0u) {
        uint32_t n = rep->profile->fast_die_lanes;
        if (n > 3u)
            n = 3u;
        if (n > rep->fast_die_count)
            n = rep->fast_die_count;
        for (uint32_t i = 0; i < n; i++) {
            rep->last_fast_die[i] = rep->profile->fast_die_wide
                ? ptd_read64(rep, rep->fast_die_base + i)
                : (uint64_t)ptd_read32(rep, rep->fast_die_base + i);
        }
    }
    if (rep->has_pmp_to_gfx)
        rep->last_pmp_to_gfx = ptd_read64(rep, rep->pmp_to_gfx_entry);
    if (rep->has_soc_bwr) {
        uint32_t n = rep->soc_bwr_count < 4u ? rep->soc_bwr_count : 4u;
        for (uint32_t i = 0; i < n; i++)
            rep->last_soc_bwr[i] = ptd_read64(rep, rep->soc_bwr_base + i);
    }
    if (rep->mc_supported) {
        uint32_t ack_entry = rep->mc_ctrl_base + rep->mc_quota_rsp_count;
        uint32_t n = rep->mc_quota_rsp_count < 8u ? rep->mc_quota_rsp_count : 8u;
        rep->last_mc_cmd_ack = ptd_read64(rep, ack_entry);
        for (uint32_t i = 0; i < n; i++)
            rep->last_mc_granted[i] = ptd_read64(rep, rep->mc_ctrl_base + i);
    }
}

/* Single PTD PS-REQ bit set/clear + 50 ms PS-ACK poll + T6031 triple-verify. */
static int ptd_ps_step(struct apple_pmp_report *rep,
                       uint32_t bit_idx,
                       bool enable,
                       bool strict_t6031)
{
    uint64_t mask;
    uint64_t req;
    uint64_t ack = 0;
    uint32_t attempt;

    if (!rep->has_ps_req || !rep->has_ps_ack || bit_idx >= 64u)
        return -22;
    if (!apple_pmp_report_is_ready(rep))
        return -11; /* -EAGAIN */

    mask = UINT64_C(1) << bit_idx;
    req = ptd_read64(rep, rep->ps_req_base);
    if (enable)
        req |= mask;
    else
        req &= ~mask;
    ptd_write64(rep, rep->ps_req_base, req);

    for (attempt = 0; attempt < 500u; attempt++) {
        if (rep->crashed)
            return -5;
        ack = ptd_read64(rep, rep->ps_ack_base);
        if (((ack & mask) != 0u) == enable)
            break;
        if (rep->ops.delay_us != NULL)
            rep->ops.delay_us(rep->ops.ctx, 100u);
    }

    rep->last_ps_ack = ack;
    rep->last_ps_req = ptd_read64(rep, rep->ps_req_base);

    if (((ack & mask) != 0u) != enable)
        return -110; /* -ETIMEDOUT */

    if (strict_t6031) {
        uint64_t st = ptd_read64(rep, rep->status_entry);
        rep->last_status_word = st;
        if (rep->crashed || st != UINT64_C(1) ||
            (((rep->last_ps_ack & mask) != 0u) != enable) ||
            (((rep->last_ps_req & mask) != 0u) != enable))
            return -5;
    }
    return 0;
}

void apple_pmp_report_pre_seed_boot_devices(struct apple_pmp_report *rep)
{
    uint64_t claim = 0u;

    if (rep == NULL || rep->crashed || !rep->has_ptd)
        return;

    /*
     * Seed PTD SOC-DEV-PS-REQ and the boot display's default DVFS floor BEFORE
     * releasing the PMP ASC CPU. As soon as PMP finishes init RPCs it evaluates
     * every SOC-DEV slot and drops unrequested domains to VMIN; on multi-cluster
     * SoCs (e.g. T6031) dropping DISP_INT to VMIN while the iBoot/Aura display
     * is live permanently latches the GPU memory/fabric path to reduced QoS.
     */
    if (rep->has_ps_req) {
        uint32_t k;
        if (rep->disp_found && rep->disp_bit < 64u)
            claim |= (UINT64_C(1) << rep->disp_bit);
        for (k = 0u; k < rep->dispext_count; k++) {
            if (rep->dispext[k].bit < 64u)
                claim |= (UINT64_C(1) << rep->dispext[k].bit);
        }
        if (rep->ans_found && rep->ans_bit < 64u)
            claim |= (UINT64_C(1) << rep->ans_bit);
        if (rep->ps_group_mask != 0u)
            claim &= rep->ps_group_mask;
        if (claim != 0u) {
            uint64_t cur = ptd_read64(rep, rep->ps_req_base);
            ptd_write64(rep, rep->ps_req_base, cur | claim);
        }
    }

    if (rep->disp_has_dvfs && rep->disp_def_max > 0u) {
        uint64_t word = APPLE_PMP_FLOOR_VALID | (uint64_t)(rep->disp_def_max & 0x1Fu);
        ptd_write64(rep, rep->disp_dvfs_entry, word);
        rep->disp_dvfs_word = word;
    }
    {
        uint32_t k;
        for (k = 0u; k < rep->dispext_count; k++) {
            struct apple_pmp_dispext_dev *de = &rep->dispext[k];
            if (de->has_dvfs && de->def_max > 0u) {
                uint64_t word = APPLE_PMP_FLOOR_VALID | (uint64_t)(de->def_max & 0x1Fu);
                ptd_write64(rep, de->dvfs_entry, word);
                de->dvfs_word = word;
            }
        }
    }

    rep->boot_devs_preseeded = true;
}

void apple_pmp_report_claim_boot_devices(struct apple_pmp_report *rep)
{
    uint64_t claim = 0u;
    uint64_t ack;
    uint64_t missing;
    uint32_t i;

    if (rep == NULL || rep->crashed || rep->boot_devs_claimed ||
        !rep->has_ptd || !rep->has_ps_req || !rep->has_ps_ack)
        return;
    if (!apple_pmp_report_is_ready(rep))
        return;

    /*
     * Universally inform PMP that boot-active hardware handed off from iBoot/Aura
     * (internal display DISPINT/DISP and NVMe ANS) is powered ON, so PMP does not
     * drop SOC/AFR clocks thinking display and storage are powered off.
     */
    if (rep->disp_found && rep->disp_bit < 64u)
        claim |= (UINT64_C(1) << rep->disp_bit);
    for (i = 0u; i < rep->dispext_count; i++) {
        if (rep->dispext[i].bit < 64u)
            claim |= (UINT64_C(1) << rep->dispext[i].bit);
    }
    if (rep->ans_found && rep->ans_bit < 64u)
        claim |= (UINT64_C(1) << rep->ans_bit);
    if (rep->ps_group_mask != 0u)
        claim &= rep->ps_group_mask;

    if (claim != 0u) {
        ack = ptd_read64(rep, rep->ps_ack_base);
        missing = claim & ~ack;
        for (i = 0; i < 64u && missing != 0u; i++) {
            if ((missing & (UINT64_C(1) << i)) != 0u) {
                (void)ptd_ps_step(rep, i, true, false);
            }
        }
    }
    rep->boot_devs_claimed = true;
}

int apple_pmp_report_init_mcache(struct apple_pmp_report *rep)
{
    uint32_t cmd_entry;
    uint32_t ack_entry;
    uint64_t prev_ack;
    uint32_t seq;
    uint32_t slot;
    uint32_t attempt;
    uint32_t max_attempts;

    if (rep == NULL || rep->crashed)
        return -5;
    if (!rep->mc_supported || rep->mc_initialized)
        return 0;
    if (!apple_pmp_report_is_ready(rep))
        return -11; /* -EAGAIN */

    rep->mc_init_attempts++;
    cmd_entry = rep->mc_drv_base + rep->mc_quota_req_count;
    ack_entry = rep->mc_ctrl_base + rep->mc_quota_rsp_count;

    prev_ack = ptd_read64(rep, ack_entry);
    seq = ((uint32_t)(prev_ack & 0xFFFu) % 0xFFEu) + 1u;

    /*
     * Request full dynamic SLC quotas (0x0FFF in 128 KiB units) exclusively for
     * dynamic (mode==3) groups discovered from mcache-stream. PMP firmware clamps
     * each dynamic group to its iBoot hardware max_quota while keeping mode==1
     * static and mode==2 CPU groups untouched.
     */
    for (slot = 0u; slot < rep->mc_quota_req_count; slot++) {
        uint64_t word = 0u;
        uint32_t lane;
        for (lane = 0u; lane < 4u; lane++) {
            uint32_t grp = slot * 4u + lane;
            if (grp < 32u && (rep->mc_dynamic_group_mask & (1u << grp)) != 0u)
                word |= ((uint64_t)MCACHE_MAX_QUOTA_REQ << (lane * 16u));
        }
        if (word != 0u)
            ptd_write64(rep, rep->mc_drv_base + slot, word);
    }

    /* Issue MC-CMD[0]: cmd_op=0 (update quotas), seq in bits [11:0]. */
    ptd_write64(rep, cmd_entry, (uint64_t)seq);
    rep->mc_cmd_seq = seq;

    max_attempts = (rep->mc_init_attempts == 1u) ? 2000u : 100u; /* 200 ms first try, 10 ms retry */
    for (attempt = 0u; attempt < max_attempts; attempt++) {
        uint64_t ack;
        if (rep->crashed)
            return -5;
        ack = ptd_read64(rep, ack_entry);
        if ((uint32_t)(ack & 0xFFFu) == seq) {
            rep->last_mc_cmd_ack = ack;
            rep->mc_initialized = true;
            for (slot = 0u; slot < rep->mc_quota_rsp_count && slot < 8u; slot++)
                rep->last_mc_granted[slot] = ptd_read64(rep, rep->mc_ctrl_base + slot);
            return 0;
        }
        if (rep->ops.delay_us != NULL)
            rep->ops.delay_us(rep->ops.ctx, 100u);
    }

    rep->last_mc_cmd_ack = ptd_read64(rep, ack_entry);
    rep->last_error = -110;
    return -110;
}

int apple_pmp_report_agx_handshake(struct apple_pmp_report *rep,
                                   struct apple_pmp_protocol *proto,
                                   bool enable)
{
    int rc = 0;

    if (rep == NULL || rep->crashed)
        return -5;

    switch (rep->profile->agx_mode) {
    case APPLE_PMP_AGX_NONE:
        return 0;

    case APPLE_PMP_AGX_T6031_PTD_EDGE:
        if (!rep->agx_found || !rep->has_ps_req || !rep->has_ps_ack)
            return -19;
        if (!apple_pmp_report_is_ready(rep))
            return -11;
        if (enable) {
            /* T6031 requires a CLEAR -> SET edge so PMP arms GPU BW scaling. */
            rc = ptd_ps_step(rep, rep->agx_bit, false, true);
            if (rc == 0)
                rc = ptd_ps_step(rep, rep->agx_bit, true, true);
            if (rc != 0) {
                /* Rollback cleanly to CLEAR on any failure. */
                (void)ptd_ps_step(rep, rep->agx_bit, false, false);
                rep->agx_enabled = false;
                rep->last_error = rc;
                return rc;
            }
            rep->agx_enabled = true;
            return 0;
        } else {
            rc = ptd_ps_step(rep, rep->agx_bit, false, true);
            rep->agx_enabled = false;
            if (rc != 0)
                rep->last_error = rc;
            return rc;
        }

    case APPLE_PMP_AGX_T6030_RTKIT_AND_PTD:
        if (!rep->agx_found || proto == NULL || rep->agx_id > 15u)
            return -19;
        if (enable) {
            rc = apple_pmp_protocol_set_device_power(
                proto, 0x0Fu, (uint8_t)rep->agx_id, true, 10000u,
                rep->ops.delay_us, rep->ops.ctx);
            if (rc == 0)
                rc = ptd_ps_step(rep, rep->agx_bit, false, false);
            if (rc == 0)
                rc = ptd_ps_step(rep, rep->agx_bit, true, false);
            if (rc != 0) {
                (void)ptd_ps_step(rep, rep->agx_bit, false, false);
                rep->agx_enabled = false;
                rep->last_error = rc;
                return rc;
            }
            rep->agx_enabled = true;
            return 0;
        } else {
            rc = ptd_ps_step(rep, rep->agx_bit, false, false);
            if (rc != 0) {
                (void)ptd_ps_step(rep, rep->agx_bit, true, false);
                rep->last_error = rc;
                return rc;
            }
            rc = apple_pmp_protocol_set_device_power(
                proto, 0x0Fu, (uint8_t)rep->agx_id, false, 10000u,
                rep->ops.delay_us, rep->ops.ctx);
            if (rc != 0) {
                (void)ptd_ps_step(rep, rep->agx_bit, true, false);
                rep->last_error = rc;
                return rc;
            }
            rep->agx_enabled = false;
            return 0;
        }

    case APPLE_PMP_AGX_T600X_PTD_VOTE:
        if (!rep->agx_found || !rep->has_ps_req || !rep->has_ps_ack)
            return -19;
        rc = ptd_ps_step(rep, rep->agx_bit, enable, false);
        if (rc != 0 && enable)
            (void)ptd_ps_step(rep, rep->agx_bit, false, false);
        rep->agx_enabled = (rc == 0) ? enable : false;
        if (rc != 0)
            rep->last_error = rc;
        return rc;

    case APPLE_PMP_AGX_T602X_RTKIT_VOTE:
        if (!rep->agx_found || proto == NULL || rep->agx_id > 15u)
            return -19;
        rc = apple_pmp_protocol_set_device_power(
            proto, 0x0Fu, (uint8_t)rep->agx_id, enable, 10000u,
            rep->ops.delay_us, rep->ops.ctx);
        rep->agx_enabled = (rc == 0) ? enable : false;
        if (rc != 0)
            rep->last_error = rc;
        return rc;

    case APPLE_PMP_AGX_GENERIC_PTD:
        if (!rep->agx_found || !rep->has_ps_req || !rep->has_ps_ack)
            return 0; /* Optional on chips where AGX is PMC-governed (e.g. T8142). */
        if (!apple_pmp_report_is_ready(rep))
            return -11;
        rc = ptd_ps_step(rep, rep->agx_bit, enable, false);
        rep->agx_enabled = (rc == 0) ? enable : false;
        if (rc != 0)
            rep->last_error = rc;
        return rc;
    }
    return 0;
}

static void write_floor_word(struct apple_pmp_report *rep, uint64_t word)
{
    /*
     * CRITICAL INVARIANT: NEVER read PTD_R(entry) of a SOC-DEV-DVFS slot
     * after writing PTD_W(entry) (a read can retire the pending update).
     */
    if (rep->profile->floor_all_clients) {
        uint32_t i;
        for (i = 0; i < rep->cpu_client_count; i++)
            ptd_write64(rep, rep->cpu_clients[i].dvfs_entry, word);
    } else if (rep->pacc0_client_idx >= 0) {
        ptd_write64(rep, rep->cpu_clients[rep->pacc0_client_idx].dvfs_entry, word);
    }
    rep->floor_desired_word = word;
}

static bool try_admit_floor(struct apple_pmp_report *rep)
{
    if (!rep->floor_supported || rep->floor_faulted || rep->crashed)
        return false;
    if (!apple_pmp_report_is_ready(rep))
        return false;

    if (rep->profile->floor_all_clients) {
        uint64_t ds0 = ptd_read64(rep, rep->dvfs_state_base);
        rep->last_dvfs_state0 = ds0;
        if (ds0 == 0u)
            return false; /* Wait until DVFS-STATE[0] is live */

        if (rep->profile->floor_ordered_slots && !rep->ps_claimed &&
            rep->has_ps_req && rep->has_ps_ack && rep->ps_group_mask != 0u) {
            uint64_t claim = 0u;
            uint32_t i;
            for (i = 0; i < rep->cpu_client_count; i++) {
                uint32_t bit = rep->cpu_clients[i].soc_dev_index;
                if (bit < 64u)
                    claim |= (UINT64_C(1) << bit);
            }
            claim &= rep->ps_group_mask;
            if (claim != 0u) {
                uint64_t ack = ptd_read64(rep, rep->ps_ack_base);
                uint64_t missing = claim & ~ack;
                for (i = 0; i < 64u && missing != 0u; i++) {
                    if ((missing & (UINT64_C(1) << i)) != 0u) {
                        if (ptd_ps_step(rep, i, true, false) != 0)
                            return false;
                    }
                }
            }
            rep->ps_claimed = true;
        }
    } else if (rep->pacc0_client_idx >= 0) {
        /* Single-client mode: read ONCE before first write to verify no foreign owner. */
        uint64_t cur = ptd_read64(rep, rep->cpu_clients[rep->pacc0_client_idx].dvfs_entry);
        if (cur != 0u && cur != APPLE_PMP_FLOOR_VALID) {
            rep->floor_faulted = true;
            rep->last_error = -16; /* -EBUSY */
            return false;
        }
    }

    rep->floor_admitted = true;
    return true;
}

void apple_pmp_report_set_gpu_busy(struct apple_pmp_report *rep, bool busy)
{
    if (rep == NULL)
        return;
    rep->gpu_busy = busy;
    if (busy)
        rep->hold_ticks = FLOOR_HOLD_TICKS;
}

void apple_pmp_report_set_floor_override(struct apple_pmp_report *rep,
                                         uint32_t mode,
                                         uint8_t c21,
                                         uint8_t c25,
                                         uint32_t extra_classes)
{
    if (rep == NULL)
        return;
    rep->floor_override = mode;
    if (c21 != 0u || c25 != 0u || extra_classes != 0u) {
        rep->floor_c21 = c21 & 0xFu;
        rep->floor_c22 = (uint8_t)(extra_classes & 0xFu);
        rep->floor_c23 = (uint8_t)((extra_classes >> 8) & 0xFu);
        rep->floor_c24 = (uint8_t)((extra_classes >> 16) & 0xFu);
        rep->floor_c25 = c25 & 0xFu;
        rep->floor_on_word = encode_floor_word5(rep->floor_c21, rep->floor_c22,
                                                rep->floor_c23, rep->floor_c24,
                                                rep->floor_c25);
        if (mode == APPLE_PMP_FLOOR_OVERRIDE_RAISE && rep->floor_admitted && !rep->crashed) {
            write_floor_word(rep, rep->floor_on_word);
            rep->floor_raised = true;
        }
    }
    if (mode == APPLE_PMP_FLOOR_OVERRIDE_DROP && rep->floor_admitted && !rep->crashed) {
        write_floor_word(rep, APPLE_PMP_FLOOR_VALID);
        rep->floor_raised = false;
        rep->floor_confirm_pending = false;
    }
}

void apple_pmp_report_tick_30ms(struct apple_pmp_report *rep)
{
    bool want_raise = false;

    if (rep == NULL || rep->crashed || !rep->has_ptd)
        return;

    apple_pmp_report_sample_telemetry(rep);

    if (!rep->floor_supported || rep->floor_faulted)
        return;

    if (!rep->floor_admitted) {
        if (!try_admit_floor(rep))
            return;
    }

    /* Check confirmation deadline for a pending raise on floor_confirm chips (T6031/T6030/T8122). */
    if (rep->floor_confirm_pending) {
        uint64_t ds0 = rep->last_dvfs_state0;
        uint8_t got25 = (uint8_t)(ds0 & 0xFu);
        uint8_t got21 = (uint8_t)((ds0 >> 4) & 0xFu);
        if (got25 >= rep->floor_c25 && got21 >= rep->floor_c21) {
            rep->floor_confirm_pending = false;
            rep->floor_confirm_count++;
        } else {
            rep->floor_confirm_ticks++;
            if (rep->floor_confirm_ticks >= FLOOR_CONFIRM_TICKS) {
                /* Fail-safe: unconfirmed raise faults governor and drops to level 0. */
                rep->floor_faulted = true;
                rep->floor_confirm_pending = false;
                rep->floor_raised = false;
                rep->last_error = -110;
                write_floor_word(rep, APPLE_PMP_FLOOR_VALID);
                return;
            }
        }
    }

    if (rep->cooldown_ticks > 0u)
        rep->cooldown_ticks--;

    if (rep->floor_override == APPLE_PMP_FLOOR_OVERRIDE_RAISE) {
        want_raise = true;
    } else if (rep->floor_override == APPLE_PMP_FLOOR_OVERRIDE_DROP) {
        want_raise = false;
    } else {
        if (rep->gpu_busy) {
            rep->demand_streak++;
            rep->hold_ticks = FLOOR_HOLD_TICKS;
        } else {
            rep->demand_streak = 0u;
            if (rep->hold_ticks > 0u)
                rep->hold_ticks--;
        }

        if (rep->floor_raised) {
            want_raise = (rep->gpu_busy || rep->hold_ticks > 0u);
        } else {
            want_raise = (rep->demand_streak >= FLOOR_RAISE_TICKS);
        }
    }

    if (want_raise != rep->floor_raised &&
        (rep->cooldown_ticks == 0u || rep->floor_override != APPLE_PMP_FLOOR_OVERRIDE_AUTO)) {
        if (want_raise) {
            write_floor_word(rep, rep->floor_on_word);
            rep->floor_raised = true;
            rep->cooldown_ticks = FLOOR_COOLDOWN_TICKS;
            if (rep->profile->floor_confirm) {
                rep->floor_confirm_pending = true;
                rep->floor_confirm_ticks = 0u;
            }
        } else {
            write_floor_word(rep, APPLE_PMP_FLOOR_VALID);
            rep->floor_raised = false;
            rep->floor_confirm_pending = false;
            rep->cooldown_ticks = FLOOR_COOLDOWN_TICKS;
        }
    }
}

void apple_pmp_report_quiesce_floors(struct apple_pmp_report *rep)
{
    if (rep == NULL || rep->crashed || !rep->has_ptd)
        return;

    rep->gpu_busy = false;
    rep->demand_streak = 0u;
    rep->hold_ticks = 0u;
    rep->floor_confirm_pending = false;
    rep->floor_confirm_ticks = 0u;

    if (rep->agx_has_dvfs && rep->agx_dvfs_raised) {
        ptd_write64(rep, rep->agx_dvfs_entry, APPLE_PMP_FLOOR_VALID);
        rep->agx_dvfs_word = APPLE_PMP_FLOOR_VALID;
        rep->agx_dvfs_raised = false;
    }
    if (rep->floor_admitted && rep->floor_raised) {
        write_floor_word(rep, APPLE_PMP_FLOOR_VALID);
        rep->floor_raised = false;
    }
}

void apple_pmp_report_shutdown(struct apple_pmp_report *rep,
                               struct apple_pmp_protocol *proto)
{
    if (rep == NULL || rep->crashed)
        return;

    /* Always drop SOC-DEV-DVFS BEFORE clearing PS-REQ (pmp-report.c:3340-3354). */
    if (rep->agx_has_dvfs && rep->agx_dvfs_raised) {
        ptd_write64(rep, rep->agx_dvfs_entry, APPLE_PMP_FLOOR_VALID);
        rep->agx_dvfs_word = APPLE_PMP_FLOOR_VALID;
        rep->agx_dvfs_raised = false;
    }
    if (rep->floor_admitted && rep->floor_raised) {
        write_floor_word(rep, APPLE_PMP_FLOOR_VALID);
        rep->floor_raised = false;
    }
    if (rep->agx_enabled) {
        (void)apple_pmp_report_agx_handshake(rep, proto, false);
    }
}
