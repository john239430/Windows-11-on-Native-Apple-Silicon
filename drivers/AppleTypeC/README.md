# Apple Type-C (TI TPS6598x) Driver

ARM64 KMDF driver for the Apple Type-C / USB-PD / ATCPHY controller stack
(TI TPS6598x / CD321x over I2C/SPMI, plus declarative SoC profiles for T8142
`j813` and T6031 `j516c`).

> [!NOTE]
> **Current status:** Portable register/command codecs (`AppleTypeCCore`) are
> host-tested, and `AppleTypeC.sys` builds (`build-macos.sh`) and loads on live
> J516c (`T6031` ATCPHY + dual SPMI) and J813 (`T8142`) bring-up profiles. Full
> hot-plug, DisplayPort Alt-Mode, and USB4 tunnel policy remain in active
> bring-up. The notes below preserve the original `ACPI\NTAS0041` / J414s core
> contract history.

## Layout

- **`AppleTypeCCore.c` / `AppleTypeCCore.h`** — the portable seam
  (`apple_tps6598x`), ported from the MIT-licensed Aura (inherited Asahi m1n1)
  driver (`src/tps6598x.c`,
  `tps6598x.h`) — the second half of driver #8 in
  `the driver roadmap` ("SPMI + tps6598x PMU/PD"); the SPMI
  transport codec itself is `apple-spmi-core` (a separate driver directory,
  `AppleSpmi`, not duplicated here). It models, with no MMIO/UEFI/WDK/
  transport dependency:
  - the seven register addresses (`MODE`, `CMD1`, `DATA1`, `INT_EVENT1`,
    `INT_MASK1`, `INT_CLEAR1`, `POWER_STATE`) and the 9-byte IRQ bitmap
    width, transcribed literally from `tps6598x.c`/`tps6598x.h`;
  - the 4-character-code ("4CC") command codec — **little-endian**, byte
    order confirmed (not guessed) from two places `tps6598x.c` itself builds
    a 4CC in C (`TPS_MODE_DBMA`, `TPS_CMD_INVALID`) — the *opposite* byte
    order from the sibling `apple-smc-core`'s 4CC key codec, so this seam
    does not borrow that convention;
  - the five named command 4CCs `tps6598x.c` actually constructs (including
    that it is `"Gaid"`, not the guessable all-caps `"GAID"`);
  - the command-response low-nibble decode (`out & 0xf`) and the `CMD1`
    three-way idle/pending/invalid status classification, matching both of
    `tps6598x.c`'s read sites.
  - host-only CD321x connection-state decoding for USB, DisplayPort,
    Thunderbolt, and USB4; strict rejection of contradictory modal flags;
    DisplayPort pin-assignment decoding; and the Apple Host Router cable-info
    word used by Asahi's January 2026 `sven/tbt-wip` ACIO/NHI work. These are
    protocol/state codecs only. They do not power ACIO, boot RTKit, program an
    NHI ring, touch an IOMMU, or expose USB4/DP devices to Windows.

  Left to the runtime (not part of this register/command contract, see the
  seam's own README): the actual I2C or SPMI register read/write transfers,
  ADT/board discovery, the poll/retry timing inside `tps6598x_command`'s
  loop, and higher-level USB-PD/VDM semantics.

- **`AppleTypeC.c` / `.h`** — the KMDF skeleton, modeled on
  `AppleSpi3Diag.c`. `EvtDevicePrepareHardware` walks the resource list the
  PnP manager assigns from the `ACPI\NTAS0041` device's `_CRS` and detects
  an `I2cSerialBus()` connection resource (`CmResourceTypeConnection`,
  `CM_RESOURCE_CONNECTION_CLASS_SERIAL` /
  `CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C`) — real, standard KMDF/SPB
  resource-parsing code, no invented connection ID. It does **not** open a
  `WDFIOTARGET` against that connection: doing so, and driving the actual
  register reads/writes, belongs to `apple-i2c-core`'s PASemi I2C FIFO codec
  (driver directory `AppleI2c`), not duplicated in this scaffold. The
  SPMI-attached variant is entirely out of scope here — Windows has no
  public generic SPMI connection-resource type, and the register-select
  indirection lives in `apple-spmi-core` (`AppleSpmi`).

  Every command exchange therefore routes through `AppleTypeCIssueCommand`,
  which encodes the 4CC with the ported codec (so the call shape is
  demonstrably correct) and then fails closed with
  `STATUS_NOT_IMPLEMENTED` — there is no open transport to carry it. The
  interrupt ISR is wired up structurally but never claims a line: `INT1`
  events are never unmasked, so nothing should assert it.

## What's tested vs. what's a stub

| Component | Status |
| --- | --- |
| `AppleTypeCCore.c/.h` (register/4CC + alt-mode contract) | portable, host-tested: register addresses, sentinels, 4CC codec round-trip, named commands, response decode, `CMD1` classification, CD321x USB/DP/TBT/USB4 state, DP pins, Apple cable-info word |
| `AppleTypeC.c` I2C connection-resource detection | real KMDF code, structurally correct, **unverified on host** (no WDK on macOS) |
| `AppleTypeC.c` SPB target open / register I/O / command exchange | `NEEDS-HARDWARE` stub, `STATUS_NOT_IMPLEMENTED` |
| SPMI-attached variant | out of scope for this driver (see `AppleSpmi`) |
| ISR / DPC | wired up, never claims a line |
| ACIO power/RTKit/tunables, Apple NHI rings/IRQs, USB4 DART, DP crossbar | deliberately host-only research; no runtime enablement |

## Running the host tests

```sh
sh tests/run-host-tests.sh
```

Builds and runs `AppleTypeCCore.c` against `tests/AppleTypeCCoreTests.c` (a
copy of the seam's `test_apple_tps6598x.c`, updated only to include
`../AppleTypeCCore.h`) with `-std=c11 -Wall -Wextra -Wpedantic -Wconversion
-Werror`, then repeats it under Clang ASan/UBSan when `clang` is available.
No WDK is required — this is the acceptance gate for this driver.

## Hibernation (failure model written before the change)

On S4 resume iBoot and aura cold-boot the SoC, and Windows restores the
driver context from the image. KMDF sends D0Entry only; PrepareHardware does
not run again. What can go wrong:

- H1: the port context still says what the PHY did before the image was
  written (`ActivePhyMode`, `PipeState`, `DpAuxOn`, `DpXbarLinkUp`,
  `DpLinkRateMbps`, `DpActivePairs`). The forced re-apply in D0Entry then
  stops a DP link, turns off AUX and drops an xbar link that do not exist
  on reset hardware. It waits for acks that never come, and the xbar is
  left in a state the first-boot path never sees.
- H2: a stale `ActivePhyMode == USB4` makes the re-apply quiesce AppleUsb4
  and power off an ACIO PHY that iBoot already reset.
- H3: `ReconfigCount != 0` skips the USB2 power-cycle that the first
  configure does, so USB2 host bring-up runs on a PHY in its reset state
  without the settle delay.
- H4: `HpmAwake` stays TRUE, but the HPM was reset and must be woken again.
  D0Entry already wakes it every time, so this only needs clearing.
- H5: the reset must not run after plain sleep. With S2R the hardware may
  still hold the state the context describes, and resetting it would skip
  the DP/USB4 teardown that is still needed.
- H6: the reset must keep what the user set (`OverrideMode`,
  `ForceFlip`/`ForcedFlipped`), the mapped apertures and the handoff
  mapping. aura publishes the handoff again at the same ACPI-declared
  address.

The change: D0Exit records whether the system power action is
`PowerActionHibernate` (as AppleAopSensors does). D0Entry after such a D3
resets the per-port soft state, under the lock and before the forced
re-apply, to the values PrepareHardware leaves. It does not touch hardware.
Known gap: with hybrid sleep, a power loss resumes from the image after a
`PowerActionSleep` exit. That case keeps the old behaviour.

Cross-driver calls during sleep and hibernation (also written before the
change):

- Q1: AppleUsb4's poll work item sends `IOCTL_APPLE_TYPEC_GET_STATUS`
  synchronously, and its D0Exit flushes that work item. The default queue
  here was power-managed, so once this device is in D3 the request is held
  until the next D0. If AppleTypeC reaches D3 first (sibling ACPI devices
  have no fixed order), AppleUsb4's D0Exit waits forever, and sleep or
  hibernation hangs until the power watchdog fires (0x9F).
- Q2: the same applies to `IOCTL_APPLE_TYPEC_SET_PIPE` from AppleUsb4's
  port stop, and in the other direction to `IOCTL_APPLE_USB4_QUIESCE` from
  this driver.
- Q3: if the queue is not power-managed, a request can arrive while the
  device is out of D0, or before PrepareHardware has mapped anything. Every
  request that touches hardware must then see `Stopping` under the lock it
  runs under and fail with `STATUS_DEVICE_NOT_READY`.
- Q4: D0Exit sets `Stopping` without holding the locks. A request that was
  already past the check could still touch hardware after D0Exit returns.
  D0Exit therefore takes and releases both locks after setting it.

The change: the default queue is `PowerManaged = WdfFalse`. `Stopping`
starts TRUE in DeviceAdd. The telemetry IOCTLs (`GET_STATUS`,
`DP_GET_STATE`) read only the context and are always answered. Every other
IOCTL fails with `STATUS_DEVICE_NOT_READY` while `Stopping`. AppleUsb4 got
the same change for its queue.

## Building the KMDF driver

```text
powershell -ExecutionPolicy Bypass -File .\Build-Arm64.ps1
```

Requires a Visual Studio Developer Command Prompt with the Windows 11 WDK —
**not run here**; there is no WDK on this macOS host.
`AppleTypeC.vcxproj` is well-formed (KMDF, ARM64 Debug/Release,
`WindowsKernelModeDriver10.0`, `Level4` + `TreatWarningAsError`, every
`.c`/`.h` listed, a fresh `ProjectGuid`, no `vhfkm.lib` dependency), but the
KMDF build itself is **unverified-on-host**.

## Provenance and license

`AppleTypeCCore.c/.h` is ported, with its MIT SPDX header and m1n1
provenance comments intact, from
`~/Developer/WindowsASi/src/apple-tps6598x-core/` (itself ported from the
MIT-licensed Aura (inherited Asahi m1n1) `tps6598x.c`/`tps6598x.h`). All new glue in
`AppleTypeC.c/.h`, the `.inx`, and the build scripts is original and
licensed MIT. This driver is **not production-ready**: it proves the
register/command contract on the host and detects the ACPI-assigned I2C
resource, but does not yet open a transport or issue a real command.
