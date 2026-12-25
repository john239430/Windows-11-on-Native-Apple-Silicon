/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "../AppleSmc/AppleSmcCore.h"
#include "../AppleSmc/AppleSmcSessionCore.h"

/*
 * KMDF binding for the SMC ASC mailbox + SRAM windows used by
 * AppleSmcGpio.sys (ACPI\NTAS0052).
 *
 * Resource contract:
 *
 *   Legacy 2-window boards (J414s / J813 / J516c, ASCWrap v4):
 *     memory[0]  ASC CPU block with mailbox at +0x8000 (length >= 0xC000)
 *     memory[1]  coprocessor SRAM (length >= NTASI_SMC_SHMEM_SIZE)
 *     at most one interrupt (polled transport; never connected)
 *
 *   T8152 / M6 3-window boards (J804 / J873, ASCWrap v8):
 *     memory[0]  ASC CPU block:    0x30C600000, length 0x74000
 *     memory[1]  coprocessor SRAM: 0x30DE00000, length 0x120000
 *     memory[2]  mailbox page:     0x30C710000, length 0x4000 (+0x80 aperture)
 *     at most one interrupt (polled transport; never connected)
 *
 * Any unexpected resource count, mismatched companion descriptor, or
 * unrecognized 3-window tuple fails closed on device start.
 */

#define APPLE_SMC_MAILBOX_OFFSET 0x8000u
#define APPLE_SMC_POSTOFFICE_OFFSET 0x80u
#define APPLE_SMC_ASC_WINDOW_MIN (APPLE_SMC_MAILBOX_OFFSET + 0x4000u)
#define APPLE_SMC_SRAM_WINDOW_MIN NTASI_SMC_SHMEM_SIZE

#define APPLE_SMC_T8152_ASC_BASE UINT64_C(0x30C600000)
#define APPLE_SMC_T8152_ASC_LENGTH 0x74000u
#define APPLE_SMC_T8152_SRAM_BASE UINT64_C(0x30DE00000)
#define APPLE_SMC_T8152_SRAM_LENGTH 0x120000u
#define APPLE_SMC_T8152_MBOX_BASE UINT64_C(0x30C710000)
#define APPLE_SMC_T8152_MBOX_LENGTH 0x4000u

/*
 * Poll budgets. Every wait in the session core is bounded by these; the
 * ASC send path (and v8 empty receive polls) stall 1us per poll, so the send
 * bound is ~100 ms and a command/boot wait is capped at ~500k polls.
 */
#define APPLE_SMC_ASC_POLL_LIMIT 100000u
#define APPLE_SMC_SESSION_POLL_LIMIT 500000u

typedef struct _APPLE_SMC_HW_MMIO {
    PUCHAR Base;
    ULONG Length;
    ULONGLONG Physical;
} APPLE_SMC_HW_MMIO, *PAPPLE_SMC_HW_MMIO;

typedef struct _APPLE_SMC_HW {
    APPLE_SMC_HW_MMIO Asc;     /* ASC block (and +0x8000 mailbox on v4) */
    APPLE_SMC_HW_MMIO Sram;    /* shared-memory aperture */
    APPLE_SMC_HW_MMIO Mailbox; /* T8152 ASCWrap-v8 post-office mailbox page */
    PUCHAR MailboxBase;        /* effective mailbox register base */
    BOOLEAN Postoffice;        /* TRUE on T8152 3-window ASCWrap-v8 */
    ULONG InterruptResourceCount;
    BOOLEAN Mapped;
    BOOLEAN SessionUp;
    struct ntasi_asc_transport Transport;
    struct ntasi_smc_session Session;
} APPLE_SMC_HW, *PAPPLE_SMC_HW;

/* Map and validate the _CRS windows. Fails closed on any surprise. */
NTSTATUS
AppleSmcHwPrepare(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ WDFCMRESLIST ResourcesTranslated
    );

VOID
AppleSmcHwRelease(
    _Inout_ PAPPLE_SMC_HW Hw
    );

/*
 * Boot the SMC session (RTKit handshake + SMC_INITIALIZE + shared-memory
 * capture). PASSIVE_LEVEL only; bounded. Idempotent for an already-up
 * session.
 */
NTSTATUS
AppleSmcHwStart(
    _Inout_ PAPPLE_SMC_HW Hw
    );

/*
 * Detach without stopping the coprocessor: the SMC is the system PMU and
 * must keep running after the driver goes away. This only marks the
 * session down; no sleep or CPU-stop message is ever sent.
 */
VOID
AppleSmcHwStop(
    _Inout_ PAPPLE_SMC_HW Hw
    );

BOOLEAN
AppleSmcHwIsUp(
    _In_ PAPPLE_SMC_HW Hw
    );

NTSTATUS
AppleSmcHwWriteU32(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ uint32_t Value
    );

NTSTATUS
AppleSmcHwWriteU64(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ uint64_t Value
    );

NTSTATUS
AppleSmcHwRwU32(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ uint32_t WriteValue,
    _Out_ uint32_t *ReadValue
    );

/* WRITE_KEY at the key's own width (1..4 bytes; fan mode ui8 / target flt). */
NTSTATUS
AppleSmcHwWriteSmall(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_reads_bytes_(Size) const UCHAR *Data,
    _In_ UCHAR Size
    );

NTSTATUS
AppleSmcHwRead(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ UCHAR Size,
    _Out_writes_bytes_(Size) PUCHAR Out
    );

NTSTATUS
AppleSmcHwGetKeyByIndex(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Index,
    _Out_ uint32_t *KeyOut
    );

NTSTATUS
AppleSmcHwGetKeyInfo(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _Out_ struct ntasi_smc_key_info *Info
    );

/* Session-core result -> NTSTATUS. */
NTSTATUS
AppleSmcHwStatusFromSession(
    _In_ int SessionResult
    );
