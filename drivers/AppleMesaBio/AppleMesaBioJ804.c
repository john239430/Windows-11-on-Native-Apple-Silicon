/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioJ804.c — KMDF J804 (T8152 / Apple M6) Touch ID backend.
 *
 * Implements:
 *   - 5-window ACPI resource mapping (MmMapIoSpaceEx, non-executable)
 *   - Paired 64-bit SEP post-office mailbox transport & inline xARM service
 *   - J8XART HVC client with xart_guard-protected writes by default and a
 *     strictly read-only mode (registry DWORD XartReadOnly != 0)
 *   - Apple SPI2 (spi-1,spimc) polled controller with 20 ns HW CS & mode 2
 *   - Mesa V3 (0x3356) power-cycle, nonce-session authentication, patch load,
 *     encrypted parameter exchange, and runtime calibration/MSRK loading
 *   - WBDI verification, identification, enrollment, presence, and template ops
 */

#include "AppleMesaBioJ804.h"

#include <acpiioct.h>
#include <ntstrsafe.h>
#include <ntdddisk.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Hardware register constants                                         */
/* ------------------------------------------------------------------ */

/* Apple SPI2 (spi-1,spimc) registers */
#define APPLE_SPI_CTRL                  0x000U
#define APPLE_SPI_CTRL_RUN              (1U << 0)
#define APPLE_SPI_CTRL_TX_RESET         (1U << 2)
#define APPLE_SPI_CTRL_RX_RESET         (1U << 3)

#define APPLE_SPI_CFG                   0x004U
#define APPLE_SPI_CFG_CPHA              (1U << 1)
#define APPLE_SPI_CFG_CPOL              (1U << 2)
#define APPLE_SPI_CFG_MODE_POLLED       (0U << 5)
#define APPLE_SPI_CFG_WORD_8B           (0U << 15)
#define APPLE_SPI_CFG_THRESH_8B         (0U << 17)

#define APPLE_SPI_PIN                   0x00CU
#define APPLE_SPI_PIN_CS                (1U << 1)

#define APPLE_SPI_TXDATA                0x010U
#define APPLE_SPI_RXDATA                0x020U
#define APPLE_SPI_CLKDIV                0x030U
#define APPLE_SPI_RXCNT                 0x034U
#define APPLE_SPI_TXCNT                 0x04CU

#define APPLE_SPI_FIFOSTAT              0x10CU
#define APPLE_SPI_FIFOSTAT_TX_SHIFT     8U
#define APPLE_SPI_FIFOSTAT_RX_SHIFT     24U
#define APPLE_SPI_FIFOSTAT_LVL_MASK     0xFFU
#define APPLE_SPI_FIFO_DEPTH            16U

#define APPLE_SPI_IE_XFER               0x130U
#define APPLE_SPI_IF_XFER               0x134U
#define APPLE_SPI_XFER_RXCOMPLETE       (1U << 0)
#define APPLE_SPI_XFER_TXCOMPLETE       (1U << 1)
#define APPLE_SPI_IE_FIFO               0x138U
#define APPLE_SPI_IF_FIFO               0x13CU

#define APPLE_SPI_SHIFTCFG              0x150U
#define APPLE_SPI_SHIFTCFG_BITS_SHIFT   16U
#define APPLE_SPI_SHIFTCFG_BITS_MASK    (0x3FU << 16)
#define APPLE_SPI_SHIFTCFG_OVERRIDE_CS  (1U << 24)

#define APPLE_SPI_PINCFG                0x154U
#define APPLE_SPI_PINCFG_KEEP_CS        (1U << 1)
#define APPLE_SPI_PINCFG_CS_IDLE_VAL    (1U << 9)

#define APPLE_SPI_DELAY_PRE             0x160U
#define APPLE_SPI_DELAY_POST            0x168U
#define APPLE_SPI_DELAY_POST_CYCLES     0x194U
#define APPLE_SPI_DELAY_PRE_FLAGS       ((1U << 11) | (1U << 5) | (1U << 1) | (1U << 0))
#define APPLE_SPI_DELAY_POST_FLAGS      ((1U << 10) | (1U << 5) | (1U << 1) | (1U << 0))

/* Apple GPIO register layout (32-bit RMW) */
#define APPLE_GPIO_DATA_BIT             (1U << 0)
#define APPLE_GPIO_MODE_SHIFT           1U
#define APPLE_GPIO_MODE_MASK            (0x7U << 1)
#define APPLE_GPIO_MODE_OUT             (1U << 1)
#define APPLE_GPIO_PERIPH_MASK          (0x3U << 5)

/* Apple PMGR PS register layout */
#define APPLE_PMGR_PS_TARGET_MASK       0x0000000FU
#define APPLE_PMGR_PS_ACTUAL_SHIFT      4U
#define APPLE_PMGR_PS_ACTUAL_MASK       0x0000000FU
#define APPLE_PMGR_PS_CLEAR_MASK        0x0F00030FU
#define APPLE_PMGR_PS_ACTIVE            0x0000000FU

/* Timing & sizing constants */
#define MESA_J804_TRANSFER_BUF_SIZE     0x4B000U
#define MESA_J804_POLL_TICK_MS          50U
#define MESA_J804_CAPTURE_TIMEOUT_MS    30000U
#define MESA_J804_MBOX_TIMEOUT_MS       2000U
#define MESA_J804_SBIO_TIMEOUT_MS       5000U
#define MESA_J804_REBRINGUP_MS          20000U
#define MESA_J804_IDLE_REFRESH_MS       45000U
#define MESA_J804_LIFT_WAIT_MS          30000U
#define MESA_J804_SENSOR_OFF_MS         10U
#define MESA_J804_SENSOR_ON_MS          7U
#define MESA_J804_FW_MAX_BYTES          (2U * 1024U * 1024U)

/*
 * Per-Mac calibration files, loaded at runtime (never embedded):
 * aurora-firmware\apple\<kind>-<board>.bin. Prefer ACPI _DSD "ntasp,board"
 * (preserves full 5-char target names like "j516c", "j514s", "j616c") before
 * falling back to the 4-char EL2 handoff board_tag (0 = j804).
 */
#define MESA_J804_FW_DIR            L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\"
#define MESA_J804_ACPI_DSD_BUF_SIZE 1024U
#define MESA_J804_ACPI_TIMEOUT_SEC  5

static VOID MesaJ804BoardName(const mesa_j804_handoff_t *H, WCHAR Out[5])
{
    uint32_t tag = (H != NULL) ? H->board_tag : 0U;
    char ascii[5];
    ULONG i;

    mesa_j804_format_board_tag(tag, ascii);
    for (i = 0U; i < 5U; i++)
        Out[i] = (WCHAR)(unsigned char)ascii[i];
}

static NTSTATUS MesaJ804FwPathForBoard(PCWSTR Kind, PCWSTR Board,
                                       WCHAR *Out, size_t Cch)
{
    return RtlStringCchPrintfW(Out, Cch, MESA_J804_FW_DIR L"%ws-%ws.bin", Kind, Board);
}

static VOID MesaJ804QueryAcpiBoardName(_Inout_ PMESA_J804_BACKEND B)
{
    ACPI_EVAL_INPUT_BUFFER input;
    WDF_MEMORY_DESCRIPTOR inputDesc;
    WDF_MEMORY_DESCRIPTOR outputDesc;
    WDF_REQUEST_SEND_OPTIONS options;
    PUCHAR replyBuf = NULL;
    ULONG_PTR returned = 0;
    const ACPI_EVAL_OUTPUT_BUFFER *output;
    size_t argBytes;
    char boardAscii[MESA_J804_BOARD_NAME_MAX + 1U];
    NTSTATUS st;
    ULONG i;

    if (B == NULL)
        return;
    B->AcpiBoardName[0] = L'\0';
    if (B->Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;

    replyBuf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                       MESA_J804_ACPI_DSD_BUF_SIZE,
                                       MESA_J804_POOL_TAG);
    if (replyBuf == NULL)
        return;

    RtlZeroMemory(&input, sizeof(input));
    input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(input.MethodName, "_DSD", sizeof(input.MethodName));

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inputDesc, &input, (ULONG)sizeof(input));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outputDesc, replyBuf, MESA_J804_ACPI_DSD_BUF_SIZE);
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options,
                                         WDF_REL_TIMEOUT_IN_SEC(MESA_J804_ACPI_TIMEOUT_SEC));

    st = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(B->Device),
                                           NULL,
                                           IOCTL_ACPI_EVAL_METHOD,
                                           &inputDesc,
                                           &outputDesc,
                                           &options,
                                           &returned);
    if (NT_SUCCESS(st) && returned >= FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument)) {
        output = (const ACPI_EVAL_OUTPUT_BUFFER *)replyBuf;
        if (output->Signature == ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE &&
            output->Length <= returned &&
            output->Length <= MESA_J804_ACPI_DSD_BUF_SIZE &&
            output->Length >= FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument)) {
            argBytes = (size_t)(output->Length - FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument));
            RtlZeroMemory(boardAscii, sizeof(boardAscii));
            if (mesa_j804_parse_dsd_board((const uint8_t *)output->Argument,
                                          argBytes,
                                          output->Count,
                                          boardAscii,
                                          sizeof(boardAscii)) == MESA_BIO_OK) {
                for (i = 0U; i < MESA_J804_BOARD_NAME_MAX && boardAscii[i] != '\0'; i++)
                    B->AcpiBoardName[i] = (WCHAR)(unsigned char)boardAscii[i];
                B->AcpiBoardName[i] = L'\0';
            }
        }
    }

    ExFreePoolWithTag(replyBuf, MESA_J804_POOL_TAG);
}

static NTSTATUS MesaJ804LoadFirmwareFile(_In_ PCWSTR NtPath,
                                         _Out_ PVOID *BufferOut,
                                         _Out_ SIZE_T *SizeOut);

static NTSTATUS MesaJ804LoadBoardFirmware(_In_  PMESA_J804_BACKEND B,
                                          _In_  PCWSTR             Kind,
                                          _Out_ PVOID             *BufferOut,
                                          _Out_ SIZE_T            *SizeOut)
{
    WCHAR path[128];
    WCHAR tagBoard[5];
    NTSTATUS st = STATUS_OBJECT_NAME_NOT_FOUND;

    *BufferOut = NULL;
    *SizeOut   = 0U;

    if (B == NULL)
        return STATUS_INVALID_PARAMETER;

    /* 1. Try ACPI _DSD "ntasp,board" (e.g. mesacal-j516c.bin) first. */
    if (B->AcpiBoardName[0] != L'\0') {
        st = MesaJ804FwPathForBoard(Kind, B->AcpiBoardName, path, RTL_NUMBER_OF(path));
        if (NT_SUCCESS(st)) {
            st = MesaJ804LoadFirmwareFile(path, BufferOut, SizeOut);
            if (NT_SUCCESS(st))
                return st;
        }
    }

    /* 2. Fall back to the 4-char EL2 handoff board_tag (e.g. mesacal-j516.bin). */
    MesaJ804BoardName(&B->Handoff, tagBoard);
    if (B->AcpiBoardName[0] != L'\0' && wcscmp(B->AcpiBoardName, tagBoard) == 0)
        return st;

    st = MesaJ804FwPathForBoard(Kind, tagBoard, path, RTL_NUMBER_OF(path));
    if (!NT_SUCCESS(st))
        return st;

    return MesaJ804LoadFirmwareFile(path, BufferOut, SizeOut);
}

/* Per-boot one-shot guard: EP_SHMEM (0xFE) must never be sent twice in one boot. */
static volatile LONG g_J804WarmShmemSent = 0;

/* ------------------------------------------------------------------ */
/* Timing & logging helpers (no sensitive data ever logged)            */
/* ------------------------------------------------------------------ */

ULONGLONG MesaJ804NowMs(void)
{
    return KeQueryInterruptTime() / 10000ULL;
}

static uint64_t MesaJ804NowNs(void)
{
    return KeQueryInterruptTime() * 100ULL;
}

VOID MesaJ804SleepMs(ULONG Ms)
{
    LARGE_INTEGER interval;

    if (Ms == 0U)
        return;
    interval.QuadPart = -((LONGLONG)Ms * 10000LL);
    (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

/*
 * Fast-path poll wait: KeDelayExecutionThread rounds short sleeps up to the
 * 15.625 ms Windows timer tick, turning sub-millisecond SEP mailbox and SPI
 * exchanges into ~16 ms stalls. Spin in 50 us steps for the first 2 ms, then
 * yield the CPU with MesaJ804SleepMs for genuinely slow operations.
 */
VOID MesaJ804WaitStep(ULONG *SpinUs, ULONG SleepMs)
{
    if (SpinUs != NULL && *SpinUs < 2000U) {
        KeStallExecutionProcessor(50U);
        *SpinUs += 50U;
    } else {
        MesaJ804SleepMs(SleepMs);
    }
}

VOID MesaJ804LogMsg(PMESA_J804_BACKEND B, const char *Msg)
{
    if (B != NULL && B->base.host != NULL && B->base.host->log != NULL)
        B->base.host->log(B->base.host_ctx, Msg);
}

/* ------------------------------------------------------------------ */
/* J8XART HVC wrapper                                                  */
/* ------------------------------------------------------------------ */

static BOOLEAN
MesaJ804HvcCall(
    _In_      UINT64  Op,
    _In_      UINT64  Arg2,
    _In_      UINT64  Arg3,
    _Out_opt_ UINT64 *Out2,
    _Out_opt_ UINT64 *Out3
    )
{
#if defined(_M_ARM64) || defined(__aarch64__)
    register UINT64 x0 __asm__("x0") = MESA_J804_HVC_CALL;
    register UINT64 x1 __asm__("x1") = Op;
    register UINT64 x2 __asm__("x2") = Arg2;
    register UINT64 x3 __asm__("x3") = Arg3;

    __asm__ __volatile__(
        "dsb sy\n\t"
        "hvc #0\n\t"
        "dsb sy"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        :
        : "memory");

    if (Out2 != NULL)
        *Out2 = x2;
    if (Out3 != NULL)
        *Out3 = x3;

    return (x0 == MESA_J804_HVC_ACK && x1 == 0ULL) ? TRUE : FALSE;
#else
    UNREFERENCED_PARAMETER(Op);
    UNREFERENCED_PARAMETER(Arg2);
    UNREFERENCED_PARAMETER(Arg3);
    if (Out2 != NULL)
        *Out2 = 0ULL;
    if (Out3 != NULL)
        *Out3 = 0ULL;
    return FALSE;
#endif
}

/* ------------------------------------------------------------------ */
/* Registry helpers (policy & AXGO owned-key list persistence)         */
/* ------------------------------------------------------------------ */

static VOID
MesaJ804ReadRegistryPolicy(
    _Inout_ PMESA_J804_BACKEND B
    )
{
    WDFKEY key = NULL;
    NTSTATUS st;
    ULONG val = 0;
    /*
     * XartWrites is the master switch: absent or non-zero means guarded writes (the default),
     * 0 means read-only. The INF writes 1 without clobbering (0.1.17.0 on), so a fresh install
     * starts with writes on. XartReadOnly = 1 still forces read-only.
     */
    DECLARE_CONST_UNICODE_STRING(valWrites, L"XartWrites");
    DECLARE_CONST_UNICODE_STRING(valReadOnly, L"XartReadOnly");
    DECLARE_CONST_UNICODE_STRING(valGuard,  L"XartGuardLevel");

    /*
     * Default: guarded writes (enrolment needs them). Guard level follows
     * Aurora Linux profile.rs: 0 on M1 cold-boot SEP (T8103/T6000/T6001) and
     * 1 on warm-attach M2-M6 boards, unless explicitly overridden in registry
     * (0xFFFFFFFF = platform default).
     */
    B->XartWritesRequested = 1U;
    B->XartGuardLevel      = mesa_j804_handoff_default_xart_guard(B->Handoff.flags);

    st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(st))
        return;

    if (NT_SUCCESS(WdfRegistryQueryULong(key, &valWrites, &val)) && val == 0U)
        B->XartWritesRequested = 0U;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &valReadOnly, &val)) && val != 0U)
        B->XartWritesRequested = 0U;

    if (NT_SUCCESS(WdfRegistryQueryULong(key, &valGuard, &val)) && val != 0xFFFFFFFFU) {
        if (B->ColdBoot || B->Sepos13) {
            B->XartGuardLevel = (val > 2U) ? 2U : val;
        } else {
            /* Never permit guard level 0 on Variant5 multi-OS gigalocker. */
            B->XartGuardLevel = (val >= 2U) ? 2U : 1U;
        }
    }

    WdfRegistryClose(key);
}

static int
MesaJ804LoadOwnedListCb(void *Ctx, uint8_t *Buf, size_t Cap, size_t *OutLen)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Ctx;
    WDFKEY key = NULL;
    NTSTATUS st;
    ULONG bytesQueried = 0;
    ULONG valueType = 0;
    DECLARE_CONST_UNICODE_STRING(valOwned, L"XartOwnedKeys");

    UNREFERENCED_PARAMETER(B);

    *OutLen = 0U;
    st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(st))
        return MESA_BIO_EIO;

    st = WdfRegistryQueryValue(key, &valOwned, (ULONG)Cap, Buf,
                               &bytesQueried, &valueType);
    WdfRegistryClose(key);

    if (st == STATUS_OBJECT_NAME_NOT_FOUND) {
        *OutLen = 0U;
        return MESA_BIO_OK;
    }
    if (!NT_SUCCESS(st) || valueType != REG_BINARY)
        return MESA_BIO_EIO;

    *OutLen = (size_t)bytesQueried;
    return MESA_BIO_OK;
}

static int
MesaJ804AppendOwnedEntryCb(void *Ctx, const uint8_t Entry[MESA_XART_GUARD_ENTRY_SIZE])
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Ctx;
    WDFKEY key = NULL;
    HANDLE regHandle;
    NTSTATUS st;
    ULONG existingLen = 0;
    ULONG valueType = 0;
    uint8_t *buf = NULL;
    SIZE_T newLen;
    DECLARE_CONST_UNICODE_STRING(valOwned, L"XartOwnedKeys");

    if (B->XartWritesRequested == 0U)
        return MESA_BIO_EIO;

    st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ | KEY_WRITE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(st))
        return MESA_BIO_EIO;

    st = WdfRegistryQueryValue(key, &valOwned, 0U, NULL, &existingLen, &valueType);
    if (st == STATUS_OBJECT_NAME_NOT_FOUND) {
        existingLen = 0U;
    } else if (st != STATUS_BUFFER_OVERFLOW && st != STATUS_BUFFER_TOO_SMALL && !NT_SUCCESS(st)) {
        WdfRegistryClose(key);
        return MESA_BIO_EIO;
    }

    if (existingLen > MESA_XART_GUARD_MAX_OWNED * MESA_XART_GUARD_ENTRY_SIZE) {
        WdfRegistryClose(key);
        return MESA_BIO_ENOSPC;
    }

    newLen = (SIZE_T)existingLen + MESA_XART_GUARD_ENTRY_SIZE;
    buf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, newLen, MESA_J804_POOL_TAG);
    if (buf == NULL) {
        WdfRegistryClose(key);
        return MESA_BIO_EIO;
    }

    if (existingLen > 0U) {
        ULONG got = 0U;
        st = WdfRegistryQueryValue(key, &valOwned, existingLen, buf, &got, &valueType);
        if (!NT_SUCCESS(st) || got != existingLen || valueType != REG_BINARY) {
            mesa_secure_zero(buf, newLen);
            ExFreePoolWithTag(buf, MESA_J804_POOL_TAG);
            WdfRegistryClose(key);
            return MESA_BIO_EIO;
        }
    }

    RtlCopyMemory(buf + existingLen, Entry, MESA_XART_GUARD_ENTRY_SIZE);
    st = WdfRegistryAssignValue(key, &valOwned, REG_BINARY, (ULONG)newLen, buf);
    if (NT_SUCCESS(st)) {
        regHandle = WdfRegistryWdmGetHandle(key);
        if (regHandle != NULL)
            (void)ZwFlushKey(regHandle);
    }

    mesa_secure_zero(buf, newLen);
    ExFreePoolWithTag(buf, MESA_J804_POOL_TAG);
    WdfRegistryClose(key);

    return NT_SUCCESS(st) ? MESA_BIO_OK : MESA_BIO_EIO;
}

/* ------------------------------------------------------------------ */
/* xART HVC block I/O callbacks                                        */
/* ------------------------------------------------------------------ */

static int
MesaJ804XartReadBlockCb(void *Ctx, uint32_t BlockIndex, uint8_t Out4k[MESA_XART_BLOCK_SIZE])
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Ctx;
    PUCHAR stageVa;

    if (B == NULL || B->ArenaWin.Va == NULL || BlockIndex >= B->Handoff.xart_gl_blocks)
        return MESA_BIO_EINVAL;

    if (!MesaJ804HvcCall(MESA_J804_HVC_OP_READ_BLOCK,
                         (UINT64)BlockIndex,
                         (UINT64)MESA_J804_ARENA_XART_STAGE_OFF,
                         NULL, NULL)) {
        return MESA_BIO_EIO;
    }

    KeMemoryBarrier();
    stageVa = (PUCHAR)B->ArenaWin.Va + MESA_J804_ARENA_XART_STAGE_OFF;
    RtlCopyMemory(Out4k, stageVa, MESA_XART_BLOCK_SIZE);
    mesa_secure_zero(stageVa, MESA_XART_BLOCK_SIZE);
    return MESA_BIO_OK;
}

static int
MesaJ804XartArmWritesCb(void *Ctx)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Ctx;

    /* Hard gate: read-only mode (XartReadOnly != 0) must NEVER invoke ARM_WRITES. */
    if (B == NULL || B->XartWritesRequested == 0U)
        return MESA_BIO_EIO;

    if (!MesaJ804HvcCall(MESA_J804_HVC_OP_ARM_WRITES,
                         MESA_J804_HVC_ARM_MAGIC,
                         0ULL, NULL, NULL)) {
        return MESA_BIO_EIO;
    }

    MesaJ804LogMsg(B, "j804: EL2 xART writes armed (Stage 2 guarded)");
    return MESA_BIO_OK;
}

static int
MesaJ804XartWriteBlockCb(void *Ctx, uint32_t BlockIndex,
                         const uint8_t In4k[MESA_XART_BLOCK_SIZE])
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Ctx;
    PUCHAR stageVa;
    BOOLEAN ok;

    /* Hard gate: read-only mode (XartReadOnly != 0) must NEVER invoke WRITE_BLOCK. */
    if (B == NULL || B->ArenaWin.Va == NULL ||
        B->XartWritesRequested == 0U ||
        B->XartStore == NULL || !B->XartStore->writes_armed ||
        BlockIndex >= B->Handoff.xart_gl_blocks) {
        return MESA_BIO_EIO;
    }

    stageVa = (PUCHAR)B->ArenaWin.Va + MESA_J804_ARENA_XART_STAGE_OFF;
    RtlCopyMemory(stageVa, In4k, MESA_XART_BLOCK_SIZE);
    KeMemoryBarrier();

    ok = MesaJ804HvcCall(MESA_J804_HVC_OP_WRITE_BLOCK,
                         (UINT64)BlockIndex,
                         (UINT64)MESA_J804_ARENA_XART_STAGE_OFF,
                         NULL, NULL);
    mesa_secure_zero(stageVa, MESA_XART_BLOCK_SIZE);
    return ok ? MESA_BIO_OK : MESA_BIO_EIO;
}

/* ------------------------------------------------------------------ */
/* Native xART write window (Windows owns the SSD)                     */
/* ------------------------------------------------------------------ */

/* ntifs.h only; exported by ntoskrnl. */
NTSYSAPI NTSTATUS NTAPI ZwFlushBuffersFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock);

#define MESA_J804_XART_LOG_PATH      L"\\SystemRoot\\ServiceState\\AppleMesaBio\\AuroraMesaBio.log"
#define MESA_J804_XART_LOG_MAX_BYTES (1LL << 20)
#define MESA_J804_XART_MAX_DISKS     8U

/*
 * One line appended to \SystemRoot\ServiceState\AppleMesaBio\AuroraMesaBio.log
 * (PASSIVE_LEVEL only). The directory carries the keystore's SYSTEM-only
 * protected DACL; the file is opened with FILE_OPEN_REPARSE_POINT, verified not
 * to be a reparse point, and capped at 1 MiB (matching MesaTrace).
 */
static VOID
MesaJ804FileLog(_In_ PMESA_J804_BACKEND B, _In_z_ const char *Line)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    FILE_BASIC_INFORMATION basicInfo;
    FILE_STANDARD_INFORMATION stdInfo;
    HANDLE h = NULL;
    LARGE_INTEGER end;
    char buf[320];
    size_t len = 0U;

    MesaJ804LogMsg(B, Line);
    if (B == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (!NT_SUCCESS(MesaJ804KsEnsureDir(B)))
        return;
    if (!NT_SUCCESS(RtlStringCbPrintfA(buf, sizeof(buf), "[AppleMesaBio %llu ms] %s\r\n",
                                       (unsigned long long)MesaJ804NowMs(), Line)) ||
        !NT_SUCCESS(RtlStringCbLengthA(buf, sizeof(buf), &len)))
        return;
    RtlInitUnicodeString(&path, MESA_J804_XART_LOG_PATH);
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateFile(&h, FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 &oa, &iosb, NULL,
                                 FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                                 FILE_OPEN_IF,
                                 FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE |
                                     FILE_WRITE_THROUGH | FILE_OPEN_REPARSE_POINT,
                                 NULL, 0U)))
        return;
    if (NT_SUCCESS(ZwQueryInformationFile(h, &iosb, &basicInfo, sizeof(basicInfo),
                                          FileBasicInformation)) &&
        (basicInfo.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0U &&
        NT_SUCCESS(ZwQueryInformationFile(h, &iosb, &stdInfo, sizeof(stdInfo),
                                          FileStandardInformation)) &&
        stdInfo.EndOfFile.QuadPart < MESA_J804_XART_LOG_MAX_BYTES) {
        end.HighPart = -1;
        end.LowPart = FILE_WRITE_TO_END_OF_FILE;
        (void)ZwWriteFile(h, NULL, NULL, NULL, &iosb, buf, (ULONG)len, &end, NULL);
    }
    ZwClose(h);
}

static VOID
MesaJ804Hex32(_In_reads_(32) const uint8_t *In, _Out_writes_(65) char *Out)
{
    static const char hex[] = "0123456789abcdef";
    ULONG i;

    for (i = 0U; i < 32U; i++) {
        Out[2U * i] = hex[In[i] >> 4];
        Out[2U * i + 1U] = hex[In[i] & 15U];
    }
    Out[64] = '\0';
}

static NTSTATUS
MesaJ804OpenDisk(_In_z_ PCWSTR Path, _In_ BOOLEAN Write, _Out_ HANDLE *Out)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;

    *Out = NULL;
    RtlInitUnicodeString(&path, Path);
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    return ZwCreateFile(Out,
                        (Write ? (FILE_READ_DATA | FILE_WRITE_DATA) : FILE_READ_DATA) | SYNCHRONIZE,
                        &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE |
                            (Write ? (FILE_WRITE_THROUGH | FILE_NO_INTERMEDIATE_BUFFERING) : 0U),
                        NULL, 0U);
}

/*
 * Exactly one disk must carry the window's GPT: DiskId, 4096-byte sectors, at least
 * disk_blocks LBAs, and a partition with the iSC's unique GUID at exactly its range.
 */
static NTSTATUS
MesaJ804XartFindDisk(_Inout_ PMESA_J804_BACKEND B)
{
    const mesa_j804_xart_window_t *w = &B->XartWindow;
    const ULONG layoutSize = (ULONG)(FIELD_OFFSET(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry) +
                                     128U * sizeof(PARTITION_INFORMATION_EX));
    DRIVE_LAYOUT_INFORMATION_EX *layout;
    DISK_GEOMETRY_EX geo;
    IO_STATUS_BLOCK iosb;
    WCHAR path[48];
    ULONG disk, i, matches = 0U;
    NTSTATUS st;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    layout = (DRIVE_LAYOUT_INFORMATION_EX *)ExAllocatePool2(POOL_FLAG_NON_PAGED, layoutSize,
                                                            MESA_J804_POOL_TAG);
    if (layout == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    for (disk = 0U; disk < MESA_J804_XART_MAX_DISKS; disk++) {
        HANDLE h;
        BOOLEAN part_ok = FALSE;

        if (!NT_SUCCESS(RtlStringCbPrintfW(path, sizeof(path),
                                           L"\\Device\\Harddisk%u\\Partition0", disk)) ||
            !NT_SUCCESS(MesaJ804OpenDisk(path, FALSE, &h)))
            continue;
        RtlZeroMemory(&geo, sizeof(geo));
        st = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
                                   NULL, 0U, &geo, sizeof(geo));
        if (NT_SUCCESS(st)) {
            RtlZeroMemory(layout, layoutSize);
            st = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb,
                                       IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0U, layout,
                                       layoutSize);
        }
        ZwClose(h);
        if (!NT_SUCCESS(st) || geo.Geometry.BytesPerSector != 4096U ||
            geo.DiskSize.QuadPart < 0 ||
            (ULONGLONG)geo.DiskSize.QuadPart / 4096ULL < w->disk_blocks ||
            layout->PartitionStyle != PARTITION_STYLE_GPT ||
            RtlCompareMemory(&layout->Gpt.DiskId, w->disk_guid, 16U) != 16U)
            continue;
        for (i = 0U; i < layout->PartitionCount && i < 128U; i++) {
            const PARTITION_INFORMATION_EX *p = &layout->PartitionEntry[i];
            if (p->PartitionStyle == PARTITION_STYLE_GPT &&
                RtlCompareMemory(&p->Gpt.PartitionId, w->part_guid, 16U) == 16U &&
                (ULONGLONG)p->StartingOffset.QuadPart == w->part_first_lba * 4096ULL &&
                (ULONGLONG)p->PartitionLength.QuadPart ==
                    (w->part_last_lba - w->part_first_lba + 1ULL) * 4096ULL)
                part_ok = TRUE;
        }
        if (!part_ok)
            continue;
        matches++;
        (void)RtlStringCbCopyW(B->XartDiskPath, sizeof(B->XartDiskPath), path);
    }
    ExFreePoolWithTag(layout, MESA_J804_POOL_TAG);
    if (matches != 1U) {
        B->XartDiskPath[0] = L'\0';
        return STATUS_NOT_FOUND;
    }
    return STATUS_SUCCESS;
}

static int
MesaJ804XartNativeArmCb(void *Ctx)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Ctx;

    if (B == NULL || B->XartWritesRequested == 0U || !B->XartNative || B->XartNativeDisabled)
        return MESA_BIO_EIO;
    if (!MesaJ804HvcCall(MESA_J804_HVC_OP_ARM_WRITES, MESA_J804_HVC_ARM_NATIVE_MAGIC,
                         0ULL, NULL, NULL))
        return MESA_BIO_EIO;
    MesaJ804FileLog(B, "j804: xART native write window armed (Windows writes, EL2 copy follows)");
    return MESA_BIO_OK;
}

/*
 * One 4 KiB .gl block, only inside the published window, on the one disk whose GPT matched it:
 * read the current block, write through (FUA) and flush, read back and compare, then let EL2
 * update its copy. Any failure turns writes off for the rest of the boot.
 */
static int
MesaJ804XartNativeWriteBlockCb(void *Ctx, uint32_t BlockIndex,
                               const uint8_t In4k[MESA_XART_BLOCK_SIZE])
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Ctx;
    const mesa_j804_xart_window_t *w;
    uint8_t *page = NULL, *oldb, *newb, *chk;
    uint8_t oldHash[32], newHash[32];
    char oldHex[65], newHex[65], line[256];
    const char *stage = "gate";
    LARGE_INTEGER off;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    ULONGLONG lba;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    PUCHAR stageVa;
    int rc = MESA_BIO_EIO;

    if (B == NULL || B->XartWritesRequested == 0U || !B->XartNative || B->XartNativeDisabled ||
        B->XartStore == NULL || !B->XartStore->writes_armed || B->ArenaWin.Va == NULL ||
        B->XartDiskPath[0] == L'\0' || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return MESA_BIO_EIO;
    w = &B->XartWindow;
    if (BlockIndex >= w->blocks || BlockIndex >= B->Handoff.xart_gl_blocks)
        return MESA_BIO_EINVAL;
    lba = w->first_lba + BlockIndex;
    if (lba < w->first_lba || lba < w->part_first_lba || lba > w->part_last_lba)
        return MESA_BIO_EINVAL;

    /* Three page-aligned 4 KiB buffers for unbuffered I/O. */
    page = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, 3U * PAGE_SIZE, MESA_J804_POOL_TAG);
    if (page == NULL)
        goto fail;
    oldb = page;
    newb = page + PAGE_SIZE;
    chk = page + 2U * PAGE_SIZE;
    RtlCopyMemory(newb, In4k, MESA_XART_BLOCK_SIZE);
    off.QuadPart = (LONGLONG)(lba * 4096ULL);

    stage = "open";
    st = MesaJ804OpenDisk(B->XartDiskPath, TRUE, &h);
    if (!NT_SUCCESS(st))
        goto fail;
    stage = "read-old";
    st = ZwReadFile(h, NULL, NULL, NULL, &iosb, oldb, MESA_XART_BLOCK_SIZE, &off, NULL);
    if (!NT_SUCCESS(st) || iosb.Information != MESA_XART_BLOCK_SIZE)
        goto fail;
    mesa_sha256_two(oldb, MESA_XART_BLOCK_SIZE, NULL, 0U, oldHash);
    mesa_sha256_two(newb, MESA_XART_BLOCK_SIZE, NULL, 0U, newHash);
    stage = "write";
    st = ZwWriteFile(h, NULL, NULL, NULL, &iosb, newb, MESA_XART_BLOCK_SIZE, &off, NULL);
    if (!NT_SUCCESS(st) || iosb.Information != MESA_XART_BLOCK_SIZE)
        goto fail;
    stage = "flush";
    st = ZwFlushBuffersFile(h, &iosb);
    if (!NT_SUCCESS(st))
        goto fail;
    stage = "read-back";
    st = ZwReadFile(h, NULL, NULL, NULL, &iosb, chk, MESA_XART_BLOCK_SIZE, &off, NULL);
    if (!NT_SUCCESS(st) || iosb.Information != MESA_XART_BLOCK_SIZE)
        goto fail;
    stage = "compare";
    if (RtlCompareMemory(chk, newb, MESA_XART_BLOCK_SIZE) != MESA_XART_BLOCK_SIZE) {
        st = STATUS_DATA_ERROR;
        goto fail;
    }
    ZwClose(h);
    h = NULL;

    /* The SSD has it: now EL2's copy, which the SEP reads next. */
    stage = "el2-copy";
    stageVa = (PUCHAR)B->ArenaWin.Va + MESA_J804_ARENA_XART_STAGE_OFF;
    RtlCopyMemory(stageVa, newb, MESA_XART_BLOCK_SIZE);
    KeMemoryBarrier();
    if (!MesaJ804HvcCall(MESA_J804_HVC_OP_WRITE_BLOCK, (UINT64)BlockIndex,
                         (UINT64)MESA_J804_ARENA_XART_STAGE_OFF, NULL, NULL)) {
        mesa_secure_zero(stageVa, MESA_XART_BLOCK_SIZE);
        st = STATUS_DEVICE_PROTOCOL_ERROR;
        goto fail;
    }
    mesa_secure_zero(stageVa, MESA_XART_BLOCK_SIZE);

    B->XartNativeWrites++;
    MesaJ804Hex32(oldHash, oldHex);
    MesaJ804Hex32(newHash, newHex);
    (void)RtlStringCbPrintfA(line, sizeof(line),
                             "j804: xart-write #%lu block=%u lba=%llu old=%s new=%s",
                             B->XartNativeWrites, BlockIndex, (unsigned long long)lba,
                             oldHex, newHex);
    MesaJ804FileLog(B, line);
    rc = MESA_BIO_OK;
    goto out;

fail:
    if (h != NULL)
        ZwClose(h);
    h = NULL;
    B->XartNativeDisabled = TRUE;
    (void)RtlStringCbPrintfA(line, sizeof(line),
                             "j804: xart-write FAILED block=%u lba=%llu stage=%s status=0x%08lx; "
                             "xART writes off for this boot",
                             BlockIndex, (unsigned long long)lba, stage, (ULONG)st);
    MesaJ804FileLog(B, line);

out:
    if (page != NULL) {
        mesa_secure_zero(page, 3U * PAGE_SIZE);
        ExFreePoolWithTag(page, MESA_J804_POOL_TAG);
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* Runtime firmware loader (ZwCreateFile / ZwReadFile)                 */
/* ------------------------------------------------------------------ */

static NTSTATUS
MesaJ804LoadFirmwareFile(
    _In_  PCWSTR  NtPath,
    _Out_ PVOID  *BufferOut,
    _Out_ SIZE_T *SizeOut
    )
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;
    FILE_STANDARD_INFORMATION fsi;
    PVOID buf = NULL;
    SIZE_T size;
    NTSTATUS st;

    *BufferOut = NULL;
    *SizeOut   = 0U;

    RtlInitUnicodeString(&path, NtPath);
    InitializeObjectAttributes(&oa, &path,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL, NULL);

    st = ZwCreateFile(&hFile,
                      FILE_READ_DATA | SYNCHRONIZE,
                      &oa,
                      &iosb,
                      NULL,
                      FILE_ATTRIBUTE_NORMAL,
                      FILE_SHARE_READ,
                      FILE_OPEN,
                      FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                      NULL,
                      0U);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(&fsi, sizeof(fsi));
    st = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(st) ||
        fsi.EndOfFile.QuadPart <= 0LL ||
        (ULONGLONG)fsi.EndOfFile.QuadPart > MESA_J804_FW_MAX_BYTES) {
        ZwClose(hFile);
        return STATUS_INVALID_BUFFER_SIZE;
    }

    size = (SIZE_T)fsi.EndOfFile.QuadPart;
    buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, size, MESA_J804_POOL_TAG);
    if (buf == NULL) {
        ZwClose(hFile);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    {
        LARGE_INTEGER offset;
        offset.QuadPart = 0LL;
        st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, buf, (ULONG)size, &offset, NULL);
    }
    ZwClose(hFile);

    if (!NT_SUCCESS(st) || iosb.Information != size) {
        mesa_secure_zero(buf, size);
        ExFreePoolWithTag(buf, MESA_J804_POOL_TAG);
        return NT_SUCCESS(st) ? STATUS_END_OF_FILE : st;
    }

    *BufferOut = buf;
    *SizeOut   = size;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Platform serial (SMBIOS Type 1 via ExGetSystemFirmwareTable)        */
/* ------------------------------------------------------------------ */

static int
MesaJ804ReadPlatformSerial(
    _In_  PMESA_J804_BACKEND B,
    _Out_ uint8_t            OutSerial[12]
    )
{
    ULONG needed = 0U;
    NTSTATUS st;
    PVOID buf;
    int rc = MESA_BIO_ENOENT;

    UNREFERENCED_PARAMETER(B);
    RtlZeroMemory(OutSerial, 12U);

    /* 'RSMB' = 0x52534D42 */
    st = ExGetSystemFirmwareTable('RSMB', 0U, NULL, 0U, &needed);
    if ((st == STATUS_BUFFER_TOO_SMALL || NT_SUCCESS(st)) && needed >= 8U && needed <= 0x100000U) {
        buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, needed, MESA_J804_POOL_TAG);
        if (buf != NULL) {
            ULONG got = 0U;
            st = ExGetSystemFirmwareTable('RSMB', 0U, buf, needed, &got);
            if (NT_SUCCESS(st) && got >= 8U)
                rc = mesa_j804_parse_smbios_serial((const uint8_t *)buf, (size_t)got, OutSerial);
            mesa_secure_zero(buf, needed);
            ExFreePoolWithTag(buf, MESA_J804_POOL_TAG);
            if (rc == MESA_BIO_OK)
                return MESA_BIO_OK;
        }
    }

    /* Optional fallback: Parameters\PlatformSerial (ASCII/UTF-16, max 12 chars) */
    {
        WDFKEY key = NULL;
        WCHAR wbuf[16];
        UNICODE_STRING ustr;
        DECLARE_CONST_UNICODE_STRING(valSerial, L"PlatformSerial");

        if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ,
                                                          WDF_NO_OBJECT_ATTRIBUTES, &key))) {
            RtlZeroMemory(wbuf, sizeof(wbuf));
            ustr.Buffer = wbuf;
            ustr.Length = 0U;
            ustr.MaximumLength = sizeof(wbuf);
            if (NT_SUCCESS(WdfRegistryQueryUnicodeString(key, &valSerial, NULL, &ustr))) {
                USHORT chars = ustr.Length / sizeof(WCHAR);
                if (chars > 0U && chars <= 12U) {
                    USHORT i;
                    BOOLEAN valid = TRUE;
                    for (i = 0U; i < chars; i++) {
                        if (wbuf[i] == 0U || wbuf[i] > 0x7FU) {
                            valid = FALSE;
                            break;
                        }
                        OutSerial[i] = (uint8_t)wbuf[i];
                    }
                    if (valid)
                        rc = MESA_BIO_OK;
                }
            }
            mesa_secure_zero(wbuf, sizeof(wbuf));
            WdfRegistryClose(key);
        }
    }

    return rc;
}

/* ------------------------------------------------------------------ */
/* PMGR, GPIO alias & Apple SPI2 controller (Windows 1 & 2)            */
/* ------------------------------------------------------------------ */

static VOID
MesaJ804PmgrEnable(
    _In_ PMESA_J804_BACKEND B,
    _In_ ULONG              AliasOffset
    )
{
    volatile ULONG *reg = (volatile ULONG *)((PUCHAR)B->GpioWin.Va + AliasOffset);
    ULONG val;
    ULONG i;

    val = READ_REGISTER_ULONG(reg);
    val &= ~APPLE_PMGR_PS_CLEAR_MASK;
    val |= APPLE_PMGR_PS_ACTIVE;
    WRITE_REGISTER_ULONG(reg, val);
    KeMemoryBarrier();

    for (i = 0U; i < 1000U; i++) {
        val = READ_REGISTER_ULONG(reg);
        if (((val >> APPLE_PMGR_PS_ACTUAL_SHIFT) & APPLE_PMGR_PS_ACTUAL_MASK) == APPLE_PMGR_PS_ACTIVE)
            break;
        KeStallExecutionProcessor(10U);
    }
}

static VOID
MesaJ804SetSensorPower(
    _In_ PMESA_J804_BACKEND B,
    _In_ BOOLEAN            On
    )
{
    volatile ULONG *reg = (volatile ULONG *)((PUCHAR)B->GpioWin.Va + MESA_J804_ALIAS_NUB_GPIO37);
    ULONG val;

    val = READ_REGISTER_ULONG(reg);
    val &= ~(APPLE_GPIO_MODE_MASK | APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_DATA_BIT);
    val |= APPLE_GPIO_MODE_OUT;
    if (On)
        val |= APPLE_GPIO_DATA_BIT;
    WRITE_REGISTER_ULONG(reg, val);
    KeMemoryBarrier();
}

static BOOLEAN
MesaJ804ReadDrdy(
    _In_ PMESA_J804_BACKEND B
    )
{
    volatile ULONG *reg = (volatile ULONG *)((PUCHAR)B->GpioWin.Va + MESA_J804_ALIAS_AP_GPIO164);
    return (READ_REGISTER_ULONG(reg) & APPLE_GPIO_DATA_BIT) != 0U;
}

static VOID
MesaJ804PowerCycleSensor(
    _In_ PMESA_J804_BACKEND B
    )
{
    MesaJ804SetSensorPower(B, FALSE);
    MesaJ804SleepMs(MESA_J804_SENSOR_OFF_MS);
    MesaJ804SetSensorPower(B, TRUE);
    MesaJ804SleepMs(MESA_J804_SENSOR_ON_MS);
}

static inline ULONG MesaJ804SpiRead(PMESA_J804_BACKEND B, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)B->SpiWin.Va + Off));
}

static inline VOID MesaJ804SpiWrite(PMESA_J804_BACKEND B, ULONG Off, ULONG Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)B->SpiWin.Va + Off), Val);
}

static VOID
MesaJ804SpiMask(PMESA_J804_BACKEND B, ULONG Off, ULONG Clear, ULONG Set)
{
    ULONG val = MesaJ804SpiRead(B, Off);
    val &= ~Clear;
    val |= Set;
    MesaJ804SpiWrite(B, Off, val);
}

static VOID
MesaJ804SpiProgramTiming(PMESA_J804_BACKEND B, BOOLEAN PreEn, BOOLEAN PostEn)
{
    uint32_t ref_clk = (B->Handoff.spi_clk_hz != 0U)
                           ? B->Handoff.spi_clk_hz
                           : MESA_J804_DEFAULT_SPI_CLK_HZ;
    uint32_t cycles = mesa_j804_spi_calc_cs_cycles(ref_clk, MESA_J804_SENSOR_CS_NS);

    if (PreEn) {
        MesaJ804SpiWrite(B, APPLE_SPI_DELAY_PRE,
                         (cycles << 16) | APPLE_SPI_DELAY_PRE_FLAGS);
    } else {
        MesaJ804SpiWrite(B, APPLE_SPI_DELAY_PRE, 0U);
    }

    if (PostEn) {
        MesaJ804SpiWrite(B, APPLE_SPI_DELAY_POST_CYCLES, cycles);
        MesaJ804SpiWrite(B, APPLE_SPI_DELAY_POST,
                         (cycles << 16) | APPLE_SPI_DELAY_POST_FLAGS);
    } else {
        MesaJ804SpiWrite(B, APPLE_SPI_DELAY_POST_CYCLES, 0U);
        MesaJ804SpiWrite(B, APPLE_SPI_DELAY_POST, 0U);
    }

    if (PreEn || PostEn)
        MesaJ804SpiMask(B, APPLE_SPI_SHIFTCFG, 0U, APPLE_SPI_SHIFTCFG_OVERRIDE_CS);
    else
        MesaJ804SpiMask(B, APPLE_SPI_SHIFTCFG, APPLE_SPI_SHIFTCFG_OVERRIDE_CS, 0U);
}

static VOID
MesaJ804SpiInit(PMESA_J804_BACKEND B)
{
    uint32_t ref_clk = (B->Handoff.spi_clk_hz != 0U)
                           ? B->Handoff.spi_clk_hz
                           : MESA_J804_DEFAULT_SPI_CLK_HZ;
    uint32_t clkdiv = mesa_j804_spi_calc_clkdiv(ref_clk, MESA_J804_SENSOR_SPI_HZ);

    MesaJ804PmgrEnable(B, MESA_J804_ALIAS_PMGR_SPI_P);
    MesaJ804PmgrEnable(B, MESA_J804_ALIAS_PMGR_SPI2);

    /* CS high (inactive), reset FIFOs, mode 2 (CPOL) or mode 1 (CPHA), polled, 8-bit. */
    MesaJ804SpiWrite(B, APPLE_SPI_PIN, APPLE_SPI_PIN_CS);
    MesaJ804SpiMask(B, APPLE_SPI_SHIFTCFG, APPLE_SPI_SHIFTCFG_OVERRIDE_CS, 0U);
    MesaJ804SpiMask(B, APPLE_SPI_PINCFG, APPLE_SPI_PINCFG_CS_IDLE_VAL,
                    APPLE_SPI_PINCFG_KEEP_CS);
    MesaJ804SpiWrite(B, APPLE_SPI_CTRL,
                     APPLE_SPI_CTRL_RX_RESET | APPLE_SPI_CTRL_TX_RESET);
    MesaJ804SpiWrite(B, APPLE_SPI_CFG,
                     (B->SpiMode2 ? APPLE_SPI_CFG_CPOL : APPLE_SPI_CFG_CPHA) |
                     APPLE_SPI_CFG_MODE_POLLED |
                     APPLE_SPI_CFG_WORD_8B |
                     APPLE_SPI_CFG_THRESH_8B);
    MesaJ804SpiWrite(B, APPLE_SPI_IE_FIFO, 0U);
    MesaJ804SpiWrite(B, APPLE_SPI_IE_XFER, 0U);
    MesaJ804SpiWrite(B, APPLE_SPI_CLKDIV, clkdiv);
    MesaJ804SpiMask(B, APPLE_SPI_SHIFTCFG, APPLE_SPI_SHIFTCFG_BITS_MASK,
                    (8U << APPLE_SPI_SHIFTCFG_BITS_SHIFT));
    MesaJ804SpiProgramTiming(B, TRUE, TRUE);
}

static int
MesaJ804SpiRunOne(
    _In_      PMESA_J804_BACKEND B,
    _In_opt_  const uint8_t     *Tx,
    _Out_opt_ uint8_t           *Rx,
    _In_      size_t             Len
    )
{
    size_t rem_tx = (Tx != NULL) ? Len : 0U;
    size_t rem_rx = (Rx != NULL) ? Len : 0U;
    ULONG xfer_wait = 0U;
    ULONGLONG deadline;
    ULONG retries;

    if (Len == 0U)
        return MESA_BIO_EINVAL;

    MesaJ804SpiWrite(B, APPLE_SPI_CTRL,
                     APPLE_SPI_CTRL_RX_RESET | APPLE_SPI_CTRL_TX_RESET);
    MesaJ804SpiWrite(B, APPLE_SPI_IF_XFER, 0xFFFFFFFFU);
    MesaJ804SpiWrite(B, APPLE_SPI_IF_FIFO, 0xFFFFFFFFU);

    if (Tx != NULL)
        xfer_wait |= APPLE_SPI_XFER_TXCOMPLETE;
    if (Rx != NULL)
        xfer_wait |= APPLE_SPI_XFER_RXCOMPLETE;

    MesaJ804SpiWrite(B, APPLE_SPI_TXCNT, (ULONG)rem_tx);
    MesaJ804SpiWrite(B, APPLE_SPI_RXCNT, (ULONG)rem_rx);

    /* Prime TX FIFO */
    while (rem_tx > 0U) {
        ULONG inuse = (MesaJ804SpiRead(B, APPLE_SPI_FIFOSTAT) >> APPLE_SPI_FIFOSTAT_TX_SHIFT) &
                      APPLE_SPI_FIFOSTAT_LVL_MASK;
        if (inuse >= APPLE_SPI_FIFO_DEPTH)
            break;
        MesaJ804SpiWrite(B, APPLE_SPI_TXDATA, *Tx++);
        rem_tx--;
    }

    MesaJ804SpiWrite(B, APPLE_SPI_CTRL, APPLE_SPI_CTRL_RUN);

    /* Refill immediately while first words shift out */
    while (rem_tx > 0U) {
        ULONG inuse = (MesaJ804SpiRead(B, APPLE_SPI_FIFOSTAT) >> APPLE_SPI_FIFOSTAT_TX_SHIFT) &
                      APPLE_SPI_FIFOSTAT_LVL_MASK;
        if (inuse >= APPLE_SPI_FIFO_DEPTH)
            break;
        MesaJ804SpiWrite(B, APPLE_SPI_TXDATA, *Tx++);
        rem_tx--;
    }

    deadline = MesaJ804NowMs() + 500ULL + (ULONGLONG)(Len / 1000U);
    while (xfer_wait != 0U) {
        ULONG fstat = MesaJ804SpiRead(B, APPLE_SPI_FIFOSTAT);
        ULONG tx_used = (fstat >> APPLE_SPI_FIFOSTAT_TX_SHIFT) & APPLE_SPI_FIFOSTAT_LVL_MASK;
        ULONG rx_avail = (fstat >> APPLE_SPI_FIFOSTAT_RX_SHIFT) & APPLE_SPI_FIFOSTAT_LVL_MASK;
        ULONG xfer_if = MesaJ804SpiRead(B, APPLE_SPI_IF_XFER);

        if (rem_tx > 0U && tx_used < APPLE_SPI_FIFO_DEPTH) {
            ULONG space = APPLE_SPI_FIFO_DEPTH - tx_used;
            while (space-- > 0U && rem_tx > 0U) {
                MesaJ804SpiWrite(B, APPLE_SPI_TXDATA, *Tx++);
                rem_tx--;
            }
        }
        if (rem_rx > 0U && rx_avail > 0U) {
            while (rx_avail-- > 0U && rem_rx > 0U) {
                *Rx++ = (uint8_t)(MesaJ804SpiRead(B, APPLE_SPI_RXDATA) & 0xFFU);
                rem_rx--;
            }
        }

        xfer_wait &= ~xfer_if;
        if (xfer_wait != 0U && MesaJ804NowMs() > deadline) {
            MesaJ804SpiWrite(B, APPLE_SPI_CTRL, 0U);
            return MESA_BIO_ETIMEDOUT;
        }
    }

    retries = 100U;
    while (rem_rx > 0U && retries-- > 0U) {
        ULONG rx_avail = (MesaJ804SpiRead(B, APPLE_SPI_FIFOSTAT) >> APPLE_SPI_FIFOSTAT_RX_SHIFT) &
                         APPLE_SPI_FIFOSTAT_LVL_MASK;
        while (rx_avail-- > 0U && rem_rx > 0U) {
            *Rx++ = (uint8_t)(MesaJ804SpiRead(B, APPLE_SPI_RXDATA) & 0xFFU);
            rem_rx--;
        }
        if (rem_rx > 0U)
            KeStallExecutionProcessor(1U);
    }

    MesaJ804SpiWrite(B, APPLE_SPI_CTRL, 0U);
    return (rem_tx == 0U && rem_rx == 0U) ? MESA_BIO_OK : MESA_BIO_EIO;
}

static int
MesaJ804SpiXfer(PMESA_J804_BACKEND B, const uint8_t *Tx, uint8_t *Rx, size_t Len)
{
    int rc;

    MesaJ804SpiProgramTiming(B, TRUE, TRUE);
    MesaJ804SpiWrite(B, APPLE_SPI_PIN, 0U);
    rc = MesaJ804SpiRunOne(B, Tx, Rx, Len);
    MesaJ804SpiWrite(B, APPLE_SPI_PIN, APPLE_SPI_PIN_CS);
    return rc;
}

static int
MesaJ804SpiXferTx(PMESA_J804_BACKEND B, const uint8_t *Tx, size_t Len)
{
    int rc;

    MesaJ804SpiProgramTiming(B, TRUE, TRUE);
    MesaJ804SpiWrite(B, APPLE_SPI_PIN, 0U);
    rc = MesaJ804SpiRunOne(B, Tx, NULL, Len);
    MesaJ804SpiWrite(B, APPLE_SPI_PIN, APPLE_SPI_PIN_CS);
    return rc;
}

static int
MesaJ804SpiXfer2(PMESA_J804_BACKEND B, const uint8_t *Tx, size_t TxLen,
                 uint8_t *Rx, size_t RxLen)
{
    int rc;

    /* Hold CS continuously low across TX command and RX payload with HW pre/post timing. */
    MesaJ804SpiProgramTiming(B, TRUE, FALSE);
    MesaJ804SpiWrite(B, APPLE_SPI_PIN, 0U);
    rc = MesaJ804SpiRunOne(B, Tx, NULL, TxLen);
    if (rc == MESA_BIO_OK) {
        MesaJ804SpiProgramTiming(B, FALSE, TRUE);
        rc = MesaJ804SpiRunOne(B, NULL, Rx, RxLen);
    }
    MesaJ804SpiWrite(B, APPLE_SPI_PIN, APPLE_SPI_PIN_CS);
    MesaJ804SpiProgramTiming(B, TRUE, TRUE);
    return rc;
}

/* ------------------------------------------------------------------ */
/* SEP Post-Office Mailbox (Window 0: paired 64-bit accesses)          */
/* ------------------------------------------------------------------ */

int
MesaJ804MboxSend(PMESA_J804_BACKEND B, mesa_j804_msg_t Msg)
{
    volatile ULONG   *statusReg = (volatile ULONG *)((PUCHAR)B->MboxWin.Va + MESA_J804_MBOX_STATUS);
    volatile ULONG64 *txLo      = (volatile ULONG64 *)((PUCHAR)B->MboxWin.Va + MESA_J804_MBOX_TX_LO);
    volatile ULONG64 *txHi      = (volatile ULONG64 *)((PUCHAR)B->MboxWin.Va + MESA_J804_MBOX_TX_HI);
    ULONGLONG deadline = MesaJ804NowMs() + MESA_J804_MBOX_TIMEOUT_MS;

    for (;;) {
        ULONG st = READ_REGISTER_ULONG(statusReg);
        ULONG free_slots = (st >> MESA_J804_MBOX_TX_FREE_SHIFT) & MESA_J804_MBOX_TX_FREE_MASK;
        if (free_slots != 0U)
            break;
        if (MesaJ804NowMs() > deadline)
            return MESA_BIO_ETIMEDOUT;
        KeStallExecutionProcessor(50U);
    }

    KeMemoryBarrier();
    WRITE_REGISTER_ULONG64(txLo, Msg.msg0);
    WRITE_REGISTER_ULONG64(txHi, Msg.msg1);
    KeMemoryBarrier();
    return MESA_BIO_OK;
}

static BOOLEAN
MesaJ804MboxTryRecv(PMESA_J804_BACKEND B, mesa_j804_msg_t *Out)
{
    volatile ULONG   *statusReg = (volatile ULONG *)((PUCHAR)B->MboxWin.Va + MESA_J804_MBOX_STATUS);
    volatile ULONG64 *rxLo      = (volatile ULONG64 *)((PUCHAR)B->MboxWin.Va + MESA_J804_MBOX_RX_LO);
    volatile ULONG64 *rxHi      = (volatile ULONG64 *)((PUCHAR)B->MboxWin.Va + MESA_J804_MBOX_RX_HI);
    ULONG st;

    st = READ_REGISTER_ULONG(statusReg);
    if ((st & MESA_J804_MBOX_RX_OCC_MASK) == 0U)
        return FALSE;

    Out->msg0 = READ_REGISTER_ULONG64(rxLo);
    Out->msg1 = READ_REGISTER_ULONG64(rxHi);
    KeMemoryBarrier();
    return TRUE;
}

static VOID
MesaJ804HandleXarm(PMESA_J804_BACKEND B, mesa_j804_msg_t Msg)
{
    mesa_j804_xarm_req_t req = mesa_j804_decode_xarm(Msg);
    mesa_xarm_serviced_t res;
    const uint8_t *out_ool;
    uint8_t *in_ool;
    size_t out_len;

    if (mesa_xarm_is_silent(req.opcode))
        return;

    /*
     * SEP sends OP_QUERY_PROTECTED during initial discovery before xARM OOL
     * buffers are registered. Defer replying until after OOL registration so
     * SEP does not issue OP_GET_OS_UUID / OP_ROOT_READ without OOL buffers.
     */
    if (!B->XarmOolReady) {
        if (!mesa_xarm_needs_buffers(req.opcode)) {
            B->HasDeferredXarmQuery = TRUE;
            B->DeferredXarmQueryTag = req.tag;
            return;
        }
        {
            mesa_j804_xarm_reply_t fail;
            RtlZeroMemory(&fail, sizeof(fail));
            fail.tag    = req.tag;
            fail.status = MESA_XARM_STATUS_FAILED;
            (void)MesaJ804MboxSend(B, mesa_j804_encode_xarm_reply(&fail));
        }
        return;
    }

    if (B->XartStore == NULL) {
        mesa_j804_xarm_reply_t fail;
        RtlZeroMemory(&fail, sizeof(fail));
        fail.tag    = req.tag;
        fail.status = MESA_XARM_STATUS_UNAVAILABLE;
        (void)MesaJ804MboxSend(B, mesa_j804_encode_xarm_reply(&fail));
        return;
    }

    out_ool = (const uint8_t *)B->ArenaWin.Va + MESA_J804_ARENA_XARM_OUT_OFF;
    in_ool  = (uint8_t *)B->ArenaWin.Va + MESA_J804_ARENA_XARM_IN_OFF;
    out_len = (size_t)req.length;
    if (out_len > MESA_J804_ARENA_XARM_OUT_SIZE)
        out_len = MESA_J804_ARENA_XARM_OUT_SIZE;

    KeMemoryBarrier();
    res = mesa_xarm_service(B->XartStore, &req, out_ool, out_len,
                            in_ool, MESA_J804_ARENA_XARM_IN_SIZE);
    KeMemoryBarrier();
    B->DiagXarmServed++;
    (void)MesaJ804MboxSend(B, mesa_j804_encode_xarm_reply(&res.reply));
}

static VOID
MesaJ804DispatchMsg(PMESA_J804_BACKEND B, mesa_j804_msg_t Msg)
{
    mesa_j804_msg_fields_t f = mesa_j804_msg_decode(Msg);

    switch (f.ep) {
    case MESA_SEP_EP_BOOT:
        if (f.ty == MESA_SEP_BOOT_MSG_TZ0_ACK1)
            B->BootAck1 = TRUE;
        else if (f.ty == MESA_SEP_BOOT_MSG_TZ0_ACK2)
            B->BootAck2 = TRUE;
        else if (f.ty == MESA_SEP_BOOT_MSG_IMG4_ACK)
            B->BootImg4Ack = TRUE;
        break;

    case MESA_SEP_EP_DISCOVER: {
        if (f.ty == MESA_SEP_DISCOVER_DESCRIPTOR || f.ty == MESA_SEP_DISCOVER_CONFIG) {
            uint8_t adv = f.param;
            if (adv == MESA_SEP_EP_CONTROL) B->EpControl = TRUE;
            else if (adv == MESA_SEP_EP_XARM) B->EpXarm = TRUE;
            else if (adv == MESA_SEP_EP_SBIO) B->EpSbio = TRUE;
            else if (adv == MESA_SEP_EP_SKS)  B->EpSks  = TRUE;
            else if (adv == MESA_SEP_EP_SCRD) B->EpScrd = TRUE;
        }
        break;
    }

    case MESA_SEP_EP_CONTROL:
        if (f.ty == MESA_SEP_CTRL_REPLY_TYPE &&
            B->CtrlWaitActive && f.tag == B->CtrlWaitTag) {
            B->CtrlReplyData  = f.data_lo;
            B->CtrlReplyReady = TRUE;
        }
        break;

    case MESA_SEP_EP_XARM:
        MesaJ804HandleXarm(B, Msg);
        break;

    case MESA_SEP_EP_SBIO: {
        uint8_t marker  = f.tag;
        uint16_t opcode = (uint16_t)((Msg.msg0 >> 16) & 0xFFFFULL);
        uint16_t seq    = (uint16_t)((Msg.msg0 >> 48) & 0xFFFFULL);

        if (marker < MESA_GT_MARKER_FIRST) {
            if (marker == MESA_SBIO_NOTIFY_LOCK_STATE) {
                B->LockState    = (uint16_t)((Msg.msg0 >> 16) & 0xFFFFULL);
                B->HasLockState = TRUE;
            } else if (marker == MESA_SBIO_NOTIFY_ENROLLED_CNT) {
                B->EnrolledCount = (uint32_t)((Msg.msg0 >> 16) & 0xFFFFULL);
            } else if (marker == MESA_SBIO_NOTIFY_BG_OPS_READY) {
                B->BgOpsPending = TRUE;
            }
            break;
        }

        if (marker == MESA_GT_MARKER_REQUEST) {
            B->SbioGrants++;
            break;
        }

        if (B->SbioWaitActive && !B->SbioReplyReady) {
            B->SbioReplyMarker = marker;
            B->SbioReplyOpcode = opcode;
            B->SbioReplySeq    = seq;
            B->SbioReplyReady  = TRUE;
        }
        break;
    }

    case MESA_SEP_EP_SKS: {
        mesa_j804_sks_reply_t r = mesa_j804_decode_sks(Msg);
        if (B->SksWaitActive &&
            r.selector == B->SksWaitSelector &&
            r.seq == B->SksWaitSeq) {
            B->SksReply      = r;
            B->SksReplyReady = TRUE;
        }
        break;
    }

    case MESA_SEP_EP_SCRD: {
        mesa_j804_scrd_reply_t r = mesa_j804_decode_scrd(Msg);
        if (B->ScrdWaitActive && r.request == B->ScrdWaitRequest) {
            B->ScrdReply      = r;
            B->ScrdReplyReady = TRUE;
        }
        break;
    }

    default:
        break;
    }
}

ULONG
MesaJ804PumpMailbox(PMESA_J804_BACKEND B, ULONG MaxMsgs)
{
    ULONG count = 0U;
    mesa_j804_msg_t msg;

    while (count < MaxMsgs && MesaJ804MboxTryRecv(B, &msg)) {
        B->DiagRxCount++;
        MesaJ804DispatchMsg(B, msg);
        count++;
    }
    return count;
}

/* ------------------------------------------------------------------ */
/* SEP Control & OOL registration                                      */
/* ------------------------------------------------------------------ */

static int
MesaJ804ControlRpc(PMESA_J804_BACKEND B, uint8_t Ty, uint8_t Param,
                   uint32_t Data, uint32_t *ReplyOut)
{
    uint8_t tag;
    mesa_j804_msg_t msg;
    ULONGLONG deadline;
    int rc;

    if (B->CtrlNextTag < 0x01U || B->CtrlNextTag > 0x7EU)
        B->CtrlNextTag = 0x01U;
    if (B->CtrlNextTag == 0x08U) /* TAG_SLEEP reserved */
        B->CtrlNextTag++;
    tag = B->CtrlNextTag++;

    B->CtrlWaitActive = TRUE;
    B->CtrlWaitTag    = tag;
    B->CtrlReplyReady = FALSE;
    B->CtrlReplyData  = 0U;

    msg = mesa_j804_encode_control(tag, Ty, Param, Data);
    rc = MesaJ804MboxSend(B, msg);
    if (rc != MESA_BIO_OK) {
        B->CtrlWaitActive = FALSE;
        return rc;
    }

    {
        ULONG spinUs = 0U;

        deadline = MesaJ804NowMs() + MESA_J804_MBOX_TIMEOUT_MS;
        while (!B->CtrlReplyReady) {
            (void)MesaJ804PumpMailbox(B, 32U);
            if (B->CtrlReplyReady)
                break;
            if (MesaJ804NowMs() > deadline) {
                B->CtrlWaitActive = FALSE;
                return MESA_BIO_ETIMEDOUT;
            }
            MesaJ804WaitStep(&spinUs, 1U);
        }
    }

    B->CtrlWaitActive = FALSE;
    if (ReplyOut != NULL)
        *ReplyOut = B->CtrlReplyData;
    return MESA_BIO_OK;
}

static int
MesaJ804RegisterOolPair(PMESA_J804_BACKEND B, uint8_t Ep,
                        uint32_t InOff, uint32_t InSize,
                        uint32_t OutOff, uint32_t OutSize,
                        uint8_t InFill, uint8_t OutFill)
{
    uint64_t in_dva  = B->Handoff.arena_dva + (uint64_t)InOff;
    uint64_t out_dva = B->Handoff.arena_dva + (uint64_t)OutOff;
    int rc;

    RtlFillMemory((PUCHAR)B->ArenaWin.Va + InOff, InSize, InFill);
    RtlFillMemory((PUCHAR)B->ArenaWin.Va + OutOff, OutSize, OutFill);
    KeMemoryBarrier();

    rc = MesaJ804ControlRpc(B, MESA_SEP_CTRL_OP_OOL_IN_SIZE, Ep, InSize, NULL);
    if (rc != MESA_BIO_OK) return rc;
    rc = MesaJ804ControlRpc(B, MESA_SEP_CTRL_OP_OOL_IN_ADDR, Ep,
                            (uint32_t)(in_dva >> MESA_SEP_IOVA_SHIFT), NULL);
    if (rc != MESA_BIO_OK) return rc;
    rc = MesaJ804ControlRpc(B, MESA_SEP_CTRL_OP_OOL_OUT_SIZE, Ep, OutSize, NULL);
    if (rc != MESA_BIO_OK) return rc;
    rc = MesaJ804ControlRpc(B, MESA_SEP_CTRL_OP_OOL_OUT_ADDR, Ep,
                            (uint32_t)(out_dva >> MESA_SEP_IOVA_SHIFT), NULL);
    return rc;
}

/* ------------------------------------------------------------------ */
/* SBIO GenericTransfer exchange                                       */
/* ------------------------------------------------------------------ */

static int
MesaJ804SbioTakeHeader(PMESA_J804_BACKEND B, uint8_t Marker,
                       mesa_j804_gt_packet_t *PktOut)
{
    PUCHAR out_ool = (PUCHAR)B->ArenaWin.Va + MESA_J804_ARENA_SBIO_OUT_OFF;
    uint8_t hdr[MESA_GT_HEADER_LEN];
    ULONG attempt;
    ULONG spinUs = 0U;
    BOOLEAN landed = FALSE;

    for (attempt = 0U; attempt < 240U; attempt++) {
        KeMemoryBarrier();
        RtlCopyMemory(hdr, out_ool, MESA_GT_HEADER_LEN);
        if (mesa_j804_gt_header_landed(hdr, Marker, MESA_SBIO_POISON_OUT)) {
            landed = TRUE;
            break;
        }
        MesaJ804WaitStep(&spinUs, 1U);
    }

    if (!landed) {
        RtlFillMemory(out_ool, MESA_GT_HEADER_LEN, MESA_SBIO_POISON_OUT);
        KeMemoryBarrier();
        return MESA_BIO_EIO;
    }

    mesa_j804_gt_decode(hdr, PktOut);
    return MESA_BIO_OK;
}

static VOID MesaJ804CapNote(PMESA_J804_BACKEND B, uint32_t Step, int Rc);
static int MesaJ804SbioTransferRaw(PMESA_J804_BACKEND B, uint16_t Opcode, const uint8_t *TxPayload,
                                   size_t TxLen, uint32_t *SbioErrOut, uint8_t *RxBuf,
                                   size_t RxCap, size_t *RxLenOut);

int
MesaJ804SbioTransfer(PMESA_J804_BACKEND B, uint16_t Opcode, const uint8_t *TxPayload, size_t TxLen,
                     uint32_t *SbioErrOut, uint8_t *RxBuf, size_t RxCap, size_t *RxLenOut)
{
    uint32_t err = 0xFFFFFFFFU;
    int rc = MesaJ804SbioTransferRaw(B, Opcode, TxPayload, TxLen, &err, RxBuf, RxCap, RxLenOut);
    B->DiagLastSbioOp  = Opcode;
    B->DiagLastSbioErr = err;
    B->DiagLastSbioRc  = (uint32_t)rc;
    if (SbioErrOut != NULL)
        *SbioErrOut = err;
    return rc;
}

static int
MesaJ804SbioTransferRaw(
    _In_      PMESA_J804_BACKEND B,
    _In_      uint16_t           Opcode,
    _In_opt_  const uint8_t     *TxPayload,
    _In_      size_t             TxLen,
    _Out_opt_ uint32_t          *SbioErrOut,
    _Out_opt_ uint8_t           *RxBuf,
    _In_      size_t             RxCap,
    _Out_opt_ size_t            *RxLenOut
    )
{
    PUCHAR in_ool  = (PUCHAR)B->ArenaWin.Va + MESA_J804_ARENA_SBIO_IN_OFF;
    PUCHAR out_ool = (PUCHAR)B->ArenaWin.Va + MESA_J804_ARENA_SBIO_OUT_OFF;
    const size_t max_chunk_in  = MESA_J804_ARENA_SBIO_IN_SIZE - MESA_GT_HEADER_LEN;
    const size_t max_chunk_out = MESA_J804_ARENA_SBIO_OUT_SIZE - MESA_GT_HEADER_LEN;
    size_t sent = 0U;
    uint16_t tx_seq = 0U;
    size_t rx_total = 0U;
    size_t rx_have = 0U;
    uint16_t rx_seq = 0U;
    BOOLEAN rx_started = FALSE;
    ULONGLONG deadline;
    int rc;

    if (SbioErrOut != NULL)
        *SbioErrOut = 0xFFFFFFFFU;
    if (RxLenOut != NULL)
        *RxLenOut = 0U;

    if (!B->OolReady || TxLen > MESA_GT_MAX_TRANSACTION)
        return MESA_BIO_EINVAL;

    B->SbioWaitActive = TRUE;
    B->SbioReplyReady = FALSE;
    B->SbioGrants     = 0U;

    /* Send request chunks (first chunk + wait for 0xFE grants if multi-chunk). */
    do {
        mesa_j804_gt_packet_t pkt;
        size_t chunk = TxLen - sent;
        uint8_t marker;

        if (chunk > max_chunk_in)
            chunk = max_chunk_in;

        pkt.version = MESA_GT_VERSION;
        pkt.total   = (uint32_t)TxLen;
        pkt.offset  = (uint32_t)sent;
        pkt.flags   = 0U;
        pkt.err     = 0U;
        pkt.opcode  = (uint32_t)Opcode;
        pkt.chunk   = (uint32_t)chunk;

        RtlFillMemory(out_ool, MESA_GT_HEADER_LEN, MESA_SBIO_POISON_OUT);
        mesa_j804_gt_encode(&pkt, in_ool);
        if (chunk > 0U && TxPayload != NULL)
            RtlCopyMemory(in_ool + MESA_GT_HEADER_LEN, TxPayload + sent, chunk);
        KeMemoryBarrier();

        marker = (sent == 0U) ? MESA_GT_MARKER_FIRST : MESA_GT_MARKER_NEXT;
        rc = MesaJ804MboxSend(B, mesa_j804_encode_sbio(Opcode, marker, tx_seq));
        if (rc != MESA_BIO_OK) {
            B->SbioWaitActive = FALSE;
            return rc;
        }

        sent += chunk;
        tx_seq++;

        if (sent < TxLen) {
            ULONG spinUs = 0U;

            deadline = MesaJ804NowMs() + MESA_J804_SBIO_TIMEOUT_MS;
            while (B->SbioGrants == 0U && !B->SbioReplyReady) {
                (void)MesaJ804PumpMailbox(B, 32U);
                if (B->SbioGrants > 0U || B->SbioReplyReady)
                    break;
                if (MesaJ804NowMs() > deadline) {
                    B->SbioWaitActive = FALSE;
                    return MESA_BIO_ETIMEDOUT;
                }
                MesaJ804WaitStep(&spinUs, 1U);
            }
            if (B->SbioReplyReady)
                break;
            B->SbioGrants--;
        }
    } while (sent < TxLen);

    /* Receive response chunks until complete or error. */
    for (;;) {
        mesa_j804_gt_packet_t pkt;
        uint8_t marker;
        ULONG spinUs = 0U;

        deadline = MesaJ804NowMs() + MESA_J804_SBIO_TIMEOUT_MS;
        while (!B->SbioReplyReady) {
            (void)MesaJ804PumpMailbox(B, 32U);
            if (B->SbioReplyReady)
                break;
            if (MesaJ804NowMs() > deadline) {
                B->SbioWaitActive = FALSE;
                return MESA_BIO_ETIMEDOUT;
            }
            MesaJ804WaitStep(&spinUs, 1U);
        }

        marker = B->SbioReplyMarker;
        B->SbioReplyReady = FALSE;

        rc = MesaJ804SbioTakeHeader(B, marker, &pkt);
        if (rc != MESA_BIO_OK) {
            B->SbioWaitActive = FALSE;
            return rc;
        }

        if (marker == MESA_GT_MARKER_ERROR) {
            RtlFillMemory(out_ool, MESA_GT_HEADER_LEN, MESA_SBIO_POISON_OUT);
            KeMemoryBarrier();
            B->SbioWaitActive = FALSE;
            if (SbioErrOut != NULL)
                *SbioErrOut = pkt.err;
            return MESA_BIO_OK;
        }

        if (pkt.opcode != (uint32_t)Opcode ||
            pkt.version != MESA_GT_VERSION ||
            pkt.total > MESA_GT_MAX_TRANSACTION ||
            pkt.chunk > max_chunk_out) {
            RtlFillMemory(out_ool, MESA_GT_HEADER_LEN, MESA_SBIO_POISON_OUT);
            KeMemoryBarrier();
            B->SbioWaitActive = FALSE;
            return MESA_BIO_EIO;
        }

        if (marker == MESA_GT_MARKER_FIRST) {
            if (rx_started || pkt.offset != 0U) {
                RtlFillMemory(out_ool, MESA_GT_HEADER_LEN, MESA_SBIO_POISON_OUT);
                B->SbioWaitActive = FALSE;
                return MESA_BIO_EIO;
            }
            rx_started = TRUE;
            rx_total   = (size_t)pkt.total;
        } else if (marker == MESA_GT_MARKER_NEXT) {
            if (!rx_started || (size_t)pkt.offset != rx_have || (size_t)pkt.total != rx_total) {
                RtlFillMemory(out_ool, MESA_GT_HEADER_LEN, MESA_SBIO_POISON_OUT);
                B->SbioWaitActive = FALSE;
                return MESA_BIO_EIO;
            }
        } else {
            RtlFillMemory(out_ool, MESA_GT_HEADER_LEN, MESA_SBIO_POISON_OUT);
            B->SbioWaitActive = FALSE;
            return MESA_BIO_EIO;
        }

        if (pkt.chunk > 0U && RxBuf != NULL && rx_have + (size_t)pkt.chunk <= RxCap) {
            RtlCopyMemory(RxBuf + rx_have, out_ool + MESA_GT_HEADER_LEN, (size_t)pkt.chunk);
        }
        rx_have += (size_t)pkt.chunk;

        /* Repoison header before sending next request or completing. */
        RtlFillMemory(out_ool, MESA_GT_HEADER_LEN, MESA_SBIO_POISON_OUT);
        KeMemoryBarrier();

        if (pkt.err != 0U) {
            B->SbioWaitActive = FALSE;
            if (SbioErrOut != NULL)
                *SbioErrOut = pkt.err;
            if (RxLenOut != NULL)
                *RxLenOut = (RxBuf != NULL && rx_have <= RxCap) ? rx_have : 0U;
            return MESA_BIO_OK;
        }

        if (rx_have >= rx_total) {
            /* Send final 0xFE ack so enclave releases its transfer state if multi-chunk. */
            B->SbioWaitActive = FALSE;
            if (SbioErrOut != NULL)
                *SbioErrOut = 0U;
            if (RxLenOut != NULL)
                *RxLenOut = (RxBuf != NULL && rx_have <= RxCap) ? rx_have : 0U;
            return MESA_BIO_OK;
        }

        /* Request next chunk */
        {
            mesa_j804_gt_packet_t next_req;
            next_req.version = MESA_GT_VERSION;
            next_req.total   = (uint32_t)rx_total;
            next_req.offset  = (uint32_t)rx_have;
            next_req.flags   = 0U;
            next_req.err     = 0U;
            next_req.opcode  = (uint32_t)Opcode;
            next_req.chunk   = 0U;
            mesa_j804_gt_encode(&next_req, in_ool);
            KeMemoryBarrier();

            rx_seq++;
            rc = MesaJ804MboxSend(B, mesa_j804_encode_sbio(Opcode, MESA_GT_MARKER_REQUEST, rx_seq));
            if (rc != MESA_BIO_OK) {
                B->SbioWaitActive = FALSE;
                return rc;
            }
        }
    }
}

int
MesaJ804SbioCallOk(PMESA_J804_BACKEND B, uint16_t Opcode,
                   const uint8_t *Tx, size_t TxLen,
                   uint8_t *Rx, size_t RxCap, size_t *RxLenOut)
{
    uint32_t err = 0xFFFFFFFFU;
    int rc = MesaJ804SbioTransfer(B, Opcode, Tx, TxLen, &err, Rx, RxCap, RxLenOut);
    if (rc != MESA_BIO_OK)
        return rc;
    return ((err & 0xFFFFU) == MESA_SBIO_STATUS_OK) ? MESA_BIO_OK : MESA_BIO_EIO;
}

/* ------------------------------------------------------------------ */
/* SCRD & SKS exchanges                                                */
/* ------------------------------------------------------------------ */

int
MesaJ804ScrdCall(PMESA_J804_BACKEND B, const uint8_t *Cmd, size_t CmdLen,
                 uint8_t *RxBuf, size_t RxCap, size_t *RxLenOut, int32_t *StatusOut)
{
    PUCHAR in_ool  = (PUCHAR)B->ArenaWin.Va + MESA_J804_ARENA_SCRD_IN_OFF;
    PUCHAR out_ool = (PUCHAR)B->ArenaWin.Va + MESA_J804_ARENA_SCRD_OUT_OFF;
    ULONGLONG deadline;
    int rc;

    if (RxLenOut != NULL)  *RxLenOut  = 0U;
    if (StatusOut != NULL) *StatusOut = -1;
    if (!B->OolReady || !B->EpScrd || CmdLen > MESA_J804_ARENA_SCRD_IN_SIZE)
        return MESA_BIO_EINVAL;

    RtlZeroMemory(in_ool, MESA_J804_ARENA_SCRD_IN_SIZE);
    RtlZeroMemory(out_ool, MESA_J804_ARENA_SCRD_OUT_SIZE);
    RtlCopyMemory(in_ool, Cmd, CmdLen);
    KeMemoryBarrier();

    B->ScrdWaitActive  = TRUE;
    B->ScrdWaitRequest = MESA_SCRD_REQUEST_CMD;
    B->ScrdReplyReady  = FALSE;

    rc = MesaJ804MboxSend(B, mesa_j804_encode_scrd(MESA_SCRD_REQUEST_CMD, (uint16_t)CmdLen));
    if (rc != MESA_BIO_OK) {
        B->ScrdWaitActive = FALSE;
        return rc;
    }

    {
        ULONG spinUs = 0U;

        deadline = MesaJ804NowMs() + MESA_J804_MBOX_TIMEOUT_MS;
        while (!B->ScrdReplyReady) {
            (void)MesaJ804PumpMailbox(B, 32U);
            if (B->ScrdReplyReady)
                break;
            if (MesaJ804NowMs() > deadline) {
                B->ScrdWaitActive = FALSE;
                return MESA_BIO_ETIMEDOUT;
            }
            MesaJ804WaitStep(&spinUs, 1U);
        }
    }

    B->ScrdWaitActive = FALSE;
    KeMemoryBarrier();

    if (StatusOut != NULL)
        *StatusOut = B->ScrdReply.status;
    if (B->ScrdReply.response_size > 0U && RxBuf != NULL) {
        size_t copy = (size_t)B->ScrdReply.response_size;
        if (copy > MESA_J804_ARENA_SCRD_OUT_SIZE)
            copy = MESA_J804_ARENA_SCRD_OUT_SIZE;
        if (copy > RxCap)
            copy = RxCap;
        RtlCopyMemory(RxBuf, out_ool, copy);
        if (RxLenOut != NULL)
            *RxLenOut = copy;
    }

    mesa_secure_zero(in_ool, CmdLen);
    mesa_secure_zero(out_ool, MESA_J804_ARENA_SCRD_OUT_SIZE);
    return (B->ScrdReply.status == 0) ? MESA_BIO_OK : MESA_BIO_EIO;
}

/* ------------------------------------------------------------------ */
/* Mesa V3 SPI sensor helpers                                          */
/* ------------------------------------------------------------------ */

static int
MesaJ804SensorGetStatus(PMESA_J804_BACKEND B, mesa_j804_sensor_status_t *StOut)
{
    uint8_t tx[MESA_SENSOR_STATUS_XFER_LEN];
    uint8_t rx[MESA_SENSOR_STATUS_XFER_LEN];
    int rc;

    RtlFillMemory(tx, sizeof(tx), 0xFFU);
    mesa_j804_sensor_cmd_get_status(tx);
    RtlZeroMemory(rx, sizeof(rx));

    rc = MesaJ804SpiXfer(B, tx, rx, sizeof(tx));
    if (rc != MESA_BIO_OK)
        return rc;

    mesa_j804_sensor_parse_status(rx, StOut);
    return MESA_BIO_OK;
}

static int
MesaJ804SensorCmd7(PMESA_J804_BACKEND B, void (*Builder)(uint8_t [MESA_SENSOR_CMD_LEN]))
{
    uint8_t tx[MESA_SENSOR_CMD_LEN];
    uint8_t rx[MESA_SENSOR_CMD_LEN];

    Builder(tx);
    return MesaJ804SpiXfer(B, tx, rx, sizeof(tx));
}

static int
MesaJ804SensorReadReady(PMESA_J804_BACKEND B, uint32_t Total, uint8_t *Buf, size_t Cap)
{
    uint8_t cmd[MESA_SENSOR_READ_CMD_LEN];

    if (Total == 0U || (size_t)Total > Cap)
        return MESA_BIO_EINVAL;

    mesa_j804_sensor_cmd_read(cmd, Total);
    return MesaJ804SpiXfer2(B, cmd, sizeof(cmd), Buf, (size_t)Total);
}

static int
MesaJ804SensorDrainStale(PMESA_J804_BACKEND B)
{
    ULONG i;

    for (i = 0U; i < 2U; i++) {
        mesa_j804_sensor_status_t st;
        uint32_t avail = 0U;
        uint8_t tmp[MESA_SENSOR_MAX_REPLY_LEN];

        if (MesaJ804SensorGetStatus(B, &st) != MESA_BIO_OK)
            return MESA_BIO_EIO;
        if (!mesa_j804_sensor_status_get_available(&st, &avail) || avail == 0U)
            return MESA_BIO_OK;
        if (avail > sizeof(tmp))
            return MESA_BIO_EIO;
        if (MesaJ804SensorReadReady(B, avail, tmp, sizeof(tmp)) != MESA_BIO_OK) {
            mesa_secure_zero(tmp, sizeof(tmp));
            return MESA_BIO_EIO;
        }
        mesa_secure_zero(tmp, sizeof(tmp));
    }
    return MESA_BIO_OK;
}

static int
MesaJ804SensorPollReady(PMESA_J804_BACKEND B, const uint32_t *Accepted,
                        size_t AcceptedCount, uint32_t *FoundLen)
{
    ULONGLONG deadline = MesaJ804NowMs() + 2000ULL;
    ULONG spinUs = 0U;

    for (;;) {
        mesa_j804_sensor_status_t st;
        uint32_t avail = 0U;
        size_t i;

        if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK &&
            mesa_j804_sensor_status_get_available(&st, &avail)) {
            for (i = 0U; i < AcceptedCount; i++) {
                if (avail == Accepted[i]) {
                    *FoundLen = avail;
                    return MESA_BIO_OK;
                }
            }
        }
        if (MesaJ804NowMs() >= deadline)
            break;
        MesaJ804WaitStep(&spinUs, 5U);
    }
    return MESA_BIO_ETIMEDOUT;
}

static int
MesaJ804SensorReadFrameCrc(PMESA_J804_BACKEND B, uint32_t Total,
                           size_t DataOff, uint8_t *Out, size_t OutLen)
{
    uint8_t frame[MESA_SENSOR_MAX_REPLY_LEN];
    uint32_t accepted = Total;
    uint32_t found = 0U;
    ULONG attempt;
    int rc;

    if (Total > sizeof(frame) || DataOff + OutLen + MESA_SENSOR_CRC_LEN > Total)
        return MESA_BIO_EINVAL;

    rc = MesaJ804SensorPollReady(B, &accepted, 1U, &found);
    if (rc != MESA_BIO_OK)
        return rc;

    for (attempt = 0U; attempt < 3U; attempt++) {
        if (attempt > 0U) {
            mesa_j804_sensor_status_t st;
            uint32_t avail = 0U;
            if (MesaJ804SensorGetStatus(B, &st) != MESA_BIO_OK ||
                !mesa_j804_sensor_status_get_available(&st, &avail) ||
                avail != Total) {
                break;
            }
        }
        RtlFillMemory(frame, sizeof(frame), 0xFFU);
        if (MesaJ804SensorReadReady(B, Total, frame, sizeof(frame)) == MESA_BIO_OK &&
            mesa_j804_sensor_verify_frame_crc(frame, Total)) {
            RtlCopyMemory(Out, frame + DataOff, OutLen);
            mesa_secure_zero(frame, sizeof(frame));
            return MESA_BIO_OK;
        }
    }

    mesa_secure_zero(frame, sizeof(frame));
    return MESA_BIO_EIO;
}

static int
MesaJ804SensorSendEncrypted(PMESA_J804_BACKEND B, const uint8_t *Payload, size_t Len,
                            size_t Declared, size_t Transfer)
{
    uint8_t frame[MESA_SENSOR_ENC_MAX_TRANSFER];
    int rc;

    rc = mesa_j804_sensor_build_encrypted(Payload, Len, Declared, Transfer,
                                          frame, sizeof(frame));
    if (rc != MESA_BIO_OK)
        return rc;

    rc = MesaJ804SpiXferTx(B, frame, Transfer);
    mesa_secure_zero(frame, sizeof(frame));
    return rc;
}

/* ------------------------------------------------------------------ */
/* Full J804 SEP attach + Mesa V3 sensor bring-up                      */
/* ------------------------------------------------------------------ */

static int
MesaJ804AttachSep(PMESA_J804_BACKEND B)
{
    UINT64 hvcBlocks = 0ULL;
    UINT64 hvcFlags = 0ULL;
    mesa_xart_io_ops_t io;
    int rc;

    /* 1. Query EL2 J8XART HVC and open xART store (Stage 1 RO default). */
    B->DiagSepStep = 1U;
    if (!MesaJ804HvcCall(MESA_J804_HVC_OP_INFO, 0ULL, 0ULL, &hvcBlocks, &hvcFlags) ||
        (hvcFlags & MESA_J804_HVC_INFO_DISCOVERED) == 0ULL ||
        hvcBlocks < MESA_XART_STORE_BLOCKS) {
        B->DiagHvcFlags = (uint32_t)hvcFlags;
        MesaJ804LogMsg(B, "j804: J8XART HVC info unavailable");
        return MESA_BIO_EIO;
    }
    B->DiagHvcFlags = (uint32_t)hvcFlags;

    B->DiagSepStep = 2U;
    /*
     * Windows owns the SSD (EL2 published a native window): writes go through this driver's
     * disk path, only inside the window, and only to the one disk whose GPT matches it.
     */
    B->XartNative = FALSE;
    if ((hvcFlags & MESA_J804_HVC_INFO_NATIVE_WINDOW) != 0ULL) {
        char line[200];
        (void)RtlStringCbPrintfA(line, sizeof(line),
                                 "j804: xART native window offered: valid=%u writes=%u "
                                 "first_lba=%llu blocks=%u part=%llu..%llu disk_blocks=%llu",
                                 (unsigned)B->XartWindowValid, (unsigned)B->XartWritesRequested,
                                 (unsigned long long)B->XartWindow.first_lba,
                                 B->XartWindow.blocks,
                                 (unsigned long long)B->XartWindow.part_first_lba,
                                 (unsigned long long)B->XartWindow.part_last_lba,
                                 (unsigned long long)B->XartWindow.disk_blocks);
        MesaJ804FileLog(B, line);
    }
    if (B->XartWritesRequested != 0U &&
        (hvcFlags & MESA_J804_HVC_INFO_NATIVE_WINDOW) != 0ULL && B->XartWindowValid) {
        NTSTATUS diskSt = STATUS_NOT_FOUND;
        ULONG diskTry;

        for (diskTry = 0U; diskTry < 5U; diskTry++) {
            diskSt = MesaJ804XartFindDisk(B);
            if (NT_SUCCESS(diskSt))
                break;
            MesaJ804SleepMs(100U);
        }
        if (NT_SUCCESS(diskSt)) {
            char line[160];
            B->XartNative = TRUE;
            (void)RtlStringCbPrintfA(line, sizeof(line),
                                     "j804: xART native window %u blocks at LBA %llu on %ws",
                                     B->XartWindow.blocks,
                                     (unsigned long long)B->XartWindow.first_lba,
                                     B->XartDiskPath);
            MesaJ804FileLog(B, line);
        } else {
            MesaJ804FileLog(B, "j804: xART native window: no single disk matches its GPT; "
                               "read-only");
        }
    }

    RtlZeroMemory(&io, sizeof(io));
    io.ctx                = B;
    io.read_block         = MesaJ804XartReadBlockCb;
    io.write_block        = B->XartNative ? MesaJ804XartNativeWriteBlockCb
                                          : MesaJ804XartWriteBlockCb;
    io.arm_writes         = B->XartNative ? MesaJ804XartNativeArmCb : MesaJ804XartArmWritesCb;
    io.load_owned_list    = MesaJ804LoadOwnedListCb;
    io.append_owned_entry = MesaJ804AppendOwnedEntryCb;
    io.save_previous      = MesaJ804KsSaveXartPrevious;

    rc = mesa_xart_store_open(B->XartStore, &io,
                              (uint32_t)hvcBlocks,
                              (B->XartWritesRequested != 0U &&
                               ((hvcFlags & MESA_J804_HVC_INFO_WRITE_OK) != 0ULL ||
                                B->XartNative)) ? 1 : 0,
                              (uint8_t)B->XartGuardLevel,
                              B->Handoff.win_os_uuid);
    if (rc != MESA_BIO_OK) {
        MesaJ804LogMsg(B, "j804: xART gigalocker validation failed");
        return rc;
    }
    B->DiagXartValid = B->XartStore->valid_records;

    /* 2. Build shmem table and run one-shot cold-boot (EP_BOOT) or warm-attach (EP_SHMEM). */
    B->DiagSepStep = 3U;
    {
        BOOLEAN sentShmem = FALSE;

        if ((hvcFlags & MESA_J804_HVC_INFO_SHMEM_SENT) == 0ULL &&
            InterlockedCompareExchange(&g_J804WarmShmemSent, 1, 0) == 0) {
            const uint8_t *lpol = (const uint8_t *)B->HandoffWin.Va + B->Handoff.lpol_offset;
            const uint8_t *ibot = (const uint8_t *)B->HandoffWin.Va + B->Handoff.ibot_offset;
            size_t shmem_size = mesa_j804_handoff_shmem_size(B->Handoff.flags);
            int use_cnip = mesa_j804_handoff_shmem_cnip(B->Handoff.flags);

            rc = mesa_j804_build_shmem_ex((uint8_t *)B->ArenaWin.Va + MESA_J804_ARENA_SHMEM_OFF,
                                          shmem_size,
                                          lpol, (size_t)B->Handoff.lpol_size,
                                          ibot, (size_t)B->Handoff.ibot_size,
                                          use_cnip);
            if (rc != MESA_BIO_OK)
                return rc;

            KeMemoryBarrier();
            if (B->ColdBoot) {
                mesa_j804_msg_t tz0_msg = mesa_j804_encode_boot_tz0();
                mesa_j804_msg_t img4_msg;
                mesa_j804_msg_t set_shmem_msg;
                ULONGLONG deadline;
                ULONG spinUs = 0U;

                B->BootAck1    = FALSE;
                B->BootAck2    = FALSE;
                B->BootImg4Ack = FALSE;

                rc = mesa_j804_encode_boot_img4(MESA_J804_SEPFW_DVA, &img4_msg);
                if (rc != MESA_BIO_OK)
                    return rc;
                rc = mesa_j804_encode_boot_set_shmem(
                    B->Handoff.arena_dva + MESA_J804_ARENA_SHMEM_OFF, &set_shmem_msg);
                if (rc != MESA_BIO_OK)
                    return rc;

                /*
                 * M1 cold-boot SEP handshake (Linux sep.rs attach_m1/on_boot):
                 *   TX EP_BOOT TZ0 (0x05)
                 *   RX EP_BOOT ACK1 (0x69) & ACK2 (0xD2)
                 *   TX EP_BOOT IMG4 (0x06, SEPFW_DVA >> 12) + EP_SHMEM SET_SHMEM (0x18)
                 *   RX EP_BOOT IMG4_ACK (0x6A)
                 */
                B->DiagSepStep = 4U;
                rc = MesaJ804MboxSend(B, tz0_msg);
                if (rc != MESA_BIO_OK)
                    return rc;

                deadline = MesaJ804NowMs() + 5000ULL;
                while (!B->BootAck2) {
                    (void)MesaJ804PumpMailbox(B, 32U);
                    if (B->BootAck2)
                        break;
                    if (MesaJ804NowMs() > deadline) {
                        MesaJ804LogMsg(B, "j804: cold-boot SEP timed out waiting for TZ0 ACK2");
                        return MESA_BIO_ETIMEDOUT;
                    }
                    MesaJ804WaitStep(&spinUs, 2U);
                }

                rc = MesaJ804MboxSend(B, img4_msg);
                if (rc != MESA_BIO_OK)
                    return rc;
                rc = MesaJ804MboxSend(B, set_shmem_msg);
                if (rc != MESA_BIO_OK)
                    return rc;

                spinUs = 0U;
                deadline = MesaJ804NowMs() + 5000ULL;
                while (!B->BootImg4Ack) {
                    (void)MesaJ804PumpMailbox(B, 32U);
                    if (B->BootImg4Ack)
                        break;
                    if (MesaJ804NowMs() > deadline) {
                        MesaJ804LogMsg(B, "j804: cold-boot SEP timed out waiting for IMG4 ACK");
                        return MESA_BIO_ETIMEDOUT;
                    }
                    MesaJ804WaitStep(&spinUs, 2U);
                }
                sentShmem = TRUE;
            } else {
                mesa_j804_msg_t reg_msg;

                rc = mesa_j804_encode_shmem_reg(B->Handoff.arena_dva + MESA_J804_ARENA_SHMEM_OFF,
                                                shmem_size, &reg_msg);
                if (rc != MESA_BIO_OK)
                    return rc;

                B->DiagSepStep = 4U;
                rc = MesaJ804MboxSend(B, reg_msg);
                if (rc != MESA_BIO_OK)
                    return rc;
                sentShmem = TRUE;
            }
        } else {
            (void)InterlockedExchange(&g_J804WarmShmemSent, 1);
        }

        /* 3. Phase A settle: drain initial discovery burst (deferring OP_QUERY_PROTECTED). */
        B->DiagSepStep = 5U;
        {
            ULONGLONG start = MesaJ804NowMs();
            ULONGLONG deadline = start + (sentShmem ? (B->ColdBoot ? 5000ULL : 2500ULL) : 100ULL);
            ULONGLONG lastRx = start;
            ULONG rxTotal = 0U;
            ULONG spinUs = 0U;

            while (MesaJ804NowMs() < deadline) {
                ULONG rx = MesaJ804PumpMailbox(B, 64U);
                if (rx > 0U) {
                    rxTotal += rx;
                    lastRx = MesaJ804NowMs();
                    spinUs = 0U;
                }
                if (B->HasDeferredXarmQuery && B->EpControl &&
                    (MesaJ804NowMs() - lastRx) >= 20ULL) {
                    break;
                }
                if ((B->EpXarm || B->HasDeferredXarmQuery) &&
                    (MesaJ804NowMs() - lastRx) >= 60ULL) {
                    break;
                }
                if (!B->ColdBoot) {
                    /*
                     * On T6030/J514s, iBoot already booted SEP before Aura handed
                     * off, so SEP may emit only a brief burst (without re-sending
                     * EP_XARM discovery) or stay silent until Control NOP + xARM
                     * OOL registration. Once an initial burst settles (60 ms) or
                     * 200 ms passes with no messages, let ControlRpc(NOP) below
                     * act as the synchronous barrier (with its own 2 s timeout).
                     */
                    if (rxTotal > 0U && (MesaJ804NowMs() - lastRx) >= 60ULL) {
                        break;
                    }
                    if (rxTotal == 0U && (MesaJ804NowMs() - start) >= 200ULL) {
                        break;
                    }
                } else if (B->EpControl && rxTotal > 0U && (MesaJ804NowMs() - lastRx) >= 150ULL) {
                    break;
                }
                MesaJ804WaitStep(&spinUs, 5U);
            }
            B->DiagPhaseAMs = (uint32_t)(MesaJ804NowMs() - start);
            B->DiagPhaseARx = (uint32_t)rxTotal;

            /* Probe Control NOP to confirm SEP Control endpoint is responsive. */
            B->DiagSepStep = 6U;
            if (MesaJ804ControlRpc(B, MESA_SEP_CTRL_OP_NOP, 0U, 0U, NULL) != MESA_BIO_OK) {
                MesaJ804LogMsg(B, "j804: SEP Control NOP failed");
                return MESA_BIO_EIO;
            }
            B->EpControl = TRUE;
        }

        /* 4. Register xARM OOL buffers FIRST, then release deferred OP_QUERY_PROTECTED. */
        B->DiagSepStep = 7U;
        rc = MesaJ804RegisterOolPair(B, MESA_SEP_EP_XARM,
                                     MESA_J804_ARENA_XARM_IN_OFF, MESA_J804_ARENA_XARM_IN_SIZE,
                                     MESA_J804_ARENA_XARM_OUT_OFF, MESA_J804_ARENA_XARM_OUT_SIZE,
                                     0U, 0U);
        if (rc != MESA_BIO_OK) return rc;
        B->XarmOolReady = TRUE;
        B->EpXarm       = TRUE;

        if (B->HasDeferredXarmQuery) {
            mesa_j804_xarm_reply_t rep;
            RtlZeroMemory(&rep, sizeof(rep));
            rep.tag     = B->DeferredXarmQueryTag;
            rep.status  = MESA_XARM_STATUS_OK;
            rep.args[0] = (uint8_t)(B->XartStore->protected_data ? 1U : 0U);
            B->HasDeferredXarmQuery = FALSE;
            B->DiagXarmServed++;
            rc = MesaJ804MboxSend(B, mesa_j804_encode_xarm_reply(&rep));
            if (rc != MESA_BIO_OK) return rc;
        }

        /* 5. Phase B exchange settle: service xARM requests until SBIO/SKS/SCRD advertise. */
        B->DiagSepStep = 8U;
        {
            ULONGLONG start = MesaJ804NowMs();
            ULONGLONG deadline = start + (sentShmem ? 4000ULL : 100ULL);
            ULONGLONG lastRx = start;
            ULONG rxTotal = 0U;
            ULONG spinUs = 0U;

            while (MesaJ804NowMs() < deadline) {
                ULONG rx = MesaJ804PumpMailbox(B, 64U);
                if (rx > 0U) {
                    rxTotal += rx;
                    lastRx = MesaJ804NowMs();
                    spinUs = 0U;
                }
                if (B->EpSbio && B->EpSks && B->EpScrd &&
                    (MesaJ804NowMs() - lastRx) >= 60ULL)
                    break;
                if (B->EpSbio && (MesaJ804NowMs() - lastRx) >= 250ULL)
                    break;
                MesaJ804WaitStep(&spinUs, 5U);
            }
            B->DiagPhaseBMs = (uint32_t)(MesaJ804NowMs() - start);
            B->DiagPhaseBRx = (uint32_t)rxTotal;
        }
    }

    /* 6. Register OOL DMA pairs for SBIO, SKS, and SCRD. */
    B->DiagSepStep = 9U;
    rc = MesaJ804RegisterOolPair(B, MESA_SEP_EP_SBIO,
                                 MESA_J804_ARENA_SBIO_IN_OFF, MESA_J804_ARENA_SBIO_IN_SIZE,
                                 MESA_J804_ARENA_SBIO_OUT_OFF, MESA_J804_ARENA_SBIO_OUT_SIZE,
                                 MESA_SBIO_POISON_IN, MESA_SBIO_POISON_OUT);
    if (rc != MESA_BIO_OK) return rc;

    rc = MesaJ804RegisterOolPair(B, MESA_SEP_EP_SKS,
                                 MESA_J804_ARENA_SKS_IN_OFF, MESA_J804_ARENA_SKS_IN_SIZE,
                                 MESA_J804_ARENA_SKS_OUT_OFF, MESA_J804_ARENA_SKS_OUT_SIZE,
                                 0U, 0U);
    if (rc != MESA_BIO_OK) return rc;

    rc = MesaJ804RegisterOolPair(B, MESA_SEP_EP_SCRD,
                                 MESA_J804_ARENA_SCRD_IN_OFF, MESA_J804_ARENA_SCRD_IN_SIZE,
                                 MESA_J804_ARENA_SCRD_OUT_OFF, MESA_J804_ARENA_SCRD_OUT_SIZE,
                                 0U, 0U);
    if (rc != MESA_BIO_OK) return rc;

    B->OolReady    = TRUE;
    B->SepAttached = TRUE;
    B->EpSbio      = TRUE;
    B->EpSks       = TRUE;
    B->EpScrd      = TRUE;

    /* Pump any remaining xARM requests before SBIO INIT_COMM without a 15.6 ms tick sleep. */
    {
        ULONG k;
        for (k = 0U; k < 20U; k++) {
            (void)MesaJ804PumpMailbox(B, 64U);
            KeStallExecutionProcessor(50U);
        }
        (void)MesaJ804PumpMailbox(B, 64U);
    }

    /*
     * 7. Initialize SBIO communication (Linux sbio.rs enable_sbio):
     *    - V3 (!IsR3, nonce-session): send u32(6)
     *    - Sepos13 (M1 / pre-26.3 M2 Pro/Max): send u32(1)
     *    - R3 Variant5 (M2-M4 R3 on 26.3+): omit
     */
    B->DiagSepStep = 10U;
    if (!B->IsR3 || B->Sepos13) {
        uint8_t init_word[4];
        uint32_t word = (!B->IsR3) ? MESA_SBIO_INIT_COMM_NONCE_V3
                                   : MESA_SBIO_INIT_COMM_SEPOS13;
        mesa_le32_write(init_word, word);
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_INIT_COMM, init_word, sizeof(init_word),
                                B->TransferBuf, B->TransferBufSize, NULL);
        if (rc != MESA_BIO_OK) {
            MesaJ804LogMsg(B, "j804: SBIO INIT_COMM failed");
            return rc;
        }
        B->SbioReady = TRUE;
    } else {
        B->SbioReady = TRUE;
    }

    /* 8. Initialize SCRD endpoint (best-effort; needed for authenticated verify/enrol). */
    B->DiagSepStep = 11U;
    {
        uint8_t scrd_cmd[MESA_SCRD_MAX_CMD_LEN];
        size_t scrd_len = mesa_j804_scrd_build_init(scrd_cmd);
        if (MesaJ804ScrdCall(B, scrd_cmd, scrd_len, NULL, 0U, NULL, NULL) == MESA_BIO_OK)
            B->ScrdReady = TRUE;
    }

    B->DiagSepStep = 12U;
    return MESA_BIO_OK;
}

static int
MesaJ804WakeAndPatchSensor(PMESA_J804_BACKEND B)
{
    static const ULONG kWakeDelays[4] = { 0U, 3U, 10U, 50U };
    mesa_j804_sensor_status_t st;
    uint16_t ident = 0U;
    uint8_t platform_id[12];
    uint8_t serial[MESA_SENSOR_SERIAL_LEN];
    uint8_t nonce[MESA_SENSOR_NONCE_LEN];
    uint8_t share[MESA_SENSOR_SESSION_SHARE_LEN];
    uint8_t chal[MESA_SENSOR_CHALLENGE_LEN];
    uint8_t framed[MESA_SENSOR_FRAME_HDR_LEN + MESA_SENSOR_CHALLENGE_LEN];
    size_t framed_len = 0U;
    size_t rx_len = 0U;
    uint32_t sbio_err = 0U;
    BOOLEAN held;
    ULONG i;
    int rc;

    B->DiagSepStep = 20U;
    MesaJ804SpiInit(B);
    MesaJ804PowerCycleSensor(B);

    for (i = 0U; i < 4U; i++) {
        if (kWakeDelays[i] > 0U)
            MesaJ804SleepMs(kWakeDelays[i]);
        if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK &&
            mesa_j804_sensor_status_get_ident(&st, &ident)) {
            break;
        }
    }
    if (ident == 0U) {
        MesaJ804LogMsg(B, "j804: Mesa sensor did not report identifier after power cycle");
        B->SensorState = MESA_BIO_SENSOR_FAILURE;
        return MESA_BIO_EIO;
    }

    /* Sensor registration: V3 identifies + clears if held; R3 clears if held else registers id. */
    B->DiagSepStep = 21U;
    held = B->SensorHeld;
    if (!B->IsR3) {
        rc = MesaJ804ReadPlatformSerial(B, platform_id);
        if (rc != MESA_BIO_OK) {
            MesaJ804LogMsg(B, "j804: SMBIOS platform serial unavailable");
            B->SensorState = MESA_BIO_SENSOR_NOT_CALIBRATED;
            return rc;
        }
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_PLATFORM_IDENTITY,
                                platform_id, sizeof(platform_id), NULL, 0U, NULL);
        mesa_secure_zero(platform_id, sizeof(platform_id));
        /* Held from submission on: a lost reply does not mean the enclave ignored it. */
        B->SensorHeld = TRUE;
        if (rc != MESA_BIO_OK)
            return rc;

        {
            uint8_t id_le[2];
            mesa_le16_write(id_le, ident);
            rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_REGISTER_SENSOR,
                                    id_le, sizeof(id_le), NULL, 0U, NULL);
            if (rc != MESA_BIO_OK)
                return rc;
        }

        if (held) {
            rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_CLEAR_STATE, NULL, 0U, NULL, 0U, NULL);
            if (rc != MESA_BIO_OK)
                return rc;
        }
    } else {
        if (held) {
            rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_CLEAR_STATE, NULL, 0U, NULL, 0U, NULL);
            if (rc != MESA_BIO_OK)
                return rc;
        } else if (B->Sepos13) {
            /* Sepos13 (M1 / pre-26.3 M2 Pro/Max): starts at REGISTER_SERIAL (0x17);
             * REGISTER_SENSOR (0x80) returns 0x16 on 13.5 firmware. */
            B->SensorHeld = TRUE;
        } else {
            uint8_t id_le[2];
            mesa_le16_write(id_le, ident);
            B->SensorHeld = TRUE;
            rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_REGISTER_SENSOR,
                                    id_le, sizeof(id_le), NULL, 0U, NULL);
            if (rc != MESA_BIO_OK)
                return rc;
        }
    }

    /* Read SPI sensor serial (0x70); V3 also reads session nonce (0x35). */
    B->DiagSepStep = 22U;
    rc = MesaJ804SensorDrainStale(B);
    if (rc != MESA_BIO_OK) return rc;
    rc = MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_get_serial);
    if (rc != MESA_BIO_OK) return rc;
    rc = MesaJ804SensorReadFrameCrc(B, MESA_SENSOR_SERIAL_REPLY_LEN,
                                    MESA_SENSOR_REPLY_DATA_OFFSET,
                                    serial, sizeof(serial));
    if (rc != MESA_BIO_OK) return rc;

    if (!B->IsR3) {
        rc = MesaJ804SensorDrainStale(B);
        if (rc != MESA_BIO_OK) return rc;
        rc = MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_get_nonce);
        if (rc != MESA_BIO_OK) return rc;
        rc = MesaJ804SensorReadFrameCrc(B, MESA_SENSOR_NONCE_REPLY_LEN,
                                        MESA_SENSOR_REPLY_DATA_OFFSET,
                                        nonce, sizeof(nonce));
        if (rc != MESA_BIO_OK) return rc;
    }

    /* REGISTER_SERIAL (0x17); if 0x16 stale registration, CLEAR_STATE + re-register once. */
    B->DiagSepStep = 23U;
    rc = MesaJ804SbioTransfer(B, MESA_SBIO_OP_REGISTER_SERIAL,
                              serial, sizeof(serial), &sbio_err, NULL, 0U, NULL);
    if (rc == MESA_BIO_OK && (sbio_err & 0xFFFFU) == MESA_SBIO_STATUS_REFUSED_16) {
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_CLEAR_STATE, NULL, 0U, NULL, 0U, NULL);
        rc = MesaJ804SbioTransfer(B, MESA_SBIO_OP_REGISTER_SERIAL,
                                  serial, sizeof(serial), &sbio_err, NULL, 0U, NULL);
    }
    mesa_secure_zero(serial, sizeof(serial));
    if (rc != MESA_BIO_OK || (sbio_err & 0xFFFFU) != MESA_SBIO_STATUS_OK) {
        if (!B->IsR3)
            mesa_secure_zero(nonce, sizeof(nonce));
        return MESA_BIO_EIO;
    }

    if (!B->IsR3) {
        /* SENSOR_NONCE (0x81) */
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_SENSOR_NONCE,
                                nonce, sizeof(nonce), NULL, 0U, NULL);
        mesa_secure_zero(nonce, sizeof(nonce));
        if (rc != MESA_BIO_OK)
            return rc;

        /* SENSOR_ROOT_KEY (0x86) loaded at runtime from aurora-firmware\apple\msrk-<board>.bin */
        B->DiagSepStep = 24U;
        if (!B->SensorKeyLoaded) {
            PVOID msrkBuf = NULL;
            SIZE_T msrkLen = 0U;

            if (!NT_SUCCESS(MesaJ804LoadBoardFirmware(B, L"msrk", &msrkBuf, &msrkLen))) {
                MesaJ804LogMsg(B, "j804: msrk-<board>.bin not found; sensor not calibrated");
                B->SensorState = MESA_BIO_SENSOR_NOT_CALIBRATED;
                return MESA_BIO_ENOENT;
            }
            rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_SENSOR_ROOT_KEY,
                                    (const uint8_t *)msrkBuf, (size_t)msrkLen, NULL, 0U, NULL);
            mesa_secure_zero(msrkBuf, msrkLen);
            ExFreePoolWithTag(msrkBuf, MESA_J804_POOL_TAG);
            if (rc != MESA_BIO_OK)
                return rc;
            B->SensorKeyLoaded = TRUE;
        }
    }

    /* SESSION_SHARE (0x15) -> SPI 0x72 -> SESSION_COMMIT (0x16) */
    B->DiagSepStep = 25U;
    {
        uint8_t mode_le[4];
        mesa_le32_write(mode_le, MESA_SBIO_SESSION_MODE_V3);
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_SESSION_SHARE,
                                mode_le, sizeof(mode_le),
                                B->TransferBuf, B->TransferBufSize, &rx_len);
        if (rc != MESA_BIO_OK || rx_len < sizeof(share)) {
            if (rx_len > 0U)
                mesa_secure_zero(B->TransferBuf, rx_len);
            return MESA_BIO_EIO;
        }
        RtlCopyMemory(share, B->TransferBuf, sizeof(share));
        mesa_secure_zero(B->TransferBuf, rx_len);

        rc = MesaJ804SensorDrainStale(B);
        if (rc != MESA_BIO_OK) return rc;
        rc = mesa_j804_sensor_build_framed(MESA_SENSOR_TYPE_SESSION,
                                           share, sizeof(share),
                                           framed, sizeof(framed), &framed_len);
        if (rc != MESA_BIO_OK) return rc;
        rc = MesaJ804SpiXferTx(B, framed, framed_len);
        mesa_secure_zero(framed, sizeof(framed));
        if (rc != MESA_BIO_OK) return rc;

        rc = MesaJ804SensorReadFrameCrc(B, MESA_SENSOR_SESSION_REPLY_LEN,
                                        MESA_SENSOR_REPLY_DATA_OFFSET,
                                        share, sizeof(share));
        if (rc != MESA_BIO_OK) return rc;

        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_COMMIT_SESSION,
                                share, sizeof(share), NULL, 0U, NULL);
        mesa_secure_zero(share, sizeof(share));
        if (rc != MESA_BIO_OK) return rc;
    }

    /* SEQUENCE_CHALLENGE (0x42) -> SPI 0x73 -> SEQUENCE_COMMIT (0x18) */
    B->DiagSepStep = 26U;
    {
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_CHALLENGE, NULL, 0U,
                                B->TransferBuf, B->TransferBufSize, &rx_len);
        if (rc != MESA_BIO_OK || rx_len < sizeof(chal)) {
            if (rx_len > 0U)
                mesa_secure_zero(B->TransferBuf, rx_len);
            return MESA_BIO_EIO;
        }
        RtlCopyMemory(chal, B->TransferBuf, sizeof(chal));
        mesa_secure_zero(B->TransferBuf, rx_len);

        rc = MesaJ804SensorDrainStale(B);
        if (rc != MESA_BIO_OK) return rc;
        rc = mesa_j804_sensor_build_framed(MESA_SENSOR_TYPE_SEQUENCE,
                                           chal, sizeof(chal),
                                           framed, sizeof(framed), &framed_len);
        if (rc != MESA_BIO_OK) return rc;
        rc = MesaJ804SpiXferTx(B, framed, framed_len);
        mesa_secure_zero(framed, sizeof(framed));
        if (rc != MESA_BIO_OK) return rc;

        rc = MesaJ804SensorReadFrameCrc(B, MESA_SENSOR_CHALLENGE_REPLY_LEN,
                                        MESA_SENSOR_REPLY_DATA_OFFSET,
                                        chal, sizeof(chal));
        if (rc != MESA_BIO_OK) return rc;

        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_COMMIT_CHALLENGE,
                                chal, sizeof(chal), NULL, 0U, NULL);
        mesa_secure_zero(chal, sizeof(chal));
        if (rc != MESA_BIO_OK) return rc;
    }

    /* FETCH_PATCH (0x5F) -> SETUP_PATCH_ENABLE (0x60) -> TX-only upload -> poll 0x29 */
    B->DiagSepStep = 27U;
    {
        uint8_t subtype_le[2];
        BOOLEAN patched = FALSE;
        uint32_t patch_err = 0xFFFFFFFFU;

        mesa_le16_write(subtype_le, MESA_SBIO_PATCH_SUBTYPE_V3);
        rc = MesaJ804SbioTransfer(B, MESA_SBIO_OP_FETCH_PATCH,
                                  subtype_le, sizeof(subtype_le),
                                  &patch_err,
                                  B->TransferBuf, B->TransferBufSize, &rx_len);
        if (rc != MESA_BIO_OK)
            return rc;
        if ((patch_err & 0xFFFFU) != MESA_SBIO_STATUS_OK || rx_len == 0U)
            return MESA_BIO_EIO;

        rc = MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_setup_patch);
        if (rc != MESA_BIO_OK) return rc;
        {
            ULONGLONG deadline = MesaJ804NowMs() + 300ULL;
            ULONG spinUs = 0U;
            for (;;) {
                if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK &&
                    st.state == MESA_SENSOR_STATE_IDLE) {
                    break;
                }
                if (MesaJ804NowMs() >= deadline)
                    break;
                MesaJ804WaitStep(&spinUs, 5U);
            }
        }

        rc = MesaJ804SpiXferTx(B, B->TransferBuf, rx_len);
        mesa_secure_zero(B->TransferBuf, rx_len);
        if (rc != MESA_BIO_OK) return rc;

        {
            ULONGLONG deadline = MesaJ804NowMs() + 1000ULL;
            ULONG spinUs = 0U;
            for (;;) {
                if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK &&
                    mesa_j804_sensor_status_patch_ack(&st) == MESA_SENSOR_PATCH_ACCEPTED) {
                    patched = TRUE;
                    break;
                }
                if (MesaJ804NowMs() >= deadline)
                    break;
                MesaJ804WaitStep(&spinUs, 5U);
            }
        }
        if (!patched) {
            MesaJ804LogMsg(B, "j804: sensor did not acknowledge patch");
            return MESA_BIO_EIO;
        }
    }

    return MESA_BIO_OK;
}

static int
MesaJ804ApplySensorParams(PMESA_J804_BACKEND B)
{
    uint8_t zero4[4] = { 0U, 0U, 0U, 0U };
    size_t cov_len = 0U, op_len = 0U, tr_len = 0U;
    int rc;

    /* COVERAGE_PARAMS (0x5D), OPERATION_PARAMS (0x5C), TRANSPARENT_CHANNEL (0x6A) */
    B->DiagSepStep = 28U;
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_COVERAGE_PARAMS, zero4, sizeof(zero4),
                            B->TransferBuf, B->TransferBufSize, &cov_len);
    if (rc != MESA_BIO_OK) return rc;
    rc = MesaJ804SensorSendEncrypted(B, B->TransferBuf, cov_len,
                                     MESA_SENSOR_GEOM_COVERAGE_DEC,
                                     MESA_SENSOR_GEOM_COVERAGE_XFER);
    mesa_secure_zero(B->TransferBuf, cov_len);
    if (rc != MESA_BIO_OK) return rc;

    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_OPERATION_PARAMS, zero4, sizeof(zero4),
                            B->TransferBuf, B->TransferBufSize, &op_len);
    if (rc != MESA_BIO_OK) return rc;
    rc = MesaJ804SensorSendEncrypted(B, B->TransferBuf, op_len,
                                     MESA_SENSOR_GEOM_OP_DEC,
                                     MESA_SENSOR_GEOM_OP_XFER);
    mesa_secure_zero(B->TransferBuf, op_len);
    if (rc != MESA_BIO_OK) return rc;

    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_TRANSPARENT_CHAN, NULL, 0U,
                            B->TransferBuf, B->TransferBufSize, &tr_len);
    if (rc != MESA_BIO_OK) return rc;
    if (tr_len > 0U) {
        if (tr_len <= MESA_SENSOR_GEOM_TRANSP_DEC - MESA_SENSOR_ENC_OVERHEAD) {
            rc = MesaJ804SensorSendEncrypted(B, B->TransferBuf, tr_len,
                                             MESA_SENSOR_GEOM_TRANSP_DEC,
                                             MESA_SENSOR_GEOM_TRANSP_XFER);
        } else if (tr_len <= MESA_SENSOR_GEOM_TRANSP_XFER - MESA_SENSOR_ENC_OVERHEAD) {
            rc = MesaJ804SensorSendEncrypted(B, B->TransferBuf, tr_len,
                                             MESA_SENSOR_GEOM_TRANSP_XFER,
                                             MESA_SENSOR_GEOM_TRANSP_XFER);
        } else if (tr_len == MESA_SENSOR_GEOM_TRANSP_XFER &&
                   B->TransferBuf[0] == 0x80U) {
            rc = MesaJ804SpiXferTx(B, B->TransferBuf, tr_len);
        } else {
            rc = MESA_BIO_EINVAL;
        }
        mesa_secure_zero(B->TransferBuf, tr_len);
        if (rc != MESA_BIO_OK) return rc;
    }

    return MESA_BIO_OK;
}

static int
MesaJ804CalibrateSensor(PMESA_J804_BACKEND B)
{
    static const uint32_t kModLens[2] = {
        MESA_SENSOR_MODULE_REPLY_LEN0, MESA_SENSOR_MODULE_REPLY_LEN1
    };
    uint32_t found = 0U;
    uint8_t mod_rx[MESA_SENSOR_MAX_REPLY_LEN];
    size_t rx_len = 0U;
    PVOID calBuf = NULL;
    SIZE_T calLen = 0U;
    uint8_t *payload = NULL;
    int rc;

    /* MODULE_CHALLENGE (0x31) -> SPI 0x55 -> read 0x4B/0x4F -> MODULE_COMMIT (0x32) */
    B->DiagSepStep = 29U;
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_MODULE_CHALLENGE, NULL, 0U,
                            B->TransferBuf, B->TransferBufSize, &rx_len);
    if (rc != MESA_BIO_OK || rx_len == 0U)
        return MESA_BIO_EIO;

    (void)MesaJ804SensorDrainStale(B);
    rc = MesaJ804SensorSendEncrypted(B, B->TransferBuf, rx_len,
                                     MESA_SENSOR_GEOM_MODCHAL_DEC,
                                     MESA_SENSOR_GEOM_MODCHAL_XFER);
    mesa_secure_zero(B->TransferBuf, rx_len);
    if (rc != MESA_BIO_OK) return rc;

    rc = MesaJ804SensorPollReady(B, kModLens, 2U, &found);
    if (rc != MESA_BIO_OK) return rc;

    RtlFillMemory(mod_rx, sizeof(mod_rx), 0xFFU);
    rc = MesaJ804SensorReadReady(B, found, mod_rx, sizeof(mod_rx));
    if (rc != MESA_BIO_OK || found <= MESA_SENSOR_MODULE_REPLY_ADJUST) {
        mesa_secure_zero(mod_rx, sizeof(mod_rx));
        return MESA_BIO_EIO;
    }

    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_MODULE_COMMIT,
                            mod_rx + MESA_SENSOR_REPLY_DATA_OFFSET,
                            (size_t)(found - MESA_SENSOR_MODULE_REPLY_ADJUST),
                            NULL, 0U, NULL);
    mesa_secure_zero(mod_rx, sizeof(mod_rx));
    if (rc != MESA_BIO_OK) return rc;

    /* LOAD_CALIBRATION (0x5B, source=3 on R3 / 6 on V3) from aurora-firmware\apple\mesacal-<board>.bin */
    B->DiagSepStep = 30U;
    if (!NT_SUCCESS(MesaJ804LoadBoardFirmware(B, L"mesacal", &calBuf, &calLen))) {
        MesaJ804LogMsg(B, "j804: mesacal-<board>.bin not found; sensor not calibrated");
        B->SensorState = MESA_BIO_SENSOR_NOT_CALIBRATED;
        return MESA_BIO_ENOENT;
    }
    payload = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                         calLen + 4U, MESA_J804_POOL_TAG);
    if (payload == NULL) {
        mesa_secure_zero(calBuf, calLen);
        ExFreePoolWithTag(calBuf, MESA_J804_POOL_TAG);
        return MESA_BIO_EIO;
    }
    mesa_le32_write(payload, B->IsR3 ? MESA_SBIO_CALIB_SOURCE_R3 : MESA_SBIO_CALIB_SOURCE_V3);
    RtlCopyMemory(payload + 4U, calBuf, calLen);
    mesa_secure_zero(calBuf, calLen);
    ExFreePoolWithTag(calBuf, MESA_J804_POOL_TAG);

    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_LOAD_CALIBRATION,
                            payload, (size_t)(calLen + 4U), NULL, 0U, NULL);
    mesa_secure_zero(payload, calLen + 4U);
    ExFreePoolWithTag(payload, MESA_J804_POOL_TAG);
    if (rc != MESA_BIO_OK)
        return rc;

    (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_DIAGNOSTICS, NULL, 0U, NULL, 0U, NULL);
    B->Calibrated = TRUE;
    return MESA_BIO_OK;
}

static int
MesaJ804BringupSensorOnce(PMESA_J804_BACKEND B)
{
    int rc;

    rc = MesaJ804WakeAndPatchSensor(B);
    if (rc != MESA_BIO_OK)
        return rc;

    if (!B->IsR3) {
        /* V3 (nonce-session): apply encrypted params before first-time calibration. */
        rc = MesaJ804ApplySensorParams(B);
        if (rc != MESA_BIO_OK)
            return rc;
        if (!B->Calibrated) {
            rc = MesaJ804CalibrateSensor(B);
            if (rc != MESA_BIO_OK)
                return rc;
        }
    } else {
        /* R3 (!nonce-session, Linux bring_sensor_online): calibrate first, then re-wake
         * and apply encrypted params. */
        if (!B->Calibrated) {
            rc = MesaJ804CalibrateSensor(B);
            if (rc != MESA_BIO_OK)
                return rc;
            rc = MesaJ804WakeAndPatchSensor(B);
            if (rc != MESA_BIO_OK)
                return rc;
        }
        rc = MesaJ804ApplySensorParams(B);
        if (rc != MESA_BIO_OK)
            return rc;
    }

    /* DIAGNOSTICS (0x63), COMPLETE_INIT (0x01, {1,1}), UPDATE_DEVICE_LIST (0x7B), MATCH_POLICY (0x1F) */
    (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_DIAGNOSTICS, NULL, 0U, NULL, 0U, NULL);
    {
        uint8_t complete_body[8];
        mesa_le32_write(complete_body + 0U, 1U);
        mesa_le32_write(complete_body + 4U, 1U);
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_COMPLETE_INIT,
                                complete_body, sizeof(complete_body), NULL, 0U, NULL);
        if (rc != MESA_BIO_OK) return rc;
    }

    (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_UPDATE_DEV_LIST, NULL, 0U, NULL, 0U, NULL);
    (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_MATCH_POLICY, NULL, 0U, NULL, 0U, NULL);

    B->SensorReady = TRUE;
    B->SensorState = MESA_BIO_SENSOR_READY;
    B->LastBringupMs = MesaJ804NowMs();
    MesaJ804LogMsg(B, B->IsR3 ? "j804: Mesa R3 sensor calibrated and ready"
                              : "j804: Mesa V3 sensor calibrated and ready");
    return MESA_BIO_OK;
}

/*
 * The enclave keeps a sensor registration across this device's restarts and driver updates
 * within one boot, while SensorHeld lives in the device instance. A new instance then skips
 * CLEAR_STATE and the enclave refuses REGISTER_SERIAL/SESSION_SHARE (step 23/25). The first
 * registration sets SensorHeld, so a second bring-up clears the earlier registration first.
 */
static int
MesaJ804BringupSensor(PMESA_J804_BACKEND B)
{
    BOOLEAN heldBefore = B->SensorHeld;
    int rc = MesaJ804BringupSensorOnce(B);

    if (rc != MESA_BIO_OK && !heldBefore && B->SensorHeld &&
        (B->DiagSepStep == 23U || B->DiagSepStep == 25U)) {
        MesaJ804LogMsg(B, "j804: sensor registration refused after a fresh registration; clearing "
                          "the enclave's earlier registration and bringing the sensor up again");
        rc = MesaJ804BringupSensorOnce(B);
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* Enclave identity <-> WBDI slot mirror helpers                       */
/* ------------------------------------------------------------------ */

static int
MesaJ804RefreshSlots(PMESA_J804_BACKEND B)
{
    mesa_j804_identity_v1_t ids[MESA_BIO_MAX_SLOTS];
    size_t rx_len = 0U;
    size_t count = 0U;
    int rc;

    if (!B->SbioReady)
        return MESA_BIO_EIO;

    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_LIST_IDENTITIES, NULL, 0U,
                            B->TransferBuf, B->TransferBufSize, &rx_len);
    if (rc != MESA_BIO_OK)
        return rc;

    rc = mesa_j804_sbio_parse_identities(B->TransferBuf, rx_len,
                                         MESA_SBIO_USER_ID_DEFAULT,
                                         ids, MESA_BIO_MAX_SLOTS, &count);
    mesa_secure_zero(B->TransferBuf, rx_len);
    if (rc != MESA_BIO_OK)
        return rc;

    /*
     * Keep each enclave identity in the slot it already has (the Windows index
     * refers to slots); drop identities no longer listed; put new ones in the
     * lowest free slot. List order alone is not stable across enrolments.
     */
    {
        MESA_J804_SLOT_MAP next[MESA_BIO_MAX_SLOTS];
        size_t s2, j;

        RtlZeroMemory(next, sizeof(next));
        for (s2 = 0U; s2 < MESA_BIO_MAX_SLOTS; s2++) {
            if (!B->SlotMap[s2].Valid)
                continue;
            for (j = 0U; j < count; j++) {
                if (RtlCompareMemory(B->SlotMap[s2].Uuid, ids[j].uuid, 16U) == 16U) {
                    next[s2] = B->SlotMap[s2];
                    break;
                }
            }
        }
        for (j = 0U; j < count; j++) {
            BOOLEAN known = FALSE;
            for (s2 = 0U; s2 < MESA_BIO_MAX_SLOTS && !known; s2++)
                known = next[s2].Valid &&
                        RtlCompareMemory(next[s2].Uuid, ids[j].uuid, 16U) == 16U;
            for (s2 = 0U; s2 < MESA_BIO_MAX_SLOTS && !known; s2++) {
                if (!next[s2].Valid) {
                    next[s2].Valid = TRUE;
                    RtlCopyMemory(next[s2].Uuid, ids[j].uuid, 16U);
                    known = TRUE;
                }
            }
        }
        RtlCopyMemory(B->SlotMap, next, sizeof(next));
        mesa_secure_zero(next, sizeof(next));
    }
    mesa_secure_zero(ids, sizeof(ids));
    return MESA_BIO_OK;
}

static uint8_t
MesaJ804FindSlotForUuid(PMESA_J804_BACKEND B, const uint8_t Uuid[16])
{
    uint8_t i;

    for (i = 0U; i < MESA_BIO_MAX_SLOTS; i++) {
        if (B->SlotMap[i].Valid &&
            RtlCompareMemory(B->SlotMap[i].Uuid, Uuid, 16U) == 16U) {
            return i;
        }
    }
    return MESA_BIO_SLOT_NONE;
}

/* ------------------------------------------------------------------ */
/* Capture processing (runs at PASSIVE_LEVEL in tick)                  */
/* ------------------------------------------------------------------ */

static VOID
MesaJ804CloseAcm(PMESA_J804_BACKEND B)
{
    if (!B->AcmOpen)
        return;

    if (B->ScrdReady) {
        uint8_t cmd[MESA_SCRD_MAX_CMD_LEN];
        size_t len = mesa_j804_scrd_build_delete(cmd, B->AcmHandle);
        (void)MesaJ804ScrdCall(B, cmd, len, NULL, 0U, NULL, NULL);
    }
    mesa_secure_zero(B->AcmHandle, sizeof(B->AcmHandle));
    B->AcmOpen = FALSE;
}

static VOID
MesaJ804CompleteCapture(PMESA_J804_BACKEND B, const mesa_bio_result_t *Res)
{
    B->DiagCapVerdict = (uint32_t)Res->verdict;
    B->DiagCapReject  = (uint32_t)Res->reject_detail;
    MesaJ804CapNote(B, B->DiagCapStep, (int)B->DiagCapRc);
    B->CaptureArmed = FALSE;
    (void)MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_pause_capture);
    if (B->CapturePurpose != MESA_BIO_PURPOSE_ENROLL) {
        if (B->MatchOpen)
            (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_MATCH_CANCEL, NULL, 0U, NULL, 0U, NULL);
        B->MatchOpen = FALSE;
        MesaJ804CloseAcm(B);
    }
    if (B->base.host != NULL && B->base.host->complete != NULL)
        B->base.host->complete(B->base.host_ctx, Res);
}

static VOID
MesaJ804ProcessCapturedFrame(PMESA_J804_BACKEND B, uint32_t FrameLen)
{
    mesa_bio_result_t res;
    uint8_t init_body[MESA_SBIO_IMAGE_INIT_ACM_LEN];
    size_t init_len;
    size_t rx_len = 0U;
    uint32_t sbio_err = 0U;
    mesa_j804_assess_info_t assess;
    int for_enrol = (B->CapturePurpose == MESA_BIO_PURPOSE_ENROLL) ? 1 : 0;
    uint32_t enrol_index = B->EnrolCounter;
    BOOLEAN match_answered = FALSE;
    int rc;

    if (for_enrol)
        B->EnrolCounter++;

    RtlZeroMemory(&res, sizeof(res));
    res.faction  = B->CaptureFaction;
    res.slot     = MESA_BIO_SLOT_NONE;
    res.sequence = ++B->ResultSequence;
    B->DiagCapFrames++;
    B->DiagCapFrameLen = FrameLen;
    B->DiagCapStep = 200U;

    if (FrameLen == 0U || FrameLen > MESA_SENSOR_MAX_CAPTURE_LEN ||
        FrameLen > B->TransferBufSize) {
        res.verdict       = MESA_BIO_VERDICT_RETRY;
        res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
        MesaJ804CompleteCapture(B, &res);
        return;
    }

    rc = MesaJ804SensorReadReady(B, FrameLen, B->TransferBuf, B->TransferBufSize);
    /* One touch gives one frame: pause the sensor while the enclave works on it (as macOS). */
    (void)MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_pause_capture);
    /* The next capture must take a new touch, not the resting finger (Linux await_finger_lift). */
    B->AwaitLift     = TRUE;
    B->LiftDeadlineMs = MesaJ804NowMs() + MESA_J804_LIFT_WAIT_MS;
    if (rc == MESA_BIO_OK && !mesa_j804_sensor_verify_frame_crc(B->TransferBuf, FrameLen)) {
        B->DiagCapFail[1]++;
        B->DiagCapStep = 215U;
        mesa_secure_zero(B->TransferBuf, FrameLen);
        res.verdict       = MESA_BIO_VERDICT_RETRY;
        res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
        MesaJ804CompleteCapture(B, &res);
        return;
    }
    if (rc != MESA_BIO_OK) {
        B->DiagCapFail[0]++;
        B->DiagCapStep = 210U; B->DiagCapRc = (uint32_t)rc;
        mesa_secure_zero(B->TransferBuf, FrameLen);
        res.verdict       = MESA_BIO_VERDICT_RETRY;
        res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
        MesaJ804CompleteCapture(B, &res);
        return;
    }

    /*
     * Nothing enrolled for this user (Windows Hello checks for a duplicate
     * before it enrols): the enclave has no templates or match context to
     * assess against, so answer a clean no-match without it, as Linux refuses
     * a verify before templates are restored.
     */
    if (!for_enrol && !B->MatchOpen) {
        mesa_secure_zero(B->TransferBuf, FrameLen);
        B->DiagCapStep = 205U;
        res.verdict = MESA_BIO_VERDICT_NO_MATCH;
        MesaJ804CompleteCapture(B, &res);
        return;
    }

    /* PREPARE_IMAGE (0x23) -> IMAGE_INIT (0x06) -> RELAY_CAPTURE (0x65) */
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_PREPARE_IMAGE, NULL, 0U, NULL, 0U, NULL);
    if (rc == MESA_BIO_OK) {
        init_len = mesa_j804_sbio_build_image_init(
            init_body, sizeof(init_body),
            for_enrol, for_enrol ? (enrol_index == 0U) : 1, for_enrol ? 0 : 1,
            for_enrol ? enrol_index : 0U,
            MESA_SBIO_USER_ID_DEFAULT, MesaJ804NowNs(),
            (!for_enrol && B->AcmOpen) ? B->AcmHandle : NULL);
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_IMAGE_INIT,
                                init_body, init_len, NULL, 0U, NULL);
    }
    if (rc == MESA_BIO_OK) {
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_RELAY_CAPTURE,
                                B->TransferBuf, (size_t)FrameLen, NULL, 0U, NULL);
    }
    B->DiagRelayErr = (B->DiagLastSbioOp << 16) | (B->DiagLastSbioErr & 0xFFFFU);
    mesa_secure_zero(B->TransferBuf, FrameLen);

    if (rc != MESA_BIO_OK) {
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_IMAGE_CLEANUP, NULL, 0U, NULL, 0U, NULL);
        res.verdict = MESA_BIO_VERDICT_ERROR;
        B->DiagCapStep = 220U; B->DiagCapRc = (uint32_t)rc;
        MesaJ804CompleteCapture(B, &res);
        return;
    }

    /* IMAGE_ASSESSMENT (0x07) */
    sbio_err = 0xFFFFFFFFU;
    rc = MesaJ804SbioTransfer(B, MESA_SBIO_OP_ASSESSMENT, NULL, 0U, &sbio_err,
                              B->TransferBuf, B->TransferBufSize, &rx_len);
    B->DiagAssessErr = sbio_err;
    B->DiagAssessLen = (uint32_t)rx_len;
    if (rc == MESA_BIO_OK && (sbio_err & 0xFFFFU) != MESA_SBIO_STATUS_OK)
        rc = MESA_BIO_EIO;
    if (rc != MESA_BIO_OK ||
        mesa_j804_sbio_parse_assessment(B->TransferBuf, rx_len, &assess) != MESA_BIO_OK) {
        B->DiagCapStep = 230U; B->DiagCapRc = (uint32_t)rc;
        B->DiagCapFail[3]++;
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_IMAGE_CLEANUP, NULL, 0U, NULL, 0U, NULL);
        res.verdict       = MESA_BIO_VERDICT_RETRY;
        res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
        MesaJ804CompleteCapture(B, &res);
        return;
    }

    if ((for_enrol && !assess.usable_for_enrol) ||
        (!for_enrol && !assess.usable_for_match)) {
        B->DiagCapStep = 240U; B->DiagCapRc = (uint32_t)rc;
        B->DiagCapFail[4]++;
        B->DiagAssessFeedback = assess.feedback;
        B->DiagAssessProblem  = assess.problem;
        B->DiagAssessDirt     = assess.dirt;
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_IMAGE_CLEANUP, NULL, 0U, NULL, 0U, NULL);
        res.verdict       = MESA_BIO_VERDICT_RETRY;
        res.reject_detail = assess.wbdi_reject_detail;
        MesaJ804CompleteCapture(B, &res);
        return;
    }

    if (for_enrol) {
        mesa_j804_enrol_result_t er;
        rc = MesaJ804SbioTransfer(B, MESA_SBIO_OP_ENROL_RESULT, NULL, 0U,
                                  &sbio_err, B->TransferBuf, B->TransferBufSize, &rx_len);
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_MATCH_POLICY, NULL, 0U, NULL, 0U, NULL);
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_IMAGE_CLEANUP, NULL, 0U, NULL, 0U, NULL);

        B->DiagCapStep = 250U; B->DiagCapRc = (uint32_t)rc;
        if (rc == MESA_BIO_OK && (sbio_err & 0xFFFFU) == MESA_SBIO_STATUS_OK &&
            mesa_j804_sbio_parse_enrol_result(B->TransferBuf, rx_len, &er) == MESA_BIO_OK) {
            B->EnrolLastProgress = er.progress_pct;
            res.verdict          = MESA_BIO_VERDICT_MATCH;
            res.slot             = B->CaptureSlot;
            res.captures_left    = er.complete ? 0U : MESA_BIO_CAPTURES_UNKNOWN;
            if (er.complete) {
                /* Enclave enrolment is closed; never claim success without host copies. */
                B->EnrolSessionOpen = FALSE;
                mesa_secure_zero(B->TransferBuf, rx_len);
                rx_len = 0U;
                if (!er.has_template || MesaJ804KsPersistEnrolment(B) != MESA_BIO_OK) {
                    B->DiagCapFail[6]++;
                    res.verdict       = MESA_BIO_VERDICT_ERROR;
                    res.captures_left = MESA_BIO_CAPTURES_UNKNOWN;
                }
                (void)MesaJ804RefreshSlots(B);
            }
        } else {
            B->DiagCapFail[5]++;
            res.verdict       = MESA_BIO_VERDICT_RETRY;
            res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
        }
        mesa_secure_zero(B->TransferBuf, rx_len);
    } else {
        mesa_j804_match_result_t mr;
        rc = MesaJ804SbioTransfer(B, MESA_SBIO_OP_MATCH_RESULT, NULL, 0U,
                                  &sbio_err, B->TransferBuf, B->TransferBufSize, &rx_len);
        match_answered = (rc == MESA_BIO_OK) ? TRUE : FALSE;
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_MATCH_POLICY, NULL, 0U, NULL, 0U, NULL);
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_IMAGE_CLEANUP, NULL, 0U, NULL, 0U, NULL);

        if (rc == MESA_BIO_OK && (sbio_err & 0xFFFFU) == MESA_SBIO_STATUS_PREREQUISITE) {
            res.verdict = MESA_BIO_VERDICT_LOCKOUT;
        } else if (rc == MESA_BIO_OK && (sbio_err & 0xFFFFU) == MESA_SBIO_STATUS_OK &&
                   mesa_j804_sbio_parse_match_result(B->TransferBuf, rx_len, &mr) == MESA_BIO_OK &&
                   mr.user_id == MESA_SBIO_USER_ID_DEFAULT) {
            uint8_t slot = MesaJ804FindSlotForUuid(B, mr.uuid);
            if (slot == MESA_BIO_SLOT_NONE) {
                (void)MesaJ804RefreshSlots(B);
                slot = MesaJ804FindSlotForUuid(B, mr.uuid);
            }
            res.verdict = MESA_BIO_VERDICT_MATCH;
            res.slot    = (slot != MESA_BIO_SLOT_NONE) ? slot : 0U;
        } else {
            res.verdict = MESA_BIO_VERDICT_NO_MATCH;
            res.slot    = MESA_BIO_SLOT_NONE;
        }
        mesa_secure_zero(B->TransferBuf, rx_len);
    }

    MesaJ804CompleteCapture(B, &res);

    /* The match is already reported; now persist what it changed (Linux run_verify). */
    if (match_answered)
        MesaJ804KsAfterMatch(B);
}

/* ------------------------------------------------------------------ */
/* mesa_bio_backend_ops_t implementation                               */
/* ------------------------------------------------------------------ */

static VOID MesaJ804PublishDiag(PMESA_J804_BACKEND B, int SepRc, int SensorRc)
{
    WDFKEY key = NULL;
    ULONG flags = 0U;
    DECLARE_CONST_UNICODE_STRING(kSepRc, L"DiagSepRc");
    DECLARE_CONST_UNICODE_STRING(kSensorRc, L"DiagSensorRc");
    DECLARE_CONST_UNICODE_STRING(kFlags, L"DiagFlags");
    DECLARE_CONST_UNICODE_STRING(kState, L"DiagSensorState");
    DECLARE_CONST_UNICODE_STRING(kXartWr, L"DiagXartWrites");
    DECLARE_CONST_UNICODE_STRING(kEnrolled, L"DiagEnrolledCount");
    DECLARE_CONST_UNICODE_STRING(kStep, L"DiagSepStep");
    DECLARE_CONST_UNICODE_STRING(kHvcFl, L"DiagHvcFlags");
    DECLARE_CONST_UNICODE_STRING(kXartVal, L"DiagXartValid");
    DECLARE_CONST_UNICODE_STRING(kRxCnt, L"DiagRxCount");
    DECLARE_CONST_UNICODE_STRING(kXarmSrv, L"DiagXarmServed");

    if (B == NULL || B->Device == NULL)
        return;
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfDeviceGetDriver(B->Device), KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;

    if (B->SepAttached)     flags |= (1U << 0);
    if (B->OolReady)        flags |= (1U << 1);
    if (B->SbioReady)       flags |= (1U << 2);
    if (B->ScrdReady)       flags |= (1U << 3);
    if (B->SensorReady)     flags |= (1U << 4);
    if (B->SensorKeyLoaded) flags |= (1U << 5);
    if (B->Calibrated)      flags |= (1U << 6);
    if (B->EpControl)       flags |= (1U << 8);
    if (B->EpXarm)          flags |= (1U << 9);
    if (B->EpSbio)          flags |= (1U << 10);
    if (B->EpSks)           flags |= (1U << 11);
    if (B->EpScrd)          flags |= (1U << 12);
    if (B->IsR3)            flags |= (1U << 13);
    if (B->SpiMode2)        flags |= (1U << 14);
    if (B->ColdBoot)        flags |= (1U << 15);
    if (B->Sepos13)         flags |= (1U << 16);

    (void)WdfRegistryAssignULong(key, &kSepRc, (ULONG)SepRc);
    (void)WdfRegistryAssignULong(key, &kSensorRc, (ULONG)SensorRc);
    (void)WdfRegistryAssignULong(key, &kFlags, flags);
    (void)WdfRegistryAssignULong(key, &kState, (ULONG)B->SensorState);
    (void)WdfRegistryAssignULong(key, &kXartWr, (ULONG)B->XartWritesRequested);
    (void)WdfRegistryAssignULong(key, &kEnrolled, (ULONG)B->EnrolledCount);
    (void)WdfRegistryAssignULong(key, &kStep, (ULONG)B->DiagSepStep);
    (void)WdfRegistryAssignULong(key, &kHvcFl, (ULONG)B->DiagHvcFlags);
    (void)WdfRegistryAssignULong(key, &kXartVal, (ULONG)B->DiagXartValid);
    (void)WdfRegistryAssignULong(key, &kRxCnt, (ULONG)B->DiagRxCount);
    (void)WdfRegistryAssignULong(key, &kXarmSrv, (ULONG)B->DiagXarmServed);
    WdfRegistryClose(key);
}

static VOID MesaJ804CapNote(PMESA_J804_BACKEND B, uint32_t Step, int Rc)
{
    WDFKEY key = NULL;
    struct { PCWSTR n; uint32_t v; } vals[] = {
        { L"DiagCapStep", Step }, { L"DiagCapRc", (uint32_t)Rc },
        { L"DiagLastSbioOp", B->DiagLastSbioOp }, { L"DiagLastSbioErr", B->DiagLastSbioErr },
        { L"DiagLastSbioRc", B->DiagLastSbioRc }, { L"DiagCapBegins", B->DiagCapBegins },
        { L"DiagCapFrames", B->DiagCapFrames }, { L"DiagCapVerdict", B->DiagCapVerdict },
        { L"DiagCapReject", B->DiagCapReject }, { L"DiagCapFrameLen", B->DiagCapFrameLen },
        { L"DiagCapPolls", B->DiagCapPolls }, { L"DiagCapLastStatus", B->DiagCapLastStatus },
        { L"DiagEnrolProgress", B->EnrolLastProgress },
        { L"DiagFailRead", B->DiagCapFail[0] }, { L"DiagFailCrc", B->DiagCapFail[1] },
        { L"DiagFailImage", B->DiagCapFail[2] }, { L"DiagFailAssess", B->DiagCapFail[3] },
        { L"DiagFailUnusable", B->DiagCapFail[4] }, { L"DiagFailResult", B->DiagCapFail[5] },
        { L"DiagAssessFeedback", B->DiagAssessFeedback }, { L"DiagAssessProblem", B->DiagAssessProblem },
        { L"DiagAssessDirt", B->DiagAssessDirt },
        { L"DiagAssessErr", B->DiagAssessErr }, { L"DiagAssessLen", B->DiagAssessLen },
        { L"DiagRebringups", B->DiagRebringups }, { L"DiagRelayErr", B->DiagRelayErr },
        { L"DiagLiftDropped", B->DiagLiftDropped }, { L"DiagLiftTimeouts", B->DiagLiftTimeouts },
        { L"DiagOrphansPruned", B->DiagOrphansPruned },
        { L"DiagMatchScrd", B->DiagMatchScrd }, { L"DiagMatchPolicy", B->DiagMatchPolicy },
        { L"DiagPolicyLen", B->DiagPolicyLen }, { L"DiagPolicyW0", B->DiagPolicyW0 },
        { L"DiagPolicyW1", B->DiagPolicyW1 }, { L"DiagPolicyW2", B->DiagPolicyW2 },
        { L"DiagPolicyW3", B->DiagPolicyW3 }, { L"DiagProtUnlock", B->DiagProtUnlock },
        { L"DiagMatchFails", B->DiagMatchFails },
    };

    B->DiagCapStep = Step;
    B->DiagCapRc   = (uint32_t)Rc;
    if (B->Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfDeviceGetDriver(B->Device), KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;
    for (ULONG i = 0; i < RTL_NUMBER_OF(vals); i++) {
        UNICODE_STRING n;
        RtlInitUnicodeString(&n, vals[i].n);
        (void)WdfRegistryAssignULong(key, &n, vals[i].v);
    }
    WdfRegistryClose(key);
}

static int J804Init(void *Self, const mesa_bio_host_ops_t *Host, void *HostCtx)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;
    int rc;
    int sensor_rc = MESA_BIO_EIO;

    B->base.host     = Host;
    B->base.host_ctx = HostCtx;
    B->SensorState   = MESA_BIO_SENSOR_FAILURE;

    MesaJ804ReadRegistryPolicy(B);

    B->XartStore = (mesa_xart_store_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(mesa_xart_store_t), MESA_J804_POOL_TAG);
    B->TransferBuf = (uint8_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, MESA_J804_TRANSFER_BUF_SIZE, MESA_J804_POOL_TAG);
    if (B->XartStore == NULL || B->TransferBuf == NULL) {
        if (B->XartStore != NULL) {
            ExFreePoolWithTag(B->XartStore, MESA_J804_POOL_TAG);
            B->XartStore = NULL;
        }
        if (B->TransferBuf != NULL) {
            ExFreePoolWithTag(B->TransferBuf, MESA_J804_POOL_TAG);
            B->TransferBuf = NULL;
        }
        MesaJ804PublishDiag(B, MESA_BIO_EIO, sensor_rc);
        return MESA_BIO_EIO;
    }
    B->TransferBufSize = MESA_J804_TRANSFER_BUF_SIZE;
    (void)MesaJ804KsInit(B);

    {
        ULONGLONG t0 = MesaJ804NowMs();
        ULONGLONG tSep, tKs, tSensor;
        char line[160];

        rc = MesaJ804AttachSep(B);
        tSep = MesaJ804NowMs();
        if (rc != MESA_BIO_OK) {
            MesaJ804PublishDiag(B, rc, sensor_rc);
            MesaJ804LogMsg(B, "j804: SEP attach incomplete; reporting sensor failure");
            return MESA_BIO_OK; /* Keep WBDI unit alive for diagnostics */
        }

        MesaJ804KsBringup(B);
        tKs = MesaJ804NowMs();

        sensor_rc = MesaJ804BringupSensor(B);
        if (sensor_rc == MESA_BIO_OK)
            (void)MesaJ804RefreshSlots(B);
        tSensor = MesaJ804NowMs();

        MesaJ804PublishDiag(B, rc, sensor_rc);
        (void)RtlStringCbPrintfA(
            line, sizeof(line),
            "j804: init done total=%llu ms (sep=%llu[pA=%u/%u,pB=%u/%u] ks=%llu sensor=%llu sep_rc=%d sensor_rc=%d)",
            (unsigned long long)(tSensor - t0),
            (unsigned long long)(tSep - t0),
            B->DiagPhaseAMs, B->DiagPhaseARx,
            B->DiagPhaseBMs, B->DiagPhaseBRx,
            (unsigned long long)(tKs - tSep),
            (unsigned long long)(tSensor - tKs),
            rc, sensor_rc);
        MesaJ804FileLog(B, line);
    }
    return MESA_BIO_OK;
}

static VOID J804Release(void *Self)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;

    if (B->base.host != NULL && B->base.host->cancel_timer != NULL)
        B->base.host->cancel_timer(B->base.host_ctx);

    if (B->HwMapped) {
        if (B->SensorReady) {
            (void)MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_sleep);
            MesaJ804SetSensorPower(B, FALSE);
        }
        MesaJ804CloseAcm(B);
    }

    MesaJ804KsRelease(B);

    if (B->XartStore != NULL) {
        mesa_secure_zero(B->XartStore, sizeof(*B->XartStore));
        ExFreePoolWithTag(B->XartStore, MESA_J804_POOL_TAG);
        B->XartStore = NULL;
    }
    if (B->TransferBuf != NULL) {
        mesa_secure_zero(B->TransferBuf, B->TransferBufSize);
        ExFreePoolWithTag(B->TransferBuf, MESA_J804_POOL_TAG);
        B->TransferBuf = NULL;
        B->TransferBufSize = 0U;
    }
}

static int J804Reset(void *Self)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;

    B->CaptureArmed     = FALSE;
    B->EnrolSessionOpen = FALSE;
    if (B->base.host != NULL && B->base.host->cancel_timer != NULL)
        B->base.host->cancel_timer(B->base.host_ctx);

    MesaJ804CloseAcm(B);
    if (B->SbioReady)
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_CANCEL, NULL, 0U, NULL, 0U, NULL);
    if (B->HwMapped && B->SensorReady)
        (void)MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_idle);

    return MESA_BIO_OK;
}

static int J804Status(void *Self, mesa_bio_sensor_state_t *Out)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;

    if (Out == NULL)
        return MESA_BIO_EINVAL;

    if (B->HwMapped && B->SepAttached)
        (void)MesaJ804PumpMailbox(B, 16U);

    if (B->HasLockState && (B->LockState & MESA_SBIO_LOCK_NEEDS_PASSWORD) != 0U)
        *Out = MESA_BIO_SENSOR_LOCKED_OUT;
    else if (B->CaptureArmed)
        *Out = MESA_BIO_SENSOR_BUSY;
    else
        *Out = B->SensorState;

    return MESA_BIO_OK;
}

static int J804BeginCapture(void *Self, mesa_bio_purpose_t Purpose,
                            uint8_t Faction, uint8_t Slot)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;
    int rc;

    B->DiagCapBegins++;
    MesaJ804CapNote(B, 100U + (uint32_t)Purpose, 0);
    if (!B->SensorReady || !B->SbioReady)
        return MESA_BIO_EIO;
    if (B->CaptureArmed)
        return MESA_BIO_EBUSY;

    /*
     * Linux brings the sensor online again (register, session, patch) before
     * every enrolment and every new match prompt: an idle sensor loses its
     * patch and session within a minute, and the enclave then cannot assess
     * its frames. Also re-bringup immediately if the sensor dropped to
     * NEEDS_PATCH (e.g. after sleep or an unexpected reset).
     */
    {
        BOOLEAN needsBringup = FALSE;
        if (Purpose == MESA_BIO_PURPOSE_ENROLL && !B->EnrolSessionOpen) {
            needsBringup = TRUE;
        } else if (Purpose != MESA_BIO_PURPOSE_ENROLL) {
            mesa_j804_sensor_status_t st;
            if (MesaJ804NowMs() - B->LastBringupMs > MESA_J804_REBRINGUP_MS ||
                MesaJ804SensorGetStatus(B, &st) != MESA_BIO_OK ||
                st.state == MESA_SENSOR_STATE_NEEDS_PATCH) {
                needsBringup = TRUE;
            }
        }
        if (needsBringup) {
            B->DiagRebringups++;
            rc = MesaJ804BringupSensor(B);
            if (rc != MESA_BIO_OK) {
                B->SensorReady = FALSE;
                B->SensorState = MESA_BIO_SENSOR_FAILURE;
                MesaJ804CapNote(B, 115U, rc);
                return rc;
            }
            B->AwaitLift = FALSE;   /* power-cycled: no pending lift (Linux forget_finger_lift) */
        }
    }

    /*
     * Match (Linux run_verify): open the unlock evaluation first -- SCRD
     * initialize, tracked context, externalize, DeviceOwnerAuthentication-
     * WithBiometrics preflight that must ask for a biometric match -- then
     * the enclave's match operation (OPERATION_DEVICE_LIST). Never fall back
     * to an unauthenticated match scope. With nothing enrolled there is
     * nothing to match: ProcessCapturedFrame answers a clean no-match.
     */
    B->MatchOpen = FALSE;
    if (Purpose != MESA_BIO_PURPOSE_ENROLL) {
        BOOLEAN any = FALSE;
        uint8_t i;

        MesaJ804CloseAcm(B);
        (void)MesaJ804RefreshSlots(B);
        for (i = 0U; i < MESA_BIO_MAX_SLOTS; i++)
            any = any || B->SlotMap[i].Valid;
        if (any && B->IndexHasRecords)
            MesaJ804KsBeforeMatch(B);
        if (any && B->IndexHasRecords) {
            uint8_t cmd[MESA_SCRD_MAX_CMD_LEN];
            uint8_t reply[128];
            size_t clen, rlen = 0U;
            int32_t sstatus = -1;
            mesa_j804_scrd_policy_answer_t pa;
            size_t rx_len = 0U;
            uint32_t dev_cnt = 0U;

            if (!B->ScrdReady) {
                MesaJ804CapNote(B, 111U, MESA_BIO_EIO);
                return MESA_BIO_EIO;
            }
            clen = mesa_j804_scrd_build_init(cmd);
            rc = MesaJ804ScrdCall(B, cmd, clen, NULL, 0U, NULL, &sstatus);
            if (rc == MESA_BIO_OK) {
                clen = mesa_j804_scrd_build_create_tracked(cmd, MESA_SBIO_USER_ID_DEFAULT);
                rc = MesaJ804ScrdCall(B, cmd, clen, reply, sizeof(reply), &rlen, &sstatus);
                if (rc == MESA_BIO_OK &&
                    mesa_j804_scrd_parse_tracked_create(reply, rlen, B->AcmHandle) != MESA_BIO_OK)
                    rc = MESA_BIO_EIO;
            }
            if (rc == MESA_BIO_OK) {
                B->AcmOpen = TRUE;
                clen = mesa_j804_scrd_build_externalize(cmd, B->AcmHandle);
                rc = MesaJ804ScrdCall(B, cmd, clen, NULL, 0U, NULL, &sstatus);
            }
            if (rc == MESA_BIO_OK) {
                /* The answer carries the requirement's whole ACL: read it into the
                 * large transfer buffer, or a truncated copy fails the length check. */
                uint8_t *ans = B->TransferBuf;
                rlen = 0U;
                clen = mesa_j804_scrd_build_verify_unlock(cmd, B->AcmHandle,
                                                          MESA_SBIO_USER_ID_DEFAULT, 1);
                rc = MesaJ804ScrdCall(B, cmd, clen, ans, MESA_J804_ARENA_SCRD_OUT_SIZE, &rlen, &sstatus);
                RtlZeroMemory(&pa, sizeof(pa));
                /* Policy words only (result, requirement type/state/flags): no handles. */
                B->DiagPolicyLen = (uint32_t)rlen;
                B->DiagPolicyW0  = (rlen >= 4U)  ? mesa_le32_read(ans) : 0xFFFFFFFFU;
                B->DiagPolicyW1  = (rlen >= 8U)  ? mesa_le32_read(ans + 4U) : 0xFFFFFFFFU;
                B->DiagPolicyW2  = (rlen >= 12U) ? mesa_le32_read(ans + 8U) : 0xFFFFFFFFU;
                B->DiagPolicyW3  = (rlen >= 16U) ? mesa_le32_read(ans + 12U) : 0xFFFFFFFFU;
                if (rc == MESA_BIO_OK &&
                    (mesa_j804_scrd_parse_policy_answer(ans, rlen, &pa) != MESA_BIO_OK ||
                     pa.satisfied || !pa.has_requirement ||
                     pa.req_type != MESA_SCRD_REQ_BIOMETRY_MATCHED || pa.req_state != 1U ||
                     (pa.req_flags & ~1U) != 0U)) {
                    B->DiagMatchPolicy = (pa.satisfied ? 0x1000U : 0U) | (pa.req_type << 8) | pa.req_state;
                    rc = MESA_BIO_EIO;
                }
            }
            mesa_secure_zero(reply, sizeof(reply));
            mesa_secure_zero(B->TransferBuf, MESA_J804_ARENA_SCRD_OUT_SIZE);
            if (rc != MESA_BIO_OK) {
                uint8_t uid[4];
                uint8_t pc[64];
                size_t pcl = 0U;

                B->DiagMatchScrd = (uint32_t)sstatus;
                MesaJ804CloseAcm(B);
                /* Is Touch ID unlock enabled for this user? (set word 0x00, effective 0x10) */
                mesa_le32_write(uid, (uint32_t)MESA_SBIO_USER_ID_DEFAULT);
                if (MesaJ804SbioCallOk(B, MESA_SBIO_OP_PROTECTED_CONFIG, uid, sizeof(uid),
                                       pc, sizeof(pc), &pcl) == MESA_BIO_OK && pcl >= 0x14U)
                    B->DiagProtUnlock = (mesa_le32_read(pc) & 0xFFFFU) |
                                        (mesa_le32_read(pc + 0x10U) << 16);
                else
                    B->DiagProtUnlock = 0xEEEE0000U | (uint32_t)pcl;
                B->DiagMatchFails++;
                MesaJ804CapNote(B, 112U, rc);
                /* No flicker: wait for a touch and answer "not recognised" (MatchOpen stays FALSE). */
            } else {

            rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_OP_DEV_LIST, NULL, 0U,
                                    B->TransferBuf, B->TransferBufSize, &rx_len);
            if (rc != MESA_BIO_OK ||
                mesa_j804_sbio_parse_op_device_count(B->TransferBuf, rx_len, &dev_cnt) != MESA_BIO_OK ||
                dev_cnt == 0U) {
                MesaJ804CloseAcm(B);
                MesaJ804CapNote(B, 110U, rc != MESA_BIO_OK ? rc : MESA_BIO_EIO);
                return MESA_BIO_EIO;
            }
            B->MatchOpen = TRUE;
            }
        }
    }

    if (Purpose == MESA_BIO_PURPOSE_ENROLL && !B->EnrolSessionOpen) {
        size_t rx_len = 0U;
        uint32_t dev_cnt = 0U;

        rc = MesaJ804KsBeginEnrol(B);
        if (rc != MESA_BIO_OK) {
            MesaJ804CapNote(B, 120U, rc);
            return rc;
        }
        B->EnrolSessionOpen = TRUE;
        B->EnrolCounter     = 0U;
        (void)MesaJ804RefreshSlots(B);
        RtlCopyMemory(B->EnrolBaseline, B->SlotMap, sizeof(B->EnrolBaseline));
        /* macOS opens the operation right after BEGIN_ENROL, before the first capture. */
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_OP_DEV_LIST, NULL, 0U,
                                B->TransferBuf, B->TransferBufSize, &rx_len);
        if (rc != MESA_BIO_OK ||
            mesa_j804_sbio_parse_op_device_count(B->TransferBuf, rx_len, &dev_cnt) != MESA_BIO_OK ||
            dev_cnt == 0U) {
            (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_CANCEL, NULL, 0U, NULL, 0U, NULL);
            B->EnrolSessionOpen = FALSE;
            MesaJ804CapNote(B, 121U, rc != MESA_BIO_OK ? rc : MESA_BIO_EIO);
            return MESA_BIO_EIO;
        }
    }

    if (B->AwaitLift) {
        /* Armed once the last touch's finger is off the sensor (J804Tick). */
        B->StartPending = TRUE;
        MesaJ804CapNote(B, 135U, 0);
    } else {
        mesa_j804_sensor_status_t st;
        B->StartPending = FALSE;
        /*
         * Match Linux idle_and_settle: a sensor still in STATE_ARMED takes
         * START_CAPTURE as a cancel and drops to IDLE for the whole wait.
         */
        if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK &&
            st.state != MESA_SENSOR_STATE_IDLE &&
            st.state != MESA_SENSOR_STATE_NEEDS_PATCH) {
            uint32_t avail = 0U;
            if (mesa_j804_sensor_status_get_available(&st, &avail) &&
                avail > 0U && avail <= B->TransferBufSize) {
                (void)MesaJ804SensorReadReady(B, avail, B->TransferBuf, B->TransferBufSize);
                mesa_secure_zero(B->TransferBuf, avail);
            }
            (void)MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_idle);
            {
                ULONGLONG deadline = MesaJ804NowMs() + 400ULL;
                ULONG spinUs = 0U;
                for (;;) {
                    if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK &&
                        st.state == MESA_SENSOR_STATE_IDLE)
                        break;
                    if (MesaJ804NowMs() >= deadline)
                        break;
                    MesaJ804WaitStep(&spinUs, 5U);
                }
            }
        }
        rc = MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_start_capture);
        if (rc != MESA_BIO_OK) {
            MesaJ804CapNote(B, 130U, rc);
            return rc;
        }
        MesaJ804CapNote(B, 140U, 0);
    }

    B->CaptureArmed      = TRUE;
    B->CapturePurpose    = Purpose;
    B->CaptureFaction    = Faction;
    B->CaptureSlot       = Slot;
    B->CaptureDeadlineMs = MesaJ804NowMs() + MESA_J804_CAPTURE_TIMEOUT_MS;

    if (B->base.host != NULL && B->base.host->arm_timer != NULL)
        (void)B->base.host->arm_timer(B->base.host_ctx, MESA_J804_POLL_TICK_MS);
    return MESA_BIO_OK;
}

static int J804Cancel(void *Self)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;

    if (!B->CaptureArmed)
        return MESA_BIO_OK;

    B->CaptureArmed = FALSE;
    if (!B->PresenceArmed && B->base.host != NULL && B->base.host->cancel_timer != NULL)
        B->base.host->cancel_timer(B->base.host_ctx);

    if (B->HwMapped && B->SensorReady)
        (void)MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_idle);
    if (B->SbioReady)
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_MATCH_CANCEL, NULL, 0U, NULL, 0U, NULL);
    B->MatchOpen = FALSE;
    MesaJ804CloseAcm(B);
    MesaJ804CapNote(B, 145U, 0);
    return MESA_BIO_OK;
}

static int J804Indicator(void *Self, int On)
{
    UNREFERENCED_PARAMETER(Self);
    UNREFERENCED_PARAMETER(On);
    return MESA_BIO_OK;
}

static int J804CommitSlot(void *Self, uint8_t Faction, uint8_t Slot)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;

    UNREFERENCED_PARAMETER(Faction);
    UNREFERENCED_PARAMETER(Slot);

    B->EnrolSessionOpen = FALSE;
    if (!B->SbioReady || Slot >= MESA_BIO_MAX_SLOTS)
        return MESA_BIO_EIO;

    /* The new enclave identity is the one not listed before BEGIN_ENROL: give it Slot. */
    (void)MesaJ804RefreshSlots(B);
    {
        uint8_t i, j;
        for (i = 0U; i < MESA_BIO_MAX_SLOTS; i++) {
            BOOLEAN old = FALSE;
            if (!B->SlotMap[i].Valid)
                continue;
            for (j = 0U; j < MESA_BIO_MAX_SLOTS && !old; j++)
                old = B->EnrolBaseline[j].Valid &&
                      RtlCompareMemory(B->EnrolBaseline[j].Uuid, B->SlotMap[i].Uuid, 16U) == 16U;
            if (!old) {
                if (i != Slot) {
                    MESA_J804_SLOT_MAP t = B->SlotMap[Slot];
                    B->SlotMap[Slot] = B->SlotMap[i];
                    B->SlotMap[i] = t;
                }
                break;
            }
        }
    }
    return MESA_BIO_OK;
}

static int J804DeleteSlot(void *Self, uint8_t Faction, uint8_t Slot)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;
    mesa_j804_identity_v1_t id;
    uint8_t wire[MESA_SBIO_IDENTITY_V1_LEN];
    int rc;

    UNREFERENCED_PARAMETER(Faction);

    if (Slot >= MESA_BIO_MAX_SLOTS)
        return MESA_BIO_EINVAL;
    if (!B->SbioReady)
        return MESA_BIO_EIO;
    if (!B->SlotMap[Slot].Valid) {
        /* ENROLL_DISCARD of a half-built template: end the enclave enrolment. */
        if (B->EnrolSessionOpen) {
            (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_CANCEL, NULL, 0U, NULL, 0U, NULL);
            B->EnrolSessionOpen = FALSE;
        }
        return MESA_BIO_OK;
    }

    id.user_id = MESA_SBIO_USER_ID_DEFAULT;
    RtlCopyMemory(id.uuid, B->SlotMap[Slot].Uuid, 16U);
    mesa_j804_sbio_build_identity_v1(wire, &id);
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_DELETE_IDENTITY, wire, sizeof(wire),
                            NULL, 0U, NULL);
    mesa_secure_zero(wire, sizeof(wire));
    if (rc == MESA_BIO_OK) {
        RtlZeroMemory(&B->SlotMap[Slot], sizeof(B->SlotMap[Slot]));
        (void)MesaJ804KsPersistDeletion(B);
    }
    return rc;
}

static int J804DeleteAll(void *Self, uint8_t Faction)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;
    uint8_t i;
    int rc = MESA_BIO_OK;

    for (i = 0U; i < MESA_BIO_MAX_SLOTS; i++) {
        if (B->SlotMap[i].Valid) {
            if (J804DeleteSlot(Self, Faction, i) != MESA_BIO_OK)
                rc = MESA_BIO_EIO;
        }
    }
    return rc;
}

static int J804ListSlots(void *Self, uint8_t Faction, uint8_t *Out, size_t *Count)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;
    uint8_t i;
    size_t n = 0U;

    UNREFERENCED_PARAMETER(Faction);

    if (Count == NULL)
        return MESA_BIO_EINVAL;

    (void)MesaJ804RefreshSlots(B);
    for (i = 0U; i < MESA_BIO_MAX_SLOTS; i++) {
        if (B->SlotMap[i].Valid) {
            if (Out != NULL && n < *Count)
                Out[n] = i;
            n++;
        }
    }
    *Count = n;
    return MESA_BIO_OK;
}

static int
MesaJ804IdleAndStartCapture(PMESA_J804_BACKEND B)
{
    mesa_j804_sensor_status_t st;

    if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK &&
        st.state != MESA_SENSOR_STATE_IDLE) {
        ULONGLONG deadline = MesaJ804NowMs() + 400ULL;
        ULONG spinUs = 0U;

        (void)MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_idle);
        for (;;) {
            if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK &&
                st.state == MESA_SENSOR_STATE_IDLE)
                break;
            if (MesaJ804NowMs() >= deadline)
                break;
            MesaJ804WaitStep(&spinUs, 5U);
        }
    }
    return MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_start_capture);
}

static int
MesaJ804RefreshActiveMatch(PMESA_J804_BACKEND B)
{
    int rc;

    if (B->CapturePurpose == MESA_BIO_PURPOSE_ENROLL)
        return MESA_BIO_EIO;

    if (B->MatchOpen)
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_MATCH_CANCEL, NULL, 0U, NULL, 0U, NULL);

    B->DiagRebringups++;
    rc = MesaJ804BringupSensor(B);
    if (rc != MESA_BIO_OK) {
        /*
         * If the SEP refused sensor bring-up (e.g. refusal or tamper), keep
         * the sensor down until a real re-attach instead of auto-retrying.
         */
        B->SensorReady = FALSE;
        B->SensorState = MESA_BIO_SENSOR_FAILURE;
        B->MatchOpen = FALSE;
        return rc;
    }
    B->AwaitLift = FALSE;

    if (B->MatchOpen) {
        size_t rx_len = 0U;
        uint32_t dev_cnt = 0U;
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_OP_DEV_LIST, NULL, 0U,
                                B->TransferBuf, B->TransferBufSize, &rx_len);
        if (rc != MESA_BIO_OK ||
            mesa_j804_sbio_parse_op_device_count(B->TransferBuf, rx_len, &dev_cnt) != MESA_BIO_OK ||
            dev_cnt == 0U) {
            B->MatchOpen = FALSE;
            return MESA_BIO_EIO;
        }
    }
    return MesaJ804IdleAndStartCapture(B);
}

static VOID J804Tick(void *Self)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;
    mesa_j804_sensor_status_t st;

    if (!B->HwMapped || !B->SensorReady)
        return;

    (void)MesaJ804PumpMailbox(B, 32U);

    if (B->CaptureArmed) {
        /*
         * Only time out enrolment captures; lock-screen / UAC match prompts can
         * sit idle indefinitely waiting for the user to touch the sensor, and a
         * spurious WINBIO_E_BAD_CAPTURE every 30 s causes Windows Hello to give
         * up and fall back to PIN.
         */
        if (B->CapturePurpose == MESA_BIO_PURPOSE_ENROLL &&
            MesaJ804NowMs() >= B->CaptureDeadlineMs) {
            mesa_bio_result_t timeout_res;
            RtlZeroMemory(&timeout_res, sizeof(timeout_res));
            timeout_res.verdict       = MESA_BIO_VERDICT_RETRY;
            timeout_res.faction       = B->CaptureFaction;
            timeout_res.slot          = MESA_BIO_SLOT_NONE;
            timeout_res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
            timeout_res.sequence      = ++B->ResultSequence;
            B->DiagCapStep = 150U;
            MesaJ804CompleteCapture(B, &timeout_res);
        } else if (B->StartPending) {
            /*
             * Linux await_finger_lift: drop frames taken before the pause took
             * effect, wait until the sensor stopped imaging and its finger
             * detector is clear (or give up and idle it), then arm the capture.
             */
            BOOLEAN lifted = FALSE;
            BOOLEAN needsPatch = FALSE;
            if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK) {
                uint32_t avail = 0U;
                B->DiagCapLastStatus = (uint32_t)st.state << 24;
                if (st.state == MESA_SENSOR_STATE_NEEDS_PATCH) {
                    needsPatch = TRUE;
                    lifted = TRUE;
                } else if (mesa_j804_sensor_status_get_available(&st, &avail) && avail > 0U &&
                           avail <= B->TransferBufSize) {
                    if (MesaJ804SensorReadReady(B, avail, B->TransferBuf, B->TransferBufSize) == MESA_BIO_OK)
                        B->DiagLiftDropped++;
                    mesa_secure_zero(B->TransferBuf, avail);
                } else {
                    lifted = (st.state == MESA_SENSOR_STATE_IDLE ||
                              st.state == MESA_SENSOR_STATE_ARMED) &&
                             !mesa_j804_sensor_status_finger_present(&st);
                }
            }
            if (!lifted && MesaJ804NowMs() >= B->LiftDeadlineMs) {
                B->DiagLiftTimeouts++;
                (void)MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_idle);
                lifted = TRUE;
            }
            if (lifted) {
                int armRc;
                B->AwaitLift    = FALSE;
                B->StartPending = FALSE;
                if (needsPatch) {
                    armRc = MesaJ804RefreshActiveMatch(B);
                } else {
                    armRc = MesaJ804IdleAndStartCapture(B);
                }
                if (armRc == MESA_BIO_OK) {
                    B->CaptureDeadlineMs = MesaJ804NowMs() + MESA_J804_CAPTURE_TIMEOUT_MS;
                    MesaJ804CapNote(B, 140U, 0);
                } else {
                    MesaJ804CapNote(B, 130U, armRc);
                    {
                        mesa_bio_result_t err_res;
                        RtlZeroMemory(&err_res, sizeof(err_res));
                        err_res.verdict       = MESA_BIO_VERDICT_RETRY;
                        err_res.faction       = B->CaptureFaction;
                        err_res.slot          = MESA_BIO_SLOT_NONE;
                        err_res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
                        err_res.sequence      = ++B->ResultSequence;
                        MesaJ804CompleteCapture(B, &err_res);
                    }
                }
            }
        } else {
            BOOLEAN drdy = MesaJ804ReadDrdy(B);
            B->DiagCapPolls++;
            if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK) {
                uint32_t avail = 0U;
                B->DiagCapLastStatus = ((uint32_t)st.state << 24) | (drdy ? 0x800000U : 0U);
                if (mesa_j804_sensor_status_get_available(&st, &avail) && avail > 0U) {
                    MesaJ804ProcessCapturedFrame(B, avail);
                } else if (st.state == MESA_SENSOR_STATE_NEEDS_PATCH) {
                    /* Sensor reset/slept mid-capture: silently bring it back up instead
                     * of permanently marking SensorReady = FALSE for the rest of the boot. */
                    if (MesaJ804RefreshActiveMatch(B) == MESA_BIO_OK) {
                        MesaJ804CapNote(B, 141U, 0);
                    } else {
                        mesa_bio_result_t err_res;
                        RtlZeroMemory(&err_res, sizeof(err_res));
                        err_res.verdict       = MESA_BIO_VERDICT_RETRY;
                        err_res.faction       = B->CaptureFaction;
                        err_res.slot          = MESA_BIO_SLOT_NONE;
                        err_res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
                        err_res.sequence      = ++B->ResultSequence;
                        B->DiagCapStep = 142U;
                        MesaJ804CompleteCapture(B, &err_res);
                    }
                } else if (B->CapturePurpose != MESA_BIO_PURPOSE_ENROLL &&
                           !mesa_j804_sensor_status_finger_present(&st) &&
                           (MesaJ804NowMs() - B->LastBringupMs) >= MESA_J804_IDLE_REFRESH_MS) {
                    /* Refresh the sensor patch/session before its ~60 s idle timeout while a
                     * lock-screen capture waits for a finger. This keeps the existing SEP ACM
                     * credential untouched and takes the sensor down on SEP refusal. */
                    if (MesaJ804RefreshActiveMatch(B) == MESA_BIO_OK) {
                        MesaJ804CapNote(B, 143U, 0);
                    } else {
                        mesa_bio_result_t err_res;
                        RtlZeroMemory(&err_res, sizeof(err_res));
                        err_res.verdict       = MESA_BIO_VERDICT_RETRY;
                        err_res.faction       = B->CaptureFaction;
                        err_res.slot          = MESA_BIO_SLOT_NONE;
                        err_res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
                        err_res.sequence      = ++B->ResultSequence;
                        B->DiagCapStep = 144U;
                        MesaJ804CompleteCapture(B, &err_res);
                    }
                } else if (st.state == MESA_SENSOR_STATE_IDLE) {
                    /* Re-arm if the sensor unexpectedly dropped back to IDLE while armed. */
                    (void)MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_start_capture);
                }
            }
        }
    }

    if ((B->CaptureArmed || B->PresenceArmed) &&
        B->base.host != NULL && B->base.host->arm_timer != NULL) {
        (void)B->base.host->arm_timer(B->base.host_ctx, MESA_J804_POLL_TICK_MS);
    }
}

static const mesa_bio_backend_ops_t g_J804Ops = {
    "j804-sep",
    J804Init,
    J804Release,
    J804Reset,
    J804Status,
    J804BeginCapture,
    J804Cancel,
    J804Indicator,
    NULL,           /* no idle finger-detect (BM_OP_FINGER_DETECT_MODE); do not advertise WAKE */
    J804CommitSlot,
    J804DeleteSlot,
    J804DeleteAll,
    J804ListSlots,
    J804Tick
};

/* ------------------------------------------------------------------ */
/* Resource probing & mapping                                          */
/* ------------------------------------------------------------------ */

static VOID
MesaJ804UnmapWindow(MESA_J804_RES_WIN *Win)
{
    if (Win->Va != NULL) {
        MmUnmapIoSpace(Win->Va, Win->Size);
        Win->Va = NULL;
    }
    Win->Size = 0U;
    Win->Phys.QuadPart = 0LL;
}

VOID
MesaJ804Unmap(
    _Inout_ PMESA_J804_BACKEND Backend
    )
{
    if (Backend == NULL)
        return;

    MesaJ804UnmapWindow(&Backend->MboxWin);
    MesaJ804UnmapWindow(&Backend->SpiWin);
    MesaJ804UnmapWindow(&Backend->GpioWin);
    MesaJ804UnmapWindow(&Backend->HandoffWin);
    MesaJ804UnmapWindow(&Backend->ArenaWin);
    mesa_secure_zero(&Backend->Handoff, sizeof(Backend->Handoff));
    Backend->HwMapped = FALSE;
}

static int
MesaJ804LoadHandoff(
    _Inout_ PMESA_J804_BACKEND Backend,
    _In_    const VOID        *HandoffVa,
    _In_    SIZE_T             HandoffSize
    )
{
    if (Backend == NULL || HandoffVa == NULL || HandoffSize < sizeof(mesa_j804_handoff_t))
        return MESA_BIO_EINVAL;

    KeMemoryBarrier();
    RtlCopyMemory(&Backend->Handoff, HandoffVa, sizeof(Backend->Handoff));
    if (mesa_j804_validate_handoff(&Backend->Handoff, (size_t)HandoffSize) != MESA_BIO_OK) {
        mesa_secure_zero(&Backend->Handoff, sizeof(Backend->Handoff));
        return MESA_BIO_EIO;
    }
    Backend->IsR3     = ((Backend->Handoff.flags & MESA_J804_FLAG_SENSOR_R3) != 0U) ? TRUE : FALSE;
    Backend->SpiMode2 = mesa_j804_handoff_spi_mode2(Backend->Handoff.flags) ? TRUE : FALSE;
    Backend->ColdBoot = ((Backend->Handoff.flags & MESA_J804_FLAG_COLD_BOOT) != 0U) ? TRUE : FALSE;
    Backend->Sepos13  = ((Backend->Handoff.flags & MESA_J804_FLAG_SEPOS13) != 0U) ? TRUE : FALSE;

    /* Native xART write window, when EL2 published one (Windows owns the SSD). */
    Backend->XartWindowValid = FALSE;
    RtlZeroMemory(&Backend->XartWindow, sizeof(Backend->XartWindow));
    if ((Backend->Handoff.flags & MESA_J804_FLAG_XART_NATIVE_WINDOW) != 0U &&
        (Backend->Handoff.flags & MESA_J804_FLAG_XART_FOUND) != 0U &&
        HandoffSize >= MESA_J804_XART_WINDOW_OFFSET + sizeof(mesa_j804_xart_window_t)) {
        RtlCopyMemory(&Backend->XartWindow,
                      (const UCHAR *)HandoffVa + MESA_J804_XART_WINDOW_OFFSET,
                      sizeof(Backend->XartWindow));
        Backend->XartWindowValid =
            mesa_j804_validate_xart_window(&Backend->XartWindow,
                                           Backend->Handoff.xart_gl_blocks) == MESA_BIO_OK;
    }
    return MESA_BIO_OK;
}

NTSTATUS
MesaJ804ProbeAndMap(
    _Out_ PMESA_J804_BACKEND Backend,
    _In_  WDFDEVICE          Device,
    _In_  WDFCMRESLIST       ResourcesTranslated
    )
{
    ULONG count;
    ULONG i;
    ULONG memIdx = 0U;
    MESA_J804_RES_WIN wins[MESA_J804_EXPECTED_RES_COUNT];

    RtlZeroMemory(Backend, sizeof(*Backend));
    RtlZeroMemory(wins, sizeof(wins));
    Backend->Device = Device;

    if (ResourcesTranslated == NULL)
        return STATUS_NOT_FOUND;

    count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (i = 0U; i < count && memIdx < MESA_J804_EXPECTED_RES_COUNT; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc == NULL)
            continue;

        if (desc->Type == CmResourceTypeMemory) {
            wins[memIdx].Phys = desc->u.Memory.Start;
            wins[memIdx].Size = (SIZE_T)desc->u.Memory.Length;
            memIdx++;
        } else if (desc->Type == CmResourceTypeMemoryLarge) {
            ULONGLONG len64 = RtlCmDecodeMemIoResource(desc, NULL);
            wins[memIdx].Phys = desc->u.Memory40.Start;
            wins[memIdx].Size = (SIZE_T)len64;
            memIdx++;
        }
    }

    if (memIdx < MESA_J804_EXPECTED_RES_COUNT)
        return STATUS_NOT_FOUND;

    /* Map Window 3 (EL2 handoff RO) first and validate MESAJ804 signature. */
    if (wins[3].Size < sizeof(mesa_j804_handoff_t))
        return STATUS_NOT_FOUND;

    wins[3].Va = MmMapIoSpaceEx(wins[3].Phys, wins[3].Size,
                                PAGE_READONLY | PAGE_WRITECOMBINE);
    if (wins[3].Va == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (MesaJ804LoadHandoff(Backend, wins[3].Va, wins[3].Size) != MESA_BIO_OK) {
        MmUnmapIoSpace(wins[3].Va, wins[3].Size);
        return STATUS_NOT_FOUND;
    }

    /* Map MMIO Windows 0..2 as Device-nGnRnE (PAGE_NOCACHE) and Window 4
     * (4 MiB SEP DMA arena in DRAM) as Normal-NC (PAGE_WRITECOMBINE) so
     * unaligned RtlCopyMemory/memcpy never faults on ARM64 while staying
     * completely uncached for dart-sep DMA coherency. */
    wins[0].Va = MmMapIoSpaceEx(wins[0].Phys, wins[0].Size, PAGE_READWRITE | PAGE_NOCACHE);
    wins[1].Va = MmMapIoSpaceEx(wins[1].Phys, wins[1].Size, PAGE_READWRITE | PAGE_NOCACHE);
    wins[2].Va = MmMapIoSpaceEx(wins[2].Phys, wins[2].Size, PAGE_READWRITE | PAGE_NOCACHE);
    wins[4].Va = MmMapIoSpaceEx(wins[4].Phys, wins[4].Size, PAGE_READWRITE | PAGE_WRITECOMBINE);

    if (wins[0].Va == NULL || wins[1].Va == NULL ||
        wins[2].Va == NULL || wins[4].Va == NULL ||
        wins[4].Size < MESA_J804_MIN_ARENA_SIZE) {
        for (i = 0U; i < MESA_J804_EXPECTED_RES_COUNT; i++)
            MesaJ804UnmapWindow(&wins[i]);
        mesa_secure_zero(&Backend->Handoff, sizeof(Backend->Handoff));
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Backend->MboxWin    = wins[0];
    Backend->SpiWin     = wins[1];
    Backend->GpioWin    = wins[2];
    Backend->HandoffWin = wins[3];
    Backend->ArenaWin   = wins[4];
    Backend->HwMapped   = TRUE;

    MesaJ804QueryAcpiBoardName(Backend);

    return STATUS_SUCCESS;
}

mesa_bio_backend_t *
mesa_bio_j804_construct(
    _Inout_ PMESA_J804_BACKEND Backend
    )
{
    Backend->base.ops = &g_J804Ops;
    return &Backend->base;
}

/*
 * Before a new enrolment: delete enclave identities in Windows' own context
 * that no Windows index record maps to. Nothing can match or remove them, and
 * they would take an enclave slot and confuse slot numbering.
 */
VOID
MesaJ804PruneOrphans(
    _Inout_ PMESA_J804_BACKEND B,
    _In_    const mesa_bio_index_t *Index
    )
{
    uint8_t s2;
    size_t r;

    if (B == NULL || Index == NULL || !B->SbioReady || !B->KsDesignated)
        return;
    (void)MesaJ804RefreshSlots(B);
    for (s2 = 0U; s2 < MESA_BIO_MAX_SLOTS; s2++) {
        BOOLEAN used = FALSE;
        if (!B->SlotMap[s2].Valid)
            continue;
        for (r = 0U; r < MESA_BIO_MAX_RECORDS && !used; r++)
            used = Index->records[r].in_use && Index->records[r].slot == s2;
        if (!used) {
            B->DiagOrphansPruned++;
            (void)J804DeleteSlot(B, 0U, s2);
        }
    }
}

BOOLEAN
MesaJ804NeedsColdRestart(
    _Inout_ PMESA_J804_BACKEND B
    )
{
    UINT64 hvcBlocks = 0ULL;
    UINT64 hvcFlags = 0ULL;

    if (B == NULL || !B->HwMapped)
        return FALSE;

    if (!MesaJ804HvcCall(MESA_J804_HVC_OP_INFO, 0ULL, 0ULL, &hvcBlocks, &hvcFlags))
        return FALSE;

    if ((hvcFlags & MESA_J804_HVC_INFO_SHMEM_SENT) != 0ULL)
        return FALSE;

    /*
     * Aura Boot #2 freshly cold-booted SEP (S4 hibernate / Fast Startup).
     * Clear hardware-live flags and reset the per-boot one-shot shmem guard so
     * an async in-place re-attach (or fallback PnP restart) re-attaches SEP
     * and re-powers SPI2/Mesa cleanly. Avoid filesystem I/O here in D0Entry.
     */
    B->SensorReady = FALSE;
    B->SbioReady   = FALSE;
    B->SepAttached = FALSE;
    B->OolReady    = FALSE;
    B->ScrdReady   = FALSE;
    B->AcmOpen     = FALSE;
    B->CaptureArmed = FALSE;
    B->SensorState = MESA_BIO_SENSOR_FAILURE;
    (void)InterlockedExchange(&g_J804WarmShmemSent, 0);
    MesaJ804LogMsg(B, "j804: D0Entry detected cold S4 boot (SHMEM_SENT=0); scheduling in-place re-attach");
    return TRUE;
}

int
MesaJ804ColdReattachInPlace(
    _Inout_ PMESA_J804_BACKEND B
    )
{
    mesa_bio_backend_t savedBase;
    WDFDEVICE savedDevice;
    MESA_J804_RES_WIN savedMbox, savedSpi, savedGpio, savedHandoffWin, savedArena;
    mesa_xart_store_t *savedXartStore;
    uint8_t *savedTransferBuf;
    SIZE_T savedTransferBufSize;
    uint8_t *savedKsImg;
    uint8_t *savedKsResp;
    uint32_t savedResultSeq;
    WCHAR savedAcpiBoardName[MESA_J804_BOARD_NAME_MAX + 1U];
    ULONGLONG t0, tSep, tKs, tSensor;
    int rc = MESA_BIO_EIO;
    int sensor_rc = MESA_BIO_EIO;
    char line[192];

    if (B == NULL || !B->HwMapped ||
        B->MboxWin.Va == NULL || B->SpiWin.Va == NULL ||
        B->GpioWin.Va == NULL || B->HandoffWin.Va == NULL ||
        B->ArenaWin.Va == NULL || B->XartStore == NULL ||
        B->TransferBuf == NULL || B->KsImg == NULL || B->KsResp == NULL) {
        return MESA_BIO_EINVAL;
    }

    t0 = MesaJ804NowMs();

    /* Preserve mappings, buffers, and host callbacks; zero all volatile runtime state. */
    savedBase            = B->base;
    savedDevice          = B->Device;
    savedMbox            = B->MboxWin;
    savedSpi             = B->SpiWin;
    savedGpio            = B->GpioWin;
    savedHandoffWin      = B->HandoffWin;
    savedArena           = B->ArenaWin;
    savedXartStore       = B->XartStore;
    savedTransferBuf     = B->TransferBuf;
    savedTransferBufSize = B->TransferBufSize;
    savedKsImg           = B->KsImg;
    savedKsResp          = B->KsResp;
    savedResultSeq       = B->ResultSequence;
    RtlCopyMemory(savedAcpiBoardName, B->AcpiBoardName, sizeof(savedAcpiBoardName));

    mesa_secure_zero(B, sizeof(*B));

    B->base            = savedBase;
    B->Device          = savedDevice;
    B->MboxWin         = savedMbox;
    B->SpiWin          = savedSpi;
    B->GpioWin         = savedGpio;
    B->HandoffWin      = savedHandoffWin;
    B->ArenaWin        = savedArena;
    B->HwMapped        = TRUE;
    B->XartStore       = savedXartStore;
    B->TransferBuf     = savedTransferBuf;
    B->TransferBufSize = savedTransferBufSize;
    B->KsImg           = savedKsImg;
    B->KsResp          = savedKsResp;
    B->ResultSequence  = savedResultSeq;
    RtlCopyMemory(B->AcpiBoardName, savedAcpiBoardName, sizeof(B->AcpiBoardName));
    B->SensorState     = MESA_BIO_SENSOR_FAILURE;

    (void)InterlockedExchange(&g_J804WarmShmemSent, 0);

    if (MesaJ804LoadHandoff(B, B->HandoffWin.Va, B->HandoffWin.Size) != MESA_BIO_OK) {
        MesaJ804FileLog(B, "j804: S4 in-place re-attach: handoff refresh failed");
        return MESA_BIO_EIO;
    }

    MesaJ804ReadRegistryPolicy(B);

    rc = MesaJ804AttachSep(B);
    tSep = MesaJ804NowMs();
    if (rc != MESA_BIO_OK) {
        MesaJ804PublishDiag(B, rc, sensor_rc);
        (void)RtlStringCbPrintfA(line, sizeof(line),
                                 "j804: S4 in-place re-attach SEP failed rc=%d in %llu ms",
                                 rc, (unsigned long long)(tSep - t0));
        MesaJ804FileLog(B, line);
        return rc;
    }

    MesaJ804KsBringup(B);
    tKs = MesaJ804NowMs();

    sensor_rc = MesaJ804BringupSensor(B);
    if (sensor_rc == MESA_BIO_OK)
        (void)MesaJ804RefreshSlots(B);
    tSensor = MesaJ804NowMs();

    MesaJ804PublishDiag(B, rc, sensor_rc);
    (void)RtlStringCbPrintfA(
        line, sizeof(line),
        "j804: S4 in-place re-attach done total=%llu ms (sep=%llu[pA=%u/%u,pB=%u/%u] ks=%llu sensor=%llu sep_rc=%d sensor_rc=%d)",
        (unsigned long long)(tSensor - t0),
        (unsigned long long)(tSep - t0),
        B->DiagPhaseAMs, B->DiagPhaseARx,
        B->DiagPhaseBMs, B->DiagPhaseBRx,
        (unsigned long long)(tKs - tSep),
        (unsigned long long)(tSensor - tKs),
        rc, sensor_rc);
    MesaJ804FileLog(B, line);

    return (sensor_rc == MESA_BIO_OK) ? MESA_BIO_OK : sensor_rc;
}
