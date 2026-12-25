# AppleCentauriWifi

N1 (J813, J815) Windows kernel driver: Alpha ACIPC, a WiFiCx extensible station over
the firmware's Ethernet-framed packet DMA, and NetAdapterCx packet queues.

Read [the source-port status and platform prerequisites](../AppleCentauriCommon/WINDOWS.md)
before building or attempting installation. The same build produces an ARM64
`CentauriWifiControl.exe` for administrator `status`, `scan` and `disconnect`.

Connecting belongs to Windows. The connect request sent to the firmware is
keyless (N1-NATIVE-DRIVER-SPEC.md section 3.2), so the firmware runs no
handshake; the association is reported to Windows as unauthorized and
Windows' own supplicant runs the WPA2 4-way handshake through an EAPOL-only
port gate (ethertype 0x888e, EAPOL transmitted on TR24). No control, structure
or field accepts network credentials. `WDI_SET_ADD_CIPHER_KEYS` is validated
and then installed: a 16-byte CCMP key becomes `AciSetMasterKey` (0x30000) to
the firmware, the pairwise key landing opens the port and sends
`AciHostAuthorization` (0x10) (a group key alone never opens it), and re-keys
use the same command. Key bytes live
only in two stack buffers and the command's DMA slot, each scrubbed with
`RtlSecureZeroMemory` when the command returns. Progress is
recorded in the device key as `AppleCentauriWifiConnectV2` and
`AppleCentauriWifiPortV1` (slot meanings in `AppleCentauriWifi.c`; slots 37-40
report the privacy probe, host authorization and key-install count). See
[KEY-INSTALL.md](KEY-INSTALL.md) for the exact bytes.

On J815 (T8142, Windows 11 ARM64 26100) WPA2-PSK networks join and carry
internet traffic at a link rate of 290-390 Mbit/s. Implemented but not tried on
hardware: open networks (a separate join case without keys), hidden networks
(directed probes with the SSID in the scan request), stopping a running scan
and WPA2-Enterprise.

The scan backend has nonblocking begin/step/cancel operations and retains
bounded raw beacon/probe frames for the real WDK scan TLV encoder. The
`scan` control remains synchronous and rejects scans while connected. See
[the scan contract and replay](../../docs/j813-wifi-async-scan.md).

## Throughput, security modes and tunables (0.2.2.0)

Behaviour taken from the Linux reference (`centauri_wifi.c`) and now on by
default: after every join the driver sends `0x20016` (firmware roam and
background scans off; without it the radio leaves the channel for seconds,
Linux measured 72% ping loss); RX completions with footer bit 24 are delivered
from the prefix offset at +2 instead of dropped; a malformed RX completion is
skipped and its buffer reposted instead of stalling CR207. New: a Windows
manual/background scan while the link carries at least 50 frames/s is answered
from the last scan (indicated as cached) instead of taking the radio off
channel; the firmware's link status (20) and station rates (`0xb0001`) are
read every 2 s and reported as the NetAdapterCx link speed and in a WDI
link-state indication; WPA2-Enterprise (RSNA 802.1X / CCMP) is advertised and
joined with the same keyless join (Windows runs EAP and the 4-way handshake);
HE/EHT and 160 MHz are advertised to WiFiCx, falling back to the HT/VHT tables
if WiFiCx refuses them.

Every change has a REG_DWORD under the device's `Device Parameters` key (the
key holding `WifiAddress`), read at device start; the values in effect are
written back as `AppleCentauriWifiTuneV1` = {CWU1, the 13 values below in
order, mask of values taken from the registry}.

| Value | Default | Meaning |
|---|---|---|
| `WifiRoamScanOff` | 1 | send `0x20016` after each join |
| `WifiBusyScanDeferMs` | 2000 | answer scans from the cache this long after a busy 500 ms window; 0 = always scan |
| `WifiRxExtendedPrefix` | 1 | deliver footer-bit-24 RX frames (0 = drop, the 0.2.1.1 behaviour) |
| `WifiRxBadSkip` | 1 | skip a malformed RX completion (0 = stop draining, the 0.2.1.1 behaviour) |
| `WifiDataPollUs` | 250 | data timer period while traffic is active (50-2000) |
| `WifiDataIdleUs` | 1000 | data timer period when idle (100-20000) |
| `WifiDataHoldMs` | 20 | how long the active period outlasts the last activity (1-1000) |
| `WifiDoorbellMinUs` | 0 | >0: at most one data doorbell per interval (Alpha plist `min_interval_usec` = 1000) |
| `WifiTxInflightMax` | 0 | >0: cap on TR25 frames posted and not completed (Linux uses 64) |
| `WifiLinkStatsMs` | 2000 | link status/rate query period; 0 = the static 866.7/144.4 Mbit/s estimate |
| `WifiEnterprise` | 1 | advertise and join RSNA (802.1X)/CCMP |
| `WifiEnterpriseFwAkm` | 3 | firmware AKM byte (connect +0x47) for 802.1X; not in any reference (PSK is 4, PSK-SHA256 6, SAE 8), try 4 or 5 if association is refused |
| `WifiPhyExtended` | 1 | advertise HE/EHT and 160 MHz to WiFiCx |

`AppleCentauriWifiPerfV1` (24 DWORDs, every 10 s while connected): CWP2; RX
delivered, dropped, bad, bad skipped, footer-24 delivered, footer-24 dropped;
TX submitted, completed, failed, in-flight-cap stops; doorbells rung,
deferred; `0x20016` status (~0 = not sent); link status and rate query
statuses, queries, failures (bit 31 = queries turned off); TX kbit/s, RX
kbit/s, width MHz | primary channel << 16 | band << 24, RSSI; scans answered
from the cache; WDI auth algorithm (7 = RSNA-PSK, 6 = RSNA).

Not available through this driver: WPA3-SAE (WiFiCx supports only host SAE,
where the driver relays Commit/Confirm authentication frames; the firmware
protocol for host-built authentication frames is not known, and the Linux and
macOS paths hand the password to the firmware, which Windows never gives a
driver), and therefore 6 GHz; PMF-required networks (IGTK install opcode not
known); GCMP/Suite-B; MLO; fast roaming (Windows
roams by disconnect and connect); networks that offer only PSK-SHA256; networks
with a TKIP group key. An IGTK that Windows hands over is accepted and ignored;
networks that require PMF are refused.

## Restarting the driver

The radio firmware starts once per firmware load. When this driver is
restarted or updated, or the device is disabled and enabled, it finds the
firmware already started and asks `AppleCentauriBus` to reload the chip. Both
radios drop for a few seconds; on J815 Wi-Fi was back online 11.5 s after a
restart. The bus reloads the chip once per start and at most three times per
hour. Reloading after a firmware fault is not proven: on J815 an injected fault
hung the machine (see [bus ownership](../AppleCentauriCommon/BUS.md)).
