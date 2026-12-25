/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiCore.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

/* Generated fixtures: every SHA-256 string below is a placeholder
 * (repeated single digit, 64 chars) chosen only to satisfy the
 * schema's format check; AppleBcmWifiManifestParse never hashes file
 * contents itself (that is AppleBcmWifiManifestVerifyRole, tested
 * separately), so a placeholder digest is fine here. */
static const char kValidManifestJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kWrongSchemaVersionJson[] =
    "{\"schema_version\": 1, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kWrongMachineJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J316s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kWrongPciJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:0000\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kBadOtpTokenJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"bad module\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kBadOtpRevisionJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"CC\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kBadOtpVersionJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"43\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kExtraOtpFieldJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\", \"extra_field\": \"x\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kMismatchedFirmwareSourceJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-B0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kMissingRoleJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kBadNvramSourceNameJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"not-a-tokara-name.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kMismatchedNvramModuleJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WRONG_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kBadBluetoothSteppingJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388B0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kBadFixedSourceNameJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"wrong.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kBadShaLengthJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"abcd\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}]}";

static const char kDuplicateRoleJson[] =
    "{\"schema_version\": 2, \"machine\": {\"target\": \"J414s\", \"compatible\": \"apple,j414s\", \"board_type\": \"apple,tokara\"}, \"pci\": {\"wifi\": \"14e4:4434\", \"bluetooth\": \"14e4:5f72\", \"chip\": \"BCM4388\"}, \"otp\": {\"wifi_chip_revision\": \"C0\", \"wifi_module\": \"WLMT\", \"wifi_vendor\": \"u\", \"wifi_version\": \"4.3\", \"antenna_sku\": \"X3\", \"bluetooth_stepping\": \"c0\", \"bluetooth_vendor\": \"u\"}, \"firmware_source\": {\"wifi_family\": \"C-4388__s-C0\"}, \"files\": [{\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}, {\"role\": \"wifi_nvram\", \"path\": \"a.txt\", \"source_name\": \"P-tokara-X3_M-WLMT_V-u__m-4.3.txt\", \"sha256\": \"1111111111111111111111111111111111111111111111111111111111111111\"}, {\"role\": \"wifi_clm\", \"path\": \"a.clmb\", \"source_name\": \"tokara.clmb\", \"sha256\": \"2222222222222222222222222222222222222222222222222222222222222222\"}, {\"role\": \"wifi_txcap\", \"path\": \"a.txcb\", \"source_name\": \"tokara.txcb\", \"sha256\": \"3333333333333333333333333333333333333333333333333333333333333333\"}, {\"role\": \"wifi_calibration_msf\", \"path\": \"a.bin\", \"source_name\": \"wifi-calibration-msf.bin\", \"sha256\": \"4444444444444444444444444444444444444444444444444444444444444444\"}, {\"role\": \"bluetooth_firmware\", \"path\": \"b.bin\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.bin\", \"sha256\": \"5555555555555555555555555555555555555555555555555555555555555555\"}, {\"role\": \"bluetooth_ptb\", \"path\": \"b.ptb\", \"source_name\": \"BCM4388C0_FinalV3_Tokara_USI_K_R.ptb\", \"sha256\": \"6666666666666666666666666666666666666666666666666666666666666666\"}, {\"role\": \"bluetooth_taurus_bf_calibration\", \"path\": \"c.bin\", \"source_name\": \"bluetooth-taurus-calibration-bf.bin\", \"sha256\": \"7777777777777777777777777777777777777777777777777777777777777777\"}, {\"role\": \"bluetooth_taurus_calibration\", \"path\": \"d.bin\", \"source_name\": \"bluetooth-taurus-calibration.bin\", \"sha256\": \"8888888888888888888888888888888888888888888888888888888888888888\"}, {\"role\": \"wifi_firmware\", \"path\": \"a.trx\", \"source_name\": \"tokara.trx\", \"sha256\": \"0000000000000000000000000000000000000000000000000000000000000000\"}]}";

static void
ExpectInvalid(const char *json, const char *label)
{
    struct apple_bcm_wifi_manifest manifest;
    char error[APPLE_BCM_WIFI_MANIFEST_ERROR_MAX];
    int ok;

    memset(error, 0, sizeof(error));
    ok = AppleBcmWifiManifestParse(json, strlen(json), &manifest, error,
                                   sizeof(error));
    CHECK(ok == 0, label);
}

static void
TestValidManifest(void)
{
    struct apple_bcm_wifi_manifest manifest;
    char error[APPLE_BCM_WIFI_MANIFEST_ERROR_MAX];
    const struct apple_bcm_wifi_manifest_file *file;
    int ok;

    memset(error, 0, sizeof(error));
    ok = AppleBcmWifiManifestParse(kValidManifestJson,
                                   strlen(kValidManifestJson), &manifest,
                                   error, sizeof(error));
    CHECK(ok == 1, "a fully valid schema-2 manifest parses");
    if (!ok) {
        fprintf(stderr, "  error: %s\n", error);
        return;
    }
    CHECK(manifest.schema_version == 2, "schema_version decodes");
    CHECK(strcmp(manifest.otp_wifi_module, "WLMT") == 0,
          "otp.wifi_module decodes");

    file = AppleBcmWifiManifestGetFile(&manifest,
                                       APPLE_BCM_WIFI_ROLE_WIFI_FIRMWARE);
    CHECK(file != NULL && strcmp(file->path, "a.trx") == 0,
          "wifi_firmware role resolves to its path");
    file = AppleBcmWifiManifestGetFile(&manifest,
                                       APPLE_BCM_WIFI_ROLE_WIFI_SIGNATURE);
    CHECK(file == NULL,
          "the optional wifi_signature role is absent and resolves to NULL");
}

static int
ReplaceAll(char *Buffer, size_t Capacity, const char *From, const char *To)
{
    size_t from_len = strlen(From);
    size_t to_len = strlen(To);
    char *hit;

    while ((hit = strstr(Buffer, From)) != NULL) {
        size_t tail = strlen(hit + from_len);
        size_t used = strlen(Buffer);

        if (used - from_len + to_len + 1u > Capacity)
            return 0;
        memmove(hit + to_len, hit + from_len, tail + 1u);
        memcpy(hit, To, to_len);
    }
    return 1;
}

static void
TestJ316sManifest(void)
{
    static const struct {
        const char *from;
        const char *to;
    } replacements[] = {
        {"J414s", "J316s"},
        {"apple,j414s", "apple,j316s"},
        {"apple,tokara", "apple,madagascar"},
        {"14e4:4434", "14e4:4433"},
        {"14e4:5f72", "14e4:5f71"},
        {"BCM4388", "BCM4387"},
        {"C-4388__s-C0", "C-4387__s-C2"},
        {"\"wifi_chip_revision\": \"C0\"", "\"wifi_chip_revision\": \"C2\""},
        {"tokara.trx", "madagascar.trx"},
        {"tokara.clmb", "madagascar.clmb"},
        {"tokara.txcb", "madagascar.txcb"},
        {"P-tokara-X3", "P-madagascar-X3"},
        {"Tokara_USI", "Madagascar_USI"},
    };
    struct apple_bcm_wifi_manifest manifest;
    char error[APPLE_BCM_WIFI_MANIFEST_ERROR_MAX];
    char json[8192];
    size_t i;
    int ok;

    memset(json, 0, sizeof(json));
    if (strlen(kValidManifestJson) + 1u > sizeof(json)) {
        CHECK(0, "J316s fixture fits the test buffer");
        return;
    }
    memcpy(json, kValidManifestJson, strlen(kValidManifestJson) + 1u);
    for (i = 0; i < sizeof(replacements) / sizeof(replacements[0]); i++) {
        if (!ReplaceAll(json, sizeof(json), replacements[i].from,
                        replacements[i].to)) {
            CHECK(0, "J316s fixture replacement fits the test buffer");
            return;
        }
    }
    memset(error, 0, sizeof(error));
    ok = AppleBcmWifiManifestParse(json, strlen(json), &manifest, error,
                                   sizeof(error));
    CHECK(ok == 1, "a J316s/BCM4387 schema-2 manifest parses");
    if (!ok) {
        fprintf(stderr, "  error: %s\n", error);
        return;
    }
    CHECK(strcmp(manifest.pci_chip, "BCM4387") == 0,
          "J316s manifest keeps BCM4387 identity");
    CHECK(strcmp(manifest.machine_board_type, "apple,madagascar") == 0,
          "J316s manifest keeps the madagascar board");
    CHECK(strcmp(manifest.firmware_source_wifi_family, "C-4387__s-C2") == 0,
          "J316s manifest keeps the C-4387 family");
}

static void
TestInvalidVariants(void)
{
    ExpectInvalid(kWrongSchemaVersionJson, "schema_version != 2 is rejected");
    ExpectInvalid(kWrongMachineJson, "wrong machine.target is rejected");
    ExpectInvalid(kWrongPciJson, "wrong pci.wifi is rejected");
    ExpectInvalid(kBadOtpTokenJson,
                 "a non-alphanumeric otp.wifi_module is rejected");
    ExpectInvalid(kBadOtpRevisionJson,
                 "a two-letter (non letter+digit) chip revision is rejected");
    ExpectInvalid(kBadOtpVersionJson,
                 "a wifi_version without a '.' is rejected");
    ExpectInvalid(kExtraOtpFieldJson,
                 "an unknown key inside otp{} is rejected (exact key set)");
    ExpectInvalid(kMismatchedFirmwareSourceJson,
                 "firmware_source.wifi_family not matching the captured "
                 "revision is rejected");
    ExpectInvalid(kMissingRoleJson, "a missing required role is rejected");
    ExpectInvalid(kBadNvramSourceNameJson,
                 "a non-Tokara wifi_nvram source_name is rejected");
    ExpectInvalid(kMismatchedNvramModuleJson,
                 "a wifi_nvram source_name whose module doesn't match "
                 "otp.wifi_module is rejected");
    ExpectInvalid(kBadBluetoothSteppingJson,
                 "a bluetooth_firmware source_name whose stepping doesn't "
                 "match otp.bluetooth_stepping is rejected");
    ExpectInvalid(kBadFixedSourceNameJson,
                 "a fixed-name role (wifi_clm) with the wrong source_name "
                 "is rejected");
    ExpectInvalid(kBadShaLengthJson,
                 "a non-64-character sha256 field is rejected");
    ExpectInvalid(kDuplicateRoleJson, "a duplicate role entry is rejected");
}

static void
TestMalformedJsonFailsClosed(void)
{
    ExpectInvalid("", "an empty buffer is rejected");
    ExpectInvalid("not json at all", "non-JSON input is rejected");
    ExpectInvalid("{", "an unterminated object is rejected");
    ExpectInvalid("[]", "a top-level array instead of object is rejected");
    ExpectInvalid("{\"schema_version\": 2,}",
                 "a trailing comma is rejected (strict JSON)");
    /* A deeply nested unknown-key value must not blow the stack; it should
     * simply fail once past the bounded depth. */
    {
        static const char prefix[] = "{\"unknown\":";
        char deep[4096];
        size_t i;
        size_t pos = sizeof(prefix) - 1;

        memcpy(deep, prefix, pos);
        for (i = 0; i < 64; i++)
            deep[pos++] = '[';
        for (i = 0; i < 64; i++)
            deep[pos++] = ']';
        deep[pos++] = '}';
        deep[pos] = '\0';
        ExpectInvalid(deep, "excessive nesting depth fails closed, not a "
                            "stack overflow");
    }
}

static void
TestVerifyRoleHashing(void)
{
    struct apple_bcm_wifi_manifest manifest;
    char error[APPLE_BCM_WIFI_MANIFEST_ERROR_MAX];
    const struct apple_bcm_wifi_manifest_file *file;
    struct apple_bcm_wifi_sha256_context ctx;
    uint8_t digest[32];
    char hex[65];
    static const char kPayload[] = "pretend firmware bytes";
    struct apple_bcm_wifi_manifest_file syntheticFile;
    size_t i;

    memset(error, 0, sizeof(error));
    CHECK(AppleBcmWifiManifestParse(kValidManifestJson,
                                    strlen(kValidManifestJson), &manifest,
                                    error, sizeof(error)) == 1,
          "manifest parses for the hashing test");
    file = AppleBcmWifiManifestGetFile(&manifest,
                                       APPLE_BCM_WIFI_ROLE_WIFI_FIRMWARE);
    CHECK(file != NULL, "wifi_firmware role resolves for the hashing test");

    /* Compute the real hash of kPayload and build a synthetic role entry
     * with it, to prove VerifyRole actually hashes rather than always
     * accepting/rejecting. */
    AppleBcmWifiSha256Init(&ctx);
    AppleBcmWifiSha256Update(&ctx, kPayload, sizeof(kPayload) - 1);
    AppleBcmWifiSha256Final(&ctx, digest);
    {
        static const char hexDigits[] = "0123456789abcdef";
        for (i = 0; i < 32; i++) {
            hex[i * 2] = hexDigits[digest[i] >> 4];
            hex[i * 2 + 1] = hexDigits[digest[i] & 0xfu];
        }
        hex[64] = '\0';
    }
    memset(&syntheticFile, 0, sizeof(syntheticFile));
    syntheticFile.present = 1;
    memcpy(syntheticFile.sha256_hex, hex, sizeof(hex));

    CHECK(AppleBcmWifiManifestVerifyRole(&syntheticFile, kPayload,
                                         sizeof(kPayload) - 1) == 1,
          "VerifyRole accepts data matching its recorded hash");
    CHECK(AppleBcmWifiManifestVerifyRole(&syntheticFile, "different bytes!!",
                                         17) == 0,
          "VerifyRole rejects data not matching its recorded hash");
    CHECK(AppleBcmWifiManifestVerifyRole(NULL, kPayload, sizeof(kPayload) - 1) ==
              0,
          "VerifyRole rejects a NULL file entry");
}

int
main(void)
{
    TestValidManifest();
    TestJ316sManifest();
    TestInvalidVariants();
    TestMalformedJsonFailsClosed();
    TestVerifyRoleHashing();

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmWifiManifestTests: all tests passed\n");
    return 0;
}
