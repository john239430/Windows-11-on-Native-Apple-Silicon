/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * AppleLidAngle hardware layer: AOP boot decision, ASC/RTKit transport, AFK
 * endpoint bring-up, EPIC service discovery, fakehid report drain, and the VHF
 * child that carries the samples to the Windows sensor stack.
 *
 * Every wire format used here lives in a host-tested core -- the two next door
 * (AppleLidAngleCore, AppleLidAngleHidCore) and the three borrowed unchanged
 * from ../AppleAopAudio.  This file is the part that cannot be host-tested:
 * MMIO, allocation, waiting, and VHF.  It is written so the untestable part is
 * as thin as possible and so every decision it makes lands in the telemetry
 * record.
 *
 * NOTHING IN THIS FILE HAS EVER EXECUTED.
 *
 * ==========================================================================
 * THIS DRIVER IS A READER.  IT SENDS THE SENSOR NOTHING.
 * ==========================================================================
 * aop_las.rs's probe() is six statements long and contains no epic_call at
 * all: it registers a fakehid listener and returns.  Compare aop_als.rs, which
 * must fetch the sensor model, upload a calibration blob and set an interval
 * before the ambient light sensor says anything.  Once the AFK endpoint is
 * RUNNING the AOP pushes lid-angle reports unsolicited, so this driver never
 * needs the EPIC TX path for the sensor itself.
 *
 * The TX path still exists, because the AFK handshake is bidirectional -- INIT
 * must be sent, GET_BUF must be acked with a DVA, START must be sent -- but
 * once an endpoint is RUNNING nothing else is ever written to it.  That is a
 * deliberate and load-bearing property: this driver cannot reconfigure, power
 * down, or otherwise disturb a coprocessor that the microphone array and the
 * ambient light sensor also live on.
 */

#include "AppleLidAngle.h"

/* --------------------------------------------------------------- MMIO ---- */

ULONG AppleLidAngleRead32(PVOID Base, ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Offset));
}

VOID AppleLidAngleWrite32(PVOID Base, ULONG Offset, ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Offset), Value);
}

static ULONGLONG AppleLidAngleRead64(PVOID Base, ULONG Offset)
{
    return READ_REGISTER_ULONG64((volatile ULONG64 *)((PUCHAR)Base + Offset));
}

static VOID AppleLidAngleWrite64(PVOID Base, ULONG Offset, ULONGLONG Value)
{
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)((PUCHAR)Base + Offset), Value);
}

/* ------------------------------------------------- ASC transport glue ---- */

static uint32_t AppleLidAngleAscCpuRead32(void *opaque, uint32_t offset)
{
    PNTASI_LAS_ADAPTER adapter = (PNTASI_LAS_ADAPTER)opaque;

    return AppleLidAngleRead32(adapter->Mapped[NTASI_LAS_RES_ASC], offset);
}

static void AppleLidAngleAscCpuWrite32(void *opaque, uint32_t offset, uint32_t value)
{
    PNTASI_LAS_ADAPTER adapter = (PNTASI_LAS_ADAPTER)opaque;

    AppleLidAngleWrite32(adapter->Mapped[NTASI_LAS_RES_ASC], offset, value);
}

static uint32_t AppleLidAngleAscMailboxRead32(void *opaque, uint32_t offset)
{
    PNTASI_LAS_ADAPTER adapter = (PNTASI_LAS_ADAPTER)opaque;

    return AppleLidAngleRead32(adapter->Mailbox, offset);
}

static uint64_t AppleLidAngleAscMailboxRead64(void *opaque, uint32_t offset)
{
    PNTASI_LAS_ADAPTER adapter = (PNTASI_LAS_ADAPTER)opaque;

    return AppleLidAngleRead64(adapter->Mailbox, offset);
}

static void AppleLidAngleAscMailboxWrite64(void *opaque, uint32_t offset, uint64_t value)
{
    PNTASI_LAS_ADAPTER adapter = (PNTASI_LAS_ADAPTER)opaque;

    AppleLidAngleWrite64(adapter->Mailbox, offset, value);
}

static void AppleLidAngleAscBarrier(void *opaque)
{
    UNREFERENCED_PARAMETER(opaque);
    KeMemoryBarrier();
}

static void AppleLidAngleAscService(void *opaque)
{
    UNREFERENCED_PARAMETER(opaque);
    KeStallExecutionProcessor(NTASI_LAS_POLL_STALL_US);
}

static const struct ntasi_asc_ops AppleLidAngleAscOps = {
    .cpu_read32 = AppleLidAngleAscCpuRead32,
    .cpu_write32 = AppleLidAngleAscCpuWrite32,
    .mailbox_read32 = AppleLidAngleAscMailboxRead32,
    .mailbox_read64 = AppleLidAngleAscMailboxRead64,
    .mailbox_write64 = AppleLidAngleAscMailboxWrite64,
    .dma_read_barrier = AppleLidAngleAscBarrier,
    .dma_write_barrier = AppleLidAngleAscBarrier,
    .service = AppleLidAngleAscService,
};

/* ------------------------------------------------------ boot decision ---- */

/*
 * THE ONE-SHOT MEASUREMENT.  Five reads, no writes, in the order
 * AppleAopBootCore.h specifies.  This runs before anything else touches the
 * coprocessor precisely so a bring-up that then fails still answers "was the
 * AOP already running?".  Set BootPolicy = 3 (PROBE_ONLY) in the service key
 * for the very first hardware session: PrepareHardware takes these five
 * measurements, writes nothing at all, and still publishes the record.
 */
NTSTATUS AppleLidAngleProbeBoot(PNTASI_LAS_ADAPTER Adapter)
{
    struct ntasi_aop_boot_probe *probe = &Adapter->BootProbe;
    PVOID asc = Adapter->Mapped[NTASI_LAS_RES_ASC];
    PVOID sram = Adapter->Mapped[NTASI_LAS_RES_SRAM];
    int rc;

    if (asc == NULL || sram == NULL || Adapter->Mailbox == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlZeroMemory(probe, sizeof(*probe));
    probe->cpu_control = AppleLidAngleRead32(asc, NTASI_AOP_CPU_CONTROL);
    probe->i2a_control =
        AppleLidAngleRead32(Adapter->Mailbox, NTASI_ASC_MBOX_I2A_CONTROL);
    probe->a2i_control =
        AppleLidAngleRead32(Adapter->Mailbox, NTASI_ASC_MBOX_A2I_CONTROL);
    probe->bootargs_offset = AppleLidAngleRead32(sram, NTASI_AOP_BOOTARGS_PTR_OFFSET);
    probe->bootargs_size = AppleLidAngleRead32(sram, NTASI_AOP_BOOTARGS_PTR_SIZE);
    probe->sram_length = Adapter->MappedLength[NTASI_LAS_RES_SRAM];

    Adapter->StartTelemetry.cpu_control = probe->cpu_control;
    Adapter->StartTelemetry.mbox_i2a_control = probe->i2a_control;
    Adapter->StartTelemetry.mbox_a2i_control = probe->a2i_control;
    Adapter->StartTelemetry.bootargs_offset = probe->bootargs_offset;
    Adapter->StartTelemetry.bootargs_length = probe->bootargs_size;
    AppleLidAngleStageReached(Adapter, APPLE_LID_ANGLE_STAGE_BOOT_MEASURED);

    rc = ntasi_aop_boot_plan(probe, Adapter->BootPolicy, &Adapter->BootPlan);
    if (rc != NTASI_AOP_OK) {
        Adapter->StartTelemetry.boot_decision = APPLE_LID_ANGLE_BOOT_REFUSE;
        Adapter->StartTelemetry.flags |= APPLE_LID_ANGLE_FLAG_BOOT_REFUSED;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    switch (Adapter->BootPlan.mode) {
    case NTASI_AOP_BOOT_ATTACH:
        Adapter->StartTelemetry.boot_decision = APPLE_LID_ANGLE_BOOT_ATTACH;
        Adapter->StartTelemetry.flags |= APPLE_LID_ANGLE_FLAG_BOOT_ATTACHED;
        break;
    case NTASI_AOP_BOOT_COLD:
        Adapter->StartTelemetry.boot_decision = APPLE_LID_ANGLE_BOOT_COLD;
        Adapter->StartTelemetry.flags |= APPLE_LID_ANGLE_FLAG_BOOT_COLD;
        break;
    case NTASI_AOP_BOOT_REFUSE:
    default:
        Adapter->StartTelemetry.boot_decision = APPLE_LID_ANGLE_BOOT_REFUSE;
        Adapter->StartTelemetry.flags |= APPLE_LID_ANGLE_FLAG_BOOT_REFUSED;
        break;
    }
    if (Adapter->BootPolicy == NTASI_AOP_BOOT_POLICY_PROBE_ONLY)
        Adapter->StartTelemetry.boot_decision = APPLE_LID_ANGLE_BOOT_PROBE_ONLY;

    AppleLidAngleStageReached(Adapter, APPLE_LID_ANGLE_STAGE_BOOT_DECIDED);
    return STATUS_SUCCESS;
}

/*
 * COLD_BOOT only.  Patch the four T6020 bootarg keys in place and release the
 * core.  Byte-for-byte what aop.rs does, with the same deliberate divergence
 * AppleAopAudio documents: a value too wide for its declared slot is an error
 * here rather than a silent truncation.  On T6020 that matters -- EC0p is
 * 0x010000000000, and aop.rs:796 would quietly write 0 into a 4-byte slot.
 */
static NTSTATUS AppleLidAnglePatchBootargsAndStart(PNTASI_LAS_ADAPTER Adapter)
{
    PVOID sram = Adapter->Mapped[NTASI_LAS_RES_SRAM];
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

    blob = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, size, NTASI_LAS_POOL_TAG);
    if (blob == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    /*
     * AOP SRAM is a device window: copy it a dword at a time with
     * READ_REGISTER rather than RtlCopyMemory, which is not defined against
     * MMIO.
     */
    for (index = 0; index + 4u <= size; index += 4u) {
        ULONG value = AppleLidAngleRead32(sram, offset + index);

        blob[index + 0] = (UCHAR)(value & 0xffu);
        blob[index + 1] = (UCHAR)((value >> 8) & 0xffu);
        blob[index + 2] = (UCHAR)((value >> 16) & 0xffu);
        blob[index + 3] = (UCHAR)((value >> 24) & 0xffu);
    }
    for (; index < size; index++) {
        ULONG value = AppleLidAngleRead32(sram, offset + (index & ~3u));

        blob[index] = (UCHAR)((value >> (8u * (index & 3u))) & 0xffu);
    }

    rc = ntasi_aop_bootargs_t6020_patches(patches, RTL_NUMBER_OF(patches));
    if (rc != NTASI_AOP_OK) {
        status = STATUS_INTERNAL_ERROR;
        goto done;
    }

    rc = ntasi_aop_bootargs_patch(blob, size, patches, RTL_NUMBER_OF(patches), &applied);
    if (rc != NTASI_AOP_OK || applied != NTASI_AOP_BOOTARG_PATCH_COUNT) {
        /*
         * A key too wide for its slot, a blob whose records do not tile it, or
         * a firmware missing one of the four keys this code was written
         * against.  Fail closed and leave the coprocessor exactly as found.
         */
        status = STATUS_DEVICE_DATA_ERROR;
        goto done;
    }

    for (index = 0; index + 4u <= size; index += 4u) {
        ULONG value = (ULONG)blob[index + 0] | ((ULONG)blob[index + 1] << 8) |
                      ((ULONG)blob[index + 2] << 16) | ((ULONG)blob[index + 3] << 24);

        AppleLidAngleWrite32(sram, offset + index, value);
    }

    control = AppleLidAngleRead32(Adapter->Mapped[NTASI_LAS_RES_ASC],
                                  NTASI_AOP_CPU_CONTROL);
    AppleLidAngleWrite32(Adapter->Mapped[NTASI_LAS_RES_ASC], NTASI_AOP_CPU_CONTROL,
                         ntasi_aop_cpu_run_value(control));

done:
    ExFreePoolWithTag(blob, NTASI_LAS_POOL_TAG);
    return status;
}

/* --------------------------------------------------------- aop_dart ------ */

/*
 * The DART is inspected, never programmed -- identical reasoning to
 * AppleAopAudio.  Installing a translation into a domain inherited from the
 * boot chain is exactly the class of operation this project has repeatedly
 * found to be silent when wrong.  Bypass is usable; anything else is refused
 * with a named reason that one boot can confirm.
 *
 * T8110 TCR bits, from m1n1 src/dart.c (MIT):
 *   BIT(0) TRANSLATE_ENABLE, BIT(1) BYPASS_DART, BIT(2) BYPASS_DAPF.
 */
#define NTASI_LAS_DART_TCR_BYPASS 0x00000002u

NTSTATUS AppleLidAngleDartInspect(PNTASI_LAS_ADAPTER Adapter)
{
    PVOID dart = Adapter->Mapped[NTASI_LAS_RES_DART];
    ULONG params1;
    ULONG params4;
    ULONG log2PageSize;
    ULONG streams;
    ULONG tcrAop;

    if (dart == NULL) {
        Adapter->DataPath = NtasiLasDataPathBlockedNoDart;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    params1 = AppleLidAngleRead32(dart, NTASI_DART_T8110_PARAMS1_OFFSET);
    params4 = AppleLidAngleRead32(dart, NTASI_DART_T8110_PARAMS4_OFFSET);

    log2PageSize = (params1 & NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_MASK) >>
                   NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_SHIFT;
    streams = params4 & NTASI_DART_T8110_PARAMS4_SID_COUNT_MASK;

    /*
     * Only stream 0 matters here.  Stream 10 is the AOP's ADMAC, which this
     * driver never touches: the lid angle sensor has no audio ring.
     */
    tcrAop = AppleLidAngleRead32(dart, NTASI_DART_T8110_TCR_BASE_OFFSET +
                                           NTASI_AOP_DART_STREAM_AOP *
                                               NTASI_DART_T8110_TCR_STRIDE);

    /*
     * Diagnostic: record the raw DART state so the translation path is legible
     * over the telemetry snapshot (reserved fields, no struct growth).  tcrAop
     * carries the translate/bypass bits; the AOP stream's TTBR decides the whole
     * mapping strategy: VALID (bit 0) set => iBoot installed an L1 table at
     * (ttbr & 0x3ffffffc) << 12, so we reuse it and add PTEs; VALID clear =>
     * translate is armed with no table, so we must install an L1 + program TTBR.
     * (params1 is redundant here -- page size and stream count are already
     * decoded into reserved3/reserved2 -- so reserved1 carries the TTBR.)
     */
    uint32_t ttbrAop = AppleLidAngleRead32(dart,
        NTASI_DART_T8110_TTBR_BASE_OFFSET +
        NTASI_AOP_DART_STREAM_AOP * NTASI_DART_T8110_TTBR_STRIDE);
    Adapter->StartTelemetry.reserved0 = tcrAop;
    Adapter->StartTelemetry.reserved1 = ttbrAop;
    Adapter->StartTelemetry.reserved2 = (uint8_t)(streams > 0xffu ? 0xffu : streams);
    Adapter->StartTelemetry.reserved3 = (uint8_t)log2PageSize;

    if (log2PageSize != NTASI_DART_T8110_PAGE_SHIFT ||
        streams <= NTASI_AOP_DART_STREAM_AOP) {
        Adapter->DataPath = NtasiLasDataPathBlockedParams;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * Two legitimate paths on J414s the AOP is translating (TCR bit 0), with
     * iBoot leaving the TTBR invalid -- so we install page tables and hand the
     * AOP DVAs (NtasiLasDataPathTranslate, see AppleLidAngleDartInstall).  A
     * bypass DART (rare) keeps the physical-as-DVA fast path.  Only a stream
     * that is neither translating nor bypassing is genuinely unusable.
     */
    if ((tcrAop & NTASI_DART_T8110_TCR_TRANSLATE_ENABLE) != 0) {
        Adapter->DataPath = NtasiLasDataPathTranslate;
        return STATUS_SUCCESS;
    }
    if ((tcrAop & NTASI_LAS_DART_TCR_BYPASS) != 0) {
        Adapter->DataPath = NtasiLasDataPathBypass;
        return STATUS_SUCCESS;
    }

    Adapter->DataPath = NtasiLasDataPathBlockedStreamOff;
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}

/* ----------------------------------------------------- RTKit handshake --- */

#define NTASI_LAS_MGMT_START_EP    5u
#define NTASI_LAS_MGMT_SET_IOP_PWR 6u
#define NTASI_LAS_MGMT_IOP_PWR_ACK 7u
#define NTASI_LAS_MGMT_SET_AP_PWR  0x0bu

#define NTASI_LAS_MGMT_START_EP_SHIFT 32u
#define NTASI_LAS_MGMT_START_EP_FLAG  (1ull << 1)

#define NTASI_LAS_PWR_STATE_ON   0x20u
#define NTASI_LAS_PWR_STATE_INIT 0x220u

typedef struct _NTASI_LAS_INBOUND {
    struct ntasi_asc_message Message;
    BOOLEAN Valid;
} NTASI_LAS_INBOUND;

static NTSTATUS AppleLidAngleSend(PNTASI_LAS_ADAPTER Adapter, UCHAR Endpoint,
                                  ULONGLONG Payload)
{
    struct ntasi_asc_message message;

    message.payload = Payload;
    message.endpoint = Endpoint;
    if (ntasi_asc_send(&Adapter->Asc, &message) != NTASI_ASC_OK)
        return STATUS_IO_TIMEOUT;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleLidAngleReceive(PNTASI_LAS_ADAPTER Adapter, ULONG PollLimit,
                                     NTASI_LAS_INBOUND *Out)
{
    ULONG polls;

    Out->Valid = FALSE;
    for (polls = 0; polls < PollLimit; polls++) {
        int rc = ntasi_asc_receive(&Adapter->Asc, &Out->Message);

        if (rc == NTASI_ASC_OK) {
            Out->Valid = TRUE;
            return STATUS_SUCCESS;
        }
        if (rc != NTASI_ASC_NO_MESSAGE)
            return STATUS_IO_DEVICE_ERROR;
        KeStallExecutionProcessor(NTASI_LAS_POLL_STALL_US);
    }
    return STATUS_IO_TIMEOUT;
}

static ULONGLONG AppleLidAngleMgmt(UCHAR Type, ULONGLONG Base)
{
    return ntasi_rtkit_with_mgmt_type(Base, Type);
}

/*
 * ../AppleRtkit/AppleRtkitRuntimeCore.c is deliberately not used: it discards
 * every EPMAP bit for an endpoint at or above 0x20, and the AOP publishes its
 * entire AFK block there.  The codec (AppleRtkitCore.c) and the transport
 * (AppleAscCore.c) are reused unchanged.
 */
static NTSTATUS AppleLidAngleRtkitBoot(PNTASI_LAS_ADAPTER Adapter)
{
    NTASI_LAS_INBOUND inbound;
    NTSTATUS status;
    uint16_t minVersion = 0;
    uint16_t maxVersion = 0;
    uint16_t wantVersion = 0;
    ULONG systemEndpoints = 0;
    ULONG guard;
    BOOLEAN epmapDone = FALSE;

    /*
     * A core that iBoot left running is already past HELLO and will not send
     * one spontaneously; SET_IOP_PWR_STATE = INIT makes it re-run the whole
     * HELLO/EPMAP sequence.  It is also harmless on a core just released from
     * reset, which is why both boot paths converge here.
     */
    status = AppleLidAngleSend(Adapter, NTASI_RTKIT_EP_MGMT,
                               AppleLidAngleMgmt(NTASI_LAS_MGMT_SET_IOP_PWR,
                                                 NTASI_LAS_PWR_STATE_INIT));
    if (!NT_SUCCESS(status))
        return status;

    for (guard = 0; guard < 64u; guard++) {
        status = AppleLidAngleReceive(Adapter, NTASI_LAS_MAILBOX_POLL_LIMIT, &inbound);
        if (!NT_SUCCESS(status))
            return status;
        if (inbound.Message.endpoint == NTASI_RTKIT_EP_MGMT &&
            ntasi_rtkit_mgmt_type(inbound.Message.payload) == NTASI_RTKIT_MGMT_HELLO)
            break;
    }
    if (guard >= 64u)
        return STATUS_IO_TIMEOUT;

    ntasi_rtkit_hello_parse(inbound.Message.payload, &minVersion, &maxVersion);
    if (!ntasi_rtkit_hello_negotiate(minVersion, maxVersion, &wantVersion))
        return STATUS_REVISION_MISMATCH;

    status = AppleLidAngleSend(Adapter, NTASI_RTKIT_EP_MGMT,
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

        status = AppleLidAngleReceive(Adapter, NTASI_LAS_MAILBOX_POLL_LIMIT, &inbound);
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
            if (endpoint < NTASI_LAS_RTKIT_SYSTEM_ENDPOINT_LIMIT) {
                systemEndpoints |= (1ul << endpoint);
            } else if (endpoint >= NTASI_LAS_AFK_EP_FIRST &&
                       endpoint < NTASI_LAS_AFK_EP_FIRST + NTASI_LAS_AFK_EP_COUNT) {
                ULONG slot = (ULONG)endpoint - NTASI_LAS_AFK_EP_FIRST;

                Adapter->Endpoints[slot].Present = TRUE;
                Adapter->EndpointsPresent++;
            }
        }

        reply = AppleLidAngleMgmt(NTASI_RTKIT_MGMT_EPMAP,
                                  (ULONGLONG)base << NTASI_RTKIT_EPMAP_BASE_SHIFT);
        reply |= last ? NTASI_RTKIT_EPMAP_DONE : 1ull;
        status = AppleLidAngleSend(Adapter, NTASI_RTKIT_EP_MGMT, reply);
        if (!NT_SUCCESS(status))
            return status;
        epmapDone = last ? TRUE : FALSE;
    }
    if (!epmapDone)
        return STATUS_IO_TIMEOUT;

    Adapter->StartTelemetry.endpoints_present = Adapter->EndpointsPresent;

    {
        static const UCHAR required[] = { NTASI_RTKIT_EP_CRASHLOG, NTASI_RTKIT_EP_SYSLOG,
                                          NTASI_RTKIT_EP_DEBUG, NTASI_RTKIT_EP_IOREPORT };
        ULONG index;

        for (index = 0; index < RTL_NUMBER_OF(required); index++) {
            UCHAR endpoint = required[index];

            if ((systemEndpoints & (1ul << endpoint)) == 0)
                continue;
            status = AppleLidAngleSend(
                Adapter, NTASI_RTKIT_EP_MGMT,
                AppleLidAngleMgmt(NTASI_LAS_MGMT_START_EP,
                                  ((ULONGLONG)endpoint << NTASI_LAS_MGMT_START_EP_SHIFT) |
                                      NTASI_LAS_MGMT_START_EP_FLAG));
            if (!NT_SUCCESS(status))
                return status;
        }
    }

    /*
     * Wait for the IOP power acknowledgement, answering log traffic as it
     * comes.  Anything at a system endpoint here is a log endpoint asking for
     * a buffer; answering with a zero payload is "I have nothing for you",
     * which is what m1n1 does when it does not want the log.  This driver maps
     * no DRAM for the AOP, so that is the only honest answer available.
     */
    for (guard = 0; guard < 256u; guard++) {
        status = AppleLidAngleReceive(Adapter, NTASI_LAS_MAILBOX_POLL_LIMIT, &inbound);
        if (!NT_SUCCESS(status))
            return status;
        if (inbound.Message.endpoint == NTASI_RTKIT_EP_MGMT &&
            ntasi_rtkit_mgmt_type(inbound.Message.payload) == NTASI_LAS_MGMT_IOP_PWR_ACK)
            break;
        if (inbound.Message.endpoint != NTASI_RTKIT_EP_MGMT &&
            inbound.Message.endpoint < NTASI_LAS_RTKIT_SYSTEM_ENDPOINT_LIMIT) {
            (VOID)AppleLidAngleSend(Adapter, (UCHAR)inbound.Message.endpoint,
                                    inbound.Message.payload &
                                        ~(ULONGLONG)NTASI_RTKIT_MGMT_TYPE_MASK);
        }
    }
    if (guard >= 256u)
        return STATUS_IO_TIMEOUT;

    status = AppleLidAngleSend(Adapter, NTASI_RTKIT_EP_MGMT,
                               AppleLidAngleMgmt(NTASI_LAS_MGMT_SET_AP_PWR,
                                                 NTASI_LAS_PWR_STATE_ON));
    if (!NT_SUCCESS(status))
        return status;

    Adapter->StartTelemetry.flags |= APPLE_LID_ANGLE_FLAG_RTKIT_BOOTED;
    AppleLidAngleStageReached(Adapter, APPLE_LID_ANGLE_STAGE_RTKIT_UP);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------ AFK endpoint bring-up -- */

#define NTASI_LAS_DMA_ADDRESS_LIMIT 0x40000000000ull /* 1 << 42, aop.rs's mask */

/* The AFK buffers are allocated dynamically inside one 32-MiB window at 32 MiB
 * -- well inside the AOP's 0..4 GiB aperture, 32-MiB aligned (L1 index 1). The
 * firmware's nub region is mapped separately, at its own (high) L1 index. */
#define NTASI_LAS_AOP_DVA_BASE     0x02000000ull
#define NTASI_LAS_AOP_AFK_L1_INDEX ((uint32_t)(NTASI_LAS_AOP_DVA_BASE >> 25)) /* 1 */

/*
 * How much of the firmware's nub/bootargs region to map at DVA=va.
 *
 * The bootargs descriptor exposes va and phys but NOT the region's length, so
 * this span is an ASSUMPTION: a conservative window that covers the bootargs
 * blob and the firmware scratch immediately after it.  It is hardware-
 * refinable -- if the post-boot DART fault DVA (telemetry reserved1) lands just
 * past va + this span, raise it.  256 KiB = 16 DART pages.
 */
#define NTASI_LAS_AOP_NUB_MAP_SPAN 0x40000ull
#define NTASI_LAS_AOP_NUB_MAP_MAX  (16ull * 1024ull * 1024ull)

/*
 * 16-KiB-aligned contiguous DMA allocation.  MmAllocateContiguousMemory only
 * guarantees page (4 KiB) alignment on ARM64, but the T8110 DART page size --
 * for its own tables and for the buffers it maps -- is 16 KiB.  Over-allocate
 * by one DART page and hand back the aligned view plus the original pointer.
 */
static NTSTATUS AppleLidAngleAllocAligned(
    ULONG payload, MEMORY_CACHING_TYPE cache,
    PVOID *outAligned, PHYSICAL_ADDRESS *outAlignedPhys,
    PVOID *outAllocBase, PULONG outAllocLen)
{
    PHYSICAL_ADDRESS low, high, boundary, phys;
    ULONG allocLen = payload + (ULONG)NTASI_DART_PAGE_SIZE;
    PVOID base;
    ULONGLONG pad;

    *outAligned = NULL;
    *outAllocBase = NULL;
    *outAllocLen = 0;
    outAlignedPhys->QuadPart = 0;

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(NTASI_LAS_DMA_ADDRESS_LIMIT - 1ull);
    boundary.QuadPart = 0;
    base = MmAllocateContiguousMemorySpecifyCache(allocLen, low, high, boundary, cache);
    if (base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(base, allocLen);

    /* Contiguous allocation: padding the physical to the next DART page pads the
     * virtual by the same amount. */
    phys = MmGetPhysicalAddress(base);
    pad = (NTASI_DART_PAGE_SIZE -
           ((ULONGLONG)phys.QuadPart & (NTASI_DART_PAGE_SIZE - 1ull))) &
          (NTASI_DART_PAGE_SIZE - 1ull);
    *outAligned = (PVOID)((PUCHAR)base + pad);
    outAlignedPhys->QuadPart = phys.QuadPart + (LONGLONG)pad;
    *outAllocBase = base;
    *outAllocLen = allocLen;
    return STATUS_SUCCESS;
}

/* Flush the AOP stream's DART TLB and wait for the command to retire. */
static NTSTATUS AppleLidAngleDartFlush(PNTASI_LAS_ADAPTER Adapter)
{
    PVOID dart = Adapter->Mapped[NTASI_LAS_RES_DART];
    ULONG guard;

    if (dart == NULL)
        return STATUS_DEVICE_NOT_READY;
    KeMemoryBarrier();
    AppleLidAngleWrite32(dart, NTASI_DART_T8110_TLB_COMMAND_OFFSET,
                         (1u << 8) | NTASI_AOP_DART_STREAM_AOP);
    for (guard = 0; guard < NTASI_DART_T8110_MAX_POLL_ATTEMPTS; guard++) {
        if ((AppleLidAngleRead32(dart, NTASI_DART_T8110_TLB_COMMAND_OFFSET) &
             NTASI_DART_T8110_TLB_COMMAND_BUSY) == 0)
            return STATUS_SUCCESS;
    }
    return STATUS_IO_TIMEOUT;
}

/* Free every 16-KiB table the AOP domain owns and forget the domain. Does not
 * touch DART registers -- the caller clears the TTBR first if the stream is
 * live. */
static VOID AppleLidAngleDartFreeTables(PNTASI_LAS_ADAPTER Adapter)
{
    ULONG i;

    for (i = 0; i < Adapter->AopDartAllocCount; i++) {
        if (Adapter->AopDartAlloc[i] != NULL)
            MmFreeContiguousMemorySpecifyCache(Adapter->AopDartAlloc[i],
                                               Adapter->AopDartAllocLen[i],
                                               MmNonCached);
        Adapter->AopDartAlloc[i] = NULL;
        Adapter->AopDartAllocLen[i] = 0;
    }
    Adapter->AopDartAllocCount = 0;
    RtlZeroMemory(&Adapter->AopDart, sizeof(Adapter->AopDart));
}

/* Record a table allocation so teardown can free it. The array is sized 1 + the
 * multi mapper's window cap (L1 + one L2 per window), so it never overflows. */
static NTSTATUS AppleLidAngleRecordAlloc(PNTASI_LAS_ADAPTER Adapter,
                                         PVOID base, ULONG len)
{
    if (Adapter->AopDartAllocCount >= RTL_NUMBER_OF(Adapter->AopDartAlloc))
        return STATUS_INSUFFICIENT_RESOURCES;
    Adapter->AopDartAlloc[Adapter->AopDartAllocCount] = base;
    Adapter->AopDartAllocLen[Adapter->AopDartAllocCount] = len;
    Adapter->AopDartAllocCount++;
    return STATUS_SUCCESS;
}

/* Ensure the AOP domain has an L2 window for `l1_index`; allocate + register a
 * fresh MmNonCached L2 page if it does not. Idempotent per index. On success
 * the L2 is recorded for teardown even if registration then fails. */
static NTSTATUS AppleLidAngleEnsureDartWindow(PNTASI_LAS_ADAPTER Adapter,
                                              uint32_t l1_index)
{
    PVOID l2, l2base;
    PHYSICAL_ADDRESS l2phys;
    ULONG l2len, i;
    NTSTATUS status;
    int rc;

    for (i = 0; i < Adapter->AopDart.window_count; i++) {
        if (Adapter->AopDart.windows[i].present &&
            Adapter->AopDart.windows[i].l1_index == l1_index)
            return STATUS_SUCCESS;
    }

    status = AppleLidAngleAllocAligned((ULONG)NTASI_DART_PAGE_SIZE, MmNonCached,
                                       &l2, &l2phys, &l2base, &l2len);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleLidAngleRecordAlloc(Adapter, l2base, l2len);
    if (!NT_SUCCESS(status)) {
        MmFreeContiguousMemorySpecifyCache(l2base, l2len, MmNonCached);
        return status;
    }
    rc = ntasi_dart_multi_add_window(&Adapter->AopDart, l1_index,
                                     (uint64_t *)l2,
                                     (uint64_t)l2phys.QuadPart);
    if (rc != NTASI_DART_RUNTIME_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR; /* recorded; teardown frees */
    return STATUS_SUCCESS;
}

/* Read the firmware's nub/bootargs region DVA descriptor from SRAM and pin it
 * in the AOP DART at DVA=va -> phys. iBoot leaves the cold AOP expecting this
 * mapping (m1n1 aop/base.py); without it the firmware faults reading its own
 * bootargs before it ever posts an RTKit message. Best-effort: an implausible
 * descriptor is logged and skipped rather than aborting the install, so the
 * cold boot still runs and the DART fault registers still get captured. */
static VOID AppleLidAngleMapNub(PNTASI_LAS_ADAPTER Adapter)
{
    PVOID sram = Adapter->Mapped[NTASI_LAS_RES_SRAM];
    uint64_t va, phys, vaPage, physPage, span, cur, end;
    ULONG bootargsSize;
    NTSTATUS status;
    int rc;

    Adapter->AopNubVa = 0;
    if (sram == NULL)
        return;

    va = (uint64_t)AppleLidAngleRead32(sram, NTASI_AOP_BOOTARGS_REGION_VA_LO) |
         ((uint64_t)AppleLidAngleRead32(sram, NTASI_AOP_BOOTARGS_REGION_VA_HI)
          << 32);
    phys = (uint64_t)AppleLidAngleRead32(sram, NTASI_AOP_BOOTARGS_REGION_PA_LO) |
           ((uint64_t)AppleLidAngleRead32(sram, NTASI_AOP_BOOTARGS_REGION_PA_HI)
            << 32);
    bootargsSize = AppleLidAngleRead32(sram, NTASI_AOP_BOOTARGS_PTR_SIZE);

    vaPage = va & ~(NTASI_DART_PAGE_SIZE - 1ull);
    physPage = phys & ~(NTASI_DART_PAGE_SIZE - 1ull);
    /* Cover at least the blob (rounded up, including va's page offset), floored
     * at the conservative default span. */
    span = ((uint64_t)bootargsSize + (va - vaPage) + NTASI_DART_PAGE_SIZE - 1ull) &
           ~(NTASI_DART_PAGE_SIZE - 1ull);
    if (span < NTASI_LAS_AOP_NUB_MAP_SPAN)
        span = NTASI_LAS_AOP_NUB_MAP_SPAN;

    if (va == 0 || phys == 0 || vaPage >= (1ull << 36) || span == 0 ||
        span > NTASI_LAS_AOP_NUB_MAP_MAX ||
        (physPage + span) > NTASI_LAS_DMA_ADDRESS_LIMIT) {
        LAS_LOG(DPFLTR_ERROR_LEVEL,
                "aop nub descriptor implausible (va=%llx phys=%llx size=%x); "
                "skipping nub map -- firmware will fault, telemetry shows where\n",
                (unsigned long long)va, (unsigned long long)phys,
                (unsigned)bootargsSize);
        return;
    }

    /* Register a window for every L1 index the span crosses. */
    end = vaPage + span;
    for (cur = vaPage; cur < end; cur = ((cur >> 25) + 1ull) << 25) {
        status = AppleLidAngleEnsureDartWindow(Adapter, (uint32_t)(cur >> 25));
        if (!NT_SUCCESS(status)) {
            LAS_LOG(DPFLTR_ERROR_LEVEL,
                    "aop nub window alloc failed (L1 idx %llu, %08x)\n",
                    (unsigned long long)(cur >> 25), status);
            return;
        }
    }
    rc = ntasi_dart_multi_map_fixed(&Adapter->AopDart, vaPage, physPage, span);
    if (rc != NTASI_DART_RUNTIME_OK) {
        LAS_LOG(DPFLTR_ERROR_LEVEL,
                "aop nub fixed-map failed rc=%d (dva=%llx phys=%llx span=%llx)\n",
                rc, (unsigned long long)vaPage, (unsigned long long)physPage,
                (unsigned long long)span);
        return;
    }
    Adapter->AopNubVa = (uint32_t)vaPage;
    LAS_LOG(DPFLTR_INFO_LEVEL,
            "aop nub mapped: dva=%llx -> phys=%llx span=%llx (L1 idx %llu)\n",
            (unsigned long long)vaPage, (unsigned long long)physPage,
            (unsigned long long)span, (unsigned long long)(vaPage >> 25));
}

/*
 * Install a fresh L1 page table for AOP stream 0, register the L2 windows the
 * firmware needs -- the AFK aperture (dynamic) AND the fixed nub region iBoot
 * handed it at a high DVA -- then point the stream's TTBR at the L1. Runs once,
 * only for NtasiLasDataPathTranslate (translate armed, TTBR was invalid).
 * Thereafter AppleLidAngleAllocateShared maps each AFK buffer into this domain
 * and hands the AOP the DVA -- the Asahi aop.rs contract.
 */
static NTSTATUS AppleLidAngleDartInstall(PNTASI_LAS_ADAPTER Adapter)
{
    PVOID dart = Adapter->Mapped[NTASI_LAS_RES_DART];
    PVOID l1, l1base;
    PHYSICAL_ADDRESS l1phys;
    ULONG l1len;
    uint32_t ttbrVal;
    NTSTATUS status;
    int rc;

    PAGED_CODE();

    Adapter->StartTelemetry.reserved3 = 1; /* DIAG: DartInstall entered */
    if (Adapter->AopDartInstalled)
        return STATUS_SUCCESS;
    if (dart == NULL)
        return STATUS_DEVICE_NOT_READY;

    /* DIAG: expose the raw PROTECT register so a lock is legible in telemetry. */
    Adapter->StartTelemetry.reserved1 =
        AppleLidAngleRead32(dart, NTASI_DART_T8110_PROTECT_OFFSET);

    /* The TTBR/TCR pair must be writable (not locked by iBoot). */
    if ((AppleLidAngleRead32(dart, NTASI_DART_T8110_PROTECT_OFFSET) &
         NTASI_DART_T8110_PROTECT_TCR_TTBR) != 0) {
        Adapter->StartTelemetry.reserved3 = 2; /* DIAG: protected/locked */
        LAS_LOG(DPFLTR_ERROR_LEVEL,
                "aop_dart TTBR/TCR is protected; cannot install a table\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Allocate + adopt the L1 (recorded as table slot 0 for teardown). */
    Adapter->AopDartAllocCount = 0;
    status = AppleLidAngleAllocAligned((ULONG)NTASI_DART_PAGE_SIZE, MmNonCached,
                                       &l1, &l1phys, &l1base, &l1len);
    if (!NT_SUCCESS(status))
        return status;
    rc = ntasi_dart_multi_init(&Adapter->AopDart, (uint64_t *)l1,
                               (uint64_t)l1phys.QuadPart);
    if (rc != NTASI_DART_RUNTIME_OK ||
        ntasi_dart_t8110_domain_encode_ttbr((uint64_t)l1phys.QuadPart,
                                            &ttbrVal) !=
            NTASI_DART_T8110_DOMAIN_OK) {
        MmFreeContiguousMemorySpecifyCache(l1base, l1len, MmNonCached);
        RtlZeroMemory(&Adapter->AopDart, sizeof(Adapter->AopDart));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    (VOID)AppleLidAngleRecordAlloc(Adapter, l1base, l1len);

    /* The AFK aperture (dynamic DVAs) and the fixed nub region. */
    status = AppleLidAngleEnsureDartWindow(Adapter, NTASI_LAS_AOP_AFK_L1_INDEX);
    if (!NT_SUCCESS(status)) {
        AppleLidAngleDartFreeTables(Adapter);
        return status;
    }
    AppleLidAngleMapNub(Adapter);

    /* Publish the tables, then point the stream's TTBR at the L1 and enable it.
     * TCR already carries TRANSLATE_ENABLE, so it is left untouched. */
    KeMemoryBarrier();
    AppleLidAngleWrite32(dart, NTASI_DART_T8110_TTBR_BASE_OFFSET +
                                   NTASI_AOP_DART_STREAM_AOP *
                                       NTASI_DART_T8110_TTBR_STRIDE,
                         ttbrVal);
    AppleLidAngleWrite32(dart, NTASI_DART_T8110_STREAM_ENABLE_OFFSET,
                         1u << NTASI_AOP_DART_STREAM_AOP);
    KeMemoryBarrier();
    (VOID)AppleLidAngleDartFlush(Adapter);

    Adapter->AopDartInstalled = TRUE;
    Adapter->StartTelemetry.reserved3 = 6; /* DIAG: install complete */
    LAS_LOG(DPFLTR_INFO_LEVEL,
            "aop_dart installed: L1=%llx TTBR=%08x windows=%u nub_dva=%llx\n",
            (unsigned long long)l1phys.QuadPart, ttbrVal,
            Adapter->AopDart.window_count,
            (unsigned long long)Adapter->AopNubVa);
    return STATUS_SUCCESS;
}

static VOID AppleLidAngleDartTeardown(PNTASI_LAS_ADAPTER Adapter)
{
    PVOID dart = Adapter->Mapped[NTASI_LAS_RES_DART];

    if (!Adapter->AopDartInstalled)
        return;
    /* Drop the TTBR so a still-running AOP stops walking our tables, flush, then
     * free every backing page (L1 + every L2 window). */
    if (dart != NULL) {
        AppleLidAngleWrite32(dart, NTASI_DART_T8110_TTBR_BASE_OFFSET +
                                       NTASI_AOP_DART_STREAM_AOP *
                                           NTASI_DART_T8110_TTBR_STRIDE,
                             0u);
        (VOID)AppleLidAngleDartFlush(Adapter);
    }
    AppleLidAngleDartFreeTables(Adapter);
    Adapter->AopNubVa = 0;
    Adapter->AopDartInstalled = FALSE;
}

static VOID AppleLidAngleFreeShared(PNTASI_LAS_ADAPTER Adapter,
                                    PNTASI_LAS_SHARED_BUFFER Buffer)
{
    /* Invalidate the DART mapping BEFORE the DRAM is returned, so a still-
     * running AOP can never DMA into reclaimed memory. */
    if (Adapter->AopDartInstalled && Buffer->DeviceAddress != 0 &&
        Buffer->Length != 0) {
        (VOID)ntasi_dart_multi_unmap(&Adapter->AopDart, Buffer->DeviceAddress,
                                     Buffer->Length);
        (VOID)AppleLidAngleDartFlush(Adapter);
    }
    if (Buffer->AllocBase != NULL)
        MmFreeContiguousMemorySpecifyCache(Buffer->AllocBase, Buffer->AllocLength,
                                           MmCached);
    RtlZeroMemory(Buffer, sizeof(*Buffer));
}

/*
 * Allocate a coprocessor-visible buffer.  In bypass mode the device address IS
 * the physical address; in translate mode the 16-KiB-aligned buffer is mapped
 * through the driver-installed DART and the device address is the DVA -- what
 * Asahi's aop.rs hands the AOP from dma_alloc_coherent.
 */
static NTSTATUS AppleLidAngleAllocateShared(PNTASI_LAS_ADAPTER Adapter,
                                            ULONG Length,
                                            PNTASI_LAS_SHARED_BUFFER Buffer)
{
    ULONG rounded = (Length + (ULONG)NTASI_DART_PAGE_SIZE - 1u) &
                    ~((ULONG)NTASI_DART_PAGE_SIZE - 1u);
    PVOID aligned, base;
    PHYSICAL_ADDRESS alignedPhys;
    ULONG allocLen;
    NTSTATUS status;

    RtlZeroMemory(Buffer, sizeof(*Buffer));

    status = AppleLidAngleAllocAligned(rounded, MmCached, &aligned, &alignedPhys,
                                       &base, &allocLen);
    if (!NT_SUCCESS(status))
        return status;

    Buffer->Virtual = aligned;
    Buffer->AllocBase = base;
    Buffer->AllocLength = allocLen;
    Buffer->Physical = alignedPhys;
    Buffer->Length = rounded;

    if (Adapter->DataPath == NtasiLasDataPathTranslate) {
        uint64_t dva = 0;
        int rc = ntasi_dart_multi_map_dynamic(&Adapter->AopDart,
                                              NTASI_LAS_AOP_AFK_L1_INDEX,
                                              (uint64_t)alignedPhys.QuadPart,
                                              (uint64_t)rounded, &dva);
        if (rc != NTASI_DART_RUNTIME_OK) {
            MmFreeContiguousMemorySpecifyCache(base, allocLen, MmCached);
            RtlZeroMemory(Buffer, sizeof(*Buffer));
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        (VOID)AppleLidAngleDartFlush(Adapter);
        Buffer->DeviceAddress = dva;
    } else {
        Buffer->DeviceAddress = (ULONGLONG)alignedPhys.QuadPart;
    }
    return STATUS_SUCCESS;
}

static PUCHAR AppleLidAngleRingBase(PNTASI_LAS_AFK_ENDPOINT_STATE State,
                                    const struct ntasi_aop_afk_ring *Ring)
{
    return (PUCHAR)State->Shared.Virtual + Ring->offset;
}

static ULONG AppleLidAngleRingLoad32(PNTASI_LAS_AFK_ENDPOINT_STATE State, ULONG Offset)
{
    ULONG value;

    RtlCopyMemory(&value, (PUCHAR)State->Shared.Virtual + Offset, sizeof(value));
    return value;
}

static VOID AppleLidAngleRingStore32(PNTASI_LAS_AFK_ENDPOINT_STATE State, ULONG Offset,
                                     ULONG Value)
{
    RtlCopyMemory((PUCHAR)State->Shared.Virtual + Offset, &Value, sizeof(Value));
}

/*
 * Drive one AFK endpoint's handshake to RUNNING.  The state machine and every
 * ring computation live in AppleAopAfkCore; this only moves bytes and rings
 * doorbells.
 */
static NTSTATUS AppleLidAngleAfkStartEndpoint(PNTASI_LAS_ADAPTER Adapter, ULONG Slot)
{
    PNTASI_LAS_AFK_ENDPOINT_STATE state = &Adapter->Endpoints[Slot];
    UCHAR endpoint = (UCHAR)(NTASI_LAS_AFK_EP_FIRST + Slot);
    NTASI_LAS_INBOUND inbound;
    NTSTATUS status;
    ULONG guard;

    ntasi_aop_afk_endpoint_init(&state->Core, endpoint);

    status = AppleLidAngleSend(
        Adapter, NTASI_RTKIT_EP_MGMT,
        AppleLidAngleMgmt(NTASI_LAS_MGMT_START_EP,
                          ((ULONGLONG)endpoint << NTASI_LAS_MGMT_START_EP_SHIFT) |
                              NTASI_LAS_MGMT_START_EP_FLAG));
    if (!NT_SUCCESS(status))
        return status;

    status = AppleLidAngleSend(Adapter, endpoint, ntasi_aop_afk_msg_init());
    if (!NT_SUCCESS(status))
        return status;
    state->Core.state = NTASI_AOP_EP_INIT_SENT;

    for (guard = 0; guard < 64u; guard++) {
        struct ntasi_aop_afk_event event;
        int rc;

        status = AppleLidAngleReceive(Adapter, NTASI_LAS_HANDSHAKE_POLL_LIMIT, &inbound);
        if (!NT_SUCCESS(status))
            return status;
        if (inbound.Message.endpoint != endpoint)
            continue;

        rc = ntasi_aop_afk_endpoint_recv(&state->Core, inbound.Message.payload, &event);
        if (rc != NTASI_AOP_OK)
            return STATUS_DEVICE_PROTOCOL_ERROR;

        switch (event.action) {
        case NTASI_AOP_ACT_SEND_INIT_ACK:
            status = AppleLidAngleSend(Adapter, endpoint, ntasi_aop_afk_msg_init_ack());
            break;

        case NTASI_AOP_ACT_ALLOC_BUFFER: {
            ULONG length = (ULONG)event.param;
            ULONGLONG doorbell = 0;

            if (length == 0 || length > NTASI_LAS_AFK_BUFFER_MAX)
                return STATUS_DEVICE_PROTOCOL_ERROR;
            status = AppleLidAngleAllocateShared(Adapter, length, &state->Shared);
            if (!NT_SUCCESS(status))
                return status;
            if (ntasi_aop_afk_msg_getbuf_ack(state->Shared.DeviceAddress, &doorbell) !=
                NTASI_AOP_OK)
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            if (Adapter->StartTelemetry.shared_buffer_dva == 0)
                Adapter->StartTelemetry.shared_buffer_dva = state->Shared.DeviceAddress;
            KeMemoryBarrier();
            status = AppleLidAngleSend(Adapter, endpoint, doorbell);
            break;
        }

        case NTASI_AOP_ACT_SET_RX:
        case NTASI_AOP_ACT_SET_TX: {
            struct ntasi_aop_afk_ring ring;
            struct ntasi_aop_afk_event followUp;
            uint32_t bufsz;
            uint32_t offset = 0;
            uint32_t unusedSize = 0;
            BOOLEAN isRx = (event.action == NTASI_AOP_ACT_SET_RX) ? TRUE : FALSE;

            if (state->Shared.Virtual == NULL)
                return STATUS_DEVICE_PROTOCOL_ERROR;
            ntasi_aop_afk_rb_decode_init(event.param, &unusedSize, &offset);
            if (offset + 4u > state->Shared.Length)
                return STATUS_DEVICE_PROTOCOL_ERROR;
            bufsz = AppleLidAngleRingLoad32(state, offset);
            if (ntasi_aop_afk_ring_parse(event.param, bufsz, state->Shared.Length,
                                         &ring) != NTASI_AOP_OK)
                return STATUS_DEVICE_PROTOCOL_ERROR;
            if (ntasi_aop_afk_endpoint_set_ring(&state->Core, isRx ? true : false, &ring,
                                                &followUp) != NTASI_AOP_OK)
                return STATUS_DEVICE_PROTOCOL_ERROR;
            if (followUp.action == NTASI_AOP_ACT_SEND_START)
                status = AppleLidAngleSend(Adapter, endpoint, ntasi_aop_afk_msg_start());
            break;
        }

        case NTASI_AOP_ACT_SEND_START:
            status = AppleLidAngleSend(Adapter, endpoint, ntasi_aop_afk_msg_start());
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
            Adapter->EndpointsStarted++;
            Adapter->StartTelemetry.endpoints_started = Adapter->EndpointsStarted;
            return STATUS_SUCCESS;
        }
        if (state->Core.state == NTASI_AOP_EP_FAILED)
            return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    return STATUS_IO_TIMEOUT;
}

/* -------------------------------------------------------- EPIC traffic --- */

/*
 * Read one queue entry out of an endpoint's RX ring.  Returns
 * STATUS_NO_MORE_ENTRIES when the ring is empty.  Every offset comes from the
 * host-tested core; nothing here computes a ring pointer by hand.
 */
static NTSTATUS AppleLidAngleEpicReadEntry(PNTASI_LAS_AFK_ENDPOINT_STATE State,
                                           PUCHAR Buffer, ULONG BufferLength,
                                           PULONG OutLength, PULONG OutChannel)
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

    rptr = AppleLidAngleRingLoad32(State, ntasi_aop_afk_ring_rptr_offset(ring));
    wptr = AppleLidAngleRingLoad32(State, ntasi_aop_afk_ring_wptr_offset(ring));
    if (rptr == wptr)
        return STATUS_NO_MORE_ENTRIES;
    if (rptr >= ring->buf_size)
        return STATUS_DEVICE_DATA_ERROR;

    data = AppleLidAngleRingBase(State, ring) +
           (ntasi_aop_afk_ring_data_offset(ring) - ring->offset);

    entryOffset = rptr;
    if (ntasi_aop_afk_qe_parse(data + entryOffset, NTASI_AOP_QE_SIZE, &size, &channel,
                               &type) != NTASI_AOP_OK)
        return STATUS_DEVICE_DATA_ERROR;

    /*
     * The producer restarts an entry at offset 0 when it will not fit; the
     * core decides, and the header must then be re-read from the top.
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
    AppleLidAngleRingStore32(State, ntasi_aop_afk_ring_rptr_offset(ring), nextRptr);

    *OutLength = size;
    *OutChannel = channel;
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------------- VHF ----- */

static VOID AppleLidAngleSubmitInput(PNTASI_LAS_ADAPTER Adapter,
                                     const struct ntasi_las_hid_input *Input)
{
    HID_XFER_PACKET transfer;
    UCHAR report[NTASI_LAS_HID_INPUT_REPORT_LEN];
    size_t length = 0;
    NTSTATUS status;

    if (Adapter->Vhf == NULL)
        return;
    if (ntasi_las_hid_pack_input(Input, report, sizeof(report), &length) != NTASI_LAS_OK)
        return;

    /*
     * VHF wants the WHOLE report including its leading report-id byte in
     * reportBuffer, and the id repeated in reportId.  AppleMtpHidDriver.c does
     * the same; getting it wrong produces reports hidclass silently drops.
     */
    RtlZeroMemory(&transfer, sizeof(transfer));
    transfer.reportId = report[0];
    transfer.reportBuffer = report;
    transfer.reportBufferLen = (ULONG)length;
    status = VhfReadReportSubmit(Adapter->Vhf, &transfer);
    if (!NT_SUCCESS(status)) {
        LAS_LOG(DPFLTR_ERROR_LEVEL, "VhfReadReportSubmit failed (%08lX)\n",
                (ULONG)status);
        return;
    }

    Adapter->StartTelemetry.flags |= APPLE_LID_ANGLE_FLAG_REPORT_PUBLISHED;
    AppleLidAngleStageReached(Adapter, APPLE_LID_ANGLE_STAGE_FIRST_PUBLISH);
}

/*
 * GET_FEATURE / SET_FEATURE are answered locally and synchronously.  The AOP
 * is not consulted: there is no property on the "las" service that corresponds
 * to a Windows sensor property, and aop_las.rs never sends the coprocessor
 * anything at all.  Everything a host can set here is a host-side publishing
 * policy owned by AppleLidAngleCore.
 */
static VOID AppleLidAngleEvtVhfGetFeature(PVOID VhfClientContext,
                                          VHFOPERATIONHANDLE VhfOperationHandle,
                                          PVOID VhfOperationContext,
                                          PHID_XFER_PACKET HidTransferPacket)
{
    PNTASI_LAS_ADAPTER adapter = (PNTASI_LAS_ADAPTER)VhfClientContext;
    struct ntasi_las_hid_feature feature;
    UCHAR report[NTASI_LAS_HID_FEATURE_REPORT_LEN];
    size_t length = 0;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket != NULL &&
        HidTransferPacket->reportId == NTASI_LAS_HID_REPORT_ID_FEATURE &&
        HidTransferPacket->reportBuffer != NULL &&
        ntasi_las_hid_feature_from_sensor(&adapter->Sensor, &feature) == NTASI_LAS_OK &&
        ntasi_las_hid_pack_feature(&feature, report, sizeof(report), &length) ==
            NTASI_LAS_OK &&
        HidTransferPacket->reportBufferLen >= (ULONG)length) {
        RtlCopyMemory(HidTransferPacket->reportBuffer, report, length);
        status = STATUS_SUCCESS;
    }

    VhfAsyncOperationComplete(VhfOperationHandle, status);
}

static VOID AppleLidAngleEvtVhfSetFeature(PVOID VhfClientContext,
                                          VHFOPERATIONHANDLE VhfOperationHandle,
                                          PVOID VhfOperationContext,
                                          PHID_XFER_PACKET HidTransferPacket)
{
    PNTASI_LAS_ADAPTER adapter = (PNTASI_LAS_ADAPTER)VhfClientContext;
    struct ntasi_las_hid_feature feature;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket != NULL && HidTransferPacket->reportBuffer != NULL &&
        ntasi_las_hid_parse_feature(HidTransferPacket->reportBuffer,
                                    HidTransferPacket->reportBufferLen,
                                    &feature) == NTASI_LAS_OK &&
        ntasi_las_hid_apply_feature(&adapter->Sensor, &feature) == NTASI_LAS_OK)
        status = STATUS_SUCCESS;

    VhfAsyncOperationComplete(VhfOperationHandle, status);
}

/*
 * A hinge-angle sensor has no output reports.  Refusing rather than silently
 * succeeding means a host that tries to write one gets an error it can see.
 */
static VOID AppleLidAngleEvtVhfWriteReport(PVOID VhfClientContext,
                                           VHFOPERATIONHANDLE VhfOperationHandle,
                                           PVOID VhfOperationContext,
                                           PHID_XFER_PACKET HidTransferPacket)
{
    UNREFERENCED_PARAMETER(VhfClientContext);
    UNREFERENCED_PARAMETER(VhfOperationContext);
    UNREFERENCED_PARAMETER(HidTransferPacket);

    VhfAsyncOperationComplete(VhfOperationHandle, STATUS_NOT_SUPPORTED);
}

static NTSTATUS AppleLidAngleCreateVhf(PNTASI_LAS_ADAPTER Adapter)
{
    VHF_CONFIG config;
    const UCHAR *descriptor;
    size_t descriptorLength = 0;
    NTSTATUS status;

    PAGED_CODE();

    /*
     * VhfCreate reports its PDO asynchronously and retrying a half-created PDO
     * with the same instance ID bugchecks PnP with 0xCA/1 instead of producing
     * a recoverable failure.  One attempt per prepare/release cycle, ever.
     */
    if (InterlockedCompareExchange(&Adapter->VhfCreateStarted, 1, 0) != 0)
        return STATUS_SUCCESS;

    descriptor = ntasi_las_hid_descriptor_bytes(&descriptorLength);
    if (descriptor == NULL || descriptorLength == 0)
        return STATUS_INTERNAL_ERROR;

    RtlStringCchCopyW(Adapter->VhfInstanceId,
                      RTL_NUMBER_OF(Adapter->VhfInstanceId), L"AOPLAS-0");

    VHF_CONFIG_INIT(&config, WdfDeviceWdmGetDeviceObject(Adapter->Device),
                    (USHORT)descriptorLength, (PUCHAR)descriptor);
    config.VhfClientContext = Adapter;
    /* VHF's byte count includes the terminating UTF-16 NUL. */
    config.InstanceIDLength = (USHORT)sizeof(Adapter->VhfInstanceId);
    config.InstanceID = Adapter->VhfInstanceId;
    config.EvtVhfAsyncOperationGetFeature = AppleLidAngleEvtVhfGetFeature;
    config.EvtVhfAsyncOperationSetFeature = AppleLidAngleEvtVhfSetFeature;
    config.EvtVhfAsyncOperationWriteReport = AppleLidAngleEvtVhfWriteReport;

    status = VhfCreate(&config, &Adapter->Vhf);
    if (NT_SUCCESS(status))
        status = VhfStart(Adapter->Vhf);

    Adapter->StartTelemetry.vhf_status = (int32_t)status;
    if (!NT_SUCCESS(status)) {
        if (Adapter->Vhf != NULL) {
            VhfDelete(Adapter->Vhf, TRUE);
            Adapter->Vhf = NULL;
        }
        LAS_LOG(DPFLTR_ERROR_LEVEL, "VHF child creation failed (%08lX)\n",
                (ULONG)status);
        return status;
    }

    Adapter->StartTelemetry.flags |= APPLE_LID_ANGLE_FLAG_VHF_STARTED;
    AppleLidAngleStageReached(Adapter, APPLE_LID_ANGLE_STAGE_VHF_STARTED);
    return STATUS_SUCCESS;
}

/* -------------------------------------------------- inbound dispatch ----- */

static VOID AppleLidAngleHandleAnnounce(PNTASI_LAS_ADAPTER Adapter, UCHAR Endpoint,
                                        const UCHAR *Payload, ULONG PayloadLength)
{
    struct ntasi_aop_service_announce announce;

    if (ntasi_aop_service_announce_parse(Payload, PayloadLength, &announce) !=
        NTASI_AOP_OK)
        return;

    Adapter->ServicesAnnounced++;
    Adapter->StartTelemetry.services_announced = Adapter->ServicesAnnounced;
    AppleLidAngleStageReached(Adapter, APPLE_LID_ANGLE_STAGE_SERVICE_SEEN);

    /*
     * Record the NAME, not just the count.  This is the one measurement that
     * says what this machine's AOP firmware actually offers, and it is free:
     * every announcement is already parsed here and every name is otherwise
     * discarded.  Recorded before the "las" match below, so services this
     * driver does not care about are still reported.
     */
    {
        size_t announcedLength = 0;

        while (announcedLength < NTASI_LAS_ANNOUNCE_NAME_MAX &&
               announce.name[announcedLength] != '\0')
            announcedLength++;
        (VOID)ntasi_las_name_table_record(&Adapter->AnnouncedNames, announce.name,
                                          announcedLength);
    }

    /*
     * Match by NAME, never by endpoint number.  m1n1's own two endpoint tables
     * disagree about what 0x24 is -- proxyclient/m1n1/fw/aop/client.py:13 calls
     * it ALS, proxyclient/hv/trace_aop.py:231 calls it LAS -- which is exactly
     * why aop.rs scans 0x20..0x2e and keys off the announcement string.
     *
     * The channel comes from the ANNOUNCE BODY, not from the queue-entry
     * header: aop.rs:401 reads announce.channel, and m1n1's epic.py:355 carries
     * an explicit comment that "aop uses channel parsed from prop, not from
     * header".  Getting this wrong binds a listener that never fires.
     */
    if (Adapter->LasServiceFound)
        return;
    {
        /*
         * The announce parser NUL-terminates into a fixed buffer; measure it
         * by hand rather than calling strnlen, which the kernel CRT does not
         * provide.
         */
        size_t nameLength = 0;

        while (nameLength < NTASI_AOP_SERVICE_NAME_LEN &&
               announce.name[nameLength] != '\0')
            nameLength++;
        if (!ntasi_las_service_name_matches(announce.name, nameLength))
            return;
    }

    Adapter->LasEndpoint = Endpoint;
    Adapter->LasChannel = announce.channel;
    Adapter->LasServiceFound = TRUE;

    Adapter->StartTelemetry.las_endpoint = Endpoint;
    Adapter->StartTelemetry.las_channel = announce.channel;
    Adapter->StartTelemetry.flags |= APPLE_LID_ANGLE_FLAG_LAS_SERVICE_SEEN;
    AppleLidAngleStageReached(Adapter, APPLE_LID_ANGLE_STAGE_LAS_BOUND);

    (VOID)ntasi_las_sensor_set_state(&Adapter->Sensor, NTASI_LAS_STATE_READY);

    LAS_LOG(DPFLTR_INFO_LEVEL, "las service bound: endpoint=%02X channel=%08lX\n",
            (ULONG)Endpoint, (ULONG)announce.channel);
}

static VOID AppleLidAngleHandleSample(PNTASI_LAS_ADAPTER Adapter, const UCHAR *Payload,
                                      ULONG PayloadLength)
{
    struct ntasi_las_report report;
    struct ntasi_las_sample sample;
    struct ntasi_las_hid_input input;
    LARGE_INTEGER tick;
    ULONGLONG nowMs;

    if (ntasi_las_report_decode(Payload, PayloadLength, &report) != NTASI_LAS_OK) {
        ntasi_las_sensor_note_malformed(&Adapter->Sensor);
        Adapter->StartTelemetry.flags |= APPLE_LID_ANGLE_FLAG_MALFORMED_OBSERVED;
        return;
    }

    if ((Adapter->StartTelemetry.flags & APPLE_LID_ANGLE_FLAG_REPORT_OBSERVED) == 0) {
        Adapter->StartTelemetry.first_report_kind = report.kind;
        Adapter->StartTelemetry.flags |= APPLE_LID_ANGLE_FLAG_REPORT_OBSERVED;
        Adapter->StartTelemetry.success_marker =
            APPLE_LID_ANGLE_TELEMETRY_SUCCESS_MARKER;
        AppleLidAngleStageReached(Adapter, APPLE_LID_ANGLE_STAGE_FIRST_REPORT);
    }

    KeQueryTickCount(&tick);
    nowMs = (ULONGLONG)tick.QuadPart * (ULONGLONG)KeQueryTimeIncrement() / 10000ull;

    if (ntasi_las_sensor_ingest(&Adapter->Sensor, &report, nowMs, &sample) !=
        NTASI_LAS_OK)
        return;
    if (sample.clamped)
        Adapter->StartTelemetry.flags |= APPLE_LID_ANGLE_FLAG_CLAMP_OBSERVED;
    if (!sample.publish)
        return;
    if (ntasi_las_hid_input_from_sample(&Adapter->Sensor, &sample, &input) !=
        NTASI_LAS_OK)
        return;

    AppleLidAngleSubmitInput(Adapter, &input);
}

/*
 * Drain every RUNNING endpoint's RX ring once.  Every endpoint is drained, not
 * just the one that carries "las": the announcements arrive on whichever
 * endpoint owns each service, and an undrained ring eventually wedges its
 * producer.
 */
static VOID AppleLidAngleDrain(PNTASI_LAS_ADAPTER Adapter)
{
    UCHAR entry[NTASI_LAS_EPIC_PAYLOAD_MAX];
    ULONG slot;

    for (slot = 0; slot < NTASI_LAS_AFK_EP_COUNT; slot++) {
        PNTASI_LAS_AFK_ENDPOINT_STATE state = &Adapter->Endpoints[slot];
        UCHAR endpoint = (UCHAR)(NTASI_LAS_AFK_EP_FIRST + slot);
        ULONG guard;

        if (!state->Running)
            continue;

        /*
         * Bounded: a producer that keeps writing must not hold the timer
         * routine forever.  Anything left is picked up on the next tick.
         */
        for (guard = 0; guard < 64u; guard++) {
            struct ntasi_aop_epic_header header;
            ULONG length = 0;
            ULONG channel = 0;
            const UCHAR *payload;
            ULONG payloadLength;
            NTSTATUS status;

            status = AppleLidAngleEpicReadEntry(state, entry, sizeof(entry), &length,
                                                &channel);
            if (status == STATUS_NO_MORE_ENTRIES)
                break;
            if (!NT_SUCCESS(status)) {
                LAS_LOG(DPFLTR_ERROR_LEVEL,
                        "endpoint %02X ring read failed (%08lX); it is left alone\n",
                        (ULONG)endpoint, (ULONG)status);
                break;
            }
            if (length < NTASI_AOP_EPIC_HEADER_SIZE)
                continue;
            if (ntasi_aop_epic_header_decode(entry, length, &header) != NTASI_AOP_OK)
                continue;

            payload = entry + NTASI_AOP_EPIC_HEADER_SIZE;
            payloadLength = length - NTASI_AOP_EPIC_HEADER_SIZE;

            if (header.category == NTASI_LAS_EPIC_CATEGORY_REPORT &&
                header.subtype == NTASI_LAS_EPIC_SUBTYPE_STD_SERVICE) {
                AppleLidAngleHandleAnnounce(Adapter, endpoint, payload, payloadLength);
                continue;
            }
            if (ntasi_las_is_fakehid_report(header.category, header.subtype)) {
                /*
                 * The listener is keyed on (endpoint, channel) exactly as
                 * aop.rs:746-752 does.  A fakehid report from the ambient
                 * light sensor arrives here too and must be dropped, not
                 * decoded as an angle.
                 */
                if (!Adapter->LasServiceFound || endpoint != Adapter->LasEndpoint ||
                    channel != Adapter->LasChannel)
                    continue;
                AppleLidAngleHandleSample(Adapter, payload, payloadLength);
                continue;
            }
            /*
             * Replies and anything else are ignored: this driver issues no
             * EPIC calls, so it can have no outstanding replies.
             */
        }
    }
}

/* ------------------------------------------------------------ bring-up --- */

NTSTATUS AppleLidAngleBringUp(PNTASI_LAS_ADAPTER Adapter)
{
    NTSTATUS status;
    ULONG slot;

    PAGED_CODE();

    if (Adapter->BootPolicy == NTASI_AOP_BOOT_POLICY_PROBE_ONLY) {
        LAS_LOG(DPFLTR_WARNING_LEVEL,
                "BootPolicy is PROBE_ONLY: measurements taken, nothing written\n");
        return STATUS_SUCCESS;
    }
    if (Adapter->BootPlan.mode == NTASI_AOP_BOOT_REFUSE) {
        LAS_LOG(DPFLTR_ERROR_LEVEL,
                "boot plan refused (reason %u); the coprocessor is untouched\n",
                (ULONG)Adapter->BootPlan.reason);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * The shared AFK buffer is DMA'd by the coprocessor through aop_dart
     * stream 0.  DartInspect classifies the stream: bypass (DVA==PA) is used
     * as-is; translate means we must install page tables and map every buffer,
     * handing the AOP the DVA (the Asahi aop.rs contract); anything else is
     * genuinely unusable and refused.
     */
    status = AppleLidAngleDartInspect(Adapter);
    Adapter->StartTelemetry.reserved2 = (uint8_t)Adapter->DataPath; /* DIAG */
    if (!NT_SUCCESS(status)) {
        LAS_LOG(DPFLTR_ERROR_LEVEL,
                "aop_dart unusable (state %u); no buffer is published\n",
                (ULONG)Adapter->DataPath);
        return status;
    }
    if (Adapter->DataPath == NtasiLasDataPathTranslate) {
        /*
         * Cold-booting the AOP through a translate-mode DART disrupts the AOP,
         * a SHARED coprocessor (keyboard/trackpad input rides on it), so it is
         * gated OFF by default and must never run unbidden on a live desktop.
         * Bail non-fatally (devnode stays up, no sensor) unless deliberately
         * enabled via EnableAopBringup=1.
         */
        if (!Adapter->AopBringupEnabled) {
            LAS_LOG(DPFLTR_WARNING_LEVEL,
                    "aop_dart is in translate mode; AOP bring-up is gated off "
                    "(EnableAopBringup=0). The shared AOP is left untouched.\n");
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        status = AppleLidAngleDartInstall(Adapter);
        if (!NT_SUCCESS(status))
            return status;
    }

    if (ntasi_asc_init(&Adapter->Asc, &AppleLidAngleAscOps, Adapter,
                       NTASI_LAS_MAILBOX_POLL_LIMIT) != NTASI_ASC_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Adapter->AscReady = TRUE;

    if (Adapter->BootPlan.mode == NTASI_AOP_BOOT_COLD) {
        status = AppleLidAnglePatchBootargsAndStart(Adapter);
        Adapter->StartTelemetry.boot_status = (int32_t)status;
        /* DIAG: read CPU_CONTROL right after release -- run bit set proves the
         * core was actually started (so a subsequent RTKit timeout is a firmware
         * boot failure, e.g. an unmapped nub region), rather than the release
         * itself failing. (reserved0 was the now-redundant tcr snapshot.) */
        Adapter->StartTelemetry.reserved0 = AppleLidAngleRead32(
            Adapter->Mapped[NTASI_LAS_RES_ASC], NTASI_AOP_CPU_CONTROL);
        if (!NT_SUCCESS(status))
            return status;
    } else {
        /* ATTACH writes nothing at all.  It is the safer of the two paths. */
        Adapter->StartTelemetry.boot_status = (int32_t)STATUS_SUCCESS;
    }

    status = AppleLidAngleRtkitBoot(Adapter);
    Adapter->StartTelemetry.rtkit_status = (int32_t)status;
    /*
     * DIAG: after the RTKit wait, snapshot the DART fault registers. If the
     * cold-booted firmware faulted on an unmapped DVA, T8110 ERROR (0x100)
     * bit31 is set with the fault code and ERROR_ADDR_LO (0x170) is the
     * faulting DVA -- which tells us exactly what to map next. After adding the
     * nub mapping, this is the signal that says whether the 0x9E240000 fault
     * cleared or MOVED to a new region.
     *   reserved0 <- DART ERROR
     *   reserved1 <- DART ERROR_ADDR_LO
     *   reserved2 <- windows registered (confirms the multi-window install ran)
     *   reserved3 <- nub-map L1 index (0x4F=79 if va matched the fault DVA)
     */
    {
        PVOID dartDiag = Adapter->Mapped[NTASI_LAS_RES_DART];
        if (dartDiag != NULL) {
            Adapter->StartTelemetry.reserved0 =
                AppleLidAngleRead32(dartDiag, NTASI_DART_T8110_ERROR_OFFSET);
            Adapter->StartTelemetry.reserved1 = AppleLidAngleRead32(
                dartDiag, NTASI_DART_T8110_ERROR_ADDR_LO_OFFSET);
        }
        Adapter->StartTelemetry.reserved2 =
            (uint8_t)(Adapter->AopDart.window_count > 0xffu ?
                          0xffu : Adapter->AopDart.window_count);
        Adapter->StartTelemetry.reserved3 =
            (uint8_t)((Adapter->AopNubVa >> 25) & 0xffu);
    }
    if (!NT_SUCCESS(status))
        return status;

    /*
     * Start every endpoint RTKit advertised, exactly as aop.rs:709-719 does.
     * One endpoint failing is not fatal: the "las" service may live on any of
     * them, and a firmware that publishes an endpoint this code mishandles
     * must not cost us the sensor.
     */
    for (slot = 0; slot < NTASI_LAS_AFK_EP_COUNT; slot++) {
        if (!Adapter->Endpoints[slot].Present)
            continue;
        status = AppleLidAngleAfkStartEndpoint(Adapter, slot);
        if (!NT_SUCCESS(status)) {
            LAS_LOG(DPFLTR_WARNING_LEVEL,
                    "AFK endpoint %02X did not start (%08lX); continuing\n",
                    (ULONG)(NTASI_LAS_AFK_EP_FIRST + slot), (ULONG)status);
        }
    }

    if (Adapter->EndpointsStarted == 0) {
        Adapter->StartTelemetry.afk_status = (int32_t)STATUS_DEVICE_NOT_CONNECTED;
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    Adapter->StartTelemetry.afk_status = (int32_t)STATUS_SUCCESS;
    AppleLidAngleStageReached(Adapter, APPLE_LID_ANGLE_STAGE_AFK_STARTED);

    /*
     * Service announcements arrive on the RX rings, so the first drain is what
     * discovers "las".  The VHF child is created regardless: a sensor that
     * reports NOT_AVAILABLE is a truthful device, and creating it late would
     * mean the sensor never appears at all on a boot where the announcement is
     * slow.
     */
    AppleLidAngleDrain(Adapter);

    status = AppleLidAngleCreateVhf(Adapter);
    if (!NT_SUCCESS(status))
        return status;

    Adapter->HardwareReady = TRUE;
    return STATUS_SUCCESS;
}

VOID AppleLidAnglePoll(PNTASI_LAS_ADAPTER Adapter)
{
    if (!Adapter->HardwareReady)
        return;
    AppleLidAngleDrain(Adapter);
}

VOID AppleLidAngleEvtPollTimer(WDFTIMER Timer)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PNTASI_LAS_ADAPTER adapter = AppleLidAngleGetContext(device);

    if (InterlockedCompareExchange(&adapter->DisplayOff, 0, 0) != 0)
        return;

    WdfWaitLockAcquire(adapter->TransportLock, NULL);
    AppleLidAnglePoll(adapter);
    WdfWaitLockRelease(adapter->TransportLock);

    AppleLidAnglePublishTelemetry(adapter, FALSE);
}

/* ----------------------------------------------------------- teardown ---- */

/*
 * The AOP is the system's always-on sensor hub.  This driver never stops the
 * coprocessor: halting it would take the internal microphone array and the
 * ambient light sensor down with it, and neither belongs to this driver.  All
 * that is released here is what this driver allocated.
 */
VOID AppleLidAngleTearDown(PNTASI_LAS_ADAPTER Adapter)
{
    ULONG slot;

    PAGED_CODE();

    if (Adapter->Vhf != NULL) {
        VhfDelete(Adapter->Vhf, TRUE);
        Adapter->Vhf = NULL;
    }
    InterlockedExchange(&Adapter->VhfCreateStarted, 0);

    for (slot = 0; slot < NTASI_LAS_AFK_EP_COUNT; slot++) {
        PNTASI_LAS_AFK_ENDPOINT_STATE state = &Adapter->Endpoints[slot];

        /*
         * SHUTDOWN is deliberately NOT sent.  A shutdown that the coprocessor
         * acknowledges after the buffer is freed would have it write into
         * memory the kernel has reclaimed.  Leaving the endpoint running costs
         * one stale ring in AOP SRAM until the next INIT resets it.
         */
        state->Running = FALSE;
        AppleLidAngleFreeShared(Adapter, &state->Shared);
    }

    /* Drop the AOP DART table after every buffer it mapped is invalidated. */
    AppleLidAngleDartTeardown(Adapter);

    Adapter->HardwareReady = FALSE;
    Adapter->LasServiceFound = FALSE;
    Adapter->EndpointsStarted = 0;
    Adapter->AscReady = FALSE;
}
