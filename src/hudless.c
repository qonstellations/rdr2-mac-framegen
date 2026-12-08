// hudless.c: watches CreateRenderTargetView & OMSetRenderTargets to copy the
// finished world picture right before RDR2 draws its HUD onto the backbuffer.
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <stddef.h>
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

static void *oCreateRTV, *oOMSet;
static void *hlBack[4];
static ID3D12Resource *hlTex[4];
static unsigned hlSlot;
static volatile LONG hlArmed;
static volatile uint32_t hlArmedFrame;

static int hl_is_back_locked(void *r) {
    if (!r) return 0;
    for (int i = 0; i < 4; i++) {
        if (hlBack[i] == r) return 1;
    }
    return 0;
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
    ID3D12Resource **t = &hlTex[hlSlot++ % 4u];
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
    ReleaseSRWLockExclusive(&hlStateLk);

    hl_barrier(l, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    hl_barrier(l, dst, srv, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList_CopyResource(l, dst, bb);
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
    if (__atomic_load_n(&hlArmed, __ATOMIC_ACQUIRE) && ds && n && rt) {
        AcquireSRWLockShared(&hlRtvLk);
        void *r = pure_rtv_get(&hlRtv, (uintptr_t)rt[0].ptr);
        ReleaseSRWLockShared(&hlRtvLk);

        AcquireSRWLockShared(&hlStateLk);
        int is_back = hl_is_back_locked(r);
        ReleaseSRWLockShared(&hlStateLk);

        if (is_back && InterlockedExchange(&hlArmed, 0) == 1) {
            uint32_t fid = __atomic_load_n(&hlArmedFrame, __ATOMIC_ACQUIRE);
            ID3D12Resource *tex = hl_capture(l, (ID3D12Resource *)r);
            if (tex) slfg_attach_hudless(fid, tex);
        }
    }
    ((void (STDMETHODCALLTYPE *)(ID3D12GraphicsCommandList *, UINT,
                                 const D3D12_CPU_DESCRIPTOR_HANDLE *, BOOL,
                                 const D3D12_CPU_DESCRIPTOR_HANDLE *))(uintptr_t)oOMSet)(l, n, rt, single, ds);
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

void hudless_eval(void *cmd, uint32_t frame_id, int fg_active) {
    if (!cmd) return;
    if (!oOMSet) {
        ID3D12Device *dev = NULL;
        if (SUCCEEDED(ID3D12GraphicsCommandList_GetDevice((ID3D12GraphicsCommandList *)cmd,
                                                          &IID_ID3D12Device, (void **)&dev))) {
            hudless_device(dev);
            ID3D12Device_Release(dev);
        }
        patch_slot(*(void ***)cmd, (int)HL_SLOT(OMSetRenderTargets),
                   (void *)(uintptr_t)h_OMSet, &oOMSet);
    }
    if (!fg_active || !__atomic_load_n(&fgset.hudfix, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&hlArmedFrame, frame_id, __ATOMIC_RELEASE);
    __atomic_store_n(&hlArmed, 1, __ATOMIC_RELEASE);
}

void hudless_on_resize(void) {
    __atomic_store_n(&hlArmed, 0, __ATOMIC_RELEASE);
    AcquireSRWLockExclusive(&hlStateLk);
    memset(hlBack, 0, sizeof hlBack);
    ReleaseSRWLockExclusive(&hlStateLk);
}
