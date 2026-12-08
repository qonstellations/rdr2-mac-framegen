// slfg.cpp: frame generation through NVIDIA Streamline (sl.dlss_g + Reflex + PCL).
// Streamline owns presentation/pacing via proxy factory & swapchain; D3DMetal runs
// Apple's MetalFX frame interpolator underneath.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>
#include <sl_pcl.h>
#include <sl_matrix_helpers.h>
#include "config.h"
#include "hooks.h"
#include "hudless.h"
#include "pure_camera.h"
#include "pure_core.h"
#include "pure_dynamic_fg.h"
#include "slfg.h"

static void (*logf_)(const char *);
static void LOG(const char *fmt, ...) {
    if (!logf_) return;
    char b[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    logf_(b);
}

static int state;  // 0 = not tried, 1 = active, -1 = unavailable
static HMODULE slMod;
static decltype(&slInit) pInit;
static decltype(&slSetD3DDevice) pSetDevice;
static decltype(&slIsFeatureSupported) pSupported;
static decltype(&slUpgradeInterface) pUpgrade;
static decltype(&slGetNewFrameToken) pNewToken;
static decltype(&slSetConstants) pSetConstants;
static decltype(&slSetTagForFrame) pSetTag;
static decltype(&slGetFeatureFunction) pFeatureFn;
static PFun_slDLSSGSetOptions *pDLSSGSetOptions;
static PFun_slDLSSGGetState *pDLSSGGetState;
static PFun_slReflexSetOptions *pReflexSetOptions;
static PFun_slReflexSleep *pReflexSleep;
static PFun_slPCLSetMarker *pMarker;

static const sl::ViewportHandle viewport{0u};
static uint32_t frameIndex;
static int fgOn, wantOn = 1, supported = 1, curNumGen = 1;
static int autoDisabled, autoReason;
static LONG missed, presents, onAt;
static void *activeDevice;
static int probePhase, probePresCount, probeBaseCount;

static SRWLOCK logCacheLock = SRWLOCK_INIT;
static PureLogCache slLogCache;
static LONG logCacheInit;

static SRWLOCK fifoLock = SRWLOCK_INIT;
static PureFrameFifo tokenFifo;
static LONG fifoInit;

static SRWLOCK queueLock = SRWLOCK_INIT;
static SRWLOCK modeLock = SRWLOCK_INIT;
static ID3D12CommandQueue *gameQueue;
static void *gameSc;
static void *oPresent, *oPresent1, *oResize, *oResize1, *oFullscreen;

static SlfgOverlayFn overlayCb;
static SlfgFlickFn flickCb;
static SlfgAutoEvalFn autoEvalCb;

static LARGE_INTEGER qpf, lastEvalQpc, lastPresQpc;
static LONG qpfInit;
static double presFrameMs = 16.6, evalFrameMs = 33.3;

static void ensure_sl_sync(void) {
    if (InterlockedCompareExchange(&logCacheInit, 1, 0) == 0) pure_logcache_init(&slLogCache);
    if (InterlockedCompareExchange(&fifoInit, 1, 0) == 0) pure_fifo_init(&tokenFifo);
    if (InterlockedCompareExchange(&qpfInit, 1, 0) == 0) QueryPerformanceFrequency(&qpf);
}

// Streamline repeats missing CrossOver NVAPI warnings every frame (~80 MB/hr).
// Bounded 128-slot cache caps each distinct location to 3 prints and suppresses overflow.
static void on_sl_log(sl::LogType type, const char *msg) {
    if (type == sl::LogType::eInfo || !msg) return;
    ensure_sl_sync();
    const char *stripped = msg;
    uint32_t h = pure_logcache_hash(msg, &stripped);

    AcquireSRWLockExclusive(&logCacheLock);
    PureLogAction act = pure_logcache_record(&slLogCache, h);
    ReleaseSRWLockExclusive(&logCacheLock);

    const char *lvl = (type == sl::LogType::eError) ? "ERROR" : "warn";
    int len = (int)strcspn(stripped, "\r\n");
    if (act == PURE_LOG_PRINT) {
        LOG("SL %s: %.*s", lvl, len, stripped);
    } else if (act == PURE_LOG_PRINT_FINAL) {
        LOG("SL %s (3rd time, further repeats not logged): %.*s", lvl, len, stripped);
    } else if (act == PURE_LOG_OVERFLOW_ONCE) {
        LOG("SL log cache full (%u slots); suppressing uncached repeats", PURE_LOGCACHE_SLOTS);
    }
}

extern "C" void slfg_set_logger(void (*f)(const char *)) { logf_ = f; }
extern "C" void slfg_set_overlay_cb(SlfgOverlayFn fn) { __atomic_store_n(&overlayCb, fn, __ATOMIC_RELEASE); }
extern "C" void slfg_set_flick_cb(SlfgFlickFn fn) { __atomic_store_n(&flickCb, fn, __ATOMIC_RELEASE); }
extern "C" void slfg_set_auto_eval_cb(SlfgAutoEvalFn fn) { __atomic_store_n(&autoEvalCb, fn, __ATOMIC_RELEASE); }
extern "C" int  slfg_active(void) { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) == 1; }

extern "C" int slfg_startup(const wchar_t *dir) {
    if (state) return state == 1;
    ensure_sl_sync();
    state = -1;
    wchar_t path[1100];
    swprintf(path, 1100, L"%ls\\sl.interposer.dll", dir);
    HMODULE m = slMod = LoadLibraryW(path);
    if (!m) { LOG("STREAMLINE not found (%ls) - using built-in presenting", path); return 0; }
#define GET(var, name) var = (decltype(var))(uintptr_t)GetProcAddress(m, name)
    GET(pInit, "slInit"); GET(pSetDevice, "slSetD3DDevice"); GET(pSupported, "slIsFeatureSupported");
    GET(pUpgrade, "slUpgradeInterface"); GET(pNewToken, "slGetNewFrameToken");
    GET(pSetConstants, "slSetConstants"); GET(pSetTag, "slSetTagForFrame"); GET(pFeatureFn, "slGetFeatureFunction");
#undef GET
    if (!pInit || !pUpgrade || !pFeatureFn) { LOG("STREAMLINE: sl.interposer.dll is missing exports"); return 0; }

    static sl::Feature features[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };
    static const wchar_t *paths[1];
    static wchar_t dirCopy[1024];
    wcsncpy(dirCopy, dir, 1023);
    dirCopy[1023] = L'\0';
    paths[0] = dirCopy;
    sl::Preferences pref{};
    pref.logLevel = sl::LogLevel::eDefault;
    pref.pathsToPlugins = paths;
    pref.numPathsToPlugins = 1;
    pref.logMessageCallback = on_sl_log;
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking |
                 sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = 3;
    pref.renderAPI = sl::RenderAPI::eD3D12;
    pref.applicationId = 231313132;
    sl::Result r = pInit(pref, sl::kSDKVersion);
    if (r != sl::Result::eOk) { LOG("STREAMLINE slInit failed (%d)", (int)r); return 0; }

    LOG("STREAMLINE initialized");
    __atomic_store_n(&state, 1, __ATOMIC_RELEASE);
    return 1;
}

static void get_feature_functions(void) {
    void *f = nullptr;
    if (pFeatureFn(sl::kFeatureDLSS_G, "slDLSSGSetOptions", f) == sl::Result::eOk) pDLSSGSetOptions = (PFun_slDLSSGSetOptions *)f;
    if (pFeatureFn(sl::kFeatureDLSS_G, "slDLSSGGetState", f) == sl::Result::eOk) pDLSSGGetState = (PFun_slDLSSGGetState *)f;
    if (pFeatureFn(sl::kFeatureReflex, "slReflexSetOptions", f) == sl::Result::eOk) pReflexSetOptions = (PFun_slReflexSetOptions *)f;
    if (pFeatureFn(sl::kFeatureReflex, "slReflexSleep", f) == sl::Result::eOk) pReflexSleep = (PFun_slReflexSleep *)f;
    if (pFeatureFn(sl::kFeaturePCL, "slPCLSetMarker", f) == sl::Result::eOk) pMarker = (PFun_slPCLSetMarker *)f;
    LOG("STREAMLINE functions: DLSS-G options %p state %p, reflex %p/%p, markers %p",
        (void *)pDLSSGSetOptions, (void *)pDLSSGGetState,
        (void *)pReflexSetOptions, (void *)pReflexSleep, (void *)pMarker);
}

extern "C" void slfg_set_device(void *device) {
    if (state != 1 || !device || device == activeDevice) return;
    activeDevice = device;
    sl::Result r = pSetDevice(device);
    ID3D12Device *d = (ID3D12Device *)device;
    LUID luid = d->GetAdapterLuid();
    sl::AdapterInfo ai{};
    ai.deviceLUID = (uint8_t *)&luid;
    ai.deviceLUIDSizeInBytes = sizeof luid;
    sl::Result s = pSupported(sl::kFeatureDLSS_G, ai);
    LOG("STREAMLINE device %p set (%d); DLSS-G supported: %s (%d)",
        device, (int)r, s == sl::Result::eOk ? "YES" : "NO", (int)s);
    if (s != sl::Result::eOk) wantOn = supported = 0;
    else { supported = 1; wantOn = 1; }
    get_feature_functions();
    if (pReflexSetOptions) {
        sl::ReflexOptions ro{};
        ro.mode = sl::ReflexMode::eLowLatency;
        LOG("STREAMLINE reflex low-latency -> %d", (int)pReflexSetOptions(ro));
    }
}

static void set_mode_num(int on, int numGen) {
    AcquireSRWLockExclusive(&modeLock);
    if (pDLSSGSetOptions) {
        sl::DLSSGOptions o{};
        o.mode = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
        o.numFramesToGenerate = (uint32_t)(numGen > 0 ? numGen : 1);
        sl::Result r = pDLSSGSetOptions(viewport, o);
        if (on != fgOn || (on && numGen != curNumGen)) {
            LOG("STREAMLINE frame generation %s (gen=%d, %dx) -> %d",
                on ? "ON" : "OFF", numGen, numGen + 1, (int)r);
        }
        if (on && !fgOn) onAt = presents;
        __atomic_store_n(&fgOn, on, __ATOMIC_RELEASE);
        curNumGen = numGen;
    }
    ReleaseSRWLockExclusive(&modeLock);
}

static void set_mode(int on) {
    set_mode_num(on, probePhase > 0 && curNumGen > 0 ? curNumGen : 1);
}

static void drain_tokens_and_hudless(void) {
    AcquireSRWLockExclusive(&fifoLock);
    pure_fifo_drain(&tokenFifo);
    ReleaseSRWLockExclusive(&fifoLock);
    hudless_on_resize();
}

extern "C" void slfg_on_frame(const UpscalerFrame *f) {
    if (state != 1 || !f || !f->cmdlist || !f->depth || !f->mvecs) return;
    if (!f->depthW || !f->depthH || !f->mvW || !f->mvH || !f->outW || !f->outH) return;

    ensure_sl_sync();
    LARGE_INTEGER tBefore{};
    QueryPerformanceCounter(&tBefore);
    double intervalMs = lastEvalQpc.QuadPart
        ? (double)(tBefore.QuadPart - lastEvalQpc.QuadPart) * 1000.0 / (double)qpf.QuadPart
        : 0.0;
    lastEvalQpc = tBefore;

    uint32_t fid = (uint32_t)InterlockedIncrement((volatile LONG *)&frameIndex);
    sl::FrameToken *tok = nullptr;
    if (pNewToken(tok, &fid) != sl::Result::eOk || !tok) return;

    LARGE_INTEGER tSleepStart{}, tSleepEnd{};
    QueryPerformanceCounter(&tSleepStart);
    if (pReflexSleep) pReflexSleep(*tok);
    QueryPerformanceCounter(&tSleepEnd);
    double sleepMs = (double)(tSleepEnd.QuadPart - tSleepStart.QuadPart) * 1000.0 / (double)qpf.QuadPart;

    if (pMarker) {
        pMarker(sl::PCLMarker::eSimulationStart, *tok);
        pMarker(sl::PCLMarker::eSimulationEnd, *tok);
        pMarker(sl::PCLMarker::eRenderSubmitStart, *tok);
    }

    if (intervalMs > 0.0 && intervalMs < 250.0) {
        double workMs = intervalMs - sleepMs;
        if (workMs < 0.5) workMs = 0.5;
        evalFrameMs = evalFrameMs * 0.9 + workMs * 0.1;
    }

    SlfgAutoEvalFn autoFn = __atomic_load_n(&autoEvalCb, __ATOMIC_ACQUIRE);
    if (autoFn && intervalMs > 0.0) {
        int rsn = 0;
        int allow = autoFn(intervalMs, sleepMs, &rsn);
        __atomic_store_n(&autoDisabled, !allow, __ATOMIC_RELEASE);
        __atomic_store_n(&autoReason, rsn, __ATOMIC_RELEASE);
    }

    int flickReset = 0;
    SlfgFlickFn fcb = __atomic_load_n(&flickCb, __ATOMIC_ACQUIRE);
    if (fcb && __atomic_load_n(&fgset.flick_reset, __ATOMIC_ACQUIRE)) {
        int dx = 0, dy = 0;
        fcb(&dx, &dy);
        int thresh = __atomic_load_n(&fgset.flick_thresh, __ATOMIC_ACQUIRE);
        flickReset = pure_flick_should_reset(dx, dy, thresh);
    }

    FgSettings cfgSnap{};
    config_snapshot(&cfgSnap);
    PureCameraResult cam{};
    pure_camera_resolve(f->nearZ, f->farZ, f->fov, cfgSnap.dlss_fov,
                        f->outW, f->outH, f->depthInverted, &cam);

    sl::Constants c{};
    for (int i = 0; i < 4; i++) {
        c.cameraViewToClip[i] = sl::float4(cam.viewToClip[i][0], cam.viewToClip[i][1],
                                           cam.viewToClip[i][2], cam.viewToClip[i][3]);
        c.clipToCameraView[i] = sl::float4(cam.clipToView[i][0], cam.clipToView[i][1],
                                           cam.clipToView[i][2], cam.clipToView[i][3]);
    }
    sl::float4x4 id{};
    for (int i = 0; i < 4; i++) id[i] = sl::float4(i == 0, i == 1, i == 2, i == 3);
    c.clipToLensClip = id;
    c.clipToPrevClip = id;
    c.prevClipToClip = id;
    c.jitterOffset = { f->jitterX, f->jitterY };
    c.mvecScale = { f->mvW ? f->mvScaleX / (float)f->mvW : 1.0f, f->mvH ? f->mvScaleY / (float)f->mvH : 1.0f };
    c.cameraPinholeOffset = { 0, 0 };
    c.cameraPos = { 0, 0, 0 };
    c.cameraUp = { 0, 1, 0 };
    c.cameraRight = { 1, 0, 0 };
    c.cameraFwd = { 0, 0, 1 };
    c.cameraNear = cam.nearZ;
    c.cameraFar = cam.farZ;
    c.cameraFOV = cam.fovRad;
    c.cameraAspectRatio = cam.aspect;
    c.depthInverted = f->depthInverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    int fgNow = __atomic_load_n(&fgOn, __ATOMIC_ACQUIRE);
    c.reset = (f->reset || flickReset || !fgNow) ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    if (probePhase > 0) probeBaseCount++;

    sl::Result rc = pSetConstants(c, *tok, viewport);
    const uint32_t srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    sl::Resource rd(sl::ResourceType::eTex2d, f->depth, srv);
    sl::Resource rm(sl::ResourceType::eTex2d, f->mvecs, srv);
    sl::Extent ed{ 0, 0, f->depthW, f->depthH }, em{ 0, 0, f->mvW, f->mvH };
    sl::ResourceTag tags[] = {
        sl::ResourceTag(&rd, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &ed),
        sl::ResourceTag(&rm, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &em),
    };
    sl::Result rt = pSetTag(*tok, viewport, tags, 2, (sl::CommandBuffer *)f->cmdlist);

    PureFrameEntry entry{};
    entry.frame_id = fid;
    entry.token = (void *)tok;
    entry.cmdlist = f->cmdlist;
    entry.eval_qpc = (uint64_t)tBefore.QuadPart;
    entry.sleep_ms = sleepMs;

    AcquireSRWLockExclusive(&fifoLock);
    PureFrameEntry ev{};
    int evicted = pure_fifo_push(&tokenFifo, &entry, &ev);
    ReleaseSRWLockExclusive(&fifoLock);
    if (evicted) LOG("STREAMLINE token FIFO overflow; dropped frame %u", ev.frame_id);

    hudless_eval(f->cmdlist, fid, fgNow);
    telemetry_update_upscaler(f->is_fsr2 ? "FSR2" : "DLSS", f->depthW, f->depthH, f->outW, f->outH,
                              evalFrameMs > 0.0 ? (float)(1000.0 / evalFrameMs) : 0.0f);

    static int logged;
    if (logged++ < 3 || rc != sl::Result::eOk || rt != sl::Result::eOk) {
        if (logged < 20)
            LOG("STREAMLINE frame %u: constants -> %d, tags -> %d (depth %ux%u mv %ux%u out %ux%u)",
                fid, (int)rc, (int)rt, f->depthW, f->depthH, f->mvW, f->mvH, f->outW, f->outH);
    }
}

extern "C" void slfg_attach_hudless(uint32_t frame_id, void *hudless_tex) {
    if (!hudless_tex) return;
    AcquireSRWLockExclusive(&fifoLock);
    pure_fifo_attach_hudless(&tokenFifo, frame_id, hudless_tex);
    ReleaseSRWLockExclusive(&fifoLock);
}

static int hudless_tag(ID3D12Resource *t, sl::FrameToken *tok) {
    if (!t || !tok || !pSetTag) return 0;
    D3D12_RESOURCE_DESC d = t->GetDesc();
    const uint32_t srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    sl::Resource r(sl::ResourceType::eTex2d, t, srv);
    sl::Extent e{ 0, 0, (uint32_t)d.Width, d.Height };
    sl::ResourceTag tag(&r, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &e);
    sl::Result rt = pSetTag(*tok, viewport, &tag, 1, nullptr);
    static int logged;
    if (logged++ < 3 || rt != sl::Result::eOk) {
        if (logged < 20) LOG("HUDLESS %llux%u tag -> %d", (unsigned long long)d.Width, d.Height, (int)rt);
    }
    return rt == sl::Result::eOk;
}

static int before_present(IDXGISwapChain *sc, PureFrameEntry *outEntry) {
    unsigned scW = 0, scH = 0, scFmt = 0;
    IDXGISwapChain3 *sc3 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) {
        DXGI_SWAP_CHAIN_DESC1 sd{};
        if (SUCCEEDED(sc3->GetDesc1(&sd))) {
            scW = sd.Width;
            scH = sd.Height;
            scFmt = (unsigned)sd.Format;
        }
        ID3D12Resource *bb = nullptr;
        if (SUCCEEDED(sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb))) && bb) {
            hudless_present(bb);
            bb->Release();
        }
        sc3->Release();
    }

    ID3D12CommandQueue *q = nullptr;
    AcquireSRWLockShared(&queueLock);
    if (gameQueue) { gameQueue->AddRef(); q = gameQueue; }
    ReleaseSRWLockShared(&queueLock);
    hudless_flush_trace(q, scW, scH, scFmt);

    AcquireSRWLockExclusive(&fifoLock);
    int haveTok = pure_fifo_pop(&tokenFifo, outEntry);
    ReleaseSRWLockExclusive(&fifoLock);

    if (haveTok) missed = 0;
    else if (++missed >= 3 && fgOn) set_mode(0);

    int mode = __atomic_load_n(&fgset.fg_mode, __ATOMIC_ACQUIRE);
    if (mode == FG_MODE_OFF && probePhase > 0) {
        probePhase = 0;
        curNumGen = 1;
    }
    int autoOff = (mode == FG_MODE_AUTO) && __atomic_load_n(&autoDisabled, __ATOMIC_ACQUIRE);
    int shouldOn = wantOn && (mode != FG_MODE_OFF) && !autoOff && !missed;
    if (shouldOn && !fgOn) set_mode(1);
    else if (!shouldOn && fgOn) set_mode(0);

    // Opt-in 120-frame multi-frame capability probe (2 = 3x, 3 = 4x -> restore 1 = 2x).
    if (__atomic_load_n(&fgset.mfg_probe, __ATOMIC_ACQUIRE) && fgOn && pDLSSGSetOptions) {
        if (probePhase == 0) {
            probePhase = 1;
            probePresCount = 0;
            probeBaseCount = 0;
            set_mode_num(1, 2);
        } else if (++probePresCount >= 120) {
            sl::DLSSGState ps{};
            sl::Result gr = pDLSSGGetState ? pDLSSGGetState(viewport, ps, nullptr) : sl::Result::eErrorMissingInputParameter;
            LOG("MFG_PROBE step numFrames=%d (%dx): getState=%d status=0x%x baseFrames=%d presents=%d slPresented=%u",
                curNumGen, curNumGen + 1, (int)gr, (unsigned)ps.status,
                probeBaseCount, probePresCount, ps.numFramesActuallyPresented);
            if (probePhase == 1) {
                probePhase = 2;
                probePresCount = 0;
                probeBaseCount = 0;
                set_mode_num(1, 3);
            } else {
                probePhase = 0;
                set_mode_num(1, 1);
                __atomic_store_n(&fgset.mfg_probe, 0, __ATOMIC_RELEASE);
                config_save();
            }
        }
    }

    int hudTagged = 0;
    if (haveTok && outEntry->token) {
        sl::FrameToken *tok = (sl::FrameToken *)outEntry->token;
        if (pMarker) {
            pMarker(sl::PCLMarker::eRenderSubmitEnd, *tok);
            pMarker(sl::PCLMarker::ePresentStart, *tok);
        }
        if (fgOn && outEntry->hudless_tex)
            hudTagged = hudless_tag((ID3D12Resource *)outEntry->hudless_tex, tok);
    }

    // Always invoke overlay even when token FIFO is empty (pause/main menu/loading).
    SlfgOverlayFn ov = __atomic_load_n(&overlayCb, __ATOMIC_ACQUIRE);
    if (ov) ov(sc, q);
    if (q) q->Release();
    return haveTok && hudTagged ? 2 : haveTok;
}

static void after_present(const PureFrameEntry *fe, int tokStatus) {
    if (tokStatus && fe && fe->token && pMarker) {
        pMarker(sl::PCLMarker::ePresentEnd, *(sl::FrameToken *)fe->token);
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (lastPresQpc.QuadPart) {
        double ms = (double)(now.QuadPart - lastPresQpc.QuadPart) * 1000.0 / (double)qpf.QuadPart;
        if (ms > 0.1 && ms < 250.0) presFrameMs = presFrameMs * 0.9 + ms * 0.1;
    }
    lastPresQpc = now;

    LONG n = ++presents;
    static uint32_t lastStatus;
    static uint64_t lastVramMB;
    if (pDLSSGGetState && (n == onAt + 60 || n % 3600 == 0 || n % 120 == 0)) {
        sl::DLSSGState s{};
        if (pDLSSGGetState(viewport, s, nullptr) == sl::Result::eOk) {
            lastStatus = (uint32_t)s.status;
            lastVramMB = (uint64_t)(s.estimatedVRAMUsageInBytes >> 20);
            if (n == onAt + 60 || n % 3600 == 0) {
                LOG("STREAMLINE status after %ld presents: status=0x%x framesPresented=%u vsyncSupport=%d minSize=%u vram=%llu MB",
                    n, (unsigned)s.status, s.numFramesActuallyPresented, (int)s.bIsVsyncSupportAvailable,
                    s.minWidthOrHeight, (unsigned long long)lastVramMB);
            }
        }
    }
    int rsn = missed >= 3 ? 1 : __atomic_load_n(&autoReason, __ATOMIC_ACQUIRE);
    telemetry_update_present(presFrameMs > 0.0 ? (float)(1000.0 / presFrameMs) : 0.0f,
                             fgOn, rsn, tokStatus == 2, lastStatus, lastVramMB);
}

static HRESULT STDMETHODCALLTYPE h_Present(IDXGISwapChain *sc, UINT sync, UINT flags) {
    if ((void *)sc != gameSc || (flags & DXGI_PRESENT_TEST))
        return ((HRESULT (STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT))(uintptr_t)oPresent)(sc, sync, flags);
    PureFrameEntry fe{};
    int st = before_present(sc, &fe);
    if (fgOn && __atomic_load_n(&fgset.vsync_bypass, __ATOMIC_ACQUIRE)) sync = 0;
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT))(uintptr_t)oPresent)(sc, sync, flags);
    after_present(&fe, st);
    return hr;
}

static HRESULT STDMETHODCALLTYPE h_Present1(IDXGISwapChain1 *sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *pp) {
    if ((void *)sc != gameSc || (flags & DXGI_PRESENT_TEST))
        return ((HRESULT (STDMETHODCALLTYPE *)(IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *))(uintptr_t)oPresent1)(sc, sync, flags, pp);
    PureFrameEntry fe{};
    int st = before_present(sc, &fe);
    if (fgOn && __atomic_load_n(&fgset.vsync_bypass, __ATOMIC_ACQUIRE)) sync = 0;
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *))(uintptr_t)oPresent1)(sc, sync, flags, pp);
    after_present(&fe, st);
    return hr;
}

static HRESULT STDMETHODCALLTYPE h_Resize(IDXGISwapChain *sc, UINT n, UINT w, UINT h, DXGI_FORMAT fmt, UINT fl) {
    set_mode(0);
    drain_tokens_and_hudless();
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT, UINT, DXGI_FORMAT, UINT))(uintptr_t)oResize)(sc, n, w, h, fmt, fl);
    LOG("STREAMLINE ResizeBuffers %ux%u -> 0x%lx", w, h, hr);
    return hr;
}

static HRESULT STDMETHODCALLTYPE h_Resize1(IDXGISwapChain3 *sc, UINT n, UINT w, UINT h, DXGI_FORMAT fmt, UINT fl,
                                           const UINT *mask, IUnknown *const *q) {
    set_mode(0);
    drain_tokens_and_hudless();
    return ((HRESULT (STDMETHODCALLTYPE *)(IDXGISwapChain3 *, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT *, IUnknown *const *))(uintptr_t)oResize1)(sc, n, w, h, fmt, fl, mask, q);
}

static HRESULT STDMETHODCALLTYPE h_Fullscreen(IDXGISwapChain *sc, BOOL on, IDXGIOutput *out) {
    set_mode(0);
    drain_tokens_and_hudless();
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(IDXGISwapChain *, BOOL, IDXGIOutput *))(uintptr_t)oFullscreen)(sc, on, out);
    LOG("STREAMLINE SetFullscreenState(%d) -> 0x%lx", on, hr);
    return hr;
}

static int in_sl(void *p) {
    HMODULE owner = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)p, &owner);
    return owner == slMod;
}

static void game_swapchain(IUnknown *queue, void **sc) {
    static void **vt;
    if (!sc || !*sc) return;
    void **v = *(void ***)*sc;
    LOG("STREAMLINE game swapchain %p, methods %p %s", *sc, (void *)v,
        in_sl(v) ? "in sl.interposer" : "NOT Streamline's - markers not hooked");
    gameSc = *sc;

    ID3D12CommandQueue *newQ = nullptr;
    if (queue) queue->QueryInterface(IID_PPV_ARGS(&newQ));
    AcquireSRWLockExclusive(&queueLock);
    ID3D12CommandQueue *oldQ = gameQueue;
    gameQueue = newQ;
    ReleaseSRWLockExclusive(&queueLock);
    if (oldQ) oldQ->Release();

    if (newQ) {
        ID3D12Device *qDev = nullptr;
        if (SUCCEEDED(newQ->GetDevice(IID_PPV_ARGS(&qDev))) && qDev) {
            slfg_set_device(qDev);
            qDev->Release();
        }
    }

    if (!in_sl(v) || v == vt) return;
    vt = v;
    patch_slot(v, 8, (void *)(uintptr_t)h_Present, &oPresent);
    patch_slot(v, 22, (void *)(uintptr_t)h_Present1, &oPresent1);
    patch_slot(v, 13, (void *)(uintptr_t)h_Resize, &oResize);
    patch_slot(v, 39, (void *)(uintptr_t)h_Resize1, &oResize1);
    patch_slot(v, 10, (void *)(uintptr_t)h_Fullscreen, &oFullscreen);
}

static void *oFacSC, *oFacHwnd, *oFacCore, *oFacComp;
static HRESULT STDMETHODCALLTYPE pf_CreateSC(void *f, IUnknown *dev, void *desc, void **out) {
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, IUnknown *, void *, void **))(uintptr_t)oFacSC)(f, dev, desc, out);
    if (SUCCEEDED(hr)) game_swapchain(dev, out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE pf_CreateSCHwnd(void *f, IUnknown *dev, HWND w, void *d, void *fd, void *o, void **out) {
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, IUnknown *, HWND, void *, void *, void *, void **))(uintptr_t)oFacHwnd)(f, dev, w, d, fd, o, out);
    if (SUCCEEDED(hr)) game_swapchain(dev, out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE pf_CreateSCCore(void *f, IUnknown *dev, IUnknown *win, void *d, void *o, void **out) {
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, IUnknown *, IUnknown *, void *, void *, void **))(uintptr_t)oFacCore)(f, dev, win, d, o, out);
    if (SUCCEEDED(hr)) game_swapchain(dev, out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE pf_CreateSCComp(void *f, IUnknown *dev, void *d, void *o, void **out) {
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, IUnknown *, void *, void *, void **))(uintptr_t)oFacComp)(f, dev, d, o, out);
    if (SUCCEEDED(hr)) game_swapchain(dev, out);
    return hr;
}

extern "C" void *slfg_wrap_factory(void *factory) {
    static void **vt;
    if (state != 1 || !factory) return factory;
    void *p = factory;
    sl::Result r = pUpgrade(&p);
    LOG("STREAMLINE factory %p -> proxy %p (%d)", factory, p, (int)r);
    if (r != sl::Result::eOk) return factory;
    void **v = *(void ***)p;
    if (in_sl(v) && v != vt) {
        vt = v;
        patch_slot(v, 10, (void *)(uintptr_t)pf_CreateSC, &oFacSC);
        patch_slot(v, 15, (void *)(uintptr_t)pf_CreateSCHwnd, &oFacHwnd);
        patch_slot(v, 16, (void *)(uintptr_t)pf_CreateSCCore, &oFacCore);
        patch_slot(v, 24, (void *)(uintptr_t)pf_CreateSCComp, &oFacComp);
    }
    return p;
}

extern "C" void slfg_dlss_paused(int paused) {
    wantOn = !paused && supported;
    if (paused) {
        set_mode(0);
        drain_tokens_and_hudless();
    }
}
