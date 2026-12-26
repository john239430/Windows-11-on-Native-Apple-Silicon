/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioJ804Keystore.c — Secure Enclave set-up layer for Touch ID
 * enrolment on the J804 backend, ported from Aurora Linux
 * (drivers/soc/apple: sks.rs, sbio.rs begin_enrolment_on_enclave,
 * catacomb.rs, scrd.rs, xart_guard.rs).
 *
 * The enclave enrols a finger only for a user whose identity keybag is
 * designated, inside an enrolment context whose owner and master catacombs
 * the host holds, and with a PasscodeValidated SCRD credential:
 *
 *   boot:   keybag absent -> CREATE_KEYBAG (random 32-byte secret, kept by the
 *           host), COPY_KEYBAG, host file; then LOAD_KEYBAG, DESIGNATE_KEYBAG
 *           (user 1000 -> special handle -1000), unload the source handle,
 *           unlock the special bag and LOAD_CATACOMB each saved component.
 *   enrol:  zero identities -> SELECT_CONTEXT(system), save owner/master,
 *           SELECT_CONTEXT(1000), PROTECTED_CONFIG; SCRD create + externalize,
 *           SKS VERIFY_SECRET into the ACM context, SCRD TouchIdEnrollment
 *           policy; BEGIN_ENROL with that ACM context.
 *   done:   SAVE_CATACOMB/CONFIRM_SAVE user then master, SAVE_LOCKOUT, then a
 *           fresh COPY_KEYBAG snapshot of the designated bag.
 *
 * Host state lives in \SystemRoot\ServiceState\AppleMesaBio, a directory whose
 * protected DACL grants SYSTEM alone. Nothing here logs or publishes keys,
 * UUIDs or blob contents: diagnostics are step numbers and status words.
 */
#include <ntifs.h>
#include <bcrypt.h>
#include <ntstrsafe.h>
#include <string.h>

#include "AppleMesaBioJ804.h"

#define KS_TAG                      'sKJM'
#define KS_DIR                      L"\\SystemRoot\\ServiceState\\AppleMesaBio"
#define KS_PARENT_DIR               L"\\SystemRoot\\ServiceState"
#define KS_FILE_KEYBAG              L"keybag.bin"
#define KS_FILE_INTENT              L"keybag.intent"
#define KS_FILE_MASTER              L"catacomb-master.bin"
#define KS_FILE_OWNER               L"catacomb-owner.bin"
#define KS_FILE_USER                L"catacomb-user.bin"
#define KS_FILE_LOCKOUT             L"lockout.bin"
#define KS_FILE_PREVIOUS            L"xart-previous.bin"
#define KS_FILE_INDEX               L"index.bin"

#define KS_USER_ID                  MESA_SBIO_USER_ID_DEFAULT /* 1000, as Linux */
#define KS_SPECIAL_HANDLE           (-(int32_t)KS_USER_ID)
#define KS_CATACOMB_MASTER          (-1)
#define KS_CATACOMB_OWNER           501
#define KS_CONTEXT_SYSTEM           (-1)

#define KS_SECRET_LEN               32U
#define KS_UUID_LEN                 16U
#define KS_WRAPPED_MAX              0x3000U
#define KS_SKS_TIMEOUT_MS           8000U

/* Variant-5 key store (T8112 -> T8122 -> T8132 -> T8142 profile) */
#define KS_CREATE_VARIANT           5U
#define KS_CREATE_BAG_TYPE          0U
#define KS_CREATE_ARG               (-1)
#define KS_DESIGNATE_VARIANT        1U
#define KS_LOCK_STATE_VARIANT       1U
#define KS_LOAD_REPLY_LEN           8U

#define KS_SAVED_MIN                0x22U
#define KS_SAVED_MAX                0x4B000U
#define KS_SAVED_USER_ID_AT         8U
#define KS_PROTECTED_CONFIG_LEN     32U

/* keybag.bin: magic | u32 version | u32 wrapped_len | uuid | secret | crc32 | wrapped */
static const uint8_t g_KsBagMagic[8] = { 'A','M','B','K','B','A','G','1' };
#define KS_BAG_HDR                  (8U + 4U + 4U + KS_UUID_LEN + KS_SECRET_LEN + 4U)

/* DiagKsFlags */
#define KSF_BAG_FILE                (1U << 0)
#define KSF_PROVISIONED             (1U << 1)
#define KSF_LOADED                  (1U << 2)
#define KSF_DESIGNATED              (1U << 3)
#define KSF_SNAPSHOT_BOUND          (1U << 4)
#define KSF_SPECIAL_UNLOCKED        (1U << 5)
#define KSF_RESTORE_MASTER          (1U << 6)
#define KSF_RESTORE_OWNER           (1U << 7)
#define KSF_RESTORE_USER            (1U << 8)
#define KSF_VIEW_SYNCED             (1U << 9)
#define KSF_SAVED_OWNER             (1U << 10)
#define KSF_SAVED_USER              (1U << 11)
#define KSF_SAVED_MASTER            (1U << 12)
#define KSF_SAVED_LOCKOUT           (1U << 13)
#define KSF_RESNAPSHOT              (1U << 14)
#define KSF_INTENT_BLOCKS           (1U << 15)
#define KSF_XART_WRITABLE           (1U << 16)
#define KSF_WINDOW_REWRITE          (1U << 17)
#define KSF_DIR_READY               (1U << 18)
#define KSF_SKS_WEDGED              (1U << 19)
#define KSF_ACM_VALIDATED           (1U << 20)
#define KSF_MATCH_CREDENTIAL        (1U << 21)

typedef struct _KS_BODY {
    uint8_t buf[512];
    size_t  pos;
    int     rc;
} KS_BODY;

/* ------------------------------------------------------------------ */
/* Diagnostics                                                         */
/* ------------------------------------------------------------------ */

static VOID KsStep(PMESA_J804_BACKEND B, uint32_t Step, uint32_t Status)
{
    B->DiagKsStep   = Step;
    B->DiagKsStatus = Status;
}

static VOID KsEnrolStep(PMESA_J804_BACKEND B, uint32_t Step, uint32_t Status)
{
    B->DiagEnrolStep   = Step;
    B->DiagEnrolStatus = Status;
}

VOID MesaJ804KsPublishDiag(PMESA_J804_BACKEND B)
{
    WDFKEY key = NULL;
    struct { PCWSTR n; uint32_t v; } vals[11];
    ULONG i;

    if (B == NULL || B->Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (B->KsWedged)
        B->DiagKsFlags |= KSF_SKS_WEDGED;
    if (B->XartStore != NULL) {
        if (B->XartStore->writes_enabled)
            B->DiagKsFlags |= KSF_XART_WRITABLE;
        if (B->XartStore->guard.setup_rewrites != 0U)
            B->DiagKsFlags |= KSF_WINDOW_REWRITE;
    }
    vals[0].n = L"DiagKsStep";       vals[0].v = B->DiagKsStep;
    vals[1].n = L"DiagKsStatus";     vals[1].v = B->DiagKsStatus;
    vals[2].n = L"DiagKsFlags";      vals[2].v = B->DiagKsFlags;
    vals[3].n = L"DiagEnrolStep";    vals[3].v = B->DiagEnrolStep;
    vals[4].n = L"DiagEnrolStatus";  vals[4].v = B->DiagEnrolStatus;
    vals[5].n = L"DiagXartRefusals";
    vals[5].v = (B->XartStore != NULL) ? B->XartStore->guard.refusals : 0U;
    vals[6].n = L"DiagPostMatch";       vals[6].v = B->DiagPostMatch;
    vals[7].n = L"DiagBgOps";           vals[7].v = B->DiagBgOps;
    vals[8].n = L"DiagTemplateUpdates"; vals[8].v = B->DiagTemplateUpdates;
    vals[9].n = L"DiagPersistFails";    vals[9].v = B->DiagPersistFails;
    vals[10].n = L"DiagPersistOwed";    vals[10].v = B->KsPersistenceOwed ? 1U : 0U;

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfDeviceGetDriver(B->Device), KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;
    for (i = 0; i < RTL_NUMBER_OF(vals); i++) {
        UNICODE_STRING n;
        RtlInitUnicodeString(&n, vals[i].n);
        (void)WdfRegistryAssignULong(key, &n, vals[i].v);
    }
    WdfRegistryClose(key);
}

/* ------------------------------------------------------------------ */
/* Host files: SYSTEM-only directory, atomic replace                   */
/* ------------------------------------------------------------------ */

static NTSTATUS KsBuildSystemOnlySd(PSECURITY_DESCRIPTOR Sd, PACL *AclOut)
{
    PSID system = SeExports->SeLocalSystemSid;
    ULONG aclSize = (ULONG)sizeof(ACL) + (ULONG)sizeof(ACCESS_ALLOWED_ACE) +
                    RtlLengthSid(system);
    PACL acl;
    NTSTATUS st;

    *AclOut = NULL;
    acl = (PACL)ExAllocatePool2(POOL_FLAG_PAGED, aclSize, KS_TAG);
    if (acl == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    st = RtlCreateAcl(acl, aclSize, ACL_REVISION);
    if (NT_SUCCESS(st))
        st = RtlAddAccessAllowedAceEx(acl, ACL_REVISION,
                                      OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE,
                                      FILE_ALL_ACCESS, system);
    if (NT_SUCCESS(st))
        st = RtlCreateSecurityDescriptor(Sd, SECURITY_DESCRIPTOR_REVISION);
    if (NT_SUCCESS(st))
        st = RtlSetDaclSecurityDescriptor(Sd, TRUE, acl, FALSE);
    if (NT_SUCCESS(st))
        ((PISECURITY_DESCRIPTOR)Sd)->Control |= SE_DACL_PROTECTED;
    if (!NT_SUCCESS(st)) {
        ExFreePoolWithTag(acl, KS_TAG);
        return st;
    }
    *AclOut = acl;
    return STATUS_SUCCESS;
}

static NTSTATUS KsOpenDir(PCWSTR Path, PSECURITY_DESCRIPTOR Sd, BOOLEAN Enforce)
{
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    NTSTATUS st;

    RtlInitUnicodeString(&name, Path);
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, Sd);
    st = ZwCreateFile(&h, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | WRITE_DAC | SYNCHRONIZE,
                      &oa, &iosb, NULL,
                      FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                      FILE_OPEN_IF, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
                      FILE_OPEN_REPARSE_POINT,
                      NULL, 0U);
    if (!NT_SUCCESS(st))
        return st;
    if (Enforce && Sd != NULL) {
        FILE_BASIC_INFORMATION basicInfo;
        st = ZwQueryInformationFile(h, &iosb, &basicInfo, sizeof(basicInfo),
                                    FileBasicInformation);
        if (NT_SUCCESS(st) && (basicInfo.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U)
            st = STATUS_ACCESS_DENIED;
        if (NT_SUCCESS(st))
            st = ZwSetSecurityObject(h, DACL_SECURITY_INFORMATION |
                                        PROTECTED_DACL_SECURITY_INFORMATION, Sd);
    }
    ZwClose(h);
    return st;
}

NTSTATUS MesaJ804KsEnsureDir(PMESA_J804_BACKEND B)
{
    SECURITY_DESCRIPTOR sd;
    PACL acl = NULL;
    NTSTATUS st;

    if (B == NULL)
        return STATUS_INVALID_PARAMETER;
    if ((B->DiagKsFlags & KSF_DIR_READY) != 0U)
        return STATUS_SUCCESS;
    st = KsBuildSystemOnlySd(&sd, &acl);
    if (!NT_SUCCESS(st))
        return st;
    (void)KsOpenDir(KS_PARENT_DIR, NULL, FALSE);
    st = KsOpenDir(KS_DIR, &sd, TRUE);
    ExFreePoolWithTag(acl, KS_TAG);
    if (NT_SUCCESS(st))
        B->DiagKsFlags |= KSF_DIR_READY;
    return st;
}

static NTSTATUS KsEnsureDir(PMESA_J804_BACKEND B)
{
    return MesaJ804KsEnsureDir(B);
}

static NTSTATUS KsPath(PCWSTR Name, PCWSTR Suffix, WCHAR *Out, size_t OutChars)
{
    return RtlStringCchPrintfW(Out, OutChars, L"%ws\\%ws%ws", KS_DIR, Name,
                               Suffix != NULL ? Suffix : L"");
}

/* Returns MESA_BIO_ENOENT when the file does not exist. */
static int KsReadFile(PMESA_J804_BACKEND B, PCWSTR Name, uint8_t *Buf, size_t Cap,
                      size_t *LenOut)
{
    WCHAR path[128];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    FILE_STANDARD_INFORMATION info;
    HANDLE h = NULL;
    NTSTATUS st;

    *LenOut = 0U;
    if (!NT_SUCCESS(KsEnsureDir(B)) || !NT_SUCCESS(KsPath(Name, NULL, path, RTL_NUMBER_OF(path))))
        return MESA_BIO_EIO;
    RtlInitUnicodeString(&name, path);
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                      FILE_SHARE_READ, FILE_OPEN,
                      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0U);
    if (st == STATUS_OBJECT_NAME_NOT_FOUND || st == STATUS_OBJECT_PATH_NOT_FOUND)
        return MESA_BIO_ENOENT;
    if (!NT_SUCCESS(st))
        return MESA_BIO_EIO;

    st = ZwQueryInformationFile(h, &iosb, &info, sizeof(info), FileStandardInformation);
    if (NT_SUCCESS(st) && (info.EndOfFile.QuadPart < 0 ||
                           (ULONGLONG)info.EndOfFile.QuadPart > (ULONGLONG)Cap))
        st = STATUS_BUFFER_TOO_SMALL;
    if (NT_SUCCESS(st) && info.EndOfFile.QuadPart > 0) {
        LARGE_INTEGER off;
        off.QuadPart = 0;
        st = ZwReadFile(h, NULL, NULL, NULL, &iosb, Buf, (ULONG)info.EndOfFile.QuadPart,
                        &off, NULL);
        if (NT_SUCCESS(st) && iosb.Information != (ULONG_PTR)info.EndOfFile.QuadPart)
            st = STATUS_END_OF_FILE;
    }
    ZwClose(h);
    if (!NT_SUCCESS(st))
        return MESA_BIO_EIO;
    *LenOut = (size_t)info.EndOfFile.QuadPart;
    return MESA_BIO_OK;
}

static int KsFileExists(PMESA_J804_BACKEND B, PCWSTR Name)
{
    uint8_t one[1];
    size_t len = 0U;
    int rc = KsReadFile(B, Name, one, 0U, &len);
    /* A zero-capacity read of a non-empty file reports EIO, which still means present. */
    return (rc == MESA_BIO_ENOENT) ? 0 : 1;
}

/* Writes Name.tmp write-through, flushes it, then renames it over Name. */
static int KsWriteFile(PMESA_J804_BACKEND B, PCWSTR Name, const uint8_t *Data, size_t Len)
{
    WCHAR tmp[128];
    WCHAR dst[128];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    NTSTATUS st;
    union {
        FILE_RENAME_INFORMATION info;
        uint8_t raw[sizeof(FILE_RENAME_INFORMATION) + sizeof(dst)];
    } ren;
    size_t dstBytes;

    if (Len > 0xFFFFFFFFU || !NT_SUCCESS(KsEnsureDir(B)) ||
        !NT_SUCCESS(KsPath(Name, L".tmp", tmp, RTL_NUMBER_OF(tmp))) ||
        !NT_SUCCESS(KsPath(Name, NULL, dst, RTL_NUMBER_OF(dst))))
        return MESA_BIO_EIO;

    RtlInitUnicodeString(&name, tmp);
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateFile(&h, GENERIC_WRITE | DELETE | SYNCHRONIZE, &oa, &iosb, NULL,
                      FILE_ATTRIBUTE_NORMAL, 0U, FILE_OVERWRITE_IF,
                      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
                      FILE_WRITE_THROUGH, NULL, 0U);
    if (!NT_SUCCESS(st))
        return MESA_BIO_EIO;

    if (Len > 0U) {
        LARGE_INTEGER off;
        off.QuadPart = 0;
        st = ZwWriteFile(h, NULL, NULL, NULL, &iosb, (PVOID)Data, (ULONG)Len, &off, NULL);
        if (NT_SUCCESS(st) && iosb.Information != (ULONG_PTR)Len)
            st = STATUS_DISK_FULL;
    }
    if (NT_SUCCESS(st))
        st = ZwFlushBuffersFile(h, &iosb);
    if (NT_SUCCESS(st)) {
        RtlZeroMemory(&ren, sizeof(ren));
        dstBytes = wcslen(dst) * sizeof(WCHAR);
        ren.info.ReplaceIfExists = TRUE;
        ren.info.RootDirectory   = NULL;
        ren.info.FileNameLength  = (ULONG)dstBytes;
        RtlCopyMemory(ren.info.FileName, dst, dstBytes);
        st = ZwSetInformationFile(h, &iosb, &ren.info,
                                  (ULONG)(FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName) + dstBytes),
                                  FileRenameInformation);
    }
    if (!NT_SUCCESS(st)) {
        FILE_DISPOSITION_INFORMATION del;
        del.DeleteFile = TRUE;
        (void)ZwSetInformationFile(h, &iosb, &del, sizeof(del), FileDispositionInformation);
    }
    ZwClose(h);
    return NT_SUCCESS(st) ? MESA_BIO_OK : MESA_BIO_EIO;
}

static int KsDeleteFile(PMESA_J804_BACKEND B, PCWSTR Name)
{
    WCHAR path[128];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    NTSTATUS st;

    if (!NT_SUCCESS(KsEnsureDir(B)) || !NT_SUCCESS(KsPath(Name, NULL, path, RTL_NUMBER_OF(path))))
        return MESA_BIO_EIO;
    RtlInitUnicodeString(&name, path);
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwDeleteFile(&oa);
    if (st == STATUS_OBJECT_NAME_NOT_FOUND)
        return MESA_BIO_OK;
    return NT_SUCCESS(st) ? MESA_BIO_OK : MESA_BIO_EIO;
}

/* xART guard callback: appends a rewritten record's previous value. */
int MesaJ804KsSaveXartPrevious(void *Ctx, const mesa_xart_key_t *Key,
                               const uint8_t *Value, size_t Len, uint8_t Why)
{
    PMESA_J804_BACKEND B = (PMESA_J804_BACKEND)Ctx;
    const size_t cap = 0x40000U;
    uint8_t *buf;
    size_t have = 0U;
    size_t need;
    int rc;

    if (B == NULL || Key == NULL || Value == NULL || Len > MESA_XART_MAX_VALUE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return MESA_BIO_EIO;

    buf = (uint8_t *)ExAllocatePool2(POOL_FLAG_PAGED, cap, KS_TAG);
    if (buf == NULL)
        return MESA_BIO_EIO;
    rc = KsReadFile(B, KS_FILE_PREVIOUS, buf, cap, &have);
    if (rc == MESA_BIO_ENOENT) {
        have = 0U;
        rc = MESA_BIO_OK;
    }
    need = have + 4U + 4U + KS_UUID_LEN + 4U + Len;
    if (rc == MESA_BIO_OK && need > cap)
        rc = MESA_BIO_ENOSPC;
    if (rc == MESA_BIO_OK) {
        uint8_t *p = buf + have;
        p[0] = 'A'; p[1] = 'X'; p[2] = 'G'; p[3] = 'P';
        p[4] = Why; p[5] = Key->kind; p[6] = 0U; p[7] = 0U;
        RtlCopyMemory(p + 8U, Key->uuid, KS_UUID_LEN);
        mesa_le32_write(p + 8U + KS_UUID_LEN, (uint32_t)Len);
        RtlCopyMemory(p + 12U + KS_UUID_LEN, Value, Len);
        rc = KsWriteFile(B, KS_FILE_PREVIOUS, buf, need);
    }
    mesa_secure_zero(buf, cap);
    ExFreePoolWithTag(buf, KS_TAG);
    return rc;
}

/* ------------------------------------------------------------------ */
/* SKS exchange (EP 0x12)                                              */
/* ------------------------------------------------------------------ */

static VOID KsBodyInit(KS_BODY *b)
{
    b->pos = 0U;
    b->rc  = MESA_BIO_OK;
}
static VOID KsPutU32(KS_BODY *b, uint32_t v)
{
    if (b->rc == MESA_BIO_OK) b->rc = mesa_j804_sks_body_put_u32(b->buf, sizeof(b->buf), &b->pos, v);
}
static VOID KsPutI32(KS_BODY *b, int32_t v)
{
    if (b->rc == MESA_BIO_OK) b->rc = mesa_j804_sks_body_put_i32(b->buf, sizeof(b->buf), &b->pos, v);
}
static VOID KsPutU64(KS_BODY *b, uint64_t v)
{
    if (b->rc == MESA_BIO_OK) b->rc = mesa_j804_sks_body_put_u64(b->buf, sizeof(b->buf), &b->pos, v);
}
static VOID KsPutBlob(KS_BODY *b, const uint8_t *p, size_t n)
{
    if (b->rc == MESA_BIO_OK) b->rc = mesa_j804_sks_body_put_blob(b->buf, sizeof(b->buf), &b->pos, p, n);
}

/*
 * Sends one SKS request built from Body and waits for the reply with the same
 * selector and sequence. On return *Status is the signed mailbox status and
 * (*RBody, *RLen) the parsed response body inside B->KsResp (may be empty).
 */
static int KsSksCall(PMESA_J804_BACKEND B, uint8_t Op, const uint8_t *Body, size_t BodyLen,
                     int8_t *Status, const uint8_t **RBody, size_t *RLen)
{
    PUCHAR in_ool  = (PUCHAR)B->ArenaWin.Va + MESA_J804_ARENA_SKS_IN_OFF;
    PUCHAR out_ool = (PUCHAR)B->ArenaWin.Va + MESA_J804_ARENA_SKS_OUT_OFF;
    size_t img_len = 0U;
    size_t resp_len;
    uint8_t seq;
    ULONGLONG deadline;
    int rc;

    *Status = -1;
    *RBody  = NULL;
    *RLen   = 0U;
    if (!B->OolReady || !B->EpSks || B->KsImg == NULL || B->KsResp == NULL)
        return MESA_BIO_EIO;
    if (B->KsWedged)
        return MESA_BIO_EIO;

    rc = mesa_j804_sks_build_request((B->KsIpcVersion == 2U) ? 2U : 1U,
                                     KeQueryInterruptTime() / 10ULL, Body, BodyLen,
                                     B->KsImg, MESA_J804_ARENA_SKS_IN_SIZE, &img_len);
    if (rc != MESA_BIO_OK)
        return rc;

    RtlZeroMemory(in_ool, MESA_J804_ARENA_SKS_IN_SIZE);
    RtlZeroMemory(out_ool, MESA_J804_ARENA_SKS_OUT_SIZE);
    RtlCopyMemory(in_ool, B->KsImg, img_len);
    mesa_secure_zero(B->KsImg, img_len);
    KeMemoryBarrier();

    seq = mesa_j804_sks_seq_from_counter(B->SksSeqCounter++);
    B->SksWaitActive   = TRUE;
    B->SksWaitSelector = Op;
    B->SksWaitSeq      = seq;
    B->SksReplyReady   = FALSE;

    rc = MesaJ804MboxSend(B, mesa_j804_encode_sks(Op, seq, (uint16_t)img_len));
    if (rc != MESA_BIO_OK) {
        B->SksWaitActive = FALSE;
        RtlZeroMemory(in_ool, MESA_J804_ARENA_SKS_IN_SIZE);
        return rc;
    }

    {
        ULONG spinUs = 0U;

        deadline = MesaJ804NowMs() + KS_SKS_TIMEOUT_MS;
        while (!B->SksReplyReady) {
            (void)MesaJ804PumpMailbox(B, 32U);
            if (B->SksReplyReady)
                break;
            if (MesaJ804NowMs() > deadline) {
                /* A lost reply may still be writing: never send another this boot. */
                B->SksWaitActive = FALSE;
                B->KsWedged = TRUE;
                return MESA_BIO_ETIMEDOUT;
            }
            MesaJ804WaitStep(&spinUs, 1U);
        }
    }
    B->SksWaitActive = FALSE;
    KeMemoryBarrier();

    *Status  = B->SksReply.status;
    resp_len = (size_t)B->SksReply.response_size;
    if (resp_len > MESA_J804_ARENA_SKS_OUT_SIZE)
        resp_len = MESA_J804_ARENA_SKS_OUT_SIZE;
    RtlZeroMemory(B->KsResp, MESA_J804_ARENA_SKS_OUT_SIZE);
    if (resp_len > 0U) {
        RtlCopyMemory(B->KsResp, out_ool, resp_len);
        if (mesa_j804_sks_parse_response(B->KsResp, resp_len, RBody, RLen) != MESA_BIO_OK) {
            *RBody = NULL;
            *RLen  = 0U;
        }
    }
    RtlZeroMemory(in_ool, MESA_J804_ARENA_SKS_IN_SIZE);
    RtlZeroMemory(out_ool, MESA_J804_ARENA_SKS_OUT_SIZE);
    return MESA_BIO_OK;
}

static int KsSksSend(PMESA_J804_BACKEND B, uint8_t Op, KS_BODY *Body, int8_t *Status,
                     const uint8_t **RBody, size_t *RLen)
{
    int rc;

    if (Body->rc != MESA_BIO_OK) {
        mesa_secure_zero(Body->buf, sizeof(Body->buf));
        return Body->rc;
    }
    rc = KsSksCall(B, Op, Body->buf, Body->pos, Status, RBody, RLen);
    mesa_secure_zero(Body->buf, sizeof(Body->buf));
    return rc;
}

/* COPY_UUID (0x06) or COPY_KEYBAG (0x02) of Handle: {u32 status, blob}. */
static int KsSksCopy(PMESA_J804_BACKEND B, uint8_t Op, int32_t Handle,
                     uint8_t *Out, size_t Cap, size_t *OutLen)
{
    KS_BODY body;
    const uint8_t *rb = NULL;
    const uint8_t *blob = NULL;
    size_t rl = 0U, blen = 0U, next = 0U;
    int8_t status = -1;
    int rc;

    *OutLen = 0U;
    KsBodyInit(&body);
    KsPutU32(&body, 0U);
    KsPutU64(&body, MESA_SKS_CLIENT_ID);
    KsPutI32(&body, Handle);
    rc = KsSksSend(B, Op, &body, &status, &rb, &rl);
    if (rc != MESA_BIO_OK)
        return rc;
    if (status != 0 || rb == NULL || rl < 4U || mesa_le32_read(rb) != 0U ||
        mesa_j804_sks_read_blob(rb, rl, 4U, &blob, &blen, &next) != MESA_BIO_OK ||
        blen == 0U || blen > Cap) {
        B->DiagKsStatus = (uint32_t)(uint8_t)status;
        return MESA_BIO_EIO;
    }
    RtlCopyMemory(Out, blob, blen);
    *OutLen = blen;
    return MESA_BIO_OK;
}

static VOID KsSksUnload(PMESA_J804_BACKEND B, int32_t Handle)
{
    KS_BODY body;
    const uint8_t *rb = NULL;
    size_t rl = 0U;
    int8_t status = -1;

    KsBodyInit(&body);
    KsPutU32(&body, 0U);
    KsPutU64(&body, MESA_SKS_CLIENT_ID);
    KsPutI32(&body, Handle);
    (void)KsSksSend(B, MESA_SKS_OP_UNLOAD_KEYBAG, &body, &status, &rb, &rl);
}

/*
 * Sepos13 (M1 / pre-26.3 M2 Pro/Max) endpoint init before any keybag request
 * (Linux sks.rs sks_init_endpoint):
 *   1. GET_CAPABILITIES (0x4D): {u32(0), u64(1), blob("")} -> capability word
 *      sets IPC header version = min(word, 2).
 *   2. SET_ENV (0x2A): {u32(0), u64(1), blob({1, cpx_mode=2, 4, 0x400 zeros})}.
 */
static int KsInitEndpoint(PMESA_J804_BACKEND B)
{
    KS_BODY body;
    const uint8_t *rb = NULL;
    size_t rl = 0U;
    int8_t status = -1;
    uint64_t capWord;
    uint8_t *envBuf;
    uint8_t *setEnvBody;
    size_t setEnvBodyCap = MESA_SKS_SET_ENV_LEN + 32U;
    size_t pos = 0U;
    int rc;

    if (!B->Sepos13 || B->KsEndpointInited)
        return MESA_BIO_OK;

    B->KsIpcVersion = 1U;

    KsBodyInit(&body);
    KsPutU32(&body, 0U);
    KsPutU64(&body, 1ULL);
    KsPutBlob(&body, NULL, 0U);
    rc = KsSksSend(B, MESA_SKS_OP_GET_CAPABILITIES, &body, &status, &rb, &rl);
    if (rc != MESA_BIO_OK || status != 0 || rb == NULL || rl < 12U) {
        KsStep(B, 5U, (rc != MESA_BIO_OK) ? (uint32_t)rc : (uint32_t)(uint8_t)status);
        return MESA_BIO_EIO;
    }
    capWord = mesa_le64_read(rb + 4U);
    if (capWord == 0ULL) {
        KsStep(B, 6U, 0U);
        return MESA_BIO_EIO;
    }
    B->KsIpcVersion = (capWord < 2ULL) ? 1U : 2U;

    envBuf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, MESA_SKS_SET_ENV_LEN, KS_TAG);
    setEnvBody = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, setEnvBodyCap, KS_TAG);
    if (envBuf == NULL || setEnvBody == NULL) {
        if (envBuf != NULL) ExFreePoolWithTag(envBuf, KS_TAG);
        if (setEnvBody != NULL) ExFreePoolWithTag(setEnvBody, KS_TAG);
        KsStep(B, 7U, 0U);
        return MESA_BIO_EIO;
    }

    RtlZeroMemory(envBuf, MESA_SKS_SET_ENV_LEN);
    mesa_le32_write(envBuf + 0U, 1U);
    mesa_le32_write(envBuf + 4U, MESA_SKS_CPX_ENC_MODE_DEFAULT);
    mesa_le32_write(envBuf + 8U, MESA_SKS_SET_ENV_FALSE);

    rc = mesa_j804_sks_body_put_u32(setEnvBody, setEnvBodyCap, &pos, 0U);
    if (rc == MESA_BIO_OK)
        rc = mesa_j804_sks_body_put_u64(setEnvBody, setEnvBodyCap, &pos, 1ULL);
    if (rc == MESA_BIO_OK)
        rc = mesa_j804_sks_body_put_blob(setEnvBody, setEnvBodyCap, &pos,
                                         envBuf, MESA_SKS_SET_ENV_LEN);
    if (rc == MESA_BIO_OK)
        rc = KsSksCall(B, MESA_SKS_OP_SET_ENV, setEnvBody, pos, &status, &rb, &rl);

    mesa_secure_zero(envBuf, MESA_SKS_SET_ENV_LEN);
    mesa_secure_zero(setEnvBody, setEnvBodyCap);
    ExFreePoolWithTag(envBuf, KS_TAG);
    ExFreePoolWithTag(setEnvBody, KS_TAG);

    if (rc != MESA_BIO_OK || status != 0 || rb == NULL || rl != 4U ||
        mesa_le32_read(rb) != 0U) {
        KsStep(B, 8U, (rc != MESA_BIO_OK) ? (uint32_t)rc : (uint32_t)(uint8_t)status);
        return MESA_BIO_EIO;
    }

    B->KsEndpointInited = TRUE;
    return MESA_BIO_OK;
}

/* ------------------------------------------------------------------ */
/* Identity keybag file                                                */
/* ------------------------------------------------------------------ */

static int KsWriteBag(PMESA_J804_BACKEND B, const uint8_t *Wrapped, size_t WrappedLen,
                      const uint8_t Uuid[KS_UUID_LEN], const uint8_t Secret[KS_SECRET_LEN])
{
    uint8_t *file;
    size_t len = KS_BAG_HDR + WrappedLen;
    uint32_t crc;
    int rc;

    if (WrappedLen == 0U || WrappedLen > KS_WRAPPED_MAX)
        return MESA_BIO_EINVAL;
    file = (uint8_t *)ExAllocatePool2(POOL_FLAG_PAGED, len, KS_TAG);
    if (file == NULL)
        return MESA_BIO_EIO;
    RtlCopyMemory(file, g_KsBagMagic, 8U);
    mesa_le32_write(file + 8U, 1U);
    mesa_le32_write(file + 12U, (uint32_t)WrappedLen);
    RtlCopyMemory(file + 16U, Uuid, KS_UUID_LEN);
    RtlCopyMemory(file + 16U + KS_UUID_LEN, Secret, KS_SECRET_LEN);
    RtlCopyMemory(file + KS_BAG_HDR, Wrapped, WrappedLen);
    mesa_le32_write(file + KS_BAG_HDR - 4U, 0U);
    crc = mesa_crc32_ieee(file, len);
    mesa_le32_write(file + KS_BAG_HDR - 4U, crc);
    rc = KsWriteFile(B, KS_FILE_KEYBAG, file, len);
    mesa_secure_zero(file, len);
    ExFreePoolWithTag(file, KS_TAG);
    return rc;
}

/* Reads keybag.bin into B->KsUuid/KsSecret and Wrapped. ENOENT if absent. */
static int KsReadBag(PMESA_J804_BACKEND B, uint8_t *Wrapped, size_t Cap, size_t *WrappedLen)
{
    const size_t fcap = KS_BAG_HDR + KS_WRAPPED_MAX;
    uint8_t *file;
    size_t len = 0U;
    uint32_t wlen, crc;
    int rc;

    *WrappedLen = 0U;
    file = (uint8_t *)ExAllocatePool2(POOL_FLAG_PAGED, fcap, KS_TAG);
    if (file == NULL)
        return MESA_BIO_EIO;
    rc = KsReadFile(B, KS_FILE_KEYBAG, file, fcap, &len);
    if (rc == MESA_BIO_OK) {
        wlen = (len >= KS_BAG_HDR) ? mesa_le32_read(file + 12U) : 0U;
        crc  = (len >= KS_BAG_HDR) ? mesa_le32_read(file + KS_BAG_HDR - 4U) : 0U;
        if (len < KS_BAG_HDR || memcmp(file, g_KsBagMagic, 8U) != 0 ||
            mesa_le32_read(file + 8U) != 1U || wlen == 0U || wlen > Cap ||
            len != KS_BAG_HDR + (size_t)wlen) {
            rc = MESA_BIO_EBADMSG;
        } else {
            mesa_le32_write(file + KS_BAG_HDR - 4U, 0U);
            if (mesa_crc32_ieee(file, len) != crc) {
                rc = MESA_BIO_EBADMSG;
            } else {
                RtlCopyMemory(B->KsUuid, file + 16U, KS_UUID_LEN);
                RtlCopyMemory(B->KsSecret, file + 16U + KS_UUID_LEN, KS_SECRET_LEN);
                RtlCopyMemory(Wrapped, file + KS_BAG_HDR, wlen);
                *WrappedLen = wlen;
                B->KsHaveBag = TRUE;
            }
        }
    }
    mesa_secure_zero(file, fcap);
    ExFreePoolWithTag(file, KS_TAG);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Keybag provisioning, recovery and designation (boot)                */
/* ------------------------------------------------------------------ */

static int KsProvision(PMESA_J804_BACKEND B, uint8_t *Wrapped, size_t Cap)
{
    KS_BODY body;
    const uint8_t *rb = NULL;
    const uint8_t *blob = NULL;
    size_t rl = 0U, blen = 0U, next = 0U, wlen = 0U, ulen = 0U;
    uint8_t secret[KS_SECRET_LEN];
    uint8_t uuid[KS_UUID_LEN];
    uint8_t bag_uuid[KS_UUID_LEN];
    uint8_t intent = 1U;
    int8_t status = -1;
    int32_t handle;
    int rc;

    if (B->XartStore == NULL || !B->XartStore->writes_enabled) {
        KsStep(B, 12U, 0U);     /* needs xART writes (XartReadOnly unset) */
        return MESA_BIO_EIO;
    }
    if (!NT_SUCCESS(BCryptGenRandom(NULL, secret, sizeof(secret), BCRYPT_USE_SYSTEM_PREFERRED_RNG)) ||
        !NT_SUCCESS(BCryptGenRandom(NULL, uuid, sizeof(uuid), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
        KsStep(B, 13U, 0U);
        return MESA_BIO_EIO;
    }
    uuid[6] = (uint8_t)((uuid[6] & 0x0FU) | 0x40U);
    uuid[8] = (uint8_t)((uuid[8] & 0x3FU) | 0x80U);

    /* The intent outlives a crash mid-create, so a create is never sent twice blind. */
    if (KsWriteFile(B, KS_FILE_INTENT, &intent, 1U) != MESA_BIO_OK) {
        KsStep(B, 14U, 0U);
        mesa_secure_zero(secret, sizeof(secret));
        return MESA_BIO_EIO;
    }

    if (!mesa_xart_guard_window_open(B->XartStore, MESA_XART_WINDOW_KEYBAG_CREATE)) {
        KsStep(B, 15U, 0U);
        mesa_secure_zero(secret, sizeof(secret));
        return MESA_BIO_EIO;
    }

    {
        uint32_t createVariant = B->Sepos13 ? MESA_SKS_CREATE_VARIANT_13 : KS_CREATE_VARIANT;
        uint32_t createBagType = B->Sepos13 ? MESA_SKS_CREATE_BAG_TYPE_13 : KS_CREATE_BAG_TYPE;
        BOOLEAN replyOk = FALSE;

        KsBodyInit(&body);
        KsPutU32(&body, createVariant);
        KsPutU64(&body, MESA_SKS_CLIENT_ID);
        KsPutU32(&body, createBagType);
        KsPutI32(&body, KS_CREATE_ARG);
        KsPutBlob(&body, secret, sizeof(secret));
        KsPutBlob(&body, NULL, 0U);
        KsPutBlob(&body, uuid, sizeof(uuid));
        if (!B->Sepos13) {
            KsPutBlob(&body, NULL, 0U);
            KsPutU64(&body, 0ULL);
            KsPutU64(&body, 0ULL);
            KsPutBlob(&body, NULL, 0U);
        }
        rc = KsSksSend(B, MESA_SKS_OP_CREATE_KEYBAG, &body, &status, &rb, &rl);
        if (rc != MESA_BIO_OK) {
            mesa_xart_guard_window_close(B->XartStore);
            KsStep(B, 16U, (uint32_t)rc);
            mesa_secure_zero(secret, sizeof(secret));
            return rc;
        }
        if (status == 0 && rb != NULL && rl >= 8U &&
            mesa_le32_read(rb) == createVariant &&
            (int32_t)mesa_le32_read(rb + 4U) >= 0) {
            if (B->Sepos13) {
                replyOk = (rl == 8U) ? TRUE : FALSE;
            } else {
                replyOk = (rl >= 12U &&
                           mesa_j804_sks_read_blob(rb, rl, 8U, &blob, &blen, &next) == MESA_BIO_OK &&
                           next == rl) ? TRUE : FALSE;
            }
        }
        if (!replyOk) {
            mesa_xart_guard_window_close(B->XartStore);
            /* An answered refusal created nothing: the next boot may try again. */
            if (status != 0)
                (void)KsDeleteFile(B, KS_FILE_INTENT);
            KsStep(B, 17U, (uint32_t)(uint8_t)status);
            mesa_secure_zero(secret, sizeof(secret));
            return MESA_BIO_EIO;
        }
        handle = (int32_t)mesa_le32_read(rb + 4U);
    }

    mesa_xart_guard_window_set(B->XartStore, MESA_XART_WINDOW_KEYBAG_SETUP);
    if (B->Sepos13) {
        /* 13.5 names an identity keybag by the host-generated UUID it was created with. */
        RtlCopyMemory(bag_uuid, uuid, KS_UUID_LEN);
    } else {
        rc = KsSksCopy(B, MESA_SKS_OP_COPY_UUID, handle, bag_uuid, sizeof(bag_uuid), &ulen);
        if (rc == MESA_BIO_OK && ulen != KS_UUID_LEN)
            rc = MESA_BIO_EIO;
        if (rc != MESA_BIO_OK) {
            KsStep(B, 18U, B->DiagKsStatus);
            goto out;
        }
    }
    rc = KsSksCopy(B, MESA_SKS_OP_COPY_KEYBAG, handle, Wrapped, Cap, &wlen);
    if (rc != MESA_BIO_OK) {
        KsStep(B, 19U, B->DiagKsStatus);
        goto out;
    }
    rc = KsWriteBag(B, Wrapped, wlen, bag_uuid, secret);
    if (rc != MESA_BIO_OK) {
        KsStep(B, 20U, 0U);
        goto out;
    }
    (void)KsDeleteFile(B, KS_FILE_INTENT);
    KsSksUnload(B, handle);
    B->KsProvisioned = TRUE;
    B->DiagKsFlags |= KSF_PROVISIONED;
    KsStep(B, 21U, 0U);

out:
    mesa_xart_guard_window_close(B->XartStore);
    mesa_secure_zero(secret, sizeof(secret));
    mesa_secure_zero(Wrapped, Cap);
    return rc;
}

/* LOAD_KEYBAG + COPY_UUID check. Returns the loaded source handle. */
static int KsRecover(PMESA_J804_BACKEND B, const uint8_t *Wrapped, size_t WrappedLen,
                     int32_t *HandleOut)
{
    KS_BODY body;
    const uint8_t *rb = NULL;
    size_t rl = 0U, ulen = 0U;
    uint8_t got[KS_UUID_LEN];
    int8_t status = -1;
    int32_t handle;
    int rc;

    /*
     * On Sepos13, LOAD_KEYBAG addresses the enclave-resident identity bag by
     * its 16-byte generated lookup UUID (Linux sks.rs sks_recover). On Variant5,
     * it takes the wrapped bag blob.
     */
    {
        const uint8_t *loadKey = B->Sepos13 ? B->KsUuid : Wrapped;
        size_t loadKeyLen = B->Sepos13 ? KS_UUID_LEN : WrappedLen;

        if (loadKeyLen + 32U > sizeof(body.buf)) {
            uint8_t *big = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, loadKeyLen + 32U, KS_TAG);
            size_t pos = 0U;
            if (big == NULL)
                return MESA_BIO_EIO;
            rc = mesa_j804_sks_body_put_u32(big, loadKeyLen + 32U, &pos, 0U);
            if (rc == MESA_BIO_OK)
                rc = mesa_j804_sks_body_put_u64(big, loadKeyLen + 32U, &pos, MESA_SKS_CLIENT_ID);
            if (rc == MESA_BIO_OK)
                rc = mesa_j804_sks_body_put_blob(big, loadKeyLen + 32U, &pos, loadKey, loadKeyLen);
            if (rc == MESA_BIO_OK)
                rc = KsSksCall(B, MESA_SKS_OP_LOAD_KEYBAG, big, pos, &status, &rb, &rl);
            mesa_secure_zero(big, loadKeyLen + 32U);
            ExFreePoolWithTag(big, KS_TAG);
        } else {
            KsBodyInit(&body);
            KsPutU32(&body, 0U);
            KsPutU64(&body, MESA_SKS_CLIENT_ID);
            KsPutBlob(&body, loadKey, loadKeyLen);
            rc = KsSksSend(B, MESA_SKS_OP_LOAD_KEYBAG, &body, &status, &rb, &rl);
        }
    }
    if (rc != MESA_BIO_OK) {
        KsStep(B, 30U, (uint32_t)rc);
        return rc;
    }
    if (status != 0 || rb == NULL || rl != KS_LOAD_REPLY_LEN ||
        mesa_le32_read(rb) != 0U || (int32_t)mesa_le32_read(rb + 4U) < 0) {
        KsStep(B, 31U, (status != 0) ? (uint32_t)(uint8_t)status
                                     : (rb != NULL && rl >= 4U ? mesa_le32_read(rb) : 0xFFFFU));
        return MESA_BIO_EIO;
    }
    handle = (int32_t)mesa_le32_read(rb + 4U);
    B->DiagKsFlags |= KSF_LOADED;

    rc = KsSksCopy(B, MESA_SKS_OP_COPY_UUID, handle, got, sizeof(got), &ulen);
    if (rc != MESA_BIO_OK || ulen != KS_UUID_LEN ||
        (!B->Sepos13 && RtlCompareMemory(got, B->KsUuid, KS_UUID_LEN) != KS_UUID_LEN)) {
        KsStep(B, 32U, B->DiagKsStatus);
        KsSksUnload(B, handle);
        return MESA_BIO_EIO;
    }
    RtlCopyMemory(B->KsBagUuid, got, KS_UUID_LEN);
    *HandleOut = handle;
    return MESA_BIO_OK;
}

static int KsDesignate(PMESA_J804_BACKEND B, int32_t Source)
{
    KS_BODY body;
    const uint8_t *rb = NULL;
    size_t rl = 0U;
    int8_t status = -1;
    uint32_t variant = B->Sepos13 ? MESA_SKS_DESIGNATE_VARIANT_13 : KS_DESIGNATE_VARIANT;
    int rc;

    KsBodyInit(&body);
    KsPutU32(&body, variant);
    KsPutU64(&body, MESA_SKS_CLIENT_ID);
    KsPutI32(&body, Source);
    KsPutI32(&body, KS_SPECIAL_HANDLE);
    if (B->Sepos13) {
        /* 13.5 designate ends after an empty blob (no secret, no flags trailer). */
        KsPutBlob(&body, NULL, 0U);
    } else {
        KsPutBlob(&body, B->KsSecret, KS_SECRET_LEN);
        KsPutU64(&body, 0ULL);
    }
    rc = KsSksSend(B, MESA_SKS_OP_DESIGNATE_KEYBAG, &body, &status, &rb, &rl);
    if (rc != MESA_BIO_OK) {
        KsStep(B, 40U, (uint32_t)rc);
        return rc;
    }
    if (status != 0 || rb == NULL || rl != 4U || mesa_le32_read(rb) != variant) {
        KsStep(B, 41U, (uint32_t)(uint8_t)status);
        return MESA_BIO_EIO;
    }
    B->KsDesignated = TRUE;
    B->DiagKsFlags |= KSF_DESIGNATED;
    return MESA_BIO_OK;
}

/*
 * Unlock the designated special handle (-1000) to state 0 (Linux sks.rs
 * sks_req_unlock_special):
 *   - Sepos13: DEVICE_STATE_TRANSITION (0x18) v0 with flags before secret blob
 *   - Variant5: CHANGE_LOCK_STATE (0x04) v1 with flags after secret blob
 */
static int KsUnlockSpecial(PMESA_J804_BACKEND B)
{
    KS_BODY body;
    const uint8_t *rb = NULL;
    size_t rl = 0U;
    int8_t status = -1;
    int rc;

    KsBodyInit(&body);
    if (B->Sepos13) {
        KsPutU32(&body, 0U);
        KsPutU64(&body, MESA_SKS_CLIENT_ID);
        KsPutI32(&body, KS_SPECIAL_HANDLE);
        KsPutI32(&body, 0);
        KsPutU64(&body, 0ULL);
        KsPutBlob(&body, B->KsSecret, KS_SECRET_LEN);
        rc = KsSksSend(B, MESA_SKS_OP_DEVICE_STATE_TRANS, &body, &status, &rb, &rl);
    } else {
        KsPutU32(&body, KS_LOCK_STATE_VARIANT);
        KsPutU64(&body, MESA_SKS_CLIENT_ID);
        KsPutI32(&body, KS_SPECIAL_HANDLE);
        KsPutI32(&body, 0);
        KsPutBlob(&body, B->KsSecret, KS_SECRET_LEN);
        KsPutU64(&body, 0ULL);
        rc = KsSksSend(B, MESA_SKS_OP_CHANGE_LOCK_STATE, &body, &status, &rb, &rl);
    }
    if (rc != MESA_BIO_OK || status != 0)
        return MESA_BIO_EIO;
    B->DiagKsFlags |= KSF_SPECIAL_UNLOCKED;
    return MESA_BIO_OK;
}

/* ------------------------------------------------------------------ */
/* Catacombs (SBIO 0x6B/0x6C/0x37/0x6D) and lockout (0x70)             */
/* ------------------------------------------------------------------ */

static PCWSTR KsCatacombFile(int32_t Who)
{
    if (Who == KS_CATACOMB_MASTER) return KS_FILE_MASTER;
    if (Who == KS_CATACOMB_OWNER)  return KS_FILE_OWNER;
    return KS_FILE_USER;
}

static uint32_t KsSavedFlag(int32_t Who)
{
    if (Who == KS_CATACOMB_MASTER) return KSF_SAVED_MASTER;
    if (Who == KS_CATACOMB_OWNER)  return KSF_SAVED_OWNER;
    return KSF_SAVED_USER;
}

/* Reads CONTEXT_STATE (0x6B) and returns the state word of Who. */
static int KsComponentState(PMESA_J804_BACKEND B, int32_t Who, uint32_t *State)
{
    uint8_t reply[256];
    size_t rx = 0U;
    int rc;

    *State = 0U;
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_CONTEXT_STATE, NULL, 0U, reply, sizeof(reply), &rx);
    if (rc != MESA_BIO_OK)
        return rc;
    return mesa_j804_sbio_find_component_state(reply, rx, Who, State);
}

static int KsSaveCatacomb(PMESA_J804_BACKEND B, int32_t Who)
{
    uint8_t sel[MESA_SBIO_SAVE_SELECTOR_LEN];
    uint8_t *file;
    size_t rx = 0U, flen = 0U;
    uint32_t err = 0xFFFFFFFFU;
    int rc;

    mesa_j804_sbio_build_save_selector(sel, Who);
    rc = MesaJ804SbioTransfer(B, MESA_SBIO_OP_SAVE_CATACOMB, sel, sizeof(sel), &err,
                              B->TransferBuf, B->TransferBufSize, &rx);
    if (rc != MESA_BIO_OK || (err & 0xFFFFU) != MESA_SBIO_STATUS_OK) {
        B->DiagEnrolStatus = (rc != MESA_BIO_OK) ? (uint32_t)rc : err;
        return MESA_BIO_EIO;
    }
    if (rx < KS_SAVED_MIN || rx > KS_SAVED_MAX ||
        (int32_t)mesa_le32_read(B->TransferBuf + KS_SAVED_USER_ID_AT) != Who) {
        mesa_secure_zero(B->TransferBuf, rx);
        B->DiagEnrolStatus = 0xBAD0000U | (uint32_t)(rx & 0xFFFFU);
        return MESA_BIO_EBADMSG;
    }

    file = (uint8_t *)ExAllocatePool2(POOL_FLAG_PAGED, rx + MESA_CATACOMB_HEADER_LEN, KS_TAG);
    if (file == NULL) {
        mesa_secure_zero(B->TransferBuf, rx);
        return MESA_BIO_EIO;
    }
    rc = mesa_j804_catacomb_wrap(B->TransferBuf, rx, file, rx + MESA_CATACOMB_HEADER_LEN, &flen);
    mesa_secure_zero(B->TransferBuf, rx);
    if (rc == MESA_BIO_OK)
        rc = KsWriteFile(B, KsCatacombFile(Who), file, flen);
    mesa_secure_zero(file, rx + MESA_CATACOMB_HEADER_LEN);
    ExFreePoolWithTag(file, KS_TAG);
    if (rc != MESA_BIO_OK) {
        B->DiagEnrolStatus = 0xF11E0000U;
        return rc;
    }

    rc = MesaJ804SbioTransfer(B, MESA_SBIO_OP_CONFIRM_SAVE, sel, sizeof(sel), &err, NULL, 0U, NULL);
    if (rc != MESA_BIO_OK || (err & 0xFFFFU) != MESA_SBIO_STATUS_OK) {
        B->DiagEnrolStatus = (rc != MESA_BIO_OK) ? (uint32_t)rc : err;
        return MESA_BIO_EIO;
    }
    B->DiagKsFlags |= KsSavedFlag(Who);
    return MESA_BIO_OK;
}

static int KsSaveLockout(PMESA_J804_BACKEND B)
{
    size_t rx = 0U;
    int rc;

    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_SAVE_LOCKOUT, NULL, 0U,
                            B->TransferBuf, B->TransferBufSize, &rx);
    if (rc != MESA_BIO_OK || rx == 0U)
        return MESA_BIO_EIO;
    rc = KsWriteFile(B, KS_FILE_LOCKOUT, B->TransferBuf, rx);
    mesa_secure_zero(B->TransferBuf, rx);
    if (rc == MESA_BIO_OK)
        B->DiagKsFlags |= KSF_SAVED_LOCKOUT;
    return rc;
}

/* LOAD_CATACOMB of Who's saved blob if the enclave reports it cold. */
static int KsRestoreCatacomb(PMESA_J804_BACKEND B, int32_t Who)
{
    uint8_t *file;
    const uint8_t *blob = NULL;
    size_t flen = 0U, blen = 0U;
    const size_t cap = KS_SAVED_MAX + MESA_CATACOMB_HEADER_LEN;
    uint32_t state = 0U;
    uint32_t err = 0xFFFFFFFFU;
    int rc;

    rc = KsComponentState(B, Who, &state);
    if (rc != MESA_BIO_OK)
        return rc;
    if ((state & MESA_SBIO_COMP_ACTIVE) != 0U)
        return MESA_BIO_OK;
    if ((state & MESA_SBIO_COMP_COLD) == 0U)
        return MESA_BIO_EIO;

    file = (uint8_t *)ExAllocatePool2(POOL_FLAG_PAGED, cap, KS_TAG);
    if (file == NULL)
        return MESA_BIO_EIO;
    rc = KsReadFile(B, KsCatacombFile(Who), file, cap, &flen);
    if (rc == MESA_BIO_OK)
        rc = mesa_j804_catacomb_unwrap(file, flen, &blob, &blen);
    if (rc == MESA_BIO_OK &&
        (blen < KS_SAVED_MIN || blen > KS_SAVED_MAX ||
         (int32_t)mesa_le32_read(blob + KS_SAVED_USER_ID_AT) != Who))
        rc = MESA_BIO_EBADMSG;
    if (rc == MESA_BIO_OK) {
        rc = MesaJ804SbioTransfer(B, MESA_SBIO_OP_LOAD_CATACOMB, blob, blen, &err, NULL, 0U, NULL);
        if (rc == MESA_BIO_OK &&
            (err & 0xFFFFU) != MESA_SBIO_STATUS_OK &&
            (err & 0xFFFFU) != MESA_SBIO_STATUS_COLD_TRANS &&
            (err & 0xFFFFU) != MESA_SBIO_STATUS_ALREADY_ACTIVE)
            rc = MESA_BIO_EIO;
        B->DiagKsStatus = err;
    }
    mesa_secure_zero(file, cap);
    ExFreePoolWithTag(file, KS_TAG);
    if (rc != MESA_BIO_OK)
        return rc;

    rc = KsComponentState(B, Who, &state);
    if (rc == MESA_BIO_OK && (state & MESA_SBIO_COMP_ACTIVE) == 0U)
        rc = MESA_BIO_EIO;
    return rc;
}

static int KsPasscodeValidatedAcm(PMESA_J804_BACKEND B, uint8_t Acm[MESA_SCRD_ACM_HANDLE_LEN]);
static int KsHandleBgOps(PMESA_J804_BACKEND B, ULONG WaitMs);

/*
 * Linux establish_scrd_match_context / refresh_match_credential: after the
 * catacombs are live, set up one PasscodeValidated credential and keep it, or
 * the enclave answers every cold-boot MATCH_RESULT with 0x1.
 */
static VOID KsMatchCredential(PMESA_J804_BACKEND B)
{
    uint8_t acm[MESA_SCRD_ACM_HANDLE_LEN];
    uint32_t step = B->DiagEnrolStep, status = B->DiagEnrolStatus;

    if (KsPasscodeValidatedAcm(B, acm) == MESA_BIO_OK)
        B->DiagKsFlags |= KSF_MATCH_CREDENTIAL;
    else
        KsStep(B, 68U, B->DiagEnrolStep);
    B->DiagEnrolStep   = step;
    B->DiagEnrolStatus = status;
    mesa_secure_zero(acm, sizeof(acm));
}

static VOID KsRestoreAll(PMESA_J804_BACKEND B)
{
    static const struct { int32_t who; uint32_t flag; } order[3] = {
        { KS_CATACOMB_MASTER, KSF_RESTORE_MASTER },
        { KS_CATACOMB_OWNER,  KSF_RESTORE_OWNER  },
        { KS_USER_ID,         KSF_RESTORE_USER   },
    };
    ULONG i;
    int rc;

    if (!KsFileExists(B, KS_FILE_USER)) {
        KsStep(B, 60U, 0U);     /* nothing enrolled from Windows yet */
        return;
    }
    if (KsUnlockSpecial(B) != MESA_BIO_OK)
        KsStep(B, 61U, 0U);
    for (i = 0; i < RTL_NUMBER_OF(order); i++) {
        rc = KsRestoreCatacomb(B, order[i].who);
        if (rc == MESA_BIO_OK) {
            B->DiagKsFlags |= order[i].flag;
        } else {
            KsStep(B, 62U + i, (uint32_t)rc);
        }
    }
    if ((B->DiagKsFlags & KSF_RESTORE_USER) != 0U) {
        B->KsRestored = TRUE;
        if (MesaJ804SbioCallOk(B, MESA_SBIO_OP_UPDATE_DEV_LIST, NULL, 0U,
                               B->TransferBuf, B->TransferBufSize, NULL) == MESA_BIO_OK)
            B->DiagKsFlags |= KSF_VIEW_SYNCED;
        KsMatchCredential(B);
        if (B->XartStore != NULL && B->XartStore->writes_enabled &&
            KsHandleBgOps(B, 0U) != MESA_BIO_OK)
            B->DiagPersistFails++;
        KsStep(B, 69U, 0U);
    }
}

/* ------------------------------------------------------------------ */
/* Public entry points                                                 */
/* ------------------------------------------------------------------ */

int MesaJ804KsInit(PMESA_J804_BACKEND B)
{
    B->KsImg  = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, MESA_J804_ARENA_SKS_IN_SIZE, KS_TAG);
    B->KsResp = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, MESA_J804_ARENA_SKS_OUT_SIZE, KS_TAG);
    return (B->KsImg != NULL && B->KsResp != NULL) ? MESA_BIO_OK : MESA_BIO_EIO;
}

VOID MesaJ804KsRelease(PMESA_J804_BACKEND B)
{
    if (B->KsImg != NULL) {
        mesa_secure_zero(B->KsImg, MESA_J804_ARENA_SKS_IN_SIZE);
        ExFreePoolWithTag(B->KsImg, KS_TAG);
        B->KsImg = NULL;
    }
    if (B->KsResp != NULL) {
        mesa_secure_zero(B->KsResp, MESA_J804_ARENA_SKS_OUT_SIZE);
        ExFreePoolWithTag(B->KsResp, KS_TAG);
        B->KsResp = NULL;
    }
    mesa_secure_zero(B->KsSecret, sizeof(B->KsSecret));
    mesa_secure_zero(B->KsUuid, sizeof(B->KsUuid));
    mesa_secure_zero(B->KsBagUuid, sizeof(B->KsBagUuid));
    B->KsHaveBag = FALSE;
}

/*
 * Boot: provision the identity keybag once, recover and designate it, bind
 * the snapshot identity, then restore the saved catacombs (Linux
 * finish_keystore_bringup + activate_touchid, in that order).
 */
VOID MesaJ804KsBringup(PMESA_J804_BACKEND B)
{
    uint8_t *wrapped;
    size_t wlen = 0U, ulen = 0U;
    uint8_t got[KS_UUID_LEN];
    int32_t handle = -1;
    int rc;

    KsStep(B, 1U, 0U);
    if (!B->EpSks || !B->SbioReady || B->KsImg == NULL) {
        KsStep(B, 2U, 0U);
        goto publish;
    }
    if (!NT_SUCCESS(KsEnsureDir(B))) {
        KsStep(B, 3U, 0U);
        goto publish;
    }
    if (B->Sepos13 && !B->KsEndpointInited && KsInitEndpoint(B) != MESA_BIO_OK)
        goto publish;
    wrapped = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, KS_WRAPPED_MAX, KS_TAG);
    if (wrapped == NULL) {
        KsStep(B, 4U, 0U);
        goto publish;
    }

    rc = KsReadBag(B, wrapped, KS_WRAPPED_MAX, &wlen);
    if (rc == MESA_BIO_ENOENT) {
        if (KsFileExists(B, KS_FILE_INTENT)) {
            /* A create was sent and never committed: fail closed. */
            B->DiagKsFlags |= KSF_INTENT_BLOCKS;
            KsStep(B, 11U, 0U);
            goto done;
        }
        if (KsProvision(B, wrapped, KS_WRAPPED_MAX) != MESA_BIO_OK)
            goto done;
        rc = KsReadBag(B, wrapped, KS_WRAPPED_MAX, &wlen);
    }
    if (rc != MESA_BIO_OK) {
        KsStep(B, 22U, (uint32_t)rc);
        goto done;
    }
    B->DiagKsFlags |= KSF_BAG_FILE;

    if (KsRecover(B, wrapped, wlen, &handle) != MESA_BIO_OK)
        goto done;

    /*
     * The first use of the bag (or its first after a boot policy change)
     * rewrites one existing kind-4 record: Linux runs designate inside the
     * provisioning continuation, or else this boot's policy window.
     */
    if (B->XartStore != NULL) {
        if (B->KsProvisioned)
            mesa_xart_guard_window_set(B->XartStore, MESA_XART_WINDOW_KEYBAG_SETUP);
        else
            (void)mesa_xart_guard_window_open(B->XartStore, MESA_XART_WINDOW_POLICY_CHANGE);
    }
    rc = KsDesignate(B, handle);
    if (rc == MESA_BIO_OK) {
        /* cold_match_continue: the designated bag must match the recovered source bag. */
        rc = KsSksCopy(B, MESA_SKS_OP_COPY_UUID, KS_SPECIAL_HANDLE, got, sizeof(got), &ulen);
        if (rc == MESA_BIO_OK && ulen == KS_UUID_LEN &&
            RtlCompareMemory(got, B->KsBagUuid, KS_UUID_LEN) == KS_UUID_LEN) {
            B->KsSnapshotBound = TRUE;
            B->DiagKsFlags |= KSF_SNAPSHOT_BOUND;
        } else {
            KsStep(B, 42U, B->DiagKsStatus);
        }
    }
    KsSksUnload(B, handle);
    if (B->KsDesignated && B->KsSnapshotBound) {
        KsStep(B, 50U, 0U);
        KsRestoreAll(B);
    }
    if (B->XartStore != NULL)
        mesa_xart_guard_window_close(B->XartStore);

done:
    mesa_secure_zero(wrapped, KS_WRAPPED_MAX);
    ExFreePoolWithTag(wrapped, KS_TAG);
publish:
    MesaJ804KsPublishDiag(B);
}

static int KsIdentityCount(PMESA_J804_BACKEND B, size_t *Count)
{
    mesa_j804_identity_v1_t ids[MESA_BIO_MAX_SLOTS];
    size_t rx = 0U;
    int rc;

    *Count = 0U;
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_LIST_IDENTITIES, NULL, 0U,
                            B->TransferBuf, B->TransferBufSize, &rx);
    if (rc != MESA_BIO_OK)
        return rc;
    rc = mesa_j804_sbio_parse_identities(B->TransferBuf, rx, KS_USER_ID,
                                         ids, MESA_BIO_MAX_SLOTS, Count);
    mesa_secure_zero(B->TransferBuf, rx);
    mesa_secure_zero(ids, sizeof(ids));
    return rc;
}

static int KsProtectedConfig(PMESA_J804_BACKEND B)
{
    uint8_t uid[4];
    uint8_t reply[64];
    size_t rx = 0U;
    int rc;

    mesa_le32_write(uid, (uint32_t)KS_USER_ID);
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_PROTECTED_CONFIG, uid, sizeof(uid),
                            reply, sizeof(reply), &rx);
    if (rc != MESA_BIO_OK)
        return rc;
    return (rx == KS_PROTECTED_CONFIG_LEN) ? MESA_BIO_OK : MESA_BIO_EBADMSG;
}

static int KsSelectContext(PMESA_J804_BACKEND B, int32_t Scope)
{
    uint8_t w[4];
    mesa_le32_write(w, (uint32_t)Scope);
    return MesaJ804SbioCallOk(B, MESA_SBIO_OP_SELECT_CONTEXT, w, sizeof(w), NULL, 0U, NULL);
}

/* Linux open_fresh_context for a persistent_enrol profile (T8142). */
static int KsOpenFreshContext(PMESA_J804_BACKEND B)
{
    uint32_t master = 0U, owner = 0U;
    int rc;

    if (B->XartStore == NULL || !B->XartStore->writes_enabled) {
        KsEnrolStep(B, 309U, 0U);   /* catacomb saves need xART writes */
        return MESA_BIO_EIO;
    }
    rc = KsSelectContext(B, KS_CONTEXT_SYSTEM);
    if (rc != MESA_BIO_OK) {
        KsEnrolStep(B, 310U, B->DiagLastSbioErr);
        return rc;
    }
    if (KsComponentState(B, KS_CATACOMB_MASTER, &master) != MESA_BIO_OK ||
        KsComponentState(B, KS_CATACOMB_OWNER, &owner) != MESA_BIO_OK) {
        KsEnrolStep(B, 311U, B->DiagLastSbioErr);
        return MESA_BIO_EIO;
    }
    if ((master & MESA_SBIO_COMP_ACTIVE) == 0U || (owner & MESA_SBIO_COMP_ACTIVE) == 0U) {
        KsEnrolStep(B, 312U, (master << 16) | (owner & 0xFFFFU));
        return MESA_BIO_EIO;
    }
    if ((master & MESA_SBIO_COMP_SAVE_PENDING) != 0U &&
        KsSaveCatacomb(B, KS_CATACOMB_MASTER) != MESA_BIO_OK) {
        KsEnrolStep(B, 313U, B->DiagEnrolStatus);
        return MESA_BIO_EIO;
    }
    /* The owner catacomb is exported even in state 0x3 (Linux persistent_enrol). */
    if (((owner & MESA_SBIO_COMP_SAVE_PENDING) != 0U || owner == 0x3U) &&
        KsSaveCatacomb(B, KS_CATACOMB_OWNER) != MESA_BIO_OK) {
        KsEnrolStep(B, 314U, B->DiagEnrolStatus);
        return MESA_BIO_EIO;
    }
    if (!KsFileExists(B, KS_FILE_OWNER)) {
        KsEnrolStep(B, 315U, owner);
        return MESA_BIO_EIO;
    }
    rc = KsSelectContext(B, (int32_t)KS_USER_ID);
    if (rc != MESA_BIO_OK) {
        KsEnrolStep(B, 316U, B->DiagLastSbioErr);
        return rc;
    }
    rc = KsProtectedConfig(B);
    if (rc != MESA_BIO_OK) {
        KsEnrolStep(B, 317U, B->DiagLastSbioErr);
        return rc;
    }
    B->KsEmptyContextPrepared = TRUE;
    return MESA_BIO_OK;
}

/* establish_passcode_validated_context: SCRD + SKS VERIFY_SECRET. */
static int KsPasscodeValidatedAcm(PMESA_J804_BACKEND B, uint8_t Acm[MESA_SCRD_ACM_HANDLE_LEN])
{
    uint8_t cmd[MESA_SCRD_MAX_CMD_LEN];
    uint8_t reply[64];
    size_t clen, rlen = 0U;
    int32_t sstatus = -1;
    KS_BODY body;
    const uint8_t *rb = NULL;
    size_t rl = 0U;
    int8_t status = -1;
    int rc;
    int ret = MESA_BIO_EIO;

    RtlZeroMemory(reply, sizeof(reply));

    clen = mesa_j804_scrd_build_init(cmd);
    if (MesaJ804ScrdCall(B, cmd, clen, NULL, 0U, NULL, &sstatus) != MESA_BIO_OK) {
        KsEnrolStep(B, 320U, (uint32_t)sstatus);
        goto out;
    }
    clen = mesa_j804_scrd_build_create_tracked(cmd, (int32_t)KS_USER_ID);
    if (MesaJ804ScrdCall(B, cmd, clen, reply, sizeof(reply), &rlen, &sstatus) != MESA_BIO_OK ||
        mesa_j804_scrd_parse_tracked_create(reply, rlen, Acm) != MESA_BIO_OK) {
        KsEnrolStep(B, 321U, (uint32_t)sstatus);
        goto out;
    }
    clen = mesa_j804_scrd_build_externalize(cmd, Acm);
    if (MesaJ804ScrdCall(B, cmd, clen, NULL, 0U, NULL, &sstatus) != MESA_BIO_OK) {
        KsEnrolStep(B, 322U, (uint32_t)sstatus);
        goto out;
    }

    KsBodyInit(&body);
    KsPutU32(&body, MESA_SKS_VERIFY_VARIANT);
    KsPutU64(&body, MESA_SKS_CLIENT_ID);
    KsPutI32(&body, KS_SPECIAL_HANDLE);
    KsPutBlob(&body, B->KsSecret, KS_SECRET_LEN);
    KsPutBlob(&body, Acm, MESA_SCRD_ACM_HANDLE_LEN);
    KsPutU64(&body, 0ULL);
    rc = KsSksSend(B, MESA_SKS_OP_VERIFY_SECRET, &body, &status, &rb, &rl);
    if (rc != MESA_BIO_OK || status != 0) {
        KsEnrolStep(B, 323U, (rc != MESA_BIO_OK) ? (uint32_t)rc : (uint32_t)(uint8_t)status);
        goto out;
    }

    clen = mesa_j804_scrd_build_verify_enrollment(cmd, Acm);
    rlen = 0U;
    rc = MesaJ804ScrdCall(B, cmd, clen, reply, sizeof(reply), &rlen, &sstatus);
    if (rc != MESA_BIO_OK || rlen < 4U || mesa_le32_read(reply) == 0U) {
        KsEnrolStep(B, 324U, (uint32_t)sstatus);
        goto out;
    }
    B->DiagKsFlags |= KSF_ACM_VALIDATED;
    ret = MESA_BIO_OK;

out:
    mesa_secure_zero(reply, sizeof(reply));
    mesa_secure_zero(cmd, sizeof(cmd));
    return ret;
}

/* Linux begin_enrolment_on_enclave. Leaves the enclave in an open enrolment. */
int MesaJ804KsBeginEnrol(PMESA_J804_BACKEND B)
{
    uint8_t acm[MESA_SCRD_ACM_HANDLE_LEN];
    uint8_t body[MESA_SBIO_BEGIN_ENROL_LEN];
    size_t blen, listed = 0U;
    int rc;

    KsEnrolStep(B, 300U, 0U);
    if (!B->KsDesignated || !B->KsHaveBag || !B->ScrdReady) {
        KsEnrolStep(B, 301U, (B->KsDesignated ? 1U : 0U) | (B->KsHaveBag ? 2U : 0U) |
                              (B->ScrdReady ? 4U : 0U));
        rc = MESA_BIO_EIO;
        goto out;
    }
    (void)MesaJ804SbioCallOk(B, MESA_SBIO_OP_CANCEL, NULL, 0U, NULL, 0U, NULL);

    rc = KsIdentityCount(B, &listed);
    if (rc != MESA_BIO_OK) {
        KsEnrolStep(B, 302U, B->DiagLastSbioErr);
        goto out;
    }
    if (listed == 0U && !B->KsEmptyContextPrepared) {
        rc = KsOpenFreshContext(B);
    } else {
        rc = KsProtectedConfig(B);
        if (rc != MESA_BIO_OK)
            KsEnrolStep(B, 317U, B->DiagLastSbioErr);
    }
    if (rc != MESA_BIO_OK)
        goto out;

    rc = KsPasscodeValidatedAcm(B, acm);
    if (rc != MESA_BIO_OK)
        goto out;

    blen = mesa_j804_sbio_build_begin_enrol(body, sizeof(body), (int32_t)KS_USER_ID, 0U, acm);
    rc = MesaJ804SbioCallOk(B, MESA_SBIO_OP_BEGIN_ENROL, body, blen, NULL, 0U, NULL);
    mesa_secure_zero(body, sizeof(body));
    mesa_secure_zero(acm, sizeof(acm));
    if (rc != MESA_BIO_OK) {
        KsEnrolStep(B, 330U, B->DiagLastSbioErr);
        goto out;
    }
    KsEnrolStep(B, 339U, 0U);

out:
    mesa_secure_zero(acm, sizeof(acm));
    MesaJ804KsPublishDiag(B);
    return rc;
}

static int KsResnapshotBag(PMESA_J804_BACKEND B)
{
    uint8_t *wrapped;
    uint8_t uuid[KS_UUID_LEN];
    size_t wlen = 0U, ulen = 0U;
    int rc;

    if (!B->KsSnapshotBound)
        return MESA_BIO_EIO;
    wrapped = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, KS_WRAPPED_MAX, KS_TAG);
    if (wrapped == NULL)
        return MESA_BIO_EIO;
    rc = KsSksCopy(B, MESA_SKS_OP_COPY_KEYBAG, KS_SPECIAL_HANDLE, wrapped, KS_WRAPPED_MAX, &wlen);
    if (rc == MESA_BIO_OK)
        rc = KsSksCopy(B, MESA_SKS_OP_COPY_UUID, KS_SPECIAL_HANDLE, uuid, sizeof(uuid), &ulen);
    if (rc == MESA_BIO_OK &&
        (ulen != KS_UUID_LEN ||
         RtlCompareMemory(uuid, B->KsBagUuid, KS_UUID_LEN) != KS_UUID_LEN))
        rc = MESA_BIO_EIO;
    if (rc == MESA_BIO_OK)
        rc = KsWriteBag(B, wrapped, wlen, B->KsUuid, B->KsSecret);
    if (rc == MESA_BIO_OK)
        B->DiagKsFlags |= KSF_RESNAPSHOT;
    mesa_secure_zero(wrapped, KS_WRAPPED_MAX);
    ExFreePoolWithTag(wrapped, KS_TAG);
    return rc;
}

/* Linux save_all_components_user_first + resnapshot_identity_keybag. */
int MesaJ804KsPersistEnrolment(PMESA_J804_BACKEND B)
{
    uint32_t state = 0U;
    int rc = MESA_BIO_EIO;

    KsEnrolStep(B, 350U, 0U);
    if (!KsFileExists(B, KS_FILE_OWNER)) {
        KsEnrolStep(B, 351U, 0U);
        goto out;
    }
    if (KsComponentState(B, (int32_t)KS_USER_ID, &state) != MESA_BIO_OK ||
        (state & MESA_SBIO_COMP_ACTIVE) == 0U ||
        (state & MESA_SBIO_COMP_SAVE_PENDING) == 0U) {
        KsEnrolStep(B, 352U, state);
        goto out;
    }
    if (KsSaveCatacomb(B, (int32_t)KS_USER_ID) != MESA_BIO_OK) {
        KsEnrolStep(B, 353U, B->DiagEnrolStatus);
        goto out;
    }
    if (KsComponentState(B, KS_CATACOMB_MASTER, &state) != MESA_BIO_OK ||
        (state & MESA_SBIO_COMP_ACTIVE) == 0U ||
        KsSaveCatacomb(B, KS_CATACOMB_MASTER) != MESA_BIO_OK) {
        KsEnrolStep(B, 354U, state);
        goto out;
    }
    if (KsSaveLockout(B) != MESA_BIO_OK) {
        KsEnrolStep(B, 355U, B->DiagLastSbioErr);
        goto out;
    }
    if (KsResnapshotBag(B) != MESA_BIO_OK) {
        KsEnrolStep(B, 356U, B->DiagKsStatus);
        goto out;
    }
    B->KsRestored = TRUE;
    KsEnrolStep(B, 359U, 0U);
    KsMatchCredential(B);
    rc = MESA_BIO_OK;
out:
    MesaJ804KsPublishDiag(B);
    return rc;
}

/* After DELETE_IDENTITY: persist the user and master components again. */
int MesaJ804KsPersistDeletion(PMESA_J804_BACKEND B)
{
    static const int32_t order[2] = { KS_USER_ID, KS_CATACOMB_MASTER };
    uint32_t state = 0U;
    ULONG i;
    int rc = MESA_BIO_OK;

    if (B->XartStore == NULL || !B->XartStore->writes_enabled || !KsFileExists(B, KS_FILE_USER))
        return MESA_BIO_OK;
    for (i = 0; i < RTL_NUMBER_OF(order); i++) {
        if (KsComponentState(B, order[i], &state) != MESA_BIO_OK) {
            rc = MESA_BIO_EIO;
            continue;
        }
        if ((state & MESA_SBIO_COMP_SAVE_PENDING) != 0U &&
            KsSaveCatacomb(B, order[i]) != MESA_BIO_OK)
            rc = MESA_BIO_EIO;
    }
    if (rc == MESA_BIO_OK && KsSaveLockout(B) != MESA_BIO_OK)
        rc = MESA_BIO_EIO;
    if (rc == MESA_BIO_OK)
        (void)KsResnapshotBag(B);
    MesaJ804KsPublishDiag(B);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Windows identity index ({SID, finger} -> enclave identity)          */
/* ------------------------------------------------------------------ */

/*
 * index.bin: magic | u32 count | count x { sid_len, sid[68], faction, pad,
 * u32 subfactor, enclave uuid[16] } | crc32. The enclave UUID, not the slot
 * number, is what survives a restart: slots are rebuilt from LIST_IDENTITIES.
 */
static const uint8_t g_KsIndexMagic[8] = { 'A','M','B','I','D','X','0','1' };
#define KS_INDEX_REC    (1U + MESA_BIO_MAX_SID_BYTES + 1U + 2U + 4U + KS_UUID_LEN)
#define KS_INDEX_MAX    (8U + 4U + MESA_BIO_MAX_RECORDS * KS_INDEX_REC + 4U)

int MesaJ804KsSaveIndex(PMESA_J804_BACKEND B, const mesa_bio_index_t *Index)
{
    uint8_t *file;
    size_t pos = 12U;
    uint32_t count = 0U;
    ULONG i;
    int rc;

    if (B == NULL || Index == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return MESA_BIO_EINVAL;
    file = (uint8_t *)ExAllocatePool2(POOL_FLAG_PAGED, KS_INDEX_MAX, KS_TAG);
    if (file == NULL)
        return MESA_BIO_EIO;
    RtlCopyMemory(file, g_KsIndexMagic, 8U);
    for (i = 0; i < MESA_BIO_MAX_RECORDS; i++) {
        const mesa_bio_record_t *r = &Index->records[i];
        if (!r->in_use || r->slot >= MESA_BIO_MAX_SLOTS || !B->SlotMap[r->slot].Valid)
            continue;
        file[pos] = r->sid_len;
        RtlCopyMemory(file + pos + 1U, r->sid, MESA_BIO_MAX_SID_BYTES);
        file[pos + 1U + MESA_BIO_MAX_SID_BYTES] = r->faction;
        mesa_le32_write(file + pos + 4U + MESA_BIO_MAX_SID_BYTES, r->subfactor);
        RtlCopyMemory(file + pos + 8U + MESA_BIO_MAX_SID_BYTES, B->SlotMap[r->slot].Uuid, KS_UUID_LEN);
        pos += KS_INDEX_REC;
        count++;
    }
    mesa_le32_write(file + 8U, count);
    mesa_le32_write(file + pos, mesa_crc32_ieee(file, pos));
    pos += 4U;
    rc = KsWriteFile(B, KS_FILE_INDEX, file, pos);
    B->DiagKsStatus = count;
    mesa_secure_zero(file, KS_INDEX_MAX);
    ExFreePoolWithTag(file, KS_TAG);
    return rc;
}

/* Rebuilds Index from index.bin, keeping only records whose enclave identity is listed now. */
int MesaJ804KsLoadIndex(PMESA_J804_BACKEND B, mesa_bio_index_t *Index)
{
    uint8_t *file;
    size_t len = 0U, pos;
    uint32_t count, i;
    uint8_t slot;
    int rc;

    if (B == NULL || Index == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return MESA_BIO_EINVAL;
    file = (uint8_t *)ExAllocatePool2(POOL_FLAG_PAGED, KS_INDEX_MAX, KS_TAG);
    if (file == NULL)
        return MESA_BIO_EIO;
    rc = KsReadFile(B, KS_FILE_INDEX, file, KS_INDEX_MAX, &len);
    if (rc == MESA_BIO_OK) {
        count = (len >= 16U) ? mesa_le32_read(file + 8U) : 0xFFFFFFFFU;
        if (len < 16U || memcmp(file, g_KsIndexMagic, 8U) != 0 ||
            count > MESA_BIO_MAX_RECORDS || len != 16U + (size_t)count * KS_INDEX_REC ||
            mesa_crc32_ieee(file, len - 4U) != mesa_le32_read(file + len - 4U)) {
            rc = MESA_BIO_EBADMSG;
        } else {
            uint32_t kept = 0U;
            for (i = 0U, pos = 12U; i < count; i++, pos += KS_INDEX_REC) {
                uint8_t sid_len = file[pos];
                const uint8_t *uuid = file + pos + 8U + MESA_BIO_MAX_SID_BYTES;
                if (sid_len == 0U || sid_len > MESA_BIO_MAX_SID_BYTES)
                    continue;
                for (slot = 0U; slot < MESA_BIO_MAX_SLOTS; slot++) {
                    if (B->SlotMap[slot].Valid &&
                        RtlCompareMemory(B->SlotMap[slot].Uuid, uuid, KS_UUID_LEN) == KS_UUID_LEN)
                        break;
                }
                if (slot >= MESA_BIO_MAX_SLOTS)
                    continue;   /* the enclave no longer holds this finger */
                if (mesa_bio_index_add(Index, file + pos + 1U, sid_len,
                                       mesa_le32_read(file + pos + 4U + MESA_BIO_MAX_SID_BYTES),
                                       file[pos + 1U + MESA_BIO_MAX_SID_BYTES], slot) == MESA_BIO_OK)
                    kept++;
            }
            B->DiagKsStatus = kept;
        }
    }
    mesa_secure_zero(file, KS_INDEX_MAX);
    ExFreePoolWithTag(file, KS_TAG);
    MesaJ804KsPublishDiag(B);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Template persistence after matches (Linux handle_bg_ops,            */
/* persist_template_update, finish_owed_persistence, save_after_match) */
/* ------------------------------------------------------------------ */

#define KS_BG_OPS_RESULT_LEN        0xC8EU
#define KS_BG_OPS_WAIT_MS           1000U
#define KS_SAVE_PENDING_WAIT_MS     10000U
#define KS_SAVE_PENDING_POLL_MS     50U

static BOOLEAN KsWritable(PMESA_J804_BACKEND B)
{
    return (B->XartStore != NULL && B->XartStore->writes_enabled && B->KsDesignated &&
            B->KsSnapshotBound) ? TRUE : FALSE;
}

/* A template update leaves user then master save-pending; macOS saves them as a pair. */
static int KsFinishOwed(PMESA_J804_BACKEND B)
{
    uint32_t user = 0U, master = 0U;

    if (!B->KsPersistenceOwed)
        return MESA_BIO_OK;
    if (KsComponentState(B, (int32_t)KS_USER_ID, &user) != MESA_BIO_OK)
        return MESA_BIO_EIO;
    if ((user & MESA_SBIO_COMP_SAVE_PENDING) != 0U &&
        KsSaveCatacomb(B, (int32_t)KS_USER_ID) != MESA_BIO_OK)
        return MESA_BIO_EIO;
    /* The master goes last, whether or not it reports a pending save of its own. */
    if (KsComponentState(B, KS_CATACOMB_MASTER, &master) != MESA_BIO_OK ||
        (master & MESA_SBIO_COMP_ACTIVE) == 0U ||
        KsSaveCatacomb(B, KS_CATACOMB_MASTER) != MESA_BIO_OK)
        return MESA_BIO_EIO;
    if (KsComponentState(B, (int32_t)KS_USER_ID, &user) != MESA_BIO_OK ||
        KsComponentState(B, KS_CATACOMB_MASTER, &master) != MESA_BIO_OK ||
        (user & MESA_SBIO_COMP_ACTIVE) == 0U || (user & MESA_SBIO_COMP_SAVE_PENDING) != 0U ||
        (master & MESA_SBIO_COMP_ACTIVE) == 0U || (master & MESA_SBIO_COMP_SAVE_PENDING) != 0U)
        return MESA_BIO_EIO;
    if (KsResnapshotBag(B) != MESA_BIO_OK)
        return MESA_BIO_EIO;
    B->KsPersistenceOwed = FALSE;
    return MESA_BIO_OK;
}

static int KsPersistTemplateUpdate(PMESA_J804_BACKEND B)
{
    uint32_t state = 0U, waited = 0U;

    B->KsPersistenceOwed = TRUE;
    B->DiagTemplateUpdates++;
    for (;;) {
        if (KsComponentState(B, (int32_t)KS_USER_ID, &state) == MESA_BIO_OK &&
            (state & MESA_SBIO_COMP_ACTIVE) != 0U && (state & MESA_SBIO_COMP_SAVE_PENDING) != 0U)
            break;
        if (waited >= KS_SAVE_PENDING_WAIT_MS)
            return MESA_BIO_ETIMEDOUT;
        MesaJ804SleepMs(KS_SAVE_PENDING_POLL_MS);
        (void)MesaJ804PumpMailbox(B, 16U);
        waited += KS_SAVE_PENDING_POLL_MS;
    }
    if (KsSaveCatacomb(B, (int32_t)KS_USER_ID) != MESA_BIO_OK)
        return MESA_BIO_EIO;
    return KsFinishOwed(B);
}

/* Collects an announced background result (waiting up to WaitMs for one) and persists an update. */
static int KsHandleBgOps(PMESA_J804_BACKEND B, ULONG WaitMs)
{
    ULONGLONG deadline = MesaJ804NowMs() + WaitMs;
    size_t rx = 0U;
    uint32_t err = 0xFFFFFFFFU;
    int rc;

    for (;;) {
        (void)MesaJ804PumpMailbox(B, 16U);
        if (B->BgOpsPending || MesaJ804NowMs() >= deadline)
            break;
        MesaJ804SleepMs(10U);
    }
    if (!B->BgOpsPending)
        return MESA_BIO_OK;
    B->BgOpsPending = FALSE;
    rc = MesaJ804SbioTransfer(B, MESA_SBIO_OP_BG_OPS_RESULT, NULL, 0U, &err,
                              B->TransferBuf, B->TransferBufSize, &rx);
    if (rc != MESA_BIO_OK || (err & 0xFFFFU) != MESA_SBIO_STATUS_OK || rx != KS_BG_OPS_RESULT_LEN) {
        B->BgOpsPending = TRUE;     /* collect it again before the next match */
        mesa_secure_zero(B->TransferBuf, rx);
        return MESA_BIO_EIO;
    }
    B->DiagBgOps++;
    {
        BOOLEAN present = mesa_le16_read(B->TransferBuf) != 0U;
        BOOLEAN updated = mesa_le16_read(B->TransferBuf + 2U) != 0U;
        mesa_secure_zero(B->TransferBuf, rx);
        if (present && updated)
            return KsPersistTemplateUpdate(B);
    }
    return MESA_BIO_OK;
}

/* Before a match: a template update still owed is persisted first (Linux run_verify). */
VOID MesaJ804KsBeforeMatch(PMESA_J804_BACKEND B)
{
    if (!KsWritable(B))
        return;
    if (KsHandleBgOps(B, 0U) != MESA_BIO_OK || KsFinishOwed(B) != MESA_BIO_OK) {
        B->DiagPersistFails++;
        MesaJ804KsPublishDiag(B);
    }
}

/*
 * After the enclave answered a match (match or no-match): SAVE_LOCKOUT, the
 * background result and any template update, then save_after_match -- user
 * then master when save-pending, both with host files -- and a fresh
 * snapshot of the designated bag. A failure is owed to the next match.
 */
VOID MesaJ804KsAfterMatch(PMESA_J804_BACKEND B)
{
    static const int32_t order[2] = { KS_USER_ID, KS_CATACOMB_MASTER };
    uint32_t state = 0U;
    ULONG i;
    int rc = MESA_BIO_OK;

    if (!KsWritable(B))
        return;
    B->DiagPostMatch++;
    (void)KsSaveLockout(B);
    if (KsHandleBgOps(B, KS_BG_OPS_WAIT_MS) != MESA_BIO_OK)
        rc = MESA_BIO_EIO;
    for (i = 0; i < RTL_NUMBER_OF(order) && rc == MESA_BIO_OK; i++) {
        if (KsComponentState(B, order[i], &state) != MESA_BIO_OK ||
            (state & MESA_SBIO_COMP_ACTIVE) == 0U) {
            rc = MESA_BIO_EIO;
            break;
        }
        if ((state & MESA_SBIO_COMP_SAVE_PENDING) != 0U &&
            KsSaveCatacomb(B, order[i]) != MESA_BIO_OK)
            rc = MESA_BIO_EIO;
        else if (!KsFileExists(B, KsCatacombFile(order[i])))
            rc = MESA_BIO_EIO;
    }
    if (rc == MESA_BIO_OK && KsResnapshotBag(B) != MESA_BIO_OK)
        rc = MESA_BIO_EIO;
    if (rc != MESA_BIO_OK) {
        B->KsPersistenceOwed = TRUE;
        B->DiagPersistFails++;
    }
    MesaJ804KsPublishDiag(B);
}
