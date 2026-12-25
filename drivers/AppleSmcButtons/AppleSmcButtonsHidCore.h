/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef NTASI_APPLE_SMC_BUTTONS_HID_CORE_H
#define NTASI_APPLE_SMC_BUTTONS_HID_CORE_H

/*
 * The Windows-visible half of the power button: a synthetic HID keyboard
 * top-level collection carried over VHF.  The driver taps different chords
 * depending on how long the Touch ID / power key is held:
 *
 *   short tap (released before the long-press threshold) -> Win+L  (lock)
 *   held past the threshold (~3 s)                        -> Ctrl+Alt+Del
 *                                                            (the secure screen
 *                                                             with Shut down /
 *                                                             Restart / Sign out)
 *
 * ==========================================================================
 * WHY A KEYBOARD, AND NOT System Power Down
 * ==========================================================================
 * On Apple Silicon MacBooks the physical power button is the Touch ID key and
 * a short press should LOCK the machine, exactly as macOS does -- not shut it
 * down or open a power menu.  There is no HID usage for "lock the session"; the
 * OS-wide mechanism every keyboard already uses is the Win+L chord (Left GUI +
 * L), which winlogon consumes as a secure hotkey and turns into a workstation
 * lock regardless of the machine's power-button policy.  A deliberate long hold
 * sends Ctrl+Alt+Del (Left Ctrl + Left Alt + Delete Forward), the Secure
 * Attention Sequence: a real HID keyboard's CAD travels the trusted kbdclass
 * path and reaches winlogon, which raises the power/sign-out screen.  Both are
 * unconditional and need no power-button policy configured.
 *
 * The edge/timing policy (fire the tap on RELEASE, so a keydown does not lock
 * instantly and a tap can be told apart from a hold) lives in
 * AppleSmcButtonsHw.c; this file only knows how to encode a chord.
 *
 * The device is published through VHF, this repository's only HID exposure
 * mechanism (drivers/AppleMtpHid, drivers/AppleLidAngle); no HIDCLASS miniport
 * is introduced.
 *
 * ==========================================================================
 * REPORT LAYOUT
 * ==========================================================================
 * A standard boot-style keyboard input report, ID 1 (3 bytes including the ID):
 *   0  report id = 1
 *   1  modifier bitmap (HID boot keyboard: bit0 LCtrl, bit2 LAlt, bit3 LGUI)
 *   2  one keycode from the Keyboard/Keypad page (0 = no key)
 *
 * Win+L        = {1, 0x08, 0x0F}    then release {1, 0x00, 0x00}
 * Ctrl+Alt+Del = {1, 0x05, 0x4C}    then release {1, 0x00, 0x00}
 *
 * No MMIO, no WDK dependency, no allocation.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTASI_SMCBTN_HID_REPORT_ID_INPUT 1u
#define NTASI_SMCBTN_HID_REPORT_ID_SYSTEM 2u
#define NTASI_SMCBTN_HID_SYS_POWER 0x01u /* System Power Down */
#define NTASI_SMCBTN_HID_SYS_SLEEP 0x02u /* System Sleep */
#define NTASI_SMCBTN_HID_SYS_WAKE  0x04u /* System Wake Up */

/* report id byte + modifier byte + one keycode byte. */
#define NTASI_SMCBTN_HID_INPUT_REPORT_LEN 3u

/*
 * HID boot-keyboard modifier bits and Keyboard/Keypad usages for the two chords
 * this driver sends.
 */
#define NTASI_SMCBTN_HID_MOD_LCTRL  0x01u
#define NTASI_SMCBTN_HID_MOD_LALT   0x04u
#define NTASI_SMCBTN_HID_MOD_LGUI   0x08u
#define NTASI_SMCBTN_HID_KEY_L      0x0Fu /* Keyboard 'l'            */
#define NTASI_SMCBTN_HID_KEY_DELETE 0x4Cu /* Keyboard Delete Forward */

/*
 * The descriptor is a fixed literal; its length is asserted in the .c so a
 * mis-edited item table is a build failure, not a collection that enumerates
 * wrong.
 */
#define NTASI_SMCBTN_HID_DESCRIPTOR_LEN 68u

enum {
    NTASI_SMCBTN_HID_OK = 0,
    NTASI_SMCBTN_HID_ERR_ARGUMENT = -1,
    NTASI_SMCBTN_HID_ERR_CAPACITY = -2,
};

int ntasi_smcbtn_hid_descriptor(uint8_t *out, size_t capacity, size_t *out_length);

/* Direct access for the driver, which hands VHF a pointer it must keep. */
const uint8_t *ntasi_smcbtn_hid_descriptor_bytes(size_t *out_length);

/*
 * Pack a keyboard input report asserting one chord: `modifier` is the boot-
 * keyboard modifier bitmap, `keycode` a single Keyboard/Keypad usage (both 0
 * for the released report).
 */
int ntasi_smcbtn_hid_pack_chord(uint8_t modifier, uint8_t keycode, uint8_t *out,
                                size_t capacity, size_t *out_length);

/* Convenience: the all-zero (released) report. */
int ntasi_smcbtn_hid_pack_release(uint8_t *out, size_t capacity,
                                  size_t *out_length);

#endif /* NTASI_APPLE_SMC_BUTTONS_HID_CORE_H */
