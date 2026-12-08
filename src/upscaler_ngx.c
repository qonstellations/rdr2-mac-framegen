// upscaler_ngx.c: hooks CrossOver's nvngx.dll (DLSS) exports and native res callback.
#define WIN32_LEAN_AND_MEAN
#include "fg.h"
#include "config.h"
#include "hooks.h"
#include "log.h"
#include "slfg.h"
#include "upscaler.h"
#include <string.h>

#define NGX_FUNCS \
    X(Init) X(Init_Ext) X(Init_ProjectID) X(Shutdown) X(Shutdown1) \
    X(GetParameters) X(GetScratchBufferSize) X(CreateFeature) X(EvaluateFeature) \
    X(ReleaseFeature) X(GetFeatureRequirements) X(AllocateParameters) \
    X(GetCapabilityParameters) X(DestroyParameters)

enum {
#define X(n) F_##n,
    NGX_FUNCS
#undef X
    NF
};

static const char *fnames[] = {
#define X(n) "NVSDK_NGX_D3D12_" #n,
    NGX_FUNCS
#undef X
};

typedef intptr_t (*ngx_fn8)(intptr_t, intptr_t, intptr_t, intptr_t, intptr_t, intptr_t, intptr_t, intptr_t);
static void *origPtrs[NF];
static volatile LONG calls[NF];
static LONG hookedOnce;

#define DLSS_FLAG_MV_LOWRES      (1u << 1)
#define DLSS_FLAG_DEPTH_INVERTED (1u << 3)

static unsigned dlssHandle = ~0u, dlssFlags, renderW, renderH;
static void *dlssH;

void *ngx_fn_create(void) { return origPtrs[F_CreateFeature]; }
void *ngx_fn_eval(void) { return origPtrs[F_EvaluateFeature]; }
void *ngx_fn_alloc_params(void) { return origPtrs[F_AllocateParameters]; }
void *ngx_fn_release(void) { return origPtrs[F_ReleaseFeature]; }

static float pgetf(void *p, const char *k) {
    uint64_t v = 0;
    float f = 0.0f;
    if (pget(p, GET_FLOAT, k, &v) == NGX_OK) memcpy(&f, &v, 4);
    return f;
}

static unsigned pgetu(void *p, int slot, const char *k, unsigned dflt) {
    uint64_t v = 0;
    return pget(p, slot, k, &v) == NGX_OK && (unsigned)v ? (unsigned)v : dflt;
}

static void dump_params(void *p, int live) {
    static const char *res[] = { "Color", "Output", "Depth", "MotionVectors",
        "ExposureTexture", "TransparencyMask", "DLSS.Input.Bias.Current.Color.Mask" };
    static const char *uints[] = { "Width", "Height", "OutWidth", "OutHeight",
        "PerfQualityValue", "DLSS.Feature.Create.Flags", "Reset",
        "DLSS.Render.Subrect.Dimensions.Width", "DLSS.Render.Subrect.Dimensions.Height" };
    static const char *floats[] = { "Jitter.Offset.X", "Jitter.Offset.Y",
        "MV.Scale.X", "MV.Scale.Y", "Sharpness" };
    if (!p) { L("    params: NULL"); return; }
    uint64_t v = 0;
    for (unsigned i = 0; i < sizeof res / sizeof *res; i++) {
        if (pget(p, GET_D3D12RES, res[i], &v) != NGX_OK || !v) continue;
        if (!live || i >= 4) { L("    res   %-40s %p", res[i], (void *)v); continue; }
        D3D12_RESOURCE_DESC d = ID3D12Resource_GetDesc((ID3D12Resource *)v);
        L("    res   %-40s %p  %llux%u fmt=%u flags=0x%x", res[i], (void *)v,
          (unsigned long long)d.Width, d.Height, d.Format, d.Flags);
    }
    for (unsigned i = 0; i < sizeof uints / sizeof *uints; i++) {
        if (pget(p, GET_UINT, uints[i], &v) == NGX_OK)
            L("    uint  %-40s %u", uints[i], (unsigned)v);
    }
    for (unsigned i = 0; i < sizeof floats / sizeof *floats; i++) {
        if (pget(p, GET_FLOAT, floats[i], &v) == NGX_OK) {
            float f = 0.0f;
            memcpy(&f, &v, 4);
            L("    float %-40s %f", floats[i], f);
        }
    }
}

static void report_ngx(int f, intptr_t a, intptr_t b, intptr_t c, intptr_t d, intptr_t e, intptr_t r) {
    LONG n = InterlockedIncrement(&calls[f]);
    R("%s #%ld -> 0x%llx (%p %p %p %p)", fnames[f] + 16, n, (unsigned long long)r,
      (void *)a, (void *)b, (void *)c, (void *)d);
    int frequent = (f == F_EvaluateFeature || f == F_GetParameters || f == F_GetScratchBufferSize);
    if (frequent && n > 3) return;
    L("%s #%ld -> 0x%llx  thread=%lu", fnames[f], n, (unsigned long long)r, GetCurrentThreadId());
    switch (f) {
    case F_Init: case F_Init_Ext:
        L("    appId=%llu device=%p", (unsigned long long)a, (void *)c);
        break;
    case F_Init_ProjectID:
        L("    project=%s engine=%d device=%p", a ? (char *)a : "(null)", (int)b, (void *)e);
        break;
    case F_GetParameters: case F_AllocateParameters: case F_GetCapabilityParameters: {
        void *p = a ? *(void **)a : NULL;
        L("    params=%p", p);
        uint64_t v = 0;
        if (f == F_GetCapabilityParameters && p && r == NGX_OK) {
            static const char *caps[] = { "SuperSampling.Available", "FrameGeneration.Available" };
            for (int i = 0; i < 2; i++) {
                int ok = pget(p, GET_INT, caps[i], &v);
                L("    cap %-28s %s %d", caps[i], ok == NGX_OK ? "=" : "(get failed)", (int)v);
            }
        }
        break;
    }
    case F_CreateFeature:
        L("    cmdlist=%p feature=%d handle=%u", (void *)a, (int)b,
          d && *(void **)d ? **(unsigned **)d : 0);
        dump_params((void *)c, 0);
        break;
    case F_EvaluateFeature:
        L("    cmdlist=%p handle=%u", (void *)a, b ? *(unsigned *)b : 0);
        dump_params((void *)c, 1);
        break;
    case F_ReleaseFeature:
        L("    handle=%u", a ? *(unsigned *)a : 0);
        break;
    default:
        break;
    }
}

static intptr_t (*optimalOrig)(void *);
static intptr_t h_optimal(void *p) {
    intptr_t r = optimalOrig(p);
    unsigned w = pgetu(p, GET_UINT, "Width", 0), h = pgetu(p, GET_UINT, "Height", 0);
    if (!__atomic_load_n(&fgset.native, __ATOMIC_ACQUIRE) || !w || !h) return r;
    static const char *keys[][2] = {
        { "OutWidth", "OutHeight" },
        { "DLSS.Get.Dynamic.Max.Render.Width", "DLSS.Get.Dynamic.Max.Render.Height" },
        { "DLSS.Get.Dynamic.Min.Render.Width", "DLSS.Get.Dynamic.Min.Render.Height" }
    };
    for (int i = 0; i < 3; i++) {
        pset_uint(p, keys[i][0], w);
        pset_uint(p, keys[i][1], h);
    }
    static LONG once;
    if (!InterlockedExchange(&once, 1)) L("NATIVE rendering at %ux%u (was 0x%llx)", w, h, (long long)r);
    return NGX_OK;
}

static void wrap_optimal(void *p) {
    uint64_t v = 0;
    if (!p || pget(p, GET_VOIDP, "DLSSOptimalSettingsCallback", &v) != NGX_OK || !v) return;
    void *fn = (void *)(uintptr_t)v;
    if (fn == (void *)(uintptr_t)h_optimal) return;
    optimalOrig = (intptr_t (*)(void *))(uintptr_t)v;
    ((void (*)(void *, const char *, void *))PSLOT(p, SET_VOIDP))(
        p, "DLSSOptimalSettingsCallback", (void *)(uintptr_t)h_optimal);
}

static void fg_hook(int f, intptr_t a, intptr_t b, intptr_t c, intptr_t d, intptr_t e, intptr_t r) {
    if ((f == F_GetParameters || f == F_AllocateParameters || f == F_GetCapabilityParameters) && r == NGX_OK && a)
        wrap_optimal(*(void **)a);

    if (f == F_ReleaseFeature && a && (void *)a == dlssH) {
        if (slfg_active()) slfg_dlss_paused(1);
        L("FRAMEGEN DLSS released; pausing frame generation");
        dlssHandle = ~0u;
        dlssH = NULL;
        fallback_on_drop(1);
    }
    if (f == F_Shutdown || f == F_Shutdown1 || f == F_Init || f == F_Init_Ext || f == F_Init_ProjectID) {
        dlssHandle = ~0u;
        dlssH = NULL;
        fallback_on_drop(2);
    }
    if (r != NGX_OK) return;
    if ((f == F_Init || f == F_Init_Ext) && c && slfg_active()) slfg_set_device((void *)c);
    if (f == F_Init_ProjectID && e && slfg_active()) slfg_set_device((void *)e);
    if (!c) return;

    void *p = (void *)c;
    if (f == F_CreateFeature && b == 1 && d && *(void **)d) {
        if (slfg_active()) slfg_dlss_paused(0);
        dlssH = *(void **)d;
        dlssHandle = *(unsigned *)dlssH;
        dlssFlags = pgetu(p, GET_INT, "DLSS.Feature.Create.Flags", 0);
        renderW = pgetu(p, GET_UINT, "Width", 0);
        renderH = pgetu(p, GET_UINT, "Height", 0);
        L("FRAMEGEN sees DLSS handle=%u flags=0x%x render=%ux%u", dlssHandle, dlssFlags, renderW, renderH);
        return;
    }
    if (f != F_EvaluateFeature || !b || (void *)b != dlssH) return;

    uint64_t depth = 0, mvecs = 0;
    if (pget(p, GET_D3D12RES, "Depth", &depth) != NGX_OK || !depth ||
        pget(p, GET_D3D12RES, "MotionVectors", &mvecs) != NGX_OK || !mvecs)
        return;

    unsigned outW = pgetu(p, GET_UINT, "OutWidth", 0);
    unsigned outH = pgetu(p, GET_UINT, "OutHeight", 0);
    uint64_t out = 0;
    if ((!outW || !outH) && pget(p, GET_D3D12RES, "Output", &out) == NGX_OK && out) {
        D3D12_RESOURCE_DESC od = ID3D12Resource_GetDesc((ID3D12Resource *)out);
        outW = (unsigned)od.Width;
        outH = od.Height;
    }
    unsigned dw = pgetu(p, GET_UINT, "DLSS.Render.Subrect.Dimensions.Width", renderW);
    unsigned dh = pgetu(p, GET_UINT, "DLSS.Render.Subrect.Dimensions.Height", renderH);

    UpscalerFrame fr = {
        .cmdlist = (void *)a,
        .depth = (void *)(uintptr_t)depth,
        .mvecs = (void *)(uintptr_t)mvecs,
        .depthW = dw,
        .depthH = dh,
        .mvW = (dlssFlags & DLSS_FLAG_MV_LOWRES) ? dw : outW,
        .mvH = (dlssFlags & DLSS_FLAG_MV_LOWRES) ? dh : outH,
        .outW = outW,
        .outH = outH,
        .jitterX = pgetf(p, "Jitter.Offset.X"),
        .jitterY = pgetf(p, "Jitter.Offset.Y"),
        .mvScaleX = pgetf(p, "MV.Scale.X"),
        .mvScaleY = pgetf(p, "MV.Scale.Y"),
        .nearZ = 0.0f,
        .farZ = 0.0f,
        .fov = 0.0f,
        .depthInverted = !!(dlssFlags & DLSS_FLAG_DEPTH_INVERTED),
        .reset = (int)pgetu(p, GET_INT, "Reset", 0),
        .is_fsr2 = 0
    };

    if (slfg_active()) {
        slfg_on_frame(&fr);
    } else {
        fallback_on_frame(&fr);
    }
}

#define X(n) static intptr_t w_##n(intptr_t a, intptr_t b, intptr_t c, intptr_t d, \
                                   intptr_t e, intptr_t f, intptr_t g, intptr_t h) { \
    ngx_fn8 fn = (ngx_fn8)(uintptr_t)origPtrs[F_##n]; \
    intptr_t r = fn(a, b, c, d, e, f, g, h); \
    report_ngx(F_##n, a, b, c, d, e, r); \
    fg_hook(F_##n, a, b, c, d, e, r); \
    return r; \
}
NGX_FUNCS
#undef X

static void *wrappers[] = {
#define X(n) (void *)(uintptr_t)w_##n,
    NGX_FUNCS
#undef X
};

void upscaler_ngx_try_hook(HMODULE m) {
    if (!m || InterlockedCompareExchange(&hookedOnce, 1, 0) != 0) return;
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(m, path, MAX_PATH);
    L("nvngx.dll loaded at %p: %ls", (void *)m, path);

    EatHookSpec specs[NF];
    for (int f = 0; f < NF; f++) {
        specs[f] = (EatHookSpec){ fnames[f], 0, wrappers[f], &origPtrs[f] };
    }
    int hooked = eat_hook_batch(m, specs, NF);
    HMODULE exe = GetModuleHandleW(NULL);
    int iat = 0;
    for (int f = 0; f < NF; f++) {
        if (!origPtrs[f]) L("  export missing: %s", fnames[f]);
        else iat += iat_redirect(exe, origPtrs[f], wrappers[f]);
    }
    L("hooked %d/%d NGX D3D12 exports (+%d game import entries)", hooked, NF, iat);
}

void upscaler_ngx_log_stats(void) {
    L("--- NGX call totals after 3 minutes:");
    for (int f = 0; f < NF; f++) {
        if (calls[f]) L("    %-40s %ld", fnames[f], calls[f]);
    }
}
