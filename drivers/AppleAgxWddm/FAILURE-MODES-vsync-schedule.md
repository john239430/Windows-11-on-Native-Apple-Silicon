<!-- SPDX-License-Identifier: MIT -->
# Drift-free VSync schedule: failure modes (written before the code)

## Facts this rests on

- DCP has no VBlank interrupt (VSYNC-DECISION.md §6). Between swap
  completions, `DXGK_INTERRUPT_CRTC_VSYNC` comes from a software timer.
- That timer was a high-resolution **periodic** `ExTimer` at the mode period
  (83333 x 100 ns at 120 Hz). Measured on J316c (M1 Max, 120 Hz internal
  panel) over several panel checks: steady intervals 8.4-8.9 ms, mean
  8.56-8.76 ms (114-117 Hz) instead of 8.333 ms. The VSync worker is not the
  cause: wake latency mean ~0.11 ms, 9 coalesced ticks in 14655.
- Hypothesis consistent with the numbers: the periodic timer re-queues from
  its late expiry, so each tick's lateness is added to the next.

## Change

A one-shot timer armed for an absolute due point on the performance counter
(`AgxwQpcAnyIrql`, safe at any IRQL): next = previous due + period; if that
is already past, skip whole periods. Swap-completion re-phase and
`DxgkDdiControlInterrupt(enable)` use the same arm helper. The due point is
converted to a relative 100 ns delay, because high-resolution timers do not
accept an absolute due time.

## Failure modes

- **V1** the re-arm races disable/stop: the timer keeps firing after
  `DxgkDdiControlInterrupt(disable)` or StopDevice. Guard: arm only while
  `DisplayVsyncEnabled`; re-check after `ExSetTimer` and cancel (the pattern
  the swap-completion path already used). Sign: callback count keeps rising
  after disable.
- **V2** the callback stops re-arming (an early return before the arm):
  VSync stops, DWM stalls, the desktop freezes. Guard: the arm is the first
  thing after the rundown check, before every early return.
- **V3** re-arm in the past or with zero delay: a storm of DPC callbacks.
  Guard: delay clamped to >= 0.1 ms; a past due point skips whole periods;
  a schedule more than 4 periods off (unset or stale) restarts one period
  from now.
- **V4** Finalize deletes the timer while a callback re-arms. Finalize clears
  `DisplayVsyncEnabled` and flushes DPCs before `ExDeleteTimer(Wait=TRUE)`,
  which waits out a callback that already passed the check. Same window as
  the existing swap-completion re-arm.
- **B1** wrong time source: `KeQueryInterruptTimePrecise` takes a mandatory
  out-pointer; passing NULL writes to address 0 from a DPC (kernel-safety
  check bans it since #105). This change uses the performance counter.
- **B2** bad QPC-to-100 ns conversion: frequency 0 means no arm (VSync off,
  no crash); the delay is clamped to one second before the multiply, so it
  cannot overflow.
- **V5** pacing does not improve: the timer is not the cause. Measured: it
  does (see PR evidence).
- **V6** tearing or double frames from the new phase: not expected; the timer
  only paces notifications, scanout retirement is unchanged.

## Review follow-up: overlapping callback and re-phase (written before the fix)

Reported on Glass#106: a timer callback already past its rundown check can
run concurrently with a swap-completion re-phase. If the re-phase stores and
arms its new due point (completion + period + 0.75 ms) before the old
callback reads the schedule, the callback takes that future due point as its
own, adds a period and re-arms over it: the next tick lands a whole period
late (modelled: 9.08 ms -> 17.42 ms after completion at 120 Hz).

- **V7** an older callback overwrites a newer re-phase. Guards:
  1. One spin lock serializes "read due point, decide, store, ExSetTimer"
     in all three arm paths (callback, re-phase, ControlInterrupt enable),
     so the arms are ordered and the last one stored is the one armed.
  2. The callback never consumes a due point that has not passed: if the
     stored due point is still in the future (a newer arm replaced the tick
     that fired, or the timer expired early), it re-arms that same due point
     unchanged; only a due point at or before now advances by a period. It
     still notifies: its tick did occur. (A first version skipped only when
     the stored due point was more than half a period ahead; review showed
     a callback resuming 5 ms after the re-phase still consumed the pending
     9.08 ms deadline.)
  3. The decision is a pure function (`core/agxw_vsync_schedule.h`), and a
     host suite replays both orders (callback then re-phase, re-phase then
     callback) with the stale callback resuming at several points before the
     re-phase deadline (including just before and after half a period), and
     checks that the re-phase deadline survives each time.
- **V8** the lock is taken at an IRQL it cannot be taken at, or held across
  a blocking call: all three paths run at or below DISPATCH_LEVEL, the lock
  is a spin lock acquired with KeAcquireSpinLock, and only ExSetTimer /
  ExCancelTimer (both callable at DISPATCH_LEVEL) run under it.
- **V9** an early expiry must not stop VSync or move the schedule: re-arming
  the same future due point keeps the timer armed for it. When that due
  point is less than 0.1 ms away, the timer is armed 0.1 ms out (V3 clamp)
  but the stored due point stays the requested one, so the schedule does
  not shift.
