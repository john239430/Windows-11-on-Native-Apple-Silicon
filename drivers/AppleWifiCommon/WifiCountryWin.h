/* SPDX-License-Identifier: MIT */
#ifndef APPLE_WIFI_COUNTRY_WIN_H
#define APPLE_WIFI_COUNTRY_WIN_H

/*
 * Shared KMDF registry helpers for reading WifiCountry overrides and Windows
 * system Geo / Locale settings at PASSIVE_LEVEL.
 *
 * Requires <ntddk.h> and <wdf.h> to be included before this header.
 */
#include "WifiCountry.h"

static __inline BOOLEAN
AppleWifiWinQueryCountryValue(WDFKEY Key, PCUNICODE_STRING ValueName,
                              char Alpha2Out[2], BOOLEAN *PresentOut)
{
    UCHAR buf[32];
    ULONG actualLen = 0;
    ULONG type = REG_NONE;
    NTSTATUS status;

    if (PresentOut != NULL) {
        *PresentOut = FALSE;
    }
    if (Key == NULL || ValueName == NULL || Alpha2Out == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    RtlZeroMemory(buf, sizeof(buf));
    status = WdfRegistryQueryValue(Key, ValueName, sizeof(buf), buf,
                                   &actualLen, &type);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND) {
        return FALSE;
    }
    if (PresentOut != NULL) {
        *PresentOut = TRUE;
    }
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }
    if (type == REG_BINARY) {
        return AppleWifiCountryParseBytes(buf, (size_t)actualLen, Alpha2Out)
                   ? TRUE
                   : FALSE;
    }
    if (type == REG_SZ && (actualLen % sizeof(WCHAR)) == 0u) {
        return AppleWifiCountryParseUtf16((const uint16_t *)buf,
                                          (size_t)(actualLen / sizeof(WCHAR)),
                                          Alpha2Out)
                   ? TRUE
                   : FALSE;
    }
    return FALSE;
}

static __inline BOOLEAN
AppleWifiWinReadSystemCountry(char Alpha2Out[2],
                              enum apple_wifi_country_source *SourceOut)
{
    DECLARE_CONST_UNICODE_STRING(
        geoKeyPath,
        L"\\Registry\\User\\.DEFAULT\\Control Panel\\International\\Geo");
    DECLARE_CONST_UNICODE_STRING(
        intlKeyPath,
        L"\\Registry\\User\\.DEFAULT\\Control Panel\\International");
    DECLARE_CONST_UNICODE_STRING(nameVal, L"Name");
    DECLARE_CONST_UNICODE_STRING(nationVal, L"Nation");
    DECLARE_CONST_UNICODE_STRING(localeVal, L"LocaleName");
    WDFKEY key = NULL;
    UCHAR buf[64];
    ULONG actualLen = 0;
    ULONG type = REG_NONE;

    if (SourceOut != NULL) {
        *SourceOut = APPLE_WIFI_COUNTRY_SRC_NONE;
    }
    if (Alpha2Out == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    if (NT_SUCCESS(WdfRegistryOpenKey(NULL, &geoKeyPath, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        /* Windows 10 1803+ / Windows 11 stores direct ISO-3166 alpha-2 in
         * Geo\Name (e.g. "DE", "JP", "GB", "US"). */
        if (AppleWifiWinQueryCountryValue(key, &nameVal, Alpha2Out, NULL)) {
            WdfRegistryClose(key);
            if (SourceOut != NULL) {
                *SourceOut = APPLE_WIFI_COUNTRY_SRC_WINDOWS_GEO;
            }
            return TRUE;
        }
        /* Fallback to numeric Windows GEOID in Geo\Nation (REG_SZ or DWORD). */
        RtlZeroMemory(buf, sizeof(buf));
        actualLen = 0;
        type = REG_NONE;
        if (NT_SUCCESS(WdfRegistryQueryValue(key, &nationVal, sizeof(buf), buf,
                                             &actualLen, &type))) {
            int ok = 0;
            if (type == REG_SZ && (actualLen % sizeof(WCHAR)) == 0u) {
                ok = AppleWifiCountryParseWindowsNationUtf16(
                    (const uint16_t *)buf, (size_t)(actualLen / sizeof(WCHAR)),
                    Alpha2Out);
            } else if (type == REG_DWORD && actualLen == sizeof(ULONG)) {
                ULONG geoId = 0;
                RtlCopyMemory(&geoId, buf, sizeof(geoId));
                ok = AppleWifiCountryFromWindowsGeoId((uint32_t)geoId,
                                                      Alpha2Out);
            }
            if (ok) {
                WdfRegistryClose(key);
                if (SourceOut != NULL) {
                    *SourceOut = APPLE_WIFI_COUNTRY_SRC_WINDOWS_GEO;
                }
                return TRUE;
            }
        }
        WdfRegistryClose(key);
        key = NULL;
    }

    /* Final OS fallback: BCP-47 region subtag from .DEFAULT LocaleName
     * (e.g. "de-DE" -> "DE", "zh-Hans-CN" -> "CN"). */
    if (NT_SUCCESS(WdfRegistryOpenKey(NULL, &intlKeyPath, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlZeroMemory(buf, sizeof(buf));
        actualLen = 0;
        type = REG_NONE;
        if (NT_SUCCESS(WdfRegistryQueryValue(key, &localeVal, sizeof(buf), buf,
                                             &actualLen, &type)) &&
            type == REG_SZ && (actualLen % sizeof(WCHAR)) == 0u &&
            AppleWifiCountryFromLocaleNameUtf16(
                (const uint16_t *)buf, (size_t)(actualLen / sizeof(WCHAR)),
                Alpha2Out)) {
            WdfRegistryClose(key);
            if (SourceOut != NULL) {
                *SourceOut = APPLE_WIFI_COUNTRY_SRC_WINDOWS_LOCALE;
            }
            return TRUE;
        }
        WdfRegistryClose(key);
    }

    return FALSE;
}

#endif
