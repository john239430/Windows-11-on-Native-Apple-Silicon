# Native connect (Windows-run handshake): ways it can fail

Written before the code, 2026-11-17. Design authority: Centauri native ACI
driver contract. Each entry names the failure and
what the end-to-end run must show. "Record" means a fixed-size registry
diagnostic record that holds counts, lengths, indices, cipher identifiers and
status codes only: never frame contents, never key bytes.

States used below: Idle, Associating, Unauthorized (associated, only EAPOL
passes), Authorized (keys installed and port opened), Disconnecting.

## A. Building the connect request

- A1. Key material in a keyless request: any nonzero byte at 0x4a..0x6b, or TLV
  313 present. Show: byte-exact request compared against the keyed layout with
  only those fields changed.
- A2. Any other byte of the measured layout drifts (offsets, TLV order,
  lengths, command 0x20000). Show: same byte-exact comparison.
- A3. Bad input reaches the firmware: empty or over-long SSID, BSS not in the
  scan or known tables, band above 1, network not WPA2-CCMP. Show: refused
  before any command is written.
- A4. Request sent in the wrong state: scan active, session in use, device not
  ready, radio off. Show: refused, no command written.
- A5. TLV area overflows the 1024-byte payload. Show: refused.

## B. Judging the result

- B1. Association event status 0 arrives and connect-complete never does.
  Must be success with no fault and no recovery request.
- B2. Association event with nonzero status. On its own it neither succeeds
  nor faults (the firmware may report an interim status before the final
  one); the outcome is decided by a later status-0 association event, a
  connect-complete, a disconnect event or the deadline. Every status seen is
  recorded.
- B3. Connect-complete with nonzero status, before or after the association
  event. Failure; if Windows was already told "associated", a disassociation
  indication follows and the port is closed.
- B4. Connect-complete status 0 after association. Must not open the port.
- B5. Neither event before the deadline. The driver sends a disconnect to
  cancel; the session is reusable if that is acknowledged and faults only if
  it is not. A reachable-but-silent network must not burn the three-per-hour
  bus restarts while Windows retries once a minute.
- B6. Disconnect event (0x80000003 / 0x80000004) while Associating or
  Unauthorized. Clean failure or disassociation; port closed; queues cleared.
- B7. Windows aborts mid-connect (abort task, disconnect task, dot11 reset).
  Ends cancelled, firmware disconnected, next connect works.
- B8. Nonzero reply status to the connect command. Failure, no fault.
- B9. A stale association event from an earlier attempt counted as this
  attempt's success. Show: event counter is snapshotted before the command.
- B10. A second connect task while Unauthorized (Windows retried within
  seconds on boot 33). First association is torn down first; no double use
  of the session.

## C. What Windows is told

- C1. Port reported as already authorized. Windows then never starts its
  handshake. Show: the association indication carries PortAuthorized = 0.
- C2. Association request frame absent, or its RSN element differs from the
  TLV 48 body sent to the firmware. Show: byte comparison of the two.
- C3. Indications out of order. Association result must come before connect
  complete; nothing after a failed result claims a link.
- C4. Success reported while the gate is still closed to EAPOL. Windows would
  wait for message 1 forever. Show: gate is in Unauthorized before the
  association indication is sent.
- C5. Windows' handshake times out and it sends a disconnect task. Clean
  teardown, no fault, no recovery.

## D. The port gate on the data path

- D1. A non-EAPOL frame passes up or down while Unauthorized.
- D2. An EAPOL frame is dropped while Unauthorized (the old 2 s settle window
  on receive; the old "not connected" refusal on transmit).
- D3. Message 1 arrives in the same poll as the association event and is
  lost. Control events are drained before data in a pass, so the gate must
  already be Unauthorized when that pass reaches the data ring.
- D4. Frame shorter than 14 bytes: ethertype read out of bounds.
- D5. VLAN-tagged or LLC/SNAP EAPOL (ethertype not at offset 12). Treated as
  not EAPOL, dropped and counted.
- D6. Gate left open after disconnect, deauthentication, recovery, radio off
  or device stop, so the next association starts Authorized.
- D7. Windows submits message 2 before the transmit ring is open. The frame
  waits; it is not dropped and goes out when the ring opens.
- D8. An EAPOL transmit fails at the ring and nobody notices. Counted
  separately from data transmit failures, with the completion status.
- D9. Received frames carrying footer bit 24 (extended prefix) are lost.
  They are now delivered from the 16-bit offset at +2 as Linux
  data_rx_frame does (WifiRxExtendedPrefix, default 1); one whose offset
  falls outside the buffer, or every one with the value 0, is dropped and
  counted, split EAPOL / other, so a silent loss is visible.
- D10. Frames queued before this association leak into it. Both queues are
  cleared when a connect starts and when the gate closes.
- D11. Frames delivered to a cancelled or stopped NetAdapter queue.

## E. Key messages from Windows

- E1. Key bytes reach a record, a debug print, the command history, or
  survive in stack or pool after the handler returns. Show: a known key
  pattern fed through the harness appears nowhere in any output or record,
  and local copies are zeroed.
- E2. Malformed message accepted: length overflow, zero keys, unknown cipher,
  CCMP key not 16 bytes, group key index above 3, pairwise key without a peer
  address, peer address not the associated BSSID.
- E3. Key message accepted while not associated, or for another port.
- E4. Success reported, or the port opened, without a key having reached the
  firmware (AciSetMasterKey 0x30000 refused or never answered), or with
  AciHostAuthorization 0x10 refused. Show: each fails the add and leaves the
  port EapolOnly with slot 40 unchanged and no data frame on TR25; a later
  add that lands opens it. Also: the port opened by a group key alone, or by
  a pairwise key installed for an earlier association. Show: a group key
  first installs but leaves the port EapolOnly with no 0x10 and no TR25 open;
  only this association's pairwise key opens it.
- E5. A cipher we do not handle (TKIP, WEP, GCMP, BIP) accepted silently.
- E6. Re-key: a second add for a live index must replace the first.
- E7. Delete-keys and default-key-id messages fault or are refused in a way
  that makes Windows drop a healthy link.
- E8. The crash-capture suppression flag is not set before the first key byte
  goes to the firmware.
- E9. A firmware command id outside the confirmed set plus the three
  Addendum A ids (AciSetMasterKey 0x30000, AciHostAuthorization 0x10,
  AciGetPrivacyConfig 0x31 / 0x70031), or any firmware command written for a
  rejected key message. Show: every id the radio source writes, every command
  in the key runs, and no command at all for each rejected message.
- E10. The start-time AciGetPrivacyConfig probe (0x31, then 0x70031) misleads
  or hurts: a refused or unanswered probe fails the start, faults the session
  or requests recovery; PortV1 slots 37-38 do not say which opcode answered
  (0 = neither) and with what status; an association wipes them. The probe's
  no-fault timeout must not spread: any other command that is never answered
  still faults the session.

## F. Removing the passphrase interfaces

- F1. Any IOCTL, structure or slot that still accepts a passphrase or PMK.
- F2. An old caller of a removed IOCTL crashes the driver instead of getting
  a clean "invalid request".
- F3. Status and scan IOCTLs stop working for diagnostics.

## G. Teardown and recovery

- G1. Device stop or D0 exit while Unauthorized: touching a deleted adapter
  (the boot 44 class), queues not cleared, firmware left associated.
- G2. Fault while Unauthorized: recovery requested once, state fully reset,
  Windows told it is disassociated.
- G3. Recovery loop: repeated connect failures each consuming a bus restart.
- G4. Shutdown while associated (known hypervisor fault when the radio is
  connected at shutdown). Hardware procedure: disconnect first.

## H. Capabilities advertised to Windows

- H1. New key-table and exemption-list sizes make the adapter fail to start.
  Hardware: start and scan are checked before any connect is attempted.
- H2. Advertising something not built (management frame protection, fast
  transition, SAE) so Windows picks a path the driver cannot finish.
  RSNA (802.1X)/CCMP is advertised with WifiEnterprise (default 1): it uses
  the same keyless join and Windows-run handshake as RSNA-PSK. Known
  gap: open/none is advertised but open joins are not built (refused with
  STATUS_NOT_SUPPORTED), so Windows lists open networks and fails to join
  them; the run shows only that the refusal is clean.

## I. Receipts

- I1. A record of variable size or with free-form content. Records are fixed
  DWORD arrays with a documented meaning per slot.
- I2. A counter with two meanings. Each counter is incremented in one place.
- I3. Record written while holding the bus lock.

## J. Throughput

- J1. The firmware's own roam/background scans take the radio off channel
  for seconds while connected (Linux measured 72% ping loss). Command
  0x20016 is sent at every port open (WifiRoamScanOff, default 1).
- J2. Windows is told a fixed guess for the link speed. The firmware's link
  status (20) and station counters (0xb0001) are queried every
  WifiLinkStatsMs and the measured rates go to NetAdapterCx and WiFiCx.
- J3. A Windows scan while data moves leaves the channel for ~2 s and stalls
  TCP. Manual/background scans within WifiBusyScanDeferMs of traffic are
  answered from the cache; an idle link scans normally.
- J4. One malformed RX completion stops CR207 for good. It is skipped and a
  known buffer reposted, as Linux does (WifiRxBadSkip, default 1).
