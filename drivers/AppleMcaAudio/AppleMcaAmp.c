/* SPDX-License-Identifier: MIT */
/*
 * AppleMcaAudio amplifier layer: the six TAS2764/SN012776 amps on i2c1/i2c3.
 *
 * All register content comes from AppleTas2764Core, which is host-tested and
 * enforces the safety clamps.  This file only sequences I2C transfers and
 * reads state back.  Nothing here unmutes an amplifier: every path leaves
 * PWR_CTRL in SHUTDOWN.  See drivers/AppleMcaAudio/README.md section 8.
 */

#include "AppleMcaAudio.h"
#include "AppleMcaSpeakerSafety.h"

static PVOID AppleMcaBusFor(PNTASI_MCA_ADAPTER Adapter, UCHAR BusIndex)
{
    switch (BusIndex) {
    case 1: return Adapter->Mapped[NTASI_MCA_RES_I2C1];
    case 3: return Adapter->Mapped[NTASI_MCA_RES_I2C3];
    default: return NULL;
    }
}

static NTSTATUS AppleMcaAmpWriteReg(PVOID Bus, UCHAR Address, UCHAR Reg, UCHAR Value)
{
    UCHAR payload[2];

    payload[0] = Reg;
    payload[1] = Value;
    return AppleMcaI2cWrite(Bus, Address, payload, 2);
}

static NTSTATUS AppleMcaAmpSelectPage(PVOID Bus, UCHAR Address, UCHAR Page)
{
    return AppleMcaAmpWriteReg(Bus, Address, NTASI_TAS2764_PAGE_SELECT_REG, Page);
}

/*
 * Push one write script, tracking the current page so a page select is only
 * emitted when it actually changes.  The script is audited first: a script that
 * would violate a clamp is refused before a single byte goes on the wire.
 */
static NTSTATUS AppleMcaAmpRunScript(PVOID Bus, UCHAR Address,
                                    const struct ntasi_tas2764_write *writes,
                                    size_t count)
{
    UCHAR page = 0xFF; /* unknown */
    size_t i;
    NTSTATUS status;

    if (ntasi_tas2764_audit_script(writes, count) != NTASI_TAS2764_OK)
        return STATUS_CONTENT_BLOCKED;

    for (i = 0; i < count; i++) {
        const struct ntasi_tas2764_write *w = &writes[i];

        if (w->page != page) {
            status = AppleMcaAmpSelectPage(Bus, Address, w->page);
            if (!NT_SUCCESS(status))
                return status;
            page = w->page;
        }

        /* A page-select entry inside the script is already satisfied. */
        if (w->reg == NTASI_TAS2764_PAGE_SELECT_REG && w->value == page)
            continue;

        status = AppleMcaAmpWriteReg(Bus, Address, w->reg, w->value);
        if (!NT_SUCCESS(status))
            return status;

        /* SW_RST returns the part to page 0 and takes a moment. */
        if (w->page == 0 && w->reg == NTASI_TAS2764_REG_SW_RST) {
            KeStallExecutionProcessor(NTASI_MCA_RESET_SETTLE_US);
            page = 0;
        }
    }

    return STATUS_SUCCESS;
}

/*
 * Bring the shared SDZ line up and see which amplifiers answer.  The amps do
 * not respond to I2C while held in shutdown, so this necessarily raises SDZ --
 * but raising SDZ does not make sound: the output stage is separately gated by
 * PWR_CTRL, which is SHUTDOWN out of reset.
 */
static NTSTATUS AppleMcaAmpRunScript5770(PVOID Bus, UCHAR Address,
                                         const struct ntasi_tas5770_write *writes,
                                         size_t count)
{
    UCHAR page = 0xFF;
    size_t i;
    NTSTATUS status;

    if (ntasi_tas5770_audit_script(writes, count) != NTASI_TAS5770_OK)
        return STATUS_CONTENT_BLOCKED;

    for (i = 0; i < count; i++) {
        const struct ntasi_tas5770_write *w = &writes[i];

        if (w->page != page) {
            status = AppleMcaAmpSelectPage(Bus, Address, w->page);
            if (!NT_SUCCESS(status))
                return status;
            page = w->page;
        }
        if (w->reg == NTASI_TAS5770_PAGE_SELECT_REG && w->value == page)
            continue;
        status = AppleMcaAmpWriteReg(Bus, Address, w->reg, w->value);
        if (!NT_SUCCESS(status))
            return status;
        if (w->page == 0 && w->reg == NTASI_TAS5770_REG_SW_RST) {
            KeStallExecutionProcessor(NTASI_MCA_RESET_SETTLE_US);
            page = 0;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleMcaAmpProbeAll(PNTASI_MCA_ADAPTER Adapter)
{
    unsigned int i;
    NTSTATUS status;

    if (Adapter->IsT8103) {
        status = AppleMcaGpioSetOutput(Adapter, NTASI_MCA_T8103_GPIO_SPEAKER_RESET, TRUE);
        if (!NT_SUCCESS(status))
            return status;
        KeStallExecutionProcessor(NTASI_MCA_SDZ_SETTLE_US);
        Adapter->Telemetry.AmpProbeMask = 0;

        for (i = 0; i < NTASI_TAS5770_J313_AMP_COUNT; i++) {
            const struct ntasi_tas5770_amp_desc *amp = &ntasi_tas5770_j313_amps[i];
            PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);
            UCHAR rev = 0;
            UCHAR temp = 0;

            if (bus == NULL)
                continue;
            if (!NT_SUCCESS(AppleMcaAmpSelectPage(bus, amp->i2c_addr, 0)))
                continue;
            if (NT_SUCCESS(AppleMcaI2cReadReg(bus, amp->i2c_addr, NTASI_TAS5770_REG_REV_ID,
                                              &rev))) {
                Adapter->Telemetry.AmpProbeMask |= (1u << i);
                (VOID)AppleMcaI2cReadReg(bus, amp->i2c_addr, NTASI_TAS5770_REG_TEMP_MSB,
                                         &temp);
                Adapter->Telemetry.AmpTemp[i] = temp;
                (VOID)AppleMcaI2cReadReg(bus, amp->i2c_addr, NTASI_TAS5770_REG_INT_LTCH0,
                                         &Adapter->Telemetry.AmpLatchedFault[i]);
            }
        }
        return (Adapter->Telemetry.AmpProbeMask == 0) ? STATUS_DEVICE_DOES_NOT_EXIST
                                                      : STATUS_SUCCESS;
    }

    status = AppleMcaGpioSetOutput(Adapter, AppleMcaSpeakerSdzPin(Adapter), TRUE);
    if (!NT_SUCCESS(status))
        return status;

    /* DT startup-delay-us = 5000 on the SDZ regulator. */
    KeStallExecutionProcessor(NTASI_MCA_SDZ_SETTLE_US);

    Adapter->Telemetry.AmpProbeMask = 0;

    {
        const struct ntasi_tas2764_amp_desc *amps = AppleMcaTas2764Amps(Adapter);
        ULONG ampCount = AppleMcaTas2764AmpCount(Adapter);

        for (i = 0; i < ampCount; i++) {
            const struct ntasi_tas2764_amp_desc *amp = &amps[i];
            PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);
            UCHAR value = 0;
            ULONG attempt;

            if (bus == NULL)
                continue;

            for (attempt = 0; attempt < 2u; attempt++) {
                if (!NT_SUCCESS(AppleMcaAmpSelectPage(bus, amp->i2c_addr, 0))) {
                    KeStallExecutionProcessor(2000);
                    continue;
                }
                /*
                 * TEMP (page 0, 0x56) is a good liveness probe: it is volatile, so a
                 * plausible value cannot come from a stale cache, and reading it has no
                 * side effects.  A raw 0 means "no reading yet", which still proves the
                 * part acknowledged.
                 */
                if (NT_SUCCESS(AppleMcaI2cReadReg(bus, amp->i2c_addr,
                                                  NTASI_TAS2764_REG_TEMP, &value))) {
                    Adapter->Telemetry.AmpProbeMask |= (1u << i);
                    Adapter->Telemetry.AmpTemp[i] = value;

                    (VOID)AppleMcaI2cReadReg(bus, amp->i2c_addr,
                                             NTASI_TAS2764_REG_INT_LTCH0,
                                             &Adapter->Telemetry.AmpLatchedFault[i]);
                    break;
                }
                KeStallExecutionProcessor(2000);
            }
        }
    }

    if (Adapter->Telemetry.AmpProbeMask == 0)
        return STATUS_DEVICE_DOES_NOT_EXIST;

    return STATUS_SUCCESS;
}

NTSTATUS AppleMcaAmpInitAll(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_tas2764_write script[NTASI_TAS2764_MAX_INIT_WRITES];
    struct ntasi_tas2764_init_params params;
    unsigned int i;
    NTSTATUS first_error = STATUS_SUCCESS;

    if (Adapter->IsT8103) {
        struct ntasi_tas5770_write s5770[NTASI_TAS5770_MAX_INIT_WRITES];
        struct ntasi_tas5770_init_params p5770;

        for (i = 0; i < NTASI_TAS5770_J313_AMP_COUNT; i++) {
            const struct ntasi_tas5770_amp_desc *amp = &ntasi_tas5770_j313_amps[i];
            PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);
            size_t count = 0;
            NTSTATUS status;

            if (bus == NULL || (Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0)
                continue;

            RtlZeroMemory(&p5770, sizeof(p5770));
            p5770.amp = amp;
            p5770.sample_rate = NTASI_MCA_DEFAULT_RATE;
            p5770.sample_width = 32u;
            p5770.slot_width = 32u;
            p5770.slots = 2u;
            p5770.amp_gain = NTASI_TAS5770_AMP_GAIN_MAX;
            p5770.dvc = NTASI_TAS5770_DVC_LOCKED;
            p5770.enable_sense = false;

            if (ntasi_tas5770_build_init_script(&p5770, s5770, RTL_NUMBER_OF(s5770),
                                                &count) != NTASI_TAS5770_OK) {
                first_error = STATUS_INVALID_DEVICE_STATE;
                continue;
            }
            status = AppleMcaAmpRunScript5770(bus, amp->i2c_addr, s5770, count);
            if (!NT_SUCCESS(status)) {
                if (NT_SUCCESS(first_error))
                    first_error = status;
                continue;
            }

            (VOID)AppleMcaAmpSelectPage(bus, amp->i2c_addr, 0);
            (VOID)AppleMcaI2cReadReg(bus, amp->i2c_addr, NTASI_TAS5770_REG_DVC,
                                     &Adapter->Telemetry.AmpDvcReadback[i]);
            (VOID)AppleMcaI2cReadReg(bus, amp->i2c_addr, NTASI_TAS5770_REG_PLAY_CFG0,
                                     &Adapter->Telemetry.AmpGainReadback[i]);

            if (Adapter->Telemetry.AmpDvcReadback[i] < NTASI_TAS5770_DVC_FLOOR ||
                (Adapter->Telemetry.AmpGainReadback[i] & NTASI_TAS5770_AMP_GAIN_MASK) >
                    NTASI_TAS5770_AMP_GAIN_MAX) {
                (VOID)AppleMcaGpioSetOutput(Adapter, NTASI_MCA_T8103_GPIO_SPEAKER_RESET,
                                            FALSE);
                Adapter->Telemetry.LastError = STATUS_DEVICE_HARDWARE_ERROR;
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
        }
        if (NT_SUCCESS(first_error))
            Adapter->Telemetry.AmpsInitialised = TRUE;
        return first_error;
    }

    {
        const struct ntasi_tas2764_amp_desc *amps = AppleMcaTas2764Amps(Adapter);
        ULONG ampCount = AppleMcaTas2764AmpCount(Adapter);

    for (i = 0; i < ampCount; i++) {
        const struct ntasi_tas2764_amp_desc *amp = &amps[i];
        PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);
        size_t count = 0;
        NTSTATUS status;
        int rc;

        if (bus == NULL || (Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0)
            continue;

        RtlZeroMemory(&params, sizeof(params));
        params.amp = amp;
        params.sample_rate = NTASI_MCA_DEFAULT_RATE;
        params.sample_width = NTASI_MCA_DEFAULT_BITS;
        params.slot_width = NTASI_MCA_J414S_SLOT_WIDTH;
        params.bclk_ratio = NTASI_MCA_J414S_BCLK_RATIO_SECONDARY;
        params.amp_gain = NTASI_TAS2764_AMP_GAIN_MAX; /* the J314/J414 value, 15 */
        /*
         * Resting digital volume.  Asahi's locked default, not the -20 dB
         * "safe level": Windows has no speakersafetyd, so the quieter of the
         * two is the correct resting state.  See docs section 8.
         */
        params.dvc = NTASI_TAS2764_DVC_LOCKED;
        params.enable_sense = true;
        params.apply_quirks = true;

        {
            uint32_t slots = 0;
            uint32_t mask = 0;

            if (ntasi_mca_fe_tdm_params(params.bclk_ratio, &slots, &mask) != NTASI_MCA_OK)
                return STATUS_INVALID_DEVICE_STATE;
            params.slots = slots;
        }

        rc = ntasi_tas2764_build_init_script(&params, script, RTL_NUMBER_OF(script),
                                             &count);
        if (rc != NTASI_TAS2764_OK) {
            first_error = STATUS_INVALID_DEVICE_STATE;
            continue;
        }

        status = AppleMcaAmpRunScript(bus, amp->i2c_addr, script, count);
        if (!NT_SUCCESS(status)) {
            if (NT_SUCCESS(first_error))
                first_error = status;
            continue;
        }

        /*
         * Read the two safety-critical registers back.  A part that did not
         * take the clamp is a part we must not leave enabled, so a mismatch
         * is escalated rather than logged.
         */
        (VOID)AppleMcaAmpSelectPage(bus, amp->i2c_addr, 0);
        (VOID)AppleMcaI2cReadReg(bus, amp->i2c_addr, NTASI_TAS2764_REG_DVC,
                                 &Adapter->Telemetry.AmpDvcReadback[i]);
        (VOID)AppleMcaI2cReadReg(bus, amp->i2c_addr, NTASI_TAS2764_REG_CHNL_0,
                                 &Adapter->Telemetry.AmpGainReadback[i]);

        if (Adapter->Telemetry.AmpDvcReadback[i] < NTASI_TAS2764_DVC_FLOOR ||
            ((Adapter->Telemetry.AmpGainReadback[i] & NTASI_TAS2764_CHNL_0_GAIN_MASK) >>
             NTASI_TAS2764_CHNL_0_GAIN_SHIFT) > NTASI_TAS2764_AMP_GAIN_MAX) {
            /*
             * The clamp did not stick.  Do not proceed: drop SDZ, which removes
             * the amplifiers' supply entirely.
             */
            (VOID)AppleMcaGpioSetOutput(Adapter, AppleMcaSpeakerSdzPin(Adapter), FALSE);
            Adapter->Telemetry.LastError = STATUS_DEVICE_HARDWARE_ERROR;
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    }

    if (NT_SUCCESS(first_error))
        Adapter->Telemetry.AmpsInitialised = TRUE;

    return first_error;
}

/*
 * SHUTDOWN -> MUTE, with I/V sense powered UP, on every probed amplifier.
 *
 * This makes no sound and it is the step that turns the thermal supervisor
 * from a model running on zeros into a model running on measurements.  While
 * the amplifiers sit in SHUTDOWN their sense ADCs are off and MCA cluster 0's
 * twelve receive channels carry nothing but zeros -- which the supervisor will
 * happily arm on, because arming only requires that blocks are arriving.  See
 * the boxed warning in SPEAKER_SAFETY.md section 3.4: armed is not protected.
 *
 * Takes no render authorisation token, deliberately.  MUTE is silent, and
 * requiring permission to start measuring would make the measurement depend on
 * the thing it exists to justify.
 *
 * The DVC written here is whatever the supervisor currently wants, not a
 * constant: if the model has already decided on maximum attenuation, the part
 * must not come out of shutdown any louder than that.
 */
NTSTATUS AppleMcaAmpSenseArmAll(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_tas2764_write script[8];
    unsigned int i;
    NTSTATUS first_error = STATUS_SUCCESS;
    BOOLEAN any = FALSE;

    if (!Adapter->Telemetry.AmpsInitialised)
        return STATUS_INVALID_DEVICE_STATE;

    if (Adapter->IsT8103) {
        struct ntasi_tas5770_write s5770[4];
        for (i = 0; i < NTASI_TAS5770_J313_AMP_COUNT; i++) {
            const struct ntasi_tas5770_amp_desc *amp = &ntasi_tas5770_j313_amps[i];
            PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);
            size_t count = 0;
            NTSTATUS status;

            if (bus == NULL || (Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0)
                continue;
            if (ntasi_tas5770_build_mute_script(NTASI_TAS5770_DVC_LOCKED, false, s5770,
                                                RTL_NUMBER_OF(s5770), &count) !=
                NTASI_TAS5770_OK) {
                first_error = STATUS_INVALID_DEVICE_STATE;
                continue;
            }
            status = AppleMcaAmpRunScript5770(bus, amp->i2c_addr, s5770, count);
            if (!NT_SUCCESS(status)) {
                if (NT_SUCCESS(first_error))
                    first_error = status;
                continue;
            }
            any = TRUE;
        }
        if (any) {
            KeStallExecutionProcessor(3000);
            Adapter->Telemetry.AmpsSenseArmed = TRUE;
        }
        return first_error;
    }

    {
        const struct ntasi_tas2764_amp_desc *amps = AppleMcaTas2764Amps(Adapter);
        ULONG ampCount = AppleMcaTas2764AmpCount(Adapter);

    for (i = 0; i < ampCount; i++) {
        const struct ntasi_tas2764_amp_desc *amp = &amps[i];
        PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);
        size_t count = 0;
        NTSTATUS status;

        if (bus == NULL || (Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0)
            continue;

        if (ntasi_tas2764_build_sense_arm_script(
                ntasi_spksafe_supervisor_dvc(&Adapter->Safety, i), script,
                RTL_NUMBER_OF(script), &count) != NTASI_TAS2764_OK) {
            first_error = STATUS_INVALID_DEVICE_STATE;
            continue;
        }

        status = AppleMcaAmpRunScript(bus, amp->i2c_addr, script, count);
        if (!NT_SUCCESS(status)) {
            if (NT_SUCCESS(first_error))
                first_error = status;
            continue;
        }
        any = TRUE;
    }
    }

    if (any) {
        /* 2-3 ms for the sense ADCs to settle, mirroring the shutdown script's
         * own MUTE settle time. */
        KeStallExecutionProcessor(3000);
        Adapter->Telemetry.AmpsSenseArmed = TRUE;
    }

    return first_error;
}

/*
 * MUTE -> ACTIVE.
 *
 * ==========================================================================
 * THIS IS THE ONLY FUNCTION IN THE DRIVER THAT CAN MAKE A SOUND
 * ==========================================================================
 * It takes a render authorisation token by value and refuses without a live
 * one.  The token has a single constructor, ntasi_mca_render_authorise(),
 * whose only input is the supervisor's own answer, and it expires after
 * NTASI_MCA_RENDER_AUTH_TTL_100NS -- so "we were permitted a moment ago" is
 * not permission here either.
 *
 * The token is re-validated inside this function rather than only at the call
 * site, because the call site is where a future edit would be tempted to hoist
 * the check out of a loop.
 */
NTSTATUS AppleMcaAmpOutputEnableAll(PNTASI_MCA_ADAPTER Adapter,
                                    struct ntasi_mca_render_auth Auth)
{
    struct ntasi_tas2764_write script[8];
    unsigned int i;
    NTSTATUS first_error = STATUS_SUCCESS;
    BOOLEAN any = FALSE;

    if (!ntasi_mca_render_auth_valid(&Auth, AppleMcaSafetyNow()))
        return STATUS_ACCESS_DENIED;
    if (!Adapter->Telemetry.AmpsSenseArmed)
        return STATUS_INVALID_DEVICE_STATE;

    if (Adapter->IsT8103)
        return STATUS_ACCESS_DENIED;

    {
        const struct ntasi_tas2764_amp_desc *amps = AppleMcaTas2764Amps(Adapter);
        ULONG ampCount = AppleMcaTas2764AmpCount(Adapter);

    for (i = 0; i < ampCount; i++) {
        const struct ntasi_tas2764_amp_desc *amp = &amps[i];
        PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);
        size_t count = 0;
        NTSTATUS status;

        if (bus == NULL || (Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0)
            continue;

        if (ntasi_tas2764_build_output_enable_script(
                ntasi_spksafe_supervisor_dvc(&Adapter->Safety, i), script,
                RTL_NUMBER_OF(script), &count) != NTASI_TAS2764_OK) {
            first_error = STATUS_INVALID_DEVICE_STATE;
            continue;
        }

        status = AppleMcaAmpRunScript(bus, amp->i2c_addr, script, count);
        if (!NT_SUCCESS(status)) {
            if (NT_SUCCESS(first_error))
                first_error = status;
            continue;
        }
        any = TRUE;
    }
    }

    if (any) {
        KeStallExecutionProcessor(7000); /* 6-7 ms output ramp */
        Adapter->Telemetry.AmpsOutputActive = TRUE;
    }

    return first_error;
}

static VOID AppleMcaAmpT8103FaultLocked(PNTASI_MCA_ADAPTER Adapter, NTSTATUS Status)
{
    AppleMcaSafetyPanicLocked(Adapter, NTASI_SPKSAFE_TRIP_INTERNAL);
    Adapter->Telemetry.LastError = Status;
}

NTSTATUS AppleMcaAmpApplyT8103CeilingLocked(PNTASI_MCA_ADAPTER Adapter)
{
    UCHAR dvc = ntasi_tas5770_dvc_for_ceiling(Adapter->Sgv2.granted_ceiling_cdb);
    unsigned int i;

    if (!Adapter->Telemetry.AmpsOutputActive)
        return STATUS_SUCCESS;

    for (i = 0; i < NTASI_TAS5770_J313_AMP_COUNT; i++) {
        const struct ntasi_tas5770_amp_desc *amp = &ntasi_tas5770_j313_amps[i];
        PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);
        NTSTATUS status;

        if ((Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0 ||
            Adapter->SafetyProgrammedDvc[i] == dvc)
            continue;
        status = bus != NULL ? AppleMcaAmpSelectPage(bus, amp->i2c_addr, 0)
                             : STATUS_DEVICE_NOT_READY;
        if (NT_SUCCESS(status))
            status = AppleMcaAmpWriteReg(bus, amp->i2c_addr, NTASI_TAS5770_REG_DVC, dvc);
        if (!NT_SUCCESS(status)) {
            Adapter->SafetyProgrammedDvc[i] = 0xFF;
            AppleMcaAmpT8103FaultLocked(Adapter, status);
            return status;
        }
        Adapter->SafetyProgrammedDvc[i] = dvc;
        Adapter->Telemetry.AmpDvcReadback[i] = dvc;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleMcaAmpOutputEnableT8103(PNTASI_MCA_ADAPTER Adapter)
{
#ifdef NTASI_J313_ATSP_AUDIBLE
    struct ntasi_tas5770_write s5770[4];
    unsigned int i;
    NTSTATUS first_error = STATUS_SUCCESS;
    BOOLEAN any = FALSE;
    UCHAR dvc;

    WdfSpinLockAcquire(Adapter->HwLock);
    if (!Adapter->IsT8103 || !Adapter->HardwareReady || !Adapter->AcxRenderStreamRunning ||
        !Adapter->Atsp.initialised ||
        !Adapter->Telemetry.AmpsSenseArmed || !Adapter->Telemetry.RenderPortConnected ||
        Adapter->Safety.tripped ||
        !ntasi_sgv2_audible_permitted(&Adapter->Sgv2, AppleMcaSafetyNow())) {
        WdfSpinLockRelease(Adapter->HwLock);
        return STATUS_ACCESS_DENIED;
    }
    dvc = ntasi_tas5770_dvc_for_ceiling(Adapter->Sgv2.granted_ceiling_cdb);

    for (i = 0; i < NTASI_TAS5770_J313_AMP_COUNT; i++) {
        const struct ntasi_tas5770_amp_desc *amp = &ntasi_tas5770_j313_amps[i];
        PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);
        size_t count = 0;
        NTSTATUS status;

        if ((Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0)
            continue;
        if (bus == NULL)
            status = STATUS_DEVICE_NOT_READY;
        else if (ntasi_tas5770_build_output_enable_script(dvc, false, s5770,
                                                         RTL_NUMBER_OF(s5770), &count) !=
                 NTASI_TAS5770_OK)
            status = STATUS_INVALID_DEVICE_STATE;
        else
            status = AppleMcaAmpRunScript5770(bus, amp->i2c_addr, s5770, count);
        if (!NT_SUCCESS(status)) {
            Adapter->SafetyProgrammedDvc[i] = 0xFF;
            first_error = status;
            break;
        }
        Adapter->SafetyProgrammedDvc[i] = dvc;
        Adapter->Telemetry.AmpDvcReadback[i] = dvc;
        any = TRUE;
    }
    Adapter->Telemetry.AmpsOutputActive = any;
    if (!NT_SUCCESS(first_error) || !any) {
        if (NT_SUCCESS(first_error))
            first_error = STATUS_DEVICE_NOT_READY;
        AppleMcaAmpT8103FaultLocked(Adapter, first_error);
        WdfSpinLockRelease(Adapter->HwLock);
        return first_error;
    }
    WdfSpinLockRelease(Adapter->HwLock);

    if (any) {
        KeStallExecutionProcessor(7000);
        WdfSpinLockAcquire(Adapter->HwLock);
        for (i = 0; i < NTASI_TAS5770_J313_AMP_COUNT; i++) {
            const struct ntasi_tas5770_amp_desc *amp = &ntasi_tas5770_j313_amps[i];
            PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);

            if (bus == NULL || (Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0)
                continue;
            (VOID)AppleMcaAmpSelectPage(bus, amp->i2c_addr, 0);
            (VOID)AppleMcaI2cReadReg(bus, amp->i2c_addr, NTASI_TAS5770_REG_TEMP_MSB,
                                     &Adapter->Telemetry.AmpTemp[i]);
            (VOID)AppleMcaI2cReadReg(bus, amp->i2c_addr, NTASI_TAS5770_REG_INT_LTCH0,
                                     &Adapter->Telemetry.AmpLatchedFault[i]);
        }
        WdfSpinLockRelease(Adapter->HwLock);
    }
    return first_error;
#else
    UNREFERENCED_PARAMETER(Adapter);
    return STATUS_NOT_SUPPORTED;
#endif
}

/* Caller holds HwLock. Try all amplifiers, even when one write fails. */
NTSTATUS AppleMcaAmpMuteT8103Locked(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_tas5770_write s5770[4];
    NTSTATUS first_error = STATUS_SUCCESS;
    unsigned int i;

    if (!Adapter->Telemetry.AmpsOutputActive)
        return STATUS_SUCCESS;

    for (i = 0; i < NTASI_TAS5770_J313_AMP_COUNT; i++) {
        const struct ntasi_tas5770_amp_desc *amp = &ntasi_tas5770_j313_amps[i];
        PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);
        size_t count = 0;
        NTSTATUS status;

        if ((Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0)
            continue;
        if (bus == NULL)
            status = STATUS_DEVICE_NOT_READY;
        else if (ntasi_tas5770_build_mute_script(NTASI_TAS5770_DVC_LOCKED, false,
                                                s5770, RTL_NUMBER_OF(s5770), &count) !=
                 NTASI_TAS5770_OK)
            status = STATUS_INVALID_DEVICE_STATE;
        else
            status = AppleMcaAmpRunScript5770(bus, amp->i2c_addr, s5770, count);
        if (NT_SUCCESS(status)) {
            Adapter->SafetyProgrammedDvc[i] = NTASI_TAS5770_DVC_LOCKED;
            Adapter->Telemetry.AmpDvcReadback[i] = NTASI_TAS5770_DVC_LOCKED;
        } else {
            Adapter->SafetyProgrammedDvc[i] = 0xFF;
            if (NT_SUCCESS(first_error))
                first_error = status;
        }
    }
    if (NT_SUCCESS(first_error))
        Adapter->Telemetry.AmpsOutputActive = FALSE;
    else
        AppleMcaAmpT8103FaultLocked(Adapter, first_error);
    return first_error;
}

/* ACTIVE -> MUTE. Allow the ramp to settle before ordinary stream teardown. */
NTSTATUS AppleMcaAmpOutputDisableAll(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_tas2764_write script[8];
    unsigned int i;

    if (Adapter->IsT8103) {
        BOOLEAN active;
        NTSTATUS status;

        WdfSpinLockAcquire(Adapter->HwLock);
        active = Adapter->Telemetry.AmpsOutputActive;
        status = AppleMcaAmpMuteT8103Locked(Adapter);
        WdfSpinLockRelease(Adapter->HwLock);
        if (active)
            KeStallExecutionProcessor(7000);
        return status;
    }

    if (!Adapter->Telemetry.AmpsOutputActive)
        return STATUS_SUCCESS;

    {
        const struct ntasi_tas2764_amp_desc *amps = AppleMcaTas2764Amps(Adapter);
        ULONG ampCount = AppleMcaTas2764AmpCount(Adapter);

    for (i = 0; i < ampCount; i++) {
        const struct ntasi_tas2764_amp_desc *amp = &amps[i];
        PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);
        size_t count = 0;

        if (bus == NULL || (Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0)
            continue;

        /* Back to MUTE at the locked attenuation, not at whatever the model
         * last allowed: the stream is over, so the quietest setting is the
         * correct one. */
        if (ntasi_tas2764_build_sense_arm_script(NTASI_TAS2764_DVC_LOCKED, script,
                                                 RTL_NUMBER_OF(script),
                                                 &count) != NTASI_TAS2764_OK)
            continue;

        (VOID)AppleMcaAmpRunScript(bus, amp->i2c_addr, script, count);
    }
    }

    KeStallExecutionProcessor(7000);
    Adapter->Telemetry.AmpsOutputActive = FALSE;
    return STATUS_SUCCESS;
}

VOID AppleMcaAmpShutdownAll(PNTASI_MCA_ADAPTER Adapter)
{
    struct ntasi_tas2764_write script[8];
    size_t count = 0;
    unsigned int i;

    if (Adapter->IsT8103) {
        struct ntasi_tas5770_write s5770[4];
        if (ntasi_tas5770_build_shutdown_script(s5770, RTL_NUMBER_OF(s5770), &count) ==
            NTASI_TAS5770_OK) {
            for (i = 0; i < NTASI_TAS5770_J313_AMP_COUNT; i++) {
                const struct ntasi_tas5770_amp_desc *amp = &ntasi_tas5770_j313_amps[i];
                PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);

                if (bus == NULL || (Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0)
                    continue;
                (VOID)AppleMcaAmpRunScript5770(bus, amp->i2c_addr, s5770, 3u);
                KeStallExecutionProcessor(7000);
                (VOID)AppleMcaAmpRunScript5770(bus, amp->i2c_addr, s5770 + 3u,
                                               count - 3u);
                KeStallExecutionProcessor(3000);
            }
        }
        (VOID)AppleMcaGpioSetOutput(Adapter, NTASI_MCA_T8103_GPIO_SPEAKER_RESET, FALSE);
        Adapter->Telemetry.AmpsInitialised = FALSE;
        Adapter->Telemetry.AmpsSenseArmed = FALSE;
        Adapter->Telemetry.AmpsOutputActive = FALSE;
        return;
    }

    if (ntasi_tas2764_build_shutdown_script(script, RTL_NUMBER_OF(script), &count) !=
        NTASI_TAS2764_OK)
        return;

    {
        const struct ntasi_tas2764_amp_desc *amps = AppleMcaTas2764Amps(Adapter);
        ULONG ampCount = AppleMcaTas2764AmpCount(Adapter);

    for (i = 0; i < ampCount; i++) {
        const struct ntasi_tas2764_amp_desc *amp = &amps[i];
        PVOID bus = AppleMcaBusFor(Adapter, amp->bus_index);

        if (bus == NULL || (Adapter->Telemetry.AmpProbeMask & (1u << i)) == 0)
            continue;

        /*
         * The script is ACTIVE -> MUTE -> SHUTDOWN with mandated delays between
         * the steps (tas2764 output ramp).  Run the first two writes, stall, run
         * the rest, stall.
         */
        (VOID)AppleMcaAmpRunScript(bus, amp->i2c_addr, script, 3);
        KeStallExecutionProcessor(7000); /* 6-7 ms ramp-down */
        (VOID)AppleMcaAmpRunScript(bus, amp->i2c_addr, script + 3, count - 3);
        KeStallExecutionProcessor(3000); /* 2-3 ms settle */
    }
    }

    /* Finally remove the shared supply.  Everything the parts knew -- clamps
     * included -- is gone with it, which is why the resume path re-runs the
     * whole init rather than replaying a cache. */
    (VOID)AppleMcaGpioSetOutput(Adapter, AppleMcaSpeakerSdzPin(Adapter), FALSE);
    Adapter->Telemetry.AmpsInitialised = FALSE;
    Adapter->Telemetry.AmpsSenseArmed = FALSE;
    Adapter->Telemetry.AmpsOutputActive = FALSE;
}
