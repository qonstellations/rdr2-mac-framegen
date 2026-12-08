// hudless.c: watches CreateRenderTargetView & command-list calls to capture
// the finished world image right before RDR2 draws its HUD, plus 1-frame
// command-list-scoped HDR and weapon-scope diagnostic pass tracers.
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "config.h"
#include "hooks.h"
#include "hudless.h"
#include "log.h"
#include "pure_core.h"
#include "slfg.h"

#define HL_SLOT(m)  (offsetof(ID3D12GraphicsCommandListVtbl, m) / sizeof(void *))
#define HL_DSLOT(m) (offsetof(ID3D12DeviceVtbl, m) / sizeof(void *))

static PureRtvTable hlRtv;
static SRWLOCK hlRtvLk = SRWLOCK_INIT;
static SRWLOCK hlStateLk = SRWLOCK_INIT;

static void *oCreateRTV, *oOMSet, *oCopyResource, *oResolveSubresource;
static void *hlBack[4];
static ID3D12Resource *hlTex[4];
static ID3D12Fence *hlFence;
static UINT64 hlTexFence[4], hlFenceVal;
static unsigned hlSlot;
#define HL_FENCE_PENDING (UINT64_MAX - 1)
static volatile LONG hlArmed;
static volatile uint32_t hlArmedFrame;

// Command-list-scoped 1-frame pass tracer (hdr_trace / scope_trace)
#define TRACE_CAP 512
static void *volatile traceCmd;
static int traceMode;           // 1=hdr, 2=scope
static uint32_t traceFrameId;
static volatile LONG traceCount;
static char traceLines[TRACE_CAP][192];
static volatile LONG scopeDelayPresents;

static int hl_is_back_locked(void *r) {
    if (!r) return 0;
    for (int i = 0; i < 4; i++) {
        if (hlBack[i] == r) return 1;
    }
    return 0;
}

static int hl_is_back(void *r) {
    AcquireSRWLockShared(&hlStateLk);
    int b = hl_is_back_locked(r);
    ReleaseSRWLockShared(&hlStateLk);
    return b;
}

static void trace_emit(const char *fmt, ...) {
    LONG idx = InterlockedIncrement(&traceCount) - 1;
    if (idx < 0 || idx >= TRACE_CAP) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(traceLines[idx], sizeof traceLines[0], fmt, ap);
    va_end(ap);
    traceLines[idx][sizeof traceLines[0] - 1] = '\0';
}

static void hl_barrier(ID3D12GraphicsCommandList *l, ID3D12Resource *r,
                       D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER br = {
        .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b }
    };
    ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &br);
}

static ID3D12Resource *hl_capture(ID3D12GraphicsCommandList *l, ID3D12Resource *bb) {
    const D3D12_RESOURCE_STATES srv =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_DESC d = ID3D12Resource_GetDesc(bb);

    AcquireSRWLockExclusive(&hlStateLk);
    if (!hlFence) {
        ID3D12Device *dev = NULL;
        if (SUCCEEDED(ID3D12Resource_GetDevice(bb, &IID_ID3D12Device, (void **)&dev)) && dev) {
            ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&hlFence);
            ID3D12Device_Release(dev);
        }
    }

    int chosen = -1;
    UINT64 completed = hlFence ? ID3D12Fence_GetCompletedValue(hlFence) : 0;
    if (completed == UINT64_MAX) {
        ReleaseSRWLockExclusive(&hlStateLk);
        return NULL;  // device removed
    }
    for (int attempt = 0; attempt < 4; attempt++) {
        int idx = (int)((hlSlot + (unsigned)attempt) % 4u);
        if (completed >= hlTexFence[idx]) {
            chosen = idx;
            hlSlot = (unsigned)(idx + 1) % 4u;
            break;
        }
    }
    if (chosen < 0) {
        ReleaseSRWLockExclusive(&hlStateLk);
        return NULL;  // all 4 GPU copies still in flight; skip without blocking
    }

    ID3D12Resource **t = &hlTex[chosen];
    if (*t) {
        D3D12_RESOURCE_DESC m = ID3D12Resource_GetDesc(*t);
        if (m.Width != d.Width || m.Height != d.Height || m.Format != d.Format) {
            ID3D12Resource_Release(*t);
            *t = NULL;
        }
    }
    if (!*t) {
        ID3D12Device *dev = NULL;
        if (FAILED(ID3D12Resource_GetDevice(bb, &IID_ID3D12Device, (void **)&dev))) {
            ReleaseSRWLockExclusive(&hlStateLk);
            return NULL;
        }
        D3D12_RESOURCE_DESC m = d;
        m.Alignment = 0;
        m.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES hp = { .Type = D3D12_HEAP_TYPE_DEFAULT };
        ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &m, srv, NULL,
                                             &IID_ID3D12Resource, (void **)t);
        ID3D12Device_Release(dev);
        if (!*t) {
            ReleaseSRWLockExclusive(&hlStateLk);
            return NULL;
        }
        L("HUDLESS capturing %llux%u fmt=%u", (unsigned long long)d.Width, d.Height, d.Format);
    }
    ID3D12Resource *dst = *t;
    if (hlFence) hlTexFence[chosen] = HL_FENCE_PENDING;
    ReleaseSRWLockExclusive(&hlStateLk);

    hl_barrier(l, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    hl_barrier(l, dst, srv, D3D12_RESOURCE_STATE_COPY_DEST);
    if (oCopyResource) {
        ((void (STDMETHODCALLTYPE *)(ID3D12GraphicsCommandList *, ID3D12Resource *,
                                     ID3D12Resource *))(uintptr_t)oCopyResource)(l, dst, bb);
    } else {
        ID3D12GraphicsCommandList_CopyResource(l, dst, bb);
    }
    hl_barrier(l, dst, D3D12_RESOURCE_STATE_COPY_DEST, srv);
    hl_barrier(l, bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    return dst;
}

static void STDMETHODCALLTYPE h_CreateRTV(ID3D12Device *d, ID3D12Resource *r,
                                          const D3D12_RENDER_TARGET_VIEW_DESC *v,
                                          D3D12_CPU_DESCRIPTOR_HANDLE h) {
    ((void (STDMETHODCALLTYPE *)(ID3D12Device *, ID3D12Resource *,
                                 const D3D12_RENDER_TARGET_VIEW_DESC *,
                                 D3D12_CPU_DESCRIPTOR_HANDLE))(uintptr_t)oCreateRTV)(d, r, v, h);
    AcquireSRWLockExclusive(&hlRtvLk);
    pure_rtv_put(&hlRtv, (uintptr_t)h.ptr, (void *)r);
    ReleaseSRWLockExclusive(&hlRtvLk);
}

static void STDMETHODCALLTYPE h_OMSet(ID3D12GraphicsCommandList *l, UINT n,
                                      const D3D12_CPU_DESCRIPTOR_HANDLE *rt,
                                      BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE *ds) {
    if (__atomic_load_n(&traceCmd, __ATOMIC_ACQUIRE) == (void *)l) {
        void *r0 = NULL;
        if (n && rt) {
            AcquireSRWLockShared(&hlRtvLk);
            r0 = pure_rtv_get(&hlRtv, (uintptr_t)rt[0].ptr);
            ReleaseSRWLockShared(&hlRtvLk);
        }
        if (r0) {
            D3D12_RESOURCE_DESC rd = ID3D12Resource_GetDesc((ID3D12Resource *)r0);
            trace_emit("OMSet n=%u rt0=%p (%llux%u fmt=%u bb=%d) dsv=%d",
                       n, r0, (unsigned long long)rd.Width, rd.Height, rd.Format,
                       hl_is_back(r0), ds != NULL);
        } else {
            trace_emit("OMSet n=%u rt0=NULL dsv=%d", n, ds != NULL);
        }
    }

    if (__atomic_load_n(&hlArmed, __ATOMIC_ACQUIRE) && ds && n && rt) {
        AcquireSRWLockShared(&hlRtvLk);
        void *r = pure_rtv_get(&hlRtv, (uintptr_t)rt[0].ptr);
        ReleaseSRWLockShared(&hlRtvLk);

        if (hl_is_back(r) && InterlockedExchange(&hlArmed, 0) == 1) {
            uint32_t fid = __atomic_load_n(&hlArmedFrame, __ATOMIC_ACQUIRE);
            ID3D12Resource *tex = hl_capture(l, (ID3D12Resource *)r);
            if (tex) slfg_attach_hudless(fid, tex);
        }
    }
    ((void (STDMETHODCALLTYPE *)(ID3D12GraphicsCommandList *, UINT,
                                 const D3D12_CPU_DESCRIPTOR_HANDLE *, BOOL,
                                 const D3D12_CPU_DESCRIPTOR_HANDLE *))(uintptr_t)oOMSet)(l, n, rt, single, ds);
}

static void STDMETHODCALLTYPE h_CopyResource(ID3D12GraphicsCommandList *l,
                                             ID3D12Resource *dst, ID3D12Resource *src) {
    if (__atomic_load_n(&traceCmd, __ATOMIC_ACQUIRE) == (void *)l && dst && src) {
        D3D12_RESOURCE_DESC dd = ID3D12Resource_GetDesc(dst);
        D3D12_RESOURCE_DESC sd = ID3D12Resource_GetDesc(src);
        trace_emit("Copy dst=%p (%llux%u fmt=%u bb=%d) <- src=%p (%llux%u fmt=%u bb=%d)",
                   (void *)dst, (unsigned long long)dd.Width, dd.Height, dd.Format, hl_is_back(dst),
                   (void *)src, (unsigned long long)sd.Width, sd.Height, sd.Format, hl_is_back(src));
    }
    ((void (STDMETHODCALLTYPE *)(ID3D12GraphicsCommandList *, ID3D12Resource *,
                                 ID3D12Resource *))(uintptr_t)oCopyResource)(l, dst, src);
}

static void STDMETHODCALLTYPE h_ResolveSubresource(ID3D12GraphicsCommandList *l,
                                                   ID3D12Resource *dst, UINT dstSub,
                                                   ID3D12Resource *src, UINT srcSub,
                                                   DXGI_FORMAT fmt) {
    if (__atomic_load_n(&traceCmd, __ATOMIC_ACQUIRE) == (void *)l) {
        trace_emit("Resolve dst=%p (bb=%d) <- src=%p (bb=%d) fmt=%u",
                   (void *)dst, hl_is_back(dst), (void *)src, hl_is_back(src), fmt);
    }
    ((void (STDMETHODCALLTYPE *)(ID3D12GraphicsCommandList *, ID3D12Resource *, UINT,
                                 ID3D12Resource *, UINT, DXGI_FORMAT))(uintptr_t)oResolveSubresource)(
        l, dst, dstSub, src, srcSub, fmt);
}

void hudless_device(void *any) {
    if (!any || oCreateRTV) return;
    ID3D12Device *dev = NULL;
    if (FAILED(IUnknown_QueryInterface((IUnknown *)any, &IID_ID3D12Device, (void **)&dev))) return;
    if (!oCreateRTV) {
        patch_slot(*(void ***)dev, (int)HL_DSLOT(CreateRenderTargetView),
                   (void *)(uintptr_t)h_CreateRTV, &oCreateRTV);
    }
    ID3D12Device_Release(dev);
}

void hudless_present(void *backbuffer) {
    static unsigned n;
    if (!backbuffer) return;
    AcquireSRWLockExclusive(&hlStateLk);
    if (!hl_is_back_locked(backbuffer)) hlBack[n++ % 4u] = backbuffer;
    ReleaseSRWLockExclusive(&hlStateLk);
}

void hudless_arm_scope_delay(int delay_presents) {
    __atomic_store_n(&scopeDelayPresents, delay_presents > 0 ? delay_presents : 0, __ATOMIC_RELEASE);
}

void hudless_eval(void *cmd, uint32_t frame_id, int fg_active) {
    if (!cmd) return;
    if (!oOMSet) {
        ID3D12Device *dev = NULL;
        if (SUCCEEDED(ID3D12GraphicsCommandList_GetDevice((ID3D12GraphicsCommandList *)cmd,
                                                          &IID_ID3D12Device, (void **)&dev))) {
            hudless_device(dev);
            ID3D12Device_Release(dev);
        }
        void **vt = *(void ***)cmd;
        patch_slot(vt, (int)HL_SLOT(OMSetRenderTargets), (void *)(uintptr_t)h_OMSet, &oOMSet);
        patch_slot(vt, (int)HL_SLOT(CopyResource), (void *)(uintptr_t)h_CopyResource, &oCopyResource);
        patch_slot(vt, (int)HL_SLOT(ResolveSubresource),
                   (void *)(uintptr_t)h_ResolveSubresource, &oResolveSubresource);
    }

    int wantHdr = __atomic_load_n(&fgset.hdr_trace, __ATOMIC_ACQUIRE);
    int wantScope = __atomic_load_n(&fgset.scope_trace, __ATOMIC_ACQUIRE) &&
                    __atomic_load_n(&scopeDelayPresents, __ATOMIC_ACQUIRE) <= 0;
    if ((wantHdr || wantScope) && __atomic_load_n(&traceCmd, __ATOMIC_ACQUIRE) == NULL) {
        traceMode = wantHdr ? 1 : 2;
        traceFrameId = frame_id;
        __atomic_store_n(&traceCount, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&traceCmd, cmd, __ATOMIC_RELEASE);
    }

    if (!fg_active || !__atomic_load_n(&fgset.hudfix, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&hlArmedFrame, frame_id, __ATOMIC_RELEASE);
    __atomic_store_n(&hlArmed, 1, __ATOMIC_RELEASE);
}

void hudless_flush_trace(void *queue, unsigned sc_w, unsigned sc_h, unsigned sc_fmt) {
    if (queue) {
        AcquireSRWLockExclusive(&hlStateLk);
        ID3D12Fence *f = hlFence;
        UINT64 val = 0;
        if (f) {
            for (int i = 0; i < 4; i++) {
                if (hlTexFence[i] == HL_FENCE_PENDING) {
                    if (!val) val = ++hlFenceVal;
                    hlTexFence[i] = val;
                }
            }
        }
        ReleaseSRWLockExclusive(&hlStateLk);
        if (val > 0) ID3D12CommandQueue_Signal((ID3D12CommandQueue *)queue, f, val);
    }

    LONG delay = __atomic_load_n(&scopeDelayPresents, __ATOMIC_ACQUIRE);
    if (delay > 0) InterlockedDecrement(&scopeDelayPresents);

    if (__atomic_load_n(&traceCmd, __ATOMIC_ACQUIRE) == NULL) return;
    __atomic_store_n(&traceCmd, NULL, __ATOMIC_RELEASE);
    LONG cnt = __atomic_load_n(&traceCount, __ATOMIC_ACQUIRE);
    if (cnt > TRACE_CAP) cnt = TRACE_CAP;
    int mode = traceMode;

    L("TRACE [%s] frame=%u swapchain=%ux%u fmt=%u events=%ld",
      mode == 1 ? "HDR" : "SCOPE", traceFrameId, sc_w, sc_h, sc_fmt, cnt);
    for (LONG i = 0; i < cnt; i++) L("  %s", traceLines[i]);
    L("TRACE end");

    if (mode == 1) __atomic_store_n(&fgset.hdr_trace, 0, __ATOMIC_RELEASE);
    else if (mode == 2) __atomic_store_n(&fgset.scope_trace, 0, __ATOMIC_RELEASE);
    config_save();
}

void hudless_on_resize(void) {
    __atomic_store_n(&hlArmed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&traceCmd, NULL, __ATOMIC_RELEASE);
    AcquireSRWLockExclusive(&hlStateLk);
    memset(hlBack, 0, sizeof hlBack);
    if (hlFence) {
        UINT64 completed = ID3D12Fence_GetCompletedValue(hlFence);
        for (int i = 0; i < 4; i++) {
            if (hlTex[i] && completed >= hlTexFence[i]) {
                ID3D12Resource_Release(hlTex[i]);
                hlTex[i] = NULL;
                hlTexFence[i] = 0;
            }
        }
    }
    ReleaseSRWLockExclusive(&hlStateLk);
}
