# Implementation Plan: RDR2 Mac Frame Gen (v0.4+)

## Overview

This plan covers the end-to-end engineering upgrade of `rdr2-mac-framegen` strictly for Red Dead Redemption 2 (DX12 under CrossOver/D3DMetal on Apple Silicon). It decomposes `src/ngxlog.c` into focused modules, fixes critical concurrency/hang/crash hazards (`on_sl_log` 128-slot loop, `TokenEntry` FIFO vs menu/pause decoupling, `sync = 0` VSync override in `slfg.cpp`, lock-free VEH, `PAGE_EXECUTE_READ` thunks), introduces a zero-Win32 pure-logic test suite + GitHub Actions CI, isolates all keyboard/mouse/gamepad input when `Ctrl+Shift+M` is open, adds sleep-excluded `FG_MODE_AUTO` + mouse-flick `c.reset` + an opt-in 120-frame `mfg_probe`, wires live FSR 2 `nearZ`/`farZ`/`fov` + DLSS manual FOV, and adds a two-phase diagnostic → verified HDR HUD-less + ImGui HDR fix.

## Architecture Decisions

- **Acyclic Callback Architecture (`config.h` + `upscaler.h`):** Pure settings (`FgSettings`), `FgTelemetry`, and pure C state/data-structure modules (`pure_ring`, `pure_logcache`, `pure_rtv`, `pure_fifo`, `pure_dynamic_fg`, `pure_camera`) live in the bottom layer with zero upward dependencies. Higher modules (`menu.cpp`, `input_guard.c`, `dynamic_fg`) register callbacks (`SlfgOverlayFn`, `SlfgFlickFn`, `SlfgAutoEvalFn`) into `slfg.cpp`.
- **Shared Production Units for Testing:** `pure_*.c` files contain no `<windows.h>` or `<d3d12.h>` includes and are compiled directly by both `src/build.sh` (`mingw-w64`) and `tests/run_tests.sh` (host `clang`/`gcc` under ASan/UBSan, with `-fshort-wchar` for Windows 2-byte `wchar_t` ABI checks).
- **Menu/Pause Decoupling in `slfg.cpp`:** `before_present()` always updates `hudless_present`, applies `FG_MODE_OFF`, and invokes the `Ctrl+Shift+M` overlay even when the `TokenEntry` FIFO is empty (pause/main menu/loading), gating only Streamline token markers/tags on a valid popped token.
- **Deadlock-Free ImGui Input Replay:** `wnd_proc` pushes raw `(HWND, UINT, WPARAM, LPARAM)` events to a bounded queue under a tiny `msgLock`; `menu_present` drains and renders ImGui solely on the Present thread, avoiding lock inversion with synchronous `SendMessage` calls.
- **2x MetalFX Reality + Opt-In Probe:** Apple's `MTLFXFrameInterpolator` outputs 1 intermediate frame per frame pair (2x). Runtime stays at `numFramesToGenerate = 1`, with an opt-in 120-frame-per-step `mfg_probe` (`2`, `3` → restore `1`) to empirically log D3DMetal behavior.
- **Two-Phase HDR & Scope Discovery:** Task 15 ships `cmdlist`-filtered 1-frame tracers (`hdr_trace` and delayed `scope_trace`) to observe RDR2's exact HDR format/UI passes before Task 16 hardcodes HDR HUD-less matching and PQ vs. scRGB ImGui conversion.

## Task List

See [tasks/todo.md](file:///Users/aarush/Documents/Repos/rdr2-mac-framegen/tasks/todo.md) for full acceptance criteria, verification commands, file lists, and scope estimates.

### Phase 1: Core Stability & Modular Decomposition (`core-stability`)
- [ ] Task 1: Extract `pure_ring` & `pure_logcache` + host ASan/UBSan test runner
- [ ] Task 2: Extract `pure_rtv` (sequence eviction) & `pure_fifo` + extend unit tests
- [ ] Task 3: Implement `config.h/.c` (`FgSettings`, `FgTelemetry`, float-safe INI parser) + tests
- [ ] Task 4: Extract `log.h/.c` (lock-free VEH), `hooks.h/.c` (RX batch thunks, forwarder/ordinal EAT), `version_proxy.c`
- [ ] **Checkpoint 1:** Pure-logic host tests pass under ASan/UBSan (Tasks 1–4)
- [ ] Task 5: Extract `upscaler.h`, `upscaler_ngx.c`, `upscaler_fsr2.c`, `dxgi_hooks.c`
- [ ] Task 6: Extract `hudless.h/.c` and isolate `fallback_fg.c`
- [ ] Task 7: Upgrade `slfg.h/.cpp` (FIFO tokens, menu/pause decoupling, `sync = 0` VSync bypass, callbacks)
- [ ] Task 8: Create `src/main.c`, retire `src/ngxlog.c`, update `src/build.sh` (`-Wall -Wextra -Werror`)
- [ ] **Checkpoint 2:** `core-stability` build and host tests pass end-to-end (Tasks 5–8)

### Phase 2: Build CI & ABI Verification (`build-and-tests`)
- [ ] Task 9: Add `-fshort-wchar` FSR 2 ABI test & `.github/workflows/ci.yml`
- [ ] **Checkpoint 3:** Automated CI builds `version.dll` and passes all host tests (Task 9)

### Phase 3: Menu Hardening & Input Isolation (`menu-and-input`)
- [ ] Task 10: Harden `menu.cpp` (queued `wnd_proc` replay, checked fence wait, foreground `Ctrl+Shift+M`, RDR2 UI & telemetry)
- [ ] Task 11: Implement `input_guard.h/.c` (Raw Input, cursor/clip, key, lazy XInput ordinal `100` isolation + mouse delta)
- [ ] **Checkpoint 4:** Host tests + build pass; live RDR2 check verifies overlay input isolation and `sync = 0` VSync behavior (Tasks 10–11)

### Phase 4: Dynamic FG, Camera Fidelity & HDR HUD Fix
- [ ] Task 12: Implement `pure_dynamic_fg.h/.c` (sleep-excluded EMA, hysteresis, anti-chatter, flick delta) + unit tests
- [ ] Task 13: Wire `dynamic-fg-and-flick` callbacks & 120-frame `mfg_probe` into `slfg.cpp` and `main.c`
- [ ] Task 14: Implement `pure_camera.h/.c`, wire live FSR 2 `nearZ`/`farZ`/`fov` + `dlss_fov`, + math tests
- [ ] **Checkpoint 5:** Dynamic FG and camera math tests pass; `version.dll` builds cleanly (Tasks 12–14)
- [ ] Task 15: Add `cmdlist`-filtered 1-frame `hdr_trace` & delayed `scope_trace` loggers (diagnostic build for RDR2 capture)
- [ ] Task 16: Implement fenced `hlTex[4]` HDR HUD-less capture + `ImGui_ImplDX12_Shutdown` HDR format switching (PQ vs. scRGB)
- [ ] Task 17: Update `README.md` with v0.4 features, build/test instructions, and runtime findings
- [ ] **Checkpoint 6:** Full verification across ASan/UBSan suite, CI build, and RDR2 SDR/HDR runtime checks (Tasks 15–17)

## Risks and Mitigations

| Risk | Impact | Mitigation |
|---|---|---|
| D3DMetal overrides or ignores DXGI `Present` `sync = 0` for VSync pacing | High | Test Task 7/10 build directly in RDR2 with VSync On/Half; expose `vsync_bypass` toggle and inspect `slDLSSGGetState::bIsVsyncSupportAvailable` in `ngxlog.txt`. |
| RDR2 HDR HUD pass or format (`R10G10B10A2_UNORM` vs `R16G16B16A16_FLOAT`) differs from SDR `backbuffer + DSV` | High | Task 15 captures an exact 1-frame `cmdlist`-filtered `hdr_trace` before Task 16 commits the HDR HUD-less matching rule and ImGui shader/color conversion. |
| `ImGui_ImplWin32` / RDR2 input hooks interfere with each other if `user32` EAT is patched | Medium | Prefer hooking `RDR2.exe` (and engine DLL) IATs; if EAT hooking `user32` is needed, `menu.cpp` / ImGui paths call saved original function pointers or check caller state. |
| Late-loaded `xinput1_*.dll` or `ffx_fsr2_api_x64.dll` missed at `DllMain` | Medium | `watch_modules` detects newly loaded modules and invokes `input_guard_on_module` / deferred hook installers outside loader lock. |
| Missing local `mingw-w64` / Streamline / ImGui prevents local `build.sh` verification | Medium | CI workflow (Task 9) builds on every push; optionally install `mingw-w64` + checkouts locally during implementation. |

## Open Questions

- Before starting Task 8 / Phase 4 implementation, would you like me to install `mingw-w64` (`brew install mingw-w64`) and clone Streamline `v2.14.16` + ImGui `v1.91.9` locally to compile `src/version.dll` directly on this Mac, or rely on GitHub Actions CI artifacts for your RDR2 testing?
- After Task 15 builds, we will need one quick RDR2 launch from you with HDR on (`hdr_trace=1`) and aiming down a rifle scope (`scope_trace=1`) to read the `ngxlog.txt` pass dumps before finalizing Task 16.
