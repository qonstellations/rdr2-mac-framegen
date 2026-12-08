// fallback_fg.c: legacy D3DMetal NGX feature 11 presenter when Streamline is absent.
#define WIN32_LEAN_AND_MEAN
#include "fg.h"
#include "hooks.h"
#include "log.h"
#include "upscaler.h"
#include <dxgi1_4.h>
#include <stdio.h>
#include <string.h>

enum { SC_PRESENT = 8, SC_GETBUFFER = 9, SC_SETFULLSCREEN = 10, SC_RESIZE = 13,
       SC_GETDESC1 = 18, SC_PRESENT1 = 22, SC_CURRENT_BB = 36, SC_RESIZE1 = 39 };

static void **scVt;
static void *oPresent, *oPresent1, *oGetBuffer, *oCurrentBB;
static void *oResize, *oResize1, *oSetFullscreen;
static ID3D12CommandQueue *gQueue;
static LARGE_INTEGER qpf, lastPresent, lastShown;
static double frameMs = 33.0, refreshMs = 1000.0 / 60.0;
static LONG presents;

#define NCAP 4
static CRITICAL_SECTION fgLock;
static LONG locksInit;
static FgFrame capQ[NCAP];
static ID3D12Resource *capDepth[NCAP], *capMv[NCAP];
static unsigned capHead, capCount, capMaxSeen;

static void *fgParams, *fgHandle;
static ID3D12Resource *fgOut, *fgOutReal;
static unsigned fgW, fgH;
static LONG fgEvals, fgEvalFails, fgWarm;
static int fgGaveUp;
static volatile LONG fgDrop;

#define NSLOT 6
static ID3D12CommandAllocator *cmdAlloc[NSLOT];
static ID3D12GraphicsCommandList *cmdList[NSLOT];
static UINT64 slotDone[NSLOT], fenceVal;
static ID3D12Fence *fence;
static HANDLE fenceEvt;
static int slotNext, slotCur;
static ID3D12Device *cmdDevice;

static void ensure_init(void) {
    if (InterlockedCompareExchange(&locksInit, 1, 0) != 0) return;
    InitializeCriticalSection(&fgLock);
    QueryPerformanceFrequency(&qpf);
    DEVMODEW dm = { .dmSize = sizeof dm };
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm) &&
        dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 240)
        refreshMs = 1000.0 / dm.dmDisplayFrequency;
}

static ID3D12Device *device_of(ID3D12Resource *r) {
    ID3D12Device *d = NULL;
    if (r && SUCCEEDED(ID3D12Resource_GetDevice(r, &IID_ID3D12Device, (void **)&d)))
        ID3D12Device_Release(d);
    return d;
}

static void drain_gpu(void) {
    if (!fence || !gQueue || !fenceEvt) return;
    UINT64 v = ++fenceVal;
    if (SUCCEEDED(ID3D12CommandQueue_Signal(gQueue, fence, v)) &&
        ID3D12Fence_GetCompletedValue(fence) < v) {
        ID3D12Fence_SetEventOnCompletion(fence, v, fenceEvt);
        WaitForSingleObject(fenceEvt, 500);
    }
}

static void release_fg_objects(int same_device) {
    if (same_device) drain_gpu();
    void *rel = ngx_fn_release();
    if (same_device && fgHandle && rel) ((intptr_t (*)(void *))(uintptr_t)rel)(fgHandle);
    if (same_device && fgOut) ID3D12Resource_Release(fgOut);
    if (same_device && fgOutReal) ID3D12Resource_Release(fgOutReal);
    fgHandle = NULL;
    fgOut = fgOutReal = NULL;
    fgW = fgH = 0;
    if (!same_device) fgParams = NULL;
}

static int copy_into(void *cmd, ID3D12Resource *src, ID3D12Resource **dst) {
    D3D12_RESOURCE_DESC sd = ID3D12Resource_GetDesc(src);
    if (*dst && device_of(*dst) != device_of(src)) *dst = NULL;
    if (*dst) {
        D3D12_RESOURCE_DESC dd = ID3D12Resource_GetDesc(*dst);
        if (dd.Width != sd.Width || dd.Height != sd.Height || dd.Format != sd.Format) {
            ID3D12Resource_Release(*dst);
            *dst = NULL;
        }
    }
    if (!*dst) {
        ID3D12Device *dev = NULL;
        if (FAILED(ID3D12Resource_GetDevice(src, &IID_ID3D12Device, (void **)&dev))) return 0;
        D3D12_HEAP_PROPERTIES hp = { .Type = D3D12_HEAP_TYPE_DEFAULT };
        ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &sd,
                                             D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                             &IID_ID3D12Resource, (void **)dst);
        ID3D12Device_Release(dev);
        if (!*dst) return 0;
    }
    ID3D12GraphicsCommandList_CopyResource((ID3D12GraphicsCommandList *)cmd, *dst, src);
    return 1;
}

void fallback_on_drop(int dropMode) {
    if (dropMode == 1) InterlockedCompareExchange(&fgDrop, 1, 0);
    else if (dropMode == 2) InterlockedExchange(&fgDrop, 2);
}

void fallback_on_frame(const UpscalerFrame *f) {
    ensure_init();
    if (!f || fgGaveUp || !f->cmdlist || !f->depth || !f->mvecs) return;

    FgFrame fr = {
        .color = NULL,
        .hudless = NULL,
        .depth = NULL,
        .mvecs = NULL,
        .out = NULL,
        .outReal = NULL,
        .colorW = 0,
        .colorH = 0,
        .depthW = f->depthW,
        .depthH = f->depthH,
        .mvW = f->mvW,
        .mvH = f->mvH,
        .jitterX = f->jitterX,
        .jitterY = f->jitterY,
        .mvScaleX = f->mvScaleX,
        .mvScaleY = f->mvScaleY,
        .depthInverted = f->depthInverted,
        .reset = f->reset
    };

    log_set_stage("dlss capture");
    EnterCriticalSection(&fgLock);
    if (capCount == NCAP) {
        fr.reset |= capQ[capHead].reset;
        capHead = (capHead + 1) % NCAP;
        capCount--;
    }
    unsigned slot = (capHead + capCount) % NCAP;
    if (copy_into(f->cmdlist, (ID3D12Resource *)f->depth, &capDepth[slot]) &&
        copy_into(f->cmdlist, (ID3D12Resource *)f->mvecs, &capMv[slot])) {
        fr.depth = capDepth[slot];
        fr.mvecs = capMv[slot];
        capQ[slot] = fr;
        if (++capCount > capMaxSeen) capMaxSeen = capCount;
    }
    LeaveCriticalSection(&fgLock);
}

static int cmd_init(ID3D12Resource *any) {
    memset(cmdAlloc, 0, sizeof cmdAlloc);
    memset(cmdList, 0, sizeof cmdList);
    memset(slotDone, 0, sizeof slotDone);
    fence = NULL;
    fenceVal = 0;
    cmdDevice = device_of(any);
    ID3D12Device *dev = NULL;
    if (FAILED(ID3D12Resource_GetDevice(any, &IID_ID3D12Device, (void **)&dev))) return 0;
    for (int i = 0; i < NSLOT; i++) {
        ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            &IID_ID3D12CommandAllocator, (void **)&cmdAlloc[i]);
        ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAlloc[i], NULL,
                                       &IID_ID3D12GraphicsCommandList, (void **)&cmdList[i]);
        if (cmdList[i]) ID3D12GraphicsCommandList_Close(cmdList[i]);
    }
    ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence);
    ID3D12Device_Release(dev);
    if (!fenceEvt) fenceEvt = CreateEventW(NULL, FALSE, FALSE, NULL);
    return fence && cmdList[NSLOT - 1];
}

static ID3D12GraphicsCommandList *cmd_begin(void) {
    slotCur = slotNext++ % NSLOT;
    if (ID3D12Fence_GetCompletedValue(fence) < slotDone[slotCur]) {
        ID3D12Fence_SetEventOnCompletion(fence, slotDone[slotCur], fenceEvt);
        WaitForSingleObject(fenceEvt, 500);
    }
    ID3D12CommandAllocator_Reset(cmdAlloc[slotCur]);
    ID3D12GraphicsCommandList_Reset(cmdList[slotCur], cmdAlloc[slotCur], NULL);
    return cmdList[slotCur];
}

static void cmd_submit(ID3D12GraphicsCommandList *c) {
    ID3D12GraphicsCommandList_Close(c);
    ID3D12CommandQueue_ExecuteCommandLists(gQueue, 1, (ID3D12CommandList **)&c);
    ID3D12CommandQueue_Signal(gQueue, fence, ++fenceVal);
    slotDone[slotCur] = fenceVal;
}

static double ms_since(LARGE_INTEGER t) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (now.QuadPart - t.QuadPart) * 1000.0 / qpf.QuadPart;
}

static int hold = 1;
static double slackAvg, lateAvg;

static void update_hold(double slept, int late) {
    slackAvg = slackAvg * 0.95 + slept * 0.05;
    lateAvg = lateAvg * 0.95 + late * 0.05;
    if (lateAvg > 0.3 && hold < 4) { hold++; lateAvg = 0; slackAvg = 0; }
    else if (hold > 1 && slackAvg > 2 * refreshMs * 0.9) { hold--; slackAvg = 0; lateAvg = 0; }
}

static double wait_half_frame(int *late) {
    if (!lastShown.QuadPart) return 0;
    double target = hold * refreshMs - 0.5, slept = 0;
    if (ms_since(lastShown) > target + 1.5) *late = 1;
    for (double left; (left = target - ms_since(lastShown)) > 0; slept = target - left)
        Sleep(left > 2 ? 1 : 0);
    return slept;
}

static void barrier(ID3D12GraphicsCommandList *c, ID3D12Resource *r,
                    D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b = {
        .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to }
    };
    ID3D12GraphicsCommandList_ResourceBarrier(c, 1, &b);
}

static int fg_setup(void *cmd, ID3D12Resource *bb, unsigned w, unsigned h) {
    release_fg_objects(1);
    fgOut = fg_make_output(bb);
    fgOutReal = fg_make_output(bb);
    void *allocFn = ngx_fn_alloc_params();
    void *createFn = ngx_fn_create();
    if (!fgParams && allocFn) ((intptr_t (*)(void **))(uintptr_t)allocFn)(&fgParams);
    fgWarm = 0;
    intptr_t r = (fgOut && fgOutReal && fgParams && createFn)
        ? fg_create((ngx_create_fn)(uintptr_t)createFn, cmd, fgParams, w, h, &fgHandle) : 0;
    L("FRAMEGEN create %ux%u -> 0x%llx handle=%p", w, h, (unsigned long long)r, fgHandle);
    fgW = w;
    fgH = h;
    return r == NGX_OK && fgHandle;
}

static ID3D12Resource *backbuffer(void *sc) {
    UINT i = ((UINT (*)(void *))(uintptr_t)oCurrentBB)(sc);
    ID3D12Resource *r = NULL;
    ((HRESULT (*)(void *, UINT, REFIID, void **))(uintptr_t)oGetBuffer)(sc, i, &IID_ID3D12Resource, (void **)&r);
    return r;
}

static HRESULT call_present(void *sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *pp, int is1) {
    return is1 ? ((HRESULT (*)(void *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *))(uintptr_t)oPresent1)(sc, sync, flags, pp)
               : ((HRESULT (*)(void *, UINT, UINT))(uintptr_t)oPresent)(sc, sync, flags);
}

long fallback_present(void *sc, unsigned sync, unsigned flags, const void *ppv, int is1) {
    ensure_init();
    const DXGI_PRESENT_PARAMETERS *pp = (const DXGI_PRESENT_PARAMETERS *)ppv;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    if (lastPresent.QuadPart) {
        double ms = (t0.QuadPart - lastPresent.QuadPart) * 1000.0 / qpf.QuadPart;
        if (ms > 0 && ms < 200) frameMs = frameMs * 0.9 + ms * 0.1;
    }
    lastPresent = t0;
    LONG n = InterlockedIncrement(&presents);

    log_set_stage("present");
    LONG drop = InterlockedExchange(&fgDrop, 0);
    EnterCriticalSection(&fgLock);
    unsigned queued = capCount;
    int have = capCount && !drop;
    FgFrame fr = capQ[capHead];
    if (drop) capCount = 0;
    else if (have) { capHead = (capHead + 1) % NCAP; capCount--; }
    LeaveCriticalSection(&fgLock);

    if (drop == 2) release_fg_objects(0);
    if (drop) fgWarm = 0;
    R("present #%ld sc=%p sync=%u flags=0x%x is1=%d have=%d queued=%u drop=%ld frame=%.1fms",
      n, sc, sync, flags, is1, have, queued, drop, frameMs);
    if (!have || fgGaveUp || !gQueue || (flags & DXGI_PRESENT_TEST))
        return call_present(sc, sync, flags, pp, is1);

    ID3D12Resource *bb = backbuffer(sc);
    if (bb && device_of(bb) != cmdDevice) {
        if (cmdDevice) L("FRAMEGEN graphics device changed; rebuilding");
        release_fg_objects(0);
        if (!cmd_init(bb)) cmdDevice = NULL;
    }
    if (!bb || !fence) {
        if (bb) ID3D12Resource_Release(bb);
        return call_present(sc, sync, flags, pp, is1);
    }
    D3D12_RESOURCE_DESC bd = ID3D12Resource_GetDesc(bb);
    ID3D12GraphicsCommandList *c = cmd_begin();
    if (bd.Width != fgW || bd.Height != fgH || !fgHandle) {
        if (!fg_setup(c, bb, (unsigned)bd.Width, bd.Height)) {
            fgGaveUp = 1;
            L("FRAMEGEN giving up: CrossOver refused to create a frame generator (need nvngx_dlssg.dll).");
            cmd_submit(c);
            ID3D12Resource_Release(bb);
            return call_present(sc, sync, flags, pp, is1);
        }
        fr.reset = 1;
    }

    const D3D12_RESOURCE_STATES SRV =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barrier(c, bb, D3D12_RESOURCE_STATE_PRESENT, SRV);
    fr.color = bb;
    fr.hudless = NULL;
    fr.out = fgOut;
    fr.outReal = fgOutReal;
    fr.colorW = (unsigned)bd.Width;
    fr.colorH = bd.Height;
    void *evalFn = ngx_fn_eval();
    intptr_t er = evalFn ? fg_eval((ngx_eval_fn)(uintptr_t)evalFn, c, fgHandle, fgParams, &fr) : 0;
    cmd_submit(c);

    int show = er == NGX_OK && ++fgWarm > 2;
    c = cmd_begin();
    if (show) {
        barrier(c, bb, SRV, D3D12_RESOURCE_STATE_COPY_DEST);
        ID3D12GraphicsCommandList_CopyResource(c, bb, fgOut);
        barrier(c, bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    } else {
        barrier(c, bb, SRV, D3D12_RESOURCE_STATE_PRESENT);
    }
    cmd_submit(c);
    ID3D12Resource_Release(bb);

    LONG e = ++fgEvals;
    if (er != NGX_OK ? ++fgEvalFails <= 5 : (e <= 5 || e % 1000 == 0))
        L("FRAMEGEN fallback present #%ld eval #%ld -> 0x%llx %ux%u", n, e, (unsigned long long)er, fr.colorW, fr.colorH);
    if (!show) return call_present(sc, sync, flags, pp, is1);

    int late = 0;
    double slept = wait_half_frame(&late);
    HRESULT hr = call_present(sc, sync, flags, pp, is1);
    QueryPerformanceCounter(&lastShown);
    if (FAILED(hr)) return hr;

    if ((bb = backbuffer(sc))) {
        c = cmd_begin();
        barrier(c, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        ID3D12GraphicsCommandList_CopyResource(c, bb, fgOutReal);
        barrier(c, bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        cmd_submit(c);
        ID3D12Resource_Release(bb);
    }
    slept += wait_half_frame(&late);
    update_hold(slept, late);
    HRESULT hr2 = call_present(sc, sync, flags, pp, is1);
    QueryPerformanceCounter(&lastShown);
    log_set_stage("game");
    return hr2;
}

static HRESULT h_Present(void *sc, UINT s, UINT f) { return (HRESULT)fallback_present(sc, s, f, NULL, 0); }
static HRESULT h_Present1(void *sc, UINT s, UINT f, const DXGI_PRESENT_PARAMETERS *pp) { return (HRESULT)fallback_present(sc, s, f, pp, 1); }

static HRESULT h_Resize(void *sc, UINT n, UINT w, UINT h, UINT fmt, UINT fl) {
    HRESULT hr = ((HRESULT (*)(void *, UINT, UINT, UINT, UINT, UINT))(uintptr_t)oResize)(sc, n, w, h, fmt, fl);
    L("SWAPCHAIN ResizeBuffers %ux%u -> 0x%lx", w, h, hr);
    return hr;
}
static HRESULT h_Resize1(void *sc, UINT n, UINT w, UINT h, UINT fmt, UINT fl, const UINT *mask, IUnknown *const *q) {
    HRESULT hr = ((HRESULT (*)(void *, UINT, UINT, UINT, UINT, UINT, const UINT *, IUnknown *const *))(uintptr_t)oResize1)(sc, n, w, h, fmt, fl, mask, q);
    L("SWAPCHAIN ResizeBuffers1 %ux%u -> 0x%lx", w, h, hr);
    return hr;
}
static HRESULT h_SetFullscreen(void *sc, BOOL on, void *out) {
    return ((HRESULT (*)(void *, BOOL, void *))(uintptr_t)oSetFullscreen)(sc, on, out);
}

void fallback_hook_swapchain(void *sc, void *devQueue) {
    ensure_init();
    ID3D12CommandQueue *q = NULL;
    if (devQueue && SUCCEEDED(IUnknown_QueryInterface((IUnknown *)devQueue, &IID_ID3D12CommandQueue, (void **)&q))) {
        gQueue = q;
        ID3D12CommandQueue_Release(q);
    }
    void **vt = *(void ***)sc;
    if (vt == scVt) return;
    if (scVt) { L("PRESENT another swapchain type (%p), not hooked", (void *)vt); return; }
    scVt = vt;
    oGetBuffer = vt[SC_GETBUFFER];
    oCurrentBB = vt[SC_CURRENT_BB];
    patch_slot(vt, SC_PRESENT, (void *)(uintptr_t)h_Present, &oPresent);
    patch_slot(vt, SC_PRESENT1, (void *)(uintptr_t)h_Present1, &oPresent1);
    patch_slot(vt, SC_RESIZE, (void *)(uintptr_t)h_Resize, &oResize);
    patch_slot(vt, SC_RESIZE1, (void *)(uintptr_t)h_Resize1, &oResize1);
    patch_slot(vt, SC_SETFULLSCREEN, (void *)(uintptr_t)h_SetFullscreen, &oSetFullscreen);
    L("PRESENT hooked fallback swapchain %p (queue %p)", sc, (void *)gQueue);
}
