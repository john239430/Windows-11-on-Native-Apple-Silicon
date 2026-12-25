/* SPDX-License-Identifier: MIT */
/*
 * AppleAopAudio hardware layer: AOP boot decision, ASC/RTKit transport, AFK
 * endpoint bring-up, EPIC audio configuration, aop_dart inspection, and the
 * polled ADMAC capture ring.
 *
 * Every wire format used here lives in the four host-tested cores next door.
 * This file is the part that cannot be host-tested: MMIO, allocation, waiting.
 * It is written so that the untestable part is as thin as possible and so that
 * every decision it makes is recorded in the telemetry block.
 */

#include "AppleAopAudio.h"

/* After AppleAopAudio.h: acpiioct.h is written against ntddk.h's typedefs and
 * does not include it itself. */
#include <acpiioct.h>

/* --------------------------------------------------------------- MMIO ---- */

ULONG AppleAopRead32(PVOID Base, ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Offset));
}

VOID AppleAopWrite32(PVOID Base, ULONG Offset, ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Offset), Value);
}

static ULONGLONG AppleAopRead64(PVOID Base, ULONG Offset)
{
    return READ_REGISTER_ULONG64((volatile ULONG64 *)((PUCHAR)Base + Offset));
}

static VOID AppleAopWrite64(PVOID Base, ULONG Offset, ULONGLONG Value)
{
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)((PUCHAR)Base + Offset), Value);
}

/* ------------------------------------------------- ASC transport glue ---- */

static uint32_t AppleAopAscCpuRead32(void *opaque, uint32_t offset)
{
    PNTASI_AOP_ADAPTER adapter = (PNTASI_AOP_ADAPTER)opaque;

    return AppleAopRead32(adapter->Mapped[NTASI_AOP_RES_ASC], offset);
}

static void AppleAopAscCpuWrite32(void *opaque, uint32_t offset, uint32_t value)
{
    PNTASI_AOP_ADAPTER adapter = (PNTASI_AOP_ADAPTER)opaque;

    AppleAopWrite32(adapter->Mapped[NTASI_AOP_RES_ASC], offset, value);
}

static uint32_t AppleAopAscMailboxRead32(void *opaque, uint32_t offset)
{
    PNTASI_AOP_ADAPTER adapter = (PNTASI_AOP_ADAPTER)opaque;

    return AppleAopRead32(adapter->Mailbox, offset);
}

static uint64_t AppleAopAscMailboxRead64(void *opaque, uint32_t offset)
{
    PNTASI_AOP_ADAPTER adapter = (PNTASI_AOP_ADAPTER)opaque;

    return AppleAopRead64(adapter->Mailbox, offset);
}

static void AppleAopAscMailboxWrite64(void *opaque, uint32_t offset, uint64_t value)
{
    PNTASI_AOP_ADAPTER adapter = (PNTASI_AOP_ADAPTER)opaque;

    AppleAopWrite64(adapter->Mailbox, offset, value);
}

static void AppleAopAscBarrier(void *opaque)
{
    UNREFERENCED_PARAMETER(opaque);
    KeMemoryBarrier();
}

/*
 * One microsecond per poll.  KeStallExecutionProcessor is legal at any IRQL and
 * every caller here is bounded by a poll count, so the worst case is a fixed
 * number of microseconds rather than an unbounded spin.
 */
static void AppleAopAscService(void *opaque)
{
    UNREFERENCED_PARAMETER(opaque);
    KeStallExecutionProcessor(NTASI_AOP_POLL_STALL_US);
}

static const struct ntasi_asc_ops AppleAopAscOps = {
    AppleAopAscCpuRead32,
    AppleAopAscCpuWrite32,
    AppleAopAscMailboxRead32,
    AppleAopAscMailboxRead64,
    AppleAopAscMailboxWrite64,
    AppleAopAscBarrier,
    AppleAopAscBarrier,
    AppleAopAscService,
    NULL,
    NULL,
};

/* ------------------------------------------------------ boot decision ---- */

/*
 * THE ONE-SHOT MEASUREMENT.  Five reads, no writes, in the order
 * AppleAopBootCore.h specifies.  This runs before anything else touches the
 * coprocessor precisely so that a boot which then fails still answers the
 * question "was the AOP already running?".
 */
NTSTATUS AppleAopProbeBoot(PNTASI_AOP_ADAPTER Adapter)
{
    struct ntasi_aop_boot_probe *probe = &Adapter->BootProbe;
    PVOID asc = Adapter->Mapped[NTASI_AOP_RES_ASC];
    PVOID sram = Adapter->Mapped[NTASI_AOP_RES_SRAM];
    int rc;

    if (asc == NULL || sram == NULL || Adapter->Mailbox == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlZeroMemory(probe, sizeof(*probe));
    probe->cpu_control = AppleAopRead32(asc, NTASI_AOP_CPU_CONTROL);
    probe->i2a_control = AppleAopRead32(Adapter->Mailbox, NTASI_ASC_MBOX_I2A_CONTROL);
    probe->a2i_control = AppleAopRead32(Adapter->Mailbox, NTASI_ASC_MBOX_A2I_CONTROL);
    probe->bootargs_offset = AppleAopRead32(sram, NTASI_AOP_BOOTARGS_PTR_OFFSET);
    probe->bootargs_size = AppleAopRead32(sram, NTASI_AOP_BOOTARGS_PTR_SIZE);
    probe->sram_length = Adapter->MappedLength[NTASI_AOP_RES_SRAM];

    Adapter->Telemetry.CpuControl = probe->cpu_control;
    Adapter->Telemetry.I2aControl = probe->i2a_control;
    Adapter->Telemetry.A2iControl = probe->a2i_control;
    Adapter->Telemetry.BootargsOffset = probe->bootargs_offset;
    Adapter->Telemetry.BootargsSize = probe->bootargs_size;
    Adapter->Telemetry.SramLength = probe->sram_length;
    /* The five one-shot reads above have now happened. */
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_BOOT_PROBE;

    rc = ntasi_aop_boot_plan(probe, Adapter->BootPolicy, &Adapter->BootPlan);
    if (rc != NTASI_AOP_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Adapter->Telemetry.BootMode = (ULONG)Adapter->BootPlan.mode;
    Adapter->Telemetry.BootReason = (ULONG)Adapter->BootPlan.reason;
    Adapter->Telemetry.BootPolicy = (ULONG)Adapter->BootPolicy;
    Adapter->Telemetry.CpuRunningBefore = Adapter->BootPlan.cpu_running ? 1 : 0;
    Adapter->Telemetry.MailboxDirty = Adapter->BootPlan.mailbox_dirty ? 1 : 0;
    Adapter->Telemetry.BootargsPlausible = Adapter->BootPlan.bootargs_plausible ? 1 : 0;
    /*
     * BootMode 0 is ATTACH, a positive claim about the coprocessor.  Only now,
     * once the plan has actually been computed, may it be read as one.
     */
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_BOOT_PLAN;
    return STATUS_SUCCESS;
}

/*
 * COLD_BOOT only. Patch the four SoC-specific bootarg keys and release the
 * core.  This is byte-for-byte what aop.rs does, with one deliberate
 * divergence: a value too wide for its declared field is an error here rather
 * than a silent truncation.  On T6020 that matters -- EC0p is 0x010000000000,
 * and if the firmware declared a 4-byte slot, aop.rs would quietly write 0.
 */
static NTSTATUS AppleAopPatchBootargsAndStart(PNTASI_AOP_ADAPTER Adapter)
{
    PVOID sram = Adapter->Mapped[NTASI_AOP_RES_SRAM];
    struct ntasi_aop_bootarg_patch patches[NTASI_AOP_BOOTARG_PATCH_COUNT];
    PUCHAR blob = NULL;
    ULONG offset = Adapter->BootProbe.bootargs_offset;
    ULONG size = Adapter->BootProbe.bootargs_size;
    size_t applied = 0;
    ULONG index;
    ULONG control;
    NTSTATUS status = STATUS_SUCCESS;
    int rc;

    if (!Adapter->BootPlan.bootargs_plausible)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    blob = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, size, NTASI_AOP_POOL_TAG);
    if (blob == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    /*
     * AOP SRAM is a device window: copy it a dword at a time with
     * READ_REGISTER rather than RtlCopyMemory, which is not defined against
     * MMIO.  `size` is validated as a multiple-safe span by the boot core's
     * plausibility rule, but the tail is handled byte-wise anyway.
     */
    for (index = 0; index + 4u <= size; index += 4u) {
        ULONG value = AppleAopRead32(sram, offset + index);

        blob[index + 0] = (UCHAR)(value & 0xffu);
        blob[index + 1] = (UCHAR)((value >> 8) & 0xffu);
        blob[index + 2] = (UCHAR)((value >> 16) & 0xffu);
        blob[index + 3] = (UCHAR)((value >> 24) & 0xffu);
    }
    for (; index < size; index++) {
        ULONG value = AppleAopRead32(sram, offset + (index & ~3u));

        blob[index] = (UCHAR)((value >> (8u * (index & 3u))) & 0xffu);
    }

    rc = Adapter->IsT6000
             ? ntasi_aop_bootargs_t6000_patches(patches, RTL_NUMBER_OF(patches))
             : ntasi_aop_bootargs_t6020_patches(patches, RTL_NUMBER_OF(patches));
    if (rc != NTASI_AOP_OK) {
        status = STATUS_INTERNAL_ERROR;
        goto done;
    }

    rc = ntasi_aop_bootargs_patch(blob, size, patches, RTL_NUMBER_OF(patches), &applied);
    if (rc != NTASI_AOP_OK) {
        /*
         * A key that is too wide for its slot, or a blob whose records do not
         * tile it, is not something to write back.  Fail closed and leave the
         * coprocessor exactly as it was found.
         */
        status = STATUS_DEVICE_DATA_ERROR;
        goto done;
    }

    Adapter->Telemetry.BootargsPatchApplied = (ULONG)applied;
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_BOOTARGS_SCAN;
    if (applied != NTASI_AOP_BOOTARG_PATCH_COUNT) {
        /*
         * aop.rs silently skips absent keys.  This driver refuses: a firmware
         * whose bootargs do not carry the four keys we know about is not the
         * firmware this code was written against.
         */
        status = STATUS_DEVICE_DATA_ERROR;
        goto done;
    }

    for (index = 0; index + 4u <= size; index += 4u) {
        ULONG value = (ULONG)blob[index + 0] | ((ULONG)blob[index + 1] << 8) |
                      ((ULONG)blob[index + 2] << 16) | ((ULONG)blob[index + 3] << 24);

        AppleAopWrite32(sram, offset + index, value);
    }
    Adapter->Telemetry.BootargsPatched = 1;
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_BOOTARGS_WRITE;

    control = AppleAopRead32(Adapter->Mapped[NTASI_AOP_RES_ASC], NTASI_AOP_CPU_CONTROL);
    AppleAopWrite32(Adapter->Mapped[NTASI_AOP_RES_ASC], NTASI_AOP_CPU_CONTROL,
                    ntasi_aop_cpu_run_value(control));

done:
    ExFreePoolWithTag(blob, NTASI_AOP_POOL_TAG);
    return status;
}

/* ----------------------------------------------------- RTKit handshake --- */

/*
 * The AOP's own RTKit boot.  ../AppleRtkit/AppleRtkitRuntimeCore.c is not used
 * here for one concrete reason: it discards every EPMAP bit for an endpoint at
 * or above 0x20, and the AOP publishes its entire AFK block there.  The codec
 * (AppleRtkitCore.c) and the transport (AppleAscCore.c) are reused unchanged.
 */

#define NTASI_AOP_MGMT_START_EP    5u
#define NTASI_AOP_MGMT_SET_IOP_PWR 6u
#define NTASI_AOP_MGMT_IOP_PWR_ACK 7u
#define NTASI_AOP_MGMT_SET_AP_PWR  0x0bu
#define NTASI_AOP_MGMT_AP_PWR_ACK  0x0bu

#define NTASI_AOP_MGMT_START_EP_SHIFT 32u
#define NTASI_AOP_MGMT_START_EP_FLAG  (1ull << 1)

#define NTASI_AOP_PWR_STATE_ON   0x20u
#define NTASI_AOP_PWR_STATE_INIT 0x220u

typedef struct _NTASI_AOP_INBOUND {
    struct ntasi_asc_message Message;
    BOOLEAN Valid;
} NTASI_AOP_INBOUND;

static NTSTATUS AppleAopSend(PNTASI_AOP_ADAPTER Adapter, UCHAR Endpoint, ULONGLONG Payload)
{
    struct ntasi_asc_message message;

    message.payload = Payload;
    message.endpoint = Endpoint;
    if (ntasi_asc_send(&Adapter->Asc, &message) != NTASI_ASC_OK)
        return STATUS_IO_TIMEOUT;
    return STATUS_SUCCESS;
}

/*
 * Receive one message, waiting at most `PollLimit` microseconds.  System
 * endpoints other than management are answered inline with the minimum the
 * coprocessor needs to keep going, because RTKit refuses to boot when syslog /
 * ioreport / crashlog are not started, and those endpoints then ask for
 * buffers.  This driver has no DART mapping to hand them, so it answers every
 * buffer request with a zero DVA, which is what m1n1 does when it does not
 * want the log: the coprocessor treats it as "no buffer" and moves on.
 */
static NTSTATUS AppleAopReceive(PNTASI_AOP_ADAPTER Adapter, ULONG PollLimit,
                                NTASI_AOP_INBOUND *Out)
{
    ULONG polls;

    Out->Valid = FALSE;
    for (polls = 0; polls < PollLimit; polls++) {
        int rc = ntasi_asc_receive(&Adapter->Asc, &Out->Message);

        if (rc == NTASI_ASC_OK) {
            Out->Valid = TRUE;
            /*
             * THE ONLY SETTER FOR RtkitCrashed.  Every inbound message in this
             * driver passes through here, so this is the one place that sees a
             * crashlog frame regardless of which handshake step was waiting.
             *
             * The endpoint is started unconditionally during boot (the
             * `required[]` list below), and RTKit only ever sends on it after
             * the coprocessor has taken a fatal fault -- so traffic arriving
             * here IS the crash report.  We do not decode the payload; the
             * driver has no DART mapping to hand it a log buffer and the fact
             * of the crash is the diagnostic.
             *
             * Before this existed the field was declared, decoded and printed,
             * and never written by any code path -- so it could only ever read
             * 0, which the decoder rendered as "RTKit did not crash".  That is
             * a register reading a plausible value nobody wrote.  The RTKIT_CRASH
             * sampled bit is set on every pass so a clear bit now means "no
             * message was ever received", not "no crash".
             */
            Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_RTKIT_CRASH;
            if (Out->Message.endpoint == NTASI_RTKIT_EP_CRASHLOG)
                Adapter->Telemetry.RtkitCrashed = 1;
            return STATUS_SUCCESS;
        }
        if (rc != NTASI_ASC_NO_MESSAGE)
            return STATUS_IO_DEVICE_ERROR;
        KeStallExecutionProcessor(NTASI_AOP_POLL_STALL_US);
    }
    return STATUS_IO_TIMEOUT;
}

static ULONGLONG AppleAopMgmt(UCHAR Type, ULONGLONG Base)
{
    return ntasi_rtkit_with_mgmt_type(Base, Type);
}

static NTSTATUS AppleAopRtkitBoot(PNTASI_AOP_ADAPTER Adapter)
{
    NTASI_AOP_INBOUND inbound;
    NTSTATUS status;
    uint16_t minVersion = 0;
    uint16_t maxVersion = 0;
    uint16_t wantVersion = 0;
    ULONG guard;
    BOOLEAN epmapDone = FALSE;

    /*
     * Wake.  A core that iBoot left running is already past HELLO, so it will
     * not send one spontaneously; SET_IOP_PWR_STATE = INIT is what makes it
     * re-run the whole HELLO/EPMAP sequence.  This is the single message that
     * makes the ATTACH path work at all, and it is also harmless on a core we
     * just released from reset, which is why both paths converge here.
     */
    status = AppleAopSend(Adapter, NTASI_RTKIT_EP_MGMT,
                          AppleAopMgmt(NTASI_AOP_MGMT_SET_IOP_PWR,
                                       NTASI_AOP_PWR_STATE_INIT));
    if (!NT_SUCCESS(status))
        return status;

    /* HELLO */
    for (guard = 0; guard < 64u; guard++) {
        status = AppleAopReceive(Adapter, NTASI_AOP_MAILBOX_POLL_LIMIT, &inbound);
        if (!NT_SUCCESS(status))
            return status;
        if (inbound.Message.endpoint == NTASI_RTKIT_EP_MGMT &&
            ntasi_rtkit_mgmt_type(inbound.Message.payload) == NTASI_RTKIT_MGMT_HELLO)
            break;
    }
    if (guard >= 64u)
        return STATUS_IO_TIMEOUT;

    ntasi_rtkit_hello_parse(inbound.Message.payload, &minVersion, &maxVersion);
    Adapter->Telemetry.RtkitHelloMinVersion = minVersion;
    Adapter->Telemetry.RtkitHelloMaxVersion = maxVersion;
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_RTKIT_HELLO;
    if (!ntasi_rtkit_hello_negotiate(minVersion, maxVersion, &wantVersion))
        return STATUS_REVISION_MISMATCH;
    Adapter->Telemetry.RtkitNegotiatedVersion = wantVersion;

    status = AppleAopSend(Adapter, NTASI_RTKIT_EP_MGMT,
                          ntasi_rtkit_hello_ack(wantVersion));
    if (!NT_SUCCESS(status))
        return status;

    /* EPMAP: record every endpoint, including the AFK block at 0x20..0x2e. */
    for (guard = 0; guard < 64u && !epmapDone; guard++) {
        uint8_t base = 0;
        uint32_t bitmap = 0;
        bool last = false;
        unsigned int bit;
        ULONGLONG reply;

        status = AppleAopReceive(Adapter, NTASI_AOP_MAILBOX_POLL_LIMIT, &inbound);
        if (!NT_SUCCESS(status))
            return status;
        if (inbound.Message.endpoint != NTASI_RTKIT_EP_MGMT ||
            ntasi_rtkit_mgmt_type(inbound.Message.payload) != NTASI_RTKIT_MGMT_EPMAP)
            continue;

        ntasi_rtkit_epmap_parse(inbound.Message.payload, &base, &bitmap, &last);
        for (bit = 0; bit < 32u; bit++) {
            uint8_t endpoint;

            if ((bitmap & (UINT32_C(1) << bit)) == 0)
                continue;
            endpoint = ntasi_rtkit_epmap_endpoint(base, bit);
            if (endpoint < NTASI_AOP_RTKIT_SYSTEM_ENDPOINT_LIMIT) {
                Adapter->Telemetry.RtkitSystemEndpoints |= (1ul << endpoint);
            } else if (endpoint >= NTASI_AOP_AFK_EP_FIRST &&
                       endpoint < NTASI_AOP_AFK_EP_FIRST + 32u) {
                ULONG slot = (ULONG)endpoint - NTASI_AOP_AFK_EP_FIRST;

                Adapter->Telemetry.RtkitAppEndpoints |= (1ul << slot);
                if (slot < NTASI_AOP_AFK_EP_COUNT)
                    Adapter->Endpoints[slot].Present = TRUE;
            }
        }

        reply = AppleAopMgmt(NTASI_RTKIT_MGMT_EPMAP,
                             (ULONGLONG)base << NTASI_RTKIT_EPMAP_BASE_SHIFT);
        reply |= last ? NTASI_RTKIT_EPMAP_DONE : 1ull;
        status = AppleAopSend(Adapter, NTASI_RTKIT_EP_MGMT, reply);
        if (!NT_SUCCESS(status))
            return status;
        epmapDone = last ? TRUE : FALSE;
    }
    if (!epmapDone)
        return STATUS_IO_TIMEOUT;

    /*
     * A complete EPMAP has been walked, so an endpoint bit that is clear now
     * means "the coprocessor did not advertise it" rather than "we never
     * asked".  Both bitmaps are only interpretable with this bit set.
     */
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_RTKIT_EPMAP;

    /*
     * Start the system endpoints RTKit insists on.  Failure to start one of
     * these is fatal for the coprocessor's own boot, so it is fatal here too.
     */
    {
        static const UCHAR required[] = { NTASI_RTKIT_EP_CRASHLOG,
                                          NTASI_RTKIT_EP_SYSLOG,
                                          NTASI_RTKIT_EP_DEBUG,
                                          NTASI_RTKIT_EP_IOREPORT };
        ULONG index;

        for (index = 0; index < RTL_NUMBER_OF(required); index++) {
            UCHAR endpoint = required[index];

            if ((Adapter->Telemetry.RtkitSystemEndpoints & (1ul << endpoint)) == 0)
                continue;
            status = AppleAopSend(
                Adapter, NTASI_RTKIT_EP_MGMT,
                AppleAopMgmt(NTASI_AOP_MGMT_START_EP,
                             ((ULONGLONG)endpoint << NTASI_AOP_MGMT_START_EP_SHIFT) |
                                 NTASI_AOP_MGMT_START_EP_FLAG));
            if (!NT_SUCCESS(status))
                return status;
        }
    }

    /* Wait for the IOP power acknowledgement, answering log traffic as it comes. */
    for (guard = 0; guard < 256u; guard++) {
        status = AppleAopReceive(Adapter, NTASI_AOP_MAILBOX_POLL_LIMIT, &inbound);
        if (!NT_SUCCESS(status))
            return status;
        if (inbound.Message.endpoint == NTASI_RTKIT_EP_MGMT &&
            ntasi_rtkit_mgmt_type(inbound.Message.payload) ==
                NTASI_AOP_MGMT_IOP_PWR_ACK)
            break;
        /*
         * Anything else at this point is a log endpoint asking for a buffer.
         * Answer with a zero payload of the same management type, which is the
         * "I have nothing for you" reply; the coprocessor proceeds without a
         * log region.  We never map DRAM for the AOP, so this is the only
         * honest answer available.
         */
        if (inbound.Message.endpoint != NTASI_RTKIT_EP_MGMT &&
            inbound.Message.endpoint < NTASI_AOP_RTKIT_SYSTEM_ENDPOINT_LIMIT) {
            (VOID)AppleAopSend(Adapter, (UCHAR)inbound.Message.endpoint,
                               inbound.Message.payload &
                                   ~(ULONGLONG)NTASI_RTKIT_MGMT_TYPE_MASK);
        }
    }
    if (guard >= 256u)
        return STATUS_IO_TIMEOUT;

    status = AppleAopSend(Adapter, NTASI_RTKIT_EP_MGMT,
                          AppleAopMgmt(NTASI_AOP_MGMT_SET_AP_PWR,
                                       NTASI_AOP_PWR_STATE_ON));
    if (!NT_SUCCESS(status))
        return status;

    Adapter->Telemetry.RtkitBooted = 1;
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_RTKIT_BOOTED;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------ AFK endpoint bring-up -- */

static VOID AppleAopFreeShared(PNTASI_AOP_SHARED_BUFFER Buffer)
{
    if (Buffer->Virtual != NULL) {
        MmFreeContiguousMemorySpecifyCache(Buffer->Virtual, Buffer->Length,
                                           MmCached);
        Buffer->Virtual = NULL;
    }
    Buffer->Length = 0;
    Buffer->DeviceAddress = 0;
    Buffer->Physical.QuadPart = 0;
}

/*
 * Allocate a coprocessor-visible buffer.  The device address is the physical
 * address, which is correct ONLY when the aop_dart stream is in bypass; every
 * caller checks Adapter->Telemetry.DataPathState first.  A 42-bit ceiling is
 * imposed because aop.rs sets exactly that DMA mask.
 */
#define NTASI_AOP_DMA_ADDRESS_LIMIT 0x40000000000ull /* 1 << 42 */

static NTSTATUS AppleAopAllocateShared(ULONG Length, PNTASI_AOP_SHARED_BUFFER Buffer)
{
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;

    RtlZeroMemory(Buffer, sizeof(*Buffer));
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(NTASI_AOP_DMA_ADDRESS_LIMIT - 1ull);
    boundary.QuadPart = 0;

    Buffer->Virtual = MmAllocateContiguousMemorySpecifyCache(Length, low, high,
                                                             boundary, MmCached);
    if (Buffer->Virtual == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(Buffer->Virtual, Length);
    Buffer->Physical = MmGetPhysicalAddress(Buffer->Virtual);
    Buffer->DeviceAddress = (ULONGLONG)Buffer->Physical.QuadPart;
    Buffer->Length = Length;
    return STATUS_SUCCESS;
}

static PUCHAR AppleAopRingBase(PNTASI_AOP_AFK_ENDPOINT_STATE State,
                               const struct ntasi_aop_afk_ring *Ring)
{
    return (PUCHAR)State->Shared.Virtual + Ring->offset;
}

static ULONG AppleAopRingLoad32(PNTASI_AOP_AFK_ENDPOINT_STATE State, ULONG Offset)
{
    ULONG value;

    RtlCopyMemory(&value, (PUCHAR)State->Shared.Virtual + Offset, sizeof(value));
    return value;
}

static VOID AppleAopRingStore32(PNTASI_AOP_AFK_ENDPOINT_STATE State, ULONG Offset,
                                ULONG Value)
{
    RtlCopyMemory((PUCHAR)State->Shared.Virtual + Offset, &Value, sizeof(Value));
}

/*
 * Drive one AFK endpoint's handshake to RUNNING.  The state machine and every
 * ring computation live in AppleAopAfkCore; this only moves bytes and rings
 * doorbells.
 */
static NTSTATUS AppleAopAfkStartEndpoint(PNTASI_AOP_ADAPTER Adapter, ULONG Slot)
{
    PNTASI_AOP_AFK_ENDPOINT_STATE state = &Adapter->Endpoints[Slot];
    UCHAR endpoint = (UCHAR)(NTASI_AOP_AFK_EP_FIRST + Slot);
    NTASI_AOP_INBOUND inbound;
    NTSTATUS status;
    ULONG guard;

    if (state->Shared.Virtual != NULL)
        return STATUS_DEVICE_BUSY;
    ntasi_aop_afk_endpoint_init(&state->Core, endpoint);

    status = AppleAopSend(Adapter, NTASI_RTKIT_EP_MGMT,
                          AppleAopMgmt(NTASI_AOP_MGMT_START_EP,
                                       ((ULONGLONG)endpoint
                                        << NTASI_AOP_MGMT_START_EP_SHIFT) |
                                           NTASI_AOP_MGMT_START_EP_FLAG));
    if (!NT_SUCCESS(status))
        return status;

    status = AppleAopSend(Adapter, endpoint, ntasi_aop_afk_msg_init());
    if (!NT_SUCCESS(status))
        return status;
    state->Core.state = NTASI_AOP_EP_INIT_SENT;

    for (guard = 0; guard < 64u; guard++) {
        struct ntasi_aop_afk_event event;
        int rc;

        status = AppleAopReceive(Adapter, NTASI_AOP_HANDSHAKE_POLL_LIMIT, &inbound);
        if (!NT_SUCCESS(status))
            return status;
        if (inbound.Message.endpoint != endpoint)
            continue;

        rc = ntasi_aop_afk_endpoint_recv(&state->Core, inbound.Message.payload, &event);
        if (rc != NTASI_AOP_OK)
            return STATUS_DEVICE_PROTOCOL_ERROR;

        switch (event.action) {
        case NTASI_AOP_ACT_SEND_INIT_ACK:
            status = AppleAopSend(Adapter, endpoint, ntasi_aop_afk_msg_init_ack());
            break;

        case NTASI_AOP_ACT_ALLOC_BUFFER: {
            ULONG length = (ULONG)event.param;
            ULONGLONG doorbell = 0;

            if (length == 0 || length > NTASI_AOP_AFK_BUFFER_MAX)
                return STATUS_DEVICE_PROTOCOL_ERROR;
            if (!NT_SUCCESS(AppleAopDartInspect(Adapter)))
                return STATUS_DEVICE_NOT_READY;
            status = AppleAopAllocateShared(length, &state->Shared);
            if (!NT_SUCCESS(status))
                return status;
            if (ntasi_aop_afk_msg_getbuf_ack(state->Shared.DeviceAddress, &doorbell) !=
                NTASI_AOP_OK) {
                AppleAopFreeShared(&state->Shared);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            KeMemoryBarrier();
            status = AppleAopSend(Adapter, endpoint, doorbell);
            if (!NT_SUCCESS(status))
                AppleAopFreeShared(&state->Shared);
            break;
        }

        case NTASI_AOP_ACT_SET_RX:
        case NTASI_AOP_ACT_SET_TX: {
            struct ntasi_aop_afk_ring ring;
            struct ntasi_aop_afk_event followUp;
            uint32_t bufsz;
            uint32_t offset;
            uint32_t unusedSize = 0;
            BOOLEAN isRx = (event.action == NTASI_AOP_ACT_SET_RX) ? TRUE : FALSE;

            if (state->Shared.Virtual == NULL)
                return STATUS_DEVICE_PROTOCOL_ERROR;
            ntasi_aop_afk_rb_decode_init(event.param, &unusedSize, &offset);
            if (offset + 4u > state->Shared.Length)
                return STATUS_DEVICE_PROTOCOL_ERROR;
            bufsz = AppleAopRingLoad32(state, offset);
            if (ntasi_aop_afk_ring_parse(event.param, bufsz, state->Shared.Length,
                                         &ring) != NTASI_AOP_OK)
                return STATUS_DEVICE_PROTOCOL_ERROR;
            if (ntasi_aop_afk_endpoint_set_ring(&state->Core, isRx ? true : false, &ring,
                                                &followUp) != NTASI_AOP_OK)
                return STATUS_DEVICE_PROTOCOL_ERROR;
            if (followUp.action == NTASI_AOP_ACT_SEND_START)
                status = AppleAopSend(Adapter, endpoint, ntasi_aop_afk_msg_start());
            break;
        }

        case NTASI_AOP_ACT_SEND_START:
            status = AppleAopSend(Adapter, endpoint, ntasi_aop_afk_msg_start());
            break;

        case NTASI_AOP_ACT_DRAIN_RX:
        case NTASI_AOP_ACT_NONE:
        default:
            break;
        }

        if (!NT_SUCCESS(status))
            return status;
        if (state->Core.state == NTASI_AOP_EP_RUNNING) {
            state->Running = TRUE;
            Adapter->Telemetry.AfkEndpointsStarted |= (1ul << Slot);
            return STATUS_SUCCESS;
        }
        if (state->Core.state == NTASI_AOP_EP_FAILED)
            return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    return STATUS_IO_TIMEOUT;
}

static VOID AppleAopAfkStopEndpoint(PNTASI_AOP_ADAPTER Adapter,
                                    PNTASI_AOP_AFK_ENDPOINT_STATE State)
{
    NTASI_AOP_INBOUND inbound;
    ULONG poll;

    State->Present = FALSE;
    State->Running = FALSE;
    if (State->Shared.Virtual == NULL)
        return;
    if (!NT_SUCCESS(AppleAopSend(Adapter, State->Core.index,
                                 ntasi_aop_afk_msg_shutdown())))
        return;

    for (poll = 0; poll < NTASI_AOP_CALL_POLL_LIMIT; poll++) {
        NTSTATUS status = AppleAopReceive(Adapter, 1u, &inbound);

        if (status == STATUS_IO_TIMEOUT)
            continue;
        if (!NT_SUCCESS(status))
            return;
        if (inbound.Message.endpoint == State->Core.index &&
            ntasi_aop_afk_msg_opcode(inbound.Message.payload) ==
                NTASI_AOP_AFK_OPC_SHUTDOWN_ACK) {
            AppleAopFreeShared(&State->Shared);
            return;
        }
    }
    /* Retain the pages while firmware may still DMA to them. */
}

/* -------------------------------------------------------- EPIC traffic --- */

/*
 * Read one queue entry out of an endpoint's RX ring.  Returns
 * STATUS_NO_MORE_ENTRIES when the ring is empty.  Every offset comes from the
 * host-tested core; nothing here computes a ring pointer by hand.
 */
static NTSTATUS AppleAopEpicReadEntry(PNTASI_AOP_AFK_ENDPOINT_STATE State,
                                      PUCHAR Buffer, ULONG BufferLength,
                                      PULONG OutLength, PULONG OutChannel,
                                      PULONG OutType)
{
    const struct ntasi_aop_afk_ring *ring = &State->Core.rx;
    ULONG rptr;
    ULONG wptr;
    PUCHAR data;
    uint32_t size = 0;
    uint32_t channel = 0;
    uint32_t type = 0;
    ULONG entryOffset;
    uint32_t nextRptr = 0;

    if (State->Shared.Virtual == NULL || ring->buf_size == 0)
        return STATUS_DEVICE_NOT_READY;

    rptr = AppleAopRingLoad32(State, ntasi_aop_afk_ring_rptr_offset(ring));
    wptr = AppleAopRingLoad32(State, ntasi_aop_afk_ring_wptr_offset(ring));
    if (rptr == wptr)
        return STATUS_NO_MORE_ENTRIES;
    if (rptr >= ring->buf_size)
        return STATUS_DEVICE_DATA_ERROR;

    data = AppleAopRingBase(State, ring) +
           (ntasi_aop_afk_ring_data_offset(ring) - ring->offset);

    entryOffset = rptr;
    if (ntasi_aop_afk_qe_parse(data + entryOffset, NTASI_AOP_QE_SIZE, &size, &channel,
                               &type) != NTASI_AOP_OK)
        return STATUS_DEVICE_DATA_ERROR;

    /*
     * The producer restarts an entry at offset 0 when it will not fit; the core
     * decides, and the header must then be read again from the top.
     */
    if (ntasi_aop_afk_rx_rewinds(ring, rptr, size)) {
        entryOffset = 0;
        if (ntasi_aop_afk_qe_parse(data, NTASI_AOP_QE_SIZE, &size, &channel, &type) !=
            NTASI_AOP_OK)
            return STATUS_DEVICE_DATA_ERROR;
    }

    if (size > BufferLength)
        return STATUS_BUFFER_TOO_SMALL;
    if (entryOffset + NTASI_AOP_QE_SIZE + size > ring->buf_size)
        return STATUS_DEVICE_DATA_ERROR;

    RtlCopyMemory(Buffer, data + entryOffset + NTASI_AOP_QE_SIZE, size);

    if (ntasi_aop_afk_rx_advance(ring, entryOffset, size, &nextRptr) != NTASI_AOP_OK)
        return STATUS_DEVICE_DATA_ERROR;
    KeMemoryBarrier();
    AppleAopRingStore32(State, ntasi_aop_afk_ring_rptr_offset(ring), nextRptr);

    *OutLength = size;
    *OutChannel = channel;
    *OutType = type;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAopEpicWriteEntry(PNTASI_AOP_ADAPTER Adapter,
                                       PNTASI_AOP_AFK_ENDPOINT_STATE State,
                                       ULONG Channel, ULONG Type, const UCHAR *Payload,
                                       ULONG PayloadLength)
{
    const struct ntasi_aop_afk_ring *ring = &State->Core.tx;
    struct ntasi_aop_afk_tx_plan plan;
    ULONG rptr;
    ULONG wptr;
    PUCHAR data;
    UCHAR header[NTASI_AOP_QE_SIZE];

    if (State->Shared.Virtual == NULL || ring->buf_size == 0)
        return STATUS_DEVICE_NOT_READY;

    rptr = AppleAopRingLoad32(State, ntasi_aop_afk_ring_rptr_offset(ring));
    wptr = AppleAopRingLoad32(State, ntasi_aop_afk_ring_wptr_offset(ring));

    if (ntasi_aop_afk_tx_plan(ring, rptr, wptr, PayloadLength, &plan) != NTASI_AOP_OK)
        return STATUS_DEVICE_BUSY;
    if (plan.rewound && wptr + NTASI_AOP_QE_SIZE > ring->buf_size)
        return STATUS_INTERNAL_ERROR;
    if (ntasi_aop_afk_qe_pack(Channel, Type, PayloadLength, header, sizeof(header)) !=
        NTASI_AOP_OK)
        return STATUS_INTERNAL_ERROR;

    data = AppleAopRingBase(State, ring) +
           (ntasi_aop_afk_ring_data_offset(ring) - ring->offset);

    if (plan.rewound)
        RtlCopyMemory(data + wptr, header, sizeof(header));
    RtlCopyMemory(data + plan.entry_offset, header, sizeof(header));
    RtlCopyMemory(data + plan.payload_offset, Payload, PayloadLength);
    KeMemoryBarrier();
    AppleAopRingStore32(State, ntasi_aop_afk_ring_wptr_offset(ring), plan.next_wptr);
    KeMemoryBarrier();

    return AppleAopSend(Adapter, State->Core.index,
                        ntasi_aop_afk_msg_send(plan.next_wptr));
}

/*
 * Issue one EPIC wrapped call and wait for its reply.  `Payload` already
 * carries the AudioAttachDevice / AudioSetDeviceProp prologue built by
 * AppleAopAudioCore; this only wraps it in an EPIC notify header and matches
 * the reply by tag.
 */
static NTSTATUS AppleAopEpicCall(PNTASI_AOP_ADAPTER Adapter, const UCHAR *Payload,
                                 ULONG PayloadLength, PULONG OutRetcode)
{
    PNTASI_AOP_AFK_ENDPOINT_STATE state;
    ULONG slot;
    UCHAR *message = NULL;
    UCHAR *reply = NULL;
    ULONG messageLength;
    uint16_t tag = 0;
    NTSTATUS status;
    ULONG guard;

    if (!Adapter->AudioServiceFound)
        return STATUS_DEVICE_NOT_READY;
    slot = (ULONG)Adapter->AudioEndpoint - NTASI_AOP_AFK_EP_FIRST;
    if (slot >= NTASI_AOP_AFK_EP_COUNT)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    state = &Adapter->Endpoints[slot];

    if (ntasi_aop_call_alloc(&Adapter->Calls, NTASI_AOP_EPIC_SUBTYPE_WRAPPED_CALL,
                             &tag) != NTASI_AOP_OK)
        return STATUS_INSUFFICIENT_RESOURCES;

    messageLength = NTASI_AOP_EPIC_HEADER_SIZE + PayloadLength;
    message = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, messageLength,
                                       NTASI_AOP_POOL_TAG);
    reply = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, NTASI_AOP_AFK_BUFFER_MAX,
                                     NTASI_AOP_POOL_TAG);
    if (message == NULL || reply == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto done;
    }

    if (ntasi_aop_epic_build_notify(state->Core.seq++, NTASI_AOP_EPIC_SUBTYPE_WRAPPED_CALL,
                                    tag, PayloadLength, message,
                                    NTASI_AOP_EPIC_HEADER_SIZE) != NTASI_AOP_OK) {
        status = STATUS_INTERNAL_ERROR;
        goto done;
    }
    RtlCopyMemory(message + NTASI_AOP_EPIC_HEADER_SIZE, Payload, PayloadLength);

    status = AppleAopEpicWriteEntry(Adapter, state, Adapter->AudioChannel,
                                    NTASI_AOP_EPIC_TYPE_NOTIFY, message, messageLength);
    if (!NT_SUCCESS(status))
        goto done;

    for (guard = 0; guard < 4096u; guard++) {
        struct ntasi_aop_epic_header header;
        struct ntasi_aop_reply parsed;
        ULONG length = 0;
        ULONG channel = 0;
        ULONG type = 0;

        status = AppleAopEpicReadEntry(state, reply, NTASI_AOP_AFK_BUFFER_MAX, &length,
                                       &channel, &type);
        if (status == STATUS_NO_MORE_ENTRIES) {
            KeStallExecutionProcessor(NTASI_AOP_POLL_STALL_US * 50u);
            status = STATUS_IO_TIMEOUT;
            continue;
        }
        if (!NT_SUCCESS(status))
            goto done;
        if (ntasi_aop_epic_header_decode(reply, length, &header) != NTASI_AOP_OK)
            continue;
        if (header.category != NTASI_AOP_EPIC_CATEGORY_REPLY || header.tag != tag)
            continue;
        if (ntasi_aop_reply_parse(&header, reply + NTASI_AOP_EPIC_HEADER_SIZE,
                                  length - NTASI_AOP_EPIC_HEADER_SIZE,
                                  &parsed) != NTASI_AOP_OK) {
            status = STATUS_DEVICE_DATA_ERROR;
            goto done;
        }
        (VOID)ntasi_aop_call_complete(&Adapter->Calls, tag, parsed.retcode);
        if (OutRetcode != NULL)
            *OutRetcode = parsed.retcode;
        Adapter->Telemetry.AudioLastRetcode = parsed.retcode;
        Adapter->Telemetry.AudioLastRetcodeValid = 1;
        Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_AUDIO_RETCODE;
        status = (parsed.retcode == 0) ? STATUS_SUCCESS : STATUS_DEVICE_DATA_ERROR;
        goto done;
    }
    status = STATUS_IO_TIMEOUT;

done:
    (VOID)ntasi_aop_call_release(&Adapter->Calls, tag);
    if (message != NULL)
        ExFreePoolWithTag(message, NTASI_AOP_POOL_TAG);
    if (reply != NULL)
        ExFreePoolWithTag(reply, NTASI_AOP_POOL_TAG);
    return status;
}

/*
 * Look for the "aop-audio" service announcement on every running AFK endpoint.
 * The endpoint number is a firmware property, not an architectural constant, so
 * the driver matches on the announced NAME.  aop.rs does the same.
 */
static NTSTATUS AppleAopFindAudioService(PNTASI_AOP_ADAPTER Adapter)
{
    UCHAR *buffer = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             NTASI_AOP_AFK_BUFFER_MAX,
                                             NTASI_AOP_POOL_TAG);
    ULONG slot;
    ULONG sweep;
    NTSTATUS status = STATUS_NOT_FOUND;

    if (buffer == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    for (sweep = 0; sweep < 512u && !Adapter->AudioServiceFound; sweep++) {
        BOOLEAN sawAnything = FALSE;

        for (slot = 0; slot < NTASI_AOP_AFK_EP_COUNT; slot++) {
            PNTASI_AOP_AFK_ENDPOINT_STATE state = &Adapter->Endpoints[slot];
            struct ntasi_aop_epic_header header;
            struct ntasi_aop_service_announce announce;
            ULONG length = 0;
            ULONG channel = 0;
            ULONG type = 0;
            NTSTATUS read;

            if (!state->Running)
                continue;
            read = AppleAopEpicReadEntry(state, buffer, NTASI_AOP_AFK_BUFFER_MAX,
                                         &length, &channel, &type);
            if (read == STATUS_NO_MORE_ENTRIES)
                continue;
            if (!NT_SUCCESS(read))
                continue;
            sawAnything = TRUE;

            if (ntasi_aop_epic_header_decode(buffer, length, &header) != NTASI_AOP_OK)
                continue;
            if (header.category != NTASI_AOP_EPIC_CATEGORY_REPORT ||
                header.subtype != NTASI_AOP_EPIC_SUBTYPE_STD_SERVICE)
                continue;
            if (ntasi_aop_service_announce_parse(buffer + NTASI_AOP_EPIC_HEADER_SIZE,
                                                 length - NTASI_AOP_EPIC_HEADER_SIZE,
                                                 &announce) != NTASI_AOP_OK)
                continue;
            if (!ntasi_aop_service_is_audio(&announce))
                continue;

            Adapter->AudioEndpoint = state->Core.index;
            Adapter->AudioChannel = announce.channel;
            Adapter->AudioServiceFound = TRUE;
            Adapter->Telemetry.AudioEndpoint = state->Core.index;
            Adapter->Telemetry.AudioChannel = announce.channel;
            Adapter->Telemetry.AudioServiceFound = 1;
            Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_AUDIO_SERVICE;
            status = STATUS_SUCCESS;
            break;
        }
        if (!sawAnything)
            KeStallExecutionProcessor(NTASI_AOP_POLL_STALL_US * 200u);
    }

    ExFreePoolWithTag(buffer, NTASI_AOP_POOL_TAG);
    return status;
}

/* -------------------------------------------------- PDM configuration ---- */

/* The PDM message dominates every other EPIC payload this driver builds. */
C_ASSERT(NTASI_AOP_PDM_MESSAGE_LEN >= NTASI_AOP_DECIMATOR_MESSAGE_LEN);
C_ASSERT(NTASI_AOP_PDM_MESSAGE_LEN >= NTASI_AOP_ATTACH_DEVICE_BUF_LEN);
C_ASSERT(NTASI_AOP_PDM_MESSAGE_LEN >= NTASI_AOP_LPAI_MESSAGE_LEN);
C_ASSERT(NTASI_AOP_PDM_MESSAGE_LEN >= NTASI_AOP_POWER_MESSAGE_LEN);


/*
 * Try to read the PDM parameter set out of the ACPI APDM buffer method.
 *
 * AOPA.asl does not emit APDM today -- filling it in means transcribing the
 * dc-2400000 `coefficients` property out of a private ADT capture -- so on
 * every machine this driver has ever seen, this function returns FALSE and the
 * caller uses the compiled-in table verified against J316s and J414s.
 *
 * It is implemented anyway, and not as a gesture: the moment a generator for
 * APDM exists, a machine whose coefficients differ from J414s picks them up
 * without a driver rebuild.  The alternative -- leaving the read unwritten and
 * the fallback silent -- is a driver that would configure the wrong front end
 * on the first machine that is not this one.
 *
 * Every failure means "no blob", which the caller reads as "use the fallback":
 * a missing method, an ACPI implementation that does not answer, a reply that
 * is not a single Buffer argument, or a blob the host-tested parser rejects.
 * There is no path here that half-applies a blob.
 */
static BOOLEAN AppleAopReadAcpiPdmBlob(PNTASI_AOP_ADAPTER Adapter,
                                       struct ntasi_aop_pdm_params *Params)
{
    union {
        ULONG64 Alignment;
        UCHAR Bytes[sizeof(ACPI_EVAL_OUTPUT_BUFFER) + NTASI_AOP_APDM_MAX_LEN];
    } reply;
    ACPI_EVAL_INPUT_BUFFER input;
    WDF_MEMORY_DESCRIPTOR inputDescriptor;
    WDF_MEMORY_DESCRIPTOR outputDescriptor;
    WDF_REQUEST_SEND_OPTIONS options;
    const ACPI_EVAL_OUTPUT_BUFFER *output;
    const ACPI_METHOD_ARGUMENT *argument;
    ULONG_PTR returned = 0;
    ULONG headerBytes;
    NTSTATUS status;

    if (Adapter->Device == NULL)
        return FALSE;

    RtlZeroMemory(&reply, sizeof(reply));
    RtlZeroMemory(&input, sizeof(input));
    input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(input.MethodName, "APDM", sizeof(input.MethodName));

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inputDescriptor, &input, (ULONG)sizeof(input));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outputDescriptor, reply.Bytes,
                                      (ULONG)sizeof(reply.Bytes));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options, WDF_REL_TIMEOUT_IN_SEC(NTASI_AOP_ACPI_EVAL_TIMEOUT_SECONDS));

    /* Internal, not public: IOCTL_ACPI_EVAL_METHOD is an internal device
     * control, and the local I/O target is the ACPI-enumerated PDO below this
     * device -- nothing has to be opened or looked up by name. */
    status = WdfIoTargetSendInternalIoctlSynchronously(
        WdfDeviceGetIoTarget(Adapter->Device), NULL, IOCTL_ACPI_EVAL_METHOD,
        &inputDescriptor, &outputDescriptor, &options, &returned);
    if (!NT_SUCCESS(status))
        return FALSE;

    headerBytes = (ULONG)FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument);
    if (returned < headerBytes)
        return FALSE;

    output = (const ACPI_EVAL_OUTPUT_BUFFER *)reply.Bytes;
    if (output->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE)
        return FALSE;
    if (output->Count != 1u)
        return FALSE;
    if (output->Length > returned || output->Length > sizeof(reply.Bytes))
        return FALSE;
    if (output->Length < headerBytes + FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data))
        return FALSE;

    argument = &output->Argument[0];
    if (argument->Type != ACPI_METHOD_ARGUMENT_BUFFER)
        return FALSE;
    /* The declared payload has to fit inside what acpi.sys actually returned;
     * this is the one length in the reply that firmware controls. */
    if ((ULONG)argument->DataLength >
        output->Length - headerBytes - FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data))
        return FALSE;

    if (ntasi_aop_apdm_parse(argument->Data, (size_t)argument->DataLength, Params) !=
        NTASI_AOP_OK)
        return FALSE;

    return TRUE;
}

/*
 * The PDM parameter set.  Preference order:
 *   1. the ACPI APDM buffer, which is the machine's own ADT data passed
 *      through by Mu;
 *   2. the compiled-in values shared by J316s and J414s.
 * Either way the result is validated against filterLengths and the driver
 * refuses to configure the front end on a mismatch.  The "ADT says 100, Asahi
 * says 120" question is settled in AppleAopAudioCore.h: 120 is the wire array's
 * capacity and 100 is the tap count filterLengths implies.
 */
NTSTATUS AppleAopReadPdmParams(PNTASI_AOP_ADAPTER Adapter)
{
    uint32_t implied;

    /*
     * ACPI first, the compiled-in table second. Both go through the
     * same validation below, so a blob that disagrees with filterLengths is
     * refused rather than trusted for having come from firmware.
     */
    if (AppleAopReadAcpiPdmBlob(Adapter, &Adapter->Pdm)) {
        Adapter->PdmFromAcpi = TRUE;
    } else {
        ntasi_aop_pdm_params_default(&Adapter->Pdm);
        Adapter->PdmFromAcpi = FALSE;
    }

    implied = ntasi_aop_pdm_tap_count(Adapter->Pdm.filter_lengths);
    if (ntasi_aop_pdm_params_validate(&Adapter->Pdm) != NTASI_AOP_OK ||
        implied != Adapter->Pdm.coefficient_count) {
        Adapter->PdmValidated = FALSE;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Adapter->PdmValidated = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAopConfigureAudio(PNTASI_AOP_ADAPTER Adapter)
{
    UCHAR buffer[NTASI_AOP_PDM_MESSAGE_LEN];
    size_t length = 0;
    NTSTATUS status;

    /*
     * The PDM message is the largest of the four; the others are built into
     * the same stack buffer.  These are compile-time checks, not runtime ones:
     * a shrunken message length must break the build, not the microphone.
     */

    /* AudioAttachDevice(pdm0), (hpai), (lpai) -- aop_audio.rs probe order. */
    {
        static const uint32_t devices[] = { NTASI_AOP_DEV_PDM0, NTASI_AOP_DEV_HPAI,
                                            NTASI_AOP_DEV_LPAI };
        ULONG index;

        for (index = 0; index < RTL_NUMBER_OF(devices); index++) {
            if (ntasi_aop_build_attach_device(devices[index], buffer, sizeof(buffer),
                                              &length) != NTASI_AOP_OK)
                return STATUS_INTERNAL_ERROR;
            status = AppleAopEpicCall(Adapter, buffer, (ULONG)length, NULL);
            if (!NT_SUCCESS(status))
                return status;
        }
    }
    Adapter->AudioAttached = TRUE;
    Adapter->Telemetry.AudioAttached = 1;
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_AUDIO_ATTACH;

    if (ntasi_aop_build_lpai_message(buffer, sizeof(buffer), &length) != NTASI_AOP_OK)
        return STATUS_INTERNAL_ERROR;
    status = AppleAopEpicCall(Adapter, buffer, (ULONG)length, NULL);
    if (!NT_SUCCESS(status))
        return status;

    if (!Adapter->PdmValidated)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    if (ntasi_aop_build_pdm_message(&Adapter->Pdm, buffer, sizeof(buffer), &length) !=
        NTASI_AOP_OK)
        return STATUS_INTERNAL_ERROR;
    status = AppleAopEpicCall(Adapter, buffer, (ULONG)length, NULL);
    if (!NT_SUCCESS(status))
        return status;

    if (ntasi_aop_build_decimator_message(&Adapter->Pdm, buffer, sizeof(buffer),
                                          &length) != NTASI_AOP_OK)
        return STATUS_INTERNAL_ERROR;
    status = AppleAopEpicCall(Adapter, buffer, (ULONG)length, NULL);
    if (!NT_SUCCESS(status))
        return status;

    Adapter->AudioConfigured = TRUE;
    Adapter->Telemetry.AudioConfigured = 1;
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_AUDIO_CONFIG;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAopSetPowerState(PNTASI_AOP_ADAPTER Adapter,
                                      enum ntasi_aop_pstate From,
                                      enum ntasi_aop_pstate To)
{
    static ULONG cookie = 1;
    UCHAR buffer[NTASI_AOP_POWER_MESSAGE_LEN];
    size_t length = 0;
    uint32_t target = 0;
    uint32_t unk1 = 0;

    if (ntasi_aop_pstate_transition(From, To, &target, &unk1) != NTASI_AOP_OK)
        return STATUS_INVALID_DEVICE_STATE;
    if (ntasi_aop_build_power_message(cookie++, target, unk1, buffer, sizeof(buffer),
                                      &length) != NTASI_AOP_OK)
        return STATUS_INTERNAL_ERROR;
    return AppleAopEpicCall(Adapter, buffer, (ULONG)length, NULL);
}

/* ------------------------------------------------------ aop_dart state --- */

/*
 * aop_dart is READ ONLY here.  The driver decides whether the capture ring can
 * be reached at all and, if not, says why.  It does NOT install page tables.
 *
 * Installing a translation into a DART whose domain was inherited from the
 * boot chain is exactly the operation this project has repeatedly found to be
 * silent when wrong, and the AppleDart driver's own client server is scoped to
 * the wireless SID-1 handoff, not to this DART.  So: bypass is usable, and
 * anything else is refused with a named reason that one boot can confirm.
 *
 * T6000 uses the T8020 register layout. See m1n1 src/dart.c and
 * Asahi Linux's apple-dart.c and t600x-die0.dtsi for the register and SID
 * assignments.
 */
#define NTASI_AOP_DART_T6000_STREAM_ENABLE  0x00fcu
#define NTASI_AOP_DART_T6000_BYPASS_SUPPORT 0x00000001u

typedef struct _NTASI_AOP_DART_LAYOUT {
    ULONG TcrBase;
    ULONG TtbrBase;
    ULONG TtbrStride;
    ULONG AdmacSid;
    ULONG TranslateOrRemap;
    ULONG BypassDart;
} NTASI_AOP_DART_LAYOUT;

static const NTASI_AOP_DART_LAYOUT AppleAopDartT6000 = {
    0x0100u, 0x0200u, 0x0010u, 7u,
    (1u << 7) | (1u << 24), (1u << 8)
};

static const NTASI_AOP_DART_LAYOUT AppleAopDartT8110 = {
    NTASI_DART_T8110_TCR_BASE_OFFSET, NTASI_DART_T8110_TTBR_BASE_OFFSET,
    NTASI_DART_T8110_TTBR_STRIDE, NTASI_AOP_DART_STREAM_ADMAC,
    NTASI_DART_T8110_TCR_TRANSLATE_ENABLE | (1u << 7), (1u << 1)
};

static VOID AppleAopDartReadTcr(PNTASI_AOP_ADAPTER Adapter,
                               const NTASI_AOP_DART_LAYOUT *Layout)
{
    PVOID dart = Adapter->Mapped[NTASI_AOP_RES_DART];

    Adapter->Telemetry.DartTcrStreamAop =
        AppleAopRead32(dart, Layout->TcrBase + NTASI_AOP_DART_STREAM_AOP * 4u);
    Adapter->Telemetry.DartTcrStreamAdmac =
        AppleAopRead32(dart, Layout->TcrBase + Layout->AdmacSid * 4u);
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_DART_TCR;
}

NTSTATUS AppleAopDartInspect(PNTASI_AOP_ADAPTER Adapter)
{
    const NTASI_AOP_DART_LAYOUT *layout =
        Adapter->IsT6000 ? &AppleAopDartT6000 : &AppleAopDartT8110;
    PVOID dart = Adapter->Mapped[NTASI_AOP_RES_DART];
    NTASI_AOP_DATAPATH_STATE state = NtasiAopDataPathBlockedNoDart;
    ULONG log2PageSize;
    ULONG enabledStreams = 0;
    ULONG requiredStreams = 0;
    BOOLEAN geometryValid;

    if (dart == NULL)
        goto done;

    Adapter->Telemetry.DartParams1 = AppleAopRead32(dart, NTASI_DART_T8110_PARAMS1_OFFSET);
    Adapter->Telemetry.DartParams2 = AppleAopRead32(dart, NTASI_DART_T8110_PARAMS2_OFFSET);
    log2PageSize =
        (Adapter->Telemetry.DartParams1 & NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_MASK) >>
        NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_SHIFT;
    if (Adapter->IsT6000) {
        geometryValid =
            (Adapter->Telemetry.DartParams2 & NTASI_AOP_DART_T6000_BYPASS_SUPPORT) != 0;
        enabledStreams = AppleAopRead32(dart, NTASI_AOP_DART_T6000_STREAM_ENABLE);
        requiredStreams = (1u << NTASI_AOP_DART_STREAM_AOP) | (1u << layout->AdmacSid);
    } else {
        Adapter->Telemetry.DartParams3 = AppleAopRead32(dart, NTASI_DART_T8110_PARAMS3_OFFSET);
        Adapter->Telemetry.DartParams4 = AppleAopRead32(dart, NTASI_DART_T8110_PARAMS4_OFFSET);
        Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_DART_PARAMS;
        geometryValid =
            (Adapter->Telemetry.DartParams4 & NTASI_DART_T8110_PARAMS4_SID_COUNT_MASK) >=
            NTASI_AOP_DART_MIN_STREAMS;
    }

    AppleAopDartReadTcr(Adapter, layout);
    Adapter->Telemetry.DartTtbrStreamAop =
        AppleAopRead32(dart, layout->TtbrBase + NTASI_AOP_DART_STREAM_AOP * layout->TtbrStride);
    Adapter->Telemetry.DartTtbrStreamAdmac =
        AppleAopRead32(dart, layout->TtbrBase + layout->AdmacSid * layout->TtbrStride);
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_DART_TTBR;

    if (!geometryValid || log2PageSize != NTASI_DART_T8110_PAGE_SHIFT)
        state = NtasiAopDataPathBlockedParams;
    else if (((Adapter->Telemetry.DartTcrStreamAop |
               Adapter->Telemetry.DartTcrStreamAdmac) & layout->TranslateOrRemap) != 0)
        state = NtasiAopDataPathBlockedTranslate;
    else if (((Adapter->Telemetry.DartTcrStreamAop &
               Adapter->Telemetry.DartTcrStreamAdmac) & layout->BypassDart) == 0 ||
             (enabledStreams & requiredStreams) != requiredStreams)
        state = NtasiAopDataPathBlockedStreamOff;
    else
        state = NtasiAopDataPathBypass;

done:
    Adapter->Telemetry.DataPathState = state;
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_DATAPATH;
    return state == NtasiAopDataPathBypass ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

/* ------------------------------------------------------------ bring-up --- */

NTSTATUS AppleAopBringUp(PNTASI_AOP_ADAPTER Adapter)
{
    NTSTATUS status;
    ULONG slot;

    Adapter->Mailbox = (PUCHAR)Adapter->Mapped[NTASI_AOP_RES_ASC] + NTASI_AOP_MBOX_OFFSET;

    status = AppleAopProbeBoot(Adapter);
    if (!NT_SUCCESS(status))
        return status;

    /* The AOP has no power domain: there is no ps_aop to raise first. */

    if (ntasi_asc_init_variant(&Adapter->Asc, &AppleAopAscOps, &ntasi_asc_hw_v4, Adapter,
                               NTASI_AOP_MAILBOX_POLL_LIMIT) != NTASI_ASC_OK)
        return STATUS_INTERNAL_ERROR;
    Adapter->AscReady = TRUE;

    switch (Adapter->BootPlan.mode) {
    case NTASI_AOP_BOOT_COLD:
        status = AppleAopPatchBootargsAndStart(Adapter);
        if (!NT_SUCCESS(status))
            return status;
        break;
    case NTASI_AOP_BOOT_ATTACH:
        /* Write nothing.  The wake message below is the whole attach. */
        break;
    case NTASI_AOP_BOOT_REFUSE:
    default:
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * Drain whatever the previous owner left in the IOP mailbox before HELLO.
     * A dirty mailbox desynchronises the handshake and the failure looks like a
     * protocol error a hundred messages later.
     */
    if (Adapter->BootPlan.mailbox_dirty) {
        NTASI_AOP_INBOUND drop;
        ULONG guard;

        for (guard = 0; guard < 64u; guard++) {
            if (ntasi_asc_receive(&Adapter->Asc, &drop.Message) != NTASI_ASC_OK)
                break;
        }
    }

    status = AppleAopRtkitBoot(Adapter);
    if (!NT_SUCCESS(status)) {
        Adapter->Telemetry.RtkitLastError = (LONG)status;
        Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_RTKIT_ERROR;
        return status;
    }

    ntasi_aop_call_table_init(&Adapter->Calls);

    for (slot = 0; slot < NTASI_AOP_AFK_EP_COUNT; slot++) {
        if (!Adapter->Endpoints[slot].Present)
            continue;
        /*
         * One endpoint refusing to start is not fatal: the AOP publishes
         * accelerometer, gyro, ALS and wake-hint endpoints this driver has no
         * use for, and a machine that lacks one of them must still reach the
         * microphone.
         */
        (VOID)AppleAopAfkStartEndpoint(Adapter, slot);
    }

    status = AppleAopFindAudioService(Adapter);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleAopReadPdmParams(Adapter);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleAopConfigureAudio(Adapter);
    if (!NT_SUCCESS(status))
        return status;

    return STATUS_SUCCESS;
}

VOID AppleAopTearDown(PNTASI_AOP_ADAPTER Adapter)
{
    ULONG slot;

    AppleAopCaptureStop(Adapter);
    AppleAopCaptureRelease(Adapter);

    for (slot = 0; slot < NTASI_AOP_AFK_EP_COUNT; slot++)
        AppleAopAfkStopEndpoint(Adapter, &Adapter->Endpoints[slot]);

    /*
     * The coprocessor is deliberately NOT stopped.  On an ATTACH boot it was
     * running before this driver existed and something else may still depend on
     * it; on a COLD boot, halting it would leave the firmware mid-state with no
     * way to tell the difference next time.  aop.rs never stops it either.
     */
    Adapter->AscReady = FALSE;
    Adapter->AudioServiceFound = FALSE;
    Adapter->AudioAttached = FALSE;
    Adapter->AudioConfigured = FALSE;
}

/*
 * Back from D3. A running AOP kept its session, so nothing is sent to it. One
 * that hibernation left halted starts again from the loader's image; the
 * capture ring belongs to the stream and is kept. Caller holds TransportLock.
 */
VOID AppleAopResume(PNTASI_AOP_ADAPTER Adapter, BOOLEAN Hibernated)
{
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    ULONG slot;

    switch (ntasi_aop_resume_plan(AppleAopRead32(Adapter->Mapped[NTASI_AOP_RES_ASC],
                                                 NTASI_AOP_CPU_CONTROL),
                                  Hibernated != FALSE)) {
    case NTASI_AOP_RESUME_LIVE:
        return;
    case NTASI_AOP_RESUME_RESTART:
        status = STATUS_SUCCESS;
        break;
    case NTASI_AOP_RESUME_LOST:
    default:
        break;
    }

    Adapter->AscReady = FALSE;
    Adapter->AudioServiceFound = FALSE;
    Adapter->AudioAttached = FALSE;
    Adapter->AudioConfigured = FALSE;
    for (slot = 0; slot < NTASI_AOP_AFK_EP_COUNT; slot++) {
        AppleAopFreeShared(&Adapter->Endpoints[slot].Shared);
        RtlZeroMemory(&Adapter->Endpoints[slot], sizeof(Adapter->Endpoints[slot]));
    }

    if (NT_SUCCESS(status))
        status = AppleAopDartInspect(Adapter);
    if (NT_SUCCESS(status))
        status = AppleAopBringUp(Adapter);
    if (!NT_SUCCESS(status))
        DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAopAudio: no capture after resume, status 0x%08x\n",
                   (ULONG)status);
}

/* --------------------------------------------------------- ADMAC ring ---- */

static ULONG AppleAopAdmacRead(PNTASI_AOP_ADAPTER Adapter, ULONG Offset)
{
    return AppleAopRead32(Adapter->Mapped[NTASI_AOP_RES_ADMAC], Offset);
}

static VOID AppleAopAdmacWrite(PNTASI_AOP_ADAPTER Adapter, ULONG Offset, ULONG Value)
{
    AppleAopWrite32(Adapter->Mapped[NTASI_AOP_RES_ADMAC], Offset, Value);
}

static NTSTATUS AppleAopAdmacSubmitDescriptor(PNTASI_AOP_ADAPTER Adapter)
{
    uint64_t address = 0;
    uint32_t length = 0;
    uint64_t next = 0;
    uint32_t words[4];
    ULONG channel = ntasi_aop_capture_channel();
    ULONG index;

    if (ntasi_aop_capture_next_descriptor(&Adapter->Plan, Adapter->Ring.DeviceAddress,
                                          Adapter->Submitted, &address, &length,
                                          &next) != NTASI_AOP_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    ntasi_admac_desc_words(address, length, NTASI_ADMAC_FLAG_DESC_NOTIFY, words);
    for (index = 0; index < RTL_NUMBER_OF(words); index++)
        AppleAopAdmacWrite(Adapter, ntasi_admac_reg_desc_write(channel), words[index]);

    Adapter->Submitted = next;
    return STATUS_SUCCESS;
}

NTSTATUS AppleAopCaptureConfigure(PNTASI_AOP_ADAPTER Adapter, ULONG PeriodBytes,
                                  ULONG Periods)
{
    NTSTATUS status;

    if (Adapter->Telemetry.DataPathState != NtasiAopDataPathBypass)
        return STATUS_DEVICE_NOT_READY;

    if (ntasi_aop_capture_plan(NTASI_AOP_MIC_RATE, NTASI_AOP_MIC_CHANNELS, PeriodBytes,
                               Periods, &Adapter->Plan) != NTASI_AOP_OK)
        return STATUS_INVALID_PARAMETER;

    AppleAopCaptureRelease(Adapter);

    status = AppleAopAllocateShared(Adapter->Plan.mapped_bytes, &Adapter->Ring);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * The descriptor addressing helper refuses an unaligned base, so an
     * allocator that did not give us a page-aligned block must be caught here
     * rather than producing silent aliasing inside the DART page.
     */
    if ((Adapter->Ring.DeviceAddress % NTASI_AOP_DART_PAGE_SIZE) != 0) {
        AppleAopCaptureRelease(Adapter);
        return STATUS_INVALID_ADDRESS;
    }

    Adapter->Submitted = 0;
    Adapter->PacketsCompleted = 0;
    Adapter->LastPeriodIndex = 0;

    Adapter->Telemetry.PlanRate = Adapter->Plan.rate;
    Adapter->Telemetry.PlanChannels = Adapter->Plan.channels;
    Adapter->Telemetry.PlanPeriodBytes = Adapter->Plan.period_bytes;
    Adapter->Telemetry.PlanPeriods = Adapter->Plan.periods;
    Adapter->Telemetry.PlanRingBytes = Adapter->Plan.ring_bytes;
    Adapter->Telemetry.PlanMappedBytes = Adapter->Plan.mapped_bytes;
    Adapter->Telemetry.PlanRingDeviceAddress = Adapter->Ring.DeviceAddress;
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_PLAN;
    Adapter->CaptureAvailable = TRUE;
    Adapter->Telemetry.CaptureAvailable = 1;
    return STATUS_SUCCESS;
}

VOID AppleAopCaptureRelease(PNTASI_AOP_ADAPTER Adapter)
{
    AppleAopFreeShared(&Adapter->Ring);
    Adapter->CaptureAvailable = FALSE;
    Adapter->Telemetry.CaptureAvailable = 0;
}

NTSTATUS AppleAopCaptureStart(PNTASI_AOP_ADAPTER Adapter)
{
    ULONG channel = ntasi_aop_capture_channel();
    ULONG irqIndex = ntasi_aop_capture_irq_index();
    uint32_t busWidth = 0;
    uint32_t fifoctl = 0;
    uint32_t carveout = 0;
    ULONG sramSize;
    uint32_t allocated = 0;
    NTSTATUS status;
    ULONG index;

    if (!Adapter->CaptureAvailable || !Adapter->AudioConfigured ||
        !NT_SUCCESS(AppleAopDartInspect(Adapter)))
        return STATUS_DEVICE_NOT_READY;
    if (!ntasi_aop_capture_channel_is_rx(channel))
        return STATUS_INTERNAL_ERROR;

    if (ntasi_aop_capture_bus_width(&busWidth) != NTASI_AOP_OK ||
        ntasi_aop_capture_fifoctl(&fifoctl) != NTASI_AOP_OK)
        return STATUS_INTERNAL_ERROR;

    /* Power the front end: off/idle -> "pw1 " -> "pwrd", never skipping. */
    status = AppleAopSetPowerState(Adapter, NTASI_AOP_PSTATE_OFF, NTASI_AOP_PSTATE_IDLE);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleAopSetPowerState(Adapter, NTASI_AOP_PSTATE_IDLE, NTASI_AOP_PSTATE_ON);
    if (!NT_SUCCESS(status))
        return status;

    sramSize = AppleAopAdmacRead(Adapter, NTASI_ADMAC_REG_RX_SRAM_SIZE);
    if (ntasi_admac_alloc_carveout(sramSize, &allocated, &carveout) != NTASI_ADMAC_OK)
        return STATUS_INSUFFICIENT_RESOURCES;

    AppleAopAdmacWrite(Adapter, ntasi_admac_reg_chan_ctl(channel),
                       NTASI_ADMAC_CHAN_CTL_RST_RINGS);
    AppleAopAdmacWrite(Adapter, ntasi_admac_reg_chan_ctl(channel), 0);
    AppleAopAdmacWrite(Adapter, ntasi_admac_reg_chan_sram_carveout(channel), carveout);
    AppleAopAdmacWrite(Adapter, ntasi_admac_reg_bus_width(channel), busWidth);
    AppleAopAdmacWrite(Adapter, ntasi_admac_reg_chan_fifoctl(channel), fifoctl);

    /*
     * Mask the channel's interrupt at the AOP instance's OWN output index.
     * Index 2, not 1.  This driver polls, so the mask is set to zero
     * deliberately: an unmasked line with no ISR connected would be a
     * permanently asserted level interrupt nobody acknowledges.
     */
    AppleAopAdmacWrite(Adapter, ntasi_admac_reg_chan_intmask(channel, irqIndex), 0);

    /*
     * Everything above ran at PASSIVE_LEVEL without the ring spin lock, because
     * the power transitions are EPIC calls: they allocate, they poll for
     * milliseconds, and they must not happen under a spin lock.  Only the ring
     * state below is shared with the poll timer.
     */
    WdfSpinLockAcquire(Adapter->HwLock);
    Adapter->Submitted = 0;
    Adapter->PacketsCompleted = 0;
    Adapter->LastPeriodIndex = 0;

    /* Prime the descriptor ring; it is 4 slots deep. */
    for (index = 0; index < NTASI_ADMAC_RING_DEPTH && index < Adapter->Plan.periods;
         index++) {
        status = AppleAopAdmacSubmitDescriptor(Adapter);
        if (!NT_SUCCESS(status)) {
            WdfSpinLockRelease(Adapter->HwLock);
            return status;
        }
    }

    AppleAopAdmacWrite(Adapter, ntasi_admac_reg_start_for(channel),
                       ntasi_admac_start_stop_bit(channel));
    Adapter->CaptureRunning = TRUE;
    WdfSpinLockRelease(Adapter->HwLock);

    WdfTimerStart(Adapter->CaptureTimer,
                  WDF_REL_TIMEOUT_IN_MS(NTASI_AOP_CAPTURE_POLL_MS));
    return STATUS_SUCCESS;
}

/*
 * Must be called at PASSIVE_LEVEL and WITHOUT the ring spin lock: it waits for
 * the poll timer to drain (which itself takes that spin lock) and then makes
 * EPIC calls.  An earlier revision held HwLock across WdfTimerStop(..., TRUE)
 * from the ACX pause path, which is both an IRQL violation and a deadlock with
 * the timer callback.
 */
VOID AppleAopCaptureStop(PNTASI_AOP_ADAPTER Adapter)
{
    ULONG channel = ntasi_aop_capture_channel();

    WdfSpinLockAcquire(Adapter->HwLock);
    if (!Adapter->CaptureRunning) {
        WdfSpinLockRelease(Adapter->HwLock);
        return;
    }
    Adapter->CaptureRunning = FALSE;
    WdfSpinLockRelease(Adapter->HwLock);

    WdfTimerStop(Adapter->CaptureTimer, TRUE);

    if (Adapter->Mapped[NTASI_AOP_RES_ADMAC] != NULL) {
        AppleAopAdmacWrite(Adapter, ntasi_admac_reg_stop_for(channel),
                           ntasi_admac_start_stop_bit(channel));
        AppleAopAdmacWrite(Adapter, ntasi_admac_reg_chan_ctl(channel),
                           NTASI_ADMAC_CHAN_CTL_RST_RINGS);
    }

    if (Adapter->AudioConfigured) {
        (VOID)AppleAopSetPowerState(Adapter, NTASI_AOP_PSTATE_ON, NTASI_AOP_PSTATE_IDLE);
        (VOID)AppleAopSetPowerState(Adapter, NTASI_AOP_PSTATE_IDLE, NTASI_AOP_PSTATE_OFF);
    }
}

/*
 * The residue double-read protocol, exactly as apple-admac describes it: two
 * consecutive (report_ring, residue) samples decide how many completion reports
 * to count, because a descriptor can be loaded between the two reads.
 */
static ULONG AppleAopCaptureResidue(PNTASI_AOP_ADAPTER Adapter, PULONG OutReports)
{
    ULONG channel = ntasi_aop_capture_channel();
    ULONG ring1 = AppleAopAdmacRead(Adapter, ntasi_admac_reg_report_ring(channel));
    ULONG residue1 = AppleAopAdmacRead(Adapter, ntasi_admac_reg_residue(channel));
    ULONG ring2 = AppleAopAdmacRead(Adapter, ntasi_admac_reg_report_ring(channel));
    ULONG residue2 = AppleAopAdmacRead(Adapter, ntasi_admac_reg_residue(channel));

    if (OutReports != NULL)
        *OutReports = ntasi_admac_residue_nreports(ring1, residue1, ring2, residue2);
    return residue2;
}

NTSTATUS AppleAopCapturePosition(PNTASI_AOP_ADAPTER Adapter, PULONG Position)
{
    ULONG residue;
    uint32_t position = 0;

    if (!Adapter->CaptureRunning)
        return STATUS_DEVICE_NOT_READY;

    residue = AppleAopCaptureResidue(Adapter, NULL);
    if (ntasi_aop_capture_position(&Adapter->Plan, Adapter->Submitted, residue,
                                   &position) != NTASI_AOP_OK)
        return STATUS_DEVICE_DATA_ERROR;

    *Position = position;
    return STATUS_SUCCESS;
}

/*
 * One poll tick.  Refill the descriptor ring, and turn ring position into
 * completed-packet counts for ACX.  This is what an ISR on AIC 631 would do;
 * doing it on a timer costs latency and nothing else, which is exactly the
 * trade that lets first light happen without a GSIV.
 */
VOID AppleAopCapturePoll(PNTASI_AOP_ADAPTER Adapter)
{
    ULONG channel = ntasi_aop_capture_channel();
    ULONG reports = 0;
    ULONG position = 0;
    ULONG periodIndex;
    ULONG index;

    if (!Adapter->CaptureRunning)
        return;

    (VOID)AppleAopCaptureResidue(Adapter, &reports);
    Adapter->Telemetry.PollTicks++;
    /*
     * MSI NEVER DELIVERS ON THIS PLATFORM, so this timer is the capture path's
     * only completion drain -- the same rule Bluetooth runs under.  With this
     * bit clear, PollTicks/PollOverruns/PacketsCompleted all being 0 means the
     * DPC never ran; with it set, 0 packets against a non-zero tick count is a
     * real "the timer fires but ADMAC completes nothing" measurement.  Those
     * are different faults and they must not share a representation.
     *
     * These three counters are written at DISPATCH_LEVEL and are NOT flushed
     * here -- AppleAopPublishTelemetry is PASSIVE-only.  They reach the
     * registry when the next PnP callback publishes, i.e. at RELEASED.
     */
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_POLL;

    for (index = 0; index < reports && index < NTASI_ADMAC_RING_DEPTH; index++) {
        /* Consume the report word pair and hand the slot a fresh descriptor. */
        (VOID)AppleAopAdmacRead(Adapter, ntasi_admac_reg_report_read(channel));
        (VOID)AppleAopAdmacRead(Adapter, ntasi_admac_reg_report_read(channel));
        (VOID)AppleAopAdmacSubmitDescriptor(Adapter);
    }

    if (!NT_SUCCESS(AppleAopCapturePosition(Adapter, &position)))
        return;
    if (Adapter->Plan.period_bytes == 0)
        return;

    periodIndex = position / Adapter->Plan.period_bytes;
    if (periodIndex != Adapter->LastPeriodIndex) {
        ULONG advanced = (periodIndex + Adapter->Plan.periods - Adapter->LastPeriodIndex) %
                         Adapter->Plan.periods;

        if (advanced > 1u)
            Adapter->Telemetry.PollOverruns++;
        Adapter->PacketsCompleted += advanced;
        Adapter->LastPeriodIndex = periodIndex;
        Adapter->Telemetry.PacketsCompleted = Adapter->PacketsCompleted;

        if (Adapter->Stream != NULL) {
            LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);

            (VOID)AcxRtStreamNotifyPacketComplete(Adapter->Stream,
                                                  Adapter->PacketsCompleted - 1ull,
                                                  (ULONGLONG)qpc.QuadPart);
        }
    }
}

VOID AppleAopEvtCaptureTimer(WDFTIMER Timer)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PNTASI_AOP_ADAPTER adapter = AppleAopGetContext(device);

    WdfSpinLockAcquire(adapter->HwLock);
    AppleAopCapturePoll(adapter);
    WdfSpinLockRelease(adapter->HwLock);
}

/* ----------------------------------------------------- telemetry refresh - */

VOID AppleAopRefreshVolatile(PNTASI_AOP_ADAPTER Adapter)
{
    ULONG channel = ntasi_aop_capture_channel();
    ULONG irqIndex = ntasi_aop_capture_irq_index();

    Adapter->Telemetry.AdmacChannel = channel;
    Adapter->Telemetry.AdmacIrqIndex = irqIndex;

    if (Adapter->Mapped[NTASI_AOP_RES_ADMAC] != NULL) {
        Adapter->Telemetry.AdmacImprint = AppleAopAdmacRead(Adapter,
                                                            NTASI_ADMAC_REG_IMPRINT);
        Adapter->Telemetry.AdmacTxSramSize =
            AppleAopAdmacRead(Adapter, NTASI_ADMAC_REG_TX_SRAM_SIZE);
        Adapter->Telemetry.AdmacRxSramSize =
            AppleAopAdmacRead(Adapter, NTASI_ADMAC_REG_RX_SRAM_SIZE);
        Adapter->Telemetry.AdmacChannelResidue =
            AppleAopAdmacRead(Adapter, ntasi_admac_reg_residue(channel));
        Adapter->Telemetry.AdmacChannelDescRing =
            AppleAopAdmacRead(Adapter, ntasi_admac_reg_desc_ring(channel));
        Adapter->Telemetry.AdmacChannelReportRing =
            AppleAopAdmacRead(Adapter, ntasi_admac_reg_report_ring(channel));
        Adapter->Telemetry.AdmacChannelIntStatus =
            AppleAopAdmacRead(Adapter, ntasi_admac_reg_chan_intstatus(channel, irqIndex));
        /*
         * Only the seven reads above are covered.  AdmacChannel and
         * AdmacIrqIndex sit outside this guard on purpose: they are the
         * driver's own constants echoed back, so no sampled bit may claim
         * hardware confirmed them.
         */
        Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_ADMAC;
    }

    if (Adapter->Mapped[NTASI_AOP_RES_DART] != NULL)
        AppleAopDartReadTcr(Adapter, Adapter->IsT6000 ? &AppleAopDartT6000
                                                     : &AppleAopDartT8110);

    if (Adapter->Mapped[NTASI_AOP_RES_ASC] != NULL)
        Adapter->Telemetry.CpuControl =
            AppleAopRead32(Adapter->Mapped[NTASI_AOP_RES_ASC], NTASI_AOP_CPU_CONTROL);
}
