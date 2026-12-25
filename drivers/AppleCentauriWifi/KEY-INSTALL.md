# Key install, host authorization and re-key — implemented

Status: **runs on J815 (T8142, Windows 11 ARM64 26100).** WPA2-PSK/CCMP networks
join, DHCP completes and internet traffic works, at a link rate of 290-390 Mbit/s.
Review changed three things: the key command's DMA slot is scrubbed, the
privacy-probe result survives associations, and an unanswered probe no longer
faults the session.

Command numbers and message layouts follow the Centauri ACI protocol table
(anchor-verified: `0x20000 -> AciConnect`, proven on J813 hardware).

## What changed

| File | Change |
|---|---|
| `CentauriWifiWdi.h` | `CEN_WDI_KEY_DESC` gains `KeyPresent` and `Key[32]`. The old comment claimed nothing here could hold key material; it now says what actually happens. |
| `CentauriWifiWdi.cpp` | `KeyBlobFor()` mirrors `KeyDataLength()` so length and copy can never disagree. A 16-byte CCMP key is copied into the descriptor; every other cipher is left `KeyPresent = FALSE`. |
| `CentauriWifiRadio.c` | `WifiKeyInstall` sends `AciSetMasterKey` **0x30000**. `WifiHostAuthorize` sends `AciHostAuthorization` **0x10**. `WifiPrivacyProbe` sends read-only `AciGetPrivacyConfig` **0x31**, falling back to **0x70031**. `WifiPortOpen` now authorizes the host before opening. |
| `CentauriWifiCx.cpp` | `CxAddCipherKeys` installs each key, opens the port on the first success, scrubs the descriptor array, and no longer forces `STATUS_NOT_SUPPORTED`. |
| `CentauriWifi.h` | New prototypes, `HostAuthorized` latch, four new `WIFI_PORT_DIAG` fields, `WIFI_PORT_RECORD` 37 -> 41. |
| `AppleCentauriWifi.c` | Port record slots 37-40 documented and written. |

## Message bytes actually put on the wire

Frame (unchanged, and identical to `centauri_wifi.c:718-723`): length at `+0x10`,
sequence at `+0x12`, command at `+0x14`, payload at `+0x18`.

**`AciSetMasterKey` 0x30000** — payload 64 bytes, message 0x58:

```
payload+0x00  u32  ACI cipher, 4 = CCMP
payload+0x04  u16  key length, 16
payload+0x06  0
payload+0x0c  16   key bytes
```

Cipher, key length, key offset, and total message size match the observed
Centauri ACI wire format (all reserved bytes remain zero).

**`AciHostAuthorization` 0x10** — message 25 bytes: 24-byte header plus one
payload byte, sent as 0.

**`AciGetPrivacyConfig` 0x31 / 0x70031** — no payload. Read-only; sent once at
device start.

## Pairwise and group keys

`AciSetMasterKey` is sent the same way for the pairwise and the group key; the
bytes that could hold a selector stay zero. The concern was that the firmware
would keep only the key added last, which would break unicast traffic. On J815
unicast traffic works after both keys are installed, so that does not happen.

Port rule: the controlled port opens only after this association's
**pairwise** key has been installed. A group key alone, or a group key that
arrives first, never opens it. The driver cannot see whether the firmware
encrypts a frame.

Where to look when a join fails:

- **`AppleCentauriWifiPortV1` slot 37** = which privacy opcode answered
  (`0x31` or `0x70031`, 0 = neither), slot 38 = its status. Both are written
  once per device start and are not reset by an association. A probe that is
  never answered shows `STATUS_IO_TIMEOUT` (0xC00000B5) and the start continues.
- **slot 39** = `AciHostAuthorization` status, **slot 40** = count of successful
  key installs for this association, **slot 26** = the result of the last
  key-add message as a whole (validation, `AciSetMasterKey`, then the port
  open and host authorization).
- A firmware that never answers `AciSetMasterKey` or `AciHostAuthorization` is
  a session fault (1.5 s command timeout): expect `AppleCentauriWifiFaultV1`
  and a firmware reload, with slot 26 = `STATUS_IO_TIMEOUT`.

## Safety invariants preserved

- `KeyEverInstalled` is set **before** the first key byte is written, including
  when the command then fails: once a key byte is on the bus, this start never
  captures firmware memory again.
- Key bytes exist in three places inside the driver: the Cx descriptor array on
  the stack (scrubbed with `RtlSecureZeroMemory` after the loop), the radio's
  stack payload buffer (scrubbed immediately after `WifiCommand` returns), and
  the command slot in the DMA window that `WifiCommandStart` copies the message
  into (scrubbed once the firmware has fetched the command; after a timeout the
  slot is left to the device, as for every command). None is logged, recorded,
  or stored. The WDI request buffer is zeroed beyond its header before the
  request completes.
- Delete-key remains a counted no-op: the delete command number is not
  recovered, and a stale key that stops matching is harmless while a key deleted
  by guessing an opcode is not.
- No identifier contains `Passphrase`, `Pmk` or `StageKey` — verified by running
  the rig's own source checks: **F1 and E9 both pass**, with E9 now resolving
  `CEN_CMD_*` defines so a named opcode cannot slip past it.

## What was not done here

- Only WPA2-PSK/CCMP has been tried on hardware. WPA2-Enterprise has not.
- **EAPOL on TR24** assumes the TR25 descriptor and completion layout. A
  malformed TR24 completion stops CR192 draining (slot 18 keeps counting), the
  same rule Linux applies to TR25.
- **Re-key** uses the same command with the same index; the port is already Open
  so `WifiPortOpen` is skipped. No re-key was checked on hardware.
- `AciPrivacyConfig` (write) is deliberately not called: its only observed send
  site passes an all-zero 40-byte message, so the field map is unknown and a
  write would be a guess. The read probe comes first.
