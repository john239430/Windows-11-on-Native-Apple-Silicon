/* SPDX-License-Identifier: MIT */
/*
 * aurora-attest.exe - Windows ARM64 Read-Only SEP Attestation & Secure Boot Collector.
 *
 * Zero-CRT standalone Win32 ARM64 executable importing only inbox system DLLs
 * (kernel32.dll, advapi32.dll, bcrypt.dll).
 *
 * Usage:
 *   aurora-attest.exe [--nonce-hex <32..64 hex chars>] [--json <path|->] [--help]
 *
 * Collects:
 *   1. Windows UEFI Secure Boot variables via GetFirmwareEnvironmentVariableW
 *      (SecureBoot, SetupMode, AuditMode, VendorKeys under EFI_GLOBAL_VARIABLE).
 *   2. ACPI\AURASEC0 handoff + live EL2 status via \\.\AuroraSepAttest.
 *   3. Linux-identical 96-byte sep_attest_info struct.
 *   4. Finalized AURMBL01 measured boot log (parsed & pretty-printed).
 *   5. Booted LocalPolicy IM4M.
 *   6. Read-only PNON frames (0x0E blessed digest, 0x26 OIC, 0x36 booted policy).
 *   7. Apple-signed oska(DAK) attestation DER blob + oskc2(DAK) device cert chain
 *      using the supplied --nonce-hex (or fresh 32-byte BCryptGenRandom nonce).
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "../AppleSepAttestIoctl.h"

#ifndef BCRYPT_USE_SYSTEM_PREFERRED_RNG
#define BCRYPT_USE_SYSTEM_PREFERRED_RNG 0x00000002u
#endif

typedef LONG NTSTATUS_USER;

extern NTSTATUS_USER WINAPI BCryptGenRandom(
    PVOID hAlgorithm,
    PUCHAR pbBuffer,
    ULONG cbBuffer,
    ULONG dwFlags);

/* EFI_GLOBAL_VARIABLE GUID string for GetFirmwareEnvironmentVariableW */
static const WCHAR kEfiGlobalGuid[] = L"{8BE4DF61-93CA-11D2-AA0D-00E098032B8C}";

/* -------------------------------------------------------------------------- */
/* Zero-CRT memory, string, hex, base64, and dynamic buffer helpers           */
/* -------------------------------------------------------------------------- */

static void z_zero(void *p, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    for (size_t i = 0; i < n; i++)
        b[i] = 0;
}

static void z_copy(void *dst, const void *src, size_t n)
{
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
}

static bool z_eq_bytes(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i])
            return false;
    }
    return true;
}

/* Provide CRT fallback symbols in case optimizer emits calls on large copies */
void * __cdecl memcpy(void *dst, const void *src, size_t n)
{
    z_copy(dst, src, n);
    return dst;
}

void * __cdecl memset(void *dst, int val, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; i++)
        b[i] = (uint8_t)val;
    return dst;
}

static size_t z_strlen(const char *s)
{
    size_t n = 0;
    while (s != NULL && s[n] != '\0')
        n++;
    return n;
}

static bool z_wstreq(const WCHAR *a, const WCHAR *b)
{
    size_t i = 0;
    if (a == NULL || b == NULL)
        return false;
    while (a[i] != L'\0' && b[i] != L'\0') {
        if (a[i] != b[i])
            return false;
        i++;
    }
    return a[i] == b[i];
}

static void *z_alloc(size_t bytes)
{
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes);
}

static void z_free(void *p)
{
    if (p != NULL)
        HeapFree(GetProcessHeap(), 0, p);
}

static void write_all(HANDLE h, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0;
    while (off < len) {
        DWORD chunk = (len - off > 65536u) ? 65536u : (DWORD)(len - off);
        DWORD written = 0;
        if (!WriteFile(h, p + off, chunk, &written, NULL) || written == 0)
            break;
        off += written;
    }
}

static void out_str(const char *s)
{
    write_all(GetStdHandle(STD_OUTPUT_HANDLE), s, z_strlen(s));
}

static void err_str(const char *s)
{
    write_all(GetStdHandle(STD_ERROR_HANDLE), s, z_strlen(s));
}

static void out_u64(uint64_t v)
{
    char tmp[32];
    char rev[32];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10ULL));
        v /= 10ULL;
    } while (v != 0ULL);
    for (int i = 0; i < n; i++)
        rev[i] = tmp[n - 1 - i];
    rev[n] = '\0';
    out_str(rev);
}

static void out_hex64(uint64_t v, int width)
{
    static const char kHex[] = "0123456789abcdef";
    char tmp[24];
    char rev[24];
    int n = 0;
    do {
        tmp[n++] = kHex[v & 0xFu];
        v >>= 4;
    } while (v != 0ULL || n < width);
    for (int i = 0; i < n; i++)
        rev[i] = tmp[n - 1 - i];
    rev[n] = '\0';
    out_str(rev);
}

static void out_hex_bytes(const uint8_t *buf, size_t len)
{
    static const char kHex[] = "0123456789abcdef";
    char pair[2];
    for (size_t i = 0; i < len; i++) {
        pair[0] = kHex[(buf[i] >> 4) & 0xFu];
        pair[1] = kHex[buf[i] & 0xFu];
        write_all(GetStdHandle(STD_OUTPUT_HANDLE), pair, 2);
    }
}

static bool hex_nibble(WCHAR c, uint8_t *out)
{
    if (c >= L'0' && c <= L'9') {
        *out = (uint8_t)(c - L'0');
        return true;
    }
    if (c >= L'a' && c <= L'f') {
        *out = (uint8_t)(c - L'a' + 10);
        return true;
    }
    if (c >= L'A' && c <= L'F') {
        *out = (uint8_t)(c - L'A' + 10);
        return true;
    }
    return false;
}

static bool parse_hex_wstr(const WCHAR *s, uint8_t *out, size_t out_cap, size_t *out_len)
{
    size_t wlen = 0;
    if (s == NULL)
        return false;
    if (s[0] == L'0' && (s[1] == L'x' || s[1] == L'X'))
        s += 2;
    while (s[wlen] != L'\0')
        wlen++;
    if (wlen == 0 || (wlen & 1u) != 0u || (wlen / 2u) > out_cap)
        return false;
    for (size_t i = 0; i < wlen / 2u; i++) {
        uint8_t hi = 0, lo = 0;
        if (!hex_nibble(s[i * 2u], &hi) || !hex_nibble(s[i * 2u + 1u], &lo))
            return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    *out_len = wlen / 2u;
    return true;
}

/* -------------------------------------------------------------------------- */
/* Growable UTF-8 JSON string builder                                         */
/* -------------------------------------------------------------------------- */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
    bool   oom;
} StrBuf;

static bool sb_reserve(StrBuf *sb, size_t add)
{
    if (sb->oom)
        return false;
    if (sb->len + add + 1u <= sb->cap)
        return true;
    size_t next = (sb->cap == 0) ? 4096u : sb->cap;
    while (next < sb->len + add + 1u) {
        if (next > (64u * 1024u * 1024u)) {
            sb->oom = true;
            return false;
        }
        next *= 2u;
    }
    char *nb = (char *)z_alloc(next);
    if (nb == NULL) {
        sb->oom = true;
        return false;
    }
    if (sb->data != NULL) {
        z_copy(nb, sb->data, sb->len);
        z_free(sb->data);
    }
    sb->data = nb;
    sb->cap = next;
    return true;
}

static void sb_append_mem(StrBuf *sb, const char *s, size_t n)
{
    if (n == 0 || !sb_reserve(sb, n))
        return;
    z_copy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append(StrBuf *sb, const char *s)
{
    sb_append_mem(sb, s, z_strlen(s));
}

static void sb_append_char(StrBuf *sb, char c)
{
    sb_append_mem(sb, &c, 1);
}

static void sb_append_u64(StrBuf *sb, uint64_t v)
{
    char tmp[32];
    char rev[32];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10ULL));
        v /= 10ULL;
    } while (v != 0ULL);
    for (int i = 0; i < n; i++)
        rev[i] = tmp[n - 1 - i];
    sb_append_mem(sb, rev, (size_t)n);
}

static void sb_append_bool(StrBuf *sb, bool v)
{
    sb_append(sb, v ? "true" : "false");
}

static void sb_append_json_str(StrBuf *sb, const char *s)
{
    static const char kHex[] = "0123456789abcdef";
    sb_append_char(sb, '"');
    for (size_t i = 0; s != NULL && s[i] != '\0'; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c == '"') {
            sb_append(sb, "\\\"");
        } else if (c == '\\') {
            sb_append(sb, "\\\\");
        } else if (c == '\n') {
            sb_append(sb, "\\n");
        } else if (c == '\r') {
            sb_append(sb, "\\r");
        } else if (c == '\t') {
            sb_append(sb, "\\t");
        } else if (c < 0x20u || c >= 0x7Fu) {
            char esc[6] = { '\\', 'u', '0', '0', kHex[(c >> 4) & 0xFu], kHex[c & 0xFu] };
            sb_append_mem(sb, esc, 6);
        } else {
            sb_append_char(sb, (char)c);
        }
    }
    sb_append_char(sb, '"');
}

static void sb_append_hex_json(StrBuf *sb, const uint8_t *buf, size_t len)
{
    static const char kHex[] = "0123456789abcdef";
    sb_append_char(sb, '"');
    if (sb_reserve(sb, len * 2u + 1u)) {
        for (size_t i = 0; i < len; i++) {
            sb->data[sb->len++] = kHex[(buf[i] >> 4) & 0xFu];
            sb->data[sb->len++] = kHex[buf[i] & 0xFu];
        }
        sb->data[sb->len] = '\0';
    }
    sb_append_char(sb, '"');
}

static void sb_append_b64_json(StrBuf *sb, const uint8_t *buf, size_t len)
{
    static const char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t out_len = ((len + 2u) / 3u) * 4u;
    sb_append_char(sb, '"');
    if (sb_reserve(sb, out_len + 1u)) {
        size_t i = 0;
        while (i < len) {
            uint32_t a = buf[i++];
            uint32_t b = (i < len) ? buf[i++] : 0u;
            uint32_t c = (i < len) ? buf[i++] : 0u;
            uint32_t triple = (a << 16) | (b << 8) | c;
            sb->data[sb->len++] = kB64[(triple >> 18) & 0x3Fu];
            sb->data[sb->len++] = kB64[(triple >> 12) & 0x3Fu];
            sb->data[sb->len++] = kB64[(triple >> 6) & 0x3Fu];
            sb->data[sb->len++] = kB64[triple & 0x3Fu];
        }
        size_t mod = len % 3u;
        if (mod == 1u) {
            sb->data[sb->len - 2] = '=';
            sb->data[sb->len - 1] = '=';
        } else if (mod == 2u) {
            sb->data[sb->len - 1] = '=';
        }
        sb->data[sb->len] = '\0';
    }
    sb_append_char(sb, '"');
}

/* -------------------------------------------------------------------------- */
/* Enum name decoders (matching shared_secboot_abi.h / verifier.py)           */
/* -------------------------------------------------------------------------- */

static const char *mbl_event_type_name(uint32_t t)
{
    switch (t) {
    case AURA_MBL_EVENT_STAGE1_INFO:    return "STAGE1_INFO";
    case AURA_MBL_EVENT_STAGE2:         return "STAGE2";
    case AURA_MBL_EVENT_UBOOT:          return "UBOOT";
    case AURA_MBL_EVENT_DTB:            return "DTB";
    case AURA_MBL_EVENT_KERNEL:         return "KERNEL";
    case AURA_MBL_EVENT_INITRAMFS:      return "INITRAMFS";
    case AURA_MBL_EVENT_CMDLINE:        return "CMDLINE";
    case AURA_MBL_EVENT_SECBOOT_POLICY: return "SECBOOT_POLICY";
    case AURA_MBL_EVENT_UKI:            return "UKI";
    default:                            return "UNKNOWN";
    }
}

static const char *verdict_name(uint32_t v)
{
    switch (v) {
    case AURA_VERDICT_VERIFIED:      return "VERIFIED";
    case AURA_VERDICT_BAD_FORMAT:    return "BAD_FORMAT";
    case AURA_VERDICT_UNKNOWN_KEY:   return "UNKNOWN_KEY";
    case AURA_VERDICT_BAD_SIGNATURE: return "BAD_SIGNATURE";
    case AURA_VERDICT_ROLLBACK:      return "ROLLBACK";
    case AURA_VERDICT_UNSIGNED:      return "UNSIGNED";
    case AURA_VERDICT_MEASURED:      return "MEASURED";
    case AURA_VERDICT_TEST_KEY:      return "TEST_KEY";
    default:                         return "UNKNOWN";
    }
}

static const char *aura_policy_name(uint32_t p)
{
    switch (p) {
    case AURA_SECBOOT_POLICY_OFF:     return "off";
    case AURA_SECBOOT_POLICY_AUDIT:   return "audit";
    case AURA_SECBOOT_POLICY_ENFORCE: return "enforce";
    default:                          return "unknown";
    }
}

static const char *aura_state_name(uint32_t s)
{
    switch (s) {
    case AURA_SECBOOT_STATE_UNVERIFIED: return "unverified";
    case AURA_SECBOOT_STATE_PARTIAL:    return "partial";
    case AURA_SECBOOT_STATE_VERIFIED:   return "verified";
    default:                            return "unknown";
    }
}

static const char *uefi_secboot_mode_name(uint32_t m)
{
    switch (m) {
    case AURA_UEFI_SECBOOT_DISABLED: return "disabled";
    case AURA_UEFI_SECBOOT_AUDIT:    return "audit";
    case AURA_UEFI_SECBOOT_ENFORCE:  return "enforce";
    default:                         return "unknown";
    }
}

static const char *uefi_key_profile_name(uint32_t k)
{
    switch (k) {
    case AURA_UEFI_KEY_PROFILE_NONE:      return "none";
    case AURA_UEFI_KEY_PROFILE_MS_ONLY:   return "ms-only";
    case AURA_UEFI_KEY_PROFILE_MS_AND_3P: return "ms-and-3p";
    case AURA_UEFI_KEY_PROFILE_CUSTOM:    return "custom";
    default:                              return "unknown";
    }
}

/* -------------------------------------------------------------------------- */
/* UEFI Secure Boot variable queries                                          */
/* -------------------------------------------------------------------------- */

typedef struct {
    bool     present;
    uint8_t  value;
    DWORD    error;
} UefiByteVar;

typedef struct {
    bool        privilege_enabled;
    DWORD       privilege_error;
    UefiByteVar secure_boot;
    UefiByteVar setup_mode;
    UefiByteVar audit_mode;
    UefiByteVar vendor_keys;
} UefiSecBootState;

static bool enable_system_environment_privilege(DWORD *err_out)
{
    HANDLE token = NULL;
    TOKEN_PRIVILEGES tp;
    LUID luid;

    *err_out = 0;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY,
                          &token)) {
        *err_out = GetLastError();
        return false;
    }

    z_zero(&luid, sizeof(luid));
    if (!LookupPrivilegeValueW(NULL, L"SeSystemEnvironmentPrivilege", &luid)) {
        *err_out = GetLastError();
        CloseHandle(token);
        return false;
    }

    z_zero(&tp, sizeof(tp));
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

    if (!AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), NULL, NULL)) {
        *err_out = GetLastError();
        CloseHandle(token);
        return false;
    }

    /* AdjustTokenPrivileges returns TRUE even on ERROR_NOT_ALL_ASSIGNED */
    DWORD last = GetLastError();
    CloseHandle(token);
    if (last != ERROR_SUCCESS) {
        *err_out = last;
        return false;
    }
    return true;
}

static UefiByteVar query_uefi_byte_var(const WCHAR *name)
{
    UefiByteVar v;
    uint8_t buf[16];
    DWORD got;

    z_zero(&v, sizeof(v));
    z_zero(buf, sizeof(buf));

    got = GetFirmwareEnvironmentVariableW(name, kEfiGlobalGuid, buf, sizeof(buf));
    if (got == 0) {
        v.error = GetLastError();
        v.present = false;
    } else {
        v.present = true;
        v.value = buf[0];
        v.error = 0;
    }
    return v;
}

static void collect_uefi_secboot(UefiSecBootState *st)
{
    z_zero(st, sizeof(*st));
    st->privilege_enabled = enable_system_environment_privilege(&st->privilege_error);
    st->secure_boot = query_uefi_byte_var(L"SecureBoot");
    st->setup_mode  = query_uefi_byte_var(L"SetupMode");
    st->audit_mode  = query_uefi_byte_var(L"AuditMode");
    st->vendor_keys = query_uefi_byte_var(L"VendorKeys");
}

/* -------------------------------------------------------------------------- */
/* Collected attestation bundle state                                         */
/* -------------------------------------------------------------------------- */

#define MAX_COLLECT_ERRORS 16u

typedef struct {
    UefiSecBootState             uefi;

    bool                         device_opened;
    DWORD                        device_open_error;

    bool                         has_handoff;
    APPLE_SEP_ATTEST_HANDOFF_OUT handoff_out;

    bool                         has_info;
    struct aura_sep_attest_info  info;

    uint8_t                     *mbl;
    uint32_t                     mbl_len;

    uint8_t                     *lpol;
    uint32_t                     lpol_len;

    uint8_t                      pnon_blessed_digest[AURA_PNON_DIGEST_LEN];
    bool                         has_pnon_blessed_digest;

    uint8_t                     *pnon_oic;
    uint32_t                     pnon_oic_len;

    uint8_t                     *pnon_booted_policy;
    uint32_t                     pnon_booted_policy_len;

    uint8_t                      nonce[AURA_DAK_SALT_MAX_LEN];
    uint32_t                     nonce_len;

    uint8_t                     *attestation_der;
    uint32_t                     attestation_der_len;

    uint8_t                     *device_cert_chain;
    uint32_t                     device_cert_chain_len;

    const char                  *error_tags[MAX_COLLECT_ERRORS];
    DWORD                        error_codes[MAX_COLLECT_ERRORS];
    uint32_t                     error_count;
} AttestBundle;

static void record_error(AttestBundle *b, const char *tag, DWORD code)
{
    if (b->error_count < MAX_COLLECT_ERRORS) {
        b->error_tags[b->error_count] = tag;
        b->error_codes[b->error_count] = code;
        b->error_count++;
    }
}

static bool ioctl_read_blob(
    HANDLE h,
    DWORD ioctl_code,
    const void *in_buf,
    DWORD in_len,
    uint32_t max_out,
    uint8_t **out_ptr,
    uint32_t *out_len,
    DWORD *err_out)
{
    uint8_t *buf = (uint8_t *)z_alloc(max_out);
    DWORD returned = 0;

    *out_ptr = NULL;
    *out_len = 0;
    *err_out = 0;

    if (buf == NULL) {
        *err_out = ERROR_NOT_ENOUGH_MEMORY;
        return false;
    }

    if (!DeviceIoControl(h, ioctl_code,
                         (LPVOID)in_buf, in_len,
                         buf, max_out,
                         &returned, NULL)) {
        *err_out = GetLastError();
        z_free(buf);
        return false;
    }

    if (returned == 0u) {
        z_free(buf);
        return true;
    }

    *out_ptr = buf;
    *out_len = (uint32_t)returned;
    return true;
}

/* -------------------------------------------------------------------------- */
/* AURMBL01 parser & pretty printer                                           */
/* -------------------------------------------------------------------------- */

static bool validate_mbl_header(
    const uint8_t *blob,
    uint32_t blob_len,
    struct aura_mbl_header *hdr_out)
{
    if (blob == NULL || blob_len < sizeof(struct aura_mbl_header))
        return false;

    z_copy(hdr_out, blob, sizeof(*hdr_out));
    if (!z_eq_bytes(hdr_out->magic, AURA_MBL_MAGIC_STR, 8u))
        return false;
    if (hdr_out->version != AURA_MBL_VERSION || hdr_out->count == 0u)
        return false;
    if (hdr_out->count > 128u)
        return false;
    uint32_t expected_total =
        (uint32_t)sizeof(struct aura_mbl_header) +
        hdr_out->count * (uint32_t)sizeof(struct aura_mbl_entry);
    if (hdr_out->total_bytes != blob_len || hdr_out->total_bytes != expected_total)
        return false;
    return true;
}

static void print_uefi_var(const char *label, const UefiByteVar *v)
{
    out_str("  ");
    out_str(label);
    out_str(": ");
    if (v->present) {
        out_u64(v->value);
    } else {
        out_str("<unavailable err=");
        out_u64(v->error);
        out_str(">");
    }
    out_str("\n");
}

static void print_human_report(const AttestBundle *b)
{
    out_str("=== Aurora Windows Secure Boot & SEP Attestation ===\n");
    out_str("[UEFI Secure Boot Variables]\n");
    out_str("  SeSystemEnvironmentPrivilege: ");
    if (b->uefi.privilege_enabled) {
        out_str("enabled\n");
    } else {
        out_str("unavailable (err=");
        out_u64(b->uefi.privilege_error);
        out_str(")\n");
    }
    print_uefi_var("SecureBoot", &b->uefi.secure_boot);
    print_uefi_var("SetupMode",  &b->uefi.setup_mode);
    print_uefi_var("AuditMode",  &b->uefi.audit_mode);
    print_uefi_var("VendorKeys", &b->uefi.vendor_keys);

    out_str("\n[SEP Attestation Device (\\\\.\\AuroraSepAttest)]\n");
    if (!b->device_opened) {
        out_str("  open failed: err=");
        out_u64(b->device_open_error);
        out_str(" (requires Administrator / SYSTEM and ACPI\\AURASEC0)\n");
        return;
    }

    if (b->has_handoff) {
        const struct aura_windows_secboot_handoff *h = &b->handoff_out.Handoff;
        out_str("  handoff_valid=");
        out_u64(b->handoff_out.HandoffValid);
        out_str(" hvc_available=");
        out_u64(b->handoff_out.HvcAvailable);
        out_str(" flags=0x");
        out_hex64(h->flags, 8);
        out_str(" live_flags=0x");
        out_hex64(b->handoff_out.HvcLiveFlags, 8);
        out_str("\n");

        out_str("  aura_policy=");
        out_str(aura_policy_name(h->aura_policy));
        out_str(" aura_state=");
        out_str(aura_state_name(h->aura_state));
        out_str(" mu_verdict=");
        out_str(verdict_name(h->mu_verdict));
        out_str("\n");

        out_str("  uefi_secboot_mode=");
        out_str(uefi_secboot_mode_name(h->uefi_secboot_mode));
        out_str(" uefi_setup_mode=");
        out_u64(h->uefi_setup_mode);
        out_str(" uefi_key_profile=");
        out_str(uefi_key_profile_name(h->uefi_key_profile));
        out_str("\n");

        out_str("  lp_coih=");
        out_hex_bytes(h->lp_coih, sizeof(h->lp_coih));
        out_str("\n  tbpm=");
        out_hex_bytes(h->tbpm, sizeof(h->tbpm));
        out_str("\n  csr_digest=");
        out_hex_bytes(h->csr_digest, sizeof(h->csr_digest));
        out_str("\n");
    }

    if (b->has_info) {
        out_str("\n[SEP Attest Info (96 B Linux-ABI)]\n");
        out_str("  version=");
        out_u64(b->info.version);
        out_str(" sks_ready=");
        out_u64(b->info.sks_ready);
        out_str(" pnon_available=");
        out_u64(b->info.pnon_available);
        out_str(" machine_refkey=");
        out_u64(b->info.machine_refkey_present);
        out_str(" handoff_active=");
        out_u64(b->info.handoff_active);
        out_str(" csr_locked=");
        out_u64(b->info.csr_locked);
        out_str(" mbl_len=");
        out_u64(b->info.mbl_len);
        out_str("\n  csr_slot_uuid=");
        out_hex_bytes(b->info.csr_slot_uuid, sizeof(b->info.csr_slot_uuid));
        out_str(" csr_slot_flags=0x");
        out_hex64(b->info.csr_slot_flags, 2);
        out_str("\n  csr_digest=");
        out_hex_bytes(b->info.csr_digest, sizeof(b->info.csr_digest));
        out_str("\n");
    }

    out_str("\n[Measured Boot Log (AURMBL01)]\n");
    if (b->mbl != NULL && b->mbl_len > 0u) {
        struct aura_mbl_header hdr;
        if (validate_mbl_header(b->mbl, b->mbl_len, &hdr)) {
            out_str("  version=");
            out_u64(hdr.version);
            out_str(" count=");
            out_u64(hdr.count);
            out_str(" slot_flags=0x");
            out_hex64(hdr.slot_flags, 2);
            out_str(" total_bytes=");
            out_u64(hdr.total_bytes);
            out_str("\n  slot_uuid=");
            out_hex_bytes(hdr.slot_uuid, sizeof(hdr.slot_uuid));
            out_str("\n  final_digest=");
            out_hex_bytes(hdr.final_digest, sizeof(hdr.final_digest));
            out_str("\n");

            for (uint32_t i = 0; i < hdr.count; i++) {
                struct aura_mbl_entry e;
                char comp[65];
                z_copy(&e,
                       b->mbl + sizeof(struct aura_mbl_header) + i * sizeof(struct aura_mbl_entry),
                       sizeof(e));
                z_copy(comp, e.component, 64u);
                comp[64] = '\0';

                out_str("  [");
                out_u64(e.seq);
                out_str("] type=");
                out_u64(e.event_type);
                out_str("(");
                out_str(mbl_event_type_name(e.event_type));
                out_str(") verdict=");
                out_u64(e.verdict);
                out_str("(");
                out_str(verdict_name(e.verdict));
                out_str(") len=");
                out_u64(e.data_len);
                out_str(" component=");
                out_str(comp);
                out_str("\n      sha384=");
                out_hex_bytes(e.component_sha384, sizeof(e.component_sha384));
                out_str("\n");
            }
        } else {
            out_str("  invalid AURMBL01 framing (len=");
            out_u64(b->mbl_len);
            out_str(")\n");
        }
    } else {
        out_str("  <unavailable>\n");
    }

    out_str("\n[Collected Blobs]\n");
    out_str("  local_policy_im4m: ");
    out_u64(b->lpol_len);
    out_str(" bytes\n");
    out_str("  pnon_blessed_digest (0x0E): ");
    if (b->has_pnon_blessed_digest) {
        out_hex_bytes(b->pnon_blessed_digest, AURA_PNON_DIGEST_LEN);
        out_str("\n");
    } else {
        out_str("<unavailable>\n");
    }
    out_str("  pnon_oic (0x26): ");
    out_u64(b->pnon_oic_len);
    out_str(" bytes\n");
    out_str("  pnon_booted_policy (0x36): ");
    out_u64(b->pnon_booted_policy_len);
    out_str(" bytes\n");
    out_str("  nonce (");
    out_u64(b->nonce_len);
    out_str(" B): ");
    out_hex_bytes(b->nonce, b->nonce_len);
    out_str("\n");
    out_str("  oska(DAK) attestation DER: ");
    out_u64(b->attestation_der_len);
    out_str(" bytes\n");
    out_str("  oskc2(DAK) device cert chain DER: ");
    out_u64(b->device_cert_chain_len);
    out_str(" bytes\n");

    if (b->error_count > 0u) {
        out_str("\n[Non-Fatal Collection Notes]\n");
        for (uint32_t i = 0; i < b->error_count; i++) {
            out_str("  - ");
            out_str(b->error_tags[i]);
            out_str(": win32_err=");
            out_u64(b->error_codes[i]);
            out_str("\n");
        }
    }
}

/* -------------------------------------------------------------------------- */
/* JSON Bundle Serializer (offline appraisal input for verifier.py)           */
/* -------------------------------------------------------------------------- */

static void sb_append_uefi_var_field(StrBuf *sb, const char *name, const UefiByteVar *v, bool comma)
{
    sb_append(sb, "    \"");
    sb_append(sb, name);
    sb_append(sb, "\": ");
    if (v->present)
        sb_append_u64(sb, v->value);
    else
        sb_append(sb, "null");
    if (!v->present) {
        sb_append(sb, ",\n    \"");
        sb_append(sb, name);
        sb_append(sb, "_error\": ");
        sb_append_u64(sb, v->error);
    }
    sb_append(sb, comma ? ",\n" : "\n");
}

static bool build_json_bundle(const AttestBundle *b, StrBuf *sb)
{
    z_zero(sb, sizeof(*sb));

    sb_append(sb, "{\n");
    sb_append(sb, "  \"schema_version\": 1,\n");

    /* 1. uefi_secure_boot */
    sb_append(sb, "  \"uefi_secure_boot\": {\n");
    sb_append(sb, "    \"privilege_enabled\": ");
    sb_append_bool(sb, b->uefi.privilege_enabled);
    sb_append(sb, ",\n");
    sb_append(sb, "    \"privilege_error\": ");
    sb_append_u64(sb, b->uefi.privilege_error);
    sb_append(sb, ",\n");
    sb_append_uefi_var_field(sb, "secure_boot", &b->uefi.secure_boot, true);
    sb_append_uefi_var_field(sb, "setup_mode",  &b->uefi.setup_mode,  true);
    sb_append_uefi_var_field(sb, "audit_mode",  &b->uefi.audit_mode,  true);
    sb_append_uefi_var_field(sb, "vendor_keys", &b->uefi.vendor_keys, false);
    sb_append(sb, "  },\n");

    /* 2. handoff */
    sb_append(sb, "  \"handoff\": ");
    if (b->has_handoff) {
        const struct aura_windows_secboot_handoff *h = &b->handoff_out.Handoff;
        sb_append(sb, "{\n");
        sb_append(sb, "    \"valid\": ");
        sb_append_bool(sb, b->handoff_out.HandoffValid != 0u);
        sb_append(sb, ",\n    \"hvc_available\": ");
        sb_append_bool(sb, b->handoff_out.HvcAvailable != 0u);
        sb_append(sb, ",\n    \"magic\": ");
        sb_append_u64(sb, h->magic);
        sb_append(sb, ",\n    \"version\": ");
        sb_append_u64(sb, h->version);
        sb_append(sb, ",\n    \"total_size\": ");
        sb_append_u64(sb, h->total_size);
        sb_append(sb, ",\n    \"crc32\": ");
        sb_append_u64(sb, h->crc32);
        sb_append(sb, ",\n    \"flags\": ");
        sb_append_u64(sb, h->flags);
        sb_append(sb, ",\n    \"hvc_live_flags\": ");
        sb_append_u64(sb, b->handoff_out.HvcLiveFlags);
        sb_append(sb, ",\n    \"hvc_live_mbl_size\": ");
        sb_append_u64(sb, b->handoff_out.HvcLiveMblSize);
        sb_append(sb, ",\n    \"hvc_live_mbl_events\": ");
        sb_append_u64(sb, b->handoff_out.HvcLiveMblEvents);
        sb_append(sb, ",\n    \"aura_policy\": ");
        sb_append_u64(sb, h->aura_policy);
        sb_append(sb, ",\n    \"aura_state\": ");
        sb_append_u64(sb, h->aura_state);
        sb_append(sb, ",\n    \"stage1_flavour\": ");
        sb_append_u64(sb, h->stage1_flavour);
        sb_append(sb, ",\n    \"stage2_flavour\": ");
        sb_append_u64(sb, h->stage2_flavour);
        sb_append(sb, ",\n    \"apple_secure_boot\": ");
        sb_append_u64(sb, h->apple_secure_boot);
        sb_append(sb, ",\n    \"effective_security_mode_ap\": ");
        sb_append_u64(sb, h->effective_security_mode_ap);
        sb_append(sb, ",\n    \"mu_verdict\": ");
        sb_append_u64(sb, h->mu_verdict);
        sb_append(sb, ",\n    \"mbl_size\": ");
        sb_append_u64(sb, h->mbl_size);
        sb_append(sb, ",\n    \"mbl_event_count\": ");
        sb_append_u64(sb, h->mbl_event_count);
        sb_append(sb, ",\n    \"csr_slot_flags\": ");
        sb_append_u64(sb, h->csr_slot_flags);
        sb_append(sb, ",\n    \"nvstore_size\": ");
        sb_append_u64(sb, h->nvstore_size);
        sb_append(sb, ",\n    \"nvstore_generation\": ");
        sb_append_u64(sb, h->nvstore_generation);
        sb_append(sb, ",\n    \"lpol_size\": ");
        sb_append_u64(sb, h->lpol_size);
        sb_append(sb, ",\n    \"uefi_secboot_mode\": ");
        sb_append_u64(sb, h->uefi_secboot_mode);
        sb_append(sb, ",\n    \"uefi_setup_mode\": ");
        sb_append_u64(sb, h->uefi_setup_mode);
        sb_append(sb, ",\n    \"uefi_key_profile\": ");
        sb_append_u64(sb, h->uefi_key_profile);
        sb_append(sb, ",\n    \"lp_coih_hex\": ");
        sb_append_hex_json(sb, h->lp_coih, sizeof(h->lp_coih));
        sb_append(sb, ",\n    \"tbpm_hex\": ");
        sb_append_hex_json(sb, h->tbpm, sizeof(h->tbpm));
        sb_append(sb, ",\n    \"mu_sha384_hex\": ");
        sb_append_hex_json(sb, h->mu_sha384, sizeof(h->mu_sha384));
        sb_append(sb, ",\n    \"csr_slot_uuid_hex\": ");
        sb_append_hex_json(sb, h->csr_slot_uuid, sizeof(h->csr_slot_uuid));
        sb_append(sb, ",\n    \"csr_digest_hex\": ");
        sb_append_hex_json(sb, h->csr_digest, sizeof(h->csr_digest));
        sb_append(sb, ",\n    \"uefi_policy_sha384_hex\": ");
        sb_append_hex_json(sb, h->uefi_policy_sha384, sizeof(h->uefi_policy_sha384));
        sb_append(sb, "\n  },\n");
    } else {
        sb_append(sb, "null,\n");
    }

    /* 3. sep_attest_info */
    sb_append(sb, "  \"sep_attest_info\": ");
    if (b->has_info) {
        sb_append(sb, "{\n");
        sb_append(sb, "    \"version\": ");
        sb_append_u64(sb, b->info.version);
        sb_append(sb, ",\n    \"sks_ready\": ");
        sb_append_u64(sb, b->info.sks_ready);
        sb_append(sb, ",\n    \"pnon_available\": ");
        sb_append_u64(sb, b->info.pnon_available);
        sb_append(sb, ",\n    \"machine_refkey_present\": ");
        sb_append_u64(sb, b->info.machine_refkey_present);
        sb_append(sb, ",\n    \"handoff_active\": ");
        sb_append_u64(sb, b->info.handoff_active);
        sb_append(sb, ",\n    \"csr_locked\": ");
        sb_append_u64(sb, b->info.csr_locked);
        sb_append(sb, ",\n    \"mbl_len\": ");
        sb_append_u64(sb, b->info.mbl_len);
        sb_append(sb, ",\n    \"csr_slot_uuid_hex\": ");
        sb_append_hex_json(sb, b->info.csr_slot_uuid, sizeof(b->info.csr_slot_uuid));
        sb_append(sb, ",\n    \"csr_slot_flags\": ");
        sb_append_u64(sb, b->info.csr_slot_flags);
        sb_append(sb, ",\n    \"csr_digest_hex\": ");
        sb_append_hex_json(sb, b->info.csr_digest, sizeof(b->info.csr_digest));
        sb_append(sb, "\n  },\n");
    } else {
        sb_append(sb, "null,\n");
    }

    /* 4. measured_boot_log_b64 + parsed entries */
    sb_append(sb, "  \"measured_boot_log_b64\": ");
    if (b->mbl != NULL && b->mbl_len > 0u)
        sb_append_b64_json(sb, b->mbl, b->mbl_len);
    else
        sb_append(sb, "null");
    sb_append(sb, ",\n");

    sb_append(sb, "  \"measured_boot_log_entries\": ");
    {
        struct aura_mbl_header hdr;
        if (b->mbl != NULL && validate_mbl_header(b->mbl, b->mbl_len, &hdr)) {
            sb_append(sb, "[\n");
            for (uint32_t i = 0; i < hdr.count; i++) {
                struct aura_mbl_entry e;
                char comp[65];
                z_copy(&e,
                       b->mbl + sizeof(struct aura_mbl_header) + i * sizeof(struct aura_mbl_entry),
                       sizeof(e));
                z_copy(comp, e.component, 64u);
                comp[64] = '\0';

                sb_append(sb, "    {\n      \"seq\": ");
                sb_append_u64(sb, e.seq);
                sb_append(sb, ",\n      \"event_type\": ");
                sb_append_u64(sb, e.event_type);
                sb_append(sb, ",\n      \"event_type_name\": ");
                sb_append_json_str(sb, mbl_event_type_name(e.event_type));
                sb_append(sb, ",\n      \"verdict\": ");
                sb_append_u64(sb, e.verdict);
                sb_append(sb, ",\n      \"verdict_name\": ");
                sb_append_json_str(sb, verdict_name(e.verdict));
                sb_append(sb, ",\n      \"data_len\": ");
                sb_append_u64(sb, e.data_len);
                sb_append(sb, ",\n      \"component\": ");
                sb_append_json_str(sb, comp);
                sb_append(sb, ",\n      \"sha384_hex\": ");
                sb_append_hex_json(sb, e.component_sha384, sizeof(e.component_sha384));
                sb_append(sb, (i + 1u < hdr.count) ? "\n    },\n" : "\n    }\n");
            }
            sb_append(sb, "  ],\n");
        } else {
            sb_append(sb, "null,\n");
        }
    }

    /* 5. local_policy_im4m_b64 */
    sb_append(sb, "  \"local_policy_im4m_b64\": ");
    if (b->lpol != NULL && b->lpol_len > 0u)
        sb_append_b64_json(sb, b->lpol, b->lpol_len);
    else
        sb_append(sb, "null");
    sb_append(sb, ",\n");

    /* 6. pnon_oic_b64, pnon_booted_policy_b64, pnon_blessed_digest_hex */
    sb_append(sb, "  \"pnon_oic_b64\": ");
    if (b->pnon_oic != NULL && b->pnon_oic_len > 0u)
        sb_append_b64_json(sb, b->pnon_oic, b->pnon_oic_len);
    else
        sb_append(sb, "null");
    sb_append(sb, ",\n");

    sb_append(sb, "  \"pnon_booted_policy_b64\": ");
    if (b->pnon_booted_policy != NULL && b->pnon_booted_policy_len > 0u)
        sb_append_b64_json(sb, b->pnon_booted_policy, b->pnon_booted_policy_len);
    else
        sb_append(sb, "null");
    sb_append(sb, ",\n");

    sb_append(sb, "  \"pnon_blessed_digest_hex\": ");
    if (b->has_pnon_blessed_digest)
        sb_append_hex_json(sb, b->pnon_blessed_digest, AURA_PNON_DIGEST_LEN);
    else
        sb_append(sb, "null");
    sb_append(sb, ",\n");

    /* 7. nonce_hex, attestation_der_b64, device_cert_chain_b64 */
    sb_append(sb, "  \"nonce_hex\": ");
    if (b->nonce_len > 0u)
        sb_append_hex_json(sb, b->nonce, b->nonce_len);
    else
        sb_append(sb, "null");
    sb_append(sb, ",\n");

    sb_append(sb, "  \"attestation_der_b64\": ");
    if (b->attestation_der != NULL && b->attestation_der_len > 0u)
        sb_append_b64_json(sb, b->attestation_der, b->attestation_der_len);
    else
        sb_append(sb, "null");
    sb_append(sb, ",\n");

    sb_append(sb, "  \"device_cert_chain_b64\": ");
    if (b->device_cert_chain != NULL && b->device_cert_chain_len > 0u)
        sb_append_b64_json(sb, b->device_cert_chain, b->device_cert_chain_len);
    else
        sb_append(sb, "null");
    sb_append(sb, ",\n");

    /* 8. non-fatal errors */
    sb_append(sb, "  \"errors\": [");
    if (b->error_count > 0u) {
        sb_append(sb, "\n");
        for (uint32_t i = 0; i < b->error_count; i++) {
            sb_append(sb, "    {\"step\": ");
            sb_append_json_str(sb, b->error_tags[i]);
            sb_append(sb, ", \"win32_error\": ");
            sb_append_u64(sb, b->error_codes[i]);
            sb_append(sb, (i + 1u < b->error_count) ? "},\n" : "}\n");
        }
        sb_append(sb, "  ]\n");
    } else {
        sb_append(sb, "]\n");
    }

    sb_append(sb, "}\n");
    return !sb->oom;
}

/* -------------------------------------------------------------------------- */
/* Minimal UTF-16 command-line parser (zero CRT)                              */
/* -------------------------------------------------------------------------- */

#define MAX_ARGS 32

static int parse_cmdline_w(WCHAR *cmd, WCHAR **argv, int max_args)
{
    int argc = 0;
    WCHAR *p = cmd;

    while (*p != L'\0' && argc < max_args) {
        while (*p == L' ' || *p == L'\t')
            p++;
        if (*p == L'\0')
            break;

        WCHAR *dst = p;
        argv[argc++] = dst;
        bool in_quote = false;
        while (*p != L'\0') {
            if (*p == L'"') {
                in_quote = !in_quote;
                p++;
                continue;
            }
            if (!in_quote && (*p == L' ' || *p == L'\t')) {
                p++;
                break;
            }
            *dst++ = *p++;
        }
        *dst = L'\0';
    }
    return argc;
}

static void print_usage(void)
{
    out_str(
        "Usage: aurora-attest.exe [--nonce-hex <32..64 hex>] [--json <path|->] [--help]\n"
        "\n"
        "Options:\n"
        "  --nonce-hex <hex>   16..32 byte challenge nonce in hex (default: 32 B BCryptGenRandom)\n"
        "  --json <path|->     Write self-contained JSON attestation bundle for verifier.py\n"
        "  --help, -h          Show this help message\n");
}

/* -------------------------------------------------------------------------- */
/* Main collection workflow                                                   */
/* -------------------------------------------------------------------------- */

static int run_collector(int argc, WCHAR **argv)
{
    const WCHAR *json_path = NULL;
    const WCHAR *nonce_hex_arg = NULL;
    AttestBundle b;
    DWORD err = 0;

    z_zero(&b, sizeof(b));

    for (int i = 1; i < argc; i++) {
        if (z_wstreq(argv[i], L"--help") || z_wstreq(argv[i], L"-h")) {
            print_usage();
            return 0;
        }
        if (z_wstreq(argv[i], L"--json")) {
            if (i + 1 >= argc) {
                err_str("aurora-attest: --json requires a path argument\n");
                return 2;
            }
            json_path = argv[++i];
            continue;
        }
        if (z_wstreq(argv[i], L"--nonce-hex")) {
            if (i + 1 >= argc) {
                err_str("aurora-attest: --nonce-hex requires a 32..64 hex char argument\n");
                return 2;
            }
            nonce_hex_arg = argv[++i];
            continue;
        }
        err_str("aurora-attest: unknown argument (use --help)\n");
        return 2;
    }

    /* Prepare freshness nonce (16..32 bytes) */
    if (nonce_hex_arg != NULL) {
        size_t nlen = 0;
        if (!parse_hex_wstr(nonce_hex_arg, b.nonce, sizeof(b.nonce), &nlen) ||
            nlen < AURA_DAK_SALT_MIN_LEN || nlen > AURA_DAK_SALT_MAX_LEN) {
            err_str("aurora-attest: --nonce-hex must decode to 16..32 bytes (32..64 hex chars)\n");
            return 2;
        }
        b.nonce_len = (uint32_t)nlen;
    } else {
        NTSTATUS_USER st = BCryptGenRandom(
            NULL, b.nonce, AURA_DAK_SALT_MAX_LEN, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        if (st == 0) {
            b.nonce_len = AURA_DAK_SALT_MAX_LEN;
        } else {
            record_error(&b, "bcrypt_gen_random", (DWORD)st);
            b.nonce_len = 0u;
        }
    }

    /* 1. Query UEFI Secure Boot variables */
    collect_uefi_secboot(&b.uefi);

    /* 2. Open \\.\AuroraSepAttest (read-only) */
    HANDLE hDev = CreateFileW(
        APPLE_SEP_ATTEST_USER_PATH_W,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
    if (hDev == INVALID_HANDLE_VALUE) {
        b.device_opened = false;
        b.device_open_error = GetLastError();
        record_error(&b, "open_device", b.device_open_error);
    } else {
        DWORD returned = 0;
        b.device_opened = true;

        /* 2a. GET_HANDOFF */
        if (DeviceIoControl(hDev, IOCTL_AURORA_ATTEST_GET_HANDOFF,
                            NULL, 0,
                            &b.handoff_out, (DWORD)sizeof(b.handoff_out),
                            &returned, NULL) &&
            returned >= (DWORD)sizeof(b.handoff_out)) {
            b.has_handoff = true;
        } else {
            record_error(&b, "ioctl_get_handoff", GetLastError());
        }

        /* 2b. GET_INFO (96-byte Linux-ABI struct) */
        returned = 0;
        if (DeviceIoControl(hDev, IOCTL_AURORA_ATTEST_GET_INFO,
                            NULL, 0,
                            &b.info, (DWORD)sizeof(b.info),
                            &returned, NULL) &&
            returned >= (DWORD)sizeof(b.info)) {
            b.has_info = true;
        } else {
            record_error(&b, "ioctl_get_info", GetLastError());
        }

        /* 2c. READ_MBL */
        if (!ioctl_read_blob(hDev, IOCTL_AURORA_ATTEST_READ_MBL, NULL, 0,
                             APPLE_SEP_ATTEST_MAX_MBL_BYTES,
                             &b.mbl, &b.mbl_len, &err)) {
            record_error(&b, "ioctl_read_mbl", err);
        }

        /* 2d. READ_LPOL */
        if (!ioctl_read_blob(hDev, IOCTL_AURORA_ATTEST_READ_LPOL, NULL, 0,
                             APPLE_SEP_ATTEST_MAX_LPOL_BYTES,
                             &b.lpol, &b.lpol_len, &err)) {
            record_error(&b, "ioctl_read_lpol", err);
        }

        /* 2e. READ_PNON 0x0E (blessed LocalPolicy nonce SHA-384 digest) */
        {
            APPLE_SEP_ATTEST_PNON_IN pin;
            uint8_t *raw = NULL;
            uint32_t raw_len = 0;

            z_zero(&pin, sizeof(pin));
            pin.PnonOp = AURA_PNON_OP_READ_BLESSED_DIGEST;
            if (ioctl_read_blob(hDev, IOCTL_AURORA_ATTEST_READ_PNON,
                                &pin, (DWORD)sizeof(pin),
                                APPLE_SEP_ATTEST_MAX_PNON_BYTES,
                                &raw, &raw_len, &err)) {
                if (raw_len == AURA_PNON_DIGEST_LEN) {
                    z_copy(b.pnon_blessed_digest, raw, AURA_PNON_DIGEST_LEN);
                    b.has_pnon_blessed_digest = true;
                } else if (raw_len >= AURA_PNON_DIGEST_REPLY_LEN) {
                    z_copy(b.pnon_blessed_digest,
                           raw + AURA_PNON_HEADER_LEN,
                           AURA_PNON_DIGEST_LEN);
                    b.has_pnon_blessed_digest = true;
                } else if (raw_len > 0u) {
                    record_error(&b, "pnon_0e_unexpected_len", raw_len);
                }
                z_free(raw);
            } else {
                record_error(&b, "ioctl_read_pnon_0e", err);
            }
        }

        /* 2f. READ_PNON 0x26 (OIC) */
        {
            APPLE_SEP_ATTEST_PNON_IN pin;
            z_zero(&pin, sizeof(pin));
            pin.PnonOp = AURA_PNON_OP_READ_OIC;
            if (!ioctl_read_blob(hDev, IOCTL_AURORA_ATTEST_READ_PNON,
                                 &pin, (DWORD)sizeof(pin),
                                 APPLE_SEP_ATTEST_MAX_PNON_BYTES,
                                 &b.pnon_oic, &b.pnon_oic_len, &err)) {
                record_error(&b, "ioctl_read_pnon_26", err);
            }
        }

        /* 2g. READ_PNON 0x36 (booted policy) */
        {
            APPLE_SEP_ATTEST_PNON_IN pin;
            z_zero(&pin, sizeof(pin));
            pin.PnonOp = AURA_PNON_OP_READ_BOOTED_POLICY;
            if (!ioctl_read_blob(hDev, IOCTL_AURORA_ATTEST_READ_PNON,
                                 &pin, (DWORD)sizeof(pin),
                                 APPLE_SEP_ATTEST_MAX_PNON_BYTES,
                                 &b.pnon_booted_policy, &b.pnon_booted_policy_len, &err)) {
                record_error(&b, "ioctl_read_pnon_36", err);
            }
        }

        /* 2h. OSKA_DAK (fresh challenge -> Apple-signed oska(DAK) DER blob) */
        if (b.nonce_len >= AURA_DAK_SALT_MIN_LEN && b.nonce_len <= AURA_DAK_SALT_MAX_LEN) {
            APPLE_SEP_ATTEST_OSKA_DAK_IN din;
            z_zero(&din, sizeof(din));
            din.SaltLen = b.nonce_len;
            z_copy(din.Salt, b.nonce, b.nonce_len);
            if (!ioctl_read_blob(hDev, IOCTL_AURORA_ATTEST_OSKA_DAK,
                                 &din, (DWORD)sizeof(din),
                                 APPLE_SEP_ATTEST_MAX_SKS_BYTES,
                                 &b.attestation_der, &b.attestation_der_len, &err)) {
                record_error(&b, "ioctl_oska_dak", err);
            }
        }

        /* 2i. SYSKEY_CERT (skt=9 DAK, skg=2 COMMITTED -> oskc2 device cert chain) */
        {
            APPLE_SEP_ATTEST_SYSKEY_IN sin;
            z_zero(&sin, sizeof(sin));
            sin.Skt = AURA_SYSKEY_DAK;
            sin.Skg = AURA_SYSKEY_GEN_COMMITTED;
            sin.SaltLen = 0u;
            if (!ioctl_read_blob(hDev, IOCTL_AURORA_ATTEST_SYSKEY_CERT,
                                 &sin, (DWORD)sizeof(sin),
                                 APPLE_SEP_ATTEST_MAX_SKS_BYTES,
                                 &b.device_cert_chain, &b.device_cert_chain_len, &err)) {
                record_error(&b, "ioctl_syskey_cert_dak", err);
            }
        }

        CloseHandle(hDev);
    }

    int rc = b.device_opened ? 0 : 1;

    if (json_path != NULL) {
        StrBuf sb;
        if (!build_json_bundle(&b, &sb)) {
            err_str("aurora-attest: out of memory building JSON bundle\n");
            z_free(sb.data);
            rc = 1;
        } else if (z_wstreq(json_path, L"-")) {
            write_all(GetStdHandle(STD_OUTPUT_HANDLE), sb.data, sb.len);
            z_free(sb.data);
        } else {
            HANDLE hf = CreateFileW(
                json_path,
                GENERIC_WRITE,
                0,
                NULL,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                NULL);
            if (hf == INVALID_HANDLE_VALUE) {
                err_str("aurora-attest: failed to create JSON output file\n");
                rc = 1;
            } else {
                write_all(hf, sb.data, sb.len);
                CloseHandle(hf);
            }
            z_free(sb.data);
            print_human_report(&b);
        }
    } else {
        print_human_report(&b);
    }

    z_free(b.mbl);
    z_free(b.lpol);
    z_free(b.pnon_oic);
    z_free(b.pnon_booted_policy);
    z_free(b.attestation_der);
    z_free(b.device_cert_chain);
    return rc;
}

void mainCRTStartup(void)
{
    WCHAR *orig = GetCommandLineW();
    WCHAR *argv[MAX_ARGS];
    size_t wlen = 0;

    while (orig != NULL && orig[wlen] != L'\0')
        wlen++;

    WCHAR *copy = (WCHAR *)z_alloc((wlen + 1u) * sizeof(WCHAR));
    if (copy == NULL)
        ExitProcess(1);

    z_copy(copy, orig, (wlen + 1u) * sizeof(WCHAR));
    int argc = parse_cmdline_w(copy, argv, MAX_ARGS);
    int rc = run_collector(argc, argv);
    z_free(copy);
    ExitProcess((UINT)rc);
}
