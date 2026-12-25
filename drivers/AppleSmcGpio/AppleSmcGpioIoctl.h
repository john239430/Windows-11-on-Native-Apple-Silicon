/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * Read-only diagnostic surface of the AppleSmcGpio miniport, reachable
 * through GpioClx's IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION on the
 * controller device (CLIENT_ControllerSpecificFunction).
 *
 * This exists because only one ACPI device (\_SB.SMCG, ACPI\NTAS0052) is
 * published for the SMC hardware, so Stage-1 "prove reads before any
 * write" validation must be reachable through the miniport that owns it.
 * It started read-only (READ_KEY, GET_KEY_INFO, GET_STATUS); the writable
 * functions added since are listed below.  The only pins it can drive are the
 * board's multitouch reset lines (SET_MTP_RESET); every other pin write stays
 * CLIENT_WriteGpioPinsUsingMask, driven by GpioIo connection I/O.
 *
 * IT IS ALSO THE BATTERY DRIVER'S TRANSPORT.  AppleSmcBattery.sys lives on
 * its own devnode (\_SB.BAT0, ACPI\NTAS0053) and therefore cannot reach this
 * miniport through KMDF QueryInterface, which travels down a stack and not
 * across.  It opens GUID_DEVINTERFACE_APPLE_SMC -- exposed by whichever
 * driver owns the mailbox -- and sends the functions below.  That is
 * deliberate: the SMC ASC block has exactly one owner, and a second RTKit
 * client on the same mailbox would corrupt both.
 */

#define APPLE_SMCGPIO_DIAG_VERSION 3u
/* Version 2 (READ_KEY/GET_KEY_INFO/GET_STATUS, the smaller input struct)
 * remains accepted forever: the deployed battery miniport speaks it. */
#define APPLE_SMCGPIO_DIAG_VERSION_MIN 2u

#define APPLE_SMCGPIO_DIAG_GET_STATUS 1u
#define APPLE_SMCGPIO_DIAG_READ_KEY 2u
/*
 * Added at version 2 for the battery miniport.  Its decoder refuses any
 * payload whose width is not the one that key has always had, so the caller
 * must learn the width from the firmware rather than invent it: a key whose
 * size changed is a key whose meaning we no longer know.
 */
#define APPLE_SMCGPIO_DIAG_GET_KEY_INFO 3u
/*
 * Added at version 3: fan control.  The ONLY writable objects on this
 * surface are the fan target/mode keys of fans the firmware itself
 * enumerates (F<n>Tg flt, F<n>Md ui8, n < FNum); the target is clamped into
 * the firmware's own [F<n>Mn, F<n>Mx] envelope, read live per call.  Pin
 * writes remain exclusively GpioIo connection I/O, and no general WRITE_KEY
 * exists here -- a caller cannot name an arbitrary key to write.
 *
 * SET_FAN_TARGET forces the fan (F<n>Md = 1) to TargetRpmBits (an IEEE-754
 * float32 bit pattern, RPM).  SET_FAN_AUTO returns the fan to the SMC's
 * autonomous curve (F<n>Md = 0), which is also the power-on default; the
 * driver never touches fan keys unless commanded.
 */
#define APPLE_SMCGPIO_DIAG_SET_FAN_TARGET 4u
#define APPLE_SMCGPIO_DIAG_SET_FAN_AUTO 5u
/*
 * Added at version 3: walk the SMC key directory so a monitor can enumerate
 * every sensor the firmware publishes rather than probing a fixed list. Read
 * the total count from key "#KEY" (a ui32), then GET_KEY_BY_INDEX for i in
 * [0,count): the four-character key name is returned in out.Data[0..3] with
 * out.Size = 4. Strictly read-only, like the other query functions.
 */
#define APPLE_SMCGPIO_DIAG_GET_KEY_BY_INDEX 6u
/*
 * Added at version 3: battery charge limiting.  The desired charge-limit
 * percent (0..100) rides in the Size field -- no new input field, so the v2
 * 16-byte input struct already carries it -- where 0 (or 100) means "no limit
 * / charge to full".  The driver maps that percent onto the REAL Apple SMC
 * charge-control keys the firmware exposes (CHWA, a modern one-byte flag; or
 * CHLS, a legacy two-byte u16) and applies it fail-closed: the keys are
 * enumerated and width-checked via GET_KEY_INFO first, and a single bounded
 * WRITE_KEY is issued only on this explicit command -- never on start, never
 * in a loop.  See AppleSmcGpioCore.h for the percent->value mapping and its
 * Linux macsmc-power.c provenance.  If this SoC exposes neither key the
 * function fails with STATUS_NOT_SUPPORTED.
 *
 * Output: the APPLIED (effective) end threshold the SMC will enforce is
 * echoed as a UINT32 in out.Data[0..3] with out.Size = 4.  For CHWA this is
 * 80 (limited) or 100 (no limit) -- the firmware has no finer control -- so it
 * may differ from the requested percent; the app should reflect the echoed
 * value, not its request.
 */
#define APPLE_SMCGPIO_DIAG_SET_CHARGE_LIMIT 7u
/*
 * Added at version 3 (driver 0.7.5.0): drive the multitouch reset line.
 * Key[0] = 0 asserts, 1 releases (the line is active-low).  The line is the
 * pin the board publishes in the SMCG _DSD as "ntasp,smc-gpio-pin-afe-reset"
 * (since 0.7.6.0; allow-listed pins only); the caller cannot name a pin, and
 * without that property the function fails with STATUS_NOT_SUPPORTED.  AppleMtpHid uses it when GpioClx refuses its GpioIo
 * connection, to hold the AFE in reset through the trackpad firmware upload.
 */
#define APPLE_SMCGPIO_DIAG_SET_MTP_RESET 8u
/*
 * Added at version 3 (driver 0.7.9.0): control board DP-to-HDMI converter
 * power rails (function-dp2hdmi_pwr_en and function-hdmi_pwr_en discovered
 * exclusively from live ADT /arm-io/dp2hdmi-gpio0; caller cannot name keys).
 *   Key[0] == 1: query prior HDMI +5 V latch, then enable PCON + HDMI +5 V;
 *                returns out.Size = 8 with u32 hdmi5vWasOn at Data[0..3] and
 *                raw prior latch u32 at Data[4..7].
 *   Key[0] == 0: disable HDMI +5 V and PCON power.
 *   Key[0] == 2: read-only query of HDMI +5 V latch into Data[0..7].
 * Fails with STATUS_NOT_SUPPORTED on boards without /arm-io/dp2hdmi-gpio0.
 */
#define APPLE_SMCGPIO_DIAG_SET_DP2HDMI_POWER 9u

typedef struct _APPLE_SMCGPIO_DIAG_IN {
    UINT32 Version;  /* APPLE_SMCGPIO_DIAG_VERSION (2 accepted for v2 fns) */
    UINT32 Function; /* APPLE_SMCGPIO_DIAG_* */
    UCHAR Key[4];    /* READ_KEY and GET_KEY_INFO only */
    UINT32 Size;     /* READ_KEY: 1..32; SET_CHARGE_LIMIT: percent 0..100 */
    /* Version 3 fields; v2 callers send the struct without them. */
    UINT32 FanIndex;      /* SET_FAN_* only, < firmware FNum */
    UINT32 TargetRpmBits; /* SET_FAN_TARGET only, float32 RPM bit pattern */
} APPLE_SMCGPIO_DIAG_IN, *PAPPLE_SMCGPIO_DIAG_IN;

/* Size of the version-2 input struct (through Size), for compatibility. */
#define APPLE_SMCGPIO_DIAG_IN_V2_SIZE 16u

#define APPLE_SMCGPIO_DIAG_MAX_READ 32u

typedef struct _APPLE_SMCGPIO_DIAG_OUT {
    UINT32 SessionUp;
    UINT32 Crashed;
    UINT64 ShmemAddress;
    UINT32 NotificationCount;
    UINT32 LastResultCode;
    UINT64 ConnectedMask;
    UINT32 Size;                              /* READ_KEY only */
    UCHAR Data[APPLE_SMCGPIO_DIAG_MAX_READ];  /* READ_KEY only */
    /* GET_KEY_INFO only: the firmware's own width and type for the key. */
    UINT32 KeySize;
    UCHAR KeyTypeCode[4];                     /* four ASCII, e.g. "ui16" */
    UINT32 KeyFlags;
} APPLE_SMCGPIO_DIAG_OUT, *PAPPLE_SMCGPIO_DIAG_OUT;
