/* SPDX-License-Identifier: MIT */
#include "AppleDisplayRtkitPlatform.h"
#include "AppleDisplayCursorCore.h"
#include "AppleDisplayDcpResourceCore.h"
#include "AppleDisplayIsrCore.h"
#include "AppleDisplayIomfbModeCore.h"
#include "AppleDisplayModeCore.h"
#include "AppleDisplayTransactionCore.h"

#define APPLE_DISPLAY_RTKIT_POOL_TAG 'ktRD'

typedef struct _APPLE_DISPLAY_RTKIT_ALLOCATION {
    PVOID RawVa;
    SIZE_T RawSize;
    SIZE_T AlignedSize;
    uint64_t PhysicalPages[ANYSIZE_ARRAY];
} APPLE_DISPLAY_RTKIT_ALLOCATION, *PAPPLE_DISPLAY_RTKIT_ALLOCATION;

typedef struct _APPLE_DISPLAY_PLATFORM_CURSOR_CONTEXT {
    PAPPLE_DISPLAY_RTKIT_PLATFORM Owner;
    uint64_t Generation;
    BOOLEAN Visible;
    uint64_t Dva;
    uint32_t Width;
    uint32_t Height;
    uint32_t Stride;
    uint32_t SrcX;
    uint32_t SrcY;
    uint32_t DstX;
    uint32_t DstY;
    uint32_t RectWidth;
    uint32_t RectHeight;
} APPLE_DISPLAY_PLATFORM_CURSOR_CONTEXT,
  *PAPPLE_DISPLAY_PLATFORM_CURSOR_CONTEXT;

/* There is exactly one integrated DCP/panel.  Keep optional cursor state out
 * of APPLE_DISPLAY_RTKIT_PLATFORM because that platform is embedded in the
 * adapter's pinned crash-dump ABI.  Publish/primary transactions are already
 * serialized by the owning display runtime lock. */
static APPLE_DISPLAY_PLATFORM_CURSOR_CONTEXT AppleDisplayPlatformCursor;
static struct asi_disp_transaction_core AppleDisplayTransactions;
static PAPPLE_DISPLAY_RTKIT_PLATFORM AppleDisplayTransactionOwner;
static uint64_t AppleDisplayAcceptedCursorDva;
static APPLE_DISPLAY_ACCEPTED_CURSOR AppleDisplayAcceptedCursor;
static uint64_t AppleDisplayRejectedCursorGeneration;
static uint32_t AppleDisplayCommandDoneToken;
static NTSTATUS AppleDisplayCommandDoneStatus;
static uint32_t AppleDisplayProbeTerminalToken;
static enum asi_disp_swap_outcome AppleDisplayProbeTerminalOutcome;

typedef struct _APPLE_DISPLAY_IOMFB_MODE_CONTEXT {
    PAPPLE_DISPLAY_RTKIT_PLATFORM Owner;
    struct asi_dcp_iomfb_timing_catalog Catalog;
    int32_t CatalogStatus;
    uint32_t CatalogCallbacks;
    BOOLEAN CatalogReceived;
    BOOLEAN Selected;
    struct asi_dcp_iomfb_timing_mode SelectedMode;
    BOOLEAN A412Attempted;
    int32_t A412CoreStatus;
    NTSTATUS A412Status;
    uint32_t A412FirmwareResult;
    uint32_t A412ElapsedMs;
} APPLE_DISPLAY_IOMFB_MODE_CONTEXT;

/* The adapter embeds APPLE_DISPLAY_RTKIT_PLATFORM in a pinned crash ABI.
 * Keep mode-catalog and A412 diagnostics here, like the timing probe and
 * cursor state.  This machine has one integrated DCP and one platform owner. */
static APPLE_DISPLAY_IOMFB_MODE_CONTEXT AppleDisplayIomfbMode;
C_ASSERT(ASI_DISP_TRANSACTION_TOKEN_CAPACITY == ASI_DISP_SWAP_MAX_TRACKED);
C_ASSERT(ASI_DISP_TRANSACTION_QUEUE_CAPACITY + 1u ==
         ASI_DISP_TRANSACTION_TOKEN_CAPACITY);

static BOOLEAN AppleDisplayRtkitPlatformNotifyMappedSwap(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct asi_disp_swap_event *Event);
static VOID AppleDisplayTransactionCloseAdmissions(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    enum asi_disp_swap_abandon_reason Reason, ULONG Site);
static NTSTATUS AppleDisplayTransactionDrainPendingCommand(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

static PAPPLE_DISPLAY_PLATFORM_CURSOR_CONTEXT
AppleDisplayPlatformCursorFor(_In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    return AppleDisplayPlatformCursor.Owner == Platform
               ? &AppleDisplayPlatformCursor
               : NULL;
}

static APPLE_DISPLAY_IOMFB_MODE_CONTEXT *
AppleDisplayIomfbModeFor(_In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    return AppleDisplayIomfbMode.Owner == Platform ? &AppleDisplayIomfbMode
                                                   : NULL;
}

static BOOLEAN AppleDisplayRangeValid(SIZE_T Length, uint32_t Offset,
                                      SIZE_T Width)
{
    return Width <= Length && (SIZE_T)Offset <= Length - Width;
}

static uint32_t AppleDisplayAscCpuRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (!AppleDisplayRangeValid(Platform->CpuRegisterLength, Offset,
                                sizeof(ULONG))) {
        return 0;
    }
    return READ_REGISTER_ULONG(
        (volatile ULONG *)(Platform->CpuRegisters + Offset));
}

static void AppleDisplayAscCpuWrite32(void *Opaque, uint32_t Offset,
                                      uint32_t Value)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (AppleDisplayRangeValid(Platform->CpuRegisterLength, Offset,
                               sizeof(ULONG))) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Platform->CpuRegisters + Offset), Value);
    }
}

/* ---------------------------------------------------------------------------
 * Where inbound messages come from once the DCP interrupt is granted.
 *
 * The ISR owns the hardware FIFO: a level-triggered recv-not-empty line stays
 * asserted until the FIFO drains, so the ISR has to take messages or the
 * machine storms at DIRQL. That makes the FIFO empty by the time any
 * PASSIVE-level reader looks at it, and the dcpep runtime is a PASSIVE reader.
 * Left alone, every D589 swap-complete is captured by the ISR and never seen
 * by the code that retires presents.
 *
 * So the ring the ISR fills becomes the mailbox, for reads only. These shims
 * sit under ntasi_asc_receive, which reads i2a_control, then i2a_recv0, then
 * i2a_recv1, in that order and nowhere else. recv0 pops; recv1 returns the
 * endpoint that came with the popped payload. Everything above this point --
 * the dcpep dispatch, the D589 decode, present retirement -- is untouched and
 * still runs at PASSIVE under the runtime fast mutex.
 *
 * There is exactly one consumer by construction: the DPC no longer pops, and
 * the runtime serialises its readers behind that mutex. A second popper would
 * silently steal messages.
 *
 * Hardware stays authoritative whenever the ring is empty, so the boot
 * handshake (which runs before the ISR is armed) is unchanged.
 * ------------------------------------------------------------------------- */
static struct asi_disp_isr_large_ring *AppleDisplayDcpepRing;
static uint32_t AppleDisplayDcpepRingEndpoint;
static BOOLEAN AppleDisplayDcpepRingEndpointValid;

/* Has the granted DCP line ever delivered an interrupt of its own?
 *
 * Arming on the GRANT alone was wrong, and measurably so. The vector is
 * published, the arbiter allocates it and the resource contract accepts it,
 * yet every interrupt this machine actually takes arrives on message 0, the
 * AGX doorbell: measured msg0=5533, msg1=0. The display ISR therefore runs
 * only when the GPU rings, about 2.4 times a second, and handing it exclusive
 * ownership of the mailbox throttled every DCP exchange to that rate.
 *
 * So arm on EVIDENCE. Until the line delivers, the PASSIVE reader keeps the
 * FIFO and the driver behaves exactly as it did before any of this, which is
 * the configuration known to work. The moment a real delivery is observed the
 * ISR takes over and the reader becomes a pure ring consumer. */
static volatile LONG AppleDisplayDcpepRingDelivered;

VOID AppleDisplayDcpepRingAttach(struct asi_disp_isr_large_ring *Ring)
{
    AppleDisplayDcpepRingEndpointValid = FALSE;
    if (Ring == NULL)
        (VOID)InterlockedExchange(&AppleDisplayDcpepRingDelivered, 0);
    /* Publish last: the endpoint latch must be reset before any reader can
     * observe an armed ring. */
    KeMemoryBarrier();
    AppleDisplayDcpepRing = Ring;
}

VOID AppleDisplayDcpepRingObserveDelivery(VOID)
{
    (VOID)InterlockedExchange(&AppleDisplayDcpepRingDelivered, 1);
}

BOOLEAN AppleDisplayDcpepRingIsArmed(VOID)
{
    /* Armed whenever the ring exists. It must NOT wait to observe a delivery
     * on a distinct message number.
     *
     * 0.1.736 gated arming on seeing an interrupt with MessageNumber != 0, on
     * the theory that msg1=0 across 141,771 interrupts proved the DCP line
     * never fired. That reading was wrong. MessageNumber only distinguishes
     * MSI vectors; for LINE-based interrupts dxgkrnl reports 0 for every line,
     * so msg1=0 says nothing about whether the DCP line fires -- it says
     * dxgkrnl cannot tell us which line did. The gate could therefore never
     * open, and the interrupt path has been dead ever since.
     *
     * Nothing needed enabling on the hardware side either: Asahi's ASC mailbox
     * descriptor sets has_irq_controls = false, meaning this mailbox has no
     * mailbox-level interrupt enable at all and the line is controlled purely
     * at the AIC, which dxgkrnl already connected from the granted resource.
     *
     * Draining is safe regardless of which line woke the ISR, because the ISR
     * checks the FIFO before taking anything: an interrupt that was not ours
     * finds it empty and claims nothing. That is exactly Asahi's shape -- the
     * IRQ handler drains the mailbox and hands the messages to a worker. */
    return AppleDisplayDcpepRing != NULL ? TRUE : FALSE;
}

static uint32_t AppleDisplayAscMailboxRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (Offset == NTASI_ASC_MBOX_I2A_CONTROL &&
        AppleDisplayDcpepRingIsArmed()) {
        /* Armed means ring-ONLY, never a peek at hardware.
         *
         * Consulting the FIFO here is what wedged the display: the reader saw
         * not-empty, the ISR took that very message into the ring before the
         * reader got to recv0, and the reader then popped a FIFO that had just
         * been emptied. Two consumers on one FIFO cannot be made safe by
         * ordering, only by there being one consumer. While armed that is the
         * ISR, and this side is a pure ring reader. */
        return asi_disp_isr_large_ring_empty(AppleDisplayDcpepRing)
                   ? NTASI_ASC_MBOX_CONTROL_EMPTY
                   : 0;
    }
    if (!AppleDisplayRangeValid(Platform->MailboxRegisterLength, Offset,
                                sizeof(ULONG))) {
        return NTASI_ASC_MBOX_CONTROL_EMPTY;
    }
    return READ_REGISTER_ULONG(
        (volatile ULONG *)(Platform->MailboxRegisters + Offset));
}

static uint64_t AppleDisplayAscMailboxRead64(void *Opaque, uint32_t Offset)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (Offset == NTASI_ASC_MBOX_I2A_RECV0 &&
        AppleDisplayDcpepRingIsArmed()) {
        struct asi_disp_isr_message Message;

        if (!asi_disp_isr_large_ring_pop(AppleDisplayDcpepRing, &Message)) {
            /* Cannot happen: control reported not-empty and this reader is
             * the only popper. Return 0 rather than fall through to a FIFO
             * this side does not own while armed. */
            return 0;
        }
        AppleDisplayDcpepRingEndpoint = Message.endpoint;
        AppleDisplayDcpepRingEndpointValid = TRUE;
        return Message.payload;
    }
    if (Offset == NTASI_ASC_MBOX_I2A_RECV1 &&
        AppleDisplayDcpepRingIsArmed()) {
        /* Paired with the recv0 pop immediately above; consumed once. */
        uint32_t endpoint = AppleDisplayDcpepRingEndpointValid
                                ? AppleDisplayDcpepRingEndpoint
                                : 0u;

        AppleDisplayDcpepRingEndpointValid = FALSE;
        return endpoint;
    }
    if (!AppleDisplayRangeValid(Platform->MailboxRegisterLength, Offset,
                                sizeof(ULONG64))) {
        return 0;
    }
    return READ_REGISTER_ULONG64(
        (volatile ULONG64 *)(Platform->MailboxRegisters + Offset));
}

static void AppleDisplayAscMailboxWrite64(void *Opaque, uint32_t Offset,
                                          uint64_t Value)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (AppleDisplayRangeValid(Platform->MailboxRegisterLength, Offset,
                               sizeof(ULONG64))) {
        WRITE_REGISTER_ULONG64(
            (volatile ULONG64 *)(Platform->MailboxRegisters + Offset),
            Value);
    }
}

static void AppleDisplayAscReadBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static void AppleDisplayAscWriteBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static void AppleDisplayAscService(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(1);
}

/* v4 mailbox (ntasi_asc_init): the v8 postoffice pair ops stay NULL. */
static const struct ntasi_asc_ops AppleDisplayAscOps = {
    .cpu_read32 = AppleDisplayAscCpuRead32,
    .cpu_write32 = AppleDisplayAscCpuWrite32,
    .mailbox_read32 = AppleDisplayAscMailboxRead32,
    .mailbox_read64 = AppleDisplayAscMailboxRead64,
    .mailbox_write64 = AppleDisplayAscMailboxWrite64,
    .dma_read_barrier = AppleDisplayAscReadBarrier,
    .dma_write_barrier = AppleDisplayAscWriteBarrier,
    .service = AppleDisplayAscService,
};

static uint64_t AppleDisplayRtkitHighestPhysical(
    const APPLE_DISPLAY_RTKIT_PLATFORM *Platform)
{
    return Platform->Dart->Snapshot.pa_width == 63u
               ? UINT64_MAX >> 1
               : (UINT64_C(1) << Platform->Dart->Snapshot.pa_width) - 1u;
}

static int AppleDisplayRtkitAllocatePages(
    void *Opaque, uint8_t Endpoint, size_t Size, size_t Alignment,
    struct asi_dcp_rtkit_page_allocation *Allocation)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    PAPPLE_DISPLAY_RTKIT_ALLOCATION Cookie;
    PHYSICAL_ADDRESS Lowest;
    PHYSICAL_ADDRESS Highest;
    PHYSICAL_ADDRESS Boundary;
    PHYSICAL_ADDRESS RawPhysical;
    SIZE_T RawSize;
    SIZE_T PageCount;
    SIZE_T CookieSize;
    SIZE_T Offset;
    SIZE_T Index;
    PVOID RawVa;
    uint64_t AlignedPhysical;
    uint64_t HighestPhysical;

    UNREFERENCED_PARAMETER(Endpoint);
    if (Platform == NULL || Allocation == NULL || Size == 0 ||
        Alignment != NTASI_DART_PAGE_SIZE ||
        (Size & (Alignment - 1u)) != 0 ||
        Size > SIZE_MAX - (Alignment - 1u)) {
        return -1;
    }
    PageCount = Size / Alignment;
    if (PageCount == 0 ||
        PageCount > (SIZE_MAX - FIELD_OFFSET(
                                  APPLE_DISPLAY_RTKIT_ALLOCATION,
                                  PhysicalPages)) /
                        sizeof(uint64_t)) {
        return -1;
    }
    CookieSize = FIELD_OFFSET(APPLE_DISPLAY_RTKIT_ALLOCATION,
                              PhysicalPages) +
                 PageCount * sizeof(uint64_t);
    Cookie = ExAllocatePool2(POOL_FLAG_NON_PAGED, CookieSize,
                             APPLE_DISPLAY_RTKIT_POOL_TAG);
    if (Cookie == NULL) {
        return -1;
    }
    RtlZeroMemory(Cookie, CookieSize);
    RawSize = Size + (Alignment - 1u);
    HighestPhysical = AppleDisplayRtkitHighestPhysical(Platform);
    Lowest.QuadPart = 0;
    Highest.QuadPart = (LONGLONG)HighestPhysical;
    Boundary.QuadPart = 0;
    RawVa = MmAllocateContiguousMemorySpecifyCache(
        RawSize, Lowest, Highest, Boundary, MmNonCached);
    if (RawVa == NULL) {
        ExFreePoolWithTag(Cookie, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return -1;
    }
    RawPhysical = MmGetPhysicalAddress(RawVa);
    if (RawPhysical.QuadPart < 0) {
        MmFreeContiguousMemory(RawVa);
        ExFreePoolWithTag(Cookie, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return -1;
    }
    Offset = (SIZE_T)((Alignment -
                       ((uint64_t)RawPhysical.QuadPart & (Alignment - 1u))) &
                      (Alignment - 1u));
    AlignedPhysical = (uint64_t)RawPhysical.QuadPart + Offset;
    if (AlignedPhysical > HighestPhysical ||
        Size - 1u > HighestPhysical - AlignedPhysical) {
        MmFreeContiguousMemory(RawVa);
        ExFreePoolWithTag(Cookie, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return -1;
    }
    Cookie->RawVa = RawVa;
    Cookie->RawSize = RawSize;
    Cookie->AlignedSize = Size;
    for (Index = 0; Index < PageCount; Index++) {
        Cookie->PhysicalPages[Index] =
            AlignedPhysical + (uint64_t)Index * Alignment;
    }
    Allocation->cpu_address = (uint8_t *)RawVa + Offset;
    Allocation->size = Size;
    Allocation->physical_pages = Cookie->PhysicalPages;
    Allocation->page_count = PageCount;
    Allocation->cookie = Cookie;
    RtlZeroMemory(Allocation->cpu_address, Size);
    return 0;
}

static void AppleDisplayRtkitReleasePages(
    void *Opaque, uint8_t Endpoint,
    struct asi_dcp_rtkit_page_allocation *Allocation)
{
    PAPPLE_DISPLAY_RTKIT_ALLOCATION Cookie;

    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Endpoint);
    if (Allocation == NULL || Allocation->cookie == NULL) {
        return;
    }
    Cookie = Allocation->cookie;
    MmFreeContiguousMemory(Cookie->RawVa);
    ExFreePoolWithTag(Cookie, APPLE_DISPLAY_RTKIT_POOL_TAG);
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

static void AppleDisplayRtkitCrashed(
    void *Opaque, const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    UNREFERENCED_PARAMETER(Crashlog);
    InterlockedExchange(&Platform->Crashed, 1);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
               "AppleDisplay: DCP RTKit crash notification\n");
}

static const struct asi_dcp_rtkit_transport_ops AppleDisplayRtkitOps = {
    AppleDisplayRtkitAllocatePages,
    AppleDisplayRtkitReleasePages,
    AppleDisplayRtkitCrashed,
};

BOOLEAN AppleDisplayRtkitPlatformIsrPeek(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    ULONG Control;

    if (Platform == NULL || Platform->MailboxRegisters == NULL) {
        return FALSE;
    }
    Control = READ_REGISTER_ULONG(
        (PULONG)(Platform->MailboxRegisters + NTASI_ASC_MBOX_I2A_CONTROL));
    return (Control & NTASI_ASC_MBOX_CONTROL_EMPTY) == 0 ? TRUE : FALSE;
}

VOID AppleDisplayRtkitPlatformIsrReceive(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _Out_ uint64_t *Payload, _Out_ uint32_t *Endpoint)
{
    if (Payload != NULL) {
        *Payload = 0;
    }
    if (Endpoint != NULL) {
        *Endpoint = 0;
    }
    if (Platform == NULL || Platform->MailboxRegisters == NULL ||
        Payload == NULL || Endpoint == NULL) {
        return;
    }
    /*
     * Order matters and is hardware behaviour, not style: reading RECV1 is
     * what pops the entry and lets the FIFO -- and therefore the level
     * triggered line -- advance. RECV0 must be read first or the payload
     * belongs to the next message.
     */
    *Payload = READ_REGISTER_ULONG64(
        (PULONG64)(Platform->MailboxRegisters + NTASI_ASC_MBOX_I2A_RECV0));
    *Endpoint = (uint32_t)READ_REGISTER_ULONG64(
        (PULONG64)(Platform->MailboxRegisters + NTASI_ASC_MBOX_I2A_RECV1));
}

BOOLEAN AppleDisplayRtkitPlatformHasCrashed(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    if (Platform == NULL) {
        return FALSE;
    }
    return InterlockedCompareExchange(&Platform->Crashed, 0, 0) != 0
               ? TRUE
               : FALSE;
}

static int AppleDisplayAfkAllocatePages(
    void *Opaque, size_t Size, size_t Alignment,
    struct asi_dcp_afk_page_allocation *Allocation)
{
    struct asi_dcp_rtkit_page_allocation RtkitAllocation;
    int Status;

    RtlZeroMemory(&RtkitAllocation, sizeof(RtkitAllocation));
    Status = AppleDisplayRtkitAllocatePages(
        Opaque, ASI_DCP_IB_ENDPOINT, Size, Alignment, &RtkitAllocation);
    if (Status != 0) {
        return Status;
    }
    Allocation->cpu_address = RtkitAllocation.cpu_address;
    Allocation->size = RtkitAllocation.size;
    Allocation->physical_pages = RtkitAllocation.physical_pages;
    Allocation->page_count = RtkitAllocation.page_count;
    Allocation->cookie = RtkitAllocation.cookie;
    return 0;
}

static void AppleDisplayAfkReleasePages(
    void *Opaque, struct asi_dcp_afk_page_allocation *Allocation)
{
    struct asi_dcp_rtkit_page_allocation RtkitAllocation;

    RtkitAllocation.cpu_address = Allocation->cpu_address;
    RtkitAllocation.size = Allocation->size;
    RtkitAllocation.physical_pages = Allocation->physical_pages;
    RtkitAllocation.page_count = Allocation->page_count;
    RtkitAllocation.cookie = Allocation->cookie;
    AppleDisplayRtkitReleasePages(Opaque, ASI_DCP_IB_ENDPOINT,
                                  &RtkitAllocation);
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

static int AppleDisplayAfkSend(void *Opaque, uint8_t Endpoint,
                               uint64_t Payload)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    struct ntasi_asc_message Message;

    Message.payload = Payload;
    Message.endpoint = Endpoint;
    return ntasi_asc_send(&Platform->Asc, &Message) == NTASI_ASC_OK ? 0 : -1;
}

static void AppleDisplayAfkReadBarrier(void *Opaque)
{
    AppleDisplayAscReadBarrier(Opaque);
}

static void AppleDisplayAfkWriteBarrier(void *Opaque)
{
    AppleDisplayAscWriteBarrier(Opaque);
}

static const struct asi_dcp_afk_transport_ops AppleDisplayAfkOps = {
    AppleDisplayAfkAllocatePages,
    AppleDisplayAfkReleasePages,
    AppleDisplayAfkSend,
    AppleDisplayAfkReadBarrier,
    AppleDisplayAfkWriteBarrier,
};

static int AppleDisplayIbootAllocatePages(
    void *Opaque, size_t Size, size_t Alignment,
    struct asi_dcp_iboot_page_allocation *Allocation)
{
    struct asi_dcp_rtkit_page_allocation RtkitAllocation;
    int Status;

    RtlZeroMemory(&RtkitAllocation, sizeof(RtkitAllocation));
    Status = AppleDisplayRtkitAllocatePages(
        Opaque, ASI_DCP_IB_ENDPOINT, Size, Alignment, &RtkitAllocation);
    if (Status != 0) {
        return Status;
    }
    Allocation->cpu_address = RtkitAllocation.cpu_address;
    Allocation->size = RtkitAllocation.size;
    Allocation->physical_pages = RtkitAllocation.physical_pages;
    Allocation->page_count = RtkitAllocation.page_count;
    Allocation->cookie = RtkitAllocation.cookie;
    return 0;
}

static void AppleDisplayIbootReleasePages(
    void *Opaque, struct asi_dcp_iboot_page_allocation *Allocation)
{
    struct asi_dcp_rtkit_page_allocation RtkitAllocation;

    RtkitAllocation.cpu_address = Allocation->cpu_address;
    RtkitAllocation.size = Allocation->size;
    RtkitAllocation.physical_pages = Allocation->physical_pages;
    RtkitAllocation.page_count = Allocation->page_count;
    RtkitAllocation.cookie = Allocation->cookie;
    AppleDisplayRtkitReleasePages(Opaque, ASI_DCP_IB_ENDPOINT,
                                  &RtkitAllocation);
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

/*
 * Consume everything pending on the system endpoint's EPIC receive ring.
 * The AP never commands this endpoint; announcements ("system",
 * "powerlog-service") and reports only need to be READ so the firmware
 * sees ring progress -- the exact contract m1n1's announce loop implements
 * with rx + rx_ack (afk.c:707-800, no wire reply beyond the ring ack).
 */
static VOID AppleDisplaySystemAfkDrain(PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    struct ntasi_afk_runtime_entry Entry;

    while (asi_dcp_afk_transport_rx_peek(&Platform->SystemAfk, &Entry) ==
           NTASI_AFK_RUNTIME_DATA_READY) {
        if (asi_dcp_afk_transport_rx_ack(&Platform->SystemAfk) !=
            NTASI_AFK_RUNTIME_OK) {
            break;
        }
        Platform->SystemRxDrained++;
    }
}

/* Route one system-endpoint doorbell word: advance the AFK state machine
 * (handshake replies, GETBUF allocation) and drain whatever became
 * readable.  Failures are the OPTIONAL endpoint's problem, never the
 * caller's: the word is counted handled either way so a system-ep hiccup
 * cannot poison the display paths that share the mailbox. */
static VOID AppleDisplaySystemAfkHandle(PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
                                        uint64_t Payload)
{
    (void)asi_dcp_afk_transport_handle(&Platform->SystemAfk, Payload);
    AppleDisplaySystemAfkDrain(Platform);
}

static int AppleDisplayPumpOne(void *Opaque)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    struct ntasi_asc_message Message;
    int Status;

#if AGXW_ENABLE_IOMFB_CLIENT
    /* Do not pop a shared FIFO word while a blocking dcpep caller owns its
     * ACK. Check before transport_service, because checking the endpoint after
     * the pop is already too late. */
    if (Platform->Dcpep.initialized != 0 &&
        Platform->Dcpep.call_pending >
            asi_dcp_dcpep_runtime_outstanding(&Platform->Dcpep)) {
        return -1;
    }
#endif
    Status = asi_dcp_rtkit_transport_service(&Platform->Transport,
                                                &Message);
    if (Status == NTASI_RTKIT_RUNTIME_NO_MESSAGE) {
        KeStallExecutionProcessor(APPLE_DISPLAY_IBOOT_NO_MESSAGE_STALL_US);
        return 0;
    }
    if (Status == NTASI_RTKIT_RUNTIME_OK) {
        return 0;
    }
    if (Status != NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: iBoot pump transport error status=%d\n",
                   Status);
        return -1;
    }
    if (Message.endpoint == ASI_DCP_SYSTEM_ENDPOINT &&
        Platform->SystemAfkInitialized) {
        AppleDisplaySystemAfkHandle(Platform, Message.payload);
        return 0;
    }
    /*
     * Both IOMFB and iBoot modes share one mailbox FIFO while endpoint 0x37
     * (dcpep) is initialized. Dispatch any interleaved dcpep word whenever no
     * blocking dcpep call owns its ACK so unsolicited endpoint-0x37 traffic
     * never aborts an in-flight iBoot command with a protocol error.
     */
#if AGXW_ENABLE_IOMFB_CLIENT
    if (Message.endpoint == ASI_DCPEP_ENDPOINT &&
        Platform->Dcpep.initialized != 0 &&
        Platform->Dcpep.call_pending ==
            asi_dcp_dcpep_runtime_outstanding(&Platform->Dcpep)) {
        int DcpepStatus = asi_dcp_dcpep_runtime_dispatch(&Platform->Dcpep,
                                                         Message.payload);
        if (DcpepStatus < 0) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                       "AppleDisplay: iBoot pump dcpep dispatch error=%d "
                       "payload=%llx (ignored)\n",
                       DcpepStatus, (unsigned long long)Message.payload);
        }
        return 0;
    }
#endif
    if (Message.endpoint != ASI_DCP_IB_ENDPOINT) {
        /* Match AppleDcpDcpepRuntimeCore's governing rule: unrecognised
         * foreign coprocessor endpoints are ignorable-and-logged, never a
         * fatal iBoot protocol error that poisons channel_dirty. */
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                   "AppleDisplay: iBoot pump ignoring foreign ep=0x%x "
                   "payload=%llx\n",
                   (ULONG)Message.endpoint,
                   (unsigned long long)Message.payload);
        return 0;
    }
    {
        int AfkStatus = asi_dcp_afk_transport_handle(&Platform->IbootAfk,
                                                     Message.payload);
        if (AfkStatus < 0) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: iBoot AFK handle error=%d payload=%llx\n",
                       AfkStatus, (unsigned long long)Message.payload);
            return -1;
        }
    }
    return 0;
}

static const struct asi_dcp_iboot_runtime_ops AppleDisplayIbootOps = {
    AppleDisplayIbootAllocatePages,
    AppleDisplayIbootReleasePages,
    AppleDisplayPumpOne,
    AppleDisplayAfkReadBarrier,
    AppleDisplayAfkWriteBarrier,
};

/*
 * Per-iteration busy-wait for the bring-up pump, in microseconds.
 *
 * The dcpep transport is polled (no DCP mailbox interrupt has ever fired on
 * this machine), and the steady-state pump's "100 us" KeDelayExecutionThread
 * really lasts one clock tick -- 1 to 15.625 ms.  During the boot storm that
 * tick tax dominated the wall time: the 0.1.334 success cost 4600 ms for
 * ~260 messages, i.e. mostly quantised sleeping, not DCP work.  The
 * bring-up therefore runs the pump in SPIN mode (KeStallExecutionProcessor,
 * PASSIVE level, PnP thread, bounded by the wall-clock deadline), which
 * polls the mailbox at microsecond granularity.  Present-path pumping is
 * untouched: DcpepPumpSpin is set only around the open chain, so the
 * steady-state swap wait keeps its tick-sleep behaviour byte for byte.
 */
#define APPLE_DISPLAY_IOMFB_SPIN_STALL_US 10u
/* Backstop interval once the DCP interrupt is the primary wake. Long enough
 * that the timer stops dominating the wait, short enough that a missed wake
 * costs well under one 16.7 ms frame. */
#define APPLE_DISPLAY_DCPEP_ARMED_BACKSTOP_US 2000u

/* Sub-tick wait state for the DCPEP pump, kept at file scope on purpose.
 *
 * It cannot live in APPLE_DISPLAY_RTKIT_PLATFORM: that struct is embedded in
 * AGXW_ADAPTER ahead of every crash-decoder anchor, and AppleAgxWddm.h states
 * the rule plainly, that fields are appended at the tail and anchors remain
 * unmoved. Growing the platform would move all of them.
 *
 * One instance is correct here because there is exactly one DCP display
 * complex on this part: ASI_DISP_DCP_INTERRUPT_COUNT is 5, one DART fault line
 * and four mailbox lines, and the driver constructs one platform for it. The
 * timer is created on first use and destroyed by the platform release. */
/* The IRQL contract is one named helper per question, never a raw
 * KeGetCurrentIrql() at a decision site. The pump asks a different question
 * from the transport ceiling: it needs exactly PASSIVE_LEVEL, because
 * KeWaitForSingleObject on a timer event is a PASSIVE-only wait, whereas
 * AppleDisplayRtkitPlatformIrqlTooHigh answers "above APC_LEVEL" for helpers
 * that legitimately run under the runtime fast mutex. */
static BOOLEAN AppleDisplayDcpepPumpIrqlCanWait(VOID)
{
    return KeGetCurrentIrql() == PASSIVE_LEVEL;
}

static PEX_TIMER AppleDisplayDcpepPumpTimer;
static KEVENT AppleDisplayDcpepPumpEvent;
static volatile LONG AppleDisplayDcpepPumpTimerState;

static VOID AppleDisplayDcpepPumpTimerCallback(
    PEX_TIMER Timer, PVOID Context)
{
    UNREFERENCED_PARAMETER(Timer);
    UNREFERENCED_PARAMETER(Context);
    (VOID)KeSetEvent(&AppleDisplayDcpepPumpEvent, IO_NO_INCREMENT, FALSE);
}

/* 0 = available to create, 1 = creating, 2 = ready, 3 = unavailable while
 * teardown owns the object. */
static BOOLEAN AppleDisplayDcpepPumpTimerReady(VOID)
{
    LONG state = InterlockedCompareExchange(
        &AppleDisplayDcpepPumpTimerState, 1, 0);

    if (state == 2)
        return TRUE;
    if (state != 0)
        return FALSE;
    KeInitializeEvent(&AppleDisplayDcpepPumpEvent, SynchronizationEvent,
                      FALSE);
    AppleDisplayDcpepPumpTimer = ExAllocateTimer(
        AppleDisplayDcpepPumpTimerCallback, NULL,
        EX_TIMER_HIGH_RESOLUTION);
    /* Allocation failure owns no object. Return to available so a later wait
     * or Start epoch can retry instead of permanently forcing tick-rounded
     * sleeps after one transient pool failure. */
    (VOID)InterlockedExchange(
        &AppleDisplayDcpepPumpTimerState,
        AppleDisplayDcpepPumpTimer != NULL ? 2 : 0);
    return AppleDisplayDcpepPumpTimer != NULL;
}

/* Called from the DPC after the ISR has pushed. A pump parked on the timer
 * event wakes immediately instead of serving out its sleep, which is the whole
 * point of having the interrupt. Harmless when no pump is waiting: the event
 * is a synchronization event and the next wait consumes the signal. */
VOID AppleDisplayDcpepPumpWake(VOID)
{
    if (InterlockedCompareExchange(
            &AppleDisplayDcpepPumpTimerState, 0, 0) != 2)
        return;
    (VOID)KeSetEvent(&AppleDisplayDcpepPumpEvent, IO_NO_INCREMENT, FALSE);
}

VOID AppleDisplayDcpepPumpTimerTeardown(VOID)
{
    if (InterlockedCompareExchange(
            &AppleDisplayDcpepPumpTimerState, 3, 2) != 2)
        return;
    if (AppleDisplayDcpepPumpTimer != NULL) {
        /* Cancel and wait: the callback touches file-scope state. */
        (VOID)ExDeleteTimer(AppleDisplayDcpepPumpTimer, TRUE, TRUE, NULL);
        AppleDisplayDcpepPumpTimer = NULL;
    }
    /* A retained StopDevice can be followed by StartDevice on the same driver
     * image. Let the next wait recreate the high-resolution timer instead of
     * permanently falling back to tick-rounded sleeps. */
    (VOID)InterlockedExchange(&AppleDisplayDcpepPumpTimerState, 0);
}

static int AppleDisplayDcpepPump(void *Opaque)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    LARGE_INTEGER Delay;

    /* Bring-up only (see APPLE_DISPLAY_IOMFB_SPIN_STALL_US): microsecond
     * polling on the PnP thread, bounded by the open deadline.  Every other
     * caller keeps the historical tick sleep. */
    if (Platform != NULL && Platform->DcpepPumpSpin) {
        KeStallExecutionProcessor(APPLE_DISPLAY_IOMFB_SPIN_STALL_US);
        return 0;
    }
    /* How long to sleep before looking again, and what may cut it short.
     *
     * KeDelayExecutionThread cannot sleep for less than the system timer
     * granularity: it rounds up. That turned this 100 us request into a full
     * tick, and since PresentScanout cannot return until DCP reports the swap
     * terminal, the rounding landed directly on the frame time. Measured on
     * 0.1.723 across 222 presents: 41.6 ms mean, 91.2 ms max, against a 16.7 ms
     * frame period. An EX_TIMER_HIGH_RESOLUTION timer signalling an event
     * honours the requested interval, so the loop converges on real latency.
     *
     * Once the DCP interrupt owns the mailbox the timer stops being the thing
     * that ends the wait and becomes a backstop, because the display DPC
     * signals this event the instant the ISR has pushed. Polling every 100 us
     * then buys nothing and costs a great deal: an A408 acknowledgement
     * measured at ~40 ms is about 400 arm-and-wait cycles per present, all of
     * them finding nothing. The backstop stretches to 2 ms while armed, which
     * is still well inside a 16.7 ms frame if a wake is ever missed.
     *
     * PASSIVE_LEVEL only, which every caller of this pump already is. */
    Delay.QuadPart =
        -(LONGLONG)(AppleDisplayDcpepRingIsArmed()
                        ? APPLE_DISPLAY_DCPEP_ARMED_BACKSTOP_US
                        : ASI_DCP_DCPEP_WAIT_INTERVAL_US) * 10;
    if (AppleDisplayDcpepPumpIrqlCanWait() &&
        AppleDisplayDcpepPumpTimerReady()) {
        /* Deliberately NOT cleared first.
         *
         * The event is a synchronization event, so a wait consumes exactly one
         * signal and re-arms it. Clearing here would discard a signal the DPC
         * raised while this thread was busy processing the previous message,
         * and that is a lost wake, not a spurious one: the message is already
         * in the ring and nothing will signal again for it. At worst a stale
         * signal costs one extra trip round the poll loop, which is free. */
        if (ExSetTimer(AppleDisplayDcpepPumpTimer, Delay.QuadPart, 0,
                       NULL)) {
            /* Already queued: cancel and fall through rather than wait on a
             * completion that belongs to an earlier request. */
            (VOID)ExCancelTimer(AppleDisplayDcpepPumpTimer, NULL);
        } else {
            (VOID)KeWaitForSingleObject(
                &AppleDisplayDcpepPumpEvent, Executive, KernelMode, FALSE,
                NULL);
            (VOID)ExCancelTimer(AppleDisplayDcpepPumpTimer, NULL);
            return 0;
        }
    }
    return NT_SUCCESS(KeDelayExecutionThread(KernelMode, FALSE, &Delay))
               ? 0
               : -1;
}


static uint64_t AppleDisplayDcpepNowUs(void *Opaque)
{
    ULONG64 Qpc = 0;

    UNREFERENCED_PARAMETER(Opaque);
    return (uint64_t)KeQueryInterruptTimePrecise(&Qpc) / 10u;
}

static int AppleDisplayDcpepOtherApplication(
    void *Opaque, const struct ntasi_asc_message *Message)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (Platform == NULL || Message == NULL) {
        return -1;
    }
    /* System-endpoint traffic surfacing while a dcpep call is pumped: the
     * boot storm and the endpoint's own handshake/announcements share one
     * mailbox FIFO.  Dropping these words would stall the endpoint the
     * firmware's late-init service announcements ride on. */
    if (Message->endpoint == ASI_DCP_SYSTEM_ENDPOINT &&
        Platform->SystemAfkInitialized) {
        AppleDisplaySystemAfkHandle(Platform, Message->payload);
        return 0;
    }
    if (Message->endpoint != ASI_DCP_IB_ENDPOINT ||
        !Platform->IbootAfkInitialized) {
        return -1;
    }
    return asi_dcp_afk_transport_handle(&Platform->IbootAfk,
                                          Message->payload) < 0
               ? -1
               : 0;
}

/*
 * A monotonic nanosecond clock for swap accounting. Interrupt time is used
 * rather than system time because it does not step with clock adjustments,
 * and the swap tracker's phase model would read a step as a discontinuity.
 */
static uint64_t AppleDisplayNowNs(void)
{
    ULONG64 Qpc = 0;

    return (uint64_t)KeQueryInterruptTimePrecise(&Qpc) * 100u;
}

#define APPLE_DISPLAY_POLLING_SWAP_DEADLINE_FRAMES 8u

static NTSTATUS AppleDisplayDcpepRuntimeStatus(int CoreStatus);

/* The blocking D589 wait is deliberately gone.
 *
 * It polled at 100 us until the swap reached a terminal state, costing a whole
 * frame per present waiting for work DCP already owned. Completion is a
 * DCP-initiated callback; with the interrupt path armed it arrives through the
 * ISR ring and the PASSIVE ring worker instead. Asahi has no equivalent wait:
 * dcp_swap_submit takes a callback and the swap completes from the receive
 * path, never from the submitter.
 */

/* ---- IOMFB AP-client platform glue ----
 *
 * Only reached when Platform->DcpClientMode == IOMFB.  The default IBOOT path
 * never constructs the client, never registers these ops, and never sets
 * IomfbClientActive, so a default boot is byte-for-byte the proven endpoint
 * 0x23 path.
 */

/* One on-demand DART mapping the boot storm's memory callbacks own.  Released
 * only after firmware quiesce (DCP may reference the buffer until then). */
typedef struct _APPLE_DISPLAY_IOMFB_MAPPING {
    BOOLEAN Used;
    BOOLEAN IsAllocation; /* TRUE: alloc_map (owns physical); FALSE: map_physical */
    /* TRUE while the same pages are ALSO mapped -- at the same IOVA -- into
     * the disp0 piodma stream (D201).  Cleared by D202/unmap_piodma or by
     * release, both of which unmap the piodma side first. */
    BOOLEAN PiodmaMapped;
    /* The primary piodma runtime installed the PTEs but its invalidate failed.
     * The mapping remains owned and must be removed successfully before a
     * clean map can be attempted again. */
    BOOLEAN PiodmaMapInvalidatePending;
    /* A shared-root page-table update succeeded, but the required SID-4 TLB
     * invalidate did not. Retain the slot and retry that invalidate before
     * any physical page may be freed. */
    BOOLEAN PiodmaExtraInvalidatePending;
    struct asi_dcp_rtkit_page_allocation Allocation;
    uint64_t Iova;
    uint64_t MappedLength;
} APPLE_DISPLAY_IOMFB_MAPPING, *PAPPLE_DISPLAY_IOMFB_MAPPING;

/* 128 memdescs (ASI_DCP_IOMFB_MAX_MEMDESC) + up to 8 register mappings. */
#define APPLE_DISPLAY_IOMFB_MAPPING_CAPACITY \
    (ASI_DCP_IOMFB_MAX_MEMDESC + ASI_DCP_IOMFB_MAX_DISP_REGISTERS)

/*
 * The pmgr bandwidth-scratch window (t602x-die0.dtsi:220-224 pmgr_dcp
 * `reg = <0x2 0x8e3d0000 0x0 0x4000>`).  It is NOT one of the DCP MMIO
 * resources this driver owns; it is only ever named as the physical address
 * DCP's D3 rt_bandwidth reply carries (Asahi dcp.c:794-818), so its base is a
 * constant here.  The scratch offset 0x1208 comes from the dcp node's
 * `apple,bw-scratch = <&pmgr_dcp 0 4 0x1208>` (t602x-die0.dtsi:627).
 *
 * UNVERIFIED against a live J414s dcpep trace: neither m1n1's t600x nor
 * Asahi's generic parse pins these exact numbers for t6020.  If wrong, D3
 * hands DCP a bad scratch address; the effect at bring-up is unknown, so
 * this is flagged as a guess.
 */
#define APPLE_DISPLAY_IOMFB_PMGR_DCP_BASE UINT64_C(0x28e3d0000)
#define APPLE_DISPLAY_IOMFB_PMGR_DCP_LENGTH UINT64_C(0x4000)
#define APPLE_DISPLAY_IOMFB_BW_SCRATCH_OFFSET 0x1208u

/*
 * Silence tolerance during the A401 boot storm, in CONSECUTIVE quiet polls.
 *
 * A progress watchdog, NOT a time bound.  With the spin pump above, one
 * quiet poll is ~10 us of real time, so 200000 consecutive quiet polls is
 * roughly 2 s of TRUE mailbox silence -- long enough for any legitimate
 * firmware work gap the storm has shown (the measured storm never goes
 * quiet for more than tens of milliseconds), and still 5x faster than the
 * wall-clock deadline at declaring a dead call.  The wall-clock authority
 * over the whole chain is APPLE_DISPLAY_IOMFB_OPEN_DEADLINE_US below; this
 * budget only exists to fail a SILENT call faster than the deadline would.
 */
#define APPLE_DISPLAY_IOMFB_OPEN_QUIET_POLLS 200000u

/*
 * HARD WALL-CLOCK DEADLINE for the entire A401..A411 bring-up chain,
 * including the nested D120 boot chain and every callback serviced along the
 * way.  One timestamp is taken before A401 and the ABSOLUTE deadline is
 * armed in the dcpep runtime, which tests it on every wait iteration of
 * every (nested) call, so per-call and per-nesting budgets cannot compound.
 *
 * 10 seconds: 2.2x the measured full-chain cost, and the measured cost is
 * itself an overestimate of DCP's real work (see the spin-pump note above --
 * most of the 4600 ms was our own tick-quantised sleeping, which the spin
 * pump reclaims).  The margin covers a cold panel, firmware variance, and
 * the possibility that spin polling shifts where time is spent; the bound
 * exists so a genuinely wedged DCP costs at most 10 s of boot latency
 * before the iBoot fallback carries the panel.
 *
 * History, all measured on J414s:
 *   4 s  -> elapsed  4010 ms, Boot1Step=1, DeadlineHits=1  (A373 never SENT --
 *           a void-output call rejected by our own argument validation)
 *   30 s -> elapsed 30012 ms, Boot1Step=1, DeadlineHits=1  (same bug; 7.5x the
 *           budget bought nothing, proving it was not a time problem)
 *   4 s  -> Boot1Step=7 Boot1Status=0, CallbacksSeen=250, PiodmaRequests=17
 *           rejects=0, HandlerFailures=0, DeadlineHits=1  (the nested D120 boot
 *           chain now COMPLETES; only the outer A401 start_signal is abandoned)
 *
 * That last run is the one this constant answers: DCP is demonstrably still
 * working when we cut it off -- 72 more callbacks than the stalled build, 17
 * live piodma mappings, zero handler failures, and a ring tail that keeps
 * changing (D121 boot_2, D593, D401, D208...).  A hang looks like a frozen ring
 * and a frozen callback count; this looks like a coprocessor mid-flight.
 *
 *   20 s -> OpenStep=6 ClientOpen=1, elapsed 4600 ms (0.1.334, first full
 *           open; the 4 s budget above had been cutting off a SUCCEEDING
 *           bring-up 600 ms short of the finish)
 *
 * IBOOT mode (knob=0, the default) never arms any of this.
 */
/* Healthy spin-pumped A401 bring-up completes in ~29-72 ms. Bound the
 * APC_LEVEL spin to 2.5 s so a wedged DCP falls back cleanly to iBoot
 * without freezing Windows boot. */
#define APPLE_DISPLAY_IOMFB_OPEN_DEADLINE_US (2500u * 1000u)

/* After a failed open, keep answering whatever DCP is still sending for at
 * most this long (or until it goes quiet), so the firmware is not left
 * mid-transaction while the iboot endpoint takes over the panel. */
#define APPLE_DISPLAY_IOMFB_SETTLE_BUDGET_US (500u * 1000u)
/* Back-to-back empty polls that count as "DCP has gone quiet". */
#define APPLE_DISPLAY_IOMFB_SETTLE_QUIET_POLLS 10u

static PAPPLE_DISPLAY_IOMFB_MAPPING AppleDisplayIomfbMappingSlot(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    uint32_t i;

    if (Platform->IomfbMappings == NULL)
        return NULL;
    for (i = 0; i < Platform->IomfbMappingCapacity; i++) {
        if (!Platform->IomfbMappings[i].Used)
            return &Platform->IomfbMappings[i];
    }
    return NULL;
}

static int AppleDisplayIomfbOpsCall(void *Opaque, const char Tag[4],
                                    const void *Input, uint32_t InputLength,
                                    uint32_t OutputLength, uint8_t *Output,
                                    size_t OutputCapacity)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    return asi_dcp_dcpep_runtime_call(&Platform->Dcpep, Tag, Input,
                                        InputLength, OutputLength, Output,
                                        OutputCapacity) ==
                   ASI_DCP_DCPEP_RUNTIME_OK
               ? 0
               : -1;
}

static int AppleDisplayIomfbOpsAllocMap(void *Opaque, uint64_t Size,
                                        uint64_t *Dva, void **Cookie)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    PAPPLE_DISPLAY_IOMFB_MAPPING Slot;
    uint64_t Iova = 0;
    size_t Aligned;
    int CoreStatus;

    if (Dva == NULL || Cookie == NULL || Size == 0 ||
        Size > SIZE_MAX - (NTASI_DART_PAGE_SIZE - 1u)) {
        return -1;
    }
    Slot = AppleDisplayIomfbMappingSlot(Platform);
    if (Slot == NULL)
        return -1;
    Aligned = (size_t)((Size + (NTASI_DART_PAGE_SIZE - 1u)) &
                       ~((uint64_t)NTASI_DART_PAGE_SIZE - 1u));
    RtlZeroMemory(&Slot->Allocation, sizeof(Slot->Allocation));
    if (AppleDisplayRtkitAllocatePages(Platform, ASI_DCPEP_ENDPOINT, Aligned,
                                       NTASI_DART_PAGE_SIZE,
                                       &Slot->Allocation) != 0) {
        return -1;
    }
    CoreStatus = ntasi_dart_handoff_map_pages(
        &Platform->Dart->Runtime, Slot->Allocation.physical_pages,
        Slot->Allocation.page_count, &Iova);
    if (CoreStatus != NTASI_DART_HANDOFF_OK) {
        if (CoreStatus == NTASI_DART_HANDOFF_ERR_INVALIDATE) {
            /* The PTEs and IOVA bitmap are owned even though DCP cannot use
             * the failed mapping. Retain the allocation in a platform slot;
             * teardown walks every slot after firmware stops and retries the
             * invalidate before freeing these pages. */
            Slot->Used = TRUE;
            Slot->IsAllocation = TRUE;
            Slot->Iova = Iova;
            Slot->MappedLength = Aligned;
            Platform->IomfbMappingCount++;
            return -1;
        }
        AppleDisplayRtkitReleasePages(Platform, ASI_DCPEP_ENDPOINT,
                                      &Slot->Allocation);
        return -1;
    }
    Slot->Used = TRUE;
    Slot->IsAllocation = TRUE;
    Slot->Iova = Iova;
    Slot->MappedLength = Aligned;
    Platform->IomfbMappingCount++;
    *Dva = Iova;
    *Cookie = Slot;
    return 0;
}

static int AppleDisplayIomfbOpsMapPhysical(void *Opaque, uint64_t Physical,
                                           uint64_t Size, uint64_t *Dva,
                                           void **Cookie)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    PAPPLE_DISPLAY_IOMFB_MAPPING Slot;
    uint64_t *Pages = NULL;
    uint64_t Iova = 0;
    uint64_t Aligned;
    uint64_t PageCount;
    uint64_t Index;
    int CoreStatus;

    if (Dva == NULL || Cookie == NULL || Size == 0 ||
        (Physical & (NTASI_DART_PAGE_SIZE - 1u)) != 0) {
        return -1;
    }
    Slot = AppleDisplayIomfbMappingSlot(Platform);
    if (Slot == NULL)
        return -1;
    Aligned = (Size + (NTASI_DART_PAGE_SIZE - 1u)) &
              ~((uint64_t)NTASI_DART_PAGE_SIZE - 1u);
    PageCount = Aligned / NTASI_DART_PAGE_SIZE;
    if (PageCount == 0 || PageCount > SIZE_MAX / sizeof(uint64_t))
        return -1;
    Pages = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                            (SIZE_T)(PageCount * sizeof(uint64_t)),
                            APPLE_DISPLAY_RTKIT_POOL_TAG);
    if (Pages == NULL)
        return -1;
    for (Index = 0; Index < PageCount; Index++)
        Pages[Index] = Physical + Index * NTASI_DART_PAGE_SIZE;
    CoreStatus = ntasi_dart_handoff_map_pages(
        &Platform->Dart->Runtime, Pages, (size_t)PageCount, &Iova);
    if (CoreStatus != NTASI_DART_HANDOFF_OK) {
        ExFreePoolWithTag(Pages, APPLE_DISPLAY_RTKIT_POOL_TAG);
        if (CoreStatus == NTASI_DART_HANDOFF_ERR_INVALIDATE) {
            /* map_physical owns no pages, but it still owns this IOVA until
             * the failed invalidate is retried during platform teardown. */
            Slot->Used = TRUE;
            Slot->IsAllocation = FALSE;
            RtlZeroMemory(&Slot->Allocation, sizeof(Slot->Allocation));
            Slot->Iova = Iova;
            Slot->MappedLength = Aligned;
            Platform->IomfbMappingCount++;
        }
        return -1;
    }
    ExFreePoolWithTag(Pages, APPLE_DISPLAY_RTKIT_POOL_TAG);
    Slot->Used = TRUE;
    Slot->IsAllocation = FALSE;
    RtlZeroMemory(&Slot->Allocation, sizeof(Slot->Allocation));
    Slot->Iova = Iova;
    Slot->MappedLength = Aligned;
    Platform->IomfbMappingCount++;
    *Dva = Iova;
    *Cookie = Slot;
    return 0;
}

/* Invalidate the piodma stream's TLB when the mapping write went through a
 * runtime whose own invalidate op names a different SID (the shared-root
 * routing -- see the PiodmaMapDart note in the header). */
static int AppleDisplayIomfbPiodmaExtraInvalidate(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    if (Platform->PiodmaSidDart != NULL &&
        Platform->PiodmaSidDart != Platform->PiodmaMapDart) {
        return AppleDisplayDartPlatformInvalidate(Platform->PiodmaSidDart) == 0
                   ? 0
                   : -1;
    }
    return 0;
}

/* D201 map_piodma: make an allocate_buffer memdesc visible through the
 * disp0 piodma stream at the SAME IOVA it already has in the DCP DART,
 * exactly as Asahi does (iomfb_template.c:263-301 maps memdesc->dva into
 * the piodma iommu domain and replies with that same dva).  map_physical
 * memdescs are refused like Asahi's non-sgl case. */
static int AppleDisplayIomfbUnmapPiodma(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    PAPPLE_DISPLAY_IOMFB_MAPPING Slot);

static int AppleDisplayIomfbOpsMapPiodma(void *Opaque, void *Cookie,
                                         uint64_t Dva, uint64_t *PiodmaDva)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    PAPPLE_DISPLAY_IOMFB_MAPPING Slot = Cookie;
    int CoreStatus;

    if (Platform == NULL || Slot == NULL || !Slot->Used ||
        PiodmaDva == NULL || Platform->PiodmaMapDart == NULL ||
        !Platform->PiodmaMapDart->Attached || !Slot->IsAllocation ||
        Slot->Iova != Dva) {
        return -1;
    }
    if (Slot->PiodmaExtraInvalidatePending) {
        if (AppleDisplayIomfbPiodmaExtraInvalidate(Platform) != 0)
            return -1;
        Slot->PiodmaExtraInvalidatePending = FALSE;
    }
    if (Slot->PiodmaMapped) {
        if (Slot->PiodmaMapInvalidatePending) {
            /* The failed primary invalidate left owned PTEs in a faulted
             * runtime. Remove that retained mapping first; unmap is the DART
             * core's retry path and clears the fault only after a real flush. */
            if (AppleDisplayIomfbUnmapPiodma(Platform, Slot) != 0)
                return -1;
        } else {
            *PiodmaDva = Slot->Iova;
            return 0;
        }
    }
    CoreStatus = ntasi_dart_handoff_map_pages_at(
        &Platform->PiodmaMapDart->Runtime, Slot->Iova,
        Slot->Allocation.physical_pages, Slot->Allocation.page_count);
    if (CoreStatus == NTASI_DART_HANDOFF_ERR_INVALIDATE) {
        Slot->PiodmaMapped = TRUE;
        Slot->PiodmaMapInvalidatePending = TRUE;
        return -1;
    }
    if (CoreStatus != NTASI_DART_HANDOFF_OK)
        return -1;
    Slot->PiodmaMapped = TRUE;
    Slot->PiodmaMapInvalidatePending = FALSE;
    Slot->PiodmaExtraInvalidatePending =
        Platform->PiodmaSidDart != NULL &&
        Platform->PiodmaSidDart != Platform->PiodmaMapDart;
    if (Slot->PiodmaExtraInvalidatePending &&
        AppleDisplayIomfbPiodmaExtraInvalidate(Platform) != 0) {
        return -1;
    }
    Slot->PiodmaExtraInvalidatePending = FALSE;
    *PiodmaDva = Slot->Iova;
    return 0;
}

static int AppleDisplayIomfbUnmapPiodma(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    PAPPLE_DISPLAY_IOMFB_MAPPING Slot)
{
    if (Platform == NULL || Slot == NULL || !Slot->Used)
        return -1;
    if (Slot->PiodmaMapped) {
        if (Platform->PiodmaMapDart == NULL ||
            ntasi_dart_handoff_unmap(
                &Platform->PiodmaMapDart->Runtime, Slot->Iova,
                Slot->MappedLength) != NTASI_DART_HANDOFF_OK) {
            return -1;
        }
        Slot->PiodmaMapped = FALSE;
        Slot->PiodmaMapInvalidatePending = FALSE;
        Slot->PiodmaExtraInvalidatePending =
            Platform->PiodmaSidDart != NULL &&
            Platform->PiodmaSidDart != Platform->PiodmaMapDart;
    }
    if (Slot->PiodmaExtraInvalidatePending) {
        if (AppleDisplayIomfbPiodmaExtraInvalidate(Platform) != 0)
            return -1;
        Slot->PiodmaExtraInvalidatePending = FALSE;
    }
    return 0;
}

static void AppleDisplayIomfbOpsUnmapPiodma(void *Opaque, void *Cookie)
{
    (void)AppleDisplayIomfbUnmapPiodma(Opaque, Cookie);
}

static void AppleDisplayIomfbOpsReleaseMapping(void *Opaque, void *Cookie)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    PAPPLE_DISPLAY_IOMFB_MAPPING Slot = Cookie;

    if (Slot == NULL || !Slot->Used)
        return;
    /* A release with the piodma side still mapped (D454 without a prior
     * D202) must tear that mapping down FIRST: freeing the physical pages
     * while the piodma stream still translates to them would leave a live
     * window onto recycled memory. */
    if (AppleDisplayIomfbUnmapPiodma(Platform, Slot) != 0)
        return;
    if (ntasi_dart_handoff_unmap(
            &Platform->Dart->Runtime, Slot->Iova,
            Slot->MappedLength) != NTASI_DART_HANDOFF_OK) {
        return;
    }
    if (Slot->IsAllocation) {
        AppleDisplayRtkitReleasePages(Platform, ASI_DCPEP_ENDPOINT,
                                      &Slot->Allocation);
    }
    RtlZeroMemory(Slot, sizeof(*Slot));
    if (Platform->IomfbMappingCount != 0)
        Platform->IomfbMappingCount--;
}

static uint64_t AppleDisplayIomfbOpsWallClockMs(void *Opaque)
{
    ULONG64 Now = 0;

    UNREFERENCED_PARAMETER(Opaque);
    /* Milliseconds since the UNIX epoch.  100-ns ticks since 1601-01-01; the
     * constant converts that epoch to 1970-01-01 (11644473600 s).  Asahi uses
     * ktime_get_real (iomfb_template.c:706-710).
     *
     * KeQuerySystemTime, not KeQuerySystemTimePrecise: the latter is a real
     * ntoskrnl import that this kernel does not resolve, and an unresolvable
     * import fails the WHOLE driver image at load time -- measured as
     * CM_PROB_DRIVER_FAILED_LOAD with Kernel-PnP status 0xC000026C
     * (STATUS_DRIVER_UNABLE_TO_LOAD), which takes the GPU out entirely.
     * KeQuerySystemTime reads KUSER_SHARED_DATA inline and imports nothing.
     * Its ~15.6 ms granularity is irrelevant here: DCP's get_time callback
     * wants a wall clock, not a scheduling-grade timestamp. */
    KeQuerySystemTime((PLARGE_INTEGER)&Now);
    return (uint64_t)Now / 10000u - UINT64_C(11644473600000);
}

static int AppleDisplayIomfbOpsChunkAlloc(void *Opaque, size_t Size,
                                          void **Buffer)
{
    UNREFERENCED_PARAMETER(Opaque);
    if (Buffer == NULL || Size == 0)
        return -1;
    *Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, Size,
                              APPLE_DISPLAY_RTKIT_POOL_TAG);
    return *Buffer != NULL ? 0 : -1;
}

static void AppleDisplayIomfbOpsChunkFree(void *Opaque, void *Buffer)
{
    UNREFERENCED_PARAMETER(Opaque);
    if (Buffer != NULL)
        ExFreePoolWithTag(Buffer, APPLE_DISPLAY_RTKIT_POOL_TAG);
}

/* Bring-up breadcrumb: forwarded to the device layer, which persists it to
 * the driver key and flushes BEFORE the named call is issued.  A hung
 * bring-up therefore leaves the dying step readable on the next boot. */
static void AppleDisplayIomfbOpsNote(void *Opaque, uint32_t Chain,
                                     uint32_t Step)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (Platform != NULL && Platform->IomfbBreadcrumb != NULL) {
        Platform->IomfbBreadcrumb(Platform->IomfbBreadcrumbContext, Chain,
                                  Step);
    }
}

static const struct asi_dcp_iomfb_ops AppleDisplayIomfbOps = {
    AppleDisplayIomfbOpsCall,
    AppleDisplayIomfbOpsAllocMap,
    AppleDisplayIomfbOpsMapPhysical,
    AppleDisplayIomfbOpsReleaseMapping,
    /* D201/D202: real piodma (disp0 stream 4) mappings when the stream was
     * adoptable at prepare; the ops themselves fall back to the safe reject
     * when PiodmaMapDart is NULL.  0.1.330 measured the reject as the
     * boot-chain wall: 178 callbacks, exactly one declined, stuck at
     * Boot1Step=5 (A000 late_init_signal). */
    AppleDisplayIomfbOpsMapPiodma,
    AppleDisplayIomfbOpsUnmapPiodma,
    AppleDisplayIomfbOpsWallClockMs,
    AppleDisplayIomfbOpsChunkAlloc,
    AppleDisplayIomfbOpsChunkFree,
    AppleDisplayIomfbOpsNote,
};

/*
 * After a FAILED open, DCP may still be mid-storm: callbacks it has already
 * queued deserve answers, and the words it keeps sending must not later
 * surface in the shared mailbox FIFO to poison an iboot command.  Service
 * and acknowledge whatever arrives until DCP goes quiet, under an absolute
 * budget so this drain cannot itself extend boot meaningfully.  New AP
 * calls are impossible throughout: the runtime refuses them once the
 * deadline marked the channel dirty, and nothing here issues any.
 */
#if AGXW_ENABLE_IOMFB_CLIENT
static VOID AppleDisplayIomfbSettleAfterFailedOpen(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    uint64_t DeadlineUs = AppleDisplayDcpepNowUs(Platform) +
                          APPLE_DISPLAY_IOMFB_SETTLE_BUDGET_US;
    uint32_t QuietPolls = 0;

    while (QuietPolls < APPLE_DISPLAY_IOMFB_SETTLE_QUIET_POLLS) {
        int CoreStatus;

        if (AppleDisplayDcpepNowUs(Platform) >= DeadlineUs)
            break;
        CoreStatus = asi_dcp_dcpep_runtime_poll(&Platform->Dcpep);
        if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE) {
            QuietPolls++;
            if (AppleDisplayDcpepPump(Platform) != 0)
                break;
            continue;
        }
        if (CoreStatus < 0)
            break;
        QuietPolls = 0;
    }
}
#endif /* AGXW_ENABLE_IOMFB_CLIENT */

/*
 * Bring up the SYSTEM endpoint (0x20) for an IOMFB-mode boot.  Every
 * reference client that runs the IOMFB chain starts this endpoint before
 * start_signal (Linux dcp_start -> systemep_init, dcp.c:519-522, always;
 * m1n1 experiments/dcp.py start_ep(0x20) + wait for the "system" service);
 * DCP announces its "system" and "powerlog-service" EPIC services on it.
 * The AP side here is deliberately minimal: complete the AFK handshake,
 * then consume whatever the endpoint sends (the pumps and dcpep waits
 * route endpoint-0x20 words here for the rest of the epoch).  Bounded by
 * the RTKit poll budget; failure is recorded and NEVER fails the boot --
 * the IOMFB chain proceeds either way and IBOOT mode never calls this.
 */
static VOID AppleDisplaySystemEndpointStart(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    ULONG Attempt;
    int CoreStatus;

    Platform->SystemEpStatus = STATUS_NOT_SUPPORTED;
    if (!Platform->SystemAfkInitialized || Platform->SystemAfkStarted) {
        return;
    }
    CoreStatus = ntasi_rtkit_runtime_start_endpoint(
        &Platform->Transport.rtkit, ASI_DCP_SYSTEM_ENDPOINT);
    if (CoreStatus != NTASI_RTKIT_RUNTIME_OK) {
        Platform->SystemEpStatus = STATUS_NOT_FOUND;
        return;
    }
    if (asi_dcp_afk_transport_start(&Platform->SystemAfk) !=
        NTASI_AFK_RUNTIME_OK) {
        Platform->SystemEpStatus = STATUS_DEVICE_PROTOCOL_ERROR;
        return;
    }
    for (Attempt = 0; Attempt < APPLE_DISPLAY_SYSTEM_EP_POLL_LIMIT; Attempt++) {
        if (Platform->SystemAfk.afk.state == NTASI_AFK_STATE_STARTED) {
            break;
        }
        if (AppleDisplayPumpOne(Platform) != 0) {
            Platform->SystemEpStatus = STATUS_DEVICE_PROTOCOL_ERROR;
            return;
        }
    }
    if (Platform->SystemAfk.afk.state != NTASI_AFK_STATE_STARTED) {
        Platform->SystemEpStatus = STATUS_IO_TIMEOUT;
        return;
    }
    Platform->SystemAfkStarted = TRUE;
    Platform->SystemEpStatus = STATUS_SUCCESS;
}

/*
 * Bring up the IOMFB AP client: allocate the mapping table, init the client
 * with the display-register inventory, then run the A401..A411 open chain.
 * On success the caller may set IomfbClientOpen (the dcpep present path is
 * gated on it).  On ANY failure this reverts every side effect and returns
 * an error so the caller keeps the proven iboot path fully intact.
 */
static NTSTATUS AppleDisplayIomfbClientBringUp(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    struct asi_dcp_iomfb_reg Regs[ASI_DCP_IOMFB_MAX_DISP_REGISTERS];
    uint32_t SavedQuiet;
#if AGXW_ENABLE_IOMFB_CLIENT
    uint64_t StartUs;
    uint64_t EndUs;
#endif
    int CoreStatus;

    if (Platform == NULL || !Platform->DcpepReady)
        return STATUS_INVALID_DEVICE_STATE;

    /*
     * Display-register index space DCP uses in D411 map_reg / D452
     * map_physical (Asahi dcp.c:870-899 dcp_get_disp_regs + t602x-die0.dtsi
     * reg-names "disp-0".."disp-3"):
     *   index 0 -> disp-0  (REG0, 0x388000000)
     *   index 1 -> disp-1  (REG1, 0x389320000)
     *   index 2 -> disp-2  (REG2, 0x389344000)
     *   index 3 -> disp-3  (REG3, 0x389800000)
     *   index 4 -> pmgr bandwidth scratch (not a DCP MMIO resource we own)
     * The DCP/DISP0 DART windows are deliberately NOT in this list: they are
     * IOMMU control, not display registers DCP maps for itself.
     */
    RtlZeroMemory(Regs, sizeof(Regs));
    if (Platform->Dart != NULL && Platform->Dart->IsT6000) {
        Regs[0].base = ASI_DISP_T6000_DCP_REG0_BASE;
        Regs[0].length = ASI_DISP_T6000_DCP_REG0_LENGTH;
        Regs[1].base = ASI_DISP_T6000_DCP_REG1_BASE;
        Regs[1].length = ASI_DISP_DCP_REG1_LENGTH;
        Regs[2].base = ASI_DISP_T6000_DCP_REG2_BASE;
        Regs[2].length = ASI_DISP_DCP_REG2_LENGTH;
        Regs[3].base = ASI_DISP_T6000_DCP_REG3_BASE;
        Regs[3].length = ASI_DISP_DCP_REG3_LENGTH;
    } else {
        Regs[0].base = ASI_DISP_DCP_REG0_BASE;
        Regs[0].length = ASI_DISP_DCP_REG0_LENGTH;
        Regs[1].base = ASI_DISP_DCP_REG1_BASE;
        Regs[1].length = ASI_DISP_DCP_REG1_LENGTH;
        Regs[2].base = ASI_DISP_DCP_REG2_BASE;
        Regs[2].length = ASI_DISP_DCP_REG2_LENGTH;
        Regs[3].base = ASI_DISP_DCP_REG3_BASE;
        Regs[3].length = ASI_DISP_DCP_REG3_LENGTH;
    }
    Regs[4].base = APPLE_DISPLAY_IOMFB_PMGR_DCP_BASE;
    Regs[4].length = APPLE_DISPLAY_IOMFB_PMGR_DCP_LENGTH;

    Platform->IomfbMappings = ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)APPLE_DISPLAY_IOMFB_MAPPING_CAPACITY *
            sizeof(APPLE_DISPLAY_IOMFB_MAPPING),
        APPLE_DISPLAY_RTKIT_POOL_TAG);
    if (Platform->IomfbMappings == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Platform->IomfbMappingCapacity = APPLE_DISPLAY_IOMFB_MAPPING_CAPACITY;
    Platform->IomfbMappingCount = 0;

    CoreStatus = asi_dcp_iomfb_client_init(
        &Platform->Iomfb, ASI_DCP_IOMFB_FW_V13_5, &AppleDisplayIomfbOps,
        Platform, Regs, 5u, 4u, APPLE_DISPLAY_IOMFB_BW_SCRATCH_OFFSET, true);
    if (CoreStatus == ASI_DCP_IOMFB_OK) {
        Platform->Iomfb.panel_16 =
            (Platform->SurfaceWidth == 3456u && Platform->SurfaceHeight == 2234u)
                ? 1u
                : 0u;
    }
    if (CoreStatus != ASI_DCP_IOMFB_OK) {
        ExFreePoolWithTag(Platform->IomfbMappings,
                          APPLE_DISPLAY_RTKIT_POOL_TAG);
        Platform->IomfbMappings = NULL;
        Platform->IomfbMappingCapacity = 0;
        return STATUS_INVALID_DEVICE_STATE;
    }

    /* Route the storm to the client, and give the outstanding A401 call a
     * generous silence budget while the storm plays out.  The silence budget
     * is a progress watchdog only; the wall-clock bound on the WHOLE chain
     * is the absolute deadline armed below, which every call -- outer or
     * nested -- tests on every wait iteration.  StartDevice runs this
     * synchronously on the PnP thread, so this deadline is precisely the
     * upper bound the feature can add to boot. */
    SavedQuiet = Platform->Dcpep.call_quiet_poll_limit;
    Platform->Dcpep.call_quiet_poll_limit = APPLE_DISPLAY_IOMFB_OPEN_QUIET_POLLS;
#if AGXW_ENABLE_IOMFB_CLIENT
    StartUs = AppleDisplayDcpepNowUs(Platform);
    Platform->Dcpep.call_deadline_us =
        StartUs + APPLE_DISPLAY_IOMFB_OPEN_DEADLINE_US;
#endif
    Platform->IomfbClientActive = TRUE;
    Platform->DcpepPumpSpin = TRUE;
    CoreStatus = asi_dcp_iomfb_client_open(&Platform->Iomfb);
    /* Settle and steady state go back to tick sleeps: the settle drain's
     * quiet detection counts empty polls and must keep tolerating
     * millisecond-scale gaps in DCP's late traffic. */
    Platform->DcpepPumpSpin = FALSE;
#if AGXW_ENABLE_IOMFB_CLIENT
    Platform->Dcpep.call_deadline_us = 0;
#endif
    Platform->Dcpep.call_quiet_poll_limit = SavedQuiet;
#if AGXW_ENABLE_IOMFB_CLIENT
    EndUs = AppleDisplayDcpepNowUs(Platform);
    Platform->IomfbOpenElapsedMs =
        EndUs > StartUs ? (uint32_t)((EndUs - StartUs) / 1000u) : 0u;
#endif

    if (CoreStatus != ASI_DCP_IOMFB_OK) {
        /*
         * Fail SAFE -- which here means fail INERT, not fail-clean.  A401
         * was sent, so DCP may already scan out of or later touch the
         * buffers the boot storm mapped (the default framebuffer above
         * all); unmapping them under live firmware is exactly the kind of
         * half-teardown that faults the coprocessor and takes the working
         * panel with it.  So: keep every mapping, keep servicing callbacks
         * through the client (it answers the memory callbacks correctly
         * even after a failed chain), and simply never publish
         * IomfbClientOpen -- the dcpep present path stays closed and the
         * iboot path carries the panel.  Resources are reclaimed in
         * Quiesce, after the firmware-stop barrier proves DCP can no longer
         * reference them.
         *
         * Two additions close the gaps the first hardware attempt exposed:
         *
         *   1. Settle: answer whatever DCP is still sending (bounded) so
         *      the firmware is not abandoned mid-transaction and its late
         *      words cannot poison the iboot boot that follows.
         *   2. IomfbBringUpFailed: every later optional dcpep call this boot
         *      would make is skipped.  If
         *      the failure was a deadline abandonment the runtime is
         *      already refusing calls on its own (channel_dirty): a late
         *      ACK of the abandoned packet must never complete a newer
         *      call with the wrong output.
         */
#if AGXW_ENABLE_IOMFB_CLIENT
        AppleDisplayIomfbSettleAfterFailedOpen(Platform);
        Platform->IomfbBringUpFailed = TRUE;
        return Platform->Dcpep.channel_dirty != 0
                   ? STATUS_IO_TIMEOUT
                   : STATUS_DEVICE_PROTOCOL_ERROR;
#else
        return STATUS_DEVICE_PROTOCOL_ERROR;
#endif
    }
    /* The client session now exists; D589 can be delivered to it.  Keep the
     * client active so ongoing callbacks (get_time, hotplug) still reach it. */
    Platform->IomfbClientOpen = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayIomfbSetNativeMode(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, BOOLEAN Fixed120Requested)
{
    APPLE_DISPLAY_IOMFB_MODE_CONTEXT *ModeContext;
    struct asi_dcp_iomfb_timing_mode Selected;
    uint64_t SavedDeadline;
    uint64_t StartUs;
    uint64_t EndUs;
    uint64_t ElapsedMs;
    uint32_t SavedQuiet;
    uint32_t FirmwareResult = 0u;
    BOOLEAN SavedSpin;
    int CoreStatus;
    NTSTATUS Status;

    if (Platform == NULL || !Platform->IomfbClientOpen)
        return STATUS_INVALID_DEVICE_STATE;
    ModeContext = AppleDisplayIomfbModeFor(Platform);
    if (ModeContext == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (!ModeContext->CatalogReceived) {
        ModeContext->A412CoreStatus =
            ASI_DISP_IOMFB_MODE_ERR_NOT_FOUND;
        ModeContext->A412Status = STATUS_GRAPHICS_MODE_NOT_PINNED;
        return STATUS_GRAPHICS_MODE_NOT_PINNED;
    }
    RtlZeroMemory(&Selected, sizeof(Selected));
    CoreStatus = asi_disp_iomfb_mode_select(
        &ModeContext->Catalog, Fixed120Requested != FALSE,
        Platform->SurfaceWidth, Platform->SurfaceHeight, &Selected);
    ModeContext->A412CoreStatus = CoreStatus;
    if (CoreStatus != ASI_DISP_IOMFB_MODE_OK) {
        ModeContext->A412Status = STATUS_GRAPHICS_MODE_NOT_PINNED;
        return ModeContext->A412Status;
    }

    ModeContext->Selected = TRUE;
    ModeContext->SelectedMode = Selected;
    Platform->SelectedTimingFps16_16 = Selected.precise_sync_rate;
    /* A412 is a modeset, not a retirement boundary.  Finish any A407/A408
     * command owner before entering it.  The caller's serialized runtime
     * lock prevents a cursor or primary transaction from entering until the
     * modeset returns. */
    Status = AppleDisplayTransactionDrainPendingCommand(Platform);
    if (!NT_SUCCESS(Status)) {
        ModeContext->A412Status = Status;
        return Status;
    }
    ModeContext->A412Attempted = TRUE;
    SavedQuiet = Platform->Dcpep.call_quiet_poll_limit;
    SavedDeadline = Platform->Dcpep.call_deadline_us;
    SavedSpin = Platform->DcpepPumpSpin;
    StartUs = AppleDisplayDcpepNowUs(Platform);
    Platform->Dcpep.call_quiet_poll_limit =
        APPLE_DISPLAY_IOMFB_OPEN_QUIET_POLLS;
    Platform->Dcpep.call_deadline_us =
        StartUs + ASI_DISP_IOMFB_MODESET_DEADLINE_US;
    /* StartDevice holds DcpRuntimeLock (APC_LEVEL), where the high-res timer
     * pump falls back to tick-quantized KeDelayExecutionThread sleeps. Spin at
     * 10 us like A401 bring-up so the ~65 A412 callbacks and PIODMA requests
     * complete well inside the wall-clock deadline. */
    Platform->DcpepPumpSpin = TRUE;
    CoreStatus = asi_dcp_iomfb_client_set_digital_out_mode(
        &Platform->Iomfb, Selected.color_mode_id, Selected.timing_mode_id,
        &FirmwareResult);
    EndUs = AppleDisplayDcpepNowUs(Platform);
    Platform->DcpepPumpSpin = SavedSpin;
    Platform->Dcpep.call_deadline_us = SavedDeadline;
    Platform->Dcpep.call_quiet_poll_limit = SavedQuiet;
    ModeContext->A412CoreStatus = CoreStatus;
    ModeContext->A412FirmwareResult = FirmwareResult;
    ElapsedMs = EndUs > StartUs ? (EndUs - StartUs) / 1000u : 0u;
    ModeContext->A412ElapsedMs =
        ElapsedMs > UINT32_MAX ? UINT32_MAX : (uint32_t)ElapsedMs;
    /* A well-formed reply can still reject the timing. */
    if (CoreStatus == ASI_DCP_IOMFB_OK && FirmwareResult == 0u) {
        ModeContext->A412Status = STATUS_SUCCESS;
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplay: IOMFB A412 timing=%lu color=%lu "
                   "fps16_16=%08lx timestamps=%u result=%08lx elapsed=%lu "
                   "ms\n",
                   Selected.timing_mode_id, Selected.color_mode_id,
                   Selected.precise_sync_rate,
                   Selected.use_swap_timestamps != 0u,
                   FirmwareResult, ModeContext->A412ElapsedMs);
        return STATUS_SUCCESS;
    }
    ModeContext->A412Status = Platform->Dcpep.channel_dirty != 0u
                                  ? STATUS_IO_TIMEOUT
                                  : STATUS_DEVICE_PROTOCOL_ERROR;
    return ModeContext->A412Status;
}

/*
 * MEASURED on J416s (T6020, 13.5 DCP): with the IOMFB client open, the iBoot
 * endpoint's SET_POWER(0) cuts the backlight but never answers, and every swap
 * after it times out, so the panel stays dark until the driver restarts.  The
 * power transition needs its dcpep callbacks answered, and A472 is the call
 * whose wait does that.
 */
static NTSTATUS AppleDisplayIomfbSetPower(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, BOOLEAN Power)
{
    uint32_t SavedQuiet = Platform->Dcpep.call_quiet_poll_limit;
    uint64_t SavedDeadline = Platform->Dcpep.call_deadline_us;
    BOOLEAN SavedSpin = Platform->DcpepPumpSpin;
    uint32_t FirmwareResult = 0u;
    int CoreStatus;

    Platform->Dcpep.call_quiet_poll_limit =
        APPLE_DISPLAY_IOMFB_OPEN_QUIET_POLLS;
    Platform->Dcpep.call_deadline_us =
        AppleDisplayDcpepNowUs(Platform) + ASI_DISP_IOMFB_MODESET_DEADLINE_US;
    Platform->DcpepPumpSpin = FALSE;
    CoreStatus = asi_dcp_iomfb_client_set_power_state(
        &Platform->Iomfb, Power != FALSE, &FirmwareResult);
    Platform->DcpepPumpSpin = SavedSpin;
    Platform->Dcpep.call_deadline_us = SavedDeadline;
    Platform->Dcpep.call_quiet_poll_limit = SavedQuiet;
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: IOMFB A472 power=%u core=%d result=%08lx\n",
               Power ? 1u : 0u, CoreStatus, FirmwareResult);
    /* MEASURED on J416s: 0 for both off and on. Anything else is a refusal,
     * and the caller must not record the panel as off. */
    if (CoreStatus == ASI_DCP_IOMFB_OK && FirmwareResult == 0u)
        return STATUS_SUCCESS;
    return Platform->Dcpep.channel_dirty != 0u ? STATUS_IO_TIMEOUT
                                               : STATUS_DEVICE_PROTOCOL_ERROR;
}

static NTSTATUS AppleDisplayIomfbClientTeardown(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    uint32_t Index;

    if (Platform == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Platform->IomfbMappings != NULL) {
        /* The generic client reset has void release callbacks. Walk the
         * platform slots first so a failed DART invalidation retains its IOVA,
         * physical pages and retry cookie instead of being cleared behind a
         * stale translation. Firmware is already stopped at this point. */
        for (Index = 0u; Index < Platform->IomfbMappingCapacity; Index++) {
            if (Platform->IomfbMappings[Index].Used) {
                AppleDisplayIomfbOpsReleaseMapping(
                    Platform, &Platform->IomfbMappings[Index]);
            }
        }
        if (Platform->IomfbMappingCount != 0u)
            return STATUS_DEVICE_BUSY;
        asi_dcp_iomfb_client_reset(&Platform->Iomfb);
        ExFreePoolWithTag(Platform->IomfbMappings,
                          APPLE_DISPLAY_RTKIT_POOL_TAG);
        Platform->IomfbMappings = NULL;
    }
    Platform->IomfbMappingCapacity = 0;
    Platform->IomfbMappingCount = 0;
    Platform->IomfbClientActive = FALSE;
    Platform->IomfbClientOpen = FALSE;
#if AGXW_ENABLE_IOMFB_CLIENT
    Platform->IomfbBringUpFailed = FALSE;
#endif
    return STATUS_SUCCESS;
}

static struct apple_display_direct_v3_diagnostics_v1
    AppleDisplayDirectV3Diagnostics = {0};

static volatile LONG AppleDisplayFirstOverlapClaimed;
static volatile LONG AppleDisplayFirstTokenOverwriteClaimed;

static uint64_t AppleDisplayDirectV3Increment64(uint64_t *Counter)
{
    volatile LONG64 *Target = (volatile LONG64 *)Counter;
    LONG64 Current;

    for (;;) {
        Current = InterlockedCompareExchange64(Target, 0, 0);
        if (Current == INT64_MAX)
            return (uint64_t)Current;
        if (InterlockedCompareExchange64(Target, Current + 1, Current) ==
            Current) {
            return (uint64_t)(Current + 1);
        }
    }
}

static uint32_t AppleDisplayDirectV3Read32(uint32_t *Value)
{
    return (uint32_t)InterlockedCompareExchange(
        (volatile LONG *)Value, 0, 0);
}

static uint64_t AppleDisplayDirectV3Read64(uint64_t *Value)
{
    return (uint64_t)InterlockedCompareExchange64(
        (volatile LONG64 *)Value, 0, 0);
}

VOID AppleDisplayDirectV3Snapshot(
    struct apple_display_direct_v3_diagnostics_v1 *Snapshot)
{
    uint32_t valid;

    if (Snapshot == NULL)
        return;

    RtlZeroMemory(Snapshot, sizeof(*Snapshot));
    Snapshot->signature = APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_SIGNATURE;
    Snapshot->version = APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_VERSION;
    Snapshot->size = (uint32_t)sizeof(*Snapshot);

#define APPLE_DISPLAY_DV3_SNAPSHOT64(Field)                         \
    Snapshot->Field = AppleDisplayDirectV3Read64(                   \
        &AppleDisplayDirectV3Diagnostics.Field)
#define APPLE_DISPLAY_DV3_SNAPSHOT32(Field)                         \
    Snapshot->Field = AppleDisplayDirectV3Read32(                   \
        &AppleDisplayDirectV3Diagnostics.Field)

    APPLE_DISPLAY_DV3_SNAPSHOT64(transaction_serial);
    APPLE_DISPLAY_DV3_SNAPSHOT64(transaction_probe_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(transaction_brightness_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(transaction_cursor_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(transaction_legacy_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(transaction_visibility_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(transaction_v3_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(independent_top_level_overlap_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(submission_context_overwrite_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(token_pair_overwrite_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(raw_d589_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(tracker_match_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(tracker_miss_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(token_map_hit_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(token_map_miss_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(event_enqueue_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(event_drop_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(event_drop_no_callback_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(event_drop_queue_full_count);
    APPLE_DISPLAY_DV3_SNAPSHOT32(transaction_last_origin);
    APPLE_DISPLAY_DV3_SNAPSHOT32(outstanding_depth_before_push);
    APPLE_DISPLAY_DV3_SNAPSHOT32(outstanding_depth_max);
    APPLE_DISPLAY_DV3_SNAPSHOT32(raw_d589_last_wire_id);
    APPLE_DISPLAY_DV3_SNAPSHOT32(token_map_last_input_id);
    APPLE_DISPLAY_DV3_SNAPSHOT32(current_token);
    APPLE_DISPLAY_DV3_SNAPSHOT32(current_dcp_id);
    APPLE_DISPLAY_DV3_SNAPSHOT32(event_last_drop_reason);
    APPLE_DISPLAY_DV3_SNAPSHOT64(a407_push_success_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(a407_push_failure_count);
    Snapshot->a407_last_core_status = (int32_t)
        AppleDisplayDirectV3Read32(
            (uint32_t *)&AppleDisplayDirectV3Diagnostics
                .a407_last_core_status);
    APPLE_DISPLAY_DV3_SNAPSHOT64(raw_d589_m1n1_length_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(raw_d589_asahi_length_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(raw_d589_other_prefix_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(raw_d589_short_parse_failure_count);
    APPLE_DISPLAY_DV3_SNAPSHOT32(raw_d589_last_input_length);
    APPLE_DISPLAY_DV3_SNAPSHOT64(tracker_notify_attempt_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(tracker_notify_delivery_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(tracker_notify_drop_null_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(token_pair_overwrite_cmd_busy_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(token_pair_overwrite_swap_pending_count);
    APPLE_DISPLAY_DV3_SNAPSHOT32(current_origin);
    APPLE_DISPLAY_DV3_SNAPSHOT32(token_map_last_origin);
    APPLE_DISPLAY_DV3_SNAPSHOT64(a407_done_success_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(a407_done_failure_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(a408_push_success_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(a408_push_failure_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(a408_reply_accepted_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(a408_reply_rejected_count);
    APPLE_DISPLAY_DV3_SNAPSHOT64(a408_reply_malformed_count);
    APPLE_DISPLAY_DV3_SNAPSHOT32(a407_done_last_dcp_id);
    Snapshot->a408_push_last_status = (int32_t)
        AppleDisplayDirectV3Read32(
            (uint32_t *)&AppleDisplayDirectV3Diagnostics
                .a408_push_last_status);

    valid = AppleDisplayDirectV3Read32(
        &AppleDisplayDirectV3Diagnostics.first_overlap_valid);
    if (valid != 0u) {
        APPLE_DISPLAY_DV3_SNAPSHOT64(first_overlap_prior_serial);
        APPLE_DISPLAY_DV3_SNAPSHOT64(first_overlap_new_serial);
        APPLE_DISPLAY_DV3_SNAPSHOT32(first_overlap_prior_origin);
        APPLE_DISPLAY_DV3_SNAPSHOT32(first_overlap_new_origin);
        APPLE_DISPLAY_DV3_SNAPSHOT32(first_overlap_depth_before_push);
        APPLE_DISPLAY_DV3_SNAPSHOT32(first_overlap_prior_token);
        APPLE_DISPLAY_DV3_SNAPSHOT32(first_overlap_prior_dcp_id);
        Snapshot->first_overlap_valid = 1u;
    }
    valid = AppleDisplayDirectV3Read32(
        &AppleDisplayDirectV3Diagnostics.first_overlap_push_result_valid);
    if (Snapshot->first_overlap_valid != 0u && valid != 0u) {
        Snapshot->first_overlap_push_status = (int32_t)
            AppleDisplayDirectV3Read32(
                (uint32_t *)&AppleDisplayDirectV3Diagnostics
                    .first_overlap_push_status);
        Snapshot->first_overlap_push_result_valid = 1u;
    }

    valid = AppleDisplayDirectV3Read32(
        &AppleDisplayDirectV3Diagnostics.first_token_overwrite_valid);
    if (valid != 0u) {
        APPLE_DISPLAY_DV3_SNAPSHOT64(first_token_overwrite_prior_serial);
        APPLE_DISPLAY_DV3_SNAPSHOT64(first_token_overwrite_new_serial);
        APPLE_DISPLAY_DV3_SNAPSHOT32(first_token_overwrite_prior_origin);
        APPLE_DISPLAY_DV3_SNAPSHOT32(first_token_overwrite_new_origin);
        APPLE_DISPLAY_DV3_SNAPSHOT32(
            first_token_overwrite_depth_before_push);
        APPLE_DISPLAY_DV3_SNAPSHOT32(first_token_overwrite_prior_token);
        APPLE_DISPLAY_DV3_SNAPSHOT32(first_token_overwrite_prior_dcp_id);
        APPLE_DISPLAY_DV3_SNAPSHOT32(first_token_overwrite_prior_outcome);
        Snapshot->first_token_overwrite_valid = 1u;
    }
    valid = AppleDisplayDirectV3Read32(
        &AppleDisplayDirectV3Diagnostics
             .first_token_overwrite_push_result_valid);
    if (Snapshot->first_token_overwrite_valid != 0u && valid != 0u) {
        Snapshot->first_token_overwrite_push_status = (int32_t)
            AppleDisplayDirectV3Read32(
                (uint32_t *)&AppleDisplayDirectV3Diagnostics
                    .first_token_overwrite_push_status);
        Snapshot->first_token_overwrite_push_result_valid = 1u;
    }

    valid = AppleDisplayDirectV3Read32(
        &AppleDisplayDirectV3Diagnostics.a408_reply_last_ret_valid);
    if (valid != 0u) {
        uint32_t ret = AppleDisplayDirectV3Read32(
            &AppleDisplayDirectV3Diagnostics.a408_reply_last_ret);

        if (AppleDisplayDirectV3Read32(
                &AppleDisplayDirectV3Diagnostics
                     .a408_reply_last_ret_valid) != 0u) {
            Snapshot->a408_reply_last_ret = ret;
            Snapshot->a408_reply_last_ret_valid = 1u;
        }
    }

#undef APPLE_DISPLAY_DV3_SNAPSHOT32
#undef APPLE_DISPLAY_DV3_SNAPSHOT64
}

static VOID AppleDisplayDirectV3Write32(uint32_t *Value, uint32_t NewValue)
{
    (VOID)InterlockedExchange((volatile LONG *)Value, (LONG)NewValue);
}

static VOID AppleDisplayDirectV3WriteI32(int32_t *Value, int32_t NewValue)
{
    (VOID)InterlockedExchange((volatile LONG *)Value, (LONG)NewValue);
}

static VOID AppleDisplayDirectV3Write64(uint64_t *Value, uint64_t NewValue)
{
    (VOID)InterlockedExchange64(
        (volatile LONG64 *)Value, (LONG64)NewValue);
}

static VOID AppleDisplayDirectV3UpdateMax32(
    uint32_t *Maximum, uint32_t Candidate)
{
    volatile LONG *Target = (volatile LONG *)Maximum;
    LONG Current;

    for (;;) {
        Current = InterlockedCompareExchange(Target, 0, 0);
        if (Candidate <= (uint32_t)Current ||
            InterlockedCompareExchange(
                Target, (LONG)Candidate, Current) == Current) {
            return;
        }
    }
}

VOID AppleDisplayDirectV3RecordPresentEventEnqueue(VOID)
{
    (VOID)AppleDisplayDirectV3Increment64(
        &AppleDisplayDirectV3Diagnostics.event_enqueue_count);
}

VOID AppleDisplayDirectV3RecordPresentEventDrop(
    enum apple_display_present_event_drop_reason Reason)
{
    (VOID)AppleDisplayDirectV3Increment64(
        &AppleDisplayDirectV3Diagnostics.event_drop_count);
    if (Reason == APPLE_DISPLAY_PRESENT_EVENT_DROP_NO_CALLBACK) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.event_drop_no_callback_count);
    } else if (Reason == APPLE_DISPLAY_PRESENT_EVENT_DROP_QUEUE_FULL) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.event_drop_queue_full_count);
    }
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.event_last_drop_reason,
        (uint32_t)Reason);
}

/*
 * The present-completion path. DCP raises these callbacks on endpoint 0x37
 * while the AP's own call is still outstanding, so this runs on the thread
 * inside asi_dcp_dcpep_runtime_call -- reentrancy the GPU interface contract
 * names explicitly.
 *
 * Returning non-zero declines a callback; the runtime acknowledges it anyway
 * with a zeroed reply so DCP is never left waiting on this driver.
 *
 * Routing: D589 (complete) and D592 (abort) are the swap tracker's, handled
 * here first.  Everything else, when the IOMFB client is active, is the
 * client's (the boot storm and its steady-state callbacks).  In the default
 * IBOOT mode the client is never active and only the two swap callbacks are
 * recognised, exactly as before this feature existed.
 */
static int AppleDisplayDcpepCallback(void *Opaque, const char Tag[4],
                                     const uint8_t *Input,
                                     uint32_t InputLength, uint8_t *Output,
                                     uint32_t OutputLength)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    struct asi_dcpep_swap_complete Complete;
    struct asi_disp_swap_event Event;
    uint32_t SwapId;
    int SwapStatus;

    if (Platform == NULL || Tag == NULL || Input == NULL) {
        return -1;
    }
    if (RtlCompareMemory(Tag, ASI_DCPEP_CB_SWAP_COMPLETE_TAG, 4) == 4) {
        AppleDisplayAccountSwapWait(
            &AppleDisplaySwapD589Ticks, &AppleDisplaySwapD589Count,
            &AppleDisplaySwapD589Max, &AppleDisplaySwapD589WaitQpc);
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.raw_d589_count);
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics.raw_d589_last_input_length,
            InputLength);
        if (InputLength ==
            ASI_DCPEP_SWAP_COMPLETE_M1N1_V13_5_INPUT_SIZE) {
            (VOID)AppleDisplayDirectV3Increment64(
                &AppleDisplayDirectV3Diagnostics
                     .raw_d589_m1n1_length_count);
        } else if (InputLength ==
                   ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE) {
            (VOID)AppleDisplayDirectV3Increment64(
                &AppleDisplayDirectV3Diagnostics
                     .raw_d589_asahi_length_count);
        } else if (InputLength >=
                   ASI_DCPEP_SWAP_COMPLETE_COMMON_PREFIX_SIZE) {
            (VOID)AppleDisplayDirectV3Increment64(
                &AppleDisplayDirectV3Diagnostics
                     .raw_d589_other_prefix_count);
        } else {
            (VOID)AppleDisplayDirectV3Increment64(
                &AppleDisplayDirectV3Diagnostics
                     .raw_d589_short_parse_failure_count);
        }
        if (asi_dcpep_swap_complete_parse(Input, InputLength, &Complete) !=
            ASI_DCPEP_OK) {
            return -1;
        }
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics.raw_d589_last_wire_id,
            Complete.swap_id);
        /* Record what the wire actually carried before acting on it: this is
         * the evidence that settles the layout conflict. */
        Platform->SwapCompleteInputSize = Complete.input_size;
        Platform->SwapCompleteLayout = Complete.layout;
        SwapStatus = asi_disp_swap_completed_event(
            &Platform->Swap, Complete.swap_id, AppleDisplayNowNs(), &Event);
        if (SwapStatus == ASI_DISP_SWAP_OK) {
            (VOID)AppleDisplayDirectV3Increment64(
                &AppleDisplayDirectV3Diagnostics.tracker_match_count);
        } else {
            (VOID)AppleDisplayDirectV3Increment64(
                &AppleDisplayDirectV3Diagnostics.tracker_miss_count);
            RtlZeroMemory(&Event, sizeof(Event));
            Event.swap_id = Complete.swap_id;
            Event.outcome = ASI_DISP_SWAP_OUTCOME_COMPLETED;
            (VOID)AppleDisplayRtkitPlatformNotifyMappedSwap(
                Platform, &Event);
            AppleDisplayTransactionCloseAdmissions(
                Platform, ASI_DISP_SWAP_ABANDON_DEADLINE,
                APPLE_DISPLAY_CLOSE_SITE_D589_MISS);
        }
        if (SwapStatus == ASI_DISP_SWAP_OK) {
            (VOID)AppleDisplayDirectV3Increment64(
                &AppleDisplayDirectV3Diagnostics
                     .tracker_notify_attempt_count);
            if (AppleDisplayRtkitPlatformNotifyMappedSwap(
                    Platform, &Event)) {
                (VOID)AppleDisplayDirectV3Increment64(
                    &AppleDisplayDirectV3Diagnostics
                         .tracker_notify_delivery_count);
            } else {
                (VOID)AppleDisplayDirectV3Increment64(
                    &AppleDisplayDirectV3Diagnostics
                         .tracker_notify_drop_null_count);
            }
        }
        return 0;
    }
    if (RtlCompareMemory(Tag, ASI_DCPEP_CB_SWAP_ABORT_TAG, 4) == 4) {
        if (asi_dcpep_swap_abort_parse(Input, InputLength, &SwapId) !=
            ASI_DCPEP_OK) {
            return -1;
        }
        SwapStatus = asi_disp_swap_abandoned_event(
            &Platform->Swap, SwapId, ASI_DISP_SWAP_ABANDON_ABORTED, &Event);
        if (SwapStatus == ASI_DISP_SWAP_OK) {
            AppleDisplayRtkitPlatformNotifyMappedSwap(Platform, &Event);
            /* A late abort can invalidate Platform->CurrentSurface after its
             * A408 was accepted. Until a full descriptor rollback model is
             * present, fail closed instead of composing later state onto a
             * surface firmware rejected. */
            AppleDisplayTransactionCloseAdmissions(
                Platform, ASI_DISP_SWAP_ABANDON_ABORTED,
                APPLE_DISPLAY_CLOSE_SITE_D592_ABORT);
        } else if (SwapStatus == ASI_DISP_SWAP_ERR_NOT_FOUND) {
            RtlZeroMemory(&Event, sizeof(Event));
            Event.swap_id = SwapId;
            Event.outcome = ASI_DISP_SWAP_OUTCOME_ABANDONED;
            Event.reason = ASI_DISP_SWAP_ABANDON_ABORTED;
            (VOID)AppleDisplayRtkitPlatformNotifyMappedSwap(
                Platform, &Event);
            AppleDisplayTransactionCloseAdmissions(
                Platform, ASI_DISP_SWAP_ABANDON_ABORTED,
                APPLE_DISPLAY_CLOSE_SITE_D592_ABORT_MISS);
        }
        return 0;
    }
    /*
     * Everything else belongs to the IOMFB client when it is active: the
     * boot storm and its steady-state callbacks.  The client returns
     * ASI_DCP_IOMFB_OK when it handled the callback (write its reply into
     * the pre-zeroed Output), and ASI_DCP_IOMFB_UNHANDLED for a tag it does
     * not model -- which we decline, so the runtime still acks with zeros.
     */
    if (Platform->IomfbClientActive) {
        struct asi_dcp_iomfb_property_result PropertyResult;
        APPLE_DISPLAY_IOMFB_MODE_CONTEXT *ModeContext;
        int CallbackStatus;

        /* D593 enable_backlight_message_ap_gated: DCP's brightness state
         * desynchronizes across power changes; Asahi answers by marking
         * brightness dirty so the next swap re-carries it
         * (iomfb_template.c:497-510).  A408 is this driver's brightness
         * transport, so the same mark makes the next present republish the
         * cached DAC.  The client still counts and void-acks the callback. */
        if (RtlCompareMemory(Tag, "D593", 4) == 4) {
            Platform->BrightnessUpdatePending = TRUE;
            (VOID)asi_disp_transaction_note_aux(
                &AppleDisplayTransactions,
                APPLE_DISPLAY_TRANSACTION_ORIGIN_BRIGHTNESS);
        }
        RtlZeroMemory(&PropertyResult, sizeof(PropertyResult));
        CallbackStatus = asi_dcp_iomfb_client_callback_result(
            &Platform->Iomfb, Tag, Input, InputLength, Output, OutputLength,
            &PropertyResult);
        if (PropertyResult.has_timing_catalog != 0u) {
            ModeContext = AppleDisplayIomfbModeFor(Platform);
            if (ModeContext != NULL) {
                ModeContext->CatalogCallbacks++;
                ModeContext->CatalogStatus = PropertyResult.timing_status;
                if (PropertyResult.timing_status == ASI_DCP_IOMFB_OK) {
                    ModeContext->Catalog = PropertyResult.timing_catalog;
                    ModeContext->CatalogReceived = TRUE;
                }
            }
        }
        return CallbackStatus == ASI_DCP_IOMFB_OK ? 0 : -1;
    }
    UNREFERENCED_PARAMETER(Output);
    UNREFERENCED_PARAMETER(OutputLength);
    return -1;
}

static const struct asi_dcp_dcpep_runtime_ops AppleDisplayDcpepOps = {
    AppleDisplayDcpepPump,
    AppleDisplayDcpepOtherApplication,
    AppleDisplayDcpepCallback,
    AppleDisplayDcpepNowUs,
};

static NTSTATUS AppleDisplayDcpepRuntimeStatus(int CoreStatus)
{
    switch (CoreStatus) {
    case ASI_DCP_DCPEP_RUNTIME_OK:
        return STATUS_SUCCESS;
    case ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT:
        return STATUS_IO_TIMEOUT;
    case ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT:
        return STATUS_IO_DEVICE_ERROR;
    case ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL:
    case ASI_DCP_DCPEP_RUNTIME_ERR_RANGE:
    case ASI_DCP_DCPEP_RUNTIME_ERR_FIRMWARE:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    case ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT:
    case ASI_DCP_DCPEP_RUNTIME_ERR_STATE:
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

/* Where a present's 39 ms actually goes.
 *
 * PresentScanout measures 39.37 ms mean over 105 presents, max 75.38 ms, which
 * alone caps the desktop at 25 fps -- and because the cursor has no hardware
 * plane (SetPointerShape returns STATUS_NOT_SUPPORTED) every cursor move needs
 * a full present too, so this is the cursor lag as well.
 *
 * A present is two synchronous DCPEP round trips, swap_start then the A408
 * swap_submit, and ~20 ms each is implausible for a mailbox RPC: macOS drives
 * 120 Hz through this same coprocessor. Either DCP really is that slow to
 * answer, or our wait is adding the time. Those have completely different
 * fixes, and guessing between them has already cost several boots tonight.
 *
 * File scope rather than platform fields: APPLE_DISPLAY_RTKIT_PLATFORM is
 * embedded in AGXW_ADAPTER ahead of every crash-decoder anchor, so growing it
 * moves all of them. One DCP complex, one set of counters. */
volatile LONG64 AppleDisplaySwapStartFailures;
volatile LONG AppleDisplaySwapStartFailReason;
volatile LONG64 AppleDisplaySwapStartTicks;
volatile LONG64 AppleDisplaySwapStartCount;
volatile LONG64 AppleDisplaySwapStartMax;
volatile LONG AppleDisplayCloseAdmissionsSite;
volatile LONG AppleDisplayCloseAdmissionsCount;
static uint32_t AppleDisplayWaitTargetToken;
static BOOLEAN AppleDisplayWaitTargetDone;
static NTSTATUS AppleDisplayWaitTargetStatus;
volatile LONG64 AppleDisplaySwapSubmitTicks;
volatile LONG64 AppleDisplaySwapSubmitCount;
volatile LONG64 AppleDisplaySwapSubmitMax;
volatile LONG64 AppleDisplayPresentLockTicks;
volatile LONG64 AppleDisplayPresentLockCount;
volatile LONG64 AppleDisplayPresentLockMax;
volatile LONG64 AppleDisplayPresentDrainTicks;
volatile LONG64 AppleDisplayPresentDrainCount;
volatile LONG64 AppleDisplayPresentDrainMax;

/* One present is three serialised DCP round trips -- A407 swap_start, A408
 * swap_submit, D589 swap_complete -- and each of them is a full
 * interrupt -> DPC -> DelayedWorkQueue thread wake before the reply is even
 * looked at.  These measure the three gaps separately from the wake that
 * discovers them, so a transport that is genuinely slow can be told apart
 * from one that is merely woken late.
 *
 * Single-slot arms are exact: the command channel refuses a second top-level
 * push while one is outstanding, so at most one of each is ever live. */
volatile LONG64 AppleDisplaySwapA407PushQpc;
volatile LONG64 AppleDisplaySwapA407AckTicks;
volatile LONG64 AppleDisplaySwapA407AckCount;
volatile LONG64 AppleDisplaySwapA407AckMax;
volatile LONG64 AppleDisplaySwapA408PushQpc;
volatile LONG64 AppleDisplaySwapA408AckTicks;
volatile LONG64 AppleDisplaySwapA408AckCount;
volatile LONG64 AppleDisplaySwapA408AckMax;
volatile LONG64 AppleDisplaySwapD589WaitQpc;
volatile LONG64 AppleDisplaySwapD589Ticks;
volatile LONG64 AppleDisplaySwapD589Count;
volatile LONG64 AppleDisplaySwapD589Max;
volatile LONG64 AppleDisplayRingWorkQueuedQpc;
volatile LONG64 AppleDisplayRingWorkerWakeTicks;
volatile LONG64 AppleDisplayRingWorkerWakeCount;
volatile LONG64 AppleDisplayRingWorkerWakeMax;
volatile LONG64 AppleDisplayRingWorkerWakeSource[
    APPLE_DISPLAY_RING_WAKE_SOURCE_COUNT];

VOID AppleDisplayArmSwapWait(volatile LONG64 *Armed)
{
    if (Armed == NULL)
        return;
    (VOID)InterlockedExchange64(
        Armed, KeQueryPerformanceCounter(NULL).QuadPart);
}

VOID AppleDisplayAccountSwapWait(
    volatile LONG64 *Ticks, volatile LONG64 *Count, volatile LONG64 *Max,
    volatile LONG64 *Armed)
{
    LONG64 start;

    if (Armed == NULL)
        return;
    start = InterlockedExchange64(Armed, 0);
    if (start <= 0)
        return;
    AppleDisplayAccountSwapPhase(Ticks, Count, Max, start);
}

VOID AppleDisplayAccountSwapPhase(
    volatile LONG64 *Ticks, volatile LONG64 *Count, volatile LONG64 *Max,
    LONG64 Start)
{
    LONG64 elapsed = KeQueryPerformanceCounter(NULL).QuadPart - Start;

    if (elapsed < 0)
        return;
    (VOID)InterlockedExchangeAdd64(Ticks, elapsed);
    (VOID)InterlockedIncrement64(Count);
    for (;;) {
        LONG64 seen = InterlockedCompareExchange64(Max, 0, 0);

        if (elapsed <= seen ||
            InterlockedCompareExchange64(Max, elapsed, seen) == seen)
            break;
    }
}

static BOOLEAN AppleDisplayRtkitPlatformSwapCompleted(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t SwapId);
static VOID AppleDisplayRtkitPlatformAcceptSurface(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint64_t SurfaceToken,
    uint64_t DeviceAddress, uint32_t Stride, uint32_t Width,
    uint32_t Height);
static VOID AppleDisplayRtkitPlatformNotifySwap(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct asi_disp_swap_event *Event);

/* A407's payload is built straight into the serialized channel.
 *
 * A push cannot borrow a caller buffer: the caller returns before the packet is
 * acknowledged, so anything on its stack is gone. Building in place is the same
 * shape AppleDisplayRtkitPlatformBuildSwapSubmit already uses for A408. */
static int AppleDisplayRtkitPlatformBuildSwapStart(
    void *opaque, uint8_t *input, uint32_t input_length)
{
    UNREFERENCED_PARAMETER(opaque);
    if (input == NULL ||
        input_length != ASI_DCPEP_SWAP_START_V13_5_INPUT_SIZE)
        return -1;
    return asi_dcpep_swap_start_v13_5_pack(0, input) == ASI_DCPEP_OK ? 0 : -1;
}

static int AppleDisplayRtkitPlatformBuildSwapSubmit(
    void *opaque, uint8_t *input, uint32_t input_length);
static int AppleDisplayRtkitPlatformBuildSwapStart(
    void *opaque, uint8_t *input, uint32_t input_length);
static void AppleDisplaySwapSubmitDone(void *cookie, int status,
                                       const uint8_t *output,
                                       uint32_t output_len);
static void AppleDisplaySwapStartDone(void *cookie, int status,
                                      const uint8_t *output,
                                      uint32_t output_len);

/* Swap identity and command ownership are separate lifetimes.
 *
 * The mutable request below is single-owner from A407 through A408 ACK. DCP's
 * swap id then remains mapped to the host token until D589, D592, explicit
 * rejection or physical quiesce. Asahi uses the firmware id directly; Windows
 * needs this fixed table because PresentScanout must return before A407 has
 * produced that id. All access is serialized by the display DcpRuntimeLock. */
static volatile LONG AppleDisplaySwapTokenNext;

/* A408 swap_submit is PUSHED, and every consumer of its reply moved here.
 *
 * That last clause is the whole lesson of 0.1.761, which pushed A408 and left
 * the reply parse at the call site. A blocking call has filled the response
 * buffer by the time it returns; a push has not, because the ACK is what fills
 * it. Parsing it immediately read an empty buffer, the swap was never accepted,
 * and every frame stopped.
 *
 * So the verdict is decided here instead: the response parse, the uncertain and
 * abandoned paths, and the AcceptSurface that follows a good submit. That is
 * exactly Asahi's shape -- dcp_swap_submit takes a callback and the callback
 * decides, rather than the submitter waiting to find out.
 *
 * The implementation has one context because A407 through A408 ACK is one
 * command-channel lifetime. Multiple D589 lifetimes can remain in the token
 * table after that context is released. File scope keeps the platform embedded
 * in AGXW_ADAPTER from moving any crash-decoder anchor. */
struct AppleDisplaySwapSubmitContext {
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform;
    uint64_t SurfaceToken;
    uint64_t DeviceAddress;
    uint64_t DiagnosticSerial;
    uint64_t AuxGeneration;
    uint64_t CursorGeneration;
    uint32_t SwapId;
    uint32_t HostToken;
    uint32_t Stride;
    uint32_t Width;
    uint32_t Height;
    uint32_t Origin;
    uint32_t BrightnessDac;
    /* Carried across the A407 completion so it can build and push A408
     * without the caller, which has already returned. */
    uint32_t EffectiveRefreshHz;
    uint8_t A407Response[ASI_DCPEP_SWAP_START_V13_5_OUTPUT_SIZE];
    uint8_t A408Response[ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE];
    struct asi_dcpep_swap_submit_v13_5 Config;
};

static struct AppleDisplaySwapSubmitContext AppleDisplaySwapSubmitCtx;

static VOID AppleDisplayRtkitPlatformAcceptCursor(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct AppleDisplaySwapSubmitContext *Context);
static VOID AppleDisplayRtkitPlatformRejectCursor(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct AppleDisplaySwapSubmitContext *Context);

#define APPLE_DISPLAY_TRANSACTION_WAIT_US (2000u * 1000u)
#define APPLE_DISPLAY_BOOT_TRANSACTION_WAIT_US (2000u * 1000u)

static uint32_t AppleDisplayNextHostToken(VOID)
{
    uint32_t Token;

    do {
        Token = (uint32_t)InterlockedIncrement(&AppleDisplaySwapTokenNext);
    } while (Token == 0u);
    return Token;
}

static VOID AppleDisplayTransactionCommandDone(
    uint32_t HostToken, NTSTATUS Status)
{
    AppleDisplayCommandDoneStatus = Status;
    KeMemoryBarrier();
    AppleDisplayCommandDoneToken = HostToken;
    if (AppleDisplayWaitTargetToken != 0u &&
        HostToken == AppleDisplayWaitTargetToken) {
        AppleDisplayWaitTargetStatus = Status;
        KeMemoryBarrier();
        AppleDisplayWaitTargetDone = TRUE;
    }
}

static VOID AppleDisplayTransactionClearActiveContext(VOID)
{
    RtlZeroMemory(&AppleDisplaySwapSubmitCtx,
                  sizeof(AppleDisplaySwapSubmitCtx));
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.current_origin, 0u);
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.current_token, 0u);
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.current_dcp_id, 0u);
}

static VOID AppleDisplayRtkitPlatformNotifyOwner(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct asi_disp_transaction_token_owner *Owner,
    const struct asi_disp_swap_event *Event)
{
    struct asi_disp_swap_event Translated;

    if (Platform == NULL || Owner == NULL || Event == NULL)
        return;
    if (Owner->origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_PROBE) {
        AppleDisplayProbeTerminalOutcome = Event->outcome;
        KeMemoryBarrier();
        AppleDisplayProbeTerminalToken = Owner->host_token;
    }
    if (Owner->report_completion == 0u)
        return;
    Translated = *Event;
    Translated.swap_id = Owner->host_token;
    AppleDisplayRtkitPlatformNotifySwap(Platform, &Translated);
}

static VOID AppleDisplayTransactionAbandonOwner(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct asi_disp_transaction_token_owner *Owner,
    enum asi_disp_swap_abandon_reason Reason)
{
    struct asi_disp_swap_event Event;

    if (Owner == NULL)
        return;
    RtlZeroMemory(&Event, sizeof(Event));
    Event.swap_id = Owner->host_token;
    Event.outcome = ASI_DISP_SWAP_OUTCOME_ABANDONED;
    Event.reason = Reason;
    AppleDisplayRtkitPlatformNotifyOwner(Platform, Owner, &Event);
}

static VOID AppleDisplayTransactionAbortUnbound(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    enum asi_disp_swap_abandon_reason Reason)
{
    struct asi_disp_transaction_token_owner Owner;

    while (asi_disp_transaction_token_take_unbound(
               &AppleDisplayTransactions, &Owner) ==
           ASI_DISP_TRANSACTION_OK) {
        AppleDisplayTransactionCommandDone(
            Owner.host_token, STATUS_DEVICE_PROTOCOL_ERROR);
        AppleDisplayTransactionAbandonOwner(Platform, &Owner, Reason);
    }
}

static VOID AppleDisplayTransactionCloseAdmissions(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    enum asi_disp_swap_abandon_reason Reason, ULONG Site)
{
    (VOID)InterlockedExchange(&AppleDisplayCloseAdmissionsSite, (LONG)Site);
    (VOID)InterlockedIncrement(&AppleDisplayCloseAdmissionsCount);
    asi_disp_swap_close_presents(&Platform->Swap);
    asi_disp_transaction_close(&AppleDisplayTransactions);
    AppleDisplayTransactionAbortUnbound(Platform, Reason);
}

static NTSTATUS AppleDisplayTransactionFailPendingCommand(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, int CoreStatus)
{
    NTSTATUS Status;

    Status = AppleDisplayDcpepRuntimeStatus(CoreStatus);
    /* fail_pending invokes the A407/A408 completion synchronously. Close the
     * epoch first so a physical-completion-wins callback cannot advance the
     * FIFO onto the command channel being failed. */
    AppleDisplayTransactionCloseAdmissions(
        Platform, ASI_DISP_SWAP_ABANDON_DEADLINE,
        APPLE_DISPLAY_CLOSE_SITE_FAIL_PENDING);
    if (asi_dcp_dcpep_runtime_outstanding(&Platform->Dcpep) != 0u &&
        asi_dcp_dcpep_runtime_fail_pending(
            &Platform->Dcpep, CoreStatus) !=
            ASI_DCP_DCPEP_RUNTIME_OK) {
        uint32_t HostToken = AppleDisplaySwapSubmitCtx.HostToken;

        if (AppleDisplaySwapSubmitCtx.SwapId != 0u) {
            (VOID)asi_disp_swap_uncertain(
                &Platform->Swap, AppleDisplaySwapSubmitCtx.SwapId,
                ASI_DISP_SWAP_ABANDON_DEADLINE);
        }
        if (HostToken != 0u)
            AppleDisplayTransactionCommandDone(HostToken, Status);
    }
    /* A live timeout or receive-path error poisons CTX=CMD even when an exact
     * D589 arrived first and the physical swap therefore wins. Keep that
     * completed token's verdict, but close the epoch before a completion
     * callback can advance queued work onto a channel that now rejects it. */
    AppleDisplayTransactionClearActiveContext();
    return Status;
}

VOID AppleDisplayRtkitPlatformFailDcpepCommand(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ int CoreStatus)
{
    if (Platform == NULL || CoreStatus >= ASI_DCP_DCPEP_RUNTIME_OK)
        return;
    (VOID)AppleDisplayTransactionFailPendingCommand(Platform, CoreStatus);
}

static NTSTATUS AppleDisplayTransactionDrainPendingCommand(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    int CoreStatus;

    while (asi_dcp_dcpep_runtime_outstanding(&Platform->Dcpep) != 0u) {
        CoreStatus = asi_dcp_dcpep_runtime_service(&Platform->Dcpep);
        if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE) {
            if (AppleDisplayDcpepPump(Platform) != 0) {
                return AppleDisplayTransactionFailPendingCommand(
                    Platform, ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT);
            }
            continue;
        }
        if (CoreStatus != ASI_DCP_DCPEP_RUNTIME_OK) {
            return AppleDisplayTransactionFailPendingCommand(
                Platform, CoreStatus);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayTransactionWaitCommand(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t HostToken)
{
    uint64_t Deadline;
    int CoreStatus;
    NTSTATUS Result;

    if (AppleDisplayCommandDoneToken == HostToken)
        return AppleDisplayCommandDoneStatus;
    /* Track the exact target token separately from the global last-done token
     * so AppleDisplayTransactionAdvance() starting/failing a coalesced aux
     * transaction inside service() cannot clobber this waiter's verdict and
     * force a spurious timeout while a visibility-off black frame is latched. */
    AppleDisplayWaitTargetStatus = STATUS_UNSUCCESSFUL;
    AppleDisplayWaitTargetDone = FALSE;
    KeMemoryBarrier();
    AppleDisplayWaitTargetToken = HostToken;

    Deadline = Platform->Dcpep.call_deadline_us;
    if (Deadline == 0u)
        Deadline = AppleDisplayDcpepNowUs(Platform) +
                   APPLE_DISPLAY_TRANSACTION_WAIT_US;
    while (!AppleDisplayWaitTargetDone) {
        CoreStatus = asi_dcp_dcpep_runtime_service(&Platform->Dcpep);
        if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE) {
            if (AppleDisplayDcpepNowUs(Platform) >= Deadline) {
                AppleDisplayWaitTargetToken = 0u;
                return AppleDisplayTransactionFailPendingCommand(
                    Platform, ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT);
            }
            if (AppleDisplayDcpepPump(Platform) != 0) {
                AppleDisplayWaitTargetToken = 0u;
                return AppleDisplayTransactionFailPendingCommand(
                    Platform, ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT);
            }
            continue;
        }
        if (CoreStatus != ASI_DCP_DCPEP_RUNTIME_OK) {
            AppleDisplayWaitTargetToken = 0u;
            return AppleDisplayTransactionFailPendingCommand(
                Platform, CoreStatus);
        }
        if (AppleDisplayDcpepNowUs(Platform) >= Deadline &&
            !AppleDisplayWaitTargetDone) {
            AppleDisplayWaitTargetToken = 0u;
            return AppleDisplayTransactionFailPendingCommand(
                Platform, ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT);
        }
    }
    Result = AppleDisplayWaitTargetStatus;
    AppleDisplayWaitTargetToken = 0u;
    return Result;
}

static NTSTATUS AppleDisplayTransactionWaitProbe(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t HostToken)
{
    uint64_t Deadline;
    int CoreStatus;

    Deadline = Platform->Dcpep.call_deadline_us;
    if (Deadline == 0u)
        Deadline = AppleDisplayDcpepNowUs(Platform) +
                   APPLE_DISPLAY_TRANSACTION_WAIT_US;
    while (AppleDisplayProbeTerminalToken != HostToken) {
        CoreStatus = asi_dcp_dcpep_runtime_service(&Platform->Dcpep);
        if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE) {
            if (AppleDisplayDcpepNowUs(Platform) >= Deadline)
                return STATUS_IO_TIMEOUT;
            if (AppleDisplayDcpepPump(Platform) != 0)
                return STATUS_IO_DEVICE_ERROR;
            continue;
        }
        if (CoreStatus != ASI_DCP_DCPEP_RUNTIME_OK)
            return AppleDisplayDcpepRuntimeStatus(CoreStatus);
        if (AppleDisplayDcpepNowUs(Platform) >= Deadline &&
            AppleDisplayProbeTerminalToken != HostToken) {
            return STATUS_IO_TIMEOUT;
        }
    }
    return AppleDisplayProbeTerminalOutcome ==
                   ASI_DISP_SWAP_OUTCOME_COMPLETED
               ? STATUS_SUCCESS
               : STATUS_DEVICE_PROTOCOL_ERROR;
}

static VOID AppleDisplayDirectV3IncrementOrigin(
    enum apple_display_transaction_origin Origin)
{
    uint64_t *Counter;

    switch (Origin) {
    case APPLE_DISPLAY_TRANSACTION_ORIGIN_PROBE:
        Counter = &AppleDisplayDirectV3Diagnostics.transaction_probe_count;
        break;
    case APPLE_DISPLAY_TRANSACTION_ORIGIN_BRIGHTNESS:
        Counter =
            &AppleDisplayDirectV3Diagnostics.transaction_brightness_count;
        break;
    case APPLE_DISPLAY_TRANSACTION_ORIGIN_CURSOR:
        Counter = &AppleDisplayDirectV3Diagnostics.transaction_cursor_count;
        break;
    case APPLE_DISPLAY_TRANSACTION_ORIGIN_LEGACY:
        Counter = &AppleDisplayDirectV3Diagnostics.transaction_legacy_count;
        break;
    case APPLE_DISPLAY_TRANSACTION_ORIGIN_VISIBILITY:
        Counter =
            &AppleDisplayDirectV3Diagnostics.transaction_visibility_count;
        break;
    case APPLE_DISPLAY_TRANSACTION_ORIGIN_V3:
        Counter = &AppleDisplayDirectV3Diagnostics.transaction_v3_count;
        break;
    case APPLE_DISPLAY_TRANSACTION_ORIGIN_NONE:
    default:
        return;
    }
    (VOID)AppleDisplayDirectV3Increment64(Counter);
}

/*
 * Observe the A407 transaction before touching its shared context or token
 * pair. A depth above zero at this top-level call is the exact unsafe overlap
 * the runtime's LIFO wire model cannot make independent.
 */
static uint64_t AppleDisplayDirectV3ObserveTransaction(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    enum apple_display_transaction_origin Origin,
    BOOLEAN *FirstOverlapOwner,
    BOOLEAN *FirstTokenOverwriteOwner)
{
    enum asi_disp_swap_outcome PriorOutcome = ASI_DISP_SWAP_OUTCOME_PENDING;
    uint32_t DepthBeforePush;
    uint32_t PriorOrigin;
    uint32_t PriorToken;
    uint32_t PriorDcpId;
    uint32_t PriorOutcomeValue;
    uint64_t PriorSerial;
    uint64_t NewSerial;
    BOOLEAN PairPresent;
    BOOLEAN CommandBusyOverwrite;
    BOOLEAN SwapPendingOverwrite;

    *FirstOverlapOwner = FALSE;
    *FirstTokenOverwriteOwner = FALSE;
    DepthBeforePush =
        asi_dcp_dcpep_runtime_outstanding(&Platform->Dcpep);
    PriorOrigin = AppleDisplaySwapSubmitCtx.Origin;
    PriorSerial = AppleDisplaySwapSubmitCtx.DiagnosticSerial;
    PriorToken = AppleDisplaySwapSubmitCtx.HostToken;
    PriorDcpId = AppleDisplaySwapSubmitCtx.SwapId;
    PriorOutcomeValue = APPLE_DISPLAY_TRANSACTION_OUTCOME_UNAVAILABLE;
    if (PriorDcpId != 0u &&
        asi_disp_swap_outcome(
            &Platform->Swap, PriorDcpId, &PriorOutcome, NULL) ==
            ASI_DISP_SWAP_OK) {
        PriorOutcomeValue = (uint32_t)PriorOutcome;
    }
    PairPresent = PriorToken != 0u || PriorDcpId != 0u;
    CommandBusyOverwrite = PairPresent && DepthBeforePush != 0u;
    SwapPendingOverwrite =
        PairPresent &&
        (PriorOutcomeValue == ASI_DISP_SWAP_OUTCOME_PENDING ||
         PriorOutcomeValue == ASI_DISP_SWAP_OUTCOME_UNCERTAIN);

    NewSerial = AppleDisplayDirectV3Increment64(
        &AppleDisplayDirectV3Diagnostics.transaction_serial);
    AppleDisplayDirectV3IncrementOrigin(Origin);
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.transaction_last_origin,
        (uint32_t)Origin);
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.outstanding_depth_before_push,
        DepthBeforePush);
    AppleDisplayDirectV3UpdateMax32(
        &AppleDisplayDirectV3Diagnostics.outstanding_depth_max,
        DepthBeforePush);

    if (CommandBusyOverwrite) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics
                 .token_pair_overwrite_cmd_busy_count);
    }
    if (SwapPendingOverwrite) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics
                 .token_pair_overwrite_swap_pending_count);
    }
    if (CommandBusyOverwrite || SwapPendingOverwrite) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.token_pair_overwrite_count);
        if (InterlockedCompareExchange(
                &AppleDisplayFirstTokenOverwriteClaimed, 1, 0) == 0) {
            *FirstTokenOverwriteOwner = TRUE;
            AppleDisplayDirectV3Write64(
                &AppleDisplayDirectV3Diagnostics
                     .first_token_overwrite_prior_serial,
                PriorSerial);
            AppleDisplayDirectV3Write64(
                &AppleDisplayDirectV3Diagnostics
                     .first_token_overwrite_new_serial,
                NewSerial);
            AppleDisplayDirectV3Write32(
                &AppleDisplayDirectV3Diagnostics
                     .first_token_overwrite_prior_origin,
                PriorOrigin);
            AppleDisplayDirectV3Write32(
                &AppleDisplayDirectV3Diagnostics
                     .first_token_overwrite_new_origin,
                (uint32_t)Origin);
            AppleDisplayDirectV3Write32(
                &AppleDisplayDirectV3Diagnostics
                     .first_token_overwrite_depth_before_push,
                DepthBeforePush);
            AppleDisplayDirectV3Write32(
                &AppleDisplayDirectV3Diagnostics
                     .first_token_overwrite_prior_token,
                PriorToken);
            AppleDisplayDirectV3Write32(
                &AppleDisplayDirectV3Diagnostics
                     .first_token_overwrite_prior_dcp_id,
                PriorDcpId);
            AppleDisplayDirectV3Write32(
                &AppleDisplayDirectV3Diagnostics
                     .first_token_overwrite_prior_outcome,
                PriorOutcomeValue);
            KeMemoryBarrier();
            AppleDisplayDirectV3Write32(
                &AppleDisplayDirectV3Diagnostics
                     .first_token_overwrite_valid,
                1u);
        }
    }

    if (DepthBeforePush == 0u || Platform->Dcpep.in_callback != 0)
        return NewSerial;

    (VOID)AppleDisplayDirectV3Increment64(
        &AppleDisplayDirectV3Diagnostics.independent_top_level_overlap_count);
    if (PriorSerial != 0u) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics
                 .submission_context_overwrite_count);
    }
    if (InterlockedCompareExchange(
            &AppleDisplayFirstOverlapClaimed, 1, 0) == 0) {
        *FirstOverlapOwner = TRUE;
        AppleDisplayDirectV3Write64(
            &AppleDisplayDirectV3Diagnostics.first_overlap_prior_serial,
            PriorSerial);
        AppleDisplayDirectV3Write64(
            &AppleDisplayDirectV3Diagnostics.first_overlap_new_serial,
            NewSerial);
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics.first_overlap_prior_origin,
            PriorOrigin);
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics.first_overlap_new_origin,
            (uint32_t)Origin);
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics
                 .first_overlap_depth_before_push,
            DepthBeforePush);
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics.first_overlap_prior_token,
            PriorToken);
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics.first_overlap_prior_dcp_id,
            PriorDcpId);
        KeMemoryBarrier();
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics.first_overlap_valid, 1u);
    }
    return NewSerial;
}

static VOID AppleDisplayDirectV3RecordA407PushResult(
    int CoreStatus, BOOLEAN FirstOverlapOwner,
    BOOLEAN FirstTokenOverwriteOwner)
{
    AppleDisplayDirectV3WriteI32(
        &AppleDisplayDirectV3Diagnostics.a407_last_core_status,
        (int32_t)CoreStatus);
    if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_OK) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.a407_push_success_count);
    } else {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.a407_push_failure_count);
    }
    if (FirstOverlapOwner) {
        AppleDisplayDirectV3WriteI32(
            &AppleDisplayDirectV3Diagnostics.first_overlap_push_status,
            (int32_t)CoreStatus);
        KeMemoryBarrier();
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics.first_overlap_push_result_valid,
            1u);
    }
    if (FirstTokenOverwriteOwner) {
        AppleDisplayDirectV3WriteI32(
            &AppleDisplayDirectV3Diagnostics
                 .first_token_overwrite_push_status,
            (int32_t)CoreStatus);
        KeMemoryBarrier();
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics
                 .first_token_overwrite_push_result_valid,
            1u);
    }
}

/* A407 swap_start completion: everything the caller used to do after it.
 *
 * A407's reply carries DCP's swap id, so pushing it moves the entire remainder
 * of the transaction here -- finishing the config that needs the id, validating
 * it, reserving the swap, and pushing A408. That is the same rule 0.1.761 broke
 * and 0.1.768 fixed for A408: a push cannot be separated from the consumers of
 * its reply.
 *
 * Blocking on A407 cost 11.76 ms of a 12.01 ms present, which is essentially
 * the entire present now that A408 and the D589 wait are gone. Asahi pushes
 * this one too: dcp_swap_start takes a callback and dcp_swap_started continues
 * the chain from inside it. */
static NTSTATUS AppleDisplayTransactionStartRequest(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct asi_disp_transaction_request *InputRequest,
    uint64_t AuxGeneration, BOOLEAN NotifyPushFailure)
{
    struct asi_disp_transaction_request Request;
    struct asi_disp_transaction_token_owner Owner;
    PAPPLE_DISPLAY_PLATFORM_CURSOR_CONTEXT Cursor;
    BOOLEAN FirstOverlapOwner;
    BOOLEAN FirstTokenOverwriteOwner;
    uint64_t DiagnosticSerial;
    uint32_t EffectiveRefreshHz;
    int CoreStatus;

    if (Platform == NULL || InputRequest == NULL)
        return STATUS_INVALID_PARAMETER;
    Request = *InputRequest;
    if (Request.use_current_surface != 0u) {
        Request.surface_token = Platform->CurrentSurfaceToken;
        Request.device_address = Platform->CurrentSurfaceDva;
        Request.stride = Platform->CurrentSurfaceStride;
        Request.width = Platform->CurrentSurfaceWidth;
        Request.height = Platform->CurrentSurfaceHeight;
    }
    if (Request.host_token == 0u) {
        Request.host_token = AppleDisplayNextHostToken();
        CoreStatus = asi_disp_transaction_token_claim(
            &AppleDisplayTransactions, Request.host_token,
            Request.surface_token, Request.origin, false);
        if (CoreStatus != ASI_DISP_TRANSACTION_OK)
            return STATUS_DEVICE_BUSY;
    }
    if (asi_disp_j414s_refresh_from_selected_fps(
            Platform->SelectedTimingFps16_16,
            &EffectiveRefreshHz) != ASI_DISP_OK) {
        if (asi_disp_transaction_token_release_host(
                &AppleDisplayTransactions, Request.host_token, &Owner) ==
                ASI_DISP_TRANSACTION_OK &&
            NotifyPushFailure) {
            AppleDisplayTransactionAbandonOwner(
                Platform, &Owner, ASI_DISP_SWAP_ABANDON_REJECTED);
        }
        AppleDisplayTransactionCommandDone(
            Request.host_token, STATUS_GRAPHICS_INVALID_FREQUENCY);
        return STATUS_GRAPHICS_INVALID_FREQUENCY;
    }

    DiagnosticSerial = AppleDisplayDirectV3ObserveTransaction(
        Platform, (enum apple_display_transaction_origin)Request.origin,
        &FirstOverlapOwner, &FirstTokenOverwriteOwner);
    RtlZeroMemory(&AppleDisplaySwapSubmitCtx,
                  sizeof(AppleDisplaySwapSubmitCtx));
    AppleDisplaySwapSubmitCtx.Platform = Platform;
    AppleDisplaySwapSubmitCtx.SurfaceToken = Request.surface_token;
    AppleDisplaySwapSubmitCtx.DeviceAddress = Request.device_address;
    AppleDisplaySwapSubmitCtx.DiagnosticSerial = DiagnosticSerial;
    AppleDisplaySwapSubmitCtx.AuxGeneration = AuxGeneration;
    AppleDisplaySwapSubmitCtx.HostToken = Request.host_token;
    AppleDisplaySwapSubmitCtx.Stride = Request.stride;
    AppleDisplaySwapSubmitCtx.Width = Request.width;
    AppleDisplaySwapSubmitCtx.Height = Request.height;
    AppleDisplaySwapSubmitCtx.Origin = Request.origin;
    AppleDisplaySwapSubmitCtx.EffectiveRefreshHz = EffectiveRefreshHz;
    AppleDisplaySwapSubmitCtx.BrightnessDac = Platform->BrightnessDac;
    AppleDisplaySwapSubmitCtx.Config.surface_id = 3u;
    AppleDisplaySwapSubmitCtx.Config.surface_slot =
        ASI_DCPEP_SWAP_PRIMARY_SLOT;
    AppleDisplaySwapSubmitCtx.Config.clear_surfaces =
        !Platform->SurfacesCleared;
    AppleDisplaySwapSubmitCtx.Config.surface_iova = Request.device_address;
    AppleDisplaySwapSubmitCtx.Config.width = Request.width;
    AppleDisplaySwapSubmitCtx.Config.height = Request.height;
    AppleDisplaySwapSubmitCtx.Config.stride = Request.stride;
    {
        APPLE_DISPLAY_IOMFB_MODE_CONTEXT *ModeContext =
            AppleDisplayIomfbModeFor(Platform);

        AppleDisplaySwapSubmitCtx.Config.use_timestamps =
            ModeContext != NULL && ModeContext->Selected
                ? ModeContext->SelectedMode.use_swap_timestamps != 0u
                : asi_dcpep_j414s_uses_timestamps(
                      Request.width, Request.height, EffectiveRefreshHz);
    }
    AppleDisplaySwapSubmitCtx.Config.timestamp =
        AppleDisplaySwapSubmitCtx.Config.use_timestamps
            ? (uint64_t)EffectiveRefreshHz
            : 0u;
    AppleDisplaySwapSubmitCtx.Config.use_backlight = true;
    AppleDisplaySwapSubmitCtx.Config.backlight_dac =
        AppleDisplaySwapSubmitCtx.BrightnessDac;
    AppleDisplaySwapSubmitCtx.Config.backlight_power =
        ASI_DCPEP_BACKLIGHT_POWER_ON;
    Cursor = AppleDisplayPlatformCursorFor(Platform);
    AppleDisplaySwapSubmitCtx.CursorGeneration =
        Cursor != NULL ? Cursor->Generation : 0u;
    AppleDisplaySwapSubmitCtx.Config.cursor_visible =
        Cursor != NULL && Cursor->Visible != FALSE;
    AppleDisplaySwapSubmitCtx.Config.cursor_clear =
        (!AppleDisplaySwapSubmitCtx.Config.cursor_visible &&
         AppleDisplayAcceptedCursor.Valid &&
         AppleDisplayAcceptedCursor.Visible != FALSE) ? true : false;
    AppleDisplaySwapSubmitCtx.Config.cursor_surface_id = 4u;
    AppleDisplaySwapSubmitCtx.Config.cursor_iova =
        Cursor != NULL ? Cursor->Dva : 0u;
    AppleDisplaySwapSubmitCtx.Config.cursor_width =
        Cursor != NULL ? Cursor->Width : 0u;
    AppleDisplaySwapSubmitCtx.Config.cursor_height =
        Cursor != NULL ? Cursor->Height : 0u;
    AppleDisplaySwapSubmitCtx.Config.cursor_stride =
        Cursor != NULL ? Cursor->Stride : 0u;
    AppleDisplaySwapSubmitCtx.Config.cursor_src_x =
        Cursor != NULL ? Cursor->SrcX : 0u;
    AppleDisplaySwapSubmitCtx.Config.cursor_src_y =
        Cursor != NULL ? Cursor->SrcY : 0u;
    AppleDisplaySwapSubmitCtx.Config.cursor_dst_x =
        Cursor != NULL ? Cursor->DstX : 0u;
    AppleDisplaySwapSubmitCtx.Config.cursor_dst_y =
        Cursor != NULL ? Cursor->DstY : 0u;
    AppleDisplaySwapSubmitCtx.Config.cursor_rect_width =
        Cursor != NULL ? Cursor->RectWidth : 0u;
    AppleDisplaySwapSubmitCtx.Config.cursor_rect_height =
        Cursor != NULL ? Cursor->RectHeight : 0u;
    CoreStatus = asi_disp_transaction_token_set_cursors(
        &AppleDisplayTransactions, Request.host_token,
        AppleDisplayAcceptedCursorDva,
        AppleDisplaySwapSubmitCtx.Config.cursor_visible
            ? AppleDisplaySwapSubmitCtx.Config.cursor_iova
            : 0u);
    if (CoreStatus != ASI_DISP_TRANSACTION_OK) {
        if (asi_disp_transaction_token_release_host(
                &AppleDisplayTransactions, Request.host_token, &Owner) ==
                ASI_DISP_TRANSACTION_OK &&
            NotifyPushFailure) {
            AppleDisplayTransactionAbandonOwner(
                Platform, &Owner, ASI_DISP_SWAP_ABANDON_REJECTED);
        }
        AppleDisplayTransactionCommandDone(
            Request.host_token, STATUS_DEVICE_PROTOCOL_ERROR);
        AppleDisplayTransactionClearActiveContext();
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.current_origin, Request.origin);
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.current_token,
        Request.host_token);
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.current_dcp_id, 0u);
    {
        LONG64 PhaseStart = KeQueryPerformanceCounter(NULL).QuadPart;

        CoreStatus = asi_dcp_dcpep_runtime_push(
            &Platform->Dcpep, "A407",
            ASI_DCPEP_SWAP_START_V13_5_INPUT_SIZE,
            sizeof(AppleDisplaySwapSubmitCtx.A407Response),
            AppleDisplaySwapSubmitCtx.A407Response,
            sizeof(AppleDisplaySwapSubmitCtx.A407Response),
            AppleDisplayRtkitPlatformBuildSwapStart, NULL,
            AppleDisplaySwapStartDone, &AppleDisplaySwapSubmitCtx);
        AppleDisplayAccountSwapPhase(
            &AppleDisplaySwapStartTicks, &AppleDisplaySwapStartCount,
            &AppleDisplaySwapStartMax, PhaseStart);
        AppleDisplayDirectV3RecordA407PushResult(
            CoreStatus, FirstOverlapOwner, FirstTokenOverwriteOwner);
    }
    if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_OK) {
        AppleDisplayArmSwapWait(&AppleDisplaySwapA407PushQpc);
        return STATUS_SUCCESS;
    }

    if (asi_disp_transaction_token_release_host(
            &AppleDisplayTransactions, Request.host_token, &Owner) ==
            ASI_DISP_TRANSACTION_OK &&
        NotifyPushFailure) {
        AppleDisplayTransactionAbandonOwner(
            Platform, &Owner, ASI_DISP_SWAP_ABANDON_REJECTED);
    }
    AppleDisplayTransactionCommandDone(
        Request.host_token, STATUS_DEVICE_PROTOCOL_ERROR);
    AppleDisplayTransactionClearActiveContext();
    return STATUS_DEVICE_PROTOCOL_ERROR;
}

static VOID AppleDisplayTransactionAdvance(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint64_t ActiveAuxGeneration,
    BOOLEAN Accepted, BOOLEAN AllowPendingAux)
{
    struct asi_disp_transaction_request Next;
    uint64_t NextAuxGeneration;
    bool HasNext;
    NTSTATUS Status;
    int CoreStatus;

    if (asi_disp_swap_presents_closed(&Platform->Swap)) {
        asi_disp_transaction_close(&AppleDisplayTransactions);
        AppleDisplayTransactionAbortUnbound(
            Platform, ASI_DISP_SWAP_ABANDON_DEADLINE);
        AppleDisplayTransactionClearActiveContext();
        return;
    }
    for (;;) {
        CoreStatus = asi_disp_transaction_finish(
            &AppleDisplayTransactions, ActiveAuxGeneration,
            Accepted != FALSE, AllowPendingAux != FALSE,
            &Next, &NextAuxGeneration, &HasNext);
        AppleDisplayTransactionClearActiveContext();
        if (CoreStatus != ASI_DISP_TRANSACTION_OK) {
            AppleDisplayTransactionCloseAdmissions(
                Platform, ASI_DISP_SWAP_ABANDON_DEADLINE,
                APPLE_DISPLAY_CLOSE_SITE_TX_FINISH);
            return;
        }
        if (!HasNext)
            return;
        Status = AppleDisplayTransactionStartRequest(
            Platform, &Next, NextAuxGeneration, TRUE);
        if (NT_SUCCESS(Status))
            return;
        ActiveAuxGeneration = NextAuxGeneration;
        Accepted = FALSE;
        AllowPendingAux = TRUE;
    }
}

/* A407 failed, so no swap will ever complete -- but PresentScanout already
 * returned this token and the miniport armed a pending present against it.
 *
 * Simply clearing the token and returning strands that present forever. Only
 * one present may be outstanding, so the slot is never released and every
 * queued flip stalls behind it. Measured on 0.1.770 with a frozen desktop:
 * DISPLAY_FLIP generation=0x12 dequeued=0x0a completed=0x09, presents=10/10,
 * completions=9 -- DWM had eight flips queued that the driver would never
 * dequeue. This is 0.1.757's stranding bug in a new shape.
 *
 * The A408 reject path reaches a terminal state through
 * asi_disp_swap_abandoned_event, but that needs a RESERVED swap and every
 * failure here happens before the reservation exists. The ownership table
 * therefore emits a terminal event for the exact host token and removes that
 * pre-wire claim without exposing a firmware id to the miniport.
 *
 * Reason is recorded because all three failures were previously silent, which
 * is why a frozen desktop carried no counter naming its cause. */
static void AppleDisplaySwapStartFailed(
    struct AppleDisplaySwapSubmitContext *Ctx, uint32_t Reason,
    NTSTATUS Status, BOOLEAN CloseAdmissions)
{
    struct asi_disp_transaction_token_owner Owner;
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform;
    uint64_t AuxGeneration;
    uint32_t HostToken;

    (void)InterlockedIncrement64(&AppleDisplaySwapStartFailures);
    (void)InterlockedExchange(&AppleDisplaySwapStartFailReason, (LONG)Reason);
    if (Ctx == NULL || Ctx->Platform == NULL)
        return;
    Platform = Ctx->Platform;
    HostToken = Ctx->HostToken;
    AuxGeneration = Ctx->AuxGeneration;
    if (asi_disp_transaction_token_release_host(
            &AppleDisplayTransactions, HostToken, &Owner) ==
        ASI_DISP_TRANSACTION_OK) {
        AppleDisplayTransactionAbandonOwner(
            Platform, &Owner, ASI_DISP_SWAP_ABANDON_REJECTED);
    }
    AppleDisplayTransactionCommandDone(HostToken, Status);
    if (CloseAdmissions) {
        AppleDisplayTransactionCloseAdmissions(
            Platform, ASI_DISP_SWAP_ABANDON_DEADLINE,
            APPLE_DISPLAY_CLOSE_SITE_A407_FAIL);
        AppleDisplayTransactionClearActiveContext();
        return;
    }
    AppleDisplayTransactionAdvance(
        Platform, AuxGeneration, FALSE, TRUE);
}

static void AppleDisplaySwapStartDone(void *cookie, int status,
                                      const uint8_t *output,
                                      uint32_t output_len)
{
    struct AppleDisplaySwapSubmitContext *ctx = cookie;
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform;
    uint32_t SwapId = 0;
    uint32_t Ret = 0;
    int SwapStatus;
    int CoreStatus;
    BOOLEAN ReplyParsed;

    if (ctx == NULL || ctx->Platform == NULL)
        return;
    Platform = ctx->Platform;
    AppleDisplayAccountSwapWait(
        &AppleDisplaySwapA407AckTicks, &AppleDisplaySwapA407AckCount,
        &AppleDisplaySwapA407AckMax, &AppleDisplaySwapA407PushQpc);

    ReplyParsed =
        status == ASI_DCP_DCPEP_RUNTIME_OK && output != NULL &&
        output_len >= ASI_DCPEP_SWAP_START_V13_5_OUTPUT_SIZE &&
        asi_dcpep_swap_start_v13_5_response_parse(
            output, output_len, &SwapId, &Ret) == ASI_DCPEP_OK;
    if (ReplyParsed) {
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics.a407_done_last_dcp_id, SwapId);
    }
    if (!ReplyParsed || Ret != 0u || SwapId == 0u) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.a407_done_failure_count);
        AppleDisplaySwapStartFailed(
            ctx, APPLE_DISPLAY_SWAP_START_FAIL_REPLY,
            STATUS_DEVICE_PROTOCOL_ERROR,
            !ReplyParsed || SwapId == 0u);
        return;
    }
    (VOID)AppleDisplayDirectV3Increment64(
        &AppleDisplayDirectV3Diagnostics.a407_done_success_count);
    Platform->SwapId = SwapId;
    ctx->SwapId = SwapId;
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.current_dcp_id, SwapId);

    ctx->Config.swap_id = SwapId;
    if (asi_dcpep_swap_submit_v13_5_validate(&ctx->Config) != ASI_DCPEP_OK) {
        AppleDisplaySwapStartFailed(
            ctx, APPLE_DISPLAY_SWAP_START_FAIL_VALIDATE,
            STATUS_DEVICE_PROTOCOL_ERROR, TRUE);
        return;
    }
    SwapStatus = asi_disp_swap_reserve(
        &Platform->Swap, SwapId, ctx->SurfaceToken, AppleDisplayNowNs());
    if (SwapStatus != ASI_DISP_SWAP_OK) {
        AppleDisplaySwapStartFailed(
            ctx, APPLE_DISPLAY_SWAP_START_FAIL_RESERVE,
            STATUS_DEVICE_BUSY, TRUE);
        return;
    }
    if (asi_disp_transaction_token_bind(
            &AppleDisplayTransactions, ctx->HostToken, SwapId) !=
        ASI_DISP_TRANSACTION_OK) {
        struct asi_disp_swap_event Event;

        if (asi_disp_swap_abandoned_event(
                &Platform->Swap, SwapId,
                ASI_DISP_SWAP_ABANDON_REJECTED, &Event) ==
            ASI_DISP_SWAP_OK) {
            /* The token is still unbound, so the generic start-failure path
             * owns its outward terminal. */
        }
        AppleDisplaySwapStartFailed(
            ctx, APPLE_DISPLAY_SWAP_START_FAIL_RESERVE,
            STATUS_DEVICE_PROTOCOL_ERROR, TRUE);
        return;
    }
    CoreStatus = asi_dcp_dcpep_runtime_push(
        &Platform->Dcpep, "A408",
        ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE, sizeof(ctx->A408Response),
        ctx->A408Response, sizeof(ctx->A408Response),
        AppleDisplayRtkitPlatformBuildSwapSubmit, &ctx->Config,
        AppleDisplaySwapSubmitDone, ctx);
    AppleDisplayDirectV3WriteI32(
        &AppleDisplayDirectV3Diagnostics.a408_push_last_status,
        (int32_t)CoreStatus);
    if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_OK) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.a408_push_success_count);
        AppleDisplayArmSwapWait(&AppleDisplaySwapA408PushQpc);
    } else {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.a408_push_failure_count);
    }
    if (CoreStatus != ASI_DCP_DCPEP_RUNTIME_OK) {
        struct asi_disp_swap_event Event;

        /* A408 did not reach the wire. The new primary is not firmware-owned,
         * but A407 left an open chain, so terminalize this token and close the
         * epoch instead of issuing another A407. */
        if (asi_disp_swap_abandoned_event(
                &Platform->Swap, SwapId,
                ASI_DISP_SWAP_ABANDON_REJECTED, &Event) ==
            ASI_DISP_SWAP_OK) {
            AppleDisplayRtkitPlatformNotifyMappedSwap(Platform, &Event);
        }
        AppleDisplayTransactionCommandDone(
            ctx->HostToken, STATUS_DEVICE_PROTOCOL_ERROR);
        AppleDisplayTransactionCloseAdmissions(
            Platform, ASI_DISP_SWAP_ABANDON_DEADLINE,
            APPLE_DISPLAY_CLOSE_SITE_A408_PUSH_FAIL);
        AppleDisplayTransactionClearActiveContext();
    }
}

static void AppleDisplaySwapSubmitDone(void *cookie, int status,
                                       const uint8_t *output,
                                       uint32_t output_len)
{
    struct AppleDisplaySwapSubmitContext *ctx = cookie;
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform;
    struct asi_disp_swap_event Event;
    enum asi_disp_swap_outcome Outcome;
    uint64_t AuxGeneration;
    uint64_t DeviceAddress;
    uint64_t SurfaceToken;
    uint8_t OutBool = 0;
    uint32_t OpaqueOut = 0;
    uint32_t Ret = 0;
    uint32_t BrightnessDac;
    uint32_t Height;
    uint32_t HostToken;
    uint32_t Stride;
    uint32_t SwapId;
    uint32_t Width;
    int SwapStatus;
    BOOLEAN ReplyParsed;

    if (ctx == NULL || ctx->Platform == NULL)
        return;
    Platform = ctx->Platform;
    AppleDisplayAccountSwapWait(
        &AppleDisplaySwapA408AckTicks, &AppleDisplaySwapA408AckCount,
        &AppleDisplaySwapA408AckMax, &AppleDisplaySwapA408PushQpc);
    /* The swap is now firmware-owned.  Everything from here to D589 is DCP
     * holding the frame until it latches, plus the wake that notices. */
    AppleDisplayArmSwapWait(&AppleDisplaySwapD589WaitQpc);
    AuxGeneration = ctx->AuxGeneration;
    DeviceAddress = ctx->DeviceAddress;
    SurfaceToken = ctx->SurfaceToken;
    BrightnessDac = ctx->BrightnessDac;
    Height = ctx->Height;
    HostToken = ctx->HostToken;
    Stride = ctx->Stride;
    SwapId = ctx->SwapId;
    Width = ctx->Width;

    /* A broken A408 reply is uncertain unless D589 already supplied the exact
     * physical verdict. Retain the token map and pages in the uncertain case;
     * only a late D589/D592 or physical quiesce may release them. */
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.a408_reply_last_ret_valid, 0u);
    ReplyParsed =
        status == ASI_DCP_DCPEP_RUNTIME_OK && output != NULL &&
        output_len >= ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE &&
        asi_dcpep_swap_submit_v13_5_response_parse(
            output, output_len, &OutBool, &OpaqueOut, &Ret) == ASI_DCPEP_OK;
    if (!ReplyParsed) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.a408_reply_malformed_count);
        SwapStatus = asi_disp_swap_uncertain(
            &Platform->Swap, SwapId, ASI_DISP_SWAP_ABANDON_DEADLINE);
        if (SwapStatus == ASI_DISP_SWAP_ERR_STATE &&
            AppleDisplayRtkitPlatformSwapCompleted(Platform, SwapId)) {
            AppleDisplayRtkitPlatformAcceptSurface(
                Platform, SurfaceToken, DeviceAddress, Stride, Width, Height);
            AppleDisplayRtkitPlatformAcceptCursor(Platform, ctx);
            if (BrightnessDac == Platform->BrightnessDac)
                Platform->BrightnessUpdatePending = FALSE;
            AppleDisplayTransactionCommandDone(HostToken, STATUS_SUCCESS);
            AppleDisplayTransactionAdvance(
                Platform, AuxGeneration, TRUE, TRUE);
            return;
        }
        AppleDisplayTransactionCommandDone(
            HostToken, STATUS_DEVICE_PROTOCOL_ERROR);
        AppleDisplayTransactionCloseAdmissions(
            Platform, ASI_DISP_SWAP_ABANDON_DEADLINE,
            APPLE_DISPLAY_CLOSE_SITE_A408_MALFORMED);
        AppleDisplayTransactionClearActiveContext();
        return;
    }
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.a408_reply_last_ret, Ret);
    KeMemoryBarrier();
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.a408_reply_last_ret_valid, 1u);
    UNREFERENCED_PARAMETER(OutBool);
    UNREFERENCED_PARAMETER(OpaqueOut);

    if (Ret != 0) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.a408_reply_rejected_count);
        /* Asahi: a non-zero A408 return means "we will never get a swap
         * complete event" (iomfb_template.c:1133-1143). Reaching a terminal
         * state here is what stops a present waiting forever. */
        SwapStatus = asi_disp_swap_abandoned_event(
            &Platform->Swap, SwapId, ASI_DISP_SWAP_ABANDON_REJECTED,
            &Event);
        if (SwapStatus == ASI_DISP_SWAP_OK)
            AppleDisplayRtkitPlatformNotifyMappedSwap(Platform, &Event);
        if (SwapStatus == ASI_DISP_SWAP_ERR_STATE &&
            AppleDisplayRtkitPlatformSwapCompleted(Platform, SwapId)) {
            AppleDisplayRtkitPlatformAcceptSurface(
                Platform, SurfaceToken, DeviceAddress, Stride, Width, Height);
            AppleDisplayRtkitPlatformAcceptCursor(Platform, ctx);
            if (BrightnessDac == Platform->BrightnessDac)
                Platform->BrightnessUpdatePending = FALSE;
            AppleDisplayTransactionCommandDone(HostToken, STATUS_SUCCESS);
            AppleDisplayTransactionAdvance(
                Platform, AuxGeneration, TRUE, TRUE);
            return;
        }
        AppleDisplayTransactionCommandDone(
            HostToken, STATUS_DEVICE_PROTOCOL_ERROR);
        AppleDisplayRtkitPlatformRejectCursor(Platform, ctx);
        AppleDisplayTransactionAdvance(
            Platform, AuxGeneration, FALSE, TRUE);
        return;
    }
    (VOID)AppleDisplayDirectV3Increment64(
        &AppleDisplayDirectV3Diagnostics.a408_reply_accepted_count);
    SwapStatus = asi_disp_swap_accept(&Platform->Swap, SwapId);
    if (SwapStatus != ASI_DISP_SWAP_OK) {
        if (asi_disp_swap_outcome(
                &Platform->Swap, SwapId, &Outcome, NULL) ==
                ASI_DISP_SWAP_OK &&
            Outcome == ASI_DISP_SWAP_OUTCOME_ABANDONED) {
            AppleDisplayTransactionCommandDone(
                HostToken, STATUS_DEVICE_PROTOCOL_ERROR);
            AppleDisplayRtkitPlatformRejectCursor(Platform, ctx);
            AppleDisplayTransactionAdvance(
                Platform, AuxGeneration, FALSE, TRUE);
            return;
        }
        AppleDisplayTransactionCommandDone(
            HostToken, STATUS_DEVICE_PROTOCOL_ERROR);
        AppleDisplayTransactionCloseAdmissions(
            Platform, ASI_DISP_SWAP_ABANDON_DEADLINE,
            APPLE_DISPLAY_CLOSE_SITE_A408_ACCEPT_FAIL);
        AppleDisplayTransactionClearActiveContext();
        return;
    }
    Platform->SurfacesCleared = TRUE;
    AppleDisplayRtkitPlatformAcceptSurface(
        Platform, SurfaceToken, DeviceAddress, Stride, Width, Height);
    AppleDisplayRtkitPlatformAcceptCursor(Platform, ctx);
    if (BrightnessDac == Platform->BrightnessDac)
        Platform->BrightnessUpdatePending = FALSE;
    AppleDisplayTransactionCommandDone(HostToken, STATUS_SUCCESS);
    AppleDisplayTransactionAdvance(
        Platform, AuxGeneration, TRUE, TRUE);
}

static NTSTATUS AppleDisplayPumpAfk(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    enum ntasi_afk_runtime_state Target)
{
    ULONG Attempt;

    for (Attempt = 0; Attempt < APPLE_DISPLAY_RTKIT_POLL_LIMIT; Attempt++) {
        if (Platform->IbootAfk.afk.state == Target) {
            return STATUS_SUCCESS;
        }
        if (AppleDisplayPumpOne(Platform) != 0) {
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
    }
    return STATUS_IO_TIMEOUT;
}

NTSTATUS AppleDisplayRtkitPlatformPrepare(
    _Out_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_reads_bytes_(RegisterLength) PUCHAR RegisterBase,
    _In_ SIZE_T RegisterLength,
    _Inout_ PAPPLE_DISPLAY_DART_PLATFORM Dart)
{
    int CoreStatus;

    if (Platform == NULL || RegisterBase == NULL || Dart == NULL ||
        !Dart->Attached ||
        ASI_DISP_DCP_ASC_CPU_OFFSET + ASI_DISP_DCP_ASC_CPU_LENGTH >
            RegisterLength ||
        ASI_DISP_DCP_MAILBOX_OFFSET + ASI_DISP_DCP_MAILBOX_LENGTH >
            RegisterLength) {
        return STATUS_INVALID_PARAMETER;
    }
    if (AppleDisplayPlatformCursor.Owner != NULL &&
        AppleDisplayPlatformCursor.Owner != Platform) {
        return STATUS_DEVICE_BUSY;
    }
    if (AppleDisplayTransactionOwner != NULL &&
        AppleDisplayTransactionOwner != Platform) {
        return STATUS_DEVICE_BUSY;
    }
    if (AppleDisplayIomfbMode.Owner != NULL &&
        AppleDisplayIomfbMode.Owner != Platform) {
        return STATUS_DEVICE_BUSY;
    }
    if (AppleDisplayTransactionOwner == Platform &&
        (AppleDisplayTransactions.command_active != 0u ||
         asi_disp_transaction_queue_count(&AppleDisplayTransactions) != 0u ||
         asi_disp_transaction_token_count(&AppleDisplayTransactions) != 0u)) {
        return STATUS_DEVICE_BUSY;
    }
    if (AppleDisplayPlatformCursor.Owner == Platform)
        RtlZeroMemory(&AppleDisplayPlatformCursor,
                      sizeof(AppleDisplayPlatformCursor));
    RtlZeroMemory(Platform, sizeof(*Platform));
    if (asi_disp_transaction_init(&AppleDisplayTransactions) !=
        ASI_DISP_TRANSACTION_OK) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    AppleDisplayTransactionOwner = Platform;
    RtlZeroMemory(&AppleDisplayIomfbMode, sizeof(AppleDisplayIomfbMode));
    AppleDisplayIomfbMode.Owner = Platform;
    AppleDisplayAcceptedCursorDva = 0u;
    RtlZeroMemory(&AppleDisplayAcceptedCursor,
                  sizeof(AppleDisplayAcceptedCursor));
    AppleDisplayRejectedCursorGeneration = 0u;
    AppleDisplayCommandDoneToken = 0u;
    AppleDisplayCommandDoneStatus = STATUS_SUCCESS;
    AppleDisplayProbeTerminalToken = 0u;
    AppleDisplayProbeTerminalOutcome = ASI_DISP_SWAP_OUTCOME_PENDING;
    AppleDisplayTransactionClearActiveContext();
    if (asi_disp_swap_tracker_init(&Platform->Swap,
                                     ASI_DISP_SWAP_FRAME_NS_60HZ) !=
        ASI_DISP_SWAP_OK) {
        goto PrepareFailed;
    }
    Platform->CpuRegisters = RegisterBase + ASI_DISP_DCP_ASC_CPU_OFFSET;
    Platform->CpuRegisterLength = ASI_DISP_DCP_ASC_CPU_LENGTH;
    Platform->MailboxRegisters =
        RegisterBase + ASI_DISP_DCP_MAILBOX_OFFSET;
    Platform->MailboxRegisterLength = ASI_DISP_DCP_MAILBOX_LENGTH;
    Platform->Dart = Dart;
    Platform->BrightnessDac = ASI_DCPEP_BACKLIGHT_DEFAULT_DAC;
    Platform->BrightnessUpdatePending = FALSE;
    Platform->DcpepInitStatus = STATUS_NOT_SUPPORTED;
    CoreStatus = ntasi_asc_init(&Platform->Asc, &AppleDisplayAscOps, Platform,
                                APPLE_DISPLAY_ASC_POLL_LIMIT);
    if (CoreStatus != NTASI_ASC_OK) {
        goto PrepareFailed;
    }
    CoreStatus = asi_dcp_rtkit_transport_init(
        &Platform->Transport, &Dart->Runtime, &Platform->Asc,
        &AppleDisplayRtkitOps, Platform, APPLE_DISPLAY_RTKIT_POLL_LIMIT);
    if (CoreStatus != ASI_DCP_RTKIT_TRANSPORT_OK) {
        goto PrepareFailed;
    }
    CoreStatus = asi_dcp_afk_transport_init(
        &Platform->IbootAfk, &Dart->Runtime, ASI_DCP_IB_ENDPOINT,
        &AppleDisplayAfkOps, Platform);
    if (CoreStatus != ASI_DCP_AFK_TRANSPORT_OK) {
        goto PrepareFailed;
    }
    Platform->IbootAfkInitialized = TRUE;
    /* The optional SYSTEM endpoint (0x20) transport.  Init is state-only
     * (no allocation, no traffic); the endpoint is started only by an
     * IOMFB-mode boot.  Failure leaves the feature off, never fails
     * Prepare, and the default path never touches it. */
    Platform->SystemEpStatus = STATUS_NOT_SUPPORTED;
    CoreStatus = asi_dcp_afk_transport_init(
        &Platform->SystemAfk, &Dart->Runtime, ASI_DCP_SYSTEM_ENDPOINT,
        &AppleDisplayAfkOps, Platform);
    Platform->SystemAfkInitialized =
        CoreStatus == ASI_DCP_AFK_TRANSPORT_OK ? TRUE : FALSE;
    CoreStatus = asi_dcp_iboot_runtime_init(
        &Platform->Iboot, &Platform->IbootAfk, &Dart->Runtime,
        &AppleDisplayIbootOps, Platform, APPLE_DISPLAY_IBOOT_POLL_LIMIT);
    if (CoreStatus != ASI_DCP_IBOOT_RUNTIME_OK) {
        goto PrepareFailed;
    }
    Platform->IbootInitialized = TRUE;
    Platform->CpuWasRunning = ntasi_asc_cpu_running(&Platform->Asc);
    Platform->Initialized = TRUE;
    return STATUS_SUCCESS;

PrepareFailed:
    RtlZeroMemory(Platform, sizeof(*Platform));
    if (AppleDisplayIomfbMode.Owner == Platform)
        RtlZeroMemory(&AppleDisplayIomfbMode,
                      sizeof(AppleDisplayIomfbMode));
    if (AppleDisplayTransactionOwner == Platform) {
        (VOID)asi_disp_transaction_init(&AppleDisplayTransactions);
        AppleDisplayAcceptedCursorDva = 0u;
        AppleDisplayTransactionOwner = NULL;
        AppleDisplayTransactionClearActiveContext();
    }
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}

NTSTATUS AppleDisplayRtkitPlatformConfigureSurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height)
{
    uint64_t MinimumStride;

    if (Platform == NULL || !Platform->Initialized || Platform->Booted ||
        DeviceAddress == 0 ||
        (DeviceAddress & (NTASI_DART_PAGE_SIZE - 1u)) != 0 ||
        Width == 0 || Height == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    MinimumStride = (uint64_t)Width * 4u;
    if (MinimumStride > UINT32_MAX || Stride != (uint32_t)MinimumStride) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    Platform->SurfaceDva = DeviceAddress;
    Platform->SurfaceStride = Stride;
    Platform->SurfaceWidth = Width;
    Platform->SurfaceHeight = Height;
    Platform->CurrentSurfaceToken = 0;
    Platform->CurrentSurfaceDva = DeviceAddress;
    Platform->CurrentSurfaceStride = Stride;
    Platform->CurrentSurfaceWidth = Width;
    Platform->CurrentSurfaceHeight = Height;
    Platform->SurfaceConfigured = TRUE;
    Platform->SurfacePublished = FALSE;
    Platform->InheritedScanoutRetained = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayIbootRuntimeStatus(int CoreStatus)
{
    if (CoreStatus == ASI_DCP_IBOOT_RUNTIME_OK)
        return STATUS_SUCCESS;
    if (CoreStatus == ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT) {
        return STATUS_IO_TIMEOUT;
    }
    if (CoreStatus == ASI_DCP_IBOOT_RUNTIME_ERR_STATE) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_DEVICE_PROTOCOL_ERROR;
}

static NTSTATUS AppleDisplayIbootCommandNoPayload(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t Op,
    const uint8_t *Request, size_t RequestSize)
{
    return AppleDisplayIbootRuntimeStatus(
        asi_dcp_iboot_runtime_command_no_response(
            &Platform->Iboot, Op, Request, RequestSize));
}

static NTSTATUS AppleDisplayIbootCommand(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t Op,
    const uint8_t *Request, size_t RequestSize, uint8_t *Response,
    size_t ResponseCapacity, size_t *ResponseSize)
{
    int CoreStatus;

    CoreStatus = asi_dcp_iboot_runtime_command(
        &Platform->Iboot, Op, Request, RequestSize, Response,
        ResponseCapacity, ResponseSize);
    return AppleDisplayIbootRuntimeStatus(CoreStatus);
}

static NTSTATUS AppleDisplayIbootSetPower(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, BOOLEAN Power)
{
    uint8_t Request[ASI_DCP_IB_SET_POWER_MSG_SIZE];

    (void)asi_dcp_ib_set_power_pack(Power != FALSE, Request);
    return AppleDisplayIbootCommandNoPayload(
        Platform, ASI_DCP_IB_OP_SET_POWER, Request, sizeof(Request));
}

static NTSTATUS AppleDisplayIbootSetSurface(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint64_t DeviceAddress,
    uint32_t Stride, uint32_t Width, uint32_t Height)
{
    uint8_t Request[ASI_DCP_IB_SET_SURFACE_MSG_SIZE];

    (void)asi_dcp_ib_set_surface_pack(
        DeviceAddress, Stride, ASI_DCP_ADDR_PLANAR, Width,
        Height, ASI_DCP_FMT_BGRA, 2u,
        ASI_DCP_EOTF_GAMMA_SDR, ASI_DCP_XFRM_NONE, Request);
    return AppleDisplayIbootCommandNoPayload(
        Platform, ASI_DCP_IB_OP_SET_SURFACE, Request, sizeof(Request));
}

/*
 * AppleDisplay's public callbacks enter at PASSIVE_LEVEL, then serialize the
 * DCP runtime through DcpRuntimeLock.  ExAcquireFastMutex raises the caller to
 * APC_LEVEL while that lock is owned.  Helpers used on both sides of that
 * boundary must therefore accept PASSIVE_LEVEL and APC_LEVEL, but never a DPC
 * or interrupt caller: the transport may synchronously poll and wait.
 */
static BOOLEAN AppleDisplayRtkitPlatformIrqlTooHigh(VOID)
{
    return KeGetCurrentIrql() > APC_LEVEL;
}

static NTSTATUS AppleDisplayRtkitPlatformValidateSurface(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint64_t DeviceAddress,
    uint32_t Stride, uint32_t Width, uint32_t Height)
{
    uint64_t MinimumStride;

    if (Platform == NULL || !Platform->Initialized || !Platform->Booted ||
        !Platform->IbootReady || !Platform->PanelPowered ||
        AppleDisplayRtkitPlatformIrqlTooHigh() || DeviceAddress == 0 ||
        (DeviceAddress & (NTASI_DART_PAGE_SIZE - 1u)) != 0 ||
        Width == 0 || Height == 0 ||
        Width != Platform->SurfaceWidth ||
        Height != Platform->SurfaceHeight) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (AppleDisplayRtkitPlatformHasCrashed(Platform)) {
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    MinimumStride = (uint64_t)Width * 4u;
    if (MinimumStride > UINT32_MAX || Stride != (uint32_t)MinimumStride ||
        Stride != Platform->SurfaceStride) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    return STATUS_SUCCESS;
}

static VOID AppleDisplayRtkitPlatformNotifySwap(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct asi_disp_swap_event *Event)
{
    if (Platform->SwapEventCallback != NULL)
        Platform->SwapEventCallback(Platform->SwapEventContext, Event);
}

static BOOLEAN AppleDisplayRtkitPlatformNotifyMappedSwap(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct asi_disp_swap_event *Event)
{
    struct asi_disp_transaction_token_owner Owner;
    int Status;

    if (Platform == NULL || Event == NULL)
        return FALSE;
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.token_map_last_input_id,
        Event->swap_id);
    Status = asi_disp_transaction_token_take(
        &AppleDisplayTransactions, Event->swap_id, &Owner);
    if (Status != ASI_DISP_TRANSACTION_OK) {
        (VOID)AppleDisplayDirectV3Increment64(
            &AppleDisplayDirectV3Diagnostics.token_map_miss_count);
        AppleDisplayDirectV3Write32(
            &AppleDisplayDirectV3Diagnostics.token_map_last_origin, 0u);
        AppleDisplayTransactionCloseAdmissions(
            Platform, ASI_DISP_SWAP_ABANDON_DEADLINE,
            APPLE_DISPLAY_CLOSE_SITE_TOKEN_MAP_MISS);
        return FALSE;
    }
    (VOID)AppleDisplayDirectV3Increment64(
        &AppleDisplayDirectV3Diagnostics.token_map_hit_count);
    AppleDisplayDirectV3Write32(
        &AppleDisplayDirectV3Diagnostics.token_map_last_origin,
        Owner.origin);
    AppleDisplayRtkitPlatformNotifyOwner(Platform, &Owner, Event);
    return TRUE;
}

static BOOLEAN AppleDisplayRtkitPlatformSwapCompleted(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t SwapId)
{
    enum asi_disp_swap_outcome Outcome;

    return asi_disp_swap_outcome(&Platform->Swap, SwapId, &Outcome, NULL) ==
               ASI_DISP_SWAP_OK &&
           Outcome == ASI_DISP_SWAP_OUTCOME_COMPLETED;
}

static VOID AppleDisplayRtkitPlatformAcceptSurface(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint64_t SurfaceToken,
    uint64_t DeviceAddress, uint32_t Stride, uint32_t Width,
    uint32_t Height)
{
    Platform->CurrentSurfaceToken = SurfaceToken;
    Platform->CurrentSurfaceDva = DeviceAddress;
    Platform->CurrentSurfaceStride = Stride;
    Platform->CurrentSurfaceWidth = Width;
    Platform->CurrentSurfaceHeight = Height;
    Platform->SurfacePublished = TRUE;
}

static VOID AppleDisplayRtkitPlatformAcceptCursor(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct AppleDisplaySwapSubmitContext *Context)
{
    if (Platform == NULL || Context == NULL ||
        AppleDisplayTransactionOwner != Platform) {
        return;
    }
    AppleDisplayAcceptedCursorDva =
        Context->Config.cursor_visible ? Context->Config.cursor_iova : 0u;
    RtlZeroMemory(&AppleDisplayAcceptedCursor,
                  sizeof(AppleDisplayAcceptedCursor));
    AppleDisplayAcceptedCursor.Valid = TRUE;
    AppleDisplayAcceptedCursor.Generation = Context->CursorGeneration;
    AppleDisplayAcceptedCursor.Visible =
        Context->Config.cursor_visible ? TRUE : FALSE;
    AppleDisplayAcceptedCursor.DeviceAddress =
        AppleDisplayAcceptedCursor.Visible
            ? Context->Config.cursor_iova
            : 0u;
    AppleDisplayAcceptedCursor.SrcX = Context->Config.cursor_src_x;
    AppleDisplayAcceptedCursor.SrcY = Context->Config.cursor_src_y;
    AppleDisplayAcceptedCursor.DstX = Context->Config.cursor_dst_x;
    AppleDisplayAcceptedCursor.DstY = Context->Config.cursor_dst_y;
    AppleDisplayAcceptedCursor.RectWidth =
        Context->Config.cursor_rect_width;
    AppleDisplayAcceptedCursor.RectHeight =
        Context->Config.cursor_rect_height;
    if (AppleDisplayRejectedCursorGeneration == Context->CursorGeneration)
        AppleDisplayRejectedCursorGeneration = 0u;
}

static VOID AppleDisplayRtkitPlatformRejectCursor(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct AppleDisplaySwapSubmitContext *Context)
{
    if (Platform == NULL || Context == NULL ||
        AppleDisplayTransactionOwner != Platform ||
        Context->CursorGeneration == 0u) {
        return;
    }
    AppleDisplayRejectedCursorGeneration = Context->CursorGeneration;
}

static VOID AppleDisplayRtkitPlatformForgetCursor(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    if (Platform == NULL || AppleDisplayTransactionOwner != Platform)
        return;
    AppleDisplayAcceptedCursorDva = 0u;
    RtlZeroMemory(&AppleDisplayAcceptedCursor,
                  sizeof(AppleDisplayAcceptedCursor));
    AppleDisplayRejectedCursorGeneration = 0u;
    (VOID)asi_disp_transaction_release_cursor_ownership(
        &AppleDisplayTransactions);
    if (AppleDisplayPlatformCursor.Owner == Platform) {
        RtlZeroMemory(&AppleDisplayPlatformCursor,
                      sizeof(AppleDisplayPlatformCursor));
    }
}

static int AppleDisplayRtkitPlatformBuildSwapSubmit(
    void *Opaque, uint8_t *Input, uint32_t InputLength)
{
    const struct asi_dcpep_swap_submit_v13_5 *config =
        (const struct asi_dcpep_swap_submit_v13_5 *)Opaque;

    if (config == NULL || Input == NULL ||
        InputLength != ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE) {
        return ASI_DCPEP_ERR_ARGUMENT;
    }
    return asi_dcpep_swap_submit_v13_5_pack(config, Input);
}

static NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceTransaction(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint64_t DeviceAddress,
    uint32_t Stride, uint32_t Width, uint32_t Height,
    uint64_t SurfaceToken, BOOLEAN TrackTransaction, BOOLEAN NoteAuxiliary,
    enum apple_display_transaction_origin Origin, uint32_t *OutSwapId)
{
    NTSTATUS Status;
    uint32_t SwapId;
    int SwapStatus;

    if (OutSwapId == NULL)
        return STATUS_INVALID_PARAMETER;
    *OutSwapId = 0;
    Status = AppleDisplayRtkitPlatformValidateSurface(
        Platform, DeviceAddress, Stride, Width, Height);
    if (!NT_SUCCESS(Status))
        return Status;
    if (asi_disp_swap_presents_closed(&Platform->Swap))
        return STATUS_DEVICE_BUSY;

    /* DcpepReady proves the transport; IomfbClientOpen proves there is a
     * client for DCP to complete the swap to.  Presenting over dcpep without
     * the latter is what produced submitted=N completed=0 on every build. */
    if (Platform->DcpepReady && Platform->IomfbClientOpen) {
        struct asi_disp_transaction_request Request;
        struct asi_disp_transaction_token_owner Owner;
        enum asi_disp_transaction_submit_result SubmitResult;
        uint64_t AuxGeneration;
        BOOLEAN Auxiliary;
        int CoreStatus;

        RtlZeroMemory(&Request, sizeof(Request));
        Request.surface_token = SurfaceToken;
        Request.device_address = DeviceAddress;
        Request.stride = Stride;
        Request.width = Width;
        Request.height = Height;
        Request.origin = (uint32_t)Origin;
        Request.report_completion =
            Origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_V3 ? 1u : 0u;
        Auxiliary =
            Origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_CURSOR ||
            Origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_BRIGHTNESS;
        AuxGeneration = 0u;
        if (Auxiliary) {
            AuxGeneration = NoteAuxiliary
                                ? asi_disp_transaction_note_aux(
                                      &AppleDisplayTransactions,
                                      (uint32_t)Origin)
                                : AppleDisplayTransactions
                                      .pending_aux_generation;
            if (AuxGeneration == 0u)
                return STATUS_DEVICE_BUSY;
            if (!NoteAuxiliary)
                Request.origin =
                    AppleDisplayTransactions.pending_aux_origin;
            Request.use_current_surface = 1u;
            if (AppleDisplayTransactions.command_active != 0u) {
                CoreStatus = asi_disp_transaction_submit(
                    &AppleDisplayTransactions, &Request, true,
                    &SubmitResult);
                return CoreStatus == ASI_DISP_TRANSACTION_OK &&
                               SubmitResult ==
                                   ASI_DISP_TRANSACTION_COALESCED
                           ? STATUS_SUCCESS
                           : STATUS_DEVICE_BUSY;
            }
        } else {
            AuxGeneration =
                AppleDisplayTransactions.pending_aux_generation;
        }

        Request.host_token = AppleDisplayNextHostToken();
        CoreStatus = asi_disp_transaction_token_claim(
            &AppleDisplayTransactions, Request.host_token,
            Request.surface_token, Request.origin,
            Request.report_completion != 0u);
        if (CoreStatus != ASI_DISP_TRANSACTION_OK) {
            /* Eight delayed D589 owners can fill the lifetime table while
             * the command channel itself is idle. Auxiliary state is still
             * safe to accept: note_aux above keeps it dirty and the next
             * primary A408 reads the current cursor/brightness state. */
            if (Auxiliary &&
                CoreStatus == ASI_DISP_TRANSACTION_ERR_FULL) {
                return STATUS_SUCCESS;
            }
            return STATUS_DEVICE_BUSY;
        }
        CoreStatus = asi_disp_transaction_submit(
            &AppleDisplayTransactions, &Request, Auxiliary != FALSE,
            &SubmitResult);
        if (CoreStatus != ASI_DISP_TRANSACTION_OK) {
            (VOID)asi_disp_transaction_token_release_host(
                &AppleDisplayTransactions, Request.host_token, &Owner);
            return STATUS_DEVICE_BUSY;
        }
        SwapId = Request.host_token;
        if (SubmitResult == ASI_DISP_TRANSACTION_START) {
            Status = AppleDisplayTransactionStartRequest(
                Platform, &Request, AuxGeneration, FALSE);
            if (!NT_SUCCESS(Status)) {
                AppleDisplayTransactionAdvance(
                    Platform, AuxGeneration, FALSE, TRUE);
                return Status;
            }
        }
        *OutSwapId = SwapId;

        if (Origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_LEGACY ||
            Origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_VISIBILITY ||
            Origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_PROBE) {
            Status = AppleDisplayTransactionWaitCommand(Platform, SwapId);
            if (!NT_SUCCESS(Status)) {
                if (Status == STATUS_IO_TIMEOUT) {
                    AppleDisplayTransactionCloseAdmissions(
                        Platform, ASI_DISP_SWAP_ABANDON_DEADLINE,
                        APPLE_DISPLAY_CLOSE_SITE_WAIT_CMD_TIMEOUT);
                }
                return Status;
            }
        }
        if (Origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_PROBE) {
            Status = AppleDisplayTransactionWaitProbe(Platform, SwapId);
            if (!NT_SUCCESS(Status)) {
                AppleDisplayTransactionCloseAdmissions(
                    Platform, ASI_DISP_SWAP_ABANDON_DEADLINE,
                    APPLE_DISPLAY_CLOSE_SITE_WAIT_PROBE_FAIL);
                return Status;
            }
        }
        return STATUS_SUCCESS;
    }

    /* Preserve v2's iboot behavior: it has no completion contract and may
     * republish its single quiesce-owned buffer indefinitely. */
    SwapId = ++Platform->SwapId;
    if (!TrackTransaction) {
        *OutSwapId = SwapId;
        return AppleDisplayIbootSetSurface(
            Platform, DeviceAddress, Stride, Width, Height);
    }
    /*
     * The v3 iboot path retires by pipelined SET_SURFACE acknowledgement.
     *
     * This used to advertise quiesce-only retirement on the grounds that it
     * "has no D589". That conflated the completion with one particular
     * carrier: SET_SURFACE is a synchronous EPIC command whose reply is DCP
     * telling us it processed the surface change, which is precisely the fact
     * D589 would have conveyed. The dcpep D589 never arrives at all -- it is
     * delivered to the AP client session that first_client_open creates, and
     * we never bring up the IOMFB client (we drive the panel entirely through
     * the iboot endpoint 0x23), so DCP has no client to notify.
     */
    SwapStatus = asi_disp_swap_reserve(
        &Platform->Swap, SwapId, SurfaceToken, AppleDisplayNowNs());
    if (SwapStatus != ASI_DISP_SWAP_OK)
        return STATUS_DEVICE_BUSY;
    *OutSwapId = SwapId;
    Status = AppleDisplayIbootSetSurface(
        Platform, DeviceAddress, Stride, Width, Height);
    if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: iBoot SET_SURFACE failed status=%08x "
                   "swap_id=%lu dva=%llx channel_dirty=%u\n",
                   (ULONG)Status, (ULONG)SwapId,
                   (unsigned long long)DeviceAddress,
                   (ULONG)Platform->Iboot.channel_dirty);
        if (Platform->Iboot.channel_dirty == 0u) {
            (void)asi_disp_swap_abandoned(
                &Platform->Swap, SwapId, ASI_DISP_SWAP_ABANDON_REJECTED);
        } else {
            (void)asi_disp_swap_uncertain(
                &Platform->Swap, SwapId, ASI_DISP_SWAP_ABANDON_DEADLINE);
        }
        /* IBOOT_SYNC has no asynchronous completion callback. Never return a
         * non-zero swap_id on failure or the caller will arm PendingPresent
         * waiting forever for a callback that does not exist. */
        *OutSwapId = 0;
        return Status;
    }
    if (asi_disp_swap_accept(&Platform->Swap, SwapId) != ASI_DISP_SWAP_OK)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    AppleDisplayRtkitPlatformAcceptSurface(
        Platform, SurfaceToken, DeviceAddress, Stride, Width, Height);
    /* DCP has acknowledged the switch to this surface, so the one before it is
     * definitively no longer the scanout target.  Retire that one, never this
     * one -- see IbootSwapPipelined. */
    if (Platform->IbootSwapPipelined) {
        (void)asi_disp_swap_completed(
            &Platform->Swap, Platform->IbootPreviousSwapId,
            AppleDisplayNowNs(), NULL);
    }
    Platform->IbootPreviousSwapId = SwapId;
    Platform->IbootSwapPipelined = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayRtkitPlatformPublishSurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height)
{
    uint32_t SwapId;

    /* v2 retains its quiesce-only ownership model in AppleDisplayScanoutState;
     * do not consume exact-retirement surface slots or expose its D589 to a
     * v3 client. */
    return AppleDisplayRtkitPlatformPublishSurfaceTransaction(
        Platform, DeviceAddress, Stride, Width, Height, 0,
        Platform->DcpepReady, TRUE,
        APPLE_DISPLAY_TRANSACTION_ORIGIN_LEGACY,
        &SwapId);
}

NTSTATUS AppleDisplayRtkitPlatformPublishVisibilitySurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height)
{
    uint32_t SwapId;

    return AppleDisplayRtkitPlatformPublishSurfaceTransaction(
        Platform, DeviceAddress, Stride, Width, Height, 0,
        Platform->DcpepReady, TRUE,
        APPLE_DISPLAY_TRANSACTION_ORIGIN_VISIBILITY,
        &SwapId);
}

NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceV3(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint64_t SurfaceToken, _Out_ uint32_t *OutSwapId)
{
    return AppleDisplayRtkitPlatformPublishSurfaceTransaction(
        Platform, DeviceAddress, Stride, Width, Height, SurfaceToken,
        TRUE, TRUE, APPLE_DISPLAY_TRANSACTION_ORIGIN_V3, OutSwapId);
}

/* The pushed A407, its chained A408 and (for a probe) the matching
 * D589 share one budget. A longer outer wait alone leaves the pushed
 * command subject to the steady-state 500 ms timeout. */
static NTSTATUS AppleDisplayBootSwap(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    enum apple_display_transaction_origin Origin, uint32_t *OutSwapId)
{
    BOOLEAN SavedSpin = Platform->DcpepPumpSpin;
    uint64_t SavedDeadline = Platform->Dcpep.call_deadline_us;
    NTSTATUS Status;

    Platform->DcpepPumpSpin = TRUE;
    Platform->Dcpep.call_deadline_us =
        AppleDisplayDcpepNowUs(Platform) + APPLE_DISPLAY_BOOT_TRANSACTION_WAIT_US;
    Status = AppleDisplayRtkitPlatformPublishSurfaceTransaction(
        Platform, Platform->SurfaceDva, Platform->SurfaceStride,
        Platform->SurfaceWidth, Platform->SurfaceHeight, 0u,
        TRUE, TRUE, Origin, OutSwapId);
    Platform->Dcpep.call_deadline_us = SavedDeadline;
    Platform->DcpepPumpSpin = SavedSpin;
    return Status;
}

NTSTATUS AppleDisplayRtkitPlatformPublishProbeSurfaceV3(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint64_t SurfaceToken, _Out_ uint32_t *OutSwapId)
{
    if (Platform == NULL || DeviceAddress != Platform->SurfaceDva ||
        Stride != Platform->SurfaceStride || Width != Platform->SurfaceWidth ||
        Height != Platform->SurfaceHeight || SurfaceToken != 0u)
        return STATUS_INVALID_PARAMETER;
    return AppleDisplayBootSwap(
        Platform, APPLE_DISPLAY_TRANSACTION_ORIGIN_PROBE, OutSwapId);
}

NTSTATUS AppleDisplayRtkitPlatformStageCursorLocked(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t Generation,
    _In_ BOOLEAN Visible, _In_ uint64_t DeviceAddress,
    _In_ uint32_t Width, _In_ uint32_t Height, _In_ uint32_t Stride,
    _In_ uint32_t SrcX, _In_ uint32_t SrcY,
    _In_ uint32_t DstX, _In_ uint32_t DstY,
    _In_ uint32_t RectWidth, _In_ uint32_t RectHeight)
{
    PAPPLE_DISPLAY_PLATFORM_CURSOR_CONTEXT Cursor;

    if (Generation == 0u)
        return STATUS_INVALID_PARAMETER;
    if (Platform == NULL || !Platform->DcpepReady ||
        !Platform->IomfbClientOpen) {
        return STATUS_NOT_SUPPORTED;
    }
    if (Visible &&
        (DeviceAddress == 0u || Width == 0u || Height == 0u ||
         Width > ASI_DCPEP_CURSOR_SURFACE_MAX_WIDTH ||
         Height > ASI_DCPEP_CURSOR_SURFACE_MAX_HEIGHT ||
         Stride != Width * 4u ||
         Stride % ASI_DCPEP_BLEND_PITCH_ALIGNMENT != 0u ||
         RectWidth < ASI_DCPEP_BLEND_MIN_WIDTH ||
         RectHeight < ASI_DCPEP_BLEND_MIN_HEIGHT ||
         SrcX >= Width || SrcY >= Height ||
         RectWidth > Width - SrcX || RectHeight > Height - SrcY ||
         (Platform->CurrentSurfaceWidth != 0u &&
          (DstX >= Platform->CurrentSurfaceWidth ||
           RectWidth > Platform->CurrentSurfaceWidth - DstX)) ||
         (Platform->CurrentSurfaceHeight != 0u &&
          (DstY >= Platform->CurrentSurfaceHeight ||
           RectHeight > Platform->CurrentSurfaceHeight - DstY)))) {
        return STATUS_INVALID_PARAMETER;
    }
    Cursor = AppleDisplayPlatformCursorFor(Platform);
    if (Cursor == NULL) {
        if (AppleDisplayPlatformCursor.Owner != NULL)
            return STATUS_DEVICE_BUSY;
        RtlZeroMemory(&AppleDisplayPlatformCursor,
                      sizeof(AppleDisplayPlatformCursor));
        AppleDisplayPlatformCursor.Owner = Platform;
        Cursor = &AppleDisplayPlatformCursor;
    }
    Cursor->Generation = Generation;
    Cursor->Visible = Visible;
    Cursor->Dva = DeviceAddress;
    Cursor->Width = Width;
    Cursor->Height = Height;
    Cursor->Stride = Stride;
    Cursor->SrcX = SrcX;
    Cursor->SrcY = SrcY;
    Cursor->DstX = DstX;
    Cursor->DstY = DstY;
    Cursor->RectWidth = RectWidth;
    Cursor->RectHeight = RectHeight;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayRtkitPlatformPublishCursor(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t Generation,
    _In_ BOOLEAN Visible, _In_ uint64_t DeviceAddress,
    _In_ uint32_t Width, _In_ uint32_t Height, _In_ uint32_t Stride,
    _In_ uint32_t SrcX, _In_ uint32_t SrcY,
    _In_ uint32_t DstX, _In_ uint32_t DstY,
    _In_ uint32_t RectWidth, _In_ uint32_t RectHeight,
    _Out_ PBOOLEAN Admitted)
{
    PAPPLE_DISPLAY_PLATFORM_CURSOR_CONTEXT Cursor;
    BOOLEAN old_visible;
    uint64_t old_generation;
    uint64_t old_dva;
    uint32_t old_width;
    uint32_t old_height;
    uint32_t old_stride;
    uint32_t old_src_x;
    uint32_t old_src_y;
    uint32_t old_dst_x;
    uint32_t old_dst_y;
    uint32_t old_rect_width;
    uint32_t old_rect_height;
    uint32_t swap_id;
    NTSTATUS status;
    BOOLEAN command_active;
    BOOLEAN reuse_pending;

    if (Admitted == NULL || Generation == 0u)
        return STATUS_INVALID_PARAMETER;
    *Admitted = FALSE;
    if (Platform == NULL || !Platform->DcpepReady ||
        !Platform->IomfbClientOpen ||
        Platform->CurrentSurfaceDva == 0u) {
        return STATUS_NOT_SUPPORTED;
    }
    if (Visible &&
        (DeviceAddress == 0u || Width == 0u || Height == 0u ||
         Width > ASI_DCPEP_CURSOR_SURFACE_MAX_WIDTH ||
         Height > ASI_DCPEP_CURSOR_SURFACE_MAX_HEIGHT ||
         Stride != Width * 4u ||
         Stride % ASI_DCPEP_BLEND_PITCH_ALIGNMENT != 0u ||
         RectWidth < ASI_DCPEP_BLEND_MIN_WIDTH ||
         RectHeight < ASI_DCPEP_BLEND_MIN_HEIGHT ||
         SrcX >= Width || SrcY >= Height ||
         RectWidth > Width - SrcX || RectHeight > Height - SrcY ||
         DstX >= Platform->CurrentSurfaceWidth ||
         DstY >= Platform->CurrentSurfaceHeight ||
         RectWidth > Platform->CurrentSurfaceWidth - DstX ||
         RectHeight > Platform->CurrentSurfaceHeight - DstY)) {
        return STATUS_INVALID_PARAMETER;
    }

    Cursor = AppleDisplayPlatformCursorFor(Platform);
    if (Cursor == NULL) {
        if (AppleDisplayPlatformCursor.Owner != NULL)
            return STATUS_DEVICE_BUSY;
        RtlZeroMemory(&AppleDisplayPlatformCursor,
                      sizeof(AppleDisplayPlatformCursor));
        AppleDisplayPlatformCursor.Owner = Platform;
        Cursor = &AppleDisplayPlatformCursor;
    }

    old_visible = Cursor->Visible;
    old_generation = Cursor->Generation;
    Cursor->Generation = Generation;
    old_dva = Cursor->Dva;
    old_width = Cursor->Width;
    old_height = Cursor->Height;
    old_stride = Cursor->Stride;
    old_src_x = Cursor->SrcX;
    old_src_y = Cursor->SrcY;
    old_dst_x = Cursor->DstX;
    old_dst_y = Cursor->DstY;
    old_rect_width = Cursor->RectWidth;
    old_rect_height = Cursor->RectHeight;

    Cursor->Visible = Visible;
    Cursor->Dva = DeviceAddress;
    Cursor->Width = Width;
    Cursor->Height = Height;
    Cursor->Stride = Stride;
    Cursor->SrcX = SrcX;
    Cursor->SrcY = SrcY;
    Cursor->DstX = DstX;
    Cursor->DstY = DstY;
    Cursor->RectWidth = RectWidth;
    Cursor->RectHeight = RectHeight;
    command_active = AppleDisplayTransactions.command_active != 0u;
    reuse_pending = old_generation == Generation && !command_active &&
                    AppleDisplayTransactions.pending_aux_generation != 0u;
    status = AppleDisplayRtkitPlatformPublishSurfaceTransaction(
        Platform, Platform->CurrentSurfaceDva,
        Platform->CurrentSurfaceStride, Platform->CurrentSurfaceWidth,
        Platform->CurrentSurfaceHeight, Platform->CurrentSurfaceToken, TRUE,
        !reuse_pending, APPLE_DISPLAY_TRANSACTION_ORIGIN_CURSOR, &swap_id);
    if (!NT_SUCCESS(status)) {
        Cursor->Generation = old_generation;
        Cursor->Visible = old_visible;
        Cursor->Dva = old_dva;
        Cursor->Width = old_width;
        Cursor->Height = old_height;
        Cursor->Stride = old_stride;
        Cursor->SrcX = old_src_x;
        Cursor->SrcY = old_src_y;
        Cursor->DstX = old_dst_x;
        Cursor->DstY = old_dst_y;
        Cursor->RectWidth = old_rect_width;
        Cursor->RectHeight = old_rect_height;
    } else {
        /* A new token starts immediately, while an already-active command
         * durably owns the one coalesced auxiliary generation. Token-table
         * exhaustion with an idle command has neither guarantee and remains
         * dirty in the AppleDisplay worker for a later retry. */
        *Admitted = swap_id != 0u || command_active;
    }
    return status;
}

VOID AppleDisplayRtkitPlatformQueryCursorPublication(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DesiredGeneration,
    _Out_ PAPPLE_DISPLAY_ACCEPTED_CURSOR Accepted,
    _Out_ PBOOLEAN Pending,
    _Out_ uint64_t *RejectedGeneration)
{
    PAPPLE_DISPLAY_PLATFORM_CURSOR_CONTEXT Cursor;

    if (Accepted == NULL || Pending == NULL || RejectedGeneration == NULL)
        return;
    RtlZeroMemory(Accepted, sizeof(*Accepted));
    *Pending = FALSE;
    *RejectedGeneration = 0u;
    if (Platform == NULL || AppleDisplayTransactionOwner != Platform)
        return;
    *Accepted = AppleDisplayAcceptedCursor;
    *RejectedGeneration = AppleDisplayRejectedCursorGeneration;
    if (DesiredGeneration == 0u)
        return;
    if (AppleDisplaySwapSubmitCtx.Platform == Platform &&
        AppleDisplaySwapSubmitCtx.CursorGeneration == DesiredGeneration) {
        *Pending = TRUE;
        return;
    }
    Cursor = AppleDisplayPlatformCursorFor(Platform);
    if (Cursor != NULL && Cursor->Generation == DesiredGeneration &&
        AppleDisplayTransactions.command_active != 0u &&
        AppleDisplayTransactions.pending_aux_generation != 0u) {
        *Pending = TRUE;
    }
}

NTSTATUS AppleDisplayRtkitPlatformApplyBrightness(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint32_t BrightnessDac)
{
    uint32_t SwapId;

    if (Platform == NULL || !Platform->Initialized || !Platform->Booted ||
        !Platform->IbootReady || !Platform->DcpepReady ||
        !Platform->PanelPowered || AppleDisplayRtkitPlatformIrqlTooHigh()) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    Platform->BrightnessDac = BrightnessDac;
    Platform->BrightnessUpdatePending = TRUE;
    return AppleDisplayRtkitPlatformPublishSurfaceTransaction(
        Platform, Platform->CurrentSurfaceDva,
        Platform->CurrentSurfaceStride, Platform->CurrentSurfaceWidth,
        Platform->CurrentSurfaceHeight, Platform->CurrentSurfaceToken, TRUE,
        TRUE, APPLE_DISPLAY_TRANSACTION_ORIGIN_BRIGHTNESS, &SwapId);
}

BOOLEAN AppleDisplayRtkitPlatformSurfaceClaimed(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t SurfaceToken)
{
    return Platform != NULL && AppleDisplayTransactionOwner == Platform &&
                   asi_disp_transaction_surface_claimed(
                       &AppleDisplayTransactions, SurfaceToken)
               ? TRUE
               : FALSE;
}

BOOLEAN AppleDisplayRtkitPlatformCursorClaimed(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t CursorDeviceAddress)
{
    uint64_t CommandAddress = 0u;
    uint64_t DesiredAddress = 0u;
    BOOLEAN TransactionClaimed;

    if (Platform == NULL || CursorDeviceAddress == 0u ||
        AppleDisplayTransactionOwner != Platform) {
        return FALSE;
    }
    /* A coalesced cursor update has no DCP id yet, but the next A408 will read
     * this desired image. Keep it immutable until a newer desired state
     * replaces it or firmware accepts it. */
    if (AppleDisplayPlatformCursor.Owner == Platform &&
        AppleDisplayPlatformCursor.Visible != FALSE) {
        DesiredAddress = AppleDisplayPlatformCursor.Dva;
    }
    if (AppleDisplaySwapSubmitCtx.Platform == Platform &&
        AppleDisplaySwapSubmitCtx.Config.cursor_visible) {
        CommandAddress = AppleDisplaySwapSubmitCtx.Config.cursor_iova;
    }
    TransactionClaimed = asi_disp_transaction_cursor_claimed(
                             &AppleDisplayTransactions,
                             CursorDeviceAddress)
               ? TRUE
               : FALSE;
    return asi_disp_cursor_address_claimed(
               CursorDeviceAddress,
               asi_disp_swap_presents_closed(&Platform->Swap),
               AppleDisplayAcceptedCursorDva, CommandAddress,
               DesiredAddress, TransactionClaimed != FALSE)
               ? TRUE
               : FALSE;
}

VOID AppleDisplayRtkitPlatformSetSwapEventCallback(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_opt_ PAPPLE_DISPLAY_RTKIT_SWAP_EVENT_CALLBACK Callback,
    _In_opt_ PVOID Context)
{
    if (Platform == NULL)
        return;
    Platform->SwapEventContext = Context;
    Platform->SwapEventCallback = Callback;
}

/* See AppleDisplayRtkitTimingProbeRead: diagnostic-only, kept out of the
 * platform structure so the pinned AGXW_ADAPTER layout does not move. */
static uint32_t g_TimingProbeHighestFps;
static uint32_t g_TimingProbeHighestWidth;
static uint32_t g_TimingProbeHighestHeight;
static uint32_t g_TimingProbeNativeFps;

/* Last takeover step STARTED. Kept out of the platform structure for the same
 * reason as the timing probe: AGXW_ADAPTER embeds it and has pinned
 * crash-forensics offsets. Enabling fixed-120 makes takeover return
 * STATUS_IO_TIMEOUT and the driver degrade to POST-only scanout; this says
 * which command DCP stopped answering. */
static uint32_t g_takeover_step;

uint32_t
AppleDisplayRtkitTakeoverStepRead(void)
{
   return g_takeover_step;
}

void AppleDisplayRtkitIomfbModeDiagnosticsRead(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    struct apple_display_iomfb_mode_diagnostics *Diagnostics)
{
    APPLE_DISPLAY_IOMFB_MODE_CONTEXT *ModeContext;

    if (Diagnostics == NULL)
        return;
    RtlZeroMemory(Diagnostics, sizeof(*Diagnostics));
    ModeContext = AppleDisplayIomfbModeFor(Platform);
    if (ModeContext == NULL)
        return;
    Diagnostics->catalog_status = ModeContext->CatalogStatus;
    Diagnostics->catalog_callbacks = ModeContext->CatalogCallbacks;
    Diagnostics->catalog_received = ModeContext->CatalogReceived != FALSE;
    Diagnostics->catalog_complete = ModeContext->Catalog.complete != 0u;
    Diagnostics->modes_seen = ModeContext->Catalog.modes_seen;
    Diagnostics->modes_rejected = ModeContext->Catalog.modes_rejected;
    Diagnostics->hz60_timing_id = ModeContext->Catalog.hz60.timing_mode_id;
    Diagnostics->hz60_color_id = ModeContext->Catalog.hz60.color_mode_id;
    Diagnostics->hz60_fps_16_16 =
        ModeContext->Catalog.hz60.precise_sync_rate;
    Diagnostics->hz60_use_timestamps =
        ModeContext->Catalog.hz60.use_swap_timestamps != 0u;
    Diagnostics->hz120_timing_id =
        ModeContext->Catalog.hz120.timing_mode_id;
    Diagnostics->hz120_color_id = ModeContext->Catalog.hz120.color_mode_id;
    Diagnostics->hz120_fps_16_16 =
        ModeContext->Catalog.hz120.precise_sync_rate;
    Diagnostics->hz120_use_timestamps =
        ModeContext->Catalog.hz120.use_swap_timestamps != 0u;
    if (ModeContext->Selected) {
        Diagnostics->selected_timing_id =
            ModeContext->SelectedMode.timing_mode_id;
        Diagnostics->selected_color_id =
            ModeContext->SelectedMode.color_mode_id;
        Diagnostics->selected_fps_16_16 =
            ModeContext->SelectedMode.precise_sync_rate;
        Diagnostics->selected_use_timestamps =
            ModeContext->SelectedMode.use_swap_timestamps != 0u;
    }
    Diagnostics->a412_attempted = ModeContext->A412Attempted != FALSE;
    Diagnostics->a412_core_status = ModeContext->A412CoreStatus;
    Diagnostics->a412_status = ModeContext->A412Status;
    Diagnostics->a412_firmware_result = ModeContext->A412FirmwareResult;
    Diagnostics->a412_elapsed_ms = ModeContext->A412ElapsedMs;
}

void AppleDisplayRtkitTimingProbeRead(uint32_t *HighestFps16_16,
                                      uint32_t *HighestWidth,
                                      uint32_t *HighestHeight,
                                      uint32_t *NativeMatchFps16_16)
{
    if (HighestFps16_16 != NULL)
        *HighestFps16_16 = g_TimingProbeHighestFps;
    if (HighestWidth != NULL)
        *HighestWidth = g_TimingProbeHighestWidth;
    if (HighestHeight != NULL)
        *HighestHeight = g_TimingProbeHighestHeight;
    if (NativeMatchFps16_16 != NULL)
        *NativeMatchFps16_16 = g_TimingProbeNativeFps;
}

static NTSTATUS AppleDisplayIbootGetSelectedMode(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, BOOLEAN Timing,
    uint32_t ExpectedCount,
    _Out_writes_bytes_(SelectedSize) uint8_t *Selected,
    size_t SelectedSize)
{
    uint8_t Request[ASI_DCP_IB_HDR_ONLY_MSG_SIZE];
    uint8_t *Response;
    const uint8_t *Payload;
    size_t ResponseSize = 0;
    size_t PayloadSize;
    uint32_t Count;
    uint32_t Op;
    NTSTATUS Status;
    int PolicyStatus;

    if (Selected == NULL ||
        (Timing && SelectedSize != ASI_DCP_TIMING_MODE_SIZE) ||
        (!Timing && SelectedSize != ASI_DCP_COLOR_MODE_SIZE)) {
        return STATUS_INVALID_PARAMETER;
    }
    Response = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                               ASI_DCP_IB_RXBUF_LEN,
                               APPLE_DISPLAY_RTKIT_POOL_TAG);
    if (Response == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (Timing) {
        Op = ASI_DCP_IB_OP_GET_TIMING_MODES;
        (void)asi_dcp_ib_get_timing_modes_pack(Request);
    } else {
        Op = ASI_DCP_IB_OP_GET_COLOR_MODES;
        (void)asi_dcp_ib_get_color_modes_pack(Request);
    }
    Status = AppleDisplayIbootCommand(
        Platform, Op, Request, sizeof(Request), Response,
        ASI_DCP_IB_RXBUF_LEN, &ResponseSize);
    if (!NT_SUCCESS(Status)) {
        ExFreePoolWithTag(Response, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return Status;
    }
    if (ResponseSize < ASI_DCP_IB_RXHDR_SIZE +
                           ASI_DCP_MODES_RESP_HDR_SIZE) {
        ExFreePoolWithTag(Response, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    Payload = Response + ASI_DCP_IB_RXHDR_SIZE;
    PayloadSize = ResponseSize - ASI_DCP_IB_RXHDR_SIZE;
    if ((Timing ? asi_dcp_ib_timing_modes_count_parse(
                      Payload, PayloadSize, &Count)
                : asi_dcp_ib_color_modes_count_parse(
                      Payload, PayloadSize, &Count)) != ASI_DCP_OK ||
        Count != ExpectedCount) {
        ExFreePoolWithTag(Response, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    if (Timing) {
        uint32_t TargetFps = Platform->IomfbClientOpen &&
                                     Platform->Fixed120Enabled
                                 ? asi_dcp_target_fps_16_16(
                                       Platform->SurfaceWidth,
                                       Platform->SurfaceHeight)
                                 : (60u << 16);
        uint32_t SelectedFps = 0;

        PolicyStatus = asi_dcp_iboot_select_timing(
            Payload, PayloadSize, Platform->SurfaceWidth,
            Platform->SurfaceHeight, TargetFps, Selected, &SelectedFps);
        if (PolicyStatus == ASI_DCP_IBOOT_POLICY_OK &&
            !asi_disp_fps_matches_hz(SelectedFps, TargetFps >> 16)) {
            /* Nearest is useful selection policy, but it is not sufficient for
             * a fixed-rate WDDM contract.  Fail closed before SET_MODE rather
             * than letting the advertised target drift from the panel.
             *
             * The comparison is a TOLERANCE, not equality: DCP advertises the
             * J414s ProMotion timing as 0x0078001F (120.000473 fps), so exact
             * equality with 120<<16 rejected the panel's own native mode by
             * 31/65536 fps and failed the device post-start. */
            PolicyStatus = ASI_DCP_IBOOT_POLICY_ERR_RANGE;
        }
        if (PolicyStatus == ASI_DCP_IBOOT_POLICY_OK)
            Platform->SelectedTimingFps16_16 = SelectedFps;

        /* Probe the raw list: highest advertised rate overall, and the exact
         * rate of the highest entry matching the active resolution.  Costs one
         * pass over a list the firmware already sent and changes nothing. */
        {
            const uint8_t *Modes = Payload + ASI_DCP_MODES_RESP_HDR_SIZE;
            size_t ModesBytes = PayloadSize > ASI_DCP_MODES_RESP_HDR_SIZE
                                    ? PayloadSize - ASI_DCP_MODES_RESP_HDR_SIZE
                                    : 0u;
            uint32_t Index;

            uint32_t HighestFps = 0u;
            uint32_t HighestWidth = 0u;
            uint32_t HighestHeight = 0u;
            uint32_t NativeFps = 0u;

            for (Index = 0u; Index < Count; Index++) {
                struct asi_dcp_timing_mode Mode;

                if ((size_t)(Index + 1u) * ASI_DCP_TIMING_MODE_SIZE >
                    ModesBytes)
                    break;
                RtlCopyMemory(&Mode,
                              Modes + (size_t)Index * ASI_DCP_TIMING_MODE_SIZE,
                              sizeof(Mode));
                if (Mode.valid == 0u)
                    continue;
                if (Mode.fps > HighestFps) {
                    HighestFps = Mode.fps;
                    HighestWidth = Mode.width;
                    HighestHeight = Mode.height;
                }
                if (Mode.width == Platform->SurfaceWidth &&
                    Mode.height == Platform->SurfaceHeight &&
                    Mode.fps > NativeFps) {
                    NativeFps = Mode.fps;
                }
            }
            g_TimingProbeHighestFps = HighestFps;
            g_TimingProbeHighestWidth = HighestWidth;
            g_TimingProbeHighestHeight = HighestHeight;
            g_TimingProbeNativeFps = NativeFps;
        }
    } else {
        PolicyStatus = asi_dcp_iboot_select_color(
            Payload, PayloadSize, Selected);
    }
    ExFreePoolWithTag(Response, APPLE_DISPLAY_RTKIT_POOL_TAG);
    return PolicyStatus == ASI_DCP_IBOOT_POLICY_OK
               ? STATUS_SUCCESS
               : STATUS_GRAPHICS_MODE_NOT_PINNED;
}

static NTSTATUS AppleDisplayIbootSetMode(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const uint8_t Timing[ASI_DCP_TIMING_MODE_SIZE],
    const uint8_t Color[ASI_DCP_COLOR_MODE_SIZE])
{
    uint8_t Request[ASI_DCP_IB_SET_MODE_MSG_SIZE];
    int CoreStatus;
    LARGE_INTEGER Delay;

    (void)asi_dcp_ib_set_mode_pack(Timing, Color, Request);
    CoreStatus = asi_dcp_iboot_runtime_command_no_response(
        &Platform->Iboot, ASI_DCP_IB_OP_SET_MODE, Request,
        sizeof(Request));
    /* A firmware NAK is an explicit terminal reply, so the reusable OOL
     * buffers have no unresolved owner. Timeout and transport failures leave
     * the channel dirty and must never be retried in this DCP epoch. */
    if (CoreStatus == ASI_DCP_IBOOT_RUNTIME_ERR_FIRMWARE) {
        Delay.QuadPart = -5000000;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
        CoreStatus = asi_dcp_iboot_runtime_command_no_response(
            &Platform->Iboot, ASI_DCP_IB_OP_SET_MODE, Request,
            sizeof(Request));
    }
    return AppleDisplayIbootRuntimeStatus(CoreStatus);
}

NTSTATUS AppleDisplayRtkitPlatformSetPanelPower(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ BOOLEAN Power)
{
    BOOLEAN CommandReady;
    BOOLEAN NeedPowerCommand;
    NTSTATUS Status;

    if (Platform == NULL || !Platform->Initialized || !Platform->Booted ||
        AppleDisplayRtkitPlatformIrqlTooHigh()) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    Power = Power != FALSE ? TRUE : FALSE;
    /* Boot publishes IbootReady only after SET_SURFACE. A failure after the
     * acknowledged SET_POWER still has a live disp0 command channel and must
     * be able to turn the panel off before transport teardown. */
    CommandReady = Platform->IbootReady ||
                   (!Power && Platform->PanelPowered &&
                    Platform->IbootAfkStarted &&
                    Platform->Iboot.service_ready != 0u &&
                    Platform->Iboot.buffers_ready != 0u);
    if (!CommandReady)
        return STATUS_INVALID_DEVICE_STATE;
    if (AppleDisplayRtkitPlatformHasCrashed(Platform)) {
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (Platform->PanelPowered == Power &&
        (!Power || Platform->SurfacePublished)) {
        if (!Power)
            Platform->RetirementBarrierReady = TRUE;
        return STATUS_SUCCESS;
    }
    /* The iboot and dcpep endpoints share one mailbox FIFO. Finish or
     * terminalize the pushed CTX=CMD owner before the iboot wait starts, so
     * its shared pump cannot consume that command's ACK out of context. */
    Status = AppleDisplayTransactionDrainPendingCommand(Platform);
    if (!NT_SUCCESS(Status) &&
        asi_dcp_dcpep_runtime_outstanding(&Platform->Dcpep) != 0u) {
        return Status;
    }
    NeedPowerCommand = Platform->PanelPowered != Power ||
                       (Power && !Platform->SurfacePublished);
    if (NeedPowerCommand) {
        if (Power) {
            /* Publish uncertainty before the command. Firmware may accept
             * POWER=TRUE even when its reply is lost, so the old panel-off
             * proof must be unusable before transmission. An uncertain reply
             * dirties the iBoot epoch and requires physical DCP stop before
             * any command buffer can be reused. */
            Platform->PanelPowered = TRUE;
            Platform->RetirementBarrierReady = FALSE;
            Platform->SurfacePublished = FALSE;
            Platform->InheritedScanoutRetained = FALSE;
        }
        Status = Platform->IomfbClientOpen
                     ? AppleDisplayIomfbSetPower(Platform, Power)
                     : AppleDisplayIbootSetPower(Platform, Power);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        /* Record the physical acknowledgement before any later command can
         * fail. POWER=TRUE invalidates the panel-off retirement proof, but it
         * does not claim that SET_SURFACE has succeeded. */
        Platform->PanelPowered = Power;
        Platform->RetirementBarrierReady = Power ? FALSE : TRUE;
        Platform->SurfacePublished = FALSE;
        Platform->InheritedScanoutRetained = FALSE;
        Platform->BrightnessUpdatePending = TRUE;
        AppleDisplayRtkitPlatformForgetCursor(Platform);
    }
    if (Power) {
        LARGE_INTEGER Delay;

        Delay.QuadPart = -1000000;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
        /* The client keeps its mode across A472, and the next swap brings the
         * picture back. Repeating A412 here takes 2 s, long enough for dxgkrnl
         * to declare the adapter hung; the iBoot endpoint no longer answers. */
        if (!Platform->IomfbClientOpen) {
            Status = AppleDisplayIbootSetSurface(
                Platform, Platform->SurfaceDva, Platform->SurfaceStride,
                Platform->SurfaceWidth, Platform->SurfaceHeight);
            if (!NT_SUCCESS(Status))
                return Status;
        }
        Platform->CurrentSurfaceToken = 0;
        Platform->CurrentSurfaceDva = Platform->SurfaceDva;
        Platform->CurrentSurfaceStride = Platform->SurfaceStride;
        Platform->CurrentSurfaceWidth = Platform->SurfaceWidth;
        Platform->CurrentSurfaceHeight = Platform->SurfaceHeight;
        Platform->SurfacePublished = TRUE;
    }
    /* Asahi documents that DCP's brightness state becomes desynchronized on
     * every panel power change.  Preserve the desired DAC, but require a new
     * A408 before declaring it applied. */
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayRtkitPlatformBoot(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ BOOLEAN Fixed120Requested)
{
    uint8_t Request[ASI_DCP_IB_HDR_ONLY_MSG_SIZE];
    uint8_t Response[ASI_DCP_IB_RXHDR_SIZE +
                     ASI_DCP_GET_HPD_RESP_SIZE];
    uint8_t Timing[ASI_DCP_TIMING_MODE_SIZE];
    uint8_t Color[ASI_DCP_COLOR_MODE_SIZE];
    size_t ResponseSize;
    uint32_t ReplyOp;
    uint32_t ReplyLength;
    uint32_t EffectiveRefreshHz;
    ULONG Attempt;
    BOOLEAN DcpepInitAttempted = FALSE;
    bool Hpd;
    int CoreStatus;
    NTSTATUS Status;

    if (Platform == NULL || !Platform->Initialized || Platform->Booted ||
        !Platform->SurfaceConfigured ||
        AppleDisplayRtkitPlatformIrqlTooHigh()) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    (void)InterlockedExchange(&Platform->Crashed, 0);
    Platform->QuiesceComplete = FALSE;
    Platform->IbootSwapPipelined = FALSE;
    Platform->IbootPreviousSwapId = 0;
    Platform->SurfacePublished = FALSE;
    Platform->IbootReady = FALSE;
    Platform->SelectedTimingFps16_16 = 0;
    Platform->Fixed120Enabled = FALSE;
    if (AppleDisplayIomfbMode.Owner == Platform) {
        RtlZeroMemory(&AppleDisplayIomfbMode,
                      sizeof(AppleDisplayIomfbMode));
        AppleDisplayIomfbMode.Owner = Platform;
    }
    Platform->DcpepReady = FALSE;
    Platform->DcpepInitStatus = STATUS_NOT_SUPPORTED;
    /* A retried boot must not inherit a prior attempt's client state; the
     * dcpep present path keys on IomfbClientOpen. */
    Platform->IomfbClientActive = FALSE;
    Platform->IomfbClientOpen = FALSE;
    Platform->SystemEpStatus = STATUS_NOT_SUPPORTED;
    Platform->SystemRxDrained = 0;
    Platform->DcpepPumpSpin = FALSE;
#if AGXW_ENABLE_IOMFB_CLIENT
    Platform->IomfbBringUpFailed = FALSE;
    Platform->IomfbOpenElapsedMs = 0;
#endif
    Platform->BootAttempted = TRUE;
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_RTKIT;
    CoreStatus = asi_dcp_rtkit_transport_boot(&Platform->Transport);
    if (CoreStatus != NTASI_RTKIT_RUNTIME_OK) {
        return STATUS_IO_TIMEOUT;
    }
    Platform->Booted = TRUE;

    /* Match both working references before touching DCPEP. Linux dcp_start()
     * completes systemep_init() before iomfb_start_rtkit(), and m1n1 starts
     * endpoint 0x20 before 0x37. The endpoints share one RTKit application
     * FIFO, so reversing them can strand DCPEP's InitComplete behind an
     * unserviced SYSTEM announcement. */
    if (Platform->DcpClientMode == APPLE_DISPLAY_DCP_CLIENT_IOMFB)
        AppleDisplaySystemEndpointStart(Platform);

    /*
     * Start dcpep at the same protocol boundary as the reference client:
     * immediately after RTKit boot and before AFK/iBoot service discovery.
     * m1n1's DCPClient starts endpoint 0x37 and completes SetShmem before it
     * waits for the system service (proxyclient/experiments/dcp.py:113-116).
     *
     * The earlier Windows implementation used this ordering with RTKit's
     * generic 4096-poll budget, which amounted to only a few milliseconds and
     * made a healthy asynchronous endpoint look racy.  The dcpep runtime now
     * has a real 500-ms elapsed-time budget and services interleaved callbacks,
     * so delaying endpoint startup until after power/HPD is both unnecessary
     * and observably wrong on J414s: the late-started endpoint's first message
     * was not a valid fresh InitComplete and direct scanout stayed disabled.
     *
     * Keep dcpep optional during bring-up.  Failure retains its exact status
     * and the proven fixed-60-Hz iBoot path still completes.
     */
    /*
     * Only start dcpep (endpoint 0x37) in IOMFB mode. Leaving endpoint 0x37
     * open during IBOOT mode invites unsolicited dcpep traffic onto the shared
     * RTKit mailbox and wakes the dcpep ring worker against iBoot SET_SURFACE
     * traffic even though IomfbClientOpen is never true.
     */
    if (Platform->DcpClientMode == APPLE_DISPLAY_DCP_CLIENT_IOMFB) {
        CoreStatus = ntasi_rtkit_runtime_start_endpoint(
            &Platform->Transport.rtkit, ASI_DCPEP_ENDPOINT);
        if (CoreStatus != NTASI_RTKIT_RUNTIME_OK) {
            Platform->DcpepInitStatus = STATUS_NOT_FOUND;
        } else {
            CoreStatus = asi_dcp_rtkit_transport_allocate_application(
                &Platform->Transport, ASI_DCPEP_ENDPOINT,
                ASI_DCPEP_SHMEM_SIZE, &Platform->DcpepShared);
            if (CoreStatus != ASI_DCP_RTKIT_TRANSPORT_OK) {
                Platform->DcpepInitStatus = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                Platform->DcpepAllocated = TRUE;
                CoreStatus = asi_dcp_dcpep_runtime_init(
                    &Platform->Dcpep, &Platform->Transport.rtkit,
                    (uint8_t *)Platform->DcpepShared.cpu_address,
                    Platform->DcpepShared.size,
                    Platform->DcpepShared.device_address,
                    &AppleDisplayDcpepOps, Platform);
                if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_OK) {
                    BOOLEAN SavedSpin = Platform->DcpepPumpSpin;

                    DcpepInitAttempted = TRUE;
                    Platform->DcpepPumpSpin = TRUE;
                    CoreStatus =
                        asi_dcp_dcpep_runtime_initialize(&Platform->Dcpep);
                    Platform->DcpepPumpSpin = SavedSpin;
                }
                Platform->DcpepInitStatus =
                    AppleDisplayDcpepRuntimeStatus(CoreStatus);
                if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_OK) {
                    Platform->DcpepReady = TRUE;
                } else {
                    asi_dcp_dcpep_runtime_stop(&Platform->Dcpep);
                }
            }
        }
    }
    /* SetShmem is an ownership boundary on the shared RTKit FIFO. Once it was
     * transmitted, a timeout is not a clean optional-feature miss: a late
     * endpoint-0x37 word can surface while iBoot AFK is pumping and cannot be
     * dispatched after the local DCPEP runtime was stopped. 0.1.806 measured
     * exactly that secondary AFK failure. Quiesce the epoch through the outer
     * failed-Start cleanup instead of entering a second protocol on dirty
     * transport state. */
    if (DcpepInitAttempted && !Platform->DcpepReady &&
        Platform->DcpClientMode == APPLE_DISPLAY_DCP_CLIENT_IOMFB) {
        return Platform->DcpepInitStatus;
    }
    /*
     * IOMFB AP-client bring-up.  Asahi runs iomfb_start (the A401 chain)
     * immediately after InitComplete, before any modeset (iomfb.c:490-521);
     * we do the same, right after the dcpep transport is up and before the
     * iboot endpoint even starts.  It runs ONLY in IOMFB mode; the default
     * IBOOT boot skips it entirely.  Failure is non-fatal: DcpepReady stays
     * TRUE (the transport works), IomfbClientOpen stays FALSE, and the
     * present path falls back to the proven iboot SET_SURFACE route.
     */
    if (Platform->DcpepReady &&
        Platform->DcpClientMode == APPLE_DISPLAY_DCP_CLIENT_IOMFB) {
        NTSTATUS IomfbStatus;

        /* SYSTEM was started before DCPEP, matching Asahi. The A401 chain
         * follows regardless of the optional SYSTEM service result. */
        IomfbStatus = AppleDisplayIomfbClientBringUp(Platform);

        if (NT_SUCCESS(IomfbStatus)) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                       "AppleDisplay: IOMFB client open (first_client_open "
                       "ok, main_display=%u); dcpep D589 path armed\n",
                       Platform->Iomfb.is_main_display);
        } else {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                       "AppleDisplay: IOMFB client bring-up failed "
                       "ntstatus=%08x step=%u open_status=%d boot1_step=%u; "
                       "keeping iboot completion path\n",
                       (ULONG)IomfbStatus, Platform->Iomfb.open_step,
                       Platform->Iomfb.open_status, Platform->Iomfb.boot1_step);
            if (Platform->Dcpep.channel_dirty)
                return IomfbStatus;
        }
    }
    if (!Platform->DcpepReady) {
        DbgPrintEx(
            DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
            "AppleDisplay: dcpep unavailable ntstatus=%08x core=%d; "
            "using 60 Hz iBoot path\n",
            (ULONG)Platform->DcpepInitStatus, CoreStatus);
    }

    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_ENDPOINT;
    CoreStatus = ntasi_rtkit_runtime_start_endpoint(
        &Platform->Transport.rtkit, ASI_DCP_IB_ENDPOINT);
    if (CoreStatus != NTASI_RTKIT_RUNTIME_OK) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_AFK_START;
    if (asi_dcp_afk_transport_start(&Platform->IbootAfk) !=
        NTASI_AFK_RUNTIME_OK) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_AFK_HANDSHAKE;
    if (!NT_SUCCESS(AppleDisplayPumpAfk(Platform,
                                        NTASI_AFK_STATE_STARTED))) {
        return STATUS_IO_TIMEOUT;
    }
    Platform->IbootAfkStarted = TRUE;
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_SERVICE;
    CoreStatus = asi_dcp_iboot_runtime_discover(&Platform->Iboot);
    if (CoreStatus != ASI_DCP_IBOOT_RUNTIME_OK) {
        return CoreStatus == ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT
                   ? STATUS_IO_TIMEOUT
                   : STATUS_DEVICE_PROTOCOL_ERROR;
    }
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_POWER;
    /* A lost reply can still mean the panel powered on. Invalidate the prior
     * off proof before issuing the command. Cleanup must then obtain a new OFF
     * acknowledgement or use the failed-Start inherited-only physical-stop
     * proof before retiring any driver-owned page. */
    Platform->PanelPowered = TRUE;
    Platform->RetirementBarrierReady = FALSE;
    Platform->SurfacePublished = FALSE;
    Platform->InheritedScanoutRetained = FALSE;
    Status = AppleDisplayIbootSetPower(Platform, TRUE);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Platform->PanelPowered = TRUE;
    Platform->RetirementBarrierReady = FALSE;
    Platform->BrightnessUpdatePending = TRUE;
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_HPD;
    for (Attempt = 0; Attempt < APPLE_DISPLAY_HPD_RETRY_COUNT; Attempt++) {
        LARGE_INTEGER Delay;

        (void)asi_dcp_ib_get_hpd_pack(Request);
        ResponseSize = 0;
        CoreStatus = asi_dcp_iboot_runtime_command(
            &Platform->Iboot, ASI_DCP_IB_OP_GET_HPD, Request,
            sizeof(Request), Response, sizeof(Response), &ResponseSize);
        if (CoreStatus != ASI_DCP_IBOOT_RUNTIME_OK ||
            asi_dcp_ib_rxhdr_parse(Response, ResponseSize, &ReplyOp,
                                     &ReplyLength) != ASI_DCP_OK ||
            ReplyOp != ASI_DCP_IB_OP_GET_HPD ||
            ReplyLength != ResponseSize ||
            asi_dcp_ib_get_hpd_parse(
                Response + ASI_DCP_IB_RXHDR_SIZE,
                ResponseSize - ASI_DCP_IB_RXHDR_SIZE, &Hpd,
                &Platform->TimingCount,
                &Platform->ColorCount) != ASI_DCP_OK) {
            return CoreStatus == ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT
                       ? STATUS_IO_TIMEOUT
                       : STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (Hpd && Platform->TimingCount != 0 &&
            Platform->ColorCount != 0) {
            break;
        }
        if (Attempt + 1u < APPLE_DISPLAY_HPD_RETRY_COUNT) {
            Delay.QuadPart = -1000000;
            (void)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
        }
    }
    if (!Hpd || Platform->TimingCount == 0 || Platform->ColorCount == 0) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    /* Refresh policy becomes live only now. SetShmem, InitComplete, IOMFB
     * first_client_open and iBoot AFK therefore execute byte-for-byte
     * independently of the requested Windows rate. */
    Platform->Fixed120Enabled =
        Fixed120Requested && Platform->IomfbClientOpen;
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_TIMING;
    g_takeover_step = 1u;
    if (Platform->IomfbClientOpen) {
        Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_SET_MODE;
        g_takeover_step = 5u;
        Status = AppleDisplayIomfbSetNativeMode(
            Platform, Platform->Fixed120Enabled);
    } else {
        Status = AppleDisplayIbootGetSelectedMode(
            Platform, TRUE, Platform->TimingCount, Timing, sizeof(Timing));
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (asi_disp_j414s_refresh_from_selected_fps(
            Platform->SelectedTimingFps16_16,
            &EffectiveRefreshHz) != ASI_DISP_OK) {
        return STATUS_GRAPHICS_INVALID_FREQUENCY;
    }
    g_takeover_step = 3u;
    CoreStatus = asi_disp_swap_begin_epoch(
        &Platform->Swap,
        EffectiveRefreshHz == ASI_DISP_J414S_REFRESH_HZ
            ? ASI_DISP_SWAP_FRAME_NS_120HZ
            : ASI_DISP_SWAP_FRAME_NS_60HZ);
    if (CoreStatus != ASI_DISP_SWAP_OK) {
        return CoreStatus == ASI_DISP_SWAP_ERR_STATE
                   ? STATUS_DEVICE_BUSY
                   : STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    /* Keep exact retirement disabled until the one-shot probe observes D589
     * for this epoch. A SET_SURFACE reply proves command processing, not the
     * physical scanout lifetime boundary. */
    asi_disp_swap_set_completion_source(&Platform->Swap, false);
    if (!Platform->IomfbClientOpen) {
        Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_COLOR;
        g_takeover_step = 4u;
        Status = AppleDisplayIbootGetSelectedMode(
            Platform, FALSE, Platform->ColorCount, Color, sizeof(Color));
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_SET_MODE;
        g_takeover_step = 5u;
        Status = AppleDisplayIbootSetMode(Platform, Timing, Color);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }
    {
        LARGE_INTEGER Delay;

        Delay.QuadPart = -1000000;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_SET_SURFACE;
    g_takeover_step = 7u;
    Status = AppleDisplayIbootSetSurface(
        Platform, Platform->SurfaceDva, Platform->SurfaceStride,
        Platform->SurfaceWidth, Platform->SurfaceHeight);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Platform->CurrentSurfaceToken = 0;
    Platform->CurrentSurfaceDva = Platform->SurfaceDva;
    Platform->CurrentSurfaceStride = Platform->SurfaceStride;
    Platform->CurrentSurfaceWidth = Platform->SurfaceWidth;
    Platform->CurrentSurfaceHeight = Platform->SurfaceHeight;
    Platform->SurfacePublished = TRUE;
    Platform->IbootReady = TRUE;
    if (!Platform->IomfbClientOpen) {
        /* iBoot endpoint 0x23 retires direct surfaces synchronously on
         * pipelined SET_SURFACE acknowledgement (APPLE_DISPLAY_COMPLETION_IBOOT_SYNC). */
        asi_disp_swap_set_completion_source(&Platform->Swap, true);
    }
    /* Complete the Asahi modeset sequence with one full A407/A408 primary
     * publication.  The old boot path sent A407 by itself and left DCP with
     * an open swap that no A408 ever completed.  This transaction waits only
     * for the A408 command result; the later probe still establishes whether
     * D589 is a usable retirement source. */
    if (Platform->IomfbClientOpen) {
        uint32_t ModeSwapId;

        g_takeover_step = 6u;
        Status = AppleDisplayBootSwap(
            Platform, APPLE_DISPLAY_TRANSACTION_ORIGIN_LEGACY, &ModeSwapId);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    Platform->Hpd = Hpd ? TRUE : FALSE;
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_READY;
    return STATUS_SUCCESS;
}

static BOOLEAN AppleDisplayRtkitInheritedHandoffSafe(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    if (Platform == NULL || AppleDisplayTransactionOwner != Platform ||
        !Platform->PanelPowered || !Platform->SurfacePublished ||
        Platform->CurrentSurfaceToken != 0u ||
        Platform->CurrentSurfaceDva != Platform->SurfaceDva ||
        Platform->CurrentSurfaceStride != Platform->SurfaceStride ||
        Platform->CurrentSurfaceWidth != Platform->SurfaceWidth ||
        Platform->CurrentSurfaceHeight != Platform->SurfaceHeight ||
        AppleDisplayAcceptedCursorDva != 0u ||
        AppleDisplayTransactions.command_active != 0u ||
        asi_disp_transaction_queue_count(&AppleDisplayTransactions) != 0u ||
        asi_disp_transaction_token_count(&AppleDisplayTransactions) != 0u ||
        asi_disp_swap_has_live_ownership(&Platform->Swap) ||
        asi_dcp_dcpep_runtime_outstanding(&Platform->Dcpep) != 0u ||
        AppleDisplaySwapSubmitCtx.Platform == Platform) {
        return FALSE;
    }
    return TRUE;
}

/* Failed-Start cleanup runs before Windows scanout admission. The only
 * surface firmware could have observed is therefore the exact inherited
 * framebuffer (token == 0), or no SetSurface yet if IOMFB/A412 failed first.
 * Under this proof, a bounded physical DCP stop can replace an unavailable
 * panel-off acknowledgement and fall back cleanly to iBoot without releasing
 * any external scanout page still in hardware use. */
static BOOLEAN AppleDisplayRtkitFailedStartHandoffSafe(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    uint32_t Index;

    if (Platform == NULL || AppleDisplayTransactionOwner != Platform ||
        !Platform->BootAttempted || !Platform->SurfaceConfigured ||
        Platform->CurrentSurfaceToken != 0u ||
        AppleDisplayAcceptedCursorDva != 0u ||
        AppleDisplayTransactions.command_active != 0u ||
        asi_disp_transaction_queue_count(&AppleDisplayTransactions) != 0u ||
        asi_disp_swap_has_external_ownership(&Platform->Swap) ||
        asi_dcp_dcpep_runtime_outstanding(&Platform->Dcpep) != 0u ||
        AppleDisplaySwapSubmitCtx.Platform == Platform) {
        return FALSE;
    }
    if (Platform->SurfacePublished) {
        if (Platform->CurrentSurfaceDva != Platform->SurfaceDva ||
            Platform->CurrentSurfaceStride != Platform->SurfaceStride ||
            Platform->CurrentSurfaceWidth != Platform->SurfaceWidth ||
            Platform->CurrentSurfaceHeight != Platform->SurfaceHeight) {
            return FALSE;
        }
    } else if (Platform->CurrentSurfaceDva != 0u) {
        return FALSE;
    }
    for (Index = 0u; Index < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; Index++) {
        const struct asi_disp_transaction_token_owner *Owner =
            &AppleDisplayTransactions.tokens[Index];

        if (Owner->used != 0u &&
            (Owner->surface_token != 0u ||
             Owner->previous_cursor_token != 0u ||
             Owner->next_cursor_token != 0u)) {
            return FALSE;
        }
    }
    return TRUE;
}

static NTSTATUS AppleDisplayRtkitPlatformQuiesceInternal(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    BOOLEAN AllowInheritedScanout,
    BOOLEAN AllowFailedStartStop)
{
    enum ntasi_afk_runtime_state AfkState;
    struct asi_disp_swap_event Events[ASI_DISP_SWAP_MAX_TRACKED];
    uint32_t EventCount;
    uint32_t EventIndex;
    BOOLEAN HadIomfbClient;
    BOOLEAN KeepInheritedScanout = FALSE;
    NTSTATUS Status;
    int CoreStatus;

    if (Platform == NULL || !Platform->Initialized ||
        (AllowInheritedScanout && AllowFailedStartStop)) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Platform->QuiesceComplete)
        return STATUS_SUCCESS;
    KeepInheritedScanout = Platform->InheritedScanoutRetained;
    if (KeepInheritedScanout &&
        (!Platform->RetirementBarrierReady || !Platform->PanelPowered)) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* Gate new publications immediately. Existing A407/A408 and DCP-id
     * ownership remain intact until the physical stop below succeeds. */
    HadIomfbClient = Platform->IomfbClientOpen;
    asi_disp_swap_close_presents(&Platform->Swap);
    /* AFK shutdown also pumps the shared mailbox. Drain the async command
     * owner first; a failed command is terminalized and the channel is made
     * dirty, after which a late ACK is harmless stale traffic. */
    if (!NT_SUCCESS(AppleDisplayTransactionDrainPendingCommand(Platform)) &&
        asi_dcp_dcpep_runtime_outstanding(&Platform->Dcpep) != 0u) {
        return STATUS_DEVICE_BUSY;
    }
    /* A live panel keeps scanning after RTKit stops. Normal teardown must
     * obtain an acknowledged panel-off barrier. Final handoff may leave it on
     * only when the exact inherited address and geometry are published and no
     * transaction or cursor owner remains. */
    if (!Platform->RetirementBarrierReady) {
        if (!Platform->PanelPowered) {
            Platform->RetirementBarrierReady = TRUE;
        } else if (AllowInheritedScanout) {
            KeepInheritedScanout =
                AppleDisplayRtkitInheritedHandoffSafe(Platform);
            if (!KeepInheritedScanout)
                return STATUS_DEVICE_BUSY;
        } else if (AllowFailedStartStop &&
                   AppleDisplayRtkitFailedStartHandoffSafe(Platform)) {
            /* A failed takeover before scanout admission has no external
             * scanout owner. Keep the exact inherited surface live while the
             * physical stop below terminates the dirty boot epoch, instead of
             * powering the panel off first and forcing a recovery re-boot. */
            KeepInheritedScanout = TRUE;
        } else {
            Status = AppleDisplayRtkitPlatformSetPanelPower(
                Platform, FALSE);
            if (!NT_SUCCESS(Status)) {
                if (!AllowFailedStartStop ||
                    !AppleDisplayRtkitFailedStartHandoffSafe(Platform)) {
                    return Status;
                }
                /* A failed takeover has no external scanout owner. Keep the
                 * exact inherited surface live while the physical stop below
                 * terminates the dirty iBoot command epoch. */
                KeepInheritedScanout = TRUE;
            }
        }
    }
    if (!Platform->RetirementBarrierReady && !KeepInheritedScanout) {
        return STATUS_DEVICE_BUSY;
    }
    if (Platform->IbootAfkStarted) {
        AfkState = Platform->IbootAfk.afk.state;
        if (AfkState == NTASI_AFK_STATE_STARTED) {
            (void)asi_dcp_afk_transport_shutdown(&Platform->IbootAfk);
            AfkState = Platform->IbootAfk.afk.state;
        }
        if (AfkState == NTASI_AFK_STATE_SHUTDOWN_SENT)
            (void)AppleDisplayPumpAfk(
                Platform, NTASI_AFK_STATE_STOPPED);
        /* AFK shutdown is graceful cleanup, not the physical ownership proof.
         * A lost SHUTDOWN_ACK must still reach the bounded RTKit stop below;
         * OOL pages remain retained until RUN is verified clear. */
    }
    /* Best-effort graceful shutdown of the OPTIONAL system endpoint.  A
     * refusal is NOT a quiesce failure: the firmware stop below is what
     * makes its buffer reclaimable either way, so an unhealthy system ep
     * must never be able to wedge the display teardown. */
    if (Platform->SystemAfkStarted &&
        Platform->SystemAfk.afk.state == NTASI_AFK_STATE_STARTED &&
        asi_dcp_afk_transport_shutdown(&Platform->SystemAfk) ==
            NTASI_AFK_RUNTIME_OK) {
        ULONG Attempt;

        for (Attempt = 0; Attempt < APPLE_DISPLAY_SYSTEM_EP_POLL_LIMIT;
             Attempt++) {
            if (Platform->SystemAfk.afk.state != NTASI_AFK_STATE_SHUTDOWN_SENT ||
                AppleDisplayPumpOne(Platform) != 0) {
                break;
            }
        }
    }
    if (Platform->Transport.rtkit.booted) {
        CoreStatus =
            asi_dcp_rtkit_transport_quiesce(&Platform->Transport);
        if (CoreStatus != ASI_DCP_RTKIT_TRANSPORT_OK) {
            /* An acknowledged panel barrier above makes a bounded fail-stop
             * safe when the graceful AP/IOP transition no longer answers.
             * Never release a firmware buffer unless RUN is verified clear. */
            CoreStatus = asi_dcp_rtkit_transport_abort_boot(
                &Platform->Transport, 1000u);
        }
    } else if (Platform->BootAttempted) {
        /* RTKit publishes booted only after its final power handshake. A
         * failed Boot can still leave ASC RUN asserted and system buffers in
         * firmware ownership. Match the bounded Apple NVMe unwind: stop the
         * coprocessor first, then clear firmware ownership and release. */
        CoreStatus = asi_dcp_rtkit_transport_abort_boot(
            &Platform->Transport, 1000u);
    } else {
        /* Prepare without Boot issued no CPU or firmware-buffer operation. */
        CoreStatus = asi_dcp_rtkit_transport_release(
            &Platform->Transport);
    }
    if (!Platform->Transport.rtkit.booted) {
        /* Physical transport ownership is gone even when a later DART
         * invalidation still needs retry. Publish the stopped mailbox before
         * returning BUSY so no power or brightness path can address it. */
        Platform->IbootReady = FALSE;
        if (!KeepInheritedScanout)
            Platform->SurfacePublished = FALSE;
        asi_dcp_dcpep_runtime_abort_pending_after_quiesce(
            &Platform->Dcpep);
        if (Platform->DcpepReady) {
            asi_dcp_dcpep_runtime_stop(&Platform->Dcpep);
            Platform->DcpepReady = FALSE;
        }
    }
    if (CoreStatus != ASI_DCP_RTKIT_TRANSPORT_OK) {
        return STATUS_DEVICE_BUSY;
    }
    /* Physical RTKit stop ends every DCP cursor reference even if later DART
     * or AFK cleanup needs a retry. Never carry accepted or desired cursor
     * state into a new firmware epoch. */
    AppleDisplayRtkitPlatformForgetCursor(Platform);
    if (KeepInheritedScanout) {
        /* The stopped DCP and the exact inherited-only proof jointly replace
         * a panel-off acknowledgement. External scanout retirement is safe,
         * while the panel may continue scanning the inherited framebuffer. */
        Platform->RetirementBarrierReady = TRUE;
        Platform->InheritedScanoutRetained = TRUE;
    } else {
        Platform->InheritedScanoutRetained = FALSE;
    }
    /* Terminalize mapped swaps while IomfbClientOpen still identifies this
     * epoch. Later mapping or AFK release failures may be retried with the
     * tracker and token table already empty, without publishing raw DCP ids or
     * duplicate host-token completions. */
    EventCount = 0;
    if (Platform->RetirementBarrierReady) {
        EventCount = asi_disp_swap_quiesce(
            &Platform->Swap, ASI_DISP_SWAP_ABANDON_DEADLINE, Events,
            ASI_DISP_SWAP_MAX_TRACKED);
    }
    if (EventCount > ASI_DISP_SWAP_MAX_TRACKED)
        EventCount = ASI_DISP_SWAP_MAX_TRACKED;
    for (EventIndex = 0; EventIndex < EventCount; EventIndex++) {
        if (HadIomfbClient)
            AppleDisplayRtkitPlatformNotifyMappedSwap(
                Platform, &Events[EventIndex]);
        else
            AppleDisplayRtkitPlatformNotifySwap(
                Platform, &Events[EventIndex]);
    }
    if (Platform->RetirementBarrierReady) {
        struct asi_disp_transaction_token_owner Owner;

        asi_disp_transaction_close(&AppleDisplayTransactions);
        AppleDisplayTransactionAbortUnbound(
            Platform, ASI_DISP_SWAP_ABANDON_DEADLINE);
        while (asi_disp_transaction_token_take_any(
                   &AppleDisplayTransactions, &Owner) ==
               ASI_DISP_TRANSACTION_OK) {
            AppleDisplayTransactionCommandDone(
                Owner.host_token, STATUS_DEVICE_PROTOCOL_ERROR);
            AppleDisplayTransactionAbandonOwner(
                Platform, &Owner, ASI_DISP_SWAP_ABANDON_DEADLINE);
        }
    }
    (VOID)asi_disp_transaction_init(&AppleDisplayTransactions);
    AppleDisplayTransactionClearActiveContext();
    /*
     * Firmware is now proven stopped, so the DCP can no longer reference the
     * buffers the IOMFB boot storm mapped.  Unmap and free them while the DCP
     * DART is still attached (it is released later, in the DCP platform
     * release).  Teardown is a no-op unless IOMFB mode actually opened a
     * client, so a default IBOOT quiesce is unchanged.
     */
    if (!NT_SUCCESS(AppleDisplayIomfbClientTeardown(Platform)))
        return STATUS_DEVICE_BUSY;
    if (Platform->IbootAfkInitialized) {
        (void)asi_dcp_iboot_runtime_mark_firmware_quiesced(
            &Platform->Iboot);
        if (asi_dcp_iboot_runtime_release(&Platform->Iboot) !=
            ASI_DCP_IBOOT_RUNTIME_OK) {
            return STATUS_DEVICE_BUSY;
        }
        (void)asi_dcp_afk_transport_mark_firmware_quiesced(
            &Platform->IbootAfk);
        if (asi_dcp_afk_transport_release(&Platform->IbootAfk) !=
            ASI_DCP_AFK_TRANSPORT_OK) {
            return STATUS_DEVICE_BUSY;
        }
    }
    if (Platform->SystemAfkInitialized) {
        /* Firmware is stopped; the system buffer cannot be referenced. */
        (void)asi_dcp_afk_transport_mark_firmware_quiesced(
            &Platform->SystemAfk);
        if (asi_dcp_afk_transport_release(&Platform->SystemAfk) !=
            ASI_DCP_AFK_TRANSPORT_OK) {
            return STATUS_DEVICE_BUSY;
        }
    }
    Platform->IbootAfkStarted = FALSE;
    Platform->SystemAfkStarted = FALSE;
    Platform->Booted = FALSE;
    Platform->IbootReady = FALSE;
    Platform->DcpepAllocated = FALSE;
    Platform->SwapId = 0;
    Platform->Hpd = FALSE;
    Platform->TimingCount = 0;
    Platform->ColorCount = 0;
    Platform->SelectedTimingFps16_16 = 0;
    Platform->PanelPowered = KeepInheritedScanout ? TRUE : FALSE;
    Platform->BrightnessUpdatePending = TRUE;
    Platform->QuiesceComplete = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayRtkitPlatformQuiesce(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    return AppleDisplayRtkitPlatformQuiesceInternal(
        Platform, FALSE, FALSE);
}

NTSTATUS AppleDisplayRtkitPlatformQuiesceForHandoff(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    return AppleDisplayRtkitPlatformQuiesceInternal(
        Platform, TRUE, FALSE);
}

NTSTATUS AppleDisplayRtkitPlatformQuiesceFailedStart(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    return AppleDisplayRtkitPlatformQuiesceInternal(
        Platform, FALSE, TRUE);
}

NTSTATUS AppleDisplayRtkitPlatformRelease(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    int CoreStatus;
    NTSTATUS Status;

    if (Platform == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Platform->Initialized) {
        if (AppleDisplayPlatformCursor.Owner == Platform)
            RtlZeroMemory(&AppleDisplayPlatformCursor,
                          sizeof(AppleDisplayPlatformCursor));
        if (AppleDisplayIomfbMode.Owner == Platform)
            RtlZeroMemory(&AppleDisplayIomfbMode,
                          sizeof(AppleDisplayIomfbMode));
        RtlZeroMemory(Platform, sizeof(*Platform));
        if (AppleDisplayTransactionOwner == Platform) {
            (VOID)asi_disp_transaction_init(&AppleDisplayTransactions);
            AppleDisplayAcceptedCursorDva = 0u;
            AppleDisplayTransactionOwner = NULL;
            AppleDisplayTransactionClearActiveContext();
        }
        return STATUS_SUCCESS;
    }
    Status = AppleDisplayRtkitPlatformQuiesce(Platform);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    CoreStatus = asi_dcp_rtkit_transport_release(&Platform->Transport);
    if (CoreStatus != ASI_DCP_RTKIT_TRANSPORT_OK) {
        return STATUS_DEVICE_BUSY;
    }
    AppleDisplayDcpepPumpTimerTeardown();
    if (AppleDisplayTransactionOwner == Platform) {
        (VOID)asi_disp_transaction_init(&AppleDisplayTransactions);
        AppleDisplayAcceptedCursorDva = 0u;
        AppleDisplayTransactionOwner = NULL;
        AppleDisplayTransactionClearActiveContext();
    }
    if (AppleDisplayIomfbMode.Owner == Platform)
        RtlZeroMemory(&AppleDisplayIomfbMode,
                      sizeof(AppleDisplayIomfbMode));
    RtlZeroMemory(Platform, sizeof(*Platform));
    return STATUS_SUCCESS;
}
