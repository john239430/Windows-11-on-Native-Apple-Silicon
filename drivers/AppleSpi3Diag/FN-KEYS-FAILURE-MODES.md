<!-- SPDX-License-Identifier: MIT -->
# Top-row keys and Fn on the SPI keyboard: failure modes (written before the code)

## Facts

- The J316c (M1 Max) internal SPI keyboard's HID descriptor (read on macOS,
  90 bytes) is Report ID 1, 10 bytes: modifiers, reserved, 6 keys, then
  byte 9 = Consumer Eject (bit 0) + vendor 0x00FF:0x0003 Fn (from bit 1).
- That is the layout `drivers/AppleMtpHid/AppleKeyboardFn.c` already
  translates for AppleMtpHid, so AppleSpi3Diag links it unchanged:
  F1/F2 brightness, F3 Task View, F4 Search, F7-F9 media, F10-F12
  mute/volume; Fn+F-key gives F1-F12; Fn+arrows/Backspace/Return give
  Home/End/PgUp/PgDn/Delete/Insert. F5/F6 are keyboard-backlight steps in
  the core; this driver has no backlight wiring, so they send nothing in
  media mode.
- Without it, AppleSpi3Diag passes F1-F12 through: the brightness and
  media keys do nothing.

## Failure modes

- **K1** the keyboard's descriptor lacks the Apple Fn item: translation stays
  off (gate: Report ID 1 and the exact Fn item bytes), keys pass through as
  before; logged (`stage=keyboard-fn active=0`).
- **K2** the appended Consumer collection breaks the keyboard VHF child
  (descriptor rejected): keyboard dead. Guard for testing: install with a
  confirm-or-roll-back step.
- **K3** a translated key sticks (Fn released before the F-key): the core
  latches per key at press time and releases on key-up (same code as
  AppleMtpHid).
- **K4** consumer usages arrive but Windows ignores them (brightness needs a
  brightness-capable display path): volume/media still work.
- **K5** a report that is not Report ID 1 / 10 bytes: passed through
  unchanged.
- **K6** `Parameters\FnMode` missing or malformed: media-first is used, the
  same value and default as AppleMtpHid.
- **K7** keyboard and trackpad restart together on install (same device):
  input stops for a few seconds; expected.
- **K8** the Consumer report submit fails: counted in `SubmitErrors`; the
  keyboard report itself is unaffected.
- **K9** the appended descriptor does not fit the buffer (for example after
  the shared core grows): the Fn layer stays off and keys pass through;
  the buffer leaves 128 bytes over the SPI descriptor maximum.
