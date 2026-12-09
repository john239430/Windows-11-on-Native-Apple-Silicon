# N1 Windows port — November 6, 2026

The Wi-Fi and Bluetooth kernel consumers for Mac17,3 / J813 / T8142 now
**compile and link as unsigned ARM64 drivers** against the pinned WDK/SDK
26100.6584, KMDF 1.33 and NetAdapterCx 2.5. The first real build exposed and
fixed the incomplete `NET_ADAPTER_LINK_STATE_INIT` call. The command-level
build E2E passes 12 checks, including byte-identical independent builds and
artifact/source tamper rejection. The Control/DART core and KMDF adapter build
as an ARM64 library linked into the new `AppleCentauriBus.sys`. The offline
models pass 26 Control/DART and 13 PCIe reset/drain scenarios under ASan/UBSan.
No driver has been installed or executed.
The same build now includes the ARM64 Wi-Fi console utility and verifies its
user-mode imports, entry point and artifact hash. See
[control integration](../../docs/j813-wifi-control-integration.md) for its
offline command-flow evidence and outstanding hardware prerequisites.

The protocol baseline remains N1 25G76 from native Linux bring-up. J813 is
available for the authorized Aura -> Mu -> Windows continuation. Driver and
firmware work remains isolated from the other Linux task's source checkout.

**This is not yet a loadable, complete Windows wireless solution.** The
Control/DART core, interface adapter and exclusive Windows bus backend are
implemented. The backend still needs a matching Mu ACPI resource handoff and
runtime qualification. Without that handoff, the new bus cannot bind and the
radio consumers fail preparation before publishing DMA addresses. Wi-Fi uses
an explicit configuration utility and an Ethernet-framed
NetAdapterCx adapter; it does not yet integrate with Windows WLAN Settings.

## Source included

| Component | Implementation |
| --- | --- |
| `Centauri.h`, `Centauri.c` | KMDF resource and PCI identity checks; versioned platform lease; ACIPC context creation; bounded main messages with tag, length and status checks; little-endian wire access; FIFO ownership; explicit DMA quarantine on unconfirmed shutdown. |
| `CentauriPlatformCore.c`, `CentauriPlatformWdf.c` | Control ROM/secondary/CCHI boot, shared SID-0 DART tables, per-radio allocation leases, and the KMDF interface adapter. |
| `CentauriPcieCore.c`, `../AppleCentauriBus/AppleCentauriBus.c` | Exclusive ACPI N1 bus, checked resource claims, firmware hash verification, MSI mailboxes, kernel DMA allocation, radio PDOs and interface registration. Bounded bridge cycle, global PERST/link-down drain, and per-radio FLR where advertised. Compiled and model-tested; not hardware-qualified. |
| `../AppleCentauriBluetooth/AppleCentauriBluetooth.c` | Native Beta ring configuration; command/event, classic ACL and LE ACL transport; BTHX version/capability/read/write handling; cancellable read queues on the HCI child PDO; polling; startup and connection translations. |
| `../AppleCentauriWifi/CentauriWifiRadio.c` | Alpha command, response, event, management and packet rings; scanning; WPA2/CCMP single-link association; station/link addresses; RX buffer recycling; bounded TX and coalesced completion handling. |
| `../AppleCentauriWifi/AppleCentauriWifi.c` | NetAdapterCx packet queues, fragment copying, queue notification/cancellation, link indications and administrator-only configuration controls. |
| `../AppleCentauriWifi/CentauriWifiControl.c` | User-mode status, scan and disconnect utility. It takes no network credentials; connecting belongs to Windows. This file is not linked into the kernel driver. |
| Driver `.vcxproj` / `.inx` files | Separate ARM64 KMDF projects and PCI identities 106b:1902 / 106b:1903. No default firmware, identities, credentials or installation automation. |

## Hardware lessons represented in source

The shared transport uses a 0x300 context with four independent index arrays.
Alpha has 192 TR / 234 CR entries, a 16-MiB window and a reserved 5-MiB scratch
region at +8 MiB. Beta has 22 TR / one CR entry and a main completion footer
of four words. Beta doorbells carry the producer value and select a ring by
register offset; Alpha's ring doorbells carry 1. These are different contracts.

Wi-Fi includes the ten-byte clientdata extension on every data-ring open,
CR76/vector192 for transmit completions and CR15/vector207 for receives. TX
uses the normal TR25 queue, carries native preparation **4 in bits 17:15**,
and treats the completion cookie as the last entry in a coalesced batch. The
low byte of the inline completion word supplies TX status. RX strips the
measured padding and refuses undecoded extended prefixes. It does not claim
checksum offload or send CPU addresses to the device.

The station identity is sent to configure-interface and to all three address
positions in start-interface TLV385. The WPA2 connect request is keyless
(N1-NATIVE-DRIVER-SPEC.md 3.2): key length 0, no key bytes and no TLV 313,
with a legal single-PSK/single-CCMP RSN element carrying the observed AP
capability bits, PMF indication, the measured 12-byte non-MLO defaults, and
the five nonzero supplicant timer values (260/6000/2000/15000/300). A status-0
association event (or a status-0 ConnectComplete) is the association; the
port is then reported unauthorized and only EAPOL (ethertype 0x888e) passes,
EAPOL transmit using TR24, while Windows' supplicant runs the handshake. Keys
from Windows (`WDI_SET_ADD_CIPHER_KEYS`, 16-byte CCMP) are installed with
`AciSetMasterKey`; the first one that lands opens TR25, sends
`AciHostAuthorization` and opens the port. Those two commands are not yet
proven on hardware (`../AppleCentauriWifi/KEY-INSTALL.md`). Command bit 30 is
excluded from response identity matching.

Bluetooth configures all 15 native ring resources. BTHX carries only HCI
commands/events and ACL. LE ACL is routed by connection handle onto rings
4/10, while classic ACL uses 2/8. Known trailing Airship ACL attributes are
excluded from the HCI payload. Other receive rings are drained without
advertising an unsupported Windows consumer.

The first Reset issued by BthMini triggers the native startup sequence:
WriteBdAddr `fc06`, InitDone `ff0b` (16 bytes of ff), SetRandomSeed `fe44`
(24 CNG random bytes), actual HCI Reset, proprietary features `ffa3`, and
HostAwake `fda0` (`00 00`). Internal command responses stay inside the driver;
the actual Reset completion is returned to BthMini after startup. The native
Create Connection `ff7b` translation requires feature bit 9. Only the matching
pending Command Status is translated back to `0405`; status and credit bytes
are preserved. Connection types f0/f1 are normalized to ACL.

## Platform core and remaining Windows integration

`GUID_CENTAURI_PLATFORM_INTERFACE` is a new kernel-only query interface. It
must be supplied below each radio function (for example by the N1 PCI bus
integration or a lower filter coordinated with the Control driver). A sibling
Control FDO alone does not automatically answer a radio's query-interface IRP.
`CenPlatformProviderDescribe` supplies this interface's callbacks and
`AppleCentauriBus` registers it on each radio child PDO. This backend is
**not installed or runtime-qualified**. See [bus ownership](BUS.md) and
[Control/DART design and integration](PLATFORM.md) for the exact callback,
resource-lifetime and failure contracts. The core is single-epoch: reset
recovery, power transitions and ongoing Control events remain unimplemented.

The complete provider must satisfy this contract:

1. Match J813, chip 0x8142 and the 25G76 firmware profile. Identify the actual
   PCI requester IDs and DART mapping from platform enumeration. The pinned
   working Linux DTS maps all three RIDs (0x100–0x102) to shared SID 0.
2. Own Control's ROM/preboot/boot transition, signed FTAB delivery, secondary
   images, `mswc`/`mswb`/`msww` memory-swap handoffs and CCHI initialization.
   Keep Control and its allocations alive while either radio holds a lease.
3. `Acquire` returns exclusive ownership of a radio in exec=2, IPC=0, with no
   earlier DMA context still active. It must reject an incompatible or already
   owned function; it cannot adopt Linux's live DMA context.
4. `Allocate` returns 16-KiB-aligned coherent/noncached CPU storage and a 16-KiB-aligned
   **device-visible DART address**, plus an opaque allocation token. CPU
   physical addresses are not substitutes. The provider owns all allocations
   independently of the consumer device object's lifetime.
5. `Quiesce` must prove that this function cannot issue or complete DMA. If it
   cannot, retain the lease, provider reference and every allocation until a
   platform reset makes reclamation safe. Do not reset the other radio merely
   to satisfy one client's release.
6. Only after confirmed quiescence may `Free` unmap/free and `Release` drop
   shared Control ownership. All callbacks here run at PASSIVE_LEVEL.

The existing `AppleBcmCommon/AppleDartClientAbi.h` has a T6020-specific
two-function RID/SID contract. Reusing those constants for N1's three PCI
functions would silently select the wrong mapping. This port deliberately
does not reuse that ABI. The new bus supplies resource ownership, authenticated
firmware provisioning, MSI and the bridge transition. The next required work is
the matching Mu handoff and physical validation of the drain operations and
Windows PnP lifecycle. Passing the offline model does not qualify the WDF
adapter or hardware backend at runtime.

## Configuration surface and current limits

The device hardware registry keys must contain separately provisioned
`WifiAddress` (six bytes, unicast), `WifiCountry` (two uppercase ASCII country
bytes), and `BluetoothAddress` (six bytes in display/network byte order).
They are REG_BINARY values on the corresponding devices. No shared address
or assumed country is installed. A stable Bluetooth identity is required for
bond reuse; the Linux session's temporary address and private link keys are
not imported. Selecting an actual country does not bypass firmware limits.

The Wi-Fi utility opens the single present private control interface
`{a81a0d71-dbe7-44c1-a91a-f31abaf7c05b}` on the unnamed NetAdapterCx FDO
(NDIS owns miniport naming; the INF device ACL limits access to
administrators). It offers `status`, `scan` and `disconnect` (control ABI 2).
The connect and key-staging controls of ABI 1 were removed; their codes now
complete as invalid device requests. Connecting is done from Windows, whose
supplicant owns the credentials. The utility does not install the driver,
change boot settings or handle secrets.

It supports 2.4/5-GHz WPA2-PSK/CCMP and WPA2-Enterprise (RSNA 802.1X/CCMP,
Windows-run EAP; firmware AKM code unmeasured, see the Wi-Fi README). WPA3,
roaming, 6 GHz/MLO, power save, wake and suspend/resume remain outside this
implementation. The NetAdapterCx capability ceiling is 5.76 Gbit/s; the link
speed is the firmware's measured station rate (commands 20 and 0xb0001) once
read, the previous static estimate before. Packet-copy acceptance and actual
firmware TX completions are separate counters.

Bluetooth supports only the first controller Reset and one D0 session. SCO,
ISO, audio streaming, wake, idle and resume are not advertised. BthMini's
acceptance of those capability declarations remains untested. Auxiliary
audio ring allocation is not audio support. Paired-device/profile behavior
under the Windows Bluetooth stack has not been established.

## Build and later qualification

The projects target WDK/SDK 10.0.26100.0, KMDF 1.33 and ARM64. Wi-Fi uses
NetAdapterCx 2.5; Bluetooth links kernel CNG. The host recipe uses the staged
26100.6584 packages and clang-cl/lld-link. It builds the bus and both kernel consumers,
stamps their INFs, checks PE headers and imports, and records SHA-256 hashes
for source, consumed headers, libraries, tools and artifacts. These are unsigned
build outputs; INF validation with Microsoft's InfVerif and catalog signing
remain pending.

```sh
export AURORA_ASAHI_WORKSPACE=/absolute/path/to/asahi-workspace
tools/driver build centauri-wireless --out build/centauri-candidate
tools/driver verify centauri-wireless --out build/centauri-candidate
tools/driver test centauri-wireless --out build/centauri-e2e
```

Output directories must be new. `build-receipt.json` records the build;
`e2e-result.json` records the command-level E2E. The E2E retains a source
snapshot and both builds so its results can be independently inspected.
Neither command opens a device, invokes ABG, boots a VM or signs an image.

Native MSBuild remains unverified. Build `CentauriWifiControl.c` separately
as a Windows console application.

Before any device run, complete the Mu ownership handoff and review the
DMA/reset ownership boundary. Then perform INF validation,
KMDF/NetAdapterCx lifecycle and cancellation checks, and scoped hardware
qualification. The first hardware gates should
include startup failure cleanup, RX/TX wraps and batch completions, DHCP,
Bluetooth startup/ACL/LE routing, and Wi-Fi/Bluetooth coexistence. Boot and
deployment procedures must be selected from the then-current target state.

## Provenance

New Windows implementation files carry MIT SPDX headers. The Linux code was
consulted to identify wire fields and observed behavior; its implementation
was not copied into these drivers. This was not a formal clean-room process.
Independent Windows code uses KMDF, NetAdapterCx and BTHX ownership models.
No Apple firmware, decompiled binary, capture, key, password, Windows library
or Microsoft sample source is redistributed by this change.

Reference snapshot:

| Repository / file | Revision or SHA-256 |
| --- | --- |
| `https://github.com/aurora-silicon/AuroraSilicon.git` | `2abcfda2c53baa825236c3733208f28e623775df`, j813, pre-existing dirty research documents retained |
| `https://github.com/aurora-silicon/linux.git` | `5166f70674ecfde15685090f0672c5eea23b7ace`, j813, with local Bluetooth changes |
| Linux `drivers/bluetooth/btcentauri.c` (GPL-2.0-only) | `a4ef409d9418a6451f98c600d17e4c8b7e807b8f2804789123d75e9fb7ed98fe` |
| Linux `drivers/net/wireless/apple/centauri/centauri_wifi.c` (GPL-2.0-only) | `83dcbd3ff09d39d1a8eff61c33dc7a8de09a3d7407d2ee77e2638e7a3171e259` |
| Linux `drivers/net/wireless/apple/centauri/centauri_ipc.c` (GPL-2.0-only) | `a74d36556bf7e891927344e15bbc8cec7d4156453acc554540d07b84358c8842` |

Behavioral evidence comes from hardware traces and the Linux Centauri wireless
and Bluetooth driver references (`aurora-silicon/linux.git` above). The Broadcom
MIT sources at the AuroraSilicon revision above supplied Windows API usage
patterns, not their transport, boot or DART implementation. Those existing files
and notices remain unchanged.

Microsoft API references used for the Windows boundary:

- [BTHX HCI read/write context](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/bthxddi/ns-bthxddi-_bthx_hci_read_write_context)
- [Bluetooth transport headers](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/bthxddi/)
- [NetAdapterCx queue lifecycle](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/transmit-and-receive-queues)
- [Receiving packets and returning ownership](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/receiving-network-data-with-net-rings)
- [Queue cancellation](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/canceling-network-data-with-net-rings)
- [WifiCx adapter creation, for the later WLAN integration](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wificx/nc-wificx-evt_wifi_device_create_adapter)

Source/header checks above are a human-readable engineering provenance record,
not a license-compatibility certification or binary-distribution approval.
