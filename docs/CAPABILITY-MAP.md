# Capability Map: RDR2 Mac Frame Gen (v0.4+)

RDR2-only optimization, stability, dynamic frame generation, camera fidelity, and HDR HUD fix initiative (strictly targeting Red Dead Redemption 2 DX12 under CrossOver / D3DMetal on Apple Silicon).

## Scope & Hard Constraints

- **Target game:** Red Dead Redemption 2 (`RDR2.exe`, DX12) only. Cross-game generalization is permanently out of scope.
- **Frame generation multiplier:** Native **2x** via Apple `MTLFXFrameInterpolator` / `MTLFXFrameInterpolatorBase` through Streamline + D3DMetal. Native 3x/4x MetalFX is not supported by Apple's API or D3DMetal (`setDynamicMFGParams` absent); only an opt-in multi-frame diagnostic probe (`mfg_probe`) is included.
- **Hooking discipline:** Table-only hooking (PE EAT, IAT, COM vtable slot patching); no inline binary instruction patching.
- **Dependency direction:** Strictly acyclic. Pure configuration (`config.h/.c`), pure algorithms, and hook/Streamline primitives live in `core-stability`; higher layers register callbacks into `core-stability` rather than `core-stability` calling upward.

## Module Table

| Module id | Responsibility | Depends on | Spec |
|---|---|---|---|
| `core-stability` | Shared `config.h/.c` (`FgSettings`, `FgTelemetry`), `slfg.cpp` (`on_sl_log` bounded lock+hash cache, `TokenEntry` FIFO decoupled from overlay/pause, `sync = 0` VSync override after `before_present`, device/queue locking), `hooks.c` (batch `PAGE_EXECUTE_READ` thunks, forwarder-safe EAT, ordinal EAT), `log.c` (lock-free VEH via `WriteFile`), `hudless.c` (paired captures, LRU/eviction RTV cache, resize drain), split `ngxlog.c` & isolate `fg.h` fallback | — | [SPEC-core-stability.md](file:///Users/aarush/Documents/Repos/rdr2-mac-framegen/docs/SPEC-core-stability.md) |
| `build-and-tests` | Reproducible `mingw-w64` build (`-Wall -Wextra -Werror` on `src/`, `-isystem` for third-party headers), GitHub Actions CI, and host ASan/UBSan test harness exercising pure-logic production units + `-fshort-wchar` ABI checks | `core-stability` | [SPEC-build-and-tests.md](file:///Users/aarush/Documents/Repos/rdr2-mac-framegen/docs/SPEC-build-and-tests.md) |
| `menu-and-input` | Thread-safe ImGui `v1.91.9` overlay via queued `wnd_proc` replay, checked Win32 fence waits, foreground-only `Ctrl+Shift+M` hotkey + `WndProc` key consumption, Raw Input / cursor / key / XInput (incl. ordinal `100`) isolation while open, telemetry UI, `framegen.ini` float-safe parser | `core-stability` | [SPEC-menu-and-input.md](file:///Users/aarush/Documents/Repos/rdr2-mac-framegen/docs/SPEC-menu-and-input.md) |
| `dynamic-fg-and-flick` | Auto-dynamic FG (`FG_MODE_AUTO` using sleep-excluded base-frame cadence + hysteresis + lockout guard), fast camera-flick `c.reset` via relative mouse vector delta, 120-frame `mfg_probe`, + unit tests | `core-stability`, `build-and-tests`, `menu-and-input` | [SPEC-dynamic-fg-and-flick.md](file:///Users/aarush/Documents/Repos/rdr2-mac-framegen/docs/SPEC-dynamic-fg-and-flick.md) |
| `camera-and-fidelity` | Wire live `nearZ`/`farZ`/`fov` from FSR 2 `FFX_DISPATCH` with independent `isfinite` guards, add DLSS manual `dlss_fov` slider, add `cmdlist`-filtered 1-frame `scope_trace`, + projection math tests | `core-stability`, `build-and-tests`, `menu-and-input` | [SPEC-camera-and-fidelity.md](file:///Users/aarush/Documents/Repos/rdr2-mac-framegen/docs/SPEC-camera-and-fidelity.md) |
| `hdr-hud-fix` | `cmdlist`-filtered 1-frame `hdr_trace` logger, non-blocking fenced `hlTex[4]` rotation + resize drain, HDR HUD-less pass matching, and `ImGui_ImplDX12_Shutdown` + `Init` format switching with distinct PQ (`R10G10B10A2_UNORM`) vs scRGB (`R16G16B16A16_FLOAT`) handling | `core-stability`, `menu-and-input` | [SPEC-hdr-hud-fix.md](file:///Users/aarush/Documents/Repos/rdr2-mac-framegen/docs/SPEC-hdr-hud-fix.md) |

## Build Order

```text
core-stability
    ├── build-and-tests
    └── menu-and-input
            ├── dynamic-fg-and-flick  (also uses build-and-tests)
            ├── camera-and-fidelity   (also uses build-and-tests)
            └── hdr-hud-fix
```
