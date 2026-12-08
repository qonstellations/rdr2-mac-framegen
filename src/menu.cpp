// menu.cpp: thread-safe Ctrl+Shift+M Dear ImGui overlay drawn onto the backbuffer
// after the HUD-less copy. Window messages queue in wnd_proc and replay on the
// Present thread so no lock is ever held across ImGui rendering.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cmath>
#include <cstdio>
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx12.h"
#include "config.h"
#include "hudless.h"
#include "input_guard.h"
#include "menu.h"
#include "slfg.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

typedef struct {
    HWND h;
    UINT m;
    WPARAM w;
    LPARAM l;
} WndEvt;

#define MSG_Q_CAP 256u
static WndEvt msgQ[MSG_Q_CAP];
static unsigned msgHead, msgCount;
static CRITICAL_SECTION msgLock;
static LONG msgLockInit;

static volatile LONG menuOpen;
static volatile LONG toggleReq;
static bool openState, ready, failed;
static bool consumeNextMChar;

static HWND wnd;
static WNDPROC oWndProc;
static ID3D12DescriptorHeap *srvHeap, *rtvHeap;
static ID3D12CommandAllocator *alloc[3];
static ID3D12GraphicsCommandList *list;
static ID3D12Fence *fence;
static HANDLE fenceEvt;
static UINT64 fenceVal[3], fenceN;
static DXGI_FORMAT menuFmt = DXGI_FORMAT_UNKNOWN;
static ImVec4 baseColors[ImGuiCol_COUNT];

static void ensure_msg_lock(void) {
    if (InterlockedCompareExchange(&msgLockInit, 1, 0) == 0) {
        InitializeCriticalSection(&msgLock);
    }
}

static void push_msg(HWND h, UINT m, WPARAM w, LPARAM l) {
    ensure_msg_lock();
    EnterCriticalSection(&msgLock);
    if (msgCount == MSG_Q_CAP) {
        msgHead = (msgHead + 1u) % MSG_Q_CAP;
        msgCount--;
    }
    unsigned slot = (msgHead + msgCount) % MSG_Q_CAP;
    msgQ[slot] = { h, m, w, l };
    msgCount++;
    LeaveCriticalSection(&msgLock);
}

static void clear_msgs(void) {
    ensure_msg_lock();
    EnterCriticalSection(&msgLock);
    msgHead = 0;
    msgCount = 0;
    LeaveCriticalSection(&msgLock);
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_KILLFOCUS || (m == WM_ACTIVATEAPP && !w)) {
        input_guard_set_focus(0);
    } else if (m == WM_SETFOCUS || (m == WM_ACTIVATEAPP && w)) {
        input_guard_set_focus(1);
    }

    if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && w == 'M') {
        bool ctrl = (input_guard_real_key_state(VK_CONTROL) & 0x8000) != 0;
        bool shift = (input_guard_real_key_state(VK_SHIFT) & 0x8000) != 0;
        if (ctrl && shift && GetForegroundWindow() == h) {
            if ((l & (1LL << 30)) == 0) InterlockedIncrement(&toggleReq);
            consumeNextMChar = true;
            return 0;
        }
    }
    if ((m == WM_CHAR || m == WM_SYSCHAR) && consumeNextMChar) {
        consumeNextMChar = false;
        if (w == 'm' || w == 'M' || w == 13) return 0;
    }
    if (m == WM_KEYUP && w == 'M') consumeNextMChar = false;

    if (__atomic_load_n(&menuOpen, __ATOMIC_ACQUIRE)) {
        push_msg(h, m, w, l);
        if ((m >= WM_KEYFIRST && m <= WM_KEYLAST) ||
            (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) ||
            m == WM_INPUT) {
            return m == WM_INPUT ? DefWindowProcW(h, m, w, l) : 0;
        }
    }
    return oWndProc ? CallWindowProcW(oWndProc, h, m, w, l) : DefWindowProcW(h, m, w, l);
}

static void ensure_wnd_hook(IDXGISwapChain *sc) {
    if (wnd || !sc) return;
    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(sc->GetDesc(&sd)) || !sd.OutputWindow) return;
    ensure_msg_lock();
    wnd = sd.OutputWindow;
    oWndProc = (WNDPROC)SetWindowLongPtrW(wnd, GWLP_WNDPROC, (LONG_PTR)wnd_proc);
}

static float srgb_to_lin(float c) {
    return c <= 0.04045f ? (c / 12.92f) : powf((c + 0.055f) / 1.055f, 2.4f);
}

static float lin_to_pq(float l) {
    if (l <= 0.0f) return 0.0f;
    const float m1 = 2610.0f / 16384.0f, m2 = 2523.0f / 4096.0f * 128.0f;
    const float c1 = 3424.0f / 4096.0f, c2 = 2413.0f / 4096.0f * 32.0f, c3 = 2392.0f / 4096.0f * 32.0f;
    float lp = powf(l, m1);
    return powf((c1 + c2 * lp) / (1.0f + c3 * lp), m2);
}

static void apply_style_for_format(DXGI_FORMAT fmt) {
    ImGuiStyle &st = ImGui::GetStyle();
    for (int i = 0; i < ImGuiCol_COUNT; i++) {
        ImVec4 c = baseColors[i];
        if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
            // scRGB linear Rec.709 (1.0 = 80 nits); target ~200 nits paper white.
            c.x = srgb_to_lin(c.x) * 2.5f;
            c.y = srgb_to_lin(c.y) * 2.5f;
            c.z = srgb_to_lin(c.z) * 2.5f;
        } else if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
            // HDR10 ST.2084 PQ Rec.2020; convert Rec.709 linear -> Rec.2020 at ~200 nits.
            float r = srgb_to_lin(c.x), g = srgb_to_lin(c.y), b = srgb_to_lin(c.z);
            float r2020 = (0.6274f * r + 0.3293f * g + 0.0433f * b) * (200.0f / 10000.0f);
            float g2020 = (0.0691f * r + 0.9195f * g + 0.0114f * b) * (200.0f / 10000.0f);
            float b2020 = (0.0164f * r + 0.0880f * g + 0.8956f * b) * (200.0f / 10000.0f);
            c.x = lin_to_pq(r2020);
            c.y = lin_to_pq(g2020);
            c.z = lin_to_pq(b2020);
        }
        st.Colors[i] = c;
    }
}

static bool init_imgui(IDXGISwapChain3 *sc, ID3D12Resource *bb) {
    ID3D12Device *dev = nullptr;
    if (FAILED(bb->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return false;
    DXGI_SWAP_CHAIN_DESC sd{};
    sc->GetDesc(&sd);

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    D3D12_DESCRIPTOR_HEAP_DESC rd{};
    rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rd.NumDescriptors = 1;

    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap));
    dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtvHeap));
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    for (auto &a : alloc) dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    if (alloc[0]) dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0], nullptr, IID_PPV_ARGS(&list));
    if (!fenceEvt) fenceEvt = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!srvHeap || !rtvHeap || !fence || !list || !fenceEvt) {
        dev->Release();
        return false;
    }
    list->Close();

    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.FontGlobalScale = sd.BufferDesc.Height >= 1400 ? 1.6f : 1.3f;
    ImGui::StyleColorsDark();
    for (int i = 0; i < ImGuiCol_COUNT; i++) baseColors[i] = ImGui::GetStyle().Colors[i];

    DXGI_FORMAT fmt = bb->GetDesc().Format;
    ImGui_ImplWin32_Init(wnd);
    ImGui_ImplDX12_Init(dev, 3, fmt, srvHeap,
                        srvHeap->GetCPUDescriptorHandleForHeapStart(),
                        srvHeap->GetGPUDescriptorHandleForHeapStart());
    menuFmt = fmt;
    apply_style_for_format(fmt);
    dev->Release();
    return true;
}

static bool ensure_menu_format(ID3D12Resource *bb) {
    DXGI_FORMAT cur = bb->GetDesc().Format;
    if (cur == menuFmt) return true;
    for (int s = 0; s < 3; s++) {
        if (fence->GetCompletedValue() < fenceVal[s]) {
            fence->SetEventOnCompletion(fenceVal[s], fenceEvt);
            if (WaitForSingleObject(fenceEvt, 500) != WAIT_OBJECT_0) {
                ResetEvent(fenceEvt);
                return false;
            }
        }
    }
    ID3D12Device *dev = nullptr;
    if (FAILED(bb->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return false;
    ImGui_ImplDX12_Shutdown();
    ImGui_ImplDX12_Init(dev, 3, cur, srvHeap,
                        srvHeap->GetCPUDescriptorHandleForHeapStart(),
                        srvHeap->GetGPUDescriptorHandleForHeapStart());
    dev->Release();
    menuFmt = cur;
    apply_style_for_format(cur);
    return true;
}

static const char *auto_reason_str(int r) {
    switch (r) {
    case 1: return "Paused (no upscaler)";
    case 2: return "Paused (below min FPS)";
    case 3: return "Paused (above max FPS)";
    default: return "Active";
    }
}

static void draw_ui(void) {
    FgSettings snap{};
    config_snapshot(&snap);
    FgTelemetry tel{};
    telemetry_snapshot(&tel);

    ImGui::SetNextWindowPos(ImVec2(60, 60), ImGuiCond_FirstUseEver);
    ImGui::Begin("RDR2 Frame Generation (v0.4)", nullptr,
                 ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar);

    bool changed = false;
    int mode = snap.fg_mode;
    ImGui::TextUnformatted("Frame generation (2x MetalFX)");
    changed |= ImGui::RadioButton("Off", &mode, FG_MODE_OFF);
    ImGui::SameLine();
    changed |= ImGui::RadioButton("On", &mode, FG_MODE_ON);
    ImGui::SameLine();
    changed |= ImGui::RadioButton("Auto-Dynamic", &mode, FG_MODE_AUTO);

    bool nat = snap.native != 0;
    bool hud = snap.hudfix != 0;
    bool vsync = snap.vsync_bypass != 0;
    bool flick = snap.flick_reset != 0;

    changed |= ImGui::Checkbox("Native resolution (no upscaling)", &nat);
    ImGui::TextDisabled("  Takes effect after restart or toggling upscaler in RDR2.");
    changed |= ImGui::Checkbox("HUD fix (anti-ghosting)", &hud);
    changed |= ImGui::Checkbox("VSync bypass when FG active", &vsync);
    changed |= ImGui::Checkbox("Camera-flick reset", &flick);

    if (mode == FG_MODE_AUTO) {
        changed |= ImGui::SliderInt("Auto min base FPS (0=off)", &snap.auto_min_fps, 0, 60);
        changed |= ImGui::SliderInt("Auto max base FPS (0=off)", &snap.auto_max_fps, 0, 240);
    }
    if (flick) {
        changed |= ImGui::SliderInt("Flick threshold (counts)", &snap.flick_thresh, 20, 600);
    }
    changed |= ImGui::SliderFloat("DLSS Camera FOV (deg)", &snap.dlss_fov, 50.0f, 110.0f, "%.0f");

    ImGui::Separator();
    ImGui::Text("Upscaler: %s  (%ux%u -> %ux%u)", tel.upscaler, tel.renderW, tel.renderH, tel.outW, tel.outH);
    ImGui::Text("FPS: %.1f base -> %.1f shown | FG: %s (%s)",
                tel.baseFps, tel.presentedFps, tel.fgActive ? "ON" : "OFF",
                auto_reason_str(tel.autoPausedReason));
    ImGui::Text("HUD-less: %s | SL status: 0x%x | VRAM: %llu MB",
                tel.hudlessActive ? "OK" : "OFF", tel.slStatus, (unsigned long long)tel.vramMB);

    if (ImGui::CollapsingHeader("Diagnostics (1-shot -> ngxlog.txt)")) {
        if (ImGui::Button("Capture 1-Frame HDR Trace")) {
            snap.hdr_trace = 1;
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Capture Scope Trace (3s)")) {
            hudless_arm_scope_delay(180);
            snap.scope_trace = 1;
            changed = true;
        }
        if (ImGui::Button("Run 3x/4x Capability Probe")) {
            snap.mfg_probe = 1;
            changed = true;
        }
    }

    ImGui::Separator();
    ImGui::TextDisabled("Ctrl+Shift+M to close.");
    ImGui::End();

    if (changed) {
        snap.fg_mode = mode;
        snap.native = nat ? 1 : 0;
        snap.hudfix = hud ? 1 : 0;
        snap.vsync_bypass = vsync ? 1 : 0;
        snap.flick_reset = flick ? 1 : 0;
        config_apply(&snap);
        config_save();
    }
}

static void replay_msgs_on_present(void) {
    WndEvt local[MSG_Q_CAP];
    unsigned n = 0;
    EnterCriticalSection(&msgLock);
    while (n < msgCount && n < MSG_Q_CAP) {
        local[n++] = msgQ[msgHead];
        msgHead = (msgHead + 1u) % MSG_Q_CAP;
    }
    msgCount -= n;
    LeaveCriticalSection(&msgLock);

    for (unsigned i = 0; i < n; i++) {
        ImGui_ImplWin32_WndProcHandler(local[i].h, local[i].m, local[i].w, local[i].l);
    }
}

extern "C" int menu_is_open(void) {
    return __atomic_load_n(&menuOpen, __ATOMIC_ACQUIRE);
}

extern "C" void menu_present(void *swapchain, void *queue) {
    static bool keyWas;
    IDXGISwapChain *baseSc = (IDXGISwapChain *)swapchain;
    ensure_wnd_hook(baseSc);

    bool fgnd = wnd && (GetForegroundWindow() == wnd);
    bool keyDown = fgnd &&
                   (input_guard_real_async_key(VK_CONTROL) & 0x8000) &&
                   (input_guard_real_async_key(VK_SHIFT) & 0x8000) &&
                   (input_guard_real_async_key('M') & 0x8000);

    bool prevOpen = openState;
    LONG wndToggles = InterlockedExchange(&toggleReq, 0);
    if (wndToggles & 1L) {
        openState = !openState;
        if (keyDown) keyWas = true;
    } else if (keyDown && !keyWas) {
        openState = !openState;
    }
    keyWas = keyDown;

    if (openState != prevOpen) {
        __atomic_store_n(&menuOpen, openState ? 1 : 0, __ATOMIC_RELEASE);
        input_guard_set_open(openState ? 1 : 0);
        if (!openState && ready) {
            clear_msgs();
            input_guard_begin_mod_ui();
            ImGui::GetIO().MouseDrawCursor = false;
            ImGui::GetIO().ClearInputKeys();
            input_guard_end_mod_ui();
        }
    }

    if (!openState || failed || !queue || !baseSc) return;

    IDXGISwapChain3 *sc = nullptr;
    ID3D12Resource *bb = nullptr;
    if (FAILED(baseSc->QueryInterface(IID_PPV_ARGS(&sc)))) return;
    if (FAILED(sc->GetBuffer(sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb))) || !bb) {
        sc->Release();
        return;
    }
    if (!ready) {
        ready = init_imgui(sc, bb);
        failed = !ready;
    }
    sc->Release();
    if (failed || !ensure_menu_format(bb)) {
        bb->Release();
        return;
    }

    int s = (int)(fenceN % 3);
    if (fence->GetCompletedValue() < fenceVal[s]) {
        fence->SetEventOnCompletion(fenceVal[s], fenceEvt);
        DWORD wr = WaitForSingleObject(fenceEvt, 500);
        if (wr != WAIT_OBJECT_0 || fence->GetCompletedValue() < fenceVal[s]) {
            ResetEvent(fenceEvt);
            bb->Release();
            return;
        }
    }

    input_guard_begin_mod_ui();
    replay_msgs_on_present();
    ImGui::GetIO().MouseDrawCursor = true;
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    draw_ui();
    ImGui::Render();
    input_guard_end_mod_ui();

    ID3D12Device *dev = nullptr;
    if (FAILED(bb->GetDevice(IID_PPV_ARGS(&dev))) || !dev) {
        bb->Release();
        return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(bb, nullptr, rtv);
    dev->Release();

    alloc[s]->Reset();
    list->Reset(alloc[s], nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = { bb, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                     D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET };
    list->ResourceBarrier(1, &b);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->SetDescriptorHeaps(1, &srvHeap);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), list);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    list->ResourceBarrier(1, &b);
    list->Close();

    ID3D12CommandQueue *q = (ID3D12CommandQueue *)queue;
    q->ExecuteCommandLists(1, (ID3D12CommandList **)&list);
    q->Signal(fence, fenceVal[s] = ++fenceN);
    bb->Release();
}

extern "C" void menu_register(void) {
    slfg_set_overlay_cb(menu_present);
}
