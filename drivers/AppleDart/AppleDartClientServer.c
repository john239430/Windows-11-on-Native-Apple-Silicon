/* SPDX-License-Identifier: MIT */
#include "AppleDartClientServer.h"

#include "AppleDart.h"

#include <string.h>

#define DARTSRV_LOG(_level, _format, ...)                                     \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_level), "AppleDart(client): " _format,   \
               __VA_ARGS__)

/* The one device-interface class this provider publishes. */
static const GUID AppleDartClientInterfaceGuid =
    NTASI_DART_CLIENT_INTERFACE_GUID_INITIALIZER;

/*
 * The full IOCTL value. IRP_MJ_INTERNAL_DEVICE_CONTROL means user mode cannot
 * reach this at all, which is the access restriction the contract wants.
 */
#define IOCTL_NTASI_DART_CLIENT_REQUEST                                       \
    CTL_CODE(FILE_DEVICE_UNKNOWN, NTASI_DART_CLIENT_IOCTL_FUNCTION,           \
             METHOD_BUFFERED, FILE_ANY_ACCESS)

EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL AppleDartClientEvtInternalIoctl;

/* ==========================================================================
 * Desktop-readable transport telemetry
 *
 * See AppleDartTelemetry.h's version-2 block for why this exists. In one
 * sentence: a client receiving STATUS_INVALID_DEVICE_REQUEST cannot tell
 * "the provider refused my control code" from "my IRP never reached the
 * provider", and those are opposite bugs.
 * ========================================================================== */

VOID
AppleDartClientServerCaptureTelemetry(
    const APPLE_DART_CLIENT_SERVER *Server,
    struct apple_dart_start_telemetry_v1 *Telemetry)
{
    /*
     * The expected control code is COMPUTED here, from the same CTL_CODE
     * expression the dispatch test uses, rather than transcribed. A decoder
     * printing "server expected X, client sent Y" is then reading the value
     * this binary actually compares against -- not a constant someone kept in
     * sync by hand, which is the failure mode that made this question
     * unanswerable in the first place.
     */
    Telemetry->client_expected_ioctl = (uint32_t)IOCTL_NTASI_DART_CLIENT_REQUEST;
    Telemetry->client_abi_version = (uint32_t)NTASI_DART_CLIENT_ABI_VERSION;
    Telemetry->client_request_size =
        (uint32_t)sizeof(struct ntasi_dart_client_request);
    Telemetry->client_reply_size =
        (uint32_t)sizeof(struct ntasi_dart_client_reply);
    Telemetry->wifi_rid = (uint32_t)NTASI_DART_CLIENT_WIFI_RID;
    Telemetry->bluetooth_rid = (uint32_t)NTASI_DART_CLIENT_BLUETOOTH_RID;

    Telemetry->client_last_ioctl = (uint32_t)Server->LastIoControlCode;
    Telemetry->client_reject_count = (uint32_t)Server->RejectCount;
    Telemetry->client_ioctl_entries = (uint32_t)Server->IoctlEntries;
    Telemetry->client_last_opcode = (uint32_t)Server->LastOpcode;

    Telemetry->wifi_acquire_status = Server->AcquireOutcome[0].LastStatus;
    Telemetry->wifi_acquire_attempts =
        (uint32_t)Server->AcquireOutcome[0].Attempts;
    Telemetry->bluetooth_acquire_status = Server->AcquireOutcome[1].LastStatus;
    Telemetry->bluetooth_acquire_attempts =
        (uint32_t)Server->AcquireOutcome[1].Attempts;

    Telemetry->provider_ready_marker =
        Server->Ready ? APPLE_DART_TELEMETRY_PROVIDER_READY : 0u;

    /*
     * The route the framework uses to reach this driver at all. Captured from
     * the same snapshot as the counters it explains: a record with
     * client_ioctl_entries == 0 means one thing when the marker is present
     * (nobody has called yet) and the opposite when it is absent (nobody CAN
     * call). Version 2 could not tell those apart, and the second one is what
     * blocked both radios.
     */
    Telemetry->client_dispatch_marker =
        Server->InternalIoctlDispatchConfigured
            ? APPLE_DART_TELEMETRY_DISPATCH_ROUTED
            : 0u;
    Telemetry->client_dispatch_status =
        (int32_t)Server->InternalIoctlDispatchStatus;
}

/*
 * Refresh the REG_BINARY record from the live counters.
 *
 * Non-fatal by construction: it is `void`, every failure inside the publisher
 * is logged rather than propagated, and it is skipped entirely above
 * PASSIVE_LEVEL. Nothing here can change what the caller returns to a client.
 */
static VOID
AppleDartClientPublishTelemetry(PAPPLE_DART_CLIENT_SERVER Server)
{
    PAPPLE_DART_DEVICE_CONTEXT context;

    if (Server->Device == NULL)
        return;
    /*
     * The queue is created WdfExecutionLevelPassive/DispatchSequential, so
     * this is expected to be PASSIVE_LEVEL every time. The check is here
     * because a registry write above PASSIVE_LEVEL is a bugcheck, and a
     * diagnostic facility must never be the thing that kills the machine it
     * was added to diagnose.
     */
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (Server->PublishedTelemetryGeneration == Server->TelemetryGeneration)
        return;

    context = AppleDartGetContext(Server->Device);
    if (context == NULL)
        return;
    Server->PublishedTelemetryGeneration = Server->TelemetryGeneration;
    /* AppleDartPublishTelemetry() calls the capture itself, so every writer
     * of this record -- bring-up and transport alike -- goes through exactly
     * one snapshot function. */
    AppleDartPublishTelemetry(context, FALSE);
}

/* ==========================================================================
 * The single permitted T8110 register write
 * ========================================================================== */

/*
 * AppleDart.sys writes exactly one T8110 register, TLB_CMD, and only ever with
 * the SID-1 flush command. This predicate is the enforcement point and is
 * host-tested (AppleDartClientServerTests.c) so the restriction is a checked
 * property rather than a comment. Any other offset or value is a programming
 * error in this file, not something a client can induce.
 */
static BOOLEAN
AppleDartClientWriteIsPermitted(ULONG Offset, ULONG Value)
{
    return Offset == NTASI_DART_T8110_TLB_COMMAND_OFFSET &&
           Value == NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1;
}

/*
 * Flush the SID-1 TLB.
 *
 * Register semantics are corroborated by two independent primary sources that
 * agree exactly:
 *   m1n1  src/dart.c dart_t8110_tlb_invalidate(): write
 *         FIELD_PREP(TLB_CMD_OP, OP_FLUSH_SID) | FIELD_PREP(TLB_CMD_STREAM, sid)
 *         to regs+0x80, then poll the SAME 0x80 register for BUSY (bit 31) to
 *         clear. (drivers/AppleDart/DART_HANDOFF.md previously claimed
 *         m1n1 polls a different offset derived from the operation mask; that
 *         claim was retracted -- it writes and polls 0x80.)
 *   Linux drivers/iommu/apple-dart.c apple_dart_t8110_hw_tlb_command(): the
 *         identical write, then readl_poll_timeout_atomic on regs+0x80 for
 *         !(val & DART_T8110_TLB_CMD_BUSY).
 * With OP bits[10:8]=1 and STREAM bits[7:0]=1 the value is 0x101, which is
 * what NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1 holds.
 *
 * The caller must already have made its page-table writes visible; this issues
 * its own release barrier first regardless, mirroring m1n1's dma_wmb().
 */
static int
AppleDartClientFlushSid1(PAPPLE_DART_CLIENT_SERVER Server)
{
    ULONG attempt;

    if (Server->DartRegisters == NULL)
        return NTASI_DART_CLIENT_ERR_NOT_READY;
    if (NTASI_DART_T8110_TLB_COMMAND_OFFSET + sizeof(ULONG) >
        Server->DartRegisterLength)
        return NTASI_DART_CLIENT_ERR_NOT_READY;

    /* Page-table stores must be observable by the DART before the flush. */
    KeMemoryBarrier();

    if (!AppleDartClientWriteIsPermitted(
            NTASI_DART_T8110_TLB_COMMAND_OFFSET,
            NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1))
        return NTASI_DART_CLIENT_ERR_NOT_READY;

    WRITE_REGISTER_ULONG(
        (volatile ULONG *)((PUCHAR)Server->DartRegisters +
                           NTASI_DART_T8110_TLB_COMMAND_OFFSET),
        NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1);

    for (attempt = 0; attempt < APPLE_DART_CLIENT_TLB_POLL_ATTEMPTS;
         attempt++) {
        ULONG command = READ_REGISTER_ULONG(
            (volatile ULONG *)((PUCHAR)Server->DartRegisters +
                               NTASI_DART_T8110_TLB_COMMAND_OFFSET));

        if ((command & NTASI_DART_T8110_TLB_COMMAND_BUSY) == 0) {
            Server->FlushCount++;
            return NTASI_DART_CLIENT_OK;
        }
        KeStallExecutionProcessor(APPLE_DART_CLIENT_TLB_POLL_MICROSECONDS);
    }

    DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                "T8110 TLB_CMD.BUSY did not clear after %lu us; the SID-1 "
                "domain may now be serving stale translations -- failing "
                "closed\n",
                APPLE_DART_CLIENT_TLB_POLL_ATTEMPTS *
                    APPLE_DART_CLIENT_TLB_POLL_MICROSECONDS);
    return NTASI_DART_CLIENT_ERR_TLB_TIMEOUT;
}

/* ==========================================================================
 * Client slot bookkeeping
 * ========================================================================== */

static int
AppleDartClientSlotForRid(uint32_t Rid, ULONG *Slot)
{
    if (Rid == NTASI_DART_WIRELESS_WIFI_RID) {
        *Slot = 0;
        return NTASI_DART_CLIENT_OK;
    }
    if (Rid == NTASI_DART_WIRELESS_BLUETOOTH_RID) {
        *Slot = 1;
        return NTASI_DART_CLIENT_OK;
    }
    return NTASI_DART_WIRELESS_ERR_UNSUPPORTED;
}

/* Finds the acquired client slot a token belongs to. Tokens are opaque values
 * minted by the portable core; this only matches them against what the server
 * handed out, and the core independently re-validates generation/staleness. */
static int
AppleDartClientSlotForToken(PAPPLE_DART_CLIENT_SERVER Server, uint64_t Token,
                            ULONG *Slot)
{
    ULONG index;

    for (index = 0; index < ARRAYSIZE(Server->Clients); index++) {
        if (Server->Clients[index].Acquired &&
            Server->Clients[index].Token.opaque == Token) {
            *Slot = index;
            return NTASI_DART_CLIENT_OK;
        }
    }
    return NTASI_DART_WIRELESS_ERR_STALE_TOKEN;
}

/* ==========================================================================
 * MAP / UNMAP -- the provider drives the full four-phase core lifecycle
 * ========================================================================== */

static int
AppleDartClientMap(PAPPLE_DART_CLIENT_SERVER Server, ULONG Slot,
                   uint64_t Physical, uint64_t Length, uint32_t Flags,
                   uint64_t *IovaOut)
{
    struct ntasi_dart_wireless_reservation reservation;
    uint64_t extraFlags = 0;
    int status;
    int tableStatus;
    int flushStatus;

    if (Server->Clients[Slot].HandleCount >= APPLE_DART_CLIENT_MAX_ALLOCATIONS)
        return NTASI_DART_WIRELESS_ERR_CAPACITY;

    /* Map the wire permission flags onto the DART2 leaf-PTE protection bits.
     * Bit positions cited in AppleDartClientAbi.h from Linux's
     * io-pgtable-dart.c; absence of a flag means the default read+write, which
     * is exactly how m1n1 maps its own pages. */
    if ((Flags & NTASI_DART_CLIENT_MAP_FLAG_NO_WRITE) != 0)
        extraFlags |= (1ull << 2);
    if ((Flags & NTASI_DART_CLIENT_MAP_FLAG_NO_READ) != 0)
        extraFlags |= (1ull << 3);

    RtlZeroMemory(&reservation, sizeof(reservation));
    status = ntasi_dart_wireless_reserve(&Server->Core,
                                         Server->Clients[Slot].Token, Length,
                                         &reservation);
    if (status != NTASI_DART_WIRELESS_OK)
        return status;

    tableStatus = ntasi_dart_client_table_publish(
        Server->ClientL2, reservation.iova, Physical, Length, extraFlags);
    if (tableStatus != NTASI_DART_CLIENT_TABLE_OK) {
        /* Nothing was written (publish is all-or-nothing), so the reservation
         * can be rolled back cleanly with no invalidation needed. */
        (void)ntasi_dart_wireless_publish_mapping(
            &Server->Core, Server->Clients[Slot].Token, reservation.handle, 0);
        (void)ntasi_dart_wireless_rollback_before_publish(
            &Server->Core, Server->Clients[Slot].Token, reservation.handle);
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "client-table publish failed status=%d iova=0x%llx "
                    "pa=0x%llx len=0x%llx\n",
                    tableStatus, (unsigned long long)reservation.iova,
                    (unsigned long long)Physical, (unsigned long long)Length);
        return tableStatus;
    }

    /*
     * The PTEs exist in memory but the DART may still hold a negative
     * (no-PTE) cache entry for these IOVAs, so a flush is required before the
     * mapping can be reported as usable. Linux does exactly this via
     * .iotlb_sync_map -> apple_dart_domain_flush_tlb on every map.
     */
    flushStatus = AppleDartClientFlushSid1(Server);
    if (flushStatus != NTASI_DART_CLIENT_OK) {
        /* Retract the PTEs again and report the failure. The retraction's own
         * flush is attempted but its result cannot be trusted either, so the
         * mapping is reported as failed and the IOVA is left reserved-but-
         * unmapped rather than handed to a client. */
        (void)ntasi_dart_client_table_retract(Server->ClientL2,
                                              reservation.iova, Length);
        KeMemoryBarrier();
        (void)AppleDartClientFlushSid1(Server);
        (void)ntasi_dart_wireless_publish_mapping(
            &Server->Core, Server->Clients[Slot].Token, reservation.handle, 0);
        (void)ntasi_dart_wireless_rollback_before_publish(
            &Server->Core, Server->Clients[Slot].Token, reservation.handle);
        return flushStatus;
    }

    /* Only now is the mapping genuinely live, which is what the core's
     * publish_mapping(completed=1) contract means. */
    status = ntasi_dart_wireless_publish_mapping(
        &Server->Core, Server->Clients[Slot].Token, reservation.handle, 1);
    if (status != NTASI_DART_WIRELESS_OK) {
        (void)ntasi_dart_client_table_retract(Server->ClientL2,
                                              reservation.iova, Length);
        KeMemoryBarrier();
        (void)AppleDartClientFlushSid1(Server);
        return status;
    }

    {
        ULONG index = Server->Clients[Slot].HandleCount;

        Server->Clients[Slot].Handles[index] = reservation.handle;
        Server->Clients[Slot].HandleIova[index] = reservation.iova;
        Server->Clients[Slot].HandleLength[index] = Length;
        Server->Clients[Slot].HandleColdCleared[index] = FALSE;
        Server->Clients[Slot].HandleCount = index + 1;
    }
    Server->MapCount++;
    *IovaOut = reservation.iova;
    return NTASI_DART_CLIENT_OK;
}

/*
 * Retract one live mapping. `SlotIndex` indexes the client's own handle table.
 * The device must already be quiesced for this IOVA -- that is the client's
 * responsibility and is stated in the ABI header; the provider cannot verify
 * it, so it does the next best thing and makes the window as small as possible
 * by clearing the PTEs before reporting anything to the core.
 */
static int
AppleDartClientRetractAt(PAPPLE_DART_CLIENT_SERVER Server, ULONG Slot,
                         ULONG SlotIndex)
{
    uint64_t iova = Server->Clients[Slot].HandleIova[SlotIndex];
    uint64_t length = Server->Clients[Slot].HandleLength[SlotIndex];
    struct ntasi_dart_wireless_allocation_handle handle =
        Server->Clients[Slot].Handles[SlotIndex];
    int tableStatus;
    int flushStatus;
    int status;

    tableStatus =
        ntasi_dart_client_table_retract(Server->ClientL2, iova, length);
    if (tableStatus == NTASI_DART_CLIENT_TABLE_ERR_NOT_MAPPED &&
        Server->Clients[Slot].HandleColdCleared[SlotIndex]) {
        /* Cold S4 boot re-initialized the m1n1 carveout (both L1[16] and
         * ClientL2) to all-zero. The PTEs are already gone in hardware; proceed
         * through the normal wireless-core teardown and TLB flush so OP_UNMAP /
         * OP_RELEASE return NTASI_DART_CLIENT_OK and release the client slot
         * cleanly without leaking DMA arenas or stranding DUPLICATE state. */
        DARTSRV_LOG(DPFLTR_INFO_LEVEL,
                    "S4 cold-cleared mapping iova=0x%llx len=0x%llx already "
                    "zero in ClientL2; completing core teardown\n",
                    (unsigned long long)iova, (unsigned long long)length);
    } else if (tableStatus != NTASI_DART_CLIENT_TABLE_OK) {
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "client-table retract failed status=%d iova=0x%llx "
                    "len=0x%llx; leaving the allocation published\n",
                    tableStatus, (unsigned long long)iova,
                    (unsigned long long)length);
        (void)ntasi_dart_wireless_begin_unmap(&Server->Core,
                                              Server->Clients[Slot].Token,
                                              handle, 0);
        return tableStatus;
    }

    /* PTEs are gone; report the unmap, then flush, then report the
     * invalidation. This is the exact ordering the core's three-step teardown
     * models, with the real hardware operation between the two reports. */
    status = ntasi_dart_wireless_begin_unmap(
        &Server->Core, Server->Clients[Slot].Token, handle, 1);
    if (status != NTASI_DART_WIRELESS_OK)
        return status;

    flushStatus = AppleDartClientFlushSid1(Server);
    status = ntasi_dart_wireless_complete_invalidation(
        &Server->Core, Server->Clients[Slot].Token, handle,
        flushStatus == NTASI_DART_CLIENT_OK ? 1 : 0);
    if (flushStatus != NTASI_DART_CLIENT_OK) {
        /* The IOVA deliberately stays reserved in AWAIT_INVALIDATION so it can
         * never be handed out again after a failed flush. */
        return flushStatus;
    }
    if (status != NTASI_DART_WIRELESS_OK)
        return status;

    /* Compact the handle table. */
    {
        ULONG last = Server->Clients[Slot].HandleCount - 1;

        Server->Clients[Slot].Handles[SlotIndex] =
            Server->Clients[Slot].Handles[last];
        Server->Clients[Slot].HandleIova[SlotIndex] =
            Server->Clients[Slot].HandleIova[last];
        Server->Clients[Slot].HandleLength[SlotIndex] =
            Server->Clients[Slot].HandleLength[last];
        Server->Clients[Slot].HandleColdCleared[SlotIndex] =
            Server->Clients[Slot].HandleColdCleared[last];
        Server->Clients[Slot].HandleCount = last;
    }
    Server->UnmapCount++;
    return NTASI_DART_CLIENT_OK;
}

static int
AppleDartClientUnmap(PAPPLE_DART_CLIENT_SERVER Server, ULONG Slot,
                     uint64_t Iova, uint64_t Length)
{
    ULONG index;

    for (index = 0; index < Server->Clients[Slot].HandleCount; index++) {
        if (Server->Clients[Slot].HandleIova[index] == Iova &&
            Server->Clients[Slot].HandleLength[index] == Length)
            return AppleDartClientRetractAt(Server, Slot, index);
    }
    /* An IOVA/length pair this client never received. Refuse: unmapping
     * somebody else's mapping (or a fabricated one) must not be possible even
     * though both clients share SID 1. */
    return NTASI_DART_WIRELESS_ERR_OWNER;
}

static VOID
AppleDartClientReleaseSlot(PAPPLE_DART_CLIENT_SERVER Server, ULONG Slot)
{
    /* Retract from the end so compaction never skips an entry. */
    while (Server->Clients[Slot].HandleCount != 0) {
        ULONG last = Server->Clients[Slot].HandleCount - 1;
        int status = AppleDartClientRetractAt(Server, Slot, last);

        if (status != NTASI_DART_CLIENT_OK) {
            DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                        "abandoning client-slot %lu teardown after retract "
                        "status=%d; %lu mapping(s) remain live in the shared "
                        "SID-1 domain\n",
                        Slot, status, Server->Clients[Slot].HandleCount);
            break;
        }
    }
    if (Server->Clients[Slot].Acquired) {
        (void)ntasi_dart_wireless_release_client(&Server->Core,
                                                 Server->Clients[Slot].Token);
    }
    RtlZeroMemory(&Server->Clients[Slot], sizeof(Server->Clients[Slot]));
}

/* ==========================================================================
 * Request dispatch
 * ========================================================================== */

static VOID
AppleDartClientFillGeometry(PAPPLE_DART_CLIENT_SERVER Server,
                            struct ntasi_dart_client_reply *Reply)
{
    Reply->msi_doorbell_iova = NTASI_DART_MSI_DOORBELL_IOVA;
    Reply->page_shift = NTASI_DART_CLIENT_PAGE_SHIFT;
    Reply->pa_width = NTASI_DART_CLIENT_PA_WIDTH;
    Reply->provider_sid = NTASI_DART_WIRELESS_SID;
    Reply->provider_flags = 0;
    if (Server->Ready)
        Reply->provider_flags |=
            NTASI_DART_CLIENT_PROVIDER_FLAG_DOMAIN_ADOPTED;
    if (Server->ClientL1Installed)
        Reply->provider_flags |=
            NTASI_DART_CLIENT_PROVIDER_FLAG_CLIENT_TABLE_LIVE;
}

/*
 * Handles one already-length-checked request. Returns the core status to place
 * in the reply; the caller completes the IRP with STATUS_SUCCESS whenever a
 * well-formed reply was produced, so a client always gets a specific
 * `core_status` rather than a generic NTSTATUS it cannot act on. Transport-level
 * failures (bad size, bad version) are the only ones that fail the IRP itself.
 */
static int
AppleDartClientDispatch(PAPPLE_DART_CLIENT_SERVER Server,
                        const struct ntasi_dart_client_request *Request,
                        struct ntasi_dart_client_reply *Reply)
{
    ULONG slot = 0;
    int status;

    RtlZeroMemory(Reply, sizeof(*Reply));
    Reply->header.abi_version = NTASI_DART_CLIENT_ABI_VERSION;
    Reply->header.size = (uint16_t)sizeof(*Reply);
    Reply->header.opcode = Request->header.opcode;
    AppleDartClientFillGeometry(Server, Reply);

    if (Request->header.opcode == NTASI_DART_CLIENT_OP_QUERY_PROVIDER) {
        Reply->partition_base = NTASI_DART_CLIENT_TABLE_IOVA_BASE;
        Reply->partition_length = NTASI_DART_CLIENT_TABLE_IOVA_LENGTH;
        return Server->Ready ? NTASI_DART_CLIENT_OK
                             : NTASI_DART_CLIENT_ERR_NOT_READY;
    }

    /* Everything below manipulates the live domain. */
    if (!Server->Ready || Server->ClientL2 == NULL ||
        !Server->ClientL1Installed)
        return NTASI_DART_CLIENT_ERR_NOT_READY;

    switch (Request->header.opcode) {
    case NTASI_DART_CLIENT_OP_ACQUIRE: {
        struct ntasi_dart_wireless_client_token token;
        struct ntasi_dart_wireless_client_stats stats;

        status = AppleDartClientSlotForRid(Request->rid, &slot);
        if (status != NTASI_DART_CLIENT_OK)
            return status;
        if (Server->Clients[slot].Acquired)
            return NTASI_DART_WIRELESS_ERR_DUPLICATE;

        RtlZeroMemory(&token, sizeof(token));
        status = ntasi_dart_wireless_acquire_client(
            &Server->Core, Request->rid, Request->sid, &token);
        if (status != NTASI_DART_WIRELESS_OK)
            return status;
        RtlZeroMemory(&stats, sizeof(stats));
        status = ntasi_dart_wireless_get_client_stats(&Server->Core, token,
                                                      &stats);
        if (status != NTASI_DART_WIRELESS_OK) {
            (void)ntasi_dart_wireless_release_client(&Server->Core, token);
            return status;
        }

        Server->Clients[slot].Token = token;
        Server->Clients[slot].Acquired = TRUE;
        Server->Clients[slot].Rid = Request->rid;
        /*
         * Report the USABLE sub-range, not the raw partition: the core keeps a
         * guard page at each end (AppleDartWirelessCore.c partitions[]), and a
         * client that validated against the raw partition would accept an IOVA
         * the provider would never actually hand out. Telling it the usable
         * window makes the client's own containment check exact.
         */
        Server->Clients[slot].PartitionBase = stats.usable_base;
        Server->Clients[slot].PartitionLength = stats.usable_length;
        Reply->token = token.opaque;
        Reply->partition_base = stats.usable_base;
        Reply->partition_length = stats.usable_length;
        DARTSRV_LOG(DPFLTR_INFO_LEVEL,
                    "client acquired rid=0x%x sid=%u usable=[0x%llx,+0x%llx)\n",
                    Request->rid, Request->sid,
                    (unsigned long long)stats.usable_base,
                    (unsigned long long)stats.usable_length);
        return NTASI_DART_CLIENT_OK;
    }

    case NTASI_DART_CLIENT_OP_RELEASE:
        status = AppleDartClientSlotForToken(Server, Request->token, &slot);
        if (status != NTASI_DART_CLIENT_OK)
            return status;
        DARTSRV_LOG(DPFLTR_INFO_LEVEL,
                    "client release rid=0x%x with %lu live mapping(s)\n",
                    Server->Clients[slot].Rid,
                    Server->Clients[slot].HandleCount);
        AppleDartClientReleaseSlot(Server, slot);
        return NTASI_DART_CLIENT_OK;

    case NTASI_DART_CLIENT_OP_MAP: {
        uint64_t iova = 0;

        status = AppleDartClientSlotForToken(Server, Request->token, &slot);
        if (status != NTASI_DART_CLIENT_OK)
            return status;
        status = AppleDartClientMap(Server, slot, Request->physical_address,
                                    Request->length, Request->flags, &iova);
        if (status != NTASI_DART_CLIENT_OK)
            return status;
        Reply->iova = iova;
        Reply->length = Request->length;
        Reply->partition_base = Server->Clients[slot].PartitionBase;
        Reply->partition_length = Server->Clients[slot].PartitionLength;
        DARTSRV_LOG(DPFLTR_INFO_LEVEL,
                    "map rid=0x%x pa=0x%llx -> iova=0x%llx len=0x%llx "
                    "flags=0x%x\n",
                    Server->Clients[slot].Rid,
                    (unsigned long long)Request->physical_address,
                    (unsigned long long)iova,
                    (unsigned long long)Request->length, Request->flags);
        return NTASI_DART_CLIENT_OK;
    }

    case NTASI_DART_CLIENT_OP_UNMAP:
        status = AppleDartClientSlotForToken(Server, Request->token, &slot);
        if (status != NTASI_DART_CLIENT_OK)
            return status;
        status = AppleDartClientUnmap(Server, slot, Request->iova,
                                      Request->length);
        if (status != NTASI_DART_CLIENT_OK)
            return status;
        Reply->iova = Request->iova;
        Reply->length = Request->length;
        return NTASI_DART_CLIENT_OK;

    case NTASI_DART_CLIENT_OP_QUERY_STATS: {
        struct ntasi_dart_wireless_client_stats stats;

        status = AppleDartClientSlotForToken(Server, Request->token, &slot);
        if (status != NTASI_DART_CLIENT_OK)
            return status;
        RtlZeroMemory(&stats, sizeof(stats));
        status = ntasi_dart_wireless_get_client_stats(
            &Server->Core, Server->Clients[slot].Token, &stats);
        if (status != NTASI_DART_WIRELESS_OK)
            return status;
        Reply->partition_base = stats.usable_base;
        Reply->partition_length = stats.usable_length;
        Reply->reserved_bytes = stats.reserved_bytes;
        Reply->published_bytes = stats.published_bytes;
        Reply->free_bytes = stats.free_bytes;
        Reply->live_allocations = (uint32_t)stats.live_allocations;
        return NTASI_DART_CLIENT_OK;
    }

    default:
        return NTASI_DART_CLIENT_ERR_OPCODE;
    }
}

static NTSTATUS
AppleDartClientServerRestoreL1Locked(PAPPLE_DART_CLIENT_SERVER Server,
                                     BOOLEAN CheckHardwareEvenIfL1Intact);

VOID
AppleDartClientEvtInternalIoctl(WDFQUEUE Queue, WDFREQUEST Request,
                                size_t OutputBufferLength,
                                size_t InputBufferLength, ULONG IoControlCode)
{
    PAPPLE_DART_DEVICE_CONTEXT deviceContext =
        AppleDartGetContext(WdfIoQueueGetDevice(Queue));
    PAPPLE_DART_CLIENT_SERVER server = &deviceContext->ClientServer;
    struct ntasi_dart_client_request *request = NULL;
    struct ntasi_dart_client_reply *reply = NULL;
    struct ntasi_dart_client_request requestCopy;
    struct ntasi_dart_client_reply replyLocal;
    NTSTATUS status;
    int coreStatus;

    /*
     * Breadcrumb FIRST, before any test. The record's whole diagnostic value
     * rests on being able to say "the handler ran and refused" versus "the
     * handler never ran": a client that receives STATUS_INVALID_DEVICE_REQUEST
     * while IoctlEntries is still zero was refused by the framework, not by
     * this code, and no amount of RejectCount inspection would ever show that.
     * Two plain stores; they cannot fail and they change no control flow.
     */
    server->IoctlEntries++;
    server->LastIoControlCode = IoControlCode;
    server->TelemetryGeneration++;

    if (IoControlCode != IOCTL_NTASI_DART_CLIENT_REQUEST) {
        server->RejectCount++;
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "control code 0x%08lx rejected; this provider serves only "
                    "0x%08lx\n",
                    IoControlCode,
                    (ULONG)IOCTL_NTASI_DART_CLIENT_REQUEST);
        AppleDartClientPublishTelemetry(server);
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*request),
                                          (PVOID *)&request, NULL);
    if (!NT_SUCCESS(status)) {
        server->RejectCount++;
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "input buffer unavailable (%Iu bytes offered): 0x%08lx\n",
                    InputBufferLength, status);
        WdfRequestComplete(Request, status);
        return;
    }
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*reply),
                                           (PVOID *)&reply, NULL);
    if (!NT_SUCCESS(status)) {
        server->RejectCount++;
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "output buffer unavailable (%Iu bytes offered): 0x%08lx\n",
                    OutputBufferLength, status);
        WdfRequestComplete(Request, status);
        return;
    }

    /*
     * Copy the request out of the shared buffer before validating it, so no
     * field can be re-read (and therefore change) between the validation and
     * the use. The caller is a kernel driver rather than user mode, so this is
     * defence in depth rather than a required mitigation -- but a
     * validate-then-reread pattern is wrong regardless of who the caller is.
     */
    RtlCopyMemory(&requestCopy, request, sizeof(requestCopy));

    coreStatus = ntasi_dart_client_validate_request(&requestCopy,
                                                     sizeof(requestCopy));
    if (coreStatus != NTASI_DART_CLIENT_OK) {
        PCSTR reason = ntasi_dart_client_status_text(coreStatus);

        UNREFERENCED_PARAMETER(reason);
        server->RejectCount++;
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "malformed request opcode=%u rejected: %s (status=%d)\n",
                    requestCopy.header.opcode, reason, coreStatus);
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    server->LastOpcode = requestCopy.header.opcode;

    WdfWaitLockAcquire(server->Lock, NULL);
    /* If a PCIe wireless endpoint resumed from S4 before ACPI\NTAS0011 ran
     * EvtDeviceD0Entry, m1n1's cold boot wiped L1[16] and ClientL2 to zero.
     * Restore DART registers + L1[16] + ColdCleared state on demand under the
     * provider lock before servicing RELEASE/UNMAP/ACQUIRE/MAP. */
    if (server->Ready && server->ClientL1Installed && server->L1 != NULL &&
        server->ExpectedL1Entry != 0 &&
        server->L1[NTASI_DART_CLIENT_TABLE_L1_INDEX] !=
            server->ExpectedL1Entry) {
        (VOID)AppleDartClientServerRestoreL1Locked(server, FALSE);
    }
    coreStatus = AppleDartClientDispatch(server, &requestCopy, &replyLocal);
    /*
     * Record the ACQUIRE outcome here rather than inside the dispatcher: the
     * ACQUIRE case returns from six different places, and an acquire that
     * FAILED leaves no Clients[] slot behind to inspect afterwards -- which is
     * precisely the case being diagnosed. One site, every outcome.
     */
    if (requestCopy.header.opcode == NTASI_DART_CLIENT_OP_ACQUIRE) {
        ULONG outcomeSlot = 0;

        if (AppleDartClientSlotForRid(requestCopy.rid, &outcomeSlot) ==
            NTASI_DART_CLIENT_OK) {
            server->AcquireOutcome[outcomeSlot].Rid = requestCopy.rid;
            server->AcquireOutcome[outcomeSlot].LastStatus =
                (int32_t)coreStatus;
            server->AcquireOutcome[outcomeSlot].Attempts++;
        }
    }
    WdfWaitLockRelease(server->Lock);

    /*
     * Publish on ACQUIRE and RELEASE only. MAP/UNMAP are the fast path and
     * must never touch the registry; the bring-up questions this record
     * answers are all settled by the time the first MAP is issued.
     */
    if (requestCopy.header.opcode == NTASI_DART_CLIENT_OP_ACQUIRE ||
        requestCopy.header.opcode == NTASI_DART_CLIENT_OP_RELEASE)
        AppleDartClientPublishTelemetry(server);

    replyLocal.core_status = coreStatus;
    if (coreStatus != NTASI_DART_CLIENT_OK) {
        PCSTR reason = ntasi_dart_client_status_text(coreStatus);

        UNREFERENCED_PARAMETER(reason);
        server->RejectCount++;
        DARTSRV_LOG(DPFLTR_WARNING_LEVEL,
                    "opcode=%u refused: %s (status=%d)\n",
                    requestCopy.header.opcode, reason, coreStatus);
    }
    RtlCopyMemory(reply, &replyLocal, sizeof(replyLocal));
    /*
     * A well-formed request that the provider refused still completes with
     * STATUS_SUCCESS and a populated reply: the client needs the specific
     * core_status to log and to decide with. Only a malformed or unroutable
     * request fails the IRP itself.
     */
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS,
                                      sizeof(replyLocal));
}

/* ==========================================================================
 * Lifecycle
 * ========================================================================== */

NTSTATUS
AppleDartClientServerCreate(PAPPLE_DART_CLIENT_SERVER Server,
                            WDFDEVICE Device)
{
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    RtlZeroMemory(Server, sizeof(*Server));
    Server->Device = Device;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    status = WdfWaitLockCreate(&attributes, &Server->Lock);
    if (!NT_SUCCESS(status)) {
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL, "WdfWaitLockCreate failed 0x%08lx\n",
                    status);
        return status;
    }

    /*
     * Sequential dispatch at passive level: one provider operation at a time
     * (the shared SID-1 domain has exactly one page table and one TLB, so
     * there is nothing to gain from parallelism), and passive level because
     * the flush poll stalls and because WdfWaitLock requires it.
     */
    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchSequential);
    queueConfig.EvtIoInternalDeviceControl = AppleDartClientEvtInternalIoctl;
    queueConfig.PowerManaged = WdfFalse;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(Device, &queueConfig, &attributes,
                              &Server->Queue);
    if (!NT_SUCCESS(status)) {
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL, "WdfIoQueueCreate failed 0x%08lx\n",
                    status);
        return status;
    }

    /*
     * ------------------------------------------------------------------
     * ROUTE IRP_MJ_INTERNAL_DEVICE_CONTROL TO THAT QUEUE.
     * ------------------------------------------------------------------
     *
     * Creating a queue with a callback registered on it does NOT make the
     * framework deliver anything to it. A queue that is neither the device's
     * default queue nor named by WdfDeviceConfigureRequestDispatching receives
     * requests only from WdfRequestForwardToIoQueue -- and nothing forwards
     * here. Without this call every IRP_MJ_INTERNAL_DEVICE_CONTROL is
     * completed by FxPkgIo with STATUS_INVALID_DEVICE_REQUEST (0xC0000010)
     * *before dispatch*, so AppleDartClientEvtInternalIoctl never runs, both
     * radios fail their DART acquire with exactly that status, and the devnode
     * still reports itself perfectly healthy (ProblemCode 0, DevNodeStatus
     * 0x0180000A). That was the bug, measured on J414s: the Wi-Fi client
     * reached its DART_CLIENT_ACQUIRED stage, got 0xC0000010, and the
     * provider's RejectCount stayed 0 because the in-handler control-code test
     * was never reached.
     *
     * WHY THIS AND NOT WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE.
     *
     * Both fix the symptom; this device has exactly one queue and no other
     * dispatch target (EvtDeviceAdd registers only PrepareHardware and
     * ReleaseHardware; there is no EvtIoDeviceControl, no read/write handler,
     * and no file-object callbacks), so making this the default queue would
     * work too. It is rejected for two reasons:
     *
     *   1. An explicit, status-returning call is CHECKABLE. The defect being
     *      fixed was a silent omission -- no failure, no log, no problem code,
     *      nothing to read. WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE is just as
     *      silent if it is ever reverted, or if a second queue is later made
     *      the default and this one quietly stops being it. This call has an
     *      NTSTATUS, and that NTSTATUS is recorded in the start-telemetry
     *      record (client_dispatch_status / client_dispatch_marker), so "the
     *      provider has no route for internal IOCTLs" becomes a fact the
     *      offline decoder prints rather than a state that has to be inferred
     *      from the absence of counters.
     *   2. It is the NARROWEST routing that satisfies the requirement. This
     *      provider is the only code in the tree allowed to write the DART's
     *      page tables; it accepts exactly one request type from exactly two
     *      kernel clients (Wi-Fi RID 0x100, Bluetooth RID 0x101), both of
     *      which open the device interface by name and call
     *      WdfIoTargetSendInternalIoctlSynchronously. A default queue is a
     *      catch-all: every request type WDF does not otherwise route lands
     *      there, so a handler added later for some other purpose silently
     *      inherits traffic nobody validated. Naming the one type keeps
     *      everything else exactly where it is today -- completed by the
     *      framework with STATUS_INVALID_DEVICE_REQUEST -- by construction
     *      rather than by coincidence.
     *
     * Create/cleanup/close are unaffected either way: the framework handles
     * them itself unless a queue is explicitly configured for them, which is
     * why WdfIoTargetOpen already succeeds today against a provider that
     * cannot service a single IOCTL.
     *
     * A FAILURE HERE IS RECORDED, NOT PROPAGATED. Returning it would fail
     * EvtDeviceAdd, and a device that never gets created can never write the
     * telemetry record that would say why -- which would put us straight back
     * to inferring the cause from a devnode problem code. The DART's other
     * start-time work (handoff validation, inherited-domain adoption, arming
     * the SID-1 client window) is unaffected by the route and must keep
     * running so its live-silicon checks still report. The provider is useless
     * without the route, so the failure is logged at ERROR and both the marker
     * and the raw status go into the record.
     */
    status = WdfDeviceConfigureRequestDispatching(
        Device, Server->Queue, WdfRequestTypeDeviceControlInternal);
    Server->InternalIoctlDispatchStatus = status;
    Server->InternalIoctlDispatchConfigured = NT_SUCCESS(status) ? TRUE : FALSE;
    if (!NT_SUCCESS(status)) {
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "WdfDeviceConfigureRequestDispatching(INTERNAL_DEVICE_"
                    "CONTROL) failed 0x%08lx; the provider has NO route for "
                    "client IOCTLs and every acquire will be completed by the "
                    "framework with STATUS_INVALID_DEVICE_REQUEST\n",
                    status);
    } else {
        DARTSRV_LOG(DPFLTR_INFO_LEVEL, "%s",
                    "IRP_MJ_INTERNAL_DEVICE_CONTROL is routed to the provider "
                    "queue\n");
    }

    status = WdfDeviceCreateDeviceInterface(
        Device, &AppleDartClientInterfaceGuid, NULL);
    if (!NT_SUCCESS(status)) {
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "WdfDeviceCreateDeviceInterface failed 0x%08lx; wireless "
                    "endpoint drivers will not find a DART provider\n",
                    status);
        return status;
    }
    Server->InterfacePublished = TRUE;
    DARTSRV_LOG(DPFLTR_INFO_LEVEL, "%s",
                "DART client interface published (ABI v1); requests are "
                "refused with ERR_NOT_READY until the inherited SID-1 domain "
                "validates\n");
    return STATUS_SUCCESS;
}

NTSTATUS
AppleDartClientServerStart(PAPPLE_DART_CLIENT_SERVER Server,
                           volatile ULONG *DartRegisters,
                           ULONG DartRegisterLength, PUCHAR CarveoutBase,
                           ULONG CarveoutLength, uint64_t CarveoutPhysical)
{
    uint64_t l1Entry = 0;
    int status;
    NTSTATUS ntStatus = STATUS_SUCCESS;

    if (DartRegisters == NULL || CarveoutBase == NULL ||
        CarveoutLength < APPLE_DART_J414S_PT_CARVEOUT_LENGTH)
        return STATUS_INVALID_PARAMETER;

    WdfWaitLockAcquire(Server->Lock, NULL);

    Server->DartRegisters = DartRegisters;
    Server->DartRegisterLength = DartRegisterLength;
    Server->L1 = (uint64_t *)(CarveoutBase + APPLE_DART_J414S_PT_L1_OFFSET);
    Server->ClientL2 =
        (uint64_t *)(CarveoutBase + APPLE_DART_J414S_PT_CLIENT_L2_OFFSET);
    Server->ClientL2Physical =
        CarveoutPhysical + APPLE_DART_J414S_PT_CLIENT_L2_OFFSET;
    RtlZeroMemory(Server->Clients, sizeof(Server->Clients));
    Server->MapCount = 0;
    Server->UnmapCount = 0;
    Server->FlushCount = 0;

    /*
     * The client L2 page must still be exactly as m1n1 left it. The caller has
     * already proved this via ntasi_dart_runtime_validate_inherited_deny_all(),
     * but re-checking here means this module can never be the one that trusts
     * an unverified table -- and it also catches a second Start() without an
     * intervening Stop().
     */
    status = ntasi_dart_client_table_is_pristine(Server->ClientL2);
    if (status != NTASI_DART_CLIENT_TABLE_OK) {
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "client L2 page is not pristine (status=%d, %Iu live "
                    "entries); refusing to arm the provider\n",
                    status,
                    ntasi_dart_client_table_live_entries(Server->ClientL2));
        ntStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }
    if (Server->L1[NTASI_DART_CLIENT_TABLE_L1_INDEX] != 0) {
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "inherited L1[%u] is already 0x%llx, not zero; the handoff "
                    "does not match the ABI and the client window may already "
                    "be mapped by someone else\n",
                    NTASI_DART_CLIENT_TABLE_L1_INDEX,
                    (unsigned long long)
                        Server->L1[NTASI_DART_CLIENT_TABLE_L1_INDEX]);
        ntStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    status = ntasi_dart_wireless_init(&Server->Core, Server->Allocations,
                                      APPLE_DART_CLIENT_MAX_ALLOCATIONS,
                                      Server->PageBitmap);
    if (status != NTASI_DART_WIRELESS_OK) {
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "ntasi_dart_wireless_init failed status=%d\n", status);
        ntStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    status = ntasi_dart_client_table_l1_entry(Server->ClientL2Physical,
                                              &l1Entry);
    if (status != NTASI_DART_CLIENT_TABLE_OK) {
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "cannot encode the client L1 entry for L2 pa=0x%llx "
                    "(status=%d)\n",
                    (unsigned long long)Server->ClientL2Physical, status);
        ntStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    /*
     * Publishing the L1 pointer with an all-zero L2 behind it adds no
     * translatable IOVA whatsoever: it makes 2048 invalid entries reachable by
     * the walker. Doing it here rather than lazily at the first MAP keeps the
     * only L1 write outside the mapping fast path, and keeps the deny-all
     * guarantee auditable -- after this call the set of translatable IOVAs is
     * still exactly {0xfffff000}.
     */
    Server->L1[NTASI_DART_CLIENT_TABLE_L1_INDEX] = l1Entry;
    KeMemoryBarrier();
    status = AppleDartClientFlushSid1(Server);
    if (status != NTASI_DART_CLIENT_OK) {
        Server->L1[NTASI_DART_CLIENT_TABLE_L1_INDEX] = 0;
        KeMemoryBarrier();
        (void)AppleDartClientFlushSid1(Server);
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                    "SID-1 flush failed (status=%d) while installing the "
                    "client L1 entry; rolled back\n",
                    status);
        ntStatus = STATUS_IO_DEVICE_ERROR;
        goto Exit;
    }

    Server->ExpectedL1Entry = l1Entry;
    Server->ClientL1Installed = TRUE;
    Server->Ready = TRUE;
    DARTSRV_LOG(DPFLTR_INFO_LEVEL,
                "provider armed: client L2 pa=0x%llx installed at L1[%u], "
                "window [0x%llx,+0x%llx), still zero translatable client "
                "IOVAs\n",
                (unsigned long long)Server->ClientL2Physical,
                NTASI_DART_CLIENT_TABLE_L1_INDEX,
                (unsigned long long)NTASI_DART_CLIENT_TABLE_IOVA_BASE,
                (unsigned long long)NTASI_DART_CLIENT_TABLE_IOVA_LENGTH);

Exit:
    if (!NT_SUCCESS(ntStatus)) {
        Server->Ready = FALSE;
        Server->ClientL1Installed = FALSE;
        Server->ExpectedL1Entry = 0;
        Server->DartRegisters = NULL;
        Server->L1 = NULL;
        Server->ClientL2 = NULL;
    }
    WdfWaitLockRelease(Server->Lock);
    return ntStatus;
}

NTSTATUS
AppleDartClientServerStop(PAPPLE_DART_CLIENT_SERVER Server)
{
    NTSTATUS ntStatus = STATUS_SUCCESS;
    ULONG slot;

    if (Server->Lock == NULL)
        return STATUS_SUCCESS;

    WdfWaitLockAcquire(Server->Lock, NULL);

    /* Stop accepting new work first, so nothing races the teardown. */
    Server->Ready = FALSE;

    for (slot = 0; slot < ARRAYSIZE(Server->Clients); slot++) {
        if (Server->Clients[slot].Acquired ||
            Server->Clients[slot].HandleCount != 0)
            AppleDartClientReleaseSlot(Server, slot);
    }

    if (Server->ClientL1Installed && Server->L1 != NULL) {
        Server->L1[NTASI_DART_CLIENT_TABLE_L1_INDEX] = 0;
        KeMemoryBarrier();
        if (AppleDartClientFlushSid1(Server) != NTASI_DART_CLIENT_OK)
            ntStatus = STATUS_IO_DEVICE_ERROR;
        Server->ClientL1Installed = FALSE;
    }

    /*
     * Prove the carveout really is back to its pristine handoff state. If it
     * is not, say so loudly: the next PrepareHardware will fail its L1 CRC or
     * deny-all check, and the reason must be attributable to this teardown
     * rather than looking like a corrupted m1n1 handoff.
     */
    if (Server->ClientL2 != NULL) {
        int status = ntasi_dart_client_table_is_pristine(Server->ClientL2);

        if (status != NTASI_DART_CLIENT_TABLE_OK) {
            DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                        "client L2 page is NOT pristine after teardown (%Iu "
                        "live entries); a later PrepareHardware will reject "
                        "this carveout and the cause is this driver, not the "
                        "m1n1 handoff\n",
                        ntasi_dart_client_table_live_entries(
                            Server->ClientL2));
            ntStatus = STATUS_DEVICE_DATA_ERROR;
        }
    }
    if (Server->L1 != NULL &&
        Server->L1[NTASI_DART_CLIENT_TABLE_L1_INDEX] != 0) {
        DARTSRV_LOG(DPFLTR_ERROR_LEVEL, "%s",
                    "L1 client entry survived teardown; carveout is not "
                    "pristine\n");
        ntStatus = STATUS_DEVICE_DATA_ERROR;
    }

    DARTSRV_LOG(DPFLTR_INFO_LEVEL,
                "provider stopped: maps=%lu unmaps=%lu flushes=%lu "
                "rejects=%lu\n",
                Server->MapCount, Server->UnmapCount, Server->FlushCount,
                Server->RejectCount);

    Server->DartRegisters = NULL;
    Server->DartRegisterLength = 0;
    Server->L1 = NULL;
    Server->ClientL2 = NULL;
    Server->ClientL2Physical = 0;
    Server->ExpectedL1Entry = 0;

    WdfWaitLockRelease(Server->Lock);
    return ntStatus;
}

VOID
AppleDartClientServerSetHardwareRestoreCallback(
    PAPPLE_DART_CLIENT_SERVER Server,
    APPLE_DART_ENSURE_HARDWARE_READY_FN Callback,
    PVOID Context)
{
    if (Server == NULL)
        return;
    Server->EnsureHardwareReady = Callback;
    Server->HardwareContext = Context;
}

static NTSTATUS
AppleDartClientServerRestoreL1Locked(PAPPLE_DART_CLIENT_SERVER Server,
                                     BOOLEAN CheckHardwareEvenIfL1Intact)
{
    uint64_t l1Entry = 0;
    BOOLEAN l1Wiped;
    NTSTATUS ntStatus = STATUS_SUCCESS;
    int status;

    if (!Server->Ready || !Server->ClientL1Installed ||
        Server->L1 == NULL || Server->ClientL2 == NULL ||
        Server->ClientL2Physical == 0) {
        return STATUS_SUCCESS;
    }

    l1Entry = Server->ExpectedL1Entry;
    if (l1Entry == 0) {
        status = ntasi_dart_client_table_l1_entry(Server->ClientL2Physical,
                                                  &l1Entry);
        if (status != NTASI_DART_CLIENT_TABLE_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        Server->ExpectedL1Entry = l1Entry;
    }

    l1Wiped = (Server->L1[NTASI_DART_CLIENT_TABLE_L1_INDEX] != l1Entry)
                  ? TRUE
                  : FALSE;

    if ((l1Wiped || CheckHardwareEvenIfL1Intact) &&
        Server->EnsureHardwareReady != NULL) {
        Server->EnsureHardwareReady(Server->HardwareContext);
    }

    if (l1Wiped) {
        ULONG slot;

        DARTSRV_LOG(DPFLTR_INFO_LEVEL,
                    "S4 cold resume: carveout L1[%u] was 0x%llx (expected "
                    "0x%llx); clearing ClientL2, marking pre-S4 handles "
                    "cold-cleared, restoring L1 and flushing SID 1\n",
                    NTASI_DART_CLIENT_TABLE_L1_INDEX,
                    (unsigned long long)
                        Server->L1[NTASI_DART_CLIENT_TABLE_L1_INDEX],
                    (unsigned long long)l1Entry);
        RtlZeroMemory(Server->ClientL2,
                      NTASI_DART_CLIENT_TABLE_ENTRIES * sizeof(uint64_t));
        KeMemoryBarrier();
        for (slot = 0; slot < ARRAYSIZE(Server->Clients); slot++) {
            ULONG idx;

            if (!Server->Clients[slot].Acquired)
                continue;
            for (idx = 0; idx < Server->Clients[slot].HandleCount; idx++)
                Server->Clients[slot].HandleColdCleared[idx] = TRUE;
        }
        Server->L1[NTASI_DART_CLIENT_TABLE_L1_INDEX] = l1Entry;
        KeMemoryBarrier();
        status = AppleDartClientFlushSid1(Server);
        if (status != NTASI_DART_CLIENT_OK) {
            DARTSRV_LOG(DPFLTR_ERROR_LEVEL,
                        "S4 cold resume: SID-1 flush failed (status=%d) after "
                        "restoring L1[%u]\n",
                        status, NTASI_DART_CLIENT_TABLE_L1_INDEX);
            ntStatus = STATUS_IO_DEVICE_ERROR;
        }
    }

    return ntStatus;
}

NTSTATUS
AppleDartClientServerRestoreL1(PAPPLE_DART_CLIENT_SERVER Server)
{
    NTSTATUS ntStatus;

    if (Server == NULL || Server->Lock == NULL)
        return STATUS_SUCCESS;

    WdfWaitLockAcquire(Server->Lock, NULL);
    ntStatus = AppleDartClientServerRestoreL1Locked(Server, TRUE);
    WdfWaitLockRelease(Server->Lock);
    return ntStatus;
}
