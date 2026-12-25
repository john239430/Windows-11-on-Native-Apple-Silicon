/* SPDX-License-Identifier: MIT
 *
 * AppleSdHostCore -- the GL9755 SDHCI register model for J414s.
 *
 * WHY THIS FILE EXISTS
 * ====================
 *
 * The J414s SD card reader is a Genesys Logic GL9755 (PCI 17A0:9755, class
 * 08/05/01) behind apcie port 1.  Windows' inbox `sdbus.sys` binds it by class
 * code and cannot drive it, for two independent reasons that are each on their
 * own sufficient:
 *
 *   1. The GL9755 does not answer sub-word MMIO reads.  A 16-bit or 8-bit read
 *      of its BAR returns all-ones; the same address read 32 bits wide returns
 *      the real value.  Upstream Linux has always known this --
 *      `sdhci_gl9755_ops` sets `.read_w = sdhci_gli_readw` and
 *      `.read_b = sdhci_gli_readb` unconditionally, and both are a dword
 *      `readl` at `reg & ~3` followed by a shift and a mask
 *      (drivers/mmc/host/sdhci-pci-gli.c:2014-2033).  `sdbus.sys` polls
 *      SOFTWARE_RESET (0x2F) as a byte and CLOCK_CONTROL (0x2C) as a halfword,
 *      never sees the bits clear, and exhausts its 100-iteration loop into
 *      STATUS_DEVICE_NOT_READY (0xC00000A3).
 *
 *      Inbox `sdbus.sys` only enables its 32-bit-aligned register-access quirk
 *      for ACPI-enumerated controllers (`GUID_BUS_TYPE_ACPI`), so a
 *      PCI-enumerated GL9755 cannot enable that mode via configuration. See
 *      README.md section 10.
 *
 *   2. MSI never delivers on this platform.  `sdbus.sys` is interrupt-driven
 *      with no polled completion path, so even a corrected read path leaves
 *      every command waiting on an interrupt that never arrives.
 *
 * So the reader needs its own function driver.  This core is the half of it
 * that has no WDK dependency, so the access-width contract -- the thing that
 * actually fixes defect 1 -- can be proven on the host.
 *
 * THE ACCESS-WIDTH CONTRACT, AND WHY IT IS A TYPE AND NOT A CONVENTION
 * ===================================================================
 *
 * `struct ntasi_sdhost_bus` deliberately has NO `read16` and NO `read8` member.
 * A caller cannot issue a sub-word read through it because the capability does
 * not exist.  `ntasi_sdhost_read16()` and `ntasi_sdhost_read8()` are ordinary
 * functions in this file that synthesise their result from `read32` at
 * `offset & ~3`.  A future edit that wants a "quick byte read" has to add a
 * member to the vtable to get one, which is a visible change to a reviewed
 * structure rather than an invisible change to a call site.
 *
 * Sub-word *writes* are unaffected on this part and are exposed normally.  The
 * measurement that says so is in README.md section 10; an 8-bit write to 0x2E
 * landed on the right byte and disturbed neither neighbour.  Turning writes
 * into read-modify-write dwords would be strictly more dangerous, because the
 * SDHCI interrupt-status registers are write-1-to-clear and an RMW would
 * acknowledge interrupts nobody had handled.
 */

#ifndef AURORA_APPLE_SDHOST_CORE_H
#define AURORA_APPLE_SDHOST_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------------------ */
/* SDHCI register map (SD Host Controller Simplified Specification 4.20).    */
/*                                                                          */
/* The width comment on each line is the architectural width.  It is what    */
/* the specification says the register is, NOT a statement about how this    */
/* driver accesses it -- every read here is 32 bits wide at `offset & ~3`.   */
/* ------------------------------------------------------------------------ */

#define NTASI_SDHOST_REG_ARGUMENT2            0x00u /* 32 */
#define NTASI_SDHOST_REG_BLOCK_SIZE           0x04u /* 16 */
#define NTASI_SDHOST_REG_BLOCK_COUNT          0x06u /* 16 */
#define NTASI_SDHOST_REG_ARGUMENT             0x08u /* 32 */
#define NTASI_SDHOST_REG_TRANSFER_MODE        0x0Cu /* 16 */
#define NTASI_SDHOST_REG_COMMAND              0x0Eu /* 16 */
#define NTASI_SDHOST_REG_RESPONSE0            0x10u /* 32 */
#define NTASI_SDHOST_REG_RESPONSE1            0x14u /* 32 */
#define NTASI_SDHOST_REG_RESPONSE2            0x18u /* 32 */
#define NTASI_SDHOST_REG_RESPONSE3            0x1Cu /* 32 */
#define NTASI_SDHOST_REG_BUFFER_DATA_PORT     0x20u /* 32 */
#define NTASI_SDHOST_REG_PRESENT_STATE        0x24u /* 32 */
#define NTASI_SDHOST_REG_HOST_CONTROL         0x28u /*  8 */
#define NTASI_SDHOST_REG_POWER_CONTROL        0x29u /*  8 */
#define NTASI_SDHOST_REG_BLOCK_GAP_CONTROL    0x2Au /*  8 */
#define NTASI_SDHOST_REG_WAKEUP_CONTROL       0x2Bu /*  8 */
#define NTASI_SDHOST_REG_CLOCK_CONTROL        0x2Cu /* 16 */
#define NTASI_SDHOST_REG_TIMEOUT_CONTROL      0x2Eu /*  8 */
#define NTASI_SDHOST_REG_SOFTWARE_RESET       0x2Fu /*  8 */
#define NTASI_SDHOST_REG_INT_STATUS           0x30u /* 16 normal + 16 error */
#define NTASI_SDHOST_REG_INT_STATUS_ENABLE    0x34u /* 16 normal + 16 error */
#define NTASI_SDHOST_REG_INT_SIGNAL_ENABLE    0x38u /* 16 normal + 16 error */
#define NTASI_SDHOST_REG_AUTO_CMD_ERROR       0x3Cu /* 16 */
#define NTASI_SDHOST_REG_HOST_CONTROL2        0x3Eu /* 16 */
#define NTASI_SDHOST_REG_CAPABILITIES         0x40u /* 32 */
#define NTASI_SDHOST_REG_CAPABILITIES2        0x44u /* 32 */
#define NTASI_SDHOST_REG_MAX_CURRENT          0x48u /* 32 */
#define NTASI_SDHOST_REG_ADMA_ERROR           0x54u /*  8 */
#define NTASI_SDHOST_REG_ADMA_ADDRESS_LOW     0x58u /* 32 */
#define NTASI_SDHOST_REG_ADMA_ADDRESS_HIGH    0x5Cu /* 32 */
#define NTASI_SDHOST_REG_SLOT_INT_STATUS      0xFCu /* 16 */
#define NTASI_SDHOST_REG_HOST_VERSION         0xFEu /* 16 */

/* SOFTWARE_RESET (0x2F) */
#define NTASI_SDHOST_RESET_ALL                0x01u
#define NTASI_SDHOST_RESET_CMD                0x02u
#define NTASI_SDHOST_RESET_DAT                0x04u

/* CLOCK_CONTROL (0x2C) */
#define NTASI_SDHOST_CLOCK_INTERNAL_ENABLE    0x0001u
#define NTASI_SDHOST_CLOCK_INTERNAL_STABLE    0x0002u
#define NTASI_SDHOST_CLOCK_SD_ENABLE          0x0004u
#define NTASI_SDHOST_CLOCK_PLL_ENABLE         0x0008u
#define NTASI_SDHOST_CLOCK_GENERATOR_PROGRAM  0x0020u

/* HOST_CONTROL2 (0x3E) */
#define NTASI_SDHOST_CTRL2_V4_MODE            0x1000u
#define NTASI_SDHOST_CTRL2_64BIT_ADDR         0x2000u
#define NTASI_SDHOST_CTRL2_PRESET_ENABLE      0x8000u

/* BLOCK_GAP_CONTROL (0x2A) */
#define NTASI_SDHOST_BLOCK_GAP_INTERRUPT      0x08u

/* POWER_CONTROL (0x29) */
#define NTASI_SDHOST_POWER_ON                 0x01u
#define NTASI_SDHOST_POWER_180                0x0Au
#define NTASI_SDHOST_POWER_300                0x0Cu
#define NTASI_SDHOST_POWER_330                0x0Eu
#define NTASI_SDHOST_POWER_VOLTAGE_MASK       0x0Eu
#define NTASI_SDHOST_POWER_VDD2_ON            0x10u
#define NTASI_SDHOST_POWER_VDD2_180           0xA0u
#define NTASI_SDHOST_POWER_CONTROL_MASK       0xFFu

/* HOST_CONTROL (0x28) */
#define NTASI_SDHOST_CTRL_LED                 0x01u
#define NTASI_SDHOST_CTRL_4BIT                0x02u
#define NTASI_SDHOST_CTRL_HIGH_SPEED          0x04u
#define NTASI_SDHOST_CTRL_DMA_MASK            0x18u
#define NTASI_SDHOST_CTRL_8BIT                0x20u

/* PRESENT_STATE (0x24) */
#define NTASI_SDHOST_STATE_CMD_INHIBIT        0x00000001u
#define NTASI_SDHOST_STATE_DAT_INHIBIT        0x00000002u
#define NTASI_SDHOST_STATE_DAT_ACTIVE         0x00000004u
#define NTASI_SDHOST_STATE_WRITE_ACTIVE       0x00000100u
#define NTASI_SDHOST_STATE_READ_ACTIVE        0x00000200u
#define NTASI_SDHOST_STATE_BUFFER_WRITE_EN    0x00000400u
#define NTASI_SDHOST_STATE_BUFFER_READ_EN     0x00000800u
#define NTASI_SDHOST_STATE_CARD_INSERTED      0x00010000u
#define NTASI_SDHOST_STATE_CARD_STABLE        0x00020000u
#define NTASI_SDHOST_STATE_CARD_DETECT_LEVEL  0x00040000u
#define NTASI_SDHOST_STATE_WRITE_PROTECT      0x00080000u

/* Normal interrupt status, low half of the 0x30 dword. */
#define NTASI_SDHOST_INT_CMD_COMPLETE         0x00000001u
#define NTASI_SDHOST_INT_TRANSFER_COMPLETE    0x00000002u
#define NTASI_SDHOST_INT_BLOCK_GAP            0x00000004u
#define NTASI_SDHOST_INT_DMA                  0x00000008u
#define NTASI_SDHOST_INT_BUFFER_WRITE_READY   0x00000010u
#define NTASI_SDHOST_INT_BUFFER_READ_READY    0x00000020u
#define NTASI_SDHOST_INT_CARD_INSERT          0x00000040u
#define NTASI_SDHOST_INT_CARD_REMOVE          0x00000080u
#define NTASI_SDHOST_INT_CARD_INTERRUPT       0x00000100u
#define NTASI_SDHOST_INT_RETUNE               0x00001000u
#define NTASI_SDHOST_INT_ERROR                0x00008000u
#define NTASI_SDHOST_INT_NORMAL_MASK          0x0000FFFFu

/* Error interrupt status, high half of the 0x30 dword. */
#define NTASI_SDHOST_ERR_CMD_TIMEOUT          0x00010000u
#define NTASI_SDHOST_ERR_CMD_CRC              0x00020000u
#define NTASI_SDHOST_ERR_CMD_END_BIT          0x00040000u
#define NTASI_SDHOST_ERR_CMD_INDEX            0x00080000u
#define NTASI_SDHOST_ERR_DATA_TIMEOUT         0x00100000u
#define NTASI_SDHOST_ERR_DATA_CRC             0x00200000u
#define NTASI_SDHOST_ERR_DATA_END_BIT         0x00400000u
#define NTASI_SDHOST_ERR_CURRENT_LIMIT        0x00800000u
#define NTASI_SDHOST_ERR_AUTO_CMD             0x01000000u
#define NTASI_SDHOST_ERR_ADMA                 0x02000000u
#define NTASI_SDHOST_ERR_MASK                 0xFFFF0000u

/* TRANSFER_MODE (0x0C) */
#define NTASI_SDHOST_XFER_DMA_ENABLE          0x0001u
#define NTASI_SDHOST_XFER_BLOCK_COUNT_ENABLE  0x0002u
#define NTASI_SDHOST_XFER_AUTO_CMD12          0x0004u
#define NTASI_SDHOST_XFER_AUTO_CMD23          0x0008u
#define NTASI_SDHOST_XFER_READ                0x0010u
#define NTASI_SDHOST_XFER_MULTI_BLOCK         0x0020u

/* COMMAND (0x0E) */
#define NTASI_SDHOST_CMD_RESPONSE_NONE        0x0000u
#define NTASI_SDHOST_CMD_RESPONSE_136         0x0001u
#define NTASI_SDHOST_CMD_RESPONSE_48          0x0002u
#define NTASI_SDHOST_CMD_RESPONSE_48_BUSY     0x0003u
#define NTASI_SDHOST_CMD_CRC_CHECK            0x0008u
#define NTASI_SDHOST_CMD_INDEX_CHECK          0x0010u
#define NTASI_SDHOST_CMD_DATA_PRESENT         0x0020u
#define NTASI_SDHOST_CMD_TYPE_SUSPEND          0x0040u
#define NTASI_SDHOST_CMD_TYPE_RESUME           0x0080u
#define NTASI_SDHOST_CMD_TYPE_ABORT            0x00C0u

/* Bounded loop budgets.  Every poll in this driver is bounded; none of them
 * may become "wait until it happens".  The reset budget is deliberately larger
 * than sdbus's 100 iterations so that a controller which is merely slow is not
 * mistaken for one that is broken. */
#define NTASI_SDHOST_RESET_POLL_LIMIT         1000u
#define NTASI_SDHOST_CLOCK_POLL_LIMIT         1000u
#define NTASI_SDHOST_INHIBIT_POLL_LIMIT       1000u
#define NTASI_SDHOST_POLL_INTERVAL_US         10u

/* The GL9755 reports SDHCI 4.20, whose spec-version field reads 5. */
#define NTASI_SDHOST_SPEC_VERSION_300         2u
#define NTASI_SDHOST_SPEC_VERSION_410         4u
#define NTASI_SDHOST_SPEC_VERSION_420         5u

/* ------------------------------------------------------------------------ */
/* The bus vtable.  Read the header comment before adding a member.          */
/* ------------------------------------------------------------------------ */

struct ntasi_sdhost_bus {
    /* The ONLY read primitive.  `offset` is always 4-byte aligned when this
     * is called from inside the core. */
    uint32_t (*read32)(void *context, uint32_t offset);
    void (*write32)(void *context, uint32_t offset, uint32_t value);
    void (*write16)(void *context, uint32_t offset, uint16_t value);
    void (*write8)(void *context, uint32_t offset, uint8_t value);
    /* Bounded stall, microseconds.  Never used to wait unbounded. */
    void (*stall)(void *context, uint32_t microseconds);
    void *context;
};

/* Sub-word reads, synthesised.  These are the fix. */
uint32_t ntasi_sdhost_read32(const struct ntasi_sdhost_bus *bus, uint32_t offset);
uint16_t ntasi_sdhost_read16(const struct ntasi_sdhost_bus *bus, uint32_t offset);
uint8_t ntasi_sdhost_read8(const struct ntasi_sdhost_bus *bus, uint32_t offset);

/* Writes.  Sub-word writes are unaffected on this part and are passed through
 * at their natural width -- turning them into read-modify-write dwords would
 * be strictly more dangerous next to the write-1-to-clear status registers. */
void ntasi_sdhost_write32(const struct ntasi_sdhost_bus *bus,
                          uint32_t offset,
                          uint32_t value);
void ntasi_sdhost_write16(const struct ntasi_sdhost_bus *bus,
                          uint32_t offset,
                          uint16_t value);
void ntasi_sdhost_write8(const struct ntasi_sdhost_bus *bus,
                         uint32_t offset,
                         uint8_t value);
void ntasi_sdhost_stall(const struct ntasi_sdhost_bus *bus, uint32_t microseconds);

/* Pure arithmetic, exposed so the shift/mask can be tested without a bus. */
uint16_t ntasi_sdhost_extract16(uint32_t dword, uint32_t offset);
uint8_t ntasi_sdhost_extract8(uint32_t dword, uint32_t offset);

/* The GL9755 has a second internal 1.8 V rail in the upper nibble of the
 * otherwise standard SDHCI power register.  It must be enabled after the main
 * card rail. */
struct ntasi_sdhost_power_sequence {
    uint8_t main_rail;
    uint8_t both_rails;
};

bool ntasi_sdhost_gl9755_power_sequence(
    uint8_t voltage,
    struct ntasi_sdhost_power_sequence *sequence);

/* GL9755 raises a transient bus-power fault while its main and VDD2 rails are
 * sequenced. Linux masks that status source around the transition; do the same
 * without disturbing any other status-enable bit. */
void ntasi_sdhost_set_bus_power_event(const struct ntasi_sdhost_bus *bus,
                                      bool enabled);

/* SDPORT can request either operation even when no high-speed mode or SDIO
 * interrupt is active.  They are ordinary SDHCI read-modify-write controls;
 * keeping them here makes the GL9755 dword-only read rule testable. */
void ntasi_sdhost_set_preset_value(const struct ntasi_sdhost_bus *bus,
                                   bool enabled);
void ntasi_sdhost_set_block_gap_interrupt(const struct ntasi_sdhost_bus *bus,
                                          bool enabled);

/* HOST_CONTROL's DMA Select field.  ADMA2 is the only mode this driver ever
 * selects; SDMA cannot express a scatter/gather list and the GL9755's 64-bit
 * addressing needs the 128-bit descriptor format anyway. */
#define NTASI_SDHOST_CTRL_DMA_ADMA2           0x10u

void ntasi_sdhost_set_adma2_select(const struct ntasi_sdhost_bus *bus,
                                   bool enabled);

/* HOST_CONTROL's High Speed Enable.  The GL9755's own PLL transition is a
 * separate, PCI-config-space operation; this is only the SDHCI-side bit. */
void ntasi_sdhost_set_high_speed(const struct ntasi_sdhost_bus *bus,
                                 bool enabled);

/* ------------------------------------------------------------------------ */
/* Capability decode                                                         */
/* ------------------------------------------------------------------------ */

struct ntasi_sdhost_caps {
    uint32_t base_clock_khz;      /* 0 when the controller does not report it */
    uint32_t timeout_clock_khz;
    uint16_t max_block_size;      /* 512, 1024 or 2048 */
    uint8_t spec_version;         /* raw HOST_VERSION[7:0] */
    bool base_clock_sampled;      /* companion "was this measured" bit */
    bool high_speed;
    bool sdma;
    bool adma2;
    bool address_64bit;
    bool voltage_33;
    bool voltage_30;
    bool voltage_18;
    bool sdr50;
    bool sdr104;
    bool ddr50;
};

/* Decodes CAPABILITIES (0x40) and CAPABILITIES2 (0x44) plus the raw
 * HOST_VERSION byte.  Returns false and leaves `out` zeroed -- with every
 * "sampled" bit clear -- when `capabilities` is all-ones, which is what a
 * dead or undecoded aperture reads back as.  A caller must never treat an
 * all-ones capability word as a measurement. */
bool ntasi_sdhost_decode_caps(uint32_t capabilities,
                              uint32_t capabilities2,
                              uint8_t spec_version,
                              struct ntasi_sdhost_caps *out);

/* ------------------------------------------------------------------------ */
/* Clock programming                                                         */
/* ------------------------------------------------------------------------ */

/* Computes the CLOCK_CONTROL divider field for `target_khz` given a base
 * clock, using the 10-bit divided-clock mode when the controller reports
 * spec version 3.00 or later and the 8-bit mode otherwise.  Returns the
 * CLOCK_CONTROL value with INTERNAL_ENABLE set and SD_ENABLE clear; pass it
 * to ntasi_sdhost_start_clock() to perform the required stability waits.
 * `actual_khz` receives the frequency the divider really produces, which is
 * always <= target. */
uint16_t ntasi_sdhost_clock_control(uint32_t base_clock_khz,
                                    uint32_t target_khz,
                                    uint8_t spec_version,
                                    uint32_t *actual_khz);

/* ------------------------------------------------------------------------ */
/* Command encoding                                                          */
/* ------------------------------------------------------------------------ */

enum ntasi_sdhost_response {
    NtasiSdhostResponseNone = 0,
    NtasiSdhostResponseR1 = 1,
    NtasiSdhostResponseR1B = 2,
    NtasiSdhostResponseR2 = 3,
    NtasiSdhostResponseR3 = 4,
    NtasiSdhostResponseR4 = 5,
    NtasiSdhostResponseR5 = 6,
    NtasiSdhostResponseR5B = 7,
    NtasiSdhostResponseR6 = 8
};

enum ntasi_sdhost_direction {
    NtasiSdhostDirectionNone = 0,
    NtasiSdhostDirectionRead = 1,
    NtasiSdhostDirectionWrite = 2
};

enum ntasi_sdhost_command_type {
    NtasiSdhostCommandNormal = 0,
    NtasiSdhostCommandSuspend = 1,
    NtasiSdhostCommandResume = 2,
    NtasiSdhostCommandAbort = 3
};

struct ntasi_sdhost_command {
    uint8_t index;
    enum ntasi_sdhost_command_type type;
    enum ntasi_sdhost_response response;
    enum ntasi_sdhost_direction direction;
    bool has_data;
    /* ADMA2 scatter/gather rather than the PIO data port.  The controller
     * moves the payload itself, so the request finishes on TRANSFER_COMPLETE
     * instead of a per-block buffer-ready event. */
    bool use_dma;
    bool multi_block;
    bool auto_cmd12;
    bool auto_cmd23;
    uint16_t block_size;
    uint16_t block_count;
};

/* Builds the single 32-bit word written at 0x0C, which carries TRANSFER_MODE
 * in its low half and COMMAND in its high half.  Writing them together is
 * what actually issues the command, and doing it as one dword means the issue
 * path contains no sub-word access at all. */
uint32_t ntasi_sdhost_encode_command(const struct ntasi_sdhost_command *command);

/* The two halves, exposed for tests. */
uint16_t ntasi_sdhost_encode_transfer_mode(const struct ntasi_sdhost_command *command);
uint16_t ntasi_sdhost_encode_command_word(const struct ntasi_sdhost_command *command);

/* The BLOCK_SIZE|BLOCK_COUNT dword written at 0x04. */
uint32_t ntasi_sdhost_encode_block(uint16_t block_size, uint16_t block_count);

/* Which of the four PRESENT_STATE inhibit bits must be clear before this
 * command may be written. */
uint32_t ntasi_sdhost_required_clear_state(const struct ntasi_sdhost_command *command);

/* Events that finish SDPORT's command phase. A PIO data command finishes when
 * its first block is ready; SDPORT then submits StartTransfer requests. */
uint32_t ntasi_sdhost_required_events(const struct ntasi_sdhost_command *command);

/* ------------------------------------------------------------------------ */
/* Interrupt-status decode                                                   */
/* ------------------------------------------------------------------------ */

/* Splits a raw 0x30 dword into request completions, asynchronous notifications,
 * and error bits, and reports whether the card-detect state changed. `events`
 * never carries ERROR, CARD_INTERRUPT, or RETUNE: none completes a request. */
void ntasi_sdhost_decode_interrupt(uint32_t raw,
                                   uint32_t *events,
                                   uint32_t *errors,
                                   bool *card_change,
                                   uint32_t *notifications);

/* The value to write back to 0x30 to acknowledge exactly what was decoded.
 * 0x30 is write-1-to-clear, so this is a plain write and never an OR of the
 * register's current contents. */
uint32_t ntasi_sdhost_acknowledge(uint32_t events, uint32_t errors, bool card_change);

/* Maps an error word onto the reset that has to follow it.  SDHCI requires a
 * CMD reset after a command-line error and a DAT reset after a data-line
 * error; getting this wrong leaves the controller inhibited forever. */
uint8_t ntasi_sdhost_error_reset(uint32_t errors);

/* ------------------------------------------------------------------------ */
/* Bounded polls                                                             */
/* ------------------------------------------------------------------------ */

enum ntasi_sdhost_poll {
    NtasiSdhostPollNotAttempted = 0,
    NtasiSdhostPollSettled = 1,
    NtasiSdhostPollTimedOut = 2,
    NtasiSdhostPollAllOnes = 3
};

/* A full GL9755 reset first starts the internal clock, writes `mask` into
 * SOFTWARE_RESET, polls it back to zero, then restores SDHCI v4 mode because
 * RESET_ALL clears HOST_CONTROL2.
 * Returns
 * NtasiSdhostPollAllOnes when every read of the 0x2C dword is 0xFFFFFFFF,
 * which is the signature of an aperture that is not decoding -- distinct from
 * a reset bit that is genuinely stuck, and the distinction is the whole point:
 * an all-ones read is not a measurement of the reset bit.  `iterations`
 * receives the number of polls actually performed. */
enum ntasi_sdhost_poll ntasi_sdhost_reset(const struct ntasi_sdhost_bus *bus,
                                          uint8_t mask,
                                          uint32_t *iterations);

/* Polls PRESENT_STATE until every bit in `mask` is clear. */
enum ntasi_sdhost_poll ntasi_sdhost_wait_state(const struct ntasi_sdhost_bus *bus,
                                               uint32_t mask,
                                               uint32_t *iterations);

/* Polls CLOCK_CONTROL for INTERNAL_STABLE. */
enum ntasi_sdhost_poll ntasi_sdhost_wait_clock(const struct ntasi_sdhost_bus *bus,
                                               uint32_t *iterations);

/* Starts a computed SD clock. SDHCI 4.10+ v4 mode requires a second stability
 * wait after PLL_ENABLE; the card clock is exposed only after both waits pass.
 * `iterations` receives the total polls across both stages. */
enum ntasi_sdhost_poll ntasi_sdhost_start_clock(const struct ntasi_sdhost_bus *bus,
                                                uint16_t control,
                                                bool v4_mode,
                                                uint32_t *iterations);

/* ------------------------------------------------------------------------ */
/* Telemetry                                                                 */
/* ------------------------------------------------------------------------ */

#define NTASI_SDHOST_TELEMETRY_SIGNATURE 0x48534441u /* "ADSH" */
#define NTASI_SDHOST_TELEMETRY_VERSION 1u

/* Every measured field has a bit here.  A field whose bit is clear was never
 * sampled, and its zero means nothing.  There is no field in the record whose
 * value can be interpreted without consulting this mask. */
#define NTASI_SDHOST_SAMPLED_CAPABILITIES     0x00000001u
#define NTASI_SDHOST_SAMPLED_CAPABILITIES2    0x00000002u
#define NTASI_SDHOST_SAMPLED_HOST_VERSION     0x00000004u
#define NTASI_SDHOST_SAMPLED_PRESENT_STATE    0x00000008u
#define NTASI_SDHOST_SAMPLED_RESET_ALL        0x00000010u
#define NTASI_SDHOST_SAMPLED_BASE_CLOCK       0x00000020u
#define NTASI_SDHOST_SAMPLED_CLOCK_SETTLE     0x00000040u
#define NTASI_SDHOST_SAMPLED_WIDTH_PROBE      0x00000080u
#define NTASI_SDHOST_SAMPLED_SLOT_COUNT       0x00000100u
#define NTASI_SDHOST_SAMPLED_FIRST_COMMAND    0x00000200u
#define NTASI_SDHOST_SAMPLED_POLL_INTERVAL    0x00000400u

/* The verdict of the width probe.  This is the one measurement that confirms
 * or refutes the premise of this whole driver, so it is a first-class field
 * with its own "not probed" value rather than a bit in a flags word. */
enum ntasi_sdhost_width {
    NtasiSdhostWidthNotProbed = 0,
    /* Sub-word reads agreed with the dword they came from.  The premise of
     * this driver is REFUTED for this part, and inbox sdbus should have
     * worked. */
    NtasiSdhostWidthConsistent = 1,
    /* Sub-word reads returned all-ones while the dword did not.  The premise
     * is CONFIRMED. */
    NtasiSdhostWidthAllOnes = 2,
    /* Sub-word reads disagreed with the dword but were not all-ones.  Neither
     * story fits; do not proceed on either. */
    NtasiSdhostWidthMismatch = 3,
    /* The dword read was itself all-ones, so the sub-word reads prove nothing
     * about width.  This is an aperture fault, not a width fault. */
    NtasiSdhostWidthApertureDead = 4,
    /* The probe register's own low half reads 0xFFFF, so "the device answered
     * correctly" and "the device answered all-ones" produce identical
     * observations and the probe cannot separate them.  This is a bad choice
     * of probe register, not a result -- and it is the one way this
     * measurement could have silently refuted itself. */
    NtasiSdhostWidthIndistinguishable = 5
};

/* Classifies a width probe.  `dword` is the 32-bit read of an aligned
 * register; `half` and `byte` are the 16- and 8-bit reads of the same address
 * taken through the platform's own accessors, NOT through this core's
 * synthesised ones -- passing the synthesised values in would compare the
 * shift/mask arithmetic against itself and always answer Consistent. */
enum ntasi_sdhost_width ntasi_sdhost_classify_width(uint32_t dword,
                                                    uint32_t half,
                                                    uint32_t byte);

struct ntasi_sdhost_telemetry {
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t driver_revision;

    uint32_t sampled;       /* NTASI_SDHOST_SAMPLED_* */
    uint32_t width_verdict; /* enum ntasi_sdhost_width */

    uint32_t capabilities;
    uint32_t capabilities2;
    uint32_t host_version;
    uint32_t present_state;

    uint32_t reset_result;     /* enum ntasi_sdhost_poll */
    uint32_t reset_iterations;
    uint32_t clock_result;     /* enum ntasi_sdhost_poll */
    uint32_t clock_iterations;

    uint32_t base_clock_khz;
    uint32_t slot_count;
    uint32_t poll_interval_us;

    uint32_t first_command_index;
    uint32_t first_command_events;
    uint32_t first_command_errors;

    uint32_t width_dword;
    uint32_t width_half;
    uint32_t width_byte;
};

void ntasi_sdhost_telemetry_init(struct ntasi_sdhost_telemetry *record,
                                 uint32_t driver_revision);

/* The only way a field is allowed to be filled.  Each setter raises the
 * companion sampled bit, so a field can never be written without also being
 * marked as measured. */
void ntasi_sdhost_telemetry_set_u32(struct ntasi_sdhost_telemetry *record,
                                    uint32_t sampled_bit,
                                    uint32_t *field,
                                    uint32_t value);

bool ntasi_sdhost_telemetry_was_sampled(const struct ntasi_sdhost_telemetry *record,
                                        uint32_t sampled_bit);

/* ------------------------------------------------------------------------ */
/* SDPORT request deadlines                                                  */
/* ------------------------------------------------------------------------ */

/*
 * SDPORT runs its own per-request timeout and never tells the miniport when it
 * expires.  SdhostIssueRequest calls SdhostSetRequestTimeout, which arms a
 * KTIMER on the request; SdhostRequestTimeoutDpc then sets the request status
 * to STATUS_IO_TIMEOUT and calls SdhostCompleteRequest, which unlinks the
 * request from the slot's outstanding-request list and completes it upward.
 *
 * A miniport that completes a request after that point is completing an object
 * SDPORT has already reaped, which corrupts that list and trips its
 * InsertTailList integrity check.  So the miniport's own deadline must always
 * be strictly shorter than SDPORT's, per request, using SDPORT's own
 * classification.  These values are the ones SdhostSetRequestTimeout uses.
 */
#define NTASI_SDHOST_SDPORT_TIMEOUT_COMMAND_MS   1000u
#define NTASI_SDHOST_SDPORT_TIMEOUT_TRANSFER_MS  10000u
#define NTASI_SDHOST_SDPORT_TIMEOUT_LONG_MS      60000u

/* SDPORT_TRANSFER_TYPE, mirrored so the core stays free of Windows headers. */
#define NTASI_SDHOST_TRANSFER_UNDEFINED          0u
#define NTASI_SDHOST_TRANSFER_NONE               1u
#define NTASI_SDHOST_TRANSFER_SINGLE_BLOCK       2u
#define NTASI_SDHOST_TRANSFER_MULTI_BLOCK        3u
#define NTASI_SDHOST_TRANSFER_MULTI_BLOCK_NO_STOP 4u

/* The two commands SDPORT grants its long budget to. */
#define NTASI_SDHOST_COMMAND_SWITCH              6u
#define NTASI_SDHOST_COMMAND_ERASE               38u
#define NTASI_SDHOST_LONG_SWITCH_ARGUMENT        0x03200100u

/* Three quarters, so the margin scales with the budget instead of being a
 * fixed slack that is large at 1 s and negligible at 60 s. */
#define NTASI_SDHOST_DEADLINE_NUMERATOR          3u
#define NTASI_SDHOST_DEADLINE_DENOMINATOR        4u

/* 100 ns units per millisecond. */
#define NTASI_SDHOST_MS_TO_100NS                 10000ull

/* The budget SDPORT itself allows this command, in milliseconds. */
uint32_t ntasi_sdhost_sdport_timeout_ms(uint32_t transfer_type,
                                        uint32_t command_index,
                                        uint32_t argument);

/* The miniport's own deadline for that command: an absolute time in the same
 * 100 ns units as `now`, always strictly earlier than SDPORT's. */
uint64_t ntasi_sdhost_request_deadline(uint64_t now,
                                       uint32_t transfer_type,
                                       uint32_t command_index,
                                       uint32_t argument);

#endif /* AURORA_APPLE_SDHOST_CORE_H */
