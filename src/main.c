// main.c: DllMain entry point and background module watcher.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <wchar.h>
#include "config.h"
#include "input_guard.h"
#include "log.h"
#include "menu.h"
#include "pure_dynamic_fg.h"
#include "slfg.h"
#include "upscaler.h"

void version_proxy_init(void);

static wchar_t gDir[1024];
static PureDynamicFg gDynFg;
static SRWLOCK dynLock = SRWLOCK_INIT;

static int auto_eval_cb(double rawIntervalMs, double sleepMs, int *outReason) {
    double nowMs = (double)GetTickCount64();
    int minFps = __atomic_load_n(&fgset.auto_min_fps, __ATOMIC_ACQUIRE);
    int maxFps = __atomic_load_n(&fgset.auto_max_fps, __ATOMIC_ACQUIRE);
    AcquireSRWLockExclusive(&dynLock);
    int allow = pure_dynamic_fg_step(&gDynFg, rawIntervalMs, sleepMs, minFps, maxFps, nowMs, outReason);
    ReleaseSRWLockExclusive(&dynLock);
    return allow;
}

static DWORD WINAPI watch_modules(void *unused) {
    (void)unused;
    static HMODULE seen[2048];
    DWORD nseen = 0;
    for (int tick = 0; tick < 1800; tick++) {
        if (tick == 90) upscaler_ngx_log_stats();
        HMODULE mods[2048];
        DWORD need = 0;
        if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) {
            DWORD total = need / (DWORD)sizeof(HMODULE);
            if (total > 2048) total = 2048;
            for (DWORD i = 0; i < total; i++) {
                DWORD j = 0;
                while (j < nseen && seen[j] != mods[i]) j++;
                if (j < nseen || nseen >= 2048) continue;
                seen[nseen++] = mods[i];
                wchar_t p[MAX_PATH];
                if (GetModuleFileNameW(mods[i], p, MAX_PATH)) {
                    dxgi_hooks_try_module(mods[i], p);
                    input_guard_on_module(mods[i], p);
                    L("module %p %ls", (void *)mods[i], p);
                }
            }
        }
        Sleep(2000);
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void *res) {
    (void)res;
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(h);

    wchar_t p[1024];
    DWORD n = GetModuleFileNameW(h, p, 1024);
    if (!n || n >= 1023) return TRUE;
    wchar_t *slash = wcsrchr(p, L'\\');
    wcsncpy(gDir, p, 1023);
    gDir[1023] = L'\0';
    wchar_t *dirSlash = wcsrchr(gDir, L'\\');
    if (dirSlash) *dirSlash = L'\0';

    if (slash) wcscpy(slash + 1, L"ngxlog.txt");
    else wcscpy(p, L"ngxlog.txt");
    log_init(p);

    char exe[MAX_PATH] = "(unknown)";
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    L("rdr2-mac-framegen v0.4 loaded into %s", exe);

    slfg_set_logger(slog);
    config_init(gDir);
    config_load();
    L("settings: fg_mode=%d native=%d hudfix=%d vsync_bypass=%d (framegen.ini; Ctrl+Shift+M in game)",
      fgset.fg_mode, fgset.native, fgset.hudfix, fgset.vsync_bypass);

    log_install_veh();
    version_proxy_init();
    dxgi_hooks_init(gDir);
    dxgi_hooks_set_module_cb(input_guard_on_module);
    input_guard_install();
    pure_dynamic_fg_init(&gDynFg);
    slfg_set_auto_eval_cb(auto_eval_cb);
    slfg_set_flick_cb(input_guard_consume_mouse_delta);
    menu_register();

    HANDLE th = CreateThread(NULL, 0, watch_modules, NULL, 0, NULL);
    if (th) CloseHandle(th);
    return TRUE;
}
