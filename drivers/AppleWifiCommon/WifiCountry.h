/* SPDX-License-Identifier: MIT */
#ifndef APPLE_WIFI_COUNTRY_H
#define APPLE_WIFI_COUNTRY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Shared international Wi-Fi regulatory & country-code logic for both Apple
 * Silicon Windows Wi-Fi drivers (AppleBcmWifi on M1-M3 Broadcom and
 * AppleCentauriWifi on M5/M6 Apple N1).
 *
 * Pure C11/C17 with zero WDK/OS dependencies so both kernel drivers and
 * portable host/E2E verification harnesses compile the exact same code.
 */

/* Band indices matching both Centauri firmware (0=2.4, 1=5, 2=6) and
 * AppleBcmWifi's WdiBandIndex(). */
#define APPLE_WIFI_REG_BAND_24GHZ 0u
#define APPLE_WIFI_REG_BAND_5GHZ  1u
#define APPLE_WIFI_REG_BAND_6GHZ  2u

/* Channel flags matching Linux apple/centauri t6050 firmware_report(19) and
 * scan TLV 0x104 byte 2 bits (CHANNEL_PASSIVE = BIT(4), CHANNEL_RADAR = BIT(6)). */
#define APPLE_WIFI_CHAN_PASSIVE   0x10u
#define APPLE_WIFI_CHAN_RADAR     0x40u

/* Supported channel widths bitmask on a primary 20 MHz channel. */
#define APPLE_WIFI_WIDTH_20       0x01u
#define APPLE_WIFI_WIDTH_40       0x02u
#define APPLE_WIFI_WIDTH_80       0x04u
#define APPLE_WIFI_WIDTH_160      0x08u

/* Maximum 20 MHz primary channels across 2.4 GHz (14) + 5 GHz (28) = 42. */
#define APPLE_WIFI_MAX_24GHZ_CHANNELS 14u
#define APPLE_WIFI_MAX_5GHZ_CHANNELS  28u
#define APPLE_WIFI_MAX_SCAN_CHANNELS  48u

/* Source provenance for telemetry & policy decisions (e.g. pinned registry
 * overrides are never replaced by 802.11d beacons). */
enum apple_wifi_country_source {
    APPLE_WIFI_COUNTRY_SRC_NONE = 0,
    APPLE_WIFI_COUNTRY_SRC_REGISTRY = 1,    /* Explicit WifiCountry override (pinned) */
    APPLE_WIFI_COUNTRY_SRC_WINDOWS_GEO = 2, /* Windows Geo Name / Nation ID */
    APPLE_WIFI_COUNTRY_SRC_WINDOWS_LOCALE = 3, /* Windows LocaleName region subtag */
    APPLE_WIFI_COUNTRY_SRC_FIRMWARE = 4,    /* Firmware default (cmd 10 / GET country) */
    APPLE_WIFI_COUNTRY_SRC_80211D = 5       /* Consensus from scanned 802.11d Country IEs */
};

struct apple_wifi_reg_channel {
    uint8_t channel;
    uint8_t band;          /* APPLE_WIFI_REG_BAND_* */
    uint8_t flags;         /* APPLE_WIFI_CHAN_PASSIVE | APPLE_WIFI_CHAN_RADAR */
    uint8_t widths;        /* APPLE_WIFI_WIDTH_* bitmask */
    uint16_t center_mhz;
};

/*
 * BSSID-deduplicated 802.11d Country IE vote tracker for one scan pass.
 * Deduplicating by BSSID prevents a single AP sending repeated beacons from
 * outvoting multiple surrounding APs.
 */
#define APPLE_WIFI_COUNTRY_VOTE_MAX_AP 32u

struct apple_wifi_country_vote_entry {
    uint8_t bssid[6];
    char alpha2[2];
};

struct apple_wifi_country_votes {
    uint32_t count;
    struct apple_wifi_country_vote_entry entries[APPLE_WIFI_COUNTRY_VOTE_MAX_AP];
};

/*
 * Validate an ISO-3166-1 alpha-2 country code for regulatory programming.
 * Requires two uppercase ASCII letters 'A'..'Z' and rejects world/unassigned
 * placeholder codes ("XX", "XZ", "ZZ") matching Linux brcmfmac and centauri.
 */
int AppleWifiCountryIsValid(const char Code[2]);

/*
 * Parse a registry/wire country byte sequence (REG_BINARY 2 or 3 bytes, or
 * ASCII text) into uppercase ISO-3166-1 alpha-2. Accepts optional third byte
 * only when it is NUL, 1 (Centauri env), ' ', 'I', or 'O' (802.11d env).
 * Rejects invalid/placeholder codes and oversized/malformed inputs.
 */
int AppleWifiCountryParseBytes(const uint8_t *Data, size_t Length, char Out[2]);

/*
 * Parse a UTF-16LE REG_SZ string (e.g. L"DE", L"jp", L"US\0") into uppercase
 * ISO-3166-1 alpha-2. CharCount is in UTF-16 code units (not bytes).
 */
int AppleWifiCountryParseUtf16(const uint16_t *Chars, size_t CharCount,
                               char Out[2]);

/*
 * Parse a decimal UTF-16LE Windows GeoID ("Nation" value under
 * Control Panel\International\Geo, e.g. L"244" -> "US", L"94" -> "DE",
 * L"122" -> "JP") into uppercase ISO-3166-1 alpha-2.
 */
int AppleWifiCountryFromWindowsGeoId(uint32_t GeoId, char Out[2]);
int AppleWifiCountryParseWindowsNationUtf16(const uint16_t *Chars,
                                            size_t CharCount, char Out[2]);

/*
 * Extract an ISO-3166-1 alpha-2 region subtag from a BCP-47 Windows
 * LocaleName (e.g. L"de-DE" -> "DE", L"zh-Hans-CN" -> "CN", L"ja-JP" -> "JP").
 * Rejects neutral locales (L"en"), script-only tags (L"sr-Latn"), and numeric
 * UN M.49 regions (L"es-419").
 */
int AppleWifiCountryFromLocaleNameUtf16(const uint16_t *Chars,
                                        size_t CharCount, char Out[2]);

/*
 * Walk bounded 802.11 Information Elements (after the 12-byte fixed beacon/probe
 * body) and extract the 2-letter ISO-3166-1 alpha-2 country code from Element
 * ID 7 (Country IE, IEEE 802.11-2020 section 9.4.2.9). Fails closed on any
 * truncated IE before or at EID 7.
 */
int AppleWifiParseCountryIe(const uint8_t *Ies, size_t IesLength, char Out[2]);

/* 802.11d consensus vote tracking across distinct BSSIDs in a scan. */
void AppleWifiCountryVotesReset(struct apple_wifi_country_votes *Votes);
void AppleWifiCountryVotesAdd(struct apple_wifi_country_votes *Votes,
                              const uint8_t Bssid[6], const char Alpha2[2]);

/*
 * Resolve a consensus country code from accumulated votes.
 *   - Requires at least MinVotes distinct voting BSSIDs (use 1 when adopting
 *     from world/unset domain, 2 when overriding an unpinned OS default).
 *   - When total votes >= 2, requires a strict majority (winner * 2 > total)
 *     so ties never flap the regulatory domain.
 * Returns 1 and writes Out[0..1] on consensus, 0 otherwise.
 */
int AppleWifiCountryVotesResolve(const struct apple_wifi_country_votes *Votes,
                                 uint32_t MinVotes, char Out[2]);

/*
 * Return center frequency in MHz for a 2.4 GHz (1..14), 5 GHz (36..177), or
 * 6 GHz (1..233) primary channel, or 0 if invalid.
 */
uint16_t AppleWifiChannelCenterMhz(uint8_t Band, uint8_t Channel);

/*
 * Build a regulatory-aware 2.4 GHz + 5 GHz channel list for a given country
 * (or world-safe baseline when Alpha2 == NULL or invalid).
 *   - 2.4 GHz:
 *       FCC/11-ch countries (US, CA, TW, PR, VI, GU, AS, MP, FM, MH, PW): 1..11
 *       Japan (JP): 1..14 (ch 14 passive)
 *       ETSI / ROW: 1..13
 *       World/auto (NULL): 1..13 (ch 12-13 marked APPLE_WIFI_CHAN_PASSIVE)
 *   - 5 GHz:
 *       36..48 (UNII-1), 52..64 (DFS passive+radar), 100..144 (DFS passive+radar),
 *       149..165 (omitted for JP; passive in world/auto),
 *       169..177 (included for UNII-4 countries: US, CA, etc.)
 *
 * When ForCapabilities != 0 and Alpha2 is NULL/auto (or unpinned), includes
 * 2.4 GHz 1..14 and 5 GHz 36..177 so WiFiCx's one-shot channel-frequency table
 * can accept any international BSS once firmware/802.11d activates a country,
 * while firmware / scan channel lists strictly govern over-the-air scanning.
 */
size_t AppleWifiCountryBuildBandPlan(const char *Alpha2, int ForCapabilities,
                                     struct apple_wifi_reg_channel *Out,
                                     size_t Capacity);

/*
 * Parse Apple Centauri (N1) firmware command 19 (getChannelList) reply payload
 * into 20 MHz primary channels with exact firmware passive/radar flags and
 * supported 40/80/160 MHz width bits (matching Linux t6050/centauri_wifi.c).
 *
 * Wire format:
 *   Payload[0] = entry count (clamped to (Size - 1) / 4)
 *   Entry i at Payload + 1 + 4*i:
 *     entry[0] = channel number (center channel for >=40 MHz)
 *     entry[1] bits 0-1: band (0=2.4, 1=5, 2=6)
 *     entry[1] bits 2-3: width code (0=20, 1=40, 2=80, 3=160 MHz)
 *     entry[1] bit 4:    CHANNEL_PASSIVE (0x10)
 *     entry[1] bit 6:    CHANNEL_RADAR   (0x40)
 *
 * If Include6Ghz == 0, 6 GHz entries are omitted (N1 Windows currently
 * advertises 2.4 + 5 GHz only because SAE is not exposed by firmware).
 */
size_t AppleWifiCentauriParseChannelList(const uint8_t *Payload, size_t Size,
                                         int Include6Ghz,
                                         struct apple_wifi_reg_channel *Out,
                                         size_t Capacity);

#ifdef __cplusplus
}
#endif

#endif
