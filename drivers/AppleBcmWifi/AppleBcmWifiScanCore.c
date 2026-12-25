/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiScanCore.h"

#include <string.h>

/*
 * Sanity on the derived sizes, so a bad edit to one of the layout constants
 * fails the build rather than the firmware.
 */
_Static_assert(APPLE_BCM_WIFI_ESCAN_CHANNEL_LIST_OFFSET == 72u,
               "escan v1 channel_list no longer starts at +72");
_Static_assert(APPLE_BCM_WIFI_ESCAN_V2_CHANNEL_LIST_OFFSET == 80u,
               "escan v2 channel_list no longer starts at +80");
_Static_assert(APPLE_BCM_WIFI_ESCAN_REQUEST_MAX_BYTES == 344u,
               "escan v1 request worst case changed");
_Static_assert(APPLE_BCM_WIFI_ESCAN_REQUEST_ANY_MAX_BYTES == 352u,
               "escan any-version request worst case changed");
_Static_assert(APPLE_BCM_WIFI_SCAN_ABORT_V1_BYTES == 66u,
               "v1 scan abort payload size changed");
_Static_assert(APPLE_BCM_WIFI_SCAN_ABORT_V2_BYTES == 74u,
               "v2 scan abort payload size changed");
_Static_assert(APPLE_BCM_WIFI_BEACON_OVERHEAD_BYTES == 12u,
               "WiFiCx beacon/probe-response blob is the frame BODY only: "
               "8-byte timestamp + 2-byte interval + 2-byte capability, no MAC");

/* ------------------------------------------------------------------ */
/* Little-endian primitives. Everything on this wire is little-endian, */
/* including the 802.11 fixed fields in the synthesized beacon.        */
/* ------------------------------------------------------------------ */

static uint16_t
AppleBcmScanReadLe16(const uint8_t *Bytes)
{
    return (uint16_t)((uint16_t)Bytes[0] | (uint16_t)((uint16_t)Bytes[1] << 8));
}

static uint32_t
AppleBcmScanReadLe32(const uint8_t *Bytes)
{
    return (uint32_t)Bytes[0] | ((uint32_t)Bytes[1] << 8) |
           ((uint32_t)Bytes[2] << 16) | ((uint32_t)Bytes[3] << 24);
}

static void
AppleBcmScanWriteLe16(uint8_t *Bytes, uint16_t Value)
{
    Bytes[0] = (uint8_t)(Value & 0xffu);
    Bytes[1] = (uint8_t)((Value >> 8) & 0xffu);
}

static void
AppleBcmScanWriteLe32(uint8_t *Bytes, uint32_t Value)
{
    Bytes[0] = (uint8_t)(Value & 0xffu);
    Bytes[1] = (uint8_t)((Value >> 8) & 0xffu);
    Bytes[2] = (uint8_t)((Value >> 16) & 0xffu);
    Bytes[3] = (uint8_t)((Value >> 24) & 0xffu);
}

/* ------------------------------------------------------------------ */
/* A. The escan request.                                              */
/* ------------------------------------------------------------------ */

/*
 * The per-version geometry of a scan-parameter body. Offsets are within the
 * PARAMS body (i.e. after the 8-byte escan header when one is present):
 *
 *   v1  struct brcmf_scan_params_le     (fwil_types.h:405-439)
 *   v2  struct brcmf_scan_params_v2_le  (fwil_types.h:441-481) -- an 8-byte
 *       version/length prologue shifts everything, and scan_type widens
 *       from u8 to __le32 (its own former slot at v1's +43 becoming the
 *       PAD's neighbour).
 */
struct apple_bcm_wifi_scan_geometry {
    size_t fixed_bytes;    /* offsetof(channel_list)             */
    size_t ssid_le_off;    /* the fixed wildcard ssid_le         */
    size_t bssid_off;
    size_t bss_type_off;
    size_t scan_type_off;
    size_t scan_type_bytes; /* 1 (u8, v1) or 4 (__le32, v2)      */
    size_t nprobes_off;    /* nprobes/active/passive/home run consecutively */
    size_t channel_num_off;
};

static const struct apple_bcm_wifi_scan_geometry *
AppleBcmWifiScanGeometry(uint32_t ScanVersion)
{
    static const struct apple_bcm_wifi_scan_geometry v1 = {
        APPLE_BCM_WIFI_SCAN_PARAMS_FIXED_BYTES, /* 64 */
        0u, 36u, 42u, 43u, 1u, 44u, 60u,
    };
    static const struct apple_bcm_wifi_scan_geometry v2 = {
        APPLE_BCM_WIFI_SCAN_PARAMS_V2_FIXED_BYTES, /* 72 */
        4u, 40u, 46u, 48u, 4u, 52u, 68u,
    };

    if (ScanVersion == APPLE_BCM_WIFI_ESCAN_VERSION)
        return &v1;
    if (ScanVersion == APPLE_BCM_WIFI_ESCAN_VERSION_V2)
        return &v2;
    /* v3 (brcmf_scan_params_v3_le) is byte-identical to v2 -- the only changed
     * field is v2's PAD, renamed "ssid_type" and defaulting to 0, which a
     * zeroed v2 body already carries. So v3 reuses the v2 geometry verbatim;
     * only the stamped version differs (handled by every "!= v1" gate below).
     * This is the J414s firmware's reported scan version. */
    if (ScanVersion == APPLE_BCM_WIFI_ESCAN_VERSION_V3)
        return &v2;
    /* 0 is "scan_ver was never read" and 4 is a layout this module does not
     * implement; both are refused rather than guessed at. */
    return NULL;
}

/*
 * The default parameter block brcmf_scan_param_set_defaults() writes
 * (scan_param.c:14-26), laid into an already-zeroed params body:
 *
 *     eth_broadcast_addr(bssid);          scan_param.c:19
 *     bss_type    = DOT11_BSSTYPE_ANY;    scan_param.c:20
 *     channel_num = 0;                    scan_param.c:21
 *     nprobes = active_time = passive_time = home_time = -1;
 *                                         scan_param.c:22-25
 *
 * scan_type is deliberately not touched here: upstream leaves it at the
 * kzalloc zero and only assigns it later (scan_param.c:165), and zero is
 * BRCMF_SCANTYPE_ACTIVE (fwil_types.h:61) anyway. For v2 this also writes
 * the version prologue (scan_param.c:196); the length field is the
 * builder's to fill once it knows the total.
 */
static void
AppleBcmWifiWriteScanDefaults(uint8_t *ParamsBase,
                              const struct apple_bcm_wifi_scan_geometry *Geo,
                              uint32_t ScanVersion)
{
    if (ScanVersion != APPLE_BCM_WIFI_ESCAN_VERSION) {
        AppleBcmScanWriteLe16(ParamsBase + 0, (uint16_t)ScanVersion);
        /* +2 length: filled by the caller. */
    }
    /* ssid_le already zero: len 0, SSID all zero. */
    memset(ParamsBase + Geo->bssid_off, 0xff, 6); /* bssid: broadcast */
    ParamsBase[Geo->bss_type_off] = (uint8_t)APPLE_BCM_WIFI_DOT11_BSSTYPE_ANY;
    AppleBcmScanWriteLe32(ParamsBase + Geo->nprobes_off + 0, 0xffffffffu);
    AppleBcmScanWriteLe32(ParamsBase + Geo->nprobes_off + 4, 0xffffffffu);
    AppleBcmScanWriteLe32(ParamsBase + Geo->nprobes_off + 8, 0xffffffffu);
    AppleBcmScanWriteLe32(ParamsBase + Geo->nprobes_off + 12, 0xffffffffu);
    AppleBcmScanWriteLe32(ParamsBase + Geo->channel_num_off, 0u);
}

static void
AppleBcmWifiWriteScanType(uint8_t *ParamsBase,
                          const struct apple_bcm_wifi_scan_geometry *Geo,
                          uint32_t ScanType)
{
    if (Geo->scan_type_bytes == 4u)
        AppleBcmScanWriteLe32(ParamsBase + Geo->scan_type_off, ScanType);
    else
        ParamsBase[Geo->scan_type_off] = (uint8_t)ScanType;
}

static void
AppleBcmWifiWriteEscanHeader(uint8_t *Buffer, uint32_t Version,
                             uint16_t Action, uint16_t SyncId)
{
    /* brcmf_run_escan (cfg80211.c:1135-1137): the header's version is the
     * NEGOTIATED scan version, not a constant 1. */
    AppleBcmScanWriteLe32(Buffer + 0, Version);
    AppleBcmScanWriteLe16(Buffer + 4, Action);
    AppleBcmScanWriteLe16(Buffer + 6, SyncId);
}

size_t
AppleBcmWifiBuildEscanRequestVersioned(
    const struct apple_bcm_wifi_scan_request *Request, uint32_t ScanVersion,
    uint8_t *Buffer, size_t BufferCapacity)
{
    const struct apple_bcm_wifi_scan_geometry *geo;
    size_t channelBytes;
    size_t channelListOffset;
    size_t ssidOffset;
    size_t total;
    size_t i;
    uint8_t *params;
    int bssidIsZero;

    if (Request == NULL || Buffer == NULL) {
        return 0;
    }
    geo = AppleBcmWifiScanGeometry(ScanVersion);
    if (geo == NULL) {
        return 0;
    }
    /* sync_id is __le16 on the wire (fwil_types.h:569); anything wider would
     * be silently truncated and would never match the echoed result. */
    if (Request->sync_id > 0xffffu) {
        return 0;
    }
    if (Request->ssid_count > APPLE_BCM_WIFI_SCAN_MAX_SSIDS) {
        return 0;
    }
    if (Request->channel_count > APPLE_BCM_WIFI_SCAN_MAX_CHANNELS) {
        return 0;
    }
    for (i = 0; i < Request->ssid_count; i++) {
        if (Request->ssids[i].length > 32u) {
            return 0;
        }
    }
    for (i = 0; i < Request->channel_count; i++) {
        /* A zero chanspec means channel 0, which does not exist in any band.
         * It is the signature of an uninitialised array, and the firmware
         * would either reject the whole scan or dwell on nothing. */
        if (Request->channels[i] == 0u) {
            return 0;
        }
    }

    channelBytes = (size_t)Request->channel_count * 2u;
    channelListOffset = APPLE_BCM_WIFI_ESCAN_HEADER_BYTES + geo->fixed_bytes;
    /* roundup(offsetof(channel_list) + 2 * n_channels, sizeof(u32)),
     * scan_param.c:140 and :153-156 (identically :218-224 for v2). The
     * offset itself is 4-aligned in every version, so rounding the channel
     * bytes up is the same arithmetic. */
    ssidOffset = channelListOffset + ((channelBytes + 3u) & ~(size_t)3u);
    total = ssidOffset +
            ((size_t)Request->ssid_count * APPLE_BCM_WIFI_SSID_LE_BYTES);
    if (total > BufferCapacity) {
        return 0;
    }

    memset(Buffer, 0, total);
    AppleBcmWifiWriteEscanHeader(
        Buffer, ScanVersion, (uint16_t)APPLE_BCM_WIFI_ESCAN_ACTION_START,
        (uint16_t)Request->sync_id);

    params = Buffer + APPLE_BCM_WIFI_ESCAN_HEADER_BYTES;
    AppleBcmWifiWriteScanDefaults(params, geo, ScanVersion);

    bssidIsZero = 1;
    for (i = 0; i < 6u; i++) {
        if (Request->bssid[i] != 0u) {
            bssidIsZero = 0;
        }
    }
    if (!bssidIsZero) {
        memcpy(params + geo->bssid_off, Request->bssid, 6);
    }

    /* scan_type: from the caller, not inferred from the SSID count. See the
     * header for why this diverges from scan_param.c:161-163. */
    AppleBcmWifiWriteScanType(
        params, geo,
        Request->active ? APPLE_BCM_WIFI_SCANTYPE_ACTIVE
                        : APPLE_BCM_WIFI_SCANTYPE_PASSIVE);

    /* channel_num: SSID count in the high 16 bits, channel count in the low
     * 16 (scan_param.c:167-169, fwil_types.h:56-57). */
    {
        uint32_t channelNum =
            ((uint32_t)Request->ssid_count)
            << APPLE_BCM_WIFI_SCAN_NSSID_SHIFT;

        channelNum |= (uint32_t)Request->channel_count &
                      APPLE_BCM_WIFI_SCAN_COUNT_MASK;
        AppleBcmScanWriteLe32(params + geo->channel_num_off, channelNum);
    }

    for (i = 0; i < Request->channel_count; i++) {
        AppleBcmScanWriteLe16(Buffer + channelListOffset + (i * 2u),
                              Request->channels[i]);
    }

    /* The SSID array follows the (padded) channel list, one 36-byte
     * brcmf_ssid_le each (scan_param.c:42-60, fwil_types.h:394-397). */
    for (i = 0; i < Request->ssid_count; i++) {
        uint8_t *entry = Buffer + ssidOffset +
                         (i * APPLE_BCM_WIFI_SSID_LE_BYTES);
        AppleBcmScanWriteLe32(entry, (uint32_t)Request->ssids[i].length);
        memcpy(entry + 4, Request->ssids[i].ssid, Request->ssids[i].length);
    }

    /* v2+: the params body carries its own length -- the whole body
     * including channel list, pad and SSID array, escan header excluded
     * (scan_param.c:246, `params_le->length = cpu_to_le16(length)` with
     * length accumulated from offsetof(channel_list)). */
    if (ScanVersion != APPLE_BCM_WIFI_ESCAN_VERSION) {
        AppleBcmScanWriteLe16(params + 2,
                              (uint16_t)(total -
                                         APPLE_BCM_WIFI_ESCAN_HEADER_BYTES));
    }

    return total;
}

size_t
AppleBcmWifiBuildEscanRequest(const struct apple_bcm_wifi_scan_request *Request,
                              uint8_t *Buffer, size_t BufferCapacity)
{
    /* v1 pinned: the negotiated-version default when "scan_ver" has not
     * been read (feature.c:398-401). See the WIRING FLAG in the header. */
    return AppleBcmWifiBuildEscanRequestVersioned(
        Request, APPLE_BCM_WIFI_ESCAN_VERSION, Buffer, BufferCapacity);
}

size_t
AppleBcmWifiBuildScanAbort(uint32_t ScanVersion, uint8_t *Buffer,
                           size_t BufferCapacity)
{
    const struct apple_bcm_wifi_scan_geometry *geo;
    size_t total;

    if (Buffer == NULL) {
        return 0;
    }
    geo = AppleBcmWifiScanGeometry(ScanVersion);
    if (geo == NULL) {
        return 0;
    }
    total = geo->fixed_bytes + 2u;
    if (BufferCapacity < total) {
        return 0;
    }

    /*
     * The request==NULL arm of the version's scan_param builder
     * (scan_param.c:126-131 v1, :203-209 v2): default parameters, NO escan
     * header, sent by the caller as the direct BRCMF_C_SCAN command
     * (cfg80211.c:869-878). scan_type stays at the kzalloc zero -- the
     * abort arm never assigns it.
     */
    memset(Buffer, 0, total);
    AppleBcmWifiWriteScanDefaults(Buffer, geo, ScanVersion);

    /* channel_num = 1 and a single channel_list[0] of -1 is what tells the
     * firmware to stop rather than to scan (scan_param.c:128-129). */
    AppleBcmScanWriteLe32(Buffer + geo->channel_num_off, 1u);
    AppleBcmScanWriteLe16(Buffer + geo->fixed_bytes, 0xffffu);

    /* v2+: the body's own length field, sentinel included
     * (scan_param.c:203-206). */
    if (ScanVersion != APPLE_BCM_WIFI_ESCAN_VERSION) {
        AppleBcmScanWriteLe16(Buffer + 2, (uint16_t)total);
    }

    return total;
}

/* ------------------------------------------------------------------ */
/* B. Chanspecs.                                                      */
/* ------------------------------------------------------------------ */

uint16_t
AppleBcmWifiChanspecFromChannel(uint32_t ChannelNumber, uint32_t BandGhz)
{
    uint16_t band;

    if (ChannelNumber == 0u ||
        ChannelNumber > APPLE_BCM_WIFI_CHSPEC_CHAN_MASK) {
        return 0;
    }

    switch (BandGhz) {
    case 2u:
        /* brcmu_wifi.h:27-28, CH_MIN_2G_CHANNEL / CH_MAX_2G_CHANNEL. This is
         * the one band whose extent is fixed by the spec, and the d11n
         * encoder picks the band from exactly this bound (d11.c:54-57). */
        if (ChannelNumber > 14u) {
            return 0;
        }
        band = APPLE_BCM_WIFI_CHSPEC_BAND_2G;
        break;
    case 5u:
        band = APPLE_BCM_WIFI_CHSPEC_BAND_5G;
        break;
    case 6u:
        /* 6 GHz tops out at channel 233 (5950 + 5 * 233 = 7115 MHz). */
        if (ChannelNumber > 233u) {
            return 0;
        }
        band = APPLE_BCM_WIFI_CHSPEC_BAND_6G;
        break;
    default:
        return 0;
    }

    /* d11.c:82-103: channel in bits 0-7, sideband 0 (SB_L, forced for a
     * 20 MHz channel at d11.c:79-80), BW_20, then the band bits. */
    return (uint16_t)((uint16_t)ChannelNumber | APPLE_BCM_WIFI_CHSPEC_BW_20 |
                      band);
}

int
AppleBcmWifiChanspecDecode(uint16_t Chanspec, uint32_t *ChannelNumber,
                           uint32_t *BandGhz, uint32_t *WidthMhz)
{
    /* Control-channel offsets from the centre channel, in channel-number
     * units of 5 MHz: CH_10MHZ_APART 2, CH_30MHZ_APART 6, CH_50MHZ_APART 10,
     * CH_70MHZ_APART 14 (brcmu_wifi.h:21-25). */
    static const int32_t sb80[4] = {-6, -2, 2, 6};
    static const int32_t sb160[8] = {-14, -10, -6, -2, 2, 6, 10, 14};

    uint32_t centre;
    uint32_t sideband;
    uint32_t band;
    uint32_t width;
    int32_t delta;
    int32_t control;

    centre = (uint32_t)(Chanspec & APPLE_BCM_WIFI_CHSPEC_CHAN_MASK);
    if (centre == 0u) {
        return 0;
    }
    sideband = (uint32_t)((Chanspec & APPLE_BCM_WIFI_CHSPEC_SB_MASK) >>
                          APPLE_BCM_WIFI_CHSPEC_SB_SHIFT);

    /* d11.c:245-260. The 4G code (brcmu_d11.h:103) has no meaning on this
     * part and is refused rather than guessed at. */
    switch ((uint32_t)(Chanspec & APPLE_BCM_WIFI_CHSPEC_BAND_MASK)) {
    case APPLE_BCM_WIFI_CHSPEC_BAND_2G:
        band = 2u;
        break;
    case APPLE_BCM_WIFI_CHSPEC_BAND_5G:
        band = 5u;
        break;
    case APPLE_BCM_WIFI_CHSPEC_BAND_6G:
        band = 6u;
        break;
    default:
        return 0;
    }

    /* d11.c:157-243. */
    switch ((uint32_t)(Chanspec & APPLE_BCM_WIFI_CHSPEC_BW_MASK)) {
    case APPLE_BCM_WIFI_CHSPEC_BW_20:
        /* d11.c:158-161 sets sb = SB_NONE and never reads the field, so a
         * non-zero sideband on a 20 MHz chanspec is ignored, not refused. */
        width = 20u;
        delta = 0;
        break;
    case APPLE_BCM_WIFI_CHSPEC_BW_40:
        width = 40u;
        if (sideband == 0u) {            /* BRCMU_CHSPEC_D11AC_SB_L */
            delta = -2;
        } else if (sideband == 1u) {     /* BRCMU_CHSPEC_D11AC_SB_U */
            delta = 2;
        } else {
            return 0;                    /* d11.c:171-175 WARN path */
        }
        break;
    case APPLE_BCM_WIFI_CHSPEC_BW_80:
        width = 80u;
        if (sideband > 3u) {
            return 0;                    /* d11.c:194-199 WARN path */
        }
        delta = sb80[sideband];
        break;
    case APPLE_BCM_WIFI_CHSPEC_BW_160:
        width = 160u;
        /* sideband is 0-7 by construction of the 3-bit mask. */
        delta = sb160[sideband];
        break;
    default:
        /* 10 MHz, 80+80 and 320 MHz all land here, as they do in
         * brcmu_d11ac_decchspec's default (d11.c:237-243). */
        return 0;
    }

    control = (int32_t)centre + delta;
    if (control < 1 || control > 255) {
        return 0;
    }

    if (ChannelNumber != NULL) {
        *ChannelNumber = (uint32_t)control;
    }
    if (BandGhz != NULL) {
        *BandGhz = band;
    }
    if (WidthMhz != NULL) {
        *WidthMhz = width;
    }
    return 1;
}

uint32_t
AppleBcmWifiChannelToFrequencyMhz(uint32_t ChannelNumber, uint32_t BandGhz)
{
    switch (BandGhz) {
    case 2u:
        if (ChannelNumber == 14u) {
            return 2484u;
        }
        if (ChannelNumber >= 1u && ChannelNumber <= 13u) {
            return 2407u + (ChannelNumber * 5u);
        }
        return 0u;
    case 5u:
        if (ChannelNumber == 0u || ChannelNumber > 255u) {
            return 0u;
        }
        if (ChannelNumber >= 182u && ChannelNumber <= 196u) {
            return 4000u + (ChannelNumber * 5u);
        }
        return 5000u + (ChannelNumber * 5u);
    case 6u:
        if (ChannelNumber == 2u) {
            return 5935u;
        }
        if (ChannelNumber >= 1u && ChannelNumber <= 233u) {
            return 5950u + (ChannelNumber * 5u);
        }
        return 0u;
    default:
        return 0u;
    }
}

/* ------------------------------------------------------------------ */
/* C. Escan results.                                                  */
/* ------------------------------------------------------------------ */

/*
 * Decodes one brcmf_bss_info_le at Bss, of which Available bytes remain
 * inside the reported buflen. Returns 1 and fills *Out and *RecordLength on
 * success; on any inconsistency returns 0 having written neither. Field
 * offsets are the table in AppleBcmWifiScanCore.h.
 */
static int
AppleBcmWifiDecodeBssInfo(const uint8_t *Bss, size_t Available,
                          struct apple_bcm_wifi_bss *Out,
                          uint32_t *RecordLength)
{
    uint32_t recordLength;
    uint32_t ieLength;
    uint16_t ieOffset;
    uint16_t chanspec;
    uint16_t rssiRaw;
    uint8_t ssidLength;
    uint8_t controlChannel;
    uint32_t band;
    uint32_t channel;
    uint32_t frequency;

    if (Available < APPLE_BCM_WIFI_BSS_INFO_MIN_FIXED) {
        return 0;
    }

    /* fwil_types.h:325: length covers the record from `version` through the
     * IEs, and is what the vector is walked by (cfg80211.c:3615-3620). */
    recordLength = AppleBcmScanReadLe32(Bss + 4);
    if (recordLength < APPLE_BCM_WIFI_BSS_INFO_MIN_FIXED ||
        recordLength > APPLE_BCM_WIFI_BSS_INFO_MAX ||
        recordLength > Available) {
        return 0;
    }

    ssidLength = Bss[18];
    if (ssidLength > 32u) {
        return 0;
    }

    ieOffset = AppleBcmScanReadLe16(Bss + 116);
    ieLength = AppleBcmScanReadLe32(Bss + 120);
    /* An ie_offset inside the fixed fields would make the IE blob alias the
     * very bytes decoded above, which no firmware means and which would let a
     * crafted record dictate what this parser reports. */
    if ((uint32_t)ieOffset < APPLE_BCM_WIFI_BSS_INFO_MIN_FIXED ||
        (uint32_t)ieOffset > recordLength ||
        ieLength > (recordLength - (uint32_t)ieOffset)) {
        return 0;
    }

    chanspec = AppleBcmScanReadLe16(Bss + 72);

    /* cfg80211.c:3250-3255. Note this takes the band straight from the two
     * band bits and, unlike AppleBcmWifiChanspecDecode, falls through to
     * 2.4 GHz for the reserved 4G code -- because that is what the reference
     * driver's if/else-if/else chain does, and a BSS is better reported on a
     * wrong band than dropped. */
    switch ((uint32_t)(chanspec & APPLE_BCM_WIFI_CHSPEC_BAND_MASK)) {
    case APPLE_BCM_WIFI_CHSPEC_BAND_6G:
        band = 6u;
        break;
    case APPLE_BCM_WIFI_CHSPEC_BAND_5G:
        band = 5u;
        break;
    default:
        band = 2u;
        break;
    }

    /* cfg80211.c:3242-3247: prefer the firmware's own ctl_ch, and only decode
     * the chanspec when it is zero. */
    controlChannel = Bss[88];
    if (controlChannel != 0u) {
        channel = controlChannel;
    } else if (!AppleBcmWifiChanspecDecode(chanspec, &channel, NULL, NULL)) {
        /* decchspec WARNs and leaves control_ch_num at the centre channel
         * (d11.c:154-155) rather than failing; match that here. */
        channel = (uint32_t)(chanspec & APPLE_BCM_WIFI_CHSPEC_CHAN_MASK);
    }

    frequency = AppleBcmWifiChannelToFrequencyMhz(channel, band);
    if (frequency == 0u) {
        /* cfg80211.c:3258-3269 skips such a BSS rather than reporting a
         * zero-frequency channel. */
        return 0;
    }

    memcpy(Out->bssid, Bss + 8, 6);
    memset(Out->ssid, 0, sizeof(Out->ssid));
    memcpy(Out->ssid, Bss + 19, ssidLength);
    Out->ssid_length = ssidLength;

    /* fwil_types.h:342: RSSI is a signed dBm value carried in a __le16.
     * Sign-extended by hand so the result does not depend on the host's
     * conversion of an out-of-range unsigned to a signed type. */
    rssiRaw = AppleBcmScanReadLe16(Bss + 78);
    Out->rssi_dbm = ((rssiRaw & 0x8000u) != 0u)
                        ? ((int32_t)rssiRaw - 65536)
                        : (int32_t)rssiRaw;

    Out->beacon_interval = AppleBcmScanReadLe16(Bss + 14);
    Out->capability = AppleBcmScanReadLe16(Bss + 16);
    Out->chanspec = chanspec;
    Out->channel_number = channel;
    Out->band_ghz = band;
    Out->frequency_mhz = frequency;
    Out->ie_offset = ieOffset;
    Out->ie_length = (uint16_t)ieLength;
    Out->ies = (ieLength != 0u) ? (Bss + ieOffset) : NULL;

    *RecordLength = recordLength;
    return 1;
}

/*
 * Validates the 12-byte brcmf_escan_result_le header (fwil_types.h:578-584)
 * against the event payload, mirroring cfg80211.c:3561-3576.
 */
static int
AppleBcmWifiDecodeEscanHeader(const uint8_t *Payload, size_t Length,
                              uint32_t *BufferLength, uint32_t *SyncId,
                              uint16_t *BssCount)
{
    uint32_t bufferLength;

    if (Payload == NULL) {
        return 0;
    }
    if (Length < APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES) {
        return 0;
    }

    bufferLength = AppleBcmScanReadLe32(Payload + 0);
    if (bufferLength < APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES ||
        bufferLength > APPLE_BCM_WIFI_ESCAN_BUF_MAX ||
        (size_t)bufferLength > Length) {
        return 0;
    }

    *BufferLength = bufferLength;
    *SyncId = AppleBcmScanReadLe16(Payload + 8);
    *BssCount = AppleBcmScanReadLe16(Payload + 10);
    return 1;
}

int
AppleBcmWifiParseEscanResultAt(const uint8_t *Payload, size_t Length,
                               uint32_t Index, struct apple_bcm_wifi_bss *Out)
{
    struct apple_bcm_wifi_bss scratch;
    uint32_t bufferLength;
    uint32_t syncId;
    uint16_t bssCount;
    size_t offset;
    uint32_t i;

    if (Out == NULL) {
        return 0;
    }
    if (!AppleBcmWifiDecodeEscanHeader(Payload, Length, &bufferLength, &syncId,
                                       &bssCount)) {
        return 0;
    }
    if (Index >= (uint32_t)bssCount) {
        return 0;
    }

    offset = APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES;
    for (i = 0; i <= Index; i++) {
        uint32_t recordLength = 0;

        if (offset >= (size_t)bufferLength) {
            return 0;
        }
        if (!AppleBcmWifiDecodeBssInfo(Payload + offset,
                                       (size_t)bufferLength - offset,
                                       (i == Index) ? Out : &scratch,
                                       &recordLength)) {
            return 0;
        }
        if (i == Index) {
            return 1;
        }
        offset += (size_t)recordLength;
    }

    return 0;
}

int
AppleBcmWifiParseEscanResult(const uint8_t *Payload, size_t Length,
                             uint32_t *SyncIdOut, uint16_t *BssCountOut,
                             struct apple_bcm_wifi_bss *Out)
{
    uint32_t bufferLength;
    uint32_t syncId;
    uint16_t bssCount;

    if (!AppleBcmWifiDecodeEscanHeader(Payload, Length, &bufferLength, &syncId,
                                       &bssCount)) {
        return 0;
    }
    if (!AppleBcmWifiParseEscanResultAt(Payload, Length, 0u, Out)) {
        return 0;
    }

    if (SyncIdOut != NULL) {
        *SyncIdOut = syncId;
    }
    if (BssCountOut != NULL) {
        *BssCountOut = bssCount;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* D. Beacon synthesis.                                               */
/* ------------------------------------------------------------------ */

size_t
AppleBcmWifiBuildBeaconFrame(const struct apple_bcm_wifi_bss *Bss,
                             uint8_t *Buffer, size_t BufferCapacity)
{
    size_t total;
    size_t ssidIeBytes;
    const uint8_t *ies;
    size_t ieLength;
    uint8_t *cursor;

    if (Bss == NULL || Buffer == NULL) {
        return 0;
    }
    if (Bss->ie_length != 0u && Bss->ies == NULL) {
        return 0;
    }
    if (Bss->ssid_length > 32u) {
        return 0;
    }

    ies = Bss->ies;
    ieLength = (size_t)Bss->ie_length;

    /*
     * SSID SYNTHESIS. Windows reads the network name from the first SSID element
     * (id 0) of the frame it parses -- and it surfaces the scan-result name from
     * the ProbeResponseFrame the caller also builds from this frame. The ONLY
     * trustworthy SSID source is the fixed bss_info SSID field (Bss->ssid): a
     * named network reports it there (ssid_length > 0); a hidden one reports
     * length 0. The IE blob's own leading SSID element is unreliable -- empty on
     * a hidden BSS, and on some records the blob is mis-offset so that element
     * (and its "name") is garbage IE bytes, which surfaced as garbled names.
     *
     * So ALWAYS emit exactly one SSID element from the fixed field (length 0 =
     * a proper hidden SSID) and ALWAYS drop the blob's leading SSID element,
     * whatever it holds. Named -> the name; hidden -> empty; mis-offset -> empty
     * (never garbage). The remaining blob IEs follow unchanged.
     */
    if (ieLength >= 2u && ies != NULL && ies[0] == 0u) {
        size_t skip = 2u + (size_t)ies[1];
        if (skip <= ieLength) {
            ies += skip;
            ieLength -= skip;
        }
    }
    ssidIeBytes = 2u + (size_t)Bss->ssid_length;

    total = APPLE_BCM_WIFI_BEACON_OVERHEAD_BYTES + ssidIeBytes + ieLength;
    if (total > BufferCapacity) {
        return 0;
    }

    memset(Buffer, 0, total);

    /*
     * 12-byte fixed management-frame body: timestamp (synthetic zero),
     * beacon interval, capability information -- all little-endian. NO MAC
     * header: WiFiCx reads capability at body+0xa and IEs at body+0xc.
     */
    /* +0 .. +7 timestamp stays 0 */
    AppleBcmScanWriteLe16(Buffer + 8, Bss->beacon_interval);
    AppleBcmScanWriteLe16(Buffer + 10, Bss->capability);

    cursor = Buffer + APPLE_BCM_WIFI_BEACON_OVERHEAD_BYTES;

    /* Exactly one SSID element (id 0) from the fixed field -- length 0 emits a
     * proper hidden-SSID element. */
    cursor[0] = 0u;                       /* element id: SSID */
    cursor[1] = Bss->ssid_length;         /* length (0 = hidden) */
    if (Bss->ssid_length != 0u) {
        memcpy(cursor + 2, Bss->ssid, Bss->ssid_length);
    }
    cursor += ssidIeBytes;

    /* Remaining firmware IEs (the blob's own leading SSID element already
     * stripped above), verbatim. */
    if (ieLength != 0u) {
        memcpy(cursor, ies, ieLength);
    }

    return total;
}

/* ------------------------------------------------------------------ */
/* E. Information elements.                                           */
/* ------------------------------------------------------------------ */

const uint8_t *
AppleBcmWifiFindIe(const uint8_t *Ies, size_t IesLength, uint8_t ElementId,
                   size_t *BodyLength)
{
    size_t offset = 0;

    if (Ies == NULL) {
        return NULL;
    }

    while (offset + APPLE_BCM_WIFI_IE_HEADER_BYTES <= IesLength) {
        uint8_t id = Ies[offset];
        size_t bodyLength = Ies[offset + 1];

        /* Validated BEFORE the step, for every element, matched or not --
         * see the note on brcmf_parse_tlvs in the header. */
        if (offset + APPLE_BCM_WIFI_IE_HEADER_BYTES + bodyLength > IesLength) {
            return NULL;
        }
        if (id == ElementId) {
            if (BodyLength != NULL) {
                *BodyLength = bodyLength;
            }
            return Ies + offset + APPLE_BCM_WIFI_IE_HEADER_BYTES;
        }
        offset += APPLE_BCM_WIFI_IE_HEADER_BYTES + bodyLength;
    }

    return NULL;
}

/*
 * A BSS normally carries several id-221 vendor IEs (WMM, vendor-specific,
 * and possibly WPA1), so AppleBcmWifiFindIe -- which returns the FIRST match
 * -- cannot be used to look for WPA1. This walks them all.
 */
static int
AppleBcmWifiHasWpa1Ie(const uint8_t *Ies, size_t IesLength)
{
    size_t offset = 0;

    while (offset + APPLE_BCM_WIFI_IE_HEADER_BYTES <= IesLength) {
        uint8_t id = Ies[offset];
        size_t bodyLength = Ies[offset + 1];
        const uint8_t *body;

        if (offset + APPLE_BCM_WIFI_IE_HEADER_BYTES + bodyLength > IesLength) {
            return 0;
        }
        body = Ies + offset + APPLE_BCM_WIFI_IE_HEADER_BYTES;
        if (id == APPLE_BCM_WIFI_IE_ID_VENDOR && bodyLength >= 4u &&
            body[0] == 0x00u && body[1] == 0x50u && body[2] == 0xf2u &&
            body[3] == 0x01u) {
            return 1;
        }
        offset += APPLE_BCM_WIFI_IE_HEADER_BYTES + bodyLength;
    }

    return 0;
}

int
AppleBcmWifiParseRsnBody(const uint8_t *Body, size_t BodyLength,
                         struct apple_bcm_wifi_rsn_info *Out)
{
    size_t offset;
    uint16_t count;
    uint16_t i;

    if (Body == NULL || Out == NULL)
        return 0;
    memset(Out, 0, sizeof(*Out));

    /* version */
    if (BodyLength < 2u || AppleBcmScanReadLe16(Body) != 1u)
        return 0;
    offset = 2u;

    /* group cipher suite */
    if (BodyLength - offset < 4u)
        return 0;
    offset += 4u;

    /* pairwise cipher suite count + list */
    if (BodyLength - offset < 2u)
        return 0;
    count = AppleBcmScanReadLe16(Body + offset);
    offset += 2u;
    if ((size_t)count > (BodyLength - offset) / 4u)
        return 0;
    offset += (size_t)count * 4u;

    /* AKM suite count + list */
    if (BodyLength - offset < 2u)
        return 0;
    count = AppleBcmScanReadLe16(Body + offset);
    offset += 2u;
    if ((size_t)count > (BodyLength - offset) / 4u)
        return 0;

    for (i = 0; i < count; i++) {
        const uint8_t *suite = Body + offset + ((size_t)i * 4u);

        if (suite[0] != 0x00u || suite[1] != 0x0fu || suite[2] != 0xacu)
            continue;
        switch (suite[3]) {
        case 1u:
            Out->akm_mask |= APPLE_BCM_WIFI_RSN_AKM_1X;
            break;
        case 2u:
            Out->akm_mask |= APPLE_BCM_WIFI_RSN_AKM_PSK;
            break;
        case 5u:
            Out->akm_mask |= APPLE_BCM_WIFI_RSN_AKM_1X_SHA256;
            break;
        case 6u:
            Out->akm_mask |= APPLE_BCM_WIFI_RSN_AKM_PSK_SHA256;
            break;
        case 8u:
            Out->akm_mask |= APPLE_BCM_WIFI_RSN_AKM_SAE;
            break;
        case 12u:
            Out->akm_mask |= APPLE_BCM_WIFI_RSN_AKM_SUITE_B_192;
            break;
        default:
            break;
        }
    }
    offset += (size_t)count * 4u;

    /* Optional RSN capabilities (2 bytes) */
    if (BodyLength - offset >= 2u) {
        Out->rsn_caps = AppleBcmScanReadLe16(Body + offset);
        Out->has_rsn_caps = 1u;
        offset += 2u;

        /* Optional PMKID count + list + group management cipher suite */
        if (BodyLength - offset >= 2u) {
            uint16_t pmkidCount = AppleBcmScanReadLe16(Body + offset);
            offset += 2u;
            if ((size_t)pmkidCount <= (BodyLength - offset) / 16u) {
                offset += (size_t)pmkidCount * 16u;
                if (BodyLength - offset >= 4u &&
                    Body[offset + 0] == 0x00u &&
                    Body[offset + 1] == 0x0fu &&
                    Body[offset + 2] == 0xacu) {
                    memcpy(Out->bip_suite, Body + offset, 4u);
                    Out->has_bip = 1u;
                }
            }
        }
    }

    return 1;
}

static enum apple_bcm_wifi_bss_security
AppleBcmWifiClassifyRsnIe(const uint8_t *Body, size_t BodyLength)
{
    struct apple_bcm_wifi_rsn_info info;

    if (!AppleBcmWifiParseRsnBody(Body, BodyLength, &info)) {
        return APPLE_BCM_WIFI_BSS_SECURITY_UNKNOWN;
    }

    if ((info.akm_mask & APPLE_BCM_WIFI_RSN_AKM_SAE) != 0u) {
        return APPLE_BCM_WIFI_BSS_SECURITY_WPA3_SAE;
    }
    if ((info.akm_mask &
         (APPLE_BCM_WIFI_RSN_AKM_PSK | APPLE_BCM_WIFI_RSN_AKM_PSK_SHA256)) != 0u) {
        return APPLE_BCM_WIFI_BSS_SECURITY_WPA2_PSK;
    }
    if ((info.akm_mask & APPLE_BCM_WIFI_RSN_AKM_1X_SHA256) != 0u ||
        ((info.akm_mask & APPLE_BCM_WIFI_RSN_AKM_1X) != 0u &&
         info.has_rsn_caps != 0u && (info.rsn_caps & 0x0040u) != 0u)) {
        return APPLE_BCM_WIFI_BSS_SECURITY_WPA3_ENTERPRISE;
    }
    if ((info.akm_mask & APPLE_BCM_WIFI_RSN_AKM_1X) != 0u) {
        return APPLE_BCM_WIFI_BSS_SECURITY_WPA2_ENTERPRISE;
    }
    return APPLE_BCM_WIFI_BSS_SECURITY_UNKNOWN;
}

enum apple_bcm_wifi_bss_security
AppleBcmWifiClassifyBssSecurity(const struct apple_bcm_wifi_bss *Bss)
{
    if (Bss == NULL) {
        return APPLE_BCM_WIFI_BSS_SECURITY_UNKNOWN;
    }

    if (Bss->ie_length != 0u && Bss->ies != NULL) {
        size_t rsnLength = 0;
        const uint8_t *rsn = AppleBcmWifiFindIe(
            Bss->ies, Bss->ie_length, (uint8_t)APPLE_BCM_WIFI_IE_ID_RSN,
            &rsnLength);

        if (rsn != NULL) {
            return AppleBcmWifiClassifyRsnIe(rsn, rsnLength);
        }
        if (AppleBcmWifiHasWpa1Ie(Bss->ies, Bss->ie_length)) {
            /* Real encryption this enum cannot name. Never OPEN. */
            return APPLE_BCM_WIFI_BSS_SECURITY_UNKNOWN;
        }
    }

    if ((Bss->capability & APPLE_BCM_WIFI_CAPABILITY_PRIVACY) != 0u) {
        return APPLE_BCM_WIFI_BSS_SECURITY_WEP;
    }
    return APPLE_BCM_WIFI_BSS_SECURITY_OPEN;
}
