// SPDX-License-Identifier: MIT
//
// makecat16: make a driver package catalog on Windows with Windows' own catalog functions
// (wintrust.dll CryptCATCDF*, which Microsoft's makecat.exe is a front end to). Windows has no
// makecat or inf2cat inbox, and nothing on the Mac creates catalogs.
//
//   makecat16 DIR NAME.cat FILE...
//
// writes DIR\NAME.cdf and DIR\NAME.cat. Each FILE (a name in DIR) becomes a member tagged by its
// SHA-256 hash, with the OSAttr attribute inf2cat writes (2:10.0, any Windows 10 or later). The
// catalog is unsigned: sign it afterwards (Set-AuthenticodeSignature, or osslsigncode on the Mac).
#include <windows.h>
#include <mscat.h>
#include <stdio.h>
#include <wchar.h>

static int g_errors;

static void WINAPI cdf_error(DWORD area, DWORD local, WCHAR *line)
{
    fwprintf(stderr, L"makecat16: CDF error area %lu, code %lu, at: %ls\n", area, local, line ? line : L"");
    g_errors++;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 4) {
        fwprintf(stderr, L"usage: makecat16 DIR NAME.cat FILE...\n");
        return 2;
    }
    const wchar_t *dir = argv[1], *cat = argv[2];
    wchar_t cdf[MAX_PATH];
    _snwprintf(cdf, MAX_PATH, L"%ls\\%ls.cdf", dir, cat);
    // Plain text: CryptCATCDFOpen does not find the header's tags in a UTF-16 CDF (session 33).
    FILE *f = _wfopen(cdf, L"w");
    if (!f) {
        fwprintf(stderr, L"makecat16: cannot write %ls\n", cdf);
        return 3;
    }
    fprintf(f, "[CatalogHeader]\n");
    fprintf(f, "Name=%ls\n", cat);
    fprintf(f, "ResultDir=%ls\n", dir);
    fprintf(f, "PublicVersion=0x0000001\n");
    fprintf(f, "EncodingType=0x00010001\n");
    fprintf(f, "CatalogVersion=2\n");
    fprintf(f, "HashAlgorithms=SHA256\n");
    fprintf(f, "CATATTR1=0x10010001:OSAttr:2:10.0\n");
    fprintf(f, "[CatalogFiles]\n");
    for (int i = 3; i < argc; i++) {
        fprintf(f, "<hash>%ls=%ls\\%ls\n", argv[i], dir, argv[i]);
        fprintf(f, "<hash>%lsATTR1=0x10010001:OSAttr:2:10.0\n", argv[i]);
    }
    fclose(f);

    CRYPTCATCDF *c = CryptCATCDFOpen(cdf, cdf_error);
    if (!c) {
        fwprintf(stderr, L"makecat16: CryptCATCDFOpen(%ls) failed: %lu\n", cdf, GetLastError());
        return 4;
    }
    CRYPTCATMEMBER *member = NULL;
    LPWSTR tag = NULL;
    int members = 0;
    while ((tag = CryptCATCDFEnumMembersByCDFTagEx(c, tag, cdf_error, &member, TRUE, NULL)) != NULL)
        members++;
    if (!CryptCATCDFClose(c)) {
        fwprintf(stderr, L"makecat16: CryptCATCDFClose failed: %lu\n", GetLastError());
        return 5;
    }
    wprintf(L"makecat16: %ls\\%ls with %d member(s), %d error(s)\n", dir, cat, members, g_errors);
    return g_errors ? 6 : 0;
}
