# Apple USB4 host-router driver & portable components

KMDF driver (`AppleUsb4.sys`, declarative SoC profiles for T6031 `j516c` ACIO v1
and T8142 `j813`) and host-tested portable cores for Apple's ACIO/USB4 host
router. `AppleUsb4.sys` cross-builds (`build-macos.sh`) and loads on J516c/J813
bring-up profiles; full hot-plug, DisplayPort/PCIe tunneling, and XDomain remain
in active bring-up.

## Why a platform driver is required

Windows' inbox USB4 stack expects a PCI-enumerated, specification-compatible
NHI. Apple's host router is SoC MMIO behind an Apple DART, uses generation-
specific ring and interrupt layouts, requires an RTKit coprocessor and PHY
bring-up, and consumes vendor-specific cable information. These differences
cannot be described by an INF alone.

A firmware-created static USB3 tunnel remains the cheapest end-to-end proof for
the current target. A guest driver is still required for hot-plug, topology,
DisplayPort/PCIe tunnels, authorization, and host-to-host networking.

## Implemented components

- `AppleUsb4NhiCore.c`, `.h`: ring geometry, descriptors, doorbells, PDFs, and
  interrupt mapping.
- `AppleUsb4AcioCore.c`, `.h`: ordered ACIO bring-up/teardown, power-domain
  remapping, and Apple cable-info encoding.
- `AppleUsb4RouterCore.c`, `.h`: router configuration channel and capability
  walk.
- `AppleUsb4TunnelCore.c`, `.h`: Type-5 hop and USB3 tunnel activation.
- `tests/`: strict-warning and sanitizer coverage.

Not implemented: driver/INF integration, DART/AIC/RTKit binding, DROM, TMU,
CLx, XDomain, or DP/PCIe tunnel management.

## Sleep and hibernation (failure model written before the change)

- U1: after S4, iBoot cold-boots the SoC, but the restored context still
  says `Powered`, `CioResetDone`, `RtkitActive`, `NhiActive` and
  `DartActive`. The first poll after D0Entry calls `RtkitDrainMailbox` and
  reads NHI rings on an ACIO block whose CIO reset was never deasserted on
  this boot. Touching RC/MBOX/NHI before CIO_RESET is a synchronous external
  abort.
- U2: `IOCTL_APPLE_USB4_GET_STATUS` reads `ACIO_M3_STAT` and the DART params
  while `RtkitActive`/`DartActive` are set. It hits the same unpowered
  blocks if it is asked between D0Exit and the next D0Entry.
- U3: with ports still running at D0Exit, the NHI and DART keep doing DMA
  while the hibernation image is written.
- U4: the poll work item calls AppleTypeC synchronously
  (`QueryTypecStatus`), and so does port stop (`SetTypecPipeTarget`). If
  AppleTypeC already went to D3 with a power-managed queue, the work item
  flush in D0Exit never returns and sleep hangs. AppleTypeC's queue is no
  longer power-managed (see its README, Q1-Q4). This side needs the same
  change for `IOCTL_APPLE_USB4_QUIESCE`, which comes from AppleTypeC.
- U5: if this queue is not power-managed, start, stop, quiesce, link probe
  and config-space requests can arrive out of D0, or before PrepareHardware.
  Each must check `Stopping` under `Lock`.
- U6: D0Exit stopping a port must not leave `ManualOverride` set, or the
  poll would not start the port again after resume.

The change:
- D0Exit for a sleep or hibernate D3 sets `Stopping`, stops the timer and
  flushes the poll work. Then, under `Lock`, it runs `AcioStopPort` (the
  same path a cable unplug takes) on every port not in `OFF`, while the
  hardware is still powered.
- On D0Entry every port is in `OFF`, and the poll brings USB4 back up from
  AppleTypeC's status the way it does at first boot.
- `Stopping` starts TRUE in DeviceAdd. The default queue is not
  power-managed. Requests that touch hardware fail with
  `STATUS_DEVICE_NOT_READY` while `Stopping`, and `GET_STATUS` answers from
  the cached values.

## Build and test

```sh
drivers/AppleUsb4/tests/run-host-tests.sh
```

Target-specific T6020 and J414s facts remain in Aura target documentation and
fixtures rather than generic core APIs.
