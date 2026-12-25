/* SPDX-License-Identifier: MIT */
/*
 * install-usb4net.exe - Creates ROOT\AURORA_USB4NET root-enumerated Net device
 * and binds AppleUsb4Net.inf via SetupAPI + newdev (zero CRT dependencies).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <stdarg.h>
#include <stdint.h>

extern int __cdecl _vsnprintf(char *buf, size_t count, const char *fmt, va_list ap);
extern BOOL WINAPI UpdateDriverForPlugAndPlayDevicesA(
    HWND hwndParent, LPCSTR HardwareId, LPCSTR FullInfPath, DWORD InstallFlags, PBOOL bRebootRequired);

static const GUID GUID_DEVCLASS_NET = {
    0x4d36e972u, 0xe325u, 0x11ceu, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 }
};

static void print_fmt(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) n = (int)(sizeof(buf) - 1);
    buf[n] = '\0';
    DWORD w = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, (DWORD)n, &w, NULL);
}

static size_t str_len(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static int run_install(const char *infPath)
{
    static const char hwId[] = "ROOT\\AURORA_USB4NET\0";
    BOOL reboot = FALSE;

    /* First check if device already exists; if so, just update driver */
    if (UpdateDriverForPlugAndPlayDevicesA(NULL, hwId, infPath, 0x1 /* INSTALLFLAG_FORCE */, &reboot)) {
        print_fmt("Updated existing ROOT\\AURORA_USB4NET driver OK (reboot=%d)\n", (int)reboot);
        return 0;
    }

    HDEVINFO devInfo = SetupDiCreateDeviceInfoList(&GUID_DEVCLASS_NET, NULL);
    if (devInfo == INVALID_HANDLE_VALUE) {
        print_fmt("SetupDiCreateDeviceInfoList failed: err=%lu\n", GetLastError());
        return 1;
    }

    SP_DEVINFO_DATA devData;
    for (size_t i = 0; i < sizeof(devData); i++) ((volatile uint8_t *)&devData)[i] = 0;
    devData.cbSize = sizeof(devData);

    if (!SetupDiCreateDeviceInfoA(devInfo, "Net", &GUID_DEVCLASS_NET,
                                  "Apple Silicon USB4 / Thunderbolt Networking Adapter",
                                  NULL, DICD_GENERATE_ID, &devData)) {
        print_fmt("SetupDiCreateDeviceInfoA failed: err=%lu\n", GetLastError());
        SetupDiDestroyDeviceInfoList(devInfo);
        return 1;
    }

    if (!SetupDiSetDeviceRegistryPropertyA(devInfo, &devData, SPDRP_HARDWAREID,
                                           (const BYTE *)hwId, (DWORD)sizeof(hwId))) {
        print_fmt("SetupDiSetDeviceRegistryPropertyA failed: err=%lu\n", GetLastError());
        SetupDiDestroyDeviceInfoList(devInfo);
        return 1;
    }

    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devInfo, &devData)) {
        print_fmt("SetupDiCallClassInstaller(DIF_REGISTERDEVICE) failed: err=%lu\n", GetLastError());
        SetupDiDestroyDeviceInfoList(devInfo);
        return 1;
    }

    SetupDiDestroyDeviceInfoList(devInfo);

    if (!UpdateDriverForPlugAndPlayDevicesA(NULL, hwId, infPath, 0x1 /* INSTALLFLAG_FORCE */, &reboot)) {
        print_fmt("UpdateDriverForPlugAndPlayDevicesA failed: err=%lu (inf=%s)\n", GetLastError(), infPath);
        return 1;
    }

    print_fmt("Installed ROOT\\AURORA_USB4NET successfully! (reboot=%d)\n", (int)reboot);
    return 0;
}

void mainCRTStartup(void)
{
    char cmdBuf[1024];
    char *argv[8];
    int argc = 0;
    const char *src = GetCommandLineA();
    size_t i = 0;
    while (src && src[i] && i < sizeof(cmdBuf) - 1) {
        cmdBuf[i] = src[i];
        i++;
    }
    cmdBuf[i] = '\0';

    char *p = cmdBuf;
    while (*p && argc < 8) {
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

    if (argc < 2 || str_len(argv[1]) == 0) {
        print_fmt("Usage: install-usb4net <full-path-to-AppleUsb4Net.inf>\n");
        ExitProcess(2);
    }
    ExitProcess((UINT)run_install(argv[1]));
}
