/* SPDX-License-Identifier: MIT */
/*
 * EngineAdapter.c — WINBIO_ENGINE_INTERFACE for Apple Touch ID.
 *
 * In a basic-sensor stack this is where feature extraction and matching happen.
 * Here the matching already happened, in the SEP, before the sample ever
 * existed. So this adapter does exactly one thing of substance: it translates
 * "the enclave matched slot N" into "the enclave matched the user whose SID the
 * driver's index binds to slot N".
 *
 * That translation is the whole security-relevant surface of this file. Note
 * what it can and cannot do: a corrupted index can mis-attribute a real match
 * to the wrong account, but it cannot invent a match — the verdict byte comes
 * from the enclave and a MATCH with no slot is rejected by the blob decoder.
 * That is the same trust model every match-on-chip reader ships with.
 */

#include "AppleMesaBioAdapter.h"

#include <stdlib.h>
#include <string.h>

/* {6B3A3E1C-2B4D-4E6F-9A11-0C5E7D2F8A02} — vendor "format" for the verdict
 * blob. Not a template format in any real sense; WinBio just needs a UUID to
 * name whatever an advanced sensor produces. */
static const GUID MESA_VENDOR_FORMAT = {
    0x6b3a3e1c, 0x2b4d, 0x4e6f,
    { 0x9a, 0x11, 0x0c, 0x5e, 0x7d, 0x2f, 0x8a, 0x02 }
};

/* ------------------------------------------------------------------ */

static HRESULT WINAPI
EngineAdapterAttach_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_ENGINE_CONTEXT ctx;

    if (Pipeline == NULL)
        return E_POINTER;

    ctx = (PMESA_ENGINE_CONTEXT)calloc(1, sizeof(MESA_ENGINE_CONTEXT));
    if (ctx == NULL)
        return E_OUTOFMEMORY;

    Pipeline->EngineContext = (PWINIBIO_ENGINE_CONTEXT)ctx;
    return S_OK;
}

static HRESULT WINAPI
EngineAdapterAttach(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = EngineAdapterAttach_impl(Pipeline);
    MesaTrace("EngineAdapterAttach", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterDetach_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    if (Pipeline == NULL)
        return E_POINTER;
    free(Pipeline->EngineContext);
    Pipeline->EngineContext = NULL;
    return S_OK;
}

static HRESULT WINAPI
EngineAdapterDetach(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = EngineAdapterDetach_impl(Pipeline);
    MesaTrace("EngineAdapterDetach", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterClearContext_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_ENGINE_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->EngineContext == NULL)
        return E_POINTER;

    ctx = (PMESA_ENGINE_CONTEXT)Pipeline->EngineContext;
    ctx->ResultValid = FALSE;
    memset(&ctx->Result, 0, sizeof(ctx->Result));
    return S_OK;
}

static HRESULT WINAPI
EngineAdapterClearContext(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = EngineAdapterClearContext_impl(Pipeline);
    MesaTrace("EngineAdapterClearContext", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterQueryPreferredFormat_impl(
    _Inout_ PWINBIO_PIPELINE          Pipeline,
    _Out_   PWINBIO_REGISTERED_FORMAT StandardFormat,
    _Out_   PWINBIO_UUID              VendorFormat
    )
{
    UNREFERENCED_PARAMETER(Pipeline);

    if (StandardFormat == NULL || VendorFormat == NULL)
        return E_POINTER;

    /* No standard format: an ANSI/ISO template is precisely what an enclave
     * that never exports one cannot produce. */
    StandardFormat->Owner = WINBIO_ANSI_381_FORMAT_OWNER;
    StandardFormat->Type  = WINBIO_NO_FORMAT_TYPE_AVAILABLE;
    *VendorFormat = MESA_VENDOR_FORMAT;
    return S_OK;
}

static HRESULT WINAPI
EngineAdapterQueryPreferredFormat(
    _Inout_ PWINBIO_PIPELINE          Pipeline,
    _Out_   PWINBIO_REGISTERED_FORMAT StandardFormat,
    _Out_   PWINBIO_UUID              VendorFormat
    )
{
    HRESULT hr = EngineAdapterQueryPreferredFormat_impl(Pipeline, StandardFormat, VendorFormat);
    MesaTrace("EngineAdapterQueryPreferredFormat", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterQueryIndexVectorSize_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PSIZE_T          IndexElementCount
    )
{
    UNREFERENCED_PARAMETER(Pipeline);

    if (IndexElementCount == NULL)
        return E_POINTER;

    /* Index vectors let WinBio pre-filter a large database before matching.
     * With at most five templates, all matched inside the SEP, there is nothing
     * to pre-filter and nothing to compute one from. */
    *IndexElementCount = 0;
    return S_OK;
}

static HRESULT WINAPI
EngineAdapterQueryIndexVectorSize(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PSIZE_T          IndexElementCount
    )
{
    HRESULT hr = EngineAdapterQueryIndexVectorSize_impl(Pipeline, IndexElementCount);
    MesaTrace("EngineAdapterQueryIndexVectorSize", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterQueryHashAlgorithms_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PSIZE_T          AlgorithmCount,
    _Out_   PSIZE_T          AlgorithmBufferSize,
    _Out_   PUCHAR          *AlgorithmBuffer
    )
{
    UNREFERENCED_PARAMETER(Pipeline);

    if (AlgorithmCount != NULL)
        *AlgorithmCount = 0;
    if (AlgorithmBufferSize != NULL)
        *AlgorithmBufferSize = 0;
    if (AlgorithmBuffer != NULL)
        *AlgorithmBuffer = NULL;
    return E_NOTIMPL;
}

static HRESULT WINAPI
EngineAdapterQueryHashAlgorithms(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PSIZE_T          AlgorithmCount,
    _Out_   PSIZE_T          AlgorithmBufferSize,
    _Out_   PUCHAR          *AlgorithmBuffer
    )
{
    HRESULT hr = EngineAdapterQueryHashAlgorithms_impl(Pipeline, AlgorithmCount, AlgorithmBufferSize, AlgorithmBuffer);
    MesaTrace("EngineAdapterQueryHashAlgorithms", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterSetHashAlgorithm_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    SIZE_T           AlgorithmBufferSize,
    _In_    PUCHAR           AlgorithmBuffer
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(AlgorithmBufferSize);
    UNREFERENCED_PARAMETER(AlgorithmBuffer);
    return E_NOTIMPL;
}

static HRESULT WINAPI
EngineAdapterSetHashAlgorithm(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    SIZE_T           AlgorithmBufferSize,
    _In_    PUCHAR           AlgorithmBuffer
    )
{
    HRESULT hr = EngineAdapterSetHashAlgorithm_impl(Pipeline, AlgorithmBufferSize, AlgorithmBuffer);
    MesaTrace("EngineAdapterSetHashAlgorithm", hr);
    return hr;
}

/*
 * How many more samples enrollment needs. WinBio shows this as the progress
 * count in Settings, so it must track the enclave rather than a local guess —
 * the driver's session mirrors whatever the SEP last reported as remaining.
 */
static HRESULT WINAPI
EngineAdapterQuerySampleHint_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PSIZE_T          SampleHint
    )
{
    PMESA_ENGINE_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->EngineContext == NULL || SampleHint == NULL)
        return E_POINTER;

    ctx = (PMESA_ENGINE_CONTEXT)Pipeline->EngineContext;
    if (ctx->EnrollmentOpen && ctx->Enrollment.required > ctx->Enrollment.accepted)
        *SampleHint = ctx->Enrollment.required - ctx->Enrollment.accepted;
    else
        *SampleHint = MESA_BIO_ENROLL_CAPTURES;
    return S_OK;
}

static HRESULT WINAPI
EngineAdapterQuerySampleHint(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PSIZE_T          SampleHint
    )
{
    HRESULT hr = EngineAdapterQuerySampleHint_impl(Pipeline, SampleHint);
    MesaTrace("EngineAdapterQuerySampleHint", hr);
    return hr;
}

/*
 * The sensor adapter's verdict arrives here. "Sample" is a courtesy title.
 */
static HRESULT WINAPI
EngineAdapterAcceptSampleData_impl(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    PWINBIO_BIR           SampleBuffer,
    _In_    SIZE_T                SampleSize,
    _In_    WINBIO_BIR_PURPOSE    Purpose,
    _Out_   PWINBIO_REJECT_DETAIL RejectDetail
    )
{
    PMESA_ENGINE_CONTEXT ctx;
    int                  rc;

    UNREFERENCED_PARAMETER(Purpose);

    if (Pipeline == NULL || Pipeline->EngineContext == NULL ||
        SampleBuffer == NULL || RejectDetail == NULL)
        return E_POINTER;

    ctx = (PMESA_ENGINE_CONTEXT)Pipeline->EngineContext;
    *RejectDetail = 0;

    rc = mesa_bio_result_decode((const uint8_t *)SampleBuffer, SampleSize,
                                &ctx->Result);
    if (rc != MESA_BIO_OK) {
        ctx->ResultValid = FALSE;
        return MesaBioStatusToHresult(rc);
    }

    ctx->ResultValid = TRUE;
    if (ctx->Result.verdict == MESA_BIO_VERDICT_RETRY) {
        *RejectDetail = ctx->Result.reject_detail;
        return WINBIO_E_BAD_CAPTURE;
    }
    return S_OK;
}

static HRESULT WINAPI
EngineAdapterAcceptSampleData(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    PWINBIO_BIR           SampleBuffer,
    _In_    SIZE_T                SampleSize,
    _In_    WINBIO_BIR_PURPOSE    Purpose,
    _Out_   PWINBIO_REJECT_DETAIL RejectDetail
    )
{
    HRESULT hr = EngineAdapterAcceptSampleData_impl(Pipeline, SampleBuffer, SampleSize, Purpose, RejectDetail);
    MesaTrace("EngineAdapterAcceptSampleData", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterExportEngineData_impl(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    WINBIO_BIR_DATA_FLAGS Flags,
    _Out_   PWINBIO_BIR          *SampleBuffer,
    _Out_   PSIZE_T               SampleSize
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(SampleBuffer);
    UNREFERENCED_PARAMETER(SampleSize);
    return WINBIO_E_UNSUPPORTED_DATA_FORMAT;
}

static HRESULT WINAPI
EngineAdapterExportEngineData(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    WINBIO_BIR_DATA_FLAGS Flags,
    _Out_   PWINBIO_BIR          *SampleBuffer,
    _Out_   PSIZE_T               SampleSize
    )
{
    HRESULT hr = EngineAdapterExportEngineData_impl(Pipeline, Flags, SampleBuffer, SampleSize);
    MesaTrace("EngineAdapterExportEngineData", hr);
    return hr;
}

/* ------------------------------------------------------------------ */
/* matching                                                            */
/* ------------------------------------------------------------------ */

/* Resolve "the enclave matched (faction, slot)" to the identity that owns it. */
static HRESULT
MesaResolveMatchedIdentity(
    PWINBIO_PIPELINE           Pipeline,
    const mesa_bio_result_t   *Result,
    mesa_bio_identity_t       *Owner
    )
{
    mesa_bio_index_enum_rsp_t records;
    HRESULT                   hr;
    uint32_t                  i;

    hr = MesaBioReadIndex(Pipeline->SensorHandle, &records);
    if (FAILED(hr))
        return hr;

    for (i = 0; i < records.count; i++) {
        if (records.entries[i].faction == Result->faction &&
            records.entries[i].slot    == Result->slot) {
            *Owner = records.entries[i].id;
            return S_OK;
        }
    }

    /*
     * The enclave matched a template Windows has no record of. That happens for
     * real — a slot enrolled under macOS, or an index lost while the SEP kept
     * its templates — and it must never be treated as a match for anybody.
     */
    return WINBIO_E_UNKNOWN_ID;
}

static HRESULT WINAPI
EngineAdapterVerifyFeatureSet_impl(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    PWINBIO_IDENTITY         Identity,
    _In_    WINBIO_BIOMETRIC_SUBTYPE SubFactor,
    _Out_   PBOOLEAN                 Match,
    _Out_   PUCHAR                  *PayloadBlob,
    _Out_   PSIZE_T                  PayloadBlobSize,
    _Out_   PUCHAR                  *HashValue,
    _Out_   PSIZE_T                  HashSize,
    _Out_   PWINBIO_REJECT_DETAIL    RejectDetail
    )
{
    PMESA_ENGINE_CONTEXT ctx;
    mesa_bio_identity_t  wanted;
    mesa_bio_identity_t  owner;
    HRESULT              hr;

    if (Pipeline == NULL || Pipeline->EngineContext == NULL ||
        Identity == NULL || Match == NULL || RejectDetail == NULL)
        return E_POINTER;

    ctx = (PMESA_ENGINE_CONTEXT)Pipeline->EngineContext;
    *Match        = FALSE;
    *RejectDetail = 0;
    if (PayloadBlob != NULL)     *PayloadBlob = NULL;
    if (PayloadBlobSize != NULL) *PayloadBlobSize = 0;
    if (HashValue != NULL)       *HashValue = NULL;
    if (HashSize != NULL)        *HashSize = 0;

    if (!ctx->ResultValid)
        return WINBIO_E_INVALID_DEVICE_STATE;

    if (ctx->Result.verdict == MESA_BIO_VERDICT_LOCKOUT)
        return WINBIO_E_LOCK_VIOLATION;
    if (ctx->Result.verdict != MESA_BIO_VERDICT_MATCH)
        return S_OK;                      /* a clean no-match, not an error */

    hr = MesaBioIdentityToFlat(Identity, SubFactor, &wanted);
    if (FAILED(hr))
        return hr;

    hr = MesaResolveMatchedIdentity(Pipeline, &ctx->Result, &owner);
    if (FAILED(hr))
        return hr;

    if (owner.sid_len == wanted.sid_len &&
        memcmp(owner.sid, wanted.sid, owner.sid_len) == 0 &&
        owner.subfactor == wanted.subfactor) {
        *Match = TRUE;
    }
    return S_OK;
}

static HRESULT WINAPI
EngineAdapterVerifyFeatureSet(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    PWINBIO_IDENTITY         Identity,
    _In_    WINBIO_BIOMETRIC_SUBTYPE SubFactor,
    _Out_   PBOOLEAN                 Match,
    _Out_   PUCHAR                  *PayloadBlob,
    _Out_   PSIZE_T                  PayloadBlobSize,
    _Out_   PUCHAR                  *HashValue,
    _Out_   PSIZE_T                  HashSize,
    _Out_   PWINBIO_REJECT_DETAIL    RejectDetail
    )
{
    HRESULT hr = EngineAdapterVerifyFeatureSet_impl(Pipeline, Identity, SubFactor, Match, PayloadBlob, PayloadBlobSize, HashValue, HashSize, RejectDetail);
    MesaTrace("EngineAdapterVerifyFeatureSet", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterIdentifyFeatureSet_impl(
    _Inout_ PWINBIO_PIPELINE          Pipeline,
    _Out_   PWINBIO_IDENTITY          Identity,
    _Out_   PWINBIO_BIOMETRIC_SUBTYPE SubFactor,
    _Out_   PUCHAR                   *PayloadBlob,
    _Out_   PSIZE_T                   PayloadBlobSize,
    _Out_   PUCHAR                   *HashValue,
    _Out_   PSIZE_T                   HashSize,
    _Out_   PWINBIO_REJECT_DETAIL     RejectDetail
    )
{
    PMESA_ENGINE_CONTEXT ctx;
    mesa_bio_identity_t  owner;
    HRESULT              hr;

    if (Pipeline == NULL || Pipeline->EngineContext == NULL ||
        Identity == NULL || SubFactor == NULL || RejectDetail == NULL)
        return E_POINTER;

    ctx = (PMESA_ENGINE_CONTEXT)Pipeline->EngineContext;
    *RejectDetail = 0;
    if (PayloadBlob != NULL)     *PayloadBlob = NULL;
    if (PayloadBlobSize != NULL) *PayloadBlobSize = 0;
    if (HashValue != NULL)       *HashValue = NULL;
    if (HashSize != NULL)        *HashSize = 0;

    if (!ctx->ResultValid)
        return WINBIO_E_INVALID_DEVICE_STATE;
    if (ctx->Result.verdict == MESA_BIO_VERDICT_LOCKOUT)
        return WINBIO_E_LOCK_VIOLATION;
    if (ctx->Result.verdict != MESA_BIO_VERDICT_MATCH)
        return WINBIO_E_UNKNOWN_ID;

    hr = MesaResolveMatchedIdentity(Pipeline, &ctx->Result, &owner);
    if (FAILED(hr))
        return hr;

    return MesaBioFlatToIdentity(&owner, Identity, SubFactor);
}

static HRESULT WINAPI
EngineAdapterIdentifyFeatureSet(
    _Inout_ PWINBIO_PIPELINE          Pipeline,
    _Out_   PWINBIO_IDENTITY          Identity,
    _Out_   PWINBIO_BIOMETRIC_SUBTYPE SubFactor,
    _Out_   PUCHAR                   *PayloadBlob,
    _Out_   PSIZE_T                   PayloadBlobSize,
    _Out_   PUCHAR                   *HashValue,
    _Out_   PSIZE_T                   HashSize,
    _Out_   PWINBIO_REJECT_DETAIL     RejectDetail
    )
{
    HRESULT hr = EngineAdapterIdentifyFeatureSet_impl(Pipeline, Identity, SubFactor, PayloadBlob, PayloadBlobSize, HashValue, HashSize, RejectDetail);
    MesaTrace("EngineAdapterIdentifyFeatureSet", hr);
    return hr;
}

/* ------------------------------------------------------------------ */
/* enrollment                                                          */
/* ------------------------------------------------------------------ */

static HRESULT
MesaEnrollmentStatus(
    PWINBIO_PIPELINE      Pipeline,
    PMESA_ENGINE_CONTEXT  ctx
    )
{
    DWORD   returned = 0;
    HRESULT hr;

    hr = MesaBioControl(Pipeline->SensorHandle, FALSE, MESA_BIO_CTRL_ENROLL_STATUS,
                        NULL, 0, &ctx->Enrollment, sizeof(ctx->Enrollment),
                        &returned);
    if (FAILED(hr))
        return hr;

    switch (ctx->Enrollment.state) {
    case MESA_BIO_ENROLL_READY:     return S_OK;
    case MESA_BIO_ENROLL_NEED_MORE: return WINBIO_I_MORE_DATA;
    case MESA_BIO_ENROLL_FAILED:    return WINBIO_E_ENROLLMENT_IN_PROGRESS;
    case MESA_BIO_ENROLL_IDLE:
    default:                        return WINBIO_E_INVALID_DEVICE_STATE;
    }
}

static HRESULT WINAPI
EngineAdapterCreateEnrollment_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_ENGINE_CONTEXT  ctx;
    mesa_bio_enroll_req_t req;
    mesa_bio_enroll_rsp_t rsp;
    DWORD                 returned = 0;
    HRESULT               hr;

    if (Pipeline == NULL || Pipeline->EngineContext == NULL)
        return E_POINTER;

    ctx = (PMESA_ENGINE_CONTEXT)Pipeline->EngineContext;

    memset(&req, 0, sizeof(req));
    req.faction  = MESA_BIO_FACTION_DEFAULT;
    req.required = 0;    /* driver default until the SEP reports its own count */

    hr = MesaBioControl(Pipeline->SensorHandle, FALSE, MESA_BIO_CTRL_ENROLL_BEGIN,
                        &req, sizeof(req), &rsp, sizeof(rsp), &returned);
    if (FAILED(hr))
        return hr;

    ctx->Enrollment     = rsp;
    ctx->EnrollmentOpen = TRUE;
    return S_OK;
}

static HRESULT WINAPI
EngineAdapterCreateEnrollment(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = EngineAdapterCreateEnrollment_impl(Pipeline);
    MesaTrace("EngineAdapterCreateEnrollment", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterUpdateEnrollment_impl(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _Out_   PWINBIO_REJECT_DETAIL RejectDetail
    )
{
    PMESA_ENGINE_CONTEXT ctx;
    HRESULT              hr;

    if (Pipeline == NULL || Pipeline->EngineContext == NULL || RejectDetail == NULL)
        return E_POINTER;

    ctx = (PMESA_ENGINE_CONTEXT)Pipeline->EngineContext;
    *RejectDetail = 0;

    if (!ctx->EnrollmentOpen)
        return WINBIO_E_INVALID_DEVICE_STATE;
    if (!ctx->ResultValid)
        return WINBIO_E_INVALID_DEVICE_STATE;

    /* The driver already folded this capture into the session when it completed
     * it; all that is left is to report where that leaves us. */
    hr = MesaEnrollmentStatus(Pipeline, ctx);
    if (hr == WINBIO_I_MORE_DATA)
        *RejectDetail = ctx->Enrollment.last_reject;
    return hr;
}

static HRESULT WINAPI
EngineAdapterUpdateEnrollment(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _Out_   PWINBIO_REJECT_DETAIL RejectDetail
    )
{
    HRESULT hr = EngineAdapterUpdateEnrollment_impl(Pipeline, RejectDetail);
    MesaTrace("EngineAdapterUpdateEnrollment", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterGetEnrollmentStatus_impl(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _Out_   PWINBIO_REJECT_DETAIL RejectDetail
    )
{
    PMESA_ENGINE_CONTEXT ctx;
    HRESULT              hr;

    if (Pipeline == NULL || Pipeline->EngineContext == NULL || RejectDetail == NULL)
        return E_POINTER;

    ctx = (PMESA_ENGINE_CONTEXT)Pipeline->EngineContext;
    *RejectDetail = 0;

    if (!ctx->EnrollmentOpen)
        return WINBIO_E_INVALID_DEVICE_STATE;

    hr = MesaEnrollmentStatus(Pipeline, ctx);
    if (hr == WINBIO_I_MORE_DATA)
        *RejectDetail = ctx->Enrollment.last_reject;
    return hr;
}

static HRESULT WINAPI
EngineAdapterGetEnrollmentStatus(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _Out_   PWINBIO_REJECT_DETAIL RejectDetail
    )
{
    HRESULT hr = EngineAdapterGetEnrollmentStatus_impl(Pipeline, RejectDetail);
    MesaTrace("EngineAdapterGetEnrollmentStatus", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterGetEnrollmentHash_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PUCHAR          *HashValue,
    _Out_   PSIZE_T          HashSize
    )
{
    UNREFERENCED_PARAMETER(Pipeline);

    if (HashValue == NULL || HashSize == NULL)
        return E_POINTER;

    /* Hashing a template requires having one. We never do. */
    *HashValue = NULL;
    *HashSize  = 0;
    return WINBIO_E_UNSUPPORTED_PROPERTY;
}

static HRESULT WINAPI
EngineAdapterGetEnrollmentHash(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PUCHAR          *HashValue,
    _Out_   PSIZE_T          HashSize
    )
{
    HRESULT hr = EngineAdapterGetEnrollmentHash_impl(Pipeline, HashValue, HashSize);
    MesaTrace("EngineAdapterGetEnrollmentHash", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterCheckForDuplicate_impl(
    _Inout_ PWINBIO_PIPELINE          Pipeline,
    _Inout_ PWINBIO_IDENTITY          Identity,
    _Inout_ PWINBIO_BIOMETRIC_SUBTYPE SubFactor,
    _Out_   PBOOLEAN                  Duplicate
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(Identity);
    UNREFERENCED_PARAMETER(SubFactor);

    if (Duplicate == NULL)
        return E_POINTER;

    /*
     * TODO_RE. Two different duplicate questions exist and only one is
     * answerable today:
     *
     *   "has this account already enrolled this finger position?"  — answered,
     *   at commit, by the driver's index (returns WINBIO_E_DUPLICATE_ENROLLMENT).
     *
     *   "is this physically the same fingertip as an existing template?" — only
     *   the SEP can answer, and the SBIO op that asks it is not traced yet.
     *   macOS does answer it ("You already added this fingerprint"), so the op
     *   exists.
     *
     * Reporting FALSE here is the safe direction: it can waste a slot on a
     * re-enrolled finger, where a wrong TRUE would block a legitimate enrollment.
     */
    *Duplicate = FALSE;
    return S_OK;
}

static HRESULT WINAPI
EngineAdapterCheckForDuplicate(
    _Inout_ PWINBIO_PIPELINE          Pipeline,
    _Inout_ PWINBIO_IDENTITY          Identity,
    _Inout_ PWINBIO_BIOMETRIC_SUBTYPE SubFactor,
    _Out_   PBOOLEAN                  Duplicate
    )
{
    HRESULT hr = EngineAdapterCheckForDuplicate_impl(Pipeline, Identity, SubFactor, Duplicate);
    MesaTrace("EngineAdapterCheckForDuplicate", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterCommitEnrollment_impl(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    PWINBIO_IDENTITY         Identity,
    _In_    WINBIO_BIOMETRIC_SUBTYPE SubFactor,
    _In_    PUCHAR                   PayloadBlob,
    _In_    SIZE_T                   PayloadBlobSize
    )
{
    PMESA_ENGINE_CONTEXT         ctx;
    mesa_bio_enroll_commit_req_t req;
    DWORD                        returned = 0;
    HRESULT                      hr;

    UNREFERENCED_PARAMETER(PayloadBlob);
    UNREFERENCED_PARAMETER(PayloadBlobSize);

    if (Pipeline == NULL || Pipeline->EngineContext == NULL || Identity == NULL)
        return E_POINTER;

    ctx = (PMESA_ENGINE_CONTEXT)Pipeline->EngineContext;
    if (!ctx->EnrollmentOpen)
        return WINBIO_E_INVALID_DEVICE_STATE;

    memset(&req, 0, sizeof(req));
    hr = MesaBioIdentityToFlat(Identity, SubFactor, &req.id);
    if (FAILED(hr))
        return hr;

    hr = MesaBioControl(Pipeline->SensorHandle, FALSE, MESA_BIO_CTRL_ENROLL_COMMIT,
                        &req, sizeof(req), NULL, 0, &returned);
    if (SUCCEEDED(hr))
        ctx->EnrollmentOpen = FALSE;
    return hr;
}

static HRESULT WINAPI
EngineAdapterCommitEnrollment(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    PWINBIO_IDENTITY         Identity,
    _In_    WINBIO_BIOMETRIC_SUBTYPE SubFactor,
    _In_    PUCHAR                   PayloadBlob,
    _In_    SIZE_T                   PayloadBlobSize
    )
{
    HRESULT hr = EngineAdapterCommitEnrollment_impl(Pipeline, Identity, SubFactor, PayloadBlob, PayloadBlobSize);
    MesaTrace("EngineAdapterCommitEnrollment", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterDiscardEnrollment_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_ENGINE_CONTEXT ctx;
    DWORD                returned = 0;
    HRESULT              hr;

    if (Pipeline == NULL || Pipeline->EngineContext == NULL)
        return E_POINTER;

    ctx = (PMESA_ENGINE_CONTEXT)Pipeline->EngineContext;
    hr = MesaBioControl(Pipeline->SensorHandle, FALSE,
                        MESA_BIO_CTRL_ENROLL_DISCARD, NULL, 0, NULL, 0, &returned);
    ctx->EnrollmentOpen = FALSE;
    return hr;
}

static HRESULT WINAPI
EngineAdapterDiscardEnrollment(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = EngineAdapterDiscardEnrollment_impl(Pipeline);
    MesaTrace("EngineAdapterDiscardEnrollment", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterControlUnit_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            ControlCode,
    _In_    PUCHAR           SendBuffer,
    _In_    SIZE_T           SendBufferSize,
    _In_    PUCHAR           ReceiveBuffer,
    _In_    SIZE_T           ReceiveBufferSize,
    _Out_   PSIZE_T          ReceiveDataSize,
    _Out_   PULONG           OperationStatus
    )
{
    DWORD   returned = 0;
    HRESULT hr;

    if (Pipeline == NULL || ReceiveDataSize == NULL || OperationStatus == NULL)
        return E_POINTER;

    hr = MesaBioControl(Pipeline->SensorHandle, FALSE, ControlCode,
                        SendBuffer, SendBufferSize,
                        ReceiveBuffer, ReceiveBufferSize, &returned);
    *ReceiveDataSize = returned;
    *OperationStatus = FAILED(hr) ? (ULONG)hr : 0;
    return hr;
}

static HRESULT WINAPI
EngineAdapterControlUnit(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            ControlCode,
    _In_    PUCHAR           SendBuffer,
    _In_    SIZE_T           SendBufferSize,
    _In_    PUCHAR           ReceiveBuffer,
    _In_    SIZE_T           ReceiveBufferSize,
    _Out_   PSIZE_T          ReceiveDataSize,
    _Out_   PULONG           OperationStatus
    )
{
    HRESULT hr = EngineAdapterControlUnit_impl(Pipeline, ControlCode, SendBuffer, SendBufferSize, ReceiveBuffer, ReceiveBufferSize, ReceiveDataSize, OperationStatus);
    MesaTrace("EngineAdapterControlUnit", hr);
    return hr;
}

static HRESULT WINAPI
EngineAdapterControlUnitPrivileged_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            ControlCode,
    _In_    PUCHAR           SendBuffer,
    _In_    SIZE_T           SendBufferSize,
    _In_    PUCHAR           ReceiveBuffer,
    _In_    SIZE_T           ReceiveBufferSize,
    _Out_   PSIZE_T          ReceiveDataSize,
    _Out_   PULONG           OperationStatus
    )
{
    DWORD   returned = 0;
    HRESULT hr;

    if (Pipeline == NULL || ReceiveDataSize == NULL || OperationStatus == NULL)
        return E_POINTER;

    hr = MesaBioControl(Pipeline->SensorHandle, TRUE, ControlCode,
                        SendBuffer, SendBufferSize,
                        ReceiveBuffer, ReceiveBufferSize, &returned);
    *ReceiveDataSize = returned;
    *OperationStatus = FAILED(hr) ? (ULONG)hr : 0;
    return hr;
}

static HRESULT WINAPI
EngineAdapterControlUnitPrivileged(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            ControlCode,
    _In_    PUCHAR           SendBuffer,
    _In_    SIZE_T           SendBufferSize,
    _In_    PUCHAR           ReceiveBuffer,
    _In_    SIZE_T           ReceiveBufferSize,
    _Out_   PSIZE_T          ReceiveDataSize,
    _Out_   PULONG           OperationStatus
    )
{
    HRESULT hr = EngineAdapterControlUnitPrivileged_impl(Pipeline, ControlCode, SendBuffer, SendBufferSize, ReceiveBuffer, ReceiveBufferSize, ReceiveDataSize, OperationStatus);
    MesaTrace("EngineAdapterControlUnitPrivileged", hr);
    return hr;
}

/* ------------------------------------------------------------------ */
/* interface table                                                     */
/* ------------------------------------------------------------------ */

/* {6B3A3E1C-2B4D-4E6F-9A11-0C5E7D2F8A03} */
static const GUID MESA_ENGINE_ADAPTER_ID = {
    0x6b3a3e1c, 0x2b4d, 0x4e6f,
    { 0x9a, 0x11, 0x0c, 0x5e, 0x7d, 0x2f, 0x8a, 0x03 }
};

static WINBIO_ENGINE_INTERFACE g_EngineInterface = {
    .Version               = WINBIO_ENGINE_INTERFACE_VERSION_1,
    .Type                  = WINBIO_ADAPTER_TYPE_ENGINE,
    .Size                  = sizeof(WINBIO_ENGINE_INTERFACE),
    .AdapterId             = { 0 },
    .Attach                = EngineAdapterAttach,
    .Detach                = EngineAdapterDetach,
    .ClearContext          = EngineAdapterClearContext,
    .QueryPreferredFormat  = EngineAdapterQueryPreferredFormat,
    .QueryIndexVectorSize  = EngineAdapterQueryIndexVectorSize,
    .QueryHashAlgorithms   = EngineAdapterQueryHashAlgorithms,
    .SetHashAlgorithm      = EngineAdapterSetHashAlgorithm,
    .QuerySampleHint       = EngineAdapterQuerySampleHint,
    .AcceptSampleData      = EngineAdapterAcceptSampleData,
    .ExportEngineData      = EngineAdapterExportEngineData,
    .VerifyFeatureSet      = EngineAdapterVerifyFeatureSet,
    .IdentifyFeatureSet    = EngineAdapterIdentifyFeatureSet,
    .CreateEnrollment      = EngineAdapterCreateEnrollment,
    .UpdateEnrollment      = EngineAdapterUpdateEnrollment,
    .GetEnrollmentStatus   = EngineAdapterGetEnrollmentStatus,
    .GetEnrollmentHash     = EngineAdapterGetEnrollmentHash,
    .CheckForDuplicate     = EngineAdapterCheckForDuplicate,
    .CommitEnrollment      = EngineAdapterCommitEnrollment,
    .DiscardEnrollment     = EngineAdapterDiscardEnrollment,
    .ControlUnit           = EngineAdapterControlUnit,
    .ControlUnitPrivileged = EngineAdapterControlUnitPrivileged,
};

HRESULT WINAPI
WbioQueryEngineInterface(
    _Out_ PWINBIO_ENGINE_INTERFACE *EngineInterface
    )
{
    if (EngineInterface == NULL)
        return E_POINTER;
    g_EngineInterface.AdapterId = MESA_ENGINE_ADAPTER_ID;
    *EngineInterface = &g_EngineInterface;
    return S_OK;
}
