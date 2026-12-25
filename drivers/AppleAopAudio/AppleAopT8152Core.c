/* SPDX-License-Identifier: MIT */
/*
 * Apple T8152 / J804 (M6 MacBook Pro) AOP audio pure-C core.
 *
 * Host-testable seam: no MMIO, no WDK headers, no floating-point instructions.
 */

#include "AppleAopT8152Core.h"

#include <string.h>

/* -- little-endian helpers ----------------------------------------------- */

static void put32(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0] = (uint8_t)(v & 0xFFu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
    p[off + 2] = (uint8_t)((v >> 16) & 0xFFu);
    p[off + 3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void put64(uint8_t *p, size_t off, uint64_t v)
{
    put32(p, off, (uint32_t)(v & 0xFFFFFFFFu));
    put32(p, off + 4, (uint32_t)((v >> 32) & 0xFFFFFFFFu));
}

static uint32_t get32(const uint8_t *p, size_t off)
{
    return (uint32_t)p[off + 0] | ((uint32_t)p[off + 1] << 8) |
           ((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
}

/* ======================================================================== */
/*  Handoff validation & arena allocator                                    */
/* ======================================================================== */

int ntasi_t8152_handoff_validate(const struct j804_audio_handoff *h,
                                 uint64_t mapped_arena_size)
{
    if (h == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (h->magic != J804_AUDIO_HANDOFF_MAGIC)
        return NTASI_AOP_ERR_MISMATCH;
    if (h->version != J804_AUDIO_HANDOFF_VERSION)
        return NTASI_AOP_ERR_UNSUPPORTED;
    if (h->arena_size < NTASI_T8152_ARENA_MIN_SIZE)
        return NTASI_AOP_ERR_MALFORMED;
    if (mapped_arena_size < NTASI_T8152_ARENA_MIN_SIZE ||
        mapped_arena_size < h->arena_size)
        return NTASI_AOP_ERR_MALFORMED;
    if (h->dva_sid0_base == 0u || h->dva_sid1_base == 0u)
        return NTASI_AOP_ERR_MALFORMED;
    if ((h->dva_sid0_base & (NTASI_T8152_PAGE_SIZE - 1u)) != 0u ||
        (h->dva_sid1_base & (NTASI_T8152_PAGE_SIZE - 1u)) != 0u)
        return NTASI_AOP_ERR_MALFORMED;
    if (h->speaker_config_len > sizeof(h->speaker_config))
        return NTASI_AOP_ERR_MALFORMED;
    if ((h->flags & J804_AUDIO_FLAG_SENSOR_CAL_VALID) != 0u) {
        size_t i;
        for (i = 0u; i < 3u; i++) {
            if (h->accel_cal[i].len > J804_AOP_CAL_MAX_BYTES ||
                h->gyro_cal[i].len > J804_AOP_CAL_MAX_BYTES)
                return NTASI_AOP_ERR_MALFORMED;
        }
    }
    return NTASI_AOP_OK;
}

static uint32_t align_up_u32(uint32_t v, uint32_t align)
{
    uint32_t rem;

    if (align == 0u)
        return v;
    rem = v % align;
    if (rem == 0u)
        return v;
    if (v > UINT32_MAX - (align - rem))
        return 0u;
    return v + (align - rem);
}

void ntasi_t8152_bump_init(struct ntasi_t8152_bump_alloc *a, uint32_t base_offset,
                           uint32_t capacity, uint64_t dva_base)
{
    if (a == NULL)
        return;
    a->base_offset = base_offset;
    a->capacity = capacity;
    a->cursor = 0u;
    a->dva_base = dva_base;
}

int ntasi_t8152_bump_alloc(struct ntasi_t8152_bump_alloc *a, uint32_t size,
                           uint32_t guard_bytes, uint32_t *out_offset,
                           uint64_t *out_dva)
{
    uint32_t aligned_size;
    uint32_t aligned_guard;
    uint32_t total_advance;
    uint32_t off;

    if (a == NULL || out_offset == NULL || out_dva == NULL || size == 0u)
        return NTASI_AOP_ERR_ARGUMENT;

    aligned_size = align_up_u32(size, NTASI_T8152_PAGE_SIZE);
    aligned_guard = align_up_u32(guard_bytes, NTASI_T8152_PAGE_SIZE);
    if (aligned_size == 0u)
        return NTASI_AOP_ERR_CAPACITY;
    if (aligned_guard > UINT32_MAX - aligned_size)
        return NTASI_AOP_ERR_CAPACITY;
    total_advance = aligned_size + aligned_guard;
    if (total_advance > a->capacity - a->cursor)
        return NTASI_AOP_ERR_CAPACITY;

    off = a->base_offset + a->cursor;
    a->cursor += total_advance;

    *out_offset = off;
    *out_dva = a->dva_base + (uint64_t)off;
    return NTASI_AOP_OK;
}

/* ======================================================================== */
/*  Setup-Port Protocol                                                     */
/* ======================================================================== */

uint32_t ntasi_t8152_setup_rx_pages(uint32_t count)
{
    uint64_t bytes;

    if (count == 0u)
        return 1u;
    bytes = (uint64_t)count * NTASI_T8152_SETUP_RX_ENTRY_BYTES;
    return (uint32_t)((bytes + (NTASI_T8152_PAGE_SIZE - 1u)) / NTASI_T8152_PAGE_SIZE);
}

int ntasi_t8152_setup_build_ring_reply(uint64_t tx_dva, uint64_t rx_dva,
                                       uint32_t rx_pages, uint64_t out_msgs[3])
{
    if (out_msgs == NULL || rx_pages == 0u || rx_pages > 0x3Fu)
        return NTASI_AOP_ERR_ARGUMENT;
    if ((tx_dva & 0xFu) != 0u || (rx_dva & 0xFu) != 0u)
        return NTASI_AOP_ERR_ARGUMENT;
    if ((tx_dva >> 4) > 0x0000FFFFFFFFFFFFULL ||
        (rx_dva >> 4) > 0x0000FFFFFFFFFFFFULL)
        return NTASI_AOP_ERR_ARGUMENT;

    out_msgs[0] = ((uint64_t)NTASI_T8152_SETUP_OPC_RING_REQ << 56);
    out_msgs[1] = (5ULL << 60) | (1ULL << 54) | (1ULL << 48) | (tx_dva >> 4);
    out_msgs[2] = (5ULL << 60) | (0ULL << 54) | ((uint64_t)rx_pages << 48) |
                  (rx_dva >> 4);
    return NTASI_AOP_OK;
}

/* ======================================================================== */
/*  AOP Audio EPIC Extensions                                               */
/* ======================================================================== */

int ntasi_t8152_aop_counter_ticks(uint64_t counter, uint64_t freq_hz,
                                  uint64_t *out_ticks)
{
    uint64_t seconds;
    uint64_t rem;
    uint64_t rem_ticks;

    if (out_ticks == NULL || freq_hz == 0u || freq_hz > UINT32_MAX)
        return NTASI_AOP_ERR_ARGUMENT;

    seconds = counter / freq_hz;
    rem = counter % freq_hz;
    rem_ticks = (rem * NTASI_T8152_AOP_TIMEBASE_HZ) / freq_hz;
    if (seconds > UINT64_MAX / NTASI_T8152_AOP_TIMEBASE_HZ)
        return NTASI_AOP_ERR_CAPACITY;
    seconds *= NTASI_T8152_AOP_TIMEBASE_HZ;
    if (seconds > UINT64_MAX - rem_ticks)
        return NTASI_AOP_ERR_CAPACITY;

    *out_ticks = seconds + rem_ticks;
    return NTASI_AOP_OK;
}

int ntasi_t8152_build_get_prop(uint32_t dev_id, uint32_t modifier,
                               uint8_t *out, size_t capacity, size_t *out_length)
{
    if (out == NULL || out_length == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (capacity < NTASI_T8152_GET_PROP_LEN)
        return NTASI_AOP_ERR_CAPACITY;

    memset(out, 0, NTASI_T8152_GET_PROP_LEN);
    put32(out, 0x04u, 0xFFFFFFFFu);
    put32(out, 0x08u, NTASI_AOP_CALLTYPE_AUDIO_GET_PROP);
    put64(out, 0x20u, 0x30ULL);
    put32(out, 0x28u, dev_id);
    put32(out, 0x2Cu, modifier);
    put32(out, 0x30u, 1u);

    *out_length = NTASI_T8152_GET_PROP_LEN;
    return NTASI_AOP_OK;
}

int ntasi_t8152_parse_get_prop_u32(const struct ntasi_aop_epic_header *hdr,
                                   const uint8_t *payload, size_t payload_length,
                                   uint32_t *out_retcode, uint32_t *out_value)
{
    struct ntasi_aop_reply reply;
    int rc;

    if (hdr == NULL || payload == NULL || out_retcode == NULL || out_value == NULL)
        return NTASI_AOP_ERR_ARGUMENT;

    rc = ntasi_aop_reply_parse(hdr, payload, payload_length, &reply);
    if (rc != NTASI_AOP_OK)
        return rc;

    *out_retcode = reply.retcode;
    /* AudioGetDeviceProp reply payload after retcode is [u32 len (4)][u32 value]. */
    if (reply.data_length < 8u)
        return NTASI_AOP_ERR_MALFORMED;

    *out_value = get32(reply.data, 4u);
    return NTASI_AOP_OK;
}

int ntasi_t8152_build_power_request(uint32_t dev_id, uint32_t sequence,
                                    uint64_t timestamp_24mhz, uint32_t state_fourcc,
                                    uint32_t param, uint8_t *out, size_t capacity,
                                    size_t *out_length)
{
    if (out == NULL || out_length == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (capacity < NTASI_T8152_POWER_REQ_LEN)
        return NTASI_AOP_ERR_CAPACITY;

    memset(out, 0, NTASI_T8152_POWER_REQ_LEN);
    put32(out, 0x00u, dev_id);
    put32(out, 0x04u, sequence);
    put64(out, 0x08u, timestamp_24mhz);
    /* 0x10..0x13 zero */
    put32(out, 0x14u, state_fourcc);
    put32(out, 0x18u, param);
    /* 0x1C..0x2F zero (20 bytes) */

    *out_length = NTASI_T8152_POWER_REQ_LEN;
    return NTASI_AOP_OK;
}

int ntasi_t8152_build_power_message(uint32_t dev_id, uint32_t sequence,
                                    uint64_t timestamp_24mhz, uint32_t state_fourcc,
                                    uint32_t param, uint8_t *out, size_t capacity,
                                    size_t *out_length)
{
    uint8_t body[NTASI_T8152_POWER_REQ_LEN];
    size_t body_len = 0u;
    int rc;

    rc = ntasi_t8152_build_power_request(dev_id, sequence, timestamp_24mhz,
                                         state_fourcc, param, body, sizeof(body),
                                         &body_len);
    if (rc != NTASI_AOP_OK)
        return rc;

    return ntasi_aop_build_set_prop(dev_id, NTASI_AOP_PROP_POWER_SETTING,
                                    body, body_len, out, capacity, out_length);
}

int ntasi_t8152_build_output_mute_message(uint32_t dev_id, bool mute,
                                          uint8_t *out, size_t capacity,
                                          size_t *out_length)
{
    uint8_t body[4];

    put32(body, 0u, mute ? 1u : 0u);
    return ntasi_aop_build_set_prop(dev_id, NTASI_AOP_PROP_OUTPUT_MUTE,
                                    body, sizeof(body), out, capacity, out_length);
}

int ntasi_t8152_epic_build_notify(uint8_t sub_version, uint16_t seq, uint16_t subtype,
                                  uint16_t tag, uint32_t payload_length,
                                  uint8_t *out, size_t capacity)
{
    struct ntasi_aop_epic_header hdr;

    if (out == NULL || tag == 0u)
        return NTASI_AOP_ERR_ARGUMENT;
    if (sub_version != 2u && sub_version != 4u)
        return NTASI_AOP_ERR_UNSUPPORTED;

    memset(&hdr, 0, sizeof(hdr));
    hdr.version = NTASI_AOP_EPIC_VERSION;
    hdr.seq = seq;
    hdr.length = payload_length;
    hdr.sub_version = sub_version;
    hdr.category = NTASI_AOP_EPIC_CATEGORY_NOTIFY;
    hdr.subtype = subtype;
    hdr.tag = tag;
    return ntasi_aop_epic_header_encode(&hdr, out, capacity);
}

/* ======================================================================== */
/*  PMGR & Allowlisted pinctrl_ap GPIO                                      */
/* ======================================================================== */

bool ntasi_t8152_pmgr_is_on(uint32_t word)
{
    uint32_t actual = (word & NTASI_T8152_PMGR_ACTUAL_MASK) >> NTASI_T8152_PMGR_ACTUAL_SHIFT;
    uint32_t target = word & NTASI_T8152_PMGR_TARGET_MASK;

    return (actual == NTASI_T8152_PMGR_STATE_ON) ||
           (target == NTASI_T8152_PMGR_STATE_ON &&
            (word & NTASI_T8152_PMGR_AUTO_PM) != 0u);
}

uint32_t ntasi_t8152_pmgr_set_target(uint32_t current, bool power_on)
{
    uint32_t target = power_on ? NTASI_T8152_PMGR_STATE_ON : NTASI_T8152_PMGR_STATE_OFF;
    return (current & ~NTASI_T8152_PMGR_TARGET_MASK) | target;
}

bool ntasi_t8152_gpio_can_read(uint32_t pin)
{
    switch (pin) {
    case NTASI_T8152_GPIO_SPKR_ID0:
    case NTASI_T8152_GPIO_SPKR_ID1:
    case NTASI_T8152_GPIO_AMP_IRQ:
    case NTASI_T8152_GPIO_AMP_SDZ:
    case NTASI_T8152_GPIO_JACK_IRQ:
    case NTASI_T8152_GPIO_JACK_RESET:
        return true;
    default:
        return false;
    }
}

bool ntasi_t8152_gpio_can_write(uint32_t pin)
{
    return (pin == NTASI_T8152_GPIO_AMP_SDZ) ||
           (pin == NTASI_T8152_GPIO_JACK_RESET);
}

uint32_t ntasi_t8152_gpio_offset(uint32_t pin)
{
    return pin * 4u;
}

uint32_t ntasi_t8152_gpio_output_word(uint32_t current, bool high)
{
    uint32_t w = current & ~(NTASI_T8152_GPIO_DATA_BIT | NTASI_T8152_GPIO_MODE_MASK |
                             NTASI_T8152_GPIO_PERIPH_MASK);
    w |= NTASI_T8152_GPIO_MODE_OUT;
    if (high)
        w |= NTASI_T8152_GPIO_DATA_BIT;
    return w;
}

/* ======================================================================== */
/*  Paged ADMAC                                                             */
/* ======================================================================== */

uint32_t ntasi_t8152_admac_chan_base(uint32_t ch)
{
    uint32_t dir_base = ((ch & 1u) != 0u) ? 0x80000u : 0x40000u;
    return dir_base + (ch / 2u) * 0x4000u;
}

uint32_t ntasi_t8152_admac_desc_write_reg(uint32_t ch)
{
    return 0x10000u + (ch / 2u) * 4u + ((ch & 1u) != 0u ? 0x4000u : 0u);
}

uint32_t ntasi_t8152_admac_report_read_reg(uint32_t ch)
{
    return 0x10100u + (ch / 2u) * 4u + ((ch & 1u) != 0u ? 0x4000u : 0u);
}

uint32_t ntasi_t8152_admac_ns_carveout_size_word(void)
{
    return NTASI_T8152_NS_SLOT_BYTES << 16;
}

int ntasi_t8152_admac_ns_carveout_word(uint32_t slice, uint32_t *out_word)
{
    uint32_t base;

    if (out_word == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    /* Maximum slice that fits inside 0x0100 + slice*0x480 + 0x480 <= 0x1E00 is 5. */
    if (slice > 5u)
        return NTASI_AOP_ERR_UNSUPPORTED;

    base = NTASI_T8152_NS_ALLOC_BASE + slice * NTASI_T8152_NS_SLOT_BYTES;
    if (base + NTASI_T8152_NS_SLOT_BYTES > NTASI_T8152_NS_ALLOC_BYTES)
        return NTASI_AOP_ERR_CAPACITY;

    *out_word = (NTASI_T8152_NS_SLOT_BYTES << 16) | base;
    return NTASI_AOP_OK;
}

uint32_t ntasi_t8152_admac_ns_fifoctl_word(bool is_tx)
{
    uint32_t limit = is_tx ? (NTASI_T8152_NS_SLOT_BYTES << 16) : 0u;
    return limit | NTASI_T8152_NS_FIFO_THRESHOLD;
}

uint32_t ntasi_t8152_admac_leap_carveout_keep(uint32_t existing, uint32_t rx_sram_total)
{
    uint32_t sz = (existing >> 16) & 0xFFFFu;
    uint32_t base = existing & 0xFFFFu;

    /* CARVEOUT_KEEP: keep firmware carveout when non-zero and in range. */
    if (sz != 0u && (rx_sram_total == 0u || base + sz <= rx_sram_total))
        return existing;

    sz = (rx_sram_total != 0u && rx_sram_total < 0x800u) ? rx_sram_total : 0x800u;
    return (sz << 16) | 0u;
}

void ntasi_t8152_arbiter_init(struct ntasi_t8152_base_ns_arbiter *arb)
{
    if (arb == NULL)
        return;
    arb->tx_owner_ch = NTASI_T8152_OWNER_NONE;
    arb->rx_owner_ch = NTASI_T8152_OWNER_NONE;
}

bool ntasi_t8152_arbiter_acquire(struct ntasi_t8152_base_ns_arbiter *arb, uint32_t ch)
{
    uint32_t *slot;

    if (arb == NULL)
        return false;
    slot = ((ch & 1u) == 0u) ? &arb->tx_owner_ch : &arb->rx_owner_ch;
    if (*slot != NTASI_T8152_OWNER_NONE && *slot != ch)
        return false;
    *slot = ch;
    return true;
}

void ntasi_t8152_arbiter_release(struct ntasi_t8152_base_ns_arbiter *arb, uint32_t ch)
{
    uint32_t *slot;

    if (arb == NULL)
        return;
    slot = ((ch & 1u) == 0u) ? &arb->tx_owner_ch : &arb->rx_owner_ch;
    if (*slot == ch)
        *slot = NTASI_T8152_OWNER_NONE;
}

/* ======================================================================== */
/*  J804 6x SN012776 Amplifiers & Speaker Safety Config                     */
/* ======================================================================== */

const struct ntasi_tas2764_amp_desc
    ntasi_t8152_j804_amps[NTASI_T8152_AMP_COUNT] = {
    { "Left Woofer 1",  0x38u, 3u, 0u,  2u,  0u, NTASI_TAS2764_WOOFER,  0u },
    { "Right Woofer 1", 0x3Bu, 3u, 1u,  6u,  4u, NTASI_TAS2764_WOOFER,  0u },
    { "Left Woofer 2",  0x39u, 3u, 2u, 10u,  8u, NTASI_TAS2764_WOOFER,  0u },
    { "Right Woofer 2", 0x3Cu, 3u, 3u, 14u, 12u, NTASI_TAS2764_WOOFER,  0u },
    { "Left Tweeter",   0x3Au, 3u, 4u, 18u, 16u, NTASI_TAS2764_TWEETER, 0u },
    { "Right Tweeter",  0x3Du, 3u, 5u, 22u, 20u, NTASI_TAS2764_TWEETER, 0u },
};

const uint8_t ntasi_t8152_j804_default_tx_zd[NTASI_T8152_AMP_COUNT][8] = {
    { 0xF0u, 0xF0u, 0xF0u, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u }, /* LW1 0x38 */
    { 0x0Fu, 0x0Fu, 0x0Fu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u }, /* RW1 0x3b */
    { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u }, /* LW2 0x39 */
    { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u }, /* RW2 0x3c */
    { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u }, /* LT  0x3a */
    { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u }, /* RT  0x3d */
};

/*
 * J804 speaker thermal configs: exact J804 order (LW1, RW1, LW2, RW2, LT, RT)
 * with J804 sense channel indices: vs_chan = 2*i (V at 0,4,8,12,16,20 bytes),
 * is_chan = 2*i+1 (I at 2,6,10,14,18,22 bytes).
 */
const struct ntasi_spksafe_speaker_cfg
    ntasi_t8152_j804_speakers[NTASI_SPKSAFE_SPEAKER_COUNT] = {
    {
        .name = "Left Woofer 1", .group = 1u,
        .tr_coil_mdeg_per_w = 28090, .tr_magnet_mdeg_per_w = 34430,
        .tau_coil_ms = 3050, .tau_magnet_ms = 192450,
        .t_limit_mdeg = 140000, .t_headroom_mdeg = 10000,
        .z_nominal_mohm = 3200,
        .is_scale_milli = 3750, .vs_scale_milli = 14000,
        .is_chan = 1u, .vs_chan = 0u,
    },
    {
        .name = "Right Woofer 1", .group = 1u,
        .tr_coil_mdeg_per_w = 28090, .tr_magnet_mdeg_per_w = 34430,
        .tau_coil_ms = 3050, .tau_magnet_ms = 192450,
        .t_limit_mdeg = 140000, .t_headroom_mdeg = 10000,
        .z_nominal_mohm = 3200,
        .is_scale_milli = 3750, .vs_scale_milli = 14000,
        .is_chan = 3u, .vs_chan = 2u,
    },
    {
        .name = "Left Woofer 2", .group = 1u,
        .tr_coil_mdeg_per_w = 28090, .tr_magnet_mdeg_per_w = 34430,
        .tau_coil_ms = 3050, .tau_magnet_ms = 192450,
        .t_limit_mdeg = 140000, .t_headroom_mdeg = 10000,
        .z_nominal_mohm = 3200,
        .is_scale_milli = 3750, .vs_scale_milli = 14000,
        .is_chan = 5u, .vs_chan = 4u,
    },
    {
        .name = "Right Woofer 2", .group = 1u,
        .tr_coil_mdeg_per_w = 28090, .tr_magnet_mdeg_per_w = 34430,
        .tau_coil_ms = 3050, .tau_magnet_ms = 192450,
        .t_limit_mdeg = 140000, .t_headroom_mdeg = 10000,
        .z_nominal_mohm = 3200,
        .is_scale_milli = 3750, .vs_scale_milli = 14000,
        .is_chan = 7u, .vs_chan = 6u,
    },
    {
        .name = "Left Tweeter", .group = 0u,
        .tr_coil_mdeg_per_w = 34500, .tr_magnet_mdeg_per_w = 48200,
        .tau_coil_ms = 2310, .tau_magnet_ms = 61400,
        .t_limit_mdeg = 140000, .t_headroom_mdeg = 10000,
        .z_nominal_mohm = 3200,
        .is_scale_milli = 3750, .vs_scale_milli = 14000,
        .is_chan = 9u, .vs_chan = 8u,
    },
    {
        .name = "Right Tweeter", .group = 0u,
        .tr_coil_mdeg_per_w = 34500, .tr_magnet_mdeg_per_w = 48200,
        .tau_coil_ms = 2310, .tau_magnet_ms = 61400,
        .t_limit_mdeg = 140000, .t_headroom_mdeg = 10000,
        .z_nominal_mohm = 3200,
        .is_scale_milli = 3750, .vs_scale_milli = 14000,
        .is_chan = 11u, .vs_chan = 10u,
    },
};

uint8_t ntasi_t8152_clamp_dvc(unsigned int requested, uint32_t handoff_dvc_floor)
{
    unsigned int floor = NTASI_TAS2764_DVC_FLOOR;
    uint8_t clamped;

    if (handoff_dvc_floor > floor)
        floor = handoff_dvc_floor;
    if (floor > NTASI_TAS2764_DVC_CHIP_MAX)
        floor = NTASI_TAS2764_DVC_CHIP_MAX;

    clamped = ntasi_tas2764_clamp_dvc(requested);
    if (clamped < floor)
        clamped = (uint8_t)floor;
    return clamped;
}

static int amp_emit(struct ntasi_tas2764_write *out, size_t capacity,
                    size_t *n, uint8_t page, uint8_t reg, uint8_t val)
{
    if (*n >= capacity)
        return NTASI_TAS2764_ERR_CAPACITY;
    out[*n].page = page;
    out[*n].reg = reg;
    out[*n].value = val;
    (*n)++;
    return NTASI_TAS2764_OK;
}

int ntasi_t8152_build_amp_init_script(const struct ntasi_t8152_amp_init_params *params,
                                      struct ntasi_tas2764_write *out,
                                      size_t capacity, size_t *out_count)
{
    struct ntasi_t8152_amp_script_opts opts;

    if (params == NULL || out == NULL || out_count == NULL)
        return NTASI_TAS2764_ERR_ARGUMENT;
    if (params->amp_index >= NTASI_T8152_AMP_COUNT)
        return NTASI_TAS2764_ERR_ARGUMENT;

    memset(&opts, 0, sizeof(opts));
    opts.amp = &ntasi_t8152_j804_amps[params->amp_index];
    opts.default_tx_zd = ntasi_t8152_j804_default_tx_zd[params->amp_index];
    opts.dc_blk0 = (opts.amp->kind == NTASI_TAS2764_TWEETER)
                       ? (uint8_t)NTASI_TAS2764_HPF_800HZ
                       : (uint8_t)NTASI_TAS2764_HPF_2HZ;
    opts.dc_blk1 = NTASI_T8152_DC_BLK1_VALUE;
    opts.fixed_ratio = false;
    return ntasi_t8152_build_amp_init_script_ex(&opts, params, out, capacity, out_count);
}

int ntasi_t8152_build_amp_init_script_ex(const struct ntasi_t8152_amp_script_opts *opts,
                                         const struct ntasi_t8152_amp_init_params *params,
                                         struct ntasi_tas2764_write *out,
                                         size_t capacity, size_t *out_count)
{
    const struct ntasi_tas2764_amp_desc *amp;
    const uint8_t *bop;
    const uint8_t *zd;
    struct ntasi_tas2764_write tmp[NTASI_T8152_AMP_MAX_INIT_WRITES];
    size_t n = 0u;
    size_t i;
    bool any_zd = false;
    uint8_t chnl0;
    uint8_t dvc;
    uint8_t dc_blk0;
    uint8_t tdm_cfg0;
    uint8_t tdm_cfg3;
    int rc;

    if (opts == NULL || opts->amp == NULL || opts->default_tx_zd == NULL ||
        params == NULL || out == NULL || out_count == NULL)
        return NTASI_TAS2764_ERR_ARGUMENT;

    amp = opts->amp;
    bop = (params->bop_config != NULL) ? params->bop_config : ntasi_tas2764_bop_presets;
    zd = (params->tx_zd != NULL) ? params->tx_zd : opts->default_tx_zd;

    chnl0 = ntasi_tas2764_chnl0_value(0u, params->amp_gain);
    dvc = ntasi_tas2764_clamp_dvc(params->dvc);
    dc_blk0 = opts->dc_blk0;
    tdm_cfg0 = (uint8_t)(NTASI_TAS2764_TDM_CFG0_44_1_48KHZ | NTASI_TAS2764_TDM_CFG0_SMP_48KHZ);
    if (opts->fixed_ratio)
        tdm_cfg0 = (uint8_t)(tdm_cfg0 | NTASI_T8152_TDM_CFG0_FIXED_RATIO);
    tdm_cfg3 = (uint8_t)(((uint32_t)amp->tdm_slot << 4) | ((uint32_t)amp->tdm_slot & 0x0Fu));

    /* 1. Page 0 + SW_RST (caller inserts 2 ms delay after SW_RST write). */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_PAGE, 0u);
    if (rc != NTASI_TAS2764_OK) return rc;
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_SW_RST, NTASI_TAS2764_RST);
    if (rc != NTASI_TAS2764_OK) return rc;

    /* 2. SAFETY CLAMPS FIRST — before any other configuration! */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_CHNL_0, chnl0);
    if (rc != NTASI_TAS2764_OK) return rc;
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_DVC, dvc);
    if (rc != NTASI_TAS2764_OK) return rc;

    /* 3. SHUTDOWN with I/V sense powered down while configuring. */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_PWR_CTRL,
                  (uint8_t)(NTASI_TAS2764_PWR_CTRL_SHUTDOWN |
                            NTASI_TAS2764_PWR_CTRL_VSENSE_PD |
                            NTASI_TAS2764_PWR_CTRL_ISENSE_PD));
    if (rc != NTASI_TAS2764_OK) return rc;

    /* 4. Interrupt masks (mask non-fatal noise, keep fault latches active). */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_INT_MASK0, 0xFFu);
    if (rc != NTASI_TAS2764_OK) return rc;
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_INT_MASK1, 0xFFu);
    if (rc != NTASI_TAS2764_OK) return rc;
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_INT_MASK2, 0xFFu);
    if (rc != NTASI_TAS2764_OK) return rc;
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_INT_MASK3, 0xFFu);
    if (rc != NTASI_TAS2764_OK) return rc;
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_INT_MASK4, 0xFFu);
    if (rc != NTASI_TAS2764_OK) return rc;

    /* 5. I/V sense TDM slots (V=0,4,8,12,16,20; I=2,6,10,14,18,22). */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_TDM_CFG5,
                  (uint8_t)(NTASI_TAS2764_TDM_CFG5_VSNS_ENABLE |
                            (amp->vmon_slot & NTASI_TAS2764_SENSE_SLOT_MASK)));
    if (rc != NTASI_TAS2764_OK) return rc;
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_TDM_CFG6,
                  (uint8_t)(NTASI_TAS2764_TDM_CFG6_ISNS_ENABLE |
                            (amp->imon_slot & NTASI_TAS2764_SENSE_SLOT_MASK)));
    if (rc != NTASI_TAS2764_OK) return rc;

    /* 6. BOP_SRC + 24-byte bop_config (0x1D..0x34), matching J804 Linux/macOS 0x82. */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_PWR_CTRL,
                  (uint8_t)(NTASI_TAS2764_PWR_CTRL_BOP_SRC |
                            NTASI_TAS2764_PWR_CTRL_SHUTDOWN));
    if (rc != NTASI_TAS2764_OK) return rc;
    for (i = 0u; i < NTASI_TAS2764_BOP_PRESET_COUNT; i++) {
        rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                      0u, (uint8_t)(NTASI_TAS2764_REG_BOP_CFG0 + i), bop[i]);
        if (rc != NTASI_TAS2764_OK) return rc;
    }

    /* 7. Apple SN012776 quirks 0..5 (NEVER Thermal TH1 disable). */
    for (i = 0u; i < NTASI_TAS2764_QUIRK_WRITE_COUNT; i++) {
        rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                      ntasi_tas2764_quirk_writes[i].page,
                      ntasi_tas2764_quirk_writes[i].reg,
                      ntasi_tas2764_quirk_writes[i].value);
        if (rc != NTASI_TAS2764_OK) return rc;
    }

    /* 8. ASI1 left sel, 24-bit word in 32-bit slot (TDM_CFG2 = 0x1A). */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_TDM_CFG2,
                  (uint8_t)((NTASI_TAS2764_ASI1_SEL_LEFT << NTASI_TAS2764_TDM_CFG2_SCFG_SHIFT) |
                            NTASI_TAS2764_TDM_CFG2_RXW_24BITS |
                            NTASI_TAS2764_TDM_CFG2_RXS_32BITS));
    if (rc != NTASI_TAS2764_OK) return rc;

    /* 9. HPF corner (800 Hz tweeters, 2 Hz woofers) + J804 DC_BLK1 = 0x41. */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_DC_BLK0, dc_blk0);
    if (rc != NTASI_TAS2764_OK) return rc;
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_DC_BLK1, opts->dc_blk1);
    if (rc != NTASI_TAS2764_OK) return rc;

    /* 10. OCE retry enable. */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_MISC_CFG1, NTASI_TAS2764_MISC_CFG1_OCE_RETRY);
    if (rc != NTASI_TAS2764_OK) return rc;

    /* 11. J804 NB_IF TDM format (NOT J414s IB_IF!). */
    /* TDM_CFG1: RX_RISING (0), RX_OFFSET = 1 (0x02). */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_TDM_CFG1,
                  (uint8_t)(NTASI_TAS2764_TDM_CFG1_RX_RISING |
                            (1u << NTASI_TAS2764_TDM_CFG1_51_SHIFT)));
    if (rc != NTASI_TAS2764_OK) return rc;
    /* TDM_CFG4: TX_KEEPEN | TX_OFFSET=1 | TX_FALLING (0x13, exact J804 Linux & macOS). */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_TDM_CFG4, NTASI_T8152_TDM_CFG4_VALUE);
    if (rc != NTASI_TAS2764_OK) return rc;
    /* TDM_CFG0: 48 kHz, FRAME_START=0 (0x08). */
    /* Fixed BCLK/FS ratio (CLK_CFG) before TDM_CFG0 selects it, as Linux does. */
    if (opts->fixed_ratio) {
        rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                      0u, NTASI_T8152_TAS2764_REG_CLK_CFG, opts->clk_cfg);
        if (rc != NTASI_TAS2764_OK) return rc;
    }
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_TDM_CFG0, tdm_cfg0);
    if (rc != NTASI_TAS2764_OK) return rc;
    /* TDM_CFG3: per-amp slot 0..5. */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_TDM_CFG3, tdm_cfg3);
    if (rc != NTASI_TAS2764_OK) return rc;

    /* 12. SDOUT idle-slot zero-fill (page 1 0x3D..0x44 + 0x45 = 0x80). */
    for (i = 0u; i < 8u; i++) {
        if (zd[i] != 0u)
            any_zd = true;
    }
    if (any_zd) {
        for (i = 0u; i < 8u; i++) {
            rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                          1u, (uint8_t)(NTASI_TAS2764_REG_SDOUT_HIZ_1 + i), zd[i]);
            if (rc != NTASI_TAS2764_OK) return rc;
        }
        rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                      1u, NTASI_TAS2764_REG_SDOUT_HIZ_9,
                      NTASI_TAS2764_SDOUT_HIZ_9_FORCE_0_EN);
        if (rc != NTASI_TAS2764_OK) return rc;
    }

    /* Return to page 0 so subsequent DVC / TEMP / INT_LTCH0 reads work directly. */
    rc = amp_emit(tmp, NTASI_T8152_AMP_MAX_INIT_WRITES, &n,
                  0u, NTASI_TAS2764_REG_PAGE, 0u);
    if (rc != NTASI_TAS2764_OK) return rc;

    /* Belt-and-braces safety audit before handing script to caller. */
    rc = ntasi_tas2764_audit_script(tmp, n);
    if (rc != NTASI_TAS2764_OK)
        return rc;

    if (n > capacity)
        return NTASI_TAS2764_ERR_CAPACITY;
    memcpy(out, tmp, n * sizeof(tmp[0]));
    *out_count = n;
    return NTASI_TAS2764_OK;
}

/* ======================================================================== */
/*  J804 CS42L84 Codec (DSP_A | IB_NF, Playback + Capture, DAC <= 0 dB)     */
/* ======================================================================== */

void ntasi_t8152_cs42l84_dac_vol_regs(int32_t half_db, uint8_t *out_lsb,
                                      uint8_t *out_msb)
{
    uint32_t code;

    /* Hard cap <= 0.0 dB: positive gain is never emitted! */
    if (half_db > NTASI_T8152_CS42L84_DAC_VOL_MAX_HALF_DB)
        half_db = NTASI_T8152_CS42L84_DAC_VOL_MAX_HALF_DB;
    if (half_db < NTASI_T8152_CS42L84_DAC_VOL_MIN_HALF_DB)
        half_db = NTASI_T8152_CS42L84_DAC_VOL_MIN_HALF_DB;

    /* 9-bit two's complement: 0 -> 0x000, -1 -> 0x1FF, -12 (-6 dB) -> 0x1F4. */
    code = (uint32_t)half_db & 0x1FFu;
    if (out_lsb != NULL)
        *out_lsb = (uint8_t)(code & 0xFFu);
    if (out_msb != NULL)
        *out_msb = (uint8_t)((code >> 8) & 0x01u);
}

int ntasi_t8152_cs42l84_audit_script(const struct ntasi_cs42l84_write *writes,
                                     size_t count)
{
    bool daca_lsb_seen = false;
    bool dacb_lsb_seen = false;
    uint8_t daca_lsb = 0u;
    uint8_t dacb_lsb = 0u;
    size_t i;

    if (writes == NULL && count > 0u)
        return NTASI_CS42L84_ERR_ARGUMENT;

    for (i = 0u; i < count; i++) {
        uint16_t reg = writes[i].reg;
        uint8_t val = writes[i].value;

        if (reg == NTASI_CS42L84_REG_DACA_VOL_LSB) {
            daca_lsb = val;
            daca_lsb_seen = true;
        } else if (reg == NTASI_CS42L84_REG_DACA_VOL_MSB) {
            /* Positive gain has MSB bit 0 == 0 and LSB != 0. */
            if ((val & 0x01u) == 0u && (!daca_lsb_seen || daca_lsb != 0u))
                return NTASI_CS42L84_ERR_SAFETY;
        } else if (reg == NTASI_CS42L84_REG_DACB_VOL_LSB) {
            dacb_lsb = val;
            dacb_lsb_seen = true;
        } else if (reg == NTASI_CS42L84_REG_DACB_VOL_MSB) {
            if ((val & 0x01u) == 0u && (!dacb_lsb_seen || dacb_lsb != 0u))
                return NTASI_CS42L84_ERR_SAFETY;
        }
    }
    return NTASI_CS42L84_OK;
}

static int cs_emit(struct ntasi_cs42l84_write *out, size_t capacity,
                   size_t *n, uint16_t reg, uint8_t mask, uint8_t val)
{
    if (*n >= capacity)
        return NTASI_CS42L84_ERR_CAPACITY;
    out[*n].reg = reg;
    out[*n].mask = mask;
    out[*n].value = val;
    (*n)++;
    return NTASI_CS42L84_OK;
}

int ntasi_t8152_cs42l84_build_init(struct ntasi_cs42l84_write *out,
                                   size_t capacity, size_t *out_count)
{
    struct ntasi_cs42l84_write tmp[NTASI_T8152_CS42L84_MAX_SCRIPT];
    size_t n = 0u;
    uint8_t vol_lsb = 0u;
    uint8_t vol_msb = 0u;
    int rc;

    if (out == NULL || out_count == NULL)
        return NTASI_CS42L84_ERR_ARGUMENT;

    ntasi_t8152_cs42l84_dac_vol_regs(NTASI_T8152_CS42L84_DAC_VOL_DEFAULT_HALF_DB,
                                     &vol_lsb, &vol_msb);

    /* Park clocks on internal RCO, blocks off, DAC muted. */
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_CCM_CTL1, 0xFFu, NTASI_CS42L84_CCM_CTL1_RCO);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_DAC_CTL1, NTASI_CS42L84_DAC_CTL1_UNMUTE, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_RX_EN, 0xFFu, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_TX_EN, 0xFFu, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_MSM_BLOCK_EN2,
                 (uint8_t)(NTASI_CS42L84_MSM_BLOCK_EN2_ASP |
                           NTASI_CS42L84_MSM_BLOCK_EN2_BUS |
                           NTASI_CS42L84_MSM_BLOCK_EN2_DAC |
                           NTASI_CS42L84_MSM_BLOCK_EN2_ADC),
                 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;

    /* J804 ASP format: DSP_A | IB_NF, TDM mode, 64 SCLKs per frame. */
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_CTL,
                 (uint8_t)(NTASI_CS42L84_ASP_CTL_TDM_MODE | NTASI_CS42L84_ASP_CTL_BCLK_EN),
                 NTASI_CS42L84_ASP_CTL_TDM_MODE);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_FSYNC_CTL2, 0xFFu, 0x80u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_FSYNC_CTL3, 0xFFu, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;

    /* ASP RX CH1 (slot 0, EDGE=1, 32-bit) and CH2 (slot 32, EDGE=1, 32-bit). */
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_RX_CH1_CTL1, 0xFFu, 0x01u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_RX_CH1_CTL2, 0xFFu, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_RX_CH1_WIDTH, 0xFFu, 0x1Fu);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_RX_CH2_CTL1, 0xFFu, 0x41u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_RX_CH2_CTL2, 0xFFu, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_RX_CH2_WIDTH, 0xFFu, 0x1Fu);
    if (rc != NTASI_CS42L84_OK) return rc;

    /* ASP TX CH1 (slot 0, EDGE=1, 32-bit). */
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_TX_CH1_CTL1, 0xFFu, 0x01u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_TX_CH1_CTL2, 0xFFu, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_TX_CH1_WIDTH, 0xFFu, 0x1Fu);
    if (rc != NTASI_CS42L84_OK) return rc;

    /* Routing: DAC <- ASP RX CH1/CH2 (0xED), ASP TX CH1 <- ADC (0x07). */
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_BUS_DAC_SRC, 0xFFu, 0xEDu);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_BUS_ASP_TX_SRC, 0xFFu, NTASI_CS42L84_SRC_ADC);
    if (rc != NTASI_CS42L84_OK) return rc;

    /* DAC volume capped <= 0 dB (default -6.0 dB), soft ramp + zero-cross. */
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_DACA_VOL_LSB, 0xFFu, vol_lsb);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_DACA_VOL_MSB, 0xFFu, vol_msb);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_DACB_VOL_LSB, 0xFFu, vol_lsb);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_DACB_VOL_MSB, 0xFFu, vol_msb);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_HP_VOL_CTL, 0xFFu,
                 (uint8_t)(NTASI_CS42L84_HP_VOL_CTL_ZERO_CROSS |
                           NTASI_CS42L84_HP_VOL_CTL_SOFT));
    if (rc != NTASI_CS42L84_OK) return rc;

    /* Plug detection (inverted tip & ring sense, latch-to-VP, ring IRQ masked). */
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_MIC_DET_CTL4,
                 NTASI_CS42L84_MIC_DET_CTL4_LATCH_TO_VP,
                 NTASI_CS42L84_MIC_DET_CTL4_LATCH_TO_VP);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_MIC_DET_CTL1,
                 NTASI_CS42L84_MIC_DET_CTL1_HS_DET_LEVEL_MASK,
                 NTASI_CS42L84_HS_DET_LEVEL);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_TIP_SENSE_CTL2,
                 NTASI_CS42L84_TIP_SENSE_CTL2_MODE_MASK,
                 (uint8_t)(NTASI_CS42L84_TIP_SENSE_MODE_SHORT_DET <<
                           NTASI_CS42L84_TIP_SENSE_CTL2_MODE_SHIFT));
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_TIP_SENSE_CTL, 0xFFu,
                 (uint8_t)(NTASI_CS42L84_TIP_SENSE_CTL_INV |
                           (NTASI_CS42L84_DEBOUNCE_125MS << NTASI_CS42L84_TIP_SENSE_CTL_FALLTIME_SHIFT) |
                           NTASI_CS42L84_DEBOUNCE_500MS));
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_RING_SENSE_CTL, 0xFFu,
                 (uint8_t)(NTASI_CS42L84_RING_SENSE_CTL_INV |
                           NTASI_CS42L84_RING_SENSE_CTL_UNK1 |
                           (NTASI_CS42L84_DEBOUNCE_125MS << NTASI_CS42L84_RING_SENSE_CTL_FALLTIME_SHIFT) |
                           NTASI_CS42L84_DEBOUNCE_500MS));
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_MSM_BLOCK_EN3,
                 NTASI_CS42L84_MSM_BLOCK_EN3_TR_SENSE,
                 NTASI_CS42L84_MSM_BLOCK_EN3_TR_SENSE);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_TSRS_PLUG_INT_MASK, 0xFFu,
                 ntasi_cs42l84_int_mask_value(true));
    if (rc != NTASI_CS42L84_OK) return rc;

    rc = ntasi_t8152_cs42l84_audit_script(tmp, n);
    if (rc != NTASI_CS42L84_OK)
        return rc;
    if (n > capacity)
        return NTASI_CS42L84_ERR_CAPACITY;
    memcpy(out, tmp, n * sizeof(tmp[0]));
    *out_count = n;
    return NTASI_CS42L84_OK;
}

int ntasi_t8152_cs42l84_build_clock_start(uint32_t sample_rate, uint32_t bclk,
                                          struct ntasi_cs42l84_write *out,
                                          size_t capacity, size_t *out_count,
                                          size_t *out_split)
{
    const struct ntasi_cs42l84_pll_params *pll = NULL;
    uint8_t rate_code = 0u;
    uint8_t mclk_freq = 0u;
    uint8_t fsync2 = 0u;
    uint8_t fsync3 = 0u;
    uint8_t ccm_ctl1;
    struct ntasi_cs42l84_write tmp[NTASI_T8152_CS42L84_MAX_SCRIPT];
    size_t n = 0u;
    size_t split = 0u;
    int rc;

    if (out == NULL || out_count == NULL || out_split == NULL)
        return NTASI_CS42L84_ERR_ARGUMENT;

    rc = ntasi_cs42l84_samp_rate_code(sample_rate, &rate_code);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = ntasi_cs42l84_pll_lookup(bclk, &pll);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = ntasi_cs42l84_mclk_freq_bits(pll->mclk_int, &mclk_freq);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = ntasi_cs42l84_fsync_regs(bclk, sample_rate, &fsync2, &fsync3);
    if (rc != NTASI_CS42L84_OK) return rc;

    /* Part 1: rate, FSYNC period, BCLK_EN, PLL configuration & enable. */
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_CCM_SAMP_RATE, 0xFFu, rate_code);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_FSYNC_CTL2, 0xFFu, fsync2);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_FSYNC_CTL3, 0xFFu, fsync3);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_ASP_CTL,
                 NTASI_CS42L84_ASP_CTL_BCLK_EN, NTASI_CS42L84_ASP_CTL_BCLK_EN);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_MSM_BLOCK_EN2,
                 (uint8_t)(NTASI_CS42L84_MSM_BLOCK_EN2_ASP | NTASI_CS42L84_MSM_BLOCK_EN2_BUS),
                 (uint8_t)(NTASI_CS42L84_MSM_BLOCK_EN2_ASP | NTASI_CS42L84_MSM_BLOCK_EN2_BUS));
    if (rc != NTASI_CS42L84_OK) return rc;

    if (pll->use_pll) {
        rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                     NTASI_CS42L84_REG_CCM_CTL3,
                     NTASI_CS42L84_CCM_CTL3_REFCLK_DIV_MASK,
                     (uint8_t)(pll->bclk_prediv << NTASI_CS42L84_CCM_CTL3_REFCLK_DIV_SHIFT));
        if (rc != NTASI_CS42L84_OK) return rc;
        rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                     NTASI_CS42L84_REG_PLL_DIV_INT, 0xFFu, pll->div_int);
        if (rc != NTASI_CS42L84_OK) return rc;
        rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                     NTASI_CS42L84_REG_PLL_DIV_FRAC0, 0xFFu,
                     (uint8_t)(pll->div_frac & 0xFFu));
        if (rc != NTASI_CS42L84_OK) return rc;
        rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                     NTASI_CS42L84_REG_PLL_DIV_FRAC1, 0xFFu,
                     (uint8_t)((pll->div_frac >> 8) & 0xFFu));
        if (rc != NTASI_CS42L84_OK) return rc;
        rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                     NTASI_CS42L84_REG_PLL_DIV_FRAC2, 0xFFu,
                     (uint8_t)((pll->div_frac >> 16) & 0xFFu));
        if (rc != NTASI_CS42L84_OK) return rc;
        rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                     NTASI_CS42L84_REG_PLL_DIVOUT, 0xFFu, pll->divout);
        if (rc != NTASI_CS42L84_OK) return rc;
        rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                     NTASI_CS42L84_REG_CCM_CTL4,
                     NTASI_CS42L84_CCM_CTL4_REFCLK_EN, NTASI_CS42L84_CCM_CTL4_REFCLK_EN);
        if (rc != NTASI_CS42L84_OK) return rc;
        rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                     NTASI_CS42L84_REG_PLL_CTL1,
                     (uint8_t)(NTASI_CS42L84_PLL_CTL1_MODE_MASK | NTASI_CS42L84_PLL_CTL1_EN),
                     (uint8_t)(((uint32_t)pll->mode << NTASI_CS42L84_PLL_CTL1_MODE_SHIFT) |
                               NTASI_CS42L84_PLL_CTL1_EN));
        if (rc != NTASI_CS42L84_OK) return rc;
        split = n; /* Caller polls PLL_LOCK_STATUS bit 0x10 here! */
        ccm_ctl1 = (uint8_t)(NTASI_CS42L84_CCM_CTL1_MCLK_SRC_PLL |
                             ((uint32_t)mclk_freq << NTASI_CS42L84_CCM_CTL1_MCLK_FREQ_SHIFT));
    } else {
        split = n;
        ccm_ctl1 = (uint8_t)(NTASI_CS42L84_CCM_CTL1_MCLK_SRC_BCLK |
                             ((uint32_t)mclk_freq << NTASI_CS42L84_CCM_CTL1_MCLK_FREQ_SHIFT));
    }

    /* Part 2: switch MCLK to PLL (or BCLK); caller waits 150 us afterwards. */
    rc = cs_emit(tmp, NTASI_T8152_CS42L84_MAX_SCRIPT, &n,
                 NTASI_CS42L84_REG_CCM_CTL1, 0xFFu, ccm_ctl1);
    if (rc != NTASI_CS42L84_OK) return rc;

    if (n > capacity)
        return NTASI_CS42L84_ERR_CAPACITY;
    memcpy(out, tmp, n * sizeof(tmp[0]));
    *out_count = n;
    *out_split = split;
    return NTASI_CS42L84_OK;
}

int ntasi_t8152_cs42l84_build_clock_stop(struct ntasi_cs42l84_write *out,
                                         size_t capacity, size_t *out_count)
{
    struct ntasi_cs42l84_write tmp[8];
    size_t n = 0u;
    int rc;

    if (out == NULL || out_count == NULL)
        return NTASI_CS42L84_ERR_ARGUMENT;

    rc = cs_emit(tmp, 8u, &n, NTASI_CS42L84_REG_CCM_CTL1, 0xFFu,
                 NTASI_CS42L84_CCM_CTL1_RCO);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 8u, &n, NTASI_CS42L84_REG_PLL_CTL1,
                 NTASI_CS42L84_PLL_CTL1_EN, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 8u, &n, NTASI_CS42L84_REG_CCM_CTL4,
                 NTASI_CS42L84_CCM_CTL4_REFCLK_EN, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 8u, &n, NTASI_CS42L84_REG_ASP_CTL,
                 NTASI_CS42L84_ASP_CTL_BCLK_EN, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 8u, &n, NTASI_CS42L84_REG_MSM_BLOCK_EN2,
                 (uint8_t)(NTASI_CS42L84_MSM_BLOCK_EN2_ASP | NTASI_CS42L84_MSM_BLOCK_EN2_BUS),
                 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;

    if (n > capacity)
        return NTASI_CS42L84_ERR_CAPACITY;
    memcpy(out, tmp, n * sizeof(tmp[0]));
    *out_count = n;
    return NTASI_CS42L84_OK;
}

int ntasi_t8152_cs42l84_build_playback_start(int32_t dac_vol_half_db,
                                             struct ntasi_cs42l84_write *out,
                                             size_t capacity, size_t *out_count)
{
    struct ntasi_cs42l84_write tmp[12];
    size_t n = 0u;
    uint8_t vol_lsb = 0u;
    uint8_t vol_msb = 0u;
    int rc;

    if (out == NULL || out_count == NULL)
        return NTASI_CS42L84_ERR_ARGUMENT;

    ntasi_t8152_cs42l84_dac_vol_regs(dac_vol_half_db, &vol_lsb, &vol_msb);

    rc = cs_emit(tmp, 12u, &n, NTASI_CS42L84_REG_DACA_VOL_LSB, 0xFFu, vol_lsb);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 12u, &n, NTASI_CS42L84_REG_DACA_VOL_MSB, 0xFFu, vol_msb);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 12u, &n, NTASI_CS42L84_REG_DACB_VOL_LSB, 0xFFu, vol_lsb);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 12u, &n, NTASI_CS42L84_REG_DACB_VOL_MSB, 0xFFu, vol_msb);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 12u, &n, NTASI_CS42L84_REG_BUS_DAC_SRC, 0xFFu, 0xEDu);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 12u, &n, NTASI_CS42L84_REG_ASP_RX_EN, 0xFFu,
                 NTASI_CS42L84_ASP_RX_EN_CH12);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 12u, &n, NTASI_CS42L84_REG_MSM_BLOCK_EN2,
                 NTASI_CS42L84_MSM_BLOCK_EN2_DAC, NTASI_CS42L84_MSM_BLOCK_EN2_DAC);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 12u, &n, NTASI_CS42L84_REG_DAC_CTL1,
                 NTASI_CS42L84_DAC_CTL1_UNMUTE, NTASI_CS42L84_DAC_CTL1_UNMUTE);
    if (rc != NTASI_CS42L84_OK) return rc;

    rc = ntasi_t8152_cs42l84_audit_script(tmp, n);
    if (rc != NTASI_CS42L84_OK) return rc;

    if (n > capacity)
        return NTASI_CS42L84_ERR_CAPACITY;
    memcpy(out, tmp, n * sizeof(tmp[0]));
    *out_count = n;
    return NTASI_CS42L84_OK;
}

int ntasi_t8152_cs42l84_build_playback_stop(struct ntasi_cs42l84_write *out,
                                            size_t capacity, size_t *out_count)
{
    struct ntasi_cs42l84_write tmp[4];
    size_t n = 0u;
    int rc;

    if (out == NULL || out_count == NULL)
        return NTASI_CS42L84_ERR_ARGUMENT;

    rc = cs_emit(tmp, 4u, &n, NTASI_CS42L84_REG_DAC_CTL1,
                 NTASI_CS42L84_DAC_CTL1_UNMUTE, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 4u, &n, NTASI_CS42L84_REG_ASP_RX_EN, 0xFFu, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 4u, &n, NTASI_CS42L84_REG_MSM_BLOCK_EN2,
                 NTASI_CS42L84_MSM_BLOCK_EN2_DAC, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;

    if (n > capacity)
        return NTASI_CS42L84_ERR_CAPACITY;
    memcpy(out, tmp, n * sizeof(tmp[0]));
    *out_count = n;
    return NTASI_CS42L84_OK;
}

int ntasi_t8152_cs42l84_build_capture_start(uint8_t pga_gain, uint8_t preamp_gain,
                                            bool hpf_enable,
                                            struct ntasi_cs42l84_write *out,
                                            size_t capacity, size_t *out_count)
{
    struct ntasi_cs42l84_write tmp[8];
    size_t n = 0u;
    uint8_t pga = (pga_gain > NTASI_CS42L84_ADC_PGA_GAIN_MAX)
                      ? (uint8_t)NTASI_CS42L84_ADC_PGA_GAIN_MAX
                      : pga_gain;
    uint8_t pre = (preamp_gain > NTASI_CS42L84_ADC_PREAMP_GAIN_MAX)
                      ? (uint8_t)NTASI_CS42L84_ADC_PREAMP_GAIN_MAX
                      : preamp_gain;
    int rc;

    if (out == NULL || out_count == NULL)
        return NTASI_CS42L84_ERR_ARGUMENT;

    rc = cs_emit(tmp, 8u, &n, NTASI_CS42L84_REG_ADC_CTL1,
                 (uint8_t)(NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_MASK |
                           NTASI_CS42L84_ADC_CTL1_PGA_GAIN_MASK),
                 (uint8_t)((pre << NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_SHIFT) | pga));
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 8u, &n, NTASI_CS42L84_REG_ADC_CTL4,
                 NTASI_CS42L84_ADC_CTL4_HPF_EN,
                 hpf_enable ? NTASI_CS42L84_ADC_CTL4_HPF_EN : 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 8u, &n, NTASI_CS42L84_REG_BUS_ASP_TX_SRC, 0xFFu,
                 NTASI_CS42L84_SRC_ADC);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 8u, &n, NTASI_CS42L84_REG_MSM_BLOCK_EN2,
                 NTASI_CS42L84_MSM_BLOCK_EN2_ADC, NTASI_CS42L84_MSM_BLOCK_EN2_ADC);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 8u, &n, NTASI_CS42L84_REG_ASP_TX_EN, 0xFFu,
                 NTASI_CS42L84_ASP_TX_EN_CH1);
    if (rc != NTASI_CS42L84_OK) return rc;

    if (n > capacity)
        return NTASI_CS42L84_ERR_CAPACITY;
    memcpy(out, tmp, n * sizeof(tmp[0]));
    *out_count = n;
    return NTASI_CS42L84_OK;
}

int ntasi_t8152_cs42l84_build_capture_stop(struct ntasi_cs42l84_write *out,
                                           size_t capacity, size_t *out_count)
{
    struct ntasi_cs42l84_write tmp[4];
    size_t n = 0u;
    int rc;

    if (out == NULL || out_count == NULL)
        return NTASI_CS42L84_ERR_ARGUMENT;

    rc = cs_emit(tmp, 4u, &n, NTASI_CS42L84_REG_ASP_TX_EN, 0xFFu, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;
    rc = cs_emit(tmp, 4u, &n, NTASI_CS42L84_REG_MSM_BLOCK_EN2,
                 NTASI_CS42L84_MSM_BLOCK_EN2_ADC, 0x00u);
    if (rc != NTASI_CS42L84_OK) return rc;

    if (n > capacity)
        return NTASI_CS42L84_ERR_CAPACITY;
    memcpy(out, tmp, n * sizeof(tmp[0]));
    *out_count = n;
    return NTASI_CS42L84_OK;
}

/* ======================================================================== */
/*  Pure-Integer Sample Converters (ZERO FPU / NEON)                        */
/* ======================================================================== */

int32_t ntasi_t8152_f32bits_to_s32(uint32_t f32_bits)
{
    uint32_t sign = f32_bits >> 31;
    uint32_t exp_raw = (f32_bits >> 23) & 0xFFu;
    uint32_t frac = f32_bits & 0x7FFFFFu;
    int32_t exp;
    uint32_t mant;
    uint32_t mag;

    /* Zero / subnormal -> 0 (well below 2^-31). */
    if (exp_raw == 0u)
        return 0;
    /* NaN -> 0; Inf -> saturate. */
    if (exp_raw == 0xFFu) {
        if (frac != 0u)
            return 0;
        return sign ? INT32_MIN : INT32_MAX;
    }

    exp = (int32_t)exp_raw - 127;
    /* >= 1.0 or <= -1.0 -> saturate to INT32_MAX / INT32_MIN. */
    if (exp >= 0)
        return sign ? INT32_MIN : INT32_MAX;
    /* < 2^-31 -> rounds to 0. */
    if (exp < -31)
        return 0;

    /* Value is (1.frac) * 2^exp. Scale by 2^31: mantissa (24 bits, bit 23 = 1)
     * represents (1.frac) * 2^23, so shift = 31 - 23 + exp = 8 + exp. */
    mant = 0x800000u | frac;
    if (8 + exp >= 0) {
        mag = mant << (unsigned int)(8 + exp);
    } else {
        mag = mant >> (unsigned int)(-(8 + exp));
    }

    if (sign != 0u) {
        if (mag >= 0x80000000u)
            return INT32_MIN;
        return -(int32_t)mag;
    }
    if (mag >= 0x80000000u)
        return INT32_MAX;
    return (int32_t)mag;
}

int16_t ntasi_t8152_f32bits_to_s16(uint32_t f32_bits)
{
    int32_t s32 = ntasi_t8152_f32bits_to_s32(f32_bits);
    return (int16_t)(s32 >> 16);
}

void ntasi_t8152_convert_hpai_frames(const uint32_t *src_3ch_f32, uint8_t *dst,
                                     size_t frames, uint32_t dst_channels,
                                     uint32_t dst_bits, bool dst_is_float)
{
    size_t f;

    if (src_3ch_f32 == NULL || dst == NULL || frames == 0u)
        return;

    if (dst_channels == 3u && dst_bits == 32u && dst_is_float) {
        memcpy(dst, src_3ch_f32, frames * 3u * sizeof(uint32_t));
        return;
    }

    if (dst_channels == 2u && dst_bits == 32u && dst_is_float) {
        uint32_t *out = (uint32_t *)dst;
        for (f = 0u; f < frames; f++) {
            out[f * 2u + 0u] = src_3ch_f32[f * 3u + 0u];
            out[f * 2u + 1u] = src_3ch_f32[f * 3u + 1u];
        }
        return;
    }

    if (dst_channels == 2u && dst_bits == 32u && !dst_is_float) {
        int32_t *out = (int32_t *)dst;
        for (f = 0u; f < frames; f++) {
            out[f * 2u + 0u] = ntasi_t8152_f32bits_to_s32(src_3ch_f32[f * 3u + 0u]);
            out[f * 2u + 1u] = ntasi_t8152_f32bits_to_s32(src_3ch_f32[f * 3u + 1u]);
        }
        return;
    }

    if (dst_channels == 2u && dst_bits == 16u && !dst_is_float) {
        int16_t *out = (int16_t *)dst;
        for (f = 0u; f < frames; f++) {
            out[f * 2u + 0u] = ntasi_t8152_f32bits_to_s16(src_3ch_f32[f * 3u + 0u]);
            out[f * 2u + 1u] = ntasi_t8152_f32bits_to_s16(src_3ch_f32[f * 3u + 1u]);
        }
    }
}

void ntasi_t8152_convert_cin_frames(const int32_t *src_1ch_s32, uint8_t *dst,
                                    size_t frames, uint32_t dst_bits)
{
    size_t f;

    if (src_1ch_s32 == NULL || dst == NULL || frames == 0u)
        return;

    if (dst_bits == 32u) {
        memcpy(dst, src_1ch_s32, frames * sizeof(int32_t));
    } else if (dst_bits == 24u) {
        for (f = 0u; f < frames; f++) {
            uint32_t u = (uint32_t)src_1ch_s32[f];
            dst[f * 3u + 0u] = (uint8_t)((u >> 8) & 0xFFu);
            dst[f * 3u + 1u] = (uint8_t)((u >> 16) & 0xFFu);
            dst[f * 3u + 2u] = (uint8_t)((u >> 24) & 0xFFu);
        }
    } else if (dst_bits == 16u) {
        int16_t *out = (int16_t *)dst;
        for (f = 0u; f < frames; f++) {
            out[f] = (int16_t)(src_1ch_s32[f] >> 16);
        }
    }
}

static int32_t read_pcm_sample_s32(const uint8_t *src, size_t sample_idx, uint32_t bits)
{
    if (bits == 32u) {
        return (int32_t)get32(src, sample_idx * 4u);
    }
    if (bits == 24u) {
        size_t off = sample_idx * 3u;
        uint32_t v = ((uint32_t)src[off + 0u] << 8) |
                     ((uint32_t)src[off + 1u] << 16) |
                     ((uint32_t)src[off + 2u] << 24);
        return (int32_t)v;
    }
    if (bits == 16u) {
        size_t off = sample_idx * 2u;
        uint32_t v = ((uint32_t)src[off + 0u] << 16) |
                     ((uint32_t)src[off + 1u] << 24);
        return (int32_t)v;
    }
    return 0;
}

/*
 * The AOP-run serializers take S24_LE: a 24-bit sample in the LOW three bytes
 * of each 32-bit word (Linux t8152_aop_audio.rs FORMATS, for the T8142, T6050
 * and T8152 configurations alike). An MSB-aligned word puts the sample's low
 * bits on the wire as its top bits: wideband, near-full-scale noise from any
 * non-silent input (J813 0.1.342.861: the speaker sense measured ~58 mV rms
 * of noise at the -40 dB ceiling while the render was quiet). Emit the
 * sample's top 24 bits, sign-extended. If a serializer were MSB-aligned
 * after all, this reads 48 dB quiet, never loud.
 */
static int32_t s32_to_s24_word(int32_t v)
{
    return v >> 8; /* arithmetic: sign-extended S24 in the low 24 bits */
}

void ntasi_t8152_convert_to_cout_frames(const uint8_t *src, int32_t *dst_2ch_s32,
                                        size_t frames, uint32_t src_bits)
{
    size_t f;

    if (src == NULL || dst_2ch_s32 == NULL || frames == 0u)
        return;

    for (f = 0u; f < frames; f++) {
        dst_2ch_s32[f * 2u + 0u] =
            s32_to_s24_word(read_pcm_sample_s32(src, f * 2u + 0u, src_bits));
        dst_2ch_s32[f * 2u + 1u] =
            s32_to_s24_word(read_pcm_sample_s32(src, f * 2u + 1u, src_bits));
    }
}

int32_t ntasi_t8152_s24_word_value(int32_t word)
{
    /* What the serializer sends: the low 24 bits, sign-extended. */
    return (int32_t)((uint32_t)word << 8) >> 8;
}

void ntasi_t8152_convert_to_spkr_frames(const uint8_t *src, int32_t *dst_6ch_s32,
                                        size_t frames, uint32_t src_bits)
{
    size_t f;

    if (src == NULL || dst_6ch_s32 == NULL || frames == 0u)
        return;

    for (f = 0u; f < frames; f++) {
        int32_t left = s32_to_s24_word(read_pcm_sample_s32(src, f * 2u + 0u, src_bits));
        int32_t right = s32_to_s24_word(read_pcm_sample_s32(src, f * 2u + 1u, src_bits));
        size_t base = f * 6u;

        /* J804 TDM slot order: LW1(0), RW1(1), LW2(2), RW2(3), LT(4), RT(5). */
        dst_6ch_s32[base + 0u] = left;
        dst_6ch_s32[base + 1u] = right;
        dst_6ch_s32[base + 2u] = left;
        dst_6ch_s32[base + 3u] = right;
        dst_6ch_s32[base + 4u] = left;
        dst_6ch_s32[base + 5u] = right;
    }
}

/* ======================================================================== */
/*  Render Packet Flow-Control Verdict                                      */
/* ======================================================================== */

enum ntasi_t8152_render_packet_verdict
ntasi_t8152_render_packet_verdict(uint32_t current_packet, uint32_t packet_count,
                                  bool eos_seen, uint32_t client_packet, uint32_t flags)
{
    int32_t delta;

    if ((flags & ~NTASI_T8152_RENDER_PACKET_FLAG_EOS) != 0u)
        return NTASI_T8152_RPACKET_BAD_FLAGS;
    if (eos_seen)
        return NTASI_T8152_RPACKET_AFTER_EOS;
    if (packet_count == 0u)
        return NTASI_T8152_RPACKET_OVERRUN;

    /* Signed 32-bit difference handles 32-bit monotonic wrap cleanly. */
    delta = (int32_t)(client_packet - current_packet);
    if (delta < 0)
        return NTASI_T8152_RPACKET_LATE;
    if ((uint32_t)delta >= packet_count)
        return NTASI_T8152_RPACKET_OVERRUN;
    return NTASI_T8152_RPACKET_OK;
}

uint32_t ntasi_t8152_render_next_chunk(const struct ntasi_t8152_render_cursor *c,
                                       uint32_t max_frames, bool *silence)
{
    uint32_t in_packet;
    uint32_t avail;
    uint32_t frames;

    if (silence != NULL)
        *silence = false;
    if (c == NULL || silence == NULL || c->packet_count == 0u || c->packet_size == 0u ||
        c->frame_bytes == 0u || (c->packet_size % c->frame_bytes) != 0u)
        return 0u;

    in_packet = c->byte_offset % c->packet_size;
    avail = c->packet_size - in_packet;

    if (c->eos_seen) {
        int32_t past = (int32_t)(c->current_packet - c->eos_packet);
        if (past > 0)
            return 0u;                       /* the stream has ended */
        if (past == 0)
            avail = (in_packet < c->eos_length) ? (c->eos_length - in_packet) : 0u;
    }

    /* Packet mode and this packet not released yet: play silence, keep time. */
    if (c->client_packet_valid &&
        (int32_t)(c->current_packet - c->last_client_packet) > 0)
        *silence = true;

    frames = avail / c->frame_bytes;
    return (frames < max_frames) ? frames : max_frames;
}
