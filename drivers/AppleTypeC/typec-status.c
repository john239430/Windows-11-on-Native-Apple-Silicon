/* SPDX-License-Identifier: MIT */
/*
 * typec-status.exe - User-mode diagnostic & mode-control utility for AppleTypeC.sys.
 * Self-contained ARM64 Windows console binary (kernel32.dll + ntdll.dll only, zero CRT).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h>
#include <stdint.h>

#include "AppleTypeCIoctl.h"

extern int __cdecl _vsnprintf(char *buf, size_t count, const char *fmt, va_list ap);

static void print_fmt(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) n = (int)(sizeof(buf) - 1);
    buf[n] = '\0';
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, (DWORD)n, &written, NULL);
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return *a == *b;
}

static size_t str_len(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static uint32_t parse_u32(const char *s)
{
    uint32_t base = 10;
    uint32_t v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s += 2;
    }
    while (*s) {
        uint32_t d;
        if (*s >= '0' && *s <= '9') d = (uint32_t)(*s - '0');
        else if (base == 16 && *s >= 'a' && *s <= 'f') d = (uint32_t)(*s - 'a' + 10);
        else if (base == 16 && *s >= 'A' && *s <= 'F') d = (uint32_t)(*s - 'A' + 10);
        else break;
        v = v * base + d;
        s++;
    }
    return v;
}

static void mem_zero(void *p, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    for (size_t i = 0; i < n; i++) b[i] = 0;
}

static const char *ModeName(uint32_t m)
{
    switch (m) {
    case APPLE_TYPEC_MODE_AUTO: return "AUTO";
    case APPLE_TYPEC_MODE_OFF:  return "OFF";
    case APPLE_TYPEC_MODE_USB2: return "USB2";
    case APPLE_TYPEC_MODE_USB3: return "USB3";
    case APPLE_TYPEC_MODE_USB4: return "USB4";
    case APPLE_TYPEC_MODE_DP:   return "DP";
    default: return "?";
    }
}

static const char *PipeName(uint32_t chipId, uint32_t p)
{
    int legacyMux = (chipId == 0x8122u ||
                     chipId == 0x6030u || chipId == 0x6031u || chipId == 0x6034u ||
                     chipId == 0x8132u || chipId == 0x6040u || chipId == 0x6041u);
    switch (p) {
    case APPLE_TYPEC_PIPE_DUMMY: return legacyMux ? "DUMMY(0x22)" : "DUMMY(0x42)";
    case APPLE_TYPEC_PIPE_USB3:  return legacyMux ? "USB3(0x08)"  : "USB3(0x10)";
    case APPLE_TYPEC_PIPE_USB4:  return legacyMux ? "USB4(0x11)"  : "USB4(0x21)";
    default: return "?";
    }
}

static void PrintStatus(HANDLE h)
{
    APPLE_TYPEC_STATUS_RESPONSE resp;
    DWORD returned = 0;
    mem_zero(&resp, sizeof(resp));
    if (!DeviceIoControl(h, IOCTL_APPLE_TYPEC_GET_STATUS, NULL, 0,
                         &resp, sizeof(resp), &returned, NULL)) {
        print_fmt("GET_STATUS failed: err=%lu\n", GetLastError());
        return;
    }
    print_fmt("AppleTypeC v%u chip=0x%x board=0x%x guest_mask=0x%x handoff=%u(%u secs) irqs=%u polls=%u\n",
              resp.Version, resp.ChipId, resp.BoardId, resp.GuestPortMask,
              resp.HandoffValid, resp.HandoffSections, resp.InterruptCount, resp.PollTicks);
    for (uint32_t i = 0; i < APPLE_TYPEC_MAX_PORTS; i++) {
        const APPLE_TYPEC_PORT_STATUS *p = &resp.Ports[i];
        if (!p->Present) {
            print_fmt("  Port %u: [not guest-owned / proxy-reserved]\n", i);
            continue;
        }
        char cc[5] = {
            (char)(p->ModeFourCc & 0xFF), (char)((p->ModeFourCc >> 8) & 0xFF),
            (char)((p->ModeFourCc >> 16) & 0xFF), (char)((p->ModeFourCc >> 24) & 0xFF), 0
        };
        uint32_t pdoMv = ((p->ActivePdo >> 10) & 0x3FFu) * 50u;
        uint32_t pdoMa = (p->ActivePdo & 0x3FFu) * 10u;
        print_fmt("  Port %u (HPM USID=0x%02x MODE='%s'%s):\n",
                  p->PortIndex, p->HpmUsid, cc, (p->Present == 2u) ? " PROXY-SHARED USB4-ONLY" : "");
        print_fmt("    Ace3: STATUS=0x%08x DATA_STATUS=0x%08x PWR=0x%04x PDO=0x%08x (%u mV / %u mA)\n",
                  p->AceStatus, p->AceDataStatus, p->AcePowerStatus, p->ActivePdo, pdoMv, pdoMa);
        print_fmt("    Link: plug=%u flip=%u role=%s/%s USB2=%u USB3=%u(gen2=%u) USB4=%u TBT=%u DP=%u cable_spd=%u partner=%04x:%04x\n",
                  p->PlugPresent, p->Flipped,
                  p->PowerRoleSource ? "SRC" : "SNK",
                  p->DataRoleHost ? "DFP" : "UFP",
                  p->Usb2Conn, p->Usb3Conn, p->Usb3Gen2, p->Usb4Conn, p->TbtConn, p->DpConn,
                  p->CableSpeed, p->PartnerVid, p->PartnerPid);
        print_fmt("    PHY : active=%s override=%s pipe=%s reconfigs=%u last_err=0x%08x\n",
                  ModeName(p->ActivePhyMode), ModeName(p->OverrideMode), PipeName(resp.ChipId, p->PipeState),
                  p->ReconfigCount, p->LastError);
        print_fmt("    Regs: PWR=0x%08x LANE=0x%08x XBAR=0x%08x RCAL1=0x%08x MUX=0x%08x AON=0x%08x NSO=0x%08x USB2=(0x%x,0x%x,0x%x)\n",
                  p->RegPowerCtrl, p->RegLaneMode, p->RegCrossbar, p->RegRcal1,
                  p->RegPipeMux, p->RegPipeAon, p->RegPipeNso,
                  p->RegUsb2UsbCtl, p->RegUsb2Ctl, p->RegUsb2Sig);
    }

    APPLE_TYPEC_MAGSAFE_STATUS ms;
    mem_zero(&ms, sizeof(ms));
    returned = 0;
    if (DeviceIoControl(h, IOCTL_APPLE_TYPEC_GET_MAGSAFE, NULL, 0,
                        &ms, sizeof(ms), &returned, NULL) && ms.Present) {
        char cc[5] = {
            (char)(ms.ModeFourCc & 0xFF), (char)((ms.ModeFourCc >> 8) & 0xFF),
            (char)((ms.ModeFourCc >> 16) & 0xFF), (char)((ms.ModeFourCc >> 24) & 0xFF), 0
        };
        char preCc[5] = {
            (char)(ms.PreWakeMode & 0xFF), (char)((ms.PreWakeMode >> 8) & 0xFF),
            (char)((ms.PreWakeMode >> 16) & 0xFF), (char)((ms.PreWakeMode >> 24) & 0xFF), 0
        };
        uint32_t pdoMv = ((ms.ActivePdo >> 10) & 0x3FFu) * 50u;
        uint32_t pdoMa = (ms.ActivePdo & 0x3FFu) * 10u;
        print_fmt("  MagSafe 3 (hpm5 bus=%u USID=0x%02x MODE='%s' pstate=0x%02x polls=%u):\n",
                  ms.SpmiBus, ms.HpmUsid, cc, ms.PowerState, ms.PollCount);
        print_fmt("    PreWake: wakeSt=0x%08x sspsSt=0x%08x mode='%s' pstate=0x%02x STATUS=0x%08x\n",
                  ms.WakeStatus, ms.SspsStatus, preCc, ms.PreWakePowerState, ms.PreWakeStatus);
        print_fmt("    Ace3   : STATUS=0x%08x PWR=0x%04x PD=0x%08x BOOT=0x%08x plug=%u\n",
                  ms.AceStatus, ms.AcePowerStatus, ms.PdStatus, ms.BootStatus, ms.PlugPresent);
        print_fmt("    Contract: PDO=0x%08x (%u mV / %u mA) RDO=0x%08x\n",
                  ms.ActivePdo, pdoMv, pdoMa, ms.ActiveRdo);
        print_fmt("    Int    : EV=0x%08x_%08x MASK=0x%08x_%08x\n",
                  ms.IntEventHi, ms.IntEventLo, ms.IntMaskHi, ms.IntMaskLo);
    } else {
        print_fmt("  MagSafe 3: [not present]\n");
    }
}

static int run_cli(int argc, char **argv)
{
    HANDLE h = CreateFileA(APPLE_TYPEC_WIN32_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        print_fmt("Failed to open %s: err=%lu\n", APPLE_TYPEC_WIN32_DEVICE_NAME, GetLastError());
        return 1;
    }

    int rc = 0;
    if (argc <= 1 || str_eq(argv[1], "status")) {
        PrintStatus(h);
    } else if (str_eq(argv[1], "poll")) {
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_TYPEC_FORCE_POLL, NULL, 0, NULL, 0, &ret, NULL)) {
            print_fmt("FORCE_POLL failed: err=%lu\n", GetLastError());
            rc = 1;
        } else {
            PrintStatus(h);
        }
    } else if (str_eq(argv[1], "set-mode") && argc >= 4) {
        APPLE_TYPEC_MODE_REQUEST req;
        mem_zero(&req, sizeof(req));
        req.PortIndex = parse_u32(argv[2]);
        if (str_eq(argv[3], "auto")) req.Mode = APPLE_TYPEC_MODE_AUTO;
        else if (str_eq(argv[3], "off")) req.Mode = APPLE_TYPEC_MODE_OFF;
        else if (str_eq(argv[3], "usb2")) req.Mode = APPLE_TYPEC_MODE_USB2;
        else if (str_eq(argv[3], "usb3")) req.Mode = APPLE_TYPEC_MODE_USB3;
        else if (str_eq(argv[3], "usb4")) req.Mode = APPLE_TYPEC_MODE_USB4;
        else { print_fmt("unknown mode: %s\n", argv[3]); rc = 2; goto done; }
        if (argc >= 5) {
            req.ForceFlip = 1;
            req.Flipped = parse_u32(argv[4]);
        }
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_TYPEC_SET_MODE, &req, sizeof(req), NULL, 0, &ret, NULL)) {
            print_fmt("SET_MODE failed: err=%lu\n", GetLastError());
            rc = 1;
        } else {
            PrintStatus(h);
        }
    } else if (str_eq(argv[1], "pipe") && argc >= 4) {
        APPLE_TYPEC_PIPE_REQUEST req;
        req.PortIndex = parse_u32(argv[2]);
        if (str_eq(argv[3], "dummy")) req.PipeTarget = APPLE_TYPEC_PIPE_DUMMY;
        else if (str_eq(argv[3], "usb3")) req.PipeTarget = APPLE_TYPEC_PIPE_USB3;
        else if (str_eq(argv[3], "usb4")) req.PipeTarget = APPLE_TYPEC_PIPE_USB4;
        else { print_fmt("unknown pipe: %s\n", argv[3]); rc = 2; goto done; }
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_TYPEC_SET_PIPE, &req, sizeof(req), NULL, 0, &ret, NULL)) {
            print_fmt("SET_PIPE failed: err=%lu\n", GetLastError());
            rc = 1;
        } else {
            PrintStatus(h);
        }
    } else if (str_eq(argv[1], "cmd") && argc >= 4 && str_len(argv[3]) == 4) {
        APPLE_TYPEC_CMD_REQUEST req;
        APPLE_TYPEC_CMD_RESPONSE resp;
        mem_zero(&req, sizeof(req));
        mem_zero(&resp, sizeof(resp));
        req.PortIndex = parse_u32(argv[2]);
        for (int i = 0; i < 4; i++) req.FourCc[i] = argv[3][i];
        if (argc >= 5) {
            req.DataIn[0] = (uint8_t)parse_u32(argv[4]);
            req.DataInLen = 1;
        }
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_TYPEC_SEND_CMD, &req, sizeof(req),
                             &resp, sizeof(resp), &ret, NULL)) {
            print_fmt("SEND_CMD failed: err=%lu\n", GetLastError());
            rc = 1;
        } else {
            print_fmt("CMD '%s' status=0x%08x out_len=%u:", argv[3], resp.Status, resp.DataOutLen);
            for (uint32_t i = 0; i < resp.DataOutLen; i++) print_fmt(" %02x", resp.DataOut[i]);
            print_fmt("\n");
        }
    } else {
        print_fmt("Usage: typec-status [status | poll | set-mode <port> <auto|off|usb2|usb3|usb4> [flip] | pipe <port> <dummy|usb3|usb4> | cmd <port> <4CC> [byte0]]\n");
    }

done:
    CloseHandle(h);
    return rc;
}

void mainCRTStartup(void)
{
    char cmdBuf[1024];
    char *argv[16];
    int argc = 0;
    const char *src = GetCommandLineA();
    size_t i = 0;
    while (src && src[i] && i < sizeof(cmdBuf) - 1) {
        cmdBuf[i] = src[i];
        i++;
    }
    cmdBuf[i] = '\0';

    char *p = cmdBuf;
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
    ExitProcess((UINT)run_cli(argc, argv));
}
