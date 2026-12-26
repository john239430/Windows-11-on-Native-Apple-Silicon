/* SPDX-License-Identifier: MIT */
/*
 * StorageAdapter.c — WINBIO_STORAGE_INTERFACE for Apple Touch ID.
 *
 * There is no database to open. The templates live in the SEP and the
 * {SID, finger} -> {faction, slot} map lives in the driver, so this adapter is
 * a projection: it presents the driver's index as WinBio storage records and
 * forwards mutations back down.
 *
 * Two consequences worth stating plainly, because they look like bugs from the
 * outside:
 *
 *   AddRecord is a no-op.  The record was created inside ENROLL_COMMIT, which
 *   had to be atomic with the enclave's own commit — a template that exists in
 *   the SEP with no index entry is an orphaned slot nobody can free, so the
 *   ordering is not negotiable and cannot be split across two adapters.
 *
 *   TemplateBlob is empty.  A record's "template" is a SEP slot number, and
 *   handing that to WinBio as if it were biometric data would be a lie about
 *   what can be backed up, migrated or roamed. Nothing here can leave the
 *   machine, and the empty blob says so.
 */

#include "AppleMesaBioAdapter.h"

#include <stdlib.h>
#include <string.h>

static HRESULT
MesaStorageRefresh(
    PWINBIO_PIPELINE      Pipeline,
    PMESA_STORAGE_CONTEXT ctx
    )
{
    HRESULT hr = MesaBioReadIndex(Pipeline->SensorHandle, &ctx->Records);

    if (FAILED(hr))
        memset(&ctx->Records, 0, sizeof(ctx->Records));
    ctx->Cursor = 0;
    return hr;
}

/* Point ctx->Current at record `index` of the snapshot. */
static HRESULT
MesaStorageSelect(
    PMESA_STORAGE_CONTEXT ctx,
    ULONG                 index
    )
{
    WINBIO_BIOMETRIC_SUBTYPE subFactor = 0;
    HRESULT                  hr;

    if (index >= ctx->Records.count)
        return WINBIO_E_DATABASE_NO_MORE_RECORDS;

    hr = MesaBioFlatToIdentity(&ctx->Records.entries[index].id,
                               &ctx->CurrentIdentity, &subFactor);
    if (FAILED(hr))
        return hr;

    memset(&ctx->Current, 0, sizeof(ctx->Current));
    ctx->Current.Identity          = &ctx->CurrentIdentity;
    ctx->Current.SubFactor         = subFactor;
    ctx->Current.IndexVector       = NULL;
    ctx->Current.IndexElementCount = 0;
    ctx->Current.TemplateBlob      = NULL;   /* see the file header */
    ctx->Current.TemplateBlobSize  = 0;
    ctx->Current.PayloadBlob       = NULL;
    ctx->Current.PayloadBlobSize   = 0;
    return S_OK;
}

/* ------------------------------------------------------------------ */

static HRESULT WINAPI
StorageAdapterAttach_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_STORAGE_CONTEXT ctx;

    if (Pipeline == NULL)
        return E_POINTER;

    ctx = (PMESA_STORAGE_CONTEXT)calloc(1, sizeof(MESA_STORAGE_CONTEXT));
    if (ctx == NULL)
        return E_OUTOFMEMORY;

    Pipeline->StorageContext = (PWINIBIO_STORAGE_CONTEXT)ctx;
    return S_OK;
}

static HRESULT WINAPI
StorageAdapterAttach(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = StorageAdapterAttach_impl(Pipeline);
    MesaTrace("StorageAdapterAttach", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterDetach_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    if (Pipeline == NULL)
        return E_POINTER;
    free(Pipeline->StorageContext);
    Pipeline->StorageContext = NULL;
    return S_OK;
}

static HRESULT WINAPI
StorageAdapterDetach(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = StorageAdapterDetach_impl(Pipeline);
    MesaTrace("StorageAdapterDetach", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterClearContext_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_STORAGE_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->StorageContext == NULL)
        return E_POINTER;

    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    ctx->Cursor = 0;
    memset(&ctx->Current, 0, sizeof(ctx->Current));
    memset(&ctx->CurrentIdentity, 0, sizeof(ctx->CurrentIdentity));
    return S_OK;
}

static HRESULT WINAPI
StorageAdapterClearContext(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = StorageAdapterClearContext_impl(Pipeline);
    MesaTrace("StorageAdapterClearContext", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterCreateDatabase_impl(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    PWINBIO_UUID          DatabaseId,
    _In_    WINBIO_BIOMETRIC_TYPE Factor,
    _In_    PWINBIO_UUID          Format,
    _In_    LPCWSTR               FilePath,
    _In_    LPCWSTR               ConnectString,
    _In_    SIZE_T                IndexElementCount,
    _In_    SIZE_T                InitialSize
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(DatabaseId);
    UNREFERENCED_PARAMETER(Factor);
    UNREFERENCED_PARAMETER(Format);
    UNREFERENCED_PARAMETER(FilePath);
    UNREFERENCED_PARAMETER(ConnectString);
    UNREFERENCED_PARAMETER(IndexElementCount);
    UNREFERENCED_PARAMETER(InitialSize);

    /* The database is the enclave. It exists whether we ask or not. */
    return S_OK;
}

static HRESULT WINAPI
StorageAdapterCreateDatabase(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    PWINBIO_UUID          DatabaseId,
    _In_    WINBIO_BIOMETRIC_TYPE Factor,
    _In_    PWINBIO_UUID          Format,
    _In_    LPCWSTR               FilePath,
    _In_    LPCWSTR               ConnectString,
    _In_    SIZE_T                IndexElementCount,
    _In_    SIZE_T                InitialSize
    )
{
    HRESULT hr = StorageAdapterCreateDatabase_impl(Pipeline, DatabaseId, Factor, Format, FilePath, ConnectString, IndexElementCount, InitialSize);
    MesaTrace("StorageAdapterCreateDatabase", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterEraseDatabase_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    PWINBIO_UUID     DatabaseId,
    _In_    LPCWSTR          FilePath,
    _In_    LPCWSTR          ConnectString
    )
{
    DWORD returned = 0;

    UNREFERENCED_PARAMETER(DatabaseId);
    UNREFERENCED_PARAMETER(FilePath);
    UNREFERENCED_PARAMETER(ConnectString);

    if (Pipeline == NULL)
        return E_POINTER;

    /* Drops every template in the enclave and every index record with it. */
    return MesaBioControl(Pipeline->SensorHandle, TRUE, MESA_BIO_CTRL_INDEX_CLEAR,
                          NULL, 0, NULL, 0, &returned);
}

static HRESULT WINAPI
StorageAdapterEraseDatabase(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    PWINBIO_UUID     DatabaseId,
    _In_    LPCWSTR          FilePath,
    _In_    LPCWSTR          ConnectString
    )
{
    HRESULT hr = StorageAdapterEraseDatabase_impl(Pipeline, DatabaseId, FilePath, ConnectString);
    MesaTrace("StorageAdapterEraseDatabase", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterOpenDatabase_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    PWINBIO_UUID     DatabaseId,
    _In_    LPCWSTR          FilePath,
    _In_    LPCWSTR          ConnectString
    )
{
    PMESA_STORAGE_CONTEXT ctx;
    HRESULT               hr;

    UNREFERENCED_PARAMETER(DatabaseId);
    UNREFERENCED_PARAMETER(FilePath);
    UNREFERENCED_PARAMETER(ConnectString);

    if (Pipeline == NULL || Pipeline->StorageContext == NULL)
        return E_POINTER;

    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    hr = MesaStorageRefresh(Pipeline, ctx);
    if (FAILED(hr))
        return hr;

    ctx->DatabaseOpen = TRUE;
    return S_OK;
}

static HRESULT WINAPI
StorageAdapterOpenDatabase(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    PWINBIO_UUID     DatabaseId,
    _In_    LPCWSTR          FilePath,
    _In_    LPCWSTR          ConnectString
    )
{
    HRESULT hr = StorageAdapterOpenDatabase_impl(Pipeline, DatabaseId, FilePath, ConnectString);
    MesaTrace("StorageAdapterOpenDatabase", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterCloseDatabase_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_STORAGE_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->StorageContext == NULL)
        return E_POINTER;

    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    ctx->DatabaseOpen = FALSE;
    ctx->Cursor       = 0;
    return S_OK;
}

static HRESULT WINAPI
StorageAdapterCloseDatabase(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = StorageAdapterCloseDatabase_impl(Pipeline);
    MesaTrace("StorageAdapterCloseDatabase", hr);
    return hr;
}

static const GUID MESA_STORAGE_VENDOR_FORMAT = {
    0x6b3a3e1c, 0x2b4d, 0x4e6f,
    { 0x9a, 0x11, 0x0c, 0x5e, 0x7d, 0x2f, 0x8a, 0x02 }
};

static HRESULT WINAPI
StorageAdapterGetDataFormat_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PWINBIO_UUID     Format,
    _Out_   PWINBIO_VERSION  Version
    )
{
    UNREFERENCED_PARAMETER(Pipeline);

    if (Format == NULL || Version == NULL)
        return E_POINTER;

    /* Must match EngineAdapterQueryPreferredFormat and WbioSrvc\Databases\Format. */
    *Format = MESA_STORAGE_VENDOR_FORMAT;
    Version->MajorVersion = 1;
    Version->MinorVersion = 0;
    return S_OK;
}

static HRESULT WINAPI
StorageAdapterGetDataFormat(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PWINBIO_UUID     Format,
    _Out_   PWINBIO_VERSION  Version
    )
{
    HRESULT hr = StorageAdapterGetDataFormat_impl(Pipeline, Format, Version);
    MesaTrace("StorageAdapterGetDataFormat", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterGetDatabaseSize_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PSIZE_T          AvailableRecordCount,
    _Out_   PSIZE_T          TotalRecordCount
    )
{
    PMESA_STORAGE_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->StorageContext == NULL ||
        AvailableRecordCount == NULL || TotalRecordCount == NULL)
        return E_POINTER;

    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    (void)MesaStorageRefresh(Pipeline, ctx);

    *TotalRecordCount     = MESA_BIO_MAX_SLOTS;
    *AvailableRecordCount = (ctx->Records.count < MESA_BIO_MAX_SLOTS)
                                ? (MESA_BIO_MAX_SLOTS - ctx->Records.count) : 0;
    return S_OK;
}

static HRESULT WINAPI
StorageAdapterGetDatabaseSize(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PSIZE_T          AvailableRecordCount,
    _Out_   PSIZE_T          TotalRecordCount
    )
{
    HRESULT hr = StorageAdapterGetDatabaseSize_impl(Pipeline, AvailableRecordCount, TotalRecordCount);
    MesaTrace("StorageAdapterGetDatabaseSize", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterGetRecordCount_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PSIZE_T          RecordCount
    )
{
    PMESA_STORAGE_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->StorageContext == NULL || RecordCount == NULL)
        return E_POINTER;

    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    *RecordCount = ctx->Records.count;
    return S_OK;
}

static HRESULT WINAPI
StorageAdapterGetRecordCount(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _Out_   PSIZE_T          RecordCount
    )
{
    HRESULT hr = StorageAdapterGetRecordCount_impl(Pipeline, RecordCount);
    MesaTrace("StorageAdapterGetRecordCount", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterAddRecord_impl(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    PWINBIO_STORAGE_RECORD RecordContents
    )
{
    PMESA_STORAGE_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->StorageContext == NULL || RecordContents == NULL)
        return E_POINTER;

    /* See the file header: the record already exists. Refresh so the caller's
     * next enumeration sees it. */
    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    return MesaStorageRefresh(Pipeline, ctx);
}

static HRESULT WINAPI
StorageAdapterAddRecord(
    _Inout_ PWINBIO_PIPELINE      Pipeline,
    _In_    PWINBIO_STORAGE_RECORD RecordContents
    )
{
    HRESULT hr = StorageAdapterAddRecord_impl(Pipeline, RecordContents);
    MesaTrace("StorageAdapterAddRecord", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterDeleteRecord_impl(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    PWINBIO_IDENTITY         Identity,
    _In_    WINBIO_BIOMETRIC_SUBTYPE SubFactor
    )
{
    PMESA_STORAGE_CONTEXT ctx;
    mesa_bio_identity_t   flat;
    DWORD                 returned = 0;
    HRESULT               hr;

    if (Pipeline == NULL || Pipeline->StorageContext == NULL || Identity == NULL)
        return E_POINTER;

    hr = MesaBioIdentityToFlat(Identity, SubFactor, &flat);
    if (FAILED(hr))
        return hr;

    /*
     * WINBIO_SUBTYPE_ANY means "every finger this account enrolled" — the
     * "Remove" button in Settings, and macOS's own remove-all-user-data. Route
     * it to the driver op that wipes them in one enclave call rather than
     * looping here: a loop that fails halfway leaves the user with some
     * fingerprints still enrolled and no record of which.
     *
     * The driver deletes the enclave template(s) first, then the index records.
     */
    hr = MesaBioControl(Pipeline->SensorHandle, FALSE,
                        (SubFactor == WINBIO_SUBTYPE_ANY)
                            ? MESA_BIO_CTRL_INDEX_REMOVE_SID
                            : MESA_BIO_CTRL_INDEX_REMOVE,
                        &flat, sizeof(flat), NULL, 0, &returned);
    /* Nothing enrolled for that finger: WinBio's code for it, which WbioSrvc expects
     * (and passes over) when it clears a finger before enrolling it again. */
    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND))
        return WINBIO_E_DATABASE_NO_SUCH_RECORD;
    if (FAILED(hr))
        return hr;

    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    return MesaStorageRefresh(Pipeline, ctx);
}

static HRESULT WINAPI
StorageAdapterDeleteRecord(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    PWINBIO_IDENTITY         Identity,
    _In_    WINBIO_BIOMETRIC_SUBTYPE SubFactor
    )
{
    HRESULT hr = StorageAdapterDeleteRecord_impl(Pipeline, Identity, SubFactor);
    MesaTrace("StorageAdapterDeleteRecord", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterQueryBySubject_impl(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    PWINBIO_IDENTITY         Identity,
    _In_    WINBIO_BIOMETRIC_SUBTYPE SubFactor
    )
{
    PMESA_STORAGE_CONTEXT ctx;
    mesa_bio_identity_t   flat;
    HRESULT               hr;
    uint32_t              i;
    BOOL                  wildcard;
    BOOL                  anyone;

    if (Pipeline == NULL || Pipeline->StorageContext == NULL || Identity == NULL)
        return E_POINTER;

    /* WINBIO_ID_TYPE_WILDCARD means "any identity": the service asks it to
     * learn whether anything is enrolled at all (sign-in options). */
    anyone = (Identity->Type == WINBIO_ID_TYPE_WILDCARD);
    if (anyone) {
        memset(&flat, 0, sizeof(flat));
        flat.subfactor = (uint32_t)SubFactor;
    } else if (Identity->Type != WINBIO_ID_TYPE_SID) {
        return WINBIO_E_DATABASE_NO_RESULTS;
    } else {
        hr = MesaBioIdentityToFlat(Identity, SubFactor, &flat);
        if (FAILED(hr))
            return hr;
    }

    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    hr = MesaStorageRefresh(Pipeline, ctx);
    if (FAILED(hr))
        return hr;

    /* WINBIO_SUBTYPE_ANY means "every finger this account enrolled". */
    wildcard = (SubFactor == WINBIO_SUBTYPE_ANY);

    for (i = 0; i < ctx->Records.count; i++) {
        const mesa_bio_identity_t *e = &ctx->Records.entries[i].id;
        if ((anyone ||
             (e->sid_len == flat.sid_len && memcmp(e->sid, flat.sid, e->sid_len) == 0)) &&
            (wildcard || e->subfactor == flat.subfactor)) {
            ctx->Cursor = i;
            return MesaStorageSelect(ctx, i);
        }
    }
    /* A query that finds nothing is NO_RESULTS; NO_SUCH_RECORD makes the
     * service abandon enrolment set-up for an account with no fingers yet. */
    return WINBIO_E_DATABASE_NO_RESULTS;
}

static HRESULT WINAPI
StorageAdapterQueryBySubject(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    PWINBIO_IDENTITY         Identity,
    _In_    WINBIO_BIOMETRIC_SUBTYPE SubFactor
    )
{
    HRESULT hr = StorageAdapterQueryBySubject_impl(Pipeline, Identity, SubFactor);
    MesaTrace("StorageAdapterQueryBySubject", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterQueryByContent_impl(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    WINBIO_BIOMETRIC_SUBTYPE SubFactor,
    _In_    PULONG                   IndexVector,
    _In_    SIZE_T                   IndexElementCount
    )
{
    UNREFERENCED_PARAMETER(Pipeline);
    UNREFERENCED_PARAMETER(SubFactor);
    UNREFERENCED_PARAMETER(IndexVector);
    UNREFERENCED_PARAMETER(IndexElementCount);

    /* The engine reports an index-vector size of 0 (see EngineAdapter.c), so a
     * content query has nothing to search on. */
    return WINBIO_E_UNSUPPORTED_PROPERTY;
}

static HRESULT WINAPI
StorageAdapterQueryByContent(
    _Inout_ PWINBIO_PIPELINE         Pipeline,
    _In_    WINBIO_BIOMETRIC_SUBTYPE SubFactor,
    _In_    PULONG                   IndexVector,
    _In_    SIZE_T                   IndexElementCount
    )
{
    HRESULT hr = StorageAdapterQueryByContent_impl(Pipeline, SubFactor, IndexVector, IndexElementCount);
    MesaTrace("StorageAdapterQueryByContent", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterFirstRecord_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_STORAGE_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->StorageContext == NULL)
        return E_POINTER;

    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    if (ctx->Records.count == 0)
        return WINBIO_E_DATABASE_NO_RESULTS;

    ctx->Cursor = 0;
    return MesaStorageSelect(ctx, ctx->Cursor);
}

static HRESULT WINAPI
StorageAdapterFirstRecord(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = StorageAdapterFirstRecord_impl(Pipeline);
    MesaTrace("StorageAdapterFirstRecord", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterNextRecord_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    PMESA_STORAGE_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->StorageContext == NULL)
        return E_POINTER;

    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    if (ctx->Cursor + 1 >= ctx->Records.count)
        return WINBIO_E_DATABASE_NO_MORE_RECORDS;

    ctx->Cursor++;
    return MesaStorageSelect(ctx, ctx->Cursor);
}

static HRESULT WINAPI
StorageAdapterNextRecord(
    _Inout_ PWINBIO_PIPELINE Pipeline
    )
{
    HRESULT hr = StorageAdapterNextRecord_impl(Pipeline);
    MesaTrace("StorageAdapterNextRecord", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterGetCurrentRecord_impl(
    _Inout_ PWINBIO_PIPELINE       Pipeline,
    _Out_   PWINBIO_STORAGE_RECORD RecordContents
    )
{
    PMESA_STORAGE_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->StorageContext == NULL || RecordContents == NULL)
        return E_POINTER;

    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    if (ctx->Current.Identity == NULL)
        return WINBIO_E_DATABASE_NO_RESULTS;

    *RecordContents = ctx->Current;
    return S_OK;
}

static HRESULT WINAPI
StorageAdapterGetCurrentRecord(
    _Inout_ PWINBIO_PIPELINE       Pipeline,
    _Out_   PWINBIO_STORAGE_RECORD RecordContents
    )
{
    HRESULT hr = StorageAdapterGetCurrentRecord_impl(Pipeline, RecordContents);
    MesaTrace("StorageAdapterGetCurrentRecord", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterNotifyPowerChange_impl(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            PowerEventType
    )
{
    PMESA_STORAGE_CONTEXT ctx;

    if (Pipeline == NULL || Pipeline->StorageContext == NULL)
        return E_POINTER;

    /* Our snapshot may be stale across a sleep the SEP also went through. */
    ctx = (PMESA_STORAGE_CONTEXT)Pipeline->StorageContext;
    if ((PowerEventType == PBT_APMRESUMEAUTOMATIC ||
         PowerEventType == PBT_APMRESUMESUSPEND) &&
        ctx->DatabaseOpen)
        (void)MesaStorageRefresh(Pipeline, ctx);
    return S_OK;
}

static HRESULT WINAPI
StorageAdapterNotifyPowerChange(
    _Inout_ PWINBIO_PIPELINE Pipeline,
    _In_    ULONG            PowerEventType
    )
{
    HRESULT hr = StorageAdapterNotifyPowerChange_impl(Pipeline, PowerEventType);
    MesaTrace("StorageAdapterNotifyPowerChange", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterControlUnit_impl(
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
StorageAdapterControlUnit(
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
    HRESULT hr = StorageAdapterControlUnit_impl(Pipeline, ControlCode, SendBuffer, SendBufferSize, ReceiveBuffer, ReceiveBufferSize, ReceiveDataSize, OperationStatus);
    MesaTrace("StorageAdapterControlUnit", hr);
    return hr;
}

static HRESULT WINAPI
StorageAdapterControlUnitPrivileged_impl(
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
StorageAdapterControlUnitPrivileged(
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
    HRESULT hr = StorageAdapterControlUnitPrivileged_impl(Pipeline, ControlCode, SendBuffer, SendBufferSize, ReceiveBuffer, ReceiveBufferSize, ReceiveDataSize, OperationStatus);
    MesaTrace("StorageAdapterControlUnitPrivileged", hr);
    return hr;
}

/* ------------------------------------------------------------------ */
/* interface table                                                     */
/* ------------------------------------------------------------------ */

/* {6B3A3E1C-2B4D-4E6F-9A11-0C5E7D2F8A04} */
static const GUID MESA_STORAGE_ADAPTER_ID = {
    0x6b3a3e1c, 0x2b4d, 0x4e6f,
    { 0x9a, 0x11, 0x0c, 0x5e, 0x7d, 0x2f, 0x8a, 0x04 }
};

static WINBIO_STORAGE_INTERFACE g_StorageInterface = {
    .Version               = WINBIO_STORAGE_INTERFACE_VERSION_2,
    .Type                  = WINBIO_ADAPTER_TYPE_STORAGE,
    .Size                  = sizeof(WINBIO_STORAGE_INTERFACE),
    .AdapterId             = { 0 },
    .Attach                = StorageAdapterAttach,
    .Detach                = StorageAdapterDetach,
    .ClearContext          = StorageAdapterClearContext,
    .CreateDatabase        = StorageAdapterCreateDatabase,
    .EraseDatabase         = StorageAdapterEraseDatabase,
    .OpenDatabase          = StorageAdapterOpenDatabase,
    .CloseDatabase         = StorageAdapterCloseDatabase,
    .GetDataFormat         = StorageAdapterGetDataFormat,
    .GetDatabaseSize       = StorageAdapterGetDatabaseSize,
    .AddRecord             = StorageAdapterAddRecord,
    .DeleteRecord          = StorageAdapterDeleteRecord,
    .QueryBySubject        = StorageAdapterQueryBySubject,
    .QueryByContent        = StorageAdapterQueryByContent,
    .GetRecordCount        = StorageAdapterGetRecordCount,
    .FirstRecord           = StorageAdapterFirstRecord,
    .NextRecord            = StorageAdapterNextRecord,
    .GetCurrentRecord      = StorageAdapterGetCurrentRecord,
    .NotifyPowerChange     = StorageAdapterNotifyPowerChange,
    .ControlUnit           = StorageAdapterControlUnit,
    .ControlUnitPrivileged = StorageAdapterControlUnitPrivileged,
};

HRESULT WINAPI
WbioQueryStorageInterface(
    _Out_ PWINBIO_STORAGE_INTERFACE *StorageInterface
    )
{
    if (StorageInterface == NULL)
        return E_POINTER;
    g_StorageInterface.AdapterId = MESA_STORAGE_ADAPTER_ID;
    *StorageInterface = &g_StorageInterface;
    return S_OK;
}
