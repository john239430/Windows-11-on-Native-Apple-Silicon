# ApplePmp

Universal Apple M-series Power Management Processor (PMP) KMDF 1.33 driver (`1.0.8.0`).

## Windows-Visible Contract

- **ACPI binding:** `ACPI\AURAPMP0` (`\_SB.PMP0`, published by Mu `AuraPmpPublisher` from live ADT with a CRC32-authenticated `'PMPH'` reserved-memory handoff blob).
- **Device interface:** `GUID_DEVINTERFACE_APPLE_PMP` (`ApplePmpIoctl.h`), consumed asynchronously by `AppleAgxWddm` for AGX handshake (`AGX_HANDSHAKE`) and GPU busy floor hints (`SET_GPU_BUSY`).
- **Telemetry:** Writes live runtime counters (`ChipId`, `Running`, `Ready`, `Crashed`, `RpcCount`, `FloorAdmitted`, `FloorConfirmCount`, `DispDvfsWord`) under `HKLM\SYSTEM\CurrentControlSet\Services\ApplePmp\Telemetry`.

## Status & Supported Hardware

- **Hardware-verified:** `j516c` (`T6031` M3 Max — dynamic CPU/GPU memory floor `52.6 → 132.5 GB/s`, `DISP_INT=VMAX`, S0ix & S4 resume) and `j813` (`T8142` M5 — T8110 DART, boot-device pre-seed, `AppleAgxWddm` handshake, S0ix).
- **Built / universal scaffolding:** Works dynamically from live ADT across M1–M6 (T8020 / T6000 / T8110 3- and 4-level DARTs, dynamic PTD SRAM report controller, MCC/SLC mcache quota init) with zero hardcoded board addresses.

## Safety Constraints

- Once the PMP ASC CPU is released, it cannot be safely re-probed without a hardware reset; stop/teardown latches a global retired state so a restart fails closed rather than corrupting live SRAM or DMA.
- Pre-seeds active boot devices (`DISP`/`DISPINT` default domain and `ANS`) in PTD SRAM before releasing PMP so active displays do not drop to `VMIN`.
- Uses a non-power-managed IOCTL queue (`PowerManaged = WdfFalse`) with an atomic stopping guard so peer drivers tearing down in D3 cannot deadlock during shutdown/S4.

## Build

```sh
WDK_ROOT=/path/to/wdk-arm64-26100.6584/package/c \
SDK_ROOT=/path/to/windows-sdk-cpp-26100.6584/package/c \
OUT_DIR=/path/to/out \
  drivers/ApplePmp/build-macos.sh
```
