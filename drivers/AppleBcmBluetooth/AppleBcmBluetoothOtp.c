/* SPDX-License-Identifier: MIT */
#include "AppleBcmBluetoothOtp.h"

#include <string.h>

static int
AppleBcmBtIsSpace(uint8_t Byte)
{
    return Byte == ' ';
}

static uint8_t
AppleBcmBtToLowerAscii(uint8_t Byte)
{
    if (Byte >= 'A' && Byte <= 'Z')
        return (uint8_t)(Byte - 'A' + 'a');
    return Byte;
}

/* Bounded strnlen: the length of the NUL-terminated run starting at Data,
 * never reading past Data[MaxLength - 1]. Returns MaxLength if no NUL was
 * found in bounds (caller must treat that as "not terminated"). */
static size_t
AppleBcmBtBoundedStrnlen(const uint8_t *Data, size_t MaxLength)
{
    size_t index;

    for (index = 0; index < MaxLength; index++) {
        if (Data[index] == '\0')
            return index;
    }
    return MaxLength;
}

/* Bounded copy of tag/value strings, matching bcm4377_parse_otp_str(). Str
 * must already be known-NUL-terminated within [Str, Str + StrBound). */
static int
AppleBcmBtParseOtpStr(const uint8_t *Str, size_t StrBound, int IsChipParams,
                      APPLE_BCM_BT_OTP_INFO *Info)
{
    size_t pos = 0;

    while (pos < StrBound && AppleBcmBtIsSpace(Str[pos]))
        pos++;

    while (pos < StrBound && Str[pos] != '\0') {
        uint8_t tag;
        size_t valueStart;
        size_t valueLength;
        size_t skipToken;

        tag = Str[pos++];
        if (pos >= StrBound || Str[pos] != '=')
            return 0;
        pos++;

        valueStart = pos;
        while (pos < StrBound && Str[pos] != '\0' && Str[pos] != ' ')
            pos++;
        valueLength = pos - valueStart;

        if (valueLength > (APPLE_BCM_BT_OTP_MAX_PARAM_LEN - 1))
            return 0;

        if (IsChipParams && tag == 's') {
            if (valueLength >= sizeof(Info->Stepping))
                return 0;
            for (skipToken = 0; skipToken < valueLength; skipToken++)
                Info->Stepping[skipToken] = (char)AppleBcmBtToLowerAscii(
                    Str[valueStart + skipToken]);
            Info->Stepping[valueLength] = '\0';
        } else if (!IsChipParams && tag == 'V') {
            if (valueLength >= sizeof(Info->Vendor))
                return 0;
            memcpy(Info->Vendor, &Str[valueStart], valueLength);
            Info->Vendor[valueLength] = '\0';
        }

        while (pos < StrBound && AppleBcmBtIsSpace(Str[pos]))
            pos++;
    }

    return 1;
}

static int
AppleBcmBtParseOtpSysVendor(const uint8_t *Payload, size_t PayloadLength,
                            APPLE_BCM_BT_OTP_INFO *Info)
{
    size_t idx = 4;
    size_t chipParamsStart;
    size_t chipParamsLen;
    size_t boardParamsStart;
    size_t boardParamsLen;
    uint32_t header;

    if (PayloadLength < 6)
        return 0;

    header = (uint32_t)Payload[0] | ((uint32_t)Payload[1] << 8) |
             ((uint32_t)Payload[2] << 16) | ((uint32_t)Payload[3] << 24);
    if (header != APPLE_BCM_BT_OTP_VENDOR_HEADER)
        return 0;

    chipParamsStart = idx;
    chipParamsLen = AppleBcmBtBoundedStrnlen(&Payload[idx], PayloadLength - idx);
    idx += chipParamsLen + 1;
    if (idx >= PayloadLength)
        return 0;

    boardParamsStart = idx;
    boardParamsLen = AppleBcmBtBoundedStrnlen(&Payload[idx], PayloadLength - idx);
    idx += boardParamsLen;
    if (idx >= PayloadLength)
        return 0;

    memset(Info, 0, sizeof(*Info));
    if (!AppleBcmBtParseOtpStr(&Payload[chipParamsStart], chipParamsLen, 1,
                               Info))
        return 0;
    if (!AppleBcmBtParseOtpStr(&Payload[boardParamsStart], boardParamsLen, 0,
                               Info))
        return 0;

    if (Info->Stepping[0] == '\0' || Info->Vendor[0] == '\0')
        return 0;

    return 1;
}

int
AppleBcmBtParseOtp(const uint8_t *Otp, size_t OtpLength,
                   APPLE_BCM_BT_OTP_INFO *Info)
{
    size_t i;
    int foundSysVendor = 0;
    int result = 0;

    if (Otp == NULL || Info == NULL || OtpLength < APPLE_BCM_BT_OTP_SIZE)
        return 0;

    i = 0;
    while (i < (APPLE_BCM_BT_OTP_SIZE - 1)) {
        uint8_t type = Otp[i];
        uint8_t length = Otp[i + 1];

        if (type == 0)
            break;
        if ((i + 2u + length) > APPLE_BCM_BT_OTP_SIZE)
            break;

        if (type == APPLE_BCM_BT_OTP_TAG_SYS_VENDOR) {
            foundSysVendor = 1;
            result = AppleBcmBtParseOtpSysVendor(&Otp[i + 2], length, Info);
        }

        i += 2u + length;
    }

    return foundSysVendor && result;
}

int
AppleBcmBtTranslateVendorToken(const char *Vendor, char *Out, size_t OutSize)
{
    if (Vendor == NULL || Out == NULL || OutSize == 0)
        return 0;
    /* drivers/AppleBcmWifi/README.md: "the current local validator
     * has one proven selector translation, OTP `u` to package token `USI`;
     * unknown values remain a hard failure." */
    if (strcmp(Vendor, "u") == 0) {
        if (OutSize < 4)
            return 0;
        memcpy(Out, "USI", 4);
        return 1;
    }
    if (strcmp(Vendor, "a") == 0) {
        if (OutSize < 6)
            return 0;
        memcpy(Out, "AMKOR", 6);
        return 1;
    }
    if (strcmp(Vendor, "m") == 0) {
        if (OutSize < 4)
            return 0;
        memcpy(Out, "MUR", 4);
        return 1;
    }
    return 0;
}

static int
AppleBcmBtFormatFirmwareName(char *Out, size_t OutSize, const char *BoardType,
                             const char *Stepping, const char *VendorToken,
                             const char *Suffix, int IncludeVendor)
{
    static const char prefix[] = "brcm/brcmbt4388";
    const char *boardType =
        (BoardType != NULL && BoardType[0] != '\0') ? BoardType
                                                    : APPLE_BCM_BT_BOARD_TYPE;
    size_t pos = 0;
    size_t partLength;

#define APPEND_LITERAL(str)                                                  \
    do {                                                                     \
        partLength = sizeof(str) - 1;                                        \
        if (pos + partLength >= OutSize)                                     \
            return 0;                                                       \
        memcpy(&Out[pos], (str), partLength);                                \
        pos += partLength;                                                   \
    } while (0)
#define APPEND_STRING(str)                                                   \
    do {                                                                     \
        partLength = strlen(str);                                            \
        if (pos + partLength >= OutSize)                                     \
            return 0;                                                       \
        memcpy(&Out[pos], (str), partLength);                                \
        pos += partLength;                                                   \
    } while (0)

    APPEND_LITERAL(prefix);
    APPEND_STRING(Stepping);
    if (pos + 1 >= OutSize)
        return 0;
    Out[pos++] = '-';
    APPEND_STRING(boardType);
    if (IncludeVendor) {
        if (pos + 1 >= OutSize)
            return 0;
        Out[pos++] = '-';
        APPEND_STRING(VendorToken);
    }
    if (pos + 1 >= OutSize)
        return 0;
    Out[pos++] = '.';
    APPEND_STRING(Suffix);
    Out[pos] = '\0';

#undef APPEND_LITERAL
#undef APPEND_STRING
    return 1;
}

int
AppleBcmBtBuildFirmwareNamesForBoard(const char *BoardType,
                                     const char *Stepping,
                                     const char *VendorToken,
                                     const char *Suffix, char *PrimaryOut,
                                     size_t PrimaryOutSize, char *FallbackOut,
                                     size_t FallbackOutSize)
{
    if (Stepping == NULL || VendorToken == NULL || Suffix == NULL ||
        PrimaryOut == NULL || FallbackOut == NULL)
        return 0;
    if (Stepping[0] == '\0' || VendorToken[0] == '\0' || Suffix[0] == '\0')
        return 0;

    if (!AppleBcmBtFormatFirmwareName(PrimaryOut, PrimaryOutSize, BoardType,
                                      Stepping, VendorToken, Suffix, 1))
        return 0;
    if (!AppleBcmBtFormatFirmwareName(FallbackOut, FallbackOutSize, BoardType,
                                      Stepping, VendorToken, Suffix, 0))
        return 0;
    return 1;
}

int
AppleBcmBtBuildFirmwareNames(const char *Stepping, const char *VendorToken,
                             const char *Suffix, char *PrimaryOut,
                             size_t PrimaryOutSize, char *FallbackOut,
                             size_t FallbackOutSize)
{
    return AppleBcmBtBuildFirmwareNamesForBoard(
        APPLE_BCM_BT_BOARD_TYPE, Stepping, VendorToken, Suffix, PrimaryOut,
        PrimaryOutSize, FallbackOut, FallbackOutSize);
}

int
AppleBcmBtIsPlaceholderBdAddr(const uint8_t Addr[6], uint16_t ChipId)
{
    if (Addr == NULL)
        return 0;
    if (Addr[0] != 0x93)
        return 0;
    if (Addr[1] != 0x76)
        return 0;
    if (Addr[2] != 0x00)
        return 0;
    if (Addr[4] != (uint8_t)(ChipId & 0xffu))
        return 0;
    if (Addr[5] != (uint8_t)(ChipId >> 8))
        return 0;
    return 1;
}

void
AppleBcmBtBuildSetBdAddrPayload(const uint8_t Addr[6], uint8_t Payload[6])
{
    if (Addr == NULL || Payload == NULL)
        return;
    memcpy(Payload, Addr, 6);
}
