/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef NTASI_APPLE_SMC_BUTTONS_CORE_H
#define NTASI_APPLE_SMC_BUTTONS_CORE_H

/*
 * AppleSmcButtons decode core -- the host-testable half of the J414s power /
 * lid button path.  No MMIO, no WDK, no allocation: this file only turns SMC
 * event/key words into button decisions, and it is the part every correctness
 * claim about the driver is pinned to.
 *
 * ==========================================================================
 * WHERE THE POWER BUTTON EVENT COMES FROM (the whole point of this driver)
 * ==========================================================================
 * On an Apple Silicon MacBook the power button is NOT an ACPI fixed-feature
 * button and NOT a wired GPIO line ACPI can see.  It is the Touch ID key, and
 * the SMC (System Management Controller, an RTKit coprocessor) reports it to
 * the AP as an RTKit *notification* on its command endpoint.  There is no PM1
 * event block (the platform is ACPI hardware-reduced) and no GPE, so the AML
 * namespace can never observe the press; only the driver that owns the SMC
 * mailbox can.  Everything here is transcribed from the Asahi reference:
 *
 *   drivers/input/misc/macsmc-input.c (linux-asahi, GPL-2.0/MIT):
 *       #define SMC_EV_BTN 0x7201      // button event class
 *       #define SMC_EV_LID 0x7203      // lid event class
 *       #define BTN_POWER            0x01  // chassis power button (Mac mini)
 *       #define BTN_TOUCHID          0x06  // Touch ID / power on MacBooks  <-- J414s
 *       #define BTN_POWER_HELD_SHORT 0xfe  // brief hold; ignored
 *       #define BTN_POWER_HELD_LONG  0x00  // long hold; ~4s before SMC forces off
 *       type   = event >> 16;             // 0x7201 / 0x7203
 *       button = (event >> 8) & 0xff;     // BTN_* (button events)
 *       state  = event & 0xff;            // 1 = down, 0 = up (button events)
 *       lid    = (event >> 8) & 0xff;     // 1 = open, 0 = closed (lid events)
 *
 * The 32-bit `event` word is exactly the SMC notification VALUE field
 * (SMC_RESULT_VALUE = bits 63:32 of the mailbox word), which the transport
 * owner exposes as `last_notification` -- see drivers/AppleSmc.
 *
 *   drivers/mfd/macsmc.c: notifications are gated behind writing the "NTAP"
 *       flag key true; until that is done the SMC sends no button events.
 *   macsmc-input.c probe(): the power button is detected by the presence of
 *       key "bHLD" (u32; bit 0 = currently down) and lid by key "MSLD" (u8).
 *
 * This core therefore supports two independent ways to observe a press, and
 * the driver uses whichever the transport can serve:
 *   (1) the NOTIFICATION path -- decode a 0x7201/0x7203 event word; and
 *   (2) the POLL path -- read the "bHLD" u32 key and edge-detect bit 0, which
 *       also works before/without NTAP and is authoritative for current state.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- SMC event classes and button codes (macsmc-input.c) ----------------- */

#define NTASI_SMCBTN_EV_BTN        0x7201u
#define NTASI_SMCBTN_EV_LID        0x7203u

#define NTASI_SMCBTN_BTN_POWER            0x01u
#define NTASI_SMCBTN_BTN_TOUCHID          0x06u
#define NTASI_SMCBTN_BTN_POWER_HELD_SHORT 0xfeu
#define NTASI_SMCBTN_BTN_POWER_HELD_LONG  0x00u

/* -- SMC keys (big-endian FourCC, one char per byte) --------------------- */

/* "bHLD" u32: bit 0 == power button currently held down. */
#define NTASI_SMCBTN_KEY_POWER  { 'b', 'H', 'L', 'D' }
#define NTASI_SMCBTN_KEY_POWER_SIZE 4u
/* "MSLD" u8: non-zero == lid closed, 0 == lid open (macsmc-input.c reports it
 * straight as SW_LID, where 1 means closed). */
#define NTASI_SMCBTN_KEY_LID    { 'M', 'S', 'L', 'D' }
#define NTASI_SMCBTN_KEY_LID_SIZE 1u

/* -- field extractors ---------------------------------------------------- */

static inline uint16_t ntasi_smcbtn_event_type(uint32_t event)
{
    return (uint16_t)(event >> 16);
}
static inline uint8_t ntasi_smcbtn_event_button(uint32_t event)
{
    return (uint8_t)((event >> 8) & 0xffu);
}
static inline uint8_t ntasi_smcbtn_event_state(uint32_t event)
{
    return (uint8_t)(event & 0xffu);
}
static inline uint8_t ntasi_smcbtn_event_lid_state(uint32_t event)
{
    return (uint8_t)((event >> 8) & 0xffu);
}

/* -- classified event ---------------------------------------------------- */

enum ntasi_smcbtn_action {
    /* Not a button/lid event this driver cares about (e.g. a battery or
     * thermal notification meant for another client). */
    NTASI_SMCBTN_ACTION_NONE = 0,
    /* Power (or Touch ID) button pressed down. */
    NTASI_SMCBTN_ACTION_POWER_DOWN,
    /* Power button released. */
    NTASI_SMCBTN_ACTION_POWER_UP,
    /* Long hold: the SMC will force power off shortly; the OS should begin an
     * orderly shutdown so caches flush first. */
    NTASI_SMCBTN_ACTION_POWER_HELD_LONG,
    /* Lid opened / closed. */
    NTASI_SMCBTN_ACTION_LID_OPEN,
    NTASI_SMCBTN_ACTION_LID_CLOSE,
    /* A 0x7201/0x7203 event whose button/subcode is not one we model. */
    NTASI_SMCBTN_ACTION_UNKNOWN,
};

/*
 * Classify one raw SMC notification VALUE word.  BTN_POWER_HELD_SHORT (0xfe)
 * is deliberately mapped to NONE: macOS/Asahi both ignore the brief-hold
 * event, and reporting it would double-fire the OS power-button policy.
 */
enum ntasi_smcbtn_action ntasi_smcbtn_classify_event(uint32_t event);

/* True iff `event` is a power-button DOWN edge (the OS-actionable press). */
bool ntasi_smcbtn_event_is_power_press(uint32_t event);

/* -- poll path: bHLD edge detection -------------------------------------- */

/* bit 0 of the "bHLD" u32 == power button currently down. */
static inline bool ntasi_smcbtn_bhld_is_down(uint32_t bhld)
{
    return (bhld & 1u) != 0u;
}

/*
 * Edge detector for the poll path.  Seeded `unknown` so the first observation
 * establishes a baseline without synthesising a phantom press (a machine that
 * boots with the button already held must not immediately sleep).
 */
struct ntasi_smcbtn_edge {
    bool have_last;
    bool last_down;
};

static inline void ntasi_smcbtn_edge_init(struct ntasi_smcbtn_edge *e)
{
    e->have_last = false;
    e->last_down = false;
}

/*
 * Feed the current pressed state; returns the edge that just occurred:
 * POWER_DOWN on a low->high transition, POWER_UP on high->low, NONE otherwise
 * (including the very first sample, which only seeds the baseline).
 */
enum ntasi_smcbtn_action ntasi_smcbtn_edge_update(struct ntasi_smcbtn_edge *e,
                                                  bool down);

/* -- lid switch for Windows (GUID_DEVICE_LID) ----------------------------- */

/*
 * Windows' lid protocol (poclass.h): IOCTL_GET_SYS_BUTTON_CAPS answers
 * SYS_BUTTON_LID, every IOCTL_GET_SYS_BUTTON_EVENT completes with
 * SYS_BUTTON_LID plus the state bits below, and IOCTL_QUERY_LID answers a
 * BOOLEAN (TRUE = open).  The values are restated here so this file stays
 * free of WDK headers; AppleSmcButtons.c checks them against poclass.h.
 */
#define NTASI_SMCBTN_SYS_BUTTON_LID         0x00000004u
#define NTASI_SMCBTN_SYS_BUTTON_LID_OPEN    0x00010000u
#define NTASI_SMCBTN_SYS_BUTTON_LID_CLOSED  0x00020000u
#define NTASI_SMCBTN_SYS_BUTTON_LID_INITIAL 0x00040000u
#define NTASI_SMCBTN_SYS_BUTTON_LID_CHANGED 0x00080000u

/* Consecutive closed MSLD reads before Windows hears "closed". */
#define NTASI_SMCBTN_LID_CLOSED_READS 2u

/*
 * What Windows has been told about the lid.  A close makes Windows sleep, so a
 * wrong reading must fail towards "open":
 *  - nothing is reported closed until MSLD has read open at least once in this
 *    boot (a machine that starts with the lid shut, or a sensor whose polarity
 *    is wrong, never sleeps on its own);
 *  - a close needs NTASI_SMCBTN_LID_CLOSED_READS reads in a row;
 *  - until the first report, IOCTL_QUERY_LID answers open.
 */
struct ntasi_smcbtn_lid {
    bool seen_open;
    bool reported;
    bool reported_closed;
    uint32_t closed_reads;
};

void ntasi_smcbtn_lid_init(struct ntasi_smcbtn_lid *l);

/*
 * Feed one MSLD read (true = closed).  Returns the event word to hand Windows,
 * or 0 when there is nothing new to report.
 */
uint32_t ntasi_smcbtn_lid_update(struct ntasi_smcbtn_lid *l, bool closed);

/* The answer for IOCTL_QUERY_LID: true = open. */
bool ntasi_smcbtn_lid_reported_open(const struct ntasi_smcbtn_lid *l);

#endif /* NTASI_APPLE_SMC_BUTTONS_CORE_H */
