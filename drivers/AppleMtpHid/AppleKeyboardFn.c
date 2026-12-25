/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Portable Apple MTP keyboard Fn-key and top-row media/brightness core. */

#include "AppleKeyboardFn.h"

#include <string.h>

#define HID_KEY_F1          0x3AU
#define HID_KEY_F12         0x45U
#define HID_KEY_TAB         0x2BU
#define HID_KEY_S           0x16U
#define HID_KEY_RETURN      0x28U
#define HID_KEY_BACKSPACE   0x2AU
#define HID_KEY_INSERT      0x49U
#define HID_KEY_HOME        0x4AU
#define HID_KEY_PAGEUP      0x4BU
#define HID_KEY_DELETE      0x4CU
#define HID_KEY_END         0x4DU
#define HID_KEY_PAGEDOWN    0x4EU
#define HID_KEY_RIGHT       0x4FU
#define HID_KEY_LEFT        0x50U
#define HID_KEY_DOWN        0x51U
#define HID_KEY_UP          0x52U

#define HID_MOD_LCTRL       0x01U
#define HID_MOD_LALT        0x04U
#define HID_MOD_LGUI        0x08U
#define HID_MOD_RCTRL       0x10U
#define HID_MOD_RALT        0x40U
#define HID_MOD_RGUI        0x80U
#define HID_MOD_COMMAND_ANY (HID_MOD_LCTRL | HID_MOD_LALT | HID_MOD_LGUI | \
                             HID_MOD_RCTRL | HID_MOD_RALT | HID_MOD_RGUI)

#define LATCH_UP            0U
#define LATCH_RAW           1U
#define LATCH_TRANSLATED    2U

static const uint8_t kAppleFnConsumerDescriptor[] = {
    0x05U, 0x0CU,       /* Usage Page (Consumer) */
    0x09U, 0x01U,       /* Usage (Consumer Control) */
    0xA1U, 0x01U,       /* Collection (Application) */
    0x85U, APPLE_KBD_FN_REPORT_ID_CONSUMER, /* Report ID (0x53) */
    0x15U, 0x00U,       /*   Logical Minimum (0) */
    0x25U, 0x01U,       /*   Logical Maximum (1) */
    0x75U, 0x01U,       /*   Report Size (1) */
    0x95U, 0x0AU,       /*   Report Count (10) */
    0x09U, 0x70U,       /*   Usage (Display Brightness Decrement) bit 0 */
    0x09U, 0x6FU,       /*   Usage (Display Brightness Increment) bit 1 */
    0x0AU, 0x9FU, 0x02U,/*   Usage (AC Desktop Show All Windows)  bit 2 */
    0x0AU, 0x21U, 0x02U,/*   Usage (AC Search)                    bit 3 */
    0x09U, 0xB6U,       /*   Usage (Scan Previous Track)          bit 4 */
    0x09U, 0xCDU,       /*   Usage (Play/Pause)                   bit 5 */
    0x09U, 0xB5U,       /*   Usage (Scan Next Track)              bit 6 */
    0x09U, 0xE2U,       /*   Usage (Mute)                         bit 7 */
    0x09U, 0xEAU,       /*   Usage (Volume Decrement)             bit 8 */
    0x09U, 0xE9U,       /*   Usage (Volume Increment)             bit 9 */
    0x81U, 0x02U,       /*   Input (Data, Variable, Absolute) */
    0x75U, 0x06U,       /*   Report Size (6) */
    0x95U, 0x01U,       /*   Report Count (1) */
    0x81U, 0x03U,       /*   Input (Constant, Variable, Absolute) */
    0xC0U,              /* End Collection */

    /* Dedicated Apple Vendor Fn/Globe Application Collection (0x00FF:0x0003)
     * so Windows Raw Input clients (e.g. globetrot) receive Fn/Globe edges. */
    0x06U, 0xFFU, 0x00U,/* Usage Page (0x00FF - Apple Vendor Top Case) */
    0x09U, 0x03U,       /* Usage (0x0003 - KeyboardFn / Globe) */
    0xA1U, 0x01U,       /* Collection (Application) */
    0x85U, APPLE_KBD_FN_REPORT_ID_GLOBE, /* Report ID (0x54) */
    0x15U, 0x00U,       /*   Logical Minimum (0) */
    0x25U, 0x01U,       /*   Logical Maximum (1) */
    0x75U, 0x01U,       /*   Report Size (1) */
    0x95U, 0x01U,       /*   Report Count (1) */
    0x09U, 0x03U,       /*   Usage (0x0003 - KeyboardFn / Globe) */
    0x81U, 0x02U,       /*   Input (Data, Variable, Absolute) */
    0x75U, 0x07U,       /*   Report Size (7) */
    0x95U, 0x01U,       /*   Report Count (1) */
    0x81U, 0x03U,       /*   Input (Constant, Variable, Absolute) */
    0xC0U               /* End Collection */
};

static const uint8_t kNavFrom[APPLE_KBD_FN_NAV_COUNT] = {
    HID_KEY_BACKSPACE,
    HID_KEY_RETURN,
    HID_KEY_LEFT,
    HID_KEY_RIGHT,
    HID_KEY_UP,
    HID_KEY_DOWN,
};

static const uint8_t kNavTo[APPLE_KBD_FN_NAV_COUNT] = {
    HID_KEY_DELETE,
    HID_KEY_INSERT,
    HID_KEY_HOME,
    HID_KEY_END,
    HID_KEY_PAGEUP,
    HID_KEY_PAGEDOWN,
};

void
AppleKeyboardFnReset(
    APPLE_KBD_FN_STATE *State,
    uint8_t FnMode
    )
{
    if (State == NULL)
        return;
    memset(State, 0, sizeof(*State));
    State->FnMode = FnMode <= APPLE_KBD_FN_MODE_FKEYS_FIRST ?
        FnMode : APPLE_KBD_FN_MODE_MEDIA_FIRST;
}

void
AppleKeyboardFnSetModifierPolicy(
    APPLE_KBD_FN_STATE *State,
    uint8_t SwapOptCmd,
    uint8_t SwapFnCtrl
    )
{
    if (State == NULL)
        return;
    State->SwapOptCmd = SwapOptCmd ? 1U : 0U;
    State->SwapFnCtrl = SwapFnCtrl ? 1U : 0U;
}

void
AppleKeyboardFnSetMode(
    APPLE_KBD_FN_STATE *State,
    uint8_t FnMode
    )
{
    if (State == NULL)
        return;
    State->FnMode = FnMode <= APPLE_KBD_FN_MODE_FKEYS_FIRST ?
        FnMode : APPLE_KBD_FN_MODE_MEDIA_FIRST;
}

int
AppleKeyboardFnAugmentDescriptor(
    uint8_t *Descriptor,
    size_t CurrentLength,
    size_t Capacity,
    size_t *NewLength
    )
{
    if (Descriptor == NULL || NewLength == NULL || CurrentLength == 0U ||
        CurrentLength > Capacity ||
        sizeof(kAppleFnConsumerDescriptor) > Capacity - CurrentLength)
        return 0;

    memcpy(Descriptor + CurrentLength, kAppleFnConsumerDescriptor,
           sizeof(kAppleFnConsumerDescriptor));
    *NewLength = CurrentLength + sizeof(kAppleFnConsumerDescriptor);
    return 1;
}

static int
FindNavIndex(uint8_t Usage)
{
    unsigned int i;

    for (i = 0U; i < APPLE_KBD_FN_NAV_COUNT; i++) {
        if (kNavFrom[i] == Usage)
            return (int)i;
    }
    return -1;
}

static void
PushKey(uint8_t Keys[6], unsigned int *Count, uint8_t Usage)
{
    unsigned int i;

    if (Usage == 0U || *Count >= 6U)
        return;
    for (i = 0U; i < *Count; i++) {
        if (Keys[i] == Usage)
            return;
    }
    Keys[(*Count)++] = Usage;
}

int
AppleKeyboardFnTranslateReport(
    APPLE_KBD_FN_STATE *State,
    const uint8_t *WireReport,
    size_t WireLength,
    APPLE_KBD_FN_OUTPUT *Output
    )
{
    uint8_t fkeyPresent[APPLE_KBD_FN_FKEY_COUNT];
    uint8_t navPresent[APPLE_KBD_FN_NAV_COUNT];
    uint8_t outKeys[6];
    unsigned int outKeyCount = 0U;
    uint8_t modifiers;
    uint8_t outByte9;
    uint8_t fnHeld;
    uint8_t cmdModHeld;
    uint16_t consumerMask = 0U;
    uint8_t kblDownNow = 0U;
    uint8_t kblUpNow = 0U;
    unsigned int i;

    if (State == NULL || WireReport == NULL || Output == NULL)
        return 0;
    if (WireLength != APPLE_KBD_FN_KEYBOARD_REPORT_LEN ||
        WireReport[0] != APPLE_KBD_FN_REPORT_ID_KEYBOARD)
        return 0;

    memset(Output, 0, sizeof(*Output));
    memset(fkeyPresent, 0, sizeof(fkeyPresent));
    memset(navPresent, 0, sizeof(navPresent));
    memset(outKeys, 0, sizeof(outKeys));

    /* Compute logical Fn state (honoring SwapFnCtrl) before rollover early
     * return so Report ID 0x54 Globe edges stay accurate during 6-key rollover. */
    fnHeld = (State->SwapFnCtrl != 0U)
        ? ((WireReport[1] & HID_MOD_LCTRL) != 0U ? 1U : 0U)
        : ((WireReport[9] & APPLE_KBD_FN_BYTE_MASK) != 0U ? 1U : 0U);
    if (fnHeld != State->LastFnHeld) {
        State->LastFnHeld = fnHeld;
        Output->EmitGlobe = 1;
        Output->GlobeReport[0] = APPLE_KBD_FN_REPORT_ID_GLOBE;
        Output->GlobeReport[1] = fnHeld ? 1U : 0U;
    }

    /* Preserve rollover error reports verbatim (6x 0x01). */
    if (WireReport[3] == 0x01U && WireReport[4] == 0x01U &&
        WireReport[5] == 0x01U && WireReport[6] == 0x01U) {
        memcpy(Output->KeyboardReport, WireReport,
               APPLE_KBD_FN_KEYBOARD_REPORT_LEN);
        Output->KeyboardReportLength = APPLE_KBD_FN_KEYBOARD_REPORT_LEN;
        return 1;
    }

    modifiers = WireReport[1];
    outByte9 = WireReport[9];

    /* Apply physical modifier remapping before F-key/media translation so
     * synthetic shortcuts (F3=Win+Tab, F4=Win+S) always keep real LGUI and
     * Command+F4 under SwapOptCmd=1 cleanly passes through as Alt+F4. */
    if (State->SwapOptCmd != 0U) {
        uint8_t remapped = (uint8_t)(modifiers &
            ~(HID_MOD_LALT | HID_MOD_LGUI | HID_MOD_RALT | HID_MOD_RGUI));
        if ((modifiers & HID_MOD_LALT) != 0U)
            remapped |= HID_MOD_LGUI;
        if ((modifiers & HID_MOD_LGUI) != 0U)
            remapped |= HID_MOD_LALT;
        if ((modifiers & HID_MOD_RALT) != 0U)
            remapped |= HID_MOD_RGUI;
        if ((modifiers & HID_MOD_RGUI) != 0U)
            remapped |= HID_MOD_RALT;
        modifiers = remapped;
    }
    if (State->SwapFnCtrl != 0U) {
        uint8_t physCtrl = (modifiers & HID_MOD_LCTRL) != 0U ? 1U : 0U;
        uint8_t physFn = (outByte9 & APPLE_KBD_FN_BYTE_MASK) != 0U ? 1U : 0U;
        modifiers = (uint8_t)((modifiers & ~HID_MOD_LCTRL) |
                              (physFn ? HID_MOD_LCTRL : 0U));
        outByte9 = (uint8_t)((outByte9 & ~APPLE_KBD_FN_BYTE_MASK) |
                             (physCtrl ? APPLE_KBD_FN_BYTE_MASK : 0U));
        fnHeld = physCtrl;
    }
    cmdModHeld = (modifiers & HID_MOD_COMMAND_ANY) != 0U ? 1U : 0U;

    for (i = 0U; i < 6U; i++) {
        uint8_t usage = WireReport[3U + i];

        if (usage == 0U)
            continue;

        if (usage >= HID_KEY_F1 && usage <= HID_KEY_F12) {
            unsigned int fIdx = (unsigned int)(usage - HID_KEY_F1);
            uint8_t latch;

            fkeyPresent[fIdx] = 1U;
            latch = State->FkeyLatch[fIdx];
            if (latch == LATCH_UP) {
                int useMedia = 0;
                if (State->FnMode == APPLE_KBD_FN_MODE_MEDIA_FIRST)
                    useMedia = (!fnHeld && !cmdModHeld);
                else if (State->FnMode == APPLE_KBD_FN_MODE_FKEYS_FIRST)
                    useMedia = (fnHeld && !cmdModHeld);
                latch = useMedia ? LATCH_TRANSLATED : LATCH_RAW;
                State->FkeyLatch[fIdx] = latch;
            }
            if (latch == LATCH_RAW) {
                PushKey(outKeys, &outKeyCount, usage);
            } else {
                switch (fIdx) {
                case 0U: /* F1: Display Brightness Down */
                    consumerMask |= APPLE_KBD_CONS_BRIGHTNESS_DEC;
                    break;
                case 1U: /* F2: Display Brightness Up */
                    consumerMask |= APPLE_KBD_CONS_BRIGHTNESS_INC;
                    break;
                case 2U: /* F3: Mission Control -> Windows Task View (Win+Tab) */
                    modifiers |= HID_MOD_LGUI;
                    PushKey(outKeys, &outKeyCount, HID_KEY_TAB);
                    break;
                case 3U: /* F4: Spotlight -> Windows Search (Win+S) */
                    modifiers |= HID_MOD_LGUI;
                    PushKey(outKeys, &outKeyCount, HID_KEY_S);
                    break;
                case 4U: /* F5: Keyboard Backlight Down */
                    kblDownNow = 1U;
                    break;
                case 5U: /* F6: Keyboard Backlight Up */
                    kblUpNow = 1U;
                    break;
                case 6U: /* F7: Previous Track */
                    consumerMask |= APPLE_KBD_CONS_SCAN_PREV;
                    break;
                case 7U: /* F8: Play / Pause */
                    consumerMask |= APPLE_KBD_CONS_PLAY_PAUSE;
                    break;
                case 8U: /* F9: Next Track */
                    consumerMask |= APPLE_KBD_CONS_SCAN_NEXT;
                    break;
                case 9U: /* F10: Mute */
                    consumerMask |= APPLE_KBD_CONS_MUTE;
                    break;
                case 10U: /* F11: Volume Down */
                    consumerMask |= APPLE_KBD_CONS_VOL_DEC;
                    break;
                case 11U: /* F12: Volume Up */
                    consumerMask |= APPLE_KBD_CONS_VOL_INC;
                    break;
                default:
                    PushKey(outKeys, &outKeyCount, usage);
                    break;
                }
            }
            continue;
        }

        {
            int navIdx = FindNavIndex(usage);
            if (navIdx >= 0 && State->FnMode != APPLE_KBD_FN_MODE_DISABLED) {
                uint8_t latch;

                navPresent[navIdx] = 1U;
                latch = State->NavLatch[navIdx];
                if (latch == LATCH_UP) {
                    latch = fnHeld ? LATCH_TRANSLATED : LATCH_RAW;
                    State->NavLatch[navIdx] = latch;
                }
                PushKey(outKeys, &outKeyCount,
                        latch == LATCH_TRANSLATED ? kNavTo[navIdx] : usage);
                continue;
            }
        }

        PushKey(outKeys, &outKeyCount, usage);
    }

    for (i = 0U; i < APPLE_KBD_FN_FKEY_COUNT; i++) {
        if (!fkeyPresent[i])
            State->FkeyLatch[i] = LATCH_UP;
    }
    for (i = 0U; i < APPLE_KBD_FN_NAV_COUNT; i++) {
        if (!navPresent[i])
            State->NavLatch[i] = LATCH_UP;
    }

    if (kblDownNow && !State->KblDownHeld)
        Output->KblStepDelta -= 1;
    if (kblUpNow && !State->KblUpHeld)
        Output->KblStepDelta += 1;
    State->KblDownHeld = kblDownNow;
    State->KblUpHeld = kblUpNow;
    if (kblDownNow && !kblUpNow)
        Output->KblRepeatDir = -1;
    else if (kblUpNow && !kblDownNow)
        Output->KblRepeatDir = 1;
    else
        Output->KblRepeatDir = 0;

    Output->KeyboardReport[0] = APPLE_KBD_FN_REPORT_ID_KEYBOARD;
    Output->KeyboardReport[1] = modifiers;
    Output->KeyboardReport[2] = WireReport[2];
    memcpy(&Output->KeyboardReport[3], outKeys, 6U);
    Output->KeyboardReport[9] = outByte9;
    Output->KeyboardReportLength = APPLE_KBD_FN_KEYBOARD_REPORT_LEN;

    if (consumerMask != State->LastConsumerMask) {
        State->LastConsumerMask = consumerMask;
        Output->EmitConsumer = 1;
        Output->ConsumerReport[0] = APPLE_KBD_FN_REPORT_ID_CONSUMER;
        Output->ConsumerReport[1] = (uint8_t)(consumerMask & 0xFFU);
        Output->ConsumerReport[2] = (uint8_t)((consumerMask >> 8) & 0xFFU);
    }

    return 1;
}

int
AppleKeyboardDetectNewKeyPress(
    uint8_t LastKeys[6],
    const uint8_t *KeyboardReport,
    size_t ReportLength
    )
{
    unsigned int i;
    unsigned int j;
    int newKey = 0;

    if (LastKeys == NULL || KeyboardReport == NULL ||
        ReportLength < 9U ||
        KeyboardReport[0] != APPLE_KBD_FN_REPORT_ID_KEYBOARD)
        return 0;

    /* Rollover error frame (0x01 across key slots): ignore and keep state. */
    if (KeyboardReport[3] == 0x01U && KeyboardReport[4] == 0x01U &&
        KeyboardReport[5] == 0x01U && KeyboardReport[6] == 0x01U)
        return 0;

    for (i = 0U; i < 6U; i++) {
        uint8_t key = KeyboardReport[3U + i];
        int found = 0;

        if (key == 0x00U || key == 0x01U)
            continue;
        for (j = 0U; j < 6U; j++) {
            if (LastKeys[j] == key) {
                found = 1;
                break;
            }
        }
        if (!found) {
            newKey = 1;
            break;
        }
    }

    memcpy(LastKeys, &KeyboardReport[3], 6U);
    return newKey;
}
