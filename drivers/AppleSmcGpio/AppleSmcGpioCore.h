/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SMC_GPIO_CORE_H
#define NTASI_APPLE_SMC_GPIO_CORE_H

/*
 * SMC GPIO pin/key policy core, host-testable seam.
 *
 * Models exactly the write path of the Asahi Linux SMC GPIO driver,
 * drivers/gpio/gpio-macsmc.c at linux-asahi commit
 * 030248d39b401c94695c9f7df2fed630d35120cd:
 *
 *  - the pin namespace is 64 entries (MAX_GPIO, gpio-macsmc.c:17;
 *    gc.ngpio = MAX_GPIO, :279);
 *  - SMC pin `n` maps to key base | ASCII-hex(n): macsmc_gpio_key()
 *    (:92-95) is `base_key | hex_asc_hi(offset) << 8 | hex_asc_lo(offset)`
 *    with lowercase hex digits, and the base key for "apple,smc-gpio"
 *    (:296) is _SMC_KEY("gP\0\0") (:254, :287) -- so pin 25 = "gP19" and
 *    pin 26 = "gP1a". (An "apple,smc-low-gpio" variant with base "gp"
 *    exists at :291/:300; the J414s smc_gpio node is plain apple,smc-gpio,
 *    t602x-die0.dtsi:337-341, so this core implements only the "gP" base
 *    and any other namespace must be refused, not remapped.);
 *  - an output write is smc_write_u32(key, CMD_OUTPUT | value) with
 *    CMD_OUTPUT = 1 << 24 and value 0/1 (macsmc_gpio_set, :187-198;
 *    CMD_OUTPUT, :30).
 *
 * Policy, deliberately stricter than the Linux chip driver:
 *
 *  - Only the two published reset pins are servable. J414s uses other SMC
 *    GPIOs for unrelated power rails -- pin 22 is a PCIe port pwren
 *    (t602x-j414-j416.dtsi:101) -- and driving one by accident would cut
 *    power to live hardware. The consumer contract only ever publishes
 *    GpioIo connections for pin 25 (afe-reset) and pin 26 (stm-reset)
 *    (t602x-j414-j416.dtsi:125-126), so everything else is refused.
 *  - The algorithmic map can be cross-checked against a live-ADT
 *    function-* property key; a disagreement refuses the pin rather than
 *    trusting either source (drivers/AppleSmcGpio/README.md).
 *
 * No MMIO/UEFI/WDK dependencies: the KMDF miniport supplies the SMC write
 * itself.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* gpio-macsmc.c:17 (MAX_GPIO), :279 (gc.ngpio = MAX_GPIO). */
#define NTASI_SMCGPIO_TOTAL_PINS 64u

/* gpio-macsmc.c:30. */
#define NTASI_SMCGPIO_CMD_OUTPUT (UINT32_C(1) << 24)

/* t602x-j414-j416.dtsi:125-126 (J414s) and t8142-j813-j815.dtsi:285
 * (T8142 afe-reset; T8142 has no published stm-reset consumer). */
#define NTASI_SMCGPIO_PIN_AFE_RESET 25u
#define NTASI_SMCGPIO_PIN_STM_RESET 26u
#define NTASI_SMCGPIO_PIN_T8142_AFE_RESET 28u

#define NTASI_SMCGPIO_ALLOWED_MASK \
    ((UINT64_C(1) << NTASI_SMCGPIO_PIN_AFE_RESET) | \
     (UINT64_C(1) << NTASI_SMCGPIO_PIN_STM_RESET) | \
     (UINT64_C(1) << NTASI_SMCGPIO_PIN_T8142_AFE_RESET))

enum ntasi_smcgpio_result {
    NTASI_SMCGPIO_OK = 0,
    NTASI_SMCGPIO_ERR_ARGUMENT = -1,
    NTASI_SMCGPIO_ERR_REFUSED = -2,
};

/* pin < NTASI_SMCGPIO_TOTAL_PINS. */
bool ntasi_smcgpio_pin_valid(uint32_t pin);

/* pin is one of the two published reset pins. */
bool ntasi_smcgpio_pin_allowed(uint32_t pin);

/*
 * The algorithmic "gP%02x" key for `pin`, as the same big-endian u32
 * encoding AppleSmcCore's key codec uses. Fails (ERR_ARGUMENT) for pins
 * outside the 64-entry namespace.
 */
int ntasi_smcgpio_key_for_pin(uint32_t pin, uint32_t *key);

/*
 * The multitouch reset mask for SET_MTP_RESET, from the board's own data:
 * the SMCG device's _DSD property "ntasp,smc-gpio-pin-afe-reset" (Mu
 * publishes it per board: 25 on J414s, 28 on J815).  OK only for an
 * allow-listed pin below 32 (the mask is a u32); anything else is
 * ERR_REFUSED and leaves *mask 0, so a wrong or absent property never names
 * a pin.
 */
int ntasi_smcgpio_mtp_reset_mask(uint32_t pin, uint32_t *mask);

/* CMD_OUTPUT | value (macsmc_gpio_set, gpio-macsmc.c:187-198). */
uint32_t ntasi_smcgpio_output_command(bool level);

/*
 * Cross-check the algorithmic key against an independently sourced key
 * (the live ADT function-* property once hardware captures exist). True
 * only if both agree; any disagreement must refuse the pin.
 */
bool ntasi_smcgpio_key_crosscheck(uint32_t pin, uint32_t independent_key);

/* -- diagnostic-surface dispatch policy ----------------------------------- */

/*
 * IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION, pinned numerically so this
 * decision is host-testable without the WDK.  AppleSmcGpio.c C_ASSERTs the
 * value against the real <gpio.h> macro, so the two cannot drift apart.
 */
#define NTASI_SMCGPIO_DIAG_IOCTL UINT32_C(0x480008)

/*
 * The diagnostic ABI exchange, byte for byte as AppleSmcBattery marshals
 * it (AppleSmcBatteryLink.c: ZwDeviceIoControlFile with sizeof each struct,
 * METHOD_BUFFERED).  AppleSmcGpio.c pins sizeof(APPLE_SMCGPIO_DIAG_IN/OUT)
 * to these, so a struct edit that changes the wire size breaks the build on
 * both sides of the seam.
 *
 * v3 (fan control) grew the input struct by the two fan fields; the v2
 * 16-byte input remains accepted for the v2 functions (the deployed battery
 * miniport sends it), which AppleSmcGpioDiagIo handles by zero-filling.
 * The output struct is unchanged.
 */
#define NTASI_SMCGPIO_DIAG_IN_SIZE 24u
#define NTASI_SMCGPIO_DIAG_OUT_SIZE 80u

/*
 * Whether the WDM DEVICE_CONTROL preprocess owns a request, or must pass it
 * down to GpioClx untouched.
 *
 * Measured on the live J414s (msgpioclx.sys 26100 ARM64): the class
 * extension routes NTASI_SMCGPIO_DIAG_IOCTL to
 * CLIENT_ControllerSpecificFunction only for resource-hub CONNECTION files
 * -- opens whose file name is the reshub L"%016I64x" connection id -- and
 * completes it with STATUS_INVALID_DEVICE_REQUEST on any other handle.  A
 * GUID_DEVINTERFACE_APPLE_SMC open resolves to the device object with an
 * EMPTY remaining file name, and that is the only handle AppleSmcBattery
 * can obtain (BAT0's _CRS is empty by design), so the preprocess owns
 * exactly: the diagnostic IOCTL, on a file, whose name is empty.
 * Everything else -- connection I/O, GpioClx's own IOCTLs, unknown codes,
 * file-less kernel IRPs -- belongs to GpioClx exactly as before.
 */
bool ntasi_smcgpio_diag_preprocess_owns(uint32_t ioctl_code,
                                        bool has_file_object,
                                        size_t file_name_bytes);

/* One planned SMC write. */
struct ntasi_smcgpio_op {
    uint8_t pin;
    bool level;
};

/*
 * Translate a GpioClx masked write (SetMask = drive high, ClearMask =
 * drive low) into an ordered list of per-pin SMC writes. Fails closed
 * (ERR_REFUSED) if the masks overlap, name a pin that is not currently
 * connected, or name a pin outside the allow-list; a refused plan emits
 * no operations at all. Ops are emitted in ascending pin order, and for a
 * given pin the level is unambiguous.
 */
int ntasi_smcgpio_plan_mask_write(uint64_t set_mask,
                                  uint64_t clear_mask,
                                  uint64_t connected_mask,
                                  struct ntasi_smcgpio_op *ops,
                                  size_t capacity,
                                  size_t *count);

/* -- battery charge-limit planning ---------------------------------------- *
 *
 * Provenance: Linux drivers/power/supply/macsmc-power.c (AsahiLinux/linux
 * `asahi` branch).  Two firmware mechanisms exist; macsmc-power.c detects them
 * by key presence and prefers CHWA over CHLS (macsmc-power.c:956-960):
 *
 *  - CHWA ("Optimised Battery Charging", modern firmware -- the expected
 *    mechanism on J414s / M2 Pro): a one-byte boolean flag.  Enabled (=1) caps
 *    charging at a FIXED ~80% end threshold; disabled (=0) charges to 100%.
 *    There is no settable percentage -- the only two effective end thresholds
 *    are 80 and 100.  macsmc-power.c writes it as
 *    apple_smc_write_flag(CHWA, end_threshold <= 95) (macsmc-power.c:626-627,
 *    CHWA_PROP_WRITE_THRESHOLD = 95) and reads it back as flag ? 80 : 100
 *    (macsmc-power.c:585).
 *
 *  - CHLS (older firmware): a two-byte u16 whose low byte is the end-threshold
 *    percent and whose 0x100 bit is CHLS_FORCE_DISCHARGE.  macsmc-power.c
 *    writes kval = 0x100 | clamp(percent, [10,99]) for a limit, or 0 for no
 *    limit (macsmc-power.c:617-624), and reads back (vu16 & 0xff), treating
 *    < 10 or >= 100 as 100 / no-limit (macsmc-power.c:577-581).
 *
 * The app-facing contract is a single percent in [0,100] (0 or 100 == no
 * limit / charge to full).  This core maps that percent onto whichever
 * mechanism the firmware exposes and reports back the EFFECTIVE end threshold
 * the SMC will actually enforce (for CHWA that is 80 or 100, never the raw
 * request -- the firmware has no finer control).  The driver supplies each
 * key's firmware-declared width from a live GET_KEY_INFO probe; a present key
 * whose width is not the one its mechanism has always had is refused
 * (ERR_WIDTH), the same fail-closed doctrine the fan path states -- a key whose
 * size changed is a key whose meaning we no longer know.
 */

/* macsmc-power.c:60-64. */
#define NTASI_SMC_CHWA_FIXED_END_THRESHOLD 80u
#define NTASI_SMC_CHWA_PROP_WRITE_THRESHOLD 95u
#define NTASI_SMC_CHLS_MIN_END_THRESHOLD 10u
#define NTASI_SMC_CHLS_FORCE_DISCHARGE 0x100u
/* The effective end threshold that means "no limit / charge to full". */
#define NTASI_SMC_CHARGE_NO_LIMIT_PERCENT 100u
/* Firmware-declared widths each key must have: CHWA is a 1-byte flag, CHLS a
 * 2-byte u16 (macsmc.h apple_smc_read_flag -> read_u8; apple_smc_read_u16). */
#define NTASI_SMC_CHWA_KEY_SIZE 1u
#define NTASI_SMC_CHLS_KEY_SIZE 2u

enum ntasi_smc_charge_method {
    NTASI_SMC_CHARGE_METHOD_NONE = 0,
    NTASI_SMC_CHARGE_METHOD_CHWA = 1, /* modern one-byte flag */
    NTASI_SMC_CHARGE_METHOD_CHLS = 2, /* legacy two-byte u16 */
};

enum ntasi_smc_charge_result {
    NTASI_SMC_CHARGE_OK = 0,
    NTASI_SMC_CHARGE_ERR_ARGUMENT = -1,    /* out == NULL, or percent > 100 */
    NTASI_SMC_CHARGE_ERR_UNSUPPORTED = -2, /* neither CHWA nor CHLS present */
    NTASI_SMC_CHARGE_ERR_WIDTH = -3,       /* present key has a surprise width */
};

struct ntasi_smc_charge_plan {
    enum ntasi_smc_charge_method method;
    /*
     * Exactly one of chwa_value / chls_value is meaningful, per `method`.
     * Both are little-endian on the wire (macsmc.h's apple_smc_write_* pass
     * the value's raw native bytes and ARM64 is little-endian), which is the
     * same byte order AppleSmcHwWriteSmall serialises.
     */
    uint8_t chwa_value;  /* CHWA: 0 or 1 */
    uint16_t chls_value; /* CHLS: 0, or 0x100 | percent */
    uint8_t write_size;  /* 1 for CHWA, 2 for CHLS */
    /* The effective end threshold the SMC will enforce, echoed to the app. */
    uint32_t applied_percent;
};

/*
 * Map an app-requested charge-limit percent (0..100; 0 or 100 == no limit) to
 * the firmware's charge-limit key + value.  chwa_present/chls_present and their
 * sizes come from the driver's live GET_KEY_INFO probe.  Fails closed:
 * ERR_UNSUPPORTED if neither key exists, ERR_WIDTH if the present key's width
 * is not the one its mechanism requires, ERR_ARGUMENT for out == NULL or a
 * percent > 100.
 */
int ntasi_smc_plan_charge_limit(uint32_t percent,
                                bool chwa_present, uint8_t chwa_size,
                                bool chls_present, uint8_t chls_size,
                                struct ntasi_smc_charge_plan *out);

#endif
