/* SPDX-License-Identifier: ISC */
/*
 * BCM4388 chip, firmware and msgbuf layer (see wl.h for the brcmfmac attribution and license).
 */
#include "wl.h"

NTSYSAPI ULONG NTAPI RtlRandomEx(PULONG Seed);


/* ------------------------------------------------------------------ logging */

VOID WlLog(PWL_DEV d, PCSTR fmt, ...)
{
    va_list ap;
    CHAR line[256];
    va_start(ap, fmt);
    NTSTATUS st = RtlStringCbVPrintfA(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (!NT_SUCCESS(st) && st != STATUS_BUFFER_OVERFLOW)
        return;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "bcm4388wl: %s\n", line);
    size_t n = strlen(line);
    KIRQL irql;
    KeAcquireSpinLock(&d->LogLock, &irql);
    if (d->LogLen + n + 3 >= sizeof(d->Log)) { /* full: keep the newer half, from a line start */
        static const CHAR mark[] = "(older lines dropped)\r\n";
        ULONG cut = d->LogLen / 2;
        while (cut < d->LogLen && d->Log[cut - 1] != '\n')
            cut++;
        RtlCopyMemory(d->Log, mark, sizeof(mark) - 1);
        RtlMoveMemory(d->Log + sizeof(mark) - 1, d->Log + cut, d->LogLen - cut);
        d->LogLen = (ULONG)(sizeof(mark) - 1) + d->LogLen - cut;
    }
    if (d->LogLen + n + 3 < sizeof(d->Log)) {
        RtlCopyMemory(d->Log + d->LogLen, line, n);
        d->LogLen += (ULONG)n;
        d->Log[d->LogLen++] = '\r';
        d->Log[d->LogLen++] = '\n';
        d->Log[d->LogLen] = 0;
    }
    KeReleaseSpinLock(&d->LogLock, irql);
    InterlockedIncrement(&d->LogSeq);
}

WCHAR g_WlRegPath[260];

VOID WlSetRegPath(PCUNICODE_STRING reg)
{
    ULONG n = min((ULONG)reg->Length / sizeof(WCHAR), (ULONG)ARRAYSIZE(g_WlRegPath) - 1);
    RtlCopyMemory(g_WlRegPath, reg->Buffer, n * sizeof(WCHAR));
    g_WlRegPath[n] = 0;
    /* Keep the previous run's log as WlLogPrev: this run's first flush overwrites WlLog, and the previous run may
     * have been a test without the Mac attached (no E:\wl-log.txt then). */
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, (PUNICODE_STRING)reg, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    HANDLE k;
    if (NT_SUCCESS(ZwOpenKey(&k, KEY_READ | KEY_WRITE, &oa))) {
        UNICODE_STRING cur = RTL_CONSTANT_STRING(L"WlLog"), prev = RTL_CONSTANT_STRING(L"WlLogPrev");
        ULONG need = 0;
        ZwQueryValueKey(k, &cur, KeyValuePartialInformation, NULL, 0, &need);
        if (need && need < 256 * 1024) {
            PKEY_VALUE_PARTIAL_INFORMATION v = ExAllocatePool2(POOL_FLAG_PAGED, need, WL_TAG);
            if (v) {
                if (NT_SUCCESS(ZwQueryValueKey(k, &cur, KeyValuePartialInformation, v, need, &need)) && v->Type == REG_SZ)
                    ZwSetValueKey(k, &prev, 0, REG_SZ, v->Data, v->DataLength);
                ExFreePoolWithTag(v, WL_TAG);
            }
        }
        ZwClose(k);
    }
}

VOID WlLogFlush(PWL_DEV d)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    WCHAR *w = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(d->Log) * sizeof(WCHAR), WL_TAG);
    if (!w)
        return;
    KIRQL irql;
    KeAcquireSpinLock(&d->LogLock, &irql); /* a snapshot: other CPUs log while this runs */
    ULONG n = min(d->LogLen, (ULONG)sizeof(d->Log) - 1);
    for (ULONG i = 0; i < n; i++)
        w[i] = (UCHAR)d->Log[i];
    w[n] = 0;
    KeReleaseSpinLock(&d->LogLock, irql);
    if (g_WlRegPath[0]) {
        RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, g_WlRegPath, L"WlLog", REG_SZ, w, (n + 1) * sizeof(WCHAR));
        RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, g_WlRegPath, L"WlStats", REG_BINARY, (PVOID)d->Stats,
                              sizeof(d->Stats));
    }
    ExFreePoolWithTag(w, WL_TAG);
    if (d->NoFileLog)
        return;
    /* Also E:\wl-log.txt when the Mac's transfer disk is attached (it reads it without typing into the session);
     * no E: (a boot without the Mac) is simply a failed open. */
    CHAR *a = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(d->Log), WL_TAG);
    if (!a)
        return;
    KeAcquireSpinLock(&d->LogLock, &irql);
    n = min(d->LogLen, (ULONG)sizeof(d->Log));
    RtlCopyMemory(a, d->Log, n);
    KeReleaseSpinLock(&d->LogLock, irql);
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\DosDevices\\E:\\wl-log.txt");
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    IO_STATUS_BLOCK io;
    HANDLE f;
    if (NT_SUCCESS(ZwCreateFile(&f, GENERIC_WRITE | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                                FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH,
                                NULL, 0))) {
        ZwWriteFile(f, NULL, NULL, NULL, &io, a, n, NULL, NULL); /* write-through: on the disk when it returns */
        ZwClose(f);
    }
    ExFreePoolWithTag(a, WL_TAG);
}

/* ------------------------------------------------------------------ register access */

static __forceinline ULONG R32(PUCHAR p) { return READ_REGISTER_ULONG((volatile ULONG *)p); }
static __forceinline VOID W32(PUCHAR p, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)p, v); }
static __forceinline USHORT R16(PUCHAR p) { return READ_REGISTER_USHORT((volatile USHORT *)p); }
static __forceinline VOID W16(PUCHAR p, USHORT v) { WRITE_REGISTER_USHORT((volatile USHORT *)p, v); }

static PUCHAR BpAddr(PWL_DEV d, ULONG addr)
{
    W32(d->Cfg + 0x80, addr & ~0xfffu); /* BAR0 window */
    return d->Bar0 + (addr & 0xfff);
}
static ULONG BpRd(PWL_DEV d, ULONG addr) { return R32(BpAddr(d, addr)); }
static VOID BpWr(PWL_DEV d, ULONG addr, ULONG v) { W32(BpAddr(d, addr), v); }
static USHORT BpRd16(PWL_DEV d, ULONG addr) { return R16(BpAddr(d, addr)); }

/* the PCIE2 core's registers sit at BAR0 + 0x2000 whatever the window */
static ULONG P2Rd(PWL_DEV d, ULONG off) { return R32(d->Bar0 + 0x2000 + off); }
static VOID P2Wr(PWL_DEV d, ULONG off, ULONG v) { W32(d->Bar0 + 0x2000 + off, v); }

static ULONG TcmRd32(PWL_DEV d, ULONG a) { return R32(d->Bar2 + a); }
static VOID TcmWr32(PWL_DEV d, ULONG a, ULONG v) { W32(d->Bar2 + a, v); }
static USHORT TcmRd16(PWL_DEV d, ULONG a) { return R16(d->Bar2 + a); }
static VOID TcmWr16(PWL_DEV d, ULONG a, USHORT v) { W16(d->Bar2 + a, v); }

static VOID TcmWrite(PWL_DEV d, ULONG a, const VOID *src, ULONG len)
{
    const UCHAR *s = (const UCHAR *)src;
    ULONG i = 0;
    for (; i + 4 <= len; i += 4)
        W32(d->Bar2 + a + i, *(const ULONG UNALIGNED *)(s + i));
    if (i < len) {
        ULONG v = 0;
        RtlCopyMemory(&v, s + i, len - i);
        W32(d->Bar2 + a + i, v);
    }
}

static VOID TcmZero(PWL_DEV d, ULONG a, ULONG len)
{
    for (ULONG i = 0; i + 4 <= len; i += 4)
        W32(d->Bar2 + a + i, 0);
}

static VOID Sleep(ULONG ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)ms * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

/* ------------------------------------------------------------------ DMA window */

static PUCHAR DmaAlloc(PWL_DEV d, ULONG size, ULONG align, ULONG *iova)
{
    ULONG off = (d->DmaNext + align - 1) & ~(align - 1);
    if ((SIZE_T)off + size > d->DmaLen)
        return NULL;
    d->DmaNext = off + size;
    RtlZeroMemory(d->Dma + off, size);
    *iova = d->DmaIova + off;
    return d->Dma + off;
}

/* ------------------------------------------------------------------ files */

static NTSTATUS WlReadFile(PWL_DEV d, PCWSTR name, PUCHAR *data, ULONG *len)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE dir = NULL, h = NULL;
    NTSTATUS st;
    WCHAR path[260];

    *data = NULL;
    *len = 0;
    st = IoGetDriverDirectory(WdfDriverWdmGetDriverObject(WdfGetDriver()), DriverDirectoryImage, 0, &dir);
    if (NT_SUCCESS(st)) {
        RtlInitUnicodeString(&us, name);
        InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, dir, NULL);
        st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                          FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
        ZwClose(dir);
    }
    if (!NT_SUCCESS(st)) {
        RtlStringCbPrintfW(path, sizeof(path), L"\\SystemRoot\\System32\\drivers\\bcm4388\\%ws", name);
        RtlInitUnicodeString(&us, path);
        InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                          FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    }
    if (!NT_SUCCESS(st)) {
        WlLog(d, "cannot open %ws: %#x", name, st);
        return st;
    }
    FILE_STANDARD_INFORMATION fsi;
    st = ZwQueryInformationFile(h, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (NT_SUCCESS(st) && (fsi.EndOfFile.QuadPart <= 0 || fsi.EndOfFile.QuadPart > (4 << 20)))
        st = STATUS_INVALID_IMAGE_FORMAT;
    if (NT_SUCCESS(st)) {
        *len = (ULONG)fsi.EndOfFile.QuadPart;
        *data = ExAllocatePool2(POOL_FLAG_PAGED, *len + 1, WL_TAG);
        st = *data ? ZwReadFile(h, NULL, NULL, NULL, &iosb, *data, *len, NULL, NULL) : STATUS_INSUFFICIENT_RESOURCES;
        if (NT_SUCCESS(st) && iosb.Information != *len)
            st = STATUS_END_OF_FILE;
    }
    ZwClose(h);
    if (!NT_SUCCESS(st)) {
        if (*data)
            ExFreePoolWithTag(*data, WL_TAG);
        *data = NULL;
        WlLog(d, "cannot read %ws: %#x", name, st);
    }
    return st;
}

/* ------------------------------------------------------------------ cores */

static ULONG FindCore(PWL_DEV d, USHORT id, ULONG n, ULONG *wrap, UCHAR *rev)
{
    for (ULONG i = 0; i < d->NCores; i++) {
        if (d->Cores[i].Id == id && n-- == 0) {
            if (wrap)
                *wrap = d->Cores[i].Wrap;
            if (rev)
                *rev = d->Cores[i].Rev;
            return d->Cores[i].Base;
        }
    }
    return 0;
}

/* The ARM core's wrapper: CR4 on most chips, CA7 on the BCM4388 (brcmf_chip_set_passive/active). */
static ULONG CpuWrap(PWL_DEV d)
{
    ULONG wrap = 0;
    if (!FindCore(d, CORE_ARM_CR4, 0, &wrap, NULL))
        FindCore(d, CORE_ARM_CA7, 0, &wrap, NULL);
    return wrap;
}

static ULONG EromDesc(PWL_DEV d, ULONG *addr, UCHAR *type)
{
    ULONG v = BpRd(d, *addr);
    *addr += 4;
    if (type) {
        *type = (UCHAR)(v & 0xf);
        if ((*type & ~8) == 5)
            *type = 5;
    }
    return v;
}

static NTSTATUS EromScan(PWL_DEV d)
{
    ULONG id = BpRd(d, 0x18000000);
    d->Chip = id & 0xffff;
    d->ChipRev = (id >> 16) & 0xf;
    if (id == 0xffffffff || (id >> 28) != 1) {
        WlLog(d, "chipid %#x: not an AXI backplane", id);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    ULONG addr = BpRd(d, 0x18000000 + 0xfc);
    UCHAR t;
    for (int guard = 0; guard < 4096; guard++) {
        ULONG v = EromDesc(d, &addr, &t);
        if (t == 0xf)
            break;
        if (!(v & 1) || t != 1)
            continue;
        USHORT cid = (USHORT)((v >> 8) & 0xfff);
        ULONG v2 = EromDesc(d, &addr, &t);
        if ((v2 & 0xf) != 1)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        ULONG nmw = (v2 >> 14) & 0x1f, nsw = (v2 >> 19) & 0x1f;
        UCHAR rev = (UCHAR)(v2 >> 24);
        if (nmw + nsw == 0 && cid != CORE_PMU && cid != CORE_GCI)
            continue;
        /* register and wrapper addresses */
        v = EromDesc(d, &addr, &t);
        UCHAR wraptype;
        if (t == 3) {
            wraptype = 3;
        } else if (t == 5) {
            addr -= 4;
            wraptype = 2;
        } else {
            addr -= 4;
            continue;
        }
        ULONG base = 0, wrap = 0;
        BOOLEAN bad = FALSE;
        while (!bad && (!base || !wrap)) {
            for (;;) {
                v = EromDesc(d, &addr, &t);
                if (t == 0xf) {
                    addr -= 4;
                    bad = TRUE;
                    break;
                }
                if (t == 5 || t == 1)
                    break;
            }
            if (bad)
                break;
            if (t == 1) {
                addr -= 4;
                break;
            }
            if (v & 8)
                EromDesc(d, &addr, NULL);
            ULONG szt = (v >> 4) & 3;
            if (szt == 3) {
                ULONG szd = EromDesc(d, &addr, NULL);
                if (szd & 8)
                    EromDesc(d, &addr, NULL);
            }
            if (szt != 0 && szt != 1)
                continue;
            ULONG st = (v >> 6) & 3;
            if (!base && st == 0)
                base = v & 0xfffff000;
            if (!wrap && st == wraptype)
                wrap = v & 0xfffff000;
        }
        if (d->NCores < ARRAYSIZE(d->Cores)) {
            d->Cores[d->NCores].Id = cid;
            d->Cores[d->NCores].Rev = rev;
            d->Cores[d->NCores].Base = base;
            d->Cores[d->NCores].Wrap = wrap;
            d->NCores++;
        }
    }
    WlLog(d, "chip %#x rev %u, %u cores", d->Chip, d->ChipRev, d->NCores);
    for (ULONG i = 0; i < d->NCores; i++)
        WlLog(d, "  core %#x rev %u at %#x wrap %#x", d->Cores[i].Id, d->Cores[i].Rev, d->Cores[i].Base,
              d->Cores[i].Wrap);
    BOOLEAN cpu = FindCore(d, CORE_ARM_CR4, 0, NULL, NULL) ||
                  (FindCore(d, CORE_ARM_CA7, 0, NULL, NULL) && FindCore(d, CORE_SYS_MEM, 0, NULL, NULL));
    return cpu && CpuWrap(d) && FindCore(d, CORE_PCIE2, 0, NULL, NULL)
               ? STATUS_SUCCESS
               : STATUS_DEVICE_CONFIGURATION_ERROR;
}

static VOID CoreDisable(PWL_DEV d, ULONG wrap, ULONG prereset, ULONG reset)
{
    if (!(BpRd(d, wrap + WRAP_RESET_CTL) & 1)) {
        BpWr(d, wrap + WRAP_IOCTL, prereset | IOCTL_FGC | IOCTL_CLK);
        BpRd(d, wrap + WRAP_IOCTL);
        BpWr(d, wrap + WRAP_RESET_CTL, 1);
        KeStallExecutionProcessor(20);
        for (int i = 0; i < 300 && BpRd(d, wrap + WRAP_RESET_CTL) != 1; i++)
            KeStallExecutionProcessor(1);
    }
    BpWr(d, wrap + WRAP_IOCTL, reset | IOCTL_FGC | IOCTL_CLK);
    BpRd(d, wrap + WRAP_IOCTL);
}

static VOID CoreReset(PWL_DEV d, ULONG wrap, ULONG prereset, ULONG reset, ULONG postreset)
{
    CoreDisable(d, wrap, prereset, reset);
    for (int i = 0; i < 50 && (BpRd(d, wrap + WRAP_RESET_CTL) & 1); i++) {
        BpWr(d, wrap + WRAP_RESET_CTL, 0);
        KeStallExecutionProcessor(50);
    }
    BpWr(d, wrap + WRAP_IOCTL, postreset | IOCTL_CLK);
    BpRd(d, wrap + WRAP_IOCTL);
}

static BOOLEAN CoreIsUp(PWL_DEV d, ULONG wrap)
{
    return (BpRd(d, wrap + WRAP_IOCTL) & (IOCTL_FGC | IOCTL_CLK)) == IOCTL_CLK &&
           !(BpRd(d, wrap + WRAP_RESET_CTL) & 1);
}

static VOID SetPassive(PWL_DEV d)
{
    ULONG wrap = CpuWrap(d);   /* brcmf_chip_disable_arm: the same for CR4 and CA7 */
    ULONG val = BpRd(d, wrap + WRAP_IOCTL) & CR4_CPUHALT;
    CoreReset(d, wrap, val, CR4_CPUHALT, CR4_CPUHALT);
    for (ULONG n = 0;; n++) {
        ULONG w;
        if (!FindCore(d, CORE_80211, n, &w, NULL))
            break;
        CoreDisable(d, w, D11_PHYRESET | D11_PHYCLOCKEN, D11_PHYCLOCKEN);
    }
}

static NTSTATUS RamInfo(PWL_DEV d)
{
    ULONG size = 0, cr4 = FindCore(d, CORE_ARM_CR4, 0, NULL, NULL);
    if (cr4) {
        ULONG cap = BpRd(d, cr4 + 0x04);
        ULONG nb = (cap & 0xf) + ((cap >> 4) & 0xf);
        for (ULONG i = 0; i < nb; i++) {
            BpWr(d, cr4 + 0x40, i);
            ULONG info = BpRd(d, cr4 + 0x44);
            ULONG blk = (info & 0x200) ? 1024 : 8192;
            size += ((info & 0x7f) + 1) * blk;
        }
    } else {
        /* CA7: the RAM banks are the SYSMEM core's (brcmf_chip_sysmem_ramsize; rev >= 12 coreinfo layout). */
        ULONG smWrap;
        UCHAR smRev;
        ULONG sm = FindCore(d, CORE_SYS_MEM, 0, &smWrap, &smRev);
        if (!CoreIsUp(d, smWrap))
            CoreReset(d, smWrap, 0, 0, 0);
        ULONG ci = BpRd(d, sm + 0x00), nrb, nb;
        if (smRev >= 12) {
            nrb = (ci >> 24) & 0xff;
            nb = (ci >> 16) & 0xff;
        } else {
            nrb = (ci >> 5) & 0x1f;
            nb = ci & 0x1f;
        }
        for (ULONG i = 0; i < nb; i++) {
            BpWr(d, sm + 0x10, (0 << 8) | (i + nrb)); /* bankidx: memtype RAM */
            ULONG info = BpRd(d, sm + 0x40);           /* bankinfo */
            size += ((info & 0x7f) + 1) * 8192;
        }
        WlLog(d, "SYSMEM r%u coreinfo %#x: %u ROM + %u RAM banks", smRev, ci, nrb, nb);
    }
    d->RamBase = 0x200000;
    d->RamSize = size;
    WlLog(d, "TCM %#x + %#x, BAR2 %#llx", d->RamBase, size, (ULONG64)d->Bar2Len);
    if (!size || d->RamBase + size > d->Bar2Len)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ OTP, NVRAM */

static VOID OtpField(PCSTR s, ULONG n, PCSTR key, PCHAR out, ULONG outsz)
{
    ULONG kl = (ULONG)strlen(key);
    for (ULONG i = 0; i + kl < n; i++) {
        if ((i == 0 || s[i - 1] == ' ') && !strncmp(s + i, key, kl) && s[i + kl] == '=') {
            ULONG j = 0;
            for (i += kl + 1; i < n && s[i] && s[i] != ' ' && j + 1 < outsz; i++)
                out[j++] = s[i];
            out[j] = 0;
            return;
        }
    }
}

static VOID ReadOtp(PWL_DEV d)
{
    ULONG gci = FindCore(d, CORE_GCI, 0, NULL, NULL);
    UCHAR otp[0x150 * 2];
    if (!gci)
        return;
    for (ULONG i = 0; i < 0x150; i++)
        *(USHORT UNALIGNED *)&otp[2 * i] = BpRd16(d, gci + 0x115c + 2 * i);
    for (ULONG i = 0; i + 2 <= sizeof(otp);) {
        UCHAR t = otp[i], l = otp[i + 1];
        if (!t || i + 2 + l > sizeof(otp))
            break;
        if (t == 0x15 && l >= 6 && *(ULONG UNALIGNED *)&otp[i + 2] == 8) {
            PCSTR chip = (PCSTR)&otp[i + 6];
            ULONG rest = l - 4, cl = 0;
            while (cl < rest && chip[cl])
                cl++;
            PCSTR board = chip + cl + 1;
            ULONG bl = cl + 1 < rest ? rest - cl - 1 : 0;
            OtpField(board, bl, "M", d->OtpModule, sizeof(d->OtpModule));
            OtpField(board, bl, "V", d->OtpVendor, sizeof(d->OtpVendor));
            OtpField(board, bl, "m", d->OtpVersion, sizeof(d->OtpVersion));
        }
        i += 2 + l;
    }
    WlLog(d, "OTP: module '%s' vendor '%s' version '%s'", d->OtpModule, d->OtpVendor, d->OtpVersion);
}

/* A file of the package under its name, else under the J715's older name (packages before 1.0.0.23). */
static NTSTATUS WlReadFirmware(PWL_DEV d, PCWSTR name, PCWSTR legacy, PUCHAR *data, ULONG *len)
{
    NTSTATUS st = WlReadFile(d, name, data, len);
    return NT_SUCCESS(st) || !legacy ? st : WlReadFile(d, legacy, data, len);
}

static CHAR Lower(CHAR c)
{
    return c >= 'A' && c <= 'Z' ? (CHAR)(c + 32) : c;
}

/* The field after `key` in a board file name, up to the next '_' (or the ".txt" for the version, key "__m-"). */
static BOOLEAN BoardField(const CHAR *name, ULONG n, PCSTR key, BOOLEAN toEnd, CHAR *out, ULONG outsz)
{
    ULONG kl = 0;
    while (key[kl])
        kl++;
    for (ULONG i = 0; i + kl <= n; i++) {
        ULONG k = 0;
        while (k < kl && name[i + k] == key[k])
            k++;
        if (k != kl)
            continue;
        ULONG s = i + kl, e = s;
        ULONG end = toEnd && n >= 4 && name[n - 4] == '.' ? n - 4 : n;
        while (e < end && (toEnd || name[e] != '_'))
            e++;
        if (e - s + 1 > outsz)
            return FALSE;
        for (ULONG j = s; j < e; j++)
            out[j - s] = name[j];
        out[e - s] = 0;
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN SameNoCase(const CHAR *a, const CHAR *b)
{
    while (*a && Lower(*a) == Lower(*b))
        a++, b++;
    return !*a && !*b;
}

/*
 * The board (NVRAM) file macOS picks for this chip: P-<module>_M-<OTP module>_V-<OTP vendor>__m-<OTP version>.txt.
 * The package carries all of the Mac's module's board files in wlan-nvram.txt, each after a "#### FILE: <name>"
 * line (copy-firmware.sh); the one whose M and V fields match the chip's OTP is used, and among those the one whose
 * version matches too. Packages before 1.0.0.23 carry the J715's two as kos-u.txt and kos-a.txt (by OTP vendor).
 */
static NTSTATUS ReadBoardFile(PWL_DEV d, PUCHAR *txt, ULONG *len)
{
    static const CHAR hdr[] = "#### FILE: ";
    const ULONG hl = sizeof(hdr) - 1;
    PUCHAR b;
    ULONG bl;
    NTSTATUS st = WlReadFile(d, L"wlan-nvram.txt", &b, &bl);
    if (NT_SUCCESS(st)) {
        ULONG bestS = 0, bestE = 0, bestScore = 0, files = 0;
        CHAR best[96] = {0};
        for (ULONG i = 0; i < bl;) {
            BOOLEAN isHdr = i + hl <= bl && RtlCompareMemory(b + i, hdr, hl) == hl;
            if (!isHdr) {
                while (i < bl && b[i] != '\n')
                    i++;
                i++;
                continue;
            }
            ULONG ns = i + hl, ne = ns;
            while (ne < bl && b[ne] != '\n' && b[ne] != '\r')
                ne++;
            ULONG cs = ne;
            while (cs < bl && (b[cs] == '\r' || b[cs] == '\n'))
                cs++;
            ULONG ce = cs;
            while (ce < bl && !(b[ce - 1] == '\n' && ce + hl <= bl && RtlCompareMemory(b + ce, hdr, hl) == hl))
                ce++;
            CHAR name[96] = {0}, m[16], v[16], ver[16];
            ULONG nl = ne - ns < sizeof(name) - 1 ? ne - ns : sizeof(name) - 1;
            RtlCopyMemory(name, b + ns, nl);
            ULONG score = 0;
            if (BoardField(name, nl, "_M-", FALSE, m, sizeof(m)) && SameNoCase(m, d->OtpModule))
                score += 4;
            if (BoardField(name, nl, "_V-", FALSE, v, sizeof(v)) && SameNoCase(v, d->OtpVendor))
                score += 2;
            if (BoardField(name, nl, "__m-", TRUE, ver, sizeof(ver)) && SameNoCase(ver, d->OtpVersion))
                score += 1;
            files++;
            if (score >= 6 && score > bestScore) {
                bestScore = score;
                bestS = cs;
                bestE = ce;
                RtlCopyMemory(best, name, sizeof(best));
            }
            i = ce;
        }
        if (bestScore) {
            PUCHAR t = ExAllocatePool2(POOL_FLAG_PAGED, bestE - bestS + 1, WL_TAG);
            if (!t) {
                ExFreePoolWithTag(b, WL_TAG);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            RtlCopyMemory(t, b + bestS, bestE - bestS);
            t[bestE - bestS] = 0;
            ExFreePoolWithTag(b, WL_TAG);
            if (best[0] == 'P' && best[1] == '-')
                BoardField(best, (ULONG)strlen(best), "P-", FALSE, d->Instance, sizeof(d->Instance));
            WlLog(d, "board file %s (of %u in wlan-nvram.txt), module '%s'", best, files, d->Instance);
            *txt = t;
            *len = bestE - bestS;
            return STATUS_SUCCESS;
        }
        WlLog(d, "wlan-nvram.txt: none of its %u board files is for OTP module '%s' vendor '%s'", files, d->OtpModule,
              d->OtpVendor);
        ExFreePoolWithTag(b, WL_TAG);
    }
    WCHAR name[32];
    RtlStringCbPrintfW(name, sizeof(name), L"kos-%ws.txt", d->OtpVendor[0] == 'a' ? L"a" : L"u");
    st = WlReadFile(d, name, txt, len);
    if (NT_SUCCESS(st))
        RtlStringCbCopyA(d->Instance, sizeof(d->Instance), "kos");
    return st;
}

/* key=value lines -> NUL-separated entries, macaddr from the ADT, padding and the length token */
static NTSTATUS BuildNvram(PWL_DEV d, PUCHAR *out, ULONG *outLen)
{
    PUCHAR txt;
    ULONG len;
    NTSTATUS st = ReadBoardFile(d, &txt, &len);
    if (!NT_SUCCESS(st))
        return st;
    PUCHAR nv = ExAllocatePool2(POOL_FLAG_PAGED, len + 64, WL_TAG);
    if (!nv) {
        ExFreePoolWithTag(txt, WL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ULONG n = 0, i = 0, entries = 0;
    while (i < len) {
        ULONG s = i;
        while (i < len && txt[i] != '\n')
            i++;
        ULONG e = i;
        i++;
        while (e > s && (txt[e - 1] == '\r' || txt[e - 1] == ' ' || txt[e - 1] == '\t'))
            e--;
        while (s < e && (txt[s] == ' ' || txt[s] == '\t'))
            s++;
        if (s == e || txt[s] == '#')
            continue;
        BOOLEAN eq = FALSE;
        for (ULONG k = s; k < e; k++)
            eq |= txt[k] == '=';
        if (!eq)
            continue;
        RtlCopyMemory(nv + n, txt + s, e - s);
        n += e - s;
        nv[n++] = 0;
        entries++;
    }
    ExFreePoolWithTag(txt, WL_TAG);
    const UCHAR *m = d->Info->wifi_mac;
    CHAR mac[32];
    RtlStringCbPrintfA(mac, sizeof(mac), "macaddr=%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    size_t ml = strlen(mac);
    RtlCopyMemory(nv + n, mac, ml + 1);
    n += (ULONG)ml + 1;
    nv[n++] = 0;
    ULONG padded = (n + 3) & ~3u;
    while (n < padded)
        nv[n++] = 0;
    ULONG tok = padded / 4;
    tok = ((~tok & 0xffff) << 16) | (tok & 0xffff);
    RtlCopyMemory(nv + n, &tok, 4);
    n += 4;
    WlLog(d, "NVRAM for module '%s': %u entries, %u bytes", d->Instance, entries + 1, n);
    *out = nv;
    *outLen = n;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ download */

static ULONG Rtlv(PWL_DEV d, ULONG addr, ULONG magic, ULONG length)
{
    length = (length + 3) & ~3u;
    ULONG start = addr - length - 8;
    ULONG f[2] = {magic == SEED_MAGIC ? length : (length | ((length ^ 0xffff) << 16)), magic};
    TcmWrite(d, addr - 8, f, 8);
    return start;
}

static NTSTATUS Download(PWL_DEV d)
{
    PUCHAR fw = NULL, sig = NULL, nv = NULL;
    ULONG fwLen, sigLen, nvLen;
    NTSTATUS st;

    if (!NT_SUCCESS(st = WlReadFirmware(d, L"wlan.trx", L"kos.trx", &fw, &fwLen)) ||
        !NT_SUCCESS(st = WlReadFirmware(d, L"wlan.sig", L"kos.sig", &sig, &sigLen)) ||
        !NT_SUCCESS(st = BuildNvram(d, &nv, &nvLen)))
        goto out;
    if (fwLen >= 0x74 && *(ULONG UNALIGNED *)(fw + 0x6c) == 0x534d4152) { /* "SMAR": the image sets the RAM size */
        ULONG rs = *(ULONG UNALIGNED *)(fw + 0x70);
        WlLog(d, "firmware sets the RAM size: %#x (was %#x)", rs, d->RamSize);
        if (rs && rs <= d->RamSize)
            d->RamSize = rs;
    }
    /* enter download state */
    P2Wr(d, d->MboxMask, 0);
    P2Wr(d, d->MboxInt, 0xffffffff);
    W32(d->Cfg + 0x94, 0);           /* BRCMF_PCIE_REG_INTMASK */
    P2Wr(d, 0x120, 0x814);           /* CONFIGADDR = TLCNTRL_5 */
    P2Wr(d, 0x124, 0xffffffff);
    TcmWrite(d, d->RamBase, fw, fwLen);
    TcmWr32(d, d->RamBase + d->RamSize - 4, 0);
    ULONG addr = d->RamBase + d->RamSize - nvLen;
    TcmWrite(d, addr, nv, nvLen);
    /* random seed */
    addr = Rtlv(d, addr, SEED_MAGIC, 0x100);
    {
        UCHAR rnd[0x100];
        ULONG seed = (ULONG)KeQueryPerformanceCounter(NULL).QuadPart;
        for (ULONG i = 0; i < sizeof(rnd); i += 4) {
            ULONG r = RtlRandomEx(&seed);
            RtlCopyMemory(rnd + i, &r, 4);
        }
        TcmWrite(d, addr, rnd, sizeof(rnd));
    }
    /* signature, verification status, memory map, end */
    ULONG sigEnd = addr;
    addr = Rtlv(d, addr, FW_SIG_MAGIC, sigLen);
    ULONG sigStart = addr, vsEnd = addr;
    addr = Rtlv(d, addr, VSTATUS_MAGIC, 0x28);
    ULONG vsStart = addr;
    addr = Rtlv(d, addr, MEMMAP_MAGIC, 88);
    ULONG fwEnd = d->RamBase + fwLen;
    ULONG heapStart = (fwEnd + 0x1000 + 3) & ~3u, heapEnd = heapStart + 0x10000;
    if (heapEnd > addr) {
        WlLog(d, "TCM too small: heap end %#x, footers at %#x", heapEnd, addr);
        st = STATUS_INSUFFICIENT_RESOURCES;
        goto out;
    }
    ULONG mm[22] = {0};
    mm[8] = vsStart;   /* vstatus */
    mm[9] = vsEnd;
    mm[10] = d->RamBase; /* fw */
    mm[11] = fwEnd;
    mm[12] = sigStart; /* sig */
    mm[13] = sigEnd;
    mm[14] = heapStart; /* heap */
    mm[15] = heapEnd;
    TcmWrite(d, sigStart, sig, sigLen);
    TcmZero(d, vsStart, 0x28);
    TcmWrite(d, addr, mm, sizeof(mm));
    addr = Rtlv(d, addr, END_MAGIC, 0);
    ULONG free0 = (fwEnd + 3) & ~3u;
    if (addr > free0)
        TcmZero(d, free0, addr - free0);
    ULONG before = TcmRd32(d, d->RamBase + d->RamSize - 4);
    /* release the CPU; signed firmware keeps its own reset vector */
    ULONG wrap;
    wrap = CpuWrap(d);
    CoreReset(d, wrap, CR4_CPUHALT, 0, 0);   /* brcmf_chip_cr4/ca7_set_active */
    WlLog(d, "firmware %u bytes, signature %u, NVRAM %u: CPU released", fwLen, sigLen, nvLen);
    st = STATUS_IO_TIMEOUT;
    for (ULONG t = 0; t < 5000; t += 50) {
        ULONG v = TcmRd32(d, d->RamBase + d->RamSize - 4);
        if (v != before) {
            if (v < d->RamBase || v >= d->RamBase + d->RamSize) {
                WlLog(d, "shared RAM address %#x out of range", v);
                st = STATUS_DEVICE_PROTOCOL_ERROR;
            } else {
                d->Shared = v;
                WlLog(d, "firmware up after %u ms: shared RAM at %#x", t, v);
                st = STATUS_SUCCESS;
            }
            break;
        }
        Sleep(50);
    }
    if (!NT_SUCCESS(st)) {
        ULONG vs[10];
        for (int i = 0; i < 10; i++)
            vs[i] = TcmRd32(d, vsStart + 4 * i);
        WlLog(d, "firmware did not come up; vstatus %08x %08x %08x %08x %08x", vs[0], vs[1], vs[2], vs[3], vs[4]);
    }
out:
    if (fw)
        ExFreePoolWithTag(fw, WL_TAG);
    if (sig)
        ExFreePoolWithTag(sig, WL_TAG);
    if (nv)
        ExFreePoolWithTag(nv, WL_TAG);
    return st;
}

/* ------------------------------------------------------------------ rings */

static USHORT IdxRd(PWL_DEV d, ULONG at)
{
    if (!d->IdxSz)
        return TcmRd16(d, at);
    return d->IdxSz == 2 ? *(volatile USHORT *)(d->IdxVa + at) : (USHORT) * (volatile ULONG *)(d->IdxVa + at);
}

static VOID IdxWr(PWL_DEV d, ULONG at, USHORT v)
{
    if (!d->IdxSz) {
        TcmWr16(d, at, v);
        return;
    }
    if (d->IdxSz == 2)
        *(volatile USHORT *)(d->IdxVa + at) = v;
    else
        *(volatile ULONG *)(d->IdxVa + at) = v;
}

static VOID Bell(PWL_DEV d)
{
    DMA_BARRIER();
    P2Wr(d, d->H2dMb0, 1);
}

/* Reserve an H2D slot; NULL when the ring is full. Caller holds the ring's lock. */
static PUCHAR H2dSlot(PWL_DEV d, WL_RING *r)
{
    USHORT rp = IdxRd(d, r->RIdx);
    if ((USHORT)((r->W + 1) % r->Depth) == rp)
        return NULL;
    PUCHAR p = r->Va + (ULONG)r->W * r->ItemSz;
    RtlZeroMemory(p, r->ItemSz);
    return p;
}

static VOID H2dCommit(PWL_DEV d, WL_RING *r)
{
    r->W = (USHORT)((r->W + 1) % r->Depth);
    DMA_BARRIER();
    IdxWr(d, r->WIdx, r->W);
    Bell(d);
}

static NTSTATUS SetupRings(PWL_DEV d)
{
    ULONG ri = TcmRd32(d, d->Shared + SH_RING_INFO);
    ULONG ringmem = TcmRd32(d, ri + 0), h2dW = TcmRd32(d, ri + 4), h2dR = TcmRd32(d, ri + 8);
    ULONG d2hW = TcmRd32(d, ri + 12), d2hR = TcmRd32(d, ri + 16);
    USHORT maxFlow = TcmRd16(d, ri + 52), maxSub = TcmRd16(d, ri + 54), maxCmpl = TcmRd16(d, ri + 56);
    ULONG step;
    if (d->Version < 6) {
        maxSub = maxFlow;
        maxCmpl = 3;
    }
    WlLog(d, "ring info %#x: mem %#x, flow/sub/cmpl %u/%u/%u", ri, ringmem, maxFlow, maxSub, maxCmpl);
    d->IdxSz = (d->Flags & SHF_DMA_INDEX) ? ((d->Flags & SHF_DMA_2B_IDX) ? 2 : 4) : 0;
    if (d->IdxSz) {
        ULONG bufsz = (maxSub + maxCmpl) * d->IdxSz * 2, iova;
        d->IdxVa = DmaAlloc(d, (bufsz + 63) & ~63u, 0x100, &iova);
        if (!d->IdxVa)
            return STATUS_INSUFFICIENT_RESOURCES;
        h2dW = 0;
        h2dR = h2dW + maxSub * d->IdxSz;
        d2hW = h2dR + maxSub * d->IdxSz;
        d2hR = d2hW + maxCmpl * d->IdxSz;
        ULONG ha[8] = {iova + h2dW, 0, iova + h2dR, 0, iova + d2hW, 0, iova + d2hR, 0};
        TcmWrite(d, ri + 20, ha, sizeof(ha));
        step = d->IdxSz;
    } else {
        step = 4;
    }
    static const USHORT depth[NCOMMON] = {64, 2048, 64, 1024, 2048}; /* msgbuf.h MAX_ITEMs */
    USHORT isz[NCOMMON] = {40, 32, 24, (USHORT)(d->Version >= 7 ? 24 : 16), (USHORT)(d->Version >= 7 ? 40 : 32)};
    for (ULONG i = 0; i < NCOMMON; i++) {
        WL_RING *r = &d->Ring[i];
        r->Depth = depth[i];
        r->ItemSz = isz[i];
        r->Va = DmaAlloc(d, (ULONG)r->Depth * r->ItemSz, 0x100, &r->Iova);
        if (!r->Va)
            return STATUS_INSUFFICIENT_RESOURCES;
        ULONG desc[3] = {(ULONG)r->Depth | ((ULONG)r->ItemSz << 16), r->Iova, 0};
        TcmWrite(d, ringmem + 16 * i + 4, desc, sizeof(desc));
        if (i < 2) {
            r->WIdx = h2dW + i * step;
            r->RIdx = h2dR + i * step;
        } else {
            r->WIdx = d2hW + (i - 2) * step;
            r->RIdx = d2hR + (i - 2) * step;
        }
    }
    /* the first flowring's indices follow the two H2D common rings */
    d->FlowIdW = h2dW + 2 * step;
    d->FlowIdR = h2dR + 2 * step;
    /* scratch and ring-update buffers */
    ULONG iova;
    if (!DmaAlloc(d, 64, 0x100, &iova))
        return STATUS_INSUFFICIENT_RESOURCES;
    TcmWr32(d, d->Shared + SH_SCRATCH_ADDR, iova);
    TcmWr32(d, d->Shared + SH_SCRATCH_ADDR + 4, 0);
    TcmWr32(d, d->Shared + SH_SCRATCH_LEN, 8);
    if (!DmaAlloc(d, 1024, 0x100, &iova))
        return STATUS_INSUFFICIENT_RESOURCES;
    TcmWr32(d, d->Shared + SH_RINGUPD_ADDR, iova);
    TcmWr32(d, d->Shared + SH_RINGUPD_ADDR + 4, 0);
    TcmWr32(d, d->Shared + SH_RINGUPD_LEN, 1024);
    return STATUS_SUCCESS;
}

static VOID PostCtrlBuf(PWL_DEV d, ULONG k)
{
    WL_RING *r = &d->Ring[RING_CTRL_SUBMIT];
    PUCHAR p = H2dSlot(d, r);
    if (!p)
        return;
    p[0] = k < 8 ? MSG_IOCTLRESP_BUF_POST : MSG_EVENT_BUF_POST;
    *(ULONG UNALIGNED *)(p + 4) = PKTID_CTRL + k;
    *(USHORT UNALIGNED *)(p + 8) = CTRL_BUF_SZ;
    *(ULONG UNALIGNED *)(p + 16) = d->CtrlIova[k];
    H2dCommit(d, r);
}

static VOID PostRxBuf(PWL_DEV d, ULONG k)
{
    WL_RING *r = &d->Ring[RING_RXPOST];
    PUCHAR p = H2dSlot(d, r);
    if (!p)
        return;
    p[0] = MSG_RXBUF_POST;
    *(ULONG UNALIGNED *)(p + 4) = PKTID_RX + k;
    *(USHORT UNALIGNED *)(p + 10) = PKT_BUF_SZ; /* data_buf_len */
    *(ULONG UNALIGNED *)(p + 24) = d->RxIova + k * PKT_BUF_SZ;
    r->W = (USHORT)((r->W + 1) % r->Depth);
    d->RxPosted++;
}

static NTSTATUS SetupBuffers(PWL_DEV d)
{
    for (ULONG k = 0; k < N_CTRL_BUFS; k++) {
        d->CtrlVa[k] = DmaAlloc(d, CTRL_BUF_SZ, 0x100, &d->CtrlIova[k]);
        if (!d->CtrlVa[k])
            return STATUS_INSUFFICIENT_RESOURCES;
    }
    d->IoctlVa = DmaAlloc(d, CTRL_BUF_SZ, 0x100, &d->IoctlIova);
    d->RxVa = DmaAlloc(d, N_RX_BUFS * PKT_BUF_SZ, 0x100, &d->RxIova);
    d->TxVa = DmaAlloc(d, N_TX_BUFS * PKT_BUF_SZ, 0x100, &d->TxIova);
    d->Flow.Va = DmaAlloc(d, FLOW_ITEMS * FLOW_ITEMSZ, 0x100, &d->Flow.Iova);
    if (!d->IoctlVa || !d->RxVa || !d->TxVa || !d->Flow.Va)
        return STATUS_INSUFFICIENT_RESOURCES;
    d->Flow.Depth = FLOW_ITEMS;
    d->Flow.ItemSz = FLOW_ITEMSZ;
    d->Flow.WIdx = d->FlowIdW;
    d->Flow.RIdx = d->FlowIdR;
    for (ULONG k = 0; k < N_CTRL_BUFS; k++)
        PostCtrlBuf(d, k);
    /* never more than the firmware's max_rxbufpost (brcmfmac: 255 when the firmware gives none) */
    ULONG n = min(N_RX_BUFS, d->MaxRxBufPost ? d->MaxRxBufPost : 255);
    n = min(n, (ULONG)d->Ring[RING_RXPOST].Depth - 1);
    for (ULONG k = 0; k < n; k++)
        PostRxBuf(d, k);
    DMA_BARRIER();
    IdxWr(d, d->Ring[RING_RXPOST].WIdx, d->Ring[RING_RXPOST].W);
    Bell(d);
    WlLog(d, "DMA window: %u KiB of %u KiB used; %u RX buffers posted (driver %u, firmware max_rxbufpost %u)",
          d->DmaNext >> 10, (ULONG)(d->DmaLen >> 10), d->RxPosted, (ULONG)N_RX_BUFS, d->MaxRxBufPost);
    return STATUS_SUCCESS;
}

VOID WlConsoleDump(PWL_DEV d)
{
    if (!d->Shared)
        return;
    ULONG base = TcmRd32(d, d->Shared + SH_CONSOLE);
    if (base < d->RamBase || base >= d->RamBase + d->RamSize)
        return;
    ULONG buf = TcmRd32(d, base + 8), size = TcmRd32(d, base + 12), widx = TcmRd32(d, base + 16);
    if (buf < d->RamBase || size > 0x10000 || buf + size > d->RamBase + d->RamSize || widx >= size)
        return;
    CHAR line[200];
    ULONG n = 0, start = (widx + size - min(size, 3000)) % size;
    for (ULONG i = start; i != widx; i = (i + 1) % size) {
        CHAR c = (CHAR)(TcmRd32(d, buf + (i & ~3u)) >> (8 * (i & 3)));
        if (c == '\n' || n + 1 >= sizeof(line)) {
            line[n] = 0;
            if (n)
                WlLog(d, "fw: %s", line);
            n = 0;
        } else if (c >= 0x20 && c < 0x7f) {
            line[n++] = c;
        }
    }
}


/* A firmware booted by an earlier start of this driver (same power-on) leaves its shared-RAM
 * pointer in the last TCM word, pointing at a shared area with a valid protocol version. */
static BOOLEAN FirmwareWasRunning(PWL_DEV d)
{
    ULONG v = TcmRd32(d, d->RamBase + d->RamSize - 4);
    if (v < d->RamBase || v + 128 > d->RamBase + d->RamSize)
        return FALSE;
    ULONG ver = TcmRd32(d, v + SH_FLAGS) & 0xff;
    WlLog(d, "TCM top word %#x, version %u there: %s", v, ver, ver >= 5 && ver <= 7 ? "firmware was running" : "fresh");
    return ver >= 5 && ver <= 7;
}

/*
 * A start of either Wi-Fi driver earlier in this power-on (driver update, disable/enable, reinstall) leaves its
 * firmware running with the PCIe2 mailbox interrupts enabled; a chip fresh from aura has the mask at 0. Such a
 * firmware may sit in deep sleep, and a read of its RAM through BAR2 is then an external abort that ends the whole
 * guest (session 107b, 2026-12-06: a driver swap restarted bcm4388wl and FirmwareWasRunning's TCM read took
 * Windows down). BAR0 (the PCIe2 registers, the backplane window) stays readable, so decide from there.
 */
static BOOLEAN EarlierStartRan(PWL_DEV d)
{
    ULONG mask = P2Rd(d, d->MboxMask);
    BOOLEAN ran = mask && mask != 0xffffffff;
    WlLog(d, "PCIe2 mailbox mask %#x: %s", mask, ran ? "an earlier start left its firmware running" : "fresh chip");
    return ran;
}

/* brcmf_pcie_reset_device: ChipCommon watchdog with ASPM off around it */
static VOID ResetDevice(PWL_DEV d, UCHAR p2rev)
{
    ULONG cc = FindCore(d, CORE_CHIPCOMMON, 0, NULL, NULL);
    UCHAR ccrev = 0;
    FindCore(d, CORE_CHIPCOMMON, 0, NULL, &ccrev);
    ULONG lsc = R32(d->Cfg + 0xbc);
    W32(d->Cfg + 0xbc, lsc & ~3u);
    if (ccrev >= 65) {
        ULONG mask = 0x10000000; /* CC_WD_SSRESET_PCIE_F0_EN */
        if (p2rev < 66)
            mask |= 0x80000000; /* CC_WD_SSRESET_PCIE_ALL_FN_EN */
        ULONG v = BpRd(d, cc + 0x80);
        v = (v & ~0xf0000000u) | mask;
        BpWr(d, cc + 0x80, v);
        v = (v & ~0x0fffffffu) | 4;
        BpWr(d, cc + 0x80, v);
        Sleep(10);
        BpWr(d, cc + 0x20, BpRd(d, cc + 0x20) | mask);
    } else {
        BpWr(d, cc + 0x80, 4);
        Sleep(100);
    }
    W32(d->Cfg + 0xbc, lsc);
    WlLog(d, "watchdog reset (chipcommon rev %u, PCIe2 rev %u)", ccrev, p2rev);
}

/* D2H mailbox data (brcmf_pcie_handle_mb_data): acknowledge deep-sleep requests */
static VOID SendMbData(PWL_DEV d, ULONG data); /* below; CtrlLock held by the caller */
static VOID HandleMbData(PWL_DEV d, ULONG data)
{
    if (data & 0x2) /* BRCMF_D2H_DEV_DS_ENTER_REQ */
        SendMbData(d, 0x2); /* BRCMF_H2D_HOST_DS_ACK */
    if (data & 0x10000000) /* BRCMF_D2H_DEV_FWHALT */
        WlLog(d, "firmware halted (mailbox %#x)", data);
    InterlockedIncrement(&d->Stats[6]); /* device mailbox messages */
}

/* ------------------------------------------------------------------ boot */

NTSTATUS WlChipBoot(PWL_DEV d)
{
    NTSTATUS st;
    KeInitializeEvent(&d->IoctlDone, SynchronizationEvent, FALSE);
    ExInitializeFastMutex(&d->IoctlLock);
    KeInitializeSpinLock(&d->TxLock);
    KeInitializeSpinLock(&d->CtrlLock);
    KeInitializeEvent(&d->FlowEvent, NotificationEvent, FALSE);
    d->FlowCreated = FALSE;
    d->MboxInt = 0x48;
    d->MboxMask = 0x4c;
    d->H2dMb0 = 0x140;
    d->H2dMb1 = 0x144;

    if (!NT_SUCCESS(st = EromScan(d)))
        return st;
    UCHAR p2rev;
    FindCore(d, CORE_PCIE2, 0, NULL, &p2rev);
    if (p2rev >= 64) { /* brcmf_reginfo_64; the H2D doorbells follow the DAR flag instead */
        d->MboxInt = 0xC30;
        d->MboxMask = 0xC34;
    }
    /* a driver that released this chip just before (an update or restart) watchdog-reset it: give the reset the
     * 100 ms brcmfmac gives it before anything else (session 107d: a RAM read a few ms after one was fatal) */
    Sleep(100);
    BOOLEAN earlier = EarlierStartRan(d);
    if (earlier) { /* reset before anything touches the chip's RAM, as brcmfmac always does */
        ResetDevice(d, p2rev);
        Sleep(100);
        ULONG id = BpRd(d, 0x18000000), mask = P2Rd(d, d->MboxMask);
        WlLog(d, "after the reset: chipid %#x, mailbox mask %#x", id, mask);
        if (id == 0xffffffff || (id & 0xffff) != d->Chip)
            return STATUS_DEVICE_NOT_READY; /* not answering: leave its RAM alone */
        ULONG mi = P2Rd(d, d->MboxInt);
        if (mi != 0xffffffff)
            P2Wr(d, d->MboxInt, mi);
    }
    SetPassive(d);
    if (!NT_SUCCESS(st = RamInfo(d)))
        return st;
    /* No RAM read to look for a running firmware any more: every firmware our drivers boot leaves the mailbox mask
     * set (EarlierStartRan), and a RAM read right after a reset, or of a deep-sleeping firmware, is an external
     * abort that ends the whole guest (sessions 107b and 107d). */
    if (FALSE && !earlier && FirmwareWasRunning(d)) {
        ResetDevice(d, p2rev);
        ULONG mi = P2Rd(d, d->MboxInt);
        if (mi != 0xffffffff)
            P2Wr(d, d->MboxInt, mi);
        SetPassive(d);
    }
    P2Wr(d, 0x120, 0x4e0);
    P2Wr(d, 0x124, P2Rd(d, 0x124));
    ReadOtp(d);
    if (!NT_SUCCESS(st = Download(d)))
        return st;
    d->Flags = TcmRd32(d, d->Shared + SH_FLAGS);
    d->Version = d->Flags & 0xff;
    WlLog(d, "shared flags %#x: protocol %u%s%s%s%s", d->Flags, d->Version,
          (d->Flags & SHF_DMA_INDEX) ? ", DMA indices" : "", (d->Flags & SHF_USE_MAILBOX) ? ", mailbox" : "",
          (d->Flags & SHF_HOSTRDY_DB1) ? ", host-ready" : "", (d->Flags & SHF_DAR) ? ", DAR" : "");
    if (d->Version < 5 || d->Version > 7)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    if (d->Flags & SHF_DAR) {
        d->H2dMb0 = 0xA20;
        d->H2dMb1 = 0xA24;
    }
    d->MaxRxBufPost = TcmRd16(d, d->Shared + SH_MAX_RXBUFPOST);
    d->RxDataOffset = TcmRd32(d, d->Shared + SH_RX_DATAOFFSET);
    if (d->Version >= 6) {
        ULONG cap = d->Version | 0x1000;
        if (d->Flags & SHF_HOSTRDY_DB1)
            cap |= 0x400;
        if (d->Flags & SHF_DAR)
            cap |= 0x10000;
        TcmWr32(d, d->Shared + SH_HOST_CAP, cap);
        TcmWr32(d, d->Shared + SH_HOST_CAP2, 0);
    }
    if (!NT_SUCCESS(st = SetupRings(d)) || !NT_SUCCESS(st = SetupBuffers(d)))
        return st;
    /* interrupts: every D2H doorbell (and the FN0 mailbox on older cores), then host-ready */
    d->P2Rev = p2rev;
    d->Booted = TRUE;
    P2Wr(d, d->MboxMask, p2rev >= 64 ? 0xffff : (0xff0000 | 0x300));
    if (d->Flags & SHF_HOSTRDY_DB1)
        P2Wr(d, d->H2dMb1, 1);
    /* leave the BAR0 window on the PCIE2 core: its registers then answer at BAR0 + offset as well */
    BpAddr(d, FindCore(d, CORE_PCIE2, 0, NULL, NULL));
    d->Up = TRUE;
    WlConsoleDump(d);
    return STATUS_SUCCESS;
}

/* PASSIVE, before the BARs are unmapped: stop the firmware this start booted, so the next start (a driver update or
 * restart within this power-on) finds a quiet chip instead of a running, possibly deep-sleeping one. */
VOID WlChipStop(PWL_DEV d)
{
    if (!d->Bar0 || !d->Cfg || !d->Booted)
        return;
    d->Up = FALSE;
    ResetDevice(d, d->P2Rev);
    Sleep(100); /* brcmfmac's settle time: the next start must not find the chip mid-reset */
    d->Booted = FALSE;
    WlLog(d, "firmware stopped (watchdog reset) at release; chipid now %#x", BpRd(d, 0x18000000));
}

/* ------------------------------------------------------------------ ioctl / iovar */

NTSTATUS WlIoctl(PWL_DEV d, ULONG cmd, PVOID buf, ULONG len, BOOLEAN set, PLONG fwerr)
{
    NTSTATUS st;
    if (!d->Up || len > CTRL_BUF_SZ)
        return STATUS_DEVICE_NOT_READY;
    ExAcquireFastMutex(&d->IoctlLock);
    RtlCopyMemory(d->IoctlVa, buf, len);
    if (len < CTRL_BUF_SZ)
        RtlZeroMemory(d->IoctlVa + len, min(CTRL_BUF_SZ - len, 64));
    KeClearEvent(&d->IoctlDone);
    d->IoctlPktid = 0xffffffff;
    KIRQL irql;
    KeAcquireSpinLock(&d->CtrlLock, &irql);
    WL_RING *r = &d->Ring[RING_CTRL_SUBMIT];
    PUCHAR p = H2dSlot(d, r);
    if (p) {
        p[0] = MSG_IOCTLPTR_REQ;
        *(ULONG UNALIGNED *)(p + 4) = IOCTL_REQ_PKTID;
        *(ULONG UNALIGNED *)(p + 8) = cmd;
        *(USHORT UNALIGNED *)(p + 12) = ++d->TransId;
        *(USHORT UNALIGNED *)(p + 14) = (USHORT)min(len, 1518u); /* input_buf_len */
        *(USHORT UNALIGNED *)(p + 16) = (USHORT)len;              /* output_buf_len */
        *(ULONG UNALIGNED *)(p + 24) = d->IoctlIova;
        H2dCommit(d, r);
    }
    KeReleaseSpinLock(&d->CtrlLock, irql);
    if (!p) {
        ExReleaseFastMutex(&d->IoctlLock);
        return STATUS_DEVICE_BUSY;
    }
    LARGE_INTEGER to;
    to.QuadPart = -20000000LL; /* 2 s */
    st = KeWaitForSingleObject(&d->IoctlDone, Executive, KernelMode, FALSE, &to);
    if (st == STATUS_TIMEOUT) {
        WlLog(d, "ioctl %u timed out", cmd);
        st = STATUS_IO_TIMEOUT;
    } else {
        ULONG k = d->IoctlPktid - PKTID_CTRL;
        if (!set && k < N_CTRL_BUFS)
            RtlCopyMemory(buf, d->CtrlVa[k], min(len, d->IoctlLen));
        if (fwerr)
            *fwerr = d->IoctlStatus;
        st = d->IoctlStatus ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
        if (k < N_CTRL_BUFS) {
            KeAcquireSpinLock(&d->CtrlLock, &irql);
            PostCtrlBuf(d, k);
            KeReleaseSpinLock(&d->CtrlLock, irql);
        }
    }
    ExReleaseFastMutex(&d->IoctlLock);
    return st;
}

NTSTATUS WlIoctlInt(PWL_DEV d, ULONG cmd, ULONG v)
{
    return WlIoctl(d, cmd, &v, sizeof(v), TRUE, NULL);
}

NTSTATUS WlIovarGet(PWL_DEV d, PCSTR name, PVOID data, ULONG len)
{
    /* sized to the request: a fixed 512-byte buffer refused "assoc_info" (512) and "assoc_req_ies"/"assoc_resp_ies"
     * (1024) here, so the association result never carried our request and the AP's response */
    ULONG nl = (ULONG)strlen(name) + 1;
    if (nl + len > CTRL_BUF_SZ)
        return STATUS_BUFFER_OVERFLOW;
    PUCHAR buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, nl + len, WL_TAG);
    if (!buf)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(buf, name, nl);
    RtlCopyMemory(buf + nl, data, len);
    NTSTATUS st = WlIoctl(d, C_GET_VAR, buf, nl + len, FALSE, NULL);
    if (NT_SUCCESS(st))
        RtlCopyMemory(data, buf, len);
    ExFreePoolWithTag(buf, WL_TAG);
    return st;
}

NTSTATUS WlIovarSetErr(PWL_DEV d, PCSTR name, const VOID *data, ULONG len, PLONG fwerr)
{
    ULONG nl = (ULONG)strlen(name) + 1;
    PUCHAR buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, nl + len, WL_TAG);
    if (!buf)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(buf, name, nl);
    if (len)
        RtlCopyMemory(buf + nl, data, len);
    NTSTATUS st = WlIoctl(d, C_SET_VAR, buf, nl + len, TRUE, fwerr);
    ExFreePoolWithTag(buf, WL_TAG);
    return st;
}

NTSTATUS WlIovarSet(PWL_DEV d, PCSTR name, const VOID *data, ULONG len)
{
    return WlIovarSetErr(d, name, data, len, NULL);
}

NTSTATUS WlIovarSetInt(PWL_DEV d, PCSTR name, ULONG v)
{
    return WlIovarSet(d, name, &v, sizeof(v));
}

/* ------------------------------------------------------------------ interrupt */

BOOLEAN WlIsr(PWL_DEV d)
{
    if (!d->Up)
        return FALSE;
    ULONG s = P2Rd(d, d->MboxInt);
    if (s && s != 0xffffffff)
        P2Wr(d, d->MboxInt, s);
    InterlockedIncrement(&d->Isrs);
    return TRUE; /* MSI: always ours */
}

BOOLEAN WlService(PWL_DEV d)
{
    if (InterlockedCompareExchange(&d->DpcBusy, 1, 0) != 0)
        return FALSE;
    WlDpc(d);
    InterlockedExchange(&d->DpcBusy, 0);
    return TRUE;
}

static VOID CtrlComplete(PWL_DEV d, PUCHAR it)
{
    UCHAR type = it[0];
    ULONG rid = *(ULONG UNALIGNED *)(it + 4);
    ULONG k = rid - PKTID_CTRL;
    switch (type) {
    case MSG_IOCTL_CMPLT:
        d->IoctlStatus = *(SHORT UNALIGNED *)(it + 8);
        d->IoctlLen = *(USHORT UNALIGNED *)(it + 12);
        d->IoctlPktid = rid;
        KeSetEvent(&d->IoctlDone, IO_NO_INCREMENT, FALSE);
        break;
    case MSG_WL_EVENT: {
        USHORT elen = *(USHORT UNALIGNED *)(it + 12);
        if (k < N_CTRL_BUFS && elen >= 14 + 10 + 48 && elen <= CTRL_BUF_SZ) {
            PUCHAR e = d->CtrlVa[k] + d->RxDataOffset;
            /* ethernet (14) + Broadcom header (10) + brcmf_event_msg_be (48), big endian */
            PUCHAR m = e + 24;
            ULONG etype = RtlUlongByteSwap(*(ULONG UNALIGNED *)(m + 4));
            ULONG status = RtlUlongByteSwap(*(ULONG UNALIGNED *)(m + 8));
            ULONG reason = RtlUlongByteSwap(*(ULONG UNALIGNED *)(m + 12));
            ULONG dlen = RtlUlongByteSwap(*(ULONG UNALIGNED *)(m + 20));
            ULONG flags = RtlUshortByteSwap(*(USHORT UNALIGNED *)(m + 2));
            if (72 + dlen > elen)
                dlen = elen > 72 ? elen - 72 : 0;
            InterlockedIncrement(&d->Stats[4]);
            RtlCopyMemory(d->EvAddr, m + 24, 6);
            if (d->OnEvent)
                d->OnEvent(d, etype, status, reason, flags, e + 72, dlen);
        }
        if (k < N_CTRL_BUFS)
            PostCtrlBuf(d, k);
        break;
    }
    case MSG_FLOW_RING_CREATE_CMPLT:
        d->FlowUp = *(USHORT UNALIGNED *)(it + 8) == 0;
        if (d->FlowUp || *(USHORT UNALIGNED *)(it + 8) == 4) /* 4: BCMPCIE_RING_IN_USE: it is still there */
            d->FlowCreated = TRUE;
        WlLog(d, "flowring create: status %d", *(SHORT UNALIGNED *)(it + 8));
        KeSetEvent(&d->FlowEvent, IO_NO_INCREMENT, FALSE);
        break;
    case MSG_FLOW_RING_DELETE_CMPLT:
        d->FlowCreated = FALSE;
        WlLog(d, "flowring delete: status %d", *(SHORT UNALIGNED *)(it + 8));
        KeSetEvent(&d->FlowEvent, IO_NO_INCREMENT, FALSE);
        break;
    case MSG_D2H_MAILBOX_DATA:
        HandleMbData(d, *(ULONG UNALIGNED *)(it + 12));
        break;
    default:
        break;
    }
}


/* brcmf_pcie_send_mb_data; with the control ring (no USE_MAILBOX flag): MSGBUF_TYPE_H2D_MAILBOX_DATA.
 * Caller holds CtrlLock (DISPATCH_LEVEL): the TCM path does not wait for a busy slot. */
static VOID SendMbData(PWL_DEV d, ULONG data)
{
    if (!(d->Flags & SHF_USE_MAILBOX)) {
        WL_RING *r = &d->Ring[RING_CTRL_SUBMIT];
        PUCHAR p = H2dSlot(d, r);
        if (!p)
            return;
        p[0] = 0x23; /* MSGBUF_TYPE_H2D_MAILBOX_DATA */
        p[1] = 0xff; /* ifidx -1 */
        *(ULONG UNALIGNED *)(p + 8) = data;
        H2dCommit(d, r);
        return;
    }
    ULONG at = TcmRd32(d, d->Shared + 40); /* htod_mb_data_addr */
    if (at < d->RamBase || at >= d->RamBase + d->RamSize || TcmRd32(d, at))
        return;
    TcmWr32(d, at, data);
    W32(d->Cfg + 0x98, 1); /* BRCMF_PCIE_REG_SBMBX */
    if (d->P2Rev <= 13)
        W32(d->Cfg + 0x98, 1);
}

/* brcmf_pcie_poll_mb_data: the TCM mailbox (FN0 interrupt on older cores) */
static VOID PollMbData(PWL_DEV d)
{
    ULONG at = TcmRd32(d, d->Shared + 44); /* dtoh_mb_data_addr */
    if (at < d->RamBase || at >= d->RamBase + d->RamSize)
        return;
    ULONG v = TcmRd32(d, at);
    if (!v)
        return;
    TcmWr32(d, at, 0);
    HandleMbData(d, v);
}

VOID WlDpc(PWL_DEV d)
{
    if (!d->Up)
        return;
    if (d->Flags & SHF_USE_MAILBOX) {
        KeAcquireSpinLockAtDpcLevel(&d->CtrlLock);
        PollMbData(d);
        KeReleaseSpinLockFromDpcLevel(&d->CtrlLock);
    }
    for (int pass = 0; pass < 16; pass++) {
        ULONG n = 0;
        /* RX complete */
        WL_RING *r = &d->Ring[RING_RX_CMPLT];
        USHORT wp = IdxRd(d, r->WIdx);
        BOOLEAN repost = FALSE;
        while (r->R != wp) {
            DMA_BARRIER();
            PUCHAR it = r->Va + (ULONG)r->R * r->ItemSz + d->RxDataOffset;
            ULONG rid = *(ULONG UNALIGNED *)(it + 4);
            USHORT dlen = *(USHORT UNALIGNED *)(it + 14), doff = *(USHORT UNALIGNED *)(it + 16);
            ULONG k = rid - PKTID_RX;
            if (k < N_RX_BUFS) {
                ULONG off = doff ? doff : d->RxDataOffset;
                if (off + dlen <= PKT_BUF_SZ && d->OnRx)
                    d->OnRx(d, d->RxVa + k * PKT_BUF_SZ + off, dlen);
                InterlockedIncrement(&d->Stats[0]);
                PostRxBuf(d, k);
                repost = TRUE;
            }
            r->R = (USHORT)((r->R + 1) % r->Depth);
            n++;
        }
        if (n)
            IdxWr(d, r->RIdx, r->R);
        if (repost) {
            DMA_BARRIER();
            IdxWr(d, d->Ring[RING_RXPOST].WIdx, d->Ring[RING_RXPOST].W);
            Bell(d);
        }
        /* TX complete */
        r = &d->Ring[RING_TX_CMPLT];
        wp = IdxRd(d, r->WIdx);
        ULONG tn = 0;
        while (r->R != wp) {
            DMA_BARRIER();
            PUCHAR it = r->Va + (ULONG)r->R * r->ItemSz + d->RxDataOffset;
            ULONG k = *(ULONG UNALIGNED *)(it + 4) - PKTID_TX;
            if (k < N_TX_BUFS) {
                KeAcquireSpinLockAtDpcLevel(&d->TxLock);
                if (d->TxBusy[k]) {
                    d->TxBusy[k] = FALSE;
                    d->TxInFlight--;
                }
                KeReleaseSpinLockFromDpcLevel(&d->TxLock);
                InterlockedIncrement(&d->Stats[2]);
            }
            r->R = (USHORT)((r->R + 1) % r->Depth);
            tn++;
        }
        if (tn)
            IdxWr(d, r->RIdx, r->R);
        n += tn;
        /* control complete */
        r = &d->Ring[RING_CTRL_CMPLT];
        wp = IdxRd(d, r->WIdx);
        ULONG cn = 0;
        while (r->R != wp) {
            DMA_BARRIER();
            KeAcquireSpinLockAtDpcLevel(&d->CtrlLock);
            CtrlComplete(d, r->Va + (ULONG)r->R * r->ItemSz + d->RxDataOffset);
            KeReleaseSpinLockFromDpcLevel(&d->CtrlLock);
            r->R = (USHORT)((r->R + 1) % r->Depth);
            cn++;
        }
        if (cn)
            IdxWr(d, r->RIdx, r->R);
        n += cn;
        if (!n)
            break;
    }
}

/* ------------------------------------------------------------------ TX */

/*
 * msgbuf_flowring_delete_req (brcmfmac): common header (type 0x5, ifidx), flow_ring_id @8, reason @10. Session
 * 107h: a second connect re-created flowring 2 while the first one still existed -> status 4 (RING_IN_USE), FlowUp
 * stayed FALSE, every frame (Windows' EAPOL handshake replies too) was dropped and the AP gave up (reason 15).
 */
VOID WlFlowDelete(PWL_DEV d)
{
    KIRQL irql;
    d->FlowUp = FALSE;
    if (!d->FlowCreated)
        return;
    KeClearEvent(&d->FlowEvent);
    KeAcquireSpinLock(&d->CtrlLock, &irql);
    WL_RING *r = &d->Ring[RING_CTRL_SUBMIT];
    PUCHAR p = H2dSlot(d, r);
    if (p) {
        RtlZeroMemory(p, 48);
        p[0] = MSG_FLOW_RING_DELETE;
        p[1] = 0;                              /* ifidx */
        *(USHORT UNALIGNED *)(p + 8) = 2;      /* flow_ring_id: the first flowring */
        *(USHORT UNALIGNED *)(p + 10) = 0;     /* reason */
        H2dCommit(d, r);
    }
    KeReleaseSpinLock(&d->CtrlLock, irql);
    if (p && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER to;
        to.QuadPart = -5000000LL; /* 500 ms */
        if (KeWaitForSingleObject(&d->FlowEvent, Executive, KernelMode, FALSE, &to) == STATUS_TIMEOUT)
            WlLog(d, "flowring delete: no answer in 500 ms");
    }
    d->FlowCreated = FALSE;
}

NTSTATUS WlFlowCreate(PWL_DEV d, const UCHAR *da)
{
    KIRQL irql;
    NTSTATUS st = STATUS_DEVICE_BUSY;
    WlFlowDelete(d);
    KeClearEvent(&d->FlowEvent);
    d->FlowUp = FALSE;
    d->Flow.W = d->Flow.R = 0;
    IdxWr(d, d->Flow.WIdx, 0);
    d->FlowId = 0;
    KeAcquireSpinLock(&d->CtrlLock, &irql);
    WL_RING *r = &d->Ring[RING_CTRL_SUBMIT];
    PUCHAR p = H2dSlot(d, r);
    if (p) {
        p[0] = MSG_FLOW_RING_CREATE;
        p[1] = 0; /* ifidx */
        RtlCopyMemory(p + 8, da, 6);
        RtlCopyMemory(p + 14, d->Mac, 6);
        p[20] = 0;                                   /* tid: fifo 0 = best effort (prio2fifo) */
        *(USHORT UNALIGNED *)(p + 22) = 2;           /* first flowring id */
        *(USHORT UNALIGNED *)(p + 28) = FLOW_ITEMS;  /* max_items */
        *(USHORT UNALIGNED *)(p + 30) = FLOW_ITEMSZ; /* len_item */
        *(ULONG UNALIGNED *)(p + 32) = d->Flow.Iova;
        H2dCommit(d, r);
        st = STATUS_SUCCESS;
    }
    KeReleaseSpinLock(&d->CtrlLock, irql);
    if (NT_SUCCESS(st) && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER to;
        to.QuadPart = -5000000LL; /* 500 ms: so the first EAPOL frame Windows sends finds the flowring up */
        if (KeWaitForSingleObject(&d->FlowEvent, Executive, KernelMode, FALSE, &to) == STATUS_TIMEOUT)
            WlLog(d, "flowring create: no answer in 500 ms");
    }
    return st;
}

NTSTATUS WlTx(PWL_DEV d, const UCHAR *frame, ULONG len, ULONG prio)
{
    KIRQL irql;
    if (!d->FlowUp || len < 14 || len > PKT_BUF_SZ)
        return STATUS_DEVICE_NOT_READY;
    KeAcquireSpinLock(&d->TxLock, &irql);
    ULONG k = N_TX_BUFS;
    for (ULONG i = 0; i < N_TX_BUFS; i++) {
        ULONG j = (d->TxNext + i) % N_TX_BUFS;
        if (!d->TxBusy[j]) {
            k = j;
            break;
        }
    }
    PUCHAR p = k < N_TX_BUFS ? H2dSlot(d, &d->Flow) : NULL;
    if (!p) {
        KeReleaseSpinLock(&d->TxLock, irql);
        InterlockedIncrement(&d->Stats[3]);
        return STATUS_DEVICE_BUSY;
    }
    d->TxBusy[k] = TRUE;
    d->TxInFlight++;
    d->TxNext = k + 1;
    PUCHAR buf = d->TxVa + k * PKT_BUF_SZ;
    RtlCopyMemory(buf, frame, len);
    p[0] = MSG_TX_POST;
    p[22] = (UCHAR)(0x01 | ((prio & 7) << 5)); /* msgbuf_tx_msghdr.flags: 802.3 frame, priority */
    *(ULONG UNALIGNED *)(p + 4) = PKTID_TX + k;
    RtlCopyMemory(p + 8, frame, 14);          /* txhdr */
    p[23] = 1;                                /* seg_cnt */
    *(ULONG UNALIGNED *)(p + 32) = d->TxIova + k * PKT_BUF_SZ + 14; /* data_buf_addr */
    *(USHORT UNALIGNED *)(p + 42) = (USHORT)(len - 14);             /* data_len */
    H2dCommit(d, &d->Flow);
    KeReleaseSpinLock(&d->TxLock, irql);
    InterlockedIncrement(&d->Stats[1]);
    return STATUS_SUCCESS;
}
