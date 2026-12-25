/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiScanCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

static uint16_t
ReadLe16(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] | (uint16_t)((uint16_t)bytes[1] << 8));
}

static uint32_t
ReadLe32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void
WriteLe16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = (uint8_t)(value & 0xffu);
    bytes[1] = (uint8_t)((value >> 8) & 0xffu);
}

static void
WriteLe32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)(value & 0xffu);
    bytes[1] = (uint8_t)((value >> 8) & 0xffu);
    bytes[2] = (uint8_t)((value >> 16) & 0xffu);
    bytes[3] = (uint8_t)((value >> 24) & 0xffu);
}

static int
AllZero(const uint8_t *bytes, size_t length)
{
    size_t i;

    for (i = 0; i < length; i++) {
        if (bytes[i] != 0u) {
            return 0;
        }
    }
    return 1;
}

/*
 * ======================================================================
 * A. Escan request layout.
 *
 * Every offset asserted below is justified against the reference tree:
 *
 *   struct brcmf_escan_params_le                fwil_types.h:566-576
 *     +0  __le32 version                        fwil_types.h:567
 *     +4  __le16 action                         fwil_types.h:568
 *     +6  __le16 sync_id                        fwil_types.h:569
 *     +8  union { struct brcmf_scan_params_le }  fwil_types.h:570-575
 *
 *   struct brcmf_scan_params_le                 fwil_types.h:405-439
 *     +0  struct brcmf_ssid_le ssid_le          fwil_types.h:406
 *           +0 __le32 SSID_len                  fwil_types.h:395
 *           +4 u8     SSID[32]                  fwil_types.h:396
 *     +36 u8     bssid[6]                       fwil_types.h:407
 *     +42 s8     bss_type                       fwil_types.h:408
 *     +43 u8     scan_type                      fwil_types.h:411
 *     +44 __le32 nprobes                        fwil_types.h:412
 *     +48 __le32 active_time                    fwil_types.h:413
 *     +52 __le32 passive_time                   fwil_types.h:416
 *     +56 __le32 home_time                      fwil_types.h:419
 *     +60 __le32 channel_num                    fwil_types.h:422
 *     +64 __le16 channel_list[]                 fwil_types.h:438
 *
 * so, absolutely, +44 bssid, +50 bss_type, +51 scan_type, +52 nprobes,
 * +56 active_time, +60 passive_time, +64 home_time, +68 channel_num,
 * +72 channel_list. The SSID array lands at roundup(72 + 2*n_channels, 4),
 * fwil_types.h:429-433 and scan_param.c:140,153-156.
 * ======================================================================
 */

/*
 * One SSID, three channels. 72 fixed bytes + 6 channel bytes + 2 pad =
 * 80, then one 36-byte brcmf_ssid_le => 116 bytes total.
 */
static const uint8_t g_expectedOneSsidThreeChannels[116] = {
    /* +0  escan version = BRCMF_ESCAN_REQ_VERSION (fwil_types.h:81) */
    0x01, 0x00, 0x00, 0x00,
    /* +4  action = WL_ESCAN_ACTION_START (cfg80211.h:52) */
    0x01, 0x00,
    /* +6  sync_id = 0x1234 */
    0x34, 0x12,
    /* +8  ssid_le.SSID_len -- always zero, see the header note */
    0x00, 0x00, 0x00, 0x00,
    /* +12 ssid_le.SSID[32] */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /* +44 bssid -- broadcast, from eth_broadcast_addr (scan_param.c:19) */
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    /* +50 bss_type = DOT11_BSSTYPE_ANY (fwil_types.h:80) */
    0x02,
    /* +51 scan_type = BRCMF_SCANTYPE_ACTIVE (fwil_types.h:61) */
    0x00,
    /* +52 nprobes = -1 (scan_param.c:22) */
    0xff, 0xff, 0xff, 0xff,
    /* +56 active_time = -1 (scan_param.c:23) */
    0xff, 0xff, 0xff, 0xff,
    /* +60 passive_time = -1 (scan_param.c:24) */
    0xff, 0xff, 0xff, 0xff,
    /* +64 home_time = -1 (scan_param.c:25) */
    0xff, 0xff, 0xff, 0xff,
    /* +68 channel_num = (1 << 16) | 3 (scan_param.c:167-169) */
    0x03, 0x00, 0x01, 0x00,
    /* +72 channel_list: 0x1001, 0x1006, 0xd024 */
    0x01, 0x10, 0x06, 0x10, 0x24, 0xd0,
    /* +78 two bytes of s32 alignment padding (fwil_types.h:429-433) */
    0x00, 0x00,
    /* +80 brcmf_ssid_le[0].SSID_len = 3 */
    0x03, 0x00, 0x00, 0x00,
    /* +84 brcmf_ssid_le[0].SSID = "Net" then 29 zero bytes */
    0x4e, 0x65, 0x74, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static void
TestEscanRequestByteExact(void)
{
    struct apple_bcm_wifi_scan_request request;
    uint8_t buffer[APPLE_BCM_WIFI_ESCAN_REQUEST_MAX_BYTES];
    size_t n;

    memset(&request, 0, sizeof(request));
    request.sync_id = 0x1234u;
    request.active = 1u;
    request.ssid_count = 1u;
    request.ssids[0].length = 3u;
    memcpy(request.ssids[0].ssid, "Net", 3);
    request.channel_count = 3u;
    request.channels[0] = 0x1001u; /* 2.4 GHz channel 1, 20 MHz  */
    request.channels[1] = 0x1006u; /* 2.4 GHz channel 6, 20 MHz  */
    request.channels[2] = 0xd024u; /* 5 GHz channel 36, 20 MHz   */

    memset(buffer, 0xa5, sizeof(buffer));
    n = AppleBcmWifiBuildEscanRequest(&request, buffer, sizeof(buffer));

    CHECK(n == sizeof(g_expectedOneSsidThreeChannels),
          "1 SSID + 3 channels is 72 fixed + 8 padded channel bytes + 36 "
          "SSID bytes = 116");
    if (n != sizeof(g_expectedOneSsidThreeChannels)) {
        return;
    }
    CHECK(memcmp(buffer, g_expectedOneSsidThreeChannels, n) == 0,
          "escan request matches the expected byte string exactly");

    /* Field-by-field, so a mismatch names the field rather than the blob. */
    CHECK(ReadLe32(buffer + 0) == APPLE_BCM_WIFI_ESCAN_VERSION,
          "+0 version = 1 (BRCMF_ESCAN_REQ_VERSION, fwil_types.h:81)");
    CHECK(ReadLe16(buffer + 4) == APPLE_BCM_WIFI_ESCAN_ACTION_START,
          "+4 action = WL_ESCAN_ACTION_START (cfg80211.h:52)");
    CHECK(ReadLe16(buffer + 6) == 0x1234u, "+6 sync_id echoed verbatim");
    CHECK(ReadLe32(buffer + 8) == 0u && AllZero(buffer + 12, 32),
          "+8 fixed ssid_le stays zero (scan_param.c never writes it)");
    CHECK(memcmp(buffer + 44, "\xff\xff\xff\xff\xff\xff", 6) == 0,
          "+44 bssid defaults to broadcast (scan_param.c:19)");
    CHECK(buffer[50] == APPLE_BCM_WIFI_DOT11_BSSTYPE_ANY,
          "+50 bss_type = DOT11_BSSTYPE_ANY (fwil_types.h:80)");
    CHECK(buffer[51] == APPLE_BCM_WIFI_SCANTYPE_ACTIVE,
          "+51 scan_type = ACTIVE for an active request");
    CHECK(ReadLe32(buffer + 52) == 0xffffffffu, "+52 nprobes = -1");
    CHECK(ReadLe32(buffer + 56) == 0xffffffffu, "+56 active_time = -1");
    CHECK(ReadLe32(buffer + 60) == 0xffffffffu, "+60 passive_time = -1");
    CHECK(ReadLe32(buffer + 64) == 0xffffffffu, "+64 home_time = -1");
    CHECK(ReadLe32(buffer + 68) == 0x00010003u,
          "+68 channel_num packs nssid=1 high, nchannels=3 low");
    CHECK(ReadLe16(buffer + 72) == 0x1001u, "+72 channel_list[0]");
    CHECK(ReadLe16(buffer + 74) == 0x1006u, "+74 channel_list[1]");
    CHECK(ReadLe16(buffer + 76) == 0xd024u, "+76 channel_list[2]");
    CHECK(ReadLe16(buffer + 78) == 0u,
          "+78 the odd-channel-count pad is zero, not the next SSID");
    CHECK(ReadLe32(buffer + 80) == 3u, "+80 ssid[0].SSID_len = 3");
    CHECK(memcmp(buffer + 84, "Net", 3) == 0, "+84 ssid[0].SSID = \"Net\"");
    CHECK(AllZero(buffer + 87, 29), "ssid[0].SSID is zero-padded to 32");

    /* Nothing was written past the returned length. */
    CHECK(buffer[n] == 0xa5u, "the builder writes exactly its return value");
}

static void
TestEscanRequestWildcardNoSsidNoChannel(void)
{
    struct apple_bcm_wifi_scan_request request;
    uint8_t buffer[APPLE_BCM_WIFI_ESCAN_REQUEST_MAX_BYTES];
    size_t n;

    memset(&request, 0, sizeof(request));
    request.sync_id = 0x0001u;
    request.active = 0u; /* passive */

    memset(buffer, 0xa5, sizeof(buffer));
    n = AppleBcmWifiBuildEscanRequest(&request, buffer, sizeof(buffer));

    CHECK(n == APPLE_BCM_WIFI_ESCAN_CHANNEL_LIST_OFFSET,
          "a wildcard scan with no channels is exactly the 72 fixed bytes");
    CHECK(memcmp(buffer + 44, "\xff\xff\xff\xff\xff\xff", 6) == 0,
          "an all-zero request BSSID becomes the broadcast wildcard");
    CHECK(buffer[51] == APPLE_BCM_WIFI_SCANTYPE_PASSIVE,
          "active == 0 selects BRCMF_SCANTYPE_PASSIVE (fwil_types.h:62)");
    CHECK(ReadLe32(buffer + 68) == 0u,
          "channel_num == 0 means 'firmware default, all channels' "
          "(fwil_types.h:424-426)");
    CHECK(ReadLe32(buffer + 8) == 0u && AllZero(buffer + 12, 32),
          "the fixed ssid_le is the wildcard SSID (fwil_types.h:434-436)");
    CHECK(buffer[n] == 0xa5u, "nothing written past the 72nd byte");
}

static void
TestEscanRequestExplicitBssid(void)
{
    struct apple_bcm_wifi_scan_request request;
    uint8_t buffer[APPLE_BCM_WIFI_ESCAN_REQUEST_MAX_BYTES];
    static const uint8_t bssid[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};

    memset(&request, 0, sizeof(request));
    request.active = 1u;
    memcpy(request.bssid, bssid, 6);

    CHECK(AppleBcmWifiBuildEscanRequest(&request, buffer, sizeof(buffer)) ==
              APPLE_BCM_WIFI_ESCAN_CHANNEL_LIST_OFFSET,
          "a directed scan is still 72 bytes");
    CHECK(memcmp(buffer + 44, bssid, 6) == 0,
          "a non-zero request BSSID is copied verbatim to +44");
}

static void
TestEscanRequestNoChannelsWithSsids(void)
{
    struct apple_bcm_wifi_scan_request request;
    uint8_t buffer[APPLE_BCM_WIFI_ESCAN_REQUEST_MAX_BYTES];
    size_t n;

    memset(&request, 0, sizeof(request));
    request.active = 1u;
    request.ssid_count = 2u;
    request.ssids[0].length = 4u;
    memcpy(request.ssids[0].ssid, "AAAA", 4);
    request.ssids[1].length = 1u;
    request.ssids[1].ssid[0] = 'B';

    n = AppleBcmWifiBuildEscanRequest(&request, buffer, sizeof(buffer));

    CHECK(n == 72u + (2u * APPLE_BCM_WIFI_SSID_LE_BYTES),
          "no channels means the SSID array starts at +72 with no padding");
    CHECK(ReadLe32(buffer + 68) == 0x00020000u,
          "channel_num is nssid=2 in the high half and 0 channels in the low");
    CHECK(ReadLe32(buffer + 72) == 4u && memcmp(buffer + 76, "AAAA", 4) == 0,
          "ssid[0] sits at +72 when the channel list is empty");
    CHECK(ReadLe32(buffer + 108) == 1u && buffer[112] == 'B',
          "ssid[1] sits 36 bytes later at +108");
}

static void
TestChannelNumPackingAndSsidPlacement(void)
{
    struct apple_bcm_wifi_scan_request request;
    uint8_t buffer[APPLE_BCM_WIFI_ESCAN_REQUEST_MAX_BYTES];
    size_t n;
    size_t i;

    memset(&request, 0, sizeof(request));
    request.active = 1u;
    request.ssid_count = 4u;
    for (i = 0; i < 4u; i++) {
        request.ssids[i].length = 1u;
        request.ssids[i].ssid[0] = (uint8_t)('W' + (int)i);
    }
    request.channel_count = 5u;
    for (i = 0; i < 5u; i++) {
        request.channels[i] = (uint16_t)(0x1001u + i);
    }

    n = AppleBcmWifiBuildEscanRequest(&request, buffer, sizeof(buffer));

    /* 5 channels = 10 bytes, rounded up to 12; SSIDs therefore at +84. */
    CHECK(n == 72u + 12u + (4u * 36u),
          "5 channels round up to 12 bytes before 4 SSID entries");
    CHECK(ReadLe32(buffer + 68) == ((4u << 16) | 5u),
          "channel_num high half is the SSID count, low half the channel "
          "count (BRCMF_SCAN_PARAMS_NSSID_SHIFT 16, fwil_types.h:57)");
    CHECK((ReadLe32(buffer + 68) >> 16) == 4u,
          "high 16 bits decode back to 4 SSIDs");
    CHECK((ReadLe32(buffer + 68) & APPLE_BCM_WIFI_SCAN_COUNT_MASK) == 5u,
          "low 16 bits decode back to 5 channels");

    for (i = 0; i < 5u; i++) {
        CHECK(ReadLe16(buffer + 72 + (i * 2u)) == (uint16_t)(0x1001u + i),
              "channel list is contiguous from +72");
    }
    CHECK(ReadLe16(buffer + 82) == 0u, "the 2-byte alignment pad is zero");

    /* The SSIDs are AFTER the channel list, not before it. */
    for (i = 0; i < 4u; i++) {
        const uint8_t *entry = buffer + 84u + (i * 36u);

        CHECK(ReadLe32(entry) == 1u, "ssid[i].SSID_len == 1");
        CHECK(entry[4] == (uint8_t)('W' + (int)i),
              "ssid[i] body follows the channel list and its pad");
    }
    CHECK(84u > 72u + (5u * 2u),
          "the first SSID begins strictly after the last chanspec");
}

static void
TestEscanRequestRejections(void)
{
    struct apple_bcm_wifi_scan_request request;
    uint8_t buffer[APPLE_BCM_WIFI_ESCAN_REQUEST_MAX_BYTES];

    memset(&request, 0, sizeof(request));
    request.active = 1u;

    CHECK(AppleBcmWifiBuildEscanRequest(NULL, buffer, sizeof(buffer)) == 0,
          "a NULL request is refused");
    CHECK(AppleBcmWifiBuildEscanRequest(&request, NULL, sizeof(buffer)) == 0,
          "a NULL buffer is refused");
    CHECK(AppleBcmWifiBuildEscanRequest(&request, buffer, 71u) == 0,
          "a buffer one byte short of the fixed portion is refused");

    request.sync_id = 0x10000u;
    CHECK(AppleBcmWifiBuildEscanRequest(&request, buffer, sizeof(buffer)) == 0,
          "a sync_id that will not fit the __le16 field is refused");
    request.sync_id = 0u;

    request.ssid_count = (uint8_t)(APPLE_BCM_WIFI_SCAN_MAX_SSIDS + 1u);
    CHECK(AppleBcmWifiBuildEscanRequest(&request, buffer, sizeof(buffer)) == 0,
          "more SSIDs than the array holds is refused");
    request.ssid_count = 1u;

    request.ssids[0].length = 33u;
    CHECK(AppleBcmWifiBuildEscanRequest(&request, buffer, sizeof(buffer)) == 0,
          "an SSID longer than 32 bytes is refused");
    request.ssids[0].length = 0u;

    request.channel_count = (uint16_t)(APPLE_BCM_WIFI_SCAN_MAX_CHANNELS + 1u);
    CHECK(AppleBcmWifiBuildEscanRequest(&request, buffer, sizeof(buffer)) == 0,
          "more channels than the array holds is refused");

    request.channel_count = 2u;
    request.channels[0] = 0x1001u;
    request.channels[1] = 0x0000u;
    CHECK(AppleBcmWifiBuildEscanRequest(&request, buffer, sizeof(buffer)) == 0,
          "a zero chanspec (channel 0 exists in no band) is refused");

    request.channels[1] = 0x1006u;
    CHECK(AppleBcmWifiBuildEscanRequest(&request, buffer, 111u) == 0,
          "a buffer one byte short of the total is refused");
    CHECK(AppleBcmWifiBuildEscanRequest(&request, buffer, 112u) == 112u,
          "a buffer of exactly the total is accepted");
}

static void
TestEscanRequestMaxSize(void)
{
    struct apple_bcm_wifi_scan_request request;
    uint8_t buffer[APPLE_BCM_WIFI_ESCAN_REQUEST_MAX_BYTES];
    size_t i;

    memset(&request, 0, sizeof(request));
    request.active = 1u;
    request.ssid_count = APPLE_BCM_WIFI_SCAN_MAX_SSIDS;
    for (i = 0; i < APPLE_BCM_WIFI_SCAN_MAX_SSIDS; i++) {
        request.ssids[i].length = 32u;
        memset(request.ssids[i].ssid, 'z', 32);
    }
    request.channel_count = APPLE_BCM_WIFI_SCAN_MAX_CHANNELS;
    for (i = 0; i < APPLE_BCM_WIFI_SCAN_MAX_CHANNELS; i++) {
        request.channels[i] = (uint16_t)(0x1001u + (i & 0x0du));
    }

    CHECK(AppleBcmWifiBuildEscanRequest(&request, buffer, sizeof(buffer)) ==
              APPLE_BCM_WIFI_ESCAN_REQUEST_MAX_BYTES,
          "the worst-case request fits APPLE_BCM_WIFI_ESCAN_REQUEST_MAX_BYTES "
          "exactly");
}

/*
 * ======================================================================
 * A1. The VERSIONED builder (0.73.0.0, audit W4-3).
 *
 * The version is negotiated ("scan_ver" iovar major, feature.c:393-401),
 * not hardcoded. v1 through the versioned entry must be byte-identical to
 * the legacy wrapper; v2 is brcmf_scan_params_v2_le (fwil_types.h:441-481)
 * -- an 8-byte version/length prologue and a __le32 scan_type shift every
 * field after the escan header 8 bytes down.
 * ======================================================================
 */
static void
TestEscanRequestVersionedDispatch(void)
{
    struct apple_bcm_wifi_scan_request request;
    uint8_t legacy[APPLE_BCM_WIFI_ESCAN_REQUEST_ANY_MAX_BYTES];
    uint8_t versioned[APPLE_BCM_WIFI_ESCAN_REQUEST_ANY_MAX_BYTES];
    size_t nLegacy;
    size_t nVersioned;

    memset(&request, 0, sizeof(request));
    request.sync_id = 0x1234u;
    request.active = 1u;
    request.ssid_count = 1u;
    request.ssids[0].length = 3u;
    memcpy(request.ssids[0].ssid, "Net", 3);
    request.channel_count = 3u;
    request.channels[0] = 0x1001u;
    request.channels[1] = 0x1006u;
    request.channels[2] = 0xd024u;

    nLegacy = AppleBcmWifiBuildEscanRequest(&request, legacy, sizeof(legacy));
    nVersioned = AppleBcmWifiBuildEscanRequestVersioned(
        &request, APPLE_BCM_WIFI_ESCAN_VERSION, versioned, sizeof(versioned));
    CHECK(nLegacy != 0 && nLegacy == nVersioned,
          "the legacy wrapper and the versioned builder at v1 agree on size");
    CHECK(memcmp(legacy, versioned, nLegacy) == 0,
          "the legacy wrapper IS the versioned builder pinned to v1 -- "
          "byte-identical output");

    CHECK(AppleBcmWifiBuildEscanRequestVersioned(&request, 0u, versioned,
                                                 sizeof(versioned)) == 0,
          "scan version 0 (never negotiated) is refused, not defaulted");
    /*
     * v3 is byte-identical to v2 in layout, so it builds -- and to the same
     * size as v2, differing only in the stamped version word. This is the
     * J414s firmware's reported scan version; refusing it was every scan
     * refused by name (event_count 0, zero networks) on hardware.
     */
    {
        uint8_t asV2[APPLE_BCM_WIFI_ESCAN_REQUEST_ANY_MAX_BYTES];
        uint8_t asV3[APPLE_BCM_WIFI_ESCAN_REQUEST_ANY_MAX_BYTES];
        size_t n2 = AppleBcmWifiBuildEscanRequestVersioned(
            &request, APPLE_BCM_WIFI_ESCAN_VERSION_V2, asV2, sizeof(asV2));
        size_t n3 = AppleBcmWifiBuildEscanRequestVersioned(
            &request, APPLE_BCM_WIFI_ESCAN_VERSION_V3, asV3, sizeof(asV3));
        CHECK(n3 != 0 && n3 == n2,
              "scan version 3 builds, to the same size as v2");
        /* The escan header version word (+0, __le32) is 3, not 2. */
        CHECK(n3 != 0 && asV3[0] == 3u && asV3[1] == 0u,
              "v3 stamps escan header version 3");
        /* The params-body version prologue (+8, __le16) is 3, not 2. */
        CHECK(n3 != 0 && asV3[8] == 3u && asV3[9] == 0u,
              "v3 stamps params-body version 3");
        /* Everything after those two version words is identical to v2 -- the
         * ssid_type byte (v2's PAD) stays 0, so the bodies match from +10 on. */
        CHECK(n3 == n2 && memcmp(asV3 + 10, asV2 + 10, n3 - 10) == 0,
              "v3 body is v2's body verbatim apart from the version words");
    }
    CHECK(AppleBcmWifiBuildEscanRequestVersioned(&request, 4u, versioned,
                                                 sizeof(versioned)) == 0,
          "scan version 4 is still refused -- it adds scan_type_ext");
}

static void
TestEscanRequestV2ByteExact(void)
{
    struct apple_bcm_wifi_scan_request request;
    uint8_t buffer[APPLE_BCM_WIFI_ESCAN_REQUEST_ANY_MAX_BYTES];
    size_t n;

    memset(&request, 0, sizeof(request));
    request.sync_id = 0x1234u;
    request.active = 1u;
    request.ssid_count = 1u;
    request.ssids[0].length = 3u;
    memcpy(request.ssids[0].ssid, "Net", 3);
    request.channel_count = 3u;
    request.channels[0] = 0x1001u;
    request.channels[1] = 0x1006u;
    request.channels[2] = 0xd024u;

    memset(buffer, 0xa5, sizeof(buffer));
    n = AppleBcmWifiBuildEscanRequestVersioned(
        &request, APPLE_BCM_WIFI_ESCAN_VERSION_V2, buffer, sizeof(buffer));

    /* 8 header + 72 fixed + 6 channels + 2 pad + 36 ssid = 124. */
    CHECK(n == 124u,
          "1 SSID + 3 channels under v2 is 80 fixed + 8 padded channel "
          "bytes + 36 SSID bytes = 124");
    if (n != 124u) {
        return;
    }

    /* The escan header: version echoes the NEGOTIATED version
     * (cfg80211.c:1135), not a hardcoded 1. */
    CHECK(ReadLe32(buffer + 0) == 2u, "+0 escan header version = 2");
    CHECK(ReadLe16(buffer + 4) == APPLE_BCM_WIFI_ESCAN_ACTION_START,
          "+4 action = WL_ESCAN_ACTION_START");
    CHECK(ReadLe16(buffer + 6) == 0x1234u, "+6 sync_id echoed verbatim");

    /* The v2 params body, offsets relative to the whole payload (+8). */
    CHECK(ReadLe16(buffer + 8) == 2u,
          "+8 params version = BRCMF_SCAN_PARAMS_VERSION_V2");
    CHECK(ReadLe16(buffer + 10) == 116u,
          "+10 params length = the whole 116-byte body, escan header "
          "excluded (scan_param.c:246)");
    CHECK(ReadLe32(buffer + 12) == 0u && AllZero(buffer + 16, 32),
          "+12 fixed ssid_le stays zero");
    CHECK(memcmp(buffer + 48, "\xff\xff\xff\xff\xff\xff", 6) == 0,
          "+48 bssid defaults to broadcast");
    CHECK(buffer[54] == APPLE_BCM_WIFI_DOT11_BSSTYPE_ANY,
          "+54 bss_type = DOT11_BSSTYPE_ANY");
    CHECK(buffer[55] == 0u, "+55 is the v2 PAD byte, zero");
    CHECK(ReadLe32(buffer + 56) == APPLE_BCM_WIFI_SCANTYPE_ACTIVE,
          "+56 scan_type is a __le32 in v2 (fwil_types.h:451), not the v1 "
          "u8 at +51");
    CHECK(ReadLe32(buffer + 60) == 0xffffffffu, "+60 nprobes = -1");
    CHECK(ReadLe32(buffer + 64) == 0xffffffffu, "+64 active_time = -1");
    CHECK(ReadLe32(buffer + 68) == 0xffffffffu, "+68 passive_time = -1");
    CHECK(ReadLe32(buffer + 72) == 0xffffffffu, "+72 home_time = -1");
    CHECK(ReadLe32(buffer + 76) == 0x00010003u,
          "+76 channel_num packs nssid=1 high, nchannels=3 low");
    CHECK(ReadLe16(buffer + 80) == 0x1001u, "+80 channel_list[0]");
    CHECK(ReadLe16(buffer + 82) == 0x1006u, "+82 channel_list[1]");
    CHECK(ReadLe16(buffer + 84) == 0xd024u, "+84 channel_list[2]");
    CHECK(ReadLe16(buffer + 86) == 0u, "+86 the odd-count pad is zero");
    CHECK(ReadLe32(buffer + 88) == 3u, "+88 ssid[0].SSID_len = 3");
    CHECK(memcmp(buffer + 92, "Net", 3) == 0, "+92 ssid[0].SSID");
    CHECK(buffer[n] == 0xa5u, "the builder writes exactly its return value");

    /* The v2 passive form flips the wide scan_type. */
    request.active = 0u;
    n = AppleBcmWifiBuildEscanRequestVersioned(
        &request, APPLE_BCM_WIFI_ESCAN_VERSION_V2, buffer, sizeof(buffer));
    CHECK(n == 124u && ReadLe32(buffer + 56) == APPLE_BCM_WIFI_SCANTYPE_PASSIVE,
          "passive under v2 writes SCANTYPE_PASSIVE into the __le32 slot");
}

static void
TestEscanRequestV2Wildcard(void)
{
    struct apple_bcm_wifi_scan_request request;
    uint8_t buffer[APPLE_BCM_WIFI_ESCAN_REQUEST_ANY_MAX_BYTES];
    size_t n;

    memset(&request, 0, sizeof(request));
    request.sync_id = 0x0001u;
    request.active = 1u;

    memset(buffer, 0xa5, sizeof(buffer));
    n = AppleBcmWifiBuildEscanRequestVersioned(
        &request, APPLE_BCM_WIFI_ESCAN_VERSION_V2, buffer, sizeof(buffer));

    CHECK(n == APPLE_BCM_WIFI_ESCAN_V2_CHANNEL_LIST_OFFSET,
          "a v2 wildcard scan is exactly the 80 fixed bytes");
    CHECK(ReadLe16(buffer + 10) ==
              APPLE_BCM_WIFI_SCAN_PARAMS_V2_FIXED_BYTES,
          "the wildcard's length field is the 72-byte fixed body");
    CHECK(ReadLe32(buffer + 76) == 0u,
          "channel_num == 0 means firmware-default channels");
    CHECK(buffer[n] == 0xa5u, "nothing written past the 80th byte");
}

/*
 * ======================================================================
 * A2. The scan abort (rewritten 0.73.0.0, audit W4-6).
 *
 * The abort is NOT an escan iovar: brcmf_notify_escan_complete's fw_abort
 * arm (cfg80211.c:869-878) sends the version's request==NULL scan-params
 * body -- default parameters, channel_num 1, channel_list[0] == -1, no
 * escan header -- as the direct BRCMF_C_SCAN command. The pre-0.73 builder
 * emitted escan framing with WL_ESCAN_ACTION_ABORT, an action the
 * reference defines (cfg80211.h:54) and never sends.
 * ======================================================================
 */
static void
TestScanAbortV1(void)
{
    uint8_t buffer[APPLE_BCM_WIFI_ESCAN_REQUEST_ANY_MAX_BYTES];
    size_t n;

    memset(buffer, 0xa5, sizeof(buffer));
    n = AppleBcmWifiBuildScanAbort(APPLE_BCM_WIFI_ESCAN_VERSION, buffer,
                                   sizeof(buffer));

    CHECK(n == APPLE_BCM_WIFI_SCAN_ABORT_V1_BYTES,
          "the v1 abort payload is the 64 fixed params bytes plus the "
          "2-byte sentinel -- NO 8-byte escan header");
    /* The v1 params body has NO version field: +0 is the wildcard ssid_le,
     * all zero. An escan header here (version le32 == 1) would put 0x01 at
     * +0, which is exactly the regression this pins against. */
    CHECK(ReadLe32(buffer + 0) == 0u && AllZero(buffer + 4, 32),
          "the body starts with the zero ssid_le -- no escan header, no "
          "action, no sync_id");
    CHECK(memcmp(buffer + 36, "\xff\xff\xff\xff\xff\xff", 6) == 0,
          "abort uses the broadcast BSSID default (scan_param.c:19)");
    CHECK(buffer[42] == APPLE_BCM_WIFI_DOT11_BSSTYPE_ANY,
          "abort keeps bss_type = DOT11_BSSTYPE_ANY");
    CHECK(buffer[43] == 0u,
          "scan_type stays 0 -- the abort arm never assigns it");
    CHECK(ReadLe32(buffer + 44) == 0xffffffffu &&
              ReadLe32(buffer + 48) == 0xffffffffu &&
              ReadLe32(buffer + 52) == 0xffffffffu &&
              ReadLe32(buffer + 56) == 0xffffffffu,
          "abort keeps the -1 dwell-time defaults (scan_param.c:22-25)");
    CHECK(ReadLe32(buffer + 60) == 1u,
          "abort sets channel_num = 1 (scan_param.c:128)");
    CHECK(ReadLe16(buffer + 64) == 0xffffu,
          "abort sets channel_list[0] = -1, the stop sentinel "
          "(scan_param.c:129)");
    CHECK(buffer[n] == 0xa5u,
          "the sentinel is INSIDE the reported length (v2 arithmetic on "
          "purpose, scan_param.c:203 -- v1's own under-report at :126-131 "
          "would truncate the whole point of the message)");

    CHECK(AppleBcmWifiBuildScanAbort(APPLE_BCM_WIFI_ESCAN_VERSION, buffer,
                                     APPLE_BCM_WIFI_SCAN_ABORT_V1_BYTES -
                                         1u) == 0,
          "a buffer one byte short of the abort payload is refused");
    CHECK(AppleBcmWifiBuildScanAbort(APPLE_BCM_WIFI_ESCAN_VERSION, NULL,
                                     sizeof(buffer)) == 0,
          "a NULL abort buffer is refused");
    CHECK(AppleBcmWifiBuildScanAbort(0u, buffer, sizeof(buffer)) == 0,
          "scan version 0 (never negotiated) is refused");
    CHECK(AppleBcmWifiBuildScanAbort(APPLE_BCM_WIFI_ESCAN_VERSION_V3, buffer,
                                     sizeof(buffer)) ==
              AppleBcmWifiBuildScanAbort(APPLE_BCM_WIFI_ESCAN_VERSION_V2, buffer,
                                         sizeof(buffer)),
          "scan version 3 aborts like v2 (same geometry)");
    CHECK(AppleBcmWifiBuildScanAbort(4u, buffer, sizeof(buffer)) == 0,
          "scan version 4 (not implemented) is refused");
}

static void
TestScanAbortV2(void)
{
    uint8_t buffer[APPLE_BCM_WIFI_ESCAN_REQUEST_ANY_MAX_BYTES];
    size_t n;

    memset(buffer, 0xa5, sizeof(buffer));
    n = AppleBcmWifiBuildScanAbort(APPLE_BCM_WIFI_ESCAN_VERSION_V2, buffer,
                                   sizeof(buffer));

    CHECK(n == APPLE_BCM_WIFI_SCAN_ABORT_V2_BYTES,
          "the v2 abort payload is the 72 fixed params bytes plus the "
          "sentinel");
    CHECK(ReadLe16(buffer + 0) == 2u,
          "v2 params version at +0 (fwil_types.h:442)");
    CHECK(ReadLe16(buffer + 2) == APPLE_BCM_WIFI_SCAN_ABORT_V2_BYTES,
          "the v2 length field counts the whole body INCLUDING the "
          "sentinel (scan_param.c:203-206)");
    CHECK(memcmp(buffer + 40, "\xff\xff\xff\xff\xff\xff", 6) == 0,
          "v2 bssid at +40 is broadcast");
    CHECK(buffer[46] == APPLE_BCM_WIFI_DOT11_BSSTYPE_ANY,
          "v2 bss_type at +46");
    CHECK(ReadLe32(buffer + 48) == 0u,
          "v2 scan_type (now a __le32 at +48) stays 0");
    CHECK(ReadLe32(buffer + 52) == 0xffffffffu &&
              ReadLe32(buffer + 56) == 0xffffffffu &&
              ReadLe32(buffer + 60) == 0xffffffffu &&
              ReadLe32(buffer + 64) == 0xffffffffu,
          "v2 keeps the -1 dwell-time defaults at +52..+67");
    CHECK(ReadLe32(buffer + 68) == 1u, "v2 channel_num = 1 at +68");
    CHECK(ReadLe16(buffer + 72) == 0xffffu, "v2 sentinel at +72");
    CHECK(buffer[n] == 0xa5u, "nothing written past the reported length");
}

/*
 * ======================================================================
 * B. Chanspecs.
 * ======================================================================
 */

static void
CheckChanspecRoundTrip(uint32_t channel, uint32_t band, uint16_t expected,
                       const char *msg)
{
    uint16_t chanspec = AppleBcmWifiChanspecFromChannel(channel, band);
    uint32_t decodedChannel = 0;
    uint32_t decodedBand = 0;
    uint32_t decodedWidth = 0;

    CHECK(chanspec == expected, msg);
    CHECK(AppleBcmWifiChanspecDecode(chanspec, &decodedChannel, &decodedBand,
                                     &decodedWidth) == 1,
          "an encoded 20 MHz chanspec decodes");
    CHECK(decodedChannel == channel, "round-trips to the same channel");
    CHECK(decodedBand == band, "round-trips to the same band");
    CHECK(decodedWidth == 20u, "a channel_to_chanspec() chanspec is 20 MHz");
}

static void
TestChanspecRoundTrip(void)
{
    /* 20 MHz: channel | BW_20 (0x1000) | band, sideband forced to 0
     * (d11.c:79-80, brcmu_d11.h:94,102-105). */
    CheckChanspecRoundTrip(1u, 2u, 0x1001u, "2.4 GHz channel 1 => 0x1001");
    CheckChanspecRoundTrip(6u, 2u, 0x1006u, "2.4 GHz channel 6 => 0x1006");
    CheckChanspecRoundTrip(11u, 2u, 0x100bu, "2.4 GHz channel 11 => 0x100b");
    CheckChanspecRoundTrip(36u, 5u, 0xd024u, "5 GHz channel 36 => 0xd024");
    CheckChanspecRoundTrip(149u, 5u, 0xd095u, "5 GHz channel 149 => 0xd095");
    CheckChanspecRoundTrip(37u, 6u, 0x5025u, "6 GHz channel 37 => 0x5025");
}

static void
TestChanspecEncodeRejections(void)
{
    CHECK(AppleBcmWifiChanspecFromChannel(0u, 2u) == 0,
          "channel 0 has no chanspec");
    CHECK(AppleBcmWifiChanspecFromChannel(15u, 2u) == 0,
          "2.4 GHz stops at channel 14 (CH_MAX_2G_CHANNEL, brcmu_wifi.h:28)");
    CHECK(AppleBcmWifiChanspecFromChannel(256u, 5u) == 0,
          "the channel field is 8 bits (BRCMU_CHSPEC_CH_MASK, brcmu_d11.h:23)");
    CHECK(AppleBcmWifiChanspecFromChannel(234u, 6u) == 0,
          "6 GHz stops at channel 233");
    CHECK(AppleBcmWifiChanspecFromChannel(36u, 3u) == 0,
          "there is no 3 GHz band code");
}

static void
TestChanspecDecodeWidths(void)
{
    uint32_t channel = 0;
    uint32_t band = 0;
    uint32_t width = 0;

    /* 40 MHz, centre 38, control lower => 36 (CH_10MHZ_APART == 2,
     * brcmu_wifi.h:25; d11.c:162-170). */
    CHECK(AppleBcmWifiChanspecDecode(0xd826u, &channel, &band, &width) == 1,
          "0xd826 (5 GHz, BW_40, SB_L, centre 38) decodes");
    CHECK(channel == 36u && band == 5u && width == 40u,
          "BW_40 SB_L drops the control channel by 2");
    CHECK(AppleBcmWifiChanspecDecode(0xd926u, &channel, &band, &width) == 1,
          "0xd926 (BW_40, SB_U) decodes");
    CHECK(channel == 40u && width == 40u,
          "BW_40 SB_U raises the control channel by 2");

    /* 80 MHz, centre 42 (d11.c:177-200). */
    CHECK(AppleBcmWifiChanspecDecode(0xe02au, &channel, &band, &width) == 1,
          "0xe02a (BW_80, SB_LL, centre 42) decodes");
    CHECK(channel == 36u && width == 80u,
          "BW_80 SB_LL drops by CH_30MHZ_APART (6)");
    CHECK(AppleBcmWifiChanspecDecode(0xe32au, &channel, &band, &width) == 1,
          "0xe32a (BW_80, SB_UU) decodes");
    CHECK(channel == 48u && width == 80u,
          "BW_80 SB_UU raises by CH_30MHZ_APART (6)");

    /* 160 MHz, centre 50 (d11.c:201-236). */
    CHECK(AppleBcmWifiChanspecDecode(0xe832u, &channel, &band, &width) == 1,
          "0xe832 (BW_160, SB_LLL, centre 50) decodes");
    CHECK(channel == 36u && width == 160u,
          "BW_160 SB_LLL drops by CH_70MHZ_APART (14)");
    CHECK(AppleBcmWifiChanspecDecode(0xef32u, &channel, &band, &width) == 1,
          "0xef32 (BW_160, SB_UUU) decodes");
    CHECK(channel == 64u && width == 160u,
          "BW_160 SB_UUU raises by CH_70MHZ_APART (14)");
}

static void
TestChanspecDecodeRejections(void)
{
    uint32_t channel = 0xdeadbeefu;
    uint32_t band = 0xdeadbeefu;
    uint32_t width = 0xdeadbeefu;

    CHECK(AppleBcmWifiChanspecDecode(0x1000u, &channel, &band, &width) == 0,
          "channel 0 is refused");
    CHECK(AppleBcmWifiChanspecDecode(0x9006u, &channel, &band, &width) == 0,
          "the reserved 4G band code (brcmu_d11.h:103) is refused");
    CHECK(AppleBcmWifiChanspecDecode(0x0806u, &channel, &band, &width) == 0,
          "the 10 MHz bandwidth code is refused (decchspec WARNs on it)");
    CHECK(AppleBcmWifiChanspecDecode(0x3006u, &channel, &band, &width) == 0,
          "the 80+80 bandwidth code is refused");
    CHECK(AppleBcmWifiChanspecDecode(0x0006u, &channel, &band, &width) == 0,
          "the 320 MHz bandwidth code is refused");
    CHECK(AppleBcmWifiChanspecDecode(0xda26u, &channel, &band, &width) == 0,
          "a BW_40 sideband of 2 is not a legal 40 MHz sideband");
    CHECK(AppleBcmWifiChanspecDecode(0xe42au, &channel, &band, &width) == 0,
          "a BW_80 sideband of 4 is not a legal 80 MHz sideband");
    CHECK(AppleBcmWifiChanspecDecode(0x1801u, &channel, &band, &width) == 0,
          "a 40 MHz centre of channel 1 with SB_L would underflow to -1");

    CHECK(channel == 0xdeadbeefu && band == 0xdeadbeefu &&
              width == 0xdeadbeefu,
          "a refused decode writes nothing through its out pointers");

    /* NULL out pointers are all individually optional. */
    CHECK(AppleBcmWifiChanspecDecode(0x1006u, NULL, NULL, NULL) == 1,
          "decoding purely for validity needs no out pointers");
}

static void
TestChannelToFrequency(void)
{
    CHECK(AppleBcmWifiChannelToFrequencyMhz(1u, 2u) == 2412u, "2.4 GHz ch 1");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(6u, 2u) == 2437u, "2.4 GHz ch 6");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(11u, 2u) == 2462u, "2.4 GHz ch 11");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(13u, 2u) == 2472u, "2.4 GHz ch 13");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(14u, 2u) == 2484u,
          "2.4 GHz ch 14 is the 2484 special case, not 2477");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(15u, 2u) == 0u,
          "2.4 GHz stops at channel 14");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(0u, 2u) == 0u,
          "channel 0 has no frequency");

    CHECK(AppleBcmWifiChannelToFrequencyMhz(36u, 5u) == 5180u, "5 GHz ch 36");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(149u, 5u) == 5745u, "5 GHz ch 149");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(165u, 5u) == 5825u, "5 GHz ch 165");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(184u, 5u) == 4920u,
          "5 GHz channels 182-196 sit in the 4.9 GHz public-safety range");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(0u, 5u) == 0u,
          "5 GHz channel 0 has no frequency");

    CHECK(AppleBcmWifiChannelToFrequencyMhz(2u, 6u) == 5935u,
          "6 GHz channel 2 is the 5935 special case");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(1u, 6u) == 5955u, "6 GHz ch 1");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(233u, 6u) == 7115u, "6 GHz ch 233");
    CHECK(AppleBcmWifiChannelToFrequencyMhz(234u, 6u) == 0u,
          "6 GHz stops at channel 233");

    CHECK(AppleBcmWifiChannelToFrequencyMhz(36u, 4u) == 0u,
          "there is no 4 GHz band here");
}

/*
 * ======================================================================
 * C. Escan result parsing.
 * ======================================================================
 */

/* The fixed size this test's synthetic records claim. Larger than the 128
 * bytes the parser requires, exactly as real firmware records are. */
#define TEST_BSS_FIXED 172u
#define TEST_MAX_IES 64u
#define TEST_MAX_RECORD (TEST_BSS_FIXED + TEST_MAX_IES)

static size_t
BuildBssInfo(uint8_t *out, const uint8_t bssid[6], const char *ssid,
             uint16_t beaconInterval, uint16_t capability, uint16_t chanspec,
             uint8_t controlChannel, int32_t rssi, const uint8_t *ies,
             size_t ieLength)
{
    size_t ssidLength = strlen(ssid);
    size_t total = TEST_BSS_FIXED + ieLength;

    memset(out, 0, total);
    WriteLe32(out + 0, 109u);                /* version   fwil_types.h:324 */
    WriteLe32(out + 4, (uint32_t)total);     /* length    fwil_types.h:325 */
    memcpy(out + 8, bssid, 6);               /* BSSID     fwil_types.h:328 */
    WriteLe16(out + 14, beaconInterval);     /* beacon_period          :329 */
    WriteLe16(out + 16, capability);         /* capability             :330 */
    out[18] = (uint8_t)ssidLength;           /* SSID_len               :331 */
    memcpy(out + 19, ssid, ssidLength);      /* SSID                   :332 */
    WriteLe16(out + 72, chanspec);           /* chanspec               :338 */
    WriteLe16(out + 78, (uint16_t)(rssi < 0 ? (rssi + 65536) : rssi));
                                             /* RSSI                   :342 */
    out[88] = controlChannel;                /* ctl_ch                 :350 */
    WriteLe16(out + 116, (uint16_t)TEST_BSS_FIXED); /* ie_offset       :359 */
    WriteLe32(out + 120, (uint32_t)ieLength);       /* ie_length       :361 */
    if (ieLength != 0u) {
        memcpy(out + TEST_BSS_FIXED, ies, ieLength);
    }
    return total;
}

static size_t
BuildEscanResult(uint8_t *out, uint16_t syncId, uint16_t bssCount,
                 const uint8_t *records, size_t recordsLength)
{
    size_t total = APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES + recordsLength;

    WriteLe32(out + 0, (uint32_t)total); /* buflen    fwil_types.h:579 */
    WriteLe32(out + 4, 109u);            /* version   fwil_types.h:580 */
    WriteLe16(out + 8, syncId);          /* sync_id   fwil_types.h:581 */
    WriteLe16(out + 10, bssCount);       /* bss_count fwil_types.h:582 */
    memcpy(out + APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES, records,
           recordsLength);
    return total;
}

/* An SSID IE ("Home"), an RSN IE with the PSK AKM, and a WMM vendor IE. */
static const uint8_t g_sampleIes[] = {
    0x00, 0x04, 'H',  'o',  'm',  'e',
    0x30, 0x14, 0x01, 0x00,                   /* RSN version 1        */
    0x00, 0x0f, 0xac, 0x04,                   /* group cipher CCMP    */
    0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,       /* 1 pairwise: CCMP     */
    0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,       /* 1 AKM: PSK           */
    0x0c, 0x00,                               /* RSN capabilities     */
    0xdd, 0x07, 0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00,
};

static void
TestEscanResultRoundTrip(void)
{
    static const uint8_t bssid[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t record[TEST_MAX_RECORD];
    uint8_t payload[APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES + TEST_MAX_RECORD];
    struct apple_bcm_wifi_bss bss;
    uint32_t syncId = 0;
    uint16_t bssCount = 0;
    size_t recordLength;
    size_t payloadLength;

    recordLength = BuildBssInfo(record, bssid, "Home", 100u, 0x0431u, 0x1006u,
                                6u, -42, g_sampleIes, sizeof(g_sampleIes));
    payloadLength =
        BuildEscanResult(payload, 0x1234u, 1u, record, recordLength);

    memset(&bss, 0, sizeof(bss));
    CHECK(AppleBcmWifiParseEscanResult(payload, payloadLength, &syncId,
                                       &bssCount, &bss) == 1,
          "a well-formed single-BSS escan result parses");
    CHECK(syncId == 0x1234u, "sync_id is echoed back from +8");
    CHECK(bssCount == 1u, "bss_count is read from +10");
    CHECK(memcmp(bss.bssid, bssid, 6) == 0, "BSSID decodes from bss_info +8");
    CHECK(bss.ssid_length == 4u && memcmp(bss.ssid, "Home", 4) == 0,
          "SSID decodes from bss_info +18/+19");
    CHECK(bss.beacon_interval == 100u, "beacon_period decodes from +14");
    CHECK(bss.capability == 0x0431u, "capability decodes from +16");
    CHECK(bss.chanspec == 0x1006u, "chanspec decodes from +72");
    CHECK(bss.rssi_dbm == -42, "RSSI at +78 sign-extends out of its __le16");
    CHECK(bss.channel_number == 6u, "ctl_ch at +88 supplies the channel");
    CHECK(bss.band_ghz == 2u, "the chanspec band bits say 2.4 GHz");
    CHECK(bss.frequency_mhz == 2437u, "channel 6 is 2437 MHz");
    CHECK(bss.ie_offset == TEST_BSS_FIXED, "ie_offset decodes from +116");
    CHECK(bss.ie_length == sizeof(g_sampleIes), "ie_length decodes from +120");
    CHECK(bss.ies == payload + APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES +
                         TEST_BSS_FIXED,
          "ies points INTO the caller's buffer at bss_info + ie_offset");
    CHECK(bss.ies != NULL &&
              memcmp(bss.ies, g_sampleIes, sizeof(g_sampleIes)) == 0,
          "the IE blob is byte-identical to the source");

    /* Optional out pointers really are optional. */
    CHECK(AppleBcmWifiParseEscanResult(payload, payloadLength, NULL, NULL,
                                       &bss) == 1,
          "SyncIdOut and BssCountOut may be NULL");
    CHECK(AppleBcmWifiParseEscanResult(payload, payloadLength, NULL, NULL,
                                       NULL) == 0,
          "a NULL result struct is refused");
}

static void
TestEscanResultChanspecFallback(void)
{
    static const uint8_t bssid[6] = {0x02, 0, 0, 0, 0, 1};
    uint8_t record[TEST_MAX_RECORD];
    uint8_t payload[APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES + TEST_MAX_RECORD];
    struct apple_bcm_wifi_bss bss;
    size_t recordLength;
    size_t payloadLength;

    /* ctl_ch == 0 forces the chanspec decode path (cfg80211.c:3242-3247).
     * 0xd826 is 5 GHz / BW_40 / SB_L with centre 38, i.e. control 36. */
    recordLength = BuildBssInfo(record, bssid, "Wide", 100u, 0x0011u, 0xd826u,
                                0u, -70, NULL, 0);
    payloadLength =
        BuildEscanResult(payload, 0x0001u, 1u, record, recordLength);

    CHECK(AppleBcmWifiParseEscanResult(payload, payloadLength, NULL, NULL,
                                       &bss) == 1,
          "a record with ctl_ch == 0 falls back to the chanspec decode");
    CHECK(bss.channel_number == 36u,
          "the 40 MHz control channel is recovered from the sideband");
    CHECK(bss.band_ghz == 5u && bss.frequency_mhz == 5180u,
          "5 GHz channel 36 is 5180 MHz");
    CHECK(bss.ie_length == 0u && bss.ies == NULL,
          "a record with no IEs reports a NULL blob, not a dangling pointer");
}

static void
TestEscanResultIterator(void)
{
    static const uint8_t bssidA[6] = {0x02, 0, 0, 0, 0, 0xaa};
    static const uint8_t bssidB[6] = {0x02, 0, 0, 0, 0, 0xbb};
    uint8_t records[2u * TEST_MAX_RECORD];
    uint8_t payload[APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES +
                    (2u * TEST_MAX_RECORD)];
    struct apple_bcm_wifi_bss bss;
    size_t lengthA;
    size_t lengthB;
    size_t payloadLength;

    lengthA = BuildBssInfo(records, bssidA, "AAA", 100u, 0x0001u, 0x1001u, 1u,
                           -30, g_sampleIes, sizeof(g_sampleIes));
    lengthB = BuildBssInfo(records + lengthA, bssidB, "BBB", 200u, 0x0011u,
                           0xd095u, 149u, -80, NULL, 0);
    payloadLength =
        BuildEscanResult(payload, 0x4321u, 2u, records, lengthA + lengthB);

    CHECK(AppleBcmWifiParseEscanResultAt(payload, payloadLength, 0u, &bss) == 1,
          "record 0 of a two-BSS event parses");
    CHECK(memcmp(bss.bssid, bssidA, 6) == 0 && bss.channel_number == 1u,
          "record 0 is the first BSS");

    CHECK(AppleBcmWifiParseEscanResultAt(payload, payloadLength, 1u, &bss) == 1,
          "record 1 is reached by stepping over record 0's own length "
          "(cfg80211.c:3615-3620)");
    CHECK(memcmp(bss.bssid, bssidB, 6) == 0, "record 1 is the second BSS");
    CHECK(bss.channel_number == 149u && bss.band_ghz == 5u &&
              bss.frequency_mhz == 5745u,
          "record 1 decodes its own 5 GHz chanspec");
    CHECK(bss.rssi_dbm == -80, "record 1 keeps its own RSSI");

    CHECK(AppleBcmWifiParseEscanResultAt(payload, payloadLength, 2u, &bss) == 0,
          "an index at bss_count is past the end");
    CHECK(AppleBcmWifiParseEscanResultAt(payload, payloadLength, 0xffffffffu,
                                         &bss) == 0,
          "a huge index does not wrap into a valid record");

    /* A bss_count that promises a third record when the two present ones
     * already consume buflen exactly. The walk lands with offset == buflen,
     * where "bytes remaining" is 0 and the subtraction that computes it would
     * wrap to SIZE_MAX if the position were not checked first. Run against an
     * exactly-sized heap block so the sanitizer build proves it. */
    {
        uint8_t *exact = (uint8_t *)malloc(payloadLength);

        CHECK(exact != NULL, "malloc for the exhausted-vector check succeeded");
        if (exact != NULL) {
            memcpy(exact, payload, payloadLength);
            WriteLe16(exact + 10, 3u);
            CHECK(AppleBcmWifiParseEscanResultAt(exact, payloadLength, 2u,
                                                 &bss) == 0,
                  "a record index whose predecessors already consumed buflen "
                  "is refused, not read off the end");
            CHECK(AppleBcmWifiParseEscanResultAt(exact, payloadLength, 1u,
                                                 &bss) == 1,
                  "the records that ARE present still parse alongside an "
                  "over-large bss_count");
            free(exact);
        }
    }
}

/*
 * Malformed input. Each case is copied into an exactly-sized heap block so
 * the sanitizer build reports any read past the end as a heap overflow
 * rather than silently landing in unused stack.
 */
static int
RefusesPayload(const uint8_t *payload, size_t length)
{
    struct apple_bcm_wifi_bss bss;
    uint8_t *exact;
    int refused;

    if (length == 0u) {
        return AppleBcmWifiParseEscanResult(payload, 0u, NULL, NULL, &bss) == 0;
    }

    exact = (uint8_t *)malloc(length);
    if (exact == NULL) {
        return 0;
    }
    memcpy(exact, payload, length);
    refused =
        AppleBcmWifiParseEscanResult(exact, length, NULL, NULL, &bss) == 0;
    free(exact);
    return refused;
}

static void
TestEscanResultRefusesMalformed(void)
{
    static const uint8_t bssid[6] = {0x02, 0, 0, 0, 0, 0x99};
    uint8_t record[TEST_MAX_RECORD];
    uint8_t payload[APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES + TEST_MAX_RECORD];
    struct apple_bcm_wifi_bss bss;
    size_t recordLength;
    size_t payloadLength;
    size_t i;

    recordLength = BuildBssInfo(record, bssid, "Test", 100u, 0x0011u, 0x1006u,
                                6u, -50, g_sampleIes, sizeof(g_sampleIes));
    payloadLength =
        BuildEscanResult(payload, 0x1111u, 1u, record, recordLength);

    /* Control: the untouched payload must still parse, or the rest of this
     * test proves nothing. */
    CHECK(!RefusesPayload(payload, payloadLength),
          "the baseline payload for the malformed tests is itself valid");

    CHECK(RefusesPayload(payload, 0u), "a zero-length payload is refused");
    CHECK(RefusesPayload(NULL, 0u), "a NULL payload is refused");
    for (i = 1u; i < APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES; i++) {
        CHECK(RefusesPayload(payload, i),
              "any payload shorter than the 12-byte escan header is refused");
    }
    CHECK(RefusesPayload(payload, payloadLength - 1u),
          "a payload one byte shorter than its own buflen is refused");

    /* buflen smaller than the fixed header. */
    WriteLe32(payload + 0, 11u);
    CHECK(RefusesPayload(payload, payloadLength),
          "a buflen below WL_ESCAN_RESULTS_FIXED_SIZE is refused");
    /* buflen above BRCMF_ESCAN_BUF_SIZE (cfg80211.h:49). */
    WriteLe32(payload + 0, APPLE_BCM_WIFI_ESCAN_BUF_MAX + 1u);
    CHECK(RefusesPayload(payload, payloadLength),
          "a buflen above BRCMF_ESCAN_BUF_SIZE is refused");

    /* A buflen that is internally consistent but leaves the first record
     * short of the fixed fields this parser reads. Every length in the
     * payload agrees; only the arithmetic 12 + 128 > buflen catches it, and
     * without that guard the decode reads ie_offset at +116 of a record that
     * is 8 bytes long. Each length below is checked against a heap block cut
     * to exactly that size, so the sanitizer build proves the read never
     * happens rather than merely that the answer was 0. */
    WriteLe32(payload + 0, APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES);
    CHECK(RefusesPayload(payload, APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES),
          "a buflen of exactly the header leaves no room for a record");
    for (i = APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES + 1u;
         i < APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES +
                 APPLE_BCM_WIFI_BSS_INFO_MIN_FIXED;
         i++) {
        WriteLe32(payload + 0, (uint32_t)i);
        WriteLe32(payload + 16, (uint32_t)(i - 12u));
        CHECK(RefusesPayload(payload, i),
              "a first record shorter than the 128 fixed bytes this parser "
              "reads is refused before any field is touched");
    }
    WriteLe32(payload + 0, (uint32_t)payloadLength);
    WriteLe32(payload + 16, (uint32_t)recordLength);

    /* bss_count == 0 with a record present: there is no first BSS. */
    WriteLe16(payload + 10, 0u);
    CHECK(RefusesPayload(payload, payloadLength),
          "bss_count == 0 means there is no BSS to report");
    /* bss_count larger than the records actually present. */
    WriteLe16(payload + 10, 2u);
    CHECK(!RefusesPayload(payload, payloadLength),
          "an over-large bss_count still lets record 0 be read");
    {
        uint8_t *exact = (uint8_t *)malloc(payloadLength);

        CHECK(exact != NULL, "malloc for the bss_count check succeeded");
        if (exact != NULL) {
            memcpy(exact, payload, payloadLength);
            CHECK(AppleBcmWifiParseEscanResultAt(exact, payloadLength, 1u,
                                                 &bss) == 0,
                  "a bss_count of 2 with only one record refuses record 1");
            free(exact);
        }
    }
    WriteLe16(payload + 10, 1u);

    /* Record length inconsistencies (bss_info_le.length, +4 of the record,
     * i.e. +16 of the payload). */
    WriteLe32(payload + 16, APPLE_BCM_WIFI_BSS_INFO_MIN_FIXED - 1u);
    CHECK(RefusesPayload(payload, payloadLength),
          "a record shorter than the fixed fields this parser reads is "
          "refused");
    WriteLe32(payload + 16, (uint32_t)(recordLength + 1u));
    CHECK(RefusesPayload(payload, payloadLength),
          "a record claiming more bytes than the buffer holds is refused");
    WriteLe32(payload + 16, APPLE_BCM_WIFI_BSS_INFO_MAX + 1u);
    CHECK(RefusesPayload(payload, payloadLength),
          "a record above WL_BSS_INFO_MAX is refused (cfg80211.c:3237)");
    WriteLe32(payload + 16, (uint32_t)recordLength);

    /* SSID_len (+18 of the record, +30 of the payload). */
    payload[30] = 33u;
    CHECK(RefusesPayload(payload, payloadLength),
          "an SSID_len above 32 is refused");
    payload[30] = 4u;

    /* ie_offset (+116 of the record, +128 of the payload). */
    WriteLe16(payload + 128, (uint16_t)(recordLength + 1u));
    CHECK(RefusesPayload(payload, payloadLength),
          "an ie_offset past the record's own length is refused");
    WriteLe16(payload + 128, 0u);
    CHECK(RefusesPayload(payload, payloadLength),
          "an ie_offset of 0 would alias the fixed fields and is refused");
    WriteLe16(payload + 128,
              (uint16_t)(APPLE_BCM_WIFI_BSS_INFO_MIN_FIXED - 1u));
    CHECK(RefusesPayload(payload, payloadLength),
          "an ie_offset inside the fixed fields is refused");
    WriteLe16(payload + 128, (uint16_t)TEST_BSS_FIXED);

    /* ie_length (+120 of the record, +132 of the payload). */
    WriteLe32(payload + 132, (uint32_t)(sizeof(g_sampleIes) + 1u));
    CHECK(RefusesPayload(payload, payloadLength),
          "an ie_length running one byte past the record is refused");
    WriteLe32(payload + 132, 0xffffffffu);
    CHECK(RefusesPayload(payload, payloadLength),
          "an ie_length of 0xffffffff is refused rather than truncated");
    WriteLe32(payload + 132, (uint32_t)sizeof(g_sampleIes));

    /* An undecodable chanspec with ctl_ch == 0: no frequency, so no BSS
     * (cfg80211.c:3258-3269). Channel 200 does not exist in 2.4 GHz. */
    WriteLe16(payload + 84, 0x10c8u); /* chanspec: 2.4 GHz, BW_20, ch 200 */
    payload[100] = 0u;                /* ctl_ch */
    CHECK(RefusesPayload(payload, payloadLength),
          "a chanspec with no matching frequency is refused");
    WriteLe16(payload + 84, 0x1006u);
    payload[100] = 6u;

    CHECK(!RefusesPayload(payload, payloadLength),
          "every mutation above was reverted, so the payload parses again");
}

/*
 * ======================================================================
 * D. Beacon synthesis.
 * ======================================================================
 */

static void
TestBeaconFrame(void)
{
    static const uint8_t bssid[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    static const uint8_t ies[] = {0x00, 0x03, 'A', 'B', 'C'};
    struct apple_bcm_wifi_bss bss;
    uint8_t frame[64];
    size_t n;

    memset(&bss, 0, sizeof(bss));
    memcpy(bss.bssid, bssid, 6);
    bss.beacon_interval = 100u;
    bss.capability = 0x0411u;
    bss.ies = ies; /* {00 03 ABC} -- a leading (bogus) SSID element */
    bss.ie_length = (uint16_t)sizeof(ies);

    memset(frame, 0xa5, sizeof(frame));
    n = AppleBcmWifiBuildBeaconFrame(&bss, frame, sizeof(frame));

    /*
     * Body-only blob (NO MAC header): WiFiCx reads capability at body+0xa and
     * IEs at body+0xc. ssid_length is 0: emit ONE empty SSID element from the
     * fixed field and STRIP the blob's own leading SSID element -- 12 fixed +
     * 2 (empty SSID) + 0 (the blob's 5-byte SSID element dropped) = 14.
     */
    CHECK(n == 12u + 2u,
          "ssid_length 0: 12-byte fixed body + a 2-byte empty SSID element");
    CHECK(AllZero(frame + 0, 8),
          "the timestamp is a synthetic zero at +0 (the escan path has no TSF)");
    CHECK(ReadLe16(frame + 8) == 100u,
          "beacon interval is little-endian at body+8");
    CHECK(ReadLe16(frame + 10) == 0x0411u,
          "capability information is little-endian at body+0xa, where WiFiCx reads it");
    CHECK(frame[12] == 0x00u && frame[13] == 0x00u,
          "the SSID element begins at body+0xc, where WiFiCx begins IE parsing; "
          "one empty SSID element is emitted, the blob's SSID element is dropped");
    CHECK(frame[n] == 0xa5u, "nothing is written past the returned length");

    /* Refusals. */
    CHECK(AppleBcmWifiBuildBeaconFrame(&bss, frame, n - 1u) == 0,
          "a buffer one byte too small is refused");
    CHECK(AppleBcmWifiBuildBeaconFrame(&bss, frame, n) == n,
          "a buffer of exactly the right size is accepted");
    CHECK(AppleBcmWifiBuildBeaconFrame(&bss, NULL, sizeof(frame)) == 0,
          "a NULL buffer is refused");
    CHECK(AppleBcmWifiBuildBeaconFrame(NULL, frame, sizeof(frame)) == 0,
          "a NULL BSS is refused");

    bss.ies = NULL;
    CHECK(AppleBcmWifiBuildBeaconFrame(&bss, frame, sizeof(frame)) == 0,
          "a non-zero ie_length with a NULL blob is refused");
    bss.ie_length = 0u;
    CHECK(AppleBcmWifiBuildBeaconFrame(&bss, frame, sizeof(frame)) == 14u,
          "no IEs still yields 12 fixed + the 2-byte empty SSID element");
    CHECK(AppleBcmWifiBuildBeaconFrame(&bss, frame, 13u) == 0,
          "13 bytes cannot hold the fixed body plus the empty SSID element");

    /*
     * SSID synthesis: a named BSS (fixed SSID field populated) emits its own
     * SSID element from that field and drops the blob's leading SSID element,
     * so Windows reads the name even when the firmware's blob SSID is empty.
     */
    {
        static const uint8_t namedIes[] = {
            0x00, 0x03, 'X', 'Y', 'Z',  /* blob SSID element -> dropped */
            0x01, 0x02, 0xaa, 0xbb,     /* a rates element     -> kept  */
        };
        struct apple_bcm_wifi_bss named;
        uint8_t nf[64];
        size_t m;

        memset(&named, 0, sizeof(named));
        memcpy(named.bssid, bssid, 6);
        named.beacon_interval = 100u;
        named.capability = 0x0411u;
        named.ssid_length = 3u;
        memcpy(named.ssid, "Net", 3);
        named.ies = namedIes;
        named.ie_length = (uint16_t)sizeof(namedIes);

        memset(nf, 0xa5, sizeof(nf));
        m = AppleBcmWifiBuildBeaconFrame(&named, nf, sizeof(nf));
        CHECK(m == 12u + 5u + 4u,
              "named beacon: 12 fixed body + synthesized SSID IE + blob minus "
              "its leading SSID IE");
        CHECK(nf[12] == 0x00u && nf[13] == 0x03u &&
                  memcmp(nf + 14, "Net", 3) == 0,
              "the synthesized SSID element carries the fixed-field name at body+0xc");
        CHECK(nf[17] == 0x01u && nf[18] == 0x02u && nf[19] == 0xaau &&
                  nf[20] == 0xbbu,
              "the blob's non-SSID IEs follow, its leading SSID IE dropped");

        /* A named BSS with no IE blob still gets its SSID element. */
        named.ies = NULL;
        named.ie_length = 0u;
        memset(nf, 0xa5, sizeof(nf));
        m = AppleBcmWifiBuildBeaconFrame(&named, nf, sizeof(nf));
        CHECK(m == 12u + 5u,
              "named beacon with no blob is 12 fixed body + the synthesized SSID IE");
        CHECK(nf[12] == 0x00u && nf[13] == 0x03u &&
                  memcmp(nf + 14, "Net", 3) == 0,
              "the SSID element is still synthesized with no blob present");
    }
}

/*
 * ======================================================================
 * E. IE lookup and security classification.
 * ======================================================================
 */

static void
TestFindIe(void)
{
    static const uint8_t truncated[] = {0x00, 0x04, 'H', 'o'};
    static const uint8_t twoBytes[] = {0x30, 0x00};
    size_t bodyLength = 0xdeadu;
    const uint8_t *body;

    body = AppleBcmWifiFindIe(g_sampleIes, sizeof(g_sampleIes),
                              APPLE_BCM_WIFI_IE_ID_SSID, &bodyLength);
    CHECK(body != NULL, "the SSID IE is found");
    CHECK(bodyLength == 4u, "the SSID IE body is 4 bytes");
    CHECK(body != NULL && memcmp(body, "Home", 4) == 0,
          "the returned pointer is the element BODY, not its header");

    body = AppleBcmWifiFindIe(g_sampleIes, sizeof(g_sampleIes),
                              APPLE_BCM_WIFI_IE_ID_RSN, &bodyLength);
    CHECK(body != NULL && bodyLength == 20u,
          "the RSN IE past the first element is found by walking");

    CHECK(AppleBcmWifiFindIe(g_sampleIes, sizeof(g_sampleIes), 42u,
                             &bodyLength) == NULL,
          "an absent element id returns NULL");
    CHECK(AppleBcmWifiFindIe(NULL, 10u, 0u, &bodyLength) == NULL,
          "a NULL blob returns NULL");
    CHECK(AppleBcmWifiFindIe(g_sampleIes, 0u, 0u, &bodyLength) == NULL,
          "a zero-length blob returns NULL");
    CHECK(AppleBcmWifiFindIe(g_sampleIes, 1u, 0u, &bodyLength) == NULL,
          "a blob too short even for a TLV header returns NULL");
    CHECK(AppleBcmWifiFindIe(truncated, sizeof(truncated), 0u, &bodyLength) ==
              NULL,
          "an element whose length runs past the blob is refused, not read");
    CHECK(AppleBcmWifiFindIe(twoBytes, sizeof(twoBytes),
                             APPLE_BCM_WIFI_IE_ID_RSN, NULL) != NULL,
          "BodyLength may be NULL");
}

static void
CheckSecurity(const uint8_t *ies, size_t iesLength, uint16_t capability,
              enum apple_bcm_wifi_bss_security expected, const char *msg)
{
    struct apple_bcm_wifi_bss bss;
    uint8_t *exact = NULL;

    memset(&bss, 0, sizeof(bss));
    bss.capability = capability;
    if (iesLength != 0u) {
        exact = (uint8_t *)malloc(iesLength);
        if (exact == NULL) {
            CHECK(0, "malloc for the security test failed");
            return;
        }
        memcpy(exact, ies, iesLength);
        bss.ies = exact;
        bss.ie_length = (uint16_t)iesLength;
    }

    CHECK(AppleBcmWifiClassifyBssSecurity(&bss) == expected, msg);
    free(exact);
}

static void
TestSecurityClassification(void)
{
    static const uint8_t rsnPsk[] = {
        0x30, 0x14, 0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x02, /* AKM 00-0F-AC:2 = PSK */
        0x0c, 0x00,
    };
    static const uint8_t rsnSae[] = {
        0x30, 0x14, 0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x08, /* AKM 00-0F-AC:8 = SAE */
        0x8c, 0x00,
    };
    static const uint8_t rsnTransition[] = {
        0x30, 0x18, 0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
        0x02, 0x00, 0x00, 0x0f, 0xac, 0x02, /* PSK ... */
        0x00, 0x0f, 0xac, 0x08,             /* ... and SAE */
        0x8c, 0x00,
    };
    static const uint8_t rsnSha256[] = {
        0x30, 0x14, 0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x06, /* AKM 00-0F-AC:6 = PSK-SHA256 */
        0x0c, 0x00,
    };
    static const uint8_t rsn8021x[] = {
        0x30, 0x14, 0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x01, /* AKM 00-0F-AC:1 = 802.1X */
        0x0c, 0x00,
    };
    static const uint8_t rsnBadVersion[] = {
        0x30, 0x14, 0x02, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,
        0x0c, 0x00,
    };
    static const uint8_t rsnTruncated[] = {
        0x30, 0x06, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
    };
    static const uint8_t rsnLyingCount[] = {
        0x30, 0x0c, 0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0xff, 0xff,                         /* pairwise count 65535 */
        0x00, 0x0f, 0xac, 0x04,
    };
    static const uint8_t wpa1Only[] = {
        0xdd, 0x16, 0x00, 0x50, 0xf2, 0x01, 0x01, 0x00,
        0x00, 0x50, 0xf2, 0x02,
        0x01, 0x00, 0x00, 0x50, 0xf2, 0x02,
        0x01, 0x00, 0x00, 0x50, 0xf2, 0x02,
    };
    static const uint8_t wmmThenRsn[] = {
        /* A WMM vendor IE (00-50-F2 type 2) before the RSN IE, so the
         * WPA1 walk cannot stop at the first id-221 element. */
        0xdd, 0x07, 0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00,
        0x30, 0x14, 0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x08,
        0x8c, 0x00,
    };
    static const uint8_t ssidOnly[] = {0x00, 0x04, 'H', 'o', 'm', 'e'};

    CheckSecurity(NULL, 0u, 0x0001u, APPLE_BCM_WIFI_BSS_SECURITY_OPEN,
                  "no IEs and no Privacy bit is OPEN");
    CheckSecurity(ssidOnly, sizeof(ssidOnly), 0x0001u,
                  APPLE_BCM_WIFI_BSS_SECURITY_OPEN,
                  "an SSID-only IE blob with no Privacy bit is OPEN");
    CheckSecurity(ssidOnly, sizeof(ssidOnly), APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_WEP,
                  "the Privacy bit with no RSN and no WPA IE is WEP");
    CheckSecurity(NULL, 0u, APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_WEP,
                  "Privacy with no IEs at all is WEP");

    CheckSecurity(rsnPsk, sizeof(rsnPsk), APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_WPA2_PSK,
                  "RSN with AKM 00-0F-AC:2 is WPA2-PSK");
    CheckSecurity(rsnSha256, sizeof(rsnSha256),
                  APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_WPA2_PSK,
                  "RSN with AKM 00-0F-AC:6 (PSK-SHA256) is WPA2-PSK");
    CheckSecurity(rsnSae, sizeof(rsnSae), APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_WPA3_SAE,
                  "RSN with AKM 00-0F-AC:8 is WPA3-SAE");
    CheckSecurity(rsnTransition, sizeof(rsnTransition),
                  APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_WPA3_SAE,
                  "a WPA3 transition-mode BSS advertising both PSK and SAE "
                  "classifies as SAE");
    CheckSecurity(wmmThenRsn, sizeof(wmmThenRsn),
                  APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_WPA3_SAE,
                  "an RSN IE behind a vendor IE is still found");

    CheckSecurity(rsn8021x, sizeof(rsn8021x), APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_WPA2_ENTERPRISE,
                  "an 802.1X RSN IE (00-0F-AC:1) classifies as WPA2-Enterprise");
    CheckSecurity(rsnBadVersion, sizeof(rsnBadVersion),
                  APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_UNKNOWN,
                  "an RSN IE with a version other than 1 is UNKNOWN");
    CheckSecurity(rsnTruncated, sizeof(rsnTruncated),
                  APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_UNKNOWN,
                  "an RSN IE truncated before the AKM list is UNKNOWN");
    CheckSecurity(rsnLyingCount, sizeof(rsnLyingCount),
                  APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_UNKNOWN,
                  "an RSN pairwise count larger than the IE body is UNKNOWN, "
                  "and is never dereferenced");
    CheckSecurity(wpa1Only, sizeof(wpa1Only), APPLE_BCM_WIFI_CAPABILITY_PRIVACY,
                  APPLE_BCM_WIFI_BSS_SECURITY_UNKNOWN,
                  "a WPA1-only BSS is UNKNOWN -- real encryption this enum "
                  "cannot name, and never OPEN");

    CHECK(AppleBcmWifiClassifyBssSecurity(NULL) ==
              APPLE_BCM_WIFI_BSS_SECURITY_UNKNOWN,
          "a NULL BSS classifies as UNKNOWN");
}

static void
TestSecurityFromParsedResult(void)
{
    static const uint8_t bssid[6] = {0x02, 0, 0, 0, 0, 0x77};
    uint8_t record[TEST_MAX_RECORD];
    uint8_t payload[APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES + TEST_MAX_RECORD];
    struct apple_bcm_wifi_bss bss;
    uint8_t frame[256];
    size_t recordLength;
    size_t payloadLength;
    size_t frameLength;

    recordLength = BuildBssInfo(record, bssid, "Home", 100u, 0x0431u, 0x1006u,
                                6u, -42, g_sampleIes, sizeof(g_sampleIes));
    payloadLength =
        BuildEscanResult(payload, 0x1234u, 1u, record, recordLength);

    CHECK(AppleBcmWifiParseEscanResult(payload, payloadLength, NULL, NULL,
                                       &bss) == 1,
          "the end-to-end sample parses");
    CHECK(AppleBcmWifiClassifyBssSecurity(&bss) ==
              APPLE_BCM_WIFI_BSS_SECURITY_WPA2_PSK,
          "the parsed BSS classifies straight out of its own IE blob");

    frameLength = AppleBcmWifiBuildBeaconFrame(&bss, frame, sizeof(frame));
    /*
     * Body-only blob: 12-byte fixed body then the IEs. g_sampleIes begins with
     * its own {00 04 "Home"} SSID element, which the builder strips and re-emits
     * byte-identically from the fixed field, so the length nets out to
     * 12 + sizeof(g_sampleIes) and the IEs appear verbatim at body+0xc.
     * The BSSID is carried by the WDI_TLV_BSSID container, not the frame body.
     */
    CHECK(frameLength == 12u + sizeof(g_sampleIes),
          "the parsed BSS synthesizes a beacon body of the expected length");
    CHECK(ReadLe16(frame + 8) == 100u && ReadLe16(frame + 10) == 0x0431u,
          "the synthesized body carries the parsed interval at +8 and "
          "capability at +0xa (where WiFiCx reads it)");
    CHECK(memcmp(frame + 12, g_sampleIes, sizeof(g_sampleIes)) == 0,
          "the IEs begin at body+0xc verbatim (synth SSID == stripped SSID)");
}

int
main(void)
{
    TestEscanRequestByteExact();
    TestEscanRequestWildcardNoSsidNoChannel();
    TestEscanRequestExplicitBssid();
    TestEscanRequestNoChannelsWithSsids();
    TestChannelNumPackingAndSsidPlacement();
    TestEscanRequestRejections();
    TestEscanRequestMaxSize();
    TestEscanRequestVersionedDispatch();
    TestEscanRequestV2ByteExact();
    TestEscanRequestV2Wildcard();
    TestScanAbortV1();
    TestScanAbortV2();

    TestChanspecRoundTrip();
    TestChanspecEncodeRejections();
    TestChanspecDecodeWidths();
    TestChanspecDecodeRejections();
    TestChannelToFrequency();

    TestEscanResultRoundTrip();
    TestEscanResultChanspecFallback();
    TestEscanResultIterator();
    TestEscanResultRefusesMalformed();

    TestBeaconFrame();

    TestFindIe();
    TestSecurityClassification();
    TestSecurityFromParsedResult();

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmWifiScanCoreTests: all tests passed\n");
    return 0;
}
