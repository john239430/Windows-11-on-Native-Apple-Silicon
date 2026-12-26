/* SPDX-License-Identifier: MIT */
/*
 * d3dident.h -- adapter choice and one identity line for the Direct3D probes
 * (d3dcompute, d3dgolden, d3d11probe, d3d11clear). Header only, no WDK.
 *
 * On the MacBook Air 15" M4 (J715) one GPU has two WDDM adapters: agx16kmd's
 * (ACPI\NTAS0070, "Apple M4 Metal Graphics", D3D UMD agx16umd.dll) and Glass's
 * AppleAgxWddm render-only adapter (ROOT\AGXWJ715R). Both can answer a
 * Direct3D device, so a probe has to say which one did. This header gives the
 * probes the same two choices and the same line:
 *
 *   --adapter NAME   the first DXGI adapter whose description contains NAME
 *                    (ASCII case-insensitive), e.g. --adapter AppleAgxWddm
 *   --luid HIGH:LOW  the DXGI adapter with this LUID, in hex, as vkprobe's
 *                    and icdprobe's identity lines print it (luid=HIGH:LOW)
 *
 *   identity: luid=HHHHHHHH:LLLLLLLL desc=[...] vendor=0x.... device=0x....
 *     wddm=M.m adapterString=[...] kmd=[...] umd=[path] umdLoaded=1
 *
 * luid/desc/vendor/device come from DXGI. The rest from the kernel thunks in
 * gdi32.dll for that LUID (D3DKMTOpenAdapterFromLuid + QueryAdapterInfo):
 *   wddm           KMTQAITYPE_DRIVERVERSION (2.1 for AppleAgxWddm's G17R start)
 *   adapterString  KMTQAITYPE_ADAPTERREGISTRYINFO (HardwareInformation.
 *                  AdapterString: "Apple M4 G16G" for the J715 render package)
 *   kmd            KMTQAITYPE_UMDRIVERPRIVATE, 48 bytes: AppleAgxWddm answers
 *                  struct agxw_adapter_identity (magic 'AGXW'; the line shows
 *                  chip, generation, variant, contract and submit_max, the
 *                  highest submit-private version it takes), agx16kmd answers
 *                  its own record (magic 'AGX1', gpu_ready). Both drivers check
 *                  the size; neither writes past it.
 *   umd            KMTQAITYPE_UMDRIVERNAME for this API (DX11 or DX12 slot):
 *                  the user-mode driver the Direct3D runtime loads for it
 *   umdLoaded      after device creation: 1 if a module with that path is in
 *                  this process, 0 if none of that name is, other:[path] if a
 *                  module of the same name came from elsewhere
 * A query that fails prints its NTSTATUS instead (e.g. umd=?c0000225); without
 * the thunks the line ends with kmt=unavailable.
 * A "modules:" line follows with every Direct3D/Vulkan driver module of
 * interest that is loaded in this process (UMDs, the DXVK pair, the Vulkan
 * loader and both Vulkan drivers), so the log shows which stack answered.
 */
#ifndef D3DIDENT_H
#define D3DIDENT_H

#include <windows.h>
#include <dxgi.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

struct d3dident_pick {
    const char *name; /* --adapter NAME, or NULL */
    int have_luid;    /* --luid given */
    LUID luid;
};

/* "HIGH:LOW", each 1-8 hex digits (vkprobe prints %08x:%08x). */
static int d3dident_parse_luid(const char *s, LUID *out)
{
    const char *colon;
    char *end = NULL;
    unsigned long high, low;

    if (s == NULL || (colon = strchr(s, ':')) == NULL || colon == s || colon - s > 8 ||
        colon[1] == '\0' || strlen(colon + 1) > 8 || s[0] == '-' || s[0] == '+' ||
        colon[1] == '-' || colon[1] == '+')
        return 0;
    high = strtoul(s, &end, 16);
    if (end != colon)
        return 0;
    low = strtoul(colon + 1, &end, 16);
    if (end == NULL || *end != '\0')
        return 0;
    out->HighPart = (LONG)(unsigned long)(high & 0xffffffffu);
    out->LowPart = (DWORD)(low & 0xffffffffu);
    return 1;
}

/* argv[*i] is --adapter or --luid: take it and its value. 1 taken, 0 not
 * ours, -1 malformed (message printed). */
static int d3dident_take_arg(int argc, char **argv, int *i, struct d3dident_pick *pick)
{
    const char *a = argv[*i];

    if (strcmp(a, "--adapter") == 0) {
        if (*i + 1 >= argc || argv[*i + 1][0] == '\0') {
            printf("FAIL --adapter requires a description substring\n");
            return -1;
        }
        pick->name = argv[++*i];
        return 1;
    }
    if (strcmp(a, "--luid") == 0) {
        if (*i + 1 >= argc || !d3dident_parse_luid(argv[*i + 1], &pick->luid)) {
            printf("FAIL --luid requires HIGH:LOW in hex (as vkprobe prints luid=)\n");
            return -1;
        }
        pick->have_luid = 1;
        ++*i;
        return 1;
    }
    return 0;
}

static int d3dident_any(const struct d3dident_pick *pick)
{
    return pick->name != NULL || pick->have_luid;
}

static WCHAR d3dident_fold(WCHAR c)
{
    return (c >= L'A' && c <= L'Z') ? (WCHAR)(c - L'A' + L'a') : c;
}

/* ASCII case-insensitive: does hay contain needle (UTF-8 argument)? */
static int d3dident_desc_has(const WCHAR *hay, const char *needle)
{
    WCHAR want[128];
    size_t n, i, j;

    if (MultiByteToWideChar(CP_UTF8, 0, needle, -1, want, 128) == 0)
        return 0;
    n = wcslen(want);
    if (n == 0)
        return 0;
    for (i = 0; hay[i] != L'\0'; i++) {
        for (j = 0; j < n && hay[i + j] != L'\0'; j++)
            if (d3dident_fold(hay[i + j]) != d3dident_fold(want[j]))
                break;
        if (j == n)
            return 1;
    }
    return 0;
}

/* Both choices, when both are given, must hold. */
static int d3dident_matches(const struct d3dident_pick *pick, const DXGI_ADAPTER_DESC1 *d)
{
    if (pick->have_luid && (d->AdapterLuid.HighPart != pick->luid.HighPart ||
                            d->AdapterLuid.LowPart != pick->luid.LowPart))
        return 0;
    if (pick->name != NULL && !d3dident_desc_has(d->Description, pick->name))
        return 0;
    return 1;
}

static void d3dident_print_pick(const struct d3dident_pick *pick)
{
    if (!d3dident_any(pick)) {
        printf("adapter choice: none (the runtime's default adapter)\n");
        return;
    }
    printf("adapter choice:");
    if (pick->name)
        printf(" description contains [%s]", pick->name);
    if (pick->have_luid)
        printf(" luid=%08lx:%08lx", (unsigned long)pick->luid.HighPart,
               (unsigned long)pick->luid.LowPart);
    printf("\n");
}

/* ---- kernel thunks (d3dkmthk.h, WDK 26100), declared here ---- */
typedef UINT d3dident_kmt_handle;
typedef struct { LUID AdapterLuid; d3dident_kmt_handle hAdapter; } d3dident_openluid;
typedef struct { d3dident_kmt_handle hAdapter; } d3dident_closeadapter;
typedef struct {
    d3dident_kmt_handle hAdapter;
    int Type; /* KMTQUERYADAPTERINFOTYPE */
    void *pPrivateDriverData;
    UINT PrivateDriverDataSize;
} d3dident_qai;
typedef struct { int Version; WCHAR UmdFileName[MAX_PATH]; } d3dident_umdname;
typedef struct {
    WCHAR AdapterString[MAX_PATH];
    WCHAR BiosString[MAX_PATH];
    WCHAR DacType[MAX_PATH];
    WCHAR ChipType[MAX_PATH];
} d3dident_reginfo;
_Static_assert(sizeof(d3dident_openluid) == 12, "D3DKMT_OPENADAPTERFROMLUID");
_Static_assert(offsetof(d3dident_qai, pPrivateDriverData) == 8 && sizeof(d3dident_qai) == 24,
               "D3DKMT_QUERYADAPTERINFO (64-bit)");
_Static_assert(sizeof(d3dident_umdname) == 4 + 2 * MAX_PATH, "D3DKMT_UMDFILENAMEINFO");
#define D3DIDENT_QAI_UMDRIVERPRIVATE 0
#define D3DIDENT_QAI_UMDRIVERNAME 1
#define D3DIDENT_QAI_ADAPTERREGISTRYINFO 8
#define D3DIDENT_QAI_DRIVERVERSION 13
#define D3DIDENT_UMD_DX11 2 /* KMTUMDVERSION_DX11 */
#define D3DIDENT_UMD_DX12 3 /* KMTUMDVERSION_DX12 */
/* struct agxw_adapter_identity (drivers/AppleAgxWddm/core/agxw_contract.h) and
 * agx16kmd's AGX16_UMD_PRIVATE (windows-driver/agx16kmd/agx16kmd.c). */
#define D3DIDENT_AGXW_MAGIC 0x57584741u  /* 'AGXW' */
#define D3DIDENT_AGX16_MAGIC 0x31584741u /* 'AGX1' */
#define D3DIDENT_PRIV_BYTES 48u          /* sizeof(struct agxw_adapter_identity) */

typedef LONG(APIENTRY *d3dident_pfn)(void *);

static unsigned d3dident_u32(const unsigned char *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
}

/* A wide string for one line: no brackets or control characters, UTF-8. */
static void d3dident_putw(const WCHAR *w)
{
    char out[3 * MAX_PATH + 1];
    WCHAR tmp[MAX_PATH];
    size_t i;

    for (i = 0; i + 1 < MAX_PATH && w[i] != L'\0'; i++)
        tmp[i] = (w[i] == L'[' || w[i] == L']' || w[i] < 0x20) ? L'?' : w[i];
    tmp[i] = L'\0';
    if (WideCharToMultiByte(CP_UTF8, 0, tmp, -1, out, (int)sizeof out, NULL, NULL) == 0)
        strcpy(out, "?");
    fputs(out, stdout);
}

static const WCHAR *d3dident_base(const WCHAR *path)
{
    const WCHAR *b = path, *p;

    for (p = path; *p; p++)
        if (*p == L'\\' || *p == L'/')
            b = p + 1;
    return b;
}

/* The line, for the adapter d (its LUID); umd_version D3DIDENT_UMD_DX11/DX12. */
static void d3dident_print(const DXGI_ADAPTER_DESC1 *d, int umd_version)
{
    static d3dident_umdname umd;
    static d3dident_reginfo reg;
    unsigned char priv[D3DIDENT_PRIV_BYTES];
    HMODULE gdi = LoadLibraryExA("gdi32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    d3dident_pfn open_luid = NULL, query = NULL, close_adapter = NULL;
    d3dident_openluid ol;
    d3dident_qai q;
    LONG st_open = -1, st_umd = -1, st_reg = -1, st_ver = -1, st_priv = -1;
    int wddm = 0;

    if (gdi) {
        open_luid = (d3dident_pfn)(void *)GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid");
        query = (d3dident_pfn)(void *)GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
        close_adapter = (d3dident_pfn)(void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    }
    memset(&ol, 0, sizeof ol);
    memset(&umd, 0, sizeof umd);
    memset(&reg, 0, sizeof reg);
    memset(priv, 0, sizeof priv);
    ol.AdapterLuid = d->AdapterLuid;
    if (open_luid && query && close_adapter && (st_open = open_luid(&ol)) >= 0) {
        memset(&q, 0, sizeof q);
        q.hAdapter = ol.hAdapter;
        q.Type = D3DIDENT_QAI_DRIVERVERSION;
        q.pPrivateDriverData = &wddm;
        q.PrivateDriverDataSize = sizeof wddm;
        st_ver = query(&q);
        q.Type = D3DIDENT_QAI_ADAPTERREGISTRYINFO;
        q.pPrivateDriverData = &reg;
        q.PrivateDriverDataSize = sizeof reg;
        st_reg = query(&q);
        q.Type = D3DIDENT_QAI_UMDRIVERPRIVATE;
        q.pPrivateDriverData = priv;
        q.PrivateDriverDataSize = sizeof priv;
        st_priv = query(&q);
        umd.Version = umd_version;
        q.Type = D3DIDENT_QAI_UMDRIVERNAME;
        q.pPrivateDriverData = &umd;
        q.PrivateDriverDataSize = sizeof umd;
        st_umd = query(&q);
        {
            d3dident_closeadapter ca;
            ca.hAdapter = ol.hAdapter;
            (void)close_adapter(&ca);
        }
    }

    printf("identity: luid=%08lx:%08lx desc=[", (unsigned long)d->AdapterLuid.HighPart,
           (unsigned long)d->AdapterLuid.LowPart);
    d3dident_putw(d->Description);
    printf("] vendor=0x%04x device=0x%04x", (unsigned)d->VendorId, (unsigned)d->DeviceId);
    if (!open_luid || !query || !close_adapter) {
        printf(" kmt=unavailable (no D3DKMT thunks in gdi32.dll)\n");
        return;
    }
    if (st_open < 0) {
        printf(" kmt=?%08x (D3DKMTOpenAdapterFromLuid)\n", (unsigned)st_open);
        return;
    }
    if (st_ver >= 0)
        printf(" wddm=%d.%d", wddm / 1000, (wddm / 100) % 10);
    else
        printf(" wddm=?%08x", (unsigned)st_ver);
    printf(" adapterString=[");
    if (st_reg >= 0)
        d3dident_putw(reg.AdapterString);
    else
        printf("?%08x", (unsigned)st_reg);
    printf("] kmd=[");
    if (st_priv < 0) {
        printf("?%08x", (unsigned)st_priv);
    } else if (d3dident_u32(priv) == D3DIDENT_AGXW_MAGIC && d3dident_u32(priv + 8) == 48u) {
        unsigned variant = d3dident_u32(priv + 20);
        printf("AppleAgxWddm chip=0x%04x G%u%c rev=0x%02x contract=%u submit_max=%u",
               d3dident_u32(priv + 12), d3dident_u32(priv + 16),
               variant >= 0x20 && variant < 0x7f ? (char)variant : '?',
               d3dident_u32(priv + 24), d3dident_u32(priv + 28), d3dident_u32(priv + 44));
    } else if (d3dident_u32(priv) == D3DIDENT_AGX16_MAGIC) {
        printf("agx16kmd chip=0x%04x gpu_ready=%u", d3dident_u32(priv + 8),
               d3dident_u32(priv + 12));
    } else {
        printf("other magic=0x%08x", d3dident_u32(priv));
    }
    printf("] umd=[");
    if (st_umd >= 0)
        d3dident_putw(umd.UmdFileName);
    else
        printf("?%08x", (unsigned)st_umd);
    printf("]");
    if (st_umd >= 0 && umd.UmdFileName[0] != L'\0') {
        HMODULE m = GetModuleHandleW(d3dident_base(umd.UmdFileName));
        WCHAR loaded[MAX_PATH];

        if (m != NULL && GetModuleFileNameW(m, loaded, MAX_PATH) == 0)
            wcscpy(loaded, L"?");
        if (m == NULL) {
            printf(" umdLoaded=0");
        } else if (_wcsicmp(loaded, umd.UmdFileName) == 0) {
            printf(" umdLoaded=1");
        } else if (wcschr(umd.UmdFileName, L'\\') == NULL) {
            /* Registered by bare name (the runtime's own search finds it). */
            printf(" umdLoaded=1:[");
            d3dident_putw(loaded);
            printf("]");
        } else {
            printf(" umdLoaded=other:[");
            d3dident_putw(loaded);
            printf("]");
        }
    }
    printf("\n");
}

/* Every driver module of interest loaded in this process, one line. */
static void d3dident_print_modules(void)
{
    static const WCHAR *const names[] = {
        L"AuroraD3D11Triton.dll", L"AuroraD3D11.dll", L"AuroraD3D12.dll", L"agx16umd.dll",
        L"dxvk_d3d11.dll", L"dxvk_dxgi.dll", L"vulkan-1.dll", L"vulkan_aurora.dll",
        L"vulkan_asahi.dll", L"d3d12core.dll",
    };
    int any = 0;

    printf("modules:");
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        HMODULE m = GetModuleHandleW(names[i]);
        WCHAR path[MAX_PATH];

        if (m == NULL)
            continue;
        if (GetModuleFileNameW(m, path, MAX_PATH) == 0)
            wcscpy(path, L"?");
        printf(" ");
        d3dident_putw(names[i]);
        printf("=[");
        d3dident_putw(path);
        printf("]");
        any = 1;
    }
    printf(any ? "\n" : " none of the known driver modules\n");
}

#endif
