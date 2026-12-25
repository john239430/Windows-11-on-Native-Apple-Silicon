/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "AppleSmcButtonsHidCore.h"

/*
 * A plain HID keyboard collection (Generic Desktop / Keyboard) carrying the
 * standard boot-keyboard report shape: an 8-bit modifier bitmap followed by a
 * single keycode.  The driver taps Win+L through it to lock the session.
 * Every item is annotated with the HID Usage Tables value it encodes so it can
 * be checked without a PDF.
 */
static const uint8_t ntasi_smcbtn_hid_report_descriptor[] = {
    0x05, 0x01,       /* USAGE_PAGE (Generic Desktop)                        */
    0x09, 0x06,       /* USAGE (Keyboard)                             0x06   */
    0xA1, 0x01,       /* COLLECTION (Application)                            */
    0x85, NTASI_SMCBTN_HID_REPORT_ID_INPUT, /* REPORT_ID (1)                 */
    0x05, 0x07,       /*   USAGE_PAGE (Keyboard/Keypad)                      */
    0x19, 0xE0,       /*   USAGE_MINIMUM (Left Control)               0xE0   */
    0x29, 0xE7,       /*   USAGE_MAXIMUM (Right GUI)                  0xE7   */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0)                               */
    0x25, 0x01,       /*   LOGICAL_MAXIMUM (1)                               */
    0x75, 0x01,       /*   REPORT_SIZE (1)                                   */
    0x95, 0x08,       /*   REPORT_COUNT (8)  -- eight modifier bits          */
    0x81, 0x02,       /*   INPUT (Data,Var,Abs)                              */
    0x95, 0x01,       /*   REPORT_COUNT (1)                                  */
    0x75, 0x08,       /*   REPORT_SIZE (8)   -- one keycode byte             */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0)                               */
    0x25, 0x65,       /*   LOGICAL_MAXIMUM (0x65)                            */
    0x05, 0x07,       /*   USAGE_PAGE (Keyboard/Keypad)                      */
    0x19, 0x00,       /*   USAGE_MINIMUM (0)                                 */
    0x29, 0x65,       /*   USAGE_MAXIMUM (0x65)                              */
    0x81, 0x00,       /*   INPUT (Data,Ary,Abs)                              */
    0xC0,             /* END_COLLECTION                                      */
    /* System Control: Windows' HID system-controller driver turns
     * these into power-button / sleep-button / wake events for the power
     * manager, the same path a PC keyboard's Power and Sleep keys take. */
    0x05, 0x01,       /* USAGE_PAGE (Generic Desktop)                        */
    0x09, 0x80,       /* USAGE (System Control)                       0x80   */
    0xA1, 0x01,       /* COLLECTION (Application)                            */
    0x85, NTASI_SMCBTN_HID_REPORT_ID_SYSTEM, /* REPORT_ID (2)                */
    0x19, 0x81,       /*   USAGE_MINIMUM (System Power Down)          0x81   */
    0x29, 0x83,       /*   USAGE_MAXIMUM (System Wake Up)             0x83   */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0)                               */
    0x25, 0x01,       /*   LOGICAL_MAXIMUM (1)                               */
    0x75, 0x01,       /*   REPORT_SIZE (1)                                   */
    0x95, 0x03,       /*   REPORT_COUNT (3)                                  */
    0x81, 0x02,       /*   INPUT (Data,Var,Abs)                              */
    0x95, 0x05,       /*   REPORT_COUNT (5)  -- padding                      */
    0x81, 0x01,       /*   INPUT (Cnst)                                      */
    0xC0,             /* END_COLLECTION                                      */
};

/*
 * A mis-edited item table must be a build failure, not a device that
 * enumerates with a silently different collection.
 */
_Static_assert(sizeof(ntasi_smcbtn_hid_report_descriptor) ==
                   NTASI_SMCBTN_HID_DESCRIPTOR_LEN,
               "power-button HID descriptor length drifted from the header");

const uint8_t *ntasi_smcbtn_hid_descriptor_bytes(size_t *out_length)
{
    if (out_length != NULL)
        *out_length = sizeof(ntasi_smcbtn_hid_report_descriptor);
    return ntasi_smcbtn_hid_report_descriptor;
}

int ntasi_smcbtn_hid_descriptor(uint8_t *out, size_t capacity, size_t *out_length)
{
    if (out == NULL || out_length == NULL)
        return NTASI_SMCBTN_HID_ERR_ARGUMENT;
    if (capacity < sizeof(ntasi_smcbtn_hid_report_descriptor))
        return NTASI_SMCBTN_HID_ERR_CAPACITY;

    for (size_t i = 0; i < sizeof(ntasi_smcbtn_hid_report_descriptor); i++)
        out[i] = ntasi_smcbtn_hid_report_descriptor[i];
    *out_length = sizeof(ntasi_smcbtn_hid_report_descriptor);
    return NTASI_SMCBTN_HID_OK;
}

int ntasi_smcbtn_hid_pack_chord(uint8_t modifier, uint8_t keycode, uint8_t *out,
                                size_t capacity, size_t *out_length)
{
    if (out == NULL || out_length == NULL)
        return NTASI_SMCBTN_HID_ERR_ARGUMENT;
    if (capacity < NTASI_SMCBTN_HID_INPUT_REPORT_LEN)
        return NTASI_SMCBTN_HID_ERR_CAPACITY;

    out[0] = (uint8_t)NTASI_SMCBTN_HID_REPORT_ID_INPUT;
    out[1] = modifier;
    out[2] = keycode;
    *out_length = NTASI_SMCBTN_HID_INPUT_REPORT_LEN;
    return NTASI_SMCBTN_HID_OK;
}

int ntasi_smcbtn_hid_pack_release(uint8_t *out, size_t capacity,
                                  size_t *out_length)
{
    return ntasi_smcbtn_hid_pack_chord(0u, 0u, out, capacity, out_length);
}
