/* SPDX-License-Identifier: MIT */
/*
 * AppleIspAne.c -- ANE peer endpoint (MLVNR) for direct-hardware AppleIsp.
 *
 * Ports Linux drivers/media/platform/apple/isp/isp-ane.c (#4445 + #4466):
 *   - Discovers AppleAne.sys over \Callback\AuroraAnePeerV1 on each Bring.
 *   - Reads the board's AFPP networks file (ispane-<target>.afpp) once into
 *     16 KiB-aligned pages kept for the driver's lifetime.
 *   - Allocates two 16 KiB rings mapped into the ISP DART, hands them and the
 *     ISP's peer doorbell to AppleAne, then issues CISP_CMD_IPC_ENDPOINT_SET2.
 *   - Serves GetSurface / PutSurface from SharedSurface[] under PeerSurfLock
 *     (spin lock only, never CommandLock) with per-surface ANE refcounting.
 *   - Tears down strictly in Linux isp_firmware_stop order:
 *     ISP UNSET2 -> ISP STOP/POWER_DOWN -> ANE Detach -> PMGR gate / free.
 *   - Handles AppleAne Revoke cleanly at PASSIVE_LEVEL.
 *   - Fails open to non-MLVNR (config 8, sharpness 0x80) if ANE or AFPP is
 *     missing, or permanently until reload if an untested stream or firmware
 *     fails while the endpoint is set.
 */

#include "AppleIsp.h"

#define NTASI_ISP_ANE_RING_SIZE       APPLE_ANE_PEER_PAGE_SIZE
#define NTASI_ISP_ANE_NET_MAX_BYTES   (64ULL * 1024ULL * 1024ULL)

static VOID AppleIspAneFreeNetworks(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    AppleIspDirectFreeChunkList(&S->AneNetChunks);
    if (S->AneNetPhys) {
        ExFreePoolWithTag(S->AneNetPhys, NTASI_ISP_POOL_TAG);
        S->AneNetPhys = NULL;
    }
    S->AneNetPageCount = 0u;
    S->AneNetSize = 0ULL;
}

static VOID AppleIspAneFreeRings(_Inout_ PNTASI_ISP_DEVICE Device)
{
    for (ULONG i = 0u; i < RTL_NUMBER_OF(Device->AneRings); ++i) {
        if (Device->AneRings[i].Mapped || Device->AneRings[i].Allocation)
            AppleIspDirectSurfaceDestroy(Device, &Device->AneRings[i]);
    }
}

/*
 * Build candidate NT paths for the board's AFPP file from the live ADT
 * target-type (e.g. "j815" -> ispane-j815.afpp), checking Aurora's staged
 * vendorfw tree first and falling back to \SystemRoot\System32\drivers\apple.
 */
static BOOLEAN AppleIspAneBuildPath(_Out_writes_(Cap) WCHAR *Out, _In_ ULONG Cap,
                                    _In_z_ const WCHAR *Prefix,
                                    _In_z_ const CHAR *Target,
                                    _In_z_ const WCHAR *Suffix)
{
    ULONG n = 0u;
    for (const WCHAR *p = Prefix; *p != L'\0'; ++p) {
        if (n + 1u >= Cap)
            return FALSE;
        Out[n++] = *p;
    }
    for (const CHAR *p = Target; *p != '\0'; ++p) {
        if (n + 1u >= Cap)
            return FALSE;
        Out[n++] = (WCHAR)(UCHAR)*p;
    }
    for (const WCHAR *p = Suffix; *p != L'\0'; ++p) {
        if (n + 1u >= Cap)
            return FALSE;
        Out[n++] = *p;
    }
    Out[n] = L'\0';
    return TRUE;
}

/*
 * Read ispane-<target>.afpp once into 16 KiB-aligned contiguous chunks and
 * build the flat 16 KiB physical page list AppleAnePeer expects.
 */
static NTSTATUS AppleIspAneReadNetworks(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    const CHAR *target = s->Adt.TargetType;
    WCHAR pathBuf[160];
    static const WCHAR *const prefixes[2] = {
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\ispane-",
        L"\\SystemRoot\\System32\\drivers\\apple\\ispane-",
    };
    HANDLE hFile = NULL;
    IO_STATUS_BLOCK iosb;
    FILE_STANDARD_INFORMATION fsi;
    NTSTATUS lastStatus = STATUS_OBJECT_NAME_NOT_FOUND;

    if (s->AneNetPhys != NULL && s->AneNetPageCount > 0u)
        return STATUS_SUCCESS;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (target[0] == '\0') {
        if (!s->AneNetworksMissing) {
            NTASI_ISP_INFO("ANE: ADT target-type absent; no MLVNR");
            s->AneNetworksMissing = TRUE;
        }
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    for (ULONG i = 0u; i < RTL_NUMBER_OF(prefixes); ++i) {
        UNICODE_STRING uPath;
        OBJECT_ATTRIBUTES oa;
        NTSTATUS st;

        if (!AppleIspAneBuildPath(pathBuf, RTL_NUMBER_OF(pathBuf),
                                  prefixes[i], target, L".afpp"))
            continue;
        RtlInitUnicodeString(&uPath, pathBuf);
        InitializeObjectAttributes(&oa, &uPath,
                                   OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                                   NULL, NULL);
        st = ZwCreateFile(&hFile,
                          GENERIC_READ | SYNCHRONIZE,
                          &oa,
                          &iosb,
                          NULL,
                          FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ,
                          FILE_OPEN,
                          FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
                          NULL,
                          0u);
        if (NT_SUCCESS(st))
            break;
        hFile = NULL;
        lastStatus = st;
    }

    if (hFile == NULL) {
        if (!s->AneNetworksMissing) {
            NTASI_ISP_INFO("ANE: no ispane-%s.afpp (0x%08lx); running without MLVNR",
                           target, lastStatus);
            AppleIspDirectLogStr(s, "ANE_NO_AFPP st=0x");
            AppleIspDirectLogHex(s, (ULONG)lastStatus);
            AppleIspDirectLogStr(s, "\n");
            s->AneNetworksMissing = TRUE;
        }
        return lastStatus;
    }

    RtlZeroMemory(&fsi, sizeof(fsi));
    lastStatus = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi),
                                        FileStandardInformation);
    if (!NT_SUCCESS(lastStatus) || fsi.EndOfFile.QuadPart <= 0LL ||
        (ULONGLONG)fsi.EndOfFile.QuadPart > NTASI_ISP_ANE_NET_MAX_BYTES) {
        ZwClose(hFile);
        NTASI_ISP_ERR("ANE: ispane-%s.afpp invalid size %I64d",
                      target, fsi.EndOfFile.QuadPart);
        return STATUS_INVALID_BUFFER_SIZE;
    }

    ULONGLONG fileSize = (ULONGLONG)fsi.EndOfFile.QuadPart;
    ULONGLONG alignedSize = AppleIspAlignUp(fileSize, APPLE_ANE_PEER_PAGE_SIZE);
    ULONG pageCount = (ULONG)(alignedSize / APPLE_ANE_PEER_PAGE_SIZE);
    const ULONGLONG maxChunk = 256ULL * 1024ULL;

    s->AneNetChunks.Alloc = (PVOID *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, pageCount * sizeof(PVOID), NTASI_ISP_POOL_TAG);
    s->AneNetChunks.AllocSize = (SIZE_T *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, pageCount * sizeof(SIZE_T), NTASI_ISP_POOL_TAG);
    s->AneNetChunks.Phys = (ULONGLONG *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, pageCount * sizeof(ULONGLONG), NTASI_ISP_POOL_TAG);
    s->AneNetChunks.MappedSize = (ULONGLONG *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, pageCount * sizeof(ULONGLONG), NTASI_ISP_POOL_TAG);
    s->AneNetPhys = (ULONGLONG *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, pageCount * sizeof(ULONGLONG), NTASI_ISP_POOL_TAG);
    if (!s->AneNetChunks.Alloc || !s->AneNetChunks.AllocSize ||
        !s->AneNetChunks.Phys || !s->AneNetChunks.MappedSize || !s->AneNetPhys) {
        ZwClose(hFile);
        AppleIspAneFreeNetworks(s);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PHYSICAL_ADDRESS low, high, bound;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    bound.QuadPart = 0;

    ULONGLONG off = 0ULL;
    ULONG outPage = 0u;
    NTSTATUS st = STATUS_SUCCESS;
    while (off < alignedSize) {
        ULONGLONG rem = alignedSize - off;
        ULONGLONG want = (rem > maxChunk) ? maxChunk : rem;
        PVOID raw = NULL;
        SIZE_T allocSz = 0;

        while (want >= APPLE_ANE_PEER_PAGE_SIZE) {
            allocSz = (SIZE_T)want + APPLE_ANE_PEER_PAGE_SIZE;
            raw = MmAllocateContiguousMemorySpecifyCache(allocSz, low, high, bound, MmCached);
            if (raw)
                break;
            want >>= 1;
            want &= ~(ULONGLONG)(APPLE_ANE_PEER_PAGE_SIZE - 1ULL);
        }
        if (!raw) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }

        PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
        ULONGLONG alignedPa = AppleIspAlignUp((ULONGLONG)rawPa.QuadPart,
                                              APPLE_ANE_PEER_PAGE_SIZE);
        SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
        PUCHAR dst = (PUCHAR)raw + delta;
        RtlZeroMemory(dst, (SIZE_T)want);

        if (off < fileSize) {
            ULONGLONG toRead = fileSize - off;
            if (toRead > want)
                toRead = want;
            st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, dst,
                            (ULONG)toRead, NULL, NULL);
            if (!NT_SUCCESS(st) || iosb.Information != (ULONG_PTR)toRead) {
                MmFreeContiguousMemorySpecifyCache(raw, allocSz, MmCached);
                st = NT_SUCCESS(st) ? STATUS_END_OF_FILE : st;
                break;
            }
        }

        ULONG cIdx = s->AneNetChunks.Count++;
        s->AneNetChunks.Alloc[cIdx] = raw;
        s->AneNetChunks.AllocSize[cIdx] = allocSz;
        s->AneNetChunks.Phys[cIdx] = alignedPa;
        s->AneNetChunks.MappedSize[cIdx] = want;

        ULONG cPages = (ULONG)(want / APPLE_ANE_PEER_PAGE_SIZE);
        for (ULONG p = 0u; p < cPages && outPage < pageCount; ++p)
            s->AneNetPhys[outPage++] = alignedPa + (ULONGLONG)p * APPLE_ANE_PEER_PAGE_SIZE;

        off += want;
    }

    ZwClose(hFile);
    if (!NT_SUCCESS(st) || outPage != pageCount) {
        AppleIspAneFreeNetworks(s);
        return NT_SUCCESS(st) ? STATUS_INTERNAL_ERROR : st;
    }

    __dsb(_ARM64_BARRIER_SY);
    s->AneNetPageCount = pageCount;
    s->AneNetSize = fileSize;
    s->AneNetworksMissing = FALSE;
    AppleIspDirectLogStr(s, "ANE_AFPP bytes=0x");
    AppleIspDirectLogHex(s, fileSize);
    AppleIspDirectLogStr(s, "\n");
    return STATUS_SUCCESS;
}

/*
 * Peer GetSurface callback (called by AppleAne at <= APC_LEVEL while holding
 * its engine lock). Must ONLY take PeerSurfLock, never AneLock or CommandLock.
 */
static NTSTATUS AppleIspAneGetSurface(_In_ PVOID Context, _In_ ULONG Id,
                                      _Outptr_ ULONGLONG **Phys,
                                      _Out_ ULONG *PageCount,
                                      _Out_ ULONGLONG *Size)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Context;
    APPLE_ISP_DIRECT_STATE *s = &device->Direct;
    KIRQL irql;
    ULONGLONG *pages = NULL;
    ULONG pageCount = 0u;
    ULONGLONG surfSize = 0ULL;
    NTSTATUS st = STATUS_NOT_FOUND;

    *Phys = NULL;
    *PageCount = 0u;
    *Size = 0ULL;

    if (device == NULL || Id == 0u)
        return STATUS_INVALID_PARAMETER;

    KeAcquireSpinLock(&s->PeerSurfLock, &irql);
    for (ULONG i = 0u; i < device->SharedSurfaceCount; ++i) {
        const NTASI_ISP_SURFACE *sf = &device->SharedSurface[i];
        if (s->SharedId[i] != Id || s->SharedReleased[i] || !sf->Mapped ||
            sf->Size == 0ULL || (sf->Size & (APPLE_ANE_PEER_PAGE_SIZE - 1ULL)) != 0ULL)
            continue;

        pageCount = (ULONG)(sf->Size / APPLE_ANE_PEER_PAGE_SIZE);
        pages = (ULONGLONG *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             pageCount * sizeof(ULONGLONG),
                                             APPLE_ANE_PEER_POOL_TAG);
        if (!pages) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }

        const APPLE_ISP_CHUNK_LIST *cl = &s->SharedChunks[i];
        ULONG out = 0u;
        if (cl->Count > 0u && cl->Phys && cl->MappedSize) {
            for (ULONG c = 0u; c < cl->Count && out < pageCount; ++c) {
                ULONG cPages = (ULONG)(cl->MappedSize[c] / APPLE_ANE_PEER_PAGE_SIZE);
                for (ULONG p = 0u; p < cPages && out < pageCount; ++p)
                    pages[out++] = cl->Phys[c] + (ULONGLONG)p * APPLE_ANE_PEER_PAGE_SIZE;
            }
        } else if (sf->Physical.QuadPart != 0LL) {
            ULONGLONG base = (ULONGLONG)sf->Physical.QuadPart;
            for (ULONG p = 0u; p < pageCount; ++p)
                pages[out++] = base + (ULONGLONG)p * APPLE_ANE_PEER_PAGE_SIZE;
        }

        if (out != pageCount) {
            ExFreePoolWithTag(pages, APPLE_ANE_PEER_POOL_TAG);
            pages = NULL;
            st = STATUS_DEVICE_PROTOCOL_ERROR;
            break;
        }

        s->SharedAneRef[i]++;
        surfSize = sf->Size;
        st = STATUS_SUCCESS;
        break;
    }
    KeReleaseSpinLock(&s->PeerSurfLock, irql);

    if (NT_SUCCESS(st)) {
        *Phys = pages;
        *PageCount = pageCount;
        *Size = surfSize;
    }
    return st;
}

static VOID AppleIspAnePutSurface(_In_ PVOID Context, _In_ ULONG Id)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Context;
    APPLE_ISP_DIRECT_STATE *s = &device->Direct;
    KIRQL irql;

    if (device == NULL || Id == 0u)
        return;

    KeAcquireSpinLock(&s->PeerSurfLock, &irql);
    for (ULONG i = 0u; i < device->SharedSurfaceCount; ++i) {
        if (s->SharedId[i] == Id) {
            if (s->SharedAneRef[i] > 0u)
                s->SharedAneRef[i]--;
            break;
        }
    }
    KeReleaseSpinLock(&s->PeerSurfLock, irql);
}

static NTSTATUS AppleIspAneSendEndpointSet2(_Inout_ PNTASI_ISP_DEVICE Device,
                                            _In_ BOOLEAN Set)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    if (!Device->CommandBlock || Device->Layout.cmd_space < NTASI_ISP_CMD_SIZE_IPC_ENDPOINT_SET2)
        return STATUS_INVALID_DEVICE_STATE;

    size_t len = ntasi_isp_cmd_ipc_endpoint_set2(
        Device->CommandBlock, (size_t)Device->Layout.cmd_space, Set ? true : false,
        Device->AneRings[0].Iova, Device->AneRings[1].Iova, NTASI_ISP_ANE_RING_SIZE,
        s->AneDoorbell, s->AneDoorbellValue);
    if (len == 0u)
        return STATUS_INVALID_PARAMETER;
    return AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
}

static VOID AppleIspAneUnsetLocked(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    if (!s->AneSet)
        return;
    s->AneSet = FALSE;
    if (Device->Telemetry.Phase >= (ULONG)NtasiIspPhaseCommandChannelLive) {
        NTSTATUS st = AppleIspAneSendEndpointSet2(Device, FALSE);
        if (!NT_SUCCESS(st))
            NTASI_ISP_ERR("ANE: ISP UNSET2 failed 0x%08lx", st);
    }
}

static VOID AppleIspAneDetachLocked(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    s->AneSet = FALSE;
    if (s->AneAttached) {
        s->AneAttached = FALSE;
        if (s->AneIf.Detach)
            s->AneIf.Detach(s->AneIf.EngineContext);
    }
    AppleIspAneFreeRings(Device);
    if (s->AneIf.Size != 0u) {
        PAPPLE_ANE_PEER_DEREFERENCE deref = s->AneIf.Dereference;
        PVOID eng = s->AneIf.EngineContext;
        RtlZeroMemory(&s->AneIf, sizeof(s->AneIf));
        if (deref)
            deref(eng);
    }
    s->AneDoorbell = 0ULL;
    s->AneDoorbellValue = 0u;
}

static VOID AppleIspAneRevoke(_In_ PVOID Context)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Context;
    APPLE_ISP_DIRECT_STATE *s;

    if (device == NULL)
        return;
    s = &device->Direct;
    (VOID)KeWaitForSingleObject(&s->AneLock, Executive, KernelMode, FALSE, NULL);
    AppleIspAneUnsetLocked(device);
    AppleIspAneDetachLocked(device);
    (VOID)KeReleaseMutex(&s->AneLock, FALSE);
}

VOID AppleIspAneInit(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    KeInitializeSpinLock(&s->PeerSurfLock);
    KeInitializeMutex(&s->AneLock, 0);
}

VOID AppleIspAneReadPolicy(_Inout_ PNTASI_ISP_DEVICE Device,
                           _In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buffer;
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING subKey, name;
    HANDLE key = NULL, params = NULL;
    ULONG len = 0u;

    Device->Direct.MlvnrDisabled = FALSE;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || PhysicalDeviceObject == NULL)
        return;

    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                                            KEY_READ, &key)))
        return;
    RtlInitUnicodeString(&subKey, L"Parameters");
    InitializeObjectAttributes(&oa, &subKey, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               key, NULL);
    if (NT_SUCCESS(ZwOpenKey(&params, KEY_QUERY_VALUE, &oa))) {
        RtlInitUnicodeString(&name, L"IspMlvnr");
        if (NT_SUCCESS(ZwQueryValueKey(params, &name, KeyValuePartialInformation,
                                       info, sizeof(buffer), &len)) &&
            info->Type == REG_DWORD && info->DataLength == sizeof(ULONG) &&
            *(UNALIGNED ULONG *)info->Data == 0u) {
            Device->Direct.MlvnrDisabled = TRUE;
        }
        ZwClose(params);
    }
    ZwClose(key);
}

VOID AppleIspAneAttach(_Inout_ PNTASI_ISP_DEVICE Device)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    UNICODE_STRING cbName;
    OBJECT_ATTRIBUTES oa;
    PCALLBACK_OBJECT cb = NULL;
    APPLE_ANE_PEER_QUERY query;
    APPLE_ANE_PEER peer;
    APPLE_ANE_PEER_ATTACH_INFO attachInfo;
    ULONGLONG txPhys, rxPhys;
    ULONGLONG doorbell = 0ULL;
    ULONG doorbellVal = 0u;
    NTSTATUS st;

    if (!b || b->PeerDoorbell == 0ULL || s->MlvnrDisabled || s->AneFailed)
        return;

    (VOID)KeWaitForSingleObject(&s->AneLock, Executive, KernelMode, FALSE, NULL);
    if (s->AneAttached || s->AneSet)
        goto done;

    RtlInitUnicodeString(&cbName, APPLE_ANE_PEER_CALLBACK_NAME);
    InitializeObjectAttributes(&oa, &cbName, OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ExCreateCallback(&cb, &oa, TRUE, TRUE);
    if (!NT_SUCCESS(st) || cb == NULL) {
        AppleIspDirectLogStr(s, "ANE_CB_FAIL\n");
        goto done;
    }

    RtlZeroMemory(&query, sizeof(query));
    query.Size = sizeof(query);
    query.Version = APPLE_ANE_PEER_VERSION;
    ExNotifyCallback(cb, APPLE_ANE_PEER_QUERY_CODE, &query);
    ObDereferenceObject(cb);

    if (query.Interface.Size < sizeof(APPLE_ANE_PEER_INTERFACE) ||
        query.Interface.Version != APPLE_ANE_PEER_VERSION ||
        !query.Interface.Attach || !query.Interface.Detach || !query.Interface.Dereference) {
        AppleIspDirectLogStr(s, "ANE_NOT_UP\n");
        goto done;
    }
    s->AneIf = query.Interface;

    st = AppleIspAneReadNetworks(Device);
    if (!NT_SUCCESS(st)) {
        AppleIspAneDetachLocked(Device);
        goto done;
    }

    for (ULONG i = 0u; i < RTL_NUMBER_OF(Device->AneRings); ++i) {
        st = AppleIspDirectSurfaceCreate(Device, NTASI_ISP_ANE_RING_SIZE, &Device->AneRings[i]);
        if (!NT_SUCCESS(st)) {
            AppleIspAneDetachLocked(Device);
            goto done;
        }
    }

    txPhys = (ULONGLONG)Device->AneRings[0].Physical.QuadPart;
    rxPhys = (ULONGLONG)Device->AneRings[1].Physical.QuadPart;
    RtlZeroMemory(&peer, sizeof(peer));
    peer.Size = sizeof(peer);
    peer.Context = Device;
    peer.GetSurface = AppleIspAneGetSurface;
    peer.PutSurface = AppleIspAnePutSurface;
    peer.Revoke = AppleIspAneRevoke;
    peer.Tx.Phys = &txPhys;
    peer.Tx.PageCount = 1u;
    peer.Rx.Phys = &rxPhys;
    peer.Rx.PageCount = 1u;
    peer.RingSize = NTASI_ISP_ANE_RING_SIZE;
    peer.Doorbell = b->PeerDoorbell;
    peer.DoorbellValue = b->PeerDoorbellValue;
    peer.Networks.Phys = s->AneNetPhys;
    peer.Networks.PageCount = s->AneNetPageCount;
    peer.NetworksSize = s->AneNetSize;

    RtlZeroMemory(&attachInfo, sizeof(attachInfo));
    st = s->AneIf.Attach(s->AneIf.EngineContext, &peer, &doorbell, &doorbellVal, &attachInfo);
    s->AneMcacheSize = attachInfo.McacheSize;
    s->AneFwStatus = attachInfo.FwStatus;
    if (!NT_SUCCESS(st)) {
        NTASI_ISP_ERR("ANE: peer attach refused 0x%08lx (fw=0x%lx), no MLVNR",
                      st, attachInfo.FwStatus);
        AppleIspDirectLogStr(s, "ANE_ATTACH_FAIL st=0x");
        AppleIspDirectLogHex(s, (ULONG)st);
        AppleIspDirectLogStr(s, "\n");
        AppleIspAneDetachLocked(Device);
        goto done;
    }

    s->AneAttached = TRUE;
    s->AneDoorbell = doorbell;
    s->AneDoorbellValue = doorbellVal;

    st = AppleIspAneSendEndpointSet2(Device, TRUE);
    if (!NT_SUCCESS(st)) {
        /* Guard #5: ISP refused SET2 after ANE attached; detach ANE immediately. */
        NTASI_ISP_ERR("ANE: ISP refused IPC_ENDPOINT_SET2 0x%08lx; detaching ANE", st);
        AppleIspDirectLogStr(s, "ANE_SET2_FAIL st=0x");
        AppleIspDirectLogHex(s, (ULONG)st);
        AppleIspDirectLogStr(s, "\n");
        AppleIspAneDetachLocked(Device);
        goto done;
    }

    s->AneSet = TRUE;
    s->AneUntested = TRUE;
    s->AneAttachCount++;
    NTASI_ISP_INFO("ANE endpoint set (mcache=0x%lx db=0x%I64x)",
                   s->AneMcacheSize, doorbell);
    AppleIspDirectLogStr(s, "ANE_SET db=0x");
    AppleIspDirectLogHex(s, doorbell);
    AppleIspDirectLogStr(s, "\n");

done:
    (VOID)KeReleaseMutex(&s->AneLock, FALSE);
}

VOID AppleIspAneUnset(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    (VOID)KeWaitForSingleObject(&s->AneLock, Executive, KernelMode, FALSE, NULL);
    AppleIspAneUnsetLocked(Device);
    (VOID)KeReleaseMutex(&s->AneLock, FALSE);
}

VOID AppleIspAneDetach(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    (VOID)KeWaitForSingleObject(&s->AneLock, Executive, KernelMode, FALSE, NULL);
    AppleIspAneDetachLocked(Device);
    (VOID)KeReleaseMutex(&s->AneLock, FALSE);
}

VOID AppleIspAneRelease(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    (VOID)KeWaitForSingleObject(&s->AneLock, Executive, KernelMode, FALSE, NULL);
    AppleIspAneDetachLocked(Device);
    AppleIspAneFreeNetworks(s);
    (VOID)KeReleaseMutex(&s->AneLock, FALSE);
}

BOOLEAN AppleIspAneMlvnrUsable(_In_ const struct _NTASI_ISP_DEVICE *Device)
{
    const APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    return (s->AneSet && !s->AneFailed && !s->MlvnrDisabled) ? TRUE : FALSE;
}

VOID AppleIspAneStreamStarted(_Inout_ PNTASI_ISP_DEVICE Device)
{
    Device->Direct.AneUntested = FALSE;
}

VOID AppleIspAneStreamFailed(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    if (!s->AneUntested || s->AneFailed)
        return;
    s->AneFailed = TRUE;
    NTASI_ISP_ERR("ANE: stream failed with endpoint set; disabling MLVNR until reload");
    AppleIspDirectLogStr(s, "ANE_STREAM_FAIL\n");
}

VOID AppleIspAneFirmwareFailed(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    if (!s->AneAttached || s->AneFailed)
        return;
    s->AneFailed = TRUE;
    NTASI_ISP_ERR("ANE: firmware failed with endpoint set; disabling MLVNR until reload");
    AppleIspDirectLogStr(s, "ANE_FW_FAIL\n");
}
