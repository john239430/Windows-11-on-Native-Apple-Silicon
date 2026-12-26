/* SPDX-License-Identifier: MIT */
/*
 * AppleMcaAudio jack layer: the CS42L84 on i2c2, its reset line on pinctrl_nub
 * pin 8, headset detection, and the mono headset-microphone capture stream on
 * MCA cluster 2 receive unit B / ADMAC channel 11.
 *
 * Register content comes from AppleCs42l84Core, which is host-tested and whose
 * auditor refuses any write that would power or unmute the headphone output.
 * This file only sequences transfers and reads state back.
 *
 * ==========================================================================
 *                        TWO PIN CONTROLLERS, ONE PIN 8
 * ==========================================================================
 * The codec's reset line is pinctrl_NUB pin 8 -- a J414s-specific override; the
 * J314 used nub pin 4, and the speaker shutdown line is pinctrl_AP pin 57.
 * pinctrl_ap also has a pin 8, and driving it would toggle an unrelated signal
 * with no error anywhere.  Every GPIO call here names its block explicitly.
 *
 * ==========================================================================
 *                             NO INTERRUPT
 * ==========================================================================
 * The codec's interrupt is pinctrl_ap pin 59, level-low, which reaches the AIC
 * through a pinctrl group line (458..464) rather than a line of its own.  This
 * driver does not connect it: jack state is polled from the capture timer,
 * because the whole point of the polled design is that first light does not
 * depend on interrupt plumbing that does not exist yet.  Plug detection is
 * debounced in the codec (500 ms rise / 125 ms fall on tip), so polling at the
 * capture cadence loses nothing a human would notice.
 */

#include "AppleMcaAudio.h"

#define NTASI_MCA_JACK_I2C_RETRIES 3u

static PVOID AppleMcaJackBus(PNTASI_MCA_ADAPTER Adapter)
{
    return Adapter->Mapped[NTASI_MCA_RES_I2C2];
}

static ULONG AppleMcaJackResetPin(PNTASI_MCA_ADAPTER Adapter)
{
    if (Adapter->J316s)
        return NTASI_MCA_J316S_GPIO_NUB_JACK_RESET;
    if (Adapter->JackResetNubGpioFromAcpi)
        return Adapter->JackResetNubGpio;
    if (Adapter->IsT6031)
        return NTASI_MCA_T6031_GPIO_NUB_JACK_RESET;
    if (Adapter->IsT6030)
        return NTASI_MCA_T6030_GPIO_NUB_JACK_RESET;
    return NTASI_MCA_GPIO_NUB_JACK_RESET;
}

BOOLEAN AppleMcaHeadphoneRouteSafe(PNTASI_MCA_ADAPTER Adapter)
{
    if (Adapter == NULL || !Adapter->JackReady ||
        !Adapter->DartInstalled || AppleMcaJackBus(Adapter) == NULL) {
        return FALSE;
    }
    if (Adapter->J316s) {
        const ULONG offset = 0u; /* AP178 is mapped as a single word. */
        PVOID gpio = Adapter->Mapped[NTASI_MCA_RES_GPIO_AP];
        ULONG mask = NTASI_MCA_GPIO_MODE_MASK | NTASI_MCA_GPIO_PERIPH_MASK |
                     NTASI_MCA_GPIO_DATA_MASK;
        ULONG shutdown = NTASI_MCA_GPIO_MODE_OUTPUT << NTASI_MCA_GPIO_MODE_SHIFT;

        if (gpio == NULL ||
            Adapter->MappedLength[NTASI_MCA_RES_GPIO_AP] < offset + sizeof(ULONG) ||
            (AppleMcaRead32(gpio, offset) & mask) != shutdown) {
            return FALSE;
        }
    }
    return TRUE;
}

static NTSTATUS AppleMcaJackWriteScript(PNTASI_MCA_ADAPTER Adapter,
                                        const struct ntasi_cs42l84_write *writes,
                                        size_t count, BOOLEAN Headphones)
{
    PVOID bus = AppleMcaJackBus(Adapter);
    size_t i;

    if (bus == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (Headphones && !AppleMcaHeadphoneRouteSafe(Adapter)) {
        return STATUS_ACCESS_DENIED;
    }

    /*
     * Audit before a single byte goes on the wire.  Capture scripts remain
     * restricted by ntasi_cs42l84_audit_script(); headphone scripts go through
     * the dedicated headphone auditor.
     */
    if ((Headphones ? ntasi_cs42l84_audit_headphone_script(writes, count)
                    : ntasi_cs42l84_audit_script(writes, count)) !=
        NTASI_CS42L84_OK) {
        return STATUS_CONTENT_BLOCKED;
    }

    {
        BOOLEAN freeze_engaged = FALSE;

        for (i = 0; i < count; i++) {
            UCHAR value = writes[i].value;
            NTSTATUS status;

            if (writes[i].mask != 0xFFu) {
                UCHAR current = 0;

                status = AppleMcaI2cReadReg16(bus, NTASI_CS42L84_I2C_ADDRESS,
                                              writes[i].reg, &current, 1u);
                if (!NT_SUCCESS(status)) {
                    if (freeze_engaged) {
                        UCHAR frz = 0;
                        if (NT_SUCCESS(AppleMcaI2cReadReg16(bus, NTASI_CS42L84_I2C_ADDRESS,
                                                            NTASI_CS42L84_REG_FRZ_CTL,
                                                            &frz, 1u))) {
                            (VOID)AppleMcaI2cWriteReg16(
                                bus, NTASI_CS42L84_I2C_ADDRESS,
                                NTASI_CS42L84_REG_FRZ_CTL,
                                (UCHAR)(frz & ~NTASI_CS42L84_FRZ_CTL_ENGAGE));
                        }
                    }
                    return status;
                }
                value = (UCHAR)((current & ~writes[i].mask) |
                                (writes[i].value & writes[i].mask));
            }

            status = AppleMcaI2cWriteReg16(bus, NTASI_CS42L84_I2C_ADDRESS, writes[i].reg,
                                           value);
            if (!NT_SUCCESS(status)) {
                if (freeze_engaged) {
                    UCHAR frz = 0;
                    if (NT_SUCCESS(AppleMcaI2cReadReg16(bus, NTASI_CS42L84_I2C_ADDRESS,
                                                        NTASI_CS42L84_REG_FRZ_CTL,
                                                        &frz, 1u))) {
                        (VOID)AppleMcaI2cWriteReg16(
                            bus, NTASI_CS42L84_I2C_ADDRESS,
                            NTASI_CS42L84_REG_FRZ_CTL,
                            (UCHAR)(frz & ~NTASI_CS42L84_FRZ_CTL_ENGAGE));
                    }
                }
                return status;
            }
            if (writes[i].reg == NTASI_CS42L84_REG_FRZ_CTL &&
                (writes[i].mask & NTASI_CS42L84_FRZ_CTL_ENGAGE) != 0u) {
                freeze_engaged = ((value & NTASI_CS42L84_FRZ_CTL_ENGAGE) != 0u)
                                     ? TRUE
                                     : FALSE;
            }
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS AppleMcaJackRunScript(PNTASI_MCA_ADAPTER Adapter,
                                      const struct ntasi_cs42l84_write *writes,
                                      size_t count)
{
    return AppleMcaJackWriteScript(Adapter, writes, count, FALSE);
}

static NTSTATUS AppleMcaJackWaitPll(PVOID Bus)
{
    ULONG waited;

    for (waited = 0; waited <= NTASI_CS42L84_PLL_LOCK_TIMEOUT_US;
         waited += NTASI_CS42L84_PLL_LOCK_POLL_US) {
        UCHAR lock = 0;

        if (NT_SUCCESS(AppleMcaI2cReadReg16(Bus, NTASI_CS42L84_I2C_ADDRESS,
                                            NTASI_CS42L84_REG_PLL_LOCK_STATUS,
                                            &lock, 1u)) &&
            (lock & NTASI_CS42L84_PLL_LOCK_LOCKED) != 0u) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(NTASI_CS42L84_PLL_LOCK_POLL_US);
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS AppleMcaJackReadDeviceId(PNTASI_MCA_ADAPTER Adapter, ULONG *OutId)
{
    PVOID bus = AppleMcaJackBus(Adapter);
    UCHAR bytes[3] = { 0, 0, 0 };
    NTSTATUS status = STATUS_DEVICE_DOES_NOT_EXIST;
    ULONG attempt;

    if (bus == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    for (attempt = 0; attempt < NTASI_MCA_JACK_I2C_RETRIES; attempt++) {
        ULONG i;

        /* CS42L84 uses individually addressed register reads. */
        for (i = 0; i < RTL_NUMBER_OF(bytes); i++) {
            status = AppleMcaI2cReadReg16(bus, NTASI_CS42L84_I2C_ADDRESS,
                                          (USHORT)(NTASI_CS42L84_REG_DEVID + i),
                                          &bytes[i], 1u);
            if (!NT_SUCCESS(status)) {
                break;
            }
        }
        if (NT_SUCCESS(status)) {
            break;
        }
        KeStallExecutionProcessor(1000);
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }

    *OutId = ntasi_cs42l84_decode_devid(bytes);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------ detection -- */

static VOID AppleMcaJackDetectHeadset(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    PVOID bus = AppleMcaJackBus(Adapter);
    size_t count = 0;
    UCHAR status_reg = 0;
    UCHAR plug = 0;
    bool drop_bias = false;
    enum ntasi_cs42l84_hs_type type;

    if (bus == NULL) {
        return;
    }

    if (ntasi_cs42l84_build_hs_detect_phase1(script, RTL_NUMBER_OF(script), &count) !=
        NTASI_CS42L84_OK) {
        return;
    }
    if (!NT_SUCCESS(AppleMcaJackRunScript(Adapter, script, count))) {
        return;
    }
    {
        LARGE_INTEGER delay;
        delay.QuadPart = -10ll * (LONGLONG)NTASI_CS42L84_HS_DETECT_SETTLE_US;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }

    if (ntasi_cs42l84_build_hs_detect_phase2(script, RTL_NUMBER_OF(script), &count) !=
        NTASI_CS42L84_OK) {
        return;
    }
    if (!NT_SUCCESS(AppleMcaJackRunScript(Adapter, script, count))) {
        return;
    }
    {
        LARGE_INTEGER delay;
        delay.QuadPart = -10ll * (LONGLONG)NTASI_CS42L84_HS_DETECT_SETTLE_US;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }

    if (!NT_SUCCESS(AppleMcaI2cReadReg16(bus, NTASI_CS42L84_I2C_ADDRESS,
                                         NTASI_CS42L84_REG_HS_DET_STATUS2,
                                         &status_reg, 1u))) {
        return;
    }

    /* Power down the mic level detector once status has been sampled so the
     * comparator does not inject switching noise onto the sleeve/ring. */
    {
        struct ntasi_cs42l84_write pdn;

        pdn.reg = NTASI_CS42L84_REG_MISC_DET_CTL;
        pdn.mask = NTASI_CS42L84_MISC_DET_CTL_PDN_MIC_LVL_DET;
        pdn.value = NTASI_CS42L84_MISC_DET_CTL_PDN_MIC_LVL_DET;
        (VOID)AppleMcaJackRunScript(Adapter, &pdn, 1u);
    }

    type = ntasi_cs42l84_hs_type_from_status(status_reg, &drop_bias);

    /*
     * Re-read the tip state.  Everything above took 100 ms, and the tip's own
     * debounce means a plug that was pulled out during the dance shows up here
     * -- which invalidates the whole answer rather than merely delaying it.
     */
    if (NT_SUCCESS(AppleMcaI2cReadReg16(bus, NTASI_CS42L84_I2C_ADDRESS,
                                        NTASI_CS42L84_REG_TSRS_PLUG_STATUS, &plug,
                                        1u))) {
        if (ntasi_cs42l84_tip_state(plug) != NTASI_CS42L84_PLUG) {
            Adapter->JackTipState = ntasi_cs42l84_tip_state(plug);
            Adapter->JackHeadsetType = NTASI_CS42L84_HS_NONE;
            Adapter->Telemetry.JackHeadsetType = NTASI_CS42L84_HS_NONE;
            if (ntasi_cs42l84_build_hs_revert(script, RTL_NUMBER_OF(script), &count) ==
                NTASI_CS42L84_OK) {
                (VOID)AppleMcaJackRunScript(Adapter, script, count);
            }
            return;
        }
    }

    if (drop_bias) {
        /* Open or shorted: nothing is drawing the bias, so stop supplying it
         * and return the detector to idle mode. */
        struct ntasi_cs42l84_write off;

        off.reg = NTASI_CS42L84_REG_MISC_DET_CTL;
        off.mask = NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_MASK |
                   NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_MASK;
        off.value = (UCHAR)(NTASI_CS42L84_HSBIAS_0V0
                            << NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_SHIFT);
        (VOID)AppleMcaJackRunScript(Adapter, &off, 1u);
    }

    Adapter->JackHeadsetType = (UCHAR)type;
    Adapter->Telemetry.JackHeadsetType = (UCHAR)type;

    /* A tip plug has been seen, so ring-sense transitions are now meaningful. */
    {
        struct ntasi_cs42l84_write unmask;

        unmask.reg = NTASI_CS42L84_REG_TSRS_PLUG_INT_MASK;
        unmask.mask = NTASI_CS42L84_TSRS_PLUG_VAL_MASK;
        unmask.value = ntasi_cs42l84_int_mask_value(false);
        (VOID)AppleMcaJackRunScript(Adapter, &unmask, 1u);
    }
}

static VOID AppleMcaJackHandleUnplug(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    size_t count = 0;

    Adapter->JackHeadsetType = NTASI_CS42L84_HS_NONE;
    Adapter->JackRingState = NTASI_CS42L84_UNPLUG;
    Adapter->Telemetry.JackHeadsetType = NTASI_CS42L84_HS_NONE;

    if (ntasi_cs42l84_build_hs_revert(script, RTL_NUMBER_OF(script), &count) ==
        NTASI_CS42L84_OK) {
        (VOID)AppleMcaJackRunScript(Adapter, script, count);
    }

    {
        struct ntasi_cs42l84_write mask;

        mask.reg = NTASI_CS42L84_REG_TSRS_PLUG_INT_MASK;
        mask.mask = NTASI_CS42L84_TSRS_PLUG_VAL_MASK;
        mask.value = ntasi_cs42l84_int_mask_value(true);
        (VOID)AppleMcaJackRunScript(Adapter, &mask, 1u);
    }
}

VOID AppleMcaJackPoll(PNTASI_MCA_ADAPTER Adapter)
{
    PVOID bus = AppleMcaJackBus(Adapter);
    UCHAR plug = 0;
    UCHAR tip;
    UCHAR ring;
    UCHAR prev_tip;
    UCHAR prev_hs;
    BOOLEAN changed = FALSE;

    if (Adapter->JackLock == NULL) {
        return;
    }

    WdfWaitLockAcquire(Adapter->JackLock, NULL);
    if (!Adapter->JackReady || bus == NULL) {
        WdfWaitLockRelease(Adapter->JackLock);
        return;
    }

    prev_tip = Adapter->JackTipState;
    prev_hs = Adapter->JackHeadsetType;

    if (!NT_SUCCESS(AppleMcaI2cReadReg16(bus, NTASI_CS42L84_I2C_ADDRESS,
                                         NTASI_CS42L84_REG_TSRS_PLUG_STATUS, &plug,
                                         1u))) {
        if (Adapter->HeadphonePrepared) {
            Adapter->JackTipState = NTASI_CS42L84_UNPLUG;
            Adapter->JackHeadsetType = NTASI_CS42L84_HS_NONE;
            Adapter->Telemetry.JackHeadsetType = NTASI_CS42L84_HS_NONE;
            (VOID)AppleMcaJackUpdateHeadphoneMuteLocked(Adapter);
            changed = (BOOLEAN)(prev_tip != Adapter->JackTipState ||
                                prev_hs != Adapter->JackHeadsetType);
        }
        WdfWaitLockRelease(Adapter->JackLock);
        if (changed) {
            AppleMcaAcxNotifyJackState(Adapter);
        }
        return;
    }
    Adapter->Telemetry.JackPlugStatus = plug;

    tip = ntasi_cs42l84_tip_state(plug);
    ring = ntasi_cs42l84_ring_state(plug);

    if (tip != Adapter->JackTipState) {
        Adapter->JackTipState = tip;
        if (tip == NTASI_CS42L84_PLUG) {
            AppleMcaJackDetectHeadset(Adapter);
        } else if (tip == NTASI_CS42L84_UNPLUG) {
            AppleMcaJackHandleUnplug(Adapter);
        }
        if (Adapter->HeadphonePrepared) {
            (VOID)AppleMcaJackUpdateHeadphoneMuteLocked(Adapter);
        }
    } else if (ring != Adapter->JackRingState) {
        /* Tip unchanged: a ring transition on an already-inserted plug means the
         * plug finished seating, so the headset type is worth re-deriving. */
        Adapter->JackRingState = ring;
        if (ring == NTASI_CS42L84_PLUG && tip == NTASI_CS42L84_PLUG) {
            AppleMcaJackDetectHeadset(Adapter);
        }
        if (Adapter->HeadphonePrepared) {
            (VOID)AppleMcaJackUpdateHeadphoneMuteLocked(Adapter);
        }
    } else if (Adapter->HeadphonePrepared) {
        (VOID)AppleMcaJackUpdateHeadphoneMuteLocked(Adapter);
    }

    changed = (BOOLEAN)(prev_tip != Adapter->JackTipState ||
                        prev_hs != Adapter->JackHeadsetType);
    WdfWaitLockRelease(Adapter->JackLock);

    if (changed) {
        AppleMcaAcxNotifyJackState(Adapter);
    }
}

/* ------------------------------------------------------------ bring-up --- */

NTSTATUS AppleMcaJackStart(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    PVOID bus;
    size_t count = 0;
    ULONG devid = 0;
    UCHAR revision = 0;
    UCHAR plug = 0;
    NTSTATUS status;

    if (!Adapter->CaptureResourcesPresent) {
        Adapter->Telemetry.JackStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* i2c2 has its own power domain, and it is not in the parent chain the
     * speaker path raises. */
    status = AppleMcaPmgrRaise(
        Adapter, Adapter->J316s ? NTASI_MCA_J316S_PS_I2C2 :
                 Adapter->IsT6031 ? NTASI_MCA_T6031_PS_I2C2 :
                 Adapter->IsT6030 ? NTASI_MCA_T6030_PS_I2C2 : NTASI_MCA_PS_I2C2);
    if (!NT_SUCCESS(status)) {
        Adapter->Telemetry.JackStatus = status;
        return status;
    }

    bus = AppleMcaJackBus(Adapter);
    if (bus == NULL) {
        Adapter->Telemetry.JackStatus = STATUS_DEVICE_NOT_READY;
        return STATUS_DEVICE_NOT_READY;
    }
    if (Adapter->J316s)
        AppleMcaI2cInitializeJack(bus);

    /*
     * Release reset.  The line is active-low in the sense that the driver holds
     * it at 0 to keep the part in reset; the Linux driver drives it to 1 and
     * then waits CS42L84_BOOT_TIME_US before the first transfer.
     */
    status = AppleMcaGpioSetOutputOn(Adapter, NTASI_MCA_RES_GPIO_NUB,
                                     AppleMcaJackResetPin(Adapter), FALSE);
    if (!NT_SUCCESS(status)) {
        Adapter->Telemetry.JackStatus = status;
        return status;
    }
    KeStallExecutionProcessor(1000);
    status = AppleMcaGpioSetOutputOn(Adapter, NTASI_MCA_RES_GPIO_NUB,
                                     AppleMcaJackResetPin(Adapter), TRUE);
    if (!NT_SUCCESS(status)) {
        Adapter->Telemetry.JackStatus = status;
        return status;
    }
    KeStallExecutionProcessor(NTASI_CS42L84_BOOT_TIME_US);

    status = AppleMcaJackReadDeviceId(Adapter, &devid);
    Adapter->Telemetry.JackDeviceId = devid;
    if (!NT_SUCCESS(status)) {
        Adapter->Telemetry.JackStatus = status;
        return status;
    }
    if (devid != NTASI_CS42L84_CHIP_ID) {
        /* Something answered at 0x4b that is not a CS42L84.  Do not configure
         * it: the register map would mean something else entirely. */
        Adapter->Telemetry.JackStatus = STATUS_DEVICE_DOES_NOT_EXIST;
        return STATUS_DEVICE_DOES_NOT_EXIST;
    }

    (VOID)AppleMcaI2cReadReg16(bus, NTASI_CS42L84_I2C_ADDRESS, NTASI_CS42L84_REG_REVID,
                               &revision, 1u);
    Adapter->Telemetry.JackRevision = revision;

    if (ntasi_cs42l84_build_init_script(script, RTL_NUMBER_OF(script), &count) !=
        NTASI_CS42L84_OK) {
        Adapter->Telemetry.JackStatus = STATUS_INVALID_DEVICE_STATE;
        return STATUS_INVALID_DEVICE_STATE;
    }
    status = AppleMcaJackRunScript(Adapter, script, count);
    if (!NT_SUCCESS(status)) {
        Adapter->Telemetry.JackStatus = status;
        return status;
    }

    /* Latch the initial plug state so the first poll reports a transition only
     * if one really happened. */
    if (NT_SUCCESS(AppleMcaI2cReadReg16(bus, NTASI_CS42L84_I2C_ADDRESS,
                                        NTASI_CS42L84_REG_TSRS_PLUG_STATUS, &plug,
                                        1u))) {
        Adapter->JackTipState = ntasi_cs42l84_tip_state(plug);
        Adapter->JackRingState = ntasi_cs42l84_ring_state(plug);
        Adapter->Telemetry.JackPlugStatus = plug;
    }

    Adapter->JackReady = TRUE;
    Adapter->Telemetry.JackStatus = STATUS_SUCCESS;

    /* If something was already plugged in at boot, find out what it is. */
    if (Adapter->JackTipState == NTASI_CS42L84_PLUG) {
        AppleMcaJackDetectHeadset(Adapter);
    }

    return STATUS_SUCCESS;
}

static VOID AppleMcaJackStopCaptureLocked(PNTASI_MCA_ADAPTER Adapter);

/* ------------------------------------------- shared cluster-2 clock tree -- */

NTSTATUS AppleMcaJackAcquireClockLocked(PNTASI_MCA_ADAPTER Adapter, ULONG SampleRate)
{
    const ULONG cluster = NTASI_MCA_J414S_JACK_CLUSTER;
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    ULONG cl_off;
    uint32_t clock_sel = 0;
    NTSTATUS status;

    if (Adapter->JackClockRefCount > 0u) {
        if (Adapter->JackClockRate != SampleRate) {
            return STATUS_DEVICE_BUSY;
        }
        WdfSpinLockAcquire(Adapter->CaptureLock);
        Adapter->JackClockRefCount++;
        WdfSpinLockRelease(Adapter->CaptureLock);
        return STATUS_SUCCESS;
    }

    status = AppleMcaClusterEnableClocks(Adapter, cluster, 64u, SampleRate);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    cl_off = ntasi_mca_cluster_offset(cluster);
    if (clusters == NULL || ntasi_mca_port_clock_sel(cluster, &clock_sel) != NTASI_MCA_OK) {
        AppleMcaClusterDisableClocks(Adapter, cluster);
        return STATUS_INVALID_PARAMETER;
    }
    AppleMcaWrite32(clusters, cl_off + NTASI_MCA_REG_PORT_CLOCK_SEL, clock_sel);
    AppleMcaModify32(clusters, cl_off + NTASI_MCA_REG_PORT_ENABLES,
                     NTASI_MCA_PORT_ENABLES_CLOCKS, NTASI_MCA_PORT_ENABLES_CLOCKS);

    WdfSpinLockAcquire(Adapter->CaptureLock);
    Adapter->JackClockRefCount = 1u;
    Adapter->JackClockRate = SampleRate;
    Adapter->JackClusterPowered = TRUE;
    WdfSpinLockRelease(Adapter->CaptureLock);
    return STATUS_SUCCESS;
}

VOID AppleMcaJackReleaseClockLocked(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    size_t count = 0;
    BOOLEAN disable_cluster = FALSE;

    WdfSpinLockAcquire(Adapter->CaptureLock);
    if (Adapter->JackClockRefCount > 0u) {
        Adapter->JackClockRefCount--;
        if (Adapter->JackClockRefCount == 0u) {
            Adapter->JackClusterPowered = FALSE;
            Adapter->JackClockRate = 0u;
            disable_cluster = TRUE;
        }
    }
    WdfSpinLockRelease(Adapter->CaptureLock);

    if (!disable_cluster) {
        return;
    }

    if (Adapter->JackReady &&
        ntasi_cs42l84_build_capture_stop(script, RTL_NUMBER_OF(script), &count) ==
            NTASI_CS42L84_OK) {
        (VOID)AppleMcaJackRunScript(Adapter, script, count);
    }

    AppleMcaClusterDisableClocks(Adapter, NTASI_MCA_J414S_JACK_CLUSTER);
}

/* ----------------------------------------------------- headphone control -- */

NTSTATUS AppleMcaJackPrepareHeadphonesLocked(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    size_t count = 0;
    size_t split = 0;
    NTSTATUS status;

    if (!AppleMcaHeadphoneRouteSafe(Adapter)) {
        return STATUS_DEVICE_NOT_READY;
    }

    Adapter->HeadphonePrepared = TRUE;
    if (Adapter->Mic.Running) {
        /* Cluster-2 BCLK and CS42L84 PLL are already locked at 48 kHz for capture. */
        if (ntasi_cs42l84_build_headphone_enable(script, RTL_NUMBER_OF(script),
                                                 &count) != NTASI_CS42L84_OK) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        return AppleMcaJackWriteScript(Adapter, script, count, TRUE);
    }

    if (ntasi_cs42l84_build_headphone_start(script, RTL_NUMBER_OF(script),
                                            &count, &split) != NTASI_CS42L84_OK) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    status = AppleMcaJackWriteScript(Adapter, script, split, TRUE);
    if (NT_SUCCESS(status)) {
        if (Adapter->J316s) {
            status = AppleMcaJackWaitPll(AppleMcaJackBus(Adapter));
        } else {
            (VOID)AppleMcaJackWaitPll(AppleMcaJackBus(Adapter));
        }
    }
    if (NT_SUCCESS(status)) {
        status = AppleMcaJackWriteScript(Adapter, script + split, count - split, TRUE);
    }
    if (NT_SUCCESS(status)) {
        KeStallExecutionProcessor(NTASI_CS42L84_CLOCK_SWITCH_DELAY_US);
    }
    return status;
}

NTSTATUS AppleMcaJackUpdateHeadphoneMuteLocked(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_cs42l84_write write = {
        .reg = NTASI_CS42L84_REG_DAC_CTL1,
        .mask = NTASI_CS42L84_DAC_CTL1_UNMUTE,
        .value = 0u,
    };
    BOOLEAN unmute;
    NTSTATUS status;

    if (!Adapter->HeadphonePrepared) {
        return STATUS_DEVICE_NOT_READY;
    }

    WdfSpinLockAcquire(Adapter->CaptureLock);
    unmute = (BOOLEAN)(Adapter->HeadphoneRender.Running &&
                       Adapter->HeadphonePortConnected &&
                       Adapter->JackTipState == NTASI_CS42L84_PLUG &&
                       AppleMcaHeadphoneRouteSafe(Adapter));
    WdfSpinLockRelease(Adapter->CaptureLock);

    if (unmute == Adapter->HeadphoneUnmuted) {
        return STATUS_SUCCESS;
    }
    if (unmute) {
        write.value = NTASI_CS42L84_DAC_CTL1_UNMUTE;
    }

    status = AppleMcaJackWriteScript(Adapter, &write, 1u, unmute);
    if (NT_SUCCESS(status)) {
        Adapter->HeadphoneUnmuted = unmute;
    } else if (!unmute || Adapter->J316s) {
        /* If a mute (or J316s DAC write) cannot be confirmed over I2C, force the codec into reset. */
        (VOID)AppleMcaGpioSetOutputOn(Adapter, NTASI_MCA_RES_GPIO_NUB,
                                      AppleMcaJackResetPin(Adapter), FALSE);
        Adapter->JackReady = FALSE;
        Adapter->HeadphoneUnmuted = FALSE;
    }
    return status;
}

VOID AppleMcaJackStopHeadphonesLocked(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    size_t count = 0;
    NTSTATUS status = STATUS_INVALID_DEVICE_STATE;

    if (!Adapter->HeadphonePrepared) {
        return;
    }

    if (Adapter->JackReady &&
        ntasi_cs42l84_build_headphone_stop(script, RTL_NUMBER_OF(script), &count) ==
            NTASI_CS42L84_OK) {
        status = AppleMcaJackRunScript(Adapter, script, count);
    }
    if (Adapter->JackReady && !NT_SUCCESS(status)) {
        (VOID)AppleMcaGpioSetOutputOn(Adapter, NTASI_MCA_RES_GPIO_NUB,
                                      AppleMcaJackResetPin(Adapter), FALSE);
        Adapter->JackReady = FALSE;
    }
    Adapter->HeadphoneUnmuted = FALSE;
    Adapter->HeadphonePrepared = FALSE;
}

VOID AppleMcaJackStop(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    size_t count = 0;
    BOOLEAN disable_cluster = FALSE;

    if (Adapter->JackLock != NULL) {
        WdfWaitLockAcquire(Adapter->JackLock, NULL);
    }

    /* Unconditionally stop active headphone/mic streams, drop cluster-2 clocks,
     * and reset jack state even when an earlier I2C failure already cleared
     * JackReady; only CS42L84 I2C scripts are gated on Adapter->JackReady. */
    AppleMcaJackStopHeadphonesLocked(Adapter);
    AppleMcaJackStopCaptureLocked(Adapter);

    if (Adapter->JackReady) {
        if (ntasi_cs42l84_build_capture_stop(script, RTL_NUMBER_OF(script), &count) ==
            NTASI_CS42L84_OK) {
            (VOID)AppleMcaJackRunScript(Adapter, script, count);
        }
        if (ntasi_cs42l84_build_hs_revert(script, RTL_NUMBER_OF(script), &count) ==
            NTASI_CS42L84_OK) {
            (VOID)AppleMcaJackRunScript(Adapter, script, count);
        }
    }

    /* Hold the codec in reset again whenever this machine carries a CS42L84. */
    if (!Adapter->IsT8103 && Adapter->CaptureResourcesPresent &&
        Adapter->Mapped[NTASI_MCA_RES_GPIO_NUB] != NULL) {
        (VOID)AppleMcaGpioSetOutputOn(Adapter, NTASI_MCA_RES_GPIO_NUB,
                                      AppleMcaJackResetPin(Adapter), FALSE);
    }

    WdfSpinLockAcquire(Adapter->CaptureLock);
    if (Adapter->JackClockRefCount > 0u || Adapter->JackClusterPowered) {
        Adapter->JackClockRefCount = 0u;
        Adapter->JackClockRate = 0u;
        Adapter->JackClusterPowered = FALSE;
        disable_cluster = TRUE;
    }
    WdfSpinLockRelease(Adapter->CaptureLock);
    if (disable_cluster) {
        AppleMcaClusterDisableClocks(Adapter, NTASI_MCA_J414S_JACK_CLUSTER);
    }
    Adapter->HeadphoneClockHeld = FALSE;
    Adapter->HeadphonePrepared = FALSE;
    Adapter->HeadphoneUnmuted = FALSE;

    Adapter->JackReady = FALSE;
    Adapter->JackTipState = NTASI_CS42L84_UNPLUG;
    Adapter->JackRingState = NTASI_CS42L84_UNPLUG;
    Adapter->JackHeadsetType = NTASI_CS42L84_HS_NONE;
    Adapter->Telemetry.JackHeadsetType = NTASI_CS42L84_HS_NONE;
    if (Adapter->JackLock != NULL) {
        WdfWaitLockRelease(Adapter->JackLock);
    }
}

/* ------------------------------------------------------ the mic stream --- */

static NTSTATUS AppleMcaJackStartCaptureLocked(PNTASI_MCA_ADAPTER Adapter,
                                               ULONG SampleRate, ULONG SampleWidth)
{
    const struct ntasi_mca_capture_desc *desc =
        &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_MIC];
    struct ntasi_cs42l84_capture_params params;
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    PVOID bus = AppleMcaJackBus(Adapter);
    size_t count = 0;
    size_t split = 0;
    ULONG bclk;
    BOOLEAN shared_clock;
    NTSTATUS status;

    if (!Adapter->JackReady || !Adapter->DartInstalled || bus == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Adapter->Mic.Running) {
        return STATUS_SUCCESS;
    }

    bclk = SampleRate * desc->bclk_ratio;
    shared_clock = (BOOLEAN)(Adapter->JackClockRefCount > 0u);

    status = AppleMcaJackAcquireClockLocked(Adapter, SampleRate);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (!Adapter->Mic.Configured) {
        status = AppleMcaDmaSetupCapture(Adapter, &Adapter->Mic, desc,
                                         NTASI_MCA_MIC_PERIOD_FRAMES,
                                         NTASI_MCA_MIC_PERIODS, SampleRate);
        if (!NT_SUCCESS(status)) {
            goto fail_clocks;
        }
    } else {
        Adapter->Mic.SampleRate = SampleRate;
    }
    status = AppleMcaDmaConfigureHardware(Adapter, &Adapter->Mic);
    if (!NT_SUCCESS(status)) {
        goto fail_clocks;
    }

    RtlZeroMemory(&params, sizeof(params));
    params.sample_rate = SampleRate;
    params.sample_width = SampleWidth;
    params.bclk = bclk;
    params.pga_gain = 12u;
    params.preamp_gain = 1u;
    params.hpf_enable = true;

    if (shared_clock) {
        if (ntasi_cs42l84_build_capture_enable(&params, script, RTL_NUMBER_OF(script),
                                               &count) != NTASI_CS42L84_OK) {
            status = STATUS_NOT_SUPPORTED;
            goto fail_clocks;
        }
        status = AppleMcaJackRunScript(Adapter, script, count);
        if (!NT_SUCCESS(status)) {
            goto fail_codec;
        }
    } else {
        if (ntasi_cs42l84_build_capture_start(&params, script, RTL_NUMBER_OF(script),
                                              &count, &split) != NTASI_CS42L84_OK) {
            status = STATUS_NOT_SUPPORTED;
            goto fail_clocks;
        }
        status = AppleMcaJackRunScript(Adapter, script, split);
        if (!NT_SUCCESS(status)) {
            goto fail_clocks;
        }
        if (Adapter->J316s) {
            status = AppleMcaJackWaitPll(bus);
            if (!NT_SUCCESS(status)) {
                goto fail_codec;
            }
        } else {
            (VOID)AppleMcaJackWaitPll(bus);
        }
        status = AppleMcaJackRunScript(Adapter, script + split, count - split);
        if (!NT_SUCCESS(status)) {
            goto fail_codec;
        }
        KeStallExecutionProcessor(NTASI_CS42L84_CLOCK_SWITCH_DELAY_US);
    }

    WdfSpinLockAcquire(Adapter->CaptureLock);
    status = AppleMcaDmaStartCapture(Adapter, &Adapter->Mic);
    WdfSpinLockRelease(Adapter->CaptureLock);
    if (!NT_SUCCESS(status)) {
        goto fail_codec;
    }

    Adapter->Telemetry.MicRunning = TRUE;
    return STATUS_SUCCESS;

fail_codec:
    if (ntasi_cs42l84_build_capture_disable(script, RTL_NUMBER_OF(script), &count) ==
        NTASI_CS42L84_OK) {
        NTSTATUS stopStatus = AppleMcaJackRunScript(Adapter, script, count);
        if (Adapter->J316s && !NT_SUCCESS(stopStatus)) {
            (VOID)AppleMcaGpioSetOutputOn(Adapter, NTASI_MCA_RES_GPIO_NUB,
                                          AppleMcaJackResetPin(Adapter), FALSE);
            Adapter->JackReady = FALSE;
        }
    }
fail_clocks:
    AppleMcaJackReleaseClockLocked(Adapter);
    return status;
}

NTSTATUS AppleMcaJackStartCapture(PNTASI_MCA_ADAPTER Adapter, ULONG SampleRate,
                                  ULONG SampleWidth)
{
    NTSTATUS status;

    WdfWaitLockAcquire(Adapter->JackLock, NULL);
    status = AppleMcaJackStartCaptureLocked(Adapter, SampleRate, SampleWidth);
    WdfWaitLockRelease(Adapter->JackLock);
    return status;
}

static VOID AppleMcaJackStopCaptureLocked(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    size_t count = 0;

    if (!Adapter->Mic.Running) {
        return;
    }

    WdfSpinLockAcquire(Adapter->CaptureLock);
    AppleMcaDmaStopCapture(Adapter, &Adapter->Mic);
    WdfSpinLockRelease(Adapter->CaptureLock);

    if (Adapter->JackReady &&
        ntasi_cs42l84_build_capture_disable(script, RTL_NUMBER_OF(script), &count) ==
            NTASI_CS42L84_OK) {
        (VOID)AppleMcaJackRunScript(Adapter, script, count);
    }

    AppleMcaJackReleaseClockLocked(Adapter);
    Adapter->Telemetry.MicRunning = FALSE;
}

VOID AppleMcaJackStopCapture(PNTASI_MCA_ADAPTER Adapter)
{
    WdfWaitLockAcquire(Adapter->JackLock, NULL);
    AppleMcaJackStopCaptureLocked(Adapter);
    WdfWaitLockRelease(Adapter->JackLock);
}

VOID AppleMcaJackDrainLocked(PNTASI_MCA_ADAPTER Adapter)
{
    PNTASI_MCA_CAPTURE cap = &Adapter->Mic;
    ULONG64 first = 0;
    ULONG periods;
    ULONG period_bytes;
    ULONG k;

    if (!cap->Running) {
        return;
    }

    periods = AppleMcaDmaDrain(Adapter, cap, &first);
    if (periods == 0u) {
        return;
    }

    period_bytes = cap->Ring.cfg.period_bytes;

    for (k = 0; k < periods; k++) {
        uint64_t offset = 0;

        if (ntasi_mca_ring_completed_offset(&cap->Ring, first, k, &offset) !=
            NTASI_MCA_DMA_OK) {
            ntasi_mca_ring_fault(&cap->Ring);
            break;
        }
        if (offset + period_bytes > cap->BufferLength) {
            ntasi_mca_ring_fault(&cap->Ring);
            break;
        }

        AppleMcaAcxDeliverLocked(Adapter, (PUCHAR)cap->BufferVa + offset,
                                 NTASI_MCA_MIC_PERIOD_FRAMES);
    }
}
