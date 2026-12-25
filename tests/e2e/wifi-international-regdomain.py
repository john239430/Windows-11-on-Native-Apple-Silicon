#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end verification of international Wi-Fi country & regulatory support
across both Glass Wi-Fi drivers:
  - AppleBcmWifi (Broadcom M1/M2/M3)
  - AppleCentauriWifi (Apple N1 M5/M6)
  - AppleWifiCommon (shared regulatory, Windows Geo/Locale, 802.11d & cmd 19)

Compiles and runs an ASan/UBSan scenario binary linked directly against the
production C modules, runs all driver host suites, builds both real Windows
ARM64 kernel drivers against the pinned WDK/SDK (verifying reproducible builds
and PE/import contracts), and emits a SHA-256-fingerprinted verification
artifact.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

REPO = Path(__file__).resolve().parents[2]

HARNESS_C = r"""/* SPDX-License-Identifier: MIT */
#include "AppleWifiCommon/WifiCountry.h"
#include "AppleBcmWifi/AppleBcmWifiCore.h"
#include "AppleBcmWifi/AppleBcmWifiScanCore.h"

#include <stdio.h>
#include <string.h>

static int gFailures = 0;
static int gChecks = 0;

static void
Check(int Cond, const char *Label)
{
    gChecks++;
    if (!Cond) {
        fprintf(stderr, "FAIL: %s\n", Label);
        gFailures++;
    }
}

static size_t
ToU16(const char *S, uint16_t *Out, size_t Cap)
{
    size_t i = 0;
    while (S[i] != '\0' && i + 1u < Cap) {
        Out[i] = (uint16_t)(uint8_t)S[i];
        i++;
    }
    Out[i++] = 0u;
    return i;
}

static void
WriteLe16(uint8_t *P, uint16_t V)
{
    P[0] = (uint8_t)(V & 0xffu);
    P[1] = (uint8_t)((V >> 8) & 0xffu);
}

static void
WriteLe32(uint8_t *P, uint32_t V)
{
    P[0] = (uint8_t)(V & 0xffu);
    P[1] = (uint8_t)((V >> 8) & 0xffu);
    P[2] = (uint8_t)((V >> 16) & 0xffu);
    P[3] = (uint8_t)((V >> 24) & 0xffu);
}

/* Build a minimal Broadcom ESCAN_RESULT payload carrying one brcmf_bss_info_le
 * (v109 layout, 124-byte header) with the given BSSID, chanspec, and IE blob. */
static size_t
BuildBcmEscanResult(uint16_t SyncId, const uint8_t Bssid[6], uint16_t Chanspec,
                    const uint8_t *Ies, size_t IeLen, uint8_t *Out, size_t Cap)
{
    const size_t bssFixed = APPLE_BCM_WIFI_BSS_INFO_MIN_FIXED;
    size_t bssLen = bssFixed + IeLen;
    size_t total = APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES + bssLen;
    uint8_t *bss;

    if (total > Cap)
        return 0u;
    memset(Out, 0, total);
    /* brcmf_escan_result_le: buflen, version, sync_id, bss_count */
    WriteLe32(Out + 0, (uint32_t)total);
    WriteLe32(Out + 4, 1u);
    WriteLe16(Out + 8, SyncId);
    WriteLe16(Out + 10, 1u);

    bss = Out + APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES;
    WriteLe32(bss + 0, 109u);                   /* version */
    WriteLe32(bss + 4, (uint32_t)bssLen);       /* length */
    memcpy(bss + 8, Bssid, 6u);                 /* BSSID */
    WriteLe16(bss + 14, 100u);                  /* beacon_period */
    WriteLe16(bss + 16, 0x0411u);               /* capability */
    bss[18] = 4u;                               /* SSID_len */
    memcpy(bss + 19, "Euro", 4u);               /* SSID */
    WriteLe16(bss + 72, Chanspec);              /* chanspec */
    WriteLe16(bss + 78, (uint16_t)(int16_t)-55);/* RSSI */
    WriteLe16(bss + 116, (uint16_t)bssFixed);   /* ie_offset */
    WriteLe32(bss + 120, (uint32_t)IeLen);      /* ie_length */
    if (IeLen > 0u)
        memcpy(bss + bssFixed, Ies, IeLen);
    return total;
}

static void
Scenario1_BroadcomGermany(void)
{
    uint16_t u16[16];
    char alpha2[2] = { 0, 0 };
    struct apple_bcm_wifi_iovar_op op;
    struct apple_bcm_wifi_country fwCountry;
    uint8_t chanspecReply[4 + 4 * 5];
    struct apple_bcm_wifi_chanspec decoded[8];
    size_t n, i;
    int saw12 = 0, saw13 = 0;

    n = ToU16("94", u16, 16);
    Check(AppleWifiCountryParseWindowsNationUtf16(u16, n, alpha2) == 1 &&
              alpha2[0] == 'D' && alpha2[1] == 'E',
          "S1: Windows GeoID 94 resolves to DE");

    Check(AppleBcmWifiBuildCountrySetOp(&op, alpha2, 0) == 1,
          "S1: Broadcom country SET op (rev=0) built for DE");
    Check(op.command == APPLE_BCM_WIFI_C_SET_VAR && op.payload_length == 20u &&
              memcmp(op.payload, "country\0DE\0\0\0\0\0\0DE\0\0", 20u) == 0,
          "S1: Broadcom DE wire payload exact match");
    Check(AppleBcmWifiParseCountryReply(op.payload + 8, 12u, &fwCountry) == 1 &&
              fwCountry.rev == 0 && fwCountry.ccode[0] == 'D' && fwCountry.ccode[1] == 'E',
          "S1: Broadcom country GET reply decodes DE rev=0");

    /* Simulated CLM chanspecs list for DE: 2.4 GHz ch 1, 12, 13 + 5 GHz ch 36, 100 */
    memset(chanspecReply, 0, sizeof(chanspecReply));
    WriteLe32(chanspecReply + 0, 5u);
    WriteLe32(chanspecReply + 4,  AppleBcmWifiChanspecFromChannel(1u, 2u));
    WriteLe32(chanspecReply + 8,  AppleBcmWifiChanspecFromChannel(12u, 2u));
    WriteLe32(chanspecReply + 12, AppleBcmWifiChanspecFromChannel(13u, 2u));
    WriteLe32(chanspecReply + 16, AppleBcmWifiChanspecFromChannel(36u, 5u));
    WriteLe32(chanspecReply + 20, AppleBcmWifiChanspecFromChannel(100u, 5u));
    n = AppleBcmWifiParseChanspecList(chanspecReply, sizeof(chanspecReply),
                                      2u, decoded, 8u);
    Check(n == 5u, "S1: Broadcom chanspecs list decodes all 5 DE channels");
    for (i = 0u; i < n; i++) {
        if (decoded[i].band == APPLE_BCM_WIFI_BAND_2GHZ && decoded[i].channel == 12u)
            saw12 = (AppleWifiChannelCenterMhz(0u, 12u) == 2467u);
        if (decoded[i].band == APPLE_BCM_WIFI_BAND_2GHZ && decoded[i].channel == 13u)
            saw13 = (AppleWifiChannelCenterMhz(0u, 13u) == 2472u);
    }
    Check(saw12 && saw13, "S1: Broadcom DE exposes 2.4 GHz ch 12 (2467) & ch 13 (2472)");
}

static void
Scenario2_BroadcomJapanRevFallback(void)
{
    uint16_t u16[16];
    char alpha2[2] = { 0, 0 };
    struct apple_bcm_wifi_iovar_op op;
    struct apple_bcm_wifi_country fwCountry;
    uint16_t ch14Spec;
    uint32_t ch = 0, band = 0, width = 0;
    size_t n;

    n = ToU16("122", u16, 16);
    Check(AppleWifiCountryParseWindowsNationUtf16(u16, n, alpha2) == 1 &&
              alpha2[0] == 'J' && alpha2[1] == 'P',
          "S2: Windows GeoID 122 resolves to JP");
    Check(AppleBcmWifiBuildCountrySetOp(&op, alpha2, -1) == 1 &&
              op.payload[12] == 0xffu && op.payload[15] == 0xffu,
          "S2: Broadcom JP rev=-1 fallback encodes 0xffffffff");
    Check(AppleBcmWifiParseCountryReply(op.payload + 8, 12u, &fwCountry) == 1 &&
              fwCountry.rev == -1 && fwCountry.ccode[0] == 'J' && fwCountry.ccode[1] == 'P',
          "S2: Broadcom country GET reply decodes JP rev=-1");

    ch14Spec = AppleBcmWifiChanspecFromChannel(14u, 2u);
    Check(AppleBcmWifiChanspecDecode(ch14Spec, &ch, &band, &width) == 1 &&
              ch == 14u && band == 2u && width == 20u &&
              AppleWifiChannelCenterMhz(0u, 14u) == 2484u,
          "S2: Broadcom JP ch 14 chanspec decodes to 2.4 GHz 2484 MHz");
}

static void
Scenario3_80211dTravelerRoaming(void)
{
    /* Traveler with en-US Windows (.DEFAULT = US) arrives in Germany. */
    struct apple_wifi_country_votes votes;
    uint8_t escanBuf[256];
    struct apple_bcm_wifi_bss bss;
    uint32_t syncId = 0;
    uint16_t bssCount = 0;
    char ieCountry[2] = { 0, 0 };
    char resolved[2] = { 0, 0 };
    struct apple_bcm_wifi_iovar_op op;

    const uint8_t bssidRogue[6] = { 0x02, 0xaa, 0x00, 0x00, 0x00, 0x01 };
    const uint8_t bssidDe1[6]   = { 0x02, 0xde, 0x00, 0x00, 0x00, 0x01 };
    const uint8_t bssidDe2[6]   = { 0x02, 0xde, 0x00, 0x00, 0x00, 0x02 };
    const uint8_t ieFr[] = { 0, 4, 'R', 'o', 'g', 'u', 7, 6, 'F', 'R', ' ', 1, 13, 20 };
    const uint8_t ieDe[] = { 0, 4, 'E', 'u', 'r', 'o', 7, 6, 'D', 'E', ' ', 1, 13, 20 };
    uint16_t ch13 = AppleBcmWifiChanspecFromChannel(13u, 2u);
    size_t len;
    int rep;

    AppleWifiCountryVotesReset(&votes);

    /* 5 beacons from one rogue FR AP -> deduplicated to 1 vote -> cannot
     * override unpinned US (MinVotes=2). */
    for (rep = 0; rep < 5; rep++) {
        len = BuildBcmEscanResult(7u, bssidRogue, ch13, ieFr, sizeof(ieFr),
                                  escanBuf, sizeof(escanBuf));
        Check(AppleBcmWifiParseEscanResult(escanBuf, len, &syncId, &bssCount, &bss) == 1,
              "S3: parse ESCAN_RESULT from rogue AP");
        Check(AppleWifiParseCountryIe(bss.ies, bss.ie_length, ieCountry) == 1 &&
                  ieCountry[0] == 'F' && ieCountry[1] == 'R',
              "S3: extract FR from ESCAN_RESULT IEs");
        AppleWifiCountryVotesAdd(&votes, bss.bssid, ieCountry);
    }
    Check(votes.count == 1u, "S3: single AP repeated beacons deduplicated to 1 vote");
    Check(AppleWifiCountryVotesResolve(&votes, 2u, resolved) == 0,
          "S3: 1 vote does not override unpinned OS default");

    /* 1st DE AP -> 1 FR vs 1 DE -> tie -> refused. */
    len = BuildBcmEscanResult(7u, bssidDe1, ch13, ieDe, sizeof(ieDe),
                              escanBuf, sizeof(escanBuf));
    Check(AppleBcmWifiParseEscanResult(escanBuf, len, &syncId, &bssCount, &bss) == 1 &&
              AppleWifiParseCountryIe(bss.ies, bss.ie_length, ieCountry) == 1,
          "S3: parse ESCAN_RESULT from DE AP 1");
    AppleWifiCountryVotesAdd(&votes, bss.bssid, ieCountry);
    Check(AppleWifiCountryVotesResolve(&votes, 2u, resolved) == 0,
          "S3: 1-vs-1 tie refused");

    /* 2nd DE AP -> 2 DE vs 1 FR -> strict majority -> adopts DE. */
    len = BuildBcmEscanResult(7u, bssidDe2, ch13, ieDe, sizeof(ieDe),
                              escanBuf, sizeof(escanBuf));
    Check(AppleBcmWifiParseEscanResult(escanBuf, len, &syncId, &bssCount, &bss) == 1 &&
              AppleWifiParseCountryIe(bss.ies, bss.ie_length, ieCountry) == 1,
          "S3: parse ESCAN_RESULT from DE AP 2");
    AppleWifiCountryVotesAdd(&votes, bss.bssid, ieCountry);
    Check(AppleWifiCountryVotesResolve(&votes, 2u, resolved) == 1 &&
              resolved[0] == 'D' && resolved[1] == 'E',
          "S3: 2-vs-1 strict majority adopts DE");
    Check(AppleBcmWifiBuildCountrySetOp(&op, resolved, 0) == 1,
          "S3: adopted 802.11d country DE builds valid Broadcom SET op");
}

static void
Scenario4_CentauriN1ProtocolAndChannels(void)
{
    char alpha2[2] = { 0, 0 };
    uint8_t cmd10Reply[3] = { 'G', 'B', 1 };
    /* Simulated firmware cmd 19 (getChannelList) reply for GB/DE:
     * ch 1 (2.4G active), ch 12 (2.4G passive), ch 13 (2.4G passive),
     * ch 36 (5G active), ch 38 (5G 40MHz), ch 42 (5G 80MHz), ch 50 (5G 160MHz),
     * ch 52 (5G passive+radar), ch 100 (5G passive+radar), ch 149 (5G active),
     * ch 1 (6G active -> filtered when Include6Ghz=0). */
    const uint8_t cmd19Reply[] = {
        11,
        1,   0x00, 0, 0,
        12,  0x10, 0, 0,
        13,  0x10, 0, 0,
        36,  0x01, 0, 0,
        38,  0x05, 0, 0,
        42,  0x09, 0, 0,
        50,  0x0d, 0, 0,
        52,  0x51, 0, 0,
        100, 0x51, 0, 0,
        149, 0x01, 0, 0,
        1,   0x02, 0, 0,
    };
    struct apple_wifi_reg_channel chans[APPLE_WIFI_MAX_SCAN_CHANNELS];
    size_t n;
    uint8_t tlv104Byte2_ch13, tlv104Byte2_ch52;

    /* Firmware cmd 10 reply parsing */
    Check(AppleWifiCountryParseBytes(cmd10Reply, sizeof(cmd10Reply), alpha2) == 1 &&
              alpha2[0] == 'G' && alpha2[1] == 'B',
          "S4: Centauri cmd 10 reply {G,B,1} adopts GB");

    /* Firmware cmd 19 parsing */
    n = AppleWifiCentauriParseChannelList(cmd19Reply, sizeof(cmd19Reply), 0,
                                          chans, APPLE_WIFI_MAX_SCAN_CHANNELS);
    Check(n == 7u, "S4: Centauri cmd 19 parses 7 primary 2.4/5 GHz channels");
    Check(chans[2].channel == 13u && chans[2].band == 0u &&
              chans[2].flags == APPLE_WIFI_CHAN_PASSIVE,
          "S4: Centauri cmd 19 preserves ch 13 CHANNEL_PASSIVE");
    Check(chans[3].channel == 36u && chans[3].band == 1u &&
              chans[3].widths == (APPLE_WIFI_WIDTH_20 | APPLE_WIFI_WIDTH_40 |
                                  APPLE_WIFI_WIDTH_80 | APPLE_WIFI_WIDTH_160),
          "S4: Centauri cmd 19 derives 20/40/80/160 MHz widths on ch 36");
    Check(chans[4].channel == 52u &&
              chans[4].flags == (APPLE_WIFI_CHAN_PASSIVE | APPLE_WIFI_CHAN_RADAR),
          "S4: Centauri cmd 19 preserves DFS ch 52 CHANNEL_PASSIVE|CHANNEL_RADAR");

    /* Verify exact scan TLV 0x104 byte 2 encoding matches Linux t6050 */
    tlv104Byte2_ch13 = (uint8_t)((chans[2].band & 3u) | chans[2].flags);
    tlv104Byte2_ch52 = (uint8_t)((chans[4].band & 3u) | chans[4].flags);
    Check(tlv104Byte2_ch13 == 0x10u, "S4: TLV 0x104 ch 13 byte2 == 0x10 (2.4G passive)");
    Check(tlv104Byte2_ch52 == 0x51u, "S4: TLV 0x104 ch 52 byte2 == 0x51 (5G passive+radar)");

    /* Capabilities table in world/auto mode covers full 1..14 + 36..177 */
    n = AppleWifiCountryBuildBandPlan(NULL, 1, chans, APPLE_WIFI_MAX_SCAN_CHANNELS);
    Check(n == 42u, "S4: world/auto capabilities table publishes 14 (2.4G) + 28 (5G) channels");
}

static void
Scenario5_GlobalGeoAndLocaleCoverage(void)
{
    static const struct { uint32_t geo; char a; char b; } cases[] = {
        { 244u, 'U', 'S' }, { 39u,  'C', 'A' }, { 242u, 'G', 'B' },
        { 94u,  'D', 'E' }, { 84u,  'F', 'R' }, { 217u, 'E', 'S' },
        { 118u, 'I', 'T' }, { 176u, 'N', 'L' }, { 221u, 'S', 'E' },
        { 223u, 'C', 'H' }, { 191u, 'P', 'L' }, { 177u, 'N', 'O' },
        { 61u,  'D', 'K' }, { 77u,  'F', 'I' }, { 68u,  'I', 'E' },
        { 14u,  'A', 'T' }, { 21u,  'B', 'E' }, { 122u, 'J', 'P' },
        { 134u, 'K', 'R' }, { 45u,  'C', 'N' }, { 237u, 'T', 'W' },
        { 104u, 'H', 'K' }, { 215u, 'S', 'G' }, { 12u,  'A', 'U' },
        { 183u, 'N', 'Z' }, { 113u, 'I', 'N' }, { 32u,  'B', 'R' },
        { 166u, 'M', 'X' }, { 11u,  'A', 'R' }, { 46u,  'C', 'L' },
        { 209u, 'Z', 'A' }, { 224u, 'A', 'E' }, { 205u, 'S', 'A' },
        { 117u, 'I', 'L' }, { 235u, 'T', 'R' }, { 241u, 'U', 'A' },
        { 227u, 'T', 'H' }, { 251u, 'V', 'N' }, { 167u, 'M', 'Y' },
        { 111u, 'I', 'D' }, { 201u, 'P', 'H' },
    };
    static const struct { const char *loc; char a; char b; } locales[] = {
        { "en-GB", 'G', 'B' }, { "de-DE", 'D', 'E' }, { "ja-JP", 'J', 'P' },
        { "zh-Hans-CN", 'C', 'N' }, { "zh-Hant-TW", 'T', 'W' },
        { "pt-BR", 'B', 'R' }, { "fr-CA", 'C', 'A' }, { "sr-Cyrl-RS", 'R', 'S' },
    };
    size_t i;
    char out[2];
    uint16_t u16[32];

    for (i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
        Check(AppleWifiCountryFromWindowsGeoId(cases[i].geo, out) == 1 &&
                  out[0] == cases[i].a && out[1] == cases[i].b,
              "S5: GeoID matches official Microsoft table");
    }
    for (i = 0u; i < sizeof(locales) / sizeof(locales[0]); i++) {
        size_t n = ToU16(locales[i].loc, u16, 32);
        Check(AppleWifiCountryFromLocaleNameUtf16(u16, n, out) == 1 &&
                  out[0] == locales[i].a && out[1] == locales[i].b,
              "S5: BCP-47 LocaleName extracts region");
    }
}

int
main(void)
{
    Scenario1_BroadcomGermany();
    Scenario2_BroadcomJapanRevFallback();
    Scenario3_80211dTravelerRoaming();
    Scenario4_CentauriN1ProtocolAndChannels();
    Scenario5_GlobalGeoAndLocaleCoverage();
    if (gFailures != 0) {
        fprintf(stderr, "E2E regulatory harness: %d failure(s) out of %d checks\n",
                gFailures, gChecks);
        return 1;
    }
    printf("E2E regulatory harness: all %d checks passed\n", gChecks);
    return 0;
}
"""


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def run_step(label: str, cmd: list[str], out: Path, env: dict[str, str] | None = None) -> dict:
    proc = subprocess.run(cmd, cwd=REPO, env=env, text=True, capture_output=True)
    log = out / f"{label}.log"
    log.write_text(json.dumps(cmd) + "\n" + proc.stdout + proc.stderr)
    if proc.returncode != 0:
        raise RuntimeError(f"{label} failed (rc={proc.returncode}); see {log}\n{proc.stdout}{proc.stderr}")
    return {
        "step": label,
        "exit_code": proc.returncode,
        "log": str(log.name),
        "log_sha256": sha256(log),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, required=True, help="new directory for E2E evidence artifact")
    args = ap.parse_args()

    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)

    env = os.environ.copy()
    if "AURORA_ASAHI_WORKSPACE" not in env:
        default_ws = REPO.parent / "common/build/asahi-workspace"
        if default_ws.is_dir():
            env["AURORA_ASAHI_WORKSPACE"] = str(default_ws)

    steps = []

    # 1. Compile and execute E2E international regulatory scenario binary under ASan+UBSan
    harness_src = out / "regdomain-e2e-harness.c"
    harness_bin = out / "regdomain-e2e-harness"
    harness_src.write_text(HARNESS_C)
    cc = env.get("CC", shutil.which("clang") or "cc")
    steps.append(run_step(
        "compile-e2e-harness",
        [
            cc, "-std=c11", "-Wall", "-Wextra", "-Wpedantic", "-Wconversion", "-Werror",
            "-O2", "-g", "-fsanitize=address,undefined",
            "-I", str(REPO / "drivers"),
            "-I", str(REPO / "drivers/AppleBcmWifi"),
            str(REPO / "drivers/AppleWifiCommon/WifiCountry.c"),
            str(REPO / "drivers/AppleBcmWifi/AppleBcmWifiCore.c"),
            str(REPO / "drivers/AppleBcmWifi/AppleBcmWifiScanCore.c"),
            str(REPO / "drivers/AppleBcmWifi/AppleBcmWifiSignedBoot.c"),
            str(harness_src),
            "-o", str(harness_bin),
        ],
        out, env,
    ))
    steps.append(run_step("run-e2e-harness", [str(harness_bin)], out, env))

    # 2. Run AppleWifiCommon & AppleBcmWifi host suites
    steps.append(run_step("apple-wifi-common-host", ["bash", "drivers/AppleWifiCommon/tests/run-host.sh"], out, env))
    steps.append(run_step("apple-bcm-wifi-host", [sys.executable, "tools/driver", "test", "bcm-wifi"], out, env))

    # 3. Build real Windows ARM64 AppleBcmWifi.sys
    bcm_out = out / "apple-bcm-wifi-arm64"
    bcm_env = env.copy()
    bcm_env["OUT_DIR"] = str(bcm_out)
    steps.append(run_step("build-bcm-wifi-arm64", [sys.executable, "tools/driver", "build", "bcm-wifi"], out, bcm_env))

    # 4. Run full Centauri reproducible Windows ARM64 build + verify E2E suite (20 checks)
    centauri_out = out / "centauri-wireless-e2e"
    steps.append(run_step(
        "test-centauri-wireless-arm64",
        [sys.executable, "tools/driver", "test", "centauri-wireless", "--out", str(centauri_out)],
        out, env,
    ))

    tracked_sources = [
        "drivers/AppleWifiCommon/WifiCountry.h",
        "drivers/AppleWifiCommon/WifiCountry.c",
        "drivers/AppleWifiCommon/WifiCountryWin.h",
        "drivers/AppleBcmWifi/AppleBcmWifi.h",
        "drivers/AppleBcmWifi/AppleBcmWifi.c",
        "drivers/AppleBcmWifi/AppleBcmWifiCore.h",
        "drivers/AppleBcmWifi/AppleBcmWifiCore.c",
        "drivers/AppleBcmWifi/AppleBcmWifiHardware.h",
        "drivers/AppleBcmWifi/AppleBcmWifiHardware.c",
        "drivers/AppleBcmWifi/AppleBcmWifiWdi.h",
        "drivers/AppleBcmWifi/AppleBcmWifiWdi.c",
        "drivers/AppleCentauriWifi/CentauriWifi.h",
        "drivers/AppleCentauriWifi/CentauriWifiScan.h",
        "drivers/AppleCentauriWifi/AppleCentauriWifi.c",
        "drivers/AppleCentauriWifi/CentauriWifiRadio.c",
        "drivers/AppleCentauriWifi/CentauriWifiCx.cpp",
    ]
    bcm_sys = bcm_out / "AppleBcmWifi.sys"
    centauri_sys = centauri_out / "build-1/AppleCentauriWifi/AppleCentauriWifi.sys"
    centauri_result = json.loads((centauri_out / "e2e-result.json").read_text())

    artifact = {
        "schema_version": 1,
        "result": "passed",
        "drivers": {
            "AppleBcmWifi.sys": {
                "path": str(bcm_sys.relative_to(out)),
                "size_bytes": bcm_sys.stat().st_size,
                "sha256": sha256(bcm_sys),
            },
            "AppleCentauriWifi.sys": {
                "path": str(centauri_sys.relative_to(out)),
                "size_bytes": centauri_sys.stat().st_size,
                "sha256": sha256(centauri_sys),
            },
        },
        "centauri_build_verify_cases": len(centauri_result["cases"]),
        "steps": steps,
        "sources": {rel: sha256(REPO / rel) for rel in tracked_sources},
        "reproduce": "python3 tests/e2e/wifi-international-regdomain.py --out <new-dir>",
    }
    artifact_path = out / "wifi-international-regdomain-e2e.json"
    artifact_path.write_text(json.dumps(artifact, indent=2, sort_keys=True) + "\n")
    print(f"PASS: international Wi-Fi regdomain E2E verified ({len(steps)} stages); artifact: {artifact_path}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        raise SystemExit(1)
