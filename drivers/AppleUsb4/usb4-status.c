/* SPDX-License-Identifier: MIT */
/*
 * usb4-status.exe - User-mode diagnostic & control utility for AppleUsb4.sys.
 * Self-contained ARM64 Windows console binary (kernel32.dll + ntdll.dll only, zero CRT).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h>
#include <stdint.h>

#include "AppleUsb4Ioctl.h"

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

static uint64_t parse_u64(const char *s)
{
    uint64_t base = 10;
    uint64_t v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s += 2;
    }
    while (*s) {
        uint64_t d;
        if (*s >= '0' && *s <= '9') d = (uint64_t)(*s - '0');
        else if (base == 16 && *s >= 'a' && *s <= 'f') d = (uint64_t)(*s - 'a' + 10);
        else if (base == 16 && *s >= 'A' && *s <= 'F') d = (uint64_t)(*s - 'A' + 10);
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

static const char *StateName(uint32_t s)
{
    switch (s) {
    case APPLE_USB4_STATE_OFF:        return "OFF";
    case APPLE_USB4_STATE_STARTING:   return "STARTING";
    case APPLE_USB4_STATE_RTKIT_UP:   return "RTKIT_UP";
    case APPLE_USB4_STATE_NHI_UP:     return "NHI_UP";
    case APPLE_USB4_STATE_LINK_UP:    return "LINK_UP";
    case APPLE_USB4_STATE_TUNNELS_UP: return "TUNNELS_UP";
    case APPLE_USB4_STATE_XDOMAIN:    return "XDOMAIN";
    case APPLE_USB4_STATE_ERROR:      return "ERROR";
    default: return "?";
    }
}

static const char *IommuModeName(uint8_t m)
{
    switch (m) {
    case APPLE_USB4_IOMMU_IDENTITY: return "IDENTITY";
    case APPLE_USB4_IOMMU_STRICT:   return "STRICT";
    case APPLE_USB4_IOMMU_BYPASS:   return "BYPASS";
    case APPLE_USB4_IOMMU_DISABLED: return "DISABLED";
    default: return "?";
    }
}

static const char *TbIpStateName(uint32_t s)
{
    switch (s) {
    case APPLE_USB4_TBIP_OFF:         return "OFF";
    case APPLE_USB4_TBIP_DISCOVERING: return "DISCOVERING";
    case APPLE_USB4_TBIP_LOGGING_IN:  return "LOGGING_IN";
    case APPLE_USB4_TBIP_CONNECTED:   return "CONNECTED";
    default: return "?";
    }
}

static void PrintStatus(HANDLE h)
{
    APPLE_USB4_STATUS_RESPONSE resp;
    APPLE_USB4_NET_STATUS_RESPONSE netResp;
    DWORD ret = 0, netRet = 0;
    mem_zero(&resp, sizeof(resp));
    mem_zero(&netResp, sizeof(netResp));
    if (!DeviceIoControl(h, IOCTL_APPLE_USB4_GET_STATUS, NULL, 0,
                         &resp, sizeof(resp), &ret, NULL)) {
        print_fmt("GET_STATUS failed: err=%lu\n", GetLastError());
        return;
    }
    int haveNet = DeviceIoControl(h, IOCTL_APPLE_USB4_GET_NET_STATUS, NULL, 0,
                                  &netResp, sizeof(netResp), &netRet, NULL) ? 1 : 0;

    print_fmt("AppleUsb4 v%u chip=0x%x board=0x%x guest_mask=0x%x proxy_usb4=0x%x handoff=%u(%u secs) polls=%u\n",
              resp.Version, resp.ChipId, resp.BoardId, resp.GuestPortMask,
              haveNet ? netResp.ProxyUsb4PortMask : 0u,
              resp.HandoffValid, resp.HandoffSections, resp.PollTicks);
    print_fmt("  Policy: source=%s tbt_iommu=%s pcie_rebar=%s dram=0x%llx+%lluMiB\n",
              resp.PolicyFromHandoff ? "UEFI-AUCT" : "default",
              IommuModeName(resp.PolicyIommuMode),
              resp.PolicyRebarEnable ? "ON" : "OFF",
              (unsigned long long)resp.PolicyDramBase,
              (unsigned long long)(resp.PolicyDramSize / (1024ULL * 1024ULL)));

    for (uint32_t i = 0; i < APPLE_USB4_MAX_PORTS; i++) {
        const APPLE_USB4_PORT_STATUS *p = &resp.Ports[i];
        if (!p->Present) {
            print_fmt("  Port %u: [not guest-owned / proxy-reserved]\n", i);
            continue;
        }
        print_fmt("  Port %u%s: state=%s starts=%u last_err=0x%08x fail_stage=%u cable=0x%x drom=%uB\n",
                  p->PortIndex, (p->Present == 2u) ? " [PROXY-SHARED USB4-ONLY]" : "",
                  StateName(p->State), p->StartCount, p->LastError,
                  p->FailStage, p->CableInfo, p->DromLength);
        print_fmt("    ACIO : RTKit=v%u M3_STAT=0x%08x hops=%u DART=(0x%08x,0x%08x,0x%08x) faults=%u\n",
                  p->RtkitVersion, p->M3Stat, p->HopCount,
                  p->DartParams1, p->DartParams2, p->DartParams3, p->DartFaultCount);
        print_fmt("    Host : %04x:%04x usb4=0x%02x maxPort=%u lane=%u usb3=%u pcie=%u uuid=%08x-%08x-%08x-%08x\n",
                  p->HostVendorId, p->HostDeviceId, p->HostUsb4Version, p->HostMaxPort,
                  p->HostLanePort, p->HostUsb3Port, p->HostPciePort,
                  p->HostUuid[0], p->HostUuid[1], p->HostUuid[2], p->HostUuid[3]);
        print_fmt("    Link : up=%u speed=%u Gbps width=x%u bonded=%u lane_cap=0x%x cs0=0x%08x cs1=0x%08x\n",
                  p->LinkUp, p->LinkSpeedGbps, p->LinkWidth, p->LinkBonded,
                  p->LaneCapOffset, p->LaneCs0, p->LaneCs1);
        print_fmt("    Peer : present=%u xdomain=%u %04x:%04x usb4=0x%02x maxPort=%u usb3Up=%u pcieUp=%u uuid=%08x-%08x-%08x-%08x\n",
                  p->PeerPresent, p->PeerIsXDomain, p->PeerVendorId, p->PeerDeviceId,
                  p->PeerUsb4Version, p->PeerMaxPort, p->PeerUsb3UpPort, p->PeerPcieUpPort,
                  p->PeerUuid[0], p->PeerUuid[1], p->PeerUuid[2], p->PeerUuid[3]);
        print_fmt("    Tunn : usb3=%u pipe_usb4=%u pcie=%u pcie_link=%u ecam=(%08x/%08x) tx=%u rx=%u irqs=%u\n",
                  p->Usb3TunnelActive, p->PipeRoutedUsb4, p->PcieTunnelActive, p->PcieLinkUp,
                  p->PcieRootId, p->PcieDownstreamId, p->TxPackets, p->RxPackets, p->IrqCount);
        print_fmt("    IOMMU: req=%s active=%s on=%u levels=%u bypass_fb=%u mapped=%lluMiB faults=%u\n",
                  IommuModeName(p->IommuRequestedMode),
                  p->IommuActive ? IommuModeName(p->IommuActiveMode) : "IDLE",
                  (unsigned)p->IommuActive,
                  p->IommuActive ? (p->IommuFourLevel ? 4u : 3u) : 0u,
                  (unsigned)p->IommuBypassFallback, (unsigned long long)p->IommuMappedMiB,
                  p->IommuFaultCount);
        print_fmt("    eGPU : present=%u bdf=%02x:%02x.%u id=%04x:%04x class=0x%06x rebar_pol=%u cap=%u active=%u bar%u=%uMiB(max=%uMiB) base=0x%llx win64=0x%llx+%lluMiB\n",
                  (unsigned)p->EgpuPresent,
                  (unsigned)((p->EgpuBdf >> 8) & 0xFFu),
                  (unsigned)((p->EgpuBdf >> 3) & 0x1Fu),
                  (unsigned)(p->EgpuBdf & 0x7u),
                  (unsigned)p->EgpuVendorId, (unsigned)p->EgpuDeviceId,
                  p->EgpuClassCode, (unsigned)p->RebarPolicyEnabled,
                  (unsigned)p->EgpuRebarSupported, (unsigned)p->EgpuRebarActive,
                  (unsigned)p->EgpuRebarBarIndex, p->EgpuRebarBarSizeMiB,
                  p->EgpuRebarMaxSupportedMiB,
                  (unsigned long long)p->EgpuVramBarBase,
                  (unsigned long long)p->PortMmio64Base,
                  (unsigned long long)(p->PortMmio64Size / (1024ULL * 1024ULL)));
        if (haveNet && netResp.Ports[i].Present) {
            const APPLE_USB4_PORT_NET_STATUS *n = &netResp.Ports[i];
            print_fmt("    TBIP : state=%s nhiAdp=%u txHop=%u rxHop=%u e2e=%u peerNet=%u(stns=0x%x) login=(%u/%u) ring1=%u\n",
                      TbIpStateName(n->TbIpState), n->HostNhiPort, n->LocalTxHop, n->RemoteTxHop,
                      n->UseE2e, n->PeerHasNetwork, n->PeerPrtcstns, n->LoginSent, n->LoginReceived, n->Ring1Active);
            print_fmt("           mac=%02x:%02x:%02x:%02x:%02x:%02x peer=%02x:%02x:%02x:%02x:%02x:%02x ethTx=%llu(%lluB) ethRx=%llu(%lluB) drops=%llu\n",
                      n->LocalMac[0], n->LocalMac[1], n->LocalMac[2], n->LocalMac[3], n->LocalMac[4], n->LocalMac[5],
                      n->PeerMac[0], n->PeerMac[1], n->PeerMac[2], n->PeerMac[3], n->PeerMac[4], n->PeerMac[5],
                      (unsigned long long)n->EthTxPackets, (unsigned long long)n->EthTxBytes,
                      (unsigned long long)n->EthRxPackets, (unsigned long long)n->EthRxBytes,
                      (unsigned long long)n->RxDrops);
            print_fmt("           diag props=%u(%u dw) rx=(login:%u resp:%u logout:%u st:%u) loginRx=[%u r=0x%x s=0x%x hop=%u] respRx=[%u st=%u m0=0x%08x m1=0x%08x mlen=%u]\n",
                      n->PropsQueried, n->PropsLen,
                      n->LoginRxCount, n->LoginRespRxCount, n->LogoutRxCount, n->StatusRxCount,
                      n->DiagLoginRx[0], n->DiagLoginRx[1], n->DiagLoginRx[2], n->DiagLoginRx[3],
                      n->DiagLoginRespRx[0], n->DiagLoginRespRx[1], n->DiagLoginRespRx[2], n->DiagLoginRespRx[3],
                      n->DiagLoginRespMacLen);
        }
    }
}

static int run_cli(int argc, char **argv)
{
    HANDLE h = CreateFileA(APPLE_USB4_WIN32_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        print_fmt("Failed to open %s: err=%lu\n", APPLE_USB4_WIN32_DEVICE_NAME, GetLastError());
        return 1;
    }

    int rc = 0;
    if (argc <= 1 || str_eq(argv[1], "status")) {
        PrintStatus(h);
    } else if (str_eq(argv[1], "start") && argc >= 3) {
        APPLE_USB4_PORT_REQUEST req;
        mem_zero(&req, sizeof(req));
        req.PortIndex = (uint32_t)parse_u64(argv[2]);
        if (argc >= 4) req.CableInfoOverride = (uint32_t)parse_u64(argv[3]);
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_USB4_START, &req, sizeof(req), NULL, 0, &ret, NULL)) {
            print_fmt("START failed: err=%lu\n", GetLastError());
            rc = 1;
        }
        PrintStatus(h);
    } else if (str_eq(argv[1], "stop") && argc >= 3) {
        APPLE_USB4_PORT_REQUEST req;
        mem_zero(&req, sizeof(req));
        req.PortIndex = (uint32_t)parse_u64(argv[2]);
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_USB4_STOP, &req, sizeof(req), NULL, 0, &ret, NULL)) {
            print_fmt("STOP failed: err=%lu\n", GetLastError());
            rc = 1;
        }
        PrintStatus(h);
    } else if (str_eq(argv[1], "probe") && argc >= 3) {
        APPLE_USB4_PORT_REQUEST req;
        mem_zero(&req, sizeof(req));
        req.PortIndex = (uint32_t)parse_u64(argv[2]);
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_USB4_PROBE_LINK, &req, sizeof(req), NULL, 0, &ret, NULL)) {
            print_fmt("PROBE failed: err=%lu\n", GetLastError());
            rc = 1;
        }
        PrintStatus(h);
    } else if (str_eq(argv[1], "cfg-read") && argc >= 7) {
        APPLE_USB4_CFG_REQUEST req;
        APPLE_USB4_CFG_RESPONSE resp;
        mem_zero(&req, sizeof(req));
        mem_zero(&resp, sizeof(resp));
        req.PortIndex = (uint32_t)parse_u64(argv[2]);
        req.Route = parse_u64(argv[3]);
        req.Space = (uint8_t)parse_u64(argv[4]);
        req.AdapterPort = (uint8_t)parse_u64(argv[5]);
        req.Offset = (uint16_t)parse_u64(argv[6]);
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_USB4_CFG_READ, &req, sizeof(req), &resp, sizeof(resp), &ret, NULL)) {
            print_fmt("CFG_READ failed: err=%lu\n", GetLastError());
            rc = 1;
        } else {
            print_fmt("CFG_READ status=0x%08x value=0x%08x\n", resp.Status, resp.Value);
        }
    } else {
        print_fmt("Usage: usb4-status [status | start <port> [cable_hex] | stop <port> | probe <port> | cfg-read <port> <route> <space> <adp> <off>]\n");
    }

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
