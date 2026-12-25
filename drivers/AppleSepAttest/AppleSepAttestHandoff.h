/* SPDX-License-Identifier: MIT */
/*
 * Shared binary ABI for Aurora Windows Secure Boot, SEP CSR Measured Boot,
 * Authenticated UEFI Variable Store pre-staging, and Read-Only SEP Attestation.
 *
 * Mirrored identically across:
 *   - aura:          src/hv/windows/hv_secboot.h
 *   - mu:            Silicon/Apple/AppleSiliconPkg/Include/IndustryStandard/AuraSecBootHandoff.h
 *   - AuroraSilicon: drivers/AppleSepAttest/AppleSepAttestHandoff.h
 */
#ifndef AURA_SHARED_SECBOOT_ABI_H
#define AURA_SHARED_SECBOOT_ABI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AURA_WIN_SECBOOT_ADT_PROP  "aura,windows-secboot-v1"
#define AURA_WIN_SECBOOT_MAGIC     0x31434553u /* 'SEC1' LE */
#define AURA_WIN_SECBOOT_VERSION   1u
#define AURA_WIN_SECBOOT_HVC_CALL  0x4155525345430000ULL /* "AURSEC\0\0" */
#define AURA_WIN_SECBOOT_HVC_ACK   0x415552534F4B0000ULL /* "AURSOK\0\0" */

/* Handoff capability and status flags */
#define AURA_SECBOOT_FLAG_STAGE_INFO_VALID  (1u << 0)
#define AURA_SECBOOT_FLAG_SEP_SHMEM_LIVE    (1u << 1)
#define AURA_SECBOOT_FLAG_SEP_XARM_LIVE     (1u << 2)
#define AURA_SECBOOT_FLAG_SEP_SKS_LIVE      (1u << 3)
#define AURA_SECBOOT_FLAG_SEP_PNON_LIVE     (1u << 4)
#define AURA_SECBOOT_FLAG_CSR_OPEN          (1u << 5)
#define AURA_SECBOOT_FLAG_CSR_LOCKED        (1u << 6)
#define AURA_SECBOOT_FLAG_NVSTORE_PRELOAD   (1u << 7)
#define AURA_SECBOOT_FLAG_ENFORCING         (1u << 8)
#define AURA_SECBOOT_FLAG_TBPM_VALID        (1u << 9)
#define AURA_SECBOOT_FLAG_LP_COIH_VALID     (1u << 10)
#define AURA_SECBOOT_FLAG_LPOL_VALID        (1u << 11)
#define AURA_SECBOOT_FLAG_SEP_DEFERRED_J804 (1u << 12)

/* Aura Stage 1/2 policy, state, and flavour enums */
#define AURA_SECBOOT_POLICY_OFF     0u
#define AURA_SECBOOT_POLICY_AUDIT   1u
#define AURA_SECBOOT_POLICY_ENFORCE 2u

#define AURA_SECBOOT_STATE_UNVERIFIED 0u
#define AURA_SECBOOT_STATE_PARTIAL    1u
#define AURA_SECBOOT_STATE_VERIFIED   2u

#define AURA_SECBOOT_FLAVOUR_DEV    0u
#define AURA_SECBOOT_FLAVOUR_SECURE 1u

/* UEFI Secure Boot modes exposed in AuroraBios & handoff */
#define AURA_UEFI_SECBOOT_DISABLED 0u
#define AURA_UEFI_SECBOOT_AUDIT    1u
#define AURA_UEFI_SECBOOT_ENFORCE  2u

/* UEFI Secure Boot key profiles */
#define AURA_UEFI_KEY_PROFILE_NONE        0u
#define AURA_UEFI_KEY_PROFILE_MS_ONLY     1u
#define AURA_UEFI_KEY_PROFILE_MS_AND_3P   2u
#define AURA_UEFI_KEY_PROFILE_CUSTOM      3u

/* EL2 HVC sub-opcodes (passed in regs[1]) */
#define AURA_SECBOOT_HVC_OP_INFO            0ULL
#define AURA_SECBOOT_HVC_OP_EXTEND          1ULL
#define AURA_SECBOOT_HVC_OP_LOCK            2ULL
#define AURA_SECBOOT_HVC_OP_READ_MBL        3ULL
#define AURA_SECBOOT_HVC_OP_READ_PNON       4ULL
#define AURA_SECBOOT_HVC_OP_READ_LPOL       5ULL
#define AURA_SECBOOT_HVC_OP_GET_INFO_STRUCT 6ULL
#define AURA_SECBOOT_HVC_OP_SKS_ATTEST_DAK  7ULL
#define AURA_SECBOOT_HVC_OP_SKS_SYSKEY_PUB  8ULL
#define AURA_SECBOOT_HVC_OP_SKS_SYSKEY_CERT 9ULL

/* AURMBL01 event types (exact match to aura src/sep_csr.h & verifier.py) */
#define AURA_MBL_EVENT_STAGE1_INFO    1u
#define AURA_MBL_EVENT_STAGE2         2u
#define AURA_MBL_EVENT_UBOOT          3u
#define AURA_MBL_EVENT_DTB            4u
#define AURA_MBL_EVENT_KERNEL         5u
#define AURA_MBL_EVENT_INITRAMFS      6u
#define AURA_MBL_EVENT_CMDLINE        7u
#define AURA_MBL_EVENT_SECBOOT_POLICY 8u
#define AURA_MBL_EVENT_UKI            9u

/* Secboot verdicts (exact match to aura src/secboot.h) */
#define AURA_VERDICT_VERIFIED      0u
#define AURA_VERDICT_BAD_FORMAT    1u
#define AURA_VERDICT_UNKNOWN_KEY   2u
#define AURA_VERDICT_BAD_SIGNATURE 3u
#define AURA_VERDICT_ROLLBACK      4u
#define AURA_VERDICT_UNSIGNED      5u
#define AURA_VERDICT_MEASURED      6u
#define AURA_VERDICT_TEST_KEY      7u

/* Read-only PNON allowlisted opcodes (mirrors Linux apple_sep_attest & pnon) */
#define AURA_PNON_OP_READ_BLESSED_DIGEST 0x0Eu
#define AURA_PNON_OP_READ_OIC            0x26u
#define AURA_PNON_OP_READ_BOOTED_POLICY  0x36u
#define AURA_PNON_OP_READ_AUX            0x3Eu
#define AURA_PNON_HEADER_LEN             32u
#define AURA_PNON_DIGEST_LEN             48u
#define AURA_PNON_DIGEST_REPLY_LEN       (AURA_PNON_HEADER_LEN + AURA_PNON_DIGEST_LEN)

/* Read-only SKS system-key types & generations (mirrors Linux refkey.rs) */
#define AURA_SYSKEY_SIK           1u
#define AURA_SYSKEY_UIK           2u
#define AURA_SYSKEY_OIK           6u
#define AURA_SYSKEY_DAK           9u
#define AURA_SYSKEY_SDAK          10u
#define AURA_SYSKEY_GEN_FACTORY   1u
#define AURA_SYSKEY_GEN_COMMITTED 2u

#define AURA_DAK_SALT_MIN_LEN     16u
#define AURA_DAK_SALT_MAX_LEN     32u
#define AURA_SYSKEY_SALT_MAX_LEN  32u

/* AURMBL01 binary framing constants (matches aura src/sep_csr.h & verifier.py) */
#define AURA_MBL_MAGIC_STR   "AURMBL01"
#define AURA_MBL_VERSION     1u
#define AURA_MBL_HEADER_SIZE 88u
#define AURA_MBL_ENTRY_SIZE  128u

/* Extend request passed at guest PA in regs[2] for OP_EXTEND (128 bytes) */
struct aura_secboot_extend_req {
    uint32_t event_type;
    uint32_t verdict;
    uint32_t data_len;
    uint32_t reserved;
    uint8_t  sha384[48];
    char     component[64];
};

/* DAK attestation request passed at guest PA in regs[2] for OP_SKS_ATTEST_DAK (64 bytes) */
struct aura_secboot_dak_req {
    uint64_t out_pa;
    uint32_t out_cap;
    uint32_t salt_len; /* 16..32 */
    uint8_t  salt[48];
};

/* System-key pub/cert request passed at guest PA in regs[2] for OP_SKS_SYSKEY_{PUB,CERT} (80 bytes) */
struct aura_secboot_syskey_req {
    uint64_t out_pa;
    uint32_t out_cap;
    uint32_t skt;      /* 1=SIK, 2=UIK, 6=OIK, 9=DAK, 10=SDAK */
    uint32_t skg;      /* 1=FACTORY (SIK only), 2=COMMITTED */
    uint32_t salt_len; /* 0..32 (oskc2 only) */
    uint8_t  salt[48];
    uint64_t reserved;
};

/* Byte-identical to Linux include/uapi/linux/apple_sep_attest.h struct sep_attest_info (96 bytes) */
struct aura_sep_attest_info {
    uint32_t version;
    uint32_t sks_ready;
    uint32_t pnon_available;
    uint32_t machine_refkey_present;
    uint32_t handoff_active;
    uint32_t csr_locked;
    uint32_t mbl_len;
    uint8_t  csr_slot_uuid[16];
    uint32_t csr_slot_flags;
    uint8_t  csr_digest[48];
};

/* Raw authenticated UEFI variable store A/B envelope (\EFI\Aurora\authvars_{a,b}.bin) (32 bytes) */
#define AURA_AUTHVARS_MAGIC      0x56415241u /* 'ARAV' LE */
#define AURA_AUTHVARS_VERSION    1u
#define AURA_AUTHVARS_STORE_SIZE 0x80000u    /* 512 KiB */
struct aura_authvars_header {
    uint32_t magic;
    uint32_t version;
    uint64_t generation;
    uint32_t store_size;
    uint32_t payload_crc32;
    uint32_t reserved;
    uint32_t header_crc32;
};

/* Handoff blob at /chosen/aurora,windows-secboot-v1 AND ACPI \_SB.SEC0 (_HID "AURASEC0") (368 bytes) */
struct aura_windows_secboot_handoff {
    uint32_t magic;
    uint32_t version;
    uint32_t total_size;
    uint32_t crc32; /* IEEE CRC32 over bytes [16..total_size) */
    uint32_t flags;
    uint8_t  aura_policy;
    uint8_t  aura_state;
    uint8_t  stage1_flavour;
    uint8_t  stage2_flavour;
    uint32_t apple_secure_boot;
    uint32_t effective_security_mode_ap;
    uint32_t mu_verdict;
    uint32_t mbl_size;
    uint32_t mbl_event_count;
    uint32_t csr_slot_flags;
    uint32_t nvstore_size;
    uint32_t nvstore_generation;
    uint64_t hvc_call;
    uint64_t mbl_pa;
    uint64_t nvstore_pa;
    uint64_t lpol_pa;
    uint32_t lpol_size;
    uint32_t uefi_secboot_mode;
    uint32_t uefi_setup_mode;
    uint32_t uefi_key_profile;
    uint32_t reserved0;
    uint32_t reserved1;
    uint8_t  lp_coih[48];
    uint8_t  tbpm[48];
    uint8_t  mu_sha384[48];
    uint8_t  csr_slot_uuid[16];
    uint8_t  csr_digest[48];
    uint8_t  uefi_policy_sha384[48];
};

/* Binary AURMBL01 header (88 bytes, little-endian) */
struct aura_mbl_header {
    uint8_t  magic[8];
    uint32_t version;
    uint32_t count;
    uint32_t slot_flags;
    uint32_t total_bytes;
    uint8_t  slot_uuid[16];
    uint8_t  final_digest[48];
};

/* Binary AURMBL01 entry (128 bytes, little-endian) */
struct aura_mbl_entry {
    uint32_t seq;
    uint32_t event_type;
    uint32_t verdict;
    uint32_t data_len;
    uint8_t  component_sha384[48];
    char     component[64];
};

/* Compile-time ABI size assertions across all 6 shared structs + AURMBL01 framing */
_Static_assert(sizeof(struct aura_secboot_extend_req) == 128u,
               "aura_secboot_extend_req ABI size must be 128 bytes");
_Static_assert(sizeof(struct aura_secboot_dak_req) == 64u,
               "aura_secboot_dak_req ABI size must be 64 bytes");
_Static_assert(sizeof(struct aura_secboot_syskey_req) == 80u,
               "aura_secboot_syskey_req ABI size must be 80 bytes");
_Static_assert(sizeof(struct aura_sep_attest_info) == 96u,
               "aura_sep_attest_info ABI size must be 96 bytes");
_Static_assert(sizeof(struct aura_authvars_header) == 32u,
               "aura_authvars_header ABI size must be 32 bytes");
_Static_assert(sizeof(struct aura_windows_secboot_handoff) == 368u,
               "aura_windows_secboot_handoff ABI size must be 368 bytes");
_Static_assert(sizeof(struct aura_mbl_header) == AURA_MBL_HEADER_SIZE,
               "aura_mbl_header ABI size must be 88 bytes");
_Static_assert(sizeof(struct aura_mbl_entry) == AURA_MBL_ENTRY_SIZE,
               "aura_mbl_entry ABI size must be 128 bytes");

_Static_assert(offsetof(struct aura_windows_secboot_handoff, flags) == 16u,
               "handoff CRC32 coverage must begin at byte offset 16");
_Static_assert(offsetof(struct aura_windows_secboot_handoff, hvc_call) == 56u,
               "handoff hvc_call offset must be 56");
_Static_assert(offsetof(struct aura_windows_secboot_handoff, lp_coih) == 112u,
               "handoff lp_coih offset must be 112");
_Static_assert(offsetof(struct aura_sep_attest_info, csr_slot_uuid) == 28u,
               "aura_sep_attest_info csr_slot_uuid offset must be 28");
_Static_assert(offsetof(struct aura_sep_attest_info, csr_digest) == 48u,
               "aura_sep_attest_info csr_digest offset must be 48");

static inline uint32_t
AppleSepAttestCrc32(const uint8_t *Data, uint32_t Length)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i;
    uint32_t bit;

    for (i = 0; i < Length; i++) {
        crc ^= (uint32_t)Data[i];
        for (bit = 0; bit < 8u; bit++) {
            if ((crc & 1u) != 0u)
                crc = (crc >> 1) ^ 0xEDB88320u;
            else
                crc >>= 1;
        }
    }
    return ~crc;
}

static inline bool
AppleSepAttestValidateHandoff(const void *Blob, size_t MappedBytes)
{
    const struct aura_windows_secboot_handoff *hdr;
    uint32_t expected_crc;

    if (Blob == NULL || MappedBytes < sizeof(struct aura_windows_secboot_handoff))
        return false;

    hdr = (const struct aura_windows_secboot_handoff *)Blob;
    if (hdr->magic != AURA_WIN_SECBOOT_MAGIC ||
        hdr->version != AURA_WIN_SECBOOT_VERSION ||
        hdr->total_size != sizeof(struct aura_windows_secboot_handoff))
        return false;

    expected_crc = AppleSepAttestCrc32(
        (const uint8_t *)Blob + 16u,
        hdr->total_size - 16u);
    return expected_crc == hdr->crc32;
}

/* Strict allowlist of read-only PNON opcodes (mirrors Linux apple_sep_attest) */
static inline bool
AppleSepAttestPnonOpAllowed(uint32_t Op)
{
    return Op == AURA_PNON_OP_READ_BLESSED_DIGEST ||
           Op == AURA_PNON_OP_READ_OIC ||
           Op == AURA_PNON_OP_READ_BOOTED_POLICY ||
           Op == AURA_PNON_OP_READ_AUX;
}

/* Strict read-only (skt, skg) allowlist matching Linux syskey_readonly_allowed() */
static inline bool
AppleSepAttestSyskeyReadonlyAllowed(uint32_t Skt, uint32_t Skg)
{
    if (Skt == AURA_SYSKEY_SIK && Skg == AURA_SYSKEY_GEN_FACTORY)
        return true;
    if (Skg == AURA_SYSKEY_GEN_COMMITTED &&
        (Skt == AURA_SYSKEY_UIK ||
         Skt == AURA_SYSKEY_OIK ||
         Skt == AURA_SYSKEY_DAK ||
         Skt == AURA_SYSKEY_SDAK))
        return true;
    return false;
}

#endif /* AURA_SHARED_SECBOOT_ABI_H */
