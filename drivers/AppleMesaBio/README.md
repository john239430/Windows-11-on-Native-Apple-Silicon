# Apple Touch ID biometric driver

Windows Biometric Framework driver and adapter set for Apple Touch ID. The
kernel package has a hardware-independent stub backend for WBDI bring-up and a
SEP-backed backend that compiles the vendored `touchid/` protocol core.

## Status

- WBDI structures, capture-result codec, template index, enrollment state,
  presence/wake behavior, deletion policy, and stub backend are host-tested.
- Both ARM64 kernel backends compile and link at `/W4 /WX`.
- Universal Apple Silicon M1–M6 Touch ID support via EL2 handoff flags
  (`MESA_J804_FLAG_SENSOR_R3`, `MESA_J804_FLAG_SPI_MODE2`,
  `MESA_J804_FLAG_COLD_BOOT`, `MESA_J804_FLAG_SEPOS13`) and per-board
  calibration (`mesacal-<board>.bin` / `msrk-<board>.bin` from `board_tag`):
  supports both Mesa R3 (`0x3352`, SPI Mode 1 or Mode 2, Variant5 and Sepos13 /
  M1 cold-boot SEP) and Mesa V3 (`0x3356`, SPI Mode 2, nonce session + MSRK).
- J813 (Apple M5 MacBook Air, V3) and J514s (Apple M3 Pro, R3): enrolment,
  unlock after a restart, and removing and re-adding a finger work under
  Windows. A second finger, a second Windows account, and M1/J804 hardware
  qualification are ongoing.
- `AppleMesaBioAdapter.dll` (ARM64 WinBio Sensor/Engine/Storage plug-ins with
  `/INTEGRITYCHECK`) is cross-compiled on macOS via `llvm-mingw` and its ABI is
  verified against the Windows SDK headers.

## Security model

Template and identity operations are enclave-first, index-second. A failed
enclave operation never produces a successful match or removes only the local
record. Presence indicates a touch, never an authentication result. Wake is
advertised only when the active backend supports presence callbacks.

### Host state and its protection

Templates stay in the Secure Enclave. To restore them after a restart, the
J804-family backend keeps this under `%SystemRoot%\ServiceState\AppleMesaBio`:
the identity keybag (`keybag.bin`), the master, owner and user catacombs, the
lockout state, the WinBio index, and saved copies of xART records before a
guarded rewrite. The folder has a protected DACL with a single SYSTEM
full-control ACE. Every write goes to a write-through temp file that is then
renamed over the target.

The 32-byte identity-keybag secret is stored in `keybag.bin` **in plaintext**.
While Windows runs, only the SYSTEM ACL protects it. Offline, nothing protects
it unless the system volume is encrypted (BitLocker). Sealing it to the machine
(DPAPI-NG or the TPM) is open work.

### xART writes

Enrolment and catacomb persistence write to the xART store shared with
macOS, so guarded writes are on by default. When `Parameters\XartGuardLevel` is
unset (or `0xFFFFFFFF`), warm-attach M2–M6 boards default to guard level `1`
(the minimum on Variant5; `2` also blocks root writes), keeping every record
another OS created read-only, while M1 cold-boot SEP boards (`T8103`/`T6000`/
`T6001`) default to `0` (matching Aurora Linux `profile.rs`). The one exception
at level `1`, matching Linux `xart_guard`, covers existing keybag policy
records: one rewrite per boot while a keybag is created or designated, and up
to three during keybag set-up. Each one is backed up before it is written.
`Parameters\XartWrites` is the master switch (absent or non-zero enables
guarded writes; `0` makes the store strictly read-only, and the INF writes `1`
without clobbering), and setting `Parameters\XartReadOnly` to `1` also forces
strictly read-only mode (enrolment then fails).

The adapters' bring-up trace is compiled in only with `-DMESA_ADAPTER_TRACE`.

The simulated-finger control surface is privileged and is refused by the SEP
backend. It exists only to exercise WBDI match, retry, lockout, enrollment, and
wake flows before hardware is available.

## Hardware gates

- `dart-sep` must provide a verified mapping policy for every SEP/SBIO buffer.
  Identity mapping is opt-in only when the boot chain is known to leave the
  stream in bypass.
- Enroll and match require the SEP-driven SIO/SPI sensor path; they are not
  ordinary SBIO mailbox operations.
- Match-result payload offsets require a traced enrollment/match and are not
  guessed.
- The SEP mailbox interrupt and Mesa GPIO power path still need verified
  platform routing/ownership.
- Enhanced Sign-in Security requires a Microsoft-signed VTL1 secure-device
  package and is outside the current driver.

## Layout

- `AppleMesaBio.c`, `.h`, `.inx`: WBDI/KMDF package and request dispatch.
- `AppleMesaBioCore.c`, `.h`: portable capture, identity, index, and enrollment
  state.
- `AppleMesaBioStub.c`: hardware-independent backend.
- `AppleMesaBioSep.c`, `AppleMesaBioPlat.c`: SEP/SBIO and platform glue.
- `AppleMesaBioWbdi.h`: pinned WBDI ABI.
- `adapters/`: sensor, engine, and storage adapter sources.
- `tests/`: portable behavior and SDK ABI checks.

## Build and test

```sh
drivers/AppleMesaBio/tests/run-host-tests.sh
drivers/AppleMesaBio/build-macos.sh
```

Root-enumerated stub testing must never be confused with hardware or biometric
security qualification.
