/* SPDX-License-Identifier: MIT */
/*
 * The J414s render stream and the register plans that configure it.
 * See AppleMcaRenderCore.h for provenance, for the authorisation rule, and for
 * why one DMA adapter register serves both directions of this link.
 */

#include "AppleMcaRenderCore.h"

/*
 * VERIFIED, from the pinned live ADT capture.
 *
 * /arm-io/mca0/mca0a/audio-speaker: TX mask 0x3f, 6 channels, 24-bit TX sample
 * width, dma-channel id 40 -> ADMAC 0.  The link's bclk_ratio is 256
 * (NTASI_MCA_J414S_BCLK_RATIO_SECONDARY) and MACAUDIO_SLOTWIDTH is 32, so the
 * transmit frame is eight 32-bit slots and mask 0x3f selects the first six.
 *
 * ASSUMED, and flagged: that the six amplifiers occupy slots 0..5 in the order
 * given by ntasi_tas2764_j414s_amps[]'s tx_slot field (LW1=0, RW1=1, LT=2,
 * RT=3, LW2=4, RW2=5).  That ordering is not a guess -- it is the amplifiers'
 * own TDM_CFG receive-slot programming, which this driver writes -- but the
 * *pairing* of a slot to a physical transducer rests on the ADT node names.
 * ntasi_mca_render_map_stereo_to_amps() is written so the assumption is one
 * table, and a host test pins it against the speaker-safety configuration's
 * is_chan/2 numbering, which is an independent source for the same order.
 */
const struct ntasi_mca_render_desc ntasi_mca_j414s_render = {
    /* .name */ "speakers",
    /* .cluster */ NTASI_MCA_J414S_SPEAKER_CLUSTER_LEFT, /* 0 -- all six */
    /* .unit_b */ false,
    /* .admac_channel */ 0u,
    /* .channels */ 6u,
    /* .slot_mask */ 0x3Fu,
    /* .sample_bits */ 24u,
    /* .slot_width */ NTASI_MCA_J414S_SLOT_WIDTH, /* 32 */
    /* .bclk_ratio */ NTASI_MCA_J414S_BCLK_RATIO_SECONDARY, /* 256 */
    /* .default_rate */ 48000u,
    /* .internal_bclk_loopback */ true,
};

const struct ntasi_mca_render_desc ntasi_mca_headphone_render = {
    /* .name */ "headphones",
    /* .cluster */ NTASI_MCA_J414S_JACK_CLUSTER, /* 2 */
    /* .unit_b */ false,                          /* TXA (0x300) */
    /* .admac_channel */ 8u,                      /* 4*2 + 2*0 + 0 */
    /* .channels */ 2u,
    /* .slot_mask */ 0x03u,
    /* .sample_bits */ 32u,
    /* .slot_width */ 32u,
    /* .bclk_ratio */ 64u,
    /* .default_rate */ 48000u,
    /* .internal_bclk_loopback */ false,
};

/* ------------------------------------------------------- authorisation -- */

#define MCA_HEADPHONE_AUTH_MAGIC UINT32_C(0x4d434148)

int ntasi_mca_render_authorise_headphones(bool route_ready,
                                          struct ntasi_mca_render_auth *out)
{
    if (out == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }

    out->magic = route_ready ? MCA_HEADPHONE_AUTH_MAGIC : 0u;
    out->minted_100ns = 0u;
    return route_ready ? NTASI_MCA_RENDER_OK : NTASI_MCA_RENDER_ERR_UNAUTHORISED;
}

int ntasi_mca_render_authorise(const struct ntasi_spksafe_supervisor *sup,
                               uint64_t now_100ns,
                               struct ntasi_mca_render_auth *out)
{
    if (out == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }

    /*
     * Clear FIRST, unconditionally.  Every path below either leaves this in
     * place or overwrites it with a live token, so a caller that ignores the
     * return value is left holding something that authorises nothing.
     */
    out->magic = 0u;
    out->minted_100ns = 0u;

    if (sup == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    if (!ntasi_spksafe_render_permitted(sup, now_100ns)) {
        return NTASI_MCA_RENDER_ERR_UNAUTHORISED;
    }

    out->magic = NTASI_MCA_RENDER_AUTH_MAGIC;
    out->minted_100ns = now_100ns;
    return NTASI_MCA_RENDER_OK;
}

bool ntasi_mca_render_auth_valid(const struct ntasi_mca_render_auth *auth,
                                 uint64_t now_100ns)
{
    if (auth == NULL || auth->magic != NTASI_MCA_RENDER_AUTH_MAGIC) {
        return false;
    }
    /* A token from the future is a clock that went backwards; refuse it rather
     * than treating it as fresh. */
    if (now_100ns < auth->minted_100ns) {
        return false;
    }
    return (now_100ns - auth->minted_100ns) <= NTASI_MCA_RENDER_AUTH_TTL_100NS;
}

/*
 * Every builder starts with this.  The token has no expiry check against a
 * caller-supplied `now` here on purpose: a builder does not know the time, and
 * inventing one would let a caller pass a convenient value.  Freshness is
 * checked where it matters -- ntasi_mca_render_auth_valid() at the DMA refill
 * and SERDES-enable sites in the driver, which do have a clock.  What the
 * builders enforce is that a token exists at all, which is what stops a plan
 * being produced by code that never consulted the supervisor.
 */
static int render_auth_check(struct ntasi_mca_render_auth auth,
                             const struct ntasi_mca_render_desc *d)
{
    uint32_t expected = (d == &ntasi_mca_headphone_render)
                            ? MCA_HEADPHONE_AUTH_MAGIC
                            : NTASI_MCA_RENDER_AUTH_MAGIC;

    return (auth.magic == expected)
               ? NTASI_MCA_RENDER_OK
               : NTASI_MCA_RENDER_ERR_UNAUTHORISED;
}

/* ------------------------------------------------------------- helpers -- */

static int render_emit(ntasi_mca_render_write *out, size_t capacity,
                       size_t *count, uint32_t offset, uint32_t mask,
                       uint32_t value)
{
    if (out == NULL || count == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    if (*count >= capacity) {
        return NTASI_MCA_RENDER_ERR_CAPACITY;
    }
    out[*count].offset = offset;
    out[*count].mask = mask;
    out[*count].value = value & mask;
    (*count)++;
    return NTASI_MCA_RENDER_OK;
}

#define EMIT(offset, mask, value)                                              \
    do {                                                                       \
        int rc_ = render_emit(out, capacity, &n, (uint32_t)(offset),           \
                              (uint32_t)(mask), (uint32_t)(value));            \
        if (rc_ != NTASI_MCA_RENDER_OK) {                                      \
            return rc_;                                                        \
        }                                                                      \
    } while (0)

uint32_t ntasi_mca_render_serdes_offset(const struct ntasi_mca_render_desc *d)
{
    if (d == NULL) {
        return 0u;
    }
    return d->unit_b ? NTASI_MCA_CLUSTER_TXB_OFF : NTASI_MCA_CLUSTER_TXA_OFF;
}

uint32_t ntasi_mca_render_slots(const struct ntasi_mca_render_desc *d)
{
    if (d == NULL || d->slot_width == 0u) {
        return 0u;
    }
    return d->bclk_ratio / d->slot_width;
}

uint32_t ntasi_mca_render_admac_word_bytes(const struct ntasi_mca_render_desc *d)
{
    if (d == NULL) {
        return 0u;
    }
    /*
     * The SERDES takes `sample_bits` valid bits inside a `slot_width` slot and
     * the DMA adapter's TX_LSB_PAD absorbs the difference, so memory always
     * carries whole slot-width words.  For this link that is 4 bytes per
     * sample even though only 24 bits are meaningful.
     */
    return d->slot_width / 8u;
}

uint32_t ntasi_mca_render_frame_bytes(const struct ntasi_mca_render_desc *d)
{
    if (d == NULL) {
        return 0u;
    }
    return d->channels * ntasi_mca_render_admac_word_bytes(d);
}

int ntasi_mca_render_validate(const struct ntasi_mca_render_desc *d)
{
    uint32_t derived;
    uint32_t slots;
    uint32_t popcount = 0;
    uint32_t mask;

    if (d == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }

    /* The channel number is not taken on trust: re-derive it.  `is_rx` false. */
    derived = ntasi_admac_mca_channel(d->cluster, d->unit_b, false);
    if (derived != d->admac_channel) {
        return NTASI_MCA_RENDER_ERR_DIRECTION;
    }
    /* The mirror image of the capture core's check, and the reason neither file
     * can build the other's plan. */
    if (ntasi_admac_chan_direction(d->admac_channel) != NTASI_ADMAC_MEM_TO_DEV) {
        return NTASI_MCA_RENDER_ERR_DIRECTION;
    }
    if (d->admac_channel >= NTASI_ADMAC_T6020_CHANNELS) {
        return NTASI_MCA_RENDER_ERR_DIRECTION;
    }
    if (d->cluster >= NTASI_MCA_T6020_CLUSTER_COUNT) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }

    if (d->sample_bits != 16u && d->sample_bits != 20u && d->sample_bits != 24u &&
        d->sample_bits != 32u) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (d->slot_width != 16u && d->slot_width != 20u && d->slot_width != 24u &&
        d->slot_width != 32u) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (d->sample_bits > d->slot_width) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }

    slots = ntasi_mca_render_slots(d);
    if (slots == 0u || slots * d->slot_width != d->bclk_ratio) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    /* SERDES_CONF.NCHANS is four bits. */
    if (slots > 16u) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }

    for (mask = d->slot_mask; mask != 0u; mask &= mask - 1u) {
        popcount++;
    }
    if (popcount != d->channels) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (d->channels > slots) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (slots < 32u && (d->slot_mask >> slots) != 0u) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }

    /*
     * The number of amplifiers is not negotiable: the thermal supervisor models
     * exactly NTASI_SPKSAFE_SPEAKER_COUNT of them, and a render stream with a
     * different channel count would drive transducers the model does not know
     * about.
     */
    if (d != &ntasi_mca_headphone_render &&
        d->channels != NTASI_SPKSAFE_SPEAKER_COUNT) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }

    return NTASI_MCA_RENDER_OK;
}

int ntasi_mca_render_validate_against_sense(const struct ntasi_mca_render_desc *r,
                                            const struct ntasi_mca_capture_desc *s)
{
    int rc;

    if (r == NULL || s == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    rc = ntasi_mca_render_validate(r);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }
    if (ntasi_mca_capture_validate(s) != NTASI_MCA_CAPTURE_OK) {
        return NTASI_MCA_RENDER_ERR_LINK_MISMATCH;
    }

    /* Same physical link means same cluster and same unit... */
    if (r->cluster != s->cluster || r->unit_b != s->unit_b) {
        return NTASI_MCA_RENDER_ERR_LINK_MISMATCH;
    }
    /* ...which makes the ADMAC channels an adjacent even/odd pair. */
    if (s->admac_channel != r->admac_channel + 1u) {
        return NTASI_MCA_RENDER_ERR_LINK_MISMATCH;
    }
    /*
     * One bit clock, one frame rate.  These two descriptors name the two
     * halves of a single physical bus, so a disagreement is not a preference
     * to reconcile, it is impossible.
     *
     * Note what internal-bclk-loopback does NOT mean here.  Both directions
     * are programmed with SERDES_CONF.SYNC_SEL = cluster + 1, which is the
     * cluster's own syncgen -- mca.c:443-444 does that unconditionally, for
     * receive and transmit alike.  The receive side is therefore clocked by
     * the syncgen, not by the transmit SERDES, and capture runs perfectly well
     * with the transmit unit disabled.
     *
     * That is load-bearing rather than trivia: the I/V sense capture has to
     * arm the thermal supervisor BEFORE any render stream may start, and if
     * receive genuinely depended on transmit the two would deadlock on each
     * other and bring-up phase 1 could not exist.
     */
    if (r->bclk_ratio != s->bclk_ratio) {
        return NTASI_MCA_RENDER_ERR_LINK_MISMATCH;
    }
    if (r->default_rate != s->default_rate) {
        return NTASI_MCA_RENDER_ERR_LINK_MISMATCH;
    }
    if (!r->internal_bclk_loopback || !s->internal_bclk_loopback) {
        return NTASI_MCA_RENDER_ERR_LINK_MISMATCH;
    }
    /* The sense stream must carry two channels per amplifier. */
    if (s->channels != r->channels * 2u) {
        return NTASI_MCA_RENDER_ERR_LINK_MISMATCH;
    }

    return NTASI_MCA_RENDER_OK;
}

/* --------------------------------------------------------------- plans -- */

int ntasi_mca_render_build_serdes_plan(struct ntasi_mca_render_auth auth,
                                       const struct ntasi_mca_render_desc *d,
                                       ntasi_mca_render_write *out,
                                       size_t capacity, size_t *out_count)
{
    uint32_t unit;
    uint32_t conf_mask = 0;
    uint32_t conf_value = 0;
    uint32_t slotmask[4];
    size_t n = 0;
    int rc;

    rc = render_auth_check(auth, d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }
    if (d == NULL || out == NULL || out_count == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    rc = ntasi_mca_render_validate(d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }

    unit = ntasi_mca_render_serdes_offset(d);

    if (ntasi_mca_serdes_conf(d->cluster, ntasi_mca_render_slots(d), d->slot_width,
                              true, &conf_mask, &conf_value) != NTASI_MCA_OK) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (d == &ntasi_mca_headphone_render) {
        /* Clear BCLK_POL for I2S IB_IF framing expected by CS42L84. */
        conf_mask |= NTASI_MCA_SERDES_CONF_BCLK_POL;
    }
    EMIT(unit + NTASI_MCA_REG_TX_SERDES_CONF, conf_mask, conf_value);

    /* BITSTART = 1 is the I2S value; mca_fe_set_fmt() writes the same to both
     * units and this link's format is I2S | CBC_CFC | GATED | IB_IF. */
    EMIT(unit + NTASI_MCA_REG_TX_SERDES_BITSTART, 0xFFFFFFFFu, 1u);

    /* Four words, unlike RX's two.  Words 0 and 2 are all-ones; word 1 is the
     * cropped mask inverted and word 3 the raw mask inverted. */
    ntasi_mca_tx_slotmask_words(d->slot_mask, d->channels, slotmask);
    EMIT(unit + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0x0u, 0xFFFFFFFFu, slotmask[0]);
    EMIT(unit + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0x4u, 0xFFFFFFFFu, slotmask[1]);
    EMIT(unit + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0x8u, 0xFFFFFFFFu, slotmask[2]);
    EMIT(unit + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0xCu, 0xFFFFFFFFu, slotmask[3]);

    *out_count = n;
    return NTASI_MCA_RENDER_OK;
}

int ntasi_mca_render_build_port_clocks_plan(struct ntasi_mca_render_auth auth,
                                           const struct ntasi_mca_render_desc *d,
                                           ntasi_mca_render_write *out,
                                           size_t capacity, size_t *out_count)
{
    uint32_t data_sel = 0;
    uint32_t clock_sel = 0;
    size_t n = 0;
    int rc;

    rc = render_auth_check(auth, d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }
    if (d == NULL || out == NULL || out_count == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    rc = ntasi_mca_render_validate(d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }
    /* TXB has no PORT_DATA_SEL encoding in mca.c; only unit A drives a port. */
    if (d->unit_b) {
        return NTASI_MCA_RENDER_ERR_DIRECTION;
    }

    if (ntasi_mca_port_data_sel_txa(d->cluster, &data_sel) != NTASI_MCA_OK) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (ntasi_mca_port_clock_sel(d->cluster, &clock_sel) != NTASI_MCA_OK) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }

    EMIT(NTASI_MCA_REG_PORT_DATA_SEL, 0xFFFFFFFFu, data_sel);
    EMIT(NTASI_MCA_REG_PORT_CLOCK_SEL, NTASI_MCA_PORT_CLOCK_SEL_MASK, clock_sel);
    /*
     * CLOCKS only, and the mask says so: TX_DATA is outside it, so replaying
     * this plan can neither set that bit nor clear one that is already set.
     * ntasi_mca_render_build_port_connect() is the only function that touches
     * it.
     */
    EMIT(NTASI_MCA_REG_PORT_ENABLES, NTASI_MCA_PORT_ENABLES_CLOCKS,
         NTASI_MCA_PORT_ENABLES_CLOCKS);

    *out_count = n;
    return NTASI_MCA_RENDER_OK;
}

int ntasi_mca_render_build_port_connect(struct ntasi_mca_render_auth auth,
                                        const struct ntasi_mca_render_desc *d,
                                        ntasi_mca_render_write *out)
{
    int rc;

    rc = render_auth_check(auth, d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }
    if (d == NULL || out == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    rc = ntasi_mca_render_validate(d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }
    if (d->unit_b) {
        return NTASI_MCA_RENDER_ERR_DIRECTION;
    }

    /*
     * The whole function.  One register, one bit, and the exact inverse of
     * ntasi_mca_render_build_port_disable() below.
     */
    out->offset = NTASI_MCA_REG_PORT_ENABLES;
    out->mask = NTASI_MCA_PORT_ENABLES_TX_DATA;
    out->value = NTASI_MCA_PORT_ENABLES_TX_DATA;
    return NTASI_MCA_RENDER_OK;
}

void ntasi_mca_render_build_port_disable(const struct ntasi_mca_render_desc *d,
                                         ntasi_mca_render_write *out)
{
    (void)d;
    if (out == NULL) {
        return;
    }
    /* No token, on purpose: silencing the amplifiers must never depend on
     * being permitted to drive them. */
    out->offset = NTASI_MCA_REG_PORT_ENABLES;
    out->mask = NTASI_MCA_PORT_ENABLES_TX_DATA;
    out->value = 0u;
}

int ntasi_mca_render_dma_adapter_duplex(const struct ntasi_mca_render_desc *r,
                                        const struct ntasi_mca_capture_desc *s,
                                        uint32_t *out_offset, uint32_t *out_value)
{
    uint32_t tx_pad;
    uint32_t rx_pad;
    uint32_t tx_nch;
    uint32_t rx_nch;
    uint32_t nchans_ceiled;
    int rc;

    if (r == NULL || s == NULL || out_offset == NULL || out_value == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    rc = ntasi_mca_render_validate_against_sense(r, s);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }
    if (r->unit_b) {
        return NTASI_MCA_RENDER_ERR_DIRECTION;
    }

    /*
     * mca.c:674, applied independently per direction.  This is the whole point
     * of the function: TX is 24-bit so its pad is 8, RX is 16-bit so its pad is
     * 16, and they live in different fields of the same register.  Computing
     * both from one width -- which ntasi_mca_dma_adapter_value() does -- would
     * put pad 8 in the RX field and shift every I/V sense sample left by eight
     * bits, multiplying the thermal model's measured power by 65536 or, worse,
     * saturating it into nonsense.
     */
    tx_pad = 32u - r->sample_bits;
    rx_pad = 32u - s->sample_bits;

    tx_nch = (r->channels > 4u) ? 4u : r->channels;
    rx_nch = (s->channels > 4u) ? 4u : s->channels;
    nchans_ceiled = (tx_nch > rx_nch) ? tx_nch : rx_nch;

    *out_value = ((nchans_ceiled << 20) & NTASI_MCA_DMA_ADAPTER_NCHANS_MASK) |
                 ((0x2u << 5) & NTASI_MCA_DMA_ADAPTER_TX_NCHANS_MASK) |
                 ((0x2u << 13) & NTASI_MCA_DMA_ADAPTER_RX_NCHANS_MASK) |
                 ((tx_pad << 0) & NTASI_MCA_DMA_ADAPTER_TX_LSB_PAD_MASK) |
                 ((rx_pad << 8) & NTASI_MCA_DMA_ADAPTER_RX_MSB_PAD_MASK);
    *out_offset = ntasi_mca_dma_adapter_a_offset(r->cluster);
    return NTASI_MCA_RENDER_OK;
}

int ntasi_mca_render_build_admac_plan(struct ntasi_mca_render_auth auth,
                                      const struct ntasi_mca_render_desc *d,
                                      uint32_t irq_index, uint32_t carveout,
                                      ntasi_mca_render_write *out,
                                      size_t capacity, size_t *out_count)
{
    uint32_t word_bytes;
    uint32_t frame_words;
    uint32_t bus_width = 0;
    uint32_t fifoctl = 0;
    uint32_t ch;
    size_t n = 0;
    int rc;

    rc = render_auth_check(auth, d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }
    if (d == NULL || out == NULL || out_count == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    if (irq_index >= NTASI_ADMAC_IRQ_NOUTPUTS) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    rc = ntasi_mca_render_validate(d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }

    ch = d->admac_channel;
    word_bytes = ntasi_mca_render_admac_word_bytes(d);
    frame_words = (d->channels < 4u) ? d->channels : 4u;
    if (frame_words == 3u) {
        frame_words = 2u;
    }

    if (ntasi_admac_bus_width_value(word_bytes, frame_words, &bus_width) !=
        NTASI_ADMAC_OK) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (ntasi_admac_fifoctl_value(word_bytes, &fifoctl) != NTASI_ADMAC_OK) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }

    EMIT(ntasi_admac_reg_chan_ctl(ch), 0xFFFFFFFFu, 0u);
    EMIT(ntasi_admac_reg_bus_width(ch), 0xFFFFFFFFu, bus_width);
    EMIT(ntasi_admac_reg_chan_fifoctl(ch), 0xFFFFFFFFu, fifoctl);
    EMIT(ntasi_admac_reg_chan_sram_carveout(ch), 0xFFFFFFFFu, carveout);
    EMIT(ntasi_admac_reg_chan_intstatus(ch, irq_index), 0xFFFFFFFFu,
         NTASI_ADMAC_STATUS_DESC_DONE | NTASI_ADMAC_STATUS_ERR);
    /* No interrupt by design; see AppleMcaCaptureCore.h. */
    EMIT(ntasi_admac_reg_chan_intmask(ch, irq_index), 0xFFFFFFFFu, 0u);

    *out_count = n;
    return NTASI_MCA_RENDER_OK;
}

int ntasi_mca_render_build_trigger_plan(struct ntasi_mca_render_auth auth,
                                        const struct ntasi_mca_render_desc *d,
                                        ntasi_mca_render_write *out,
                                        size_t capacity, size_t *out_count,
                                        size_t *out_rst_delay_after,
                                        size_t *out_settle_delay_after)
{
    uint32_t unit;
    uint32_t conf;
    size_t n = 0;
    int rc;

    rc = render_auth_check(auth, d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }
    if (d == NULL || out == NULL || out_count == NULL ||
        out_rst_delay_after == NULL || out_settle_delay_after == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    rc = ntasi_mca_render_validate(d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }

    unit = ntasi_mca_render_serdes_offset(d);
    conf = unit + NTASI_MCA_REG_TX_SERDES_CONF;

    EMIT(conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
         NTASI_MCA_EARLY_TRIGGER_SYNC_SEL_A << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
    EMIT(conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
         NTASI_MCA_EARLY_TRIGGER_SYNC_SEL_B << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
    EMIT(unit + NTASI_MCA_REG_SERDES_STATUS,
         NTASI_MCA_SERDES_STATUS_EN | NTASI_MCA_SERDES_STATUS_RST,
         NTASI_MCA_SERDES_STATUS_RST);
    *out_rst_delay_after = n;
    EMIT(conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
         NTASI_MCA_EARLY_TRIGGER_SYNC_SEL_A << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
    EMIT(conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
         (d->cluster + 1u) << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
    *out_settle_delay_after = n;

    *out_count = n;
    return NTASI_MCA_RENDER_OK;
}

int ntasi_mca_render_serdes_enable(struct ntasi_mca_render_auth auth,
                                   const struct ntasi_mca_render_desc *d,
                                   ntasi_mca_render_write *out)
{
    int rc;

    rc = render_auth_check(auth, d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }
    if (d == NULL || out == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    rc = ntasi_mca_render_validate(d);
    if (rc != NTASI_MCA_RENDER_OK) {
        return rc;
    }

    out->offset = ntasi_mca_render_serdes_offset(d) + NTASI_MCA_REG_SERDES_STATUS;
    out->mask = NTASI_MCA_SERDES_STATUS_EN;
    out->value = NTASI_MCA_SERDES_STATUS_EN;
    return NTASI_MCA_RENDER_OK;
}

void ntasi_mca_render_serdes_disable(const struct ntasi_mca_render_desc *d,
                                     ntasi_mca_render_write *out)
{
    if (d == NULL || out == NULL) {
        return;
    }
    out->offset = ntasi_mca_render_serdes_offset(d) + NTASI_MCA_REG_SERDES_STATUS;
    out->mask = NTASI_MCA_SERDES_STATUS_EN;
    out->value = 0u;
}

/* -------------------------------------------------------------- format -- */

int ntasi_mca_render_format_supported(uint32_t channels, uint32_t rate,
                                      uint32_t container_bits,
                                      uint32_t valid_bits)
{
    if (channels != NTASI_MCA_RENDER_ENDPOINT_CHANNELS) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    /*
     * One rate.  The sense stream shares this link's bit clock and the thermal
     * model's block size is expressed in frames, so a second rate would change
     * the model's time base without changing its constants.  Refuse rather
     * than substitute.
     */
    if (rate != NTASI_MCA_RENDER_ENDPOINT_RATE) {
        return NTASI_MCA_RENDER_ERR_RATE;
    }
    if (container_bits != NTASI_MCA_RENDER_ENDPOINT_CONTAINER) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (valid_bits != NTASI_MCA_RENDER_ENDPOINT_VALID) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    return NTASI_MCA_RENDER_OK;
}

/*
 * Slot order, from ntasi_tas2764_j414s_amps[]'s tx_slot field:
 *
 *   slot 0  Left Woofer 1    slot 1  Right Woofer 1
 *   slot 2  Left Tweeter     slot 3  Right Tweeter
 *   slot 4  Left Woofer 2    slot 5  Right Woofer 2
 *
 * Even slots are left, odd slots are right, and the slot index equals the
 * speaker index in ntasi_spksafe_j414s_speakers[] -- which is an independent
 * source for the same order, since that table's is_chan values are 0, 2, 4, 6,
 * 8, 10 and speakersafetyd numbers its channels imon_slot/2.  A host test pins
 * the two against each other so this comment cannot rot.
 */
int ntasi_mca_render_packet_verdict(uint32_t current_packet,
                                    uint32_t packet_count,
                                    bool eos_already_seen, uint32_t packet,
                                    uint32_t flags, bool current_started)
{
    uint32_t ahead;

    if (packet_count == 0u) {
        return NTASI_MCA_RENDER_PACKET_OVERRUN;
    }
    if ((flags & ~(uint32_t)NTASI_MCA_RENDER_PACKET_FLAG_EOS) != 0u) {
        return NTASI_MCA_RENDER_PACKET_BAD_FLAGS;
    }
    if (eos_already_seen) {
        return NTASI_MCA_RENDER_PACKET_AFTER_EOS;
    }

    /* Modulo 2^32, so the answer stays right across the counter's wrap. */
    ahead = packet - current_packet;

    if (ahead == 0u) {
        return current_started ? NTASI_MCA_RENDER_PACKET_LATE
                               : NTASI_MCA_RENDER_PACKET_OK;
    }
    if (ahead >= packet_count) {
        /*
         * Either genuinely too far ahead, or behind -- which wraps to a huge
         * difference and lands here.  Behind is reported as LATE rather than
         * OVERRUN because that is what it is; the split is by how far.
         */
        return (ahead > (uint32_t)0x80000000u)
                   ? NTASI_MCA_RENDER_PACKET_LATE
                   : NTASI_MCA_RENDER_PACKET_OVERRUN;
    }

    return NTASI_MCA_RENDER_PACKET_OK;
}

int ntasi_mca_render_slot_levels(const int32_t *frames, size_t frame_count,
                                 uint32_t channels, uint32_t *peak_out,
                                 uint64_t *energy_out)
{
    uint32_t channel;
    size_t frame;

    if (frames == NULL || peak_out == NULL || energy_out == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    if (channels == 0u || channels > NTASI_SPKSAFE_SPEAKER_COUNT) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (frame_count > (size_t)-1 / channels) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }

    for (channel = 0; channel < channels; channel++) {
        peak_out[channel] = 0u;
        energy_out[channel] = 0u;
    }

    for (frame = 0; frame < frame_count; frame++) {
        const int32_t *slot = &frames[frame * channels];

        for (channel = 0; channel < channels; channel++) {
            int32_t sample = slot[channel];
            /* Negate in 64 bits: INT32_MIN has no positive counterpart, and a
             * 32-bit negation of it wraps back to itself. */
            uint64_t magnitude = (sample < 0) ? (uint64_t)(-(int64_t)sample)
                                              : (uint64_t)sample;

            if (magnitude > (uint64_t)peak_out[channel]) {
                peak_out[channel] = (uint32_t)magnitude;
            }
            energy_out[channel] += magnitude;
        }
    }

    return NTASI_MCA_RENDER_OK;
}

int ntasi_mca_render_map_stereo_to_amps(const int32_t *in, size_t frames,
                                        int32_t *out, size_t out_capacity)
{
    size_t f;

    if (in == NULL || out == NULL) {
        return NTASI_MCA_RENDER_ERR_ARGUMENT;
    }
    if (frames > (size_t)-1 / NTASI_SPKSAFE_SPEAKER_COUNT) {
        return NTASI_MCA_RENDER_ERR_GEOMETRY;
    }
    if (out_capacity < frames * NTASI_SPKSAFE_SPEAKER_COUNT) {
        return NTASI_MCA_RENDER_ERR_CAPACITY;
    }

    for (f = 0; f < frames; f++) {
        int32_t left = in[f * 2u];
        int32_t right = in[f * 2u + 1u];
        size_t base = f * NTASI_SPKSAFE_SPEAKER_COUNT;
        size_t slot;

        for (slot = 0; slot < NTASI_SPKSAFE_SPEAKER_COUNT; slot++) {
            out[base + slot] = ((slot & 1u) == 0u) ? left : right;
        }
    }
    return NTASI_MCA_RENDER_OK;
}
