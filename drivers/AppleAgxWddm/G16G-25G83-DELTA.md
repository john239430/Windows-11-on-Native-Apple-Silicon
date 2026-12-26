# G16G (J715, firmware 25G83) on AppleAgxWddm: G15C assumptions and G16G values

Target: MacBook Air 15″ M4 (J715), T8132, GPU G16G (ID_VERSION 0x0a021100: one die, one cluster,
10 cores), GPU firmware 25G83, 42-bit UAT, one firmware CPU (gfx-asc). Profile `AGXW_PROFILE_J715`
(23), backend `config.g16` (`core/agxw_g16_boot.c`, `core/agxw_g16_job.c`, the agx16 session in
`g16/`).

The closest backend upstream is G15C on J516c (T6031, M3 Max, firmware 26B123: `core/agxw_g15_*.c`,
`core/G15C-26B123-FAILURE-MODEL.md`). It also has one firmware CPU, the same 31-object InitData
inventory and the same client-aperture VA layout. This file lists the G15C (26B123) values the
G16G (25G83) port could inherit by mistake, with the 25G83 value and where our code sets it.
The failure model is `FAILURE-MODES-g16g-25g83.md`; it also names the later steps (G3, G4, G6, G9).

State:
- **verified**: both values read from the named code in this tree;
- **hardware-proven (sNNN)**: the 25G83 value worked on the Air in that session;
- **unverified**: a document states it, and no code in this tree confirms or uses it.

Upstream's own T8132 profile (12) targets firmware 26B123, not 25G83 (`agxw_g15_boot.c`
`g15_spec_t8132`). Where its value differs from both, the row says so. That profile cannot run on the
Air: it refuses __TEXT below 0x64000, waits for a PPL echo 25G83 never writes, and powers GFX at
SGX+0xe80250.

## Firmware image, handoff and boot

| Item | G15C / T6031 (26B123) | G16G / J715 (25G83) | Source | State |
|---|---|---|---|---|
| Firmware segments | __TEXT 0x60000, __DATA 0x12c000, __DATA_SHARED_RO 0x8000: three | __TEXT 0x60000 at IOVA 0xfffffc0000000000, __DATA 0x13c000 at 0xfffffc0000060000, no __DATA_SHARED_RO: two | `agxw_agx3_boot.h` `AGXW_G15C_TEXT_SIZE`, `_DATA_SIZE`, `_SHARED_RO_SIZE`; `km/AppleAgxWddmJ715Gpu.c` `J715_DATA_SIZE`; the J715 ADT (GLASS-M4-PORT.md). Our code never maps __TEXT. | verified (TEXT from the ADT); hardware-proven (s182) |
| EP1 crash buffer | The firmware's BUFFER_REQUEST names __DATA_SHARED_RO (0xfffffc000018c000, 0x8000); the host echoes it (G15C item 9) | The firmware names its own buffer, a PA in __DATA. agx16 records it and replies nothing, then starts EP 0x20 and 0x21 | `agx16_rtkit.c` `system_message`, `agx16_rtkit_boot` | verified; hardware-proven (s182) |
| PPL handoff magic | 0x4b1d000000000003 at +0x0; the host waits for the firmware's echo at +0x8 after RUN | 0x4b1d000000000002 at +0x0. agx16 reads +0x8 once before it publishes and never waits for an echo | `agxw_g15_boot.c` `PPL_MAGIC_27_2` and the `HANDOFF_MAGIC_FW` wait; `agx16.h` `AGX16_PPL_MAGIC_25G83`, `agx16_session_publish` | verified; hardware-proven (s182) |
| Handoff status word | +0x638 (u8): 0 awake, 1 suspended. Read before a DevCtl tally is mirrored to SGX+0xd60000 | +0x648 according to G15C item 7. Nothing in our code reads it. At publication agx16 writes +0x638 = 1 (u8) when the firmware's magic is absent and +0x640 = 0 (u64), as aurora's stopped-epoch publication does | `agxw_g15_boot.c` `HANDOFF_SUSPENDED`; `agx16_session_publish` | +0x638 (26B123) verified; +0x648 (25G83) **unverified**, and no J715 path depends on it |
| Handoff lock | Peterson: AP +0x10, FW +0x11, turn +0x14 | the same: a G13..G16 constant | `agxw_g15_boot.c`; `agxw_g16_boot.c` `handoff_lock` | verified; hardware-proven (s184: TTBAT[6] for two processes); s182 published only the stopped epoch, which takes no lock |
| GPU power | AFR SGX+0xe80100 and GFX SGX+0xe80110 to PS_ACTIVE, then SGX_START_POKE (SGX+0xd14000) = 0x70001 | The TVM gate 0x380760800 bit 0, then PMGR GFX 0x380700250 to target 0xf, waiting for actual 0xf and not busy. Both sit outside SGX. Upstream's 26B123 T8132 profile uses SGX+0xe80250 | `agxw_g15_boot.c` `PMGR_AFR`, `PMGR_GFX`, `SGX_START_POKE`; `km/AppleAgxWddmJ715Gpu.c` `J715Run` (agx16test's sequence) | verified; hardware-proven (s182) |
| Identity | ID_VERSION 0x07041100; 4 clusters × 10 cores | ID_VERSION 0x0a021100; 1 die × 1 cluster × 10 cores | `agxw_g15_boot.c` `SGX_EXPECTED_VERSION`; `km/AppleAgxWddmJ715Gpu.c` `J715_ID_VERSION` | verified; hardware-proven (s182) |
| AXI2AF | RMW bit 0 of SGX+0x1000104 and +0x1000108 before RUN | the same (also seen in our own macOS trace), plus SGX+0xd06030 = 6 (GravityLinux) | `J715Run`; `tools/gpu_fw_boot_probe.py` notes | verified; hardware-proven (s182) |

## InitData and device control

| Item | G15C / T6031 (26B123) | G16G / J715 (25G83) | Source | State |
|---|---|---|---|---|
| ROOT magic (+0x00) | 0x0c8a836f049604b8 | 0x0c89c357839204b8 | `agxw_g15_boot.c` `ROOT_MAGIC_G15C_26B123`; `agx16.h` `AGX16_VERSION_25G83` | verified; hardware-proven (s182) |
| Object sizes: GLOBALS / MAIN / POWER_PERFORMANCE | 0x1260 / 0x2790 / 0x9c68 (26B123 T8132: 0xe4c / 0x2788 / 0x6c48) | 0xe48 / 0x2658 / 0x6578 | `agxw_g15_boot.c` `g15_spec_t6031`, `g15_spec_t8132`; `agx16_initdata.c` `agx16_object_size[3]`, `[8]`, `[9]` | verified; hardware-proven (s182) |
| DevCtl opcodes and boot order | IMPORT_GLOBALS 0x30 then START 0x0a, both behind one doorbell; no NOP (26B123 T8122/T8132: IMPORT_GLOBALS 0x35, NOP 0x19) | NOP 0x1a (generation 1), IMPORT_GLOBALS 0x34 (generation 2), IDLE_POWER_OFF 0x0a with GLOBALS +0x30 = 0 (generation 3), one doorbell each. 0x0a is START on 26B123 and IDLE_POWER_OFF on 25G83 | `agxw_g15_boot.c` `DEVCTL_OP_*`, the chip specs; `agx16.h` `AGX16_DEVCTL_*`; `agx16_session_ready` | verified; hardware-proven (s182) |
| FirmwareData words | phase +0x5190, generation +0x5180 (u64), scheduler +0x51b4, fwctl +0x5168 | phase +0x4fb0, generation +0x4fa0 (u64, 16 bytes below the phase as on G15C), scheduler +0x4fd4, fwctl +0x4f88 | `agxw_g15_boot.c` `FWDATA_*`; `agx16.h` `AGX16_FD_*` | verified. Phase 1 at +0x4fb0 and generation 1 at +0x4fa0 were read on the Air at the 2026-12-03 fault (a USC window without bit 40; the FirmwareData dump of that run, windows-boot-air runs/gpu-initdata/20261203-211707). G4 writes the phase (2, then 0) and compares the generation at phase 1 and 3: untested on the Air (s189) |
| Recovery snapshot | not used by Glass's G15C code | FirmwareData +0x40b8, 448 eight-byte entries (aurora fw/initdata.rs, a fact only). Our one dump at a halt holds one entry: low word 0xf7, high word 0x100, the job's target stamp; the 448 entries end at +0x4eb8, before the next nonzero words at +0x4ec0; dumps after retired jobs hold none | `agx16.h` `AGX16_FD_SNAPSHOT*`; agx16 `read_snapshot` | **unverified layout**: G4 records it (AgxwG17RecoveryLog) and decides nothing by it; `agx16_session.recover_snapshot` (off) would require an entry naming the job |
| P-state selectors (GLOBALS) | +0x8c, +0x90, +0x9c, booted at the top state (S8, 800) and scaled by `agxw_g15_boot_set_effort` | +0x88, +0x8c, +0x98 = 100: S1 (338 MHz) at boot, raised only on request (`agx16_session_set_pstate`), S1 again on any loss (G2) | `agxw_g15_boot.c` GLOBALS block; `agx16.h` `AGX16_GLOBALS_PSTATE*`, `agx16_initdata.c` | verified. Whether 25G83 follows a raise without the PMP: s185 |
| Progress watchdogs (GLOBALS, ms) | +0x99c / +0x9a0 / +0x9a4 = 1500 / 1000 / 1500 (3D, TA, compute); +0x9cc / +0x9d0 / +0x9dc = 4000 / 4400 / 4400 | +0x998 / +0x99c / +0x9a0 = 1500 / 1000 / 1500; +0x9c8 / +0x9cc = 750 / 800 (aurora's) | `agxw_g15_boot.c` GLOBALS block; `agx16_initdata.c` `globals_fixed` | verified; the 25G83 values are untested on the Air (agx16 changed them on 2026-12-24) |
| Soft-fault word (GLOBALS) | +0x1235 = 3 | +0xe28 = 3 (26B123 T8132: +0xe2c) | `agxw_g15_boot.c` `globals_soft_fault_off`; `agx16_initdata.c` | verified. SOFT_FAULTS is not advertised on J715 (G6) |
| Command-submission word (GLOBALS) | +0x74 = 1 (26B123 T8132: +0x7c) | agx16 writes 1 at +0x78 and nothing at +0x74 or +0x7c; that +0x78 is the same word is **unverified** (agx16 does not name it) | `agxw_g15_boot.c` `globals_cmd_sub_off`; `agx16_initdata.c` `globals_fixed` | the 25G83 InitData is hardware-proven (s182) as a whole |
| Perf table | 9 rows, top S8 | 10 rows, top S9 (1470 MHz), from the J715 ADT perf-states | `agxw_g15_boot.c` `dvfs_count`; `J715Run` `core_mhz` | verified |

## Work, completion and scheduling

| Item | G15C / T6031 (26B123) | G16G / J715 (25G83) | Source | State |
|---|---|---|---|---|
| Binding generation | 8 bytes at TA +0x917, FS +0xc5f, compute +0x88b; the next fields 7 bytes later | 1 byte at the same offsets (TA 0x917, FS 0xc5f, compute 0x88b), 1..255, never 0; the session keeps it, and a VM hand-off that changes the roots bumps it | `agxw_g15_job.c` `TA_/FS_/CP_GENERATION_OFF` (put64); `agx16_render.h` `AGX16_TA_/FS_GENERATION`, `agx16_graph_compute.c` `GENERATION` (put8); `agxw_g16_job.c` `adopt_vm` | verified; one bump hardware-proven (s184: the second process's results exact); the 255 → 1 wrap is untested on the Air |
| Completion pointer | work +0x91f (TA), +0xc67 (FS), +0x893 (compute) | work +0x918 (TA), +0xc60 (FS), +0x88c (compute). The sequence slots that carry them are the same: +0x85, +0xa5, +0x71 | `agxw_g15_job.c` `*_COMPLETION_OFF`; `agx16_render.h` `AGX16_TA_/FS_COMPLETION`, `agx16_graph_compute.c` `COMPLETION` | verified; compute and render hardware-proven under agx16kmd |
| Work containers | TA 0x940, FS 0xca0, compute 0x2000, QueueInfo 0x24c0 | the same sizes | G15C item 17; `agx16_render.h`, `agx16.h` | verified |
| Register selectors (TA / FS / compute) | 72 / 79 / 22; 4-cluster ComputeRegs | 66 / 82 / 24; one cluster | G15C item 17; `agx16_render.h` (the 66- and 82-record works), `agx16_graph_compute.c` `sel[24]` | verified; hardware-proven under agx16kmd |
| Completion delivery | gfx-asc mailbox IRQ 992 (J516c) and the firmware rings | No IRQ. The G17R start is a ROOT device: completion is polled, 250 µs while fences are outstanding, 16 ms idle, plus the KMD's 25 × 2 µs spin when `needs_settle` says so | `km/AppleAgxWddmCompletion.c`; `agxw_g16_job_needs_settle` | verified; polled retirement hardware-proven (s184); interrupts: G9 |
| Retirement | Full stamp, `qstate.DONE == qstate.WRITE`, `qinfo.busy == 0` | Both stamps at the target, QSTATE READ at the head, the channel's COMPLETION at its producer (TA and FS for a render), all holding for `settle_us`: 40 µs on J715 (`AGXW_G16_JOB_SETTLE_US`; agx16kmd keeps 100) | `agx16_session_poll`; `km/AppleAgxWddmJ715Gpu.c` | verified; the rule at 100 µs is hardware-proven (s184); 40 µs is untested on the Air |
| Pipelining depth | render 16, compute 24 | 1: `can_pipeline*` = 0, the KMD queues the rest | `agxw_g15_job.c` `G15_UNITS`, `G15_CP_UNITS`; `agxw_g16_job.c` | verified |
| Recovery | In place: phase 1 → 2 → 3 → 0 at +0x5190 with the generation unchanged; TPC clean at phase 1; a drain answering further halts (in-flight count + 4, at most 32) within 1.5 s; stamp, UMA, PB and unit resync; a binding-generation bump | (G4) The same at +0x4fb0/+0x4fa0 (agx16 `agx16_session_recover_handshake`, `_quiet`, `_resync`; `agxw_g16_boot_recover`, `agxw_g16_job_recover`): at most 32 further halts, the attempt within 1.5 s and each drain within 500 ms, both checked before every further answer too (G15C checks them between polls only) and the last answer cut to what is left; at most 32 halts in 10 s; consumed and idle for 20 ms is drained; a lagging channel COMPLETION is caught up (25G83's retirement reads it; G15C's does not). A timeout without a phase 1 stays a loss | `agxw_g15_job.c` `agxw_g15_job_recover`; `agx16_session.c`; `agxw_g16_job.c` | G4: built and host-tested; untested on the Air (s189) |
| GPU MMU fault banks | SGX +0xd800 selector, +0xd8c0 status, +0xd8c8 address << 6; T6031 16 banks, upstream's 26B123 T8132 8 | 8 banks, the same registers (64-bit); G4 reads the bank selected already first and keeps that read (G15C's `first_fault_*`, in case the status clears on read), then all 8, and writes the selector back | `agxw_g15_boot.c` `SGX_FAULT_*`, `g15_spec_t8132.fault_banks`; `agx16.h` `AGX16_SGX_FAULT_*` | verified against G15C's code; status and address read on the Air (2026-12-03: 0x81690a2311, 0x10000000480); the selector write is untested on the Air (s189) |
| Timestamps | Firmware stamps at 24 MHz | The CPU's CNTVCT_EL0 at the job's post and at its retirement, at the boot's `counter_hz` (CNTFRQ_EL0, about 1 GHz measured on T8132). One span covers TA and FS. Firmware ITS ticks unused (G6) | `agxw_g16_job.c`; `km/AppleAgxWddmUnifiedRender.c` `AgxwG17rTimestampHz`; `J715FillConfig` | verified |

## VM, memory and coherency

| Item | G15C / T6031 (26B123) | G16G / J715 (25G83) | Source | State |
|---|---|---|---|---|
| Shared job context and ttb1 | context 5 (`AGXW_VM_G17_FIRST_CONTEXT`); ttb1 = the adapter's empty upper root, valid, with the context in bits 48..63 | context 6; ttb1 = 0. agx16 keeps context 5 for its own carrier job, as under agx16kmd | `km/AppleAgxWddmUnifiedRender.c` (`SharedContext`, `AgxwG17rTtb1`); `agxw_g16_boot.c` `valid_context` | verified; hardware-proven (s184) |
| KMD VA ranges | [0x10_0200_0000, 0x10_8000_0000) and [0x70_0000_0000, 0x71_0000_0000) | the same; agx16's client-aperture objects all sit in the second | `agxw_profile.c` `[23]`; `agxw_contract.c` static assert | verified |
| USC window | the queue's `usc_exec_base` | 2^40 only (the G16G firmware needs bit 40) | `agxw_profile_context_private_validate` | verified; host-tested (G2) |
| User leaf class | AttrIndex 2, IO-coherent with the CPU caches (upstream's comment) | AttrIndex 2, not snooping: CPU writes through a cached view showed old memory (agx16, session 140); agx16's client leaf 0x00c0000000000c8b | `km/AppleAgxWddmProbe.c` `AgxwLoadTunables`; `agx16_session.h` `alloc_client` | the G16G fact is a hardware observation under agx16kmd |
| Per-submit direct WriteBack flush | skipped by default on every generation but G13 (`AgxwDirectFlushPolicy` auto) | never skipped, whatever the registry says (G2) | `agxw_profile_skip_direct_flush`; `AgxwSkipDirectFlush` | verified; host-tested (G2). J715's G17R path does not consult it (failure model C4) |
| DIRECT_WB_CLEAN | advertised | not advertised: the G17R start has no v6 read-range clean (G5's offscreen v6 adds none) | `km/AppleAgxWddmUnifiedGpu.c` | verified |
| Submit private version | the unified start: v6 only, with the primary-write contract (primary pool, scanout); a G17R start: v5 at most (v1, v3, v5) | (G5) the G17R start reports v6 without the contract, v1, v3 and v5 as before; so Mesa's clients (Vulkan, and D3D11's runtime-device bridge) send v6. (G5b) Every well-formed v6 record is taken, its write vector included (G5 refused any write: session 190); the driver-key DWORD `AgxwJ715OffscreenV6` = 0 reports v5 and refuses v6 as before G5 | `agxw_profile_offscreen_v6`, `agxw_profile_offscreen_v6_max_version`, `agxw_profile_submit_private_validate`; `km/AppleAgxWddm.c` StartDevice, `AgxwSubmitArgumentsValidate`, `AgxwSubmitG17Locked`, `AgxwPrimaryWritesAcquireLocked` | G5: s190 (the offer runs; every v6 record with a write refused); G5b: built and host-tested; untested on the Air (s201) |
| UAT table clean | per `agxw_profile_needs_uat_clean` | yes (as upstream's T8132) | `agxw_profile.c` | verified |
| GPU-off | power gating through PMGR | the ASC stop only, confirmed through CPU_STATUS or accepted with RUN clear; GFX stays powered | `agxw_g16_boot_gpu_off` | verified; untested on the Air |
