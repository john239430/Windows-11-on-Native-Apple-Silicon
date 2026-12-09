/* SPDX-License-Identifier: MIT */
/*
 * m6in_core: the pure part of m6input.sys (no kernel calls), host-testable.
 * Report descriptor and report packing (docs/DEVICE.md), report checks
 * for the MMIO window, LED output parsing, a small report ring and the QEMU
 * self-test script (docs/IMAGE.md).
 * Written from the HID 1.11 specification and the HID Usage Tables.
 */
#ifndef M6IN_CORE_H
#define M6IN_CORE_H

#include <stddef.h>
#include <stdint.h>

#define M6IN_RID_KBD 0x01
#define M6IN_RID_ABS 0x02
#define M6IN_RID_REL 0x03
#define M6IN_RID_CONSUMER 0x04
#define M6IN_RID_PTP 0x05
#define M6IN_RID_PTP_CAPS 0x06
#define M6IN_RID_PTP_CERT 0x07
#define M6IN_RID_PTP_MODE 0x08
#define M6IN_RID_PTP_SELECT 0x09
#define M6IN_RID_PTP_THRESHOLD 0x0A
#define M6IN_RID_HAPTIC_INTENSITY 0x41
#define M6IN_RID_HAPTIC_WAVEFORMS 0x42
#define M6IN_RID_HAPTIC_TRIGGER 0x43
#define M6IN_RID_MTP_SETTINGS 0x50
#define M6IN_RID_MTP_TEST_HAPTIC 0x51

#define M6IN_KBD_IN_LEN 22 /* id + modifiers + 160-bit bitmap (usages 0x00..0x9F) */
#define M6IN_KBD_OUT_LEN 2 /* id + 5 LED bits */
#define M6IN_PTR_LEN 8 /* id + buttons + x16 + y16 + wheel + pan */
#define M6IN_CONSUMER_LEN 3 /* id + 16-bit usage */
#define M6IN_PTP_IN_LEN 50 /* id + 5*9B contacts + scanTime16 + count8 + button8 */
#define M6IN_PTP_CAPS_LEN 3 /* id + maxContacts + padType */
#define M6IN_PTP_CERT_BLOB_LEN 256
#define M6IN_PTP_CERT_LEN (1 + M6IN_PTP_CERT_BLOB_LEN)
#define M6IN_PTP_MODE_LEN 2 /* id + mode */
#define M6IN_PTP_SELECT_LEN 2 /* id + surface|button<<1 */
#define M6IN_PTP_THRESHOLD_LEN 2 /* id + clickLevel(1..3) */
#define M6IN_HAPTIC_INTENSITY_LEN 2 /* id + intensity(0..100) */
#define M6IN_HAPTIC_WAVEFORMS_LEN 16 /* id + 5*u16 waveforms + 5*u8 durations */
#define M6IN_HAPTIC_TRIGGER_LEN 8 /* id + ordinal + intensity + repeat + retrigger16 + cutoff16 */
#define M6IN_MTP_SETTINGS_PAYLOAD_LEN 84 /* sizeof(APPLE_MTP_SETTINGS): 21 * uint32_t */
#define M6IN_MTP_SETTINGS_LEN (1 + M6IN_MTP_SETTINGS_PAYLOAD_LEN)
#define M6IN_MTP_TEST_HAPTIC_PAYLOAD_LEN 12 /* sizeof(APPLE_MTP_TEST_HAPTIC_REQ): 3 * uint32_t */
#define M6IN_MTP_TEST_HAPTIC_LEN (1 + M6IN_MTP_TEST_HAPTIC_PAYLOAD_LEN)
#define M6IN_MAX_REPORT 64
#define M6IN_MAX_DESCRIPTOR 1024
#define M6IN_KBD_BITMAP_USAGES 160

#define M6IN_PTP_MAX_CONTACTS 5
#define M6IN_PTP_FALLBACK_PHYS_X 522u /* 5.22 in (hundredths of an inch) */
#define M6IN_PTP_FALLBACK_PHYS_Y 319u /* 3.19 in (hundredths of an inch) */

#define M6IN_MTP_SETTINGS_VERSION 1u
#define M6IN_MTP_SET_FLAG_PREVIEW_CLICK (1u << 0)

/* Binary-compatible with APPLE_MTP_SETTINGS in include/AppleMtpHidIoctl.h. */
struct m6in_mtp_settings {
	uint32_t Version;
	uint32_t Flags;
	uint32_t HapticEnabled;
	uint32_t HapticIntensity;
	uint32_t ClickLevel;
	uint32_t SilentClick;
	uint32_t ForceClickEnabled;
	uint32_t TapToClick;
	uint32_t PalmRejectionEnabled;
	uint32_t PalmTypingDelayMs;
	uint32_t PalmEdgeZonePercent;
	uint32_t FnMode;
	uint32_t ActuatorReady;
	uint32_t HostHapticActive;
	uint32_t FactoryPressStrength;
	uint32_t FactoryReleaseStrength;
	uint32_t SensorWidthHundredthsMm;
	uint32_t SensorHeightHundredthsMm;
	uint32_t PalmRejectionsTotal;
	uint32_t HapticClicksPlayed;
	uint32_t DeepClicksPlayed;
};
_Static_assert(sizeof(struct m6in_mtp_settings) == M6IN_MTP_SETTINGS_PAYLOAD_LEN,
	       "m6in_mtp_settings must match APPLE_MTP_SETTINGS");

/* Binary-compatible with APPLE_MTP_TEST_HAPTIC_REQ in include/AppleMtpHidIoctl.h. */
struct m6in_mtp_test_haptic_req {
	uint32_t Version;
	uint32_t Kind;
	uint32_t Intensity;
};
_Static_assert(sizeof(struct m6in_mtp_test_haptic_req) == M6IN_MTP_TEST_HAPTIC_PAYLOAD_LEN,
	       "m6in_mtp_test_haptic_req must match APPLE_MTP_TEST_HAPTIC_REQ");

#define M6IN_LED_NUM 0x01
#define M6IN_LED_CAPS 0x02
#define M6IN_LED_SCROLL 0x04

#define M6IN_VID 0x1209 /* pid.codes test VID: imitates no vendor */
#define M6IN_PID 0x0001
#define M6IN_VERSION_BCD 0x0100

extern const uint8_t m6in_report_descriptor[];
extern const uint16_t m6in_report_descriptor_len;

/* Build full HID report descriptor (base 4 TLCs + optional PTP/Haptics/Vendor TLCs).
 * Returns total byte length written, or 0 if cap is too small or out is NULL. */
size_t m6in_build_descriptor(uint8_t *out, size_t cap, int ptp_enabled, int haptics_enabled,
			     uint32_t width_001mm, uint32_t height_001mm);

/* Default 256-byte Microsoft PTPHQA certification blob for Report ID 0x07. */
const uint8_t *m6in_ptp_cert_blob(void);

/* Build the 16-byte Haptic Waveform/Duration List feature report (ID 0x42). */
size_t m6in_build_haptic_waveforms(uint8_t out[M6IN_HAPTIC_WAVEFORMS_LEN]);

/* Report packing. Each returns the report length including the ID byte. */
size_t m6in_kbd_report(uint8_t out[M6IN_KBD_IN_LEN], uint8_t modifiers, const uint8_t *usages, size_t n);
size_t m6in_abs_report(uint8_t out[M6IN_PTR_LEN], uint8_t buttons, uint16_t x, uint16_t y, int8_t wheel,
		       int8_t pan);
size_t m6in_rel_report(uint8_t out[M6IN_PTR_LEN], uint8_t buttons, int16_t dx, int16_t dy, int8_t wheel,
		       int8_t pan);
size_t m6in_consumer_report(uint8_t out[M6IN_CONSUMER_LEN], uint16_t usage);

/* The input-report length the descriptor defines for an ID, 0 if none. */
size_t m6in_input_len(uint8_t report_id);

/* MMIO page helpers (m6in_regs.h). */
int m6in_page_ok(uint32_t id, uint32_t version);
/* REPORT_LEN register -> 1 if (len, id) is a report this descriptor defines. */
int m6in_report_len_ok(uint32_t report_len_reg, uint8_t *len, uint8_t *id);
/* Pack bytes into little-endian 32-bit words for OUT_DATA; returns word count. */
unsigned m6in_pack_words(const uint8_t *buf, size_t len, uint32_t words[M6IN_MAX_REPORT / 4]);

/* Keyboard LED output report -> LED bits, or -1 if not a keyboard output report.
 * Accepts the ID-prefixed form (buf[0] == 1) and the bare one-byte form. */
int m6in_led_from_output(uint8_t report_id, const uint8_t *buf, size_t len);

/* Small single-producer ring of reports (self-test source). Caller locks. */
#define M6IN_SWQ_DEPTH 32
struct m6in_swq {
	uint8_t len[M6IN_SWQ_DEPTH];
	uint8_t data[M6IN_SWQ_DEPTH][M6IN_MAX_REPORT];
	uint32_t head, tail, dropped;
};
void m6in_swq_init(struct m6in_swq *q);
int m6in_swq_push(struct m6in_swq *q, const uint8_t *r, size_t len); /* 0 = dropped */
size_t m6in_swq_pop(struct m6in_swq *q, uint8_t *out, size_t cap); /* 0 = empty */
uint32_t m6in_swq_count(const struct m6in_swq *q);

/*
 * Self-test script for QEMU (no MMIO): one step per 50 ms tick, a 4 s cycle:
 * the absolute pointer visits four corners of a square, a relative nudge
 * right and back, Caps Lock pressed and released twice (on, then off, so
 * kbdhid sends two LED output reports per cycle), and a Shift tap.
 * Stops after max_cycles cycles. Returns the number of reports written
 * (0..M6IN_SELFTEST_MAX_PER_STEP).
 */
#define M6IN_SELFTEST_TICK_MS 50
#define M6IN_SELFTEST_CYCLE_TICKS 80
#define M6IN_SELFTEST_MAX_PER_STEP 1
struct m6in_selftest {
	uint32_t tick; /* within the cycle */
	uint32_t cycles; /* completed cycles */
	uint32_t max_cycles;
	uint32_t reports; /* emitted in total */
};
void m6in_selftest_init(struct m6in_selftest *st, uint32_t max_cycles);
unsigned m6in_selftest_step(struct m6in_selftest *st, uint8_t out[M6IN_MAX_REPORT], size_t *len);
/* Caps Lock presses the script makes per cycle (each toggles the LED). */
#define M6IN_SELFTEST_CAPS_PER_CYCLE 2

#endif
