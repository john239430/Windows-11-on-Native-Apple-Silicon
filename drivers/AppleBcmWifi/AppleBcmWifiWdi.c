/* SPDX-License-Identifier: MIT */
/*
 * WDI command dispatch for the WiFiCx transport.
 *
 * Read AppleBcmWifiWdi.h first: it records where the TLV encoding comes from
 * (Microsoft's own WificxTLVGenParse.lib, linked, not transcribed), which
 * wlan/ model version pairs with WifiCx 1.2, and the M1/M3/M4 task lifecycle.
 *
 * IRQL DISCIPLINE -- the single most important constraint in this file
 * -------------------------------------------------------------------
 * EvtWifiDeviceSendCommand may run at up to DISPATCH_LEVEL. The only way to
 * reach the firmware is AppleBcmWifiHwIoctl, which is PASSIVE_LEVEL only (it
 * blocks on KeWaitForSingleObject for up to 2 s and may fall back to polling
 * the completion ring). Those two facts cannot be reconciled inline. So every
 * command that must talk to the chip is split:
 *
 *   - at dispatch time we parse, validate, and reserve the task slot, all of
 *     which is pure computation;
 *   - a WDFWORKITEM then runs the firmware half at PASSIVE_LEVEL. Task
 *     commands complete M3/M4 according to their lifecycle; property commands
 *     whose M3 is the only authoritative result (notably ADD_CIPHER_KEYS)
 *     complete M3 only after the firmware operation has actually finished.
 *
 * That ordering is not a shortcut. It is what the model asks for: the M3
 * answers "did the task start", and the M4 answers "how did it end".
 *
 * WHAT IS AND IS NOT IMPLEMENTED
 * ------------------------------
 * Implemented end to end: WDI_TASK_SCAN, WDI_TASK_DISCONNECT,
 * WDI_TASK_DOT11_RESET, WDI_TASK_SET_RADIO_STATE,
 * WDI_SET_ADAPTER_CONFIGURATION, and WDI_TASK_CONNECT for OPEN networks and
 * for WPA2-PSK/CCMP under the HOST-SUPPLICANT model (0.32.0.0): the connect
 * request carries selectors only, Windows runs the 4-way handshake itself,
 * and the derived keys arrive afterwards via WDI_SET_ADD_CIPHER_KEYS (29) --
 * the PTK and GTK as CCMP blobs and, on an 802.11w association, the IGTK as
 * a BIP blob (0.99.0.0). MFP is negotiated (station MFPCapable=1 with the
 * {RSNA_PSK, BIP} multicast-mgmt pair), so WPA2/WPA3-transition APs --
 * PSK+SAE AKMs, MFPC, BIP group-mgmt cipher -- are associable on their WPA2
 * half; without that advertisement WlanSvc's connection manager never
 * offered such a BSS to WDI_TASK_CONNECT at all ("the specific network is
 * not available", RSSI 255).
 *
 * WPA3-SAE and GCMP remain refused by name: SAE needs the WDI SAE-auth
 * exchange this driver does not implement (and device capabilities say so),
 * and GCMP-128 has no arm in the brcmfmac reference's cipher map.
 */

#include "AppleBcmWifi.h"

#include <wlan/2.0/TlvGeneratorParser.hpp>

#define WDI_LOG(_level, _format, ...)                                         \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_level), "AppleBcmWifi(wdi): " _format,   \
               __VA_ARGS__)

/* The escan payload does not fit in apple_bcm_wifi_iovar_op's 160-byte inline
 * payload, so the scan path builds into its own buffer. 1024 covers the
 * brcmf_escan_params_le head plus a full channel list plus four SSIDs. */
#define APPLE_BCM_WIFI_WDI_ESCAN_BUFFER 1024u

/* A synthesized beacon is a 24-byte 802.11 header, a 12-byte fixed body, and
 * the IE blob. brcmf_bss_info_le's ie_length is a UINT16, so this bound is
 * what the firmware can physically hand us. */
#define APPLE_BCM_WIFI_WDI_BEACON_BUFFER (36u + 65535u)

static NTSTATUS WdiQueueApplyCountry(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                     const char Alpha2[2]);

/* ==========================================================================
 * Naming helpers -- so a refusal is readable in a log without a decoder ring
 * ========================================================================== */

const char *
AppleBcmWifiWdiRefusalName(uint32_t Refusal)
{
    switch (Refusal) {
    case APPLE_BCM_WIFI_WDI_OK:
        return "ok";
    case APPLE_BCM_WIFI_WDI_UNIMPLEMENTED_MESSAGE:
        return "message-not-implemented";
    case APPLE_BCM_WIFI_WDI_FIRMWARE_NOT_READY:
        return "firmware-not-ready";
    case APPLE_BCM_WIFI_WDI_INPUT_TOO_SHORT:
        return "input-shorter-than-wdi-message-header";
    case APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED:
        return "tlv-parse-failed";
    case APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED:
        return "tlv-generate-failed";
    case APPLE_BCM_WIFI_WDI_OUTPUT_TOO_SHORT:
        return "output-buffer-too-short";
    case APPLE_BCM_WIFI_WDI_TASK_ALREADY_ACTIVE:
        return "task-already-active";
    case APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED:
        return "firmware-command-failed";
    case APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS:
        return "unsupported-parameters";
    case APPLE_BCM_WIFI_WDI_INDICATION_ALLOC_FAILED:
        return "indication-allocation-failed";
    case APPLE_BCM_WIFI_WDI_WRONG_IRQL:
        return "wrong-irql";
    case APPLE_BCM_WIFI_WDI_SECURITY_NOT_SUPPORTED:
        return "security-mode-needs-host-supplicant-keys";
    default:
        return "unknown-refusal";
    }
}

const char *
AppleBcmWifiWdiMessageName(uint16_t MessageId)
{
    switch (MessageId) {
    case WDI_TASK_SCAN:
        return "WDI_TASK_SCAN";
    case WDI_TASK_CONNECT:
        return "WDI_TASK_CONNECT";
    case WDI_TASK_DISCONNECT:
        return "WDI_TASK_DISCONNECT";
    case WDI_TASK_DOT11_RESET:
        return "WDI_TASK_DOT11_RESET";
    case WDI_TASK_SET_RADIO_STATE:
        return "WDI_TASK_SET_RADIO_STATE";
    case WDI_SET_ADAPTER_CONFIGURATION:
        return "WDI_SET_ADAPTER_CONFIGURATION";
    case WDI_ABORT_TASK:
        return "WDI_ABORT_TASK";
    case WDI_GET_BSS_ENTRY_LIST:
        return "WDI_GET_BSS_ENTRY_LIST";
    case WDI_SET_ADD_CIPHER_KEYS:
        return "WDI_SET_ADD_CIPHER_KEYS";
    case WDI_SET_DELETE_CIPHER_KEYS:
        return "WDI_SET_DELETE_CIPHER_KEYS";
    case WDI_SET_DEFAULT_KEY_ID:
        return "WDI_SET_DEFAULT_KEY_ID";
    case WDI_GET_STATISTICS:
        return "WDI_GET_STATISTICS";
    case WDI_SET_RECEIVE_PACKET_FILTER:
        return "WDI_SET_RECEIVE_PACKET_FILTER";
    case WDI_SET_CONNECTION_QUALITY:
        return "WDI_SET_CONNECTION_QUALITY";
    case WDI_SET_PRIVACY_EXEMPTION_LIST:
        return "WDI_SET_PRIVACY_EXEMPTION_LIST";
    case WDI_SET_LOCATION_PRIVACY:
        return "WDI_SET_LOCATION_PRIVACY";
    case WDI_TASK_OPEN:
        return "WDI_TASK_OPEN";
    case WDI_TASK_CLOSE:
        return "WDI_TASK_CLOSE";
    default:
        return NULL;
    }
}

static VOID
WdiRecordRefusal(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, UINT16 MessageId,
                 enum apple_bcm_wifi_wdi_refusal Refusal)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    const char *name = AppleBcmWifiWdiMessageName(MessageId);

    wdi->LastRefusal = (uint32_t)Refusal;
    wdi->LastRefusedMessageId = MessageId;
    wdi->CommandsRefused++;
    /* v52 trace: mirror into the persisted record + wake the poll timer to
     * write it, so the exact refused command survives to the next read. */
    Context->StartTelemetry.wdi_commands_refused = wdi->CommandsRefused;
    Context->StartTelemetry.wdi_last_refused_message_id = wdi->LastRefusedMessageId;
    /*
     * v66 refusal ring: the single last-refused id hides WHICH commands
     * WiFiCx asked for and we denied during a connect -- the exact question
     * for the media/RX gate. Record every refused id into an 8-deep ring so
     * the post-association command WiFiCx needs (and we don't serve) is named
     * in the next telemetry read rather than inferred.
     */
    {
        struct apple_bcm_wifi_start_telemetry_v1 *t = &Context->StartTelemetry;
        uint32_t slot = t->wdi_refused_head % 8u;
        t->wdi_refused_ring[slot] = MessageId;
        t->wdi_refused_head = (t->wdi_refused_head + 1u) % 8u;
    }
    (VOID)InterlockedExchange(&Context->WdiTraceDirty, 1);
    WDI_LOG(DPFLTR_WARNING_LEVEL,
            "refusing %s (id=%u): %s\n", name != NULL ? name : "unknown-message",
            MessageId, AppleBcmWifiWdiRefusalName((uint32_t)Refusal));
}

/* ==========================================================================
 * TLV context
 *
 * PeerVersion is what the library consults to choose between the versioned
 * container shapes the model declares (versionAdded/versionRemoved in
 * WiFiCxModel.xml). Getting it wrong does not fail loudly -- it silently
 * encodes an older or newer container -- so it is taken from
 * WifiDeviceGetOsWdiVersion and never invented.
 * ========================================================================== */

static VOID
WdiMakeTlvContext(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, TLV_CONTEXT *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));
    Out->PeerVersion = Context->Wdi.PeerVersion;
    /* AllocationContext is ignored by our operator new (AppleBcmWifiWdiAlloc.cpp);
     * it exists for wdiwifi.sys to charge allocations to an NDIS handle. */
    Out->AllocationContext = 0;
}

/* ==========================================================================
 * Indications
 *
 * Every indication is a WDFMEMORY holding WDI_MESSAGE_HEADER + TLV blob. For
 * the completion indications the WiFiCx model declares the parameter type as
 * EmptyMessageStructureType (WDI_INDICATION_SCAN_COMPLETE_PARAMETERS,
 * ..._CONNECT_COMPLETE_..., ..._DISCONNECT_COMPLETE_..., and
 * ..._DOT11_RESET_COMPLETE_... are all typedefs of it in TlvGenerated_.hpp),
 * so those carry no TLVs at all and the result travels in header.Status.
 * ========================================================================== */

static VOID
WdiFillHeader(WDI_MESSAGE_HEADER *Header, UINT16 PortId, UINT32 TransactionId,
              NDIS_STATUS Status)
{
    RtlZeroMemory(Header, sizeof(*Header));
    Header->PortId = PortId;
    Header->Reserved = 0;
    Header->Status = Status;
    Header->TransactionId = TransactionId;
    Header->IhvSpecificId = 0;
}

/*
 * Send an indication whose entire content is the header.
 *
 * TransactionId semantics: a task-completion indication (M4) must quote the
 * M1's TransactionId; anything unsolicited must use
 * WDI_TRANSACTION_ID_UNSOLICIT (0). Callers pass whichever applies; this
 * function does not guess.
 *
 * THE ONE DELIBERATE JUDGEMENT CALL IN THIS FILE, FLAGGED SO IT IS CHEAP TO
 * REVERSE. What MessageId does an M4 carry -- the task command id, or the
 * matching completion-indication id? The two sources disagree:
 *
 *   - the WifiDeviceReceiveIndication DDI page says "set this value to the
 *     command message ID that the driver obtained from a previous call to
 *     WifiRequestGetMessageId", i.e. WDI_TASK_SCAN (4);
 *   - the header says an indication's id comes from the NDIS_STATUS code
 *     (dot11wificxintf.h, WDI_INDICATION_PREFIX 0x40050000), and defines a
 *     distinct WDI_INDICATION_SCAN_COMPLETE (60), WDI_INDICATION_CONNECT_COMPLETE
 *     (64) and WDI_INDICATION_DISCONNECT_COMPLETE (21) that would otherwise be
 *     dead constants. The same doc page also says to pass "a WDI header that
 *     contains the same message ID", which is impossible -- WDI_MESSAGE_HEADER
 *     has no MessageId field -- so that page is demonstrably loose here.
 *
 * This driver sends the INDICATION ids, because unsolicited indications have
 * no command to borrow an id from and must use them regardless, and a scheme
 * where completions alone are special is the less likely of the two.
 *
 * If a live bring-up shows the stack ignoring task completions, this is the
 * first thing to flip: change the three AppleBcmWifiWdiComplete* callers to
 * pass task.MessageId instead of the WDI_INDICATION_* constant. Nothing else
 * has to change.
 */
static NTSTATUS
WdiIndicateHeaderOnly(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, UINT16 MessageId,
                      UINT16 PortId, UINT32 TransactionId, NDIS_STATUS Status)
{
    WDFMEMORY memory = NULL;
    WDI_MESSAGE_HEADER *header = NULL;
    NTSTATUS status;

    status = WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES, NonPagedPoolNx,
                             APPLE_BCM_WIFI_POOL_TAG,
                             sizeof(WDI_MESSAGE_HEADER), &memory,
                             (PVOID *)&header);
    if (!NT_SUCCESS(status)) {
        WdiRecordRefusal(Context, MessageId,
                         APPLE_BCM_WIFI_WDI_INDICATION_ALLOC_FAILED);
        return status;
    }

    WdiFillHeader(header, PortId, TransactionId, Status);
    WifiDeviceReceiveIndication(Context->Device, MessageId, memory);
    Context->Wdi.IndicationsSent++;
    WdfObjectDelete(memory);
    WDI_LOG(DPFLTR_INFO_LEVEL,
            "indication id=%u port=0x%04x transaction=%u status=0x%08lx\n",
            MessageId, PortId, TransactionId, (ULONG)Status);
    return STATUS_SUCCESS;
}

/*
 * Send an indication whose payload was produced by Microsoft's TLV generator.
 *
 * The generator is asked to reserve sizeof(WDI_MESSAGE_HEADER) bytes at the
 * front of its own buffer; we then stamp the header into that reservation and
 * hand the whole thing over. This is exactly what ReservedHeaderLength is for,
 * and it is why no copy or second allocation is needed to prepend the header.
 * The buffer belongs to the library, so it must be released with
 * FreeGenerated() and cannot be handed to WDFMEMORY directly -- we copy once
 * into a WDFMEMORY because WifiDeviceReceiveIndication takes ownership of the
 * handle's lifetime semantics, not of a raw pointer.
 */
static NTSTATUS
WdiIndicateGenerated(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, UINT16 MessageId,
                     UINT16 PortId, UINT32 TransactionId, NDIS_STATUS Status,
                     UINT8 *GeneratedBuffer, ULONG GeneratedLength)
{
    WDFMEMORY memory = NULL;
    PVOID target = NULL;
    NTSTATUS status;

    if (GeneratedBuffer == NULL ||
        GeneratedLength < sizeof(WDI_MESSAGE_HEADER)) {
        WdiRecordRefusal(Context, MessageId,
                         APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED);
        return STATUS_INVALID_BUFFER_SIZE;
    }

    /* Stamp the header into the space the generator reserved for us. */
    WdiFillHeader((WDI_MESSAGE_HEADER *)GeneratedBuffer, PortId, TransactionId,
                  Status);

    status = WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES, NonPagedPoolNx,
                             APPLE_BCM_WIFI_POOL_TAG, GeneratedLength, &memory,
                             &target);
    if (!NT_SUCCESS(status)) {
        WdiRecordRefusal(Context, MessageId,
                         APPLE_BCM_WIFI_WDI_INDICATION_ALLOC_FAILED);
        return status;
    }
    RtlCopyMemory(target, GeneratedBuffer, GeneratedLength);

    WifiDeviceReceiveIndication(Context->Device, MessageId, memory);
    Context->Wdi.IndicationsSent++;
    WdfObjectDelete(memory);
    WDI_LOG(DPFLTR_INFO_LEVEL,
            "indication id=%u port=0x%04x transaction=%u bytes=%lu\n",
            MessageId, PortId, TransactionId, GeneratedLength);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * M3 completion helpers
 *
 * WifiRequestComplete's BytesWritten INCLUDES the WDI_MESSAGE_HEADER. Every
 * task in this driver has an EmptyMessageStructureType results type in the
 * WiFiCx model, so every M3 here is exactly sizeof(WDI_MESSAGE_HEADER) bytes.
 * ========================================================================== */

static VOID
WdiCompleteHeaderOnly(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                      WIFIREQUEST Request, PVOID Buffer, UINT OutputLength,
                      UINT16 PortId, UINT32 TransactionId,
                      NDIS_STATUS WifiStatus)
{
    if (Buffer == NULL || OutputLength < sizeof(WDI_MESSAGE_HEADER)) {
        /* Documented bytes-needed path: say how much is required and fail with
         * STATUS_BUFFER_OVERFLOW rather than truncating. */
        WifiRequestSetBytesNeeded(Request, (UINT)sizeof(WDI_MESSAGE_HEADER));
        WdiRecordRefusal(Context, 0, APPLE_BCM_WIFI_WDI_OUTPUT_TOO_SHORT);
        WifiRequestComplete(Request, STATUS_BUFFER_OVERFLOW, 0);
        return;
    }

    WdiFillHeader((WDI_MESSAGE_HEADER *)Buffer, PortId, TransactionId,
                  WifiStatus);
    WifiRequestComplete(Request, STATUS_SUCCESS,
                        (UINT)sizeof(WDI_MESSAGE_HEADER));
}

/*
 * Complete a property GET whose response payload was produced by the TLV
 * generator (0.110.0.0). The generator reserves header space exactly as the
 * indication path does; the stamped header + TLVs are copied into the
 * request's in/out buffer and the request completes with the full length.
 */
static VOID
WdiCompleteGenerated(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                     WIFIREQUEST Request, PVOID Buffer, UINT OutputLength,
                     UINT16 PortId, UINT32 TransactionId,
                     UINT8 *GeneratedBuffer, ULONG GeneratedLength)
{
    if (GeneratedBuffer == NULL ||
        GeneratedLength < sizeof(WDI_MESSAGE_HEADER)) {
        WdiRecordRefusal(Context, 0, APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED);
        WifiRequestComplete(Request, STATUS_UNSUCCESSFUL, 0);
        return;
    }
    if (Buffer == NULL || OutputLength < GeneratedLength) {
        WifiRequestSetBytesNeeded(Request, (UINT)GeneratedLength);
        WdiRecordRefusal(Context, 0, APPLE_BCM_WIFI_WDI_OUTPUT_TOO_SHORT);
        WifiRequestComplete(Request, STATUS_BUFFER_OVERFLOW, 0);
        return;
    }
    WdiFillHeader((WDI_MESSAGE_HEADER *)GeneratedBuffer, PortId,
                  TransactionId, NDIS_STATUS_SUCCESS);
    RtlCopyMemory(Buffer, GeneratedBuffer, GeneratedLength);
    WifiRequestComplete(Request, STATUS_SUCCESS, (UINT)GeneratedLength);
}

/* Refuse a command, but still give the caller a well-formed response header so
 * the failure is attributable on both status channels. */
static VOID
WdiRefuse(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WIFIREQUEST Request,
          UINT16 MessageId, PVOID Buffer, UINT OutputLength, UINT16 PortId,
          UINT32 TransactionId, enum apple_bcm_wifi_wdi_refusal Refusal,
          NTSTATUS NtStatus)
{
    WdiRecordRefusal(Context, MessageId, Refusal);

    if (Buffer != NULL && OutputLength >= sizeof(WDI_MESSAGE_HEADER)) {
        WdiFillHeader((WDI_MESSAGE_HEADER *)Buffer, PortId, TransactionId,
                      NDIS_STATUS_FAILURE);
        WifiRequestComplete(Request, NtStatus,
                            (UINT)sizeof(WDI_MESSAGE_HEADER));
        return;
    }
    WifiRequestComplete(Request, NtStatus, 0);
}

/* ==========================================================================
 * Task slots
 * ========================================================================== */

static BOOLEAN
WdiTaskClaim(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
             PAPPLE_BCM_WIFI_WDI_TASK Task, UINT16 MessageId, UINT16 PortId,
             UINT32 TransactionId, WIFIREQUEST Request)
{
    KIRQL irql;
    BOOLEAN claimed = FALSE;

    KeAcquireSpinLock(&Context->WdiLock, &irql);
    if (Task->MessageId == 0) {
        Task->MessageId = MessageId;
        Task->PortId = PortId;
        Task->TransactionId = TransactionId;
        Task->Request = Request;
        claimed = TRUE;
    }
    KeReleaseSpinLock(&Context->WdiLock, irql);
    return claimed;
}

/*
 * Release the slot and return what it held, atomically.
 *
 * ExpectedMessageId is not decoration: the connect slot is shared by CONNECT,
 * DISCONNECT and DOT11_RESET, and firmware events are not labelled with the
 * task that provoked them. Releasing unconditionally would let a link-down
 * arriving during a connect close a disconnect task that was never started,
 * and quote its transaction id back to the stack. Pass 0 to release whatever
 * is there.
 *
 * A zero MessageId in the returned copy means nothing matching was
 * outstanding, and the caller must not send an M4.
 */
static APPLE_BCM_WIFI_WDI_TASK
WdiTaskRelease(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
               PAPPLE_BCM_WIFI_WDI_TASK Task, UINT16 ExpectedMessageId)
{
    APPLE_BCM_WIFI_WDI_TASK previous;
    KIRQL irql;

    RtlZeroMemory(&previous, sizeof(previous));
    KeAcquireSpinLock(&Context->WdiLock, &irql);
    if (Task->MessageId != 0 &&
        (ExpectedMessageId == 0 || Task->MessageId == ExpectedMessageId)) {
        previous = *Task;
        Task->MessageId = 0;
        Task->PortId = 0;
        Task->TransactionId = 0;
        Task->Request = NULL;
    }
    KeReleaseSpinLock(&Context->WdiLock, irql);
    return previous;
}

/*
 * Complete the held M3 request for a deferred task (0.126.0.0), AFTER its
 * *_COMPLETE M4 indication has been sent -- keeping WiFiCx's per-transaction
 * completion node alive long enough to route the M4 and run the port->connected
 * transition. Re-fetches the request's in/out buffer (the dispatch's local copy
 * is long gone) and stamps the header-only result. No-op if the task held no
 * request (Request == NULL), e.g. a firmware-driven teardown with no
 * outstanding OS task, or the SCAN path which completes M3 inline.
 */
static VOID
WdiCompleteHeldTask(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                    const APPLE_BCM_WIFI_WDI_TASK *Task, NDIS_STATUS Status)
{
    PVOID buffer;
    UINT inputLength = 0;
    UINT outputLength = 0;

    if (Task->Request == NULL)
        return;
    buffer = WifiRequestGetInOutBuffer(Task->Request, &inputLength,
                                       &outputLength);
    WdiCompleteHeaderOnly(Context, Task->Request, buffer, outputLength,
                          Task->PortId, Task->TransactionId, Status);
}

/* ==========================================================================
 * SCAN
 * ========================================================================== */

/*
 * Translate the parsed WDI scan parameters into the portable escan request.
 * Everything here is pure computation on already-parsed data; no firmware
 * contact, so it is safe at DISPATCH_LEVEL.
 */
static VOID
WdiBuildScanRequest(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                    const WDI_SCAN_PARAMETERS *Parsed,
                    struct apple_bcm_wifi_scan_request *Request)
{
    uint32_t i;

    RtlZeroMemory(Request, sizeof(*Request));
    Request->sync_id = ++Context->Wdi.ScanSyncId;
    /* Active scan unless the caller asked for a specific BSSID only. WDI's
     * WDI_SCAN_PARAMETERS carries no explicit active/passive flag; brcmfmac
     * likewise always issues an active escan for a host-requested scan and
     * lets regulatory rules force passive per channel. */
    Request->active = 1;
    RtlCopyMemory(Request->bssid, Parsed->BSSID.Address,
                  sizeof(Request->bssid));

    for (i = 0; i < Parsed->SSIDList.ElementCount &&
                Request->ssid_count < APPLE_BCM_WIFI_SCAN_MAX_SSIDS;
         i++) {
        const struct ArrayOfElementsOfUINT8 *ssid =
            &Parsed->SSIDList.pElements[i];
        uint8_t length;

        if (ssid->pElements == NULL || ssid->ElementCount == 0) {
            continue; /* wildcard entry; the escan default already covers it */
        }
        if (ssid->ElementCount > 32) {
            continue; /* not a legal SSID; skip rather than truncate */
        }
        length = (uint8_t)ssid->ElementCount;
        Request->ssids[Request->ssid_count].length = length;
        RtlCopyMemory(Request->ssids[Request->ssid_count].ssid, ssid->pElements,
                      length);
        Request->ssid_count++;
    }

    /* Channel list left empty on purpose: zero means "firmware default", i.e.
     * every channel the regulatory domain allows. WDI's BandChannelList is
     * optional and the driver has no reason to narrow a host-requested scan. */
    Request->channel_count = 0;
}

/*
 * The scan-params version a builder call may use: the negotiated
 * Hardware.ScanVersion, with 0 -- "never negotiated", which is the synthetic
 * transport and any start that died before negotiation -- mapping to the v1
 * layout every pre-0.74 build always sent. The negotiated value is passed
 * RAW otherwise: a firmware reporting v3+ gets a by-name refusal from
 * ScanCore, never a guessed layout.
 */
static uint32_t
WdiScanVersion(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    return Context->Hardware.ScanVersion != 0 ? Context->Hardware.ScanVersion
                                              : 1u;
}

/* PASSIVE_LEVEL half of a scan: push the escan request at the firmware. */
static NTSTATUS
WdiScanSubmit(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
              const struct apple_bcm_wifi_scan_request *Request)
{
    /* Name and its NUL, exactly as brcmf_fil_iovar_data_set frames it. */
    static const char escanIovarName[] = "escan";
    UINT8 *payload;
    size_t length;
    uint32_t scanVersion = WdiScanVersion(Context);
    NTSTATUS status;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

    payload = (UINT8 *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                       APPLE_BCM_WIFI_WDI_ESCAN_BUFFER,
                                       APPLE_BCM_WIFI_POOL_TAG);
    if (payload == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /*
     * The versioned builder emits the brcmf_escan_params_le ONLY; the
     * iovar name is the caller's job (see its contract in
     * AppleBcmWifiScanCore.h). A BRCMF_C_SET_VAR payload is the NUL-terminated
     * iovar name followed immediately by the value, so the name goes down
     * first and the parameters are built directly after it -- getting this
     * wrong would hand the firmware a parameter block interpreted as an iovar
     * name, which fails in a way that looks like a scan that never starts.
     *
     * The scan-params layout is the NEGOTIATED one (0.74.0.0, wiring the
     * 0.73 builder): "scan_ver" answered 2 on modern Apple firmware, and a
     * v1 body sent to a v2 firmware is a scan that never starts.
     */
    RtlCopyMemory(payload, escanIovarName, sizeof(escanIovarName));
    length = AppleBcmWifiBuildEscanRequestVersioned(
        Request, scanVersion, payload + sizeof(escanIovarName),
        APPLE_BCM_WIFI_WDI_ESCAN_BUFFER - sizeof(escanIovarName));
    if (length == 0) {
        ExFreePool(payload);
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "escan request builder refused the parameters (scan version "
                "%lu); the scan is not being sent to firmware\n",
                scanVersion);
        return STATUS_INVALID_PARAMETER;
    }
    length += sizeof(escanIovarName);

    status = AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_SET_VAR, payload,
                                 (uint16_t)length, NULL, 0, NULL);
    ExFreePool(payload);
    if (!NT_SUCCESS(status)) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "escan iovar failed 0x%08lx; firmware never started the scan, "
                "so the scan-complete indication will report failure\n",
                status);
    }
    return status;
}

/* ==========================================================================
 * Firmware event -> WDI indication
 *
 * These run from the completion DPC at DISPATCH_LEVEL, which
 * WifiDeviceReceiveIndication explicitly permits. The escan payload buffer is
 * reposted to firmware the moment we return, so everything needed is consumed
 * synchronously here.
 * ========================================================================== */

/*
 * Map an RSSI in dBm to the 0..100 link-quality WDI/Windows shows as the Wi-Fi
 * "Signal" percentage and weighs for network selection. RSSI alone is not
 * enough: WlanSvc surfaces LinkQuality, and a hardcoded 0 renders every BSS at
 * 0% -- which the UI treats as unreachable and refuses to connect to. This is
 * the exact curve Windows' own WlanSignalQuality and the NDIS reference
 * miniports use: <= -100 dBm => 0, >= -50 dBm => 100, linear 2*(rssi+100)
 * between. The result is clamped to [0,100] so a stray out-of-range RSSI can
 * never produce an invalid quality.
 */
static UINT32
WdiRssiToLinkQuality(int32_t RssiDbm)
{
    if (RssiDbm <= -100)
        return 0;
    if (RssiDbm >= -50)
        return 100;
    return (UINT32)(2 * (RssiDbm + 100));
}

/*
 * One escan result -> one WDI_INDICATION_BSS_ENTRY_LIST.
 *
 * WDI wants a whole 802.11 beacon or probe-response frame per BSS entry;
 * Broadcom gives us the fixed fields plus a raw IE blob. The frame is therefore
 * synthesized (AppleBcmWifiBuildBeaconFrame) rather than forwarded, which is
 * the one place in this path where bytes are manufactured rather than relayed.
 * It is host-tested byte-for-byte in AppleBcmWifiScanCoreTests.c.
 */
VOID
AppleBcmWifiWdiIndicateScanResult(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  const uint8_t *Payload, size_t Length)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    struct apple_bcm_wifi_bss bss;
    WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS params;
    struct ArrayOfElementsOfWDI_BSS_ENTRY_CONTAINER entryArray;
    WDI_BSS_ENTRY_CONTAINER entry;
    TLV_CONTEXT tlv;
    UINT8 *generated = NULL;
    ULONG generatedLength = 0;
    UINT8 *frame = NULL;
    UINT8 *probe = NULL;
    size_t frameLength;
    uint32_t syncId = 0;
    uint16_t bssCount = 0;
    NDIS_STATUS ndisStatus;
    UINT16 portId;

    if (wdi->ScanTask.MessageId == 0) {
        /* No scan outstanding. Firmware still reports escan results after an
         * abort; dropping them is correct, but say so rather than silently
         * discarding, because "results arrive but nothing appears in the UI"
         * and "no results arrive at all" are very different bugs. */
        WDI_LOG(DPFLTR_INFO_LEVEL, "%s",
                "escan result with no scan task outstanding; dropped\n");
        return;
    }
    portId = wdi->ScanTask.PortId;

    if (!AppleBcmWifiParseEscanResult(Payload, Length, &syncId, &bssCount,
                                      &bss)) {
        WDI_LOG(DPFLTR_WARNING_LEVEL,
                "escan result payload rejected by the parser (%zu bytes); "
                "not indicating it\n", Length);
        return;
    }

    /*
     * v56/v57 DIAGNOSTIC: snapshot the raw bss_info of a GARBLED record -- the
     * fixed SSID field is empty (ssid_length == 0) yet the IE blob at ie_offset
     * leads with a NON-empty SSID element (ies[0]==0, ies[1]>0). Those show a
     * garbage name in Windows, meaning ie_offset mislocates the IEs for this
     * bss_info layout. Capturing exactly that record (and its built beacon
     * below) pins the true layout so ie_offset can be corrected.
     */
    if (1) { /* capture EVERY record (overwrite) to correlate by BSSID */
        const uint8_t *rawBss =
            Payload + APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES;
        size_t rawAvail =
            (Length > APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES)
                ? Length - APPLE_BCM_WIFI_ESCAN_RESULT_FIXED_BYTES
                : 0;
        size_t copy =
            rawAvail < sizeof(Context->StartTelemetry.scan_bss_raw)
                ? rawAvail
                : sizeof(Context->StartTelemetry.scan_bss_raw);

        RtlZeroMemory(Context->StartTelemetry.scan_bss_raw,
                      sizeof(Context->StartTelemetry.scan_bss_raw));
        if (copy != 0) {
            RtlCopyMemory(Context->StartTelemetry.scan_bss_raw, rawBss, copy);
        }
        Context->StartTelemetry.scan_bss_ssid_len = bss.ssid_length;
        Context->StartTelemetry.scan_bss_ie_offset = bss.ie_offset;
        Context->StartTelemetry.scan_bss_ie_length = bss.ie_length;
        Context->StartTelemetry.scan_bss_record_length =
            (rawAvail >= 8u)
                ? ((uint32_t)rawBss[4] | ((uint32_t)rawBss[5] << 8) |
                   ((uint32_t)rawBss[6] << 16) | ((uint32_t)rawBss[7] << 24))
                : 0u;
        InterlockedExchange(&Context->WdiTraceDirty, 1);
    }
    if (syncId != wdi->ScanSyncId) {
        WDI_LOG(DPFLTR_INFO_LEVEL,
                "escan result sync-id %lu is stale (current %lu); dropped\n",
                (ULONG)syncId, (ULONG)wdi->ScanSyncId);
        return;
    }

    if (!Context->CountryPinned && bss.ies != NULL && bss.ie_length != 0u) {
        char ieCountry[2];
        if (AppleWifiParseCountryIe(bss.ies, bss.ie_length, ieCountry)) {
            KIRQL irql;
            KeAcquireSpinLock(&Context->WdiLock, &irql);
            AppleWifiCountryVotesAdd(&Context->ScanCountryVotes, bss.bssid,
                                     ieCountry);
            KeReleaseSpinLock(&Context->WdiLock, irql);
        }
    }

    frame = (UINT8 *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                     APPLE_BCM_WIFI_WDI_BEACON_BUFFER,
                                     APPLE_BCM_WIFI_POOL_TAG);
    if (frame == NULL) {
        WdiRecordRefusal(Context, WDI_INDICATION_BSS_ENTRY_LIST,
                         APPLE_BCM_WIFI_WDI_INDICATION_ALLOC_FAILED);
        return;
    }
    frameLength = AppleBcmWifiBuildBeaconFrame(&bss, frame,
                                               APPLE_BCM_WIFI_WDI_BEACON_BUFFER);
    if (frameLength == 0) {
        ExFreePool(frame);
        WDI_LOG(DPFLTR_WARNING_LEVEL, "%s",
                "beacon synthesis refused this BSS; not indicating it\n");
        return;
    }

    /* v57 DIAGNOSTIC: capture the built beacon for the GARBLED record (same
     * condition as the bss_info capture above), so scan_bss_raw and
     * built_beacon_raw describe the same misaligned BSS. */
    if (1) { /* capture EVERY built frame (overwrite) alongside its bss_info */
        size_t copy = frameLength < sizeof(Context->StartTelemetry.built_beacon_raw)
                          ? frameLength
                          : sizeof(Context->StartTelemetry.built_beacon_raw);
        Context->StartTelemetry.built_beacon_len = (uint32_t)frameLength;
        RtlZeroMemory(Context->StartTelemetry.built_beacon_raw,
                      sizeof(Context->StartTelemetry.built_beacon_raw));
        RtlCopyMemory(Context->StartTelemetry.built_beacon_raw, frame, copy);
        InterlockedExchange(&Context->WdiTraceDirty, 1);
    }

    RtlZeroMemory(&params, sizeof(params));
    RtlZeroMemory(&entry, sizeof(entry));
    RtlZeroMemory(&entryArray, sizeof(entryArray));

    RtlCopyMemory(entry.BSSID.Address, bss.bssid, sizeof(entry.BSSID.Address));
    entry.Optional.BeaconFrame_IsPresent = 1;
    entry.BeaconFrame.ElementCount = (UINT32)frameLength;
    entry.BeaconFrame.pElements = frame;
    entry.BeaconFrame.MemoryInternallyAllocated = FALSE;

    /*
     * ALSO provide the frame as a probe response. WlanSvc surfaces the
     * scan-result SSID from the ProbeResponseFrame (active-scan results are
     * probe responses); with only a BeaconFrame present the entry appeared with
     * signal/channel but a blank name. The blob is the frame BODY only
     * (timestamp/interval/capability/IEs) with NO MAC header -- WiFiCx takes the
     * beacon-vs-probe-response frame type as a separate TLV -- so the probe
     * response body is byte-identical to the beacon body. Provide an exact copy;
     * there is no frame-control byte in a body-only blob to flip (byte 0 is the
     * timestamp, not FC; flipping it would corrupt the timestamp).
     */
    probe = (UINT8 *)ExAllocatePool2(POOL_FLAG_NON_PAGED, frameLength,
                                     APPLE_BCM_WIFI_POOL_TAG);
    if (probe != NULL) {
        RtlCopyMemory(probe, frame, frameLength);
        entry.Optional.ProbeResponseFrame_IsPresent = 1;
        entry.ProbeResponseFrame.ElementCount = (UINT32)frameLength;
        entry.ProbeResponseFrame.pElements = probe;
        entry.ProbeResponseFrame.MemoryInternallyAllocated = FALSE;
    }

    entry.SignalInfo.RSSI = bss.rssi_dbm;
    entry.SignalInfo.LinkQuality = WdiRssiToLinkQuality(bss.rssi_dbm);
    entry.ChannelInfo.ChannelNumber = (WDI_CHANNEL_NUMBER)bss.channel_number;
    entry.ChannelInfo.BandId = (bss.band_ghz == 2)
                                   ? WDI_BAND_ID_2400
                                   : ((bss.band_ghz == 6) ? WDI_BAND_ID_6000
                                                          : WDI_BAND_ID_5000);

    /*
     * EntryAgeInfo (WDI_TLV_BSS_ENTRY_AGE_INFO, 0.101.0.0). WDI_TLV_BSS_ENTRY
     * marks this TLV mandatory ONLY when the IHV component owns the BSS list;
     * this station sets BSSListCachemanagement=FALSE, so WiFiCx owns the list
     * and stamps its own CSystem::get_CurrentTime receive time -- the connect
     * matcher's freshness leg reads THAT, not this field, so its absence never
     * gated the connect (verified in wificx.sys). It is populated anyway for
     * contract-completeness and to give the host a live-vs-cached signal: the
     * WDK specifies KeQuerySystemTime (100 ns since 1601, the same
     * system-time base WiFiCx compares against), and CachedInformation=FALSE
     * because every escan result forwarded here is live, never replayed from a
     * driver cache this driver does not keep. */
    {
        LARGE_INTEGER systemTime;
        KeQuerySystemTime(&systemTime);
        entry.EntryAgeInfo.HostTimeStamp = (UINT64)systemTime.QuadPart;
        entry.EntryAgeInfo.CachedInformation = FALSE;
        entry.Optional.EntryAgeInfo_IsPresent = 1;
    }

    entryArray.ElementCount = 1;
    entryArray.pElements = &entry;
    entryArray.MemoryInternallyAllocated = FALSE;
    params.Optional.DeviceDescriptor_IsPresent = 1;
    params.DeviceDescriptor = entryArray;

    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = GenerateWdiIndicationBssEntryList(
        &params, (ULONG)sizeof(WDI_MESSAGE_HEADER), &tlv, &generatedLength,
        &generated);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        ExFreePool(frame);
        if (probe != NULL) {
            ExFreePool(probe);
        }
        WdiRecordRefusal(Context, WDI_INDICATION_BSS_ENTRY_LIST,
                         APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED);
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "GenerateWdiIndicationBssEntryList failed 0x%08lx\n",
                (ULONG)ndisStatus);
        return;
    }

    /* Scan-result indications are unsolicited: TransactionId must be 0, not
     * the scan task's id. Only the SCAN_COMPLETE M4 quotes the M1's id. */
    (VOID)WdiIndicateGenerated(Context, WDI_INDICATION_BSS_ENTRY_LIST, portId,
                               WDI_TRANSACTION_ID_UNSOLICIT,
                               NDIS_STATUS_SUCCESS, generated, generatedLength);
    wdi->BssEntriesReported++;
    wdi->ScanReportCount++;

    FreeGenerated(generated);
    ExFreePool(frame);
    if (probe != NULL) {
        ExFreePool(probe);
    }
}

/* Firmware says the escan finished (or aborted): close the scan task. */
VOID
AppleBcmWifiWdiCompleteScan(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                            BOOLEAN Success)
{
    APPLE_BCM_WIFI_WDI_TASK task =
        WdiTaskRelease(Context, &Context->Wdi.ScanTask, WDI_TASK_SCAN);

    if (task.MessageId == 0) {
        return; /* nothing outstanding; a duplicate completion event */
    }
    WDI_LOG(DPFLTR_INFO_LEVEL,
            "scan complete: %lu BSS entries indicated, success=%d\n",
            (ULONG)Context->Wdi.ScanReportCount, Success ? 1 : 0);
    Context->Wdi.ScanReportCount = 0;
    (VOID)WdiIndicateHeaderOnly(Context, WDI_INDICATION_SCAN_COMPLETE,
                                task.PortId, task.TransactionId,
                                Success ? NDIS_STATUS_SUCCESS
                                        : NDIS_STATUS_FAILURE);

    /* If country is not explicitly pinned via WifiCountry and the radio is
     * disconnected/idle, adopt an 802.11d consensus country from the completed
     * scan at PASSIVE_LEVEL. Requires >= 1 AP when starting from world/XZ or
     * >= 2 distinct APs with strict majority to override an unpinned OS Geo. */
    if (Success && !Context->CountryPinned) {
        KIRQL irql;
        char voted[2] = { 0, 0 };
        BOOLEAN shouldQueue = FALSE;

        KeAcquireSpinLock(&Context->WdiLock, &irql);
        if (!Context->CountryUpdateQueued &&
            Context->Wdi.StationAssociated == 0u &&
            Context->Wdi.ConnectTask.MessageId == 0u) {
            uint32_t minVotes = Context->ActiveCountryValid ? 2u : 1u;
            if (AppleWifiCountryVotesResolve(&Context->ScanCountryVotes,
                                             minVotes, voted)) {
                if (!Context->ActiveCountryValid ||
                    voted[0] != Context->ActiveCountry[0] ||
                    voted[1] != Context->ActiveCountry[1]) {
                    Context->CountryUpdateQueued = TRUE;
                    shouldQueue = TRUE;
                }
            }
        }
        KeReleaseSpinLock(&Context->WdiLock, irql);

        if (shouldQueue && !NT_SUCCESS(WdiQueueApplyCountry(Context, voted))) {
            KeAcquireSpinLock(&Context->WdiLock, &irql);
            Context->CountryUpdateQueued = FALSE;
            KeReleaseSpinLock(&Context->WdiLock, irql);
        }
    }
}

/* ==========================================================================
 * CONNECT / DISCONNECT event bridge
 * ========================================================================== */

/*
 * Send WDI_INDICATION_LINK_STATE_CHANGE for the current association
 * (0.107.0.0, factored out in 0.110.0.0 so it can be sent both before and
 * after the CONNECT_COMPLETE M4). Under Windows 11 WiFiCx (26100 ARM64),
 * NDIS_STATUS_LINK_STATE (0x40010017, MediaConnectState=Connected,
 * Xmit/RcvLinkSpeed = the WDI kbps values x1000) and
 * NDIS_STATUS_DOT11_LINK_QUALITY (0x4003000C) are only raised in response to
 * WDI_INDICATION_LINK_STATE_CHANGE. Neither the association result nor
 * CONNECT_COMPLETE touches the NDIS link state, and the client's own
 * NetAdapterSetLinkState is overridden by WiFiCx's model -- hardware-verified:
 * without this indication the interface stayed oper-Down/media-Disconnected
 * after a successful association, so the OS never transmitted and never
 * accepted RX.
 *
 * The handler looks up the peer by PeerMACAddress for the quality leg, so
 * this must run AFTER WifiAdapterAddPeer -- guaranteed because the connect
 * success leg is invoked by AppleBcmWifiServicePendingPeer immediately after
 * the AddPeer call.
 */
static VOID
WdiSendLinkStateChangeBase(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, UINT16 PortId,
                           ULONG SpeedBase)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS linkChange;
    WDI_LINK_INFO_CONTAINER linkInfo;
    TLV_CONTEXT tlv;
    UINT8 *linkGenerated = NULL;
    ULONG linkGeneratedLength = 0;
    NDIS_STATUS ndisStatus;

    RtlZeroMemory(&linkChange, sizeof(linkChange));
    RtlZeroMemory(&linkInfo, sizeof(linkInfo));
    RtlCopyMemory(linkChange.LinkStateChangeParameters.PeerMACAddress.Address,
                  wdi->ConnectBssid,
                  sizeof(linkChange.LinkStateChangeParameters.PeerMACAddress
                             .Address));
    /*
     * Units are kbps (WifiCx multiplies by 1000 into the NDIS bits-per-second
     * fields -- RVA 0x6fe44: umull with 0x3e8). 2.4 Gb/s is the PHY-rate
     * ceiling this driver reports everywhere else; a real per-association rate
     * needs a firmware rate query this driver does not yet make.
     *
     * THE SPEED CHANGE-GATE (0.113.0.0) is the SECONDARY indication only
     * (0.122.0.0 correction): WifiCx's handler raises its NDIS_STATUS_LINK_STATE
     * quality report (WifiCx+0x6fd20, gated by w24 = Tx/RxLinkSpeed changed vs
     * the SD+0x1e0 key-2/3 cache) when this speed differs. That is NOT the
     * media-CONNECT gate -- see the LinkQuality note below -- but it is still a
     * real change-gate on a cache WifiCx never clears on disconnect, so keep the
     * per-call nonce here too. The nonce is shared with LinkQuality and advanced
     * ONCE per send (after both are read), so the pre-M4 and post-M4 sends carry
     * distinct speed AND distinct quality.
     */
    {
        ULONG speed = SpeedBase + (wdi->LinkStateSpeedNonce % 64u);
        linkChange.LinkStateChangeParameters.TxLinkSpeed = speed;
        linkChange.LinkStateChangeParameters.RxLinkSpeed = speed;
        /*
         * Publish the exact distinctive speed to the live-diagnostics root so
         * the hypervisor can scan WiFiCx's port speed cache for it: its
         * presence there PROVES the LSC handler ran; its absence proves the
         * indication was never routed to the handler.
         *
         * 0.116 ROUTING PROBE: the handler provably never runs (port speed
         * cache stays pristine 0xffffffff), so id-53 is not routed to the
         * station port's dispatcher. task.PortId is the connect task's port;
         * the auto-created default port is PortId 0. We now ALSO send this
         * indication to PortId 0 with a DISTINCT speed base (2500000) so that,
         * if the medium connects, the value that lands in WiFiCx's speed cache
         * names which PortId actually routed: ~2400xxx = task.PortId,
         * ~2500xxx = default port 0. ConnectPortId records the task's port.
         */
        if (SpeedBase >= 2500000u) {
            g_AppleBcmWifiDiag.LastLinkSpeedPort0 = speed;
        } else {
            g_AppleBcmWifiDiag.LastLinkSpeed = speed;
            /* Record only the REAL connect port, not the PortId-0 probe. */
            g_AppleBcmWifiDiag.ConnectPortId = PortId;
        }
        RtlCopyMemory(g_AppleBcmWifiDiag.PeerBssid, wdi->ConnectBssid,
                      sizeof(g_AppleBcmWifiDiag.PeerBssid));
    }
    /*
     * LINKQUALITY IS THE MEDIA-CONNECT GATE (0.122.0.0) -- this is the field the
     * whole "medium never latches" bug turned on. Observed on WiFiCx 26100:
     * the WDI link-state-change up-indication that marks the OS Wi-Fi port
     * Connected and releases the controlled port for EAPOL (NDIS 0x4003000C,
     * carrying the peer MAC) only fires when LinkQuality (WDI key 4) DIFFERS
     * from the cached value from the previous LINK_STATE_CHANGE (or when a
     * per-peer LinkQuality list is present, which a single-station LSC does not
     * carry). The Tx/RxLinkSpeed nonce above only updates link speed; it does
     * not open this gate. With LinkQuality pinned to a constant, a peer-present
     * LSC matches the cache, 0x4003000C never fires, the medium stays
     * Disconnected, EAPOL M2 cannot TX, and the 4-way handshake times out
     * (the exact hardware symptom through 0.121). WiFiCx does not clear its
     * cached LinkQuality on disconnect, so a one-off value is not enough:
     * ROTATE it every send so each peer-present send differs from the prior
     * value. 55..99 keeps the UI signal band "good"; consecutive nonce values
     * always differ (by 1, or 99->55 at the wrap).
     */
    linkChange.LinkStateChangeParameters.LinkQuality =
        (UINT8)(55u + (wdi->LinkStateSpeedNonce % 45u));
    /* Advance the shared nonce ONCE, after both speed and quality are read, so
     * each send is distinct from the last on BOTH gated fields. */
    wdi->LinkStateSpeedNonce++;
    /*
     * The per-link element is NOT optional: the 2.0 model marks
     * WDI_TLV_LINK_INFO optional="false" multiContainer="true" from
     * WDI_VERSION_2_0_3 on (WiFiCxModel.xml:261-262), so a message without at
     * least one link would fail WiFiCx's parse and the indication would be
     * discarded before it could connect the medium. One link, id 0, is the
     * non-MLO shape the reference driver sends (wifihal.cpp
     * WifiIhvSendLinkStateIndication, numLinks=1). The radio numbers are
     * diagnostics, not gates; the channel/band are the REAL associated ones
     * (cached in WdiHandleConnect from the connect task's BSS entry), the
     * rest are honest placeholders until a firmware RSSI/rate query exists.
     */
    linkInfo.LinkID = 0;
    RtlCopyMemory(linkInfo.LocalLinkMACAddress.Address, Context->MacAddress,
                  sizeof(linkInfo.LocalLinkMACAddress.Address));
    /* 0.139.0.0: LINK_INFO.LocalLinkMAC must be Port.CurrentMac; record it so
     * the invariant (== requested reset MAC == firmware readback) is checkable. */
    RtlCopyMemory(Context->StartTelemetry.connect_link_info_local_mac,
                  Context->MacAddress, 6);
    RtlCopyMemory(linkInfo.PeerLinkMACAddress.Address, wdi->ConnectBssid,
                  sizeof(linkInfo.PeerLinkMACAddress.Address));
    if (wdi->ConnectBandId != 0) {
        linkInfo.ChannelNumber = (WDI_CHANNEL_NUMBER)wdi->ConnectChannelNumber;
        linkInfo.BandId = (WDI_BAND_ID)wdi->ConnectBandId;
        linkInfo.Bandwidth =
            (wdi->ConnectBandId == (uint32_t)WDI_BAND_ID_2400) ? 20 : 80;
    } else {
        linkInfo.ChannelNumber = 6;
        linkInfo.BandId = WDI_BAND_ID_2400;
        linkInfo.Bandwidth = 20;
    }
    linkInfo.RSSI = -55;
    linkInfo.TxMCS = 7;
    linkInfo.RxMCS = 7;
    Context->StartTelemetry.link_info_channel = wdi->ConnectChannelNumber;
    Context->StartTelemetry.link_info_band = wdi->ConnectBandId;
    linkChange.LinkInfo.ElementCount = 1;
    linkChange.LinkInfo.pElements = &linkInfo;
    linkChange.LinkInfo.MemoryInternallyAllocated = FALSE;

    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = GenerateWdiIndicationLinkStateChange(
        &linkChange, (ULONG)sizeof(WDI_MESSAGE_HEADER), &tlv,
        &linkGeneratedLength, &linkGenerated);
    Context->StartTelemetry.link_state_ind_status = (int32_t)ndisStatus;
    if (ndisStatus == NDIS_STATUS_SUCCESS) {
        /*
         * v64: capture the exact generated wire bytes so the shape can be
         * diffed against WiFiCxModel.xml -- the generate succeeds but WiFiCx
         * never flips the medium, so its parse is the suspect.
         */
        {
            ULONG cap = linkGeneratedLength;
            if (cap > sizeof(Context->StartTelemetry.link_state_raw))
                cap = sizeof(Context->StartTelemetry.link_state_raw);
            Context->StartTelemetry.link_state_gen_len = linkGeneratedLength;
            if (linkGenerated != NULL && cap != 0)
                RtlCopyMemory(Context->StartTelemetry.link_state_raw,
                              linkGenerated, cap);
        }
        (VOID)WdiIndicateGenerated(Context, WDI_INDICATION_LINK_STATE_CHANGE,
                                   PortId, WDI_TRANSACTION_ID_UNSOLICIT,
                                   NDIS_STATUS_SUCCESS, linkGenerated,
                                   linkGeneratedLength);
        FreeGenerated(linkGenerated);
        Context->StartTelemetry.link_state_ind_sent++;
        Context->StartTelemetry.lsc_portid = PortId; /* v67 */
        Context->StartTelemetry.connect_step_mask |=
            APPLE_BCM_WIFI_CSTEP_LSC_SENT;
        g_AppleBcmWifiDiag.LinkStateIndSent =
            Context->StartTelemetry.link_state_ind_sent;
    } else {
        WdiRecordRefusal(Context, WDI_INDICATION_LINK_STATE_CHANGE,
                         APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED);
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "GenerateWdiIndicationLinkStateChange failed 0x%08lx; "
                "WiFiCx will keep the medium disconnected and the data "
                "path will not start\n", (ULONG)ndisStatus);
    }
}

/* The connect flow's canonical send: task port, real 2.4 Gb/s base. */
static VOID
WdiSendLinkStateChange(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, UINT16 PortId)
{
    WdiSendLinkStateChangeBase(Context, PortId, 2400000u);
}

/*
 * REMOVED (0.121.0.0): the WDI_INDICATION_AP_ASSOCIATION_REQUEST_RECEIVED
 * (id 55) send that 0.119/0.120 fired here was an ACTIVE REGRESSION.
 *
 * The 0.119 theory was that id 55 populates the station port's per-link peer
 * table that the LINK_STATE_CHANGE handler searches before taking the
 * media-CONNECT branch. Observed WiFiCx 26100 behavior showed the opposite:
 *
 *   1. Indication id 55 does NOT insert into the active peer table; on a MAC
 *      match it REMOVES that peer slot. Sending id 55 with the associated AP's
 *      BSSID therefore DELETES that peer.
 *   2. WifiAdapterAddPeer IS the unique populator of the active peer table read
 *      by the LINK_STATE_CHANGE handler.
 *
 * Net effect of the old code: AppleBcmWifiServicePendingPeer runs
 * WifiAdapterAddPeer (adds the AP peer), then AppleBcmWifiWdiCompleteConnect
 * fired id 55 (removed that same peer), then the LINK_STATE_CHANGE lookup
 * missed and the handler bailed -- exactly the "authenticating ->
 * disconnected, medium never connects" symptom observed on hardware. The Microsoft reference
 * IHV STA driver connects using ONLY WifiAdapterAddPeer and never sends
 * id 55. So the fix is to NOT send it: rely on the AddPeer already issued by
 * AppleBcmWifiServicePendingPeer, which lands the AP BSSID in the collection
 * the LINK_STATE_CHANGE handler needs.
 */

/*
 * WDI_GET_STATISTICS (0.110.0.0). This is OID_DOT11_STATISTICS (0x0E020183 --
 * a MANDATORY ExtSTA statistics OID: NWF_DEFINE_OID(0x83, NWF_STATISTICS_OID,
 * NWF_MANDATORY_OID)) translated by WiFiCx. The 0.109 NWiFi ETW trace shows
 * NWiFi's QueryAdapterSync issuing it repeatedly -- including four times in
 * the post-association security window -- and our default-arm refusal
 * (STATUS_NOT_SUPPORTED, 14 refusals per connect, last-refused id 34) is why
 * every OS-side counter surface (Get-NetAdapterStatistics, NWiFi event 10077)
 * rendered ZEROS and repeatedly mimicked an RX drop during this debugging.
 *
 * The response model requires at least one WDI_TLV_MAC_STATISTICS and one
 * WDI_TLV_PHY_STATISTICS (WiFiCxModel.xml:198-199, optional=false). The
 * counters reported are the ones this driver actually measures (the datapath
 * frame totals); everything not measured is honestly zero. The peer entry
 * names the associated AP while the link is up, else the broadcast address as
 * the model prescribes for non-peer counts.
 */
static BOOLEAN
AppleBcmWifiAssocFrameHasHeIe(const UCHAR *Frame, ULONG Length)
{
    ULONG offset = 6u; /* Capability (2) + Status (2) + AID (2) */

    if (Frame == NULL || Length <= offset)
        return FALSE;
    while (offset + 2u <= Length) {
        UCHAR eid = Frame[offset];
        UCHAR elen = Frame[offset + 1u];

        if (offset + 2u + (ULONG)elen > Length)
            break;
        if (eid == 255u && elen >= 2u &&
            (Frame[offset + 2u] == 35u || Frame[offset + 2u] == 36u))
            return TRUE;
        offset += 2u + (ULONG)elen;
    }
    return FALSE;
}

static WDI_PHY_TYPE
AppleBcmWifiSelectActivePhyType(const APPLE_BCM_WIFI_DEVICE_CONTEXT *Context)
{
    const APPLE_BCM_WIFI_WDI_STATE *wdi = &Context->Wdi;

    if (wdi->ConnectBandId == (uint32_t)WDI_BAND_ID_6000)
        return WDI_PHY_TYPE_HE;
    if ((Context->StartTelemetry.phy_probe_state & 0x0020u) != 0u &&
        AppleBcmWifiAssocFrameHasHeIe(wdi->AssocRespFrame,
                                      wdi->AssocRespFrameLength))
        return WDI_PHY_TYPE_HE;
    return (wdi->ConnectBandId == (uint32_t)WDI_BAND_ID_5000)
               ? WDI_PHY_TYPE_VHT
               : WDI_PHY_TYPE_HT;
}

static VOID
WdiHandleGetStatistics(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                       WIFIREQUEST Request, PVOID Buffer, UINT OutputLength,
                       UINT16 PortId, UINT32 TransactionId)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    WDI_GET_STATISTICS_PARAMETERS stats;
    WDI_MAC_STATISTICS_CONTAINER mac;
    WDI_PHY_STATISTICS_CONTAINER phy;
    TLV_CONTEXT tlv;
    UINT8 *generated = NULL;
    ULONG generatedLength = 0;
    NDIS_STATUS ndisStatus;

    RtlZeroMemory(&stats, sizeof(stats));
    RtlZeroMemory(&mac, sizeof(mac));
    RtlZeroMemory(&phy, sizeof(phy));

    if (Context->LinkUp) {
        RtlCopyMemory(mac.MACAddress.Address, wdi->ConnectBssid,
                      sizeof(mac.MACAddress.Address));
    } else {
        RtlFillMemory(mac.MACAddress.Address,
                      sizeof(mac.MACAddress.Address), 0xff);
    }
    mac.TransmittedFrameCount = Context->StartTelemetry.dp_tx_total;
    mac.ReceivedFrameCount = Context->StartTelemetry.dp_rx_total;

    phy.PhyType = AppleBcmWifiSelectActivePhyType(Context);
    phy.TransmittedFrameCount = Context->StartTelemetry.dp_tx_total;
    phy.ReceivedFrameCount = Context->StartTelemetry.dp_rx_total;

    stats.PeerMACStatistics.ElementCount = 1;
    stats.PeerMACStatistics.pElements = &mac;
    stats.PeerMACStatistics.MemoryInternallyAllocated = FALSE;
    stats.PhyStatistics.ElementCount = 1;
    stats.PhyStatistics.pElements = &phy;
    stats.PhyStatistics.MemoryInternallyAllocated = FALSE;

    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = GenerateWdiGetStatisticsFromIhv(
        &stats, (ULONG)sizeof(WDI_MESSAGE_HEADER), &tlv, &generatedLength,
        &generated);
    Context->StartTelemetry.get_statistics_gen_status = (int32_t)ndisStatus;
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WdiRefuse(Context, Request, WDI_GET_STATISTICS, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED,
                  STATUS_UNSUCCESSFUL);
        return;
    }
    WdiCompleteGenerated(Context, Request, Buffer, OutputLength, PortId,
                         TransactionId, generated, generatedLength);
    FreeGenerated(generated);
    Context->StartTelemetry.get_statistics_served++;
}

/*
 * Build the association-request body expected by WDI. It contains no 802.11
 * MAC header:
 *
 *     Capability Information   2 bytes LE
 *     Listen Interval          2 bytes LE
 *     Information Elements      variable
 *
 * The firmware's on-air IEs take precedence. If unavailable, reconstruct them
 * from the join inputs. This station does not issue reassociation requests.
 */

/*
 * IEEE 802.3 CRC-32 of a buffer, for the v70 telemetry receipt (lets the
 * offline decoder confirm the exact body bytes without shipping all of them).
 * Standard reflected polynomial 0xEDB88320; table-free so it needs no static
 * storage. Not used for any on-wire field.
 */
static uint32_t
WdiCrc32(const uint8_t *Data, size_t Length)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int b;

    for (i = 0; i < Length; i++) {
        crc ^= Data[i];
        for (b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return ~crc;
}

/*
 * Append one 802.11 information element {id, len, body...} to Out, bounds
 * checked. Returns the number of bytes written (0 on overflow, which the
 * callers treat as "stop building" rather than truncating an element).
 */
static size_t
WdiAppendIe(uint8_t *Out, size_t Offset, size_t Capacity, uint8_t Id,
            const uint8_t *Body, size_t BodyLength)
{
    if (BodyLength > 255u)
        return 0;
    if (Offset + 2u + BodyLength > Capacity)
        return 0;
    Out[Offset] = Id;
    Out[Offset + 1u] = (uint8_t)BodyLength;
    if (BodyLength != 0u)
        RtlCopyMemory(&Out[Offset + 2u], Body, BodyLength);
    return 2u + BodyLength;
}

/*
 * Locate the RSN element (id 48) inside a raw IE run, byte-for-byte. This is
 * the SAME run WdiFindSecurityIe mines for the "wpaie" iovar, so when the OS
 * supplied an RSNE the bytes returned here are byte-identical to the RSNE the
 * driver forwarded to firmware -- and to the one the supplicant will place in
 * EAPOL M2. A malformed run (an element overrunning the buffer) yields nothing.
 */
static BOOLEAN
WdiFindRsnElement(const uint8_t *Blob, size_t Length, const uint8_t **Ie,
                  size_t *IeLength)
{
    size_t offset = 0;

    *Ie = NULL;
    *IeLength = 0;
    if (Blob == NULL)
        return FALSE;
    while (offset + 2u <= Length) {
        uint8_t id = Blob[offset];
        uint8_t len = Blob[offset + 1u];

        if (offset + 2u + len > Length)
            return FALSE; /* malformed: trust none of it */
        if (id == 48u) {
            *Ie = Blob + offset;
            *IeLength = (size_t)len + 2u;
            return TRUE;
        }
        offset += 2u + len;
    }
    return FALSE;
}

/*
 * Synthesize the IE run of a semantically valid WPA2-PSK association request
 * from the exact inputs the join was programmed with -- mode-2 fallback, used
 * only when the firmware could not report its own assoc_req_ies. It is a
 * STRUCTURALLY valid association request (not a length-only bypass), but need
 * not reproduce every firmware IE to exercise the gate. Order matches a real
 * STA's association request:
 *
 *   SSID (0)                    the joined SSID, from ConnectSsid
 *   Supported Rates (1)         band-appropriate (2.4 GHz carries the 802.11b
 *                               CCK rates + OFDM; 5/6 GHz is OFDM-only)
 *   Extended Supported Rates(50) 2.4 GHz only (the rates that overflow the
 *                               8-entry Supported Rates element)
 *   RSN (48)                    the OS's own RSNE when it supplied one (thus
 *                               byte-identical to the wpaie RSNE), else a
 *                               canonical WPA2-PSK-CCMP RSNE built from the
 *                               negotiated cipher/AKM and the programmed "mfp"
 *   WMM info (221, WFA type 2)  a plain QoS info element, as brcmfmac-class
 *                               STAs include
 *
 * The RSN capability bits mirror the "mfp" value the connect sequence
 * programmed (ConnectMfp): MFPC for CAPABLE, MFPC|MFPR for REQUIRED, and only
 * then is the BIP group-management cipher suite appended -- so the synthesized
 * RSNE never advertises an IGTK the association did not negotiate.
 *
 * Fills the per-IE presence flags in the v70 telemetry as it goes. Returns the
 * IE-run length in bytes; 0 means nothing usable could be built.
 */
static size_t
WdiSynthesizeAssocReqIes(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, uint8_t *Out,
                         size_t Capacity)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    struct apple_bcm_wifi_start_telemetry_v1 *t = &Context->StartTelemetry;
    /* Rate values are in 500-kbps units; the 0x80 bit marks a BASIC rate. */
    static const uint8_t k24Supported[8] = {
        0x82u, 0x84u, 0x8bu, 0x96u, /* 1, 2, 5.5, 11 Mbps (CCK, basic) */
        0x0cu, 0x12u, 0x18u, 0x24u  /* 6, 9, 12, 18 Mbps (OFDM)        */
    };
    static const uint8_t k24Extended[4] = {
        0x30u, 0x48u, 0x60u, 0x6cu  /* 24, 36, 48, 54 Mbps (OFDM)      */
    };
    static const uint8_t k5Supported[8] = {
        0x8cu, 0x12u, 0x98u, 0x24u, /* 6(basic), 9, 12(basic), 18 Mbps */
        0xb0u, 0x48u, 0x60u, 0x6cu  /* 24(basic), 36, 48, 54 Mbps      */
    };
    /* WMM Information Element: WFA OUI 00-50-F2, type 2, subtype 0, version 1,
     * QoS Info 0 -- the element a STA puts in its (re)association request. */
    static const uint8_t kWmmInfo[7] = {
        0x00u, 0x50u, 0xf2u, 0x02u, 0x00u, 0x01u, 0x00u
    };
    size_t offset = 0;
    size_t wrote;
    int is24;

    /* Band 1 (2.4 GHz) -- and an unknown band (0), for which the 2.4 GHz set is
     * the safe superset -- carry the CCK rates + an Extended Supported Rates
     * element; 5/6 GHz is OFDM-only and fits in the 8-entry Supported Rates. */
    is24 = (wdi->ConnectBandId == (uint32_t)WDI_BAND_ID_2400 ||
            wdi->ConnectBandId == 0u);

    /* SSID (id 0). A zero-length SSID element is legal (broadcast/hidden). */
    wrote = WdiAppendIe(Out, offset, Capacity, 0u, wdi->ConnectSsid,
                        wdi->ConnectSsidLength);
    if (wrote == 0u && wdi->ConnectSsidLength != 0u)
        return 0; /* out of room before anything meaningful landed */
    offset += wrote;
    t->assoc_req_has_ssid = 1u;

    /* Supported Rates (id 1). */
    wrote = WdiAppendIe(Out, offset, Capacity, 1u,
                        is24 ? k24Supported : k5Supported, 8u);
    if (wrote != 0u) {
        offset += wrote;
        t->assoc_req_has_rates = 1u;
    }

    /* Extended Supported Rates (id 50) -- 2.4 GHz only. */
    if (is24) {
        wrote = WdiAppendIe(Out, offset, Capacity, 50u, k24Extended,
                            sizeof(k24Extended));
        if (wrote != 0u) {
            offset += wrote;
            t->assoc_req_has_ext_rates = 1u;
        }
    }

    /* RSN (id 48) for a secured association. */
    if (APPLE_BCM_WIFI_SECURITY_IS_HOST_RSN(wdi->ConnectSecurity)) {
        const uint8_t *rsne = NULL;
        size_t rsneLength = 0;

        if (WdiFindRsnElement(wdi->ConnectReqIes, wdi->ConnectReqIesLength,
                              &rsne, &rsneLength) &&
            rsneLength <= 257u) {
            /* The OS's own RSNE, byte-identical to the wpaie RSNE. Copy the
             * whole element (already includes its id/len). */
            if (offset + rsneLength <= Capacity) {
                RtlCopyMemory(&Out[offset], rsne, rsneLength);
                offset += rsneLength;
                t->assoc_req_has_rsne = 1u;
            }
        } else {
            /*
             * No OS RSNE (plain host-supplicant WPA2/WPA3-Enterprise sends none;
             * the driver forwards a CLEAR "wpaie" and firmware builds its own).
             * Synthesize the canonical CCMP RSNE matching the negotiated AKM,
             * MFP bits, PMKID count/list, and BIP-CMAC-128 group-mgmt suite.
             */
            uint8_t rsnBody[42];
            size_t n = 0;
            int mfpOn =
                (wdi->ConnectMfp != (uint8_t)APPLE_BCM_WIFI_MFP_NONE);
            uint16_t rsnCap = 0;
            uint8_t akmSelector = 0x02u; /* 00-0F-AC:02 (PSK) */

            if (wdi->ConnectSecurity ==
                (uint8_t)APPLE_BCM_WIFI_SECURITY_WPA2_ENTERPRISE_HOST) {
                akmSelector = 0x01u; /* 00-0F-AC:01 (802.1X) */
            } else if (wdi->ConnectSecurity ==
                       (uint8_t)APPLE_BCM_WIFI_SECURITY_WPA2_ENTERPRISE_SHA256_HOST) {
                akmSelector = 0x05u; /* 00-0F-AC:05 (802.1X-SHA256) */
            }

            rsnBody[n++] = 0x01u; /* Version 1 (LE) */
            rsnBody[n++] = 0x00u;
            rsnBody[n++] = 0x00u; /* Group cipher 00-0F-AC-04 (CCMP) */
            rsnBody[n++] = 0x0fu;
            rsnBody[n++] = 0xacu;
            rsnBody[n++] = 0x04u;
            rsnBody[n++] = 0x01u; /* Pairwise count 1 */
            rsnBody[n++] = 0x00u;
            rsnBody[n++] = 0x00u; /* Pairwise 00-0F-AC-04 (CCMP) */
            rsnBody[n++] = 0x0fu;
            rsnBody[n++] = 0xacu;
            rsnBody[n++] = 0x04u;
            rsnBody[n++] = 0x01u; /* AKM count 1 */
            rsnBody[n++] = 0x00u;
            rsnBody[n++] = 0x00u; /* AKM 00-0F-AC:akmSelector */
            rsnBody[n++] = 0x0fu;
            rsnBody[n++] = 0xacu;
            rsnBody[n++] = akmSelector;
            if (wdi->ConnectMfp == (uint8_t)APPLE_BCM_WIFI_MFP_REQUIRED)
                rsnCap = 0x00c0u; /* MFPC | MFPR */
            else if (wdi->ConnectMfp == (uint8_t)APPLE_BCM_WIFI_MFP_CAPABLE)
                rsnCap = 0x0080u; /* MFPC */
            rsnBody[n++] = (uint8_t)(rsnCap & 0xffu);
            rsnBody[n++] = (uint8_t)((rsnCap >> 8) & 0xffu);
            if (wdi->ConnectHasPmkid != 0u || mfpOn) {
                if (wdi->ConnectHasPmkid != 0u) {
                    rsnBody[n++] = 0x01u; /* PMKID count 1 (LE) */
                    rsnBody[n++] = 0x00u;
                    RtlCopyMemory(&rsnBody[n], wdi->ConnectPmkid, 16u);
                    n += 16u;
                } else {
                    rsnBody[n++] = 0x00u; /* PMKID count 0 (LE) */
                    rsnBody[n++] = 0x00u;
                }
            }
            if (mfpOn) {
                rsnBody[n++] = 0x00u; /* Group mgmt 00-0F-AC-06 (BIP-CMAC-128) */
                rsnBody[n++] = 0x0fu;
                rsnBody[n++] = 0xacu;
                rsnBody[n++] = 0x06u;
            }
            wrote = WdiAppendIe(Out, offset, Capacity, 48u, rsnBody, n);
            if (wrote != 0u) {
                offset += wrote;
                t->assoc_req_has_rsne = 1u;
            }
        }
    }

    /* WMM information element (id 221). */
    wrote = WdiAppendIe(Out, offset, Capacity, 221u, kWmmInfo, sizeof(kWmmInfo));
    if (wrote != 0u) {
        offset += wrote;
        t->assoc_req_has_wmm = 1u;
    }

    return offset;
}

/*
 * Read the firmware's association IEs. The iovar returns IEs without fixed
 * fields, which the caller prepends. Also cache response IEs when available.
 */
static size_t
WdiFetchFirmwareAssocReqIes(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                            uint8_t *Out, size_t Capacity)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    static const char kAssocInfo[] = "assoc_info";
    static const char kAssocReqIes[] = "assoc_req_ies";
    static const char kAssocRespIes[] = "assoc_resp_ies";
    const uint32_t kIesMax = 512u;
    UCHAR *scratch = NULL;
    const size_t scratchSize = 16u + 512u;
    uint32_t reqLen = 0;
    uint32_t respLen = 0;
    uint16_t got = 0;
    size_t ieLen = 0;
    NTSTATUS status;

    wdi->AssocRespFrameLength = 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return 0;
    scratch = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, scratchSize,
                                       APPLE_BCM_WIFI_POOL_TAG);
    if (scratch == NULL)
        return 0;

    RtlZeroMemory(scratch, scratchSize);
    RtlCopyMemory(scratch, kAssocInfo, sizeof(kAssocInfo));
    status = AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_GET_VAR, scratch,
                                 (uint16_t)(sizeof(kAssocInfo) + 64u), scratch,
                                 64u, &got);
    Context->StartTelemetry.assoc_ies_fw_status = (int32_t)status;
    if (NT_SUCCESS(status) && got >= 8u) {
        reqLen = (uint32_t)scratch[0] | ((uint32_t)scratch[1] << 8) |
                 ((uint32_t)scratch[2] << 16) | ((uint32_t)scratch[3] << 24);
        respLen = (uint32_t)scratch[4] | ((uint32_t)scratch[5] << 8) |
                  ((uint32_t)scratch[6] << 16) | ((uint32_t)scratch[7] << 24);
    }

    if (reqLen > 0u && reqLen <= kIesMax && reqLen <= Capacity) {
        RtlZeroMemory(scratch, scratchSize);
        RtlCopyMemory(scratch, kAssocReqIes, sizeof(kAssocReqIes));
        got = 0;
        status = AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_GET_VAR, scratch,
                                     (uint16_t)(sizeof(kAssocReqIes) + reqLen),
                                     scratch, (uint16_t)reqLen, &got);
        if (NT_SUCCESS(status) && got > 0u && got <= kIesMax &&
            (size_t)got <= Capacity) {
            RtlCopyMemory(Out, scratch, got);
            ieLen = got;
        }
    }

    if (respLen > 0u && respLen <= kIesMax) {
        RtlZeroMemory(scratch, scratchSize);
        RtlCopyMemory(scratch, kAssocRespIes, sizeof(kAssocRespIes));
        got = 0;
        status = AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_GET_VAR, scratch,
                                     (uint16_t)(sizeof(kAssocRespIes) + respLen),
                                     scratch, (uint16_t)respLen, &got);
        if (NT_SUCCESS(status) && got > 0u && got <= kIesMax) {
            /* Capability, success status, and AID. */
            wdi->AssocRespFrame[0] = 0x11u;
            wdi->AssocRespFrame[1] = 0x00u;
            wdi->AssocRespFrame[2] = 0x00u;
            wdi->AssocRespFrame[3] = 0x00u;
            wdi->AssocRespFrame[4] = 0x01u;
            wdi->AssocRespFrame[5] = 0xc0u;
            RtlCopyMemory(&wdi->AssocRespFrame[6], scratch, got);
            wdi->AssocRespFrameLength = (uint16_t)(6u + got);
        }
    }

    ExFreePoolWithTag(scratch, APPLE_BCM_WIFI_POOL_TAG);
    return ieLen;
}

/*
 * Build the association-request body and populate its telemetry. Firmware IEs
 * are preferred; otherwise synthesize the body from the join inputs.
 * synthesizes from the join inputs when firmware has none (source=synth). The
 * Capability Information is derived from the negotiated security (ESS, plus the
 * Privacy bit for a secured BSS) rather than hard-coded; Listen Interval is
 * 1 beacon interval for low latency. Returns NDIS_STATUS_SUCCESS only when the total body is a
 * real >4-byte frame; NDIS_STATUS_INVALID_DATA otherwise (len<=4), which the
 * caller must treat as "do not send an empty success".
 */
static NDIS_STATUS
WdiBuildAssociationRequestBody(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    struct apple_bcm_wifi_start_telemetry_v1 *t = &Context->StartTelemetry;
    const size_t bodyCapacity = sizeof(wdi->AssocReqFrame);
    uint8_t *ie = &wdi->AssocReqFrame[4]; /* IEs sit after the 4 fixed bytes */
    const size_t ieCapacity = bodyCapacity - 4u;
    uint16_t capability;
    const uint16_t listenInterval = 0x0001u; /* 1 beacon interval for low latency */
    size_t ieLen = 0;
    uint8_t source = APPLE_BCM_WIFI_ASSOC_SRC_NONE;

    wdi->AssocReqFrameLength = 0;
    wdi->AssocResultState = (uint8_t)AppleBcmAssocResultStateBuilding;

    /* Reset the per-frame telemetry flags/receipt for this attempt. */
    t->assoc_req_has_ssid = 0u;
    t->assoc_req_has_rates = 0u;
    t->assoc_req_has_ext_rates = 0u;
    t->assoc_req_has_rsne = 0u;
    t->assoc_req_has_wmm = 0u;

    /* Capability Information -- reported, not assumed: ESS, plus Privacy for a
     * secured association. */
    capability = 0x0001u; /* ESS */
    if (wdi->ConnectSecurity != (uint8_t)APPLE_BCM_WIFI_SECURITY_OPEN)
        capability |= 0x0010u; /* Privacy */

    /* 1. Firmware's real assoc_req_ies (authoritative). */
    ieLen = WdiFetchFirmwareAssocReqIes(Context, ie, ieCapacity);
    if (ieLen > 0u)
        source = APPLE_BCM_WIFI_ASSOC_SRC_FIRMWARE;

    /* Synthesize the request IEs when firmware does not retain them. */
    if (ieLen == 0u) {
        ieLen = WdiSynthesizeAssocReqIes(Context, ie, ieCapacity);
        if (ieLen > 0u)
            source = APPLE_BCM_WIFI_ASSOC_SRC_SYNTH;
    }

    if (ieLen == 0u) {
        t->assoc_req_frame_mode = APPLE_BCM_WIFI_ASSOC_FRAME_MODE_PRODUCTION;
        t->assoc_req_frame_source = APPLE_BCM_WIFI_ASSOC_SRC_NONE;
        t->assoc_req_fixed_length = 0u;
        t->assoc_req_ie_length = 0u;
        t->assoc_req_total_length = 0u;
        t->assoc_req_capability = capability;
        t->assoc_req_listen_interval = listenInterval;
        t->assoc_req_frame_crc32 = 0u;
        t->assoc_result_generate_status = (int32_t)NDIS_STATUS_INVALID_DATA;
        RtlZeroMemory(t->assoc_req_frame_first_32_bytes,
                      sizeof(t->assoc_req_frame_first_32_bytes));
        wdi->AssocResultState = (uint8_t)AppleBcmAssocResultStateFailed;
        Context->StartTelemetry.assoc_ies_source = APPLE_BCM_WIFI_ASSOC_SRC_NONE;
        Context->StartTelemetry.assoc_req_frame_len = 0;
        return NDIS_STATUS_INVALID_DATA;
    }

    /* Stamp the fixed fields ahead of the IE run. */
    wdi->AssocReqFrame[0] = (uint8_t)(capability & 0xffu);
    wdi->AssocReqFrame[1] = (uint8_t)((capability >> 8) & 0xffu);
    wdi->AssocReqFrame[2] = (uint8_t)(listenInterval & 0xffu);
    wdi->AssocReqFrame[3] = (uint8_t)((listenInterval >> 8) & 0xffu);
    wdi->AssocReqFrameLength = (uint16_t)(4u + ieLen);

    /* v70 receipt. */
    t->assoc_req_frame_mode = APPLE_BCM_WIFI_ASSOC_FRAME_MODE_PRODUCTION;
    t->assoc_req_frame_source = source;
    t->assoc_req_fixed_length = 4u;
    t->assoc_req_ie_length = (uint32_t)ieLen;
    t->assoc_req_total_length = (uint32_t)wdi->AssocReqFrameLength;
    t->assoc_req_capability = capability;
    t->assoc_req_listen_interval = listenInterval;
    t->assoc_req_frame_crc32 =
        WdiCrc32(wdi->AssocReqFrame, wdi->AssocReqFrameLength);
    {
        uint32_t n = wdi->AssocReqFrameLength;

        if (n > sizeof(t->assoc_req_frame_first_32_bytes))
            n = sizeof(t->assoc_req_frame_first_32_bytes);
        RtlZeroMemory(t->assoc_req_frame_first_32_bytes,
                      sizeof(t->assoc_req_frame_first_32_bytes));
        RtlCopyMemory(t->assoc_req_frame_first_32_bytes, wdi->AssocReqFrame, n);
    }

    /* Source 1 is firmware; source 2 is synthesized from connect inputs. */
    Context->StartTelemetry.assoc_ies_source = source;
    Context->StartTelemetry.assoc_req_frame_len = wdi->AssocReqFrameLength;
    Context->StartTelemetry.assoc_resp_frame_len = wdi->AssocRespFrameLength;

    if (wdi->AssocReqFrameLength <= 4u) {
        t->assoc_result_generate_status = (int32_t)NDIS_STATUS_INVALID_DATA;
        wdi->AssocResultState = (uint8_t)AppleBcmAssocResultStateFailed;
        return NDIS_STATUS_INVALID_DATA;
    }
    /* A real >4-byte body was built; the TLV generate happens in the worker and
     * only overwrites this on an actual generate failure. */
    t->assoc_result_generate_status = (int32_t)NDIS_STATUS_SUCCESS;
    return NDIS_STATUS_SUCCESS;
}

static NTSTATUS
WdiQueueWork(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, UINT16 MessageId,
             const struct apple_bcm_wifi_scan_request *ScanRequest,
             const struct apple_bcm_wifi_iovar_op *Ops, size_t OpCount,
             const struct apple_bcm_wifi_iovar_op *JoinFallbackOp,
             WIFIREQUEST CompletionRequest, UINT16 CompletionPortId,
             UINT32 CompletionTransactionId);

static VOID
WdiCompleteConnectWorker(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                         BOOLEAN Success)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    APPLE_BCM_WIFI_WDI_TASK task;
    WDI_INDICATION_ASSOCIATION_RESULT_LIST assocList;
    WDI_ASSOCIATION_RESULT_CONTAINER assoc;
    struct ArrayOfElementsOfWDI_ASSOCIATION_RESULT_CONTAINER assocArray;
    TLV_CONTEXT tlv;
    UINT8 *generated = NULL;
    ULONG generatedLength = 0;
    NDIS_STATUS ndisStatus;
    WDI_PHY_TYPE activePhyType;
    BOOLEAN associationDelivered = FALSE;

    task = WdiTaskRelease(Context, &wdi->ConnectTask, WDI_TASK_CONNECT);
    if (task.MessageId == 0)
        return;

    if (Success && WdiBuildAssociationRequestBody(Context) !=
                       NDIS_STATUS_SUCCESS) {
        WDI_LOG(DPFLTR_WARNING_LEVEL, "%s",
                "association succeeded without usable request IEs; failing "
                "the completion instead of sending an invalid result\n");
        Success = FALSE;
    }

    /*
     * The model requires the per-BSS association result BEFORE the
     * CONNECT_COMPLETE M4, for both successful and failed attempts. Sending
     * only the M4 leaves the stack without a reason for a failure and without
     * negotiated cipher/AKM state for a success.
     */
    RtlZeroMemory(&assocList, sizeof(assocList));
    RtlZeroMemory(&assoc, sizeof(assoc));
    RtlZeroMemory(&assocArray, sizeof(assocArray));

    RtlCopyMemory(assoc.BSSID.Address, wdi->ConnectBssid,
                  sizeof(assoc.BSSID.Address));
    /* 0.139.0.0: the local (station) MAC this association uses is Port.
     * CurrentMac -- the same address firmware holds in cur_etheraddr. Record
     * it so the reset MAC -> connect identity chain is checkable. */
    RtlCopyMemory(Context->StartTelemetry.connect_association_local_mac,
                  Context->MacAddress, 6);
    assoc.AssociationResultParameters.AssociationStatus =
        Success ? WDI_ASSOC_STATUS_SUCCESS : WDI_ASSOC_STATUS_FAILURE;
    assoc.AssociationResultParameters.StatusCode = Success ? 0u : 1u;
    assoc.AssociationResultParameters.ReAssociation = FALSE;
    /*
     * Report the REAL band the association is on (from the connect task's BSS
     * entry). Left 0 (unspecified) this reads as an invalid band to WlanSvc,
     * which -- together with a mismatched link-info band -- can make it treat
     * the associated network as "not available". WDI_BAND_ID (1=2.4, 2=5,
     * 5=6 GHz); 0 only when the connect carried no channel info.
     */
    assoc.AssociationResultParameters.BandID = (WDI_BAND_ID)wdi->ConnectBandId;
    /*
     * REPORT WHAT WAS ACTUALLY NEGOTIATED, AND GATE THE PORT (0.32.0.0).
     *
     * Both of these were hard-coded for the open-network-only era and both
     * are wrong for WPA2:
     *
     *   - the cipher triplet said NONE, so the stack would have believed an
     *     encrypted BSS was open;
     *   - PortAuthorized was TRUE on every success. For a secured network the
     *     port is NOT authorized at association time: the 4-way handshake has
     *     not run, no keys exist, and only EAPOL may cross. Declaring it
     *     authorized invites the stack to send data frames that firmware
     *     cannot encrypt.
     *
     * For WPA2 the port is opened later, when WDI_SET_ADD_CIPHER_KEYS has
     * installed the keys -- see WdiHandleAddCipherKeys().
     */
    if (APPLE_BCM_WIFI_SECURITY_IS_HOST_RSN(wdi->ConnectSecurity)) {
        BOOLEAN reportBip = FALSE;

        assoc.AssociationResultParameters.AuthAlgorithm =
            (wdi->ConnectAuthAlgo != 0u)
                ? (WDI_AUTH_ALGORITHM)wdi->ConnectAuthAlgo
                : WDI_AUTH_ALGO_RSNA_PSK;
        assoc.AssociationResultParameters.UnicastCipherAlgorithm =
            WDI_CIPHER_ALGO_CCMP;
        assoc.AssociationResultParameters.MulticastDataCipherAlgorithm =
            WDI_CIPHER_ALGO_CCMP;
        /*
         * 802.11w (0.99.0.0, updated 0.150.0.0 for WPA2/WPA3-Enterprise):
         * report BIP-CMAC-128 whenever MFP was actually negotiated -- either
         * via an OS-provided RSNE, a WPA3-Enterprise association (PMF mandatory),
         * or a PMF-capable AP when the connect sequence enabled MFP (including
         * checking the firmware-reported AssocReqFrame RSNE). Plain non-MFP APs
         * continue to report WDI_CIPHER_ALGO_NONE.
         */
        if (wdi->ConnectMfpFromRsne != (uint8_t)APPLE_BCM_WIFI_MFP_NONE) {
            reportBip = TRUE;
        } else if (wdi->ConnectMfp != (uint8_t)APPLE_BCM_WIFI_MFP_NONE &&
                   (wdi->ConnectBssMfpCapable != 0u ||
                    wdi->ConnectAuthAlgo == (uint32_t)WDI_AUTH_ALGO_WPA3_ENT)) {
            reportBip = TRUE;
        } else if (wdi->ConnectMfp != (uint8_t)APPLE_BCM_WIFI_MFP_NONE &&
                   wdi->AssocReqFrameLength > 4u) {
            size_t rsnLen = 0;
            const uint8_t *rsnBody = AppleBcmWifiFindIe(
                wdi->AssocReqFrame + 4u, wdi->AssocReqFrameLength - 4u, 48u,
                &rsnLen);
            struct apple_bcm_wifi_rsn_info assocRsn;
            if (rsnBody != NULL &&
                AppleBcmWifiParseRsnBody(rsnBody, rsnLen, &assocRsn) &&
                assocRsn.has_rsn_caps != 0u &&
                (assocRsn.rsn_caps & 0x00c0u) != 0u) {
                reportBip = TRUE;
            }
        }
        assoc.AssociationResultParameters.MulticastMgmtCipherAlgorithm =
            reportBip ? WDI_CIPHER_ALGO_BIP : WDI_CIPHER_ALGO_NONE;
        assoc.AssociationResultParameters.PortAuthorized = FALSE;
    } else {
        assoc.AssociationResultParameters.AuthAlgorithm =
            WDI_AUTH_ALGO_80211_OPEN;
        assoc.AssociationResultParameters.UnicastCipherAlgorithm =
            WDI_CIPHER_ALGO_NONE;
        assoc.AssociationResultParameters.MulticastDataCipherAlgorithm =
            WDI_CIPHER_ALGO_NONE;
        assoc.AssociationResultParameters.MulticastMgmtCipherAlgorithm =
            WDI_CIPHER_ALGO_NONE;
        assoc.AssociationResultParameters.PortAuthorized =
            Success ? TRUE : FALSE;
    }

    /*
     * The association request/response frame bodies (0.109.0.0). The request
     * frame is what unlocks WifiCx's association-success processing (see the
     * WdiFetchAssocFrames header); the response frame is best-effort, real
     * when firmware reports it. Both point into per-device state that
     * outlives the synchronous generate below.
     */
    if (Success && wdi->AssocReqFrameLength > 0) {
        assoc.Optional.AssociationRequestFrame_IsPresent = 1;
        assoc.AssociationRequestFrame.ElementCount = wdi->AssocReqFrameLength;
        assoc.AssociationRequestFrame.pElements = wdi->AssocReqFrame;
        assoc.AssociationRequestFrame.MemoryInternallyAllocated = FALSE;
    }
    if (Success && wdi->AssocRespFrameLength > 0) {
        assoc.Optional.AssociationResponseFrame_IsPresent = 1;
        assoc.AssociationResponseFrame.ElementCount =
            wdi->AssocRespFrameLength;
        assoc.AssociationResponseFrame.pElements = wdi->AssocRespFrame;
        assoc.AssociationResponseFrame.MemoryInternallyAllocated = FALSE;
    }

    /*
     * ActivePhyTypeList is NOT optional: the model requires WDI_TLV_PHY_TYPE_
     * LIST in every association result container since WDI 1.1.4
     * (WiFiCxModel.xml:1786, no optional attribute). Left empty it can fail
     * TLV generation or WifiCx's parse outright -- either way no association
     * completion reaches WlanSvc. One entry, derived from the associated
     * band (5 GHz VHT / 6 GHz HE / 2.4 GHz HT): the honest PHY for this AP;
     * a finer answer needs a firmware rate/phy query this driver doesn't
     * make yet.
     */
    activePhyType = AppleBcmWifiSelectActivePhyType(Context);
    assoc.ActivePhyTypeList.ElementCount = 1;
    assoc.ActivePhyTypeList.pElements = &activePhyType;
    assoc.ActivePhyTypeList.MemoryInternallyAllocated = FALSE;

    assocArray.ElementCount = 1;
    assocArray.pElements = &assoc;
    assocArray.MemoryInternallyAllocated = FALSE;
    assocList.AssociationResults = assocArray;

    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = GenerateWdiIndicationAssociationResult(
        &assocList, (ULONG)sizeof(WDI_MESSAGE_HEADER), &tlv, &generatedLength,
        &generated);
    Context->StartTelemetry.assoc_result_gen_status = (int32_t)ndisStatus;
    if (ndisStatus != NDIS_STATUS_SUCCESS)
        Context->StartTelemetry.assoc_result_generate_status =
            (int32_t)ndisStatus;
    if (ndisStatus == NDIS_STATUS_SUCCESS) {
        NTSTATUS sendStatus = WdiIndicateGenerated(
            Context, WDI_INDICATION_ASSOCIATION_RESULT, task.PortId,
            WDI_TRANSACTION_ID_UNSOLICIT, NDIS_STATUS_SUCCESS, generated,
            generatedLength);
        FreeGenerated(generated);
        Context->StartTelemetry.assoc_result_sent++;
        Context->StartTelemetry.assoc_result_portid = task.PortId; /* v67 */
        Context->StartTelemetry.connect_step_mask |=
            APPLE_BCM_WIFI_CSTEP_ASSOC_SENT;
        /*
         * v70 delivery accounting (0.141.0.0). The AssocResultState reaches
         * Sent ONLY here, after an ASSOCIATION_RESULT was actually handed to
         * WifiDeviceReceiveIndication -- never as an early reservation. The
         * per-connect send count is capped so the send_count<=1 invariant is
         * enforced in code, not merely asserted.
         */
        Context->StartTelemetry.assoc_result_send_status = (int32_t)sendStatus;
        if (NT_SUCCESS(sendStatus)) {
            associationDelivered = TRUE;
            if (wdi->AssocResultSendCount < 0xffu)
                wdi->AssocResultSendCount++;
            NT_ASSERT(wdi->AssocResultSendCount <= 1u);
            wdi->AssocResultState = (uint8_t)AppleBcmAssocResultStateSent;
        } else {
            wdi->AssocResultState = (uint8_t)AppleBcmAssocResultStateFailed;
        }
        Context->StartTelemetry.assoc_result_send_count =
            wdi->AssocResultSendCount;

        if (Success && associationDelivered)
            AppleBcmWifiSetOperationalMedia(
                Context, MediaConnectStateConnected,
                AppleBcmWifiMediaSetStageAfterAssociationResult, FALSE);
    } else {
        WdiRecordRefusal(Context, WDI_INDICATION_ASSOCIATION_RESULT,
                         APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED);
        Context->StartTelemetry.assoc_result_send_status =
            (int32_t)STATUS_UNSUCCESSFUL;
        wdi->AssocResultState = (uint8_t)AppleBcmAssocResultStateFailed;
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "GenerateWdiIndicationAssociationResult failed 0x%08lx; the "
                "stack will see the connect completion with no association "
                "detail\n", (ULONG)ndisStatus);
    }

    /*
     * DATAPATH ACTIVATION (0.107.0.0): WDI_INDICATION_LINK_STATE_CHANGE is
     * sent here in the reference driver's position -- after ASSOCIATION_RESULT,
     * before completing M3 and before the CONNECT_COMPLETE M4.
     *
     * 0.118: target the WiFiCx-assigned PORT ID (Wdi.WifiCxPortId).
     *
     * 0.121: the AP peer the LINK_STATE_CHANGE handler looks up in
     * [PORT+0x360] is already in place -- AppleBcmWifiServicePendingPeer ran
     * WifiAdapterAddPeer with the AP BSSID before calling this function, and
     * that AddPeer is the unique populator of exactly that collection (see the
     * removed-id-55 note above). So we go straight to the LINK_STATE_CHANGE;
     * the 0.119/0.120 id-55 send that used to sit here was REMOVED because its
     * handler REMOVES the peer AddPeer had just placed.
     */
    if (Success)
        WdiSendLinkStateChange(Context, Context->Wdi.WifiCxPortId);

    /*
     * REFERENCE ORDER: COMPLETE M3, THEN SEND M4 (0.130.0.0).
     *
     * The WiFiCx sample is unambiguous. ExecuteSteps() (wifitransition.cpp)
     * calls WifiIhvNotifyM3Completion -> WifiRequestComplete (the M3 request)
     * FIRST, and only after that does RunTransition() call
     * WifiIhvSendM4IndicationToOs -> WifiDeviceReceiveIndication(CONNECT_COMPLETE)
     * (the M4). The comment in wifirequest.cpp states it plainly:
     * "OS expects M3 before the M4."
     *
     * The 0.126-0.129 deferred-M3 experiment (send M4, THEN complete M3)
     * inverted this on a false premise -- that WiFiCx's per-transaction M4
     * routing node is torn down the instant M3 completes. The reference
     * disproves it: the reference completes M3 first and the port still
     * transitions to connected, so the routing node does NOT depend on the
     * request staying outstanding. Restored to the reference order. The M4
     * still carries the connect task's TransactionId (task.TransactionId,
     * cached in the local copy before the request is completed).
     */
    WdiCompleteHeldTask(Context, &task,
                        Success ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE);
    Context->StartTelemetry.connect_step_mask |= APPLE_BCM_WIFI_CSTEP_M3_DONE;

    (VOID)WdiIndicateHeaderOnly(Context, WDI_INDICATION_CONNECT_COMPLETE,
                                task.PortId, task.TransactionId,
                                Success ? NDIS_STATUS_SUCCESS
                                        : NDIS_STATUS_FAILURE);
    /* v67: record exactly what the CONNECT_COMPLETE M4 carried, for the
     * PortId-consistency check against connect_task_portid / assoc / lsc. */
    Context->StartTelemetry.connect_complete_portid = task.PortId;
    Context->StartTelemetry.connect_complete_txid = task.TransactionId;
    Context->StartTelemetry.connect_complete_sent++;
    Context->StartTelemetry.connect_step_mask |= APPLE_BCM_WIFI_CSTEP_M4_SENT;

    /*
     * CONNECT_COMPLETE remains before key installation. The host security FSM
     * needs this completion to exchange EAPOL, and ADD_CIPHER_KEYS is itself
     * serialized with the connect task. Waiting for keys here would deadlock.
     * Release an early buffered M1 only after the successful M4 is on its way.
     */
    if (Success && associationDelivered) {
        KIRQL irql;

        KeAcquireSpinLock(&Context->WdiLock, &irql);
        wdi->StationAssociated = 1u;
        wdi->AssociatedPortId = task.PortId;
        KeReleaseSpinLock(&Context->WdiLock, irql);
        AppleBcmWifiReleaseBufferedEapol(Context);
        if (wdi->ConnectSecurity == (uint8_t)APPLE_BCM_WIFI_SECURITY_OPEN) {
            if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
                AppleBcmWifiHwConfigureConnectedLink(Context,
                                                     wdi->ConnectBssid);
            } else {
                (VOID)WdiQueueWork(Context, APPLE_BCM_WIFI_WORK_CONFIGURE_LINK,
                                   NULL, NULL, 0, NULL, NULL, 0, 0);
            }
        }
    } else {
        KIRQL irql;

        KeAcquireSpinLock(&Context->WdiLock, &irql);
        wdi->StationAssociated = 0u;
        KeReleaseSpinLock(&Context->WdiLock, irql);
        AppleBcmWifiSetOperationalMedia(
            Context, MediaConnectStateDisconnected,
            AppleBcmWifiMediaSetStageAssociationFailure, FALSE);
        AppleBcmWifiClearBufferedEapol(Context, TRUE);
    }

}

/* ==========================================================================
 * Per-port MAC apply (0.139.0.0)
 *
 * WiFiCx assigns the station MAC through SET_ADAPTER_CONFIGURATION.MacAddress
 * and then, per port, DOT11_RESET.ResetMACAddress. Ignoring it left firmware's
 * cur_etheraddr diverged from the MAC WiFiCx's port state machine believed the
 * port owns, so CONNECT_COMPLETE never advanced the port to operational and the
 * WPA2 4-way handshake timed out. These helpers program cur_etheraddr, read it
 * back, and -- only on a byte-for-byte match -- move Port.CurrentMac and the
 * NetAdapterCx current address to the requested value. Firmware write plus
 * readback is the real success gate; a failed apply is never reported as
 * success.
 * ========================================================================== */

/*
 * A MAC is usable as a station address only if it is unicast and not a reserved
 * form: reject all-zero and broadcast, reject any group/multicast address (low
 * bit of byte 0 set). The locally-administered bit (bit 1 of byte 0) is allowed
 * -- WiFiCx routinely assigns locally-administered unicast station MACs.
 */
static BOOLEAN
WdiMacIsValidUnicast(const uint8_t Mac[6])
{
    static const uint8_t zero[6] = { 0, 0, 0, 0, 0, 0 };
    static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

    if (RtlEqualMemory(Mac, zero, 6))
        return FALSE;
    if (RtlEqualMemory(Mac, bcast, 6))
        return FALSE;
    if ((Mac[0] & 0x01u) != 0u) /* group/multicast bit */
        return FALSE;
    return TRUE;
}

/* GET the firmware's cur_etheraddr as 6 raw bytes (mirrors the read in
 * AppleBcmWifiEvtCreateAdapter). PASSIVE_LEVEL. */
static NTSTATUS
WdiReadFirmwareMac(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, uint8_t Out[6])
{
    static const char kCurEtherAddr[] = "cur_etheraddr";
    UCHAR request[sizeof(kCurEtherAddr) + 6];
    UCHAR address[6];
    uint16_t responseLength = 0;
    NTSTATUS status;

    RtlZeroMemory(request, sizeof(request));
    RtlCopyMemory(request, kCurEtherAddr, sizeof(kCurEtherAddr));
    status = AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_GET_VAR, request,
                                 (uint16_t)sizeof(request), address,
                                 (uint16_t)sizeof(address), &responseLength);
    if (NT_SUCCESS(status) && responseLength < sizeof(address))
        status = STATUS_DEVICE_DATA_ERROR;
    if (NT_SUCCESS(status))
        RtlCopyMemory(Out, address, sizeof(address));
    return status;
}

/* SET the firmware's cur_etheraddr to a 6-byte MAC (raw blob, no integer
 * conversion). PASSIVE_LEVEL. */
static NTSTATUS
WdiSetFirmwareMac(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, const uint8_t Mac[6])
{
    struct apple_bcm_wifi_iovar_op op;

    RtlZeroMemory(&op, sizeof(op));
    BuildSetMacAddressOp(&op, Mac);
    return AppleBcmWifiHwRunIovarOps(Context, &op, 1);
}

/*
 * Program the requested MAC to firmware, read it back, and -- only when the SET
 * succeeded, the GET succeeded, and the readback matches byte-for-byte -- adopt
 * it as Port.CurrentMac and push it to NetAdapterCx as the CURRENT address (the
 * PERMANENT address is never touched here). Records the shared MAC-apply
 * telemetry. Returns SUCCESS only when the firmware genuinely holds the
 * requested MAC. PASSIVE_LEVEL (firmware iovars and
 * NetAdapterSetCurrentLinkLayerAddress are PASSIVE-only).
 */
static NTSTATUS
WdiApplyVerifiedMac(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                    const uint8_t Requested[6], uint8_t MacSource)
{
    struct apple_bcm_wifi_start_telemetry_v1 *t = &Context->StartTelemetry;
    uint8_t before[6];
    uint8_t readback[6];
    NTSTATUS setStatus;
    NTSTATUS getStatus;
    BOOLEAN verified;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

    t->reset_mac_source = MacSource;

    /* firmware_mac_before is diagnostic only; a failed GET here does not
     * change the outcome. */
    RtlZeroMemory(before, sizeof(before));
    if (NT_SUCCESS(WdiReadFirmwareMac(Context, before)))
        RtlCopyMemory(t->firmware_mac_before, before, 6);

    setStatus = WdiSetFirmwareMac(Context, Requested);
    t->firmware_set_mac_status = (int32_t)setStatus;

    RtlZeroMemory(readback, sizeof(readback));
    getStatus = WdiReadFirmwareMac(Context, readback);
    t->firmware_get_mac_status = (int32_t)getStatus;
    RtlCopyMemory(t->firmware_mac_readback, readback, 6);

    verified = (BOOLEAN)(NT_SUCCESS(setStatus) && NT_SUCCESS(getStatus) &&
                         RtlEqualMemory(readback, Requested, 6));
    t->firmware_mac_verified = verified ? 1u : 0u;
    t->netadapter_current_mac_applied = 0u;

    if (!verified) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "cur_etheraddr apply FAILED (set=0x%08lx get=0x%08lx "
                "readback %02x:%02x:%02x:%02x:%02x:%02x); Port.CurrentMac "
                "unchanged\n",
                (ULONG)setStatus, (ULONG)getStatus, readback[0], readback[1],
                readback[2], readback[3], readback[4], readback[5]);
        RtlCopyMemory(t->port_current_mac, Context->MacAddress, 6);
        return NT_SUCCESS(setStatus) ? STATUS_DEVICE_DATA_ERROR : setStatus;
    }

    /* Firmware genuinely holds the requested MAC: it is now the active port
     * identity for firmware traffic AND for LINK_INFO's LocalLinkMAC. */
    RtlCopyMemory(Context->MacAddress, Requested, 6);
    Context->MacAddressValid = TRUE;

    if (Context->Adapter != NULL) {
        NET_ADAPTER_LINK_LAYER_ADDRESS linkAddress;
        NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(
            &linkAddress, sizeof(Context->MacAddress), Context->MacAddress);
        NetAdapterSetCurrentLinkLayerAddress(Context->Adapter, &linkAddress);
        t->netadapter_current_mac_applied = 1u;
    }

    t->mac_generation++;
    RtlCopyMemory(t->port_current_mac, Context->MacAddress, 6);
    WDI_LOG(DPFLTR_INFO_LEVEL,
            "Port.CurrentMac now %02x:%02x:%02x:%02x:%02x:%02x (source %u, "
            "mac_generation %lu)\n",
            Requested[0], Requested[1], Requested[2], Requested[3],
            Requested[4], Requested[5], MacSource,
            (ULONG)t->mac_generation);
    return STATUS_SUCCESS;
}

/*
 * Return the station port to its INIT (clean, disconnected) substate: drop the
 * cached connect target, the association/cipher/MFP cache, the associated
 * band/channel, the cached association frames, and the optimistic-connect
 * safety net. Called from the DOT11_RESET completion so no stale per-port
 * state survives into the next connect.
 */
static VOID
WdiResetPortStateToInit(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;

    RtlZeroMemory(wdi->ConnectBssid, sizeof(wdi->ConnectBssid));
    RtlZeroMemory(wdi->ConnectSsid, sizeof(wdi->ConnectSsid));
    wdi->ConnectSsidLength = 0;
    wdi->ConnectSecurity = (uint8_t)APPLE_BCM_WIFI_SECURITY_OPEN;
    wdi->ConnectMfp = (uint8_t)APPLE_BCM_WIFI_MFP_NONE;
    wdi->ConnectMfpFromRsne = (uint8_t)APPLE_BCM_WIFI_MFP_NONE;
    wdi->ConnectAuthAlgo = (uint32_t)WDI_AUTH_ALGO_80211_OPEN;
    wdi->ConnectBssMfpCapable = 0u;
    wdi->ConnectPairwiseKeyInstalled = 0u;
    wdi->ConnectHasPmkid = 0u;
    RtlZeroMemory(wdi->ConnectPmkid, sizeof(wdi->ConnectPmkid));
    wdi->ConnectChannelNumber = 0;
    wdi->ConnectBandId = 0;
    wdi->ConnectReqIesLength = 0;
    wdi->AssocReqFrameLength = 0;
    wdi->AssocRespFrameLength = 0;
    wdi->StationAssociated = 0;
    wdi->AssociatedPortId = 0;
    AppleBcmWifiHwResetPendingEapolTx(Context);
}

VOID
AppleBcmWifiWdiReapplyMacAfterReattach(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    if (Context == NULL || !Context->MacAddressValid)
        return;

    /* Freshly booted BCM4388 firmware invents a random locally-administered
     * MAC; re-program our authoritative active MAC because EvtCreateAdapter
     * will not re-run on an in-place S4 cold re-attach. */
    (VOID)WdiApplyVerifiedMac(Context, Context->MacAddress,
                              APPLE_BCM_WIFI_MAC_SOURCE_PERMANENT);
}

VOID
AppleBcmWifiWdiNotifyPostReattachDisconnect(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    KIRQL irql;

    if (Context == NULL)
        return;

    /* Reset staged RX & pre-auth EAPOL buffers from before S4. */
    AppleBcmWifiClearBufferedEapol(Context, TRUE);
    KeAcquireSpinLock(&Context->RxStageLock, &irql);
    Context->RxStageHead = 0;
    Context->RxStageTail = 0;
    KeReleaseSpinLock(&Context->RxStageLock, irql);

    /* If the station was associated before S4, tell WlanSvc that the link
     * dropped so it auto-reconnects immediately on the freshly booted radio. */
    if (Context->Wdi.StationAssociated != 0u) {
        (VOID)AppleBcmWifiWdiIndicateUnsolicitedDisconnect(
            Context, APPLE_BCM_WIFI_UNSOLICITED_DISASSOC, NULL);
    }
    WdiResetPortStateToInit(Context);
    AppleBcmWifiSetOperationalMedia(Context, MediaConnectStateDisconnected,
                                    AppleBcmWifiMediaSetStageDisconnect, TRUE);
}

/*
 * The firmware-event connect completion (link-up success, or a firmware-
 * reported join failure).
 */
VOID
AppleBcmWifiWdiCompleteConnect(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               BOOLEAN Success)
{
    WdiCompleteConnectWorker(Context, Success);
}

VOID
AppleBcmWifiWdiCompleteDisconnect(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    APPLE_BCM_WIFI_WDI_TASK task;

    WDI_INDICATION_DISASSOCIATION_PARAMETERS disassoc;
    TLV_CONTEXT tlv;
    UINT8 *generated = NULL;
    ULONG generatedLength = 0;
    NDIS_STATUS ndisStatus;

    task = WdiTaskRelease(Context, &wdi->ConnectTask, WDI_TASK_DISCONNECT);
    if (task.MessageId == 0) {
        return;
    }

    {
        KIRQL irql;

        KeAcquireSpinLock(&Context->WdiLock, &irql);
        wdi->StationAssociated = 0u;
        KeReleaseSpinLock(&Context->WdiLock, irql);
    }

    /*
     * The model requires the unsolicited DISASSOCIATION before the
     * DISCONNECT_COMPLETE M4, and requires per-peer state to be gone by then.
     * Sending only the M4 leaves the stack believing the peer may still be
     * associated.
     */
    RtlZeroMemory(&disassoc, sizeof(disassoc));
    RtlCopyMemory(disassoc.DisconnectIndicationParameters.MacAddress.Address,
                  wdi->ConnectBssid,
                  sizeof(disassoc.DisconnectIndicationParameters.MacAddress
                             .Address));

    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = GenerateWdiIndicationDisassociation(
        &disassoc, (ULONG)sizeof(WDI_MESSAGE_HEADER), &tlv, &generatedLength,
        &generated);
    if (ndisStatus == NDIS_STATUS_SUCCESS) {
        (VOID)WdiIndicateGenerated(Context, WDI_INDICATION_DISASSOCIATION,
                                   task.PortId, WDI_TRANSACTION_ID_UNSOLICIT,
                                   NDIS_STATUS_SUCCESS, generated,
                                   generatedLength);
        FreeGenerated(generated);
    } else {
        WdiRecordRefusal(Context, WDI_INDICATION_DISASSOCIATION,
                         APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED);
    }

    (VOID)WdiIndicateHeaderOnly(Context, WDI_INDICATION_DISCONNECT_COMPLETE,
                                task.PortId, task.TransactionId,
                                NDIS_STATUS_SUCCESS);

    /* Complete the held M3 after DISCONNECT_COMPLETE (0.126.0.0), same reason
     * as the connect path -- keep the per-transaction node alive for the M4. */
    WdiCompleteHeldTask(Context, &task, NDIS_STATUS_SUCCESS);

    AppleBcmWifiSetOperationalMedia(
        Context, MediaConnectStateDisconnected,
        AppleBcmWifiMediaSetStageDisconnect, FALSE);
    AppleBcmWifiClearBufferedEapol(Context, TRUE);
}

/*
 * DOT11_RESET completion, run from the reset work item at PASSIVE_LEVEL AFTER
 * the firmware reset op (the disassoc) has run. Success reflects that op. When
 * WiFiCx supplied a ResetMACAddress this is where it is finally applied: program
 * cur_etheraddr, read it back, verify, and only then move Port.CurrentMac and
 * the NetAdapterCx current address -- ordering the MAC set AFTER the reset so a
 * reset that restores the default MAC cannot clobber it, and so the redundant
 * in-reset disassoc (which ran first) can never disturb the fresh identity. A
 * failed firmware set/readback is NOT followed by a success completion. The
 * port is returned to INIT before the M4 either way.
 */
VOID
AppleBcmWifiWdiCompleteDot11Reset(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  BOOLEAN Success)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    struct apple_bcm_wifi_start_telemetry_v1 *t = &Context->StartTelemetry;
    APPLE_BCM_WIFI_WDI_TASK task =
        WdiTaskRelease(Context, &wdi->ConnectTask, WDI_TASK_DOT11_RESET);
    BOOLEAN finalSuccess = Success;
    NDIS_STATUS m4Status;

    if (task.MessageId == 0) {
        return;
    }

    {
        KIRQL irql;

        KeAcquireSpinLock(&Context->WdiLock, &irql);
        wdi->StationAssociated = 0u;
        KeReleaseSpinLock(&Context->WdiLock, irql);
    }

    AppleBcmWifiSetOperationalMedia(
        Context, MediaConnectStateDisconnected,
        AppleBcmWifiMediaSetStageReset, FALSE);
    AppleBcmWifiClearBufferedEapol(Context, TRUE);

    t->reset_port_id = task.PortId;
    t->reset_transaction_id = task.TransactionId;

    if (wdi->ResetMacPending) {
        /* The MAC apply (firmware iovars + NetAdapterSetCurrentLinkLayerAddress)
         * is PASSIVE-only; the reset work item runs here. */
        NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
        RtlCopyMemory(t->reset_previous_active_mac, Context->MacAddress, 6);
        t->reset_mac_present = 1u;
        if (Success) {
            NTSTATUS applyStatus = WdiApplyVerifiedMac(
                Context, wdi->ResetRequestedMac,
                APPLE_BCM_WIFI_MAC_SOURCE_DOT11_RESET);
            finalSuccess = (BOOLEAN)NT_SUCCESS(applyStatus);
        } else {
            /* The firmware reset op itself failed; leave the MAC untouched and
             * fail the reset rather than lie about the identity. */
            finalSuccess = FALSE;
        }
        wdi->ResetMacPending = 0;
        RtlZeroMemory(wdi->ResetRequestedMac, sizeof(wdi->ResetRequestedMac));
    } else {
        /* No ResetMACAddress: the disassoc reset does not touch cur_etheraddr,
         * so the existing Port.CurrentMac is preserved with nothing to reapply. */
        t->reset_mac_present = 0u;
    }

    /* Return the port to a clean INIT substate before the completion. */
    WdiResetPortStateToInit(Context);
    RtlCopyMemory(t->port_current_mac, Context->MacAddress, 6);

    m4Status = finalSuccess ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE;
    (VOID)WdiIndicateHeaderOnly(Context, WDI_INDICATION_DOT11_RESET_COMPLETE,
                                task.PortId, task.TransactionId, m4Status);
    t->reset_m4_status = (int32_t)m4Status;

    /* Complete the held M3 after DOT11_RESET_COMPLETE (0.126.0.0). */
    WdiCompleteHeldTask(Context, &task, m4Status);
    t->reset_m3_status = (int32_t)m4Status;
}

/* ==========================================================================
 * Deferred (PASSIVE_LEVEL) command execution
 * ========================================================================== */

typedef struct _APPLE_BCM_WIFI_WDI_WORK_CONTEXT {
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Device;
    UINT16 MessageId;
    struct apple_bcm_wifi_scan_request ScanRequest;
    struct apple_bcm_wifi_iovar_op Ops[APPLE_BCM_WIFI_CONNECT_MAX_OPS];
    size_t OpCount;
    /*
     * CONNECT only (0.74.0.0): the direct BRCMF_C_SET_SSID join for the
     * same target, built at dispatch time alongside the sequence. Issued
     * when -- and only when -- the trailing "join" iovar op fails:
     * brcmf_cfg80211_connect() falls back to SET_SSID on ANY error from the
     * join iovar (cfg80211.c:2320-2360), which is how firmware without the
     * iovar (or rejecting the negotiated struct version) still associates.
     */
    struct apple_bcm_wifi_iovar_op JoinFallbackOp;
    BOOLEAN HasJoinFallback;
    /*
     * APPLE_BCM_WIFI_WORK_APPLY_ADAPTER_MAC only (0.139.0.0): a MAC to apply at
     * PASSIVE_LEVEL when SET_ADAPTER_CONFIGURATION arrives after the NETADAPTER
     * already exists. Carries the port/interface identity implicitly (the
     * primary STA interface behind Context->Adapter).
     */
    UINT8 ApplyMac[6];
    UINT8 ApplyMacSource;
    char ApplyCountry[2];
    /*
     * ADD_CIPHER_KEYS only (0.147.0.0): retain the WiFiCx request until the
     * PASSIVE_LEVEL wsec_key sequence has actually finished. Completing M3 at
     * dispatch time let the serialized command stream issue the next key
     * while the firmware's single-IOCTL channel was still occupied; the
     * losing work item got STATUS_DEVICE_BUSY and silently left (typically)
     * the GTK uninstalled. Key material exists only in the encoded Ops[].
     */
    WIFIREQUEST CompletionRequest;
    UINT16 CompletionPortId;
    UINT32 CompletionTransactionId;
    uint32_t ConnectGeneration;
} APPLE_BCM_WIFI_WDI_WORK_CONTEXT, *PAPPLE_BCM_WIFI_WDI_WORK_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BCM_WIFI_WDI_WORK_CONTEXT,
                                   AppleBcmWifiWdiGetWorkContext)

static VOID
AppleBcmWifiWdiEvtWorkItem(WDFWORKITEM WorkItem)
{
    PAPPLE_BCM_WIFI_WDI_WORK_CONTEXT work =
        AppleBcmWifiWdiGetWorkContext(WorkItem);
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context = work->Device;
    NTSTATUS status;

    switch (work->MessageId) {
    case WDI_TASK_SCAN:
        status = WdiScanSubmit(context, &work->ScanRequest);
        if (!NT_SUCCESS(status)) {
            /* The M3 already told the stack the scan started, so the only way
             * to report this is the M4. */
            AppleBcmWifiWdiCompleteScan(context, FALSE);
        }
        break;

    case WDI_TASK_CONNECT: {
        /*
         * Op by op rather than through AppleBcmWifiHwRunIovarOps, because
         * exactly one op has a defined recovery: the LAST one is always the
         * "join" iovar (AppleBcmWifiBuildConnectSequenceEx emits it last),
         * and a failed join falls back to the direct BRCMF_C_SET_SSID form
         * exactly as the reference does (cfg80211.c:2320-2360). A failure
         * anywhere earlier aborts the sequence unchanged -- firmware
         * half-configured for a join it will not be asked to make.
         */
        size_t index;

        status = STATUS_SUCCESS;
        for (index = 0; index < work->OpCount; index++) {
            status = AppleBcmWifiHwIoctl(context, work->Ops[index].command,
                                         work->Ops[index].payload,
                                         work->Ops[index].payload_length,
                                         NULL, 0, NULL);
            if (NT_SUCCESS(status))
                continue;
            /* "bip" is advisory on BCM4388 firmware (which defaults to
             * BIP-CMAC-128 when mfp > 0); do not abort the whole join if the
             * firmware rejects the explicit "bip" iovar. */
            if (work->Ops[index].command == APPLE_BCM_WIFI_C_SET_VAR &&
                work->Ops[index].payload_length >= 4u &&
                RtlCompareMemory(work->Ops[index].payload, "bip", 4u) == 4u) {
                WDI_LOG(DPFLTR_WARNING_LEVEL,
                        "firmware rejected optional 'bip' iovar (0x%08lx); "
                        "continuing join with firmware default BIP-CMAC-128\n",
                        status);
                status = STATUS_SUCCESS;
                continue;
            }
            if (index == work->OpCount - 1u && work->HasJoinFallback) {
                WDI_LOG(DPFLTR_WARNING_LEVEL,
                        "the join iovar failed (0x%08lx); retrying as direct "
                        "BRCMF_C_SET_SSID, the reference's own fallback for "
                        "a firmware that rejects the negotiated join struct "
                        "(cfg80211.c:2320-2360)\n",
                        status);
                context->StartTelemetry.join_fallback_taken++;
                status = AppleBcmWifiHwIoctl(
                    context, work->JoinFallbackOp.command,
                    work->JoinFallbackOp.payload,
                    work->JoinFallbackOp.payload_length, NULL, 0, NULL);
                context->StartTelemetry.join_fallback_status = (int32_t)status;
            }
            break;
        }
        if (!NT_SUCCESS(status)) {
            WDI_LOG(DPFLTR_ERROR_LEVEL,
                    "firmware command sequence for WDI_TASK_CONNECT failed "
                    "0x%08lx\n", status);
            AppleBcmWifiWdiCompleteConnect(context, FALSE);
        }
        /* 0.139.0.0: record the firmware's cur_etheraddr for THIS connect so
         * the tester can verify it equals the requested/Port.CurrentMac. Best
         * effort -- never gates the connect. */
        {
            uint8_t fwMac[6];
            if (NT_SUCCESS(WdiReadFirmwareMac(context, fwMac)))
                RtlCopyMemory(
                    context->StartTelemetry.connect_firmware_cur_etheraddr,
                    fwMac, 6);
        }
        break;
    }

    case WDI_TASK_DISCONNECT:
    case WDI_TASK_DOT11_RESET:
        AppleBcmWifiHwTeardownUnicastFlowRing(context);
        status = AppleBcmWifiHwRunIovarOps(context, work->Ops, work->OpCount);
        if (!NT_SUCCESS(status)) {
            WDI_LOG(DPFLTR_ERROR_LEVEL,
                    "firmware command sequence for %s failed 0x%08lx\n",
                    AppleBcmWifiWdiMessageName(work->MessageId), status);
            if (work->MessageId == WDI_TASK_DISCONNECT) {
                AppleBcmWifiWdiCompleteDisconnect(context);
            }
            if (work->MessageId == WDI_TASK_DOT11_RESET) {
                AppleBcmWifiWdiCompleteDot11Reset(context, FALSE);
            }
        } else if (work->MessageId == WDI_TASK_DISCONNECT) {
            /* Firmware acknowledges a disassoc synchronously; there is no
             * separate completion event to wait for. */
            AppleBcmWifiWdiCompleteDisconnect(context);
        } else if (work->MessageId == WDI_TASK_DOT11_RESET) {
            AppleBcmWifiWdiCompleteDot11Reset(context, TRUE);
        }
        break;

    case WDI_SET_ADD_CIPHER_KEYS: {
        BOOLEAN hasPairwise = FALSE;
        size_t keyIdx;

        /* Inspect encoded wsec_key ops before scrubbing: flags == 0 means
         * pairwise (group/IGTK ops set APPLE_BCM_WIFI_PRIMARY_KEY). */
        for (keyIdx = 0; keyIdx < work->OpCount; keyIdx++) {
            if (work->Ops[keyIdx].payload_length >= 9u + 120u) {
                uint32_t kflags =
                    (uint32_t)work->Ops[keyIdx].payload[9u + 116u] |
                    ((uint32_t)work->Ops[keyIdx].payload[9u + 117u] << 8) |
                    ((uint32_t)work->Ops[keyIdx].payload[9u + 118u] << 16) |
                    ((uint32_t)work->Ops[keyIdx].payload[9u + 119u] << 24);
                if (kflags == 0u) {
                    hasPairwise = TRUE;
                    break;
                }
            }
        }

        context->StartTelemetry.key_workers_started++;
        /* Wait for any in-flight EAPOL TX (specifically 4-way handshake M4) to
         * leave the radio unencrypted before installing the PTK/GTK, matching
         * brcmfmac brcmf_netdev_wait_pend8021x(). */
        AppleBcmWifiHwWaitPendingEapolTx(context, 200u);
        status = AppleBcmWifiHwRunIovarOps(context, work->Ops, work->OpCount);
        RtlSecureZeroMemory(work->Ops, sizeof(work->Ops));
        context->StartTelemetry.key_last_fw_status = (int32_t)status;
        if (!NT_SUCCESS(status)) {
            context->StartTelemetry.key_fw_failure++;
            WDI_LOG(DPFLTR_ERROR_LEVEL,
                    "cipher key programming failed 0x%08lx; the port stays "
                    "closed and the association will pass no data\n", status);
        } else {
            UCHAR bssid[6];
            KIRQL irql;
            BOOLEAN shouldAuthorize = FALSE;

            context->StartTelemetry.key_fw_success++;
            KeAcquireSpinLock(&context->WdiLock, &irql);
            if (hasPairwise)
                context->Wdi.ConnectPairwiseKeyInstalled = 1u;
            shouldAuthorize =
                (BOOLEAN)(context->Wdi.ConnectPairwiseKeyInstalled != 0u);
            RtlCopyMemory(bssid, context->Wdi.ConnectBssid, sizeof(bssid));
            KeReleaseSpinLock(&context->WdiLock, irql);
            if (shouldAuthorize)
                AppleBcmWifiHwConfigureConnectedLink(context, bssid);
        }
        context->StartTelemetry.key_workers_completed++;

        if (work->CompletionRequest != NULL) {
            PVOID buffer;
            UINT inputLength = 0;
            UINT outputLength = 0;
            NDIS_STATUS m3Status = NT_SUCCESS(status)
                                       ? NDIS_STATUS_SUCCESS
                                       : NDIS_STATUS_FAILURE;

            buffer = WifiRequestGetInOutBuffer(work->CompletionRequest,
                                               &inputLength, &outputLength);
            context->StartTelemetry.key_m3_completed_after_fw++;
            AppleBcmWifiHwPublishTelemetryAtSite(
                context, APPLE_BCM_WIFI_PUBLISH_SITE_CIPHER_KEYS, FALSE);
            WdiCompleteHeaderOnly(context, work->CompletionRequest, buffer,
                                  outputLength, work->CompletionPortId,
                                  work->CompletionTransactionId, m3Status);
        }
        break;
    }

    case WDI_SET_DELETE_CIPHER_KEYS: {
        size_t delIdx;

        for (delIdx = 0; delIdx < work->OpCount; delIdx++) {
            NTSTATUS delStatus = AppleBcmWifiHwIoctl(
                context, work->Ops[delIdx].command, work->Ops[delIdx].payload,
                work->Ops[delIdx].payload_length, NULL, 0, NULL);
            if (!NT_SUCCESS(delStatus)) {
                WDI_LOG(DPFLTR_WARNING_LEVEL,
                        "cipher key delete op %Iu returned 0x%08lx (ignored)\n",
                        delIdx, (ULONG)delStatus);
            }
        }
        if (work->CompletionRequest != NULL) {
            PVOID buffer;
            UINT inputLength = 0;
            UINT outputLength = 0;

            buffer = WifiRequestGetInOutBuffer(work->CompletionRequest,
                                               &inputLength, &outputLength);
            WdiCompleteHeaderOnly(context, work->CompletionRequest, buffer,
                                  outputLength, work->CompletionPortId,
                                  work->CompletionTransactionId,
                                  NDIS_STATUS_SUCCESS);
        }
        break;
    }

    case WDI_ABORT_TASK:
        /*
         * The scan abort (0.74.0.0, wiring audit W4-6): Ops[0] is the
         * request==NULL scan-params body sent as direct BRCMF_C_SCAN --
         * brcmf_notify_escan_complete's fw_abort arm (cfg80211.c:869-878).
         * On success the firmware terminates the escan with an ABORT-status
         * ESCAN_RESULT event, and THAT event -- through the existing
         * indication path -- sends the SCAN_COMPLETE M4. If the abort
         * command itself failed, no such event may ever come, so the task
         * is closed here rather than left waiting on it.
         */
        status = AppleBcmWifiHwIoctl(context, work->Ops[0].command,
                                     work->Ops[0].payload,
                                     work->Ops[0].payload_length, NULL, 0,
                                     NULL);
        if (!NT_SUCCESS(status)) {
            WDI_LOG(DPFLTR_ERROR_LEVEL,
                    "BRCMF_C_SCAN abort failed 0x%08lx; closing the scan "
                    "task without waiting for an ABORT event that cannot "
                    "come\n", status);
            AppleBcmWifiWdiCompleteScan(context, FALSE);
        }
        break;

    case APPLE_BCM_WIFI_WORK_APPLY_ADAPTER_MAC:
        /*
         * SET_ADAPTER_CONFIGURATION MAC apply deferred to PASSIVE_LEVEL
         * (0.139.0.0). The OID already completed with a success header; this is
         * a best-effort side application to the already-created NETADAPTER. Its
         * own success/failure is captured in the shared MAC-apply telemetry.
         */
        (VOID)WdiApplyVerifiedMac(context, work->ApplyMac, work->ApplyMacSource);
        break;

    case APPLE_BCM_WIFI_WORK_FW_DISASSOC: {
        /*
         * Best-effort PASSIVE-level firmware DISASSOC queued after an
         * unsolicited firmware roam or autonomous re-association so the radio
         * drops the stray BSSID before Windows WlanSvc issues a clean
         * reconnect. Guarded by ConnectGeneration so a stale work item can
         * never disturb a newer DOT11_RESET or WDI_TASK_CONNECT.
         */
        KIRQL irql;
        BOOLEAN stale;

        KeAcquireSpinLock(&context->WdiLock, &irql);
        stale = (BOOLEAN)(context->Wdi.ConnectGeneration !=
                              work->ConnectGeneration ||
                          context->Wdi.ConnectTask.MessageId ==
                              WDI_TASK_CONNECT ||
                          context->Wdi.StationAssociated != 0u);
        KeReleaseSpinLock(&context->WdiLock, irql);

        if (!stale) {
            AppleBcmWifiHwTeardownUnicastFlowRing(context);
            status =
                AppleBcmWifiHwRunIovarOps(context, work->Ops, work->OpCount);
            if (!NT_SUCCESS(status)) {
                WDI_LOG(DPFLTR_WARNING_LEVEL,
                        "unsolicited-roam firmware DISASSOC failed 0x%08lx\n",
                        (ULONG)status);
            }
        } else {
            WDI_LOG(DPFLTR_INFO_LEVEL,
                    "skipping stale stray firmware DISASSOC (gen %lu != %lu)\n",
                    (ULONG)work->ConnectGeneration,
                    (ULONG)context->Wdi.ConnectGeneration);
        }
        (VOID)InterlockedExchange(&context->Wdi.FwDisassocQueued, 0);
        break;
    }

    case APPLE_BCM_WIFI_WORK_CONFIGURE_LINK: {
        KIRQL irql;
        BOOLEAN active;
        UCHAR bssid[6];

        KeAcquireSpinLock(&context->WdiLock, &irql);
        active = (BOOLEAN)(context->Wdi.ConnectGeneration ==
                               work->ConnectGeneration &&
                           context->Wdi.StationAssociated != 0u);
        RtlCopyMemory(bssid, context->Wdi.ConnectBssid, sizeof(bssid));
        KeReleaseSpinLock(&context->WdiLock, irql);

        if (active)
            AppleBcmWifiHwConfigureConnectedLink(context, bssid);
        break;
    }

    case APPLE_BCM_WIFI_WORK_APPLY_COUNTRY: {
        KIRQL irql;
        BOOLEAN eligible;

        KeAcquireSpinLock(&context->WdiLock, &irql);
        eligible = (BOOLEAN)(!context->CountryPinned &&
                             context->Wdi.StationAssociated == 0u &&
                             context->Wdi.ConnectTask.MessageId == 0u &&
                             context->Wdi.ScanTask.MessageId == 0u);
        KeReleaseSpinLock(&context->WdiLock, irql);

        if (eligible && context->FirmwareReady && context->Hardware.HostReady) {
            NTSTATUS cStatus =
                AppleBcmWifiHwSetCountry(context, work->ApplyCountry);
            if (NT_SUCCESS(cStatus)) {
                struct apple_bcm_wifi_radio_caps *refreshed;

                context->ActiveCountrySource = APPLE_WIFI_COUNTRY_SRC_80211D;
                AppleBcmWifiPublishCountryState(context);
                refreshed = (struct apple_bcm_wifi_radio_caps *)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED, sizeof(*refreshed),
                    APPLE_BCM_WIFI_POOL_TAG);
                if (refreshed != NULL) {
                    if (NT_SUCCESS(AppleBcmWifiHwQueryRadioCapabilities(
                            context, refreshed))) {
                        WDI_LOG(DPFLTR_INFO_LEVEL,
                                "802.11d country %c%c applied: firmware now "
                                "reports %lu/%lu chanspecs\n",
                                work->ApplyCountry[0], work->ApplyCountry[1],
                                (ULONG)refreshed->ChanspecCount,
                                (ULONG)refreshed->ChanspecTotal);
                    }
                    ExFreePoolWithTag(refreshed, APPLE_BCM_WIFI_POOL_TAG);
                }
            }
        }

        KeAcquireSpinLock(&context->WdiLock, &irql);
        context->CountryUpdateQueued = FALSE;
        KeReleaseSpinLock(&context->WdiLock, irql);
        break;
    }

    default:
        break;
    }

    WdfObjectDelete(WorkItem);
}

static NTSTATUS
WdiQueueWork(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, UINT16 MessageId,
             const struct apple_bcm_wifi_scan_request *ScanRequest,
             const struct apple_bcm_wifi_iovar_op *Ops, size_t OpCount,
             const struct apple_bcm_wifi_iovar_op *JoinFallbackOp,
             WIFIREQUEST CompletionRequest, UINT16 CompletionPortId,
             UINT32 CompletionTransactionId)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_WORKITEM_CONFIG config;
    WDFWORKITEM workItem = NULL;
    PAPPLE_BCM_WIFI_WDI_WORK_CONTEXT work;
    NTSTATUS status;

    if (OpCount > APPLE_BCM_WIFI_CONNECT_MAX_OPS) {
        return STATUS_INVALID_PARAMETER;
    }

    WDF_WORKITEM_CONFIG_INIT(&config, AppleBcmWifiWdiEvtWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            APPLE_BCM_WIFI_WDI_WORK_CONTEXT);
    attributes.ParentObject = Context->Device;

    status = WdfWorkItemCreate(&config, &attributes, &workItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    work = AppleBcmWifiWdiGetWorkContext(workItem);
    RtlZeroMemory(work, sizeof(*work));
    work->Device = Context;
    work->MessageId = MessageId;
    if (ScanRequest != NULL) {
        work->ScanRequest = *ScanRequest;
    }
    if (Ops != NULL && OpCount != 0) {
        RtlCopyMemory(work->Ops, Ops, OpCount * sizeof(Ops[0]));
        work->OpCount = OpCount;
    }
    if (JoinFallbackOp != NULL) {
        work->JoinFallbackOp = *JoinFallbackOp;
        work->HasJoinFallback = TRUE;
    }
    work->CompletionRequest = CompletionRequest;
    work->CompletionPortId = CompletionPortId;
    work->CompletionTransactionId = CompletionTransactionId;
    if (MessageId == APPLE_BCM_WIFI_WORK_FW_DISASSOC ||
        MessageId == APPLE_BCM_WIFI_WORK_CONFIGURE_LINK) {
        KIRQL irql;

        KeAcquireSpinLock(&Context->WdiLock, &irql);
        work->ConnectGeneration = Context->Wdi.ConnectGeneration;
        KeReleaseSpinLock(&Context->WdiLock, irql);
    }

    WdfWorkItemEnqueue(workItem);
    return STATUS_SUCCESS;
}

/*
 * Queue a PASSIVE_LEVEL MAC apply (0.139.0.0). Used only by
 * SET_ADAPTER_CONFIGURATION when the NETADAPTER already exists, so the firmware
 * iovars run off the possibly-DISPATCH command dispatch.
 */
static NTSTATUS
WdiQueueApplyMac(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, const uint8_t Mac[6],
                 uint8_t Source)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_WORKITEM_CONFIG config;
    WDFWORKITEM workItem = NULL;
    PAPPLE_BCM_WIFI_WDI_WORK_CONTEXT work;
    NTSTATUS status;

    WDF_WORKITEM_CONFIG_INIT(&config, AppleBcmWifiWdiEvtWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            APPLE_BCM_WIFI_WDI_WORK_CONTEXT);
    attributes.ParentObject = Context->Device;

    status = WdfWorkItemCreate(&config, &attributes, &workItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    work = AppleBcmWifiWdiGetWorkContext(workItem);
    RtlZeroMemory(work, sizeof(*work));
    work->Device = Context;
    work->MessageId = APPLE_BCM_WIFI_WORK_APPLY_ADAPTER_MAC;
    RtlCopyMemory(work->ApplyMac, Mac, 6);
    work->ApplyMacSource = Source;

    WdfWorkItemEnqueue(workItem);
    return STATUS_SUCCESS;
}

static NTSTATUS
WdiQueueApplyCountry(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                     const char Alpha2[2])
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_WORKITEM_CONFIG config;
    WDFWORKITEM workItem = NULL;
    PAPPLE_BCM_WIFI_WDI_WORK_CONTEXT work;
    NTSTATUS status;

    WDF_WORKITEM_CONFIG_INIT(&config, AppleBcmWifiWdiEvtWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            APPLE_BCM_WIFI_WDI_WORK_CONTEXT);
    attributes.ParentObject = Context->Device;

    status = WdfWorkItemCreate(&config, &attributes, &workItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    work = AppleBcmWifiWdiGetWorkContext(workItem);
    RtlZeroMemory(work, sizeof(*work));
    work->Device = Context;
    work->MessageId = APPLE_BCM_WIFI_WORK_APPLY_COUNTRY;
    work->ApplyCountry[0] = Alpha2[0];
    work->ApplyCountry[1] = Alpha2[1];

    WdfWorkItemEnqueue(workItem);
    return STATUS_SUCCESS;
}

BOOLEAN
AppleBcmWifiWdiHasPendingConnect(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    KIRQL irql;
    BOOLEAN pending;

    KeAcquireSpinLock(&Context->WdiLock, &irql);
    pending = (BOOLEAN)(Context->Wdi.ConnectTask.MessageId == WDI_TASK_CONNECT);
    KeReleaseSpinLock(&Context->WdiLock, irql);
    return pending;
}

VOID
AppleBcmWifiWdiQueueStrayDisassoc(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  const uint8_t Bssid[6])
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    struct apple_bcm_wifi_iovar_op disassocOp;
    NTSTATUS status;

    if (InterlockedCompareExchange(&wdi->FwDisassocQueued, 1, 0) != 0)
        return;

    RtlZeroMemory(&disassocOp, sizeof(disassocOp));
    AppleBcmWifiBuildDisconnectOpEx(&disassocOp, Bssid,
                                    APPLE_BCM_WIFI_REASON_DEAUTH_LEAVING);
    status = WdiQueueWork(Context, APPLE_BCM_WIFI_WORK_FW_DISASSOC, NULL,
                          &disassocOp, 1u, NULL, NULL, 0, 0);
    if (!NT_SUCCESS(status)) {
        (VOID)InterlockedExchange(&wdi->FwDisassocQueued, 0);
    }
}

BOOLEAN
AppleBcmWifiWdiIndicateUnsolicitedDisconnect(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
    enum apple_bcm_wifi_unsolicited_disconnect_reason Reason,
    const uint8_t *FirmwareDisassocBssid)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    KIRQL irql;
    UINT16 portId = 0;
    uint8_t bssid[6];
    WDI_INDICATION_DISASSOCIATION_PARAMETERS disassoc;
    TLV_CONTEXT tlv;
    UINT8 *generated = NULL;
    ULONG generatedLength = 0;
    NDIS_STATUS ndisStatus;
    WDI_ASSOC_STATUS wdiReason;

    KeAcquireSpinLock(&Context->WdiLock, &irql);
    if (wdi->StationAssociated == 0u || wdi->ConnectTask.MessageId != 0u) {
        KeReleaseSpinLock(&Context->WdiLock, irql);
        return FALSE;
    }
    wdi->StationAssociated = 0u;
    portId = wdi->AssociatedPortId;
    RtlCopyMemory(bssid, wdi->ConnectBssid, sizeof(bssid));
    KeReleaseSpinLock(&Context->WdiLock, irql);

    wdiReason = (Reason == APPLE_BCM_WIFI_UNSOLICITED_ROAM)
                    ? WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST
                    : WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED;

    RtlZeroMemory(&disassoc, sizeof(disassoc));
    RtlCopyMemory(disassoc.DisconnectIndicationParameters.MacAddress.Address,
                  bssid,
                  sizeof(disassoc.DisconnectIndicationParameters.MacAddress
                             .Address));
    disassoc.DisconnectIndicationParameters.DisassociationWABIReason =
        wdiReason;
    disassoc.Optional.NeedPeerStateCleanup_IsPresent = 1;
    disassoc.NeedPeerStateCleanup = 0;

    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = GenerateWdiIndicationDisassociation(
        &disassoc, (ULONG)sizeof(WDI_MESSAGE_HEADER), &tlv, &generatedLength,
        &generated);
    if (ndisStatus == NDIS_STATUS_SUCCESS) {
        (VOID)WdiIndicateGenerated(Context, WDI_INDICATION_DISASSOCIATION,
                                   portId, WDI_TRANSACTION_ID_UNSOLICIT,
                                   NDIS_STATUS_SUCCESS, generated,
                                   generatedLength);
        FreeGenerated(generated);
    } else {
        WdiRecordRefusal(Context, WDI_INDICATION_DISASSOCIATION,
                         APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED);
    }

    AppleBcmWifiSetOperationalMedia(
        Context, MediaConnectStateDisconnected,
        AppleBcmWifiMediaSetStageDisconnect, FALSE);
    AppleBcmWifiClearBufferedEapol(Context, TRUE);

    if (FirmwareDisassocBssid != NULL)
        AppleBcmWifiWdiQueueStrayDisassoc(Context, FirmwareDisassocBssid);

    WDI_LOG(DPFLTR_INFO_LEVEL,
            "unsolicited disassociation indicated: reason=%u (wdi=%lu) "
            "port=0x%04x bssid=%02x:%02x:%02x:%02x:%02x:%02x fwDisassoc=%u\n",
            (unsigned)Reason, (ULONG)wdiReason, portId, bssid[0], bssid[1],
            bssid[2], bssid[3], bssid[4], bssid[5],
            FirmwareDisassocBssid != NULL ? 1u : 0u);
    return TRUE;
}

/* ==========================================================================
 * Per-message handlers
 * ========================================================================== */

/*
 * Find the association security IE inside the connect request's
 * AssociationRequestVendorIE blob (0.74.0.0, wiring audit W4-5).
 *
 * The blob is a run of raw 802.11 IEs the host wants in the association
 * request. What the firmware's "wpaie" iovar takes is specifically the
 * security IE -- the RSNE (id 48) or, failing that, the WPA1 vendor IE
 * (id 221, OUI 00:50:f2 type 1) -- exactly the elements
 * brcmf_configure_wpaie() forwards. The RSNE additionally drives the "mfp"
 * derivation inside AppleBcmWifiBuildConnectSequenceEx. Anything else in
 * the blob is NOT forwarded: wpaie carrying a non-security IE would put
 * garbage in the firmware's assoc-request RSNE slot.
 *
 * A malformed run (an element overrunning the blob) yields nothing at all:
 * forwarding a truncated RSNE verbatim would hand the AP a corrupt
 * security negotiation.
 */
static VOID
WdiFindSecurityIe(const UINT8 *Blob, size_t Length, const UINT8 **Ie,
                  size_t *IeLength)
{
    const UINT8 *wpa = NULL;
    size_t wpaLength = 0;
    size_t offset = 0;

    *Ie = NULL;
    *IeLength = 0;
    if (Blob == NULL) {
        return;
    }
    while (offset + 2u <= Length) {
        UINT8 id = Blob[offset];
        UINT8 length = Blob[offset + 1u];

        if (offset + 2u + length > Length) {
            return; /* malformed run: trust none of it */
        }
        if (id == 48u) {
            *Ie = Blob + offset;
            *IeLength = (size_t)length + 2u;
            return; /* the RSNE wins outright */
        }
        if (id == 221u && length >= 4u && wpa == NULL &&
            Blob[offset + 2u] == 0x00u && Blob[offset + 3u] == 0x50u &&
            Blob[offset + 4u] == 0xf2u && Blob[offset + 5u] == 0x01u) {
            wpa = Blob + offset;
            wpaLength = (size_t)length + 2u;
        }
        offset += 2u + length;
    }
    *Ie = wpa;
    *IeLength = wpaLength;
}

static VOID
WdiHandleScan(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WIFIREQUEST Request,
              PVOID Buffer, UINT InputLength, UINT OutputLength, UINT16 PortId,
              UINT32 TransactionId)
{
    WDI_SCAN_PARAMETERS parsed;
    struct apple_bcm_wifi_scan_request scanRequest;
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;
    NTSTATUS status;

    RtlZeroMemory(&parsed, sizeof(parsed));
    WdiMakeTlvContext(Context, &tlv);

    ndisStatus = ParseWdiTaskScan(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "ParseWdiTaskScan failed 0x%08lx over %u TLV bytes\n",
                (ULONG)ndisStatus,
                (UINT)(InputLength - sizeof(WDI_MESSAGE_HEADER)));
        WdiRefuse(Context, Request, WDI_TASK_SCAN, Buffer, OutputLength, PortId,
                  TransactionId, APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED,
                  STATUS_INVALID_PARAMETER);
        return;
    }

    WdiBuildScanRequest(Context, &parsed, &scanRequest);
    CleanupParsedWdiTaskScan(&parsed);

    /* Scan holds no request (NULL): it completes M3 inline below and its
     * results (BSS_ENTRY_LIST) are unsolicited, so it does not need the
     * deferred-completion the connect family requires. */
    if (!WdiTaskClaim(Context, &Context->Wdi.ScanTask, WDI_TASK_SCAN, PortId,
                      TransactionId, NULL)) {
        WdiRefuse(Context, Request, WDI_TASK_SCAN, Buffer, OutputLength, PortId,
                  TransactionId, APPLE_BCM_WIFI_WDI_TASK_ALREADY_ACTIVE,
                  STATUS_DEVICE_BUSY);
        return;
    }

    {
        KIRQL irql;
        KeAcquireSpinLock(&Context->WdiLock, &irql);
        AppleWifiCountryVotesReset(&Context->ScanCountryVotes);
        KeReleaseSpinLock(&Context->WdiLock, irql);
    }

    status = WdiQueueWork(Context, WDI_TASK_SCAN, &scanRequest, NULL, 0,
                          NULL, NULL, 0, 0);
    if (!NT_SUCCESS(status)) {
        (VOID)WdiTaskRelease(Context, &Context->Wdi.ScanTask, WDI_TASK_SCAN);
        WdiRefuse(Context, Request, WDI_TASK_SCAN, Buffer, OutputLength, PortId,
                  TransactionId, APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED,
                  status);
        return;
    }

    /* M3: the task has started. Results follow as BSS_ENTRY_LIST indications
     * and the outcome as the SCAN_COMPLETE M4. */
    WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                          TransactionId, NDIS_STATUS_SUCCESS);
}

static VOID
WdiHandleConnect(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WIFIREQUEST Request,
                 PVOID Buffer, UINT InputLength, UINT OutputLength,
                 UINT16 PortId, UINT32 TransactionId)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    WDI_TASK_CONNECT_PARAMETERS parsed;
    struct apple_bcm_wifi_iovar_op ops[APPLE_BCM_WIFI_CONNECT_MAX_OPS];
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;
    NTSTATUS status;
    const struct ArrayOfElementsOfUINT8 *ssid = NULL;
    uint8_t bssid[6];
    int haveBssid = 0;
    size_t opCount;
    UINT32 i;
    enum apple_bcm_wifi_security security = APPLE_BCM_WIFI_SECURITY_OPEN;

    RtlZeroMemory(&parsed, sizeof(parsed));
    RtlZeroMemory(bssid, sizeof(bssid));
    WdiMakeTlvContext(Context, &tlv);

    ndisStatus = ParseWdiTaskConnect(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WDI_LOG(DPFLTR_ERROR_LEVEL, "ParseWdiTaskConnect failed 0x%08lx\n",
                (ULONG)ndisStatus);
        WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer, OutputLength,
                  PortId, TransactionId, APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED,
                  STATUS_INVALID_PARAMETER);
        return;
    }

    if (parsed.ConnectParameters.SSIDList.ElementCount > 0 &&
        parsed.ConnectParameters.SSIDList.pElements != NULL) {
        ssid = &parsed.ConnectParameters.SSIDList.pElements[0];
    }
    if (ssid == NULL || ssid->pElements == NULL || ssid->ElementCount == 0 ||
        ssid->ElementCount > 32) {
        CleanupParsedWdiTaskConnect(&parsed);
        WDI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                "connect parameters carry no usable SSID\n");
        WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS,
                  STATUS_INVALID_PARAMETER);
        return;
    }

    /* Take the first preferred BSS entry as the join target, if the host gave
     * one. brcmfmac does the same: a BSSID narrows the join, its absence means
     * "any BSS with this SSID". Stage all per-connect fields in locals until
     * parameter validation AND WdiTaskClaim() succeed so a rejected or
     * concurrent connect never corrupts active session state. */
    uint32_t connectChannelNumber = 0;
    uint32_t connectBandId = 0;
    if (parsed.PreferredBSSEntryList.ElementCount > 0 &&
        parsed.PreferredBSSEntryList.pElements != NULL) {
        RtlCopyMemory(bssid,
                      parsed.PreferredBSSEntryList.pElements[0].BSSID.Address,
                      sizeof(bssid));
        haveBssid = 1;
        connectChannelNumber =
            parsed.PreferredBSSEntryList.pElements[0].ChannelInfo.ChannelNumber;
        connectBandId =
            (uint32_t)parsed.PreferredBSSEntryList.pElements[0]
                .ChannelInfo.BandId;
    }

    /*
     * ==================================================================
     * SECURITY: HOST SUPPLICANT (OPEN, WPA2-PSK, WPA2-ENT, WPA3-ENT).
     * ==================================================================
     * Inspect both AuthenticationAlgorithms and Unicast/MulticastCipherAlgorithms,
     * plus the target BSS Beacon/Probe RSNE and optional RsnaAkmSuites, so we
     * program the exact Broadcom wpa_auth (PSK 0x0080, 1X 0x0040, 1X-SHA256
     * 0x1000) and mfp level (0/1/2) and report the matching AuthAlgorithm and
     * BIP status back to WlanSvc.
     */
    {
        BOOLEAN wantOpen = FALSE;
        BOOLEAN wantPsk = FALSE;
        BOOLEAN wantRsna = FALSE;
        BOOLEAN wantWpa3Ent = FALSE;
        BOOLEAN allowNone = FALSE;
        BOOLEAN allowCcmp = FALSE;
        BOOLEAN hasApRsn = FALSE;
        struct apple_bcm_wifi_rsn_info apRsn;
        struct apple_bcm_wifi_rsn_info osRsn;
        BOOLEAN hasOsRsn = FALSE;
        uint32_t connectAuthAlgo = (uint32_t)WDI_AUTH_ALGO_80211_OPEN;
        const UINT8 *ie = NULL;
        size_t ieLength = 0;
        const UINT8 *reqIeBlob = NULL;
        uint32_t reqIeBlobLen = 0;
        uint8_t localHasPmkid = 0u;
        uint8_t localPmkid[16];
        uint8_t localBssMfpCapable = 0u;

        RtlZeroMemory(&apRsn, sizeof(apRsn));
        RtlZeroMemory(&osRsn, sizeof(osRsn));
        RtlZeroMemory(localPmkid, sizeof(localPmkid));

        for (i = 0;
             i < parsed.ConnectParameters.AuthenticationAlgorithms.ElementCount;
             i++) {
            WDI_AUTH_ALGORITHM authAlgo =
                parsed.ConnectParameters.AuthenticationAlgorithms.pElements[i];

            if (authAlgo == WDI_AUTH_ALGO_80211_OPEN)
                wantOpen = TRUE;
            else if (authAlgo == WDI_AUTH_ALGO_RSNA_PSK)
                wantPsk = TRUE;
            else if (authAlgo == WDI_AUTH_ALGO_RSNA)
                wantRsna = TRUE;
            else if (authAlgo == WDI_AUTH_ALGO_WPA3_ENT)
                wantWpa3Ent = TRUE;
        }
        if (parsed.ConnectParameters.AuthenticationAlgorithms.ElementCount == 0) {
            wantOpen = TRUE;
            wantPsk = TRUE;
        }

        for (i = 0;
             i < parsed.ConnectParameters.UnicastCipherAlgorithms.ElementCount;
             i++) {
            WDI_CIPHER_ALGORITHM algorithm =
                parsed.ConnectParameters.UnicastCipherAlgorithms.pElements[i];

            if (algorithm == WDI_CIPHER_ALGO_NONE) {
                allowNone = TRUE;
                continue;
            }
            if (algorithm == WDI_CIPHER_ALGO_BIP)
                continue;
            if (algorithm == WDI_CIPHER_ALGO_CCMP) {
                allowCcmp = TRUE;
                continue;
            }
            CleanupParsedWdiTaskConnect(&parsed);
            WDI_LOG(DPFLTR_WARNING_LEVEL,
                    "connect asks for unsupported unicast cipher 0x%08lx\n",
                    (ULONG)algorithm);
            WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer, OutputLength,
                      PortId, TransactionId,
                      APPLE_BCM_WIFI_WDI_SECURITY_NOT_SUPPORTED,
                      STATUS_NOT_SUPPORTED);
            return;
        }

        for (i = 0;
             i < parsed.ConnectParameters.MulticastCipherAlgorithms.ElementCount;
             i++) {
            WDI_CIPHER_ALGORITHM algorithm =
                parsed.ConnectParameters.MulticastCipherAlgorithms.pElements[i];

            if (algorithm == WDI_CIPHER_ALGO_NONE ||
                algorithm == WDI_CIPHER_ALGO_CCMP ||
                algorithm == WDI_CIPHER_ALGO_BIP)
                continue;
            CleanupParsedWdiTaskConnect(&parsed);
            WDI_LOG(DPFLTR_WARNING_LEVEL,
                    "connect asks for unsupported multicast cipher 0x%08lx\n",
                    (ULONG)algorithm);
            WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer, OutputLength,
                      PortId, TransactionId,
                      APPLE_BCM_WIFI_WDI_SECURITY_NOT_SUPPORTED,
                      STATUS_NOT_SUPPORTED);
            return;
        }

        /* Extract AP RSN IE & optional PMKID/VendorIE from PreferredBSSEntryList[0]. */
        if (parsed.PreferredBSSEntryList.ElementCount > 0 &&
            parsed.PreferredBSSEntryList.pElements != NULL) {
            const WDI_CONNECT_BSS_ENTRY_CONTAINER *bss =
                &parsed.PreferredBSSEntryList.pElements[0];
            const UINT8 *frame = NULL;
            uint32_t frameLen = 0;

            if (bss->Optional.ProbeResponseFrame_IsPresent &&
                bss->ProbeResponseFrame.pElements != NULL &&
                bss->ProbeResponseFrame.ElementCount >
                    APPLE_BCM_WIFI_BEACON_FIXED_BYTES) {
                frame = bss->ProbeResponseFrame.pElements;
                frameLen = bss->ProbeResponseFrame.ElementCount;
            } else if (bss->Optional.BeaconFrame_IsPresent &&
                       bss->BeaconFrame.pElements != NULL &&
                       bss->BeaconFrame.ElementCount >
                           APPLE_BCM_WIFI_BEACON_FIXED_BYTES) {
                frame = bss->BeaconFrame.pElements;
                frameLen = bss->BeaconFrame.ElementCount;
            }
            if (frame != NULL) {
                size_t rsnBodyLen = 0;
                const uint8_t *rsnBody = AppleBcmWifiFindIe(
                    frame + APPLE_BCM_WIFI_BEACON_FIXED_BYTES,
                    (size_t)(frameLen - APPLE_BCM_WIFI_BEACON_FIXED_BYTES),
                    48u, &rsnBodyLen);
                if (rsnBody != NULL &&
                    AppleBcmWifiParseRsnBody(rsnBody, rsnBodyLen, &apRsn)) {
                    hasApRsn = TRUE;
                    if (apRsn.has_rsn_caps != 0u &&
                        (apRsn.rsn_caps & 0x0080u) != 0u) {
                        localBssMfpCapable = 1u;
                    }
                }
            }
            if (bss->Optional.PMKID_IsPresent &&
                bss->PMKID.pElements != NULL &&
                bss->PMKID.ElementCount == 16u) {
                RtlCopyMemory(localPmkid, bss->PMKID.pElements, 16u);
                localHasPmkid = 1u;
            }
        }

        if (parsed.ConnectParameters.Optional
                .AssociationRequestVendorIE_IsPresent &&
            parsed.ConnectParameters.AssociationRequestVendorIE.pElements != NULL) {
            reqIeBlob =
                parsed.ConnectParameters.AssociationRequestVendorIE.pElements;
            reqIeBlobLen =
                parsed.ConnectParameters.AssociationRequestVendorIE.ElementCount;
        } else if (parsed.PreferredBSSEntryList.ElementCount > 0 &&
                   parsed.PreferredBSSEntryList.pElements != NULL &&
                   parsed.PreferredBSSEntryList.pElements[0]
                       .Optional.AssociationRequestVendorIE_IsPresent &&
                   parsed.PreferredBSSEntryList.pElements[0]
                       .AssociationRequestVendorIE.pElements != NULL) {
            reqIeBlob = parsed.PreferredBSSEntryList.pElements[0]
                            .AssociationRequestVendorIE.pElements;
            reqIeBlobLen = parsed.PreferredBSSEntryList.pElements[0]
                               .AssociationRequestVendorIE.ElementCount;
        }
        if (reqIeBlob != NULL && reqIeBlobLen != 0u) {
            WdiFindSecurityIe(reqIeBlob, reqIeBlobLen, &ie, &ieLength);
            if (ie != NULL && ieLength > 2u && ie[0] == 48u &&
                AppleBcmWifiParseRsnBody(ie + 2u, ieLength - 2u, &osRsn)) {
                hasOsRsn = TRUE;
            }
        }

        if ((wantWpa3Ent || wantRsna) && allowCcmp) {
            BOOLEAN useSha256 = FALSE;
            BOOLEAN hostWant1x = FALSE;
            BOOLEAN hostWant1xSha256 = FALSE;

            if (parsed.ConnectParameters.Optional.RsnaAkmSuites_IsPresent &&
                parsed.ConnectParameters.RsnaAkmSuites.pElements != NULL) {
                for (i = 0;
                     i < parsed.ConnectParameters.RsnaAkmSuites.ElementCount;
                     i++) {
                    RSNA_AKM_SUITE s =
                        parsed.ConnectParameters.RsnaAkmSuites.pElements[i];
                    if (s == rsna_akm_1x)
                        hostWant1x = TRUE;
                    else if (s == rsna_akm_1x_sha256)
                        hostWant1xSha256 = TRUE;
                }
            }

            if (wantWpa3Ent &&
                (!hasApRsn || localBssMfpCapable != 0u || !wantRsna)) {
                connectAuthAlgo = (uint32_t)WDI_AUTH_ALGO_WPA3_ENT;
            } else {
                connectAuthAlgo = (uint32_t)WDI_AUTH_ALGO_RSNA;
            }

            if (hasOsRsn && (osRsn.akm_mask & APPLE_BCM_WIFI_RSN_AKM_1X_SHA256) != 0u) {
                useSha256 = TRUE;
            } else if (hasOsRsn && (osRsn.akm_mask & APPLE_BCM_WIFI_RSN_AKM_1X) != 0u) {
                useSha256 = FALSE;
            } else if (hostWant1xSha256 && !hostWant1x) {
                useSha256 = TRUE;
            } else if (hostWant1x && !hostWant1xSha256) {
                useSha256 = FALSE;
            } else if (hasApRsn) {
                BOOLEAN apHas1x =
                    (apRsn.akm_mask & APPLE_BCM_WIFI_RSN_AKM_1X) != 0u;
                BOOLEAN apHas1xSha256 =
                    (apRsn.akm_mask & APPLE_BCM_WIFI_RSN_AKM_1X_SHA256) != 0u;
                if (apHas1xSha256 &&
                    (!apHas1x || wantWpa3Ent ||
                     parsed.ConnectParameters.ConnectionSettings.MFPEnabled)) {
                    useSha256 = TRUE;
                }
            } else if (wantWpa3Ent && !wantRsna) {
                useSha256 = TRUE;
            }

            security = useSha256
                           ? APPLE_BCM_WIFI_SECURITY_WPA2_ENTERPRISE_SHA256_HOST
                           : APPLE_BCM_WIFI_SECURITY_WPA2_ENTERPRISE_HOST;
        } else if (wantPsk && allowCcmp) {
            security = APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST;
            connectAuthAlgo = (uint32_t)WDI_AUTH_ALGO_RSNA_PSK;
        } else if (wantOpen &&
                   (allowNone ||
                    parsed.ConnectParameters.UnicastCipherAlgorithms
                            .ElementCount == 0)) {
            security = APPLE_BCM_WIFI_SECURITY_OPEN;
            connectAuthAlgo = (uint32_t)WDI_AUTH_ALGO_80211_OPEN;
        } else {
            CleanupParsedWdiTaskConnect(&parsed);
            WDI_LOG(DPFLTR_WARNING_LEVEL,
                    "connect auth/cipher combination unsupported (open=%u "
                    "psk=%u rsna=%u wpa3ent=%u ccmp=%u none=%u)\n",
                    wantOpen, wantPsk, wantRsna, wantWpa3Ent, allowCcmp,
                    allowNone);
            WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer, OutputLength,
                      PortId, TransactionId,
                      APPLE_BCM_WIFI_WDI_SECURITY_NOT_SUPPORTED,
                      STATUS_NOT_SUPPORTED);
            return;
        }

        {
            struct apple_bcm_wifi_connect_options options;
            struct apple_bcm_wifi_iovar_op fallbackOp;
            int haveFallback;
            int mfp;
            uint8_t localMfpFromRsne;
            uint8_t localMfp;
            uint8_t localSsid[32];
            uint8_t localSsidLen = (uint8_t)ssid->ElementCount;
            uint8_t localReqIes[sizeof(wdi->ConnectReqIes)];
            uint16_t localReqIesLen = 0;
            uint32_t joinVersion = Context->Hardware.JoinVersion;

            RtlCopyMemory(localSsid, ssid->pElements, localSsidLen);
            if (reqIeBlob != NULL && reqIeBlobLen != 0u) {
                uint32_t n = reqIeBlobLen;

                if (n > sizeof(localReqIes))
                    n = sizeof(localReqIes);
                RtlCopyMemory(localReqIes, reqIeBlob, n);
                localReqIesLen = (uint16_t)n;
            }

            RtlZeroMemory(&options, sizeof(options));
            options.join_version =
                joinVersion <= 0xffu ? (uint8_t)joinVersion : 0xffu;
            options.vendor = (uint8_t)APPLE_BCM_WIFI_FW_VENDOR_WCC;
            options.ie = ie;
            options.ie_length = ieLength;

            if (connectAuthAlgo == (uint32_t)WDI_AUTH_ALGO_WPA3_ENT ||
                (hasApRsn && apRsn.has_rsn_caps != 0u &&
                 (apRsn.rsn_caps & 0x0040u) != 0u &&
                 parsed.ConnectParameters.ConnectionSettings.MFPEnabled)) {
                options.mfp_hint = (uint8_t)APPLE_BCM_WIFI_MFP_REQUIRED;
            } else if (parsed.ConnectParameters.ConnectionSettings.MFPEnabled) {
                options.mfp_hint = (uint8_t)APPLE_BCM_WIFI_MFP_CAPABLE;
            } else {
                options.mfp_hint = (uint8_t)APPLE_BCM_WIFI_MFP_NONE;
            }
            if (options.mfp_hint != (uint8_t)APPLE_BCM_WIFI_MFP_NONE) {
                options.have_bip_suite = 1u;
                if (hasApRsn && apRsn.has_bip != 0u &&
                    apRsn.bip_suite[3] == 6u) {
                    RtlCopyMemory(options.bip_suite, apRsn.bip_suite, 4u);
                } else {
                    options.bip_suite[0] = 0x00u;
                    options.bip_suite[1] = 0x0fu;
                    options.bip_suite[2] = 0xacu;
                    options.bip_suite[3] = 0x06u;
                }
            }

            mfp = AppleBcmWifiDeriveMfpFromIe(ie, ieLength);
            localMfpFromRsne = (mfp > 0)
                                   ? (uint8_t)mfp
                                   : (uint8_t)APPLE_BCM_WIFI_MFP_NONE;
            if (options.mfp_hint != 0u && mfp < (int)options.mfp_hint)
                mfp = (int)options.mfp_hint;
            localMfp =
                (mfp > 0) ? (uint8_t)mfp : (uint8_t)APPLE_BCM_WIFI_MFP_NONE;

            opCount = AppleBcmWifiBuildConnectSequenceEx(
                localSsid, localSsidLen, bssid, haveBssid,
                security, NULL, 0, &options, ops,
                APPLE_BCM_WIFI_CONNECT_MAX_OPS);

            RtlZeroMemory(&fallbackOp, sizeof(fallbackOp));
            haveFallback = AppleBcmWifiBuildJoinFallbackOp(
                localSsid, localSsidLen, bssid, haveBssid,
                options.join_version, &fallbackOp);

            CleanupParsedWdiTaskConnect(&parsed);

            if (opCount == 0) {
                WDI_LOG(DPFLTR_ERROR_LEVEL,
                        "connect sequence builder refused the parameters (join "
                        "version %lu, %Iu-byte security IE)\n",
                        joinVersion, ieLength);
                WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer,
                          OutputLength, PortId, TransactionId,
                          APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS,
                          STATUS_INVALID_PARAMETER);
                return;
            }

            if (!WdiTaskClaim(Context, &wdi->ConnectTask, WDI_TASK_CONNECT,
                              PortId, TransactionId, NULL)) {
                WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer,
                          OutputLength, PortId, TransactionId,
                          APPLE_BCM_WIFI_WDI_TASK_ALREADY_ACTIVE,
                          STATUS_DEVICE_BUSY);
                return;
            }

            /* All validation and task claim succeeded; commit per-connect
             * telemetry and session fields under WdiLock. */
            Context->StartTelemetry.connect_task_portid = PortId;
            Context->StartTelemetry.connect_task_txid = TransactionId;
            Context->StartTelemetry.connect_step_mask = 0;
            Context->StartTelemetry.connect_mac_generation =
                Context->StartTelemetry.mac_generation;
            Context->StartTelemetry.assoc_req_frame_mode =
                APPLE_BCM_WIFI_ASSOC_FRAME_MODE_PRODUCTION;
            Context->StartTelemetry.assoc_req_frame_source =
                APPLE_BCM_WIFI_ASSOC_SRC_NONE;
            Context->StartTelemetry.assoc_req_fixed_length = 0;
            Context->StartTelemetry.assoc_req_ie_length = 0;
            Context->StartTelemetry.assoc_req_total_length = 0;
            Context->StartTelemetry.assoc_req_capability = 0;
            Context->StartTelemetry.assoc_req_listen_interval = 0;
            Context->StartTelemetry.assoc_req_has_ssid = 0;
            Context->StartTelemetry.assoc_req_has_rates = 0;
            Context->StartTelemetry.assoc_req_has_ext_rates = 0;
            Context->StartTelemetry.assoc_req_has_rsne = 0;
            Context->StartTelemetry.assoc_req_has_wmm = 0;
            Context->StartTelemetry.assoc_result_sent_before_fw_assoc = 0;
            Context->StartTelemetry.assoc_req_frame_crc32 = 0;
            Context->StartTelemetry.assoc_result_generate_status = 0;
            Context->StartTelemetry.assoc_result_send_status = 0;
            Context->StartTelemetry.assoc_result_send_count = 0;
            RtlZeroMemory(
                Context->StartTelemetry.assoc_req_frame_first_32_bytes,
                sizeof(Context->StartTelemetry.assoc_req_frame_first_32_bytes));

            {
                KIRQL irql;

                KeAcquireSpinLock(&Context->WdiLock, &irql);
                wdi->StationAssociated = 0u;
                wdi->ConnectPairwiseKeyInstalled = 0u;
                wdi->AssocResultState = (uint8_t)AppleBcmAssocResultStateNone;
                wdi->AssocResultSendCount = 0;
                wdi->ConnectChannelNumber = connectChannelNumber;
                wdi->ConnectBandId = connectBandId;
                wdi->ConnectHasPmkid = localHasPmkid;
                RtlCopyMemory(wdi->ConnectPmkid, localPmkid,
                              sizeof(wdi->ConnectPmkid));
                wdi->ConnectBssMfpCapable = localBssMfpCapable;
                wdi->ConnectSsidLength = localSsidLen;
                RtlCopyMemory(wdi->ConnectSsid, localSsid, localSsidLen);
                RtlCopyMemory(wdi->ConnectBssid, bssid,
                              sizeof(wdi->ConnectBssid));
                wdi->ConnectSecurity = (uint8_t)security;
                wdi->ConnectAuthAlgo = connectAuthAlgo;
                wdi->ConnectReqIesLength = localReqIesLen;
                if (localReqIesLen > 0) {
                    RtlCopyMemory(wdi->ConnectReqIes, localReqIes,
                                  localReqIesLen);
                }
                wdi->AssocReqFrameLength = 0;
                wdi->AssocRespFrameLength = 0;
                wdi->ConnectMfpFromRsne = localMfpFromRsne;
                wdi->ConnectMfp = localMfp;
                wdi->ConnectGeneration++;
                KeReleaseSpinLock(&Context->WdiLock, irql);
            }

            AppleBcmWifiBeginEapolBuffering(Context);

            Context->StartTelemetry.connect_step_mask |=
                APPLE_BCM_WIFI_CSTEP_PARSED | APPLE_BCM_WIFI_CSTEP_TASK_CLAIMED;

            status = WdiQueueWork(Context, WDI_TASK_CONNECT, NULL, ops, opCount,
                                  haveFallback ? &fallbackOp : NULL, NULL, 0,
                                  0);
            if (!NT_SUCCESS(status)) {
                (VOID)WdiTaskRelease(Context, &wdi->ConnectTask, 0);
                AppleBcmWifiClearBufferedEapol(Context, TRUE);
                WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer,
                          OutputLength, PortId, TransactionId,
                          APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED, status);
                return;
            }
            Context->StartTelemetry.connect_step_mask |=
                APPLE_BCM_WIFI_CSTEP_FW_QUEUED;

            WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength,
                                  PortId, TransactionId, NDIS_STATUS_SUCCESS);
            Context->StartTelemetry.connect_step_mask |=
                APPLE_BCM_WIFI_CSTEP_M3_DONE;

            WDI_LOG(DPFLTR_INFO_LEVEL,
                    "connect started: %u-byte SSID, sec=%u auth=%lu mfp=%u "
                    "apMfp=%u bssid-specified=%d, %Iu ops, join v%lu, "
                    "%Iu-byte security IE, fallback %s\n",
                    wdi->ConnectSsidLength, (unsigned)security,
                    (ULONG)connectAuthAlgo, (unsigned)wdi->ConnectMfp,
                    (unsigned)wdi->ConnectBssMfpCapable, haveBssid, opCount,
                    joinVersion, ieLength, haveFallback ? "armed" : "absent");
        }
    }
    /*
     * M3 was completed inline above, and 0.138 also emits the whole connect
     * completion (ASSOCIATION_RESULT + LINK_STATE_CHANGE + CONNECT_COMPLETE)
     * synchronously here, optimistically. All refusal paths above complete the
     * request immediately, so a rejected connect never leaks it; a
     * firmware-reported failure AFTER the optimistic success is reported as an
     * unsolicited DISASSOCIATION via AppleBcmWifiWdiCompleteConnect(FALSE).
     */
}


/*
 * ==========================================================================
 * WDI_SET_ADD_CIPHER_KEYS -- the host supplicant's key push. (0.32.0.0)
 * ==========================================================================
 *
 * Windows runs the 4-way handshake itself and delivers the derived keys here.
 * Each container carries a key type (pairwise or group), an algorithm, the
 * key bytes in a per-algorithm blob, and optionally a peer MAC and a 6-byte
 * receive sequence count. They become "wsec_key" iovars; the byte layout and
 * the pairwise/group conventions are in AppleBcmWifiCore.h.
 *
 * ORDERING, WHICH IS THE PART THAT IS EASY TO GET WRONG. brcmfmac calls
 * brcmf_netdev_wait_pend8021x() before EVERY key write (cfg80211.c:569,
 * counter maintained at core.c:358-359 and :556-559): it blocks until every
 * in-flight EAPOL frame has been TX-completed. The reason is concrete -- if
 * the PTK is installed before EAPOL M4 has actually left the chip, M4 goes
 * out encrypted with a key the AP has not installed yet and the handshake
 * fails. This driver does not yet track pending EAPOL TX, so it CANNOT
 * reproduce that barrier; the risk is recorded here and in the .inx rather
 * than papered over, and it is the first thing to add if the handshake is
 * seen to fail at M4.
 *
 * The port is authorized only after every key in the request has been
 * accepted, which is the WiFiCx contract: association happens first with the
 * port closed, and this message is what opens it.
 */
static VOID
WdiHandleAddCipherKeys(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                       WIFIREQUEST Request, PVOID Buffer, UINT InputLength,
                       UINT OutputLength, UINT16 PortId, UINT32 TransactionId)
{
    WDI_SET_ADD_CIPHER_KEYS_PARAMETERS parsed;
    struct apple_bcm_wifi_iovar_op ops[APPLE_BCM_WIFI_KEY_MAX_OPS];
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;
    NTSTATUS status;
    size_t opCount = 0;
    UINT32 i;

    RtlZeroMemory(&parsed, sizeof(parsed));
    RtlZeroMemory(ops, sizeof(ops));
    WdiMakeTlvContext(Context, &tlv);

    if (InputLength < sizeof(WDI_MESSAGE_HEADER)) {
        WdiRefuse(Context, Request, WDI_SET_ADD_CIPHER_KEYS, Buffer,
                  OutputLength, PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_INPUT_TOO_SHORT, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    ndisStatus = ParseWdiSetAddCipherKeys(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WdiRefuse(Context, Request, WDI_SET_ADD_CIPHER_KEYS, Buffer,
                  OutputLength, PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED, STATUS_INVALID_PARAMETER);
        return;
    }

    Context->StartTelemetry.key_requests_seen++;
    Context->StartTelemetry.key_entries_seen += parsed.SetCipherKey.ElementCount;

    for (i = 0; i < parsed.SetCipherKey.ElementCount; i++) {
        const WDI_SET_ADD_CIPHER_KEYS_CONTAINER *entry =
            &parsed.SetCipherKey.pElements[i];
        enum apple_bcm_wifi_key_kind kind;
        const uint8_t *keyData = NULL;
        size_t keyLength = 0;
        const uint8_t *rsc = NULL;
        size_t rscLength = 0;
        uint8_t peer[6];

        Context->StartTelemetry.key_last_type =
            (uint32_t)entry->CipherKeyTypeInfo.KeyType;
        Context->StartTelemetry.key_last_algorithm =
            (uint32_t)entry->CipherKeyTypeInfo.CipherAlgorithm;
        Context->StartTelemetry.key_last_direction =
            (uint32_t)entry->CipherKeyTypeInfo.Direction;
        Context->StartTelemetry.key_last_index =
            entry->Optional.CipherKeyID_IsPresent
                ? (uint32_t)entry->CipherKeyID.CipherKeyID
                : 0u;

        if (opCount >= APPLE_BCM_WIFI_KEY_MAX_OPS)
            break;

        /*
         * CCMP and BIP-CMAC-128 (0.99.0.0). The container can also carry
         * TKIP/WEP/GCMP blobs and this driver refuses those for the same
         * reason the connect path does: it has no way to have tested any of
         * them, TKIP additionally needs a MIC-key swap that is not
         * implemented, and GCMP-128 has no arm in the reference's add_key
         * cipher map at all.
         *
         * The BIP blob is the 802.11w IGTK the host supplicant derives from
         * the 4-way handshake's GTK KDE. brcmfmac programs it as an
         * ordinary wsec_key with algo CRYPTO_ALGO_AES_CCM -- the
         * WLAN_CIPHER_SUITE_AES_CMAC arm of brcmf_cfg80211_add_key()
         * (key->algo = CRYPTO_ALGO_AES_CCM; val = AES_ENABLED) -- at key
         * index 4 or 5 with the group-key conventions (mac_addr NULL means
         * ext_key false: ea zero, BRCMF_PRIMARY_KEY), and the 6-byte IPN
         * rides the same rxiv fields the GTK's RSC does. WHICH BIP flavor
         * the index-4/5 key belongs to was already named to firmware by the
         * connect sequence's "bip" iovar (cfg80211.c:2011-2022).
         */
        if (entry->Optional.CCMPKey_IsPresent) {
            keyData = (const uint8_t *)entry->CCMPKey.pElements;
            keyLength = (size_t)entry->CCMPKey.ElementCount;
        } else if (entry->Optional.BIPKey_IsPresent) {
            if (entry->CipherKeyTypeInfo.KeyType ==
                WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY) {
                /* A "pairwise" BIP key is structurally meaningless -- BIP
                 * only ever protects group-addressed management frames. */
                WDI_LOG(DPFLTR_WARNING_LEVEL,
                        "cipher key %lu is a BIP blob marked pairwise; "
                        "skipped\n", (ULONG)i);
                continue;
            }
            if (!entry->Optional.CipherKeyID_IsPresent) {
                /* The IGTK lives at index 4 or 5 (802.11-2020 12.7.2, and
                 * BRCMF_MAX_DEFAULT_KEYS is 6 exactly to hold it). With no
                 * delivered key id the fallback below would be 0 -- the
                 * PTK's slot -- and installing it there would tear down the
                 * data path to protect nothing. */
                WDI_LOG(DPFLTR_WARNING_LEVEL,
                        "cipher key %lu is a BIP blob with no key id; "
                        "skipped rather than clobbering index 0\n", (ULONG)i);
                continue;
            }
            keyData = (const uint8_t *)entry->BIPKey.pElements;
            keyLength = (size_t)entry->BIPKey.ElementCount;
        } else {
            WDI_LOG(DPFLTR_WARNING_LEVEL,
                    "cipher key %lu carries no CCMP or BIP blob; only CCMP "
                    "data keys and the BIP-CMAC-128 IGTK are programmed by "
                    "this driver\n", (ULONG)i);
            continue;
        }
        Context->StartTelemetry.key_last_length = (uint32_t)keyLength;

        /* WDI_CIPHER_KEY_TYPE_INFO_CONTAINER is a typedef of
         * WDI_CIPHER_KEY_TYPE_STRUCT (TlvGenerated_.hpp:4150), whose member
         * is KeyType (:1749). PAIRWISE maps to the peer-addressed key
         * convention; GROUP, IGTK (3) and BIGTK (4) all take the group
         * convention (ea zero, BRCMF_PRIMARY_KEY) -- for the IGTK that is
         * exactly what the reference's mac_addr==NULL add_key produces. */
        kind = (entry->CipherKeyTypeInfo.KeyType ==
                WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY)
                   ? APPLE_BCM_WIFI_KEY_PAIRWISE
                   : APPLE_BCM_WIFI_KEY_GROUP;

        RtlZeroMemory(peer, sizeof(peer));
        if (entry->Optional.PeerMacAddress_IsPresent)
            RtlCopyMemory(peer, entry->PeerMacAddress.Address, sizeof(peer));
        else if (kind == APPLE_BCM_WIFI_KEY_PAIRWISE)
            /* A pairwise key with no peer address: fall back to the BSS we
             * associated to, which is what it can only mean. */
            RtlCopyMemory(peer, Context->Wdi.ConnectBssid, sizeof(peer));

        if (entry->Optional.ReceiveSequenceCount_IsPresent) {
            rsc = (const uint8_t *)entry->ReceiveSequenceCount
                      .ReceiveSequenceCount;
            rscLength = 6u;
        }
        Context->StartTelemetry.key_last_rsc_present =
            entry->Optional.ReceiveSequenceCount_IsPresent ? 1u : 0u;

        if (!AppleBcmWifiBuildAddCipherKeyOp(
                entry->Optional.CipherKeyID_IsPresent
                    ? (uint32_t)entry->CipherKeyID.CipherKeyID
                    : 0u,
                keyData, keyLength, APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM, kind,
                peer, rsc, rscLength, &ops[opCount])) {
            CleanupParsedWdiSetAddCipherKeys(&parsed);
            WDI_LOG(DPFLTR_ERROR_LEVEL,
                    "cipher key %lu (kind=%d, %Iu bytes) could not be encoded; "
                    "refusing rather than installing a key firmware would "
                    "accept and never use\n",
                    (ULONG)i, (int)kind, keyLength);
            WdiRefuse(Context, Request, WDI_SET_ADD_CIPHER_KEYS, Buffer,
                      OutputLength, PortId, TransactionId,
                      APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS,
                      STATUS_INVALID_PARAMETER);
            return;
        }
        if (kind == APPLE_BCM_WIFI_KEY_PAIRWISE)
            Context->StartTelemetry.key_pairwise_queued++;
        else
            Context->StartTelemetry.key_group_queued++;
        opCount++;
    }
    CleanupParsedWdiSetAddCipherKeys(&parsed);

    if (opCount == 0) {
        WdiRefuse(Context, Request, WDI_SET_ADD_CIPHER_KEYS, Buffer,
                  OutputLength, PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS,
                  STATUS_INVALID_PARAMETER);
        return;
    }

    status = WdiQueueWork(Context, WDI_SET_ADD_CIPHER_KEYS, NULL, ops,
                          opCount, NULL, Request, PortId, TransactionId);
    RtlSecureZeroMemory(ops, sizeof(ops));
    if (!NT_SUCCESS(status)) {
        WdiRefuse(Context, Request, WDI_SET_ADD_CIPHER_KEYS, Buffer,
                  OutputLength, PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED, status);
        return;
    }

    WDI_LOG(DPFLTR_INFO_LEVEL,
            "%Iu cipher key(s) queued for firmware; M3 retained until the "
            "PASSIVE_LEVEL write completes\n",
            opCount);
}

static VOID
WdiHandleDeleteCipherKeys(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                          WIFIREQUEST Request, PVOID Buffer, UINT InputLength,
                          UINT OutputLength, UINT16 PortId,
                          UINT32 TransactionId)
{
    WDI_SET_DELETE_CIPHER_KEYS_PARAMETERS parsed;
    struct apple_bcm_wifi_iovar_op ops[APPLE_BCM_WIFI_CONNECT_MAX_OPS];
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;
    NTSTATUS status;
    size_t opCount = 0;
    UINT32 i;

    RtlZeroMemory(&parsed, sizeof(parsed));
    RtlZeroMemory(ops, sizeof(ops));
    WdiMakeTlvContext(Context, &tlv);

    ndisStatus = ParseWdiSetDeleteCipherKeys(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WDI_LOG(DPFLTR_WARNING_LEVEL,
                "ParseWdiSetDeleteCipherKeys failed 0x%08lx\n",
                (ULONG)ndisStatus);
        WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                              TransactionId, NDIS_STATUS_SUCCESS);
        return;
    }

    for (i = 0;
         i < parsed.CipherKeyInfo.ElementCount &&
         opCount < APPLE_BCM_WIFI_CONNECT_MAX_OPS;
         i++) {
        const WDI_SET_DELETE_CIPHER_KEYS_CONTAINER *entry =
            &parsed.CipherKeyInfo.pElements[i];
        enum apple_bcm_wifi_key_kind kind =
            (entry->CipherKeyTypeInfo.KeyType == WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY)
                ? APPLE_BCM_WIFI_KEY_PAIRWISE
                : APPLE_BCM_WIFI_KEY_GROUP;
        uint32_t keyId = entry->Optional.CipherKeyID_IsPresent
                             ? (uint32_t)entry->CipherKeyID.CipherKeyID
                             : 0u;
        uint8_t peer[6];

        RtlZeroMemory(peer, sizeof(peer));
        if (entry->Optional.PeerMacAddress_IsPresent)
            RtlCopyMemory(peer, entry->PeerMacAddress.Address, sizeof(peer));
        else if (kind == APPLE_BCM_WIFI_KEY_PAIRWISE)
            RtlCopyMemory(peer, Context->Wdi.ConnectBssid, sizeof(peer));

        if (AppleBcmWifiBuildDeleteCipherKeyOp(keyId, kind, peer,
                                               &ops[opCount])) {
            opCount++;
        }
    }
    CleanupParsedWdiSetDeleteCipherKeys(&parsed);

    if (opCount == 0) {
        WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                              TransactionId, NDIS_STATUS_SUCCESS);
        return;
    }

    status = WdiQueueWork(Context, WDI_SET_DELETE_CIPHER_KEYS, NULL, ops,
                          opCount, NULL, Request, PortId, TransactionId);
    if (!NT_SUCCESS(status)) {
        WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                              TransactionId, NDIS_STATUS_SUCCESS);
        return;
    }
}

static VOID
WdiHandleDefaultKeyId(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                      WIFIREQUEST Request, PVOID Buffer, UINT InputLength,
                      UINT OutputLength, UINT16 PortId, UINT32 TransactionId)
{
    WDI_SET_DEFAULT_KEY_ID_PARAMETERS parsed;
    TLV_CONTEXT tlv;

    RtlZeroMemory(&parsed, sizeof(parsed));
    WdiMakeTlvContext(Context, &tlv);
    if (ParseWdiSetDefaultKeyId(
            (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
            (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv,
            &parsed) == NDIS_STATUS_SUCCESS) {
        CleanupParsedWdiSetDefaultKeyId(&parsed);
    }
    WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                          TransactionId, NDIS_STATUS_SUCCESS);
}

static VOID
WdiHandleDisconnect(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WIFIREQUEST Request,
                    PVOID Buffer, UINT InputLength, UINT OutputLength,
                    UINT16 PortId, UINT32 TransactionId)
{
    struct apple_bcm_wifi_iovar_op op;
    WDI_TASK_DISCONNECT_PARAMETERS parsed;
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;
    NTSTATUS status;
    const uint8_t *bssid = Context->Wdi.ConnectBssid;
    uint16_t reason = APPLE_BCM_WIFI_REASON_DEAUTH_LEAVING;

    /*
     * The REAL peer and reason (0.74.0.0, wiring audit W4-6):
     * WDI_TASK_DISCONNECT carries both (WDI_DISCONNECT_PARAMETERS:
     * MacAddress + Disassociation80211Reason, TlvGenerated_.hpp:1647-1657),
     * and brcmf_cfg80211_disconnect() sends exactly those in the
     * brcmf_scb_val_le (cfg80211.c:2386-2390). A parse failure falls back
     * to the cached connect BSSID and reason 3 (DEAUTH_LEAVING) rather than
     * refusing: a refused disconnect strands the stack associated, which is
     * strictly worse than a deauth with a default reason.
     */
    RtlZeroMemory(&parsed, sizeof(parsed));
    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = ParseWdiTaskDisconnect(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus == NDIS_STATUS_SUCCESS) {
        bssid = parsed.DisconnectParameters.MacAddress.Address;
        reason = parsed.DisconnectParameters.Disassociation80211Reason;
        if (reason == 0)
            reason = APPLE_BCM_WIFI_REASON_DEAUTH_LEAVING;
    } else {
        WDI_LOG(DPFLTR_WARNING_LEVEL,
                "ParseWdiTaskDisconnect failed 0x%08lx; disconnecting the "
                "cached connect target with reason 3 instead of refusing\n",
                (ULONG)ndisStatus);
    }

    RtlZeroMemory(&op, sizeof(op));
    AppleBcmWifiBuildDisconnectOpEx(&op, bssid, reason);

    if (ndisStatus == NDIS_STATUS_SUCCESS)
        CleanupParsedWdiTaskDisconnect(&parsed);

    /* Hold the request (0.126.0.0) -- completed after DISCONNECT_COMPLETE. */
    if (!WdiTaskClaim(Context, &Context->Wdi.ConnectTask, WDI_TASK_DISCONNECT,
                      PortId, TransactionId, Request)) {
        WdiRefuse(Context, Request, WDI_TASK_DISCONNECT, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_TASK_ALREADY_ACTIVE, STATUS_DEVICE_BUSY);
        return;
    }

    status = WdiQueueWork(Context, WDI_TASK_DISCONNECT, NULL, &op, 1, NULL,
                          NULL, 0, 0);
    if (!NT_SUCCESS(status)) {
        (VOID)WdiTaskRelease(Context, &Context->Wdi.ConnectTask, 0);
        WdiRefuse(Context, Request, WDI_TASK_DISCONNECT, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED, status);
        return;
    }
    /* M3 deferred to AppleBcmWifiWdiCompleteDisconnect (after the M4). */
}

/*
 * DOT11_RESET returns the port to a clean, disconnected state and -- when
 * WiFiCx supplies a ResetMACAddress (0.139.0.0) -- sets the port's station MAC.
 * The firmware reset equivalent is a disassociation (there is no separate
 * "reset" iovar, and bringing the interface down would tear down the msgbuf
 * rings this driver depends on). The MAC is applied AFTER that reset op, in the
 * async completion, because a reset can restore cur_etheraddr to its default;
 * applying it before would let the reset clobber it.
 *
 * Ignoring ResetMACAddress was the WPA2-timeout bug: WiFiCx assigns the station
 * MAC through SET_ADAPTER_CONFIGURATION and then per-port DOT11_RESET, and left
 * firmware's cur_etheraddr diverged from the MAC WiFiCx's port state machine
 * believed the port owned, so CONNECT_COMPLETE never advanced the port to
 * operational and the 4-way handshake timed out.
 */
static VOID
WdiHandleDot11Reset(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WIFIREQUEST Request,
                    PVOID Buffer, UINT InputLength, UINT OutputLength,
                    UINT16 PortId, UINT32 TransactionId)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    struct apple_bcm_wifi_start_telemetry_v1 *t = &Context->StartTelemetry;
    WDI_TASK_DOT11_RESET_PARAMETERS parsed;
    struct apple_bcm_wifi_iovar_op op;
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;
    NTSTATUS status;
    uint8_t requestedMac[6];
    BOOLEAN haveMac = FALSE;

    /* Fresh per-reset telemetry record: the MAC-apply fields are filled by the
     * completion, so clear them here to avoid reading a prior reset's values. */
    t->reset_port_id = PortId;
    t->reset_transaction_id = TransactionId;
    t->reset_set_default_mib = 0u;
    t->reset_mac_present = 0u;
    t->reset_mac_source = APPLE_BCM_WIFI_MAC_SOURCE_PERMANENT;
    t->firmware_set_mac_status = 0;
    t->firmware_get_mac_status = 0;
    t->firmware_mac_verified = 0u;
    t->netadapter_current_mac_applied = 0u;
    t->reset_m3_status = 0;
    t->reset_m4_status = 0;
    RtlZeroMemory(t->reset_requested_mac, sizeof(t->reset_requested_mac));
    RtlZeroMemory(t->reset_previous_active_mac,
                  sizeof(t->reset_previous_active_mac));
    RtlZeroMemory(t->firmware_mac_before, sizeof(t->firmware_mac_before));
    RtlZeroMemory(t->firmware_mac_readback, sizeof(t->firmware_mac_readback));

    /* Parse the WHOLE reset: SetDefaultMIB, the optional ResetMACAddress, and
     * the optional MLO link-MAC-present bit (logged, not silently dropped). */
    RtlZeroMemory(&parsed, sizeof(parsed));
    RtlZeroMemory(requestedMac, sizeof(requestedMac));
    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = ParseWdiTaskDot11Reset(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    t->reset_parse_status = (int32_t)ndisStatus;
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WDI_LOG(DPFLTR_ERROR_LEVEL, "ParseWdiTaskDot11Reset failed 0x%08lx\n",
                (ULONG)ndisStatus);
        WdiRefuse(Context, Request, WDI_TASK_DOT11_RESET, Buffer, OutputLength,
                  PortId, TransactionId, APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED,
                  STATUS_INVALID_PARAMETER);
        return;
    }

    t->reset_set_default_mib =
        parsed.Dot11ResetParameters.SetDefaultMIB ? 1u : 0u;
    if (parsed.Optional.ResetMloLinkMACAddresses_IsPresent) {
        WDI_LOG(DPFLTR_INFO_LEVEL, "%s",
                "DOT11_RESET carries MLO link MAC addresses; this single-link "
                "station logs and ignores them\n");
    }
    if (parsed.Optional.ResetMACAddress_IsPresent) {
        /* Copy into owned storage BEFORE cleanup -- the firmware op is async. */
        RtlCopyMemory(requestedMac, parsed.ResetMACAddress.Address, 6);
        haveMac = TRUE;
    }
    CleanupParsedWdiTaskDot11Reset(&parsed);

    if (haveMac) {
        RtlCopyMemory(t->reset_requested_mac, requestedMac, 6);
        t->reset_mac_present = 1u;
        t->reset_mac_source = APPLE_BCM_WIFI_MAC_SOURCE_DOT11_RESET;
        /* Reject the address WiFiCx must never hand a station (all-zero,
         * broadcast, any multicast/group). A bad address is a failed reset, not
         * a silently-ignored MAC. */
        if (!WdiMacIsValidUnicast(requestedMac)) {
            WDI_LOG(DPFLTR_ERROR_LEVEL,
                    "DOT11_RESET ResetMACAddress %02x:%02x:%02x:%02x:%02x:%02x "
                    "is not a valid unicast station address; refusing\n",
                    requestedMac[0], requestedMac[1], requestedMac[2],
                    requestedMac[3], requestedMac[4], requestedMac[5]);
            WdiRefuse(Context, Request, WDI_TASK_DOT11_RESET, Buffer,
                      OutputLength, PortId, TransactionId,
                      APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS,
                      STATUS_INVALID_PARAMETER);
            return;
        }
    }

    /* The firmware reset step: a disassoc naming the peer we actually hold (the
     * cached connect BSSID -- all-zero when there was never a connect, the
     * legacy wildcard form) with DEAUTH_LEAVING, per brcmf_scb_val_le
     * (cfg80211.c:2386-2390). It runs FIRST (before the MAC set), so the
     * redundant disassoc can never disturb the freshly-applied identity. */
    RtlZeroMemory(&op, sizeof(op));
    AppleBcmWifiBuildDisconnectOpEx(&op, wdi->ConnectBssid,
                                    APPLE_BCM_WIFI_REASON_DEAUTH_LEAVING);

    /*
     * Abandon any outstanding connect or disconnect first: after a reset
     * nothing may still be waiting for an M4 that will never come. Abandoning
     * must COMPLETE its held M3 request (0.126.0.0), not just drop the slot --
     * otherwise that OID hangs forever. Fail it: the reset supersedes it.
     */
    {
        APPLE_BCM_WIFI_WDI_TASK abandoned =
            WdiTaskRelease(Context, &wdi->ConnectTask, 0);
        WdiCompleteHeldTask(Context, &abandoned, NDIS_STATUS_FAILURE);
    }
    /* Hold the request (0.126.0.0) -- completed after DOT11_RESET_COMPLETE. */
    if (!WdiTaskClaim(Context, &wdi->ConnectTask, WDI_TASK_DOT11_RESET,
                      PortId, TransactionId, Request)) {
        WdiRefuse(Context, Request, WDI_TASK_DOT11_RESET, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_TASK_ALREADY_ACTIVE, STATUS_DEVICE_BUSY);
        return;
    }

    {
        KIRQL irql;

        KeAcquireSpinLock(&Context->WdiLock, &irql);
        wdi->ConnectGeneration++;
        KeReleaseSpinLock(&Context->WdiLock, irql);
    }

    /* Stash the validated MAC for the completion to apply AFTER the reset op. */
    wdi->ResetMacPending = haveMac ? 1u : 0u;
    if (haveMac)
        RtlCopyMemory(wdi->ResetRequestedMac, requestedMac, 6);
    else
        RtlZeroMemory(wdi->ResetRequestedMac, sizeof(wdi->ResetRequestedMac));

    status = WdiQueueWork(Context, WDI_TASK_DOT11_RESET, NULL, &op, 1, NULL,
                          NULL, 0, 0);
    if (!NT_SUCCESS(status)) {
        wdi->ResetMacPending = 0u;
        (VOID)WdiTaskRelease(Context, &wdi->ConnectTask, WDI_TASK_DOT11_RESET);
        WdiRefuse(Context, Request, WDI_TASK_DOT11_RESET, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED, status);
        return;
    }
    /* M3 + M4 (and the MAC apply) deferred to AppleBcmWifiWdiCompleteDot11Reset. */
}

/*
 * WDI_SET_ADAPTER_CONFIGURATION (0.139.0.0): an adapter-scope property, normally
 * sent BEFORE any port exists. Its payload is advisory for this device
 * (link-quality bar map, PLDR support) except for one thing that is not: the
 * optional configured MAC. WiFiCx assigns the station MAC through this OID and
 * then per-port DOT11_RESET, so this MAC is the adapter-config tier of the
 * precedence permanent < SET_ADAPTER_CONFIGURATION < DOT11_RESET.
 *
 * Because the OID normally arrives before the NETADAPTER is created, the MAC is
 * cached (AdapterConfiguredMac) and consumed at EvtCreateAdapter. If the adapter
 * already exists, the apply is deferred to PASSIVE_LEVEL (this dispatch can run
 * at DISPATCH). Either way the OID itself is accepted with a success header --
 * that is what lets initialization proceed.
 */
static VOID
WdiHandleSetAdapterConfiguration(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                 WIFIREQUEST Request, PVOID Buffer,
                                 UINT InputLength, UINT OutputLength,
                                 UINT16 PortId, UINT32 TransactionId)
{
    WDI_SET_FIRMWARE_CONFIGURATION_PARAMETERS parsed;
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;
    uint8_t mac[6];
    BOOLEAN haveMac = FALSE;

    RtlZeroMemory(&parsed, sizeof(parsed));
    RtlZeroMemory(mac, sizeof(mac));
    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = ParseWdiSetAdapterConfiguration(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus == NDIS_STATUS_SUCCESS) {
        if (parsed.Optional.MacAddress_IsPresent) {
            RtlCopyMemory(mac, parsed.MacAddress.Address, 6);
            haveMac = TRUE;
        }
        CleanupParsedWdiSetAdapterConfiguration(&parsed);
    } else {
        WDI_LOG(DPFLTR_WARNING_LEVEL,
                "ParseWdiSetAdapterConfiguration failed 0x%08lx; accepting the "
                "advisory OID without a configured MAC\n", (ULONG)ndisStatus);
    }

    if (haveMac && WdiMacIsValidUnicast(mac)) {
        if (Context->ProvisionedMacValid &&
            !RtlEqualMemory(mac, Context->ProvisionedMac, 6)) {
            WDI_LOG(DPFLTR_INFO_LEVEL,
                    "SET_ADAPTER_CONFIGURATION MAC ignored because the "
                    "platform provisioned an exact ADT address\n");
            RtlCopyMemory(mac, Context->ProvisionedMac, 6);
        }
        RtlCopyMemory(Context->AdapterConfiguredMac, mac, 6);
        Context->AdapterConfiguredMacValid = TRUE;
        WDI_LOG(DPFLTR_INFO_LEVEL,
                "SET_ADAPTER_CONFIGURATION configured MAC "
                "%02x:%02x:%02x:%02x:%02x:%02x cached (adapter %s)\n",
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                Context->Adapter != NULL ? "exists -> applying"
                                         : "not yet created -> stashed");
        if (Context->Adapter != NULL && Context->FirmwareReady) {
            (VOID)WdiQueueApplyMac(Context, mac,
                                   APPLE_BCM_WIFI_MAC_SOURCE_ADAPTER_CFG);
        }
    } else if (haveMac) {
        WDI_LOG(DPFLTR_WARNING_LEVEL,
                "SET_ADAPTER_CONFIGURATION MAC %02x:%02x:%02x:%02x:%02x:%02x is "
                "not a valid unicast address; ignoring the MAC (OID still "
                "accepted)\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                          TransactionId, NDIS_STATUS_SUCCESS);
}

/*
 * WDI_ABORT_TASK (0.74.0.0, wiring audit W4-6): the stack cancelling an
 * outstanding task -- in this driver's command surface, that can only
 * usefully be the scan. The real firmware abort is the request==NULL
 * scan-params body sent as direct BRCMF_C_SCAN (brcmf_notify_escan_complete's
 * fw_abort arm, cfg80211.c:869-878), built by AppleBcmWifiBuildScanAbort()
 * in the NEGOTIATED scan version; there was no abort caller at all before
 * this. The aborted scan's own SCAN_COMPLETE M4 arrives via the ABORT-status
 * ESCAN_RESULT event (or is forced by the work item if the command fails);
 * this message's OWN completion is just its M3.
 */
static VOID
WdiHandleAbortTask(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WIFIREQUEST Request,
                   PVOID Buffer, UINT InputLength, UINT OutputLength,
                   UINT16 PortId, UINT32 TransactionId)
{
    WDI_TASK_ABORT_PARAMETERS parsed;
    struct apple_bcm_wifi_iovar_op op;
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;
    NTSTATUS status;
    uint32_t scanVersion = WdiScanVersion(Context);
    UINT32 originalTransaction = 0;
    size_t abortLength;
    BOOLEAN scanOutstanding;
    KIRQL irql;

    RtlZeroMemory(&parsed, sizeof(parsed));
    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = ParseWdiAbortTask(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WdiRefuse(Context, Request, WDI_ABORT_TASK, Buffer, OutputLength,
                  PortId, TransactionId, APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED,
                  STATUS_INVALID_PARAMETER);
        return;
    }
    originalTransaction = parsed.CancelParameters.OriginalTransactionId;
    CleanupParsedWdiAbortTask(&parsed);

    KeAcquireSpinLock(&Context->WdiLock, &irql);
    scanOutstanding =
        (BOOLEAN)(Context->Wdi.ScanTask.MessageId == WDI_TASK_SCAN &&
                  Context->Wdi.ScanTask.TransactionId == originalTransaction);
    KeReleaseSpinLock(&Context->WdiLock, irql);

    if (!scanOutstanding) {
        /*
         * Nothing matching is outstanding: the task already completed (its
         * M4 is on the wire or long gone), or it is the connect family,
         * whose firmware sequence has no cancel short of a disassoc the
         * stack did not ask for. Either way a header-only success is the
         * honest answer -- cancellation of a finished task is a no-op --
         * and the log names what was declined.
         */
        WDI_LOG(DPFLTR_INFO_LEVEL,
                "abort for transaction %lu matches no outstanding scan task; "
                "completing as a no-op\n", originalTransaction);
        WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                              TransactionId, NDIS_STATUS_SUCCESS);
        return;
    }

    RtlZeroMemory(&op, sizeof(op));
    abortLength = AppleBcmWifiBuildScanAbort(scanVersion, op.payload,
                                             sizeof(op.payload));
    if (abortLength == 0) {
        WdiRefuse(Context, Request, WDI_ABORT_TASK, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS,
                  STATUS_INVALID_PARAMETER);
        return;
    }
    op.command = APPLE_BCM_WIFI_C_SCAN;
    op.payload_length = (uint16_t)abortLength;

    status = WdiQueueWork(Context, WDI_ABORT_TASK, NULL, &op, 1, NULL, NULL,
                          0, 0);
    if (!NT_SUCCESS(status)) {
        WdiRefuse(Context, Request, WDI_ABORT_TASK, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED, status);
        return;
    }

    WDI_LOG(DPFLTR_INFO_LEVEL,
            "scan abort queued (scan version %lu, %Iu-byte params body) for "
            "transaction %lu\n", scanVersion, abortLength,
            originalTransaction);
    WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                          TransactionId, NDIS_STATUS_SUCCESS);
}

/*
 * SET_RADIO_STATE carries the software radio state only; the hardware kill
 * switch is reported through capabilities. There is no firmware contact here,
 * so it completes inline -- with BOTH the M3 request completion AND the M4
 * completion INDICATION. WiFiCx runs SET_RADIO_STATE as the first TASK of its
 * post-adapter init sequence and serializes on it: a task's M3 alone does not
 * finish it, WiFiCx pends adapter bring-up until it receives
 * WDI_INDICATION_SET_RADIO_STATE_COMPLETE carrying the task's (M1) transaction
 * id (Microsoft WiFiCx sample, TransitionTraits<WDI_TASK_SET_RADIO_STATE>).
 * Omitting the M4 is why the adapter registered (NetCfgInstanceId / "Wi-Fi")
 * but never went operational and WlanSvc never enumerated the interface.
 */
static VOID
WdiHandleSetRadioState(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                       WIFIREQUEST Request, PVOID Buffer, UINT InputLength,
                       UINT OutputLength, UINT16 PortId, UINT32 TransactionId)
{
    WDI_SET_RADIO_STATE_PARAMETERS parsed;
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;

    RtlZeroMemory(&parsed, sizeof(parsed));
    WdiMakeTlvContext(Context, &tlv);

    ndisStatus = ParseWdiTaskSetRadioState(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WdiRefuse(Context, Request, WDI_TASK_SET_RADIO_STATE, Buffer,
                  OutputLength, PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED, STATUS_INVALID_PARAMETER);
        return;
    }

    WDI_LOG(DPFLTR_INFO_LEVEL, "software radio state set to %u\n",
            (UINT)parsed.SoftwareRadioState);
    CleanupParsedWdiTaskSetRadioState(&parsed);

    WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                          TransactionId, NDIS_STATUS_SUCCESS);
    /* M4: the task-completion indication WiFiCx blocks the init sequence on.
     * Header-only, carrying the M1 transaction id (see the note above). */
    (VOID)WdiIndicateHeaderOnly(Context, WDI_INDICATION_SET_RADIO_STATE_COMPLETE,
                                PortId, TransactionId, NDIS_STATUS_SUCCESS);
    /* The unsolicited radio-status update reflects the new software state. */
    (VOID)WdiIndicateHeaderOnly(Context, WDI_INDICATION_RADIO_STATUS, PortId,
                                WDI_TRANSACTION_ID_UNSOLICIT,
                                NDIS_STATUS_SUCCESS);
}

/* ==========================================================================
 * Entry points
 * ========================================================================== */

/*
 * Publish the Wi-Fi capabilities.
 *
 * In WiFiCx these REPLACE the old WDI_GET_ADAPTER_CAPABILITIES (37) message:
 * the framework never sends it, and a driver that waits for it advertises
 * nothing at all. That is worth stating because the previous command surface
 * handled neither, so the adapter had no declared capabilities from either
 * route.
 *
 * Only the device and station sets are published here. Band and PHY
 * capabilities are deliberately NOT published: WIFI_BAND_INFO wants the valid
 * channel-mapping entries and channel widths per band, and WIFI_PHY_INFO wants
 * the supported data-rate table. This driver does not yet query the firmware's
 * regulatory or rate tables, and a fabricated channel list is worse than an
 * absent one -- it would invite the stack to ask for channels the firmware
 * will reject, turning a missing-capability problem into a scan that silently
 * returns nothing. Deriving them needs a live bring-up reading the "chanspecs"
 * and "cur_ratespec" iovars.
 */
static VOID
WdiPublishCapabilities(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    /* Static because WifiDeviceSetStationCapabilities stores the pointers
     * rather than copying the lists. */
    static DOT11_AUTH_CIPHER_PAIR unicastAlgorithms[] = {
        { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
        { DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP },
        { DOT11_AUTH_ALGO_RSNA, DOT11_CIPHER_ALGO_CCMP },
        { DOT11_AUTH_ALGO_WPA3_ENT, DOT11_CIPHER_ALGO_CCMP },
    };
    static DOT11_AUTH_CIPHER_PAIR multicastAlgorithms[] = {
        { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
        { DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP },
        { DOT11_AUTH_ALGO_RSNA, DOT11_CIPHER_ALGO_CCMP },
        { DOT11_AUTH_ALGO_WPA3_ENT, DOT11_CIPHER_ALGO_CCMP },
    };
    /*
     * 802.11w (0.99.0.0; RE-ENABLED 0.101.0.0) -- THE TRANSITION-AP GATE.
     *
     * ROOT CAUSE, verified against WiFiCx 26100 behavior: when a beacon RSNE
     * advertises a group-management cipher (such as BIP on any PMF/MFPC AP),
     * WiFiCx requires the connect criteria's cipher list to include that
     * group-management cipher. The criteria only include BIP when the adapter
     * advertises MFP support. With MFPCapable=0 / no multicast-mgmt pair (the
     * 0.100 revert), BIP is omitted from the criteria, the group-mgmt check
     * rejects every PMF-capable AP, and the BSS is judged un-associable ->
     * "the specific network is not available" (event 8002, RSSI 255). This is
     * why modern adapters -- which advertise MFP+BIP -- connect to PMF-capable
     * APs while this driver did not. (Beacon freshness is tracked using host
     * receive timestamps rather than WDI_TLV_BSS_ENTRY_AGE_INFO, so a missing
     * age TLV does not gate connect. The GCMP-128 shown in event 11000 is the profile's nominal top
     * cipher and is cosmetic: the matcher only requires the BSS's OWN ciphers
     * to be a subset of the criteria, so an extra unsupported GCMP in the
     * criteria never rejects a CCMP BSS.)
     *
     * The truth to tell: brcmfmac has driven 802.11w on this firmware family
     * for years (BRCMF_FEAT_MFP; the "mfp" iovar + "bip" suite write in
     * brcmf_set_key_mgmt, cfg80211.c:1965-2022; the IGTK as a wsec_key at
     * index 4/5, cfg80211.c WLAN_CIPHER_SUITE_AES_CMAC -> CRYPTO_ALGO_AES_CCM),
     * and every piece is wired here: the connect path derives mfp/bip and
     * WdiHandleAddCipherKeys() programs the BIP IGTK. The pair {RSNA_PSK, BIP}
     * mirrors the legacy native-802.11 pInfraSupportedMcastMgmtAlgoPairs
     * contract (windot11.h:1934), which is what
     * WDI_TLV_MULTICAST_MGMT_ALGORITHM_LIST (0x15) carries for a station
     * (WiFiCxModel.xml StationAttributesContainer). The AP makes MFP OPTIONAL
     * (RSN cap 0x0080 = MFPC, not MFPR), so advertising MFP-capable keeps a
     * plain WPA2-PSK/CCMP association -- MFP negotiates to CAPABLE, exactly as
     * macOS/brcmfmac do -- while satisfying the group-mgmt-cipher match.
     */
    static DOT11_AUTH_CIPHER_PAIR multicastMgmtAlgorithms[] = {
        { DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_BIP },
        { DOT11_AUTH_ALGO_RSNA, DOT11_CIPHER_ALGO_BIP },
        { DOT11_AUTH_ALGO_WPA3_ENT, DOT11_CIPHER_ALGO_BIP },
    };
    /* The AKM selectors this station implements, in 00-0F-AC:type encoding:
     * PSK (:2), 802.1X (:1), and 802.1X-SHA256 (:5). */
    static RSNA_AKM_SUITE akmSuites[] = {
        rsna_akm_psk,
        rsna_akm_1x,
        rsna_akm_1x_sha256,
    };
    WIFI_DEVICE_CAPABILITIES deviceCapabilities;
    WIFI_STATION_CAPABILITIES stationCapabilities;
    NTSTATUS status;

    WIFI_DEVICE_CAPABILITIES_INIT(&deviceCapabilities);
    deviceCapabilities.HardwareRadioState = TRUE;
    deviceCapabilities.SoftwareRadioState = TRUE;
    /* [4388] Two spatial streams. Anything larger would be an invention; the
     * figure is not read back from firmware yet. */
    deviceCapabilities.NumRxStreams = 2;
    deviceCapabilities.NumTxStreams = 2;
    deviceCapabilities.NumRadios = 1;
    deviceCapabilities.SupportsNonWdiOidRequests = FALSE;
    deviceCapabilities.ActionFramesSupported = FALSE;
    deviceCapabilities.MACAddressRandomization = FALSE;
    deviceCapabilities.FastTransitionSupported = FALSE;
    /* Reported FALSE on purpose: SAE needs the WDI_SET_SAE_AUTH_PARAMS /
     * SAE_AUTH_PARAMS_NEEDED exchange, which this driver does not implement,
     * and claiming it would make the stack offer WPA3 networks it cannot
     * actually join. */
    deviceCapabilities.SAEAuthenticationSupported = FALSE;
    status = WifiDeviceSetDeviceCapabilities(Context->Device,
                                             &deviceCapabilities);
    Context->StartTelemetry.device_caps_status = (int32_t)status;
    if (!NT_SUCCESS(status)) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "WifiDeviceSetDeviceCapabilities failed 0x%08lx\n", status);
    }

    WIFI_STATION_CAPABILITIES_INIT(&stationCapabilities);
    /* Must be >= the SSID count this driver is willing to put in one escan
     * request, or the stack may hand us more than we can carry. */
    stationCapabilities.ScanSSIDListSize = APPLE_BCM_WIFI_SCAN_MAX_SSIDS;
    stationCapabilities.DesiredSSIDListSize = 1;
    stationCapabilities.PrivacyExemptionListSize = 8;
    stationCapabilities.KeyMappingTableSize = 4;
    /* 6, not 4: the wsec_key table really has six slots
     * (BRCMF_MAX_DEFAULT_KEYS, cfg80211.h:90) and 802.11w parks the IGTK at
     * index 4 or 5. Declaring 4 invites the stack to believe the IGTK has
     * nowhere to live. */
    stationCapabilities.DefaultKeyTableSize = APPLE_BCM_WIFI_MAX_DEFAULT_KEYS;
    stationCapabilities.WEPKeyValueMaxLength = 0;
    /* 1 (RE-ENABLED 0.101.0.0, reverting the 0.100 MFPCapable=0). See the
     * transition-AP-gate note above: WiFiCx's own connect matcher requires the
     * AP's BIP group-management cipher to be in the connect criteria, and that
     * only happens when this station advertises MFP. MFPCapable=0 made the
     * group-mgmt leg fail for every PMF-capable AP, which is the "not
     * available" no-CONNECT symptom. The earlier "GCMP prepend" theory that
     * motivated the revert is disproved by the matcher's subset semantics. */
    stationCapabilities.MFPCapable = 1;
    stationCapabilities.AutoPowerSaveMode = FALSE;
    /* FALSE: the host keeps the BSS list, because this driver forwards every
     * escan result straight through and caches nothing. */
    stationCapabilities.BSSListCachemanagement = FALSE;
    stationCapabilities.ConnectBSSSelectionOverride = FALSE;
    stationCapabilities.MaxNetworkOffloadListSize = 0;
    stationCapabilities.NumSupportedUnicastAlgorithms =
        RTL_NUMBER_OF(unicastAlgorithms);
    stationCapabilities.UnicastAlgorithmsList = unicastAlgorithms;
    stationCapabilities.NumSupportedMulticastDataAlgorithms =
        RTL_NUMBER_OF(multicastAlgorithms);
    stationCapabilities.MulticastDataAlgorithmsList = multicastAlgorithms;
    /* Advertise the {RSNA_PSK, BIP} multicast-management pair (RE-ENABLED
     * 0.101.0.0). This is the half that puts BIP into WiFiCx's connect
     * criteria cipher list so IsMatchingCipherAlgorithmsForConnect's mandatory
     * group-mgmt-cipher leg is satisfied for a PMF-capable AP. Without it the
     * candidate is rejected before any WDI_TASK_CONNECT is generated. */
    stationCapabilities.NumSupportedMulticastMgmtAlgorithms =
        RTL_NUMBER_OF(multicastMgmtAlgorithms);
    stationCapabilities.MulticastMgmtAlgorithmsList = multicastMgmtAlgorithms;
    stationCapabilities.NumAkmsSupported = RTL_NUMBER_OF(akmSuites);
    stationCapabilities.AkmsList = akmSuites;
    status = WifiDeviceSetStationCapabilities(Context->Device,
                                              &stationCapabilities);
    Context->StartTelemetry.station_caps_status = (int32_t)status;
    if (!NT_SUCCESS(status)) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "WifiDeviceSetStationCapabilities failed 0x%08lx\n", status);
    }

    WDI_LOG(DPFLTR_INFO_LEVEL, "%s",
            "device and station capabilities published; band and PHY "
            "capabilities follow once the firmware is up and can be ASKED "
            "for them (AppleBcmWifiWdiPublishRadioCapabilities)\n");
}

/* ==========================================================================
 * Band and PHY capability publication -- the measured half (0.74.0.0).
 *
 * WHY THIS EXISTS NOW. Through 0.73 this driver deliberately published no
 * band or PHY capabilities, on the sound principle that a fabricated channel
 * table is worse than an absent one -- and its own warning log named the
 * consequence: "if the stack declines to scan, that omission is the first
 * thing to check". 0.71 fixed the transport, the devnode completes bring-up,
 * and Windows surfaces no Wi-Fi interface: the omission is now the leading
 * suspect, and the fix is NOT to invent the tables -- it is to ask the chip.
 * Everything published here is measured by AppleBcmWifiHwQueryRadioCapabilities
 * the way brcmf_setup_wiphybands() measures it; zero measured channels
 * publishes nothing at all.
 * ========================================================================== */

/* IEEE 802.11 Annex E channel-to-center-frequency arithmetic, per band.
 * These are the standard's own defining equations, not a per-chip table:
 * 2.4 GHz ch N = 2407 + 5N MHz (ch 14 = 2484), 5 GHz = 5000 + 5N,
 * 6 GHz = 5950 + 5N (ch 2 = 5935). */
static UINT32
WdiChannelCenterMhz(uint8_t Band, uint8_t Channel)
{
    switch (Band) {
    case APPLE_BCM_WIFI_BAND_2GHZ:
        return Channel == 14u ? 2484u : 2407u + 5u * (UINT32)Channel;
    case APPLE_BCM_WIFI_BAND_5GHZ:
        return 5000u + 5u * (UINT32)Channel;
    case APPLE_BCM_WIFI_BAND_6GHZ:
        return Channel == 2u ? 5935u : 5950u + 5u * (UINT32)Channel;
    default:
        return 0;
    }
}

/* Band index 0/1/2 = 2.4/5/6 GHz in the context's backing arrays. */
static int
WdiBandIndex(uint8_t Band)
{
    switch (Band) {
    case APPLE_BCM_WIFI_BAND_2GHZ:
        return 0;
    case APPLE_BCM_WIFI_BAND_5GHZ:
        return 1;
    case APPLE_BCM_WIFI_BAND_6GHZ:
        return 2;
    default:
        return -1;
    }
}

/* One WIFI_PHY_INFO with the standard legacy rate table for that PHY.
 * Values are in the 0.5 Mb/s units WDI_DATA_RATE_ENTRY carries; the sets
 * are 802.11's own mandatory tables, the same __wl_rates split the
 * reference installs per band (cfg80211.c __wl_rates / __wl_rates_a). */
static VOID
WdiFillPhyInfo(WIFI_PHY_INFO *Phy, WDI_PHY_TYPE PhyType)
{
    /* 1, 2, 5.5, 11 Mb/s. */
    static const UINT16 kRatesB[] = { 2, 4, 11, 22 };
    /* 6, 9, 12, 18, 24, 36, 48, 54 Mb/s. */
    static const UINT16 kRatesOfdm[] = { 12, 18, 24, 36, 48, 72, 96, 108 };
    const UINT16 *rates = NULL;
    SIZE_T count = 0;
    SIZE_T i;

    RtlZeroMemory(Phy, sizeof(*Phy));
    Phy->PhyType = PhyType;
    switch (PhyType) {
    case WDI_PHY_TYPE_HRDSSS:
        rates = kRatesB;
        count = RTL_NUMBER_OF(kRatesB);
        break;
    case WDI_PHY_TYPE_ERP:
    case WDI_PHY_TYPE_OFDM:
        rates = kRatesOfdm;
        count = RTL_NUMBER_OF(kRatesOfdm);
        break;
    default:
        /*
         * HT/VHT/HE (0.80.0.0). The flag came true: an EMPTY per-PHY rate list
         * is what wedged WlanSvc enumeration. WiFiCx builds the mandatory
         * native-802.11 dot11 adapter attributes from each WIFI_PHY_INFO's rate
         * list, and NDIS rejects the adapter at MiniportInitialize when a
         * published PHY has zero rates -- a SILENT failure that consumes the
         * first WDI command (SET_ADAPTER_CONFIGURATION) and then goes quiet, so
         * no interface ever surfaces. Deriving the real per-MCS rates from the
         * chip is still not done; publish the 802.11 OFDM mandatory set, which
         * every HT/VHT/HE radio genuinely tx/rx's. The Microsoft WiFiCx sample
         * does exactly this -- placeholder legacy rates even for HE/EHT -- for
         * the same reason. NOT an invention: 6..54 Mb/s are real supported rates.
         */
        rates = kRatesOfdm;
        count = RTL_NUMBER_OF(kRatesOfdm);
        break;
    }
    Phy->NumberDataRateEntries = count;
    for (i = 0; i < count && i < WDI_MAX_DATA_RATE_ENTRIES; i++) {
        Phy->DataRateList[i].DataRateFlag =
            (UINT8)(WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE);
        Phy->DataRateList[i].DataRateValue = rates[i];
    }
}

static VOID
WdiAccumulateChanspecs(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                       const struct apple_bcm_wifi_radio_caps *Caps,
                       ULONG ChannelCounts[3], ULONG WidthCounts[3])
{
    uint32_t i;

    if (Caps == NULL)
        return;
    for (i = 0; i < Caps->ChanspecCount; i++) {
        const struct apple_bcm_wifi_chanspec *entry = &Caps->Chanspecs[i];
        int bandIndex = WdiBandIndex(entry->band);
        ULONG j;

        if (bandIndex < 0)
            continue;
        if (entry->width_mhz != 0) {
            for (j = 0; j < WidthCounts[bandIndex]; j++) {
                if (Context->BandChannelWidths[bandIndex][j] ==
                    entry->width_mhz)
                    break;
            }
            if (j == WidthCounts[bandIndex] &&
                WidthCounts[bandIndex] <
                    RTL_NUMBER_OF(Context->BandChannelWidths[0]))
                Context->BandChannelWidths[bandIndex][WidthCounts[bandIndex]++] =
                    entry->width_mhz;
        }
        if (entry->width_mhz != 20u)
            continue;
        for (j = 0; j < ChannelCounts[bandIndex]; j++) {
            if (Context->BandChannels[bandIndex][j].ChannelNumber ==
                entry->channel)
                break;
        }
        if (j < ChannelCounts[bandIndex] ||
            ChannelCounts[bandIndex] >=
                RTL_NUMBER_OF(Context->BandChannels[0]))
            continue;
        Context->BandChannels[bandIndex][ChannelCounts[bandIndex]]
            .ChannelNumber = entry->channel;
        Context->BandChannels[bandIndex][ChannelCounts[bandIndex]]
            .ChannelCenterFrequency =
            WdiChannelCenterMhz(entry->band, entry->channel);
        ChannelCounts[bandIndex]++;
    }
}

VOID
AppleBcmWifiWdiPublishRadioCapabilities(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    AppleBcmWifiWdiPublishRadioCapabilitiesWithBaseline(Context, NULL);
}

VOID
AppleBcmWifiWdiPublishRadioCapabilitiesWithBaseline(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
    const struct apple_bcm_wifi_radio_caps *BaselineCaps)
{
    static const WDI_BAND_ID kBandIds[3] = { WDI_BAND_ID_2400,
                                             WDI_BAND_ID_5000,
                                             WDI_BAND_ID_6000 };
    struct apple_bcm_wifi_radio_caps *caps;
    ULONG channelCounts[3] = { 0, 0, 0 };
    ULONG widthCounts[3] = { 0, 0, 0 };
    ULONG phyTypeCounts[3] = { 0, 0, 0 };
    WIFI_BAND_CAPABILITIES bandCapabilities;
    WIFI_PHY_CAPABILITIES phyCapabilities;
    ULONG bandCount = 0;
    ULONG phyCount = 0;
    BOOLEAN haveHt;
    BOOLEAN haveVht;
    BOOLEAN haveHe;
    int bandIndex;
    NTSTATUS status;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

    /* Sentinels: "never called / never published" must be distinguishable
     * from a published zero-status record. */
    Context->StartTelemetry.band_caps_status =
        (int32_t)STATUS_DEVICE_NOT_READY;
    Context->StartTelemetry.phy_caps_status = (int32_t)STATUS_DEVICE_NOT_READY;

    caps = (struct apple_bcm_wifi_radio_caps *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*caps), APPLE_BCM_WIFI_POOL_TAG);
    if (caps == NULL) {
        WDI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                "no pool for the radio-capability query; band/PHY "
                "capabilities are NOT published\n");
        return;
    }

    status = AppleBcmWifiHwQueryRadioCapabilities(Context, caps);
    if (!NT_SUCCESS(status) || caps->ChanspecCount == 0) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "radio-capability query yielded no usable channel list "
                "(0x%08lx, %lu decoded); band/PHY capabilities are NOT "
                "published -- fail-closed, nothing invented. WlanSvc may "
                "decline to surface the interface over this\n",
                status, caps->ChanspecCount);
        ExFreePoolWithTag(caps, APPLE_BCM_WIFI_POOL_TAG);
        return;
    }

    haveHt = (BOOLEAN)((caps->ProbeState & APPLE_BCM_WIFI_PHY_PROBE_NMODE_ON)
                       != 0);
    haveVht =
        (BOOLEAN)((caps->ProbeState & APPLE_BCM_WIFI_PHY_PROBE_VHTMODE_ON)
                  != 0);
    haveHe = (BOOLEAN)((caps->ProbeState & APPLE_BCM_WIFI_PHY_PROBE_HE_ON)
                       != 0);

    RtlZeroMemory(Context->BandChannels, sizeof(Context->BandChannels));
    RtlZeroMemory(Context->BandChannelWidths,
                  sizeof(Context->BandChannelWidths));
    RtlZeroMemory(Context->BandPhyTypes, sizeof(Context->BandPhyTypes));
    RtlZeroMemory(Context->BandInfo, sizeof(Context->BandInfo));
    RtlZeroMemory(Context->PhyInfo, sizeof(Context->PhyInfo));

    /*
     * Walk the measured chanspec list once: 20 MHz entries name the valid
     * control channels (the mapping entries WiFiCx wants); every decoded
     * width joins that band's channel-width list. When not pinned to a single
     * country, also merge the chip-measured world/XZ baseline chanspecs so
     * WiFiCx's static channel-to-frequency table can accept international BSSs
     * (e.g. EU ch 12-13) if 802.11d updates the firmware country later; the
     * firmware's active CLM domain still strictly enforces over-the-air rules.
     */
    WdiAccumulateChanspecs(Context, caps, channelCounts, widthCounts);
    if (BaselineCaps != NULL) {
        WdiAccumulateChanspecs(Context, BaselineCaps, channelCounts,
                               widthCounts);
    }

    Context->StartTelemetry.chanspec_2g = channelCounts[0];
    Context->StartTelemetry.chanspec_5g = channelCounts[1];
    Context->StartTelemetry.chanspec_6g = channelCounts[2];

    /* Per-band PHY types, from what the firmware itself claimed. The legacy
     * types are definitional (2.4 GHz radios do 11b/11g; 5 GHz radios do
     * 11a); HT/VHT/HE appear only when their probes answered non-zero. A
     * 6 GHz band without a confirmed HE probe is DROPPED outright -- 6 GHz
     * operation below 11ax does not exist, so publishing the band without
     * the PHY would be a claim about neither. */
    for (bandIndex = 0; bandIndex < 3; bandIndex++) {
        WDI_PHY_TYPE *types = Context->BandPhyTypes[bandIndex];
        ULONG n = 0;

        if (channelCounts[bandIndex] == 0)
            continue;
        if (bandIndex == 0) {
            types[n++] = WDI_PHY_TYPE_HRDSSS;
            types[n++] = WDI_PHY_TYPE_ERP;
        } else {
            types[n++] = WDI_PHY_TYPE_OFDM;
        }
        if (bandIndex != 2 && haveHt)
            types[n++] = WDI_PHY_TYPE_HT;
        if (bandIndex == 1 && haveVht)
            types[n++] = WDI_PHY_TYPE_VHT;
        if (haveHe)
            types[n++] = WDI_PHY_TYPE_HE;
        if (bandIndex == 2) {
            if (!haveHe) {
                WDI_LOG(DPFLTR_WARNING_LEVEL,
                        "firmware reports %lu 6 GHz channels but the he "
                        "probe did not confirm 11ax; dropping the 6 GHz "
                        "band rather than publishing it without a PHY\n",
                        channelCounts[2]);
                channelCounts[2] = 0;
                continue;
            }
            /* 6 GHz is HE-only: the legacy OFDM entry added above does not
             * apply there. */
            types[0] = WDI_PHY_TYPE_HE;
            n = 1;
        }
        phyTypeCounts[bandIndex] = n;
    }

    for (bandIndex = 0; bandIndex < 3; bandIndex++) {
        WIFI_BAND_INFO *info;

        if (channelCounts[bandIndex] == 0)
            continue;
        info = &Context->BandInfo[bandCount];
        info->BandID = kBandIds[bandIndex];
        info->BandState = TRUE;
        info->NumValidPhyTypes = phyTypeCounts[bandIndex];
        info->ValidPhyTypeList = Context->BandPhyTypes[bandIndex];
        info->NumValidChannelTypes = channelCounts[bandIndex];
        info->ValidChannelTypes = Context->BandChannels[bandIndex];
        info->NumChannelWidths = widthCounts[bandIndex];
        info->ChannelWidthList = Context->BandChannelWidths[bandIndex];
        bandCount++;
    }

    /* The PHY list is the union of every band's published types, one
     * WIFI_PHY_INFO each. */
    {
        WDI_PHY_TYPE published[8];
        ULONG publishedCount = 0;
        ULONG b, t, k;

        for (b = 0; b < 3; b++) {
            if (channelCounts[b] == 0)
                continue;
            for (t = 0; t < phyTypeCounts[b]; t++) {
                for (k = 0; k < publishedCount; k++) {
                    if (published[k] == Context->BandPhyTypes[b][t])
                        break;
                }
                if (k == publishedCount &&
                    publishedCount < RTL_NUMBER_OF(published))
                    published[publishedCount++] = Context->BandPhyTypes[b][t];
            }
        }
        for (k = 0; k < publishedCount &&
                    phyCount < RTL_NUMBER_OF(Context->PhyInfo);
             k++) {
            WdiFillPhyInfo(&Context->PhyInfo[phyCount], published[k]);
            phyCount++;
        }
    }

    if (bandCount == 0 || phyCount == 0) {
        WDI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                "no publishable band survived the honesty filters; band/PHY "
                "capabilities are NOT published\n");
        ExFreePoolWithTag(caps, APPLE_BCM_WIFI_POOL_TAG);
        return;
    }

    WIFI_BAND_CAPABILITIES_INIT(&bandCapabilities);
    bandCapabilities.NumBands = bandCount;
    bandCapabilities.BandInfoList = Context->BandInfo;
    status = WifiDeviceSetBandCapabilities(Context->Device, &bandCapabilities);
    Context->StartTelemetry.band_caps_status = (int32_t)status;
    Context->StartTelemetry.bands_published =
        NT_SUCCESS(status) ? bandCount : 0;
    if (!NT_SUCCESS(status)) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "WifiDeviceSetBandCapabilities failed 0x%08lx\n", status);
    }

    WIFI_PHY_CAPABILITIES_INIT(&phyCapabilities);
    phyCapabilities.NumPhyTypes = phyCount;
    phyCapabilities.PhyInfoList = Context->PhyInfo;
    status = WifiDeviceSetPhyCapabilities(Context->Device, &phyCapabilities);
    Context->StartTelemetry.phy_caps_status = (int32_t)status;
    Context->StartTelemetry.phys_published = NT_SUCCESS(status) ? phyCount : 0;
    if (!NT_SUCCESS(status)) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "WifiDeviceSetPhyCapabilities failed 0x%08lx\n", status);
    }

    WDI_LOG(DPFLTR_INFO_LEVEL,
            "band/PHY capabilities published from the chip: %lu band(s) "
            "(2.4 GHz %lu ch, 5 GHz %lu ch, 6 GHz %lu ch), %lu PHY type(s); "
            "HT/VHT/HE rate tables deliberately empty (not yet derived from "
            "the chip)\n",
            bandCount, channelCounts[0], channelCounts[1], channelCounts[2],
            phyCount);

    ExFreePoolWithTag(caps, APPLE_BCM_WIFI_POOL_TAG);
}

NTSTATUS
AppleBcmWifiWdiInitialize(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;

    RtlZeroMemory(wdi, sizeof(*wdi));
    KeInitializeSpinLock(&Context->WdiLock);

    /*
     * The peer version drives every versioned container choice the TLV library
     * makes. It is read from the framework rather than assumed, because a
     * mismatch does not fail loudly -- it silently encodes the wrong container
     * shape, which is exactly the class of bug this whole file is built to
     * avoid.
     */
    wdi->PeerVersion = (uint32_t)WifiDeviceGetOsWdiVersion(Context->Device);
    wdi->Initialized = 1;

    Context->StartTelemetry.assoc_req_frame_mode =
        APPLE_BCM_WIFI_ASSOC_FRAME_MODE_PRODUCTION;
    Context->StartTelemetry.media_transition_mode =
        APPLE_BCM_WIFI_MEDIA_MODE_PRODUCTION;
    Context->StartTelemetry.tx_peer_mode =
        APPLE_BCM_WIFI_TX_PEER_MODE_PRODUCTION;
    Context->StartTelemetry.native_wifi_frame_mode =
        APPLE_BCM_WIFI_NATIVE_FRAME_MODE_PRODUCTION;
    /* Retired MLME telemetry remains zero for ABI compatibility. */

    WDI_LOG(DPFLTR_INFO_LEVEL,
            "WDI surface ready: peer version %lu.%lu.%lu (driver built against "
            "WDI_VERSION_LATEST %u.%u.%u, wlan/2.0 TLV library)\n",
            (ULONG)((wdi->PeerVersion >> 16) & 0xffu),
            (ULONG)((wdi->PeerVersion >> 8) & 0xffu),
            (ULONG)(wdi->PeerVersion & 0xffu),
            (UINT)((WDI_VERSION_LATEST >> 16) & 0xffu),
            (UINT)((WDI_VERSION_LATEST >> 8) & 0xffu),
            (UINT)(WDI_VERSION_LATEST & 0xffu));

    if (wdi->PeerVersion < WDI_VERSION_MIN_SUPPORTED) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "peer WDI version 0x%08lx is below WDI_VERSION_MIN_SUPPORTED "
                "0x%08lx; the TLV library will reject every message\n",
                (ULONG)wdi->PeerVersion, (ULONG)WDI_VERSION_MIN_SUPPORTED);
        return STATUS_REVISION_MISMATCH;
    }

    WdiPublishCapabilities(Context);
    return STATUS_SUCCESS;
}

VOID
AppleBcmWifiWdiDispatch(WDFDEVICE Device, WIFIREQUEST Request)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context = AppleBcmWifiGetContext(Device);
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &context->Wdi;
    UINT16 messageId = WifiRequestGetMessageId(Request);
    UINT inputLength = 0;
    UINT outputLength = 0;
    PVOID buffer;
    const WDI_MESSAGE_HEADER *header;
    UINT16 portId;
    UINT32 transactionId;
    const char *name;

    buffer = WifiRequestGetInOutBuffer(Request, &inputLength, &outputLength);
    name = AppleBcmWifiWdiMessageName(messageId);
    wdi->CommandsSeen++;

    /*
     * WDI trace (v52): record the command sequence WiFiCx drives so a stalled
     * post-adapter bring-up names the offending command. In-memory only here --
     * this can run at DISPATCH_LEVEL -- the passive poll timer persists it when
     * WdiTraceDirty is set. IndicationsSent/CommandsRefused are the running
     * totals; the ledger keeps the first message ids in order.
     */
    if (wdi->CommandsSeen <= RTL_NUMBER_OF(context->StartTelemetry.wdi_ledger))
        context->StartTelemetry.wdi_ledger[wdi->CommandsSeen - 1] = messageId;
    context->StartTelemetry.wdi_commands_seen = wdi->CommandsSeen;
    context->StartTelemetry.wdi_indications_sent = wdi->IndicationsSent;
    (VOID)InterlockedExchange(&context->WdiTraceDirty, 1);

    WDI_LOG(DPFLTR_INFO_LEVEL,
            "command %s (id=%u) in=%u out=%u firmware-ready=%d\n",
            name != NULL ? name : "unrecognized", messageId, inputLength,
            outputLength, context->FirmwareReady);

    /*
     * Every WDI command buffer begins with a 16-byte WDI_MESSAGE_HEADER; the
     * TLV blob follows it. Without at least that much there is nothing to
     * reply into and no transaction id to quote back.
     */
    if (buffer == NULL || inputLength < sizeof(WDI_MESSAGE_HEADER)) {
        WdiRecordRefusal(context, messageId,
                         APPLE_BCM_WIFI_WDI_INPUT_TOO_SHORT);
        WifiRequestSetBytesNeeded(Request, (UINT)sizeof(WDI_MESSAGE_HEADER));
        WifiRequestComplete(Request, STATUS_BUFFER_OVERFLOW, 0);
        return;
    }

    header = (const WDI_MESSAGE_HEADER *)buffer;
    portId = header->PortId;
    transactionId = header->TransactionId;

    if (!wdi->Initialized) {
        WdiRefuse(context, Request, messageId, buffer, outputLength, portId,
                  transactionId, APPLE_BCM_WIFI_WDI_FIRMWARE_NOT_READY,
                  STATUS_DEVICE_NOT_READY);
        return;
    }

    /*
     * Commands that reach the chip need firmware. Ones that do not (radio
     * state, adapter configuration) are answered regardless, because refusing
     * them can stall initialization before firmware ever gets a chance to run.
     */
    switch (messageId) {
    case WDI_TASK_SCAN:
    case WDI_TASK_CONNECT:
    case WDI_TASK_DISCONNECT:
    case WDI_TASK_DOT11_RESET:
    case WDI_ABORT_TASK:
    case WDI_SET_ADD_CIPHER_KEYS:
    case WDI_SET_DELETE_CIPHER_KEYS:
        if (!context->FirmwareReady) {
            WdiRefuse(context, Request, messageId, buffer, outputLength, portId,
                      transactionId, APPLE_BCM_WIFI_WDI_FIRMWARE_NOT_READY,
                      STATUS_DEVICE_NOT_READY);
            return;
        }
        break;
    default:
        break;
    }

    switch (messageId) {
    case WDI_TASK_SCAN:
        WdiHandleScan(context, Request, buffer, inputLength, outputLength,
                      portId, transactionId);
        return;

    case WDI_TASK_CONNECT:
        WdiHandleConnect(context, Request, buffer, inputLength, outputLength,
                         portId, transactionId);
        return;

    case WDI_SET_ADD_CIPHER_KEYS:
        WdiHandleAddCipherKeys(context, Request, buffer, inputLength,
                               outputLength, portId, transactionId);
        return;

    case WDI_SET_DELETE_CIPHER_KEYS:
        WdiHandleDeleteCipherKeys(context, Request, buffer, inputLength,
                                  outputLength, portId, transactionId);
        return;

    case WDI_SET_DEFAULT_KEY_ID:
        WdiHandleDefaultKeyId(context, Request, buffer, inputLength,
                              outputLength, portId, transactionId);
        return;

    case WDI_TASK_DISCONNECT:
        WdiHandleDisconnect(context, Request, buffer, inputLength,
                            outputLength, portId, transactionId);
        return;

    case WDI_TASK_DOT11_RESET:
        WdiHandleDot11Reset(context, Request, buffer, inputLength, outputLength,
                            portId, transactionId);
        return;

    case WDI_ABORT_TASK:
        WdiHandleAbortTask(context, Request, buffer, inputLength,
                           outputLength, portId, transactionId);
        return;

    case WDI_TASK_SET_RADIO_STATE:
        WdiHandleSetRadioState(context, Request, buffer, inputLength,
                               outputLength, portId, transactionId);
        return;

    case WDI_SET_ADAPTER_CONFIGURATION:
        /*
         * Adapter-scope property, normally sent before any port exists. Advisory
         * except for its optional configured MAC, which is cached (and applied
         * per precedence) -- see WdiHandleSetAdapterConfiguration. The OID is
         * still accepted with a success header so initialization proceeds.
         */
        WdiHandleSetAdapterConfiguration(context, Request, buffer, inputLength,
                                         outputLength, portId, transactionId);
        return;

    case WDI_GET_STATISTICS:
        /*
         * OID_DOT11_STATISTICS, a MANDATORY ExtSTA OID NWiFi queries
         * repeatedly (0.110.0.0) -- refused here since forever, which is why
         * every OS statistics surface showed zeros. See
         * WdiHandleGetStatistics.
         */
        WdiHandleGetStatistics(context, Request, buffer, outputLength, portId,
                               transactionId);
        return;

    case WDI_SET_PRIVACY_EXEMPTION_LIST:
        /*
         * The connect preamble's EAPOL exemption (0.107.0.0): the OS exempts
         * ethertype 0x888E from privacy so unencrypted pre-authorization
         * EAPOL may pass while the port is unauthorized. This driver already
         * delivers every received frame up unmodified and encrypts nothing in
         * host software, so the exemption is inherently honoured; what
         * matters is not refusing the OID in the middle of the connect flow.
         * Accept it with a success header, exactly like
         * SET_ADAPTER_CONFIGURATION below.
         */
        context->StartTelemetry.privacy_exemption_seen++;
        WdiCompleteHeaderOnly(context, Request, buffer, outputLength, portId,
                              transactionId, NDIS_STATUS_SUCCESS);
        return;

    case WDI_SET_LOCATION_PRIVACY:
        /*
         * Location-privacy state (0.83.0.0). WlanSvc sends this during init and
         * before scanning; there is nothing to program in this firmware, so
         * accept it with a success header. Refusing it (the old default) was
         * benign -- WiFiCx tolerated it -- but a clean acknowledgement keeps the
         * init/scan path free of avoidable refusals.
         */
        WdiCompleteHeaderOnly(context, Request, buffer, outputLength, portId,
                              transactionId, NDIS_STATUS_SUCCESS);
        return;

    case WDI_SET_RECEIVE_PACKET_FILTER:
        /*
         * The port's data-plane receive filter (0.112.0.0). WiFiCx sends this
         * per virtualized port to say which data packets the port should
         * indicate up. Refusing it (the old default) is a prime suspect for
         * the post-association RX being dropped/not-forwarded: a port whose
         * receive filter was never accepted may keep its data path shut. This
         * driver indicates every received frame unmodified and does no
         * hardware-side filtering, so the filter is inherently satisfied;
         * accept it with a success header rather than leaving it refused.
         */
        WdiCompleteHeaderOnly(context, Request, buffer, outputLength, portId,
                              transactionId, NDIS_STATUS_SUCCESS);
        return;

    case WDI_SET_CONNECTION_QUALITY:
        /*
         * Connection-quality / roaming-threshold hints for the associated
         * port (0.112.0.0). Advisory for this firmware -- there is nothing to
         * program -- but WiFiCx sends it in the post-association window and a
         * refusal there is exactly the kind of denied port command that can
         * stall the connected-port transition. Accept it.
         */
        WdiCompleteHeaderOnly(context, Request, buffer, outputLength, portId,
                              transactionId, NDIS_STATUS_SUCCESS);
        return;

    case WDI_TASK_OPEN:
        /*
         * WiFiCx does not send this -- firmware loading is driven by the WDF
         * power/PnP callbacks instead. Kept only so that a stack which does
         * send it gets a coherent answer rather than a refusal.
         */
        WdiCompleteHeaderOnly(context, Request, buffer, outputLength, portId,
                              transactionId,
                              context->FirmwareReady ? NDIS_STATUS_SUCCESS
                                                     : NDIS_STATUS_FAILURE);
        return;

    case WDI_TASK_CLOSE:
        WdiCompleteHeaderOnly(context, Request, buffer, outputLength, portId,
                              transactionId, NDIS_STATUS_SUCCESS);
        return;

    default:
        /*
         * Unimplemented, and said so by name. Everything the stack asks for
         * that lands here is a concrete, attributable gap -- which is the
         * whole point, because a blanket STATUS_NOT_SUPPORTED is what hid the
         * absence of this command surface in the first place.
         */
        WdiRefuse(context, Request, messageId, buffer, outputLength, portId,
                  transactionId, APPLE_BCM_WIFI_WDI_UNIMPLEMENTED_MESSAGE,
                  STATUS_NOT_SUPPORTED);
        return;
    }
}
