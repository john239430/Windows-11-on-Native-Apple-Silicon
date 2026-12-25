/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleMcaRenderCore.
 *
 * The point of this suite is not that the register values are plausible -- it
 * is that NOTHING in the render path can be built without a token minted by the
 * speaker-safety supervisor, and that turning the amplifiers OFF never needs
 * one.  Read AppleMcaRenderCore.h's banner first.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../AppleMcaCaptureCore.h"
#include "../AppleMcaRenderCore.h"
#include "../AppleSpeakerSafetyCore.h"
#include "../AppleTas2764Core.h"

static int g_failures;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                        \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
            g_failures++;                                                      \
        }                                                                      \
    } while (0)

#define MS_100NS(ms) ((uint64_t)(ms) * 10000u)

/* ------------------------------------------------------------------------ */
/*  A supervisor that is genuinely permitting output                        */
/* ------------------------------------------------------------------------ */

/*
 * Building one is deliberately awkward, because permitting output is
 * deliberately awkward: the supervisor must be initialised, fed
 * NTASI_SPKSAFE_ARM_MIN_BLOCKS blocks of sense data, armed, and still inside
 * its lease.  If this helper ever gets shorter, something has been weakened.
 */
static void feed_blocks(struct ntasi_spksafe_supervisor *sup, uint64_t *now,
                        unsigned int count)
{
    static int16_t frames[4096 * 12];
    unsigned int i;

    for (i = 0; i < count; i++) {
        *now += MS_100NS(85); /* 4096 frames at 48 kHz */
        (void)ntasi_spksafe_supervisor_on_sense_block(sup, *now, frames, 4096u,
                                                      48000u);
    }
}

static uint64_t make_permitting_supervisor(struct ntasi_spksafe_supervisor *sup)
{
    uint64_t now = MS_100NS(1000);

    ntasi_spksafe_supervisor_init(sup, &ntasi_spksafe_j414s_globals,
                                  ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_FLOOR, /* assume_hot */ false,
                                  now);
    feed_blocks(sup, &now, NTASI_SPKSAFE_ARM_MIN_BLOCKS);
    (void)ntasi_spksafe_supervisor_arm(sup, now);
    return now;
}

/* ------------------------------------------------------------------------ */

static void test_descriptor_and_topology(void)
{
    const struct ntasi_mca_render_desc *r = &ntasi_mca_j414s_render;

    CHECK(ntasi_mca_render_validate(r) == NTASI_MCA_RENDER_OK,
          "the shipped render descriptor must validate");

    CHECK(r->admac_channel == 0u, "ADMAC channel must be 0 (cluster 0, TXA)");
    CHECK((r->admac_channel & 1u) == 0u, "render channel must be even");
    CHECK(r->channels == NTASI_SPKSAFE_SPEAKER_COUNT,
          "render channel count must equal the number of modelled speakers");
    CHECK(ntasi_mca_render_serdes_offset(r) == NTASI_MCA_CLUSTER_TXA_OFF,
          "unit A means the TXA SERDES at 0x300");
    CHECK(ntasi_mca_render_slots(r) == 8u,
          "256 bit clocks / 32-bit slots == 8 slots");
    CHECK(ntasi_mca_render_admac_word_bytes(r) == 4u,
          "24 valid bits still occupy a 32-bit slot in memory");
    CHECK(ntasi_mca_render_frame_bytes(r) == 24u, "6 channels * 4 bytes");

    /* The render and sense descriptors are two halves of one link. */
    CHECK(ntasi_mca_render_validate_against_sense(
              r, &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE]) ==
              NTASI_MCA_RENDER_OK,
          "render must pair with the cluster-0 sense stream");

    /* ...and NOT with the headset microphone, which is a different cluster. */
    CHECK(ntasi_mca_render_validate_against_sense(
              r, &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_MIC]) ==
              NTASI_MCA_RENDER_ERR_LINK_MISMATCH,
          "render must NOT pair with the headset mic stream");
}

static void test_render_and_capture_cores_cannot_swap(void)
{
    struct ntasi_mca_render_desc odd = ntasi_mca_j414s_render;
    struct ntasi_mca_capture_desc even = ntasi_mca_j414s_capture[0];

    /* An odd channel is not a render channel. */
    odd.admac_channel = 1u;
    CHECK(ntasi_mca_render_validate(&odd) == NTASI_MCA_RENDER_ERR_DIRECTION,
          "the render core must refuse a capture channel");

    /* An even channel is not a capture channel -- the pre-existing invariant,
     * restated here so the two files are pinned against each other. */
    even.admac_channel = 0u;
    CHECK(ntasi_mca_capture_validate(&even) == NTASI_MCA_CAPTURE_ERR_DIRECTION,
          "the capture core must still refuse a render channel");
}

static void test_no_token_no_plan(void)
{
    const struct ntasi_mca_render_desc *r = &ntasi_mca_j414s_render;
    ntasi_mca_render_write plan[NTASI_MCA_RENDER_MAX_PLAN];
    size_t count = 12345;
    size_t a = 0, b = 0;
    struct ntasi_mca_render_auth zeroed;

    memset(&zeroed, 0, sizeof(zeroed));
    memset(plan, 0xEE, sizeof(plan));

    CHECK(ntasi_mca_render_build_serdes_plan(zeroed, r, plan, 12u, &count) ==
              NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "a zeroed token must not build a SERDES plan");
    CHECK(count == 12345, "a refused builder must not write out_count");

    CHECK(ntasi_mca_render_build_port_clocks_plan(zeroed, r, plan, 12u, &count) ==
              NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "a zeroed token must not build a port clocks plan");
    CHECK(ntasi_mca_render_build_port_connect(zeroed, r, plan) ==
              NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "a zeroed token must not connect the pin path");
    CHECK(ntasi_mca_render_build_admac_plan(zeroed, r, 0u, 0u, plan, 12u,
                                            &count) ==
              NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "a zeroed token must not build an ADMAC plan");
    CHECK(ntasi_mca_render_build_trigger_plan(zeroed, r, plan, 12u, &count, &a,
                                              &b) ==
              NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "a zeroed token must not build a trigger plan");
    CHECK(ntasi_mca_render_serdes_enable(zeroed, r, plan) ==
              NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "a zeroed token must not enable the SERDES");

    /* Nothing above may have touched the output buffer. */
    {
        size_t i;
        const unsigned char *bytes = (const unsigned char *)plan;
        int untouched = 1;
        for (i = 0; i < sizeof(plan); i++) {
            if (bytes[i] != 0xEEu) {
                untouched = 0;
            }
        }
        CHECK(untouched, "a refused builder must not emit a single byte");
    }
}

static void test_unarmed_supervisor_mints_nothing(void)
{
    struct ntasi_spksafe_supervisor sup;
    struct ntasi_mca_render_auth auth;
    uint64_t now = MS_100NS(1000);

    ntasi_spksafe_supervisor_init(&sup, &ntasi_spksafe_j414s_globals,
                                  ntasi_spksafe_j414s_speakers,
                                  NTASI_TAS2764_DVC_FLOOR, false, now);

    /* Fresh, unarmed. */
    CHECK(ntasi_mca_render_authorise(&sup, now, &auth) ==
              NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "an unarmed supervisor must not authorise render");
    CHECK(auth.magic == 0u, "a refused mint must clear the token");
    CHECK(!ntasi_mca_render_auth_valid(&auth, now),
          "a refused token must not validate");

    /* A NULL supervisor is not a permissive one. */
    CHECK(ntasi_mca_render_authorise(NULL, now, &auth) ==
              NTASI_MCA_RENDER_ERR_ARGUMENT,
          "a NULL supervisor must not authorise render");
    CHECK(auth.magic == 0u, "a NULL supervisor must still clear the token");
}

static void test_tripped_supervisor_mints_nothing(void)
{
    struct ntasi_spksafe_supervisor sup;
    struct ntasi_mca_render_auth auth;
    uint64_t now = make_permitting_supervisor(&sup);

    CHECK(ntasi_mca_render_authorise(&sup, now, &auth) == NTASI_MCA_RENDER_OK,
          "a fed, armed, untripped supervisor must authorise render");

    ntasi_spksafe_supervisor_trip(&sup, NTASI_SPKSAFE_TRIP_OVER_LIMIT, 0u);

    CHECK(ntasi_mca_render_authorise(&sup, now, &auth) ==
              NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "a tripped supervisor must not authorise render");
    CHECK(auth.magic == 0u, "a trip must clear the token");
}

static void test_token_expires(void)
{
    struct ntasi_spksafe_supervisor sup;
    struct ntasi_mca_render_auth auth;
    uint64_t now = make_permitting_supervisor(&sup);

    CHECK(ntasi_mca_render_authorise(&sup, now, &auth) == NTASI_MCA_RENDER_OK,
          "precondition: a token was minted");
    CHECK(ntasi_mca_render_auth_valid(&auth, now), "fresh token is valid");
    CHECK(ntasi_mca_render_auth_valid(&auth, now + NTASI_MCA_RENDER_AUTH_TTL_100NS),
          "a token is valid right up to its TTL");
    CHECK(!ntasi_mca_render_auth_valid(
              &auth, now + NTASI_MCA_RENDER_AUTH_TTL_100NS + 1u),
          "a token is invalid one tick past its TTL");

    /* The TTL must be strictly shorter than the supervisor's lease, or a token
     * could outlive the evidence that justified it. */
    CHECK(NTASI_MCA_RENDER_AUTH_TTL_100NS <
              (uint64_t)NTASI_SPKSAFE_LEASE_MS * 10000u,
          "the token TTL must be shorter than the sense lease");

    /* A clock that ran backwards is not freshness. */
    CHECK(!ntasi_mca_render_auth_valid(&auth, now - 1u),
          "a token minted in the future must not validate");
}

static void test_authorised_plans(void)
{
    struct ntasi_spksafe_supervisor sup;
    struct ntasi_mca_render_auth auth;
    const struct ntasi_mca_render_desc *r = &ntasi_mca_j414s_render;
    ntasi_mca_render_write plan[NTASI_MCA_RENDER_MAX_PLAN];
    size_t count = 0;
    size_t rst = 0, settle = 0;
    uint64_t now = make_permitting_supervisor(&sup);
    uint32_t unit = NTASI_MCA_CLUSTER_TXA_OFF;

    CHECK(ntasi_mca_render_authorise(&sup, now, &auth) == NTASI_MCA_RENDER_OK,
          "precondition: authorised");

    /* --- SERDES plan --------------------------------------------------- */
    CHECK(ntasi_mca_render_build_serdes_plan(auth, r, plan,
                                             NTASI_MCA_RENDER_MAX_PLAN,
                                             &count) == NTASI_MCA_RENDER_OK,
          "authorised SERDES plan must build");
    CHECK(count == 6u, "TX SERDES plan is CONF + BITSTART + four slot-mask words");

    CHECK(plan[0].offset == unit + NTASI_MCA_REG_TX_SERDES_CONF,
          "first write is TX_SERDES_CONF at unit+0x04");
    /* TX sets UNK3; RX deliberately does not.  This is the one bit that makes
     * the two directions' CONF values differ and it is easy to lose. */
    CHECK((plan[0].value & NTASI_MCA_SERDES_CONF_UNK3) != 0u,
          "TX SERDES_CONF must set UNK3");
    CHECK((plan[0].value & NTASI_MCA_SERDES_CONF_NO_DATA_FEEDBACK) == 0u,
          "TX SERDES_CONF must NOT set NO_DATA_FEEDBACK (that is the RX bit)");
    /* 8 slots -> NCHANS field 7. */
    CHECK((plan[0].value & NTASI_MCA_SERDES_CONF_NCHANS_MASK) == 7u,
          "NCHANS field is slots-1 == 7");
    CHECK((plan[0].value & NTASI_MCA_SERDES_CONF_WIDTH_MASK) ==
              NTASI_MCA_SERDES_CONF_WIDTH_32BIT,
          "slot width 32 encodes as WIDTH_32BIT");

    CHECK(plan[1].offset == unit + NTASI_MCA_REG_TX_SERDES_BITSTART &&
              plan[1].value == 1u,
          "BITSTART is 1 (I2S)");
    CHECK(plan[2].offset == unit + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0x0u &&
              plan[2].value == 0xFFFFFFFFu,
          "slot-mask word 0 is all ones");
    CHECK(plan[3].value == (uint32_t)~0x3Fu,
          "slot-mask word 1 is the cropped mask inverted");
    CHECK(plan[4].value == 0xFFFFFFFFu, "slot-mask word 2 is all ones");
    CHECK(plan[5].value == (uint32_t)~0x3Fu,
          "slot-mask word 3 is the raw mask inverted");

    /* No configuration plan may enable anything. */
    {
        size_t i;
        for (i = 0; i < count; i++) {
            CHECK(plan[i].offset != unit + NTASI_MCA_REG_SERDES_STATUS,
                  "the configuration plan must never touch SERDES_STATUS");
        }
    }

    /* --- port clocks plan ----------------------------------------------- *
     *
     * The phase-1 half.  It must configure the port and start its clocks and
     * it must NOT be able to connect the pin path -- not by setting TX_DATA
     * and not by having that bit inside a mask, which would let a replay clear
     * a bit set by the connect below.
     */
    CHECK(ntasi_mca_render_build_port_clocks_plan(auth, r, plan,
                                                  NTASI_MCA_RENDER_MAX_PLAN,
                                                  &count) == NTASI_MCA_RENDER_OK,
          "authorised port clocks plan must build");
    CHECK(count == 3u, "port clocks plan is DATA_SEL, CLOCK_SEL, ENABLES");
    CHECK(plan[2].offset == NTASI_MCA_REG_PORT_ENABLES,
          "the last port write is PORT_ENABLES");
    CHECK((plan[2].value & NTASI_MCA_PORT_ENABLES_CLOCKS) != 0u,
          "the clocks plan must enable the port clocks");
    {
        size_t i;
        for (i = 0; i < count; i++) {
            CHECK((plan[i].mask & NTASI_MCA_PORT_ENABLES_TX_DATA) == 0u ||
                      plan[i].offset != NTASI_MCA_REG_PORT_ENABLES,
                  "the clocks plan must not have TX_DATA in any mask");
            CHECK((plan[i].value & NTASI_MCA_PORT_ENABLES_TX_DATA) == 0u ||
                      plan[i].offset != NTASI_MCA_REG_PORT_ENABLES,
                  "the clocks plan must not set TX_DATA");
        }
    }

    /* --- port connect ---------------------------------------------------- *
     *
     * The phase-2 half: one register, one bit, and the exact inverse of the
     * disable.  If these two ever stop being inverses, a stop would leave the
     * pin path open.
     */
    memset(plan, 0xEE, sizeof(plan));
    CHECK(ntasi_mca_render_build_port_connect(auth, r, plan) ==
              NTASI_MCA_RENDER_OK,
          "authorised port connect must build");
    CHECK(plan[0].offset == NTASI_MCA_REG_PORT_ENABLES,
          "the connect writes PORT_ENABLES");
    CHECK(plan[0].mask == NTASI_MCA_PORT_ENABLES_TX_DATA,
          "the connect touches TX_DATA and nothing else");
    CHECK(plan[0].value == NTASI_MCA_PORT_ENABLES_TX_DATA,
          "the connect sets TX_DATA -- this is the pin path");
    {
        ntasi_mca_render_write off;

        memset(&off, 0xEE, sizeof(off));
        ntasi_mca_render_build_port_disable(r, &off);
        CHECK(off.offset == plan[0].offset && off.mask == plan[0].mask &&
                  off.value == 0u,
              "the port disable must be the exact inverse of the connect");
    }

    /* --- ADMAC plan ---------------------------------------------------- */
    CHECK(ntasi_mca_render_build_admac_plan(auth, r, 0u, 0x1234u, plan,
                                            NTASI_MCA_RENDER_MAX_PLAN,
                                            &count) == NTASI_MCA_RENDER_OK,
          "authorised ADMAC plan must build");
    CHECK(count == 6u, "ADMAC plan has six writes");
    CHECK(plan[0].offset == ntasi_admac_reg_chan_ctl(0u) && plan[0].value == 0u,
          "first ADMAC write clears CHAN_CTL for channel 0");
    CHECK(plan[5].offset == ntasi_admac_reg_chan_intmask(0u, 0u) &&
              plan[5].value == 0u,
          "INTMASK is written zero: there is no interrupt");

    /* --- trigger plan -------------------------------------------------- */
    CHECK(ntasi_mca_render_build_trigger_plan(auth, r, plan,
                                              NTASI_MCA_RENDER_MAX_PLAN, &count,
                                              &rst, &settle) ==
              NTASI_MCA_RENDER_OK,
          "authorised trigger plan must build");
    CHECK(count == NTASI_MCA_RENDER_TRIGGER_STEPS, "trigger plan is five steps");
    CHECK(rst == 3u && settle == 5u, "the two delays sit after steps 3 and 5");
    CHECK(plan[2].offset == unit + NTASI_MCA_REG_SERDES_STATUS &&
              plan[2].value == NTASI_MCA_SERDES_STATUS_RST,
          "step 3 asserts SERDES RST and clears EN");

    /* --- the enable ---------------------------------------------------- */
    CHECK(ntasi_mca_render_serdes_enable(auth, r, plan) == NTASI_MCA_RENDER_OK,
          "authorised SERDES enable must build");
    CHECK(plan[0].offset == unit + NTASI_MCA_REG_SERDES_STATUS &&
              plan[0].value == NTASI_MCA_SERDES_STATUS_EN,
          "the enable sets SERDES_STATUS.EN");
}

static void test_disable_needs_no_token(void)
{
    const struct ntasi_mca_render_desc *r = &ntasi_mca_j414s_render;
    ntasi_mca_render_write w;

    /*
     * The asymmetry that makes a trip enforceable.  If silencing required
     * authorisation, a tripped supervisor could not stop the amplifiers,
     * because a tripped supervisor is precisely one that authorises nothing.
     */
    memset(&w, 0, sizeof(w));
    ntasi_mca_render_serdes_disable(r, &w);
    CHECK(w.offset == NTASI_MCA_CLUSTER_TXA_OFF + NTASI_MCA_REG_SERDES_STATUS,
          "disable targets SERDES_STATUS");
    CHECK(w.mask == NTASI_MCA_SERDES_STATUS_EN && w.value == 0u,
          "disable clears EN and touches nothing else");

    memset(&w, 0, sizeof(w));
    ntasi_mca_render_build_port_disable(r, &w);
    CHECK(w.offset == NTASI_MCA_REG_PORT_ENABLES,
          "port disable targets PORT_ENABLES");
    CHECK(w.mask == NTASI_MCA_PORT_ENABLES_TX_DATA && w.value == 0u,
          "port disable clears only TX_DATA");
}

static void test_duplex_dma_adapter(void)
{
    const struct ntasi_mca_render_desc *r = &ntasi_mca_j414s_render;
    const struct ntasi_mca_capture_desc *s =
        &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];
    uint32_t off = 0, value = 0;
    uint32_t single_off = 0, single_value = 0;
    uint32_t tx_pad, rx_pad;

    CHECK(ntasi_mca_render_dma_adapter_duplex(r, s, &off, &value) ==
              NTASI_MCA_RENDER_OK,
          "the duplex adapter value must compute");

    tx_pad = value & NTASI_MCA_DMA_ADAPTER_TX_LSB_PAD_MASK;
    rx_pad = (value & NTASI_MCA_DMA_ADAPTER_RX_MSB_PAD_MASK) >> 8;

    CHECK(tx_pad == 8u, "TX pad is 32 - 24 == 8");
    CHECK(rx_pad == 16u, "RX pad is 32 - 16 == 16");
    CHECK(tx_pad != rx_pad,
          "the two directions of this link genuinely need different pads");

    CHECK(off == ntasi_mca_dma_adapter_a_offset(0u),
          "cluster 0 unit A adapter");

    /*
     * The regression this function exists to prevent: the single-width helper
     * that the capture path uses today would, if called with the render width,
     * put pad 8 in the RX field and scale every I/V sense sample by 256.
     */
    CHECK(ntasi_mca_capture_dma_adapter(s, &single_off, &single_value) ==
              NTASI_MCA_CAPTURE_OK,
          "precondition: the capture-only adapter value computes");
    CHECK(single_off == off, "both helpers name the same register");
    CHECK(single_value != value,
          "the capture-only value differs from the duplex one -- if these ever "
          "match, one of the two directions is being programmed with the "
          "other's sample width");
}

static void test_format_is_one_format(void)
{
    CHECK(ntasi_mca_render_format_supported(2u, 48000u, 32u, 24u) ==
              NTASI_MCA_RENDER_OK,
          "the one advertised format must be accepted");
    CHECK(ntasi_mca_render_format_supported(1u, 48000u, 32u, 24u) ==
              NTASI_MCA_RENDER_ERR_GEOMETRY,
          "mono is refused");
    CHECK(ntasi_mca_render_format_supported(6u, 48000u, 32u, 24u) ==
              NTASI_MCA_RENDER_ERR_GEOMETRY,
          "the raw six-channel link is not offered to Windows");
    CHECK(ntasi_mca_render_format_supported(2u, 44100u, 32u, 24u) ==
              NTASI_MCA_RENDER_ERR_RATE,
          "44100 is refused, not resampled: it would change the model's time base");
    CHECK(ntasi_mca_render_format_supported(2u, 96000u, 32u, 24u) ==
              NTASI_MCA_RENDER_ERR_RATE,
          "96000 is refused for the same reason");
    CHECK(ntasi_mca_render_format_supported(2u, 48000u, 16u, 16u) ==
              NTASI_MCA_RENDER_ERR_GEOMETRY,
          "16-bit containers are refused");
}

static void test_stereo_to_amp_mapping(void)
{
    int32_t in[4] = { 0x111111, 0x222222, 0x333333, 0x444444 };
    int32_t out[12];
    size_t i;

    memset(out, 0, sizeof(out));
    CHECK(ntasi_mca_render_map_stereo_to_amps(in, 2u, out, 12u) ==
              NTASI_MCA_RENDER_OK,
          "the stereo mapping must succeed");

    /* Frame 0: slots 0,2,4 == left; slots 1,3,5 == right. */
    CHECK(out[0] == 0x111111 && out[2] == 0x111111 && out[4] == 0x111111,
          "even slots carry the left sample");
    CHECK(out[1] == 0x222222 && out[3] == 0x222222 && out[5] == 0x222222,
          "odd slots carry the right sample");
    /* Frame 1. */
    CHECK(out[6] == 0x333333 && out[7] == 0x444444, "second frame follows");

    CHECK(ntasi_mca_render_map_stereo_to_amps(in, 2u, out, 11u) ==
              NTASI_MCA_RENDER_ERR_CAPACITY,
          "a short output buffer is refused, not truncated");

    /*
     * The mapping's assumption, pinned against an independent source.  The
     * speaker-safety configuration numbers its channels imon_slot/2, so
     * speaker index i must have is_chan == 2*i, and the amplifier table must
     * agree that amplifier i sits in TDM slot i.  If either drifts, the render
     * mapping is sending the wrong side's audio to a transducer whose thermal
     * model belongs to the other side.
     */
    for (i = 0; i < NTASI_SPKSAFE_SPEAKER_COUNT; i++) {
        CHECK(ntasi_spksafe_j414s_speakers[i].is_chan == (uint32_t)(2u * i),
              "speaker %zu: is_chan must be 2*index", i);
        CHECK(ntasi_spksafe_j414s_speakers[i].vs_chan == (uint32_t)(2u * i + 1u),
              "speaker %zu: vs_chan must be 2*index+1", i);
    }
    /* Left/right alternation, which is what the even/odd rule encodes. */
    CHECK(ntasi_spksafe_j414s_speakers[0].group ==
              ntasi_spksafe_j414s_speakers[1].group,
          "slots 0 and 1 are the two Woofer 1s -- same group, opposite sides");
    CHECK(ntasi_spksafe_j414s_speakers[2].group ==
              ntasi_spksafe_j414s_speakers[3].group,
          "slots 2 and 3 are the two tweeters");
    CHECK(ntasi_spksafe_j414s_speakers[0].group !=
              ntasi_spksafe_j414s_speakers[2].group,
          "woofers and tweeters are different groups");
}

static void test_output_authorisation_still_shipped_closed(void)
{
    /*
     * Restated here rather than only in the speaker-safety suite, because this
     * file is the one that could make it matter.  If this ever fails, someone
     * has authorised audible output; that is a deliberate act and it must be
     * its own reviewable change.
     */
    CHECK(NTASI_SPKSAFE_OUTPUT_AUTHORISED == 0,
          "the shipped build must not authorise audible output");
}

/* ----------------------------------------------------- packet arbitration -- */

#define VERDICT(cur, count, eos, pkt, flags) \
    ntasi_mca_render_packet_verdict((cur), (count), (eos), (pkt), (flags), (cur) != 0u)

static void test_packet_preroll(void)
{
    /*
     * The pre-roll.  The OS fills the whole buffer before the stream runs,
     * while CurrentPacket is still 0, so every packet from 0 up to depth-1
     * must be accepted -- including packet 0 itself, which is the case a naive
     * "packet <= current is late" test reports as a glitch on every stream.
     */
    CHECK(VERDICT(0u, 8u, false, 0u, 0u) == NTASI_MCA_RENDER_PACKET_OK,
          "packet 0 during pre-roll is not late");
    CHECK(VERDICT(0u, 8u, false, 1u, 0u) == NTASI_MCA_RENDER_PACKET_OK,
          "packet 1 during pre-roll is accepted");
    CHECK(VERDICT(0u, 8u, false, 7u, 0u) == NTASI_MCA_RENDER_PACKET_OK,
          "the last packet the buffer holds is accepted");
    CHECK(VERDICT(0u, 8u, false, 8u, 0u) == NTASI_MCA_RENDER_PACKET_OVERRUN,
          "one past the buffer depth would overwrite unplayed audio");
}

static void test_packet_steady_state(void)
{
    /* Rendering packet 3 of an 8-packet buffer. */
    CHECK(VERDICT(3u, 8u, false, 4u, 0u) == NTASI_MCA_RENDER_PACKET_OK,
          "the next packet is the no-glitch case");
    CHECK(VERDICT(3u, 8u, false, 10u, 0u) == NTASI_MCA_RENDER_PACKET_OK,
          "seven ahead still fits an eight-packet buffer");
    CHECK(VERDICT(3u, 8u, false, 11u, 0u) == NTASI_MCA_RENDER_PACKET_OVERRUN,
          "eight ahead does not");
    CHECK(VERDICT(3u, 8u, false, 3u, 0u) == NTASI_MCA_RENDER_PACKET_LATE,
          "the packet being rendered right now is late");
    CHECK(VERDICT(3u, 8u, false, 2u, 0u) == NTASI_MCA_RENDER_PACKET_LATE,
          "a packet already rendered is late");
    CHECK(VERDICT(3u, 8u, false, 0u, 0u) == NTASI_MCA_RENDER_PACKET_LATE,
          "and so is one long gone");
}

static void test_packet_counter_wrap(void)
{
    /*
     * At 100 packets a second a 32-bit counter turns over after about 497
     * days.  A comparison that stopped working then would be a fault nobody
     * would ever diagnose, so the arithmetic is modulo 2^32 throughout.
     */
    const uint32_t near_max = 0xFFFFFFFEu;

    CHECK(VERDICT(near_max, 8u, false, 0xFFFFFFFFu, 0u) ==
              NTASI_MCA_RENDER_PACKET_OK,
          "the packet after the last representable one is accepted");
    CHECK(VERDICT(near_max, 8u, false, 0u, 0u) == NTASI_MCA_RENDER_PACKET_OK,
          "and so is the one that wraps past it");
    CHECK(VERDICT(near_max, 8u, false, 4u, 0u) == NTASI_MCA_RENDER_PACKET_OK,
          "six past the wrap still fits");
    CHECK(VERDICT(near_max, 8u, false, 6u, 0u) ==
              NTASI_MCA_RENDER_PACKET_OVERRUN,
          "eight past the wrap does not");
    CHECK(VERDICT(0u, 8u, false, near_max, 0u) == NTASI_MCA_RENDER_PACKET_LATE,
          "a packet from before the wrap is late, not an overrun");
}

static void test_packet_end_of_stream(void)
{
    CHECK(VERDICT(3u, 8u, false, 4u, NTASI_MCA_RENDER_PACKET_FLAG_EOS) ==
              NTASI_MCA_RENDER_PACKET_OK,
          "a packet may carry the end-of-stream flag");
    CHECK(VERDICT(3u, 8u, true, 4u, 0u) ==
              NTASI_MCA_RENDER_PACKET_AFTER_EOS,
          "nothing may follow the end of the stream");
    CHECK(VERDICT(3u, 8u, true, 4u, NTASI_MCA_RENDER_PACKET_FLAG_EOS) ==
              NTASI_MCA_RENDER_PACKET_AFTER_EOS,
          "not even a second end-of-stream");
    /* The EOS check precedes the index checks: after the stream has ended, the
     * reason a packet is refused is that the stream ended. */
    CHECK(VERDICT(3u, 8u, true, 2u, 0u) ==
              NTASI_MCA_RENDER_PACKET_AFTER_EOS,
          "a late packet after EOS is refused as after-EOS");
}

static void test_packet_flags_and_arguments(void)
{
    CHECK(VERDICT(3u, 8u, false, 4u, 0x1u) ==
              NTASI_MCA_RENDER_PACKET_BAD_FLAGS,
          "an unimplemented flag is refused rather than ignored");
    CHECK(VERDICT(3u, 8u, false, 4u,
                  NTASI_MCA_RENDER_PACKET_FLAG_EOS | 0x1u) ==
              NTASI_MCA_RENDER_PACKET_BAD_FLAGS,
          "including alongside one that is implemented");
    CHECK(VERDICT(3u, 0u, false, 4u, 0u) ==
              NTASI_MCA_RENDER_PACKET_OVERRUN,
          "a zero-depth buffer can hold nothing");

    /* The flag check comes first: a caller passing a flag this driver does not
     * implement gets told that, not something about indices. */
    CHECK(VERDICT(3u, 8u, true, 2u, 0x4u) ==
              NTASI_MCA_RENDER_PACKET_BAD_FLAGS,
          "bad flags outrank every other refusal");
}

/* ---------------------------------------------------------- slot levels -- */

static void test_slot_levels(void)
{
    int32_t frames[4 * 6];
    uint32_t peak[6];
    uint64_t energy[6];
    size_t i;

    memset(frames, 0, sizeof(frames));
    /* Left-only: slots 0, 2 and 4 carry signal; 1, 3 and 5 are silent.  This
     * is the exact reading bring-up phase 1 uses to settle the channel
     * order. */
    for (i = 0; i < 4u; i++) {
        frames[i * 6u + 0u] = 1000;
        frames[i * 6u + 2u] = -2000;
        frames[i * 6u + 4u] = 3000;
    }

    CHECK(ntasi_mca_render_slot_levels(frames, 4u, 6u, peak, energy) ==
              NTASI_MCA_RENDER_OK,
          "slot levels must compute");
    CHECK(peak[0] == 1000u && peak[2] == 2000u && peak[4] == 3000u,
          "left slots report their magnitudes");
    CHECK(peak[1] == 0u && peak[3] == 0u && peak[5] == 0u,
          "right slots are exactly zero for a left-only signal");
    CHECK(energy[0] == 4000u && energy[2] == 8000u && energy[4] == 12000u,
          "energy is the sum of magnitudes");
    CHECK(energy[1] == 0u && energy[3] == 0u && energy[5] == 0u,
          "silent slots accumulate nothing");

    /*
     * THE case a signed peak gets wrong.  INT32_MIN has no positive
     * counterpart in int32_t, so a 32-bit negation wraps it back to itself and
     * the fullest-scale sample would be reported as the quietest -- in the one
     * check whose whole job is to notice a scaling mistake.
     */
    memset(frames, 0, sizeof(frames));
    frames[0] = INT32_MIN;
    CHECK(ntasi_mca_render_slot_levels(frames, 4u, 6u, peak, energy) ==
              NTASI_MCA_RENDER_OK,
          "slot levels must handle INT32_MIN");
    CHECK(peak[0] == 2147483648u, "INT32_MIN's magnitude is 2^31, not itself");
    CHECK(energy[0] == 2147483648u, "and it accumulates as 2^31");

    /*
     * And it is LOUDER than full positive scale.  This is the assertion that
     * fails if the peak is ever narrowed back into a signed type: 2^31 does
     * not fit in an int32_t, so a signed accumulator reports the loudest
     * possible sample as the quietest -- in the one check whose whole job is
     * to notice a scaling mistake.
     */
    {
        int32_t positive[6];
        uint32_t peak_max[6];
        uint64_t energy_max[6];

        memset(positive, 0, sizeof(positive));
        positive[0] = INT32_MAX;
        CHECK(ntasi_mca_render_slot_levels(positive, 1u, 6u, peak_max,
                                           energy_max) == NTASI_MCA_RENDER_OK,
              "full positive scale must compute");
        CHECK(peak_max[0] == 2147483647u, "INT32_MAX's magnitude is itself");
        CHECK(peak[0] > peak_max[0],
              "negative full scale is louder than positive full scale");
    }
}

static void test_slot_levels_argument_checks(void)
{
    int32_t frames[6];
    uint32_t peak[6];
    uint64_t energy[6];

    memset(frames, 0, sizeof(frames));
    CHECK(ntasi_mca_render_slot_levels(NULL, 1u, 6u, peak, energy) ==
              NTASI_MCA_RENDER_ERR_ARGUMENT,
          "null frames is an argument error");
    CHECK(ntasi_mca_render_slot_levels(frames, 1u, 6u, NULL, energy) ==
              NTASI_MCA_RENDER_ERR_ARGUMENT,
          "null peak is an argument error");
    CHECK(ntasi_mca_render_slot_levels(frames, 1u, 6u, peak, NULL) ==
              NTASI_MCA_RENDER_ERR_ARGUMENT,
          "null energy is an argument error");
    CHECK(ntasi_mca_render_slot_levels(frames, 1u, 0u, peak, energy) ==
              NTASI_MCA_RENDER_ERR_GEOMETRY,
          "zero channels is a geometry error");
    CHECK(ntasi_mca_render_slot_levels(frames, 1u, 7u, peak, energy) ==
              NTASI_MCA_RENDER_ERR_GEOMETRY,
          "more channels than speakers is a geometry error");
    CHECK(ntasi_mca_render_slot_levels(frames, (size_t)-1, 6u, peak, energy) ==
              NTASI_MCA_RENDER_ERR_GEOMETRY,
          "a frame count that would overflow the index is refused");

    /* A zero-length period is legal and leaves every slot at zero. */
    peak[0] = 0xFFFFFFFFu;
    energy[0] = 1u;
    CHECK(ntasi_mca_render_slot_levels(frames, 0u, 6u, peak, energy) ==
              NTASI_MCA_RENDER_OK,
          "an empty period is not an error");
    CHECK(peak[0] == 0u && energy[0] == 0u, "and it clears the outputs");
}

static void test_headphone_token_isolation(void)
{
    struct ntasi_mca_render_auth hp_auth;
    struct ntasi_mca_render_auth spk_auth;
    struct ntasi_spksafe_supervisor sup;
    struct ntasi_mca_render_desc copied = ntasi_mca_headphone_render;
    ntasi_mca_render_write plan[NTASI_MCA_RENDER_MAX_PLAN];
    ntasi_mca_render_write connect;
    uint64_t now;
    size_t count = 0;

    CHECK(ntasi_mca_render_validate(&ntasi_mca_headphone_render) == NTASI_MCA_RENDER_OK,
          "headphone descriptor validates");
    CHECK(ntasi_mca_render_authorise_headphones(false, &hp_auth) ==
              NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "unready headphone route mints nothing");
    CHECK(ntasi_mca_render_build_port_connect(hp_auth, &ntasi_mca_headphone_render,
                                              &connect) != NTASI_MCA_RENDER_OK,
          "refused headphone token cannot connect jack pins");
    CHECK(ntasi_mca_render_authorise_headphones(true, &hp_auth) == NTASI_MCA_RENDER_OK,
          "ready headphone route mints headphone token");
    CHECK(!ntasi_mca_render_auth_valid(&hp_auth, 0),
          "headphone token cannot pass speaker supervisor validation");
    CHECK(ntasi_mca_render_build_port_connect(hp_auth, &copied, &connect) !=
              NTASI_MCA_RENDER_OK,
          "headphone token requires the immutable board descriptor");

    /* Headphone token builds headphone plans (including IB_IF BCLK_POL clear)
     * and MUST be refused by every speaker builder. */
    CHECK(ntasi_mca_render_build_serdes_plan(hp_auth, &ntasi_mca_headphone_render,
                                             plan, NTASI_MCA_RENDER_MAX_PLAN,
                                             &count) == NTASI_MCA_RENDER_OK,
          "headphone token builds headphone SERDES plan");
    CHECK(count > 0u && (plan[0].mask & NTASI_MCA_SERDES_CONF_BCLK_POL) != 0u &&
              (plan[0].value & NTASI_MCA_SERDES_CONF_BCLK_POL) == 0u,
          "headphone SERDES plan clears BCLK_POL for IB_IF");
    CHECK(ntasi_mca_render_build_port_connect(hp_auth, &ntasi_mca_headphone_render,
                                              &connect) == NTASI_MCA_RENDER_OK,
          "headphone token builds headphone port connect");
    CHECK(ntasi_mca_headphone_render.cluster == 2u &&
              ntasi_mca_headphone_render.admac_channel == 8u &&
              ntasi_mca_render_frame_bytes(&ntasi_mca_headphone_render) == 8u,
          "the jack is stereo 32-bit-container PCM on MCA2 TXA and ADMAC 8");
    CHECK(ntasi_mca_render_build_serdes_plan(hp_auth, &ntasi_mca_j414s_render,
                                             plan, NTASI_MCA_RENDER_MAX_PLAN,
                                             &count) == NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "headphone token cannot drive speakers");
    CHECK(ntasi_mca_render_build_port_connect(hp_auth, &ntasi_mca_j414s_render,
                                              &connect) == NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "headphone token cannot connect speaker pins");

    /* Conversely, a speaker token cannot drive headphones. */
    now = make_permitting_supervisor(&sup);
    CHECK(ntasi_mca_render_authorise(&sup, now, &spk_auth) == NTASI_MCA_RENDER_OK,
          "permitting supervisor mints speaker token");
    CHECK(ntasi_mca_render_build_port_connect(spk_auth, &ntasi_mca_headphone_render,
                                              &connect) == NTASI_MCA_RENDER_ERR_UNAUTHORISED,
          "speaker token cannot connect headphone pins");

    /* Current packet equality with current_started=false is accepted even at cur > 0. */
    CHECK(ntasi_mca_render_packet_verdict(5u, 8u, false, 5u, 0u, false) ==
              NTASI_MCA_RENDER_PACKET_OK,
          "unstarted packet equality is accepted");
    CHECK(ntasi_mca_render_packet_verdict(5u, 8u, false, 5u, 0u, true) ==
              NTASI_MCA_RENDER_PACKET_LATE,
          "started packet equality is late");
}

int main(void)
{
    test_descriptor_and_topology();
    test_render_and_capture_cores_cannot_swap();
    test_no_token_no_plan();
    test_unarmed_supervisor_mints_nothing();
    test_tripped_supervisor_mints_nothing();
    test_token_expires();
    test_authorised_plans();
    test_disable_needs_no_token();
    test_duplex_dma_adapter();
    test_format_is_one_format();
    test_stereo_to_amp_mapping();
    test_output_authorisation_still_shipped_closed();
    CHECK(ntasi_mca_render_packet_verdict(7, 1, false, 7, 0, false) ==
              NTASI_MCA_RENDER_PACKET_OK, "fresh single-packet release after refill");
    CHECK(ntasi_mca_render_packet_verdict(0, 2, false, 0, 0, true) ==
              NTASI_MCA_RENDER_PACKET_LATE, "packet zero can be in flight after wrap");
    test_packet_preroll();
    test_packet_steady_state();
    test_packet_counter_wrap();
    test_packet_end_of_stream();
    test_packet_flags_and_arguments();
    test_slot_levels();
    test_slot_levels_argument_checks();
    test_headphone_token_isolation();

    if (g_failures != 0) {
        printf("apple-mca-render: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("apple-mca-render: render authorisation and TX plans passed\n");
    return 0;
}
