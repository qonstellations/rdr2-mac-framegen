// dxgi_hooks.c: DXGI/D3D12 creation hooks and deferred LoadLibrary detection.
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wchar.h>
#include "hooks.h"
#include "hudless.h"
#include "log.h"
#include "slfg.h"
#include "upscaler.h"

enum { FAC_CREATESC = 10, FAC_CREATESC_HWND = 15, FAC_CREATESC_CORE = 16, FAC_CREATESC_COMP = 24 };

static wchar_t gDllDir[1024];
static void **facVt;
static void *oCreateSC, *oCreateSCHwnd, *oCreateSCCore, *oCreateSCComp;
static void *oCDFPtr, *oCDF1Ptr, *oCDF2Ptr, *oCreateDevPtr;
static void *oLoadLibA, *oLoadLibW, *oLoadLibExA, *oLoadLibExW;
static ModuleHookFn extraModCb;
static LONG dxgiHooked, d3dHooked;

static HRESULT STDMETHODCALLTYPE h_CreateSC(void *f, IUnknown *dev, void *desc, void **out) {
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, IUnknown *, void *, void **))(uintptr_t)oCreateSC)(f, dev, desc, out);
    if (SUCCEEDED(hr) && out && *out && !slfg_active()) fallback_hook_swapchain(*out, dev);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateSCHwnd(void *f, IUnknown *dev, HWND w, void *d, void *fd, void *o, void **out) {
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, IUnknown *, HWND, void *, void *, void *, void **))(uintptr_t)oCreateSCHwnd)(f, dev, w, d, fd, o, out);
    if (SUCCEEDED(hr) && out && *out && !slfg_active()) fallback_hook_swapchain(*out, dev);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateSCCore(void *f, IUnknown *dev, IUnknown *win, void *d, void *o, void **out) {
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, IUnknown *, IUnknown *, void *, void *, void **))(uintptr_t)oCreateSCCore)(f, dev, win, d, o, out);
    if (SUCCEEDED(hr) && out && *out && !slfg_active()) fallback_hook_swapchain(*out, dev);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateSCComp(void *f, IUnknown *dev, void *d, void *o, void **out) {
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, IUnknown *, void *, void *, void **))(uintptr_t)oCreateSCComp)(f, dev, d, o, out);
    if (SUCCEEDED(hr) && out && *out && !slfg_active()) fallback_hook_swapchain(*out, dev);
    return hr;
}

static void hook_factory(void *f) {
    void **vt = *(void ***)f;
    if (vt == facVt) return;
    if (facVt) { L("PRESENT another factory type (%p), not hooked", (void *)vt); return; }
    facVt = vt;
    patch_slot(vt, FAC_CREATESC, (void *)(uintptr_t)h_CreateSC, &oCreateSC);
    patch_slot(vt, FAC_CREATESC_HWND, (void *)(uintptr_t)h_CreateSCHwnd, &oCreateSCHwnd);
    patch_slot(vt, FAC_CREATESC_CORE, (void *)(uintptr_t)h_CreateSCCore, &oCreateSCCore);
    patch_slot(vt, FAC_CREATESC_COMP, (void *)(uintptr_t)h_CreateSCComp, &oCreateSCComp);
    L("PRESENT hooked DXGI factory %p", f);
}

static void on_factory(void **f) {
    void *orig = *f;
    if (slfg_startup(gDllDir)) *f = slfg_wrap_factory(*f);
    // Only hook native factory if Streamline did not return an upgraded proxy.
    if (*f == orig) hook_factory(*f);
}

static HRESULT WINAPI h_CDF(REFIID r, void **f) {
    HRESULT hr = ((HRESULT (WINAPI *)(REFIID, void **))(uintptr_t)oCDFPtr)(r, f);
    if (SUCCEEDED(hr) && f && *f) on_factory(f);
    return hr;
}
static HRESULT WINAPI h_CDF1(REFIID r, void **f) {
    HRESULT hr = ((HRESULT (WINAPI *)(REFIID, void **))(uintptr_t)oCDF1Ptr)(r, f);
    if (SUCCEEDED(hr) && f && *f) on_factory(f);
    return hr;
}
static HRESULT WINAPI h_CDF2(UINT fl, REFIID r, void **f) {
    HRESULT hr = ((HRESULT (WINAPI *)(UINT, REFIID, void **))(uintptr_t)oCDF2Ptr)(fl, r, f);
    if (SUCCEEDED(hr) && f && *f) on_factory(f);
    return hr;
}

static HRESULT WINAPI h_CreateDevice(IUnknown *adapter, D3D_FEATURE_LEVEL fl, REFIID r, void **dev) {
    HRESULT hr = ((HRESULT (WINAPI *)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **))(uintptr_t)oCreateDevPtr)(adapter, fl, r, dev);
    if (SUCCEEDED(hr) && dev && *dev) {
        hudless_device(*dev);
        if (slfg_startup(gDllDir)) slfg_set_device(*dev);
    }
    return hr;
}

static void hook_dxgi_mod(HMODULE m) {
    if (!m || InterlockedCompareExchange(&dxgiHooked, 1, 0) != 0) return;
    const EatHookSpec specs[] = {
        { "CreateDXGIFactory", 0, (void *)(uintptr_t)h_CDF, &oCDFPtr },
        { "CreateDXGIFactory1", 0, (void *)(uintptr_t)h_CDF1, &oCDF1Ptr },
        { "CreateDXGIFactory2", 0, (void *)(uintptr_t)h_CDF2, &oCDF2Ptr }
    };
    eat_hook_batch(m, specs, 3);
    HMODULE exe = GetModuleHandleW(NULL);
    int n = iat_redirect(exe, oCDFPtr, (void *)(uintptr_t)h_CDF)
          + iat_redirect(exe, oCDF1Ptr, (void *)(uintptr_t)h_CDF1)
          + iat_redirect(exe, oCDF2Ptr, (void *)(uintptr_t)h_CDF2);
    L("PRESENT hooked dxgi.dll exports %p %p %p (+%d game import entries)", oCDFPtr, oCDF1Ptr, oCDF2Ptr, n);
}

static void hook_d3d12_mod(HMODULE d3d) {
    if (!d3d || InterlockedCompareExchange(&d3dHooked, 1, 0) != 0) return;
    const EatHookSpec spec = { "D3D12CreateDevice", 0, (void *)(uintptr_t)h_CreateDevice, &oCreateDevPtr };
    if (eat_hook_batch(d3d, &spec, 1) && oCreateDevPtr) {
        int n = iat_redirect(GetModuleHandleW(NULL), oCreateDevPtr, (void *)(uintptr_t)h_CreateDevice);
        L("hooked D3D12CreateDevice (+%d game import entries)", n);
    }
}

static const wchar_t *base_w(const wchar_t *p) {
    const wchar_t *s = wcsrchr(p, L'\\');
    const wchar_t *s2 = wcsrchr(p, L'/');
    if (s2 && (!s || s2 > s)) s = s2;
    return s ? s + 1 : p;
}

void dxgi_hooks_set_module_cb(ModuleHookFn fn) {
    __atomic_store_n(&extraModCb, fn, __ATOMIC_RELEASE);
}

void dxgi_hooks_try_module(HMODULE mod, const wchar_t *name) {
    if (!mod || !name) return;
    const wchar_t *b = base_w(name);
    if (!_wcsicmp(b, L"nvngx.dll")) upscaler_ngx_try_hook(mod);
    else if (!_wcsicmp(b, L"ffx_fsr2_api_x64.dll")) upscaler_fsr2_try_hook(mod);
    else if (!_wcsicmp(b, L"dxgi.dll")) hook_dxgi_mod(mod);
    else if (!_wcsicmp(b, L"d3d12.dll")) hook_d3d12_mod(mod);
    ModuleHookFn cb = __atomic_load_n(&extraModCb, __ATOMIC_ACQUIRE);
    if (cb) cb(mod, name);
}

static void on_loaded_mod(HMODULE m) {
    if (!m) return;
    wchar_t path[MAX_PATH];
    if (GetModuleFileNameW(m, path, MAX_PATH)) dxgi_hooks_try_module(m, path);
}

static HMODULE WINAPI h_LoadLibA(LPCSTR name) {
    HMODULE m = ((HMODULE (WINAPI *)(LPCSTR))(uintptr_t)oLoadLibA)(name);
    on_loaded_mod(m);
    return m;
}

static HMODULE WINAPI h_LoadLibW(LPCWSTR name) {
    HMODULE m = ((HMODULE (WINAPI *)(LPCWSTR))(uintptr_t)oLoadLibW)(name);
    on_loaded_mod(m);
    return m;
}

static HMODULE WINAPI h_LoadLibExA(LPCSTR name, HANDLE hFile, DWORD flags) {
    HMODULE m = ((HMODULE (WINAPI *)(LPCSTR, HANDLE, DWORD))(uintptr_t)oLoadLibExA)(name, hFile, flags);
    on_loaded_mod(m);
    return m;
}

static HMODULE WINAPI h_LoadLibExW(LPCWSTR name, HANDLE hFile, DWORD flags) {
    HMODULE m = ((HMODULE (WINAPI *)(LPCWSTR, HANDLE, DWORD))(uintptr_t)oLoadLibExW)(name, hFile, flags);
    on_loaded_mod(m);
    return m;
}

static void hook_loadlib_iat(HMODULE exe, HMODULE k32) {
    if (!exe || !k32) return;
    void *pA = (void *)(uintptr_t)GetProcAddress(k32, "LoadLibraryA");
    void *pW = (void *)(uintptr_t)GetProcAddress(k32, "LoadLibraryW");
    void *pEA = (void *)(uintptr_t)GetProcAddress(k32, "LoadLibraryExA");
    void *pEW = (void *)(uintptr_t)GetProcAddress(k32, "LoadLibraryExW");
    if (pA && !oLoadLibA) oLoadLibA = pA;
    if (pW && !oLoadLibW) oLoadLibW = pW;
    if (pEA && !oLoadLibExA) oLoadLibExA = pEA;
    if (pEW && !oLoadLibExW) oLoadLibExW = pEW;
    iat_redirect(exe, pA, (void *)(uintptr_t)h_LoadLibA);
    iat_redirect(exe, pW, (void *)(uintptr_t)h_LoadLibW);
    iat_redirect(exe, pEA, (void *)(uintptr_t)h_LoadLibExA);
    iat_redirect(exe, pEW, (void *)(uintptr_t)h_LoadLibExW);
}

void dxgi_hooks_init(const wchar_t *dllDir) {
    if (dllDir) {
        wcsncpy(gDllDir, dllDir, 1023);
        gDllDir[1023] = L'\0';
    }
    // Hook any already-loaded graphics/upscaler DLLs without forcing LoadLibrary inside DllMain.
    hook_dxgi_mod(GetModuleHandleW(L"dxgi.dll"));
    hook_d3d12_mod(GetModuleHandleW(L"d3d12.dll"));
    upscaler_ngx_try_hook(GetModuleHandleW(L"nvngx.dll"));
    upscaler_fsr2_try_hook(GetModuleHandleW(L"ffx_fsr2_api_x64.dll"));

    // Hook RDR2.exe's LoadLibrary* imports so dynamically loaded DLLs are caught immediately.
    HMODULE exe = GetModuleHandleW(NULL);
    hook_loadlib_iat(exe, GetModuleHandleW(L"kernel32.dll"));
    hook_loadlib_iat(exe, GetModuleHandleW(L"kernelbase.dll"));
}
