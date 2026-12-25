/* SPDX-License-Identifier: MIT */
/*
 * Apple report fields and fallback sensor bounds come from Asahi Linux's
 * public drivers/hid/hid-magicmouse.c. The synthetic HID contract follows
 * Microsoft's public Windows Precision Touchpad sample descriptor and
 * protocol documentation.
 */

#include "AppleTrackpadPrecision.h"

#include <string.h>

#define APPLE_TRACKPAD_SPI_REPORT_ID 0x02U
#define APPLE_TRACKPAD_SPI_HEADER_LENGTH 46U
#define APPLE_TRACKPAD_MTP_REPORT_ID 0x75U
#define APPLE_TRACKPAD_MTP_HEADER_LENGTH 38U
#define APPLE_TRACKPAD_FINGER_LENGTH 30U
#define APPLE_TRACKPAD_SPI_FINGER_COUNT_OFFSET 30U
#define APPLE_TRACKPAD_SPI_BUTTONS_OFFSET 31U
#define APPLE_TRACKPAD_SPI_FIRST_FINGER_OFFSET 46U
#define APPLE_TRACKPAD_MTP_FINGER_COUNT_OFFSET 22U
#define APPLE_TRACKPAD_MTP_BUTTONS_OFFSET 23U
#define APPLE_TRACKPAD_MTP_FIRST_FINGER_OFFSET 38U
#define APPLE_TRACKPAD_FINGER_UNKNOWN1_OFFSET 0U
#define APPLE_TRACKPAD_FINGER_UNKNOWN2_OFFSET 2U
#define APPLE_TRACKPAD_FINGER_X_OFFSET 4U
#define APPLE_TRACKPAD_FINGER_Y_OFFSET 6U
#define APPLE_TRACKPAD_FINGER_TOOL_MAJOR_OFFSET 12U
#define APPLE_TRACKPAD_FINGER_TOOL_MINOR_OFFSET 14U
#define APPLE_TRACKPAD_FINGER_TOUCH_MAJOR_OFFSET 18U
#define APPLE_TRACKPAD_FINGER_TOUCH_MINOR_OFFSET 20U
#define APPLE_TRACKPAD_FINGER_PRESSURE_OFFSET 26U
#define APPLE_TRACKPAD_MTP_STATE_NONE 0U
#define APPLE_TRACKPAD_MTP_STATE_START 1U
#define APPLE_TRACKPAD_MTP_STATE_HOVER 2U
#define APPLE_TRACKPAD_MTP_STATE_MAKE_TOUCH 3U
#define APPLE_TRACKPAD_MTP_STATE_TOUCHING 4U
#define APPLE_TRACKPAD_MTP_STATE_BREAK_TOUCH 5U
#define APPLE_TRACKPAD_MTP_STATE_LINGER 6U
#define APPLE_TRACKPAD_MTP_STATE_OUT_OF_RANGE 7U
#define APPLE_TRACKPAD_MTP_PALM_CLASS_MIN 6U
#define APPLE_TRACKPAD_MTP_HAND_CLASS_MAX 8U
#define APPLE_TRACKPAD_MTP_HAND_CLASS_ALT 12U
#define APPLE_TRACKPAD_PALM_MAX_INITIAL_SLOTS 3U
#define APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS 16U
#define APPLE_TRACKPAD_FALLBACK_WIDTH_HUNDREDTHS_MM 13000U
#define APPLE_TRACKPAD_FALLBACK_HEIGHT_HUNDREDTHS_MM 8100U
#define APPLE_TRACKPAD_FALLBACK_RAW_MIN_X (-5900)
#define APPLE_TRACKPAD_FALLBACK_RAW_MAX_X 6500
#define APPLE_TRACKPAD_FALLBACK_RAW_MIN_Y (-200)
#define APPLE_TRACKPAD_FALLBACK_RAW_MAX_Y 7400
/* J316s/J316c (16-inch MacBook Pro M1 Pro/Max, PID 0x0343) hardware Sensor
 * Surface Descriptor: 157.80 x 97.80 mm, raw X=[-7456..7976], Y=[-163..9283].
 * Prevents top/left/right edge deadzones if GetFeature(0xD9) races on reboot. */
#define APPLE_TRACKPAD_PID_J316 0x0343U
#define APPLE_TRACKPAD_J316_WIDTH_HUNDREDTHS_MM 15780U
#define APPLE_TRACKPAD_J316_HEIGHT_HUNDREDTHS_MM 9780U
#define APPLE_TRACKPAD_J316_RAW_MIN_X (-7456)
#define APPLE_TRACKPAD_J316_RAW_MAX_X 7976
#define APPLE_TRACKPAD_J316_RAW_MIN_Y (-163)
#define APPLE_TRACKPAD_J316_RAW_MAX_Y 9283
#define APPLE_TRACKPAD_LOGICAL_MAX 32767U

#define PTP_CONTACT_COLLECTION                                                \
    0x09, 0x22,       /* Usage (Finger) */                                   \
    0xa1, 0x02,       /* Collection (Logical) */                             \
    0x05, 0x0d,       /* Usage Page (Digitizers) */                          \
    0x15, 0x00, 0x25, 0x01,                                                  \
    0x09, 0x47, 0x09, 0x42, /* Confidence, Tip Switch */                     \
    0x75, 0x01, 0x95, 0x02, 0x81, 0x02,                                     \
    0x75, 0x01, 0x95, 0x06, 0x81, 0x03, /* six padding bits */               \
    0x09, 0x51,       /* Contact Identifier */                              \
    0x27, 0xff, 0xff, 0xff, 0xff, 0x75, 0x20, 0x95, 0x01, 0x81, 0x02,         \
    0x05, 0x01,       /* Usage Page (Generic Desktop) */                     \
    0x15, 0x00, 0x26, 0xff, 0x7f,                                           \
    0x75, 0x10, 0x95, 0x01,                                                  \
    0x55, 0x0e, 0x65, 0x13, /* hundredths of an inch */                      \
    0x09, 0x30, 0x35, 0x00, 0x46, 0x00, 0x02, 0x81, 0x02, /* X, 5.12 in */  \
    0x09, 0x31, 0x46, 0x3f, 0x01, 0x81, 0x02, /* Y, 3.19 in */              \
    0xc0

const uint8_t AppleTrackpadPrecisionDescriptor[] = {
    0x05, 0x0d,       /* Usage Page (Digitizers) */
    0x09, 0x05,       /* Usage (Touch Pad) */
    0xa1, 0x01,       /* Collection (Application) */
    0x85, APPLE_TRACKPAD_PRECISION_REPORT_ID,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    0x05, 0x0d,
    0x55, 0x0c,       /* Unit exponent (-4) */
    0x66, 0x01, 0x10, /* Unit (seconds) */
    0x47, 0xff, 0xff, 0x00, 0x00,
    0x27, 0xff, 0xff, 0x00, 0x00,
    0x75, 0x10, 0x95, 0x01,
    0x09, 0x56, 0x81, 0x02, /* Scan Time */
    0x09, 0x54, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0x05, 0x09, 0x09, 0x01, /* Button 1 */
    0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
    0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
    0x55, 0x00, 0x65, 0x00, 0x35, 0x00, 0x45, 0x00,
    0x05, 0x0d,
    0x85, APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID,
    0x09, 0x55, 0x09, 0x59, /* Contact Count Maximum, Pad Type */
    0x75, 0x08, 0x95, 0x02, 0x25, 0x0f, 0xb1, 0x02,
    0x06, 0x00, 0xff,
    0x85, APPLE_TRACKPAD_PRECISION_CERT_REPORT_ID,
    0x09, 0xc5, 0x15, 0x00, 0x26, 0xff, 0x00,
    0x75, 0x08, 0x96, 0x00, 0x01, 0xb1, 0x02,
    0xc0,

    0x05, 0x0d,       /* Configuration collection */
    0x09, 0x0e, 0xa1, 0x01,
    0x85, APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID,
    0x09, 0x22, 0xa1, 0x02,
    0x09, 0x52, 0x15, 0x00, 0x25, 0x0a,
    0x75, 0x08, 0x95, 0x01, 0xb1, 0x02,
    0xc0,
    0x09, 0x22, 0xa1, 0x00,
    0x85, APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID,
    0x09, 0x57, 0x09, 0x58,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0xb1, 0x02,
    0x75, 0x06, 0x95, 0x01, 0xb1, 0x03,
    0xc0, 0xc0
};

const size_t AppleTrackpadPrecisionDescriptorLength =
    sizeof(AppleTrackpadPrecisionDescriptor);

/*
 * Windows 11 Haptic Precision Touchpad descriptor: extends the standard PTP
 * collection with Microsoft's Button Press Threshold (0x0D:0xB0, report 0x06),
 * dedicated Haptic Intensity feature collection (0x0E:0x01 / 0x23, report
 * 0x41), Waveform/Duration List feature collection (report 0x42), and Manual
 * Trigger output collection (report 0x43).
 */
static const uint8_t AppleTrackpadPrecisionHapticDescriptor[] = {
    0x05, 0x0d,       /* Usage Page (Digitizers) */
    0x09, 0x05,       /* Usage (Touch Pad) */
    0xa1, 0x01,       /* Collection (Application) */
    0x85, APPLE_TRACKPAD_PRECISION_REPORT_ID,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    0x05, 0x0d,
    0x55, 0x0c,       /* Unit exponent (-4) */
    0x66, 0x01, 0x10, /* Unit (seconds) */
    0x47, 0xff, 0xff, 0x00, 0x00,
    0x27, 0xff, 0xff, 0x00, 0x00,
    0x75, 0x10, 0x95, 0x01,
    0x09, 0x56, 0x81, 0x02, /* Scan Time */
    0x09, 0x54, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0x05, 0x09, 0x09, 0x01, /* Button 1 */
    0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
    0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
    0x55, 0x00, 0x65, 0x00, 0x35, 0x00, 0x45, 0x00,
    0x05, 0x0d,
    0x85, APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID,
    0x09, 0x55, 0x09, 0x59, /* Contact Count Maximum, Pad Type */
    0x75, 0x08, 0x95, 0x02, 0x25, 0x0f, 0xb1, 0x02,
    0x06, 0x00, 0xff,
    0x85, APPLE_TRACKPAD_PRECISION_CERT_REPORT_ID,
    0x09, 0xc5, 0x15, 0x00, 0x26, 0xff, 0x00,
    0x75, 0x08, 0x96, 0x00, 0x01, 0xb1, 0x02,

    /* Button Press Threshold (1=Light, 2=Medium, 3=Firm) directly in Touch Pad TLC */
    0x85, APPLE_TRACKPAD_PRECISION_THRESHOLD_REPORT_ID,
    0x05, 0x0d,       /* Usage Page (Digitizers) */
    0x09, 0xb0,       /* Usage (Button Press Threshold) */
    0x35, 0x6e,       /* Physical Minimum (110 g) */
    0x46, 0xbe, 0x00, /* Physical Maximum (190 g) */
    0x66, 0x01, 0x01, /* Unit (Gram) */
    0x55, 0x00,       /* Unit Exponent (0) */
    0x15, 0x01,       /* Logical Minimum (1) */
    0x25, 0x03,       /* Logical Maximum (3) */
    0x95, 0x01, 0x75, 0x08,
    0xb1, 0x02,       /* Feature (Data, Var, Abs) */

    /* Haptic Intensity Feature (0..100, isolated from Auto/Manual Trigger) */
    0x85, APPLE_TRACKPAD_HAPTIC_INTENSITY_REPORT_ID,
    0x05, 0x0e,       /* Usage Page (Haptics) */
    0x09, 0x01,       /* Usage (Simple Haptic Controller) */
    0xa1, 0x02,       /* Collection (Logical) */
    0x09, 0x23,       /* Usage (Intensity) */
    0x35, 0x00, 0x45, 0x00, 0x65, 0x00, 0x55, 0x00,
    0x15, 0x00, 0x25, 0x64, /* Logical 0..100 */
    0x95, 0x01, 0x75, 0x08,
    0xb1, 0x02,       /* Feature (Data, Var, Abs) */
    0xc0,

    /* Waveform List & Duration List Feature (Ordinals 3..7) */
    0x85, APPLE_TRACKPAD_HAPTIC_WAVEFORMS_REPORT_ID,
    0x05, 0x0e,
    0x09, 0x01,       /* Usage (Simple Haptic Controller) */
    0xa1, 0x02,
    0x09, 0x10,       /* Usage (Waveform List) */
    0xa1, 0x02,
    0x05, 0x0a,       /* Usage Page (Ordinal) */
    0x19, 0x03, 0x29, 0x07, /* Ordinals 3..7 */
    0x35, 0x00, 0x45, 0x00, 0x65, 0x00, 0x55, 0x00,
    0x16, 0x01, 0x10, /* Logical Minimum (0x1001) */
    0x26, 0xff, 0x2f, /* Logical Maximum (0x2FFF) */
    0x95, 0x05, 0x75, 0x10,
    0xb1, 0x02,
    0xc0,
    0x05, 0x0e,
    0x09, 0x11,       /* Usage (Duration List) */
    0xa1, 0x02,
    0x05, 0x0a,       /* Usage Page (Ordinal) */
    0x19, 0x03, 0x29, 0x07,
    0x35, 0x00, 0x45, 0x32, /* Physical 0..50 ms */
    0x66, 0x01, 0x10, /* Unit (Seconds) */
    0x55, 0x0d,       /* Unit Exponent (-3 => ms) */
    0x15, 0x00, 0x25, 0x32,
    0x95, 0x05, 0x75, 0x08,
    0xb1, 0x02,
    0xc0,
    0xc0,

    /* Host-Initiated Manual Haptic Trigger Output */
    0x85, APPLE_TRACKPAD_HAPTIC_TRIGGER_REPORT_ID,
    0x05, 0x0e,
    0x09, 0x01,       /* Usage (Simple Haptic Controller) */
    0xa1, 0x02,
    0x09, 0x21,       /* Usage (Manual Trigger) */
    0x35, 0x00, 0x45, 0x00, 0x65, 0x00, 0x55, 0x00,
    0x15, 0x01, 0x25, 0x07,
    0x95, 0x01, 0x75, 0x08,
    0x91, 0x02,
    0x09, 0x23,       /* Usage (Intensity) */
    0x15, 0x00, 0x25, 0x64,
    0x95, 0x01, 0x75, 0x08,
    0x91, 0x02,
    0x09, 0x24,       /* Usage (Repeat Count) */
    0x15, 0x00, 0x25, 0x05,
    0x95, 0x01, 0x75, 0x08,
    0x91, 0x02,
    0x09, 0x25,       /* Usage (Retrigger Period) */
    0x35, 0x00, 0x46, 0xe8, 0x03,
    0x66, 0x01, 0x10, 0x55, 0x0d,
    0x15, 0x00, 0x26, 0xe8, 0x03,
    0x95, 0x01, 0x75, 0x10,
    0x91, 0x02,
    0x09, 0x28,       /* Usage (Waveform Cutoff Time) */
    0x36, 0xe8, 0x03, 0x46, 0x88, 0x13,
    0x66, 0x01, 0x10, 0x55, 0x0d,
    0x16, 0xe8, 0x03, 0x26, 0x88, 0x13,
    0x95, 0x01, 0x75, 0x10,
    0x91, 0x02,
    0xc0,

    /* Reset unit globals before closing Touch Pad TLC */
    0x55, 0x00, 0x65, 0x00, 0x35, 0x00, 0x45, 0x00,
    0xc0,

    0x05, 0x0d,       /* Configuration collection */
    0x09, 0x0e, 0xa1, 0x01,
    0x85, APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID,
    0x09, 0x22, 0xa1, 0x02,
    0x09, 0x52, 0x15, 0x00, 0x25, 0x0a,
    0x75, 0x08, 0x95, 0x01, 0xb1, 0x02,
    0xc0,
    0x09, 0x22, 0xa1, 0x00,
    0x85, APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID,
    0x09, 0x57, 0x09, 0x58,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0xb1, 0x02,
    0x75, 0x06, 0x95, 0x01, 0xb1, 0x03,
    0xc0, 0xc0
};

/* Microsoft's published default PTPHQA blob for uncertified prototypes. */
static const uint8_t AppleTrackpadPrecisionDefaultCertification[256] = {
    0xfc, 0x28, 0xfe, 0x84, 0x40, 0xcb, 0x9a, 0x87,
    0x0d, 0xbe, 0x57, 0x3c, 0xb6, 0x70, 0x09, 0x88,
    0x07, 0x97, 0x2d, 0x2b, 0xe3, 0x38, 0x34, 0xb6,
    0x6c, 0xed, 0xb0, 0xf7, 0xe5, 0x9c, 0xf6, 0xc2,
    0x2e, 0x84, 0x1b, 0xe8, 0xb4, 0x51, 0x78, 0x43,
    0x1f, 0x28, 0x4b, 0x7c, 0x2d, 0x53, 0xaf, 0xfc,
    0x47, 0x70, 0x1b, 0x59, 0x6f, 0x74, 0x43, 0xc4,
    0xf3, 0x47, 0x18, 0x53, 0x1a, 0xa2, 0xa1, 0x71,
    0xc7, 0x95, 0x0e, 0x31, 0x55, 0x21, 0xd3, 0xb5,
    0x1e, 0xe9, 0x0c, 0xba, 0xec, 0xb8, 0x89, 0x19,
    0x3e, 0xb3, 0xaf, 0x75, 0x81, 0x9d, 0x53, 0xb9,
    0x41, 0x57, 0xf4, 0x6d, 0x39, 0x25, 0x29, 0x7c,
    0x87, 0xd9, 0xb4, 0x98, 0x45, 0x7d, 0xa7, 0x26,
    0x9c, 0x65, 0x3b, 0x85, 0x68, 0x89, 0xd7, 0x3b,
    0xbd, 0xff, 0x14, 0x67, 0xf2, 0x2b, 0xf0, 0x2a,
    0x41, 0x54, 0xf0, 0xfd, 0x2c, 0x66, 0x7c, 0xf8,
    0xc0, 0x8f, 0x33, 0x13, 0x03, 0xf1, 0xd3, 0xc1,
    0x0b, 0x89, 0xd9, 0x1b, 0x62, 0xcd, 0x51, 0xb7,
    0x80, 0xb8, 0xaf, 0x3a, 0x10, 0xc1, 0x8a, 0x5b,
    0xe8, 0x8a, 0x56, 0xf0, 0x8c, 0xaa, 0xfa, 0x35,
    0xe9, 0x42, 0xc4, 0xd8, 0x55, 0xc3, 0x38, 0xcc,
    0x2b, 0x53, 0x5c, 0x69, 0x52, 0xd5, 0xc8, 0x73,
    0x02, 0x38, 0x7c, 0x73, 0xb6, 0x41, 0xe7, 0xff,
    0x05, 0xd8, 0x2b, 0x79, 0x9a, 0xe2, 0x34, 0x60,
    0x8f, 0xa3, 0x32, 0x1f, 0x09, 0x78, 0x62, 0xbc,
    0x80, 0xe3, 0x0f, 0xbd, 0x65, 0x20, 0x08, 0x13,
    0xc1, 0xe2, 0xee, 0x53, 0x2d, 0x86, 0x7e, 0xa7,
    0x5a, 0xc5, 0xd3, 0x7d, 0x98, 0xbe, 0x31, 0x48,
    0x1f, 0xfb, 0xda, 0xaf, 0xa2, 0xa8, 0x6a, 0x89,
    0xd6, 0xbf, 0xf2, 0xd3, 0x32, 0x2a, 0x9a, 0xe4,
    0xcf, 0x17, 0xb7, 0xb8, 0xf4, 0xe1, 0x33, 0x08,
    0x24, 0x8b, 0xc4, 0x43, 0xa5, 0xe5, 0x24, 0xc2
};

typedef struct _APPLE_TRACKPAD_POINT {
    int16_t X;
    int16_t Y;
    uint16_t Pressure;
    uint8_t PathId;
    uint8_t HasPathId;
    uint8_t IsPalm;
} APPLE_TRACKPAD_POINT;

static uint16_t
AppleTrackpadReadUnsigned16(const uint8_t *Data)
{
    return (uint16_t)((uint16_t)Data[0] | ((uint16_t)Data[1] << 8));
}

static int16_t
AppleTrackpadReadSigned16(const uint8_t *Data)
{
    return (int16_t)AppleTrackpadReadUnsigned16(Data);
}

static int
AppleTrackpadTestBit(const uint8_t Bitmap[APPLE_TRACKPAD_PALM_BITMAP_BYTES],
                     uint8_t Bit)
{
    return (Bitmap[Bit >> 3] & (uint8_t)(1U << (Bit & 7U))) != 0U;
}

static void
AppleTrackpadSetBit(uint8_t Bitmap[APPLE_TRACKPAD_PALM_BITMAP_BYTES],
                    uint8_t Bit)
{
    Bitmap[Bit >> 3] = (uint8_t)(Bitmap[Bit >> 3] | (uint8_t)(1U << (Bit & 7U)));
}

static int
AppleTrackpadIsHandClass(uint8_t ContactClass)
{
    return (ContactClass >= APPLE_TRACKPAD_MTP_PALM_CLASS_MIN &&
            ContactClass <= APPLE_TRACKPAD_MTP_HAND_CLASS_MAX) ||
           ContactClass == APPLE_TRACKPAD_MTP_HAND_CLASS_ALT;
}

static int
AppleTrackpadIsInEdgeZone(const APPLE_TRACKPAD_PRECISION_STATE *State,
                          int16_t RawX)
{
    int64_t spanX;
    int64_t margin;

    if (State->PalmEdgeZonePercent == 0U || State->RawMaxX <= State->RawMinX)
        return 0;
    spanX = (int64_t)State->RawMaxX - (int64_t)State->RawMinX;
    margin = (spanX * (int64_t)State->PalmEdgeZonePercent) / 100;
    return (int64_t)RawX < (int64_t)State->RawMinX + margin ||
           (int64_t)RawX > (int64_t)State->RawMaxX - margin;
}

static int
AppleTrackpadIsDwtActive(const APPLE_TRACKPAD_PRECISION_STATE *State,
                         uint64_t NowMs)
{
    if (!State->PalmRejectionEnabled || State->PalmTypingDelayMs == 0U ||
        !State->HasKeyActivity || NowMs < State->LastKeyActivityMs)
        return 0;
    return (NowMs - State->LastKeyActivityMs) < (uint64_t)State->PalmTypingDelayMs;
}

static uint32_t
AppleTrackpadRead32(const uint8_t *Data)
{
    return (uint32_t)Data[0] | ((uint32_t)Data[1] << 8) |
        ((uint32_t)Data[2] << 16) | ((uint32_t)Data[3] << 24);
}

static uint16_t
AppleTrackpadScaleCoordinate(int16_t Value, int Minimum, int Maximum,
                             int Invert)
{
    int32_t value = Value;
    int32_t scaled;

    if (value < Minimum)
        value = Minimum;
    if (value > Maximum)
        value = Maximum;
    if (Invert)
        value = Maximum - value;
    else
        value -= Minimum;
    scaled = value * (int32_t)APPLE_TRACKPAD_LOGICAL_MAX /
        (Maximum - Minimum);
    return (uint16_t)scaled;
}

static void
AppleTrackpadWrite16(uint8_t *Data, uint16_t Value)
{
    Data[0] = (uint8_t)Value;
    Data[1] = (uint8_t)(Value >> 8);
}

static void
AppleTrackpadWrite32(uint8_t *Data, uint32_t Value)
{
    Data[0] = (uint8_t)Value;
    Data[1] = (uint8_t)(Value >> 8);
    Data[2] = (uint8_t)(Value >> 16);
    Data[3] = (uint8_t)(Value >> 24);
}

/*
 * J414s finger records do not contain a stable contact identifier.  Match the
 * current points to active Windows slots using a bounded rectangular
 * minimum-cost assignment.  A per-slot greedy match can swap two contacts
 * even when a lower-total-motion assignment exists, which breaks gesture
 * continuity.  The largest matrix here is only 5 by 16.
 */
static void
AppleTrackpadAssignExistingSlots(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const APPLE_TRACKPAD_POINT *Points,
    size_t PointCount,
    uint8_t PointUsed[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS],
    uint8_t SlotAssigned[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS]
    )
{
    size_t activeSlots[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS];
    size_t activeCount = 0;
    size_t rows;
    size_t columns;
    int rowsAreSlots;
    int64_t rowPotential[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS + 1U] = { 0 };
    int64_t columnPotential[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS + 1U] = { 0 };
    size_t matchedRow[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS + 1U] = { 0 };
    size_t previousColumn[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS + 1U] = { 0 };
    size_t slot;
    size_t row;

    for (slot = 0; slot < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; slot++) {
        if (State->Slots[slot].Active)
            activeSlots[activeCount++] = slot;
    }
    if (activeCount == 0U || PointCount == 0U)
        return;

    rowsAreSlots = activeCount <= PointCount;
    rows = rowsAreSlots ? activeCount : PointCount;
    columns = rowsAreSlots ? PointCount : activeCount;

    /* Rectangular Kuhn-Munkres assignment, with rows <= columns. */
    for (row = 1U; row <= rows; row++) {
        int64_t minimum[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS + 1U];
        uint8_t used[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS + 1U] = { 0 };
        size_t column = 0U;
        size_t nextColumn;

        for (nextColumn = 1U; nextColumn <= columns; nextColumn++)
            minimum[nextColumn] = INT64_MAX;
        matchedRow[0] = row;
        do {
            size_t currentRow = matchedRow[column];
            int64_t delta = INT64_MAX;

            used[column] = 1U;
            nextColumn = 0U;
            for (slot = 1U; slot <= columns; slot++) {
                size_t activeIndex;
                size_t pointIndex;
                int64_t dx;
                int64_t dy;
                int64_t reducedCost;

                if (used[slot])
                    continue;
                if (rowsAreSlots) {
                    activeIndex = activeSlots[currentRow - 1U];
                    pointIndex = slot - 1U;
                } else {
                    activeIndex = activeSlots[slot - 1U];
                    pointIndex = currentRow - 1U;
                }
                dx = (int64_t)State->Slots[activeIndex].RawX -
                    Points[pointIndex].X;
                dy = (int64_t)State->Slots[activeIndex].RawY -
                    Points[pointIndex].Y;
                reducedCost = dx * dx + dy * dy -
                    rowPotential[currentRow] - columnPotential[slot];
                if (reducedCost < minimum[slot]) {
                    minimum[slot] = reducedCost;
                    previousColumn[slot] = column;
                }
                if (minimum[slot] < delta) {
                    delta = minimum[slot];
                    nextColumn = slot;
                }
            }
            for (slot = 0U; slot <= columns; slot++) {
                if (used[slot]) {
                    rowPotential[matchedRow[slot]] += delta;
                    columnPotential[slot] -= delta;
                } else if (slot != 0U) {
                    minimum[slot] -= delta;
                }
            }
            column = nextColumn;
        } while (matchedRow[column] != 0U);

        do {
            nextColumn = previousColumn[column];
            matchedRow[column] = matchedRow[nextColumn];
            column = nextColumn;
        } while (column != 0U);
    }

    for (slot = 1U; slot <= columns; slot++) {
        size_t activeIndex;
        size_t pointIndex;

        if (matchedRow[slot] == 0U)
            continue;
        if (rowsAreSlots) {
            activeIndex = activeSlots[matchedRow[slot] - 1U];
            pointIndex = slot - 1U;
        } else {
            activeIndex = activeSlots[slot - 1U];
            pointIndex = matchedRow[slot] - 1U;
        }
        PointUsed[pointIndex] = 1U;
        SlotAssigned[activeIndex] = 1U;
        State->Slots[activeIndex].RawX = Points[pointIndex].X;
        State->Slots[activeIndex].RawY = Points[pointIndex].Y;
        if (Points[pointIndex].IsPalm)
            State->Slots[activeIndex].IsPalm = 1U;
    }
}

static void
AppleTrackpadAssignExistingSlotsByPathId(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const APPLE_TRACKPAD_POINT *Points,
    size_t PointCount,
    uint8_t PointUsed[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS],
    uint8_t SlotAssigned[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS]
    )
{
    size_t slot;
    size_t point;

    for (slot = 0U; slot < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; slot++) {
        if (!State->Slots[slot].Active || !State->Slots[slot].HasPathId)
            continue;
        for (point = 0U; point < PointCount; point++) {
            if (PointUsed[point] || !Points[point].HasPathId)
                continue;
            if (Points[point].PathId == State->Slots[slot].PathId) {
                PointUsed[point] = 1U;
                SlotAssigned[slot] = 1U;
                State->Slots[slot].RawX = Points[point].X;
                State->Slots[slot].RawY = Points[point].Y;
                if (Points[point].IsPalm)
                    State->Slots[slot].IsPalm = 1U;
                break;
            }
        }
    }
}

void
AppleTrackpadPrecisionReset(APPLE_TRACKPAD_PRECISION_STATE *State)
{
    if (State != NULL) {
        memset(State, 0, sizeof(*State));
        State->SurfaceEnabled = 1;
        State->ButtonEnabled = 1;
        State->WidthHundredthsMm =
            APPLE_TRACKPAD_FALLBACK_WIDTH_HUNDREDTHS_MM;
        State->HeightHundredthsMm =
            APPLE_TRACKPAD_FALLBACK_HEIGHT_HUNDREDTHS_MM;
        State->RawMinX = APPLE_TRACKPAD_FALLBACK_RAW_MIN_X;
        State->RawMinY = APPLE_TRACKPAD_FALLBACK_RAW_MIN_Y;
        State->RawMaxX = APPLE_TRACKPAD_FALLBACK_RAW_MAX_X;
        State->RawMaxY = APPLE_TRACKPAD_FALLBACK_RAW_MAX_Y;
        State->PalmRejectionEnabled = 1U;
        State->PalmClassToolMajor =
            APPLE_TRACKPAD_PALM_CLASS_TOOL_MAJOR_DEFAULT;
        State->PalmLargeToolMajor =
            APPLE_TRACKPAD_PALM_LARGE_TOOL_MAJOR_DEFAULT;
        State->PalmTouchMajor = APPLE_TRACKPAD_PALM_TOUCH_MAJOR_DEFAULT;
        State->PalmTypingDelayMs = APPLE_TRACKPAD_PALM_TYPING_DELAY_MS_DEFAULT;
        State->PalmEdgeZonePercent =
            APPLE_TRACKPAD_PALM_EDGE_ZONE_PERCENT_DEFAULT;
        State->HapticsEnabled = 0U;
        State->HapticIntensity = 50U;
        State->HapticClickLevel = 2U;
    }
}

void
AppleTrackpadPrecisionResetContacts(APPLE_TRACKPAD_PRECISION_STATE *State)
{
    if (State == NULL)
        return;
    memset(State->Slots, 0, sizeof(State->Slots));
    State->TapCandidate = 0U;
    State->TapPreviousContactCount = 0U;
    State->TapReleasePending = 0U;
    State->TapStartScanTime100us = 0U;
    State->TapStartRawX = 0;
    State->TapStartRawY = 0;
    State->PhysicalButtonHeld = 0U;
    State->LastConfidentCount = 0U;
    memset(State->PalmLatchedBitmap, 0, sizeof(State->PalmLatchedBitmap));
    memset(State->PalmClassedBitmap, 0, sizeof(State->PalmClassedBitmap));
    memset(State->ConfidentSeenBitmap, 0, sizeof(State->ConfidentSeenBitmap));
}

void
AppleTrackpadPrecisionConfigureTap(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    int Enabled,
    uint16_t MaxTime100us,
    uint16_t MaxDistanceRaw,
    int ButtonDisabled
    )
{
    if (State == NULL)
        return;
    State->TapToClickEnabled = Enabled != 0;
    State->ButtonDisabled = ButtonDisabled != 0;
    State->TapMaxTime100us = MaxTime100us;
    State->TapMaxDistanceRaw = MaxDistanceRaw;
    State->TapCandidate = 0U;
    State->TapPreviousContactCount = 0U;
    State->TapReleasePending = 0U;
}

void
AppleTrackpadPrecisionConfigurePalm(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    int Enabled,
    uint16_t ClassToolMajor,
    uint16_t LargeToolMajor,
    uint16_t TouchMajor,
    uint16_t TypingDelayMs,
    uint8_t EdgeZonePercent
    )
{
    if (State == NULL)
        return;
    State->PalmRejectionEnabled = Enabled != 0 ? 1U : 0U;
    State->PalmClassToolMajor = ClassToolMajor;
    State->PalmLargeToolMajor = LargeToolMajor;
    State->PalmTouchMajor = TouchMajor;
    State->PalmTypingDelayMs = TypingDelayMs;
    State->PalmEdgeZonePercent = EdgeZonePercent <= 35U ? EdgeZonePercent : 35U;
    if (!State->PalmRejectionEnabled) {
        memset(State->PalmLatchedBitmap, 0, sizeof(State->PalmLatchedBitmap));
        memset(State->PalmClassedBitmap, 0, sizeof(State->PalmClassedBitmap));
        memset(State->ConfidentSeenBitmap, 0,
               sizeof(State->ConfidentSeenBitmap));
    }
}

void
AppleTrackpadPrecisionConfigureHaptics(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    int Enabled,
    uint8_t Intensity,
    uint8_t ClickLevel
    )
{
    if (State == NULL)
        return;
    State->HapticsEnabled = Enabled != 0 ? 1U : 0U;
    State->HapticIntensity = Intensity <= 100U ? Intensity : 100U;
    if (ClickLevel >= 1U && ClickLevel <= 3U)
        State->HapticClickLevel = ClickLevel;
}

void
AppleTrackpadPrecisionSetHostButton(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    int OverrideEnabled,
    int ButtonDown
    )
{
    if (State == NULL)
        return;
    State->HostButtonOverride = OverrideEnabled != 0 ? 1U : 0U;
    State->HostButtonDown = ButtonDown != 0 ? 1U : 0U;
}

int
AppleTrackpadPrecisionTakeHapticsDirty(
    APPLE_TRACKPAD_PRECISION_STATE *State
    )
{
    int dirty;

    if (State == NULL)
        return 0;
    dirty = State->HapticsSettingsDirty != 0U;
    State->HapticsSettingsDirty = 0U;
    return dirty;
}

void
AppleTrackpadPrecisionNotifyKeyActivity(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    uint64_t NowMs
    )
{
    if (State == NULL || !State->PalmRejectionEnabled)
        return;
    State->HasKeyActivity = 1U;
    State->LastKeyActivityMs = NowMs;
}

void
AppleTrackpadPrecisionResetPalmState(
    APPLE_TRACKPAD_PRECISION_STATE *State
    )
{
    if (State == NULL)
        return;
    memset(State->Slots, 0, sizeof(State->Slots));
    memset(State->PalmLatchedBitmap, 0, sizeof(State->PalmLatchedBitmap));
    memset(State->PalmClassedBitmap, 0, sizeof(State->PalmClassedBitmap));
    memset(State->ConfidentSeenBitmap, 0, sizeof(State->ConfidentSeenBitmap));
    State->TapCandidate = 0U;
    State->TapPreviousContactCount = 0U;
    State->TapReleasePending = 0U;
    State->PhysicalButtonHeld = 0U;
    State->HasKeyActivity = 0U;
    State->LastKeyActivityMs = 0ULL;
}

int
AppleTrackpadPrecisionTakeTapRelease(
    APPLE_TRACKPAD_PRECISION_STATE *State
    )
{
    int pending;

    if (State == NULL)
        return 0;
    pending = State->TapReleasePending != 0U;
    State->TapReleasePending = 0U;
    return pending;
}

void
AppleTrackpadPrecisionApplyProductDefaults(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    uint16_t ProductId
    )
{
    if (State == NULL)
        return;
    if (ProductId == APPLE_TRACKPAD_PID_J316) {
        State->WidthHundredthsMm = APPLE_TRACKPAD_J316_WIDTH_HUNDREDTHS_MM;
        State->HeightHundredthsMm = APPLE_TRACKPAD_J316_HEIGHT_HUNDREDTHS_MM;
        State->RawMinX = APPLE_TRACKPAD_J316_RAW_MIN_X;
        State->RawMaxX = APPLE_TRACKPAD_J316_RAW_MAX_X;
        State->RawMinY = APPLE_TRACKPAD_J316_RAW_MIN_Y;
        State->RawMaxY = APPLE_TRACKPAD_J316_RAW_MAX_Y;
    }
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionSetDimensions(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *DimensionsReport,
    size_t DimensionsReportLength
    )
{
    uint32_t width;
    uint32_t height;
    int16_t minX;
    int16_t minY;
    int16_t maxX;
    int16_t maxY;

    if (State == NULL || DimensionsReport == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    if (DimensionsReportLength < 17U ||
        DimensionsReport[0] != APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID)
        return AppleTrackpadPrecisionInvalidReport;
    width = AppleTrackpadRead32(DimensionsReport + 1);
    height = AppleTrackpadRead32(DimensionsReport + 5);
    minX = AppleTrackpadReadSigned16(DimensionsReport + 9);
    minY = AppleTrackpadReadSigned16(DimensionsReport + 11);
    maxX = AppleTrackpadReadSigned16(DimensionsReport + 13);
    maxY = AppleTrackpadReadSigned16(DimensionsReport + 15);
    if (width == 0 || height == 0 || minX >= maxX || minY >= maxY ||
        width > (UINT16_MAX * 254U - 127U) / 10U ||
        height > (UINT16_MAX * 254U - 127U) / 10U)
        return AppleTrackpadPrecisionInvalidReport;
    State->WidthHundredthsMm = width;
    State->HeightHundredthsMm = height;
    State->RawMinX = minX;
    State->RawMinY = minY;
    State->RawMaxX = maxX;
    State->RawMaxY = maxY;
    return AppleTrackpadPrecisionSuccess;
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionBuildDescriptor(
    const APPLE_TRACKPAD_PRECISION_STATE *State,
    uint8_t *Descriptor,
    size_t DescriptorCapacity,
    size_t *DescriptorLength
    )
{
    uint32_t physicalX;
    uint32_t physicalY;
    const uint8_t *templateDescriptor;
    size_t templateLength;
    size_t index;

    if (DescriptorLength == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    *DescriptorLength = 0U;
    if (State == NULL || Descriptor == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    templateDescriptor = State->HapticsEnabled ?
        AppleTrackpadPrecisionHapticDescriptor :
        AppleTrackpadPrecisionDescriptor;
    templateLength = State->HapticsEnabled ?
        sizeof(AppleTrackpadPrecisionHapticDescriptor) :
        AppleTrackpadPrecisionDescriptorLength;
    if (DescriptorCapacity < templateLength)
        return AppleTrackpadPrecisionBufferTooSmall;
    if (State->WidthHundredthsMm >
            (UINT16_MAX * 254U - 127U) / 10U ||
        State->HeightHundredthsMm >
            (UINT16_MAX * 254U - 127U) / 10U)
        return AppleTrackpadPrecisionInvalidReport;
    physicalX = (State->WidthHundredthsMm * 10U + 127U) / 254U;
    physicalY = (State->HeightHundredthsMm * 10U + 127U) / 254U;
    if (physicalX == 0 || physicalX > UINT16_MAX ||
        physicalY == 0 || physicalY > UINT16_MAX)
        return AppleTrackpadPrecisionInvalidReport;

    memcpy(Descriptor, templateDescriptor, templateLength);
    for (index = 0; index + 6U < templateLength; index++) {
        if (Descriptor[index] == 0x09 && Descriptor[index + 1] == 0x30 &&
            Descriptor[index + 2] == 0x35 && Descriptor[index + 3] == 0x00 &&
            Descriptor[index + 4] == 0x46) {
            Descriptor[index + 5] = (uint8_t)physicalX;
            Descriptor[index + 6] = (uint8_t)(physicalX >> 8);
        } else if (Descriptor[index] == 0x09 &&
                   Descriptor[index + 1] == 0x31 &&
                   Descriptor[index + 2] == 0x46) {
            Descriptor[index + 3] = (uint8_t)physicalY;
            Descriptor[index + 4] = (uint8_t)(physicalY >> 8);
        }
    }
    *DescriptorLength = templateLength;
    return AppleTrackpadPrecisionSuccess;
}

static APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionTranslateLayout(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint16_t ScanTime100us,
    uint64_t NowMs,
    int IsMtp,
    uint8_t PrecisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH],
    uint8_t ExpectedReportId,
    size_t HeaderLength,
    size_t FingerCountOffset,
    size_t ButtonsOffset,
    size_t FirstFingerOffset
    )
{
    APPLE_TRACKPAD_POINT points[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS];
    uint8_t pointUsed[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS] = { 0 };
    uint8_t slotAssigned[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS] = { 0 };
    uint8_t slotPreviousPalm[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS] = { 0 };
    uint8_t nextPalm[APPLE_TRACKPAD_PALM_BITMAP_BYTES] = { 0 };
    uint8_t nextClassed[APPLE_TRACKPAD_PALM_BITMAP_BYTES] = { 0 };
    uint8_t nextConfident[APPLE_TRACKPAD_PALM_BITMAP_BYTES] = { 0 };
    uint8_t pointCount = 0U;
    uint8_t confidentCount = 0U;
    uint8_t palmOnSurfaceCount = 0U;
    uint8_t confidentActiveCount = 0U;
    uint8_t assignedSlotCount = 0U;
    uint8_t reportedCount = 0U;
    uint8_t tapTriggered = 0U;
    uint8_t hardwareCount;
    int useTouchStates;
    int dwtActive;
    int slotBecamePalm = 0;
    int16_t singleConfidentX = 0;
    int16_t singleConfidentY = 0;
    size_t availableRecords;
    size_t index;

    if (State == NULL || AppleReport == NULL || PrecisionReport == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    if (AppleReportLength < HeaderLength ||
        (ExpectedReportId != 0U && AppleReport[0] != ExpectedReportId) ||
        FingerCountOffset >= HeaderLength || ButtonsOffset >= HeaderLength ||
        FirstFingerOffset != HeaderLength ||
        (AppleReportLength - HeaderLength) %
            APPLE_TRACKPAD_FINGER_LENGTH != 0)
        return AppleTrackpadPrecisionInvalidReport;

    availableRecords = (AppleReportLength - HeaderLength) /
        APPLE_TRACKPAD_FINGER_LENGTH;
    hardwareCount = AppleReport[FingerCountOffset];
    if (hardwareCount > availableRecords ||
        hardwareCount > APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS)
        return AppleTrackpadPrecisionInvalidReport;

    if (IsMtp && !State->MtpTouchStatesDetected) {
        for (index = 0U; index < hardwareCount; index++) {
            const uint8_t *finger = AppleReport + FirstFingerOffset +
                index * APPLE_TRACKPAD_FINGER_LENGTH;
            uint8_t touchState = (uint8_t)(
                AppleTrackpadReadUnsigned16(
                    finger + APPLE_TRACKPAD_FINGER_UNKNOWN1_OFFSET) >> 8);

            if (touchState >= APPLE_TRACKPAD_MTP_STATE_START &&
                touchState <= APPLE_TRACKPAD_MTP_STATE_OUT_OF_RANGE) {
                State->MtpTouchStatesDetected = 1U;
                break;
            }
        }
    }
    useTouchStates = IsMtp && State->MtpTouchStatesDetected != 0U;
    dwtActive = AppleTrackpadIsDwtActive(State, NowMs);

    for (index = 0U; index < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; index++) {
        if (State->Slots[index].Active)
            slotPreviousPalm[index] = State->Slots[index].IsPalm;
    }

    for (index = 0U; index < hardwareCount; index++) {
        const uint8_t *finger = AppleReport + FirstFingerOffset +
            index * APPLE_TRACKPAD_FINGER_LENGTH;
        uint16_t unknown1 = AppleTrackpadReadUnsigned16(
            finger + APPLE_TRACKPAD_FINGER_UNKNOWN1_OFFSET);
        uint16_t unknown2 = AppleTrackpadReadUnsigned16(
            finger + APPLE_TRACKPAD_FINGER_UNKNOWN2_OFFSET);
        uint8_t pathId = (uint8_t)(unknown1 & 0xffU);
        uint8_t touchState = (uint8_t)(unknown1 >> 8);
        uint8_t contactClass = (uint8_t)(unknown2 & 0xffU);
        int16_t rawX = AppleTrackpadReadSigned16(
            finger + APPLE_TRACKPAD_FINGER_X_OFFSET);
        int16_t rawY = AppleTrackpadReadSigned16(
            finger + APPLE_TRACKPAD_FINGER_Y_OFFSET);
        int16_t toolMajor = AppleTrackpadReadSigned16(
            finger + APPLE_TRACKPAD_FINGER_TOOL_MAJOR_OFFSET);
        int16_t touchMajor = AppleTrackpadReadSigned16(
            finger + APPLE_TRACKPAD_FINGER_TOUCH_MAJOR_OFFSET);
        int16_t touchMinor = AppleTrackpadReadSigned16(
            finger + APPLE_TRACKPAD_FINGER_TOUCH_MINOR_OFFSET);
        int16_t rawPressure = AppleTrackpadReadSigned16(
            finger + APPLE_TRACKPAD_FINGER_PRESSURE_OFFSET);
        int onSurface;
        int isPalm = 0;

        if (useTouchStates &&
            (touchState == APPLE_TRACKPAD_MTP_STATE_NONE ||
             touchState == APPLE_TRACKPAD_MTP_STATE_OUT_OF_RANGE))
            continue;

        if (useTouchStates) {
            onSurface = (touchState == APPLE_TRACKPAD_MTP_STATE_MAKE_TOUCH ||
                         touchState == APPLE_TRACKPAD_MTP_STATE_TOUCHING) &&
                        touchMajor > 0;
        } else {
            onSurface = touchMajor > 0;
        }

        if (State->PalmRejectionEnabled) {
            int isHandClass = AppleTrackpadIsHandClass(contactClass);
            int classMatch = isHandClass &&
                (State->PalmClassToolMajor == 0U ||
                 (int32_t)toolMajor > (int32_t)State->PalmClassToolMajor);
            int areaTriggered = onSurface &&
                ((State->PalmLargeToolMajor > 0U &&
                  (int32_t)toolMajor > (int32_t)State->PalmLargeToolMajor) ||
                 (State->PalmTouchMajor > 0U &&
                  ((int32_t)touchMajor > (int32_t)State->PalmTouchMajor ||
                   (int32_t)touchMinor > (int32_t)State->PalmTouchMajor)));
            int inEdgeZone = AppleTrackpadIsInEdgeZone(State, rawX);

            if (useTouchStates) {
                int wasPalm = AppleTrackpadTestBit(
                    State->PalmLatchedBitmap, pathId);
                int wasClassed = AppleTrackpadTestBit(
                    State->PalmClassedBitmap, pathId);
                int wasConfident = AppleTrackpadTestBit(
                    State->ConfidentSeenBitmap, pathId);
                int classTriggered = classMatch && wasClassed;
                int typingTriggered = onSurface && dwtActive &&
                    (!wasConfident || inEdgeZone);

                if (classMatch)
                    AppleTrackpadSetBit(nextClassed, pathId);
                if (wasPalm || classTriggered || areaTriggered ||
                    typingTriggered) {
                    AppleTrackpadSetBit(nextPalm, pathId);
                    isPalm = 1;
                    if (!wasPalm) {
                        if (classTriggered)
                            State->PalmClassRejections++;
                        else if (areaTriggered)
                            State->PalmAreaRejections++;
                        else
                            State->PalmTypingRejections++;
                    }
                } else if (onSurface) {
                    AppleTrackpadSetBit(nextConfident, pathId);
                }
            } else if (onSurface) {
                if (areaTriggered) {
                    isPalm = 1;
                    State->PalmAreaRejections++;
                } else if (dwtActive && inEdgeZone) {
                    isPalm = 1;
                    State->PalmTypingRejections++;
                }
            }
        }

        if (!onSurface)
            continue;

        points[pointCount].X = rawX;
        points[pointCount].Y = rawY;
        points[pointCount].Pressure = rawPressure > 0 ?
            (uint16_t)rawPressure : 0U;
        points[pointCount].PathId = pathId;
        points[pointCount].HasPathId = useTouchStates ? 1U : 0U;
        points[pointCount].IsPalm = isPalm ? 1U : 0U;
        pointCount++;
        if (isPalm)
            palmOnSurfaceCount++;
        else
            confidentCount++;
    }

    if (useTouchStates) {
        memcpy(State->PalmLatchedBitmap, nextPalm, sizeof(nextPalm));
        memcpy(State->PalmClassedBitmap, nextClassed, sizeof(nextClassed));
        memcpy(State->ConfidentSeenBitmap, nextConfident,
               sizeof(nextConfident));
    }

    if (!State->SurfaceEnabled) {
        pointCount = 0U;
        confidentCount = 0U;
        palmOnSurfaceCount = 0U;
    }

    if (useTouchStates) {
        AppleTrackpadAssignExistingSlotsByPathId(
            State, points, pointCount, pointUsed, slotAssigned);
    } else {
        AppleTrackpadAssignExistingSlots(
            State, points, pointCount, pointUsed, slotAssigned);
    }

    /* In non-path-ID fallback mode, brand-new contacts arriving during DWT
     * become palms before free-slot allocation. */
    if (!useTouchStates && dwtActive && State->PalmRejectionEnabled) {
        for (index = 0U; index < pointCount; index++) {
            if (!pointUsed[index] && !points[index].IsPalm) {
                points[index].IsPalm = 1U;
                State->PalmTypingRejections++;
                if (confidentCount > 0U)
                    confidentCount--;
                palmOnSurfaceCount++;
            }
        }
    }

    for (index = 0U; index < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; index++) {
        if (slotAssigned[index])
            assignedSlotCount++;
    }

    /* Pass 1: allocate free slots to confident (non-palm) contacts first so
     * resting palms can never starve deliberate fingers out of the 5 slots. */
    for (index = 0U; index < pointCount; index++) {
        size_t slot;

        if (pointUsed[index] || points[index].IsPalm)
            continue;
        for (slot = 0U; slot < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; slot++) {
            if (!State->Slots[slot].Active) {
                State->Slots[slot].Active = 1;
                State->Slots[slot].RawX = points[index].X;
                State->Slots[slot].RawY = points[index].Y;
                State->Slots[slot].HasPathId = points[index].HasPathId;
                State->Slots[slot].PathId = points[index].PathId;
                State->Slots[slot].IsPalm = 0U;
                pointUsed[index] = 1U;
                slotAssigned[slot] = 1U;
                assignedSlotCount++;
                break;
            }
        }
    }

    /* Pass 2: assign free slots to brand-new palm contacts only while at
     * least two PTP slots remain open for pointing and two-finger scroll. */
    for (index = 0U; index < pointCount; index++) {
        size_t slot;

        if (pointUsed[index] || !points[index].IsPalm)
            continue;
        if (assignedSlotCount >= APPLE_TRACKPAD_PALM_MAX_INITIAL_SLOTS)
            break;
        for (slot = 0U; slot < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; slot++) {
            if (!State->Slots[slot].Active) {
                State->Slots[slot].Active = 1;
                State->Slots[slot].RawX = points[index].X;
                State->Slots[slot].RawY = points[index].Y;
                State->Slots[slot].HasPathId = points[index].HasPathId;
                State->Slots[slot].PathId = points[index].PathId;
                State->Slots[slot].IsPalm = 1U;
                pointUsed[index] = 1U;
                slotAssigned[slot] = 1U;
                assignedSlotCount++;
                break;
            }
        }
    }

    State->LastConfidentCount = 0U;
    for (index = 0U; index < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; index++) {
        if (!slotAssigned[index] || !State->SurfaceEnabled)
            continue;
        if (State->Slots[index].IsPalm) {
            if (!slotPreviousPalm[index])
                slotBecamePalm = 1;
        } else {
            size_t pIdx;
            uint16_t pressure = 0U;

            for (pIdx = 0U; pIdx < pointCount; pIdx++) {
                if ((useTouchStates && State->Slots[index].HasPathId &&
                     points[pIdx].HasPathId &&
                     points[pIdx].PathId == State->Slots[index].PathId) ||
                    (!useTouchStates &&
                     points[pIdx].X == State->Slots[index].RawX &&
                     points[pIdx].Y == State->Slots[index].RawY)) {
                    pressure = points[pIdx].Pressure;
                    break;
                }
            }
            if (State->LastConfidentCount <
                APPLE_TRACKPAD_PRECISION_MAX_CONTACTS) {
                uint8_t ci = State->LastConfidentCount++;

                State->LastConfidentSlots[ci] = (uint8_t)index;
                State->LastConfidentX[ci] = State->Slots[index].RawX;
                State->LastConfidentY[ci] = State->Slots[index].RawY;
                State->LastConfidentPressure[ci] = pressure;
            }
            if (confidentActiveCount == 0U) {
                singleConfidentX = State->Slots[index].RawX;
                singleConfidentY = State->Slots[index].RawY;
            }
            confidentActiveCount++;
        }
    }

    if (!State->TapToClickEnabled || State->ButtonDisabled ||
        (State->HostButtonOverride ?
            State->HostButtonDown != 0U :
            (AppleReport[ButtonsOffset] & 1U) != 0U) ||
        dwtActive || slotBecamePalm) {
        State->TapCandidate = 0U;
    } else if (confidentActiveCount == 1U) {
        if (State->TapPreviousContactCount == 0U) {
            State->TapCandidate = 1U;
            State->TapStartScanTime100us = ScanTime100us;
            State->TapStartRawX = singleConfidentX;
            State->TapStartRawY = singleConfidentY;
        } else if (State->TapCandidate) {
            int64_t dx = (int64_t)singleConfidentX - State->TapStartRawX;
            int64_t dy = (int64_t)singleConfidentY - State->TapStartRawY;
            uint64_t distanceSquared =
                (uint64_t)(dx * dx) + (uint64_t)(dy * dy);
            uint64_t maximumSquared =
                (uint64_t)State->TapMaxDistanceRaw *
                (uint64_t)State->TapMaxDistanceRaw;
            uint16_t elapsed =
                (uint16_t)(ScanTime100us - State->TapStartScanTime100us);

            if (elapsed > State->TapMaxTime100us ||
                distanceSquared > maximumSquared)
                State->TapCandidate = 0U;
        }
    } else if (confidentActiveCount == 0U) {
        uint16_t elapsed =
            (uint16_t)(ScanTime100us - State->TapStartScanTime100us);

        if (State->TapCandidate && State->TapPreviousContactCount == 1U &&
            elapsed <= State->TapMaxTime100us)
            tapTriggered = 1U;
        State->TapCandidate = 0U;
    } else {
        State->TapCandidate = 0U;
    }
    State->TapPreviousContactCount = confidentActiveCount;

    memset(PrecisionReport, 0, APPLE_TRACKPAD_PRECISION_REPORT_LENGTH);
    PrecisionReport[0] = APPLE_TRACKPAD_PRECISION_REPORT_ID;
    for (index = 0U; index < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; index++) {
        APPLE_TRACKPAD_PRECISION_SLOT *slot = &State->Slots[index];
        uint8_t *contact = PrecisionReport + 1U +
            reportedCount * APPLE_TRACKPAD_PRECISION_CONTACT_LENGTH;

        if (!slot->Active)
            continue;
        if (slotAssigned[index] && State->SurfaceEnabled) {
            /* Windows PTP spec: Confidence=1|TipSwitch=1 (0x03) for valid
             * fingers; Confidence=0|TipSwitch=1 (0x02) for palms so win32k
             * cancels any prior cursor/tap state cleanly without a lift. */
            contact[0] |= slot->IsPalm ? 0x02U : 0x03U;
        } else if (!slot->IsPalm && State->SurfaceEnabled) {
            /* Valid finger lift-off: keep Confidence=1 with TipSwitch=0 (0x01)
             * per Windows PTP spec so win32k recognizes 1/2/3/4-finger taps
             * and tap-and-drag instead of rejecting the release as a palm. */
            contact[0] |= 0x01U;
        }
        AppleTrackpadWrite32(contact + 1U, (uint32_t)index);
        AppleTrackpadWrite16(contact + 5U,
            AppleTrackpadScaleCoordinate(slot->RawX,
                State->RawMinX, State->RawMaxX, 0));
        AppleTrackpadWrite16(contact + 7U,
            AppleTrackpadScaleCoordinate(slot->RawY,
                State->RawMinY, State->RawMaxY, 1));
        reportedCount++;
    }
    AppleTrackpadWrite16(PrecisionReport + 46U, ScanTime100us);
    PrecisionReport[48] = reportedCount;

    {
        uint8_t rawButton = AppleReport[ButtonsOffset] & 1U;
        int palmOnlyClick = State->PalmRejectionEnabled &&
            palmOnSurfaceCount > 0U && confidentCount == 0U;

        if (rawButton != 0U) {
            if (!State->PhysicalButtonHeld) {
                if (palmOnlyClick)
                    State->PalmClicksSuppressed++;
                else
                    State->PhysicalButtonHeld = 1U;
            }
        } else {
            State->PhysicalButtonHeld = 0U;
        }
    }

    if (State->HostButtonOverride) {
        if (State->ButtonEnabled && !State->ButtonDisabled)
            PrecisionReport[49] = State->HostButtonDown ? 1U : 0U;
    } else if (State->ButtonEnabled && !State->ButtonDisabled) {
        PrecisionReport[49] = State->PhysicalButtonHeld;
    }
    if (tapTriggered && State->ButtonEnabled && !State->ButtonDisabled) {
        PrecisionReport[49] = 1U;
        State->TapReleasePending = 1U;
    }

    for (index = 0U; index < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; index++) {
        if (State->Slots[index].Active && !slotAssigned[index])
            memset(&State->Slots[index], 0, sizeof(State->Slots[index]));
    }
    return AppleTrackpadPrecisionSuccess;
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionTranslate(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint16_t ScanTime100us,
    uint8_t PrecisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH]
    )
{
    return AppleTrackpadPrecisionTranslateLayout(
        State, AppleReport, AppleReportLength, ScanTime100us, 0ULL, 0,
        PrecisionReport, APPLE_TRACKPAD_SPI_REPORT_ID,
        APPLE_TRACKPAD_SPI_HEADER_LENGTH,
        APPLE_TRACKPAD_SPI_FINGER_COUNT_OFFSET,
        APPLE_TRACKPAD_SPI_BUTTONS_OFFSET,
        APPLE_TRACKPAD_SPI_FIRST_FINGER_OFFSET);
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionTranslateMtpAtTime(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint16_t ScanTime100us,
    uint64_t NowMs,
    uint8_t PrecisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH]
    )
{
    const uint8_t *frame = AppleReport;
    size_t frameLength = AppleReportLength;

    if (AppleReport != NULL &&
        AppleReportLength >= 1U + APPLE_TRACKPAD_MTP_HEADER_LENGTH &&
        AppleReport[0] == APPLE_TRACKPAD_MTP_REPORT_ID &&
        (AppleReportLength - 1U - APPLE_TRACKPAD_MTP_HEADER_LENGTH) %
            APPLE_TRACKPAD_FINGER_LENGTH == 0U) {
        frame++;
        frameLength--;
    }
    return AppleTrackpadPrecisionTranslateLayout(
        State, frame, frameLength, ScanTime100us, NowMs, 1, PrecisionReport,
        0U, APPLE_TRACKPAD_MTP_HEADER_LENGTH,
        APPLE_TRACKPAD_MTP_FINGER_COUNT_OFFSET,
        APPLE_TRACKPAD_MTP_BUTTONS_OFFSET,
        APPLE_TRACKPAD_MTP_FIRST_FINGER_OFFSET);
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionTranslateMtp(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint16_t ScanTime100us,
    uint8_t PrecisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH]
    )
{
    return AppleTrackpadPrecisionTranslateMtpAtTime(
        State, AppleReport, AppleReportLength, ScanTime100us, 0ULL,
        PrecisionReport);
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionGetFeature(
    const APPLE_TRACKPAD_PRECISION_STATE *State,
    uint8_t ReportId,
    uint8_t *Report,
    size_t ReportCapacity,
    size_t *ReportLength
    )
{
    size_t required;

    if (ReportLength == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    *ReportLength = 0U;
    if (State == NULL || Report == NULL)
        return AppleTrackpadPrecisionInvalidArgument;

    if (ReportId == APPLE_TRACKPAD_PRECISION_CERT_REPORT_ID) {
        required = 257U;
    } else if (ReportId == APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID) {
        required = 3U;
    } else if (ReportId == APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID ||
               ReportId == APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID) {
        required = 2U;
    } else if (State->HapticsEnabled &&
               (ReportId == APPLE_TRACKPAD_PRECISION_THRESHOLD_REPORT_ID ||
                ReportId == APPLE_TRACKPAD_HAPTIC_INTENSITY_REPORT_ID)) {
        required = 2U;
    } else if (State->HapticsEnabled &&
               ReportId == APPLE_TRACKPAD_HAPTIC_WAVEFORMS_REPORT_ID) {
        required = 16U;
    } else {
        return AppleTrackpadPrecisionUnsupportedReport;
    }
    if (ReportCapacity < required)
        return AppleTrackpadPrecisionBufferTooSmall;
    memset(Report, 0, required);
    Report[0] = ReportId;
    if (ReportId == APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID) {
        Report[1] = APPLE_TRACKPAD_PRECISION_MAX_CONTACTS;
        Report[2] = State->HapticsEnabled ? 1U : 0U;
    } else if (ReportId == APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID) {
        Report[1] = State->InputMode;
    } else if (ReportId == APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID) {
        Report[1] = (uint8_t)(State->SurfaceEnabled |
                              (State->ButtonEnabled << 1));
    } else if (ReportId == APPLE_TRACKPAD_PRECISION_THRESHOLD_REPORT_ID) {
        Report[1] = State->HapticClickLevel;
    } else if (ReportId == APPLE_TRACKPAD_HAPTIC_INTENSITY_REPORT_ID) {
        Report[1] = State->HapticIntensity;
    } else if (ReportId == APPLE_TRACKPAD_HAPTIC_WAVEFORMS_REPORT_ID) {
        /* Ordinals 3..7: CLICK(0x1003), BUZZ(0x1004), RUMBLE(0x1005),
         * PRESS(0x1006), RELEASE(0x1007); durations 20 ms each. */
        static const uint8_t kWaveforms[15] = {
            0x03U, 0x10U, 0x04U, 0x10U, 0x05U, 0x10U,
            0x06U, 0x10U, 0x07U, 0x10U,
            20U, 20U, 20U, 20U, 20U
        };
        memcpy(Report + 1U, kWaveforms, sizeof(kWaveforms));
    } else {
        memcpy(Report + 1, AppleTrackpadPrecisionDefaultCertification,
               sizeof(AppleTrackpadPrecisionDefaultCertification));
    }
    *ReportLength = required;
    return AppleTrackpadPrecisionSuccess;
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionSetFeature(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    uint8_t ReportId,
    const uint8_t *Report,
    size_t ReportLength
    )
{
    if (State == NULL || Report == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    if (ReportLength < 2 || Report[0] != ReportId)
        return AppleTrackpadPrecisionInvalidReport;
    if (ReportId == APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID) {
        uint8_t inputMode = Report[1] == 3U ? 3U : 0U;

        if (inputMode != State->InputMode) {
            memset(State->Slots, 0, sizeof(State->Slots));
            memset(State->PalmLatchedBitmap, 0,
                   sizeof(State->PalmLatchedBitmap));
            memset(State->PalmClassedBitmap, 0,
                   sizeof(State->PalmClassedBitmap));
            memset(State->ConfidentSeenBitmap, 0,
                   sizeof(State->ConfidentSeenBitmap));
            State->PhysicalButtonHeld = 0U;
        }
        State->InputMode = inputMode;
    } else if (ReportId == APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID) {
        State->SurfaceEnabled = Report[1] & 1U;
        State->ButtonEnabled = (Report[1] >> 1) & 1U;
    } else if (State->HapticsEnabled &&
               ReportId == APPLE_TRACKPAD_PRECISION_THRESHOLD_REPORT_ID) {
        if (Report[1] < 1U || Report[1] > 3U)
            return AppleTrackpadPrecisionInvalidReport;
        State->HapticClickLevel = Report[1];
        State->HapticsSettingsDirty = 1U;
    } else if (State->HapticsEnabled &&
               ReportId == APPLE_TRACKPAD_HAPTIC_INTENSITY_REPORT_ID) {
        if (Report[1] > 100U)
            return AppleTrackpadPrecisionInvalidReport;
        State->HapticIntensity = Report[1];
        State->HapticsSettingsDirty = 1U;
    } else {
        return AppleTrackpadPrecisionUnsupportedReport;
    }
    return AppleTrackpadPrecisionSuccess;
}
