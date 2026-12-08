// hooks.h: W^X-safe PE EAT/ordinal/IAT/vtable hooking helpers.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;    // NULL to match by ordinal
    WORD ordinal;
    void *hook;
    void **orig_out;
} EatHookSpec;

int eat_hook_batch(HMODULE m, const EatHookSpec *specs, size_t count);
int iat_redirect(HMODULE m, void *from, void *to);
void patch_slot(void **vt, int idx, void *fn, void **orig_out);

#ifdef __cplusplus
}
#endif
