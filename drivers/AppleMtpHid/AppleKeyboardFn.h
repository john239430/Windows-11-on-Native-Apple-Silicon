/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Portable Apple MTP keyboard Fn-key and top-row media/brightness translation.
 *
 * Apple Silicon MacBook MTP keyboards emit standard HID F1..F12 usages
 * (0x3A..0x45) in Report ID 0x01 and report the Globe/Fn key in byte 9 bit 1
 * (0x02, HID usage 0x00FF:0x0003).  This module appends a standard Windows
 * Consumer Control TLC (Report ID 0x53) to the keyboard HID descriptor and
 * translates F1..F12 + Fn-navigation reports with per-key press latching so
 * releasing Fn early never sticks a key or fires a spurious action.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define APPLE_KBD_FN_REPORT_ID_KEYBOARD     0x01U
#define APPLE_KBD_FN_REPORT_ID_CONSUMER     0x53U
#define APPLE_KBD_FN_REPORT_ID_GLOBE        0x54U
#define APPLE_KBD_FN_KEYBOARD_REPORT_LEN    10U
#define APPLE_KBD_FN_CONSUMER_REPORT_LEN    3U
#define APPLE_KBD_FN_GLOBE_REPORT_LEN       2U
#define APPLE_KBD_FN_BYTE_MASK              0x02U

#define APPLE_KBD_FN_FKEY_COUNT             12U
#define APPLE_KBD_FN_NAV_COUNT              6U

/* FnMode registry policy (matches Linux hid-apple semantics):
 *   0 = disabled (raw F1..F12 always)
 *   1 = media/special by default, Fn+F1..F12 sends F1..F12 (default)
 *   2 = F1..F12 by default, Fn+F1..F12 sends media/special
 */
#define APPLE_KBD_FN_MODE_DISABLED          0U
#define APPLE_KBD_FN_MODE_MEDIA_FIRST       1U
#define APPLE_KBD_FN_MODE_FKEYS_FIRST       2U

/* Bitmask positions inside Report ID 0x53 (16-bit LE payload). */
#define APPLE_KBD_CONS_BRIGHTNESS_DEC       (1U << 0)  /* 0x0070 */
#define APPLE_KBD_CONS_BRIGHTNESS_INC       (1U << 1)  /* 0x006F */
#define APPLE_KBD_CONS_SHOW_ALL_WINDOWS     (1U << 2)  /* 0x029F */
#define APPLE_KBD_CONS_SEARCH               (1U << 3)  /* 0x0221 */
#define APPLE_KBD_CONS_SCAN_PREV            (1U << 4)  /* 0x00B6 */
#define APPLE_KBD_CONS_PLAY_PAUSE           (1U << 5)  /* 0x00CD */
#define APPLE_KBD_CONS_SCAN_NEXT            (1U << 6)  /* 0x00B5 */
#define APPLE_KBD_CONS_MUTE                 (1U << 7)  /* 0x00E2 */
#define APPLE_KBD_CONS_VOL_DEC              (1U << 8)  /* 0x00EA */
#define APPLE_KBD_CONS_VOL_INC              (1U << 9)  /* 0x00E9 */

typedef struct _APPLE_KBD_FN_STATE {
    uint8_t FnMode;
    uint8_t SwapOptCmd;                         /* 0=Mac (Opt=Alt,Cmd=Win), 1=Win (Cmd=Alt,Opt=Win) */
    uint8_t SwapFnCtrl;                         /* 0=normal (Ctrl=Ctrl,Fn=Fn), 1=Fn<->LCtrl */
    uint8_t FkeyLatch[APPLE_KBD_FN_FKEY_COUNT]; /* 0=up, 1=raw, 2=media */
    uint8_t NavLatch[APPLE_KBD_FN_NAV_COUNT];   /* 0=up, 1=raw, 2=translated */
    uint16_t LastConsumerMask;
    uint8_t KblDownHeld;
    uint8_t KblUpHeld;
    uint8_t LastFnHeld;
} APPLE_KBD_FN_STATE;

typedef struct _APPLE_KBD_FN_OUTPUT {
    uint8_t KeyboardReport[APPLE_KBD_FN_KEYBOARD_REPORT_LEN];
    size_t KeyboardReportLength;
    int EmitConsumer;
    uint8_t ConsumerReport[APPLE_KBD_FN_CONSUMER_REPORT_LEN];
    int EmitGlobe;
    uint8_t GlobeReport[APPLE_KBD_FN_GLOBE_REPORT_LEN];
    int KblStepDelta;   /* -1 on F5 press edge, +1 on F6 press edge, else 0 */
    int KblRepeatDir;   /* -1 while F5 held, +1 while F6 held, else 0 */
} APPLE_KBD_FN_OUTPUT;

void AppleKeyboardFnReset(APPLE_KBD_FN_STATE *State, uint8_t FnMode);
void AppleKeyboardFnSetModifierPolicy(
    APPLE_KBD_FN_STATE *State,
    uint8_t SwapOptCmd,
    uint8_t SwapFnCtrl
    );
void AppleKeyboardFnSetMode(APPLE_KBD_FN_STATE *State, uint8_t FnMode);

/* Appends the Report ID 0x53 Consumer Control TLC to a raw keyboard HID
 * descriptor.  Returns 1 on success, 0 if arguments are invalid or the buffer
 * is too small. */
int AppleKeyboardFnAugmentDescriptor(
    uint8_t *Descriptor,
    size_t CurrentLength,
    size_t Capacity,
    size_t *NewLength
    );

/* Translates a raw Report ID 0x01 keyboard input report (10 bytes).
 * Returns 1 if the report was translated (caller submits Output->KeyboardReport
 * and optionally Output->ConsumerReport + handles KblStepDelta), or 0 if the
 * report is not a 10-byte Report ID 0x01 report (caller passes through). */
int AppleKeyboardFnTranslateReport(
    APPLE_KBD_FN_STATE *State,
    const uint8_t *WireReport,
    size_t WireLength,
    APPLE_KBD_FN_OUTPUT *Output
    );

/* Tracks the 6-key rollover array in a Report ID 0x01 keyboard report and
 * returns 1 only when at least one non-modifier key (excluding 0x00 and 0x01
 * rollover error) transitions from up to down.  Pure modifier changes, key
 * releases, and repeated held keys return 0. */
int AppleKeyboardDetectNewKeyPress(
    uint8_t LastKeys[6],
    const uint8_t *KeyboardReport,
    size_t ReportLength
    );
