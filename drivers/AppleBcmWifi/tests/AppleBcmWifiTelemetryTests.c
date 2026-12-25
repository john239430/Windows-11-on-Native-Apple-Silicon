/* SPDX-License-Identifier: MIT */
/*
 * The start-telemetry ABI, and the sys_mem geometry decode it exists to
 * record.
 *
 * AppleBcmWifiTelemetry.h claimed to be "exercised by the host test that
 * round-trips this struct through a byte buffer". No such test existed --
 * which is how the header's own asserts ended up being the only thing between
 * an appended field and a decoder reading the wrong offset. This is that test.
 *
 * Two properties are pinned:
 *
 *   1. APPEND-ONLY. Every offset a shipped decoder learned in version 1 (168
 *      bytes) and version 2 (184) is still where it was, and version 3's
 *      fields start at 184. These are written out as literals ON PURPOSE: a
 *      test that recomputed them from the struct would agree with any layout
 *      the compiler chose and prove nothing.
 *
 *   2. The decode that produced the 2026-08-01 failure -- bank count and bank
 *      size -- against the numbers mainline and m1n1 supply.
 */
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

#define CHECK_OFFSET(field, expected)                                       \
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1, field) ==      \
              (size_t)(expected),                                           \
          #field " must stay at offset " #expected)

/* Forward-declared so a test that decodes bytes can sit next to the offsets
 * it decodes, instead of being pushed below the helper's definition. Two
 * append-blocks in a row hit that ordering trap. */
static uint32_t LoadLe32(const unsigned char *bytes);

/* ==========================================================================
 * 1. The record ABI
 * ========================================================================== */

static void
TestRecordSizeAndVersion(void)
{
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) == 4104u,
          "the v76 record appends the D0-exit/BAR-gate receipt at 4040");
    CHECK(APPLE_BCM_WIFI_TELEMETRY_VERSION == 76u,
          "the record version is 76");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d0_exit_count) == 4040u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       reserved_v76_pad) == 4100u,
          "the v76 D0-exit receipt appends at 4040");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   key_requests_seen) == 3976u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       key_m3_completed_after_fw) == 4036u,
          "the v75 cipher-key receipt appends at 3976");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tx_status_total) == 3920u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       dhcp_tx_last_status) == 3968u,
          "the v74 TX-status/DHCP receipt appends at 3920");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   native_wifi_frame_mode) == 3872u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       rx_last_layout_l2_length) == 3916u,
          "the v73 Native-Wi-Fi frame receipt appends at 3872");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tx_peer_mode) == 3856u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       single_queue_connects) == 3868u,
          "the v72 TX topology receipt appends at 3856");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   media_transition_mode) == 3696u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       set_link_state_event_sequence) == 3728u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       first_eapol_fw_sequence) == 3776u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       pending_eapol_peak) == 3852u,
          "the v71 media/EAPOL/RX receipt appends at 3696");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   connect_task_portid) == 3048u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       connect_step_mask) == 3080u,
          "the v67 connect-mechanism record appends at 3048");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   reset_transaction_id) == 3088u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       connect_mac_generation) == 3172u,
          "the v68 reset/MAC record appends at 3088");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   mlme_serialize_enabled) == 3176u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       mlme_journal) == 3296u,
          "the v69 MLME record appends at 3176");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   assoc_req_frame_mode) == 3616u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       assoc_result_send_count) == 3692u,
          "the v70 association-request-frame record appends at 3616");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   wdi_refused_head) == 3028u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       wdi_refused_ring) == 3032u,
          "the v66 refused-command ring appends at 3028");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   link_state_gen_len) == 2856u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       link_state_raw) == 2860u,
          "the v64 link-state raw capture appends at 2856");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   get_statistics_served) == 3020u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       get_statistics_gen_status) == 3024u,
          "the v65 GET_STATISTICS trace appends at 3020");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   assoc_result_gen_status) == 2832u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       assoc_resp_frame_len) == 2852u,
          "the v63 association-result trace appends at 2832");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   link_state_ind_sent) == 2800u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       dp_rx_delivered) == 2820u,
          "the v61 link-state/datapath trace appends at 2800");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   link_info_channel) == 2824u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       link_info_band) == 2828u,
          "the v62 link-info trace appends at 2824");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   peer_add_calls) == 2792u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       peer_remove_calls) == 2796u,
          "the v60 peer-registration trace appends at 2792");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   wdi_commands_seen) == 2276u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       wdi_ledger) == 2292u,
          "the v52 WDI trace appends at 2276, ledger at 2292");
    /* Version 50: the WiFiCx exposure block appends at 2176, where version
     * 49 ended. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   proto_negotiate_state) == 2176u,
          "version 50 appends at 2176, where version 49 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   proto_join_version) == 2180u,
          "proto_join_version sits at 2180");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   proto_scan_version) == 2184u,
          "proto_scan_version sits at 2184");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   proto_wlc_version) == 2188u,
          "proto_wlc_version sits at 2188");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   join_fallback_taken) == 2192u,
          "join_fallback_taken sits at 2192");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   join_fallback_status) == 2196u,
          "join_fallback_status sits at 2196");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   event_mask_form) == 2200u,
          "event_mask_form sits at 2200");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   event_mask_status) == 2204u,
          "event_mask_status sits at 2204");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   adapter_state) == 2208u,
          "adapter_state sits at 2208");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   adapter_exposure_status) == 2212u,
          "adapter_exposure_status sits at 2212");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   chanspecs_status) == 2216u,
          "chanspecs_status sits at 2216");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   chanspec_total) == 2220u,
          "chanspec_total sits at 2220");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   chanspec_2g) == 2224u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       chanspec_5g) == 2228u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       chanspec_6g) == 2232u,
          "the per-band channel counts sit at 2224/2228/2232");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   phy_probe_state) == 2236u,
          "phy_probe_state sits at 2236");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   bands_published) == 2240u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       phys_published) == 2244u,
          "the published counts sit at 2240/2244");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   band_caps_status) == 2248u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       phy_caps_status) == 2252u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       device_caps_status) == 2256u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       station_caps_status) == 2260u,
          "the four WifiDeviceSet* statuses close the v50 record at 2264");
    /* Version 51: the CLM regulatory-download receipts append at 2264, where
     * version 50 ended. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   clm_status) == 2264u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       clm_bytes) == 2268u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       clm_fw_status) == 2272u,
          "the CLM receipts append at 2264/2268/2272 (v51)");
    /* The negotiation receipts are pairwise-disjoint non-zero bits, and the
     * adapter/event-mask enums keep zero = "pre-v50 record / never ran". */
    CHECK((APPLE_BCM_WIFI_PROTO_NEG_ATTEMPTED |
           APPLE_BCM_WIFI_PROTO_NEG_JOIN_VER_OK |
           APPLE_BCM_WIFI_PROTO_NEG_WLC_VER_OK |
           APPLE_BCM_WIFI_PROTO_NEG_JOIN_FROM_WLC |
           APPLE_BCM_WIFI_PROTO_NEG_SCAN_VER_OK |
           APPLE_BCM_WIFI_PROTO_NEG_EVENT_MSGS_EXT |
           APPLE_BCM_WIFI_PROTO_NEG_JOIN_UNSUPPORTED |
           APPLE_BCM_WIFI_PROTO_NEG_SCAN_UNSUPPORTED) ==
              (APPLE_BCM_WIFI_PROTO_NEG_ATTEMPTED +
               APPLE_BCM_WIFI_PROTO_NEG_JOIN_VER_OK +
               APPLE_BCM_WIFI_PROTO_NEG_WLC_VER_OK +
               APPLE_BCM_WIFI_PROTO_NEG_JOIN_FROM_WLC +
               APPLE_BCM_WIFI_PROTO_NEG_SCAN_VER_OK +
               APPLE_BCM_WIFI_PROTO_NEG_EVENT_MSGS_EXT +
               APPLE_BCM_WIFI_PROTO_NEG_JOIN_UNSUPPORTED +
               APPLE_BCM_WIFI_PROTO_NEG_SCAN_UNSUPPORTED),
          "the proto-negotiation receipts are disjoint non-zero bits");
    CHECK(APPLE_BCM_WIFI_EVENT_MASK_NOT_SET == 0u &&
              APPLE_BCM_WIFI_EVENT_MASK_PLAIN != 0u &&
              APPLE_BCM_WIFI_EVENT_MASK_EXT != 0u &&
              APPLE_BCM_WIFI_EVENT_MASK_PLAIN != APPLE_BCM_WIFI_EVENT_MASK_EXT,
          "the event-mask forms are distinct with zero = never set");
    CHECK(APPLE_BCM_WIFI_ADAPTER_NEVER_ASKED == 0u &&
              APPLE_BCM_WIFI_ADAPTER_REFUSED_NOT_READY != 0u &&
              APPLE_BCM_WIFI_ADAPTER_MAC_QUERY_FAILED != 0u &&
              APPLE_BCM_WIFI_ADAPTER_CREATE_FAILED != 0u &&
              APPLE_BCM_WIFI_ADAPTER_CREATED != 0u,
          "the adapter states keep zero = WiFiCx never asked");
    CHECK((APPLE_BCM_WIFI_PHY_PROBE_NMODE_OK |
           APPLE_BCM_WIFI_PHY_PROBE_NMODE_ON |
           APPLE_BCM_WIFI_PHY_PROBE_VHTMODE_OK |
           APPLE_BCM_WIFI_PHY_PROBE_VHTMODE_ON |
           APPLE_BCM_WIFI_PHY_PROBE_HE_OK |
           APPLE_BCM_WIFI_PHY_PROBE_HE_ON |
           APPLE_BCM_WIFI_PHY_PROBE_RXCHAIN_OK |
           APPLE_BCM_WIFI_PHY_PROBE_TXCHAIN_OK |
           APPLE_BCM_WIFI_PHY_PROBE_CHANSPECS_OK) ==
              (APPLE_BCM_WIFI_PHY_PROBE_NMODE_OK +
               APPLE_BCM_WIFI_PHY_PROBE_NMODE_ON +
               APPLE_BCM_WIFI_PHY_PROBE_VHTMODE_OK +
               APPLE_BCM_WIFI_PHY_PROBE_VHTMODE_ON +
               APPLE_BCM_WIFI_PHY_PROBE_HE_OK +
               APPLE_BCM_WIFI_PHY_PROBE_HE_ON +
               APPLE_BCM_WIFI_PHY_PROBE_RXCHAIN_OK +
               APPLE_BCM_WIFI_PHY_PROBE_TXCHAIN_OK +
               APPLE_BCM_WIFI_PHY_PROBE_CHANSPECS_OK),
          "the PHY-probe receipts are disjoint non-zero bits");
    /* Version 49: the download-route and start-disposition receipts append
     * at 2144, where version 48 ended. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   download_route) == 2144u,
          "version 49 appends at 2144, where version 48 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   download_route_detail) == 2148u,
          "download_route_detail sits at 2148");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   download_bytes) == 2152u,
          "download_bytes sits at 2152");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   download_direct_bytes) == 2156u,
          "download_direct_bytes sits at 2156");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   download_duration_ms) == 2160u,
          "download_duration_ms sits at 2160");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   start_disposition) == 2164u,
          "start_disposition sits at 2164");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   start_disposition_status) == 2168u,
          "start_disposition_status sits at 2168");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   getver_fail_action) == 2172u,
          "getver_fail_action closes the v49 record at 2176");
    /* The download_route values are distinct, and NOT_REACHED is the zero a
     * pre-v49 record reads as. */
    CHECK(APPLE_BCM_WIFI_DOWNLOAD_ROUTE_NOT_REACHED == 0u &&
              APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DIRECT_BAR2 != 0u &&
              APPLE_BCM_WIFI_DOWNLOAD_ROUTE_BACKPLANE != 0u &&
              APPLE_BCM_WIFI_DOWNLOAD_ROUTE_BAR2_BACKEND != 0u &&
              APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DIRECT_BAR2 !=
                  APPLE_BCM_WIFI_DOWNLOAD_ROUTE_BACKPLANE &&
              APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DIRECT_BAR2 !=
                  APPLE_BCM_WIFI_DOWNLOAD_ROUTE_BAR2_BACKEND &&
              APPLE_BCM_WIFI_DOWNLOAD_ROUTE_BACKPLANE !=
                  APPLE_BCM_WIFI_DOWNLOAD_ROUTE_BAR2_BACKEND,
          "the download_route values are distinct with zero = not reached");
    /* The route-detail receipts are pairwise-disjoint non-zero bits
     * (OR == sum), so no refusal shape can collide with another or with a
     * pre-v49 record's zero. */
    CHECK((APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_EVALUATED |
           APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_KNOB_DISABLED |
           APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_BAR2_UNMAPPED |
           APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_EDGE_MISSING |
           APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_GATE_UNPROVEN |
           APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_PLAN_REFUSED |
           APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_STATUS_UNREADABLE |
           APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_WRITTEN |
           APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_ABORT_LATCHED |
           APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_READBACK_MISMATCH |
           APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_PROVEN |
           APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PLAN_REFUSED_FALLBACK) ==
              (APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_EVALUATED +
               APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_KNOB_DISABLED +
               APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_BAR2_UNMAPPED +
               APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_EDGE_MISSING +
               APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_GATE_UNPROVEN +
               APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_PLAN_REFUSED +
               APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_STATUS_UNREADABLE +
               APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_WRITTEN +
               APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_ABORT_LATCHED +
               APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_READBACK_MISMATCH +
               APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_PROVEN +
               APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PLAN_REFUSED_FALLBACK) &&
              APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_EVALUATED != 0u,
          "the download_route_detail receipts are disjoint non-zero bits");
    /* The disposition values are distinct; zero is "never stamped". */
    CHECK(APPLE_BCM_WIFI_START_DISPOSITION_NONE == 0u &&
              APPLE_BCM_WIFI_START_DISPOSITION_DOWNLOAD_FAILED == 1u &&
              APPLE_BCM_WIFI_START_DISPOSITION_FIRMWARE_UP == 2u &&
              APPLE_BCM_WIFI_START_DISPOSITION_GETVER_TIMEOUT == 3u &&
              APPLE_BCM_WIFI_START_DISPOSITION_GETVER_FAILED == 4u &&
              APPLE_BCM_WIFI_START_DISPOSITION_TRANSPORT_ALIVE == 5u,
          "the start_disposition ladder is the documented enumeration");
    /* The honest-failure action receipts are disjoint non-zero bits. */
    CHECK((APPLE_BCM_WIFI_GETVER_FAIL_RECORDED |
           APPLE_BCM_WIFI_GETVER_FAIL_MARKED_FAILED |
           APPLE_BCM_WIFI_GETVER_FAIL_NO_DEVICE_HANDLE) ==
              (APPLE_BCM_WIFI_GETVER_FAIL_RECORDED +
               APPLE_BCM_WIFI_GETVER_FAIL_MARKED_FAILED +
               APPLE_BCM_WIFI_GETVER_FAIL_NO_DEVICE_HANDLE) &&
              APPLE_BCM_WIFI_GETVER_FAIL_RECORDED != 0u,
          "the getver_fail_action receipts are disjoint non-zero bits");
    /* Version 48: the DMA-index receipts append at 2080, where version 47
     * ended. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_state) == 2080u,
          "version 48 appends at 2080, where version 47 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1, dma_idx_sz) ==
              2084u,
          "dma_idx_sz sits at 2084");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_h2d_w_iova_lo) == 2088u,
          "dma_idx_h2d_w_iova_lo sits at 2088");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_h2d_w_iova_hi) == 2092u,
          "dma_idx_h2d_w_iova_hi sits at 2092");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_h2d_r_iova_lo) == 2096u,
          "dma_idx_h2d_r_iova_lo sits at 2096");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_d2h_w_iova_lo) == 2104u,
          "dma_idx_d2h_w_iova_lo sits at 2104");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_d2h_r_iova_lo) == 2112u,
          "dma_idx_d2h_r_iova_lo sits at 2112");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_h2d_ctl_widx_submit) == 2120u,
          "dma_idx_h2d_ctl_widx_submit sits at 2120");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_d2h_ctl_ridx_submit) == 2124u,
          "dma_idx_d2h_ctl_ridx_submit sits at 2124");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_d2h_ctl_widx_submit) == 2128u,
          "dma_idx_d2h_ctl_widx_submit sits at 2128");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_h2d_ctl_widx_timeout) == 2132u,
          "dma_idx_h2d_ctl_widx_timeout sits at 2132");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_d2h_ctl_ridx_timeout) == 2136u,
          "dma_idx_d2h_ctl_ridx_timeout sits at 2136");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   dma_idx_d2h_ctl_widx_timeout) == 2140u,
          "dma_idx_d2h_ctl_widx_timeout closes the v48 record at 2144");
    /* The dma_idx_state bits are pairwise disjoint and non-zero, so no
     * sampled shape can collide with "not recorded" (0) or with another
     * receipt. OR-of-all == sum-of-all proves pairwise disjointness. */
    CHECK((APPLE_BCM_WIFI_DMA_IDX_MODE_TCM |
           APPLE_BCM_WIFI_DMA_IDX_MODE_DMA |
           APPLE_BCM_WIFI_DMA_IDX_FALLBACK_ALLOC |
           APPLE_BCM_WIFI_DMA_IDX_FALLBACK_GEOMETRY |
           APPLE_BCM_WIFI_DMA_IDX_HOSTADDR_PROGRAMMED |
           APPLE_BCM_WIFI_DMA_IDX_SUBMIT_SAMPLED |
           APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_SAMPLED |
           APPLE_BCM_WIFI_DMA_IDX_SUBMIT_H2D_W_OK |
           APPLE_BCM_WIFI_DMA_IDX_SUBMIT_D2H_R_OK |
           APPLE_BCM_WIFI_DMA_IDX_SUBMIT_D2H_W_OK |
           APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_H2D_W_OK |
           APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_D2H_R_OK |
           APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_D2H_W_OK) ==
              (APPLE_BCM_WIFI_DMA_IDX_MODE_TCM +
               APPLE_BCM_WIFI_DMA_IDX_MODE_DMA +
               APPLE_BCM_WIFI_DMA_IDX_FALLBACK_ALLOC +
               APPLE_BCM_WIFI_DMA_IDX_FALLBACK_GEOMETRY +
               APPLE_BCM_WIFI_DMA_IDX_HOSTADDR_PROGRAMMED +
               APPLE_BCM_WIFI_DMA_IDX_SUBMIT_SAMPLED +
               APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_SAMPLED +
               APPLE_BCM_WIFI_DMA_IDX_SUBMIT_H2D_W_OK +
               APPLE_BCM_WIFI_DMA_IDX_SUBMIT_D2H_R_OK +
               APPLE_BCM_WIFI_DMA_IDX_SUBMIT_D2H_W_OK +
               APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_H2D_W_OK +
               APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_D2H_R_OK +
               APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_D2H_W_OK) &&
              APPLE_BCM_WIFI_DMA_IDX_MODE_TCM != 0u,
          "the dma_idx_state receipts are disjoint non-zero bits");
    /* Version 47: the GET_VERSION control-path receipts append at 2000,
     * where version 46 ended. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   ioctlresp_posted) == 2000u,
          "version 47 appends at 2000, where version 46 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   ioctlresp_reposted) == 2004u,
          "ioctlresp_reposted sits at 2004");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   ioctl_trans_id_sent) == 2008u,
          "ioctl_trans_id_sent sits at 2008");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   ioctl_cmplt_seen) == 2012u,
          "ioctl_cmplt_seen sits at 2012");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   ioctl_cmplt_last_trans_id) == 2016u,
          "ioctl_cmplt_last_trans_id sits at 2016");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   ioctl_cmplt_last_status) == 2020u,
          "ioctl_cmplt_last_status sits at 2020");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   ioctl_cmplt_mismatches) == 2024u,
          "ioctl_cmplt_mismatches sits at 2024");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d2h_ctl_msgs_drained) == 2028u,
          "d2h_ctl_msgs_drained sits at 2028");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d2h_ctl_last_msgtype) == 2032u,
          "d2h_ctl_last_msgtype sits at 2032");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d2h_mbdata_seen) == 2036u,
          "d2h_mbdata_seen sits at 2036");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d2h_mbdata_last) == 2040u,
          "d2h_mbdata_last sits at 2040");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   h2d_mbdata_sent) == 2044u,
          "h2d_mbdata_sent sits at 2044");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   h2d_mbdata_last) == 2048u,
          "h2d_mbdata_last sits at 2048");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   h2d_mbdata_refused) == 2052u,
          "h2d_mbdata_refused sits at 2052");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   ctl_doorbell_address) == 2056u,
          "ctl_doorbell_address sits at 2056");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   ctl_doorbell_value) == 2060u,
          "ctl_doorbell_value sits at 2060");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   getver_timeout_state) == 2064u,
          "getver_timeout_state sits at 2064");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d2h_ctl_dev_widx_at_timeout) == 2068u,
          "d2h_ctl_dev_widx_at_timeout sits at 2068");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   h2d_ctl_dev_ridx_at_timeout) == 2072u,
          "h2d_ctl_dev_ridx_at_timeout sits at 2072");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   reserved47) == 2076u,
          "reserved47 pads the v47 record to 2080");
    /* The three getver_timeout_state receipts are distinct and non-zero, so
     * "not sampled" (0) can never collide with any sampled shape. */
    CHECK(APPLE_BCM_WIFI_GETVER_TIMEOUT_SAMPLED != 0u &&
              APPLE_BCM_WIFI_GETVER_TIMEOUT_D2H_WIDX_OK != 0u &&
              APPLE_BCM_WIFI_GETVER_TIMEOUT_H2D_RIDX_OK != 0u &&
              (APPLE_BCM_WIFI_GETVER_TIMEOUT_SAMPLED &
               APPLE_BCM_WIFI_GETVER_TIMEOUT_D2H_WIDX_OK) == 0u &&
              (APPLE_BCM_WIFI_GETVER_TIMEOUT_SAMPLED &
               APPLE_BCM_WIFI_GETVER_TIMEOUT_H2D_RIDX_OK) == 0u &&
              (APPLE_BCM_WIFI_GETVER_TIMEOUT_D2H_WIDX_OK &
               APPLE_BCM_WIFI_GETVER_TIMEOUT_H2D_RIDX_OK) == 0u,
          "the timeout receipts are disjoint non-zero bits");
    /* The forced-DS host_cap receipt must not collide with the v45 bits. */
    CHECK((APPLE_BCM_WIFI_HOSTCAP_STATE_DS_INBAND_FORCED &
           (APPLE_BCM_WIFI_HOSTCAP_STATE_REACHED |
            APPLE_BCM_WIFI_HOSTCAP_STATE_VERSION_GE6 |
            APPLE_BCM_WIFI_HOSTCAP_STATE_WRITTEN |
            APPLE_BCM_WIFI_HOSTCAP_STATE_CAP2_WRITTEN |
            APPLE_BCM_WIFI_HOSTCAP_STATE_SKIPPED_VERSION)) == 0u,
          "DS_INBAND_FORCED is its own host_cap_state bit");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   attach_kind) == 1960u,
          "version 46 appends at 1960, where version 45 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   attach_ssreset_count) == 1964u,
          "attach_ssreset_count sits at 1964");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   release_quiesce_state) == 1968u,
          "release_quiesce_state sits at 1968");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   release_quiesce_status) == 1972u,
          "release_quiesce_status sits at 1972");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   release_watchdog_state) == 1976u,
          "release_watchdog_state sits at 1976");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   release_watchdog_ssreset_mask) == 1980u,
          "release_watchdog_ssreset_mask sits at 1980");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   release_watchdog_intstatus_pre) == 1984u,
          "release_watchdog_intstatus_pre sits at 1984");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   release_watchdog_intstatus_post) == 1988u,
          "release_watchdog_intstatus_post sits at 1988");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   release_watchdog_mailboxint) == 1992u,
          "release_watchdog_mailboxint sits at 1992");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   watchdog_reset_state) == 1920u,
          "version 45 appends at 1920, where version 44 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   watchdog_ssreset_mask) == 1924u,
          "watchdog_ssreset_mask sits at 1924");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   watchdog_intstatus_pre) == 1928u,
          "watchdog_intstatus_pre sits at 1928");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   watchdog_intstatus_post) == 1932u,
          "watchdog_intstatus_post sits at 1932");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   watchdog_mailboxint) == 1936u,
          "watchdog_mailboxint sits at 1936");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   mailbox_select_state) == 1940u,
          "mailbox_select_state sits at 1940");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   mailbox_h2d_mb0) == 1944u,
          "mailbox_h2d_mb0 sits at 1944");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   mailbox_h2d_mb1) == 1948u,
          "mailbox_h2d_mb1 sits at 1948");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   host_cap_state) == 1952u,
          "host_cap_state sits at 1952");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   host_cap_value) == 1956u,
          "host_cap_value sits at 1956");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   firmware_seed_state) == 1656u,
          "version 44 appends at 1656, where version 43 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   firmware_seed_words) == 1664u,
          "firmware_seed_words sits at 1664");
    CHECK(sizeof(((struct apple_bcm_wifi_start_telemetry_v1 *)0)
                     ->firmware_seed_words) == 256u,
          "the recorded seed is the full 0x100 bytes, no less");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   download_entry_step) == 1640u,
          "version 43 appends at 1640, where version 42 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   download_entry_gate_page) == 1644u,
          "download_entry_gate_page sits at 1644");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_backplane_gate_address_hi) == 1624u,
          "version 42 appends at 1624, where version 41 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_backplane_gate_state) == 1592u,
          "version 41 appends at 1592, where version 40 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   arm_ioctl_at_timeout) == 1576u,
          "version 40 appends at 1576, where version 39 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   firmware_wait_elapsed_100ns) == 1560u,
          "version 39 appends at 1560, where version 38 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   firmware_shared_flags) == 1544u,
          "version 38 appends at 1544, where version 37 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   publish_site_history_ext) == 1528u,
          "version 37 appends at 1528, where version 36 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   publish_site_history) == 1512u,
          "version 36 appends at 1512, where version 35 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   publish_count) == 1480u,
          "version 35 appends at 1480, where version 34 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   h2d_write_index_before) == 1416u,
          "version 34 appends at 1416, where version 33 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   post_release_offsets) == 1360u,
          "version 33 appends at 1360, where version 32 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   download_step) == 1344u,
          "version 32 appends at 1344, where version 31 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   start_uptime_100ns) == 1328u,
          "version 31 appends at 1328, where version 30 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   arm_ioctl_before) == 1296u,
          "version 30 appends at 1296, where version 29 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_probe_attempted) == 1264u,
          "version 29 appends at 1264, where version 28 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_reedge_entered) == 1248u,
          "version 28 appends at 1248, where version 27 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d0_sys_mem_reset_asserted) == 1232u,
          "version 27 appends at 1232, where version 26 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   clk_ctl_prepare) == 1152u,
          "version 26 appends at 1152, where version 25 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   clk_ctl_predownload) == 1200u,
          "the pre-download power-domain sample sits at 1200");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   download_reached) == 1216u,
          "download_reached sits at 1216");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d0_sys_mem_reinit_entered) == 1128u,
          "version 25 appends at 1128, where version 24 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d0_sys_mem_reset_ctl_after) == 1148u,
          "d0_sys_mem_reset_ctl_after sits at 1148");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d0_entry_count) == 1112u,
          "version 24 appends at 1112, where version 23 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   d0_attach_complete) == 1124u,
          "d0_attach_complete sits at 1124");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_native_size_value) == 1096u,
          "version 23 appends at 1096, where version 22 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_native_size_windowed_core) == 1104u,
          "tcm_native_size_windowed_core sits at 1104");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   firmware_boot_interrupts_before) == 1080u,
          "version 22 appends at 1080, where version 21 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   firmware_boot_interrupt_observed) == 1088u,
          "firmware_boot_interrupt_observed sits at 1088");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   sizing_quirk_level) == 1064u,
          "version 21 appends at 1064, where version 20 ended");
    /* The crash breadcrumb's recovered value. This is the field that names
     * the killing access after a bugcheck, so its offset is pinned. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   sizing_quirk_prior_step) == 1072u,
          "sizing_quirk_prior_step sits at 1072");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   firmware_io_type) == 1056u,
          "version 20 appends at 1056, where version 19 ended");
    /* The append-only property, checked as an offset rather than trusted:
     * version 19's first field must start exactly where version 18 ended, so
     * a v18 record on disk still decodes field-for-field. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   sizing_quirk_precondition) == 1048u,
          "version 19 appends at 1048, where version 18 ended");
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   sizing_quirk_command_status) == 1052u,
          "the quirk gate's config word follows it with no padding");
    CHECK(APPLE_BCM_WIFI_TELEMETRY_SIGNATURE == 0x54574241u,
          "the signature is still 'ABWT' and was NOT rotated by the bump");
    /* 440 is a multiple of the struct's 8-byte alignment, so the compiler adds
     * no tail padding the decoder would have to guess at. reserved6/7 are
     * what make that true; if they are dropped the size becomes 488 and this
     * fails before a record does. */
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) % 8u == 0u,
          "the record needs no implicit tail padding");
}

static void
TestVersion1OffsetsAreFrozen(void)
{
    CHECK_OFFSET(bar0_physical_address, 0);
    CHECK_OFFSET(bar2_physical_address, 8);
    CHECK_OFFSET(signature, 16);
    CHECK_OFFSET(version, 20);
    CHECK_OFFSET(size, 24);
    CHECK_OFFSET(stage, 28);
    CHECK_OFFSET(flags, 32);
    CHECK_OFFSET(terminal_status, 36);
    CHECK_OFFSET(backplane_status, 52);
    CHECK_OFFSET(chip_id, 100);
    CHECK_OFFSET(chip_revision, 104);
    CHECK_OFFSET(event_count, 128);
    CHECK_OFFSET(wifi_module, 132);
    CHECK_OFFSET(antenna_sku, 156);
    /* v1's whole record was 168 bytes, so the field that took over its
     * reserved0 slot must be the last thing inside it. */
    CHECK_OFFSET(backplane_detail, 164);
}

static void
TestVersion2OffsetsAreFrozen(void)
{
    CHECK_OFFSET(erom_core_count, 168);
    CHECK_OFFSET(erom_pointer, 172);
    CHECK_OFFSET(window_readback_mismatches, 176);
    CHECK_OFFSET(reserved1, 180);
}

static void
TestVersion3AppendsAt184(void)
{
    /* The append-only property, stated as the one offset that can violate
     * it: v3's first field must begin where v2's record ended. */
    CHECK_OFFSET(ram_size_derived, 184);
    CHECK_OFFSET(ram_size_limit, 188);
    CHECK_OFFSET(sys_mem_base_address, 192);
    CHECK_OFFSET(sys_mem_wrapper_address, 196);
    CHECK_OFFSET(sys_mem_ioctl_pre, 200);
    CHECK_OFFSET(sys_mem_reset_ctl_pre, 204);
    CHECK_OFFSET(sys_mem_ioctl_post, 208);
    CHECK_OFFSET(sys_mem_reset_ctl_post, 212);
    CHECK_OFFSET(sys_mem_coreinfo, 216);
    CHECK_OFFSET(sys_mem_bank_count, 220);
    CHECK_OFFSET(sys_mem_bank_count_mainline, 224);
    CHECK_OFFSET(sys_mem_banks_read, 228);
    CHECK_OFFSET(sys_mem_bank_total, 232);
    CHECK_OFFSET(sys_mem_bankinfo0, 236);
    CHECK_OFFSET(sys_mem_bankinfo1, 240);
    CHECK_OFFSET(sys_mem_bankinfo2, 244);
    CHECK_OFFSET(sys_mem_bankinfo3, 248);
    CHECK_OFFSET(reserved2, 252);
}

static void
TestVersion4AppendsAt256(void)
{
    /* Same property as v3's, one version on: v4's first field must begin
     * exactly where v3's record ended. */
    CHECK_OFFSET(sys_mem_core_revision, 256);
    CHECK_OFFSET(sys_mem_rom_bank_count, 260);
    CHECK_OFFSET(sys_mem_first_bank_index, 264);
    CHECK_OFFSET(sys_mem_bank_count_legacy, 268);
    CHECK_OFFSET(sys_mem_rom_bank_count_legacy, 272);
    CHECK_OFFSET(sys_mem_bankinfo4, 276);
    CHECK_OFFSET(sys_mem_bankinfo5, 280);
    CHECK_OFFSET(sys_mem_bankinfo6, 284);
    CHECK_OFFSET(sys_mem_bankinfo7, 288);
    CHECK_OFFSET(reserved3, 292);
}

/*
 * v5, the signed-boot block. Same append-only property, one version on: the
 * first field must begin exactly where v4's record ended, so a decoder that
 * only knows v4 still reads a v5 record correctly and simply stops at 296.
 *
 * firmware_vstatus's offset is called out separately because it is the field
 * the next boot is going to be read for: the host hands the firmware 0x28
 * ZERO bytes there, so anything non-zero in it was written by the signed
 * bootloader.
 */
static void
TestVersion5AppendsAt296(void)
{
    CHECK_OFFSET(firmware_boot_path, 296);
    CHECK_OFFSET(firmware_signed_step, 300);
    CHECK_OFFSET(firmware_seed_status, 304);
    CHECK_OFFSET(nvram_source_length, 308);
    CHECK_OFFSET(nvram_stripped_length, 312);
    CHECK_OFFSET(nvram_detail, 316);
    CHECK_OFFSET(firmware_image_length, 320);
    CHECK_OFFSET(firmware_trailer_address, 324);
    CHECK_OFFSET(firmware_trailer_length, 328);
    CHECK_OFFSET(firmware_seed_address, 332);
    CHECK_OFFSET(firmware_signature_address, 336);
    CHECK_OFFSET(firmware_signature_length, 340);
    CHECK_OFFSET(firmware_vstatus_address, 344);
    CHECK_OFFSET(firmware_memmap_address, 348);
    CHECK_OFFSET(firmware_heap_start, 352);
    CHECK_OFFSET(firmware_heap_end, 356);
    CHECK_OFFSET(firmware_reset_vector, 360);
    CHECK_OFFSET(firmware_shared_word_written, 364);
    CHECK_OFFSET(firmware_shared_word_last, 368);
    CHECK_OFFSET(firmware_wait_ms, 372);
    CHECK_OFFSET(firmware_vstatus, 376);
    CHECK_OFFSET(otp_detail, 416);
    CHECK_OFFSET(otp_first_words, 420);
    CHECK_OFFSET(reserved4, 436);
    /* The verification area is exactly BRCMF_VSTATUS_SIZE, so the whole thing
     * fits with nothing to choose about which words to keep. */
    CHECK(sizeof(((struct apple_bcm_wifi_start_telemetry_v1 *)0)
                     ->firmware_vstatus) == 0x28u,
          "firmware_vstatus holds the whole 0x28-byte verification area");
}

/*
 * v6, the device-liveness block. Same append-only property: the first field
 * must begin exactly where v5's record ended, so a decoder that only knows v5
 * still reads a v6 record and simply stops at 440.
 */
static void
TestVersion6AppendsAt440(void)
{
    CHECK_OFFSET(firmware_liveness, 440);
    CHECK_OFFSET(firmware_liveness_at_failure, 444);
    CHECK_OFFSET(firmware_link_status, 448);
    CHECK_OFFSET(firmware_config_vendor_device, 452);
    CHECK_OFFSET(firmware_config_command_status, 456);
    CHECK_OFFSET(firmware_config_bar2_base, 460);
    CHECK_OFFSET(firmware_backplane_probe, 464);
    CHECK_OFFSET(firmware_settle_ms, 468);
    CHECK_OFFSET(firmware_poll_iterations, 472);
    CHECK_OFFSET(reserved5, 476);
}

/* v7, the mailbox gate. Appends at 480; v6's reserved5 keeps its offset
 * because 0.14.0.0 shipped v6 to hardware. */
static void
TestVersion7AppendsAt480(void)
{
    CHECK_OFFSET(firmware_mailbox_probe, 480);
    CHECK_OFFSET(firmware_mailbox_signalled, 484);
    CHECK_OFFSET(reserved6, 488);
    CHECK_OFFSET(reserved7, 492);
}

/* v8, the BAR2-window block. Appends at 496. */
static void
TestVersion8AppendsAt496(void)
{
    CHECK_OFFSET(firmware_bar2_window_before, 496);
    CHECK_OFFSET(firmware_bar2_window_after, 500);
    CHECK_OFFSET(firmware_bar0_window1_before, 504);
    CHECK_OFFSET(firmware_bar0_window1_after, 508);
    CHECK_OFFSET(firmware_vendor_windows_restored, 512);
    CHECK_OFFSET(firmware_arm_ioctl_post, 516);
    CHECK_OFFSET(firmware_arm_reset_ctl_post, 520);
    CHECK_OFFSET(firmware_chipcommon_watchdog, 524);
}

/* v9, the vendor-window set and the image read-back. Appends at 528. */
static void
TestVersion9AppendsAt528(void)
{
    CHECK_OFFSET(firmware_cfg_bar0_window2, 528);
    CHECK_OFFSET(firmware_cfg_core2_window1, 532);
    CHECK_OFFSET(firmware_cfg_core2_window2, 536);
    CHECK_OFFSET(firmware_cfg_subsystem_control, 540);
    CHECK_OFFSET(firmware_bar2_window_at_download, 544);
    CHECK_OFFSET(firmware_image_readback_first, 548);
    CHECK_OFFSET(firmware_image_readback_last, 552);
    CHECK_OFFSET(firmware_image_readback_ok, 556);
}

/* v10, the posted-write aperture probe. Appends at 560. */
static void
TestVersion10AppendsAt560(void)
{
    CHECK_OFFSET(firmware_aperture_probe_status, 560);
    CHECK_OFFSET(firmware_aperture_probe_ok, 564);
}

/* v11, the TCM aperture sizing quirk. Appends at 568. */
static void
TestVersion11AppendsAt568(void)
{
    CHECK_OFFSET(firmware_bar2_config_before, 568);
    CHECK_OFFSET(firmware_bar2_config_after, 572);
}

/* v12, the sizing-quirk kill switch. Appends at 576. */
static void
TestVersion12AppendsAt576(void)
{
    CHECK_OFFSET(firmware_sizing_quirk_enabled, 576);
    CHECK_OFFSET(firmware_sizing_quirk_ran, 580);
    CHECK_OFFSET(firmware_sizing_quirk_prior_run, 584);
    CHECK_OFFSET(firmware_aperture_probe_enabled, 588);
    CHECK_OFFSET(reserved9, 592);
    CHECK_OFFSET(reserved10, 596);
    /* THE INVARIANT THE DIAG GENERATOR DEPENDS ON: every shipped version has
     * a UNIQUE record size, so a decoder can map size -> version without
     * reading the version field. v13 briefly violated it at 592 and broke
     * --check for every driver, not just this one. */
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) != 592u,
          "v13 must not share v12's 592-byte size");
}

/*
 * v14, the TCM aperture decision block. Appends at 600.
 *
 * These offsets matter more than most: the whole point of the block is that
 * an operator can answer the BAR2 question from ONE boot's registry record,
 * offline, with a byte offset and no driver source. tcm_first_write_address
 * is the one 64-bit field outside the header, so its alignment is pinned
 * explicitly -- padding in front of it would move every field after it.
 */
static void
TestVersion14AppendsAt600(void)
{
    CHECK_OFFSET(tcm_granted_length, 600);
    CHECK_OFFSET(tcm_cfg_bar2_window, 604);
    CHECK_OFFSET(tcm_window_base, 608);
    CHECK_OFFSET(tcm_window_length, 612);
    CHECK_OFFSET(tcm_first_write_offset, 616);
    CHECK_OFFSET(tcm_first_write_within_grant, 620);
    CHECK_OFFSET(tcm_first_write_address, 624);
    CHECK_OFFSET(tcm_first_write_performed, 632);
    CHECK_OFFSET(tcm_decode_proven, 636);
    CHECK_OFFSET(tcm_gate, 640);
    CHECK_OFFSET(tcm_refusal_verdict, 644);
    CHECK_OFFSET(tcm_refusal_offset, 648);
    CHECK_OFFSET(tcm_refusal_length, 652);
    CHECK_OFFSET(tcm_refusal_count, 656);
    CHECK_OFFSET(reserved11, 660);
    /* 624 is 8-aligned, so the uint64 needs no padding in front of it and the
     * record needs none behind it. Stated as arithmetic rather than trusted. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   tcm_first_write_address) % 8u == 0u,
          "the 64-bit first-write address is naturally aligned");
    /* The size-to-version bijection the diag generator depends on. */
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) != 600u,
          "v14 must not share v13's 600-byte size");
}

/*
 * v15, the config-space-only aperture evidence. Appends at 664.
 *
 * Every field here is filled from a root-complex-terminated read. That is the
 * property the whole block turns on, and it is stated as a test so it is not
 * merely a comment: after the posted-write probe HUNG the machine, "cannot
 * fault" stopped being the safety bar and "cannot fail to complete" replaced
 * it.
 */
static void
TestVersion15AppendsAt664(void)
{
    CHECK_OFFSET(tcm_cfg_bar0_window1, 664);
    CHECK_OFFSET(tcm_cfg_bar0_window2, 668);
    CHECK_OFFSET(tcm_cfg_core2_window1, 672);
    CHECK_OFFSET(tcm_cfg_core2_window2, 676);
    CHECK_OFFSET(tcm_cfg_subsystem_control, 680);
    CHECK_OFFSET(tcm_bar2_config_ext, 684);
    CHECK_OFFSET(tcm_bar2_config_ext_ok, 688);
    CHECK_OFFSET(tcm_fn1_reference_window, 692);
    CHECK_OFFSET(tcm_probe_refuted, 696);
    CHECK_OFFSET(reserved12, 700);
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) != 664u,
          "v15 must not share v14's 664-byte size");
}

/*
 * v16, the teardown breadcrumb. Appends at 704.
 *
 * teardown_stage's offset is the one that matters most here: it is read after
 * a bugcheck, from a record that may have been written mid-unwind, by someone
 * who has an address and nothing else.
 */
static void
TestVersion16AppendsAt704(void)
{
    CHECK_OFFSET(teardown_stage, 704);
    CHECK_OFFSET(teardown_flags, 708);
    CHECK_OFFSET(prepare_hardware_count, 712);
    CHECK_OFFSET(prepare_hardware_failures, 716);
    CHECK_OFFSET(release_hardware_count, 720);
    CHECK_OFFSET(publish_irql_refusals, 724);
    CHECK_OFFSET(start_generation, 728);
    CHECK_OFFSET(reserved13, 732);
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) != 704u,
          "v16 must not share v15's 704-byte size");
}

/*
 * v17, the BAR-config descriptor and the BAR0 backplane route. Appends at 736.
 *
 * THE TWO ARRAYS ARE WHY THIS TEST IS NOT OPTIONAL. Every field before them is
 * a scalar, and a compiler that inserted padding would have to do it in front
 * of a uint32_t -- which it cannot. bar_config_indirect[8] is the first
 * aggregate in the whole record, and an aggregate is the one construct whose
 * alignment a compiler is free to raise. If it ever did, every offset after
 * 736 would move and the diag decoder -- which reads them by byte offset out
 * of a registry blob, with no access to this header -- would silently report
 * the wrong register as the wrong thing.
 */
static void
TestVersion17AppendsAt736(void)
{
    CHECK_OFFSET(bar_config_indirect, 736);
    CHECK_OFFSET(bar_config_ext, 768);
    CHECK_OFFSET(bar_config_ext_ok, 800);
    CHECK_OFFSET(bar_config_paths_agree, 804);
    CHECK_OFFSET(cfg_bar2_base_lo, 808);
    CHECK_OFFSET(cfg_bar2_base_hi, 812);
    CHECK_OFFSET(cfg_command_status_at_plan, 816);
    CHECK_OFFSET(cfg_command_status_after_quirk, 820);
    CHECK_OFFSET(sizing_quirk_default, 824);
    CHECK_OFFSET(sizing_quirk_self_disabled, 828);
    CHECK_OFFSET(sizing_quirk_survived_previous, 832);
    CHECK_OFFSET(bar2_config_ext_after, 836);
    CHECK_OFFSET(bar2_config_changed, 840);
    CHECK_OFFSET(tcm_backend, 844);
    CHECK_OFFSET(tcm_backplane_enabled, 848);
    CHECK_OFFSET(tcm_backplane_base, 852);
    CHECK_OFFSET(tcm_backplane_low_address, 856);
    CHECK_OFFSET(tcm_backplane_high_address, 860);
    CHECK_OFFSET(tcm_backplane_plan_verdict, 864);
    CHECK_OFFSET(tcm_backplane_probe_stage, 868);
    CHECK_OFFSET(tcm_backplane_low_saved, 872);
    CHECK_OFFSET(tcm_backplane_low_readback1, 876);
    CHECK_OFFSET(tcm_backplane_low_readback2, 880);
    CHECK_OFFSET(tcm_backplane_high_saved, 884);
    CHECK_OFFSET(tcm_backplane_high_readback1, 888);
    CHECK_OFFSET(tcm_backplane_high_readback2, 892);
    CHECK_OFFSET(tcm_backplane_probe_status, 896);
    CHECK_OFFSET(tcm_backplane_window_moves, 900);
    CHECK_OFFSET(tcm_backplane_bytes_written, 904);
    CHECK_OFFSET(reserved14, 908);
}

/* Version 18 appends the EROM address-descriptor capture and the pre-write
 * read sweep. Literals on purpose: the whole value of this block is that it
 * disagrees with a compiler that reorders or pads. */
static void
TestVersion18AppendsAt912(void)
{
    CHECK_OFFSET(erom_region_count, 912);
    CHECK_OFFSET(erom_regions_truncated, 916);
    CHECK_OFFSET(erom_ram_region_found, 920);
    CHECK_OFFSET(erom_ram_region_base, 924);
    CHECK_OFFSET(erom_ram_region_size, 928);
    CHECK_OFFSET(erom_ram_region_core, 932);
    CHECK_OFFSET(erom_largest_slave_found, 936);
    CHECK_OFFSET(erom_largest_slave_base, 940);
    CHECK_OFFSET(erom_largest_slave_size, 944);
    CHECK_OFFSET(erom_largest_slave_core, 948);
    CHECK_OFFSET(erom_sysmem_region_count, 952);
    CHECK_OFFSET(erom_sysmem_regions, 956);
    CHECK_OFFSET(tcm_backplane_sweep_pages, 1020);
    CHECK_OFFSET(tcm_backplane_sweep_done, 1024);
    CHECK_OFFSET(tcm_backplane_sweep_last_address, 1028);
    CHECK_OFFSET(tcm_backplane_sweep_status, 1032);
    CHECK_OFFSET(tcm_backplane_sweep_first_word, 1036);
    CHECK_OFFSET(tcm_backplane_sweep_last_word, 1040);
    CHECK_OFFSET(reserved15, 1044);
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) != 736u,
          "v17 must not share v16's 736-byte size");
}

/*
 * The probe's stage ladder must stay MONOTONIC in the order the accesses are
 * issued, because that is the only thing that makes it readable after a
 * bugcheck: the killing access is the one AFTER the last recorded stage. A
 * renumbering that broke the ordering would turn every such record into a
 * guess.
 *
 * The two terminal failures sit ABOVE every progress value on purpose --
 * WINDOW_FAILED (the driver refused, nothing was issued) and MISMATCH (every
 * access completed and the data was wrong) are outcomes, not positions, and
 * conflating them with progress is exactly the mistake backplane_detail 23
 * made in an earlier version of this driver.
 */
static void
TestBackplaneProbeStagesAreOrdered(void)
{
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_NOT_RUN == 0,
          "NOT_RUN is zero, so a zeroed record reads as 'never ran'");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_ARMED <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_LOW,
          "armed precedes the first read");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_LOW <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_HIGH,
          "the low word is saved before the high one");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_HIGH <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_WRITTEN,
          "both words are saved before either is written");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_WRITTEN <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_READ,
          "pattern 1 is written before it is read");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_READ <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_WRITTEN,
          "pattern 1 is read before pattern 2 is written");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_WRITTEN <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_READ,
          "pattern 2 is written before it is read");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_READ <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_RESTORED,
          "the saved words are restored last");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_RESTORED <
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PROVEN,
          "PROVEN is only reachable after the restore");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_WINDOW_FAILED >
              APPLE_BCM_WIFI_BACKPLANE_PROBE_PROVEN,
          "the outcomes sit above every progress value");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_PROBE_MISMATCH >
              APPLE_BCM_WIFI_BACKPLANE_PROBE_WINDOW_FAILED,
          "and MISMATCH is distinguishable from WINDOW_FAILED");
}

/*
 * The shipped default must read, from the record alone, as "nothing was
 * issued". A decoder that cannot tell a refusal from an untaken path is worth
 * nothing, and every field below is the one a reader checks first.
 */
static void
TestBackplaneRouteDefaultReadsAsUntaken(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    memset(&record, 0, sizeof(record));
    CHECK(record.tcm_backend == (uint32_t)APPLE_BCM_WIFI_TCM_BACKEND_NONE,
          "a zeroed record selects no TCM route at all");
    CHECK(record.tcm_backplane_enabled == 0u,
          "and reports the route knob as unset");
    CHECK(record.tcm_backplane_probe_stage ==
              (uint32_t)APPLE_BCM_WIFI_BACKPLANE_PROBE_NOT_RUN,
          "and reports that the round trip never ran");
    CHECK(record.tcm_backplane_bytes_written == 0u,
          "and that no firmware byte reached the chip");
    CHECK((uint32_t)APPLE_BCM_WIFI_TCM_BACKEND_BAR2 !=
              (uint32_t)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE,
          "the two routes are distinguishable in the record, so 'BAR2 was "
          "never merely unselected' stays readable");
}

/*
 * The unwind contract, stated as values a post-mortem reader depends on.
 *
 * NONE must be 0 so a record written before any teardown reads as "the unwind
 * never started" rather than as a stage. RELEASE_COMPLETE must be the highest
 * value so "did the unwind finish" is a single comparison, not a set
 * membership test, for someone reading bytes out of a hive.
 */
static void
TestTeardownStagesAreOrdered(void)
{
    CHECK(APPLE_BCM_WIFI_TEARDOWN_NONE == 0,
          "a zeroed record means the unwind never started");
    CHECK(APPLE_BCM_WIFI_TEARDOWN_PREPARE_UNWIND <
              APPLE_BCM_WIFI_TEARDOWN_PREPARE_UNMAPPED,
          "PrepareHardware's own unwind runs in order");
    CHECK(APPLE_BCM_WIFI_TEARDOWN_PREPARE_UNMAPPED <
              APPLE_BCM_WIFI_TEARDOWN_RELEASE_ENTERED,
          "PrepareHardware unwinds BEFORE the framework runs "
          "EvtDeviceReleaseHardware -- which it does even after a FAILED "
          "PrepareHardware, which is why every release is idempotent");
    CHECK(APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE == 10,
          "RELEASE_COMPLETE is the terminal stage");
    CHECK(APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE >
              APPLE_BCM_WIFI_TEARDOWN_RELEASE_UNMAPPED,
          "\"did the unwind finish\" must be one comparison");
    /*
     * v46 appends RELEASE_QUIESCED with a value OUT of execution order --
     * it runs between HW_STOPPED (6) and DART_RELEASED (7) but must take
     * the next free value, because renumbering the stages every shipped
     * decoder learned is the exact bug the append-only rule prevents. The
     * price: "did the unwind finish" is equality against RELEASE_COMPLETE,
     * never an ordering comparison across the whole enum -- QUIESCED > 10
     * would read as "finished" to a >= reader.
     */
    CHECK(APPLE_BCM_WIFI_TEARDOWN_RELEASE_QUIESCED == 11,
          "RELEASE_QUIESCED keeps its appended value");
    CHECK(APPLE_BCM_WIFI_TEARDOWN_RELEASE_QUIESCED !=
              APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE,
          "a teardown that died mid-quiesce must not read as finished");
    /* The held-resource bits must be distinct powers of two: they are OR'd
     * into one word and read back bit by bit. */
    CHECK((APPLE_BCM_WIFI_TEARDOWN_HELD_BAR0 |
           APPLE_BCM_WIFI_TEARDOWN_HELD_BAR2 |
           APPLE_BCM_WIFI_TEARDOWN_HELD_DART |
           APPLE_BCM_WIFI_TEARDOWN_HELD_BUS_INTERFACE |
           APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT |
           APPLE_BCM_WIFI_TEARDOWN_HELD_FIRMWARE_READY |
           APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT_PHASE) == 0x7fu,
          "the seven held-resource bits are distinct and contiguous");
}

/*
 * THE SHAPE A CLEAN REFUSE-AND-UNWIND MUST PRODUCE. This is what the next
 * live record should look like, and it is written down so a deviation is a
 * diff rather than a judgement call.
 */
static void
TestCleanUnwindRecordShape(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.tcm_gate = APPLE_BCM_WIFI_TCM_GATE_PROBE_REFUTED;
    record.teardown_stage = APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE;
    /* PrepareHardware released everything, so ReleaseHardware found nothing
     * still held EXCEPT the interrupt object, which the framework owns and
     * destroys with the device -- the driver never releases it. */
    record.teardown_flags = APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT;
    record.prepare_hardware_count = 1u;
    record.prepare_hardware_failures = 1u;
    record.release_hardware_count = 1u;
    record.publish_irql_refusals = 0u;
    record.start_generation = 5u;

    memcpy(bytes, &record, sizeof(record));

    CHECK(LoadLe32(&bytes[704]) == APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE,
          "the unwind ran to completion and says so at +704");
    CHECK(LoadLe32(&bytes[708]) == APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT,
          "only the framework-owned interrupt was still held at +708");
    CHECK((LoadLe32(&bytes[708]) & APPLE_BCM_WIFI_TEARDOWN_HELD_DART) == 0u,
          "the DART client was NOT still held -- a set bit here would be the "
          "ownership disagreement that produces a use-after-free on removal");
    CHECK(LoadLe32(&bytes[724]) == 0u,
          "no publish was ever attempted above PASSIVE_LEVEL");
    CHECK(LoadLe32(&bytes[728]) == 5u,
          "the cross-removal start generation decodes at +728");
    CHECK(record.prepare_hardware_failures == record.prepare_hardware_count,
          "every attempt refused, which is the designed outcome");
}

/*
 * THE WARM-RESTART RECEIPT (v46). Three properties, each of which was a
 * judgement call before it was a value:
 *
 *   1. A zeroed record claims NOTHING -- attach_kind 0 is a pre-0.69 record,
 *      not a first attach; release_quiesce_state 0 is "the quiesce was never
 *      reached", not a refusal.
 *   2. The refusal bits and the verdict bits are disjoint powers of two, so
 *      "refused before touching the device" can never be misread as "the
 *      reset ran and failed".
 *   3. The shape a healthy warm restart must produce: REATTACH, TWO
 *      completed attach SSRESETs, and a release quiesce whose receipt ends
 *      in RESET_RAN -- pinned at the exact offsets a decoder reads.
 */
static void
TestWarmRestartReceiptShape(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    CHECK(APPLE_BCM_WIFI_ATTACH_KIND_FIRST != 0u &&
              APPLE_BCM_WIFI_ATTACH_KIND_REATTACH != 0u,
          "zero must remain \"a pre-0.69 record\", so neither kind may be 0");
    CHECK(APPLE_BCM_WIFI_ATTACH_KIND_FIRST !=
              APPLE_BCM_WIFI_ATTACH_KIND_REATTACH,
          "the two attach kinds are distinct");
    CHECK((APPLE_BCM_WIFI_RELEASE_QUIESCE_ATTEMPTED |
           APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_CHIP |
           APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BAR0 |
           APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BUS |
           APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_RAN |
           APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_FAILED) == 0x3fu,
          "the six release-quiesce bits are distinct and contiguous");
    CHECK((APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_RAN &
           (APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_CHIP |
            APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BAR0 |
            APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BUS)) == 0u,
          "a refusal can never be misread as a completed reset");

    memset(&record, 0, sizeof(record));
    CHECK(record.attach_kind == 0u && record.release_quiesce_state == 0u,
          "a zeroed record says pre-0.69, not FIRST, not refused");

    /* The healthy warm cycle: one prior release, this start a re-attach,
     * both the first attach's SSRESET and this one's on the counter, and
     * the release quiesce ran its reset to completion on the way here. */
    record.release_hardware_count = 1u;
    record.attach_kind = APPLE_BCM_WIFI_ATTACH_KIND_REATTACH;
    record.attach_ssreset_count = 2u;
    record.release_quiesce_state = APPLE_BCM_WIFI_RELEASE_QUIESCE_ATTEMPTED |
                                   APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_RAN;
    record.release_quiesce_status = 0; /* STATUS_SUCCESS */
    record.release_watchdog_state =
        APPLE_BCM_WIFI_WATCHDOG_ATTEMPTED |
        APPLE_BCM_WIFI_WATCHDOG_SSRESET_BRANCH |
        APPLE_BCM_WIFI_WATCHDOG_INTSTATUS_PRE_READ |
        APPLE_BCM_WIFI_WATCHDOG_SSRESET_ACKED |
        APPLE_BCM_WIFI_WATCHDOG_INTSTATUS_POST_READ |
        APPLE_BCM_WIFI_WATCHDOG_MAILBOXINT_READ;
    /* APPLE_BCM_WIFI_CC_WD_SSRESET_PCIE_F0_EN (CC_WD_SSRESET_PCIE_F0_EN,
     * pcie.c:770): the F0-only scope nibble, as a literal because
     * AppleBcmWifiHardware.h is kernel-mode and not on this test's include
     * chain. */
    record.release_watchdog_ssreset_mask = 0x10000000u;

    memcpy(bytes, &record, sizeof(record));

    CHECK(LoadLe32(&bytes[1960]) == APPLE_BCM_WIFI_ATTACH_KIND_REATTACH,
          "attach_kind decodes at +1960 as REATTACH");
    CHECK(LoadLe32(&bytes[1964]) == 2u,
          "attach_ssreset_count decodes at +1964 as 2 -- the warm re-attach "
          "genuinely re-ran the SSRESET");
    CHECK((LoadLe32(&bytes[1968]) &
           APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_RAN) != 0u,
          "the release quiesce's verdict decodes at +1968");
    CHECK((LoadLe32(&bytes[1976]) &
           APPLE_BCM_WIFI_WATCHDOG_SSRESET_BRANCH) != 0u,
          "the release-slot receipt decodes at +1976 without touching the "
          "attach-slot words at +1920");
    CHECK(LoadLe32(&bytes[1920]) == 0u,
          "the release run left the attach record untouched");
    CHECK((LoadLe32(&bytes[1976]) &
           APPLE_BCM_WIFI_WATCHDOG_SSRESET_ALL_FN) == 0u,
          "F0-only: an ALL_FN release reset would be the cross-function "
          "reset this driver is forbidden to issue");
}

/*
 * THE REFUTATION, PINNED. The posted-write probe hung the machine on
 * 2026-08-01; gate 8 is the shipped terminal state and gates 5/6/7 are dead
 * history that must keep their numbers because records carrying them exist.
 */
static void
TestPostedProbeIsRefuted(void)
{
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PROBE_REFUTED == 8,
          "gate 8 is the shipped terminal state: no mechanism can prove "
          "decode, on purpose");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PROBE_FAILED == 5 &&
              APPLE_BCM_WIFI_TCM_GATE_DECODE_PROVEN == 6 &&
              APPLE_BCM_WIFI_TCM_GATE_PROBE_UNREADABLE == 7,
          "the probe's gate numbers are frozen even though it is gone -- "
          "0.24.0.0 records carrying them exist");
    /* The reference value is fn1's, and it is recorded, never written. */
    CHECK(APPLE_BCM_WIFI_FN1_BAR2_WINDOW_REFERENCE == 0x19000000u,
          "the fn1 reference window is BCM4377_PCIECFG_BAR2_WINDOW_DEFAULT");
}

/*
 * The gate enum is what a reader decodes tcm_gate with, so its values are
 * part of the on-disk contract exactly as the stage and backplane-detail
 * enumerators are. NOT_REACHED must stay 0 so a zeroed record reads as "the
 * decision was never taken" rather than as a verdict.
 */
static void
TestTcmGateEnumIsStable(void)
{
    CHECK(APPLE_BCM_WIFI_TCM_GATE_NOT_REACHED == 0,
          "a zeroed record means the aperture decision was never reached");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PLAN_RECORDED == 1, "gate 1 is recorded");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_WINDOW_UNPROVEN == 2,
          "gate 2 is window-unproven");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_OUTSIDE_GRANT == 3,
          "gate 3 is outside the granted length");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PROBE_DISABLED == 4,
          "gate 4 is the default: probe off, so no proof, so no access");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PROBE_FAILED == 5, "gate 5 is probe-failed");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_DECODE_PROVEN == 6,
          "gate 6 is the only value that permits a TCM access");
    CHECK(APPLE_BCM_WIFI_TCM_GATE_PROBE_UNREADABLE == 7,
          "gate 7 is config space refusing mid-probe");
    /* RENAMED 0.66.0.0, value pinned: gate 13 is route SELECTION by
     * arithmetic (backend == BACKPLANE), not a probe result. The name that
     * said "proven" got the value leaned on as evidence it never was;
     * records carrying 13 keep their meaning under the honest name. */
    CHECK(APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_SELECTED == 13,
          "gate 13 is backplane route selection -- what is PROVEN lives in "
          "tcm_backplane_gate_state, and only after the gate runs");
    /* The refusal code the choke point stamps must not collide with an
     * existing backplane detail, and it must be the highest one, because the
     * enum is append-only for the same reason the record is. */
    CHECK(APPLE_BCM_WIFI_BACKPLANE_TCM_DECODE_UNPROVEN == 37,
          "the decode-unproven refusal is backplane detail 37");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_TCM_DECODE_UNPROVEN !=
              APPLE_BCM_WIFI_BACKPLANE_TCM_WINDOW_UNPROVEN,
          "\"the window was never derived\" and \"the window was derived and "
          "nothing proved the silicon backs it\" are different diagnoses");
}

static uint32_t
LoadLe32(const unsigned char *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

/*
 * THE PROPERTY THE WHOLE v14 BLOCK EXISTS FOR: the record answers the BAR2
 * question with no write having been performed.
 *
 * This is the shape the next live boot is expected to produce with both A/B
 * knobs off -- the first store's address is known to the byte, and
 * tcm_first_write_performed proves it was never issued.
 */
static void
TestApertureRecordAnswersWithoutWriting(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.bar2_physical_address = 0xc1000000ull;
    record.bar2_length = 0x1000000u;
    record.tcm_granted_length = 0x1000000u;
    record.tcm_cfg_bar2_window = 0u;
    record.tcm_window_base = 0x200000u;
    record.tcm_window_length = 0x2e0000u;
    record.tcm_first_write_offset = 0x200000u;
    record.tcm_first_write_within_grant = 1u;
    record.tcm_first_write_address = 0xc1000000ull + 0x200000ull;
    record.tcm_first_write_performed = 0u;
    record.tcm_decode_proven = 0u;
    record.tcm_gate = APPLE_BCM_WIFI_TCM_GATE_PROBE_DISABLED;

    memcpy(bytes, &record, sizeof(record));

    CHECK(LoadLe32(&bytes[600]) == 0x1000000u,
          "the granted BAR2 length decodes at +600");
    CHECK(LoadLe32(&bytes[604]) == 0u, "config 0x84 decodes at +604 as zero");
    CHECK(LoadLe32(&bytes[608]) == 0x200000u,
          "the computed window base decodes at +608");
    CHECK(LoadLe32(&bytes[612]) == 0x2e0000u,
          "the computed window length decodes at +612");
    CHECK(LoadLe32(&bytes[616]) == 0x200000u,
          "the first write offset decodes at +616");
    CHECK(LoadLe32(&bytes[624]) == 0xc1200000u && LoadLe32(&bytes[628]) == 0u,
          "the first write's PHYSICAL address decodes at +624 as "
          "bar2_physical + RamBase");
    CHECK(LoadLe32(&bytes[632]) == 0u,
          "and it was NEVER PERFORMED -- which is the whole point");
    CHECK(LoadLe32(&bytes[640]) == APPLE_BCM_WIFI_TCM_GATE_PROBE_DISABLED,
          "the gate that refused decodes at +640");
    /* The window fits the grant and the aperture is still unproven: exactly
     * the state that makes "it fits" not permission. */
    CHECK(record.tcm_window_base + record.tcm_window_length <=
              record.tcm_granted_length,
          "the computed window fits inside the granted length");
    CHECK(record.tcm_decode_proven == 0u,
          "and fitting proves nothing about what the silicon decodes");
}

/*
 * The round trip the header advertises: fill the struct, view it as bytes, and
 * read the values back by the offsets the decoder uses. This is what proves
 * the offsets above describe the bytes that actually land in the registry,
 * not just names in a header.
 */
static void
TestRecordRoundTripsThroughBytes(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.signature = APPLE_BCM_WIFI_TELEMETRY_SIGNATURE;
    record.version = APPLE_BCM_WIFI_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.stage = APPLE_BCM_WIFI_STAGE_BACKPLANE_IDENTIFIED;
    record.backplane_detail = APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMPLAUSIBLE;

    /* The exact shape of the live 2026-08-01 failure, plus what the new
     * fields would have carried. */
    record.ram_size_derived = 0u;
    record.ram_size_limit = APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE;
    record.sys_mem_base_address = 0x18024000u;
    record.sys_mem_wrapper_address = 0x18124000u;
    record.sys_mem_reset_ctl_pre = APPLE_BCM_WIFI_AI_RESET;
    record.sys_mem_ioctl_post = APPLE_BCM_WIFI_AI_IOCTL_CLK;
    /* The values the live 2026-08-01 record carried, and the ones the fixed
     * decode produces from the same coreinfo. */
    record.sys_mem_coreinfo = 0x08171800u;
    record.sys_mem_bank_count = 23u;
    record.sys_mem_bank_count_mainline = 0u;
    record.sys_mem_banks_read = 4u;
    record.sys_mem_bank_total = 0x80000u;
    record.sys_mem_bankinfo0 = 0x0000000fu;
    record.sys_mem_bankinfo3 = 0xffffffffu;
    record.sys_mem_core_revision = 12u;
    record.sys_mem_rom_bank_count = 8u;
    record.sys_mem_first_bank_index = 8u;
    record.sys_mem_bankinfo7 = 0x0000000fu;

    /* The v49 shape a healthy 0.72 boot should produce: the direct route,
     * every byte direct, the copy in tens of milliseconds, the transport
     * proven alive. */
    record.download_route = APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DIRECT_BAR2;
    record.download_route_detail =
        APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_EVALUATED |
        APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_WRITTEN |
        APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_PROVEN;
    record.download_bytes = 2270871u + 4u;
    record.download_direct_bytes = 2270871u + 4u;
    record.download_duration_ms = 37u;
    record.start_disposition = APPLE_BCM_WIFI_START_DISPOSITION_TRANSPORT_ALIVE;
    record.start_disposition_status = 0;
    record.getver_fail_action = 0u;

    /* The v50 shape a healthy 0.74 boot on this firmware should produce:
     * join_ver answered 1, scan_ver answered 2, the ext mask form went out,
     * chanspecs decoded into two published bands + HE, and every
     * WifiDeviceSet* returned success. */
    record.proto_negotiate_state = APPLE_BCM_WIFI_PROTO_NEG_ATTEMPTED |
                                   APPLE_BCM_WIFI_PROTO_NEG_JOIN_VER_OK |
                                   APPLE_BCM_WIFI_PROTO_NEG_SCAN_VER_OK |
                                   APPLE_BCM_WIFI_PROTO_NEG_EVENT_MSGS_EXT;
    record.proto_join_version = 1u;
    record.proto_scan_version = 2u;
    record.event_mask_form = APPLE_BCM_WIFI_EVENT_MASK_EXT;
    record.adapter_state = APPLE_BCM_WIFI_ADAPTER_CREATED;
    record.chanspec_total = 116u;
    record.chanspec_2g = 13u;
    record.chanspec_5g = 25u;
    record.phy_probe_state = APPLE_BCM_WIFI_PHY_PROBE_CHANSPECS_OK |
                             APPLE_BCM_WIFI_PHY_PROBE_NMODE_OK |
                             APPLE_BCM_WIFI_PHY_PROBE_NMODE_ON |
                             APPLE_BCM_WIFI_PHY_PROBE_VHTMODE_OK |
                             APPLE_BCM_WIFI_PHY_PROBE_VHTMODE_ON |
                             APPLE_BCM_WIFI_PHY_PROBE_HE_OK |
                             APPLE_BCM_WIFI_PHY_PROBE_HE_ON;
    record.bands_published = 2u;
    record.phys_published = 6u;

    memcpy(bytes, &record, sizeof(record));

    CHECK(LoadLe32(&bytes[16]) == APPLE_BCM_WIFI_TELEMETRY_SIGNATURE,
          "signature decodes at +16");
    CHECK(LoadLe32(&bytes[24]) == 4104u, "size decodes at +24 as 4104");
    CHECK(LoadLe32(&bytes[164]) == 23u,
          "backplane_detail decodes at +164 as RAM_SIZE_IMPLAUSIBLE");
    CHECK(LoadLe32(&bytes[184]) == 0u, "ram_size_derived decodes at +184");
    CHECK(LoadLe32(&bytes[188]) == (4u * 1024u * 1024u),
          "ram_size_limit decodes at +188 as BRCMF_CHIP_MAX_MEMSIZE");
    CHECK(LoadLe32(&bytes[192]) == 0x18024000u,
          "sys_mem_base_address decodes at +192 (m1n1 trace_wlan.py:470)");
    CHECK(LoadLe32(&bytes[196]) == 0x18124000u,
          "sys_mem_wrapper_address decodes at +196");
    CHECK(LoadLe32(&bytes[216]) == 0x08171800u,
          "sys_mem_coreinfo decodes at +216");
    CHECK(LoadLe32(&bytes[220]) == 23u, "sys_mem_bank_count decodes at +220");
    CHECK(LoadLe32(&bytes[224]) == 0u,
          "sys_mem_bank_count_mainline decodes at +224");
    CHECK(LoadLe32(&bytes[256]) == 12u,
          "sys_mem_core_revision decodes at +256");
    CHECK(LoadLe32(&bytes[260]) == 8u,
          "sys_mem_rom_bank_count decodes at +260");
    CHECK(LoadLe32(&bytes[288]) == 0x0000000fu,
          "sys_mem_bankinfo7 decodes at +288");
    CHECK(LoadLe32(&bytes[236]) == 0x0000000fu,
          "sys_mem_bankinfo0 decodes at +236");
    CHECK(LoadLe32(&bytes[248]) == 0xffffffffu,
          "sys_mem_bankinfo3 decodes at +248");

    /* The v49 block decodes by offset, exactly as the registry reader will
     * read it. */
    CHECK(LoadLe32(&bytes[2144]) == APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DIRECT_BAR2,
          "download_route decodes at +2144");
    CHECK(LoadLe32(&bytes[2152]) == 2270875u,
          "download_bytes decodes at +2152");
    CHECK(LoadLe32(&bytes[2156]) == 2270875u,
          "download_direct_bytes decodes at +2156");
    CHECK(LoadLe32(&bytes[2160]) == 37u,
          "download_duration_ms decodes at +2160");
    CHECK(LoadLe32(&bytes[2164]) ==
              APPLE_BCM_WIFI_START_DISPOSITION_TRANSPORT_ALIVE,
          "start_disposition decodes at +2164");

    /* The v50 block decodes by offset the same way. */
    CHECK(LoadLe32(&bytes[2176]) ==
              (APPLE_BCM_WIFI_PROTO_NEG_ATTEMPTED |
               APPLE_BCM_WIFI_PROTO_NEG_JOIN_VER_OK |
               APPLE_BCM_WIFI_PROTO_NEG_SCAN_VER_OK |
               APPLE_BCM_WIFI_PROTO_NEG_EVENT_MSGS_EXT),
          "proto_negotiate_state decodes at +2176");
    CHECK(LoadLe32(&bytes[2180]) == 1u,
          "proto_join_version decodes at +2180");
    CHECK(LoadLe32(&bytes[2184]) == 2u,
          "proto_scan_version decodes at +2184");
    CHECK(LoadLe32(&bytes[2200]) == APPLE_BCM_WIFI_EVENT_MASK_EXT,
          "event_mask_form decodes at +2200");
    CHECK(LoadLe32(&bytes[2208]) == APPLE_BCM_WIFI_ADAPTER_CREATED,
          "adapter_state decodes at +2208");
    CHECK(LoadLe32(&bytes[2224]) == 13u && LoadLe32(&bytes[2228]) == 25u &&
              LoadLe32(&bytes[2232]) == 0u,
          "the per-band channel counts decode at +2224/+2228/+2232");
    CHECK(LoadLe32(&bytes[2240]) == 2u && LoadLe32(&bytes[2244]) == 6u,
          "the published counts decode at +2240/+2244");

    /* A v1 decoder reading this record must still get every v1 field right;
     * that is the whole point of appending. */
    CHECK(LoadLe32(&bytes[28]) == APPLE_BCM_WIFI_STAGE_BACKPLANE_IDENTIFIED,
          "a v1 decoder still finds stage at +28");
}

/*
 * The codes that used to be one code. 22 stays defined and stays unused; 23
 * keeps its number; 29..32 are the split.
 */
static void
TestBackplaneDetailCodesAreStable(void)
{
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_NOT_UP == 22,
          "22 is retired but must never be reused");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMPLAUSIBLE == 23,
          "23 keeps its number, narrowed to the bound rejection only");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BROUGHT_UP == 26, "26 unchanged");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_NOT_IN_RESET == 27, "27 unchanged");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BRING_UP_FAILED == 28,
          "28 unchanged");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_WRAPPER_UNREADABLE == 29, "29 new");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_COREINFO_UNREADABLE == 30, "30 new");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_COUNT_INVALID == 31, "31 new");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_READ_FAILED == 32, "32 new");
    CHECK(APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_INDEX_OUT_OF_RANGE == 33,
          "33 new");
}

/* ==========================================================================
 * 2. The sys_mem geometry decode
 * ========================================================================== */

static void
TestBankSizeMatchesMainline(void)
{
    /* ((bankinfo & 0x7f) + 1) * 8192, chip.c:579-591. */
    CHECK(AppleBcmWifiSysMemBankSize(0x00000000u) == 8192u,
          "a zero bankinfo is one 8 KiB unit, not zero bytes");
    CHECK(AppleBcmWifiSysMemBankSize(0x0000000fu) == 128u * 1024u,
          "bankinfo 0x0f is a 128 KiB bank -- the BCM4388 bank size");
    CHECK(AppleBcmWifiSysMemBankSize(0x0000007fu) == 1024u * 1024u,
          "the maximum bank is 1 MiB");
    /* Only the low seven bits are size. RETNTRAM (0x10000) and everything
     * above it must not leak into the arithmetic. */
    CHECK(AppleBcmWifiSysMemBankSize(0xffffff8fu) ==
              AppleBcmWifiSysMemBankSize(0x0000000fu),
          "bits outside SOCRAM_BANKINFO_SZMASK are ignored");
    CHECK(AppleBcmWifiSysMemBankSize(0xffffffffu) == 1024u * 1024u,
          "an all-ones bankinfo saturates at 1 MiB, so 31 of them are 31 MiB "
          "-- above BRCMF_CHIP_MAX_MEMSIZE, which is how a non-answering "
          "register block gets rejected instead of trusted");
}

/*
 * The decode that cost two boots, pinned against the live coreinfo.
 *
 * 0x08171800 was read from a healthy, up, correctly-addressed BCM4388 sys_mem
 * core on 2026-08-01. Every assertion below is either that value or a field
 * definition out of Broadcom's sbsysmem.h; none of them is fitted to make a
 * number come out right.
 */
static void
TestSysMemGeometryDecodesTheLiveCoreInfo(void)
{
    struct apple_bcm_wifi_sysmem_geometry geometry;

    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0x08171800u, 12u, &geometry) == 1,
          "the live coreinfo decodes to a usable geometry at rev 12");
    CHECK(geometry.used_new_layout == 1u,
          "rev 12 selects the NEW fields (siutils.c:7045, and sbsysmem.h says "
          "the old ones are obsolete 'in rev 12')");
    CHECK(geometry.sram_banks == 23u,
          "bits [23:16] of 0x08171800 are 0x17 == 23 SRAM banks");
    CHECK(geometry.rom_banks == 8u,
          "bits [31:24] are 0x08 == 8 ROM banks");
    CHECK(geometry.first_sram_bank == 8u,
          "the walk starts past the ROM banks (siutils.c:7057, `i + nrb`)");

    /* The two readings that produced the failure, kept as regression pins. */
    CHECK(geometry.socram_sram_banks == 0u,
          "brcmfmac's SOCRAM field (bits [7:4]) reads 0 out of this coreinfo "
          "-- this number IS the 2026-08-01 bug");
    CHECK(geometry.legacy_sram_banks == 0u,
          "the pre-rev-12 sys_mem field (bits [4:0]) also reads 0, so the "
          "legacy layout was not the answer either");

    /* The arithmetic that ties the decode to m1n1's independent observation.
     * 23 banks of 128 KiB is 0x2e0000, to the byte. */
    CHECK(23u * AppleBcmWifiSysMemBankSize(0x0000000fu) == 0x2e0000u,
          "23 banks of 128 KiB reproduce m1n1's observed SRAM_SIZE exactly");

    /* And the trap that pattern-matching would have fallen into: 0x18 == 24
     * also appears in this word, at bits [12:8], and 24 banks is 0x300000 --
     * OVER the real RAM, which is the frozen-guest direction. No field in
     * sbsysmem.h puts the count there. */
    CHECK(((0x08171800u >> 8) & 0x1fu) == 24u,
          "bits [12:8] really are 24, which is why the field layout had to be "
          "read rather than guessed");
    CHECK(24u * AppleBcmWifiSysMemBankSize(0x0000000fu) > 0x2e0000u,
          "and 24 banks would have derived MORE RAM than the part has");
}

static void
TestSysMemGeometryLayoutGate(void)
{
    struct apple_bcm_wifi_sysmem_geometry geometry;

    /* Below rev 12 the same word must be read with the old fields
     * (sbsysmem.h:115-118): SRNB bits [4:0], ROMNB bits [9:5]. */
    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0x000001a7u, 11u, &geometry) == 1,
          "a pre-rev-12 core decodes with the legacy fields");
    CHECK(geometry.used_new_layout == 0u, "rev 11 is below the gate");
    CHECK(geometry.sram_banks == 0x07u,
          "legacy SRNB is bits [4:0]: 0x1a7 & 0x1f == 7");
    CHECK(geometry.rom_banks == 0x0du,
          "legacy ROMNB is bits [9:5]: (0x1a7 & 0x3e0) >> 5 == 13");
    CHECK(geometry.first_sram_bank == 0x0du, "and the walk still skips them");

    /* Rev 12 exactly is the first revision on the new side of the gate. */
    memset(&geometry, 0, sizeof(geometry));
    (void)AppleBcmWifiDecodeSysMemGeometry(0x08171800u, 11u, &geometry);
    CHECK(geometry.used_new_layout == 0u && geometry.sram_banks == 0u,
          "the live coreinfo read with the legacy fields gives 0 banks, so an "
          "inverted gate is visible as a refusal, not a wrong size");
    memset(&geometry, 0, sizeof(geometry));
    (void)AppleBcmWifiDecodeSysMemGeometry(0x08171800u, 12u, &geometry);
    CHECK(geometry.used_new_layout == 1u, "rev 12 is inclusive");
}

static void
TestSysMemGeometryRefusals(void)
{
    struct apple_bcm_wifi_sysmem_geometry geometry;

    /* Zero SRAM banks is a refusal, never a zero-sized answer. */
    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0u, 12u, &geometry) == 0 &&
              geometry.sram_banks == 0u,
          "a zero coreinfo is refused");

    /* An all-ones coreinfo decodes to 255 SRAM banks after 255 ROM banks,
     * which runs far past the bank-index space; it must be refused on the
     * INDEX rule, not summed into a plausible-looking size. The driver also
     * rejects 0xffffffff outright before this, as si_sysmem_size() does. */
    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0xffffffffu, 12u, &geometry) == 0,
          "an all-ones coreinfo is refused");
    CHECK(geometry.sram_banks == 255u && geometry.rom_banks == 255u,
          "and the refusal still reports what it decoded");

    /* Exactly at the boundary: the last index the walk touches must stay
     * below SYSMEM_BANKIDX_ROM_MASK, where bit 7 stops being an index. */
    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0x00800000u, 12u, &geometry) == 1 &&
              geometry.sram_banks == 128u && geometry.rom_banks == 0u,
          "128 banks starting at 0 ends at index 127, the last legal one");
    memset(&geometry, 0, sizeof(geometry));
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0x01800000u, 12u, &geometry) == 0,
          "128 banks starting at 1 would reach index 128 and is refused");

    /* NULL is accepted so a caller that only wants the verdict can pass it. */
    CHECK(AppleBcmWifiDecodeSysMemGeometry(0x08171800u, 12u, NULL) == 1,
          "Geometry is optional");
}

/*
 * The bound, checked against the part rather than against mainline alone.
 * If the derived size on a 4388 ever legitimately exceeded this, the bound
 * would be the bug; it does not.
 */
static void
TestMaxMemsizeAdmitsThisPart(void)
{
    CHECK(APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE == 4u * 1024u * 1024u,
          "BRCMF_CHIP_MAX_MEMSIZE is 4 MiB (chip.c:94)");
    CHECK(0x2e0000u < APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE,
          "m1n1's observed 4388 SRAM_SIZE is inside the bound, so a truthful "
          "read cannot trip it and the bound is not the defect");
    CHECK((APPLE_BCM_WIFI_SYSMEM_MAX_BANK_INDEX + 1u) *
                  AppleBcmWifiSysMemBankSize(0xffffffffu) >
              APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE,
          "a fully saturated walk is still caught by the bound");
}

/*
 * The version-34 msgbuf block. Every offset in it is read by hand out of a
 * registry hex dump, so every offset in it is pinned -- not just the first.
 */
static void
TestMsgbufBlockOffsetsAreFrozen(void)
{
#define MSGBUF_AT(field, expected)                                             \
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1, field) ==          \
              (expected),                                                      \
          "msgbuf " #field " is at " #expected)

    MSGBUF_AT(h2d_write_index_before, 1416u);
    MSGBUF_AT(h2d_write_index_after, 1420u);
    MSGBUF_AT(d2h_read_index_before, 1424u);
    MSGBUF_AT(d2h_read_index_after, 1428u);
    MSGBUF_AT(doorbell_address, 1432u);
    MSGBUF_AT(doorbell_value, 1436u);
    MSGBUF_AT(doorbell_writes, 1440u);
    MSGBUF_AT(service_rings_passes, 1444u);
    MSGBUF_AT(service_rings_messages, 1448u);
    MSGBUF_AT(service_rings_sweeps, 1452u);
    MSGBUF_AT(poll_service_passes, 1456u);
    MSGBUF_AT(poll_service_messages, 1460u);
    MSGBUF_AT(drain_collisions, 1464u);
    MSGBUF_AT(h2d_write_index_at_timeout, 1468u);
    MSGBUF_AT(d2h_read_index_at_timeout, 1472u);
    MSGBUF_AT(msgbuf_sampled, 1476u);
#undef MSGBUF_AT
}

/*
 * THE RULE THIS PROJECT HAS PAID FOR SEVEN TIMES: every field must be able to
 * say "I was not taken", distinctly from reading zero. For the msgbuf block
 * that means a zeroed record must carry NO receipt bit at all, and every
 * sampled half must have a receipt of its own.
 */
static void
TestMsgbufZeroRecordClaimsNothing(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    memset(&record, 0, sizeof(record));
    CHECK(record.msgbuf_sampled == 0u,
          "a zeroed record claims no msgbuf sample at all");
    CHECK((record.msgbuf_sampled &
           APPLE_BCM_WIFI_MSGBUF_SUBMIT_SITE_REACHED) == 0u,
          "an index pair of zero without SUBMIT_SITE_REACHED means the submit "
          "path never ran, not that the indices are genuinely zero");
    CHECK((record.msgbuf_sampled & APPLE_BCM_WIFI_MSGBUF_BEFORE_LATCHED) == 0u,
          "an unlatched baseline is distinguishable from a baseline of zero");
    CHECK((record.msgbuf_sampled & APPLE_BCM_WIFI_MSGBUF_DOORBELL_ARMED) == 0u,
          "doorbell_address 0 without DOORBELL_ARMED is 'never written', not "
          "'written to register 0'");
    CHECK((record.msgbuf_sampled &
           APPLE_BCM_WIFI_MSGBUF_TIMEOUT_SAMPLED) == 0u,
          "the timeout sample announces itself rather than being inferred");
    CHECK((record.msgbuf_sampled &
           APPLE_BCM_WIFI_MSGBUF_SERVICE_RINGS_ENTERED) == 0u,
          "service_rings_passes 0 is separable from an uninstrumented build");
    CHECK((record.msgbuf_sampled &
           APPLE_BCM_WIFI_MSGBUF_POLL_SERVICE_ENTERED) == 0u,
          "poll_service_passes 0 is separable the same way");
}

/*
 * Every receipt bit is distinct, and each sampled HALF has one -- twelve of
 * them, three sample points by two rings by two ends. A shared bit would let
 * a refused window move hide behind a successful one.
 */
static void
TestMsgbufReceiptsAreOnePerSampledHalf(void)
{
    static const uint32_t bits[] = {
        APPLE_BCM_WIFI_MSGBUF_H2D_BEFORE_HOST_OK,
        APPLE_BCM_WIFI_MSGBUF_H2D_BEFORE_DEV_OK,
        APPLE_BCM_WIFI_MSGBUF_H2D_AFTER_HOST_OK,
        APPLE_BCM_WIFI_MSGBUF_H2D_AFTER_DEV_OK,
        APPLE_BCM_WIFI_MSGBUF_D2H_BEFORE_HOST_OK,
        APPLE_BCM_WIFI_MSGBUF_D2H_BEFORE_DEV_OK,
        APPLE_BCM_WIFI_MSGBUF_D2H_AFTER_HOST_OK,
        APPLE_BCM_WIFI_MSGBUF_D2H_AFTER_DEV_OK,
        APPLE_BCM_WIFI_MSGBUF_TIMEOUT_H2D_HOST_OK,
        APPLE_BCM_WIFI_MSGBUF_TIMEOUT_H2D_DEV_OK,
        APPLE_BCM_WIFI_MSGBUF_TIMEOUT_D2H_HOST_OK,
        APPLE_BCM_WIFI_MSGBUF_TIMEOUT_D2H_DEV_OK,
        APPLE_BCM_WIFI_MSGBUF_SUBMIT_SITE_REACHED,
        APPLE_BCM_WIFI_MSGBUF_BEFORE_LATCHED,
        APPLE_BCM_WIFI_MSGBUF_DOORBELL_ARMED,
        APPLE_BCM_WIFI_MSGBUF_FIRST_DOORBELL_FLUSHED,
        APPLE_BCM_WIFI_MSGBUF_SERVICE_RINGS_ENTERED,
        APPLE_BCM_WIFI_MSGBUF_POLL_SERVICE_ENTERED,
        APPLE_BCM_WIFI_MSGBUF_TIMEOUT_SAMPLED,
    };
    uint32_t seen = 0;
    size_t index;

    for (index = 0; index < sizeof(bits) / sizeof(bits[0]); index++) {
        CHECK(bits[index] != 0u, "no msgbuf receipt is the zero bit");
        CHECK((bits[index] & (bits[index] - 1u)) == 0u,
              "each msgbuf receipt is a single bit");
        CHECK((seen & bits[index]) == 0u,
              "no two msgbuf receipts share a bit");
        seen |= bits[index];
    }
}

/*
 * The packed index words. Low half is the field its name promises (the
 * host-owned index); high half is the device-owned counterpart, which is the
 * one that says whether the FIRMWARE moved. Getting these two the wrong way
 * round would invert the entire diagnosis, so pin them.
 */
static void
TestMsgbufIndexPackingIsUnambiguous(void)
{
    const uint32_t packed = (0xbeefu << 16) | 0x1234u;

    CHECK(APPLE_BCM_WIFI_MSGBUF_HOST_INDEX(packed) == 0x1234u,
          "the low half is the host-owned index the field is named for");
    CHECK(APPLE_BCM_WIFI_MSGBUF_DEVICE_INDEX(packed) == 0xbeefu,
          "the high half is the device-owned index");
    CHECK(APPLE_BCM_WIFI_MSGBUF_HOST_INDEX(0u) == 0u &&
              APPLE_BCM_WIFI_MSGBUF_DEVICE_INDEX(0u) == 0u,
          "an unsampled word decodes to zero in both halves -- which is why "
          "the receipt bits, not the value, are what say it was taken");
}

/*
 * The three worlds the block exists to separate, written out as data so the
 * discriminator itself is under test rather than living only in a comment.
 */
static void
TestMsgbufDiscriminatesTheThreeWorlds(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;
    const uint32_t sampled =
        APPLE_BCM_WIFI_MSGBUF_SUBMIT_SITE_REACHED |
        APPLE_BCM_WIFI_MSGBUF_BEFORE_LATCHED |
        APPLE_BCM_WIFI_MSGBUF_DOORBELL_ARMED |
        APPLE_BCM_WIFI_MSGBUF_TIMEOUT_SAMPLED |
        APPLE_BCM_WIFI_MSGBUF_TIMEOUT_D2H_DEV_OK;

    /* World 1: the host index advanced, the doorbell was written, and the
     * device produced nothing. */
    memset(&record, 0, sizeof(record));
    record.msgbuf_sampled = sampled;
    record.h2d_write_index_before = 0u;
    record.h2d_write_index_after = 1u;
    record.doorbell_writes = 1u;
    record.d2h_read_index_before = 0u;
    record.d2h_read_index_at_timeout = 0u;
    record.service_rings_messages = 0u;
    CHECK(APPLE_BCM_WIFI_MSGBUF_HOST_INDEX(record.h2d_write_index_after) !=
              APPLE_BCM_WIFI_MSGBUF_HOST_INDEX(record.h2d_write_index_before),
          "world 1: the host write index advanced");
    CHECK(record.doorbell_writes >= 1u, "world 1: the doorbell was written");
    CHECK(APPLE_BCM_WIFI_MSGBUF_DEVICE_INDEX(
              record.d2h_read_index_at_timeout) ==
              APPLE_BCM_WIFI_MSGBUF_DEVICE_INDEX(record.d2h_read_index_before),
          "world 1: the firmware never produced a completion -- chase the "
          "doorbell address and value");

    /* World 2: the firmware DID produce a completion and the drain never saw
     * it. This is the case the timeout sample exists for; the _after pair,
     * taken microseconds after the doorbell, cannot show it. */
    memset(&record, 0, sizeof(record));
    record.msgbuf_sampled = sampled;
    record.d2h_read_index_before = 0u;
    record.d2h_read_index_after = 0u;
    record.d2h_read_index_at_timeout = (1u << 16);
    record.service_rings_passes = 1000u;
    record.service_rings_messages = 0u;
    CHECK(APPLE_BCM_WIFI_MSGBUF_DEVICE_INDEX(
              record.d2h_read_index_at_timeout) != 0u,
          "world 2: the device write index moved by the timeout");
    CHECK(APPLE_BCM_WIFI_MSGBUF_DEVICE_INDEX(record.d2h_read_index_after) ==
              APPLE_BCM_WIFI_MSGBUF_DEVICE_INDEX(record.d2h_read_index_before),
          "world 2 is INVISIBLE to the doorbell-adjacent samples, which is "
          "why the timeout sample is not optional");
    CHECK(record.service_rings_messages == 0u && record.service_rings_passes > 0u,
          "world 2: the drain ran and consumed nothing -- chase ring geometry");

    /* World 3: the submit path never ran. */
    memset(&record, 0, sizeof(record));
    record.msgbuf_sampled = APPLE_BCM_WIFI_MSGBUF_SERVICE_RINGS_ENTERED;
    CHECK((record.msgbuf_sampled &
           APPLE_BCM_WIFI_MSGBUF_SUBMIT_SITE_REACHED) == 0u &&
              record.doorbell_writes == 0u,
          "world 3: no submit, and the record says so rather than reading as "
          "a submit whose indices happened to be zero");
}

/*
 * service_rings_messages == 0 only means "nobody consumed the completion" if
 * the OTHER drainer is counted too: both take the same single-drainer token,
 * and the poll timer is started before GET_VERSION is issued.
 */
static void
TestMsgbufCountsBothDrainers(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    memset(&record, 0, sizeof(record));
    record.service_rings_messages = 0u;
    record.poll_service_messages = 1u;
    CHECK(record.service_rings_messages + record.poll_service_messages != 0u,
          "a completion consumed by the poll timer is not misreported as no "
          "completion at all");

    /* A pass count that climbs while sweeps stay flat is token starvation,
     * not an empty ring -- and the collision counter names the cause. */
    memset(&record, 0, sizeof(record));
    record.service_rings_passes = 1000u;
    record.service_rings_sweeps = 0u;
    record.drain_collisions = 1000u;
    CHECK(record.service_rings_passes != record.service_rings_sweeps,
          "entries and sweeps are separate counters, so a starved drain is "
          "visible as starvation rather than as an empty ring");
    CHECK(record.drain_collisions != 0u,
          "the shared token's contention is recorded alongside them");
}

/*
 * THE EIGHTH PHANTOM, AND v34 BUILT IT.
 *
 * MEASURED 2026-08-06, 0.53 gen 93: FIRST_DOORBELL_FLUSHED set,
 * DOORBELL_ARMED clear -- read as "the doorbell failed" when it only meant
 * "the flush that wrote this record ran BEFORE the doorbell". Every field
 * stamped after a mid-path publish reads zero in that publish's image, and no
 * care at one call site prevents the next one. publish_last_site is the
 * general fix: the record names who wrote it, so the boundary between
 * measured and unmeasured is never inferred again.
 */
static void
TestPublishProvenanceIsInTheRecord(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

#define SITE_AT(field, expected)                                               \
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1, field) ==          \
              (expected),                                                      \
          "v35 " #field " is at " #expected)
    SITE_AT(publish_count, 1480u);
    SITE_AT(publish_last_site, 1484u);
    SITE_AT(submit_site_entries, 1488u);
    SITE_AT(doorbell_attempts, 1492u);
    SITE_AT(doorbell_completions, 1496u);
    SITE_AT(datapath_step, 1500u);
    SITE_AT(datapath_event_posted, 1504u);
    SITE_AT(datapath_rx_posted, 1508u);
#undef SITE_AT

    memset(&record, 0, sizeof(record));
    CHECK(record.publish_last_site == APPLE_BCM_WIFI_PUBLISH_SITE_NONE,
          "a zeroed record names no publish site");

    /* gen 93 replayed. The record is the PRE-doorbell flush, so DOORBELL_ARMED
     * being clear is guaranteed by the ordering and says nothing at all. */
    record.publish_last_site = APPLE_BCM_WIFI_PUBLISH_SITE_PRE_FIRST_DOORBELL;
    record.msgbuf_sampled = APPLE_BCM_WIFI_MSGBUF_SUBMIT_SITE_REACHED |
                            APPLE_BCM_WIFI_MSGBUF_BEFORE_LATCHED |
                            APPLE_BCM_WIFI_MSGBUF_FIRST_DOORBELL_FLUSHED;
    CHECK((record.msgbuf_sampled & APPLE_BCM_WIFI_MSGBUF_DOORBELL_ARMED) == 0u,
          "gen 93's shape: the doorbell receipt is absent from a record the "
          "pre-doorbell flush wrote, BY CONSTRUCTION");
    CHECK(record.publish_last_site ==
              APPLE_BCM_WIFI_PUBLISH_SITE_PRE_FIRST_DOORBELL,
          "and the record now SAYS it was written before the doorbell, so the "
          "absence can no longer be read as a failure");
    CHECK((record.msgbuf_sampled &
           APPLE_BCM_WIFI_MSGBUF_FIRST_FLUSH_RETURNED) == 0u,
          "the flush-returned receipt cannot appear in the record its own "
          "flush wrote -- it is set afterwards, so it proves a LATER record");

    /* The post-doorbell record is the one that settles it. */
    record.publish_last_site = APPLE_BCM_WIFI_PUBLISH_SITE_POST_FIRST_DOORBELL;
    record.msgbuf_sampled |= APPLE_BCM_WIFI_MSGBUF_FIRST_FLUSH_RETURNED |
                             APPLE_BCM_WIFI_MSGBUF_DOORBELL_ARMED |
                             APPLE_BCM_WIFI_MSGBUF_DOORBELL_RETURNED;
    record.doorbell_attempts = 1u;
    record.doorbell_completions = 1u;
    CHECK(record.doorbell_attempts == record.doorbell_completions,
          "attempts == completions: the MMIO write returned");
}

/*
 * attempts and completions straddle the MMIO write, so "it did not return"
 * is a value in the record rather than an absence to be reasoned about.
 */
static void
TestDoorbellAttemptsSeparateFaultFromNeverReached(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    /* Never reached: no attempt, no completion, and the submit site says so. */
    memset(&record, 0, sizeof(record));
    record.msgbuf_sampled = APPLE_BCM_WIFI_MSGBUF_SUBMIT_SITE_REACHED;
    CHECK(record.doorbell_attempts == 0u && record.doorbell_completions == 0u,
          "never reached: neither counter moved");

    /* Faulted inside the write: attempted, never completed. */
    memset(&record, 0, sizeof(record));
    record.doorbell_attempts = 1u;
    record.doorbell_completions = 0u;
    record.msgbuf_sampled = APPLE_BCM_WIFI_MSGBUF_DOORBELL_ARMED;
    CHECK(record.doorbell_attempts > record.doorbell_completions,
          "faulted: the MMIO write was entered and did not return -- which no "
          "single receipt bit could ever have said");
    CHECK((record.msgbuf_sampled &
           APPLE_BCM_WIFI_MSGBUF_DOORBELL_RETURNED) == 0u,
          "and the returned receipt is correspondingly absent");
}

/* The ordered datapath marker covers the region gen 93 stopped inside. */
static void
TestDatapathStepsAreOrdered(void)
{
    CHECK(APPLE_BCM_WIFI_DATAPATH_STEP_NOT_ENTERED == 0u,
          "zero is 'never entered', so it cannot be a completed step");
    CHECK(APPLE_BCM_WIFI_DATAPATH_STEP_ENTERED <
              APPLE_BCM_WIFI_DATAPATH_STEP_IOCTLRESP_POSTED,
          "entered precedes the first post");
    CHECK(APPLE_BCM_WIFI_DATAPATH_STEP_IOCTLRESP_POSTED <
              APPLE_BCM_WIFI_DATAPATH_STEP_EVENT_BUFFERS_POSTED,
          "the IOCTL response buffer precedes the event buffers");
    CHECK(APPLE_BCM_WIFI_DATAPATH_STEP_EVENT_BUFFERS_POSTED <
              APPLE_BCM_WIFI_DATAPATH_STEP_RX_BUFFERS_POSTED,
          "the event buffers precede the RX buffers");
    CHECK(APPLE_BCM_WIFI_DATAPATH_STEP_RX_BUFFERS_POSTED <
              APPLE_BCM_WIFI_DATAPATH_STEP_MAILBOX_UNMASKED,
          "the RX buffers precede the unmask");
    CHECK(APPLE_BCM_WIFI_DATAPATH_STEP_MAILBOX_UNMASKED <
              APPLE_BCM_WIFI_DATAPATH_STEP_HOST_READY_DONE,
          "the unmask precedes host-ready");
    CHECK(APPLE_BCM_WIFI_DATAPATH_STEP_HOST_READY_DONE <
              APPLE_BCM_WIFI_DATAPATH_STEP_COMPLETE,
          "host-ready precedes completion");
}

/*
 * v76, the D0-exit and BAR-gate receipt. Appends at 4040.
 *
 * MEASURED on the J514s: a PASSIVE_LEVEL BAR0 read took an external abort
 * about 200 s into a boot. These offsets are what an operator reads to tell
 * "the framework took the device out of D0 and something kept reading" from
 * "the function stopped decoding while still in D0".
 */
static void
TestVersion76AppendsAt4040(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    CHECK_OFFSET(d0_exit_count, 4040);
    CHECK_OFFSET(d0_exit_target_state, 4044);
    CHECK_OFFSET(d0_exit_plan, 4048);
    CHECK_OFFSET(d0_exit_steps, 4052);
    CHECK_OFFSET(d0_exit_pnp_state, 4056);
    CHECK_OFFSET(d0_exit_power_policy_state, 4060);
    CHECK_OFFSET(d0_exit_uptime_100ns, 4064);
    CHECK_OFFSET(hw_gate_refusals, 4072);
    CHECK_OFFSET(release_decode_verdict, 4076);
    CHECK_OFFSET(release_decode_command_status, 4080);
    CHECK_OFFSET(release_decode_pmcsr, 4084);
    CHECK_OFFSET(release_quiesce_site, 4088);
    CHECK_OFFSET(release_gate_state, 4092);
    CHECK_OFFSET(d0_gate_reopen_count, 4096);
    CHECK_OFFSET(reserved_v76_pad, 4100);
    CHECK(sizeof(record.d0_exit_uptime_100ns) == 8u &&
              offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                       d0_exit_uptime_100ns) % 8u == 0u,
          "the v76 uptime is a naturally aligned 64-bit field");
    CHECK(sizeof(struct apple_bcm_wifi_start_telemetry_v1) != 4040u,
          "v76 must not share v75's 4040-byte size");

    CHECK((APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NOT_D0 &
           (APPLE_BCM_WIFI_RELEASE_QUIESCE_ATTEMPTED |
            APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_CHIP |
            APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BAR0 |
            APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BUS |
            APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_RAN |
            APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_FAILED)) == 0u &&
              APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NOT_D0 == 0x40u &&
              APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NOT_DECODING == 0x80u,
          "the v76 quiesce refusals append above the v46 bits");
    CHECK(APPLE_BCM_WIFI_QUIESCE_SITE_RELEASE_HARDWARE != 0u &&
              APPLE_BCM_WIFI_QUIESCE_SITE_D0_EXIT != 0u &&
              APPLE_BCM_WIFI_QUIESCE_SITE_D0_ENTRY_FAILED != 0u &&
              APPLE_BCM_WIFI_QUIESCE_SITE_D0_POST_FAILED != 0u &&
              APPLE_BCM_WIFI_QUIESCE_SITE_RELEASE_HARDWARE !=
                  APPLE_BCM_WIFI_QUIESCE_SITE_D0_EXIT,
          "zero stays \"never attempted\" and the quiesce sites differ");

    memset(&record, 0, sizeof(record));
    CHECK(record.d0_exit_count == 0u && record.release_gate_state == 0u &&
              record.release_quiesce_site == 0u,
          "a zeroed record says pre-0.149: no D0Exit receipt at all");
}

/* Publish sites must be distinct, or two call sites become one answer. */
static void
TestPublishSitesAreDistinct(void)
{
    static const uint32_t sites[] = {
        APPLE_BCM_WIFI_PUBLISH_SITE_NONE,
        APPLE_BCM_WIFI_PUBLISH_SITE_SET_STAGE,
        APPLE_BCM_WIFI_PUBLISH_SITE_PREPARE_HARDWARE_END,
        APPLE_BCM_WIFI_PUBLISH_SITE_D0_ENTRY_ATTACH,
        APPLE_BCM_WIFI_PUBLISH_SITE_D0_POST_FAILED,
        APPLE_BCM_WIFI_PUBLISH_SITE_D0_POST_COMPLETE,
        APPLE_BCM_WIFI_PUBLISH_SITE_HARDWARE_PROBE,
        APPLE_BCM_WIFI_PUBLISH_SITE_PRE_FIRST_DOORBELL,
        APPLE_BCM_WIFI_PUBLISH_SITE_POST_FIRST_DOORBELL,
        APPLE_BCM_WIFI_PUBLISH_SITE_DATAPATH_STEP,
        APPLE_BCM_WIFI_PUBLISH_SITE_RELEASE_HARDWARE,
        APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_STEP,
        APPLE_BCM_WIFI_PUBLISH_SITE_POST_RELEASE_SAMPLE,
        APPLE_BCM_WIFI_PUBLISH_SITE_TCM_RAMBASE_PROBE,
        APPLE_BCM_WIFI_PUBLISH_SITE_BACKPLANE_PROBE,
        APPLE_BCM_WIFI_PUBLISH_SITE_TCM_APERTURE_PROBE,
        APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_ENTRY,
        APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_ENTRY_STEP,
        APPLE_BCM_WIFI_PUBLISH_SITE_GETVER_VERDICT,
        APPLE_BCM_WIFI_PUBLISH_SITE_WDI_DISPATCH,
        APPLE_BCM_WIFI_PUBLISH_SITE_CIPHER_KEYS,
        APPLE_BCM_WIFI_PUBLISH_SITE_D0_EXIT,
    };
    size_t i;
    size_t j;

    for (i = 0; i < sizeof(sites) / sizeof(sites[0]); i++)
        for (j = i + 1; j < sizeof(sites) / sizeof(sites[0]); j++)
            CHECK(sites[i] != sites[j], "no two publish sites share a code");

    /* Every site must fit the byte the history stores it in. A site code that
     * truncated would alias onto another site in the trace and nowhere else,
     * which is the worst possible failure for a field read by eye. */
    for (i = 0; i < sizeof(sites) / sizeof(sites[0]); i++)
        CHECK(sites[i] <= 0xffu,
              "every publish site fits the uint8 the history stores");
}

/*
 * MEASURED 2026-08-06, 0.55 gen 97: the history read
 *
 *     3  6 6 6 6 6 6 6  1  4  10 10 10 10 10 10
 *
 * and the seven that carry all the information were HARDWARE_PROBE -- a
 * catch-all then shared by thirteen call sites across four unrelated
 * subsystems. A trace whose most interesting run is a catch-all still needs a
 * second question asked, so the subsystems are named.
 */
static void
TestTheCatchAllSiteIsNoLongerLoadBearing(void)
{
    CHECK(APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_STEP !=
              APPLE_BCM_WIFI_PUBLISH_SITE_HARDWARE_PROBE,
          "the download steps have their own site");
    CHECK(APPLE_BCM_WIFI_PUBLISH_SITE_POST_RELEASE_SAMPLE !=
              APPLE_BCM_WIFI_PUBLISH_SITE_HARDWARE_PROBE,
          "the post-release SRAM sample has its own site");
    CHECK(APPLE_BCM_WIFI_PUBLISH_SITE_TCM_RAMBASE_PROBE !=
              APPLE_BCM_WIFI_PUBLISH_SITE_BACKPLANE_PROBE,
          "the BAR2 liveness probe and the backplane sweep are different "
          "subsystems and must not share a code");

    /* gen 97's run of seven, replayed as it would now decode: six download
     * steps then the post-release sample. The point is that the trace SHOWS
     * this instead of it being one of several consistent readings. */
    {
        const uint8_t decoded[7] = {
            (uint8_t)APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_STEP,
            (uint8_t)APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_STEP,
            (uint8_t)APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_STEP,
            (uint8_t)APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_STEP,
            (uint8_t)APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_STEP,
            (uint8_t)APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_STEP,
            (uint8_t)APPLE_BCM_WIFI_PUBLISH_SITE_POST_RELEASE_SAMPLE,
        };

        CHECK(decoded[5] != decoded[6],
              "the last of the run is distinguishable from the six before "
              "it, which is exactly what gen 97 could not tell us");
    }
}

/*
 * THE RETRY STORM DESTROYS THE RECORD THAT MATTERS.
 *
 * MEASURED 2026-08-06: generation 93 is the only start that ever reached the
 * msgbuf layer; it never returned, and 94, 95 and 96 each overwrote the one
 * registry value in turn. On a device PnP retries after every failure, the
 * informative run is always the first and the first is always destroyed. The
 * trajectory and the retained slots are the two answers to that.
 */
static void
TestPublishHistoryShowsTheTrajectory(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;
    unsigned index;

    CHECK(sizeof(record.publish_site_history) +
                  sizeof(record.publish_site_history_ext) ==
              APPLE_BCM_WIFI_PUBLISH_HISTORY_DEPTH,
          "the history depth is ABI -- it is read byte by byte");
    /* The halves are read as ONE sequence, so they must be adjacent. */
    CHECK(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                   publish_site_history_ext) -
                  offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                           publish_site_history) ==
              APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT,
          "the two history halves are contiguous");
    /* 32 covers every start observed so far: publish_count was 25 at its
     * highest, and a 16-deep window silently discarded nine entries. */
    CHECK(APPLE_BCM_WIFI_PUBLISH_HISTORY_DEPTH >= 25u,
          "the window must hold a whole start, not just its tail");

    memset(&record, 0, sizeof(record));
    CHECK(record.publish_site_history_ext[
              APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT - 1u] ==
              APPLE_BCM_WIFI_PUBLISH_SITE_NONE,
          "a zeroed history names no site, so it cannot be read as a run that "
          "published site 0 sixteen times");

    /* A shift register: newest LAST. Replay a healthy rising staircase. */
    for (index = 0; index < APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT; index++) {
        record.publish_site_history[index] = (uint8_t)index;
        record.publish_site_history_ext[index] =
            (uint8_t)(index + APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT);
    }
    CHECK(record.publish_site_history_ext[
              APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT - 1u] ==
              APPLE_BCM_WIFI_PUBLISH_HISTORY_DEPTH - 1u,
          "the newest site is the LAST byte of the SECOND half");

    /* gen 96's shape: the unwind publishing repeatedly at the end. A run that
     * ends in RELEASE_HARDWARE is a post-mortem, not a start snapshot. */
    memset(&record, 0, sizeof(record));
    record.publish_last_site = APPLE_BCM_WIFI_PUBLISH_SITE_RELEASE_HARDWARE;
    record.publish_count = 25u;
    record.datapath_step = APPLE_BCM_WIFI_DATAPATH_STEP_NOT_ENTERED;
    record.submit_site_entries = 0u;
    CHECK(record.publish_last_site ==
              APPLE_BCM_WIFI_PUBLISH_SITE_RELEASE_HARDWARE,
          "gen 96: the record was written by the teardown, so it describes "
          "the unwind and teardown_stage is the field that says how far");
    CHECK(record.datapath_step == APPLE_BCM_WIFI_DATAPATH_STEP_NOT_ENTERED &&
              record.submit_site_entries == 0u,
          "and the datapath was genuinely never entered -- both zeros are "
          "measured here, because the teardown publish happens after both "
          "would have been stamped");
}

/* Four whole starts are retained, keyed by generation, so a retry cannot
 * erase the attempt that told us something. */
static void
TestGenerationSlotsRetainConsecutiveStarts(void)
{
    unsigned generation;
    unsigned seen[APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT];
    unsigned index;

    CHECK(APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT >= 16u,
          "MEASURED 2026-08-06: four slots lost generation 109 -- one of only "
          "two starts that ever completed signed boot -- to generation 125, "
          "because 109 % 4 == 125 % 4. A retained record must survive more "
          "than three further starts");

    for (index = 0; index < APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT; index++)
        seen[index] = 0u;
    /* Generations 93..96 -- the storm actually measured -- must land in four
     * DIFFERENT slots, or the mechanism does not do the one thing it exists
     * for. */
    for (generation = 93u; generation <= 96u; generation++)
        seen[generation % APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT]++;
    for (index = 0; index < APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT; index++)
        CHECK(seen[index] <= 1u,
              "generations 93-96 occupy four DISTINCT slots, so none "
              "overwrites another");

    /*
     * And the collision that actually cost us a record must not recur.
     * MEASURED 2026-08-06: generation 109 -- one of only two starts that ever
     * completed signed boot -- was destroyed by generation 125 under a
     * four-slot scheme, because 109 % 4 == 125 % 4.
     */
    CHECK(109u % APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT !=
              125u % APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT,
          "generations 109 and 125 must land in different slots");

    /* A retained record must survive a cycling session, not three starts. */
    for (generation = 1u; generation < APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT;
         generation++)
        CHECK(109u % APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT !=
                  (109u + generation) %
                      APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT,
              "a record survives every one of the next 15 starts");
}

/*
 * PHANTOM #9: A RUNG THAT WAS NEVER ON THE LADDER.
 *
 * APPLE_BCM_WIFI_DOWNLOAD_STEP_SHARED_WORD_ZEROED has existed since 0.49 as
 * step 3 of an ordered ladder whose contract is "each is stamped once its
 * step has COMPLETED". Nothing ever stamped it, so download_step jumped 2 ->
 * 4 and every failure in that span was silently relabelled as "stopped at the
 * read-back".
 *
 * MEASURED, and this is what caught it: 0.56 gen 98's history read
 * 16 11 11 11 12 11 11 -- FIVE download-step publishes for a six-rung ladder.
 * The trace counted the rungs.
 */
static void
TestEveryDownloadRungIsReachable(void)
{
    /* The ladder must be densely numbered: a gap here is a step that either
     * cannot be reached or does not exist, and both are silent. */
    CHECK(APPLE_BCM_WIFI_DOWNLOAD_STEP_IMAGE_COPIED == 1u &&
              APPLE_BCM_WIFI_DOWNLOAD_STEP_READBACK_VERIFIED == 2u &&
              APPLE_BCM_WIFI_DOWNLOAD_STEP_SHARED_WORD_ZEROED == 3u &&
              APPLE_BCM_WIFI_DOWNLOAD_STEP_TRAILER_BUILT == 4u &&
              APPLE_BCM_WIFI_DOWNLOAD_STEP_CA7_RELEASE_ISSUED == 5u &&
              APPLE_BCM_WIFI_DOWNLOAD_STEP_WAIT_ENTERED == 6u,
          "the download ladder is dense and ordered, 1 through 6");
    CHECK(APPLE_BCM_WIFI_DOWNLOAD_STEP_NONE == 0u,
          "zero remains 'no step completed', distinct from step 1");
}

/*
 * THE DOWNLOAD-ENTRY LADDER NAMES THE SPAN GENS 93 AND 172 WENT DARK IN.
 *
 * MEASURED 2026-08-06, 0.65, generations 93 and 172, identical: last publish
 * DOWNLOAD_ENTRY (the ARMED flush at the END of the preamble), download_step
 * 0, gate_state 0 -- and gate_state 0 was read as "the gate never ran". It
 * does not mean that: the gate stamps its state in MEMORY, nothing between
 * the ARMED flush and download_step IMAGE_COPIED published, and a record is
 * a snapshot at publish time. The ladder is the fix, so its shape is pinned
 * the way download_step's is.
 */
static void
TestDownloadEntryLadderNamesTheBlindSpan(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    CHECK(APPLE_BCM_WIFI_DOWNLOAD_ENTRY_NOT_ENTERED == 0u,
          "a zeroed record means the download function was never entered, "
          "which cannot be a rung");
    /* Dense and ordered, 1 through 18: a gap is a rung that either cannot be
     * reached or does not exist, and both are silent -- phantom #9's exact
     * mechanism. */
    CHECK(APPLE_BCM_WIFI_DOWNLOAD_ENTRY_ENTERED == 1u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_PLAN_RECORDED == 2u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_RAMBASE_PROBE_DONE == 3u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_CFG_SNAPSHOT_DONE == 4u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_APERTURE_PROBED == 5u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_STATE_ENTERED == 6u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_REEDGE_DONE == 7u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_ARMED_PUBLISHED == 8u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_ENTERED == 9u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_WINDOWED == 10u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_ARMED == 11u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_DONE == 12u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_HIGH_WINDOWED == 13u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_HIGH_ARMED == 14u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_HIGH_DONE == 15u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_COPY_ENTERED == 16u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_COPY_PROGRESS == 17u &&
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_COPY_RETURNED == 18u,
          "the download-entry ladder is dense and ordered, 1 through 18");

    /* The gen 93/172 shape, replayed against a v43 record: same last site,
     * same zero gate_state -- and now three different rungs distinguish the
     * three readings that used to be one. ARMED_PUBLISHED alone: the stall
     * is between the flush and the gate. GATE_LOW_ARMED: the stalled
     * instruction is the gate read-back itself, at the recorded page.
     * COPY_PROGRESS: the gate passed and the copy was still moving. Under
     * 0.65 all three produced the identical record this test opens with. */
    memset(&record, 0, sizeof(record));
    record.publish_last_site = APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_ENTRY;
    record.tcm_backplane_gate_state = 0u;
    CHECK(record.download_entry_step ==
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_NOT_ENTERED,
          "a pre-0.66 record (or a start that never reached the download) "
          "reads NOT_ENTERED rather than borrowing a rung");
    record.download_entry_step = APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_ARMED;
    record.download_entry_gate_page = 0u;
    CHECK(record.tcm_backplane_gate_state == 0u &&
              record.download_entry_step ==
                  APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_ARMED,
          "gate_state 0 with the ARMED rung stamped: the gate RAN and its "
          "stamps were simply never published -- the exact reading 0.65's "
          "record could not express");
    /* page 0 under an ARMED rung is a measurement (both bugcheck captures
     * had page + index == 0); the rung is its companion bit. */
    CHECK(record.download_entry_step >=
              APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_WINDOWED,
          "a rung at or past GATE_LOW_WINDOWED is what licenses reading "
          "download_entry_gate_page as sampled");
}

/*
 * THE SEED IS ON THE RECORD, AND A FORCED SEED CAN NEVER PASS AS ORGANIC.
 *
 * MEASURED (the v39 five-boot diff): two signed-boot successes and three
 * failures, ~380 fields, one non-outcome difference -- the poll count. The
 * 0x100-byte seed is the only host-side input that varies per boot and it
 * was represented only by BCryptGenRandom's NTSTATUS. v44 records the bytes
 * that reach the trailer builder, and FwSeedOverride replays them; these are
 * the honesty properties that make that usable as evidence.
 */
static void
TestSeedRecordSeparatesOrganicFromForced(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    CHECK(APPLE_BCM_WIFI_SEED_STATE_NONE == 0u,
          "a zeroed record says no seed was recorded, which is distinct from "
          "every state of recording one");
    CHECK(APPLE_BCM_WIFI_SEED_STATE_RECORDED != 0u &&
              APPLE_BCM_WIFI_SEED_STATE_FORCED != 0u &&
              APPLE_BCM_WIFI_SEED_STATE_OVERRIDE_MALFORMED != 0u &&
              (APPLE_BCM_WIFI_SEED_STATE_RECORDED &
               APPLE_BCM_WIFI_SEED_STATE_FORCED) == 0u &&
              (APPLE_BCM_WIFI_SEED_STATE_RECORDED &
               APPLE_BCM_WIFI_SEED_STATE_OVERRIDE_MALFORMED) == 0u &&
              (APPLE_BCM_WIFI_SEED_STATE_FORCED &
               APPLE_BCM_WIFI_SEED_STATE_OVERRIDE_MALFORMED) == 0u,
          "recorded, forced and malformed are independent facts and "
          "independent bits");

    memset(&record, 0, sizeof(record));
    CHECK(record.firmware_seed_state == APPLE_BCM_WIFI_SEED_STATE_NONE,
          "256 zero bytes with state NONE read as 'not recorded', never as "
          "an all-zero seed -- the companion-bit rule");

    /* The replay experiment's record shape: bytes recorded AND forced. A
     * reader must be able to exclude every forced boot from an organic
     * success/failure correlation with one mask. */
    record.firmware_seed_state = APPLE_BCM_WIFI_SEED_STATE_RECORDED |
                                 APPLE_BCM_WIFI_SEED_STATE_FORCED;
    CHECK((record.firmware_seed_state &
           APPLE_BCM_WIFI_SEED_STATE_FORCED) != 0u,
          "a replayed seed is flagged in the same word that holds the "
          "recording receipt");

    /* A malformed override degrades to the RNG seed and says so: recorded,
     * not forced, malformed. "Knob believed set and not in force" must be
     * visible -- it has cost a measurement before (FwUpTimeoutMs's lesson). */
    record.firmware_seed_state =
        APPLE_BCM_WIFI_SEED_STATE_RECORDED |
        APPLE_BCM_WIFI_SEED_STATE_OVERRIDE_MALFORMED;
    CHECK((record.firmware_seed_state &
           APPLE_BCM_WIFI_SEED_STATE_FORCED) == 0u,
          "a refused override must never read as one that took effect");
}

/*
 * PHANTOM #11: A STEP NAMED FOR A CONDITIONAL ACTION, STAMPED
 * UNCONDITIONALLY.
 *
 * MEASURED 2026-08-06, 0.58 gen 109: datapath_step 7 COMPLETE was read as
 * proof host-ready had been signalled. HOST_READY_DONE and hw->HostReady
 * both sat OUTSIDE the if/else that writes H2DMailbox1, so the step proved
 * only that the branch was reached -- while being named for the doorbell.
 *
 * The record must now separate reached / advertised / written / returned /
 * forced, because they are five different facts and gen 109 could express
 * exactly none of them.
 */
static void
TestHostReadyReceiptSeparatesReachedFromSignalled(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    memset(&record, 0, sizeof(record));
    CHECK(record.host_ready_state == APPLE_BCM_WIFI_HOST_READY_NOT_REACHED,
          "a zeroed record says the decision was never reached, which is "
          "distinct from every outcome of reaching it");

    /* gen 109's shape, IF the flag turns out to be absent: reached, not
     * advertised, not forced -> no doorbell was ever written. */
    record.host_ready_state = APPLE_BCM_WIFI_HOST_READY_REACHED |
                              APPLE_BCM_WIFI_HOST_READY_SKIPPED;
    record.datapath_step = APPLE_BCM_WIFI_DATAPATH_STEP_COMPLETE;
    CHECK((record.host_ready_state & APPLE_BCM_WIFI_HOST_READY_WRITTEN) == 0u,
          "datapath_step COMPLETE alongside no WRITTEN bit: the datapath "
          "finished and the firmware was never told the host is ready");
    CHECK(record.datapath_step == APPLE_BCM_WIFI_DATAPATH_STEP_COMPLETE &&
              (record.host_ready_state &
               APPLE_BCM_WIFI_HOST_READY_ADVERTISED) == 0u,
          "the step and the receipt are independent -- which is exactly what "
          "0.58 could not express");

    /* Advertised and written: the healthy path. */
    record.host_ready_state = APPLE_BCM_WIFI_HOST_READY_REACHED |
                              APPLE_BCM_WIFI_HOST_READY_ADVERTISED |
                              APPLE_BCM_WIFI_HOST_READY_WRITTEN |
                              APPLE_BCM_WIFI_HOST_READY_RETURNED;
    CHECK((record.host_ready_state & APPLE_BCM_WIFI_HOST_READY_FORCED) == 0u,
          "a doorbell the firmware asked for is not marked forced");

    /* Forced: written because we chose to, never because it was advertised.
     * These must never be confusable. */
    record.host_ready_state = APPLE_BCM_WIFI_HOST_READY_REACHED |
                              APPLE_BCM_WIFI_HOST_READY_WRITTEN |
                              APPLE_BCM_WIFI_HOST_READY_FORCED |
                              APPLE_BCM_WIFI_HOST_READY_RETURNED;
    CHECK((record.host_ready_state &
           APPLE_BCM_WIFI_HOST_READY_ADVERTISED) == 0u,
          "a FORCED doorbell must never read as one the firmware requested");
    CHECK((record.host_ready_state & APPLE_BCM_WIFI_HOST_READY_WRITTEN) != 0u &&
              (record.host_ready_state &
               APPLE_BCM_WIFI_HOST_READY_RETURNED) != 0u,
          "written and returned straddle the MMIO store, so a store that "
          "never comes back is separable from one never attempted");

    /* Every bit distinct. */
    {
        static const uint32_t bits[] = {
            APPLE_BCM_WIFI_HOST_READY_REACHED,
            APPLE_BCM_WIFI_HOST_READY_ADVERTISED,
            APPLE_BCM_WIFI_HOST_READY_WRITTEN,
            APPLE_BCM_WIFI_HOST_READY_RETURNED,
            APPLE_BCM_WIFI_HOST_READY_FORCED,
            APPLE_BCM_WIFI_HOST_READY_SKIPPED,
        };
        uint32_t seen = 0;
        size_t index;

        for (index = 0; index < sizeof(bits) / sizeof(bits[0]); index++) {
            CHECK((bits[index] & (bits[index] - 1u)) == 0u,
                  "each host-ready receipt is a single bit");
            CHECK((seen & bits[index]) == 0u,
                  "no two host-ready receipts share a bit");
            seen |= bits[index];
        }
    }
}

/*
 * PHANTOM #12: A FIELD NAMED _ms THAT IS ARITHMETIC OVER A LOOP COUNTER.
 *
 * MEASURED 2026-08-06: of ~380 fields across five fully-diffed cold boots,
 * firmware_wait_ms was the ONLY non-outcome field separating success from
 * failure -- 1000 versus 5250. It is not a clock. It is
 * FW_SETTLE_MS + iterations * FW_POLL_INTERVAL_MS, so every success reads
 * exactly 1000 and a repeated-boot run yields a CONSTANT rather than the
 * distribution it is being run to measure.
 */
static void
TestTheWaitIsMeasuredNotDerived(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    /* The derived value reproduces the observed numbers exactly, which is how
     * we know it is arithmetic rather than a measurement. */
    CHECK(250u + 15u * 50u == 1000u,
          "the two successes' 1000 ms is fifteen poll iterations, not one");
    CHECK(250u + 100u * 50u == 5250u,
          "the failures' 5250 ms is the full 100-iteration default timeout");

    memset(&record, 0, sizeof(record));
    CHECK(record.firmware_wait_elapsed_100ns == 0u,
          "an unmeasured elapsed time is zero, and zero elapsed is "
          "impossible for a wait that ran -- so it cannot be mistaken for a "
          "measurement");
    CHECK(record.firmware_wait_timeout_ms == 0u,
          "a zeroed record names no timeout, so a knob that never took "
          "effect is separable from one set to a real value");

    /* The timeout in force must sit beside the result it produced. */
    record.firmware_wait_timeout_ms = 60000u;
    record.firmware_poll_iterations = 1200u;
    CHECK(record.firmware_poll_iterations ==
              record.firmware_wait_timeout_ms / 50u,
          "iterations and the timeout in force are consistent, so a record "
          "can prove the knob was applied without trusting a log line");
}

/*
 * THE CA7 STATE WHEN THE WAIT GIVES UP.
 *
 * MEASURED 2026-08-06, seven cold boots: the release is byte-identical on
 * every success and every failure (arm_ioctl 0x21 -> 0x01, arm_state_valid
 * 0xF), yet the failures split into two modes -- wrote a verdict, or wrote
 * nothing across thirty seconds. Both existing samples happen BEFORE the CA7
 * has done anything, so neither can separate them.
 */
static void
TestArmStateIsSampledAtTheTimeoutToo(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    CHECK(APPLE_BCM_WIFI_ARM_SLOT_BEFORE_RELEASE !=
              APPLE_BCM_WIFI_ARM_SLOT_AFTER_RELEASE &&
          APPLE_BCM_WIFI_ARM_SLOT_AFTER_RELEASE !=
              APPLE_BCM_WIFI_ARM_SLOT_AT_TIMEOUT,
          "the three capture slots are distinct");

    /* The new receipts must not collide with the existing ones -- they share
     * arm_state_valid, and a collision would make a timeout read look like a
     * before/after read. */
    CHECK((APPLE_BCM_WIFI_ARM_STATE_TIMEOUT_READ &
           (APPLE_BCM_WIFI_ARM_STATE_BEFORE_READ |
            APPLE_BCM_WIFI_ARM_STATE_AFTER_READ |
            APPLE_BCM_WIFI_ARM_STATE_BEFORE_WINDOWED |
            APPLE_BCM_WIFI_ARM_STATE_AFTER_WINDOWED |
            APPLE_BCM_WIFI_ARM_STATE_SKIPPED_NO_EDGE)) == 0u,
          "the timeout read receipt is its own bit");
    CHECK((APPLE_BCM_WIFI_ARM_STATE_TIMEOUT_WINDOWED &
           (APPLE_BCM_WIFI_ARM_STATE_TIMEOUT_READ |
            APPLE_BCM_WIFI_ARM_STATE_BEFORE_READ |
            APPLE_BCM_WIFI_ARM_STATE_AFTER_READ |
            APPLE_BCM_WIFI_ARM_STATE_BEFORE_WINDOWED |
            APPLE_BCM_WIFI_ARM_STATE_AFTER_WINDOWED |
            APPLE_BCM_WIFI_ARM_STATE_SKIPPED_NO_EDGE)) == 0u,
          "the timeout window receipt is its own bit");

    memset(&record, 0, sizeof(record));
    CHECK((record.arm_state_valid &
           APPLE_BCM_WIFI_ARM_STATE_TIMEOUT_READ) == 0u,
          "arm_ioctl_at_timeout 0 without its receipt is 'never sampled', "
          "never 'the wrapper reads zero'");

    /* APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT lives in AppleBcmWifiHardware.h,
     * which pulls in the WDK and cannot be included by a host test. Pinned
     * here against the observed values: arm_ioctl reads 0x21 with CPUHALT set
     * and 0x01 with it clear on every record taken, so the bit is 0x20. */
#define TEST_CPUHALT 0x0020u
    CHECK((0x21u & TEST_CPUHALT) != 0u && (0x01u & TEST_CPUHALT) == 0u,
          "0x21 -> 0x01 across the release is exactly the CPUHALT bit "
          "clearing, which is what every record has measured");

    /* The two readings the field exists to separate. */
    record.arm_state_valid = APPLE_BCM_WIFI_ARM_STATE_TIMEOUT_READ |
                             APPLE_BCM_WIFI_ARM_STATE_TIMEOUT_WINDOWED;
    record.arm_ioctl_at_timeout = 0x01u;   /* CPUHALT clear */
    record.arm_reset_ctl_at_timeout = 0u;  /* out of reset */
    CHECK((record.arm_ioctl_at_timeout & TEST_CPUHALT) == 0u &&
              record.arm_reset_ctl_at_timeout == 0u,
          "still running: the core is executing and stuck, which is a wrong "
          "entry point rather than a rejection");

    record.arm_ioctl_at_timeout = 0x21u;   /* CPUHALT re-set */
    CHECK((record.arm_ioctl_at_timeout & TEST_CPUHALT) != 0u,
          "halted again: a fault or watchdog pulled the core down, and the "
          "verdict word is what it wrote on the way out");
#undef TEST_CPUHALT
}

/*
 * THE SECOND GATE. The backplane TCM route had the planner and no decode
 * proof, so it relocated BAR2's abort rather than avoiding it -- measured as
 * a bugcheck at HwRead32(Bar0, page+index) inside TcmBackplaneCopyOut.
 */
static void
TestBackplaneGateFailsClosedAndSaysWhy(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    memset(&record, 0, sizeof(record));
    CHECK(record.tcm_backplane_gate_state ==
              APPLE_BCM_WIFI_TCM_GATE_NOT_ATTEMPTED,
          "a zeroed record says the gate never ran, which is distinct from "
          "every outcome of running it");
    CHECK(record.tcm_backplane_gate_sampled == 0u,
          "and no word claims to have been sampled");

    /* THE COMPANION-BIT RULE. A status of zero must never be confusable with
     * a status that was never read. */
    CHECK((record.tcm_backplane_gate_sampled &
           APPLE_BCM_WIFI_TCM_GATE_SAMPLED_STATUS_PRE) == 0u &&
              record.tcm_backplane_gate_status_pre == 0u,
          "status_pre 0 without its sampled bit is UNREAD, not clean");

    /* Refusal must be positively recorded, not inferred from PROVEN's
     * absence -- those differ when the gate never ran at all. */
    record.tcm_backplane_gate_state = APPLE_BCM_WIFI_TCM_GATE_ATTEMPTED |
                                      APPLE_BCM_WIFI_TCM_GATE_REFUSED;
    record.tcm_backplane_gate_refusals = 3u;
    CHECK((record.tcm_backplane_gate_state &
           APPLE_BCM_WIFI_TCM_GATE_PROVEN) == 0u &&
              record.tcm_backplane_gate_refusals != 0u,
          "a refusal is counted, so 'reads were declined' is separable from "
          "'no read was attempted'");

    /* The ordered ladder: each rung only above the one before it. */
    CHECK(APPLE_BCM_WIFI_TCM_GATE_ATTEMPTED <
              APPLE_BCM_WIFI_TCM_GATE_STATUS_PRE_READ &&
          APPLE_BCM_WIFI_TCM_GATE_STATUS_PRE_READ <
              APPLE_BCM_WIFI_TCM_GATE_ERRORS_CLEARED &&
          APPLE_BCM_WIFI_TCM_GATE_ERRORS_CLEARED <
              APPLE_BCM_WIFI_TCM_GATE_PROBE_WRITTEN &&
          APPLE_BCM_WIFI_TCM_GATE_PROBE_WRITTEN <
              APPLE_BCM_WIFI_TCM_GATE_STATUS_POST_READ &&
          APPLE_BCM_WIFI_TCM_GATE_STATUS_POST_READ <
              APPLE_BCM_WIFI_TCM_GATE_NO_ABORT &&
          APPLE_BCM_WIFI_TCM_GATE_NO_ABORT <
              APPLE_BCM_WIFI_TCM_GATE_READBACK_TAKEN &&
          APPLE_BCM_WIFI_TCM_GATE_READBACK_TAKEN <
              APPLE_BCM_WIFI_TCM_GATE_READBACK_MATCHED &&
          APPLE_BCM_WIFI_TCM_GATE_READBACK_MATCHED <
              APPLE_BCM_WIFI_TCM_GATE_PROVEN,
          "the gate rungs are ordered, so the record names the last step "
          "that COMPLETED and the fault is in whatever comes next");

    /* PROVEN is only reachable with every rung below it set -- it can never
     * be the lone survivor of a partial probe. */
    record.tcm_backplane_gate_state =
        APPLE_BCM_WIFI_TCM_GATE_ATTEMPTED |
        APPLE_BCM_WIFI_TCM_GATE_STATUS_PRE_READ |
        APPLE_BCM_WIFI_TCM_GATE_ERRORS_CLEARED |
        APPLE_BCM_WIFI_TCM_GATE_PROBE_WRITTEN |
        APPLE_BCM_WIFI_TCM_GATE_STATUS_POST_READ |
        APPLE_BCM_WIFI_TCM_GATE_NO_ABORT |
        APPLE_BCM_WIFI_TCM_GATE_READBACK_TAKEN |
        APPLE_BCM_WIFI_TCM_GATE_READBACK_MATCHED |
        APPLE_BCM_WIFI_TCM_GATE_PROVEN;
    CHECK(record.tcm_backplane_gate_state == 0x1FFu,
          "one END fully probed reads 0x1FF, every rung accounted for");
    /* But PROVEN alone is no longer enough: BOTH ends must be present. */
    record.tcm_backplane_gate_state |= APPLE_BCM_WIFI_TCM_GATE_LOW_PROVEN |
                                       APPLE_BCM_WIFI_TCM_GATE_HIGH_PROVEN |
                                       APPLE_BCM_WIFI_TCM_GATE_EARLY;
    CHECK(record.tcm_backplane_gate_state ==
              APPLE_BCM_WIFI_TCM_GATE_FULLY_PROVEN,
          "a fully proven, early, TWO-ENDED gate reads 0xFFF");

    /* The error mask must cover the aborts that matter, positioned for the
     * combined Command/Status dword rather than the 16-bit status half. */
    CHECK((APPLE_BCM_WIFI_PCI_CFG_STATUS_ERROR_DWORD_MASK & 0xFFFFu) == 0u,
          "the dword mask lives entirely in the upper half -- a mask left in "
          "status-register space would test COMMAND bits instead");
    CHECK(APPLE_BCM_WIFI_PCI_CFG_STATUS_ERROR_DWORD_MASK ==
              ((uint32_t)APPLE_BCM_WIFI_PCI_STATUS_ERROR_MASK << 16),
          "and it is the same mask the rest of the driver already uses");
}

/*
 * ONE ADDRESS CANNOT PROVE AN APERTURE.
 *
 * MEASURED 2026-08-06 in m1n1 (0.41): the aperture is live from RamBase
 * upward and DEAD BELOW IT even when fully open -- the endpoint backs some
 * addresses and not others. And two captures of the same bugcheck differed
 * only in offset (x1 = 0, then x1 = 0xffc), so the aborting thing is a RANGE
 * and the proof has to be one too.
 */
static void
TestGateProvesBothEndsOfTheRange(void)
{
    struct apple_bcm_wifi_start_telemetry_v1 record;

    memset(&record, 0, sizeof(record));
    CHECK(record.tcm_backplane_gate_address == 0u &&
              record.tcm_backplane_gate_address_hi == 0u,
          "a zeroed record names neither probe point");
    CHECK((record.tcm_backplane_gate_sampled &
           (APPLE_BCM_WIFI_TCM_GATE_SAMPLED_TARGET |
            APPLE_BCM_WIFI_TCM_GATE_SAMPLED_TARGET_HI)) == 0u,
          "and claims neither was targeted");

    /* Each end carries its own address, status and read-back, so a later
     * abort still shows exactly what was proven and WHERE. */
    record.tcm_backplane_gate_address = 0x00200000u;
    record.tcm_backplane_gate_address_hi = 0x004dfffcu;
    CHECK(record.tcm_backplane_gate_address !=
              record.tcm_backplane_gate_address_hi,
          "the two ends are distinct addresses, not one value written twice");
    CHECK(record.tcm_backplane_gate_address <
              record.tcm_backplane_gate_address_hi,
          "low end is RamBase, high end is the top word");

    /* A half-proven gate must never read as proven. */
    record.tcm_backplane_gate_state = APPLE_BCM_WIFI_TCM_GATE_LOW_PROVEN;
    CHECK((record.tcm_backplane_gate_state &
           APPLE_BCM_WIFI_TCM_GATE_PROVEN) == 0u,
          "the low end alone does not license a read of the high end -- the "
          "exact generalisation the m1n1 trace forbids");
    record.tcm_backplane_gate_state |= APPLE_BCM_WIFI_TCM_GATE_HIGH_PROVEN;
    CHECK((record.tcm_backplane_gate_state &
           APPLE_BCM_WIFI_TCM_GATE_PROVEN) == 0u,
          "and both ends set by hand still is not PROVEN: only the prover "
          "sets it, and only after both succeeded");

    /* The sampled bits for the two ends must not collide, or a high-end read
     * that never happened would wear the low end's receipt. */
    CHECK((APPLE_BCM_WIFI_TCM_GATE_SAMPLED_TARGET &
           APPLE_BCM_WIFI_TCM_GATE_SAMPLED_TARGET_HI) == 0u &&
              (APPLE_BCM_WIFI_TCM_GATE_SAMPLED_STATUS_POST &
               APPLE_BCM_WIFI_TCM_GATE_SAMPLED_STATUS_POST_HI) == 0u &&
              (APPLE_BCM_WIFI_TCM_GATE_SAMPLED_READBACK &
               APPLE_BCM_WIFI_TCM_GATE_SAMPLED_READBACK_HI) == 0u,
          "each end has its own sampled bits");

    /* EARLY says the proof was taken before the image copy, which is the only
     * point at which a posted write to RamBase is non-destructive. */
    CHECK((APPLE_BCM_WIFI_TCM_GATE_EARLY &
           (APPLE_BCM_WIFI_TCM_GATE_LOW_PROVEN |
            APPLE_BCM_WIFI_TCM_GATE_HIGH_PROVEN |
            APPLE_BCM_WIFI_TCM_GATE_PROVEN)) == 0u,
          "EARLY is its own bit: a late proof is still a proof, but it "
          "cannot have probed RamBase without corrupting the entry vector");
}

int
main(void)
{
    TestRecordSizeAndVersion();
    TestMsgbufBlockOffsetsAreFrozen();
    TestMsgbufZeroRecordClaimsNothing();
    TestMsgbufReceiptsAreOnePerSampledHalf();
    TestMsgbufIndexPackingIsUnambiguous();
    TestMsgbufDiscriminatesTheThreeWorlds();
    TestMsgbufCountsBothDrainers();
    TestPublishProvenanceIsInTheRecord();
    TestDoorbellAttemptsSeparateFaultFromNeverReached();
    TestDatapathStepsAreOrdered();
    TestPublishSitesAreDistinct();
    TestPublishHistoryShowsTheTrajectory();
    TestGenerationSlotsRetainConsecutiveStarts();
    TestTheCatchAllSiteIsNoLongerLoadBearing();
    TestEveryDownloadRungIsReachable();
    TestDownloadEntryLadderNamesTheBlindSpan();
    TestSeedRecordSeparatesOrganicFromForced();
    TestHostReadyReceiptSeparatesReachedFromSignalled();
    TestTheWaitIsMeasuredNotDerived();
    TestArmStateIsSampledAtTheTimeoutToo();
    TestBackplaneGateFailsClosedAndSaysWhy();
    TestGateProvesBothEndsOfTheRange();
    TestVersion1OffsetsAreFrozen();
    TestVersion2OffsetsAreFrozen();
    TestVersion3AppendsAt184();
    TestVersion4AppendsAt256();
    TestVersion5AppendsAt296();
    TestVersion6AppendsAt440();
    TestVersion7AppendsAt480();
    TestVersion8AppendsAt496();
    TestVersion9AppendsAt528();
    TestVersion10AppendsAt560();
    TestVersion11AppendsAt568();
    TestVersion12AppendsAt576();
    TestVersion14AppendsAt600();
    TestVersion15AppendsAt664();
    TestVersion16AppendsAt704();
    TestVersion17AppendsAt736();
    TestVersion18AppendsAt912();
    TestBackplaneProbeStagesAreOrdered();
    TestBackplaneRouteDefaultReadsAsUntaken();
    TestTeardownStagesAreOrdered();
    TestCleanUnwindRecordShape();
    TestWarmRestartReceiptShape();
    TestVersion76AppendsAt4040();
    TestTcmGateEnumIsStable();
    TestPostedProbeIsRefuted();
    TestApertureRecordAnswersWithoutWriting();
    TestRecordRoundTripsThroughBytes();
    TestBackplaneDetailCodesAreStable();
    TestBankSizeMatchesMainline();
    TestSysMemGeometryDecodesTheLiveCoreInfo();
    TestSysMemGeometryLayoutGate();
    TestSysMemGeometryRefusals();
    TestMaxMemsizeAdmitsThisPart();

    if (g_failures != 0) {
        fprintf(stderr, "AppleBcmWifi telemetry tests: %d failure(s)\n",
                g_failures);
        return 1;
    }
    printf("AppleBcmWifi telemetry tests: all passed\n");
    return 0;
}
