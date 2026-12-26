/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_BLUETOOTH_MANIFEST_H
#define APPLE_BCM_BLUETOOTH_MANIFEST_H

/*
 * Consumer for the "schema_version": 2 J414s BCM4388 firmware package
 * manifest produced offline by tools/stage-j414s-wireless-firmware.py and
 * accepted by tools/validate-apple-bcm-wireless-firmware.py. Capturing the
 * manifest and its blobs requires live hardware (OTP + ADT calibration
 * capture) and is explicitly not this driver's job; this module is the
 * consumer so a capture drops in.
 *
 * This is a bounded, schema_version==2-specific JSON *scanner*, not a
 * general JSON parser: it looks for a fixed set of well-known keys and
 * extracts their string values by brace/quote matching. Any structural
 * deviation -- missing key, wrong type, truncated input, an escape it does
 * not understand -- fails closed (returns 0). It never partially trusts a
 * malformed manifest.
 *
 * IT DOES, HOWEVER, DECODE THE STANDARD JSON STRING ESCAPES.
 *
 * MEASURED 2026-07-31 on the J414s: this scanner used to `return 0` the
 * moment it saw a backslash anywhere inside a string value, on the theory
 * that "no field this scanner reads is expected to need one". That theory
 * was false. The manifest actually staged on the machine is the DEVICE form
 * emitted by tools/make-j414s-wireless-device-manifest.py, whose every
 * per-role "path" is an absolute NT object-manager path --
 * "\??\C:\NTASI\wireless\<name>" -- because AppleBcmWifi hands that field
 * straight to ZwCreateFile with no base directory and no DOS-to-NT
 * translation. In JSON every one of those separators is written "\\", so the
 * FIRST path this scanner touched contained an escape and the whole manifest
 * was rejected. AppleBcmWifi's own parser decodes escapes (JsonParseString in
 * AppleBcmWifiCore.c), which is exactly why the same bytes worked for Wi-Fi
 * and not for Bluetooth. The escape table below is the same one, so the two
 * consumers of one file can no longer disagree about what it says.
 *
 * Only the four Bluetooth-relevant roles and the otp.bluetooth_* /
 * pci.bluetooth fields are extracted; the manifest's Wi-Fi roles are
 * present in every real capture (the validator requires them) but are
 * ignored here.
 */

#include <stddef.h>
#include <stdint.h>

#define APPLE_BCM_BT_SHA256_DIGEST_SIZE 32u
#define APPLE_BCM_BT_MANIFEST_PATH_MAX 260u
#define APPLE_BCM_BT_MANIFEST_NAME_MAX 128u
#define APPLE_BCM_BT_MANIFEST_OTP_MAX 16u
#define APPLE_BCM_BT_MANIFEST_BOARD_MAX 48u

#define APPLE_BCM_BT_MANIFEST_EXPECTED_PCI "14e4:5f72"

void AppleBcmBtSha256(const uint8_t *Data, size_t Length,
                      uint8_t Digest[APPLE_BCM_BT_SHA256_DIGEST_SIZE]);
int AppleBcmBtSha256HexEqual(const uint8_t Digest[APPLE_BCM_BT_SHA256_DIGEST_SIZE],
                             const char *Hex);
int AppleBcmBtVerifyBlobSha256(const uint8_t *Data, size_t Length,
                               const char *ExpectedHex);

typedef struct _APPLE_BCM_BT_MANIFEST_ENTRY {
    char Path[APPLE_BCM_BT_MANIFEST_PATH_MAX];
    char SourceName[APPLE_BCM_BT_MANIFEST_NAME_MAX];
    char Sha256Hex[APPLE_BCM_BT_SHA256_DIGEST_SIZE * 2 + 1];
} APPLE_BCM_BT_MANIFEST_ENTRY;

typedef struct _APPLE_BCM_BT_MANIFEST {
    APPLE_BCM_BT_MANIFEST_ENTRY Firmware;
    APPLE_BCM_BT_MANIFEST_ENTRY Ptb;
    APPLE_BCM_BT_MANIFEST_ENTRY BeamformingCalibration;
    APPLE_BCM_BT_MANIFEST_ENTRY Calibration;
    char OtpStepping[APPLE_BCM_BT_MANIFEST_OTP_MAX];
    char OtpVendor[APPLE_BCM_BT_MANIFEST_OTP_MAX];
    char BoardType[APPLE_BCM_BT_MANIFEST_BOARD_MAX];
} APPLE_BCM_BT_MANIFEST;

/*
 * Which role an outcome is about. Deliberately a small stable numbering
 * rather than a string: it is persisted verbatim in the driver's
 * StartTelemetry record, which an offline reader decodes without this header.
 */
enum APPLE_BCM_BT_MANIFEST_ROLE {
    AppleBcmBtManifestRoleNone = 0,
    AppleBcmBtManifestRoleFirmware = 1,
    AppleBcmBtManifestRolePtb = 2,
    AppleBcmBtManifestRoleBfCalibration = 3,
    AppleBcmBtManifestRoleCalibration = 4,
};

/*
 * WHY THE PARSER REJECTED A MANIFEST.
 *
 * "Returns 0" was, for one whole bring-up cycle, indistinguishable from four
 * other failures upstream of it, and diagnosing which one had fired took a
 * full offline source audit. Every `return 0` below now names itself.
 */
enum APPLE_BCM_BT_MANIFEST_REJECT_REASON {
    AppleBcmBtManifestRejectNone = 0,
    AppleBcmBtManifestRejectBadArguments = 1,
    AppleBcmBtManifestRejectSchemaVersion = 2,
    AppleBcmBtManifestRejectPciBluetooth = 3,
    AppleBcmBtManifestRejectOtpStepping = 4,
    AppleBcmBtManifestRejectOtpVendor = 5,
    AppleBcmBtManifestRejectRoleAbsent = 6,
    AppleBcmBtManifestRejectRoleObject = 7,
    AppleBcmBtManifestRejectRolePath = 8,
    AppleBcmBtManifestRejectRoleSourceName = 9,
    AppleBcmBtManifestRejectRoleSha256 = 10,
};

typedef struct _APPLE_BCM_BT_MANIFEST_REJECT {
    uint8_t Reason; /* APPLE_BCM_BT_MANIFEST_REJECT_REASON */
    uint8_t Role;   /* APPLE_BCM_BT_MANIFEST_ROLE, 0 when not role-specific */
} APPLE_BCM_BT_MANIFEST_REJECT;

const char *AppleBcmBtManifestRejectReasonName(uint8_t Reason);
const char *AppleBcmBtManifestRoleName(uint8_t Role);

/*
 * Parses Json (as produced by stage-j414s-wireless-firmware.py resolve, or by
 * tools/make-j414s-wireless-device-manifest.py) into Manifest. Returns 1 only
 * if schema_version == 2, pci.bluetooth matches "14e4:5f72",
 * otp.bluetooth_stepping/otp.bluetooth_vendor are present and non-empty, and
 * all four required Bluetooth roles
 * (bluetooth_firmware/bluetooth_ptb/bluetooth_taurus_bf_calibration/
 * bluetooth_taurus_calibration) have non-empty path/source_name and a
 * syntactically valid 64-hex-digit sha256. Returns 0 on any deviation.
 *
 * The Ex form additionally reports WHICH check failed. Reject may be NULL.
 */
int AppleBcmBtParseManifestEx(const char *Json, size_t Length,
                              APPLE_BCM_BT_MANIFEST *Manifest,
                              APPLE_BCM_BT_MANIFEST_REJECT *Reject);
int AppleBcmBtParseManifest(const char *Json, size_t Length,
                            APPLE_BCM_BT_MANIFEST *Manifest);

/*
 * TRUE when a manifest entry's "path" is already an absolute NT
 * object-manager path and must therefore be handed to ZwCreateFile verbatim,
 * rather than appended to the package directory.
 *
 * MEASURED 2026-07-31: two manifest shapes exist and both are legitimate.
 * `stage-j414s-wireless-firmware.py resolve` writes BARE FILENAMES, because
 * its offline validator resolves each path under the package root.
 * `make-j414s-wireless-device-manifest.py` rewrites them to absolute NT form,
 * because AppleBcmWifi opens them with no base directory. This driver has to
 * accept whichever one is staged, so the path join consults this rather than
 * assuming either.
 */
int AppleBcmBtManifestPathIsAbsolute(const char *Path);

/*
 * WHAT THE DRIVER SOFTWARE KEY'S "FirmwarePackagePath" TURNED OUT TO NEED.
 *
 * The Bluetooth function reads a DIRECTORY from PLUGPLAY_REGKEY_DRIVER and
 * builds "<directory>\manifest.json" itself, where AppleBcmWifi reads a
 * complete file path and opens it verbatim. That single structural difference
 * is why the two functions can disagree about a correctly staged package: the
 * Wi-Fi side never concatenates, so nothing on the Wi-Fi side is sensitive to
 * what exactly the registry hands back, while the Bluetooth side splices a
 * separator and a filename onto it.
 *
 * Three properties of that registry value are NOT guaranteed by any contract
 * this project can point at, and all three silently produce an unopenable
 * name when they are wrong:
 *
 *   1. Whether the UNICODE_STRING that WdfRegistryQueryString ->
 *      WdfStringGetUnicodeString yields has the REG_SZ terminator INSIDE its
 *      Length. The KMDF header this driver compiles against
 *      (wdk-arm64-26100.6584/.../wdf/kmdf/1.33/wdfregistry.h:434-465) declares
 *      only the prototype; the behaviour lives in Wdf01000.sys and is not
 *      stated in the API contract. If the terminator IS included, appending
 *      "\manifest.json" produces the name
 *      "\??\C:\NTASI\wireless<NUL>\manifest.json", which the object manager
 *      cannot resolve -- and which prints identically to the correct path in
 *      any %wZ log line, because the log stops at the NUL.
 *   2. Whether an operator (or a future INF edit) left a trailing separator,
 *      which yields "...\wireless\\manifest.json".
 *   3. Whether the value is an NT object-manager path at all. ZwCreateFile is
 *      called with no RootDirectory, so the natural Win32 form
 *      "C:\NTASI\wireless" -- which is exactly what the generator's own
 *      install .cmd copies files to, and therefore the form an operator is
 *      most likely to type -- cannot open and fails with a status that says
 *      nothing about which of these three it was.
 *
 * This normaliser makes all three answerable instead of guessed. It works on
 * UTF-16 code units rather than WCHAR so the host test runner builds it
 * unchanged (the host's wchar_t is 32-bit; MSVC's WCHAR is not).
 */
enum APPLE_BCM_BT_PACKAGE_PATH_FLAG {
    /* One or more trailing U+0000 code units were inside the reported length
     * and had to be removed. Observing this bit on hardware answers question
     * (1) above from the persisted record alone. */
    AppleBcmBtPackagePathFlagTrailingNulTrimmed = 0x01u,
    /* One or more trailing '\' were removed so the join cannot double it. */
    AppleBcmBtPackagePathFlagTrailingSeparatorTrimmed = 0x02u,
    /* The remainder begins "\??\" or "\Device\", the two prefixes the object
     * manager resolves without a RootDirectory. Same rule as
     * AppleBcmBtManifestPathIsAbsolute, deliberately: one definition of
     * "openable" governs both the package directory and every role path. */
    AppleBcmBtPackagePathFlagNtObjectForm = 0x04u,
    /* Nothing was left. */
    AppleBcmBtPackagePathFlagEmpty = 0x08u,
};

/*
 * Trims trailing NULs and separators from Path in place and reports what it
 * had to change through Flags (a bitwise OR of APPLE_BCM_BT_PACKAGE_PATH_FLAG;
 * may be NULL). Returns the resulting length in UTF-16 code units. Path is NOT
 * NUL-terminated by this function -- callers hold a counted UNICODE_STRING,
 * not a C string -- and Path may be NULL only when Length is 0.
 */
size_t AppleBcmBtNormalizePackageDirectory(uint16_t *Path, size_t Length,
                                           uint8_t *Flags);

/*
 * Fails closed unless both the manifest's own otp.bluetooth_stepping/vendor
 * and the OTP actually read from the live device agree (case-insensitive).
 * This is the same "verify complete profile provenance before launch"
 * discipline already used elsewhere in this project: a manifest resolved
 * for a different unit's OTP must never be accepted.
 */
int AppleBcmBtManifestMatchesOtp(const APPLE_BCM_BT_MANIFEST *Manifest,
                                 const char *LiveStepping,
                                 const char *LiveVendor);

#endif
