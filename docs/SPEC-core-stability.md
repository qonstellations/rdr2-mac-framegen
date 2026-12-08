# Spec: `core-stability`

## Objective

Eliminate critical runtime freeze, concurrency, and memory hazards in the core DLL hook and Streamline bridge; fix VSync `sync = 0` placement on the active Streamline path; establish clean acyclic module interfaces; and decompose the 1,222-line `src/ngxlog.c` monolith into focused modules under `src/`.

## Tech Stack

- C11 (`x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -Werror`) and C++17 (`x86_64-w64-mingw32-g++ -O2 -std=c++17 -fno-threadsafe-statics -Wall -Wextra -Werror`)
- Windows x64 ABI, DirectX 12, DXGI 1.4, NVIDIA Streamline SDK `v2.14.16` headers (`-isystem ../streamline/src/include`)

## Commands

```sh
./src/build.sh
```

## Project Structure (Target Layout)

```text
src/
  build.sh          -> compiles src/* with -Wall -Wextra -Werror; upstream ImGui/SL via -isystem
  version.def       -> 17 forwarded version.dll exports
  config.h / .c     -> FgMode, FgSettings, FgTelemetry, INI load/save, atomic/SRW telemetry accessors
  pure_ring.h / .c  -> pure Win32-free circular ring formatting helpers (shared with tests/)
  pure_rtv.h / .c   -> pure Win32-free open-addressed RTV table with sequence-based eviction (shared with tests/)
  pure_logcache.h/.c-> pure Win32-free 128-slot FNV-1a deduplication cache (shared with tests/)
  pure_fifo.h / .c  -> pure Win32-free bounded 4-slot frame-token/HUD-less FIFO (shared with tests/)
  log.h / log.c     -> ngxlog.txt FILE* + raw OS HANDLE, R() black box, lock-free VEH via WriteFile
  hooks.h / hooks.c -> alloc_above (RW -> RX), forwarder-safe eat_hook, eat_hook_ordinal, iat_redirect, patch_slot
  upscaler.h        -> UpscalerFrame contract + callback registration for upscalers/overlay/flick
  upscaler_ngx.c    -> NGX DLSS hooks + DLSSOptimalSettingsCallback native override
  upscaler_fsr2.c   -> FSR 2 (2.0 & 2.1+) hooks + native resolution hooks
  dxgi_hooks.c      -> hook_dxgi, D3D12CreateDevice, CreateDXGIFactory*, swapchain fallback dispatch
  hudless.h / .c    -> CreateRTV / OMSetRenderTargets capture, resize clear, non-blocking fenced hlTex[4]
  slfg.h / slfg.cpp -> Streamline DLSS-G/Reflex/PCL lifecycle, token FIFO, active Present/Resize hooks
  fallback_fg.c     -> isolated legacy fg.h presenter (used only when Streamline unavailable)
  fg.h              -> D3DMetal NGX feature 11 definitions (fallback only)
```

*(Note: `menu.cpp`, `input_guard.c`, and `dynamic_fg.c` are owned by `menu-and-input` and `dynamic-fg-and-flick` and integrate through the provider callbacks defined below.)*

## Module Boundary Contracts

### 1. Shared Configuration & Telemetry (`src/config.h`)

```c
typedef enum { FG_MODE_OFF = 0, FG_MODE_ON = 1, FG_MODE_AUTO = 2 } FgMode;

typedef struct {
    int fg_mode;          // 0=off, 1=on (2x), 2=auto-dynamic (2x)
    int native;           // 0=game upscaler res, 1=100% native render res
    int hudfix;           // 1=capture HUD-less color, 0=off
    int vsync_bypass;     // 1=force sync=0 when FG active
    int auto_min_fps;     // default 28 (0 = disable floor)
    int auto_max_fps;     // default 0 (0 = disable ceiling)
    int flick_reset;      // 1=assert reset on fast camera flicks
    int flick_thresh;     // default 180 raw relative counts/frame
    float dlss_fov;       // default 60.0f degrees [50.0, 110.0]
    int hdr_trace;        // 1=one-shot HDR pass dump, auto-clears to 0
    int scope_trace;      // 1=one-shot scope pass dump (after delay), auto-clears to 0
    int mfg_probe;        // 1=one-shot 120-frame probe per multiplier, auto-clears to 0
} FgSettings;

typedef struct {
    char upscaler[16];    // "DLSS", "FSR2", "None"
    uint32_t renderW, renderH, outW, outH;
    float baseFps;        // smoothed sleep-excluded real-frame FPS
    float presentedFps;   // smoothed Present FPS
    uint32_t slStatus;    // last DLSSGState.status
    int fgActive;         // current Streamline DLSS-G on/off
    int autoPausedReason; // 0=none, 1=no-upscaler, 2=low-fps, 3=high-fps
    int hudlessActive;    // 1 if HUD-less copy captured on last active frame
    uint64_t vramMB;      // last DLSSGState.estimatedVRAMUsageInBytes >> 20
} FgTelemetry;

extern FgSettings fgset;  // scalar ints/floats read atomically via __atomic_load_n / store_n
void config_init(const wchar_t *dir);
void config_load(void);
void config_save(void);   // writes framegen.ini under SRWLOCK
void telemetry_update_upscaler(const char *name, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, float baseFps);
void telemetry_update_present(float presentedFps, int fgActive, int autoReason, int hudlessActive, uint32_t slStatus, uint64_t vramMB);
void telemetry_snapshot(FgTelemetry *out);
```

### 2. Upscaler -> FrameGen Contract (`src/upscaler.h` & `src/slfg.h`)

```c
typedef struct {
    void *cmdlist, *depth, *mvecs;
    uint32_t depthW, depthH, mvW, mvH, outW, outH;
    float jitterX, jitterY, mvScaleX, mvScaleY;
    float nearZ, farZ, fov;   // 0.0f when unavailable (NGX)
    int depthInverted, reset;
} UpscalerFrame;

typedef void (*SlfgOverlayFn)(void *swapchain, void *queue);
typedef void (*SlfgFlickFn)(int *dx, int *dy);
typedef int  (*SlfgAutoEvalFn)(double realIntervalMs, int upscalerActive, int *outReason);

void slfg_set_overlay_cb(SlfgOverlayFn fn);        // registered by menu-and-input
void slfg_set_flick_cb(SlfgFlickFn fn);            // registered by dynamic-fg-and-flick
void slfg_set_auto_eval_cb(SlfgAutoEvalFn fn);     // registered by dynamic-fg-and-flick
void slfg_on_frame(const UpscalerFrame *f);        // replaces raw slfg_dlss_frame arg list
void fallback_on_frame(const UpscalerFrame *f);    // isolated fg.h path when !slfg_active()
```

- **Why callbacks:** `core-stability` never links upward to `menu-and-input` or `dynamic-fg-and-flick`, keeping the dependency DAG strictly acyclic.

### 3. Streamline Lifecycle, Token FIFO & `Present` Decoupling (`src/slfg.cpp`)

- **Validation first:** `slfg_on_frame` validates non-null `cmdlist`, `depth`, `mvecs` and non-zero dimensions **before** calling `slGetNewFrameToken` / `slReflexSleep`.
- **FIFO pairing (`SL_TOKEN_FIFO = 4`):**
  - `slfg_on_frame` captures a local `sl::FrameToken *tok = nullptr`, runs `slReflexSleep(*tok)` and simulation/render-submit markers, and pushes `{ frameIndex, tok, cmdlist, evaluateQpc, sleepMs, hudlessTex }` under `SRWLOCK`.
  - **Crucial menu/pause separation:** In `before_present(sc)`, `hudless_present(bb)`, `fg_mode == FG_MODE_OFF -> set_mode(0)`, and the registered `overlayFn(sc, queue)` **ALWAYS execute even when the Token FIFO is empty** (pause menus, main menu, loading screens, upscaler off). Only Streamline token-dependent actions (`hudless_tag`, `eRenderSubmitEnd`, `ePresentStart`, `ePresentEnd`) are skipped when `poppedToken == nullptr`.
  - **Pause detection without FIFO desync:** Instead of `InterlockedExchange(&dlssFrames, 0)` dropping pipelined frames, `before_present` checks whether the FIFO yielded a token (`popped == 1 -> missed = 0`, else `++missed >= 3 -> set_mode(0)`).
  - **Drain on resize / fullscreen / pause:** `h_Resize`, `h_Resize1`, `h_Fullscreen`, and `slfg_dlss_paused(1)` drain the Token FIFO and reset `hudless` capture state so pre-resize tokens/textures never leak into post-resize presents.
- **VSync bypass (`sync = 0`):** Evaluated **after** `before_present(sc)` returns (so `fgOn` is up to date): if `fgOn && __atomic_load_n(&fgset.vsync_bypass, __ATOMIC_ACQUIRE)`, override `sync = 0` before calling `oPresent` / `oPresent1`.
- **Device & Queue safety:**
  - `slfg_set_device(dev)` tracks the rendering device associated with `gameQueue->GetDevice` or NGX/DX12 creation (replacing a throwaway probe device if `dev != activeDevice`).
  - `gameQueue` is guarded by an `SRWLOCK`; callers (`menu_present`, `hudless`) acquire an `AddRef`'d local pointer and release after command submission.
- **Factory double-hook fix:** In `on_factory`, `hook_factory(*f)` is skipped **only** if `slfg_wrap_factory` actually returned an upgraded Streamline proxy (`wrapped != origFactory`).

### 4. Logging, Deduplication, Hooks & Crash Safety

- **`on_sl_log` (`pure_logcache.c` + `slfg.cpp`):** Bounded to `128` linear probes under `SRWLOCK`; releases `SRWLOCK` **before** calling `LOG(...)`. Once all 128 slots fill, increments an `overflowCount` and logs a single summary notice (`"SL log cache full (128); suppressing uncached repeats"`) instead of reverting to 80 MB/hr spam or hanging.
- **VEH Crash Handler (`log.c`):**
  - `R()` and `ring_dump()` both use unsigned `ULONG` monotonic indices `& (RING - 1)` and clamp `snprintf` return values before pointer arithmetic.
  - `on_exception` writes directly to the raw Win32 `HANDLE` (`WriteFile`) using stack-bounded hex/ASCII formatting **without** acquiring `lk` or calling CRT `fprintf`/`fflush` (deadlock-free and safe on `EXCEPTION_STACK_OVERFLOW`). Checks `ExceptionRecord->NumberParameters >= 2` before accessing `ExceptionInformation[1]`.
- **Hooks (`hooks.c`):**
  - `alloc_above` allocates `PAGE_READWRITE`; all N 16-byte stubs in a hook batch are written first, `FlushInstructionCache` runs once, the allocation flips to **`PAGE_EXECUTE_READ`** (`VirtualProtect`), and only then are EAT slots updated.
  - `eat_hook` verifies `IMAGE_EXPORT_DIRECTORY` `VirtualAddress`/`Size > 0` and detects forwarded exports (`rva >= exDir.VirtualAddress && rva < exDir.VirtualAddress + exDir.Size`), resolving forwarders safely instead of jumping to ASCII strings.
  - Add `eat_hook_ordinal(HMODULE m, WORD ordinal, void *fn, uint8_t *t)` for ordinal-only exports (used by `menu-and-input` for `XInputGetStateEx` ordinal `100`).
  - Avoid forcing `LoadLibraryW` on lazy/unloaded optional DLLs inside `DllMain`; hook already-loaded modules at startup and hook late-loaded modules via `watch_modules` / `LoadLibrary` notification.
- **RTV Table (`pure_rtv.c` + `hudless.c`):** Rejects `h == 0`, clears/invalidates backbuffer state on `ResizeBuffers`, and tracks an insertion sequence `seq` so if all 65,536 slots ever fill, `hl_put` evicts the oldest entry rather than corrupting an arbitrary probe neighbor.
- **Fallback isolation (`fallback_fg.c`):** Properly releases old `fgHandle` / `fgOut` / `fgOutReal` after fence wait on resize/device change instead of leaking.

## Testing Strategy

- Pure-logic C units (`pure_ring.c`, `pure_rtv.c`, `pure_logcache.c`, `pure_fifo.c`) compile cleanly on macOS/Linux with zero Windows headers and are tested directly in `SPEC-build-and-tests.md`.

## Boundaries

- **Always:** Flip thunk allocations to `PAGE_EXECUTE_READ` before writing EAT slots; test `before_present` menu execution with an empty Token FIFO.
- **Ask first:** Removing `fallback_fg.c` / `fg.h` or renaming `version.dll`.
- **Never:** Inline-patch instructions; call `fprintf`/`EnterCriticalSection(&lk)` inside `on_exception`; hold locks while invoking `LOG(...)`.

## Success Criteria

- `on_sl_log` completes in bounded O(128) steps across 4 threads and >250 unique hashes without disk spam.
- Opening `Ctrl+Shift+M` works identically in main menu, pause menus, loading screens, and active gameplay (empty or non-empty Token FIFO).
- Forcing `sync = 0` in `slfg.cpp` after `before_present` is verified in RDR2 with VSync On / Half.
- All `src/` modules compile with `-Wall -Wextra -Werror` and each file under ~400 lines.

## Open Questions

- Does forcing `sync = 0` inside `slfg.cpp` after `before_present` fully eliminate the 30/50 fps VSync lock in RDR2 under D3DMetal 3 / GPTK 4 beta 3, or does D3DMetal clamp swapchain pacing elsewhere?
