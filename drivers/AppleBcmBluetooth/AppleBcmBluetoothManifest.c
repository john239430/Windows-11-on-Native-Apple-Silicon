/* SPDX-License-Identifier: MIT */
#include "AppleBcmBluetoothManifest.h"

#include <string.h>

/* ---------------------------------------------------------------------- *
 * SHA-256 (FIPS 180-4). Self-contained: no CRT/BCrypt dependency, so it
 * compiles identically for the host test runner and the /kernel build.
 * ---------------------------------------------------------------------- */

static const uint32_t AppleBcmBtSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
    0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
    0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
    0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
    0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
    0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
    0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
    0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static uint32_t
AppleBcmBtSha256Ror(uint32_t Value, uint32_t Bits)
{
    return (Value >> Bits) | (Value << (32u - Bits));
}

static void
AppleBcmBtSha256Block(uint32_t State[8], const uint8_t Block[64])
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h;
    uint32_t i;

    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)Block[i * 4] << 24) |
               ((uint32_t)Block[i * 4 + 1] << 16) |
               ((uint32_t)Block[i * 4 + 2] << 8) |
               ((uint32_t)Block[i * 4 + 3]);
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = AppleBcmBtSha256Ror(w[i - 15], 7) ^
                      AppleBcmBtSha256Ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = AppleBcmBtSha256Ror(w[i - 2], 17) ^
                      AppleBcmBtSha256Ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = State[0];
    b = State[1];
    c = State[2];
    d = State[3];
    e = State[4];
    f = State[5];
    g = State[6];
    h = State[7];

    for (i = 0; i < 64; i++) {
        uint32_t s1 = AppleBcmBtSha256Ror(e, 6) ^ AppleBcmBtSha256Ror(e, 11) ^
                      AppleBcmBtSha256Ror(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t temp1 = h + s1 + ch + AppleBcmBtSha256K[i] + w[i];
        uint32_t s0 = AppleBcmBtSha256Ror(a, 2) ^ AppleBcmBtSha256Ror(a, 13) ^
                      AppleBcmBtSha256Ror(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    State[0] += a;
    State[1] += b;
    State[2] += c;
    State[3] += d;
    State[4] += e;
    State[5] += f;
    State[6] += g;
    State[7] += h;
}

void
AppleBcmBtSha256(const uint8_t *Data, size_t Length,
                 uint8_t Digest[APPLE_BCM_BT_SHA256_DIGEST_SIZE])
{
    uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    size_t offset = 0;
    uint64_t bitLength = (uint64_t)Length * 8u;
    uint8_t tail[128];
    size_t tailLength;
    uint32_t i;

    if (Digest == NULL)
        return;
    if (Data == NULL && Length != 0) {
        memset(Digest, 0, APPLE_BCM_BT_SHA256_DIGEST_SIZE);
        return;
    }

    while (Length - offset >= 64) {
        AppleBcmBtSha256Block(state, &Data[offset]);
        offset += 64;
    }

    tailLength = Length - offset;
    if (tailLength > 0)
        memcpy(tail, &Data[offset], tailLength);
    tail[tailLength++] = 0x80u;

    if (tailLength > 56) {
        while (tailLength < 128)
            tail[tailLength++] = 0;
        AppleBcmBtSha256Block(state, tail);
        tailLength = 0;
    }
    while (tailLength < 56)
        tail[tailLength++] = 0;
    for (i = 0; i < 8; i++)
        tail[56 + i] = (uint8_t)(bitLength >> (56 - i * 8));
    AppleBcmBtSha256Block(state, tail);

    for (i = 0; i < 8; i++) {
        Digest[i * 4] = (uint8_t)(state[i] >> 24);
        Digest[i * 4 + 1] = (uint8_t)(state[i] >> 16);
        Digest[i * 4 + 2] = (uint8_t)(state[i] >> 8);
        Digest[i * 4 + 3] = (uint8_t)state[i];
    }
}

static int
AppleBcmBtHexNibble(char Ch, uint8_t *Nibble)
{
    if (Ch >= '0' && Ch <= '9') {
        *Nibble = (uint8_t)(Ch - '0');
        return 1;
    }
    if (Ch >= 'a' && Ch <= 'f') {
        *Nibble = (uint8_t)(Ch - 'a' + 10);
        return 1;
    }
    if (Ch >= 'A' && Ch <= 'F') {
        *Nibble = (uint8_t)(Ch - 'A' + 10);
        return 1;
    }
    return 0;
}

int
AppleBcmBtSha256HexEqual(const uint8_t Digest[APPLE_BCM_BT_SHA256_DIGEST_SIZE],
                         const char *Hex)
{
    size_t i;

    if (Digest == NULL || Hex == NULL)
        return 0;
    if (strlen(Hex) != APPLE_BCM_BT_SHA256_DIGEST_SIZE * 2)
        return 0;

    for (i = 0; i < APPLE_BCM_BT_SHA256_DIGEST_SIZE; i++) {
        uint8_t hi;
        uint8_t lo;

        if (!AppleBcmBtHexNibble(Hex[i * 2], &hi) ||
            !AppleBcmBtHexNibble(Hex[i * 2 + 1], &lo))
            return 0;
        if (Digest[i] != (uint8_t)((hi << 4) | lo))
            return 0;
    }
    return 1;
}

int
AppleBcmBtVerifyBlobSha256(const uint8_t *Data, size_t Length,
                           const char *ExpectedHex)
{
    uint8_t digest[APPLE_BCM_BT_SHA256_DIGEST_SIZE];

    if (Data == NULL || ExpectedHex == NULL)
        return 0;
    AppleBcmBtSha256(Data, Length, digest);
    return AppleBcmBtSha256HexEqual(digest, ExpectedHex);
}

/* ---------------------------------------------------------------------- *
 * Bounded schema_version==2 manifest scanner.
 * ---------------------------------------------------------------------- */

static int
AppleBcmBtIsHexDigit(char Ch)
{
    uint8_t nibble;

    return AppleBcmBtHexNibble(Ch, &nibble);
}

/* Finds the first occurrence of a quoted key ("Key") in [Json, Json+Length)
 * starting at or after From, and returns the offset immediately after the
 * closing quote of the key, or (size_t)-1 if not found. */
static size_t
AppleBcmBtFindKey(const char *Json, size_t Length, size_t From,
                  const char *Key)
{
    size_t keyLen = strlen(Key);
    size_t i;

    if (keyLen + 2 > Length)
        return (size_t)-1;

    for (i = From; i + keyLen + 2 <= Length; i++) {
        if (Json[i] != '"')
            continue;
        if (memcmp(&Json[i + 1], Key, keyLen) != 0)
            continue;
        if (Json[i + 1 + keyLen] != '"')
            continue;
        return i + 1 + keyLen + 1;
    }
    return (size_t)-1;
}

/* After a key and its ':', extracts the following quoted string value into
 * Out (bounded, NUL-terminated), DECODING the standard JSON string escapes.
 *
 * The escape table is deliberately identical to JsonParseString() in
 * drivers/AppleBcmWifi/AppleBcmWifiCore.c. Both functions consume the same
 * manifest file, and when they disagreed about whether "\\" was legal the
 * result was a Bluetooth function that failed to start on a package the Wi-Fi
 * function loaded happily. \u is still refused: nothing in this schema is
 * non-ASCII, and a half-implemented \u would be worse than none. */
static int
AppleBcmBtExtractStringValue(const char *Json, size_t Length, size_t KeyEnd,
                             char *Out, size_t OutSize)
{
    size_t pos = KeyEnd;
    size_t written = 0;

    if (OutSize == 0)
        return 0;

    while (pos < Length && Json[pos] != ':')
        pos++;
    if (pos >= Length)
        return 0;
    pos++;
    while (pos < Length && (Json[pos] == ' ' || Json[pos] == '\t' ||
                            Json[pos] == '\n' || Json[pos] == '\r'))
        pos++;
    if (pos >= Length || Json[pos] != '"')
        return 0;
    pos++;

    for (;;) {
        char ch;

        if (pos >= Length)
            return 0; /* unterminated string */
        ch = Json[pos++];
        if (ch == '"') {
            Out[written] = '\0';
            return 1;
        }
        if (ch == '\\') {
            char escape;

            if (pos >= Length)
                return 0;
            escape = Json[pos++];
            switch (escape) {
            case '"':  ch = '"';  break;
            case '\\': ch = '\\'; break;
            case '/':  ch = '/';  break;
            case 'b':  ch = '\b'; break;
            case 'f':  ch = '\f'; break;
            case 'n':  ch = '\n'; break;
            case 'r':  ch = '\r'; break;
            case 't':  ch = '\t'; break;
            default:   return 0; /* \u and anything else: fail closed */
            }
        } else if ((unsigned char)ch < 0x20u) {
            return 0; /* a raw control character is not legal inside a string */
        }
        if (written + 1 >= OutSize)
            return 0; /* would truncate: reject rather than silently cut */
        Out[written++] = ch;
    }
}

/* Advances past a complete string literal whose opening quote is at Index,
 * honouring backslash escapes. Returns the index of the closing quote, or
 * (size_t)-1 if the literal is unterminated. Used by the object-boundary walk
 * so a '{', '}' or '"' that lives INSIDE a value can never move a role
 * object's boundary -- now that escapes are decoded, string contents are
 * genuinely arbitrary and the brace counter must not read them as syntax. */
static size_t
AppleBcmBtSkipStringLiteral(const char *Json, size_t Length, size_t Index)
{
    size_t pos = Index + 1;

    while (pos < Length) {
        if (Json[pos] == '\\') {
            pos += 2;
            continue;
        }
        if (Json[pos] == '"')
            return pos;
        pos++;
    }
    return (size_t)-1;
}

/* Extracts an unquoted small integer value (used only for schema_version). */
static int
AppleBcmBtExtractIntValue(const char *Json, size_t Length, size_t KeyEnd,
                          long *Out)
{
    size_t pos = KeyEnd;
    long value = 0;
    int negative = 0;
    int sawDigit = 0;

    while (pos < Length && Json[pos] != ':')
        pos++;
    if (pos >= Length)
        return 0;
    pos++;
    while (pos < Length && (Json[pos] == ' ' || Json[pos] == '\t'))
        pos++;
    if (pos < Length && Json[pos] == '-') {
        negative = 1;
        pos++;
    }
    while (pos < Length && Json[pos] >= '0' && Json[pos] <= '9') {
        value = value * 10 + (Json[pos] - '0');
        sawDigit = 1;
        pos++;
    }
    if (!sawDigit)
        return 0;
    *Out = negative ? -value : value;
    return 1;
}

/* Finds a "role" entry's containing JSON object (delimited by the innermost
 * '{'/'}' pair that encloses the "role":"<Role>" pair) and extracts
 * path/source_name/sha256 from within that object substring only, so a
 * same-named key belonging to a different role's object can never leak in. */
static int
AppleBcmBtExtractRoleEntry(const char *Json, size_t Length, const char *Role,
                          APPLE_BCM_BT_MANIFEST_ENTRY *Entry, uint8_t *Reason)
{
    size_t roleTagPos;
    size_t objStart;
    size_t objEnd;
    size_t depth;
    size_t i;
    size_t pathKeyEnd;
    size_t sourceKeyEnd;
    size_t shaKeyEnd;

    *Reason = (uint8_t)AppleBcmBtManifestRejectRoleAbsent;

    /* Locate `"role"` then confirm the following value is exactly Role. */
    roleTagPos = AppleBcmBtFindKey(Json, Length, 0, "role");
    while (roleTagPos != (size_t)-1) {
        char roleValue[64];

        if (AppleBcmBtExtractStringValue(Json, Length, roleTagPos, roleValue,
                                         sizeof(roleValue)) &&
            strcmp(roleValue, Role) == 0)
            break;
        roleTagPos = AppleBcmBtFindKey(Json, Length, roleTagPos, "role");
    }
    if (roleTagPos == (size_t)-1)
        return 0;

    *Reason = (uint8_t)AppleBcmBtManifestRejectRoleObject;

    /* Walk backwards to the enclosing '{'. */
    objStart = roleTagPos;
    while (objStart > 0 && Json[objStart] != '{')
        objStart--;
    if (Json[objStart] != '{')
        return 0;

    /* Walk forward with brace depth tracking to find the matching '}',
     * stepping over whole string literals so their contents are never read
     * as structure. */
    depth = 0;
    objEnd = (size_t)-1;
    for (i = objStart; i < Length; i++) {
        if (Json[i] == '"') {
            size_t closing = AppleBcmBtSkipStringLiteral(Json, Length, i);

            if (closing == (size_t)-1)
                return 0;
            i = closing;
            continue;
        }
        if (Json[i] == '{')
            depth++;
        else if (Json[i] == '}') {
            depth--;
            if (depth == 0) {
                objEnd = i;
                break;
            }
        }
    }
    if (objEnd == (size_t)-1)
        return 0;

    memset(Entry, 0, sizeof(*Entry));

    *Reason = (uint8_t)AppleBcmBtManifestRejectRolePath;
    pathKeyEnd = AppleBcmBtFindKey(Json, objEnd, objStart, "path");
    if (pathKeyEnd == (size_t)-1 ||
        !AppleBcmBtExtractStringValue(Json, objEnd, pathKeyEnd, Entry->Path,
                                      sizeof(Entry->Path)) ||
        Entry->Path[0] == '\0')
        return 0;

    *Reason = (uint8_t)AppleBcmBtManifestRejectRoleSourceName;
    sourceKeyEnd = AppleBcmBtFindKey(Json, objEnd, objStart, "source_name");
    if (sourceKeyEnd == (size_t)-1 ||
        !AppleBcmBtExtractStringValue(Json, objEnd, sourceKeyEnd,
                                      Entry->SourceName,
                                      sizeof(Entry->SourceName)) ||
        Entry->SourceName[0] == '\0')
        return 0;

    *Reason = (uint8_t)AppleBcmBtManifestRejectRoleSha256;
    shaKeyEnd = AppleBcmBtFindKey(Json, objEnd, objStart, "sha256");
    if (shaKeyEnd == (size_t)-1 ||
        !AppleBcmBtExtractStringValue(Json, objEnd, shaKeyEnd,
                                      Entry->Sha256Hex,
                                      sizeof(Entry->Sha256Hex)))
        return 0;
    if (strlen(Entry->Sha256Hex) != APPLE_BCM_BT_SHA256_DIGEST_SIZE * 2)
        return 0;
    for (i = 0; i < strlen(Entry->Sha256Hex); i++) {
        if (!AppleBcmBtIsHexDigit(Entry->Sha256Hex[i]))
            return 0;
    }

    *Reason = (uint8_t)AppleBcmBtManifestRejectNone;
    return 1;
}

const char *
AppleBcmBtManifestRejectReasonName(uint8_t Reason)
{
    switch (Reason) {
    case AppleBcmBtManifestRejectNone:
        return "none";
    case AppleBcmBtManifestRejectBadArguments:
        return "bad-arguments";
    case AppleBcmBtManifestRejectSchemaVersion:
        return "schema_version is absent or is not 2";
    case AppleBcmBtManifestRejectPciBluetooth:
        return "pci.bluetooth is absent or is not " APPLE_BCM_BT_MANIFEST_EXPECTED_PCI;
    case AppleBcmBtManifestRejectOtpStepping:
        return "otp.bluetooth_stepping is absent or empty";
    case AppleBcmBtManifestRejectOtpVendor:
        return "otp.bluetooth_vendor is absent or empty";
    case AppleBcmBtManifestRejectRoleAbsent:
        return "the role has no entry in files[]";
    case AppleBcmBtManifestRejectRoleObject:
        return "the role's entry is not a well-formed object";
    case AppleBcmBtManifestRejectRolePath:
        return "the role's \"path\" is absent, empty, over-long, or uses an "
               "escape this scanner refuses";
    case AppleBcmBtManifestRejectRoleSourceName:
        return "the role's \"source_name\" is absent, empty or over-long";
    case AppleBcmBtManifestRejectRoleSha256:
        return "the role's \"sha256\" is absent or is not 64 hex digits";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtManifestRoleName(uint8_t Role)
{
    switch (Role) {
    case AppleBcmBtManifestRoleNone:
        return "-";
    case AppleBcmBtManifestRoleFirmware:
        return "bluetooth_firmware";
    case AppleBcmBtManifestRolePtb:
        return "bluetooth_ptb";
    case AppleBcmBtManifestRoleBfCalibration:
        return "bluetooth_taurus_bf_calibration";
    case AppleBcmBtManifestRoleCalibration:
        return "bluetooth_taurus_calibration";
    default:
        return "unknown";
    }
}

int
AppleBcmBtManifestPathIsAbsolute(const char *Path)
{
    if (Path == NULL)
        return 0;
    /* The two prefixes the object manager understands without a base
     * directory. "\??\" is the per-session DOS-device link (what
     * make-j414s-wireless-device-manifest.py emits); "\Device\" is a direct
     * device path. Anything else is treated as relative to the package
     * directory. */
    if (strncmp(Path, "\\??\\", 4) == 0)
        return 1;
    if (strncmp(Path, "\\Device\\", 8) == 0)
        return 1;
    return 0;
}

/* True when the first units of Path spell Prefix (an ASCII literal). Compared
 * unit by unit against plain char so no wide string literal is needed and the
 * host and kernel builds agree byte for byte. */
static int
AppleBcmBtPathHasAsciiPrefix(const uint16_t *Path, size_t Length,
                             const char *Prefix)
{
    size_t i;

    for (i = 0; Prefix[i] != '\0'; i++) {
        if (i >= Length)
            return 0;
        if (Path[i] != (uint16_t)(unsigned char)Prefix[i])
            return 0;
    }
    return 1;
}

size_t
AppleBcmBtNormalizePackageDirectory(uint16_t *Path, size_t Length,
                                    uint8_t *Flags)
{
    uint8_t flags = 0;

    if (Flags != NULL)
        *Flags = 0;
    if (Path == NULL)
        return 0;

    /*
     * A single loop rather than one pass per character class, because the two
     * can interleave: a REG_SZ written as "...\wireless\" arrives as
     * '\' followed by the terminator, and trimming only the terminator would
     * leave the separator to be doubled by the join.
     */
    while (Length > 0) {
        uint16_t last = Path[Length - 1];

        if (last == 0u) {
            flags |= (uint8_t)AppleBcmBtPackagePathFlagTrailingNulTrimmed;
        } else if (last == (uint16_t)'\\') {
            flags |=
                (uint8_t)AppleBcmBtPackagePathFlagTrailingSeparatorTrimmed;
        } else {
            break;
        }
        Length--;
    }

    if (Length == 0)
        flags |= (uint8_t)AppleBcmBtPackagePathFlagEmpty;
    else if (AppleBcmBtPathHasAsciiPrefix(Path, Length, "\\??\\") ||
             AppleBcmBtPathHasAsciiPrefix(Path, Length, "\\Device\\"))
        flags |= (uint8_t)AppleBcmBtPackagePathFlagNtObjectForm;

    if (Flags != NULL)
        *Flags = flags;
    return Length;
}

int
AppleBcmBtParseManifestEx(const char *Json, size_t Length,
                          APPLE_BCM_BT_MANIFEST *Manifest,
                          APPLE_BCM_BT_MANIFEST_REJECT *Reject)
{
    static const struct {
        const char *Name;
        uint8_t Role;
        size_t EntryOffset;
    } kRoles[] = {
        { "bluetooth_firmware", (uint8_t)AppleBcmBtManifestRoleFirmware,
          offsetof(APPLE_BCM_BT_MANIFEST, Firmware) },
        { "bluetooth_ptb", (uint8_t)AppleBcmBtManifestRolePtb,
          offsetof(APPLE_BCM_BT_MANIFEST, Ptb) },
        { "bluetooth_taurus_bf_calibration",
          (uint8_t)AppleBcmBtManifestRoleBfCalibration,
          offsetof(APPLE_BCM_BT_MANIFEST, BeamformingCalibration) },
        { "bluetooth_taurus_calibration",
          (uint8_t)AppleBcmBtManifestRoleCalibration,
          offsetof(APPLE_BCM_BT_MANIFEST, Calibration) },
    };
    APPLE_BCM_BT_MANIFEST_REJECT localReject;
    size_t keyEnd;
    size_t role;
    long schemaVersion;
    char pciBluetooth[32];

    if (Reject == NULL)
        Reject = &localReject;
    Reject->Reason = (uint8_t)AppleBcmBtManifestRejectNone;
    Reject->Role = (uint8_t)AppleBcmBtManifestRoleNone;

    if (Json == NULL || Manifest == NULL || Length == 0) {
        Reject->Reason = (uint8_t)AppleBcmBtManifestRejectBadArguments;
        return 0;
    }

    memset(Manifest, 0, sizeof(*Manifest));

    Reject->Reason = (uint8_t)AppleBcmBtManifestRejectSchemaVersion;
    keyEnd = AppleBcmBtFindKey(Json, Length, 0, "schema_version");
    if (keyEnd == (size_t)-1 ||
        !AppleBcmBtExtractIntValue(Json, Length, keyEnd, &schemaVersion) ||
        schemaVersion != 2)
        return 0;

    Reject->Reason = (uint8_t)AppleBcmBtManifestRejectPciBluetooth;
    keyEnd = AppleBcmBtFindKey(Json, Length, 0, "bluetooth");
    if (keyEnd == (size_t)-1 ||
        !AppleBcmBtExtractStringValue(Json, Length, keyEnd, pciBluetooth,
                                      sizeof(pciBluetooth)) ||
        strcmp(pciBluetooth, APPLE_BCM_BT_MANIFEST_EXPECTED_PCI) != 0)
        return 0;

    Reject->Reason = (uint8_t)AppleBcmBtManifestRejectOtpStepping;
    keyEnd = AppleBcmBtFindKey(Json, Length, 0, "bluetooth_stepping");
    if (keyEnd == (size_t)-1 ||
        !AppleBcmBtExtractStringValue(Json, Length, keyEnd,
                                      Manifest->OtpStepping,
                                      sizeof(Manifest->OtpStepping)) ||
        Manifest->OtpStepping[0] == '\0')
        return 0;

    Reject->Reason = (uint8_t)AppleBcmBtManifestRejectOtpVendor;
    keyEnd = AppleBcmBtFindKey(Json, Length, 0, "bluetooth_vendor");
    if (keyEnd == (size_t)-1 ||
        !AppleBcmBtExtractStringValue(Json, Length, keyEnd,
                                      Manifest->OtpVendor,
                                      sizeof(Manifest->OtpVendor)) ||
        Manifest->OtpVendor[0] == '\0')
        return 0;

    /* Optional machine.board_type (e.g. "apple,jura", "apple,texa"). */
    keyEnd = AppleBcmBtFindKey(Json, Length, 0, "board_type");
    if (keyEnd != (size_t)-1) {
        if (!AppleBcmBtExtractStringValue(Json, Length, keyEnd,
                                          Manifest->BoardType,
                                          sizeof(Manifest->BoardType))) {
            Manifest->BoardType[0] = '\0';
        }
    }

    for (role = 0; role < sizeof(kRoles) / sizeof(kRoles[0]); role++) {
        APPLE_BCM_BT_MANIFEST_ENTRY *entry =
            (APPLE_BCM_BT_MANIFEST_ENTRY *)(void *)((char *)Manifest +
                                                    kRoles[role].EntryOffset);
        uint8_t reason = (uint8_t)AppleBcmBtManifestRejectNone;

        if (!AppleBcmBtExtractRoleEntry(Json, Length, kRoles[role].Name, entry,
                                        &reason)) {
            Reject->Reason = reason;
            Reject->Role = kRoles[role].Role;
            return 0;
        }
    }

    Reject->Reason = (uint8_t)AppleBcmBtManifestRejectNone;
    Reject->Role = (uint8_t)AppleBcmBtManifestRoleNone;
    return 1;
}

int
AppleBcmBtParseManifest(const char *Json, size_t Length,
                        APPLE_BCM_BT_MANIFEST *Manifest)
{
    return AppleBcmBtParseManifestEx(Json, Length, Manifest, NULL);
}

static int
AppleBcmBtAsciiEqualCaseInsensitive(const char *A, const char *B)
{
    size_t i;

    for (i = 0; A[i] != '\0' && B[i] != '\0'; i++) {
        char ca = A[i];
        char cb = B[i];

        if (ca >= 'A' && ca <= 'Z')
            ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = (char)(cb - 'A' + 'a');
        if (ca != cb)
            return 0;
    }
    return A[i] == B[i];
}

int
AppleBcmBtManifestMatchesOtp(const APPLE_BCM_BT_MANIFEST *Manifest,
                             const char *LiveStepping, const char *LiveVendor)
{
    if (Manifest == NULL || LiveStepping == NULL || LiveVendor == NULL)
        return 0;
    if (!AppleBcmBtAsciiEqualCaseInsensitive(Manifest->OtpStepping,
                                             LiveStepping))
        return 0;
    if (!AppleBcmBtAsciiEqualCaseInsensitive(Manifest->OtpVendor, LiveVendor))
        return 0;
    return 1;
}
