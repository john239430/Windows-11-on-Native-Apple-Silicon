# AppleSmcButtons — power (and lid) button for Windows on J414s

`ACPI\NTAS0054`. Turns the MacBook Pro 14" (M2 Pro / T6020) power button into a
Windows power-button event, so a press raises the OS power menu / sleep and a
long hold shuts down — all under Windows' own power-button policy.

**Status: the decode and the HID collection are host-tested; the
hardware-facing path (VHF child, poll thread, SMC IOCTLs) has never run.**

---

## Where the power button event comes from (the definitive answer)

On an Apple Silicon MacBook the power button **is the Touch ID key**, and it is
**not** anything ACPI can see:

- **Not an ACPI fixed-feature power button.** The platform is ACPI
  *hardware-reduced* — `mu/.../MacBookProEarly2023Pkg/AcpiTables/FADT.aslc`
  sets `EFI_ACPI_6_4_HW_REDUCED_ACPI`. There is no PM1 event block and no
  `PWRBTN_STS` bit, so a fixed-feature power button cannot exist.
- **Not a control-method PNP0C0C button.** The FADT *does* set
  `EFI_ACPI_6_3_PWR_BUTTON` (power button as a control method), but the DSDT
  (`.../DSDT.asl`) declares **no `PNP0C0C` device** — grep confirms there is no
  `PNP0C0C`, `PWRB`, `SLPB`, or `_AEI` anywhere in `mu/`. Even if one were
  added, it would be inert: a control-method button needs a GPE or a
  GPIO/interrupt-signalled ACPI event to run its `Notify(PWRB, 0x80)`, and the
  press signal never reaches the AML namespace — it arrives at the SMC mailbox.
- **Not a NUB/GPIO line Windows can wire to.** The SMC's own mailbox
  recv-not-empty GSIV (865) exists in the SMC `_CRS`, but it fires for *every*
  SMC message; decoding a button from it requires the full RTKit/SRAM command
  engine, which cannot live in AML.

It **is** an **SMC RTKit notification**. The SMC (System Management Controller)
posts a `NOTIFICATION` (message type `0x18`) on its command endpoint whose
32-bit VALUE field encodes the event. Provenance, all from
`linux-asahi` (GPL-2.0/MIT), cross-checked against this repo's SMC core:

- `drivers/input/misc/macsmc-input.c`:
  - `SMC_EV_BTN 0x7201`, `SMC_EV_LID 0x7203` (`type = event >> 16`)
  - `BTN_POWER 0x01` (chassis power, e.g. Mac mini),
    **`BTN_TOUCHID 0x06` (Touch ID / power on MacBooks — this is J414s)**,
    `BTN_POWER_HELD_SHORT 0xfe` (ignored),
    `BTN_POWER_HELD_LONG 0x00` (sent ~4 s before the SMC forces power off)
  - `button = (event >> 8) & 0xff`, `state = event & 0xff` (1 = down)
  - lid packs its state in bits 15:8: `lid = (event >> 8) & 0xff`
- `drivers/mfd/macsmc.c`: notifications are **gated behind writing the `NTAP`
  flag key = true**; until that write the SMC sends no button events. The
  power button is *detected* by the presence of key **`bHLD`** (u32, bit 0 =
  currently held); the lid by key **`MSLD`** (u8).
- This repo: the notification VALUE is `SMC_RESULT_VALUE` = bits 63:32
  (`drivers/AppleSmc/AppleSmcCore.h`), which the transport owner already
  captures as `last_notification` (`AppleSmcSessionCore.c`). It is exactly the
  Linux `event` word.

So the event is delivered to **whichever Windows driver owns the SMC mailbox**
(`AppleSmcGpio`/`NTAS0052` in shipping builds, or the diagnostic
`AppleSmc`/`NTAS0032`), and nothing else can see it.

## Chosen approach: a HID "System Control" source over VHF

Because the event reaches a KMD (not ACPI), the idiomatic Windows path is a
**HID top-level collection on the Generic Desktop page carrying the System
Control usages**, published through VHF (this tree's only HID mechanism):

- Usage Page `0x01`, Usage `0x80` System Control (Application);
  **`0x81` System Power Down** → Windows *power button* policy;
  `0x82` System Sleep → sleep button; `0x83` System Wake Up → wake source.

Reporting System Power Down on the press makes Windows treat it as the power
button and apply the user's configured action (Sleep by default on a laptop),
with no ACPI change. The SMC itself still enforces the ~4 s long-hold force-off
in firmware. This is exactly how a USB keyboard's power key or a VM's ACPI
button reach the same policy engine.

`AppleSmcButtons` is a **resource-less companion devnode** (empty `_CRS`,
`ACPI\NTAS0054`) that, like `AppleSmcBattery`, reaches the SMC through the
owner's `GUID_DEVINTERFACE_APPLE_SMC` interface — it is **never** a second RTKit
owner of the one mailbox.

### How a press is observed

Each 60 ms the poll thread reads the **`bHLD`** u32 via
`IOCTL_APPLE_SMC_READ_KEY`. That read is authoritative for the current pressed
state **and** forces an SMC command round-trip, which drains any queued
button/lid notification. The decode core edge-detects `bHLD` bit 0 and submits
a System Power Down report on the down edge, clearing it on the up edge. This
needs no notification plumbing and works even before `NTAP` is enabled.

## What is in this driver

| File | Tested | Role |
|---|---|---|
| `AppleSmcButtonsCore.{c,h}` | host | SMC event/`bHLD` decode + edge FSM |
| `AppleSmcButtonsHidCore.{c,h}` | host | System Control HID descriptor + report packer |
| `AppleSmcButtonsLink.{c,h}` | — | client of `GUID_DEVINTERFACE_APPLE_SMC` (READ_KEY/GET_STATUS) |
| `AppleSmcButtons.{c,h}` | — | KMDF PnP/power, empty-`_CRS` check |
| `AppleSmcButtonsHw.c` | — | VHF child, report submit, poll thread |
| `AppleSmcButtons.inx` / `.vcxproj` / `build-macos.sh` | — | packaging / ARM64 cross-build (VHF-linked) |

Host tests: `tests/run-host-tests.sh` (plain + ASan/UBSan) — pass.

## Reserved-file changes still required (described, not applied)

These live in files this workstream must not edit; they are specified exactly.

### 1. DSDT — publish the companion devnode (required to load)

Add under `Scope(\_SB)` in
`mu/Platform/MacBookProEarly2023Pkg/AcpiTables/DSDT.asl`, gated like the
battery's `NTAS0053`:

```asl
        //
        // SMC power / lid button bridge (AppleSmcButtons, NTAS0054).
        // Resource-less on purpose: the SMC ASC + SRAM windows belong to
        // \_SB.SMCG (NTAS0052). This devnode only exists so a driver can bind
        // and reach the SMC through GUID_DEVINTERFACE_APPLE_SMC.
        //
        Device(PBTN) {
            Name(_HID, "NTAS0054")
            Name(_UID, Zero)
            Name(_CRS, ResourceTemplate() { })   // empty by contract
#if NTASI_ENABLE_POWER_BUTTON
            Method(_STA) { Return(0x0F) }
#else
            Method(_STA) { Return(Zero) }
#endif
        }
```

No FADT change is needed. In hardware-reduced ACPI the `PWR_BUTTON` flag is
moot (no fixed button exists regardless), and the HID route does not use a
`PNP0C0C`. The existing FADT flags can stay as they are.

### 2. SMC transport owner — enable notifications (optional; lower latency)

The `bHLD` poll works without this. To get event-driven behaviour (and to match
macOS/Asahi), the mailbox owner should, at D0 entry, **write the `NTAP` flag key
= 1** (`ntasi_smc_session_write_small(session, key("NTAP"), &one, 1)` — a
1-byte flag), and add a periodic **drain** (call `ntasi_smc_session_service` on
a timer so notifications are seen even when no other command traffic runs).
Ideally it would also deliver each decoded notification to clients via a small
FIFO / inverted-call IOCTL instead of only retaining `last_notification`; this
driver would then consume that instead of polling `bHLD`. All of this belongs in
the `AppleSmc`/`AppleSmcGpio` owner, not here.

### 3. AppleSmcGpio — serve the diagnostic surface ahead of GpioClx (shipping only)

Against the shipping `AppleSmcGpio` (NTAS0052) transport, the SMC IOCTLs are
exposed as `IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION`, which GpioClx refuses to
route on a device-interface handle — the *identical* blocker
`AppleSmcBattery` documents. Until `AppleSmcGpio` serves its diagnostic surface
before GpioClx's queues (e.g. a WDM IRP preprocess on its own devnode), this
driver can only reach the SMC through the `AppleSmc` (NTAS0032) diagnostic
profile. Fixing it unblocks the battery and this driver at once.

## Limitations

- The `last_notification`/count path collapses multiple events between polls to
  the newest value; that is why the primary path polls the authoritative `bHLD`
  state instead. A 60 ms poll catches every deliberate press.
- HID has no lid switch usage. A lid change (`MSLD` / `SMC_EV_LID`) is
  published as a System Control usage instead: closed is System Sleep, opened
  is System Wake Up. Windows' modern standby acts on both; it does not see a
  lid device, so the Control Panel lid action does not apply.
- `PowerButtonMode` = 1 (driver parameter) restores the earlier Win+L lock chord
  and leaves the lid unreported.
- `LidSwitch` = 1 (devnode Device Parameters, read when the device is added)
  publishes the lid as a `GUID_DEVICE_LID` switch instead, so the Control Panel
  lid-close action applies. Once the power manager has asked the switch for an
  event (`LidEventRequests` > 0) the System Sleep / Wake Up lid reports are not
  sent, so a lid close is reported once; until then they are the fallback.
  `LidCapsQueries`, `LidEventRequests` and `LidEventsDelivered` show which path
  Windows used.
- Everything past the two host-tested cores is unproven on hardware.
