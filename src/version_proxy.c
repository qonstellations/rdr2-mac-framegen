// version_proxy.c: passes all 17 version.dll exports straight to system32\version.dll.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>
#include "log.h"

#define VERSION_EXPORTS \
    V(GetFileVersionInfoA) V(GetFileVersionInfoByHandle) V(GetFileVersionInfoExA) \
    V(GetFileVersionInfoExW) V(GetFileVersionInfoSizeA) V(GetFileVersionInfoSizeExA) \
    V(GetFileVersionInfoSizeExW) V(GetFileVersionInfoSizeW) V(GetFileVersionInfoW) \
    V(VerFindFileA) V(VerFindFileW) V(VerInstallFileA) V(VerInstallFileW) \
    V(VerLanguageNameA) V(VerLanguageNameW) V(VerQueryValueA) V(VerQueryValueW)

#define V(n) #n,
static const char *vnames[] = { VERSION_EXPORTS };
#undef V
#define NV (sizeof vnames / sizeof *vnames)
FARPROC vreal[NV];

#define STUB(i, n) __asm__(".text\n.globl " #n "\n" #n ": jmp *vreal+8*" #i "(%rip)\n");
STUB(0, GetFileVersionInfoA)       STUB(1, GetFileVersionInfoByHandle)
STUB(2, GetFileVersionInfoExA)     STUB(3, GetFileVersionInfoExW)
STUB(4, GetFileVersionInfoSizeA)   STUB(5, GetFileVersionInfoSizeExA)
STUB(6, GetFileVersionInfoSizeExW) STUB(7, GetFileVersionInfoSizeW)
STUB(8, GetFileVersionInfoW)       STUB(9, VerFindFileA)
STUB(10, VerFindFileW)             STUB(11, VerInstallFileA)
STUB(12, VerInstallFileW)          STUB(13, VerLanguageNameA)
STUB(14, VerLanguageNameW)         STUB(15, VerQueryValueA)
STUB(16, VerQueryValueW)

void version_proxy_init(void) {
    wchar_t p[MAX_PATH];
    UINT n = GetSystemDirectoryW(p, MAX_PATH - 16);
    if (!n || n >= MAX_PATH - 16) {
        L("FATAL: GetSystemDirectoryW failed");
        return;
    }
    wcscat(p, L"\\version.dll");
    HMODULE m = LoadLibraryW(p);
    if (!m) {
        L("FATAL: could not load real version.dll (err %lu)", GetLastError());
        return;
    }
    for (unsigned i = 0; i < NV; i++) vreal[i] = GetProcAddress(m, vnames[i]);
}
