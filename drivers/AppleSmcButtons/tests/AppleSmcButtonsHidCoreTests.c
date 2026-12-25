/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#include "../AppleSmcButtonsHidCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-smc-buttons-hid: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_descriptor(void)
{
    size_t len = 0;
    const uint8_t *d = ntasi_smcbtn_hid_descriptor_bytes(&len);
    uint8_t copy[NTASI_SMCBTN_HID_DESCRIPTOR_LEN];
    size_t copy_len = 0;

    check(d != NULL, "descriptor pointer non-null");
    check(len == NTASI_SMCBTN_HID_DESCRIPTOR_LEN, "descriptor length matches header");

    /* Generic Desktop / Keyboard application collection with report id 1. */
    check(d[0] == 0x05 && d[1] == 0x01, "USAGE_PAGE Generic Desktop");
    check(d[2] == 0x09 && d[3] == 0x06, "USAGE Keyboard");
    check(d[4] == 0xA1 && d[5] == 0x01, "COLLECTION Application");
    check(d[6] == 0x85 && d[7] == NTASI_SMCBTN_HID_REPORT_ID_INPUT, "REPORT_ID 1");
    check(d[8] == 0x05 && d[9] == 0x07, "USAGE_PAGE Keyboard/Keypad");
    check(d[10] == 0x19 && d[11] == 0xE0, "USAGE_MINIMUM Left Control");
    check(d[12] == 0x29 && d[13] == 0xE7, "USAGE_MAXIMUM Right GUI");
    check(d[40] == 0xC0, "keyboard collection ends at byte 40");

    /* Generic Desktop / System Control collection with report id 2: three
     * one-bit usages System Power Down..System Wake Up, then 5 pad bits. */
    check(d[41] == 0x05 && d[42] == 0x01, "USAGE_PAGE Generic Desktop (2)");
    check(d[43] == 0x09 && d[44] == 0x80, "USAGE System Control");
    check(d[45] == 0xA1 && d[46] == 0x01, "COLLECTION Application (2)");
    check(d[47] == 0x85 && d[48] == NTASI_SMCBTN_HID_REPORT_ID_SYSTEM, "REPORT_ID 2");
    check(d[49] == 0x19 && d[50] == 0x81, "USAGE_MINIMUM System Power Down");
    check(d[51] == 0x29 && d[52] == 0x83, "USAGE_MAXIMUM System Wake Up");
    check(d[57] == 0x75 && d[58] == 0x01, "REPORT_SIZE 1");
    check(d[59] == 0x95 && d[60] == 0x03, "REPORT_COUNT 3");
    check(d[61] == 0x81 && d[62] == 0x02, "INPUT Data,Var,Abs");
    check(d[63] == 0x95 && d[64] == 0x05, "REPORT_COUNT 5 padding");
    check(d[65] == 0x81 && d[66] == 0x01, "INPUT Cnst");
    check(NTASI_SMCBTN_HID_SYS_POWER == 0x01u && NTASI_SMCBTN_HID_SYS_SLEEP == 0x02u &&
              NTASI_SMCBTN_HID_SYS_WAKE == 0x04u,
          "system bits follow usage order 0x81..0x83");
    check(d[len - 1] == 0xC0, "END_COLLECTION terminator");

    /* The copy-out API refuses to truncate. */
    check(ntasi_smcbtn_hid_descriptor(copy, sizeof(copy), &copy_len) ==
              NTASI_SMCBTN_HID_OK,
          "descriptor copy succeeds at exact capacity");
    check(copy_len == len, "descriptor copy length");
    check(memcmp(copy, d, len) == 0, "descriptor copy identical");
    check(ntasi_smcbtn_hid_descriptor(copy, len - 1, &copy_len) ==
              NTASI_SMCBTN_HID_ERR_CAPACITY,
          "descriptor copy rejects short buffer");
}

static void test_pack_input(void)
{
    uint8_t report[NTASI_SMCBTN_HID_INPUT_REPORT_LEN];
    size_t len = 0;

    /* The short-tap chord: Win+L. */
    check(ntasi_smcbtn_hid_pack_chord(NTASI_SMCBTN_HID_MOD_LGUI,
                                      NTASI_SMCBTN_HID_KEY_L, report,
                                      sizeof(report), &len) == NTASI_SMCBTN_HID_OK,
          "pack Win+L");
    check(len == NTASI_SMCBTN_HID_INPUT_REPORT_LEN, "input report length");
    check(report[0] == NTASI_SMCBTN_HID_REPORT_ID_INPUT, "report id byte");
    check(report[1] == NTASI_SMCBTN_HID_MOD_LGUI, "Left GUI modifier set");
    check(report[2] == NTASI_SMCBTN_HID_KEY_L, "keycode L");

    /* The long-press chord: Ctrl+Alt+Del. */
    check(ntasi_smcbtn_hid_pack_chord(NTASI_SMCBTN_HID_MOD_LCTRL |
                                          NTASI_SMCBTN_HID_MOD_LALT,
                                      NTASI_SMCBTN_HID_KEY_DELETE, report,
                                      sizeof(report), &len) == NTASI_SMCBTN_HID_OK,
          "pack Ctrl+Alt+Del");
    check(report[1] == (NTASI_SMCBTN_HID_MOD_LCTRL | NTASI_SMCBTN_HID_MOD_LALT),
          "LCtrl+LAlt modifiers set");
    check(report[2] == NTASI_SMCBTN_HID_KEY_DELETE, "keycode Delete Forward");

    check(ntasi_smcbtn_hid_pack_release(report, sizeof(report), &len) ==
              NTASI_SMCBTN_HID_OK,
          "pack release");
    check(report[1] == 0x00 && report[2] == 0x00, "release clears modifier+key");

    /* Capacity is enforced. */
    check(ntasi_smcbtn_hid_pack_chord(NTASI_SMCBTN_HID_MOD_LGUI,
                                      NTASI_SMCBTN_HID_KEY_L, report, 1, &len) ==
              NTASI_SMCBTN_HID_ERR_CAPACITY,
          "pack rejects short buffer");
}

int main(void)
{
    test_descriptor();
    test_pack_input();
    printf("apple-smc-buttons-hid: all HID core tests passed\n");
    return 0;
}
