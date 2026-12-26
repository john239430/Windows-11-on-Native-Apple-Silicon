/* SPDX-License-Identifier: BSD-2-Clause-Patent OR MIT */
/*
 * Native Apple AIC1/AIC2/AIC3 interrupt-controller HAL extension.
 *
 * Hardware behavior is derived from Asahi Linux irq-apple-aic.c and m1n1.
 * The Windows-private registration ABI and entry points are pinned to the
 * Microsoft-public-symbol identity of ntoskrnl.exe 10.0.26100.1 ARM64.  The
 * extension refuses to touch MMIO when that exact image is not present.
 */

#include "HalExtAppleInterruptController.h"
#include "../AppleAic/aic1_platform.h"
#include "../AppleAic/aic3_platform.h"
#include "../AppleAic/aic_target.h"

#pragma warning(disable : 4115 4200 4201 4214)

#define NTASI_NT_26100_TIMESTAMP UINT32_C(0x1149c62d)
#define NTASI_NT_26100_CHECKSUM UINT32_C(0x00ac7a5a)
#define NTASI_NT_26100_IMAGE_SIZE UINT32_C(0x01249000)
#define NTASI_NT_26100_VECTORS_RVA UINT32_C(0x00604800)
#define NTASI_NT_26100_REGISTER_CONTROLLER_RVA UINT32_C(0x00468ae0)
#define NTASI_NT_26100_REGISTER_LINE_RVA UINT32_C(0x00468ed0)
#define NTASI_NT_26100_GIC3_LOCAL_HOOK_RVA UINT32_C(0x0047c654)
#define NTASI_NT_26100_GIC3_INITIALIZE_LOCAL_RVA UINT32_C(0x0047bc60)
#define NTASI_NT_26100_GIC3_LINE_HOOK_RVA UINT32_C(0x0047c6a8)
#define NTASI_NT_26100_GIC3_SET_LINE_STATE_RVA UINT32_C(0x0047cc00)
#define NTASI_NT_26100_PSCI_START_HOOK_RVA UINT32_C(0x00a5a2bc)
#define NTASI_NT_26100_PSCI_START_PROCESSOR_RVA UINT32_C(0x0044f528)
#define NTASI_NT_26100_INTERRUPT_REGISTRATION_ALLOWED_RVA UINT32_C(0x00c03b80)
#define NTASI_NT_26100_INTERRUPT_CONTROLLER_RVA UINT32_C(0x00c0fed0)
#define NTASI_NT_26100_INTERRUPT_IPI_LINES_RVA UINT32_C(0x00c0ff60)
#define NTASI_NT_26100_MM_GET_PHYSICAL_ADDRESS_RVA UINT32_C(0x00387b40)
#define NTASI_NT_26100_SWEEP_ICACHE_RANGE_RVA UINT32_C(0x0025b4d0)
#define NTASI_NT_26100_GIC3_LOCAL_ADRP UINT32_C(0xf0ffffe9)
#define NTASI_NT_26100_GIC3_LOCAL_ADD UINT32_C(0x9131812a)
#define NTASI_NT_26100_GIC3_LINE_ADRP UINT32_C(0x90000009)
#define NTASI_NT_26100_GIC3_LINE_ADD UINT32_C(0x91300129)
#define NTASI_NT_26100_PSCI_START_BL UINT32_C(0x97e7d49b)

/* Exact ISO-derived Windows 11 ARM64 26200.8037 identity. */
#define NTASI_NT_26200_TIMESTAMP UINT32_C(0x84268839)
#define NTASI_NT_26200_CHECKSUM UINT32_C(0x00afdee6)
#define NTASI_NT_26200_IMAGE_SIZE UINT32_C(0x0124a000)
#define NTASI_NT_26200_VECTORS_RVA UINT32_C(0x0062f800)
#define NTASI_NT_26200_REGISTER_CONTROLLER_RVA UINT32_C(0x00498fb0)
#define NTASI_NT_26200_REGISTER_LINE_RVA UINT32_C(0x004993a0)
#define NTASI_NT_26200_GIC3_LOCAL_HOOK_RVA UINT32_C(0x004acb84)
#define NTASI_NT_26200_GIC3_INITIALIZE_LOCAL_RVA UINT32_C(0x004ac190)
#define NTASI_NT_26200_GIC3_LINE_HOOK_RVA UINT32_C(0x004acbd8)
#define NTASI_NT_26200_GIC3_SET_LINE_STATE_RVA UINT32_C(0x004ad0d0)
#define NTASI_NT_26200_PSCI_START_HOOK_RVA UINT32_C(0x00a8c2bc)
#define NTASI_NT_26200_PSCI_START_PROCESSOR_RVA UINT32_C(0x0047f8c8)
#define NTASI_NT_26200_INTERRUPT_REGISTRATION_ALLOWED_RVA                    \
    UINT32_C(0x00c03c30)
#define NTASI_NT_26200_INTERRUPT_CONTROLLER_RVA UINT32_C(0x00c10368)
#define NTASI_NT_26200_INTERRUPT_IPI_LINES_RVA UINT32_C(0x00c103f8)
#define NTASI_NT_26200_MM_GET_PHYSICAL_ADDRESS_RVA UINT32_C(0x0039cdc0)
#define NTASI_NT_26200_SWEEP_ICACHE_RANGE_RVA UINT32_C(0x0025bb40)
#define NTASI_NT_26200_GIC3_LOCAL_ADRP UINT32_C(0x90000009)
#define NTASI_NT_26200_GIC3_LOCAL_ADD UINT32_C(0x9106412a)
#define NTASI_NT_26200_GIC3_LINE_ADRP UINT32_C(0xb0000009)
#define NTASI_NT_26200_GIC3_LINE_ADD UINT32_C(0x91034129)
#define NTASI_NT_26200_PSCI_START_BL UINT32_C(0x97e7cd83)

/* Exact post-update Windows 11 ARM64 kernel observed on J414s. */
#define NTASI_NT_26200_UPDATE_TIMESTAMP UINT32_C(0x00587f24)
#define NTASI_NT_26200_UPDATE_CHECKSUM UINT32_C(0x00b0c4de)
#define NTASI_NT_26200_UPDATE_IMAGE_SIZE UINT32_C(0x0124a000)
#define NTASI_NT_26200_UPDATE_VECTORS_RVA UINT32_C(0x0063a800)
#define NTASI_NT_26200_UPDATE_REGISTER_CONTROLLER_RVA UINT32_C(0x004a0490)
#define NTASI_NT_26200_UPDATE_REGISTER_LINE_RVA UINT32_C(0x004a0880)
#define NTASI_NT_26200_UPDATE_GIC3_LOCAL_HOOK_RVA UINT32_C(0x004b3ef4)
#define NTASI_NT_26200_UPDATE_GIC3_INITIALIZE_LOCAL_RVA UINT32_C(0x004b3500)
#define NTASI_NT_26200_UPDATE_GIC3_LINE_HOOK_RVA UINT32_C(0x004b3f48)
#define NTASI_NT_26200_UPDATE_GIC3_SET_LINE_STATE_RVA UINT32_C(0x004b4440)
#define NTASI_NT_26200_UPDATE_PSCI_START_HOOK_RVA UINT32_C(0x00a982bc)
#define NTASI_NT_26200_UPDATE_PSCI_START_PROCESSOR_RVA UINT32_C(0x00486d98)
#define NTASI_NT_26200_UPDATE_INTERRUPT_REGISTRATION_ALLOWED_RVA             \
    UINT32_C(0x00c03c30)
#define NTASI_NT_26200_UPDATE_INTERRUPT_CONTROLLER_RVA UINT32_C(0x00c10508)
#define NTASI_NT_26200_UPDATE_INTERRUPT_IPI_LINES_RVA UINT32_C(0x00c10598)
#define NTASI_NT_26200_UPDATE_MM_GET_PHYSICAL_ADDRESS_RVA UINT32_C(0x003a4a80)
#define NTASI_NT_26200_UPDATE_SWEEP_ICACHE_RANGE_RVA UINT32_C(0x0025c330)
#define NTASI_NT_26200_UPDATE_GIC3_LOCAL_ADRP UINT32_C(0x90000009)
#define NTASI_NT_26200_UPDATE_GIC3_LOCAL_ADD UINT32_C(0x9114012a)
#define NTASI_NT_26200_UPDATE_GIC3_LINE_ADRP UINT32_C(0xb0000009)
#define NTASI_NT_26200_UPDATE_GIC3_LINE_ADD UINT32_C(0x91110129)
#define NTASI_NT_26200_UPDATE_PSCI_START_BL UINT32_C(0x97e7bab7)

/* Exact ISO-derived Windows 11 ARM64 26H2 (26300.9457) identity, verified
 * against Microsoft public ntkrnlmp.pdb {7A9F162A-39E8-9C67-CD02-CF2126D51A65}. */
#define NTASI_NT_26300_TIMESTAMP UINT32_C(0x409ce488)
#define NTASI_NT_26300_CHECKSUM UINT32_C(0x00b11d3b)
#define NTASI_NT_26300_IMAGE_SIZE UINT32_C(0x0124a000)
#define NTASI_NT_26300_VECTORS_RVA UINT32_C(0x00636800)
#define NTASI_NT_26300_REGISTER_CONTROLLER_RVA UINT32_C(0x00497470)
#define NTASI_NT_26300_REGISTER_LINE_RVA UINT32_C(0x00497860)
#define NTASI_NT_26300_GIC3_LOCAL_HOOK_RVA UINT32_C(0x004aaba4)
#define NTASI_NT_26300_GIC3_INITIALIZE_LOCAL_RVA UINT32_C(0x004aa1b0)
#define NTASI_NT_26300_GIC3_LINE_HOOK_RVA UINT32_C(0x004aabf8)
#define NTASI_NT_26300_GIC3_SET_LINE_STATE_RVA UINT32_C(0x004ab0f0)
#define NTASI_NT_26300_PSCI_START_HOOK_RVA UINT32_C(0x00a9d2bc)
#define NTASI_NT_26300_PSCI_START_PROCESSOR_RVA UINT32_C(0x0047da38)
#define NTASI_NT_26300_INTERRUPT_REGISTRATION_ALLOWED_RVA UINT32_C(0x00c03c30)
#define NTASI_NT_26300_INTERRUPT_CONTROLLER_RVA UINT32_C(0x00c10510)
#define NTASI_NT_26300_INTERRUPT_IPI_LINES_RVA UINT32_C(0x00c105a0)
#define NTASI_NT_26300_MM_GET_PHYSICAL_ADDRESS_RVA UINT32_C(0x003995b0)
#define NTASI_NT_26300_SWEEP_ICACHE_RANGE_RVA UINT32_C(0x00259bb0)
#define NTASI_NT_26300_GIC3_LOCAL_ADRP UINT32_C(0x90000009)
#define NTASI_NT_26300_GIC3_LOCAL_ADD UINT32_C(0x9106c12a)
#define NTASI_NT_26300_GIC3_LINE_ADRP UINT32_C(0xb0000009)
#define NTASI_NT_26300_GIC3_LINE_ADD UINT32_C(0x9103c129)
#define NTASI_NT_26300_PSCI_START_BL UINT32_C(0x97e781df)

/* Windows Update 24H2 ARM64 kernel 10.0.26100.10248 (RollupFix 26100.10248),
 * observed on J514s. Verified against Microsoft public ntkrnlmp.pdb
 * {E5729E50-20A7-6B00-FDE2-8481B50D0655} age 1; hook-site instruction words
 * read from the image by nt_resolve_check. */
#define NTASI_NT_26100_10248_TIMESTAMP UINT32_C(0x36ebf1cf)
#define NTASI_NT_26100_10248_CHECKSUM UINT32_C(0x00b29c26)
#define NTASI_NT_26100_10248_IMAGE_SIZE UINT32_C(0x0124a000)
#define NTASI_NT_26100_10248_VECTORS_RVA UINT32_C(0x0064d800)
#define NTASI_NT_26100_10248_REGISTER_CONTROLLER_RVA UINT32_C(0x0049daa0)
#define NTASI_NT_26100_10248_REGISTER_LINE_RVA UINT32_C(0x0049de90)
#define NTASI_NT_26100_10248_GIC3_LOCAL_HOOK_RVA UINT32_C(0x004b2294)
#define NTASI_NT_26100_10248_GIC3_INITIALIZE_LOCAL_RVA UINT32_C(0x004b18a0)
#define NTASI_NT_26100_10248_GIC3_LINE_HOOK_RVA UINT32_C(0x004b22e8)
#define NTASI_NT_26100_10248_GIC3_SET_LINE_STATE_RVA UINT32_C(0x004b27e0)
#define NTASI_NT_26100_10248_PSCI_START_HOOK_RVA UINT32_C(0x00ab12bc)
#define NTASI_NT_26100_10248_PSCI_START_PROCESSOR_RVA UINT32_C(0x00482978)
#define NTASI_NT_26100_10248_INTERRUPT_REGISTRATION_ALLOWED_RVA                \
    UINT32_C(0x00c03c54)
#define NTASI_NT_26100_10248_INTERRUPT_CONTROLLER_RVA UINT32_C(0x00c10638)
#define NTASI_NT_26100_10248_INTERRUPT_IPI_LINES_RVA UINT32_C(0x00c106c8)
#define NTASI_NT_26100_10248_MM_GET_PHYSICAL_ADDRESS_RVA UINT32_C(0x0039e6d0)
#define NTASI_NT_26100_10248_SWEEP_ICACHE_RANGE_RVA UINT32_C(0x00259710)
#define NTASI_NT_26100_10248_GIC3_LOCAL_ADRP UINT32_C(0xf0ffffe9)
#define NTASI_NT_26100_10248_GIC3_LOCAL_ADD UINT32_C(0x9122812a)
#define NTASI_NT_26100_10248_GIC3_LINE_ADRP UINT32_C(0x90000009)
#define NTASI_NT_26100_10248_GIC3_LINE_ADD UINT32_C(0x911f8129)
#define NTASI_NT_26100_10248_PSCI_START_BL UINT32_C(0x97e745af)

#define NTASI_REGISTER_CONTROLLER_SCAN_SIZE UINT32_C(0x3f0)
#define NTASI_REGISTER_CONTROLLER_COUNT_SCAN_START UINT32_C(0x300)

#define NTASI_REGISTERED_INTERNAL_DATA_OFFSET UINT32_C(0x10)
#define NTASI_REGISTERED_FUNCTION_TABLE_OFFSET UINT32_C(0x20)
#define NTASI_REGISTERED_INITIALIZE_LOCAL_OFFSET UINT32_C(0x20)
#define NTASI_REGISTERED_INITIALIZE_IO_OFFSET UINT32_C(0x28)
#define NTASI_REGISTERED_SET_LINE_STATE_OFFSET UINT32_C(0x70)
#define NTASI_REGISTERED_KNOWN_TYPE_OFFSET UINT32_C(0xf0)
#define NTASI_REGISTERED_CAPABILITIES_OFFSET UINT32_C(0xf4)
#define NTASI_REGISTERED_FLAGS_OFFSET UINT32_C(0xf8)
#define NTASI_REGISTERED_UNIT_ID_OFFSET UINT32_C(0x100)
#define NTASI_REGISTERED_LINE_LIST_OFFSET UINT32_C(0x108)
#define NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET UINT32_C(0x10)
#define NTASI_REGISTERED_LINE_MIN_OFFSET UINT32_C(0x14)
#define NTASI_REGISTERED_LINE_MAX_OFFSET UINT32_C(0x18)
#define NTASI_REGISTERED_LINE_GSI_BASE_OFFSET UINT32_C(0x1c)
#define NTASI_REGISTERED_LINE_TYPE_OFFSET UINT32_C(0x20)
#define NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET UINT32_C(0x28)
#define NTASI_REGISTERED_LINE_STATE_END_OFFSET UINT32_C(0x30)
#define NTASI_REGISTERED_LINE_STATE_SIZE UINT32_C(56)
#define NTASI_NT_26200_CARRIER_IPI_MIN UINT32_C(0)
#define NTASI_NT_26200_CARRIER_STANDARD_MIN UINT32_C(32)
#define NTASI_NT_26200_QEMU_STANDARD_MAX UINT32_C(288)
#define NTASI_NT_26200_T8103_STANDARD_MAX NTASI_AIC1_T8103_CARRIER_MAX
#define NTASI_NT_26200_HARDWARE_STANDARD_MAX UINT32_C(1024)

#ifndef NTASI_ENABLE_BREAKPOINT_TRACING
#define NTASI_ENABLE_BREAKPOINT_TRACING 1
#endif
#ifndef NTASI_ENABLE_QEMU_MMIO_TRACING
#define NTASI_ENABLE_QEMU_MMIO_TRACING 0
#endif
/*
 * Replacing the Apple Fast-IPI system registers with the emulator's MMIO
 * doorbell is a property of the *machine*, not of tracing.  It has its own
 * switch, defaulting off, so that enabling trace output can never again
 * silently disable cross-processor interrupts on real hardware.
 */
#ifndef NTASI_ENABLE_QEMU_IPI_DOORBELL
#define NTASI_ENABLE_QEMU_IPI_DOORBELL 0
#endif

/*
 * Bring-up instrumentation.
 *
 * `lm m HalExt*` was the campaign's load test until Attempts 138/139 showed it
 * returns an identical empty list whether or not the extension loaded, so it
 * discriminates nothing. The HAL only announces failures, leaving the silence
 * since Attempt 125 ambiguous between "loaded fine" and "never reached".
 *
 * HAL extensions link only against halextlib, which does not export DbgPrintEx,
 * so tracing uses breakpoints instead. Each probe records a step code in
 * gNtasiProgress and traps. Counting the breaks before the 0x5C bugcheck -- and
 * reading gNtasiProgress at the first one, whose PC gives the module base --
 * identifies exactly how far registration got, with no symbols required.
 */
static volatile ULONG gNtasiProgress;
/*
 * Ordered history. gNtasiProgress alone only survives the last write, which in
 * Attempt 144 hid whether the early line registration ran. This records the
 * full sequence so one boot shows every step taken.
 */
static volatile ULONG gNtasiTraceIndex;
static volatile ULONG gNtasiTrace[32];

/*
 * The two progress steps the hypervisor acts on: Aura's T6030 AIC hold
 * releases on LOCAL_UNIT_READY and IOUNIT_ENTER, reported through the
 * NTAIC call 0x103.  Every other step stays in gNtasiTrace only, so the
 * hot path issues no SMC.  The C_ASSERTs below the step list keep these in
 * step with NTASI_STEP_*.
 */
#define NTASI_SMC_STEP_LOCAL_UNIT_READY 35u
#define NTASI_SMC_STEP_IOUNIT_ENTER     23u

static void NtasiReportProgressSmc(ULONG Step)
{
    register ULONGLONG X0 __asm("x0") = UINT64_C(0x4e54414943);
    register ULONGLONG X1 __asm("x1") = UINT64_C(0x103);
    register ULONGLONG X2 __asm("x2") = (ULONGLONG)Step;

    /* Leaf SMC: x18/KPCR is neither an operand nor a clobber. */
    __asm__ __volatile__("smc #0"
                         : "+r"(X0), "+r"(X1), "+r"(X2)
                         :
                         : "memory");
}

static void NtasiRecord(ULONG Step)
{
    ULONG Index = gNtasiTraceIndex;

    if (Index < RTL_NUMBER_OF(gNtasiTrace)) {
        gNtasiTrace[Index] = Step;
        gNtasiTraceIndex = Index + 1;
    }
    if (Step == NTASI_SMC_STEP_LOCAL_UNIT_READY ||
        Step == NTASI_SMC_STEP_IOUNIT_ENTER)
        NtasiReportProgressSmc(Step);
    gNtasiProgress = Step;
}

#define NTASI_MARK(step)                                                       \
    do {                                                                       \
        NtasiRecord((ULONG)(step));                                            \
        if (NTASI_ENABLE_QEMU_MMIO_TRACING && gAic.Registers != NULL) {       \
            WRITE_REGISTER_ULONG(                                              \
                (volatile ULONG *)(gAic.Registers + UINT32_C(0x100)),         \
                (ULONG)(step));                                                \
        }                                                                      \
        if (NTASI_ENABLE_BREAKPOINT_TRACING) {                                 \
            __debugbreak();                                                    \
        }                                                                      \
    } while (0)

#define NTASI_STEP_ENTER            1
#define NTASI_STEP_GROUP_REJECT     2
#define NTASI_STEP_NO_DESCRIPTOR    3
#define NTASI_STEP_EXTRA_DESCRIPTOR 4
#define NTASI_STEP_REGISTER_ENTER   5
#define NTASI_STEP_ALREADY          6
#define NTASI_STEP_DESC_LENGTH      7
#define NTASI_STEP_FIRMWARE         8
#define NTASI_STEP_PINNED_KERNEL    9
#define NTASI_STEP_PERMANENT_ADDR   10
#define NTASI_STEP_MAP_IO           11
#define NTASI_STEP_CAPABILITIES     12
#define NTASI_STEP_RETURN           13
#define NTASI_STEP_REGCTL_RETURNED  14
#define NTASI_STEP_CARRIER_MISSING  15
#define NTASI_STEP_CARRIER_TOPOLOGY 16
#define NTASI_STEP_CARRIER_REMOVED  17
#define NTASI_STEP_SOC_GATE_MISSING 18
#define NTASI_STEP_LOCAL_UNIT_READY 35
#define NTASI_STEP_LOCAL_LINE_ON    36
#define NTASI_STEP_CARRIER_TIMER_ON 37
#define NTASI_STEP_ALIAS            38
#define NTASI_STEP_MSI_PROFILE_MISS 39
/*
 * A SetLineState this controller cannot express.  Marked rather than silently
 * counted because a refusal is fatal inside KiIntSteerSetDestination: it is
 * the last thing the machine does, so it must be visible in gNtasiProgress.
 */
#define NTASI_STEP_LINE_STATE_REJECT 40
/*
 * Deferred-handoff visibility. Neither NtasiTryFinishDeferredGicHandoff nor
 * NtasiFinishDeferredGicHandoff recorded anything, so a boot that stopped
 * between NTASI_STEP_LINES_EARLY_OK and NTASI_STEP_IOUNIT_ENTER could only say
 * "somewhere inside the handoff" -- and the 0x5c bugcheck parameter carries a
 * HAL-internal status, not ours. One code per structurally distinct refusal.
 */
#define NTASI_STEP_BSP_HANDOFF_DONE     19
#define NTASI_STEP_TRYFIN_ENTER         41
#define NTASI_STEP_TRYFIN_BADARG        42
#define NTASI_STEP_TRYFIN_NOTPENDING    43
#define NTASI_STEP_TRYFIN_CARRIER_YOUNG 44
#define NTASI_STEP_TRYFIN_RACE          45
#define NTASI_STEP_GRAFT_FAIL           46
#define NTASI_STEP_GRAFT_OK             47
#define NTASI_STEP_FINISH_FAIL          48
#define NTASI_STEP_FINISH_OK            49
#define NTASI_STEP_UNHOOK_FAIL          50
#define NTASI_STEP_UNHOOK_OK            51
#define NTASI_STEP_HANDOFF_DEGRADED     52
#define NTASI_STEP_FIN_PRECOND          53
#define NTASI_STEP_FIN_DYNSLOT          54
#define NTASI_STEP_FIN_SLOTRVA          55
#define NTASI_STEP_FIN_TOPOLOGY         56
#define NTASI_STEP_FIN_CARRIER_LINE     57
#define NTASI_STEP_FIN_HWLINES          58
#define NTASI_STEP_FIN_IPILINES         59
#define NTASI_STEP_FIN_MOVE             60
#define NTASI_STEP_FIN_VERIFY           61
#define NTASI_QEMU_IPI_DOORBELL     UINT32_C(0x104)
#define NTASI_GIC_GTDT_VIRTUAL_LINE UINT32_C(27)
#define NTASI_TIMER_REFLECT_CALL_MAGIC UINT64_C(0x4e54414943)
#define NTASI_TIMER_REFLECT_CALL_REPOST_V UINT64_C(0x101)
#define NTASI_TIMER_REFLECT_CALL_CONTROLLER_READY UINT64_C(0x102)
#define NTASI_TIMER_REFLECT_REPOST_STALE UINT64_C(0)
#define NTASI_TIMER_REFLECT_REPOSTED UINT64_C(1)
#define NTASI_TIMER_REFLECT_REPOST_ALREADY_UNREAD UINT64_C(2)

/*
 * Native FIQ-HAL (ENABLE_TIMER_FIQ_PASSTHROUGH in m1n1).  Three SMCs to m1n1:
 *   INSTALL (x1 = callback VA): m1n1 writes the KiFIQException dispatch slot,
 *     which it owns.  Global, once.  Returns 0 on success.
 *   READY (arming): m1n1 clears this CPU's HCR.FMO and releases the raw Apple
 *     FIQ to EL1.  Per CPU.  Returns 0 iff FIQ is now native on this CPU.
 *   SERVICE: issued by the callback in raw-FIQ context at EL1; m1n1 suppresses
 *     the level FIQ source, posts the synthetic AIC timer/IPI event, and drives
 *     the HCR.VI doorbell so the guest's clock ISR / IPI dispatch runs.
 */
#define NTASI_FIQ_HAL_INSTALL_MAGIC UINT64_C(0x46514943) /* "FIQC" */
#define NTASI_FIQ_HAL_READY_MAGIC   UINT64_C(0x46514948) /* "FIQH" */
#define NTASI_FIQ_HAL_SERVICE_MAGIC UINT64_C(0x46514953) /* "FIQS" */

/*
 * Staged rollout.  Boot F1 proved the plumbing (install + arm + FMO clear all
 * succeed) but armed CPU 0 during early kernel/AP bring-up, where Windows runs
 * with FIQ masked and m1n1's AP-start rendezvous still needs the BSP: the raw
 * FIQ was never taken (SERVICE count 0) and the BSP froze at ~4 processes.
 *
 * So arm ONE application processor (not the BSP) and only after the system has
 * been running in stable userland for a while.  The gate is TIME-based (elapsed
 * CNTVCT since this CPU's first virtual-timer bridge), which is robust to the
 * unknown Windows clock rate, unlike a raw tick count.  A non-BSP target means a
 * failed native FIQ stalls only that AP's threads while the BSP keeps the system
 * alive and dumpable; the SERVICE count then isolates "FIQ never taken at EL1"
 * from "FIQ taken and serviced".
 */
/*
 * MASTER ENABLE for the native FIQ-HAL experiment.  Default OFF: boot F5 proved
 * that clearing HCR.FMO on the boot CPU freezes the guest clock -- the raw Apple
 * timer FIQ reaches EL1 but Windows never takes it (PSTATE.F masked), so the
 * callback never runs and the clock stops.  Left OFF, this whole block is inert
 * and the driver reflects exactly as before (boots to full userland).  Set to 1
 * (and pick NTASI_FIQ_ARM_CPU) only to reproduce the experiment.
 */
#ifndef NTASI_FIQ_PASSTHROUGH_ENABLE
#define NTASI_FIQ_PASSTHROUGH_ENABLE 1
#endif
#ifndef NTASI_FIQ_ARM_CPU
#define NTASI_FIQ_ARM_CPU 2u
#endif
#ifndef NTASI_FIQ_ARM_ALL
#define NTASI_FIQ_ARM_ALL 1u
#endif
/* Nonzero: when ARM_ALL is 0, arm exactly the CPUs in this bit mask instead of
 * the single NTASI_FIQ_ARM_CPU.  Experiment knob for intermediate core counts. */
#ifndef NTASI_FIQ_ARM_MASK
#define NTASI_FIQ_ARM_MASK 0u
#endif
#ifndef NTASI_FIQ_ARM_DELAY_SECONDS
#define NTASI_FIQ_ARM_DELAY_SECONDS 15u
#endif
#define NTASI_MPIDR_AFFINITY_MASK   UINT64_C(0x000000ff00ffffff)
#define NTASI_AIC_NO_TARGET_CPU     UINT32_C(0xff)
#define NTASI_AP_START_TIMEOUT_SECONDS UINT64_C(5)
#define NTASI_ARM64_DAIF ARM64_SYSREG(3, 3, 4, 2, 1)
#define NTASI_DAIF_IRQ_FIQ_MASK UINT64_C(0x00000000000000c0)

/*
 * Non-breaking progress markers. Recorded in the same global, read from the
 * debugger after the bugcheck, so a whole callback sequence costs one boot
 * instead of one `g` per probe.
 */
#define NTASI_LOG(step) NtasiRecord((ULONG)(step))
#define NTASI_QEMU_TRACE(value)                                                \
    do {                                                                       \
        if (NTASI_ENABLE_QEMU_MMIO_TRACING && gAic.Registers != NULL) {       \
            WRITE_REGISTER_ULONG(                                              \
                (volatile ULONG *)(gAic.Registers + UINT32_C(0x100)),         \
                (ULONG)(value));                                               \
        }                                                                      \
    } while (0)
#define NTASI_TRACE_HW_ACCEPT(raw)                                             \
    NTASI_QEMU_TRACE(UINT32_C(0xa0000000) | ((raw) & UINT32_C(0x00ffffff)))
#define NTASI_TRACE_EOI(raw)                                                   \
    NTASI_QEMU_TRACE(UINT32_C(0xe0000000) | ((raw) & UINT32_C(0x00ffffff)))
#define NTASI_STEP_LOCALUNIT_ENTER  20
#define NTASI_STEP_LOCALUNIT_BADARG 21
#define NTASI_STEP_LOCALUNIT_OK     22
#define NTASI_STEP_IOUNIT_ENTER     23
#define NTASI_STEP_IOUNIT_NOTREADY  24
#define NTASI_STEP_IOUNIT_ALREADY   25
#define NTASI_STEP_IOUNIT_BANKFAIL  26
#define NTASI_STEP_LINES_FAIL       27
#define NTASI_STEP_IOUNIT_CFGFAIL   28
#define NTASI_STEP_IOUNIT_OK        29
#define NTASI_STEP_SETLINE_ENTER    30
#define NTASI_STEP_SETLINE_FAIL     31
#define NTASI_STEP_LINES_EARLY      32
#define NTASI_STEP_LINES_EARLY_FAIL 33
#define NTASI_STEP_LINES_EARLY_OK   34
C_ASSERT(NTASI_STEP_LOCAL_UNIT_READY == NTASI_SMC_STEP_LOCAL_UNIT_READY);
C_ASSERT(NTASI_STEP_IOUNIT_ENTER == NTASI_SMC_STEP_IOUNIT_ENTER);

#define NTASI_ACCEPT_FATAL_ARGUMENTS 1u
#define NTASI_ACCEPT_FATAL_CPU       2u
#define NTASI_ACCEPT_FATAL_EVENT_MAP 3u
#define NTASI_ACCEPT_FATAL_DECODE    4u
#define NTASI_ACCEPT_FATAL_DEPTH     5u
#define NTASI_ACCEPT_FATAL_IPI_BEGIN 6u

#define NTASI_CSRT_VENDOR_APPL UINT32_C(0x4c505041)
#define NTASI_CSRT_SUBVENDOR_NTAS UINT32_C(0x5341544e)
#define NTASI_CSRT_DEVICE_AIC UINT16_C(0x0008)
#define NTASI_CSRT_SUBDEVICE_APPLE_AIC UINT16_C(0x0001)
#define NTASI_CSRT_GROUP_REVISION UINT16_C(1)

#define NTASI_PE_MACHINE_ARM64 UINT16_C(0xaa64)
#define NTASI_PE_SIGNATURE UINT32_C(0x00004550)
#define NTASI_MZ_SIGNATURE UINT16_C(0x5a4d)

static NTASI_AIC_CONTEXT gAic;
typedef NTSTATUS (*NTASI_INITIALIZE_IO)(PVOID);
typedef NTSTATUS (*NTASI_INITIALIZE_LOCAL)(PVOID, ULONG, ULONG, ULONG, ULONG,
                                           PULONG);
typedef PHYSICAL_ADDRESS (*NTASI_MM_GET_PHYSICAL_ADDRESS)(PVOID);
typedef VOID (*NTASI_SWEEP_ICACHE_RANGE)(BOOLEAN, PVOID, SIZE_T);
typedef NTSTATUS (*NTASI_START_PROCESSOR_PSCI)(ULONG, PVOID);
typedef NTSTATUS (*NTASI_SET_LINE_STATE)(PVOID, INTERRUPT_LINE *,
                                         INTERRUPT_LINE_STATE *);

static NTSTATUS AppleAicInitializeIoUnit(PVOID InternalData);
static VOID AppleAicSetPriority(PVOID InternalData, ULONG Priority);
static NTSTATUS AppleAicSetLineState(PVOID InternalData, INTERRUPT_LINE *Line,
                                     INTERRUPT_LINE_STATE *State);
static NTSTATUS AppleAicCarrierSetLineState(PVOID InternalData,
                                            INTERRUPT_LINE *Line,
                                            INTERRUPT_LINE_STATE *State);
static ULONG NtasiCurrentProcessor(PNTASI_AIC_CONTEXT Context);
static NTSTATUS NtasiFinishDeferredGicHandoff(PNTASI_AIC_CONTEXT Context);
static NTSTATUS NtasiTryFinishDeferredGicHandoff(PNTASI_AIC_CONTEXT Context);
static NTSTATUS NtasiInstallAicController(PNTASI_AIC_CONTEXT Context);
static NTSTATUS NtasiGraftHighStandardLines(PNTASI_AIC_CONTEXT Context,
                                            PLIST_ENTRY Ours,
                                            PLIST_ENTRY Carrier);
static NTSTATUS NtasiParkAicController(PNTASI_AIC_CONTEXT Context,
                                      PVOID CarrierInternalData);
static NTSTATUS NtasiRingFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu);
static BOOLEAN NtasiProcessorLocalReady(PNTASI_AIC_CONTEXT Context,
                                        ULONG ProcessorNumber);
static NTSTATUS NtasiWaitForBspHandoff(PNTASI_AIC_CONTEXT Context);
static BOOLEAN NtasiBeginFastIpiTransport(ULONG Cpu, ULONG RawEvent);
static BOOLEAN NtasiCommitFastIpiTransport(ULONG Cpu, ULONG RawEvent);
static BOOLEAN NtasiPopPendingIpiClassAbovePriority(
    PNTASI_AIC_CONTEXT Context, ULONG Cpu, ULONG MinPriority, PULONG IpiClass);
static BOOLEAN NtasiPopPendingLocalRequest(PNTASI_AIC_CONTEXT Context,
                                            ULONG Cpu, PULONG FlatIrq);
static ULONG NtasiIpiClassPriority(ULONG IpiClass);
static ULONG NtasiLocalRequestPriority(PNTASI_AIC_CONTEXT Context);
static ULONG NtasiActiveRunningPriority(PNTASI_AIC_CONTEXT Context, ULONG Cpu);
static ULONG NtasiEffectiveCpuPriority(PNTASI_AIC_CONTEXT Context, ULONG Cpu);
static ULONG NtasiLineAllowedMask(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq);
static NTSTATUS NtasiProgramLineAdmission(PNTASI_AIC_CONTEXT Context,
                                          ULONG FlatIrq, BOOLEAN ForceWrite,
                                          BOOLEAN HardwareMasked);
static VOID NtasiOnRunningPriorityDrop(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                                       ULONG OldPriority);
static PVOID NtasiRegisteredPointer(PVOID Record, ULONG Offset);
static NTASI_INITIALIZE_LOCAL NtasiRegisteredInitializeLocal(PVOID Record);
static ULONG NtasiRegisteredU32(PVOID Record, ULONG Offset);
static NTSTATUS AppleAicDelayedGicInitializeLocalUnit(
    PVOID InternalData, ULONG ProcessorNumber, ULONG Unknown1, ULONG Unknown2,
    ULONG Unknown3, PULONG LocalUnitId);
static NTSTATUS AppleAicDelayedPsciStartProcessor(ULONG ProcessorNumber,
                                                  PVOID StartContext);

typedef struct _NTASI_KERNEL_IDENTITY {
    ULONG TimeDateStamp;
    ULONG Checksum;
    ULONG ImageSize;
    ULONG VectorsRva;
    ULONG RegisterControllerRva;
    ULONG RegisterLineRva;
    ULONG Gic3LocalHookRva;
    ULONG Gic3InitializeLocalRva;
    ULONG Gic3LineHookRva;
    ULONG Gic3SetLineStateRva;
    ULONG PsciStartHookRva;
    ULONG PsciStartProcessorRva;
    ULONG InterruptRegistrationAllowedRva;
    ULONG InterruptControllerRva;
    ULONG InterruptIpiLinesRva;
    ULONG MmGetPhysicalAddressRva;
    ULONG SweepIcacheRangeRva;
    ULONG Gic3LocalAdrp;
    ULONG Gic3LocalAdd;
    ULONG Gic3LineAdrp;
    ULONG Gic3LineAdd;
    ULONG PsciStartBl;
} NTASI_KERNEL_IDENTITY;

static const NTASI_KERNEL_IDENTITY gKernelIdentities[] = {
    {
        NTASI_NT_26100_TIMESTAMP,
        NTASI_NT_26100_CHECKSUM,
        NTASI_NT_26100_IMAGE_SIZE,
        NTASI_NT_26100_VECTORS_RVA,
        NTASI_NT_26100_REGISTER_CONTROLLER_RVA,
        NTASI_NT_26100_REGISTER_LINE_RVA,
        NTASI_NT_26100_GIC3_LOCAL_HOOK_RVA,
        NTASI_NT_26100_GIC3_INITIALIZE_LOCAL_RVA,
        NTASI_NT_26100_GIC3_LINE_HOOK_RVA,
        NTASI_NT_26100_GIC3_SET_LINE_STATE_RVA,
        NTASI_NT_26100_PSCI_START_HOOK_RVA,
        NTASI_NT_26100_PSCI_START_PROCESSOR_RVA,
        NTASI_NT_26100_INTERRUPT_REGISTRATION_ALLOWED_RVA,
        NTASI_NT_26100_INTERRUPT_CONTROLLER_RVA,
        NTASI_NT_26100_INTERRUPT_IPI_LINES_RVA,
        NTASI_NT_26100_MM_GET_PHYSICAL_ADDRESS_RVA,
        NTASI_NT_26100_SWEEP_ICACHE_RANGE_RVA,
        NTASI_NT_26100_GIC3_LOCAL_ADRP,
        NTASI_NT_26100_GIC3_LOCAL_ADD,
        NTASI_NT_26100_GIC3_LINE_ADRP,
        NTASI_NT_26100_GIC3_LINE_ADD,
        NTASI_NT_26100_PSCI_START_BL,
    },
    {
        NTASI_NT_26200_TIMESTAMP,
        NTASI_NT_26200_CHECKSUM,
        NTASI_NT_26200_IMAGE_SIZE,
        NTASI_NT_26200_VECTORS_RVA,
        NTASI_NT_26200_REGISTER_CONTROLLER_RVA,
        NTASI_NT_26200_REGISTER_LINE_RVA,
        NTASI_NT_26200_GIC3_LOCAL_HOOK_RVA,
        NTASI_NT_26200_GIC3_INITIALIZE_LOCAL_RVA,
        NTASI_NT_26200_GIC3_LINE_HOOK_RVA,
        NTASI_NT_26200_GIC3_SET_LINE_STATE_RVA,
        NTASI_NT_26200_PSCI_START_HOOK_RVA,
        NTASI_NT_26200_PSCI_START_PROCESSOR_RVA,
        NTASI_NT_26200_INTERRUPT_REGISTRATION_ALLOWED_RVA,
        NTASI_NT_26200_INTERRUPT_CONTROLLER_RVA,
        NTASI_NT_26200_INTERRUPT_IPI_LINES_RVA,
        NTASI_NT_26200_MM_GET_PHYSICAL_ADDRESS_RVA,
        NTASI_NT_26200_SWEEP_ICACHE_RANGE_RVA,
        NTASI_NT_26200_GIC3_LOCAL_ADRP,
        NTASI_NT_26200_GIC3_LOCAL_ADD,
        NTASI_NT_26200_GIC3_LINE_ADRP,
        NTASI_NT_26200_GIC3_LINE_ADD,
        NTASI_NT_26200_PSCI_START_BL,
    },
    {
        NTASI_NT_26200_UPDATE_TIMESTAMP,
        NTASI_NT_26200_UPDATE_CHECKSUM,
        NTASI_NT_26200_UPDATE_IMAGE_SIZE,
        NTASI_NT_26200_UPDATE_VECTORS_RVA,
        NTASI_NT_26200_UPDATE_REGISTER_CONTROLLER_RVA,
        NTASI_NT_26200_UPDATE_REGISTER_LINE_RVA,
        NTASI_NT_26200_UPDATE_GIC3_LOCAL_HOOK_RVA,
        NTASI_NT_26200_UPDATE_GIC3_INITIALIZE_LOCAL_RVA,
        NTASI_NT_26200_UPDATE_GIC3_LINE_HOOK_RVA,
        NTASI_NT_26200_UPDATE_GIC3_SET_LINE_STATE_RVA,
        NTASI_NT_26200_UPDATE_PSCI_START_HOOK_RVA,
        NTASI_NT_26200_UPDATE_PSCI_START_PROCESSOR_RVA,
        NTASI_NT_26200_UPDATE_INTERRUPT_REGISTRATION_ALLOWED_RVA,
        NTASI_NT_26200_UPDATE_INTERRUPT_CONTROLLER_RVA,
        NTASI_NT_26200_UPDATE_INTERRUPT_IPI_LINES_RVA,
        NTASI_NT_26200_UPDATE_MM_GET_PHYSICAL_ADDRESS_RVA,
        NTASI_NT_26200_UPDATE_SWEEP_ICACHE_RANGE_RVA,
        NTASI_NT_26200_UPDATE_GIC3_LOCAL_ADRP,
        NTASI_NT_26200_UPDATE_GIC3_LOCAL_ADD,
        NTASI_NT_26200_UPDATE_GIC3_LINE_ADRP,
        NTASI_NT_26200_UPDATE_GIC3_LINE_ADD,
        NTASI_NT_26200_UPDATE_PSCI_START_BL,
    },
    {
        NTASI_NT_26300_TIMESTAMP,
        NTASI_NT_26300_CHECKSUM,
        NTASI_NT_26300_IMAGE_SIZE,
        NTASI_NT_26300_VECTORS_RVA,
        NTASI_NT_26300_REGISTER_CONTROLLER_RVA,
        NTASI_NT_26300_REGISTER_LINE_RVA,
        NTASI_NT_26300_GIC3_LOCAL_HOOK_RVA,
        NTASI_NT_26300_GIC3_INITIALIZE_LOCAL_RVA,
        NTASI_NT_26300_GIC3_LINE_HOOK_RVA,
        NTASI_NT_26300_GIC3_SET_LINE_STATE_RVA,
        NTASI_NT_26300_PSCI_START_HOOK_RVA,
        NTASI_NT_26300_PSCI_START_PROCESSOR_RVA,
        NTASI_NT_26300_INTERRUPT_REGISTRATION_ALLOWED_RVA,
        NTASI_NT_26300_INTERRUPT_CONTROLLER_RVA,
        NTASI_NT_26300_INTERRUPT_IPI_LINES_RVA,
        NTASI_NT_26300_MM_GET_PHYSICAL_ADDRESS_RVA,
        NTASI_NT_26300_SWEEP_ICACHE_RANGE_RVA,
        NTASI_NT_26300_GIC3_LOCAL_ADRP,
        NTASI_NT_26300_GIC3_LOCAL_ADD,
        NTASI_NT_26300_GIC3_LINE_ADRP,
        NTASI_NT_26300_GIC3_LINE_ADD,
        NTASI_NT_26300_PSCI_START_BL,
    },
    {
        NTASI_NT_26100_10248_TIMESTAMP,
        NTASI_NT_26100_10248_CHECKSUM,
        NTASI_NT_26100_10248_IMAGE_SIZE,
        NTASI_NT_26100_10248_VECTORS_RVA,
        NTASI_NT_26100_10248_REGISTER_CONTROLLER_RVA,
        NTASI_NT_26100_10248_REGISTER_LINE_RVA,
        NTASI_NT_26100_10248_GIC3_LOCAL_HOOK_RVA,
        NTASI_NT_26100_10248_GIC3_INITIALIZE_LOCAL_RVA,
        NTASI_NT_26100_10248_GIC3_LINE_HOOK_RVA,
        NTASI_NT_26100_10248_GIC3_SET_LINE_STATE_RVA,
        NTASI_NT_26100_10248_PSCI_START_HOOK_RVA,
        NTASI_NT_26100_10248_PSCI_START_PROCESSOR_RVA,
        NTASI_NT_26100_10248_INTERRUPT_REGISTRATION_ALLOWED_RVA,
        NTASI_NT_26100_10248_INTERRUPT_CONTROLLER_RVA,
        NTASI_NT_26100_10248_INTERRUPT_IPI_LINES_RVA,
        NTASI_NT_26100_10248_MM_GET_PHYSICAL_ADDRESS_RVA,
        NTASI_NT_26100_10248_SWEEP_ICACHE_RANGE_RVA,
        NTASI_NT_26100_10248_GIC3_LOCAL_ADRP,
        NTASI_NT_26100_10248_GIC3_LOCAL_ADD,
        NTASI_NT_26100_10248_GIC3_LINE_ADRP,
        NTASI_NT_26100_10248_GIC3_LINE_ADD,
        NTASI_NT_26100_10248_PSCI_START_BL,
    },
};

static const NTASI_KERNEL_IDENTITY *gPinnedKernelIdentity;

/*
 * Filled in by NtasiResolveDynamicKernel when no entry of gKernelIdentities[]
 * matches the running kernel -- a Windows Update replaced ntoskrnl.exe and
 * moved every pinned RVA. The dynamic path recovers the same addresses from
 * the image bytes; see ../AppleAic/nt_kernel_resolve.c and
 * docs/native-aic-kernel-resolution.md.
 *
 * The pinned table is still tried first, so a known-good build never depends
 * on a search. Fields that can only be resolved from live kernel state stay
 * zero here until NtasiResolveDynamicCarrierSymbols runs.
 */
static NTASI_KERNEL_IDENTITY gDynamicKernelIdentity;
static BOOLEAN gDynamicKernelResolved;
static struct ntasi_nt_image gDynamicKernelImage;
/* Last resolver status, surfaced through the diagnostics path on failure. */
static ULONG gDynamicKernelStatus;

static const UCHAR gVectorSignature[] = {
    0x12, 0x41, 0x38, 0xd5, 0x5f, 0xee, 0x7c, 0x92,
    0xff, 0xc3, 0x0d, 0xd1, 0x92, 0xd0, 0x38, 0xd5,
};
static const UCHAR gRegisterControllerSignature[] = {
    0x7f, 0x23, 0x03, 0xd5, 0xfd, 0x7b, 0xbc, 0xa9,
    0xf3, 0x53, 0x01, 0xa9, 0xf5, 0x5b, 0x02, 0xa9,
};
static const UCHAR gRegisterLineSignature[] = {
    0x7f, 0x23, 0x03, 0xd5, 0xf3, 0x53, 0xbd, 0xa9,
    0xf5, 0x5b, 0x01, 0xa9, 0xf7, 0x63, 0x02, 0xa9,
};

static BOOLEAN
NtasiBytesEqual(const volatile UCHAR *Actual, const UCHAR *Expected, SIZE_T Size)
{
    SIZE_T Index;

    for (Index = 0; Index < Size; ++Index) {
        if (Actual[Index] != Expected[Index]) {
            return FALSE;
        }
    }
    return TRUE;
}

static USHORT NtasiReadU16(const volatile UCHAR *Address)
{
    return (USHORT)((USHORT)Address[0] | ((USHORT)Address[1] << 8));
}

static ULONG NtasiReadU32(const volatile UCHAR *Address)
{
    return (ULONG)Address[0] | ((ULONG)Address[1] << 8) |
           ((ULONG)Address[2] << 16) | ((ULONG)Address[3] << 24);
}

/*
 * A hypervisor may own vector slot 0 while preserving the kernel vector table.
 * Aurora m1n1 does this on T8142 with an HVC for absent EL1 sysregs.  The PE
 * identity and function signatures below establish which kernel is running;
 * this anchor therefore requires the unchanged trailing twelve bytes and
 * allows slot 0 to be either the pinned instruction or an exception-generating
 * HVC/SVC/SMC/BRK/HLT instruction (the 0xd4xxxxxx encoding class).
 */
static BOOLEAN NtasiVectorAnchorMatches(const volatile UCHAR *Vectors)
{
    ULONG First = NtasiReadU32(Vectors);

    if (First != NtasiReadU32(gVectorSignature) &&
        (First & UINT32_C(0xff000000)) != UINT32_C(0xd4000000)) {
        return FALSE;
    }
    return NtasiBytesEqual(Vectors + sizeof(ULONG),
                           gVectorSignature + sizeof(ULONG),
                           sizeof(gVectorSignature) - sizeof(ULONG));
}

static ULONGLONG NtasiReadU64(const volatile UCHAR *Address)
{
    return (ULONGLONG)NtasiReadU32(Address) |
           ((ULONGLONG)NtasiReadU32(Address + 4) << 32);
}

static NTSTATUS NtasiLoadProcessorTopology(PNTASI_AIC_CONTEXT Context)
{
    volatile UCHAR *Madt;
    ULONG Length;
    ULONG Offset;
    ULONG Present = 0;
    ULONG Count = 0;

    Madt = (volatile UCHAR *)GetAcpiTable(
        Context->HalExtHandle, UINT32_C(0x43495041), NULL, NULL); /* APIC */
    if (Madt == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Length = NtasiReadU32(Madt + 4);
    if (Length < 44 || Length > UINT32_C(0x100000)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (Offset = 44; Offset + 2 <= Length;) {
        ULONG EntryLength = Madt[Offset + 1];

        if (EntryLength < 2 || EntryLength > Length - Offset) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (Madt[Offset] == UINT8_C(0x0b) && EntryLength >= 76 &&
            (NtasiReadU32(Madt + Offset + 12) & 1) != 0) {
            ULONG Uid = NtasiReadU32(Madt + Offset + 8);

            if (Uid >= NTASI_AIC_MAX_CPUS ||
                Uid >= Context->Firmware.main_cpu_count ||
                (Present & (UINT32_C(1) << Uid)) != 0) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            Context->Mpidrs[Uid] = NtasiReadU64(Madt + Offset + 68);
            Present |= UINT32_C(1) << Uid;
            if (Uid >= Count) {
                Count = Uid + 1;
            }
        }
        Offset += EntryLength;
    }
    if (Count == 0 || (Present & 1) == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->ProcessorCount = Count;
    InterlockedExchange(&Context->ProcessorPresent, (LONG)Present);
    InterlockedExchange(&Context->InitializedProcessorMask, 1);
    return STATUS_SUCCESS;
}

static volatile UCHAR *
NtasiDecodeBlTarget(volatile UCHAR *InstructionAddress, ULONG Instruction)
{
    LONG Displacement;

    Displacement = (LONG)(Instruction & UINT32_C(0x03ffffff));
    if ((Displacement & (LONG)UINT32_C(0x02000000)) != 0) {
        Displacement |= (LONG)UINT32_C(0xfc000000);
    }
    return InstructionAddress + ((LONGLONG)Displacement * 4);
}

static volatile UCHAR *
NtasiDecodeAdrpTarget(volatile UCHAR *InstructionAddress, ULONG Instruction)
{
    LONGLONG Immediate;
    ULONG_PTR Page;

    Immediate = (LONGLONG)(((Instruction >> 5) & UINT32_C(0x7ffff)) << 2) |
                (LONGLONG)((Instruction >> 29) & UINT32_C(3));
    if ((Immediate & (LONGLONG)UINT32_C(0x100000)) != 0) {
        Immediate -= (LONGLONG)UINT32_C(0x200000);
    }
    Page = ((ULONG_PTR)InstructionAddress) & ~(ULONG_PTR)UINT32_C(0xfff);
    return (volatile UCHAR *)(Page + (Immediate * UINT32_C(0x1000)));
}

static BOOLEAN
NtasiAddressIsInImage(volatile UCHAR *KernelBase, ULONG ImageSize,
                      volatile UCHAR *Address, SIZE_T Size)
{
    ULONG_PTR Base = (ULONG_PTR)KernelBase;
    ULONG_PTR Value = (ULONG_PTR)Address;

    return Value >= Base && Size <= ImageSize &&
           Value - Base <= (ULONG_PTR)ImageSize - Size;
}

static NTASI_HALP_LOOKUP_CONTROLLER
NtasiResolveLookupController(volatile UCHAR *KernelBase, ULONG ImageSize,
                             volatile UCHAR *RegisterController)
{
    ULONG Offset;

    for (Offset = 0; Offset + 12 <= UINT32_C(0x180); Offset += 4) {
        volatile UCHAR *InstructionAddress = RegisterController + Offset;
        ULONG Move = NtasiReadU32(InstructionAddress);
        ULONG Branch = NtasiReadU32(InstructionAddress + 4);
        ULONG CompareZero = NtasiReadU32(InstructionAddress + 8);
        volatile UCHAR *Target;
        ULONG ValidateOffset;
        BOOLEAN HasUnitLoad = FALSE;
        BOOLEAN HasReturn = FALSE;

        if (Move != UINT32_C(0x2a0603e0) ||
            (Branch & UINT32_C(0xfc000000)) != UINT32_C(0x94000000) ||
            (CompareZero & UINT32_C(0xff00001f)) !=
                UINT32_C(0xb4000000)) {
            continue;
        }
        Target = NtasiDecodeBlTarget(InstructionAddress + 4, Branch);
        if (!NtasiAddressIsInImage(KernelBase, ImageSize, Target, 0x60)) {
            continue;
        }
        for (ValidateOffset = 0; ValidateOffset < 0x60;
             ValidateOffset += 4) {
            ULONG Candidate = NtasiReadU32(Target + ValidateOffset);

            if ((Candidate & UINT32_C(0xffc003e0)) ==
                    UINT32_C(0xb9400000) &&
                ((Candidate >> 10) & UINT32_C(0xfff)) ==
                    UINT32_C(0x40)) {
                HasUnitLoad = TRUE;
            }
            if (Candidate == UINT32_C(0xd65f03c0)) {
                HasReturn = TRUE;
            }
        }
        if (HasUnitLoad && HasReturn) {
            return (NTASI_HALP_LOOKUP_CONTROLLER)(ULONG_PTR)Target;
        }
    }
    return NULL;
}

static volatile LONG *
NtasiResolveControllerCount(volatile UCHAR *KernelBase, ULONG ImageSize,
                            volatile UCHAR *RegisterController)
{
    volatile LONG *Found = NULL;
    ULONG Offset;

    for (Offset = NTASI_REGISTER_CONTROLLER_COUNT_SCAN_START;
         Offset + 16 <= NTASI_REGISTER_CONTROLLER_SCAN_SIZE; Offset += 4) {
        volatile UCHAR *AdrpAddress = RegisterController + Offset;
        ULONG Adrp = NtasiReadU32(AdrpAddress);
        ULONG BaseRegister;
        ULONG LoadIndex;

        if ((Adrp & UINT32_C(0x9f000000)) != UINT32_C(0x90000000)) {
            continue;
        }
        BaseRegister = Adrp & UINT32_C(0x1f);
        for (LoadIndex = 1; LoadIndex <= 5; ++LoadIndex) {
            ULONG Load = NtasiReadU32(AdrpAddress + LoadIndex * 4);
            ULONG ValueRegister;
            ULONG Immediate;
            ULONG AddIndex;

            if ((Load & UINT32_C(0xffc00000)) != UINT32_C(0xb9400000) ||
                ((Load >> 5) & UINT32_C(0x1f)) != BaseRegister) {
                continue;
            }
            ValueRegister = Load & UINT32_C(0x1f);
            Immediate = (Load >> 10) & UINT32_C(0xfff);
            for (AddIndex = LoadIndex + 1; AddIndex <= LoadIndex + 3;
                 ++AddIndex) {
                ULONG Add = NtasiReadU32(AdrpAddress + AddIndex * 4);
                ULONG StoreIndex;

                if ((Add & UINT32_C(0x7f000000)) !=
                        UINT32_C(0x11000000) ||
                    ((Add >> 22) & 1) != 0 ||
                    ((Add >> 10) & UINT32_C(0xfff)) != 1 ||
                    ((Add >> 5) & UINT32_C(0x1f)) != ValueRegister ||
                    (Add & UINT32_C(0x1f)) != ValueRegister) {
                    continue;
                }
                for (StoreIndex = AddIndex + 1;
                     StoreIndex <= AddIndex + 3; ++StoreIndex) {
                    ULONG Store =
                        NtasiReadU32(AdrpAddress + StoreIndex * 4);
                    volatile UCHAR *Page;
                    volatile LONG *Candidate;

                    if ((Store & UINT32_C(0xffc00000)) !=
                            UINT32_C(0xb9000000) ||
                        ((Store >> 5) & UINT32_C(0x1f)) != BaseRegister ||
                        (Store & UINT32_C(0x1f)) != ValueRegister ||
                        ((Store >> 10) & UINT32_C(0xfff)) != Immediate) {
                        continue;
                    }
                    Page = NtasiDecodeAdrpTarget(AdrpAddress, Adrp);
                    Candidate = (volatile LONG *)(Page + Immediate * 4);
                    if (!NtasiAddressIsInImage(
                            KernelBase, ImageSize,
                            (volatile UCHAR *)Candidate, sizeof(*Candidate)) ||
                        *Candidate != 0) {
                        continue;
                    }
                    if (Found != NULL && Found != Candidate) {
                        return NULL;
                    }
                    Found = Candidate;
                }
            }
        }
    }
    return Found;
}

/*
 * Walk down from VBAR_EL1 one page at a time until the ntoskrnl PE header
 * appears. VBAR points at the kernel's own exception vectors, so the image
 * base is always below it and the walk stays inside mapped memory; the bound
 * keeps a corrupted VBAR from running off into unmapped pages.
 */
#define NTASI_KERNEL_BASE_MAX_SCAN UINT32_C(0x01000000)

static BOOLEAN NtasiIsVaReadable(const volatile void *Address)
{
    ULONGLONG Par;
    ULONGLONG Va = (ULONGLONG)(ULONG_PTR)Address;

    __asm__ __volatile__("at s1e1r, %1\n\t"
                         "isb\n\t"
                         "mrs %0, par_el1"
                         : "=r"(Par)
                         : "r"(Va)
                         : "memory");
    return (Par & UINT64_C(1)) == 0;
}

static volatile UCHAR *
NtasiFindKernelBaseFromVbar(ULONGLONG Vbar)
{
    ULONG_PTR Page = (ULONG_PTR)Vbar & ~(ULONG_PTR)0xfff;
    ULONG Scanned;

    for (Scanned = 0; Scanned < NTASI_KERNEL_BASE_MAX_SCAN;
         Scanned += UINT32_C(0x1000)) {
        const UCHAR *Candidate = (const UCHAR *)(Page - Scanned);
        UINT32 ImageSize = 0;

        if ((ULONG_PTR)Candidate > Page) {
            break;
        }
        if (!NtasiIsVaReadable(Candidate)) {
            continue;
        }
        if (ntasi_nt_probe_image_header(Candidate, UINT32_C(0x1000),
                                        &ImageSize) != NTASI_NT_RESOLVE_OK) {
            continue;
        }
        /*
         * A PE header alone is not proof: driver images sit above ntoskrnl in
         * the same address range. Require the vectors we started from to fall
         * inside this image.
         */
        if (Vbar < (ULONGLONG)(ULONG_PTR)Candidate ||
            Vbar - (ULONGLONG)(ULONG_PTR)Candidate >= (ULONGLONG)ImageSize) {
            continue;
        }
        return (volatile UCHAR *)Candidate;
    }
    return NULL;
}

/*
 * Recover the pinned-table fields that can be read from image bytes alone.
 * Everything that needs the live carrier record is left zero and filled in
 * later by NtasiResolveDynamicCarrierSymbols; nothing here writes to the
 * kernel, so a failure costs only the native-AIC handoff.
 */
static NTSTATUS
NtasiResolveDynamicKernel(PNTASI_AIC_CONTEXT Context,
                          volatile UCHAR *KernelBase)
{
    struct ntasi_nt_static_symbols Symbols;
    enum ntasi_nt_resolve_status Status;
    UINT32 ImageSize = 0;

    gDynamicKernelResolved = FALSE;
    Status = ntasi_nt_probe_image_header((const UCHAR *)KernelBase,
                                         UINT32_C(0x1000), &ImageSize);
    if (Status != NTASI_NT_RESOLVE_OK) {
        gDynamicKernelStatus = (ULONG)Status;
        return STATUS_NOT_SUPPORTED;
    }
    Status = ntasi_nt_image_parse((const UCHAR *)KernelBase, ImageSize,
                                  (UINT64)(ULONG_PTR)KernelBase,
                                  &gDynamicKernelImage);
    if (Status != NTASI_NT_RESOLVE_OK) {
        gDynamicKernelStatus = (ULONG)Status;
        return STATUS_NOT_SUPPORTED;
    }
    Status = ntasi_nt_resolve_static(&gDynamicKernelImage,
                                     gRegisterControllerSignature,
                                     gRegisterLineSignature, &Symbols);
    if (Status != NTASI_NT_RESOLVE_OK) {
        gDynamicKernelStatus = (ULONG)Status;
        return STATUS_NOT_SUPPORTED;
    }

    RtlZeroMemory(&gDynamicKernelIdentity, sizeof(gDynamicKernelIdentity));
    gDynamicKernelIdentity.TimeDateStamp = gDynamicKernelImage.timestamp;
    gDynamicKernelIdentity.Checksum = gDynamicKernelImage.checksum;
    gDynamicKernelIdentity.ImageSize = gDynamicKernelImage.image_size;
    gDynamicKernelIdentity.VectorsRva =
        (ULONG)(_ReadStatusReg(ARM64_SYSREG(3, 0, 12, 0, 0)) -
                (ULONGLONG)(ULONG_PTR)KernelBase);
    gDynamicKernelIdentity.RegisterControllerRva =
        Symbols.register_controller_rva;
    gDynamicKernelIdentity.RegisterLineRva = Symbols.register_line_rva;
    gDynamicKernelIdentity.InterruptRegistrationAllowedRva =
        Symbols.registration_allowed_rva;
    gDynamicKernelIdentity.MmGetPhysicalAddressRva =
        Symbols.mm_get_physical_address_rva;
    gDynamicKernelIdentity.SweepIcacheRangeRva =
        Symbols.sweep_icache_range_rva;
    gDynamicKernelIdentity.PsciStartProcessorRva =
        Symbols.psci_start_processor_rva;
    gDynamicKernelIdentity.PsciStartHookRva = Symbols.psci_start_hook_rva;
    gDynamicKernelIdentity.PsciStartBl = Symbols.psci_start_bl;

    /*
     * The GIC hooks are installed against a registration template that has not
     * run yet, so there is no live record to read the two function pointers
     * from. Recover them from the code that is about to store them into the
     * initialization block, along with the hook sites and the exact original
     * instructions to restore on unhook.
     */
    {
        struct ntasi_nt_gic_sites Gic;

        Status = ntasi_nt_resolve_gic_registration(
            &gDynamicKernelImage, Symbols.register_controller_rva, &Gic);
        if (Status != NTASI_NT_RESOLVE_OK) {
            gDynamicKernelStatus = (ULONG)Status;
            return STATUS_NOT_SUPPORTED;
        }
        gDynamicKernelIdentity.Gic3InitializeLocalRva =
            Gic.initialize_local_rva;
        gDynamicKernelIdentity.Gic3SetLineStateRva = Gic.set_line_state_rva;
        gDynamicKernelIdentity.Gic3LocalHookRva = Gic.local.rva;
        gDynamicKernelIdentity.Gic3LocalAdrp = Gic.local.insn0;
        gDynamicKernelIdentity.Gic3LocalAdd = Gic.local.insn1;
        gDynamicKernelIdentity.Gic3LineHookRva = Gic.line.rva;
        gDynamicKernelIdentity.Gic3LineAdrp = Gic.line.insn0;
        gDynamicKernelIdentity.Gic3LineAdd = Gic.line.insn1;
        /*
         * The hook rewrites these into `adrp x9,..` + `add x10/x9,..`, so the
         * originals must already use those destination registers or the
         * replacement would write a different register than the template
         * reads back.
         */
        if (ntasi_nt_reg_rd(Gic.local.insn1) != 10u ||
            ntasi_nt_reg_rd(Gic.line.insn1) != 9u ||
            ntasi_nt_reg_rd(Gic.local.insn0) != 9u ||
            ntasi_nt_reg_rd(Gic.line.insn0) != 9u) {
            gDynamicKernelStatus = (ULONG)NTASI_NT_RESOLVE_NOT_FOUND;
            return STATUS_NOT_SUPPORTED;
        }
    }

    /*
     * The gate must already be open when the HAL extension runs; if it is not,
     * this byte is not the registration gate and every later write would land
     * somewhere unintended.
     */
    if (*(KernelBase + Symbols.registration_allowed_rva) != TRUE) {
        gDynamicKernelStatus = (ULONG)NTASI_NT_RESOLVE_NOT_FOUND;
        return STATUS_NOT_SUPPORTED;
    }

    (void)Context;
    gDynamicKernelResolved = TRUE;
    gDynamicKernelStatus = (ULONG)NTASI_NT_RESOLVE_OK;
    return STATUS_SUCCESS;
}

/*
 * Complete the dynamic identity from the two live pointers that only exist
 * once the carrier has registered: HalpInterruptController holds the carrier
 * record and HalpInterruptIpiLines holds its IPI line record. Pointer
 * identity is the only build-independent way to find either slot, and both
 * are needed before NtasiFinishDeferredGicHandoff may run.
 *
 * No-op when the pinned table matched. Fails closed on any ambiguity.
 */
static NTSTATUS
NtasiResolveDynamicSelectedSlots(PNTASI_AIC_CONTEXT Context,
                                 PVOID CarrierRecord, PVOID CarrierIpiLine,
                                 ULONG ListHeadRva)
{
    enum ntasi_nt_resolve_status Status;
    ULONG ControllerSlot = 0;
    ULONG IpiSlot = 0;

    if (!gDynamicKernelResolved) {
        return STATUS_SUCCESS;
    }
    if (Context == NULL || CarrierRecord == NULL || CarrierIpiLine == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (gDynamicKernelIdentity.InterruptControllerRva != 0u &&
        gDynamicKernelIdentity.InterruptIpiLinesRva != 0u) {
        return STATUS_SUCCESS;
    }
    Status = ntasi_nt_resolve_data_pointer_slot(
        &gDynamicKernelImage, (UINT64)(ULONG_PTR)CarrierRecord,
        ListHeadRva, &ControllerSlot);
    if (Status != NTASI_NT_RESOLVE_OK) {
        gDynamicKernelStatus = (ULONG)Status;
        return STATUS_NOT_SUPPORTED;
    }
    Status = ntasi_nt_resolve_data_pointer_slot(
        &gDynamicKernelImage, (UINT64)(ULONG_PTR)CarrierIpiLine, ListHeadRva,
        &IpiSlot);
    if (Status != NTASI_NT_RESOLVE_OK) {
        gDynamicKernelStatus = (ULONG)Status;
        return STATUS_NOT_SUPPORTED;
    }
    if (ControllerSlot == IpiSlot) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    gDynamicKernelIdentity.InterruptControllerRva = ControllerSlot;
    gDynamicKernelIdentity.InterruptIpiLinesRva = IpiSlot;
    return STATUS_SUCCESS;
}

/*
 * HalpInterruptIpiLines points at one of the carrier's own line records, but
 * which one cannot be read without already knowing the slot. Walk the carrier
 * line list instead and require exactly one record to have a data slot
 * pointing at it; that record is the IPI line and that slot is the symbol.
 */
static NTSTATUS
NtasiResolveDynamicSlotsFromCarrier(PNTASI_AIC_CONTEXT Context,
                                    PLIST_ENTRY Carrier)
{
    PLIST_ENTRY CarrierLineHead;
    PLIST_ENTRY Line;
    PVOID IpiLine = NULL;
    ULONGLONG ListHeadRva = (ULONGLONG)(ULONG_PTR)Context->DeferredListHead -
                            (ULONGLONG)(ULONG_PTR)Context->KernelBase;
    ULONG Walked = 0;

    if (!gDynamicKernelResolved) {
        return STATUS_SUCCESS;
    }
    /* The registered-controller list head is a kernel global. */
    if (ListHeadRva >= gDynamicKernelIdentity.ImageSize) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (gDynamicKernelIdentity.InterruptControllerRva != 0u &&
        gDynamicKernelIdentity.InterruptIpiLinesRva != 0u) {
        return STATUS_SUCCESS;
    }
    CarrierLineHead = (PLIST_ENTRY)((UCHAR *)Carrier +
                                    NTASI_REGISTERED_LINE_LIST_OFFSET);
    for (Line = CarrierLineHead->Flink; Line != CarrierLineHead;
         Line = Line->Flink) {
        ULONG Slot = 0;

        if (Line == NULL || Line->Flink == NULL || Line->Blink == NULL ||
            Line->Flink->Blink != Line || Line->Blink->Flink != Line) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (++Walked > NTASI_AIC_MAX_FLAT_IRQS) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (ntasi_nt_resolve_data_pointer_slot(
                &gDynamicKernelImage, (UINT64)(ULONG_PTR)Line,
                (ULONG)ListHeadRva, &Slot) != NTASI_NT_RESOLVE_OK) {
            continue;
        }
        if (IpiLine != NULL) {
            /* Two candidates: nothing here distinguishes them. */
            return STATUS_NOT_SUPPORTED;
        }
        IpiLine = Line;
    }
    if (IpiLine == NULL) {
        return STATUS_NOT_SUPPORTED;
    }
    return NtasiResolveDynamicSelectedSlots(Context, Carrier, IpiLine,
                                            (ULONG)ListHeadRva);
}

static NTSTATUS
NtasiResolvePinnedKernel(PNTASI_AIC_CONTEXT Context)
{
    ULONGLONG Vbar;
    volatile UCHAR *KernelBase = NULL;
    ULONG PeOffset;
    volatile UCHAR *Pe = NULL;
    volatile UCHAR *RegisterController = NULL;
    volatile UCHAR *RegisterLine = NULL;
    const NTASI_KERNEL_IDENTITY *Identity = NULL;
    ULONG Index;

    gPinnedKernelIdentity = NULL;
    gDynamicKernelResolved = FALSE;

    Vbar = _ReadStatusReg(ARM64_SYSREG(3, 0, 12, 0, 0));
    if (!NtasiVectorAnchorMatches((volatile UCHAR *)(ULONG_PTR)Vbar)) {
        return STATUS_NOT_SUPPORTED;
    }

    for (Index = 0; Index < RTL_NUMBER_OF(gKernelIdentities); ++Index) {
        const NTASI_KERNEL_IDENTITY *Candidate = &gKernelIdentities[Index];

        if (Vbar < Candidate->VectorsRva) {
            continue;
        }
        KernelBase =
            (volatile UCHAR *)(ULONG_PTR)(Vbar - Candidate->VectorsRva);
        if (!NtasiIsVaReadable(KernelBase) ||
            NtasiReadU16(KernelBase) != NTASI_MZ_SIGNATURE) {
            continue;
        }
        PeOffset = NtasiReadU32(KernelBase + 0x3c);
        if (PeOffset < 0x40 || PeOffset > 0x1000) {
            continue;
        }
        Pe = KernelBase + PeOffset;
        if (!NtasiIsVaReadable(Pe) || !NtasiIsVaReadable(Pe + 24 + 68)) {
            continue;
        }
        if (NtasiReadU32(Pe) == NTASI_PE_SIGNATURE &&
            NtasiReadU16(Pe + 4) == NTASI_PE_MACHINE_ARM64 &&
            NtasiReadU32(Pe + 8) == Candidate->TimeDateStamp &&
            NtasiReadU32(Pe + 24 + 56) == Candidate->ImageSize &&
            NtasiReadU32(Pe + 24 + 64) == Candidate->Checksum) {
            Identity = Candidate;
            break;
        }
    }
    if (Identity == NULL) {
        /*
         * Unknown kernel -- almost always a Windows Update that moved every
         * pinned RVA at once. Recover them from the image instead of giving
         * up; a failure here returns the same STATUS_NOT_SUPPORTED the pinned
         * path used to, so the carrier GICv3 owner survives either way.
         */
        NTSTATUS DynamicStatus;

        KernelBase = NtasiFindKernelBaseFromVbar(Vbar);
        if (KernelBase == NULL) {
            return STATUS_NOT_SUPPORTED;
        }
        DynamicStatus = NtasiResolveDynamicKernel(Context, KernelBase);
        if (!NT_SUCCESS(DynamicStatus)) {
            return DynamicStatus;
        }
        Identity = &gDynamicKernelIdentity;
    }

    RegisterController = KernelBase + Identity->RegisterControllerRva;
    RegisterLine = KernelBase + Identity->RegisterLineRva;
    if (!NtasiBytesEqual(RegisterController, gRegisterControllerSignature,
                         sizeof(gRegisterControllerSignature)) ||
        !NtasiBytesEqual(RegisterLine, gRegisterLineSignature,
                         sizeof(gRegisterLineSignature))) {
        return STATUS_NOT_SUPPORTED;
    }

    Context->RegisterController =
        (NTASI_HALP_REGISTER_CONTROLLER)(ULONG_PTR)RegisterController;
    Context->RegisterLine = (NTASI_HALP_REGISTER_LINE)(ULONG_PTR)RegisterLine;
    Context->LookupController = NtasiResolveLookupController(
        KernelBase, Identity->ImageSize, RegisterController);
    Context->ControllerCount = NtasiResolveControllerCount(
        KernelBase, Identity->ImageSize, RegisterController);
    if (Context->LookupController == NULL ||
        Context->ControllerCount == NULL) {
        Context->RegisterController = NULL;
        Context->RegisterLine = NULL;
        return STATUS_NOT_SUPPORTED;
    }
    gPinnedKernelIdentity = Identity;
    Context->KernelBase = KernelBase;
    return STATUS_SUCCESS;
}

static ULONG
NtasiEncodeAdrp(volatile UCHAR *InstructionAddress, const VOID *Target,
                ULONG Register)
{
    LONGLONG Delta;
    ULONGLONG Immediate;

    Delta = (LONGLONG)(((ULONG_PTR)Target & ~(ULONG_PTR)UINT32_C(0xfff)) -
                       ((ULONG_PTR)InstructionAddress &
                        ~(ULONG_PTR)UINT32_C(0xfff))) >>
            12;
    if (Delta < -INT64_C(0x100000) || Delta >= INT64_C(0x100000)) {
        return 0;
    }
    Immediate = (ULONGLONG)Delta & UINT64_C(0x1fffff);
    return UINT32_C(0x90000000) |
           (ULONG)((Immediate & 3) << 29) |
           (ULONG)(((Immediate >> 2) & UINT64_C(0x7ffff)) << 5) |
           (Register & UINT32_C(0x1f));
}

static ULONG
NtasiEncodeBl(volatile UCHAR *InstructionAddress, const VOID *Target)
{
    LONGLONG Delta = (LONGLONG)((ULONG_PTR)Target -
                                (ULONG_PTR)InstructionAddress);

    if ((Delta & 3) != 0 || Delta < -INT64_C(0x08000000) ||
        Delta >= INT64_C(0x08000000)) {
        return 0;
    }
    return UINT32_C(0x94000000) |
           ((ULONG)(Delta >> 2) & UINT32_C(0x03ffffff));
}

static NTSTATUS
NtasiPrepareRegistrationAllowedAlias(PNTASI_AIC_CONTEXT Context)
{
    const NTASI_KERNEL_IDENTITY *Identity = gPinnedKernelIdentity;
    NTASI_MM_GET_PHYSICAL_ADDRESS GetPhysicalAddress;
    PHYSICAL_ADDRESS Physical;
    PHYSICAL_ADDRESS Page;
    volatile UCHAR *Address;

    if (Context == NULL || Context->KernelBase == NULL || Identity == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (Context->RegistrationAllowedAlias != NULL) {
        return STATUS_SUCCESS;
    }
    Address = Context->KernelBase + Identity->InterruptRegistrationAllowedRva;
    if (*Address != TRUE) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    GetPhysicalAddress =
        (NTASI_MM_GET_PHYSICAL_ADDRESS)(ULONG_PTR)(
            Context->KernelBase + Identity->MmGetPhysicalAddressRva);
    Physical = GetPhysicalAddress((PVOID)Address);
    if (Physical.QuadPart == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->RegistrationAllowedAliasOffset =
        (ULONG)(Physical.QuadPart & UINT64_C(0xfff));
    Page.QuadPart = Physical.QuadPart & ~UINT64_C(0xfff);
    Context->RegistrationAllowedAlias =
        (volatile UCHAR *)HalMapIoSpace(Page, UINT32_C(0x1000), MmNonCached);
    if (Context->RegistrationAllowedAlias == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiWriteProtectedKernelByte(PNTASI_AIC_CONTEXT Context,
                              volatile UCHAR *Address, UCHAR Expected,
                              UCHAR Value)
{
    const NTASI_KERNEL_IDENTITY *Identity = gPinnedKernelIdentity;
    volatile UCHAR *Alias;

    if (Context == NULL || Context->KernelBase == NULL || Identity == NULL ||
        Address == NULL ||
        Address != Context->KernelBase +
                       Identity->InterruptRegistrationAllowedRva ||
        Context->RegistrationAllowedAlias == NULL || *Address != Expected) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Alias = Context->RegistrationAllowedAlias +
            Context->RegistrationAllowedAliasOffset;
    WRITE_REGISTER_UCHAR(Alias, Value);
    KeMemoryBarrier();
    if (*Address != Value) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiSetGicLocalHook(PNTASI_AIC_CONTEXT Context, BOOLEAN Install)
{
    const NTASI_KERNEL_IDENTITY *Identity = gPinnedKernelIdentity;
    volatile UCHAR *Site;
    NTASI_MM_GET_PHYSICAL_ADDRESS GetPhysicalAddress;
    NTASI_SWEEP_ICACHE_RANGE SweepIcacheRange;
    PHYSICAL_ADDRESS Physical;
    PHYSICAL_ADDRESS Page;
    volatile UCHAR *Alias;
    ULONG Offset;
    ULONG Expected0;
    ULONG Expected1;
    ULONG Value0;
    ULONG Value1;

    if (Context == NULL || Context->KernelBase == NULL || Identity == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Site = Context->KernelBase + Identity->Gic3LocalHookRva;
    if (!Context->GicLocalHookInstalled) {
        if (!Install || NtasiReadU32(Site) != Identity->Gic3LocalAdrp ||
            NtasiReadU32(Site + 4) != Identity->Gic3LocalAdd) {
            return STATUS_NOT_SUPPORTED;
        }
        Context->GicLocalOriginalInstructions[0] =
            Identity->Gic3LocalAdrp;
        Context->GicLocalOriginalInstructions[1] =
            Identity->Gic3LocalAdd;
        Context->GicLocalHookInstructions[0] = NtasiEncodeAdrp(
            Site, AppleAicDelayedGicInitializeLocalUnit, 9);
        Context->GicLocalHookInstructions[1] =
            UINT32_C(0x91000000) |
            (((ULONG)(ULONG_PTR)AppleAicDelayedGicInitializeLocalUnit &
              UINT32_C(0xfff)) << 10) |
            (UINT32_C(9) << 5) | UINT32_C(10);
        if (Context->GicLocalHookInstructions[0] == 0) {
            return STATUS_NOT_SUPPORTED;
        }
    } else if (Install) {
        return STATUS_SUCCESS;
    }

    Expected0 = Install ? Context->GicLocalOriginalInstructions[0]
                        : Context->GicLocalHookInstructions[0];
    Expected1 = Install ? Context->GicLocalOriginalInstructions[1]
                        : Context->GicLocalHookInstructions[1];
    Value0 = Install ? Context->GicLocalHookInstructions[0]
                     : Context->GicLocalOriginalInstructions[0];
    Value1 = Install ? Context->GicLocalHookInstructions[1]
                     : Context->GicLocalOriginalInstructions[1];
    if (NtasiReadU32(Site) != Expected0 ||
        NtasiReadU32(Site + 4) != Expected1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    GetPhysicalAddress =
        (NTASI_MM_GET_PHYSICAL_ADDRESS)(ULONG_PTR)(
            Context->KernelBase + Identity->MmGetPhysicalAddressRva);
    SweepIcacheRange =
        (NTASI_SWEEP_ICACHE_RANGE)(ULONG_PTR)(
            Context->KernelBase + Identity->SweepIcacheRangeRva);
    Physical = GetPhysicalAddress((PVOID)Site);
    if (Physical.QuadPart == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Offset = (ULONG)(Physical.QuadPart & UINT64_C(0xfff));
    Page.QuadPart = Physical.QuadPart & ~UINT64_C(0xfff);
    Alias = (volatile UCHAR *)HalMapIoSpace(Page, UINT32_C(0x1000),
                                            MmNonCached);
    if (Alias == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Alias + Offset), Value0);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Alias + Offset + 4), Value1);
    KeMemoryBarrier();
    HalUnmapIoSpace((PVOID)Alias, UINT32_C(0x1000));
    SweepIcacheRange(FALSE, (PVOID)Site, 8);
    _InstructionSynchronizationBarrier();
    if (NtasiReadU32(Site) != Value0 || NtasiReadU32(Site + 4) != Value1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->GicLocalHookInstalled = Install;
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiSetGicLineHook(PNTASI_AIC_CONTEXT Context, BOOLEAN Install)
{
    const NTASI_KERNEL_IDENTITY *Identity = gPinnedKernelIdentity;
    volatile UCHAR *Site;
    NTASI_MM_GET_PHYSICAL_ADDRESS GetPhysicalAddress;
    NTASI_SWEEP_ICACHE_RANGE SweepIcacheRange;
    PHYSICAL_ADDRESS Physical;
    PHYSICAL_ADDRESS Page;
    volatile UCHAR *Alias;
    ULONG Offset;
    ULONG Expected0;
    ULONG Expected1;
    ULONG Value0;
    ULONG Value1;

    if (Context == NULL || Context->KernelBase == NULL || Identity == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Site = Context->KernelBase + Identity->Gic3LineHookRva;
    if (!Context->GicLineHookInstalled) {
        if (!Install || NtasiReadU32(Site) != Identity->Gic3LineAdrp ||
            NtasiReadU32(Site + 4) != Identity->Gic3LineAdd) {
            return STATUS_NOT_SUPPORTED;
        }
        Context->GicLineOriginalInstructions[0] =
            Identity->Gic3LineAdrp;
        Context->GicLineOriginalInstructions[1] =
            Identity->Gic3LineAdd;
        Context->GicLineHookInstructions[0] = NtasiEncodeAdrp(
            Site, AppleAicCarrierSetLineState, 9);
        Context->GicLineHookInstructions[1] =
            UINT32_C(0x91000000) |
            (((ULONG)(ULONG_PTR)AppleAicCarrierSetLineState &
              UINT32_C(0xfff)) << 10) |
            (UINT32_C(9) << 5) | UINT32_C(9);
        if (Context->GicLineHookInstructions[0] == 0) {
            return STATUS_NOT_SUPPORTED;
        }
        Context->CarrierSetLineState =
            (PVOID)(ULONG_PTR)(Context->KernelBase +
                              Identity->Gic3SetLineStateRva);
    } else if (Install) {
        return STATUS_SUCCESS;
    }

    Expected0 = Install ? Context->GicLineOriginalInstructions[0]
                        : Context->GicLineHookInstructions[0];
    Expected1 = Install ? Context->GicLineOriginalInstructions[1]
                        : Context->GicLineHookInstructions[1];
    Value0 = Install ? Context->GicLineHookInstructions[0]
                     : Context->GicLineOriginalInstructions[0];
    Value1 = Install ? Context->GicLineHookInstructions[1]
                     : Context->GicLineOriginalInstructions[1];
    if (NtasiReadU32(Site) != Expected0 ||
        NtasiReadU32(Site + 4) != Expected1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    GetPhysicalAddress =
        (NTASI_MM_GET_PHYSICAL_ADDRESS)(ULONG_PTR)(
            Context->KernelBase + Identity->MmGetPhysicalAddressRva);
    SweepIcacheRange =
        (NTASI_SWEEP_ICACHE_RANGE)(ULONG_PTR)(
            Context->KernelBase + Identity->SweepIcacheRangeRva);
    Physical = GetPhysicalAddress((PVOID)Site);
    if (Physical.QuadPart == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Offset = (ULONG)(Physical.QuadPart & UINT64_C(0xfff));
    Page.QuadPart = Physical.QuadPart & ~UINT64_C(0xfff);
    Alias = (volatile UCHAR *)HalMapIoSpace(Page, UINT32_C(0x1000),
                                            MmNonCached);
    if (Alias == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Alias + Offset), Value0);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Alias + Offset + 4), Value1);
    KeMemoryBarrier();
    HalUnmapIoSpace((PVOID)Alias, UINT32_C(0x1000));
    SweepIcacheRange(FALSE, (PVOID)Site, 8);
    _InstructionSynchronizationBarrier();
    if (NtasiReadU32(Site) != Value0 || NtasiReadU32(Site + 4) != Value1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->GicLineHookInstalled = Install;
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiSetPsciStartHook(PNTASI_AIC_CONTEXT Context, BOOLEAN Install)
{
    const NTASI_KERNEL_IDENTITY *Identity = gPinnedKernelIdentity;
    volatile UCHAR *Site;
    NTASI_MM_GET_PHYSICAL_ADDRESS GetPhysicalAddress;
    NTASI_SWEEP_ICACHE_RANGE SweepIcacheRange;
    PHYSICAL_ADDRESS Physical;
    PHYSICAL_ADDRESS Page;
    volatile UCHAR *Alias;
    ULONG Offset;
    ULONG Expected;
    ULONG Value;

    if (Context == NULL || Context->KernelBase == NULL || Identity == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Site = Context->KernelBase + Identity->PsciStartHookRva;
    if (!Context->PsciStartHookInstalled) {
        if (!Install || NtasiReadU32(Site) != Identity->PsciStartBl) {
            return STATUS_NOT_SUPPORTED;
        }
        Context->PsciStartOriginalInstruction = Identity->PsciStartBl;
        Context->PsciStartHookInstruction =
            NtasiEncodeBl(Site, AppleAicDelayedPsciStartProcessor);
        if (Context->PsciStartHookInstruction == 0) {
            return STATUS_NOT_SUPPORTED;
        }
    } else if (Install) {
        return STATUS_SUCCESS;
    }

    Expected = Install ? Context->PsciStartOriginalInstruction
                       : Context->PsciStartHookInstruction;
    Value = Install ? Context->PsciStartHookInstruction
                    : Context->PsciStartOriginalInstruction;
    if (NtasiReadU32(Site) != Expected) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    GetPhysicalAddress =
        (NTASI_MM_GET_PHYSICAL_ADDRESS)(ULONG_PTR)(
            Context->KernelBase + Identity->MmGetPhysicalAddressRva);
    SweepIcacheRange =
        (NTASI_SWEEP_ICACHE_RANGE)(ULONG_PTR)(
            Context->KernelBase + Identity->SweepIcacheRangeRva);
    Physical = GetPhysicalAddress((PVOID)Site);
    if (Physical.QuadPart == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Offset = (ULONG)(Physical.QuadPart & UINT64_C(0xfff));
    Page.QuadPart = Physical.QuadPart & ~UINT64_C(0xfff);
    Alias = (volatile UCHAR *)HalMapIoSpace(Page, UINT32_C(0x1000),
                                            MmNonCached);
    if (Alias == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Alias + Offset), Value);
    KeMemoryBarrier();
    HalUnmapIoSpace((PVOID)Alias, UINT32_C(0x1000));
    SweepIcacheRange(FALSE, (PVOID)Site, sizeof(ULONG));
    _InstructionSynchronizationBarrier();
    if (NtasiReadU32(Site) != Value) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->PsciStartHookInstalled = Install;
    return STATUS_SUCCESS;
}

static volatile ULONG *
NtasiMmio32(PNTASI_AIC_CONTEXT Context, ULONGLONG PhysicalAddress)
{
    ULONGLONG Offset;

    if (Context->Registers != NULL &&
        PhysicalAddress >= Context->Layout.controller_base) {
        Offset = PhysicalAddress - Context->Layout.controller_base;
        if (Offset <= Context->Layout.controller_size - sizeof(ULONG)) {
            return (volatile ULONG *)(Context->Registers + (SIZE_T)Offset);
        }
    }
    if (Context->EventRegisters != NULL &&
        PhysicalAddress >= Context->Firmware.event_base) {
        Offset = PhysicalAddress - Context->Firmware.event_base;
        if (Offset <= Context->Firmware.event_size - sizeof(ULONG)) {
            return (volatile ULONG *)(Context->EventRegisters +
                                      (SIZE_T)Offset);
        }
    }
    return NULL;
}

static BOOLEAN NtasiLineIsValid(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    uint32_t Die;
    uint32_t Irq;

    return ntasi_aic_native_decode_irq(&Context->Layout, FlatIrq, &Die, &Irq) ==
           NTASI_AIC_NATIVE_OK;
}

static BOOLEAN
NtasiProcessorIsPresent(PNTASI_AIC_CONTEXT Context, ULONG ProcessorNumber)
{
    ULONG Present;

    if (ProcessorNumber >= NTASI_AIC_MAX_CPUS) {
        return FALSE;
    }
    Present = (ULONG)Context->ProcessorPresent;
    return (Present & (UINT32_C(1) << ProcessorNumber)) != 0;
}

static BOOLEAN NtasiLineIsEnabled(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    LONG LocalMask;
    ULONG Cpu;
    ULONG Word;
    ULONG Bit;

    switch (FlatIrq) {
    case NTASI_AIC_LINE_TIMER_PHYS: LocalMask = 1 << 0; break;
    case NTASI_AIC_LINE_TIMER_VIRT: LocalMask = 1 << 1; break;
    case NTASI_AIC_LINE_TIMER_SEC: LocalMask = 1 << 2; break;
    case NTASI_AIC_LINE_TIMER_HYP: LocalMask = 1 << 3; break;
    case NTASI_AIC_LINE_CPU_PMU_E: LocalMask = 1 << 4; break;
    case NTASI_AIC_LINE_CPU_PMU: LocalMask = 1 << 5; break;
    case NTASI_AIC_LINE_FAST_IPI: LocalMask = 1 << 6; break;
    default: LocalMask = 0; break;
    }
    if (LocalMask != 0) {
        Cpu = NtasiCurrentProcessor(Context);
        return Cpu < NTASI_AIC_MAX_CPUS &&
               (Context->LocalEnabled[Cpu] & LocalMask) != 0;
    }
    if (!NtasiLineIsValid(Context, FlatIrq)) {
        return FALSE;
    }
    Word = FlatIrq >> 5;
    Bit = UINT32_C(1) << (FlatIrq & 31);
    return (((ULONG)Context->Enabled[Word]) & Bit) != 0;
}

/* Fast path for registry entries, which are already validated hardware pins. */
static BOOLEAN
NtasiHardwareLineIsEnabled(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    ULONG Word;
    ULONG Bit;

    if (Context == NULL || FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return FALSE;
    }
    Word = FlatIrq >> 5;
    Bit = UINT32_C(1) << (FlatIrq & 31);
    return (((ULONG)Context->Enabled[Word]) & Bit) != 0;
}

static VOID
NtasiRememberLineState(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq,
                       BOOLEAN Enabled)
{
    LONG Bit;
    ULONG Cpu;
    ULONG Word;

    switch (FlatIrq) {
    case NTASI_AIC_LINE_TIMER_PHYS: Bit = 1 << 0; break;
    case NTASI_AIC_LINE_TIMER_VIRT: Bit = 1 << 1; break;
    case NTASI_AIC_LINE_TIMER_SEC: Bit = 1 << 2; break;
    case NTASI_AIC_LINE_TIMER_HYP: Bit = 1 << 3; break;
    case NTASI_AIC_LINE_CPU_PMU_E: Bit = 1 << 4; break;
    case NTASI_AIC_LINE_CPU_PMU: Bit = 1 << 5; break;
    case NTASI_AIC_LINE_FAST_IPI: Bit = 1 << 6; break;
    default: Bit = 0; break;
    }
    if (Bit != 0) {
        Cpu = NtasiCurrentProcessor(Context);
        if (Cpu >= NTASI_AIC_MAX_CPUS) {
            return;
        }
        if (Enabled) {
            InterlockedOr(&Context->LocalEnabled[Cpu], Bit);
        } else {
            InterlockedAnd(&Context->LocalEnabled[Cpu], ~Bit);
        }
        return;
    }
    if (!NtasiLineIsValid(Context, FlatIrq)) {
        return;
    }
    Word = FlatIrq >> 5;
    Bit = (LONG)(UINT32_C(1) << (FlatIrq & 31));

    if (Enabled) {
        InterlockedOr(&Context->Enabled[Word], Bit);
    } else {
        InterlockedAnd(&Context->Enabled[Word], ~Bit);
    }
}

static BOOLEAN NtasiLineIsProcessorLocal(ULONG FlatIrq)
{
    return (FlatIrq >= NTASI_AIC_LINE_TIMER_PHYS &&
            FlatIrq <= NTASI_AIC_LINE_CPU_PMU);
}

/*
 * Admissible-delivery bookkeeping and the cross-processor forwarding queue.
 *
 * These deliberately live outside NTASI_AIC_CONTEXT.  The context is the
 * registered controller's InternalData, its size is published to Windows as
 * InternalDataSize, and a long list of live-debug offsets (LocalEnabled
 * +0x584, CurrentPriority +0x684, Enabled +0x704, LinePriority +0x1704,
 * TargetCpu +0x9704) is validated against real hardware captures.  Keeping the
 * new state in file-scope statics leaves that ABI and every one of those
 * offsets byte-identical.
 *
 * gNtasiLineTargetMask[irq] is the set of processors Windows may dispatch the
 * line on, as reported through SetLineState's ProcessorTarget.  Zero means "no
 * rule recorded", which forwarding treats as unrestricted.
 */
static volatile LONG gNtasiLineTargetMask[NTASI_AIC_MAX_FLAT_IRQS];

/*
 * SetPriority is one of the hottest controller callbacks.  Walking all 1961
 * T6020 inputs (or even a rotating 128-input window) on every IRQL transition
 * is both unnecessary and observably expensive.  Keep a monotonic list of
 * lines Windows has actually connected instead.  A line is inserted once;
 * later disable/enable cycles reuse the same slot and disabled entries are
 * skipped by the caller.
 *
 * The encoded line is FlatIrq + 1 so zero remains the unpublished value.  The
 * count may become visible before the slot, which is harmless: SetLineState
 * has not published Enabled[] yet and a concurrent SetPriority simply skips
 * the zero slot.  SetLineState then samples the already-published CPU
 * priorities before programming the source.
 */
static volatile LONG gNtasiConnectedLineSeen[NTASI_AIC_BITMAP_WORDS];
static volatile LONG gNtasiConnectedLines[NTASI_AIC_MAX_FLAT_IRQS];
static volatile LONG gNtasiConnectedLineCount;
/*
 * Windows retains the carrier standard-line state array after handoff.  Late
 * PnP can update an aliased GSIV there without calling the replacement
 * SetLineState callback, so keep its validated bounds for reconciliation.
 */
static volatile INTERRUPT_LINE_STATE *gNtasiCarrierStandardStates;
static ULONG gNtasiCarrierStandardStateCount;

/*
 * EVENT reads auto-mask hardware sources.  These bitmaps distinguish that
 * hardware-owned active mask from a mask deliberately applied because no CPU
 * in the Windows affinity set can currently accept the line.  SetPriority may
 * remove only the latter; it must never reopen a source whose Windows ISR has
 * not reached EOI yet.
 */
static volatile LONG gNtasiHardwareLineActive[NTASI_AIC_BITMAP_WORDS];
static volatile LONG gNtasiPriorityMasked[NTASI_AIC_BITMAP_WORDS];
static volatile LONG gNtasiPriorityMaskedCount;
/*
 * Windows 11 ARM64 (26200) uses lazy software IRQL and relies on the interrupt
 * controller's active running priority (analogous to GICv3 ICC_RPR_EL1) to
 * prevent an active ISR from being preempted by an equal- or lower-priority
 * interrupt.  KiInterruptException restores OldIrql directly without draining
 * KPRCB->DeferredInterrupts, so any equal/lower-priority interrupt accepted
 * while an ISR is active gets stranded in KPRCB->DeferredInterrupts and leaks
 * its Context->Active slot (causing a 128-generation Fast-IPI wrap deadlock on
 * high-core-count SMP boots).  Track the exact IPI class priorities here
 * (populated from the carrier IPI line states and SetLineState, with 26200's
 * architectural defaults 0xe01=14, 0xd02=13, 0xf05=15) so AcceptAndGetSource
 * enforces strict running-priority preemption across IPI, timer, and HW lines.
 */
static UCHAR gNtasiIpiLinePriority[NTASI_AIC_IPI_LINE_COUNT] = {
    14u, 13u, 15u, 14u, 14u, 14u, 14u, 14u
};
/*
 * HCR.VI is masked only by PSTATE.I, not by Windows' controller-priority
 * threshold.  This per-CPU bit owns the rare interval after EVENT(3) was read
 * at a blocked IRQL and before m1n1 reposts that same timer generation.
 */
static volatile LONG gNtasiTimerBridgeDeferred[NTASI_AIC_MAX_CPUS];

static VOID NtasiResetLineAdmissionState(VOID)
{
    static const UCHAR DefaultIpiPriority[NTASI_AIC_IPI_LINE_COUNT] = {
        14u, 13u, 15u, 14u, 14u, 14u, 14u, 14u
    };

    RtlZeroMemory((PVOID)gNtasiLineTargetMask,
                  sizeof(gNtasiLineTargetMask));
    RtlZeroMemory((PVOID)gNtasiConnectedLineSeen,
                  sizeof(gNtasiConnectedLineSeen));
    RtlZeroMemory((PVOID)gNtasiConnectedLines,
                  sizeof(gNtasiConnectedLines));
    InterlockedExchange(&gNtasiConnectedLineCount, 0);
    gNtasiCarrierStandardStates = NULL;
    gNtasiCarrierStandardStateCount = 0;
    RtlZeroMemory((PVOID)gNtasiHardwareLineActive,
                  sizeof(gNtasiHardwareLineActive));
    RtlZeroMemory((PVOID)gNtasiPriorityMasked,
                  sizeof(gNtasiPriorityMasked));
    InterlockedExchange(&gNtasiPriorityMaskedCount, 0);
    RtlCopyMemory(gNtasiIpiLinePriority, DefaultIpiPriority,
                  sizeof(gNtasiIpiLinePriority));
    RtlZeroMemory((PVOID)gNtasiTimerBridgeDeferred,
                  sizeof(gNtasiTimerBridgeDeferred));
}

static ULONG NtasiIpiClassPriority(ULONG IpiClass)
{
    ULONG Priority;

    if (IpiClass >= NTASI_AIC_IPI_LINE_COUNT) {
        return 14u;
    }
    Priority = gNtasiIpiLinePriority[IpiClass];
    return Priority != 0 ? Priority : 14u;
}

static ULONG NtasiLocalRequestPriority(PNTASI_AIC_CONTEXT Context)
{
    ULONG Priority;

    if (Context == NULL) {
        return 13u;
    }
    Priority = Context->LinePriority[NTASI_GIC_GTDT_VIRTUAL_LINE];
    return Priority != 0 ? Priority : 13u;
}

static ULONG NtasiActiveRunningPriority(PNTASI_AIC_CONTEXT Context, ULONG Cpu)
{
    LONG Depth;
    LONG Index;
    ULONG MaxPriority = 0;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS) {
        return 0;
    }
    Depth = Context->ActiveDepth[Cpu];
    if (Depth <= 0) {
        return 0;
    }
    if (Depth > (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH) {
        Depth = (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH;
    }
    for (Index = 0; Index < Depth; ++Index) {
        struct ntasi_aic_native_active_event Active =
            Context->Active[Cpu][Index];
        ULONG Type;
        ULONG Priority;

        if (!Active.valid) {
            continue;
        }
        Type = (Active.raw_event >> 16) & UINT32_C(0xff);
        if (Type == NTASI_AIC_EVENT_TYPE_IPI) {
            if (Active.flat_irq >= NTASI_AIC_LINE_FAST_IPI &&
                Active.flat_irq <
                    NTASI_AIC_LINE_FAST_IPI + NTASI_AIC_IPI_LINE_COUNT) {
                Priority = NtasiIpiClassPriority(
                    Active.flat_irq - NTASI_AIC_LINE_FAST_IPI);
            } else {
                Priority = NtasiLocalRequestPriority(Context);
            }
        } else if (Type == NTASI_AIC_EVENT_TYPE_HW) {
            Priority = Active.flat_irq < NTASI_AIC_MAX_FLAT_IRQS
                           ? Context->LinePriority[Active.flat_irq]
                           : 0;
            if (Priority == 0) {
                Priority = 3u;
            }
        } else {
            Priority = NtasiLocalRequestPriority(Context);
        }
        if (Priority > MaxPriority) {
            MaxPriority = Priority;
        }
    }
    return MaxPriority;
}

static ULONG NtasiEffectiveCpuPriority(PNTASI_AIC_CONTEXT Context, ULONG Cpu)
{
    ULONG SoftwarePriority;
    ULONG RunningPriority;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS) {
        return 0;
    }
    SoftwarePriority = (ULONG)Context->CurrentPriority[Cpu];
    RunningPriority = NtasiActiveRunningPriority(Context, Cpu);
    return RunningPriority > SoftwarePriority ? RunningPriority
                                              : SoftwarePriority;
}

static VOID NtasiTrackConnectedLine(ULONG FlatIrq)
{
    ULONG Word;
    LONG Bit;
    LONG Slot;

    if (FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return;
    }
    Word = FlatIrq >> 5;
    Bit = (LONG)(UINT32_C(1) << (FlatIrq & 31));
    if ((InterlockedOr(&gNtasiConnectedLineSeen[Word], Bit) & Bit) != 0) {
        return;
    }
    Slot = InterlockedIncrement(&gNtasiConnectedLineCount) - 1;
    if (Slot < 0 || Slot >= (LONG)NTASI_AIC_MAX_FLAT_IRQS) {
        return;
    }
    KeMemoryBarrier();
    InterlockedExchange(&gNtasiConnectedLines[Slot], (LONG)FlatIrq + 1);
}

static BOOLEAN
NtasiAtomicLineBitIsSet(volatile LONG *Bitmap, ULONG FlatIrq)
{
    ULONG Word;
    LONG Bit;

    if (Bitmap == NULL || FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return FALSE;
    }
    Word = FlatIrq >> 5;
    Bit = (LONG)(UINT32_C(1) << (FlatIrq & 31));
    return (Bitmap[Word] & Bit) != 0;
}

static BOOLEAN
NtasiAtomicLineBitSet(volatile LONG *Bitmap, ULONG FlatIrq, BOOLEAN Set)
{
    ULONG Word;
    LONG Bit;
    LONG Previous;

    if (Bitmap == NULL || FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return FALSE;
    }
    Word = FlatIrq >> 5;
    Bit = (LONG)(UINT32_C(1) << (FlatIrq & 31));
    Previous = Set ? InterlockedOr(&Bitmap[Word], Bit)
                   : InterlockedAnd(&Bitmap[Word], ~Bit);
    return (Previous & Bit) != 0;
}

static BOOLEAN NtasiClaimHardwareLine(ULONG FlatIrq)
{
    return !NtasiAtomicLineBitSet(gNtasiHardwareLineActive, FlatIrq, TRUE);
}

static BOOLEAN NtasiReleaseHardwareLine(ULONG FlatIrq)
{
    return NtasiAtomicLineBitSet(gNtasiHardwareLineActive, FlatIrq, FALSE);
}

#define NTASI_AIC_FORWARD_SLOT_FREE  0
#define NTASI_AIC_FORWARD_SLOT_CLAIM 1
#define NTASI_AIC_FORWARD_SLOT_READY 2
#define NTASI_AIC_FORWARD_CONTROL_STATE_MASK UINT64_C(0x3)
#define NTASI_AIC_FORWARD_CONTROL_GENERATION_MASK UINT64_C(0x3fffffff)

typedef struct _NTASI_AIC_FORWARD_SLOT {
    /* State and generation share one atomic word to close slot ABA races. */
    volatile LONGLONG Control;
    volatile ULONG RawEvent;
    volatile ULONG FlatIrq;
} NTASI_AIC_FORWARD_SLOT;

/*
 * Multi-producer (any accepting CPU) / single-consumer (the target CPU) set of
 * bounded slots. Entries are independent hardware lines, so slot order is not
 * a correctness property. Producers claim each slot directly with a
 * generation-qualified CAS. This avoids a target-wide producer lock and makes
 * contention local to one slot; a losing producer immediately tries the next
 * slot. The global hardware-line-active bitmap is the single-owner authority:
 * every initial push follows NtasiClaimHardwareLine, and a re-forward keeps
 * that claim until the one final EOI or explicit drop. Consequently a second
 * live queue entry for the same acknowledged token cannot be produced here.
 *
 * Exhausting the bounded scan is deliberately fail-open: the caller retains
 * the acknowledged event and may try another target or reopen the source. An
 * interrupt path never waits for a producer or consumer.
 */
static NTASI_AIC_FORWARD_SLOT
    gNtasiForward[NTASI_AIC_MAX_CPUS][NTASI_AIC_FORWARD_DEPTH];
static volatile LONG gNtasiForwardReady[NTASI_AIC_MAX_CPUS];
static volatile LONG gNtasiForwardSent;
static volatile LONG gNtasiForwardDispatched;
static volatile LONG gNtasiForwardDropped;

static ULONGLONG
NtasiForwardControlValue(ULONG Generation, ULONG State)
{
    return (((ULONGLONG)Generation &
             NTASI_AIC_FORWARD_CONTROL_GENERATION_MASK)
            << 2) |
           (ULONGLONG)State;
}

static ULONG NtasiForwardControlState(ULONGLONG Control)
{
    return (ULONG)(Control & NTASI_AIC_FORWARD_CONTROL_STATE_MASK);
}

static ULONG NtasiForwardControlGeneration(ULONGLONG Control)
{
    return (ULONG)((Control >> 2) &
                   NTASI_AIC_FORWARD_CONTROL_GENERATION_MASK);
}

static ULONGLONG NtasiForwardControlLoad(
    NTASI_AIC_FORWARD_SLOT *Entry)
{
    return (ULONGLONG)InterlockedCompareExchange64(&Entry->Control, 0, 0);
}

static BOOLEAN
NtasiPushForwardedLine(ULONG TargetCpu, ULONG RawEvent, ULONG FlatIrq,
                       PULONG SlotIndex, PULONG Generation)
{
    NTASI_AIC_FORWARD_SLOT *Entry;
    ULONGLONG Control;
    ULONGLONG Expected;
    ULONG NextGeneration;
    ULONG Slot;

    if (TargetCpu >= NTASI_AIC_MAX_CPUS || RawEvent == 0 ||
        SlotIndex == NULL || Generation == NULL) {
        return FALSE;
    }
    for (Slot = 0; Slot < NTASI_AIC_FORWARD_DEPTH; ++Slot) {
        Entry = &gNtasiForward[TargetCpu][Slot];
        Control = NtasiForwardControlLoad(Entry);
        if (NtasiForwardControlState(Control) !=
            NTASI_AIC_FORWARD_SLOT_FREE) {
            continue;
        }
        NextGeneration = (NtasiForwardControlGeneration(Control) + 1u) &
                         (ULONG)NTASI_AIC_FORWARD_CONTROL_GENERATION_MASK;
        if (NextGeneration == 0) {
            NextGeneration = 1;
        }
        Expected = NtasiForwardControlValue(
            NtasiForwardControlGeneration(Control),
            NTASI_AIC_FORWARD_SLOT_FREE);
        if ((ULONGLONG)InterlockedCompareExchange64(
                &Entry->Control,
                (LONGLONG)NtasiForwardControlValue(
                    NextGeneration, NTASI_AIC_FORWARD_SLOT_CLAIM),
                (LONGLONG)Expected) != Expected) {
            continue;
        }

        Entry->RawEvent = RawEvent;
        Entry->FlatIrq = FlatIrq;
        KeMemoryBarrier();
        /* Keep ready conservative while CLAIM is becoming READY.  A wake is
         * issued only after this function returns, and Accept rechecks the
         * count before retiring any racing transport generation. */
        InterlockedIncrement(&gNtasiForwardReady[TargetCpu]);
        KeMemoryBarrier();
        InterlockedExchange64(
            &Entry->Control,
            (LONGLONG)NtasiForwardControlValue(
                NextGeneration, NTASI_AIC_FORWARD_SLOT_READY));
        *SlotIndex = Slot;
        *Generation = NextGeneration;
        return TRUE;
    }
    return FALSE;
}

/*
 * Take a published entry back after a failed wake.  Returns FALSE when the
 * target has already claimed it, in which case that processor owns the token
 * and the producer must not dispatch the same event again.
 */
static BOOLEAN NtasiReclaimForwardedLine(ULONG TargetCpu, ULONG SlotIndex,
                                         ULONG RawEvent, ULONG Generation)
{
    NTASI_AIC_FORWARD_SLOT *Entry;
    ULONGLONG Expected;
    ULONGLONG Control;

    if (TargetCpu >= NTASI_AIC_MAX_CPUS ||
        SlotIndex >= NTASI_AIC_FORWARD_DEPTH || RawEvent == 0 ||
        Generation == 0) {
        return FALSE;
    }
    Entry = &gNtasiForward[TargetCpu][SlotIndex];
    Control = NtasiForwardControlLoad(Entry);
    Expected = NtasiForwardControlValue(
        Generation, NTASI_AIC_FORWARD_SLOT_READY);
    if (Control != Expected || Entry->RawEvent != RawEvent) {
        return FALSE;
    }
    /* The generation in Control prevents a stale reclaim from stealing a
     * newly reused slot even if the slot passed READY -> FREE -> READY. */
    if ((ULONGLONG)InterlockedCompareExchange64(
            &Entry->Control,
            (LONGLONG)NtasiForwardControlValue(
                Generation, NTASI_AIC_FORWARD_SLOT_FREE),
            (LONGLONG)Expected) != Expected) {
        return FALSE;
    }
    InterlockedDecrement(&gNtasiForwardReady[TargetCpu]);
    return TRUE;
}

static BOOLEAN
NtasiPopForwardedLineAbovePriority(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                                   ULONG MinPriority, PULONG RawEvent,
                                   PULONG FlatIrq, PULONG Generation)
{
    ULONGLONG Control;
    ULONGLONG Expected;
    ULONG EntryGeneration;
    ULONG Slot;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS || RawEvent == NULL ||
        FlatIrq == NULL) {
        return FALSE;
    }
    for (Slot = 0; Slot < NTASI_AIC_FORWARD_DEPTH; ++Slot) {
        NTASI_AIC_FORWARD_SLOT *Entry = &gNtasiForward[Cpu][Slot];
        ULONG SlotFlatIrq;
        ULONG SlotPriority;

        Control = NtasiForwardControlLoad(Entry);
        if (NtasiForwardControlState(Control) !=
            NTASI_AIC_FORWARD_SLOT_READY) {
            continue;
        }
        SlotFlatIrq = Entry->FlatIrq;
        SlotPriority = SlotFlatIrq < NTASI_AIC_MAX_FLAT_IRQS
                           ? Context->LinePriority[SlotFlatIrq]
                           : 0;
        if (SlotPriority == 0) {
            SlotPriority = 3u;
        }
        if (SlotPriority <= MinPriority &&
            (NtasiLineAllowedMask(Context, SlotFlatIrq) &
             (UINT32_C(1) << Cpu)) != 0) {
            continue;
        }
        EntryGeneration = NtasiForwardControlGeneration(Control);
        Expected = NtasiForwardControlValue(
            EntryGeneration, NTASI_AIC_FORWARD_SLOT_READY);
        if ((ULONGLONG)InterlockedCompareExchange64(
                &Entry->Control,
                (LONGLONG)NtasiForwardControlValue(
                    EntryGeneration, NTASI_AIC_FORWARD_SLOT_CLAIM),
                (LONGLONG)Expected) != Expected) {
            continue;
        }
        KeMemoryBarrier();
        *RawEvent = Entry->RawEvent;
        *FlatIrq = Entry->FlatIrq;
        if (Generation != NULL) {
            *Generation = EntryGeneration;
        }
        KeMemoryBarrier();
        InterlockedExchange64(
            &Entry->Control,
            (LONGLONG)NtasiForwardControlValue(
                EntryGeneration, NTASI_AIC_FORWARD_SLOT_FREE));
        InterlockedDecrement(&gNtasiForwardReady[Cpu]);
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN
NtasiForwardQueueHasAdmissibleWork(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                                   ULONG MinPriority)
{
    ULONG Slot;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS ||
        InterlockedCompareExchange(&gNtasiForwardReady[Cpu], 0, 0) <= 0) {
        return FALSE;
    }
    if (MinPriority == 0) {
        return TRUE;
    }
    for (Slot = 0; Slot < NTASI_AIC_FORWARD_DEPTH; ++Slot) {
        NTASI_AIC_FORWARD_SLOT *Entry = &gNtasiForward[Cpu][Slot];
        ULONGLONG Control = NtasiForwardControlLoad(Entry);
        ULONG SlotFlatIrq;
        ULONG SlotPriority;

        if (NtasiForwardControlState(Control) !=
            NTASI_AIC_FORWARD_SLOT_READY) {
            continue;
        }
        SlotFlatIrq = Entry->FlatIrq;
        SlotPriority = SlotFlatIrq < NTASI_AIC_MAX_FLAT_IRQS
                           ? Context->LinePriority[SlotFlatIrq]
                           : 0;
        if (SlotPriority == 0) {
            SlotPriority = 3u;
        }
        if (SlotPriority > MinPriority ||
            (NtasiLineAllowedMask(Context, SlotFlatIrq) &
             (UINT32_C(1) << Cpu)) == 0) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN
NtasiHasAdmissiblePendingIpi(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                             ULONG MinPriority)
{
    ULONG Pending;
    ULONG Index;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS) {
        return FALSE;
    }
    Pending = (ULONG)InterlockedCompareExchange(&Context->PendingIpiMask[Cpu],
                                                0, 0);
    if (Pending == 0) {
        return FALSE;
    }
    for (Index = 0; Index < NTASI_AIC_IPI_LINE_COUNT; ++Index) {
        if ((Pending & (UINT32_C(1) << Index)) != 0 &&
            NtasiIpiClassPriority(Index) > MinPriority) {
            return TRUE;
        }
    }
    return FALSE;
}

/*
 * A synthetic Fast-IPI EVENT is one wake opportunity for every kind of
 * software-owned work below.  Accept may spend that opportunity dispatching
 * a forwarded hardware line instead of a Windows IPI class.  Once the
 * transport token is committed, no level remains in m1n1 to wake this CPU:
 * explicitly create a new edge for any work that is still published and
 * strictly above this CPU's active running priority.
 *
 * Gating on MinPriority avoids a self-IPI livelock when lower- or
 * equal-priority work is intentionally held until the active ISR reaches EOI;
 * AppleAicEndOfInterrupt invokes NtasiOnRunningPriorityDrop() once the active
 * priority falls.
 */
static VOID
NtasiRearmPendingWork(PNTASI_AIC_CONTEXT Context, ULONG Cpu)
{
    ULONG RunningPriority;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS) {
        return;
    }
    KeMemoryBarrier();
    RunningPriority = NtasiEffectiveCpuPriority(Context, Cpu);
    if (NtasiHasAdmissiblePendingIpi(Context, Cpu, RunningPriority) ||
        (InterlockedCompareExchange(&Context->PendingLocalRequestMask[Cpu], 0,
                                    0) != 0 &&
         NtasiLocalRequestPriority(Context) > RunningPriority) ||
        NtasiForwardQueueHasAdmissibleWork(Context, Cpu, RunningPriority)) {
        (VOID)NtasiRingFastIpi(Context, Cpu);
    }
}

static VOID NtasiResetForwardingState(VOID)
{
    RtlZeroMemory(gNtasiForward, sizeof(gNtasiForward));
    RtlZeroMemory((PVOID)gNtasiForwardReady, sizeof(gNtasiForwardReady));
}

static BOOLEAN
NtasiTimerBridgeIsDeliverable(PNTASI_AIC_CONTEXT Context, ULONG Cpu)
{
    ULONG Priority;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS ||
        !NtasiLineIsEnabled(Context, NTASI_GIC_GTDT_VIRTUAL_LINE)) {
        return FALSE;
    }
    Priority = Context->LinePriority[NTASI_GIC_GTDT_VIRTUAL_LINE];
    /* Preserve the existing fail-open rule until Windows publishes a usable
     * priority for the cached GTDT line. */
    return Priority == 0 ||
           Priority > NtasiEffectiveCpuPriority(Context, Cpu);
}

static ULONGLONG NtasiTimerReflectCall(ULONGLONG Command)
{
    register ULONGLONG X0 __asm("x0") = NTASI_TIMER_REFLECT_CALL_MAGIC;
    register ULONGLONG X1 __asm("x1") = Command;

    /* Leaf SMC: x18/KPCR is neither an operand nor a clobber. */
    __asm__ __volatile__("smc #0"
                         : "+r"(X0), "+r"(X1)
                         :
                         : "memory");
    return X0;
}

static VOID
NtasiTryRepostTimerBridge(PNTASI_AIC_CONTEXT Context, ULONG Cpu)
{
    ULONGLONG Result;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS ||
        InterlockedCompareExchange(
            &gNtasiTimerBridgeDeferred[Cpu], 0, 0) == 0 ||
        !NtasiTimerBridgeIsDeliverable(Context, Cpu)) {
        return;
    }

    KeMemoryBarrier();
    Result = NtasiTimerReflectCall(NTASI_TIMER_REFLECT_CALL_REPOST_V);
    if (Result == NTASI_TIMER_REFLECT_REPOST_STALE ||
        Result == NTASI_TIMER_REFLECT_REPOSTED ||
        Result == NTASI_TIMER_REFLECT_REPOST_ALREADY_UNREAD) {
        /* STALE means a timer write already completed the generation;
         * ALREADY_UNREAD means a racing owner performed this same repost. */
        InterlockedExchange(&gNtasiTimerBridgeDeferred[Cpu], 0);
    }
}

static VOID
NtasiOnRunningPriorityDrop(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                           ULONG OldPriority)
{
    ULONG NewPriority;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS) {
        return;
    }
    KeMemoryBarrier();
    NewPriority = NtasiEffectiveCpuPriority(Context, Cpu);
    NtasiRearmPendingWork(Context, Cpu);
    if (NewPriority >= OldPriority) {
        return;
    }
    if (InterlockedCompareExchange(&gNtasiTimerBridgeDeferred[Cpu], 0, 0) !=
        0) {
        NtasiTryRepostTimerBridge(Context, Cpu);
    }
    if (InterlockedCompareExchange(&gNtasiPriorityMaskedCount, 0, 0) > 0) {
        ULONG Count = (ULONG)gNtasiConnectedLineCount;
        ULONG Index;

        if (Count > NTASI_AIC_MAX_FLAT_IRQS) {
            Count = NTASI_AIC_MAX_FLAT_IRQS;
        }
        for (Index = 0; Index < Count; ++Index) {
            LONG Encoded = gNtasiConnectedLines[Index];
            ULONG FlatIrq;
            ULONG LinePriority;

            if (Encoded <= 0) {
                continue;
            }
            FlatIrq = (ULONG)Encoded - 1;
            if (!NtasiAtomicLineBitIsSet(gNtasiPriorityMasked, FlatIrq) ||
                !NtasiHardwareLineIsEnabled(Context, FlatIrq) ||
                (NtasiLineAllowedMask(Context, FlatIrq) &
                 (UINT32_C(1) << Cpu)) == 0) {
                continue;
            }
            LinePriority = Context->LinePriority[FlatIrq];
            if (LinePriority > NewPriority && LinePriority <= OldPriority) {
                (VOID)NtasiProgramLineAdmission(Context, FlatIrq, FALSE,
                                                FALSE);
            }
        }
    }
}

/*
 * ===================================================================
 * Native FIQ-HAL: own the raw Apple FIQ (timer + Fast-IPI + PMU) at EL1.
 * ===================================================================
 *
 * m1n1 has patched KiFIQException to dispatch, on every FIQ, through a callback
 * pointer it stores in a slot it owns.  We install NtasiFiqCallback into that
 * slot (via the INSTALL SMC) and then, per CPU, ask m1n1 to clear HCR.FMO (the
 * READY SMC).  From then on the Apple FIQ enters EL1 natively and lands in
 * NtasiFiqCallback, which asks m1n1 to service it (the SERVICE SMC): m1n1
 * suppresses the level source, posts the synthetic AIC timer/IPI EVENT and
 * raises the HCR.VI doorbell exactly as the old EL2 FIQ reflection did.  The
 * clock and IPI therefore reach Windows through the identical, proven
 * AcceptAndGetSource path; only the FIQ *entry* moved from an EL2 trap to a
 * native EL1 handler.
 */
static volatile LONG gNtasiFiqCallbackState;                 /* 0 none,1 installing,2 done */
static volatile LONG gNtasiFiqArmed[NTASI_AIC_MAX_CPUS];
static volatile LONGLONG gNtasiFiqFirstBridgeTsc[NTASI_AIC_MAX_CPUS];
static volatile LONG gNtasiFiqArmResult[NTASI_AIC_MAX_CPUS];
static volatile LONGLONG gNtasiFiqServiced;                  /* total callback invocations */

/*
 * PSTATE.F ownership -- the missing half of the zero-trap FIQ path.
 *
 * Boot F5 proved (and the SPSR_EL2 probe in m1n1's reflected FIQ path now
 * measures directly) that Windows runs at EL1 with PSTATE.F set (FIQ masked) in
 * 100% of steady-state samples on every CPU, even when PSTATE.I is clear.  With
 * HCR.FMO cleared on a passthrough CPU the raw Apple timer FIQ reaches EL1 but,
 * with F masked, is never taken: the callback never runs and that CPU's clock
 * freezes.
 *
 * Windows' GIC-derived HAL gates IRQL through the controller-priority callback
 * (our AppleAicSetPriority -> per-source AIC masks / ICC_PMR on GIC), NOT
 * through PSTATE.F -- F is simply never used, so it is left permanently masked.
 * Nothing in the stock HAL owns F.  So the AIC HAL extension takes ownership of
 * it here: on an armed CPU, every IRQL transition unconditionally unmasks F
 * (see NtasiFiqOwnPstateF for why masking by IRQL was wrong).  The Apple timer
 * FIQ is level-triggered, so once it is asserted
 * the first DAIFClr edge takes it immediately -- before any subsequent Windows
 * instruction (including an exception-return that would restore F=1) can run.
 * Delivery downstream is unchanged: the SERVICE SMC still posts the synthetic
 * AIC EVENT + HCR.VI doorbell, so Windows' clock ISR / IPI dispatch run exactly
 * as under reflection.
 *
 * Gated strictly on gNtasiFiqArmed[Cpu]: a reflection CPU (FMO=1) never has its
 * guest F touched, so the experiment is isolated to the armed CPU.
 */
static FORCEINLINE VOID NtasiFiqUnmaskPstateF(VOID)
{
    __asm__ __volatile__("msr DAIFClr, #1" ::: "memory");
}

/*
 * The IRQL-management owner of PSTATE.F.  Called from AppleAicSetPriority on
 * every transition (and once at arm time).  No-op unless this CPU is armed for
 * FIQ passthrough.
 */
static VOID
NtasiFiqOwnPstateF(PNTASI_AIC_CONTEXT Context, ULONG Cpu, ULONG NewPriority)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(NewPriority);

    if (Cpu >= NTASI_AIC_MAX_CPUS ||
        InterlockedCompareExchange(&gNtasiFiqArmed[Cpu], 0, 0) == 0) {
        return;
    }
    /*
     * ALWAYS unmask on an armed CPU; never mask by IRQL.  The earlier
     * IRQL-conditional policy (mask F whenever the reflected timer line was
     * inadmissible) made every raised-IRQL spin a window in which this CPU was
     * deaf to the raw Apple FIQ -- and on a passthrough CPU that FIQ is the
     * ONLY transport for both the timer and the Fast-IPI.  A CPU parked at
     * IPI/SYNCH level with no EL2 traps then never sees a cross-CPU IPI, which
     * deadlocked all-10 rendezvous (initiator waiting, one target deaf), and
     * the mask/unmask edges raced the level FIQ into IRQL-bookkeeping
     * inconsistencies (bugcheck 0xC8 observed).
     *
     * Unconditional unmask restores the reflection-era delivery contract: the
     * FIQ is taken at any IRQL, the SERVICE SMC merely posts the synthetic AIC
     * EVENT + HCR.VI doorbell (always safe -- see NtasiFiqCallback), and
     * admissibility is enforced where it always was: in the accept path, with
     * the m1n1 REPOST handshake deferring inadmissible ticks until IRQL drops.
     * The FIQ handler itself still runs with F architecturally masked by
     * exception entry, and m1n1's exit backstop no longer unmasks I-masked
     * (fully-masked exception) contexts, so there is no re-entry storm.
     */
    NtasiFiqUnmaskPstateF();
}

/*
 * The raw-FIQ callback.  Runs in KiFIQException's raw-FIQ context at EL1 (FIQ
 * masked), invoked by the m1n1 patch via `blr`; the patch saved/restored LR
 * around the call, so this is an ordinary AAPCS leaf.  It must fully service the
 * Apple FIQ.  It does so by a single SERVICE SMC to m1n1 (the one agent that can
 * touch the EL2-only VM-timer/PMU/HCR state), then returns.  Deliberately tiny
 * and lock-free: no paged code, no dispatcher calls, safe at any IRQL.
 */
static VOID NtasiFiqCallback(VOID)
{
    register ULONGLONG X0 __asm("x0") = NTASI_FIQ_HAL_SERVICE_MAGIC;

    __asm__ __volatile__("smc #0" : "+r"(X0) : : "x1", "memory", "cc");
    InterlockedIncrement64(&gNtasiFiqServiced);
}

static ULONGLONG NtasiFiqInstallCallbackCall(PVOID CallbackVa)
{
    register ULONGLONG X0 __asm("x0") = NTASI_FIQ_HAL_INSTALL_MAGIC;
    register ULONGLONG X1 __asm("x1") = (ULONGLONG)(ULONG_PTR)CallbackVa;

    __asm__ __volatile__("smc #0" : "+r"(X0), "+r"(X1) : : "memory");
    return X0;
}

static ULONGLONG NtasiFiqArmCall(VOID)
{
    register ULONGLONG X0 __asm("x0") = NTASI_FIQ_HAL_READY_MAGIC;

    __asm__ __volatile__("smc #0" : "+r"(X0) : : "memory");
    return X0;
}

/*
 * Called from AppleAicAcceptAndGetSource each time this CPU's virtual timer is
 * successfully bridged to Windows.  After a warmup of proven ticks it installs
 * the callback (once, globally) and arms this CPU for native FIQ.  Idempotent:
 * the arm SMC may be re-issued harmlessly, and post-arm the same bridge path is
 * still driven by the SERVICE-posted synthetic event.
 */
static VOID NtasiMaybeArmFiqPassthrough(ULONG Cpu)
{
    LONG state;
    ULONGLONG result;
    ULONGLONG now;
    ULONGLONG freq;
    LONGLONG first;

    if (!NTASI_FIQ_PASSTHROUGH_ENABLE)
        return;
    if (!NTASI_FIQ_ARM_ALL &&
        ((NTASI_FIQ_ARM_MASK != 0u)
             ? (((1u << Cpu) & NTASI_FIQ_ARM_MASK) == 0u)
             : (Cpu != NTASI_FIQ_ARM_CPU)))
        return;
    if (InterlockedCompareExchange(&gNtasiFiqArmed[Cpu], 0, 0) != 0)
        return;

    /* Time-based warmup: arm only after this CPU has been bridging its clock for
     * NTASI_FIQ_ARM_DELAY_SECONDS -- i.e. the system is in stable userland, not
     * mid AP-bring-up.  CNTVCT/CNTFRQ make this independent of the clock rate. */
    now = _ReadStatusReg(ARM64_CNTVCT_EL0);
    freq = _ReadStatusReg(ARM64_CNTFRQ_EL0);
    first = InterlockedCompareExchange64(&gNtasiFiqFirstBridgeTsc[Cpu],
                                         (LONGLONG)now, 0);
    if (first == 0)
        first = (LONGLONG)now;
    if (freq == 0 ||
        (now - (ULONGLONG)first) < freq * (ULONGLONG)NTASI_FIQ_ARM_DELAY_SECONDS)
        return;

    /* Install the callback exactly once; only the winner performs the SMC. */
    state = InterlockedCompareExchange(&gNtasiFiqCallbackState, 1, 0);
    if (state == 0) {
        result = NtasiFiqInstallCallbackCall((PVOID)(ULONG_PTR)&NtasiFiqCallback);
        InterlockedExchange(&gNtasiFiqCallbackState, (result == 0) ? 2 : 3);
        if (result != 0)
            return; /* patch not applied; latch off and stay on reflection */
    } else if (state != 2) {
        return; /* another CPU is mid-install or callback unsupported */
    }

    result = NtasiFiqArmCall();
    gNtasiFiqArmResult[Cpu] = (LONG)result;
    if (result == 0) {
        InterlockedExchange(&gNtasiFiqArmed[Cpu], 1);
        /*
         * Do NOT unmask F here: NtasiMaybeArmFiqPassthrough runs inside
         * AppleAicAcceptAndGetSource (an interrupt handler at elevated IRQL).
         * Clearing F here fires the pending raw timer FIQ *nested* inside that
         * ISR, which perturbs CPU 0's IRQL/interrupt-nesting state and leaves it
         * spinning at I-masked waiting for a clock tick it can no longer receive.
         * Let the first F-clear come from the next SetPriority IRQL edge (clean,
         * low-IRQL) and the m1n1 exit-time backstop instead.
         */
    }
}

/*
 * Fast-IPI transport ownership is separate from the Windows active EVENT set.
 * m1n1 puts a seven-bit generation (and the carrier-origin bit) in the AIC2
 * EVENT die field. The transport owns that generation only until the HAL has
 * accepted it and published the matching Windows active token. Commit at that
 * boundary, before dispatch. This matches Apple's physical Fast-IPI contract
 * and allows a later, higher-priority Windows IPI to interrupt a lower class
 * whose controller EOI has not run yet. The exact raw EVENT remains in
 * Context->Active until Windows EOIs it, independently of m1n1's wake edge.
 */
#define NTASI_AIC_IPI_TRANSPORT_NONE      0
#define NTASI_AIC_IPI_TRANSPORT_INFLIGHT  1
#define NTASI_AIC_IPI_TRANSPORT_COMMITTING 3
#define NTASI_AIC_IPI_TRANSPORT_STATE_MASK UINT64_C(0x3)

/* One atomic word publishes the exact raw token and its ownership state. */
static volatile LONGLONG gNtasiIpiTransportControl[NTASI_AIC_MAX_CPUS];

static ULONGLONG NtasiIpiTransportControlValue(ULONG RawEvent, ULONG State)
{
    return ((ULONGLONG)RawEvent << 32) | (ULONGLONG)State;
}

static ULONGLONG NtasiIpiTransportControlLoad(ULONG Cpu)
{
    return (ULONGLONG)InterlockedCompareExchange64(
        &gNtasiIpiTransportControl[Cpu], 0, 0);
}

static ULONG NtasiIpiTransportControlState(ULONGLONG Control)
{
    return (ULONG)(Control & NTASI_AIC_IPI_TRANSPORT_STATE_MASK);
}

static ULONG NtasiIpiTransportControlRaw(ULONGLONG Control)
{
    return (ULONG)(Control >> 32);
}

static VOID NtasiResetIpiTransportState(VOID)
{
    RtlZeroMemory((PVOID)gNtasiIpiTransportControl,
                  sizeof(gNtasiIpiTransportControl));
}

static BOOLEAN
NtasiHasActiveFastIpiToken(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                           LONG Depth, ULONG RawEvent)
{
    LONG Index;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS || Depth <= 0 ||
        Depth > (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH ||
        ((RawEvent >> 16) & UINT32_C(0xff)) !=
            NTASI_AIC_EVENT_TYPE_IPI) {
        return FALSE;
    }
    for (Index = 0; Index < Depth; ++Index) {
        struct ntasi_aic_native_active_event *Active =
            &Context->Active[Cpu][Index];

        if (Active->valid && Active->raw_event == RawEvent &&
            ((Active->raw_event >> 16) & UINT32_C(0xff)) ==
                NTASI_AIC_EVENT_TYPE_IPI) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN NtasiBeginFastIpiTransport(ULONG Cpu, ULONG RawEvent)
{
    ULONGLONG Control;
    ULONGLONG Expected;
    ULONG State;

    if (Cpu >= NTASI_AIC_MAX_CPUS ||
        ((RawEvent >> 16) & UINT32_C(0xff)) !=
            NTASI_AIC_EVENT_TYPE_IPI) {
        return FALSE;
    }
    Control = NtasiIpiTransportControlLoad(Cpu);
    State = NtasiIpiTransportControlState(Control);
    if (State == NTASI_AIC_IPI_TRANSPORT_NONE) {
        Expected = 0;
        if ((ULONGLONG)InterlockedCompareExchange64(
                &gNtasiIpiTransportControl[Cpu],
                (LONGLONG)NtasiIpiTransportControlValue(
                    RawEvent, NTASI_AIC_IPI_TRANSPORT_INFLIGHT),
                (LONGLONG)Expected) == Expected) {
            return TRUE;
        }
        Control = NtasiIpiTransportControlLoad(Cpu);
        State = NtasiIpiTransportControlState(Control);
    }
    if (State != NTASI_AIC_IPI_TRANSPORT_INFLIGHT &&
        State != NTASI_AIC_IPI_TRANSPORT_COMMITTING) {
        return FALSE;
    }
    return NtasiIpiTransportControlRaw(Control) == RawEvent;
}

static BOOLEAN NtasiCommitFastIpiTransport(ULONG Cpu, ULONG RawEvent)
{
    ULONGLONG Control;
    ULONGLONG Expected;
    ULONG State;

    if (Cpu >= NTASI_AIC_MAX_CPUS ||
        ((RawEvent >> 16) & UINT32_C(0xff)) !=
            NTASI_AIC_EVENT_TYPE_IPI) {
        return FALSE;
    }
    Control = NtasiIpiTransportControlLoad(Cpu);
    State = NtasiIpiTransportControlState(Control);
    if (NtasiIpiTransportControlRaw(Control) != RawEvent) {
        return FALSE;
    }
    if (State == NTASI_AIC_IPI_TRANSPORT_COMMITTING) {
        /* Another owner is already performing the one physical acknowledge. */
        return TRUE;
    }
    if (State != NTASI_AIC_IPI_TRANSPORT_INFLIGHT) {
        return FALSE;
    }
    Expected = Control;
    if ((ULONGLONG)InterlockedCompareExchange64(
            &gNtasiIpiTransportControl[Cpu],
            (LONGLONG)NtasiIpiTransportControlValue(
                RawEvent, NTASI_AIC_IPI_TRANSPORT_COMMITTING),
            (LONGLONG)Expected) != Expected) {
        return NtasiCommitFastIpiTransport(Cpu, RawEvent);
    }
    if (!NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 1, 1),
                        NTASI_AIC_IPI_PENDING);
        _InstructionSynchronizationBarrier();
    }
    Expected = NtasiIpiTransportControlValue(
        RawEvent, NTASI_AIC_IPI_TRANSPORT_COMMITTING);
    return (ULONGLONG)InterlockedCompareExchange64(
               &gNtasiIpiTransportControl[Cpu],
               0,
               (LONGLONG)Expected) == Expected;
}

/*
 * MSI-path observability.
 *
 * Every other question about this platform's MSI story can be answered from
 * outside the guest -- the registered line record, the endpoint's capability
 * words, the APCIE decoder and the AIC mask bank are all readable over the
 * hypervisor.  Two things are not: whether Windows ever called SetLineState on
 * a line inside the V2m bank, and whether an EVENT ever decoded to one.  Those
 * are the difference between "Windows never allocated a message interrupt" and
 * "it allocated one that never arrives", so record them where they happen.
 *
 * These are plain counters in .data, readable without symbols through the
 * module's .map exactly like gNtasiProgress/gNtasiTrace.  gNtasiMsiEnabledMask
 * has bit i set for AIC line NTASI_AIC2_T6020_MSI_FIRST + i, so a single word
 * shows which of the 32 vectors Windows has connected.
 */
static volatile ULONG gNtasiMsiBankActive;
static volatile ULONG gNtasiMsiBankFirst = NTASI_AIC2_T6020_MSI_FIRST;
static volatile ULONG gNtasiMsiBankLast = NTASI_AIC2_T6020_MSI_LAST;
static volatile ULONG gNtasiMsiSetLineStateCount;
static volatile ULONG gNtasiMsiSetLineStateLastLine;
static volatile ULONG gNtasiMsiSetLineStateLastEnabled;
static volatile ULONG gNtasiMsiSetLineStateLastTargetMask;
static volatile LONG gNtasiMsiEnabledMask;
static volatile LONG gNtasiMsiEventCount;
static volatile ULONG gNtasiMsiEventLastLine;
static volatile LONG gNtasiMsiEventCpuMask;

/*
 * Silent transaction diagnostics for the native AIC callback pair.  The
 * accept/EOI path is an interrupt hot path, so these are scalar counters and
 * last-value slots only: no UART, debugger break, or other blocking action.
 * Keep them outside NTASI_AIC_CONTEXT so established live-debug offsets stay
 * unchanged.
 */
static volatile LONG gNtasiAicAcceptCount;
static volatile LONG gNtasiAicAcceptHardwareCount;
static volatile LONG gNtasiAicAcceptTimerCount;
static volatile LONG gNtasiAicAcceptIpiCount;
static volatile LONG gNtasiAicAcceptSpuriousCount;
static volatile LONG gNtasiAicAcceptFatalCount;
static volatile LONG gNtasiAicBridgeCount;
static volatile LONG gNtasiAicTimerEoiCount;
static volatile LONG gNtasiAicHardwareEoiCount;
static volatile LONG gNtasiAicIpiEoiCount;
static volatile LONG gNtasiAicIpiReplayCount;
static volatile LONG gNtasiAicEoiCount;
static volatile LONG gNtasiAicEoiSuccessCount;
static volatile LONG gNtasiAicEoiNoDepthCount;
static volatile LONG gNtasiAicEoiMismatchCount;
static volatile LONG gNtasiAicEoiOutOfOrderCount;
static volatile LONG gNtasiAicEoiCompleteErrorCount;
static volatile ULONG gNtasiAicAcceptLastCpu;
static volatile ULONG gNtasiAicAcceptLastDepth;
static volatile ULONG gNtasiAicAcceptLastRaw;
static volatile ULONG gNtasiAicAcceptLastLine;
static volatile ULONG gNtasiAicAcceptLastResult;
static volatile ULONG gNtasiAicEoiLastCpu;
static volatile ULONG gNtasiAicEoiLastDepth;
static volatile ULONG gNtasiAicEoiLastRaw;
static volatile ULONG gNtasiAicEoiLastExpectedRaw;
static volatile ULONG gNtasiAicEoiLastMatchIndex;

#ifndef NTASI_AIC_DIAGNOSTICS
#define NTASI_AIC_DIAGNOSTICS 0
#endif

#if NTASI_AIC_DIAGNOSTICS
#define NTASI_AIC_DIAG_INC(Value) InterlockedIncrement(&(Value))
#define NTASI_AIC_DIAG_SET(Target, Value) ((Target) = (Value))
#else
#define NTASI_AIC_DIAG_INC(Value) ((VOID)0)
#define NTASI_AIC_DIAG_SET(Target, Value) ((VOID)0)
#endif

/*
 * True only on the profile that actually owns a V2m bank.  Recording the range
 * unconditionally would misreport ordinary high lines on J316s/QEMU, where
 * [1672,1704) is nothing special.
 */
static BOOLEAN NtasiMsiBankLine(ULONG FlatIrq)
{
    return gNtasiMsiBankActive != 0 &&
           FlatIrq >= gNtasiMsiBankFirst &&
           FlatIrq < gNtasiMsiBankLast;
}

/*
 * Line-state admission, and the 0xA0 INTERNAL_POWER_ERROR it used to cause.
 *
 * ==========================================================================
 * WHAT HAPPENED
 * ==========================================================================
 * AppleAicSetLineState used to open with an unconditional gate:
 *
 *     if (!((TriggerMode == LevelSensitive && Polarity == InterruptActiveHigh) ||
 *           (TriggerMode == Latched       && Polarity == InterruptActiveHigh)))
 *         return STATUS_NOT_SUPPORTED;
 *
 * STATUS_NOT_SUPPORTED is 0xC00000BB, and on 2026-08-01 a
 * `pnputil /restart-device` produced, read from the target's own
 * KiBugCheckData:
 *
 *     INTERNAL_POWER_ERROR (0xA0)  Arg2 0x102  Arg4 0xffffffffc00000bb
 *
 * That is the interrupt-steering family.  Decoded byte-for-byte out of the
 * pinned 26200.8037 ntoskrnl.exe in this repo
 * (build/m2-pro-readiness/crash-0x109-20260727/ntoskrnl.exe, sha256
 * e149ebcd...48a74e, ImageBase 0xfffff8002f200000):
 *
 *   KiIntSteerSetDestination, RVA 0x294808:
 *     0x294824  ldr  w8, [x19, #0x80]     ; the steering mode
 *     0x29482c  tst  w8, #0xfffffffd      ; after sub #1: passes iff mode 1 or 3
 *     0x294830  b.ne 0x294870             ; -> hardcoded 0xC00000BB, no HAL call
 *     0x294848  ldr  x8, [.., #0x968]     ; HalPrivateDispatchTable + 0x2d8
 *     0x294858  blr  x15                  ; = HalpInterruptSetDestination
 *     0x29485c  tbnz w0, #31, 0x294874    ; negative NTSTATUS -> fatal
 *     0x294870  ldr  w0, =0xC00000BB      ; literal at RVA 0x2948b0
 *     0x294884  mov  x2, #0x102           ; Arg2
 *     0x294888  mov  x1, #0x4001          ; Arg1  (exactly 4 such sites image-wide)
 *     0x29488c  bl   KeBugCheckEx
 *
 *   HalpInterruptSetDestination itself is statically bound: the .data
 *   initialiser of HalPrivateDispatchTable at RVA 0xc00968 holds
 *   0xfffff8002f4089b0, i.e. RVA 0x2089b0.  Its own two early-out failures
 *   return the literal at RVA 0x208b28, which is 0xC000000D
 *   (STATUS_INVALID_PARAMETER) -- NOT 0xC00000BB.  Its success path takes the
 *   HAL interrupt lock and calls the worker at RVA 0x47e208, which rebuilds a
 *   0x38-byte record (== sizeof(INTERRUPT_LINE_STATE), asserted in our header)
 *   from the controller's cached per-line state array and dispatches it back
 *   through the registered controller's FunctionTable.SetLineState.
 *
 * So a destination change lands in THIS function, carrying a state the HAL
 * reconstructed rather than the one ACPI originally described, and the gate
 * above answered STATUS_NOT_SUPPORTED for anything that was not literally
 * (Level|Latched, ActiveHigh).  KiIntSteerSetDestination treats any negative
 * NTSTATUS from that call as unrecoverable.  A driver cannot decline.
 *
 * ==========================================================================
 * WHY THE OLD GATE PROTECTED NOTHING
 * ==========================================================================
 * Grep this file: TriggerMode and Polarity are read in exactly two places --
 * a QEMU trace bit, and the gate itself.  Neither is ever programmed into an
 * AIC register, because AICv2 has none to program.  Every AIC line is
 * level-sensitive and active-high by construction; Linux's irq-apple-aic.c
 * gives aic2_chip no .irq_set_type at all, and drivers/AppleAic/aic_native.[ch]
 * has no trigger or polarity concept anywhere.  Refusing a state we would have
 * programmed identically bought no safety and cost the machine.
 *
 * ==========================================================================
 * WHAT THIS ADMITS, AND WHAT IT STILL REFUSES
 * ==========================================================================
 * Strictly a superset of the old rule -- every state accepted before is
 * accepted now and programmed byte-identically, so an ordinary boot is
 * unchanged:
 *
 *   * A DISABLE (Flags & ENABLED clear) is always expressible.  It programs
 *     MASK_SET and nothing else; there is no polarity in a mask write, and
 *     refusing to turn a line off can only strand it.
 *   * InterruptPolarityUnknown (0) is admitted as ActiveHigh.  It is not a
 *     request for a polarity -- it is the absence of one, which is what the
 *     HAL's reconstructed state carries -- and ActiveHigh is the only polarity
 *     this controller has.
 *
 * Still refused, because they are genuinely inexpressible on AIC and lying
 * would send an interrupt nowhere:
 *
 *   * InterruptActiveLow and InterruptActiveBoth on an ENABLE.
 *   * EmulateActiveBoth, which asks for software both-edge emulation we do
 *     not implement.
 *
 * A refusal is still fatal in the steering path -- that is the kernel's rule,
 * not ours -- so every refusal is counted and its exact shape published below
 * so the next boot names the cause without a debugger.
 */
static volatile ULONG gNtasiLineStateAdmitCount;
static volatile ULONG gNtasiLineStateAdmitDisabled;
static volatile ULONG gNtasiLineStateAdmitUnknownPolarity;
static volatile ULONG gNtasiLineStateRejectCount;
static volatile ULONG gNtasiLineStateRejectLastLine;
static volatile ULONG gNtasiLineStateRejectLastTrigger;
static volatile ULONG gNtasiLineStateRejectLastPolarity;
static volatile ULONG gNtasiLineStateRejectLastFlags;

static BOOLEAN
NtasiLineStateIsExpressible(INTERRUPT_LINE_STATE *State, BOOLEAN Enabled,
                            ULONG FlatIrq)
{
    BOOLEAN Expressible;

    if (State == NULL) {
        return FALSE;
    }
    if (!Enabled) {
        /* A mask write carries no trigger mode and no polarity. */
        gNtasiLineStateAdmitDisabled += 1;
        gNtasiLineStateAdmitCount += 1;
        return TRUE;
    }
    if (State->Polarity == InterruptPolarityUnknown &&
        State->EmulateActiveBoth == 0 &&
        (State->TriggerMode == LevelSensitive ||
         State->TriggerMode == Latched)) {
        gNtasiLineStateAdmitUnknownPolarity += 1;
    }
    Expressible = ntasi_aic_line_state_is_expressible(
                      (uint32_t)State->TriggerMode,
                      (uint32_t)State->Polarity,
                      State->EmulateActiveBoth != 0 ? 1 : 0,
                      1) != 0
                      ? TRUE
                      : FALSE;

    if (Expressible) {
        gNtasiLineStateAdmitCount += 1;
        return TRUE;
    }
    gNtasiLineStateRejectCount += 1;
    gNtasiLineStateRejectLastLine = FlatIrq;
    gNtasiLineStateRejectLastTrigger = (ULONG)State->TriggerMode;
    gNtasiLineStateRejectLastPolarity = (ULONG)State->Polarity;
    gNtasiLineStateRejectLastFlags =
        State->Flags | ((ULONG)State->EmulateActiveBoth << 16);
    NTASI_MARK(NTASI_STEP_LINE_STATE_REJECT);
    return FALSE;
}

/*
 * Record the processors Windows will accept this line on.  Called from both
 * SetLineState paths, because a CSRT-aliased device line whose published GSIV
 * lands inside the carrier GIC's range arrives through the carrier hook.
 */
static VOID
NtasiRecordLineTarget(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq,
                      INTERRUPT_LINE_STATE *State, BOOLEAN Enabled)
{
    uint32_t Allowed = 0;

    if (Context == NULL || State == NULL ||
        FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return;
    }
    NtasiTrackConnectedLine(FlatIrq);
    if (NtasiMsiBankLine(FlatIrq)) {
        ULONG MsiOffset = FlatIrq - gNtasiMsiBankFirst;

        gNtasiMsiSetLineStateCount += 1;
        gNtasiMsiSetLineStateLastLine = FlatIrq;
        gNtasiMsiSetLineStateLastEnabled = Enabled ? 1u : 0u;
        if (MsiOffset < 32u) {
            LONG Bit = (LONG)(UINT32_C(1) << MsiOffset);
            if (Enabled) {
                InterlockedOr(&gNtasiMsiEnabledMask, Bit);
            } else {
                InterlockedAnd(&gNtasiMsiEnabledMask, ~Bit);
            }
        }
    }
    if (!Enabled) {
        InterlockedExchange(&gNtasiLineTargetMask[FlatIrq], 0);
        return;
    }
    if (ntasi_aic_target_resolve_mask(
            (uint32_t)State->ProcessorTarget.Target,
            State->ProcessorTarget.u.LogicalCluster.ClusterId,
            State->ProcessorTarget.u.LogicalCluster.ClusterMask,
            Context->Mpidrs, (uint32_t)Context->ProcessorPresent,
            NtasiCurrentProcessor(Context), Context->ProcessorCount,
            &Allowed) != NTASI_AIC_TARGET_OK) {
        /*
         * An unresolvable target must not pin the line to a guess: record
         * "unrestricted" so the accept path keeps its historical behaviour.
         */
        Allowed = 0;
    }
    InterlockedExchange(&gNtasiLineTargetMask[FlatIrq], (LONG)Allowed);
    if (NtasiMsiBankLine(FlatIrq)) {
        gNtasiMsiSetLineStateLastTargetMask = Allowed;
    }
}

/*
 * AIC1 can route a source to one programmed CPU.  AIC2/AIC3 auto-route and
 * expose only one global mask bit per source, while Windows keeps a separate
 * IRQL threshold and ISR-affinity set for every processor.  The closest
 * expressible admission rule is therefore:
 *
 *   enabled && exists(cpu in allowed_set): line_priority > cpu_priority
 *
 * An unknown target mask remains fail-open as every present CPU, preserving
 * the pre-affinity behaviour without inventing CPU 0.  Accept uses this same
 * service mask: if hardware chooses a CPU that cannot currently run the ISR,
 * the acknowledged token is forwarded to one that can.
 */
static ULONG
NtasiLineAllowedMask(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    ULONG Allowed;
    ULONG Present;
    ULONG TargetCpu;

    if (Context == NULL || FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return 0;
    }
    Present = (ULONG)Context->ProcessorPresent;
    if (Context->Layout.has_explicit_target) {
        TargetCpu = Context->TargetCpu[FlatIrq];
        if (TargetCpu >= NTASI_AIC_MAX_CPUS ||
            (Present & (UINT32_C(1) << TargetCpu)) == 0) {
            return 0;
        }
        return UINT32_C(1) << TargetCpu;
    }
    Allowed = (ULONG)gNtasiLineTargetMask[FlatIrq];
    if (Allowed == 0) {
        Allowed = Present;
    }
    Allowed &= Present;
    /* A stale affinity set naming only an offline CPU must not strand an
     * asserted AIC2 source.  Treat it like the documented unknown-mask case. */
    return Allowed != 0 ? Allowed : Present;
}

static ULONG
NtasiLineServiceMask(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    ULONG Allowed;
    ULONG Priority;
    ULONG Service = 0;
    ULONG Cpu;

    if (Context == NULL || !NtasiHardwareLineIsEnabled(Context, FlatIrq)) {
        return 0;
    }
    Allowed = NtasiLineAllowedMask(Context, FlatIrq);
    Priority = Context->LinePriority[FlatIrq];
    for (Cpu = 0;
         Cpu < Context->ProcessorCount && Cpu < NTASI_AIC_MAX_CPUS;
         ++Cpu) {
        ULONG CpuBit = UINT32_C(1) << Cpu;

        if ((Allowed & CpuBit) != 0 &&
            Priority > NtasiEffectiveCpuPriority(Context, Cpu)) {
            Service |= CpuBit;
        }
    }
    return Service;
}

static NTSTATUS
NtasiWriteBank(PNTASI_AIC_CONTEXT Context, enum ntasi_aic_native_bank Bank,
               ULONG FlatIrq)
{
    uint64_t Address;
    uint32_t Bit;
    volatile ULONG *Register;

    if (ntasi_aic_native_bank_address(&Context->Layout, Bank, FlatIrq, &Address,
                                &Bit) != NTASI_AIC_NATIVE_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    Register = NtasiMmio32(Context, Address);
    if (Register == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    WRITE_REGISTER_ULONG(Register, Bit);
    return STATUS_SUCCESS;
}

/*
 * Converge one source's global mask without confusing the AIC's automatic
 * in-service mask with software priority admission.
 *
 * ForceWrite is used at exact ownership boundaries (SetLineState, replay and
 * EOI).  SetPriority passes FALSE: it writes only when the line enters or
 * leaves the software priority-masked state.  Consequently an IRQL transition
 * cannot reopen an EVENT that hardware auto-masked while its ISR is active.
 * HardwareMasked suppresses a redundant MASK_SET after EVENT/EOI when the
 * current admission result is still blocked; the normal hardware path then
 * performs only the eventual MASK_CLEAR, matching AIC's native lifecycle.
 * The bounded re-sample closes races among per-CPU priority changes without a
 * spin lock or an MMIO read in the hot path.
 */
static NTSTATUS
NtasiProgramLineAdmission(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq,
                          BOOLEAN ForceWrite, BOOLEAN HardwareMasked)
{
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG Attempt;

    if (Context == NULL || !NtasiLineIsValid(Context, FlatIrq)) {
        return STATUS_INVALID_PARAMETER;
    }
    for (Attempt = 0; Attempt < 4; ++Attempt) {
        BOOLEAN Enabled = NtasiHardwareLineIsEnabled(Context, FlatIrq);
        BOOLEAN Active = NtasiAtomicLineBitIsSet(
            gNtasiHardwareLineActive, FlatIrq);
        BOOLEAN PriorityBlocked =
            Enabled && NtasiLineServiceMask(Context, FlatIrq) == 0;
        BOOLEAN ShouldSignal = Enabled && !Active && !PriorityBlocked;
        BOOLEAN WasPriorityBlocked = NtasiAtomicLineBitIsSet(
            gNtasiPriorityMasked, FlatIrq);
        BOOLEAN PriorityStateChanged = FALSE;
        BOOLEAN Write;

        if (WasPriorityBlocked != PriorityBlocked) {
            WasPriorityBlocked = NtasiAtomicLineBitSet(
                gNtasiPriorityMasked, FlatIrq, PriorityBlocked);
            PriorityStateChanged =
                WasPriorityBlocked != PriorityBlocked;
            if (PriorityStateChanged) {
                if (PriorityBlocked) {
                    InterlockedIncrement(&gNtasiPriorityMaskedCount);
                } else {
                    InterlockedDecrement(&gNtasiPriorityMaskedCount);
                }
            }
        }
        Write = ForceWrite || PriorityStateChanged;

        /* Hardware already owns the mask while Active is set. */
        if (Active && !ForceWrite) {
            Write = FALSE;
        }
        /* EVENT acknowledgement already performed MASK_SET in hardware. */
        if (HardwareMasked && !ShouldSignal) {
            Write = FALSE;
        }
        if (Write) {
            Status = NtasiWriteBank(
                Context,
                ShouldSignal ? NTASI_AIC_NATIVE_MASK_CLEAR
                             : NTASI_AIC_NATIVE_MASK_SET,
                FlatIrq);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            HardwareMasked = !ShouldSignal;
        }
        KeMemoryBarrier();
        if (Enabled == NtasiHardwareLineIsEnabled(Context, FlatIrq) &&
            Active == NtasiAtomicLineBitIsSet(
                          gNtasiHardwareLineActive, FlatIrq) &&
            PriorityBlocked ==
                (NtasiHardwareLineIsEnabled(Context, FlatIrq) &&
                 NtasiLineServiceMask(Context, FlatIrq) == 0) &&
            PriorityBlocked == NtasiAtomicLineBitIsSet(
                                   gNtasiPriorityMasked, FlatIrq)) {
            return Status;
        }
        /* A changed snapshot needs one exact repair, even for SetPriority. */
        ForceWrite = TRUE;
    }
    return Status;
}

/*
 * Move an already-acknowledged, globally active hardware token to one of the
 * CPUs that can service it at this instant.  The caller retains ownership on
 * FALSE.  Trying every candidate avoids turning one contended per-CPU queue
 * into an illegal local dispatch; a failed wake is either reclaimed exactly
 * or observed as already consumed by the target generation.
 */
static BOOLEAN
NtasiTryForwardOwnedHardwareLine(PNTASI_AIC_CONTEXT Context,
                                 ULONG CurrentCpu, ULONG RawEvent,
                                 ULONG FlatIrq, ULONG ServiceMask)
{
    ULONG Candidates;

    if (Context == NULL || CurrentCpu >= NTASI_AIC_MAX_CPUS ||
        RawEvent == 0) {
        return FALSE;
    }
    Candidates = ServiceMask & ~(UINT32_C(1) << CurrentCpu);
    while (Candidates != 0) {
        ULONG ForwardCpu;
        ULONG ForwardSlot = 0;
        ULONG ForwardGeneration = 0;

        if (!_BitScanForward(&ForwardCpu, Candidates)) {
            break;
        }
        Candidates &= ~(UINT32_C(1) << ForwardCpu);
        if (NtasiPushForwardedLine(
                ForwardCpu, RawEvent, FlatIrq, &ForwardSlot,
                &ForwardGeneration)) {
            if (NT_SUCCESS(NtasiRingFastIpi(Context, ForwardCpu)) ||
                !NtasiReclaimForwardedLine(
                    ForwardCpu, ForwardSlot, RawEvent,
                    ForwardGeneration)) {
                InterlockedIncrement(&gNtasiForwardSent);
                return TRUE;
            }
        }
    }
    return FALSE;
}

/*
 * Defer an already-acknowledged hardware token onto an allowed processor whose
 * current IRQL/running-priority momentarily blocks this line. Keeping the
 * token in gNtasiForward[ForwardCpu] (with gNtasiHardwareLineActive still set
 * and AIC auto-masked) avoids dropping hardware interrupts when every target
 * CPU is briefly inside CLOCK/IPI/DIRQL; the target CPU's next priority drop
 * in AppleAicEndOfInterrupt or AppleAicSetPriority rings Fast-IPI via
 * NtasiRearmPendingWork.
 */
static BOOLEAN
NtasiTryDeferOwnedHardwareLine(PNTASI_AIC_CONTEXT Context,
                               ULONG CurrentCpu, ULONG RawEvent,
                               ULONG FlatIrq)
{
    ULONG Candidates;

    if (Context == NULL || CurrentCpu >= NTASI_AIC_MAX_CPUS ||
        RawEvent == 0 || !NtasiHardwareLineIsEnabled(Context, FlatIrq)) {
        return FALSE;
    }
    Candidates = NtasiLineAllowedMask(Context, FlatIrq);
    while (Candidates != 0) {
        ULONG ForwardCpu;
        ULONG ForwardSlot = 0;
        ULONG ForwardGeneration = 0;

        if (!_BitScanForward(&ForwardCpu, Candidates)) {
            break;
        }
        Candidates &= ~(UINT32_C(1) << ForwardCpu);
        if (!NtasiPushForwardedLine(
                ForwardCpu, RawEvent, FlatIrq, &ForwardSlot,
                &ForwardGeneration)) {
            continue;
        }
        KeMemoryBarrier();
        if ((NtasiLineServiceMask(Context, FlatIrq) &
             (UINT32_C(1) << ForwardCpu)) != 0) {
            if (!NT_SUCCESS(NtasiRingFastIpi(Context, ForwardCpu)) &&
                NtasiReclaimForwardedLine(
                    ForwardCpu, ForwardSlot, RawEvent,
                    ForwardGeneration)) {
                continue;
            }
        }
        InterlockedIncrement(&gNtasiForwardSent);
        return TRUE;
    }
    return FALSE;
}

static ULONG NtasiCurrentProcessor(PNTASI_AIC_CONTEXT Context)
{
    ULONGLONG Mpidr;
    ULONG Index;

    /*
     * Interrupt delivery can precede HalpInterruptInitializeLocalUnit on the
     * boot processor.  The inbox BCM implementation tolerates that ordering;
     * requiring ProcessorPresent here instead returned InterruptBeginFatalError
     * from our first timer interrupt and produced HAL_INITIALIZATION_FAILED
     * (0x5c, 0x203, InterruptControllerBcm, ControllerRecord).
     *
     * KeGetCurrentProcessorIndex is a WDK ARM64 inline that reads the current
     * processor number from x18/KPCR+0x9a4, so it adds no kernel import and is
     * valid before the controller's local-unit callback has run.  Once that
     * callback has populated the MPIDR slot, retain the consistency check.
     */
    Index = KeGetCurrentProcessorIndex();
    if (Index >= NTASI_AIC_MAX_CPUS ||
        Index >= Context->Firmware.main_cpu_count) {
        return MAXULONG;
    }
    Mpidr = _ReadStatusReg(ARM64_SYSREG(3, 0, 0, 0, 5));
    if (NtasiProcessorIsPresent(Context, Index) &&
        (Context->Mpidrs[Index] & NTASI_MPIDR_AFFINITY_MASK) !=
            (Mpidr & NTASI_MPIDR_AFFINITY_MASK)) {
        return MAXULONG;
    }
    return Index;
}

static NTSTATUS
AppleAicInitializeLocalUnit(PVOID InternalData, ULONG ProcessorNumber,
                             ULONG Unknown1, ULONG Unknown2, ULONG Unknown3,
                             PULONG LocalUnitId)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    ULONGLONG Mpidr;

    UNREFERENCED_PARAMETER(Unknown1);
    UNREFERENCED_PARAMETER(Unknown2);
    UNREFERENCED_PARAMETER(Unknown3);
    NTASI_LOG(NTASI_STEP_LOCALUNIT_ENTER);
    if (Context == NULL || ProcessorNumber >= NTASI_AIC_MAX_CPUS ||
        ProcessorNumber >= Context->Firmware.main_cpu_count) {
        NTASI_LOG(NTASI_STEP_LOCALUNIT_BADARG);
        return STATUS_INVALID_PARAMETER;
    }
    Mpidr = _ReadStatusReg(ARM64_SYSREG(3, 0, 0, 0, 5));
    /*
     * Asahi's per-CPU AIC startup clears a stale Fast-IPI before enabling
     * normal CPU-local interrupt handling.  m1n1 virtualizes this register
     * for the guest, so the same ordering applies under the bridge.
     */
    if (!NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 1, 1),
                        NTASI_AIC_IPI_PENDING);
        _InstructionSynchronizationBarrier();
    }
    Context->Mpidrs[ProcessorNumber] = Mpidr;
    InterlockedOr(&Context->ProcessorPresent,
                  (LONG)(UINT32_C(1) << ProcessorNumber));
    if (ProcessorNumber >= Context->ProcessorCount) {
        Context->ProcessorCount = ProcessorNumber + 1;
    }
    if (LocalUnitId != NULL) {
        /*
         * This is an interrupt-controller-local hardware identifier, not the
         * Windows logical processor index.  HalpInterruptMarkProcessorStarted
         * matches it against the MADT GICC MPIDR.  Returning ProcessorNumber
         * happened to work for J414s CPUs 0..3 (MPIDR 0..3), but CPU4's real
         * MPIDR is 0x10100: Windows could not match the value 4, treated the
         * already-running PSCI CPU as a failed startup, and freed that CPU's
         * StaticRescheduleContext.  KiSearchForNewThread later dereferenced
         * the resulting NULL KPRCB+0x9400 and bugchecked 0xA.
         *
         * Match the inbox ARM GIC implementation: preserve Aff0..Aff2 in
         * bits 0..23 and compact MPIDR Aff3 from bits 32..39 into bits 24..31.
         * Architectural U/MT/reserved bits are deliberately excluded.
         */
        *LocalUnitId = ntasi_aic_compact_mpidr(Mpidr);
    }
    /*
     * Once the BSP has completed the handoff the GIC local hook is gone, so
     * APs enter through this callback instead of the wrapper that used to
     * publish their bit.  This is the only place an AP's bit is published
     * once the BSP handoff has retired the GIC local hook.
     */
    InterlockedOr(&Context->InitializedProcessorMask,
                  (LONG)(UINT32_C(1) << ProcessorNumber));
    NTASI_LOG(NTASI_STEP_LOCALUNIT_OK);
    NTASI_MARK(NTASI_STEP_LOCAL_UNIT_READY);
    /*
     * Firmware clears CONFIG.ENABLE at ExitBootServices.  Restore it before
     * announcing readiness so the first clock interrupt can actually reach
     * Windows; InitializeIoUnit repeats this idempotently as a backstop.
     */
    if (Context->Layout.has_global_config) {
        volatile ULONG *EarlyConfiguration = NtasiMmio32(
            Context, Context->Layout.global_config_address);

        if (EarlyConfiguration != NULL) {
            ULONG EarlyValue = READ_REGISTER_ULONG(EarlyConfiguration);
            ULONG EnabledValue = ntasi_aic_native_enable_value(
                &Context->Layout, EarlyValue);

            if (EnabledValue != EarlyValue) {
                WRITE_REGISTER_ULONG(EarlyConfiguration, EnabledValue);
            }
        }
    }
    /* Tell m1n1 this CPU can service the native controller only once
     * InitializeIoUnit has installed our callbacks; calling earlier (during
     * AppleAicDelayedGicInitializeLocalUnit while Windows still reads
     * ICC_IAR1_EL1) would retire the startup carrier prematurely. */
    if (Context->Initialized) {
        (VOID)NtasiTimerReflectCall(
            NTASI_TIMER_REFLECT_CALL_CONTROLLER_READY);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleAicDelayedGicInitializeLocalUnit(PVOID InternalData,
                                      ULONG ProcessorNumber,
                                      ULONG Unknown1, ULONG Unknown2,
                                      ULONG Unknown3, PULONG LocalUnitId)
{
    const NTASI_KERNEL_IDENTITY *Identity = gPinnedKernelIdentity;
    PNTASI_AIC_CONTEXT Context = &gAic;
    NTASI_INITIALIZE_LOCAL InitializeLocal;
    ULONG Expected;
    ULONG Initialized;
    NTSTATUS Status;

    NTASI_QEMU_TRACE(UINT32_C(0xd5000000) |
                     (ProcessorNumber & UINT32_C(0x00ffffff)));
    NTASI_QEMU_TRACE(UINT32_C(0xd6000000) |
                     (InternalData != NULL ? UINT32_C(1) : 0) |
                     (Context->GicLocalHookInstalled ? UINT32_C(2) : 0));
    if (Identity == NULL || !Context->GicLocalHookInstalled ||
        InternalData == NULL ||
        InternalData == Context ||
        ProcessorNumber >= Context->ProcessorCount) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    InitializeLocal = (NTASI_INITIALIZE_LOCAL)(ULONG_PTR)(
        Context->KernelBase + Identity->Gic3InitializeLocalRva);
    Status = InitializeLocal(InternalData, ProcessorNumber, Unknown1,
                             Unknown2, Unknown3, LocalUnitId);
    NTASI_QEMU_TRACE(UINT32_C(0xd7000000) |
                     ((ULONG)Status & UINT32_C(0x00ffffff)));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = AppleAicInitializeLocalUnit(
        Context, ProcessorNumber, Unknown1, Unknown2, Unknown3, LocalUnitId);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (ProcessorNumber == 0) {
        Context->CarrierInternalData = InternalData;
        KeMemoryBarrier();
        if (!Context->ControllerRegistered) {
            Status = NtasiInstallAicController(Context);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            Status = NtasiParkAicController(Context, InternalData);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
        }
        /*
         * Phase ordering: nothing else reaches the handoff this early.  The
         * PSCI CPU_ON wrapper is the only other caller and it cannot run
         * until Windows starts an AP, which is well past the point where the
         * HAL demands a live controller (0x5c HAL_INITIALIZATION_FAILED).
         * The BSP's local unit is fully published above, so finish here.
         */
        Status = NtasiTryFinishDeferredGicHandoff(Context);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        /*
         * If the boot processor is the one that brought AIC up, nothing later
         * publishes BspHandoffComplete. On a machine whose MADT enables a
         * single processor the BSP is also the last processor, and the wait
         * below would burn the whole AP timeout and return STATUS_IO_TIMEOUT
         * into HAL initialization.
         */
        if (Context->Initialized) {
            InterlockedExchange(&Context->BspHandoffComplete, 1);
            KeMemoryBarrier();
            NTASI_MARK(NTASI_STEP_BSP_HANDOFF_DONE);
        }
    }
    Initialized = (ULONG)InterlockedOr(
                      &Context->InitializedProcessorMask,
                      (LONG)(UINT32_C(1) << ProcessorNumber)) |
                  (UINT32_C(1) << ProcessorNumber);
    Expected = Context->ProcessorCount == 32
        ? MAXULONG
        : (UINT32_C(1) << Context->ProcessorCount) - 1;
    if (Initialized == Expected) {
        /*
         * Hold the final AP at the same proven line-state boundary used by
         * the original QEMU handoff, but never mutate Unit 0 from this AP's
         * startup stack.  The BSP-side PSCI wrapper is already waiting for
         * this bit; it performs the complete conversion and releases us only
         * after InitializeIo succeeds.  This prevents the AP from racing
         * three additional GIC line-state updates ahead of the BSP, which
         * leaves Windows'
         * cached clock vector acknowledging without reaching its ISR.
         */
        Status = NtasiWaitForBspHandoff(Context);
    }
    return Status;
}

/*
 * Has this AP already published its local unit?
 *
 * This used to be a spin that waited NTASI_AP_START_TIMEOUT_SECONDS for the
 * bit and returned STATUS_IO_TIMEOUT when it did not appear.  That was wrong,
 * and it was measured, not assumed: on 26100 an AP does NOT run
 * HalpInterruptInitializeLocalUnit before KiInitializeKernel parks it on the
 * processor start barrier, and the BSP only releases that barrier once every
 * processor has been started.  So the bit can never appear while the BSP is
 * still inside HalStartNextProcessor: the wait always expired, the wrapper
 * returned STATUS_IO_TIMEOUT into KeStartAllProcessors, and NT declared a
 * perfectly healthy, barrier-parked AP failed -- it freed that processor's
 * KPCR (the mapping went valid -> software PTE while the AP was live), stopped
 * starting further processors, and left the AP taking an endless stream of
 * stage-1 translation faults on its own KPCR.  The exception prologue spills
 * x19-x22 to KPCR+0x50/+0x60 on every one of those, which lands in whatever
 * physical page NT has since handed to something else -- in practice a page of
 * the live WinPE ramdisk, which then fails to page in and bugchecks
 * 0xC0000145 STATUS_APP_INIT_FAILURE (p1 = STATUS_IN_PAGE_ERROR) in smss.exe.
 *
 * Sample the bit instead and never block: an AP that did publish early still
 * takes the completion tail below, and one that has not simply defers it.
 */
static BOOLEAN
NtasiProcessorLocalReady(PNTASI_AIC_CONTEXT Context, ULONG ProcessorNumber)
{
    if (ProcessorNumber >= Context->ProcessorCount || ProcessorNumber >= 32) {
        return FALSE;
    }
    KeMemoryBarrier();
    return (((ULONG)Context->InitializedProcessorMask &
             (UINT32_C(1) << ProcessorNumber)) != 0)
               ? TRUE
               : FALSE;
}

static NTSTATUS
NtasiWaitForBspHandoff(PNTASI_AIC_CONTEXT Context)
{
    ULONGLONG Frequency;
    ULONGLONG Start;

    if (Context == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Context->BspHandoffComplete) {
        return STATUS_SUCCESS;
    }
    Frequency = _ReadStatusReg(ARM64_CNTFRQ_EL0);
    if (Frequency == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Start = _ReadStatusReg(ARM64_CNTVCT_EL0);
    NTASI_QEMU_TRACE(UINT32_C(0xd8000000));
    do {
        YieldProcessor();
        KeMemoryBarrier();
        if (Context->BspHandoffComplete) {
            NTASI_QEMU_TRACE(UINT32_C(0xd8000001));
            return STATUS_SUCCESS;
        }
    } while (_ReadStatusReg(ARM64_CNTVCT_EL0) - Start <
             Frequency * NTASI_AP_START_TIMEOUT_SECONDS);

    NTASI_QEMU_TRACE(UINT32_C(0xd80000ff));
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS
AppleAicDelayedPsciStartProcessor(ULONG ProcessorNumber, PVOID StartContext)
{
    const NTASI_KERNEL_IDENTITY *Identity = gPinnedKernelIdentity;
    PNTASI_AIC_CONTEXT Context = &gAic;
    NTASI_START_PROCESSOR_PSCI StartProcessor;
    volatile UCHAR *RegistrationAllowed;
    ULONG Expected;
    ULONGLONG SavedDaif;
    NTSTATUS Status;

    NTASI_QEMU_TRACE(UINT32_C(0xdd000000) |
                     (ProcessorNumber & UINT32_C(0x00ffffff)));
    if (Identity == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    StartProcessor = (NTASI_START_PROCESSOR_PSCI)(ULONG_PTR)(
        Context->KernelBase + Identity->PsciStartProcessorRva);
    if (InterlockedCompareExchange(&Context->PsciRegistrationStarted, 1, 0) ==
        0) {
        NTASI_QEMU_TRACE(UINT32_C(0xc1000001));
        if (!Context->ControllerRegistered) {
            if (Context->CarrierInternalData == NULL) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            RegistrationAllowed =
                Context->KernelBase +
                Identity->InterruptRegistrationAllowedRva;
            if (*RegistrationAllowed != FALSE) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            NTASI_QEMU_TRACE(UINT32_C(0xc2000001));
            Status = NtasiWriteProtectedKernelByte(
                Context, RegistrationAllowed, FALSE, TRUE);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            NTASI_QEMU_TRACE(UINT32_C(0xc3000001));
            Status = NtasiInstallAicController(Context);
            {
                NTSTATUS RestoreStatus = NtasiWriteProtectedKernelByte(
                    Context, RegistrationAllowed, TRUE, FALSE);

                if (!NT_SUCCESS(RestoreStatus)) {
                    return RestoreStatus;
                }
            }
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            Status = NtasiParkAicController(
                Context, Context->CarrierInternalData);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            NTASI_QEMU_TRACE(UINT32_C(0xdf000001));
        }
        /*
         * The carrier registers its standard-line descriptor after the BSP
         * local-unit callback parks our record, but before Windows starts its
         * first AP. Publish AIC's non-overlapping high GSIV tail at this first
         * CPU_ON boundary: late enough for the carrier range to exist, and
         * still before PnP constructs its interrupt-resource arbiters.
         */
        if (InterlockedCompareExchange(&Context->HighLinesGrafted,
                                       1, 0) == 0) {
            Status = NtasiGraftHighStandardLines(
                Context, (PLIST_ENTRY)Context->DeferredOurs,
                (PLIST_ENTRY)Context->DeferredCarrier);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
        }
    }
    Status = StartProcessor(ProcessorNumber, StartContext);
    NTASI_QEMU_TRACE(UINT32_C(0xde000000) |
                     ((ULONG)Status & UINT32_C(0x00ffffff)));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    /*
     * HalpInterruptStartProcessorPsci can return before the new processor has
     * run its GIC local-unit callback -- and on this kernel it ALWAYS does,
     * because that callback runs only after the start barrier is released.
     * See NtasiProcessorLocalReady(): blocking here cannot succeed and killed
     * every AP.  Sample the bit, and when it is not there yet just let
     * KeStartAllProcessors carry on to the next processor; the AP publishes
     * itself through AppleAicInitializeLocalUnit once the barrier drops.
     */
    if (!NtasiProcessorLocalReady(Context, ProcessorNumber)) {
        NTASI_QEMU_TRACE(UINT32_C(0xda000000) | ProcessorNumber);
        return STATUS_SUCCESS;
    }
    NTASI_QEMU_TRACE(UINT32_C(0xdb000000) | ProcessorNumber);
    Expected = Context->ProcessorCount == 32
        ? MAXULONG
        : (UINT32_C(1) << Context->ProcessorCount) - 1;
    if ((ULONG)Context->InitializedProcessorMask != Expected) {
        return STATUS_SUCCESS;
    }
    /*
     * Everything below this point runs on the boot processor while it is still
     * inside HalStartNextProcessor, and at that moment every other processor is
     * parked on the kernel's processor-start barrier with interrupts disabled --
     * the barrier only drops once KeStartAllProcessors has started them all.
     *
     * NtasiSetPsciStartHook() and NtasiTryFinishDeferredGicHandoff() both take a
     * HalMapIoSpace alias and release it again, and MmUnmapIoSpace broadcasts a
     * TLB flush and then spins until every processor acknowledges it.  No parked
     * AP can acknowledge anything, so with IRQ/FIQ masked below that wait can
     * never complete.  Measured, not assumed: with the local-unit capability bit
     * published (so this tail is reached for the first time) CPU 0 spun forever
     * in the kernel's IPI-completion wait at ntoskrnl+0x2770c8 with all nine APs
     * still spinning on the start barrier.
     *
     * When the carrier handoff already completed on the boot processor there is
     * nothing left for this tail to do except publish the flag, which is a plain
     * store.  Take that path; it is also exactly the control flow every booting
     * configuration has taken until now, because NtasiProcessorLocalReady() only
     * began reporting APs ready once the local-unit capability was published.
     */
    if (Context->CarrierRemoved && Context->Initialized) {
        InterlockedExchange(&Context->BspHandoffComplete, 1);
        KeMemoryBarrier();
        NTASI_QEMU_TRACE(UINT32_C(0xdc000000) | ProcessorNumber);
        return STATUS_SUCCESS;
    }

    /*
     * The final AP is held in its local-unit callback, so Windows cannot
     * mutate the cached timer mapping between observing the complete mask and
     * converting Unit 0.  Perform the conversion on the BSP with IRQ/FIQ
     * masked, then publish BspHandoffComplete to release that AP.  This
     * preserves the validated early handoff boundary without running
     * registration or InitializeIo on an AP whose KPCR/startup state is still
     * in transition.
     */
    SavedDaif = _ReadStatusReg(NTASI_ARM64_DAIF);
    _WriteStatusReg(NTASI_ARM64_DAIF,
                    SavedDaif | NTASI_DAIF_IRQ_FIQ_MASK);
    _InstructionSynchronizationBarrier();
    Status = NtasiSetPsciStartHook(Context, FALSE);
    if (NT_SUCCESS(Status)) {
        Status = NtasiTryFinishDeferredGicHandoff(Context);
    }
    if (NT_SUCCESS(Status)) {
        if (!Context->CarrierRemoved || !Context->Initialized) {
            Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            InterlockedExchange(&Context->BspHandoffComplete, 1);
            KeMemoryBarrier();
        }
    }
    _WriteStatusReg(NTASI_ARM64_DAIF, SavedDaif);
    _InstructionSynchronizationBarrier();
    return Status;
}

/*
 * T6020 MSI-bank profile, as actually observed. Readable from the debugger
 * without symbols, alongside gNtasiProgress/gNtasiTrace.
 *
 * NtasiHasT6020MsiBank() is a silent switch. When it returns FALSE the whole
 * InterruptLineMsi/V2m bank for AIC lines [1672,1704) is simply never
 * registered: NtasiDescribeLines() falls back to the single StandardPin record,
 * the carrier graft follows suit, and the ALI2 alias disjointness check is
 * skipped. Every one of those paths succeeds. The boot therefore looks
 * completely healthy while no PCIe device on the machine can ever be given a
 * message-signaled interrupt, which is the failure this whole MSI effort is
 * chasing -- so record the inputs unconditionally, and mark the one case that
 * is always a bug rather than a supported configuration: T6020 silicon
 * (generation 2, chip 0x6020) whose reported nr_irq is not the pinned 1961.
 *
 * J316s and QEMU legitimately report a different chip_id and must stay silent,
 * so the mark is deliberately not emitted for them.
 */
static volatile ULONG gNtasiMsiProfileGeneration;
static volatile ULONG gNtasiMsiProfileChipId;
static volatile ULONG gNtasiMsiProfileNrIrq;
static volatile ULONG gNtasiMsiProfileExpectedNrIrq = NTASI_AIC2_T6020_NR_IRQ;
static volatile ULONG gNtasiMsiProfileMismatchCount;

/*
 * The alias table AS PARSED, published for the host-side probe.
 *
 * Reading the CSRT that Mu emitted proves what firmware intended; it does not
 * prove what this extension believes.  Those are different questions and the
 * whole "is the alias table degrading?" theory could only ever be settled by
 * comparing them.  This snapshot is written immediately after
 * ntasi_aic_native_parse_alias_tail() succeeds, so it is the parser's own
 * output, and it is laid out so a reader needs no struct knowledge:
 *
 *     gNtasiAliasSnapshotMagic  = 'ALS2'  (statically initialised, so a wrong
 *                                          address cannot fake it)
 *     gNtasiAliasSnapshotCount  = entries actually parsed
 *     gNtasiAliasSnapshot[2*i]     = published GSIV of entry i
 *     gNtasiAliasSnapshot[2*i + 1] = physical AIC line of entry i
 */
#define NTASI_ALIAS_SNAPSHOT_MAGIC UINT32_C(0x32534C41) /* "ALS2" */
#define NTASI_ALIAS_SNAPSHOT_MAX   16u

static volatile ULONG gNtasiAliasSnapshotMagic = NTASI_ALIAS_SNAPSHOT_MAGIC;
static volatile ULONG gNtasiAliasSnapshotCount;
static volatile ULONG gNtasiAliasSnapshotTruncated;
static volatile ULONG gNtasiAliasSnapshot[NTASI_ALIAS_SNAPSHOT_MAX * 2];

static VOID NtasiPublishAliasSnapshot(PNTASI_AIC_CONTEXT Context)
{
    ULONG Index;
    ULONG Count;

    gNtasiAliasSnapshotMagic = NTASI_ALIAS_SNAPSHOT_MAGIC;
    if (Context == NULL) {
        return;
    }
    Count = (ULONG)Context->Layout.aliases.count;
    gNtasiAliasSnapshotTruncated = Count > NTASI_ALIAS_SNAPSHOT_MAX ? 1u : 0u;
    if (Count > NTASI_ALIAS_SNAPSHOT_MAX) {
        Count = NTASI_ALIAS_SNAPSHOT_MAX;
    }
    for (Index = 0; Index < Count; ++Index) {
        gNtasiAliasSnapshot[Index * 2] =
            (ULONG)Context->Layout.aliases.entries[Index].published_gsiv;
        gNtasiAliasSnapshot[Index * 2 + 1] =
            (ULONG)Context->Layout.aliases.entries[Index].physical_irq;
    }
    gNtasiAliasSnapshotCount = Count;
}

static BOOLEAN NtasiQueryMsiBankProfile(
    PNTASI_AIC_CONTEXT Context,
    uint32_t *MsiFirstOut,
    uint32_t *MsiLastOut,
    uint32_t *NrIrqOut,
    uint32_t *CarrierMaxOut)
{
    if (Context == NULL) {
        return FALSE;
    }
    if (ntasi_aic1_is_t8103_msi_profile(
            (uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id,
            Context->Layout.nr_irq) != 0) {
        if (MsiFirstOut != NULL) {
            *MsiFirstOut = NTASI_AIC1_T8103_MSI_FIRST;
        }
        if (MsiLastOut != NULL) {
            *MsiLastOut = NTASI_AIC1_T8103_MSI_LAST;
        }
        if (NrIrqOut != NULL) {
            *NrIrqOut = NTASI_AIC1_T8103_NR_IRQ;
        }
        if (CarrierMaxOut != NULL) {
            *CarrierMaxOut = NTASI_AIC1_T8103_CARRIER_MAX;
        }
        return TRUE;
    }
    if (ntasi_aic2_is_t6020_m2_pro_msi_profile(
            (uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id,
            Context->Layout.nr_irq) != 0) {
        if (MsiFirstOut != NULL) {
            *MsiFirstOut = NTASI_AIC2_T6020_MSI_FIRST;
        }
        if (MsiLastOut != NULL) {
            *MsiLastOut = NTASI_AIC2_T6020_MSI_LAST;
        }
        if (NrIrqOut != NULL) {
            *NrIrqOut = NTASI_AIC2_T6020_NR_IRQ;
        }
        if (CarrierMaxOut != NULL) {
            *CarrierMaxOut = NTASI_AIC2_T6020_CARRIER_MAX;
        }
        return TRUE;
    }
    if (ntasi_aic2_is_t6000_msi_profile(
            (uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id,
            Context->Layout.nr_irq) != 0) {
        if (MsiFirstOut != NULL) {
            *MsiFirstOut = NTASI_AIC2_T6000_MSI_FIRST;
        }
        if (MsiLastOut != NULL) {
            *MsiLastOut = NTASI_AIC2_T6000_MSI_LAST;
        }
        if (NrIrqOut != NULL) {
            *NrIrqOut = Context->Layout.nr_irq;
        }
        if (CarrierMaxOut != NULL) {
            *CarrierMaxOut = NTASI_AIC2_T6020_CARRIER_MAX;
        }
        return TRUE;
    }
    if (ntasi_aic2_is_t8112_msi_profile(
            (uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id,
            Context->Layout.nr_irq) != 0) {
        if (MsiFirstOut != NULL) {
            *MsiFirstOut = NTASI_AIC2_T8112_MSI_FIRST;
        }
        if (MsiLastOut != NULL) {
            *MsiLastOut = NTASI_AIC2_T8112_MSI_LAST;
        }
        if (NrIrqOut != NULL) {
            *NrIrqOut = Context->Layout.nr_irq;
        }
        if (CarrierMaxOut != NULL) {
            *CarrierMaxOut = NTASI_AIC2_T8112_CARRIER_MAX;
        }
        return TRUE;
    }
    if (ntasi_aic3_is_t6031_msi_profile(
            (uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id,
            Context->Layout.nr_irq) != 0) {
        if (MsiFirstOut != NULL) {
            *MsiFirstOut = NTASI_AIC3_T6031_MSI_FIRST;
        }
        if (MsiLastOut != NULL) {
            *MsiLastOut = NTASI_AIC3_T6031_MSI_LAST;
        }
        if (NrIrqOut != NULL) {
            *NrIrqOut = NTASI_AIC3_T6031_NR_IRQ;
        }
        if (CarrierMaxOut != NULL) {
            *CarrierMaxOut = NTASI_AIC2_T6020_CARRIER_MAX;
        }
        return TRUE;
    }
    if (ntasi_aic3_is_t6030_msi_profile(
            (uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id,
            Context->Layout.nr_irq) != 0) {
        if (MsiFirstOut != NULL) {
            *MsiFirstOut = NTASI_AIC3_T6030_MSI_FIRST;
        }
        if (MsiLastOut != NULL) {
            *MsiLastOut = NTASI_AIC3_T6030_MSI_LAST;
        }
        if (NrIrqOut != NULL) {
            *NrIrqOut = NTASI_AIC3_T6030_NR_IRQ;
        }
        if (CarrierMaxOut != NULL) {
            *CarrierMaxOut = NTASI_AIC2_T6020_CARRIER_MAX;
        }
        return TRUE;
    }
    if (ntasi_aic3_is_t8122_msi_profile(
            (uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id,
            Context->Layout.nr_irq) != 0) {
        if (MsiFirstOut != NULL) {
            *MsiFirstOut = NTASI_AIC3_T8122_MSI_FIRST;
        }
        if (MsiLastOut != NULL) {
            *MsiLastOut = NTASI_AIC3_T8122_MSI_LAST;
        }
        if (NrIrqOut != NULL) {
            *NrIrqOut = NTASI_AIC3_T8122_NR_IRQ;
        }
        if (CarrierMaxOut != NULL) {
            *CarrierMaxOut = NTASI_AIC2_T6020_CARRIER_MAX;
        }
        return TRUE;
    }
    if (ntasi_aic3_is_t8132_msi_profile(
            (uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id,
            Context->Layout.nr_irq) != 0) {
        if (MsiFirstOut != NULL) {
            *MsiFirstOut = NTASI_AIC3_T8132_MSI_FIRST;
        }
        if (MsiLastOut != NULL) {
            *MsiLastOut = NTASI_AIC3_T8132_MSI_LAST;
        }
        if (NrIrqOut != NULL) {
            *NrIrqOut = Context->Layout.nr_irq;
        }
        if (CarrierMaxOut != NULL) {
            *CarrierMaxOut = NTASI_AIC2_T6020_CARRIER_MAX;
        }
        return TRUE;
    }
    if (ntasi_aic3_is_t6040_msi_profile(
            (uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id,
            Context->Layout.nr_irq) != 0) {
        if (MsiFirstOut != NULL) {
            *MsiFirstOut = NTASI_AIC3_T6040_MSI_FIRST;
        }
        if (MsiLastOut != NULL) {
            *MsiLastOut = NTASI_AIC3_T6040_MSI_LAST;
        }
        if (NrIrqOut != NULL) {
            *NrIrqOut = Context->Layout.nr_irq;
        }
        if (CarrierMaxOut != NULL) {
            *CarrierMaxOut = NTASI_AIC2_T6020_CARRIER_MAX;
        }
        return TRUE;
    }
    if (ntasi_aic3_is_t8152_msi_profile(
            (uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id,
            Context->Layout.nr_irq) != 0) {
        if (MsiFirstOut != NULL) {
            *MsiFirstOut = NTASI_AIC3_T8152_MSI_FIRST;
        }
        if (MsiLastOut != NULL) {
            *MsiLastOut = NTASI_AIC3_T8152_MSI_LAST;
        }
        if (NrIrqOut != NULL) {
            *NrIrqOut = NTASI_AIC3_T8152_NR_IRQ;
        }
        if (CarrierMaxOut != NULL) {
            *CarrierMaxOut = NTASI_AIC2_T6020_CARRIER_MAX;
        }
        return TRUE;
    }
    if (ntasi_aic3_is_t6050_msi_profile(
            (uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id,
            Context->Layout.nr_irq) != 0) {
        if (MsiFirstOut != NULL) {
            *MsiFirstOut = NTASI_AIC3_T6050_MSI_FIRST;
        }
        if (MsiLastOut != NULL) {
            *MsiLastOut = NTASI_AIC3_T6050_MSI_LAST;
        }
        if (NrIrqOut != NULL) {
            *NrIrqOut = NTASI_AIC3_T6050_NR_IRQ;
        }
        if (CarrierMaxOut != NULL) {
            *CarrierMaxOut = NTASI_AIC2_T6020_CARRIER_MAX;
        }
        return TRUE;
    }
    return FALSE;
}

static int NtasiBuildInitialMsiLinePartition(
    PNTASI_AIC_CONTEXT Context,
    uint32_t RegistrationControllerId,
    struct ntasi_aic2_hal_line_range *Ranges,
    size_t Capacity)
{
    uint32_t MsiFirst = 0;
    uint32_t MsiLast = 0;
    uint32_t NrIrq = 0;

    if (Ranges == NULL || Capacity < NTASI_AIC2_T6020_LINE_RANGE_COUNT ||
        !NtasiQueryMsiBankProfile(Context, &MsiFirst, &MsiLast, &NrIrq, NULL)) {
        return -1;
    }
    if (MsiFirst == NTASI_AIC2_T6020_MSI_FIRST &&
        MsiLast == NTASI_AIC2_T6020_MSI_LAST &&
        NrIrq == NTASI_AIC2_T6020_NR_IRQ) {
        return ntasi_aic2_t6020_build_initial_line_partition(
            RegistrationControllerId, Ranges, Capacity);
    }

    Ranges[0] = (struct ntasi_aic2_hal_line_range){
        RegistrationControllerId,
        UINT32_C(4),
        MsiFirst,
        NTASI_AIC2_HAL_LINE_STANDARD_PIN,
        NTASI_AIC2_HAL_LINE_SUBTYPE_NONE,
        RegistrationControllerId,
        UINT32_C(4),
        UINT64_C(0),
        UINT32_C(0),
        UINT32_C(0),
    };
    Ranges[1] = (struct ntasi_aic2_hal_line_range){
        RegistrationControllerId,
        MsiFirst,
        MsiLast,
        NTASI_AIC2_HAL_LINE_MSI,
        NTASI_AIC2_HAL_LINE_SUBTYPE_V2M,
        RegistrationControllerId,
        MsiFirst,
        NTASI_AIC3_T6031_MSI_ADDRESS,
        NTASI_AIC3_T6031_MSI_DATA,
        UINT32_C(0),
    };
    Ranges[2] = (struct ntasi_aic2_hal_line_range){
        RegistrationControllerId,
        MsiLast,
        NrIrq,
        NTASI_AIC2_HAL_LINE_STANDARD_PIN,
        NTASI_AIC2_HAL_LINE_SUBTYPE_NONE,
        RegistrationControllerId,
        MsiLast,
        UINT64_C(0),
        UINT32_C(0),
        UINT32_C(0),
    };
    return 0;
}

static int NtasiGraftMsiLinePartition(
    PNTASI_AIC_CONTEXT Context,
    struct ntasi_aic2_hal_line_range *Ranges,
    size_t Count,
    uint32_t CarrierStandardMax,
    uint32_t MatureControllerId)
{
    uint32_t MsiFirst = 0;
    uint32_t MsiLast = 0;
    uint32_t NrIrq = 0;
    uint32_t ExpectedCarrierMax = 0;
    size_t Index;

    if (Ranges == NULL || Count != NTASI_AIC2_T6020_LINE_RANGE_COUNT ||
        !NtasiQueryMsiBankProfile(
            Context, &MsiFirst, &MsiLast, &NrIrq, &ExpectedCarrierMax) ||
        CarrierStandardMax != ExpectedCarrierMax) {
        return -1;
    }
    if (MsiFirst == NTASI_AIC2_T6020_MSI_FIRST &&
        MsiLast == NTASI_AIC2_T6020_MSI_LAST &&
        NrIrq == NTASI_AIC2_T6020_NR_IRQ) {
        return ntasi_aic2_t6020_graft_line_partition(
            Ranges, Count, CarrierStandardMax, MatureControllerId);
    }

    if (CarrierStandardMax < Ranges[0].min_line ||
        CarrierStandardMax >= Ranges[0].max_line) {
        return -1;
    }
    Ranges[0].min_line = CarrierStandardMax;
    Ranges[0].gsi_base = CarrierStandardMax;
    for (Index = 0; Index < Count; ++Index) {
        Ranges[Index].controller_id = MatureControllerId;
    }
    return 0;
}

static BOOLEAN NtasiHasT6020MsiBank(PNTASI_AIC_CONTEXT Context)
{
    BOOLEAN HasBank;
    uint32_t MsiFirst = 0;
    uint32_t MsiLast = 0;
    uint32_t NrIrq = 0;

    if (Context == NULL) {
        return FALSE;
    }

    gNtasiMsiProfileExpectedNrIrq =
        Context->Firmware.chip_id == UINT32_C(0x8103)
            ? NTASI_AIC1_T8103_NR_IRQ
            : (Context->Firmware.chip_id == UINT32_C(0x8112)
                   ? NTASI_AIC2_T8112_NR_IRQ
                   : ((Context->Firmware.chip_id == UINT32_C(0x6000) ||
                       Context->Firmware.chip_id == UINT32_C(0x6001))
                          ? NTASI_AIC2_T6000_NR_IRQ
                          : ((Context->Firmware.chip_id == UINT32_C(0x6031) ||
                              Context->Firmware.chip_id == UINT32_C(0x6034))
                                 ? NTASI_AIC3_T6031_NR_IRQ
                                 : (Context->Firmware.chip_id == UINT32_C(0x6030)
                                        ? NTASI_AIC3_T6030_NR_IRQ
                                        : (Context->Firmware.chip_id == UINT32_C(0x8122)
                                               ? NTASI_AIC3_T8122_NR_IRQ
                                               : (Context->Firmware.chip_id == UINT32_C(0x8132)
                                                      ? NTASI_AIC3_T8132_NR_IRQ
                                                      : ((Context->Firmware.chip_id == UINT32_C(0x6040) ||
                                                          Context->Firmware.chip_id == UINT32_C(0x6041))
                                                             ? NTASI_AIC3_T6040_NR_IRQ
                                                             : (Context->Firmware.chip_id == UINT32_C(0x8152)
                                                                    ? NTASI_AIC3_T8152_NR_IRQ
                                                                    : (Context->Firmware.chip_id == UINT32_C(0x6050)
                                                                           ? NTASI_AIC3_T6050_NR_IRQ
                                                                           : NTASI_AIC2_T6020_NR_IRQ)))))))));
    gNtasiMsiProfileGeneration = (ULONG)Context->Firmware.generation;
    gNtasiMsiProfileChipId = (ULONG)Context->Firmware.chip_id;
    gNtasiMsiProfileNrIrq = (ULONG)Context->Layout.nr_irq;

    HasBank = NtasiQueryMsiBankProfile(
        Context, &MsiFirst, &MsiLast, &NrIrq, NULL);
    if (HasBank) {
        /* Arms the MSI-path counters; never cleared once the profile matches. */
        gNtasiMsiBankFirst = MsiFirst;
        gNtasiMsiBankLast = MsiLast;
        gNtasiMsiBankActive = 1;
    }
    if (!HasBank &&
        (((ULONG)Context->Firmware.generation == 1 &&
          Context->Firmware.chip_id == UINT32_C(0x8103)) ||
         ((ULONG)Context->Firmware.generation == 2 &&
          (Context->Firmware.chip_id == UINT32_C(0x6000) ||
           Context->Firmware.chip_id == UINT32_C(0x6001) ||
           Context->Firmware.chip_id == UINT32_C(0x6020) ||
           Context->Firmware.chip_id == UINT32_C(0x6021) ||
           Context->Firmware.chip_id == UINT32_C(0x8112))) ||
         ((ULONG)Context->Firmware.generation == 3 &&
          (Context->Firmware.chip_id == UINT32_C(0x6031) ||
           Context->Firmware.chip_id == UINT32_C(0x6034) ||
           Context->Firmware.chip_id == UINT32_C(0x6030) ||
           Context->Firmware.chip_id == UINT32_C(0x8122) ||
           Context->Firmware.chip_id == UINT32_C(0x8132) ||
           Context->Firmware.chip_id == UINT32_C(0x6040) ||
           Context->Firmware.chip_id == UINT32_C(0x6041) ||
           Context->Firmware.chip_id == UINT32_C(0x8152) ||
           Context->Firmware.chip_id == UINT32_C(0x6050))))) {
        gNtasiMsiProfileMismatchCount += 1;
        NTASI_MARK(NTASI_STEP_MSI_PROFILE_MISS);
    }

    return HasBank;
}

static NTSTATUS NtasiRegisterHardwareLineRange(
    PNTASI_AIC_CONTEXT Context,
    const struct ntasi_aic2_hal_line_range *Range)
{
    INTERRUPT_LINE_INITIALIZATION_BLOCK Line;
    uint32_t MsiFirst = NTASI_AIC2_T6020_MSI_FIRST;
    uint32_t MsiLast = NTASI_AIC2_T6020_MSI_LAST;

    (VOID)NtasiQueryMsiBankProfile(Context, &MsiFirst, &MsiLast, NULL, NULL);

    if (Context == NULL || Range == NULL ||
        Range->requires_generate_message != 0 ||
        (Range->type != NTASI_AIC2_HAL_LINE_STANDARD_PIN &&
         Range->type != NTASI_AIC2_HAL_LINE_MSI) ||
        (Range->type == NTASI_AIC2_HAL_LINE_STANDARD_PIN &&
         (Range->subtype != NTASI_AIC2_HAL_LINE_SUBTYPE_NONE ||
          Range->msi_address != 0 || Range->msi_data != 0)) ||
        (Range->type == NTASI_AIC2_HAL_LINE_MSI &&
         (Range->subtype != NTASI_AIC2_HAL_LINE_SUBTYPE_V2M ||
          Range->min_line != MsiFirst ||
          Range->max_line != MsiLast ||
          Range->gsi_base != MsiFirst ||
          Range->msi_address != NTASI_AIC2_T6020_MSI_ADDRESS ||
          Range->msi_data != NTASI_AIC2_T6020_MSI_DATA))) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    RtlZeroMemory(&Line, sizeof(Line));
    Line.ControllerId = Range->controller_id;
    Line.MinLine = (LONG)Range->min_line;
    Line.MaxLine = (LONG)Range->max_line;
    Line.Type = (INTERRUPT_LINE_TYPE)Range->type;
    Line.SubType = (INTERRUPT_LINE_SUBTYPE)Range->subtype;
    Line.ControllerIdForOutput = Range->controller_id_for_output;
    Line.GsiBase = Range->gsi_base;
    Line.MsiAddress = Range->msi_address;
    Line.MsiData = Range->msi_data;
    return Context->RegisterLine(&Line);
}

static NTSTATUS NtasiDescribeLines(PNTASI_AIC_CONTEXT Context)
{
    INTERRUPT_LINE_INITIALIZATION_BLOCK Line;
    struct ntasi_aic2_hal_line_range
        Hardware[NTASI_AIC2_T6020_LINE_RANGE_COUNT];
    ULONG HardwareCount;
    ULONG Index;
    NTSTATUS Status;

    RtlZeroMemory(&Line, sizeof(Line));
    Line.ControllerId = NTASI_AIC_REGISTRATION_UNIT_ID;
    Line.MinLine = 1;
    Line.MaxLine = 2;
    Line.Type = InterruptLineOutputPin;
    Line.SubType = InterruptLineSubTypeNone;
    Line.ControllerIdForOutput = MAXULONG;
    Line.GsiBase = MAXULONG;
    Status = Context->RegisterLine(&Line);
    if (!NT_SUCCESS(Status)) {
        NTASI_LOG(NTASI_STEP_LINES_FAIL);
        return Status;
    }

    /* AIC hardware pins and Apple processor-local FIQs are separate domains. */
    if (NtasiHasT6020MsiBank(Context)) {
        if (NtasiBuildInitialMsiLinePartition(
                Context, NTASI_AIC_REGISTRATION_UNIT_ID, Hardware,
                NTASI_AIC2_T6020_LINE_RANGE_COUNT) != 0) {
            NTASI_LOG(NTASI_STEP_LINES_FAIL);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        HardwareCount = NTASI_AIC2_T6020_LINE_RANGE_COUNT;
    } else {
        /*
         * Preserve the historical single StandardPin record byte-for-byte on
         * J316s/QEMU and on every non-T6020 generation.
         */
        RtlZeroMemory(&Hardware[0], sizeof(Hardware[0]));
        Hardware[0].controller_id = NTASI_AIC_REGISTRATION_UNIT_ID;
        Hardware[0].min_line = NTASI_AIC_FIRST_STANDARD_LINE;
        Hardware[0].max_line = Context->Layout.nr_irq;
        Hardware[0].type = NTASI_AIC2_HAL_LINE_STANDARD_PIN;
        Hardware[0].subtype = NTASI_AIC2_HAL_LINE_SUBTYPE_NONE;
        Hardware[0].controller_id_for_output =
            NTASI_AIC_REGISTRATION_UNIT_ID;
        Hardware[0].gsi_base = NTASI_AIC_FIRST_STANDARD_LINE;
        HardwareCount = 1;
    }
    for (Index = 0; Index < HardwareCount; ++Index) {
        Status = NtasiRegisterHardwareLineRange(Context, &Hardware[Index]);
        if (!NT_SUCCESS(Status)) {
            NTASI_LOG(NTASI_STEP_LINES_FAIL);
            return Status;
        }
    }

    RtlZeroMemory(&Line, sizeof(Line));
    Line.ControllerId = NTASI_AIC_REGISTRATION_UNIT_ID;
    Line.MinLine = (LONG)NTASI_AIC_LINE_TIMER_PHYS;
    Line.MaxLine = (LONG)NTASI_AIC_LINE_FAST_IPI;
    Line.Type = InterruptLineProcessorLocal;
    Line.SubType = InterruptLineSubTypeNone;
    Line.ControllerIdForOutput = NTASI_AIC_REGISTRATION_UNIT_ID;
    /*
     * 26200 configures its clock by converting the GTDT line back to a GSIV.
     * MAXULONG (used by the older prototype) makes
     * HalpInterruptLineToGsi return STATUS_NOT_FOUND before SetLineState.
     * The Apple sentinel namespace is also what ACPI publishes, so preserve
     * that identity mapping here.
     */
    Line.GsiBase = NTASI_AIC_LINE_TIMER_PHYS;
    Status = Context->RegisterLine(&Line);
    if (!NT_SUCCESS(Status)) {
        NTASI_LOG(NTASI_STEP_LINES_FAIL);
        return Status;
    }

    RtlZeroMemory(&Line, sizeof(Line));
    Line.ControllerId = NTASI_AIC_REGISTRATION_UNIT_ID;
    Line.MinLine = (LONG)NTASI_AIC_LINE_FAST_IPI;
    Line.MaxLine =
        (LONG)NTASI_AIC_LINE_FAST_IPI + NTASI_AIC_IPI_LINE_COUNT;
    Line.Type = InterruptLineSoftwareOnlyProcessorLocal;
    Line.SubType = InterruptLineSubTypeNone;
    Line.ControllerIdForOutput = NTASI_AIC_REGISTRATION_UNIT_ID;
    Line.GsiBase = MAXULONG;
    return Context->RegisterLine(&Line);
}

static PVOID NtasiRegisteredPointer(PVOID Record, ULONG Offset)
{
    return *(PVOID *)((UCHAR *)Record + Offset);
}

static NTASI_INITIALIZE_IO NtasiRegisteredInitializeIo(PVOID Record)
{
    return *(NTASI_INITIALIZE_IO *)((UCHAR *)Record +
                                    NTASI_REGISTERED_INITIALIZE_IO_OFFSET);
}

static NTASI_INITIALIZE_LOCAL NtasiRegisteredInitializeLocal(PVOID Record)
{
    return *(NTASI_INITIALIZE_LOCAL *)((UCHAR *)Record +
                                       NTASI_REGISTERED_INITIALIZE_LOCAL_OFFSET);
}

static NTASI_SET_LINE_STATE NtasiRegisteredSetLineState(PVOID Record)
{
    return *(NTASI_SET_LINE_STATE *)((UCHAR *)Record +
                                     NTASI_REGISTERED_SET_LINE_STATE_OFFSET);
}

static NTSTATUS
NtasiResolveExplicitTargetCpu(PNTASI_AIC_CONTEXT Context,
                              INTERRUPT_LINE_STATE *State,
                              BOOLEAN AllowFallback,
                              PULONG TargetCpuOut)
{
    uint32_t Allowed = 0;
    uint32_t TargetCpu = NTASI_AIC_NO_TARGET_CPU;
    ULONG CurrentCpu;
    ULONG Present;
    int TargetResult;

    if (Context == NULL || State == NULL || TargetCpuOut == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    CurrentCpu = NtasiCurrentProcessor(Context);
    Present = (ULONG)Context->ProcessorPresent;
    if (Present == 0 && CurrentCpu < Context->Firmware.main_cpu_count &&
        CurrentCpu < 32) {
        Present = UINT32_C(1) << CurrentCpu;
    }
    TargetResult = ntasi_aic_target_resolve_mask(
        (uint32_t)State->ProcessorTarget.Target,
        State->ProcessorTarget.u.LogicalCluster.ClusterId,
        State->ProcessorTarget.u.LogicalCluster.ClusterMask,
        Context->Mpidrs, Present, CurrentCpu,
        Context->ProcessorCount != 0 ? Context->ProcessorCount
                                     : Context->Firmware.main_cpu_count,
        &Allowed);
    if (TargetResult == NTASI_AIC_TARGET_OK && Allowed != 0) {
        ULONG BitIndex = 0;

        if (CurrentCpu < 32 && (Allowed & (UINT32_C(1) << CurrentCpu)) != 0) {
            TargetCpu = CurrentCpu;
        } else if (_BitScanForward(&BitIndex, Allowed)) {
            TargetCpu = BitIndex;
        }
    } else if (TargetResult == NTASI_AIC_TARGET_ERR_UNSUPPORTED &&
               !AllowFallback) {
        return STATUS_NOT_SUPPORTED;
    } else {
        TargetResult = ntasi_aic_target_resolve_single(
            (uint32_t)State->ProcessorTarget.Target,
            State->ProcessorTarget.u.LogicalCluster.ClusterId,
            State->ProcessorTarget.u.LogicalCluster.ClusterMask,
            Present, CurrentCpu,
            Context->ProcessorCount != 0 ? Context->ProcessorCount
                                         : Context->Firmware.main_cpu_count,
            &TargetCpu);
        if (TargetResult == NTASI_AIC_TARGET_ERR_UNSUPPORTED &&
            !AllowFallback) {
            return STATUS_NOT_SUPPORTED;
        }
        if (TargetResult != NTASI_AIC_TARGET_OK) {
            TargetCpu = NTASI_AIC_NO_TARGET_CPU;
        }
    }
    if ((TargetCpu >= Context->Firmware.main_cpu_count || TargetCpu >= 32) &&
        AllowFallback) {
        ULONG BitIndex = 0;

        if (CurrentCpu < Context->Firmware.main_cpu_count && CurrentCpu < 32) {
            TargetCpu = CurrentCpu;
        } else if (_BitScanForward(&BitIndex, Present) &&
                   BitIndex < Context->Firmware.main_cpu_count) {
            TargetCpu = BitIndex;
        } else {
            TargetCpu = 0;
        }
    }
    if (TargetCpu >= Context->Firmware.main_cpu_count || TargetCpu >= 32) {
        return STATUS_INVALID_PARAMETER;
    }
    *TargetCpuOut = TargetCpu;
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiWriteExplicitTargetCpu(PNTASI_AIC_CONTEXT Context,
                            ULONG FlatIrq,
                            ULONG TargetCpu)
{
    uint64_t Address;
    volatile ULONG *TargetRegister;

    if (Context == NULL || TargetCpu >= Context->Firmware.main_cpu_count ||
        TargetCpu >= 32 ||
        ntasi_aic_native_target_address(&Context->Layout, FlatIrq,
                                        &Address) != NTASI_AIC_NATIVE_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    TargetRegister = NtasiMmio32(Context, Address);
    if (TargetRegister == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    WRITE_REGISTER_ULONG(TargetRegister, UINT32_C(1) << TargetCpu);
    return STATUS_SUCCESS;
}

static VOID
NtasiCaptureCarrierLineState(PNTASI_AIC_CONTEXT Context,
                             INTERRUPT_LINE *Line,
                             INTERRUPT_LINE_STATE *State)
{
    ULONG FlatIrq;
    ULONG TargetCpu = NTASI_AIC_NO_TARGET_CPU;
    ULONG Priority;
    BOOLEAN Enabled;

    if (Context == NULL || Line == NULL || State == NULL || Line->Line < 0) {
        return;
    }
    FlatIrq = (ULONG)Line->Line;
    if (FlatIrq < NTASI_AIC_FIRST_STANDARD_LINE) {
        return;
    }
    /*
     * FlatIrq here is still Windows' published GSIV (the carrier's own
     * SetLineState hooked below). Translate to the physical AIC line before
     * validating or indexing Enabled[]/LinePriority[]/TargetCpu[] so replay
     * (NtasiReplayCarrierLineStates, which walks physical AIC line numbers)
     * later finds this bookkeeping under the correct index. With an empty
     * alias table this is an identity no-op.
     */
    FlatIrq = ntasi_aic_native_translate_published_to_physical(
        &Context->Layout, FlatIrq);
    if (!NtasiLineIsValid(Context, FlatIrq)) {
        return;
    }

    Enabled = (State->Flags & NTASI_LINE_STATE_ENABLED) != 0;
    if (Enabled && Context->Layout.has_explicit_target) {
        if (!NT_SUCCESS(NtasiResolveExplicitTargetCpu(
                Context, State, TRUE, &TargetCpu))) {
            TargetCpu = NTASI_AIC_NO_TARGET_CPU;
        }
    }
    Priority = State->Priority > 15 ? 15 : State->Priority;
    Context->LinePriority[FlatIrq] = (UCHAR)Priority;
    Context->TargetCpu[FlatIrq] = (UCHAR)TargetCpu;
    /*
     * TargetCpu is meaningful only for AIC1's TARGET_CPU register and its
     * priority admission rule. AIC2/AIC3 retain the explicit no-target
     * sentinel and use the full admissible set below; that set is the only
     * thing that tells the accept path whether the CPU hardware chose can
     * actually run this vector's ISR.
     */
    NtasiRecordLineTarget(Context, FlatIrq, State, Enabled);
    NtasiRememberLineState(Context, FlatIrq, Enabled);
    Context->CarrierLineStateCaptured = TRUE;
    KeMemoryBarrier();
    /*
     * Capturing is not enough once the AIC is the live controller.
     *
     * A device whose GSIV lands inside the carrier GIC's registered range
     * [32, 1024) is dispatched by Windows to the *carrier* controller, so it
     * arrives here rather than in AppleAicSetLineState -- and that is the
     * normal case for anything published through a CSRT alias, whose whole
     * purpose is to hand out a GSIV the PnP arbiter accepts.  xHCI is exactly
     * that: published as GSIV 37, aliased to physical AIC line 1274.
     *
     * Before the handoff this bookkeeping is enough, because
     * NtasiReplayCarrierLineStates walks it and programs the masks when the
     * AIC takes over.  After the handoff there is no replay left to run, so a
     * line captured here was recorded as enabled while its AIC mask stayed at
     * the reset value.  Observed on hardware: xHCI held IRQ 1274 asserted
     * (HW_STATE set, IMAN.IP=1, USBSTS.EINT=1) for the entire boot while
     * MASK_SET bit 26 stayed 1, so USBHUB3 never saw a completion, the device
     * enumerated as VID_0000&PID_0001, and boot ended in 0x7b.
     *
     * So apply the mask here too once we own the hardware, using the same
     * admission rule the native path uses.
     */
    if (Context->Initialized && Context->CarrierRemoved) {
        if (Enabled && Context->Layout.has_explicit_target) {
            (VOID)NtasiWriteExplicitTargetCpu(Context, FlatIrq, TargetCpu);
        }
        (VOID)NtasiProgramLineAdmission(Context, FlatIrq, TRUE, FALSE);
    }
    NTASI_QEMU_TRACE(UINT32_C(0xec000000) |
                     (Enabled ? UINT32_C(0x00800000) : 0) |
                     (((ULONG)State->TriggerMode & 1) << 22) |
                     ((Priority & 0xf) << 16) | (FlatIrq & 0xffff));
}

static VOID
NtasiRefreshCachedCarrierAliasStates(PNTASI_AIC_CONTEXT Context)
{
    ULONG Index;

    if (Context == NULL || !Context->Initialized ||
        !Context->CarrierRemoved || gNtasiCarrierStandardStates == NULL ||
        gNtasiCarrierStandardStateCount == 0) {
        return;
    }
    for (Index = 0; Index < Context->Layout.aliases.count; ++Index) {
        const struct ntasi_aic_native_alias *Alias =
            &Context->Layout.aliases.entries[Index];
        INTERRUPT_LINE_STATE State;
        INTERRUPT_LINE Line;
        ULONG StateIndex;
        BOOLEAN CachedEnabled;

        if (Alias->published_gsiv <
            NTASI_NT_26200_CARRIER_STANDARD_MIN) {
            continue;
        }
        StateIndex = Alias->published_gsiv -
                     NTASI_NT_26200_CARRIER_STANDARD_MIN;
        if (StateIndex >= gNtasiCarrierStandardStateCount ||
            !NtasiLineIsValid(Context, Alias->physical_irq)) {
            continue;
        }
        RtlCopyMemory(
            &State,
            (const VOID *)&gNtasiCarrierStandardStates[StateIndex],
            sizeof(State));
        KeMemoryBarrier();
        CachedEnabled = (State.Flags & NTASI_LINE_STATE_ENABLED) != 0;
        if (CachedEnabled ==
            NtasiLineIsEnabled(Context, Alias->physical_irq)) {
            continue;
        }
        Line.UnitId = NTASI_AIC_UNIT_ID;
        Line.Line = (LONG)Alias->published_gsiv;
        NtasiCaptureCarrierLineState(Context, &Line, &State);
    }
}

static NTSTATUS
AppleAicCarrierSetLineState(PVOID InternalData, INTERRUPT_LINE *Line,
                             INTERRUPT_LINE_STATE *State)
{
    PNTASI_AIC_CONTEXT Context = &gAic;
    NTASI_SET_LINE_STATE SetLineState = (NTASI_SET_LINE_STATE)(ULONG_PTR)
        Context->CarrierSetLineState;
    NTSTATUS Status;

    if (SetLineState == NULL || SetLineState == AppleAicCarrierSetLineState) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Status = SetLineState(InternalData, Line, State);
    if (NT_SUCCESS(Status)) {
        NtasiCaptureCarrierLineState(Context, Line, State);
        /*
         * First moment at which the parked carrier can actually be converted.
         * Windows only calls a carrier line into a state after the GICv3
         * owner's InitializeIoUnit has published its ranges, which is exactly
         * what the boot processor's local-unit callback was missing. The
         * PSCI CPU_ON wrapper cannot be relied on to get here: the HAL wants
         * a live controller long before Windows starts a second processor,
         * and a machine that starts none never runs that wrapper at all.
         *
         * Attempt it here with IRQ/FIQ masked, exactly as the PSCI wrapper
         * does, and swallow a refusal: the carrier's own line state was
         * applied successfully and must be reported that way. HandoffStarted
         * makes this attempt terminal, so a refusal is not retried on every
         * subsequent line.
         */
        if (Context->DeferredCarrierHandoff &&
            Context->HandoffStarted == 0 &&
            InterlockedCompareExchange(&Context->HandoffAttemptActive,
                                       1, 0) == 0) {
            ULONGLONG SavedDaif = _ReadStatusReg(NTASI_ARM64_DAIF);

            _WriteStatusReg(NTASI_ARM64_DAIF,
                            SavedDaif | NTASI_DAIF_IRQ_FIQ_MASK);
            _InstructionSynchronizationBarrier();
            (void)NtasiTryFinishDeferredGicHandoff(Context);
            _WriteStatusReg(NTASI_ARM64_DAIF, SavedDaif);
            _InstructionSynchronizationBarrier();
            InterlockedExchange(&Context->HandoffAttemptActive, 0);
        }
    }
    return Status;
}

static ULONG NtasiRegisteredU32(PVOID Record, ULONG Offset);

static NTSTATUS
NtasiGraftHighStandardLines(PNTASI_AIC_CONTEXT Context,
                            PLIST_ENTRY Ours,
                            PLIST_ENTRY Carrier)
{
    PLIST_ENTRY AicHead;
    PLIST_ENTRY CarrierHead;
    PLIST_ENTRY Line;
    PLIST_ENTRY AicHardware[NTASI_AIC2_T6020_LINE_RANGE_COUNT] = {0};
    PLIST_ENTRY CarrierStandard = NULL;
    PVOID StateFirst[NTASI_AIC2_T6020_LINE_RANGE_COUNT] = {0};
    PVOID StateEnd[NTASI_AIC2_T6020_LINE_RANGE_COUNT] = {0};
    struct ntasi_aic2_hal_line_range
        Initial[NTASI_AIC2_T6020_LINE_RANGE_COUNT];
    struct ntasi_aic2_hal_line_range
        Mature[NTASI_AIC2_T6020_LINE_RANGE_COUNT];
    ULONG HardwareCount;
    ULONG ProcessorLocalCount = 0;
    ULONG SoftwareLocalCount = 0;
    ULONG Index;
    ULONG HighMin;
    BOOLEAN HasMsi;

    if (Context == NULL || Ours == NULL || Carrier == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    HasMsi = NtasiHasT6020MsiBank(Context);
    if (HasMsi) {
        if (NtasiBuildInitialMsiLinePartition(
                Context, NTASI_AIC_REGISTRATION_UNIT_ID, Initial,
                NTASI_AIC2_T6020_LINE_RANGE_COUNT) != 0) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        HardwareCount = NTASI_AIC2_T6020_LINE_RANGE_COUNT;
    } else {
        RtlZeroMemory(&Initial[0], sizeof(Initial[0]));
        Initial[0].controller_id = NTASI_AIC_REGISTRATION_UNIT_ID;
        Initial[0].min_line = NTASI_AIC_FIRST_STANDARD_LINE;
        Initial[0].max_line = Context->Layout.nr_irq;
        Initial[0].type = NTASI_AIC2_HAL_LINE_STANDARD_PIN;
        Initial[0].subtype = NTASI_AIC2_HAL_LINE_SUBTYPE_NONE;
        Initial[0].controller_id_for_output =
            NTASI_AIC_REGISTRATION_UNIT_ID;
        Initial[0].gsi_base = NTASI_AIC_FIRST_STANDARD_LINE;
        HardwareCount = 1;
    }
    AicHead = (PLIST_ENTRY)((UCHAR *)Ours +
                            NTASI_REGISTERED_LINE_LIST_OFFSET);
    CarrierHead = (PLIST_ENTRY)((UCHAR *)Carrier +
                                NTASI_REGISTERED_LINE_LIST_OFFSET);
    for (Line = AicHead->Flink; Line != AicHead; Line = Line->Flink) {
        ULONG Type;

        if (Line == NULL || Line->Flink == NULL || Line->Blink == NULL ||
            Line->Flink->Blink != Line || Line->Blink->Flink != Line) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Type = NtasiRegisteredU32(Line, NTASI_REGISTERED_LINE_TYPE_OFFSET);
        if (Type == InterruptLineStandardPin || Type == InterruptLineMsi) {
            BOOLEAN Matched = FALSE;

            for (Index = 0; Index < HardwareCount; ++Index) {
                if (Type == Initial[Index].type &&
                    NtasiRegisteredU32(
                        Line, NTASI_REGISTERED_LINE_MIN_OFFSET) ==
                        Initial[Index].min_line &&
                    NtasiRegisteredU32(
                        Line, NTASI_REGISTERED_LINE_MAX_OFFSET) ==
                        Initial[Index].max_line &&
                    NtasiRegisteredU32(
                        Line, NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) ==
                        Initial[Index].gsi_base) {
                    if (AicHardware[Index] != NULL) {
                        return STATUS_DEVICE_CONFIGURATION_ERROR;
                    }
                    AicHardware[Index] = Line;
                    Matched = TRUE;
                    break;
                }
            }
            if (!Matched ||
                NtasiRegisteredU32(
                    Line, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
                    NTASI_AIC_REGISTRATION_UNIT_ID) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        } else if (Type == InterruptLineProcessorLocal) {
            ProcessorLocalCount += 1;
        } else if (Type == InterruptLineSoftwareOnlyProcessorLocal) {
            SoftwareLocalCount += 1;
        } else {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (ProcessorLocalCount != 1 || SoftwareLocalCount != 1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (Index = 0; Index < HardwareCount; ++Index) {
        if (AicHardware[Index] == NULL) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    for (Line = CarrierHead->Flink; Line != CarrierHead;
         Line = Line->Flink) {
        ULONG Type;

        if (Line == NULL || Line->Flink == NULL || Line->Blink == NULL ||
            Line->Flink->Blink != Line || Line->Blink->Flink != Line) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Type = NtasiRegisteredU32(Line, NTASI_REGISTERED_LINE_TYPE_OFFSET);
        if (HasMsi && Type == InterruptLineMsi) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (Type == InterruptLineStandardPin) {
            if (CarrierStandard != NULL) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            CarrierStandard = Line;
        }
    }
    if (CarrierStandard == NULL ||
        NtasiRegisteredU32(
            CarrierStandard, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
            NTASI_AIC_UNIT_ID ||
        NtasiRegisteredU32(CarrierStandard,
                           NTASI_REGISTERED_LINE_MIN_OFFSET) !=
            NTASI_NT_26200_CARRIER_STANDARD_MIN ||
        NtasiRegisteredU32(CarrierStandard,
                           NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) !=
            NTASI_NT_26200_CARRIER_STANDARD_MIN) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    {
        uint32_t ExpectedCarrierMax = NTASI_AIC2_T6020_CARRIER_MAX;

        if (HasMsi) {
            (VOID)NtasiQueryMsiBankProfile(
                Context, NULL, NULL, NULL, &ExpectedCarrierMax);
        }
        HighMin = NtasiRegisteredU32(
            CarrierStandard, NTASI_REGISTERED_LINE_MAX_OFFSET);
        if ((HighMin != NTASI_NT_26200_QEMU_STANDARD_MAX &&
             HighMin != NTASI_NT_26200_T8103_STANDARD_MAX &&
             HighMin != NTASI_NT_26200_HARDWARE_STANDARD_MAX) ||
            (HasMsi &&
             (HighMin >= Context->Layout.nr_irq ||
              HighMin != ExpectedCarrierMax))) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (!HasMsi && HighMin >= Context->Layout.nr_irq) {
        /*
         * AIC1 (e.g. T8103, nr_irq == 896) fits entirely inside Unit 0's
         * mature carrier standard range [32, 1024). Unlink the overlapping
         * registration standard record from Ours without grafting an empty
         * tail onto Carrier, leaving Ours with only its two local-line
         * records for NtasiFinishDeferredGicHandoff.
         */
        PLIST_ENTRY Hardware = AicHardware[0];

        Hardware->Blink->Flink = Hardware->Flink;
        Hardware->Flink->Blink = Hardware->Blink;
        Hardware->Flink = Hardware;
        Hardware->Blink = Hardware;
        KeMemoryBarrier();
        return STATUS_SUCCESS;
    }
    RtlCopyMemory(Mature, Initial,
                  (SIZE_T)HardwareCount * sizeof(Mature[0]));
    if (HasMsi) {
        if (NtasiGraftMsiLinePartition(
                Context, Mature, HardwareCount, HighMin,
                NTASI_AIC_UNIT_ID) != 0) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    } else {
        if (HighMin < Mature[0].min_line || HighMin >= Mature[0].max_line) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Mature[0].controller_id = NTASI_AIC_UNIT_ID;
        Mature[0].min_line = HighMin;
        Mature[0].gsi_base = HighMin;
    }
    for (Index = 0; Index < HardwareCount; ++Index) {
        SIZE_T ExpectedBytes =
            (SIZE_T)(Initial[Index].max_line - Initial[Index].min_line) *
            NTASI_REGISTERED_LINE_STATE_SIZE;

        StateFirst[Index] = NtasiRegisteredPointer(
            AicHardware[Index], NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET);
        StateEnd[Index] = NtasiRegisteredPointer(
            AicHardware[Index], NTASI_REGISTERED_LINE_STATE_END_OFFSET);
        if (StateFirst[Index] == NULL || StateEnd[Index] == NULL ||
            (ULONG_PTR)StateEnd[Index] < (ULONG_PTR)StateFirst[Index] ||
            (SIZE_T)((ULONG_PTR)StateEnd[Index] -
                     (ULONG_PTR)StateFirst[Index]) != ExpectedBytes) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (HighMin < Initial[0].min_line ||
        HighMin >= Initial[0].max_line) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * Unit 0 already owns its platform-specific mature standard range. Move
     * every non-overlapping AIC hardware record onto it before Windows freezes
     * its interrupt-resource arbiter.  T6020 moves [1024,1672), the separate
     * V2m MSI bank [1672,1704), and [1704,1961); J316s/QEMU keeps its original
     * single high-standard-tail behavior. Advancing only the first standard
     * record's state-array base retains HalpInterruptRegisterLine's allocation
     * without inventing or widening line state.
     */
    for (Index = 0; Index < HardwareCount; ++Index) {
        PLIST_ENTRY Hardware = AicHardware[Index];

        Hardware->Blink->Flink = Hardware->Flink;
        Hardware->Flink->Blink = Hardware->Blink;
        if (Index == 0) {
            SIZE_T SkippedStateBytes =
                (SIZE_T)(HighMin - Initial[0].min_line) *
                NTASI_REGISTERED_LINE_STATE_SIZE;

            *(PVOID *)((UCHAR *)Hardware +
                       NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET) =
                (PVOID)((UCHAR *)StateFirst[0] + SkippedStateBytes);
        }
        *(volatile ULONG *)((UCHAR *)Hardware +
                            NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) =
            NTASI_AIC_UNIT_ID;
        *(volatile ULONG *)((UCHAR *)Hardware +
                            NTASI_REGISTERED_LINE_MIN_OFFSET) =
            Mature[Index].min_line;
        *(volatile ULONG *)((UCHAR *)Hardware +
                            NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) =
            Mature[Index].gsi_base;
        Hardware->Flink = CarrierHead;
        Hardware->Blink = CarrierHead->Blink;
        CarrierHead->Blink->Flink = Hardware;
        CarrierHead->Blink = Hardware;
    }
    KeMemoryBarrier();
    for (Index = 0; Index < HardwareCount; ++Index) {
        PVOID MatureStateFirst = NtasiRegisteredPointer(
            AicHardware[Index], NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET);
        SIZE_T ExpectedBytes =
            (SIZE_T)(Mature[Index].max_line - Mature[Index].min_line) *
            NTASI_REGISTERED_LINE_STATE_SIZE;

        if (NtasiRegisteredU32(
                AicHardware[Index],
                NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
                NTASI_AIC_UNIT_ID ||
            NtasiRegisteredU32(
                AicHardware[Index], NTASI_REGISTERED_LINE_MIN_OFFSET) !=
                Mature[Index].min_line ||
            NtasiRegisteredU32(
                AicHardware[Index], NTASI_REGISTERED_LINE_MAX_OFFSET) !=
                Mature[Index].max_line ||
            NtasiRegisteredU32(
                AicHardware[Index], NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) !=
                Mature[Index].gsi_base ||
            NtasiRegisteredU32(
                AicHardware[Index], NTASI_REGISTERED_LINE_TYPE_OFFSET) !=
                Mature[Index].type ||
            MatureStateFirst == NULL ||
            (ULONG_PTR)StateEnd[Index] < (ULONG_PTR)MatureStateFirst ||
            (SIZE_T)((ULONG_PTR)StateEnd[Index] -
                     (ULONG_PTR)MatureStateFirst) != ExpectedBytes) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiParkAicController(PNTASI_AIC_CONTEXT Context, PVOID CarrierInternalData)
{
    const NTASI_KERNEL_IDENTITY *Identity = gPinnedKernelIdentity;
    PLIST_ENTRY Ours;
    PLIST_ENTRY Carrier;
    PLIST_ENTRY Head;
    PLIST_ENTRY Previous;
    PLIST_ENTRY Next;
    NTASI_SET_LINE_STATE *CarrierSetLineStateSlot;

    if (Context == NULL || Identity == NULL || CarrierInternalData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    Ours = (PLIST_ENTRY)Context->LookupController(
        NTASI_AIC_REGISTRATION_UNIT_ID);
    Carrier = (PLIST_ENTRY)Context->LookupController(NTASI_AIC_UNIT_ID);
    Head = Ours != NULL
        ? (Ours->Flink != Carrier ? Ours->Flink : Ours->Blink)
        : NULL;
    NTASI_QEMU_TRACE(UINT32_C(0xdc000000) |
                     (Ours != NULL ? UINT32_C(1) : 0) |
                     (Carrier != NULL ? UINT32_C(2) : 0) |
                     (Head != NULL ? UINT32_C(4) : 0));
    NTASI_QEMU_TRACE(UINT32_C(0xdc100000) |
                     ((ULONG)*Context->ControllerCount & UINT32_C(0xffff)));
    if (Ours != NULL && Carrier != NULL && Head != NULL) {
        ULONG Relations = 0;

        Relations |= Head->Flink == Ours ? UINT32_C(1) : 0;
        Relations |= Head->Flink == Carrier ? UINT32_C(2) : 0;
        Relations |= Head->Blink == Ours ? UINT32_C(4) : 0;
        Relations |= Head->Blink == Carrier ? UINT32_C(8) : 0;
        Relations |= Ours->Flink == Head ? UINT32_C(0x10) : 0;
        Relations |= Ours->Flink == Carrier ? UINT32_C(0x20) : 0;
        Relations |= Ours->Blink == Head ? UINT32_C(0x40) : 0;
        Relations |= Ours->Blink == Carrier ? UINT32_C(0x80) : 0;
        Relations |= Carrier->Flink == Head ? UINT32_C(0x100) : 0;
        Relations |= Carrier->Flink == Ours ? UINT32_C(0x200) : 0;
        Relations |= Carrier->Blink == Head ? UINT32_C(0x400) : 0;
        Relations |= Carrier->Blink == Ours ? UINT32_C(0x800) : 0;
        NTASI_QEMU_TRACE(UINT32_C(0xdc200000) | Relations);
        NTASI_QEMU_TRACE(
            UINT32_C(0xdc300000) |
            (NtasiRegisteredPointer(
                 Ours, NTASI_REGISTERED_INTERNAL_DATA_OFFSET) == Context
                 ? UINT32_C(1)
                 : 0) |
            (NtasiRegisteredInitializeIo(Ours) == AppleAicInitializeIoUnit
                 ? UINT32_C(2)
                 : 0) |
            (NtasiRegisteredInitializeLocal(Carrier) ==
                     AppleAicDelayedGicInitializeLocalUnit
                 ? UINT32_C(4)
                 : 0) |
            (NtasiRegisteredPointer(
                 Carrier, NTASI_REGISTERED_INTERNAL_DATA_OFFSET) ==
                     CarrierInternalData
                 ? UINT32_C(8)
                 : 0));
        NTASI_QEMU_TRACE(
            UINT32_C(0xdc400000) |
            NtasiRegisteredU32(Carrier,
                               NTASI_REGISTERED_KNOWN_TYPE_OFFSET));
    }
    if (Ours == NULL || Carrier == NULL || Ours == Carrier || Head == NULL ||
        Head == Ours || Head == Carrier ||
        (Head->Flink != Ours && Head->Flink != Carrier) ||
        (Head->Blink != Ours && Head->Blink != Carrier) ||
        (Ours->Flink != Head && Ours->Flink != Carrier) ||
        (Ours->Blink != Head && Ours->Blink != Carrier) ||
        (Carrier->Flink != Head && Carrier->Flink != Ours) ||
        (Carrier->Blink != Head && Carrier->Blink != Ours) ||
        NtasiRegisteredPointer(Ours,
                               NTASI_REGISTERED_INTERNAL_DATA_OFFSET) !=
            Context ||
        NtasiRegisteredInitializeIo(Ours) != AppleAicInitializeIoUnit ||
        NtasiRegisteredInitializeLocal(Carrier) !=
            AppleAicDelayedGicInitializeLocalUnit ||
        NtasiRegisteredSetLineState(Carrier) == NULL ||
        (Context->GicLineHookInstalled &&
         NtasiRegisteredSetLineState(Carrier) !=
             AppleAicCarrierSetLineState) ||
        Context->CarrierSetLineState == NULL ||
        NtasiRegisteredPointer(Carrier,
                               NTASI_REGISTERED_INTERNAL_DATA_OFFSET) !=
            CarrierInternalData ||
        NtasiRegisteredU32(Carrier, NTASI_REGISTERED_KNOWN_TYPE_OFFSET) !=
            InterruptControllerGicV3 ||
        *Context->ControllerCount != 2) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * Keep the carrier fully operational while Windows materializes its fixed
     * interrupt routing, but observe each successful state change.  Windows
     * does not replay those states when the mature Unit-0 record is converted
     * to AIC later, so this is the only lossless handoff boundary.
     */
    CarrierSetLineStateSlot =
        (NTASI_SET_LINE_STATE *)((UCHAR *)Carrier +
                                 NTASI_REGISTERED_SET_LINE_STATE_OFFSET);
    if (*CarrierSetLineStateSlot != AppleAicCarrierSetLineState) {
        Context->CarrierSetLineState =
            (PVOID)(ULONG_PTR)*CarrierSetLineStateSlot;
        KeMemoryBarrier();
        *CarrierSetLineStateSlot = AppleAicCarrierSetLineState;
        KeMemoryBarrier();
        NTASI_QEMU_TRACE(UINT32_C(0xed000001));
    } else {
        NTSTATUS Status = NtasiSetGicLineHook(Context, FALSE);

        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        NTASI_QEMU_TRACE(UINT32_C(0xed000002));
    }
    if (NtasiRegisteredSetLineState(Carrier) !=
        AppleAicCarrierSetLineState) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Previous = Ours->Blink;
    Next = Ours->Flink;
    Previous->Flink = Next;
    Next->Blink = Previous;
    Ours->Flink = Ours;
    Ours->Blink = Ours;
    KeMemoryBarrier();
    if (InterlockedDecrement(Context->ControllerCount) != 1 ||
        Context->LookupController(NTASI_AIC_UNIT_ID) != Carrier ||
        Context->LookupController(NTASI_AIC_REGISTRATION_UNIT_ID) != NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->CarrierInternalData = CarrierInternalData;
    Context->CarrierInitializeLocalUnit =
        (PVOID)(ULONG_PTR)(Context->KernelBase +
                          Identity->Gic3InitializeLocalRva);
    Context->DeferredOurs = Ours;
    Context->DeferredCarrier = Carrier;
    Context->DeferredListHead = Head;
    Context->DeferredCarrierHandoff = TRUE;
    NTASI_QEMU_TRACE(UINT32_C(0xdb000001));
    return STATUS_SUCCESS;
}

/*
 * Read-only maturity test for the parked GIC carrier.
 *
 * The carrier owns no standard-pin line range while the boot processor's
 * local-unit callback is running: the GICv3 owner publishes that range from
 * its own InitializeIoUnit, which the HAL calls only after every
 * InitializeLocalUnit has returned. Both NtasiGraftHighStandardLines() and
 * NtasiFinishDeferredGicHandoff() require it, so a conversion attempted before
 * it exists can only be refused -- and that refusal is fatal to HAL
 * initialization. Testing for it first turns "too early" into a retry rather
 * than a bugcheck, and this predicate mutates nothing.
 */
static ULONG NtasiRegisteredU32(PVOID Record, ULONG Offset);

static BOOLEAN NtasiCarrierHandoffReady(PNTASI_AIC_CONTEXT Context)
{
    PLIST_ENTRY Carrier;
    PLIST_ENTRY LineHead;
    PLIST_ENTRY Line;
    PLIST_ENTRY Standard = NULL;
    ULONG Walked = 0;
    ULONG Max;

    if (Context == NULL || !Context->DeferredCarrierHandoff ||
        Context->DeferredCarrier == NULL || Context->DeferredOurs == NULL) {
        return FALSE;
    }
    Carrier = (PLIST_ENTRY)Context->DeferredCarrier;
    LineHead = (PLIST_ENTRY)((UCHAR *)Carrier +
                             NTASI_REGISTERED_LINE_LIST_OFFSET);
    for (Line = LineHead->Flink; Line != LineHead; Line = Line->Flink) {
        if (Line == NULL || Line->Flink == NULL || Line->Blink == NULL ||
            Line->Flink->Blink != Line || Line->Blink->Flink != Line ||
            ++Walked > NTASI_AIC_MAX_FLAT_IRQS) {
            return FALSE;
        }
        if (NtasiRegisteredU32(Line, NTASI_REGISTERED_LINE_TYPE_OFFSET) ==
                InterruptLineStandardPin &&
            NtasiRegisteredU32(Line, NTASI_REGISTERED_LINE_MIN_OFFSET) ==
                NTASI_NT_26200_CARRIER_STANDARD_MIN) {
            if (Standard != NULL) {
                return FALSE;
            }
            Standard = Line;
        }
    }
    if (Standard == NULL ||
        NtasiRegisteredU32(
            Standard, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
            NTASI_AIC_UNIT_ID ||
        NtasiRegisteredU32(
            Standard, NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) !=
            NTASI_NT_26200_CARRIER_STANDARD_MIN) {
        return FALSE;
    }
    Max = NtasiRegisteredU32(Standard, NTASI_REGISTERED_LINE_MAX_OFFSET);
    if ((Max != NTASI_NT_26200_QEMU_STANDARD_MAX &&
         Max != NTASI_NT_26200_T8103_STANDARD_MAX &&
         Max != NTASI_NT_26200_HARDWARE_STANDARD_MAX) ||
        (NtasiHasT6020MsiBank(Context) && Max >= Context->Layout.nr_irq)) {
        return FALSE;
    }
    return TRUE;
}

static NTSTATUS NtasiFinishDeferredGicHandoff(PNTASI_AIC_CONTEXT Context)
{
    const NTASI_KERNEL_IDENTITY *Identity = gPinnedKernelIdentity;
    PLIST_ENTRY Ours = (PLIST_ENTRY)Context->DeferredOurs;
    PLIST_ENTRY Carrier = (PLIST_ENTRY)Context->DeferredCarrier;
    PLIST_ENTRY Head = (PLIST_ENTRY)Context->DeferredListHead;
    PLIST_ENTRY CarrierLineHead;
    PLIST_ENTRY LineHead;
    PLIST_ENTRY Line;
    PLIST_ENTRY NextLine;
    PVOID volatile *SelectedController = NULL;
    PVOID volatile *SelectedIpiLines = NULL;
    PVOID CachedIpiLines;
    PVOID CarrierStandardLines = NULL;
    PVOID AicHardwareLines[NTASI_AIC2_T6020_LINE_RANGE_COUNT] = {0};
    PVOID AicIpiLines = NULL;
    struct ntasi_aic2_hal_line_range
        ExpectedHardware[NTASI_AIC2_T6020_LINE_RANGE_COUNT];
    ULONG HardwareCount;
    ULONG HighMin;
    ULONG LineCount;
    ULONG MovedLineCount = 0;
    ULONG Index;
    PVOID CarrierStateFirst;
    PVOID CarrierStateEnd;
    BOOLEAN HasMsi;

    /*
     * In dynamic mode the two selected-controller slots are still unknown at
     * this point: they can only be found from the live pointers they hold, and
     * the carrier record does not exist until now. Resolve them before either
     * slot address is formed.
     */
    if (Identity == NULL || !Context->DeferredCarrierHandoff ||
        Carrier == NULL) {
        NTASI_MARK(NTASI_STEP_FIN_PRECOND);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (gDynamicKernelResolved) {
        NTSTATUS SlotStatus =
            NtasiResolveDynamicSlotsFromCarrier(Context, Carrier);

        if (!NT_SUCCESS(SlotStatus)) {
            NTASI_MARK(NTASI_STEP_FIN_DYNSLOT);
            return SlotStatus;
        }
    }
    if (Identity->InterruptControllerRva == 0u ||
        Identity->InterruptIpiLinesRva == 0u) {
        NTASI_MARK(NTASI_STEP_FIN_SLOTRVA);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    SelectedController = (PVOID volatile *)(Context->KernelBase +
                                            Identity->InterruptControllerRva);
    SelectedIpiLines = (PVOID volatile *)(Context->KernelBase +
                                          Identity->InterruptIpiLinesRva);

    if (Ours == NULL ||
        Ours == Carrier || Head == NULL || Head == Ours || Head == Carrier ||
        Head->Flink != Carrier || Head->Blink != Carrier ||
        Carrier->Flink != Head || Carrier->Blink != Head ||
        Ours->Flink != Ours || Ours->Blink != Ours ||
        NtasiRegisteredPointer(Ours,
                               NTASI_REGISTERED_INTERNAL_DATA_OFFSET) !=
            Context ||
        NtasiRegisteredInitializeIo(Ours) != AppleAicInitializeIoUnit ||
        (NtasiRegisteredU32(Ours, NTASI_REGISTERED_CAPABILITIES_OFFSET) &
         NTASI_INTERRUPT_CAP_GENERATE_MESSAGE) != 0 ||
        NtasiRegisteredU32(Carrier, NTASI_REGISTERED_KNOWN_TYPE_OFFSET) !=
            InterruptControllerGicV3 ||
        NtasiRegisteredSetLineState(Carrier) !=
            AppleAicCarrierSetLineState ||
        *SelectedController != Carrier ||
        *Context->ControllerCount != 1) {
        NTASI_MARK(NTASI_STEP_FIN_TOPOLOGY);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    CarrierLineHead = (PLIST_ENTRY)((UCHAR *)Carrier +
                                    NTASI_REGISTERED_LINE_LIST_OFFSET);
    HasMsi = NtasiHasT6020MsiBank(Context);
    for (Line = CarrierLineHead->Flink; Line != CarrierLineHead;
         Line = Line->Flink) {
        if (Line == NULL || Line->Flink == NULL || Line->Blink == NULL ||
            Line->Flink->Blink != Line || Line->Blink->Flink != Line) {
            NTASI_MARK(NTASI_STEP_FIN_CARRIER_LINE);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (NtasiRegisteredU32(Line, NTASI_REGISTERED_LINE_TYPE_OFFSET) ==
            InterruptLineStandardPin &&
            NtasiRegisteredU32(Line, NTASI_REGISTERED_LINE_MIN_OFFSET) ==
                NTASI_NT_26200_CARRIER_STANDARD_MIN) {
            if (CarrierStandardLines != NULL) {
                NTASI_MARK(NTASI_STEP_FIN_CARRIER_LINE);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            CarrierStandardLines = Line;
        }
    }
    if (CarrierStandardLines == NULL ||
        NtasiRegisteredU32(
            CarrierStandardLines,
            NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) != NTASI_AIC_UNIT_ID ||
        NtasiRegisteredU32(
            CarrierStandardLines, NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) !=
            NTASI_NT_26200_CARRIER_STANDARD_MIN) {
        NTASI_MARK(NTASI_STEP_FIN_CARRIER_LINE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    {
        uint32_t ExpectedCarrierMax = NTASI_AIC2_T6020_CARRIER_MAX;

        if (HasMsi) {
            (VOID)NtasiQueryMsiBankProfile(
                Context, NULL, NULL, NULL, &ExpectedCarrierMax);
        }
        HighMin = NtasiRegisteredU32(
            CarrierStandardLines, NTASI_REGISTERED_LINE_MAX_OFFSET);
        if ((HighMin != NTASI_NT_26200_QEMU_STANDARD_MAX &&
             HighMin != NTASI_NT_26200_T8103_STANDARD_MAX &&
             HighMin != NTASI_NT_26200_HARDWARE_STANDARD_MAX) ||
            (HasMsi &&
             (HighMin >= Context->Layout.nr_irq ||
              HighMin != ExpectedCarrierMax))) {
            NTASI_MARK(NTASI_STEP_FIN_CARRIER_LINE);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    CarrierStateFirst = NtasiRegisteredPointer(
        CarrierStandardLines, NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET);
    CarrierStateEnd = NtasiRegisteredPointer(
        CarrierStandardLines, NTASI_REGISTERED_LINE_STATE_END_OFFSET);
    if (CarrierStateFirst == NULL || CarrierStateEnd == NULL ||
        (ULONG_PTR)CarrierStateEnd < (ULONG_PTR)CarrierStateFirst ||
        (ULONG_PTR)CarrierStateEnd - (ULONG_PTR)CarrierStateFirst !=
            (ULONG_PTR)(HighMin - NTASI_NT_26200_CARRIER_STANDARD_MIN) *
                sizeof(INTERRUPT_LINE_STATE)) {
        NTASI_MARK(NTASI_STEP_FIN_CARRIER_LINE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (HasMsi) {
        if (NtasiBuildInitialMsiLinePartition(
                Context, NTASI_AIC_REGISTRATION_UNIT_ID, ExpectedHardware,
                NTASI_AIC2_T6020_LINE_RANGE_COUNT) != 0 ||
            NtasiGraftMsiLinePartition(
                Context, ExpectedHardware, NTASI_AIC2_T6020_LINE_RANGE_COUNT,
                HighMin, NTASI_AIC_UNIT_ID) != 0) {
            NTASI_MARK(NTASI_STEP_FIN_HWLINES);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        HardwareCount = NTASI_AIC2_T6020_LINE_RANGE_COUNT;
    } else if (HighMin >= Context->Layout.nr_irq) {
        /* AIC1: all hardware pins fit within Unit 0's [32, HighMin) range. */
        HardwareCount = 0;
    } else {
        RtlZeroMemory(&ExpectedHardware[0], sizeof(ExpectedHardware[0]));
        ExpectedHardware[0].controller_id = NTASI_AIC_UNIT_ID;
        ExpectedHardware[0].min_line = HighMin;
        ExpectedHardware[0].max_line = Context->Layout.nr_irq;
        ExpectedHardware[0].type = NTASI_AIC2_HAL_LINE_STANDARD_PIN;
        ExpectedHardware[0].subtype = NTASI_AIC2_HAL_LINE_SUBTYPE_NONE;
        ExpectedHardware[0].controller_id_for_output =
            NTASI_AIC_REGISTRATION_UNIT_ID;
        ExpectedHardware[0].gsi_base = HighMin;
        HardwareCount = 1;
    }
    for (Line = CarrierLineHead->Flink; Line != CarrierLineHead;
         Line = Line->Flink) {
        ULONG Type = NtasiRegisteredU32(
            Line, NTASI_REGISTERED_LINE_TYPE_OFFSET);
        BOOLEAN Matched = FALSE;

        if (Line == CarrierStandardLines ||
            (Type != InterruptLineStandardPin && Type != InterruptLineMsi)) {
            continue;
        }
        for (Index = 0; Index < HardwareCount; ++Index) {
            if (Type == ExpectedHardware[Index].type &&
                NtasiRegisteredU32(
                    Line, NTASI_REGISTERED_LINE_MIN_OFFSET) ==
                    ExpectedHardware[Index].min_line &&
                NtasiRegisteredU32(
                    Line, NTASI_REGISTERED_LINE_MAX_OFFSET) ==
                    ExpectedHardware[Index].max_line &&
                NtasiRegisteredU32(
                    Line, NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) ==
                    ExpectedHardware[Index].gsi_base &&
                NtasiRegisteredU32(
                    Line, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) ==
                    NTASI_AIC_UNIT_ID) {
                if (AicHardwareLines[Index] != NULL) {
                    NTASI_MARK(NTASI_STEP_FIN_HWLINES);
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
                AicHardwareLines[Index] = Line;
                Matched = TRUE;
                break;
            }
        }
        if (!Matched) {
            NTASI_MARK(NTASI_STEP_FIN_HWLINES);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    for (Index = 0; Index < HardwareCount; ++Index) {
        if (AicHardwareLines[Index] == NULL) {
            NTASI_MARK(NTASI_STEP_FIN_HWLINES);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    LineHead = (PLIST_ENTRY)((UCHAR *)Ours +
                             NTASI_REGISTERED_LINE_LIST_OFFSET);
    CachedIpiLines = *SelectedIpiLines;
    LineCount = 0;
    for (Line = LineHead->Flink; Line != LineHead; Line = Line->Flink) {
        if (Line == NULL || Line->Flink == NULL || Line->Blink == NULL ||
            Line->Flink->Blink != Line || Line->Blink->Flink != Line ||
            NtasiRegisteredU32(
                Line, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
                NTASI_AIC_REGISTRATION_UNIT_ID ||
            ++LineCount > 8) {
            NTASI_MARK(NTASI_STEP_FIN_IPILINES);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (NtasiRegisteredU32(
                Line, NTASI_REGISTERED_LINE_TYPE_OFFSET) ==
                   InterruptLineSoftwareOnlyProcessorLocal) {
            if (AicIpiLines != NULL) {
                NTASI_MARK(NTASI_STEP_FIN_IPILINES);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            AicIpiLines = Line;
        }
    }
    if (LineCount != 2 || AicIpiLines == NULL ||
        CachedIpiLines == NULL ||
        CachedIpiLines == AicIpiLines ||
        NtasiRegisteredU32(
            CachedIpiLines, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
            NTASI_AIC_UNIT_ID ||
        NtasiRegisteredU32(CachedIpiLines,
                           NTASI_REGISTERED_LINE_MIN_OFFSET) !=
            NTASI_NT_26200_CARRIER_IPI_MIN ||
        (NtasiRegisteredU32(CachedIpiLines,
                            NTASI_REGISTERED_LINE_TYPE_OFFSET) !=
             InterruptLineSoftwareOnly &&
         NtasiRegisteredU32(CachedIpiLines,
                            NTASI_REGISTERED_LINE_TYPE_OFFSET) !=
             InterruptLineSoftwareOnlyProcessorLocal) ||
        NtasiRegisteredU32(CachedIpiLines,
                           NTASI_REGISTERED_LINE_MAX_OFFSET) <
            NTASI_AIC_IPI_LINE_COUNT ||
        NtasiRegisteredU32(AicIpiLines, NTASI_REGISTERED_LINE_MIN_OFFSET) !=
            NTASI_AIC_LINE_FAST_IPI ||
        NtasiRegisteredU32(AicIpiLines, NTASI_REGISTERED_LINE_MAX_OFFSET) !=
            NTASI_AIC_LINE_FAST_IPI + NTASI_AIC_IPI_LINE_COUNT) {
        NTASI_MARK(NTASI_STEP_FIN_IPILINES);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    /*
     * Windows has already materialized GIC-derived fixed-line/remap state by
     * the time the last AP completes.  Replacing the registered record loses
     * that mature state before boot-storage connects its interrupt.  Preserve
     * the Unit-0 record and standard-line descriptors as the Windows-facing
     * compatibility object, but replace every callback and its private data
     * atomically with AIC.  Thus no GIC callback can execute after handoff.
     *
     * The non-overlapping AIC hardware records were moved onto Unit 0 while
     * the controller was parked, before PnP froze its resource arbiters.  On
     * T6020 that includes both standard tails and the independent MSI bank.
     * Move only the Apple processor-local descriptor here.  Preserve the
     * carrier's mature software-only [0, 8) IPI descriptor and translate its
     * conventional line numbers at the AIC callback boundary.
     */
    /*
     * Past this point the registered lists are edited in place, so a later
     * refusal can no longer be retried or degraded. Record that boundary for
     * NtasiTryFinishDeferredGicHandoff().
     */
    Context->HandoffMutated = TRUE;
    KeMemoryBarrier();
    for (Line = LineHead->Flink; Line != LineHead; Line = NextLine) {
        ULONG Type = NtasiRegisteredU32(
            Line, NTASI_REGISTERED_LINE_TYPE_OFFSET);

        NextLine = Line->Flink;
        if (Type != InterruptLineProcessorLocal) {
            continue;
        }
        Line->Blink->Flink = Line->Flink;
        Line->Flink->Blink = Line->Blink;
        Line->Flink = CarrierLineHead;
        Line->Blink = CarrierLineHead->Blink;
        CarrierLineHead->Blink->Flink = Line;
        CarrierLineHead->Blink = Line;
        *(volatile ULONG *)((UCHAR *)Line +
                            NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) =
            NTASI_AIC_UNIT_ID;
        MovedLineCount += 1;
    }
    if (MovedLineCount != 1) {
        NTASI_MARK(NTASI_STEP_FIN_MOVE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (Index = 0; Index < HardwareCount; ++Index) {
        if (NtasiRegisteredU32(
                AicHardwareLines[Index],
                NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
            NTASI_AIC_UNIT_ID) {
            NTASI_MARK(NTASI_STEP_FIN_MOVE);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    RtlCopyMemory((UCHAR *)Carrier + NTASI_REGISTERED_FUNCTION_TABLE_OFFSET,
                  (UCHAR *)Ours + NTASI_REGISTERED_FUNCTION_TABLE_OFFSET,
                  sizeof(INTERRUPT_FUNCTION_TABLE));
    *(PVOID volatile *)((UCHAR *)Carrier +
                        NTASI_REGISTERED_INTERNAL_DATA_OFFSET) = Context;
    *(volatile ULONG *)((UCHAR *)Carrier +
                        NTASI_REGISTERED_CAPABILITIES_OFFSET) =
        NtasiRegisteredU32(Ours, NTASI_REGISTERED_CAPABILITIES_OFFSET) |
        NTASI_INTERRUPT_CAP_LINE_DISPATCH |
        NTASI_INTERRUPT_CAP_HAS_LOCAL_UNIT;
    *SelectedIpiLines = CachedIpiLines;
    {
        volatile INTERRUPT_LINE_STATE *IpiStates =
            (volatile INTERRUPT_LINE_STATE *)NtasiRegisteredPointer(
                CachedIpiLines, NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET);
        volatile INTERRUPT_LINE_STATE *IpiStatesEnd =
            (volatile INTERRUPT_LINE_STATE *)NtasiRegisteredPointer(
                CachedIpiLines, NTASI_REGISTERED_LINE_STATE_END_OFFSET);
        ULONG IpiMax = NtasiRegisteredU32(
            CachedIpiLines, NTASI_REGISTERED_LINE_MAX_OFFSET);
        ULONG IpiIndex;

        if (IpiStates != NULL && IpiStatesEnd > IpiStates) {
            for (IpiIndex = 0;
                 IpiIndex < NTASI_AIC_IPI_LINE_COUNT && IpiIndex < IpiMax &&
                 &IpiStates[IpiIndex] < IpiStatesEnd;
                 ++IpiIndex) {
                ULONG IpiPriority = IpiStates[IpiIndex].Priority;

                if (IpiPriority >= 1u && IpiPriority <= 15u) {
                    gNtasiIpiLinePriority[IpiIndex] = (UCHAR)IpiPriority;
                }
            }
        }
    }
    gNtasiCarrierStandardStates =
        (volatile INTERRUPT_LINE_STATE *)CarrierStateFirst;
    gNtasiCarrierStandardStateCount =
        HighMin - NTASI_NT_26200_CARRIER_STANDARD_MIN;
    Context->CarrierRemoved = TRUE;
    Context->DeferredCarrierHandoff = FALSE;
    KeMemoryBarrier();
    if (Context->LookupController(NTASI_AIC_UNIT_ID) != Carrier ||
        *SelectedController != Carrier ||
        NtasiRegisteredPointer(Carrier,
                               NTASI_REGISTERED_INTERNAL_DATA_OFFSET) !=
            Context ||
        NtasiRegisteredInitializeIo(Carrier) != AppleAicInitializeIoUnit ||
        (NtasiRegisteredU32(
             Carrier, NTASI_REGISTERED_CAPABILITIES_OFFSET) &
         NTASI_INTERRUPT_CAP_GENERATE_MESSAGE) != 0 ||
        *SelectedIpiLines != CachedIpiLines ||
        Context->LookupController(NTASI_AIC_REGISTRATION_UNIT_ID) != NULL) {
        NTASI_MARK(NTASI_STEP_FIN_VERIFY);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    NTASI_MARK(NTASI_STEP_CARRIER_REMOVED);
    return STATUS_SUCCESS;
}

/*
 * Put every byte of ntoskrnl we rewrote back the way we found it.
 *
 * The three code hooks (GIC local, GIC line, PSCI start) exist only to steer
 * processor bring-up. Once the deferred conversion has been ATTEMPTED --
 * accepted or refused -- every processor has already run through them and
 * nothing will call them again. Leaving them installed is what PatchGuard
 * bugchecks on: modifying a kernel function is exactly the class of
 * corruption 0x109 CRITICAL_STRUCTURE_CORRUPTION exists to catch, reported
 * with parameter 4 = 0x108.
 *
 * Measured on J414s 2026-08-18: three of the last four kernel minidumps were
 * 0x109 / p4 = 0x108, killing the session ~1-2 minutes after logon and
 * truncating every long-running measurement on the machine. The success path
 * below already removed the local hook; the Degrade path removed nothing, so
 * a refused conversion left ntoskrnl permanently patched and the machine on a
 * timer to its own bugcheck.
 *
 * `bcdedit /debug on` does NOT paper over this. It is already set here
 * (with testsigning and nointegritychecks) and PatchGuard still fires -- the
 * flag only disarms PG when a debugger is genuinely ATTACHED. Restoring the
 * bytes is the actual fix.
 *
 * Each NtasiSet*Hook(FALSE) is a no-op when that hook is not installed, so
 * this is safe to call repeatedly and safe on paths that never hooked.
 */
static VOID
NtasiRestoreAllCodeHooks(PNTASI_AIC_CONTEXT Context)
{
    if (Context == NULL) {
        return;
    }
    if (Context->PsciStartHookInstalled) {
        (VOID)NtasiSetPsciStartHook(Context, FALSE);
    }
    if (Context->GicLineHookInstalled) {
        (VOID)NtasiSetGicLineHook(Context, FALSE);
    }
    if (Context->GicLocalHookInstalled) {
        (VOID)NtasiSetGicLocalHook(Context, FALSE);
    }
}

static NTSTATUS
NtasiTryFinishDeferredGicHandoff(PNTASI_AIC_CONTEXT Context)
{
    NTSTATUS Status;

    if (Context == NULL || Context->ProcessorCount == 0 ||
        Context->ProcessorCount > NTASI_AIC_MAX_CPUS) {
        NTASI_MARK(NTASI_STEP_TRYFIN_BADARG);
        return STATUS_INVALID_PARAMETER;
    }
    if (InterlockedCompareExchange(&Context->HandoffEnterLogged, 1, 0) == 0) {
        NTASI_MARK(NTASI_STEP_TRYFIN_ENTER);
    }
    /*
     * Requiring every MADT processor here was unsatisfiable by construction:
     * HAL Phase 0 runs before Windows starts a single AP, so a mask of all
     * ProcessorCount bits can only appear long after InitializeIo was due.
     * The boot processor is the only CPU that can perform the handoff at the
     * moment Windows needs the controller, so gate on its bit alone; the
     * HandoffStarted exchange below is still the one-shot guard.
     */
    if (((ULONG)Context->InitializedProcessorMask & 1u) == 0 ||
        !Context->DeferredCarrierHandoff) {
        if (InterlockedCompareExchange(&Context->HandoffYoungLogged,
                                       1, 0) == 0) {
            NTASI_MARK(NTASI_STEP_TRYFIN_NOTPENDING);
        }
        return STATUS_SUCCESS;
    }
    /*
     * Being called too early is the normal case, not an error. The boot
     * processor's local-unit callback runs before the GICv3 owner has
     * published the carrier's standard-pin range, and every later step of the
     * conversion is written against that range: attempting it now can only be
     * refused, and this callback's status is HAL initialization's status.
     * Refuse cheaply instead, leaving the park, the local hook and the
     * one-shot exactly as they were so the next caller can retry.
     */
    if (!NtasiCarrierHandoffReady(Context)) {
        if (InterlockedCompareExchange(&Context->HandoffYoungLogged,
                                       1, 0) == 0) {
            NTASI_MARK(NTASI_STEP_TRYFIN_CARRIER_YOUNG);
        }
        return STATUS_SUCCESS;
    }
    if (InterlockedCompareExchange(&Context->HandoffStarted, 1, 0) != 0) {
        NTASI_MARK(NTASI_STEP_TRYFIN_RACE);
        return STATUS_SUCCESS;
    }

    NTASI_QEMU_TRACE(UINT32_C(0xd4000000) |
                     (NtasiCurrentProcessor(Context) & UINT32_C(0xff)));
    NTASI_QEMU_TRACE(UINT32_C(0xd8000000) |
                     ((ULONG)*Context->ControllerCount & UINT32_C(0xffff)));
    /*
     * The graft publishes AIC's non-overlapping high GSIV tail on the carrier
     * and is a precondition of the conversion below. It used to run only from
     * the first PSCI CPU_ON; a machine whose MADT enables processors Windows
     * never actually starts -- or one that needs the controller before it
     * starts any -- never reached it. Run it from whichever trigger arrives
     * first; HighLinesGrafted keeps it exactly once.
     */
    if (InterlockedCompareExchange(&Context->HighLinesGrafted, 1, 0) == 0) {
        Status = NtasiGraftHighStandardLines(
            Context, (PLIST_ENTRY)Context->DeferredOurs,
            (PLIST_ENTRY)Context->DeferredCarrier);
        if (!NT_SUCCESS(Status)) {
            NTASI_MARK(NTASI_STEP_GRAFT_FAIL);
            goto Degrade;
        }
        NTASI_MARK(NTASI_STEP_GRAFT_OK);
    }
    Status = NtasiFinishDeferredGicHandoff(Context);
    if (!NT_SUCCESS(Status)) {
        NTASI_MARK(NTASI_STEP_FINISH_FAIL);
        if (Context->HandoffMutated) {
            /*
             * The registered lists were already being edited when the refusal
             * came. Half a conversion is not a state anything else can run
             * on, so this one really is fatal.
             */
            return Status;
        }
        goto Degrade;
    }
    NTASI_MARK(NTASI_STEP_FINISH_OK);
    /*
     * Remove the GICv3 local-unit hook only now. The conversion has just
     * replaced the carrier's whole function table with ours, so nothing can
     * reach the wrapper any more -- whereas unhooking first (as this did)
     * left AppleAicDelayedGicInitializeLocalUnit refusing every later
     * processor if the conversion was then refused.
     */
    Status = NtasiSetGicLocalHook(Context, FALSE);
    if (!NT_SUCCESS(Status)) {
        NTASI_MARK(NTASI_STEP_UNHOOK_FAIL);
        return Status;
    }
    NTASI_MARK(NTASI_STEP_UNHOOK_OK);
    /* The local hook is gone; drop the line and PSCI patches too so that no
     * rewritten ntoskrnl byte outlives processor bring-up. */
    NtasiRestoreAllCodeHooks(Context);
    return AppleAicInitializeIoUnit(Context);

Degrade:
    /*
     * The carrier looked mature but the conversion did not fit, and nothing
     * was changed. Windows keeps the GICv3-shaped Unit 0 record it already
     * has -- which is the state it was in a moment ago, so it stays bootable
     * -- but AIC itself is still brought up here rather than failing HAL
     * initialization outright. That is strictly more useful than a bugcheck:
     * the hardware is initialized and observable, and the recorded step says
     * which structural expectation was wrong.
     */
    NTASI_MARK(NTASI_STEP_HANDOFF_DEGRADED);
    /*
     * The conversion was refused and nothing was changed, so the hooks have no
     * remaining consumer -- yet this path used to leave them installed, which
     * is precisely the state PatchGuard kills the session for. Degrading must
     * not also mean carrying a kernel patch forever.
     */
    NtasiRestoreAllCodeHooks(Context);
    return AppleAicInitializeIoUnit(Context);
}

static ULONG NtasiRegisteredU32(PVOID Record, ULONG Offset)
{
    return *(volatile ULONG *)((UCHAR *)Record + Offset);
}

static NTSTATUS
NtasiRemoveSocEntryCarrier(PNTASI_AIC_CONTEXT Context)
{
    PLIST_ENTRY Ours;
    PLIST_ENTRY Carrier;
    PLIST_ENTRY Head;
    LONG NewCount;

    if (Context->CarrierRemoved) {
        return STATUS_SUCCESS;
    }
    if (Context->DeferredCarrierHandoff) {
        /*
         * NtasiParkAicController() already unlinked our registration record,
         * so the two-entry SocEntry topology this function removes no longer
         * exists. Reaching here means the deferred conversion was refused and
         * AIC is being initialized as hardware only; re-running the
         * non-deferred removal would refuse a list that is already correct.
         */
        return STATUS_SUCCESS;
    }
    if (Context->LookupController == NULL ||
        Context->ControllerCount == NULL) {
        NTASI_MARK(NTASI_STEP_CARRIER_MISSING);
        return STATUS_NOT_SUPPORTED;
    }

    Ours = (PLIST_ENTRY)Context->LookupController(
        NTASI_AIC_REGISTRATION_UNIT_ID);
    Carrier = (PLIST_ENTRY)Context->LookupController(0);
    if (Ours == NULL || Carrier == NULL || Ours == Carrier) {
        NTASI_MARK(NTASI_STEP_CARRIER_MISSING);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Head = Ours->Blink;

    /*
     * Windows 26100/26200 has no public non-GIC discovery hook. Firmware's
     * FADT OEMID therefore lets the inbox BCM registration satisfy SocEntry,
     * but its hard-coded MMIO callback must never run on Apple hardware.
     * Remove that record only after validating the exact two-entry topology
     * proven by the exact-kernel emulator.
     */
    if (Head == NULL || Head == Ours || Head == Carrier ||
        Head->Flink != Ours || Head->Blink != Carrier ||
        Ours->Flink != Carrier || Carrier->Blink != Ours ||
        Carrier->Flink != Head ||
        NtasiRegisteredPointer(
            Ours, NTASI_REGISTERED_INTERNAL_DATA_OFFSET) != Context ||
        NtasiRegisteredInitializeIo(Ours) != AppleAicInitializeIoUnit ||
        NtasiRegisteredU32(
            Ours, NTASI_REGISTERED_KNOWN_TYPE_OFFSET) !=
            InterruptControllerBcm ||
        NtasiRegisteredU32(Ours, NTASI_REGISTERED_UNIT_ID_OFFSET) !=
            NTASI_AIC_REGISTRATION_UNIT_ID ||
        NtasiRegisteredPointer(
            Carrier, NTASI_REGISTERED_INTERNAL_DATA_OFFSET) == Context ||
        NtasiRegisteredInitializeIo(Carrier) == AppleAicInitializeIoUnit ||
        (NtasiRegisteredU32(
             Carrier, NTASI_REGISTERED_KNOWN_TYPE_OFFSET) !=
             InterruptControllerBcm &&
         NtasiRegisteredU32(
             Carrier, NTASI_REGISTERED_KNOWN_TYPE_OFFSET) !=
             InterruptControllerGicV3) ||
        NtasiRegisteredU32(Carrier, NTASI_REGISTERED_UNIT_ID_OFFSET) != 0 ||
        (NtasiRegisteredU32(Carrier, NTASI_REGISTERED_FLAGS_OFFSET) & 1) != 0 ||
        *Context->ControllerCount != 2) {
        NTASI_MARK(NTASI_STEP_CARRIER_TOPOLOGY);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Ours->Flink = Head;
    Head->Blink = Ours;
    Carrier->Flink = Carrier;
    Carrier->Blink = Carrier;
    KeMemoryBarrier();
    NewCount = InterlockedDecrement(Context->ControllerCount);
    if (NewCount != 1) {
        NTASI_MARK(NTASI_STEP_CARRIER_TOPOLOGY);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    *(volatile ULONG *)((UCHAR *)Ours +
                        NTASI_REGISTERED_CAPABILITIES_OFFSET) =
        NtasiRegisteredU32(Ours, NTASI_REGISTERED_CAPABILITIES_OFFSET) |
        NTASI_INTERRUPT_CAP_LINE_DISPATCH |
        NTASI_INTERRUPT_CAP_HAS_LOCAL_UNIT;
    *(volatile ULONG *)((UCHAR *)Ours + NTASI_REGISTERED_UNIT_ID_OFFSET) =
        NTASI_AIC_UNIT_ID;
    KeMemoryBarrier();
    if (Context->LookupController(NTASI_AIC_UNIT_ID) != Ours ||
        Context->LookupController(NTASI_AIC_REGISTRATION_UNIT_ID) != NULL ||
        (NtasiRegisteredU32(Ours, NTASI_REGISTERED_CAPABILITIES_OFFSET) &
         NTASI_INTERRUPT_CAP_LINE_DISPATCH) == 0) {
        NTASI_MARK(NTASI_STEP_CARRIER_TOPOLOGY);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->CarrierRemoved = TRUE;
    NTASI_MARK(NTASI_STEP_CARRIER_REMOVED);
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiReplayCarrierLineStates(PNTASI_AIC_CONTEXT Context)
{
    ULONG FlatIrq;
    ULONG Replayed = 0;

    if (Context == NULL || !Context->CarrierLineStateCaptured) {
        return STATUS_SUCCESS;
    }
    for (FlatIrq = 32;
         FlatIrq < Context->Layout.nr_irq; ++FlatIrq) {
        ULONG TargetCpu;
        NTSTATUS Status;

        if (!NtasiLineIsEnabled(Context, FlatIrq)) {
            continue;
        }
        TargetCpu = Context->TargetCpu[FlatIrq];
        if (Context->Layout.has_explicit_target) {
            NTSTATUS TargetStatus;

            if (TargetCpu >= Context->Firmware.main_cpu_count ||
                TargetCpu >= 32) {
                ULONG CurrentCpu = NtasiCurrentProcessor(Context);
                TargetCpu = (CurrentCpu < Context->Firmware.main_cpu_count &&
                             CurrentCpu < 32)
                                ? CurrentCpu
                                : 0;
                Context->TargetCpu[FlatIrq] = (UCHAR)TargetCpu;
            }
            TargetStatus = NtasiWriteExplicitTargetCpu(
                Context, FlatIrq, TargetCpu);
            if (!NT_SUCCESS(TargetStatus)) {
                return TargetStatus;
            }
        }
        Status = NtasiProgramLineAdmission(Context, FlatIrq, TRUE, FALSE);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        Replayed += 1;
    }
    NTASI_QEMU_TRACE(UINT32_C(0xee000000) | (Replayed & 0xffff));
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAicInitializeIoUnit(PVOID InternalData)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    volatile UCHAR *Fadt;
    ULONG FlatIrq;
    volatile ULONG *Configuration;
    ULONG Value;
    NTSTATUS Status;

    NTASI_LOG(NTASI_STEP_IOUNIT_ENTER);
    if (Context == NULL || Context->Registers == NULL) {
        NTASI_LOG(NTASI_STEP_IOUNIT_NOTREADY);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Context->Initialized) {
        NTASI_LOG(NTASI_STEP_IOUNIT_ALREADY);
        return NtasiReplayCarrierLineStates(Context);
    }

    /*
     * This is the one safe initialization boundary for state shared by all
     * CPUs. InitializeLocalUnit can run on the BSP after live EVENT delivery
     * has already started, so resetting queues or transport state there would
     * erase an owner underneath its matching EOI.
     */
    NtasiResetForwardingState();
    NtasiResetIpiTransportState();
    RtlZeroMemory(Context->Active, sizeof(Context->Active));
    RtlZeroMemory((PVOID)Context->ActiveDepth,
                  sizeof(Context->ActiveDepth));

    Status = NtasiRemoveSocEntryCarrier(Context);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NTASI_ENABLE_QEMU_MMIO_TRACING) {
        Fadt = (volatile UCHAR *)GetAcpiTable(
            Context->HalExtHandle, UINT32_C(0x50434146), NULL, NULL);
        if (Fadt != NULL) {
            NTASI_QEMU_TRACE(UINT32_C(0xf3000000) |
                             (ULONG)Fadt[10] |
                             ((ULONG)Fadt[11] << 8) |
                             ((ULONG)Fadt[12] << 16));
            NTASI_QEMU_TRACE(UINT32_C(0xf4000000) |
                             (ULONG)Fadt[13] |
                             ((ULONG)Fadt[14] << 8) |
                             ((ULONG)Fadt[15] << 16));
        }
    }

    for (FlatIrq = 0; FlatIrq < Context->Layout.nr_irq; ++FlatIrq) {
        Status = NtasiWriteBank(Context, NTASI_AIC_NATIVE_MASK_SET, FlatIrq);
        if (!NT_SUCCESS(Status)) {
            NTASI_LOG(NTASI_STEP_IOUNIT_BANKFAIL);
            return Status;
        }
        Status = NtasiWriteBank(Context, NTASI_AIC_NATIVE_SW_CLEAR, FlatIrq);
        if (!NT_SUCCESS(Status)) {
            NTASI_LOG(NTASI_STEP_IOUNIT_BANKFAIL);
            return Status;
        }
    }
    if (!Context->CarrierLineStateCaptured) {
        RtlZeroMemory((PVOID)Context->Enabled, sizeof(Context->Enabled));
        RtlZeroMemory(Context->LinePriority, sizeof(Context->LinePriority));
        RtlZeroMemory(Context->TargetCpu, sizeof(Context->TargetCpu));
        if (!Context->Layout.has_explicit_target) {
            RtlFillMemory(Context->TargetCpu, sizeof(Context->TargetCpu),
                          (UCHAR)NTASI_AIC_NO_TARGET_CPU);
        }
    }
    RtlZeroMemory((PVOID)Context->LocalEnabled,
                  sizeof(Context->LocalEnabled));
    RtlZeroMemory((PVOID)Context->PendingIpiMask,
                  sizeof(Context->PendingIpiMask));
    RtlZeroMemory((PVOID)Context->PendingLocalRequestMask,
                  sizeof(Context->PendingLocalRequestMask));
    RtlZeroMemory((PVOID)Context->CurrentPriority,
                  sizeof(Context->CurrentPriority));

    if (!Context->LinesRegistered) {
        Status = NtasiDescribeLines(Context);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        Context->LinesRegistered = TRUE;
    }

    if (Context->Layout.has_global_config) {
        Configuration = NtasiMmio32(
            Context, Context->Layout.global_config_address);
        if (Configuration == NULL) {
            NTASI_LOG(NTASI_STEP_IOUNIT_CFGFAIL);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Value = READ_REGISTER_ULONG(Configuration);
        WRITE_REGISTER_ULONG(
            Configuration,
            ntasi_aic_native_enable_value(&Context->Layout, Value));
    }
    Context->Initialized = TRUE;
    Status = NtasiReplayCarrierLineStates(Context);
    if (!NT_SUCCESS(Status)) {
        Context->Initialized = FALSE;
        return Status;
    }
    /* Idempotent backstop: m1n1 retires the startup carrier at IoUnit-ready. */
    (VOID)NtasiTimerReflectCall(
        NTASI_TIMER_REFLECT_CALL_CONTROLLER_READY);
    NTASI_LOG(NTASI_STEP_IOUNIT_OK);
    return STATUS_SUCCESS;
}

static INTERRUPT_RESULT
AppleAicAcceptAndGetSource(PVOID InternalData, PLONG Line, PULONG Flags)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    struct ntasi_aic_native_active_event *Active;
    struct ntasi_aic_native_begin_result Result;
    LONG Depth;
    ULONG Cpu;
    ULONG RunningPriority;
    ULONG IpiClass;
    ULONG RequestedLine;
    ULONG ForwardedRaw = 0;
    ULONG ForwardedIrq = 0;
    volatile ULONG *Event;
    BOOLEAN PoppedClass;
    ULONG Raw;

    if (Context == NULL || Line == NULL || Flags == NULL ||
        !Context->Initialized) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginFatalError);
        if (Context != NULL) {
            Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_ARGUMENTS;
        }
        return InterruptBeginFatalError;
    }
    Cpu = NtasiCurrentProcessor(Context);
    if (Cpu >= NTASI_AIC_MAX_CPUS) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginFatalError);
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_CPU;
        Context->LastAcceptFatalCpu = Cpu;
        return InterruptBeginFatalError;
    }
    Context->LastAcceptFatalCpu = Cpu;
    Event = NtasiMmio32(Context, Context->Layout.event_address);
    if (Event == NULL) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginFatalError);
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_EVENT_MAP;
        return InterruptBeginFatalError;
    }
    /* Reconcile aliased late-PnP state before EVENT can auto-mask a newly
     * asserted source. */
    NtasiRefreshCachedCarrierAliasStates(Context);

    /* Reading EVENT acknowledges and masks a hardware IRQ. Read exactly once. */
    Raw = READ_REGISTER_ULONG(Event);
    NTASI_AIC_DIAG_INC(gNtasiAicAcceptCount);
    NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastCpu, Cpu);
    NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastRaw, Raw);
    switch ((Raw >> 16) & UINT32_C(0xff)) {
    case NTASI_AIC_EVENT_TYPE_HW:
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptHardwareCount);
        break;
    case NTASI_AIC_EVENT_TYPE_IPI:
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptIpiCount);
        break;
    case 0:
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptTimerCount);
        break;
    default:
        break;
    }
    Context->LastAcceptFatalRaw = Raw;
    if ((Raw >> 16) == NTASI_AIC_EVENT_TYPE_HW) {
        NTASI_TRACE_HW_ACCEPT(Raw);
    }
    Depth = Context->ActiveDepth[Cpu];
    RunningPriority = NtasiEffectiveCpuPriority(Context, Cpu);
    NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastDepth,
                       Depth > 0 ? (ULONG)Depth : 0);
    if (Depth < 0 || Depth >= (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginFatalError);
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_DEPTH;
        Context->LastAcceptFatalActiveRaw =
            Depth > 0 && Depth <= (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH
                ? Context->Active[Cpu][Depth - 1].raw_event : 0;
        return InterruptBeginFatalError;
    }
    Active = &Context->Active[Cpu][Depth];
    if (ntasi_aic_native_begin_event(&Context->Layout, Raw, Active,
                               &Result) != NTASI_AIC_NATIVE_OK) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginFatalError);
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_DECODE;
        Context->LastAcceptFatalActiveRaw =
            Depth > 0 ? Context->Active[Cpu][Depth - 1].raw_event : 0;
        return InterruptBeginFatalError;
    }
    if (((Raw >> 16) & UINT32_C(0xff)) == NTASI_AIC_EVENT_TYPE_HW &&
        Active->valid && !NtasiClaimHardwareLine(Result.flat_irq)) {
        /*
         * A hardware source is auto-masked by its first EVENT read and cannot
         * legitimately acquire a second Windows owner before EOI.  If a stale
         * unmask raced that boundary, keep the original owner and consume this
         * duplicate without publishing another active token.
         */
        *Active = (struct ntasi_aic_native_active_event){0};
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginSpurious);
        return InterruptBeginSpurious;
    }
    /*
     * This output is the controller's acknowledge token, despite the private
     * prototype commonly naming it "Flags".  The inbox GIC implementations
     * return their full IAR value here and the original 26100 AIC reverse-
     * engineering did the same with EVENT.  Windows carries it through the
     * line-dispatch/EOI path, so preserve the hardware value even though the
     * timer dispatch fix ultimately required the correct Apple line namespace
     * and BSP readiness rule as well.
     */
    *Flags = Raw;
    if (Result.kind == NTASI_AIC_NATIVE_BEGIN_SPURIOUS) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginSpurious);
        return InterruptBeginSpurious;
    }
    if (Result.kind == NTASI_AIC_NATIVE_BEGIN_IPI) {
        if (Result.ipi_reason != NTASI_AIC_IPI_REASON_OTHER) {
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginSpurious);
            return InterruptBeginSpurious;
        }
        if (!NtasiBeginFastIpiTransport(Cpu, Raw)) {
            /* A different generation cannot share the one transport owner. */
            Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_IPI_BEGIN;
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginFatalError);
            return InterruptBeginFatalError;
        }
        /*
         * A retried m1n1 transport wake must replay the class that Windows
         * has already accepted.  Do not pop PendingIpiMask here: a same-class
         * send that arrived after the first accept is a distinct NT request
         * and must remain pending for a later transport generation.
         */
        if (NtasiHasActiveFastIpiToken(Context, Cpu, Depth, Raw)) {
            NTASI_AIC_DIAG_INC(gNtasiAicIpiReplayCount);
            /*
             * m1n1 re-emits the same generation when its EOI deadline
             * expires. The matching IPI token can sit below a nested hardware
             * interrupt, so search the whole bounded live set rather than
             * only its newest token. This is not a second Windows IPI:
             * returning a line here would make Windows EOI the same raw token
             * twice and leave one active slot unretirable. Commit the old wake
             * now. Its Windows active token remains authoritative, while m1n1
             * can immediately expose a newer IPI class instead of waiting for
             * a controller EOI that may itself depend on that newer IPI.
             */
            if (!NtasiCommitFastIpiTransport(Cpu, Raw)) {
                Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_IPI_BEGIN;
                NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
                NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                                   InterruptBeginFatalError);
                return InterruptBeginFatalError;
            }
            NtasiRearmPendingWork(Context, Cpu);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, 0);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginSpurious);
            return InterruptBeginSpurious;
        }
        PoppedClass = FALSE;
        /*
         * A Windows IPI is rendezvous-critical and runs above ordinary device
         * DIRQL.  Never spend its one transport EVENT on a forwarded device
         * line first: the device's KINTERRUPT lock may be held by a processor
         * already waiting in KeIpiGenericCall, which leaves this CPU spinning
         * below the pending IPI and ends in IPI_WATCHDOG_TIMEOUT.  Consume the
         * class before any lower-priority software-owned work, while strictly
         * honoring this CPU's active running priority (ICC_RPR_EL1 contract)
         * so equal/lower-priority work waits until EOI instead of nesting into
         * an un-drained KPRCB->DeferredInterrupts entry.
         */
        if (Result.ipi_carrier &&
            NtasiIpiClassPriority(0) <= RunningPriority) {
            InterlockedOr(&Context->PendingIpiMask[Cpu],
                          (LONG)UINT32_C(1));
            (VOID)NtasiCommitFastIpiTransport(Cpu, Raw);
            NtasiRearmPendingWork(Context, Cpu);
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginSpurious);
            return InterruptBeginSpurious;
        } else if (Result.ipi_carrier) {
            /*
             * A carrier SGI crossed the global CONFIG handoff.  Its NT IPI
             * request queue is real, but it predates this HAL's class bitmap;
             * dispatch it through the generic class-0 software-only line.
             * Coalesce a concurrent native class-0 bit into this dispatch,
             * while leaving every other class for the post-EOI self-ring.
             */
            PoppedClass =
                (InterlockedAnd(&Context->PendingIpiMask[Cpu],
                                ~(LONG)UINT32_C(1)) &
                 (LONG)UINT32_C(1)) != 0;
            IpiClass = 0;
        } else if (NtasiPopPendingIpiClassAbovePriority(
                       Context, Cpu, RunningPriority, &IpiClass)) {
            PoppedClass = TRUE;
        } else if (NtasiLocalRequestPriority(Context) > RunningPriority &&
                   NtasiPopPendingLocalRequest(Context, Cpu,
                                               &RequestedLine)) {
            /*
             * The Apple Fast-IPI is transport only.  Dispatch the exact
             * processor-local timer/PMU line Windows requested and remember
             * it in the active token so a retried transport generation stays
             * idempotent after the wake itself has been committed.
             */
            *Active = (struct ntasi_aic_native_active_event){
                .raw_event = Raw,
                .flat_irq = RequestedLine,
                .valid = true,
            };
            Context->ActiveDepth[Cpu] = Depth + 1;
            KeMemoryBarrier();
            if (!NtasiCommitFastIpiTransport(Cpu, Raw)) {
                Context->ActiveDepth[Cpu] = Depth;
                *Active = (struct ntasi_aic_native_active_event){0};
                InterlockedOr(
                    &Context->PendingLocalRequestMask[Cpu],
                    (LONG)(UINT32_C(1) <<
                           (RequestedLine - NTASI_AIC_LINE_TIMER_PHYS)));
                Context->LastAcceptFatalReason =
                    NTASI_ACCEPT_FATAL_IPI_BEGIN;
                NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
                NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                                   InterruptBeginFatalError);
                Context->LastAcceptFatalActiveRaw =
                    Depth > 0
                        ? Context->Active[Cpu][Depth - 1].raw_event
                        : 0;
                return InterruptBeginFatalError;
            }
            if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
                Context->MaxActiveDepth = (ULONG)(Depth + 1);
            }
            *Line = (LONG)RequestedLine;
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, (ULONG)*Line);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginLine);
            return InterruptBeginLine;
        } else if (NtasiPopForwardedLineAbovePriority(
                       Context, Cpu, RunningPriority, &ForwardedRaw,
                       &ForwardedIrq, NULL)) {
            ULONG ServiceMask = NtasiLineServiceMask(Context, ForwardedIrq);

            /*
             * A hardware line forwarded here by a processor that has no ISR
             * for its vector.  The source was already acknowledged and
             * auto-masked by that processor's EVENT read; this CPU owns it
             * from now on, so adopt the original hardware token.  EOI
             * therefore matches the hardware branch and performs the real
             * AIC unmask.
             */
            if ((ServiceMask & (UINT32_C(1) << Cpu)) == 0) {
                /*
                 * Affinity or IRQL changed after the producer's snapshot.
                 * Re-forward if another CPU is now eligible; otherwise drop
                 * software ownership and let exact admission keep the source
                 * masked or reopen it for a later hardware retry.
                 */
                if (!NtasiTryForwardOwnedHardwareLine(
                        Context, Cpu, ForwardedRaw, ForwardedIrq,
                        ServiceMask) &&
                    !NtasiTryDeferOwnedHardwareLine(
                        Context, Cpu, ForwardedRaw, ForwardedIrq)) {
                    (VOID)NtasiReleaseHardwareLine(ForwardedIrq);
                    (VOID)NtasiProgramLineAdmission(
                        Context, ForwardedIrq, TRUE, TRUE);
                    InterlockedIncrement(&gNtasiForwardDropped);
                }
                (VOID)NtasiCommitFastIpiTransport(Cpu, Raw);
                NtasiRearmPendingWork(Context, Cpu);
                NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
                NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                                   InterruptBeginSpurious);
                return InterruptBeginSpurious;
            }
            *Active = (struct ntasi_aic_native_active_event){
                .raw_event = ForwardedRaw,
                .flat_irq = ForwardedIrq,
                .valid = true,
            };
            Context->ActiveDepth[Cpu] = Depth + 1;
            if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
                Context->MaxActiveDepth = (ULONG)(Depth + 1);
            }
            /* No IPI-token EOI will follow, so retire this wake here. */
            (VOID)NtasiCommitFastIpiTransport(Cpu, Raw);
            NtasiRearmPendingWork(Context, Cpu);
            *Flags = ForwardedRaw;
            InterlockedIncrement(&gNtasiForwardDispatched);
            *Line = (LONG)ntasi_aic_native_translate_physical_to_published(
                &Context->Layout, ForwardedIrq);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, (ULONG)*Line);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginLine);
            return InterruptBeginLine;
        } else {
            /*
             * Fast-IPI writes are deliberately redundant wake edges.  Two
             * writes of one coalesced class can therefore leave a transport
             * generation after the class bit was consumed by the preceding
             * dispatch.  No controller EOI follows InterruptBeginSpurious,
             * so explicitly retire this classless generation or m1n1 would
             * retry it forever.
             *
             * Retiring the generation also cancels any wake another processor
             * rang while this one was between its own failed pops.  Re-check
             * every queue after the commit and re-ring if any of them became
             * non-empty: the forward queue in particular is filled by a
             * *different* CPU, so a token pushed in that window would
             * otherwise sit unowned until unrelated traffic happened to wake
             * this processor again.  That is the 0x144 signature - XHC1's
             * forwarded line starves while XHC2 keeps generating the churn
             * that eventually delivers it.
             */
            (VOID)NtasiCommitFastIpiTransport(Cpu, Raw);
            NtasiRearmPendingWork(Context, Cpu);
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginSpurious);
            return InterruptBeginSpurious;
        }
        if (ntasi_aic_native_begin_ipi_event(Active, Raw,
                                              IpiClass) !=
                NTASI_AIC_NATIVE_OK) {
            /* The validated type/class/empty-Active tuple cannot fail. */
            if (PoppedClass) {
                InterlockedOr(&Context->PendingIpiMask[Cpu],
                              (LONG)(UINT32_C(1) << IpiClass));
            }
            Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_IPI_BEGIN;
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginFatalError);
            Context->LastAcceptFatalActiveRaw =
                Depth > 0 ? Context->Active[Cpu][Depth - 1].raw_event : 0;
            return InterruptBeginFatalError;
        }
        /*
         * The Fast-IPI edge has completed its job once the exact token and
         * class are in the active set. A later class must be able to preempt
         * this one before Windows calls controller EOI, just as Asahi clears
         * IPI_SR before running its software IPI mux. Keep the Windows token
         * active, but release m1n1's one-deep transport generation now.
         */
        Context->ActiveDepth[Cpu] = Depth + 1;
        KeMemoryBarrier();
        if (!NtasiCommitFastIpiTransport(Cpu, Raw)) {
            Context->ActiveDepth[Cpu] = Depth;
            *Active = (struct ntasi_aic_native_active_event){0};
            if (PoppedClass) {
                InterlockedOr(&Context->PendingIpiMask[Cpu],
                              (LONG)(UINT32_C(1) << IpiClass));
            }
            Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_IPI_BEGIN;
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginFatalError);
            Context->LastAcceptFatalActiveRaw =
                Depth > 0 ? Context->Active[Cpu][Depth - 1].raw_event : 0;
            return InterruptBeginFatalError;
        }
        if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
            Context->MaxActiveDepth = (ULONG)(Depth + 1);
        }
        *Line = (LONG)(Context->CarrierRemoved
                           ? NTASI_NT_26200_CARRIER_IPI_MIN + IpiClass
                           : NTASI_AIC_LINE_FAST_IPI + IpiClass);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, (ULONG)*Line);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginLine);
        return InterruptBeginLine;
    }
    /*
     * The 26200 SMP discovery workaround initially describes the architected
     * virtual timer through a one-controller GICv3 topology.  Windows caches
     * that GTDT route as standard line 27 before the last AP replaces the GIC
     * record with AIC.  The physical source is still Apple's virtual-timer
     * FIQ, so bridge only that decoded event to the already-enabled carrier
     * line after the validated handoff.  Hardware AIC IRQ 27 remains a normal
     * hardware event and does not take this path.
     *
     * This is deliberately gated on both the completed carrier handoff and
     * Windows' live line state.  Native firmware paths continue to use the
     * Apple processor-local sentinel directly.
     */
    if (Result.flat_irq == NTASI_AIC_LINE_TIMER_VIRT &&
        Context->CarrierRemoved &&
        NtasiLineIsEnabled(Context, NTASI_GIC_GTDT_VIRTUAL_LINE)) {
        /*
         * HCR.VI can enter while Windows' software priority threshold still
         * blocks the cached line 27.  A physical GIC PPI would remain pending
         * and could not be acknowledged in that state; consuming EVENT(3) and
         * returning the line anyway loses the tick when KiPlayInterrupt
         * declines to dispatch it.  Publish the rare collision before
         * returning spurious.  SetPriority reposts this same live m1n1 timer
         * generation when the threshold drops.  The immediate recheck closes
         * a drop that raced this publication.
         */
        if (!NtasiTimerBridgeIsDeliverable(Context, Cpu)) {
            *Active = (struct ntasi_aic_native_active_event){0};
            InterlockedExchange(&gNtasiTimerBridgeDeferred[Cpu], 1);
            KeMemoryBarrier();
            NtasiTryRepostTimerBridge(Context, Cpu);
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginSpurious);
            return InterruptBeginSpurious;
        }
        InterlockedExchange(&gNtasiTimerBridgeDeferred[Cpu], 0);
        NTASI_AIC_DIAG_INC(gNtasiAicBridgeCount);
        *Line = (LONG)NTASI_GIC_GTDT_VIRTUAL_LINE;
        NTASI_QEMU_TRACE(UINT32_C(0xd3000000) |
                         NTASI_GIC_GTDT_VIRTUAL_LINE);
        /*
         * Track the bridged virtual-timer tick in Context->Active so this
         * CPU's active running priority reflects CLOCK_LEVEL (13) until
         * KiInterruptException calls AppleAicEndOfInterrupt(Token = 3).
         * That prevents lower-priority hardware IRQs or a second timer tick
         * from preempting the active clock ISR and stranding in
         * KPRCB->DeferredInterrupts while higher-priority IPIs (14/15) still
         * preempt cleanly.
         */
        *Active = (struct ntasi_aic_native_active_event){
            .raw_event = Raw,
            .flat_irq = NTASI_GIC_GTDT_VIRTUAL_LINE,
            .valid = true,
        };
        Context->ActiveDepth[Cpu] = Depth + 1;
        if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
            Context->MaxActiveDepth = (ULONG)(Depth + 1);
        }
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, (ULONG)*Line);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginLine);
        /*
         * This CPU just delivered a virtual-timer tick to Windows through the
         * proven reflection bridge -- the safe moment to flip it to native FIQ.
         */
        NtasiMaybeArmFiqPassthrough(Cpu);
        return InterruptBeginLine;
    }
    /*
     * A timer/PMU event can already be pending when InitializeIo enables the
     * AIC.  Windows has not necessarily enabled the corresponding
     * processor-local line yet.  Consume that stale hardware event, but do
     * not hand it to the kernel's interrupt dispatcher before SetLineState
     * has made the line live; doing so trips its 0x5c/0x203 readiness check.
     *
     * Do not require InitializeLocalUnit here.  26200 does not invoke that
     * callback for the already-running boot processor, while it does enable
     * the BSP timer through SetLineState before arming it.  Requiring a
     * ProcessorPresent bit therefore acknowledged the first timer EVENT and
     * incorrectly returned InterruptBeginSpurious.
     */
    if (NtasiLineIsProcessorLocal(Result.flat_irq) &&
        !NtasiLineIsEnabled(Context, Result.flat_irq)) {
        /*
         * ntasi_aic_native_begin_event has already reserved the current
         * active slot.  A stale processor-local EVENT is consumed as
         * spurious before incrementing ActiveDepth, so release that slot or
         * the next event at this depth will fail the active-state check.
        */
        *Active = (struct ntasi_aic_native_active_event){0};
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginSpurious);
        return InterruptBeginSpurious;
    }
    /*
     * AIC2/AIC3 have no proven OS-programmable per-IRQ target register, so
     * hardware may hand a peripheral IRQ to any online core.  Windows installs
     * the vector's ISR only on the processors in the interrupt's connection
     * affinity and reports that set to us as SetLineState's ProcessorTarget.
     * Exact 26200 PE disassembly (with the public PDB used only to name entry
     * points) shows KeConnectInterrupt installing the caller-selected per-CPU
     * KINTERRUPT objects before HalpInterruptSetLineState calls this
     * controller.  Neither this callback nor MaxClusterSize can broaden that
     * already-created ISR set.
     * Dispatching here when this CPU is outside that set makes KiPlayInterrupt
     * find a NULL per-CPU ISR slot and bugcheck TRAP_CAUSE_UNKNOWN 0x12
     * (observed on J414s as 0x12 (1, 0xb00, 0, 0) for xHCI line 1274).
     *
     * The source is already acknowledged and auto-masked, so it is safe to
     * hand the token to a processor that can service it and return spurious
     * here: the AIC unmask happens at that processor's EOI.  AIC1 cannot
     * forward away from its programmed TARGET_CPU, but the same check safely
     * defers a stale delivery until that CPU lowers IRQL.
     */
    /*
     * Count the hardware EVENT here, before forwarding: this is the one point
     * every real MSI passes through exactly once, whichever processor ends up
     * dispatching it.  A nonzero count with a zero interrupt count in the
     * driver proves delivery reaches the AIC and dies above it; a zero count
     * with an enabled bank proves the endpoint never wrote the doorbell.
     */
    if (NtasiMsiBankLine(Result.flat_irq)) {
        InterlockedIncrement(&gNtasiMsiEventCount);
        gNtasiMsiEventLastLine = Result.flat_irq;
        if (Cpu < NTASI_AIC_MAX_CPUS) {
            InterlockedOr(&gNtasiMsiEventCpuMask,
                          (LONG)(UINT32_C(1) << Cpu));
        }
    }
    if (Active->valid && !NtasiLineIsProcessorLocal(Result.flat_irq) &&
        Result.flat_irq < NTASI_AIC_MAX_FLAT_IRQS) {
        ULONG ServiceMask = NtasiLineServiceMask(Context, Result.flat_irq);
        ULONG CpuBit = UINT32_C(1) << Cpu;

        if ((ServiceMask & CpuBit) == 0) {
            /*
             * Try every currently serviceable CPU.  A full/contended queue
             * on one processor must not force dispatch on a CPU where Windows
             * installed no ISR or whose current IRQL blocks this line.
             */
            if (NtasiTryForwardOwnedHardwareLine(
                    Context, Cpu, Raw, Result.flat_irq, ServiceMask) ||
                NtasiTryDeferOwnedHardwareLine(
                    Context, Cpu, Raw, Result.flat_irq)) {
                *Active = (struct ntasi_aic_native_active_event){0};
                NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
                NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                                   InterruptBeginSpurious);
                return InterruptBeginSpurious;
            }

            /*
             * Nobody can own the token now.  Retire this software ownership
             * and program the current admission state exactly.  With no
             * serviceable CPU the line stays priority-masked until a later
             * IRQL drop; if forwarding merely ran out of queue space, it is
             * immediately unmasked so hardware can retry without losing the
             * interrupt.
             */
            (VOID)NtasiReleaseHardwareLine(Result.flat_irq);
            *Active = (struct ntasi_aic_native_active_event){0};
            (VOID)NtasiProgramLineAdmission(
                Context, Result.flat_irq, TRUE, TRUE);
            InterlockedIncrement(&gNtasiForwardDropped);
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginSpurious);
            return InterruptBeginSpurious;
        }
    }
    /*
     * Result.flat_irq is the physical AIC line the hardware EVENT decoded
     * to. Translate it back to the GSIV Windows published (identity when no
     * alias covers it, which is always true for the 0xfffff00x processor-
     * local sentinels: ntasi_aic_native_parse_alias_tail() never admits an
     * alias entry in that namespace, so this is safe to call unconditionally
     * and leaves sentinels untouched by construction).
     */
    *Line = (LONG)ntasi_aic_native_translate_physical_to_published(
        &Context->Layout, Result.flat_irq);
    NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, (ULONG)*Line);
AcceptLine:
    if (Active->valid) {
        Context->ActiveDepth[Cpu] = Depth + 1;
        if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
            Context->MaxActiveDepth = (ULONG)(Depth + 1);
        }
    }
    NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult, InterruptBeginLine);
    return InterruptBeginLine;
}

static struct ntasi_aic_native_active_event *
NtasiFindActiveEvent(PNTASI_AIC_CONTEXT Context, ULONG Cpu, LONG Depth,
                     ULONG Token, PLONG MatchIndex)
{
    LONG Index;

    if (Context == NULL || MatchIndex == NULL ||
        Cpu >= NTASI_AIC_MAX_CPUS || Depth <= 0 ||
        Depth > (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH) {
        return NULL;
    }
    for (Index = Depth - 1; Index >= 0; --Index) {
        struct ntasi_aic_native_active_event *Active =
            &Context->Active[Cpu][Index];

        if (ntasi_aic_native_active_event_matches_token(
                &Context->Layout, Active, Token)) {
            *MatchIndex = Index;
            return Active;
        }
    }
    return NULL;
}

static VOID
NtasiRemoveActiveEvent(PNTASI_AIC_CONTEXT Context, ULONG Cpu, LONG Depth,
                       LONG MatchIndex)
{
    LONG Index;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS || Depth <= 0 ||
        Depth > (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH || MatchIndex < 0 ||
        MatchIndex >= Depth) {
        return;
    }
    for (Index = MatchIndex; Index < Depth - 1; ++Index) {
        Context->Active[Cpu][Index] = Context->Active[Cpu][Index + 1];
    }
    Context->Active[Cpu][Depth - 1] =
        (struct ntasi_aic_native_active_event){0};
    KeMemoryBarrier();
    Context->ActiveDepth[Cpu] = Depth - 1;
}

static VOID AppleAicEndOfInterrupt(PVOID InternalData, ULONG Token)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    struct ntasi_aic_native_active_event *Active;
    struct ntasi_aic_native_eoi_operation Operation;
    ULONG Cpu;
    ULONG RawEvent;
    ULONG FlatIrq;
    ULONG OldRunningPriority;
    LONG Depth;
    LONG MatchIndex;

    if (Context == NULL) {
        return;
    }
    NTASI_AIC_DIAG_INC(gNtasiAicEoiCount);
    NTASI_AIC_DIAG_SET(gNtasiAicEoiLastRaw, Token);
    NTASI_TRACE_EOI(Token);

    /*
     * Windows returns the published GSIV from AcceptAndGetSource, not the raw
     * AIC EVENT word.  Match the active stack before classifying a small token
     * as processor-local: every normal GSIV also has a zero EVENT type byte.
     * Testing that byte first used to swallow every hardware completion and
     * leave its source auto-masked forever.
     */
    Cpu = NtasiCurrentProcessor(Context);
    Depth = Cpu < NTASI_AIC_MAX_CPUS ? Context->ActiveDepth[Cpu] : 0;
    MatchIndex = -1;
    Active = NtasiFindActiveEvent(Context, Cpu, Depth, Token, &MatchIndex);
    if (Active == NULL) {
        /*
         * Processor-local timer/PMU identities legitimately own no AIC line.
         * Check them by value, never by the high byte of Token.
         */
        if (Token == NTASI_AIC_FIQ_GUEST_PHYS ||
            Token == NTASI_AIC_FIQ_GUEST_VIRT ||
            Token == NTASI_AIC_FIQ_CPU_PMU_P ||
            NtasiLineIsProcessorLocal(Token)) {
            if (Context->Firmware.generation == NTASI_AIC_GENERATION_1) {
                if (Token == NTASI_AIC_FIQ_GUEST_VIRT ||
                    Token == NTASI_AIC_LINE_TIMER_VIRT) {
                    (VOID)NtasiTimerReflectCall(18);
                } else if (Token == NTASI_AIC_FIQ_GUEST_PHYS ||
                           Token == NTASI_AIC_LINE_TIMER_PHYS) {
                    (VOID)NtasiTimerReflectCall(17);
                }
            }
            NTASI_AIC_DIAG_INC(gNtasiAicTimerEoiCount);
            return;
        }
        if (Cpu >= NTASI_AIC_MAX_CPUS) {
            return;
        }

        /*
         * Recover a real hardware line whose active token was lost.  EVENT
         * reads auto-mask, and without this fallback no later callback is
         * guaranteed to reopen the source.
         */
        FlatIrq = ntasi_aic_native_translate_published_to_physical(
            &Context->Layout, Token);
        if (NtasiLineIsValid(Context, FlatIrq)) {
            (VOID)NtasiReleaseHardwareLine(FlatIrq);
            (VOID)NtasiProgramLineAdmission(Context, FlatIrq, TRUE, TRUE);
        }
        if (Depth <= 0 || Depth > (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH) {
            NTASI_AIC_DIAG_INC(gNtasiAicEoiNoDepthCount);
            return;
        }
        NTASI_AIC_DIAG_INC(gNtasiAicEoiMismatchCount);
        return;
    }

    RawEvent = Active->raw_event;
    OldRunningPriority = NtasiEffectiveCpuPriority(Context, Cpu);
    NTASI_AIC_DIAG_SET(gNtasiAicEoiLastCpu, Cpu);
    NTASI_AIC_DIAG_SET(gNtasiAicEoiLastDepth, (ULONG)Depth);
    NTASI_AIC_DIAG_SET(gNtasiAicEoiLastExpectedRaw,
                       Context->Active[Cpu][Depth - 1].raw_event);
    NTASI_AIC_DIAG_SET(gNtasiAicEoiLastMatchIndex, (ULONG)MatchIndex);
    if (MatchIndex != Depth - 1) {
        NTASI_AIC_DIAG_INC(gNtasiAicEoiOutOfOrderCount);
    }
    /*
     * Accept already retired the Fast-IPI wake after publishing this exact
     * Windows active token. EOI owns only the Windows token lifetime. Keeping
     * those lifetimes separate permits priority-correct nested IPI delivery.
     */
    if (((RawEvent >> 16) & UINT32_C(0xff)) ==
            NTASI_AIC_EVENT_TYPE_IPI) {
        NtasiRemoveActiveEvent(Context, Cpu, Depth, MatchIndex);
        NTASI_AIC_DIAG_INC(gNtasiAicIpiEoiCount);
        NTASI_AIC_DIAG_INC(gNtasiAicEoiSuccessCount);
        NtasiOnRunningPriorityDrop(Context, Cpu, OldRunningPriority);
        return;
    }

    /* A matched non-hardware/non-IPI record owns a stack slot but no AIC line. */
    if (((RawEvent >> 16) & UINT32_C(0xff)) !=
            NTASI_AIC_EVENT_TYPE_HW) {
        NtasiRemoveActiveEvent(Context, Cpu, Depth, MatchIndex);
        if (Context->Firmware.generation == NTASI_AIC_GENERATION_1) {
            /*
             * T8103 (ARMv8.4) lacks FEAT_ECV, so EL1 CNTV_* timer writes do
             * not trap to EL2 to trigger hv_timer_reflect_guest_rearm().
             * Rearm the reflected timer source explicitly on timer EOI.
             */
            if (RawEvent == NTASI_AIC_FIQ_GUEST_VIRT) {
                (VOID)NtasiTimerReflectCall(18);
            } else if (RawEvent == NTASI_AIC_FIQ_GUEST_PHYS) {
                (VOID)NtasiTimerReflectCall(17);
            }
        }
        NTASI_AIC_DIAG_INC(gNtasiAicTimerEoiCount);
        NtasiOnRunningPriorityDrop(Context, Cpu, OldRunningPriority);
        return;
    }
    /*
     * Complete with the raw EVENT retained by the active stack.  Token may be
     * a translated low GSIV and therefore cannot satisfy complete_event()'s
     * generation/type validation.
     */
    FlatIrq = Active->flat_irq;
    if (ntasi_aic_native_complete_event(
            &Context->Layout, Active, RawEvent, FALSE,
            &Operation) != NTASI_AIC_NATIVE_OK) {
        NTASI_AIC_DIAG_INC(gNtasiAicEoiCompleteErrorCount);
        return;
    }
    NtasiRemoveActiveEvent(Context, Cpu, Depth, MatchIndex);
    if (!NtasiReleaseHardwareLine(FlatIrq)) {
        NTASI_AIC_DIAG_INC(gNtasiAicEoiCompleteErrorCount);
        return;
    }
    NTASI_AIC_DIAG_INC(gNtasiAicHardwareEoiCount);
    NTASI_AIC_DIAG_INC(gNtasiAicEoiSuccessCount);
    if (!NT_SUCCESS(NtasiProgramLineAdmission(
            Context, FlatIrq, TRUE, TRUE))) {
        NTASI_AIC_DIAG_INC(gNtasiAicEoiCompleteErrorCount);
    }
    /* Forwarded hardware work can consume the transport EVENT that was also
     * carrying a Windows IPI class.  Hardware EOI is a second exact point at
     * which it is safe to replace that spent wake opportunity and reopen any
     * work deferred below this ISR's running priority. */
    NtasiOnRunningPriorityDrop(Context, Cpu, OldRunningPriority);
}

static NTSTATUS
AppleAicSetLineState(PVOID InternalData, INTERRUPT_LINE *Line,
                      INTERRUPT_LINE_STATE *State)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    ULONG FlatIrq;
    ULONG Cpu;
    ULONG Priority;
    ULONG TargetCpu;
    BOOLEAN Enabled;

    if (Context == NULL || Line == NULL || State == NULL ||
        Line->UnitId != NTASI_AIC_UNIT_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    FlatIrq = (ULONG)Line->Line;
    if (Context->CarrierRemoved && FlatIrq < NTASI_AIC_FIRST_STANDARD_LINE) {
        /*
         * The preserved Unit-0 compatibility record replays its GIC-private
         * output/SGI lines after the callbacks become AIC-owned.  They have no
         * AIC hardware equivalent; native Fast-IPIs use the Apple sentinel
         * range, so acknowledging these stale states is safe and required.
         * Record their Windows priority so running-priority gating matches the
         * live OS vector table.
         */
        if (FlatIrq < NTASI_AIC_IPI_LINE_COUNT && State->Priority >= 1u &&
            State->Priority <= 15u) {
            gNtasiIpiLinePriority[FlatIrq] = (UCHAR)State->Priority;
        }
        return STATUS_SUCCESS;
    }
    if (Context->CarrierRemoved &&
        FlatIrq == NTASI_GIC_GTDT_VIRTUAL_LINE) {
        /*
         * The preserved Unit-0 timer cache still names the architectural
         * virtual timer as GIC PPI 27.  Keep that Windows-visible enable bit,
         * but never treat it as Apple external hardware IRQ 27; the AIC EVENT
         * callback translates the processor-local virtual-timer sentinel.
        */
        Enabled = (State->Flags & NTASI_LINE_STATE_ENABLED) != 0;
        Priority = State->Priority > 15 ? 15 : State->Priority;
        Context->LinePriority[FlatIrq] = (UCHAR)Priority;
        NtasiRememberLineState(Context, FlatIrq, Enabled);
        KeMemoryBarrier();
        Cpu = NtasiCurrentProcessor(Context);
        if (Cpu < NTASI_AIC_MAX_CPUS) {
            if (!Enabled) {
                InterlockedExchange(&gNtasiTimerBridgeDeferred[Cpu], 0);
            } else {
                NtasiTryRepostTimerBridge(Context, Cpu);
            }
        }
        if (Enabled) {
            NTASI_MARK(NTASI_STEP_CARRIER_TIMER_ON);
        }
        return STATUS_SUCCESS;
    }
    if (FlatIrq == NTASI_AIC_LINE_TIMER_PHYS ||
        FlatIrq == NTASI_AIC_LINE_TIMER_VIRT ||
        FlatIrq == NTASI_AIC_LINE_TIMER_SEC ||
        FlatIrq == NTASI_AIC_LINE_TIMER_HYP ||
        FlatIrq == NTASI_AIC_LINE_CPU_PMU_E ||
        FlatIrq == NTASI_AIC_LINE_CPU_PMU) {
        Enabled = (State->Flags & NTASI_LINE_STATE_ENABLED) != 0;
        NtasiRememberLineState(Context, FlatIrq, Enabled);
        if (Enabled) {
            NTASI_MARK(NTASI_STEP_LOCAL_LINE_ON);
        }
        return STATUS_SUCCESS;
    }
    if (FlatIrq >= NTASI_AIC_LINE_FAST_IPI &&
        FlatIrq < NTASI_AIC_LINE_FAST_IPI + NTASI_AIC_IPI_LINE_COUNT) {
        return STATUS_SUCCESS;
    }
    /*
     * Every sentinel/IPI case above has already returned. FlatIrq is
     * definitely a standard AIC hardware line published as a GSIV -- translate
     * it to the physical AIC line the firmware's alias table says it really
     * is before touching any AIC register or the Enabled[]/LinePriority[]/
     * TargetCpu[] arrays below. Identity when the table is empty or has no
     * matching entry.
     */
    FlatIrq = ntasi_aic_native_translate_published_to_physical(
        &Context->Layout, FlatIrq);
    if (!NtasiLineIsValid(Context, FlatIrq)) {
        return STATUS_INVALID_PARAMETER;
    }
    Enabled = (State->Flags & NTASI_LINE_STATE_ENABLED) != 0;
    if (!NtasiLineStateIsExpressible(State, Enabled, FlatIrq)) {
        return STATUS_NOT_SUPPORTED;
    }

    TargetCpu = NTASI_AIC_NO_TARGET_CPU;
    if (Enabled && Context->Layout.has_explicit_target) {
        NTSTATUS TargetStatus;

        TargetStatus = NtasiResolveExplicitTargetCpu(
            Context, State, TRUE, &TargetCpu);
        if (!NT_SUCCESS(TargetStatus)) {
            return TargetStatus;
        }
        TargetStatus = NtasiWriteExplicitTargetCpu(Context, FlatIrq, TargetCpu);
        if (!NT_SUCCESS(TargetStatus)) {
            return TargetStatus;
        }
    }
    Priority = State->Priority > 15 ? 15 : State->Priority;
    {
        NTSTATUS Status;
        UCHAR PreviousPriority = Context->LinePriority[FlatIrq];
        UCHAR PreviousTarget = Context->TargetCpu[FlatIrq];
        BOOLEAN PreviousEnabled = NtasiLineIsEnabled(Context, FlatIrq);
        BOOLEAN PreviousPriorityMasked = NtasiAtomicLineBitIsSet(
            gNtasiPriorityMasked, FlatIrq);
        LONG PreviousTargetMask =
            FlatIrq < NTASI_AIC_MAX_FLAT_IRQS
                ? gNtasiLineTargetMask[FlatIrq]
                : 0;

        /*
         * Publish the line's bookkeeping BEFORE choosing its mask, not after.
         *
         * AppleAicSetPriority skips a line it cannot yet see as enabled and
         * acts only on a transition across the line's priority.
         * With the publish last, a concurrent IRQL drop on the selected target
         * CPU lands in
         * the window between our mask write and the publish: that pass skips
         * the line because it is not enabled yet, we leave MASK_SET behind
         * because TargetCpu looked busy when we sampled it, and no later
         * transition crosses the same boundary.  The line then stays masked
         * for the life of the boot even though the line is admissible.
         * Publishing first makes the exact admission write below
         * observe the newest per-CPU thresholds and closes that window.
         * That is exactly how xHCI IRQ 1274 ended up asserted in
         * HW_STATE, enabled at priority 11 while its selected target sat at
         * priority 0, and still masked -- so USBXHCI never got an interrupt,
         * enumeration timed out, and boot failed with 0x7b.
         *
         * Publishing first makes the race benign in both directions: a
         * concurrent SetPriority pass either sees the line (and its own write
         * is the current one) or misses it (and the write below is).
         */
        Context->LinePriority[FlatIrq] = (UCHAR)Priority;
        Context->TargetCpu[FlatIrq] = (UCHAR)TargetCpu;
        NtasiRecordLineTarget(Context, FlatIrq, State, Enabled);
        NtasiRememberLineState(Context, FlatIrq, Enabled);
        KeMemoryBarrier();

        Status = NtasiProgramLineAdmission(Context, FlatIrq, TRUE, FALSE);

        if (!NT_SUCCESS(Status)) {
            /* Roll the publish back so the bookkeeping never claims a state
             * the controller was not actually programmed into. */
            Context->LinePriority[FlatIrq] = PreviousPriority;
            Context->TargetCpu[FlatIrq] = PreviousTarget;
            if (FlatIrq < NTASI_AIC_MAX_FLAT_IRQS) {
                InterlockedExchange(&gNtasiLineTargetMask[FlatIrq],
                                    PreviousTargetMask);
            }
            NtasiRememberLineState(Context, FlatIrq, PreviousEnabled);
            if (NtasiAtomicLineBitSet(gNtasiPriorityMasked, FlatIrq,
                                      PreviousPriorityMasked) !=
                PreviousPriorityMasked) {
                if (PreviousPriorityMasked) {
                    InterlockedIncrement(&gNtasiPriorityMaskedCount);
                } else {
                    InterlockedDecrement(&gNtasiPriorityMaskedCount);
                }
            }
            KeMemoryBarrier();
            return Status;
        }

        if (Enabled && Context->CarrierRemoved &&
            FlatIrq == NTASI_GIC_GTDT_VIRTUAL_LINE) {
            NTASI_MARK(NTASI_STEP_CARRIER_TIMER_ON);
        }
        return Status;
    }
}

static VOID AppleAicSetPriority(PVOID InternalData, ULONG Priority)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    ULONG Cpu;
    ULONG Index;
    ULONG Count;
    ULONG NewPriority;
    ULONG OldPriority;

    /*
     * GIC's callback maps the current Windows IRQL to ICC_PMR.  AIC has no
     * equivalent CPU-wide priority register, so enforce the same admission
     * rule through its per-source mask banks: an enabled source may signal
     * only when its configured interrupt priority is above the current IRQL.
     *
     * This is not optional bookkeeping.  Without it a priority-9 device IRQ
     * can be acknowledged while a priority-13 timer is in service.  Windows
     * quite correctly defers that line, leaving the AIC EVENT token active
     * until replay; repeated lower-priority delivery then starves boot I/O.
     */
    if (Context == NULL || !Context->Initialized) {
        return;
    }
    Cpu = NtasiCurrentProcessor(Context);
    if (Cpu >= NTASI_AIC_MAX_CPUS) {
        return;
    }
    NewPriority = Priority > 15 ? 15 : Priority;
    OldPriority = (ULONG)InterlockedExchange(
        &Context->CurrentPriority[Cpu], (LONG)NewPriority);
    NTASI_QEMU_TRACE(UINT32_C(0xeb000000) | ((Cpu & 0xff) << 8) |
                     (NewPriority & 0xff));
    /*
     * Own PSTATE.F on every IRQL transition (even a same-priority one -- an
     * intervening exception-return may have restored F=1).  Unmask F exactly
     * when the reflected AIC timer line is admissible; the level Apple FIQ is
     * taken on the DAIFClr edge whenever it is already asserted.  No-op unless
     * this CPU is armed for FIQ passthrough.
     */
    NtasiFiqOwnPstateF(Context, Cpu, NewPriority);
    NtasiRefreshCachedCarrierAliasStates(Context);
    if (OldPriority == NewPriority) {
        return;
    }
    KeMemoryBarrier();
    if (NewPriority < OldPriority) {
        NtasiRearmPendingWork(Context, Cpu);
        if (InterlockedCompareExchange(&gNtasiTimerBridgeDeferred[Cpu], 0, 0) !=
            0) {
            NtasiTryRepostTimerBridge(Context, Cpu);
        }
    }
    Count = (ULONG)gNtasiConnectedLineCount;
    if (Count > NTASI_AIC_MAX_FLAT_IRQS) {
        Count = NTASI_AIC_MAX_FLAT_IRQS;
    }
    for (Index = 0; Index < Count; ++Index) {
        LONG Encoded = gNtasiConnectedLines[Index];
        ULONG FlatIrq;
        ULONG LinePriority;
        BOOLEAN WasAllowed;
        BOOLEAN IsAllowed;

        if (Encoded <= 0) {
            continue;
        }
        FlatIrq = (ULONG)Encoded - 1;
        if (!NtasiHardwareLineIsEnabled(Context, FlatIrq) ||
            (NtasiLineAllowedMask(Context, FlatIrq) &
             (UINT32_C(1) << Cpu)) == 0) {
            continue;
        }
        LinePriority = Context->LinePriority[FlatIrq];
        WasAllowed = LinePriority > OldPriority;
        IsAllowed = LinePriority > NewPriority;
        if (WasAllowed == IsAllowed) {
            continue;
        }
        (VOID)NtasiProgramLineAdmission(Context, FlatIrq, FALSE, FALSE);
    }
}

static NTSTATUS
NtasiPrepareFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu,
                    struct ntasi_aic2_ipi_request *Request)
{
    ULONG Self;

    RtlZeroMemory(Request, sizeof(*Request));
    if (TargetCpu >= Context->ProcessorCount ||
        !NtasiProcessorIsPresent(Context, TargetCpu)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        return STATUS_SUCCESS;
    }
    Self = NtasiCurrentProcessor(Context);
    if (Self >= Context->ProcessorCount) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (ntasi_aic2_build_fast_ipi(Context->Mpidrs[Self],
                                  Context->Mpidrs[TargetCpu], TRUE,
                                  Request) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

static VOID
NtasiIssuePreparedFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu,
                          const struct ntasi_aic2_ipi_request *Request)
{
    if (NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Context->Registers +
                               NTASI_QEMU_IPI_DOORBELL),
            TargetCpu);
        return;
    }
    if (Request->reg == NTASI_AIC2_IPI_LOCAL) {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 0, 0), Request->value);
    } else {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 0, 1), Request->value);
    }
    _InstructionSynchronizationBarrier();
}

static NTSTATUS
NtasiRingFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu)
{
    struct ntasi_aic2_ipi_request Request;
    NTSTATUS Status;

    /* Retry and forwarding callers already own published work. They still
     * validate and fully construct the request before issuing the wake. */
    Status = NtasiPrepareFastIpi(Context, TargetCpu, &Request);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    NtasiIssuePreparedFastIpi(Context, TargetCpu, &Request);
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiQueueFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu,
                  ULONG IpiClass)
{
    struct ntasi_aic2_ipi_request Request;
    LONG Bit;
    NTSTATUS Status;

    if (TargetCpu >= NTASI_AIC_MAX_CPUS ||
        IpiClass >= NTASI_AIC_IPI_LINE_COUNT) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = NtasiPrepareFastIpi(Context, TargetCpu, &Request);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Bit = (LONG)(UINT32_C(1) << IpiClass);
    InterlockedOr(&Context->PendingIpiMask[TargetCpu], Bit);
    /*
     * Fast IPIs are wake edges, not level-triggered interrupt lines. Always
     * ring after publishing, even when this class was already pending. The
     * existing bit may belong to a wake that is already accepted or in flight;
     * suppressing the new edge can strand KeIpiGenericCall indefinitely. The
     * class bitmap may coalesce work, but it must never coalesce the wake.
     *
     * Prepare all fallible state before publication. Once the bit is visible,
     * issuing the precomputed system-register request cannot fail and there is
     * no rollback that can erase a concurrent sender's publication.
     */
    NtasiIssuePreparedFastIpi(Context, TargetCpu, &Request);
    return STATUS_SUCCESS;
}

static BOOLEAN
NtasiPopPendingIpiClassAbovePriority(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                                     ULONG MinPriority, PULONG IpiClass)
{
    LONG Pending;
    LONG Updated;
    ULONG Index;
    ULONG BestIndex;
    ULONG BestPriority;

    for (;;) {
        Pending = InterlockedCompareExchange(&Context->PendingIpiMask[Cpu],
                                             0, 0);
        if (Pending == 0) {
            return FALSE;
        }
        BestIndex = NTASI_AIC_IPI_LINE_COUNT;
        BestPriority = 0;
        for (Index = 0; Index < NTASI_AIC_IPI_LINE_COUNT; ++Index) {
            ULONG CandidatePriority;

            if (((ULONG)Pending & (UINT32_C(1) << Index)) == 0) {
                continue;
            }
            CandidatePriority = NtasiIpiClassPriority(Index);
            if (CandidatePriority > MinPriority &&
                CandidatePriority > BestPriority) {
                BestPriority = CandidatePriority;
                BestIndex = Index;
            }
        }
        if (BestIndex == NTASI_AIC_IPI_LINE_COUNT) {
            return FALSE;
        }
        Updated = Pending & ~(LONG)(UINT32_C(1) << BestIndex);
        if (InterlockedCompareExchange(&Context->PendingIpiMask[Cpu],
                                       Updated, Pending) == Pending) {
            *IpiClass = BestIndex;
            return TRUE;
        }
    }
}

static NTSTATUS
NtasiQueueLocalRequest(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu,
                       ULONG FlatIrq)
{
    struct ntasi_aic2_ipi_request Request;
    ULONG Index;
    LONG Bit;
    NTSTATUS Status;

    if (TargetCpu >= NTASI_AIC_MAX_CPUS ||
        !NtasiLineIsProcessorLocal(FlatIrq)) {
        return STATUS_INVALID_PARAMETER;
    }
    Index = FlatIrq - NTASI_AIC_LINE_TIMER_PHYS;
    if (Index >= 31) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = NtasiPrepareFastIpi(Context, TargetCpu, &Request);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Bit = (LONG)(UINT32_C(1) << Index);
    InterlockedOr(&Context->PendingLocalRequestMask[TargetCpu], Bit);
    /* Processor-local requests use the same level-state/edge-wake contract as
     * Fast IPIs: publish atomically and ring for every request. */
    NtasiIssuePreparedFastIpi(Context, TargetCpu, &Request);
    return STATUS_SUCCESS;
}

static BOOLEAN
NtasiPopPendingLocalRequest(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                            PULONG FlatIrq)
{
    LONG Pending;
    LONG Updated;
    ULONG Index;

    for (;;) {
        Pending = InterlockedCompareExchange(
            &Context->PendingLocalRequestMask[Cpu], 0, 0);
        if (Pending == 0) {
            return FALSE;
        }
        for (Index = 0; Index < 31; ++Index) {
            if (((ULONG)Pending & (UINT32_C(1) << Index)) != 0) {
                break;
            }
        }
        if (Index == 31) {
            return FALSE;
        }
        Updated = Pending & ~(LONG)(UINT32_C(1) << Index);
        if (InterlockedCompareExchange(
                &Context->PendingLocalRequestMask[Cpu], Updated,
                Pending) == Pending) {
            *FlatIrq = NTASI_AIC_LINE_TIMER_PHYS + Index;
            return TRUE;
        }
    }
}

static NTSTATUS
AppleAicRequestInterrupt(PVOID InternalData, INTERRUPT_LINE *Line,
                          INTERRUPT_TARGET *Target, ULONG Unknown,
                          INTERRUPT_LINE *OutputLine)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    BOOLEAN FastIpi;
    BOOLEAN LocalRequest;
    ULONG FlatIrq;
    ULONG IpiClass;
    ULONG Index;
    ULONG Mask;
    ULONG Self;

    if (Context == NULL || Line == NULL || Target == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    NTASI_QEMU_TRACE(UINT32_C(0xc0000000) |
                     ((ULONG)Line->Line & UINT32_C(0x000fffff)));
    NTASI_QEMU_TRACE(UINT32_C(0xc1000000) | (ULONG)Target->Target);
    NTASI_QEMU_TRACE(UINT32_C(0xc4000000) |
                     (Unknown & UINT32_C(0x00ffffff)));
    NTASI_QEMU_TRACE(UINT32_C(0xc5000000) |
                     (Line->UnitId & UINT32_C(0x00ffffff)));
    if (OutputLine != NULL) {
        NTASI_QEMU_TRACE(UINT32_C(0xc6000000) |
                         ((ULONG)OutputLine->Line & UINT32_C(0x000fffff)));
        NTASI_QEMU_TRACE(UINT32_C(0xc7000000) |
                         (OutputLine->UnitId & UINT32_C(0x00ffffff)));
    }
    if (Line->UnitId != NTASI_AIC_UNIT_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    FlatIrq = (ULONG)Line->Line;
    LocalRequest = NtasiLineIsProcessorLocal(FlatIrq);
    FastIpi = FlatIrq >= NTASI_AIC_LINE_FAST_IPI &&
              FlatIrq <
                  NTASI_AIC_LINE_FAST_IPI + NTASI_AIC_IPI_LINE_COUNT;
    IpiClass = FastIpi
        ? FlatIrq - NTASI_AIC_LINE_FAST_IPI
        : 0;
    if (!FastIpi && Context->CarrierRemoved &&
        FlatIrq >= NTASI_NT_26200_CARRIER_IPI_MIN &&
        FlatIrq < NTASI_NT_26200_CARRIER_IPI_MIN +
                      NTASI_AIC_IPI_LINE_COUNT) {
        FastIpi = TRUE;
        IpiClass = FlatIrq - NTASI_NT_26200_CARRIER_IPI_MIN;
    }
    if (!FastIpi && (ULONG)Line->Line == 0 &&
        (Target->Target == InterruptTargetLogicalFlat ||
         Target->Target == InterruptTargetLogicalClustered)) {
        /* Compatibility with a carrier line cache from an interrupted boot. */
        FastIpi = TRUE;
    }
    if (!FastIpi && !LocalRequest) {
        /*
         * A software-triggered assertion of a standard AIC hardware line.
         * Line->Line is still Windows' published GSIV here (the sentinel/IPI
         * cases above have already returned) -- translate before writing the
         * SW_SET bank, matching every other Windows-to-AIC register write.
         */
        return NtasiWriteBank(
            Context, NTASI_AIC_NATIVE_SW_SET,
            ntasi_aic_native_translate_published_to_physical(
                &Context->Layout, (ULONG)Line->Line));
    }

    Self = NtasiCurrentProcessor(Context);
    if (Self >= Context->ProcessorCount) {
        return STATUS_DEVICE_NOT_READY;
    }
    switch (Target->Target) {
    case InterruptTargetSelfOnly:
        return LocalRequest
            ? NtasiQueueLocalRequest(Context, Self, FlatIrq)
            : NtasiQueueFastIpi(Context, Self, IpiClass);
    case InterruptTargetPhysical:
        if (ntasi_aic_target_resolve_physical_mpidr(
                Context->Mpidrs, (ULONG)Context->ProcessorPresent,
                Context->ProcessorCount, Target->u.PhysicalTarget,
                &Index) != NTASI_AIC_TARGET_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        return LocalRequest
            ? NtasiQueueLocalRequest(Context, Index, FlatIrq)
            : NtasiQueueFastIpi(Context, Index, IpiClass);
    case InterruptTargetAllIncludingSelf:
    case InterruptTargetAllExcludingSelf:
        for (Index = 0; Index < Context->ProcessorCount; ++Index) {
            NTSTATUS Status;

            if (!NtasiProcessorIsPresent(Context, Index)) {
                continue;
            }
            if (Target->Target == InterruptTargetAllExcludingSelf &&
                Index == Self) {
                continue;
            }
            Status = LocalRequest
                ? NtasiQueueLocalRequest(Context, Index, FlatIrq)
                : NtasiQueueFastIpi(Context, Index, IpiClass);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
        }
        return STATUS_SUCCESS;
    case InterruptTargetLogicalFlat:
        Mask = Target->u.LogicalFlatTarget;
        break;
    case InterruptTargetLogicalClustered:
        NTASI_QEMU_TRACE(UINT32_C(0xc2000000) |
                         (Target->u.LogicalCluster.ClusterId &
                          UINT32_C(0x00ffffff)));
        NTASI_QEMU_TRACE(UINT32_C(0xc3000000) |
                         (Target->u.LogicalCluster.ClusterMask &
                          UINT32_C(0x00ffffff)));
        if (ntasi_aic_target_resolve_cluster_mpidr(
                Context->Mpidrs, (ULONG)Context->ProcessorPresent,
                Context->ProcessorCount,
                Target->u.LogicalCluster.ClusterId,
                Target->u.LogicalCluster.ClusterMask,
                &Mask) != NTASI_AIC_TARGET_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        break;
    default:
        return STATUS_NOT_SUPPORTED;
    }
    for (Index = 0; Index < Context->ProcessorCount; ++Index) {
        NTSTATUS Status;

        if ((Mask & (UINT32_C(1) << Index)) == 0 ||
            !NtasiProcessorIsPresent(Context, Index)) {
            continue;
        }
        Status = LocalRequest
            ? NtasiQueueLocalRequest(Context, Index, FlatIrq)
            : NtasiQueueFastIpi(Context, Index, IpiClass);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleAicStartProcessor(PVOID InternalData, ULONG ProcessorNumber,
                       PVOID StartContext, ULONG StartContextSize)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;

    UNREFERENCED_PARAMETER(StartContext);
    UNREFERENCED_PARAMETER(StartContextSize);
    if (Context == NULL ||
        ProcessorNumber >= Context->Firmware.main_cpu_count) {
        return STATUS_INVALID_PARAMETER;
    }
    NTASI_QEMU_TRACE(UINT32_C(0xb0000000) | ProcessorNumber);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAicDeinitializeLocalUnit(PVOID InternalData)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    ULONG Cpu;

    if (Context == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Cpu = NtasiCurrentProcessor(Context);
    if (Cpu >= NTASI_AIC_MAX_CPUS) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (!NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 1, 1),
                        NTASI_AIC_IPI_PENDING);
        _InstructionSynchronizationBarrier();
    }
    RtlZeroMemory(&Context->Active[Cpu], sizeof(Context->Active[Cpu]));
    InterlockedExchange(&Context->ActiveDepth[Cpu], 0);
    InterlockedExchange(&Context->LocalEnabled[Cpu], 0);
    Context->Mpidrs[Cpu] = 0;
    InterlockedAnd(&Context->ProcessorPresent,
                   ~(LONG)(UINT32_C(1) << Cpu));
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAicDeinitializeIoUnit(PVOID InternalData)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    volatile ULONG *Configuration;
    ULONG FlatIrq;
    ULONG Value;

    if (Context == NULL || Context->Registers == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    for (FlatIrq = 0; FlatIrq < Context->Layout.nr_irq; ++FlatIrq) {
        (VOID)NtasiWriteBank(Context, NTASI_AIC_NATIVE_MASK_SET, FlatIrq);
        (VOID)NtasiWriteBank(Context, NTASI_AIC_NATIVE_SW_CLEAR, FlatIrq);
    }
    RtlZeroMemory((PVOID)Context->Enabled, sizeof(Context->Enabled));
    RtlZeroMemory((PVOID)Context->LocalEnabled,
                  sizeof(Context->LocalEnabled));
    RtlZeroMemory((PVOID)Context->CurrentPriority,
                  sizeof(Context->CurrentPriority));
    RtlZeroMemory(Context->LinePriority, sizeof(Context->LinePriority));
    RtlZeroMemory(Context->TargetCpu, sizeof(Context->TargetCpu));
    if (!Context->Layout.has_explicit_target) {
        RtlFillMemory(Context->TargetCpu, sizeof(Context->TargetCpu),
                      (UCHAR)NTASI_AIC_NO_TARGET_CPU);
    }
    RtlZeroMemory((PVOID)Context->PendingIpiMask,
                  sizeof(Context->PendingIpiMask));
    RtlZeroMemory((PVOID)Context->PendingLocalRequestMask,
                  sizeof(Context->PendingLocalRequestMask));
    RtlZeroMemory(Context->Active, sizeof(Context->Active));
    RtlZeroMemory((PVOID)Context->ActiveDepth,
                  sizeof(Context->ActiveDepth));
    NtasiResetLineAdmissionState();
    Configuration = Context->Layout.has_global_config
        ? NtasiMmio32(Context, Context->Layout.global_config_address)
        : NULL;
    if (Context->Layout.has_global_config && Configuration != NULL) {
        Value = READ_REGISTER_ULONG(Configuration);
        WRITE_REGISTER_ULONG(
            Configuration,
            Value & ~Context->Layout.global_config_enable_mask);
    }
    Context->Initialized = FALSE;
    return STATUS_SUCCESS;
}

static INTERRUPT_FUNCTION_TABLE gAicFunctions = {
    AppleAicInitializeLocalUnit,
    AppleAicInitializeIoUnit,
    AppleAicSetPriority,
    NULL,
    NULL,
    NULL,
    NULL,
    AppleAicAcceptAndGetSource,
    AppleAicEndOfInterrupt,
    NULL,
    AppleAicSetLineState,
    AppleAicRequestInterrupt,
    AppleAicStartProcessor,
    /*
     * GenerateMessage: deliberately NULL, and it would be dead weight anyway.
     * HalpInterruptGenerateMessage (RVA 0x47da60 on the pinned 26200.8037
     * kernel) only reaches FunctionTable.GenerateMessage when the controller's
     * Capabilities has bit 8 set -- and per nthalext/ntsoc.h that bit is
     * INTERRUPT_CONTROLLER_REQUIRES_INTERRUPT_REMAPPING, not a "generate
     * message" opt-in.  With bit 8 clear it takes the default path:
     *
     *     *MessageAddress = line->MsiAddress                  (verbatim)
     *     *MessageData    = line->MsiData + (Gsiv - line->GsiBase)
     *
     * and HalpAllocateMsiLines (0x47d3a8) sets Gsiv = GsiBase + bitmapIndex,
     * so the data written to the endpoint is exactly MsiData + bitmapIndex.
     * MinLine never enters the formula.  With MsiData = 0 that is the 0..31
     * vector index the APCIE decoder expects.
     */
    NULL,
    NULL,
    NULL,
    NULL,
    AppleAicDeinitializeLocalUnit,
    AppleAicDeinitializeIoUnit,
    NULL, /* QueryAndGetSource */
    AppleAicEndOfInterrupt, /* DeactivateInterrupt */
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
};

static NTSTATUS NtasiInstallAicController(PNTASI_AIC_CONTEXT Context)
{
    INTERRUPT_INITIALIZATION_BLOCK Initialization;
    PVOID Record;
    NTSTATUS Status;

    if (Context == NULL || Context->ControllerRegistered) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    RtlZeroMemory(&Initialization, sizeof(Initialization));
    Initialization.Header.TableVersion = 1;
    Initialization.Header.TableSize = sizeof(Initialization);
    Initialization.FunctionTable = gAicFunctions;
    Initialization.InternalData = Context;
    Initialization.InternalDataSize = sizeof(*Context);
    Initialization.KnownType = InterruptControllerBcm;
    Initialization.UnitId = NTASI_AIC_REGISTRATION_UNIT_ID;
    /* Keep GENERATE_MESSAGE clear: the T6020 V2m descriptor is sufficient. */
    Initialization.Capabilities = NTASI_INTERRUPT_CAP_IPI_MASK;
    Initialization.MaxPriority = 0;
    /*
     * MaxClusterSize is the gate on Windows' clustered interrupt-targeting
     * model, and it is read straight out of this block.  On the captured
     * 26200.8037 kernel (ntoskrnl.exe sha256 e149ebcd...48a74e, PDB GUID
     * 00D46CC0-E2A1-3E48-6AC6-C224799CFC23),
     * HalpInterruptInitializeController (RVA 0x489f88) does
     *
     *     ldr w8, [x19, #0xf4]    ; block->MaxClusterSize
     *     str w8, [x20, #0x130]   ; ctrl->MaxClusterSize
     *     ldr w8, [x19, #0xf8]    ; block->MaxClusters
     *     str w8, [x20, #0x134]   ; ctrl->MaxClusters
     *
     * NOTE the two offset pairs: +0x130/+0x134 are the HAL's *internal*
     * controller object, NOT this registration block.  In
     * INTERRUPT_INITIALIZATION_BLOCK the fields are at +0xf4/+0xf8, which is
     * what the C layout above already produces -- an earlier revision of this
     * comment cited +0x130/+0x134 as the block offsets, which was wrong.
     *
     * The globals keep the minimum across controllers, and are only touched
     * when Capabilities has INTERRUPT_CONTROLLER_HAS_LOCAL_UNIT (0x1) set.
     * HalpInterruptInitializeLocalUnit (0x48a0b8 -- not 0x48a1c0, which is
     * +0x108 inside it) enables cluster mode only when
     * `MaxClusterSize != 0` (a cbz) and the processor count exceeds a
     * threshold.  Reporting a nonzero size therefore opts this machine into
     * clustered targeting, where a line's affinity is a single
     * (ClusterId, ClusterMask) pair and can never span the J414s 4+3+3
     * topology -- which is exactly the shape of the narrow masks measured at
     * IopConnectInterrupt (0xf = CPUs 0-3, 0x70 = CPUs 4-6, 0x380 = 7-9,
     * matching the HAL's per-cluster member-mask table at data 0x30006648).
     *
     * NTASI_AIC_FLAT_INTERRUPT_TARGETING=1 reports zero instead, which should
     * make that cbz skip cluster mode and leave Windows using flat/physical
     * targeting.  AppleAicRequestInterrupt already resolves
     * InterruptTargetPhysical through the live compact-MPIDR table, so the
     * flat path is the hardware-validated one; this is a single-variable
     * experiment and nothing else changes.
     *
     * The working J414s baseline was built with flat targeting enabled and
     * booted the 4+3+3 topology with functional input and networking. Keep
     * that mode for hardware builds; AIC2 still uses Fast-IPI forwarding when
     * the accepting CPU lies outside a line's software affinity set.
     */
#if NTASI_AIC_FLAT_INTERRUPT_TARGETING
    Initialization.MaxClusterSize = 0;
#else
    Initialization.MaxClusterSize = 1;
#endif
    Initialization.MaxClusters = Context->ProcessorCount;
    if (Initialization.FunctionTable.GenerateMessage != NULL ||
        (Initialization.Capabilities &
         NTASI_INTERRUPT_CAP_GENERATE_MESSAGE) != 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Status = Context->RegisterController(&Initialization, 0, NULL);
    NTASI_MARK(NTASI_STEP_REGCTL_RETURNED);
    NTASI_QEMU_TRACE(UINT32_C(0xda000000) |
                     ((ULONG)Status & UINT32_C(0x00ffffff)));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Record = Context->LookupController(NTASI_AIC_REGISTRATION_UNIT_ID);
    if (Record == NULL ||
        NtasiRegisteredInitializeIo(Record) != AppleAicInitializeIoUnit) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    *(PVOID *)((UCHAR *)Record + NTASI_REGISTERED_INTERNAL_DATA_OFFSET) =
        Context;
    KeMemoryBarrier();
    if (NtasiRegisteredPointer(Record,
                               NTASI_REGISTERED_INTERNAL_DATA_OFFSET) !=
        Context) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    NTASI_QEMU_TRACE(UINT32_C(0xd9000000) |
                     ((ULONG)*Context->ControllerCount & UINT32_C(0xffff)));
    Context->ControllerRegistered = TRUE;

    if (!Context->LinesRegistered) {
        NTASI_LOG(NTASI_STEP_LINES_EARLY);
        Status = NtasiDescribeLines(Context);
        if (!NT_SUCCESS(Status)) {
            NTASI_LOG(NTASI_STEP_LINES_EARLY_FAIL);
            return Status;
        }
        Context->LinesRegistered = TRUE;
        NTASI_LOG(NTASI_STEP_LINES_EARLY_OK);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiRegisterAic(ULONG Handle,
                  PCSRT_RESOURCE_DESCRIPTOR_HEADER ResourceDescriptor)
{
    const UCHAR *VendorData;
    ULONG VendorDataLength;
    ULONG AliasTailLength;
    ULONG AliasIndex;
    PHYSICAL_ADDRESS Base;
    volatile ULONG *Cap0;
    volatile ULONG *MaxNumIrq;
    volatile UCHAR *Fadt;
    NTSTATUS Status;

    NTASI_MARK(NTASI_STEP_REGISTER_ENTER);
    if (gAic.Registered) {
        NTASI_MARK(NTASI_STEP_ALREADY);
        return STATUS_DEVICE_BUSY;
    }
    /* No SetLineState hook can run before registration starts.  Reset the
     * file-scope admission ABI here, before carrier state can be captured. */
    NtasiResetLineAdmissionState();
    /*
     * The vendor-data blob is the fixed 144-byte AIC2 payload, optionally
     * followed by an alias tail (published GSIV <-> physical AIC line pairs;
     * see aic_native.h). Older/absent-tail firmware publishes exactly
     * sizeof(payload) bytes here, which is why the lower bound below is an
     * exact equality in that case and this whole check is byte-for-byte what
     * it was before the alias feature existed.
     */
    if (ResourceDescriptor == NULL ||
        ResourceDescriptor->Length <
            sizeof(*ResourceDescriptor) + NTASI_AIC_CSRT_PAYLOAD_SIZE ||
        ResourceDescriptor->Length >
            sizeof(*ResourceDescriptor) + NTASI_AIC_CSRT_PAYLOAD_SIZE +
                NTASI_AIC_NATIVE_ALIAS_TAIL_MAX_SIZE) {
        NTASI_MARK(NTASI_STEP_DESC_LENGTH);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    VendorData = (const UCHAR *)(ResourceDescriptor + 1);
    VendorDataLength = ResourceDescriptor->Length - sizeof(*ResourceDescriptor);
    if (ntasi_aic_native_from_payload(
            VendorData, NTASI_AIC_CSRT_PAYLOAD_SIZE,
            &gAic.Firmware, &gAic.Layout) != NTASI_AIC_NATIVE_OK) {
        NTASI_MARK(NTASI_STEP_FIRMWARE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    AliasTailLength = VendorDataLength - NTASI_AIC_CSRT_PAYLOAD_SIZE;
    if (ntasi_aic_native_parse_alias_tail(
            AliasTailLength != 0 ? VendorData + NTASI_AIC_CSRT_PAYLOAD_SIZE
                                 : NULL,
            AliasTailLength, &gAic.Layout.aliases) != NTASI_AIC_NATIVE_OK) {
        /*
         * A malformed-but-present tail is a hard failure of the whole CSRT,
         * matching every other consistency check in this function: fail
         * closed before any MMIO rather than risk silently misrouting a
         * device's interrupt. An absent tail (AliasTailLength == 0) always
         * succeeds here with an empty alias table.
         */
        NTASI_MARK(NTASI_STEP_ALIAS);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    NtasiPublishAliasSnapshot(&gAic);
    if (NtasiHasT6020MsiBank(&gAic)) {
        uint32_t MsiFirst = 0;
        uint32_t MsiLast = 0;

        (VOID)NtasiQueryMsiBankProfile(&gAic, &MsiFirst, &MsiLast, NULL, NULL);
        for (AliasIndex = 0; AliasIndex < gAic.Layout.aliases.count;
             ++AliasIndex) {
            const struct ntasi_aic_native_alias *Alias =
                &gAic.Layout.aliases.entries[AliasIndex];

            if ((Alias->published_gsiv >= MsiFirst &&
                 Alias->published_gsiv < MsiLast) ||
                (Alias->physical_irq >= MsiFirst &&
                 Alias->physical_irq < MsiLast)) {
                /*
                 * The MSI allocator owns [MsiFirst,MsiLast) as a separate line
                 * domain.  Never let a fixed-pin ALI2 mapping make either
                 * side of an alias overlap it.
                 */
                NTASI_MARK(NTASI_STEP_ALIAS);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        }
    }

    Fadt = (volatile UCHAR *)GetAcpiTable(
        Handle, UINT32_C(0x50434146), NULL, NULL); /* "FACP" */
    /*
     * The resource group and native payload are already identified by the
     * APPL0008 OSExtensionDatabase binding and validated below.  Requiring
     * the Raspberry Pi "BC2836" FADT OEM ID rejects Apple Mu firmware before
     * native AIC registration and is not an additional safety boundary.
     */
    if (Fadt == NULL) {
        NTASI_MARK(NTASI_STEP_SOC_GATE_MISSING);
        return STATUS_NOT_SUPPORTED;
    }

    gAic.HalExtHandle = Handle;
    Status = NtasiLoadProcessorTopology(&gAic);
    if (!NT_SUCCESS(Status)) {
        NTASI_MARK(NTASI_STEP_FIRMWARE);
        return Status;
    }

    Status = NtasiResolvePinnedKernel(&gAic);
    if (!NT_SUCCESS(Status)) {
        NTASI_MARK(NTASI_STEP_PINNED_KERNEL);
        return Status;
    }

    Base.QuadPart = gAic.Layout.controller_base;
    gAic.PhysicalBase = Base;
    Status = HalRegisterPermanentAddressUsage(
        Base, (ULONG)gAic.Layout.controller_size);
    if (!NT_SUCCESS(Status)) {
        NTASI_MARK(NTASI_STEP_PERMANENT_ADDR);
        return Status;
    }
    gAic.Registers = (volatile UCHAR *)HalMapIoSpace(
        Base, (SIZE_T)gAic.Layout.controller_size, MmNonCached);
    if (gAic.Registers == NULL) {
        NTASI_MARK(NTASI_STEP_MAP_IO);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (gAic.Firmware.event_base != gAic.Firmware.controller_base ||
        gAic.Firmware.event_size != gAic.Firmware.controller_size) {
        Base.QuadPart = gAic.Firmware.event_base;
        gAic.EventPhysicalBase = Base;
        Status = HalRegisterPermanentAddressUsage(
            Base, (ULONG)gAic.Firmware.event_size);
        if (!NT_SUCCESS(Status)) {
            HalUnmapIoSpace((PVOID)gAic.Registers,
                            (SIZE_T)gAic.Layout.controller_size);
            gAic.Registers = NULL;
            NTASI_MARK(NTASI_STEP_PERMANENT_ADDR);
            return Status;
        }
        gAic.EventRegisters = (volatile UCHAR *)HalMapIoSpace(
            Base, (SIZE_T)gAic.Firmware.event_size, MmNonCached);
        if (gAic.EventRegisters == NULL) {
            HalUnmapIoSpace((PVOID)gAic.Registers,
                            (SIZE_T)gAic.Layout.controller_size);
            gAic.Registers = NULL;
            NTASI_MARK(NTASI_STEP_MAP_IO);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    } else {
        gAic.EventRegisters = gAic.Registers;
        gAic.EventPhysicalBase = gAic.PhysicalBase;
    }

    Cap0 = NtasiMmio32(
        &gAic, gAic.Layout.controller_base + gAic.Firmware.cap0_offset);
    MaxNumIrq = gAic.Firmware.generation == NTASI_AIC_GENERATION_1
        ? NULL
        : NtasiMmio32(
              &gAic, gAic.Layout.controller_base +
                         gAic.Firmware.maxnumirq_offset);
    if (Cap0 == NULL ||
        (gAic.Firmware.generation != NTASI_AIC_GENERATION_1 &&
         MaxNumIrq == NULL) ||
        ntasi_aic_native_validate_capabilities(
            &gAic.Firmware, READ_REGISTER_ULONG(Cap0),
            MaxNumIrq == NULL ? 0 : READ_REGISTER_ULONG(MaxNumIrq)) !=
            NTASI_AIC_NATIVE_OK) {
        NTASI_MARK(NTASI_STEP_CAPABILITIES);
        HalUnmapIoSpace((PVOID)gAic.Registers,
                        (SIZE_T)gAic.Layout.controller_size);
        if (gAic.EventRegisters != gAic.Registers) {
            HalUnmapIoSpace((PVOID)gAic.EventRegisters,
                            (SIZE_T)gAic.Firmware.event_size);
        }
        gAic.Registers = NULL;
        gAic.EventRegisters = NULL;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Record the firmware identity only after the QEMU trace page is mapped. */
    NTASI_QEMU_TRACE(UINT32_C(0xf3000000) |
                     (ULONG)Fadt[10] |
                     ((ULONG)Fadt[11] << 8) |
                     ((ULONG)Fadt[12] << 16));
    NTASI_QEMU_TRACE(UINT32_C(0xf4000000) |
                     (ULONG)Fadt[13] |
                     ((ULONG)Fadt[14] << 8) |
                     ((ULONG)Fadt[15] << 16));

    /*
     * Windows 26200 permanently reduces its eligible topology to the BSP when
     * a second interrupt-controller record exists during ACPI parse. Hook the
     * not-yet-executed GICv3 registration template and the first PSCI
     * processor-start call. The GIC callback records CPU-local state; after
     * Windows commits to starting CPU 1, the PSCI hook briefly registers and
     * parks AIC. The last completed side atomically replaces the transient GIC
     * record once every AP is online.
     *
     * This is the real hardware handoff, not QEMU instrumentation. Keep the
     * hook path independent of NTASI_ENABLE_QEMU_MMIO_TRACING. QEMU tracing
     * must also remain observational: changing the live FADT here would hide
     * a Windows dependency on firmware's real OEM identity.
     */
    Status = NtasiSetGicLocalHook(&gAic, TRUE);
    if (NT_SUCCESS(Status)) {
        Status = NtasiSetGicLineHook(&gAic, TRUE);
    }
    if (NT_SUCCESS(Status)) {
        Status = NtasiSetPsciStartHook(&gAic, TRUE);
    }
    if (NT_SUCCESS(Status)) {
        Status = NtasiPrepareRegistrationAllowedAlias(&gAic);
    }
    if (NT_SUCCESS(Status)) {
        NTASI_QEMU_TRACE(UINT32_C(0xe2000000) |
                         ((ULONG)*gAic.ControllerCount & UINT32_C(0xffff)));
        NTASI_QEMU_TRACE(UINT32_C(0xf2000001));
        NTASI_QEMU_TRACE(
            (ULONG)(ULONG_PTR)AppleAicDelayedGicInitializeLocalUnit);
        NTASI_QEMU_TRACE(
            (ULONG)((ULONG_PTR)AppleAicDelayedGicInitializeLocalUnit >> 32));
        NTASI_QEMU_TRACE(UINT32_C(0xf2000002));
        NTASI_QEMU_TRACE(UINT32_C(0xe1000001));
        gAic.Registered = TRUE;
        return STATUS_SUCCESS;
    }
    if (gAic.PsciStartHookInstalled) {
        (void)NtasiSetPsciStartHook(&gAic, FALSE);
    }
    if (gAic.GicLineHookInstalled) {
        (void)NtasiSetGicLineHook(&gAic, FALSE);
    }
    if (gAic.GicLocalHookInstalled) {
        (void)NtasiSetGicLocalHook(&gAic, FALSE);
    }
    Status = NtasiInstallAicController(&gAic);
    if (NT_SUCCESS(Status)) {
        gAic.Registered = TRUE;
        return STATUS_SUCCESS;
    }
    HalUnmapIoSpace((PVOID)gAic.Registers,
                    (SIZE_T)gAic.Layout.controller_size);
    if (gAic.EventRegisters != gAic.Registers) {
        HalUnmapIoSpace((PVOID)gAic.EventRegisters,
                        (SIZE_T)gAic.Firmware.event_size);
    }
    gAic.Registers = NULL;
    gAic.EventRegisters = NULL;
    return Status;
}

NTSTATUS
AddResourceGroup(ULONG Handle, PCSRT_RESOURCE_GROUP_HEADER ResourceGroup)
{
    PCSRT_RESOURCE_DESCRIPTOR_HEADER Descriptor;
    PCSRT_RESOURCE_DESCRIPTOR_HEADER Extra;
    NTSTATUS Status;

    NTASI_MARK(NTASI_STEP_ENTER);

    /*
     * The upper bound admits an optional trailing alias tail appended after
     * the fixed 144-byte payload inside the resource descriptor (see
     * NtasiRegisterAic()); a group carrying none is still held to the exact
     * historical size via the lower bound, so this is byte-for-byte what it
     * validated before the alias feature existed.
     */
    if (ResourceGroup == NULL ||
        ResourceGroup->Length < sizeof(*ResourceGroup) +
                                     sizeof(CSRT_RESOURCE_DESCRIPTOR_HEADER) +
                                     NTASI_AIC_CSRT_PAYLOAD_SIZE ||
        ResourceGroup->Length > sizeof(*ResourceGroup) +
                                     sizeof(CSRT_RESOURCE_DESCRIPTOR_HEADER) +
                                     NTASI_AIC_CSRT_PAYLOAD_SIZE +
                                     NTASI_AIC_NATIVE_ALIAS_TAIL_MAX_SIZE ||
        ResourceGroup->VendorId != NTASI_CSRT_VENDOR_APPL ||
        ResourceGroup->SubvendorId != NTASI_CSRT_SUBVENDOR_NTAS ||
        ResourceGroup->DeviceId != NTASI_CSRT_DEVICE_AIC ||
        ResourceGroup->SubdeviceId != NTASI_CSRT_SUBDEVICE_APPLE_AIC ||
        ResourceGroup->Revision != NTASI_CSRT_GROUP_REVISION ||
        ResourceGroup->Instance != 0 ||
        ResourceGroup->SharedInfoLength != 0) {
        NTASI_MARK(NTASI_STEP_GROUP_REJECT);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Descriptor = GetNextResourceDescriptor(
        Handle, ResourceGroup, NULL, CSRT_RD_TYPE_INTERRUPT,
        CSRT_RD_SUBTYPE_INTERRUPT_CONTROLLER, CSRT_RD_UID_ANY);
    if (Descriptor == NULL) {
        NTASI_MARK(NTASI_STEP_NO_DESCRIPTOR);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Extra = GetNextResourceDescriptor(
        Handle, ResourceGroup, Descriptor, CSRT_RD_TYPE_INTERRUPT,
        CSRT_RD_SUBTYPE_INTERRUPT_CONTROLLER, CSRT_RD_UID_ANY);
    if (Extra != NULL) {
        NTASI_MARK(NTASI_STEP_EXTRA_DESCRIPTOR);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Status = NtasiRegisterAic(Handle, Descriptor);
    NTASI_MARK(NTASI_STEP_RETURN);
    return Status;
}
