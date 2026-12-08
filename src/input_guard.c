// input_guard.c: blocks RDR2 mouse/keyboard/RawInput/XInput while menu is open
// and tracks relative mouse deltas during gameplay for camera-flick detection.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>
#include "hooks.h"
#include "input_guard.h"
#include "log.h"

static LONG user32Hooked;
static volatile LONG gMenuOpen;
static volatile LONG gFocused = 1;
static DWORD igTlsIdx = TLS_OUT_OF_INDEXES;

static CRITICAL_SECTION clipLock;
static LONG clipLockInit;
static POINT savedCursorPos;
static RECT lastGameClipRect;
static int hasGameClip;

static volatile LONG gMouseDx, gMouseDy;

static void *oGetRawInputDataPtr, *oGetRawInputBufferPtr;
static void *oGetAsyncKeyStatePtr, *oGetKeyStatePtr, *oGetKeyboardStatePtr;
static void *oGetCursorPosPtr, *oSetCursorPosPtr, *oClipCursorPtr;

static void ensure_sync(void) {
    if (InterlockedCompareExchange(&clipLockInit, 1, 0) == 0) {
        InitializeCriticalSection(&clipLock);
        igTlsIdx = TlsAlloc();
    }
}

static int is_suppressed(void) {
    if (!__atomic_load_n(&gMenuOpen, __ATOMIC_ACQUIRE)) return 0;
    if (igTlsIdx != TLS_OUT_OF_INDEXES && TlsGetValue(igTlsIdx) != NULL) return 0;
    return 1;
}

void input_guard_begin_mod_ui(void) {
    ensure_sync();
    if (igTlsIdx != TLS_OUT_OF_INDEXES) TlsSetValue(igTlsIdx, (void *)(uintptr_t)1);
}

void input_guard_end_mod_ui(void) {
    if (igTlsIdx != TLS_OUT_OF_INDEXES) TlsSetValue(igTlsIdx, NULL);
}

SHORT input_guard_real_async_key(int vkey) {
    if (oGetAsyncKeyStatePtr)
        return ((SHORT (WINAPI *)(int))(uintptr_t)oGetAsyncKeyStatePtr)(vkey);
    return GetAsyncKeyState(vkey);
}

SHORT input_guard_real_key_state(int vkey) {
    if (oGetKeyStatePtr)
        return ((SHORT (WINAPI *)(int))(uintptr_t)oGetKeyStatePtr)(vkey);
    return GetKeyState(vkey);
}

static void clip_apply(const RECT *r) {
    if (oClipCursorPtr) ((BOOL (WINAPI *)(const RECT *))(uintptr_t)oClipCursorPtr)(r);
    else ClipCursor(r);
}

void input_guard_set_open(int is_open) {
    ensure_sync();
    int prev = __atomic_exchange_n(&gMenuOpen, !!is_open, __ATOMIC_ACQ_REL);
    if (!!is_open == prev) return;

    if (is_open) {
        EnterCriticalSection(&clipLock);
        if (oGetCursorPosPtr) ((BOOL (WINAPI *)(LPPOINT))(uintptr_t)oGetCursorPosPtr)(&savedCursorPos);
        else GetCursorPos(&savedCursorPos);
        LeaveCriticalSection(&clipLock);
        clip_apply(NULL);
    } else if (__atomic_load_n(&gFocused, __ATOMIC_ACQUIRE)) {
        EnterCriticalSection(&clipLock);
        int restore = hasGameClip;
        RECT r = lastGameClipRect;
        LeaveCriticalSection(&clipLock);
        if (restore) clip_apply(&r);
    }
}

void input_guard_set_focus(int focused) {
    ensure_sync();
    __atomic_store_n(&gFocused, !!focused, __ATOMIC_RELEASE);
    if (!focused) {
        clip_apply(NULL);
    } else if (!__atomic_load_n(&gMenuOpen, __ATOMIC_ACQUIRE)) {
        EnterCriticalSection(&clipLock);
        int restore = hasGameClip;
        RECT r = lastGameClipRect;
        LeaveCriticalSection(&clipLock);
        if (restore) clip_apply(&r);
    }
}

void input_guard_consume_mouse_delta(int *dx, int *dy) {
    LONG x = InterlockedExchange(&gMouseDx, 0);
    LONG y = InterlockedExchange(&gMouseDy, 0);
    if (dx) *dx = (int)x;
    if (dy) *dy = (int)y;
}

static void process_raw_packet(RAWINPUT *raw, int suppress) {
    if (!raw) return;
    if (raw->header.dwType == RIM_TYPEMOUSE) {
        if (suppress) {
            raw->data.mouse.lLastX = 0;
            raw->data.mouse.lLastY = 0;
            raw->data.mouse.usButtonFlags = 0;
            raw->data.mouse.usButtonData = 0;
            raw->data.mouse.ulRawButtons = 0;
        } else if (!(raw->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
            if (raw->data.mouse.lLastX) InterlockedExchangeAdd(&gMouseDx, raw->data.mouse.lLastX);
            if (raw->data.mouse.lLastY) InterlockedExchangeAdd(&gMouseDy, raw->data.mouse.lLastY);
        }
    } else if (suppress && raw->header.dwType == RIM_TYPEKEYBOARD) {
        raw->data.keyboard.VKey = 0;
        raw->data.keyboard.MakeCode = 0;
        raw->data.keyboard.Flags = RI_KEY_BREAK;
        raw->data.keyboard.Message = WM_NULL;
    } else if (suppress && raw->header.dwType == RIM_TYPEHID) {
        size_t sz = (size_t)raw->data.hid.dwSizeHid * (size_t)raw->data.hid.dwCount;
        if (sz > 0 && sz <= 4096) memset(raw->data.hid.bRawData, 0, sz);
    }
}

static UINT WINAPI h_GetRawInputData(HRAWINPUT hRaw, UINT cmd, LPVOID pData, PUINT pcbSize, UINT cbHdr) {
    UINT r = ((UINT (WINAPI *)(HRAWINPUT, UINT, LPVOID, PUINT, UINT))(uintptr_t)oGetRawInputDataPtr)(
        hRaw, cmd, pData, pcbSize, cbHdr);
    if (r == (UINT)-1 || !pData || cmd != RID_INPUT || r < sizeof(RAWINPUTHEADER)) return r;
    process_raw_packet((RAWINPUT *)pData, is_suppressed());
    return r;
}

static UINT WINAPI h_GetRawInputBuffer(PRAWINPUT pData, PUINT pcbSize, UINT cbHdr) {
    UINT count = ((UINT (WINAPI *)(PRAWINPUT, PUINT, UINT))(uintptr_t)oGetRawInputBufferPtr)(pData, pcbSize, cbHdr);
    if (count == (UINT)-1 || count == 0 || !pData) return count;
    int suppress = is_suppressed();
    BYTE *cur = (BYTE *)pData;
    for (UINT i = 0; i < count; i++) {
        RAWINPUT *pkt = (RAWINPUT *)cur;
        if (pkt->header.dwSize < sizeof(RAWINPUTHEADER)) break;
        process_raw_packet(pkt, suppress);
        DWORD step = (pkt->header.dwSize + 7u) & ~7u;
        cur += step;
    }
    return suppress ? 0u : count;
}

static SHORT WINAPI h_GetAsyncKeyState(int vkey) {
    if (is_suppressed()) return 0;
    return ((SHORT (WINAPI *)(int))(uintptr_t)oGetAsyncKeyStatePtr)(vkey);
}

static SHORT WINAPI h_GetKeyState(int vkey) {
    if (is_suppressed()) return 0;
    return ((SHORT (WINAPI *)(int))(uintptr_t)oGetKeyStatePtr)(vkey);
}

static BOOL WINAPI h_GetKeyboardState(PBYTE lpKeyState) {
    BOOL ok = ((BOOL (WINAPI *)(PBYTE))(uintptr_t)oGetKeyboardStatePtr)(lpKeyState);
    if (ok && lpKeyState && is_suppressed()) memset(lpKeyState, 0, 256);
    return ok;
}

static BOOL WINAPI h_GetCursorPos(LPPOINT lpPoint) {
    if (lpPoint && is_suppressed()) {
        EnterCriticalSection(&clipLock);
        *lpPoint = savedCursorPos;
        LeaveCriticalSection(&clipLock);
        return TRUE;
    }
    return ((BOOL (WINAPI *)(LPPOINT))(uintptr_t)oGetCursorPosPtr)(lpPoint);
}

static BOOL WINAPI h_SetCursorPos(int X, int Y) {
    if (is_suppressed()) return TRUE;
    return ((BOOL (WINAPI *)(int, int))(uintptr_t)oSetCursorPosPtr)(X, Y);
}

static BOOL WINAPI h_ClipCursor(const RECT *lpRect) {
    ensure_sync();
    EnterCriticalSection(&clipLock);
    if (lpRect) {
        lastGameClipRect = *lpRect;
        hasGameClip = 1;
    } else {
        hasGameClip = 0;
    }
    LeaveCriticalSection(&clipLock);

    if (is_suppressed() || !__atomic_load_n(&gFocused, __ATOMIC_ACQUIRE)) {
        return ((BOOL (WINAPI *)(const RECT *))(uintptr_t)oClipCursorPtr)(NULL);
    }
    return ((BOOL (WINAPI *)(const RECT *))(uintptr_t)oClipCursorPtr)(lpRect);
}

// Per-DLL XInput state hooks (handles named XInputGetState and ordinal 100 XInputGetStateEx).
#define XINPUT_SLOT(TAG) \
    static LONG xiHooked_##TAG; \
    static void *oXI_##TAG, *oXIE_##TAG; \
    static DWORD WINAPI h_XI_##TAG(DWORD idx, void *st) { \
        DWORD r = ((DWORD (WINAPI *)(DWORD, void *))(uintptr_t)oXI_##TAG)(idx, st); \
        if (r == ERROR_SUCCESS && st && is_suppressed()) memset((BYTE *)st + 4, 0, 12); \
        return r; \
    } \
    static DWORD WINAPI h_XIE_##TAG(DWORD idx, void *st) { \
        DWORD r = ((DWORD (WINAPI *)(DWORD, void *))(uintptr_t)oXIE_##TAG)(idx, st); \
        if (r == ERROR_SUCCESS && st && is_suppressed()) memset((BYTE *)st + 4, 0, 12); \
        return r; \
    } \
    static void hook_xinput_##TAG(HMODULE m, const char *label) { \
        if (!m || InterlockedCompareExchange(&xiHooked_##TAG, 1, 0) != 0) return; \
        const EatHookSpec specs[] = { \
            { "XInputGetState", 0, (void *)(uintptr_t)h_XI_##TAG, &oXI_##TAG }, \
            { NULL, 100, (void *)(uintptr_t)h_XIE_##TAG, &oXIE_##TAG } \
        }; \
        int n = eat_hook_batch(m, specs, 2); \
        HMODULE exe = GetModuleHandleW(NULL); \
        int iat = iat_redirect(exe, oXI_##TAG, (void *)(uintptr_t)h_XI_##TAG) \
                + iat_redirect(exe, oXIE_##TAG, (void *)(uintptr_t)h_XIE_##TAG); \
        L("INPUT hooked %s (%d EAT, +%d IAT)", label, n, iat); \
    }

XINPUT_SLOT(14)
XINPUT_SLOT(13)
XINPUT_SLOT(910)

static const wchar_t *base_w(const wchar_t *p) {
    const wchar_t *s = wcsrchr(p, L'\\');
    const wchar_t *s2 = wcsrchr(p, L'/');
    if (s2 && (!s || s2 > s)) s = s2;
    return s ? s + 1 : p;
}

void input_guard_on_module(HMODULE mod, const wchar_t *path) {
    if (!mod || !path) return;
    const wchar_t *b = base_w(path);
    if (!_wcsicmp(b, L"xinput1_4.dll")) hook_xinput_14(mod, "xinput1_4.dll");
    else if (!_wcsicmp(b, L"xinput1_3.dll")) hook_xinput_13(mod, "xinput1_3.dll");
    else if (!_wcsicmp(b, L"xinput9_1_0.dll")) hook_xinput_910(mod, "xinput9_1_0.dll");
}

void input_guard_install(void) {
    ensure_sync();
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32 && InterlockedCompareExchange(&user32Hooked, 1, 0) == 0) {
        const EatHookSpec specs[] = {
            { "GetRawInputData", 0, (void *)(uintptr_t)h_GetRawInputData, &oGetRawInputDataPtr },
            { "GetRawInputBuffer", 0, (void *)(uintptr_t)h_GetRawInputBuffer, &oGetRawInputBufferPtr },
            { "GetAsyncKeyState", 0, (void *)(uintptr_t)h_GetAsyncKeyState, &oGetAsyncKeyStatePtr },
            { "GetKeyState", 0, (void *)(uintptr_t)h_GetKeyState, &oGetKeyStatePtr },
            { "GetKeyboardState", 0, (void *)(uintptr_t)h_GetKeyboardState, &oGetKeyboardStatePtr },
            { "GetCursorPos", 0, (void *)(uintptr_t)h_GetCursorPos, &oGetCursorPosPtr },
            { "SetCursorPos", 0, (void *)(uintptr_t)h_SetCursorPos, &oSetCursorPosPtr },
            { "ClipCursor", 0, (void *)(uintptr_t)h_ClipCursor, &oClipCursorPtr }
        };
        int n = eat_hook_batch(u32, specs, sizeof specs / sizeof specs[0]);
        HMODULE exe = GetModuleHandleW(NULL);
        int iat = iat_redirect(exe, oGetRawInputDataPtr, (void *)(uintptr_t)h_GetRawInputData)
                + iat_redirect(exe, oGetRawInputBufferPtr, (void *)(uintptr_t)h_GetRawInputBuffer)
                + iat_redirect(exe, oGetAsyncKeyStatePtr, (void *)(uintptr_t)h_GetAsyncKeyState)
                + iat_redirect(exe, oGetKeyStatePtr, (void *)(uintptr_t)h_GetKeyState)
                + iat_redirect(exe, oGetKeyboardStatePtr, (void *)(uintptr_t)h_GetKeyboardState)
                + iat_redirect(exe, oGetCursorPosPtr, (void *)(uintptr_t)h_GetCursorPos)
                + iat_redirect(exe, oSetCursorPosPtr, (void *)(uintptr_t)h_SetCursorPos)
                + iat_redirect(exe, oClipCursorPtr, (void *)(uintptr_t)h_ClipCursor);
        L("INPUT hooked user32 (%d EAT, +%d IAT)", n, iat);
    }
    hook_xinput_14(GetModuleHandleW(L"xinput1_4.dll"), "xinput1_4.dll");
    hook_xinput_13(GetModuleHandleW(L"xinput1_3.dll"), "xinput1_3.dll");
    hook_xinput_910(GetModuleHandleW(L"xinput9_1_0.dll"), "xinput9_1_0.dll");
}
