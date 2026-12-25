/* SPDX-License-Identifier: MIT */
#include "WifiCountry.h"

#include <string.h>

static int
IsAsciiUpper(uint8_t Ch)
{
    return Ch >= (uint8_t)'A' && Ch <= (uint8_t)'Z';
}

static uint8_t
ToAsciiUpper(uint8_t Ch)
{
    if (Ch >= (uint8_t)'a' && Ch <= (uint8_t)'z') {
        return (uint8_t)(Ch - (uint8_t)('a' - 'A'));
    }
    return Ch;
}

int
AppleWifiCountryIsValid(const char Code[2])
{
    uint8_t a, b;

    if (Code == NULL) {
        return 0;
    }
    a = (uint8_t)Code[0];
    b = (uint8_t)Code[1];
    if (!IsAsciiUpper(a) || !IsAsciiUpper(b)) {
        return 0;
    }
    /* Reject worldwide / placeholder / unassigned codes (matching Linux
     * brcmfmac and apple/centauri). */
    if ((a == 'X' && b == 'X') ||
        (a == 'X' && b == 'Z') ||
        (a == 'Z' && b == 'Z')) {
        return 0;
    }
    return 1;
}

int
AppleWifiCountryParseBytes(const uint8_t *Data, size_t Length, char Out[2])
{
    char candidate[2];

    if (Data == NULL || Out == NULL) {
        return 0;
    }
    if (Length == 3u) {
        uint8_t env = Data[2];
        /* Accept NUL, Centauri environment byte (1), or 802.11d environment
         * byte (' ', 'I', 'O', 0x04). Reject arbitrary third letters ("USA"). */
        if (env != 0u && env != 1u && env != 0x04u &&
            env != (uint8_t)' ' && env != (uint8_t)'I' && env != (uint8_t)'O') {
            return 0;
        }
    } else if (Length != 2u) {
        return 0;
    }

    candidate[0] = (char)ToAsciiUpper(Data[0]);
    candidate[1] = (char)ToAsciiUpper(Data[1]);
    if (!AppleWifiCountryIsValid(candidate)) {
        return 0;
    }
    Out[0] = candidate[0];
    Out[1] = candidate[1];
    return 1;
}

int
AppleWifiCountryParseUtf16(const uint16_t *Chars, size_t CharCount,
                           char Out[2])
{
    size_t len = CharCount;
    uint8_t bytes[2];

    if (Chars == NULL || Out == NULL) {
        return 0;
    }
    while (len > 0u && Chars[len - 1u] == 0u) {
        len--;
    }
    if (len != 2u) {
        return 0;
    }
    if (Chars[0] > 0x7fu || Chars[1] > 0x7fu) {
        return 0;
    }
    bytes[0] = (uint8_t)Chars[0];
    bytes[1] = (uint8_t)Chars[1];
    return AppleWifiCountryParseBytes(bytes, 2u, Out);
}

/*
 * Official Microsoft Windows GEOID -> ISO-3166-1 alpha-2 table
 * (sorted strictly ascending by geo_id for binary search).
 * Source: Microsoft Learn "Table of Geographical Locations" (Win32 NLS).
 * Region-level aggregates (World=39070, Europe=10541, etc.) are intentionally
 * omitted so they never masquerade as a country code.
 */
struct apple_wifi_geoid_entry {
    uint32_t geo_id;
    char alpha2[2];
};

static const struct apple_wifi_geoid_entry kWindowsGeoTable[] = {
    { 2u, { 'A', 'G' } },         /* Antigua and Barbuda */
    { 3u, { 'A', 'F' } },         /* Afghanistan */
    { 4u, { 'D', 'Z' } },         /* Algeria */
    { 5u, { 'A', 'Z' } },         /* Azerbaijan */
    { 6u, { 'A', 'L' } },         /* Albania */
    { 7u, { 'A', 'M' } },         /* Armenia */
    { 8u, { 'A', 'D' } },         /* Andorra */
    { 9u, { 'A', 'O' } },         /* Angola */
    { 10u, { 'A', 'S' } },        /* American Samoa */
    { 11u, { 'A', 'R' } },        /* Argentina */
    { 12u, { 'A', 'U' } },        /* Australia */
    { 14u, { 'A', 'T' } },        /* Austria */
    { 17u, { 'B', 'H' } },        /* Bahrain */
    { 18u, { 'B', 'B' } },        /* Barbados */
    { 19u, { 'B', 'W' } },        /* Botswana */
    { 20u, { 'B', 'M' } },        /* Bermuda */
    { 21u, { 'B', 'E' } },        /* Belgium */
    { 22u, { 'B', 'S' } },        /* Bahamas */
    { 23u, { 'B', 'D' } },        /* Bangladesh */
    { 24u, { 'B', 'Z' } },        /* Belize */
    { 25u, { 'B', 'A' } },        /* Bosnia and Herzegovina */
    { 26u, { 'B', 'O' } },        /* Bolivia */
    { 27u, { 'M', 'M' } },        /* Myanmar */
    { 28u, { 'B', 'J' } },        /* Benin */
    { 29u, { 'B', 'Y' } },        /* Belarus */
    { 30u, { 'S', 'B' } },        /* Solomon Islands */
    { 32u, { 'B', 'R' } },        /* Brazil */
    { 34u, { 'B', 'T' } },        /* Bhutan */
    { 35u, { 'B', 'G' } },        /* Bulgaria */
    { 37u, { 'B', 'N' } },        /* Brunei */
    { 38u, { 'B', 'I' } },        /* Burundi */
    { 39u, { 'C', 'A' } },        /* Canada */
    { 40u, { 'K', 'H' } },        /* Cambodia */
    { 41u, { 'T', 'D' } },        /* Chad */
    { 42u, { 'L', 'K' } },        /* Sri Lanka */
    { 43u, { 'C', 'G' } },        /* Congo */
    { 44u, { 'C', 'D' } },        /* Congo (DRC) */
    { 45u, { 'C', 'N' } },        /* China */
    { 46u, { 'C', 'L' } },        /* Chile */
    { 49u, { 'C', 'M' } },        /* Cameroon */
    { 50u, { 'K', 'M' } },        /* Comoros */
    { 51u, { 'C', 'O' } },        /* Colombia */
    { 54u, { 'C', 'R' } },        /* Costa Rica */
    { 55u, { 'C', 'F' } },        /* Central African Republic */
    { 56u, { 'C', 'U' } },        /* Cuba */
    { 57u, { 'C', 'V' } },        /* Cabo Verde */
    { 59u, { 'C', 'Y' } },        /* Cyprus */
    { 61u, { 'D', 'K' } },        /* Denmark */
    { 62u, { 'D', 'J' } },        /* Djibouti */
    { 63u, { 'D', 'M' } },        /* Dominica */
    { 65u, { 'D', 'O' } },        /* Dominican Republic */
    { 66u, { 'E', 'C' } },        /* Ecuador */
    { 67u, { 'E', 'G' } },        /* Egypt */
    { 68u, { 'I', 'E' } },        /* Ireland */
    { 69u, { 'G', 'Q' } },        /* Equatorial Guinea */
    { 70u, { 'E', 'E' } },        /* Estonia */
    { 71u, { 'E', 'R' } },        /* Eritrea */
    { 72u, { 'S', 'V' } },        /* El Salvador */
    { 73u, { 'E', 'T' } },        /* Ethiopia */
    { 75u, { 'C', 'Z' } },        /* Czech Republic */
    { 77u, { 'F', 'I' } },        /* Finland */
    { 78u, { 'F', 'J' } },        /* Fiji */
    { 80u, { 'F', 'M' } },        /* Micronesia */
    { 81u, { 'F', 'O' } },        /* Faroe Islands */
    { 84u, { 'F', 'R' } },        /* France */
    { 86u, { 'G', 'M' } },        /* Gambia */
    { 87u, { 'G', 'A' } },        /* Gabon */
    { 88u, { 'G', 'E' } },        /* Georgia */
    { 89u, { 'G', 'H' } },        /* Ghana */
    { 90u, { 'G', 'I' } },        /* Gibraltar */
    { 91u, { 'G', 'D' } },        /* Grenada */
    { 93u, { 'G', 'L' } },        /* Greenland */
    { 94u, { 'D', 'E' } },        /* Germany */
    { 98u, { 'G', 'R' } },        /* Greece */
    { 99u, { 'G', 'T' } },        /* Guatemala */
    { 100u, { 'G', 'N' } },       /* Guinea */
    { 101u, { 'G', 'Y' } },       /* Guyana */
    { 103u, { 'H', 'T' } },       /* Haiti */
    { 104u, { 'H', 'K' } },       /* Hong Kong SAR */
    { 106u, { 'H', 'N' } },       /* Honduras */
    { 108u, { 'H', 'R' } },       /* Croatia */
    { 109u, { 'H', 'U' } },       /* Hungary */
    { 110u, { 'I', 'S' } },       /* Iceland */
    { 111u, { 'I', 'D' } },       /* Indonesia */
    { 113u, { 'I', 'N' } },       /* India */
    { 114u, { 'I', 'O' } },       /* British Indian Ocean Territory */
    { 116u, { 'I', 'R' } },       /* Iran */
    { 117u, { 'I', 'L' } },       /* Israel */
    { 118u, { 'I', 'T' } },       /* Italy */
    { 119u, { 'C', 'I' } },       /* Cote d'Ivoire */
    { 121u, { 'I', 'Q' } },       /* Iraq */
    { 122u, { 'J', 'P' } },       /* Japan */
    { 124u, { 'J', 'M' } },       /* Jamaica */
    { 125u, { 'S', 'J' } },       /* Jan Mayen */
    { 126u, { 'J', 'O' } },       /* Jordan */
    { 127u, { 'U', 'M' } },       /* Johnston Atoll */
    { 129u, { 'K', 'E' } },       /* Kenya */
    { 130u, { 'K', 'G' } },       /* Kyrgyzstan */
    { 131u, { 'K', 'P' } },       /* North Korea */
    { 133u, { 'K', 'I' } },       /* Kiribati */
    { 134u, { 'K', 'R' } },       /* Korea */
    { 136u, { 'K', 'W' } },       /* Kuwait */
    { 137u, { 'K', 'Z' } },       /* Kazakhstan */
    { 138u, { 'L', 'A' } },       /* Laos */
    { 139u, { 'L', 'B' } },       /* Lebanon */
    { 140u, { 'L', 'V' } },       /* Latvia */
    { 141u, { 'L', 'T' } },       /* Lithuania */
    { 142u, { 'L', 'R' } },       /* Liberia */
    { 143u, { 'S', 'K' } },       /* Slovakia */
    { 145u, { 'L', 'I' } },       /* Liechtenstein */
    { 146u, { 'L', 'S' } },       /* Lesotho */
    { 147u, { 'L', 'U' } },       /* Luxembourg */
    { 148u, { 'L', 'Y' } },       /* Libya */
    { 149u, { 'M', 'G' } },       /* Madagascar */
    { 151u, { 'M', 'O' } },       /* Macao SAR */
    { 152u, { 'M', 'D' } },       /* Moldova */
    { 154u, { 'M', 'N' } },       /* Mongolia */
    { 156u, { 'M', 'W' } },       /* Malawi */
    { 157u, { 'M', 'L' } },       /* Mali */
    { 158u, { 'M', 'C' } },       /* Monaco */
    { 159u, { 'M', 'A' } },       /* Morocco */
    { 160u, { 'M', 'U' } },       /* Mauritius */
    { 162u, { 'M', 'R' } },       /* Mauritania */
    { 163u, { 'M', 'T' } },       /* Malta */
    { 164u, { 'O', 'M' } },       /* Oman */
    { 165u, { 'M', 'V' } },       /* Maldives */
    { 166u, { 'M', 'X' } },       /* Mexico */
    { 167u, { 'M', 'Y' } },       /* Malaysia */
    { 168u, { 'M', 'Z' } },       /* Mozambique */
    { 173u, { 'N', 'E' } },       /* Niger */
    { 174u, { 'V', 'U' } },       /* Vanuatu */
    { 175u, { 'N', 'G' } },       /* Nigeria */
    { 176u, { 'N', 'L' } },       /* Netherlands */
    { 177u, { 'N', 'O' } },       /* Norway */
    { 178u, { 'N', 'P' } },       /* Nepal */
    { 180u, { 'N', 'R' } },       /* Nauru */
    { 181u, { 'S', 'R' } },       /* Suriname */
    { 182u, { 'N', 'I' } },       /* Nicaragua */
    { 183u, { 'N', 'Z' } },       /* New Zealand */
    { 184u, { 'P', 'S' } },       /* Palestinian Authority */
    { 185u, { 'P', 'Y' } },       /* Paraguay */
    { 187u, { 'P', 'E' } },       /* Peru */
    { 190u, { 'P', 'K' } },       /* Pakistan */
    { 191u, { 'P', 'L' } },       /* Poland */
    { 192u, { 'P', 'A' } },       /* Panama */
    { 193u, { 'P', 'T' } },       /* Portugal */
    { 194u, { 'P', 'G' } },       /* Papua New Guinea */
    { 195u, { 'P', 'W' } },       /* Palau */
    { 196u, { 'G', 'W' } },       /* Guinea-Bissau */
    { 197u, { 'Q', 'A' } },       /* Qatar */
    { 198u, { 'R', 'E' } },       /* Reunion */
    { 199u, { 'M', 'H' } },       /* Marshall Islands */
    { 200u, { 'R', 'O' } },       /* Romania */
    { 201u, { 'P', 'H' } },       /* Philippines */
    { 202u, { 'P', 'R' } },       /* Puerto Rico */
    { 203u, { 'R', 'U' } },       /* Russia */
    { 204u, { 'R', 'W' } },       /* Rwanda */
    { 205u, { 'S', 'A' } },       /* Saudi Arabia */
    { 206u, { 'P', 'M' } },       /* Saint Pierre and Miquelon */
    { 207u, { 'K', 'N' } },       /* Saint Kitts and Nevis */
    { 208u, { 'S', 'C' } },       /* Seychelles */
    { 209u, { 'Z', 'A' } },       /* South Africa */
    { 210u, { 'S', 'N' } },       /* Senegal */
    { 212u, { 'S', 'I' } },       /* Slovenia */
    { 213u, { 'S', 'L' } },       /* Sierra Leone */
    { 214u, { 'S', 'M' } },       /* San Marino */
    { 215u, { 'S', 'G' } },       /* Singapore */
    { 216u, { 'S', 'O' } },       /* Somalia */
    { 217u, { 'E', 'S' } },       /* Spain */
    { 218u, { 'L', 'C' } },       /* Saint Lucia */
    { 219u, { 'S', 'D' } },       /* Sudan */
    { 220u, { 'S', 'J' } },       /* Svalbard */
    { 221u, { 'S', 'E' } },       /* Sweden */
    { 222u, { 'S', 'Y' } },       /* Syria */
    { 223u, { 'C', 'H' } },       /* Switzerland */
    { 224u, { 'A', 'E' } },       /* United Arab Emirates */
    { 225u, { 'T', 'T' } },       /* Trinidad and Tobago */
    { 227u, { 'T', 'H' } },       /* Thailand */
    { 228u, { 'T', 'J' } },       /* Tajikistan */
    { 231u, { 'T', 'O' } },       /* Tonga */
    { 232u, { 'T', 'G' } },       /* Togo */
    { 233u, { 'S', 'T' } },       /* Sao Tome and Principe */
    { 234u, { 'T', 'N' } },       /* Tunisia */
    { 235u, { 'T', 'R' } },       /* Turkiye */
    { 236u, { 'T', 'V' } },       /* Tuvalu */
    { 237u, { 'T', 'W' } },       /* Taiwan */
    { 238u, { 'T', 'M' } },       /* Turkmenistan */
    { 239u, { 'T', 'Z' } },       /* Tanzania */
    { 240u, { 'U', 'G' } },       /* Uganda */
    { 241u, { 'U', 'A' } },       /* Ukraine */
    { 242u, { 'G', 'B' } },       /* United Kingdom */
    { 244u, { 'U', 'S' } },       /* United States */
    { 245u, { 'B', 'F' } },       /* Burkina Faso */
    { 246u, { 'U', 'Y' } },       /* Uruguay */
    { 247u, { 'U', 'Z' } },       /* Uzbekistan */
    { 248u, { 'V', 'C' } },       /* Saint Vincent and the Grenadines */
    { 249u, { 'V', 'E' } },       /* Venezuela */
    { 251u, { 'V', 'N' } },       /* Vietnam */
    { 252u, { 'V', 'I' } },       /* U.S. Virgin Islands */
    { 253u, { 'V', 'A' } },       /* Vatican City */
    { 254u, { 'N', 'A' } },       /* Namibia */
    { 258u, { 'U', 'M' } },       /* Wake Island */
    { 259u, { 'W', 'S' } },       /* Samoa */
    { 260u, { 'S', 'Z' } },       /* Eswatini */
    { 261u, { 'Y', 'E' } },       /* Yemen */
    { 263u, { 'Z', 'M' } },       /* Zambia */
    { 264u, { 'Z', 'W' } },       /* Zimbabwe */
    { 270u, { 'M', 'E' } },       /* Montenegro */
    { 271u, { 'R', 'S' } },       /* Serbia */
    { 273u, { 'C', 'W' } },       /* Curacao */
    { 276u, { 'S', 'S' } },       /* South Sudan */
    { 300u, { 'A', 'I' } },       /* Anguilla */
    { 301u, { 'A', 'Q' } },       /* Antarctica */
    { 302u, { 'A', 'W' } },       /* Aruba */
    { 303u, { 'S', 'H' } },       /* Ascension Island */
    { 307u, { 'K', 'Y' } },       /* Cayman Islands */
    { 309u, { 'C', 'X' } },       /* Christmas Island */
    { 311u, { 'C', 'C' } },       /* Cocos (Keeling) Islands */
    { 312u, { 'C', 'K' } },       /* Cook Islands */
    { 315u, { 'F', 'K' } },       /* Falkland Islands */
    { 317u, { 'G', 'F' } },       /* French Guiana */
    { 318u, { 'P', 'F' } },       /* French Polynesia */
    { 319u, { 'T', 'F' } },       /* French Southern Territories */
    { 321u, { 'G', 'P' } },       /* Guadeloupe */
    { 322u, { 'G', 'U' } },       /* Guam */
    { 324u, { 'G', 'G' } },       /* Guernsey */
    { 325u, { 'H', 'M' } },       /* Heard Island and McDonald Islands */
    { 328u, { 'J', 'E' } },       /* Jersey */
    { 330u, { 'M', 'Q' } },       /* Martinique */
    { 331u, { 'Y', 'T' } },       /* Mayotte */
    { 332u, { 'M', 'S' } },       /* Montserrat */
    { 334u, { 'N', 'C' } },       /* New Caledonia */
    { 335u, { 'N', 'U' } },       /* Niue */
    { 336u, { 'N', 'F' } },       /* Norfolk Island */
    { 337u, { 'M', 'P' } },       /* Northern Mariana Islands */
    { 339u, { 'P', 'N' } },       /* Pitcairn Islands */
    { 342u, { 'G', 'S' } },       /* South Georgia and the South Sandwich Islands */
    { 343u, { 'S', 'H' } },       /* St Helena, Ascension and Tristan da Cunha */
    { 347u, { 'T', 'K' } },       /* Tokelau */
    { 349u, { 'T', 'C' } },       /* Turks and Caicos Islands */
    { 15126u, { 'I', 'M' } },     /* Isle of Man */
    { 19618u, { 'M', 'K' } },     /* North Macedonia */
    { 30967u, { 'S', 'X' } },     /* Sint Maarten */
    { 31706u, { 'M', 'F' } },     /* Saint Martin */
    { 7299303u, { 'T', 'L' } },   /* Timor-Leste */
    { 9914689u, { 'X', 'K' } },   /* Kosovo */
    { 10028789u, { 'A', 'X' } },  /* Aland Islands */
    { 161832015u, { 'B', 'L' } }, /* Saint Barthelemy */
    { 161832256u, { 'U', 'M' } }, /* U.S. Minor Outlying Islands */
    { 161832258u, { 'B', 'Q' } }, /* Bonaire, Sint Eustatius and Saba */
};

int
AppleWifiCountryFromWindowsGeoId(uint32_t GeoId, char Out[2])
{
    size_t lo = 0u;
    size_t hi = sizeof(kWindowsGeoTable) / sizeof(kWindowsGeoTable[0]);

    if (Out == NULL || GeoId == 0u) {
        return 0;
    }
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        uint32_t v = kWindowsGeoTable[mid].geo_id;
        if (v == GeoId) {
            if (!AppleWifiCountryIsValid(kWindowsGeoTable[mid].alpha2)) {
                return 0;
            }
            Out[0] = kWindowsGeoTable[mid].alpha2[0];
            Out[1] = kWindowsGeoTable[mid].alpha2[1];
            return 1;
        }
        if (v < GeoId) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return 0;
}

int
AppleWifiCountryParseWindowsNationUtf16(const uint16_t *Chars,
                                        size_t CharCount, char Out[2])
{
    size_t len = CharCount;
    size_t i;
    uint32_t value = 0u;

    if (Chars == NULL || Out == NULL) {
        return 0;
    }
    while (len > 0u && Chars[len - 1u] == 0u) {
        len--;
    }
    if (len == 0u || len > 10u) {
        return 0;
    }
    for (i = 0u; i < len; i++) {
        uint16_t c = Chars[i];
        uint32_t digit;
        if (c < (uint16_t)'0' || c > (uint16_t)'9') {
            return 0;
        }
        digit = (uint32_t)(c - (uint16_t)'0');
        if (value > (UINT32_MAX - digit) / 10u) {
            return 0;
        }
        value = value * 10u + digit;
    }
    return AppleWifiCountryFromWindowsGeoId(value, Out);
}

int
AppleWifiCountryFromLocaleNameUtf16(const uint16_t *Chars, size_t CharCount,
                                    char Out[2])
{
    size_t len = CharCount;
    size_t sep;
    size_t subLen;

    if (Chars == NULL || Out == NULL) {
        return 0;
    }
    while (len > 0u && Chars[len - 1u] == 0u) {
        len--;
    }
    if (len < 4u) {
        return 0;
    }
    /* Find the last '-' or '_' separator; in BCP-47 ("de-DE", "zh-Hans-CN")
     * the region subtag is the 2-letter subtag following a separator. */
    sep = len;
    while (sep > 0u) {
        sep--;
        if (Chars[sep] == (uint16_t)'-' || Chars[sep] == (uint16_t)'_') {
            subLen = len - (sep + 1u);
            if (subLen == 2u) {
                return AppleWifiCountryParseUtf16(Chars + sep + 1u, 2u, Out);
            }
            /* Only inspect the trailing subtag unless there are variant/sort
             * extensions after it (e.g. "de-DE_phoneb"). Keep walking if
             * separator was '_' or subtag > 2 chars and we still have prefix. */
            if (Chars[sep] == (uint16_t)'_') {
                len = sep;
                continue;
            }
            return 0;
        }
    }
    return 0;
}

int
AppleWifiParseCountryIe(const uint8_t *Ies, size_t IesLength, char Out[2])
{
    size_t pos = 0u;

    if (Ies == NULL || Out == NULL) {
        return 0;
    }
    while (pos + 2u <= IesLength) {
        uint8_t id = Ies[pos];
        size_t len = (size_t)Ies[pos + 1u];
        const uint8_t *body;

        if (len > IesLength - pos - 2u) {
            /* Fail closed on any truncated IE rather than trusting later bytes. */
            return 0;
        }
        body = Ies + pos + 2u;
        if (id == 7u) {
            if (len < 3u) {
                return 0;
            }
            /* IEEE 802.11-2020 9.4.2.9: third byte is environment (' ', 'I',
             * 'O', 0x04 for operating class table, or 0x00 on legacy APs). */
            if (body[2] != (uint8_t)' ' && body[2] != (uint8_t)'I' &&
                body[2] != (uint8_t)'O' && body[2] != 0x04u && body[2] != 0u) {
                return 0;
            }
            return AppleWifiCountryParseBytes(body, 2u, Out);
        }
        pos += 2u + len;
    }
    return 0;
}

void
AppleWifiCountryVotesReset(struct apple_wifi_country_votes *Votes)
{
    if (Votes != NULL) {
        memset(Votes, 0, sizeof(*Votes));
    }
}

void
AppleWifiCountryVotesAdd(struct apple_wifi_country_votes *Votes,
                         const uint8_t Bssid[6], const char Alpha2[2])
{
    uint32_t i;

    if (Votes == NULL || Bssid == NULL || !AppleWifiCountryIsValid(Alpha2)) {
        return;
    }
    for (i = 0u; i < Votes->count && i < APPLE_WIFI_COUNTRY_VOTE_MAX_AP; i++) {
        if (memcmp(Votes->entries[i].bssid, Bssid, 6u) == 0) {
            Votes->entries[i].alpha2[0] = Alpha2[0];
            Votes->entries[i].alpha2[1] = Alpha2[1];
            return;
        }
    }
    if (Votes->count >= APPLE_WIFI_COUNTRY_VOTE_MAX_AP) {
        return;
    }
    memcpy(Votes->entries[Votes->count].bssid, Bssid, 6u);
    Votes->entries[Votes->count].alpha2[0] = Alpha2[0];
    Votes->entries[Votes->count].alpha2[1] = Alpha2[1];
    Votes->count++;
}

int
AppleWifiCountryVotesResolve(const struct apple_wifi_country_votes *Votes,
                             uint32_t MinVotes, char Out[2])
{
    uint32_t i, j;
    uint32_t bestCount = 0u;
    char bestCode[2] = { 0, 0 };
    int tied = 0;

    if (Votes == NULL || Out == NULL || Votes->count == 0u ||
        Votes->count < MinVotes) {
        return 0;
    }
    for (i = 0u; i < Votes->count && i < APPLE_WIFI_COUNTRY_VOTE_MAX_AP; i++) {
        uint32_t c = 0u;
        const char *code = Votes->entries[i].alpha2;
        if (!AppleWifiCountryIsValid(code)) {
            continue;
        }
        for (j = 0u; j < Votes->count && j < APPLE_WIFI_COUNTRY_VOTE_MAX_AP; j++) {
            if (Votes->entries[j].alpha2[0] == code[0] &&
                Votes->entries[j].alpha2[1] == code[1]) {
                c++;
            }
        }
        if (c > bestCount) {
            bestCount = c;
            bestCode[0] = code[0];
            bestCode[1] = code[1];
            tied = 0;
        } else if (c == bestCount &&
                   (bestCode[0] != code[0] || bestCode[1] != code[1])) {
            tied = 1;
        }
    }
    if (bestCount == 0u || tied) {
        return 0;
    }
    if (Votes->count >= 2u && bestCount * 2u <= Votes->count) {
        return 0;
    }
    Out[0] = bestCode[0];
    Out[1] = bestCode[1];
    return 1;
}

uint16_t
AppleWifiChannelCenterMhz(uint8_t Band, uint8_t Channel)
{
    if (Band == APPLE_WIFI_REG_BAND_24GHZ) {
        if (Channel >= 1u && Channel <= 13u) {
            return (uint16_t)(2407u + (uint16_t)Channel * 5u);
        }
        if (Channel == 14u) {
            return 2484u;
        }
        return 0u;
    }
    if (Band == APPLE_WIFI_REG_BAND_5GHZ) {
        if (Channel >= 36u && Channel <= 177u) {
            return (uint16_t)(5000u + (uint16_t)Channel * 5u);
        }
        return 0u;
    }
    if (Band == APPLE_WIFI_REG_BAND_6GHZ) {
        if (Channel >= 1u && Channel <= 233u) {
            return (uint16_t)(5950u + (uint16_t)Channel * 5u);
        }
        return 0u;
    }
    return 0u;
}

static int
CountryIs11Ch24Ghz(const char Alpha2[2])
{
    static const char kList[][2] = {
        { 'U', 'S' }, { 'C', 'A' }, { 'T', 'W' }, { 'P', 'R' },
        { 'V', 'I' }, { 'G', 'U' }, { 'A', 'S' }, { 'M', 'P' },
        { 'F', 'M' }, { 'M', 'H' }, { 'P', 'W' },
    };
    size_t i;

    for (i = 0u; i < sizeof(kList) / sizeof(kList[0]); i++) {
        if (Alpha2[0] == kList[i][0] && Alpha2[1] == kList[i][1]) {
            return 1;
        }
    }
    return 0;
}

static int
CountryHasUnii4(const char Alpha2[2])
{
    /* Countries permitting 5 GHz UNII-4 channels 169/173/177. */
    static const char kList[][2] = {
        { 'U', 'S' }, { 'C', 'A' }, { 'P', 'R' }, { 'V', 'I' },
        { 'G', 'U' }, { 'A', 'S' }, { 'M', 'P' },
    };
    size_t i;

    for (i = 0u; i < sizeof(kList) / sizeof(kList[0]); i++) {
        if (Alpha2[0] == kList[i][0] && Alpha2[1] == kList[i][1]) {
            return 1;
        }
    }
    return 0;
}

size_t
AppleWifiCountryBuildBandPlan(const char *Alpha2, int ForCapabilities,
                              struct apple_wifi_reg_channel *Out,
                              size_t Capacity)
{
    static const uint8_t k5GhzChannels[] = {
        36, 40, 44, 48,
        52, 56, 60, 64,
        100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
        149, 153, 157, 161, 165,
        169, 173, 177,
    };
    int valid = (Alpha2 != NULL && AppleWifiCountryIsValid(Alpha2));
    int isJp = (valid && Alpha2[0] == 'J' && Alpha2[1] == 'P');
    int isFcc = (valid && CountryIs11Ch24Ghz(Alpha2));
    int hasUnii4 = (valid && CountryHasUnii4(Alpha2));
    uint8_t max24;
    size_t n = 0u;
    size_t i;

    if (Out == NULL || Capacity == 0u) {
        return 0u;
    }

    if (ForCapabilities && !valid) {
        /* World/auto capability table: publish full international channel-to-
         * MHz mappings so WiFiCx accepts any BSS once firmware/802.11d sets
         * the active country. Over-the-air scanning uses ForCapabilities=0 or
         * firmware cmd 19. */
        max24 = 14u;
    } else if (isJp) {
        max24 = 14u;
    } else if (isFcc) {
        max24 = 11u;
    } else {
        max24 = 13u;
    }

    for (i = 1u; i <= (size_t)max24 && n < Capacity; i++) {
        uint8_t ch = (uint8_t)i;
        uint8_t flags = 0u;
        if (ch == 14u || (!valid && ch >= 12u)) {
            flags |= APPLE_WIFI_CHAN_PASSIVE;
        }
        Out[n].channel = ch;
        Out[n].band = APPLE_WIFI_REG_BAND_24GHZ;
        Out[n].flags = flags;
        Out[n].widths = APPLE_WIFI_WIDTH_20 | APPLE_WIFI_WIDTH_40;
        Out[n].center_mhz = AppleWifiChannelCenterMhz(APPLE_WIFI_REG_BAND_24GHZ, ch);
        n++;
    }

    for (i = 0u; i < sizeof(k5GhzChannels) && n < Capacity; i++) {
        uint8_t ch = k5GhzChannels[i];
        uint8_t flags = 0u;

        if (ch >= 149u && isJp && !ForCapabilities) {
            continue;
        }
        if (ch >= 169u && !hasUnii4 && !(ForCapabilities && !valid)) {
            continue;
        }
        if ((ch >= 52u && ch <= 64u) || (ch >= 100u && ch <= 144u)) {
            flags |= APPLE_WIFI_CHAN_PASSIVE | APPLE_WIFI_CHAN_RADAR;
        } else if (!valid && ch >= 149u) {
            flags |= APPLE_WIFI_CHAN_PASSIVE;
        }
        Out[n].channel = ch;
        Out[n].band = APPLE_WIFI_REG_BAND_5GHZ;
        Out[n].flags = flags;
        Out[n].widths = APPLE_WIFI_WIDTH_20 | APPLE_WIFI_WIDTH_40 |
                        APPLE_WIFI_WIDTH_80 | APPLE_WIFI_WIDTH_160;
        Out[n].center_mhz = AppleWifiChannelCenterMhz(APPLE_WIFI_REG_BAND_5GHZ, ch);
        n++;
    }

    return n;
}

static int
CentauriHasCoveringWidth(const uint8_t *Payload, size_t Count, uint8_t Band,
                         uint8_t WidthCode, uint8_t Channel)
{
    size_t i;
    uint32_t span = (2u << WidthCode) - 2u;

    for (i = 0u; i < Count; i++) {
        const uint8_t *entry = Payload + 1u + 4u * i;
        uint8_t eBand = entry[1] & 0x03u;
        uint8_t eWidth = (entry[1] >> 2) & 0x03u;
        uint32_t center = entry[0];

        if (eBand != Band || eWidth != WidthCode) {
            continue;
        }
        if ((uint32_t)Channel + span >= center &&
            (uint32_t)Channel <= center + span) {
            return 1;
        }
    }
    return 0;
}

size_t
AppleWifiCentauriParseChannelList(const uint8_t *Payload, size_t Size,
                                  int Include6Ghz,
                                  struct apple_wifi_reg_channel *Out,
                                  size_t Capacity)
{
    size_t maxEntries;
    size_t count;
    size_t i, j;
    size_t outCount = 0u;

    if (Payload == NULL || Out == NULL || Size < 5u || Capacity == 0u) {
        return 0u;
    }
    maxEntries = (Size - 1u) / 4u;
    count = (size_t)Payload[0];
    if (count > maxEntries) {
        count = maxEntries;
    }

    for (i = 0u; i < count && outCount < Capacity; i++) {
        const uint8_t *entry = Payload + 1u + 4u * i;
        uint8_t ch = entry[0];
        uint8_t band = entry[1] & 0x03u;
        uint8_t widthCode = (entry[1] >> 2) & 0x03u;
        uint8_t flags = entry[1] & (APPLE_WIFI_CHAN_PASSIVE | APPLE_WIFI_CHAN_RADAR);
        uint16_t centerMhz;
        int duplicate = 0;

        /* Primary channels are the 20 MHz entries (widthCode == 0). */
        if (widthCode != 0u) {
            continue;
        }
        if (band == APPLE_WIFI_REG_BAND_6GHZ && !Include6Ghz) {
            continue;
        }
        if (band > APPLE_WIFI_REG_BAND_6GHZ) {
            continue;
        }
        centerMhz = AppleWifiChannelCenterMhz(band, ch);
        if (centerMhz == 0u) {
            continue;
        }
        /* Deduplicate in case firmware repeats a primary channel entry. */
        for (j = 0u; j < outCount; j++) {
            if (Out[j].band == band && Out[j].channel == ch) {
                Out[j].flags |= flags;
                duplicate = 1;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        Out[outCount].channel = ch;
        Out[outCount].band = band;
        Out[outCount].flags = flags;
        Out[outCount].widths = APPLE_WIFI_WIDTH_20;
        if (CentauriHasCoveringWidth(Payload, count, band, 1u, ch)) {
            Out[outCount].widths |= APPLE_WIFI_WIDTH_40;
        }
        if (CentauriHasCoveringWidth(Payload, count, band, 2u, ch)) {
            Out[outCount].widths |= APPLE_WIFI_WIDTH_80;
        }
        if (CentauriHasCoveringWidth(Payload, count, band, 3u, ch)) {
            Out[outCount].widths |= APPLE_WIFI_WIDTH_160;
        }
        Out[outCount].center_mhz = centerMhz;
        outCount++;
    }

    return outCount;
}
