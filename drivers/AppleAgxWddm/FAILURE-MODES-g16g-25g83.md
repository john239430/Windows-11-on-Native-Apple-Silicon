# J715 (M4, T8132, G16G, firmware 25G83): failure model

Written before the code (repo AGENTS.md), as `core/G15C-26B123-FAILURE-MODEL.md` was for G15C.
Scope: AppleAgxWddm's J715 profile (`AGXW_PROFILE_J715`, 23) on its G16G backend:

- `core/agxw_g16_boot.c` (the agx3 boot contract) and `core/agxw_g16_job.c` (the agx3 job contract);
- the agx16 session in `g16/`, a byte-identical copy of windows-boot-air `agx16/` (MIT; a port of
  aurora-silicon/linux g16, "GPL-2.0-only OR MIT", used under MIT);
- `km/AppleAgxWddmJ715Gpu.c` (the platform ops and the backend);
- the parts of the G17 render glue (`km/AppleAgxWddmUnifiedRender.c`) that J715's start mode
  `G17R` runs.

The G15C (26B123) to G16G (25G83) value differences are in `G16G-25G83-DELTA.md`.

## Status words

- **hardware-proven (sNNN)**: a named Air session showed it.
- **host-tested**: a host suite proves it (`tests/run-host-tests.sh` suite `agxw-g16-job`, or
  agx16's `make test`, which includes `tests/agx16_pstate_check.c`).
- **built**: it compiles into AppleAgxWddm.sys; nothing ran it.
- **open**: a known gap with no code yet. The row names the step that closes it (below).
- **untested on the Air**: everything without a named session.

Later steps of the M4 port named below (their session numbers are planned, not run): G3, Vulkan
through AppleAgxWddm (s188); G4, same-boot recovery (s189); G5, Direct3D offscreen (s190); G5b, G5's
v6 write vector and its switch (s201); G6, render coverage, firmware timestamps
and soft faults (s191); G9, the completion interrupt, then pipelining (s195). s185 is the staged GPU
p-state test on agx16kmd.

What has run on the Air:
- session 182 (2026-12-11), the J715 boot probe through AppleAgxWddm: firmware READY, the scheduling
  context registered, one compute job retired in 467 ms, no GMMU fault;
- session 184 (2026-12-25), the G17R render-only adapter on the G16G job backend, the build from before
  the December 25 merge (profile 3, `settle_us` 100): compute from two processes through D3DKMT, 41
  fences each, every result exact, queued bursts of 8 and jobs after 30 s idle; ten 32×32 renders, every
  pixel right; 0 refusals, no GMMU fault. No loss, refusal or settle path below ran there.

The agx16 core itself has run under agx16test, agx16kmd and aura since 2026-12-03.

## The outcomes

Every failure below ends in one of three ways (two before G4). Which one is a property of the failure,
not of where it is found.

- **Refusal (contained).** Nothing of the command reached the firmware. The backend returns an
  `AGXW_G17_JOB_ERR_*` code (TRANSLATE, UNSUPPORTED, ARGUMENT, STATE, ENCODE, BUSY or MAPPING) with
  the job and the boot unfaulted. It fills the refusal record (`job->refusal`) when a command check
  refused, and it leaves nothing armed for the next command. The KMD refuses the DDI for that device
  (journal JOB_SUBMIT_REFUSED or COMPUTE_REFUSED, then REFUSAL), dxgkrnl puts that device in error,
  and the adapter keeps serving every other device. BUSY means a job is in flight: the KMD does not
  publish while one is (`can_pipeline*` = 0), it queues the command instead.
- **Loss.** The firmware's state is no longer known. `job_fault` (the only caller of
  `agxw_g17_boot_fault` in `agxw_g16_job.c`) faults the job and the boot.
  `agxw_g16_boot_fault` publishes S1 (the backend's `lost` hook), then stops the ASC (RUN clear)
  and keeps every allocation: the firmware may still hold any of it. The KMD loses the adapter
  (`AgxwG17rLose`: its GPU-off is the ASC stop) until reboot.
- **Recovery in place (G4).** The firmware halted for recovery (FirmwareData phase 1) and waits for
  the host. agx16 says `AGX16_HALTED` with the job still in flight and the session ready; the backend
  reports FIRMWARE without faulting anything; the KMD runs `agxw_g17_job_recover` (here
  `agxw_g16_job_recover`), which answers the handshake, drains and resyncs, then reports a context
  fault: only the faulting process loses its device, and the next job runs in the same boot. Any
  failure of the recovery is a loss (`agxw_g16_job_fail_stop`). Built and host-tested; untested on the
  Air (session 189).

## A. Recovery and loss

| # | Failure | Detection | Containment | Test |
|---|---|---|---|---|
| R1 | The firmware halts for recovery during a job: FirmwareData phase 1 at +0x4fb0. Causes: a GPU fault (phase 1 was read on the Air for the 2026-12-03 fault, a USC window without bit 40), or the firmware's own kill of a pass that makes no progress for two of its checks (1500/1000/1500 ms for 3D/TA/compute, so 3 s, 2 s, 3 s). | `agx16_session_poll` reads the phase on every poll. With the session's `recover` set (the J715 G17R start sets it after the carrier job): `AGX16_HALTED`, the job kept in flight; the backend's service returns FIRMWARE with nothing faulted. Without it: -63 (compute), -85 (render), through agx16's `lost()`, as before. Phase 3 without the host's 2 stays a loss. | (G4) Recovery in place: `AgxwG17rRecoverG15FaultLocked` (g16 is now in `AgxwG17rIsV27Recoverable`) runs `agxw_g16_job_recover`: the handshake through `agxw_g16_boot_recover` (phase 1, host 2, firmware 3 with the generation at +0x4fa0 unchanged, host 0, within 1 s; at phase 1 the 8 fault banks, the snapshot and the unfinished TA stage's TPC storage), the drain (at most 32 further halts; the attempt ends within 1.5 s and each drain within 500 ms of its handshake, both checked before every further answer too, and a further answer waits at most what is left of the 1.5 s, so a recovery holds DeviceLock about 1.5 s at most: G15C checks its budgets between polls only, where 32 halts answered in up to 1 s each could hold it about 33 s; consumed and idle for 20 ms is drained), agx16's resync, then the job layer's bookkeeping. The KMD reports a context fault for the faulting VM's fence (`AgxwG17rG15FaultVa`: the fault bank's address, from the read agx16 took first) and retracts its root. | agx16_recover_check (agx16 `make test`: also the budgets between further halts, the TPC bytes at the answer, a status cleared on read); agxw-g16-job "recovery: ..." (compute, render, further halts, idle halt, phantom, clear on read) and "recovery loss: ..." (the window, the total). On the Air: s189. |
| R2 | A job whose completion signs never all hold: a hung pass the firmware does not kill, a lost doorbell. | agx16's host timeout `AGX16_JOB_TIMEOUT_US` (5 s, longer than the firmware's 3 s kill, so a hung pass shows as R1 first): -64 (compute), -86 (render). | Loss. | agx16_pstate_check "timed out at 5.1 s"; agxw-g16-job "timeout -> faulted, boot faulted, one ASC stop". |
| R3 | The firmware crashes: a crash message on the mailbox (EP 1). | `agx16_session_service`, called by every poll and by the KMD's idle service: -30. | Loss. The crash buffer stays named in the probe record (`rtkit.crash_buffer`). | agx16_pstate_check "crash in poll", "crash in service". |
| R4 | dxgkrnl's TDR fires first. The default TdrDelay (2 s) is shorter than the firmware's 3 s kill and agx16's 5 s timeout. | `DxgkDdiResetFromTimeout` → `AgxwG17RenderTimeout`. | (G4) J715 now takes G15C's TDR path: `AgxwG17rTryRecoverTimeoutLocked` services the job up to 6.5 s for a retirement or a halt (the V27 rule: a firmware that halts gets the time to) and recovers in place; dxgkrnl's reset is adapter-wide, so with TdrDelay under the firmware's kill the other devices are reset too (no context fault). Without a halt in 6.5 s: the 'TDR' fault, a loss. | s189 trigger 2 records the TDR timing; TdrDelay is the owner's decision only if needed. |
| R5 | The firmware's queue disagrees with what agx16 retired: at the next post the pipe is not idle (QSTATE READ or WRITE off the slot, the channel's READ off its producer). Causes: a premature retirement (P5), or a firmware that rewound its queue. | agx16 `compute_post` -62, `render_post` -84. Both are found after agx16 rewrote the unit's work image, which the firmware can see. | Loss, never a refusal: every later post fails the same way, and the rewritten work image may be in use. | agxw-g16-job "loss: a compute pipe that is not idle at the post (-62) ...", "loss: a render pair that is not idle at the post (-84) ..." (G2). |
| R6 | A loss leaves the GPU at a raised performance state (selectors S2..S9). Upstream aurora publishes S1 again after a fail-stop, because a J773g left at a raised state idled at 98 °C. AppleAgxWddm never raises J715 today (`set_effort` and `set_pstate_cap` refuse g16), but agx16kmd's p-state builds do, and the planned governor will. | Every loss path. | (G2) agx16's `lost()` publishes S1 (100 in GLOBALS 0x88/0x8c/0x98, each word written and cleaned) on every agx16 failure that leaves the firmware's state unknown (-30, -35, -51, -63, -64, -85, -86; since G4 also a failed recovery: -90 .. -94, -104 .. -106; a halt answered in place is no loss and changes no selector). `agxw_g16_boot.c` calls the backend's `lost` hook before the ASC stops on every path that ends the session: a boot fault, the GPU-off, a failed run after RUN, a retained stop. The hook publishes S1 and clears the session's `ready`. Both write host memory only, so they are safe after any failure. Unverified: whether 25G83 follows a selector change without the PMP (s185), and whether a stopped ASC leaves the GPU at its last state. | agx16_pstate_check "S1 written back after ..." (G2); agxw-g16-job "loss: S1 before the ASC stop ..." (G2). |
| R7 | The KMD's GPU-off cannot gate the GFX domain on J715: T8132's PMGR sequence (0x380700250 with the TVM gate 0x380760800) is unmeasured for power-down. A refused off would bugcheck, and a crash dump hangs on aura's emulated NVMe. | `agxw_g16_boot_gpu_off` reads CPU_STATUS for the stop. | The ASC stop is confirmed by CPU_STATUS (RUNNING clear, STOPPED or IDLE set), or accepted unconfirmed with RUN clear (trace detail 'G16S'). Never a bugcheck. A shader already running finishes. | agxw-g16-job "loss: S1 before the ASC stop (GPU-off)" (G2). On the Air: untested. |
| R8 | A second firmware boot in the same power-on. The M4 GPU firmware boots once per power-on, and agx16kmd may already own it. | `g_j715` already set (`AgxwJ715BootRender`, `AgxwJ715Probe`); `J715Run`'s cold checks: ASC not running, the handoff, TTBAT, page tables, shared L2 and the loader table all zero. | The start fails with BOOT_ERR_STATE before any write the firmware can see (the GFX domain the other owner powered is already on, so the power step writes nothing). agx16kmd and agx16dod keep the GPU and the panel. | The cold checks ran on the Air in s182. Host: open. |
| R9 | A start after a loss (PnP restart, display-only fallback). | as R8 | It fails closed (STATE). The adapter stays stopped until reboot. | untested on the Air. |
| R10 | (G4) A wrong answer to the handshake stops the firmware: a phase out of order (2 or 3 before the host's 2, 0 or 1 after it), the generation changed between phase 1 and 3, no phase 1 within 1 s with a job in flight, no phase 3 within 1 s of the answer. | agx16's handshake: -91, -92, -93 (`rec_lost`). | Loss: agx16 publishes S1 and clears ready; `agxw_g16_boot_recover` returns PROTOCOL or TIMEOUT; the KMD fails stop (`agxw_g16_job_fail_stop`: S1, ASC stop). The answer order is G15C's, the offsets 25G83's (`G16G-25G83-DELTA.md`). | agx16_recover_check; agxw-g16-job "recovery loss: ...". On the Air: s189. |
| R11 | (G4) The firmware's snapshot (FirmwareData +0x40b8, 448 eight-byte entries) is read wrong: its layout is not in our code or Glass's, only one dump at a halt (2026-12-03: one entry, high word the job's target stamp). | – | Recorded only (count, the first entries, the entry whose high word is the job's target, in the AgxwG17RecoveryLog event); nothing decides by it. agx16 runs one job at a time, so the job in flight is known without it. `recover_snapshot` (off) would make an entry naming the job a precondition (-106). | agx16_recover_check "snapshot". s189 shows real entries. |
| R12 | (G4) Pages an aborted job could touch are unmapped too early, or the firmware touches the client aperture after the drain (upstream's T8142 lesson: with an empty root it halted again at every poll). | – | The drain runs before the KMD retracts the faulting VM's root (`AgxwG17rRecoverG15FaultLocked` retracts after `agxw_g16_job_recover` returns), and agx16's client objects stay mapped in every VM (the census). After that the root goes to the empty one, as G15C does (`AgxwG17rKeepsRoot` is false for V27). If 25G83 touches the aperture later, each halt is answered by the idle poll (R18) until the rate limit (R15) makes it a loss. | Host: the order is the KMD's (not host-linked). On the Air: s189. |
| R13 | (G4) Repeated faults fill the 8 fault banks; a status register that clears on read. | – | Every phase 1 reads all 8 banks (`AgxwG17RecoveryLog`: the first faulting bank, its status and address, the mask of faulting banks); the selector is written back. The bank selected already is read first, before any selector write, and that read is the record's (G15C's `first_fault_status`/`first_fault_addr`): if T8132's status clears on read, the scan's second read of that bank would have lost the fault (a false "no fault-bank address" in s189, a context-fault VA of 0). Nothing clears a bank: whether they clear themselves after a recovery, or on read, is unverified. | agx16_recover_check "fault banks", "clear on read"; agxw-g16-job "recovery (clear on read)"; s189. |
| R14 | (G4) A fence or a VM root reused before the drain. | – | The job layer reports the aborted generation done only after the drain and agx16's resync; the KMD marks the faulting VM's fence FAULTED (context fault) and the VM JobBroken after `agxw_g16_job_recover` returns, and retracts its root after that. | agxw-g16-job "recovery: the aborted generation counts as done ...". |
| R15 | (G4) A fault storm. | agx16: more than 32 answered halts in 10 s (-94); the job layer and `agx16_session_recover`: more than 32 further halts in one attempt, or the attempt's 1.5 s (-104, step TOTAL_BUDGET), checked before every further answer as well as between polls, the last answer cut to what is left. | Loss beyond the limits (Linux g16's 32 per 10 s). | agx16_recover_check "rate", "budget (halts at once)", "budget (a halt every 300 ms)"; agxw-g16-job "recovery loss: further halts without end ...", "... a further halt every 300 ms ...". |
| R16 | (G4) The aborted work's completion signs never come (its stamps, a channel COMPLETION). | The drain's test (`agx16_session_recover_quiet`): consumed and idle with a stamp short. | Consumed and idle for 20 ms is drained (G15C's rule). The stamps get their targets; a channel whose COMPLETION stayed behind its producer is caught up (the lag is recorded). Unverified: if 25G83 keeps its own completion count, the next job's channel completion never matches and it ends as R2. | agx16_recover_check "the channel's completion caught up"; s189's next jobs. |
| R17 | (G4) The units after an abort: the compute unit's UMA manager, the render allocator, the PB epoch, pass slot 0's TPC, tilemap, heap and scratch. | – | Glass's G15C resync: everything scrubbed; the next compute and render install their units again (UMA with the completed count, a fresh PB epoch behind an InitBM; the FS queue is not new and the ordinals go on, so no stamp given at the resync passes for the next job's). Untested on the Air: a wrong completed count would stall the next job (R2). | agx16_recover_check "the next job ..."; agxw-g16-job "the next compute/render ...". |
| R18 | (G4) A halt with nothing in flight, or a report with no halt (a phantom). | `agxw_g16_boot_poll` reports a halted firmware (phase 1 or 3) as REPORT. | The KMD's idle poll answers it with the boot hook (`agxw_g16_boot_recover`, no resync: nothing of ours was aborted). Phase 0 for 50 ms with nothing in flight answers nothing. | agxw-g16-job "an idle halt", "a phantom"; agx16_recover_check "phantom". |

## B. Interrupts

| # | Failure | Detection | Containment | Test |
|---|---|---|---|---|
| I1 | J715 has no completion interrupt. The G17R start is a ROOT device with no `_CRS`, so completion is polled: every 250 µs while fences are outstanding, every 16 ms when idle (`km/AppleAgxWddmCompletion.c`), plus the 25 × 2 µs spin after a pending service when `needs_settle` says the signs landed (P4). A missed tick delays a retirement; it never loses one. | – | Polling by design; the latency floor is one tick per job unless the spin catches it. | Polled retirement hardware-proven (s184); latency with the G2 spin: s188. |
| I2 | A future IRQ (G9) on a level line that nobody drains. gfx-asc's 993 and 995 storm at DIRQL (G15C item 2). 990, 992, 997 and 999 are `/arm-io/sgx` lines. Upstream's scanout-page SPI 992 cannot be reused on T8132; in 980-999 only 980-984 are free. | – | Nothing is exposed until G9: then an aura identity alias {996, 996} (recv-not-empty, level-high), Mu `Interrupt(996)`, a KMD ISR that drains the I2A mailbox, and the ISR gated while GFX is off. | open: G9 (s195). |
| I3 | Per-vCPU counter offsets: a post and its polls run on different CPUs, and aura's time stealing offsets CNTVCT per vCPU. A backward step looked like a 5 s timeout (review wf_fa3a9677). | `agx16_session_poll` clamps the elapsed time and restarts the settle on a backward step. | No false timeout; no early retirement. | agxw-g16-job "settle: a counter that steps back restarts the settle" (G2). |
| I4 | A mailbox that never reads empty (a hung ASC block whose I2A control reads 0) keeps `agx16_session_service`'s receive loop running: the loop has no bound. | none | open: bound the drain per call when G9 moves receive to the ISR ring. Unverified whether T8132's ASC can read that way with GFX powered (J715 keeps it powered). | open: G9. |

## C. Pipelining

| # | Failure | Detection | Containment | Test |
|---|---|---|---|---|
| P1 | Two jobs in flight. agx16 runs one at a time: one compute unit, render pair 0, pass slot 0. | The backend checks its own in-flight job and `agx16_session_busy` first; agx16's posts return -88 before any write. | BUSY: the KMD queues (`can_pipeline*` = 0) and publishes after the retirement. Nothing written. | agxw-g16-job "second submit while in flight: BUSY"; queued bursts of 8 hardware-proven (s184). |
| P2 | A render while a compute is in flight, or the reverse: both share the one slot. | as P1 | as P1 | agxw-g16-job "render while a compute is in flight: BUSY", "compute while a render is in flight: BUSY" (G2). |
| P3 | A retirement counted before every completion sign holds: a half-written stamp or queue cursor. | `agx16_session_poll`: the service and firmware stamps at the target, QSTATE READ at the head, the channel's COMPLETION at its producer (TA and FS for a render), all holding for `settle_us`. Any sign that drops restarts the settle. | The rule is agx16's and stays as it is. The backend's `retirement_proven` also requires nothing in flight and agx16 not busy. | agxw-g16-job "settle: a sign that drops restarts the settle" (G2); the rule at 100 µs: s184. |
| P4 | The settle is longer than the KMD's spin. With 100 µs against 25 polls 2 µs apart, a job whose signs held at the spin's first poll waits for the next 250 µs tick. Worse, `needs_settle` was 0, so the KMD never spun for J715 at all. | – | (G2) `agxw_g16_job_needs_settle` reports the job in flight once its last stage's completion stamp (firmware or service, as G15C reads them) reached the target. The settle is `AGXW_G16_JOB_SETTLE_US` (40 µs), statically below the 50 µs spin. The spin only calls `service`: retiring is still agx16's decision under P3's rule. | agxw-g16-job "settle: the KMD's spin retires a compute at 40 us", "... retires a render at 40 us", "settle: at 100 us the KMD's spin does not retire it" (G2). |
| P5 | A settle so short that a transient state passes for a completion. 40 µs on 25G83 is untested on the Air; agx16kmd's hardware value is 100 µs. | A premature retirement shows at the next post as R5, or as wrong output. | Loss (R5). agx16kmd keeps 100 µs. | s188's regression pass (g16cc: 10 serial jobs, 8 queued, a render). |
| P6 | The pipe's first job keeps its 50 ms settle. A spin would burn 50 µs of DeviceLock every 250 µs tick for 50 ms. | `s->job.first` | (G2) `needs_settle` is 0 for a pipe's first job; the 250 µs tick retires it. On J715 the first compute is the boot's own health job (`AgxwJ715BootRender`), so only the first render takes the long settle. | agxw-g16-job "settle: no spin for the pipe's first job" (G2). |
| P7 | Depth above 1. | – | Not built: G9 (a second pass slot and compute unit in agx16, `can_pipeline` with G15C's preconditions, a FIFO order ring). | open: G9. |

## D. Coherency

| # | Failure | Detection | Containment | Test |
|---|---|---|---|---|
| C1 | agx16's own firmware objects are written through a cached CPU view with ordering only (`J715Order`, a DSB). | – | Hardware-proven under agx16test and agx16kmd and in s182. Why it holds (the firmware's and ASC's accesses snoop, or the lines are written back in time) is not established. | s182. |
| C2 | The page tables VidMm writes are read by a G16 table walker that may not snoop. | – | `agxw_profile_needs_uat_clean` is true for J715: table writes are cleaned, as upstream's T8132 profile does. A clean only adds cache maintenance. | No GMMU fault in s184 (the pre-merge build: the merge added the clean); the merged build: s188. |
| C3 | G16G user leaves are AttrIndex 2 and do not snoop the CPU's caches (agx16, session 140: textures the CPU uploaded showed old memory through a cached view). A CPU write through a WRITEBACK (cached) alias may never reach the GPU. | none at run time | Ordinary BOs are write-combined: the memory plan caches only on `AGXW_ALLOC_WRITEBACK`. The KMD reports `CacheCoherentMemorySupported` 0 and `NoCacheCoherentApertureMemory` 1, so a UMD must publish WRITEBACK writes through `D3DKMTInvalidateCache`, which VidMm turns into cache maintenance. J715 never advertises `DIRECT_WB_CLEAN`, so Mesa keeps its direct-WB pools off. (G2) The per-submit direct WriteBack flush never skips on J715: `agxw_profile_skip_direct_flush` returns 0 for J715 whatever `AgxwDirectFlushPolicy` says. Upstream's automatic default skipped on every generation but G13, because AttrIndex 2 snoops on G15C and G17G; upstream's own T8132 profile (12, firmware 26B123) keeps that rule. | agxw-g16-job "flush: J715 never skips ...", "flush: other profiles unchanged" (G2). On the Air: G3. |
| C4 | J715's G17R path never consults that policy. `AgxwSubmitG17Locked` → `AgxwG17RenderSubmitLocked` has no per-submit WriteBack clean (J813 snoops). A UMD that writes a WRITEBACK BO and skips InvalidateCache gets stale GPU reads. | – | C3's contract. G3 measures whether Mesa's D3DKMT winsys creates WRITEBACK BOs on G16G and calls InvalidateCache for them. If not: route J715's WRITEBACK requests to write-combined (as Option A does on J813's local segment) or add a declared read-set clean. | open: G3 (s188). |
| C5 | GPU writes read by the CPU through a cached alias (readbacks, queries). | – | Write-combined reads are uncached. WRITEBACK needs InvalidateCache; the same open row as C4. Found by the G5b diagnosis (research/g5b-v6-diagnosis.md 9.3), the same under v3 and v6: Mesa's memory type 2 is DEVICE_LOCAL\|HOST_VISIBLE\|HOST_COHERENT\|HOST_CACHED, backed by WRITEBACK allocations with a cached CPU alias, and HOST_COHERENT means no application calls Flush or Invalidate; DXVK's staging and CPU-read resources and the D3D12 READBACK heap ask for it. Nothing on the G17R path cleans or invalidates those lines. s188's checks used write-combined memory (type 1) only. Remedies if the probe fails, J715 only: a write-combined CPU alias for WRITEBACK allocations in the KMD (first check that `D3DKMTInvalidateCache` still succeeds on one: Mesa treats a failure as device lost), or no HOST_COHERENT on G16G's cached type in Mesa. | open: probe `vkcompute-arm64.exe --memtype 2` and the Direct3D readbacks (s201). |
| C6 | agx16's client-aperture objects (UMA pools, PB, pass slot) are written by the CPU through a cached kernel view and read by the GPU through user-class leaves (AttrIndex 2) in every VM. | – | The same objects and leaf class (0x00c0000000000c8b) agx16kmd runs on the Air. C1's caveat applies. | hardware-proven (s184: exact results in two VMs). |
| C7 | The GPU's TLB keeps a TTBAT root or leaf that changed. | – | TLBI ASIDE1OS for the context after every TTBAT write and every census mapping (`J715TlbiAsid`; proven from Windows on 2026-12-04 under agx16kmd). | hardware-proven (s184: two processes on context 6, no GMMU fault). |

## E. Render geometry

What agx16 encodes today: one layer; 1, 2 or 4 samples; 16 or 32 px utiles; TPC and tilemap of at most
1 MiB each (pass slot 0); a PB heap of 64 blocks (8 MiB) on J715; at most 16 attachments per stage.

| # | Failure | Detection | Containment | Test |
|---|---|---|---|---|
| G1 | More than one layer (cube maps, arrays). | `agx16_render_check` (-82), run by `validate_render`. | Refusal UNSUPPORTED. (G2) The record says LAYERS. Layered targets: G6. | agxw-g16-job "refusal: render layers 2" (G2). |
| G2 | Samples other than 1, 2 or 4; utiles other than 16 or 32 px. | as G1 | Refusal UNSUPPORTED; (G2) the record says SAMPLES or UTILE_DIMENSIONS. | agxw-g16-job "refusal: render samples 3", "... utile 8" (G2). |
| G3 | A zero width or height. | as G1 | Refusal UNSUPPORTED; (G2) the record says DIMENSIONS. | agxw-g16-job "refusal: render width 0" (G2). |
| G4 | A TPC or tilemap larger than pass slot 0's 1 MiB (large targets, MSAA). | agx16 `render_post` -83, before any queue write. A first render has already rewritten the RU and PB descriptors, which no job references until a post publishes. | Refusal UNSUPPORTED, job and boot unfaulted. (G2) The record carries agx16's -83 as its translator status. Growth: G6. | agxw-g16-job "refusal: render 16384x16384 (TPC beyond pass slot 0)" (G2). |
| G5 | A tile buffer beyond the hardware's capacity (sample size × utile area × samples). | Not checked by agx16 or by the backend. | open: G6 bounds it at the capacity J715 advertises. It reports no TILE_BUFFER_48K, so Mesa should stay within 32 KiB [inference]. A command past it reaches the firmware: a GPU fault, then R1. | open: G6. |
| G6 | Parameter buffer exhaustion. J715's PB heap is 64 blocks (8 MiB); agx16 has no PB growth (aurora uses 512 blocks, 64 MiB). | The firmware's side: a partial render or a fault (unverified). | open: G6 (growth in 4 MiB chunks after retirement, `FAILURE-MODES-target-rebuild.md`). A scene past it ends in R1 or R2. | open: G6 (s191). |
| G7 | The VDM stream, the scissor, depth-bias or occlusion arrays, the depth or stencil buffer, or a background or end-of-tile program not mapped in the submitting VM. | `validate_render`: `mapper_covers` over the first 4 bytes (16 for occlusion), with the user class and outside both J715 driver ranges; programs at the 2^40 USC window plus their offset. | Refusal TRANSLATE. (G2) The record holds step COMMAND, ADDRESS_RANGE and the refused range and access. | agxw-g16-job "refusal: render VDM stream not mapped", "... depth buffer read-only" (G2). |
| G8 | Only the first bytes are checked. The VDM stream can link elsewhere, and a buffer can be smaller than the render needs. | A GPU fault. | As Linux and G17 (F29, F32): the GPU fault ends in R1: since G4 recovered in place (a context fault for that VM; untested on the Air), a loss before. | on the Air only. |
| G9 | Attachments outside the user VM or in a driver range, zero-sized or above 4 GiB, or more than 16 in a list. | `agxw_g16_job_set_attachments` | Refusal TRANSLATE or ARGUMENT. (G2) All or nothing: the three lists are validated before any is armed, any refusal disarms all three, and the record names the range. | agxw-g16-job "attachments: ..." (G2). |
| G10 | A feature agx16 cannot encode: `prior_vdm` or `prior_cdm`, ray query, the G18 suffix, timestamp copies. | `validate_render`'s tail checks. | Refusal UNSUPPORTED; (G2) the record says PRIOR_REFUSED or PAYLOAD_TAIL. | agxw-g16-job "refusal: render prior_vdm", "... a ray-query word" (G2). |
| G11 | The binding generation is one byte on 25G83 (1..255, never 0). A VM hand-off that changes the roots bumps it. | – | `adopt_vm` wraps 255 to 1. Whether the firmware compares it beyond equality is unknown. | agxw-g16-job "new roots: binding generation"; one bump hardware-proven (s184: the second process's results exact). The wrap: untested on the Air. |

## F. Refusals

| # | Failure | Detection | Containment | Test |
|---|---|---|---|---|
| F1 | A refusal faults the job or the boot (ASC stop, adapter lost) although nothing reached the firmware. | – | (G2) `job_fault` is kept for losses (R1-R3, R5). Every refusal returns its code with the job and the boot unfaulted and the ASC running, so the KMD contains it to the device. | agxw-g16-job "refusal: ... job and boot unfaulted, no ASC stop" (G2). |
| F2 | A refused command leaves armed state behind: attachment lists set for it reach the next command, possibly another VM's. Today the KMD sets the lists before every publication, so this is defence in depth. | – | (G2) `set_attachments` validates all three lists before it arms any. Every refusal (the attachment check, the command check, a TTBAT mismatch, BUSY) disarms all three, and every post consumes them. | agxw-g16-job "refusal leaves no attachments armed" (G2). |
| F3 | A render refusal leaves no evidence. `validate_render` never filled `job->refusal`, so the KMD's REFUSAL line and `AgxwG17RefusalRecord` stayed empty (`AgxwG17rNoteEvidence` returns on status 0), or reported a stale compute record. | – | (G2) Every render check clears the record and fills it on a refusal: status, step, the translator status of the field that refused, the refused range and access; `job_check` 0 (a command check, as the render translator's). Statuses come from `enum agxw_g17_translate_status`, so `agxw_agx3_refusal.c` names the payload field. | agxw-g16-job "refusal: ..." record checks (G2). |
| F4 | A refusal poisons the next valid command. | – | Nothing persistent changes before acceptance. agx16 writes nothing before its own checks pass, except a first render's descriptors, which the next first render writes again. | agxw-g16-job "refusal: a valid render runs after them, the record cleared" (G2). |
| F5 | The open's first command is refused. | `open_common` returns before publication. | Nothing published: no context bit, job not published. The KMD marks the VM idle-broken (JOB_OPEN_FAILED plus REFUSAL evidence); other VMs are unaffected. | agxw-g16-job "open refused: nothing published, the record says LAYERS" (G2). |
| F6 | TTBAT no longer names the job's VM at submit (a hand-off the KMD did not finish). | `agxw_g17_boot_read_context` | Refusal STATE, nothing posted. | agxw-g16-job "TTBAT mismatch: STATE". |
| F7 | The hand-off's census mapping fails in the incoming VM. | `map_census` | Refusal MAPPING, the job unchanged. The KMD contains it to that VM (CONTAIN_HANDOFF). | host: open. |
| F8 | A queue whose USC base is not 2^40, the G16G shader base. | `agxw_profile_context_private_validate` | Context creation is refused. | agxw-g16-job "context: USC base 2^40 admitted", "... 0x4c_0000_0000 refused", "... 2^41 refused" (G2). |

## H. Submit private v6 for offscreen work (G5)

D3D11 on this adapter goes through Mesa's runtime-device bridge (the Vulkan driver beneath DXVK
beneath AuroraD3D11Triton.dll submits on the D3D runtime's own device), and Mesa enters that mode
only when the adapter identity offers submit private v6 (`agx_d3dkmt_identity_is_unified_v6`).
Decision (a) of the plan's G5 section: J715's render-only start offers v6 for offscreen work
instead of waiting for one adapter to own the panel (G7). G5 took it "with no primary write" and
refused every v6 record that declared a write; that premise was wrong (V2), and session 190 failed
on it. G5b (research/g5b-v6-diagnosis.md) takes the write vector as the contract defines it and adds
the driver-key switch `AgxwJ715OffscreenV6` (V7).

| # | Failure | Detection | Outcome | Proof |
|---|---|---|---|---|
| V1 | J715's G17R start reported submit private v5 and refused v6 three times over: `AgxwSubmitArgumentsValidate` (v6 needs the primary-write contract), `AgxwSubmitG17Locked` (the contract must equal "v6"), `AgxwPrimaryWritesAcquireLocked` (v6 without the contract: NOT_SUPPORTED). D3D11 could never get a device. | – | (G5) `agxw_profile_offscreen_v6` is true for J715's render-only start only (and, since G5b, only while `AgxwJ715OffscreenV6` is not 0); StartDevice sets `G17OffscreenV6` from it and the identity then says 6 (`agxw_profile_offscreen_v6_max_version`). With `G17OffscreenV6` the three gates let v6 through; the primary-write contract (`G17PrimaryWriteContract`, the primary pool, scanout) stays off, so v1, v3 and v5 still pass. Every other profile and start: the flag is FALSE and the three conditions are the old ones. | agxw-g16-job "G5: J715's render-only start (G17R) offers v6 offscreen", "G5/G5b: ... only J715 G17R with the switch not 0 gets the offscreen v6 offer". On the Air: s190 (the offer: the D3D runtime loads both drivers, DXGI lists the adapter). |
| V2 | A v6 submit with a write vector on an adapter with no primary. G5 assumed Mesa declares a write only for a BO the KMD flagged PRIMARY or DIRECT_SCANOUT, and refused every v6 record with a write on J715. Wrong: the vector is every GPU write the CPU or another device may observe (`agxw_agreement.h` section 2): render attachments that are CPU-mappable or shared, transfer destinations not proven private, the conservative CPU-visible set of a compute outside a transfer scope, every deferred-clear fill. So G5 refused every job whose result the CPU reads. | Session 190: `AgxwRefusedFenceSeen`/`Completed` 12/12 (s188: 0/0), the journal's SUBMIT PRIVATE_DATA (0xc000000d) at the v6 record sizes; `AgxwHwComputeCount` 39 = 36 (g16cc) + 3. The session's journal check counted neither. | (G5b) No rule: J715 answers a v6 record by the generic v6 rule (`agxw_submit_private_validate_layout` in its VA), as before G5 and as J813. The vector is checked for shape (sorted, no overlap, user VA only, never a driver range, at most 20 ranges and 16,384 pages) and unused after: the AGX3 allocation plans refuse every PRIMARY, DIRECT_SCANOUT, SCANOUT_DONOR and ADOPT_EXISTING shape without the contract, so nothing it names is a primary, and without the contract `AgxwPrimaryWritesAcquireLocked` returns before reading it, a shadow copy-in (only while shadow slabs are live; none in s188 or s190) reads the read vector only, and the `PrimaryWrites` completion stays NULL. Before G5b the refusal was contained but silent: dxgkrnl completed the refused fence and put the device in error, so Mesa's wait returned on memory the GPU never wrote and the next submit failed with 0xC01E0200 (DEVICE_LOST). | agxw-g16-job "G5b: J715 takes a v6 submit with 1/20 write(s) ...", "... session 190's ..." (each record in Mesa's shape, also against Mesa's own check in J715's GET_PARAMS layout), "J715 still refuses every malformed v6 record (14 kinds)", "J715 answers every v6 record by the generic v6 rule", "session 190's 12 refused submits reach the GPU" (on the live job: posted and retired with their own fences); hk-j715-params section 8 (records built by Mesa's own write-set builder and conservative-write predicate). On the Air: s201. |
| V3 | Every Mesa client on this adapter now negotiates v6, Vulkan included: Mesa decides from the identity alone. hk's v6 paths run on G16G for the first time: `AGX_BO_EXPLICIT_CPU_SYNC` command memory, read sets that name only shared and shareable BOs plus the explicitly CPU-dirty ranges, deferred submits, one command per submit. G3's Vulkan run (v3) is no longer what runs (`AgxwJ715OffscreenV6` = 0 brings it back, V7). | – | While shadow slabs are live the KMD copies CPU-authoritative shadow pages in before every job: for v3 every such allocation (the read list is not used); for v6 every allocation but the `EXPLICIT_CPU_SYNC` ones, and of those only the declared ranges (`AgxwSyncExplicitSubmitReadRangesForGpuLocked`), or all of them when Mesa sets `SYNC_EXPLICIT_CPU_SHADOWS`. WRITEBACK coherence stays C3's InvalidateCache contract (J715 still advertises no `DIRECT_WB_CLEAN`, so Mesa keeps calling InvalidateCache for WRITEBACK BOs). | s190 reruns s188's Vulkan rungs (vkcompute, vkcube offscreen, every vkladder rung, aurora-offscreen-test) beside the Direct3D probes. |
| V4 | Clients that send v1, v3 or v5 (g16cc, tools built before G5). | – | Still taken: no contract, so no REVISION_MISMATCH. | agxw-g16-job "G5: J715 still takes v1, v3 and v5"; s190's g16cc regression. |
| V5 | Triton admits a process only by switches in the adapter's driver key, which it found through fixed ACPI device keys. J715's adapter is the root device ROOT\AGXWJ715R, whose instance ID PnP picks at install: every D3D11 device would be refused. | – | (G5) Triton reads `Services\AppleAgxWddmJ715\Enum` (value 0) when no ACPI key exists, then that instance's `Driver` (umd/compat/FAILURE-MODES-test-admission.md row 19). The package sets no switch: a session sets `AgxwFirstDrawAll` (or `AgxwFirstDrawTest` for aurora-offscreen-test.exe) = 0x4631334A on the render device's driver key, as it sets `AgxwRenderArm`. | umd/tests/run-fdgate-tests.sh row 19 (source check). On the Air: s190. |
| V6 | DXVK inside Triton makes its Vulkan device on the first adapter its own DXGI lists, in the Khronos loader's order. If agx16kmd's `vulkan_asahi.dll` lists a device in the armed boot (agx16kmd `GpuBoot` 0), D3D11 on the Glass adapter could run on agx16kmd's Vulkan device. | The probes' "modules:" line (which Vulkan drivers are loaded) and DXVK's log ("Found device"). | open: if it happens, DXVK's device filter (`DXVK_FILTER_DEVICE_NAME`, or `dxvk.conf` `dxvk.deviceFilter`) or a LUID-matched choice in the patched DXVK closes it. | s190. |
| V7 | v6 on this start misbehaves in a way G5b did not foresee, and a session must tell it apart from the rest of the stack without a rebuild. | The probes' `identity:` line says `submit_max=6` or `5`. | (G5b) The driver-key DWORD `AgxwJ715OffscreenV6`, read once by StartDevice on J715's render-only start (the package writes 1): 0 makes no offer, so the identity keeps v5 and the three gates of V1 refuse v6 exactly as before G5 (Mesa then sends v3, as in s188; D3D11 has no device); any other value, or none, is the offer. Read on no other start; no other profile changes whatever it says. | agxw-g16-job "G5b: AgxwJ715OffscreenV6 = 0: ... no v6 offer", "... keeps the identity J715 had before G5 (v5 ...)", "any value of the switch but 0 is the default", "every other profile and start keeps the version it reported ...". The KMD's read is checked by review. |

## What G4 changes, and what proves it

- agx16 (windows-boot-air `agx16/`, copied byte for byte to `g16/`): `agx16_session_recover` and its
  steps (`_handshake`, `_quiet`, `_resync`), behind the session's `recover` flag; the poll's
  `AGX16_HALTED`; the synchronous calls recover by themselves; posts after a recovery install their units
  again (`c_fresh`, `r_fresh`); fault reports counted. Without `recover` nothing changes. After the G4
  review: the drain's budgets hold between further halts (checked before every further answer, which
  waits at most what is left of the 1.5 s: `agx16_session_recover_handshake_within`), and the selected
  fault bank's first read is kept (`first_fault_status`, `first_fault_addr`).
- `core/agxw_g16_boot.c`: the halt report in the poll, `agxw_g16_boot_recover` and `_within` (the
  handshake hook with the time it may take, modelled on `agxw_g15_boot_recover`; b->recovery and one
  AgxwG17RecoveryLog event per halt),
  `_phase`, `_halted`, `_recover_diag`, `_fault_va`. It stays agx16-free: the agx16 calls go through
  three new backend hooks (`handshake`, `phase`, `recover_diag`).
- `core/agxw_g16_job.c`: the service's halt branch, `agxw_g16_job_recover` (modelled on
  `agxw_g15_job_recover`, with its budgets also checked before every further answer and that answer
  cut to what is left of the total), `agxw_g16_job_fail_stop`, the backend hooks. `core/agxw_agx3_job.c`: recovery
  no longer returns BUSY for g16; its fail-stop goes through the g16 one.
- `km/AppleAgxWddmUnifiedRender.c`: g16 in `AgxwG17rIsV27Recoverable` and in the recover, phase, halted,
  diag, fault-VA, fail-stop and service helpers; J715 keeps its pre-G4 render prepare.
  `km/AppleAgxWddmJ715Gpu.c`: the hooks, the diag record, `recover` set after the carrier job.
- Proof: host-tested (agx16 `make test` with `agx16_recover_check`; `run-host-tests.sh` with the grown
  `agxw-g16-job` suite, plain and ASan/UBSan). Mutation-checked after the review: removing the TPC clear
  before the answer, the drain's total check, its window check, the cut of a further answer, or the
  first read of the selected bank each makes a check fail (agx16_recover_check for agx16's drain;
  agxw-g16-job for the job layer's drain, and for agx16's TPC clear and first read through `g16/`). On the Air: session 189 (`windows-driver/xfer-s119/s189.ps1`:
  a USC window without bit 40, a kernel that never ends, a second process, the next jobs, the TDR timing).

## What G5 changes, and what proves it

- `core/agxw_profile.c`: `agxw_profile_offscreen_v6` (J715 and not the unified start), and in
  `agxw_profile_submit_private_validate` J715's v6 rule: no primary-write range, read after the layout
  check (removed by G5b: it refused every job whose result the CPU reads). Every other profile's answer
  is the old one (checked record by record against the pre-G5 rule).
- `km/AppleAgxWddm.c` (StartDevice, after `AgxwG17PublishParams`): `G17OffscreenV6` and the identity's
  `submit_private_max_version` 6 for that start. `km/AppleAgxWddmSubmitSync.c`
  (`AgxwSubmitArgumentsValidate`, `AgxwSubmitG17Locked`) and `km/AppleAgxWddmMemoryCdd.c`
  (`AgxwPrimaryWritesAcquireLocked`): v6 passes when `G17OffscreenV6` is set; the conditions are
  unchanged when it is not.
- `umd/compat/tritonFirstDraw.c`: the J715 driver key through the service's Enum key (V5).
- Proof: host-tested (`agxw-g16-job`, plain and ASan/UBSan; `umd/tests/run-fdgate-tests.sh` row 19).
  Mutation-checked: an offer for every profile, for the unified start too, or for none; no write rule,
  the rule on every profile, a rule that refuses all v6, the rule on the read count, the rule read before
  the layout check (ASan); each makes a check fail. The KMD's three gates are not host-linked: they are
  checked by review and by s190. AppleAgxWddm.sys builds with 0 warnings. Untested on the Air (s190).

## What G5b changes, and what proves it

Session 190's failures were refusals, not coherence (research/g5b-v6-diagnosis.md): G5's J715 rule
refused 12 submits, every v6 record that declared a write. dxgkrnl completed each refused fence and put
the device in error, so Mesa's waits returned on memory the GPU had never written, and the device's
next submit failed with 0xC01E0200 (DEVICE_LOST). No J715 path cleans or invalidates WriteBack lines
after a job, under v5 or v6, and no fence the CPU waits on is written by the GPU (features 0): neither
changed between s188 and s190.

- `core/agxw_profile.c`: the J715 write rule is gone from `agxw_profile_submit_private_validate`;
  J715 answers v6 by the generic rule in its VA, as before G5 and as J813 (V2).
  `agxw_profile_offscreen_v6` takes the switch (0: no offer), and
  `agxw_profile_offscreen_v6_max_version` gives the identity's version: 6 with the offer, otherwise
  what the start reported (V7).
- `km/AppleAgxWddm.c` (StartDevice): reads the driver-key DWORD `AgxwJ715OffscreenV6` on J715's
  render-only start only (absent: 1), and sets `G17OffscreenV6` and the identity from the two core
  calls. The three gates of V1 are unchanged; comments only in `AppleAgxWddm.h`,
  `AppleAgxWddmSubmitSync.c` and `AppleAgxWddmMemoryCdd.c`.
- `targets/j715/windows/drivers/agxw-j715-render/AppleAgxWddmJ715.inf`: package 0.2.715.11, which
  writes `AgxwJ715OffscreenV6` = 1.
- No Mesa change: Mesa checks every v6 record against the same layout before it submits, and the records
  J715 refused were valid. The Vulkan and Direct3D drivers of 0.2.715.7 stay.
- Proof: host-tested. `agxw-g16-job` (plain and ASan/UBSan): the switch, the identity, J715 taking
  1 and 20 writes and session 190's records in Mesa's shape (against Mesa's own check in the layout of
  J715's GET_PARAMS, and J813's), 14 kinds of malformed record still refused, and on the live job
  session 190's twelve refused submits admitted, posted and retired with their own fences.
  `gpu/honeykrisp-port/tests` hk-j715-params, section 8 (MESA_SOURCE = build/mesa-uw-g5): records built
  with Mesa's own read-set rule, write-set builder (`agx_primary_write.h`) and conservative-write
  predicate are taken by Mesa's check and by profile 23's. Mutation-checked (failed checks in
  agxw-g16-job, then hk-j715-params): G5's rule restored 21 and 4; a rule on two or more writes 12 and 2;
  J715's v6 not checked at all 3 and 2; the switch ignored 4; on only at exactly 1, 3; inverted 7; the
  offer on the unified start 3, or on every profile 2; the identity ignoring the switch 2, never v6 2,
  v6 on every profile with the switch on 1; G5 as shipped (its rule, no switch) 25 and 4. The KMD's read
  of the switch is not host-linked: checked by review and in the built image (the call order and the
  value's name). AppleAgxWddm.sys builds with 0 warnings. Untested on the Air (s201).
- Still open, and not G5b's: C5 (CPU-cached memory on a GPU that does not snoop); the session's
  journal check must count refused fences (`AgxwRefusedFenceSeen`, the journal's PRIVATE_DATA,
  FENCE_REFUSED and ARGUMENT entries), which s190's did not.

## What G2 changes, and what proves it

- R6: agx16's `lost()` publishes S1 (windows-boot-air `agx16/src/agx16_session.c`, copied byte for
  byte to `g16/`), and every path in `core/agxw_g16_boot.c` that ends the session calls the backend's
  new `lost` hook before the ASC stops (`km/AppleAgxWddmJ715Gpu.c` `J715Lost`: the session's `ready`
  cleared, S1 through `agx16_session_set_pstate`).
- P4, P6: `agxw_g16_job_needs_settle`; `AGXW_G16_JOB_SETTLE_US` (40 µs, statically below the KMD's
  25 × 2 µs spin) in `core/agxw_g16_job.h`, used by `AgxwJ715BootRender`.
- C3: `agxw_profile_skip_direct_flush` (`core/agxw_profile.c`), used by `AgxwSkipDirectFlush`.
- F1-F5, G1-G4, G7, G9, G10: render and attachment refusal records, all-or-nothing attachment lists
  that every refusal disarms, and agx16's post refusals kept apart from its losses
  (`core/agxw_g16_job.c`).
- F8: a host test of the existing rule.

Proof: host-tested. `tests/run-host-tests.sh` (plain 38/38, ASan/UBSan 37/37, safety 2/2) with the
grown `agxw-g16-job` suite, which now also links `core/agxw_agx3_refusal.c`, so the REFUSAL line's
field naming is checked end to end; agx16's `make test` (`agx16_pstate_check`'s write-back checks);
AppleAgxWddm.sys builds with 0 warnings and passes `check-linked-kernel-stack.py`. Run against the
code before G2, the new checks fail where G2 changed behaviour (19 failures with the old
`agxw_g16_job.c`, 8 with the old `agxw_g16_boot.c`, 42 in `agx16_pstate_check` with the old
`agx16_session.c`); the rest pin behaviour G2 keeps. All of it is untested on the Air.
