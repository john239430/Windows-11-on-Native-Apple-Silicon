/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiCore.h"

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

static uint32_t
ReadLe32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

/* AppleBcmWifiWdi.h is a Windows header, so the WDI layer's op-array bound is
 * restated here rather than included. If the two ever diverge the connect
 * builder's own MaxOps check is what refuses, and these tests would show it
 * as a zero return rather than a buffer overrun. */
#define TEST_CONNECT_MAX_OPS 8u

static uint16_t
ReadLe16(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}

static void
TestOpenSequence(void)
{
    static const uint8_t ssid[] = "TestNet";
    struct apple_bcm_wifi_iovar_op ops[8];
    size_t n = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid) - 1, NULL, 0, APPLE_BCM_WIFI_SECURITY_OPEN, NULL,
        0, ops, 8);

    CHECK(n == 6,
          "open-network sequence is wpaie-clear,infra,auth,wsec,wpa_auth,"
          "join (6 ops)");
    CHECK(ops[0].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[0].payload, "wpaie") == 0 &&
              ops[0].payload_length == 6,
          "op0 clears wpaie -- name + NUL and nothing else, the empty form "
          "brcmf_cfg80211_connect issues when there is no security IE "
          "(cfg80211.c:2217 with ie == NULL)");
    CHECK(ops[1].command == APPLE_BCM_WIFI_C_SET_INFRA &&
              ReadLe32(ops[1].payload) == 1,
          "op1 SET_INFRA=1");
    CHECK(ops[2].command == APPLE_BCM_WIFI_C_SET_AUTH &&
              ReadLe32(ops[2].payload) == 0,
          "op2 SET_AUTH=0 (open-system; WPA2's real authentication is the "
          "4-way handshake)");
    CHECK(ops[3].command == APPLE_BCM_WIFI_C_SET_WSEC &&
              ReadLe32(ops[3].payload) == 0,
          "op3 SET_WSEC=0 for an open network");
    CHECK(ops[4].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[4].payload, "wpa_auth") == 0 &&
              ReadLe32(ops[4].payload + strlen("wpa_auth") + 1) ==
                  APPLE_BCM_WIFI_WPA_AUTH_DISABLED,
          "op4 wpa_auth iovar disabled for an open network");
    CHECK(ops[5].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[5].payload, "join") == 0,
          "op5 is the join iovar");
}

static void
TestWpa2PskSequence(void)
{
    static const uint8_t ssid[] = "HomeNetwork";
    static const uint8_t psk[] = "correcthorsebatterystaple";
    static const uint8_t bssid[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    struct apple_bcm_wifi_iovar_op ops[8];
    size_t n = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid) - 1, bssid, 1, APPLE_BCM_WIFI_SECURITY_WPA2_PSK,
        psk, sizeof(psk) - 1, ops, 8);

    CHECK(n == 8,
          "wpa2-psk sequence is wpaie-clear,infra,auth,wsec,wpa_auth,"
          "sup_wpa,pmk,join (8 ops)");
    CHECK(ops[3].command == APPLE_BCM_WIFI_C_SET_WSEC &&
              ReadLe32(ops[3].payload) == APPLE_BCM_WIFI_WSEC_AES_ENABLED,
          "op3 SET_WSEC enables AES for WPA2-PSK");
    CHECK(ops[4].command == APPLE_BCM_WIFI_C_SET_VAR &&
              ReadLe32(ops[4].payload + strlen("wpa_auth") + 1) ==
                  APPLE_BCM_WIFI_WPA2_AUTH_PSK,
          "op4 wpa_auth iovar set to WPA2_AUTH_PSK");
    CHECK(ops[5].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[5].payload, "sup_wpa") == 0,
          "op5 is the sup_wpa iovar (firmware supplicant offload)");
    /*
     * THE 262-BYTE PMK STRUCT (corrected 0.73.0.0, audit W4-2).
     * brcmf_wsec_pmk_le is __le16 key_len + __le16 flags + u8 key[256] +
     * __le16 opt_len (fwil_types.h:795-801) and brcmf_set_wsec always sends
     * sizeof(pmk) == 262 (cfg80211.c:1376-1377). 132 was the pre-Asahi
     * mainline struct; firmware reading 262 bytes off a 132-byte payload
     * took flags and half the key from whatever followed.
     */
    CHECK(ops[6].command == APPLE_BCM_WIFI_C_SET_WSEC_PMK &&
              ops[6].payload_length == APPLE_BCM_WIFI_WSEC_PMK_LE_SIZE,
          "op6 is the direct SET_WSEC_PMK command with the 262-byte "
          "brcmf_wsec_pmk_le layout, not the old 132");
    {
        uint16_t keyLen = ReadLe16(ops[6].payload + 0);
        uint16_t flags = ReadLe16(ops[6].payload + 2);
        uint16_t optLen = ReadLe16(ops[6].payload + 260);

        CHECK(keyLen == sizeof(psk) - 1, "PMK key_len matches the PSK length");
        CHECK(flags == 0,
              "PMK flags are 0 -- raw key material, not a passphrase "
              "(brcmf_set_pmk, cfg80211.c:1387-1390)");
        CHECK(memcmp(ops[6].payload + 4, psk, sizeof(psk) - 1) == 0,
              "PMK key bytes match the supplied PSK at +4");
        CHECK(optLen == 0, "opt_len at +260 is zero -- no optional TLVs");
    }
    CHECK(ops[7].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[7].payload, "join") == 0,
          "op7 is the join iovar");
    {
        size_t joinNameLen = strlen("join") + 1;
        const uint8_t *body = ops[7].payload + joinNameLen;
        uint32_t ssidLen = ReadLe32(body);
        CHECK(ssidLen == sizeof(ssid) - 1, "join SSID length encoded");
        CHECK(memcmp(body + 4, ssid, sizeof(ssid) - 1) == 0,
              "join SSID bytes encoded");
        /* CORRECTED 0.32.0.0. This assertion used to read
         *     body + 4 + 32 + 1 + 16   == 53
         * which is the offset the OLD, DEFECTIVE builder wrote the BSSID to:
         * it omitted brcmf_join_scan_params_le's 3-byte PAD. The test agreed
         * with the code and both were wrong together, which is precisely how
         * a positional-layout bug survives a test suite. The correct offset
         * is 36 (ssid_le) + 20 (scan_le) == 56, and TestExtendedJoinLayout()
         * now pins every field rather than just this one. */
        CHECK(memcmp(body + 56, bssid, 6) == 0,
              "join BSSID bytes encoded at the assoc_params offset (56)");
    }
}

/*
 * ==========================================================================
 * SAE, THE WCC (APPLE) WAY (corrected 0.73.0.0, audit W4-2).
 * ==========================================================================
 *
 * The pre-0.73 sequence sent the "sae_password" iovar with auth=0 and no
 * sup_wpa. "sae_password" is the CYW vendor delivery (cyw/core.c); Apple
 * firmware is WCC, whose delivery is BRCMF_C_SET_WSEC_PMK with
 * flags=BRCMF_WSEC_PASSPHRASE (wcc/core.c:16-21) -- plus auth=3
 * (cfg80211.c:1641-1644) and sup_wpa=1 (cfg80211.c:2284-2289), without
 * which the firmware supplicant that is supposed to run the SAE exchange
 * is never armed.
 */
static void
TestWpa3SaeSequenceWcc(void)
{
    static const uint8_t ssid[] = "SecureNet";
    static const uint8_t psk[] = "a-strong-sae-password";
    struct apple_bcm_wifi_iovar_op ops[8];
    size_t n = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid) - 1, NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA3_SAE,
        psk, sizeof(psk) - 1, ops, 8);

    CHECK(n == 8,
          "wpa3-sae/wcc sequence is infra,auth,wsec,wpa_auth,sup_wpa,"
          "wpaie-clear,pmk,join (8 ops)");
    CHECK(ops[0].command == APPLE_BCM_WIFI_C_SET_INFRA,
          "op0 SET_INFRA (no early wpaie op for IE-less SAE -- the SAE "
          "branch's own clear already says it)");
    CHECK(ops[1].command == APPLE_BCM_WIFI_C_SET_AUTH &&
              ReadLe32(ops[1].payload) == APPLE_BCM_WIFI_AUTH_SAE,
          "op1 SET_AUTH=3 -- SAE is a real 802.11 authentication algorithm "
          "(cfg80211.c:1641-1644); 0 here made the AP refuse before the "
          "commit exchange");
    CHECK(ops[2].command == APPLE_BCM_WIFI_C_SET_WSEC &&
              ReadLe32(ops[2].payload) == APPLE_BCM_WIFI_WSEC_AES_ENABLED,
          "op2 SET_WSEC=AES");
    CHECK(ops[3].command == APPLE_BCM_WIFI_C_SET_VAR &&
              ReadLe32(ops[3].payload + strlen("wpa_auth") + 1) ==
                  APPLE_BCM_WIFI_WPA3_AUTH_SAE_PSK,
          "op3 wpa_auth iovar set to WPA3_AUTH_SAE_PSK");
    CHECK(ops[4].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[4].payload, "sup_wpa") == 0 &&
              ReadLe32(ops[4].payload + 8) == 1u,
          "op4 sup_wpa=1 -- the FIRMWARE supplicant runs the SAE exchange");
    CHECK(ops[5].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[5].payload, "wpaie") == 0 &&
              ops[5].payload_length == 6,
          "op5 clears wpaie before the password (cfg80211.c:2302: 'clean up "
          "user-space RSNE')");
    CHECK(ops[6].command == APPLE_BCM_WIFI_C_SET_WSEC_PMK &&
              ops[6].payload_length == APPLE_BCM_WIFI_WSEC_PMK_LE_SIZE,
          "op6 delivers the password as SET_WSEC_PMK -- the wcc vendor "
          "path, NOT the sae_password iovar");
    CHECK(ReadLe16(ops[6].payload + 0) == sizeof(psk) - 1,
          "SAE key_len is the password length in octets");
    CHECK(ReadLe16(ops[6].payload + 2) == APPLE_BCM_WIFI_WSEC_PASSPHRASE,
          "SAE flags = BRCMF_WSEC_PASSPHRASE (wcc/core.c:19-20)");
    CHECK(memcmp(ops[6].payload + 4, psk, sizeof(psk) - 1) == 0,
          "SAE password bytes at +4");
    CHECK(ops[7].command == APPLE_BCM_WIFI_C_SET_VAR &&
              strcmp((const char *)ops[7].payload, "join") == 0,
          "op7 is the join iovar");
}

/* The cyw delivery survives BEHIND THE VENDOR SELECTOR only: same sequence,
 * but the password rides the "sae_password" iovar as the 258-byte
 * brcmf_wsec_sae_pwd_le (fwil_types.h:809-812, cyw/core.c:27-51). */
static void
TestWpa3SaeSequenceCyw(void)
{
    static const uint8_t ssid[] = "SecureNet";
    static const uint8_t psk[] = "a-strong-sae-password";
    struct apple_bcm_wifi_connect_options options;
    struct apple_bcm_wifi_iovar_op ops[APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS];
    size_t n;
    size_t i;
    int sawSaePassword = 0;

    memset(&options, 0, sizeof(options));
    options.vendor = (uint8_t)APPLE_BCM_WIFI_FW_VENDOR_CYW;
    n = AppleBcmWifiBuildConnectSequenceEx(
        ssid, sizeof(ssid) - 1, NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA3_SAE,
        psk, sizeof(psk) - 1, &options, ops,
        APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
    CHECK(n == 8, "the cyw SAE sequence builds with the same op count");

    for (i = 0; i < n; i++) {
        CHECK(ops[i].command != APPLE_BCM_WIFI_C_SET_WSEC_PMK,
              "cyw never sends the password through SET_WSEC_PMK");
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
            strcmp((const char *)ops[i].payload, "sae_password") == 0) {
            sawSaePassword = 1;
            CHECK(ops[i].payload_length ==
                      strlen("sae_password") + 1 +
                          APPLE_BCM_WIFI_SAE_PWD_LE_SIZE,
                  "sae_password carries the 258-byte brcmf_wsec_sae_pwd_le "
                  "(key[256]), not the old 130-byte key[128] shape");
            CHECK(ReadLe16(ops[i].payload + strlen("sae_password") + 1) ==
                      sizeof(psk) - 1,
                  "sae_password key_len is the password length");
        }
    }
    CHECK(sawSaePassword == 1, "the cyw path does send sae_password");
}

static void
TestRejectsOverlongInputs(void)
{
    uint8_t bigSsid[64];
    uint8_t bigPsk[300];
    struct apple_bcm_wifi_iovar_op ops[8];

    memset(bigSsid, 'a', sizeof(bigSsid));
    memset(bigPsk, 'b', sizeof(bigPsk));

    CHECK(AppleBcmWifiBuildConnectSequence(bigSsid, sizeof(bigSsid), NULL, 0,
                                           APPLE_BCM_WIFI_SECURITY_OPEN, NULL,
                                           0, ops, 8) == 0,
          "an over-length SSID is rejected");
    CHECK(AppleBcmWifiBuildConnectSequence(
              bigSsid, 4, NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA2_PSK, bigPsk,
              128, ops, 8) == 0,
          "a PSK past the 64-byte PSK bound is rejected");
    CHECK(AppleBcmWifiBuildConnectSequence(
              bigSsid, 4, NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA3_SAE, bigPsk,
              257, ops, 8) == 0,
          "an SAE password past the 256-byte struct bound is rejected");
    CHECK(AppleBcmWifiBuildConnectSequence(
              bigSsid, 4, NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA3_SAE, bigPsk,
              256, ops, 8) != 0,
          "a 256-byte SAE password fills the struct exactly and is accepted");
    CHECK(AppleBcmWifiBuildConnectSequence(bigSsid, 4, NULL, 0,
                                           APPLE_BCM_WIFI_SECURITY_OPEN, NULL,
                                           0, ops, 4) == 0,
          "too-small an Ops array is rejected");
}

static void
TestDisconnectOp(void)
{
    static const uint8_t bssid[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    struct apple_bcm_wifi_iovar_op op;

    /*
     * RESTORED 0.73.0.0 (audit W4-6): DISASSOC carries brcmf_scb_val_le
     * { __le32 val = reason; u8 ea[6] = peer; } -- 12 bytes with the tail
     * pad, sizeof(scbval) exactly as cfg80211.c:2386-2390 sends it. The
     * empty-payload form named neither the peer nor the reason.
     */
    memset(&op, 0xa5, sizeof(op));
    AppleBcmWifiBuildDisconnectOpEx(&op, bssid, 15u /* 4WAY_TIMEOUT */);
    CHECK(op.command == APPLE_BCM_WIFI_C_DISASSOC,
          "disconnect uses the direct DISASSOC command");
    CHECK(op.payload_length == APPLE_BCM_WIFI_SCB_VAL_LE_SIZE,
          "disconnect carries the 12-byte brcmf_scb_val_le");
    CHECK(ReadLe32(op.payload + 0) == 15u,
          "scb_val.val at +0 is the reason code, little-endian");
    CHECK(memcmp(op.payload + 4, bssid, 6) == 0,
          "scb_val.ea at +4 is the peer BSSID");
    CHECK(op.payload[10] == 0 && op.payload[11] == 0,
          "the two alignment-pad bytes are zero, not stack garbage");

    /* The legacy no-argument form: reason DEAUTH_LEAVING (3), zero ea. */
    memset(&op, 0xa5, sizeof(op));
    AppleBcmWifiBuildDisconnectOp(&op);
    CHECK(op.command == APPLE_BCM_WIFI_C_DISASSOC &&
              op.payload_length == APPLE_BCM_WIFI_SCB_VAL_LE_SIZE,
          "the legacy form sends the same 12-byte struct");
    CHECK(ReadLe32(op.payload + 0) == APPLE_BCM_WIFI_REASON_DEAUTH_LEAVING,
          "the legacy form's reason is DEAUTH_LEAVING (3)");
    {
        int i;
        int allZero = 1;

        for (i = 0; i < 6; i++)
            if (op.payload[4 + i] != 0)
                allZero = 0;
        CHECK(allZero == 1, "the legacy form's ea is all-zero");
    }
}

static void
FillEventHeader(uint8_t *buffer, uint32_t eventCode, uint32_t status)
{
    memset(buffer, 0, 80);
    buffer[12] = 0x88;
    buffer[13] = 0x6c; /* eth.h_proto == ETH_P_LINK_CTL, big-endian */
    buffer[19] = 0x00;
    buffer[20] = 0x10;
    buffer[21] = 0x18; /* Broadcom OUI */
    buffer[22] = 0x00;
    buffer[23] = 0x01; /* usr_subtype == BCMILCP_BCM_SUBTYPE_EVENT */
    buffer[28] = (uint8_t)(eventCode >> 24);
    buffer[29] = (uint8_t)(eventCode >> 16);
    buffer[30] = (uint8_t)(eventCode >> 8);
    buffer[31] = (uint8_t)(eventCode);
    buffer[32] = (uint8_t)(status >> 24);
    buffer[33] = (uint8_t)(status >> 16);
    buffer[34] = (uint8_t)(status >> 8);
    buffer[35] = (uint8_t)(status);
}

static void
TestEventParseLink(void)
{
    uint8_t buffer[80];
    struct apple_bcm_wifi_event event;

    FillEventHeader(buffer, APPLE_BCM_WIFI_EVENT_LINK,
                    APPLE_BCM_WIFI_E_STATUS_SUCCESS);
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 1,
          "a well-formed LINK event parses");
    CHECK(event.event_code == APPLE_BCM_WIFI_EVENT_LINK,
          "event code decodes to LINK");
    CHECK(event.status == APPLE_BCM_WIFI_E_STATUS_SUCCESS,
          "event status decodes to SUCCESS");
}

static void
TestEventRejectsWrongOui(void)
{
    uint8_t buffer[80];
    struct apple_bcm_wifi_event event;

    FillEventHeader(buffer, APPLE_BCM_WIFI_EVENT_LINK, 0);
    buffer[19] = 0x01; /* corrupt the OUI */
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 0,
          "a non-Broadcom OUI is rejected");
}

static void
TestEventRejectsWrongEtherType(void)
{
    uint8_t buffer[80];
    struct apple_bcm_wifi_event event;

    /*
     * ADDED 0.73.0.0 (audit W4-6). The reference refuses any frame whose
     * protocol is not ETH_P_LINK_CTL (0x886C) before it looks at the OUI
     * (brcmf_fweh_process_skb, fweh.h:373-375); until now this driver would
     * have parsed an IPv4 frame as an event if bytes 19..21 of its payload
     * happened to spell 00:10:18.
     */
    FillEventHeader(buffer, APPLE_BCM_WIFI_EVENT_LINK, 0);
    buffer[12] = 0x08;
    buffer[13] = 0x00; /* ETH_P_IP */
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 0,
          "a frame whose EtherType is not 0x886C is rejected even with a "
          "valid-looking OUI and subtype");
}

static void
TestEventRejectsTruncated(void)
{
    uint8_t buffer[40];
    struct apple_bcm_wifi_event event;

    memset(buffer, 0, sizeof(buffer));
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 0,
          "a buffer shorter than the fixed 72-byte header is rejected");
}

static void
TestEventRejectsOversizedDatalen(void)
{
    uint8_t buffer[80];
    struct apple_bcm_wifi_event event;

    FillEventHeader(buffer, APPLE_BCM_WIFI_EVENT_LINK, 0);
    /* datalen field says more data follows than the buffer actually has. */
    buffer[47] = 0xff;
    CHECK(AppleBcmWifiParseEvent(buffer, sizeof(buffer), &event) == 0,
          "a datalen exceeding the buffer is rejected");
}

/*
 * ==========================================================================
 * WPA2-PSK WITH THE HOST SUPPLICANT (0.32.0.0).
 * ==========================================================================
 *
 * Two properties are being pinned, and the second matters more than the
 * first: (a) the connect sequence tells firmware the cipher and AKM, and
 * (b) it NEVER hands over key material. A regression that reintroduced the
 * PMK would still associate on a test network and would silently defeat the
 * whole reason the host-supplicant model was chosen.
 */
static void
TestHostSupplicantConnectSequence(void)
{
    static const uint8_t ssid[] = { 'H', 'o', 'm', 'e' };
    static const uint8_t bssid[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    static const uint8_t psk[8] = { 'p','a','s','s','w','o','r','d' };
    struct apple_bcm_wifi_iovar_op ops[TEST_CONNECT_MAX_OPS];
    size_t count;
    size_t i;
    int saw_sup_wpa_zero = 0;

    memset(ops, 0, sizeof(ops));
    count = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid), bssid, 1,
        APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST, NULL, 0, ops,
        TEST_CONNECT_MAX_OPS);
    CHECK(count != 0, "the host-supplicant connect sequence builds");

    for (i = 0; i < count; i++) {
        /* (b) THE PROPERTY THAT MATTERS. BRCMF_C_SET_WSEC_PMK is the only way
         * a passphrase reaches this chip, and it must not appear. */
        CHECK(ops[i].command != APPLE_BCM_WIFI_C_SET_WSEC_PMK,
              "no SET_WSEC_PMK op is emitted on the host-supplicant path");
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
            memcmp(ops[i].payload, "sup_wpa", 8) == 0) {
            CHECK(ops[i].payload_length == 12u,
                  "sup_wpa carries a 4-byte value");
            CHECK(ReadLe32(&ops[i].payload[8]) == 0u,
                  "sup_wpa is written as 0, disabling the firmware "
                  "supplicant explicitly rather than by omission");
            saw_sup_wpa_zero = 1;
        }
    }
    CHECK(saw_sup_wpa_zero == 1,
          "sup_wpa=0 is present exactly because firmware state outlives one "
          "association");

    /* (a) the cipher and AKM still reach firmware. */
    {
        int saw_wsec = 0;
        int saw_wpa_auth = 0;

        for (i = 0; i < count; i++) {
            if (ops[i].command == APPLE_BCM_WIFI_C_SET_WSEC) {
                CHECK(ReadLe32(&ops[i].payload[0]) ==
                          APPLE_BCM_WIFI_WSEC_AES_ENABLED,
                      "wsec selects AES/CCMP");
                saw_wsec = 1;
            }
            if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
                memcmp(ops[i].payload, "wpa_auth", 9) == 0) {
                CHECK(ReadLe32(&ops[i].payload[9]) ==
                          APPLE_BCM_WIFI_WPA2_AUTH_PSK,
                      "wpa_auth selects WPA2-PSK");
                saw_wpa_auth = 1;
            }
        }
        CHECK(saw_wsec && saw_wpa_auth,
              "both the cipher and the AKM are programmed");
    }

    /* Handing this builder a passphrase is a caller bug and is refused, not
     * ignored: a PSK here would mean the WDI layer extracted key material
     * from a request that structurally cannot carry any. */
    CHECK(AppleBcmWifiBuildConnectSequence(
              ssid, sizeof(ssid), bssid, 1,
              APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST, psk, sizeof(psk), ops,
              TEST_CONNECT_MAX_OPS) == 0,
          "supplying a PSK on the host-supplicant path is refused");

    /* The offloaded path is unchanged and still emits the PMK, so the two
     * models stay distinguishable rather than one quietly becoming the
     * other. */
    memset(ops, 0, sizeof(ops));
    count = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid), bssid, 1, APPLE_BCM_WIFI_SECURITY_WPA2_PSK, psk,
        sizeof(psk), ops, TEST_CONNECT_MAX_OPS);
    CHECK(count != 0, "the offloaded sequence still builds");
    {
        int saw_pmk = 0;

        for (i = 0; i < count; i++)
            if (ops[i].command == APPLE_BCM_WIFI_C_SET_WSEC_PMK)
                saw_pmk = 1;
        CHECK(saw_pmk == 1,
              "the offloaded path still sends the PMK, so the contrast is "
              "preserved");
    }
}

/*
 * The wsec_key wire encoding. Every offset here is read positionally by
 * firmware out of a struct that is more padding than fields, so each one is
 * asserted individually rather than by comparing a whole blob.
 */
static void
TestAddCipherKeyOp(void)
{
    static const uint8_t ptk[16] = {
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
        0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff
    };
    static const uint8_t peer[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    static const uint8_t rsc[6] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 };
    static const uint8_t zero_mac[6] = { 0, 0, 0, 0, 0, 0 };
    static const uint8_t mcast_mac[6] = { 0x01, 0, 0, 0, 0, 1 };
    struct apple_bcm_wifi_iovar_op op;
    const uint8_t *key;

    /* ---- pairwise (PTK) ---- */
    memset(&op, 0, sizeof(op));
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_PAIRWISE, peer, NULL, 0, &op) == 1,
          "a pairwise CCMP key builds");
    CHECK(op.command == APPLE_BCM_WIFI_C_SET_VAR, "it is a SET_VAR iovar");
    CHECK(memcmp(op.payload, "wsec_key", 9) == 0, "the iovar is wsec_key");
    CHECK(op.payload_length == 9u + APPLE_BCM_WIFI_WSEC_KEY_LE_SIZE,
          "the payload is the name plus a whole brcmf_wsec_key_le");
    key = op.payload + 9;
    CHECK(ReadLe32(&key[0]) == 0u, "index at +0");
    CHECK(ReadLe32(&key[4]) == 16u, "len at +4");
    CHECK(memcmp(&key[8], ptk, sizeof(ptk)) == 0, "data at +8");
    CHECK(ReadLe32(&key[112]) == APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
          "algo at +112 is CRYPTO_ALGO_AES_CCM");
    /* THE HALF THAT IS EASY TO GET WRONG: a pairwise key is NOT primary. */
    CHECK(ReadLe32(&key[116]) == 0u,
          "flags at +116 is 0 for a pairwise key -- BRCMF_PRIMARY_KEY here "
          "would install a key firmware never matches a unicast frame "
          "against");
    CHECK(memcmp(&key[156], peer, 6) == 0, "ea at +156 is the peer MAC");
    CHECK(ReadLe32(&key[132]) == 0u,
          "iv_initialized stays 0 when no RSC was supplied");

    /* ---- group (GTK), with an RSC ---- */
    memset(&op, 0, sizeof(op));
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              1, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_GROUP, NULL, rsc, sizeof(rsc), &op) == 1,
          "a group CCMP key with an RSC builds and needs no peer MAC");
    key = op.payload + 9;
    CHECK(ReadLe32(&key[0]) == 1u, "the group key keeps its index");
    CHECK(ReadLe32(&key[116]) == APPLE_BCM_WIFI_PRIMARY_KEY,
          "flags at +116 is BRCMF_PRIMARY_KEY for a group key");
    {
        int all_zero = 1;
        int i;

        for (i = 0; i < 6; i++)
            if (key[156 + i] != 0)
                all_zero = 0;
        CHECK(all_zero == 1, "ea stays all-zero for a group key");
    }
    CHECK(ReadLe32(&key[132]) == 1u, "iv_initialized is set by an RSC");
    /* The byte order is neither plain LE nor plain BE over the six bytes;
     * it is exactly cfg80211.c:2603-2613. */
    CHECK(ReadLe32(&key[140]) == 0x06050403u, "rxiv.hi packs seq[5..2]");
    CHECK(ReadLe16(&key[144]) == 0x0201u, "rxiv.lo packs seq[1..0]");

    /* ---- IGTK (802.11w, 0.99.0.0) ---- */
    /* The BIP-CMAC-128 integrity group key is an ordinary group-convention
     * wsec_key at index 4 or 5 with algo CRYPTO_ALGO_AES_CCM -- exactly
     * what brcmf_cfg80211_add_key()'s WLAN_CIPHER_SUITE_AES_CMAC arm
     * produces (key->algo = CRYPTO_ALGO_AES_CCM, mac_addr NULL so ea stays
     * zero and BRCMF_PRIMARY_KEY is set). The 6-byte IPN rides the same
     * rxiv fields as a GTK's RSC. This is why BRCMF_MAX_DEFAULT_KEYS is 6,
     * not 4 (cfg80211.h:90). */
    memset(&op, 0, sizeof(op));
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              4, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_GROUP, NULL, rsc, sizeof(rsc), &op) == 1,
          "the IGTK builds at index 4 as a group AES_CCM key");
    key = op.payload + 9;
    CHECK(ReadLe32(&key[0]) == 4u, "the IGTK keeps index 4");
    CHECK(ReadLe32(&key[112]) == APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
          "the IGTK's algo is CRYPTO_ALGO_AES_CCM, the reference's own "
          "mapping for WLAN_CIPHER_SUITE_AES_CMAC");
    CHECK(ReadLe32(&key[116]) == APPLE_BCM_WIFI_PRIMARY_KEY,
          "the IGTK carries BRCMF_PRIMARY_KEY like any group key");
    CHECK(ReadLe32(&key[132]) == 1u, "the IPN sets iv_initialized");
    memset(&op, 0, sizeof(op));
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              5, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_GROUP, NULL, NULL, 0, &op) == 1,
          "index 5, the IGTK's other slot, is inside the table too");

    /* ---- refusals ---- */
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_PAIRWISE, NULL, NULL, 0, &op) == 0,
          "a pairwise key with no peer MAC is refused");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_PAIRWISE, zero_mac, NULL, 0, &op) == 0,
          "a pairwise key with an all-zero peer MAC is refused, not silently "
          "turned into a group key");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_PAIRWISE, mcast_mac, NULL, 0, &op) == 0,
          "a pairwise key with a multicast peer MAC is refused");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              APPLE_BCM_WIFI_MAX_DEFAULT_KEYS, ptk, sizeof(ptk),
              APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM, APPLE_BCM_WIFI_KEY_GROUP,
              NULL, NULL, 0, &op) == 0,
          "a key index at BRCMF_MAX_DEFAULT_KEYS is refused");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, APPLE_BCM_WIFI_MAX_KEY_LEN + 1u,
              APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM, APPLE_BCM_WIFI_KEY_GROUP,
              NULL, NULL, 0, &op) == 0,
          "a key longer than WLAN_MAX_KEY_LEN is refused");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, 0, APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_GROUP, NULL, NULL, 0, &op) == 0,
          "a zero-length key is refused (deletion is a different operation)");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_OFF,
              APPLE_BCM_WIFI_KEY_GROUP, NULL, NULL, 0, &op) == 0,
          "CRYPTO_ALGO_OFF is refused: it is a deletion, not an install");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), 99u, APPLE_BCM_WIFI_KEY_GROUP, NULL, NULL,
              0, &op) == 0,
          "an unknown algorithm is refused rather than passed through");
    CHECK(AppleBcmWifiBuildAddCipherKeyOp(
              0, ptk, sizeof(ptk), APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM,
              APPLE_BCM_WIFI_KEY_GROUP, NULL, rsc, 5u, &op) == 0,
          "an RSC that is not exactly 6 bytes is refused");
}

/*
 * ==========================================================================
 * THE EXTENDED-JOIN WIRE LAYOUT (corrected 0.32.0.0).
 * ==========================================================================
 *
 * Firmware parses brcmf_ext_join_params_le positionally, so every offset is
 * asserted individually against the struct definitions in fwil_types.h rather
 * than by comparing a golden blob -- a golden blob would have happily
 * encoded the old, wrong layout too.
 *
 *   ssid_le  @ 0   36 = __le32 SSID_len + u8 SSID[32]
 *   scan_le  @ 36  20 = u8 scan_type + u8 PAD[3] + 4 * __le32
 *   assoc_le @ 56  12 = u8 bssid[6] + __le16 bssid_cnt + __le32 chanspec_num
 *   chanspec_list[1] @ 68
 *   total 70
 */
static void
TestExtendedJoinLayout(void)
{
    static const uint8_t ssid[] = { 'n', 'e', 't' };
    static const uint8_t bssid[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    struct apple_bcm_wifi_iovar_op ops[TEST_CONNECT_MAX_OPS];
    const uint8_t *b = NULL;
    size_t count;
    size_t i;

    memset(ops, 0, sizeof(ops));
    count = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid), bssid, 1, APPLE_BCM_WIFI_SECURITY_OPEN, NULL, 0,
        ops, TEST_CONNECT_MAX_OPS);
    CHECK(count != 0, "an open connect sequence builds");

    for (i = 0; i < count; i++)
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
            memcmp(ops[i].payload, "join", 5) == 0)
            b = ops[i].payload + 5;
    CHECK(b != NULL, "the sequence ends with a join iovar");
    if (b == NULL)
        return;

    /* THE SIZE. 65 was the pre-0.32.0.0 value and is the regression this
     * test exists to catch. */
    for (i = 0; i < count; i++)
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
            memcmp(ops[i].payload, "join", 5) == 0)
            CHECK(ops[i].payload_length == 5u + 70u,
                  "the join payload is the name plus a 70-byte "
                  "brcmf_ext_join_params_le, not the 65 bytes this driver "
                  "sent before the PAD and bssid_cnt were restored");

    CHECK(ReadLe32(&b[0]) == 3u, "SSID_len at +0");
    CHECK(memcmp(&b[4], ssid, 3) == 0, "SSID at +4");
    CHECK(b[36] == 0u, "scan_type at +36");
    CHECK(b[37] == 0u && b[38] == 0u && b[39] == 0u,
          "scan_le PAD[3] at +37 is present and zero -- omitting it shifted "
          "every following field three bytes early");
    CHECK(ReadLe32(&b[40]) == 0xffffffffu, "nprobes at +40");
    CHECK(ReadLe32(&b[44]) == 0xffffffffu, "active_time at +44");
    CHECK(ReadLe32(&b[48]) == 0xffffffffu, "passive_time at +48");
    CHECK(ReadLe32(&b[52]) == 0xffffffffu, "home_time at +52");
    CHECK(memcmp(&b[56], bssid, 6) == 0,
          "bssid at +56 -- this is where firmware reads it, and the old "
          "layout put it at +53");
    CHECK(ReadLe16(&b[62]) == 0u, "bssid_cnt at +62 is present and zero");
    CHECK(ReadLe32(&b[64]) == 0u, "chanspec_num at +64");

    /* Wildcard: brcmf_joinscan_set_bssid() uses the BROADCAST address for
     * "any BSS", never zeros -- a zero BSSID is a real address to the
     * matcher. */
    memset(ops, 0, sizeof(ops));
    count = AppleBcmWifiBuildConnectSequence(
        ssid, sizeof(ssid), NULL, 0, APPLE_BCM_WIFI_SECURITY_OPEN, NULL, 0,
        ops, TEST_CONNECT_MAX_OPS);
    CHECK(count != 0, "a wildcard connect sequence builds");
    b = NULL;
    for (i = 0; i < count; i++)
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
            memcmp(ops[i].payload, "join", 5) == 0)
            b = ops[i].payload + 5;
    CHECK(b != NULL, "the wildcard sequence ends with a join iovar");
    if (b != NULL)
        CHECK(b[56] == 0xffu && b[57] == 0xffu && b[58] == 0xffu &&
                  b[59] == 0xffu && b[60] == 0xffu && b[61] == 0xffu,
              "an absent BSSID is the broadcast address, not zeros");
}

/*
 * ==========================================================================
 * THE V1 EXTENDED JOIN (0.73.0.0, audit W4-1).
 * ==========================================================================
 *
 * brcmf_ext_join_params_v1_le (fwil_types.h:728-735): a __le16 version + u16
 * pad prologue, then the same ssid_le/scan_le, then brcmf_assoc_params_v1_le
 * whose OWN __le16 version + __le16 flags precede the v0 assoc fields
 * (fwil_types.h:607-624). Both version fields are 1
 * (brcmf_get_struct_for_connect_v1, join_param.c:186-218). Selected by
 * "join_ver" major, or wlc major >= 17 when join_ver does not exist
 * (feature.c:363-392).
 *
 *   version   @ 0   = 1
 *   pad       @ 2   = 0
 *   ssid_le   @ 4   36
 *   scan_le   @ 40  20
 *   assoc_v1  @ 60  version @60 =1, flags @62 =0, bssid @64,
 *                   bssid_cnt @70, chanspec_num @72, chanspec_list[1] @76
 *   total 78
 */
static void
TestExtendedJoinLayoutV1(void)
{
    static const uint8_t ssid[] = { 'n', 'e', 't' };
    static const uint8_t bssid[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    struct apple_bcm_wifi_connect_options options;
    struct apple_bcm_wifi_iovar_op ops[APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS];
    const uint8_t *b = NULL;
    size_t count;
    size_t i;

    memset(&options, 0, sizeof(options));
    options.join_version = 1u;
    memset(ops, 0, sizeof(ops));
    count = AppleBcmWifiBuildConnectSequenceEx(
        ssid, sizeof(ssid), bssid, 1, APPLE_BCM_WIFI_SECURITY_OPEN, NULL, 0,
        &options, ops, APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
    CHECK(count != 0, "a v1-join connect sequence builds");

    for (i = 0; i < count; i++)
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
            memcmp(ops[i].payload, "join", 5) == 0) {
            b = ops[i].payload + 5;
            CHECK(ops[i].payload_length ==
                      5u + APPLE_BCM_WIFI_EXT_JOIN_V1_BODY_BYTES,
                  "the v1 join payload is the name plus 78 bytes -- the v0 "
                  "70 plus the two version prologues");
        }
    CHECK(b != NULL, "the sequence ends with a join iovar");
    if (b == NULL)
        return;

    CHECK(ReadLe16(&b[0]) == 1u, "ext-join version at +0 is 1");
    CHECK(b[2] == 0u && b[3] == 0u, "the u16 pad at +2 is zero");
    CHECK(ReadLe32(&b[4]) == 3u, "SSID_len at +4");
    CHECK(memcmp(&b[8], ssid, 3) == 0, "SSID at +8");
    CHECK(b[40] == 0u, "scan_type at +40");
    CHECK(b[41] == 0u && b[42] == 0u && b[43] == 0u, "scan PAD[3] at +41");
    CHECK(ReadLe32(&b[44]) == 0xffffffffu, "nprobes at +44");
    CHECK(ReadLe32(&b[48]) == 0xffffffffu, "active_time at +48");
    CHECK(ReadLe32(&b[52]) == 0xffffffffu, "passive_time at +52");
    CHECK(ReadLe32(&b[56]) == 0xffffffffu, "home_time at +56");
    CHECK(ReadLe16(&b[60]) == 1u,
          "assoc version at +60 is 1 -- BOTH version fields are written, "
          "exactly as brcmf_get_struct_for_connect_v1 does");
    CHECK(ReadLe16(&b[62]) == 0u, "assoc flags at +62 are zero");
    CHECK(memcmp(&b[64], bssid, 6) == 0, "bssid at +64");
    CHECK(ReadLe16(&b[70]) == 0u, "bssid_cnt at +70");
    CHECK(ReadLe32(&b[72]) == 0u, "chanspec_num at +72");
    CHECK(ReadLe16(&b[76]) == 0u, "chanspec_list[0] at +76");

    /* An unnegotiated future version is refused, not guessed at. */
    options.join_version = 2u;
    CHECK(AppleBcmWifiBuildConnectSequenceEx(
              ssid, sizeof(ssid), bssid, 1, APPLE_BCM_WIFI_SECURITY_OPEN,
              NULL, 0, &options, ops,
              APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS) == 0,
          "join version 2 is refused -- this module implements 0 and 1");
}

/*
 * The BRCMF_C_SET_SSID fallback (0.73.0.0, audit W4-1): the ext-join minus
 * its scan half, sent as the direct command when the "join" iovar is
 * version-rejected (cfg80211.c:2341-2356, join_param.c
 * brcmf_get_join_from_ext_join_v0/v1). v0 = ssid_le + assoc_le = 48; v1 =
 * ssid_le + assoc_v1_le = 52, with the assoc version field = 1. No trailing
 * chanspec slot: chanspec_num is 0 and the reference's struct_size
 * arithmetic allocates none.
 */
static void
TestJoinFallbackOp(void)
{
    static const uint8_t ssid[] = { 'n', 'e', 't' };
    static const uint8_t bssid[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    struct apple_bcm_wifi_iovar_op op;

    /* ---- v0 ---- */
    memset(&op, 0xa5, sizeof(op));
    CHECK(AppleBcmWifiBuildJoinFallbackOp(ssid, sizeof(ssid), bssid, 1, 0u,
                                          &op) == 1,
          "the v0 fallback builds");
    CHECK(op.command == APPLE_BCM_WIFI_C_SET_SSID,
          "the fallback is the direct SET_SSID command, not an iovar");
    CHECK(op.payload_length == APPLE_BCM_WIFI_JOIN_FALLBACK_V0_BYTES,
          "the v0 fallback is 48 bytes: ssid_le(36) + assoc_le(12)");
    CHECK(ReadLe32(&op.payload[0]) == 3u, "v0 SSID_len at +0");
    CHECK(memcmp(&op.payload[4], ssid, 3) == 0, "v0 SSID at +4");
    CHECK(memcmp(&op.payload[36], bssid, 6) == 0, "v0 bssid at +36");
    CHECK(ReadLe16(&op.payload[42]) == 0u, "v0 bssid_cnt at +42");
    CHECK(ReadLe32(&op.payload[44]) == 0u, "v0 chanspec_num at +44");

    /* ---- v1 ---- */
    memset(&op, 0xa5, sizeof(op));
    CHECK(AppleBcmWifiBuildJoinFallbackOp(ssid, sizeof(ssid), bssid, 1, 1u,
                                          &op) == 1,
          "the v1 fallback builds");
    CHECK(op.payload_length == APPLE_BCM_WIFI_JOIN_FALLBACK_V1_BYTES,
          "the v1 fallback is 52 bytes: ssid_le(36) + assoc_v1_le(16)");
    CHECK(ReadLe32(&op.payload[0]) == 3u, "v1 SSID_len at +0");
    CHECK(ReadLe16(&op.payload[36]) == 1u, "v1 assoc version at +36");
    CHECK(ReadLe16(&op.payload[38]) == 0u, "v1 assoc flags at +38");
    CHECK(memcmp(&op.payload[40], bssid, 6) == 0, "v1 bssid at +40");
    CHECK(ReadLe16(&op.payload[46]) == 0u, "v1 bssid_cnt at +46");
    CHECK(ReadLe32(&op.payload[48]) == 0u, "v1 chanspec_num at +48");

    /* ---- wildcard and refusals ---- */
    memset(&op, 0, sizeof(op));
    CHECK(AppleBcmWifiBuildJoinFallbackOp(ssid, sizeof(ssid), NULL, 0, 0u,
                                          &op) == 1,
          "a wildcard fallback builds");
    CHECK(op.payload[36] == 0xffu && op.payload[41] == 0xffu,
          "the wildcard fallback BSSID is broadcast, not zeros");
    CHECK(AppleBcmWifiBuildJoinFallbackOp(ssid, sizeof(ssid), bssid, 1, 2u,
                                          &op) == 0,
          "fallback version 2 is refused");
    CHECK(AppleBcmWifiBuildJoinFallbackOp(ssid, 33u, bssid, 1, 0u, &op) == 0,
          "an over-length SSID is refused");
    CHECK(AppleBcmWifiBuildJoinFallbackOp(NULL, 3u, bssid, 1, 0u, &op) == 0,
          "a NULL SSID is refused");
}

/*
 * ==========================================================================
 * WPAIE + MFP (0.73.0.0, audit W4-5).
 * ==========================================================================
 *
 * A WPA2 RSNE with MFPR set (bit 6 of the RSN capabilities), body:
 *   version 1; group CCMP; 1 pairwise (CCMP); 1 AKM (PSK); rsn_cap.
 */
static void
TestConnectSequenceRsnIeAndMfp(void)
{
    static const uint8_t ssid[] = { 'H', 'o', 'm', 'e' };
    uint8_t rsne[] = {
        48, 20,                         /* id, len */
        0x01, 0x00,                     /* version 1 */
        0x00, 0x0f, 0xac, 0x04,         /* group: CCMP */
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, /* 1 pairwise: CCMP */
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x02, /* 1 AKM: PSK */
        0x40, 0x00,                     /* RSN caps: MFPR */
    };
    struct apple_bcm_wifi_connect_options options;
    struct apple_bcm_wifi_iovar_op ops[APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS];
    size_t count;
    size_t i;
    int wpaieIndex = -1;
    int wsecIndex = -1;
    int mfpIndex = -1;
    int wpaAuthIndex = -1;

    memset(&options, 0, sizeof(options));
    options.ie = rsne;
    options.ie_length = sizeof(rsne);
    memset(ops, 0, sizeof(ops));
    count = AppleBcmWifiBuildConnectSequenceEx(
        ssid, sizeof(ssid), NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST,
        NULL, 0, &options, ops, APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
    CHECK(count != 0, "a connect sequence with an RSNE builds");

    for (i = 0; i < count; i++) {
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_WSEC)
            wsecIndex = (int)i;
        if (ops[i].command != APPLE_BCM_WIFI_C_SET_VAR)
            continue;
        if (strcmp((const char *)ops[i].payload, "wpaie") == 0)
            wpaieIndex = (int)i;
        if (strcmp((const char *)ops[i].payload, "mfp") == 0)
            mfpIndex = (int)i;
        if (strcmp((const char *)ops[i].payload, "wpa_auth") == 0)
            wpaAuthIndex = (int)i;
    }

    CHECK(wpaieIndex == 0,
          "the RSNE goes down FIRST as wpaie, where brcmf_cfg80211_connect "
          "issues it (cfg80211.c:2199-2217)");
    if (wpaieIndex >= 0) {
        CHECK(ops[wpaieIndex].payload_length == 6u + sizeof(rsne),
              "wpaie carries the whole TLV: name + id + len + body");
        CHECK(memcmp(ops[wpaieIndex].payload + 6, rsne, sizeof(rsne)) == 0,
              "the RSNE is forwarded VERBATIM -- the AP byte-compares it "
              "against what lands in the assoc request");
    }
    CHECK(mfpIndex >= 0, "an RSNE with MFP bits yields an mfp op");
    if (mfpIndex >= 0) {
        CHECK(ReadLe32(ops[mfpIndex].payload + 4) ==
                  APPLE_BCM_WIFI_MFP_REQUIRED,
              "MFPR (rsn_cap bit 6) maps to BRCMF_MFP_REQUIRED (2)");
        CHECK(wsecIndex >= 0 && mfpIndex > wsecIndex,
              "mfp is set after wsec, as brcmf_set_key_mgmt runs after "
              "brcmf_set_wsec_mode");
        CHECK(wpaAuthIndex > mfpIndex,
              "wpa_auth's final write follows mfp (cfg80211.c:2020-2030)");
    }

    /* MFPC (bit 7) alone maps to CAPABLE. */
    rsne[20] = 0x80;
    count = AppleBcmWifiBuildConnectSequenceEx(
        ssid, sizeof(ssid), NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST,
        NULL, 0, &options, ops, APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
    CHECK(count != 0, "the MFPC variant builds");
    for (i = 0; i < count; i++)
        if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
            strcmp((const char *)ops[i].payload, "mfp") == 0)
            CHECK(ReadLe32(ops[i].payload + 4) ==
                      APPLE_BCM_WIFI_MFP_CAPABLE,
                  "MFPC (rsn_cap bit 7) maps to BRCMF_MFP_CAPABLE (1)");

    /* Neither bit: mfp = NONE is still written, clearing session state. */
    rsne[20] = 0x00;
    count = AppleBcmWifiBuildConnectSequenceEx(
        ssid, sizeof(ssid), NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST,
        NULL, 0, &options, ops, APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
    CHECK(count != 0, "the no-MFP variant builds");
    {
        int sawMfpNone = 0;

        for (i = 0; i < count; i++)
            if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
                strcmp((const char *)ops[i].payload, "mfp") == 0 &&
                ReadLe32(ops[i].payload + 4) == APPLE_BCM_WIFI_MFP_NONE)
                sawMfpNone = 1;
        CHECK(sawMfpNone == 1,
              "an RSNE without MFP bits writes mfp = NONE, exactly as the "
              "reference does (cfg80211.c:1987,2010)");
    }

    /* A WPA1 vendor IE carries no RSN capabilities: wpaie yes, mfp no --
     * the reference's brcmf_parse_tlvs(WLAN_EID_RSN) misses and everything
     * MFP is skipped. */
    {
        static const uint8_t wpaIe[] = {
            221, 8, 0x00, 0x50, 0xf2, 0x01, 0x01, 0x00, 0x00, 0x00,
        };
        int sawMfp = 0;

        options.ie = wpaIe;
        options.ie_length = sizeof(wpaIe);
        count = AppleBcmWifiBuildConnectSequenceEx(
            ssid, sizeof(ssid), NULL, 0,
            APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST, NULL, 0, &options, ops,
            APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
        CHECK(count != 0, "a WPA1-vendor-IE sequence builds");
        for (i = 0; i < count; i++)
            if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
                strcmp((const char *)ops[i].payload, "mfp") == 0)
                sawMfp = 1;
        CHECK(sawMfp == 0, "a non-RSN IE yields no mfp op");
    }
}

/*
 * ==========================================================================
 * THE TRANSITION-MODE RSNE: MFP + "bip" + the hint (0.99.0.0).
 * ==========================================================================
 *
 * The RSNE below is a captured WPA2/WPA3-transition AP beacon element: group
 * CCMP, one pairwise CCMP, TWO AKMs (PSK + SAE), RSN caps 0x0080 (MFPC only), an
 * empty PMKID list, and the BIP-CMAC-128 group management cipher suite
 * 00-0F-AC:6. The reference behavior being pinned is cfg80211.c:2011-2022:
 * once mfp is on, the group-mgmt suite bytes go to firmware verbatim as the
 * "bip" iovar.
 */
static void
TestConnectSequenceTransitionRsneBip(void)
{
    static const uint8_t ssid[] = { 'W', '8', '9' };
    static const uint8_t rsne[] = {
        48, 30,                             /* id, len */
        0x01, 0x00,                         /* version 1 */
        0x00, 0x0f, 0xac, 0x04,             /* group: CCMP-128 */
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, /* 1 pairwise: CCMP-128 */
        0x02, 0x00,                         /* 2 AKMs */
        0x00, 0x0f, 0xac, 0x02,             /*   PSK */
        0x00, 0x0f, 0xac, 0x08,             /*   SAE */
        0x80, 0x00,                         /* RSN caps: MFPC */
        0x00, 0x00,                         /* PMKID count 0 */
        0x00, 0x0f, 0xac, 0x06,             /* group mgmt: BIP-CMAC-128 */
    };
    struct apple_bcm_wifi_connect_options options;
    struct apple_bcm_wifi_iovar_op ops[APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS];
    size_t count;
    size_t i;
    int mfpIndex = -1;
    int bipIndex = -1;
    int wpaAuthIndex = -1;

    memset(&options, 0, sizeof(options));
    options.ie = rsne;
    options.ie_length = sizeof(rsne);
    memset(ops, 0, sizeof(ops));
    count = AppleBcmWifiBuildConnectSequenceEx(
        ssid, sizeof(ssid), NULL, 0, APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST,
        NULL, 0, &options, ops, APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
    CHECK(count != 0, "a transition-RSNE connect sequence builds");

    for (i = 0; i < count; i++) {
        if (ops[i].command != APPLE_BCM_WIFI_C_SET_VAR)
            continue;
        if (strcmp((const char *)ops[i].payload, "mfp") == 0)
            mfpIndex = (int)i;
        if (strcmp((const char *)ops[i].payload, "bip") == 0)
            bipIndex = (int)i;
        if (strcmp((const char *)ops[i].payload, "wpa_auth") == 0)
            wpaAuthIndex = (int)i;
    }

    CHECK(mfpIndex >= 0, "the transition RSNE yields an mfp op");
    if (mfpIndex >= 0)
        CHECK(ReadLe32(ops[mfpIndex].payload + 4) ==
                  APPLE_BCM_WIFI_MFP_CAPABLE,
              "MFPC without MFPR maps to BRCMF_MFP_CAPABLE (1)");
    CHECK(bipIndex >= 0,
          "an MFP-on RSNE naming a group mgmt suite yields a bip op "
          "(cfg80211.c:2018)");
    if (bipIndex >= 0) {
        CHECK(ops[bipIndex].payload_length == 4u + 4u,
              "bip carries the name (with NUL) plus the 4-byte suite");
        CHECK(memcmp(ops[bipIndex].payload + 4, "\x00\x0f\xac\x06", 4) == 0,
              "the suite bytes are 00-0F-AC:6 verbatim, not re-encoded");
        CHECK(mfpIndex >= 0 && bipIndex > mfpIndex,
              "bip follows mfp, the reference's own order "
              "(cfg80211.c:2010,2018)");
        CHECK(wpaAuthIndex > bipIndex,
              "wpa_auth's final write follows bip (cfg80211.c:2025-2030)");
    }

    /* An RSNE that never reaches the group-mgmt suite (the 20-byte MFPR one
     * used above) must NOT invent a bip op. */
    {
        static const uint8_t shortRsne[] = {
            48, 20,
            0x01, 0x00,
            0x00, 0x0f, 0xac, 0x04,
            0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
            0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,
            0x40, 0x00,                     /* MFPR, but the IE ends here */
        };
        int sawBip = 0;

        options.ie = shortRsne;
        options.ie_length = sizeof(shortRsne);
        count = AppleBcmWifiBuildConnectSequenceEx(
            ssid, sizeof(ssid), NULL, 0,
            APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST, NULL, 0, &options, ops,
            APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
        CHECK(count != 0, "the suite-less RSNE still builds");
        for (i = 0; i < count; i++)
            if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
                strcmp((const char *)ops[i].payload, "bip") == 0)
                sawBip = 1;
        CHECK(sawBip == 0,
              "no group-mgmt suite in the RSNE means no bip op");
    }

    /* mfp stays NONE (and bip stays absent) when the RSN caps carry neither
     * MFP bit, even though the element names a group-mgmt suite -- firmware
     * must not be told to protect an association the RSNE does not. */
    {
        uint8_t noMfpRsne[sizeof(rsne)];
        int sawBip = 0;
        int sawMfpNone = 0;

        memcpy(noMfpRsne, rsne, sizeof(rsne));
        noMfpRsne[24] = 0x00; /* RSN caps low byte (tlv+24): clear MFPC */
        options.ie = noMfpRsne;
        options.ie_length = sizeof(noMfpRsne);
        count = AppleBcmWifiBuildConnectSequenceEx(
            ssid, sizeof(ssid), NULL, 0,
            APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST, NULL, 0, &options, ops,
            APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
        CHECK(count != 0, "the MFP-less variant builds");
        for (i = 0; i < count; i++) {
            if (ops[i].command != APPLE_BCM_WIFI_C_SET_VAR)
                continue;
            if (strcmp((const char *)ops[i].payload, "mfp") == 0 &&
                ReadLe32(ops[i].payload + 4) == APPLE_BCM_WIFI_MFP_NONE)
                sawMfpNone = 1;
            if (strcmp((const char *)ops[i].payload, "bip") == 0)
                sawBip = 1;
        }
        CHECK(sawMfpNone == 1, "mfp = NONE is still written");
        CHECK(sawBip == 0, "mfp = NONE suppresses the bip write");

        /* ... unless the OS asked out-of-band: the hint raises NONE to
         * CAPABLE (WDI_CONNECTION_SETTINGS.MFPEnabled) and the suite write
         * comes back with it. */
        options.mfp_hint = 1;
        sawBip = 0;
        count = AppleBcmWifiBuildConnectSequenceEx(
            ssid, sizeof(ssid), NULL, 0,
            APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST, NULL, 0, &options, ops,
            APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
        CHECK(count != 0, "the hinted variant builds");
        for (i = 0; i < count; i++) {
            if (ops[i].command != APPLE_BCM_WIFI_C_SET_VAR)
                continue;
            if (strcmp((const char *)ops[i].payload, "mfp") == 0)
                CHECK(ReadLe32(ops[i].payload + 4) ==
                          APPLE_BCM_WIFI_MFP_CAPABLE,
                      "the hint raises mfp NONE to CAPABLE");
            if (strcmp((const char *)ops[i].payload, "bip") == 0)
                sawBip = 1;
        }
        CHECK(sawBip == 1, "the hinted mfp brings the bip write back");
    }

    /* The hint alone (no IE at all) still writes mfp = CAPABLE: the OS
     * asked for 802.11w and silence would drop the request. */
    {
        int sawMfpCapable = 0;

        memset(&options, 0, sizeof(options));
        options.mfp_hint = 1;
        count = AppleBcmWifiBuildConnectSequenceEx(
            ssid, sizeof(ssid), NULL, 0,
            APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST, NULL, 0, &options, ops,
            APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
        CHECK(count != 0, "the IE-less hinted variant builds");
        for (i = 0; i < count; i++)
            if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
                strcmp((const char *)ops[i].payload, "mfp") == 0 &&
                ReadLe32(ops[i].payload + 4) == APPLE_BCM_WIFI_MFP_CAPABLE)
                sawMfpCapable = 1;
        CHECK(sawMfpCapable == 1,
              "mfp_hint with no IE still writes mfp = CAPABLE");
    }

    /* The hint never LOWERS: MFPR in the RSNE stays REQUIRED. */
    {
        uint8_t mfprRsne[sizeof(rsne)];
        int sawMfpRequired = 0;

        memcpy(mfprRsne, rsne, sizeof(rsne));
        mfprRsne[24] = 0xc0; /* RSN caps low byte (tlv+24): MFPR | MFPC */
        memset(&options, 0, sizeof(options));
        options.ie = mfprRsne;
        options.ie_length = sizeof(mfprRsne);
        options.mfp_hint = 1;
        count = AppleBcmWifiBuildConnectSequenceEx(
            ssid, sizeof(ssid), NULL, 0,
            APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST, NULL, 0, &options, ops,
            APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS);
        CHECK(count != 0, "the MFPR hinted variant builds");
        for (i = 0; i < count; i++)
            if (ops[i].command == APPLE_BCM_WIFI_C_SET_VAR &&
                strcmp((const char *)ops[i].payload, "mfp") == 0 &&
                ReadLe32(ops[i].payload + 4) == APPLE_BCM_WIFI_MFP_REQUIRED)
                sawMfpRequired = 1;
        CHECK(sawMfpRequired == 1,
              "the hint does not lower REQUIRED to CAPABLE");
    }

    /* And the exported derivation the WDI layer records for the
     * association result agrees with what the builder programs. */
    CHECK(AppleBcmWifiDeriveMfpFromIe(rsne, sizeof(rsne)) ==
              (int)APPLE_BCM_WIFI_MFP_CAPABLE,
          "AppleBcmWifiDeriveMfpFromIe sees CAPABLE in the transition RSNE");
    CHECK(AppleBcmWifiDeriveMfpFromIe(NULL, 0) == -1,
          "AppleBcmWifiDeriveMfpFromIe refuses a missing IE");
}

/*
 * ==========================================================================
 * CHANSPEC DECODING -- BOTH ENCODINGS. (0.32.0.0, corrected second pass.)
 * ==========================================================================
 *
 * The first version of this decoder was written against brcmu_wifi.h's
 * WL_CHANSPEC_* block, which MIXES the two encodings. These tests exist
 * mainly to make that class of mistake impossible to repeat: the same bit
 * pattern means different things under D11N and D11AC, and every assertion
 * below names which encoding it is asserting under.
 */
static void
TestChanspecDecodeD11ac(void)
{
    struct apple_bcm_wifi_chanspec cs;
    const uint32_t ac = APPLE_BCM_WIFI_D11AC_IOTYPE;

    /* 2.4 GHz ch 6, 20 MHz: band 0x0000 | bw 0x1000 | chan 6. */
    CHECK(AppleBcmWifiDecodeChanspec(0x1006u, ac, &cs) == 1, "2G/20 decodes");
    CHECK(cs.channel == 6u && cs.band == APPLE_BCM_WIFI_BAND_2GHZ &&
              cs.width_mhz == 20u,
          "D11AC 20 MHz is 0x1000 -- THE VALUE THE OLD TABLE DID NOT HAVE, "
          "which would have made every ordinary channel decode with an "
          "unknown width");

    /* 5 GHz ch 36, 40 MHz: band 0xc000 | bw 0x1800. */
    CHECK(AppleBcmWifiDecodeChanspec(0xd824u, ac, &cs) == 1, "5G/40 decodes");
    CHECK(cs.band == APPLE_BCM_WIFI_BAND_5GHZ && cs.width_mhz == 40u,
          "D11AC 40 MHz is 0x1800, not 0x0c00");

    CHECK(AppleBcmWifiDecodeChanspec(0xe024u, ac, &cs) == 1 &&
              cs.width_mhz == 80u,
          "D11AC 80 MHz is 0x2000");
    CHECK(AppleBcmWifiDecodeChanspec(0xe824u, ac, &cs) == 1 &&
              cs.width_mhz == 160u,
          "D11AC 160 MHz is 0x2800");

    /* Band values are not ordinal: 5G (0xc000) is numerically ABOVE 6G
     * (0x4000), and 2G is zero. */
    CHECK(AppleBcmWifiDecodeChanspec(0x5025u, ac, &cs) == 1 &&
              cs.band == APPLE_BCM_WIFI_BAND_6GHZ,
          "D11AC 6 GHz is 0x4000, numerically BELOW 5 GHz");

    /*
     * THE TRAP THE FIRST VERSION FELL INTO, PINNED FROM THE OTHER SIDE:
     * 0x0800 is D11AC's 10 MHz, and the old table called it 20 MHz.
     */
    CHECK(AppleBcmWifiDecodeChanspec(0x0806u, ac, &cs) == 1 &&
              cs.width_mhz == 10u,
          "0x0800 under D11AC is 10 MHz -- the old table called this 20 MHz");

    /* BW_320 shares encoding 0x0000 with 'no bandwidth bits'; 80+80 has no
     * single contiguous width. Both are unknown, not guessed. */
    CHECK(AppleBcmWifiDecodeChanspec(0x0006u, ac, &cs) == 1 &&
              cs.width_mhz == 0u,
          "D11AC bw 0x0000 is ambiguous (BW_320 vs unset) -> unknown");
    CHECK(AppleBcmWifiDecodeChanspec(0x3006u, ac, &cs) == 1 &&
              cs.width_mhz == 0u,
          "D11AC 80+80 has no single width -> unknown");

    /* Refusals. */
    CHECK(AppleBcmWifiDecodeChanspec(0x1000u, ac, &cs) == 0,
          "channel 0 is refused -- it is what a truncated reply looks like");
    CHECK(AppleBcmWifiDecodeChanspec(0x9006u, ac, &cs) == 0,
          "D11AC band 0x8000 (4G) has no mapping here and is refused");
    CHECK(AppleBcmWifiDecodeChanspec(0x1006u, 0u, &cs) == 0,
          "an unread io type (0) is refused rather than defaulted -- the two "
          "encodings disagree about this exact bit pattern");
}

static void
TestChanspecDecodeD11n(void)
{
    struct apple_bcm_wifi_chanspec cs;
    const uint32_t n = APPLE_BCM_WIFI_D11N_IOTYPE;

    /* D11N: band mask 0x3000 with 2G = 0x2000 (NOT zero, unlike D11AC). */
    CHECK(AppleBcmWifiDecodeChanspec(0x2806u, n, &cs) == 1, "2G/20 decodes");
    CHECK(cs.band == APPLE_BCM_WIFI_BAND_2GHZ && cs.width_mhz == 20u,
          "D11N 2 GHz is 0x2000 and 20 MHz is 0x0800");
    CHECK(AppleBcmWifiDecodeChanspec(0x1c24u, n, &cs) == 1 &&
              cs.band == APPLE_BCM_WIFI_BAND_5GHZ && cs.width_mhz == 40u,
          "D11N 5 GHz is 0x1000 and 40 MHz is 0x0c00 -- BOTH different from "
          "D11AC");
    CHECK(AppleBcmWifiDecodeChanspec(0x2406u, n, &cs) == 1 &&
              cs.width_mhz == 10u,
          "D11N 10 MHz is 0x0400");
    CHECK(AppleBcmWifiDecodeChanspec(0x0006u, n, &cs) == 0,
          "D11N band 0x0000 is unassigned and is refused");

    /*
     * THE SAME BIT PATTERN, BOTH WAYS. This is the single assertion that
     * would have caught the original defect, and it is why IoType is an
     * input rather than a constant.
     */
    {
        struct apple_bcm_wifi_chanspec asN;
        struct apple_bcm_wifi_chanspec asAc;

        CHECK(AppleBcmWifiDecodeChanspec(0x2806u, n, &asN) == 1,
              "0x2806 decodes under D11N");
        CHECK(AppleBcmWifiDecodeChanspec(0x2806u, APPLE_BCM_WIFI_D11AC_IOTYPE,
                                         &asAc) == 1,
              "0x2806 also decodes under D11AC");
        CHECK(asN.width_mhz == 20u && asAc.width_mhz == 160u,
              "0x2806 is 20 MHz under D11N and 160 MHz under D11AC -- the "
              "encodings are not compatible and a decoder that guesses is "
              "confidently wrong");
    }
}

static void
TestChanspecListParse(void)
{
    /*
     * THE WIRE SHAPE IS __le32 ENTRIES, chanspec IN THE LOW HALF (corrected
     * 0.74.0.0). struct brcmf_chanspec_list is { __le32 count; __le32
     * element[]; } (fwil_types.h:933-936) and the reference decodes
     * `(u16)le32_to_cpu(list->element[i])` (cfg80211.c:7029). The fixtures
     * here were le16-packed before, so the parser and its tests agreed with
     * each other and both disagreed with the firmware.
     */
    struct apple_bcm_wifi_chanspec out[8];
    const uint32_t ac = APPLE_BCM_WIFI_D11AC_IOTYPE;
    uint8_t buf[32];
    size_t n;

    memset(buf, 0, sizeof(buf));
    /* count = 3: 2G ch1/20 (0x1001), 5G ch36/80 (0xe024), and channel 0,
     * each as a 4-byte little-endian element with a zero high half. */
    buf[0] = 3;
    buf[4] = 0x01; buf[5] = 0x10;
    buf[8] = 0x24; buf[9] = 0xe0;
    buf[12] = 0x00; buf[13] = 0x10;
    n = AppleBcmWifiParseChanspecList(buf, 16u, ac, out, 8u);
    CHECK(n == 2u,
          "a malformed entry is dropped without aborting the list");
    CHECK(out[0].channel == 1u && out[0].width_mhz == 20u, "first decoded");
    CHECK(out[1].channel == 36u && out[1].width_mhz == 80u, "second decoded");

    /* The high half of an element is not a chanspec: a nonzero high half
     * must not change what the low half decodes as (the reference truncates
     * with a (u16) cast; so does this parser). */
    buf[6] = 0xff; buf[7] = 0xff;
    n = AppleBcmWifiParseChanspecList(buf, 16u, ac, out, 8u);
    CHECK(n == 2u && out[0].channel == 1u && out[0].width_mhz == 20u,
          "a nonzero element high half is truncated away, not decoded");
    buf[6] = 0x00; buf[7] = 0x00;

    /* THE FAIL-CLOSED CASES. Each returns 0, so a caller that publishes only
     * what this returns publishes nothing at all. */
    CHECK(AppleBcmWifiParseChanspecList(buf, 3u, ac, out, 8u) == 0,
          "a buffer too short to hold the count publishes nothing");
    CHECK(AppleBcmWifiParseChanspecList(buf, 16u, 0u, out, 8u) == 0,
          "an unread io type publishes nothing -- decoding under a guessed "
          "encoding is the failure this plumbing exists to avoid");
    memset(buf, 0, sizeof(buf));
    CHECK(AppleBcmWifiParseChanspecList(buf, 8u, ac, out, 8u) == 0,
          "a zero count publishes nothing");
    buf[0] = 100;
    CHECK(AppleBcmWifiParseChanspecList(buf, 16u, ac, out, 8u) == 0,
          "a count larger than the buffer is malformed and publishes nothing");
    CHECK(AppleBcmWifiParseChanspecList(NULL, 16u, ac, out, 8u) == 0,
          "a NULL reply publishes nothing");
    CHECK(AppleBcmWifiParseChanspecList(buf, 16u, ac, out, 0u) == 0,
          "a zero-capacity output publishes nothing");
    /* count = 3 with only two elements' worth of bytes: claims more than it
     * carries, so nothing is salvaged. */
    buf[0] = 3;
    CHECK(AppleBcmWifiParseChanspecList(buf, 12u, ac, out, 8u) == 0,
          "a count the 4-byte-element arithmetic cannot satisfy publishes "
          "nothing (the le16 arithmetic would have accepted this)");

    memset(buf, 0, sizeof(buf));
    buf[0] = 4;
    buf[4] = 0x01; buf[5] = 0x10;
    buf[8] = 0x02; buf[9] = 0x10;
    buf[12] = 0x03; buf[13] = 0x10;
    buf[16] = 0x04; buf[17] = 0x10;
    CHECK(AppleBcmWifiParseChanspecList(buf, 20u, ac, out, 2u) == 2u,
          "the parser stops at MaxOut");
}

/*
 * ==========================================================================
 * THE FIRMWARE EVENT MASK, AND THE ONE BIT THAT MUST STAY CLEAR.
 * ==========================================================================
 */
static void
TestEventMaskOp(void)
{
    struct apple_bcm_wifi_iovar_op op;
    const uint8_t *mask;
    size_t i;
    unsigned set = 0;

    memset(&op, 0, sizeof(op));
    CHECK(AppleBcmWifiBuildEventMaskOp(&op) == 1, "the event mask builds");
    CHECK(op.command == APPLE_BCM_WIFI_C_SET_VAR, "it is a SET_VAR iovar");
    CHECK(memcmp(op.payload, "event_msgs", 11) == 0,
          "the iovar is event_msgs");
    /*
     * 27, NOT 16 (corrected 0.73.0.0, audit W4-4): the mask length is
     * DIV_ROUND_UP(num_event_codes, 8) (fweh.c:358) and the wcc/Apple
     * vendor branch declares BRCMF_WCC_E_LAST == 213 codes (wcc/core.c:14)
     * -- 27 bytes. A 16-byte set left bytes 16..26 of the firmware's mask
     * holding whatever the image's default was.
     */
    CHECK(APPLE_BCM_WIFI_EVENT_MASK_BYTES == 27u,
          "the mask is sized for the wcc vendor's 213 event codes");
    CHECK(op.payload_length == 11u + APPLE_BCM_WIFI_EVENT_MASK_BYTES,
          "the payload is the name plus the 27-byte bit array");
    mask = op.payload + 11;

#define BITSET(code) (((unsigned)mask[(code) / 8u] >> ((code) % 8u)) & 1u)
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_SET_SSID) == 1u, "SET_SSID(0) enabled");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_DEAUTH) == 1u,
          "DEAUTH(5) enabled (0.73.0.0, audit W4-4): the AP telling us to "
          "leave used to arrive only as a reasonless LINK-down");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_DEAUTH_IND) == 1u,
          "DEAUTH_IND(6) enabled");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_DISASSOC_IND) == 1u,
          "DISASSOC_IND(12) enabled");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_LINK) == 1u, "LINK(16) enabled");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_MIC_ERROR) == 1u,
          "MIC_ERROR(17) enabled (0.73.0.0): TKIP countermeasures need it");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_ROAM) == 1u,
          "ROAM(19) enabled (0.73.0.0): a firmware roam otherwise changes "
          "the BSSID under the stack silently");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_IF) == 1u,
          "IF(54) enabled, as brcmf_fweh_activate_events() always does");
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_ESCAN_RESULT) == 1u,
          "ESCAN_RESULT(69) enabled");

    /*
     * THE LANDMINE. brcmf_is_nonetwork() treats any PSK_SUP event whose
     * status is not FWSUP_COMPLETED as a connection failure, with no
     * use_fwsup guard. This driver runs the HOST supplicant for WPA2, so
     * the event stays disabled and the question cannot arise.
     */
    CHECK(BITSET(APPLE_BCM_WIFI_EVENT_PSK_SUP) == 0u,
          "PSK_SUP(46) is NOT enabled -- it is the firmware supplicant's "
          "event and this driver uses the host supplicant");

    /* Nothing else is enabled: an event with no handler costs a posted
     * buffer, a ring entry and a poll tick, and buys nothing. */
    for (i = 0; i < APPLE_BCM_WIFI_EVENT_MASK_BYTES * 8u; i++)
        if (BITSET(i))
            set++;
    CHECK(set == 9u, "exactly nine events are enabled and no others");
#undef BITSET
}

static void
TestEventMaskExtOp(void)
{
    struct apple_bcm_wifi_iovar_op plain;
    struct apple_bcm_wifi_iovar_op ext;
    const uint8_t *body;
    const size_t nameLen = sizeof("event_msgs_ext"); /* 15, includes NUL */

    memset(&plain, 0, sizeof(plain));
    memset(&ext, 0, sizeof(ext));
    CHECK(AppleBcmWifiBuildEventMaskOp(&plain) == 1, "the plain mask builds");
    CHECK(AppleBcmWifiBuildEventMaskExtOp(&ext) == 1, "the ext mask builds");

    /*
     * struct brcmf_eventmsgs_ext_le (fwil_types.h:1577-1583), as the SET
     * path fills it (fweh.c:524-533): version 1, command SET_MASK (3),
     * len = mask bytes, maxgetsize 0 (a GET-side field the SET leaves at
     * the kzalloc zero), then the mask.
     */
    CHECK(ext.command == APPLE_BCM_WIFI_C_SET_VAR, "ext is a SET_VAR iovar");
    CHECK(memcmp(ext.payload, "event_msgs_ext", nameLen) == 0,
          "the iovar is event_msgs_ext");
    CHECK(ext.payload_length ==
              nameLen + 4u + APPLE_BCM_WIFI_EVENT_MASK_BYTES,
          "the ext payload is name + 4-byte header + the 27-byte mask");
    body = ext.payload + nameLen;
    CHECK(body[0] == 1u, "version == EVENTMSGS_VER (1)");
    CHECK(body[1] == 3u, "command == EVENTMSGS_SET_MASK (3)");
    CHECK(body[2] == APPLE_BCM_WIFI_EVENT_MASK_BYTES,
          "len names the mask length");
    CHECK(body[3] == 0u, "maxgetsize is 0 on the SET path");

    /* The bits must be IDENTICAL to the plain form: two framings, one
     * policy. */
    CHECK(memcmp(body + 4, plain.payload + sizeof("event_msgs"),
                 APPLE_BCM_WIFI_EVENT_MASK_BYTES) == 0,
          "the ext mask bits equal the plain mask bits exactly");
}

static void
TestCountryIovarCodec(void)
{
    struct apple_bcm_wifi_iovar_op op;
    struct apple_bcm_wifi_country parsed;
    static const uint8_t expectedDe[20] = {
        'c', 'o', 'u', 'n', 't', 'r', 'y', 0,
        'D', 'E', 0,   0,
        0,   0,   0,   0,
        'D', 'E', 0,   0,
    };
    static const uint8_t expectedJpNeg1[20] = {
        'c', 'o', 'u', 'n', 't', 'r', 'y', 0,
        'J', 'P', 0,   0,
        0xff, 0xff, 0xff, 0xff,
        'J', 'P', 0,   0,
    };

    CHECK(AppleBcmWifiBuildCountrySetOp(&op, "DE", 0) == 1,
          "DE rev=0 builds cleanly");
    CHECK(op.command == APPLE_BCM_WIFI_C_SET_VAR,
          "country op uses C_SET_VAR");
    CHECK(op.payload_length == sizeof(expectedDe),
          "country SET payload is 8B name + 12B brcmf_fil_country_le");
    CHECK(memcmp(op.payload, expectedDe, sizeof(expectedDe)) == 0,
          "DE rev=0 wire layout matches brcmf_fil_country_le");

    CHECK(AppleBcmWifiBuildCountrySetOp(&op, "JP", -1) == 1,
          "JP rev=-1 builds cleanly");
    CHECK(memcmp(op.payload, expectedJpNeg1, sizeof(expectedJpNeg1)) == 0,
          "JP rev=-1 encodes little-endian 0xffffffff");

    /* Invalid / placeholder / lowercase / NULL must all be refused. */
    CHECK(AppleBcmWifiBuildCountrySetOp(&op, "00", 0) == 0, "00 refused");
    CHECK(AppleBcmWifiBuildCountrySetOp(&op, "XX", 0) == 0, "XX refused");
    CHECK(AppleBcmWifiBuildCountrySetOp(&op, "XZ", 0) == 0, "XZ refused");
    CHECK(AppleBcmWifiBuildCountrySetOp(&op, "ZZ", 0) == 0, "ZZ refused");
    CHECK(AppleBcmWifiBuildCountrySetOp(&op, "de", 0) == 0, "lowercase refused");
    CHECK(AppleBcmWifiBuildCountrySetOp(NULL, "US", 0) == 0, "NULL op refused");
    CHECK(AppleBcmWifiBuildCountrySetOp(&op, NULL, 0) == 0, "NULL alpha2 refused");

    /* Reply parsing: valid 12B reply and truncated < 12B refusal. */
    CHECK(AppleBcmWifiParseCountryReply(expectedJpNeg1 + 8, 12u, &parsed) == 1,
          "12B country reply parses");
    CHECK(parsed.country_abbrev[0] == 'J' && parsed.country_abbrev[1] == 'P' &&
              parsed.country_abbrev[2] == '\0' && parsed.country_abbrev[3] == '\0',
          "parsed country_abbrev matches JP");
    CHECK(parsed.ccode[0] == 'J' && parsed.ccode[1] == 'P' &&
              parsed.ccode[2] == '\0' && parsed.ccode[3] == '\0',
          "parsed ccode matches JP");
    CHECK(parsed.rev == -1, "parsed negative rev=-1");
    CHECK(AppleBcmWifiParseCountryReply(expectedJpNeg1 + 8, 11u, &parsed) == 0,
          "truncated 11B country reply refused");
    CHECK(AppleBcmWifiParseCountryReply(NULL, 12u, &parsed) == 0,
          "NULL reply buffer refused");
}


int
main(void)
{
    TestOpenSequence();
    TestWpa2PskSequence();
    TestWpa3SaeSequenceWcc();
    TestWpa3SaeSequenceCyw();
    TestRejectsOverlongInputs();
    TestDisconnectOp();
    TestEventParseLink();
    TestEventRejectsWrongOui();
    TestEventRejectsWrongEtherType();
    TestEventRejectsTruncated();
    TestEventRejectsOversizedDatalen();
    TestHostSupplicantConnectSequence();
    TestAddCipherKeyOp();
    TestExtendedJoinLayout();
    TestExtendedJoinLayoutV1();
    TestJoinFallbackOp();
    TestConnectSequenceRsnIeAndMfp();
    TestConnectSequenceTransitionRsneBip();
    TestChanspecDecodeD11ac();
    TestChanspecDecodeD11n();
    TestChanspecListParse();
    TestEventMaskOp();
    TestEventMaskExtOp();
    TestCountryIovarCodec();

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmWifiProtocolTests: all tests passed\n");
    return 0;
}
