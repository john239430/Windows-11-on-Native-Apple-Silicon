# N1 exclusive bus backend

The Windows backend uses a dedicated ACPI-enumerated bus owner. Mu must grant
it the N1 host-controller resources instead of exposing that controller through
the generic PCI root. The driver must not rewrite bus numbers, BARs or MSI
capabilities belonging to `pci.sys`. Radio PDOs remain normal PnP devices and
receive the existing platform interface and a read-only PCI identity interface.

## Failure model written before implementation

- A missing, duplicate, overlapping, translated-to-another-address or wrong-size
  ACPI resource must fail before mapping or changing hardware. The ACPI ID is
  specific to J813 and this ownership contract. A registry switch cannot grant
  ownership. Mu must exclude the same controller from PCI/MCFG enumeration.
- Firmware must be read from the fixed system-driver path, bounded to 64 MiB,
  checked against the provisioned SHA-256, and held immutable through boot.
  Missing or mismatched provenance must fail before hardware startup.
- Allocation must preserve the original kernel allocation token, ensure the
  physical address is 16-KiB aligned and below the DART PA limit (the CPU VA
  needs only natural alignment; Windows maps contiguous memory at 4 KiB),
  and free only through the core's confirmed-drain path.
- A cyclic/invalid capability list, incorrect root/endpoint identity, disabled
  bridge window or BAR outside the granted aperture must prevent startup.
  Both halves of a 64-bit BAR's sizing mask must be validated, and assigned
  BARs, bridge windows, MSI addresses and bus-master enable require readback.
  A failed cycle after releasing PERST must not leave software claiming that
  reset is still asserted; a subsequent global drain must assert it again.
- The measured Linux port sequence must cease endpoint configuration accesses
  while the link is down, retain DMA allocations, restore bridge windows before
  endpoint configuration and check the waits that sequence requires (GPIO
  readback, PHY handshakes, port RUN, LTSSM L0, endpoint identity). A timeout
  there must stop the sequence and retain affected memory. Waits that Linux
  does not require are recorded, not required; see
  [the J813 port cycle note](../../docs/j813-n1-port-cycle.md).
- Clearing BME or seeing Transactions Pending clear alone is not a DMA-drain
  certificate. A per-radio drain requires advertised PCIe FLR completion; if
  unavailable, fail closed without resetting the sibling. Global drain uses
  asserted PERST (GPIO readback) with the root port's command register and
  secondary bus cleared (readback). Link-down indicators are evidence only: on
  J813 hardware `PORT+0x804` bit 2 did not clear in time. No silent fallback
  or sleep-only reclamation is permitted.
- Child PDOs must be bound before publishing the platform interface. Removal
  must stop new queries, retain outstanding interface users, and keep MMIO and
  DMA resources pinned when the provider cannot stop safely.
  Each configuration-interface reference must retain its child context as
  well as the parent bus. Identity reads must not race a bridge reset or touch
  a removed MMIO aperture; the radio consumers need only a cached PCI header.
- A build is not a boot. Offline register traces and actual WDK compile/link
  evidence are required before any Aura -> Mu -> Windows hardware attempt.

Linux reference: `centauri_port.c`, `centauri_pci.c` and `centauri_ipc.c` at
`78828af3d92757f15a2fae3eeac3ed1e31d17970`. The port register sequence is a
behavioral reference; Windows resource and PnP ownership are implemented here.

## Sleep and hibernation (failure model written before the change)

Windows sends the radios D3, then this bus D3, then (on resume or an aborted
hibernation) this bus D0, then the radios D0. After S4 iBoot has cold-booted
the N1: Aura's handoff brought the link up again, the ROM is at stage 0, the
DART is reset. Memory, including every DMA page the core handed out, comes
back exactly as it was written to the image.

- S1. The bus D3 frees the core (provider stop: leases abandoned, DART
  disabled, every slot page released) while the radios still hold their
  context and window pages. Their D0 then writes rings into freed pool.
  The bus D3 must not release any page a radio still holds.
- S2. The N1 firmware accepts one IPC start per function per load
  (`Acquire` comment, `CEN_RECOVERY_REUSE`). A radio that starts its rings
  again on the same load never completes, warm or cold. The only way back
  is the owner reloading the firmware: a bus restart that re-enumerates both
  radios.
- S3. A radio D0 that touches the endpoint while PERST is asserted or the
  link is down (BAR or configuration access) can fault the CPU. Radio D0
  after D3 must not touch the endpoint at all.
- S4. The function-0 (Control) firmware keeps DMA running into its buffers
  while the image is written, so the image holds pages that changed under
  it. The bus D3 must clamp the whole N1 (PERST plus root port) the way
  release does, after the radios have quieted their functions.
- S5. The restart is spent against the crash-recovery budget (three per
  hour); a user who hibernates three times in an hour keeps Wi-Fi off. The
  resume restart must not count against that budget, and it is still at
  most one per start.
- S6. `WdfDeviceSetFailed` from inside this device's own `D0Entry` runs
  against a PnP state machine that is still completing the power-up. The
  restart is queued from a work item after `D0Entry` returns.
- S7. A raw `N1_RELINK_CALL` HVC (no capability probe, not on the boot CPU)
  sent from D0. Aura serves N1 calls on the boot CPU only, and old images
  answer INVALID. The relink belongs to prepare (`Relink`, probed and
  pinned), which the restart runs.
- S8. Resume after the first start failed (phase never reached READY): there
  is nothing to reload; D0 keeps reporting not-ready as before, without a
  restart loop.
- S9. The clamp in D3 fails (PERST readback): the bus records it and still
  requests the restart on D0; release then retries the drain and keeps the
  pages pinned if it fails again (the existing rule above).

## Implementation and evidence

`AppleCentauriBus.sys` supplies the concrete KMDF bus and host operations.
It binds to `ACPI\AURA8130` and requires exactly six exclusive, untranslated
memory grants: ECAM `0x1cb0000000/0x200000`, DART `0x488000000/0x20000`, port
`0x488028000/0x4000`, PHY `0x48f010000/0x1000`, GPIO `0x39a000300/4`, and the
BAR window `0xb80000000/0x600000`. It publishes `AURORA\N1ALPHA` and
`AURORA\N1BETA` children after Control boot. Each child supplies the platform
lease interface and a cached read-only PCI identity header. A child reports no
PnP resources (no boot configuration, no requirements): its BAR lies inside
this device's exclusive BAR-window grant, and the PnP arbiter rejected a child
range there (N1-11/N1-12: Code 12, `0xC0000018`). The platform interface's
`BarStart`/`BarLength` name the sub-allocated BAR, which the radio maps. Both the parent
and child are referenced while a configuration interface is held.

Raw and translated lists may include opaque device-private metadata, with a
maximum of 24 total descriptors. The six memory grants must still be unique,
exclusive, read/write, and identical on both sides. Unknown descriptor types and
missing/duplicate ranges fail before firmware or MMIO access. The production
`BusPrepare` admission boundary is replayed by
`tests/e2e/centauri-bus-resources.py`; see the
[failure model and evidence](../../docs/j813-n1-resource-admission.md).

The driver searches `\SystemRoot\System32\drivers\aurora-firmware\apple\centauri\j813-ftab.bin`
(staged from `aurora-installer`'s `ESP:\vendorfw\firmware.tar` via
`tools/stage-aurora-vendorfw.ps1`) first and falls back to
`\SystemRoot\System32\drivers\AppleN1-25G76.ftab`.
The device key must provide `FirmwareSha256` as a 32-byte REG_BINARY matching
the authorized image. No firmware, hash default or identity is bundled.

The PCIe engine validates complete 64-bit BAR sizing, capability-list bounds,
bridge windows, and readback of BAR/MSI/BME programming. It does not use BME
clear alone to authorize frees. Per-radio drain requires advertised FLR;
global drain asserts PERST and records the link and port indicators in
`cen_pcie.advisory`. These are implemented protocols, not hardware-proven
quiescence claims. Each start writes `AppleCentauriBusStartV1` (12 ULONGs,
magic `CBS1`: phase, status, PCIe step, last wait value, advisory mask, GPIO
pad, lanes, core phase, core error, flags, handoff pad) to the device key.

`tests/e2e/centauri-pcie.py` retains an ASan/UBSan executable, source snapshot
and JSONL writes for its scenarios. The model routes endpoint configuration
through the root secondary bus, as on J813 hardware. A failure after PERST
release verifies that a subsequent global drain reasserts reset without
reading a down endpoint. The shipped `dfeede0` core must fail the observed
J813 `0x804` case in the same model. `tests/e2e/centauri-port-trace.py`
compares the cycle's PORT/PHY/GPIO writes with the pinned Linux
`centauri_port.c`.
Negative cases include an invalid 64-bit BAR mask and ignored bridge, BAR or
MSI programming. The Control/DART model separately covers 26 scenarios.
`tests/e2e/centauri-build.py` performs real-WDK compilation, link, receipt
and deterministic-artifact checks for all three `.sys` images, the library,
the Wi-Fi control utility, and their mandatory PE validation receipts.

The bus runs on J815 (T8142, Windows 11 ARM64 26100) and brings up both radios.
Mu must publish the exclusive ownership handoff before this driver can bind.
When a radio asks for it, the bus restarts itself and reloads the chip, once
per start and at most three times per hour. A radio asks when it is started a
second time in one firmware load (a driver restart or update, or disabling and
enabling the device). On J815 restarting the Wi-Fi device reloaded the chip and
Wi-Fi was back online 11.5 s later, with Bluetooth reloaded alongside it.
Reloading after a firmware fault is not proven: on J815 a fault injected into
Wi-Fi (`AppleCentauriWifiTestFaultV1`) hung the machine during the reload, with
no bugcheck. Suspend/resume and recovery of quarantined allocations are not
implemented. Do not install this build on a generic PCI N1 root.
