/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioJ804.c — KMDF J804 (T8152 / Apple M6) Touch ID backend.
 *
 * Implements:
 *   - 5-window ACPI resource mapping (MmMapIoSpaceEx, non-executable)
 *   - Paired 64-bit SEP post-office mailbox transport & inline xARM service
 *   - J8XART HVC client with Stage 1 read-only default (XartWrites == 0) and
 *     Stage 2 xart_guard-protected writes (XartWrites == 1)
 *   - Apple SPI2 (spi-1,spimc) polled controller with 20 ns HW CS & mode 2
 *   - Mesa V3 (0x3356) power-cycle, nonce-session authentication, patch load,
 *     encrypted parameter exchange, and runtime calibration/MSRK loading
 *   - WBDI verification, identification, enrollment, presence, and template ops
 */

#include "AppleMesaBioJ804.h"

#include <ntstrsafe.h>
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
#define MESA_J804_SENSOR_OFF_MS         10U
#define MESA_J804_SENSOR_ON_MS          7U
#define MESA_J804_FW_MAX_BYTES          (2U * 1024U * 1024U)

/*
 * Per-Mac calibration files, loaded at runtime (never embedded):
 * aurora-firmware\apple\<kind>-<board>.bin. The board comes from the EL2
 * handoff's board_tag (0 = j804).
 */
#define MESA_J804_FW_DIR L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\"

static VOID MesaJ804BoardName(const mesa_j804_handoff_t *H, WCHAR Out[5])
{
    uint32_t tag = (H != NULL) ? H->board_tag : 0U;
    ULONG i;

    Out[0] = L'j'; Out[1] = L'8'; Out[2] = L'0'; Out[3] = L'4'; Out[4] = L'\0';
    if (tag == 0U)
        return;
    for (i = 0U; i < 4U; i++) {
        char c = (char)((tag >> (8U * i)) & 0xFFU);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
            return;
    }
    for (i = 0U; i < 4U; i++)
        Out[i] = (WCHAR)((tag >> (8U * i)) & 0xFFU);
}

static NTSTATUS MesaJ804FwPath(PMESA_J804_BACKEND B, PCWSTR Kind,
                               WCHAR *Out, size_t Cch)
{
    WCHAR board[5];

    MesaJ804BoardName(&B->Handoff, board);
    return RtlStringCchPrintfW(Out, Cch, MESA_J804_FW_DIR L"%ws-%ws.bin", Kind, board);
}

/* Per-boot one-shot guard: EP_SHMEM (0xFE) must never be sent twice in one boot. */
static volatile LONG g_J804WarmShmemSent = 0;

/* ------------------------------------------------------------------ */
/* Timing & logging helpers (no sensitive data ever logged)            */
/* ------------------------------------------------------------------ */

static ULONGLONG MesaJ804NowMs(void)
{
    return KeQueryInterruptTime() / 10000ULL;
}

static uint64_t MesaJ804NowNs(void)
{
    return KeQueryInterruptTime() * 100ULL;
}

static VOID MesaJ804SleepMs(ULONG Ms)
{
    LARGE_INTEGER interval;

    if (Ms == 0U)
        return;
    interval.QuadPart = -((LONGLONG)Ms * 10000LL);
    (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static VOID MesaJ804LogMsg(PMESA_J804_BACKEND B, const char *Msg)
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
    DECLARE_CONST_UNICODE_STRING(valWrites, L"XartWrites");
    DECLARE_CONST_UNICODE_STRING(valGuard,  L"XartGuardLevel");

    /* Stage 1 safe default: strictly read-only, guard level 1. */
    B->XartWritesRequested = 0U;
    B->XartGuardLevel      = 1U;

    st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(st))
        return;

    if (NT_SUCCESS(WdfRegistryQueryULong(key, &valWrites, &val)))
        B->XartWritesRequested = (val != 0U) ? 1U : 0U;

    if (NT_SUCCESS(WdfRegistryQueryULong(key, &valGuard, &val))) {
        /* Never permit guard level 0 on J804 multi-OS gigalocker. */
        B->XartGuardLevel = (val >= 2U) ? 2U : 1U;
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

    /* Hard gate: Stage 1 (XartWrites == 0) must NEVER invoke ARM_WRITES. */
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

    /* Hard gate: Stage 1 (XartWrites == 0) must NEVER invoke WRITE_BLOCK. */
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

    /* CS high (inactive), reset FIFOs, mode 2 (CPOL=1, CPHA=0), polled, 8-bit. */
    MesaJ804SpiWrite(B, APPLE_SPI_PIN, APPLE_SPI_PIN_CS);
    MesaJ804SpiMask(B, APPLE_SPI_SHIFTCFG, APPLE_SPI_SHIFTCFG_OVERRIDE_CS, 0U);
    MesaJ804SpiMask(B, APPLE_SPI_PINCFG, APPLE_SPI_PINCFG_CS_IDLE_VAL,
                    APPLE_SPI_PINCFG_KEEP_CS);
    MesaJ804SpiWrite(B, APPLE_SPI_CTRL,
                     APPLE_SPI_CTRL_RX_RESET | APPLE_SPI_CTRL_TX_RESET);
    MesaJ804SpiWrite(B, APPLE_SPI_CFG,
                     APPLE_SPI_CFG_CPOL |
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

static int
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

static ULONG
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

    deadline = MesaJ804NowMs() + MESA_J804_MBOX_TIMEOUT_MS;
    while (!B->CtrlReplyReady) {
        (void)MesaJ804PumpMailbox(B, 32U);
        if (B->CtrlReplyReady)
            break;
        if (MesaJ804NowMs() > deadline) {
            B->CtrlWaitActive = FALSE;
            return MESA_BIO_ETIMEDOUT;
        }
        MesaJ804SleepMs(1U);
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
    BOOLEAN landed = FALSE;

    for (attempt = 0U; attempt < 200U; attempt++) {
        if (attempt > 0U)
            MesaJ804SleepMs(1U);
        KeMemoryBarrier();
        RtlCopyMemory(hdr, out_ool, MESA_GT_HEADER_LEN);
        if (mesa_j804_gt_header_landed(hdr, Marker, MESA_SBIO_POISON_OUT)) {
            landed = TRUE;
            break;
        }
    }

    if (!landed) {
        RtlFillMemory(out_ool, MESA_GT_HEADER_LEN, MESA_SBIO_POISON_OUT);
        KeMemoryBarrier();
        return MESA_BIO_EIO;
    }

    mesa_j804_gt_decode(hdr, PktOut);
    return MESA_BIO_OK;
}

static int
MesaJ804SbioTransfer(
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
            deadline = MesaJ804NowMs() + MESA_J804_SBIO_TIMEOUT_MS;
            while (B->SbioGrants == 0U && !B->SbioReplyReady) {
                (void)MesaJ804PumpMailbox(B, 32U);
                if (B->SbioGrants > 0U || B->SbioReplyReady)
                    break;
                if (MesaJ804NowMs() > deadline) {
                    B->SbioWaitActive = FALSE;
                    return MESA_BIO_ETIMEDOUT;
                }
                MesaJ804SleepMs(1U);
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

        deadline = MesaJ804NowMs() + MESA_J804_SBIO_TIMEOUT_MS;
        while (!B->SbioReplyReady) {
            (void)MesaJ804PumpMailbox(B, 32U);
            if (B->SbioReplyReady)
                break;
            if (MesaJ804NowMs() > deadline) {
                B->SbioWaitActive = FALSE;
                return MESA_BIO_ETIMEDOUT;
            }
            MesaJ804SleepMs(1U);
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

static int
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

static int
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

    deadline = MesaJ804NowMs() + MESA_J804_MBOX_TIMEOUT_MS;
    while (!B->ScrdReplyReady) {
        (void)MesaJ804PumpMailbox(B, 32U);
        if (B->ScrdReplyReady)
            break;
        if (MesaJ804NowMs() > deadline) {
            B->ScrdWaitActive = FALSE;
            return MESA_BIO_ETIMEDOUT;
        }
        MesaJ804SleepMs(1U);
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
    ULONG attempt;

    for (attempt = 0U; attempt < 200U; attempt++) {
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
        MesaJ804SleepMs(5U);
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
    RtlZeroMemory(&io, sizeof(io));
    io.ctx                = B;
    io.read_block         = MesaJ804XartReadBlockCb;
    io.write_block        = MesaJ804XartWriteBlockCb;
    io.arm_writes         = MesaJ804XartArmWritesCb;
    io.load_owned_list    = MesaJ804LoadOwnedListCb;
    io.append_owned_entry = MesaJ804AppendOwnedEntryCb;

    rc = mesa_xart_store_open(B->XartStore, &io,
                              (uint32_t)hvcBlocks,
                              (B->XartWritesRequested != 0U &&
                               (hvcFlags & MESA_J804_HVC_INFO_WRITE_OK) != 0ULL) ? 1 : 0,
                              (uint8_t)B->XartGuardLevel,
                              B->Handoff.win_os_uuid);
    if (rc != MESA_BIO_OK) {
        MesaJ804LogMsg(B, "j804: xART gigalocker validation failed");
        return rc;
    }
    B->DiagXartValid = B->XartStore->valid_records;

    /* 2. Build 256 KiB warm-attach shmem table and send one-shot EP_SHMEM. */
    B->DiagSepStep = 3U;
    if ((hvcFlags & MESA_J804_HVC_INFO_SHMEM_SENT) == 0ULL &&
        InterlockedCompareExchange(&g_J804WarmShmemSent, 1, 0) == 0) {
        const uint8_t *lpol = (const uint8_t *)B->HandoffWin.Va + B->Handoff.lpol_offset;
        const uint8_t *ibot = (const uint8_t *)B->HandoffWin.Va + B->Handoff.ibot_offset;
        mesa_j804_msg_t reg_msg;

        rc = mesa_j804_build_shmem((uint8_t *)B->ArenaWin.Va + MESA_J804_ARENA_SHMEM_OFF,
                                   MESA_J804_ARENA_SHMEM_SIZE,
                                   lpol, (size_t)B->Handoff.lpol_size,
                                   ibot, (size_t)B->Handoff.ibot_size);
        if (rc != MESA_BIO_OK)
            return rc;

        KeMemoryBarrier();
        rc = mesa_j804_encode_shmem_reg(B->Handoff.arena_dva + MESA_J804_ARENA_SHMEM_OFF,
                                        MESA_J804_ARENA_SHMEM_SIZE, &reg_msg);
        if (rc != MESA_BIO_OK)
            return rc;

        B->DiagSepStep = 4U;
        rc = MesaJ804MboxSend(B, reg_msg);
        if (rc != MESA_BIO_OK)
            return rc;
    } else {
        (void)InterlockedExchange(&g_J804WarmShmemSent, 1);
    }

    /* 3. Phase A settle: drain initial discovery burst (deferring OP_QUERY_PROTECTED). */
    B->DiagSepStep = 5U;
    {
        ULONGLONG start = MesaJ804NowMs();
        ULONGLONG deadline = start + 2500ULL;
        ULONGLONG lastRx = start;
        ULONG seenRx = B->DiagRxCount;

        while (MesaJ804NowMs() < deadline) {
            (void)MesaJ804PumpMailbox(B, 64U);
            if (B->DiagRxCount != seenRx) {
                seenRx = B->DiagRxCount;
                lastRx = MesaJ804NowMs();
            }
            if ((B->EpXarm || B->HasDeferredXarmQuery) &&
                (MesaJ804NowMs() - lastRx) >= 250ULL) {
                break;
            }
            MesaJ804SleepMs(5U);
        }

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
        ULONGLONG deadline = start + 4000ULL;
        ULONGLONG lastRx = start;
        ULONG seenRx = B->DiagRxCount;

        while (MesaJ804NowMs() < deadline) {
            (void)MesaJ804PumpMailbox(B, 64U);
            if (B->DiagRxCount != seenRx) {
                seenRx = B->DiagRxCount;
                lastRx = MesaJ804NowMs();
            }
            if (B->EpSbio && (MesaJ804NowMs() - lastRx) >= 300ULL)
                break;
            MesaJ804SleepMs(5U);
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

    /* Pump any remaining xARM requests before SBIO INIT_COMM. */
    MesaJ804SleepMs(10U);
    (void)MesaJ804PumpMailbox(B, 64U);

    /* 7. Initialize SBIO communication (T8152 nonce-session = word 6). */
    B->DiagSepStep = 10U;
    {
        uint8_t init_word[4];
        mesa_le32_write(init_word, MESA_SBIO_INIT_COMM_NONCE_V3);
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_INIT_COMM, init_word, sizeof(init_word),
                                B->TransferBuf, B->TransferBufSize, NULL);
        if (rc != MESA_BIO_OK) {
            MesaJ804LogMsg(B, "j804: SBIO INIT_COMM failed");
            return rc;
        }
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
MesaJ804BringupSensor(PMESA_J804_BACKEND B)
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

    /* PLATFORM_IDENTITY (0x48) + REGISTER_SENSOR (0x80) */
    B->DiagSepStep = 21U;
    rc = MesaJ804ReadPlatformSerial(B, platform_id);
    if (rc != MESA_BIO_OK) {
        MesaJ804LogMsg(B, "j804: SMBIOS platform serial unavailable");
        B->SensorState = MESA_BIO_SENSOR_NOT_CALIBRATED;
        return rc;
    }
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_PLATFORM_IDENTITY,
                            platform_id, sizeof(platform_id), NULL, 0U, NULL);
    mesa_secure_zero(platform_id, sizeof(platform_id));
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

    /* Read SPI sensor serial (0x70) and session nonce (0x35). */
    B->DiagSepStep = 22U;
    rc = MesaJ804SensorDrainStale(B);
    if (rc != MESA_BIO_OK) return rc;
    rc = MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_get_serial);
    if (rc != MESA_BIO_OK) return rc;
    rc = MesaJ804SensorReadFrameCrc(B, MESA_SENSOR_SERIAL_REPLY_LEN,
                                    MESA_SENSOR_REPLY_DATA_OFFSET,
                                    serial, sizeof(serial));
    if (rc != MESA_BIO_OK) return rc;

    rc = MesaJ804SensorDrainStale(B);
    if (rc != MESA_BIO_OK) return rc;
    rc = MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_get_nonce);
    if (rc != MESA_BIO_OK) return rc;
    rc = MesaJ804SensorReadFrameCrc(B, MESA_SENSOR_NONCE_REPLY_LEN,
                                    MESA_SENSOR_REPLY_DATA_OFFSET,
                                    nonce, sizeof(nonce));
    if (rc != MESA_BIO_OK) return rc;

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
        mesa_secure_zero(nonce, sizeof(nonce));
        return MESA_BIO_EIO;
    }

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
        WCHAR msrkPath[128];

        if (!NT_SUCCESS(MesaJ804FwPath(B, L"msrk", msrkPath, RTL_NUMBER_OF(msrkPath))) ||
            !NT_SUCCESS(MesaJ804LoadFirmwareFile(msrkPath, &msrkBuf, &msrkLen))) {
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

    /* SESSION_SHARE (0x15) -> SPI 0x72 -> SESSION_COMMIT (0x16) */
    B->DiagSepStep = 25U;
    {
        uint8_t mode_le[4];
        mesa_le32_write(mode_le, MESA_SBIO_SESSION_MODE_V3);
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_SESSION_SHARE,
                                mode_le, sizeof(mode_le),
                                share, sizeof(share), &rx_len);
        if (rc != MESA_BIO_OK || rx_len != sizeof(share))
            return MESA_BIO_EIO;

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
                                chal, sizeof(chal), &rx_len);
        if (rc != MESA_BIO_OK || rx_len != sizeof(chal))
            return MESA_BIO_EIO;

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
        MesaJ804SleepMs(5U);
        /* Poll sensor status once after SETUP_PATCH_ENABLE so the bootloader
         * finishes preparing its receive window before the patch transfer. */
        (void)MesaJ804SensorGetStatus(B, &st);

        rc = MesaJ804SpiXferTx(B, B->TransferBuf, rx_len);
        mesa_secure_zero(B->TransferBuf, rx_len);
        if (rc != MESA_BIO_OK) return rc;

        for (i = 0U; i < 100U; i++) {
            MesaJ804SleepMs(5U);
            if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK &&
                mesa_j804_sensor_status_patch_ack(&st) == MESA_SENSOR_PATCH_ACCEPTED) {
                patched = TRUE;
                break;
            }
        }
        if (!patched) {
            MesaJ804LogMsg(B, "j804: sensor did not acknowledge patch");
            return MESA_BIO_EIO;
        }
    }

    /* COVERAGE_PARAMS (0x5D), OPERATION_PARAMS (0x5C), TRANSPARENT_CHANNEL (0x6A) */
    B->DiagSepStep = 28U;
    {
        uint8_t zero4[4] = { 0U, 0U, 0U, 0U };
        size_t cov_len = 0U, op_len = 0U, tr_len = 0U;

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
    }

    /* MODULE_CHALLENGE (0x31) -> SPI 0x55 -> read 0x4B/0x4F -> MODULE_COMMIT (0x32) */
    B->DiagSepStep = 29U;
    {
        static const uint32_t kModLens[2] = {
            MESA_SENSOR_MODULE_REPLY_LEN0, MESA_SENSOR_MODULE_REPLY_LEN1
        };
        uint32_t found = 0U;
        uint8_t mod_rx[MESA_SENSOR_MAX_REPLY_LEN];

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
    }

    /* LOAD_CALIBRATION (0x5B, source=6) from aurora-firmware\apple\mesacal-<board>.bin */
    B->DiagSepStep = 30U;
    {
        PVOID calBuf = NULL;
        SIZE_T calLen = 0U;
        uint8_t *payload = NULL;
        WCHAR calPath[128];

        if (!NT_SUCCESS(MesaJ804FwPath(B, L"mesacal", calPath, RTL_NUMBER_OF(calPath))) ||
            !NT_SUCCESS(MesaJ804LoadFirmwareFile(calPath, &calBuf, &calLen))) {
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
        mesa_le32_write(payload, MESA_SBIO_CALIB_SOURCE_V3);
        RtlCopyMemory(payload + 4U, calBuf, calLen);
        mesa_secure_zero(calBuf, calLen);
        ExFreePoolWithTag(calBuf, MESA_J804_POOL_TAG);

        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_LOAD_CALIBRATION,
                                payload, (size_t)(calLen + 4U), NULL, 0U, NULL);
        mesa_secure_zero(payload, calLen + 4U);
        ExFreePoolWithTag(payload, MESA_J804_POOL_TAG);
        if (rc != MESA_BIO_OK)
            return rc;
        B->Calibrated = TRUE;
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
    MesaJ804LogMsg(B, "j804: Mesa V3 sensor calibrated and ready");
    return MESA_BIO_OK;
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
    size_t i;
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

    RtlZeroMemory(B->SlotMap, sizeof(B->SlotMap));
    for (i = 0U; i < count && i < MESA_BIO_MAX_SLOTS; i++) {
        B->SlotMap[i].Valid = TRUE;
        RtlCopyMemory(B->SlotMap[i].Uuid, ids[i].uuid, 16U);
    }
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
    B->CaptureArmed = FALSE;
    (void)MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_pause_capture);
    if (B->CapturePurpose != MESA_BIO_PURPOSE_ENROLL) {
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_MATCH_CANCEL, NULL, 0U, NULL, 0U, NULL);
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
    int rc;

    RtlZeroMemory(&res, sizeof(res));
    res.faction  = B->CaptureFaction;
    res.slot     = MESA_BIO_SLOT_NONE;
    res.sequence = ++B->ResultSequence;

    if (FrameLen == 0U || FrameLen > MESA_SENSOR_MAX_CAPTURE_LEN ||
        FrameLen > B->TransferBufSize) {
        res.verdict       = MESA_BIO_VERDICT_RETRY;
        res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
        MesaJ804CompleteCapture(B, &res);
        return;
    }

    rc = MesaJ804SensorReadReady(B, FrameLen, B->TransferBuf, B->TransferBufSize);
    if (rc != MESA_BIO_OK) {
        mesa_secure_zero(B->TransferBuf, FrameLen);
        res.verdict       = MESA_BIO_VERDICT_RETRY;
        res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
        MesaJ804CompleteCapture(B, &res);
        return;
    }

    /* PREPARE_IMAGE (0x23) -> IMAGE_INIT (0x06) -> RELAY_CAPTURE (0x65) */
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_PREPARE_IMAGE, NULL, 0U, NULL, 0U, NULL);
    if (rc == MESA_BIO_OK) {
        init_len = mesa_j804_sbio_build_image_init(
            init_body, sizeof(init_body),
            for_enrol, 1, 1, ++B->CaptureCounter,
            MESA_SBIO_USER_ID_DEFAULT, MesaJ804NowNs(),
            (!for_enrol && B->AcmOpen) ? B->AcmHandle : NULL);
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_IMAGE_INIT,
                                init_body, init_len, NULL, 0U, NULL);
    }
    if (rc == MESA_BIO_OK) {
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_RELAY_CAPTURE,
                                B->TransferBuf, (size_t)FrameLen, NULL, 0U, NULL);
    }
    mesa_secure_zero(B->TransferBuf, FrameLen);

    if (rc != MESA_BIO_OK) {
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_IMAGE_CLEANUP, NULL, 0U, NULL, 0U, NULL);
        res.verdict = MESA_BIO_VERDICT_ERROR;
        MesaJ804CompleteCapture(B, &res);
        return;
    }

    /* IMAGE_ASSESSMENT (0x07) */
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_ASSESSMENT, NULL, 0U,
                            B->TransferBuf, B->TransferBufSize, &rx_len);
    if (rc != MESA_BIO_OK ||
        mesa_j804_sbio_parse_assessment(B->TransferBuf, rx_len, &assess) != MESA_BIO_OK) {
        (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_IMAGE_CLEANUP, NULL, 0U, NULL, 0U, NULL);
        res.verdict       = MESA_BIO_VERDICT_RETRY;
        res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
        MesaJ804CompleteCapture(B, &res);
        return;
    }

    if ((for_enrol && !assess.usable_for_enrol) ||
        (!for_enrol && !assess.usable_for_match)) {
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

        if (rc == MESA_BIO_OK && (sbio_err & 0xFFFFU) == MESA_SBIO_STATUS_OK &&
            mesa_j804_sbio_parse_enrol_result(B->TransferBuf, rx_len, &er) == MESA_BIO_OK) {
            B->EnrolLastProgress = er.progress_pct;
            res.verdict          = MESA_BIO_VERDICT_MATCH;
            res.slot             = B->CaptureSlot;
            res.captures_left    = er.complete ? 0U : MESA_BIO_CAPTURES_UNKNOWN;
            if (er.complete)
                (void)MesaJ804RefreshSlots(B);
        } else {
            res.verdict       = MESA_BIO_VERDICT_RETRY;
            res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
        }
        mesa_secure_zero(B->TransferBuf, rx_len);
    } else {
        mesa_j804_match_result_t mr;
        rc = MesaJ804SbioTransfer(B, MESA_SBIO_OP_MATCH_RESULT, NULL, 0U,
                                  &sbio_err, B->TransferBuf, B->TransferBufSize, &rx_len);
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

    rc = MesaJ804AttachSep(B);
    if (rc != MESA_BIO_OK) {
        MesaJ804PublishDiag(B, rc, sensor_rc);
        MesaJ804LogMsg(B, "j804: SEP attach incomplete; reporting sensor failure");
        return MESA_BIO_OK; /* Keep WBDI unit alive for diagnostics */
    }

    sensor_rc = MesaJ804BringupSensor(B);
    if (sensor_rc == MESA_BIO_OK)
        (void)MesaJ804RefreshSlots(B);

    MesaJ804PublishDiag(B, rc, sensor_rc);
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

    if (!B->SensorReady || !B->SbioReady)
        return MESA_BIO_EIO;
    if (B->CaptureArmed)
        return MESA_BIO_EBUSY;

    /* Open operation device list (0x7D) and optional SCRD ACM context. */
    {
        size_t rx_len = 0U;
        uint32_t dev_cnt = 0U;
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_OP_DEV_LIST, NULL, 0U,
                                B->TransferBuf, B->TransferBufSize, &rx_len);
        if (rc != MESA_BIO_OK ||
            mesa_j804_sbio_parse_op_device_count(B->TransferBuf, rx_len, &dev_cnt) != MESA_BIO_OK ||
            dev_cnt == 0U) {
            return MESA_BIO_EIO;
        }
    }

    if (Purpose != MESA_BIO_PURPOSE_ENROLL && B->ScrdReady) {
        uint8_t cmd[MESA_SCRD_MAX_CMD_LEN];
        uint8_t reply[64];
        size_t rlen = 0U;
        size_t clen = mesa_j804_scrd_build_create_tracked(cmd, MESA_SBIO_USER_ID_DEFAULT);

        MesaJ804CloseAcm(B);
        if (MesaJ804ScrdCall(B, cmd, clen, reply, sizeof(reply), &rlen, NULL) == MESA_BIO_OK &&
            mesa_j804_scrd_parse_tracked_create(reply, rlen, B->AcmHandle) == MESA_BIO_OK) {
            B->AcmOpen = TRUE;
            clen = mesa_j804_scrd_build_verify_unlock(cmd, B->AcmHandle,
                                                      MESA_SBIO_USER_ID_DEFAULT, 1);
            (void)MesaJ804ScrdCall(B, cmd, clen, reply, sizeof(reply), &rlen, NULL);
        }
        mesa_secure_zero(reply, sizeof(reply));
    }

    if (Purpose == MESA_BIO_PURPOSE_ENROLL && !B->EnrolSessionOpen) {
        uint8_t token[16];
        uint8_t body[MESA_SBIO_BEGIN_ENROL_LEN];
        size_t blen;

        RtlZeroMemory(token, sizeof(token));
        if (B->ScrdReady) {
            uint8_t cmd[MESA_SCRD_MAX_CMD_LEN];
            uint8_t reply[64];
            size_t rlen = 0U;
            size_t clen = mesa_j804_scrd_build_create_tracked(cmd, MESA_SBIO_USER_ID_DEFAULT);
            if (MesaJ804ScrdCall(B, cmd, clen, reply, sizeof(reply), &rlen, NULL) == MESA_BIO_OK &&
                mesa_j804_scrd_parse_tracked_create(reply, rlen, token) == MESA_BIO_OK) {
                clen = mesa_j804_scrd_build_verify_enrollment(cmd, token);
                (void)MesaJ804ScrdCall(B, cmd, clen, reply, sizeof(reply), &rlen, NULL);
            }
            mesa_secure_zero(reply, sizeof(reply));
        }

        blen = mesa_j804_sbio_build_begin_enrol(body, sizeof(body),
                                                MESA_SBIO_USER_ID_DEFAULT, 0U, token);
        mesa_secure_zero(token, sizeof(token));
        rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_BEGIN_ENROL, body, blen, NULL, 0U, NULL);
        mesa_secure_zero(body, sizeof(body));
        if (rc != MESA_BIO_OK)
            return rc;
        B->EnrolSessionOpen = TRUE;
    }

    rc = MesaJ804SensorCmd7(B, mesa_j804_sensor_cmd_start_capture);
    if (rc != MESA_BIO_OK)
        return rc;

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
    MesaJ804CloseAcm(B);
    return MESA_BIO_OK;
}

static int J804Indicator(void *Self, int On)
{
    UNREFERENCED_PARAMETER(Self);
    UNREFERENCED_PARAMETER(On);
    return MESA_BIO_OK;
}

static int J804SetPresence(void *Self, int Enable)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;

    if (!B->SensorReady)
        return MESA_BIO_ENOENT;

    B->PresenceArmed = Enable ? TRUE : FALSE;
    B->LastFingerOn  = FALSE;

    if (B->PresenceArmed) {
        if (B->base.host != NULL && B->base.host->arm_timer != NULL)
            (void)B->base.host->arm_timer(B->base.host_ctx, MESA_J804_POLL_TICK_MS);
    } else if (!B->CaptureArmed) {
        if (B->base.host != NULL && B->base.host->cancel_timer != NULL)
            B->base.host->cancel_timer(B->base.host_ctx);
    }
    return MESA_BIO_OK;
}

static int J804CommitSlot(void *Self, uint8_t Faction, uint8_t Slot)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;

    UNREFERENCED_PARAMETER(Faction);
    UNREFERENCED_PARAMETER(Slot);

    B->EnrolSessionOpen = FALSE;
    if (!B->SbioReady)
        return MESA_BIO_EIO;

    (void)MesaJ804RefreshSlots(B);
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
    if (!B->SlotMap[Slot].Valid)
        return MESA_BIO_OK;

    id.user_id = MESA_SBIO_USER_ID_DEFAULT;
    RtlCopyMemory(id.uuid, B->SlotMap[Slot].Uuid, 16U);
    mesa_j804_sbio_build_identity_v1(wire, &id);
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_DELETE_IDENTITY, wire, sizeof(wire),
                            NULL, 0U, NULL);
    mesa_secure_zero(wire, sizeof(wire));
    if (rc == MESA_BIO_OK)
        RtlZeroMemory(&B->SlotMap[Slot], sizeof(B->SlotMap[Slot]));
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

static VOID J804Tick(void *Self)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Self;
    mesa_j804_sensor_status_t st;

    if (!B->HwMapped || !B->SensorReady)
        return;

    (void)MesaJ804PumpMailbox(B, 32U);

    if (B->CaptureArmed) {
        if (MesaJ804NowMs() >= B->CaptureDeadlineMs) {
            mesa_bio_result_t timeout_res;
            RtlZeroMemory(&timeout_res, sizeof(timeout_res));
            timeout_res.verdict       = MESA_BIO_VERDICT_RETRY;
            timeout_res.faction       = B->CaptureFaction;
            timeout_res.slot          = MESA_BIO_SLOT_NONE;
            timeout_res.reject_detail = MESA_BIO_REJECT_POOR_QUALITY;
            timeout_res.sequence      = ++B->ResultSequence;
            MesaJ804CompleteCapture(B, &timeout_res);
        } else {
            BOOLEAN drdy = MesaJ804ReadDrdy(B);
            if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK) {
                uint32_t avail = 0U;
                if (mesa_j804_sensor_status_get_available(&st, &avail) && avail > 0U) {
                    MesaJ804ProcessCapturedFrame(B, avail);
                } else if (drdy && st.state == MESA_SENSOR_STATE_NEEDS_PATCH) {
                    B->SensorReady = FALSE;
                    B->SensorState = MESA_BIO_SENSOR_FAILURE;
                }
            }
        }
    } else if (B->PresenceArmed) {
        if (MesaJ804SensorGetStatus(B, &st) == MESA_BIO_OK) {
            BOOLEAN on = mesa_j804_sensor_status_finger_present(&st) ? TRUE : FALSE;
            if (on != B->LastFingerOn) {
                B->LastFingerOn = on;
                if (B->base.host != NULL && B->base.host->presence != NULL)
                    B->base.host->presence(B->base.host_ctx, on ? 1 : 0);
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
    J804SetPresence,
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

    RtlCopyMemory(&Backend->Handoff, wins[3].Va, sizeof(Backend->Handoff));
    if (mesa_j804_validate_handoff(&Backend->Handoff, (size_t)wins[3].Size) != MESA_BIO_OK) {
        MmUnmapIoSpace(wins[3].Va, wins[3].Size);
        mesa_secure_zero(&Backend->Handoff, sizeof(Backend->Handoff));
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
