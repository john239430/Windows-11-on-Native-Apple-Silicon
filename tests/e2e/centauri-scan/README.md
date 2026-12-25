# Centauri scan replay

This replay uses the real ARM64 WDK TLV library and production scan/radio code
under QEMU. It follows a Windows scan request through ACI commands and firmware
events to decoded WDK BSS and completion messages. It does not qualify the
WiFiCx command dispatcher, Windows WLAN enumeration, RF behavior, or hardware.

## Failure model for the scan-policy replay update

Before changing the existing replay, account for these failure modes:

- Silently accepting directed SSIDs, vendor IEs, a specific BSSID, forced scan
  modes, or repeated scans can report success without performing required work.
- Rejecting channel or dwell recommendations can prevent a valid wildcard scan
  even though Windows permits a channel superset and different dwell times.
- Raising the operating system's maximum scan time can keep scanning beyond the
  requested bound; reporting success after expiration hides incomplete work.
- Accepting a supported request can start a scan that never finishes, changes
  the pinned firmware recipe, or loses the request's port/transaction identity.
- ACI band values can be copied directly into the different WDI band namespace,
  leaving otherwise valid BSS entries with the wrong band.
- Updating the old refusal expectations can accidentally remove malformed-TLV,
  allocation-failure, cancellation, timeout, lease-loss, and buffer-bound checks.
- A passing result without its source, tool, WDK, and wire hashes cannot be
  reproduced or tied to the code that ran.

The supported request is a single AUTO wildcard scan. Channel and dwell hints
may use the complete wildcard recipe while retaining the caller's nonzero time
limit (capped at the engine's 30-second bound). Unsupported obligations fail
before any ACI command. Expiration initiates bounded firmware-stop cleanup and
completes with a timeout, never success; the replay does not establish a hardware
wall-clock stop guarantee. With Rev 92 and later firmware up to four names are
sent as directed probes, which is how hidden networks are found, and passive-only
requests are honored; older firmware refuses both. Custom vendor IE transmission
remains unsupported.

Contract references: [scan task](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/oid-wdi-task-scan),
[scan mode](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/wdi-tlv-scan-mode),
and [dwell time](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/wdi-tlv-scan-dwell-time).

Run from the repository root with the pinned dependency workspace:

```sh
AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  python3 tests/e2e/centauri-scan/run.py --out build/centauri-scan-replay
```

Use a new output directory for each run. `result.json` records the result, exact
commands, input/tool hashes, and emitted wire-artifact hashes. `console.log` and
the extracted `.bin` messages preserve the checks and protocol transcript.

## Failure model for first-fault diagnostics

The boot24 instruction and object evidence identifies `CenStop` reporting failed
platform quiescence, then `CenFaultAt` performing a second MMIO read through
`CenRaw`. Before changing that path, the replay must account for:

- A quiesce, removal, or other failure can make fresh diagnostic MMIO unsafe;
  attempting that read can replace the original error with a fatal exception.
- A missing scan acknowledgment must retain its timeout and source site without
  probing hardware while reporting the error.
- Unknown register values must remain marked unavailable; fabricated zeroes or
  success-looking values must not be marked as a valid snapshot.
- Registers already captured by `CenHealthy` must survive later cleanup errors.
- An unhealthy execution-register read (including all-ones/lost link) must not
  trigger an additional IPC read; an unsampled IPC register stays unavailable.
- Failed quiescence must continue to quarantine the lease and allocations rather
  than unmap or free them, and subsequent faults must preserve the first error.

The existing scan replay therefore links the production common fault/cleanup
code, with only its time and MMIO boundary modeled. Failed scan and teardown
paths emit a hashed `fault-diagnostics` wire record. This remains offline evidence
and does not establish why hardware quiescence failed.

## Failure model for WDI BSS management-frame body encoding

Boot 27 hardware qualification (`0.2.0.7`) showed `WlanScan` / `netsh wlan`
receiving all 23 BSSIDs while misreading `Capability Information` and skipping
SSID/rate/RSN IEs on APs whose source MAC bytes formed a long synthetic IE
length (for example a BSSID whose bytes `12..13` = `0x54, 0x9e`
skipped 158 bytes across the SSID IE). Microsoft's WiFiCx sample
(`wifihaltestdata.h`) confirms `WDI_TLV_BEACON_FRAME` and
`WDI_TLV_PROBE_RESPONSE_FRAME` carry the 802.11 management frame body starting
at the 8-byte `Timestamp`, without the 24-byte 802.11 MAC header. Before
changing the encoder and replay, account for these failure modes:

- Emitting the 24-byte 802.11 MAC header inside `BeaconFrame` or
  `ProbeResponseFrame` shifts Windows fixed-parameter and IE parsing by 24 bytes.
- Subtracting 24 bytes without enforcing `FrameLength >= 36` (24-byte 3-address
  MAC header + 12-byte management fixed fields) can underflow or emit a body
  shorter than `Timestamp` + `BeaconInterval` + `CapabilityInfo`.
- Slicing at a fixed 24-byte offset when Frame Control is not an unencrypted
  3-address non-`+HTC` Beacon (`0x0080`) or Probe Response (`0x0050`), or when
  `ProbeResponse` disagrees with the MAC subtype, can publish misaligned bytes
  or select the wrong WDI frame TLV.
- Retaining existing malformed-TLV, allocation, cancellation, timeout, and
  fault-quarantine coverage is mandatory when updating `CheckBss`.

## Failure model for WDI station connect, indications, and session reuse

Boot 28 (`0.2.0.8`) hardware qualification proved native enumeration and BSS IE
decoding for all six lab-AP BSSIDs, and captured the exact WDI
connect failure sequence: `WDI_TASK_DOT11_RESET` (`7`), two
`WDI_SET_PRIVACY_EXEMPTION_LIST` (`28`) property requests, and `WDI_TASK_CONNECT`
(`6`) failing with `STATUS_NOT_SUPPORTED` (`0xC00000BB`). Enabling native
`WDI_TASK_CONNECT` over the N1 firmware's offloaded WPA2-PSK/CCMP join command
(`131072`) requires accounting for these failure modes before changing the
driver or replay:

- Leaving `PortAuthorized = FALSE` in `WDI_INDICATION_ASSOCIATION_RESULT` causes
  `WlanSvc` to wait for a host 802.1X/EAPOL 4-way handshake and send
  `WDI_SET_ADD_CIPHER_KEYS` (`KeyMappingTableSize = 0`) even though firmware
  command `131072` already completed the 4-way handshake before `0x80000000`.
- Passing the retained 24-byte 802.11 MAC header inside `BeaconProbeResponse`
  in `WDI_INDICATION_ASSOCIATION_RESULT` shifts Windows post-association fixed
  parameters and RSN/HT/VHT IE parsing by 24 bytes, or underflows on frames
  shorter than 36 bytes.
- Reporting `WDI_CIPHER_ALGO_BIP` in `AssociationResultParameters` when station
  capabilities advertise `MFPCapable = 0` (`MFPEnabled = FALSE`) contradicts the
  negotiated WDI connection parameters on PMF-capable APs.
- Omitting `WDI_TLV_LINK_INFO` (`LinkInfo`) in `WDI_INDICATION_LINK_STATE_CHANGE`
  produces a message that fails WDI `0x0002000D` validation, or double-frees
  stack `WDI_LINK_INFO_CONTAINER` storage if `LinkInfo` is not detached before
  `ArrayOfElements` destruction.
- Completing `WDI_TASK_CONNECT` without `WDI_INDICATION_CONNECT_COMPLETE` (`64`)
  bearing M1's `PortId` and `TransactionId`, or delivering M4 before M3, hangs
  or faults the `WifiCx` task state machine.
- Matching only the first preferred BSSID instead of iterating
  `PreferredBSSEntryList` against scanned `Wpa2Ccmp` entries can fail mesh/multi-AP
  connections when a preferred entry aged out or is unsupported.
- Re-opening `TR25` (`WifiDataRing` id `25`) on a second connect or marking
  `Ready = FALSE` after a clean disconnect (`131073` / `ReplyStatus == 326`)
  bricks subsequent scans and reconnects within the same boot, whereas an
  ambiguous command timeout (`Bus.Faulted`) must still quarantine DMA ownership
  and refuse reuse.
- Staging credentials for `WDI_TASK_CONNECT` must remain `METHOD_BUFFERED`,
  admin/SYSTEM-restricted, write-only, validated for ASCII/length bounds, and
  scrubbed with `RtlSecureZeroMemory` on overwrite and D0 exit/release.

The first, `TR25` and credential-staging items above describe the offloaded
handshake, which 0.2.1.0 (control ABI 2) retired; the next section replaces them.

## Failure model for the keyless join and port gate (control ABI 2)

`WifiConnect` now takes a `CEN_WIFI_JOIN` (BSSID and SSID only). Command
`131072` carries no key, the firmware runs no handshake, and association opens
an EAPOL-only port gate for Windows' supplicant. `TR25` opens only with the
port (`WifiPortOpen`), never on a join. The replay links the production radio
code; before adapting it, account for these failure modes:

- A join that opens `TR25` or sends a bootstrap message before the port is
  authorized would carry data ahead of the handshake: every join in the
  lifecycle checks `ReplayTr25Messages() == 0`.
- A rejected join (`0x80000000` status 16) that leaves the gate open, `RxHold`
  set or `UsedSession` held blocks the next BSSID retry.
- A successful join that leaves the gate `Closed` drops the handshake's EAPOL
  frames; one that opens it fully passes data before keys are installed. The
  join must end with the gate exactly `EapolOnly`.
- A clean or already-disconnected (`326`) `131073` that leaves the gate open
  leaks frames of the old association into the next one.
- A connected station's data drain must still deliver EAPOL during a scan;
  the replay's connected fixture therefore models the gate a production
  association leaves (`EapolOnly`), and its receive frame is ethertype `0x888e`.
- The replay must not reintroduce any passphrase, PMK or key-staging input; the
  join is built from the production `CEN_WIFI_JOIN` type in `radio-runtime.c`.
