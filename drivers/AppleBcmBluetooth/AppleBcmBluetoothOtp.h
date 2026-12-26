/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_BLUETOOTH_OTP_H
#define APPLE_BCM_BLUETOOTH_OTP_H

/*
 * BCM4388 Bluetooth OTP parsing and firmware/PTB selector construction.
 *
 * This is a clean-room adaptation of Asahi Linux's hci_bcm4377.c (in
 * particular bcm4377_parse_otp()/bcm4377_parse_otp_sys_vendor()/
 * bcm4377_parse_otp_str()/bcm4377_request_blob()/bcm4377_is_valid_bdaddr()),
 * not an invention. See drivers/AppleBcmWifi/README.md for the
 * project's own restatement of the same contract.
 *
 * All of this is portable and host-testable: it only ever operates on a
 * caller-supplied byte buffer. Reading the live OTP bytes from BAR0 is
 * Windows-only glue in AppleBcmBluetooth.c.
 */

#include <stddef.h>
#include <stdint.h>

#define APPLE_BCM_BT_OTP_SIZE            0xe0u
#define APPLE_BCM_BT_OTP_TAG_SYS_VENDOR   0x15u
#define APPLE_BCM_BT_OTP_TAG_CIS          0x80u
#define APPLE_BCM_BT_OTP_VENDOR_HEADER    0x00000008u
#define APPLE_BCM_BT_OTP_MAX_PARAM_LEN    16u

/* BCM4388 offset within BAR0; see hci_bcm4377.c bcm4377_hw_variants[BCM4388]. */
#define APPLE_BCM_BT_4388_OTP_OFFSET      0x415cu

/* Default fallback board-type when live ADT brcm,board-type / module-instance
 * and manifest machine.board_type are absent. */
#define APPLE_BCM_BT_BOARD_TYPE           "apple,tokara"

typedef struct _APPLE_BCM_BT_OTP_INFO {
    char Stepping[APPLE_BCM_BT_OTP_MAX_PARAM_LEN];
    char Vendor[APPLE_BCM_BT_OTP_MAX_PARAM_LEN];
} APPLE_BCM_BT_OTP_INFO;

/*
 * Parses a raw APPLE_BCM_BT_OTP_SIZE-byte OTP capture into Info. Returns 1 on
 * success (both Stepping and Vendor populated and NUL-terminated), 0 on any
 * malformed/short/missing-field input. Never partially trusts a truncated or
 * ambiguous capture -- callers must check the return value.
 */
int AppleBcmBtParseOtp(const uint8_t *Otp, size_t OtpLength,
                       APPLE_BCM_BT_OTP_INFO *Info);

/*
 * Translates an OTP vendor selector byte/token to the macOS-filename vendor
 * token used inside Broadcom firmware/PTB names. Only "u" -> "USI" is a
 * proven mapping today (drivers/AppleBcmWifi/README.md); anything
 * else fails closed rather than guessing.
 */
int AppleBcmBtTranslateVendorToken(const char *Vendor, char *Out,
                                   size_t OutSize);

/*
 * Builds the primary and fallback firmware/PTB basenames for a given
 * board-type/stepping/vendor tuple, matching hci_bcm4377.c's
 * bcm4377_request_blob() naming exactly:
 *   brcm/brcmbt4388<stepping>-<board_type>-<vendor>.<suffix>
 *   brcm/brcmbt4388<stepping>-<board_type>.<suffix>
 * If BoardType is NULL or empty, falls back to APPLE_BCM_BT_BOARD_TYPE.
 * Suffix is "bin" or "ptb". Returns 1 on success, 0 if any input is too long
 * to fit the fixed-size output buffers.
 */
int AppleBcmBtBuildFirmwareNamesForBoard(const char *BoardType,
                                         const char *Stepping,
                                         const char *VendorToken,
                                         const char *Suffix, char *PrimaryOut,
                                         size_t PrimaryOutSize,
                                         char *FallbackOut,
                                         size_t FallbackOutSize);

int AppleBcmBtBuildFirmwareNames(const char *Stepping, const char *VendorToken,
                                 const char *Suffix, char *PrimaryOut,
                                 size_t PrimaryOutSize, char *FallbackOut,
                                 size_t FallbackOutSize);

/*
 * hci_bcm4377.c bcm4377_is_valid_bdaddr(), inverted: returns 1 if Addr is the
 * firmware's dummy placeholder BD_ADDR (93:76:00:xx:<id_lo>:<id_hi>) that
 * must never be presented to the Bluetooth stack as a real address, 0 if it
 * looks like a real address.
 *
 * ChipId is the CHIP id -- 0x4388 for this part -- NOT the PCI device id.
 * Upstream reads it from `bcm4377->hw->id`, whose BCM4388 table entry is
 * `.id = 0x4388` (hci_bcm4377.c, bcm4377_hw_variants), while the PCI device
 * id 0x5f72 appears only in the pci_device_id table. This comment previously
 * said "the PCI device ID (e.g. 0x5f72)", which would have made the check
 * silently never match.
 */
#define APPLE_BCM_BT_CHIP_ID 0x4388u
int AppleBcmBtIsPlaceholderBdAddr(const uint8_t Addr[6], uint16_t ChipId);

/*
 * Builds the 6-byte payload for the vendor "Change address" HCI command
 * (opcode 0xfc01, hci_bcm4377.c bcm4377_hci_set_bdaddr()).
 */
void AppleBcmBtBuildSetBdAddrPayload(const uint8_t Addr[6], uint8_t Payload[6]);

#define APPLE_BCM_BT_HCI_OP_READ_BD_ADDR 0x1009u
#define APPLE_BCM_BT_HCI_OP_SET_BD_ADDR  0xfc01u
#define APPLE_BCM_BT_HCI_OP_CALIBRATION  0xfd97u
#define APPLE_BCM_BT_HCI_OP_PTB          0xfe0du

#endif
