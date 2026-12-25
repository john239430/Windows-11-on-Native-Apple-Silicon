/* SPDX-License-Identifier: MIT */
/*
 * Aurora Control -- Native ARM64 Win32 control panel for Apple Silicon on Windows:
 *   - Keyboard Backlight control (slider + presets, synced live with F5/F6)
 *   - Live SMC thermal sensors (SoC, P-core, E-core, GPU, Skin, Battery, SSD)
 *   - Live System Power (PSTR/PDTR watts) & Battery status
 *   - Live CPU Cluster Frequencies / Fan Control & Charge Limit
 *   - Force Touch Trackpad & Haptics (intensity, click weight, quiet/force click,
 *     tap-to-click, palm rejection, typing DWT, Fn-row mode)
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <setupapi.h>
#include <shellapi.h>
#include <winioctl.h>
#include <hidsdi.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- Device interface GUIDs & IOCTLs (matching kernel headers) ----------- */

static const GUID kKblGuid = {
    0x60950781u, 0x5aa4u, 0x40c0u,
    { 0xa3u, 0xfeu, 0xe0u, 0x2du, 0xeeu, 0xe1u, 0x0du, 0x6eu }
};

static const GUID kSmcGuid = {
    0x7f3ea6f2u, 0x96a4u, 0x4c0fu,
    { 0xb6u, 0xa8u, 0x2au, 0x8au, 0x55u, 0xe0u, 0xbeu, 0x26u }
};

#define IOCTL_APPLE_KBL_GET_BRIGHTNESS \
    CTL_CODE(0x8a31u, 0x800u, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_APPLE_KBL_SET_BRIGHTNESS \
    CTL_CODE(0x8a31u, 0x801u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct _APPLE_KBL_BRIGHTNESS {
    UINT32 Brightness;
    UINT32 MaxBrightness;
} APPLE_KBL_BRIGHTNESS;

#define IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION_RAW 0x480008u
#define APPLE_SMCGPIO_DIAG_VERSION          3u
#define APPLE_SMCGPIO_DIAG_READ_KEY         2u
#define APPLE_SMCGPIO_DIAG_SET_FAN_TARGET   4u
#define APPLE_SMCGPIO_DIAG_SET_FAN_AUTO     5u
#define APPLE_SMCGPIO_DIAG_SET_CHARGE_LIMIT 7u
#define APPLE_SMCGPIO_DIAG_MAX_READ         32u

typedef struct _APPLE_SMCGPIO_DIAG_IN {
    UINT32 Version;
    UINT32 Function;
    UCHAR  Key[4];
    UINT32 Size;
    UINT32 FanIndex;
    UINT32 TargetRpmBits;
} APPLE_SMCGPIO_DIAG_IN;

typedef struct _APPLE_SMCGPIO_DIAG_OUT {
    UINT32 SessionUp;
    UINT32 Crashed;
    UINT64 ShmemAddress;
    UINT32 NotificationCount;
    UINT32 LastResultCode;
    UINT64 ConnectedMask;
    UINT32 Size;
    UCHAR  Data[APPLE_SMCGPIO_DIAG_MAX_READ];
    UINT32 KeySize;
    UCHAR  KeyTypeCode[4];
    UINT32 KeyFlags;
} APPLE_SMCGPIO_DIAG_OUT;

#include "AppleCpuFreqPepIoctl.h"
#include "AppleMtpHidIoctl.h"

static const GUID kMtpGuid = {
    0x9c51a7e4u, 0x3b8du, 0x4f22u,
    { 0x91u, 0xa6u, 0x5eu, 0x2cu, 0x84u, 0xd0u, 0xb7u, 0x13u }
};

static const GUID kHidGuid = {
    0x4d1e55b2u, 0xf16fu, 0x11cfu,
    { 0x88u, 0xcbu, 0x00u, 0x11u, 0x11u, 0x00u, 0x00u, 0x30u }
};

#define M6IN_HID_VID                0x1209u
#define M6IN_HID_PID                0x0001u
#define M6IN_HID_VENDOR_USAGE_PAGE  0xFF00u
#define M6IN_HID_VENDOR_USAGE       0x00A1u
#define M6IN_HID_RID_SETTINGS       0x50u
#define M6IN_HID_RID_TEST_HAPTIC    0x51u

/* ---- Control IDs & UI styling -------------------------------------------- */

#define ID_SLIDER_KBL    1001
#define ID_SLIDER_MTP    1002
#define ID_BTN_KBL_0     1010
#define ID_BTN_KBL_25    1011
#define ID_BTN_KBL_50    1012
#define ID_BTN_KBL_75    1013
#define ID_BTN_KBL_100   1014
#define ID_BTN_FAN_AUTO  1020
#define ID_BTN_FAN_2500  1021
#define ID_BTN_FAN_4000  1022
#define ID_BTN_FAN_6000  1023
#define ID_BTN_FAN_MAX   1024
#define ID_BTN_CHG_80    1030
#define ID_BTN_CHG_100   1031
#define ID_BTN_MTP_TEST  1040
#define ID_BTN_MTP_LIGHT 1041
#define ID_BTN_MTP_MED   1042
#define ID_BTN_MTP_FIRM  1043
#define ID_BTN_MTP_QUIET 1044
#define ID_BTN_MTP_FORCE 1045
#define ID_BTN_MTP_TAP   1046
#define ID_BTN_MTP_PALM  1047
#define ID_BTN_MTP_DWT   1048
#define ID_BTN_MTP_FN    1049
#define ID_TIMER_POLL    2001
#define WM_TRAYICON      (WM_APP + 1)
#define ID_TRAY_SHOW     3001
#define ID_TRAY_EXIT     3002

#define CLR_BG           RGB(24, 26, 32)
#define CLR_CARD         RGB(34, 38, 48)
#define CLR_BORDER       RGB(56, 62, 78)
#define CLR_TEXT         RGB(238, 242, 248)
#define CLR_MUTED        RGB(154, 164, 184)
#define CLR_ACCENT       RGB(88, 166, 255)
#define CLR_OK           RGB(74, 222, 128)
#define CLR_WARN         RGB(251, 191, 36)
#define CLR_HOT          RGB(249, 115, 22)
#define CLR_CRIT         RGB(248, 113, 113)

/* ---- Global state -------------------------------------------------------- */

static HWND gHwnd = NULL;
static HWND gSlider = NULL;
static HWND gMtpSlider = NULL;
static HWND gMtpBtns[10] = { NULL };
static HBRUSH gBrushBg = NULL;
static HBRUSH gBrushCard = NULL;
static HFONT gFontTitle = NULL;
static HFONT gFontSection = NULL;
static HFONT gFontBody = NULL;
static HFONT gFontBig = NULL;
static HFONT gFontMono = NULL;
static NOTIFYICONDATAW gNid;
static BOOL gTrayAdded = FALSE;
static BOOL gUpdatingSlider = FALSE;
static BOOL gUpdatingMtpSlider = FALSE;

static HANDLE gKblHandle = INVALID_HANDLE_VALUE;
static HANDLE gSmcHandle = INVALID_HANDLE_VALUE;
static HANDLE gCpuHandle = INVALID_HANDLE_VALUE;
static HANDLE gMtpHandle = INVALID_HANDLE_VALUE;
static BOOL   gMtpIsHid = FALSE;
static ULONG  gMtpHidFeatureLen = 0u;

typedef struct _TELEMETRY_SNAPSHOT {
    BOOL  KblOk;
    UINT32 KblVal;
    UINT32 KblMax;

    BOOL  SmcOk;
    float TDie;      /* TVD0 */
    float TPcore;    /* TVDP / Tp05 / Tp00 */
    float TEcore;    /* TVDE / Te07 / Te04 */
    float TGpu;      /* TVDG / Tg07 / Tg04 */
    float TAgx;      /* Ta0O / Ta00 */
    float TSkinL;    /* TVS0 / Ts0P */
    float TSkinR;    /* TVS1 / Ts1P */
    float TBatt;     /* TB0T */
    float TSsd;      /* TH0x / TH0A / TH0T */
    float PowerSysW; /* PSTR */
    float PowerDcW;  /* PDTR */

    BOOL  HasFan;    /* FNum >= 1 (MacBook Pro J516c / J804 / J414s) */
    UINT8 FanCount;  /* 1 or 2 */
    float FanRpm;    /* F0Ac */
    float FanTarget; /* F0Tg */
    float FanMin;    /* F0Mn */
    float FanMax;    /* F0Mx */
    UINT8 FanMode;   /* F0Md: 0=Auto, 1=Manual, 3=System */
    float Fan1Rpm;   /* F1Ac (dual-fan systems) */
    float Fan1Target;/* F1Tg */
    float Fan1Min;   /* F1Mn */
    float Fan1Max;   /* F1Mx */
    UINT8 Fan1Mode;  /* F1Md */

    BOOL  ChargeLimOk;
    UINT8 ChargeLim80; /* CHWA: 1=80%, 0=100% */

    BOOL  CpuOk;
    APPLE_CPUFREQ_PEP_STATUS Cpu;

    BOOL  MtpOk;
    APPLE_MTP_SETTINGS Mtp;

    int   BattPct;
    BOOL  OnAc;
} TELEMETRY_SNAPSHOT;

static TELEMETRY_SNAPSHOT gSnap;

/* ---- Hardware I/O helpers ------------------------------------------------ */

static HANDLE
OpenFirstDeviceInterface(const GUID *Guid, DWORD Access)
{
    HDEVINFO info = SetupDiGetClassDevsW(
        Guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA ifData;
    DWORD reqSize = 0;
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = NULL;
    HANDLE h = INVALID_HANDLE_VALUE;

    if (info == INVALID_HANDLE_VALUE)
        return INVALID_HANDLE_VALUE;

    ZeroMemory(&ifData, sizeof(ifData));
    ifData.cbSize = sizeof(ifData);
    if (SetupDiEnumDeviceInterfaces(info, NULL, Guid, 0, &ifData)) {
        SetupDiGetDeviceInterfaceDetailW(info, &ifData, NULL, 0, &reqSize, NULL);
        if (reqSize > sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
            detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)HeapAlloc(
                GetProcessHeap(), HEAP_ZERO_MEMORY, reqSize);
            if (detail != NULL) {
                detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
                if (SetupDiGetDeviceInterfaceDetailW(
                        info, &ifData, detail, reqSize, NULL, NULL)) {
                    h = CreateFileW(
                        detail->DevicePath, Access,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                }
                HeapFree(GetProcessHeap(), 0, detail);
            }
        }
    }
    SetupDiDestroyDeviceInfoList(info);
    return h;
}

static BOOL
KblEnsureOpen(void)
{
    if (gKblHandle != INVALID_HANDLE_VALUE)
        return TRUE;
    gKblHandle = OpenFirstDeviceInterface(&kKblGuid, GENERIC_READ | GENERIC_WRITE);
    if (gKblHandle == INVALID_HANDLE_VALUE)
        gKblHandle = OpenFirstDeviceInterface(&kKblGuid, GENERIC_READ);
    return gKblHandle != INVALID_HANDLE_VALUE;
}

static BOOL
KblGet(UINT32 *OutVal, UINT32 *OutMax)
{
    APPLE_KBL_BRIGHTNESS b = { 0, 0 };
    DWORD ret = 0;

    if (!KblEnsureOpen())
        return FALSE;
    if (!DeviceIoControl(
            gKblHandle, IOCTL_APPLE_KBL_GET_BRIGHTNESS,
            NULL, 0, &b, sizeof(b), &ret, NULL) || ret < sizeof(b)) {
        CloseHandle(gKblHandle);
        gKblHandle = INVALID_HANDLE_VALUE;
        return FALSE;
    }
    *OutVal = b.Brightness;
    *OutMax = b.MaxBrightness ? b.MaxBrightness : 255u;
    return TRUE;
}

static BOOL
KblSet(UINT32 Val)
{
    APPLE_KBL_BRIGHTNESS b = { Val, 255u };
    DWORD ret = 0;

    if (!KblEnsureOpen())
        return FALSE;
    if (!DeviceIoControl(
            gKblHandle, IOCTL_APPLE_KBL_SET_BRIGHTNESS,
            &b, sizeof(b), &b, sizeof(b), &ret, NULL)) {
        CloseHandle(gKblHandle);
        gKblHandle = INVALID_HANDLE_VALUE;
        return FALSE;
    }
    gSnap.KblOk = TRUE;
    gSnap.KblVal = b.Brightness;
    gSnap.KblMax = b.MaxBrightness ? b.MaxBrightness : 255u;
    return TRUE;
}

static BOOL
SmcEnsureOpen(void)
{
    if (gSmcHandle != INVALID_HANDLE_VALUE)
        return TRUE;
    gSmcHandle = OpenFirstDeviceInterface(&kSmcGuid, GENERIC_READ | GENERIC_WRITE);
    if (gSmcHandle == INVALID_HANDLE_VALUE)
        gSmcHandle = OpenFirstDeviceInterface(&kSmcGuid, GENERIC_READ);
    return gSmcHandle != INVALID_HANDLE_VALUE;
}

static BOOL
SmcReadKeyRaw(const char Key[4], UINT32 Size, UCHAR *OutData, UINT32 *OutSize)
{
    APPLE_SMCGPIO_DIAG_IN inBuf;
    APPLE_SMCGPIO_DIAG_OUT outBuf;
    DWORD ret = 0;

    if (!SmcEnsureOpen())
        return FALSE;

    ZeroMemory(&inBuf, sizeof(inBuf));
    ZeroMemory(&outBuf, sizeof(outBuf));
    inBuf.Version = APPLE_SMCGPIO_DIAG_VERSION;
    inBuf.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    memcpy(inBuf.Key, Key, 4);
    inBuf.Size = Size;

    if (!DeviceIoControl(
            gSmcHandle, IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION_RAW,
            &inBuf, sizeof(inBuf), &outBuf, sizeof(outBuf), &ret, NULL)) {
        DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_NOT_FOUND &&
            err != ERROR_NOT_SUPPORTED && err != ERROR_INVALID_PARAMETER) {
            CloseHandle(gSmcHandle);
            gSmcHandle = INVALID_HANDLE_VALUE;
        }
        return FALSE;
    }
    if (outBuf.Size < Size || outBuf.Size > APPLE_SMCGPIO_DIAG_MAX_READ)
        return FALSE;
    memcpy(OutData, outBuf.Data, Size);
    if (OutSize != NULL)
        *OutSize = outBuf.Size;
    return TRUE;
}

static BOOL
SmcReadFloat(const char Key[4], float *OutVal)
{
    UCHAR raw[4];
    float v = 0.0f;
    if (!SmcReadKeyRaw(Key, 4u, raw, NULL))
        return FALSE;
    memcpy(&v, raw, 4);
    if (!isfinite(v))
        return FALSE;
    *OutVal = v;
    return TRUE;
}

static BOOL
SmcReadFloatAny(const char *const *Keys, size_t Count, float *OutVal)
{
    size_t i;
    for (i = 0; i < Count; i++) {
        if (SmcReadFloat(Keys[i], OutVal))
            return TRUE;
    }
    return FALSE;
}

static BOOL
SmcReadU8(const char Key[4], UINT8 *OutVal)
{
    return SmcReadKeyRaw(Key, 1u, OutVal, NULL);
}

static BOOL
SmcSetFanAuto(UINT32 FanIndex)
{
    APPLE_SMCGPIO_DIAG_IN inBuf;
    APPLE_SMCGPIO_DIAG_OUT outBuf;
    DWORD ret = 0;

    if (!SmcEnsureOpen())
        return FALSE;
    ZeroMemory(&inBuf, sizeof(inBuf));
    ZeroMemory(&outBuf, sizeof(outBuf));
    inBuf.Version = APPLE_SMCGPIO_DIAG_VERSION;
    inBuf.Function = APPLE_SMCGPIO_DIAG_SET_FAN_AUTO;
    inBuf.FanIndex = FanIndex;
    return DeviceIoControl(
        gSmcHandle, IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION_RAW,
        &inBuf, sizeof(inBuf), &outBuf, sizeof(outBuf), &ret, NULL);
}

static BOOL
SmcSetFanTarget(UINT32 FanIndex, float Rpm)
{
    APPLE_SMCGPIO_DIAG_IN inBuf;
    APPLE_SMCGPIO_DIAG_OUT outBuf;
    DWORD ret = 0;
    UINT32 bits = 0;

    if (!SmcEnsureOpen())
        return FALSE;
    memcpy(&bits, &Rpm, 4);
    ZeroMemory(&inBuf, sizeof(inBuf));
    ZeroMemory(&outBuf, sizeof(outBuf));
    inBuf.Version = APPLE_SMCGPIO_DIAG_VERSION;
    inBuf.Function = APPLE_SMCGPIO_DIAG_SET_FAN_TARGET;
    inBuf.FanIndex = FanIndex;
    inBuf.TargetRpmBits = bits;
    return DeviceIoControl(
        gSmcHandle, IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION_RAW,
        &inBuf, sizeof(inBuf), &outBuf, sizeof(outBuf), &ret, NULL);
}

static BOOL
SmcSetChargeLimit(UINT32 Percent)
{
    APPLE_SMCGPIO_DIAG_IN inBuf;
    APPLE_SMCGPIO_DIAG_OUT outBuf;
    DWORD ret = 0;

    if (!SmcEnsureOpen())
        return FALSE;
    ZeroMemory(&inBuf, sizeof(inBuf));
    ZeroMemory(&outBuf, sizeof(outBuf));
    inBuf.Version = APPLE_SMCGPIO_DIAG_VERSION;
    inBuf.Function = APPLE_SMCGPIO_DIAG_SET_CHARGE_LIMIT;
    inBuf.Size = Percent;
    return DeviceIoControl(
        gSmcHandle, IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION_RAW,
        &inBuf, sizeof(inBuf), &outBuf, sizeof(outBuf), &ret, NULL);
}

static void
MtpClose(void)
{
    if (gMtpHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(gMtpHandle);
        gMtpHandle = INVALID_HANDLE_VALUE;
    }
    gMtpIsHid = FALSE;
    gMtpHidFeatureLen = 0u;
}

static HANDLE
OpenMtpHidCollection(ULONG *OutFeatureLen)
{
    HDEVINFO info = SetupDiGetClassDevsW(
        &kHidGuid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA ifData;
    DWORD idx;
    HANDLE found = INVALID_HANDLE_VALUE;

    if (info == INVALID_HANDLE_VALUE)
        return INVALID_HANDLE_VALUE;

    for (idx = 0; ; idx++) {
        DWORD reqSize = 0;
        PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = NULL;
        HANDLE h = INVALID_HANDLE_VALUE;

        ZeroMemory(&ifData, sizeof(ifData));
        ifData.cbSize = sizeof(ifData);
        if (!SetupDiEnumDeviceInterfaces(info, NULL, &kHidGuid, idx, &ifData))
            break;

        SetupDiGetDeviceInterfaceDetailW(info, &ifData, NULL, 0, &reqSize, NULL);
        if (reqSize <= sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W))
            continue;

        detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)HeapAlloc(
            GetProcessHeap(), HEAP_ZERO_MEMORY, reqSize);
        if (detail == NULL)
            continue;
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (SetupDiGetDeviceInterfaceDetailW(
                info, &ifData, detail, reqSize, NULL, NULL)) {
            h = CreateFileW(
                detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h == INVALID_HANDLE_VALUE) {
                h = CreateFileW(
                    detail->DevicePath, 0,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            }
        }
        HeapFree(GetProcessHeap(), 0, detail);

        if (h == INVALID_HANDLE_VALUE)
            continue;

        HIDD_ATTRIBUTES attrs;
        ZeroMemory(&attrs, sizeof(attrs));
        attrs.Size = sizeof(attrs);
        if (HidD_GetAttributes(h, &attrs) &&
            attrs.VendorID == M6IN_HID_VID &&
            attrs.ProductID == M6IN_HID_PID) {
            PHIDP_PREPARSED_DATA ppd = NULL;
            if (HidD_GetPreparsedData(h, &ppd) && ppd != NULL) {
                HIDP_CAPS caps;
                ZeroMemory(&caps, sizeof(caps));
                if (HidP_GetCaps(ppd, &caps) == HIDP_STATUS_SUCCESS &&
                    caps.UsagePage == M6IN_HID_VENDOR_USAGE_PAGE &&
                    caps.Usage == M6IN_HID_VENDOR_USAGE &&
                    caps.FeatureReportByteLength >= (USHORT)(1u + sizeof(APPLE_MTP_SETTINGS)) &&
                    caps.FeatureReportByteLength <= 256u) {
                    *OutFeatureLen = caps.FeatureReportByteLength;
                    found = h;
                }
                HidD_FreePreparsedData(ppd);
            }
        }

        if (found != INVALID_HANDLE_VALUE)
            break;
        CloseHandle(h);
    }

    SetupDiDestroyDeviceInfoList(info);
    return found;
}

static BOOL
MtpEnsureOpen(void)
{
    if (gMtpHandle != INVALID_HANDLE_VALUE)
        return TRUE;
    gMtpIsHid = FALSE;
    gMtpHidFeatureLen = 0u;
    gMtpHandle = OpenFirstDeviceInterface(&kMtpGuid, GENERIC_READ | GENERIC_WRITE);
    if (gMtpHandle == INVALID_HANDLE_VALUE)
        gMtpHandle = OpenFirstDeviceInterface(&kMtpGuid, GENERIC_READ);
    if (gMtpHandle != INVALID_HANDLE_VALUE)
        return TRUE;
    gMtpHandle = OpenMtpHidCollection(&gMtpHidFeatureLen);
    if (gMtpHandle != INVALID_HANDLE_VALUE) {
        gMtpIsHid = TRUE;
        return TRUE;
    }
    return FALSE;
}

static BOOL
MtpGetSettings(APPLE_MTP_SETTINGS *OutSettings)
{
    APPLE_MTP_SETTINGS s;
    DWORD ret = 0;

    if (!MtpEnsureOpen())
        return FALSE;
    if (gMtpIsHid) {
        UCHAR buf[256];
        if (gMtpHidFeatureLen < 1u + sizeof(s) || gMtpHidFeatureLen > sizeof(buf)) {
            MtpClose();
            return FALSE;
        }
        ZeroMemory(buf, gMtpHidFeatureLen);
        buf[0] = M6IN_HID_RID_SETTINGS;
        if (!HidD_GetFeature(gMtpHandle, buf, gMtpHidFeatureLen)) {
            MtpClose();
            return FALSE;
        }
        memcpy(OutSettings, buf + 1, sizeof(*OutSettings));
        return TRUE;
    }
    ZeroMemory(&s, sizeof(s));
    if (!DeviceIoControl(
            gMtpHandle, IOCTL_APPLE_MTP_GET_SETTINGS,
            NULL, 0, &s, sizeof(s), &ret, NULL) || ret < sizeof(s)) {
        MtpClose();
        return FALSE;
    }
    *OutSettings = s;
    return TRUE;
}

static BOOL
MtpSetSettings(const APPLE_MTP_SETTINGS *InSettings)
{
    APPLE_MTP_SETTINGS req = *InSettings;
    APPLE_MTP_SETTINGS resp;
    DWORD ret = 0;

    if (!MtpEnsureOpen())
        return FALSE;
    req.Version = APPLE_MTP_SETTINGS_VERSION;
    if (gMtpIsHid) {
        UCHAR buf[256];
        if (gMtpHidFeatureLen < 1u + sizeof(req) || gMtpHidFeatureLen > sizeof(buf)) {
            MtpClose();
            return FALSE;
        }
        ZeroMemory(buf, gMtpHidFeatureLen);
        buf[0] = M6IN_HID_RID_SETTINGS;
        memcpy(buf + 1, &req, sizeof(req));
        if (!HidD_SetFeature(gMtpHandle, buf, gMtpHidFeatureLen)) {
            MtpClose();
            return FALSE;
        }
        if (MtpGetSettings(&resp)) {
            gSnap.MtpOk = TRUE;
            gSnap.Mtp = resp;
        }
        return TRUE;
    }
    ZeroMemory(&resp, sizeof(resp));
    if (!DeviceIoControl(
            gMtpHandle, IOCTL_APPLE_MTP_SET_SETTINGS,
            &req, sizeof(req), &resp, sizeof(resp), &ret, NULL)) {
        MtpClose();
        return FALSE;
    }
    if (ret >= sizeof(resp)) {
        gSnap.MtpOk = TRUE;
        gSnap.Mtp = resp;
    }
    return TRUE;
}

static BOOL
MtpTestHaptic(UINT32 Kind, UINT32 Intensity)
{
    APPLE_MTP_TEST_HAPTIC_REQ req;
    DWORD ret = 0;

    if (!MtpEnsureOpen())
        return FALSE;
    req.Version = APPLE_MTP_SETTINGS_VERSION;
    req.Kind = Kind;
    req.Intensity = Intensity;
    if (gMtpIsHid) {
        UCHAR buf[256];
        if (gMtpHidFeatureLen < 1u + sizeof(req) || gMtpHidFeatureLen > sizeof(buf)) {
            MtpClose();
            return FALSE;
        }
        ZeroMemory(buf, gMtpHidFeatureLen);
        buf[0] = M6IN_HID_RID_TEST_HAPTIC;
        memcpy(buf + 1, &req, sizeof(req));
        if (!HidD_SetFeature(gMtpHandle, buf, gMtpHidFeatureLen)) {
            MtpClose();
            return FALSE;
        }
        return TRUE;
    }
    if (!DeviceIoControl(
            gMtpHandle, IOCTL_APPLE_MTP_TEST_HAPTIC,
            &req, sizeof(req), NULL, 0, &ret, NULL)) {
        MtpClose();
        return FALSE;
    }
    return TRUE;
}

static void
SyncMtpControls(void)
{
    wchar_t lbl[48];
    int i;

    if (gMtpSlider != NULL && gSnap.MtpOk && GetCapture() != gMtpSlider) {
        int val = gSnap.Mtp.HapticEnabled ? (int)gSnap.Mtp.HapticIntensity : 0;
        if (val < 0) val = 0;
        if (val > 100) val = 100;
        gUpdatingMtpSlider = TRUE;
        SendMessageW(gMtpSlider, TBM_SETPOS, TRUE, val);
        gUpdatingMtpSlider = FALSE;
    }
    if (gMtpSlider != NULL)
        EnableWindow(gMtpSlider, gSnap.MtpOk);

    for (i = 0; i < 10; i++) {
        if (gMtpBtns[i] != NULL)
            EnableWindow(gMtpBtns[i], gSnap.MtpOk);
    }
    if (!gSnap.MtpOk)
        return;

    if (gMtpBtns[1] != NULL)
        SetWindowTextW(gMtpBtns[1], (gSnap.Mtp.ClickLevel == 1u) ? L"\x2022 Light" : L"Light");
    if (gMtpBtns[2] != NULL)
        SetWindowTextW(gMtpBtns[2], (gSnap.Mtp.ClickLevel == 2u) ? L"\x2022 Medium" : L"Medium");
    if (gMtpBtns[3] != NULL)
        SetWindowTextW(gMtpBtns[3], (gSnap.Mtp.ClickLevel == 3u) ? L"\x2022 Firm" : L"Firm");
    if (gMtpBtns[4] != NULL)
        SetWindowTextW(gMtpBtns[4], gSnap.Mtp.SilentClick ? L"Quiet: On" : L"Quiet: Off");
    if (gMtpBtns[5] != NULL)
        SetWindowTextW(gMtpBtns[5], gSnap.Mtp.ForceClickEnabled ? L"Force Click: On" : L"Force Click: Off");
    if (gMtpBtns[6] != NULL)
        SetWindowTextW(gMtpBtns[6], gSnap.Mtp.TapToClick ? L"Tap: On" : L"Tap: Off");
    if (gMtpBtns[7] != NULL)
        SetWindowTextW(gMtpBtns[7], gSnap.Mtp.PalmRejectionEnabled ? L"Palm: On" : L"Palm: Off");
    if (gMtpBtns[8] != NULL) {
        if (gSnap.Mtp.PalmTypingDelayMs == 0u)
            wcscpy(lbl, L"DWT: Off");
        else
            swprintf(lbl, 48, L"DWT: %ums", gSnap.Mtp.PalmTypingDelayMs);
        SetWindowTextW(gMtpBtns[8], lbl);
    }
    if (gMtpBtns[9] != NULL) {
        const wchar_t *fnLbl = L"Fn: Media";
        if (gSnap.Mtp.FnMode == 2u) fnLbl = L"Fn: F-Keys";
        else if (gSnap.Mtp.FnMode == 0u) fnLbl = L"Fn: Raw";
        SetWindowTextW(gMtpBtns[9], fnLbl);
    }
}

static void
PollTelemetry(void)
{
    static const char *const kPcoreKeys[] = { "TVDP", "Tp0b", "Tp05", "Tp00" };
    static const char *const kEcoreKeys[] = { "TVDE", "Te05", "Te07", "Te04" };
    static const char *const kGpuKeys[]   = { "TVDG", "Tg07", "Tg04", "Tf34" };
    static const char *const kAgxKeys[]   = { "Ta0O", "Ta00", "Tf04" };
    static const char *const kSkinLKeys[] = { "TVS0", "Ts0P" };
    static const char *const kSkinRKeys[] = { "TVS1", "Ts1P" };
    static const char *const kSsdKeys[]   = { "TH0x", "TH0A", "TH0T" };
    SYSTEM_POWER_STATUS sps;
    DWORD ret = 0;
    UINT32 kVal = 0, kMax = 255u;
    UINT8 fnum = 0, fmode = 0, f1mode = 0, chwa = 0;

    gSnap.KblOk = KblGet(&kVal, &kMax);
    if (gSnap.KblOk) {
        gSnap.KblVal = kVal;
        gSnap.KblMax = kMax;
        if (gSlider != NULL && GetCapture() != gSlider) {
            int pct = (int)((kVal * 100u + (kMax / 2u)) / kMax);
            gUpdatingSlider = TRUE;
            SendMessageW(gSlider, TBM_SETPOS, TRUE, pct);
            gUpdatingSlider = FALSE;
        }
    }

    {
        static const char *kDieKeys[4] = { "TVD0", "Tf04", "Tp0b", "Tp01" };
        gSnap.SmcOk = SmcReadFloatAny(kDieKeys, 4, &gSnap.TDie);
    }
    if (gSnap.SmcOk) {
        (void)SmcReadFloatAny(kPcoreKeys, 4, &gSnap.TPcore);
        (void)SmcReadFloatAny(kEcoreKeys, 4, &gSnap.TEcore);
        if (!SmcReadFloatAny(kGpuKeys, 3, &gSnap.TGpu) || gSnap.TGpu < 1.0f)
            (void)SmcReadFloat("Tf34", &gSnap.TGpu);
        (void)SmcReadFloatAny(kAgxKeys,   3, &gSnap.TAgx);
        (void)SmcReadFloatAny(kSkinLKeys, 2, &gSnap.TSkinL);
        (void)SmcReadFloatAny(kSkinRKeys, 2, &gSnap.TSkinR);
        (void)SmcReadFloat("TB0T", &gSnap.TBatt);
        (void)SmcReadFloatAny(kSsdKeys,   3, &gSnap.TSsd);
        (void)SmcReadFloat("PSTR", &gSnap.PowerSysW);
        (void)SmcReadFloat("PDTR", &gSnap.PowerDcW);

        if (SmcReadU8("FNum", &fnum) && fnum >= 1u) {
            gSnap.HasFan = TRUE;
            gSnap.FanCount = (fnum > 2u) ? 2u : fnum;
            (void)SmcReadFloat("F0Ac", &gSnap.FanRpm);
            (void)SmcReadFloat("F0Tg", &gSnap.FanTarget);
            (void)SmcReadFloat("F0Mn", &gSnap.FanMin);
            (void)SmcReadFloat("F0Mx", &gSnap.FanMax);
            if (SmcReadU8("F0Md", &fmode))
                gSnap.FanMode = fmode;
            if (gSnap.FanCount >= 2u) {
                (void)SmcReadFloat("F1Ac", &gSnap.Fan1Rpm);
                (void)SmcReadFloat("F1Tg", &gSnap.Fan1Target);
                (void)SmcReadFloat("F1Mn", &gSnap.Fan1Min);
                (void)SmcReadFloat("F1Mx", &gSnap.Fan1Max);
                if (SmcReadU8("F1Md", &f1mode))
                    gSnap.Fan1Mode = f1mode;
            }
        }
        if (SmcReadU8("CHWA", &chwa)) {
            gSnap.ChargeLimOk = TRUE;
            gSnap.ChargeLim80 = (chwa != 0u) ? 1u : 0u;
        }
    }

    if (gCpuHandle == INVALID_HANDLE_VALUE) {
        gCpuHandle = CreateFileW(
            L"\\\\.\\AuroraCpuFreq", GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (gCpuHandle != INVALID_HANDLE_VALUE) {
        APPLE_CPUFREQ_PEP_STATUS st;
        ZeroMemory(&st, sizeof(st));
        if (DeviceIoControl(
                gCpuHandle, IOCTL_APPLE_CPUFREQ_PEP_STATUS,
                NULL, 0, &st, sizeof(st), &ret, NULL) &&
            ret >= sizeof(st)) {
            gSnap.CpuOk = TRUE;
            gSnap.Cpu = st;
        } else {
            gSnap.CpuOk = FALSE;
            CloseHandle(gCpuHandle);
            gCpuHandle = INVALID_HANDLE_VALUE;
        }
    } else {
        gSnap.CpuOk = FALSE;
    }

    {
        APPLE_MTP_SETTINGS mtp;
        if (MtpGetSettings(&mtp)) {
            gSnap.MtpOk = TRUE;
            gSnap.Mtp = mtp;
        } else {
            gSnap.MtpOk = FALSE;
        }
        SyncMtpControls();
    }

    if (GetSystemPowerStatus(&sps)) {
        gSnap.BattPct = (sps.BatteryLifePercent <= 100) ? (int)sps.BatteryLifePercent : -1;
        gSnap.OnAc = (sps.ACLineStatus == 1);
    } else {
        gSnap.BattPct = -1;
        gSnap.OnAc = FALSE;
    }

    if (gTrayAdded) {
        if (gSnap.SmcOk && gSnap.HasFan) {
            if (gSnap.FanCount >= 2u) {
                swprintf(gNid.szTip, 128, L"Aurora Control | Die %.1f\x00B0C | Fans %.0f/%.0f RPM | %.1fW",
                         gSnap.TDie, gSnap.FanRpm, gSnap.Fan1Rpm, gSnap.PowerSysW);
            } else {
                swprintf(gNid.szTip, 128, L"Aurora Control | Die %.1f\x00B0C | Fan %.0f RPM | %.1fW",
                         gSnap.TDie, gSnap.FanRpm, gSnap.PowerSysW);
            }
        } else if (gSnap.SmcOk) {
            swprintf(gNid.szTip, 128, L"Aurora Control | Die %.1f\x00B0C | %.1fW | KBL %u%%",
                     gSnap.TDie, gSnap.PowerSysW,
                     gSnap.KblOk ? ((gSnap.KblVal * 100u + 127u) / gSnap.KblMax) : 0u);
        } else {
            wcscpy(gNid.szTip, L"Aurora Control (Apple Silicon)");
        }
        Shell_NotifyIconW(NIM_MODIFY, &gNid);
    }
}

/* ---- Drawing helpers ----------------------------------------------------- */

static COLORREF
TempColor(float c, float warn, float hot, float crit)
{
    if (c >= crit) return CLR_CRIT;
    if (c >= hot)  return CLR_HOT;
    if (c >= warn) return CLR_WARN;
    return CLR_OK;
}

static void
DrawCard(HDC hdc, int x, int y, int w, int h, const wchar_t *Title)
{
    HPEN pen = CreatePen(PS_SOLID, 1, CLR_BORDER);
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    HGDIOBJ oldBrush = SelectObject(hdc, gBrushCard);
    RECT r = { x + 16, y + 10, x + w - 16, y + 32 };

    RoundRect(hdc, x, y, x + w, y + h, 12, 12);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, CLR_ACCENT);
    SelectObject(hdc, gFontSection);
    DrawTextW(hdc, Title, -1, &r, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
}

static void
DrawMetricRow(HDC hdc, int x, int y, int w, const wchar_t *Label,
              const wchar_t *Value, COLORREF ValColor)
{
    RECT rl = { x, y, x + w - 110, y + 22 };
    RECT rv = { x + w - 115, y, x + w, y + 22 };

    SetBkMode(hdc, TRANSPARENT);
    SelectObject(hdc, gFontBody);
    SetTextColor(hdc, CLR_MUTED);
    DrawTextW(hdc, Label, -1, &rl, DT_LEFT | DT_SINGLELINE | DT_VCENTER);

    SelectObject(hdc, gFontMono);
    SetTextColor(hdc, ValColor);
    DrawTextW(hdc, Value, -1, &rv, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
}

static void
PaintWindow(HWND hwnd, HDC hdc)
{
    RECT rc;
    wchar_t buf[160];
    int pad = 16;
    int cw;

    GetClientRect(hwnd, &rc);
    cw = rc.right - 2 * pad;
    FillRect(hdc, &rc, gBrushBg);
    SetBkMode(hdc, TRANSPARENT);

    /* Header */
    {
        RECT rt = { pad, 10, rc.right - pad, 34 };
        RECT rs = { pad, 34, rc.right - pad, 54 };
        SelectObject(hdc, gFontTitle);
        SetTextColor(hdc, CLR_TEXT);
        DrawTextW(hdc, L"Aurora Control \x2014 Apple Silicon", -1, &rt, DT_LEFT | DT_SINGLELINE);

        SelectObject(hdc, gFontBody);
        SetTextColor(hdc, CLR_MUTED);
        if (gSnap.BattPct >= 0 && gSnap.HasFan) {
            swprintf(buf, 160, L"Apple Silicon  |  Battery %d%% (%ls)  |  %.1f W  |  Fan %.0f RPM",
                     gSnap.BattPct, gSnap.OnAc ? L"AC" : L"Battery",
                     gSnap.SmcOk ? gSnap.PowerSysW : 0.0f, gSnap.FanRpm);
        } else if (gSnap.BattPct >= 0) {
            swprintf(buf, 160, L"Apple Silicon  |  Battery %d%% (%ls)  |  System %.1f W",
                     gSnap.BattPct, gSnap.OnAc ? L"AC" : L"Battery",
                     gSnap.SmcOk ? gSnap.PowerSysW : 0.0f);
        } else {
            wcscpy(buf, L"Apple Silicon  |  Native Hardware Control & Telemetry");
        }
        DrawTextW(hdc, buf, -1, &rs, DT_LEFT | DT_SINGLELINE);
    }

    /* Card 1: Keyboard Backlight (y = 62, h = 124) */
    DrawCard(hdc, pad, 62, cw, 124, L"KEYBOARD BACKLIGHT (FPWM0)");
    {
        RECT rv = { pad + 16, 90, pad + cw - 16, 112 };
        SelectObject(hdc, gFontBody);
        if (gSnap.KblOk) {
            UINT32 pct = (gSnap.KblVal * 100u + (gSnap.KblMax / 2u)) / gSnap.KblMax;
            swprintf(buf, 160, L"Brightness: %u%%  (%u / %u)  \x2014  also synced with Fn+F5 / Fn+F6",
                     pct, gSnap.KblVal, gSnap.KblMax);
            SetTextColor(hdc, CLR_TEXT);
        } else {
            wcscpy(buf, L"AppleKbdBacklight driver not detected");
            SetTextColor(hdc, CLR_WARN);
        }
        DrawTextW(hdc, buf, -1, &rv, DT_LEFT | DT_SINGLELINE);
    }

    /* Card 2: Thermals & Power (y = 196, h = 172) */
    DrawCard(hdc, pad, 196, cw, 172,
             gSnap.HasFan ? L"SMC THERMALS & POWER" : L"SMC THERMALS & POWER (FANLESS)");
    if (gSnap.SmcOk) {
        int colW = (cw - 48) / 2;
        int x1 = pad + 16;
        int x2 = x1 + colW + 16;
        int y = 228;
        float maxSkin = (gSnap.TSkinL > gSnap.TSkinR) ? gSnap.TSkinL : gSnap.TSkinR;

        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TDie);
        DrawMetricRow(hdc, x1, y, colW, L"SoC Die (TVD0)", buf, TempColor(gSnap.TDie, 78.0f, 86.0f, 93.0f));
        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TGpu);
        DrawMetricRow(hdc, x2, y, colW, L"GPU Core", buf, TempColor(gSnap.TGpu, 78.0f, 86.0f, 93.0f));
        y += 26;

        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TPcore);
        DrawMetricRow(hdc, x1, y, colW, L"CPU P-Core", buf, TempColor(gSnap.TPcore, 78.0f, 86.0f, 93.0f));
        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TEcore);
        DrawMetricRow(hdc, x2, y, colW, L"CPU E-Core", buf, TempColor(gSnap.TEcore, 78.0f, 86.0f, 93.0f));
        y += 26;

        swprintf(buf, 160, L"%.1f \x00B0C", maxSkin);
        DrawMetricRow(hdc, x1, y, colW, L"Chassis Skin", buf, TempColor(maxSkin, 42.0f, 46.0f, 50.0f));
        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TBatt);
        DrawMetricRow(hdc, x2, y, colW, L"Battery (TB0T)", buf, TempColor(gSnap.TBatt, 38.0f, 43.0f, 48.0f));
        y += 26;

        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TSsd);
        DrawMetricRow(hdc, x1, y, colW, L"NVMe SSD", buf, TempColor(gSnap.TSsd, 55.0f, 65.0f, 75.0f));
        swprintf(buf, 160, L"%.1f W", gSnap.PowerSysW);
        DrawMetricRow(hdc, x2, y, colW, L"System Power (PSTR)", buf, TempColor(gSnap.PowerSysW, 18.0f, 28.0f, 40.0f));
        y += 26;

        swprintf(buf, 160, L"%.1f \x00B0C", gSnap.TAgx);
        DrawMetricRow(hdc, x1, y, colW, L"AGX Fabric", buf, TempColor(gSnap.TAgx, 78.0f, 86.0f, 93.0f));
        swprintf(buf, 160, L"%.1f W", gSnap.PowerDcW);
        DrawMetricRow(hdc, x2, y, colW, L"DC Rail (PDTR)", buf, CLR_TEXT);
    } else {
        RECT rm = { pad + 16, 236, pad + cw - 16, 264 };
        SelectObject(hdc, gFontBody);
        SetTextColor(hdc, CLR_WARN);
        DrawTextW(hdc, L"AppleSmcGpio sensor interface unavailable", -1, &rm, DT_LEFT | DT_SINGLELINE);
    }

    /* Card 3: Fan Control & Battery Health on J804/J516c, or CPU DVFS PEP on J813 (y = 378, h = 136) */
    if (gSnap.HasFan || !gSnap.CpuOk) {
        DrawCard(hdc, pad, 378, cw, 136, L"COOLING FAN & BATTERY HEALTH (SMC)");
        {
            RECT r1 = { pad + 16, 408, pad + cw - 16, 430 };
            RECT r2 = { pad + 16, 472, pad + 320, 500 };
            SelectObject(hdc, gFontBody);
            if (gSnap.HasFan) {
                const wchar_t *modeStr = (gSnap.FanMode == 1u) ? L"Manual/Curve" : L"SMC Auto";
                if (gSnap.FanCount >= 2u) {
                    swprintf(buf, 160, L"Fans: %.0f / %.0f RPM  (Target: %.0f / %.0f  |  %ls)",
                             gSnap.FanRpm, gSnap.Fan1Rpm,
                             gSnap.FanTarget, gSnap.Fan1Target,
                             modeStr);
                } else {
                    swprintf(buf, 160, L"Fan: %.0f RPM  (Target: %.0f RPM  |  Mode: %ls  |  Range %.0f-%.0f)",
                             gSnap.FanRpm, gSnap.FanTarget,
                             modeStr,
                             gSnap.FanMin, gSnap.FanMax);
                }
                SetTextColor(hdc, CLR_TEXT);
            } else {
                wcscpy(buf, L"Fan: Hardware fan not present (fanless system)");
                SetTextColor(hdc, CLR_MUTED);
            }
            DrawTextW(hdc, buf, -1, &r1, DT_LEFT | DT_SINGLELINE);

            if (gSnap.ChargeLimOk) {
                swprintf(buf, 160, L"Battery Charge Limit: %ls",
                         gSnap.ChargeLim80 ? L"80% (Longevity)" : L"100% (Full Charge)");
                SetTextColor(hdc, gSnap.ChargeLim80 ? CLR_OK : CLR_TEXT);
            } else {
                wcscpy(buf, L"Battery Charge Limit (CHWA): Active");
                SetTextColor(hdc, CLR_MUTED);
            }
            DrawTextW(hdc, buf, -1, &r2, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        }
    } else {
        DrawCard(hdc, pad, 378, cw, 136, L"CPU DVFS & THERMAL PROTECTION (PEP)");
        {
            static const wchar_t *kLevels[4] = {
                L"NORMAL (Full Boost)",
                L"WARM (Stage 1 Cap)",
                L"HOT (Stage 2 Cap)",
                L"CRITICAL (Stage 3 Cap)"
            };
            static const COLORREF kLevelClr[4] = { CLR_OK, CLR_WARN, CLR_HOT, CLR_CRIT };
            ULONG lvl = (gSnap.Cpu.ThermalLevel < 4u) ? gSnap.Cpu.ThermalLevel : 3u;
            int x = pad + 16;
            int w = cw - 32;
            wchar_t lbl[96];

            swprintf(lbl, 96, L"E-Cluster (%lu cores, max %lu MHz)",
                     gSnap.Cpu.Domain[0].Members, gSnap.Cpu.Domain[0].MaxMhz);
            swprintf(buf, 160, L"%lu MHz  (E%lu / cap E%lu)",
                     gSnap.Cpu.Domain[0].CurrentMhz,
                     gSnap.Cpu.Domain[0].CurrentState,
                     gSnap.Cpu.Domain[0].ThermalMaxState);
            DrawMetricRow(hdc, x, 412, w, lbl, buf, CLR_TEXT);

            if (gSnap.Cpu.Domains >= 3u) {
                ULONG pMhz = gSnap.Cpu.Domain[1].CurrentMhz;
                if (gSnap.Cpu.Domain[2].CurrentMhz > pMhz)
                    pMhz = gSnap.Cpu.Domain[2].CurrentMhz;
                swprintf(lbl, 96, L"P-Clusters (%lu+%lu cores, max %lu MHz)",
                         gSnap.Cpu.Domain[1].Members, gSnap.Cpu.Domain[2].Members,
                         gSnap.Cpu.Domain[1].MaxMhz);
                swprintf(buf, 160, L"%lu MHz  (P%lu/%lu / cap P%lu)",
                         pMhz,
                         gSnap.Cpu.Domain[1].CurrentState,
                         gSnap.Cpu.Domain[2].CurrentState,
                         gSnap.Cpu.Domain[1].ThermalMaxState);
            } else {
                swprintf(lbl, 96, L"P-Cluster (%lu cores, max %lu MHz)",
                         gSnap.Cpu.Domain[1].Members, gSnap.Cpu.Domain[1].MaxMhz);
                swprintf(buf, 160, L"%lu MHz  (P%lu / cap P%lu)",
                         gSnap.Cpu.Domain[1].CurrentMhz,
                         gSnap.Cpu.Domain[1].CurrentState,
                         gSnap.Cpu.Domain[1].ThermalMaxState);
            }
            DrawMetricRow(hdc, x, 442, w, lbl, buf, CLR_TEXT);

            swprintf(buf, 160, L"%ls  (SMC polls: %lu)",
                     kLevels[lvl], gSnap.Cpu.SmcPolls);
            DrawMetricRow(hdc, x, 472, w, L"Thermal Governor", buf, kLevelClr[lvl]);
        }
    }

    /* Card 4: Force Touch Trackpad & Haptics (y = 524, h = 216) */
    DrawCard(hdc, pad, 524, cw, 216, L"FORCE TOUCH TRACKPAD & HAPTICS (APPLE MTP)");
    {
        RECT rTop = { pad + 16, 554, pad + cw - 16, 574 };
        RECT rTel1 = { pad + 16, 688, pad + cw - 16, 708 };
        RECT rTel2 = { pad + 16, 708, pad + cw - 16, 728 };
        SelectObject(hdc, gFontBody);
        if (gSnap.MtpOk) {
            const wchar_t *lvlName = L"Medium";
            if (gSnap.Mtp.ClickLevel == 1u) lvlName = L"Light";
            else if (gSnap.Mtp.ClickLevel == 3u) lvlName = L"Firm";
            swprintf(buf, 160,
                     L"Click Intensity: %u%%%ls  |  Weight: %ls  |  Synced with Windows Settings",
                     gSnap.Mtp.HapticEnabled ? gSnap.Mtp.HapticIntensity : 0u,
                     gSnap.Mtp.HapticEnabled ? L"" : L" (Off)",
                     lvlName);
            SetTextColor(hdc, CLR_TEXT);
            DrawTextW(hdc, buf, -1, &rTop, DT_LEFT | DT_SINGLELINE);

            if (gSnap.Mtp.HostHapticActive) {
                swprintf(buf, 160,
                         L"Taptic Engine: Host Force Touch (0x22=0x%02X, 0x23=0x%02X)  |  %.0f x %.0f mm",
                         gSnap.Mtp.FactoryPressStrength,
                         gSnap.Mtp.FactoryReleaseStrength,
                         (double)gSnap.Mtp.SensorWidthHundredthsMm / 100.0,
                         (double)gSnap.Mtp.SensorHeightHundredthsMm / 100.0);
                SetTextColor(hdc, CLR_OK);
            } else if (gSnap.Mtp.ActuatorReady) {
                swprintf(buf, 160,
                         L"Taptic Engine: Firmware Click Fallback  |  %.0f x %.0f mm",
                         (double)gSnap.Mtp.SensorWidthHundredthsMm / 100.0,
                         (double)gSnap.Mtp.SensorHeightHundredthsMm / 100.0);
                SetTextColor(hdc, CLR_WARN);
            } else {
                wcscpy(buf, L"Taptic Engine: Initializing actuator...");
                SetTextColor(hdc, CLR_MUTED);
            }
            DrawTextW(hdc, buf, -1, &rTel1, DT_LEFT | DT_SINGLELINE);

            swprintf(buf, 160,
                     L"Haptic Clicks: %u  |  Force Clicks: %u  |  Palms Rejected: %u",
                     gSnap.Mtp.HapticClicksPlayed,
                     gSnap.Mtp.DeepClicksPlayed,
                     gSnap.Mtp.PalmRejectionsTotal);
            SetTextColor(hdc, CLR_MUTED);
            DrawTextW(hdc, buf, -1, &rTel2, DT_LEFT | DT_SINGLELINE);
        } else {
            wcscpy(buf, L"AppleMtpHid Force Touch interface not detected (requires v0.2.9+)");
            SetTextColor(hdc, CLR_WARN);
            DrawTextW(hdc, buf, -1, &rTop, DT_LEFT | DT_SINGLELINE);
        }
    }
}

/* ---- Window procedure ---------------------------------------------------- */

static void
SetKblPercent(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    UINT32 maxv = gSnap.KblMax ? gSnap.KblMax : 255u;
    UINT32 raw = (UINT32)((pct * (int)maxv + 50) / 100);
    (void)KblSet(raw);
    if (gSlider != NULL) {
        gUpdatingSlider = TRUE;
        SendMessageW(gSlider, TBM_SETPOS, TRUE, pct);
        gUpdatingSlider = FALSE;
    }
    InvalidateRect(gHwnd, NULL, FALSE);
}

static void
ApplyMtpUpdate(const APPLE_MTP_SETTINGS *Next)
{
    if (MtpSetSettings(Next))
        SyncMtpControls();
    InvalidateRect(gHwnd, NULL, FALSE);
}

static void
SetMtpIntensity(int pct, BOOL preview)
{
    APPLE_MTP_SETTINGS next;

    if (!gSnap.MtpOk)
        return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    next = gSnap.Mtp;
    next.HapticEnabled = (pct > 0) ? 1u : 0u;
    next.HapticIntensity = (UINT32)pct;
    next.Flags = preview ? APPLE_MTP_SET_FLAG_PREVIEW_CLICK : 0u;
    ApplyMtpUpdate(&next);
}

static LRESULT CALLBACK
WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE: {
        int pad = 16;
        int cw = 548;
        int btnW = 96;
        int gap = 9;
        int bx = pad + 16;
        static const wchar_t *kLabels[5] = { L"Off", L"25%", L"50%", L"75%", L"100%" };
        int i;

        gSlider = CreateWindowExW(
            0, TRACKBAR_CLASSW, L"",
            WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_AUTOTICKS,
            pad + 14, 114, cw - 28, 28,
            hwnd, (HMENU)(INT_PTR)ID_SLIDER_KBL, NULL, NULL);
        SendMessageW(gSlider, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        SendMessageW(gSlider, TBM_SETTICFREQ, 10, 0);

        for (i = 0; i < 5; i++) {
            HWND btn = CreateWindowExW(
                0, L"BUTTON", kLabels[i],
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                bx + i * (btnW + gap), 148, btnW, 28,
                hwnd, (HMENU)(INT_PTR)(ID_BTN_KBL_0 + i), NULL, NULL);
            SendMessageW(btn, WM_SETFONT, (WPARAM)gFontBody, TRUE);
        }

        /* Card 4: Force Touch Trackpad & Haptics controls */
        gMtpSlider = CreateWindowExW(
            0, TRACKBAR_CLASSW, L"",
            WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_AUTOTICKS,
            pad + 14, 578, cw - 134, 28,
            hwnd, (HMENU)(INT_PTR)ID_SLIDER_MTP, NULL, NULL);
        SendMessageW(gMtpSlider, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        SendMessageW(gMtpSlider, TBM_SETTICFREQ, 10, 0);

        gMtpBtns[0] = CreateWindowExW(
            0, L"BUTTON", L"Test Click",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            pad + cw - 110, 578, 94, 28,
            hwnd, (HMENU)(INT_PTR)ID_BTN_MTP_TEST, NULL, NULL);
        gMtpBtns[1] = CreateWindowExW(
            0, L"BUTTON", L"Light",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx, 614, 72, 28,
            hwnd, (HMENU)(INT_PTR)ID_BTN_MTP_LIGHT, NULL, NULL);
        gMtpBtns[2] = CreateWindowExW(
            0, L"BUTTON", L"Medium",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx + 80, 614, 80, 28,
            hwnd, (HMENU)(INT_PTR)ID_BTN_MTP_MED, NULL, NULL);
        gMtpBtns[3] = CreateWindowExW(
            0, L"BUTTON", L"Firm",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx + 168, 614, 72, 28,
            hwnd, (HMENU)(INT_PTR)ID_BTN_MTP_FIRM, NULL, NULL);
        gMtpBtns[4] = CreateWindowExW(
            0, L"BUTTON", L"Quiet: Off",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx + 248, 614, 122, 28,
            hwnd, (HMENU)(INT_PTR)ID_BTN_MTP_QUIET, NULL, NULL);
        gMtpBtns[5] = CreateWindowExW(
            0, L"BUTTON", L"Force Click: On",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx + 378, 614, 138, 28,
            hwnd, (HMENU)(INT_PTR)ID_BTN_MTP_FORCE, NULL, NULL);

        gMtpBtns[6] = CreateWindowExW(
            0, L"BUTTON", L"Tap: On",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx, 650, 110, 28,
            hwnd, (HMENU)(INT_PTR)ID_BTN_MTP_TAP, NULL, NULL);
        gMtpBtns[7] = CreateWindowExW(
            0, L"BUTTON", L"Palm: On",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx + 118, 650, 114, 28,
            hwnd, (HMENU)(INT_PTR)ID_BTN_MTP_PALM, NULL, NULL);
        gMtpBtns[8] = CreateWindowExW(
            0, L"BUTTON", L"DWT: 300ms",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx + 240, 650, 132, 28,
            hwnd, (HMENU)(INT_PTR)ID_BTN_MTP_DWT, NULL, NULL);
        gMtpBtns[9] = CreateWindowExW(
            0, L"BUTTON", L"Fn: Media",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx + 380, 650, 136, 28,
            hwnd, (HMENU)(INT_PTR)ID_BTN_MTP_FN, NULL, NULL);

        for (i = 0; i < 10; i++) {
            if (gMtpBtns[i] != NULL)
                SendMessageW(gMtpBtns[i], WM_SETFONT, (WPARAM)gFontBody, TRUE);
        }

        ZeroMemory(&gNid, sizeof(gNid));
        gNid.cbSize = sizeof(gNid);
        gNid.hWnd = hwnd;
        gNid.uID = 1;
        gNid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        gNid.uCallbackMessage = WM_TRAYICON;
        gNid.hIcon = LoadIconW(NULL, IDI_APPLICATION);
        wcscpy(gNid.szTip, L"Aurora Control (Apple Silicon)");
        gTrayAdded = Shell_NotifyIconW(NIM_ADD, &gNid);

        PollTelemetry();

        if (gSnap.HasFan || !gSnap.CpuOk) {
            static const wchar_t *kFanLabels[5] = {
                L"Auto", L"2500", L"4000", L"6000", L"Max"
            };
            for (i = 0; i < 5; i++) {
                HWND btn = CreateWindowExW(
                    0, L"BUTTON", kFanLabels[i],
                    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                    bx + i * (btnW + gap), 434, btnW, 28,
                    hwnd, (HMENU)(INT_PTR)(ID_BTN_FAN_AUTO + i), NULL, NULL);
                SendMessageW(btn, WM_SETFONT, (WPARAM)gFontBody, TRUE);
                if (!gSnap.HasFan) EnableWindow(btn, FALSE);
            }
            {
                HWND b80 = CreateWindowExW(
                    0, L"BUTTON", L"80% Limit",
                    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                    pad + cw - 208, 472, 92, 28,
                    hwnd, (HMENU)(INT_PTR)ID_BTN_CHG_80, NULL, NULL);
                HWND b100 = CreateWindowExW(
                    0, L"BUTTON", L"100% Full",
                    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                    pad + cw - 108, 472, 92, 28,
                    hwnd, (HMENU)(INT_PTR)ID_BTN_CHG_100, NULL, NULL);
                SendMessageW(b80, WM_SETFONT, (WPARAM)gFontBody, TRUE);
                SendMessageW(b100, WM_SETFONT, (WPARAM)gFontBody, TRUE);
            }
        }

        SetTimer(hwnd, ID_TIMER_POLL, 1000, NULL);
        return 0;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wParam;
        SetBkColor(hdc, CLR_CARD);
        SetTextColor(hdc, CLR_TEXT);
        return (LRESULT)gBrushCard;
    }

    case WM_HSCROLL:
        if ((HWND)lParam == gSlider && !gUpdatingSlider) {
            int pct = (int)SendMessageW(gSlider, TBM_GETPOS, 0, 0);
            SetKblPercent(pct);
        } else if ((HWND)lParam == gMtpSlider && !gUpdatingMtpSlider) {
            int pct = (int)SendMessageW(gMtpSlider, TBM_GETPOS, 0, 0);
            UINT code = LOWORD(wParam);
            BOOL preview = (code != TB_THUMBTRACK);
            SetMtpIntensity(pct, preview);
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case ID_BTN_KBL_0:   SetKblPercent(0);   return 0;
        case ID_BTN_KBL_25:  SetKblPercent(25);  return 0;
        case ID_BTN_KBL_50:  SetKblPercent(50);  return 0;
        case ID_BTN_KBL_75:  SetKblPercent(75);  return 0;
        case ID_BTN_KBL_100: SetKblPercent(100); return 0;
        case ID_BTN_MTP_TEST:
            (void)MtpTestHaptic(APPLE_MTP_TEST_HAPTIC_PRESS, 0xFFFFFFFFu);
            PollTelemetry();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        case ID_BTN_MTP_LIGHT:
        case ID_BTN_MTP_MED:
        case ID_BTN_MTP_FIRM:
            if (gSnap.MtpOk) {
                APPLE_MTP_SETTINGS next = gSnap.Mtp;
                next.ClickLevel = (LOWORD(wParam) == ID_BTN_MTP_LIGHT) ? 1u
                    : ((LOWORD(wParam) == ID_BTN_MTP_FIRM) ? 3u : 2u);
                next.Flags = APPLE_MTP_SET_FLAG_PREVIEW_CLICK;
                ApplyMtpUpdate(&next);
            }
            return 0;
        case ID_BTN_MTP_QUIET:
            if (gSnap.MtpOk) {
                APPLE_MTP_SETTINGS next = gSnap.Mtp;
                next.SilentClick = next.SilentClick ? 0u : 1u;
                next.Flags = APPLE_MTP_SET_FLAG_PREVIEW_CLICK;
                ApplyMtpUpdate(&next);
            }
            return 0;
        case ID_BTN_MTP_FORCE:
            if (gSnap.MtpOk) {
                APPLE_MTP_SETTINGS next = gSnap.Mtp;
                next.ForceClickEnabled = next.ForceClickEnabled ? 0u : 1u;
                next.Flags = 0u;
                ApplyMtpUpdate(&next);
            }
            return 0;
        case ID_BTN_MTP_TAP:
            if (gSnap.MtpOk) {
                APPLE_MTP_SETTINGS next = gSnap.Mtp;
                next.TapToClick = next.TapToClick ? 0u : 1u;
                next.Flags = 0u;
                ApplyMtpUpdate(&next);
            }
            return 0;
        case ID_BTN_MTP_PALM:
            if (gSnap.MtpOk) {
                APPLE_MTP_SETTINGS next = gSnap.Mtp;
                next.PalmRejectionEnabled = next.PalmRejectionEnabled ? 0u : 1u;
                next.Flags = 0u;
                ApplyMtpUpdate(&next);
            }
            return 0;
        case ID_BTN_MTP_DWT:
            if (gSnap.MtpOk) {
                APPLE_MTP_SETTINGS next = gSnap.Mtp;
                if (next.PalmTypingDelayMs == 0u) next.PalmTypingDelayMs = 200u;
                else if (next.PalmTypingDelayMs <= 200u) next.PalmTypingDelayMs = 300u;
                else if (next.PalmTypingDelayMs <= 300u) next.PalmTypingDelayMs = 500u;
                else next.PalmTypingDelayMs = 0u;
                next.Flags = 0u;
                ApplyMtpUpdate(&next);
            }
            return 0;
        case ID_BTN_MTP_FN:
            if (gSnap.MtpOk) {
                APPLE_MTP_SETTINGS next = gSnap.Mtp;
                next.FnMode = (next.FnMode == 1u) ? 2u : 1u;
                next.Flags = 0u;
                ApplyMtpUpdate(&next);
            }
            return 0;
        case ID_BTN_FAN_AUTO: {
            UINT32 n = gSnap.FanCount >= 1u ? gSnap.FanCount : 1u;
            for (UINT32 fi = 0u; fi < n; fi++)
                (void)SmcSetFanAuto(fi);
            PollTelemetry();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        case ID_BTN_FAN_2500: {
            UINT32 n = gSnap.FanCount >= 1u ? gSnap.FanCount : 1u;
            for (UINT32 fi = 0u; fi < n; fi++)
                (void)SmcSetFanTarget(fi, 2500.0f);
            PollTelemetry();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        case ID_BTN_FAN_4000: {
            UINT32 n = gSnap.FanCount >= 1u ? gSnap.FanCount : 1u;
            for (UINT32 fi = 0u; fi < n; fi++)
                (void)SmcSetFanTarget(fi, 4000.0f);
            PollTelemetry();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        case ID_BTN_FAN_6000: {
            UINT32 n = gSnap.FanCount >= 1u ? gSnap.FanCount : 1u;
            for (UINT32 fi = 0u; fi < n; fi++)
                (void)SmcSetFanTarget(fi, 6000.0f);
            PollTelemetry();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        case ID_BTN_FAN_MAX: {
            UINT32 n = gSnap.FanCount >= 1u ? gSnap.FanCount : 1u;
            (void)SmcSetFanTarget(0u, gSnap.FanMax > 2000.0f ? gSnap.FanMax : 8250.0f);
            if (n >= 2u)
                (void)SmcSetFanTarget(1u, gSnap.Fan1Max > 2000.0f ? gSnap.Fan1Max : 8250.0f);
            PollTelemetry();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        case ID_BTN_CHG_80:
            (void)SmcSetChargeLimit(80u);
            PollTelemetry();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        case ID_BTN_CHG_100:
            (void)SmcSetChargeLimit(100u);
            PollTelemetry();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        case ID_TRAY_SHOW:
            ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
            return 0;
        case ID_TRAY_EXIT:
            DestroyWindow(hwnd);
            return 0;
        }
        break;

    case WM_TRAYICON:
        if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
            ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
        } else if (lParam == WM_RBUTTONUP) {
            POINT pt;
            HMENU menu = CreatePopupMenu();
            GetCursorPos(&pt);
            AppendMenuW(menu, MF_STRING, ID_TRAY_SHOW, L"Open Aurora Control");
            AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
            AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"Exit");
            SetForegroundWindow(hwnd);
            TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
            DestroyMenu(menu);
        }
        return 0;

    case WM_TIMER:
        if (wParam == ID_TIMER_POLL) {
            PollTelemetry();
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        HDC memDc = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
        HGDIOBJ oldBmp = SelectObject(memDc, bmp);
        PaintWindow(hwnd, memDc);
        BitBlt(hdc, 0, 0, rc.right, rc.bottom, memDc, 0, 0, SRCCOPY);
        SelectObject(memDc, oldBmp);
        DeleteObject(bmp);
        DeleteDC(memDc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_DESTROY:
        KillTimer(hwnd, ID_TIMER_POLL);
        if (gTrayAdded)
            Shell_NotifyIconW(NIM_DELETE, &gNid);
        if (gKblHandle != INVALID_HANDLE_VALUE) CloseHandle(gKblHandle);
        if (gSmcHandle != INVALID_HANDLE_VALUE) CloseHandle(gSmcHandle);
        if (gCpuHandle != INVALID_HANDLE_VALUE) CloseHandle(gCpuHandle);
        MtpClose();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI
wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR cmdLine, int nCmdShow)
{
    WNDCLASSEXW wc;
    RECT wr = { 0, 0, 580, 756 };
    BOOL darkMode = TRUE;
    BOOL startMinimized = FALSE;
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_BAR_CLASSES };
    MSG msg;

    (void)hPrev;
    if (cmdLine != NULL && (wcsstr(cmdLine, L"--tray") != NULL || wcsstr(cmdLine, L"--minimized") != NULL))
        startMinimized = TRUE;

    /* Single-instance check */
    {
        HANDLE mtx = CreateMutexW(NULL, TRUE, L"Local\\AuroraControlMutex");
        if (mtx != NULL && GetLastError() == ERROR_ALREADY_EXISTS) {
            HWND existing = FindWindowW(L"AuroraControlClass", NULL);
            if (existing != NULL) {
                ShowWindow(existing, SW_RESTORE);
                SetForegroundWindow(existing);
            }
            CloseHandle(mtx);
            return 0;
        }
    }

    InitCommonControlsEx(&icc);

    gBrushBg = CreateSolidBrush(CLR_BG);
    gBrushCard = CreateSolidBrush(CLR_CARD);
    gFontTitle = CreateFontW(22, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    gFontSection = CreateFontW(13, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    gFontBody = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    gFontBig = CreateFontW(20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    gFontMono = CreateFontW(15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Cascadia Mono");

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = gBrushBg;
    wc.lpszClassName = L"AuroraControlClass";
    RegisterClassExW(&wc);

    AdjustWindowRectEx(&wr, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                       FALSE, 0);
    gHwnd = CreateWindowExW(
        0, wc.lpszClassName, L"Aurora Control",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT,
        wr.right - wr.left, wr.bottom - wr.top,
        NULL, NULL, hInst, NULL);
    if (gHwnd == NULL)
        return 1;

    /* Windows 11 dark title bar (DWMWA_USE_IMMERSIVE_DARK_MODE = 20) */
    (void)DwmSetWindowAttribute(gHwnd, 20, &darkMode, sizeof(darkMode));

    ShowWindow(gHwnd, startMinimized ? SW_HIDE : nCmdShow);
    UpdateWindow(gHwnd);

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    DeleteObject(gBrushBg);
    DeleteObject(gBrushCard);
    DeleteObject(gFontTitle);
    DeleteObject(gFontSection);
    DeleteObject(gFontBody);
    DeleteObject(gFontBig);
    DeleteObject(gFontMono);
    return (int)msg.wParam;
}
