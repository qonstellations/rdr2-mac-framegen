// upscaler.h: normalized frame contract and subsystem hook entry points.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *cmdlist;
    void *depth;
    void *mvecs;
    uint32_t depthW, depthH;
    uint32_t mvW, mvH;
    uint32_t outW, outH;
    float jitterX, jitterY;
    float mvScaleX, mvScaleY;
    float nearZ, farZ, fov;  // 0.0f when unavailable (e.g. NGX)
    int depthInverted;
    int reset;
    int is_fsr2;
} UpscalerFrame;

void upscaler_ngx_try_hook(HMODULE mod);
void upscaler_ngx_log_stats(void);
void *ngx_fn_create(void);
void *ngx_fn_eval(void);
void *ngx_fn_alloc_params(void);
void *ngx_fn_release(void);

void upscaler_fsr2_try_hook(HMODULE mod);

typedef void (*ModuleHookFn)(HMODULE mod, const wchar_t *path);

void dxgi_hooks_init(const wchar_t *dllDir);
void dxgi_hooks_set_module_cb(ModuleHookFn fn);
void dxgi_hooks_try_module(HMODULE mod, const wchar_t *name);

void fallback_on_frame(const UpscalerFrame *f);
void fallback_on_drop(int dropMode);
long fallback_present(void *sc, unsigned sync, unsigned flags, const void *pp, int is1);
void fallback_hook_swapchain(void *sc, void *devQueue);

#ifdef __cplusplus
}
#endif
