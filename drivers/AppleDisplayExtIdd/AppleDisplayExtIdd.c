/* SPDX-License-Identifier: MIT */
/* Jackson Sparks was here.. */
/*
 * AppleDisplayExtIdd.c -- UMDF 2.33 + IddCx 1.8 Indirect Display Driver
 * for Apple Silicon external DisplayPort (dcpext0 / AppleDisplayExt.sys).
 *
 * Exposes the external USB-C DP Alt Mode monitor as a native Windows 11
 * display (Extend / Duplicate), receiving DWM frames rendered by the
 * Apple M5 GPU (AppleAgxWddm.sys) and streaming them to \\.\AppleDisplayExt
 * via IOCTL_APPLE_DISPEXT_PRESENT_FRAME.
 */

#define COBJMACROS
#define INITGUID
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wdf.h>
#include <IddCx.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <string.h>

#include "../AppleDisplayExt/AppleDisplayExtIoctl.h"

#pragma function(memset)
void * __cdecl memset(void *dst, int val, size_t len)
{
    unsigned char *p = (unsigned char *)dst;
    uint64_t v64 = (unsigned char)val;
    v64 |= v64 << 8;
    v64 |= v64 << 16;
    v64 |= v64 << 32;
    while (len >= 8u && (((uintptr_t)p) & 7u) == 0u) {
        *(uint64_t *)p = v64;
        p += 8u;
        len -= 8u;
    }
    while (len--) *p++ = (unsigned char)val;
    return dst;
}
#pragma function(memcpy)
void * __cdecl memcpy(void *dst, const void *src, size_t len)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7u) == 0u) {
        while (len >= 8u) {
            *(uint64_t *)d = *(const uint64_t *)s;
            d += 8u;
            s += 8u;
            len -= 8u;
        }
    }
    while (len--) *d++ = *s++;
    return dst;
}

static volatile LONG g_ForceWarpFallback = 0;
static volatile LONG g_ConsecAccessLost = 0;

static VOID IddTrace(_In_ const char *Msg)
{
    UNREFERENCED_PARAMETER(Msg);
}

static VOID IddTraceHex(_In_ const char *Tag, UINT64 Val)
{
    char buf[128];
    const char *hex = "0123456789ABCDEF";
    int p = 0, i;
    while (Tag[p] && p < 90) { buf[p] = Tag[p]; p++; }
    buf[p++] = ' '; buf[p++] = '0'; buf[p++] = 'x';
    for (i = 60; i >= 0; i -= 4) buf[p++] = hex[(Val >> i) & 0xF];
    buf[p] = 0;
    IddTrace(buf);
}

/* Valid 128-byte EDID 1.4 block: DTD#1 1920x1080@60Hz (preferred), DTD#2 2560x1664@60Hz (Clone), Name "Display 2" */
static const BYTE kDefaultEdid[128] = {
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00,
    0x06, 0x10, 0x01, 0x81, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x24, 0x01, 0x04, 0xA5, 0x35, 0x1E, 0x78,
    0x02, 0xEE, 0x95, 0xA3, 0x54, 0x4C, 0x99, 0x26,
    0x0F, 0x50, 0x54, 0x21, 0x08, 0x00, 0xD1, 0xC0,
    0x81, 0xC0, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x3A,
    0x80, 0x18, 0x71, 0x38, 0x2D, 0x40, 0x58, 0x2C,
    0x45, 0x00, 0x0F, 0x28, 0x21, 0x00, 0x00, 0x1E,
    0x00, 0x00, 0x00, 0xFD, 0x00, 0x18, 0xF0, 0x1E,
    0xFF, 0x3C, 0x00, 0x0A, 0x20, 0x20, 0x20, 0x20,
    0x20, 0x20, 0x00, 0x00, 0x00, 0xFC, 0x00, 0x44,
    0x69, 0x73, 0x70, 0x6C, 0x61, 0x79, 0x20, 0x32,
    0x0A, 0x20, 0x20, 0x20, 0x14, 0x6D, 0x00, 0xA0,
    0xA0, 0x80, 0x2F, 0x60, 0x30, 0x20, 0x36, 0x00,
    0x0F, 0x57, 0x21, 0x00, 0x00, 0x1E, 0x00, 0xB8
};

typedef struct _IDD_ADAPTER_CTX {
    WDFDEVICE     WdfDevice;
    IDDCX_ADAPTER Adapter;
    IDDCX_MONITOR Monitor;
    UINT32        ActiveWidth;
    UINT32        ActiveHeight;
    UINT32        ActiveFps;
    UINT32        CloneWidth;
    UINT32        CloneHeight;
    UINT32        CloneFpsNum;
    UINT32        CloneFpsDen;
    UINT32        HwModeCount;
    APPLE_DISPEXT_TIMING_MODE HwModes[APPLE_DISPEXT_MAX_MODES];
    HANDLE        HotplugStopEvent;
    HANDLE        HotplugThread;
    BYTE          DynamicEdid[128];
} IDD_ADAPTER_CTX, *PIDD_ADAPTER_CTX;

typedef struct _IDD_MONITOR_CTX {
    PIDD_ADAPTER_CTX     AdapterCtx;
    IDDCX_SWAPCHAIN      SwapChain;
    HANDLE               AvailableEvent;
    HANDLE               StopEvent;
    HANDLE               ThreadHandle;
    ID3D11Device        *D3dDevice;
    ID3D11DeviceContext *D3dCtx;
    ID3D11Texture2D     *StagingTex;
    UINT32               StagingW;
    UINT32               StagingH;
    DXGI_FORMAT          StagingFmt;
    HANDLE               DispExtHandle;
    UINT8               *ScaleBuf;
    UINT32               ScaleBufBytes;
    LUID                 RenderLuid;
    BOOL                 UsingHardwareGpu;
} IDD_MONITOR_CTX, *PIDD_MONITOR_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(IDD_ADAPTER_CTX, IddGetAdapterCtx)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(IDD_MONITOR_CTX, IddGetMonitorCtx)

static APPLE_DISPEXT_TIMING_MODE g_HwModes[APPLE_DISPEXT_MAX_MODES];
static UINT32 g_HwModeCount = 0u;
static UINT32 g_ActiveWidth = 1920u;
static UINT32 g_ActiveHeight = 1080u;
static UINT32 g_ActiveFps = 60u;
static UINT32 g_CloneWidth = 2560u;
static UINT32 g_CloneHeight = 1664u;
static UINT32 g_CloneFpsNum = 60u;
static UINT32 g_CloneFpsDen = 1u;

typedef LONG (WINAPI *PFN_GetDisplayConfigBufferSizes)(UINT32, UINT32 *, UINT32 *);
typedef LONG (WINAPI *PFN_QueryDisplayConfig)(
    UINT32, UINT32 *, DISPLAYCONFIG_PATH_INFO *, UINT32 *, DISPLAYCONFIG_MODE_INFO *,
    DISPLAYCONFIG_TOPOLOGY_ID *);
typedef LONG (WINAPI *PFN_RegOpenKeyExA)(HKEY, LPCSTR, DWORD, REGSAM, PHKEY);
typedef LONG (WINAPI *PFN_RegEnumKeyExA)(HKEY, DWORD, LPSTR, LPDWORD, LPDWORD, LPSTR, LPDWORD, PFILETIME);
typedef LONG (WINAPI *PFN_RegQueryValueExA)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LONG (WINAPI *PFN_RegCloseKey)(HKEY);

static UINT32 RoundDivU32(UINT32 Num, UINT32 Den)
{
    UINT64 Den64 = (Den != 0u) ? (UINT64)Den : 1ULL;
    UINT64 Val = ((UINT64)Num + (Den64 / 2ULL)) / Den64;
    return (Val > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (UINT32)Val;
}

static BOOL StrHasPrefixA(const char *S, const char *Prefix)
{
    while (*Prefix) {
        if (*S != *Prefix) return FALSE;
        S++;
        Prefix++;
    }
    return TRUE;
}

static BOOL FirstSegmentContainsA(const char *S, const char *Needle)
{
    size_t nLen = 0;
    const char *p;
    while (Needle[nLen]) nLen++;
    if (nLen == 0) return FALSE;
    for (p = S; *p && *p != '+' && *p != '^'; p++) {
        size_t i = 0;
        while (i < nLen && p[i] && p[i] != '+' && p[i] != '^' && p[i] == Needle[i]) i++;
        if (i == nLen) return TRUE;
    }
    return FALSE;
}

/*
 * Dynamically discover the built-in internal panel's resolution and exact rational
 * refresh rate so Win+P Duplicate/Clone matches any Apple Silicon MacBook/iMac
 * (M1-M6) rather than hardcoding a single panel geometry.
 */
static VOID QueryInternalPanelMode(_Inout_ PIDD_ADAPTER_CTX ACtx)
{
    UINT32 BestW = 0u, BestH = 0u, BestNum = 60u, BestDen = 1u;
    BOOL Found = FALSE;

    /* Primary: QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS) via user32.dll for the exact
     * internal display source resolution and target rational vSyncFreq. */
    {
        HMODULE hUser32 = LoadLibraryA("user32.dll");
        if (hUser32 != NULL) {
            PFN_GetDisplayConfigBufferSizes pGetSizes =
                (PFN_GetDisplayConfigBufferSizes)(void *)GetProcAddress(hUser32, "GetDisplayConfigBufferSizes");
            PFN_QueryDisplayConfig pQuery =
                (PFN_QueryDisplayConfig)(void *)GetProcAddress(hUser32, "QueryDisplayConfig");
            if (pGetSizes != NULL && pQuery != NULL) {
                UINT32 PathCount = 0u, ModeCount = 0u;
                if (pGetSizes(QDC_ONLY_ACTIVE_PATHS, &PathCount, &ModeCount) == ERROR_SUCCESS &&
                    PathCount > 0u && ModeCount > 0u && PathCount <= 32u && ModeCount <= 128u) {
                    DISPLAYCONFIG_PATH_INFO *Paths = (DISPLAYCONFIG_PATH_INFO *)HeapAlloc(
                        GetProcessHeap(), 0, sizeof(DISPLAYCONFIG_PATH_INFO) * PathCount);
                    DISPLAYCONFIG_MODE_INFO *Modes = (DISPLAYCONFIG_MODE_INFO *)HeapAlloc(
                        GetProcessHeap(), 0, sizeof(DISPLAYCONFIG_MODE_INFO) * ModeCount);
                    if (Paths != NULL && Modes != NULL &&
                        pQuery(QDC_ONLY_ACTIVE_PATHS, &PathCount, Paths, &ModeCount, Modes, NULL) == ERROR_SUCCESS) {
                        UINT32 Pass, i;
                        /* Pass 0: strictly INTERNAL panel; Pass 1: any non-external-DP active output */
                        for (Pass = 0u; Pass < 2u && !Found; Pass++) {
                            for (i = 0u; i < PathCount; i++) {
                                UINT32 sIdx = Paths[i].sourceInfo.modeInfoIdx;
                                UINT32 tIdx = Paths[i].targetInfo.modeInfoIdx;
                                DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech = Paths[i].targetInfo.outputTechnology;
                                if (Pass == 0u && tech != DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL) {
                                    continue;
                                }
                                if (Pass == 1u && tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL) {
                                    continue;
                                }
                                if (sIdx < ModeCount && Modes[sIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                                    UINT32 W = Modes[sIdx].sourceMode.width;
                                    UINT32 H = Modes[sIdx].sourceMode.height;
                                    if (W >= 640u && H >= 480u && W <= 8192u && H <= 8192u) {
                                        BestW = W;
                                        BestH = H;
                                        BestNum = 60u;
                                        BestDen = 1u;
                                        if (tIdx < ModeCount && Modes[tIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
                                            UINT32 n = Modes[tIdx].targetMode.targetVideoSignalInfo.vSyncFreq.Numerator;
                                            UINT32 d = Modes[tIdx].targetMode.targetVideoSignalInfo.vSyncFreq.Denominator;
                                            if (n > 0u && d > 0u && (n / d) >= 24u && (n / d) <= 240u) {
                                                BestNum = n;
                                                BestDen = d;
                                            }
                                        }
                                        Found = TRUE;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    if (Paths != NULL) HeapFree(GetProcessHeap(), 0, Paths);
                    if (Modes != NULL) HeapFree(GetProcessHeap(), 0, Modes);
                }
            }
            FreeLibrary(hUser32);
        }
    }

    /* Secondary: hardware DXGI adapter output (AppleAgxWddm) */
    if (!Found) {
        IDXGIFactory2 *Factory = NULL;
        if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&Factory)) && Factory != NULL) {
            IDXGIAdapter1 *Adapter = NULL;
            UINT aIdx;
            for (aIdx = 0u; !Found && SUCCEEDED(IDXGIFactory2_EnumAdapters1(Factory, aIdx, &Adapter)); aIdx++) {
                DXGI_ADAPTER_DESC1 ADesc;
                memset(&ADesc, 0, sizeof(ADesc));
                IDXGIAdapter1_GetDesc1(Adapter, &ADesc);
                if ((ADesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0u && ADesc.VendorId != 0x1414u) {
                    IDXGIOutput *Output = NULL;
                    if (SUCCEEDED(IDXGIAdapter1_EnumOutputs(Adapter, 0u, &Output)) && Output != NULL) {
                        DXGI_OUTPUT_DESC ODesc;
                        memset(&ODesc, 0, sizeof(ODesc));
                        if (SUCCEEDED(IDXGIOutput_GetDesc(Output, &ODesc))) {
                            LONG W = ODesc.DesktopCoordinates.right - ODesc.DesktopCoordinates.left;
                            LONG H = ODesc.DesktopCoordinates.bottom - ODesc.DesktopCoordinates.top;
                            if (W >= 640 && H >= 480 && W <= 8192 && H <= 8192) {
                                UINT ModeCnt = 0u;
                                BestW = (UINT32)W;
                                BestH = (UINT32)H;
                                BestNum = 60u;
                                BestDen = 1u;
                                if (SUCCEEDED(IDXGIOutput_GetDisplayModeList(
                                        Output, DXGI_FORMAT_B8G8R8A8_UNORM, 0u, &ModeCnt, NULL)) &&
                                    ModeCnt > 0u && ModeCnt <= 256u) {
                                    DXGI_MODE_DESC *List = (DXGI_MODE_DESC *)HeapAlloc(
                                        GetProcessHeap(), 0, sizeof(DXGI_MODE_DESC) * ModeCnt);
                                    if (List != NULL) {
                                        if (SUCCEEDED(IDXGIOutput_GetDisplayModeList(
                                                Output, DXGI_FORMAT_B8G8R8A8_UNORM, 0u, &ModeCnt, List))) {
                                            UINT m;
                                            for (m = 0u; m < ModeCnt; m++) {
                                                if (List[m].Width == BestW && List[m].Height == BestH &&
                                                    List[m].RefreshRate.Numerator > 0u &&
                                                    List[m].RefreshRate.Denominator > 0u) {
                                                    BestNum = List[m].RefreshRate.Numerator;
                                                    BestDen = List[m].RefreshRate.Denominator;
                                                }
                                            }
                                        }
                                        HeapFree(GetProcessHeap(), 0, List);
                                    }
                                }
                                Found = TRUE;
                            }
                        }
                        IDXGIOutput_Release(Output);
                    }
                }
                IDXGIAdapter1_Release(Adapter);
                Adapter = NULL;
            }
            IDXGIFactory2_Release(Factory);
        }
    }

    /* Tertiary (Session 0 WUDFHost-safe): read Windows CCD GraphicsDrivers\Configuration
     * for the most recent primary internal panel entry (ActiveSize + exact rational VSyncFreq). */
    if (!Found) {
        HMODULE hAdv = LoadLibraryA("advapi32.dll");
        if (hAdv != NULL) {
            PFN_RegOpenKeyExA pOpen  = (PFN_RegOpenKeyExA)(void *)GetProcAddress(hAdv, "RegOpenKeyExA");
            PFN_RegEnumKeyExA pEnum  = (PFN_RegEnumKeyExA)(void *)GetProcAddress(hAdv, "RegEnumKeyExA");
            PFN_RegQueryValueExA pQry = (PFN_RegQueryValueExA)(void *)GetProcAddress(hAdv, "RegQueryValueExA");
            PFN_RegCloseKey pClose   = (PFN_RegCloseKey)(void *)GetProcAddress(hAdv, "RegCloseKey");
            if (pOpen != NULL && pEnum != NULL && pQry != NULL && pClose != NULL) {
                HKEY hCfg = NULL;
                if (pOpen(HKEY_LOCAL_MACHINE,
                          "SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers\\Configuration",
                          0u, KEY_READ, &hCfg) == ERROR_SUCCESS && hCfg != NULL) {
                    UINT64 BestTs = 0ULL;
                    BOOL BestHasRat = FALSE;
                    DWORD idx;
                    for (idx = 0u; idx < 256u; idx++) {
                        char Name[512];
                        DWORD NameLen = sizeof(Name);
                        LONG EnumRc;
                        HKEY hSet = NULL, hSub = NULL;
                        UINT64 Ts = 0ULL;
                        DWORD Sz, Type;
                        DWORD Cx = 0u, Cy = 0u, VNum = 0u, VDen = 0u;

                        EnumRc = pEnum(hCfg, idx, Name, &NameLen, NULL, NULL, NULL, NULL);
                        if (EnumRc == ERROR_MORE_DATA) {
                            continue;
                        }
                        if (EnumRc != ERROR_SUCCESS) {
                            break;
                        }
                        /* Skip simulated/generic keys and our own IddCx EDID (year 2026 = _01_07EA_) */
                        if (StrHasPrefixA(Name, "SIMULATED") ||
                            StrHasPrefixA(Name, "NOEDID") ||
                            StrHasPrefixA(Name, "MSNIL") ||
                            FirstSegmentContainsA(Name, "_01_07EA_")) {
                            continue;
                        }
                        if (pOpen(hCfg, Name, 0u, KEY_READ, &hSet) != ERROR_SUCCESS || hSet == NULL) {
                            continue;
                        }
                        Sz = sizeof(Ts);
                        Type = 0u;
                        (VOID)pQry(hSet, "Timestamp", NULL, &Type, (LPBYTE)&Ts, &Sz);

                        if (pOpen(hSet, "00\\00", 0u, KEY_READ, &hSub) == ERROR_SUCCESS && hSub != NULL) {
                            Sz = sizeof(Cx);   (VOID)pQry(hSub, "ActiveSize.cx", NULL, NULL, (LPBYTE)&Cx, &Sz);
                            Sz = sizeof(Cy);   (VOID)pQry(hSub, "ActiveSize.cy", NULL, NULL, (LPBYTE)&Cy, &Sz);
                            Sz = sizeof(VNum); (VOID)pQry(hSub, "VSyncFreq.Numerator", NULL, NULL, (LPBYTE)&VNum, &Sz);
                            Sz = sizeof(VDen); (VOID)pQry(hSub, "VSyncFreq.Denominator", NULL, NULL, (LPBYTE)&VDen, &Sz);
                            pClose(hSub);
                        }
                        pClose(hSet);

                        if (Cx >= 640u && Cy >= 480u && Cx <= 8192u && Cy <= 8192u) {
                            BOOL HasRat = FALSE;
                            UINT32 CandNum = 60u, CandDen = 1u;
                            if (VNum > 0u && VDen > 0u && VNum < 0x80000000u && VDen < 0x80000000u) {
                                UINT32 Hz = RoundDivU32(VNum, VDen);
                                if (Hz >= 24u && Hz <= 240u) {
                                    CandNum = VNum;
                                    CandDen = VDen;
                                    HasRat = TRUE;
                                }
                            }
                            /* Prefer entries with an exact rational VSyncFreq (single-panel CCD
                             * keys often store 0xFFFFFFFE = UNSPECIFIED); tie-break by Timestamp. */
                            if (!Found || (HasRat && !BestHasRat) || (HasRat == BestHasRat && Ts >= BestTs)) {
                                BestTs     = Ts;
                                BestHasRat = HasRat;
                                BestW      = Cx;
                                BestH      = Cy;
                                BestNum    = CandNum;
                                BestDen    = CandDen;
                                Found      = TRUE;
                            }
                        }
                    }
                    pClose(hCfg);
                }
            }
            FreeLibrary(hAdv);
        }
    }

    if (Found) {
        ACtx->CloneWidth  = BestW;
        ACtx->CloneHeight = BestH;
        ACtx->CloneFpsNum = BestNum;
        ACtx->CloneFpsDen = BestDen;
    } else if (ACtx->CloneWidth < 640u || ACtx->CloneHeight < 480u) {
        ACtx->CloneWidth  = 2560u;
        ACtx->CloneHeight = 1664u;
        ACtx->CloneFpsNum = 60u;
        ACtx->CloneFpsDen = 1u;
    }

    g_CloneWidth  = ACtx->CloneWidth;
    g_CloneHeight = ACtx->CloneHeight;
    g_CloneFpsNum = ACtx->CloneFpsNum;
    g_CloneFpsDen = ACtx->CloneFpsDen;
}

static VOID WriteEdidDtd(_Out_writes_(18) BYTE *Dtd, UINT32 W, UINT32 H, UINT32 Fps, UINT16 WidthMm, UINT16 HeightMm)
{
    /* Reduced-blanking CVT-style timing descriptor for clean EDID 1.4 parsing */
    UINT32 HBlank = (W >= 3840u) ? 160u : ((W == 1920u && H == 1080u) ? 280u : 160u);
    UINT32 VBlank = (H >= 2160u) ? 62u : ((W == 1920u && H == 1080u) ? 45u : 45u);
    UINT32 HSyncOff = (W == 1920u && H == 1080u) ? 88u : 48u;
    UINT32 HSyncW   = (W == 1920u && H == 1080u) ? 44u : 32u;
    UINT32 VSyncOff = 4u;
    UINT32 VSyncW   = 5u;
    UINT64 PclkHz   = (UINT64)(W + HBlank) * (UINT64)(H + VBlank) * (UINT64)(Fps ? Fps : 60u);
    UINT32 Pclk10k  = (UINT32)((PclkHz + 5000ULL) / 10000ULL);
    if (Pclk10k == 0u) Pclk10k = 14850u;
    if (Pclk10k > 65535u) Pclk10k = 65535u;

    memset(Dtd, 0, 18);
    Dtd[0]  = (BYTE)(Pclk10k & 0xFFu);
    Dtd[1]  = (BYTE)((Pclk10k >> 8) & 0xFFu);
    Dtd[2]  = (BYTE)(W & 0xFFu);
    Dtd[3]  = (BYTE)(HBlank & 0xFFu);
    Dtd[4]  = (BYTE)((((W >> 8) & 0x0Fu) << 4) | ((HBlank >> 8) & 0x0Fu));
    Dtd[5]  = (BYTE)(H & 0xFFu);
    Dtd[6]  = (BYTE)(VBlank & 0xFFu);
    Dtd[7]  = (BYTE)((((H >> 8) & 0x0Fu) << 4) | ((VBlank >> 8) & 0x0Fu));
    Dtd[8]  = (BYTE)(HSyncOff & 0xFFu);
    Dtd[9]  = (BYTE)(HSyncW & 0xFFu);
    Dtd[10] = (BYTE)(((VSyncOff & 0x0Fu) << 4) | (VSyncW & 0x0Fu));
    Dtd[11] = (BYTE)((((HSyncOff >> 8) & 0x03u) << 6) | (((HSyncW >> 8) & 0x03u) << 4) |
                     (((VSyncOff >> 4) & 0x03u) << 2) | ((VSyncW >> 4) & 0x03u));
    Dtd[12] = (BYTE)(WidthMm & 0xFFu);
    Dtd[13] = (BYTE)(HeightMm & 0xFFu);
    Dtd[14] = (BYTE)((((WidthMm >> 8) & 0x0Fu) << 4) | ((HeightMm >> 8) & 0x0Fu));
    Dtd[15] = 0u;
    Dtd[16] = 0u;
    Dtd[17] = 0x1Eu; /* Non-interlaced, digital separate sync, +H +V */
}

static VOID BuildDynamicEdid(_In_ const IDD_ADAPTER_CTX *ACtx, _Out_writes_(128) BYTE *Edid)
{
    UINT32 PrefW = (ACtx->ActiveWidth >= 640u) ? ACtx->ActiveWidth : 1920u;
    UINT32 PrefH = (ACtx->ActiveHeight >= 480u) ? ACtx->ActiveHeight : 1080u;
    UINT32 PrefFps = (ACtx->ActiveFps >= 24u) ? ACtx->ActiveFps : 60u;
    UINT32 MinHz = PrefFps, MaxHz = PrefFps;
    UINT32 MaxW = PrefW, MaxH = PrefH;
    UINT32 i;
    UINT16 WidthMm = 527u, HeightMm = 296u; /* 24" 16:9 default */
    BYTE Sum = 0;

    for (i = 0; i < ACtx->HwModeCount && i < APPLE_DISPEXT_MAX_MODES; i++) {
        UINT32 W = ACtx->HwModes[i].Width;
        UINT32 H = ACtx->HwModes[i].Height;
        UINT32 Hz = (UINT32)ACtx->HwModes[i].FpsInt + ((ACtx->HwModes[i].FpsFrac >= 32768u) ? 1u : 0u);
        if (!ACtx->HwModes[i].Valid || W < 640u || H < 480u) continue;
        if (Hz >= 24u && Hz < MinHz) MinHz = Hz;
        if (Hz <= 240u && Hz > MaxHz) MaxHz = Hz;
        if ((UINT64)W * (UINT64)H > (UINT64)MaxW * (UINT64)MaxH) {
            MaxW = W;
            MaxH = H;
        }
    }
    if (MinHz < 24u) MinHz = 24u;
    if (MaxHz < 60u) MaxHz = 60u;
    if (MaxHz > 240u) MaxHz = 240u;

    /* Scale physical size cleanly for 4K / ultrawide / 16:10 panels */
    if (MaxW >= 3840u) {
        WidthMm = 597u; HeightMm = 336u; /* 27" 16:9 */
    } else if (PrefW * 10u == PrefH * 16u) {
        WidthMm = 518u; HeightMm = 324u; /* 24" 16:10 */
    }

    memcpy(Edid, kDefaultEdid, 128);

    /* Unique product code reflecting live preferred timing so Windows tracks per-monitor settings */
    Edid[10] = (BYTE)((PrefW >> 4) & 0xFFu);
    Edid[11] = (BYTE)(((PrefH >> 4) & 0x7Fu) | 0x80u);
    /* Physical size in cm */
    Edid[21] = (BYTE)((WidthMm + 5u) / 10u);
    Edid[22] = (BYTE)((HeightMm + 5u) / 10u);

    /* Descriptor 1 (offset 54): Preferred hardware timing from dcpext0 */
    WriteEdidDtd(&Edid[54], PrefW, PrefH, PrefFps, WidthMm, HeightMm);

    /* Descriptor 2 (offset 72): Monitor Range Limits reflecting live HwModes[] */
    Edid[72] = 0x00; Edid[73] = 0x00; Edid[74] = 0x00; Edid[75] = 0xFD; Edid[76] = 0x00;
    Edid[77] = (BYTE)MinHz;
    Edid[78] = (BYTE)MaxHz;
    Edid[79] = 30u;  /* Min H-rate kHz */
    Edid[80] = 255u; /* Max H-rate kHz */
    Edid[81] = 255u; /* Max pixel clock 2550 MHz (supports 4K 120/144Hz+) */
    Edid[82] = 0x00; Edid[83] = 0x0A;
    memset(&Edid[84], 0x20, 6);

    /* Descriptor 3 (offset 90): Monitor Name ("Apple DP Ext" / "Display 2") */
    Edid[90] = 0x00; Edid[91] = 0x00; Edid[92] = 0x00; Edid[93] = 0xFC; Edid[94] = 0x00;
    {
        const char *Name = (MaxW >= 3840u) ? "DP Ext 4K\n   " : "Display 2\n   ";
        memcpy(&Edid[95], Name, 13);
    }

    /* Descriptor 4 (offset 108): dynamically discovered internal panel DTD so Duplicate/Clone works on any Mac */
    {
        UINT32 CloneW = (ACtx->CloneWidth >= 640u && ACtx->CloneWidth <= 4095u) ? ACtx->CloneWidth : 2560u;
        UINT32 CloneH = (ACtx->CloneHeight >= 480u && ACtx->CloneHeight <= 4095u) ? ACtx->CloneHeight : 1664u;
        UINT32 CloneHz = (ACtx->CloneFpsDen != 0u)
            ? RoundDivU32(ACtx->CloneFpsNum, ACtx->CloneFpsDen)
            : 60u;
        if (CloneHz < 24u || CloneHz > 240u) CloneHz = 60u;
        WriteEdidDtd(&Edid[108], CloneW, CloneH, CloneHz, WidthMm, HeightMm);
    }

    /* Recompute EDID 1.4 checksum */
    for (i = 0; i < 127u; i++) {
        Sum = (BYTE)(Sum + Edid[i]);
    }
    Edid[127] = (BYTE)(0u - Sum);
}



static VOID QueryHardwareMode(_Inout_ PIDD_ADAPTER_CTX Ctx)
{
    HANDLE h = CreateFileA(APPLE_DISPEXT_WIN32_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    Ctx->ActiveWidth  = 1920u;
    Ctx->ActiveHeight = 1080u;
    Ctx->ActiveFps    = 60u;
    Ctx->HwModeCount  = 0u;
    if (h != INVALID_HANDLE_VALUE) {
        APPLE_DISPEXT_STATUS st;
        DWORD br = 0;
        memset(&st, 0, sizeof(st));
        if (DeviceIoControl(h, IOCTL_APPLE_DISPEXT_GET_STATUS, NULL, 0, &st, sizeof(st), &br, NULL)) {
            if (st.ActiveWidth >= 640u && st.ActiveHeight >= 480u) {
                Ctx->ActiveWidth  = st.ActiveWidth;
                Ctx->ActiveHeight = st.ActiveHeight;
                Ctx->ActiveFps    = (st.ActiveFps >= 24u) ? st.ActiveFps : 60u;
            }
            if (st.TimingModeCount > 0u) {
                UINT32 cnt = (st.TimingModeCount > APPLE_DISPEXT_MAX_MODES) ? APPLE_DISPEXT_MAX_MODES : st.TimingModeCount;
                memcpy(Ctx->HwModes, st.Modes, sizeof(APPLE_DISPEXT_TIMING_MODE) * cnt);
                Ctx->HwModeCount = cnt;
                memcpy(g_HwModes, st.Modes, sizeof(APPLE_DISPEXT_TIMING_MODE) * cnt);
                g_HwModeCount = cnt;
            }
        }
        CloseHandle(h);
    }
    g_ActiveWidth  = Ctx->ActiveWidth;
    g_ActiveHeight = Ctx->ActiveHeight;
    g_ActiveFps    = Ctx->ActiveFps;
    QueryInternalPanelMode(Ctx);
}

static VOID HwModeToRational(UINT16 FpsInt, UINT16 FpsFrac, _Out_ UINT32 *Num, _Out_ UINT32 *Den)
{
    if (FpsInt == 59u && FpsFrac > 50000u) {
        *Num = 60000u; *Den = 1001u;
    } else if (FpsInt == 29u && FpsFrac > 50000u) {
        *Num = 30000u; *Den = 1001u;
    } else if (FpsInt == 23u && FpsFrac > 50000u) {
        *Num = 24000u; *Den = 1001u;
    } else {
        UINT32 hz = (UINT32)FpsInt + ((FpsFrac >= 32768u) ? 1u : 0u);
        if (hz < 24u) hz = 60u;
        *Num = hz; *Den = 1u;
    }
}

static VOID FillSignalInfoRational(
    _Out_ DISPLAYCONFIG_VIDEO_SIGNAL_INFO *Sig,
    UINT32 W, UINT32 H, UINT32 FpsNum, UINT32 FpsDen, UINT32 VSyncDiv)
{
    UINT32 DenSafe = (FpsDen != 0u) ? FpsDen : 1u;
    UINT32 FpsApprox = RoundDivU32(FpsNum, DenSafe);
    UINT64 hNum = (UINT64)FpsNum * (UINT64)H;
    UINT64 hDen = (UINT64)DenSafe;
    while (hNum > 0xFFFFFFFFULL && hDen > 1ULL) {
        hNum >>= 1;
        hDen >>= 1;
    }
    if (hNum > 0xFFFFFFFFULL) {
        hNum = (UINT64)(FpsApprox ? FpsApprox : 60u) * (UINT64)H;
        hDen = 1ULL;
    }
    memset(Sig, 0, sizeof(*Sig));
    Sig->totalSize.cx = W;
    Sig->totalSize.cy = H;
    Sig->activeSize.cx = W;
    Sig->activeSize.cy = H;
    Sig->AdditionalSignalInfo.vSyncFreqDivider = VSyncDiv;
    Sig->AdditionalSignalInfo.videoStandard = 255;
    Sig->vSyncFreq.Numerator = FpsNum;
    Sig->vSyncFreq.Denominator = DenSafe;
    Sig->hSyncFreq.Numerator = (UINT32)hNum;
    Sig->hSyncFreq.Denominator = (UINT32)(hDen ? hDen : 1ULL);
    Sig->pixelRate = (UINT64)(FpsApprox ? FpsApprox : 60u) * (UINT64)W * (UINT64)H;
    Sig->scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
}

static VOID FillSignalInfo(_Out_ DISPLAYCONFIG_VIDEO_SIGNAL_INFO *Sig, UINT32 W, UINT32 H, UINT32 Fps, UINT32 VSyncDiv)
{
    FillSignalInfoRational(Sig, W, H, Fps, 1u, VSyncDiv);
}

typedef struct _IDD_KMT_ADAPTERINFO {
    UINT32 hAdapter;
    LUID   AdapterLuid;
    UINT32 NumOfSources;
    INT32  bPrecisePresentRegionsPreferred;
} IDD_KMT_ADAPTERINFO;

typedef struct _IDD_KMT_ENUMADAPTERS2 {
    UINT32               NumAdapters;
    IDD_KMT_ADAPTERINFO *pAdapters;
} IDD_KMT_ENUMADAPTERS2;

typedef struct _IDD_KMT_QUERYADAPTERINFO {
    UINT32 hAdapter;
    UINT32 Type;
    VOID  *pPrivateDriverData;
    UINT32 PrivateDriverDataSize;
} IDD_KMT_QUERYADAPTERINFO;

typedef struct _IDD_KMT_CLOSEADAPTER {
    UINT32 hAdapter;
} IDD_KMT_CLOSEADAPTER;

typedef LONG (WINAPI *PFN_D3DKMTEnumAdapters2)(IDD_KMT_ENUMADAPTERS2 *);
typedef LONG (WINAPI *PFN_D3DKMTQueryAdapterInfo)(IDD_KMT_QUERYADAPTERINFO *);
typedef LONG (WINAPI *PFN_D3DKMTCloseAdapter)(IDD_KMT_CLOSEADAPTER *);

/*
 * Discover a real hardware render GPU LUID via D3DKMTEnumAdapters2 +
 * KMTQAITYPE_ADAPTERTYPE (15). Unlike DXGI EnumAdapters1, this explicitly
 * excludes display-only / IndirectDisplayDevice adapters (e.g. our own
 * IndirectKmd adapter) and software adapters (WARP).
 */
static BOOL FindHardwareAdapterLuid(_Out_ LUID *OutLuid)
{
    HMODULE hGdi;
    PFN_D3DKMTEnumAdapters2 pEnum;
    PFN_D3DKMTQueryAdapterInfo pQuery;
    PFN_D3DKMTCloseAdapter pClose;
    IDD_KMT_ENUMADAPTERS2 EnumInfo;
    IDD_KMT_ADAPTERINFO *Infos = NULL;
    UINT32 i;
    BOOL Found = FALSE;

    OutLuid->LowPart = 0;
    OutLuid->HighPart = 0;

    hGdi = LoadLibraryA("gdi32.dll");
    if (hGdi == NULL) {
        return FALSE;
    }
    pEnum  = (PFN_D3DKMTEnumAdapters2)(void *)GetProcAddress(hGdi, "D3DKMTEnumAdapters2");
    pQuery = (PFN_D3DKMTQueryAdapterInfo)(void *)GetProcAddress(hGdi, "D3DKMTQueryAdapterInfo");
    pClose = (PFN_D3DKMTCloseAdapter)(void *)GetProcAddress(hGdi, "D3DKMTCloseAdapter");
    if (pEnum == NULL || pQuery == NULL || pClose == NULL) {
        FreeLibrary(hGdi);
        return FALSE;
    }

    memset(&EnumInfo, 0, sizeof(EnumInfo));
    if (pEnum(&EnumInfo) < 0 || EnumInfo.NumAdapters == 0u || EnumInfo.NumAdapters > 64u) {
        FreeLibrary(hGdi);
        return FALSE;
    }

    Infos = (IDD_KMT_ADAPTERINFO *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(IDD_KMT_ADAPTERINFO) * EnumInfo.NumAdapters);
    if (Infos == NULL) {
        FreeLibrary(hGdi);
        return FALSE;
    }

    EnumInfo.pAdapters = Infos;
    if (pEnum(&EnumInfo) >= 0) {
        for (i = 0u; i < EnumInfo.NumAdapters; i++) {
            UINT32 TypeVal = 0u;
            IDD_KMT_QUERYADAPTERINFO Q;
            LONG qst;

            memset(&Q, 0, sizeof(Q));
            Q.hAdapter = Infos[i].hAdapter;
            Q.Type = 15u; /* KMTQAITYPE_ADAPTERTYPE */
            Q.pPrivateDriverData = &TypeVal;
            Q.PrivateDriverDataSize = sizeof(TypeVal);
            qst = pQuery(&Q);

            /* Require RenderSupported (bit 0) and exclude SoftwareDevice (bit 2)
             * and IndirectDisplayDevice (bit 6). */
            if (!Found && qst >= 0 &&
                (TypeVal & 0x01u) != 0u &&
                (TypeVal & 0x04u) == 0u &&
                (TypeVal & 0x40u) == 0u) {
                *OutLuid = Infos[i].AdapterLuid;
                Found = TRUE;
            }
        }
        for (i = 0u; i < EnumInfo.NumAdapters; i++) {
            if (Infos[i].hAdapter != 0u) {
                IDD_KMT_CLOSEADAPTER Ca;
                Ca.hAdapter = Infos[i].hAdapter;
                pClose(&Ca);
            }
        }
    }

    HeapFree(GetProcessHeap(), 0, Infos);
    FreeLibrary(hGdi);
    return Found;
}

static BOOL FindWarpAdapterLuid(_Out_ LUID *OutLuid)
{
    IDXGIFactory2 *Factory = NULL;
    IDXGIAdapter1 *Adapter = NULL;
    UINT i;
    BOOL Found = FALSE;

    OutLuid->LowPart = 0;
    OutLuid->HighPart = 0;

    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&Factory))) {
        return FALSE;
    }

    for (i = 0; ; i++) {
        DXGI_ADAPTER_DESC1 Desc;
        if (FAILED(IDXGIFactory2_EnumAdapters1(Factory, i, &Adapter))) {
            break;
        }
        memset(&Desc, 0, sizeof(Desc));
        IDXGIAdapter1_GetDesc1(Adapter, &Desc);
        if ((Desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
            *OutLuid = Desc.AdapterLuid;
            Found = TRUE;
            IDXGIAdapter1_Release(Adapter);
            break;
        }
        IDXGIAdapter1_Release(Adapter);
    }

    IDXGIFactory2_Release(Factory);
    return Found;
}

static HRESULT CreateD3dDeviceForLuid(LUID AdapterLuid, ID3D11Device **OutDev, ID3D11DeviceContext **OutCtx)
{
    IDXGIFactory2 *Factory = NULL;
    IDXGIAdapter1 *Adapter = NULL;
    HRESULT hr;
    UINT i;

    *OutDev = NULL;
    *OutCtx = NULL;

    hr = CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&Factory);
    if (FAILED(hr)) return hr;

    for (i = 0; ; i++) {
        DXGI_ADAPTER_DESC1 Desc;
        hr = IDXGIFactory2_EnumAdapters1(Factory, i, &Adapter);
        if (FAILED(hr)) break;
        memset(&Desc, 0, sizeof(Desc));
        IDXGIAdapter1_GetDesc1(Adapter, &Desc);
        if (Desc.AdapterLuid.LowPart == AdapterLuid.LowPart &&
            Desc.AdapterLuid.HighPart == AdapterLuid.HighPart) {
            break;
        }
        IDXGIAdapter1_Release(Adapter);
        Adapter = NULL;
    }

    if (Adapter != NULL) {
        D3D_FEATURE_LEVEL Fl;
        hr = D3D11CreateDevice(
            (IDXGIAdapter *)Adapter,
            D3D_DRIVER_TYPE_UNKNOWN,
            NULL,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            NULL, 0,
            D3D11_SDK_VERSION,
            OutDev, &Fl, OutCtx);
        IDXGIAdapter1_Release(Adapter);
    } else {
        D3D_FEATURE_LEVEL Fl;
        hr = D3D11CreateDevice(
            NULL,
            D3D_DRIVER_TYPE_HARDWARE,
            NULL,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            NULL, 0,
            D3D11_SDK_VERSION,
            OutDev, &Fl, OutCtx);
    }

    IDXGIFactory2_Release(Factory);
    return hr;
}

static VOID SendBlankFrame(_In_opt_ HANDLE ExistingHandle)
{
    HANDLE h = ExistingHandle;
    BOOL CloseMe = FALSE;
    if (h == NULL || h == INVALID_HANDLE_VALUE) {
        h = CreateFileA(
            APPLE_DISPEXT_WIN32_DEVICE_NAME,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            NULL, OPEN_EXISTING, 0, NULL);
        CloseMe = TRUE;
    }
    if (h != INVALID_HANDLE_VALUE) {
        APPLE_DISPEXT_PRESENT_REQ Req;
        DWORD br = 0;
        memset(&Req, 0, sizeof(Req));
        Req.Flags = APPLE_DISPEXT_PRESENT_FLAG_BLANK;
        DeviceIoControl(h, IOCTL_APPLE_DISPEXT_PRESENT_FRAME, &Req, sizeof(Req), NULL, 0, &br, NULL);
        if (CloseMe) CloseHandle(h);
    }
}

static VOID ScaleBgraAspectFit(
    _In_ const UINT8 *Src, UINT32 SrcW, UINT32 SrcH, UINT32 SrcPitch,
    _Out_ UINT8 *Dst, UINT32 DstW, UINT32 DstH)
{
    UINT32 dstStride = DstW * 4u;
    UINT32 fitW, fitH, offX, offY, y, x;

    /* Clear letterbox/pillarbox margins to opaque black */
    for (y = 0; y < DstH; y++) {
        UINT32 *Row = (UINT32 *)(Dst + (size_t)y * dstStride);
        for (x = 0; x < DstW; x++) Row[x] = 0xFF000000u;
    }

    if (SrcW == 0u || SrcH == 0u || DstW == 0u || DstH == 0u) return;

    if ((UINT64)SrcW * DstH >= (UINT64)DstW * SrcH) {
        fitW = DstW;
        fitH = (UINT32)(((UINT64)DstW * SrcH) / SrcW);
    } else {
        fitH = DstH;
        fitW = (UINT32)(((UINT64)DstH * SrcW) / SrcH);
    }
    if (fitW == 0u) fitW = 1u;
    if (fitH == 0u) fitH = 1u;
    offX = (DstW - fitW) / 2u;
    offY = (DstH - fitH) / 2u;

    for (y = 0; y < fitH; y++) {
        UINT64 fy = ((UINT64)y * ((UINT64)SrcH << 8)) / fitH;
        UINT32 sy0 = (UINT32)(fy >> 8);
        UINT32 sy1 = (sy0 + 1u < SrcH) ? (sy0 + 1u) : (SrcH - 1u);
        UINT32 wy = (UINT32)(fy & 0xFFu);
        UINT32 iwy = 256u - wy;
        const UINT32 *sRow0 = (const UINT32 *)(Src + (size_t)sy0 * SrcPitch);
        const UINT32 *sRow1 = (const UINT32 *)(Src + (size_t)sy1 * SrcPitch);
        UINT32 *dRow = (UINT32 *)(Dst + (size_t)(y + offY) * dstStride) + offX;
        for (x = 0; x < fitW; x++) {
            UINT64 fx = ((UINT64)x * ((UINT64)SrcW << 8)) / fitW;
            UINT32 sx0 = (UINT32)(fx >> 8);
            UINT32 sx1 = (sx0 + 1u < SrcW) ? (sx0 + 1u) : (SrcW - 1u);
            UINT32 wx = (UINT32)(fx & 0xFFu);
            UINT32 iwx = 256u - wx;
            UINT32 p00 = sRow0[sx0], p01 = sRow0[sx1];
            UINT32 p10 = sRow1[sx0], p11 = sRow1[sx1];
            UINT32 rb0 = ((((p00 & 0x00FF00FFu) * iwx) + ((p01 & 0x00FF00FFu) * wx)) >> 8) & 0x00FF00FFu;
            UINT32 rb1 = ((((p10 & 0x00FF00FFu) * iwx) + ((p11 & 0x00FF00FFu) * wx)) >> 8) & 0x00FF00FFu;
            UINT32 rb  = (((rb0 * iwy) + (rb1 * wy)) >> 8) & 0x00FF00FFu;
            UINT32 g0  = ((((p00 & 0x0000FF00u) * iwx) + ((p01 & 0x0000FF00u) * wx)) >> 8) & 0x0000FF00u;
            UINT32 g1  = ((((p10 & 0x0000FF00u) * iwx) + ((p11 & 0x0000FF00u) * wx)) >> 8) & 0x0000FF00u;
            UINT32 g   = (((g0 * iwy) + (g1 * wy)) >> 8) & 0x0000FF00u;
            dRow[x] = 0xFF000000u | rb | g;
        }
    }
}

static DWORD WINAPI SwapChainThreadProc(LPVOID Param)
{
    PIDD_MONITOR_CTX MCtx = (PIDD_MONITOR_CTX)Param;
    HANDLE WaitHandles[2] = { MCtx->StopEvent, MCtx->AvailableEvent };
    UINT32 ConsecMapFail = 0u;

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    MCtx->DispExtHandle = CreateFileA(
        APPLE_DISPEXT_WIN32_DEVICE_NAME,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING, 0, NULL);
    IddTraceHex("SwapThread: CreateFileA err=", (MCtx->DispExtHandle == INVALID_HANDLE_VALUE) ? GetLastError() : 0);

    for (;;) {
        DWORD w = WaitForMultipleObjects(2, WaitHandles, FALSE, 100);
        if (w == WAIT_OBJECT_0) {
            break;
        }
        if (w != WAIT_OBJECT_0 + 1) {
            continue;
        }

        for (;;) {
            IDARG_OUT_RELEASEANDACQUIREBUFFER AcqOut;
            memset(&AcqOut, 0, sizeof(AcqOut));
            HRESULT hr = IddCxSwapChainReleaseAndAcquireBuffer(MCtx->SwapChain, &AcqOut);
            if (hr == E_PENDING) {
                break;
            }
            if (FAILED(hr)) {
                IddTraceHex("SwapThread: Acquire FAILED=", (UINT32)hr);
                break;
            }
            static UINT32 sLoggedFrames = 0;
            if (sLoggedFrames < 3) {
                sLoggedFrames++;
                IddTraceHex("SwapThread: Frame #", sLoggedFrames);
            }

            if (AcqOut.MetaData.pSurface != NULL && MCtx->D3dDevice != NULL && MCtx->D3dCtx != NULL) {
                ID3D11Texture2D *SrcTex = NULL;
                if (SUCCEEDED(IDXGIResource_QueryInterface(AcqOut.MetaData.pSurface, &IID_ID3D11Texture2D, (void **)&SrcTex))) {
                    D3D11_TEXTURE2D_DESC Desc;
                    ID3D11Texture2D_GetDesc(SrcTex, &Desc);

                    if (MCtx->StagingTex == NULL ||
                        MCtx->StagingW != Desc.Width ||
                        MCtx->StagingH != Desc.Height ||
                        MCtx->StagingFmt != Desc.Format) {
                        if (MCtx->StagingTex != NULL) {
                            ID3D11Texture2D_Release(MCtx->StagingTex);
                            MCtx->StagingTex = NULL;
                        }
                        D3D11_TEXTURE2D_DESC SDesc = Desc;
                        SDesc.Usage = D3D11_USAGE_STAGING;
                        SDesc.BindFlags = 0;
                        SDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        SDesc.MiscFlags = 0;
                        SDesc.MipLevels = 1;
                        SDesc.ArraySize = 1;
                        if (SUCCEEDED(ID3D11Device_CreateTexture2D(MCtx->D3dDevice, &SDesc, NULL, &MCtx->StagingTex))) {
                            MCtx->StagingW = Desc.Width;
                            MCtx->StagingH = Desc.Height;
                            MCtx->StagingFmt = Desc.Format;
                        }
                    }

                    /* Complete CopyResource -> Map(D3D11_MAP_READ) BEFORE releasing
                     * SrcTex and signaling IddCxSwapChainFinishedProcessingFrame so
                     * DWM cannot overwrite SrcTex mid-copy during rapid animations. */
                    {
                        D3D11_MAPPED_SUBRESOURCE Mapped;
                        BOOL MappedOk = FALSE;
                        if (MCtx->StagingTex != NULL) {
                            ID3D11DeviceContext_CopyResource(
                                MCtx->D3dCtx,
                                (ID3D11Resource *)MCtx->StagingTex,
                                (ID3D11Resource *)SrcTex);
                            MappedOk = SUCCEEDED(ID3D11DeviceContext_Map(
                                MCtx->D3dCtx,
                                (ID3D11Resource *)MCtx->StagingTex,
                                0, D3D11_MAP_READ, 0, &Mapped));
                        }
                        ID3D11Texture2D_Release(SrcTex);
                        IddCxSwapChainFinishedProcessingFrame(MCtx->SwapChain);

                        if (!MappedOk) {
                            ConsecMapFail++;
                            if (MCtx->UsingHardwareGpu && ConsecMapFail == 3u) {
                                LUID WarpLuid;
                                if (FindWarpAdapterLuid(&WarpLuid)) {
                                    IDARG_IN_ADAPTERSETRENDERADAPTER SetRender;
                                    memset(&SetRender, 0, sizeof(SetRender));
                                    SetRender.PreferredRenderAdapter = WarpLuid;
                                    InterlockedExchange(&g_ForceWarpFallback, 1);
                                    IddCxAdapterSetRenderAdapter(MCtx->AdapterCtx->Adapter, &SetRender);
                                }
                            }
                        } else {
                            ConsecMapFail = 0u;
                            if (MCtx->DispExtHandle == INVALID_HANDLE_VALUE) {
                                MCtx->DispExtHandle = CreateFileA(
                                    APPLE_DISPEXT_WIN32_DEVICE_NAME,
                                    GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    NULL, OPEN_EXISTING, 0, NULL);
                            }
                            if (MCtx->DispExtHandle != INVALID_HANDLE_VALUE) {
                                UINT32 DstW = (UINT32)InterlockedCompareExchange(
                                    (volatile LONG *)&MCtx->AdapterCtx->ActiveWidth, 0, 0);
                                UINT32 DstH = (UINT32)InterlockedCompareExchange(
                                    (volatile LONG *)&MCtx->AdapterCtx->ActiveHeight, 0, 0);
                                APPLE_DISPEXT_PRESENT_REQ Req;
                                DWORD br = 0;

                                if (Desc.Width == DstW && Desc.Height == DstH) {
                                    Req.Width  = Desc.Width;
                                    Req.Height = Desc.Height;
                                    Req.Pitch  = Mapped.RowPitch;
                                    Req.Flags  = 0;
                                    DeviceIoControl(
                                        MCtx->DispExtHandle,
                                        IOCTL_APPLE_DISPEXT_PRESENT_FRAME,
                                        &Req, sizeof(Req),
                                        Mapped.pData, Mapped.RowPitch * Desc.Height,
                                        &br, NULL);
                                } else if (DstW >= 640u && DstH >= 480u) {
                                    UINT32 Needed = DstW * DstH * 4u;
                                    if (MCtx->ScaleBuf == NULL || MCtx->ScaleBufBytes < Needed) {
                                        if (MCtx->ScaleBuf != NULL) {
                                            HeapFree(GetProcessHeap(), 0, MCtx->ScaleBuf);
                                        }
                                        MCtx->ScaleBuf = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, Needed);
                                        MCtx->ScaleBufBytes = (MCtx->ScaleBuf != NULL) ? Needed : 0u;
                                    }
                                    if (MCtx->ScaleBuf != NULL) {
                                        ScaleBgraAspectFit(
                                            (const UINT8 *)Mapped.pData, Desc.Width, Desc.Height, Mapped.RowPitch,
                                            MCtx->ScaleBuf, DstW, DstH);
                                        Req.Width  = DstW;
                                        Req.Height = DstH;
                                        Req.Pitch  = DstW * 4u;
                                        Req.Flags  = 0;
                                        DeviceIoControl(
                                            MCtx->DispExtHandle,
                                            IOCTL_APPLE_DISPEXT_PRESENT_FRAME,
                                            &Req, sizeof(Req),
                                            MCtx->ScaleBuf, Needed,
                                            &br, NULL);
                                    }
                                }
                            }
                            ID3D11DeviceContext_Unmap(MCtx->D3dCtx, (ID3D11Resource *)MCtx->StagingTex, 0);
                        }
                    }
                    continue;
                }
            }

            IddCxSwapChainFinishedProcessingFrame(MCtx->SwapChain);
        }
    }

    if (MCtx->DispExtHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(MCtx->DispExtHandle);
        MCtx->DispExtHandle = INVALID_HANDLE_VALUE;
    }
    return 0;
}

static NTSTATUS CreateAndArriveMonitor(_Inout_ PIDD_ADAPTER_CTX ACtx)
{
    WDF_OBJECT_ATTRIBUTES Attr;
    IDDCX_MONITOR_INFO MonInfo;
    IDARG_IN_MONITORCREATE MonCreate;
    IDARG_OUT_MONITORCREATE MonOut;
    IDARG_OUT_MONITORARRIVAL ArrOut;
    PIDD_MONITOR_CTX MCtx;
    NTSTATUS Status;

    if (ACtx->Monitor != NULL) {
        return STATUS_SUCCESS;
    }

    QueryHardwareMode(ACtx);

    memset(&MonInfo, 0, sizeof(MonInfo));
    MonInfo.Size = sizeof(MonInfo);
    MonInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL;
    MonInfo.ConnectorIndex = 0;
    MonInfo.MonitorDescription.Size = sizeof(MonInfo.MonitorDescription);
    BuildDynamicEdid(ACtx, ACtx->DynamicEdid);
    MonInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    MonInfo.MonitorDescription.DataSize = sizeof(ACtx->DynamicEdid);
    MonInfo.MonitorDescription.pData = (PVOID)ACtx->DynamicEdid;
    /* Deterministic ContainerID so Windows remembers Win+P layout across reboots */
    static const GUID kMonitorContainerId = {
        0xA8181D00u, 0x5054u, 0x414Cu, { 0x54, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 }
    };
    MonInfo.MonitorContainerId = kMonitorContainerId;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IDD_MONITOR_CTX);
    memset(&MonCreate, 0, sizeof(MonCreate));
    MonCreate.ObjectAttributes = &Attr;
    MonCreate.pMonitorInfo = &MonInfo;

    memset(&MonOut, 0, sizeof(MonOut));
    Status = IddCxMonitorCreate(ACtx->Adapter, &MonCreate, &MonOut);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    ACtx->Monitor = MonOut.MonitorObject;
    MCtx = IddGetMonitorCtx(MonOut.MonitorObject);
    memset(MCtx, 0, sizeof(*MCtx));
    MCtx->AdapterCtx = ACtx;
    MCtx->DispExtHandle = INVALID_HANDLE_VALUE;

    memset(&ArrOut, 0, sizeof(ArrOut));
    Status = IddCxMonitorArrival(MonOut.MonitorObject, &ArrOut);
    if (!NT_SUCCESS(Status)) {
        ACtx->Monitor = NULL;
    }
    return Status;
}

static BOOL IsExternalDisplayStreamingHandle(_Inout_ HANDLE *pHandle)
{
    APPLE_DISPEXT_STATUS st;
    DWORD br = 0;
    if (*pHandle == INVALID_HANDLE_VALUE) {
        *pHandle = CreateFileA(
            APPLE_DISPEXT_WIN32_DEVICE_NAME,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            NULL, OPEN_EXISTING, 0, NULL);
        if (*pHandle == INVALID_HANDLE_VALUE) {
            return FALSE;
        }
    }
    memset(&st, 0, sizeof(st));
    if (!DeviceIoControl(*pHandle, IOCTL_APPLE_DISPEXT_GET_STATUS, NULL, 0, &st, sizeof(st), &br, NULL)) {
        CloseHandle(*pHandle);
        *pHandle = INVALID_HANDLE_VALUE;
        return FALSE;
    }
    return (st.State == APPLE_DISPEXT_STATE_STREAMING && st.Hpd != 0u) ? TRUE : FALSE;
}

static BOOL IsExternalDisplayStreaming(void)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    BOOL Streaming = IsExternalDisplayStreamingHandle(&h);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    return Streaming;
}

static DWORD WINAPI HotplugThreadProc(LPVOID Param)
{
    PIDD_ADAPTER_CTX ACtx = (PIDD_ADAPTER_CTX)Param;
    HANDLE hDev = INVALID_HANDLE_VALUE;
    while (WaitForSingleObject(ACtx->HotplugStopEvent, 20) == WAIT_TIMEOUT) {
        BOOL Online = IsExternalDisplayStreamingHandle(&hDev);
        if (Online && ACtx->Monitor == NULL) {
            (VOID)CreateAndArriveMonitor(ACtx);
        } else if (!Online && ACtx->Monitor != NULL) {
            IDDCX_MONITOR OldMon = ACtx->Monitor;
            ACtx->Monitor = NULL;
            (VOID)IddCxMonitorDeparture(OldMon);
        }
    }
    if (hDev != INVALID_HANDLE_VALUE) {
        CloseHandle(hDev);
    }
    return 0;
}

static VOID StartHotplugThread(_Inout_ PIDD_ADAPTER_CTX ACtx)
{
    if (ACtx == NULL || ACtx->HotplugThread != NULL) {
        return;
    }
    if (ACtx->HotplugStopEvent == NULL) {
        ACtx->HotplugStopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    } else {
        ResetEvent(ACtx->HotplugStopEvent);
    }
    if (ACtx->HotplugStopEvent != NULL) {
        ACtx->HotplugThread = CreateThread(NULL, 0, HotplugThreadProc, ACtx, 0, NULL);
    }
}

static NTSTATUS IddEvtAdapterInitFinished(
    _In_ IDDCX_ADAPTER AdapterObject,
    _In_ const IDARG_IN_ADAPTER_INIT_FINISHED *pInArgs)
{
    PIDD_ADAPTER_CTX ACtx;

    if (!NT_SUCCESS(pInArgs->AdapterInitStatus)) {
        return pInArgs->AdapterInitStatus;
    }

    ACtx = IddGetAdapterCtx(AdapterObject);

    {
        LUID PrefLuid;
        BOOL HavePref = FALSE;
        if (InterlockedCompareExchange(&g_ForceWarpFallback, 0, 0) == 0 &&
            FindHardwareAdapterLuid(&PrefLuid)) {
            IddTraceHex("AdapterInitFinished: prefer HW LUID.Low=", PrefLuid.LowPart);
            HavePref = TRUE;
        } else if (FindWarpAdapterLuid(&PrefLuid)) {
            IddTraceHex("AdapterInitFinished: prefer WARP LUID.Low=", PrefLuid.LowPart);
            HavePref = TRUE;
        }
        if (HavePref) {
            IDARG_IN_ADAPTERSETRENDERADAPTER SetRender;
            memset(&SetRender, 0, sizeof(SetRender));
            SetRender.PreferredRenderAdapter = PrefLuid;
            IddCxAdapterSetRenderAdapter(AdapterObject, &SetRender);
        }
    }

    if (IsExternalDisplayStreaming()) {
        (VOID)CreateAndArriveMonitor(ACtx);
    }

    StartHotplugThread(ACtx);
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtAdapterCommitModes(
    _In_ IDDCX_ADAPTER AdapterObject,
    _In_ const IDARG_IN_COMMITMODES *pInArgs)
{
    PIDD_ADAPTER_CTX ACtx = IddGetAdapterCtx(AdapterObject);
    UINT32 i;

    for (i = 0; i < pInArgs->PathCount; i++) {
        const IDDCX_PATH *P = &pInArgs->pPaths[i];
        if ((P->Flags & IDDCX_PATH_FLAGS_ACTIVE) != 0) {
            UINT32 W = P->TargetVideoSignalInfo.activeSize.cx;
            UINT32 H = P->TargetVideoSignalInfo.activeSize.cy;
            UINT32 Num = P->TargetVideoSignalInfo.vSyncFreq.Numerator;
            UINT32 Den = P->TargetVideoSignalInfo.vSyncFreq.Denominator;
            UINT32 FpsInt = (Den != 0u) ? RoundDivU32(Num, Den) : 60u;
            if (W >= 640u && H >= 480u && FpsInt >= 24u) {
                HANDLE h = CreateFileA(
                    APPLE_DISPEXT_WIN32_DEVICE_NAME,
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0, NULL);
                if (h == INVALID_HANDLE_VALUE) {
                    return STATUS_DEVICE_NOT_CONNECTED;
                }
                {
                    APPLE_DISPEXT_SET_MODE_REQ Req;
                    DWORD br = 0;
                    BOOL Ok;
                    Req.Width = W;
                    Req.Height = H;
                    Req.FpsInt = FpsInt;
                    Ok = DeviceIoControl(h, IOCTL_APPLE_DISPEXT_SET_MODE, &Req, sizeof(Req), NULL, 0, &br, NULL);
                    DWORD Err = Ok ? ERROR_SUCCESS : GetLastError();
                    CloseHandle(h);
                    if (!Ok) {
                        /*
                         * Windows Duplicate/Clone can request the internal panel resolution
                         * (e.g. 2560x1664) which the external sink does not expose natively.
                         * Keep the monitor active if dcpext is still streaming and let
                         * SwapChainThreadProc aspect-fit scale into the active scanout mode.
                         */
                        if (Err == ERROR_NOT_SUPPORTED && IsExternalDisplayStreaming()) {
                            continue;
                        }
                        return STATUS_DEVICE_NOT_CONNECTED;
                    }
                    InterlockedExchange((volatile LONG *)&ACtx->ActiveWidth, (LONG)W);
                    InterlockedExchange((volatile LONG *)&ACtx->ActiveHeight, (LONG)H);
                    InterlockedExchange((volatile LONG *)&ACtx->ActiveFps, (LONG)FpsInt);
                }
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtParseMonitorDescription(
    _In_ const IDARG_IN_PARSEMONITORDESCRIPTION *pInArgs,
    _Out_ IDARG_OUT_PARSEMONITORDESCRIPTION *pOutArgs)
{
    struct { UINT32 W; UINT32 H; UINT32 Num; UINT32 Den; } List[APPLE_DISPEXT_MAX_MODES + 4u];
    UINT32 Total = 0u, i, j;

    /* Index 0: active hardware mode (preferred) */
    List[Total].W = g_ActiveWidth;
    List[Total].H = g_ActiveHeight;
    List[Total].Num = g_ActiveFps;
    List[Total].Den = 1u;
    Total++;

    /* Add every deduplicated real hardware resolution & refresh rate from dcpext */
    for (i = 0; i < g_HwModeCount && i < APPLE_DISPEXT_MAX_MODES && Total < APPLE_DISPEXT_MAX_MODES + 1u; i++) {
        UINT32 W = g_HwModes[i].Width;
        UINT32 H = g_HwModes[i].Height;
        UINT32 Num = 60u, Den = 1u;
        BOOL Dup = FALSE;
        if (!g_HwModes[i].Valid || W < 640u || H < 480u) continue;
        if ((UINT64)(((W * 4u) + 63u) & ~63u) * (UINT64)H > (36u * 1024u * 1024u)) continue;
        HwModeToRational(g_HwModes[i].FpsInt, g_HwModes[i].FpsFrac, &Num, &Den);
        for (j = 0; j < Total; j++) {
            if (List[j].W == W && List[j].H == H && List[j].Num == Num && List[j].Den == Den) {
                Dup = TRUE;
                break;
            }
        }
        if (!Dup) {
            List[Total].W = W;
            List[Total].H = H;
            List[Total].Num = Num;
            List[Total].Den = Den;
            Total++;
        }
    }

    /* Include dynamically discovered internal panel resolution & exact rational refresh for Duplicate/Clone */
    if (g_CloneWidth >= 640u && g_CloneHeight >= 480u) {
        UINT32 CloneHz = (g_CloneFpsDen != 0u)
            ? RoundDivU32(g_CloneFpsNum, g_CloneFpsDen)
            : 60u;
        BOOL DupInt = FALSE, DupRat = FALSE;
        if (CloneHz < 24u || CloneHz > 240u) CloneHz = 60u;
        for (j = 0; j < Total; j++) {
            if (List[j].W == g_CloneWidth && List[j].H == g_CloneHeight) {
                if (List[j].Num == CloneHz && List[j].Den == 1u) DupInt = TRUE;
                if (List[j].Num == g_CloneFpsNum && List[j].Den == g_CloneFpsDen) DupRat = TRUE;
            }
        }
        if (!DupInt && Total < ARRAYSIZE(List)) {
            List[Total].W = g_CloneWidth;
            List[Total].H = g_CloneHeight;
            List[Total].Num = CloneHz;
            List[Total].Den = 1u;
            Total++;
        }
        if (!DupRat && g_CloneFpsDen > 1u && Total < ARRAYSIZE(List)) {
            List[Total].W = g_CloneWidth;
            List[Total].H = g_CloneHeight;
            List[Total].Num = g_CloneFpsNum;
            List[Total].Den = g_CloneFpsDen;
            Total++;
        }
    }

    pOutArgs->MonitorModeBufferOutputCount = Total;
    if (pInArgs->MonitorModeBufferInputCount < Total) {
        return (pInArgs->MonitorModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    memset(&pInArgs->pMonitorModes[0], 0, sizeof(IDDCX_MONITOR_MODE) * Total);
    for (i = 0; i < Total; i++) {
        pInArgs->pMonitorModes[i].Size = sizeof(IDDCX_MONITOR_MODE);
        pInArgs->pMonitorModes[i].Origin = (i == 0u)
            ? IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR
            : IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
        FillSignalInfoRational(&pInArgs->pMonitorModes[i].MonitorVideoSignalInfo,
                               List[i].W, List[i].H, List[i].Num, List[i].Den, 0u);
    }
    pOutArgs->PreferredMonitorModeIdx = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtMonitorGetDefaultModes(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_GETDEFAULTDESCRIPTIONMODES *pInArgs,
    _Out_ IDARG_OUT_GETDEFAULTDESCRIPTIONMODES *pOutArgs)
{
    PIDD_MONITOR_CTX MCtx = IddGetMonitorCtx(MonitorObject);
    pOutArgs->DefaultMonitorModeBufferOutputCount = 1;
    if (pInArgs->DefaultMonitorModeBufferInputCount < 1) {
        return (pInArgs->DefaultMonitorModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    memset(&pInArgs->pDefaultMonitorModes[0], 0, sizeof(IDDCX_MONITOR_MODE));
    pInArgs->pDefaultMonitorModes[0].Size = sizeof(IDDCX_MONITOR_MODE);
    pInArgs->pDefaultMonitorModes[0].Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
    FillSignalInfo(&pInArgs->pDefaultMonitorModes[0].MonitorVideoSignalInfo,
                   MCtx->AdapterCtx->ActiveWidth, MCtx->AdapterCtx->ActiveHeight, MCtx->AdapterCtx->ActiveFps, 0u);
    pOutArgs->PreferredMonitorModeIdx = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtMonitorQueryTargetModes(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_QUERYTARGETMODES *pInArgs,
    _Out_ IDARG_OUT_QUERYTARGETMODES *pOutArgs)
{
    PIDD_MONITOR_CTX MCtx = IddGetMonitorCtx(MonitorObject);
    PIDD_ADAPTER_CTX ACtx = MCtx->AdapterCtx;
    struct { UINT32 W; UINT32 H; UINT32 Num; UINT32 Den; } List[APPLE_DISPEXT_MAX_MODES + 4u];
    UINT32 Total = 0u, i, j;

    /* Always start with the currently active hardware mode */
    List[Total].W = ACtx->ActiveWidth;
    List[Total].H = ACtx->ActiveHeight;
    List[Total].Num = ACtx->ActiveFps;
    List[Total].Den = 1u;
    Total++;

    /* Add every real hardware resolution & refresh rate reported by dcpext0 */
    for (i = 0; i < ACtx->HwModeCount && i < APPLE_DISPEXT_MAX_MODES && Total < APPLE_DISPEXT_MAX_MODES + 1u; i++) {
        UINT32 W = ACtx->HwModes[i].Width;
        UINT32 H = ACtx->HwModes[i].Height;
        UINT32 Num = 60u, Den = 1u;
        BOOL Dup = FALSE;
        if (!ACtx->HwModes[i].Valid || W < 640u || H < 480u) continue;
        if ((UINT64)(((W * 4u) + 63u) & ~63u) * (UINT64)H > (36u * 1024u * 1024u)) continue;
        HwModeToRational(ACtx->HwModes[i].FpsInt, ACtx->HwModes[i].FpsFrac, &Num, &Den);
        for (j = 0; j < Total; j++) {
            if (List[j].W == W && List[j].H == H && List[j].Num == Num && List[j].Den == Den) {
                Dup = TRUE;
                break;
            }
        }
        if (!Dup) {
            List[Total].W = W;
            List[Total].H = H;
            List[Total].Num = Num;
            List[Total].Den = Den;
            Total++;
        }
    }

    /* Include dynamically discovered internal panel resolution & exact rational refresh for Duplicate/Clone */
    if (ACtx->CloneWidth >= 640u && ACtx->CloneHeight >= 480u) {
        UINT32 CloneHz = (ACtx->CloneFpsDen != 0u)
            ? RoundDivU32(ACtx->CloneFpsNum, ACtx->CloneFpsDen)
            : 60u;
        BOOL DupInt = FALSE, DupRat = FALSE;
        if (CloneHz < 24u || CloneHz > 240u) CloneHz = 60u;
        for (j = 0; j < Total; j++) {
            if (List[j].W == ACtx->CloneWidth && List[j].H == ACtx->CloneHeight) {
                if (List[j].Num == CloneHz && List[j].Den == 1u) DupInt = TRUE;
                if (List[j].Num == ACtx->CloneFpsNum && List[j].Den == ACtx->CloneFpsDen) DupRat = TRUE;
            }
        }
        if (!DupInt && Total < ARRAYSIZE(List)) {
            List[Total].W = ACtx->CloneWidth;
            List[Total].H = ACtx->CloneHeight;
            List[Total].Num = CloneHz;
            List[Total].Den = 1u;
            Total++;
        }
        if (!DupRat && ACtx->CloneFpsDen > 1u && Total < ARRAYSIZE(List)) {
            List[Total].W = ACtx->CloneWidth;
            List[Total].H = ACtx->CloneHeight;
            List[Total].Num = ACtx->CloneFpsNum;
            List[Total].Den = ACtx->CloneFpsDen;
            Total++;
        }
    }

    pOutArgs->TargetModeBufferOutputCount = Total;
    if (pInArgs->TargetModeBufferInputCount < Total) {
        return (pInArgs->TargetModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    memset(&pInArgs->pTargetModes[0], 0, sizeof(IDDCX_TARGET_MODE) * Total);
    for (i = 0; i < Total; i++) {
        pInArgs->pTargetModes[i].Size = sizeof(IDDCX_TARGET_MODE);
        FillSignalInfoRational(&pInArgs->pTargetModes[i].TargetVideoSignalInfo.targetVideoSignalInfo,
                               List[i].W, List[i].H, List[i].Num, List[i].Den, 1u);
    }
    return STATUS_SUCCESS;
}

static VOID StopSwapChainLocked(_Inout_ PIDD_MONITOR_CTX MCtx)
{
    if (MCtx->StopEvent != NULL) {
        SetEvent(MCtx->StopEvent);
    }
    if (MCtx->ThreadHandle != NULL) {
        WaitForSingleObject(MCtx->ThreadHandle, 3000);
        CloseHandle(MCtx->ThreadHandle);
        MCtx->ThreadHandle = NULL;
    }
    if (MCtx->StopEvent != NULL) {
        CloseHandle(MCtx->StopEvent);
        MCtx->StopEvent = NULL;
    }
    if (MCtx->StagingTex != NULL) {
        ID3D11Texture2D_Release(MCtx->StagingTex);
        MCtx->StagingTex = NULL;
    }
    if (MCtx->D3dCtx != NULL) {
        ID3D11DeviceContext_Release(MCtx->D3dCtx);
        MCtx->D3dCtx = NULL;
    }
    if (MCtx->D3dDevice != NULL) {
        ID3D11Device_Release(MCtx->D3dDevice);
        MCtx->D3dDevice = NULL;
    }
    if (MCtx->ScaleBuf != NULL) {
        HeapFree(GetProcessHeap(), 0, MCtx->ScaleBuf);
        MCtx->ScaleBuf = NULL;
        MCtx->ScaleBufBytes = 0;
    }
    MCtx->SwapChain = NULL;
}

static NTSTATUS IddEvtMonitorAssignSwapChain(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_SETSWAPCHAIN *pInArgs)
{
    PIDD_MONITOR_CTX MCtx = IddGetMonitorCtx(MonitorObject);
    IDXGIDevice *DxgiDev = NULL;
    IDARG_IN_SWAPCHAINSETDEVICE SetDev;
    LUID WarpLuid;
    BOOL IsWarp = FALSE;
    HRESULT hr;

    IddTraceHex("AssignSwapChain: RenderLuid.Low=", pInArgs->RenderAdapterLuid.LowPart);
    StopSwapChainLocked(MCtx);

    memset(&WarpLuid, 0, sizeof(WarpLuid));
    if (FindWarpAdapterLuid(&WarpLuid) &&
        WarpLuid.LowPart == pInArgs->RenderAdapterLuid.LowPart &&
        WarpLuid.HighPart == pInArgs->RenderAdapterLuid.HighPart) {
        IsWarp = TRUE;
    }
    MCtx->RenderLuid = pInArgs->RenderAdapterLuid;
    MCtx->UsingHardwareGpu = !IsWarp;

    hr = CreateD3dDeviceForLuid(pInArgs->RenderAdapterLuid, &MCtx->D3dDevice, &MCtx->D3dCtx);
    IddTraceHex("AssignSwapChain: CreateD3d=", (UINT32)hr);
    if (FAILED(hr)) {
        if (!IsWarp && (WarpLuid.LowPart != 0 || WarpLuid.HighPart != 0)) {
            IDARG_IN_ADAPTERSETRENDERADAPTER SetRender;
            memset(&SetRender, 0, sizeof(SetRender));
            SetRender.PreferredRenderAdapter = WarpLuid;
            InterlockedExchange(&g_ForceWarpFallback, 1);
            IddCxAdapterSetRenderAdapter(MCtx->AdapterCtx->Adapter, &SetRender);
            return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
        }
        return STATUS_SUCCESS;
    }

    hr = ID3D11Device_QueryInterface(MCtx->D3dDevice, &IID_IDXGIDevice, (void **)&DxgiDev);
    IddTraceHex("AssignSwapChain: QI DxgiDev=", (UINT32)hr);
    if (FAILED(hr)) {
        StopSwapChainLocked(MCtx);
        if (!IsWarp && (WarpLuid.LowPart != 0 || WarpLuid.HighPart != 0)) {
            IDARG_IN_ADAPTERSETRENDERADAPTER SetRender;
            memset(&SetRender, 0, sizeof(SetRender));
            SetRender.PreferredRenderAdapter = WarpLuid;
            InterlockedExchange(&g_ForceWarpFallback, 1);
            IddCxAdapterSetRenderAdapter(MCtx->AdapterCtx->Adapter, &SetRender);
            return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
        }
        return STATUS_SUCCESS;
    }

    memset(&SetDev, 0, sizeof(SetDev));
    SetDev.pDevice = DxgiDev;
    hr = IddCxSwapChainSetDevice(pInArgs->hSwapChain, &SetDev);
    IddTraceHex("AssignSwapChain: SetDevice=", (UINT32)hr);
    IDXGIDevice_Release(DxgiDev);
    if (FAILED(hr)) {
        StopSwapChainLocked(MCtx);
        /* DXGI_ERROR_ACCESS_LOST (0x887A0026) is normal when DWM replaces a
         * transient swapchain during initial mode/topology setup. Do not abandon
         * the hardware GPU on transient ACCESS_LOST unless it persists. */
        BOOL ShouldFallback = (hr != (HRESULT)0x887A0026u);
        if (!ShouldFallback && !IsWarp) {
            if (InterlockedIncrement(&g_ConsecAccessLost) >= 16) {
                ShouldFallback = TRUE;
            }
        }
        if (ShouldFallback && !IsWarp && (WarpLuid.LowPart != 0 || WarpLuid.HighPart != 0)) {
            IDARG_IN_ADAPTERSETRENDERADAPTER SetRender;
            memset(&SetRender, 0, sizeof(SetRender));
            SetRender.PreferredRenderAdapter = WarpLuid;
            InterlockedExchange(&g_ForceWarpFallback, 1);
            IddCxAdapterSetRenderAdapter(MCtx->AdapterCtx->Adapter, &SetRender);
            return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
        }
        /* Per Microsoft IddCx docs, return STATUS_SUCCESS on stale/disconnected swapchain */
        return STATUS_SUCCESS;
    }
    InterlockedExchange(&g_ConsecAccessLost, 0);

    MCtx->SwapChain = pInArgs->hSwapChain;
    MCtx->AvailableEvent = pInArgs->hNextSurfaceAvailable;
    MCtx->StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    MCtx->ThreadHandle = CreateThread(NULL, 0, SwapChainThreadProc, MCtx, 0, NULL);
    IddTraceHex("AssignSwapChain: Thread=", (UINT64)MCtx->ThreadHandle);
    return (MCtx->ThreadHandle != NULL) ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static NTSTATUS IddEvtMonitorUnassignSwapChain(_In_ IDDCX_MONITOR MonitorObject)
{
    PIDD_MONITOR_CTX MCtx = IddGetMonitorCtx(MonitorObject);
    StopSwapChainLocked(MCtx);
    SendBlankFrame(INVALID_HANDLE_VALUE);
    return STATUS_SUCCESS;
}

static VOID StopHotplugThread(_Inout_ PIDD_ADAPTER_CTX ACtx)
{
    if (ACtx->HotplugStopEvent != NULL) {
        SetEvent(ACtx->HotplugStopEvent);
    }
    if (ACtx->HotplugThread != NULL) {
        for (;;) {
            CancelSynchronousIo(ACtx->HotplugThread);
            if (WaitForSingleObject(ACtx->HotplugThread, 100) == WAIT_OBJECT_0) {
                break;
            }
        }
        CloseHandle(ACtx->HotplugThread);
        ACtx->HotplugThread = NULL;
    }
    if (ACtx->HotplugStopEvent != NULL) {
        CloseHandle(ACtx->HotplugStopEvent);
        ACtx->HotplugStopEvent = NULL;
    }
}

static NTSTATUS IddEvtDeviceD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PIDD_ADAPTER_CTX ACtx = IddGetAdapterCtx(Device);
    UNREFERENCED_PARAMETER(TargetState);
    if (ACtx != NULL) {
        if (ACtx->Adapter != NULL) {
            PIDD_ADAPTER_CTX AdapterObjCtx = IddGetAdapterCtx(ACtx->Adapter);
            if (AdapterObjCtx != NULL) {
                StopHotplugThread(AdapterObjCtx);
            }
        }
        StopHotplugThread(ACtx);
    }
    return STATUS_SUCCESS;
}

static VOID IddEvtAdapterCleanup(_In_ WDFOBJECT Object)
{
    PIDD_ADAPTER_CTX ACtx = IddGetAdapterCtx(Object);
    if (ACtx != NULL) {
        StopHotplugThread(ACtx);
    }
}

static NTSTATUS IddEvtDeviceD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PIDD_ADAPTER_CTX ACtx = IddGetAdapterCtx(Device);
    IDDCX_ADAPTER_CAPS Caps;
    IDARG_IN_ADAPTER_INIT InitIn;
    IDARG_OUT_ADAPTER_INIT InitOut;
    WDF_OBJECT_ATTRIBUTES Attr;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(PreviousState);

    IddTrace("D0Entry: enter");
    if (ACtx->Adapter != NULL) {
        PIDD_ADAPTER_CTX AdapterObjCtx = IddGetAdapterCtx(ACtx->Adapter);
        if (AdapterObjCtx != NULL) {
            StartHotplugThread(AdapterObjCtx);
        }
        return STATUS_SUCCESS;
    }

    memset(&Caps, 0, sizeof(Caps));
    Caps.Size = sizeof(Caps);
    Caps.MaxMonitorsSupported = 1;
    Caps.EndPointDiagnostics.Size = sizeof(Caps.EndPointDiagnostics);
    Caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    Caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
    Caps.EndPointDiagnostics.pEndPointFriendlyName = L"Display 2";
    Caps.EndPointDiagnostics.pEndPointManufacturerName = L"Aurora Silicon";
    Caps.EndPointDiagnostics.pEndPointModelName = L"Display 2";
    static IDDCX_ENDPOINT_VERSION kEpVer = { sizeof(IDDCX_ENDPOINT_VERSION), 1, 0, 0, 0 };
    Caps.EndPointDiagnostics.pFirmwareVersion = &kEpVer;
    Caps.EndPointDiagnostics.pHardwareVersion = &kEpVer;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IDD_ADAPTER_CTX);
    Attr.EvtCleanupCallback = IddEvtAdapterCleanup;
    memset(&InitIn, 0, sizeof(InitIn));
    InitIn.WdfDevice = Device;
    InitIn.pCaps = &Caps;
    InitIn.ObjectAttributes = &Attr;

    memset(&InitOut, 0, sizeof(InitOut));
    Status = IddCxAdapterInitAsync(&InitIn, &InitOut);
    IddTraceHex("D0Entry: IddCxAdapterInitAsync=", (UINT32)Status);
    if (NT_SUCCESS(Status)) {
        PIDD_ADAPTER_CTX AdapterObjCtx = IddGetAdapterCtx(InitOut.AdapterObject);
        *AdapterObjCtx = *ACtx;
        AdapterObjCtx->Adapter = InitOut.AdapterObject;
        ACtx->Adapter = InitOut.AdapterObject;
    }
    return Status;
}

static NTSTATUS IddEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS PnpCallbacks;
    IDD_CX_CLIENT_CONFIG IddConfig;
    WDF_OBJECT_ATTRIBUTES Attr;
    WDFDEVICE Device;
    PIDD_ADAPTER_CTX ACtx;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);

    IddTrace("EvtDeviceAdd: enter");
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpCallbacks);
    PnpCallbacks.EvtDeviceD0Entry = IddEvtDeviceD0Entry;
    PnpCallbacks.EvtDeviceD0Exit = IddEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &PnpCallbacks);

    IDD_CX_CLIENT_CONFIG_INIT(&IddConfig);
    IddConfig.EvtIddCxAdapterInitFinished = IddEvtAdapterInitFinished;
    IddConfig.EvtIddCxParseMonitorDescription = IddEvtParseMonitorDescription;
    IddConfig.EvtIddCxMonitorGetDefaultDescriptionModes = IddEvtMonitorGetDefaultModes;
    IddConfig.EvtIddCxMonitorQueryTargetModes = IddEvtMonitorQueryTargetModes;
    IddConfig.EvtIddCxAdapterCommitModes = IddEvtAdapterCommitModes;
    IddConfig.EvtIddCxMonitorAssignSwapChain = IddEvtMonitorAssignSwapChain;
    IddConfig.EvtIddCxMonitorUnassignSwapChain = IddEvtMonitorUnassignSwapChain;

    Status = IddCxDeviceInitConfig(DeviceInit, &IddConfig);
    if (!NT_SUCCESS(Status)) {
        IddTrace("EvtDeviceAdd: IddCxDeviceInitConfig FAILED");
        return Status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IDD_ADAPTER_CTX);
    Status = WdfDeviceCreate(&DeviceInit, &Attr, &Device);
    if (!NT_SUCCESS(Status)) {
        IddTrace("EvtDeviceAdd: WdfDeviceCreate FAILED");
        return Status;
    }

    ACtx = IddGetAdapterCtx(Device);
    memset(ACtx, 0, sizeof(*ACtx));
    ACtx->WdfDevice = Device;
    ACtx->ActiveWidth = 1920u;
    ACtx->ActiveHeight = 1080u;
    ACtx->ActiveFps = 60u;

    Status = IddCxDeviceInitialize(Device);
    IddTrace(NT_SUCCESS(Status) ? "EvtDeviceAdd: OK" : "EvtDeviceAdd: IddCxDeviceInitialize FAILED");
    return Status;
}

NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    IddTrace("DriverEntry: enter");
    WDF_DRIVER_CONFIG_INIT(&Config, IddEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE);
}

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD Reason, LPVOID Reserved)
{
    UNREFERENCED_PARAMETER(hInst);
    UNREFERENCED_PARAMETER(Reason);
    UNREFERENCED_PARAMETER(Reserved);
    return TRUE;
}
