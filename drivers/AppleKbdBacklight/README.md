# Apple keyboard backlight (FPWM)

Host-tested FPWM brightness core and an ARM64 KMDF driver for Apple Silicon
internal keyboard backlights. The backlight is channel 0 of the board's fixed
PWM block (`fpwm1` on the audited base chips, `fpwm0` on the audited Pro/Max
chips) — not an SMC key and not an MTP/DockChannel HID report. This path is
independent of MTP input and needs no interrupt, DART, firmware, or
coprocessor.

Status: host-tested and cross-compiled; **not hardware-proven**.  See
`drivers/AppleKbdBacklight/README.md` for the mechanism evidence and the
first-hardware-run plan.

## Windows-visible contract

`AppleKbdBacklight.inx` binds `ACPI\NTAS0051` (`\_SB.KBL0`). New `_CRS`
tables publish two or three memory resources in this order, and no interrupt:

1. Keyboard FPWM register block: CTRL `+0x00`,
   OFF_CYCLES `+0x18`, ON_CYCLES `+0x1c`.
2. The exact four-byte FPWM leaf power-state register.
3. When the leaf has a software-controlled parent, that exact four-byte
   parent power-state register.

Publishing exact PS registers makes the driver chip-independent and avoids a
real ambiguity found in the Asahi audit: T8103 and T8112 have the same FPWM
and PMGR page addresses but different leaf offsets. Existing Aurora J414s
firmware remains supported with its two-resource page contract
(`0x39b030000`, `0x4000`; `0x290280000`, `0x1000`, offsets `0x1c0/0x1e8`).
The production J614s/J616s M4 Pro/Max pair is also recognized
(`0x429040000`, `0x4000`; `0x502280000`, `0x1000`, offsets `0x120/0x138`).
Every other chip must use exact-register resources; unknown page pairs fail
device start without touching MMIO.

An unexpected interrupt or connection resource fails device start: the
tables and the driver would disagree about the platform.

## Driver behavior

- D0 entry raises the firmware-described optional parent and FPWM leaf to ACTIVE with
  the exact Aura read-modify-write-poll sequence (shared `ApplePmgrCore`
  seam), bounded at 10000 polls.  Any failure (`DEV_DISABLE`, `PARENT_OFF`,
  timeout) fails D0 entry **before** the first FPWM register access, because
  touching an unpowered Apple SoC block can hang the fabric.
- Brightness N/255 is converted with the exact Linux arithmetic
  (`leds-pwm` duty = period*N/255 truncated; `pwm-apple` cycles at 24 MHz
  over a 40000 ns period, 960 cycles total) and written in the pwm-apple
  order ON, OFF, CTRL (cycle registers are shadowed until the CTRL write).
  Brightness 0 writes CTRL=0 (constant-low output).
- A device interface (`GUID_DEVINTERFACE_APPLE_KBD_BACKLIGHT`) exposes
  `IOCTL_APPLE_KBL_GET_BRIGHTNESS` / `IOCTL_APPLE_KBL_SET_BRIGHTNESS`
  (`AppleKbdBacklightIoctl.h`) on a power-managed sequential queue.
- The boot brightness comes from the `DefaultBrightness` service parameter
  (INF default 128).
- **Windows Dynamic Lighting.** The driver is also a Virtual HID Framework
  source (`vhf.sys` is installed as its lower filter) and publishes one HID
  LampArray collection (usage page 0x59): LampArrayKind Keyboard, four
  programmable RGB zone lamps across a 275 x 110 mm key field, purposes
  Control|Illumination, 10 ms MinUpdateInterval.  The descriptor is
  Microsoft's ArduinoHidForWindows LampArray descriptor byte for byte.
  Report parsing and the state machine live in the host-tested
  `AppleKbdBacklightLampArray.c`.  The one white PWM channel shows the
  brightest committed lamp, each lamp's level being max(R, G, B) (the
  intensity channel is ignored because the lamps declare a single intensity
  level, as in Microsoft's reference device); that 0..255 level then goes
  through the same leds-pwm/pwm-apple mapping as before.  Batches apply on
  LampUpdateComplete; malformed updates are ignored as HUT 26.11 requires.
  While the LampArray is autonomous (Dynamic Lighting off, or no
  controlling app) the driver-owned level is shown; disabling autonomous
  mode keeps that level until Windows commits its first update.
  VHF creation is best-effort: without it the backlight still runs at the
  driver level.
- D0 exit stops the PWM and restores the FPWM leaf to its pre-driver state.
  A shared parent such as `ps_sio` is never lowered.

`AppleMtpHid` maps the top-row F5/F6 keys (in media mode) to
`IOCTL_APPLE_KBL_GET/SET_BRIGHTNESS` steps of 16.  Those change the
driver-owned level, which is visible only while the LampArray is
autonomous.  Nothing here depends on them.

## Build and tests

Portable brightness/cycle arithmetic, register contract, and LampArray
descriptor/report parsing and color mapping:

```sh
sh drivers/AppleKbdBacklight/tests/run-host-tests.sh
```

Cross-build the ARM64 KMDF package with the repository's macOS WDK
dependencies:

```sh
drivers/AppleKbdBacklight/build-macos.sh
```

The Visual Studio/WDK equivalent is `AppleKbdBacklight.vcxproj`.

## Provenance

- Register model: mainline `drivers/pwm/pwm-apple.c` (Dual MIT/GPL).
- Brightness scaling: `drivers/leds/leds-pwm.c` `led_pwm_set()`.
- Platform data: Asahi Linux `t600x-j314-j316.dtsi` (led-controller,
  `pwms = <&fpwm0 0 40000>`, max-brightness 255) included by
  `t602x-j414-j416.dtsi`; `t602x-die0.dtsi` (fpwm0 `0x39b030000`);
  `t602x-dieX.dtsi` (pmgr_east `0x290280000`); `t602x-pmgr.dtsi`
  (`ps_sio` `0x1c0`, `ps_fpwm0` `0x1e8`), commit
  `030248d39b401c94695c9f7df2fed630d35120cd`.
- Cross-generation corroboration: live macOS ADT `pwm0` node
  (`fpwm,s5l8920x`) with `kbd-backlight` child, `pwm-frequency` 24000000,
  `high-period + low-period = 960` cycles.
- Cross-chip audit: current Asahi Apple DTS files for T8103, T8112, T600x,
  T602x, T8122, T6030, T6031, and T8132; production Apple Device Trees for
  J614s/J616s (T6040/T6041). M5 does not reuse an older page layout unless
  firmware explicitly publishes exact PS registers.
