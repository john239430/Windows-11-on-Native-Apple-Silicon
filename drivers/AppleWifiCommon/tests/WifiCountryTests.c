/* SPDX-License-Identifier: MIT */
/*
 * Failure-mode tests for AppleWifiCommon/WifiCountry (written before
 * implementation per workspace testing discipline):
 *   FM-C1: invalid/placeholder/lowercase/numeric alpha-2 validation
 *   FM-C2: truncated, oversized, non-ASCII, or malformed REG_BINARY / REG_SZ
 *   FM-C3: Windows GeoID lookup (official Microsoft Table of Geographical
 *          Locations), region-level GeoIDs rejected, overflow/garbage refused
 *   FM-C4: BCP-47 LocaleName extraction (neutral, script-only, numeric UN M.49,
 *          multi-subtag zh-Hans-CN / sr-Cyrl-RS)
 *   FM-D1: truncated IE header / length overrun fails closed
 *   FM-D2: Country IE (EID=7) short body, invalid alpha-2, invalid env byte
 *   FM-D3: BSSID deduplication prevents single-AP beacon flood from outvoting
 *   FM-D4: strict majority prevents ties from flapping regdomain
 *   FM-D5: MinVotes=1 (world adoption) vs MinVotes=2 (override OS default)
 *   FM-N3/N4: Centauri cmd 19 channel-list parsing (passive/radar/widths,
 *             truncation clamp, 6 GHz filtering) and international band plans
 *             (FCC 1-11 + 169-177, EU/DE 1-13 + 36-165, JP 1-14 + 36-144,
 *             world safe passive ch 12-13 & 149-165).
 */
#include "../WifiCountry.h"

#include <stdio.h>
#include <string.h>

static int gFailures = 0;

static void
Check(int Condition, const char *Message)
{
    if (!Condition) {
        fprintf(stderr, "FAIL: %s\n", Message);
        gFailures++;
    }
}

static size_t
AsciiToUtf16(const char *Ascii, uint16_t *Out, size_t Cap)
{
    size_t i = 0;
    while (Ascii[i] != '\0' && i < Cap) {
        Out[i] = (uint16_t)(uint8_t)Ascii[i];
        i++;
    }
    return i;
}

static void
TestValidationAndParsing(void)
{
    char out[2];
    uint16_t u16[32];

    /* FM-C1: validation */
    Check(AppleWifiCountryIsValid("US"), "US valid");
    Check(AppleWifiCountryIsValid("DE"), "DE valid");
    Check(AppleWifiCountryIsValid("JP"), "JP valid");
    Check(AppleWifiCountryIsValid("GB"), "GB valid");
    Check(AppleWifiCountryIsValid("AU"), "AU valid");
    Check(AppleWifiCountryIsValid("KR"), "KR valid");
    Check(!AppleWifiCountryIsValid("00"), "00 rejected");
    Check(!AppleWifiCountryIsValid("XX"), "XX rejected");
    Check(!AppleWifiCountryIsValid("XZ"), "XZ rejected");
    Check(!AppleWifiCountryIsValid("ZZ"), "ZZ rejected");
    Check(!AppleWifiCountryIsValid("us"), "lowercase rejected by IsValid");
    Check(!AppleWifiCountryIsValid("U1"), "digit rejected");
    Check(!AppleWifiCountryIsValid("\0\0"), "NUL rejected");
    Check(!AppleWifiCountryIsValid(NULL), "NULL rejected");

    /* FM-C2: byte parsing (REG_BINARY 2B, 3B with env/NUL, lowercase, malformed) */
    {
        const uint8_t bDe2[2] = { 'D', 'E' };
        const uint8_t bDeLow[2] = { 'd', 'e' };
        const uint8_t bJp3[3] = { 'J', 'P', 1 };
        const uint8_t bGbSp[3] = { 'G', 'B', ' ' };
        const uint8_t bUsNul[3] = { 'U', 'S', 0 };
        const uint8_t bUsa[3] = { 'U', 'S', 'A' };
        const uint8_t bShort[1] = { 'U' };
        const uint8_t bLong[4] = { 'U', 'S', 0, 0 };
        const uint8_t bXz[2] = { 'X', 'Z' };

        Check(AppleWifiCountryParseBytes(bDe2, 2, out) && out[0] == 'D' && out[1] == 'E',
              "parse 2B DE");
        Check(AppleWifiCountryParseBytes(bDeLow, 2, out) && out[0] == 'D' && out[1] == 'E',
              "parse lowercase de -> DE");
        Check(AppleWifiCountryParseBytes(bJp3, 3, out) && out[0] == 'J' && out[1] == 'P',
              "parse 3B JP+1");
        Check(AppleWifiCountryParseBytes(bGbSp, 3, out) && out[0] == 'G' && out[1] == 'B',
              "parse 3B GB+' '");
        Check(AppleWifiCountryParseBytes(bUsNul, 3, out) && out[0] == 'U' && out[1] == 'S',
              "parse 3B US+NUL");
        Check(!AppleWifiCountryParseBytes(bUsa, 3, out), "reject 3-letter USA");
        Check(!AppleWifiCountryParseBytes(bShort, 1, out), "reject 1B");
        Check(!AppleWifiCountryParseBytes(bLong, 4, out), "reject 4B");
        Check(!AppleWifiCountryParseBytes(bXz, 2, out), "reject XZ");
        Check(!AppleWifiCountryParseBytes(NULL, 2, out), "reject NULL data");
    }

    /* FM-C2: UTF-16LE REG_SZ parsing */
    {
        size_t n = AsciiToUtf16("fr", u16, 32);
        u16[n++] = 0;
        Check(AppleWifiCountryParseUtf16(u16, n, out) && out[0] == 'F' && out[1] == 'R',
              "parse UTF-16 fr+NUL");
        n = AsciiToUtf16("USA", u16, 32);
        Check(!AppleWifiCountryParseUtf16(u16, n, out), "reject UTF-16 USA");
        u16[0] = 0x0144u; u16[1] = 'E';
        Check(!AppleWifiCountryParseUtf16(u16, 2, out), "reject non-ASCII UTF-16");
        n = AsciiToUtf16("XZ", u16, 32);
        Check(!AppleWifiCountryParseUtf16(u16, n, out), "reject UTF-16 XZ");
    }
}

static void
TestWindowsGeoAndLocale(void)
{
    char out[2];
    uint16_t u16[32];
    size_t n;

    /* FM-C3: Official Microsoft GeoIDs */
    Check(AppleWifiCountryFromWindowsGeoId(244u, out) && out[0] == 'U' && out[1] == 'S', "244 -> US");
    Check(AppleWifiCountryFromWindowsGeoId(39u, out) && out[0] == 'C' && out[1] == 'A', "39 -> CA");
    Check(AppleWifiCountryFromWindowsGeoId(242u, out) && out[0] == 'G' && out[1] == 'B', "242 -> GB");
    Check(AppleWifiCountryFromWindowsGeoId(94u, out) && out[0] == 'D' && out[1] == 'E', "94 -> DE");
    Check(AppleWifiCountryFromWindowsGeoId(84u, out) && out[0] == 'F' && out[1] == 'R', "84 -> FR");
    Check(AppleWifiCountryFromWindowsGeoId(122u, out) && out[0] == 'J' && out[1] == 'P', "122 -> JP");
    Check(AppleWifiCountryFromWindowsGeoId(12u, out) && out[0] == 'A' && out[1] == 'U', "12 -> AU");
    Check(AppleWifiCountryFromWindowsGeoId(45u, out) && out[0] == 'C' && out[1] == 'N', "45 -> CN");
    Check(AppleWifiCountryFromWindowsGeoId(134u, out) && out[0] == 'K' && out[1] == 'R', "134 -> KR");
    Check(AppleWifiCountryFromWindowsGeoId(237u, out) && out[0] == 'T' && out[1] == 'W', "237 -> TW");
    Check(AppleWifiCountryFromWindowsGeoId(113u, out) && out[0] == 'I' && out[1] == 'N', "113 -> IN");
    Check(AppleWifiCountryFromWindowsGeoId(32u, out) && out[0] == 'B' && out[1] == 'R', "32 -> BR");
    Check(AppleWifiCountryFromWindowsGeoId(166u, out) && out[0] == 'M' && out[1] == 'X', "166 -> MX");
    Check(AppleWifiCountryFromWindowsGeoId(118u, out) && out[0] == 'I' && out[1] == 'T', "118 -> IT");
    Check(AppleWifiCountryFromWindowsGeoId(217u, out) && out[0] == 'E' && out[1] == 'S', "217 -> ES");
    Check(AppleWifiCountryFromWindowsGeoId(176u, out) && out[0] == 'N' && out[1] == 'L', "176 -> NL");
    Check(AppleWifiCountryFromWindowsGeoId(221u, out) && out[0] == 'S' && out[1] == 'E', "221 -> SE");
    Check(AppleWifiCountryFromWindowsGeoId(223u, out) && out[0] == 'C' && out[1] == 'H', "223 -> CH");
    Check(AppleWifiCountryFromWindowsGeoId(191u, out) && out[0] == 'P' && out[1] == 'L', "191 -> PL");
    Check(AppleWifiCountryFromWindowsGeoId(177u, out) && out[0] == 'N' && out[1] == 'O', "177 -> NO");
    Check(AppleWifiCountryFromWindowsGeoId(61u, out) && out[0] == 'D' && out[1] == 'K', "61 -> DK");
    Check(AppleWifiCountryFromWindowsGeoId(77u, out) && out[0] == 'F' && out[1] == 'I', "77 -> FI");
    Check(AppleWifiCountryFromWindowsGeoId(68u, out) && out[0] == 'I' && out[1] == 'E', "68 -> IE");
    Check(AppleWifiCountryFromWindowsGeoId(183u, out) && out[0] == 'N' && out[1] == 'Z', "183 -> NZ");
    Check(AppleWifiCountryFromWindowsGeoId(215u, out) && out[0] == 'S' && out[1] == 'G', "215 -> SG");
    Check(AppleWifiCountryFromWindowsGeoId(104u, out) && out[0] == 'H' && out[1] == 'K', "104 -> HK");
    Check(AppleWifiCountryFromWindowsGeoId(224u, out) && out[0] == 'A' && out[1] == 'E', "224 -> AE");
    Check(AppleWifiCountryFromWindowsGeoId(235u, out) && out[0] == 'T' && out[1] == 'R', "235 -> TR");
    Check(AppleWifiCountryFromWindowsGeoId(241u, out) && out[0] == 'U' && out[1] == 'A', "241 -> UA");
    Check(AppleWifiCountryFromWindowsGeoId(143u, out) && out[0] == 'S' && out[1] == 'K', "143 -> SK (Slovakia)");
    Check(AppleWifiCountryFromWindowsGeoId(7299303u, out) && out[0] == 'T' && out[1] == 'L', "7299303 -> TL");
    Check(!AppleWifiCountryFromWindowsGeoId(39070u, out), "39070 World rejected");
    Check(!AppleWifiCountryFromWindowsGeoId(10541u, out), "10541 Europe rejected");
    Check(!AppleWifiCountryFromWindowsGeoId(0u, out), "0 rejected");

    n = AsciiToUtf16("122", u16, 32); u16[n++] = 0;
    Check(AppleWifiCountryParseWindowsNationUtf16(u16, n, out) && out[0] == 'J' && out[1] == 'P',
          "Nation L\"122\" -> JP");
    n = AsciiToUtf16("999999999999", u16, 32);
    Check(!AppleWifiCountryParseWindowsNationUtf16(u16, n, out), "Nation overflow rejected");
    n = AsciiToUtf16("12a", u16, 32);
    Check(!AppleWifiCountryParseWindowsNationUtf16(u16, n, out), "Nation non-digit rejected");

    /* FM-C4: LocaleName extraction */
    n = AsciiToUtf16("de-DE", u16, 32); u16[n++] = 0;
    Check(AppleWifiCountryFromLocaleNameUtf16(u16, n, out) && out[0] == 'D' && out[1] == 'E',
          "de-DE -> DE");
    n = AsciiToUtf16("zh-Hans-CN", u16, 32); u16[n++] = 0;
    Check(AppleWifiCountryFromLocaleNameUtf16(u16, n, out) && out[0] == 'C' && out[1] == 'N',
          "zh-Hans-CN -> CN");
    n = AsciiToUtf16("en-gb", u16, 32);
    Check(AppleWifiCountryFromLocaleNameUtf16(u16, n, out) && out[0] == 'G' && out[1] == 'B',
          "en-gb -> GB");
    n = AsciiToUtf16("en", u16, 32);
    Check(!AppleWifiCountryFromLocaleNameUtf16(u16, n, out), "neutral locale en rejected");
    n = AsciiToUtf16("sr-Latn", u16, 32);
    Check(!AppleWifiCountryFromLocaleNameUtf16(u16, n, out), "script-only sr-Latn rejected");
    n = AsciiToUtf16("es-419", u16, 32);
    Check(!AppleWifiCountryFromLocaleNameUtf16(u16, n, out), "UN M.49 es-419 rejected");
}

static void
TestCountryIeAndConsensus(void)
{
    char out[2];
    struct apple_wifi_country_votes votes;
    const uint8_t ap1[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
    const uint8_t ap2[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x02 };
    const uint8_t ap3[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x03 };

    /* Valid beacon IEs: SSID("Test"), Country("DE ", 1, 13, 20) */
    {
        const uint8_t ies[] = {
            0, 4, 'T', 'e', 's', 't',
            7, 6, 'D', 'E', ' ', 1, 13, 20
        };
        Check(AppleWifiParseCountryIe(ies, sizeof(ies), out) && out[0] == 'D' && out[1] == 'E',
              "parse valid Country IE DE");
    }

    /* FM-D1: truncated earlier IE must fail closed even if EID 7 bytes follow */
    {
        const uint8_t ies[] = {
            0, 20, 'T', 'e', 's', 't',
            7, 6, 'D', 'E', ' ', 1, 13, 20
        };
        Check(!AppleWifiParseCountryIe(ies, sizeof(ies), out),
              "truncated preceding IE fails closed");
    }

    /* FM-D2: Country IE too short / bogus env byte / XZ */
    {
        const uint8_t shortIe[] = { 7, 2, 'D', 'E' };
        const uint8_t badEnv[]  = { 7, 6, 'D', 'E', 'A', 1, 13, 20 };
        const uint8_t xzIe[]    = { 7, 6, 'X', 'Z', ' ', 1, 13, 20 };
        const uint8_t opClass[] = { 7, 6, 'J', 'P', 0x04, 1, 14, 20 };
        Check(!AppleWifiParseCountryIe(shortIe, sizeof(shortIe), out), "short Country IE rejected");
        Check(!AppleWifiParseCountryIe(badEnv, sizeof(badEnv), out), "bad env byte rejected");
        Check(!AppleWifiParseCountryIe(xzIe, sizeof(xzIe), out), "XZ Country IE rejected");
        Check(AppleWifiParseCountryIe(opClass, sizeof(opClass), out) &&
                  out[0] == 'J' && out[1] == 'P',
              "802.11j 0x04 env byte accepted for JP");
    }

    /* FM-D3/D4/D5: BSSID deduplication, tie rejection, MinVotes gating */
    AppleWifiCountryVotesReset(&votes);
    AppleWifiCountryVotesAdd(&votes, ap1, "DE");
    AppleWifiCountryVotesAdd(&votes, ap1, "DE");
    AppleWifiCountryVotesAdd(&votes, ap1, "DE");
    Check(votes.count == 1u, "BSSID deduplicated to 1 vote");
    Check(AppleWifiCountryVotesResolve(&votes, 1u, out) && out[0] == 'D' && out[1] == 'E',
          "single AP resolves when MinVotes=1");
    Check(!AppleWifiCountryVotesResolve(&votes, 2u, out),
          "single AP does NOT resolve when MinVotes=2");

    AppleWifiCountryVotesAdd(&votes, ap2, "US");
    Check(!AppleWifiCountryVotesResolve(&votes, 1u, out),
          "1-vs-1 tie rejected");

    AppleWifiCountryVotesAdd(&votes, ap3, "DE");
    Check(AppleWifiCountryVotesResolve(&votes, 2u, out) && out[0] == 'D' && out[1] == 'E',
          "2-vs-1 strict majority resolves to DE");
}

static void
TestBandPlanAndCentauriCmd19(void)
{
    struct apple_wifi_reg_channel chans[APPLE_WIFI_MAX_SCAN_CHANNELS];
    size_t n, i;
    int saw12 = 0, saw13 = 0, saw14 = 0, saw149 = 0, saw177 = 0;
    int ch12Passive = 0, ch52Radar = 0;

    /* US: 2.4 GHz 1..11, 5 GHz includes 169..177 */
    n = AppleWifiCountryBuildBandPlan("US", 0, chans, APPLE_WIFI_MAX_SCAN_CHANNELS);
    for (i = 0; i < n; i++) {
        if (chans[i].band == APPLE_WIFI_REG_BAND_24GHZ && chans[i].channel == 12) saw12 = 1;
        if (chans[i].band == APPLE_WIFI_REG_BAND_5GHZ && chans[i].channel == 177) saw177 = 1;
        if (chans[i].band == APPLE_WIFI_REG_BAND_5GHZ && chans[i].channel == 52)
            ch52Radar = (chans[i].flags & (APPLE_WIFI_CHAN_PASSIVE | APPLE_WIFI_CHAN_RADAR)) ==
                        (APPLE_WIFI_CHAN_PASSIVE | APPLE_WIFI_CHAN_RADAR);
    }
    Check(!saw12, "US omits 2.4 GHz ch 12");
    Check(saw177, "US includes 5 GHz ch 177");
    Check(ch52Radar, "ch 52 marked passive+radar");

    /* DE: 2.4 GHz 1..13, no ch 14 */
    saw12 = saw13 = saw14 = 0;
    n = AppleWifiCountryBuildBandPlan("DE", 0, chans, APPLE_WIFI_MAX_SCAN_CHANNELS);
    for (i = 0; i < n; i++) {
        if (chans[i].band == APPLE_WIFI_REG_BAND_24GHZ) {
            if (chans[i].channel == 12) saw12 = 1;
            if (chans[i].channel == 13) saw13 = 1;
            if (chans[i].channel == 14) saw14 = 1;
        }
    }
    Check(saw12 && saw13 && !saw14, "DE has 2.4 GHz 1..13 only");

    /* JP: 2.4 GHz 1..14, 5 GHz omits 149+ */
    saw14 = saw149 = 0;
    n = AppleWifiCountryBuildBandPlan("JP", 0, chans, APPLE_WIFI_MAX_SCAN_CHANNELS);
    for (i = 0; i < n; i++) {
        if (chans[i].band == APPLE_WIFI_REG_BAND_24GHZ && chans[i].channel == 14) {
            saw14 = (chans[i].center_mhz == 2484u) &&
                    ((chans[i].flags & APPLE_WIFI_CHAN_PASSIVE) != 0);
        }
        if (chans[i].band == APPLE_WIFI_REG_BAND_5GHZ && chans[i].channel == 149) saw149 = 1;
    }
    Check(saw14, "JP includes 2.4 GHz ch 14 (2484 MHz, passive)");
    Check(!saw149, "JP omits 5 GHz ch 149");

    /* World/auto scan plan: ch 12-13 MUST be passive */
    saw12 = ch12Passive = 0;
    n = AppleWifiCountryBuildBandPlan(NULL, 0, chans, APPLE_WIFI_MAX_SCAN_CHANNELS);
    for (i = 0; i < n; i++) {
        if (chans[i].band == APPLE_WIFI_REG_BAND_24GHZ && chans[i].channel == 12) {
            saw12 = 1;
            ch12Passive = (chans[i].flags & APPLE_WIFI_CHAN_PASSIVE) != 0;
        }
    }
    Check(saw12 && ch12Passive, "world scan plan marks ch 12 passive");

    /* Centauri command 19 (getChannelList) parser:
     * entries:
     *   ch 1   band 0 width 0 (20 MHz), flags 0
     *   ch 13  band 0 width 0 (20 MHz), PASSIVE
     *   ch 36  band 1 width 0 (20 MHz), flags 0
     *   ch 38  band 1 width 1 (40 MHz) -> covers ch 36 (span = 2)
     *   ch 42  band 1 width 2 (80 MHz) -> covers ch 36 (span = 6)
     *   ch 52  band 1 width 0 (20 MHz), PASSIVE|RADAR
     *   ch 1   band 2 width 0 (6 GHz) -> skipped when Include6Ghz == 0
     */
    {
        const uint8_t payload[] = {
            7,
            1,  0x00, 0, 0,
            13, 0x10, 0, 0,
            36, 0x01, 0, 0,
            38, 0x05, 0, 0,
            42, 0x09, 0, 0,
            52, 0x51, 0, 0,
            1,  0x02, 0, 0,
        };
        n = AppleWifiCentauriParseChannelList(payload, sizeof(payload), 0,
                                              chans, APPLE_WIFI_MAX_SCAN_CHANNELS);
        Check(n == 4u, "cmd19 parses 4 primary 2.4/5 GHz channels (excluding 6 GHz)");
        Check(chans[0].band == 0 && chans[0].channel == 1 && chans[0].center_mhz == 2412u,
              "cmd19 ch 1");
        Check(chans[1].band == 0 && chans[1].channel == 13 &&
                  chans[1].flags == APPLE_WIFI_CHAN_PASSIVE && chans[1].center_mhz == 2472u,
              "cmd19 ch 13 passive");
        Check(chans[2].band == 1 && chans[2].channel == 36 &&
                  (chans[2].widths & (APPLE_WIFI_WIDTH_20 | APPLE_WIFI_WIDTH_40 | APPLE_WIFI_WIDTH_80)) ==
                      (APPLE_WIFI_WIDTH_20 | APPLE_WIFI_WIDTH_40 | APPLE_WIFI_WIDTH_80),
              "cmd19 ch 36 derives 20/40/80 MHz widths");
        Check(chans[3].band == 1 && chans[3].channel == 52 &&
                  chans[3].flags == (APPLE_WIFI_CHAN_PASSIVE | APPLE_WIFI_CHAN_RADAR),
              "cmd19 ch 52 passive+radar");

        /* Truncated reply: count claims 50 entries, only 1 complete entry present */
        {
            const uint8_t trunc[] = { 50, 6, 0x00, 0, 0, 11, 0x00 };
            n = AppleWifiCentauriParseChannelList(trunc, sizeof(trunc), 0,
                                                  chans, APPLE_WIFI_MAX_SCAN_CHANNELS);
            Check(n == 1u && chans[0].channel == 6,
                  "cmd19 truncated reply clamped safely to 1 entry");
        }
    }
}

int
main(void)
{
    TestValidationAndParsing();
    TestWindowsGeoAndLocale();
    TestCountryIeAndConsensus();
    TestBandPlanAndCentauriCmd19();
    if (gFailures != 0) {
        fprintf(stderr, "WifiCountryTests: %d failure(s)\n", gFailures);
        return 1;
    }
    printf("WifiCountryTests: all failure-mode checks passed\n");
    return 0;
}
