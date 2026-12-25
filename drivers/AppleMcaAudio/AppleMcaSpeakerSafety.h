/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_SPEAKER_SAFETY_H
#define NTASI_APPLE_MCA_SPEAKER_SAFETY_H

/*
 * Driver-side wiring for AppleSpeakerSafetyCore: the timer, the I2C polling,
 * the DVC programming and the panic path.
 *
 * The split is deliberate.  AppleSpeakerSafetyCore.c is pure arithmetic and is
 * exercised bit-exactly by host tests.  This file is the part that cannot be
 * host-tested because it talks to hardware, so it is kept as small and as
 * obviously-correct as possible: it makes no decisions of its own, it only
 * carries evidence into the core and carries the core's verdict out to the
 * amplifiers.
 *
 * THE CONTRACT EVERY OUTPUT PATH MUST HONOUR
 * ------------------------------------------
 *   1. Call AppleMcaSafetyStart() before anything is powered.
 *   2. Run the I/V sense capture and feed AppleMcaSafetySubmitSenseBlock()
 *      for at least NTASI_SPKSAFE_ARM_MIN_BLOCKS blocks with the amplifiers
 *      still muted.
 *   3. Call AppleMcaSafetyArm().  If it returns FALSE, there is no protection
 *      and no sound may be produced, ever, until the device is restarted.
 *   4. Before EVERY buffer that would be handed to the amplifiers, call
 *      AppleMcaSafetyRenderPermitted().  There is no cached permission.
 *   5. Keep feeding sense blocks.  A gap longer than NTASI_SPKSAFE_LEASE_MS
 *      re-clamps the amplifiers from the watchdog timer, whatever the render
 *      path thinks it is doing.
 */

#include "AppleMcaAudio.h"
#include "AppleSpeakerSafetyCore.h"

/*
 * How often the watchdog timer runs.  Must be well under
 * NTASI_SPKSAFE_LEASE_MS so a missed sense block is noticed inside the lease
 * rather than one whole lease late.
 */
#define NTASI_MCA_SAFETY_TIMER_MS      50u
#define NTASI_MCA_SAFETY_IDLE_TIMER_MS 500u

/*
 * The supervisor's timebase, in 100 ns units.  Exported because the render
 * authorisation token's expiry is compared against it: a token minted from one
 * clock and checked against another would be a TTL that means nothing, so
 * every caller in the driver reads the time from here and nowhere else.
 */
ULONG64 AppleMcaSafetyNow(VOID);

/* Prepare the supervisor and start the watchdog timer.  Safe to call before
 * any hardware is powered; the supervisor starts closed. */
NTSTATUS AppleMcaSafetyStart(PNTASI_MCA_ADAPTER Adapter);

/* Stop the watchdog and leave every amplifier at maximum attenuation. */
VOID AppleMcaSafetyStop(PNTASI_MCA_ADAPTER Adapter);

/* Ensure the safety watchdog timer is armed at 50 ms when audio starts or display wakes. */
VOID AppleMcaSafetyKickTimer(PNTASI_MCA_ADAPTER Adapter);

/*
 * Hand the supervisor one block of interleaved I/V sense frames from MCA
 * cluster 0's receive path.  `Frames` is FrameCount * 12 int16 samples.
 * Programs the resulting DVC values over I2C before returning, so the
 * attenuation the model asked for is in the amplifiers before the next block
 * of audio can be played.
 */
VOID AppleMcaSafetySubmitSenseBlock(PNTASI_MCA_ADAPTER Adapter,
                                    const SHORT *Frames, ULONG FrameCount,
                                    ULONG SampleRate);

/* Attempt to arm.  Returns FALSE if the sense stream has not proved itself. */
BOOLEAN AppleMcaSafetyArm(PNTASI_MCA_ADAPTER Adapter);

/* Tell the supervisor a render stream is starting or stopping.  Starting one
 * while unarmed trips the supervisor. */
VOID AppleMcaSafetySetOutputActive(PNTASI_MCA_ADAPTER Adapter, BOOLEAN Active);

/* The render gate.  Must be re-checked for every buffer. */
BOOLEAN AppleMcaSafetyRenderPermitted(PNTASI_MCA_ADAPTER Adapter);

/*
 * Force the supervisor closed and clamp the hardware immediately.  Called from
 * the amplifier IRQ path, from surprise-removal, from power-down, and from any
 * error path that cannot guarantee the model is still valid.
 */
VOID AppleMcaSafetyPanic(PNTASI_MCA_ADAPTER Adapter, ULONG Reason);
/* Caller holds HwLock. */
VOID AppleMcaSafetyPanicLocked(PNTASI_MCA_ADAPTER Adapter, ULONG Reason);

/* Read INT_LTCH0 and TEMP from all six amplifiers and feed them in.  Called
 * from the watchdog; exposed so the bring-up IOCTL can force a refresh. */
VOID AppleMcaSafetyPollAmps(PNTASI_MCA_ADAPTER Adapter);

/* Snapshot for IOCTL_NTASI_MCA_GET_TELEMETRY.  Read-only; there is
 * deliberately no verb anywhere that can relax the supervisor. */
typedef struct _NTASI_MCA_SAFETY_REPORT {
    ULONG   Verdict;          /* enum ntasi_spksafe_verdict */
    ULONG   TripMask;
    ULONG   TripSpeaker;
    BOOLEAN Armed;
    BOOLEAN Tripped;
    BOOLEAN OutputActive;
    UCHAR   Dvc[NTASI_SPKSAFE_SPEAKER_COUNT];
    LONG    CoilMilliDegC[NTASI_SPKSAFE_SPEAKER_COUNT];
    LONG    MagnetMilliDegC[NTASI_SPKSAFE_SPEAKER_COUNT];
    LONG    GainMilliDb[NTASI_SPKSAFE_SPEAKER_COUNT];
    LONG    PowerMilliW[NTASI_SPKSAFE_SPEAKER_COUNT];
    ULONG64 BlocksSeen;
} NTASI_MCA_SAFETY_REPORT, *PNTASI_MCA_SAFETY_REPORT;

VOID AppleMcaSafetyReport(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_SAFETY_REPORT Out);

#endif /* NTASI_APPLE_MCA_SPEAKER_SAFETY_H */
