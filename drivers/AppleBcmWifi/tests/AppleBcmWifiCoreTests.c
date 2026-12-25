/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiCore.h"
#include "AppleBcmWifiTelemetry.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

static void
TestSyntheticBarClassify(void)
{
    uint32_t lengths[2];
    size_t bar0, bar2;

    lengths[0] = APPLE_BCM_WIFI_SYNTHETIC_BAR0_SIZE;
    lengths[1] = APPLE_BCM_WIFI_SYNTHETIC_BAR2_SIZE;
    CHECK(AppleBcmWifiClassifySyntheticBars(lengths, 2, &bar0, &bar2) == 1 &&
              bar0 == 0 && bar2 == 1,
          "synthetic bars classify in natural order");

    lengths[0] = APPLE_BCM_WIFI_SYNTHETIC_BAR2_SIZE;
    lengths[1] = APPLE_BCM_WIFI_SYNTHETIC_BAR0_SIZE;
    CHECK(AppleBcmWifiClassifySyntheticBars(lengths, 2, &bar0, &bar2) == 1 &&
              bar0 == 1 && bar2 == 0,
          "synthetic bars classify in reversed order");

    lengths[0] = APPLE_BCM_WIFI_SYNTHETIC_BAR0_SIZE;
    lengths[1] = APPLE_BCM_WIFI_SYNTHETIC_BAR0_SIZE;
    CHECK(AppleBcmWifiClassifySyntheticBars(lengths, 2, &bar0, &bar2) == 0,
          "two identical BAR0-sized resources are rejected");

    CHECK(AppleBcmWifiClassifySyntheticBars(NULL, 2, &bar0, &bar2) == 0,
          "NULL lengths rejected");
    CHECK(AppleBcmWifiClassifySyntheticBars(lengths, 3, &bar0, &bar2) == 0,
          "wrong resource count rejected");
}

static void
TestPhysicalBarClassify(void)
{
    uint32_t lengths[2];
    size_t bar0, bar2;

    /*
     * MEASURED GEOMETRY. The J414s WiFi function's BARs were sized on live
     * hardware by writing all-ones and reading back the mask: BAR0 = 64 KiB,
     * BAR2 = 16 MiB. The classifier must accept exactly this, which the
     * previous exact-match-against-32-KiB version did not -- it would have
     * rejected the real device. This case is the regression pin for that bug.
     */
    lengths[0] = APPLE_BCM_WIFI_PHYSICAL_BAR0_MEASURED_SIZE;
    lengths[1] = APPLE_BCM_WIFI_PHYSICAL_BAR2_MEASURED_SIZE;
    CHECK(AppleBcmWifiClassifyPhysicalBars(lengths, 2, &bar0, &bar2) == 1 &&
              bar0 == 0 && bar2 == 1,
          "the measured J414s geometry (64 KiB BAR0 / 16 MiB BAR2) classifies");

    /* Re-derive the measured sizes rather than trusting the macros: 64 KiB and
     * 16 MiB, stated as arithmetic. */
    CHECK(APPLE_BCM_WIFI_PHYSICAL_BAR0_MEASURED_SIZE == 64u * 1024u,
          "measured BAR0 size must be 64 KiB");
    CHECK(APPLE_BCM_WIFI_PHYSICAL_BAR2_MEASURED_SIZE == 16u * 1024u * 1024u,
          "measured BAR2 size must be 16 MiB");
    /* The measured BAR0 must cover every register the driver touches. */
    CHECK(APPLE_BCM_WIFI_PHYSICAL_BAR0_MEASURED_SIZE >=
              APPLE_BCM_WIFI_PHYSICAL_BAR0_REQUIRED_SIZE,
          "measured BAR0 must cover the highest register offset used");
    /* And the highest offset is the 64-bit MAILBOXMASK, 0xc34, plus its width,
     * reached through the latched PCIe2 window at BAR0 + offset. Re-derived
     * here so a change to either constant is caught. */
    CHECK(APPLE_BCM_WIFI_PHYSICAL_BAR0_REQUIRED_SIZE >= 0x0c34u + 4u,
          "required BAR0 size must cover MAILBOXMASK at 0xc34");

    /*
     * Classification is by SIZE, not resource-list position: the register
     * aperture is always the smaller of the two. Reversing the list must
     * therefore still classify correctly rather than being rejected -- the
     * driver has no business depending on the PCI bus driver's ordering.
     */
    lengths[0] = APPLE_BCM_WIFI_PHYSICAL_BAR2_MEASURED_SIZE;
    lengths[1] = APPLE_BCM_WIFI_PHYSICAL_BAR0_MEASURED_SIZE;
    CHECK(AppleBcmWifiClassifyPhysicalBars(lengths, 2, &bar0, &bar2) == 1 &&
              bar0 == 1 && bar2 == 0,
          "a reversed resource list still classifies by size");

    /* The historical 32 KiB BAR0 remains acceptable: it still covers every
     * register used, so rejecting it would be gratuitous. */
    lengths[0] = 0x8000u;
    lengths[1] = APPLE_BCM_WIFI_PHYSICAL_BAR2_MEASURED_SIZE;
    CHECK(AppleBcmWifiClassifyPhysicalBars(lengths, 2, &bar0, &bar2) == 1,
          "a 32 KiB BAR0 is still accepted (it covers every register used)");

    /* A BAR0 too small to hold the mailbox registers must be refused, because
     * the driver would otherwise read outside the aperture. */
    lengths[0] = 0x1000u;
    lengths[1] = APPLE_BCM_WIFI_PHYSICAL_BAR2_MEASURED_SIZE;
    CHECK(AppleBcmWifiClassifyPhysicalBars(lengths, 2, &bar0, &bar2) == 0,
          "a BAR0 too small for the mailbox registers is rejected");

    lengths[0] = APPLE_BCM_WIFI_PHYSICAL_BAR0_MEASURED_SIZE;
    lengths[1] = 0x10u; /* absurdly small TCM aperture */
    CHECK(AppleBcmWifiClassifyPhysicalBars(lengths, 2, &bar0, &bar2) == 0,
          "implausibly small BAR2 is rejected");

    lengths[0] = APPLE_BCM_WIFI_PHYSICAL_BAR0_MEASURED_SIZE;
    lengths[1] = 0x10000000u; /* implausibly large TCM aperture */
    CHECK(AppleBcmWifiClassifyPhysicalBars(lengths, 2, &bar0, &bar2) == 0,
          "implausibly large BAR2 is rejected");

    /* Two equal lengths are unclassifiable and must be refused rather than
     * guessed. */
    lengths[0] = APPLE_BCM_WIFI_PHYSICAL_BAR0_MEASURED_SIZE;
    lengths[1] = APPLE_BCM_WIFI_PHYSICAL_BAR0_MEASURED_SIZE;
    CHECK(AppleBcmWifiClassifyPhysicalBars(lengths, 2, &bar0, &bar2) == 0,
          "two equally-sized apertures are rejected, not guessed");
}

/*
 * The BCM4388 firmware RAM window must fit inside the measured BAR2. This is
 * the cross-check that makes the m1n1-derived SRAM_BASE/SRAM_SIZE constants
 * safe to use: they are a hardware observation from a tracer, and this proves
 * they are at least self-consistent with the aperture the PCI bus driver
 * actually assigns. Arithmetic is re-derived rather than asserted.
 */
static void
TestFirmwareRamWindowFitsBar2(void)
{
    const uint32_t ramBase = 0x200000u;   /* m1n1 WLANBackplane4388.SRAM_BASE */
    const uint32_t ramSize = 0x2e0000u;   /* m1n1 WLANBackplane4388.SRAM_SIZE */

    CHECK(ramBase + ramSize == 0x4e0000u,
          "the 4388 RAM window ends at 0x4e0000");
    CHECK(APPLE_BCM_WIFI_PHYSICAL_BAR2_MEASURED_SIZE >= ramBase + ramSize,
          "the 4388 RAM window must fit inside the measured 16 MiB BAR2");
    /* It must NOT fit in the old, smaller apertures this project once assumed,
     * which is why the measurement mattered. */
    CHECK(0x200000u < ramBase + ramSize,
          "a 2 MiB BAR2 would not have held the RAM window");
    CHECK(0x740000u + 0x1f9000u == 0x939000u &&
              APPLE_BCM_WIFI_PHYSICAL_BAR2_MEASURED_SIZE >= 0x939000u,
          "the 4387 RAM window ends at 0x939000 inside the 16 MiB BAR2");
}

/*
 * BCM4388 chipid decode. MEASURED on the target: ChipCommon chipid reads
 * 0x10044388 once the BAR0 window is pointed at SI_ENUM_BASE. Decoded per
 * brcmfmac's CID masks (chip = bits[15:0], rev = bits[19:16]) that is chip
 * 0x4388 revision 4, and the project's rev<=3 => 'B' / rev>=4 => 'C'
 * threshold makes it BCM4388 C0.
 *
 * This also pins the method note that nearly misled the hardware session: a
 * read taken WITHOUT setting the window returned 0x00018216, whose low 16 bits
 * (0x8216) are not a plausible Broadcom part number. The revision-letter
 * function must reject that rather than produce a letter for it.
 */
static void
TestChipIdDecode(void)
{
    char letter = 0;

    CHECK(AppleBcmWifiWifiRevisionLetter(0x10044388u, &letter) == 1 &&
              letter == 'C',
          "measured chipid 0x10044388 decodes as BCM4388 C0");
    CHECK((0x10044388u & 0xffffu) == 0x4388u,
          "chip field of the measured chipid is 0x4388");
    CHECK(((0x10044388u >> 16) & 0xfu) == 4u,
          "revision field of the measured chipid is 4");

    letter = 0;
    CHECK(AppleBcmWifiWifiRevisionLetter(0x00018216u, &letter) == 0,
          "the unwindowed misread 0x00018216 is refused, not decoded");

    /* A rev-3 part would be B0; the staged Tokara firmware set has no B0 .ptb,
     * so this boundary is load-bearing for firmware selection. */
    letter = 0;
    CHECK(AppleBcmWifiWifiRevisionLetter(0x10034388u, &letter) == 1 &&
              letter == 'B',
          "revision 3 decodes as BCM4388 B0");

    letter = 0;
    CHECK(AppleBcmWifiWifiRevisionLetter(0x10044387u, &letter) == 1 &&
              letter == 'C',
          "BCM4387 revision 4 decodes as C0");
    letter = 0;
    CHECK(AppleBcmWifiWifiRevisionLetter(0x10034387u, &letter) == 1 &&
              letter == 'B',
          "BCM4387 revision 3 decodes as B0");

    CHECK(AppleBcmWifiRamBaseForChip(0x10044387u) == 0x740000u &&
              AppleBcmWifiRamSizePriorForChip(0x10044387u) == 0x1f9000u,
          "BCM4387 RAM geometry prior is 0x740000/0x1f9000");
    CHECK(AppleBcmWifiRamBaseForChip(0x10044388u) == 0x200000u &&
              AppleBcmWifiRamSizePriorForChip(0x10044388u) == 0x2e0000u,
          "BCM4388 RAM geometry prior is 0x200000/0x2e0000");
    CHECK(AppleBcmWifiRamBaseForChip(0x10044300u) == 0u,
          "an unsupported chip has no RAM geometry");
}

static void
TestSharedInfoParse(void)
{
    uint8_t tcm[256];
    APPLE_BCM_WIFI_SHARED_INFO info;

    memset(tcm, 0, sizeof(tcm));
    /* version 7, DMA index + 2-byte index flags set. */
    tcm[0] = 7u | 0x00u; /* flags low byte = version */
    tcm[2] = 0x01u;      /* DMA_INDEX bit (0x10000) high byte of word */
    tcm[4] = 0x00u;
    /* DMA_INDEX = 0x10000 -> byte offset 2 bit0; DMA_2B_INDEX = 0x100000 ->
     * byte offset 2 bit4. Set both. */
    tcm[2] = 0x11u;
    tcm[34] = 0x05u; /* MaxReceiveBufferPosts = 5 (LE16) */
    tcm[36] = 0x40u; /* ReceiveDataOffset low byte */
    tcm[40] = 0x10u; /* HostToDeviceMailboxAddress */
    tcm[44] = 0x20u; /* DeviceToHostMailboxAddress */
    tcm[48] = 0x30u; /* RingInfoAddress */

    CHECK(AppleBcmWifiParseSharedInfo(tcm, sizeof(tcm), 0x1000u, 0x1000u,
                                      &info) == 1,
          "shared info parses at TcmBase == SharedAddress");
    CHECK(info.Version == 7, "shared info version decodes");
    CHECK(info.MaxReceiveBufferPosts == 5, "max rx buf posts decodes");
    CHECK(info.DmaIndexSize == 2, "2-byte DMA index size decodes");
    CHECK(info.RingInfoAddress == 0x30u, "ring info address decodes");

    CHECK(AppleBcmWifiParseSharedInfo(tcm, sizeof(tcm), 0x2000u, 0x1000u,
                                      &info) == 0,
          "SharedAddress below TcmBase is rejected");
    CHECK(AppleBcmWifiParseSharedInfo(tcm, 8, 0x1000u, 0x1000u, &info) == 0,
          "truncated TCM buffer is rejected");

    tcm[0] = 99u; /* out-of-range version */
    CHECK(AppleBcmWifiParseSharedInfo(tcm, sizeof(tcm), 0x1000u, 0x1000u,
                                      &info) == 0,
          "out-of-range shared version is rejected");
}

static void
TestIoctlRequestCompletion(void)
{
    APPLE_BCM_WIFI_IOCTL_REQUEST request;
    APPLE_BCM_WIFI_IOCTL_COMPLETION completion;
    uint16_t firmwareStatus = 0xffffu;
    uint16_t responseLength = 0xffffu;
    uint32_t responseBufferId = 0xffffffffu;

    AppleBcmWifiBuildIoctlRequest(&request, APPLE_BCM_WIFI_IOCTL_REQ_PKTID, 3,
                                  1, 0x123456789ABCDEF0ULL, 0, 13);
    CHECK(request.Header.Type == APPLE_BCM_WIFI_MSG_IOCTL_PTR_REQUEST,
          "ioctl request header type set");
    CHECK(request.Header.RequestId == APPLE_BCM_WIFI_IOCTL_REQ_PKTID,
          "ioctl request id is the fixed BRCMF_IOCTL_REQ_PKTID sentinel");
    CHECK(request.BufferAddress.Low == 0x9ABCDEF0u &&
              request.BufferAddress.High == 0x12345678u,
          "ioctl request buffer address split correctly");

    /*
     * The completion's request_id is the IOCTLRESP BUFFER's pktid, not the
     * request's -- msgbuf.c:456 sends the fixed sentinel 0xFFFE on the
     * request and msgbuf.c:866 reads the completion's request_id back as
     * ioctl_resp_pktid. A completion whose request_id is nothing like the
     * request's must therefore still match on transaction id alone.
     */
    memset(&completion, 0, sizeof(completion));
    completion.Header.Type = APPLE_BCM_WIFI_MSG_IOCTL_COMPLETE;
    completion.Header.RequestId = 0x2a; /* a response-buffer pktid */
    completion.TransactionId = 3;
    completion.Completion.Status = 0;
    completion.ResponseLength = 13;
    CHECK(AppleBcmWifiParseIoctlCompletion(&completion, 3, &firmwareStatus,
                                           &responseLength,
                                           &responseBufferId) == 1,
          "a completion whose request id is a response-buffer pktid matches");
    CHECK(firmwareStatus == 0 && responseLength == 13,
          "completion firmware status/response length decode");
    CHECK(responseBufferId == 0x2a,
          "the completion's request id is reported as the response buffer id");

    CHECK(AppleBcmWifiParseIoctlCompletion(&completion, 4, NULL, NULL,
                                           NULL) == 0,
          "mismatched transaction id rejected");
    completion.Header.Type = APPLE_BCM_WIFI_MSG_IOCTL_PTR_REQUEST;
    CHECK(AppleBcmWifiParseIoctlCompletion(&completion, 3, NULL, NULL,
                                           NULL) == 0,
          "a non-completion message type is rejected");
}

static void
TestResponseBufferPost(void)
{
    APPLE_BCM_WIFI_RESPONSE_BUFFER_POST post;

    AppleBcmWifiBuildResponseBufferPost(
        &post, APPLE_BCM_WIFI_MSG_EVENT_BUF_POST, 42, 0x100000200ULL, 2048);
    CHECK(post.Header.Type == APPLE_BCM_WIFI_MSG_EVENT_BUF_POST,
          "response buffer post type set");
    CHECK(post.Header.RequestId == 42, "response buffer post request id set");
    CHECK(post.HostBufferLength == 2048, "response buffer post length set");
    CHECK(post.HostBufferAddress.Low == 0x00000200u &&
              post.HostBufferAddress.High == 0x00000001u,
          "response buffer post address split correctly");
}

static void
TestRingInfoParse(void)
{
    uint8_t tcm[128];
    APPLE_BCM_WIFI_RING_INFO info;
    size_t i;

    memset(tcm, 0, sizeof(tcm));
    for (i = 0; i < sizeof(APPLE_BCM_WIFI_RING_INFO); i++)
        tcm[0x40 + i] = (uint8_t)(i + 1);

    CHECK(AppleBcmWifiParseRingInfo(tcm, sizeof(tcm), 0x1000u, 0x1040u,
                                    &info) == 1,
          "ring info parses at a nonzero offset");
    CHECK(info.RingMemoryAddress == 0x04030201u,
          "ring info first LE32 field decodes");
    CHECK(AppleBcmWifiParseRingInfo(tcm, 4, 0x1000u, 0x1040u, &info) == 0,
          "truncated ring info buffer is rejected");
}

static void
TestRingLayout(void)
{
    struct apple_bcm_wifi_ring_layout layout[APPLE_BCM_WIFI_COMMON_RING_COUNT];

    AppleBcmWifiGetCommonRingLayout(layout);
    CHECK(layout[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT].max_items == 64,
          "H2D control submit depth");
    CHECK(AppleBcmWifiRingItemSize(
              &layout[APPLE_BCM_WIFI_RING_D2H_TX_COMPLETE], 5) == 16,
          "pre-v7 TX complete item size is 16");
    CHECK(AppleBcmWifiRingItemSize(
              &layout[APPLE_BCM_WIFI_RING_D2H_TX_COMPLETE], 7) == 24,
          "v7 TX complete item size is 24");
    CHECK(AppleBcmWifiRingItemSize(
              &layout[APPLE_BCM_WIFI_RING_D2H_RX_COMPLETE], 6) == 32,
          "pre-v7 RX complete item size is 32");
    CHECK(AppleBcmWifiRingItemSize(
              &layout[APPLE_BCM_WIFI_RING_D2H_RX_COMPLETE], 7) == 40,
          "v7 RX complete item size is 40");
}

static void
TestFlowRingIdStart(void)
{
    /*
     * BRCMF_H2D_MSGRING_FLOWRING_IDSTART == 2 (brcmfmac bus.h:17): flow ring
     * ids continue the H2D SUBMISSION ring numbering (control-submit 0,
     * rxpost-submit 1), not the combined 5-ring common numbering. This test
     * previously asserted 5, which is why the wrong value survived review.
     *
     * The equality with the H2D index-slot class is the load-bearing part:
     * pcie.c:1356-1371 gives flow ring i the write-index slot at
     * `h2d_w_idx_ptr + (2 + i) * idx_offset`, so id and slot are the same
     * number and a driver that disagrees posts TX into a ring the firmware
     * is not watching.
     */
    CHECK(APPLE_BCM_WIFI_FLOWRING_ID_START == 2,
          "flow ring ids start at BRCMF_H2D_MSGRING_FLOWRING_IDSTART (2)");
    CHECK(APPLE_BCM_WIFI_FLOWRING_ID_START ==
              APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT,
          "the flow ring's id equals its H2D write-index slot");
}

/*
 * ==========================================================================
 * THE SINGLE-DRAINER ARBITRATION (0.32.0.0).
 * ==========================================================================
 *
 * The property under test is the one the InterruptSeen gate got wrong: the
 * decision to drain must not depend on whether MSI has ever delivered. It is
 * an exhaustive truth table over three booleans, so it is checked
 * exhaustively rather than sampled -- eight cases, all of them.
 */
static void
TestPollDrainArbitration(void)
{
    int ringsLive;
    int mayPost;
    int token;

    for (ringsLive = 0; ringsLive <= 1; ringsLive++) {
        for (mayPost = 0; mayPost <= 1; mayPost++) {
            for (token = 0; token <= 1; token++) {
                int expected = (ringsLive && mayPost && token) ? 1 : 0;

                CHECK(AppleBcmWifiPollShouldDrain(ringsLive, mayPost, token) ==
                          expected,
                      "drain arbitration is exactly ringsLive AND mayPost AND "
                      "token");
            }
        }
    }

    /*
     * The three regressions this function exists to prevent, stated as
     * assertions rather than left to the truth table above to imply.
     */
    /* 1. A drainer that did NOT get the token must never proceed, however
     *    healthy everything else looks. That is the whole mutual-exclusion
     *    guarantee AppleBcmWifiDrainRing() depends on. */
    CHECK(AppleBcmWifiPollShouldDrain(1, 1, 0) == 0,
          "losing the busy token refuses the sweep even when rings are live");
    /* 2. Holding the token is NOT sufficient: draining rings that do not
     *    exist would read TCM indices that were never programmed. */
    CHECK(AppleBcmWifiPollShouldDrain(0, 1, 1) == 0,
          "the token alone does not authorise a sweep of rings that are not "
          "live");
    /* 3. The one that matters on this machine. There is no input here that
     *    could carry "an interrupt has been seen", so no amount of MSI
     *    activity can silence the poll -- which is exactly what happened
     *    before 0.32.0.0 and is the Bluetooth 0.17.0.0 failure mode. A live,
     *    ready, uncontended ring is ALWAYS drainable. */
    CHECK(AppleBcmWifiPollShouldDrain(1, 1, 1) == 1,
          "a live, ready, uncontended ring is always drainable regardless of "
          "interrupt history");
}

/*
 * ==========================================================================
 * THE SIZING QUIRK'S PRECONDITION GATE (0.32.0.0).
 * ==========================================================================
 *
 * This gate is the only thing standing between a default-ON MMIO write and
 * the function that wedged this machine on 2026-08-01, so every refusal path
 * is asserted individually and in the order the implementation checks them --
 * an ordering bug that let a later check mask an earlier one would otherwise
 * be invisible.
 */
static void
TestSizingQuirkPrecondition(void)
{
    const uint32_t required = 0x2128u; /* 0x2000 + 0x124 + 4 */
    const uint32_t goodCmd = 0x00100406u; /* MEASURED at plan time, gen 514 */

    CHECK(AppleBcmWifiSizingQuirkPrecondition(1, 0x10000u, required, goodCmd,
                                              1) ==
              APPLE_BCM_WIFI_SIZING_QUIRK_OK,
          "the measured J414s state (BAR0 0x10000, config 0x04 = 0x00100406, "
          "aperture answering) passes the gate");

    CHECK(AppleBcmWifiSizingQuirkPrecondition(0, 0x10000u, required, goodCmd,
                                              1) ==
              APPLE_BCM_WIFI_SIZING_QUIRK_BAR0_UNMAPPED,
          "an unmapped BAR0 refuses before anything else is considered");

    CHECK(AppleBcmWifiSizingQuirkPrecondition(1, required - 1u, required,
                                              goodCmd, 1) ==
              APPLE_BCM_WIFI_SIZING_QUIRK_BAR0_TOO_SHORT,
          "a BAR0 one byte too short to hold the access refuses");
    CHECK(AppleBcmWifiSizingQuirkPrecondition(1, required, required, goodCmd,
                                              1) ==
              APPLE_BCM_WIFI_SIZING_QUIRK_OK,
          "a BAR0 exactly long enough is accepted (the bound is >=, not >)");

    CHECK(AppleBcmWifiSizingQuirkPrecondition(1, 0x10000u, required,
                                              0xffffffffu, 1) ==
              APPLE_BCM_WIFI_SIZING_QUIRK_CONFIG_ALL_ONES,
          "an all-ones config 0x04 means the function left the bus and "
          "refuses -- and is NOT misreported as memory-decode-off, even "
          "though bit 1 is also set in 0xffffffff");

    /* Memory Space Enable is bit 1. Bus Master (bit 2) and Interrupt Disable
     * (bit 10) set without it must still refuse: BAR decode is off, so the
     * endpoint claims nothing and a store has neither a completion path nor
     * an error path. That is the exact shape of the 2026-08-01 wedge. */
    CHECK(AppleBcmWifiSizingQuirkPrecondition(1, 0x10000u, required,
                                              0x00100404u, 1) ==
              APPLE_BCM_WIFI_SIZING_QUIRK_MEMORY_DECODE_OFF,
          "Command without Memory Space Enable refuses even with Bus Master "
          "set");

    CHECK(AppleBcmWifiSizingQuirkPrecondition(1, 0x10000u, required, goodCmd,
                                              0) ==
              APPLE_BCM_WIFI_SIZING_QUIRK_APERTURE_SILENT,
          "an aperture that answered all-ones to the unconditional read-only "
          "pass refuses the write-back");

    /* The ordering property, stated directly: with EVERY precondition broken
     * at once the FIRST one still wins, so a record names the condition to
     * fix rather than whichever check happens to run last. */
    CHECK(AppleBcmWifiSizingQuirkPrecondition(0, 0u, required, 0xffffffffu,
                                              0) ==
              APPLE_BCM_WIFI_SIZING_QUIRK_BAR0_UNMAPPED,
          "with everything broken the first refusal wins");
}

static void
TestTxFramePlan(void)
{
    struct apple_bcm_wifi_tx_frame_plan plan;
    uint8_t frame[64];
    static const uint8_t destination[6] = {0x10u, 0x11u, 0x12u,
                                            0x13u, 0x14u, 0x15u};
    static const uint8_t source[6] = {0x20u, 0x21u, 0x22u,
                                      0x23u, 0x24u, 0x25u};
    size_t index;

    memset(frame, 0, sizeof(frame));
    memcpy(frame, destination, sizeof(destination));
    memcpy(frame + 6u, source, sizeof(source));
    frame[12] = 0x08u;
    frame[13] = 0x00u;
    CHECK(AppleBcmWifiPlanTxFrame(frame, APPLE_BCM_WIFI_TX_PREFIX_SIZE,
                                  sizeof(frame), &plan) == 1 &&
              plan.kind == APPLE_BCM_WIFI_TX_FRAME_ETHERNET &&
              plan.payload_offset == APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE &&
              plan.ethernet_length == sizeof(frame) &&
              memcmp(plan.ethernet_header, frame,
                     APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE) == 0,
          "an Ethernet packet remains byte-for-byte Ethernet");

    /* To-DS station transmit: DA is Address3 and SA is Address2. */
    memset(frame, 0, sizeof(frame));
    frame[0] = 0x08u;
    frame[1] = 0x01u;
    memcpy(frame + 10u, source, sizeof(source));
    memcpy(frame + 16u, destination, sizeof(destination));
    frame[24] = 0xaau;
    frame[25] = 0xaau;
    frame[26] = 0x03u;
    frame[30] = 0x08u;
    frame[31] = 0x00u;
    for (index = 32u; index < sizeof(frame); ++index)
        frame[index] = (uint8_t)index;
    CHECK(AppleBcmWifiPlanTxFrame(frame, APPLE_BCM_WIFI_TX_PREFIX_SIZE,
                                  sizeof(frame), &plan) == 1 &&
              plan.kind == APPLE_BCM_WIFI_TX_FRAME_NATIVE_WIFI &&
              plan.frame_control == 0x0108u &&
              plan.payload_offset == 32u && plan.ethernet_length == 46u &&
              memcmp(plan.ethernet_header, destination, 6u) == 0 &&
              memcmp(plan.ethernet_header + 6u, source, 6u) == 0 &&
              plan.ethernet_header[12] == 0x08u &&
              plan.ethernet_header[13] == 0x00u,
          "To-DS native Wi-Fi plans the same Ethernet frame as the golden "
          "translator");

    /* From-DS station receive shape: DA is Address1 and SA is Address3. */
    frame[1] = 0x02u;
    memcpy(frame + 4u, destination, sizeof(destination));
    memcpy(frame + 16u, source, sizeof(source));
    CHECK(AppleBcmWifiPlanTxFrame(frame, APPLE_BCM_WIFI_TX_PREFIX_SIZE,
                                  sizeof(frame), &plan) == 1 &&
              plan.kind == APPLE_BCM_WIFI_TX_FRAME_NATIVE_WIFI &&
              memcmp(plan.ethernet_header, destination, 6u) == 0 &&
              memcmp(plan.ethernet_header + 6u, source, 6u) == 0,
          "From-DS address selection is preserved");

    /* Four-address QoS + ordered frame uses the maximum 36-byte MAC header,
     * proving the fixed 44-byte prefix covers every byte the planner reads. */
    memset(frame, 0, sizeof(frame));
    frame[0] = 0x88u;
    frame[1] = 0x83u;
    memcpy(frame + 16u, destination, sizeof(destination));
    memcpy(frame + 24u, source, sizeof(source));
    frame[36] = 0xaau;
    frame[37] = 0xaau;
    frame[38] = 0x03u;
    frame[42] = 0x86u;
    frame[43] = 0xddu;
    CHECK(AppleBcmWifiPlanTxFrame(frame, APPLE_BCM_WIFI_TX_PREFIX_SIZE,
                                  sizeof(frame), &plan) == 1 &&
              plan.kind == APPLE_BCM_WIFI_TX_FRAME_NATIVE_WIFI &&
              plan.payload_offset == APPLE_BCM_WIFI_TX_PREFIX_SIZE &&
              plan.ethernet_length == 34u &&
              memcmp(plan.ethernet_header, destination, 6u) == 0 &&
              memcmp(plan.ethernet_header + 6u, source, 6u) == 0 &&
              plan.ethernet_header[12] == 0x86u &&
              plan.ethernet_header[13] == 0xddu,
          "the maximum native header is planned without reading past prefix");

    frame[36] = 0u;
    CHECK(AppleBcmWifiPlanTxFrame(frame, APPLE_BCM_WIFI_TX_PREFIX_SIZE,
                                  sizeof(frame), &plan) == 1 &&
              plan.kind == APPLE_BCM_WIFI_TX_FRAME_INVALID_NATIVE_WIFI &&
              plan.payload_offset == APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE &&
              plan.ethernet_length == sizeof(frame),
          "a data-looking packet without SNAP keeps the golden Ethernet "
          "fallback");

    CHECK(AppleBcmWifiPlanTxFrame(frame,
                                  APPLE_BCM_WIFI_TX_PREFIX_SIZE - 1u,
                                  sizeof(frame), &plan) == 0,
          "a truncated inspection prefix is rejected");
    CHECK(AppleBcmWifiPlanTxFrame(frame, 13u, 13u, &plan) == 0,
          "a frame shorter than an Ethernet header is rejected");
    CHECK(AppleBcmWifiPlanTxFrame(NULL, 0u, sizeof(frame), &plan) == 0 &&
              AppleBcmWifiPlanTxFrame(frame, sizeof(frame), sizeof(frame),
                                      NULL) == 0,
          "NULL planner inputs are rejected");
}

/*
 * Leaving D0. MEASURED on the J514s: a PASSIVE_LEVEL BAR0 read took a
 * synchronous external abort (ESR 0x92000410) about 200 s into a boot. With
 * no EvtDeviceD0Exit registered, nothing stopped the BAR readers before the
 * framework moved the function to D3hot, and the release quiesce ran after
 * that. The plan below is the fix's contract, pinned bit by bit.
 */
static void
TestD0ExitPlan(void)
{
    const uint32_t always = APPLE_BCM_WIFI_D0_EXIT_STOP_POLL |
                            APPLE_BCM_WIFI_D0_EXIT_DRAIN |
                            APPLE_BCM_WIFI_D0_EXIT_CLOSE_GATE;
    const uint32_t device = APPLE_BCM_WIFI_D0_EXIT_HW_STOP |
                            APPLE_BCM_WIFI_D0_EXIT_QUIESCE;
    uint32_t plan;
    uint32_t target;

    plan = AppleBcmWifiPlanD0Exit(APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3_FINAL, 0,
                                  0);
    CHECK(plan == (always | device | APPLE_BCM_WIFI_D0_EXIT_FINAL),
          "D3Final on real hardware stops, drains, quiesces in D0, closes");

    /* The order the driver runs them in is the bit order: the drain must
     * finish before the device steps, and the gate closes last, so the
     * quiesce still has a decoding function under it. */
    CHECK(APPLE_BCM_WIFI_D0_EXIT_STOP_POLL < APPLE_BCM_WIFI_D0_EXIT_DRAIN &&
              APPLE_BCM_WIFI_D0_EXIT_DRAIN < APPLE_BCM_WIFI_D0_EXIT_HW_STOP &&
              APPLE_BCM_WIFI_D0_EXIT_HW_STOP <
                  APPLE_BCM_WIFI_D0_EXIT_QUIESCE &&
              APPLE_BCM_WIFI_D0_EXIT_QUIESCE <
                  APPLE_BCM_WIFI_D0_EXIT_CLOSE_GATE,
          "the step bits are in execution order");

    /* MEASURED: the third copy of the abort came during Start -> Shut down
     * with Fast Startup on, i.e. a hibernate. A sleep/hibernate exit gets
     * no ReleaseHardware afterwards, so D0Exit is the only place anything
     * stops the readers -- and the firmware does not survive the trip. */
    for (target = APPLE_BCM_WIFI_WDF_POWER_DEVICE_D1;
         target <= APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3; target++) {
        plan = AppleBcmWifiPlanD0Exit(target, 0, 0);
        CHECK(plan == (always | device |
                       APPLE_BCM_WIFI_D0_EXIT_RESTART_ON_REENTRY),
              "a sleep/hibernate/Fast Startup exit quiesces in D0, closes "
              "the gate, and restarts the device if D0 comes back");
    }
    CHECK((AppleBcmWifiPlanD0Exit(APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3_FINAL, 0,
                                  0) &
           APPLE_BCM_WIFI_D0_EXIT_RESTART_ON_REENTRY) == 0u,
          "D3Final never plans a re-entry restart: ReleaseHardware follows");
    CHECK(AppleBcmWifiPlanD0Exit(
              APPLE_BCM_WIFI_WDF_POWER_DEVICE_PREPARE_FOR_HIBERNATION, 0, 0) ==
              always,
          "the hibernation-path target leaves the firmware alone but still "
          "closes the gate");

    CHECK(AppleBcmWifiPlanD0Exit(APPLE_BCM_WIFI_WDF_POWER_DEVICE_INVALID, 0,
                                 0) ==
              (always | device | APPLE_BCM_WIFI_D0_EXIT_FINAL),
          "an invalid target fails closed: the firmware is quiesced");
    CHECK(AppleBcmWifiPlanD0Exit(7u, 0, 0) ==
              (always | device | APPLE_BCM_WIFI_D0_EXIT_FINAL),
          "a target past the WDF enum fails closed");

    plan = AppleBcmWifiPlanD0Exit(APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3_FINAL, 1,
                                  0);
    CHECK((plan & device) == 0u && (plan & always) == always &&
              (plan & APPLE_BCM_WIFI_D0_EXIT_SYNTHETIC) != 0u,
          "a synthetic device plans no device access");

    plan = AppleBcmWifiPlanD0Exit(APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3_FINAL, 0,
                                  1);
    CHECK((plan & device) == 0u && (plan & always) == always &&
              (plan & APPLE_BCM_WIFI_D0_EXIT_ALREADY_CLOSED) != 0u &&
              (plan & APPLE_BCM_WIFI_D0_EXIT_FINAL) != 0u,
          "a gate a failed D0 entry already closed is never reopened by "
          "D0Exit: no second quiesce, no device access");
    plan = AppleBcmWifiPlanD0Exit(APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3, 0, 1);
    CHECK((plan & (device | APPLE_BCM_WIFI_D0_EXIT_RESTART_ON_REENTRY)) ==
              0u,
          "a closed gate plans no device step and no restart on any target");
    plan = AppleBcmWifiPlanD0Exit(APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3, 1, 0);
    CHECK((plan & (device | APPLE_BCM_WIFI_D0_EXIT_RESTART_ON_REENTRY)) ==
              0u,
          "a synthetic device plans no device step and no restart");

    CHECK(AppleBcmWifiD0ExitTargetIsFinal(
              APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3_FINAL) == 1 &&
              AppleBcmWifiD0ExitTargetIsFinal(
                  APPLE_BCM_WIFI_WDF_POWER_DEVICE_D3) == 0,
          "only D3Final is final among the WDF targets");
}

/* The release quiesce's own refusal set. Any SKIPPED_* bit means no bus
 * access at all for that attempt. */
static void
TestReleaseQuiescePreconditions(void)
{
    const uint32_t skips = APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_CHIP |
                           APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BAR0 |
                           APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BUS |
                           APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NOT_D0;

    CHECK(AppleBcmWifiReleaseQuiescePreconditions(1, 1, 1, 0) ==
              APPLE_BCM_WIFI_RELEASE_QUIESCE_ATTEMPTED,
          "an identified, mapped, bus-held device with an open gate proceeds");

    CHECK(AppleBcmWifiReleaseQuiescePreconditions(1, 1, 1, 1) ==
              (APPLE_BCM_WIFI_RELEASE_QUIESCE_ATTEMPTED |
               APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NOT_D0),
          "ReleaseHardware after D0Exit refuses: the function is in D3hot");

    CHECK((AppleBcmWifiReleaseQuiescePreconditions(0, 1, 1, 0) & skips) ==
              APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_CHIP &&
              (AppleBcmWifiReleaseQuiescePreconditions(1, 0, 1, 0) & skips) ==
                  APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BAR0 &&
              (AppleBcmWifiReleaseQuiescePreconditions(1, 1, 0, 0) & skips) ==
                  APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BUS,
          "each v46 refusal keeps its own bit");

    CHECK(AppleBcmWifiReleaseQuiescePreconditions(0, 0, 0, 1) ==
              (APPLE_BCM_WIFI_RELEASE_QUIESCE_ATTEMPTED | skips),
          "every failed precondition is recorded, not just the first");

    CHECK((AppleBcmWifiReleaseQuiescePreconditions(0, 0, 0, 1) &
           (APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_RAN |
            APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_FAILED)) == 0u,
          "a refusal never claims the reset ran or failed");
}

/* The config-space D0 proof taken before the release reset touches BAR0. */
static void
TestFunctionDecodeClassify(void)
{
    /* BCM4388 function 0 as configured in D0: vendor 0x14e4, Command with
     * MSE and bus master set; PMCSR power state 0. */
    const uint32_t vendorDevice = 0x443314e4u;
    const uint32_t goodCmd = 0x00100406u;
    const uint32_t pmcsrD0 = 0x00000008u; /* No_Soft_Reset, D0 */
    const uint32_t pmcsrD3 = 0x0000000bu; /* No_Soft_Reset, D3hot */
    uint32_t verdict;

    verdict = AppleBcmWifiClassifyFunctionDecode(vendorDevice, goodCmd, 1,
                                                 pmcsrD0);
    CHECK(verdict == APPLE_BCM_WIFI_FUNCTION_DECODE_D0 &&
              AppleBcmWifiFunctionDecodePermitsBarAccess(verdict),
          "D0 with Memory Space Enable permits the BAR access");

    verdict = AppleBcmWifiClassifyFunctionDecode(vendorDevice, goodCmd, 1,
                                                 pmcsrD3);
    CHECK(verdict == APPLE_BCM_WIFI_FUNCTION_DECODE_NOT_D0 &&
              !AppleBcmWifiFunctionDecodePermitsBarAccess(verdict),
          "D3hot refuses even with Memory Space Enable still set -- the "
          "shape ReleaseHardware sees after the Dx IRP");

    CHECK(AppleBcmWifiClassifyFunctionDecode(vendorDevice, goodCmd, 1,
                                             0x00000001u) ==
              APPLE_BCM_WIFI_FUNCTION_DECODE_NOT_D0 &&
              AppleBcmWifiClassifyFunctionDecode(vendorDevice, goodCmd, 1,
                                                 0x00000002u) ==
                  APPLE_BCM_WIFI_FUNCTION_DECODE_NOT_D0,
          "D1 and D2 refuse");

    verdict = AppleBcmWifiClassifyFunctionDecode(vendorDevice,
                                                 goodCmd & ~0x2u, 1, pmcsrD0);
    CHECK(verdict == APPLE_BCM_WIFI_FUNCTION_DECODE_MEMORY_DISABLED &&
              !AppleBcmWifiFunctionDecodePermitsBarAccess(verdict),
          "D0 with Memory Space Enable clear (an FLR) refuses");

    CHECK(AppleBcmWifiClassifyFunctionDecode(0xffffffffu, 0xffffffffu, 1,
                                             0xffffffffu) ==
              APPLE_BCM_WIFI_FUNCTION_DECODE_FUNCTION_GONE,
          "all-ones config space is a function that left the bus, not a "
          "D3hot one with every bit set");
    CHECK(AppleBcmWifiClassifyFunctionDecode(vendorDevice, 0xffffffffu, 1,
                                             pmcsrD0) ==
              APPLE_BCM_WIFI_FUNCTION_DECODE_FUNCTION_GONE &&
              AppleBcmWifiClassifyFunctionDecode(vendorDevice, goodCmd, 1,
                                                 0xffffffffu) ==
                  APPLE_BCM_WIFI_FUNCTION_DECODE_FUNCTION_GONE &&
              AppleBcmWifiClassifyFunctionDecode(0x44330000u, goodCmd, 1,
                                                 pmcsrD0) ==
                  APPLE_BCM_WIFI_FUNCTION_DECODE_FUNCTION_GONE,
          "an all-ones Command/Status or PMCSR, or vendor 0, is gone");

    verdict = AppleBcmWifiClassifyFunctionDecode(vendorDevice, goodCmd, 0,
                                                 pmcsrD0);
    CHECK(verdict == APPLE_BCM_WIFI_FUNCTION_DECODE_PM_UNREADABLE &&
              !AppleBcmWifiFunctionDecodePermitsBarAccess(verdict),
          "no PM capability fails closed");

    CHECK(!AppleBcmWifiFunctionDecodePermitsBarAccess(
              APPLE_BCM_WIFI_FUNCTION_DECODE_UNKNOWN) &&
              !AppleBcmWifiFunctionDecodePermitsBarAccess(
                  APPLE_BCM_WIFI_FUNCTION_DECODE_CONFIG_UNREADABLE),
          "an unread or unreadable proof never permits access");
}

int
main(void)
{
    TestSyntheticBarClassify();
    TestPhysicalBarClassify();
    TestFirmwareRamWindowFitsBar2();
    TestChipIdDecode();
    TestSharedInfoParse();
    TestIoctlRequestCompletion();
    TestResponseBufferPost();
    TestRingInfoParse();
    TestRingLayout();
    TestFlowRingIdStart();
    TestPollDrainArbitration();
    TestSizingQuirkPrecondition();
    TestTxFramePlan();
    TestD0ExitPlan();
    TestReleaseQuiescePreconditions();
    TestFunctionDecodeClassify();

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmWifiCoreTests: all tests passed\n");
    return 0;
}
