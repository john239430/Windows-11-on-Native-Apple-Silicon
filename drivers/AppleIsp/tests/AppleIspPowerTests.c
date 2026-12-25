/* SPDX-License-Identifier: MIT */
/* See power_teardown.sh: the functions under test come from the driver sources. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VOID void
#define TRUE 1
#define FALSE 0
#define PAGED_CODE()
#define _In_
#define _Inout_
#define _In_z_
#define _In_reads_(n)
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define NT_SUCCESS(s) ((s) >= 0)
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_POWER_FAILURE (-1)
#define NTASI_ISP_ERR(...)
#define KernelMode 0
#define Executive 0
#define _ARM64_BARRIER_SY 0
#define __dsb(x)
#define RtlCopyMemory memcpy
typedef uint32_t ULONG;
typedef int32_t NTSTATUS;
typedef unsigned char BOOLEAN, UCHAR, *PUCHAR, KIRQL;
typedef char CHAR;

/* Register blocks of the ISP, as tokens: nothing is dereferenced. */
enum { BLK_PMGR, BLK_SYS, BLK_MBOX, BLK_GPIO, BLK_COPROC, BLK_COUNT };
static UCHAR g_Block[BLK_COUNT][0x8000];
static ULONG g_State[0x8000 / 4]; /* PMGR: 0xf up, 0 gated */
static int g_FailDomain = -1;     /* PMGR offset that never comes up */
static bool g_Locked, g_IrqLocked;

#define NTASI_ISP_PMGR_PS_ACTIVE 0xfu
#define NTASI_ISP_PMGR_PS_PWRGATE 0u
#define NTASI_ISP_FW_MAGIC_REQUEST 1u
#define NTASI_ISP_FW_MAGIC_ALIVE 2u
#define NTASI_ISP_FW_MARKER_IRQ_TEARDOWN 3u
#define T8142_MBOX_IRQ_ENABLE 0x08u
#define T8142_MBOX_IRQ_ENABLE1 0x18u
#define T8142_MBOX_IRQ_ENABLE2 0x38u
#define T8142_MBOX_IRQ_ROUTE 0x73cu
#define T8142_COPROC_STATUS 0x10u
#define T8142_COPROC_IN_WFI 1u
#define T8142_COPROC_QUIESCE 0x14u
#define T8142_COPROC_QUIESCED 1u
#define T8142_PS_ISP_SYS 0x2f8u
#define T6031_MBOX_IRQ_ENABLE 0x08u
#define T6031_COPROC_STATUS 0x10u
#define T6031_COPROC_IN_WFI 1u
static const ULONG g_T8142SubDomains[] = { 0x4000u, 0x4008u, 0x4018u };
static const ULONG g_T6031SubDomains[] = { 0x4000u, 0x4008u, 0x4018u };
static const ULONG g_T6030SubDomains[] = { 0x4000u, 0x4008u, 0x4018u };

enum { NtasiIspPhaseUnstarted, NtasiIspPhaseCommandChannelLive };
enum { NTASI_ISP_CHAN_IO };
struct ntasi_isp_channel { ULONG cursor; };
struct ntasi_isp_message { ULONG arg; };
struct channels { struct ntasi_isp_channel channels[1]; int role_index[1]; };
struct _DEV;
typedef struct { int x; } SURFACE;
typedef struct { ULONG ChipId; const CHAR *Name; VOID (*Teardown)(struct _DEV *); } BACKEND;
typedef struct {
    PUCHAR Pmgr, PmgrSub, PmgrSys, PmgrSens, Mbox, Gpio, Coproc;
    BOOLEAN PmgrSensUp, PmgrSysUp, PmgrSubUp, CoprocStarted, AneAttached;
    int SharedChunks[1], ExtraChunks;
    PUCHAR FwDataMap, PristineData;
    size_t PristineDataSize;
} APPLE_ISP_DIRECT_STATE;
typedef struct _DEV {
    APPLE_ISP_DIRECT_STATE Direct;
    struct { ULONG Phase, CommandTimeouts; } Telemetry;
    struct { ULONG cmd_space; } Layout;
    const BACKEND *Backend;
    struct channels Channels;
    PUCHAR CommandBlock;
    ULONG CommandIova, SharedSurfaceCount;
    SURFACE SharedSurface[1], ExtraSurface, DataSurface, IpcSurface;
    BOOLEAN RuntimeUp, IsT8152, Streaming, InterruptConnected;
    int CommandLock, *Interrupt;
    VOID *CapturePin;
} NTASI_ISP_DEVICE, *PNTASI_ISP_DEVICE;

static const char *g_Case = "";
static int g_Writes;
static void fail(const char *what)
{
    printf("FAIL %s: %s\n", g_Case, what);
    exit(1);
}
#define CHECK(c) do { if (!(c)) fail(#c); } while (0)

static bool domains_up(const ULONG *d, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        if (g_State[d[i] / 4] != 0xfu)
            return false;
    return true;
}
/* Anything but the power manager needs its power up, or the machine dies. */
static void access_block(const UCHAR *base)
{
    size_t blk = (size_t)(base - g_Block[0]) / sizeof(g_Block[0]);
    if (base == NULL || blk >= BLK_COUNT)
        fail("access to an unmapped block");
    if (blk == BLK_PMGR || blk == BLK_SYS)
        return;
    if (!domains_up(g_T8142SubDomains, RTL_NUMBER_OF(g_T8142SubDomains)))
        fail("register access to a gated block");
}
static void AppleIspWr32(PUCHAR b, ULONG off, ULONG v) { (void)off; (void)v; ++g_Writes; access_block(b); }
static ULONG AppleIspRd32(PUCHAR b, ULONG off) { (void)off; access_block(b); return 1u; }
static void AppleIspDelayMs(ULONG ms) { (void)ms; }
static NTSTATUS AppleIspDirectPmgrSet(const CHAR *tag, PUCHAR base, ULONG off, ULONG target)
{
    static NTASI_ISP_DEVICE *dev;
    (void)tag;
    if (base == NULL) { dev = (NTASI_ISP_DEVICE *)(uintptr_t)tag; return 0; }
    if (base == g_Block[BLK_PMGR] && target == 0u && off >= 0x4000u && dev->Direct.PmgrSubUp)
        fail("domains gated while the ISR may still use them");
    if ((int)off == g_FailDomain && target != 0u)
        return STATUS_DEVICE_POWER_FAILURE;
    g_State[off / 4] = target;
    return STATUS_SUCCESS;
}
static NTSTATUS KeWaitForSingleObject(int *o, int a, int b, int c, void *d)
{ (void)o; (void)a; (void)b; (void)c; (void)d; g_Locked = true; return 0; }
static int KeReleaseMutex(int *o, int w) { (void)o; (void)w; g_Locked = false; return 0; }
static KIRQL KeAcquireInterruptSpinLock(int *i) { if (!i) fail("no interrupt"); g_IrqLocked = true; return 0; }
static void KeReleaseInterruptSpinLock(int *i, KIRQL q) { (void)i; (void)q; g_IrqLocked = false; }

static size_t ntasi_isp_cmd_stop(PUCHAR b, size_t s, ULONG c) { (void)b; (void)s; (void)c; return 8; }
static size_t ntasi_isp_cmd_power_down(PUCHAR b, size_t s) { (void)b; (void)s; return 8; }
static struct ntasi_isp_channel *ntasi_isp_channel_for_role(struct channels *c, int r) { (void)r; return &c->channels[0]; }
static void ntasi_isp_cisp_request(struct ntasi_isp_message *m, ULONG i, ULONG a, ULONG b) { (void)i; (void)a; (void)b; m->arg = 0; }
static NTSTATUS AppleIspDirectCommandSend(PNTASI_ISP_DEVICE d, ULONG a, ULONG b) { (void)a; (void)b; access_block(d->Direct.Mbox); return 0; }
static void AppleIspDirectWriteMsg(PNTASI_ISP_DEVICE d, struct ntasi_isp_channel *c, ULONG n, struct ntasi_isp_message *m) { (void)d; (void)c; (void)n; (void)m; }
static void AppleIspDirectRingDoorbell(PNTASI_ISP_DEVICE d, struct ntasi_isp_channel *c) { (void)c; access_block(d->Direct.Mbox); }
static NTSTATUS AppleIspDirectPollGpio(const CHAR *t, PUCHAR g, ULONG i, ULONG v, ULONG ms) { (void)t; (void)i; (void)v; (void)ms; access_block(g); return 0; }
static void AppleIspDirectStreamRelease(PNTASI_ISP_DEVICE d) { (void)d; }
static void AppleIspDirectSurfaceDestroy(PNTASI_ISP_DEVICE d, SURFACE *s) { (void)d; (void)s; }
static void AppleIspDirectFreeChunkList(int *c) { (void)c; }
static void AppleIspAneFirmwareFailed(PNTASI_ISP_DEVICE d) { (void)d; }
static void AppleIspAneUnset(PNTASI_ISP_DEVICE d) { (void)d; }
static void AppleIspAneDetach(PNTASI_ISP_DEVICE d)
{
    if (d->Direct.AneAttached && !d->Direct.PmgrSubUp)
        fail("ANE peer detached after the ISP was gated");
    d->Direct.AneAttached = FALSE;
}
static void T8142DartDeactivateAndFree(APPLE_ISP_DIRECT_STATE *s) { (void)s; }
static void T6031DartDeactivateAndFree(APPLE_ISP_DIRECT_STATE *s) { (void)s; }
static void AppleIspServiceStop(PNTASI_ISP_DEVICE d) { (void)d; }
static void AppleIspDirectStreamHalt(PNTASI_ISP_DEVICE d) { (void)d; }
static void AppleIspT8152StreamHalt(PNTASI_ISP_DEVICE d) { (void)d; }
static void AppleIspT8152Teardown(PNTASI_ISP_DEVICE d) { (void)d; }
static int g_GenericRuns;
static void AppleIspShutdownFirmware(PNTASI_ISP_DEVICE d) { (void)d; ++g_GenericRuns; }
static void AppleIspReleaseSurfaces(PNTASI_ISP_DEVICE d) { (void)d; }
static void AppleIspDartRelease(PNTASI_ISP_DEVICE d) { (void)d; }
static void AppleIspPowerDown(PNTASI_ISP_DEVICE d) { (void)d; }

#include "power_teardown.inc"

static int g_Irq;
static UCHAR g_Cmd[64];

/* As far as bring-up got before the power-down: `up` sub-domains, then firmware. */
static NTASI_ISP_DEVICE setup(const char *name, const BACKEND *b)
{
    NTASI_ISP_DEVICE d;
    memset(&d, 0, sizeof(d));
    memset(g_State, 0, sizeof(g_State));
    g_Case = name;
    g_FailDomain = -1;
    g_Writes = 0;
    d.Backend = b;
    d.RuntimeUp = TRUE;
    d.InterruptConnected = TRUE;
    d.Interrupt = &g_Irq;
    d.Layout.cmd_space = sizeof(g_Cmd);
    d.Direct.Pmgr = d.Direct.PmgrSub = g_Block[BLK_PMGR];
    d.Direct.PmgrSys = d.Direct.PmgrSens = g_Block[BLK_SYS];
    d.Direct.Mbox = g_Block[BLK_MBOX];
    d.Direct.Gpio = g_Block[BLK_GPIO];
    d.Direct.Coproc = g_Block[BLK_COPROC];
    return d;
}
static void track(NTASI_ISP_DEVICE *d) { (void)AppleIspDirectPmgrSet((const CHAR *)d, NULL, 0, 0); }
static void firmware_up(NTASI_ISP_DEVICE *d)
{
    d->Direct.PmgrSysUp = TRUE;
    CHECK(AppleIspDirectSubDomainsUp(d, "t", d->Direct.PmgrSub, g_T8142SubDomains, 3) == 0);
    CHECK(d->Direct.PmgrSubUp);
    d->Direct.CoprocStarted = d->Direct.AneAttached = TRUE;
    d->Telemetry.Phase = NtasiIspPhaseCommandChannelLive;
    d->CommandBlock = g_Cmd;
}
static void check_down(const NTASI_ISP_DEVICE *d)
{
    CHECK(!d->Direct.PmgrSubUp && !d->Direct.PmgrSysUp && !d->Direct.CoprocStarted);
    for (size_t i = 0; i < 3; ++i)
        CHECK(g_State[g_T8142SubDomains[i] / 4] == 0u);
    CHECK(!g_Locked && !g_IrqLocked);
}

int main(void)
{
    static const BACKEND b[] = {
        { 0x8142u, "T8142", AppleIspT8142Teardown },
        { 0x6031u, "T6031", AppleIspT6031Teardown },
        { 0x6030u, "T6030", AppleIspT6031Teardown },
    };

    for (size_t i = 0; i < RTL_NUMBER_OF(b); ++i) {
        NTASI_ISP_DEVICE d = setup("one power-down", &b[i]);
        track(&d);
        firmware_up(&d);
        AppleIspTeardownRuntime(&d);
        CHECK(g_Writes > 0);
        check_down(&d);

        g_Case = "power-down after power-down";
        g_Writes = 0;
        AppleIspTeardownRuntime(&d);
        b[i].Teardown(&d); /* the backend must stand it on its own as well */
        CHECK(g_Writes == 0);
        check_down(&d);

        d = setup("bring-up stopped before power-up", &b[i]);
        track(&d);
        AppleIspTeardownRuntime(&d);
        check_down(&d);

        d = setup("a sub-domain did not come up", &b[i]);
        track(&d);
        d.Direct.PmgrSysUp = TRUE;
        g_FailDomain = (int)g_T8142SubDomains[1];
        CHECK(AppleIspDirectSubDomainsUp(&d, "t", d.Direct.PmgrSub, g_T8142SubDomains, 3) < 0);
        CHECK(!d.Direct.PmgrSubUp);
        AppleIspTeardownRuntime(&d);
        check_down(&d);

        d = setup("firmware stopped answering", &b[i]);
        track(&d);
        firmware_up(&d);
        d.Telemetry.CommandTimeouts = 1u;
        AppleIspTeardownRuntime(&d);
        check_down(&d);

        d = setup("polled, no interrupt", &b[i]);
        track(&d);
        firmware_up(&d);
        d.InterruptConnected = FALSE;
        d.Interrupt = NULL;
        AppleIspTeardownRuntime(&d);
        check_down(&d);
    }

    NTASI_ISP_DEVICE d = setup("generic path runs once", NULL);
    track(&d);
    AppleIspTeardownRuntime(&d);
    AppleIspTeardownRuntime(&d);
    CHECK(g_GenericRuns == 1);

    printf("AppleIsp power-down tests passed\n");
    return 0;
}
