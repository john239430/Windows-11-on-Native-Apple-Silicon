/* SPDX-License-Identifier: MIT */
/*
 * dispext_ctl.c -- Diagnostic & root-device helper CLI for AppleDisplayExt & AppleTypeC.
 *
 * Usage:
 *   dispext_ctl.exe status              -- print AppleDisplayExt status & modes
 *   dispext_ctl.exe pattern [0..7]      -- render & swap SMPTE test pattern
 *   dispext_ctl.exe reconnect           -- trigger dcpext1 re-probe
 *   dispext_ctl.exe typec               -- print AppleTypeC port 1 DP state
 *   dispext_ctl.exe install-root <hwid> <inf_path> -- create root device & install INF
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <stdarg.h>
#include "AppleDisplayExtIoctl.h"
#include "../AppleTypeC/AppleTypeCIoctl.h"

int __cdecl printf(const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = wvsprintfA(buf, fmt, ap);
    va_end(ap);
    if (n > 0) {
        DWORD w = 0;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, (DWORD)n, &w, NULL);
    }
    return n;
}
#pragma function(memset)
void * __cdecl memset(void *dst, int val, size_t len)
{
    unsigned char *p = (unsigned char *)dst;
    while (len--) *p++ = (unsigned char)val;
    return dst;
}

static const char *StateName(uint32_t s)
{
    switch (s) {
    case APPLE_DISPEXT_STATE_INIT:       return "INIT";
    case APPLE_DISPEXT_STATE_RTKIT_UP:   return "RTKIT_UP";
    case APPLE_DISPEXT_STATE_DPTX_READY: return "DPTX_READY";
    case APPLE_DISPEXT_STATE_HPD_HIGH:   return "HPD_HIGH";
    case APPLE_DISPEXT_STATE_STREAMING:  return "STREAMING";
    case APPLE_DISPEXT_STATE_ERROR:      return "ERROR";
    default:                             return "UNKNOWN";
    }
}

static int DoStatus(void)
{
    HANDLE h = CreateFileA(APPLE_DISPEXT_WIN32_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("ERR: CreateFile(%s) failed: %lu\n", APPLE_DISPEXT_WIN32_DEVICE_NAME, GetLastError());
        return 1;
    }
    APPLE_DISPEXT_STATUS st;
    DWORD br = 0;
    memset(&st, 0, sizeof(st));
    if (!DeviceIoControl(h, IOCTL_APPLE_DISPEXT_GET_STATUS, NULL, 0, &st, sizeof(st), &br, NULL)) {
        printf("ERR: IOCTL_GET_STATUS failed: %lu\n", GetLastError());
        CloseHandle(h);
        return 1;
    }
    CloseHandle(h);

    printf("AppleDisplayExt v%u | State=%u (%s) | LastStep=%u | LastError=%d (0x%08X)\n",
           st.Version, st.State, StateName(st.State), st.LastStep, st.LastError, (uint32_t)st.LastError);
    printf("  Port=%u DpConn=%u Hpd=%u PowerOn=%u Link=%uMbps x%uLanes\n",
           st.PortIndex, st.DpConnected, st.Hpd, st.PowerOn, st.LinkRateMbps, st.ActiveLanes);
    printf("  Active=%ux%u@%uHz (stride=%u) SwapCount=%u DptxApCalls=%u\n",
           st.ActiveWidth, st.ActiveHeight, st.ActiveFps, st.ActiveStride, st.SwapCount, st.DptxApCallCount);
    printf("  RtkitEPs=0x%08X%08X FbIova[0]=0x%08X%08X FbIova[1]=0x%08X%08X\n",
           (uint32_t)(st.RtkitEndpointsMask >> 32), (uint32_t)st.RtkitEndpointsMask,
           (uint32_t)(st.FbIova[0] >> 32), (uint32_t)st.FbIova[0],
           (uint32_t)(st.FbIova[1] >> 32), (uint32_t)st.FbIova[1]);
    printf("  TimingModes=%u ColorModes=%u\n", st.TimingModeCount, st.ColorModeCount);
    for (uint32_t i = 0; i < st.TimingModeCount && i < APPLE_DISPEXT_MAX_MODES; i++) {
        printf("    [%2u] valid=%u %ux%u @ %u.%02u Hz\n",
               i, st.Modes[i].Valid, st.Modes[i].Width, st.Modes[i].Height,
               st.Modes[i].FpsInt, (st.Modes[i].FpsFrac * 100u) / 65536u);
    }
    return 0;
}

static int DoPattern(uint32_t variant)
{
    HANDLE h = CreateFileA(APPLE_DISPEXT_WIN32_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("ERR: CreateFile failed: %lu\n", GetLastError());
        return 1;
    }
    DWORD br = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_APPLE_DISPEXT_TEST_PATTERN, &variant, sizeof(variant), NULL, 0, &br, NULL);
    DWORD err = GetLastError();
    CloseHandle(h);
    if (!ok) {
        printf("ERR: IOCTL_TEST_PATTERN failed: %lu\n", err);
        return 1;
    }
    printf("OK: swapped test pattern variant %u\n", variant);
    return 0;
}

static int DoReconnect(void)
{
    HANDLE h = CreateFileA(APPLE_DISPEXT_WIN32_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("ERR: CreateFile failed: %lu\n", GetLastError());
        return 1;
    }
    DWORD br = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_APPLE_DISPEXT_RECONNECT, NULL, 0, NULL, 0, &br, NULL);
    CloseHandle(h);
    printf("%s: IOCTL_RECONNECT\n", ok ? "OK" : "ERR");
    return ok ? 0 : 1;
}

static int DoColors(void)
{
    HANDLE h = CreateFileA(APPLE_DISPEXT_WIN32_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("ERR: CreateFile failed: %lu\n", GetLastError());
        return 1;
    }
    APPLE_DISPEXT_COLOR_INFO info;
    DWORD br = 0;
    memset(&info, 0, sizeof(info));
    if (!DeviceIoControl(h, IOCTL_APPLE_DISPEXT_GET_COLOR_INFO, NULL, 0, &info, sizeof(info), &br, NULL)) {
        printf("ERR: IOCTL_GET_COLOR_INFO failed: %lu\n", GetLastError());
        CloseHandle(h);
        return 1;
    }
    CloseHandle(h);
    printf("ColorInfo: ActiveColorIdx=%u Count=%u LayerFmt=%u LayerCs=%u LayerEotf=%u UseSetSurf=%u\n",
           info.ActiveColorIdx, info.ColorModeCount, info.LayerFmt, info.LayerColorspace,
           info.LayerEotf, info.UseSetSurface);
    for (uint32_t i = 0; i < info.ColorModeCount && i < 16u; i++) {
        printf("  [%2u]%s valid=%u col=%u eotf=%u enc=%u bpp=%u pad=0x%08X\n",
               i, (i == info.ActiveColorIdx) ? "*" : " ",
               info.Modes[i].Valid, info.Modes[i].Colorimetry, info.Modes[i].Eotf,
               info.Modes[i].Encoding, info.Modes[i].Bpp, info.Modes[i].Pad);
    }
    return 0;
}

static int DoSetColor(uint32_t colorIdx, uint32_t fmt, uint32_t cs, uint32_t eotf, uint32_t useSurf)
{
    HANDLE h = CreateFileA(APPLE_DISPEXT_WIN32_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("ERR: CreateFile failed: %lu\n", GetLastError());
        return 1;
    }
    APPLE_DISPEXT_COLOR_CFG cfg;
    cfg.ColorIdx = colorIdx;
    cfg.LayerFmt = fmt;
    cfg.LayerColorspace = cs;
    cfg.LayerEotf = eotf;
    cfg.UseSetSurface = useSurf;
    DWORD br = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_APPLE_DISPEXT_SET_COLOR_CFG, &cfg, sizeof(cfg), NULL, 0, &br, NULL);
    DWORD err = GetLastError();
    CloseHandle(h);
    if (!ok) {
        printf("ERR: IOCTL_SET_COLOR_CFG failed: %lu\n", err);
        return 1;
    }
    printf("OK: setcolor idx=%u fmt=%u cs=%u eotf=%u useSurf=%u\n", colorIdx, fmt, cs, eotf, useSurf);
    return 0;
}

static int DoTypeC(void)
{
    HANDLE h = CreateFileA(APPLE_TYPEC_WIN32_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("ERR: CreateFile(%s) failed: %lu\n", APPLE_TYPEC_WIN32_DEVICE_NAME, GetLastError());
        return 1;
    }
    APPLE_TYPEC_STATUS_RESPONSE full;
    DWORD br = 0;
    memset(&full, 0, sizeof(full));
    if (DeviceIoControl(h, IOCTL_APPLE_TYPEC_GET_STATUS, NULL, 0, &full, sizeof(full), &br, NULL)) {
        printf("AppleTypeC v%u Chip=0x%X Board=0x%X GuestMask=0x%X Handoff=%u(%u) Polls=%u\n",
               full.Version, full.ChipId, full.BoardId, full.GuestPortMask,
               full.HandoffValid, full.HandoffSections, full.PollTicks);
        for (uint32_t i = 0; i < APPLE_TYPEC_MAX_PORTS; i++) {
            if (full.Ports[i].Present) {
                printf("  Port[%u]: Plug=%u Flip=%u Usb2=%u Usb3=%u Usb4=%u Dp=%u Mode=%u VID=%04X PID=%04X\n",
                       i, full.Ports[i].PlugPresent, full.Ports[i].Flipped,
                       full.Ports[i].Usb2Conn, full.Ports[i].Usb3Conn,
                       full.Ports[i].Usb4Conn, full.Ports[i].DpConn,
                       full.Ports[i].ActivePhyMode, full.Ports[i].PartnerVid, full.Ports[i].PartnerPid);
            }
        }
    }
    for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
        APPLE_TYPEC_DP_STATE_REQUEST req = { p };
        APPLE_TYPEC_DP_STATE_RESPONSE resp;
        memset(&resp, 0, sizeof(resp));
        if (DeviceIoControl(h, IOCTL_APPLE_TYPEC_DP_GET_STATE, &req, sizeof(req), &resp, sizeof(resp), &br, NULL)) {
            printf("  DP[%u]: DpConn=%u Flip=%u AuxOn=%u Pairs=0x%X MaxLanes=%u Rate=%uMbps Xbar=%u Up=%u Pclk=0x%08X AuxPwr=0x%08X AuxCtrl=0x%08X\n",
                   resp.PortIndex, resp.DpConn, resp.Flipped, resp.AuxOn, resp.ActivePairs,
                   resp.MaxLanes, resp.LinkRateMbps, resp.XbarState, resp.XbarLinkUp,
                   resp.RegPclkStatus, resp.RegAuxPwr, resp.RegAuxCtrl);
        }
    }
    CloseHandle(h);
    return 0;
}

static int DoInstallRoot(const char *hwidA, const char *infA)
{
    wchar_t hwidW[256] = { 0 };
    wchar_t infW[MAX_PATH] = { 0 };
    wchar_t className[64] = { 0 };
    GUID classGuid;
    HDEVINFO devInfo;
    SP_DEVINFO_DATA devData;
    BOOL reboot = FALSE;

    MultiByteToWideChar(CP_UTF8, 0, hwidA, -1, hwidW, 250);
    MultiByteToWideChar(CP_UTF8, 0, infA, -1, infW, MAX_PATH - 1);

    if (!SetupDiGetINFClassW(infW, &classGuid, className, 64, NULL)) {
        printf("ERR: SetupDiGetINFClassW(%s) failed: %lu\n", infA, GetLastError());
        return 1;
    }

    devInfo = SetupDiCreateDeviceInfoList(&classGuid, NULL);
    if (devInfo == INVALID_HANDLE_VALUE) {
        printf("ERR: SetupDiCreateDeviceInfoList failed: %lu\n", GetLastError());
        return 1;
    }

    memset(&devData, 0, sizeof(devData));
    devData.cbSize = sizeof(devData);
    if (!SetupDiCreateDeviceInfoW(devInfo, className, &classGuid, NULL, NULL, DICD_GENERATE_ID, &devData)) {
        printf("ERR: SetupDiCreateDeviceInfoW failed: %lu\n", GetLastError());
        SetupDiDestroyDeviceInfoList(devInfo);
        return 1;
    }

    /* Multi-SZ hardware ID (double null terminated) */
    size_t len = wcslen(hwidW);
    hwidW[len + 1] = L'\0';
    if (!SetupDiSetDeviceRegistryPropertyW(devInfo, &devData, SPDRP_HARDWAREID,
                                           (const BYTE *)hwidW, (DWORD)((len + 2) * sizeof(wchar_t)))) {
        printf("ERR: SetupDiSetDeviceRegistryPropertyW failed: %lu\n", GetLastError());
        SetupDiDestroyDeviceInfoList(devInfo);
        return 1;
    }

    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devInfo, &devData)) {
        printf("ERR: DIF_REGISTERDEVICE failed: %lu\n", GetLastError());
        SetupDiDestroyDeviceInfoList(devInfo);
        return 1;
    }

    SetupDiDestroyDeviceInfoList(devInfo);

    if (!UpdateDriverForPlugAndPlayDevicesW(NULL, hwidW, infW, INSTALLFLAG_FORCE, &reboot)) {
        printf("ERR: UpdateDriverForPlugAndPlayDevicesW failed: %lu\n", GetLastError());
        return 1;
    }

    printf("OK: Created root device %s and installed %s (reboot=%d)\n", hwidA, infA, (int)reboot);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        return DoStatus();
    }
    if (strcmp(argv[1], "pattern") == 0) {
        uint32_t v = (argc >= 3) ? (uint32_t)atoi(argv[2]) : 0u;
        return DoPattern(v);
    }
    if (strcmp(argv[1], "reconnect") == 0) {
        return DoReconnect();
    }
    if (strcmp(argv[1], "colors") == 0) {
        return DoColors();
    }
    if (strcmp(argv[1], "setcolor") == 0 && argc >= 6) {
        uint32_t idx = (strcmp(argv[2], "-") == 0) ? 0xFFFFFFFFu : (uint32_t)atoi(argv[2]);
        uint32_t fmt = (uint32_t)atoi(argv[3]);
        uint32_t cs  = (strcmp(argv[4], "-") == 0) ? 0xFFFFFFFFu : (uint32_t)atoi(argv[4]);
        uint32_t eotf = (uint32_t)atoi(argv[5]);
        uint32_t useSurf = (argc >= 7) ? (uint32_t)atoi(argv[6]) : 0u;
        return DoSetColor(idx, fmt, cs, eotf, useSurf);
    }
    if (strcmp(argv[1], "typec") == 0) {
        return DoTypeC();
    }
    if (strcmp(argv[1], "install-root") == 0 && argc >= 4) {
        return DoInstallRoot(argv[2], argv[3]);
    }
    printf("Usage: dispext_ctl.exe [status | pattern [0..7] | reconnect | typec | install-root <hwid> <inf>]\n");
    return 1;
}

void mainCRTStartup(void)
{
    char *cmd = GetCommandLineA();
    static char buf[2048];
    char *argv[16];
    int argc = 0;
    size_t n = 0;
    while (cmd[n] && n + 1 < sizeof(buf)) { buf[n] = cmd[n]; n++; }
    buf[n] = '\0';
    char *p = buf;
    while (*p && argc < 16) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (*p == '"') {
            p++;
            argv[argc++] = p;
            while (*p && *p != '"') p++;
            if (*p == '"') *p++ = '\0';
        } else {
            argv[argc++] = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            if (*p) *p++ = '\0';
        }
    }
    ExitProcess((UINT)main(argc, argv));
}
