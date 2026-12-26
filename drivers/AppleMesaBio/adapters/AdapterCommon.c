/* SPDX-License-Identifier: MIT */
/*
 * AdapterCommon.c — plumbing shared by the three adapters.
 */

#include "AppleMesaBioAdapter.h"

#include <stdlib.h>
#include <string.h>

#ifdef MESA_ADAPTER_TRACE
/*
 * Bring-up trace, compiled in only with -DMESA_ADAPTER_TRACE (never in a
 * release build): one line per adapter call (name and HRESULT, no biometric
 * data) appended to %SystemRoot%\ServiceState\AppleMesaBio\adapter-trace.log.
 * That folder carries the driver's SYSTEM-only protected DACL. The file is
 * opened without following reparse points and is not grown past 1 MiB.
 */
void
MesaTrace(const char *What, HRESULT Hr)
{
    char path[MAX_PATH];
    char line[160];
    SYSTEMTIME t;
    DWORD n = 0;
    LARGE_INTEGER size;
    UINT dirLen = GetSystemWindowsDirectoryA(path, MAX_PATH);
    if (dirLen == 0U || dirLen + 48U >= MAX_PATH)
        return;
    lstrcatA(path, "\\ServiceState\\AppleMesaBio\\adapter-trace.log");
    HANDLE h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;
    if (GetFileSizeEx(h, &size) && size.QuadPart < (1LL << 20)) {
        GetLocalTime(&t);
        int len = wsprintfA(line, "%02u:%02u:%02u.%03u %s 0x%08lx\r\n", t.wHour, t.wMinute,
                            t.wSecond, t.wMilliseconds, What, (unsigned long)Hr);
        WriteFile(h, line, (DWORD)len, &n, NULL);
    }
    CloseHandle(h);
}
#endif

HRESULT
MesaBioControl(
    HANDLE      Device,
    BOOL        Privileged,
    ULONG       ControlCode,
    const void *Input,
    size_t      InputSize,
    void       *Output,
    size_t      OutputSize,
    DWORD      *BytesReturned
    )
{
    UCHAR                stackBuffer[256];
    UCHAR               *buffer = stackBuffer;
    mesa_bio_ctrl_hdr_t *hdr;
    size_t               total;
    DWORD                returned = 0;
    BOOL                 ok;
    HRESULT              hr = S_OK;

    total = sizeof(*hdr) + InputSize;
    if (total > sizeof(stackBuffer)) {
        buffer = (UCHAR *)malloc(total);
        if (buffer == NULL)
            return E_OUTOFMEMORY;
    }

    hdr = (mesa_bio_ctrl_hdr_t *)buffer;
    hdr->control_code = ControlCode;
    hdr->payload_size = (uint32_t)InputSize;
    if (InputSize != 0 && Input != NULL)
        memcpy(buffer + sizeof(*hdr), Input, InputSize);

    ok = DeviceIoControl(Device,
                         Privileged ? IOCTL_MESA_BIO_VENDOR_PRIVILEGED
                                    : IOCTL_MESA_BIO_VENDOR,
                         buffer, (DWORD)total,
                         Output, (DWORD)OutputSize,
                         &returned, NULL);
    if (!ok)
        hr = HRESULT_FROM_WIN32(GetLastError());
#ifdef MESA_ADAPTER_TRACE
    {
        char what[48];
        wsprintfA(what, "  ioctl ctrl 0x%lx", (unsigned long)ControlCode);
        MesaTrace(what, hr);
    }
#endif

    if (BytesReturned != NULL)
        *BytesReturned = returned;
    if (buffer != stackBuffer)
        free(buffer);
    return hr;
}

HRESULT
MesaBioIdentityToFlat(
    const WINBIO_IDENTITY   *Identity,
    WINBIO_BIOMETRIC_SUBTYPE SubFactor,
    mesa_bio_identity_t     *Flat
    )
{
    if (Identity == NULL || Flat == NULL)
        return E_POINTER;
    if (Identity->Type != WINBIO_ID_TYPE_SID)
        return WINBIO_E_UNKNOWN_ID;
    if (Identity->Value.AccountSid.Size == 0 ||
        Identity->Value.AccountSid.Size > MESA_BIO_MAX_SID_BYTES)
        return WINBIO_E_INVALID_OPERATION;

    memset(Flat, 0, sizeof(*Flat));
    memcpy(Flat->sid, Identity->Value.AccountSid.Data,
           Identity->Value.AccountSid.Size);
    Flat->sid_len   = Identity->Value.AccountSid.Size;
    Flat->subfactor = (uint32_t)SubFactor;
    return S_OK;
}

HRESULT
MesaBioFlatToIdentity(
    const mesa_bio_identity_t *Flat,
    WINBIO_IDENTITY           *Identity,
    WINBIO_BIOMETRIC_SUBTYPE  *SubFactor
    )
{
    if (Flat == NULL || Identity == NULL)
        return E_POINTER;
    if (Flat->sid_len == 0 || Flat->sid_len > MESA_BIO_MAX_SID_BYTES)
        return WINBIO_E_UNKNOWN_ID;

    memset(Identity, 0, sizeof(*Identity));
    Identity->Type = WINBIO_ID_TYPE_SID;
    Identity->Value.AccountSid.Size = Flat->sid_len;
    memcpy(Identity->Value.AccountSid.Data, Flat->sid, Flat->sid_len);
    if (SubFactor != NULL)
        *SubFactor = (WINBIO_BIOMETRIC_SUBTYPE)Flat->subfactor;
    return S_OK;
}

HRESULT
MesaBioReadIndex(
    HANDLE                     Device,
    mesa_bio_index_enum_rsp_t *Records
    )
{
    mesa_bio_index_enum_req_t req;
    DWORD                     returned = 0;

    if (Records == NULL)
        return E_POINTER;

    memset(&req, 0, sizeof(req));
    req.cursor      = 0;
    req.max_entries = MESA_BIO_MAX_RECORDS;

    /*
     * One shot: the whole index fits in a single reply by construction
     * (MESA_BIO_MAX_RECORDS entries), so the cursor in the response is only a
     * consistency check. If a future index outgrows one reply this becomes a
     * loop, and the returned cursor is already the resume token for it.
     */
    return MesaBioControl(Device, FALSE, MESA_BIO_CTRL_INDEX_ENUM,
                          &req, sizeof(req), Records, sizeof(*Records),
                          &returned);
}

HRESULT
MesaBioStatusToHresult(
    int Status
    )
{
    switch (Status) {
    case MESA_BIO_OK:      return S_OK;
    case MESA_BIO_ENOSPC:  return WINBIO_E_DATABASE_FULL;
    case MESA_BIO_ENOENT:  return WINBIO_E_DATABASE_NO_SUCH_RECORD;
    case MESA_BIO_EEXIST:  return WINBIO_E_DUPLICATE_ENROLLMENT;
    case MESA_BIO_EBUSY:   return WINBIO_E_DEVICE_BUSY;
    case MESA_BIO_EBADMSG: return WINBIO_E_INVALID_DEVICE_STATE;
    case MESA_BIO_EINVAL:
    default:               return E_INVALIDARG;
    }
}
