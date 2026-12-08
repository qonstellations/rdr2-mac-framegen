#include "hooks.h"
#include <string.h>

static int valid_pe(BYTE *b, IMAGE_NT_HEADERS64 **nt_out) {
    if (!b) return 0;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)b;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x10000) return 0;
    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(b + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    if (nt_out) *nt_out = nt;
    return 1;
}

// Export RVAs are 32-bit, so thunks must sit within +2GB above the module.
// Allocates RW initially; caller writes stubs and flips to PAGE_EXECUTE_READ.
static uint8_t *alloc_above_rw(HMODULE m, size_t sz) {
    for (uintptr_t p = ((uintptr_t)m + 0x10000) & ~(uintptr_t)0xFFFF;
         p < (uintptr_t)m + 0x7FFF0000; p += 0x10000) {
        void *r = VirtualAlloc((void *)p, sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (r) return (uint8_t *)r;
    }
    return NULL;
}

static void emit_jmp_thunk(uint8_t *t, void *fn) {
    t[0] = 0xFF;
    t[1] = 0x25;
    memset(t + 2, 0, 4);  // jmp [rip+0]; dq fn
    memcpy(t + 6, &fn, 8);
}

static int find_export_slot(BYTE *b, const IMAGE_EXPORT_DIRECTORY *ex, const EatHookSpec *sp, DWORD *idx_out) {
    if (sp->name) {
        DWORD *names = (DWORD *)(b + ex->AddressOfNames);
        WORD *ords = (WORD *)(b + ex->AddressOfNameOrdinals);
        for (DWORD i = 0; i < ex->NumberOfNames; i++) {
            if (!strcmp((const char *)(b + names[i]), sp->name)) {
                if (ords[i] >= ex->NumberOfFunctions) return 0;
                *idx_out = ords[i];
                return 1;
            }
        }
        return 0;
    }
    if (sp->ordinal < ex->Base) return 0;
    DWORD idx = (DWORD)(sp->ordinal - ex->Base);
    if (idx >= ex->NumberOfFunctions) return 0;
    *idx_out = idx;
    return 1;
}

int eat_hook_batch(HMODULE m, const EatHookSpec *specs, size_t count) {
    if (!m || !specs || count == 0) return 0;
    if (count > 64) count = 64;
    BYTE *b = (BYTE *)m;
    IMAGE_NT_HEADERS64 *nt = NULL;
    if (!valid_pe(b, &nt)) return 0;

    IMAGE_DATA_DIRECTORY exDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!exDir.VirtualAddress || !exDir.Size) return 0;
    IMAGE_EXPORT_DIRECTORY *ex = (IMAGE_EXPORT_DIRECTORY *)(b + exDir.VirtualAddress);
    if (!ex->AddressOfFunctions) return 0;

    DWORD *funcs = (DWORD *)(b + ex->AddressOfFunctions);
    uint8_t *thunks = alloc_above_rw(m, count * 16);
    if (!thunks) return 0;

    DWORD matchedIdx[64];
    uint8_t *matchedThunk[64];
    size_t matched = 0;

    for (size_t k = 0; k < count; k++) {
        DWORD idx = 0;
        if (!find_export_slot(b, ex, &specs[k], &idx)) continue;
        DWORD rva = funcs[idx];
        if (!rva) continue;

        void *orig = NULL;
        if (rva >= exDir.VirtualAddress && rva < exDir.VirtualAddress + exDir.Size) {
            // Forwarded export points to an ASCII string; resolve real target via GetProcAddress.
            LPCSTR key = specs[k].name ? specs[k].name : (LPCSTR)(uintptr_t)specs[k].ordinal;
            orig = (void *)(uintptr_t)GetProcAddress(m, key);
            if (!orig) continue;
        } else {
            orig = b + rva;
        }

        if (specs[k].orig_out) *specs[k].orig_out = orig;
        uint8_t *t = thunks + k * 16;
        emit_jmp_thunk(t, specs[k].hook);
        matchedIdx[matched] = idx;
        matchedThunk[matched] = t;
        matched++;
    }

    if (matched == 0) {
        VirtualFree(thunks, 0, MEM_RELEASE);
        return 0;
    }

    DWORD old = 0;
    FlushInstructionCache(GetCurrentProcess(), thunks, count * 16);
    VirtualProtect(thunks, count * 16, PAGE_EXECUTE_READ, &old);

    for (size_t k = 0; k < matched; k++) {
        DWORD *slot = &funcs[matchedIdx[k]];
        VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old);
        *slot = (DWORD)(matchedThunk[k] - b);
        VirtualProtect(slot, sizeof *slot, old, &old);
    }
    return (int)matched;
}

int iat_redirect(HMODULE m, void *from, void *to) {
    if (!m || !from || !to) return 0;
    BYTE *b = (BYTE *)m;
    IMAGE_NT_HEADERS64 *nt = NULL;
    if (!valid_pe(b, &nt)) return 0;

    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;

    int n = 0;
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(b + dir.VirtualAddress); d->Name; d++) {
        if (!d->FirstThunk) continue;
        for (void **t = (void **)(b + d->FirstThunk); *t; t++) {
            if (*t != from) continue;
            DWORD old = 0;
            VirtualProtect(t, sizeof *t, PAGE_READWRITE, &old);
            *t = to;
            VirtualProtect(t, sizeof *t, old, &old);
            n++;
        }
    }
    return n;
}

void patch_slot(void **vt, int idx, void *fn, void **orig_out) {
    if (!vt || idx < 0 || !fn) return;
    DWORD old = 0;
    VirtualProtect(&vt[idx], sizeof(void *), PAGE_READWRITE, &old);
    if (orig_out) *orig_out = vt[idx];
    vt[idx] = fn;
    VirtualProtect(&vt[idx], sizeof(void *), old, &old);
}
