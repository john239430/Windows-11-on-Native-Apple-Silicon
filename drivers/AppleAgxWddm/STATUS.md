# AGX WDDM — status board

Small, current, and edited in place. Not a changelog: if a line is stale, fix it.
Deep write-ups live next to the code they describe.

Updated: 2026-08-17 · driver 0.1.466 (on HW) · probe v65 · diag v65

## J316s, T6000/G13S (branch `j316s-gpu`)

The board below describes the T6020/G14X machine; this branch adds the G13
port and is not covered by it. Measured on the J316s:

- Adapter starts, NTAS0024 has no error, and run 131 reached the desktop with
  the GPU driver loaded.
- A D3D11 clear + CopyResource + Map returns the right pixels
  (4096/4096 = `0xffbf8040`, run 135); compute submits execute.
- G13 `BufferInfo` 4-byte shift (`info_shift`), `StartVertex.unk_38 = 1`,
  `RunFragment.unk_buf_10 = 1`, G13 `Scene` 0x48 range, G13 aperture virtual
  fill/transfer fallback, and Honeykrisp non-bridge shared VMA arena are
  implemented and verified on hardware (runs 145-166).
- `aurora-offscreen-test.exe` (`differ=0/4096`, `elapsed-ms=234`) and
  `aurora-gears-test.exe` (20/20 and 100/100 frames, depth buffer, compiled
  VS+PS) pass on G13 alongside live GPU-composited DWM.
- Runs 170-194 (`dcp1`-`dcp9`): native T6000 DCP takeover at 120 Hz ProMotion
  (`3456x2234`, zero-copy linear primaries, `FB=native`, `PRESENT_RT map` ~0.07 ms/flip),
  runtime-device bridge enabled on G13 (fixing `#FF00FF` magenta D2D/WinUI corruption),
  `ContinuedLeafInitial` enabled for G13 (`dcp6`, fixing `SUBMIT_DDI_FAIL 0xC0000018`
  and `TDR_FAULT_REPORTS`), v3 read-set smallest-gap coalescing (`dcp7`, fixing
  `dwm.exe` 256-range `ENOSPC` -> `VK_ERROR_DEVICE_LOST` 0.6 s black screens),
  canonical-backing `READ_RANGE_CERT` (`dcp7`), and UMD `AGXW_ALLOC_SHAREABLE`
  in Local Segment 2 (`dcp9`). Run 194: `SUBMIT_DDI_FAIL=0/2471`, `TDR=0`,
  `FINAL_SYNC_SOURCE declared=0.066 ms/submit`, `shadow_bound=5664`,
  `FINAL_SYNC_SHADOW=0/0`, `DISPLAY_SCANOUT presents=1112/1111`.
- Open on J316s: WinUI 3 / XAML / Settings / Quick Settings missing/garbled
  glyphs and faint icons (passes isolated D3D11/D2D/same-process shared probes;
  cross-process / dynamic-buffer / G13 shader isolation next), T6000
  `AppleCpuFreqPep` (CPUs still at 600 MHz boot P-state), and pipelined
  `tritonPresentPublishDirect` on G13.
- 0.1.891 (not yet hardware-verified): G13 v6 Honeykrisp sends no GPU write
  set for non-primary memory, so no shadow page was ever `gpu_dirty` and each
  submit's read-set sync re-gathered VidMm's 4 KiB pages over completed GPU
  output in 16 KiB shadows (0.1.889 run: 17,416 shadow pages bound, 1.99 GB
  copy-in, 38 MB copy-out). GPU-only shadows are now GPU-authoritative after
  bind (`AgxwAllocationShadowGpuAuthoritative`); registry evidence
  `AgxwShadowGpuAuthSkips` / `AgxwShadowGpuAuthPublishes`. CPU-visible
  GPU-written shadows still have no write set.

The full G13 delta list, the offset tables and the per-item state are in
`T6000-G13-PORT.md`.

## Works (measured on hardware)

- Adapter starts, GPU devnode OK, one VidPn source/target, 3024x1964 @ 60.000 Hz.
- Brightness control end-to-end (v1/v2/v3 interface GUIDs), exposed in Windows.
- Display-only profile (`internal-storage-gpu-noacpi`): full healthy desktop,
  DWM stable, presents flowing. **This is the known-good A/B baseline.**
- Compute submits execute and complete.
- Teardown is clean at scale: `TEARDOWN context=176/176/0 device=117/117/0
  process=10/10/0 live=1/0`.
- Backing pool no longer leaks or thrashes: `leased 3095/65536, failures=0,
  dxvk allocfail=0` with the pool-derived budget.
- Compositor does not fault: 0 in 2 h (was 58).

## Does not work

- **DWM presents real pixels, then stops after ~53 frames.** First time the
  composed frame is not black: `CDD_COPY_SOURCE byte_or=0xff
  nonzero_chunks=53`, `CDD_VA_CONTENT byte_or=0xff nonzero_pages=159/4558
  first_nonzero_offset=18948224` (row ~1566 of 1964 -- the taskbar band).
  Then presents freeze: 53 -> 53 over 33 s with Task Manager updating
  continuously. DWM is alive and never restarted; its log ends on
  `Memory allocation failed Size: 24379392` at 360 of a 384 MiB budget.
  DWM consumes WHATEVER budget it is given (241/256, then 360/384) because
  each failed swapchain generation keeps the surfaces that DID succeed:
  449 pool leases vs 45 destroy calls, 381 allocations live.
  ROOT: `HK RUNTIME-RESOURCE routing size=24379392` announces a Triton
  handoff that never arrives for the 24 MiB surfaces, so they fall to
  `BO CreateAllocation2 EXPORT-DEGRADED` and DWM rebuilds. Only the
  23789568 primary gets a handoff. Fix the missing handoff for the
  non-primary render targets and DWM should build ONE generation.
- 120 Hz: DCP never answers `IbootSetMode` (STATUS_IO_TIMEOUT). Off by default.
- VRR, HDR: untouched, behind the same DCP mode/timing path.
- `0x1DB IPI_WATCHDOG_TIMEOUT` still destabilises measurement. See BACKLOG.
- **`0xC8 IRQL_UNEXPECTED_VALUE` is a REGRESSION from the 0x101 fix.** It is
  the only 0xC8 in this machine's entire bugcheck history and appeared the same
  evening the asserted arm started reposting. Stack:
  `KeQueryPerformanceCounter -> KiInterruptException+0x480 -> KeBugCheck2`.
  Cause: the asserted arm is a state the guest occupies LEGITIMATELY between
  its EVENT read and its timer rewrite, so a 1/20 s repost there injects
  spurious source-2/3 EVENTs into a guest that was going to finish on its own.
  Mitigated by giving that arm a 1 s quiet period (still 20x inside the 20 s
  watchdog); UNVERIFIED on hardware.
- **Pool pressure SOLVED by capping the per-process ICD heap.** `HK_SYSMEM` is
  granted PER PROCESS against ONE shared 1 GiB pool, so 4-5 D3D11 processes at
  640 MiB each oversubscribed it 4x. At 256 MiB: `leased_pages` 62,623 -> 30,199
  (95.6% -> 46%), lease `failures` 22 -> 0, cached largest free run 203 pages
  (3.2 MiB) -> 8,171 (130 MiB), `CREATE_ALLOCATION_FAILURE` 1 -> 0. DWM's own
  working set is ~265 MiB, so 256 is slightly too tight; 384 MiB is staged but
  its boot died on the 0xC8 above before it could be measured.
- `dxvk_d3d11.dll+0x142f60` faults `c0000005` in Explorer and
  PhoneExperienceHost: a struct-returning getter dereferencing a NULL arg0
  (`ldr x10,[x8,#0x30]`, x8 = arg0). Not yet reproduced post-0.1.453.

## Working on now

**WON: DWM's blt presents now drive REAL DCP flips** (0.1.466, on hardware).
`BLT_FLIP queued=80 no_slot=0 refused=0`, `DISPLAY_SCANOUT presents=82/82
completed=82`, `DISPLAY_FLIP generation=82` -- against 2/2 for an entire boot
before. Panel behaviour changed from a frozen, torn, stale boot spinner to a
live frame, confirming the flip path now drives scanout.
The mechanism: dxgkrnl calls `DxgkDdiSetVidPnSourceAddress` only at mode set
because a blt present never changes the primary address, so under DIRECT_V3 the
driver-owned scanout surface was only ever filled at map time. The executing CDD
path (`AppleAgxWddmSubmit.c`, NOT the Completion.c one -- check which counter
moves before editing) now queues a flip of the SAME allocation after each
successful blt; the flip worker's `GetOrMapSurface` cache-hit already performs
the fallback-backing refresh. The CPU copy into the live scanout buffer is now
redundant and is the remaining tearing source -- delete it once the flip alone
is confirmed to drive the panel.

**ONE root cause now explains BOTH the black desktop and userland D3D11
failures.** A single transient allocation hiccup permanently kills the adapter:
```
submit fails stage 15 (backing prepare, 0xC0000483) under pool pressure
 -> AgxwQueueSubmitBackingAbortLocked cannot unwind TPC state, so it sets
    VmRuntime->Poisoned and QueueBackendState->Poisoned
 -> the submit rollback sets CompletionPoisoned (16 anonymous sites)
 -> next mailbox drain opens with "if (CompletionPoisoned) return
    STATUS_DEVICE_HARDWARE_ERROR"
 -> mailbox worker escalates that to MailboxPoisoned + FirmwareBooted = FALSE
 -> AgxwMemoryAdapterReady() fails, EVERY CreateAllocation returns
    STATUS_INVALID_PARAMETER forever (measured count=256 and climbing)
```
DWM then composes nothing (black) and `D3D11CreateDevice` returns E_FAIL for
every userland app -- the same cause, not two bugs.
STAGED (not yet built -- subagent holds the tree): the mailbox worker no longer
converts "completion already poisoned" into "firmware absent", and all 16
submit-rollback poison sites now record a first-wins site code (10..24) in the
existing POISON_SITE latch so the next occurrence names the failing step.

**Userland test loop now exists** (the fast path -- only AppleAgxWddm.sys is
kernel-mode, everything else is per-process user mode):
- `tools/gputriage/run-in-session.sh <exe> [args]` runs a binary in the
  INTERACTIVE session (session 1 / WinSta0). ssh lands in a session with no
  desktop where D3D11CreateDevice(HARDWARE) fails for reasons unrelated to the
  driver -- never trust a GPU result from a plain ssh command.
- `tools/gputriage/d3d11-selftest.sh` builds and runs the device-creation
  matrix plus an exclusive-fullscreen flip-model present.
Read `FIRMWARE_DOWN` / `CREATE_ALLOC_ENTRY_REASON` BEFORE believing any
userland failure: a firmware-down adapter refuses every allocation, so device
creation cannot succeed and the result says nothing about D3D11.

**RESOLVED: 0x101 CLOCK_WATCHDOG_TIMEOUT was a hypervisor timer-reflector hole.**
The 2026-08-14 self-heal sat in the arm of `hv_update_fiq()` taken when the
source is NOT asserted -- but the dead state (generation consumed, no guest
rewrite, deadline still in the past) takes the ASSERTED arm every time, where
nothing reposted it. Fixed by reposting from that arm too.
`selfheal_repost_asserted_count` is nonzero on every CPU (2-20) vs 0-1 for the
old arm; `max_event_to_rearm` 78,947,037 -> ~1,200,000 ticks (3.29 s -> 50 ms)
and flat across 10x more events. Measure with
`tools/gputriage/hv-timer-diag.sh` -- BEFORE `abg hv reboot`, EL2 state is the
only evidence and a reset destroys it.

**RESOLVED: submissions were silently rejected** (0.1.454). The declared read
set is a WHOLE-DEVICE advisory list (the UMD walks its entire BO table) but was
validated as strictly as plan-derived fetch addresses, so one unmapped range --
always `0x1100000000`, the USC exec-window base -- refused the whole packet.
Now advisory. `SUBMIT_DDI_FAIL` 5-of-37 -> 0-of-102.

**RESOLVED: the adapter poisoned itself on a startup race** (0.1.457). A
completion drain that answers `STATUS_DEVICE_NOT_READY` -- purely three adapter
latches, i.e. "the event channel is not published yet" -- went straight to
terminal poison: `MailboxPoisoned=1`, `FirmwareBooted=FALSE`, and from then on
EVERY `DxgkDdiCreateAllocation` failed the FirmwareBooted arm of
`AgxwMemoryAdapterReady()` and returned `STATUS_INVALID_PARAMETER`, which the
runtime reads as bad arguments and retries forever. Found by making every
firmware-down site record its `__LINE__` and exposing `MailboxPoisoned` (the
probe's `poison=` is PagingPoisoned and read 0 the whole time, which is what
hid this). Now retryable with a 256-tick streak bound.
`CREATE_ALLOCATION_FAILURE` 100 -> 1, entry reason `0x10 no_firmware` -> `0x00`,
`FIRMWARE_DOWN count` 2 -> 0, teardown 0/0/0. Caveat: `DRAIN_NOT_READY
deferred=0` that boot, so the retry path did not actually fire -- the race did
not recur, and the improvement is not yet proven to be caused by the fix.

**Next: the runtime device the bridge allocates through is REVOKED.**
DWM's first failure of the boot is a 16 KiB `vkAllocateMemory` failing at
102 MiB of a 640 MiB budget -- size-independent, so not pressure. Our KMD
refused exactly ONE allocation all boot, so these never reach us. The bridge
log names it: this boot's 459 failures are 162 E_INVALIDARG + 104
`0x88760870 D3DDDIERR_DEVICEREMOVED` + 24 `D3DDDIERR_OUTOFVIDEOMEMORY` at one
call site (`vulkan_asahi.dll` rva 0xf5564), plus 168 `INVALID_PARAMETER` at the
"D3DKMT external open failed" site (rva 0xf5d60). Total bridge failures
13,040 -> 459 across the two fixes.
DEVICEREMOVED means hk keeps allocating through a runtime device the runtime
has already torn down -- the known bridge TOCTOU. Fix belongs in
`gpu/honeykrisp-port/bridge/` (needs an ICD rebuild from the detached mesa-pin
worktree). See [[bridge-destroy-allocation-use-after-free]] and
[[bridge-revoked-device-removed-cascade]].

**RESOLVED: the D3D11 runtime was rejecting the driver.** `D3D11CreateDevice`
failed `0x887a0020` DXGI_ERROR_DRIVER_INTERNAL_ERROR at finalization, so DWM's
"124 device create/destroy cycles" were 124 FAILED creates it kept retrying —
nothing was ever wrong on DWM's side.

Bisected to **MSAA above 1x** (the family-normalized logic restored in
0.1.433): 0.1.432 with MSAA off had `CreateDevice=6 CreateResource=22
aliased=21`; every build from 0.1.433 had `CreateRes=0`. Disabled again in
0.1.449 (`TRITON_MSAA=1` opts in) and device creation came straight back:
**`CreateDevice=6 CreateRes=30 aliased=29`**. The 1x quality-level contract fix
is separate and KEPT. Real MSAA is its own task — find the family member pair
the runtime objects to, one format at a time, with the probe below.

**Reproduce any device-creation regression in ~10 s** — no DWM, no session:
`powershell -File C:\aurora\fmtprobe2.ps1`. It prints its own pid; its full
DDI trace is in triton.log under that pid. This replaces the ~15 min boot loop
for this whole class of bug.

**Still open: DWM has devices and resources but `Present1=0`,
`FLIP_PRESENT entry=0`.** Traced to the end:

    dwm allocates ~30 full-screen 3024x1964 surfaces (23.25 MiB each)
    DXVK reports Used 606 MiB LIVE (only 7 MiB cached, so this is real)
    the 1 GiB carveout runs dry -> Budget collapses to 637 MiB
    the next 24 MiB primary fails
    -> NATIVE resource REJECTED import_hr=0x80070057
    -> SetError -> 48 DestroyResource -> DestroyDevice -> never presents

UMD teardown is NOT the leak: tritonDestroyResource releases the nested DXVK
texture and deallocates the runtime resource, and DXVK's own accounting shows
only 7 MiB cached. The demand is genuine.

### Carveout: 2 GiB does NOT work (measured 2026-08-16)

Raised all three constants (m1n1 `gpu_backing_pool_abi.h`, Mu
`GpuBackingPool.h`, driver `agxw_backing_pool.h` -- note m1n1 and Mu each have
their OWN PAGE_COUNT, and m1n1 has a static assert that catches a mismatch).
All three built.

    no-GPU profile  with 2 GiB : BOOTS FINE  (so the reservation itself is OK)
    GPU profile     with 2 GiB : FAILS, before Windows -- no bugcheck recorded

So the limit is not memory availability; it is something in the **GPU
initdata/handoff path** that the larger carveout collides with (the GPU profile
is the one that passes `--gpu-initdata`). 3 GiB was already known to fail. All
three constants are REVERTED to 1 GiB and the machine is working again.

**Why it fails** (m1n1 `gpu_backing_pool.c`, reserve path): the carveout is
carved DOWNWARD from the guest ceiling,
`base = expected_guest_top - RESERVATION_SIZE`, and the reservation refuses
with `AGBP_ERR_LOADED_IMAGE` when `loaded_top > base - PAGE_SIZE`. m1n1 and its
payload load high, just under that same ceiling. Doubling the carveout moves
`base` down 1 GiB, through the loaded image. The GPU profile is the one that
also loads the initdata blob, raising `loaded_top` further -- which is exactly
why no-GPU passed at 2 GiB and the GPU profile did not.

Measured layout: guest sees 13.4 GB; DRAM tops near 0x104_0000_0000; live
allocations at 0x103a..0x103b, immediately under the existing 1 GiB carveout.

So this is a BOOT LAYOUT constraint, not a memory-availability one. Growing the
pool needs the loaded image/payload placed lower (or the reservation taken
before the payload is loaded), NOT a bigger number. Other AGBP_ERR_* exits to
keep in mind if the layout changes: `_CLAIMED` (range_is_claimed) and
`_FRAMEBUFFER` (overlaps cur_boot_args.video).

### What dwmcore.dll actually requires (from reversing it, SOLID)

- `0x889800B0` is **not** a verdict — it is vendor-bucketed telemetry for a
  `D3D11CreateDevice` failure. Apple's VendorId falls into that bucket. It
  only fail-fasts (crashes DWM) when the HRESULT is OOM-class.
- The **only** driver-capability gate after device creation: formats
  **28 (R8G8B8A8_UNORM), 87 (B8G8R8A8_UNORM), 88 (B8G8R8X8_UNORM)** must each
  report `0x8220` = TEXTURE2D | SHADER_SAMPLE | BLENDABLE. Watch `B8G8R8X8`
  and the BLENDABLE bit.
- **MSAA is never queried by dwmcore** — `CheckMultisampleQualityLevels` is not
  called anywhere in its device path. Do not chase MSAA for this.
- No minimum feature level, no tiled resources, no MPO, no UMA gate, no
  shared-handle requirement between create and release.
- Before CreateDevice it calls `D3DKMTQueryAdapterInfo(DRIVERVERSION)`; if that
  reports **< 1105** the max feature level is silently forced to 9_3.

## Backlog

- `0x1DB` = IPI_WATCHDOG_TIMEOUT. We issue a full-machine `KeIpiGenericCall`
  **per CDD present** (`AppleAgxWddmSubmit.c:3555`, siblings `:3577` `:3844`).
  AIC HAL owns IPI delivery and documents this strand in its own source
  (`HalExtAppleInterruptController.c:5100`, `:5925`). Fix: per-range cache
  maintenance on the writing CPU instead of a rendezvous.
- ISR storms when firmware boot fails: `!FirmwareBooted` keeps the mailbox gate
  closed, the ISR claims nothing, and it self-amplifies to ~25k/s and 22% CPU
  (`ISR_GATE mask=0x04`). Harden so a stuck gate cannot storm.
- Budget clamp has no floor: if the pool is already full, reported budget
  collapses and nothing can create a device. Self-reinforcing.
- `umd/build-macos.sh` intermittently exits 3 (races its own link when it
  `strings` the DLL). The package script only COPIES from build/aurora-umd.
- DWM allocates 21x full-screen 3024x1964 surfaces. Still more than a
  compositor should need.

## Invariants — do not relearn these

- **Measure with a logged-in session.** At the logon screen DWM has nothing to
  composite and `Present1=0` is CORRECT. Autologon: `auroratest` / `AurGpuef16Aa1`.
- **Cold boot every deploy.** No hot reload. `reboot-into.sh` → `deploy-agx.sh`
  → `reboot-into.sh`. If the guest is unreachable, `abg vdm reboot` FIRST.
- **Never trust `dwm_d3d11.log` counts while crash-looping** — it truncates per
  restart. Gate on `check-compositor-health.sh`.
- **Read the line ABOVE a DXVK heap dump.** DXVK prints heap stats on *any*
  image-storage failure; the table looks like OOM and usually isn't.
- `win32-import-postcheck` failures are BENIGN — the NT-share A/B whose
  local-allocation fallback succeeds 24/24.
- Verify the loaded driver by SHA against the running image, not by version.
- **ETW is a dead end for capability rejections.** A real session against
  DxgKrnl + DXGI + Dwm-Core GUIDs captured 155,204 events and contained no
  rejection reason. The Diagnostic *channels* record nothing at all.
- A deploy issued immediately after a boot silently no-ops; run deploy-agx.sh
  again and check for "Deployed." / a NEW DriverStore folder hash.
- **Bump DriverVer for EVERY deploy, even a UMD-only change.** pnputil
  deduplicates on version: same DriverVer => "Already exists in the system",
  the old payload files are kept, and you measure a stale UMD/ICD while the
  package reports success. Cost 2 wasted boots.
- `umd/build-macos.sh` is FLAKY: it `strings` the DLL immediately after linking
  and intermittently exits 3 on a partially-written file. The package script
  only COPIES from build/aurora-umd, it never rebuilds — so a failed UMD build
  silently ships the previous binary. Check the .dll mtime against your edit.
