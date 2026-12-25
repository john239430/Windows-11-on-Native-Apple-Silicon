# Failure Modes: J316s Heavy-Multitasking Hang and Stage-18 TDR Lockup (0.1.927.0)

This note enumerates the failure modes analyzed prior to implementing the `0.1.927.0` fixes across `agx-hwdata-iomap-core`, `agx-heap`, `agxw_queue`, `agxw_tdr_policy`, and the `AppleAgxWddm` kernel driver.

## 1. Invalidated Queue Backing Reuse While GPU Stays Powered
- **Retiring queue backing immediately on `DestroyContext`:**
  When short-lived processes exit while DWM or background workloads keep the GPU powered, `DevCtrl` `DestroyContext` invalidates `GpuContextData`, while running `VDM`, `ISP`, and `CDM` data masters still hold pointers into `QueueInfo`, `RingState`, `Ring`, `GpuBuf`, `NotifierList`, `Notifier`, and `Threshold`. Reclaiming and zero-reinitializing those allocations before firmware `StatsMsg::PowerOff` (`tag == 0x03`) causes an ASC firmware hang (`work_queue_rptr[2]` advances while `event` never fires, `poll_count = 100000`).
- **Pre-destroy `PowerOff` race:**
  If a firmware `PowerOff` sits unread in the `STATS` auxiliary RX ring before `DestroyContext` invalidation completes, consuming it *after* queuing the retired queue transaction would falsely release a queue that did not precede that `PowerOff`. Mitigation: drain pending `STATS` messages under `DeviceLock` *before* pushing a retired queue transaction into the powered-queue ring.
- **Unbounded queue churn without `PowerOff`:**
  Under sustained 120 Hz DWM + installer/compute load where the GPU never goes idle, queuing every destroyed queue forever would exhaust `NTASI_AGX_HEAP_MAX_NODES`. Mitigation: bound the FIFO to `AGXW_POWERED_QUEUE_CAPACITY` (96) with oldest-first eviction (`ntasi_agx_heap_retire`), raise `NTASI_AGX_HEAP_MAX_NODES` and `NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS` to `2048u`, and evict oldest powered entries on `CAPACITY` pressure during `AgxwQueueReserveLocked`.
- **Stale queue entries across teardown or TDR physical stop:**
  Holding powered-queue entries past adapter teardown (`HeapSetState` destroy) or a full GPU restart/abandon would leak active heap nodes (`active_count != 0`) or quarantine dead-epoch nodes. Mitigation: drain and retire/discard all `PoweredQueues` entries on `AgxwQueueAbandonAllLocked`, retained epoch rebuild, and `AgxwTeardownQueueBackend`.
- **`STATS` RX ring wrap and malformed slots:**
  Scanning `NTASI_AGX_INITDATA_CHAN_STATS` across a wrap boundary (`before_rptr + advanced >= entry_count`) or on undersized/NULL buffers must never read out of bounds or misread truncated messages.

## 2. `T6000` (`0x6000`) `HwDataB` MMIO Mismatch and Unimplemented SGX SRAM
- **Wrong Analog Temp Sensor MMIO base on `T6000`:**
  Mapping `0x28e494000` (`T6001`/`T6002`) instead of `0x28e488000` (`T6000`) in `io_mappings[7]` directs firmware temperature/power telemetry accesses at non-T6000 MMIO while leaving `0x6001`/`0x6002` expectations intact.
- **Mapping `0x404d60000` (`T602x` SRAM) on `G13` / `T6000`:**
  `T600x` has `sram_base = None`. Mapping `0x404d60000` and writing `HwDataB.sgx_sram_ptr` exposes unimplemented SGX MMIO to G13 firmware. Retained UAT rebuilds (`retained_mappings == TRUE`) must keep the exact same `MmioMappingCount` (`14` or `13` instead of `15` for `G13`) across warm TDR restarts.

## 3. Missing Immediate ASID TLBI on `!AgxwUsesAgx3Backend` (`G13`/`G14X`)
- **Negative and stale walk-cache entries on published processes:**
  Because Apple UAT caches unmapped (`0 -> valid`) PTEs and intermediate page-table walks and `dxgmms2` does not issue `DXGK_OPERATION_FLUSH_TLB` for `0 -> valid` updates, skipping immediate `ASIDE1OS`/`VMALLE1OS` on `G13` in `AgxwUpdatePageTable`, `AgxwCopyPageTableEntries`, and `AgxwPagingChangeEndLocked` lets GPU engines fault or read stale mappings when `new_pipe_mask == 0`.
- **Dead-GPU / uninitialized guard:**
  Calling TLBI helpers before `HardwarePrepared` or while `!FirmwareBooted` must be a safe no-op without touching torn-down UAT state.

## 4. Stage-18 TDR Restart SoC External Abort (`AgxwRestartAscCpuRetained`)
- **Reading `SGX` (`sgx_poke` `0x404d14000`) or `ASC` MMIO when `PMGR_GFX` is not `ACTIVE`:**
  Under `APPLE_PMGR_AUTO_ENABLE` or after ASC stop, `PMGR_GFX` can transition to `CLKGATE`/`PWRGATE`. Any `READ_REGISTER_ULONG` / `WRITE_REGISTER_ULONG` on `SGX` or `ASC` when `PS_ACTUAL != APPLE_PMGR_PS_ACTIVE` (`0xf`) or `(reg & (DEV_DISABLE | RESET)) != 0` triggers a synchronous External Abort / `SError` into EL2 (`aura`), hard-locking the entire guest SoC.
- **100 us `AUTO_ENABLE` rollback and reset while disabled (`AgxwPulseGfxReset`):**
  `apple_pmgr_gpu_power_down` rolls back `APPLE_PMGR_AUTO_ENABLE` on a 100 us timeout, and asserting `DEV_DISABLE`/`RESET` when `PS_ACTUAL != ACTIVE` violates `pmgr_reset_device` (`stack/aura/src/pmgr.c`) on `reset-noaccess-poll = 1` hardware. Clearing `AUTO_ENABLE` directly and driving `PS_PWRGATE` with a bounded 40 ms poll, only pulsing reset when `PS_ACTUAL == ACTIVE`, avoids wedges and External Aborts.
- **Restart retry invariant on `GpuPower`:**
  If `AgxwPowerCycleGpuDomainsForTdr` reactivates `GFX` (setting `active = true`, `committed = false`, `auto_enabled = false`) and a subsequent step fails closed, requiring `committed && auto_enabled` in `AgxwReplayRetainedUatEpochLocked` or `AgxwRestartAscCpuRetained` would permanently block retry. Only `active && !recovery_required` is required before `AgxwRestartFirmwareRetained` re-enables auto-PM.
