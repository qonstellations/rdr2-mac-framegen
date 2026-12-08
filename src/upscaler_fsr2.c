// upscaler_fsr2.c: hooks AMD ffx_fsr2_api_x64.dll (2.0 & 2.1+) and native res.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <math.h>
#include <stdint.h>
#include "config.h"
#include "hooks.h"
#include "log.h"
#include "slfg.h"
#include "upscaler.h"

typedef struct { int type, format; uint32_t width, height, depth, mips, flags; } FfxResDesc;
typedef struct { void *resource; FfxResDesc desc; int state; char isDepth; uint64_t descriptorData; } FfxRes20;
typedef struct { void *resource; uint16_t name[64]; FfxResDesc desc; int state; char isDepth; uint64_t descriptorData; } FfxRes21;

#define FFX_DISPATCH(R) struct { void *cmd; R color, depth, mvecs, exposure, reactive, tc, output; \
    float jitterX, jitterY, mvScaleX, mvScaleY; uint32_t renderW, renderH; char sharpen; float sharpness, \
    frameMs, preExposure; char reset; float nearZ, farZ, fov; }

typedef FFX_DISPATCH(FfxRes20) FfxDispatch20;
typedef FFX_DISPATCH(FfxRes21) FfxDispatch21;
typedef struct { uint32_t flags, maxRenderW, maxRenderH, displayW, displayH; } FfxCreateHead;

#define FSR2_DISPLAY_RES_MV (1u << 1)
#define FSR2_DEPTH_INVERTED (1u << 3)

typedef intptr_t (*fsr_create_fn)(void *, const FfxCreateHead *);
typedef intptr_t (*fsr_dispatch_fn)(void *, const void *);
typedef intptr_t (*fsr_destroy_fn)(void *);
typedef intptr_t (*fsr_res_fn)(uint32_t *, uint32_t *, uint32_t, uint32_t, int);
typedef float    (*fsr_ratio_fn)(int);

static void *oFsrCreatePtr, *oFsrDispatchPtr, *oFsrDestroyPtr, *oFsrRenderResPtr, *oFsrRatioPtr;
static uint32_t fsrFlags;
static int fsrLayout;  // 0 unknown, 20 or 21
static LONG hookedOnce;

static int fsr_fits(const FfxResDesc *c, uint32_t w, uint32_t h) {
    return w && h && w <= 16384u && h <= 16384u && c->width == w && c->height == h;
}

static intptr_t h_FsrCreate(void *ctx, const FfxCreateHead *d) {
    intptr_t r = ((fsr_create_fn)(uintptr_t)oFsrCreatePtr)(ctx, d);
    if (d) fsrFlags = d->flags;
    L("FSR2 context create -> %lld: flags=0x%x maxRender=%ux%u display=%ux%u",
      (long long)r, d ? d->flags : 0u,
      d ? d->maxRenderW : 0u, d ? d->maxRenderH : 0u,
      d ? d->displayW : 0u, d ? d->displayH : 0u);
    if (r == 0 && slfg_active()) slfg_dlss_paused(0);
    return r;
}

static intptr_t h_FsrDestroy(void *ctx) {
    L("FSR2 context destroy; pausing frame generation");
    if (slfg_active()) slfg_dlss_paused(1);
    return ((fsr_destroy_fn)(uintptr_t)oFsrDestroyPtr)(ctx);
}

static intptr_t h_FsrDispatch(void *ctx, const void *desc) {
    static LONG n;
    static float lastFov;
    static ULONGLONG lastFovLogMs;
    LONG k = InterlockedIncrement(&n);

    if (desc && !fsrLayout) {
        const FfxDispatch20 *a = (const FfxDispatch20 *)desc;
        const FfxDispatch21 *b = (const FfxDispatch21 *)desc;
        fsrLayout = fsr_fits(&b->color.desc, b->renderW, b->renderH) ? 21
                  : fsr_fits(&a->color.desc, a->renderW, a->renderH) ? 20 : 0;
        if (!fsrLayout && k <= 3) {
            L("FSR2 dispatch #%ld: layout not recognized (2.1+ render %ux%u color %ux%u; 2.0 render %ux%u color %ux%u)",
              k, b->renderW, b->renderH, b->color.desc.width, b->color.desc.height,
              a->renderW, a->renderH, a->color.desc.width, a->color.desc.height);
        }
        if (fsrLayout) L("FSR2 layout %s", fsrLayout == 21 ? "2.1+ (resources have names)" : "2.0");
    }

    if (fsrLayout && desc) {
        void *cmd = NULL, *depth = NULL, *mvecs = NULL;
        uint32_t rw = 0, rh = 0, dw = 0, dh = 0, mw = 0, mh = 0, ow = 0, oh = 0;
        float jx = 0.0f, jy = 0.0f, sx = 0.0f, sy = 0.0f, nz = 0.0f, fz = 0.0f, fov = 0.0f;
        int reset = 0;

#define FSR_READ(d) \
    cmd = (d)->cmd; depth = (d)->depth.resource; mvecs = (d)->mvecs.resource; \
    rw = (d)->renderW; rh = (d)->renderH; \
    dw = (d)->depth.desc.width; dh = (d)->depth.desc.height; \
    mw = (d)->mvecs.desc.width; mh = (d)->mvecs.desc.height; \
    ow = (d)->output.desc.width; oh = (d)->output.desc.height; \
    jx = (d)->jitterX; jy = (d)->jitterY; sx = (d)->mvScaleX; sy = (d)->mvScaleY; \
    reset = (d)->reset; nz = (d)->nearZ; fz = (d)->farZ; fov = (d)->fov

        if (fsrLayout == 21) {
            const FfxDispatch21 *d = (const FfxDispatch21 *)desc;
            FSR_READ(d);
        } else {
            const FfxDispatch20 *d = (const FfxDispatch20 *)desc;
            FSR_READ(d);
        }
#undef FSR_READ

        ULONGLONG now = GetTickCount64();
        if (k <= 5 || (isfinite(fov) && fabsf(fov - lastFov) > 0.02f && now - lastFovLogMs >= 1000)) {
            lastFov = fov;
            lastFovLogMs = now;
            L("FSR2 dispatch #%ld: cmd=%p render=%ux%u depth=%p %ux%u mv=%p %ux%u out=%ux%u jitter=%.3f,%.3f mvscale=%.1f,%.1f reset=%d flags=0x%x cam=(near=%.3f far=%.1f fov=%.4f)",
              k, cmd, rw, rh, depth, dw, dh, mvecs, mw, mh, ow, oh, jx, jy, sx, sy, reset, fsrFlags, nz, fz, fov);
        }

        if (slfg_active() && cmd && depth && mvecs) {
            unsigned mvw = (fsrFlags & FSR2_DISPLAY_RES_MV) ? ow : rw;
            unsigned mvh = (fsrFlags & FSR2_DISPLAY_RES_MV) ? oh : rh;
            UpscalerFrame fr = {
                .cmdlist = cmd,
                .depth = depth,
                .mvecs = mvecs,
                .depthW = rw,
                .depthH = rh,
                .mvW = mvw,
                .mvH = mvh,
                .outW = ow,
                .outH = oh,
                .jitterX = jx,
                .jitterY = jy,
                .mvScaleX = sx,
                .mvScaleY = sy,
                .nearZ = nz,
                .farZ = fz,
                .fov = fov,
                .depthInverted = !!(fsrFlags & FSR2_DEPTH_INVERTED),
                .reset = reset,
                .is_fsr2 = 1
            };
            slfg_on_frame(&fr);
        }
    }
    return ((fsr_dispatch_fn)(uintptr_t)oFsrDispatchPtr)(ctx, desc);
}

static intptr_t h_FsrRenderRes(uint32_t *rw, uint32_t *rh, uint32_t dw, uint32_t dh, int mode) {
    intptr_t r = ((fsr_res_fn)(uintptr_t)oFsrRenderResPtr)(rw, rh, dw, dh, mode);
    int nat = __atomic_load_n(&fgset.native, __ATOMIC_ACQUIRE);
    if (nat && rw && rh) { *rw = dw; *rh = dh; }
    L("FSR2 render size for mode %d at %ux%u -> %ux%u%s",
      mode, dw, dh, rw ? *rw : 0u, rh ? *rh : 0u, nat ? " (native)" : "");
    return r;
}

static float h_FsrRatio(int mode) {
    int nat = __atomic_load_n(&fgset.native, __ATOMIC_ACQUIRE);
    float f = nat ? 1.0f : ((fsr_ratio_fn)(uintptr_t)oFsrRatioPtr)(mode);
    L("FSR2 upscale ratio for mode %d -> %.2f%s", mode, f, nat ? " (native)" : "");
    return f;
}

void upscaler_fsr2_try_hook(HMODULE m) {
    if (!m || InterlockedCompareExchange(&hookedOnce, 1, 0) != 0) return;
    const EatHookSpec specs[] = {
        { "ffxFsr2ContextCreate", 0, (void *)(uintptr_t)h_FsrCreate, &oFsrCreatePtr },
        { "ffxFsr2ContextDispatch", 0, (void *)(uintptr_t)h_FsrDispatch, &oFsrDispatchPtr },
        { "ffxFsr2ContextDestroy", 0, (void *)(uintptr_t)h_FsrDestroy, &oFsrDestroyPtr },
        { "ffxFsr2GetRenderResolutionFromQualityMode", 0, (void *)(uintptr_t)h_FsrRenderRes, &oFsrRenderResPtr },
        { "ffxFsr2GetUpscaleRatioFromQualityMode", 0, (void *)(uintptr_t)h_FsrRatio, &oFsrRatioPtr }
    };
    eat_hook_batch(m, specs, sizeof specs / sizeof specs[0]);
    HMODULE exe = GetModuleHandleW(NULL);
    int n = iat_redirect(exe, oFsrCreatePtr, (void *)(uintptr_t)h_FsrCreate)
          + iat_redirect(exe, oFsrDispatchPtr, (void *)(uintptr_t)h_FsrDispatch)
          + iat_redirect(exe, oFsrDestroyPtr, (void *)(uintptr_t)h_FsrDestroy)
          + iat_redirect(exe, oFsrRenderResPtr, (void *)(uintptr_t)h_FsrRenderRes)
          + iat_redirect(exe, oFsrRatioPtr, (void *)(uintptr_t)h_FsrRatio);
    L("FSR2 hooked: create %p dispatch %p destroy %p renderres %p ratio %p (+%d game import entries)",
      oFsrCreatePtr, oFsrDispatchPtr, oFsrDestroyPtr, oFsrRenderResPtr, oFsrRatioPtr, n);
}
