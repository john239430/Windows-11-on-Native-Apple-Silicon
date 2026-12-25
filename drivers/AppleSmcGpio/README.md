# Apple SMC GPIO driver

ARM64 GpioClx client miniport for GPIOs exposed through the Apple SMC
(`ACPI\NTAS0052`). It also publishes the read-only Apple SMC interface consumed
by the battery driver.

## Status

- Portable pin/key mapping and allow-list policy are host-tested.
- The driver cross-builds, signs, packages, and verifies.
- The current J414s pin policy permits only the AFE and STM reset lines used by
  MTP. Hardware acceptance of this miniport remains pending.

## Safety and ownership

The SMC GPIO namespace includes unrelated power rails. A target-specific
allow-list must authorize every requested pin before any write occurs. Pins
25 and 26 map to `gP19` and `gP1a` (apple,smc-gpio); all other pins outside the
allow-list are rejected. A board whose resets sit on apple,smc-low-gpio says so
in the SMCG `_DSD` (`"ntasp,smc-gpio-key-format", "gp%02x"`, J514s), and the
driver then writes `gp19`/`gp1a`; without that property, or with any other
value, it keeps `gP`.

The miniport is mailbox-backed and operates at PASSIVE_LEVEL. It never stops
the system SMC, connects no interrupt, and uses bounded polling. Controller
start remains non-fatal when the SMC session is unavailable so a failed reset
path disables only the affected MTP function rather than the keyboard.

## Interfaces and diagnostics

The GpioClx surface supports the output operations required by MTP. The
controller-specific diagnostic surface supports status and key reads only; it
contains no write verb. `GUID_DEVINTERFACE_APPLE_SMC` lets other devnodes read
keys without claiming the SMC resources a second time.

On interface handles the diagnostic surface is served by a WDM
`IRP_MJ_DEVICE_CONTROL` preprocess on the miniport's own FDO, not by
GpioClx: the class extension (measured, msgpioclx 26100 ARM64) routes the
diagnostic IOCTL to `CLIENT_ControllerSpecificFunction` only for
resource-hub connection handles and refuses it on device-interface handles
with `STATUS_INVALID_DEVICE_REQUEST` -- and a connection handle is exactly
what `BAT0` (empty `_CRS` by design) can never obtain. The preprocess owns
only that one refused shape of request; connection-handle dispatch and all
GPIO I/O pass down to GpioClx unchanged. Telemetry records both the
registration (flag 0x800) and every call served this way
(`diag_preprocess_served`).

Versioned telemetry records the actual session result, shared-memory address,
key-read counters, first successful key, and success marker. A started devnode
alone does not prove the SMC handshake succeeded.

## Layout

- `AppleSmcGpio.c`, `.h`, `.inx`: GpioClx/KMDF integration and SMC interface.
- `AppleSmcGpioCore.c`, `.h`: portable pin policy and SMC key encoding.
- `AppleSmcGpioIoctl.h`: read-only diagnostic contract.
- `AppleSmcGpioTelemetry.h`, `.layout.json`: persisted start evidence.
- `tests/`: policy, telemetry, and package contracts.

## Build and test

```sh
drivers/AppleSmcGpio/tests/run-host-tests.sh
drivers/AppleSmcGpio/build-macos.sh
tools/driver package smc-gpio
tools/driver verify smc-gpio
```

Code is MIT; the pin protocol is reimplemented from Asahi's `gpio-macsmc`.
