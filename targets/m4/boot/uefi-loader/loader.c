/* SPDX-License-Identifier: MIT */
/*
 * UEFI loader for the Air's Windows runs (J715 / T8132).
 *
 * Mu has no storage driver, so Windows Boot Manager can only boot from the appended RAM disk.  This tiny EFI
 * application takes the place of \EFI\Microsoft\Boot\bootmgfw.efi on that RAM disk.  It
 *   1. asks the aura hypervisor (SMCCC vendor-hypervisor HVC, see hv_pvblk_hvc in hv_xhci.c) for host disk 0 -- the
 *      image file on the Mac that Windows later sees as a USB disk -- and publishes it as an EFI Block I/O device,
 *   2. lets Mu's partition and FAT drivers discover the partitions on it,
 *   3. starts \EFI\Microsoft\Boot\bootmgfw.efi from the first volume that has one.
 * Everything is RAM only on the Air; the disk lives on the Mac.
 */
#include <Uefi.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SimpleTextOut.h>

#define PV_BASE  0xC600A000ULL
#define PV_INFO  (PV_BASE + 0)
#define PV_READ  (PV_BASE + 1)
#define PV_WRITE (PV_BASE + 2)
#define PV_FLUSH (PV_BASE + 3)
#define PV_LOG   (PV_BASE + 4)
#define PV_KEYS  (PV_BASE + 5) /* x1 = 1: reset; -> x1 bit 0 Command held now, bit 1 Command seen since the reset */
#define PV_RECOVERY (PV_BASE + 6) /* aura presses F8 for Windows Boot Manager for a few seconds */

#define BOOT_PATH L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi"

void *memcpy(void *d, const void *s, UINTN n)
{
    UINT8 *dd = d;
    const UINT8 *ss = s;
    while (n--)
        *dd++ = *ss++;
    return d;
}

void *memset(void *d, int c, UINTN n)
{
    UINT8 *dd = d;
    while (n--)
        *dd++ = (UINT8)c;
    return d;
}

int memcmp(const void *a, const void *b, UINTN n)
{
    const UINT8 *x = a, *y = b;
    for (; n; n--, x++, y++)
        if (*x != *y)
            return *x - *y;
    return 0;
}

static UINT64 hvc(UINT64 fn, UINT64 a1, UINT64 a2, UINT64 a3, UINT64 *o1, UINT64 *o2)
{
    register UINT64 x0 __asm__("x0") = fn;
    register UINT64 x1 __asm__("x1") = a1;
    register UINT64 x2 __asm__("x2") = a2;
    register UINT64 x3 __asm__("x3") = a3;
    __asm__ volatile("hvc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17",
                       "memory");
    if (o1)
        *o1 = x1;
    if (o2)
        *o2 = x2;
    return x0;
}

static EFI_SYSTEM_TABLE *ST;
static EFI_BOOT_SERVICES *BS;

/* ---- logging: the host console (via the hypervisor) and the firmware console ---- */
static char logbuf[160];

static void log_str(const char *s)
{
    UINTN i = 0;
    while (s[i] && i < sizeof(logbuf) - 1) {
        logbuf[i] = s[i];
        i++;
    }
    logbuf[i] = 0;
    hvc(PV_LOG, (UINT64)(UINTN)logbuf, 0, 0, NULL, NULL);
}

static void log_hex(const char *label, UINT64 v)
{
    static const char dig[] = "0123456789abcdef";
    char tmp[160];
    UINTN n = 0;
    while (label[n] && n < 100) {
        tmp[n] = label[n];
        n++;
    }
    tmp[n++] = ' ';
    tmp[n++] = '0';
    tmp[n++] = 'x';
    int started = 0;
    for (int sh = 60; sh >= 0; sh -= 4) {
        int d = (v >> sh) & 15;
        if (d || started || sh == 0) {
            tmp[n++] = dig[d];
            started = 1;
        }
    }
    tmp[n] = 0;
    log_str(tmp);
}

static void say(const CHAR16 *s)
{
    if (ST && ST->ConOut)
        ST->ConOut->OutputString(ST->ConOut, (CHAR16 *)s);
}

/* ---- the disk as an EFI Block I/O device ---- */
static UINT64 g_blocks;
static EFI_BLOCK_IO_MEDIA g_media;
static EFI_BLOCK_IO_PROTOCOL g_bio;

#pragma pack(1)
typedef struct {
    EFI_DEVICE_PATH_PROTOCOL hdr;
    EFI_GUID guid;
} VENDOR_NODE;
typedef struct {
    VENDOR_NODE vendor;
    EFI_DEVICE_PATH_PROTOCOL end;
} DISK_DP;
#pragma pack()

static DISK_DP g_dp = {
    {{HARDWARE_DEVICE_PATH, HW_VENDOR_DP, {sizeof(VENDOR_NODE), 0}},
     {0x6e746173, 0x6950, 0x7642, {0x42, 0x6c, 0x6b, 0x44, 0x69, 0x73, 0x6b, 0x30}}},
    {END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, {sizeof(EFI_DEVICE_PATH_PROTOCOL), 0}},
};

static EFI_GUID gBlockIoGuid = {0x964e5b21, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static EFI_GUID gDevicePathGuid = {0x09576e91, 0x6d3f, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static EFI_GUID gSfsGuid = {0x964e5b22, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static EFI_GUID gLoadedImageGuid = {0x5b1b31a1, 0x9562, 0x11d2, {0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};

static EFI_STATUS EFIAPI bio_reset(EFI_BLOCK_IO_PROTOCOL *This, BOOLEAN Extended)
{
    (void)This;
    (void)Extended;
    return EFI_SUCCESS;
}

static EFI_STATUS bio_xfer(BOOLEAN write, UINT32 MediaId, EFI_LBA Lba, UINTN Size, VOID *Buffer)
{
    if (MediaId != g_media.MediaId)
        return EFI_MEDIA_CHANGED;
    if (Size % 512)
        return EFI_BAD_BUFFER_SIZE;
    UINT64 n = Size / 512;
    if (!n)
        return EFI_SUCCESS;
    if (!Buffer)
        return EFI_INVALID_PARAMETER;
    if (Lba >= g_blocks || n > g_blocks - Lba)
        return EFI_INVALID_PARAMETER;
    UINT8 *p = Buffer;
    while (n) {
        UINT64 c = n > 2048 ? 2048 : n; /* 1 MiB per call */
        if (hvc(write ? PV_WRITE : PV_READ, Lba, c, (UINT64)(UINTN)p, NULL, NULL) != 0)
            return EFI_DEVICE_ERROR;
        Lba += c;
        p += c * 512;
        n -= c;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI bio_read(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN Size, VOID *Buffer)
{
    (void)This;
    return bio_xfer(0, MediaId, Lba, Size, Buffer);
}

static EFI_STATUS EFIAPI bio_write(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN Size, VOID *Buffer)
{
    (void)This;
    return bio_xfer(1, MediaId, Lba, Size, Buffer);
}

static EFI_STATUS EFIAPI bio_flush(EFI_BLOCK_IO_PROTOCOL *This)
{
    (void)This;
    return hvc(PV_FLUSH, 0, 0, 0, NULL, NULL) == 0 ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

/* ---- device path helpers ---- */
static UINTN dp_size(const EFI_DEVICE_PATH_PROTOCOL *dp)
{
    UINTN total = 0;
    for (;;) {
        UINTN len = dp->Length[0] | ((UINTN)dp->Length[1] << 8);
        total += len;
        if (dp->Type == END_DEVICE_PATH_TYPE && dp->SubType == END_ENTIRE_DEVICE_PATH_SUBTYPE)
            return total;
        if (len < 4)
            return total;
        dp = (const EFI_DEVICE_PATH_PROTOCOL *)((const UINT8 *)dp + len);
    }
}

static EFI_STATUS try_open(EFI_HANDLE h, const CHAR16 *path)
{
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
    EFI_FILE_PROTOCOL *root, *f;
    EFI_STATUS st = BS->HandleProtocol(h, &gSfsGuid, (VOID **)&fs);
    if (EFI_ERROR(st))
        return st;
    st = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(st))
        return st;
    st = root->Open(root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR(st))
        f->Close(f);
    root->Close(root);
    return st;
}

/* EFI System Partition type GUID C12A7328-F81F-11D2-BA4B-00A0C93EC93B as stored in a GPT entry */
static const UINT8 ESP_TYPE[16] = {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
                                   0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b};

/* GPT entries of the host disk, read once: part_lba[i] / part_esp[i] for the first PART_MAX entries */
#define PART_MAX 32
static UINT64 part_lba[PART_MAX];
static UINT8 part_esp[PART_MAX];
static UINTN part_n;

static void read_gpt(void)
{
    UINT8 *hdr = NULL, *ents = NULL;
    if (EFI_ERROR(BS->AllocatePool(EfiLoaderData, 512, (VOID **)&hdr)))
        return;
    if (bio_xfer(0, g_media.MediaId, 1, 512, hdr) != EFI_SUCCESS || memcmp(hdr, "EFI PART", 8) != 0)
        return;
    UINT64 elba = *(UINT64 *)(hdr + 72);
    UINT32 ecount = *(UINT32 *)(hdr + 80), esize = *(UINT32 *)(hdr + 84);
    if (!ecount || esize < 128 || esize > 4096 || ecount > 256)
        return;
    UINTN bytes = ((UINTN)ecount * esize + 511) & ~(UINTN)511;
    if (EFI_ERROR(BS->AllocatePool(EfiLoaderData, bytes, (VOID **)&ents)))
        return;
    if (bio_xfer(0, g_media.MediaId, elba, bytes, ents) != EFI_SUCCESS)
        return;
    for (UINT32 i = 0; i < ecount && part_n < PART_MAX; i++) {
        UINT8 *e = ents + (UINTN)i * esize;
        UINT64 first = *(UINT64 *)(e + 32);
        int used = 0;
        for (int k = 0; k < 16; k++)
            used |= e[k];
        if (!used || !first)
            continue;
        part_lba[part_n] = first;
        part_esp[part_n] = memcmp(e, ESP_TYPE, 16) == 0;
        part_n++;
    }
}

static int is_esp(UINT64 start_lba)
{
    for (UINTN i = 0; i < part_n; i++)
        if (part_lba[i] == start_lba)
            return part_esp[i];
    return 0;
}

/* The mode ("win" or "pe") comes from \EFI\aura\mode.txt on the loader's own volume; default "win". */
static int want_pe(EFI_HANDLE Image)
{
    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    EFI_FILE_PROTOCOL *root = NULL, *f = NULL;
    char buf[16] = {0};
    UINTN n = sizeof(buf) - 1;
    int pe = 0;
    if (EFI_ERROR(BS->HandleProtocol(Image, &gLoadedImageGuid, (VOID **)&li)) || !li || !li->DeviceHandle)
        return 0;
    if (EFI_ERROR(BS->HandleProtocol(li->DeviceHandle, &gSfsGuid, (VOID **)&fs)) ||
        EFI_ERROR(fs->OpenVolume(fs, &root)))
        return 0;
    if (!EFI_ERROR(root->Open(root, &f, L"\\EFI\\aura\\mode.txt", EFI_FILE_MODE_READ, 0))) {
        if (!EFI_ERROR(f->Read(f, &n, buf)))
            pe = n >= 2 && buf[0] == 'p' && buf[1] == 'e';
        f->Close(f);
    }
    root->Close(root);
    return pe;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE Image, EFI_SYSTEM_TABLE *SystemTable)
{
    ST = SystemTable;
    BS = SystemTable->BootServices;
    say(L"aura UEFI loader\r\n");
    log_str("start");

    UINT64 bytes = 0, block = 0;
    UINT64 r = hvc(PV_INFO, 0, 0, 0, &bytes, &block);
    if (r != 0 || block != 512 || !bytes) {
        log_hex("no host disk 0 (INFO returned)", r);
        say(L"loader: the hypervisor has no host disk 0\r\n");
        return EFI_NOT_FOUND;
    }
    g_blocks = bytes / 512;
    log_hex("disk bytes", bytes);

    g_media.MediaId = 1;
    g_media.RemovableMedia = FALSE;
    g_media.MediaPresent = TRUE;
    g_media.LogicalPartition = FALSE;
    g_media.ReadOnly = FALSE;
    g_media.WriteCaching = FALSE;
    g_media.BlockSize = 512;
    g_media.IoAlign = 0;
    g_media.LastBlock = g_blocks - 1;
    g_media.LowestAlignedLba = 0;
    g_media.LogicalBlocksPerPhysicalBlock = 1;
    g_bio.Revision = EFI_BLOCK_IO_PROTOCOL_REVISION2;
    g_bio.Media = &g_media;
    g_bio.Reset = bio_reset;
    g_bio.ReadBlocks = bio_read;
    g_bio.WriteBlocks = bio_write;
    g_bio.FlushBlocks = bio_flush;

    EFI_HANDLE disk = NULL;
    EFI_STATUS st = BS->InstallProtocolInterface(&disk, &gDevicePathGuid, EFI_NATIVE_INTERFACE, &g_dp);
    if (!EFI_ERROR(st))
        st = BS->InstallProtocolInterface(&disk, &gBlockIoGuid, EFI_NATIVE_INTERFACE, &g_bio);
    if (EFI_ERROR(st)) {
        log_hex("install Block I/O failed", st);
        return st;
    }
    log_str("block io installed");

    st = BS->ConnectController(disk, NULL, NULL, TRUE);
    log_hex("ConnectController", st);

    UINTN count = 0;
    EFI_HANDLE *handles = NULL;
    st = BS->LocateHandleBuffer(ByProtocol, &gSfsGuid, NULL, &count, &handles);
    if (EFI_ERROR(st)) {
        log_hex("no file system found", st);
        say(L"loader: no file system on the host disk\r\n");
        return st;
    }
    log_hex("file systems", count);

    read_gpt();
    log_hex("gpt partitions", part_n);
    int pe = want_pe(Image);
    log_str(pe ? "mode: pe (boot the WinPE partition)" : "mode: win (boot the Windows EFI System Partition)");

    /* Candidates: every volume of the host disk that has bootmgfw.efi.  In "win" mode an EFI System Partition wins,
     * in "pe" mode a non-ESP volume does; the other kind is the fallback. */
    EFI_HANDLE found = NULL, fallback = NULL;
    for (UINTN i = 0; i < count && !found; i++) {
        EFI_DEVICE_PATH_PROTOCOL *dp = NULL;
        if (EFI_ERROR(BS->HandleProtocol(handles[i], &gDevicePathGuid, (VOID **)&dp)) || !dp)
            continue;
        if (dp_size(dp) <= sizeof(VENDOR_NODE) + 4 || memcmp(dp, &g_dp, sizeof(VENDOR_NODE)) != 0)
            continue; /* a file system of another device (the RAM disk) */
        UINT64 start = 0;
        UINT32 pnum = 0;
        for (const UINT8 *q = (const UINT8 *)dp;;) {
            const EFI_DEVICE_PATH_PROTOCOL *nd = (const EFI_DEVICE_PATH_PROTOCOL *)q;
            UINTN len = nd->Length[0] | ((UINTN)nd->Length[1] << 8);
            if (nd->Type == END_DEVICE_PATH_TYPE || len < 4)
                break;
            if (nd->Type == MEDIA_DEVICE_PATH && nd->SubType == MEDIA_HARDDRIVE_DP && len >= sizeof(HARDDRIVE_DEVICE_PATH)) {
                const HARDDRIVE_DEVICE_PATH *hd = (const HARDDRIVE_DEVICE_PATH *)nd;
                start = hd->PartitionStart;
                pnum = hd->PartitionNumber;
            }
            q += len;
        }
        int esp = is_esp(start);
        EFI_STATUS o = try_open(handles[i], BOOT_PATH);
        log_hex(esp ? "ESP volume: partition" : "volume: partition", pnum);
        log_hex("   has bootmgfw.efi? (0 = yes)", o);
        if (EFI_ERROR(o))
            continue;
        if ((esp && !pe) || (!esp && pe))
            found = handles[i];
        else if (!fallback)
            fallback = handles[i];
    }
    if (!found && fallback) {
        log_str("no volume of the wanted kind; using the other one");
        found = fallback;
    }
    if (!found) {
        say(L"loader: no \\EFI\\Microsoft\\Boot\\bootmgfw.efi on the host disk\r\n");
        log_str("no bootmgfw.efi on the host disk");
        return EFI_NOT_FOUND;
    }

    EFI_DEVICE_PATH_PROTOCOL *vol = NULL;
    BS->HandleProtocol(found, &gDevicePathGuid, (VOID **)&vol);
    UINTN vsz = dp_size(vol) - 4; /* without the END node */
    UINTN plen = 0;
    while (BOOT_PATH[plen])
        plen++;
    UINTN fsz = 4 + (plen + 1) * 2;
    UINT8 *buf = NULL;
    st = BS->AllocatePool(EfiLoaderData, vsz + fsz + 4, (VOID **)&buf);
    if (EFI_ERROR(st))
        return st;
    memcpy(buf, vol, vsz);
    EFI_DEVICE_PATH_PROTOCOL *node = (EFI_DEVICE_PATH_PROTOCOL *)(buf + vsz);
    node->Type = MEDIA_DEVICE_PATH;
    node->SubType = MEDIA_FILEPATH_DP;
    node->Length[0] = (UINT8)fsz;
    node->Length[1] = (UINT8)(fsz >> 8);
    memcpy((UINT8 *)node + 4, BOOT_PATH, (plen + 1) * 2);
    EFI_DEVICE_PATH_PROTOCOL *end = (EFI_DEVICE_PATH_PROTOCOL *)((UINT8 *)node + fsz);
    end->Type = END_DEVICE_PATH_TYPE;
    end->SubType = END_ENTIRE_DEVICE_PATH_SUBTYPE;
    end->Length[0] = 4;
    end->Length[1] = 0;

    EFI_HANDLE child = NULL;
    st = BS->LoadImage(FALSE, Image, (EFI_DEVICE_PATH_PROTOCOL *)buf, NULL, 0, &child);
    if (EFI_ERROR(st)) {
        log_hex("LoadImage failed", st);
        say(L"loader: LoadImage of the host disk's bootmgfw.efi failed\r\n");
        return st;
    }
    /*
     * "Hold Command for recovery options": aura watches the Air's own keyboard (EL2 sees every report, modifier-only
     * ones too, which UEFI's console would not hand us). With Command held or pressed in this window, aura then
     * presses F8 for Windows Boot Manager, which opens its Advanced Boot Options (Repair your computer, Safe Mode,
     * ...) -- with the boot entry's bootmenupolicy set to legacy.
     */
    UINT64 keys = 0;
    hvc(PV_KEYS, 1, 0, 0, &keys, NULL);
    say(L"\r\n    Hold Command for Windows recovery options\r\n\r\n");
    for (int i = 0; i < 20 && !(keys & 3); i++) {
        BS->Stall(100000);
        hvc(PV_KEYS, 0, 0, 0, &keys, NULL);
    }
    if (keys & 3) {
        log_str("Command held: recovery options");
        say(L"    Opening Windows recovery options...\r\n");
        hvc(PV_RECOVERY, 0, 0, 0, NULL, NULL);
    }
    log_str("starting the host disk's bootmgfw.efi");
    say(L"loader: starting Windows Boot Manager from the host disk\r\n");
    UINTN exit_size = 0;
    CHAR16 *exit_data = NULL;
    st = BS->StartImage(child, &exit_size, &exit_data);
    log_hex("bootmgfw.efi returned", st);
    return st;
}
