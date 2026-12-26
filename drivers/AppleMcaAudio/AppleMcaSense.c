/* SPDX-License-Identifier: MIT */
/*
 * AppleMcaAudio I/V sense capture: MCA cluster 0 receive unit A, ADMAC channel
 * 1, twelve interleaved 16-bit channels, in 4096-frame blocks.
 *
 * ==========================================================================
 *                        WHY THIS FILE IS THE POINT
 * ==========================================================================
 * AppleSpeakerSafetyCore implements the voice-coil thermal model that stands in
 * for Asahi's speakersafetyd, and AppleMcaSpeakerSafety wires it to the
 * amplifiers.  Both were finished before this file existed, and both were inert
 * for exactly one reason: nothing fed AppleMcaSafetySubmitSenseBlock().  The
 * supervisor cannot arm without NTASI_SPKSAFE_ARM_MIN_BLOCKS of live sense, and
 * it is deliberately impossible to arm it any other way.  This file is that
 * feed.
 *
 * ==========================================================================
 *              WHAT "LIVE SENSE" MEANS IN THIS BUILD -- READ THIS
 * ==========================================================================
 * The six amplifiers are left in PWR_CTRL = SHUTDOWN with I/V sense powered
 * down, because AppleMcaAmp.c must not change that and this file must not
 * change AppleMcaAmp.c.  So the stream this file captures is expected to be
 * SILENT: the transport is real, the timing is real, the twelve channels are
 * real, and the sample values are zeros.
 *
 * That is honest and it is still worth doing, because it proves the whole
 * chain -- cluster 0 receive SERDES, DMA adapter, SIO DART translation, ADMAC
 * channel 1, ring accounting, block delivery -- end to end, which is the part
 * that has to be right before anything is ever driven.  It is NOT proof that
 * the sensors work.
 *
 * The supervisor already knows the difference.  NTASI_SPKSAFE_TRIP_SENSE_DEAD
 * fires when the driver has asserted output_active and a speaker's mean current
 * stays below NTASI_SPKSAFE_SENSE_FLOOR_MA for NTASI_SPKSAFE_SENSE_DEAD_BLOCKS
 * consecutive blocks.  Nothing in this driver ever asserts output_active, so
 * that check is armed and waiting rather than satisfied.  Any future change
 * that powers the amplifiers gets the check for free, and gets it as a
 * fail-closed trip rather than a silent fail-open.
 */

#include "AppleMcaAudio.h"
#include "AppleMcaSpeakerSafety.h"

NTSTATUS AppleMcaSenseStart(PNTASI_MCA_ADAPTER Adapter)
{
    const struct ntasi_tas2764_amp_desc *amps = AppleMcaTas2764Amps(Adapter);
    ULONG ampCount = AppleMcaTas2764AmpCount(Adapter);
    const struct ntasi_mca_capture_desc *desc;
    uint8_t imon[NTASI_TAS2764_J414S_AMP_COUNT];
    uint8_t vmon[NTASI_TAS2764_J414S_AMP_COUNT];
    ULONG block_bytes;
    NTSTATUS status;
    unsigned int i;

    if (Adapter->Sense.Running) {
        return STATUS_SUCCESS;
    }
    if (!Adapter->DartInstalled) {
        Adapter->Telemetry.SenseStatus = STATUS_DEVICE_NOT_READY;
        return STATUS_DEVICE_NOT_READY;
    }

    Adapter->SenseDesc = ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];
    if (ampCount != NTASI_TAS2764_J414S_AMP_COUNT) {
        Adapter->SenseDesc.channels = ampCount * 2u;
        Adapter->SenseDesc.slot_mask = (1u << (ampCount * 2u)) - 1u;
    }
    desc = &Adapter->SenseDesc;

    /*
     * Cross-check the two descriptions of the same wiring before capturing a
     * single frame: the amplifier inventory's imon/vmon slots and the ADT's
     * sense stream must tile each other exactly.  If they do not, the model
     * would index the interleaved frame with channel numbers that mean
     * something else, which is worse than having no model.
     */
    for (i = 0; i < ampCount; i++) {
        imon[i] = amps[i].imon_slot;
        vmon[i] = amps[i].vmon_slot;
    }
    if (ntasi_mca_capture_check_sense_slots(imon, vmon, ampCount,
                                            desc->channels) != NTASI_MCA_CAPTURE_OK) {
        Adapter->Telemetry.SenseStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (ampCount == NTASI_TAS2764_J414S_AMP_COUNT &&
        desc->channels != ntasi_spksafe_j414s_globals.channels) {
        Adapter->Telemetry.SenseStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (NTASI_MCA_SENSE_PERIOD_FRAMES != ntasi_spksafe_j414s_globals.period) {
        /* One DMA period must be exactly one model block, or a block would
         * straddle a ring wrap. */
        Adapter->Telemetry.SenseStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    status = AppleMcaDmaSetupCapture(Adapter, &Adapter->Sense, desc,
                                     NTASI_MCA_SENSE_PERIOD_FRAMES,
                                     Adapter->SensePeriods, NTASI_MCA_DEFAULT_RATE);
    if (!NT_SUCCESS(status)) {
        Adapter->Telemetry.SenseStatus = status;
        return status;
    }

    /*
     * The staging buffer.  The model must see one contiguous block, and it must
     * see a snapshot: running it directly over the ring would race the
     * controller writing the next period into the same pages.
     */
    block_bytes = NTASI_MCA_SENSE_PERIOD_FRAMES * ntasi_mca_capture_frame_bytes(desc);
    Adapter->SenseBlock = (SHORT *)ExAllocatePool2(POOL_FLAG_NON_PAGED, block_bytes,
                                                   NTASI_MCA_POOL_TAG);
    if (Adapter->SenseBlock == NULL) {
        Adapter->Telemetry.SenseStatus = STATUS_INSUFFICIENT_RESOURCES;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Adapter->SenseBlockFrames = NTASI_MCA_SENSE_PERIOD_FRAMES;

    status = AppleMcaDmaConfigureHardware(Adapter, &Adapter->Sense);
    if (!NT_SUCCESS(status)) {
        Adapter->Telemetry.SenseStatus = status;
        return status;
    }

    status = AppleMcaDmaStartCapture(Adapter, &Adapter->Sense);
    Adapter->Telemetry.SenseStatus = status;
    if (!NT_SUCCESS(status)) {
        return status;
    }

    Adapter->Telemetry.SenseRunning = TRUE;
    return STATUS_SUCCESS;
}

VOID AppleMcaSenseStop(PNTASI_MCA_ADAPTER Adapter)
{
    AppleMcaDmaStopCapture(Adapter, &Adapter->Sense);
    Adapter->Telemetry.SenseRunning = FALSE;

    if (Adapter->SenseBlock != NULL) {
        ExFreePoolWithTag(Adapter->SenseBlock, NTASI_MCA_POOL_TAG);
        Adapter->SenseBlock = NULL;
        Adapter->SenseBlockFrames = 0;
    }
}

VOID AppleMcaSenseDrainLocked(PNTASI_MCA_ADAPTER Adapter)
{
    PNTASI_MCA_CAPTURE cap = &Adapter->Sense;
    ULONG64 first = 0;
    ULONG periods;
    ULONG block_bytes;
    ULONG k;

    if (!cap->Running || Adapter->SenseBlock == NULL) {
        return;
    }

    periods = AppleMcaDmaDrain(Adapter, cap, &first);
    if (periods == 0u) {
        if (cap->Ring.faulted) {
            /*
             * The ring can no longer say which bytes are valid.  Stop feeding
             * the model rather than feeding it something, and take the
             * supervisor down with it: a thermal model with a dead input must
             * not keep reporting the last verdict it computed.
             */
            AppleMcaDmaStopCapture(Adapter, cap);
            Adapter->Telemetry.SenseRunning = FALSE;
            AppleMcaSafetyPanic(Adapter, NTASI_SPKSAFE_TRIP_BAD_SENSE);
        }
        return;
    }

    block_bytes = NTASI_MCA_SENSE_PERIOD_FRAMES *
                  ntasi_mca_capture_frame_bytes(cap->Desc);

    for (k = 0; k < periods; k++) {
        uint64_t offset = 0;

        if (ntasi_mca_ring_completed_offset(&cap->Ring, first, k, &offset) !=
            NTASI_MCA_DMA_OK) {
            ntasi_mca_ring_fault(&cap->Ring);
            break;
        }
        /*
         * Belt and braces: the core already proved the offset lies inside the
         * buffer, but this is the last statement before a length is used to
         * index memory the thermal model will read.
         */
        if (offset + block_bytes > cap->BufferLength) {
            ntasi_mca_ring_fault(&cap->Ring);
            break;
        }

        RtlCopyMemory(Adapter->SenseBlock, (PUCHAR)cap->BufferVa + offset,
                      block_bytes);

        AppleMcaSafetySubmitSenseBlock(Adapter, Adapter->SenseBlock,
                                       NTASI_MCA_SENSE_PERIOD_FRAMES,
                                       cap->SampleRate);

        if (Adapter->SenseBlocksSubmitted < 0xFFFFFFFFu) {
            Adapter->SenseBlocksSubmitted++;
        }
    }

    Adapter->Telemetry.SenseBlocksSubmitted = Adapter->SenseBlocksSubmitted;

    /*
     * Arm once the supervisor's own minimum has been met.  Arming is refused
     * by the core if it disagrees about how many blocks it has seen, which is
     * why this is a request and not an assignment.
     */
    if (!Adapter->SafetyArmed &&
        Adapter->SenseBlocksSubmitted >= NTASI_SPKSAFE_ARM_MIN_BLOCKS) {
        Adapter->SafetyArmed = AppleMcaSafetyArm(Adapter);
        Adapter->Telemetry.SafetyArmed = Adapter->SafetyArmed;
    }
}
