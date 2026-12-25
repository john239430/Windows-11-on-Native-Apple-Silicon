/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- power sequencing, wrapping apple-pmgr-core. See
 * ../../README.md SS6 "Power" and drivers/AppleAgxGpu/README.md's own
 * T6050 notes about a separate GFX1 owner do not apply to this fail-closed
 * T6020/J414s path. This file covers the source-pinned GPX/AFR/GFX PMGR
 * hierarchy and leaves firmware-managed DVFS to the RTKit/initdata path.
 *
 * apple-pmgr-core owns the dependency order and transactional recovery.
 * Downstream t6020-j414s.dts pins PMGR at SGX + 0xe80000, with GPX as the
 * always-on parent, AFR as the intermediate domain, and GFX as the leaf.
 * The SGX mapping is noncached; PMGR is derived as a subrange rather than
 * published as an overlapping Windows resource.
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

static volatile ULONG *
AgxkmdPmgrRegister(PAGXKMD_DEVICE_CONTEXT Dev,
                   enum apple_pmgr_gpu_domain Domain)
{
    SIZE_T offset;

    switch (Domain) {
    case APPLE_PMGR_GPU_GPX:
        offset = (SIZE_T)NTASI_AGX_T6020_PMGR_GPX_PS_OFFSET;
        break;
    case APPLE_PMGR_GPU_AFR:
        offset = (SIZE_T)NTASI_AGX_T6020_PMGR_AFR_PS_OFFSET;
        break;
    case APPLE_PMGR_GPU_GFX:
        offset = (SIZE_T)NTASI_AGX_T6020_PMGR_GFX_PS_OFFSET;
        break;
    default:
        return NULL;
    }
    if (Dev->PmgrBase == NULL || Dev->PmgrLength < sizeof(ULONG) ||
        offset > Dev->PmgrLength - sizeof(ULONG))
        return NULL;
    return (volatile ULONG *)(Dev->PmgrBase + offset);
}

static int
AgxkmdPmgrRead(void *Opaque, enum apple_pmgr_gpu_domain Domain,
               uint32_t *Value)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Opaque;
    volatile ULONG *reg;

    if (dev == NULL || Value == NULL)
        return -1;
    reg = AgxkmdPmgrRegister(dev, Domain);
    if (reg == NULL)
        return -1;
    *Value = READ_REGISTER_ULONG(reg);
    return 0;
}

static int
AgxkmdPmgrWrite(void *Opaque, enum apple_pmgr_gpu_domain Domain,
                uint32_t Value)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Opaque;
    volatile ULONG *reg;

    if (dev == NULL)
        return -1;
    reg = AgxkmdPmgrRegister(dev, Domain);
    if (reg == NULL)
        return -1;
    WRITE_REGISTER_ULONG(reg, Value);
    return 0;
}

static void
AgxkmdPmgrStall(void *Opaque, uint32_t Usec)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(Usec);
}

static NTSTATUS
AgxkmdPmgrStatus(int Result)
{
    switch (Result) {
    case APPLE_PMGR_TRANSITION_OK:
        return STATUS_SUCCESS;
    case APPLE_PMGR_TRANSITION_BLOCKED:
        return STATUS_DEVICE_NOT_READY;
    case APPLE_PMGR_TRANSITION_TIMEOUT:
        return STATUS_IO_TIMEOUT;
    case APPLE_PMGR_TRANSITION_IO:
        return STATUS_IO_DEVICE_ERROR;
    case APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED:
        return STATUS_DEVICE_HARDWARE_ERROR;
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

/*
 * EVERY FAILURE RETURN BELOW IS COLLAPSED BY KMDF, AND THE BLOCKED ONES ARE
 * COLLAPSED TWICE.
 *
 * AgxkmdPmgrStatus() maps all five of apple_pmgr_gpu_power_up()'s distinct
 * BLOCKED sites onto STATUS_DEVICE_NOT_READY, and KMDF then replaces even
 * that with the STATUS_DEVICE_POWER_FAILURE constant. On live J414s hardware
 * the 0.5.0.0 driver reported exactly this -- stage 10, 0xC00000A3 -- and
 * there was no way to say which check refused, or what register value it
 * refused on. Dev->GpuPowerTrace is filled on EVERY exit below, including
 * the two driver-level precondition refusals, and the start telemetry
 * publishes it verbatim.
 */
NTSTATUS
AgxkmdPowerUp(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct apple_pmgr_gpu_io io;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&Dev->GpuPowerTrace, sizeof(Dev->GpuPowerTrace));
    Dev->GpuPowerTrace.step = (uint32_t)APPLE_PMGR_GPU_UP_STEP_ARGUMENT;
    Dev->GpuPowerTrace.rc = (int32_t)APPLE_PMGR_TRANSITION_INVALID;
    if (!Dev->HardwarePresent || Dev->AscCpuBase == NULL ||
        Dev->SgxBase == NULL || Dev->PmgrBase == NULL ||
        Dev->PmgrLength != (SIZE_T)NTASI_AGX_T6020_PMGR_SIZE)
        return STATUS_INVALID_DEVICE_STATE;
    if (Dev->FirmwareBooted || Dev->AscCpuStarted ||
        Dev->RtkitInitialized || Dev->KernelUatReady)
        return STATUS_INVALID_DEVICE_STATE;

    io.opaque = Dev;
    io.read = AgxkmdPmgrRead;
    io.write = AgxkmdPmgrWrite;
    io.stall_us = AgxkmdPmgrStall;
    io.flags = 0u;
    return AgxkmdPmgrStatus(apple_pmgr_gpu_power_up_traced(
        &io, &Dev->GpuPower, &Dev->GpuPowerTrace));
}

NTSTATUS
AgxkmdPowerEnableAuto(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct apple_pmgr_gpu_io io;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    io.opaque = Dev;
    io.read = AgxkmdPmgrRead;
    io.write = AgxkmdPmgrWrite;
    io.stall_us = AgxkmdPmgrStall;
    io.flags = 0u;
    return AgxkmdPmgrStatus(
        apple_pmgr_gpu_enable_auto(&io, &Dev->GpuPower));
}

NTSTATUS
AgxkmdPowerCommit(PAGXKMD_DEVICE_CONTEXT Dev)
{
    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    return AgxkmdPmgrStatus(
        apple_pmgr_gpu_power_commit(&Dev->GpuPower));
}

NTSTATUS
AgxkmdPowerDown(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct apple_pmgr_gpu_io io;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Dev->FirmwareBooted || Dev->AscCpuStarted ||
        Dev->RtkitInitialized || Dev->KernelUatReady)
        return STATUS_DEVICE_BUSY;
    if (!Dev->GpuPower.active)
        return Dev->GpuPower.recovery_required ?
            STATUS_DEVICE_HARDWARE_ERROR : STATUS_SUCCESS;

    io.opaque = Dev;
    io.read = AgxkmdPmgrRead;
    io.write = AgxkmdPmgrWrite;
    io.stall_us = AgxkmdPmgrStall;
    io.flags = 0u;
    return AgxkmdPmgrStatus(
        apple_pmgr_gpu_power_down(&io, &Dev->GpuPower));
}
